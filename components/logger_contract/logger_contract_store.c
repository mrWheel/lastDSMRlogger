//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_contract_store.c - energyContract.ini file side
//-- Date: 2026-12-07 · Build: 1
//--
//-- The file operations of the energy contract: the canonical INI writer
//-- (CRLF, UTF-8, unknown entries preserved with an inactive-extension
//-- flag), the bounded load/read/save/remove on the meter store's volume,
//-- the checksummed activation state beside the file and the "seed the new
//-- INI from current rates" generator that builds a starting document from
//-- the legacy NVS tariff settings.
//--
//-- Writes go through a temporary file with an fsync and a rename; the
//-- previous file is kept as the last-known-good backup until the new one
//-- is durable and restored when the replacement rename fails.
//-- ==========================================================================

#include "logger_contract.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "logger_control.h"
#include "logger_settings.h"
#include "logger_store.h"

static const char* tag = "contract";

//-- The files on the meter store's LittleFS volume (the store owns the
//-- mount; every component reaches it through loggerStoreMountPoint).
#define CONTRACT_FILE_NAME "energyContract.ini"
#define CONTRACT_FILE_TMP_NAME "energyContract.ini.tmp"
#define CONTRACT_FILE_BAK_NAME "energyContract.ini.bak"
#define CONTRACT_STATE_NAME "contract.state"

//-- A valid document is installed (set by Load and Save, cleared by Remove).
static bool contractInstalledFlag;

//-- --------------------------------------------------------------------------
//-- Bounded file access
//-- --------------------------------------------------------------------------

static void contractPath(char* out, size_t outSize, const char* fileName)
{
  snprintf(out, outSize, "%s/%s", loggerStoreMountPoint(), fileName);
}

//-- Copies src into dst (NUL terminated), refusing anything that does not
//-- fit. Returns false on overflow.
static bool copyField(char* dst, size_t dstSize, const char* src)
{
  if (strlen(src) >= dstSize)
  {
    return false;
  }

  strcpy(dst, src);
  return true;
}

//-- Reads a bounded file into the buffer. Returns the byte count or -1.
static ssize_t readBoundedFile(const char* path, char* buffer, size_t bufferSize)
{
  FILE* file = fopen(path, "rb");

  if (file == NULL)
  {
    return -1;
  }

  ssize_t length = (ssize_t)fread(buffer, 1, bufferSize, file);

  //-- A file larger than the buffer must never be read as a truncated
  //-- prefix: the cut could land inside a value and the prefix could
  //-- still parse, installing a model missing its tail. One extra probe
  //-- byte tells a full read apart from an oversized file (-2).
  bool tooBig = (((size_t)length == bufferSize) && (fgetc(file) != EOF));
  fclose(file);

  if (tooBig)
  {
    return -2;
  }

  return length;
}

//-- Writes data through a temporary file with an fsync and a rename; the
//-- previous file (when present) is kept as the last-known-good backup and
//-- restored when the replacement rename fails.
static esp_err_t writeAtomic(const char* path, const char* data, size_t length,
                             const char* backupPath)
{
  char temporaryPath[176];
  snprintf(temporaryPath, sizeof temporaryPath, "%s.tmp", path);

  FILE* file = fopen(temporaryPath, "wb");

  if (file == NULL)
  {
    return ESP_ERR_NO_MEM;
  }

  size_t written = fwrite(data, 1, length, file);
  bool flushed = (fflush(file) == 0);
  int descriptor = fileno(file);
  LOGGER_LOGI(tag, "atomic write: %zu bytes staged for %s, syncing", length, temporaryPath);
  bool synced = flushed && (fsync(descriptor) == 0);
  fclose(file);
  LOGGER_LOGI(tag, "atomic write: sync %s", synced ? "done" : "FAILED");

  if ((written != length) || !synced)
  {
    remove(temporaryPath);
    return ESP_ERR_NO_MEM;
  }

  bool hadPrevious = (access(path, F_OK) == 0);

  if (hadPrevious && (backupPath != NULL))
  {
    if (rename(path, backupPath) != 0)
    {
      remove(temporaryPath);
      return ESP_FAIL;
    }
  }

  LOGGER_LOGI(tag, "atomic write: renaming %s into place", path);

  if (rename(temporaryPath, path) != 0)
  {
    if (hadPrevious && (backupPath != NULL))
    {
      //-- Put the last-known-good file back where it was.
      rename(backupPath, path);
    }

    return ESP_FAIL;
  }

  return ESP_OK;
}

//-- --------------------------------------------------------------------------
//-- The canonical writer
//-- --------------------------------------------------------------------------

typedef struct
{
  char* buffer;
  size_t size;
  size_t length;
  bool overflow;
} Writer;

static void appendText(Writer* writer, const char* text)
{
  size_t textLength = strlen(text);

  if ((writer->length + textLength) >= writer->size)
  {
    writer->overflow = true;
    return;
  }

  memcpy(writer->buffer + writer->length, text, textLength);
  writer->length += textLength;
  writer->buffer[writer->length] = '\0';
}

static void appendFormat(Writer* writer, const char* format, ...)
{
  char piece[256];
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(piece, sizeof piece, format, arguments);
  va_end(arguments);
  appendText(writer, piece);
}

//-- Formats a number without a trailing ".000000" when it is whole.
static void formatNumber(double value, char* out, size_t outSize)
{
  if ((value == (double)(long long)value) && (value >= -1e15) && (value <= 1e15))
  {
    snprintf(out, outSize, "%lld", (long long)value);
  }
  else
  {
    snprintf(out, outSize, "%.6f", value);
  }
}

static void appendNumber(Writer* writer, const char* keyName, double value)
{
  char formatted[48];
  formatNumber(value, formatted, sizeof formatted);
  appendFormat(writer, "%s = %s\r\n", keyName, formatted);
}

//-- Appends "keyName = id1,id2,..." for a bounded id list.
static void appendIdList(Writer* writer, const char* keyName,
                         const char list[][LOGGER_CONTRACT_ID_MAX], uint8_t count)
{
  if (count == 0u)
  {
    return;
  }

  appendFormat(writer, "%s = ", keyName);

  for (uint8_t index = 0; index < count; index++)
  {
    if (index > 0u)
    {
      appendText(writer, ",");
    }

    appendText(writer, list[index]);
  }

  appendText(writer, "\r\n");
}

static const char* const writerChannelNames[3] = {"import", "export", "gas"};
static const char* const writerUnitNames[4] = {"kwh", "mwh", "m3", "therm"};
static const char* const writerBasisNames[3] = {"market", "retail", "finalGross"};
static const char* const writerTaxNames[4] = {"add", "gross", "zeroRated", "exempt"};
static const char* const writerChargeBasisNames[4] = {"unit", "recurring", "levy", "adjustment"};
static const char* const writerCategoryNames[7] = {
    "variableSupply", "fixedSupply", "network", "tax", "exportFee", "credit", "invoiceAdjustment"};
static const char* const writerPeriodNames[4] = {"day", "month", "year", "invoice"};
static const char* const writerProrationNames[3] = {"elapsed", "calendarDays", "completePeriods"};
static const char* const writerTierMethodNames[2] = {"marginal", "wholePeriod"};
static const char* const writerMissingPolicyNames[2] = {"pending", "fallback"};
static const char* const writerCapStageNames[3] = {"index", "retailSubtotal", "finalGross"};
static const char* const writerWeekdayNames[7] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};
static const char* const writerComponentNames[4] = {"markup", "network", "energyTax", "vat"};

static void appendWeekdays(Writer* writer, uint8_t mask)
{
  appendFormat(writer, "weekdays = ");
  bool first = true;

  for (int index = 0; index < 7; index++)
  {
    if ((mask & (uint8_t)(1u << index)) == 0u)
    {
      continue;
    }

    if (!first)
    {
      appendText(writer, ",");
    }

    appendText(writer, writerWeekdayNames[index]);
    first = false;
  }

  appendText(writer, "\r\n");
}

static void appendComponents(Writer* writer, const char* keyName, uint16_t bits)
{
  appendFormat(writer, "%s = ", keyName);
  bool first = true;

  for (int index = 0; index < 4; index++)
  {
    if ((bits & (uint16_t)(1u << index)) == 0u)
    {
      continue;
    }

    if (!first)
    {
      appendText(writer, ",");
    }

    appendText(writer, writerComponentNames[index]);
    first = false;
  }

  appendText(writer, "\r\n");
}

//-- Writes the unknown entries of one section (with the inactive-extension
//-- flag) and marks them consumed; returns the count written.
static uint8_t appendUnknowns(Writer* writer, const loggerContract* contract,
                              const char* sectionName, bool* consumed)
{
  uint8_t written = 0u;

  for (uint8_t index = 0; index < contract->unknownCount; index++)
  {
    if (consumed[index])
    {
      continue;
    }

    if (strcasecmp(contract->unknown[index].section, sectionName) != 0)
    {
      continue;
    }

    if (written == 0u)
    {
      appendText(writer, "; preserved inactive extension (not priced by this firmware)\r\n");
    }

    appendFormat(writer, "%s = %s\r\n", contract->unknown[index].key,
                 contract->unknown[index].value);
    consumed[index] = true;
    written++;
  }

  return written;
}

int loggerContractWrite(const loggerContract* contract, char* out, size_t outSize)
{
  if ((contract == NULL) || (out == NULL) || (outSize == 0))
  {
    return -ESP_ERR_INVALID_ARG;
  }

  Writer writer;
  writer.buffer = out;
  writer.size = outSize;
  writer.length = 0;
  writer.overflow = false;
  out[0] = '\0';

  appendText(&writer, "; energyContract.ini - lastDSMRlogger billing contract (schema 1)\r\n");
  appendText(&writer, "; Edit with care: this file is the authoritative pricing source.\r\n\r\n");

  //-- The preserved unknown entries, consumed inline under their sections.
  bool consumed[LOGGER_CONTRACT_UNKNOWN_MAX];
  memset(consumed, 0, sizeof consumed);

  //-- [Contract]
  appendText(&writer, "[Contract]\r\n");
  appendFormat(&writer, "schemaVersion = %u\r\n", (unsigned)contract->schemaVersion);

  if (contract->contractName[0] != '\0')
  {
    appendFormat(&writer, "contractName = %s\r\n", contract->contractName);
  }

  appendFormat(&writer, "contractCurrency = %s\r\n", contract->contractCurrency);

  if (contract->billingTimeZone[0] != '\0')
  {
    appendFormat(&writer, "billingTimeZone = %s\r\n", contract->billingTimeZone);
  }

  if (contract->hasDefaultVat)
  {
    appendNumber(&writer, "defaultVatPercent", contract->defaultVatPercent);
  }

  if (contract->hasCurrencyDecimals)
  {
    appendFormat(&writer, "currencyDecimals = %u\r\n", (unsigned)contract->currencyDecimals);
  }

  if (contract->roundingStage != 0u)
  {
    appendFormat(&writer, "roundingStage = %s\r\n",
                 (contract->roundingStage == 1u) ? "invoiceTotal" : "perLine");
  }

  if (contract->roundingMode != 0u)
  {
    appendFormat(&writer, "roundingMode = %s\r\n",
                 (contract->roundingMode == 1u) ? "halfEven" : "halfUp");
  }

  if (contract->invoicePeriod[0] != '\0')
  {
    appendFormat(&writer, "invoicePeriod = %s\r\n", contract->invoicePeriod);
  }

  if (contract->invoiceAnchor[0] != '\0')
  {
    appendFormat(&writer, "invoiceAnchor = %s\r\n", contract->invoiceAnchor);
  }

  appendUnknowns(&writer, contract, "Contract", consumed);
  appendText(&writer, "\r\n");

  //-- [Revision.<id>]
  for (uint8_t index = 0; index < contract->revisionCount; index++)
  {
    const loggerContractRevision* revision = &contract->revisions[index];
    char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
    snprintf(sectionName, sizeof sectionName, "Revision.%s", revision->id);
    appendFormat(&writer, "[%s]\r\n", sectionName);

    if (revision->hasEffectiveFrom)
    {
      appendFormat(&writer, "effectiveFrom = %s\r\n", revision->effectiveFromText);
      appendFormat(&writer, "; resolves to %lld UTC\r\n", (long long)revision->effectiveFromUnix);

      if (revision->hasEffectiveOffset)
      {
        appendFormat(&writer, "effectiveOffsetMinutes = %d\r\n",
                     (int)revision->effectiveOffsetMinutes);
      }
    }

    if (revision->importPlan[0] != '\0')
    {
      appendFormat(&writer, "importPlan = %s\r\n", revision->importPlan);
    }

    if (revision->exportPlan[0] != '\0')
    {
      appendFormat(&writer, "exportPlan = %s\r\n", revision->exportPlan);
    }

    if (revision->gasPlan[0] != '\0')
    {
      appendFormat(&writer, "gasPlan = %s\r\n", revision->gasPlan);
    }

    appendIdList(&writer, "chargeIds", revision->chargeIds, revision->chargeCount);
    appendUnknowns(&writer, contract, sectionName, consumed);
    appendText(&writer, "\r\n");
  }

  //-- [Plan.<id>]
  for (uint8_t index = 0; index < contract->planCount; index++)
  {
    const loggerContractPlan* plan = &contract->plans[index];
    char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
    snprintf(sectionName, sizeof sectionName, "Plan.%s", plan->id);
    appendFormat(&writer, "[%s]\r\n", sectionName);
    appendFormat(&writer, "channel = %s\r\n", writerChannelNames[plan->channel]);
    appendFormat(&writer, "pricingMode = %s\r\n",
                 (plan->pricingMode == LOGGER_CONTRACT_MODE_FIXED)      ? "fixed"
                 : (plan->pricingMode == LOGGER_CONTRACT_MODE_REGISTER) ? "register"
                 : (plan->pricingMode == LOGGER_CONTRACT_MODE_SCHEDULE) ? "schedule"
                                                                        : "dynamic");

    appendIdList(&writer, "registerIds", plan->registerIds, plan->registerCount);

    if (plan->rateId[0] != '\0')
    {
      appendFormat(&writer, "rateId = %s\r\n", plan->rateId);
    }

    appendIdList(&writer, "scheduleIds", plan->scheduleIds, plan->scheduleCount);

    if (plan->settlementIntervalMinutes != 0u)
    {
      appendFormat(&writer, "settlementIntervalMinutes = %u\r\n",
                   (unsigned)plan->settlementIntervalMinutes);
    }

    if (plan->intervalAnchor[0] != '\0')
    {
      appendFormat(&writer, "intervalAnchor = %s\r\n", plan->intervalAnchor);
    }

    if (plan->sourceIntervalMapping[0] != '\0')
    {
      appendFormat(&writer, "sourceIntervalMapping = %s\r\n", plan->sourceIntervalMapping);
    }

    if (plan->hasGasDayStart)
    {
      appendFormat(&writer, "gasDayStartHour = %u\r\n", (unsigned)plan->gasDayStartHour);
    }

    if (plan->gasBillingUnit != LOGGER_CONTRACT_UNIT_KWH)
    {
      appendFormat(&writer, "gasBillingUnit = %s\r\n", writerUnitNames[plan->gasBillingUnit]);
    }

    if (plan->hasGasCorrection)
    {
      appendNumber(&writer, "gasVolumeCorrectionFactor", plan->gasVolumeCorrectionFactor);
    }

    if (plan->hasGasEnergyPerM3)
    {
      appendNumber(&writer, "gasEnergyPerCorrectedM3", plan->gasEnergyPerCorrectedM3);
    }

    if (plan->missingPricePolicy != LOGGER_CONTRACT_MISSING_PENDING)
    {
      appendFormat(&writer, "missingPricePolicy = %s\r\n",
                   writerMissingPolicyNames[plan->missingPricePolicy]);
    }

    if (plan->hasFallbackUnitRate)
    {
      appendNumber(&writer, "fallbackUnitRate", plan->fallbackUnitRate);
    }

    if (plan->missingMeasurementPolicy != LOGGER_CONTRACT_MISSING_PENDING)
    {
      appendFormat(&writer, "missingMeasurementPolicy = %s\r\n",
                   writerMissingPolicyNames[plan->missingMeasurementPolicy]);
    }

    appendUnknowns(&writer, contract, sectionName, consumed);
    appendText(&writer, "\r\n");
  }

  //-- [Register.<id>]
  for (uint8_t index = 0; index < contract->registerCount; index++)
  {
    const loggerContractRegisterMap* map = &contract->registers[index];
    char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
    snprintf(sectionName, sizeof sectionName, "Register.%s", map->id);
    appendFormat(&writer, "[Register.%s]\r\n", map->id);
    appendFormat(&writer, "registerId = %s\r\n", map->registerId);
    appendFormat(&writer, "rateId = %s\r\n", map->rateId);
    appendUnknowns(&writer, contract, sectionName, consumed);
    appendText(&writer, "\r\n");
  }

  //-- [Schedule.<id>]
  for (uint8_t index = 0; index < contract->scheduleCount; index++)
  {
    const loggerContractSchedule* schedule = &contract->schedules[index];
    char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
    snprintf(sectionName, sizeof sectionName, "Schedule.%s", schedule->id);
    appendFormat(&writer, "[Schedule.%s]\r\n", schedule->id);
    appendFormat(&writer, "rateId = %s\r\n", schedule->rateId);
    appendWeekdays(&writer, schedule->weekdays);
    appendFormat(&writer, "localStartTime = %s\r\n", schedule->localStartTime);
    appendFormat(&writer, "localEndTime = %s\r\n", schedule->localEndTime);

    if (schedule->holidayCalendar[0] != '\0')
    {
      appendFormat(&writer, "holidayCalendar = %s\r\n", schedule->holidayCalendar);
    }

    if (schedule->holidayMode != 0u)
    {
      appendFormat(&writer, "holidayMode = %u\r\n", (unsigned)schedule->holidayMode);
    }

    if (schedule->rulePriority != 0u)
    {
      appendFormat(&writer, "rulePriority = %u\r\n", (unsigned)schedule->rulePriority);
    }

    appendUnknowns(&writer, contract, sectionName, consumed);
    appendText(&writer, "\r\n");
  }

  //-- [Rate.<id>]
  for (uint8_t index = 0; index < contract->rateCount; index++)
  {
    const loggerContractRate* rate = &contract->rates[index];
    char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
    snprintf(sectionName, sizeof sectionName, "Rate.%s", rate->id);
    appendFormat(&writer, "[Rate.%s]\r\n", rate->id);

    if (rate->hasUnitRate)
    {
      appendNumber(&writer, "unitRate", rate->unitRate);
      appendFormat(&writer, "rateUnit = %s\r\n", writerUnitNames[rate->rateUnit]);
    }

    appendFormat(&writer, "priceBasis = %s\r\n", writerBasisNames[rate->priceBasis]);

    if (rate->priceSource[0] != '\0')
    {
      appendFormat(&writer, "priceSource = %s\r\n", rate->priceSource);
    }

    if (rate->includedComponents != 0u)
    {
      appendComponents(&writer, "includedComponents", rate->includedComponents);
    }

    if (rate->hasIndexMultiplier)
    {
      appendNumber(&writer, "indexMultiplier", rate->indexMultiplier);
    }

    if (rate->hasIndexOffset)
    {
      appendNumber(&writer, "indexOffset", rate->indexOffset);
    }

    if (rate->hasRateFloor)
    {
      appendNumber(&writer, "rateFloor", rate->rateFloor);
    }

    if (rate->hasRateCap)
    {
      appendNumber(&writer, "rateCap", rate->rateCap);
    }

    if (rate->hasRateFloor || rate->hasRateCap)
    {
      appendFormat(&writer, "capStage = %s\r\n", writerCapStageNames[rate->capStage]);
    }

    if (rate->hasVatOverride)
    {
      appendNumber(&writer, "vatPercentOverride", rate->vatPercentOverride);
    }

    if (rate->hasIncludedVat)
    {
      appendNumber(&writer, "includedVatPercent", rate->includedVatPercent);
    }

    appendFormat(&writer, "taxTreatment = %s\r\n", writerTaxNames[rate->taxTreatment]);
    appendUnknowns(&writer, contract, sectionName, consumed);
    appendText(&writer, "\r\n");
  }

  //-- [Charge.<id>]
  for (uint8_t index = 0; index < contract->chargeCount; index++)
  {
    const loggerContractCharge* charge = &contract->charges[index];
    char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
    char localTime[24];
    snprintf(sectionName, sizeof sectionName, "Charge.%s", charge->id);
    appendFormat(&writer, "[Charge.%s]\r\n", charge->id);

    if (charge->chargeName[0] != '\0')
    {
      appendFormat(&writer, "chargeName = %s\r\n", charge->chargeName);
    }

    appendFormat(&writer, "category = %s\r\n", writerCategoryNames[charge->category]);
    appendFormat(&writer, "channel = %s\r\n", writerChannelNames[charge->channel]);
    appendFormat(&writer, "basis = %s\r\n", writerChargeBasisNames[charge->basis]);

    if (charge->hasAmount)
    {
      appendNumber(&writer, "amount", charge->amount);
    }

    appendFormat(&writer, "unit = %s\r\n", writerUnitNames[charge->unit]);
    appendFormat(&writer, "period = %s\r\n", writerPeriodNames[charge->period]);
    appendFormat(&writer, "proration = %s\r\n", writerProrationNames[charge->proration]);

    if (charge->taxableComponents != 0u)
    {
      appendComponents(&writer, "taxableComponents", charge->taxableComponents);
    }

    if (charge->hasLevyPercent)
    {
      appendNumber(&writer, "levyPercent", charge->levyPercent);
    }

    appendFormat(&writer, "taxTreatment = %s\r\n", writerTaxNames[charge->taxTreatment]);

    if (charge->hasVatOverride)
    {
      appendNumber(&writer, "vatPercentOverride", charge->vatPercentOverride);
    }

    if (charge->hasEffectiveFrom)
    {
      loggerContractFormatLocalTime(charge->effectiveFromUnix, LOGGER_CONTRACT_NO_OFFSET, localTime,
                                    sizeof localTime);
      appendFormat(&writer, "effectiveFrom = %s\r\n", localTime);
    }

    if (charge->hasEffectiveUntil)
    {
      loggerContractFormatLocalTime(charge->effectiveUntilUnix, LOGGER_CONTRACT_NO_OFFSET,
                                    localTime, sizeof localTime);
      appendFormat(&writer, "effectiveUntil = %s\r\n", localTime);
    }

    appendUnknowns(&writer, contract, sectionName, consumed);
    appendText(&writer, "\r\n");
  }

  //-- [Tier.<id>]
  for (uint8_t index = 0; index < contract->tierCount; index++)
  {
    const loggerContractTier* tier = &contract->tiers[index];
    char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
    snprintf(sectionName, sizeof sectionName, "Tier.%s", tier->id);
    appendFormat(&writer, "[Tier.%s]\r\n", tier->id);
    appendFormat(&writer, "channel = %s\r\n", writerChannelNames[tier->channel]);

    if (tier->hasTierStart)
    {
      appendNumber(&writer, "tierStart", tier->tierStart);
    }

    if (tier->hasTierEnd)
    {
      appendNumber(&writer, "tierEnd", tier->tierEnd);
    }

    if (tier->hasTierRate)
    {
      appendNumber(&writer, "tierRate", tier->tierRate);
    }

    if (tier->tierMethod != LOGGER_CONTRACT_TIER_MARGINAL)
    {
      appendFormat(&writer, "tierMethod = %s\r\n", writerTierMethodNames[tier->tierMethod]);
    }

    appendFormat(&writer, "period = %s\r\n", writerPeriodNames[tier->tierPeriod]);
    appendFormat(&writer, "unit = %s\r\n", writerUnitNames[tier->unit]);
    appendUnknowns(&writer, contract, sectionName, consumed);
    appendText(&writer, "\r\n");
  }

  //-- [Settlement.<id>]
  for (uint8_t index = 0; index < contract->settlementCount; index++)
  {
    const loggerContractSettlement* settlement = &contract->settlements[index];
    char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
    snprintf(sectionName, sizeof sectionName, "Settlement.%s", settlement->id);
    appendFormat(&writer, "[Settlement.%s]\r\n", settlement->id);
    appendFormat(&writer, "nettingMode = %u\r\n", (unsigned)settlement->nettingMode);
    appendFormat(&writer, "nettingPeriod = %s\r\n", writerPeriodNames[settlement->nettingPeriod]);
    appendFormat(&writer, "nettingOrder = %u\r\n", (unsigned)settlement->nettingOrder);
    appendFormat(&writer, "nettingRateMethod = %u\r\n", (unsigned)settlement->nettingRateMethod);

    if (settlement->hasSurplusExportRate)
    {
      appendNumber(&writer, "surplusExportRate", settlement->surplusExportRate);
    }

    appendFormat(&writer, "exportFeeRule = %u\r\n", (unsigned)settlement->exportFeeRule);
    appendFormat(&writer, "exportFeeBasis = %u\r\n", (unsigned)settlement->exportFeeBasis);

    if (settlement->hasExportFeeAmount)
    {
      appendNumber(&writer, "exportFeeAmount", settlement->exportFeeAmount);
    }

    appendUnknowns(&writer, contract, sectionName, consumed);
    appendText(&writer, "\r\n");
  }

  //-- [Demand.<id>]
  for (uint8_t index = 0; index < contract->demandCount; index++)
  {
    const loggerContractDemand* demand = &contract->demands[index];
    char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
    snprintf(sectionName, sizeof sectionName, "Demand.%s", demand->id);
    appendFormat(&writer, "[Demand.%s]\r\n", demand->id);
    appendFormat(&writer, "demandWindowMinutes = %u\r\n", (unsigned)demand->demandWindowMinutes);
    appendFormat(&writer, "demandSelection = %u\r\n", (unsigned)demand->demandSelection);

    if (demand->hasMinimumDemandKw)
    {
      appendNumber(&writer, "minimumDemandKw", demand->minimumDemandKw);
    }

    appendUnknowns(&writer, contract, sectionName, consumed);
    appendText(&writer, "\r\n");
  }

  //-- The unknown entries whose section is not one of the known sections
  //-- above keep their own trailing block (the known sections' entries were
  //-- consumed inline under their sections).
  for (uint8_t index = 0; index < contract->unknownCount; index++)
  {
    if (consumed[index])
    {
      continue;
    }

    appendFormat(&writer, "; preserved inactive extension (not priced by this firmware)\r\n");
    appendFormat(&writer, "[%s]\r\n", contract->unknown[index].section);
    appendFormat(&writer, "%s = %s\r\n", contract->unknown[index].key,
                 contract->unknown[index].value);
    consumed[index] = true;
    appendText(&writer, "\r\n");
  }

  if (writer.overflow)
  {
    return -ESP_ERR_INVALID_SIZE;
  }

  return (int)writer.length;
}

//-- --------------------------------------------------------------------------
//-- Load / read / save / remove / installed
//-- --------------------------------------------------------------------------

esp_err_t loggerContractLoad(loggerContract* outContract, bool* outInstalled,
                             loggerContractParseResult* outResult)
{
  if ((outContract == NULL) || (outInstalled == NULL) || (outResult == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  memset(outResult, 0, sizeof *outResult);
  outResult->ok = true;
  *outInstalled = false;

  char path[176];
  contractPath(path, sizeof path, CONTRACT_FILE_NAME);

  char* buffer = (char*)heap_caps_malloc(LOGGER_CONTRACT_FILE_MAX_BYTES + 1,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  if (buffer == NULL)
  {
    buffer = (char*)malloc(LOGGER_CONTRACT_FILE_MAX_BYTES + 1);
  }

  if (buffer == NULL)
  {
    return ESP_ERR_NO_MEM;
  }

  ssize_t length = readBoundedFile(path, buffer, LOGGER_CONTRACT_FILE_MAX_BYTES);

  if (length == -2)
  {
    //-- The file outgrew the limit: it is refused whole, never read as a
    //-- truncated prefix that could still parse.
    free(buffer);
    outResult->ok = false;
    copyField(outResult->problem, sizeof outResult->problem, "document over the size limit");
    LOGGER_LOGW(tag, "contract file refused: %s", outResult->problem);
    return ESP_OK;
  }

  if (length < 0)
  {
    //-- No file installed: the legacy NVS tariff pricing stands.
    free(buffer);
    return ESP_OK;
  }

  buffer[length] = '\0';

  loggerContract* parsed =
      (loggerContract*)heap_caps_malloc(sizeof *parsed, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  if (parsed == NULL)
  {
    parsed = (loggerContract*)malloc(sizeof *parsed);
  }

  if (parsed == NULL)
  {
    free(buffer);
    return ESP_ERR_NO_MEM;
  }

  esp_err_t result = loggerContractParse(buffer, (size_t)length, parsed, outResult);
  free(buffer);

  if (result != ESP_OK)
  {
    free(parsed);
    return result;
  }

  if (!outResult->ok)
  {
    //-- The file refuses: the previous model stays untouched.
    free(parsed);
    LOGGER_LOGW(tag, "contract file refused: %s (line %u)", outResult->problem,
                (unsigned)outResult->line);
    return ESP_OK;
  }

  memcpy(outContract, parsed, sizeof *parsed);
  free(parsed);
  *outInstalled = true;
  contractInstalledFlag = true;
  return ESP_OK;
}

bool loggerContractReadRaw(char* out, size_t outSize, size_t* outLength)
{
  if ((out == NULL) || (outLength == NULL))
  {
    return false;
  }

  char path[176];
  contractPath(path, sizeof path, CONTRACT_FILE_NAME);
  ssize_t length = readBoundedFile(path, out, outSize - 1);

  if (length < 0)
  {
    return false;
  }

  out[length] = '\0';
  *outLength = (size_t)length;
  return true;
}

esp_err_t loggerContractSave(const loggerContract* contract)
{
  if (contract == NULL)
  {
    return ESP_ERR_INVALID_ARG;
  }

  char* text = (char*)heap_caps_malloc(LOGGER_CONTRACT_FILE_MAX_BYTES + 64,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  if (text == NULL)
  {
    text = (char*)malloc(LOGGER_CONTRACT_FILE_MAX_BYTES + 64);
  }

  if (text == NULL)
  {
    return ESP_ERR_NO_MEM;
  }

  int length = loggerContractWrite(contract, text, LOGGER_CONTRACT_FILE_MAX_BYTES + 64);

  if (length < 0)
  {
    free(text);
    return ESP_ERR_INVALID_SIZE;
  }

  char path[176];
  char backupPath[176];
  contractPath(path, sizeof path, CONTRACT_FILE_NAME);
  contractPath(backupPath, sizeof backupPath, CONTRACT_FILE_BAK_NAME);

  esp_err_t result = writeAtomic(path, text, (size_t)length, backupPath);
  free(text);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "contract file could not be written");
    return result;
  }

  contractInstalledFlag = true;
  return loggerContractInstall(contract);
}

esp_err_t loggerContractRemove(void)
{
  char path[176];
  char temporaryPath[176];
  char backupPath[176];
  char statePath[176];
  contractPath(path, sizeof path, CONTRACT_FILE_NAME);
  contractPath(temporaryPath, sizeof temporaryPath, CONTRACT_FILE_TMP_NAME);
  contractPath(backupPath, sizeof backupPath, CONTRACT_FILE_BAK_NAME);
  contractPath(statePath, sizeof statePath, CONTRACT_STATE_NAME);
  remove(path);
  remove(temporaryPath);
  remove(backupPath);
  remove(statePath);
  contractInstalledFlag = false;
  return ESP_OK;
}

bool loggerContractInstalled(void)
{
  return contractInstalledFlag;
}

//-- --------------------------------------------------------------------------
//-- Activation state (contract.state beside the INI file)
//-- --------------------------------------------------------------------------

//-- FNV-1a pin of the state fields.
static uint32_t stateChecksum(const char* activeRevision, int64_t watermarkUnix)
{
  char canonical[80];
  snprintf(canonical, sizeof canonical, "%s|%lld", activeRevision, (long long)watermarkUnix);
  uint32_t hash = 2166136261u;

  for (const char* position = canonical; *position != '\0'; position++)
  {
    hash ^= (uint32_t)(unsigned char)*position;
    hash *= 16777619u;
  }

  return hash;
}

esp_err_t loggerContractLoadState(loggerContractState* outState)
{
  if (outState == NULL)
  {
    return ESP_ERR_INVALID_ARG;
  }

  memset(outState, 0, sizeof *outState);

  char path[176];
  contractPath(path, sizeof path, CONTRACT_STATE_NAME);
  char buffer[256];
  ssize_t length = readBoundedFile(path, buffer, sizeof buffer - 1);

  if (length <= 0)
  {
    return ESP_OK;
  }

  buffer[length] = '\0';

  char activeRevision[LOGGER_CONTRACT_ID_MAX] = "";
  long long watermark = 0;
  unsigned long checksum = 0;
  bool haveRevision = false;
  bool haveWatermark = false;
  bool haveChecksum = false;

  char* line = buffer;

  while ((line != NULL) && (line[0] != '\0'))
  {
    char* newline = strchr(line, '\n');

    if (newline != NULL)
    {
      *newline = '\0';
    }

    char* equals = strchr(line, '=');

    if ((equals != NULL) && (line[0] != ';'))
    {
      *equals = '\0';

      //-- The writer spaces the equals sign ("key = value"): the key runs
      //-- up to the equals, so its trailing spaces go too, exactly like
      //-- the value's leading and trailing spaces below.
      char* keyEnd = equals;

      while ((keyEnd > line) && isspace((unsigned char)keyEnd[-1]))
      {
        keyEnd--;
      }

      *keyEnd = '\0';

      char* key = line;
      char* value = equals + 1;

      while (isspace((unsigned char)*key))
      {
        key++;
      }

      while (isspace((unsigned char)*value))
      {
        value++;
      }

      size_t valueLength = strlen(value);

      while ((valueLength > 0) && isspace((unsigned char)value[valueLength - 1]))
      {
        value[--valueLength] = '\0';
      }

      if (strcasecmp(key, "activeRevision") == 0)
      {
        copyField(activeRevision, sizeof activeRevision, value);
        haveRevision = true;
      }
      else if (strcasecmp(key, "watermarkUnix") == 0)
      {
        watermark = strtoll(value, NULL, 10);
        haveWatermark = true;
      }
      else if (strcasecmp(key, "checksum") == 0)
      {
        checksum = strtoul(value, NULL, 10);
        haveChecksum = true;
      }
    }

    line = (newline != NULL) ? newline + 1 : NULL;
  }

  if (!haveChecksum || (checksum != (unsigned long)stateChecksum(activeRevision, watermark)))
  {
    //-- A damaged or stale state falls back to "no activation processed".
    LOGGER_LOGW(tag, "contract state checksum mismatch, starting fresh");
    memset(outState, 0, sizeof *outState);
    return ESP_OK;
  }

  if (haveRevision)
  {
    copyField(outState->activeRevision, sizeof outState->activeRevision, activeRevision);
  }

  if (haveWatermark)
  {
    outState->watermarkUnix = (int64_t)watermark;
  }

  outState->checksum = (uint32_t)checksum;
  return ESP_OK;
}

esp_err_t loggerContractSaveState(const loggerContractState* state)
{
  if (state == NULL)
  {
    return ESP_ERR_INVALID_ARG;
  }

  char text[256];
  int length = snprintf(text, sizeof text,
                        "; lastDSMRlogger contract activation state\r\n"
                        "activeRevision = %s\r\n"
                        "watermarkUnix = %lld\r\n"
                        "checksum = %lu\r\n",
                        state->activeRevision, (long long)state->watermarkUnix,
                        (unsigned long)stateChecksum(state->activeRevision, state->watermarkUnix));

  if ((length < 0) || ((size_t)length >= sizeof text))
  {
    return ESP_ERR_INVALID_SIZE;
  }

  char path[176];
  contractPath(path, sizeof path, CONTRACT_STATE_NAME);
  return writeAtomic(path, text, (size_t)length, NULL);
}

//-- --------------------------------------------------------------------------
//-- Seed from the legacy NVS tariff settings
//-- --------------------------------------------------------------------------

esp_err_t loggerContractSeedFromLegacy(char* out, size_t outSize, size_t* outLength)
{
  if ((out == NULL) || (outLength == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  loggerSettingsConfig settings;

  if (loggerSettingsLoad(&settings) != ESP_OK)
  {
    return ESP_ERR_NOT_FOUND;
  }

  Writer writer;
  writer.buffer = out;
  writer.size = outSize;
  writer.length = 0;
  writer.overflow = false;
  out[0] = '\0';

  char generatedAt[24];
  loggerContractFormatLocalTime((int64_t)time(NULL), LOGGER_CONTRACT_NO_OFFSET, generatedAt,
                                sizeof generatedAt);
  char number[48];

  appendText(&writer, "; energyContract.ini seeded from the legacy NVS tariff settings\r\n");
  appendFormat(&writer, "; generated %s - review every figure before saving\r\n", generatedAt);
  appendText(&writer, "\r\n[Contract]\r\n");
  appendText(&writer, "schemaVersion = 1\r\n");
  appendText(&writer, "contractCurrency = EUR\r\n");
  appendText(&writer, "defaultVatPercent = 21\r\n");
  appendText(&writer, "\r\n");

  bool hasImport =
      (settings.tariff1ImportPricePerKwh != 0.0f) || (settings.tariff2ImportPricePerKwh != 0.0f);
  bool hasExport =
      (settings.tariff1ExportPricePerKwh != 0.0f) || (settings.tariff2ExportPricePerKwh != 0.0f);
  bool hasGas = (settings.tariffGasPricePerM3 != 0.0f);

  appendText(&writer, "[Revision.R1]\r\n");
  appendFormat(&writer, "effectiveFrom = %s\r\n", generatedAt);
  appendText(&writer, "; the seeded rates stand from this moment on\r\n");

  if (hasImport)
  {
    appendText(&writer, "importPlan = ImportFixed\r\n");
  }

  if (hasExport)
  {
    appendText(&writer, "exportPlan = ExportFixed\r\n");
  }

  if (hasGas)
  {
    appendText(&writer, "gasPlan = GasFixed\r\n");
  }

  if (settings.networkCostsPerMonthEuro > 0.0f)
  {
    appendText(&writer, "chargeIds = Network\r\n");
  }

  appendText(&writer, "\r\n");

  if (hasImport)
  {
    appendText(&writer, "[Plan.ImportFixed]\r\n"
                        "channel = import\r\n"
                        "pricingMode = register\r\n"
                        "registerIds = ImportT1,ImportT2\r\n"
                        "\r\n"
                        "[Register.ImportT1]\r\n"
                        "registerId = 1-0:1.8.1\r\n"
                        "rateId = ImportT1\r\n"
                        "\r\n"
                        "[Register.ImportT2]\r\n"
                        "registerId = 1-0:1.8.2\r\n"
                        "rateId = ImportT2\r\n"
                        "\r\n"
                        "[Rate.ImportT1]\r\n");
    formatNumber((double)settings.tariff1ImportPricePerKwh, number, sizeof number);
    appendFormat(&writer, "unitRate = %s\r\n", number);
    appendText(&writer,
               "rateUnit = kwh\r\npriceBasis = finalGross\r\ntaxTreatment = gross\r\n\r\n");
    appendText(&writer, "[Rate.ImportT2]\r\n");
    formatNumber((double)settings.tariff2ImportPricePerKwh, number, sizeof number);
    appendFormat(&writer, "unitRate = %s\r\n", number);
    appendText(&writer,
               "rateUnit = kwh\r\npriceBasis = finalGross\r\ntaxTreatment = gross\r\n\r\n");
  }

  if (hasExport)
  {
    appendText(&writer, "[Plan.ExportFixed]\r\n"
                        "channel = export\r\n"
                        "pricingMode = register\r\n"
                        "registerIds = ExportT1,ExportT2\r\n"
                        "\r\n"
                        "[Register.ExportT1]\r\n"
                        "registerId = 1-0:2.8.1\r\n"
                        "rateId = ExportT1\r\n"
                        "\r\n"
                        "[Register.ExportT2]\r\n"
                        "registerId = 1-0:2.8.2\r\n"
                        "rateId = ExportT2\r\n"
                        "\r\n"
                        "[Rate.ExportT1]\r\n");
    formatNumber((double)settings.tariff1ExportPricePerKwh, number, sizeof number);
    appendFormat(&writer, "unitRate = %s\r\n", number);
    appendText(&writer,
               "rateUnit = kwh\r\npriceBasis = finalGross\r\ntaxTreatment = gross\r\n\r\n");
    appendText(&writer, "[Rate.ExportT2]\r\n");
    formatNumber((double)settings.tariff2ExportPricePerKwh, number, sizeof number);
    appendFormat(&writer, "unitRate = %s\r\n", number);
    appendText(&writer,
               "rateUnit = kwh\r\npriceBasis = finalGross\r\ntaxTreatment = gross\r\n\r\n");
  }

  if (hasGas)
  {
    appendText(&writer, "[Plan.GasFixed]\r\n"
                        "channel = gas\r\n"
                        "pricingMode = fixed\r\n"
                        "rateId = GasM3\r\n"
                        "gasBillingUnit = m3\r\n"
                        "\r\n"
                        "[Rate.GasM3]\r\n");
    formatNumber((double)settings.tariffGasPricePerM3, number, sizeof number);
    appendFormat(&writer, "unitRate = %s\r\n", number);
    appendText(&writer, "rateUnit = m3\r\npriceBasis = finalGross\r\ntaxTreatment = gross\r\n\r\n");
  }

  if (settings.networkCostsPerMonthEuro > 0.0f)
  {
    appendText(&writer,
               "; informational: the ring's Netw column keeps using the NVS value; this line\r\n"
               "; feeds the contract's all-in amount only\r\n"
               "[Charge.Network]\r\n"
               "chargeName = Network and transport costs\r\n"
               "category = network\r\n"
               "channel = import\r\n"
               "basis = recurring\r\n");
    formatNumber((double)settings.networkCostsPerMonthEuro, number, sizeof number);
    appendFormat(&writer, "amount = %s\r\n", number);
    appendText(&writer, "unit = kwh\r\n"
                        "period = month\r\n"
                        "proration = elapsed\r\n"
                        "taxTreatment = gross\r\n"
                        "\r\n");
  }

  if (writer.overflow)
  {
    return ESP_ERR_INVALID_SIZE;
  }

  *outLength = writer.length;
  return ESP_OK;
}