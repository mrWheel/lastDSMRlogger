//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_pricing.c - single energy pricing path for the meter rings
//-- Date: 2026-12-12 · Build: 3
//-- One collector and pricing path for the meter rings (see logger_pricing.h
//-- for the design): every accepted telegram feeds the baselines through
//-- the receiver reading hook, each validated channel delta is calculated
//-- once and priced in slices that split at the local hour boundaries (the
//-- day and month boundaries travel with them). Every slice prices with
//-- the live prices of the Tariffs settings group - the operator ruling of
//-- 17-12-2026: the records carry the group's prices in both dynamic-
//-- tariff states, so neither an installed contract nor the dynamic
//-- tariff table overrides them - and fans out to the hour, day and month
//-- bucket at once, before retention can discard anything.
//-- at once, before retention can discard anything.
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
#define PRICING_MAX_SLICES_PER_FEED 64u

//-- --------------------------------------------------------------------------
//-- State
//-- --------------------------------------------------------------------------

//-- One cumulative channel's baseline: the counter value of the previous
//-- accepted reading and the measurement time it was taken at.
typedef struct
{
  bool haveBaseline;
  int64_t baseline;
  uint64_t baselineTimeUnix;
} PricingChannel;

static PricingChannel channelEdT1;
static PricingChannel channelEdT2;
static PricingChannel channelErT1;
static PricingChannel channelErT2;
static PricingChannel channelGas;

//-- Per ring: the newest period the engine has priced into. Its bucket
//-- amounts are only what the ring row does not hold yet; the store adds them
//-- at its snapshot and consumes them. Older periods have no bucket: their
//-- slices amend the stored row directly.
typedef struct
{
  bool openValid;
  bool auxRestored; //-- the auxiliary record was merged into the open bucket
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

//-- The recurring charge accruals of one whole-period ResolveCharges call
//-- (at most LOGGER_CONTRACT_CHARGES_MAX lines). Static under the pricing
//-- mutex: a task stack is too small for 16 accrual records.
static loggerContractChargeAccrual accrualScratch[LOGGER_CONTRACT_CHARGES_MAX];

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

static uint32_t auxChecksum(const loggerPricingAuxRecord* records, uint32_t count)
{
  const uint8_t* bytes = (const uint8_t*)records;
  uint32_t hash = 2166136261u;

  for (uint32_t index = 0u; index < (count * sizeof *records); index++)
  {
    hash ^= bytes[index];
    hash *= 16777619u;
  }

  return hash;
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

//-- The recurring charge accrual of one period: one whole-period
//-- ResolveCharges call (elapsed, calendar-day and complete-period
//-- proration all resolve correctly over a whole period; a per-slice query
//-- would multiply the day- and period-prorated charges by the slice
//-- count). toUnix below the clock floor means the period is closed and
//-- its end derives from the key; otherwise the query runs up to toUnix
//-- (the open period so far). The installed contract's currency rides out
//-- through outCurrency (empty when no contract is installed), and
//-- outContract tells whether a contract revision ran in the queried time.
static double chargeAccrualFor(loggerMeterRing_t ring, uint64_t key, uint64_t toUnix,
                               char* outCurrency, bool* outContract)
{
  if (outContract != NULL)
  {
    *outContract = false;
  }

  if (outCurrency != NULL)
  {
    outCurrency[0] = '\0';
  }

  uint64_t fromUnix = 0u;

  if (!periodStartFor(ring, key, &fromUnix))
  {
    return 0.0;
  }

  uint64_t endUnix = periodEndFor(ring, fromUnix);

  if ((toUnix >= PRICING_CLOCK_FLOOR) && (toUnix < endUnix))
  {
    endUnix = toUnix;
  }

  if (endUnix <= fromUnix)
  {
    return 0.0;
  }

  double accrual = 0.0;

  loggerContractLock();
  const loggerContract* contract = loggerContractActive();

  if (contract != NULL)
  {
    if ((outCurrency != NULL) && (contract->contractCurrency[0] != '\0'))
    {
      memcpy(outCurrency, contract->contractCurrency, 3);
      outCurrency[3] = '\0';
    }

    uint8_t count = loggerContractResolveCharges(contract, (int64_t)fromUnix, (int64_t)endUnix,
                                                 accrualScratch, LOGGER_CONTRACT_CHARGES_MAX);

    for (uint8_t index = 0; index < count; index++)
    {
      accrual += accrualScratch[index].amount;
    }

    if (outContract != NULL)
    {
      *outContract = loggerContractActiveRevisionAt(contract, (time_t)(endUnix - 1u)) != NULL;
    }
  }

  loggerContractUnlock();
  return accrual;
}

//-- Builds one period's auxiliary record from its bucket: coverage,
//-- watermarks, the estimated flag, the charge accrual over [start, toUnix)
//-- (toUnix below the clock floor: the closed period's whole length), the
//-- currency and the repeated-hour breakdown.
static void auxBuildRecord(loggerMeterRing_t ring, const loggerStorePeriodBucket* bucket,
                           uint64_t toUnix, loggerPricingAuxRecord* out)
{
  memset(out, 0, sizeof *out);
  out->ring = (uint8_t)ring;
  out->key = (uint32_t)bucket->key;
  out->coveredSec = (uint32_t)bucket->coveredSec;
  out->firstUnix = (uint32_t)bucket->firstUnix;
  out->lastUnix = (uint32_t)bucket->lastUnix;
  bool contract = false;
  out->chargeAccrualEuro =
      (float)chargeAccrualFor(ring, bucket->key, toUnix, out->currency, &contract);

  if (contract)
  {
    out->flags |= LOGGER_PRICING_AUX_CONTRACT;
  }

  uint64_t startUnix = 0u;

  if ((toUnix >= PRICING_CLOCK_FLOOR) && periodStartFor(ring, bucket->key, &startUnix) &&
      (toUnix < periodEndFor(ring, startUnix)))
  {
    out->flags |= LOGGER_PRICING_AUX_PARTIAL;
  }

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
  auxBuildRecord(ring, bucket, 0u, &record);
  auxUpsert(&record);
  auxSave();
}

//-- The open period's auxiliary record refreshed in RAM (the file write
//-- waits for the period close): the accrual re-computed over [start, now)
//-- and the coverage so far. A period the layer never saw gets its first
//-- record here.
static void auxUpdateOpen(loggerMeterRing_t ring, const loggerStorePeriodBucket* bucket,
                          uint64_t nowUnix)
{
  if ((auxRecords == NULL) || (bucket->key == 0u))
  {
    return;
  }

  loggerPricingAuxRecord record;
  auxBuildRecord(ring, bucket, nowUnix, &record);
  auxUpsert(&record);
}

//-- A period that ended while the logger was off still holds the accrual up
//-- to its last refresh: complete it. Without a contract for it the record
//-- waits.
static void auxFinaliseEnded(uint64_t nowUnix)
{
  for (uint32_t index = 0u; (auxRecords != NULL) && (index < auxCount); index++)
  {
    loggerPricingAuxRecord* record = &auxRecords[index];
    loggerMeterRing_t ring = (loggerMeterRing_t)record->ring;
    uint64_t startUnix = 0u;

    if (((record->flags & LOGGER_PRICING_AUX_PARTIAL) == 0u) ||
        !periodStartFor(ring, record->key, &startUnix) || (periodEndFor(ring, startUnix) > nowUnix))
    {
      continue;
    }

    char currency[4] = "";
    bool contract = false;
    double accrual = chargeAccrualFor(ring, record->key, 0u, currency, &contract);

    if (contract)
    {
      record->chargeAccrualEuro = (float)accrual;
      memcpy(record->currency, currency, sizeof record->currency);
      record->flags &= (uint8_t)~LOGGER_PRICING_AUX_PARTIAL;
      record->flags |= LOGGER_PRICING_AUX_CONTRACT;
      auxDirty = true;
    }
  }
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
  if ((amounts->importEuro == 0.0) && (amounts->exportEuro == 0.0) && (amounts->gasEuro == 0.0))
  {
    return;
  }

  esp_err_t result =
      storeLocked ? loggerStoreAmendPeriod(ring, key, amounts) : ESP_ERR_INVALID_STATE;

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
      //-- The finished period's auxiliary record: coverage, watermarks, the
      //-- whole-period charge accrual and the repeated-hour breakdown.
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
                            double gasMilliM3, bool estimated)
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
static void addPricedSlice(uint64_t fromUnix, uint64_t toUnix, double importEuro, double exportEuro,
                           double gasEuro, double importWh, double exportWh, double gasMilliM3,
                           bool estimated)
{
  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    uint64_t key = periodKeyFor(ring, fromUnix);

    if (key == 0u)
    {
      continue;
    }

    loggerStorePeriodBucket* bucket = bucketFor(ring, key);

    if (bucket != NULL)
    {
      accumulateSlice(ring, bucket, fromUnix, toUnix, importEuro, exportEuro, gasEuro, importWh,
                      exportWh, gasMilliM3, estimated);
      continue;
    }

    //-- A late slice (gas is priced at its M-Bus capture time): the row is
    //-- amended now, nothing is queued.
    loggerStorePeriodBucket late;
    memset(&late, 0, sizeof late);
    late.key = key;
    bucketMergeAux(ring, &late);
    accumulateSlice(ring, &late, fromUnix, toUnix, importEuro, exportEuro, gasEuro, importWh,
                    exportWh, gasMilliM3, estimated);

    const loggerStorePeriodAmounts delta = {
        .importEuro = importEuro, .exportEuro = exportEuro, .gasEuro = gasEuro};
    amendStoredPeriod(ring, key, &delta);

    if (auxRecords != NULL)
    {
      loggerPricingAuxRecord record;
      auxBuildRecord(ring, &late, 0u, &record);
      auxUpsert(&record);
      auxDirty = true;
    }
  }
}

//-- --------------------------------------------------------------------------
//-- Prices
//-- --------------------------------------------------------------------------

//-- The prices one feed prices with: the Tariffs-group live prices of the
//-- settings (the operator ruling of 17-12-2026 prices every record with
//-- them, issue #70).
typedef struct
{
  bool haveSettings;
  double rateT1Import;
  double rateT2Import;
  double rateT1Export;
  double rateT2Export;
  double rateGas;
} PriceSource;

static bool loadPriceSource(PriceSource* out)
{
  memset(out, 0, sizeof *out);

  loggerSettingsConfig settings;

  if (loggerSettingsLoad(&settings) != ESP_OK)
  {
    return false;
  }

  out->haveSettings = true;
  out->rateT1Import = (double)settings.tariff1ImportPricePerKwh;
  out->rateT2Import = (double)settings.tariff2ImportPricePerKwh;
  out->rateT1Export = (double)settings.tariff1ExportPricePerKwh;
  out->rateT2Export = (double)settings.tariff2ExportPricePerKwh;
  out->rateGas = (double)settings.tariffGasPricePerM3;
  return true;
}
//-- Values one slice of one gap: the slice's share of every channel delta
//-- (the spread inside the gap is unknown, so it follows the elapsed
//-- seconds). Every slice prices with the live prices of the Tariffs
//-- settings group - the operator ruling of 17-12-2026 (issue #70): the
//-- records carry the group's prices in both dynamic-tariff states, so
//-- neither an installed contract nor the dynamic tariff table overrides
//-- them. The fan-out lands the slice in the three buckets.
static void priceSlice(uint64_t fromUnix, uint64_t toUnix, double frac, double deltaEdT1Wh,
                       double deltaEdT2Wh, double deltaErT1Wh, double deltaErT2Wh,
                       double deltaGasMilliM3, const PriceSource* source, bool estimated)
{
  double importWh = (deltaEdT1Wh + deltaEdT2Wh) * frac;
  double exportWh = (deltaErT1Wh + deltaErT2Wh) * frac;
  double gasMilliM3 = deltaGasMilliM3 * frac;

  double importEuro = ((deltaEdT1Wh * frac) / 1000.0) * source->rateT1Import +
                      ((deltaEdT2Wh * frac) / 1000.0) * source->rateT2Import;
  double exportEuro = ((deltaErT1Wh * frac) / 1000.0) * source->rateT1Export +
                      ((deltaErT2Wh * frac) / 1000.0) * source->rateT2Export;
  double gasEuro = ((deltaGasMilliM3 * frac) / 1000.0) * source->rateGas;

  addPricedSlice(fromUnix, toUnix, importEuro, exportEuro, gasEuro, importWh, exportWh, gasMilliM3,
                 estimated);
}

//-- --------------------------------------------------------------------------
//-- The gap walk
//-- --------------------------------------------------------------------------

//-- Prices one validated channel delta over the gap it grew in: the gap
//-- splits at every local hour boundary (the day and month boundaries
//-- travel with them). Each slice prices with the Tariffs-group live
//-- prices and fans out to the three buckets, and a gap the slice bound
//-- cannot walk prices its remainder as one estimated slice. The energies
//-- stay whole: the split only decides each slice's share.
static void priceGap(uint64_t fromUnix, uint64_t toUnix, double deltaEdT1Wh, double deltaEdT2Wh,
                     double deltaErT1Wh, double deltaErT2Wh, double deltaGasMilliM3,
                     const PriceSource* source)
{
  if ((toUnix <= fromUnix) || (fromUnix < PRICING_CLOCK_FLOOR))
  {
    return;
  }

  uint64_t gapSec = toUnix - fromUnix;
  bool estimated = (gapSec > PRICING_ESTIMATED_GAP_SEC);
  uint32_t sliceCount = 0u;
  uint64_t cursor = fromUnix;

  while ((cursor < toUnix) && (sliceCount < PRICING_MAX_SLICES_PER_FEED))
  {
    uint64_t sliceEnd = toUnix;
    uint64_t hourBoundary = nextLocalHourBoundary(cursor);

    if ((hourBoundary > cursor) && (hourBoundary < sliceEnd))
    {
      sliceEnd = hourBoundary;
    }

    uint64_t sliceSec = sliceEnd - cursor;
    double frac = (double)sliceSec / (double)gapSec;

    priceSlice(cursor, sliceEnd, frac, deltaEdT1Wh, deltaEdT2Wh, deltaErT1Wh, deltaErT2Wh,
               deltaGasMilliM3, source, estimated);

    cursor = sliceEnd;
    sliceCount++;
  }

  //-- The slice bound was reached with gap left: the remainder prices as one
  //-- slice over its own elapsed share, flagged estimated (its exact spread
  //-- inside the remainder is unknown).
  if ((sliceCount >= PRICING_MAX_SLICES_PER_FEED) && (cursor < toUnix))
  {
    uint64_t sliceSec = toUnix - cursor;
    double frac = (double)sliceSec / (double)gapSec;

    priceSlice(cursor, toUnix, frac, deltaEdT1Wh, deltaEdT2Wh, deltaErT1Wh, deltaErT2Wh,
               deltaGasMilliM3, source, true);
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

//-- Validates one channel's counter move since the previous accepted
//-- reading: false when the telegram does not publish the channel, when the
//-- channel has no baseline yet (the first reading only seeds it), when the
//-- counter fell (a meter replacement) or when the jump is past the
//-- plausible cap for the gap's length — every refusal moves the baseline
//-- without pricing, so the energy of that move stays unpriced and the
//-- buckets show the coverage hole instead of a fabricated figure. On
//-- success the delta to price and the gap's start land in the outputs.
static bool channelDelta(PricingChannel* channel, bool hasReading, int64_t value, uint64_t timeUnix,
                         int64_t maxPerMinute, int64_t* outDelta, uint64_t* outFrom)
{
  *outDelta = 0;
  *outFrom = 0u;

  if (!hasReading)
  {
    return false;
  }

  if (!channel->haveBaseline)
  {
    channel->haveBaseline = true;
    channel->baseline = value;
    channel->baselineTimeUnix = timeUnix;
    return false;
  }

  int64_t delta = value - channel->baseline;
  uint64_t from = channel->baselineTimeUnix;
  uint64_t to = timeUnix;

  //-- The baseline time can be unusable (a reading without a measurement
  //-- time moved the baseline without a time): such a gap cannot be priced,
  //-- it only re-seeds the baseline.
  if (from < PRICING_CLOCK_FLOOR)
  {
    channel->baseline = value;
    channel->baselineTimeUnix = timeUnix;
    return false;
  }

  uint64_t gapSec = (to > from) ? (to - from) : 60u;

  channel->baseline = value;
  channel->baselineTimeUnix = timeUnix;

  if ((delta < 0) || (delta > (maxPerMinute * ((int64_t)(gapSec + 59u) / 60))))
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
//-- reason through the log), and no file keeps the legacy path entirely.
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
  loggerContractParseResult result;
  esp_err_t loadResult = loggerContractLoad(model, &installed, &result);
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

  contractLoadAttempted = true;
  loadAndInstallContract(hintUnix);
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

  PriceSource source;
  bool haveSource = loadPriceSource(&source);

  if (!reading->hasTime || (reading->timeUnix < PRICING_CLOCK_FLOOR))
  {
    //-- No usable measurement time: the baselines move to the new counter
    //-- values without pricing — the energy of that gap stays unpriced and
    //-- the buckets show the coverage hole.
    if (reading->hasEdT1)
    {
      channelEdT1.haveBaseline = true;
      channelEdT1.baseline = reading->edT1Wh;
      channelEdT1.baselineTimeUnix = 0u;
    }

    if (reading->hasEdT2)
    {
      channelEdT2.haveBaseline = true;
      channelEdT2.baseline = reading->edT2Wh;
      channelEdT2.baselineTimeUnix = 0u;
    }

    if (reading->hasErT1)
    {
      channelErT1.haveBaseline = true;
      channelErT1.baseline = reading->erT1Wh;
      channelErT1.baselineTimeUnix = 0u;
    }

    if (reading->hasErT2)
    {
      channelErT2.haveBaseline = true;
      channelErT2.baseline = reading->erT2Wh;
      channelErT2.baselineTimeUnix = 0u;
    }

    if (reading->hasGas)
    {
      channelGas.haveBaseline = true;
      channelGas.baseline = reading->gasMilliM3;
      channelGas.baselineTimeUnix = 0u;
    }

    finishReading();
    return;
  }

  auxFinaliseEnded(reading->timeUnix);

  int64_t deltaEdT1 = 0;
  int64_t deltaEdT2 = 0;
  int64_t deltaErT1 = 0;
  int64_t deltaErT2 = 0;
  int64_t deltaGas = 0;
  uint64_t fromEd = 0u;
  uint64_t fromGas = 0u;
  bool anyEd = false;
  bool anyGas = false;
  int64_t delta = 0;
  uint64_t from = 0u;

  if (channelDelta(&channelEdT1, reading->hasEdT1, reading->edT1Wh, reading->timeUnix,
                   PRICING_MAX_KWH_PER_MINUTE, &delta, &from))
  {
    deltaEdT1 = delta;
    anyEd = true;

    if ((fromEd == 0u) || (from < fromEd))
    {
      fromEd = from;
    }
  }

  if (channelDelta(&channelEdT2, reading->hasEdT2, reading->edT2Wh, reading->timeUnix,
                   PRICING_MAX_KWH_PER_MINUTE, &delta, &from))
  {
    deltaEdT2 = delta;
    anyEd = true;

    if ((fromEd == 0u) || (from < fromEd))
    {
      fromEd = from;
    }
  }

  if (channelDelta(&channelErT1, reading->hasErT1, reading->erT1Wh, reading->timeUnix,
                   PRICING_MAX_KWH_PER_MINUTE, &delta, &from))
  {
    deltaErT1 = delta;
    anyEd = true;

    if ((fromEd == 0u) || (from < fromEd))
    {
      fromEd = from;
    }
  }

  if (channelDelta(&channelErT2, reading->hasErT2, reading->erT2Wh, reading->timeUnix,
                   PRICING_MAX_KWH_PER_MINUTE, &delta, &from))
  {
    deltaErT2 = delta;
    anyEd = true;

    if ((fromEd == 0u) || (from < fromEd))
    {
      fromEd = from;
    }
  }

  //-- Gas carries its own measurement time (the M-Bus field timestamp):
  //-- its gap walks on the gas clock, the electricity on the frame time.
  uint64_t gasTime = reading->hasGasTime ? reading->gasTimeUnix : reading->timeUnix;

  if (channelDelta(&channelGas, reading->hasGas, reading->gasMilliM3, gasTime,
                   PRICING_MAX_M3_PER_MINUTE, &delta, &from))
  {
    deltaGas = delta;
    anyGas = true;
    fromGas = from;
  }

  if (haveSource && anyEd)
  {
    priceGap(fromEd, reading->timeUnix, (double)deltaEdT1, (double)deltaEdT2, (double)deltaErT1,
             (double)deltaErT2, 0.0, &source);
  }

  if (haveSource && anyGas)
  {
    priceGap(fromGas, gasTime, 0.0, 0.0, 0.0, 0.0, (double)deltaGas, &source);
  }

  finishReading();
}

//-- Prices every queued reading, on the calling (store) task, so the store
//-- hooks always see consistent state. Also the place a saved contract is
//-- swapped in and due scheduled tariff prices take over.
void loggerTariffsPricingDrain(void)
{
  if (pricingQueueMutex == NULL)
  {
    return;
  }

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
    reloadContractModel();
  }

  //-- Every scheduled tariff price change whose effective instant has arrived
  //-- takes over its live price here, so the engine values the next reading
  //-- with the new rate without the browser or a save being involved.
  (void)loggerSettingsApplyDueTariffSchedules();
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

  //-- The open period's auxiliary record refreshed in RAM: the accrual
  //-- re-computed over [start, now) and the coverage so far. The file write
  //-- waits for the period close (at most hourly), so a reboot inside an
  //-- open period resumes the coverage from its last closed state.
  auxUpdateOpen(ring, &state->open, (uint64_t)time(NULL));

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