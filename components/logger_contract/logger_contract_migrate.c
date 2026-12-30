//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_contract_migrate.c - legacy price settings to contract
//-- Date: 2026-12-30 · Build: 1
//--
//-- The one-time, non-destructive migration of issue #187, section 9. The
//-- legacy NVS values are never changed; the contract file is replaced only
//-- after it and the settings have been copied aside, and the replacement is
//-- read back before the caller records the migration. Every step can be
//-- repeated after an interrupted boot.
//-- ==========================================================================

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"

#include "logger_contract.h"
#include "logger_control.h"
#include "logger_settings.h"
#include "logger_store.h"

static const char* tag = "loggerContract";

#define MIGRATE_CLOCK_FLOOR 1600000000LL

#define FILE_CONTRACT "energyContract.ini"
#define FILE_IMPORTED "energyContract.imported.ini"
#define FILE_ORIGINAL "energyContract.original.ini"
#define FILE_SETTINGS "premigration-settings.ini"

static bool migrationFailed;

static void volumePath(char* out, size_t outSize, const char* name)
{
  const char* mount = loggerStoreMountPoint();
  snprintf(out, outSize, "%s/%s", (mount != NULL) ? mount : ".", name);
}

//-- The LittleFS VFS has no access().
static bool volumeHas(const char* name)
{
  char path[176];
  struct stat info;
  volumePath(path, sizeof path, name);
  return stat(path, &info) == 0;
}

static void* largeAllocate(size_t size)
{
  void* memory = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return (memory != NULL) ? memory : malloc(size);
}

//-- --------------------------------------------------------------------------
//-- Effective terms
//-- --------------------------------------------------------------------------

void loggerContractTermsAt(const loggerContract* contract, int64_t instantUnix,
                           loggerContractTerms* out)
{
  for (int index = 0; index < LOGGER_CONTRACT_TERMS; index++)
  {
    out->value[index] = (double)NAN;
  }

  if (contract == NULL)
  {
    return;
  }

  loggerContractPrices prices;
  loggerContractResolvePrices(contract, instantUnix, false, NULL, &prices);

  static const loggerContractChannel_t channels[5] = {
      LOGGER_CONTRACT_CHANNEL_IMPORT, LOGGER_CONTRACT_CHANNEL_IMPORT,
      LOGGER_CONTRACT_CHANNEL_EXPORT, LOGGER_CONTRACT_CHANNEL_EXPORT, LOGGER_CONTRACT_CHANNEL_GAS};

  for (int index = 0; index < 5; index++)
  {
    const loggerContractChannelPrice* channel = &prices.channel[channels[index]];
    int slot = ((index == 1) || (index == 3)) ? 1 : 0;

    if (channel->source[slot] != LOGGER_CONTRACT_PRICE_UNAVAILABLE)
    {
      out->value[index] = channel->price[slot];
    }
  }

  time_t instant = (time_t)instantUnix;
  struct tm month;
  localtime_r(&instant, &month);
  month.tm_mday = 1;
  month.tm_hour = 0;
  month.tm_min = 0;
  month.tm_sec = 0;
  month.tm_isdst = -1;
  struct tm next = month;
  next.tm_mon += 1;

  loggerContractFixedCosts costs;
  loggerContractResolveFixedCosts(contract, (int64_t)mktime(&month), (int64_t)mktime(&next),
                                  &costs);

  if (costs.configured)
  {
    out->value[5] = costs.amount;
  }
}

//-- Equal billing at one instant. A missing and a zero fixed amount bill alike.
static bool sameTermsAt(const loggerContract* first, const loggerContract* second, int64_t instant)
{
  loggerContractTerms a;
  loggerContractTerms b;
  loggerContractTermsAt(first, instant, &a);
  loggerContractTermsAt(second, instant, &b);

  for (int index = 0; index < LOGGER_CONTRACT_TERMS; index++)
  {
    double x = a.value[index];
    double y = b.value[index];

    if (index == 5)
    {
      x = isnan(x) ? 0.0 : x;
      y = isnan(y) ? 0.0 : y;
    }

    if ((isnan(x) != isnan(y)) || (!isnan(x) && (fabs(x - y) > 0.000001)))
    {
      return false;
    }
  }

  return true;
}

//-- True when the existing document bills what the live settings bill, now and
//-- from every later start of either, and schedules nothing of its own.
static bool agrees(const loggerContract* existing, const loggerContract* migrated, int64_t now)
{
  if (!sameTermsAt(existing, migrated, now))
  {
    return false;
  }

  for (uint8_t index = 0; index < migrated->revisionCount; index++)
  {
    const loggerContractRevision* revision = &migrated->revisions[index];

    if (revision->hasEffectiveFrom && (revision->effectiveFromUnix > now) &&
        !sameTermsAt(existing, migrated, revision->effectiveFromUnix))
    {
      return false;
    }
  }

  for (uint8_t index = 0; index < existing->revisionCount; index++)
  {
    const loggerContractRevision* revision = &existing->revisions[index];

    if (!revision->hasEffectiveFrom || (revision->effectiveFromUnix <= now))
    {
      continue;
    }

    bool known = false;

    for (uint8_t other = 0; other < migrated->revisionCount; other++)
    {
      known =
          known || (migrated->revisions[other].hasEffectiveFrom &&
                    (migrated->revisions[other].effectiveFromUnix == revision->effectiveFromUnix));
    }

    if (!known || !sameTermsAt(existing, migrated, revision->effectiveFromUnix))
    {
      return false;
    }
  }

  return true;
}

//-- --------------------------------------------------------------------------
//-- The document of the live settings
//-- --------------------------------------------------------------------------

typedef struct
{
  char* text;
  size_t size;
  size_t length;
} Document;

static void add(Document* document, const char* format, ...)
{
  va_list arguments;
  va_start(arguments, format);

  if (document->length < document->size)
  {
    document->length += (size_t)vsnprintf(document->text + document->length,
                                          document->size - document->length, format, arguments);
  }

  va_end(arguments);
}

//-- The five live prices in the order of the settings' schedule slots.
static void livePrices(const loggerSettingsConfig* settings, float out[5])
{
  out[0] = settings->tariff1ImportPricePerKwh;
  out[1] = settings->tariff2ImportPricePerKwh;
  out[2] = settings->tariff1ExportPricePerKwh;
  out[3] = settings->tariff2ExportPricePerKwh;
  out[4] = settings->tariffGasPricePerM3;
}

//-- The pending change instants, to the minute, ascending and unique.
static int scheduleInstants(const loggerSettingsConfig* settings,
                            int64_t out[LOGGER_SETTINGS_TARIFF_SCHEDULE_COUNT])
{
  int count = 0;

  for (int slot = 0; slot < LOGGER_SETTINGS_TARIFF_SCHEDULE_COUNT; slot++)
  {
    int64_t at = settings->tariffSchedules[slot].effectiveFromUnix;
    at -= at % 60;

    if (at <= 0)
    {
      continue;
    }

    int position = 0;

    while ((position < count) && (out[position] < at))
    {
      position++;
    }

    if ((position < count) && (out[position] == at))
    {
      continue;
    }

    memmove(&out[position + 1], &out[position], (size_t)(count - position) * sizeof out[0]);
    out[position] = at;
    count++;
  }

  return count;
}

//-- Revision R1 holds the live values from the beginning of time; every pending
//-- change instant adds a revision. Due changes take effect through their date,
//-- so nothing needs a clock to promote them. At most six revisions, within the
//-- model's eight.
static size_t buildDocument(const loggerSettingsConfig* settings, char* text, size_t size)
{
  Document document = {.text = text, .size = size, .length = 0};
  int64_t instants[LOGGER_SETTINGS_TARIFF_SCHEDULE_COUNT];
  int revisions = 1 + scheduleInstants(settings, instants);

  add(&document, "; migrated from the legacy tariff settings\r\n"
                 "[Contract]\r\nschemaVersion = 1\r\ncontractCurrency = EUR\r\n"
                 "[Charge.Network]\r\nchargeName = Network and transport costs\r\n"
                 "category = network\r\nchannel = import\r\nbasis = recurring\r\n");
  add(&document,
      "amount = %.2f\r\nunit = kwh\r\nperiod = month\r\nproration = calendarDays\r\n"
      "taxTreatment = gross\r\n",
      (double)settings->networkCostsPerMonthEuro);

  for (int n = 1; n <= revisions; n++)
  {
    float price[5];
    livePrices(settings, price);
    add(&document, "[Revision.R%d]\r\n", n);

    if (n > 1)
    {
      int64_t at = instants[n - 2];
      char local[24];
      int64_t asUtc = 0;
      loggerContractFormatLocalTime(at, LOGGER_CONTRACT_NO_OFFSET, local, sizeof local);
      add(&document, "effectiveFrom = %s\r\n", local);

      //-- The offset settles the repeated autumn hour.
      if (loggerContractResolveLocalTime(local, 0, &asUtc))
      {
        add(&document, "effectiveOffsetMinutes = %d\r\n", (int)((asUtc - at) / 60));
      }

      for (int slot = 0; slot < LOGGER_SETTINGS_TARIFF_SCHEDULE_COUNT; slot++)
      {
        const loggerTariffSchedule* schedule = &settings->tariffSchedules[slot];

        if ((schedule->effectiveFromUnix > 0) &&
            ((schedule->effectiveFromUnix - (schedule->effectiveFromUnix % 60)) <= at))
        {
          price[slot] = schedule->scheduledPrice;
        }
      }
    }

    add(&document,
        "importPlan = I%d\r\nexportPlan = E%d\r\ngasPlan = G%d\r\nchargeIds = Network\r\n", n, n,
        n);
    add(&document,
        "[Plan.I%d]\r\nchannel = import\r\npricingMode = register\r\n"
        "registerIds = ImportT1R%d,ImportT2R%d\r\n",
        n, n, n);
    add(&document,
        "[Plan.E%d]\r\nchannel = export\r\npricingMode = register\r\n"
        "registerIds = ExportT1R%d,ExportT2R%d\r\n",
        n, n, n);
    add(&document,
        "[Plan.G%d]\r\nchannel = gas\r\npricingMode = fixed\r\nrateId = GasR%d\r\n"
        "gasBillingUnit = m3\r\n",
        n, n);

    static const char* const names[5] = {"ImportT1", "ImportT2", "ExportT1", "ExportT2", "Gas"};
    static const char* const obis[4] = {"1-0:1.8.1", "1-0:1.8.2", "1-0:2.8.1", "1-0:2.8.2"};

    for (int slot = 0; slot < 5; slot++)
    {
      if (slot < 4)
      {
        add(&document, "[Register.%sR%d]\r\nregisterId = %s\r\nrateId = %sR%d\r\n", names[slot], n,
            obis[slot], names[slot], n);
      }

      add(&document,
          "[Rate.%sR%d]\r\nunitRate = %.6f\r\nrateUnit = %s\r\npriceBasis = finalGross\r\n"
          "taxTreatment = gross\r\n",
          names[slot], n, (double)price[slot], (slot == 4) ? "m3" : "kwh");
    }
  }

  return (document.length < document.size) ? document.length : 0u;
}

//-- --------------------------------------------------------------------------
//-- Files
//-- --------------------------------------------------------------------------

//-- The retired values as an ini the console's "settings load" reads. It holds
//-- prices only: no credentials.
static esp_err_t backupSettings(const loggerSettingsConfig* settings)
{
  if (volumeHas(FILE_SETTINGS))
  {
    return ESP_OK;
  }

  char path[176];
  char temporary[184];
  volumePath(path, sizeof path, FILE_SETTINGS);
  snprintf(temporary, sizeof temporary, "%s.tmp", path);
  FILE* file = fopen(temporary, "wb");

  if (file == NULL)
  {
    return ESP_FAIL;
  }

  static const char* const keys[5] = {"tariff1Delivered", "tariff2Delivered", "tariff1Received",
                                      "tariff2Received", "tariffGasDelivered"};
  float price[5];
  livePrices(settings, price);
  bool ok = fprintf(file, "[tariffs]\r\ndynamicTariffs = \"%s\"\r\n",
                    settings->dynamicTariffsEnabled ? "true" : "false") > 0;

  for (int slot = 0; slot < 5; slot++)
  {
    const loggerTariffSchedule* schedule = &settings->tariffSchedules[slot];
    char from[24] = "";

    if (schedule->effectiveFromUnix > 0)
    {
      loggerContractFormatLocalTime(schedule->effectiveFromUnix, LOGGER_CONTRACT_NO_OFFSET, from,
                                    sizeof from);
    }

    ok = ok && (fprintf(file, "%s = %.6f\r\n%sScheduled = %.6f\r\n%sFrom = \"%s\"\r\n", keys[slot],
                        (double)price[slot], keys[slot], (double)schedule->scheduledPrice,
                        keys[slot], from) > 0);
  }

  ok = ok &&
       (fprintf(file, "networkCostsPerMonth = %.5f\r\n",
                (double)settings->networkCostsPerMonthEuro) > 0) &&
       (fflush(file) == 0) && (fsync(fileno(file)) == 0);
  ok = (fclose(file) == 0) && ok;

  if (!ok || (rename(temporary, path) != 0))
  {
    remove(temporary);
    return ESP_FAIL;
  }

  return ESP_OK;
}

bool loggerContractImportedRead(char* out, size_t outSize, size_t* outLength)
{
  char path[176];
  volumePath(path, sizeof path, FILE_IMPORTED);
  FILE* file = fopen(path, "rb");

  if (file == NULL)
  {
    return false;
  }

  size_t length = fread(out, 1u, outSize - 1u, file);
  fclose(file);
  out[length] = '\0';
  *outLength = length;
  return true;
}

esp_err_t loggerContractImportedResolve(void)
{
  char from[176];
  char to[176];
  volumePath(from, sizeof from, FILE_IMPORTED);
  volumePath(to, sizeof to, FILE_ORIGINAL);
  return (rename(from, to) == 0) ? ESP_OK : ESP_FAIL;
}

//-- --------------------------------------------------------------------------
//-- The migration
//-- --------------------------------------------------------------------------

bool loggerContractMigrationFailed(void)
{
  return migrationFailed;
}

static bool nothingToMigrate(const loggerSettingsConfig* settings)
{
  float price[5];
  int64_t instants[LOGGER_SETTINGS_TARIFF_SCHEDULE_COUNT];
  livePrices(settings, price);

  return (price[0] == 0.0f) && (price[1] == 0.0f) && (price[2] == 0.0f) && (price[3] == 0.0f) &&
         (price[4] == 0.0f) && (settings->networkCostsPerMonthEuro == 0.0f) &&
         (scheduleInstants(settings, instants) == 0);
}

//-- The durable half: copies aside, installs and reads back.
static esp_err_t installMigrated(const loggerSettingsConfig* settings, const loggerContract* model,
                                 loggerContract* scratch, int64_t now)
{
  esp_err_t result = backupSettings(settings);

  //-- An existing copy is the operator's original: never overwritten.
  if ((result == ESP_OK) && volumeHas(FILE_CONTRACT) && !volumeHas(FILE_IMPORTED))
  {
    char from[176];
    char to[176];
    volumePath(from, sizeof from, FILE_CONTRACT);
    volumePath(to, sizeof to, FILE_IMPORTED);
    result = loggerContractCopyFile(from, to);
  }

  if (result == ESP_OK)
  {
    result = loggerContractSave(model);
  }

  if (result == ESP_OK)
  {
    bool installed = false;
    loggerContractParseResult parse;
    result = loggerContractLoad(scratch, &installed, &parse);

    if ((result == ESP_OK) && (!installed || !agrees(scratch, model, now)))
    {
      result = ESP_FAIL;
    }
  }

  return result;
}

loggerContractMigrateResult loggerContractMigrate(int64_t nowUnix, loggerContract* outModel)
{
  loggerSettingsConfig settings;
  outModel->revisionCount = 0;
  migrationFailed = false;

  if ((loggerStoreMountPoint() == NULL) || loggerSettingsPricingMigrated() ||
      (loggerSettingsLoad(&settings) != ESP_OK))
  {
    return LOGGER_CONTRACT_MIGRATE_NONE;
  }

  if (nothingToMigrate(&settings))
  {
    //-- A contract on a device without legacy prices is the operator's own.
    //-- Without one, a later import of old settings still migrates.
    if (volumeHas(FILE_CONTRACT))
    {
      (void)loggerSettingsSetPricingMigrated();
    }

    return LOGGER_CONTRACT_MIGRATE_NONE;
  }

  if (nowUnix < MIGRATE_CLOCK_FLOOR)
  {
    return LOGGER_CONTRACT_MIGRATE_WAIT;
  }

  char* text = largeAllocate(LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);
  loggerContract* scratch = largeAllocate(sizeof *scratch);
  loggerContractParseResult parse;
  loggerContractMigrateResult outcome = LOGGER_CONTRACT_MIGRATE_FAILED;
  size_t length = 0;

  if ((text != NULL) && (scratch != NULL))
  {
    length = buildDocument(&settings, text, LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);
  }

  if ((length == 0u) || (loggerContractParse(text, length, outModel, &parse) != ESP_OK) ||
      !parse.ok)
  {
    LOGGER_LOGE(tag, "migration: the legacy settings could not be turned into a contract");
    outModel->revisionCount = 0;
  }
  else
  {
    //-- Loading the file also records that a contract is installed.
    bool installed = false;
    bool keep = (loggerContractLoad(scratch, &installed, &parse) == ESP_OK) && installed &&
                agrees(scratch, outModel, nowUnix);

    if (keep)
    {
      memcpy(outModel, scratch, sizeof *outModel);
      outcome = LOGGER_CONTRACT_MIGRATE_COMMIT;
    }
    else if (installMigrated(&settings, outModel, scratch, nowUnix) == ESP_OK)
    {
      outcome = LOGGER_CONTRACT_MIGRATE_COMMIT;
    }
    else
    {
      LOGGER_LOGE(tag, "migration: the contract could not be made durable, retried at next boot");
    }
  }

  free(text);
  free(scratch);
  migrationFailed = (outcome == LOGGER_CONTRACT_MIGRATE_FAILED);
  return outcome;
}
