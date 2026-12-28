//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_coredump.c - core dump of the last crash, kept in flash
//-- Date: 2026-12-28 · Build: 1
//-- ==========================================================================

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "nvs.h"

#include "logger_control.h"
#include "logger_coredump.h"
#include "logger_events.h"

static const char* tag = "coredump";

#define SUBSYSTEM "coredump"
#define NVS_NAMESPACE "dsmrlog"
#define NVS_KEY_REPORTED "cdReported"

//-- Characters one event reason holds, and the backtrace frames per record.
#define REASON_CHARS 47u
#define FRAMES_PER_RECORD 5u
#define REASON_RECORDS 3u

#define MARK_TASK_STACK_BYTES 3072
#define MARK_TASK_PRIORITY 2
#define CLOCK_SYNCED_EPOCH 1700000000

static loggerCoredumpInfo s_info;
static const esp_partition_t* s_partition;
static uint32_t s_imageOffset; //-- within the partition
static uint32_t s_imageMark;   //-- checksum tail identifying this dump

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

//-- Records the panic text; true for assert and abort, whose exception cause
//-- is only the trap instruction they stop on.
static bool logPanicReason(void)
{
  char reason[200];

  if (esp_core_dump_get_panic_reason(reason, sizeof reason) != ESP_OK)
  {
    return false;
  }

  reason[sizeof reason - 1u] = '\0';

  if (!reasonIsSystemText(reason))
  {
    return false;
  }

  size_t length = strcspn(reason, "\r\n");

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

//-- Remembers the dump as reported only once its records are durably in the
//-- ring: a restart before that reports it again.
static void markTask(void* argument)
{
  (void)argument;

  while (time(NULL) < (time_t)CLOCK_SYNCED_EPOCH)
  {
    vTaskDelay(pdMS_TO_TICKS(1000));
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

  vTaskDelete(NULL);
}

static bool crashReset(void)
{
  esp_reset_reason_t reason = esp_reset_reason();

  return (reason == ESP_RST_PANIC) || (reason == ESP_RST_INT_WDT) || (reason == ESP_RST_TASK_WDT) ||
         (reason == ESP_RST_WDT);
}

void loggerCoredumpStart(void)
{
  s_partition =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);

  if (s_partition == NULL)
  {
    LOGGER_LOGW(tag, "no coredump partition: flash once over USB to enable crash dumps");

    if (crashReset())
    {
      loggerEventsLog(SUBSYSTEM, "no partition: flash once over USB");
    }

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

    if (xTaskCreate(markTask, "cdMark", MARK_TASK_STACK_BYTES, NULL, MARK_TASK_PRIORITY, NULL) !=
        pdPASS)
    {
      LOGGER_LOGW(tag, "could not start the report marker: the dump is reported again next boot");
    }
  }

  free(summary);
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
