//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_events.c - persistent serious-event log (events.rfs)
//-- Date: 2026-12-23 · Build: 2
//--
//-- One events writer task owns events.rfs: it opens the ring after the
//-- store has mounted LittleFS, waits for the wall clock to be synchronised,
//-- then persists every queued event and watches the receiver for a
//-- substantial absence of telegrams. The record payload is the subsystem
//-- (12 characters) and the reason (48 characters); the ring's automatic
//-- timestamp carries the date/time.
//-- ==========================================================================

#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "logger_board.h"
#include "logger_control.h"
#include "logger_events.h"
#include "logger_receiver.h"
#include "ring_file_store.h"

static const char* tag = "events";

//-- The ring file on the storage volume (the store mounts LittleFS at /rfs).
#define EVENTS_RING_PATH "/rfs/events.rfs"

//-- The ring holds the 50 newest events; the oldest falls off as new ones
//-- arrive. The schema is the second-granularity ring type so every record
//-- carries its own date/time.
#define EVENTS_RING_CAPACITY LOGGER_EVENTS_CAPACITY
#define EVENTS_RING_SCHEMA RING_FILE_SCHEMA_YYMMDDHHMMSS

//-- System-time floor for a usable wall clock; before the first SNTP sync
//-- the clock still sits at the 1970 epoch and an event cannot be named.
//-- Events reported before the sync are held in the queue and stamped with
//-- their real age once the clock is trustworthy (the same floor the meter
//-- store applies to its rings).
#define EVENTS_CLOCK_SYNCED_EPOCH 1700000000

//-- The queue depth and the writer task's shape. Events are rare (link
//-- changes, logins, boots, errors), but a boot can report a burst before
//-- SNTP; the queue is large enough for that burst. A full queue drops the
//-- record (best effort, the panel log still showed it).
#define EVENTS_QUEUE_DEPTH 64u
#define EVENTS_TASK_STACK_BYTES 10240
#define EVENTS_TASK_PRIORITY 3

//-- How often the writer checks the receiver for a telegram absence while
//-- no event arrives, and how quietly it retries an unavailable volume/ring.
#define EVENTS_ABSENCE_CHECK_MS 20000u
#define EVENTS_VOLUME_WAIT_MS 500u
#define EVENTS_OPEN_RETRY_MS 1000u
#define EVENTS_CLOCK_WAIT_MS 500u

//-- One queued event: the two text fields plus the tick at which the event
//-- was reported, so the writer can stamp it with its real age once the
//-- clock is synchronised. A nonzero flushGeneration is a flush marker, not
//-- an event record; it lets a restart wait for all earlier events.
typedef struct
{
  char subsystem[12];
  char reason[48];
  TickType_t queuedTick;
  uint32_t flushGeneration;
} loggerEventItem;

//-- The stored record payload (the ring prepends its two key fields). Both
//-- fields are fixed-width character arrays, so the payload needs no
//-- initialisation beyond zeroing before the copy.
typedef struct
{
  char subsystem[12];
  char reason[48];
} loggerEventRecord;

//-- The component's full on-disk record for reading the newest timestamp
//-- when a retained ring is reopened.
typedef struct
{
  ringFileKeyFields_t keys;
  loggerEventRecord event;
} loggerEventFullRecord;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_flushDone;
static SemaphoreHandle_t s_flushMutex;
static volatile uint32_t s_flushGeneration;
static ringFileHandle_t* s_handle; //-- NULL until the ring is open
static volatile bool s_volumeReady;
static bool s_staleLockCleared;
static esp_err_t s_lastOpenError = ESP_OK;
static uint64_t s_lastEventTimestamp;
static bool s_lastReceiverStale; //-- absence edge detection
static TickType_t s_lastAbsenceTick;

//-- Builds the 14-digit EEYYMMDDhhmmss timestamp ring_file_store expects
//-- from a wall-clock second. False while the clock has not been set by
//-- SNTP yet (the same digits the meter store builds).
static bool buildEventTimestamp(time_t wall, uint64_t* outTimeStamp)
{
  if (wall < (time_t)EVENTS_CLOCK_SYNCED_EPOCH)
  {
    return false;
  }

  struct tm brokenTime;

  if (localtime_r(&wall, &brokenTime) == NULL)
  {
    return false;
  }

  uint64_t year2 = (uint64_t)((brokenTime.tm_year + 1900) % 100);

  if ((int64_t)year2 < 0)
  {
    year2 += 100u;
  }

  uint64_t timeStamp = (20ULL * 100ULL) + year2;
  timeStamp = (timeStamp * 100ULL) + (uint64_t)(brokenTime.tm_mon + 1);
  timeStamp = (timeStamp * 100ULL) + (uint64_t)brokenTime.tm_mday;
  timeStamp = (timeStamp * 100ULL) + (uint64_t)brokenTime.tm_hour;
  timeStamp = (timeStamp * 100ULL) + (uint64_t)brokenTime.tm_min;
  timeStamp = (timeStamp * 100ULL) + (uint64_t)brokenTime.tm_sec;

  *outTimeStamp = timeStamp;
  return true;
}

//-- Advances a ring timestamp by one second using the component's own
//-- calendar helpers. Same-second events therefore get distinct records
//-- instead of ringFileAdd() replacing the active bucket in place.
static bool nextEventTimestamp(uint64_t previous, uint64_t* outTimeStamp)
{
  char previousText[15];
  char nextText[15];
  uint64_t unixSeconds = 0u;

  snprintf(previousText, sizeof previousText, "%014" PRIu64, previous);

  if (ringFileTimeStampStringToUnix(previousText, &unixSeconds) != ESP_OK)
  {
    return false;
  }

  if (ringFileUnixToTimeStampString(unixSeconds + 1u, nextText) != ESP_OK)
  {
    return false;
  }

  *outTimeStamp = (uint64_t)strtoull(nextText, NULL, 10);
  return true;
}

//-- Restores the monotonic timestamp watermark from a retained ring. Without
//-- this, a reboot with a clock correction could overwrite the newest event.
static bool readNewestEventTimestamp(void)
{
  loggerEventFullRecord full;
  memset(&full, 0, sizeof full);

  esp_err_t result = ringFileReadNewest(s_handle, &full);

  if (result == RING_FILE_STORE_ERR_RING_EMPTY)
  {
    s_lastEventTimestamp = 0u;
    return true;
  }

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "could not read the newest event: %s", esp_err_to_name(result));
    return false;
  }

  s_lastEventTimestamp = full.keys.timeStamp;
  return true;
}

//-- Opens (or creates) events.rfs. A leftover file of another record layout
//-- is rebuilt empty once, like a meter ring whose capacity changed. False
//-- when the volume is not ready yet or the file could not be opened; the
//-- caller retries.
static bool openEventsRing(void)
{
  if (!s_volumeReady)
  {
    return false;
  }

  //-- A lock left by an interrupted run must go before the first open of
  //-- this run (the component documents the call for exactly this moment).
  //-- Do it once, never on every retry while another handle may be live.
  if (!s_staleLockCleared)
  {
    (void)ringFileBreakStaleLock(EVENTS_RING_PATH);
    s_staleLockCleared = true;
  }

  ringFileConfig_t config;
  memset(&config, 0, sizeof config);
  config.maxRecords = EVENTS_RING_CAPACITY;
  config.schemaId = EVENTS_RING_SCHEMA;
  config.recordSize = sizeof(loggerEventRecord);
  config.persistMode = RING_FILE_PERSIST_IMMEDIATE;

  ringFileHandle_t* handle = NULL;
  esp_err_t result = ringFileCreate(EVENTS_RING_PATH, &config, &handle);

  if (result == RING_FILE_STORE_ERR_ALREADY_EXISTS)
  {
    ringFileOpenConfig_t openConfig;
    memset(&openConfig, 0, sizeof openConfig);
    openConfig.expectedSchemaId = EVENTS_RING_SCHEMA;
    openConfig.expectedRecordSize = sizeof(loggerEventRecord);
    openConfig.readOnly = false;
    openConfig.persistMode = RING_FILE_PERSIST_IMMEDIATE;

    result = ringFileOpen(EVENTS_RING_PATH, &openConfig, &handle);
  }

  if (result == RING_FILE_STORE_ERR_SCHEMA_MISMATCH)
  {
    LOGGER_LOGW(tag, "events.rfs was written with another record layout: rebuilding it empty");

    if (handle != NULL)
    {
      ringFileClose(handle);
      handle = NULL;
    }

    (void)unlink(EVENTS_RING_PATH);
    (void)ringFileBreakStaleLock(EVENTS_RING_PATH);
    result = ringFileCreate(EVENTS_RING_PATH, &config, &handle);
  }

  if ((result != ESP_OK) || (handle == NULL))
  {
    if (result == ESP_OK)
    {
      result = ESP_FAIL;
    }

    if (result != s_lastOpenError)
    {
      LOGGER_LOGW(tag, "events.rfs could not be opened: %s", esp_err_to_name(result));
      s_lastOpenError = result;
    }

    return false;
  }

  s_handle = handle;

  ringFileInfo_t info;
  memset(&info, 0, sizeof info);
  result = ringFileGetInfo(s_handle, &info);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "could not inspect events.rfs: %s", esp_err_to_name(result));
    ringFileClose(s_handle);
    s_handle = NULL;
    return false;
  }

  //-- The file header owns its capacity. Resize an older events ring rather
  //-- than silently keeping a different number of records.
  if (info.capacity != EVENTS_RING_CAPACITY)
  {
    result = ringFileResize(s_handle, EVENTS_RING_CAPACITY);

    if (result != ESP_OK)
    {
      LOGGER_LOGE(tag, "could not resize events.rfs to 50 records: %s", esp_err_to_name(result));
      ringFileClose(s_handle);
      s_handle = NULL;
      return false;
    }
  }

  if (info.capacity != EVENTS_RING_CAPACITY)
  {
    result = ringFileGetInfo(s_handle, &info);

    if (result != ESP_OK)
    {
      LOGGER_LOGE(tag, "could not reinspect events.rfs: %s", esp_err_to_name(result));
      ringFileClose(s_handle);
      s_handle = NULL;
      return false;
    }
  }

  if (!readNewestEventTimestamp())
  {
    ringFileClose(s_handle);
    s_handle = NULL;
    return false;
  }

  s_lastOpenError = ESP_OK;
  LOGGER_LOGI(tag, "event ring ready: %" PRIu32 " of %" PRIu32 " records retained", info.count,
              info.capacity);
  return true;
}

//-- Persists one queued event under its real wall-clock age. The timestamp
//-- watermark keeps events strictly increasing, including events reported in
//-- the same second and events queued before SNTP. The handle is owned by
//-- this task alone.
static bool persistEvent(const loggerEventItem* item)
{
  if (s_handle == NULL)
  {
    return false;
  }

  uint32_t ageTicks = xTaskGetTickCount() - item->queuedTick;
  uint32_t ageSeconds = ageTicks / configTICK_RATE_HZ;
  time_t wall = time(NULL) - (time_t)ageSeconds;
  uint64_t timeStamp;

  if (!buildEventTimestamp(wall, &timeStamp))
  {
    return false;
  }

  if ((s_lastEventTimestamp != 0u) && (timeStamp <= s_lastEventTimestamp))
  {
    if (!nextEventTimestamp(s_lastEventTimestamp, &timeStamp))
    {
      LOGGER_LOGE(tag, "could not allocate a unique event timestamp");
      return false;
    }
  }

  loggerEventRecord record;
  memset(&record, 0, sizeof record);
  snprintf(record.subsystem, sizeof record.subsystem, "%s", item->subsystem);
  snprintf(record.reason, sizeof record.reason, "%s", item->reason);

  esp_err_t result = ringFileAdd(s_handle, timeStamp, &record);

  if (result == RING_FILE_STORE_ERR_NOT_NEWER)
  {
    //-- A retained ring can have a newer timestamp after a clock correction.
    //-- Edit is the component's backfill path; the watermark normally makes
    //-- this fallback unnecessary, but it keeps a corrected clock harmless.
    result = ringFileEdit(s_handle, timeStamp, &record);
  }

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "could not append event: %s", esp_err_to_name(result));
    return false;
  }

  s_lastEventTimestamp = timeStamp;
  return true;
}

//-- Watches the receiver for a substantial absence of telegrams: one event
//-- when the last accepted record ages beyond the staleness window (or when
//-- no record has arrived since boot) and one when the flow returns.
static void checkTelegramAbsence(void)
{
  loggerReceiverStatus status;
  loggerReceiverGetStatus(&status);

  bool stale = false;
  uint32_t absenceMs = 0u;

  if (status.receiverRunning)
  {
    if (status.state == LOGGER_RECEIVER_STALE)
    {
      stale = true;
      absenceMs = status.lastAcceptedAgeMs;
    }
    else if ((status.state == LOGGER_RECEIVER_AWAITING_DATA) &&
             (status.uptimeMs > status.staleAfterMs))
    {
      stale = true;
      absenceMs = status.uptimeMs;
    }
  }

  if (stale && !s_lastReceiverStale)
  {
    loggerEventsLog("receiver", "no telegram accepted %" PRIu32 "s", absenceMs / 1000u);
  }
  else if (status.receiverRunning && !stale && s_lastReceiverStale)
  {
    loggerEventsLog("receiver", "telegram flow restored");
  }

  s_lastReceiverStale = stale;
}

//-- The single writer of events.rfs: waits for the volume and the clock,
//-- then serves the queue and the absence watch for the whole run.
static void eventsTask(void* argument)
{
  (void)argument;

  //-- Phase 1: wait until the store has completed its mount and ring opens.
  while (!s_volumeReady)
  {
    vTaskDelay(pdMS_TO_TICKS(EVENTS_VOLUME_WAIT_MS));
  }

  //-- Phase 2: open the ring, retrying quietly while storage is unavailable.
  while (!openEventsRing())
  {
    vTaskDelay(pdMS_TO_TICKS(EVENTS_OPEN_RETRY_MS));
  }

  //-- Phase 3: events reported before the first SNTP sync carry no real
  //-- date yet; they stay in the queue until the clock is trustworthy.
  while (time(NULL) < (time_t)EVENTS_CLOCK_SYNCED_EPOCH)
  {
    vTaskDelay(pdMS_TO_TICKS(EVENTS_CLOCK_WAIT_MS));
  }

  s_lastAbsenceTick = xTaskGetTickCount();

  //-- Phase 4: serve the queue and watch for a telegram absence. One item is
  //-- handled per iteration; a ready queue returns immediately, so a burst
  //-- is drained without an artificial delay.
  for (;;)
  {
    loggerEventItem item;

    if (xQueueReceive(s_queue, &item, pdMS_TO_TICKS(250)) == pdPASS)
    {
      if (item.flushGeneration != 0u)
      {
        //-- A newer flush request supersedes an older timed-out one. Its
        //-- generation prevents a late completion from waking the wrong
        //-- waiter; the persistent semaphore is never deleted by the writer.
        if (item.flushGeneration == s_flushGeneration)
        {
          xSemaphoreGive(s_flushDone);
        }
      }
      else
      {
        (void)persistEvent(&item);
      }
    }

    if ((xTaskGetTickCount() - s_lastAbsenceTick) >= pdMS_TO_TICKS(EVENTS_ABSENCE_CHECK_MS))
    {
      s_lastAbsenceTick = xTaskGetTickCount();
      checkTelegramAbsence();
    }
  }
}

esp_err_t loggerEventsStart(void)
{
  if (s_queue != NULL)
  {
    return ESP_OK; //-- already started
  }

  s_queue = xQueueCreate(EVENTS_QUEUE_DEPTH, sizeof(loggerEventItem));
  s_flushDone = xSemaphoreCreateBinary();
  s_flushMutex = xSemaphoreCreateMutex();

  if ((s_queue == NULL) || (s_flushDone == NULL) || (s_flushMutex == NULL))
  {
    if (s_queue != NULL)
    {
      vQueueDelete(s_queue);
      s_queue = NULL;
    }

    if (s_flushDone != NULL)
    {
      vSemaphoreDelete(s_flushDone);
      s_flushDone = NULL;
    }

    if (s_flushMutex != NULL)
    {
      vSemaphoreDelete(s_flushMutex);
      s_flushMutex = NULL;
    }

    return ESP_ERR_NO_MEM;
  }

  s_flushGeneration = 0u;

  BaseType_t created = xTaskCreate(eventsTask, "eventsLog", EVENTS_TASK_STACK_BYTES, NULL,
                                   EVENTS_TASK_PRIORITY, NULL);

  if (created != pdPASS)
  {
    vQueueDelete(s_queue);
    s_queue = NULL;
    vSemaphoreDelete(s_flushDone);
    s_flushDone = NULL;
    vSemaphoreDelete(s_flushMutex);
    s_flushMutex = NULL;
    return ESP_ERR_NO_MEM;
  }

  return ESP_OK;
}

void loggerEventsVolumeReady(void)
{
  s_volumeReady = true;
}

void loggerEventsRecord(const char* subsystem, const char* reason)
{
  if (s_queue == NULL)
  {
    return;
  }

  loggerEventItem item;
  memset(&item, 0, sizeof item);
  snprintf(item.subsystem, sizeof item.subsystem, "%s", (subsystem != NULL) ? subsystem : "?");
  snprintf(item.reason, sizeof item.reason, "%s", (reason != NULL) ? reason : "");
  item.queuedTick = xTaskGetTickCount();

  if (xQueueSend(s_queue, &item, 0) != pdPASS)
  {
    LOGGER_LOGW(tag, "event queue full; dropped %s event", item.subsystem);
  }
}

bool loggerEventsFlushAndWait(uint32_t timeoutMs)
{
  if ((s_queue == NULL) || (s_flushDone == NULL) || (s_flushMutex == NULL))
  {
    return false;
  }

  TickType_t timeout = pdMS_TO_TICKS(timeoutMs);

  //-- Flush callers are serialised. The generation and persistent semaphore
  //-- make a timeout safe even if the writer completes the old request late.
  if (xSemaphoreTake(s_flushMutex, timeout) != pdPASS)
  {
    return false;
  }

  s_flushGeneration = (s_flushGeneration == 0xFFFFFFFFu) ? 1u : s_flushGeneration + 1u;
  uint32_t generation = s_flushGeneration;

  while (xSemaphoreTake(s_flushDone, 0) == pdPASS)
  {
    //-- Discard a completion left by an earlier timed-out request.
  }

  loggerEventItem item;
  memset(&item, 0, sizeof item);
  item.flushGeneration = generation;

  TickType_t started = xTaskGetTickCount();

  if (xQueueSend(s_queue, &item, timeout) != pdPASS)
  {
    xSemaphoreGive(s_flushMutex);
    return false;
  }

  TickType_t elapsed = xTaskGetTickCount() - started;
  TickType_t remaining = (elapsed < timeout) ? (timeout - elapsed) : 0u;
  bool completed = (xSemaphoreTake(s_flushDone, remaining) == pdPASS);

  xSemaphoreGive(s_flushMutex);
  return completed;
}

//-- Reads the retained ring without taking the writer's lock. A short-lived
//-- read-only handle lets the HTTP task inspect the committed records while
//-- the events task remains the only writer. The iterator starts at the
//-- oldest record so the SPA does not have to reverse the array.
esp_err_t loggerEventsListRecords(loggerEventsRecordVisitor visitor, void* userData)
{
  if (visitor == NULL)
  {
    return ESP_ERR_INVALID_ARG;
  }

  ringFileOpenConfig_t openConfig;
  memset(&openConfig, 0, sizeof openConfig);
  openConfig.expectedSchemaId = EVENTS_RING_SCHEMA;
  openConfig.expectedRecordSize = sizeof(loggerEventRecord);
  openConfig.readOnly = true;
  openConfig.persistMode = RING_FILE_PERSIST_IMMEDIATE;

  ringFileHandle_t* handle = NULL;
  esp_err_t result = ringFileOpen(EVENTS_RING_PATH, &openConfig, &handle);

  if (result != ESP_OK)
  {
    return result;
  }

  loggerEventFullRecord entry;
  ringFileIterator_t iterator;
  memset(&entry, 0, sizeof entry);
  memset(&iterator, 0, sizeof iterator);

  result = ringFileIteratorBegin(handle, &iterator, RING_FILE_ITER_OLDEST, NULL, &entry);
  bool stopped = false;

  while (result == ESP_OK)
  {
    //-- A damaged fixed-width field must not run past its storage boundary
    //-- when the JSON builder treats it as a C string.
    entry.event.subsystem[sizeof entry.event.subsystem - 1u] = '\0';
    entry.event.reason[sizeof entry.event.reason - 1u] = '\0';

    if (!visitor(entry.keys.timeStamp, entry.event.subsystem, entry.event.reason, userData))
    {
      stopped = true;
      break;
    }

    //-- Keep the HTTP task watchdog-friendly during a full 50-record walk.
    vTaskDelay(1);
    result = ringFileIteratorNext(handle, &iterator, &entry);
  }

  ringFileClose(handle);

  if (stopped)
  {
    return ESP_OK;
  }

  if ((result == RING_FILE_STORE_ERR_ITER_END) || (result == RING_FILE_STORE_ERR_RING_EMPTY))
  {
    return ESP_OK;
  }

  return result;
}

void loggerEventsLog(const char* subsystem, const char* format, ...)
{
  char reason[48];
  const char* actualFormat = (format != NULL) ? format : "";

  va_list args;
  va_start(args, format);
  vsnprintf(reason, sizeof reason, actualFormat, args);
  va_end(args);

  //-- Show the event on the panel log at once: one truncated line, never
  //-- wrapped onto the rows below (issue #104).
  loggerBoardEventLog((subsystem != NULL) ? subsystem : "?", reason);

  //-- Hand the record to the writer task. Before the task exists (or when
  //-- the queue is full) the event is panel-only; that is the honest
  //-- best-effort behaviour of a log.
  loggerEventsRecord(subsystem, reason);
}
