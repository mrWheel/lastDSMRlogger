//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_store.c - hour, day and month smart meter ring file store
//-- Date: 2026-12-12 · Build: 24
//--
//-- The store task owns all ring_file_store work: it mounts the LittleFS
//-- storage partition, removes the ring file of the retired minute store,
//-- breaks any lock file left by an interrupted run, creates the three ring
//-- files on first boot and reopens the retained ones after that. All three
//-- are opened in buffered persistence with a one-record staging buffer.
//-- Every minute the task reads the five meter counters of the most
//-- recently accepted telegram (a reading no telegram published stays 0.0)
//-- and upserts the snapshot into the current hour, day and month record.
//-- Each record also carries the fixed costs the pricing layer accrued for the
//-- ring's period. The three tariff amounts of each ring record
//-- come from the pricing engine's open bucket for the ring's period (the
//-- tariffs component prices every accepted telegram once and fans the
//-- priced slices out to the hour, day and month buckets); a record with
//-- no bucket behind it stores zeros. When the period advances the closed
//-- bucket finalizes the previous row through ringFileUpdateByKey. An
//-- upsert of the same period
//-- updates the active record instead of failing, which keeps reboots and
//-- clock nudges harmless. The task synchronizes all three files at least
//-- once per configured rfs synchronisation interval so the staged records
//-- reach storage; snapshots of one period coalesce in the staging buffers.
//-- The console's populate command feeds historical periods in through
//-- loggerStorePopulateRing(): a semicolon separated csv file from the volume
//-- root, keyed by period and columned by the English consumption names, is
//-- converted back to cumulative readings from the latest accepted telegram.
//-- Legacy OBIS cumulative files remain readable. Missing or blank ti, te, tg
//-- or nc values are computed from the contract (the tariff amounts from the
//-- mean of the two register rates per direction, and the period's fixed
//-- costs). A
//-- mode picks what happens to the records the ring already holds: merge
//-- (default) backfills, overwrite replaces the whole ring and update
//-- only revises stored periods. The console's ring2csv command writes one
//-- ring back to the volume root as a re-importable consumption csv through
//-- loggerStoreRingToCsv().
//--
//-- The SPA's Edit view reads one ring through loggerStoreEditorSnapshot()
//-- (the ring's own bucket order newest first, a content pin and a calendar
//-- key repair preview per row) and revises it through
//-- loggerStoreApplyRingEdits(): the store task rebuilds the complete ring
//-- (repaired keys, edited payloads, draft consumption edits applied newest
//-- to oldest per channel), validates every candidate value, writes it as
//-- a verified journal ring file and publishes it through two atomic
//-- renames, so a failed or interrupted Save always yields the complete old
//-- or the complete new ring (recoverPendingRingEdits() resolves leftovers
//-- at startup, before the rings open). The newest record — the open period
//-- the snapshot upsert rewrites every minute — keeps its amounts read-only;
//-- its stored readings can still anchor the consumption chain for older rows.
//-- ==========================================================================

#include "logger_store.h"
#include "logger_store_amend.h"
#include "logger_store_backup.h"
#include "logger_store_import.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_littlefs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "logger_control.h"
#include "logger_events.h"
#include "logger_json_guard.h"
#include "logger_receiver.h"
#include "logger_snapshot_guard.h"
#include "logger_settings.h"
#include "ring_file_store.h"

static const char* tag = "meterStore";

//-- The editor snapshots and saves carve a handful of record-sized arrays
//-- at once. They are only touched by task code, so they live in PSRAM
//-- whenever it can carry them and fall back to the internal heap when it
//-- cannot (the pattern the receiver and the web component already use):
//-- the internal heap keeps carrying the network stacks and the UART
//-- restart after a forwarding burst.
static void* storeAllocateZeroed(size_t count, size_t itemSize)
{
  void* buffer = heap_caps_calloc(count, itemSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  if (buffer == NULL)
  {
    buffer = calloc(count, itemSize);
  }

  return buffer;
}

//-- Ring files on the LittleFS volume of the storage partition. The block
//-- size is the one the storage partition image is built with (see the
//-- littlefs build step); it scales the volume block count for the wear
//-- estimate.
#define STORE_PARTITION_LABEL "storage"
#define STORE_MOUNT_POINT "/rfs"
#define STORE_LITTLEFS_BLOCK_SIZE 4096u

//-- The ring file of the retired per-minute store; it has no reader
//-- anymore and is removed from the volume when it is still present.
#define STORE_LEGACY_RING_PATH STORE_MOUNT_POINT "/meter.rfs"

//-- Record layout version marker on the volume. The ring files store the
//-- payload as raw bytes, so a firmware that changed the *meaning* of a
//-- field cannot tell its records from the old ones by size alone (the
//-- tariff amounts moved from one per tariff to one per direction of the
//-- energy, which kept the struct's floats; adding the network costs field
//-- made it nine). The store task compares
//-- this marker after mounting: a volume that does not carry the marker of
//-- the current layout gets its three ring files rebuilt empty (the
//-- retained periods return through the console's populate command). Bump
//-- the version with every payload change, name change included.
#define STORE_LAYOUT_MARKER_PATH STORE_MOUNT_POINT "/ringlayout.ver"
#define STORE_RECORD_LAYOUT_VERSION 3u

//-- Buffered persistence: the minute snapshots of a period coalesce in RAM
//-- until the ring synchronises (its interval, a new period, a console or
//-- restart sync, or a clean close). The library writes through immediately
//-- with one staging slot, so there are two: the open and the closing period.
#define STORE_PENDING_RECORDS 2u

//-- One snapshot per minute: it refreshes the current record of all three
//-- rings with the latest counters of the newest accepted telegram.
#define STORE_RECORD_INTERVAL_MS 60000u

//-- ring_file_store documents at least 8 KB of stack for any task driving
//-- the component; the extra headroom covers the console formatting too.
#define STORE_TASK_STACK_BYTES 12288
#define STORE_TASK_PRIORITY 3

//-- System-time floor for a usable wall clock; before the first SNTP sync
//-- the clock still sits at the 1970 epoch and cannot name a period.
#define STORE_CLOCK_SYNCED_EPOCH 1700000000

//-- The tariff amounts of a record with no pricing engine behind them stay
//-- zero: the engine (the tariffs component) is registered at boot, and a
//-- store that never met one stores honest zeros instead of demo figures.

//-- One snapshot coalesces into a single staged record per ring, so one
//-- synchronisation commits at most one slot image per ring plus the
//-- file-system metadata those writes commit (a pair per file). The block
//-- figures feed the settings view's wear estimate and are deliberately
//-- rounded up. The flash cycle rating is the datasheet minimum of the
//-- ESP32-S3 embedded flash.
#define STORE_SYNC_DATA_BLOCKS_PER_RING 1u
#define STORE_SYNC_METADATA_BLOCKS_PER_RING 2u
#define STORE_FLASH_WRITE_CYCLES 100000u

//-- Pricing hooks filling the tariff amounts of every snapshot record; set
//-- once at boot (see loggerStoreSetPricingHooks). The engine itself lives
//-- in the tariffs component (it owns the tariff table and the manual
//-- fallback prices); the store reaches it through these pointers.
static loggerStorePricingHooks pricingHooks;

//-- Manual synchronisation request (the console's sync command): the flag
//-- forces the next snapshot to commit all rings regardless of the interval,
//-- the semaphore wakes the store task from its minute sleep so the commit
//-- lands at once instead of on the next minute boundary.
static SemaphoreHandle_t storeWakeSem;
static volatile bool syncRequested = false;
//-- The ring a ring-scoped sync request forces (-1: no ring-scoped request
//-- pending; the plain request above commits every ring).
static volatile int8_t syncForcedRing = -1;

//-- Completion token of a synchronisation (the console's restart waits on
//-- it): the store task gives it after every commit of all three rings, so
//-- a waiter learns the staged records have really reached storage.
static SemaphoreHandle_t syncDoneSem;

//-- Locks of the editor transactions (see the RFS history editor section):
//-- storeAccessMutex guards the live handles through the rare moments the
//-- store task closes one (a Save publishes a replacement ring); every walk
//-- of a ring (console, SPA, editor snapshot) holds it, so a walk never
//-- runs against a handle that was just closed. storeWriterMutex serialises
//-- the whole-ring writers against each other: the editor Save and the
//-- populate import never edit one ring at the same time. Both are taken in
//-- that order (writer, then access) and only by tasks that may block.
static SemaphoreHandle_t storeAccessMutex;
static SemaphoreHandle_t storeWriterMutex;

//-- Editor Save jobs: the public entry hands the parsed request to the
//-- store task (the rings' owner) through this queue and waits on the job's
//-- completion token, so a Save never races the minute snapshot (the store
//-- task runs the whole transaction between two snapshots).
static QueueHandle_t editorQueue;

//-- Imports run on the store task too: a task of their own took so much
//-- internal RAM that the ring library could no longer allocate its slot
//-- directory. Its queue holds pointers to the callers' jobs.
static QueueHandle_t importQueue;

//-- System file removal (the console's confirmed delete of a live ring
//-- file): systemRemovePending names a request the store task picks up
//-- between two snapshots (the wake semaphore pulls the task out of its
//-- minute sleep), systemRemoveDoneSem releases the waiting console and
//-- systemRemoveOutcome / systemRemoveReason carry the answer. One
//-- console holds the slot, so one request at a time is enough.
static volatile bool systemRemovePending = false;
static volatile loggerMeterRing_t systemRemoveRing;
static SemaphoreHandle_t systemRemoveDoneSem;
static volatile esp_err_t systemRemoveOutcome;

//-- The failure detail of the last system file removal, copied to the
//-- waiting console's reason buffer when the store task answers. A fixed
//-- buffer keeps a late answer from ever writing into a caller stack
//-- frame the wait already gave up on.
static char systemRemoveReason[160];

//-- Ring file upload (the API's complete-file replacement, issue #93):
//-- ringUploadPending names a request the store task picks up between two
//-- snapshots (the wake semaphore pulls the task out of its minute sleep),
//-- ringUploadRing / ringUploadData / ringUploadLength carry the uploaded
//-- bytes (a heap copy the store task frees when it answers), ringUploadDoneSem
//-- releases the waiting HTTP handler and ringUploadRecords / ringUploadReason
//-- carry the answer. One web control slot serves the upload, so one request
//-- at a time is enough.
#define STORE_UPLOAD_MAX_BYTES 16384u
static volatile bool ringUploadPending = false;
static volatile loggerMeterRing_t ringUploadRing;
static char* ringUploadData;
static size_t ringUploadLength;
static SemaphoreHandle_t ringUploadDoneSem;
static volatile esp_err_t ringUploadOutcome;
static uint32_t ringUploadRecords;
static char ringUploadReason[224];

//-- The bound the upload waits for the store task's answer: the publication
//-- itself waits up to 60 s for the store writer locks (an editor Save or
//-- an import in flight), plus the write, the verification and the rename.
#define RING_UPLOAD_TIMEOUT_MS 90000u

//-- The one-minute write freeze a removed ring file gets: until the
//-- deadline the store neither reopens nor commits that ring, so the
//-- operator can upload a replacement over the SMB share. The deadline
//-- is a millisecond stamp on the store task's tick clock, 0 when the
//-- ring is not frozen (or the freeze expired and the ring reopened).
#define STORE_SYSTEM_FREEZE_MS 60000u
static uint64_t ringFreezeUntilMs[LOGGER_RING_COUNT];

void loggerStoreSetPricingHooks(const loggerStorePricingHooks* hooks)
{
  if (hooks == NULL)
  {
    memset(&pricingHooks, 0, sizeof pricingHooks);
    return;
  }

  pricingHooks = *hooks;
}

//-- --------------------------------------------------------------------------
//-- The three rings
//-- --------------------------------------------------------------------------

//-- One table entry per aggregation period. centuryModulus strips the
//-- component's century digits from the stored usedKey so callers see the
//-- plain wall-clock key ("YYMMDDhh", "YYMMDD" or "YYMM"). The handles are
//-- owned by the store task and only replaced at open time.
typedef struct
{
  const char* name;         //-- selector name used by console and SPA
  const char* path;         //-- ring file on the mounted volume
  const char* schemaId;     //-- ring_file_store file type
  uint32_t maxRecords;      //-- ring capacity
  uint64_t centuryModulus;  //-- 10 to the number of key digits
  ringFileHandle_t* handle; //-- NULL while the ring is not open
} MeterRing;

//-- The hours and days capacities carry one slot beyond the displayed
//-- window: the newest record is the open period (72 closed hours plus the
//-- running hour, 46 closed days plus the running day), and the graphs drop
//-- the oldest record (it has no predecessor to difference against), so the
//-- windows plot exactly 72 hours and 46 days.
static MeterRing rings[LOGGER_RING_COUNT] = {
    {"hours", STORE_MOUNT_POINT "/hours.rfs", RING_FILE_SCHEMA_YYMMDDHH, 73u, 100000000ULL, NULL},
    {"days", STORE_MOUNT_POINT "/days.rfs", RING_FILE_SCHEMA_YYMMDD, 47u, 1000000ULL, NULL},
    //-- Thirty-seven months: the newest twelve periods, their 12- and
    //-- 24-month comparison partners, and one older baseline for the
    //-- per-period consumption differences.
    {"months", STORE_MOUNT_POINT "/months.rfs", RING_FILE_SCHEMA_YYMM, 37u, 10000ULL, NULL},
};

//-- True once the store task has the volume mounted with all three rings
//-- open (the startup path unregisters the mount again when a ring refuses
//-- to open). Consumers read this flag instead of a ring handle: a ring
//-- whose system file was removed under its one-minute freeze stays closed
//-- while the volume — and everything served from it — stays available.
static volatile bool volumeMounted = false;

const char* loggerStoreRingName(loggerMeterRing_t ring)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT))
  {
    return "unknown";
  }

  return rings[ring].name;
}

bool loggerStoreRingFromName(const char* name, loggerMeterRing_t* outRing)
{
  if ((name == NULL) || (outRing == NULL) || (name[0] == '\0'))
  {
    return false;
  }

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    if (strcasecmp(name, rings[ring].name) == 0)
    {
      *outRing = ring;
      return true;
    }
  }

  //-- The console spelling for the monthly ring drops the plural s.
  if (strcasecmp(name, "month") == 0)
  {
    *outRing = LOGGER_RING_MONTHS;
    return true;
  }

  return false;
}

//-- Resolves a volume file name (with or without the mount point) to the
//-- ring whose live ring file it is. The three ring files are the system
//-- files: littlefs refuses to unlink them while the store task holds
//-- them open (EBUSY), so the console's delete asks one more question
//-- before releasing and removing one through the store task. False for
//-- NULL, the empty string and any other name.
static bool systemFileRingFromName(const char* fileName, loggerMeterRing_t* outRing)
{
  if ((fileName == NULL) || (outRing == NULL) || (fileName[0] == '\0'))
  {
    return false;
  }

  const char* base = strrchr(fileName, '/');
  base = (base != NULL) ? base + 1 : fileName;

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    const char* slash = strrchr(rings[ring].path, '/');
    const char* ringFile = (slash != NULL) ? slash + 1 : rings[ring].path;

    if (strcasecmp(base, ringFile) == 0)
    {
      *outRing = ring;
      return true;
    }
  }

  return false;
}

bool loggerStoreIsSystemFile(const char* fileName)
{
  loggerMeterRing_t ring;
  return systemFileRingFromName(fileName, &ring);
}

//-- --------------------------------------------------------------------------
//-- Reading the five meter counters out of the latest accepted telegram
//-- --------------------------------------------------------------------------

//-- OBIS codes of the wanted measurements. Gas lives on 0-1:24.2.1 in the
//-- Dutch DSMR profiles and on 0-1:24.2.3 in the Belgian eMUCs profile, so
//-- both are collected and the first one published wins. The last entry is
//-- the meter's tariff indicator (001/002): it is not a counter and never
//-- lands in the record, it only names the tariff whose prices value the
//-- snapshot's amounts.
#define STORE_WANTED_COUNT 7

static const char* const wantedObis[STORE_WANTED_COUNT] = {
    "1-0:1.8.1", "1-0:1.8.2", "1-0:2.8.1", "1-0:2.8.2", "0-1:24.2.1", "0-1:24.2.3", "0-0:96.14.0"};

//-- The wanted codes up to (but excluding) this index are the cumulative
//-- counters; the last one is the tariff indicator (an indicator code, not
//-- a counter, so the never-negative rule does not apply to it).
#define STORE_WANTED_COUNTER_COUNT 6u

typedef struct
{
  float values[STORE_WANTED_COUNT];
  bool found[STORE_WANTED_COUNT];

  //-- Set when the telegram published a counter as a negative number: the
  //-- P1 port never does that, so the caller refuses the whole scan. The
  //-- OBIS is copied here for the warning the caller logs outside the
  //-- receive-side lock.
  bool counterNegative;
  char negativeObis[LOGGER_SNAPSHOT_OBIS_MAX];
} MeterFieldScan;

//-- Inspect callback: copies the first numeric value published per wanted
//-- OBIS code. A counter published negative is flagged and never copied (a
//-- P1 port never publishes one; normalised histories arrive through the
//-- populate import instead). Runs while the receive-side lock is held, so
//-- it only reads.
static bool collectMeterFields(const loggerTelegramRecord* record, void* userData)
{
  MeterFieldScan* scan = (MeterFieldScan*)userData;

  for (uint16_t index = 0u; index < record->meta.fieldCount; index++)
  {
    const loggerFieldSnapshot* field = &record->fields[index];

    if ((field->value[0] == '\0') || field->valueIsText)
    {
      continue;
    }

    for (uint8_t wanted = 0u; wanted < STORE_WANTED_COUNT; wanted++)
    {
      if (!scan->found[wanted] && (strcmp(field->obis, wantedObis[wanted]) == 0))
      {
        const float value = (float)atof(field->value);

        //-- A cumulative counter published negative is not a P1 reading:
        //-- flag the scan (the caller refuses it and logs the copied OBIS)
        //-- and leave the counter unfound.
        if ((wanted < STORE_WANTED_COUNTER_COUNT) && (value < 0.0f))
        {
          scan->counterNegative = true;

          if (scan->negativeObis[0] == '\0')
          {
            snprintf(scan->negativeObis, sizeof scan->negativeObis, "%s", field->obis);
          }
        }
        else
        {
          scan->values[wanted] = value;
          scan->found[wanted] = true;
        }
      }
    }
  }

  return true;
}

//-- Fills the payload counters from the newest retained telegram and reports
//-- the tariff indicator that telegram published (1 or 2; 0 when the meter
//-- names no active tariff, and also 0 when no telegram was inspected).
//-- The gas counter is an exception (issue #84): it comes from the newest
//-- complete frame the receiver saw — accepted or interval-skipped — so a
//-- rarely published gas reading reaches the rings without waiting for the
//-- next accepted telegram. Counters the telegram did not publish stay 0.0;
//-- the return value only reports whether a telegram was inspected. A
//-- telegram publishing a counter negative is refused (the P1 port never
//-- publishes one — only the populate import carries normalised negative
//-- history): the record stays zeroed, the telegram counts as not inspected
//-- and *outRefused is set so the caller can postpone the snapshot instead
//-- of storing zeros.
static bool readLatestMeterCounters(loggerMeterRecord* record, uint8_t* outTariffIndicator,
                                    bool* outRefused)
{
  memset(record, 0, sizeof *record);
  *outTariffIndicator = 0u;
  *outRefused = false;

  loggerTelegramMeta meta;

  if (loggerReceiverListRecords(&meta, 1u) != 1u)
  {
    return false;
  }

  MeterFieldScan scan;
  memset(&scan, 0, sizeof scan);

  if (!loggerReceiverInspectRecord(meta.sequence, collectMeterFields, &scan))
  {
    return false;
  }

  if (scan.counterNegative)
  {
    LOGGER_LOGW(tag,
                "telegram %" PRIu32 " published %s as a negative counter: the P1 port never "
                "does that, the reading is refused for the rings (the raw record stays "
                "retained)",
                meta.sequence, scan.negativeObis);
    *outRefused = true;
    return false;
  }

  record->energyDeliveredTariff1Kwh = scan.values[0];
  record->energyDeliveredTariff2Kwh = scan.values[1];
  record->energyReturnedTariff1Kwh = scan.values[2];
  record->energyReturnedTariff2Kwh = scan.values[3];

  //-- Gas: Dutch code first, Belgian eMUCs code as fallback — but the
  //-- newest gas reading of any complete frame wins (issue #84): the gas
  //-- meter publishes its counter only now and then, so a reading that
  //-- arrived in an interval-skipped (forwarded-only) telegram must still
  //-- reach the rings instead of waiting for the next accepted telegram to
  //-- repeat it. The receiver keeps that reading for every frame it sees.
  loggerGasReading gasReading;

  if (loggerReceiverGetLatestGasReading(&gasReading))
  {
    record->gasDeliveredM3 = (float)gasReading.gasMilliM3 / 1000.0f;
  }
  else
  {
    record->gasDeliveredM3 = scan.found[4] ? scan.values[4] : scan.values[5];
  }

  //-- Tariff indicator: the meter publishes it as 001 or 002 (some also as
  //-- 000). Anything but one or two counts as "no active tariff named".
  if (scan.found[6])
  {
    const int indicator = (int)(scan.values[6] + 0.5f);

    if ((indicator == 1) || (indicator == 2))
    {
      *outTariffIndicator = (uint8_t)indicator;
    }
  }

  return true;
}

//-- --------------------------------------------------------------------------
//-- Wall-clock period key
//-- --------------------------------------------------------------------------

//-- Builds the 14-digit EEYYMMDDhhmmss timestamp from the local wall clock
//-- as ring_file_store expects it. False while the clock has not been set
//-- by SNTP yet: a 1970 epoch period must not enter the rings.
static bool currentTimeStamp(uint64_t* outTimeStamp)
{
  time_t now = time(NULL);

  if (now < (time_t)STORE_CLOCK_SYNCED_EPOCH)
  {
    return false;
  }

  struct tm brokenTime;

  if (localtime_r(&now, &brokenTime) == NULL)
  {
    return false;
  }

  //-- Built as digits (century fixed to 20), not through snprintf: ring
  //-- file timestamps are numeric and any out-of-range digit is refused by
  //-- the component with ESP_ERR_INVALID_ARG at the upsert.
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

//-- Wall-clock key of one ring for a timestamp: the usedKey the component
//-- derives from the timestamp for the ring's file type, with the century
//-- digits stripped ("YYMMDDhh", "YYMMDD" or "YYMM"). False when the
//-- timestamp carries digits the file type refuses.
static bool meterRingKey(const MeterRing* ring, uint64_t timeStamp, uint64_t* outKey)
{
  ringFileGranularity_t granularity = RING_FILE_GRANULARITY_NONE;

  if (ringFileGranularityFromSchemaId(ring->schemaId, &granularity) != ESP_OK)
  {
    return false;
  }

  uint64_t usedKey = 0u;

  if (ringFileTimeStampToUsedKey(timeStamp, granularity, &usedKey) != ESP_OK)
  {
    return false;
  }

  *outKey = usedKey % ring->centuryModulus;
  return true;
}

//-- --------------------------------------------------------------------------
//-- Network and transport costs
//-- --------------------------------------------------------------------------

//-- The nc of an imported row without one: the contract's fixed costs of the
//-- period, zero when it configures none.
static float importedFixedCosts(loggerMeterRing_t ring, uint64_t timeStamp)
{
  uint64_t ringKey = 0u;
  double euro = 0.0;

  if ((pricingHooks.periodFixedCosts != NULL) && meterRingKey(&rings[ring], timeStamp, &ringKey) &&
      pricingHooks.periodFixedCosts(ring, ringKey, &euro))
  {
    return (float)euro;
  }

  return 0.0f;
}

//-- The contract's import, export and gas price for an imported row without
//-- amounts, at the start of its period. A price the contract does not give
//-- leaves that amount at zero and is reported.
static void importedRates(loggerMeterRing_t ring, uint64_t timeStamp, float rates[3])
{
  uint64_t ringKey = 0u;

  rates[0] = NAN;
  rates[1] = NAN;
  rates[2] = NAN;

  if ((pricingHooks.periodRates == NULL) || !meterRingKey(&rings[ring], timeStamp, &ringKey) ||
      !pricingHooks.periodRates(ring, ringKey, rates))
  {
    LOGGER_LOGW(tag, "import: no complete contract price for a period, amounts left at zero");
  }
}

//-- The amount of an imported quantity without one: an unknown price adds
//-- nothing and flags the row, unless there was nothing to price.
static float importedAmount(float quantity, float rate, bool* unpriced)
{
  if (isnan(rate))
  {
    *unpriced = *unpriced || (quantity > 0.0f);
    return 0.0f;
  }

  return quantity * rate;
}

//-- Records that a row's amounts are not the measured ones.
static void markImportedRow(loggerMeterRing_t ring, uint64_t timeStamp, bool unpriced)
{
  uint64_t ringKey = 0u;

  if ((pricingHooks.markImported != NULL) && meterRingKey(&rings[ring], timeStamp, &ringKey))
  {
    pricingHooks.markImported(ring, ringKey, unpriced);
  }
}

//-- --------------------------------------------------------------------------
//-- Ring file life cycle
//-- --------------------------------------------------------------------------

//-- Backfills missing monthly periods after a capacity change or the first
//-- snapshot. The definition is below the calendar-key helpers.
static esp_err_t supplementMonthsRing(MeterRing* ring, ringFileHandle_t* handle);

//-- Moves a ring file that is about to be rebuilt to its backup name. False
//-- leaves the file where it is; the caller must then not touch it.
static bool keepRingFile(const MeterRing* ring)
{
  char backup[64];

  (void)ringFileBreakStaleLock(ring->path);

  if (!loggerStoreBackupFile(ring->path, STORE_RECORD_LAYOUT_VERSION, backup, sizeof backup))
  {
    LOGGER_LOGE(tag, "no backup of %s could be made: the file is left as it is", ring->path);
    loggerEventsLog("littlefs", "%s backup failed, ring not rebuilt", ring->name);
    return false;
  }

  if (backup[0] != '\0')
  {
    LOGGER_LOGW(tag, "ring file %s kept as %s", ring->path, backup);
    loggerEventsLog("littlefs", "%s ring kept as backup before rebuild", ring->name);
  }

  return true;
}

//-- Opens one ring read-write: created empty on first boot, reopened with
//-- its retained records after that, always buffered with a one-record
//-- staging buffer. False when the ring could not be opened.
static bool openMeterRing(MeterRing* ring)
{
  //-- Right after a reset no live handle can exist, so a lock file left by
  //-- a run that never reached ringFileClose() is stale and must go.
  if (ringFileBreakStaleLock(ring->path) == ESP_OK)
  {
    LOGGER_LOGI(tag, "removed a stale %s ring lock from an interrupted run", ring->name);
  }

  ringFileConfig_t config;
  memset(&config, 0, sizeof config);
  config.maxRecords = ring->maxRecords;
  config.schemaId = ring->schemaId;
  config.recordSize = sizeof(loggerMeterRecord);
  config.persistMode = RING_FILE_PERSIST_BUFFERED;
  config.maxPendingRecords = STORE_PENDING_RECORDS;

  ringFileHandle_t* handle = NULL;
  esp_err_t result = ringFileCreate(ring->path, &config, &handle);

  if (result == RING_FILE_STORE_ERR_ALREADY_EXISTS)
  {
    ringFileOpenConfig_t openConfig;
    memset(&openConfig, 0, sizeof openConfig);
    openConfig.expectedSchemaId = ring->schemaId;
    openConfig.expectedRecordSize = sizeof(loggerMeterRecord);
    openConfig.readOnly = false;
    openConfig.persistMode = RING_FILE_PERSIST_BUFFERED;
    openConfig.maxPendingRecords = STORE_PENDING_RECORDS;

    result = ringFileOpen(ring->path, &openConfig, &handle);
  }

  //-- A retained file written by a firmware whose loggerMeterRecord had a
  //-- different layout cannot be read back (the schema id and the record
  //-- size both live in the file header). Rebuild such a file empty once,
  //-- like a ring whose capacity changed: the console's populate command
  //-- fills it again.
  if (result == RING_FILE_STORE_ERR_SCHEMA_MISMATCH)
  {
    LOGGER_LOGW(tag,
                "ring file %s was written with another record layout: rebuilding it empty "
                "(re-run populate to fill it)",
                ring->path);
    handle = NULL;

    if (!keepRingFile(ring))
    {
      return false;
    }

    result = ringFileCreate(ring->path, &config, &handle);
  }

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "could not open ring file %s: %s", ring->path, esp_err_to_name(result));
    loggerEventsLog("littlefs", "%s open failed: %s", ring->name, esp_err_to_name(result));
    return false;
  }

  ringFileInfo_t info;
  memset(&info, 0, sizeof info);

  if (ringFileGetInfo(handle, &info) == ESP_OK)
  {
    LOGGER_LOGI(tag,
                "ring file %s ready: file type '%s', %" PRIu32 " of %" PRIu32 " records retained",
                ring->path, info.schemaId, info.count, info.capacity);
  }

  //-- A ring file keeps the capacity it was created with in its header. The
  //-- monthly ring is resized through the component's verified transaction so
  //-- the retained history survives the 25-to-37-record migration; the other
  //-- rings keep the established empty-rebuild migration path.
  if ((info.capacity != 0u) && (info.capacity != ring->maxRecords))
  {
    if (ring == &rings[LOGGER_RING_MONTHS])
    {
      LOGGER_LOGI(tag, "resizing ring file %s from %" PRIu32 " to %" PRIu32 " records", ring->path,
                  info.capacity, ring->maxRecords);
      result = ringFileResize(handle, ring->maxRecords);

      if (result == ESP_OK)
      {
        result = ringFileGetInfo(handle, &info);
      }

      if ((result != ESP_OK) || (info.capacity != ring->maxRecords))
      {
        LOGGER_LOGE(tag, "could not resize ring file %s: %s", ring->path,
                    (result == ESP_OK) ? "capacity mismatch" : esp_err_to_name(result));
        loggerEventsLog("littlefs", "%s resize failed", ring->name);
        ringFileClose(handle);
        return false;
      }

      LOGGER_LOGI(tag, "ring file %s resized: %" PRIu32 " of %" PRIu32 " records retained",
                  ring->path, info.count, info.capacity);
    }
    else
    {
      LOGGER_LOGW(tag,
                  "ring file %s was built for %" PRIu32 " records but the ring now retains %" PRIu32
                  ": rebuilding it empty (re-run populate to fill it)",
                  ring->path, info.capacity, ring->maxRecords);
      ringFileClose(handle);
      handle = NULL;

      if (!keepRingFile(ring))
      {
        return false;
      }

      result = ringFileCreate(ring->path, &config, &handle);

      if (result != ESP_OK)
      {
        LOGGER_LOGE(tag, "could not rebuild ring file %s: %s", ring->path, esp_err_to_name(result));
        loggerEventsLog("littlefs", "%s rebuild failed: %s", ring->name, esp_err_to_name(result));
        return false;
      }

      if (ringFileGetInfo(handle, &info) == ESP_OK)
      {
        LOGGER_LOGI(tag,
                    "ring file %s rebuilt: file type '%s', %" PRIu32 " of %" PRIu32
                    " records retained",
                    ring->path, info.schemaId, info.count, info.capacity);
      }
    }
  }

  if (ring == &rings[LOGGER_RING_MONTHS])
  {
    result = supplementMonthsRing(ring, handle);

    if (result != ESP_OK)
    {
      //-- A damaged key sequence or a transient write failure must not take
      //-- the meter store down. The retained records stay available and the
      //-- next snapshot retries the backfill.
      LOGGER_LOGW(tag, "months ring backfill incomplete: %s; retained records kept",
                  esp_err_to_name(result));
    }
  }

  ring->handle = handle;
  return true;
}

//-- Rebuilds the three ring files once when the volume still carries the
//-- records of another payload layout (see STORE_RECORD_LAYOUT_VERSION).
//-- Everything else on the volume — the tariff schedule and the import csv
//-- files — stays untouched.
static bool ensureRingRecordLayout(void)
{
  uint32_t storedVersion = 0u;
  FILE* marker = fopen(STORE_LAYOUT_MARKER_PATH, "rb");

  if (marker != NULL)
  {
    size_t readCount = fread(&storedVersion, sizeof storedVersion, 1u, marker);
    fclose(marker);

    if (readCount != 1u)
    {
      storedVersion = 0u;
    }
  }

  if (storedVersion == STORE_RECORD_LAYOUT_VERSION)
  {
    return true;
  }

  LOGGER_LOGW(tag,
              "ring files carry record layout %u, this firmware stores layout %u: rebuilding the "
              "rings empty (re-run populate to fill them)",
              (unsigned)storedVersion, (unsigned)STORE_RECORD_LAYOUT_VERSION);

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    //-- The marker stays behind, so the next boot tries again.
    if (!keepRingFile(&rings[ring]))
    {
      return false;
    }
  }

  FILE* fresh = fopen(STORE_LAYOUT_MARKER_PATH, "wb");

  if (fresh != NULL)
  {
    uint32_t version = STORE_RECORD_LAYOUT_VERSION;
    (void)fwrite(&version, sizeof version, 1u, fresh);
    fclose(fresh);
  }
  else
  {
    LOGGER_LOGW(tag, "could not write the ring layout marker: the rings rebuild again next boot");
    loggerEventsLog("littlefs", "ring layout marker write failed");
  }

  return true;
}

//-- Takes the editor locks (writer first, then access) with a bounded
//-- wait: false when a lock stayed busy (another whole-ring writer or a
//-- long walk). Releases everything it managed to take before failing.
static bool storeTakeLocks(TickType_t timeout)
{
  if ((storeWriterMutex == NULL) || (storeAccessMutex == NULL))
  {
    //-- The store task never started (no Init, no rings): nothing to guard.
    return false;
  }

  if (xSemaphoreTake(storeWriterMutex, timeout) != pdTRUE)
  {
    return false;
  }

  if (xSemaphoreTake(storeAccessMutex, timeout) != pdTRUE)
  {
    xSemaphoreGive(storeWriterMutex);
    return false;
  }

  return true;
}

static void storeReleaseLocks(void)
{
  if (storeAccessMutex != NULL)
  {
    xSemaphoreGive(storeAccessMutex);
  }

  if (storeWriterMutex != NULL)
  {
    xSemaphoreGive(storeWriterMutex);
  }
}

//-- Only the plain ring access (walks, exports, snapshots) needs the access
//-- guard; these paths never close a handle, they only read it.
static bool storeTakeAccess(TickType_t timeout)
{
  return ((storeAccessMutex != NULL) && (xSemaphoreTake(storeAccessMutex, timeout) == pdTRUE));
}

static void storeReleaseAccess(void)
{
  if (storeAccessMutex != NULL)
  {
    xSemaphoreGive(storeAccessMutex);
  }
}

//-- Resolves an unfinished editor Save left on the volume by an interrupted
//-- run (power loss between the rename steps): deterministic so recovery
//-- yields either the complete old ring or the complete new one, and it
//-- runs before any ring opens. Defined with the editor section below.
static void recoverPendingRingEdits(void);

//-- --------------------------------------------------------------------------
//-- Startup sweep of the dot files SMB uploads leave behind
//-- --------------------------------------------------------------------------

//-- Upper bound for one volume path while the sweep walks: the mount point
//-- plus the longest file name the volume can carry, with room for the
//-- separator and the terminator.
#define STORE_DOT_PATH_MAX 320

//-- How deep the sweep follows a dot directory before it gives up on the
//-- branch (a warning names what stayed): the store task stack bounds the
//-- recursion, and no real macOS metadata nests deeper than a couple of
//-- levels.
#define STORE_DOT_MAX_DEPTH 12

//-- Recursively deletes one path on the volume: a file is unlinked, a
//-- directory is emptied child by child and then removed, so a dot
//-- directory like a macOS .Trashes folder leaves nothing behind. Only
//-- ever called on paths whose name starts with a dot.
static void removeDotPath(const char* path, int depth)
{
  if (depth > STORE_DOT_MAX_DEPTH)
  {
    LOGGER_LOGW(tag, "dot directory %s nests deeper than %d: left in place", path,
                STORE_DOT_MAX_DEPTH);
    return;
  }

  DIR* dir = opendir(path);

  if (dir == NULL)
  {
    //-- Not a directory (or not openable): a file, unlinked.
    if (unlink(path) != 0)
    {
      LOGGER_LOGW(tag, "dot file %s could not be deleted: errno %d", path, errno);
    }
    else
    {
      LOGGER_LOGI(tag, "dot file %s deleted", path);
    }

    return;
  }

  struct dirent* child;

  while ((child = readdir(dir)) != NULL)
  {
    if (strcmp(child->d_name, ".") == 0 || strcmp(child->d_name, "..") == 0)
    {
      continue;
    }

    char childPath[STORE_DOT_PATH_MAX];
    snprintf(childPath, sizeof childPath, "%s/%s", path, child->d_name);
    removeDotPath(childPath, depth + 1);
  }

  closedir(dir);

  if (rmdir(path) != 0)
  {
    LOGGER_LOGW(tag, "dot directory %s could not be removed: errno %d", path, errno);
  }
  else
  {
    LOGGER_LOGI(tag, "dot directory %s removed", path);
  }
}

//-- Deletes every file and directory whose name starts with a dot from the
//-- mounted volume, recursively: the macOS metadata an SMB upload drags
//-- along (.DS_Store, the ._-prefixed AppleDouble files, .Trashes and
//-- friends) is noise on a 256 KiB volume. Runs once per boot, right after
//-- the mount and before any ring opens.
static void sweepVolumeDotFiles(void)
{
  DIR* dir = opendir(STORE_MOUNT_POINT);

  if (dir == NULL)
  {
    LOGGER_LOGW(tag, "dot file sweep could not open %s: errno %d", STORE_MOUNT_POINT, errno);
    return;
  }

  uint32_t removed = 0u;
  struct dirent* entry;

  while ((entry = readdir(dir)) != NULL)
  {
    if (entry->d_name[0] != '.')
    {
      continue;
    }

    char path[STORE_DOT_PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", STORE_MOUNT_POINT, entry->d_name);
    removeDotPath(path, 1);
    removed++;
  }

  closedir(dir);

  if (removed > 0u)
  {
    LOGGER_LOGI(tag, "startup sweep removed %" PRIu32 " dot file(s)/director(ies) from the volume",
                removed);
  }
}

//-- Mounts LittleFS, sweeps the dot files, clears the retired minute ring
//-- file and opens the three meter rings. False when the volume or any ring
//-- could not be opened; already opened rings are closed again so a retry
//-- starts clean.
static bool openMeterRings(void)
{
  esp_vfs_littlefs_conf_t mountConfig;
  memset(&mountConfig, 0, sizeof mountConfig);
  mountConfig.base_path = STORE_MOUNT_POINT;
  mountConfig.partition_label = STORE_PARTITION_LABEL;
  mountConfig.format_if_mount_failed = true;

  esp_err_t result = esp_vfs_littlefs_register(&mountConfig);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "could not mount LittleFS partition '%s' at %s: %s", STORE_PARTITION_LABEL,
                STORE_MOUNT_POINT, esp_err_to_name(result));
    loggerEventsLog("littlefs", "volume mount failed: %s", esp_err_to_name(result));
    return false;
  }

  LOGGER_LOGI(tag, "mounted LittleFS partition '%s' at %s", STORE_PARTITION_LABEL,
              STORE_MOUNT_POINT);

  //-- Every boot starts by clearing the dot files an SMB upload left on the
  //-- volume (the macOS metadata: .DS_Store, ._-files, .Trashes and
  //-- friends), before any ring or csv file is touched.
  sweepVolumeDotFiles();

  //-- The temporary per-minute store is retired: its ring file and a lock
  //-- it may have left behind no longer belong on the volume.
  (void)ringFileBreakStaleLock(STORE_LEGACY_RING_PATH);

  if (unlink(STORE_LEGACY_RING_PATH) == 0)
  {
    LOGGER_LOGI(tag, "removed the retired minute ring file %s", STORE_LEGACY_RING_PATH);
  }

  //-- Earlier firmware read the contract help from the volume; it is built
  //-- into the firmware now. The LittleFS VFS has no access(): just unlink.
  static const char* const retiredHelp[] = {STORE_MOUNT_POINT "/contractHelp_en.md",
                                            STORE_MOUNT_POINT "/contractHelp_nl.md"};

  for (size_t index = 0; index < (sizeof retiredHelp / sizeof retiredHelp[0]); index++)
  {
    if (unlink(retiredHelp[index]) == 0)
    {
      LOGGER_LOGI(tag, "removed the retired help file %s", retiredHelp[index]);
    }
    else if (errno != ENOENT)
    {
      LOGGER_LOGW(tag, "the retired help file %s could not be removed", retiredHelp[index]);
    }
  }

  //-- Without a backup the old rings must not be opened or written.
  if (!ensureRingRecordLayout())
  {
    esp_vfs_littlefs_unregister(STORE_PARTITION_LABEL);
    return false;
  }

  //-- An editor Save interrupted by a power loss leaves its journal and
  //-- backup behind: resolve them before the rings open (and before any
  //-- automatic rebuild or resizing could meet them unawares).
  recoverPendingRingEdits();

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    if (!openMeterRing(&rings[ring]))
    {
      for (loggerMeterRing_t opened = LOGGER_RING_HOURS; opened < ring; opened++)
      {
        ringFileClose(rings[opened].handle);
        rings[opened].handle = NULL;
      }

      esp_vfs_littlefs_unregister(STORE_PARTITION_LABEL);
      return false;
    }
  }

  //-- The mount and the three rings are up: from here on the volume stays
  //-- published, even while one ring's system file is removed under its
  //-- freeze (the ring reopens by itself when the freeze expires).
  volumeMounted = true;

  //-- The event writer may now open events.rfs beside the three meter rings.
  //-- It waits for this signal, so it cannot race the store's mount sequence.
  loggerEventsVolumeReady();
  return true;
}

//-- --------------------------------------------------------------------------
//-- Newest-first list for the console and the SPA
//-- --------------------------------------------------------------------------

//-- Full stored record as ring_file_store returns it: the two automatic key
//-- fields followed by the caller payload.
typedef struct
{
  ringFileKeyFields_t keys;
  loggerMeterRecord meter;
} MeterRingEntry;

//-- Walks one ring from the newest retained record to the oldest, handing
//-- every record to the visitor on the caller's task. A concurrent snapshot
//-- upsert invalidates the cursor: the walk then begins again from the
//-- newest and skips every key already emitted (keys strictly decrease as
//-- the walk ages), so the list stays complete and duplicate-free while the
//-- store task keeps writing.
esp_err_t loggerStoreListRecords(loggerMeterRing_t ring, loggerStoreRecordVisitor visitor,
                                 void* userData)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT))
  {
    return ESP_ERR_INVALID_ARG;
  }

  MeterRing* active = &rings[ring];

  //-- The access guard keeps the walk off a handle an editor Save is about
  //-- to close for its rename swap.
  if (!storeTakeAccess(pdMS_TO_TICKS(60000)))
  {
    return ESP_ERR_INVALID_STATE;
  }

  ringFileHandle_t* handle = active->handle;

  if (handle == NULL)
  {
    storeReleaseAccess();
    return ESP_ERR_INVALID_STATE;
  }

  MeterRingEntry entry;
  ringFileIterator_t iterator;
  memset(&entry, 0, sizeof entry);
  memset(&iterator, 0, sizeof iterator);

  uint32_t emitted = 0u;
  uint64_t lastEmittedKey = 0u;
  esp_err_t result = ringFileIteratorBegin(handle, &iterator, RING_FILE_ITER_NEWEST, NULL, &entry);

  while (result == ESP_OK)
  {
    if ((emitted == 0u) || (entry.keys.usedKey < lastEmittedKey))
    {
      lastEmittedKey = entry.keys.usedKey;
      emitted++;

      //-- The usedKey carries the component's century digits: hand the
      //-- visitor the plain wall-clock period key of this ring.
      if (!visitor(entry.keys.usedKey % active->centuryModulus, &entry.meter, userData))
      {
        storeReleaseAccess();
        return ESP_OK;
      }
    }

    if (emitted > (active->maxRecords * 2u))
    {
      //-- Safety net against a pathological invalidate/re-begin cycle.
      LOGGER_LOGW(tag, "%s ring list walk abandoned after %" PRIu32 " entries", active->name,
                  emitted);
      storeReleaseAccess();
      return ESP_FAIL;
    }

    //-- A full ring walk is flash-read heavy: the component inspects every
    //-- slot per step. Hand the cpu to the idle task after each record so
    //-- the task watchdog keeps its reset while a console or web listing
    //-- walks all buckets.
    vTaskDelay(1);

    result = ringFileIteratorPrevious(handle, &iterator, &entry);

    if (result == RING_FILE_STORE_ERR_ITER_INVALIDATED)
    {
      result = ringFileIteratorBegin(handle, &iterator, RING_FILE_ITER_NEWEST, NULL, &entry);
    }
  }

  storeReleaseAccess();

  if ((result != RING_FILE_STORE_ERR_ITER_END) && (result != RING_FILE_STORE_ERR_RING_EMPTY))
  {
    LOGGER_LOGW(tag, "%s ring list walk stopped after %" PRIu32 " records: %s", active->name,
                emitted, esp_err_to_name(result));
    return result;
  }

  return ESP_OK;
}

//-- ==========================================================================
//-- RFS history editor (the SPA's Edit view)
//--
//-- One Save is a whole-ring transaction: the store task walks the ring,
//-- rebuilds a complete candidate (repaired keys, edited payloads), writes
//-- it to a journal ring file, verifies it on storage and only then swaps
//-- the live file for the journal through two renames (live -> backup,
//-- journal -> live). LittleFS renames are atomic, so every crash moment
//-- leaves a volume state that startup recovery can resolve to either the
//-- complete old ring or the complete new one. The newest record — the open
//-- period the logger rewrites with every snapshot — is locked: the editor
//-- shows it and refuses to edit it, so a Save never fights the snapshot
//-- and saved corrections to closed periods stay (only a late slice, gas
//-- lagging into an earlier period, adds to such a row; its checksum then
//-- flags a stale editor Save).
//-- ==========================================================================

//-- Volume companions of one ring file during a Save.
#define EDITOR_JOURNAL_SUFFIX LOGGER_STORE_JOURNAL_SUFFIX
#define EDITOR_BACKUP_SUFFIX LOGGER_STORE_BACKUP_SUFFIX
#define EDITOR_PATH_BYTES 320

//-- Readable name of a ring_file_store result code, defined with the
//-- populate import below and reused for the editor's failure reasons.
static const char* importErrName(esp_err_t err);

//-- Bounds of the typed SPA API: at most this many records per ring (the
//-- largest ring capacity with headroom for the staged record).
#define EDITOR_MAX_ENTRIES 80u
//-- The Edit view validates consumption against the period represented by
//-- the selected ring, rather than against one global maximum.
static float editorMaxConsumption(loggerMeterRing_t ring)
{
  if (ring == LOGGER_RING_HOURS)
  {
    return 20.0f;
  }

  if (ring == LOGGER_RING_DAYS)
  {
    return 200.0f;
  }

  return 2000.0f;
}

#define EDITOR_MAX_AMOUNT 99999.99f

//-- Seconds of grace the newest key may sit ahead of the device clock
//-- before the anchor is called untrustworthy (per ring granularity).
#define EDITOR_ANCHOR_GRACE_HOURS_S 7200
#define EDITOR_ANCHOR_GRACE_DAYS_S (2 * 86400)
#define EDITOR_ANCHOR_GRACE_MONTHS_S (62 * 86400)

//-- The five payload readings behind their channel index, so the editor
//-- loops over channels instead of naming each field.
static float* editorChannelField(loggerMeterRecord* record, uint32_t channel)
{
  switch (channel)
  {
  case 0u:
    return &record->energyDeliveredTariff1Kwh;
  case 1u:
    return &record->energyDeliveredTariff2Kwh;
  case 2u:
    return &record->energyReturnedTariff1Kwh;
  case 3u:
    return &record->energyReturnedTariff2Kwh;
  default:
    return &record->gasDeliveredM3;
  }
}

static const float* editorChannelFieldConst(const loggerMeterRecord* record, uint32_t channel)
{
  return editorChannelField((loggerMeterRecord*)record, channel);
}

//-- The three tariff amounts behind their index (import, export, gas).
static float* editorAmountField(loggerMeterRecord* record, uint32_t amount)
{
  switch (amount)
  {
  case 0u:
    return &record->tariffAmountImportEuro;
  case 1u:
    return &record->tariffAmountExportEuro;
  default:
    return &record->tariffAmountGasEuro;
  }
}

//-- The payload field a channel names for the validation messages.
static const char* editorChannelName(uint32_t channel)
{
  static const char* const names[LOGGER_STORE_EDITOR_CHANNELS] = {"Import T1", "Import T2",
                                                                  "Export T1", "Export T2", "gas"};

  return (channel < LOGGER_STORE_EDITOR_CHANNELS) ? names[channel] : "channel";
}

static uint8_t editorKeyDigits(loggerMeterRing_t ring)
{
  return (ring == LOGGER_RING_HOURS) ? 8u : ((ring == LOGGER_RING_DAYS) ? 6u : 4u);
}

static ringFileGranularity_t editorGranularity(loggerMeterRing_t ring)
{
  return (ring == LOGGER_RING_HOURS) ? RING_FILE_GRANULARITY_HOUR
                                     : ((ring == LOGGER_RING_DAYS) ? RING_FILE_GRANULARITY_DAY
                                                                   : RING_FILE_GRANULARITY_MONTH);
}

//-- Splits a wall-clock period key into its date parts (the digits the
//-- ring's schema names; the months ring has no day or hour digits and the
//-- days ring no hour). False for impossible digits (month 0 or 13, day 0
//-- or 32, hour 24 ..) — a day that is not valid for its month is caught
//-- separately through the component's timestamp validation.
static bool editorKeyParts(loggerMeterRing_t ring, uint64_t key, unsigned* outYear2,
                           unsigned* outMonth, unsigned* outDay, unsigned* outHour)
{
  const uint8_t digits = editorKeyDigits(ring);
  uint64_t rest = key;

  unsigned hour = 0u;
  unsigned day = 1u;

  if (digits == 8u)
  {
    hour = (unsigned)(rest % 100u);
    rest /= 100u;
  }

  if (digits >= 6u)
  {
    day = (unsigned)(rest % 100u);
    rest /= 100u;
  }

  unsigned month = (unsigned)(rest % 100u);
  unsigned year2 = (unsigned)(rest / 100u);

  if ((year2 > 99u) || (month < 1u) || (month > 12u) || (day < 1u) || (day > 31u) || (hour > 23u))
  {
    return false;
  }

  *outYear2 = year2;
  *outMonth = month;
  *outDay = day;
  *outHour = hour;
  return true;
}

//-- The 14-digit ring timestamp of a period key (minute and second always
//-- zero padding, the day defaults to 01 and the hour to 00 where the ring
//-- has no such digits — the spelling the populate import already uses).
static bool editorKeyToTimeStamp(loggerMeterRing_t ring, uint64_t key, uint64_t* outTimeStamp)
{
  unsigned year2 = 0u;
  unsigned month = 0u;
  unsigned day = 0u;
  unsigned hour = 0u;

  if (!editorKeyParts(ring, key, &year2, &month, &day, &hour))
  {
    return false;
  }

  uint64_t timeStamp = 20u;
  timeStamp = (timeStamp * 100u) + year2;
  timeStamp = (timeStamp * 100u) + month;
  timeStamp = (timeStamp * 100u) + day;
  timeStamp = (timeStamp * 100u) + hour;
  timeStamp = timeStamp * 10000u;

  uint64_t probeUsedKey = 0u;

  if (ringFileTimeStampToUsedKey(timeStamp, editorGranularity(ring), &probeUsedKey) != ESP_OK)
  {
    //-- The component names the exact rules (century 20, real day of the
    //-- month including leap years): a key it refuses is malformed.
    return false;
  }

  *outTimeStamp = timeStamp;
  return true;
}

//-- True when the ring's schema accepts the key as a period label.
static bool editorKeyLegal(loggerMeterRing_t ring, uint64_t key)
{
  uint64_t timeStamp = 0u;
  return editorKeyToTimeStamp(ring, key, &timeStamp);
}

//-- The broken-down local wall clock an anchor key stands for. The months
//-- anchor rides the 15th at noon and the days anchor noon itself, so the
//-- daylight-saving shifts (which sit in the small hours) can never push
//-- the probe into the neighbouring month or day.
static bool editorAnchorTime(loggerMeterRing_t ring, uint64_t anchorKey, time_t* outTime,
                             struct tm* outTm)
{
  unsigned year2 = 0u;
  unsigned month = 0u;
  unsigned day = 0u;
  unsigned hour = 0u;

  if (!editorKeyParts(ring, anchorKey, &year2, &month, &day, &hour))
  {
    return false;
  }

  struct tm brokenTime;
  memset(&brokenTime, 0, sizeof brokenTime);
  brokenTime.tm_year = (int)(100u + year2);
  brokenTime.tm_mon = (int)month - 1;
  brokenTime.tm_mday = (ring == LOGGER_RING_MONTHS) ? 15 : (int)day;
  brokenTime.tm_hour =
      (ring == LOGGER_RING_MONTHS) ? 12 : ((ring == LOGGER_RING_DAYS) ? 12 : (int)hour);
  brokenTime.tm_isdst = -1;

  time_t anchorTime = mktime(&brokenTime);

  if (anchorTime == (time_t)-1)
  {
    return false;
  }

  if (localtime_r(&anchorTime, outTm) == NULL)
  {
    return false;
  }

  *outTime = anchorTime;
  return true;
}

//-- The expected key sequence for count records ending at the anchor:
//-- expected[i] names the period of the row at snapshot position i (newest
//-- first). The hours ring steps the anchor's unix time back one hour per
//-- row, so the sequence reproduces the device's daylight-saving behaviour
//-- exactly (the skipped spring-forward hour and the coalesced
//-- fall-back hour — the logger's existing collision policy). The days
//-- ring steps whole days from local noon, the months ring steps calendar
//-- months. False (with the reason) when the anchor cannot be trusted or
//-- the sequence would put two rows in the same period (a repeated local
//-- hour that the hour schema cannot represent side by side).
static bool editorExpectedSequence(loggerMeterRing_t ring, uint64_t anchorKey, uint32_t count,
                                   uint64_t* outKeys, char* outReason, size_t reasonSize)
{
  if (count == 0u)
  {
    return true;
  }

  if (!editorKeyLegal(ring, anchorKey))
  {
    snprintf(outReason, reasonSize,
             "the newest record carries a malformed period key (%llu): the calendar anchor "
             "cannot be trusted",
             (unsigned long long)anchorKey);
    return false;
  }

  time_t anchorTime = 0u;
  struct tm anchorTm;

  if (!editorAnchorTime(ring, anchorKey, &anchorTime, &anchorTm))
  {
    snprintf(outReason, reasonSize, "the newest period key cannot be resolved to a local date");
    return false;
  }

  time_t now = time(NULL);

  if (now >= (time_t)STORE_CLOCK_SYNCED_EPOCH)
  {
    const time_t grace = (ring == LOGGER_RING_HOURS)
                             ? EDITOR_ANCHOR_GRACE_HOURS_S
                             : ((ring == LOGGER_RING_DAYS) ? EDITOR_ANCHOR_GRACE_DAYS_S
                                                           : EDITOR_ANCHOR_GRACE_MONTHS_S);

    if ((anchorTime - now) > grace)
    {
      snprintf(outReason, reasonSize,
               "the newest record names a period far ahead of the device clock: the clock or the "
               "newest key is not trustworthy");
      return false;
    }
  }

  const uint8_t digits = editorKeyDigits(ring);

  for (uint32_t index = 0u; index < count; index++)
  {
    struct tm probe = anchorTm;
    time_t probeTime;

    if (ring == LOGGER_RING_MONTHS)
    {
      probe.tm_mon = anchorTm.tm_mon - (int)index;
      probe.tm_isdst = -1;
      probeTime = mktime(&probe);

      if (probeTime == (time_t)-1)
      {
        snprintf(outReason, reasonSize, "the expected month sequence could not be derived");
        return false;
      }
    }
    else
    {
      const time_t stepSeconds =
          (ring == LOGGER_RING_HOURS) ? ((time_t)index * 3600) : ((time_t)index * 86400);
      probeTime = anchorTime - stepSeconds;
    }

    struct tm probeTm;

    if (localtime_r(&probeTime, &probeTm) == NULL)
    {
      snprintf(outReason, reasonSize, "the expected period sequence could not be derived");
      return false;
    }

    uint64_t expected = (uint64_t)(probeTm.tm_year - 100) * 100u + (uint64_t)(probeTm.tm_mon + 1);

    if (digits >= 6u)
    {
      expected = expected * 100u + (uint64_t)probeTm.tm_mday;
    }

    if (digits == 8u)
    {
      expected = expected * 100u + (uint64_t)probeTm.tm_hour;
    }

    outKeys[index] = expected;

    if ((index > 0u) && (expected == outKeys[index - 1u]))
    {
      snprintf(outReason, reasonSize,
               "the local hour repeats across the daylight-saving transition: the ring schema "
               "cannot name both occurrences (the logger coalesces them into one record)");
      return false;
    }
  }

  return true;
}

//-- FNV-1a over the stored record bytes (the two key fields plus the
//-- payload): the content pin the Save carries back to detect a record
//-- that changed since the snapshot.
static uint32_t editorChecksum(const MeterRingEntry* entry)
{
  const uint8_t* bytes = (const uint8_t*)entry;
  uint32_t hash = 2166136261u;

  for (size_t index = 0u; index < sizeof *entry; index++)
  {
    hash ^= bytes[index];
    hash *= 16777619u;
  }

  return hash;
}

//-- The editor walk of one ring: the retained records in the ring's own
//-- bucket order, newest first, the staging buffer included. Unlike the
//-- console walk it never filters on a decreasing key (a corrupt key must
//-- stay visible, it is what the repair is for). One uninterrupted walk hands
//-- out every record once, staged ones included, so a walk that a write
//-- invalidates starts over instead of merging two passes.
static esp_err_t editorWalkRing(loggerMeterRing_t ring, MeterRingEntry* entries, bool* outStaged,
                                uint32_t maxEntries, uint32_t* outCount, uint32_t* outCapacity)
{
  MeterRing* active = &rings[ring];
  ringFileHandle_t* handle = active->handle;

  *outCount = 0u;
  *outCapacity = active->maxRecords;

  if (handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  ringFileInfo_t info;
  memset(&info, 0, sizeof info);

  if (ringFileGetInfo(handle, &info) == ESP_OK)
  {
    *outCapacity = info.capacity;
  }

  const uint32_t capacity = (*outCapacity > 0u) ? *outCapacity : active->maxRecords;
  MeterRingEntry entry;
  ringFileIterator_t iterator;
  memset(&entry, 0, sizeof entry);
  memset(&iterator, 0, sizeof iterator);

  esp_err_t result = ringFileIteratorBegin(handle, &iterator, RING_FILE_ITER_NEWEST, NULL, &entry);
  uint32_t steps = 0u;

  while (result == ESP_OK)
  {
    uint32_t slot = 0u;
    bool staged = (ringFileIteratorGetSlot(handle, &iterator, &slot) == ESP_OK) &&
                  (slot == RING_FILE_SLOT_STAGED);

    if (*outCount >= maxEntries)
    {
      LOGGER_LOGW(tag, "%s editor walk truncated at %" PRIu32 " records", active->name, *outCount);
      break;
    }

    entries[*outCount] = entry;

    if (outStaged != NULL)
    {
      outStaged[*outCount] = staged;
    }

    (*outCount)++;

    steps++;

    if (steps > ((capacity + 2u) * 3u))
    {
      LOGGER_LOGW(tag, "%s editor walk abandoned after %" PRIu32 " steps", active->name, steps);
      return ESP_FAIL;
    }

    vTaskDelay(1);

    result = ringFileIteratorPrevious(handle, &iterator, &entry);

    if (result == RING_FILE_STORE_ERR_ITER_INVALIDATED)
    {
      *outCount = 0u;
      result = ringFileIteratorBegin(handle, &iterator, RING_FILE_ITER_NEWEST, NULL, &entry);
    }
  }

  if ((result != RING_FILE_STORE_ERR_ITER_END) && (result != RING_FILE_STORE_ERR_RING_EMPTY))
  {
    LOGGER_LOGW(tag, "%s editor walk stopped after %" PRIu32 " records: %s", active->name,
                *outCount, esp_err_to_name(result));
    return result;
  }

  return ESP_OK;
}

//-- A monthly ring can be shorter than its capacity after the 25-to-37
//-- migration, after an import, or immediately after the first snapshot.
//-- Add the missing calendar periods without changing any retained payload.
//-- Each missing period inherits the readings of the nearest older retained
//-- period (or the oldest retained period at the tail), so its calculated use
//-- is zero and an existing period keeps its original difference to the next
//-- retained period. Energy amounts start at zero; the fixed network amount
//-- of the baseline month is retained for the synthetic monthly record.
static esp_err_t supplementMonthsRing(MeterRing* ring, ringFileHandle_t* handle)
{
  ringFileInfo_t info;
  esp_err_t result = ringFileGetInfo(handle, &info);

  if (result != ESP_OK)
  {
    return result;
  }

  //-- An empty ring gets its first real reading before it is backfilled;
  //-- copying a zero or a stale payload into 37 months would invent history.
  if ((info.count == 0u) || (info.count >= info.capacity))
  {
    return ESP_OK;
  }

  if (info.capacity != ring->maxRecords)
  {
    return ESP_ERR_INVALID_STATE;
  }

  const uint32_t capacity = info.capacity;
  MeterRingEntry* existing = storeAllocateZeroed(capacity, sizeof *existing);
  bool* present = storeAllocateZeroed(capacity, sizeof *present);
  uint32_t* source = storeAllocateZeroed(capacity, sizeof *source);
  uint64_t* expectedKeys = storeAllocateZeroed(capacity, sizeof *expectedKeys);
  esp_err_t outcome = ESP_ERR_NO_MEM;

  if ((existing == NULL) || (present == NULL) || (source == NULL) || (expectedKeys == NULL))
  {
    goto cleanup;
  }

  MeterRingEntry entry;
  ringFileIterator_t iterator;
  memset(&entry, 0, sizeof entry);
  memset(&iterator, 0, sizeof iterator);

  uint32_t count = 0u;
  result = ringFileIteratorBegin(handle, &iterator, RING_FILE_ITER_NEWEST, NULL, &entry);

  if (result == RING_FILE_STORE_ERR_RING_EMPTY)
  {
    outcome = ESP_OK;
    goto cleanup;
  }

  while (result == ESP_OK)
  {
    if (count >= capacity)
    {
      outcome = ESP_ERR_INVALID_SIZE;
      goto cleanup;
    }

    existing[count++] = entry;
    result = ringFileIteratorPrevious(handle, &iterator, &entry);
  }

  if ((result != RING_FILE_STORE_ERR_ITER_END) || (count == 0u) || (count >= capacity))
  {
    outcome = (result == RING_FILE_STORE_ERR_ITER_END) ? ESP_OK : result;
    goto cleanup;
  }

  char anchorProblem[128];
  const uint64_t anchorKey = existing[0].keys.usedKey % ring->centuryModulus;

  if (!editorExpectedSequence(LOGGER_RING_MONTHS, anchorKey, capacity, expectedKeys, anchorProblem,
                              sizeof anchorProblem))
  {
    LOGGER_LOGW(tag, "months backfill anchor rejected: %s", anchorProblem);
    outcome = ESP_ERR_INVALID_STATE;
    goto cleanup;
  }

  //-- Map the retained keys onto the expected newest-first calendar sequence.
  //-- Gaps are allowed, but duplicates, reordered keys and unknown keys are
  //-- left for the editor's explicit repair instead of being overwritten here.
  uint32_t nextPosition = 0u;

  for (uint32_t index = 0u; index < count; index++)
  {
    const uint64_t key = existing[index].keys.usedKey % ring->centuryModulus;
    uint32_t position = nextPosition;

    while ((position < capacity) && (expectedKeys[position] != key))
    {
      position++;
    }

    if (position >= capacity)
    {
      outcome = ESP_ERR_INVALID_STATE;
      goto cleanup;
    }

    present[position] = true;
    source[position] = index;
    nextPosition = position + 1u;
  }

  uint32_t added = 0u;

  for (uint32_t position = 0u; position < capacity; position++)
  {
    if (present[position])
    {
      continue;
    }

    uint64_t timeStamp = 0u;

    if (!editorKeyToTimeStamp(LOGGER_RING_MONTHS, expectedKeys[position], &timeStamp))
    {
      outcome = ESP_ERR_INVALID_ARG;
      goto cleanup;
    }

    //-- Recheck the key immediately before writing. This keeps the operation
    //-- idempotent if a staged record became visible during the walk.
    const uint64_t usedKey = (20ULL * ring->centuryModulus) + expectedKeys[position];
    MeterRingEntry stored;
    result = ringFileReadByKey(handle, usedKey, &stored);

    if (result == ESP_OK)
    {
      continue;
    }

    if (result != RING_FILE_STORE_ERR_KEY_NOT_FOUND)
    {
      outcome = result;
      goto cleanup;
    }

    uint32_t older = position + 1u;

    while ((older < capacity) && !present[older])
    {
      older++;
    }

    const loggerMeterRecord* baseline =
        (older < capacity) ? &existing[source[older]].meter : &existing[count - 1u].meter;
    loggerMeterRecord record = *baseline;

    record.tariffAmountImportEuro = 0.0f;
    record.tariffAmountExportEuro = 0.0f;
    record.tariffAmountGasEuro = 0.0f;

    //-- A contract's amounts are accrued, never copied to another month.
    double unused = 0.0;

    if ((pricingHooks.periodFixedCosts != NULL) &&
        pricingHooks.periodFixedCosts(LOGGER_RING_MONTHS, anchorKey, &unused))
    {
      record.networkCostsEuro = 0.0f;
    }

    result = ringFileEdit(handle, timeStamp, &record);

    if (result != ESP_OK)
    {
      outcome = result;
      goto cleanup;
    }

    added++;
  }

  result = ringFileGetInfo(handle, &info);

  if ((result != ESP_OK) || (info.count != capacity))
  {
    outcome = (result == ESP_OK) ? ESP_ERR_INVALID_STATE : result;
    goto cleanup;
  }

  LOGGER_LOGI(tag, "months ring backfilled: %" PRIu32 " missing record(s) added", added);
  outcome = ESP_OK;

cleanup:
  free(existing);
  free(present);
  free(source);
  free(expectedKeys);
  return outcome;
}

esp_err_t loggerStoreEditorSnapshot(loggerMeterRing_t ring, loggerStoreEditorMeta* outMeta,
                                    loggerStoreEditorRecord* outRecords, uint32_t maxRecords,
                                    uint32_t* outCount)
{
  if ((ring >= LOGGER_RING_COUNT) || (outMeta == NULL) || (outCount == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  memset(outMeta, 0, sizeof *outMeta);
  *outCount = 0u;

  if (rings[ring].handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  if (!storeTakeAccess(pdMS_TO_TICKS(60000)))
  {
    return ESP_ERR_INVALID_STATE;
  }

  MeterRingEntry* entries = storeAllocateZeroed(EDITOR_MAX_ENTRIES, sizeof *entries);
  bool* stagedFlags = storeAllocateZeroed(EDITOR_MAX_ENTRIES, sizeof *stagedFlags);
  uint64_t* expectedKeys = storeAllocateZeroed(EDITOR_MAX_ENTRIES, sizeof *expectedKeys);
  esp_err_t outcome = ESP_ERR_NO_MEM;

  if ((entries != NULL) && (stagedFlags != NULL) && (expectedKeys != NULL))
  {
    uint32_t capacity = 0u;
    outcome =
        editorWalkRing(ring, entries, stagedFlags, EDITOR_MAX_ENTRIES, &outMeta->count, &capacity);
    outMeta->capacity = capacity;
    outMeta->storeRunning = true;

    uint64_t timeStamp = 0u;
    outMeta->clockSynced = currentTimeStamp(&timeStamp);

    if (outMeta->clockSynced)
    {
      (void)meterRingKey(&rings[ring], timeStamp, &outMeta->openPeriodKey);
    }

    uint64_t anchorKey =
        (outMeta->count > 0u) ? (entries[0].keys.usedKey % rings[ring].centuryModulus) : 0u;

    outMeta->anchorOk =
        editorExpectedSequence(ring, anchorKey, outMeta->count, expectedKeys,
                               outMeta->anchorProblem, sizeof outMeta->anchorProblem);

    if ((outcome == ESP_OK) && (outMeta->count > maxRecords))
    {
      LOGGER_LOGW(tag, "%s editor snapshot truncated: %" PRIu32 " records beyond %" PRIu32,
                  rings[ring].name, outMeta->count - maxRecords, maxRecords);
      outMeta->count = maxRecords;
    }

    for (uint32_t index = 0u; (outcome == ESP_OK) && (index < outMeta->count); index++)
    {
      loggerStoreEditorRecord* row = &outRecords[index];
      const uint64_t key = entries[index].keys.usedKey % rings[ring].centuryModulus;

      memset(row, 0, sizeof *row);
      row->key = key;
      row->timeStamp = entries[index].keys.timeStamp;
      row->record = entries[index].meter;
      row->staged = stagedFlags[index];
      row->checksum = editorChecksum(&entries[index]);
      row->locked = (index == 0u) || (outMeta->clockSynced && (key == outMeta->openPeriodKey));
      row->keyOk = editorKeyLegal(ring, key);

      if (!outMeta->anchorOk)
      {
        //-- No repair preview without a trustworthy anchor: the row keeps
        //-- its key and the Save will only land when no row needs one.
        if (!row->keyOk)
        {
          snprintf(row->keyProblem, sizeof row->keyProblem,
                   "malformed period key: no trustworthy calendar anchor, repair blocked "
                   "(see toolbar note)");
        }
      }
      else if (!row->keyOk)
      {
        row->keyRepair = true;
        row->expectedKey = expectedKeys[index];
        snprintf(row->keyProblem, sizeof row->keyProblem,
                 "malformed period key: the Save will relabel it to %llu",
                 (unsigned long long)expectedKeys[index]);
      }
      else if (key != expectedKeys[index])
      {
        bool duplicate =
            ((index > 0u) && (entries[index - 1u].keys.usedKey == entries[index].keys.usedKey)) ||
            ((index + 1u < outMeta->count) &&
             (entries[index + 1u].keys.usedKey == entries[index].keys.usedKey));

        row->keyRepair = true;
        row->expectedKey = expectedKeys[index];
        snprintf(row->keyProblem, sizeof row->keyProblem,
                 "%s period key: the Save will relabel "
                 "it to %llu",
                 duplicate ? "duplicate" : "out of sequence",
                 (unsigned long long)expectedKeys[index]);
      }
    }

    *outCount = (outcome == ESP_OK) ? outMeta->count : 0u;
  }

  free(entries);
  free(stagedFlags);
  free(expectedKeys);
  storeReleaseAccess();

  return outcome;
}

//-- --------------------------------------------------------------------------
//-- The Save transaction
//-- --------------------------------------------------------------------------

typedef struct
{
  loggerMeterRing_t ring;
  const loggerStoreRowEdit* edits;
  uint32_t editCount;
  uint32_t snapshotCount;
  uint64_t snapshotNewestKey;
  bool force;
  char* outReason;
  size_t reasonSize;
  SemaphoreHandle_t done;
  esp_err_t outcome;
} EditorJob;

//-- One edit lookup result: the request entries for a row position.
typedef struct
{
  bool used;
  bool hasConsumption[LOGGER_STORE_EDITOR_CHANNELS];
  float consumption[LOGGER_STORE_EDITOR_CHANNELS];
  bool hasAmount[LOGGER_STORE_EDITOR_AMOUNTS];
  float amount[LOGGER_STORE_EDITOR_AMOUNTS];
} EditorRowEdits;

static void editorFail(EditorJob* job, esp_err_t err, const char* fmt, ...)
{
  va_list args;
  va_start(args, fmt);

  if ((job->outReason != NULL) && (job->reasonSize > 0u))
  {
    vsnprintf(job->outReason, job->reasonSize, fmt, args);
  }

  va_end(args);
  job->outcome = err;
}

//-- Rounds to the precision the ring stores (three decimals for the kWh
//-- and m³ counters, two for the EUR amounts). roundf() and the browser's
//-- matching half-away-from-zero rule keep negative rebuilt readings equal.
static float editorRound3(float value)
{
  return roundf(value * 1000.0f) / 1000.0f;
}

static float editorRound2(float value)
{
  return roundf(value * 100.0f) / 100.0f;
}

//-- Every commit of a ring's staged rows is announced first, also the ones of
//-- the operator actions that close or replace a ring file.
static void announceCommit(const MeterRing* active)
{
  if (pricingHooks.beforeSync != NULL)
  {
    pricingHooks.beforeSync((loggerMeterRing_t)(active - rings));
  }
}

static bool reopenMeterRing(void* context)
{
  return openMeterRing((MeterRing*)context);
}

//-- The whole Save, on the store task between two snapshots.
static void runEditorJob(EditorJob* job)
{
  MeterRing* active = &rings[job->ring];

  if (!storeTakeLocks(pdMS_TO_TICKS(60000)))
  {
    editorFail(job, ESP_ERR_INVALID_STATE,
               "another store writer (populate import or a Save) is still running; try again");
    return;
  }

  MeterRingEntry* entries = storeAllocateZeroed(EDITOR_MAX_ENTRIES, sizeof *entries);
  EditorRowEdits* rowEdits = storeAllocateZeroed(EDITOR_MAX_ENTRIES, sizeof *rowEdits);
  loggerMeterRecord* draft = storeAllocateZeroed(EDITOR_MAX_ENTRIES, sizeof draft[0]);
  uint64_t* expectedKeys = storeAllocateZeroed(EDITOR_MAX_ENTRIES, sizeof *expectedKeys);
  uint64_t* finalKeys = storeAllocateZeroed(EDITOR_MAX_ENTRIES, sizeof *finalKeys);
  uint64_t* finalKeysTs = storeAllocateZeroed(EDITOR_MAX_ENTRIES, sizeof finalKeysTs[0]);

  if ((entries == NULL) || (rowEdits == NULL) || (draft == NULL) || (expectedKeys == NULL) ||
      (finalKeys == NULL) || (finalKeysTs == NULL))
  {
    editorFail(job, ESP_ERR_NO_MEM, "the editor save ran out of memory");
    goto cleanup;
  }

  uint32_t capacity = 0u;
  uint32_t count = 0u;
  job->outcome = editorWalkRing(job->ring, entries, NULL, EDITOR_MAX_ENTRIES, &count, &capacity);

  if (job->outcome != ESP_OK)
  {
    editorFail(job, job->outcome, "the ring could not be read: %s", importErrName(job->outcome));
    goto cleanup;
  }

  if (count == 0u)
  {
    if (job->editCount > 0u)
    {
      editorFail(job, ESP_ERR_INVALID_STATE,
                 "the ring holds no records to edit; reload the editor");
      goto cleanup;
    }

    job->outcome = ESP_OK;
    goto cleanup;
  }

  //-- Stale snapshot guard: the record count and the newest key name the
  //-- ring the editor saw; a rollover or a new snapshot that moved either
  //-- means the positions (and the baselines the edits lean on) no longer
  //-- line up and the operator has to reload.
  if ((count != job->snapshotCount) ||
      ((entries[0].keys.usedKey % active->centuryModulus) != job->snapshotNewestKey))
  {
    editorFail(job, ESP_ERR_INVALID_STATE,
               "the ring changed while the page was open (new periods arrived or the ring "
               "wrapped); reload the editor and try again");
    goto cleanup;
  }

  //-- The key of the open period the logger keeps rewriting; the row that
  //-- carries it is locked exactly like the newest row.
  uint64_t openKey = 0u;
  uint64_t timeStampNow = 0u;

  if (currentTimeStamp(&timeStampNow))
  {
    (void)meterRingKey(active, timeStampNow, &openKey);
  }

  //-- Map the request onto rows and pin every edited row.
  for (uint32_t index = 0u; index < job->editCount; index++)
  {
    const loggerStoreRowEdit* edit = &job->edits[index];

    if (edit->index >= count)
    {
      editorFail(job, ESP_ERR_INVALID_ARG, "the request names row %lu beyond the ring",
                 (unsigned long)edit->index);
      goto cleanup;
    }

    if (rowEdits[edit->index].used)
    {
      editorFail(job, ESP_ERR_INVALID_ARG, "duplicate edit target for row %lu",
                 (unsigned long)edit->index);
      goto cleanup;
    }

    bool hasConsumptionEdit = false;
    bool hasAmountEdit = false;

    for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
    {
      hasConsumptionEdit = hasConsumptionEdit || edit->hasConsumption[channel];
    }

    for (uint32_t amount = 0u; amount < LOGGER_STORE_EDITOR_AMOUNTS; amount++)
    {
      hasAmountEdit = hasAmountEdit || edit->hasAmount[amount];
    }

    const uint64_t key = entries[edit->index].keys.usedKey % active->centuryModulus;

    //-- A consumption edit changes only the immediately older record, so it
    //-- may use the live row as its anchor. Amount edits still target the
    //-- live row itself and remain locked while the logger owns it.
    if (hasAmountEdit && ((edit->index == 0u) || (key == openKey)))
    {
      editorFail(job, ESP_ERR_INVALID_ARG,
                 "the newest (open-period) record is rewritten by the logger every minute and "
                 "its amounts cannot be edited");
      goto cleanup;
    }

    if (hasConsumptionEdit && (edit->index + 1u < count))
    {
      const uint64_t olderKey = entries[edit->index + 1u].keys.usedKey % active->centuryModulus;

      if (olderKey == openKey)
      {
        editorFail(job, ESP_ERR_INVALID_ARG,
                   "a consumption edit cannot rewrite the live (open-period) record");
        goto cleanup;
      }
    }

    if (edit->checksum != editorChecksum(&entries[edit->index]))
    {
      editorFail(job, ESP_ERR_INVALID_STATE,
                 "record %llu changed since the snapshot; reload the editor and try again",
                 (unsigned long long)key);
      goto cleanup;
    }

    rowEdits[edit->index].used = true;

    for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
    {
      rowEdits[edit->index].hasConsumption[channel] = edit->hasConsumption[channel];
      rowEdits[edit->index].consumption[channel] = edit->consumption[channel];
    }

    for (uint32_t amount = 0u; amount < LOGGER_STORE_EDITOR_AMOUNTS; amount++)
    {
      rowEdits[edit->index].hasAmount[amount] = edit->hasAmount[amount];
      rowEdits[edit->index].amount[amount] = edit->amount[amount];
    }
  }

  //-- Value bounds of the entered numbers (finite, non-negative consumption
  //-- — a zero use carries the older reading forward through a missed
  //-- period — bounded amounts, the decimal precision the ring stores).
  for (uint32_t index = 0u; index < count; index++)
  {
    if (!rowEdits[index].used)
    {
      continue;
    }

    for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
    {
      if (!rowEdits[index].hasConsumption[channel])
      {
        continue;
      }

      const float value = rowEdits[index].consumption[channel];
      const float maximum = editorMaxConsumption(job->ring);

      if (!isfinite(value) || (value < 0.0f) || (value > maximum) ||
          (fabsf(value - editorRound3(value)) > 0.0002f))
      {
        editorFail(job, ESP_ERR_INVALID_ARG,
                   "row %lu %s: the entered use must not be negative (a zero use carries the "
                   "older reading forward through a missed period), with at most three "
                   "decimals, up to %.3f",
                   (unsigned long)index, editorChannelName(channel), (double)maximum);
        goto cleanup;
      }

      if (index + 1u >= count)
      {
        editorFail(job, ESP_ERR_INVALID_ARG,
                   "the oldest record has no older baseline, so its use cannot be edited");
        goto cleanup;
      }
    }

    //-- The SPA displays combined T1+T2 import and export consumption. When
    //-- both registers are present in the chain, apply the same ring-specific
    //-- limit to that displayed total as to each individual register.
    for (uint32_t direction = 0u; direction < 2u; direction++)
    {
      const uint32_t first = direction * 2u;

      if (!rowEdits[index].hasConsumption[first] || !rowEdits[index].hasConsumption[first + 1u])
      {
        continue;
      }

      const float total = editorRound3(rowEdits[index].consumption[first] +
                                       rowEdits[index].consumption[first + 1u]);
      const float maximum = editorMaxConsumption(job->ring);

      if (!isfinite(total) || (total < 0.0f) || (total > maximum))
      {
        editorFail(job, ESP_ERR_INVALID_ARG,
                   "row %lu %s: the combined T1+T2 use must be between 0 and %.3f",
                   (unsigned long)index, (direction == 0u) ? "Import" : "Export", (double)maximum);
        goto cleanup;
      }
    }

    for (uint32_t amount = 0u; amount < LOGGER_STORE_EDITOR_AMOUNTS; amount++)
    {
      if (!rowEdits[index].hasAmount[amount])
      {
        continue;
      }

      const float value = rowEdits[index].amount[amount];

      if (!isfinite(value) || (fabsf(value) > EDITOR_MAX_AMOUNT) ||
          (fabsf(value - editorRound2(value)) > 0.002f))
      {
        editorFail(job, ESP_ERR_INVALID_ARG,
                   "row %lu: a period amount must be a number with at most two decimals, "
                   "between -%.2f and %.2f",
                   (unsigned long)index, (double)EDITOR_MAX_AMOUNT, (double)EDITOR_MAX_AMOUNT);
        goto cleanup;
      }
    }
  }

  //-- The draft: copies of the stored payloads. Consumption edits are
  //-- applied newest to oldest per channel, so the result never depends on
  //-- the order the browser happened to receive the edits in and every
  //-- explicitly requested difference survives as long as the combined
  //-- draft is valid.
  for (uint32_t index = 0u; index < count; index++)
  {
    draft[index] = entries[index].meter;
  }

  for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
  {
    for (uint32_t index = 0u; index + 1u < count; index++)
    {
      if (!rowEdits[index].hasConsumption[channel])
      {
        continue;
      }

      //-- An edit to A's use keeps A's current draft reading and sets the
      //-- immediately older reading to A's reading minus the entered use.
      //-- The step runs on the stored millivalue grid (rounded integers,
      //-- then one final divide): chaining raw float32 subtractions newest
      //-- to oldest drifts enough for the rounding below to collapse two
      //-- adjacent 0.001 steps onto the same stored value, which the
      //-- browser (whose rebuild is exact on the same grid) never shows.
      const long newerM = lroundf(*editorChannelField(&draft[index], channel) * 1000.0f);
      const long useM = lroundf(rowEdits[index].consumption[channel] * 1000.0f);

      *editorChannelField(&draft[index + 1u], channel) = (float)(newerM - useM) / 1000.0f;
    }
  }

  for (uint32_t index = 0u; index < count; index++)
  {
    if (!rowEdits[index].used)
    {
      continue;
    }

    for (uint32_t amount = 0u; amount < LOGGER_STORE_EDITOR_AMOUNTS; amount++)
    {
      if (rowEdits[index].hasAmount[amount])
      {
        *editorAmountField(&draft[index], amount) = rowEdits[index].amount[amount];
      }
    }
  }

  //-- Convert to the persisted representation first, then validate: what
  //-- passes here is exactly what lands on storage.
  for (uint32_t index = 0u; index < count; index++)
  {
    for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
    {
      *editorChannelField(&draft[index], channel) =
          editorRound3(*editorChannelField(&draft[index], channel));
    }

    for (uint32_t amount = 0u; amount < LOGGER_STORE_EDITOR_AMOUNTS; amount++)
    {
      *editorAmountField(&draft[index], amount) =
          editorRound2(*editorAmountField(&draft[index], amount));
    }
  }

  //-- A confirmed [Are you sure?] Save (force) is the operator explicitly
  //-- accepting the reversed candidate: only this check is skipped,
  //-- every pin, bound and locked-row rule above still guards the write.
  //-- Equal readings are valid zero use (a register that did not advance):
  //-- only a reversed pair (the older row above the newer row) fails.
  for (uint32_t channel = 0u; (channel < LOGGER_STORE_EDITOR_CHANNELS) && !job->force; channel++)
  {
    bool advances = false;

    for (uint32_t index = 1u; (index < count) && !advances; index++)
    {
      advances = (*editorChannelFieldConst(&draft[index], channel) !=
                  *editorChannelFieldConst(&draft[0u], channel));
    }

    if (!advances)
    {
      //-- A channel no record ever advanced (an unused tariff register, a
      //-- meter without gas) records no use at all: the view shows the
      //-- channel as unavailable.
      continue;
    }

    //-- The sign of a reading is free: a normalised populate history keeps
    //-- running below zero after an event like a meter exchange, so only
    //-- the reversal is checked here (never-negative is a P1-input
    //-- rule, enforced where the telegrams are read).
    for (uint32_t index = 0u; index + 1u < count; index++)
    {
      const float newer = *editorChannelFieldConst(&draft[index], channel);
      const float older = *editorChannelFieldConst(&draft[index + 1u], channel);
      const uint64_t newerKey = entries[index].keys.usedKey % active->centuryModulus;
      const uint64_t olderKey = entries[index + 1u].keys.usedKey % active->centuryModulus;

      //-- The pair under the locked newest row (the open period the logger
      //-- keeps rewriting) cannot be repaired while it stays locked: the
      //-- editor refuses every edit that leans on that record. It is
      //-- checked again once the period closes instead of blocking the
      //-- Save of all other rows.
      if ((index == 0u) || (newerKey == openKey))
      {
        continue;
      }

      if (older > newer)
      {
        editorFail(job, ESP_ERR_INVALID_ARG,
                   "%s: the reading of %llu is not lower than the reading of %llu "
                   "(cumulative readings must not rise going back in time — a reversal "
                   "marks a meter reset or discontinuity; equal readings are valid "
                   "zero use)",
                   editorChannelName(channel), (unsigned long long)olderKey,
                   (unsigned long long)newerKey);
        goto cleanup;
      }
    }
  }

  //-- The key plan: with a trustworthy anchor the candidate takes the
  //-- expected sequence (a row whose key already matches keeps its exact
  //-- stored timestamp, a mismatching or malformed key is relabeled);
  //-- without one the Save may only land when every stored key is legal
  //-- and unique, keeping the ring as it is.
  const uint64_t anchorKey = entries[0].keys.usedKey % active->centuryModulus;
  char anchorReason[96] = "";
  const bool anchorOk = editorExpectedSequence(job->ring, anchorKey, count, expectedKeys,
                                               anchorReason, sizeof anchorReason);

  if (anchorOk)
  {
    for (uint32_t index = 0u; index < count; index++)
    {
      const uint64_t key = entries[index].keys.usedKey % active->centuryModulus;

      if (key == expectedKeys[index])
      {
        finalKeysTs[index] = entries[index].keys.timeStamp;
      }
      else if (!editorKeyToTimeStamp(job->ring, expectedKeys[index], &finalKeysTs[index]))
      {
        editorFail(job, ESP_ERR_INVALID_ARG, "the proposed key %llu is not a legal period",
                   (unsigned long long)expectedKeys[index]);
        goto cleanup;
      }

      finalKeys[index] = expectedKeys[index];
    }
  }
  else
  {
    bool blocked = false;

    for (uint32_t index = 0u; (index < count) && !blocked; index++)
    {
      const uint64_t key = entries[index].keys.usedKey % active->centuryModulus;
      finalKeys[index] = key;
      finalKeysTs[index] = entries[index].keys.timeStamp;

      if (!editorKeyLegal(job->ring, key))
      {
        editorFail(job, ESP_ERR_INVALID_ARG,
                   "record %llu carries a malformed period key and the calendar anchor is "
                   "unresolved (%s): the Save is blocked until the keys can be repaired",
                   (unsigned long long)key, anchorReason);
        blocked = true;
        break;
      }

      if ((index > 0u) && (key == finalKeys[index - 1u]))
      {
        editorFail(job, ESP_ERR_INVALID_ARG,
                   "duplicate period key %llu cannot be published without a repair: reload "
                   "the editor once the clock is trustworthy",
                   (unsigned long long)key);
        blocked = true;
        break;
      }
    }

    if (blocked)
    {
      goto cleanup;
    }
  }

  //-- Nothing changed at all: answer success without touching storage.
  bool changed = false;

  for (uint32_t index = 0u; (index < count) && !changed; index++)
  {
    changed = (memcmp(&draft[index], &entries[index].meter, sizeof draft[index]) != 0) ||
              (finalKeysTs[index] != entries[index].keys.timeStamp);
  }

  if (!changed)
  {
    job->outcome = ESP_OK;
    goto cleanup;
  }

  //-- The journal: a complete ring file beside the live one, built through
  //-- the ring library with the live ring's own schema and capacity,
  //-- records added oldest to newest (append order keeps the logical
  //-- order), flushed and closed.
  char journalPath[EDITOR_PATH_BYTES];
  char lockPath[EDITOR_PATH_BYTES + 8];
  snprintf(journalPath, sizeof journalPath, "%s%s", active->path, EDITOR_JOURNAL_SUFFIX);

  (void)unlink(journalPath);
  snprintf(lockPath, sizeof lockPath, "%s.lck", journalPath);
  (void)unlink(lockPath);

  ringFileConfig_t journalConfig;
  memset(&journalConfig, 0, sizeof journalConfig);
  journalConfig.maxRecords = (capacity > 0u) ? capacity : active->maxRecords;
  journalConfig.schemaId = active->schemaId;
  journalConfig.recordSize = sizeof(loggerMeterRecord);
  journalConfig.persistMode = RING_FILE_PERSIST_IMMEDIATE;

  ringFileHandle_t* journal = NULL;
  esp_err_t result = ringFileCreate(journalPath, &journalConfig, &journal);

  if (result != ESP_OK)
  {
    editorFail(job, result, "the journal file could not be created: %s", importErrName(result));
    goto cleanup;
  }

  for (uint32_t index = count; index > 0u; index--)
  {
    result = ringFileAdd(journal, finalKeysTs[index - 1u], &draft[index - 1u]);

    if (result != ESP_OK)
    {
      break;
    }
  }

  ringFileClose(journal);
  journal = NULL;

  if (result != ESP_OK)
  {
    (void)unlink(journalPath);
    editorFail(job, result, "the journal ring could not be built: %s", importErrName(result));
    goto cleanup;
  }

  //-- Reopen and verify the complete logical contents before anything is
  //-- published: count, capacity and every key and payload byte.
  ringFileOpenConfig_t openConfig;
  memset(&openConfig, 0, sizeof openConfig);
  openConfig.expectedSchemaId = active->schemaId;
  openConfig.expectedRecordSize = sizeof(loggerMeterRecord);
  openConfig.readOnly = true;

  ringFileHandle_t* verified = NULL;
  result = ringFileOpen(journalPath, &openConfig, &verified);

  if (result != ESP_OK)
  {
    (void)unlink(journalPath);
    editorFail(job, result, "the journal ring could not be reopened for verification: %s",
               importErrName(result));
    goto cleanup;
  }

  ringFileInfo_t journalInfo;
  memset(&journalInfo, 0, sizeof journalInfo);
  bool verifiedOk = (ringFileGetInfo(verified, &journalInfo) == ESP_OK) &&
                    (journalInfo.count == count) &&
                    (journalInfo.capacity == journalConfig.maxRecords);

  if (verifiedOk)
  {
    MeterRingEntry checkEntry;
    ringFileIterator_t checkIterator;
    memset(&checkEntry, 0, sizeof checkEntry);
    memset(&checkIterator, 0, sizeof checkIterator);

    result =
        ringFileIteratorBegin(verified, &checkIterator, RING_FILE_ITER_NEWEST, NULL, &checkEntry);
    uint32_t index = 0u;

    while ((result == ESP_OK) && (index < count))
    {
      //-- The stored usedKey is the ring's own truncation of the full
      //-- timestamp (century included): let the component derive it so the
      //-- check matches the schema's digits for every granularity.
      uint64_t expectedUsedKey = 0u;

      if ((ringFileTimeStampToUsedKey(finalKeysTs[index], editorGranularity(job->ring),
                                      &expectedUsedKey) != ESP_OK) ||
          (checkEntry.keys.usedKey != expectedUsedKey) ||
          (memcmp(&checkEntry.meter, &draft[index], sizeof checkEntry.meter) != 0))
      {
        verifiedOk = false;
        break;
      }

      result = ringFileIteratorPrevious(verified, &checkIterator, &checkEntry);
      index++;
    }

    if ((index != count) || ((result != RING_FILE_STORE_ERR_ITER_END) && (result != ESP_OK)))
    {
      verifiedOk = false;
    }
  }

  ringFileClose(verified);

  if (!verifiedOk)
  {
    (void)unlink(journalPath);
    editorFail(job, ESP_FAIL, "the journal ring did not verify on storage; nothing was changed");
    goto cleanup;
  }

  //-- The publish, still on the store task between two snapshots.
  const char* problem = "";

  announceCommit(active);

  if (loggerStoreSwapRing(active->path, journalPath, &active->handle, reopenMeterRing, active,
                          &problem) != ESP_OK)
  {
    editorFail(job, ESP_FAIL, "%s", problem);
    goto cleanup;
  }

  LOGGER_LOGI(tag, "editor save published the %s ring: %" PRIu32 " record(s)", active->name, count);
  job->outcome = ESP_OK;

cleanup:
  free(entries);
  free(rowEdits);
  free(draft);
  free(expectedKeys);
  free(finalKeys);
  free(finalKeysTs);
  storeReleaseLocks();
}

esp_err_t loggerStoreApplyRingEdits(loggerMeterRing_t ring, const loggerStoreRowEdit* edits,
                                    uint32_t editCount, uint32_t snapshotCount,
                                    uint64_t snapshotNewestKey, bool force, char* outReason,
                                    size_t reasonSize)
{
  if ((ring >= LOGGER_RING_COUNT) || ((editCount > 0u) && (edits == NULL)))
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (editCount > LOGGER_STORE_EDITOR_MAX_EDITS)
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (rings[ring].handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  if ((outReason != NULL) && (reasonSize > 0u))
  {
    outReason[0] = '\0';
  }

  if (editorQueue == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  SemaphoreHandle_t done = xSemaphoreCreateBinary();

  if (done == NULL)
  {
    return ESP_ERR_NO_MEM;
  }

  EditorJob job;
  memset(&job, 0, sizeof job);
  job.ring = ring;
  job.edits = edits;
  job.editCount = editCount;
  job.snapshotCount = snapshotCount;
  job.snapshotNewestKey = snapshotNewestKey;
  job.force = force;
  job.outReason = outReason;
  job.reasonSize = reasonSize;
  job.done = done;
  job.outcome = ESP_FAIL;

  EditorJob* editorJob = &job;

  if (xQueueSend(editorQueue, &editorJob, pdMS_TO_TICKS(5000)) != pdTRUE)
  {
    vSemaphoreDelete(done);
    return ESP_ERR_INVALID_STATE;
  }

  if (storeWakeSem != NULL)
  {
    xSemaphoreGive(storeWakeSem);
  }

  //-- The store task owns the job until it answers. Waiting without a timeout
  //-- keeps the caller stack, edits and outReason alive for the whole job.
  xSemaphoreTake(done, portMAX_DELAY);
  vSemaphoreDelete(done);

  return job.outcome;
}

//-- Resolves the volume companions a Save left behind (see the swap in
//-- runEditorJob): backup + journal means the swap never completed (undo
//-- to the old ring), a lone backup means the new ring was published
//-- (drop the old copy), a lone journal was never published (drop it).
//-- Runs at startup before any ring opens.
static void recoverPendingRingEdits(void)
{
  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    char journalPath[EDITOR_PATH_BYTES];
    char backupPath[EDITOR_PATH_BYTES];
    snprintf(journalPath, sizeof journalPath, "%s%s", rings[ring].path, EDITOR_JOURNAL_SUFFIX);
    snprintf(backupPath, sizeof backupPath, "%s%s", rings[ring].path, EDITOR_BACKUP_SUFFIX);

    struct stat details;
    const bool journal = (stat(journalPath, &details) == 0);
    const bool backup = (stat(backupPath, &details) == 0);

    if (backup && journal)
    {
      //-- Interrupted between the two renames: undo back to the old ring.
      //-- The rename replaces the live file in one step, so a failing
      //-- restore never leaves the ring without a file on disk.
      if (rename(backupPath, rings[ring].path) == 0)
      {
        LOGGER_LOGW(tag, "reverted the interrupted editor save of the %s ring", rings[ring].name);
      }
      else
      {
        LOGGER_LOGE(tag, "could not restore the %s ring backup (errno %d)", rings[ring].name,
                    errno);
        loggerEventsLog("littlefs", "%s ring backup restore failed", rings[ring].name);
      }

      (void)unlink(journalPath);
    }
    else if (backup)
    {
      struct stat liveDetails;

      if (stat(rings[ring].path, &liveDetails) != 0)
      {
        //-- The live file is gone while its retained copy stayed: put the
        //-- copy back rather than let the ring open (and grow) as an empty
        //-- one — recovery never replaces a ring with nothing.
        if (rename(backupPath, rings[ring].path) == 0)
        {
          LOGGER_LOGW(tag, "restored the %s ring from its retained copy", rings[ring].name);
        }
        else
        {
          LOGGER_LOGE(tag, "could not restore the %s ring copy (errno %d)", rings[ring].name,
                      errno);
          loggerEventsLog("littlefs", "%s ring copy restore failed", rings[ring].name);
        }
      }
      else
      {
        //-- The new ring is in place; the retained copy can go.
        (void)unlink(backupPath);
      }
    }
    else if (journal)
    {
      (void)unlink(journalPath);
    }
  }
}

//-- --------------------------------------------------------------------------
//-- Populate import

//-- --------------------------------------------------------------------------
//-- Populate import
//-- --------------------------------------------------------------------------

//-- Import limits: one hand-edited csv line stays far below these bounds;
//-- a longer line is reported as rejected instead of half-imported.
#define STORE_IMPORT_LINE_BYTES 256
#define STORE_IMPORT_MAX_COLUMNS 40
#define STORE_IMPORT_MAX_ROWS 80u
#define STORE_IMPORT_PATH_BYTES 320
#define STORE_IMPORT_TEXT_MAX_BYTES (20u * 1024u)

//-- The payload field a value column feeds.
typedef enum
{
  IMPORT_FIELD_NONE = -1,
  IMPORT_FIELD_DELIVERED_1 = 0,
  IMPORT_FIELD_DELIVERED_2,
  IMPORT_FIELD_RETURNED_1,
  IMPORT_FIELD_RETURNED_2,
  IMPORT_FIELD_GAS,
  IMPORT_FIELD_AMOUNT_IMPORT,
  IMPORT_FIELD_AMOUNT_EXPORT,
  IMPORT_FIELD_AMOUNT_GAS,
  IMPORT_FIELD_AMOUNT_NETWORK
} ImportField;

//-- Header column name to payload field. The counters are named by their
//-- OBIS code (without method suffix); the gas counter is accepted under the
//-- catalogue code 0-1:24.1.0 and under the Dutch and Belgian publishing
//-- codes alike. The three tariff amounts have no OBIS code of their own and
//-- carry the same rubrics the ring print uses, named for the direction of
//-- the energy they value: ti (import), te (export) and tg (gas); the
//-- network and transport month amount carries the rubric nc. A line that
//-- leaves one of these four values blank (or a file whose header omits the
//-- column) gets it computed from the stored settings instead of imported
//-- as 0.0 (see importRingFile).
static const struct
{
  const char* obis;
  ImportField field;
} importObisMap[] = {
    {"1-0:1.8.1", IMPORT_FIELD_DELIVERED_1}, {"1-0:1.8.2", IMPORT_FIELD_DELIVERED_2},
    {"1-0:2.8.1", IMPORT_FIELD_RETURNED_1},  {"1-0:2.8.2", IMPORT_FIELD_RETURNED_2},
    {"0-1:24.1.0", IMPORT_FIELD_GAS},        {"0-1:24.2.1", IMPORT_FIELD_GAS},
    {"0-1:24.2.3", IMPORT_FIELD_GAS},        {"ti", IMPORT_FIELD_AMOUNT_IMPORT},
    {"te", IMPORT_FIELD_AMOUNT_EXPORT},      {"tg", IMPORT_FIELD_AMOUNT_GAS},
    {"nc", IMPORT_FIELD_AMOUNT_NETWORK},
};

//-- Period key column spellings the header line may start with; the data
//-- line keys may then carry 8, 6 or 4 digits.
static const char* const importKeyNames[] = {"YYMMDDHH", "YYMMDD", "YYMM"};

//-- Trims leading and trailing blanks and tabs (and a surviving line
//-- ending) in place; returns the new start of the text.
static char* trimText(char* text)
{
  while ((text[0] == ' ') || (text[0] == '\t'))
  {
    text++;
  }

  size_t length = strlen(text);

  while ((length > 0u) && ((text[length - 1u] == ' ') || (text[length - 1u] == '\t') ||
                           (text[length - 1u] == '\r') || (text[length - 1u] == '\n')))
  {
    text[--length] = '\0';
  }

  return text;
}

//-- Splits a line on ';' into at most STORE_IMPORT_MAX_COLUMNS fields (the
//-- separators become terminators). Empty fields are kept: a missing value
//-- is a blank field, not a missing separator. When more fields are present,
//-- outOverflow is set and the caller refuses the line instead of silently
//-- dropping the tail. Returns the captured field count.
static uint8_t splitCsvLine(char* line, char** fields, uint8_t maxFields, bool* outOverflow)
{
  uint8_t count = 1u;
  *outOverflow = false;
  fields[0] = line;
  char* separator = strchr(line, ';');

  while (separator != NULL)
  {
    *separator++ = '\0';

    if (count < maxFields)
    {
      fields[count++] = separator;
    }
    else
    {
      *outOverflow = true;
    }

    separator = strchr(separator, ';');
  }

  return count;
}

//-- The calendar helper is defined below the key parser; the forward
//-- declaration lets the parser reject impossible dates before any write.
static uint8_t importDaysInMonth(uint8_t year2, uint8_t month);

//-- Reads one bounded CSV line without hiding bytes after an embedded NUL.
//-- The whole physical line is consumed, while truncated and hasNul report why
//-- the caller must reject it. ESP_ERR_NOT_FOUND means clean EOF; ESP_FAIL
//-- means the underlying stream reported a read error.
static esp_err_t readCsvLine(FILE* file, char* buffer, size_t capacity, bool* outTruncated,
                             bool* outHasNul)
{
  size_t length = 0u;
  bool truncated = false;
  bool hasNul = false;
  int character = 0;

  while ((character = fgetc(file)) != EOF)
  {
    if (character == '\n')
    {
      break;
    }

    if (character == 0)
    {
      hasNul = true;
    }

    if ((length + 1u) < capacity)
    {
      buffer[length++] = (char)character;
    }
    else
    {
      truncated = true;
    }
  }

  if ((character == EOF) && (ferror(file) != 0))
  {
    return ESP_FAIL;
  }

  if ((character == EOF) && (length == 0u) && !truncated && !hasNul)
  {
    return ESP_ERR_NOT_FOUND;
  }

  buffer[length] = '\0';
  *outTruncated = truncated;
  *outHasNul = hasNul;
  return ESP_OK;
}

//-- Builds the 14-digit ring timestamp from one period key. The key width and
//-- calendar fields must belong to the selected ring; accepting an hours file
//-- for the months ring would silently associate readings with another period.
static bool importKeyToTimeStamp(loggerMeterRing_t ring, const char* keyText,
                                 uint64_t* outTimeStamp)
{
  const size_t expectedLength = (ring == LOGGER_RING_HOURS)  ? 8u
                                : (ring == LOGGER_RING_DAYS) ? 6u
                                                             : 4u;
  size_t length = strlen(keyText);

  if (length != expectedLength)
  {
    return false;
  }

  for (size_t index = 0u; index < length; index++)
  {
    if (!isdigit((unsigned char)keyText[index]))
    {
      return false;
    }
  }

  uint64_t digits = strtoull(keyText, NULL, 10);
  unsigned hour = 0u;
  unsigned day = 1u;

  if (length == 8u)
  {
    hour = (unsigned)(digits % 100u);
    digits /= 100u;
  }

  if (length >= 6u)
  {
    day = (unsigned)(digits % 100u);
    digits /= 100u;
  }

  unsigned month = (unsigned)(digits % 100u);
  unsigned year2 = (unsigned)(digits / 100u);

  if ((month < 1u) || (month > 12u) || (day < 1u) ||
      (day > importDaysInMonth((uint8_t)year2, (uint8_t)month)) || (hour > 23u))
  {
    return false;
  }

  uint64_t timeStamp = 20u;
  timeStamp = (timeStamp * 100u) + year2;
  timeStamp = (timeStamp * 100u) + month;
  timeStamp = (timeStamp * 100u) + day;
  timeStamp = (timeStamp * 100u) + hour;
  timeStamp = timeStamp * 10000u; //-- zero-padded minutes and seconds

  *outTimeStamp = timeStamp;
  return true;
}

//-- Maps one trimmed header column name to the payload field it feeds. An
//-- "*255" method suffix is cut off before the comparison; unknown names -
//-- including the export files' "#" and empty trailing columns - feed
//-- nothing.
static ImportField importFieldForColumn(char* columnName)
{
  char* methodSuffix = strchr(columnName, '*');

  if (methodSuffix != NULL)
  {
    *methodSuffix = '\0';
  }

  for (size_t index = 0u; index < (sizeof importObisMap / sizeof importObisMap[0]); index++)
  {
    if (strcasecmp(columnName, importObisMap[index].obis) == 0)
    {
      return importObisMap[index].field;
    }
  }

  return IMPORT_FIELD_NONE;
}

//-- The consumption-based csv uses English rubrics instead of OBIS codes.
//-- The five quantity columns have the same payload positions as the legacy
//-- counter columns; the amount columns keep their established rubrics.
static const struct
{
  const char* name;
  ImportField field;
} importConsumptionMap[] = {
    {"Import T1", IMPORT_FIELD_DELIVERED_1}, {"Import T2", IMPORT_FIELD_DELIVERED_2},
    {"Export T1", IMPORT_FIELD_RETURNED_1},  {"Export T2", IMPORT_FIELD_RETURNED_2},
    {"Gas consumption", IMPORT_FIELD_GAS},   {"ti", IMPORT_FIELD_AMOUNT_IMPORT},
    {"te", IMPORT_FIELD_AMOUNT_EXPORT},      {"tg", IMPORT_FIELD_AMOUNT_GAS},
    {"nc", IMPORT_FIELD_AMOUNT_NETWORK},
};

static ImportField importConsumptionFieldForColumn(char* columnName)
{
  char* methodSuffix = strchr(columnName, '*');

  if (methodSuffix != NULL)
  {
    *methodSuffix = '\0';
  }

  for (size_t index = 0u; index < (sizeof importConsumptionMap / sizeof importConsumptionMap[0]);
       index++)
  {
    if (strcasecmp(columnName, importConsumptionMap[index].name) == 0)
    {
      return importConsumptionMap[index].field;
    }
  }

  return IMPORT_FIELD_NONE;
}

//-- True when the trimmed header text names one of the accepted period key
//-- columns.
static bool isImportKeyName(const char* text)
{
  for (size_t index = 0u; index < (sizeof importKeyNames / sizeof importKeyNames[0]); index++)
  {
    if (strcasecmp(text, importKeyNames[index]) == 0)
    {
      return true;
    }
  }

  return false;
}

//-- The key rubric is part of the file format, not just a label. A file for a
//-- different ring must never be accepted because its data happens to parse.
static const char* importKeyRubricForRing(loggerMeterRing_t ring)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT))
  {
    return "unknown";
  }

  return importKeyNames[ring];
}

//-- Maps and validates one CSV header. Unknown columns are not silently
//-- discarded: they make the mapping ambiguous. All five quantity columns are
//-- required so a partial header cannot turn missing measurements into zeros.
//-- byColumn is the telnet operator's explicit positional override; it still
//-- requires the five quantity columns and the ring's key rubric.
static esp_err_t importMapHeader(loggerMeterRing_t ring, char** fields, uint8_t columnCount,
                                 bool byColumn, ImportField* fieldOfColumn, bool* outConsumption,
                                 loggerStoreImportResult* result)
{
  memset(fieldOfColumn, 0xFF, STORE_IMPORT_MAX_COLUMNS * sizeof *fieldOfColumn);
  *outConsumption = false;

  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (columnCount < 2u) ||
      !isImportKeyName(fields[0]))
  {
    snprintf(result->firstError, sizeof result->firstError, "header must start with the %s rubric",
             importKeyRubricForRing(ring));
    return ESP_ERR_INVALID_ARG;
  }

  if (strcasecmp(fields[0], importKeyRubricForRing(ring)) != 0)
  {
    snprintf(result->firstError, sizeof result->firstError,
             "header rubric '%s' does not match the %s ring (expected %s)", fields[0],
             loggerStoreRingName(ring), importKeyRubricForRing(ring));
    return ESP_ERR_INVALID_ARG;
  }

  bool seen[IMPORT_FIELD_AMOUNT_NETWORK + 1u] = {false};
  uint32_t quantityMask = 0u;
  bool legacyQuantity = false;
  bool consumptionQuantity = false;

  if (byColumn)
  {
    if (columnCount < 6u)
    {
      snprintf(result->firstError, sizeof result->firstError,
               "positional import needs the key and all five quantity columns");
      return ESP_ERR_INVALID_ARG;
    }

    for (uint8_t index = 1u; (index < columnCount) && (index <= 9u); index++)
    {
      const ImportField field = (ImportField)(index - 1u);
      fieldOfColumn[index] = field;
      seen[field] = true;

      if (field <= IMPORT_FIELD_GAS)
      {
        quantityMask |= 1u << field;
      }
    }

    *outConsumption = true;
  }
  else
  {
    for (uint8_t index = 1u; index < columnCount; index++)
    {
      if (fields[index][0] == '\0')
      {
        continue;
      }

      char legacyName[STORE_IMPORT_LINE_BYTES];
      char consumptionName[STORE_IMPORT_LINE_BYTES];
      snprintf(legacyName, sizeof legacyName, "%s", fields[index]);
      snprintf(consumptionName, sizeof consumptionName, "%s", fields[index]);
      const ImportField legacyField = importFieldForColumn(legacyName);
      const ImportField consumptionField = importConsumptionFieldForColumn(consumptionName);

      if ((legacyField == IMPORT_FIELD_NONE) && (consumptionField == IMPORT_FIELD_NONE))
      {
        snprintf(result->firstError, sizeof result->firstError,
                 "unknown CSV column '%s'; refusing an ambiguous header", fields[index]);
        return ESP_ERR_INVALID_ARG;
      }

      if ((legacyField != IMPORT_FIELD_NONE) && (consumptionField != IMPORT_FIELD_NONE) &&
          (legacyField != consumptionField))
      {
        snprintf(result->firstError, sizeof result->firstError, "mixed CSV column mapping at '%s'",
                 fields[index]);
        return ESP_ERR_INVALID_ARG;
      }

      const ImportField field = (legacyField != IMPORT_FIELD_NONE) ? legacyField : consumptionField;
      const bool legacyIsQuantity =
          (legacyField >= IMPORT_FIELD_DELIVERED_1) && (legacyField <= IMPORT_FIELD_GAS);
      const bool consumptionIsQuantity =
          (consumptionField >= IMPORT_FIELD_DELIVERED_1) && (consumptionField <= IMPORT_FIELD_GAS);

      legacyQuantity = legacyQuantity || legacyIsQuantity;
      consumptionQuantity = consumptionQuantity || consumptionIsQuantity;

      if (seen[field])
      {
        snprintf(result->firstError, sizeof result->firstError,
                 "CSV column '%s' maps the same field more than once", fields[index]);
        return ESP_ERR_INVALID_ARG;
      }

      seen[field] = true;
      fieldOfColumn[index] = field;

      if ((field >= IMPORT_FIELD_DELIVERED_1) && (field <= IMPORT_FIELD_GAS))
      {
        quantityMask |= 1u << field;
      }
    }
  }

  if (legacyQuantity && consumptionQuantity)
  {
    snprintf(result->firstError, sizeof result->firstError,
             "mixed cumulative and consumption quantity columns");
    return ESP_ERR_INVALID_ARG;
  }

  if (quantityMask != 0x1Fu)
  {
    snprintf(result->firstError, sizeof result->firstError,
             "header must name all five quantity columns exactly once");
    return ESP_ERR_INVALID_ARG;
  }

  *outConsumption = byColumn || consumptionQuantity;
  return ESP_OK;
}

//-- Inspects only the first non-blank header before an import waits for a
//-- telegram anchor. This makes a bad header fail immediately on both the
//-- console and the HTTP API, without creating a candidate or writing a row.
static esp_err_t csvInspectHeader(loggerMeterRing_t ring, const char* relativePath, bool byColumn,
                                  bool* outConsumption, loggerStoreImportResult* result)
{
  char path[STORE_IMPORT_PATH_BYTES];
  snprintf(path, sizeof path, "%s/%s", STORE_MOUNT_POINT, relativePath);
  FILE* file = fopen(path, "r");

  if (file == NULL)
  {
    snprintf(result->firstError, sizeof result->firstError, "cannot open '%.60s' (errno %d)",
             relativePath, errno);
    return ESP_ERR_NOT_FOUND;
  }

  esp_err_t outcome = ESP_ERR_INVALID_ARG;
  char line[STORE_IMPORT_LINE_BYTES];
  bool truncated = false;
  bool hasNul = false;
  esp_err_t readResult = ESP_OK;

  while ((readResult = readCsvLine(file, line, sizeof line, &truncated, &hasNul)) == ESP_OK)
  {
    if (truncated || hasNul)
    {
      outcome = ESP_ERR_INVALID_ARG;
      snprintf(result->firstError, sizeof result->firstError,
               "CSV header is truncated or contains a NUL byte");
      break;
    }

    char copy[STORE_IMPORT_LINE_BYTES];
    snprintf(copy, sizeof copy, "%s", line);
    char* text = trimText(copy);

    if (text[0] == '\0')
    {
      continue;
    }

    char* fields[STORE_IMPORT_MAX_COLUMNS];
    bool columnOverflow = false;
    const uint8_t columnCount =
        splitCsvLine(text, fields, STORE_IMPORT_MAX_COLUMNS, &columnOverflow);

    if (columnOverflow)
    {
      outcome = ESP_ERR_INVALID_ARG;
      snprintf(result->firstError, sizeof result->firstError,
               "CSV header exceeds the %u-column bound", (unsigned)STORE_IMPORT_MAX_COLUMNS);
      break;
    }

    for (uint8_t index = 0u; index < columnCount; index++)
    {
      fields[index] = trimText(fields[index]);
    }

    ImportField fieldOfColumn[STORE_IMPORT_MAX_COLUMNS];
    outcome =
        importMapHeader(ring, fields, columnCount, byColumn, fieldOfColumn, outConsumption, result);
    break;
  }

  if ((readResult != ESP_OK) && (readResult != ESP_ERR_NOT_FOUND))
  {
    outcome = ESP_FAIL;

    if (result->firstError[0] == '\0')
    {
      snprintf(result->firstError, sizeof result->firstError, "could not read the CSV header");
    }
  }

  fclose(file);

  if ((outcome == ESP_ERR_INVALID_ARG) && (result->firstError[0] == '\0'))
  {
    snprintf(result->firstError, sizeof result->firstError, "file has no header line");
  }

  return outcome;
}

//-- Readable name for the ring_file_store result codes (esp_err_to_name
//-- knows only the standard ESP codes, the custom ones come out "ERROR").
static const char* importErrName(esp_err_t err)
{
  switch (err)
  {
  case RING_FILE_STORE_ERR_BUCKET_OUT_OF_RANGE:
    return "outside the retained window";
  case RING_FILE_STORE_ERR_KEY_NOT_FOUND:
    return "the period is not stored";
  case RING_FILE_STORE_ERR_NOT_NEWER:
    return "not newer than the newest bucket";
  case RING_FILE_STORE_ERR_READONLY:
    return "the ring is open read-only";
  case RING_FILE_STORE_ERR_IO:
  case RING_FILE_STORE_ERR_IO_FAULTED:
    return "storage I/O failure";
  case RING_FILE_STORE_ERR_CORRUPT:
    return "the ring file is corrupt";
  case RING_FILE_STORE_ERR_STORAGE_FULL:
    return "the volume is full";
  default:
    return esp_err_to_name(err);
  }
}

//-- Work item of one import; the calling task waits on done. byColumn true
//-- maps the value columns by position (the operator confirmed a header that
//-- does not name the standard columns); false maps them by their names.
typedef struct
{
  loggerMeterRing_t ring;
  const char* relativePath;
  loggerPopulateMode_t mode;
  bool byColumn;
  bool consumptionFormat;
  bool jsonFormat;
  loggerMeterRecord anchor;
  loggerStoreImportResult* result;
  SemaphoreHandle_t done;
  esp_err_t outcome;
} ImportJob;

//-- Unique suffix for the server-created temporary CSV of the v3 import.
static uint32_t csvTextSequence = 0u;

//-- Readable name of a populate mode (log and console lines).
static const char* populateModeName(loggerPopulateMode_t mode)
{
  switch (mode)
  {
  case LOGGER_POPULATE_OVERWRITE:
    return "overwrite";
  case LOGGER_POPULATE_UPDATE:
    return "update";
  default:
    return "merge";
  }
}

//-- Days of a 2-digit year (20YY) calendar, leap years included: the carry
//-- rule the populate pair test uses to recognise directly consecutive
//-- periods (the same calendar the graph frame walk steps on).
static uint8_t importDaysInMonth(uint8_t year2, uint8_t month)
{
  static const uint8_t daysPerMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

  if ((month < 1u) || (month > 12u))
  {
    return 31u;
  }

  if ((month == 2u) && (((2000u + year2) % 4u) == 0u) &&
      ((((2000u + year2) % 100u) != 0u) || (((2000u + year2) % 400u) == 0u)))
  {
    return 29u;
  }

  return daysPerMonth[month - 1u];
}

//-- The ring key of the period directly after one import key (YYMMDDhh,
//-- YYMMDD or YYMM with the century stripped): two import lines name
//-- directly consecutive periods when the older key's successor is the
//-- newer key, the same step the graph frame uses to pair its bars.
static uint64_t importNextPeriodKey(loggerMeterRing_t ring, uint64_t key)
{
  if (ring == LOGGER_RING_MONTHS)
  {
    uint64_t month = (key % 100u) + 1u;
    uint64_t year2 = key / 100u;

    if (month > 12u)
    {
      month = 1u;
      year2 = (year2 + 1u) % 100u;
    }

    return (year2 * 100u) + month;
  }

  uint64_t hour = 0u;

  if (ring == LOGGER_RING_HOURS)
  {
    hour = key % 100u;
    key /= 100u;
  }

  uint64_t day = key % 100u;
  uint64_t month = (key / 100u) % 100u;
  uint64_t year2 = key / 10000u;

  if (ring == LOGGER_RING_HOURS)
  {
    hour++;

    if (hour > 23u)
    {
      hour = 0u;
      day++;
    }
  }
  else
  {
    day++;
  }

  if (day > importDaysInMonth((uint8_t)year2, (uint8_t)month))
  {
    day = 1u;
    month++;

    if (month > 12u)
    {
      month = 1u;
      year2 = (year2 + 1u) % 100u;
    }
  }

  if (ring == LOGGER_RING_HOURS)
  {
    return (((year2 * 100u) + month) * 100u + day) * 100u + hour;
  }

  return ((year2 * 100u) + month) * 100u + day;
}

//-- An import line parsed but not written yet. The import reads one line
//-- ahead so a row whose ti, te or tg value is blank can still be valued
//-- from the counters of the line beside it (files run newest first as
//-- often as oldest first, so either neighbour may supply the pair).
typedef struct
{
  bool valid;
  uint64_t timeStamp;
  loggerMeterRecord record;
  bool missingImport;
  bool missingExport;
  bool missingGas;
  bool derived;  //-- an amount was computed here
  bool unpriced; //-- part of its use had no price
  char keyText[STORE_IMPORT_LINE_BYTES];
} ImportPendingRow;

//-- Values the blank period amounts of a freshly parsed line from its
//-- neighbour in the file: when the two name directly consecutive periods,
//-- the pair's per-register counter differences are the period's usage.
//-- The file carries no tariff prices and the line names no tariff
//-- indicator, so each blank amounts to the direction's usage times the mean
//-- of that direction's two contract rates at the newer period's start (gas
//-- carries a single rate). A blank that stays unknown (the file does not
//-- carry the directly consecutive neighbour) keeps no figure: the history
//-- simply does not carry one.
static void completeImportPair(loggerMeterRing_t ring, ImportPendingRow* pending,
                               bool* currentMissingImport, bool* currentMissingExport,
                               bool* currentMissingGas, loggerMeterRecord* current,
                               uint64_t currentTimeStamp, bool* currentDerived,
                               bool* currentUnpriced)
{
  uint64_t pendingKey = 0u;
  uint64_t currentKey = 0u;

  if (!meterRingKey(&rings[ring], pending->timeStamp, &pendingKey) ||
      !meterRingKey(&rings[ring], currentTimeStamp, &currentKey))
  {
    return;
  }

  bool pendingIsNewer = (importNextPeriodKey(ring, currentKey) == pendingKey);
  bool currentIsNewer = (importNextPeriodKey(ring, pendingKey) == currentKey);

  if (!pendingIsNewer && !currentIsNewer)
  {
    return;
  }

  const loggerMeterRecord* newer = pendingIsNewer ? &pending->record : current;
  const loggerMeterRecord* older = pendingIsNewer ? current : &pending->record;

  //-- The per-register counter differences of the pair, each clamped at
  //-- zero: counters never fall, so a negative difference is not use (a
  //-- replaced meter resets one register while the other keeps running).
  float usedT1 = newer->energyDeliveredTariff1Kwh - older->energyDeliveredTariff1Kwh;
  float usedT2 = newer->energyDeliveredTariff2Kwh - older->energyDeliveredTariff2Kwh;
  float returnedT1 = newer->energyReturnedTariff1Kwh - older->energyReturnedTariff1Kwh;
  float returnedT2 = newer->energyReturnedTariff2Kwh - older->energyReturnedTariff2Kwh;
  float gasM3 = newer->gasDeliveredM3 - older->gasDeliveredM3;

  if (usedT1 < 0.0f)
  {
    usedT1 = 0.0f;
  }

  if (usedT2 < 0.0f)
  {
    usedT2 = 0.0f;
  }

  if (returnedT1 < 0.0f)
  {
    returnedT1 = 0.0f;
  }

  if (returnedT2 < 0.0f)
  {
    returnedT2 = 0.0f;
  }

  if (gasM3 < 0.0f)
  {
    gasM3 = 0.0f;
  }

  //-- The amounts: each direction's usage times the mean of its two contract
  //-- rates (gas carries a single rate).
  float rates[3];
  importedRates(ring, pendingIsNewer ? pending->timeStamp : currentTimeStamp, rates);
  bool importUnpriced = false;
  bool exportUnpriced = false;
  bool gasUnpriced = false;
  float importEuro = importedAmount(usedT1 + usedT2, rates[0], &importUnpriced);
  float exportEuro = importedAmount(returnedT1 + returnedT2, rates[1], &exportUnpriced);
  float gasEuro = importedAmount(gasM3, rates[2], &gasUnpriced);

  if (pendingIsNewer)
  {
    if (pending->missingImport)
    {
      pending->record.tariffAmountImportEuro = importEuro;
      pending->missingImport = false;
      pending->derived = true;
      pending->unpriced = pending->unpriced || importUnpriced;
    }

    if (pending->missingExport)
    {
      pending->record.tariffAmountExportEuro = exportEuro;
      pending->missingExport = false;
      pending->derived = true;
      pending->unpriced = pending->unpriced || exportUnpriced;
    }

    if (pending->missingGas)
    {
      pending->record.tariffAmountGasEuro = gasEuro;
      pending->missingGas = false;
      pending->derived = true;
      pending->unpriced = pending->unpriced || gasUnpriced;
    }
  }
  else
  {
    if (*currentMissingImport)
    {
      current->tariffAmountImportEuro = importEuro;
      *currentMissingImport = false;
      *currentDerived = true;
      *currentUnpriced = *currentUnpriced || importUnpriced;
    }

    if (*currentMissingExport)
    {
      current->tariffAmountExportEuro = exportEuro;
      *currentMissingExport = false;
      *currentDerived = true;
      *currentUnpriced = *currentUnpriced || exportUnpriced;
    }

    if (*currentMissingGas)
    {
      current->tariffAmountGasEuro = gasEuro;
      *currentMissingGas = false;
      *currentDerived = true;
      *currentUnpriced = *currentUnpriced || gasUnpriced;
    }
  }
}

//-- Blanks no pair could explain land without a figure: a plain zero the
//-- money columns print as such and the tariff columns answer with a dash.
static void zeroPendingImportAmounts(ImportPendingRow* pending)
{
  if (pending->missingImport)
  {
    pending->record.tariffAmountImportEuro = 0.0f;
  }

  if (pending->missingExport)
  {
    pending->record.tariffAmountExportEuro = 0.0f;
  }

  if (pending->missingGas)
  {
    pending->record.tariffAmountGasEuro = 0.0f;
  }
}

//-- The candidate ring of the running import (one at a time: writer lock).
static loggerStoreCandidate importCandidate;

//-- Writes one parsed and valued import line into the candidate, counts the
//-- outcome into the result and names the first refusal.
static esp_err_t storeImportedRow(uint64_t timeStamp, const loggerMeterRecord* record,
                                  const char* keyText, loggerStoreImportResult* result)
{
  const esp_err_t edited = loggerStoreCandidateWrite(&importCandidate, timeStamp, record);

  if (edited == RING_FILE_STORE_ERR_DUPLICATE_KEY)
  {
    //-- Merge found the period already in the candidate: leave it untouched.
    return ESP_OK;
  }

  if (edited == ESP_OK)
  {
    result->bucketsWritten++;
  }
  else
  {
    result->bucketsRefused++;

    if (result->firstError[0] == '\0')
    {
      snprintf(result->firstError, sizeof result->firstError, "key %.20s refused: %s", keyText,
               importErrName(edited));
    }
  }

  return edited;
}

//-- Shared strict decimal parser used by both CSV formats. It is defined with
//-- the consumption rows below; the legacy path needs it for the same validation.
static bool consumptionImportNumber(const char* text, float* outValue);

//-- The import itself, executed on the store task with the
//-- arguments validated by the public wrapper.
static esp_err_t importRingFile(loggerMeterRing_t ring, const char* relativePath,
                                loggerPopulateMode_t mode, loggerStoreImportResult* result)
{
  char path[STORE_IMPORT_PATH_BYTES];
  snprintf(path, sizeof path, "%s/%s", STORE_MOUNT_POINT, relativePath);

  FILE* file = fopen(path, "r");

  if (file == NULL)
  {
    LOGGER_LOGW(tag, "populate could not open %s: errno %d", path, errno);
    snprintf(result->firstError, sizeof result->firstError, "cannot open '%.60s' (errno %d)",
             relativePath, errno);
    return ESP_ERR_NOT_FOUND;
  }

  ImportField fieldOfColumn[STORE_IMPORT_MAX_COLUMNS];

  //-- 0xFF fills every enum-sized entry with -1 (IMPORT_FIELD_NONE).
  memset(fieldOfColumn, 0xFF, sizeof fieldOfColumn);

  //-- A line whose ti, te, tg or nc value is blank or missing is valued by the
  //-- contract: the tariff amounts from the period's usage (see
  //-- completeImportPair) and the fixed costs of the period.
  bool headerRead = false;
  uint8_t headerColumnCount = 0u;
  esp_err_t outcome = ESP_OK;
  char line[STORE_IMPORT_LINE_BYTES];
  bool truncated = false;
  bool hasNul = false;
  esp_err_t readResult = ESP_OK;

  //-- Parse the complete file into bounded rows before the candidate receives
  //-- its first write. A bad line therefore cannot leave a valid-looking
  //-- prefix behind, and duplicate periods can be rejected before valuation.
  ImportPendingRow* rows = storeAllocateZeroed(STORE_IMPORT_MAX_ROWS, sizeof *rows);

  if (rows == NULL)
  {
    fclose(file);
    snprintf(result->firstError, sizeof result->firstError, "out of memory for the import rows");
    return ESP_ERR_NO_MEM;
  }

  uint32_t rowCount = 0u;

  while ((readResult = readCsvLine(file, line, sizeof line, &truncated, &hasNul)) == ESP_OK)
  {
    if (truncated || hasNul)
    {
      if (headerRead)
      {
        result->rowsRead++;
        result->rowsRejected++;
      }

      outcome = ESP_ERR_INVALID_ARG;
      snprintf(result->firstError, sizeof result->firstError,
               "CSV line is truncated or contains a NUL byte");
      break;
    }

    char copy[STORE_IMPORT_LINE_BYTES];
    snprintf(copy, sizeof copy, "%s", line);
    char* text = trimText(copy);

    if (text[0] == '\0')
    {
      continue;
    }

    char* fields[STORE_IMPORT_MAX_COLUMNS];
    bool columnOverflow = false;
    uint8_t columnCount = splitCsvLine(text, fields, STORE_IMPORT_MAX_COLUMNS, &columnOverflow);

    if (columnOverflow)
    {
      if (headerRead)
      {
        result->rowsRead++;
        result->rowsRejected++;
      }

      outcome = ESP_ERR_INVALID_ARG;
      snprintf(result->firstError, sizeof result->firstError,
               "CSV line exceeds the %u-column bound", (unsigned)STORE_IMPORT_MAX_COLUMNS);
      break;
    }

    //-- Keep the pointer trimText returns: it also skips leading blanks.
    for (uint8_t index = 0u; index < columnCount; index++)
    {
      fields[index] = trimText(fields[index]);
    }

    if (!headerRead)
    {
      headerRead = true;
      headerColumnCount = columnCount;
      bool consumption = false;
      outcome =
          importMapHeader(ring, fields, columnCount, false, fieldOfColumn, &consumption, result);

      if ((outcome == ESP_OK) && consumption)
      {
        outcome = ESP_ERR_INVALID_ARG;
        snprintf(result->firstError, sizeof result->firstError,
                 "consumption CSV must use the consumption import path");
      }

      if (outcome != ESP_OK)
      {
        break;
      }

      continue;
    }

    result->rowsRead++;

    if ((truncated) || (columnCount != headerColumnCount))
    {
      result->rowsRejected++;
      outcome = ESP_ERR_INVALID_ARG;

      if (result->firstError[0] == '\0')
      {
        snprintf(result->firstError, sizeof result->firstError,
                 "line %lu rejected: truncated line or column count mismatch",
                 (unsigned long)result->rowsRead);
      }

      break;
    }

    uint64_t timeStamp = 0u;

    if (!importKeyToTimeStamp(ring, fields[0], &timeStamp))
    {
      result->rowsRejected++;
      outcome = ESP_ERR_INVALID_ARG;

      if (result->firstError[0] == '\0')
      {
        snprintf(result->firstError, sizeof result->firstError,
                 "line %lu rejected: key does not match the %s ring",
                 (unsigned long)result->rowsRead, loggerStoreRingName(ring));
      }

      break;
    }

    loggerMeterRecord record;
    memset(&record, 0, sizeof record);

    //-- The four amount columns the line may leave blank: a blank (or a
    //-- header without the column) is not a value. The network amount is
    //-- filled from the settings right away; the three tariff amounts wait
    //-- for the pair valuation (usage times the mean of the manual tariff
    //-- 1 and tariff 2 prices, which needs the counters of the line beside
    //-- this one in the file).
    //-- The three waiting figures travel as missing flags: completeImportPair
    //-- clears a flag when it values that amount, and the row landing below
    //-- keeps the flag as its own missing marker (an inverted polarity here
    //-- would let zeroPendingImportAmounts erase a freshly valued amount).
    bool missingImport = true;
    bool missingExport = true;
    bool missingGas = true;
    bool hasNetworkAmount = false;

    bool invalidNumber = false;

    for (uint8_t index = 1u; index < columnCount; index++)
    {
      const ImportField field = fieldOfColumn[index];

      if (field == IMPORT_FIELD_NONE)
      {
        continue;
      }

      const bool fieldGiven = (fields[index][0] != '\0');
      float value = 0.0f;

      if (fieldGiven && !consumptionImportNumber(fields[index], &value))
      {
        invalidNumber = true;
        break;
      }

      switch (field)
      {
      case IMPORT_FIELD_DELIVERED_1:
        record.energyDeliveredTariff1Kwh = value;
        break;
      case IMPORT_FIELD_DELIVERED_2:
        record.energyDeliveredTariff2Kwh = value;
        break;
      case IMPORT_FIELD_RETURNED_1:
        record.energyReturnedTariff1Kwh = value;
        break;
      case IMPORT_FIELD_RETURNED_2:
        record.energyReturnedTariff2Kwh = value;
        break;
      case IMPORT_FIELD_GAS:
        record.gasDeliveredM3 = value;
        break;
      case IMPORT_FIELD_AMOUNT_IMPORT:
        record.tariffAmountImportEuro = value;
        missingImport = !fieldGiven;
        break;
      case IMPORT_FIELD_AMOUNT_EXPORT:
        record.tariffAmountExportEuro = value;
        missingExport = !fieldGiven;
        break;
      case IMPORT_FIELD_AMOUNT_GAS:
        record.tariffAmountGasEuro = value;
        missingGas = !fieldGiven;
        break;
      case IMPORT_FIELD_AMOUNT_NETWORK:
        record.networkCostsEuro = value;
        hasNetworkAmount = fieldGiven;
        break;
      default:
        break;
      }
    }

    if (invalidNumber)
    {
      result->rowsRejected++;
      outcome = ESP_ERR_INVALID_ARG;
      snprintf(result->firstError, sizeof result->firstError,
               "line %lu rejected: a value is not a finite decimal number",
               (unsigned long)result->rowsRead);
      break;
    }

    //-- The network amount belongs to no usage: a blank lands as the month
    //-- amount prorated to this ring right away. The three tariff amounts
    //-- keep waiting for the pair valuation below.
    if (!hasNetworkAmount)
    {
      record.networkCostsEuro = importedFixedCosts(ring, timeStamp);
    }

    if (rowCount >= STORE_IMPORT_MAX_ROWS)
    {
      outcome = ESP_ERR_INVALID_SIZE;
      snprintf(result->firstError, sizeof result->firstError, "the import exceeds the %u-row bound",
               (unsigned)STORE_IMPORT_MAX_ROWS);
      break;
    }

    ImportPendingRow* row = &rows[rowCount++];
    row->valid = true;
    row->timeStamp = timeStamp;
    row->record = record;
    row->missingImport = missingImport;
    row->missingExport = missingExport;
    row->missingGas = missingGas;
    snprintf(row->keyText, sizeof row->keyText, "%s", fields[0]);
  }

  if ((readResult != ESP_OK) && (readResult != ESP_ERR_NOT_FOUND))
  {
    outcome = ESP_FAIL;

    if (result->firstError[0] == '\0')
    {
      snprintf(result->firstError, sizeof result->firstError, "could not read the CSV file");
    }
  }

  fclose(file);

  if (!headerRead && (outcome == ESP_OK))
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError, "file has no header line");
  }

  if ((outcome == ESP_OK) && (rowCount == 0u))
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError, "file has no valid data rows");
  }

  //-- A duplicate period would make the reading chain depend on input order.
  //-- Reject it before valuation or before the first candidate write.
  if (outcome == ESP_OK)
  {
    for (uint32_t index = 0u; index < rowCount; index++)
    {
      for (uint32_t earlier = 0u; earlier < index; earlier++)
      {
        if (rows[index].timeStamp == rows[earlier].timeStamp)
        {
          outcome = ESP_ERR_INVALID_ARG;
          snprintf(result->firstError, sizeof result->firstError,
                   "duplicate period '%.20s'; nothing was imported", rows[index].keyText);
          break;
        }
      }

      if (outcome != ESP_OK)
      {
        break;
      }
    }
  }

  if (outcome == ESP_OK)
  {
    //-- Value blank amounts from each adjacent pair, then only after every
    //-- row has passed validation write the complete candidate.
    for (uint32_t index = 0u; (index + 1u) < rowCount; index++)
    {
      ImportPendingRow* row = &rows[index];
      ImportPendingRow* next = &rows[index + 1u];
      completeImportPair(ring, row, &next->missingImport, &next->missingExport, &next->missingGas,
                         &next->record, next->timeStamp, &next->derived, &next->unpriced);
    }

    for (uint32_t index = 0u; index < rowCount; index++)
    {
      //-- A blank nothing could explain stays without a price.
      rows[index].unpriced = rows[index].unpriced || rows[index].missingImport ||
                             rows[index].missingExport || rows[index].missingGas;
      zeroPendingImportAmounts(&rows[index]);
      const uint32_t written = result->bucketsWritten;
      (void)storeImportedRow(rows[index].timeStamp, &rows[index].record, rows[index].keyText,
                             result);

      if ((result->bucketsWritten != written) && (rows[index].derived || rows[index].unpriced))
      {
        markImportedRow(ring, rows[index].timeStamp, rows[index].unpriced);
      }
    }
  }

  free(rows);

  LOGGER_LOGI(
      tag,
      "populate %s ring from %s (%s): %lu line(s) read, %lu written, %lu rejected, %lu refused",
      rings[ring].name, path, populateModeName(mode), (unsigned long)result->rowsRead,
      (unsigned long)result->bucketsWritten, (unsigned long)result->rowsRejected,
      (unsigned long)result->bucketsRefused);

  return outcome;
}

//-- --------------------------------------------------------------------------
//-- Consumption-based csv import
//-- --------------------------------------------------------------------------

#define STORE_IMPORT_ANCHOR_WAIT_MS 60000u
#define STORE_IMPORT_ANCHOR_POLL_MS 100u

//-- One parsed row of the English, consumption-based csv. The five quantity
//-- fields temporarily hold period deltas; the record holds the amounts and
//-- is filled with cumulative readings after the latest-telegram anchor is
//-- known. Rows are sorted oldest first before that chain is rebuilt.
typedef struct
{
  bool valid;
  uint64_t timeStamp;
  uint32_t order;
  loggerMeterRecord record;
  float consumption[LOGGER_STORE_EDITOR_CHANNELS];
  bool missingImport;
  bool missingExport;
  bool missingGas;
  bool unpriced; //-- part of its use had no price
  char keyText[STORE_IMPORT_LINE_BYTES];
} ConsumptionImportRow;

static int consumptionImportRowCompare(const void* left, const void* right)
{
  const ConsumptionImportRow* a = (const ConsumptionImportRow*)left;
  const ConsumptionImportRow* b = (const ConsumptionImportRow*)right;

  if (a->timeStamp < b->timeStamp)
  {
    return -1;
  }

  if (a->timeStamp > b->timeStamp)
  {
    return 1;
  }

  return (a->order > b->order) - (a->order < b->order);
}

static bool consumptionImportNumber(const char* text, float* outValue)
{
  //-- strtof() also accepts hexadecimal floats, infinity and implementation-
  //-- specific forms. Validate decimal grammar first, then use it only for
  //-- conversion and range checking.
  const char* cursor = text;

  if ((*cursor == '+') || (*cursor == '-'))
  {
    cursor++;
  }

  bool digits = false;

  while (isdigit((unsigned char)*cursor))
  {
    digits = true;
    cursor++;
  }

  if (*cursor == '.')
  {
    cursor++;

    while (isdigit((unsigned char)*cursor))
    {
      digits = true;
      cursor++;
    }
  }

  if (!digits)
  {
    return false;
  }

  if ((*cursor == 'e') || (*cursor == 'E'))
  {
    cursor++;

    if ((*cursor == '+') || (*cursor == '-'))
    {
      cursor++;
    }

    bool exponentDigits = false;

    while (isdigit((unsigned char)*cursor))
    {
      exponentDigits = true;
      cursor++;
    }

    if (!exponentDigits)
    {
      return false;
    }
  }

  if (*cursor != '\0')
  {
    return false;
  }

  char* end = NULL;
  errno = 0;
  const float value = strtof(text, &end);

  if ((end == text) || (end == NULL) || (*end != '\0') || (errno == ERANGE) || !isfinite(value))
  {
    return false;
  }

  *outValue = value;
  return true;
}

//-- The latest accepted telegram is the cumulative anchor for the newest
//-- imported row. Until one exists, wait for the next one instead of writing
//-- a zero-based history. The import runs on its own task, so this wait does
//-- not block P1 reception; the bound prevents a stopped receiver from
//-- leaving the console command pending forever.
static esp_err_t consumptionImportWaitAnchor(loggerMeterRecord* anchor,
                                             loggerStoreImportResult* result)
{
  uint32_t waited = 0u;

  for (;;)
  {
    uint8_t tariffIndicator = 0u;
    bool refused = false;

    if (readLatestMeterCounters(anchor, &tariffIndicator, &refused))
    {
      return ESP_OK;
    }

    if (refused)
    {
      snprintf(result->firstError, sizeof result->firstError,
               "the latest telegram carries a negative meter counter; no import anchor is usable");
      return ESP_ERR_INVALID_ARG;
    }

    if (waited >= STORE_IMPORT_ANCHOR_WAIT_MS)
    {
      break;
    }

    vTaskDelay(pdMS_TO_TICKS(STORE_IMPORT_ANCHOR_POLL_MS));
    waited += STORE_IMPORT_ANCHOR_POLL_MS;
  }

  snprintf(result->firstError, sizeof result->firstError,
           "no accepted telegram is available; waiting for the next telegram timed out");
  return ESP_ERR_TIMEOUT;
}

//-- Parse and validate the complete consumption csv before touching the ring.
//-- The newest row receives the latest telegram's five cumulative readings;
//-- every older row is then derived with reading(older) = reading(newer) -
//-- consumption(newer), on the same rounded millivalue grid as the editor.
static esp_err_t importConsumptionRingFile(loggerMeterRing_t ring, const char* relativePath,
                                           loggerPopulateMode_t mode, bool byColumn,
                                           const loggerMeterRecord* anchor,
                                           loggerStoreImportResult* result)
{
  char path[STORE_IMPORT_PATH_BYTES];
  snprintf(path, sizeof path, "%s/%s", STORE_MOUNT_POINT, relativePath);
  FILE* file = fopen(path, "r");

  if (file == NULL)
  {
    snprintf(result->firstError, sizeof result->firstError, "cannot open '%.60s' (errno %d)",
             relativePath, errno);
    return ESP_ERR_NOT_FOUND;
  }

  ConsumptionImportRow* rows = storeAllocateZeroed(STORE_IMPORT_MAX_ROWS, sizeof *rows);

  if (rows == NULL)
  {
    fclose(file);
    snprintf(result->firstError, sizeof result->firstError, "out of memory for the import rows");
    return ESP_ERR_NO_MEM;
  }

  ImportField fieldOfColumn[STORE_IMPORT_MAX_COLUMNS];
  memset(fieldOfColumn, 0xFF, sizeof fieldOfColumn);

  bool headerRead = false;
  uint8_t headerColumnCount = 0u;
  uint32_t rowCount = 0u;
  esp_err_t outcome = ESP_OK;
  char line[STORE_IMPORT_LINE_BYTES];
  bool truncated = false;
  bool hasNul = false;
  esp_err_t readResult = ESP_OK;

  while ((readResult = readCsvLine(file, line, sizeof line, &truncated, &hasNul)) == ESP_OK)
  {
    if (truncated || hasNul)
    {
      if (headerRead)
      {
        result->rowsRead++;
        result->rowsRejected++;
      }

      outcome = ESP_ERR_INVALID_ARG;
      snprintf(result->firstError, sizeof result->firstError,
               "CSV line is truncated or contains a NUL byte");
      break;
    }

    char copy[STORE_IMPORT_LINE_BYTES];
    snprintf(copy, sizeof copy, "%s", line);
    char* text = trimText(copy);

    if (text[0] == '\0')
    {
      continue;
    }

    char* fields[STORE_IMPORT_MAX_COLUMNS];
    bool columnOverflow = false;
    const uint8_t columnCount =
        splitCsvLine(text, fields, STORE_IMPORT_MAX_COLUMNS, &columnOverflow);

    if (columnOverflow)
    {
      if (headerRead)
      {
        result->rowsRead++;
        result->rowsRejected++;
      }

      outcome = ESP_ERR_INVALID_ARG;
      snprintf(result->firstError, sizeof result->firstError,
               "CSV line exceeds the %u-column bound", (unsigned)STORE_IMPORT_MAX_COLUMNS);
      break;
    }

    for (uint8_t index = 0u; index < columnCount; index++)
    {
      fields[index] = trimText(fields[index]);
    }

    if (!headerRead)
    {
      headerRead = true;
      headerColumnCount = columnCount;
      bool consumption = false;
      outcome =
          importMapHeader(ring, fields, columnCount, byColumn, fieldOfColumn, &consumption, result);

      if ((outcome == ESP_OK) && !consumption)
      {
        outcome = ESP_ERR_INVALID_ARG;
        snprintf(result->firstError, sizeof result->firstError,
                 "cumulative CSV must use the legacy import path");
      }

      if (outcome != ESP_OK)
      {
        break;
      }

      continue;
    }

    result->rowsRead++;

    if (truncated || (columnCount != headerColumnCount))
    {
      result->rowsRejected++;
      outcome = ESP_ERR_INVALID_ARG;

      if (result->firstError[0] == '\0')
      {
        snprintf(result->firstError, sizeof result->firstError,
                 "line %lu rejected: truncated line or column count mismatch",
                 (unsigned long)result->rowsRead);
      }

      break;
    }

    uint64_t timeStamp = 0u;

    if (!importKeyToTimeStamp(ring, fields[0], &timeStamp))
    {
      result->rowsRejected++;
      outcome = ESP_ERR_INVALID_ARG;

      if (result->firstError[0] == '\0')
      {
        snprintf(result->firstError, sizeof result->firstError,
                 "line %lu rejected: key does not match the %s ring",
                 (unsigned long)result->rowsRead, loggerStoreRingName(ring));
      }

      break;
    }

    if (rowCount >= STORE_IMPORT_MAX_ROWS)
    {
      outcome = ESP_ERR_INVALID_SIZE;
      snprintf(result->firstError, sizeof result->firstError, "the import exceeds the %u-row bound",
               (unsigned)STORE_IMPORT_MAX_ROWS);
      break;
    }

    ConsumptionImportRow row;
    memset(&row, 0, sizeof row);
    row.valid = true;
    row.missingImport = true;
    row.missingExport = true;
    row.missingGas = true;
    row.timeStamp = timeStamp;
    row.order = rowCount;
    snprintf(row.keyText, sizeof row.keyText, "%s", fields[0]);

    bool invalidNumber = false;
    bool hasNetworkAmount = false;

    for (uint8_t index = 1u; index < columnCount; index++)
    {
      const ImportField field = fieldOfColumn[index];

      //-- Unknown columns are ignored, including their contents; only known
      //-- value columns need numeric parsing.
      if (field == IMPORT_FIELD_NONE)
      {
        continue;
      }

      const bool fieldGiven = (fields[index][0] != '\0');
      float value = 0.0f;

      if (fieldGiven && !consumptionImportNumber(fields[index], &value))
      {
        invalidNumber = true;
        break;
      }

      switch (fieldOfColumn[index])
      {
      case IMPORT_FIELD_DELIVERED_1:
      case IMPORT_FIELD_DELIVERED_2:
      case IMPORT_FIELD_RETURNED_1:
      case IMPORT_FIELD_RETURNED_2:
      case IMPORT_FIELD_GAS:
        row.consumption[fieldOfColumn[index]] = value;
        break;
      case IMPORT_FIELD_AMOUNT_IMPORT:
        row.record.tariffAmountImportEuro = value;
        row.missingImport = !fieldGiven;
        break;
      case IMPORT_FIELD_AMOUNT_EXPORT:
        row.record.tariffAmountExportEuro = value;
        row.missingExport = !fieldGiven;
        break;
      case IMPORT_FIELD_AMOUNT_GAS:
        row.record.tariffAmountGasEuro = value;
        row.missingGas = !fieldGiven;
        break;
      case IMPORT_FIELD_AMOUNT_NETWORK:
        row.record.networkCostsEuro = value;
        hasNetworkAmount = fieldGiven;
        break;
      default:
        break;
      }
    }

    if (invalidNumber)
    {
      result->rowsRejected++;
      outcome = ESP_ERR_INVALID_ARG;

      if (result->firstError[0] == '\0')
      {
        snprintf(result->firstError, sizeof result->firstError,
                 "line %lu rejected: a value is not a finite decimal number",
                 (unsigned long)result->rowsRead);
      }

      break;
    }

    if (!hasNetworkAmount)
    {
      row.record.networkCostsEuro = importedFixedCosts(ring, timeStamp);
    }

    rows[rowCount++] = row;
  }

  if ((readResult != ESP_OK) && (readResult != ESP_ERR_NOT_FOUND))
  {
    outcome = ESP_FAIL;

    if (result->firstError[0] == '\0')
    {
      snprintf(result->firstError, sizeof result->firstError, "could not read the CSV file");
    }
  }

  fclose(file);

  if (!headerRead && (outcome == ESP_OK))
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError, "file has no header line");
  }

  if ((outcome == ESP_OK) && (rowCount == 0u))
  {
    outcome = ESP_ERR_INVALID_ARG;

    if (result->firstError[0] == '\0')
    {
      snprintf(result->firstError, sizeof result->firstError, "file has no valid data rows");
    }
  }

  if (outcome != ESP_OK)
  {
    free(rows);
    return outcome;
  }

  qsort(rows, rowCount, sizeof *rows, consumptionImportRowCompare);

  for (uint32_t index = 1u; index < rowCount; index++)
  {
    if (rows[index].timeStamp == rows[index - 1u].timeStamp)
    {
      snprintf(result->firstError, sizeof result->firstError,
               "duplicate period '%.20s'; nothing was imported", rows[index].keyText);
      free(rows);
      return ESP_ERR_INVALID_ARG;
    }
  }

  //-- Validate every entered delta before the first write. Negative values
  //-- are reserved for a corrected/reset history and are refused here, just
  //-- as they are in the editor; derived cumulative readings may be negative.
  const float maximum = editorMaxConsumption(ring);

  for (uint32_t index = 0u; index < rowCount; index++)
  {
    for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
    {
      const float value = rows[index].consumption[channel];

      if (!isfinite(value) || (value < 0.0f) || (value > maximum) ||
          (fabsf(value - editorRound3(value)) > 0.0002f))
      {
        outcome = ESP_ERR_INVALID_ARG;
        snprintf(result->firstError, sizeof result->firstError,
                 "row %lu %s: consumption must be between 0 and %.3f with at most three decimals",
                 (unsigned long)(index + 1u), editorChannelName(channel), (double)maximum);
        free(rows);
        return outcome;
      }
    }

    const float importTotal = editorRound3(rows[index].consumption[0] + rows[index].consumption[1]);
    const float exportTotal = editorRound3(rows[index].consumption[2] + rows[index].consumption[3]);

    if ((importTotal > maximum) || (exportTotal > maximum))
    {
      outcome = ESP_ERR_INVALID_ARG;
      snprintf(result->firstError, sizeof result->firstError,
               "row %lu: the combined T1+T2 consumption exceeds %.3f", (unsigned long)(index + 1u),
               (double)maximum);
      free(rows);
      return outcome;
    }
  }

  if ((rowCount > 1u) && ((rows[0].consumption[0] != 0.0f) || (rows[0].consumption[1] != 0.0f) ||
                          (rows[0].consumption[2] != 0.0f) || (rows[0].consumption[3] != 0.0f) ||
                          (rows[0].consumption[4] != 0.0f)))
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError,
             "the oldest row has no older baseline, so its consumption must be zero");
    free(rows);
    return outcome;
  }

  //-- Preserve each row's own amounts and network share; copy only the five
  //-- cumulative channels from the latest telegram into the newest row.
  for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
  {
    *editorChannelField(&rows[rowCount - 1u].record, channel) =
        *editorChannelFieldConst(anchor, channel);
  }

  for (uint32_t index = rowCount - 1u; index > 0u; index--)
  {
    ConsumptionImportRow* newer = &rows[index];
    ConsumptionImportRow* older = &rows[index - 1u];

    for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
    {
      const int64_t newerMilli =
          llroundf(*editorChannelFieldConst(&newer->record, channel) * 1000.0f);
      const int64_t useMilli = llroundf(newer->consumption[channel] * 1000.0f);

      *editorChannelField(&older->record, channel) = (float)(newerMilli - useMilli) / 1000.0f;
    }
  }

  //-- Blank tariff amounts are valued directly from the entered period
  //-- consumption, not from a second pair of reconstructed counters.
  for (uint32_t index = 0u; index < rowCount; index++)
  {
    ConsumptionImportRow* row = &rows[index];
    float rates[3] = {NAN, NAN, NAN};

    if (row->missingImport || row->missingExport || row->missingGas)
    {
      importedRates(ring, row->timeStamp, rates);
    }

    if (row->missingImport)
    {
      row->record.tariffAmountImportEuro = editorRound2(
          importedAmount(row->consumption[0] + row->consumption[1], rates[0], &row->unpriced));
    }

    if (row->missingExport)
    {
      row->record.tariffAmountExportEuro = editorRound2(
          importedAmount(row->consumption[2] + row->consumption[3], rates[1], &row->unpriced));
    }

    if (row->missingGas)
    {
      row->record.tariffAmountGasEuro =
          editorRound2(importedAmount(row->consumption[4], rates[2], &row->unpriced));
    }
  }

  for (uint32_t index = 0u; index < rowCount; index++)
  {
    const ConsumptionImportRow* row = &rows[index];
    const uint32_t written = result->bucketsWritten;
    (void)storeImportedRow(row->timeStamp, &row->record, row->keyText, result);

    if ((result->bucketsWritten != written) &&
        (row->missingImport || row->missingExport || row->missingGas))
    {
      markImportedRow(ring, row->timeStamp, row->unpriced);
    }
  }

  LOGGER_LOGI(
      tag,
      "populate %s ring from %s (%s): %lu line(s) read, %lu written, %lu rejected, %lu refused",
      rings[ring].name, path, populateModeName(mode), (unsigned long)result->rowsRead,
      (unsigned long)result->bucketsWritten, (unsigned long)result->rowsRejected,
      (unsigned long)result->bucketsRefused);

  free(rows);
  return outcome;
}

//-- --------------------------------------------------------------------------
//-- Ringfile JSON import
//-- --------------------------------------------------------------------------

#define STORE_JSON_MAX_BYTES (64u * 1024u)

typedef struct
{
  uint64_t timeStamp;
  uint32_t order;
  loggerMeterRecord record;
  char keyText[16];
} JsonImportRow;

static int jsonImportRowCompare(const void* left, const void* right)
{
  const JsonImportRow* a = (const JsonImportRow*)left;
  const JsonImportRow* b = (const JsonImportRow*)right;

  if (a->timeStamp < b->timeStamp)
  {
    return -1;
  }

  if (a->timeStamp > b->timeStamp)
  {
    return 1;
  }

  return (a->order > b->order) - (a->order < b->order);
}

static bool jsonImportNumber(const cJSON* object, const char* name, float* outValue)
{
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, name);

  if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) || (item->valuedouble > FLT_MAX) ||
      (item->valuedouble < -FLT_MAX))
  {
    return false;
  }

  *outValue = (float)item->valuedouble;
  return isfinite(*outValue);
}

static bool jsonImportRow(loggerMeterRing_t ring, const cJSON* record, uint32_t order,
                          JsonImportRow* outRow)
{
  if (!cJSON_IsObject(record))
  {
    return false;
  }

  const cJSON* keyItem = cJSON_GetObjectItemCaseSensitive(record, "key");

  if (!cJSON_IsNumber(keyItem) || !isfinite(keyItem->valuedouble) || (keyItem->valuedouble < 0.0) ||
      (keyItem->valuedouble > 99999999.0) || (floor(keyItem->valuedouble) != keyItem->valuedouble))
  {
    return false;
  }

  const uint64_t key = (uint64_t)keyItem->valuedouble;
  uint64_t timeStamp = 0u;

  if (!editorKeyToTimeStamp(ring, key, &timeStamp))
  {
    return false;
  }

  static const char* const readingNames[LOGGER_STORE_EDITOR_CHANNELS] = {"edT1", "edT2", "erT1",
                                                                         "erT2", "gas"};
  float readings[LOGGER_STORE_EDITOR_CHANNELS];

  for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
  {
    if (!jsonImportNumber(record, readingNames[channel], &readings[channel]))
    {
      return false;
    }

    *editorChannelField(&outRow->record, channel) = editorRound3(readings[channel]);
  }

  if (!jsonImportNumber(record, "ti", &outRow->record.tariffAmountImportEuro) ||
      !jsonImportNumber(record, "te", &outRow->record.tariffAmountExportEuro) ||
      !jsonImportNumber(record, "tG", &outRow->record.tariffAmountGasEuro) ||
      !jsonImportNumber(record, "nc", &outRow->record.networkCostsEuro))
  {
    return false;
  }

  outRow->record.tariffAmountImportEuro = editorRound2(outRow->record.tariffAmountImportEuro);
  outRow->record.tariffAmountExportEuro = editorRound2(outRow->record.tariffAmountExportEuro);
  outRow->record.tariffAmountGasEuro = editorRound2(outRow->record.tariffAmountGasEuro);
  outRow->record.networkCostsEuro = editorRound2(outRow->record.networkCostsEuro);
  outRow->timeStamp = timeStamp;
  outRow->order = order;

  const int keyWidth = (ring == LOGGER_RING_HOURS) ? 8 : ((ring == LOGGER_RING_DAYS) ? 6 : 4);
  snprintf(outRow->keyText, sizeof outRow->keyText, "%0*" PRIu64, keyWidth, key);
  return true;
}

static esp_err_t importJsonRingFile(loggerMeterRing_t ring, const char* relativePath,
                                    loggerPopulateMode_t mode, loggerStoreImportResult* result)
{
  char path[STORE_IMPORT_PATH_BYTES];
  snprintf(path, sizeof path, "%s/%s", STORE_MOUNT_POINT, relativePath);

  FILE* file = NULL;
  char* text = NULL;
  cJSON* root = NULL;
  JsonImportRow* rows = NULL;
  esp_err_t outcome = ESP_OK;
  long fileLength = 0;

  file = fopen(path, "rb");

  if (file == NULL)
  {
    snprintf(result->firstError, sizeof result->firstError, "cannot open '%.60s' (errno %d)",
             relativePath, errno);
    return ESP_ERR_NOT_FOUND;
  }

  if ((fseek(file, 0, SEEK_END) != 0) || ((fileLength = ftell(file)) <= 0))
  {
    outcome = ESP_ERR_INVALID_SIZE;
    snprintf(result->firstError, sizeof result->firstError, "JSON document is empty or unreadable");
    goto cleanup;
  }

  if ((unsigned long)fileLength > STORE_JSON_MAX_BYTES)
  {
    outcome = ESP_ERR_INVALID_SIZE;
    snprintf(result->firstError, sizeof result->firstError, "JSON document exceeds %u bytes",
             (unsigned)STORE_JSON_MAX_BYTES);
    goto cleanup;
  }

  rewind(file);
  text = storeAllocateZeroed((size_t)fileLength + 1u, sizeof *text);

  if (text == NULL)
  {
    outcome = ESP_ERR_NO_MEM;
    snprintf(result->firstError, sizeof result->firstError, "out of memory for the JSON document");
    goto cleanup;
  }

  const size_t readCount = fread(text, 1u, (size_t)fileLength, file);

  if ((readCount != (size_t)fileLength) || (ferror(file) != 0))
  {
    outcome = ESP_FAIL;
    snprintf(result->firstError, sizeof result->firstError, "could not read the JSON document");
    goto cleanup;
  }

  if (memchr(text, '\0', (size_t)fileLength) != NULL)
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError, "JSON document contains a NUL byte");
    goto cleanup;
  }

  if (!loggerJsonGuardValidate(text, (size_t)fileLength, result->firstError,
                               sizeof result->firstError))
  {
    outcome = ESP_ERR_INVALID_ARG;
    goto cleanup;
  }

  root = cJSON_Parse(text);

  if ((root == NULL) || !cJSON_IsObject(root))
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError, "invalid JSON document");
    goto cleanup;
  }

  const cJSON* type = cJSON_GetObjectItemCaseSensitive(root, "type");
  const cJSON* ringName = cJSON_GetObjectItemCaseSensitive(root, "ring");
  loggerMeterRing_t documentRing = LOGGER_RING_HOURS;

  if (!cJSON_IsString(type) || (strcmp(type->valuestring, "ringfile") != 0) ||
      !cJSON_IsString(ringName) || !loggerStoreRingFromName(ringName->valuestring, &documentRing) ||
      (documentRing != ring))
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError,
             "JSON document is not a ringfile for the selected %s ring", loggerStoreRingName(ring));
    goto cleanup;
  }

  const cJSON* records = cJSON_GetObjectItemCaseSensitive(root, "records");

  if (!cJSON_IsArray(records))
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError, "JSON ringfile has no records array");
    goto cleanup;
  }

  const int arrayCount = cJSON_GetArraySize(records);

  if ((arrayCount <= 0) || ((uint32_t)arrayCount > STORE_IMPORT_MAX_ROWS))
  {
    outcome = ESP_ERR_INVALID_SIZE;
    snprintf(result->firstError, sizeof result->firstError,
             "JSON ringfile must contain 1..%u records", (unsigned)STORE_IMPORT_MAX_ROWS);
    goto cleanup;
  }

  const cJSON* countItem = cJSON_GetObjectItemCaseSensitive(root, "count");

  if ((countItem != NULL) &&
      (!cJSON_IsNumber(countItem) || (countItem->valuedouble != (double)arrayCount)))
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError,
             "JSON ringfile count does not match its records array");
    goto cleanup;
  }

  const cJSON* available = cJSON_GetObjectItemCaseSensitive(root, "available");

  if ((available != NULL) && (!cJSON_IsBool(available) || !cJSON_IsTrue(available)))
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError, "JSON ringfile is not available");
    goto cleanup;
  }

  rows = storeAllocateZeroed((size_t)arrayCount, sizeof *rows);

  if (rows == NULL)
  {
    outcome = ESP_ERR_NO_MEM;
    snprintf(result->firstError, sizeof result->firstError, "out of memory for the JSON rows");
    goto cleanup;
  }

  uint32_t rowCount = 0u;
  const cJSON* record = NULL;

  cJSON_ArrayForEach(record, records)
  {
    result->rowsRead++;
    JsonImportRow row;
    memset(&row, 0, sizeof row);

    if (!jsonImportRow(ring, record, rowCount, &row))
    {
      result->rowsRejected++;
      outcome = ESP_ERR_INVALID_ARG;
      snprintf(result->firstError, sizeof result->firstError,
               "record %lu rejected: invalid key or value", (unsigned long)result->rowsRead);
      goto cleanup;
    }

    rows[rowCount++] = row;
  }

  if (rowCount == 0u)
  {
    outcome = ESP_ERR_INVALID_ARG;
    snprintf(result->firstError, sizeof result->firstError, "JSON ringfile has no valid records");
    goto cleanup;
  }

  qsort(rows, rowCount, sizeof *rows, jsonImportRowCompare);

  for (uint32_t index = 0u; index < rowCount; index++)
  {
    (void)storeImportedRow(rows[index].timeStamp, &rows[index].record, rows[index].keyText, result);
  }

  LOGGER_LOGI(tag,
              "populate %s ring from %s (%s): %lu record(s) read, %lu written, %lu rejected, "
              "%lu refused",
              rings[ring].name, path, populateModeName(mode), (unsigned long)result->rowsRead,
              (unsigned long)result->bucketsWritten, (unsigned long)result->rowsRejected,
              (unsigned long)result->bucketsRefused);

cleanup:
  if (file != NULL)
  {
    fclose(file);
  }

  free(text);
  free(rows);
  cJSON_Delete(root);
  return outcome;
}

//-- The ring library keeps one directory entry per slot in internal RAM and,
//-- when it cannot allocate them, silently rescans the flash for every slot:
//-- an import then takes minutes. Refuse it unless there is ample room.
#define STORE_DIR_ENTRY_BYTES 40u

static bool importMemoryAvailable(const MeterRing* ring, loggerStoreImportResult* result)
{
  const size_t need = 2u * STORE_DIR_ENTRY_BYTES * ((size_t)ring->maxRecords + 1u);
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

  if (largest >= need)
  {
    return true;
  }

  snprintf(result->firstError, sizeof result->firstError,
           "nothing changed: not enough internal memory (%u of %u bytes), try again",
           (unsigned)largest, (unsigned)need);
  LOGGER_LOGW(tag, "populate %s ring refused: %s", ring->name, result->firstError);
  return false;
}

//-- Runs one import into a candidate ring and publishes it only when the
//-- whole import is acceptable; the live ring is untouched otherwise. The
//-- caller holds both store locks.
static void runImportTransaction(ImportJob* job)
{
  MeterRing* active = &rings[job->ring];
  loggerStoreImportResult* result = job->result;

  if (active->handle == NULL)
  {
    job->outcome = ESP_ERR_INVALID_STATE;
    snprintf(result->firstError, sizeof result->firstError, "the ring is not available");
    return;
  }

  if (!importMemoryAvailable(active, result))
  {
    job->outcome = ESP_ERR_NO_MEM;
    return;
  }

  job->outcome = loggerStoreCandidateBegin(&importCandidate, active->path, active->handle,
                                           active->schemaId, job->mode);

  if (job->outcome != ESP_OK)
  {
    snprintf(result->firstError, sizeof result->firstError,
             "nothing changed: no candidate ring (%s)", importErrName(job->outcome));
    return;
  }

  if (job->jsonFormat)
  {
    job->outcome = importJsonRingFile(job->ring, job->relativePath, job->mode, job->result);
  }
  else if (job->consumptionFormat)
  {
    job->outcome = importConsumptionRingFile(job->ring, job->relativePath, job->mode, job->byColumn,
                                             &job->anchor, job->result);
  }
  else
  {
    job->outcome = importRingFile(job->ring, job->relativePath, job->mode, job->result);
  }

  const char* problem = "";

  if ((job->outcome == ESP_OK) && !loggerStoreCandidateAcceptable(&importCandidate, result))
  {
    job->outcome = (importCandidate.failure != ESP_OK) ? importCandidate.failure : ESP_FAIL;
    problem = (importCandidate.failure != ESP_OK) ? "a write failed"
              : (result->bucketsRefused > 0u)     ? "rows were refused"
                                                  : "lines were rejected";
  }

  //-- Nothing written: the live ring already is the result.
  if ((job->outcome == ESP_OK) && (result->bucketsWritten > 0u))
  {
    job->outcome = loggerStoreCandidateFinish(&importCandidate);
    problem = "the candidate ring did not verify";

    if (job->outcome == ESP_OK)
    {
      announceCommit(active);
      job->outcome = loggerStoreSwapRing(active->path, importCandidate.path, &active->handle,
                                         reopenMeterRing, active, &problem);
    }
  }

  if (job->outcome != ESP_OK)
  {
    result->bucketsWritten = 0u;

    if (problem[0] != '\0')
    {
      char first[sizeof result->firstError];
      snprintf(first, sizeof first, "%s", result->firstError);
      snprintf(result->firstError, sizeof result->firstError, "nothing changed, %s%s%.50s", problem,
               (first[0] != '\0') ? ": " : "", first);
    }

    LOGGER_LOGW(tag, "populate %s ring failed: %s", active->name, result->firstError);
  }

  loggerStoreCandidateDiscard(&importCandidate);
}

//-- One queued import, on the store task between two snapshots. The import
//-- is a whole-ring writer: it never runs alongside an editor Save (writer
//-- lock) or a walk of the handle it swaps (access lock).
static void runImportJob(ImportJob* job)
{
  if (!storeTakeLocks(pdMS_TO_TICKS(60000)))
  {
    job->outcome = ESP_ERR_INVALID_STATE;
    snprintf(job->result->firstError, sizeof job->result->firstError,
             "the ring is busy (another writer or a long read); try again");
    return;
  }

  runImportTransaction(job);
  storeReleaseLocks();
}

//-- Selects JSON import by the .json suffix or by a leading JSON object,
//-- while keeping extension-less and legacy CSV files on their existing path.
static bool importJsonFormat(const char* relativePath)
{
  if ((relativePath == NULL) || (relativePath[0] == '\0'))
  {
    return false;
  }

  const size_t length = strlen(relativePath);

  if ((length >= 5u) && (strcasecmp(relativePath + length - 5u, ".json") == 0))
  {
    return true;
  }

  char path[STORE_IMPORT_PATH_BYTES];
  snprintf(path, sizeof path, "%s/%s", STORE_MOUNT_POINT, relativePath);
  FILE* file = fopen(path, "rb");

  if (file == NULL)
  {
    return false;
  }

  int character = 0;

  do
  {
    character = fgetc(file);
  } while ((character != EOF) && isspace((unsigned char)character));

  fclose(file);
  return character == '{';
}

//-- Shared body of the two populate entry points: byColumn false selects the
//-- English consumption header when present and otherwise uses the legacy
//-- OBIS path; true takes consumption columns in the ring's own order (the
//-- console confirmed a non-standard header).
static esp_err_t populateRingCommon(loggerMeterRing_t ring, const char* relativePath,
                                    loggerPopulateMode_t mode, bool byColumn,
                                    loggerStoreImportResult* result)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (relativePath == NULL) ||
      (relativePath[0] == '\0') || (result == NULL) || (mode < LOGGER_POPULATE_MERGE) ||
      (mode >= LOGGER_POPULATE_COUNT))
  {
    return ESP_ERR_INVALID_ARG;
  }

  memset(result, 0, sizeof *result);

  if (rings[ring].handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  //-- The import never leaves the mounted volume: no absolute path and no
  //-- parent traversal.
  if ((relativePath[0] == '/') || (strstr(relativePath, "..") != NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  SemaphoreHandle_t done = xSemaphoreCreateBinary();

  if (done == NULL)
  {
    return ESP_ERR_NO_MEM;
  }

  ImportJob job;
  memset(&job, 0, sizeof job);
  job.ring = ring;
  job.relativePath = relativePath;
  job.mode = mode;
  job.byColumn = byColumn;
  job.jsonFormat = importJsonFormat(relativePath);

  if (!job.jsonFormat)
  {
    job.outcome = csvInspectHeader(ring, relativePath, byColumn, &job.consumptionFormat, result);

    if (job.outcome != ESP_OK)
    {
      vSemaphoreDelete(done);
      return job.outcome;
    }
  }

  job.result = result;
  job.done = done;
  job.outcome = ESP_FAIL;

  //-- A consumption import needs its cumulative anchor first. Waiting here,
  //-- on the caller's task, keeps the store task and the locks free while the
  //-- next telegram arrives.
  if (job.consumptionFormat)
  {
    job.outcome = consumptionImportWaitAnchor(&job.anchor, result);

    if (job.outcome != ESP_OK)
    {
      vSemaphoreDelete(done);
      return job.outcome;
    }
  }

  ImportJob* queued = &job;

  if ((importQueue == NULL) || (xQueueSend(importQueue, &queued, pdMS_TO_TICKS(5000)) != pdTRUE))
  {
    vSemaphoreDelete(done);
    snprintf(result->firstError, sizeof result->firstError, "the meter store is busy; try again");
    return ESP_ERR_INVALID_STATE;
  }

  loggerStoreWake();

  //-- The store task owns the job until it answers.
  xSemaphoreTake(done, portMAX_DELAY);
  vSemaphoreDelete(done);

  return job.outcome;
}

esp_err_t loggerStorePopulateRing(loggerMeterRing_t ring, const char* relativePath,
                                  loggerPopulateMode_t mode, loggerStoreImportResult* result)
{
  return populateRingCommon(ring, relativePath, mode, false, result);
}

esp_err_t loggerStorePopulateRingByColumn(loggerMeterRing_t ring, const char* relativePath,
                                          loggerPopulateMode_t mode,
                                          loggerStoreImportResult* result)
{
  return populateRingCommon(ring, relativePath, mode, true, result);
}

static esp_err_t populateRingTextCommon(loggerMeterRing_t ring, const char* text, size_t length,
                                        loggerPopulateMode_t mode, loggerStoreImportResult* result,
                                        bool json)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (text == NULL) ||
      (result == NULL) || (mode < LOGGER_POPULATE_MERGE) || (mode >= LOGGER_POPULATE_COUNT))
  {
    return ESP_ERR_INVALID_ARG;
  }

  memset(result, 0, sizeof *result);
  const char* formatName = json ? "JSON" : "CSV";
  const size_t maximum = json ? STORE_JSON_MAX_BYTES : STORE_IMPORT_TEXT_MAX_BYTES;

  if ((length == 0u) || (length > maximum))
  {
    snprintf(result->firstError, sizeof result->firstError, "the %s body is empty or too large",
             formatName);
    return ESP_ERR_INVALID_SIZE;
  }

  if (memchr(text, '\0', length) != NULL)
  {
    snprintf(result->firstError, sizeof result->firstError, "the %s body contains a NUL byte",
             formatName);
    return ESP_ERR_INVALID_ARG;
  }

  if (rings[ring].handle == NULL)
  {
    snprintf(result->firstError, sizeof result->firstError, "the meter store is not running");
    return ESP_ERR_INVALID_STATE;
  }

  csvTextSequence++;

  if (csvTextSequence == 0u)
  {
    csvTextSequence++;
  }

  const char* extension = json ? ".json" : ".csv";
  char relativeName[80];
  snprintf(relativeName, sizeof relativeName, ".api-v3-%" PRIu32 "-%s%s", csvTextSequence,
           loggerStoreRingName(ring), extension);

  char path[STORE_IMPORT_PATH_BYTES];
  snprintf(path, sizeof path, "%s/%s", STORE_MOUNT_POINT, relativeName);
  FILE* file = fopen(path, "wb");

  if (file == NULL)
  {
    snprintf(result->firstError, sizeof result->firstError,
             "could not create the temporary %s (errno %d)", formatName, errno);
    return ESP_FAIL;
  }

  const size_t written = fwrite(text, 1u, length, file);
  const int flushResult = fflush(file);
  const int closeResult = fclose(file);

  if ((written != length) || (flushResult != 0) || (closeResult != 0))
  {
    (void)unlink(path);
    snprintf(result->firstError, sizeof result->firstError, "could not write the temporary %s",
             formatName);
    return ESP_FAIL;
  }

  const esp_err_t outcome = populateRingCommon(ring, relativeName, mode, false, result);
  (void)unlink(path);
  return outcome;
}

esp_err_t loggerStorePopulateRingText(loggerMeterRing_t ring, const char* text, size_t length,
                                      loggerPopulateMode_t mode, loggerStoreImportResult* result)
{
  return populateRingTextCommon(ring, text, length, mode, result, false);
}

esp_err_t loggerStorePopulateRingJsonText(loggerMeterRing_t ring, const char* text, size_t length,
                                          loggerPopulateMode_t mode,
                                          loggerStoreImportResult* result)
{
  return populateRingTextCommon(ring, text, length, mode, result, true);
}

esp_err_t loggerStoreCsvHeaderStandard(loggerMeterRing_t ring, const char* relativePath,
                                       bool* outStandard)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (relativePath == NULL) ||
      (relativePath[0] == '\0') || (outStandard == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  if ((relativePath[0] == '/') || (strstr(relativePath, "..") != NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (loggerStoreMountPoint() == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  *outStandard = false;

  char path[STORE_IMPORT_PATH_BYTES];
  snprintf(path, sizeof path, "%s/%s", STORE_MOUNT_POINT, relativePath);

  FILE* file = fopen(path, "r");

  if (file == NULL)
  {
    return ESP_ERR_NOT_FOUND;
  }

  if (importJsonFormat(relativePath))
  {
    fclose(file);
    *outStandard = true;
    return ESP_OK;
  }

  esp_err_t outcome = ESP_ERR_INVALID_ARG;
  char line[STORE_IMPORT_LINE_BYTES];
  bool truncated = false;
  bool hasNul = false;
  esp_err_t readResult = ESP_OK;

  //-- Use the same complete mapping as the import. A false answer asks the
  //-- console for its explicit positional override; the override still runs
  //-- through csvInspectHeader and cannot bypass rubric or row validation.
  while (outcome != ESP_OK &&
         (readResult = readCsvLine(file, line, sizeof line, &truncated, &hasNul)) == ESP_OK)
  {
    if (truncated || hasNul)
    {
      break;
    }

    char copy[STORE_IMPORT_LINE_BYTES];
    snprintf(copy, sizeof copy, "%s", line);
    char* text = trimText(copy);

    if (text[0] == '\0')
    {
      continue;
    }

    char* fields[STORE_IMPORT_MAX_COLUMNS];
    bool columnOverflow = false;
    uint8_t columnCount = splitCsvLine(text, fields, STORE_IMPORT_MAX_COLUMNS, &columnOverflow);

    if (columnOverflow)
    {
      break;
    }

    for (uint8_t index = 0u; index < columnCount; index++)
    {
      fields[index] = trimText(fields[index]);
    }

    ImportField fieldOfColumn[STORE_IMPORT_MAX_COLUMNS];
    bool consumption = false;
    loggerStoreImportResult validation;
    memset(&validation, 0, sizeof validation);
    const esp_err_t mapped =
        importMapHeader(ring, fields, columnCount, false, fieldOfColumn, &consumption, &validation);
    *outStandard = (mapped == ESP_OK);
    outcome = ESP_OK;
  }

  if ((readResult != ESP_OK) && (readResult != ESP_ERR_NOT_FOUND))
  {
    outcome = ESP_FAIL;
  }

  fclose(file);

  return outcome;
}

//-- --------------------------------------------------------------------------
//-- Csv export (ring2csv)
//-- --------------------------------------------------------------------------

//-- Report the memory state at the point of failure. The internal and external
//-- heaps are deliberately separate: a large PSRAM allocation does not make a
//-- contiguous internal block available to a task stack or a stdio buffer.
static void logCsvExportFailure(const char* operation, loggerMeterRing_t ring, size_t requested,
                                uint32_t records, esp_err_t error, int errorNumber)
{
  const uint64_t uptimeMs = (uint64_t)(esp_timer_get_time() / 1000);

  LOGGER_LOGE(tag,
              "CSV export failed: operation=%s ring=%s requested=%lu records=%" PRIu32
              " freeInternal=%lu largestInternal=%lu minInternal=%lu freePsram=%lu "
              "largestPsram=%lu minPsram=%lu uptimeMs=%" PRIu64 " error=%s errno=%d",
              operation, loggerStoreRingName(ring), (unsigned long)requested, records,
              (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
              (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
              (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
              (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
              (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
              (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM), uptimeMs,
              esp_err_to_name(error), errorNumber);
}

//-- The export walks and writes through ring_file_store and LittleFS just
//-- like the import, so it runs on a one-shot task; its stack is wider than
//-- the import's because the entry array below rides on it.
#define STORE_EXPORT_TASK_STACK_BYTES 12288
#define STORE_EXPORT_TASK_PRIORITY 4

//-- The retained window is bounded by the largest ring capacity (hours);
//-- the walk can never commit more records than that.
#define STORE_EXPORT_MAX_RECORDS 80u
#define STORE_EXPORT_LINE_BYTES 512u
#define STORE_EXPORT_CHUNK_BYTES 1024u

//-- Default export name: the wall-clock stamp YYMMDDhhmm of the export moment
//-- plus the ring selector and the requested extension ("2611240730-hours.csv"
//-- or "2611240730-hours.json"), so consecutive exports never overwrite each
//-- other on the volume. A wall clock that never synchronised stamps zeros.
static void exportDefaultName(loggerMeterRing_t ring, const char* extension, char* outName,
                              size_t outSize)
{
  char stamp[16] = "0000000000";
  time_t now = time(NULL);
  struct tm brokenTime;

  if ((now >= (time_t)STORE_CLOCK_SYNCED_EPOCH) && (localtime_r(&now, &brokenTime) != NULL))
  {
    strftime(stamp, sizeof stamp, "%y%m%d%H%M", &brokenTime);
  }

  snprintf(outName, outSize, "%s-%s%s", stamp, loggerStoreRingName(ring), extension);
}

//-- The export walks the complete logical ring newest first, including the
//-- staged row and corrupt keys, and writes period consumption rather than
//-- cumulative readings. The caller may hand an already open stream (for
//-- example the legacy in-memory compatibility export); with file NULL the
//-- volume file is opened
//-- and closed here like the console's ring2csv always did: relativeName names
//-- it at the volume root (already validated by the caller; NULL keeps the
//-- default YYMMDDhhmm-<name>.csv) and newestFirst picks newest period first,
//-- the spelling ring2csv writes, while the API download keeps oldest first.
//-- One period quantity on the stored millivalue grid. The newest row uses
//-- the immediately older retained row as its baseline; the oldest row has
//-- no baseline and exports zero, which the import treats as its baseline.
static float exportConsumptionDelta(const loggerMeterRecord* newer, const loggerMeterRecord* older,
                                    uint32_t channel)
{
  if (older == NULL)
  {
    return 0.0f;
  }

  const int64_t newerMilli = llroundf(*editorChannelFieldConst(newer, channel) * 1000.0f);
  const int64_t olderMilli = llroundf(*editorChannelFieldConst(older, channel) * 1000.0f);

  return (float)(newerMilli - olderMilli) / 1000.0f;
}

static const char* exportKeyName(loggerMeterRing_t ring)
{
  if (ring == LOGGER_RING_HOURS)
  {
    return "YYMMDDHH";
  }

  return (ring == LOGGER_RING_DAYS) ? "YYMMDD" : "YYMM";
}

//-- Format one row exactly like the established fprintf-based CSV writer. A
//-- bounded line buffer makes an oversized value an error instead of silently
//-- truncating a download.
static esp_err_t exportFormatCsvLine(loggerMeterRing_t ring, const MeterRingEntry* entries,
                                     uint32_t collected, uint32_t logicalIndex, char* buffer,
                                     size_t bufferSize, size_t* outLength)
{
  MeterRing* active = &rings[ring];
  const MeterRingEntry* record = &entries[logicalIndex];
  const MeterRingEntry* olderEntry =
      ((logicalIndex + 1u) < collected) ? &entries[logicalIndex + 1u] : NULL;
  const loggerMeterRecord* meter = &record->meter;
  const loggerMeterRecord* older = (olderEntry != NULL) ? &olderEntry->meter : NULL;
  const uint64_t key = record->keys.usedKey % active->centuryModulus;
  const int keyWidth = (ring == LOGGER_RING_HOURS) ? 8 : ((ring == LOGGER_RING_DAYS) ? 6 : 4);
  const int length =
      snprintf(buffer, bufferSize, "%0*" PRIu64 ";%.3f;%.3f;%.3f;%.3f;%.3f;%.2f;%.2f;%.2f;%.2f\r\n",
               keyWidth, key, exportConsumptionDelta(meter, older, 0u),
               exportConsumptionDelta(meter, older, 1u), exportConsumptionDelta(meter, older, 2u),
               exportConsumptionDelta(meter, older, 3u), exportConsumptionDelta(meter, older, 4u),
               meter->tariffAmountImportEuro, meter->tariffAmountExportEuro,
               meter->tariffAmountGasEuro, meter->networkCostsEuro);

  if ((length < 0) || ((size_t)length >= bufferSize))
  {
    return ESP_ERR_INVALID_SIZE;
  }

  *outLength = (size_t)length;
  return ESP_OK;
}

//-- Append to a bounded output chunk and flush it before it can grow. The
//-- HTTP download therefore uses bounded memory instead of a whole CSV buffer.
static esp_err_t exportAppendChunk(char* chunk, size_t* chunkLength, const char* data,
                                   size_t length, loggerStoreCsvChunkWriter writer, void* userData)
{
  while (length > 0u)
  {
    const size_t available = STORE_EXPORT_CHUNK_BYTES - *chunkLength;
    const size_t copy = (length < available) ? length : available;
    memcpy(chunk + *chunkLength, data, copy);
    *chunkLength += copy;
    data += copy;
    length -= copy;

    if (*chunkLength == STORE_EXPORT_CHUNK_BYTES)
    {
      const esp_err_t outcome = writer(chunk, *chunkLength, userData);

      if (outcome != ESP_OK)
      {
        return outcome;
      }

      *chunkLength = 0u;
    }
  }

  return ESP_OK;
}

//-- Write the header and all snapshot rows through one bounded chunk path.
//-- The row order and numeric formatting match the established ring2csv output.
static esp_err_t exportWriteCsvEntries(loggerMeterRing_t ring, const MeterRingEntry* entries,
                                       uint32_t collected, bool newestFirst,
                                       loggerStoreCsvChunkWriter writer, void* userData)
{
  char chunk[STORE_EXPORT_CHUNK_BYTES];
  size_t chunkLength = 0u;
  char line[STORE_EXPORT_LINE_BYTES];
  size_t lineLength = 0u;
  const int headerLength =
      snprintf(line, sizeof line,
               "%s;Import T1;Import T2;Export T1;Export T2;Gas consumption;ti;te;tg;nc\r\n",
               exportKeyName(ring));

  if ((headerLength < 0) || ((size_t)headerLength >= sizeof line))
  {
    return ESP_ERR_INVALID_SIZE;
  }

  esp_err_t outcome =
      exportAppendChunk(chunk, &chunkLength, line, (size_t)headerLength, writer, userData);

  if (outcome != ESP_OK)
  {
    return outcome;
  }

  for (uint32_t index = 0u; index < collected; index++)
  {
    const uint32_t logicalIndex = newestFirst ? index : (collected - 1u - index);
    outcome =
        exportFormatCsvLine(ring, entries, collected, logicalIndex, line, sizeof line, &lineLength);

    if (outcome != ESP_OK)
    {
      return outcome;
    }

    outcome = exportAppendChunk(chunk, &chunkLength, line, lineLength, writer, userData);

    if (outcome != ESP_OK)
    {
      return outcome;
    }
  }

  return (chunkLength > 0u) ? writer(chunk, chunkLength, userData) : ESP_OK;
}

static esp_err_t exportRingFile(loggerMeterRing_t ring, FILE* file, const char* relativeName,
                                bool newestFirst, uint32_t* outRecords)
{
  MeterRing* active = &rings[ring];

  if (active->handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  //-- Keep the full ring walk out of the small internal task stack. The
  //-- export task already runs close to the largest internal free block.
  MeterRingEntry* entries = storeAllocateZeroed(STORE_EXPORT_MAX_RECORDS, sizeof *entries);

  if (entries == NULL)
  {
    const int errorNumber = errno;
    logCsvExportFailure("allocate ring snapshot", ring,
                        (size_t)STORE_EXPORT_MAX_RECORDS * sizeof *entries,
                        STORE_EXPORT_MAX_RECORDS, ESP_ERR_NO_MEM, errorNumber);
    return ESP_ERR_NO_MEM;
  }

  uint32_t collected = 0u;
  uint32_t capacity = 0u;
  esp_err_t result =
      editorWalkRing(ring, entries, NULL, STORE_EXPORT_MAX_RECORDS, &collected, &capacity);

  if (result != ESP_OK)
  {
    const int errorNumber = errno;
    logCsvExportFailure("walk ring snapshot", ring, 0u, collected, result, errorNumber);
    free(entries);
    return result;
  }

  bool ownFile = (file == NULL);
  char path[STORE_IMPORT_PATH_BYTES];
  path[0] = '\0';

  if (ownFile)
  {
    if (relativeName != NULL)
    {
      snprintf(path, sizeof path, STORE_MOUNT_POINT "/%s", relativeName);
    }
    else
    {
      //-- The generated name is at most stamp + '-' + selector + ".csv";
      //-- the modest buffer keeps the mount-point concatenation provably
      //-- safe against the path size.
      char defaultName[64];
      exportDefaultName(ring, ".csv", defaultName, sizeof defaultName);
      snprintf(path, sizeof path, STORE_MOUNT_POINT "/%s", defaultName);
    }

    file = fopen(path, "w");

    if (file == NULL)
    {
      const int errorNumber = errno;
      LOGGER_LOGW(tag, "ring2csv could not open %s: errno %d", path, errorNumber);
      logCsvExportFailure("open CSV output file", ring, 0u, collected, ESP_FAIL, errorNumber);
      free(entries);
      return ESP_FAIL;
    }
  }

  fprintf(file, "%s;Import T1;Import T2;Export T1;Export T2;Gas consumption;ti;te;tg;nc\r\n",
          exportKeyName(ring));

  //-- The buffer holds the records newest first. Compute each delta against
  //-- the next logical row before reversing the output order for the API.
  for (uint32_t index = 0u; index < collected; index++)
  {
    const uint32_t logicalIndex = newestFirst ? index : (collected - 1u - index);
    const MeterRingEntry* record = &entries[logicalIndex];
    const MeterRingEntry* olderEntry =
        ((logicalIndex + 1u) < collected) ? &entries[logicalIndex + 1u] : NULL;
    const loggerMeterRecord* meter = &record->meter;
    const loggerMeterRecord* older = (olderEntry != NULL) ? &olderEntry->meter : NULL;
    const uint64_t key = record->keys.usedKey % active->centuryModulus;
    const int keyWidth = (ring == LOGGER_RING_HOURS) ? 8 : ((ring == LOGGER_RING_DAYS) ? 6 : 4);

    fprintf(file, "%0*" PRIu64 ";%.3f;%.3f;%.3f;%.3f;%.3f;%.2f;%.2f;%.2f;%.2f\r\n", keyWidth, key,
            exportConsumptionDelta(meter, older, 0u), exportConsumptionDelta(meter, older, 1u),
            exportConsumptionDelta(meter, older, 2u), exportConsumptionDelta(meter, older, 3u),
            exportConsumptionDelta(meter, older, 4u), meter->tariffAmountImportEuro,
            meter->tariffAmountExportEuro, meter->tariffAmountGasEuro, meter->networkCostsEuro);
  }

  bool writeFailed = (ferror(file) != 0);
  int writeError = errno;

  if (ownFile && (fclose(file) != 0))
  {
    writeFailed = true;
    writeError = errno;
  }

  if (writeFailed)
  {
    const esp_err_t writeResult = (writeError == ENOMEM) ? ESP_ERR_NO_MEM : ESP_FAIL;
    logCsvExportFailure("write CSV output", ring, 0u, collected, writeResult, writeError);
    free(entries);
    return writeResult;
  }

  if (outRecords != NULL)
  {
    *outRecords = collected;
  }

  if (ownFile)
  {
    LOGGER_LOGI(tag, "ring2csv wrote %" PRIu32 " record(s) of the %s ring to %s", collected,
                active->name, path);
  }

  free(entries);
  return ESP_OK;
}

esp_err_t loggerStoreRingCsvStream(loggerMeterRing_t ring, loggerStoreCsvChunkWriter writer,
                                   void* userData, uint32_t* outRecords)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (writer == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (outRecords != NULL)
  {
    *outRecords = 0u;
  }

  if (rings[ring].handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  //-- Only the snapshot needs the ring handle. It is copied before any
  //-- network write, so the access lock is released before the caller can
  //-- block on a slow or disconnected HTTP client.
  MeterRingEntry* entries = storeAllocateZeroed(STORE_EXPORT_MAX_RECORDS, sizeof *entries);

  if (entries == NULL)
  {
    const int errorNumber = errno;
    logCsvExportFailure("allocate streaming ring snapshot", ring,
                        (size_t)STORE_EXPORT_MAX_RECORDS * sizeof *entries,
                        STORE_EXPORT_MAX_RECORDS, ESP_ERR_NO_MEM, errorNumber);
    return ESP_ERR_NO_MEM;
  }

  if (!storeTakeAccess(pdMS_TO_TICKS(60000)))
  {
    free(entries);
    return ESP_ERR_INVALID_STATE;
  }

  uint32_t collected = 0u;
  uint32_t capacity = 0u;
  esp_err_t outcome =
      editorWalkRing(ring, entries, NULL, STORE_EXPORT_MAX_RECORDS, &collected, &capacity);
  storeReleaseAccess();

  if (outcome != ESP_OK)
  {
    const int errorNumber = errno;
    logCsvExportFailure("walk streaming ring snapshot", ring, 0u, collected, outcome, errorNumber);
    free(entries);
    return outcome;
  }

  outcome = exportWriteCsvEntries(ring, entries, collected, false, writer, userData);

  if (outcome == ESP_OK)
  {
    if (outRecords != NULL)
    {
      *outRecords = collected;
    }
  }
  else
  {
    const int errorNumber = errno;
    logCsvExportFailure("stream CSV response", ring, 0u, collected, outcome, errorNumber);
  }

  free(entries);
  return outcome;
}

//-- Writes one JSON string token with the same escaping as the web API.
static void writeJsonString(FILE* file, const char* value)
{
  fputc('"', file);

  for (const char* cursor = value; *cursor != '\0'; cursor++)
  {
    const char character = *cursor;

    if ((character == '"') || (character == '\\'))
    {
      fprintf(file, "\\%c", character);
    }
    else if ((unsigned char)character < 0x20u)
    {
      fprintf(file, "\\u%04X", (unsigned)(unsigned char)character);
    }
    else
    {
      fputc((unsigned char)character, file);
    }
  }

  fputc('"', file);
}

//-- Renders the ringfile document shared by the telnet export and the API.
//-- The field order, numeric precision and row order deliberately match
//-- appendRingFileJson() in logger_web.c byte for byte.
static void writeRingFileJson(FILE* file, loggerMeterRing_t ring, const loggerStoreEditorMeta* meta,
                              const loggerStoreEditorRecord* rows, uint32_t count, bool available)
{
  static const char* const consumptionNames[LOGGER_STORE_EDITOR_CHANNELS] = {"edT1", "edT2", "erT1",
                                                                             "erT2", "gas"};

  fprintf(file, "{\"type\":\"ringfile\",\"ring\":\"%s\",\"records\":[", loggerStoreRingName(ring));

  for (uint32_t index = 0u; index < count; index++)
  {
    const loggerStoreEditorRecord* row = &rows[index];
    const loggerStoreEditorRecord* older = ((index + 1u) < count) ? &rows[index + 1u] : NULL;
    const loggerMeterRecord* record = &row->record;

    fprintf(file,
            "%s{\"key\":%" PRIu64 ",\"edT1\":%.3f,\"edT2\":%.3f,\"erT1\":%.3f,\"erT2\":%.3f,"
            "\"gas\":%.3f,\"ti\":%.2f,\"te\":%.2f,\"tG\":%.2f,\"nc\":%.2f",
            (index == 0u) ? "" : ",", row->key, record->energyDeliveredTariff1Kwh,
            record->energyDeliveredTariff2Kwh, record->energyReturnedTariff1Kwh,
            record->energyReturnedTariff2Kwh, record->gasDeliveredM3,
            record->tariffAmountImportEuro, record->tariffAmountExportEuro,
            record->tariffAmountGasEuro, record->networkCostsEuro);
    fprintf(file, ",\"index\":%" PRIu32 ",\"checksum\":%" PRIu32 ",\"staged\":%s,\"locked\":%s",
            index, row->checksum, row->staged ? "true" : "false", row->locked ? "true" : "false");
    fputs(",\"consumption\":{", file);

    for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
    {
      const float value =
          (older != NULL) ? exportConsumptionDelta(record, &older->record, channel) : 0.0f;
      fprintf(file, "%s\"%s\":%.3f", (channel > 0u) ? "," : "", consumptionNames[channel],
              (double)value);
    }

    fprintf(file,
            "},\"amounts\":{\"ti\":%.2f,\"te\":%.2f,\"tg\":%.2f},\"network\":%.2f,"
            "\"hasBaseline\":%s}",
            (double)record->tariffAmountImportEuro, (double)record->tariffAmountExportEuro,
            (double)record->tariffAmountGasEuro, (double)record->networkCostsEuro,
            (older != NULL) ? "true" : "false");
  }

  fprintf(file,
          "],\"available\":%s,\"count\":%" PRIu32 ",\"newestKey\":%" PRIu64 ",\"capacity\":%" PRIu32
          ",\"clockSynced\":%s,\"openPeriodKey\":%" PRIu64 ",\"anchorOk\":%s,\"anchorProblem\":",
          available ? "true" : "false", meta->count, (count > 0u) ? rows[0].key : 0u,
          meta->capacity, meta->clockSynced ? "true" : "false", meta->openPeriodKey,
          meta->anchorOk ? "true" : "false");
  writeJsonString(file, meta->anchorProblem);
  fputc('}', file);
}

//-- Snapshots one ring and writes its JSON document to a caller stream or a
//-- newly named volume file. The snapshot takes the store access lock itself;
//-- the export task must not hold that lock while calling this function.
static esp_err_t exportRingJsonFile(loggerMeterRing_t ring, FILE* file, const char* relativeName,
                                    uint32_t* outRecords)
{
  MeterRing* active = &rings[ring];

  if (active->handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  loggerStoreEditorRecord* rows = storeAllocateZeroed(LOGGER_STORE_EDITOR_MAX_EDITS, sizeof *rows);

  if (rows == NULL)
  {
    return ESP_ERR_NO_MEM;
  }

  loggerStoreEditorMeta meta;
  memset(&meta, 0, sizeof meta);
  uint32_t count = 0u;
  esp_err_t outcome =
      loggerStoreEditorSnapshot(ring, &meta, rows, LOGGER_STORE_EDITOR_MAX_EDITS, &count);

  if (outcome != ESP_OK)
  {
    free(rows);
    return outcome;
  }

  const bool ownFile = (file == NULL);
  char path[STORE_IMPORT_PATH_BYTES];
  path[0] = '\0';

  if (ownFile)
  {
    if (relativeName != NULL)
    {
      snprintf(path, sizeof path, STORE_MOUNT_POINT "/%s", relativeName);
    }
    else
    {
      char defaultName[64];
      exportDefaultName(ring, ".json", defaultName, sizeof defaultName);
      snprintf(path, sizeof path, STORE_MOUNT_POINT "/%s", defaultName);
    }

    file = fopen(path, "w");

    if (file == NULL)
    {
      LOGGER_LOGW(tag, "ring2json could not open %s: errno %d", path, errno);
      free(rows);
      return ESP_FAIL;
    }
  }

  writeRingFileJson(file, ring, &meta, rows, count, true);
  bool writeFailed = (ferror(file) != 0);

  if (ownFile && (fclose(file) != 0))
  {
    writeFailed = true;
  }

  if (!writeFailed)
  {
    if (outRecords != NULL)
    {
      *outRecords = count;
    }

    LOGGER_LOGI(tag, "ring2json wrote %" PRIu32 " record(s) of the %s ring to %s", count,
                active->name, ownFile ? path : "memory");
  }

  free(rows);
  return writeFailed ? ESP_FAIL : ESP_OK;
}

typedef struct
{
  loggerMeterRing_t ring;
  FILE* file;
  const char* relativeName;
  bool newestFirst;
  bool jsonFormat;
  uint32_t* outRecords;
  SemaphoreHandle_t done;
  esp_err_t outcome;
} ExportJob;

static void exportRingTask(void* argument)
{
  ExportJob* job = (ExportJob*)argument;

  if (job->jsonFormat)
  {
    //-- The JSON snapshot takes the access lock itself.
    job->outcome = exportRingJsonFile(job->ring, job->file, job->relativeName, job->outRecords);
  }
  else
  {
    //-- The CSV export walk rides the shared handle: keep it off a handle an
    //-- editor Save is closing for its rename swap.
    if (!storeTakeAccess(pdMS_TO_TICKS(60000)))
    {
      job->outcome = ESP_ERR_INVALID_STATE;
      xSemaphoreGive(job->done);
      vTaskDelete(NULL);
      return;
    }

    job->outcome =
        exportRingFile(job->ring, job->file, job->relativeName, job->newestFirst, job->outRecords);
    storeReleaseAccess();
  }

  LOGGER_LOGI(tag, "ring export stack high-water mark: %u",
              (unsigned)uxTaskGetStackHighWaterMark(NULL));
  xSemaphoreGive(job->done);
  vTaskDelete(NULL);
}

//-- Shared task dance of both exports: the walk runs on its own task (the
//-- component asks for a generous stack for any task driving the ring
//-- cursor) while the calling task waits on the semaphore.
static esp_err_t runExportJob(loggerMeterRing_t ring, FILE* file, const char* relativeName,
                              bool newestFirst, bool jsonFormat, uint32_t* outRecords)
{
  SemaphoreHandle_t done = xSemaphoreCreateBinary();

  if (done == NULL)
  {
    const int errorNumber = errno;

    if (!jsonFormat)
    {
      logCsvExportFailure("create export semaphore", ring, 0u, 0u, ESP_ERR_NO_MEM, errorNumber);
    }

    return ESP_ERR_NO_MEM;
  }

  ExportJob job;
  job.ring = ring;
  job.file = file;
  job.relativeName = relativeName;
  job.newestFirst = newestFirst;
  job.jsonFormat = jsonFormat;
  job.outRecords = outRecords;
  job.done = done;
  job.outcome = ESP_FAIL;

  if (xTaskCreate(exportRingTask, "ringExport", STORE_EXPORT_TASK_STACK_BYTES, &job,
                  STORE_EXPORT_TASK_PRIORITY, NULL) != pdPASS)
  {
    const int errorNumber = errno;
    vSemaphoreDelete(done);
    LOGGER_LOGE(tag, "could not create the ring export task");

    if (!jsonFormat)
    {
      logCsvExportFailure("create export task", ring, STORE_EXPORT_TASK_STACK_BYTES, 0u,
                          ESP_ERR_NO_MEM, errorNumber);
    }

    return ESP_ERR_NO_MEM;
  }

  xSemaphoreTake(done, portMAX_DELAY);
  vSemaphoreDelete(done);

  return job.outcome;
}

//-- Accepted volume name of an export: a plain file name at the volume root,
//-- never empty, never hidden, never climbing out of the volume. A missing
//-- requested suffix is appended so the populate command recognises the format.
//-- The final name lands in outName.
static bool exportNameUsable(const char* requested, const char* extension, char* outName,
                             size_t outSize)
{
  if ((requested == NULL) || (extension == NULL) || (outName == NULL) || (outSize == 0u) ||
      (requested[0] == '\0') || (requested[0] == '.') || (strchr(requested, '/') != NULL) ||
      (strchr(requested, '\\') != NULL) || (strstr(requested, "..") != NULL))
  {
    return false;
  }

  const size_t extensionLength = strlen(extension);
  const size_t length = strlen(requested);

  if ((length >= extensionLength) &&
      (strcasecmp(requested + length - extensionLength, extension) == 0))
  {
    if (length >= outSize)
    {
      return false;
    }

    snprintf(outName, outSize, "%s", requested);
  }
  else
  {
    if ((length + extensionLength) >= outSize)
    {
      return false;
    }

    snprintf(outName, outSize, "%s%s", requested, extension);
  }

  return true;
}

esp_err_t loggerStoreRingToCsv(loggerMeterRing_t ring, uint32_t* outRecords)
{
  return loggerStoreRingToCsvNamed(ring, NULL, outRecords, NULL, 0u);
}

esp_err_t loggerStoreRingToCsvNamed(loggerMeterRing_t ring, const char* relativePath,
                                    uint32_t* outRecords, char* outFileName, size_t outFileNameSize)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT))
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (outFileName != NULL)
  {
    outFileName[0] = '\0';
  }

  if (outRecords != NULL)
  {
    *outRecords = 0u;
  }

  if (rings[ring].handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  char name[STORE_IMPORT_PATH_BYTES];

  if ((relativePath != NULL) && (relativePath[0] != '\0'))
  {
    if (!exportNameUsable(relativePath, ".csv", name, sizeof name))
    {
      return ESP_ERR_INVALID_ARG;
    }
  }
  else
  {
    //-- Default export name: the wall-clock stamp plus the ring selector,
    //-- so exports land side by side instead of overwriting one file.
    exportDefaultName(ring, ".csv", name, sizeof name);
  }

  if ((outFileName != NULL) && (outFileNameSize > 0u))
  {
    snprintf(outFileName, outFileNameSize, "%s", name);
  }

  //-- The volume file is written newest period first (the console's ring2csv
  //-- spelling); the import accepts either order.
  return runExportJob(ring, NULL, name, true, false, outRecords);
}

esp_err_t loggerStoreRingToCsvText(loggerMeterRing_t ring, char** outText, uint32_t* outRecords)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (outText == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  *outText = NULL;

  if (outRecords != NULL)
  {
    *outRecords = 0u;
  }

  if (rings[ring].handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  //-- The memstream grows on demand; fclose finalises it and the buffer
  //-- stays allocated for the caller to free().
  char* text = NULL;
  size_t textLength = 0u;
  FILE* stream = open_memstream(&text, &textLength);

  if (stream == NULL)
  {
    const int errorNumber = errno;
    const esp_err_t openOutcome = (errorNumber == ENOMEM) ? ESP_ERR_NO_MEM : ESP_FAIL;
    logCsvExportFailure("create memory stream", ring, 0u, 0u, openOutcome, errorNumber);
    return openOutcome;
  }

  //-- The download keeps its historic oldest-first row order (the volume
  //-- export prints newest first).
  esp_err_t outcome = runExportJob(ring, stream, NULL, false, false, outRecords);
  bool writeFailed = (ferror(stream) != 0);
  int streamError = errno;

  if (fclose(stream) != 0)
  {
    writeFailed = true;
    streamError = errno;
  }

  if (outcome != ESP_OK)
  {
    free(text);
    return outcome;
  }

  if (writeFailed || (text == NULL))
  {
    const esp_err_t streamOutcome = (streamError == ENOMEM) ? ESP_ERR_NO_MEM : ESP_FAIL;
    logCsvExportFailure("write/finalise memory stream", ring, textLength, 0u, streamOutcome,
                        streamError);
    free(text);
    return streamOutcome;
  }

  *outText = text;
  return ESP_OK;
}

//-- --------------------------------------------------------------------------
//-- Json export (ring2json)
//-- --------------------------------------------------------------------------

esp_err_t loggerStoreRingToJson(loggerMeterRing_t ring, uint32_t* outRecords)
{
  return loggerStoreRingToJsonNamed(ring, NULL, outRecords, NULL, 0u);
}

esp_err_t loggerStoreRingToJsonNamed(loggerMeterRing_t ring, const char* relativePath,
                                     uint32_t* outRecords, char* outFileName,
                                     size_t outFileNameSize)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT))
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (outFileName != NULL)
  {
    outFileName[0] = '\0';
  }

  if (outRecords != NULL)
  {
    *outRecords = 0u;
  }

  if (rings[ring].handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  char name[STORE_IMPORT_PATH_BYTES];

  if ((relativePath != NULL) && (relativePath[0] != '\0'))
  {
    if (!exportNameUsable(relativePath, ".json", name, sizeof name))
    {
      return ESP_ERR_INVALID_ARG;
    }
  }
  else
  {
    exportDefaultName(ring, ".json", name, sizeof name);
  }

  if ((outFileName != NULL) && (outFileNameSize > 0u))
  {
    snprintf(outFileName, outFileNameSize, "%s", name);
  }

  return runExportJob(ring, NULL, name, true, true, outRecords);
}

esp_err_t loggerStoreRingToJsonText(loggerMeterRing_t ring, char** outText, uint32_t* outRecords)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (outText == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  *outText = NULL;

  if (outRecords != NULL)
  {
    *outRecords = 0u;
  }

  if (rings[ring].handle == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  char* text = NULL;
  size_t textLength = 0u;
  FILE* stream = open_memstream(&text, &textLength);

  if (stream == NULL)
  {
    return ESP_ERR_NO_MEM;
  }

  esp_err_t outcome = runExportJob(ring, stream, NULL, false, true, outRecords);
  bool writeFailed = (ferror(stream) != 0);

  if (fclose(stream) != 0)
  {
    writeFailed = true;
  }

  if ((outcome != ESP_OK) || writeFailed || (text == NULL))
  {
    free(text);
    return (outcome != ESP_OK) ? outcome : ESP_ERR_NO_MEM;
  }

  *outText = text;
  return ESP_OK;
}

//-- --------------------------------------------------------------------------
//-- Store task
//-- --------------------------------------------------------------------------

//-- Reads the latest counters once and upserts the same snapshot into the
//-- current record of all three rings. In buffered mode the records stay in
//-- the staging buffers until the ring synchronises (see ringSyncDue). Reports the wall-clock
// timestamp it used.
static bool storeSnapshot(uint64_t* outTimeStamp)
{
  uint64_t timeStamp = 0u;

  if (!currentTimeStamp(&timeStamp))
  {
    LOGGER_LOGI(tag, "wall clock not synchronised yet, ring snapshot postponed");
    return false;
  }

  loggerMeterRecord record;
  uint8_t tariffIndicator = 0u;
  bool refusedByNegative = false;
  bool telegramSeen = readLatestMeterCounters(&record, &tariffIndicator, &refusedByNegative);

  //-- No retained telegram means there is no sound counter record to store.
  //-- Postpone before settings, upserts and months backfill can write zeros.
  //-- A negative counter is refused by the reader for the same reason.
  if (!loggerStoreSnapshotAllowed(telegramSeen, refusedByNegative))
  {
    return false;
  }

  uint64_t hourKey = 0u;
  (void)meterRingKey(&rings[LOGGER_RING_HOURS], timeStamp, &hourKey);

  //-- The hours ring amounts name the tariffs in the one summary line.
  loggerMeterRecord logged = record;

  //-- Amendments and corrections write rows too: each row's read-add-write runs under
  //-- the access lock.
  if (!storeTakeAccess(pdMS_TO_TICKS(60000)))
  {
    LOGGER_LOGW(tag, "ring snapshot postponed: the store is busy");
    return false;
  }

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    //-- A ring with no open handle (its system file was removed and its
    //-- one-minute freeze runs, or a reopen keeps failing) is skipped
    //-- whole. The pricing bucket of an open period keeps accumulating and
    //-- reaches the ring at the first snapshot after it reopens; amounts for a
    //-- period that finishes while the ring is closed are lost (logged).
    if (rings[ring].handle == NULL)
    {
      continue;
    }

    //-- The tariff amounts belong to the ring's own period: every ring gets
    //-- its own copy of the snapshot, its amounts from the pricing engine's
    //-- open bucket for this ring's period.
    loggerMeterRecord ringRecord = record;
    uint64_t ringKey = 0u;
    (void)meterRingKey(&rings[ring], timeStamp, &ringKey);

    //-- The pricing layer owns the fixed costs; without an accrual the row
    //-- keeps what it holds.
    ringRecord.networkCostsEuro = 0.0f;

    ringFileGranularity_t granularity = RING_FILE_GRANULARITY_NONE;
    uint64_t usedKey = 0u;
    esp_err_t result = ringFileGranularityFromSchemaId(rings[ring].schemaId, &granularity);

    if (result == ESP_OK)
    {
      result = ringFileTimeStampToUsedKey(timeStamp, granularity, &usedKey);
    }

    if (result == ESP_OK)
    {
      result = loggerStoreUpsertOpenRow(rings[ring].handle, &pricingHooks, ring, ringKey, usedKey,
                                        timeStamp, &ringRecord);
    }

    if (result != ESP_OK)
    {
      LOGGER_LOGW(tag, "%s ring record for key %" PRIu64 " refused: %s", rings[ring].name, ringKey,
                  esp_err_to_name(result));
      loggerEventsLog("littlefs", "%s ring write failed", rings[ring].name);
    }
    else if (ring == LOGGER_RING_MONTHS)
    {
      //-- A newly created ring is empty at open time. Once its first real
      //-- reading exists, fill the older periods from that reading as the
      //-- baseline; later snapshots see a full ring and return immediately.
      esp_err_t backfillResult = supplementMonthsRing(&rings[ring], rings[ring].handle);

      if (backfillResult != ESP_OK)
      {
        LOGGER_LOGI(tag, "months ring backfill deferred: %s", esp_err_to_name(backfillResult));
      }
    }

    if (ring == LOGGER_RING_HOURS)
    {
      logged = ringRecord;
    }
  }

  storeReleaseAccess();

  //-- One summary line per snapshot: the hour key leads, the counters keep
  //-- the units of the telegram (kWh and m³), the tariff amounts are in EUR
  //-- (import, export and gas), nc is the hour ring's share of the network
  //-- and transport month amount and the tariff is the indicator the meter
  //-- published (0 when it named none).
  LOGGER_LOGI(tag,
              "stored h=%08" PRIu64 " edT1=%8.3f edT2=%8.3f erT1=%8.3f erT2=%8.3f "
              "gas=%8.3f ti=%5.2f te=%5.2f tg=%5.2f nc=%6.3f tariff=%u%s",
              hourKey, record.energyDeliveredTariff1Kwh, record.energyDeliveredTariff2Kwh,
              record.energyReturnedTariff1Kwh, record.energyReturnedTariff2Kwh,
              record.gasDeliveredM3, logged.tariffAmountImportEuro, logged.tariffAmountExportEuro,
              logged.tariffAmountGasEuro, logged.networkCostsEuro, (unsigned)tariffIndicator,
              telegramSeen ? "" : " (no telegram yet)");

  *outTimeStamp = timeStamp;
  return true;
}

//-- A ring is committed at its first snapshot, when a new period opens (the
//-- closed period must not wait) and once per configured interval.
static bool ringSyncDue(bool syncedOnce, uint64_t periodKey, uint64_t syncedKey, uint64_t elapsedMs,
                        uint64_t intervalMs)
{
  return !syncedOnce || (periodKey != syncedKey) || (elapsedMs >= intervalMs);
}

//-- Commits the staged records of one ring to storage. A clean handle
//-- performs no write and no sync. A ring with no open handle (its system
//-- file was removed and its one-minute freeze runs, or a reopen keeps
//-- failing) has nothing to commit.
static void syncRing(loggerMeterRing_t ring)
{
  if (rings[ring].handle == NULL)
  {
    return;
  }

  announceCommit(&rings[ring]);

  esp_err_t result = ringFileSync(rings[ring].handle);

  if (result != ESP_OK)
  {
    LOGGER_LOGW(tag, "could not synchronize the %s ring: %s", rings[ring].name,
                esp_err_to_name(result));
    loggerEventsLog("littlefs", "%s ring sync failed", rings[ring].name);
  }
}

//-- --------------------------------------------------------------------------
//-- System file removal (the console's confirmed delete of a live ring file)
//-- --------------------------------------------------------------------------

//-- Writes the failure detail of a system file removal into the fixed
//-- reason buffer the waiting console reads when the store task answers.
static void systemRemoveFail(const char* fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  vsnprintf(systemRemoveReason, sizeof systemRemoveReason, fmt, args);
  va_end(args);
}

//-- The confirmed removal of one live ring file, on the store task between
//-- two snapshots: flush and close the handle so littlefs lets the unlink
//-- through, remove the ring file and its lock file, then freeze the ring
//-- for one minute — no snapshot, commit or reopen touches it in that
//-- window, so the operator can upload a replacement over the SMB share.
//-- When the freeze expires the ring reopens with its retained records, or
//-- is created empty on the empty volume and reseeded from the next
//-- telegram. Runs under the editor locks so no walk or import meets the
//-- closing handle.
static esp_err_t runSystemRemove(loggerMeterRing_t ring)
{
  MeterRing* active = &rings[ring];

  if (active->handle == NULL)
  {
    systemRemoveFail("the ring file is not open (the store is not running)");
    return ESP_ERR_INVALID_STATE;
  }

  if (!storeTakeLocks(pdMS_TO_TICKS(60000)))
  {
    systemRemoveFail("another store writer (an editor Save or an import) is still running; "
                     "try again");
    return ESP_ERR_INVALID_STATE;
  }

  //-- Flush what the ring staged, then release the handle: from here on
  //-- littlefs lets both files go.
  announceCommit(active);

  esp_err_t syncResult = ringFileSync(active->handle);

  if (syncResult != ESP_OK)
  {
    loggerEventsLog("littlefs", "%s ring sync failed before delete", active->name);
  }

  ringFileClose(active->handle);
  active->handle = NULL;

  int removeErrno = 0;

  if (unlink(active->path) != 0)
  {
    removeErrno = errno;
  }

  //-- ringFileClose already unlinked the lock file; a leftover goes too.
  char lockPath[EDITOR_PATH_BYTES];
  snprintf(lockPath, sizeof lockPath, "%s.lck", active->path);
  (void)unlink(lockPath);

  if (removeErrno != 0)
  {
    loggerEventsLog("littlefs", "%s ring delete failed", active->name);

    //-- The file would not go: reopen at once so the ring keeps logging
    //-- and let the console report the failure (no freeze started).
    openMeterRing(active);
    storeReleaseLocks();
    systemRemoveFail("the ring file could not be removed (errno %d)", removeErrno);
    return ESP_FAIL;
  }

  ringFreezeUntilMs[ring] =
      ((uint64_t)xTaskGetTickCount() * portTICK_PERIOD_MS) + STORE_SYSTEM_FREEZE_MS;
  storeReleaseLocks();

  LOGGER_LOGW(tag,
              "system file %s removed on the operator's order: the %s ring stays write-free for "
              "one minute (a replacement may be uploaded now)",
              active->path, active->name);
  loggerControlConsoleEvent(LOGGER_VERBOSE_EVENTS, LOGGER_CONSOLE_EVENT,
                            "store: system file %s removed; the %s ring is write-free for one "
                            "minute",
                            active->path, active->name);
  return ESP_OK;
}

//-- --------------------------------------------------------------------------
//-- Ring file upload (the API's complete-file replacement, issue #93)
//-- --------------------------------------------------------------------------

//-- Writes the failure detail of a ring upload into the fixed reason buffer
//-- the waiting HTTP handler reads when the store task answers.
static void uploadFail(const char* fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  vsnprintf(ringUploadReason, sizeof ringUploadReason, fmt, args);
  va_end(args);
}

//-- Validates and publishes one uploaded complete ring file. The bytes go
//-- down beside the live file, the library opens them as a ring of this
//-- ring's schema, record size and capacity and walks every record (the
//-- component checks the per-record CRCs while reading), and only then the
//-- publication swaps the files through the same journal/backup rename
//-- dance an editor Save uses: close the live handle, move the live file
//-- aside, move the uploaded file in, reopen; every failure restores the
//-- old ring. Runs under the editor locks so no walk or import meets the
//-- closing handle.
static esp_err_t publishUploadedRing(MeterRing* active, const char* data, size_t length,
                                     uint32_t* outRecords)
{
  if (!storeTakeLocks(pdMS_TO_TICKS(60000)))
  {
    uploadFail("another store writer (an editor Save or an import) is still running; try again");
    return ESP_ERR_INVALID_STATE;
  }

  char uploadPath[EDITOR_PATH_BYTES];
  char backupPath[EDITOR_PATH_BYTES];
  snprintf(uploadPath, sizeof uploadPath, "%s.upload.tmp", active->path);
  snprintf(backupPath, sizeof backupPath, "%s%s", active->path, EDITOR_BACKUP_SUFFIX);

  (void)unlink(uploadPath);

  FILE* file = fopen(uploadPath, "wb");

  if (file == NULL)
  {
    uploadFail("the uploaded file could not be written to the volume (errno %d)", errno);
    storeReleaseLocks();
    return ESP_FAIL;
  }

  size_t written = fwrite(data, 1, length, file);
  bool flushed = (written == length) && (fflush(file) == 0) && (fclose(file) == 0);

  if (!flushed)
  {
    (void)unlink(uploadPath);
    uploadFail("the uploaded file could not be written to the volume");
    storeReleaseLocks();
    return ESP_FAIL;
  }

  //-- Open the uploaded bytes as a ring of this ring's schema and record
  //-- size: a foreign or damaged file fails here.
  ringFileOpenConfig_t openConfig;
  memset(&openConfig, 0, sizeof openConfig);
  openConfig.expectedSchemaId = active->schemaId;
  openConfig.expectedRecordSize = sizeof(loggerMeterRecord);
  openConfig.readOnly = true;

  ringFileHandle_t* uploaded = NULL;
  esp_err_t result = ringFileOpen(uploadPath, &openConfig, &uploaded);

  if (result != ESP_OK)
  {
    //-- The bytes do not open as a ring of this ring's schema and record
    //-- size: that is invalid input (a client error), not storage trouble.
    (void)unlink(uploadPath);
    uploadFail("the uploaded file is not a %s ring file (schema or record size)", active->name);
    storeReleaseLocks();
    return ESP_ERR_INVALID_ARG;
  }

  ringFileInfo_t info;
  memset(&info, 0, sizeof info);
  bool verifiedOk = (ringFileGetInfo(uploaded, &info) == ESP_OK) &&
                    (info.capacity == active->maxRecords) && (info.count <= info.capacity);

  if (verifiedOk)
  {
    //-- Walk every record so a corrupted payload is caught before the
    //-- publication (the component verifies the per-record CRCs while
    //-- reading).
    MeterRingEntry entry;
    ringFileIterator_t iterator;
    memset(&entry, 0, sizeof entry);
    memset(&iterator, 0, sizeof iterator);

    result = ringFileIteratorBegin(uploaded, &iterator, RING_FILE_ITER_NEWEST, NULL, &entry);
    uint32_t walked = 0u;

    while ((result == ESP_OK) && (walked < info.count))
    {
      result = ringFileIteratorPrevious(uploaded, &iterator, &entry);
      walked++;
    }

    verifiedOk =
        (walked == info.count) && ((result == RING_FILE_STORE_ERR_ITER_END) || (result == ESP_OK));
  }

  ringFileClose(uploaded);

  if (!verifiedOk)
  {
    (void)unlink(uploadPath);
    uploadFail("the uploaded file does not verify as a %s ring (schema, capacity or records)",
               active->name);
    storeReleaseLocks();
    return ESP_ERR_INVALID_ARG;
  }

  //-- The publication: close the live handle so littlefs lets both files
  //-- go, move the live file aside, move the uploaded file in, reopen.
  announceCommit(active);
  (void)ringFileSync(active->handle);
  ringFileClose(active->handle);
  active->handle = NULL;

  (void)unlink(backupPath);
  result = rename(active->path, backupPath);

  if (result != 0)
  {
    openMeterRing(active);
    storeReleaseLocks();
    uploadFail("the live ring could not be moved aside (errno %d): the old ring stays in place",
               errno);
    return ESP_FAIL;
  }

  result = rename(uploadPath, active->path);

  if (result != 0)
  {
    (void)rename(backupPath, active->path);
    openMeterRing(active);
    storeReleaseLocks();
    uploadFail("the uploaded ring could not be published (errno %d): the old ring was restored",
               errno);
    return ESP_FAIL;
  }

  if (!openMeterRing(active))
  {
    (void)unlink(active->path);
    (void)rename(backupPath, active->path);
    (void)openMeterRing(active);
    storeReleaseLocks();
    uploadFail("the uploaded ring could not be opened after the swap: the old ring was restored");
    return ESP_FAIL;
  }

  (void)unlink(backupPath);
  *outRecords = info.count;
  storeReleaseLocks();
  return ESP_OK;
}

//-- The ring upload on the store task between two snapshots: the checks the
//-- caller could not make (the ring open), the write and the publication,
//-- then the heap copy of the uploaded bytes is released either way.
static esp_err_t runRingUpload(void)
{
  loggerMeterRing_t ring = ringUploadRing;
  MeterRing* active = &rings[ring];
  const char* data = ringUploadData;
  size_t length = ringUploadLength;
  uint32_t records = 0u;
  esp_err_t outcome;

  if (active->handle == NULL)
  {
    uploadFail("the ring file is not open (the store is not running)");
    outcome = ESP_ERR_INVALID_STATE;
  }
  else if ((length == 0u) || (length > STORE_UPLOAD_MAX_BYTES))
  {
    uploadFail("the uploaded file is empty or exceeds the upload bound");
    outcome = ESP_ERR_INVALID_SIZE;
  }
  else
  {
    outcome = publishUploadedRing(active, data, length, &records);
  }

  if (outcome == ESP_OK)
  {
    ringUploadRecords = records;

    LOGGER_LOGI(tag, "ring file upload published the %s ring: %" PRIu32 " record(s)", active->name,
                records);
    loggerControlConsoleEvent(LOGGER_VERBOSE_EVENTS, LOGGER_CONSOLE_EVENT,
                              "store: ring file upload replaced the %s ring (%" PRIu32
                              " record(s))",
                              active->name, records);
  }

  free((void*)data);
  ringUploadData = NULL;
  return outcome;
}

static void drainPricing(void)
{
  if (pricingHooks.drain != NULL)
  {
    pricingHooks.drain();
  }
}

//-- A request that wants the store task's full round before the minute is up.
static bool storeRequestPending(void)
{
  return systemRemovePending || ringUploadPending || syncRequested || (syncForcedRing >= 0) ||
         ((editorQueue != NULL) && (uxQueueMessagesWaiting(editorQueue) > 0u)) ||
         ((importQueue != NULL) && (uxQueueMessagesWaiting(importQueue) > 0u));
}

//-- Sleeps until the minute tick or a console/web request, pricing the
//-- readings that arrive meanwhile.
static void storeWaitForRound(void)
{
  if (storeWakeSem == NULL)
  {
    vTaskDelay(pdMS_TO_TICKS(STORE_RECORD_INTERVAL_MS));
    drainPricing();
    return;
  }

  const TickType_t interval = pdMS_TO_TICKS(STORE_RECORD_INTERVAL_MS);
  const TickType_t start = xTaskGetTickCount();
  bool round = false;

  while (!round)
  {
    const TickType_t elapsed = xTaskGetTickCount() - start;
    const bool woken =
        (elapsed < interval) && (xSemaphoreTake(storeWakeSem, interval - elapsed) == pdTRUE);

    drainPricing();
    round = !woken || storeRequestPending();
  }
}

//-- Time of the last synchronisation of each ring and whether one has
//-- happened yet.
typedef struct
{
  uint64_t lastSyncMs[LOGGER_RING_COUNT];
  uint64_t syncedKey[LOGGER_RING_COUNT];
  bool syncedOnce[LOGGER_RING_COUNT];
} RingSyncState;

//-- Commits the rings that are due or requested and releases a waiting
//-- caller. timeStamp is the one of this round's snapshot, 0 when none could
//-- be taken: staged rows and amendments must reach storage all the same
//-- (issue #140).
static void runSyncPass(RingSyncState* state, uint64_t timeStamp)
{
  //-- The intervals are re-read with every round so a saved change takes
  //-- effect within one minute; an unusable stored value falls back to the
  //-- documented default. Each ring synchronises at its own interval.
  loggerSettingsConfig settings;

  if (loggerSettingsLoad(&settings) != ESP_OK)
  {
    memset(&settings, 0, sizeof settings);
  }

  const uint16_t storedIntervals[LOGGER_RING_COUNT] = {
      settings.rfsSyncHoursMinutes, settings.rfsSyncDaysMinutes, settings.rfsSyncMonthsMinutes};
  const uint16_t defaultIntervals[LOGGER_RING_COUNT] = {
      LOGGER_SETTINGS_RFS_SYNC_HOURS_DEFAULT_MINUTES, LOGGER_SETTINGS_RFS_SYNC_DAYS_DEFAULT_MINUTES,
      LOGGER_SETTINGS_RFS_SYNC_MONTHS_DEFAULT_MINUTES};

  uint64_t syncPeriodMs[LOGGER_RING_COUNT];

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    uint16_t minutes = storedIntervals[ring];

    if ((minutes < LOGGER_SETTINGS_RFS_SYNC_MIN_MINUTES) ||
        (minutes > LOGGER_SETTINGS_RFS_SYNC_MAX_MINUTES))
    {
      minutes = defaultIntervals[ring];
    }

    syncPeriodMs[ring] = (uint64_t)minutes * 60000u;
  }

  uint64_t nowMs = (uint64_t)xTaskGetTickCount() * portTICK_PERIOD_MS;

  //-- A console sync overrides the interval timers; the commits below then
  //-- restart every ring's interval from this moment (lastSyncMs is
  //-- re-stamped per ring). A ring-scoped request forces only its ring.
  bool forcedSync = syncRequested;
  syncRequested = false;
  int8_t forcedRing = syncForcedRing;
  syncForcedRing = -1;

  uint32_t syncedCount = 0u;

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    if (rings[ring].handle == NULL)
    {
      continue;
    }

    bool ringForced = (forcedRing == (int8_t)ring);

    //-- Without a snapshot no new period opened: only the interval and a
    //-- request make a ring due.
    uint64_t periodKey = state->syncedKey[ring];

    if (timeStamp != 0u)
    {
      (void)meterRingKey(&rings[ring], timeStamp, &periodKey);
    }

    if (!forcedSync && !ringForced &&
        !ringSyncDue(state->syncedOnce[ring], periodKey, state->syncedKey[ring],
                     nowMs - state->lastSyncMs[ring], syncPeriodMs[ring]))
    {
      continue;
    }

    syncRing(ring);
    state->syncedKey[ring] = periodKey;
    state->lastSyncMs[ring] = nowMs;
    state->syncedOnce[ring] = true;
    syncedCount++;
  }

  if (syncedCount > 0u)
  {
    uint64_t hourKey = 0u;

    if (timeStamp != 0u)
    {
      (void)meterRingKey(&rings[LOGGER_RING_HOURS], timeStamp, &hourKey);
    }

    LOGGER_LOGI(tag, "hour %08" PRIu64 ": %" PRIu32 " ring file(s) synchronized", hourKey,
                syncedCount);

    //-- The verbose console hears the same news the serial log gets.
    loggerControlConsoleEvent(LOGGER_VERBOSE_EVENTS, LOGGER_CONSOLE_EVENT,
                              "store: %" PRIu32 " ring file(s) synchronized (hour %08" PRIu64 ")",
                              syncedCount, hourKey);
  }

  //-- The staged records have reached storage: release a waiter of the
  //-- console's restart (loggerStoreRequestSyncAndWait) or of the
  //-- ring-scoped sync (loggerStoreSyncRingAndWait).
  if ((syncDoneSem != NULL) && ((syncedCount > 0u) || forcedSync || (forcedRing >= 0)))
  {
    xSemaphoreGive(syncDoneSem);
  }
}

static void storeTask(void* argument)
{
  (void)argument;

  bool locked = storeTakeAccess(portMAX_DELAY);
  bool opened = openMeterRings();

  if (locked)
  {
    storeReleaseAccess();
  }

  if (!opened)
  {
    LOGGER_LOGE(tag, "meter store stays disabled");

    //-- Contract reloads and scheduled tariff prices still need the drain.
    for (;;)
    {
      storeWaitForRound();
    }
  }

  //-- The very first snapshot is synchronised at once, later ones at most
  //-- once per that ring's configured rfs synchronisation interval.
  RingSyncState syncState = {0};

  for (;;)
  {
    storeWaitForRound();

    //-- Editor Save jobs first: the store task runs the whole transaction
    //-- here, between two snapshots, so a publish never interleaves with
    //-- the minute's upsert.
    EditorJob* editorJob = NULL;

    while ((editorQueue != NULL) && (xQueueReceive(editorQueue, &editorJob, 0) == pdTRUE))
    {
      runEditorJob(editorJob);
      xSemaphoreGive(editorJob->done);
    }

    ImportJob* importJob = NULL;

    while ((importQueue != NULL) && (xQueueReceive(importQueue, &importJob, 0) == pdTRUE))
    {
      runImportJob(importJob);
      xSemaphoreGive(importJob->done);
    }

    //-- The confirmed system file removal (the console's delete of a live
    //-- ring file): the store task releases the handle, removes the ring
    //-- file and its lock file and starts the one-minute freeze; the
    //-- waiting console is released with the outcome.
    if (systemRemovePending)
    {
      systemRemovePending = false;
      systemRemoveOutcome = runSystemRemove(systemRemoveRing);

      if (systemRemoveDoneSem != NULL)
      {
        xSemaphoreGive(systemRemoveDoneSem);
      }
    }

    //-- The ring file upload (the API's complete-file replacement): the
    //-- store task validates and publishes the uploaded bytes as one
    //-- transaction; the waiting HTTP handler is released with the outcome.
    if (ringUploadPending)
    {
      ringUploadPending = false;
      ringUploadOutcome = runRingUpload();

      if (ringUploadDoneSem != NULL)
      {
        xSemaphoreGive(ringUploadDoneSem);
      }
    }

    //-- A ring whose one-minute system file freeze has expired reopens:
    //-- the uploaded replacement comes back with its records, the empty
    //-- volume gets a freshly created ring file. While a freeze runs (or
    //-- a reopen keeps failing) the ring stays closed and the snapshot
    //-- and the commit skip it.
    uint64_t freezeNowMs = (uint64_t)xTaskGetTickCount() * portTICK_PERIOD_MS;

    for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
    {
      if ((rings[ring].handle != NULL) || (ringFreezeUntilMs[ring] == 0u) ||
          (freezeNowMs < ringFreezeUntilMs[ring]))
      {
        continue;
      }

      ringFreezeUntilMs[ring] = 0u;

      if (openMeterRing(&rings[ring]))
      {
        LOGGER_LOGI(tag,
                    "the %s ring's write freeze expired: the ring file reopened (or was created "
                    "empty)",
                    rings[ring].name);
        loggerControlConsoleEvent(LOGGER_VERBOSE_EVENTS, LOGGER_CONSOLE_EVENT,
                                  "store: the %s ring reopened after its write freeze",
                                  rings[ring].name);
      }
      else
      {
        ringFreezeUntilMs[ring] = freezeNowMs + STORE_SYSTEM_FREEZE_MS;
        LOGGER_LOGE(tag,
                    "the %s ring could not be reopened after its freeze: retrying in one minute",
                    rings[ring].name);
      }
    }

    //-- 0 when no snapshot could be taken (no telegram, no clock, busy).
    uint64_t timeStamp = 0u;

    if (!storeSnapshot(&timeStamp))
    {
      timeStamp = 0u;
    }

    runSyncPass(&syncState, timeStamp);
  }
}

//-- --------------------------------------------------------------------------
//-- Public operations
//-- --------------------------------------------------------------------------

const char* loggerStoreMountPoint(void)
{
  //-- The mount is published once the volume is up with all three rings
  //-- open (the store task's "volume available" flag for the SMB share and
  //-- every path builder); a ring under its system-file freeze does not
  //-- take the volume down with it.
  return volumeMounted ? STORE_MOUNT_POINT : NULL;
}

bool loggerStoreVolumeInfo(size_t* totalBytes, size_t* usedBytes)
{
  if (!volumeMounted)
  {
    return false;
  }

  size_t total = 0u;
  size_t used = 0u;

  if (esp_littlefs_info(STORE_PARTITION_LABEL, &total, &used) != ESP_OK)
  {
    return false;
  }

  *totalBytes = total;
  *usedBytes = used;
  return true;
}

bool loggerStoreRfsWearInfo(uint32_t* totalBlocks, uint32_t* blockWritesPerSync,
                            uint32_t* flashWriteCycles)
{
  if ((totalBlocks == NULL) || (blockWritesPerSync == NULL) || (flashWriteCycles == NULL))
  {
    return false;
  }

  size_t total = 0u;
  size_t used = 0u;

  if ((!volumeMounted) || (esp_littlefs_info(STORE_PARTITION_LABEL, &total, &used) != ESP_OK) ||
      (total < STORE_LITTLEFS_BLOCK_SIZE))
  {
    return false;
  }

  *totalBlocks = (uint32_t)(total / STORE_LITTLEFS_BLOCK_SIZE);
  //-- One synchronisation of one ring: every ring's wear estimate is computed
  //-- from its own interval against this per-ring figure.
  *blockWritesPerSync =
      (uint32_t)(STORE_SYNC_DATA_BLOCKS_PER_RING + STORE_SYNC_METADATA_BLOCKS_PER_RING);
  *flashWriteCycles = STORE_FLASH_WRITE_CYCLES;
  return true;
}

esp_err_t loggerStoreListFiles(loggerStoreFileVisitor visitor, void* userData)
{
  if (visitor == NULL)
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (loggerStoreMountPoint() == NULL)
  {
    return ESP_ERR_INVALID_STATE;
  }

  DIR* directory = opendir(STORE_MOUNT_POINT);

  if (directory == NULL)
  {
    LOGGER_LOGW(tag, "could not open the volume directory: errno %d", errno);
    return ESP_FAIL;
  }

  struct dirent* entry = NULL;

  while ((entry = readdir(directory)) != NULL)
  {
    if ((strcmp(entry->d_name, ".") == 0) || (strcmp(entry->d_name, "..") == 0))
    {
      continue;
    }

    char path[STORE_IMPORT_PATH_BYTES];
    snprintf(path, sizeof path, "%s/%s", STORE_MOUNT_POINT, entry->d_name);

    struct stat details;
    memset(&details, 0, sizeof details);

    if (stat(path, &details) != 0)
    {
      //-- Unreadable entry: still reported by name, size unknown.
      if (!visitor(entry->d_name, false, false, 0u, userData))
      {
        break;
      }

      continue;
    }

    if (!visitor(entry->d_name, S_ISDIR(details.st_mode), true, (uint32_t)details.st_size,
                 userData))
    {
      break;
    }
  }

  closedir(directory);
  return ESP_OK;
}

esp_err_t loggerStoreInit(void)
{
  //-- The wake source of the manual sync (created once, kept for life): a
  //-- give pulls the store task out of its minute sleep right away.
  if (storeWakeSem == NULL)
  {
    storeWakeSem = xSemaphoreCreateBinary();

    if (storeWakeSem == NULL)
    {
      LOGGER_LOGE(tag, "could not create the store wake semaphore");
      return ESP_ERR_NO_MEM;
    }
  }

  if (syncDoneSem == NULL)
  {
    syncDoneSem = xSemaphoreCreateBinary();

    if (syncDoneSem == NULL)
    {
      LOGGER_LOGE(tag, "could not create the store sync-done semaphore");
      return ESP_ERR_NO_MEM;
    }
  }

  //-- The completion token of a system file removal (created once, kept
  //-- for life): the store task gives it once the waiting console's
  //-- removal has run, whatever its outcome.
  if (systemRemoveDoneSem == NULL)
  {
    systemRemoveDoneSem = xSemaphoreCreateBinary();

    if (systemRemoveDoneSem == NULL)
    {
      LOGGER_LOGE(tag, "could not create the store system-remove semaphore");
      return ESP_ERR_NO_MEM;
    }
  }

  //-- The completion token of a ring file upload (created once, kept for
  //-- life): the store task gives it once the waiting HTTP handler's upload
  //-- has run, whatever its outcome.
  if (ringUploadDoneSem == NULL)
  {
    ringUploadDoneSem = xSemaphoreCreateBinary();

    if (ringUploadDoneSem == NULL)
    {
      LOGGER_LOGE(tag, "could not create the store ring-upload semaphore");
      return ESP_ERR_NO_MEM;
    }
  }

  //-- The editor transaction guards and the Save job queue (created once,
  //-- kept for life; see the RFS history editor section).
  if (storeAccessMutex == NULL)
  {
    storeAccessMutex = xSemaphoreCreateMutex();

    if (storeAccessMutex == NULL)
    {
      LOGGER_LOGE(tag, "could not create the store access mutex");
      return ESP_ERR_NO_MEM;
    }
  }

  if (storeWriterMutex == NULL)
  {
    storeWriterMutex = xSemaphoreCreateMutex();

    if (storeWriterMutex == NULL)
    {
      LOGGER_LOGE(tag, "could not create the store writer mutex");
      return ESP_ERR_NO_MEM;
    }
  }

  if (importQueue == NULL)
  {
    importQueue = xQueueCreate(2, sizeof(ImportJob*));

    if (importQueue == NULL)
    {
      return ESP_ERR_NO_MEM;
    }
  }

  if (editorQueue == NULL)
  {
    editorQueue = xQueueCreate(4, sizeof(EditorJob*));

    if (editorQueue == NULL)
    {
      LOGGER_LOGE(tag, "could not create the editor save queue");
      return ESP_ERR_NO_MEM;
    }
  }

  BaseType_t created =
      xTaskCreate(storeTask, "meterStore", STORE_TASK_STACK_BYTES, NULL, STORE_TASK_PRIORITY, NULL);

  if (created != pdPASS)
  {
    LOGGER_LOGE(tag, "could not create the meter store task");
    return ESP_ERR_NO_MEM;
  }

  return ESP_OK;
}

bool loggerStoreRequestSync(void)
{
  //-- The store task must be up with its volume mounted for a commit to
  //-- happen; a ring under its system-file freeze simply skips that commit.
  if ((storeWakeSem == NULL) || (!volumeMounted))
  {
    return false;
  }

  syncRequested = true;
  xSemaphoreGive(storeWakeSem);
  return true;
}

bool loggerStoreRequestSyncAndWait(uint32_t timeoutMs)
{
  //-- Same entry conditions as the plain request; the completion token must
  //-- exist too (the store task gives it after every commit).
  if ((storeWakeSem == NULL) || (syncDoneSem == NULL) || (!volumeMounted))
  {
    return false;
  }

  //-- Drop a token an earlier commit may have left behind: only a commit
  //-- completing from this moment on may release the wait below.
  xSemaphoreTake(syncDoneSem, 0);

  if (!loggerStoreRequestSync())
  {
    return false;
  }

  //-- The store task wakes, takes one more snapshot and commits all three
  //-- rings; the token arrives when that commit has completed. A store task
  //-- that cannot deliver (wall clock not synchronised yet) only costs the
  //-- caller the timeout.
  return (xSemaphoreTake(syncDoneSem, pdMS_TO_TICKS(timeoutMs)) == pdTRUE);
}

bool loggerStoreSyncRingAndWait(loggerMeterRing_t ring, uint32_t timeoutMs)
{
  if ((ring >= LOGGER_RING_COUNT) || (storeWakeSem == NULL) || (syncDoneSem == NULL) ||
      (!volumeMounted))
  {
    return false;
  }

  //-- Drop a token an earlier commit may have left behind: only a commit
  //-- completing from this moment on may release the wait below.
  xSemaphoreTake(syncDoneSem, 0);

  //-- The ring-scoped force wakes the store task; the pass commits this one
  //-- ring (the other rings keep their own intervals) and gives the token.
  syncForcedRing = (int8_t)ring;
  xSemaphoreGive(storeWakeSem);

  return (xSemaphoreTake(syncDoneSem, pdMS_TO_TICKS(timeoutMs)) == pdTRUE);
}

//-- The bound the system file removal waits for the store task's answer:
//-- the removal itself waits up to 60 s for the store writer locks (an
//-- editor Save or an import in flight), plus the removal work itself.
#define SYSTEM_REMOVE_TIMEOUT_MS 75000u

esp_err_t loggerStoreRemoveSystemFile(const char* fileName, char* outReason, size_t reasonSize)
{
  if (outReason != NULL && (reasonSize > 0u))
  {
    outReason[0] = '\0';
  }

  loggerMeterRing_t ring;

  if (!systemFileRingFromName(fileName, &ring))
  {
    return ESP_ERR_NOT_FOUND;
  }

  //-- The store task must be up with the ring open: with no handle there
  //-- is nothing to release, and a plain delete would have succeeded on
  //-- the file anyway.
  if ((storeWakeSem == NULL) || (systemRemoveDoneSem == NULL) || (rings[ring].handle == NULL))
  {
    systemRemoveFail("the ring file is not open (the store is not running)");
    return ESP_ERR_INVALID_STATE;
  }

  //-- Drop a token an earlier removal may have left behind: only a removal
  //-- completing from this moment on may release the wait below.
  xSemaphoreTake(systemRemoveDoneSem, 0);

  systemRemoveReason[0] = '\0';
  systemRemoveRing = ring;
  systemRemovePending = true;
  xSemaphoreGive(storeWakeSem);

  if (xSemaphoreTake(systemRemoveDoneSem, pdMS_TO_TICKS(SYSTEM_REMOVE_TIMEOUT_MS)) != pdTRUE)
  {
    return ESP_ERR_TIMEOUT;
  }

  if ((outReason != NULL) && (reasonSize > 0u))
  {
    snprintf(outReason, reasonSize, "%s", systemRemoveReason);
  }

  return systemRemoveOutcome;
}

esp_err_t loggerStoreUploadRingFile(loggerMeterRing_t ring, const char* data, size_t length,
                                    uint32_t* outRecords, char* outReason, size_t reasonSize)
{
  if ((data == NULL) || (length == 0u) || ((outReason != NULL) && (reasonSize == 0u)))
  {
    return ESP_ERR_INVALID_ARG;
  }

  if ((ring >= LOGGER_RING_COUNT) || (storeWakeSem == NULL) || (ringUploadDoneSem == NULL) ||
      (rings[ring].handle == NULL) || (!volumeMounted))
  {
    if (outReason != NULL)
    {
      snprintf(outReason, reasonSize, "the meter store is not running with the ring file open");
    }

    return ESP_ERR_INVALID_STATE;
  }

  if (length > STORE_UPLOAD_MAX_BYTES)
  {
    if (outReason != NULL)
    {
      snprintf(outReason, reasonSize, "the uploaded file exceeds the upload bound");
    }

    return ESP_ERR_INVALID_SIZE;
  }

  //-- The heap copy of the uploaded bytes: the store task frees it when it
  //-- has run the upload, whatever its outcome. A wait that gave up must
  //-- not free it (the task would free it twice later).
  char* copy = (char*)malloc(length);

  if (copy == NULL)
  {
    if (outReason != NULL)
    {
      snprintf(outReason, reasonSize, "out of memory");
    }

    return ESP_ERR_NO_MEM;
  }

  memcpy(copy, data, length);

  //-- Drop a token an earlier upload may have left behind: only an upload
  //-- completing from this moment on may release the wait below.
  xSemaphoreTake(ringUploadDoneSem, 0);

  ringUploadReason[0] = '\0';
  ringUploadRing = ring;
  ringUploadData = copy;
  ringUploadLength = length;
  ringUploadPending = true;
  xSemaphoreGive(storeWakeSem);

  if (xSemaphoreTake(ringUploadDoneSem, pdMS_TO_TICKS(RING_UPLOAD_TIMEOUT_MS)) != pdTRUE)
  {
    if (outReason != NULL)
    {
      snprintf(outReason, reasonSize, "the store task did not answer the upload in time");
    }

    return ESP_ERR_TIMEOUT;
  }

  if (outReason != NULL)
  {
    snprintf(outReason, reasonSize, "%s", ringUploadReason);
  }

  if (outRecords != NULL)
  {
    *outRecords = ringUploadRecords;
  }

  return ringUploadOutcome;
}

//-- The bound the open-period correction waits for a commit, the same bound
//-- the console's restart waits for before it reboots.
#define SET_OPEN_PERIOD_SYNC_TIMEOUT_MS 10000u

void loggerStoreWake(void)
{
  if (storeWakeSem != NULL)
  {
    xSemaphoreGive(storeWakeSem);
  }
}

bool loggerStoreAmendLock(void)
{
  return storeTakeAccess(portMAX_DELAY);
}

void loggerStoreAmendUnlock(void)
{
  storeReleaseAccess();
}

esp_err_t loggerStoreAmendPeriod(loggerMeterRing_t ring, uint64_t ringKey,
                                 const loggerStorePeriodAmounts* delta)
{
  if ((ring >= LOGGER_RING_COUNT) || (delta == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  uint64_t timeStamp = 0u;

  if ((rings[ring].handle == NULL) || !editorKeyToTimeStamp(ring, ringKey, &timeStamp))
  {
    return ESP_ERR_INVALID_STATE;
  }

  const uint64_t usedKey = (20ULL * rings[ring].centuryModulus) + ringKey;
  esp_err_t result = loggerStoreAmendRow(rings[ring].handle, usedKey, timeStamp, delta, NULL);

  if (result != ESP_ERR_NOT_FOUND)
  {
    return result;
  }

  //-- No row to copy the counters from: the latest telegram's serve.
  loggerMeterRecord latest;
  uint8_t tariffIndicator = 0u;
  bool refusedByNegative = false;

  if (!readLatestMeterCounters(&latest, &tariffIndicator, &refusedByNegative) || refusedByNegative)
  {
    return ESP_ERR_NOT_FOUND;
  }

  latest.tariffAmountImportEuro = 0.0f;
  latest.tariffAmountExportEuro = 0.0f;
  latest.tariffAmountGasEuro = 0.0f;
  latest.networkCostsEuro = 0.0f;

  return loggerStoreAmendRow(rings[ring].handle, usedKey, timeStamp, delta, &latest);
}

esp_err_t loggerStoreReadPeriodFixedCosts(loggerMeterRing_t ring, uint64_t ringKey, double* outEuro)
{
  if ((ring >= LOGGER_RING_COUNT) || (outEuro == NULL) || (rings[ring].handle == NULL))
  {
    return ESP_ERR_INVALID_STATE;
  }

  MeterRingEntry entry;
  esp_err_t result =
      ringFileReadByKey(rings[ring].handle, (20ULL * rings[ring].centuryModulus) + ringKey, &entry);

  if ((result == RING_FILE_STORE_ERR_KEY_NOT_FOUND) || (result == RING_FILE_STORE_ERR_RING_EMPTY))
  {
    return ESP_ERR_NOT_FOUND;
  }

  if (result == ESP_OK)
  {
    *outEuro = (double)entry.meter.networkCostsEuro;
  }

  return result;
}

//-- Replaces one amount of the current row under the access lock and drops the
//-- engine's pending share of it. ESP_ERR_NOT_FOUND: no row for the period yet.
static esp_err_t replaceOpenPeriodAmount(loggerMeterRing_t ring, loggerStorePeriodAmountKind_t kind,
                                         double euro)
{
  uint64_t timeStamp = 0u;
  uint64_t ringKey = 0u;

  if (!currentTimeStamp(&timeStamp) || !meterRingKey(&rings[ring], timeStamp, &ringKey) ||
      !storeTakeAccess(pdMS_TO_TICKS(60000)))
  {
    return ESP_ERR_INVALID_STATE;
  }

  const uint64_t usedKey = (20ULL * rings[ring].centuryModulus) + ringKey;
  MeterRingEntry entry;
  esp_err_t result = ESP_ERR_INVALID_STATE;

  if (rings[ring].handle != NULL)
  {
    result = ringFileReadByKey(rings[ring].handle, usedKey, &entry);

    if ((result == RING_FILE_STORE_ERR_KEY_NOT_FOUND) || (result == RING_FILE_STORE_ERR_RING_EMPTY))
    {
      result = ESP_ERR_NOT_FOUND;
    }
  }

  if (result == ESP_OK)
  {
    float* amounts[LOGGER_STORE_AMOUNT_COUNT] = {&entry.meter.tariffAmountImportEuro,
                                                 &entry.meter.tariffAmountExportEuro,
                                                 &entry.meter.tariffAmountGasEuro};
    *amounts[kind] = (float)euro;
    result = ringFileUpdateByKey(rings[ring].handle, usedKey, entry.keys.timeStamp, &entry.meter);

    if (result == ESP_OK)
    {
      pricingHooks.discardOpenAmount(ring, ringKey, kind);
    }
  }

  storeReleaseAccess();
  return result;
}

esp_err_t loggerStoreSetOpenPeriodAmount(loggerMeterRing_t ring, loggerStorePeriodAmountKind_t kind,
                                         double euro)
{
  if ((ring >= LOGGER_RING_COUNT) || (kind >= LOGGER_STORE_AMOUNT_COUNT) || !isfinite(euro))
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (pricingHooks.discardOpenAmount == NULL)
  {
    return ESP_ERR_NOT_SUPPORTED;
  }

  if ((storeWakeSem == NULL) || (!volumeMounted))
  {
    return ESP_ERR_INVALID_STATE;
  }

  esp_err_t result = replaceOpenPeriodAmount(ring, kind, euro);

  //-- A period that has no row yet gets one from an early snapshot.
  if ((result == ESP_ERR_NOT_FOUND) &&
      loggerStoreRequestSyncAndWait(SET_OPEN_PERIOD_SYNC_TIMEOUT_MS))
  {
    result = replaceOpenPeriodAmount(ring, kind, euro);
  }

  if (result != ESP_OK)
  {
    return result;
  }

  return loggerStoreRequestSyncAndWait(SET_OPEN_PERIOD_SYNC_TIMEOUT_MS) ? ESP_OK : ESP_FAIL;
}
