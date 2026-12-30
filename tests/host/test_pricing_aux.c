//-- Auxiliary billing records (issue #135): kept per ring, with the price
//-- flags, and a file written by earlier firmware still loads (issue #187).
//-- Build like test_late_gas.c.

#include "pricing_harness.h"

static void addRecord(loggerMeterRing_t ring, uint32_t key)
{
  const loggerPricingAuxRecord record = {.ring = (uint8_t)ring, .key = key};
  auxUpsert(&record);
}

int main(void)
{
  setup();
  removeFiles();

  //-- Weeks of hour records leave the month and day records alone.
  addRecord(LOGGER_RING_MONTHS, 2601);
  addRecord(LOGGER_RING_DAYS, 260201);

  for (uint32_t hour = 0; hour < 500u; hour++)
  {
    addRecord(LOGGER_RING_HOURS, 26010100u + hour);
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

  addRecord(LOGGER_RING_MONTHS, 2602);
  assert((auxFind(LOGGER_RING_MONTHS, 2602) != NULL) && (auxCount == PRICING_AUX_MAX_RECORDS));
  assert(auxFind(LOGGER_RING_HOURS, 1) == NULL);

  //-- The record layout and file version are unchanged, so an earlier file
  //-- loads; its accrual flags do not reach the bucket, the estimate does.
  assert((sizeof(loggerPricingAuxRecord) == 48u) && (PRICING_AUX_VERSION == 1u));
  auxCount = 0u;
  const loggerPricingAuxRecord old = {.ring = LOGGER_RING_DAYS,
                                      .key = 260131,
                                      .coveredSec = 60u,
                                      .chargeAccrualEuro = 2.5f,
                                      .flags = LOGGER_PRICING_AUX_ESTIMATED |
                                               LOGGER_PRICING_AUX_CONTRACT |
                                               LOGGER_PRICING_AUX_PARTIAL};
  auxUpsert(&old);
  auxSave();
  auxCount = 0u;
  auxLoad();
  assert((auxCount == 1u) && (memcmp(&auxRecords[0], &old, sizeof old) == 0));
  loggerStorePeriodBucket bucket = {.key = 260131};
  bucketMergeAux(LOGGER_RING_DAYS, &bucket);
  assert(bucket.estimated && (bucket.priceFlags == 0u) && (bucket.coveredSec == 60u));

  //-- The new flags round-trip through the record.
  bucket.priceFlags = LOGGER_PRICING_AUX_UNPRICED | LOGGER_PRICING_AUX_DYNAMIC;
  loggerPricingAuxRecord record;
  auxBuildRecord(LOGGER_RING_DAYS, &bucket, &record);
  assert(record.flags ==
         (LOGGER_PRICING_AUX_ESTIMATED | LOGGER_PRICING_AUX_UNPRICED | LOGGER_PRICING_AUX_DYNAMIC));

  removeFiles();
  puts("pricing aux tests passed");
  return 0;
}
