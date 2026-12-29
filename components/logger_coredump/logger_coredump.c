//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_coredump.c - core dump of the last crash, kept in flash
//-- Date: 2026-12-29 · Build: 2
//-- ==========================================================================

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "nvs.h"

#include "logger_control.h"
#include "logger_coredump.h"
#include "logger_crashfile.h"
#include "logger_events.h"
#include "logger_store.h"

static const char* tag = "coredump";

#define SUBSYSTEM "coredump"
#define NVS_NAMESPACE "dsmrlog"
#define NVS_KEY_REPORTED "cdReported"

//-- Characters one event reason holds, and the backtrace frames per record.
#define REASON_CHARS 47u
#define FRAMES_PER_RECORD 5u
#define REASON_RECORDS 3u

//-- Measured need is about 3 KB; internal RAM is scarce during the boot.
#define FILE_TASK_STACK_BYTES 4608
#define FILE_TASK_PRIORITY 2
#define CLOCK_SYNCED_EPOCH 1700000000
//-- Longest wait for the volume and the loaded event log, in seconds.
#define VOLUME_WAIT_SECONDS 60

#define PANIC_TEXT_CHARS 200u

//-- What crashLog.txt says about a new dump, gathered at boot.
typedef struct
{
  const char* firmwareVersion;
  const char* resetReason;
  bool haveSummary;
  char panicText[PANIC_TEXT_CHARS]; //-- system texts only, else empty
  uint32_t cause;
  uint32_t pc;
  uint32_t address;
  esp_core_dump_bt_info_t backtrace;
} crashFacts;

static loggerCoredumpInfo s_info;
static const esp_partition_t* s_partition;
static uint32_t s_imageOffset; //-- within the partition
static uint32_t s_imageMark;   //-- checksum tail identifying this dump
static SemaphoreHandle_t s_fileMutex;
static volatile bool s_saveDump;      //-- the "Save last coredump" setting
static volatile bool s_saveDumpKnown; //-- false until a setting was given

static const char* causeName(uint32_t cause)
{
  switch (cause)
  {
  case 0u:
    return "IllegalInstruction";
  case 2u:
    return "InstructionFetchError";
  case 3u:
    return "LoadStoreError";
  case 6u:
    return "IntegerDivideByZero";
  case 9u:
    return "LoadStoreAlignment";
  case 20u:
    return "InstFetchProhibited";
  case 28u:
    return "LoadProhibited";
  case 29u:
    return "StoreProhibited";
  //-- 64 and up: the panic handler's own reasons (64 + reason).
  case 65u:
    return "stack watchpoint/debug";
  case 66u:
    return "double exception";
  case 69u:
  case 70u:
    return "interrupt watchdog";
  case 71u:
    return "cache access error";
  default:
    return "exception";
  }
}

//-- Only the texts the system composes itself may reach the event log: they
//-- name source locations and tasks. Anything else could quote memory.
static bool reasonIsSystemText(const char* reason)
{
  static const char* const prefixes[] = {
      "assert failed:",  "abort() was called", "***ERROR*** A stack overflow",
      "Guru Meditation", "Interrupt wdt",      "Task watchdog",
      "Unhandled debug", "Cache error",        "Stack protection",
      "Stack smashing",
  };

  for (size_t index = 0u; index < (sizeof prefixes / sizeof prefixes[0]); index++)
  {
    if (strncmp(reason, prefixes[index], strlen(prefixes[index])) == 0)
    {
      return true;
    }
  }

  return false;
}

//-- The first line of the panic text when the system composed it, else empty.
static void readPanicText(char* text, size_t size)
{
  if (esp_core_dump_get_panic_reason(text, size) != ESP_OK)
  {
    text[0] = '\0';
    return;
  }

  text[size - 1u] = '\0';

  if (!reasonIsSystemText(text))
  {
    text[0] = '\0';
    return;
  }

  text[strcspn(text, "\r\n")] = '\0';
}

//-- Records the panic text; true for assert and abort, whose exception cause
//-- is only the trap instruction they stop on.
static bool logPanicReason(void)
{
  char reason[PANIC_TEXT_CHARS];

  readPanicText(reason, sizeof reason);

  size_t length = strlen(reason);

  for (size_t record = 0u; (record < REASON_RECORDS) && ((record * REASON_CHARS) < length);
       record++)
  {
    size_t rest = length - (record * REASON_CHARS);
    int chunk = (int)((rest > REASON_CHARS) ? REASON_CHARS : rest);

    loggerEventsLog(SUBSYSTEM, "%.*s", chunk, reason + (record * REASON_CHARS));
  }

  return (strncmp(reason, "assert failed:", 14) == 0) ||
         (strncmp(reason, "abort() was called", 18) == 0);
}

static void logBacktrace(const esp_core_dump_bt_info_t* backtrace)
{
  uint32_t depth = backtrace->depth;

  if (depth > (sizeof backtrace->bt / sizeof backtrace->bt[0]))
  {
    depth = sizeof backtrace->bt / sizeof backtrace->bt[0];
  }

  for (uint32_t first = 0u; first < depth; first += FRAMES_PER_RECORD)
  {
    char line[REASON_CHARS + 1u];
    int used = snprintf(line, sizeof line, "bt");

    for (uint32_t index = first; (index < depth) && (index < (first + FRAMES_PER_RECORD)); index++)
    {
      used +=
          snprintf(line + used, sizeof line - (size_t)used, " %08" PRIx32, backtrace->bt[index]);
    }

    loggerEventsLog(SUBSYSTEM, "%s", line);
  }

  if (backtrace->corrupted)
  {
    loggerEventsLog(SUBSYSTEM, "backtrace is corrupted");
  }
}

static uint32_t reportedMark(void)
{
  nvs_handle_t handle;
  uint32_t mark = 0u;

  if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK)
  {
    (void)nvs_get_u32(handle, NVS_KEY_REPORTED, &mark);
    nvs_close(handle);
  }

  return mark;
}

static bool writeEventLine(uint64_t timeStamp, const char* subsystem, const char* reason,
                           void* userData)
{
  char digits[15];
  snprintf(digits, sizeof digits, "%014" PRIu64, timeStamp);
  fprintf((FILE*)userData, "  %.4s-%.2s-%.2s %.2s:%.2s:%.2s %-11s %s\n", digits, digits + 4,
          digits + 6, digits + 8, digits + 10, digits + 12, subsystem, reason);
  return true;
}

static bool skipEvent(uint64_t timeStamp, const char* subsystem, const char* reason, void* userData)
{
  (void)timeStamp;
  (void)subsystem;
  (void)reason;
  (void)userData;
  return false;
}

static void writeLogBody(FILE* file, const crashFacts* facts)
{
  fprintf(file, "lastDSMRlogger crash log\n");
  crashFileWriteDumpId(file, s_imageMark, s_info.sizeBytes);
  fprintf(file, "running firmware: %s\n", facts->firmwareVersion);
  fprintf(file, "reset reason of this boot: %s\n", facts->resetReason);

  if (!facts->haveSummary)
  {
    fprintf(file, "the dump has no readable summary\n");
  }
  else
  {
    fprintf(file, "elf sha256: %s%s\n", s_info.elfSha,
            s_info.runningBuild ? " (this build)" : " (other build)");
    fprintf(file, "task: %s\n", s_info.task);

    if (facts->panicText[0] != '\0')
    {
      fprintf(file, "panic: %s\n", facts->panicText);
    }

    fprintf(file, "cause: %" PRIu32 " %s\n", facts->cause, causeName(facts->cause));
    fprintf(file, "pc: 0x%08" PRIx32 "  fault address: 0x%08" PRIx32 "\n", facts->pc,
            facts->address);

    uint32_t depth = facts->backtrace.depth;

    if (depth > (sizeof facts->backtrace.bt / sizeof facts->backtrace.bt[0]))
    {
      depth = sizeof facts->backtrace.bt / sizeof facts->backtrace.bt[0];
    }

    fprintf(file, "backtrace%s:", facts->backtrace.corrupted ? " (corrupted)" : "");

    for (uint32_t index = 0u; index < depth; index++)
    {
      fprintf(file, " 0x%08" PRIx32, facts->backtrace.bt[index]);
    }

    fprintf(file, "\ndecode with the .elf of this build:\n"
                  "  xtensa-esp32s3-elf-addr2line -pfiaC -e lastDSMRlogger.elf <addresses>\n");
  }

  fprintf(file, "events before the crash:\n");

  if (loggerEventsListPreviousBoot(writeEventLine, file) != ESP_OK)
  {
    fprintf(file, "  (event log not available)\n");
  }
}

static void writeCrashLog(const char* mountPoint, const crashFacts* facts)
{
  //-- A dump reported again after an early restart keeps its first log.
  if (crashFileLogHasDump(mountPoint, s_imageMark))
  {
    return;
  }

  FILE* file = crashFileLogBegin(mountPoint);

  if (file != NULL)
  {
    writeLogBody(file, facts);
  }

  if ((file == NULL) || (crashFileLogPublish(mountPoint, file) != CRASHFILE_OK))
  {
    LOGGER_LOGW(tag, "could not write crashLog.txt");
  }
}

static bool readDumpChunk(uint32_t offset, void* out, size_t length, void* userData)
{
  (void)userData;
  return loggerCoredumpRead(offset, out, length) == ESP_OK;
}

//-- Makes coredump.bin match the setting and the stored dump.
static void syncDumpFile(void)
{
  const char* mountPoint = loggerStoreMountPoint();

  if (!s_saveDumpKnown || (mountPoint == NULL))
  {
    return;
  }

  xSemaphoreTake(s_fileMutex, portMAX_DELAY);

  if (!s_saveDump)
  {
    crashFileRemoveDump(mountPoint);
  }
  else if (s_info.present)
  {
    size_t total = 0u;
    size_t used = 0u;
    crashFileResult result = CRASHFILE_FAILED;

    if (loggerStoreVolumeInfo(&total, &used) && (total >= used))
    {
      result = crashFileSaveDump(mountPoint, s_info.sizeBytes, s_imageMark, total - used,
                                 readDumpChunk, NULL);
    }

    if ((result == CRASHFILE_NO_SPACE) || (result == CRASHFILE_FAILED))
    {
      const char* why = (result == CRASHFILE_NO_SPACE) ? "no room" : "write error";

      LOGGER_LOGW(tag, "coredump.bin not saved: %s", why);
      loggerEventsLog(SUBSYSTEM, "coredump.bin not saved: %s", why);
    }
  }

  xSemaphoreGive(s_fileMutex);
}

//-- The volume is mounted by the store task and the event log loads after it.
static const char* waitForVolume(void)
{
  for (int second = 0; second < VOLUME_WAIT_SECONDS; second++)
  {
    if ((loggerStoreMountPoint() != NULL) &&
        (loggerEventsListPreviousBoot(skipEvent, NULL) == ESP_OK))
    {
      break;
    }

    vTaskDelay(pdMS_TO_TICKS(1000));
  }

  return loggerStoreMountPoint();
}

//-- Boot work on the volume. facts is NULL without a new dump. A new dump is
//-- remembered as reported only once its records are durably in the ring: a
//-- restart before that reports it again.
static void bootTask(void* argument)
{
  crashFacts* facts = argument;
  const char* mountPoint = waitForVolume();

  if (mountPoint == NULL)
  {
    LOGGER_LOGW(tag, "storage volume not mounted: no crash files");
  }
  else
  {
    if (facts != NULL)
    {
      xSemaphoreTake(s_fileMutex, portMAX_DELAY);
      writeCrashLog(mountPoint, facts);
      xSemaphoreGive(s_fileMutex);
    }

    syncDumpFile();
  }

  if (facts != NULL)
  {
    while (time(NULL) < (time_t)CLOCK_SYNCED_EPOCH)
    {
      vTaskDelay(pdMS_TO_TICKS(1000));
    }

    if (mountPoint != NULL)
    {
      time_t now = time(NULL);
      struct tm local;
      char date[24];

      if ((localtime_r(&now, &local) != NULL) &&
          (strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S", &local) > 0u))
      {
        xSemaphoreTake(s_fileMutex, portMAX_DELAY);
        (void)crashFileLogAddDate(mountPoint, s_imageMark, date);
        xSemaphoreGive(s_fileMutex);
      }
    }

    while (!loggerEventsFlushAndWait(2000u))
    {
      vTaskDelay(pdMS_TO_TICKS(10000));
    }

    nvs_handle_t handle;

    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK)
    {
      nvs_set_u32(handle, NVS_KEY_REPORTED, s_imageMark);
      nvs_commit(handle);
      nvs_close(handle);
    }

    free(facts);
  }

  vTaskDelete(NULL);
}

static void syncTask(void* argument)
{
  (void)argument;
  syncDumpFile();
  vTaskDelete(NULL);
}

void loggerCoredumpSetSaveDump(bool enabled)
{
  bool changed = !s_saveDumpKnown || (s_saveDump != enabled);

  s_saveDump = enabled;
  s_saveDumpKnown = true;

  //-- Before the start call the boot task picks the value up. The copy runs
  //-- on its own task: the callers' stacks are not sized for flash writes.
  if (changed && (s_fileMutex != NULL) &&
      (xTaskCreate(syncTask, "cdSync", FILE_TASK_STACK_BYTES, NULL, FILE_TASK_PRIORITY, NULL) !=
       pdPASS))
  {
    LOGGER_LOGW(tag, "could not start the coredump.bin update: it follows at the next boot");
  }
}

static void startBootTask(crashFacts* facts)
{
  if (xTaskCreate(bootTask, "cdBoot", FILE_TASK_STACK_BYTES, facts, FILE_TASK_PRIORITY, NULL) !=
      pdPASS)
  {
    LOGGER_LOGW(tag, "could not start the crash file task: the dump is reported again next boot");
    free(facts);
  }
}

static bool crashReset(void)
{
  esp_reset_reason_t reason = esp_reset_reason();

  return (reason == ESP_RST_PANIC) || (reason == ESP_RST_INT_WDT) || (reason == ESP_RST_TASK_WDT) ||
         (reason == ESP_RST_WDT);
}

void loggerCoredumpStart(const char* firmwareVersion, const char* resetReason)
{
  s_fileMutex = xSemaphoreCreateMutex();

  if (s_fileMutex == NULL)
  {
    return;
  }

  s_partition =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);

  if (s_partition == NULL)
  {
    LOGGER_LOGW(tag, "no coredump partition: flash once over USB to enable crash dumps");

    if (crashReset())
    {
      loggerEventsLog(SUBSYSTEM, "no partition: flash once over USB");
    }

    startBootTask(NULL);
    return;
  }

  s_info.partitionPresent = true;

  size_t address = 0u;
  size_t size = 0u;

  if ((esp_core_dump_image_get(&address, &size) != ESP_OK) || (size < sizeof s_imageMark) ||
      (esp_core_dump_image_check() != ESP_OK))
  {
    if (crashReset())
    {
      loggerEventsLog(SUBSYSTEM, "crash without a readable dump");
    }

    startBootTask(NULL);
    return;
  }

  s_imageOffset = (uint32_t)(address - s_partition->address);
  s_info.sizeBytes = (uint32_t)size;
  s_info.present = true;

  (void)loggerCoredumpRead(s_info.sizeBytes - sizeof s_imageMark, &s_imageMark, sizeof s_imageMark);

  esp_core_dump_summary_t* summary = calloc(1, sizeof *summary);
  bool haveSummary = (summary != NULL) && (esp_core_dump_get_summary(summary) == ESP_OK);

  if (haveSummary)
  {
    snprintf(s_info.task, sizeof s_info.task, "%.*s", (int)sizeof summary->exc_task,
             summary->exc_task);
    snprintf(s_info.elfSha, sizeof s_info.elfSha, "%s", (const char*)summary->app_elf_sha256);

    char running[sizeof s_info.elfSha];
    esp_app_get_elf_sha256(running, sizeof running);
    s_info.runningBuild =
        (strncmp(running, s_info.elfSha, strlen(s_info.elfSha)) == 0) && (s_info.elfSha[0] != '\0');
  }

  crashFacts* facts = NULL;

  if (reportedMark() == s_imageMark)
  {
    //-- The stored dump is old news: a crash now did not manage to write one.
    if (crashReset())
    {
      loggerEventsLog(SUBSYSTEM, "crash left no new dump");
    }
  }
  else
  {
    if (haveSummary)
    {
      loggerEventsLog(SUBSYSTEM, "crash in task %s", s_info.task);
      if (!logPanicReason())
      {
        loggerEventsLog(SUBSYSTEM, "cause %" PRIu32 " %s", summary->ex_info.exc_cause,
                        causeName(summary->ex_info.exc_cause));
      }
      loggerEventsLog(SUBSYSTEM, "pc %08" PRIx32 " addr %08" PRIx32, summary->exc_pc,
                      summary->ex_info.exc_vaddr);
      logBacktrace(&summary->exc_bt_info);
      loggerEventsLog(SUBSYSTEM, "elf %s%s", s_info.elfSha,
                      s_info.runningBuild ? " (this build)" : " (other build)");
    }
    else
    {
      loggerEventsLog(SUBSYSTEM, "dump stored, no summary");
    }

    loggerEventsLog(SUBSYSTEM, "%" PRIu32 " bytes at /api/v3/coredump", s_info.sizeBytes);

    facts = calloc(1, sizeof *facts);

    if (facts != NULL)
    {
      facts->firmwareVersion = firmwareVersion;
      facts->resetReason = resetReason;
      facts->haveSummary = haveSummary;

      if (haveSummary)
      {
        readPanicText(facts->panicText, sizeof facts->panicText);
        facts->cause = summary->ex_info.exc_cause;
        facts->pc = summary->exc_pc;
        facts->address = summary->ex_info.exc_vaddr;
        facts->backtrace = summary->exc_bt_info;
      }
    }
  }

  free(summary);
  startBootTask(facts);
}

void loggerCoredumpGetInfo(loggerCoredumpInfo* out)
{
  *out = s_info;
}

esp_err_t loggerCoredumpRead(uint32_t offset, void* out, size_t length)
{
  if (!s_info.present || (offset > s_info.sizeBytes) || (length > (s_info.sizeBytes - offset)))
  {
    return ESP_ERR_INVALID_ARG;
  }

  return esp_partition_read(s_partition, s_imageOffset + offset, out, length);
}
