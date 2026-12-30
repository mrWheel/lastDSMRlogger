//-- Late gas (issue #132): the real pricing engine, row amendment and ring file
//-- store. Run from the repository root (managed_components must be present):
//--
//--   R=$PWD/managed_components/mrwheel__ring_file_store; C=$PWD/components; T=$PWD/tests/host
//--   (cd $TMPDIR && cc -I$T/stubs -I$C/logger_store/include -I$C/logger_tariffs/include \
//--      -I$C/logger_contract/include -I$R/include -I$R/src $T/test_late_gas.c \
//--      $C/logger_contract/logger_contract.c $C/logger_store/logger_store_amend.c $R/src/*.c \
//--      -lm -o test_late_gas && ./test_late_gas)

#include "pricing_harness.h"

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
    testNow = (time_t)now;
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
  Row row = rowAt(ring, when);
  near(row.meter.tariffAmountImportEuro, importEuro);
  near(row.meter.tariffAmountGasEuro, gasEuro);
}

//-- A meter whose gas reading (captured every `every` seconds) is published
//-- `lag` seconds later; snapshots hold the newest value seen. The use differs
//-- per hour (1, 2 or 3 litres per minute): steady use would hide a shift.
static void feedPublished(uint64_t start, uint64_t until, uint64_t every, uint64_t lag,
                          uint64_t offset)
{
  for (uint64_t now = start; now <= until; now += 60u)
  {
    uint64_t seen = now - start - lag;
    uint64_t captured = (now < (start + lag + offset))
                            ? start
                            : start + offset + (((seen - offset) / every) * every);
    int64_t milli = 100000;

    for (uint64_t at = start + 60u; at <= captured; at += 60u)
    {
      milli += 1 + (int64_t)(((at - start - 1u) / 3600u) % 3u);
    }

    const loggerTelegramReading reading = {.hasTime = true,
                                           .timeUnix = now,
                                           .hasGas = true,
                                           .gasMilliM3 = milli,
                                           .hasGasTime = true,
                                           .gasTimeUnix = captured};
    testNow = (time_t)now;
    loggerTariffsPricingFeedReading(&reading);
    loggerTariffsPricingDrain();
    testGasCounterM3 = (float)milli / 1000.0f;
    snapshot(now);
  }
}

//-- The m3 of a row (counter difference with the row before) and its amount
//-- describe the same gas.
static void expectGasAgrees(loggerMeterRing_t ring, uint64_t when, uint64_t before)
{
  Row row = rowAt(ring, when);
  double m3 = (double)row.meter.gasDeliveredM3 - (double)rowAt(ring, before).meter.gasDeliveredM3;

  if (fabs((m3 * 1.20) - row.meter.tariffAmountGasEuro) > 0.005)
  {
    printf("ring %d: %.3f m3 but %.4f euro\n", (int)ring, m3, row.meter.tariffAmountGasEuro);
    exit(1);
  }
}

static void testGasRows(void)
{
  const uint64_t start = at(2026, 12, 31, 20, 0);
  //-- Capture interval, publication lag and capture grid offset: hourly on the
  //-- hour, 5-minute late, and a grid that straddles the boundaries.
  const uint64_t cases[][3] = {{3600u, 180u, 0u}, {300u, 120u, 0u}, {420u, 120u, 60u}};

  for (int index = 0; index < 3; index++)
  {
    freshLogger();
    feedPublished(start, start + (8u * 3600u) + 600u, cases[index][0], cases[index][1],
                  cases[index][2]);

    for (uint64_t hour = 1; hour < 7u; hour++)
    {
      expectGasAgrees(LOGGER_RING_HOURS, start + (hour * 3600u), start + ((hour - 1u) * 3600u));
    }

    expectGasAgrees(LOGGER_RING_DAYS, start + (5u * 3600u), start);
    expectGasAgrees(LOGGER_RING_MONTHS, start + (5u * 3600u), start);
  }

  testGasCounterM3 = 0.0f;
}

#define HOUR_IMPORT 0.180
#define HOUR_GAS 0.072

int main(void)
{
  setup();
  newContract();
  addRevision(1, "2026-01-01 00:00", 0.30, 0.30, 0.0, 1.20, NAN);
  testGasRows();

  //-- Across hour, day, month and year, with 5-minute and hourly gas.
  const uint64_t start = at(2026, 12, 31, 22, 0);
  const uint64_t gasIntervals[] = {300u, 3600u};

  for (int run = 0; run < 2; run++)
  {
    freshLogger();
    feed(start, start, start + (4u * 3600u) + 60u, gasIntervals[run], true);

    for (uint64_t hour = 0; hour < 4u; hour++)
    {
      expectRow(LOGGER_RING_HOURS, start + (hour * 3600u), HOUR_IMPORT, HOUR_GAS);
    }

    expectRow(LOGGER_RING_DAYS, start, 2 * HOUR_IMPORT, 2 * HOUR_GAS);
    expectRow(LOGGER_RING_MONTHS, start, 2 * HOUR_IMPORT, 2 * HOUR_GAS);
  }

  //-- A reboot inside a period continues the stored amounts.
  freshLogger();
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
    expectRow(LOGGER_RING_MONTHS, at(2026, 11, 15, 0, 0), 0.0, 0.25 * count);
  }

  //-- A replaced open amount drops the pending share only.
  feed(start, start + 3960u, start + 4200u, 300u, false);
  uint64_t hourKey = periodKeyFor(LOGGER_RING_HOURS, start + 4200u);
  loggerStorePeriodBucket bucket;
  loggerTariffsPricingDiscardOpenAmount(LOGGER_RING_HOURS, hourKey, LOGGER_STORE_AMOUNT_IMPORT);
  assert(loggerTariffsPricingGetOpenBucket(LOGGER_RING_HOURS, hourKey, &bucket));
  assert((bucket.amounts.importEuro == 0.0) && (bucket.amounts.gasEuro > 0.0));

  //-- A long gap without snapshots skips no slice.
  freshLogger();
  feed(start, start, start + 60u, 300u, true);
  feed(start, start + (30u * 3600u), start + (30u * 3600u) + 60u, 300u, true);

  for (uint64_t hour = 1; hour < 30u; hour++)
  {
    expectRow(LOGGER_RING_HOURS, start + (hour * 3600u), HOUR_IMPORT, HOUR_GAS);
  }

  closeRings();
  removeFiles();
  puts("late gas tests passed");
  return 0;
}
