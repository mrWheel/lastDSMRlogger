//-- Shared host harness of the pricing engine tests: the real engine, contract
//-- resolver, row amendment and ring file store around stubbed settings,
//-- tariff feed, contract file and clock.

#ifndef PRICING_HARNESS_H
#define PRICING_HARNESS_H

#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

//-- The engine's wall clock.
static time_t testNow = 1800000000;

static time_t testTime(time_t* out)
{
  if (out != NULL)
  {
    *out = testNow;
  }

  return testNow;
}

#define time(out) testTime(out)

//-- Not every test uses every tool.
#pragma GCC diagnostic ignored "-Wunused-function"

#ifndef PRICING_SOURCE
#define PRICING_SOURCE "../../components/logger_tariffs/logger_pricing.c"
#endif

#ifdef SABOTAGE_OLD
//-- The engine of step 1 still promoted tariff schedules.
static int loggerSettingsApplyDueTariffSchedules(void)
{
  return 0;
}
#endif

#include PRICING_SOURCE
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
static int wakes;
//-- The meter's newest gas counter, as a snapshot reads it.
static float testGasCounterM3;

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

void loggerStoreAmendUnlock(void)
{
  lockDepth--;
}

void loggerStoreWake(void)
{
  wakes++;
}

static uint64_t stampFor(loggerMeterRing_t ring, uint64_t key)
{
  if (ring == LOGGER_RING_HOURS)
  {
    return 20000000000000ULL + (key * 10000ULL);
  }

  if (ring == LOGGER_RING_DAYS)
  {
    return 20000000000000ULL + (key * 1000000ULL);
  }

  return 20000000000000ULL + (key * 100000000ULL) + 1000000ULL;
}

esp_err_t loggerStoreAmendPeriod(loggerMeterRing_t ring, uint64_t key,
                                 const loggerStorePeriodAmounts* delta)
{
  const loggerMeterRecord empty = {0};
  return loggerStoreAmendRow(handles[ring], (20u * modulus[ring]) + key, stampFor(ring, key), delta,
                             &empty);
}

esp_err_t loggerStoreReadPeriodFixedCosts(loggerMeterRing_t ring, uint64_t key, double* outEuro)
{
  Row row;

  if (ringFileReadByKey(handles[ring], (20u * modulus[ring]) + key, &row) != ESP_OK)
  {
    return ESP_ERR_NOT_FOUND;
  }

  *outEuro = row.meter.networkCostsEuro;
  return ESP_OK;
}

//-- ---- settings, tariff feed and contract file ----

static bool dynamicOn;

esp_err_t loggerSettingsLoad(loggerSettingsConfig* out)
{
  memset(out, 0, sizeof *out);
  //-- The retired live prices: nothing may price with them.
  out->tariff1ImportPricePerKwh = 0.99f;
  out->tariff2ImportPricePerKwh = 0.99f;
  out->tariff1ExportPricePerKwh = 0.99f;
  out->tariff2ExportPricePerKwh = 0.99f;
  out->tariffGasPricePerM3 = 9.99f;
  out->dynamicTariffsEnabled = dynamicOn;
  return ESP_OK;
}

//-- The migration itself is covered by test_contract_migration.c; here only
//-- its outcome is staged.
static loggerContractMigrateResult migrationResult = LOGGER_CONTRACT_MIGRATE_NONE;
static int migrationMarks;

loggerContractMigrateResult loggerContractMigrate(int64_t nowUnix, loggerContract* model)
{
  (void)nowUnix;
  model->revisionCount = 0;

  if (migrationResult != LOGGER_CONTRACT_MIGRATE_NONE)
  {
    bool installed = false;
    loggerContractParseResult result;
    assert(loggerContractLoad(model, &installed, &result) == ESP_OK);
  }

  return migrationResult;
}

esp_err_t loggerSettingsSetPricingMigrated(void)
{
  migrationMarks++;
  migrationResult = LOGGER_CONTRACT_MIGRATE_NONE;
  return ESP_OK;
}

void loggerEventsLog(const char* subsystem, const char* format, ...)
{
  (void)subsystem;
  (void)format;
}

//-- The month containing an instant; the billing terms are the resolver's.
void loggerContractTermsAt(const loggerContract* contract, int64_t instant,
                           loggerContractTerms* out)
{
  (void)contract;
  (void)instant;
  memset(out, 0, sizeof *out);
}

static loggerTariffInterval feedIntervals[8];
static size_t feedCount;
static const char* feedCurrency = "EUR";

const char* loggerTariffsCurrency(void)
{
  return feedCurrency;
}

esp_err_t loggerTariffsForEachRaw(time_t from, time_t to, loggerTariffIntervalVisitor visitor,
                                  void* userData)
{
  for (size_t index = 0; index < feedCount; index++)
  {
    if ((feedIntervals[index].endEpochS > from) && (feedIntervals[index].startEpochS < to) &&
        !visitor(&feedIntervals[index], userData))
    {
      break;
    }
  }

  return ESP_OK;
}

static char document[LOGGER_CONTRACT_FILE_MAX_BYTES];
static size_t documentLength;

static void add(const char* format, ...)
{
  va_list arguments;
  va_start(arguments, format);
  documentLength += (size_t)vsnprintf(document + documentLength, sizeof document - documentLength,
                                      format, arguments);
  va_end(arguments);
  assert(documentLength < sizeof document);
}

//-- One revision: register plans for import and export, one gas plan and, for
//-- a fee other than NAN, a monthly network charge.
static void addRevision(int n, const char* from, double t1, double t2, double out, double gas,
                        double fee)
{
  add("[Revision.R%d]\neffectiveFrom = %s\nimportPlan = I%d\nexportPlan = E%d\ngasPlan = G%d\n", n,
      from, n, n, n);

  if (!isnan(fee))
  {
    add("chargeIds = F%d\n[Charge.F%d]\ncategory = network\nchannel = import\nbasis = recurring\n"
        "amount = %.2f\nperiod = month\nproration = calendarDays\ntaxTreatment = gross\n",
        n, n, fee);
  }

  add("[Plan.I%d]\nchannel = import\npricingMode = register\nregisterIds = A%d,B%d\n", n, n, n);
  add("[Plan.E%d]\nchannel = export\npricingMode = register\nregisterIds = C%d,D%d\n", n, n, n);
  add("[Plan.G%d]\nchannel = gas\npricingMode = fixed\nrateId = g%d\ngasBillingUnit = m3\n", n, n);
  add("[Register.A%d]\nregisterId = 1-0:1.8.1\nrateId = a%d\n", n, n);
  add("[Register.B%d]\nregisterId = 1-0:1.8.2\nrateId = b%d\n", n, n);
  add("[Register.C%d]\nregisterId = 1-0:2.8.1\nrateId = c%d\n", n, n);
  add("[Register.D%d]\nregisterId = 1-0:2.8.2\nrateId = c%d\n", n, n);

  const char* ids = "abcg";
  const double values[4] = {t1, t2, out, gas};

  for (int index = 0; index < 4; index++)
  {
    add("[Rate.%c%d]\nunitRate = %.6f\nrateUnit = %s\npriceBasis = finalGross\n"
        "taxTreatment = gross\n",
        ids[index], n, values[index], (index == 3) ? "m3" : "kwh");
  }
}

static void newContract(void)
{
  documentLength = 0;
  document[0] = '\0';
  add("[Contract]\nschemaVersion = 1\n");
}

esp_err_t loggerContractLoad(loggerContract* contract, bool* installed,
                             loggerContractParseResult* result)
{
  memset(result, 0, sizeof *result);
  result->ok = true;
  *installed = false;

  if (documentLength == 0)
  {
    return ESP_OK;
  }

  assert(loggerContractParse(document, documentLength, contract, result) == ESP_OK);

  if (!result->ok)
  {
    puts(result->problem);
    abort();
  }

  *installed = true;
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

//-- ---- the scenario tools ----

static const loggerStorePricingHooks hooks = {
    .getOpenPeriod = loggerTariffsPricingGetOpenBucket,
    .consumeOpenPeriod = loggerTariffsPricingConsumeOpenBucket,
    .discardOpenAmount = loggerTariffsPricingDiscardOpenAmount,
#ifndef SABOTAGE_OLD
    .getOpenFixedCosts = loggerTariffsPricingGetOpenFixedCosts,
#endif
};

static uint64_t at(int year, int month, int day, int hour, int minute)
{
  struct tm parts = {.tm_year = year - 1900,
                     .tm_mon = month - 1,
                     .tm_mday = day,
                     .tm_hour = hour,
                     .tm_min = minute,
                     .tm_isdst = -1};
  return (uint64_t)mktime(&parts);
}

static void removeFiles(void)
{
  const char* files[] = {"ring0.rfs",   "ring1.rfs",   "ring2.rfs",
                         "pricing.aux", "fixed.state", "baseline.state"};

  for (int index = 0; index < 6; index++)
  {
    remove(files[index]);
  }
}

static void openRings(void)
{
  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    char path[32];
    snprintf(path, sizeof path, "ring%d.rfs", ring);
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
    if (handles[ring] != NULL)
    {
      ringFileClose(handles[ring]);
      handles[ring] = NULL;
    }
  }
}

//-- The engine's RAM is lost; the files stay.
static void restartLogger(void)
{
  memset(pricingRings, 0, sizeof pricingRings);
  channelEdT1.haveBaseline = false;
  channelEdT2.haveBaseline = false;
  channelErT1.haveBaseline = false;
  channelErT2.haveBaseline = false;
  channelGas.haveBaseline = false;
  auxCount = 0u;
  auxLoadAttempted = false;
  contractLoadAttempted = false;
#ifndef SABOTAGE_OLD
  memset(&fixedState, 0, sizeof fixedState);
  fixedActive = false;
  fixedDamaged = false;
  fixedLoadAttempted = false;
#ifndef SABOTAGE_NO_RESUME
  memset(&marks, 0, sizeof marks);
  memset(&resume, 0, sizeof resume);
  memset(resumePending, 0, sizeof resumePending);
  marksLoaded = false;
#endif
#endif
}

//-- An empty logger with the contract document as it stands.
static void freshLogger(void)
{
  closeRings();
  removeFiles();
  restartLogger();
  openRings();
  feedCount = 0;
  dynamicOn = false;
  feedCurrency = "EUR";
  //-- A logger without a document keeps no model only before the first install.
  loggerContract* model = calloc(1, sizeof *model);
  loggerContractParseResult result;
  bool installed = false;
  assert(loggerContractLoad(model, &installed, &result) == ESP_OK);

  if (installed)
  {
    assert(loggerContractInstall(model) == ESP_OK);
  }

  free(model);
}

static void drainAt(uint64_t now)
{
  testNow = (time_t)now;
  loggerTariffsPricingDrain();
  assert(lockDepth == 0);
}

static void snapshot(uint64_t now)
{
  testNow = (time_t)now;

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    uint64_t key = periodKeyFor(ring, now);
    loggerMeterRecord record = {.gasDeliveredM3 = testGasCounterM3};
    assert(loggerStoreUpsertOpenRow(handles[ring], &hooks, ring, key, (20u * modulus[ring]) + key,
                                    stampFor(ring, key), &record) == ESP_OK);
  }
}

static Row rowAt(loggerMeterRing_t ring, uint64_t when)
{
  uint64_t key = periodKeyFor(ring, when);
  Row row;

  if (ringFileReadByKey(handles[ring], (20u * modulus[ring]) + key, &row) != ESP_OK)
  {
    printf("ring %d has no row %llu\n", (int)ring, (unsigned long long)key);
    exit(1);
  }

  return row;
}

static void nearAt(double got, double want, int line)
{
  if (fabs(got - want) > 0.0005)
  {
    printf("line %d: got %.6f, want %.6f\n", line, got, want);
    exit(1);
  }
}

#define near(got, want) nearAt((got), (want), __LINE__)

static void setup(void)
{
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
  tzset();
  assert(loggerTariffsPricingInit() == ESP_OK);
}

#endif //-- PRICING_HARNESS_H
