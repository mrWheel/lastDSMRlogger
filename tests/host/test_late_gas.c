//-- Late gas (issue #132): the real pricing engine, row amendment and ring file
//-- store. Run from the repository root (managed_components must be present):
//--
//--   R=managed_components/mrwheel__ring_file_store; C=components
//--   cc -Itests/host/stubs -I$C/logger_store/include -I$C/logger_tariffs/include \
//--      -I$C/logger_contract/include -I$R/include -I$R/src tests/host/test_late_gas.c \
//--      $C/logger_store/logger_store_amend.c $R/src/*.c -lm -o /tmp/test_late_gas
//--   /tmp/test_late_gas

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
const loggerContract* loggerContractActive(void)
{
  return NULL;
}
uint8_t loggerContractResolveCharges(const loggerContract* contract, int64_t from, int64_t to,
                                     loggerContractChargeAccrual* out, uint8_t max)
{
  (void)contract, (void)from, (void)to, (void)out, (void)max;
  return 0;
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
  (void)contract, (void)when;
  return NULL;
}

//-- ---- the scenario ----

static const loggerStorePricingHooks hooks = {
    .getOpenPeriod = loggerTariffsPricingGetOpenBucket,
    .consumeOpenPeriod = loggerTariffsPricingConsumeOpenBucket,
    .discardOpenAmount = loggerTariffsPricingDiscardOpenAmount,
};

static void openRings(void)
{
  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    char path[32];
    snprintf(path, sizeof path, "ring%d.rfs", ring);
    remove(path);
    const ringFileConfig_t config = {.maxRecords = capacity[ring],
                                     .schemaId = schema[ring],
                                     .recordSize = sizeof(loggerMeterRecord),
                                     .persistMode = RING_FILE_PERSIST_BUFFERED};
    assert(ringFileCreate(path, &config, &handles[ring]) == ESP_OK);
  }
}

static void closeRings(void)
{
  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    ringFileClose(handles[ring]);
  }
}

static void restartLogger(void)
{
  memset(pricingRings, 0, sizeof pricingRings);
  channelEdT1.haveBaseline = false;
  channelGas.haveBaseline = false;
}

static void snapshot(uint64_t now)
{
  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    uint64_t key = periodKeyFor(ring, now);
    loggerMeterRecord record = {0};
    assert(loggerStoreUpsertOpenRow(handles[ring], &hooks, ring, key, (20u * modulus[ring]) + key,
                                    stampFor(ring, key), &record) == ESP_OK);
  }
}

static uint64_t localTime(int year, int month, int day, int hour)
{
  struct tm parts = {
      .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = day, .tm_hour = hour, .tm_isdst = -1};
  return (uint64_t)mktime(&parts);
}

//-- 10 Wh per minute, 1 litre of gas per minute captured every gasEvery seconds.
static void feed(uint64_t start, uint64_t from, uint64_t to, uint64_t gasEvery, bool snapshots)
{
  for (uint64_t now = from; now <= to; now += 60u)
  {
    uint64_t captured = now - ((now - start) % gasEvery);
    const loggerTelegramReading reading = {.hasTime = true,
                                           .timeUnix = now,
                                           .hasEdT1 = true,
                                           .edT1Wh = (int64_t)((now - start) / 6u),
                                           .hasGas = true,
                                           .gasMilliM3 = (int64_t)((captured - start) / 60u),
                                           .hasGasTime = true,
                                           .gasTimeUnix = captured};
    const int before = wakes;
    loggerTariffsPricingFeedReading(&reading);
    assert(wakes == before + 1);
    loggerTariffsPricingDrain();
    assert(lockDepth == 0);

    if (snapshots)
    {
      snapshot(now);
    }
  }
}

static void expectRow(loggerMeterRing_t ring, uint64_t when, double importEuro, double gasEuro)
{
  uint64_t key = periodKeyFor(ring, when);
  Row row;
  esp_err_t found = ringFileReadByKey(handles[ring], (20u * modulus[ring]) + key, &row);

  if (found != ESP_OK)
  {
    printf("ring %d has no row %llu (error %d)\n", (int)ring, (unsigned long long)key, found);
    exit(1);
  }

  if ((fabs(row.meter.tariffAmountImportEuro - importEuro) > 0.0005) ||
      (fabs(row.meter.tariffAmountGasEuro - gasEuro) > 0.0005))
  {
    printf("ring %d key %llu: import %.4f (want %.4f), gas %.4f (want %.4f)\n", (int)ring,
           (unsigned long long)key, row.meter.tariffAmountImportEuro, importEuro,
           row.meter.tariffAmountGasEuro, gasEuro);
    exit(1);
  }
}

#define HOUR_IMPORT 0.180
#define HOUR_GAS 0.072

int main(void)
{
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
  tzset();
  assert(loggerTariffsPricingInit() == ESP_OK);

  //-- Across hour, day, month and year, with 5-minute and hourly gas.
  const uint64_t start = localTime(2026, 12, 31, 22);
  const uint64_t gasIntervals[] = {300u, 3600u};

  for (int run = 0; run < 2; run++)
  {
    remove("pricing.aux");
    auxCount = 0u;
    restartLogger();
    openRings();
    feed(start, start, start + (4u * 3600u) + 60u, gasIntervals[run], true);

    for (uint64_t hour = 0; hour < 4u; hour++)
    {
      expectRow(LOGGER_RING_HOURS, start + (hour * 3600u), HOUR_IMPORT, HOUR_GAS);
    }

    expectRow(LOGGER_RING_DAYS, start, 2 * HOUR_IMPORT, 2 * HOUR_GAS);
    expectRow(LOGGER_RING_MONTHS, start, 2 * HOUR_IMPORT, 2 * HOUR_GAS);
    closeRings();
  }

  //-- A reboot inside a period continues the stored amounts.
  remove("pricing.aux");
  auxCount = 0u;
  restartLogger();
  openRings();
  feed(start, start, start + 1800u, 300u, true);
  restartLogger();
  feed(start, start + 1800u, start + 3900u, 300u, true);
  expectRow(LOGGER_RING_HOURS, start, HOUR_IMPORT, HOUR_GAS);

  //-- A late slice for a period without a row creates it at once, and further
  //-- late slices for the same key add to it.
  const uint64_t missing = start - (48u * 3600u);
  const loggerStorePeriodAmounts late = {.gasEuro = 0.25};

  for (int count = 1; count <= 2; count++)
  {
    assert(loggerStoreAmendLock());
    assert(loggerStoreAmendPeriod(LOGGER_RING_MONTHS, periodKeyFor(LOGGER_RING_MONTHS, missing) - 1,
                                  &late) == ESP_OK);
    loggerStoreAmendUnlock();
    expectRow(LOGGER_RING_MONTHS, localTime(2026, 11, 15, 0), 0.0, 0.25 * count);
  }

  //-- A replaced open amount drops the pending share only.
  feed(start, start + 3960u, start + 4200u, 300u, false);
  uint64_t hourKey = periodKeyFor(LOGGER_RING_HOURS, start + 4200u);
  loggerStorePeriodBucket bucket;
  loggerTariffsPricingDiscardOpenAmount(LOGGER_RING_HOURS, hourKey, LOGGER_STORE_AMOUNT_IMPORT);
  assert(loggerTariffsPricingGetOpenBucket(LOGGER_RING_HOURS, hourKey, &bucket));
  assert((bucket.amounts.importEuro == 0.0) && (bucket.amounts.gasEuro > 0.0));
  closeRings();

  //-- A long gap without snapshots skips no slice.
  remove("pricing.aux");
  auxCount = 0u;
  restartLogger();
  openRings();
  feed(start, start, start + 60u, 300u, true);
  feed(start, start + (30u * 3600u), start + (30u * 3600u) + 60u, 300u, true);

  for (uint64_t hour = 1; hour < 30u; hour++)
  {
    expectRow(LOGGER_RING_HOURS, start + (hour * 3600u), HOUR_IMPORT, HOUR_GAS);
  }

  closeRings();

  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    char path[32];
    snprintf(path, sizeof path, "ring%d.rfs", ring);
    remove(path);
  }

  remove("pricing.aux");
  puts("late gas tests passed");
  return 0;
}
