//-- Migration of the legacy price settings into the contract (issue #187,
//-- AT01). The fixture is the audit-only contract of a v1.5.6 device with the
//-- live settings it ran beside. Run from the repository root:
//--
//--   C=$PWD/components; T=$PWD/tests/host
//--   (cd $TMPDIR && cc -DTESTS=\"$T\" -I$T/stubs -I$C/logger_contract/include \
//--      -I$C/logger_store/include \
//--      -I$PWD/managed_components/mrwheel__ring_file_store/include \
//--      $T/test_contract_migration.c $C/logger_contract/logger_contract.c \
//--      $C/logger_contract/logger_contract_store.c \
//--      $C/logger_contract/logger_contract_migrate.c -lm -o test_contract_migration \
//--      && ./test_contract_migration)

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "logger_contract.h"
#include "logger_settings.h"

#define CONTRACT "energyContract.ini"
#define IMPORTED "energyContract.imported.ini"
#define BACKUP "premigration-settings.ini"

//-- ---- the settings and the volume ----

static loggerSettingsConfig live;
static bool migrated;

esp_err_t loggerSettingsLoad(loggerSettingsConfig* out)
{
  *out = live;
  return ESP_OK;
}

bool loggerSettingsPricingMigrated(void)
{
  return migrated;
}

esp_err_t loggerSettingsSetPricingMigrated(void)
{
  migrated = true;
  return ESP_OK;
}

const char* loggerStoreMountPoint(void)
{
  return ".";
}

//-- ---- tools ----

static void near(double value, double expected)
{
  if (!(fabs(value - expected) < 0.000001))
  {
    printf("got %.6f, expected %.6f\n", value, expected);
    abort();
  }
}

static int64_t at(int year, int month, int day, int hour, int minute)
{
  struct tm parts = {.tm_year = year - 1900,
                     .tm_mon = month - 1,
                     .tm_mday = day,
                     .tm_hour = hour,
                     .tm_min = minute,
                     .tm_isdst = -1};
  return (int64_t)mktime(&parts);
}

static size_t readFile(const char* path, char* out, size_t size)
{
  FILE* file = fopen(path, "rb");

  if (file == NULL)
  {
    return 0;
  }

  size_t length = fread(out, 1, size - 1, file);
  fclose(file);
  out[length] = '\0';
  return length;
}

static bool exists(const char* path)
{
  struct stat info;
  return stat(path, &info) == 0;
}

static char original[LOGGER_CONTRACT_FILE_MAX_BYTES];
static size_t originalLength;

static void writeContract(const char* text, size_t length)
{
  FILE* file = fopen(CONTRACT, "wb");
  assert((file != NULL) && (fwrite(text, 1, length, file) == length));
  fclose(file);
}

static void freshVolume(void)
{
  const char* files[] = {CONTRACT, IMPORTED, BACKUP, "energyContract.ini.bak",
                         "energyContract.original.ini"};

  for (size_t index = 0; index < 5; index++)
  {
    remove(files[index]);
  }

  rmdir(CONTRACT ".tmp");
  memset(&live, 0, sizeof live);
  migrated = false;
}

//-- The device's settings as its config.ini shows them.
static void deviceSettings(void)
{
  live.tariff1ImportPricePerKwh = 0.18469f;
  live.tariff2ImportPricePerKwh = 0.18416f;
  live.tariff1ExportPricePerKwh = 0.18469f;
  live.tariff2ExportPricePerKwh = 0.18469f;
  live.tariffGasPricePerM3 = 1.20591f;
  live.networkCostsPerMonthEuro = 75.0f;
}

static loggerContract model;
static loggerContract stored;

static loggerContractTerms termsAt(const loggerContract* contract, int64_t when)
{
  loggerContractTerms terms;
  loggerContractTermsAt(contract, when, &terms);
  return terms;
}

//-- The migrated document has a price everywhere (issue #189).
static void checkComplete(const loggerContract* contract)
{
  for (uint8_t index = 0; index < contract->revisionCount; index++)
  {
    assert(loggerContractRevisionLacks(contract, &contract->revisions[index]) == 0u);
  }
}

static void checkDeviceTerms(const loggerContract* contract, int64_t when)
{
  const double expected[LOGGER_CONTRACT_TERMS] = {0.18469, 0.18416, 0.18469,
                                                  0.18469, 1.20591, 75.0};
  loggerContractTerms terms = termsAt(contract, when);

  for (int index = 0; index < LOGGER_CONTRACT_TERMS; index++)
  {
    near(terms.value[index], expected[index]);
  }
}

static void loadStored(void)
{
  bool installed = false;
  loggerContractParseResult result;
  assert(loggerContractLoad(&stored, &installed, &result) == ESP_OK);
  assert(installed && result.ok);
}

//-- ---- scenarios ----

static void testDeviceFixture(void)
{
  static char text[LOGGER_CONTRACT_FILE_MAX_BYTES];
  const int64_t now = at(2026, 12, 30, 10, 31);
  freshVolume();
  deviceSettings();
  writeContract(original, originalLength);

  //-- What the audit document says: T2 differs and there is no fixed cost.
  loggerContractParseResult result;
  assert(loggerContractParse(original, originalLength, &stored, &result) == ESP_OK && result.ok);
  near(termsAt(&stored, now).value[1], 0.18469);
  assert(isnan(termsAt(&stored, now).value[5]));

  assert(loggerContractMigrate(0, &model) == LOGGER_CONTRACT_MIGRATE_WAIT);
  assert(!exists(IMPORTED) && !exists(BACKUP));

  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_COMMIT);
  checkDeviceTerms(&model, now);
  checkDeviceTerms(&model, at(2025, 1, 1, 0, 0));
  checkComplete(&model);
  loadStored();
  checkDeviceTerms(&stored, now);

  //-- The original stays byte for byte, the settings are copied aside.
  assert(readFile(IMPORTED, text, sizeof text) == originalLength);
  assert(memcmp(text, original, originalLength) == 0);
  assert(readFile(BACKUP, text, sizeof text) > 0);
  assert(strstr(text, "tariff2Delivered = 0.184160") != NULL);
  assert(strstr(text, "networkCostsPerMonth = 75.00000") != NULL);

  //-- A reboot before the marker was stored repeats it without loss.
  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_COMMIT);
  checkDeviceTerms(&model, now);
  assert(readFile(IMPORTED, text, sizeof text) == originalLength);
  assert(memcmp(text, original, originalLength) == 0);

  //-- Marked: nothing happens any more, also not after an old ini import.
  migrated = true;
  live.tariff1ImportPricePerKwh = 0.99f;
  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_NONE);
  loadStored();
  checkDeviceTerms(&stored, now);

  //-- Accepting installs the preserved document; dismissing only renames it.
  size_t length = 0;
  assert(loggerContractImportedRead(text, sizeof text, &length) && (length == originalLength));
  assert(loggerContractParse(text, length, &model, &result) == ESP_OK && result.ok);
  assert(loggerContractSave(&model) == ESP_OK);
  assert(loggerContractImportedResolve() == ESP_OK);
  assert(!exists(IMPORTED) && exists("energyContract.original.ini"));
  assert(!loggerContractImportedRead(text, sizeof text, &length));
  loadStored();
  near(termsAt(&stored, now).value[1], 0.18469);
  //-- The replaced document is the last-known-good copy.
  assert(exists("energyContract.ini.bak"));
}

//-- A write that fails leaves the old document and still prices with the
//-- live rates; the next attempt completes.
static void testFailure(void)
{
  static char text[LOGGER_CONTRACT_FILE_MAX_BYTES];
  const int64_t now = at(2026, 12, 30, 10, 31);
  freshVolume();
  deviceSettings();
  writeContract(original, originalLength);
  assert(mkdir(CONTRACT ".tmp", 0700) == 0);

  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_FAILED);
  assert(loggerContractMigrationFailed() && !migrated);
  checkDeviceTerms(&model, now);
  assert(readFile(CONTRACT, text, sizeof text) == originalLength);
  assert(memcmp(text, original, originalLength) == 0);

  assert(rmdir(CONTRACT ".tmp") == 0);
  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_COMMIT);
  assert(!loggerContractMigrationFailed());
  loadStored();
  checkDeviceTerms(&stored, now);
}

//-- No contract: five rates, the fee and the pending changes, grouped by
//-- instant, the repeated autumn hour included.
static void testSchedules(void)
{
  const int64_t now = at(2026, 6, 1, 12, 0);
  const int64_t due = at(2026, 5, 1, 0, 0);
  const int64_t january = at(2027, 1, 1, 0, 0);
  //-- 02:30 the second time, on standard time.
  const int64_t repeated = at(2026, 10, 25, 1, 0) + 5400 + 3600;
  freshVolume();
  deviceSettings();
  live.tariffSchedules[0] = (loggerTariffSchedule){0.30f, january};
  live.tariffSchedules[4] = (loggerTariffSchedule){1.50f, january};
  live.tariffSchedules[1] = (loggerTariffSchedule){0.20f, due};
  live.tariffSchedules[2] = (loggerTariffSchedule){-0.01f, repeated};

  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_COMMIT);
  assert(model.revisionCount == 4);
  checkComplete(&model);
  assert(!exists(IMPORTED));
  near(termsAt(&model, due - 60).value[1], 0.18416);
  near(termsAt(&model, now).value[1], 0.20);
  near(termsAt(&model, repeated - 60).value[2], 0.18469);
  near(termsAt(&model, repeated).value[2], -0.01);
  near(termsAt(&model, january - 60).value[0], 0.18469);
  near(termsAt(&model, january).value[0], 0.30);
  near(termsAt(&model, january).value[1], 0.20);
  near(termsAt(&model, january).value[4], 1.50);
  near(termsAt(&model, january).value[5], 75.0);

  //-- Repeated before the marker: the same document, nothing set aside.
  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_COMMIT);
  assert((model.revisionCount == 4) && !exists(IMPORTED));
}

static void testKeptAndEmpty(void)
{
  static char text[LOGGER_CONTRACT_FILE_MAX_BYTES];
  const int64_t now = at(2026, 12, 30, 10, 31);

  //-- A contract that bills what the settings bill stays untouched.
  freshVolume();
  deviceSettings();
  live.tariff2ImportPricePerKwh = 0.18469f;
  live.networkCostsPerMonthEuro = 0.0f;
  writeContract(original, originalLength);
  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_COMMIT);
  assert(readFile(CONTRACT, text, sizeof text) == originalLength);
  assert(memcmp(text, original, originalLength) == 0);
  assert(!exists(IMPORTED));

  //-- Nothing configured and no contract: no unknown price becomes zero, and
  //-- a later import of old settings can still migrate.
  freshVolume();
  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_NONE);
  assert(!exists(CONTRACT) && !migrated);

  //-- Nothing configured beside a contract: it is the operator's own.
  writeContract(original, originalLength);
  assert(loggerContractMigrate(now, &model) == LOGGER_CONTRACT_MIGRATE_NONE);
  assert(migrated && !exists(IMPORTED));
}

int main(void)
{
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
  tzset();
  originalLength = readFile(TESTS "/fixtures/energyContract_audit.ini", original, sizeof original);
  assert(originalLength > 0);

  char directory[] = "migrationXXXXXX";
  assert((mkdtemp(directory) != NULL) && (chdir(directory) == 0));

  testDeviceFixture();
  testFailure();
  testSchedules();
  testKeptAndEmpty();

  freshVolume();
  assert((chdir("..") == 0) && (rmdir(directory) == 0));
  puts("contract migration tests passed");
  return 0;
}
