//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_pricing.c - single energy pricing path for the meter rings
//-- Date: 2026-12-12 · Build: 3
//-- One collector and pricing path for the meter rings (see logger_pricing.h
//-- for the design): every accepted telegram feeds the baselines through
//-- the receiver reading hook, each validated channel delta is calculated
//-- once and priced in slices that split at the local hour boundaries (the
//-- day and month boundaries travel with them), at contract price
//-- boundaries and at dynamic interval edges. Every slice prices with
//-- loggerContractResolvePrices and fans out to the hour, day and month
//-- bucket at once, before retention can discard anything. A quantity
//-- without a price adds no money and marks the period unpriced. The fixed
//-- costs of the contract accrue into the rows' nc from a persisted
//-- watermark, independent of telegrams.
//--
//-- The engine has no task of its own: the store task prices the queued
//-- readings (loggerTariffsPricingDrain) on its stack, which is sized for the
//-- ring file writes. The engine's mutex guards the state against the other
//-- store-facing callers. The feed hook only enqueues, so the parserDSMR UART task
//-- stays as light as reception needs it. Besides the pricing itself the
//-- engine keeps the auxiliary billing layer (pricing.aux on the meter
//-- store volume: the coverage, watermarks, recurring charge accruals and
//-- currency of every closed period, written at each period close) and it
//-- swaps in a contract saved through the web at its next reading-queue
//-- drain. The tariff schedule lookups take the tariffs component mutex
//-- for the length of a memory walk only.
//-- ==========================================================================

#include "logger_pricing.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "logger_control.h"
#include "logger_contract.h"
#include "logger_events.h"
#include "logger_settings.h"
#include "logger_tariffs.h"

static const char* tag = "pricing";

//-- System-time floor for a usable clock; before the first SNTP sync the
//-- epoch cannot name a period or a price instant (the same floor the meter
//-- store and the tariffs component use).
#define PRICING_CLOCK_FLOOR 1700000000ULL

//-- A validated delta allocated proportionally over a gap longer than this
//-- many seconds flags the bucket estimated: the energy is real, its exact
//-- spread inside the gap is not.
#define PRICING_ESTIMATED_GAP_SEC 120u

//-- Plausible maximum counter move per minute of gap: one minute can never
//-- plausibly carry more than these amounts, so a jump past the cap scaled
//-- to the gap's length refuses the delta and only moves the baseline (a
//-- meter that never published a telegram reports 0.0 until its first real
//-- telegram arrives, and a meter replacement falls).
#define PRICING_MAX_KWH_PER_MINUTE 50000 //-- whole watt hours
#define PRICING_MAX_M3_PER_MINUTE 20000  //-- whole millim³ (millim³ = litre)

//-- Upper bound on the slices one feed prices: hour boundaries, contract
//-- revision boundaries plus tariff interval boundaries. A gap wider than
//-- the bound prices its remainder as one estimated slice instead of
//-- walking further.
#define PRICING_MAX_SLICES_PER_FEED 512u
//-- Hour crossings are bounded apart: each one closes a period (file writes).
#define PRICING_MAX_HOURS_PER_FEED 64u

//-- The persisted fixed-cost accrual of the open periods.
#define PRICING_FIXED_FILE_NAME "fixed.state"
#define PRICING_FIXED_FILE_TMP_NAME "fixed.state.tmp"
#define PRICING_FIXED_MAGIC "FXC1"

#define PRICING_MARK_FILE_NAME "baseline.state"
#define PRICING_MARK_FILE_TMP_NAME "baseline.state.tmp"
#define PRICING_MARK_MAGIC "BSL1"

//-- Slice bound of a restart gap, per ring: 47 days of quarter-hour prices.
#define PRICING_MAX_SLICES_PER_RESUME 6000u

//-- The bucket flags the auxiliary record keeps.
#define PRICING_PRICE_FLAGS (LOGGER_PRICING_AUX_UNPRICED | LOGGER_PRICING_AUX_DYNAMIC)

//-- --------------------------------------------------------------------------
//-- State
//-- --------------------------------------------------------------------------

//-- One cumulative channel's baseline: the counter value of the previous
//-- accepted reading, the measurement time it was taken at and the meter (or
//-- data source) it came from.
typedef struct
{
  bool haveBaseline;
  int64_t baseline;
  uint64_t baselineTimeUnix;
  uint32_t identity;
} PricingChannel;

static PricingChannel channelEdT1;
static PricingChannel channelEdT2;
static PricingChannel channelErT1;
static PricingChannel channelErT2;
static PricingChannel channelGas;

//-- The channels by number: import T1 and T2, export T1 and T2, gas.
#define PRICING_CHANNEL_COUNT 5
#define PRICING_GAS_CHANNEL 4
#define PRICING_ELECTRIC_BITS 0x0Fu

static PricingChannel* const pricingChannels[PRICING_CHANNEL_COUNT] = {
    &channelEdT1, &channelEdT2, &channelErT1, &channelErT2, &channelGas};

//-- The persisted baselines (baseline.state): per ring, how far each channel
//-- has been priced into the rows that ring has committed to storage. It is
//-- written just before the ring synchronises, so after a restart or power
//-- loss the consumption since then is priced and nothing is priced twice.
typedef struct
{
  int64_t value;
  uint64_t timeUnix;
  uint32_t identity;
  uint32_t valid;
} BaselineMark;

typedef struct
{
  char magic[4];
  uint32_t checksum;
  BaselineMark mark[LOGGER_RING_COUNT][PRICING_CHANNEL_COUNT];
} MarkFile;

static MarkFile marks;                           //-- what the file holds
static MarkFile resume;                          //-- as loaded at boot, still to be priced from
static uint8_t resumePending[LOGGER_RING_COUNT]; //-- channel bits
static bool marksLoaded;

//-- A restart gap closes many periods: the auxiliary file is written once.
static bool deferAuxSave;

//-- Per ring: the newest period the engine has priced into. Its bucket
//-- amounts are only what the ring row does not hold yet; the store adds them
//-- at its snapshot and consumes them. Older periods have no bucket: their
//-- slices amend the stored row directly.
typedef struct
{
  bool openValid;
  bool auxRestored; //-- the auxiliary record was merged into the open bucket
  bool amended;     //-- amounts went into a row since the last synchronisation
  loggerStorePeriodBucket open;
} PricingRing;

static PricingRing pricingRings[LOGGER_RING_COUNT];

static SemaphoreHandle_t pricingMutex;

//-- The auxiliary billing layer (pricing.aux): a bounded linear array of
//-- period records, oldest first, mirrored to the meter store volume so
//-- the coverage, watermarks, accruals and currency survive a reboot. The
//-- horizon covers every row of the three rings (73 hours + 47 days + 25
//-- months = 145) with headroom, so an aux record outlives its ring row.
//-- The array lives in PSRAM-preferred memory (7.5 KiB of internal RAM is
//-- too scarce for it next to the radio stacks); every access runs under
//-- the pricing mutex (the store task writes, the store and web tasks read).
//-- Records kept per ring: its row capacity plus one for the period that is
//-- just opening. A shared first-in-first-out array would let the hour records
//-- push out month records within days.
#define PRICING_AUX_HOUR_RECORDS 74u
#define PRICING_AUX_DAY_RECORDS 48u
#define PRICING_AUX_MONTH_RECORDS 38u
#define PRICING_AUX_MAX_RECORDS                                                                    \
  (PRICING_AUX_HOUR_RECORDS + PRICING_AUX_DAY_RECORDS + PRICING_AUX_MONTH_RECORDS)
#define PRICING_AUX_FILE_NAME "pricing.aux"
#define PRICING_AUX_FILE_TMP_NAME "pricing.aux.tmp"
#define PRICING_AUX_MAGIC "PAUX"
#define PRICING_AUX_VERSION 1u

static loggerPricingAuxRecord* auxRecords;
static uint32_t auxCount;
static bool auxLoadAttempted;

//-- A late slice changed an auxiliary record; written once per reading.
static bool auxDirty;

//-- The store's amendment lock is held for the reading being priced.
static bool storeLocked;

//-- The contract reload request (the web save/seed path raises it, the
//-- store task answers it at the next reading-queue drain).
static volatile bool contractReloadRequested;

//-- The open period of one ring in the fixed-cost accrual: what has accrued
//-- over [startUnix, watermarkUnix). The row's nc is written from it, so a
//-- repeated write never counts twice.
typedef struct
{
  uint32_t key;
  uint32_t reserved;
  int64_t startUnix;
  int64_t watermarkUnix;
  double accrued;
} FixedPeriod;

typedef struct
{
  char magic[4];
  uint32_t checksum;
  FixedPeriod period[LOGGER_RING_COUNT];
} FixedFile;

static FixedFile fixedState;
static bool fixedActive; //-- the contract owns nc from here on
static bool fixedDamaged;
static bool fixedLoadAttempted;

//-- --------------------------------------------------------------------------
//-- Period keys and local boundaries
//-- --------------------------------------------------------------------------

//-- The century-stripped wall-clock key of one ring for a UTC instant:
//-- "YYMMDDhh", "YYMMDD" or "YYMM" — the same digits the store derives from
//-- its 14-digit timestamp through meterRingKey(), so the buckets and the
//-- ring rows name the same periods. 0 when the local time cannot be
//-- resolved (the clock is unusable).
static uint64_t periodKeyFor(loggerMeterRing_t ring, uint64_t timeUnix)
{
  time_t raw = (time_t)timeUnix;
  struct tm localTime;

  if (localtime_r(&raw, &localTime) == NULL)
  {
    return 0u;
  }

  uint64_t year2 = (uint64_t)((localTime.tm_year + 1900) % 100);
  uint64_t key = (year2 * 100ULL) + (uint64_t)(localTime.tm_mon + 1);

  if (ring != LOGGER_RING_MONTHS)
  {
    key = (key * 100ULL) + (uint64_t)localTime.tm_mday;

    if (ring != LOGGER_RING_DAYS)
    {
      key = (key * 100ULL) + (uint64_t)localTime.tm_hour;
    }
  }

  return key;
}

//-- The first local hour boundary strictly after an instant. mktime
//-- normalises the struct, so the 23-hour and 25-hour daylight-saving days
//-- land on their real boundaries; on the autumn repeated hour the first
//-- occurrence stands (the engine prices the repeated hour as one slice).
static uint64_t nextLocalHourBoundary(uint64_t timeUnix)
{
  time_t raw = (time_t)timeUnix;
  struct tm localTime;

  if (localtime_r(&raw, &localTime) == NULL)
  {
    return timeUnix + 3600u;
  }

  localTime.tm_sec = 0;
  localTime.tm_min = 0;
  localTime.tm_isdst = -1;

  time_t hourStart = mktime(&localTime);

  if (hourStart == (time_t)-1)
  {
    return timeUnix + 3600u;
  }

  if ((uint64_t)hourStart > timeUnix)
  {
    return (uint64_t)hourStart;
  }

  localTime.tm_hour += 1;
  time_t nextStart = mktime(&localTime);

  if ((nextStart == (time_t)-1) || ((uint64_t)nextStart <= timeUnix))
  {
    return timeUnix + 3600u;
  }

  return (uint64_t)nextStart;
}

//-- The local period start a stripped key names: "YYMMDDhh" -> that local
//-- hour, "YYMMDD" -> that local midnight, "YYMM" -> the first of that
//-- local month. The inverse of periodKeyFor. False when the digits do
//-- not name a real period (an unusable clock or a malformed key).
static bool periodStartFor(loggerMeterRing_t ring, uint64_t key, uint64_t* outStart)
{
  //-- Widen a day or month key to the hour form (first day, hour 0), so the
  //-- digits sit at the same places for every ring.
  if (ring == LOGGER_RING_DAYS)
  {
    key *= 100ULL;
  }
  else if (ring == LOGGER_RING_MONTHS)
  {
    key = (key * 10000ULL) + 100ULL;
  }

  unsigned year2 = (unsigned)(key / 1000000ULL);
  unsigned month = (unsigned)((key / 10000ULL) % 100ULL);
  unsigned day = (unsigned)((key / 100ULL) % 100ULL);
  unsigned hour = (unsigned)(key % 100ULL);

  if ((month < 1u) || (month > 12u) || (day < 1u) || (day > 31u) || (hour > 23u))
  {
    return false;
  }

  struct tm parts;
  memset(&parts, 0, sizeof parts);
  //-- tm_year counts from 1900: the century-stripped key year lands on
  //-- 100 + yy (2026 -> 126), not on the calendar year itself.
  parts.tm_year = 100u + year2;
  parts.tm_mon = (int)month - 1;
  parts.tm_mday = (int)day;
  parts.tm_hour = (int)hour;
  parts.tm_isdst = -1;

  time_t start = mktime(&parts);

  if (start == (time_t)-1)
  {
    return false;
  }

  *outStart = (uint64_t)start;
  return true;
}

//-- The local period end a stripped key names from its start: the next
//-- local hour boundary for an hour (mktime normalises, so the 23-hour and
//-- 25-hour daylight-saving hours land on their real length), the next
//-- local midnight for a day and the first of the next month for a month.
static uint64_t periodEndFor(loggerMeterRing_t ring, uint64_t startUnix)
{
  if (ring == LOGGER_RING_HOURS)
  {
    return nextLocalHourBoundary(startUnix);
  }

  time_t raw = (time_t)startUnix;
  struct tm parts;

  if (localtime_r(&raw, &parts) == NULL)
  {
    return startUnix + ((ring == LOGGER_RING_DAYS) ? 86400ULL : 30ULL * 86400ULL);
  }

  if (ring == LOGGER_RING_DAYS)
  {
    parts.tm_mday += 1;
  }
  else
  {
    parts.tm_mon += 1;
    parts.tm_mday = 1;
  }

  parts.tm_hour = 0;
  parts.tm_min = 0;
  parts.tm_sec = 0;
  parts.tm_isdst = -1;

  time_t end = mktime(&parts);

  if ((end == (time_t)-1) || ((uint64_t)end <= startUnix))
  {
    return startUnix + ((ring == LOGGER_RING_DAYS) ? 86400ULL : 30ULL * 86400ULL);
  }

  return (uint64_t)end;
}

//-- --------------------------------------------------------------------------
//-- Auxiliary billing layer (pricing.aux)
//-- --------------------------------------------------------------------------

//-- The file layout: a 16-byte header (magic, version, record count and an
//-- FNV-1a checksum over the record bytes) followed by the records in RAM
//-- order. Writes go through a temporary file with an fsync and a rename,
//-- so a power loss leaves the previous file intact; the layer is
//-- rebuildable metadata (the ring rows keep the money), so a checksum
//-- mismatch starts a fresh history instead of refusing to run.
typedef struct
{
  char magic[4];
  uint32_t version;
  uint32_t count;
  uint32_t checksum;
} PricingAuxHeader;

static uint32_t fnv1a(const void* data, size_t length)
{
  const uint8_t* bytes = (const uint8_t*)data;
  uint32_t hash = 2166136261u;

  for (size_t index = 0u; index < length; index++)
  {
    hash ^= bytes[index];
    hash *= 16777619u;
  }

  return hash;
}

static uint32_t auxChecksum(const loggerPricingAuxRecord* records, uint32_t count)
{
  return fnv1a(records, count * sizeof *records);
}

static void auxPath(char* out, size_t outSize, const char* fileName)
{
  snprintf(out, outSize, "%s/%s", loggerStoreMountPoint(), fileName);
}

//-- Loads the auxiliary file into the RAM array. A missing file is the
//-- normal first boot (the layer starts empty); a malformed one starts a
//-- fresh history with a warning.
static void auxLoad(void)
{
  char path[96];
  auxPath(path, sizeof path, PRICING_AUX_FILE_NAME);

  FILE* file = fopen(path, "rb");

  if (file == NULL)
  {
    return;
  }

  PricingAuxHeader header;
  size_t readCount = fread(&header, sizeof header, 1u, file);

  if ((readCount != 1u) || (memcmp(header.magic, PRICING_AUX_MAGIC, 4) != 0) ||
      (header.version != PRICING_AUX_VERSION) || (header.count > PRICING_AUX_MAX_RECORDS))
  {
    LOGGER_LOGW(tag, "auxiliary file %s unreadable; starting a fresh history",
                PRICING_AUX_FILE_NAME);
    fclose(file);
    return;
  }

  auxCount = 0u;

  for (uint32_t index = 0u; index < header.count; index++)
  {
    loggerPricingAuxRecord record;

    if (fread(&record, sizeof record, 1u, file) != 1u)
    {
      header.count = index;
      break;
    }

    auxRecords[auxCount++] = record;
  }

  bool intact =
      (auxCount == header.count) && (auxChecksum(auxRecords, auxCount) == header.checksum);

  fclose(file);

  if (!intact)
  {
    LOGGER_LOGW(tag, "auxiliary file %s failed its checksum; starting a fresh history",
                PRICING_AUX_FILE_NAME);
    auxCount = 0u;
  }
  else
  {
    LOGGER_LOGI(tag, "auxiliary billing layer loaded (%u record(s))", (unsigned)auxCount);
  }
}

//-- Writes the RAM array to the auxiliary file through the temporary file
//-- with an fsync and a rename. Runs under the pricing mutex at a period
//-- close (at most hourly); the open period's record rides along with its
//-- last closed state.
static void auxSave(void)
{
  char temporaryPath[96];
  char path[96];
  auxPath(temporaryPath, sizeof temporaryPath, PRICING_AUX_FILE_TMP_NAME);
  auxPath(path, sizeof path, PRICING_AUX_FILE_NAME);

  FILE* file = fopen(temporaryPath, "wb");

  if (file == NULL)
  {
    LOGGER_LOGW(tag, "auxiliary file %s could not be opened for writing", PRICING_AUX_FILE_NAME);
    return;
  }

  PricingAuxHeader header;
  memcpy(header.magic, PRICING_AUX_MAGIC, 4);
  header.version = PRICING_AUX_VERSION;
  header.count = auxCount;
  header.checksum = auxChecksum(auxRecords, auxCount);

  bool written = (fwrite(&header, sizeof header, 1u, file) == 1u);

  if ((auxCount > 0u) && (fwrite(auxRecords, sizeof *auxRecords, auxCount, file) != auxCount))
  {
    written = false;
  }

  bool flushed = (fflush(file) == 0);
  bool synced = flushed && (fsync(fileno(file)) == 0);
  fclose(file);

  if (!written || !synced || (rename(temporaryPath, path) != 0))
  {
    LOGGER_LOGW(tag, "auxiliary file %s could not be replaced (written: %d, synced: %d)",
                PRICING_AUX_FILE_NAME, written ? 1 : 0, synced ? 1 : 0);
    remove(temporaryPath);
  }
}

//-- The record slot of one period (NULL when the layer holds none).
static loggerPricingAuxRecord* auxFind(loggerMeterRing_t ring, uint64_t key)
{
  for (uint32_t index = 0u; index < auxCount; index++)
  {
    if ((auxRecords[index].ring == (uint8_t)ring) && (auxRecords[index].key == (uint32_t)key))
    {
      return &auxRecords[index];
    }
  }

  return NULL;
}

static const uint32_t auxRingLimit[LOGGER_RING_COUNT] = {
    PRICING_AUX_HOUR_RECORDS, PRICING_AUX_DAY_RECORDS, PRICING_AUX_MONTH_RECORDS};

static uint32_t auxRingCount(uint8_t ring)
{
  uint32_t count = 0u;

  for (uint32_t index = 0u; index < auxCount; index++)
  {
    count += (auxRecords[index].ring == ring) ? 1u : 0u;
  }

  return count;
}

//-- Drops the record with the oldest period of one ring.
static void auxEvictOldest(uint8_t ring)
{
  uint32_t oldest = auxCount;

  for (uint32_t index = 0u; index < auxCount; index++)
  {
    if ((auxRecords[index].ring == ring) &&
        ((oldest == auxCount) || (auxRecords[index].key < auxRecords[oldest].key)))
    {
      oldest = index;
    }
  }

  if (oldest < auxCount)
  {
    memmove(&auxRecords[oldest], &auxRecords[oldest + 1u],
            (auxCount - oldest - 1u) * sizeof *auxRecords);
    auxCount--;
  }
}

//-- Adds or replaces one period's record; a ring at its limit gives up its
//-- oldest period for the new one.
static void auxUpsert(const loggerPricingAuxRecord* record)
{
  loggerPricingAuxRecord* slot = auxFind(record->ring, record->key);

  if (slot != NULL)
  {
    *slot = *record;
    return;
  }

  while (auxRingCount(record->ring) >= auxRingLimit[record->ring])
  {
    auxEvictOldest(record->ring);
  }

  //-- A file written before the per-ring limits can be full with another
  //-- ring over its share.
  for (uint8_t ring = 0u; (ring < LOGGER_RING_COUNT) && (auxCount >= PRICING_AUX_MAX_RECORDS);
       ring++)
  {
    while ((auxCount >= PRICING_AUX_MAX_RECORDS) && (auxRingCount(ring) > auxRingLimit[ring]))
    {
      auxEvictOldest(ring);
    }
  }

  auxRecords[auxCount++] = *record;
}

//-- Builds one period's auxiliary record from its bucket: coverage,
//-- watermarks, the price flags, the currency and the repeated-hour
//-- breakdown.
static void auxBuildRecord(loggerMeterRing_t ring, const loggerStorePeriodBucket* bucket,
                           loggerPricingAuxRecord* out)
{
  memset(out, 0, sizeof *out);
  out->ring = (uint8_t)ring;
  out->key = (uint32_t)bucket->key;
  out->coveredSec = (uint32_t)bucket->coveredSec;
  out->firstUnix = (uint32_t)bucket->firstUnix;
  out->lastUnix = (uint32_t)bucket->lastUnix;
  out->flags = bucket->priceFlags;

  loggerContractLock();
  const loggerContract* contract = loggerContractActive();

  if (contract != NULL)
  {
    memcpy(out->currency, contract->contractCurrency, 3);
  }

  loggerContractUnlock();

  if (bucket->estimated)
  {
    out->flags |= LOGGER_PRICING_AUX_ESTIMATED;
  }

  if (ring == LOGGER_RING_HOURS)
  {
    out->dupSecondStartUnix = (uint32_t)bucket->dupSecondStartUnix;
    out->dupSecondCoveredSec = (uint32_t)bucket->dupSecondCoveredSec;
    out->dupSecondImportEuro = (float)bucket->dupSecondImportEuro;
    out->dupSecondExportEuro = (float)bucket->dupSecondExportEuro;
    out->dupSecondGasEuro = (float)bucket->dupSecondGasEuro;

    if (out->dupSecondStartUnix != 0u)
    {
      out->flags |= LOGGER_PRICING_AUX_REPEATED_HOUR;
    }
  }
}

//-- The closed period's auxiliary record: the file write makes it durable.
static void auxClosePeriod(loggerMeterRing_t ring, const loggerStorePeriodBucket* bucket)
{
  if ((auxRecords == NULL) || (bucket->key == 0u))
  {
    return;
  }

  loggerPricingAuxRecord record;
  auxBuildRecord(ring, bucket, &record);
  auxUpsert(&record);

  if (deferAuxSave)
  {
    auxDirty = true;
    return;
  }

  auxSave();
}

//-- The open period's auxiliary record refreshed in RAM (the file write
//-- waits for the period close). A period the layer never saw gets its first
//-- record here.
static void auxUpdateOpen(loggerMeterRing_t ring, const loggerStorePeriodBucket* bucket)
{
  if ((auxRecords == NULL) || (bucket->key == 0u))
  {
    return;
  }

  loggerPricingAuxRecord record;
  auxBuildRecord(ring, bucket, &record);
  auxUpsert(&record);
}

//-- --------------------------------------------------------------------------
//-- Persisted baselines
//-- --------------------------------------------------------------------------

static void marksSave(void)
{
  char temporaryPath[96];
  char path[96];
  auxPath(temporaryPath, sizeof temporaryPath, PRICING_MARK_FILE_TMP_NAME);
  auxPath(path, sizeof path, PRICING_MARK_FILE_NAME);

  memcpy(marks.magic, PRICING_MARK_MAGIC, 4);
  marks.checksum = fnv1a(marks.mark, sizeof marks.mark);

  FILE* file = fopen(temporaryPath, "wb");
  bool written = (file != NULL) && (fwrite(&marks, sizeof marks, 1u, file) == 1u) &&
                 (fflush(file) == 0) && (fsync(fileno(file)) == 0);

  if (file != NULL)
  {
    fclose(file);
  }

  if (!written || (rename(temporaryPath, path) != 0))
  {
    LOGGER_LOGW(tag, "pricing baselines could not be saved");
    remove(temporaryPath);
  }
}

//-- A missing file (first boot, or earlier firmware) or a damaged one leaves
//-- nothing to resume: the first reading only sets the starting point.
static void marksLoad(void)
{
  if (marksLoaded || (loggerStoreMountPoint() == NULL))
  {
    return;
  }

  marksLoaded = true;

  char path[96];
  auxPath(path, sizeof path, PRICING_MARK_FILE_NAME);
  FILE* file = fopen(path, "rb");

  if (file == NULL)
  {
    return;
  }

  bool intact = (fread(&resume, sizeof resume, 1u, file) == 1u) &&
                (memcmp(resume.magic, PRICING_MARK_MAGIC, 4) == 0) &&
                (resume.checksum == fnv1a(resume.mark, sizeof resume.mark));
  fclose(file);

  if (!intact)
  {
    LOGGER_LOGW(tag, "pricing baselines unreadable; the time the logger was off stays unpriced");
    memset(&resume, 0, sizeof resume);
    return;
  }

  marks = resume;

  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    for (int channel = 0; channel < PRICING_CHANNEL_COUNT; channel++)
    {
      if (resume.mark[ring][channel].valid != 0u)
      {
        resumePending[ring] |= (uint8_t)(1u << channel);
      }
    }
  }
}

void loggerTariffsPricingRingSync(loggerMeterRing_t ring)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (pricingMutex == NULL))
  {
    return;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  if (marksLoaded)
  {
    PricingRing* state = &pricingRings[ring];
    //-- Amounts still waiting for a snapshot are not in the rows yet.
    const bool waiting = state->openValid && ((state->open.amounts.importEuro != 0.0) ||
                                              (state->open.amounts.exportEuro != 0.0) ||
                                              (state->open.amounts.gasEuro != 0.0));
    bool changed = false;

    for (int channel = 0; channel < PRICING_CHANNEL_COUNT; channel++)
    {
      const PricingChannel* now = pricingChannels[channel];
      BaselineMark* mark = &marks.mark[ring][channel];

      if ((resumePending[ring] & (1u << channel)) != 0u)
      {
        continue;
      }

      const bool timed = now->haveBaseline && (now->baselineTimeUnix >= PRICING_CLOCK_FLOOR);
      BaselineMark next = {.value = now->baseline,
                           .timeUnix = now->baselineTimeUnix,
                           .identity = now->identity,
                           .valid = 1u};

      if (waiting || !timed)
      {
        //-- Rows were amended but not all of it: better to lose the gap than
        //-- to price a part of it twice.
        if (!state->amended)
        {
          continue;
        }

        next = (BaselineMark){0};
      }

      if (memcmp(mark, &next, sizeof next) != 0)
      {
        *mark = next;
        changed = true;
      }
    }

    state->amended = false;

    if (changed)
    {
      marksSave();
    }
  }

  xSemaphoreGive(pricingMutex);
}

//-- --------------------------------------------------------------------------
//-- Fixed-cost accrual
//-- --------------------------------------------------------------------------

//-- The first instant and the end of the ring period holding an instant. The
//-- repeated autumn hour is one period of two hours.
static bool periodAround(loggerMeterRing_t ring, uint64_t atUnix, uint64_t* outStart,
                         uint64_t* outEnd)
{
  uint64_t key = periodKeyFor(ring, atUnix);
  uint64_t start = 0u;

  if ((key == 0u) || !periodStartFor(ring, key, &start))
  {
    return false;
  }

  if (periodKeyFor(ring, start - 3600u) == key)
  {
    start -= 3600u;
  }

  uint64_t end = periodEndFor(ring, start);

  while (periodKeyFor(ring, end) == key)
  {
    end = nextLocalHourBoundary(end);
  }

  *outStart = start;
  *outEnd = end;
  return true;
}

static void fixedSave(void)
{
  char temporaryPath[96];
  char path[96];
  auxPath(temporaryPath, sizeof temporaryPath, PRICING_FIXED_FILE_TMP_NAME);
  auxPath(path, sizeof path, PRICING_FIXED_FILE_NAME);

  memcpy(fixedState.magic, PRICING_FIXED_MAGIC, 4);
  fixedState.checksum = fnv1a(fixedState.period, sizeof fixedState.period);

  FILE* file = fopen(temporaryPath, "wb");
  bool written = (file != NULL) && (fwrite(&fixedState, sizeof fixedState, 1u, file) == 1u) &&
                 (fflush(file) == 0) && (fsync(fileno(file)) == 0);

  if (file != NULL)
  {
    fclose(file);
  }

  if (!written || (rename(temporaryPath, path) != 0))
  {
    LOGGER_LOGW(tag, "fixed-cost state could not be saved");
    remove(temporaryPath);
  }
}

static void fixedLoad(void)
{
  if (fixedLoadAttempted)
  {
    return;
  }

  fixedLoadAttempted = true;

  char path[96];
  auxPath(path, sizeof path, PRICING_FIXED_FILE_NAME);
  FILE* file = fopen(path, "rb");

  if (file == NULL)
  {
    return;
  }

  fixedActive = (fread(&fixedState, sizeof fixedState, 1u, file) == 1u) &&
                (memcmp(fixedState.magic, PRICING_FIXED_MAGIC, 4) == 0) &&
                (fixedState.checksum == fnv1a(fixedState.period, sizeof fixedState.period));
  fixedDamaged = !fixedActive;
  fclose(file);
}

//-- The contract's fixed costs of [fromUnix, toUnix).
static loggerContractFixedCosts contractFixedCosts(uint64_t fromUnix, uint64_t toUnix)
{
  loggerContractFixedCosts costs;

  loggerContractLock();
  loggerContractResolveFixedCosts(loggerContractActive(), (int64_t)fromUnix, (int64_t)toUnix,
                                  &costs);
  loggerContractUnlock();
  return costs;
}

//-- Takes over from the prorated network setting: of the whole-period amount
//-- an open row holds, the elapsed share has accrued; the contract accrues
//-- from now on. A period without a row accrues from its start. After a
//-- damaged state file the row already holds an accrual and is kept whole.
static bool fixedTakeOver(uint64_t nowUnix)
{
  uint64_t start = 0u;
  uint64_t end = 0u;

  if (!periodAround(LOGGER_RING_MONTHS, nowUnix, &start, &end) ||
      !contractFixedCosts(start, end).configured)
  {
    return false;
  }

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    FixedPeriod* period = &fixedState.period[ring];

    if (!periodAround(ring, nowUnix, &start, &end))
    {
      return false;
    }

    period->key = (uint32_t)periodKeyFor(ring, start);
    period->startUnix = (int64_t)start;

    double stored = 0.0;
    esp_err_t result = loggerStoreReadPeriodFixedCosts(ring, period->key, &stored);

    if (result == ESP_OK)
    {
      double share = fixedDamaged ? 1.0 : (double)(nowUnix - start) / (double)(end - start);
      period->accrued = stored * share;
      period->watermarkUnix = (int64_t)nowUnix;
    }
    else if (result == ESP_ERR_NOT_FOUND)
    {
      period->accrued = 0.0;
      period->watermarkUnix = (int64_t)start;
    }
    else
    {
      return false;
    }
  }

  fixedActive = true;
  fixedSave();
  return true;
}

//-- Accrues the fixed costs up to now and writes the final amount into the
//-- row of every period that ended. Only the stretch past the watermark is
//-- priced, so a changed contract never reprices what has accrued. Without an
//-- installed contract the accrual waits. The caller holds the store amend
//-- lock and the pricing mutex.
static void advanceFixedCosts(uint64_t nowUnix)
{
  //-- Periods older than the ring retains are passed over without a write.
  static const uint32_t horizonSec[LOGGER_RING_COUNT] = {PRICING_AUX_HOUR_RECORDS * 3600u,
                                                         PRICING_AUX_DAY_RECORDS * 86400u,
                                                         PRICING_AUX_MONTH_RECORDS * 31u * 86400u};

  if ((loggerStoreMountPoint() == NULL) || (nowUnix < PRICING_CLOCK_FLOOR))
  {
    return;
  }

  fixedLoad();

  loggerContractLock();
  bool haveContract = (loggerContractActive() != NULL);
  loggerContractUnlock();

  if (!haveContract || (!fixedActive && !fixedTakeOver(nowUnix)))
  {
    return;
  }

  bool rotated = false;

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    FixedPeriod* period = &fixedState.period[ring];

    while ((int64_t)nowUnix > period->watermarkUnix)
    {
      uint64_t start = 0u;
      uint64_t end = 0u;

      if (!periodAround(ring, (uint64_t)period->startUnix, &start, &end))
      {
        break;
      }

      uint64_t from = (uint64_t)period->watermarkUnix;
      uint64_t to = (nowUnix < end) ? nowUnix : end;
      bool retained = (end + horizonSec[ring]) > nowUnix;
      double step = 0.0;

      //-- The difference of two amounts from the period start: complete-period
      //-- proration only lands when the period is whole.
      if (retained && (to > from))
      {
        step = contractFixedCosts(start, to).amount - contractFixedCosts(start, from).amount;
      }

      if (nowUnix < end)
      {
        period->accrued += step;
        period->watermarkUnix = (int64_t)to;
        break;
      }

      //-- A period the contract has no recurring charge for is missing
      //-- information, not a zero amount: its row keeps what it holds.
      if (retained &&
          (((period->accrued + step) != 0.0) || contractFixedCosts(start, end).configured))
      {
        const loggerStorePeriodAmounts amounts = {.setFixedCosts = true,
                                                  .fixedCostsEuro = period->accrued + step};
        esp_err_t result = loggerStoreAmendPeriod(ring, period->key, &amounts);

        //-- A ring that is not writable now is written by a later call.
        if ((result != ESP_OK) && (result != ESP_ERR_NOT_FOUND))
        {
          break;
        }
      }

      period->key = (uint32_t)periodKeyFor(ring, end);
      period->startUnix = (int64_t)end;
      period->watermarkUnix = (int64_t)end;
      period->accrued = 0.0;
      rotated = true;
    }
  }

  //-- Saved at period closes only (at least hourly), to spare the flash: a
  //-- reboot accrues the unsaved stretch again from the same contract.
  if (rotated)
  {
    fixedSave();
  }
}

//-- After the migration the live settings' charge is in force: an accrual
//-- made under the earlier, unaccepted document is derived again from it.
//-- Repeating this gives the same amounts.
static void fixedRebase(void)
{
  xSemaphoreTake(pricingMutex, portMAX_DELAY);
  fixedLoad();

  if (fixedActive)
  {
    for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
    {
      FixedPeriod* period = &fixedState.period[ring];
      loggerContractFixedCosts costs =
          contractFixedCosts((uint64_t)period->startUnix, (uint64_t)period->watermarkUnix);

      if (costs.configured)
      {
        period->accrued = costs.amount;
      }
    }

    fixedSave();
  }

  xSemaphoreGive(pricingMutex);
}

bool loggerTariffsPricingGetOpenFixedCosts(loggerMeterRing_t ring, uint64_t key, double* outEuro)
{
  if ((outEuro == NULL) || (ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) ||
      (pricingMutex == NULL))
  {
    return false;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);
  advanceFixedCosts((uint64_t)time(NULL));

  bool active = fixedActive;

  if (active)
  {
    const FixedPeriod* period = &fixedState.period[ring];
    bool known = (period->key == (uint32_t)key) &&
                 ((period->accrued != 0.0) ||
                  contractFixedCosts((uint64_t)period->startUnix, (uint64_t)period->watermarkUnix)
                      .configured);
    *outEuro = known ? period->accrued : (double)NAN;
  }

  xSemaphoreGive(pricingMutex);
  return active;
}

bool loggerTariffsPricingPeriodFixedCosts(loggerMeterRing_t ring, uint64_t key, double* outEuro)
{
  uint64_t start = 0u;

  if ((outEuro == NULL) || !periodStartFor(ring, key, &start))
  {
    return false;
  }

  loggerContractFixedCosts costs = contractFixedCosts(start, periodEndFor(ring, start));
  *outEuro = costs.amount;
  return costs.configured;
}

bool loggerTariffsPricingPeriodRates(loggerMeterRing_t ring, uint64_t key, float rates[3])
{
  uint64_t start = 0u;

  if ((rates == NULL) || !periodStartFor(ring, key, &start))
  {
    return false;
  }

  loggerContractTerms terms;
  loggerContractLock();
  loggerContractTermsAt(loggerContractActive(), (int64_t)start, &terms);
  loggerContractUnlock();

  const double values[3] = {(terms.value[0] + terms.value[1]) / 2.0,
                            (terms.value[2] + terms.value[3]) / 2.0, terms.value[4]};
  bool complete = true;

  for (int index = 0; index < 3; index++)
  {
    rates[index] = (float)values[index];
    complete = complete && !isnan(values[index]);
  }

  return complete;
}

static void ensureAuxLoaded(void);

void loggerTariffsPricingMarkImported(loggerMeterRing_t ring, uint64_t key, bool unpriced)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (pricingMutex == NULL))
  {
    return;
  }

  const uint8_t flags =
      (uint8_t)(LOGGER_PRICING_AUX_ESTIMATED | (unpriced ? LOGGER_PRICING_AUX_UNPRICED : 0u));

  xSemaphoreTake(pricingMutex, portMAX_DELAY);
  ensureAuxLoaded();

  PricingRing* state = &pricingRings[ring];

  if (state->openValid && (state->open.key == key))
  {
    state->open.estimated = true;
    state->open.priceFlags |= (uint8_t)(flags & PRICING_PRICE_FLAGS);
  }

  if (auxRecords != NULL)
  {
    const loggerPricingAuxRecord* slot = auxFind((uint8_t)ring, (uint32_t)key);
    loggerPricingAuxRecord record = {.ring = (uint8_t)ring, .key = (uint32_t)key};

    if (slot != NULL)
    {
      record = *slot;
    }

    record.flags |= flags;
    auxUpsert(&record);
    //-- Written with the next reading: an import marks many rows at once.
    auxDirty = true;
  }

  xSemaphoreGive(pricingMutex);
}

//-- The auxiliary record of one ring period for the web layer (false when
//-- the layer holds none for the key).
bool loggerTariffsPricingGetAux(loggerMeterRing_t ring, uint64_t key, loggerPricingAuxRecord* out)
{
  if ((out == NULL) || (ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) ||
      (pricingMutex == NULL))
  {
    return false;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  bool found = false;

  if (auxRecords != NULL)
  {
    loggerPricingAuxRecord* slot = auxFind(ring, key);

    if (slot != NULL)
    {
      *out = *slot;
      found = true;
    }
  }

  xSemaphoreGive(pricingMutex);
  return found;
}

//-- Loads the auxiliary file once the meter store volume is mounted (the
//-- store mounts on its own task): the first store-facing call of the boot
//-- triggers it.
static void ensureAuxLoaded(void)
{
  if (auxLoadAttempted || (auxRecords == NULL) || (loggerStoreMountPoint() == NULL))
  {
    return;
  }

  auxLoadAttempted = true;
  auxLoad();
}

//-- --------------------------------------------------------------------------
//-- Buckets
//-- --------------------------------------------------------------------------

//-- Merges one period's auxiliary record into a bucket, so coverage continues
//-- across a reboot and a late slice extends the closed period's record.
static void bucketMergeAux(loggerMeterRing_t ring, loggerStorePeriodBucket* bucket)
{
  const loggerPricingAuxRecord* slot = (auxRecords != NULL) ? auxFind(ring, bucket->key) : NULL;

  if (slot == NULL)
  {
    return;
  }

  bucket->coveredSec += slot->coveredSec;

  if ((slot->firstUnix != 0u) &&
      ((bucket->firstUnix == 0u) || (slot->firstUnix < bucket->firstUnix)))
  {
    bucket->firstUnix = slot->firstUnix;
  }

  if (slot->lastUnix > bucket->lastUnix)
  {
    bucket->lastUnix = slot->lastUnix;
  }

  bucket->estimated = bucket->estimated || ((slot->flags & LOGGER_PRICING_AUX_ESTIMATED) != 0u);
  bucket->priceFlags |= (uint8_t)(slot->flags & PRICING_PRICE_FLAGS);

  if (ring == LOGGER_RING_HOURS)
  {
    if (slot->firstUnix != 0u)
    {
      bucket->firstUtcHourUnix = slot->firstUnix - (slot->firstUnix % 3600u);
    }

    if (slot->dupSecondStartUnix != 0u)
    {
      bucket->dupSecondStartUnix = slot->dupSecondStartUnix;
    }

    bucket->dupSecondCoveredSec += slot->dupSecondCoveredSec;
    bucket->dupSecondImportEuro += slot->dupSecondImportEuro;
    bucket->dupSecondExportEuro += slot->dupSecondExportEuro;
    bucket->dupSecondGasEuro += slot->dupSecondGasEuro;
  }
}

//-- The auxiliary file is read after the store mounts, which can be after the
//-- first bucket opened: the merge happens once, as soon as it can.
static void restoreOpenBucket(loggerMeterRing_t ring)
{
  PricingRing* state = &pricingRings[ring];

  if (state->openValid && !state->auxRestored && auxLoadAttempted)
  {
    bucketMergeAux(ring, &state->open);
    state->auxRestored = true;
  }
}

//-- Adds amounts to the stored row of a period that is no longer open.
static void amendStoredPeriod(loggerMeterRing_t ring, uint64_t key,
                              const loggerStorePeriodAmounts* amounts)
{
  //-- Fixed costs are written by the accrual itself, never from a bucket.
  if ((amounts->importEuro == 0.0) && (amounts->exportEuro == 0.0) && (amounts->gasEuro == 0.0))
  {
    return;
  }

  esp_err_t result =
      storeLocked ? loggerStoreAmendPeriod(ring, key, amounts) : ESP_ERR_INVALID_STATE;
  pricingRings[ring].amended = true;

  if (result != ESP_OK)
  {
    LOGGER_LOGW(tag, "ring %d period %llu could not be amended: %s", (int)ring,
                (unsigned long long)key, esp_err_to_name(result));
  }
}

//-- The open bucket of one ring for a period key, or NULL for a period older
//-- than the open one: the engine never rotates backwards. Advancing writes
//-- what the store has not consumed yet into the row of the finished period.
static loggerStorePeriodBucket* bucketFor(loggerMeterRing_t ring, uint64_t key)
{
  PricingRing* state = &pricingRings[ring];

  if (state->openValid)
  {
    restoreOpenBucket(ring);

    if (key == state->open.key)
    {
      return &state->open;
    }

    if (key < state->open.key)
    {
      return NULL;
    }

    if (state->open.coveredSec > 0u)
    {
      //-- The finished period's auxiliary record: coverage, watermarks, price
      //-- flags and the repeated-hour breakdown.
      auxClosePeriod(ring, &state->open);
    }

    amendStoredPeriod(ring, state->open.key, &state->open.amounts);
  }

  memset(&state->open, 0, sizeof state->open);
  state->open.key = key;
  state->openValid = true;
  state->auxRestored = false;
  restoreOpenBucket(ring);
  return &state->open;
}

//-- Adds one slice's amounts, quantities and coverage to a bucket.
static void accumulateSlice(loggerMeterRing_t ring, loggerStorePeriodBucket* bucket,
                            uint64_t fromUnix, uint64_t toUnix, double importEuro,
                            double exportEuro, double gasEuro, double importWh, double exportWh,
                            double gasMilliM3, bool estimated, uint8_t priceFlags)
{
  uint64_t sliceSec = toUnix - fromUnix;

  bucket->amounts.importEuro += importEuro;
  bucket->amounts.exportEuro += exportEuro;
  bucket->amounts.gasEuro += gasEuro;
  bucket->importWh += importWh;
  bucket->exportWh += exportWh;
  bucket->gasMilliM3 += gasMilliM3;
  bucket->coveredSec += sliceSec;

  if ((bucket->firstUnix == 0u) || (fromUnix < bucket->firstUnix))
  {
    bucket->firstUnix = fromUnix;
  }

  if (toUnix > bucket->lastUnix)
  {
    bucket->lastUnix = toUnix;
  }

  bucket->estimated = bucket->estimated || estimated;
  bucket->priceFlags |= priceFlags;

  //-- The autumn repeated hour: both occurrences price into the one local
  //-- hour bucket (the same stripped key). The UTC hour the bucket's first
  //-- slice fell in stands as the first occurrence; a slice from another
  //-- UTC hour under the same local key is the second occurrence and its
  //-- totals ride along separately, so the auxiliary layer keeps both UTC
  //-- hour totals while the ring row shows the merged local hour. (A gap
  //-- that crosses the transition without a boundary reading prices as one
  //-- merged slice — the engine's documented repeated-hour behaviour — and
  //-- lands wholly in the first occurrence's hour.)
  if (ring == LOGGER_RING_HOURS)
  {
    uint64_t sliceUtcHour = fromUnix - (fromUnix % 3600ULL);

    if (bucket->firstUtcHourUnix == 0ULL)
    {
      bucket->firstUtcHourUnix = sliceUtcHour;
    }
    else if (sliceUtcHour != bucket->firstUtcHourUnix)
    {
      if (bucket->dupSecondStartUnix == 0ULL)
      {
        bucket->dupSecondStartUnix = sliceUtcHour;
      }

      bucket->dupSecondCoveredSec += sliceSec;
      bucket->dupSecondImportEuro += importEuro;
      bucket->dupSecondExportEuro += exportEuro;
      bucket->dupSecondGasEuro += gasEuro;
    }
  }
}

//-- Adds one priced slice to the hour, day and month bucket the slice's
//-- start time falls in (the slices never cross an hour boundary, so the
//-- three periods are unambiguous). The quantities and amounts accumulate;
//-- the coverage seconds grow by the slice length and the estimated flag
//-- sticks.
static void addPricedSlice(int onlyRing, uint64_t fromUnix, uint64_t toUnix, double importEuro,
                           double exportEuro, double gasEuro, double importWh, double exportWh,
                           double gasMilliM3, bool estimated, uint8_t priceFlags)
{
  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    uint64_t key = periodKeyFor(ring, fromUnix);

    if ((key == 0u) || ((onlyRing >= 0) && (onlyRing != (int)ring)))
    {
      continue;
    }

    loggerStorePeriodBucket* bucket = bucketFor(ring, key);

    if (bucket != NULL)
    {
      accumulateSlice(ring, bucket, fromUnix, toUnix, importEuro, exportEuro, gasEuro, importWh,
                      exportWh, gasMilliM3, estimated, priceFlags);
      continue;
    }

    //-- A late slice (gas is priced at its M-Bus capture time): the row is
    //-- amended now, nothing is queued.
    loggerStorePeriodBucket late;
    memset(&late, 0, sizeof late);
    late.key = key;
    bucketMergeAux(ring, &late);
    accumulateSlice(ring, &late, fromUnix, toUnix, importEuro, exportEuro, gasEuro, importWh,
                    exportWh, gasMilliM3, estimated, priceFlags);

    const loggerStorePeriodAmounts delta = {
        .importEuro = importEuro, .exportEuro = exportEuro, .gasEuro = gasEuro};
    amendStoredPeriod(ring, key, &delta);

    if (auxRecords != NULL)
    {
      loggerPricingAuxRecord record;
      auxBuildRecord(ring, &late, &record);
      auxUpsert(&record);
      auxDirty = true;
    }
  }
}

//-- --------------------------------------------------------------------------
//-- Prices
//-- --------------------------------------------------------------------------

//-- The dynamic interval at or next after an instant.
typedef struct
{
  int64_t at;
  int64_t edge; //-- where this answer stops holding
  loggerContractDynamicPrice price;
  bool covers;
} DynamicLookup;

static bool takeInterval(const loggerTariffInterval* interval, void* userData)
{
  DynamicLookup* lookup = (DynamicLookup*)userData;

  if (interval->startEpochS > lookup->at)
  {
    lookup->edge = interval->startEpochS;
    return false;
  }

  lookup->edge = interval->endEpochS;
  lookup->covers = true;
  lookup->price.hasPrice[LOGGER_CONTRACT_CHANNEL_IMPORT] = interval->hasImport;
  lookup->price.hasPrice[LOGGER_CONTRACT_CHANNEL_EXPORT] = interval->hasExport;
  lookup->price.hasPrice[LOGGER_CONTRACT_CHANNEL_GAS] = interval->hasGas;
  lookup->price.price[LOGGER_CONTRACT_CHANNEL_IMPORT] = (double)interval->importPricePerKwh;
  lookup->price.price[LOGGER_CONTRACT_CHANNEL_EXPORT] = (double)interval->exportPricePerKwh;
  lookup->price.price[LOGGER_CONTRACT_CHANNEL_GAS] = (double)interval->gasPricePerM3;
  return false;
}

//-- The effective prices at an instant and, through outEdge, the first
//-- instant at which they may change (INT64_MAX when none before toUnix).
static void resolveAt(uint64_t atUnix, uint64_t toUnix, bool dynamicEnabled,
                      loggerContractPrices* out, int64_t* outEdge)
{
  DynamicLookup lookup = {.at = (int64_t)atUnix, .edge = INT64_MAX};

  if (dynamicEnabled)
  {
    //-- Read before the walk: both take the tariffs mutex.
    snprintf(lookup.price.currency, sizeof lookup.price.currency, "%s", loggerTariffsCurrency());
    (void)loggerTariffsForEachRaw((time_t)atUnix, (time_t)toUnix, takeInterval, &lookup);
  }

  loggerContractLock();
  const loggerContract* contract = loggerContractActive();
  loggerContractResolvePrices(contract, (int64_t)atUnix, dynamicEnabled,
                              lookup.covers ? &lookup.price : NULL, out);
  int64_t edge = loggerContractNextPriceBoundary(contract, (int64_t)atUnix);
  loggerContractUnlock();

  *outEdge = (lookup.edge < edge) ? lookup.edge : edge;
}

static bool dynamicTariffsEnabled(void)
{
  loggerSettingsConfig settings;

  return (loggerSettingsLoad(&settings) == ESP_OK) && settings.dynamicTariffsEnabled;
}

bool loggerTariffsPricingResolveNow(loggerContractPrices* out, bool* outFixedConfigured)
{
  uint64_t now = (uint64_t)time(NULL);
  int64_t edge = 0;

  if ((out == NULL) || (now < PRICING_CLOCK_FLOOR))
  {
    return false;
  }

  resolveAt(now, now + 1u, dynamicTariffsEnabled(), out, &edge);

  if (outFixedConfigured != NULL)
  {
    *outFixedConfigured = contractFixedCosts(now, now + 1u).configured;
  }

  return true;
}

//-- Adds quantity x price of one register or channel; a quantity without a
//-- price adds nothing and is flagged.
static void addAmount(const loggerContractChannelPrice* price, int index, double quantity,
                      double* euro, bool* estimated, uint8_t* flags)
{
  if (quantity <= 0.0)
  {
    return;
  }

  if (price->source[index] == LOGGER_CONTRACT_PRICE_UNAVAILABLE)
  {
    *flags |= LOGGER_PRICING_AUX_UNPRICED;
    return;
  }

  if (price->source[index] == LOGGER_CONTRACT_PRICE_DYNAMIC)
  {
    *flags |= LOGGER_PRICING_AUX_DYNAMIC;
  }

  *estimated = *estimated || price->estimated;
  *euro += quantity * price->price[index];
}

//-- Values one slice of one gap: the slice's share of every channel delta
//-- (the spread inside the gap is unknown, so it follows the elapsed
//-- seconds). The fan-out lands the slice in the buckets.
static void priceSlice(int onlyRing, uint64_t fromUnix, uint64_t toUnix, const double electricWh[4],
                       double electricFrac, double deltaGasMilliM3, double gasFrac,
                       const loggerContractPrices* prices, bool estimated)
{
  const loggerContractChannelPrice* used = &prices->channel[LOGGER_CONTRACT_CHANNEL_IMPORT];
  const loggerContractChannelPrice* returned = &prices->channel[LOGGER_CONTRACT_CHANNEL_EXPORT];
  const loggerContractChannelPrice* gas = &prices->channel[LOGGER_CONTRACT_CHANNEL_GAS];
  double importWh = (electricWh[0] + electricWh[1]) * electricFrac;
  double exportWh = (electricWh[2] + electricWh[3]) * electricFrac;
  double gasMilliM3 = deltaGasMilliM3 * gasFrac;
  double importEuro = 0.0;
  double exportEuro = 0.0;
  double gasEuro = 0.0;
  uint8_t flags = 0u;

  addAmount(used, 0, (electricWh[0] * electricFrac) / 1000.0, &importEuro, &estimated, &flags);
  addAmount(used, 1, (electricWh[1] * electricFrac) / 1000.0, &importEuro, &estimated, &flags);
  addAmount(returned, 0, (electricWh[2] * electricFrac) / 1000.0, &exportEuro, &estimated, &flags);
  addAmount(returned, 1, (electricWh[3] * electricFrac) / 1000.0, &exportEuro, &estimated, &flags);
  addAmount(gas, 0, gasMilliM3 / 1000.0, &gasEuro, &estimated, &flags);

  addPricedSlice(onlyRing, fromUnix, toUnix, importEuro, exportEuro, gasEuro, importWh, exportWh,
                 gasMilliM3, estimated, flags);
}

//-- --------------------------------------------------------------------------
//-- The gap walk
//-- --------------------------------------------------------------------------

//-- The stretch a delta grew in; an empty one (to <= from) carries nothing.
typedef struct
{
  uint64_t from;
  uint64_t to;
} GapSpan;

static bool spanUsable(const GapSpan* span)
{
  return (span->to > span->from) && (span->from >= PRICING_CLOCK_FLOOR);
}

static bool periodAround(loggerMeterRing_t ring, uint64_t atUnix, uint64_t* outStart,
                         uint64_t* outEnd);

//-- Prices the validated deltas over the gaps they grew in: the walk splits at
//-- every local hour boundary (the day and month boundaries travel with them),
//-- contract price boundary and dynamic interval edge. A gap that crosses a
//-- price boundary is an estimate. Past the slice bounds only the contract
//-- boundaries still split, without the dynamic feed. The energies stay whole:
//-- the split only decides each slice's share. With onlyRing >= 0 (a restart
//-- gap) only that ring takes the slices, split at its own period ends.
static void walkGap(int onlyRing, const GapSpan* electric, const double electricWh[4],
                    const GapSpan* gas, double gasMilliM3, bool dynamicEnabled)
{
  const bool resumed = (onlyRing >= 0);
  const GapSpan* spans[2] = {electric, gas};
  uint64_t fromUnix = UINT64_MAX;
  uint64_t toUnix = 0u;

  for (int index = 0; index < 2; index++)
  {
    if (spanUsable(spans[index]))
    {
      fromUnix = (spans[index]->from < fromUnix) ? spans[index]->from : fromUnix;
      toUnix = (spans[index]->to > toUnix) ? spans[index]->to : toUnix;
    }
  }

  if (toUnix == 0u)
  {
    return;
  }

  bool estimated = resumed || ((toUnix - fromUnix) > PRICING_ESTIMATED_GAP_SEC);
  uint32_t sliceCount = 0u;
  uint32_t hourCount = 0u;
  uint64_t cursor = fromUnix;

  while (cursor < toUnix)
  {
    bool bounded = resumed ? (sliceCount < PRICING_MAX_SLICES_PER_RESUME)
                           : ((sliceCount < PRICING_MAX_SLICES_PER_FEED) &&
                              (hourCount < PRICING_MAX_HOURS_PER_FEED));
    loggerContractPrices prices;
    int64_t edge = INT64_MAX;

    resolveAt(cursor, toUnix, dynamicEnabled && bounded, &prices, &edge);

    uint64_t sliceEnd = toUnix;

    if ((edge > (int64_t)cursor) && (edge < (int64_t)toUnix))
    {
      sliceEnd = (uint64_t)edge;
      //-- The first edge of the walk is the earliest one in the gap.
      estimated = true;
    }

    //-- A slice lies wholly inside or outside each span.
    for (int index = 0; index < 2; index++)
    {
      if (spanUsable(spans[index]))
      {
        if ((spans[index]->from > cursor) && (spans[index]->from < sliceEnd))
        {
          sliceEnd = spans[index]->from;
        }

        if ((spans[index]->to > cursor) && (spans[index]->to < sliceEnd))
        {
          sliceEnd = spans[index]->to;
        }
      }
    }

    if (resumed)
    {
      uint64_t start = 0u;
      uint64_t end = 0u;

      if (periodAround((loggerMeterRing_t)onlyRing, cursor, &start, &end) && (end > cursor) &&
          (end < sliceEnd))
      {
        sliceEnd = end;
      }
    }
    else if (bounded)
    {
      uint64_t hourBoundary = nextLocalHourBoundary(cursor);

      if ((hourBoundary > cursor) && (hourBoundary <= sliceEnd))
      {
        sliceEnd = hourBoundary;
        hourCount++;
      }
    }

    double frac[2] = {0.0, 0.0};

    for (int index = 0; index < 2; index++)
    {
      if (spanUsable(spans[index]) && (cursor >= spans[index]->from) && (cursor < spans[index]->to))
      {
        frac[index] = (double)(sliceEnd - cursor) / (double)(spans[index]->to - spans[index]->from);
      }
    }

    priceSlice(onlyRing, cursor, sliceEnd, electricWh, frac[0], gasMilliM3, frac[1], &prices,
               estimated || !bounded);

    cursor = sliceEnd;
    sliceCount++;
  }
}

//-- What each ring can still hold: 73 hours, 47 days, 37 months.
static const uint64_t ringKeptSec[LOGGER_RING_COUNT] = {73ULL * 3600ULL, 47ULL * 86400ULL,
                                                        37ULL * 31ULL * 86400ULL};

//-- A reading arrives after the counter moved past a period end, so the
//-- snapshot of that period holds an older counter while the amount was booked
//-- in it. Each such row gets the counter at its period end, split by elapsed
//-- time like the amount; a missed period gets its row this way.
static void settleCounters(int onlyRing, int channel, uint64_t fromUnix, uint64_t toUnix,
                           uint64_t frameUnix, int64_t before, int64_t delta)
{
  if ((delta < 0) || (toUnix <= fromUnix) || (fromUnix < PRICING_CLOCK_FLOOR) || !storeLocked)
  {
    return;
  }

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    if ((onlyRing >= 0) && (onlyRing != (int)ring))
    {
      continue;
    }

    const uint64_t openKey = periodKeyFor(ring, frameUnix);
    uint64_t cursor = fromUnix;

    if ((frameUnix > ringKeptSec[ring]) && (cursor < (frameUnix - ringKeptSec[ring])))
    {
      cursor = frameUnix - ringKeptSec[ring];
    }

    for (;;)
    {
      uint64_t start = 0u;
      uint64_t boundary = 0u;

      if (!periodAround(ring, cursor, &start, &boundary) || (boundary <= cursor) ||
          (boundary > frameUnix))
      {
        break;
      }

      cursor = boundary;

      const uint64_t key = periodKeyFor(ring, boundary - 1u);

      if ((key == 0u) || (key == openKey))
      {
        continue;
      }

      int64_t share = delta;

      if (boundary < toUnix)
      {
        share =
            llround((double)delta * (double)(boundary - fromUnix) / (double)(toUnix - fromUnix));
      }

      loggerStorePeriodAmounts counter = {0};
      const double value = (double)(before + share) / 1000.0;

      if (channel == PRICING_GAS_CHANNEL)
      {
        counter.setGasCounter = true;
        counter.gasCounterM3 = value;
      }
      else
      {
        counter.electricMask = (uint8_t)(1u << channel);
        counter.electricKwh[channel] = value;
      }

      esp_err_t result = loggerStoreAmendPeriod(ring, key, &counter);
      pricingRings[ring].amended = true;

      if ((result != ESP_OK) && (result != ESP_ERR_NOT_FOUND))
      {
        LOGGER_LOGW(tag, "ring %d period %llu kept its counter: %s", (int)ring,
                    (unsigned long long)key, esp_err_to_name(result));
      }
    }
  }
}

//-- --------------------------------------------------------------------------
//-- Reading feed (the receiver hook)
//-- --------------------------------------------------------------------------

//-- The receiver hook runs in the parserDSMR UART task, whose 4 KB stack
//-- must stay as light as reception needs it: the hook only copies the
//-- reading into this small ring and wakes the store task, which runs the
//-- whole pricing path. The ring keeps the newest
//-- readings; when it overflows, the oldest drops (its energy stays
//-- unpriced and the buckets show the coverage hole — nothing is invented).
#define PRICING_QUEUE_DEPTH 16u

static loggerTelegramReading pendingReadings[PRICING_QUEUE_DEPTH];
static uint32_t pendingHead;
static uint32_t pendingCount;
static SemaphoreHandle_t pricingQueueMutex;

//-- The counters of one reading by channel number.
typedef struct
{
  bool present;
  int64_t value;
  uint64_t timeUnix;
  uint32_t identity;
  int64_t maxPerMinute;
} ChannelReading;

static void readChannels(const loggerTelegramReading* reading,
                         ChannelReading out[PRICING_CHANNEL_COUNT])
{
  const bool present[PRICING_CHANNEL_COUNT] = {reading->hasEdT1, reading->hasEdT2, reading->hasErT1,
                                               reading->hasErT2, reading->hasGas};
  const int64_t value[PRICING_CHANNEL_COUNT] = {reading->edT1Wh, reading->edT2Wh, reading->erT1Wh,
                                                reading->erT2Wh, reading->gasMilliM3};

  for (int channel = 0; channel < PRICING_CHANNEL_COUNT; channel++)
  {
    const bool gas = (channel == PRICING_GAS_CHANNEL);
    out[channel] = (ChannelReading){
        .present = present[channel],
        .value = value[channel],
        //-- Gas carries its own measurement time (the M-Bus field timestamp).
        .timeUnix = (gas && reading->hasGasTime) ? reading->gasTimeUnix : reading->timeUnix,
        .identity = gas ? reading->gasMeterId : reading->meterId,
        .maxPerMinute = gas ? PRICING_MAX_M3_PER_MINUTE : PRICING_MAX_KWH_PER_MINUTE};
  }
}

static bool plausibleMove(int64_t delta, uint64_t gapSec, int64_t maxPerMinute)
{
  return (delta >= 0) && (delta <= (maxPerMinute * ((int64_t)(gapSec + 59u) / 60)));
}

//-- Prices what one ring has not committed yet: from its persisted baselines
//-- to this reading, with the prices in force at the time.
static void resumeRing(int ring, uint8_t channelsNow,
                       const ChannelReading now[PRICING_CHANNEL_COUNT], uint64_t frameUnix,
                       bool dynamicEnabled)
{
  GapSpan electric = {0};
  GapSpan gas = {0};
  double electricWh[4] = {0.0, 0.0, 0.0, 0.0};
  double gasMilliM3 = 0.0;
  int64_t delta[PRICING_CHANNEL_COUNT] = {0};
  uint64_t from[PRICING_CHANNEL_COUNT] = {0};
  uint8_t usable = 0u;

  for (int channel = 0; channel < PRICING_CHANNEL_COUNT; channel++)
  {
    const BaselineMark* mark = &resume.mark[ring][channel];

    //-- Another meter or data source, a clock that runs behind or an
    //-- implausible move: the gap stays unpriced.
    if (((channelsNow & (1u << channel)) == 0u) || (mark->identity != now[channel].identity) ||
        (mark->timeUnix < PRICING_CLOCK_FLOOR) || (now[channel].timeUnix <= mark->timeUnix) ||
        !plausibleMove(now[channel].value - mark->value, now[channel].timeUnix - mark->timeUnix,
                       now[channel].maxPerMinute))
    {
      continue;
    }

    usable |= (uint8_t)(1u << channel);
    delta[channel] = now[channel].value - mark->value;
    from[channel] = mark->timeUnix;
  }

  for (int channel = 0; channel < PRICING_CHANNEL_COUNT; channel++)
  {
    if ((usable & (1u << channel)) == 0u)
    {
      continue;
    }

    GapSpan* span = (channel == PRICING_GAS_CHANNEL) ? &gas : &electric;

    if ((span->to == 0u) || (from[channel] < span->from))
    {
      span->from = from[channel];
      span->to = now[channel].timeUnix;
    }
  }

  //-- A ring cannot hold more than its own span: the older share is left out.
  GapSpan* spans[2] = {&electric, &gas};
  double share[2] = {1.0, 1.0};

  for (int index = 0; index < 2; index++)
  {
    GapSpan* span = spans[index];

    if ((span->to > ringKeptSec[ring]) && (span->from < (span->to - ringKeptSec[ring])))
    {
      share[index] = (double)ringKeptSec[ring] / (double)(span->to - span->from);
      span->from = span->to - ringKeptSec[ring];
    }
  }

  for (int channel = 0; channel < 4; channel++)
  {
    electricWh[channel] = (double)delta[channel] * share[0];
  }

  gasMilliM3 = (double)delta[PRICING_GAS_CHANNEL] * share[1];

  walkGap(ring, &electric, electricWh, &gas, gasMilliM3, dynamicEnabled);

  //-- A period that ended exactly at this reading gets its amounts now, not
  //-- with the next one.
  (void)bucketFor((loggerMeterRing_t)ring, periodKeyFor((loggerMeterRing_t)ring, frameUnix));

  //-- Electricity first: it creates the rows of the missed periods.
  for (int channel = 0; channel < PRICING_CHANNEL_COUNT; channel++)
  {
    if ((usable & (1u << channel)) != 0u)
    {
      settleCounters(ring, channel, from[channel], now[channel].timeUnix, frameUnix,
                     now[channel].value - delta[channel], delta[channel]);
    }
  }
}

//-- The first timed reading of a boot prices the time the logger was off. The
//-- baselines move to this reading on storage before any amount is added: a
//-- power cut in between loses the gap, it never prices it twice.
static void resumeGap(const ChannelReading now[PRICING_CHANNEL_COUNT], uint64_t frameUnix,
                      bool dynamicEnabled)
{
  uint8_t claimed[LOGGER_RING_COUNT] = {0};
  uint8_t any = 0u;

  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    for (int channel = 0; channel < PRICING_CHANNEL_COUNT; channel++)
    {
      if (now[channel].present && ((resumePending[ring] & (1u << channel)) != 0u))
      {
        claimed[ring] |= (uint8_t)(1u << channel);
        marks.mark[ring][channel] = (BaselineMark){.value = now[channel].value,
                                                   .timeUnix = now[channel].timeUnix,
                                                   .identity = now[channel].identity,
                                                   .valid = 1u};
      }
    }

    resumePending[ring] &= (uint8_t)~claimed[ring];
    any |= claimed[ring];
  }

  if (any == 0u)
  {
    return;
  }

  marksSave();

  if (!storeLocked)
  {
    return;
  }

  deferAuxSave = true;

  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    if (claimed[ring] != 0u)
    {
      resumeRing(ring, claimed[ring], now, frameUnix, dynamicEnabled);
    }
  }

  deferAuxSave = false;
  auxDirty = true;
}

//-- Validates one channel's counter move since the previous accepted
//-- reading: false when the telegram does not publish the channel, when the
//-- channel has no baseline yet (the first reading only seeds it), when the
//-- counter fell (a meter replacement) or when the jump is past the
//-- plausible cap for the gap's length — every refusal moves the baseline
//-- without pricing, so the energy of that move stays unpriced and the
//-- buckets show the coverage hole instead of a fabricated figure. On
//-- success the delta to price and the gap's start land in the outputs.
static bool channelDelta(PricingChannel* channel, const ChannelReading* reading, int64_t* outDelta,
                         uint64_t* outFrom)
{
  *outDelta = 0;
  *outFrom = 0u;

  if (!reading->present)
  {
    return false;
  }

  //-- A first reading, another meter or a switch to or from test data.
  if (!channel->haveBaseline || (channel->identity != reading->identity))
  {
    channel->haveBaseline = true;
    channel->baseline = reading->value;
    channel->baselineTimeUnix = reading->timeUnix;
    channel->identity = reading->identity;
    return false;
  }

  int64_t delta = reading->value - channel->baseline;
  uint64_t from = channel->baselineTimeUnix;
  uint64_t to = reading->timeUnix;

  channel->baseline = reading->value;
  channel->baselineTimeUnix = to;

  //-- The baseline time can be unusable (a reading without a measurement
  //-- time moved the baseline without a time): such a gap cannot be priced,
  //-- it only re-seeds the baseline.
  if ((from < PRICING_CLOCK_FLOOR) ||
      !plausibleMove(delta, (to > from) ? (to - from) : 60u, reading->maxPerMinute))
  {
    return false;
  }

  *outDelta = delta;
  *outFrom = from;
  return true;
}

//-- --------------------------------------------------------------------------
//-- Contract load (lazy, once per boot)
//-- --------------------------------------------------------------------------

//-- Loads energyContract.ini, installs it as the active model and stamps
//-- the activation state (the revision in effect and the watermark the
//-- pricing has caught up to) when the clock is usable. A rejected file
//-- leaves the previously installed model standing (the load reports the
//-- reason through the log); without a model only the dynamic feed prices.
//-- Returns true when a model is installed.
static bool loadAndInstallContract(int64_t hintUnix)
{
  loggerContract* model =
      (loggerContract*)heap_caps_malloc(sizeof *model, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  if (model == NULL)
  {
    model = (loggerContract*)malloc(sizeof *model);
  }

  if (model == NULL)
  {
    LOGGER_LOGE(tag, "contract model could not be allocated");
    return false;
  }

  bool installed = false;
  loggerContractParseResult result = {.ok = true};
  esp_err_t loadResult = ESP_OK;
  int64_t clock = (hintUnix >= (int64_t)PRICING_CLOCK_FLOOR) ? hintUnix : (int64_t)time(NULL);
  loggerContractMigrateResult migration = loggerContractMigrate(clock, model);

  if (migration == LOGGER_CONTRACT_MIGRATE_WAIT)
  {
    free(model);
    return false;
  }

  if (migration == LOGGER_CONTRACT_MIGRATE_NONE)
  {
    loadResult = loggerContractLoad(model, &installed, &result);
  }
  else
  {
    //-- The live rates price at once, also when they could not be stored.
    installed = (model->revisionCount > 0u);
  }
  bool ok = false;

  if ((loadResult == ESP_OK) && installed)
  {
    loggerContractInstall(model);
    ok = true;

    //-- The state stamp names the revision in effect and the watermark the
    //-- pricing has caught up to. The wall clock may not be synchronised yet
    //-- at the first reading of a boot; the meter's own time is trustworthy
    //-- from the first telegram, so the hint leads and the wall clock only
    //-- backs it up. Without either, the stamp waits for a later boot or
    //-- save rather than writing a garbage watermark into the state file.
    int64_t now = (hintUnix >= (int64_t)PRICING_CLOCK_FLOOR) ? hintUnix : (int64_t)time(NULL);

    if (now >= (int64_t)PRICING_CLOCK_FLOOR)
    {
      loggerContractState state;
      loggerContractLoadState(&state);

      const loggerContractRevision* revision = loggerContractActiveRevisionAt(model, now);

      if (revision != NULL)
      {
        strcpy(state.activeRevision, revision->id);
      }

      state.watermarkUnix = now;
      loggerContractSaveState(&state);
      LOGGER_LOGI(tag, "energy contract installed (revision '%s')", state.activeRevision);
    }
    else
    {
      LOGGER_LOGI(tag, "energy contract installed; the state stamp waits for a usable clock");
    }
  }
  else if ((loadResult == ESP_OK) && (!result.ok))
  {
    LOGGER_LOGW(tag, "energy contract refused: %s (line %u)", result.problem,
                (unsigned)result.line);
  }
  else if (loadResult != ESP_OK)
  {
    LOGGER_LOGE(tag, "energy contract could not be loaded: %s", esp_err_to_name(loadResult));
  }

  free(model);

  if (ok && (migration == LOGGER_CONTRACT_MIGRATE_COMMIT))
  {
    fixedRebase();

    if (loggerSettingsSetPricingMigrated() != ESP_OK)
    {
      LOGGER_LOGE(tag, "the migration marker could not be stored, repeated at the next boot");
    }
    else
    {
      LOGGER_LOGI(tag, "the legacy price settings are now the energy contract");
    }
  }
  else if (migration == LOGGER_CONTRACT_MIGRATE_FAILED)
  {
    loggerEventsLog("contract", "price migration failed");
  }

  return ok;
}

//-- The meter store mounts its volume on its own task, so the boot contract
//-- load waits for the mount and then reads energyContract.ini once.
static bool contractLoadAttempted;

static void tryLoadContract(int64_t hintUnix)
{
  if (contractLoadAttempted || (loggerStoreMountPoint() == NULL))
  {
    return;
  }

  //-- A migration waiting for the clock is tried again with the next call.
  contractLoadAttempted =
      loadAndInstallContract(hintUnix) || (hintUnix >= (int64_t)PRICING_CLOCK_FLOOR);
}

//-- The worker's swap point after a web save or seed: the reading queue has
//-- drained, so every reading queued before the save was already priced
//-- against the model it arrived under. The new file installs here; the
//-- per-slice resolution is by measurement time, so a revision that starts
//-- at the save instant never rewrites earlier history, and readings after
//-- this point resolve against the new revisions.
static void reloadContractModel(void)
{
  if (loggerStoreMountPoint() == NULL)
  {
    return;
  }

  loadAndInstallContract((int64_t)time(NULL));
}

void loggerTariffsPricingRequestReload(void)
{
  contractReloadRequested = true;
}

//-- Ends a reading: writes changed auxiliary records and drops both locks.
static void finishReading(void)
{
  if (auxDirty)
  {
    auxDirty = false;
    auxSave();
  }

  bool locked = storeLocked;
  storeLocked = false;
  xSemaphoreGive(pricingMutex);

  if (locked)
  {
    loggerStoreAmendUnlock();
  }
}

//-- The full pricing path for one reading: the validated channel deltas,
//-- the slice walk and the bucket fan-out. Runs on the store task under
//-- the pricing mutex (the store hooks read the same state).
static void processReading(const loggerTelegramReading* reading)
{
  if ((reading == NULL) || (pricingMutex == NULL))
  {
    return;
  }

  tryLoadContract(reading->hasTime ? (int64_t)reading->timeUnix : 0);

  //-- Lock order: store first, then pricing (the store calls the engine while
  //-- it holds its lock). Held for the whole reading, so a snapshot never sees
  //-- half of it.
  bool locked = loggerStoreAmendLock();

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  storeLocked = locked;
  ensureAuxLoaded();
  marksLoad();

  bool dynamicEnabled = dynamicTariffsEnabled();
  ChannelReading now[PRICING_CHANNEL_COUNT];
  readChannels(reading, now);

  //-- A gas-only (skipped) frame waits for the first full one, so a restart
  //-- gap is priced in one walk.
  if (!reading->hasEdT1 && !reading->hasEdT2 && !reading->hasErT1 && !reading->hasErT2 &&
      ((resumePending[LOGGER_RING_HOURS] & PRICING_ELECTRIC_BITS) != 0u))
  {
    finishReading();
    return;
  }

  if (!reading->hasTime || (reading->timeUnix < PRICING_CLOCK_FLOOR))
  {
    //-- No usable measurement time: the baselines move to the new counter
    //-- values without pricing — the energy of that gap stays unpriced and
    //-- the buckets show the coverage hole.
    for (int channel = 0; channel < PRICING_CHANNEL_COUNT; channel++)
    {
      if (now[channel].present)
      {
        *pricingChannels[channel] = (PricingChannel){.haveBaseline = true,
                                                     .baseline = now[channel].value,
                                                     .identity = now[channel].identity};
      }
    }

    finishReading();
    return;
  }

  resumeGap(now, reading->timeUnix, dynamicEnabled);

  int64_t deltas[PRICING_CHANNEL_COUNT] = {0};
  GapSpan electric = {0};
  GapSpan gas = {0};

  for (int channel = 0; channel < PRICING_CHANNEL_COUNT; channel++)
  {
    uint64_t from = 0u;

    if (!channelDelta(pricingChannels[channel], &now[channel], &deltas[channel], &from))
    {
      continue;
    }

    GapSpan* span = (channel == PRICING_GAS_CHANNEL) ? &gas : &electric;

    if ((span->to == 0u) || (from < span->from))
    {
      span->from = from;
      span->to = now[channel].timeUnix;
    }
  }

  const GapSpan none = {0};
  const double electricWh[4] = {(double)deltas[0], (double)deltas[1], (double)deltas[2],
                                (double)deltas[3]};
  const double noElectricity[4] = {0.0, 0.0, 0.0, 0.0};

  walkGap(-1, &electric, electricWh, &none, 0.0, dynamicEnabled);

  if (gas.to != 0u)
  {
    walkGap(-1, &none, noElectricity, &gas, (double)deltas[PRICING_GAS_CHANNEL], dynamicEnabled);

    if (deltas[PRICING_GAS_CHANNEL] > 0)
    {
      settleCounters(-1, PRICING_GAS_CHANNEL, gas.from, gas.to, reading->timeUnix,
                     reading->gasMilliM3 - deltas[PRICING_GAS_CHANNEL],
                     deltas[PRICING_GAS_CHANNEL]);
    }
  }

  finishReading();
}

//-- Brings the fixed-cost accrual up to the current time.
static void accrueNow(void)
{
  if ((pricingMutex == NULL) || !loggerStoreAmendLock())
  {
    return;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);
  advanceFixedCosts((uint64_t)time(NULL));
  xSemaphoreGive(pricingMutex);
  loggerStoreAmendUnlock();
}

static void saveFixedState(void)
{
  if (pricingMutex == NULL)
  {
    return;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  if (fixedActive)
  {
    fixedSave();
  }

  xSemaphoreGive(pricingMutex);
}

//-- Prices every queued reading, on the calling (store) task, so the store
//-- hooks always see consistent state. Also the place a saved contract is
//-- swapped in.
void loggerTariffsPricingDrain(void)
{
  if (pricingQueueMutex == NULL)
  {
    return;
  }

  //-- The fixed costs accrue without telegrams too.
  if (time(NULL) >= (time_t)PRICING_CLOCK_FLOOR)
  {
    tryLoadContract((int64_t)time(NULL));
  }

  accrueNow();

  for (;;)
  {
    loggerTelegramReading reading;

    xSemaphoreTake(pricingQueueMutex, portMAX_DELAY);

    if (pendingCount == 0u)
    {
      xSemaphoreGive(pricingQueueMutex);
      break;
    }

    reading = pendingReadings[pendingHead];
    pendingHead = (pendingHead + 1u) % PRICING_QUEUE_DEPTH;
    pendingCount--;

    xSemaphoreGive(pricingQueueMutex);

    processReading(&reading);
  }

  //-- The queue has drained: a pending contract reload (raised by the web
  //-- save/seed path) swaps the model in here, so every reading queued before
  //-- the save was priced against the model it arrived under.
  if (contractReloadRequested)
  {
    contractReloadRequested = false;
    //-- What the old contract accrued is settled and saved before the swap.
    accrueNow();
    saveFixedState();
    reloadContractModel();
  }
}

void loggerTariffsPricingFeedReading(const loggerTelegramReading* reading)
{
  if ((reading == NULL) || (pricingQueueMutex == NULL))
  {
    return;
  }

  xSemaphoreTake(pricingQueueMutex, portMAX_DELAY);

  if (pendingCount >= PRICING_QUEUE_DEPTH)
  {
    //-- The ring is full: the oldest reading drops, the newest stays.
    pendingHead = (pendingHead + 1u) % PRICING_QUEUE_DEPTH;
    pendingCount--;
  }

  pendingReadings[(pendingHead + pendingCount) % PRICING_QUEUE_DEPTH] = *reading;
  pendingCount++;

  xSemaphoreGive(pricingQueueMutex);
  loggerStoreWake();
}

//-- --------------------------------------------------------------------------
//-- Store interface
//-- --------------------------------------------------------------------------

bool loggerTariffsPricingGetOpenBucket(loggerMeterRing_t ring, uint64_t key,
                                       loggerStorePeriodBucket* out)
{
  if ((out == NULL) || (ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) ||
      (pricingMutex == NULL))
  {
    return false;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  ensureAuxLoaded();
  restoreOpenBucket(ring);

  PricingRing* state = &pricingRings[ring];

  if (!state->openValid || (state->open.key != key))
  {
    xSemaphoreGive(pricingMutex);
    return false;
  }

  *out = state->open;

  //-- The open period's auxiliary record refreshed in RAM. The file write
  //-- waits for the period close (at most hourly), so a reboot inside an
  //-- open period resumes the coverage from its last closed state.
  auxUpdateOpen(ring, &state->open);

  xSemaphoreGive(pricingMutex);
  return true;
}

void loggerTariffsPricingConsumeOpenBucket(loggerMeterRing_t ring, uint64_t key,
                                           const loggerStorePeriodAmounts* written)
{
  if ((written == NULL) || (ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) ||
      (pricingMutex == NULL))
  {
    return;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  PricingRing* state = &pricingRings[ring];

  //-- Subtract rather than clear: amounts priced since the copy stay pending.
  if (state->openValid && (state->open.key == key))
  {
    state->open.amounts.importEuro -= written->importEuro;
    state->open.amounts.exportEuro -= written->exportEuro;
    state->open.amounts.gasEuro -= written->gasEuro;
  }

  //-- The snapshot put amounts into the row: the next synchronisation may not
  //-- keep the older baseline.
  state->amended = true;

  xSemaphoreGive(pricingMutex);
}

void loggerTariffsPricingDiscardOpenAmount(loggerMeterRing_t ring, uint64_t key,
                                           loggerStorePeriodAmountKind_t kind)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (pricingMutex == NULL))
  {
    return;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  PricingRing* state = &pricingRings[ring];

  if (state->openValid && (state->open.key == key))
  {
    switch (kind)
    {
    case LOGGER_STORE_AMOUNT_IMPORT:
      state->open.amounts.importEuro = 0.0;
      break;
    case LOGGER_STORE_AMOUNT_EXPORT:
      state->open.amounts.exportEuro = 0.0;
      break;
    case LOGGER_STORE_AMOUNT_GAS:
      state->open.amounts.gasEuro = 0.0;
      break;
    default:
      break;
    }
  }

  xSemaphoreGive(pricingMutex);
}

//-- --------------------------------------------------------------------------
//-- Lifecycle
//-- --------------------------------------------------------------------------

esp_err_t loggerTariffsPricingInit(void)
{
  if (pricingMutex == NULL)
  {
    pricingMutex = xSemaphoreCreateMutex();

    if (pricingMutex == NULL)
    {
      LOGGER_LOGE(tag, "pricing mutex could not be created, the rings price nothing");
      return ESP_ERR_NO_MEM;
    }
  }

  if (pricingQueueMutex == NULL)
  {
    pricingQueueMutex = xSemaphoreCreateMutex();

    if (pricingQueueMutex == NULL)
    {
      LOGGER_LOGE(tag, "pricing reading ring could not be created, readings stay unpriced");
      return ESP_ERR_NO_MEM;
    }
  }

  //-- The auxiliary layer's record array (PSRAM-preferred: 7.5 KiB of
  //-- internal RAM is too scarce for it next to the radio stacks). Without
  //-- it the layer stays off and the coverage metadata simply does not
  //-- appear.
  if (auxRecords == NULL)
  {
    auxRecords = (loggerPricingAuxRecord*)heap_caps_malloc(
        PRICING_AUX_MAX_RECORDS * sizeof *auxRecords, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (auxRecords == NULL)
    {
      auxRecords = (loggerPricingAuxRecord*)malloc(PRICING_AUX_MAX_RECORDS * sizeof *auxRecords);
    }

    if (auxRecords == NULL)
    {
      LOGGER_LOGW(tag, "auxiliary records could not be allocated; the coverage metadata stays off");
    }
  }

  return ESP_OK;
}