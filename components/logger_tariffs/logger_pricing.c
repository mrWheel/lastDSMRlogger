//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_pricing.c - single energy pricing path for the meter rings
//-- Date: 2026-12-12 · Build: 3
//--
//-- One collector and pricing path for the meter rings (see logger_pricing.h
//-- for the design): every accepted telegram feeds the baselines through
//-- the receiver reading hook, each validated channel delta is calculated
//-- once and priced in slices that split at the local hour boundaries (the
//-- day and month boundaries travel with them) and, while the dynamic
//-- tariffs are on, at the boundaries of the tariff table intervals the gap
//-- crosses. Every priced slice fans out to the hour, day and month bucket
//-- at once, before retention can discard anything.
//--
//-- The engine runs on its own mutex: the pricing task prices the queued
//-- readings under it while the store hooks read the same state from the
//-- store task. The feed hook only enqueues, so the parserDSMR UART task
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

//-- The pricing task parks on the work semaphore between bursts, but a meter
//-- that never publishes would leave it parked forever; this idle timeout
//-- wakes it often enough to apply due scheduled tariff price changes even
//-- without a single reading.
#define PRICING_IDLE_CHECK_MS 30000u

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

//-- Per ring: the open bucket (the period accumulating now) and the most
//-- recently closed bucket (the period that just ended, waiting for the
//-- store to finalize the previous row with its final amounts).
typedef struct
{
  bool openValid;
  loggerStorePeriodBucket open;
  bool closedValid;
  loggerStorePeriodBucket closed;
  uint64_t seededKey; //-- the period key already seeded this session (0: none)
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
//-- the pricing mutex (the pricing task writes, the store and web tasks read).
#define PRICING_AUX_MAX_RECORDS 160u
#define PRICING_AUX_FILE_NAME "pricing.aux"
#define PRICING_AUX_FILE_TMP_NAME "pricing.aux.tmp"
#define PRICING_AUX_MAGIC "PAUX"
#define PRICING_AUX_VERSION 1u

//-- The recurring charge accruals of one whole-period ResolveCharges call
//-- (at most LOGGER_CONTRACT_CHARGES_MAX lines). Static under the pricing
//-- mutex: the pricing task stack is far too small for 16 accrual records.
static loggerContractChargeAccrual accrualScratch[LOGGER_CONTRACT_CHARGES_MAX];

static loggerPricingAuxRecord* auxRecords;
static uint32_t auxCount;
static bool auxLoadAttempted;

//-- The contract reload request (the web save/seed path raises it, the
//-- pricing worker answers it at the next reading-queue drain).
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
  unsigned year2 = (unsigned)(key / 1000000ULL);
  unsigned month = (unsigned)((key / 10000ULL) % 100ULL);
  unsigned day = 1u;
  unsigned hour = 0u;

  if ((ring == LOGGER_RING_HOURS) || (ring == LOGGER_RING_DAYS))
  {
    day = (unsigned)((key / 100ULL) % 100ULL);
  }

  if (ring == LOGGER_RING_HOURS)
  {
    hour = (unsigned)(key % 100ULL);
  }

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

//-- Collects the tariff interval boundaries (starts and ends) inside
//-- (from, limit) for nextPriceBoundary().
typedef struct
{
  uint64_t from;
  uint64_t limit;
  bool found;
  uint64_t boundary;
} BoundarySearch;

static bool collectBoundary(const loggerTariffInterval* interval, void* userData)
{
  BoundarySearch* search = (BoundarySearch*)userData;
  int64_t candidates[2] = {interval->startEpochS, interval->endEpochS};

  for (int index = 0; index < 2; index++)
  {
    int64_t candidate = candidates[index];

    if ((candidate > (int64_t)search->from) && (candidate < (int64_t)search->limit) &&
        (!search->found || (candidate < (int64_t)search->boundary)))
    {
      search->found = true;
      search->boundary = (uint64_t)candidate;
    }
  }

  return true;
}

//-- The first instant inside (from, limit) where the dynamic tariff table
//-- changes (an interval starts or ends): the point a slice must not cross
//-- without a split. False when the table holds no boundary inside the
//-- window (the slice then prices at the manual price or at the one
//-- interval standing over the whole gap).
static bool nextPriceBoundary(uint64_t from, uint64_t limit, uint64_t* outBoundary)
{
  if (limit <= from)
  {
    return false;
  }

  BoundarySearch search;
  search.from = from;
  search.limit = limit;
  search.found = false;
  search.boundary = 0u;

  if (loggerTariffsForEachRaw((time_t)from, (time_t)limit, collectBoundary, &search) != ESP_OK)
  {
    return false;
  }

  if (!search.found)
  {
    return false;
  }

  *outBoundary = search.boundary;
  return true;
}

//-- The first contract revision boundary inside (from, limit): the instant
//-- a slice must not cross, because the contract resolves at the slice's
//-- start and a revision change mid-slice would price the whole slice with
//-- the revision that stood at its start. False when no contract is
//-- installed or no revision starts inside the window.
static bool nextContractBoundary(uint64_t from, uint64_t limit, uint64_t* outBoundary)
{
  if (limit <= from)
  {
    return false;
  }

  loggerContractLock();
  const loggerContract* contract = loggerContractActive();
  bool found = false;
  uint64_t boundary = 0u;

  if (contract != NULL)
  {
    for (uint8_t index = 0; index < contract->revisionCount; index++)
    {
      const loggerContractRevision* revision = &contract->revisions[index];

      if (!revision->hasEffectiveFrom)
      {
        continue;
      }

      int64_t candidate = revision->effectiveFromUnix;

      if ((candidate > (int64_t)from) && (candidate < (int64_t)limit) &&
          (!found || ((uint64_t)candidate < boundary)))
      {
        found = true;
        boundary = (uint64_t)candidate;
      }
    }
  }

  loggerContractUnlock();

  if (!found)
  {
    return false;
  }

  *outBoundary = boundary;
  return true;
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

//-- Adds or replaces one period's record; a full array evicts its oldest
//-- record for the new one (the ring retention is shorter than the
//-- auxiliary horizon, so the oldest aux record outlives its ring row).
static void auxUpsert(const loggerPricingAuxRecord* record)
{
  loggerPricingAuxRecord* slot = auxFind(record->ring, record->key);

  if (slot != NULL)
  {
    *slot = *record;
    return;
  }

  if (auxCount >= PRICING_AUX_MAX_RECORDS)
  {
    memmove(&auxRecords[0], &auxRecords[1], (PRICING_AUX_MAX_RECORDS - 1u) * sizeof *auxRecords);
    auxCount = PRICING_AUX_MAX_RECORDS - 1u;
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
//-- through outCurrency (empty when no contract is installed).
static double chargeAccrualFor(loggerMeterRing_t ring, uint64_t key, uint64_t toUnix,
                               char* outCurrency)
{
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
  out->chargeAccrualEuro = (float)chargeAccrualFor(ring, bucket->key, toUnix, out->currency);

  if (bucket->estimated)
  {
    out->flags |= 1u;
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
      out->flags |= 2u;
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

//-- The open bucket of one ring for a period key: opened empty when the
//-- ring has none or its period advanced (the open bucket then becomes the
//-- closed one for the store, when it carried anything — an earlier closure
//-- the store has not drained yet is replaced).
static loggerStorePeriodBucket* bucketFor(PricingRing* ring, uint64_t key)
{
  if (!ring->openValid)
  {
    memset(&ring->open, 0, sizeof ring->open);
    ring->open.key = key;
    ring->openValid = true;
    return &ring->open;
  }

  if (ring->open.key == key)
  {
    return &ring->open;
  }

  bool carriedAnything = (ring->open.coveredSec > 0u) || (ring->open.amounts.importEuro != 0.0) ||
                         (ring->open.amounts.exportEuro != 0.0) ||
                         (ring->open.amounts.gasEuro != 0.0) || (ring->open.importWh != 0.0) ||
                         (ring->open.exportWh != 0.0) || (ring->open.gasMilliM3 != 0.0);

  if (carriedAnything)
  {
    ring->closed = ring->open;
    ring->closedValid = true;

    //-- The period that just ended writes its auxiliary record (coverage,
    //-- watermarks, the whole-period charge accrual, the currency and the
    //-- repeated-hour breakdown) and the file write makes it durable.
    auxClosePeriod((loggerMeterRing_t)(ring - pricingRings), &ring->closed);
  }

  memset(&ring->open, 0, sizeof ring->open);
  ring->open.key = key;
  ring->openValid = true;
  return &ring->open;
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
  uint64_t sliceSec = toUnix - fromUnix;

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    uint64_t key = periodKeyFor(ring, fromUnix);

    if (key == 0u)
    {
      continue;
    }

    loggerStorePeriodBucket* bucket = bucketFor(&pricingRings[ring], key);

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
}

//-- --------------------------------------------------------------------------
//-- Prices
//-- --------------------------------------------------------------------------

//-- The prices one feed prices with: the manual fallbacks always, the
//-- dynamic table switch as the mode selector - and while it is off the
//-- switch also retires an installed contract (issue #68).
typedef struct
{
  bool haveSettings;
  bool dynamic;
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
  out->dynamic = settings.dynamicTariffsEnabled;
  out->rateT1Import = (double)settings.tariff1ImportPricePerKwh;
  out->rateT2Import = (double)settings.tariff2ImportPricePerKwh;
  out->rateT1Export = (double)settings.tariff1ExportPricePerKwh;
  out->rateT2Export = (double)settings.tariff2ExportPricePerKwh;
  out->rateGas = (double)settings.tariffGasPricePerM3;
  return true;
}

//-- A contract rate per kWh (the MWh figure rides down; the gas billing
//-- unit keeps its own scale and prices through the billable units).
static double contractRatePerKwh(double rate, loggerContractUnit_t unit)
{
  return (unit == LOGGER_CONTRACT_UNIT_MWH) ? rate * 1000.0 : rate;
}

//-- The "this channel prices nothing yet" notice fires once per channel per
//-- boot: a revision without a plan of the channel, or a schedule plan whose
//-- missingPricePolicy keeps the price pending, leaves the amount at zero.
static bool pendingImportLogged;
static bool pendingExportLogged;
static bool pendingGasLogged;

//-- Values one slice of one gap: the slice's share of every channel delta
//-- (the spread inside the gap is unknown, so it follows the elapsed
//-- seconds). While Dynamic Tariffs is enabled an installed contract makes
//-- every channel resolve through the active revision's plan at the slice's
//-- start: register plans price per register (Import = dT1 × rateT1 + dT2 ×
//-- rateT2; the tariff indicator never prices a historical delta), fixed and
//-- schedule plans price with their one normalized rate, a dynamic plan
//-- hands the channel back to the tariff feed intervals (the one interval
//-- price of a direction applies to the whole delta of that direction,
//-- resolved at the slice's start; a slice the table does not cover keeps
//-- the manual tariff 1 price), and a channel the contract does not price
//-- stays at zero. With Dynamic Tariffs disabled the manual NVS prices price
//-- every channel whatever the contract holds, and without a contract the
//-- legacy NVS path stands unchanged (dynamic switch or per-register manual
//-- prices). The per-unit charges of a channel ride on top, and a
//-- fallback-priced slice flags estimated. The fan-out lands the slice in
//-- the three buckets.
static void priceSlice(uint64_t fromUnix, uint64_t toUnix, double frac, double deltaEdT1Wh,
                       double deltaEdT2Wh, double deltaErT1Wh, double deltaErT2Wh,
                       double deltaGasMilliM3, bool dynamic, const PriceSource* source,
                       bool estimated)
{
  double importWh = (deltaEdT1Wh + deltaEdT2Wh) * frac;
  double exportWh = (deltaErT1Wh + deltaErT2Wh) * frac;
  double gasMilliM3 = deltaGasMilliM3 * frac;
  double importEuro = 0.0;
  double exportEuro = 0.0;
  double gasEuro = 0.0;
  bool sliceEstimated = estimated;

  loggerContractLock();
  const loggerContract* contract = loggerContractActive();

  //-- The contract is authoritative only while the dynamic tariff switch
  //-- runs: with Dynamic Tariffs off the manual prices price every channel
  //-- (operator ruling 17-12-2026, issue #68), so an installed but stale
  //-- contract can never override freshly entered manual prices.
  if ((contract != NULL) && dynamic)
  {
    loggerContractResolvedChannel rates;
    loggerTariffInterval active;
    bool haveInterval = loggerTariffsActiveInterval((time_t)fromUnix, &active);

    if (loggerContractResolveChannel(contract, LOGGER_CONTRACT_CHANNEL_IMPORT, (int64_t)fromUnix,
                                     &rates))
    {
      if (rates.hasRegisterRate)
      {
        importEuro =
            ((deltaEdT1Wh * frac) / 1000.0) *
                contractRatePerKwh(rates.registerRate[0], rates.unit) +
            ((deltaEdT2Wh * frac) / 1000.0) * contractRatePerKwh(rates.registerRate[1], rates.unit);
      }
      else
      {
        importEuro = (importWh / 1000.0) * contractRatePerKwh(rates.ratePerUnit, rates.unit);
      }

      if (rates.hasUnitCharge)
      {
        importEuro += (importWh / 1000.0) * rates.unitChargeRate;
      }

      sliceEstimated = sliceEstimated || rates.estimated;
    }
    else if (rates.dynamic)
    {
      double priceImport = source->rateT1Import;

      if (haveInterval && active.hasImport)
      {
        priceImport = (double)active.importPricePerKwh;
      }

      importEuro = (importWh / 1000.0) * priceImport;
    }
    else if (!pendingImportLogged)
    {
      pendingImportLogged = true;
      LOGGER_LOGW(tag, "contract prices no import yet; import amounts stay zero");
    }

    if (loggerContractResolveChannel(contract, LOGGER_CONTRACT_CHANNEL_EXPORT, (int64_t)fromUnix,
                                     &rates))
    {
      if (rates.hasRegisterRate)
      {
        exportEuro =
            ((deltaErT1Wh * frac) / 1000.0) *
                contractRatePerKwh(rates.registerRate[2], rates.unit) +
            ((deltaErT2Wh * frac) / 1000.0) * contractRatePerKwh(rates.registerRate[3], rates.unit);
      }
      else
      {
        exportEuro = (exportWh / 1000.0) * contractRatePerKwh(rates.ratePerUnit, rates.unit);
      }

      if (rates.hasUnitCharge)
      {
        exportEuro += (exportWh / 1000.0) * rates.unitChargeRate;
      }

      sliceEstimated = sliceEstimated || rates.estimated;
    }
    else if (rates.dynamic)
    {
      double priceExport = source->rateT1Export;

      if (haveInterval && active.hasExport)
      {
        priceExport = (double)active.exportPricePerKwh;
      }

      exportEuro = (exportWh / 1000.0) * priceExport;
    }
    else if (!pendingExportLogged)
    {
      pendingExportLogged = true;
      LOGGER_LOGW(tag, "contract prices no export yet; export amounts stay zero");
    }

    if (loggerContractResolveChannel(contract, LOGGER_CONTRACT_CHANNEL_GAS, (int64_t)fromUnix,
                                     &rates))
    {
      //-- The corrected volume in billing units (m3 times the correction
      //-- factor times the energy per corrected m3), priced per billing unit.
      double billableUnits =
          (gasMilliM3 / 1000.0) * rates.gasCorrectionFactor * rates.gasEnergyPerUnit;
      gasEuro = billableUnits * rates.ratePerUnit;

      if (rates.hasUnitCharge)
      {
        gasEuro += billableUnits * rates.unitChargeRate;
      }

      sliceEstimated = sliceEstimated || rates.estimated;
    }
    else if (rates.dynamic)
    {
      double priceGas = source->rateGas;

      if (haveInterval && active.hasGas)
      {
        priceGas = (double)active.gasPricePerM3;
      }

      gasEuro = (gasMilliM3 / 1000.0) * priceGas;
    }
    else if (!pendingGasLogged)
    {
      pendingGasLogged = true;
      LOGGER_LOGW(tag, "contract prices no gas yet; gas amounts stay zero");
    }
  }
  else if (dynamic)
  {
    loggerTariffInterval active;
    double priceImport = source->rateT1Import;
    double priceExport = source->rateT1Export;
    double priceGas = source->rateGas;

    if (loggerTariffsActiveInterval((time_t)fromUnix, &active))
    {
      if (active.hasImport)
      {
        priceImport = (double)active.importPricePerKwh;
      }

      if (active.hasExport)
      {
        priceExport = (double)active.exportPricePerKwh;
      }

      if (active.hasGas)
      {
        priceGas = (double)active.gasPricePerM3;
      }
    }

    importEuro = (importWh / 1000.0) * priceImport;
    exportEuro = (exportWh / 1000.0) * priceExport;
    gasEuro = (gasMilliM3 / 1000.0) * priceGas;
  }
  else
  {
    importEuro = ((deltaEdT1Wh * frac) / 1000.0) * source->rateT1Import +
                 ((deltaEdT2Wh * frac) / 1000.0) * source->rateT2Import;
    exportEuro = ((deltaErT1Wh * frac) / 1000.0) * source->rateT1Export +
                 ((deltaErT2Wh * frac) / 1000.0) * source->rateT2Export;
    gasEuro = ((deltaGasMilliM3 * frac) / 1000.0) * source->rateGas;
  }

  loggerContractUnlock();

  addPricedSlice(fromUnix, toUnix, importEuro, exportEuro, gasEuro, importWh, exportWh, gasMilliM3,
                 sliceEstimated);
}

//-- --------------------------------------------------------------------------
//-- The gap walk
//-- --------------------------------------------------------------------------

//-- Prices one validated channel delta over the gap it grew in: the gap
//-- splits at every local hour boundary, at every contract revision
//-- boundary it crosses (the contract resolves at the slice's start, so a
//-- slice must never span a revision change) and (dynamic mode) at every
//-- tariff table interval boundary it crosses. Each slice fans out to the
//-- three buckets, and a gap the slice bound cannot walk prices its
//-- remainder as one estimated slice. The energies stay whole: the split
//-- only decides which price values each slice's share.
static void priceGap(uint64_t fromUnix, uint64_t toUnix, double deltaEdT1Wh, double deltaEdT2Wh,
                     double deltaErT1Wh, double deltaErT2Wh, double deltaGasMilliM3, bool dynamic,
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

    //-- A revision boundary inside the slice: the contract resolves at the
    //-- slice's start, so the slice ends where the new revision takes over.
    uint64_t revisionBoundary = 0u;

    if (nextContractBoundary(cursor, sliceEnd, &revisionBoundary))
    {
      sliceEnd = revisionBoundary;
    }

    if (dynamic)
    {
      uint64_t priceBoundary = 0u;

      if (nextPriceBoundary(cursor, sliceEnd, &priceBoundary))
      {
        sliceEnd = priceBoundary;
      }
    }

    uint64_t sliceSec = sliceEnd - cursor;
    double frac = (double)sliceSec / (double)gapSec;

    priceSlice(cursor, sliceEnd, frac, deltaEdT1Wh, deltaEdT2Wh, deltaErT1Wh, deltaErT2Wh,
               deltaGasMilliM3, dynamic, source, estimated);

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
               deltaGasMilliM3, dynamic, source, true);
  }
}

//-- --------------------------------------------------------------------------
//-- Reading feed (the receiver hook)
//-- --------------------------------------------------------------------------

//-- The receiver hook runs in the parserDSMR UART task, whose 4 KB stack
//-- must stay as light as reception needs it: the hook only copies the
//-- reading into this small ring and signals the pricing task, which runs
//-- the whole pricing path on its own task. The ring keeps the newest
//-- readings; when it overflows, the oldest drops (its energy stays
//-- unpriced and the buckets show the coverage hole — nothing is invented).
#define PRICING_QUEUE_DEPTH 16u

//-- The pricing task: below the store and the receiver, above the idle
//-- tasks. The stack stays modest — the heavy lifting (the settings load
//-- and the calendar walks) moved off the parserDSMR UART task into here.
#define PRICING_TASK_STACK_BYTES 4096u
#define PRICING_TASK_PRIORITY 2u

static loggerTelegramReading pendingReadings[PRICING_QUEUE_DEPTH];
static uint32_t pendingHead;
static uint32_t pendingCount;
static SemaphoreHandle_t pricingQueueMutex;
static SemaphoreHandle_t pricingWorkSem;
static TaskHandle_t pricingTaskHandle;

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

//-- The full pricing path for one reading: the validated channel deltas,
//-- the slice walk and the bucket fan-out. Runs on the pricing task under
//-- the pricing mutex (the store hooks read the same state).
static void processReading(const loggerTelegramReading* reading)
{
  if ((reading == NULL) || (pricingMutex == NULL))
  {
    return;
  }

  tryLoadContract(reading->hasTime ? (int64_t)reading->timeUnix : 0);

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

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

    xSemaphoreGive(pricingMutex);
    return;
  }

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
             (double)deltaErT2, 0.0, source.dynamic, &source);
  }

  if (haveSource && anyGas)
  {
    priceGap(fromGas, gasTime, 0.0, 0.0, 0.0, 0.0, (double)deltaGas, source.dynamic, &source);
  }

  xSemaphoreGive(pricingMutex);
}

//-- Drains the reading ring on its own task: every queued reading runs the
//-- full pricing path under the pricing mutex, so the store hooks always
//-- see consistent state. The task parks on the work semaphore between
//-- bursts; a dropped-overload reading never wakes it twice. The park carries
//-- an idle timeout so a meter that never publishes still wakes the task
//-- often enough to apply due scheduled tariff price changes.
static void pricingTask(void* argument)
{
  (void)argument;

  for (;;)
  {
    //-- Wait for the next reading burst; the idle timeout keeps the task
    //-- alive without readings so due tariff schedules still get applied.
    (void)xSemaphoreTake(pricingWorkSem, pdMS_TO_TICKS(PRICING_IDLE_CHECK_MS));

    for (;;)
    {
      loggerTelegramReading reading;

      xSemaphoreTake(pricingQueueMutex, portMAX_DELAY);

      if (pendingCount == 0u)
      {
        xSemaphoreGive(pricingQueueMutex);

        //-- The queue has drained: a pending contract reload (raised by the
        //-- web save/seed path) swaps the model in here, so every reading
        //-- queued before the save was priced against the model it arrived
        //-- under. A reading that arrives during the reload waits on the
        //-- work semaphore and prices against the new model.
        if (contractReloadRequested)
        {
          contractReloadRequested = false;
          reloadContractModel();
        }

        break;
      }

      reading = pendingReadings[pendingHead];
      pendingHead = (pendingHead + 1u) % PRICING_QUEUE_DEPTH;
      pendingCount--;

      xSemaphoreGive(pricingQueueMutex);

      processReading(&reading);
    }

    //-- The burst has drained (or the idle timeout expired): every scheduled
    //-- tariff price change whose effective instant has arrived takes over
    //-- its live price here, so the pricing engine — which only ever reads
    //-- the live prices — values the next reading with the new rate without
    //-- the browser or a save being involved.
    (void)loggerSettingsApplyDueTariffSchedules();
  }
}

void loggerTariffsPricingFeedReading(const loggerTelegramReading* reading)
{
  if ((reading == NULL) || (pricingQueueMutex == NULL) || (pricingWorkSem == NULL))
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
  xSemaphoreGive(pricingWorkSem);
}

//-- --------------------------------------------------------------------------
//-- Store interface
//-- --------------------------------------------------------------------------

void loggerTariffsPricingSeedBucket(loggerMeterRing_t ring, uint64_t key,
                                    const loggerStorePeriodAmounts* stored)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (pricingMutex == NULL))
  {
    return;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  ensureAuxLoaded();

  PricingRing* state = &pricingRings[ring];

  //-- A bucket this session already seeded ignores the call: the store seeds
  //-- every period key once, and a second seed would double the amounts.
  if (state->seededKey == key)
  {
    xSemaphoreGive(pricingMutex);
    return;
  }

  state->seededKey = key;

  loggerStorePeriodBucket* bucket = bucketFor(state, key);

  if (stored != NULL)
  {
    bucket->amounts.importEuro += stored->importEuro;
    bucket->amounts.exportEuro += stored->exportEuro;
    bucket->amounts.gasEuro += stored->gasEuro;
  }

  //-- The auxiliary record of this period (when the layer holds one): the
  //-- coverage, the watermarks, the estimated flag and the repeated-hour
  //-- breakdown continue where the last file write left them. The amounts
  //-- already continue from the stored row the store seeded with; the
  //-- coverage is best-effort across a reboot inside an open period (it
  //-- trails at most one period close behind the money).
  loggerPricingAuxRecord* auxSlot = auxFind(ring, key);

  if (auxSlot != NULL)
  {
    bucket->coveredSec = auxSlot->coveredSec;
    bucket->firstUnix = auxSlot->firstUnix;
    bucket->lastUnix = auxSlot->lastUnix;
    bucket->estimated = (auxSlot->flags & 1u) != 0u;

    if (ring == LOGGER_RING_HOURS)
    {
      bucket->firstUtcHourUnix =
          (auxSlot->firstUnix != 0u) ? (auxSlot->firstUnix - (auxSlot->firstUnix % 3600u)) : 0u;
      bucket->dupSecondStartUnix = auxSlot->dupSecondStartUnix;
      bucket->dupSecondCoveredSec = auxSlot->dupSecondCoveredSec;
      bucket->dupSecondImportEuro = auxSlot->dupSecondImportEuro;
      bucket->dupSecondExportEuro = auxSlot->dupSecondExportEuro;
      bucket->dupSecondGasEuro = auxSlot->dupSecondGasEuro;
    }
  }

  xSemaphoreGive(pricingMutex);
}

bool loggerTariffsPricingTakeClosedBucket(loggerMeterRing_t ring, loggerStorePeriodBucket* out)
{
  if ((out == NULL) || (ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) ||
      (pricingMutex == NULL))
  {
    return false;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  PricingRing* state = &pricingRings[ring];

  if (!state->closedValid)
  {
    xSemaphoreGive(pricingMutex);
    return false;
  }

  *out = state->closed;
  state->closedValid = false;

  xSemaphoreGive(pricingMutex);
  return true;
}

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

bool loggerTariffsPricingSetOpenBucketAmount(loggerMeterRing_t ring, uint64_t key,
                                             loggerStorePeriodAmountKind_t kind, double euro)
{
  if ((ring < LOGGER_RING_HOURS) || (ring >= LOGGER_RING_COUNT) || (pricingMutex == NULL) ||
      (kind < LOGGER_STORE_AMOUNT_IMPORT) || (kind >= LOGGER_STORE_AMOUNT_COUNT) || !isfinite(euro))
  {
    return false;
  }

  xSemaphoreTake(pricingMutex, portMAX_DELAY);

  PricingRing* state = &pricingRings[ring];

  //-- The bucket of the period named by key: opened empty when the ring has
  //-- none, and the previous period handed to the store as the closed one
  //-- when it carried anything (the same hand-over a priced slice causes).
  loggerStorePeriodBucket* bucket = bucketFor(state, key);

  switch (kind)
  {
  case LOGGER_STORE_AMOUNT_IMPORT:
    bucket->amounts.importEuro = euro;
    break;
  case LOGGER_STORE_AMOUNT_EXPORT:
    bucket->amounts.exportEuro = euro;
    break;
  default:
    bucket->amounts.gasEuro = euro;
    break;
  }

  xSemaphoreGive(pricingMutex);
  return true;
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

  if ((pricingQueueMutex == NULL) && (pricingWorkSem == NULL))
  {
    pricingQueueMutex = xSemaphoreCreateMutex();
    pricingWorkSem = xSemaphoreCreateBinary();

    if ((pricingQueueMutex == NULL) || (pricingWorkSem == NULL))
    {
      LOGGER_LOGE(tag, "pricing reading ring could not be created, readings stay unpriced");
      return ESP_ERR_NO_MEM;
    }
  }

  if (pricingTaskHandle == NULL)
  {
    BaseType_t created = xTaskCreate(pricingTask, "pricing", PRICING_TASK_STACK_BYTES, NULL,
                                     PRICING_TASK_PRIORITY, &pricingTaskHandle);

    if (created != pdPASS)
    {
      LOGGER_LOGE(tag, "pricing task could not be created, readings stay unpriced");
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