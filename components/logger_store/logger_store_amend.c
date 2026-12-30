//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_store_amend.c - late amounts for a finished period's row
//-- ==========================================================================

#include "logger_store_amend.h"

#include <math.h>
#include <stdbool.h>

typedef struct
{
  ringFileKeyFields_t keys;
  loggerMeterRecord meter;
} AmendEntry;

static void setElectricCounters(loggerMeterRecord* record, const loggerStorePeriodAmounts* delta)
{
  float* const counters[4] = {&record->energyDeliveredTariff1Kwh,
                              &record->energyDeliveredTariff2Kwh, &record->energyReturnedTariff1Kwh,
                              &record->energyReturnedTariff2Kwh};

  for (int index = 0; index < 4; index++)
  {
    if ((delta->electricMask & (1u << index)) != 0u)
    {
      *counters[index] = (float)delta->electricKwh[index];
    }
  }
}

esp_err_t loggerStoreAmendRow(ringFileHandle_t* handle, uint64_t usedKey, uint64_t timeStamp,
                              const loggerStorePeriodAmounts* delta,
                              const loggerMeterRecord* fallback)
{
  AmendEntry entry;
  esp_err_t result = ringFileReadByKey(handle, usedKey, &entry);

  if (result == ESP_OK)
  {
    entry.meter.tariffAmountImportEuro += (float)delta->importEuro;
    entry.meter.tariffAmountExportEuro += (float)delta->exportEuro;
    entry.meter.tariffAmountGasEuro += (float)delta->gasEuro;

    if (delta->setFixedCosts)
    {
      entry.meter.networkCostsEuro = (float)delta->fixedCostsEuro;
    }

    if (delta->setGasCounter)
    {
      entry.meter.gasDeliveredM3 = (float)delta->gasCounterM3;
    }

    setElectricCounters(&entry.meter, delta);

    return ringFileUpdateByKey(handle, usedKey, entry.keys.timeStamp, &entry.meter);
  }

  if ((result != RING_FILE_STORE_ERR_KEY_NOT_FOUND) && (result != RING_FILE_STORE_ERR_RING_EMPTY))
  {
    return result;
  }

  //-- A counter correction alone is for a row that exists.
  if (delta->setGasCounter && !delta->setFixedCosts && (delta->importEuro == 0.0) &&
      (delta->exportEuro == 0.0) && (delta->gasEuro == 0.0))
  {
    return ESP_OK;
  }

  ringFileIterator_t iterator = {0};
  loggerMeterRecord record;
  bool found = false;
  bool newerThanAll = true;
  bool first = true;

  result = ringFileIteratorBegin(handle, &iterator, RING_FILE_ITER_NEWEST, NULL, &entry);

  while (result == ESP_OK)
  {
    if (first)
    {
      newerThanAll = entry.keys.usedKey < usedKey;
      first = false;
    }

    record = entry.meter;
    found = true;

    if (entry.keys.usedKey < usedKey)
    {
      break;
    }

    result = ringFileIteratorPrevious(handle, &iterator, &entry);
  }

  if ((result != ESP_OK) && (result != RING_FILE_STORE_ERR_ITER_END) &&
      (result != RING_FILE_STORE_ERR_RING_EMPTY))
  {
    return result;
  }

  if (!found)
  {
    if (fallback == NULL)
    {
      return ESP_ERR_NOT_FOUND;
    }

    record = *fallback;
  }

  record.tariffAmountImportEuro = (float)delta->importEuro;
  record.tariffAmountExportEuro = (float)delta->exportEuro;
  record.tariffAmountGasEuro = (float)delta->gasEuro;

  if (delta->setFixedCosts)
  {
    record.networkCostsEuro = (float)delta->fixedCostsEuro;
  }

  setElectricCounters(&record, delta);

  return newerThanAll ? ringFileAdd(handle, timeStamp, &record)
                      : ringFileEdit(handle, timeStamp, &record);
}

esp_err_t loggerStoreUpsertOpenRow(ringFileHandle_t* handle, const loggerStorePricingHooks* hooks,
                                   loggerMeterRing_t ring, uint64_t ringKey, uint64_t usedKey,
                                   uint64_t timeStamp, loggerMeterRecord* record)
{
  AmendEntry entry;
  double fixedCosts = 0.0;

  //-- Before the read: the hook may write the rows of periods that ended.
  bool accrues =
      (hooks->getOpenFixedCosts != NULL) && hooks->getOpenFixedCosts(ring, ringKey, &fixedCosts);
  esp_err_t result = ringFileReadByKey(handle, usedKey, &entry);

  float kept = (result == ESP_OK) ? entry.meter.networkCostsEuro : record->networkCostsEuro;
  record->networkCostsEuro = (accrues && !isnan(fixedCosts)) ? (float)fixedCosts : kept;

  record->tariffAmountImportEuro = 0.0f;
  record->tariffAmountExportEuro = 0.0f;
  record->tariffAmountGasEuro = 0.0f;

  if (result == ESP_OK)
  {
    record->tariffAmountImportEuro = entry.meter.tariffAmountImportEuro;
    record->tariffAmountExportEuro = entry.meter.tariffAmountExportEuro;
    record->tariffAmountGasEuro = entry.meter.tariffAmountGasEuro;
  }
  else if ((result != RING_FILE_STORE_ERR_KEY_NOT_FOUND) &&
           (result != RING_FILE_STORE_ERR_RING_EMPTY))
  {
    return result;
  }

  loggerStorePeriodBucket open;
  bool pending = (hooks->getOpenPeriod != NULL) && hooks->getOpenPeriod(ring, ringKey, &open);

  if (pending)
  {
    record->tariffAmountImportEuro += (float)open.amounts.importEuro;
    record->tariffAmountExportEuro += (float)open.amounts.exportEuro;
    record->tariffAmountGasEuro += (float)open.amounts.gasEuro;
  }

  result = ringFileUpsert(handle, timeStamp, record);

  if ((result == ESP_OK) && pending && (hooks->consumeOpenPeriod != NULL))
  {
    hooks->consumeOpenPeriod(ring, ringKey, &open.amounts);
  }

  return result;
}
