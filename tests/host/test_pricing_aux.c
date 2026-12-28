//-- Auxiliary billing records (issue #135): kept per ring, and completed when
//-- their period ended while the logger was off. Build like test_late_gas.c.

#include <assert.h>
#include <stdlib.h>

#include "../../components/logger_tariffs/logger_pricing.c"
#include "logger_store_amend.h"
#include "ring_file_store.h"

typedef struct
{
  ringFileKeyFields_t keys;
  loggerMeterRecord meter;
} Row;

static ringFileHandle_t* handles[LOGGER_RING_COUNT];
static const uint64_t modulus[LOGGER_RING_COUNT] = {100000000u, 1000000u, 10000u};
static const uint32_t capacity[LOGGER_RING_COUNT] = {73u, 47u, 37u};
static const char* schema[LOGGER_RING_COUNT] = {"YYMMDDhh", "YYMMDD", "YYMM"};
static int lockDepth;

//-- ---- the store side the engine calls ----

const char* loggerStoreMountPoint(void)
{
  return ".";
}

bool loggerStoreAmendLock(void)
{
  assert(lockDepth == 0);
  lockDepth++;
  return true;
}

static int wakes;

void loggerStoreWake(void)
{
  wakes++;
}

void loggerStoreAmendUnlock(void)
{
  lockDepth--;
}

static uint64_t stampFor(loggerMeterRing_t ring, uint64_t key)
{
  if (ring == LOGGER_RING_HOURS)
  {
    return (20000000000000ULL) + (key * 10000ULL);
  }

  if (ring == LOGGER_RING_DAYS)
  {
    return (20000000000000ULL) + (key * 1000000ULL);
  }

  return 20000000000000ULL + (key * 100000000ULL) + 1000000ULL;
}

esp_err_t loggerStoreAmendPeriod(loggerMeterRing_t ring, uint64_t key,
                                 const loggerStorePeriodAmounts* delta)
{
  assert(lockDepth == 1);
  const loggerMeterRecord empty = {0};
  return loggerStoreAmendRow(handles[ring], (20u * modulus[ring]) + key, stampFor(ring, key), delta,
                             &empty);
}

//-- ---- everything else the engine links against ----

esp_err_t loggerSettingsLoad(loggerSettingsConfig* out)
{
  memset(out, 0, sizeof *out);
  out->tariff1ImportPricePerKwh = 0.30f;
  out->tariffGasPricePerM3 = 1.20f;
  return ESP_OK;
}

int loggerSettingsApplyDueTariffSchedules(void)
{
  return 0;
}

void loggerContractLock(void)
{
}
void loggerContractUnlock(void)
{
}
static loggerContract* active;
const loggerContract* loggerContractActive(void)
{
  return active;
}
uint8_t loggerContractResolveCharges(const loggerContract* contract, int64_t from, int64_t to,
                                     loggerContractChargeAccrual* out, uint8_t max)
{
  //-- One euro per hour of the queried window.
  (void)contract, (void)max;
  out[0].amount = (double)(to - from) / 3600.0;
  return 1;
}
esp_err_t loggerContractLoad(loggerContract* contract, bool* installed,
                             loggerContractParseResult* result)
{
  (void)contract;
  memset(result, 0, sizeof *result);
  result->ok = true;
  *installed = false;
  return ESP_OK;
}
esp_err_t loggerContractInstall(const loggerContract* contract)
{
  (void)contract;
  return ESP_OK;
}
esp_err_t loggerContractLoadState(loggerContractState* state)
{
  memset(state, 0, sizeof *state);
  return ESP_OK;
}
esp_err_t loggerContractSaveState(const loggerContractState* state)
{
  (void)state;
  return ESP_OK;
}
const loggerContractRevision* loggerContractActiveRevisionAt(const loggerContract* contract,
                                                             time_t when)
{
  static loggerContractRevision revision;
  (void)when;
  return (contract != NULL) ? &revision : NULL;
}

static void add(loggerMeterRing_t ring, uint32_t key)
{
  const loggerPricingAuxRecord record = {.ring = (uint8_t)ring, .key = key};
  auxUpsert(&record);
}

static uint64_t localTime(int year, int month, int day, int hour)
{
  struct tm parts = {
      .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = day, .tm_hour = hour, .tm_isdst = -1};
  return (uint64_t)mktime(&parts);
}

int main(void)
{
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
  tzset();
  remove("pricing.aux");
  assert(loggerTariffsPricingInit() == ESP_OK);

  //-- Weeks of hour records leave the month and day records alone.
  add(LOGGER_RING_MONTHS, 2601);
  add(LOGGER_RING_DAYS, 260201);

  for (uint32_t hour = 0; hour < 500u; hour++)
  {
    add(LOGGER_RING_HOURS, 26010100u + hour);
  }

  assert(auxFind(LOGGER_RING_MONTHS, 2601) != NULL);
  assert(auxFind(LOGGER_RING_DAYS, 260201) != NULL);
  assert(auxRingCount(LOGGER_RING_HOURS) == PRICING_AUX_HOUR_RECORDS);
  assert(auxFind(LOGGER_RING_HOURS, 26010599u) != NULL);

  //-- A full array from before the limits still takes a month record.
  auxCount = PRICING_AUX_MAX_RECORDS;

  for (uint32_t index = 0; index < auxCount; index++)
  {
    auxRecords[index] = (loggerPricingAuxRecord){.ring = LOGGER_RING_HOURS, .key = index + 1u};
  }

  add(LOGGER_RING_MONTHS, 2602);
  assert((auxFind(LOGGER_RING_MONTHS, 2602) != NULL) && (auxCount == PRICING_AUX_MAX_RECORDS));
  assert(auxFind(LOGGER_RING_HOURS, 1) == NULL);

  //-- An open period's record is partial until the period has ended.
  loggerContract contract = {0};
  active = &contract;
  auxCount = 0u;
  const loggerStorePeriodBucket bucket = {.key = 260131};
  const uint64_t day = localTime(2026, 1, 31, 0);
  loggerPricingAuxRecord record;
  auxBuildRecord(LOGGER_RING_DAYS, &bucket, day + (12u * 3600u), &record);
  auxUpsert(&record);
  assert(record.chargeAccrualEuro == 12.0f);
  assert(record.flags == (LOGGER_PRICING_AUX_CONTRACT | LOGGER_PRICING_AUX_PARTIAL));
  auxFinaliseEnded(day + (13u * 3600u));
  assert(auxRecords[0].chargeAccrualEuro == 12.0f);
  auxFinaliseEnded(day + (25u * 3600u));
  assert(auxRecords[0].chargeAccrualEuro == 24.0f);
  assert(auxRecords[0].flags == LOGGER_PRICING_AUX_CONTRACT);

  //-- Without a contract the record carries no contract flag.
  active = NULL;
  auxBuildRecord(LOGGER_RING_DAYS, &bucket, 0u, &record);
  assert(record.flags == 0u);

  puts("pricing aux tests passed");
  return 0;
}
