//-- Contract-based pricing engine (issue #187, AT03-AT08 and AT10). Run from
//-- the repository root (managed_components must be present):
//--
//--   R=$PWD/managed_components/mrwheel__ring_file_store; C=$PWD/components; T=$PWD/tests/host
//--   (cd $TMPDIR && cc -I$T/stubs -I$C/logger_store/include -I$C/logger_tariffs/include \
//--      -I$C/logger_contract/include -I$R/include -I$R/src $T/test_pricing_contract.c \
//--      $C/logger_contract/logger_contract.c $C/logger_store/logger_store_amend.c $R/src/*.c \
//--      -lm -o test_pricing_contract && ./test_pricing_contract)
//--
//-- Sabotage check: the dynamic priority scenario must fail on the engine of
//-- step 1. Add -DSABOTAGE_OLD -DPRICING_SOURCE='"old_pricing.c"' after
//-- `git show 0a65ab5:components/logger_tariffs/logger_pricing.c > $TMPDIR/old_pricing.c`
//-- (and -I$TMPDIR).

#include "pricing_harness.h"

//-- Feeds one reading and prices it.
static void reading(uint64_t when, int64_t t1, int64_t t2, int64_t out, int64_t gas)
{
  const loggerTelegramReading value = {.hasTime = true,
                                       .timeUnix = when,
                                       .hasEdT1 = true,
                                       .edT1Wh = t1,
                                       .hasEdT2 = true,
                                       .edT2Wh = t2,
                                       .hasErT1 = true,
                                       .erT1Wh = out,
                                       .hasGas = true,
                                       .gasMilliM3 = gas};
  testNow = (time_t)when;
  loggerTariffsPricingFeedReading(&value);
  loggerTariffsPricingDrain();
  assert(lockDepth == 0);
}

//-- The open hour bucket after a move of the counters from a zero baseline.
static loggerStorePeriodBucket priced(uint64_t from, uint64_t to, int64_t t1, int64_t t2,
                                      int64_t out, int64_t gas)
{
  restartLogger();
  remove("pricing.aux");
  reading(from, 0, 0, 0, 0);
  reading(to, t1, t2, out, gas);

  loggerStorePeriodBucket bucket;
  assert(loggerTariffsPricingGetOpenBucket(LOGGER_RING_MONTHS,
                                           periodKeyFor(LOGGER_RING_MONTHS, from), &bucket));
  return bucket;
}

static void setInterval(size_t index, uint64_t from, uint64_t to, double in, double out, double gas)
{
  feedIntervals[index] = (loggerTariffInterval){.startEpochS = (int64_t)from,
                                                .endEpochS = (int64_t)to,
                                                .importPricePerKwh = (float)in,
                                                .exportPricePerKwh = (float)out,
                                                .gasPricePerM3 = (float)gas,
                                                .hasImport = !isnan(in),
                                                .hasExport = !isnan(out),
                                                .hasGas = !isnan(gas)};
  feedCount = index + 1;
}

//-- Runs before any contract is installed: only the feed prices, the rest is
//-- unpriced.
static void testWithoutContract(void)
{
  documentLength = 0;
  freshLogger();
  dynamicOn = true;
  const uint64_t from = at(2026, 6, 1, 10, 0);
  const uint64_t to = from + 600;
  setInterval(0, from, to, 0.31, NAN, NAN);
  loggerStorePeriodBucket bucket = priced(from, to, 1000, 0, 1000, 1000);
  near(bucket.amounts.importEuro, 0.31);
  near(bucket.amounts.exportEuro, 0.0);
  near(bucket.amounts.gasEuro, 0.0);
  near(bucket.exportWh, 1000.0);
#ifndef SABOTAGE_OLD
  assert(bucket.priceFlags == (LOGGER_PRICING_AUX_DYNAMIC | LOGGER_PRICING_AUX_UNPRICED));

  //-- The flag reaches the auxiliary record.
  loggerPricingAuxRecord record;
  assert(loggerTariffsPricingGetAux(LOGGER_RING_MONTHS, 2606, &record));
  assert((record.flags & LOGGER_PRICING_AUX_UNPRICED) != 0u);
#endif
}

//-- AT04: the dynamic price wins per channel while enabled.
static void testDynamicPriority(void)
{
  newContract();
  addRevision(1, "2026-01-01 00:00", 0.25, 0.25, 0.10, 1.00, NAN);
  freshLogger();

  const uint64_t from = at(2026, 6, 1, 10, 0);
  const uint64_t to = from + 600;
  setInterval(0, from, to, 0.31, NAN, NAN);

  near(priced(from, to, 1000, 0, 1000, 1000).amounts.importEuro, 0.25);
  dynamicOn = true;
  loggerStorePeriodBucket bucket = priced(from, to, 1000, 0, 1000, 1000);
  near(bucket.amounts.importEuro, 0.31);
  //-- Missing export and gas prices fall back on their own.
  near(bucket.amounts.exportEuro, 0.10);
  near(bucket.amounts.gasEuro, 1.00);
#ifndef SABOTAGE_OLD
  assert(bucket.priceFlags == LOGGER_PRICING_AUX_DYNAMIC);
#endif

  //-- Zero and negative prices are prices, dynamic gas overrides.
  setInterval(0, from, to, 0.0, -0.05, 1.50);
  bucket = priced(from, to, 1000, 0, 1000, 1000);
  near(bucket.amounts.importEuro, 0.0);
  near(bucket.amounts.exportEuro, -0.05);
  near(bucket.amounts.gasEuro, 1.50);

  //-- No interval, or another currency: the contract.
  feedCount = 0;
  near(priced(from, to, 1000, 0, 0, 0).amounts.importEuro, 0.25);
  setInterval(0, from, to, 0.31, NAN, NAN);
  feedCurrency = "USD";
  near(priced(from, to, 1000, 0, 0, 0).amounts.importEuro, 0.25);
  feedCurrency = "EUR";
}

//-- AT06, AT07, AT08.
static void testAmounts(void)
{
  newContract();
  addRevision(1, "2026-01-01 00:00", 0.25372, 0.30799, 0.002, 1.73468, NAN);
  freshLogger();

  const uint64_t from = at(2026, 6, 1, 10, 0);
  loggerStorePeriodBucket bucket = priced(from, from + 600, 100000, 100000, 0, 10000);
  near(bucket.amounts.importEuro, 56.171);
  near(bucket.amounts.gasEuro, 17.3468);

  const double exportRates[] = {0.002, 0.0, -0.01};

  for (int index = 0; index < 3; index++)
  {
    newContract();
    addRevision(1, "2026-01-01 00:00", 0.25, 0.25, exportRates[index], 1.0, NAN);
    freshLogger();
    bucket = priced(from, from + 600, 300000, 0, 100000, 0);
    near(bucket.amounts.importEuro - bucket.amounts.exportEuro, 75.0 - 100.0 * exportRates[index]);
  }
}

//-- AT03: every preinstalled revision takes over by itself, also after a
//-- restart. AT05: a delta across boundaries is split by time, nothing lost.
static void testBoundaries(void)
{
  newContract();
  addRevision(1, "2026-01-17 20:09", 0.10, 0.10, 0.0, 1.0, NAN);
  addRevision(2, "2027-01-01 00:00", 0.20, 0.20, 0.0, 2.0, NAN);
  addRevision(3, "2027-01-08 00:00", 0.40, 0.40, 0.0, 4.0, NAN);
  freshLogger();

  const uint64_t days[] = {at(2026, 12, 31, 12, 0), at(2027, 1, 1, 12, 0), at(2027, 1, 8, 12, 0)};
  const double rates[] = {0.10, 0.20, 0.40};

  for (int run = 0; run < 2; run++)
  {
    for (int index = 0; index < 3; index++)
    {
      restartLogger();
      near(priced(days[index], days[index] + 600, 1000, 0, 0, 0).amounts.importEuro, rates[index]);
    }
  }

  //-- A revision at 10:30 and a dynamic interval edge at 10:15.
  newContract();
  addRevision(1, "2026-01-01 00:00", 0.10, 0.10, 0.0, 1.0, NAN);
  addRevision(2, "2026-06-01 10:30", 0.40, 0.40, 0.0, 4.0, NAN);
  freshLogger();
  dynamicOn = true;
  const uint64_t ten = at(2026, 6, 1, 10, 0);
  setInterval(0, ten, ten + 900, 0.80, NAN, NAN);
  loggerStorePeriodBucket bucket = priced(ten, ten + 3600, 1000, 0, 0, 1000);
  near(bucket.amounts.importEuro, 0.25 * 0.80 + 0.25 * 0.10 + 0.5 * 0.40);
  near(bucket.amounts.gasEuro, 0.5 * 1.0 + 0.5 * 4.0);
  near(bucket.importWh, 1000.0);
  near(bucket.gasMilliM3, 1000.0);
  assert(bucket.estimated);

  //-- A short gap across the boundary is an estimate too; inside a price not.
  dynamicOn = false;
  assert(priced(ten + 1770, ten + 1830, 60, 0, 0, 0).estimated);
  assert(!priced(ten + 60, ten + 120, 60, 0, 0, 0).estimated);

  //-- A dynamic hole: the next interval starts inside the gap.
  dynamicOn = true;
  setInterval(0, ten + 300, ten + 900, 0.80, NAN, NAN);
  near(priced(ten, ten + 600, 1000, 0, 0, 0).amounts.importEuro, 0.5 * 0.10 + 0.5 * 0.80);

  //-- Delayed gas is priced at its capture time, before the revision.
  dynamicOn = false;
  restartLogger();
  remove("pricing.aux");
  loggerTelegramReading late = {
      .hasTime = true, .timeUnix = ten + 1200, .hasGas = true, .hasGasTime = true};
  late.gasTimeUnix = ten + 600;
  loggerTariffsPricingFeedReading(&late);
  drainAt(ten + 1200);
  late.timeUnix = ten + 2400;
  late.gasTimeUnix = ten + 1500;
  late.gasMilliM3 = 1000;
  loggerTariffsPricingFeedReading(&late);
  drainAt(ten + 2400);
  loggerStorePeriodBucket gas;
  assert(loggerTariffsPricingGetOpenBucket(LOGGER_RING_MONTHS, 2606, &gas));
  near(gas.amounts.gasEuro, 1.0);

  //-- The 25 hour day: nothing is lost across the repeated hour.
  restartLogger();
  const uint64_t night = at(2026, 10, 25, 0, 0);
  near(priced(night, night + 4 * 3600, 4000, 0, 0, 0).amounts.importEuro, 1.60);

  //-- A reading without a usable clock prices nothing.
  restartLogger();
  remove("pricing.aux");
  reading(ten, 0, 0, 0, 0);
  reading(1000, 500, 0, 0, 0);
  reading(ten + 600, 1000, 0, 0, 0);
  loggerStorePeriodBucket none;
  assert(!loggerTariffsPricingGetOpenBucket(LOGGER_RING_MONTHS, 2606, &none));
}

#ifndef SABOTAGE_OLD
static void januaryContract(double first, double second)
{
  newContract();
  addRevision(1, "2026-01-01 00:00", 0.25, 0.25, 0.0, 1.0, first);
  addRevision(2, "2027-01-08 00:00", 0.25, 0.25, 0.0, 1.0, second);
}

//-- Runs the logger without telegrams from one instant to another.
static void idle(uint64_t from, uint64_t to, uint64_t step)
{
  for (uint64_t now = from; now < to; now += step)
  {
    drainAt(now);
  }

  drainAt(to);
}

static double daySum(uint64_t first, int days)
{
  double sum = 0.0;

  for (int day = 0; day < days; day++)
  {
    sum += rowAt(LOGGER_RING_DAYS, first + (uint64_t)day * 86400u + 43200u).meter.networkCostsEuro;
  }

  return sum;
}

//-- AT10: proration, without telegrams, across restarts and downtime.
static void testFixedCosts(void)
{
  januaryContract(75.00, 44.08);
  freshLogger();

  const uint64_t jan = at(2027, 1, 1, 0, 0);
  const uint64_t feb = at(2027, 2, 1, 0, 0);
  snapshot(jan);
  idle(jan, at(2027, 1, 10, 7, 30), 1800);
  near(rowAt(LOGGER_RING_HOURS, at(2027, 1, 9, 3, 0)).meter.networkCostsEuro, 44.08 / 31 / 24);
  near(rowAt(LOGGER_RING_DAYS, at(2027, 1, 7, 12, 0)).meter.networkCostsEuro, 75.0 / 31);
  snapshot(at(2027, 1, 10, 7, 30));
  near(rowAt(LOGGER_RING_MONTHS, jan).meter.networkCostsEuro,
       7 * 75.0 / 31 + (2 + 7.5 / 24) * 44.08 / 31);

  //-- A restart accrues the unsaved stretch once, not twice.
  restartLogger();
  idle(at(2027, 1, 10, 8, 10), at(2027, 1, 20, 0, 0), 3600);
  //-- Twelve days off: the closed periods are still complete.
  restartLogger();
  idle(feb, feb, 60);
  //-- 51.06 as displayed.
  const double january = 7 * 75.0 / 31 + 24 * 44.08 / 31;
  near(rowAt(LOGGER_RING_MONTHS, jan).meter.networkCostsEuro, january);
  near(daySum(jan, 31), january);

  idle(feb, at(2027, 3, 1, 0, 0), 6 * 3600);
  near(rowAt(LOGGER_RING_MONTHS, feb).meter.networkCostsEuro, 44.08);

  //-- Both daylight-saving months: every day an equal share, no hour twice.
  for (int month = 3; month <= 10; month += 7)
  {
    newContract();
    addRevision(1, "2026-01-01 00:00", 0.25, 0.25, 0.0, 1.0, 31.00);
    freshLogger();
    const uint64_t first = at(2026, month, 1, 0, 0);
    idle(first, at(2026, month + 1, 1, 0, 0), 1500);
    near(rowAt(LOGGER_RING_MONTHS, first).meter.networkCostsEuro, 31.0);
    near(rowAt(LOGGER_RING_DAYS, at(2026, month, (month == 3) ? 29 : 25, 12, 0))
             .meter.networkCostsEuro,
         1.0);
  }

  //-- A backdated contract change never reprices what has accrued.
  januaryContract(75.00, 75.00);
  freshLogger();
  idle(jan, at(2027, 1, 16, 0, 0), 3600);
  januaryContract(31.00, 31.00);
  loggerTariffsPricingRequestReload();
  drainAt(at(2027, 1, 16, 0, 0));
  idle(at(2027, 1, 16, 0, 0), feb, 3600);
  near(rowAt(LOGGER_RING_MONTHS, jan).meter.networkCostsEuro, 75.0 * 15 / 31 + 16.0);

  //-- Explicit zero and negative charges own nc as well.
  const double fees[] = {0.0, -31.0};

  for (int index = 0; index < 2; index++)
  {
    januaryContract(fees[index], fees[index]);
    freshLogger();
    idle(jan, feb, 6 * 3600);
    near(rowAt(LOGGER_RING_MONTHS, jan).meter.networkCostsEuro, fees[index]);
  }
}

//-- Section 9: a row imported without amounts is marked, also across a restart.
static void testMarkImported(void)
{
  freshLogger();
  const uint64_t when = at(2026, 6, 1, 12, 0);
  const uint64_t key = periodKeyFor(LOGGER_RING_DAYS, when);
  loggerPricingAuxRecord record;

  loggerTariffsPricingMarkImported(LOGGER_RING_DAYS, key, false);
  assert(loggerTariffsPricingGetAux(LOGGER_RING_DAYS, key, &record));
  assert(record.flags == LOGGER_PRICING_AUX_ESTIMATED);
  loggerTariffsPricingMarkImported(LOGGER_RING_DAYS, key, true);
  assert(loggerTariffsPricingGetAux(LOGGER_RING_DAYS, key, &record));
  assert((record.flags & LOGGER_PRICING_AUX_UNPRICED) != 0u);
}

//-- AT10: the upgrade takes over a row that holds the whole prorated month.
static void testUpgrade(void)
{
  const uint64_t jan = at(2027, 1, 1, 0, 0);
  const uint64_t half = at(2027, 1, 16, 0, 0);
  januaryContract(75.00, 75.00);
  freshLogger();

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    const loggerMeterRecord legacy = {.networkCostsEuro =
                                          (ring == LOGGER_RING_HOURS)  ? 75.0f / 744.0f
                                          : (ring == LOGGER_RING_DAYS) ? 75.0f / 31.0f
                                                                       : 75.0f};
    uint64_t key = periodKeyFor(ring, half);
    assert(ringFileUpsert(handles[ring], stampFor(ring, key), &legacy) == ESP_OK);
  }

  snapshot(half);
  near(rowAt(LOGGER_RING_MONTHS, jan).meter.networkCostsEuro, 75.0 * 15 / 31);
  idle(half, at(2027, 2, 1, 0, 0), 3600);
  near(rowAt(LOGGER_RING_MONTHS, jan).meter.networkCostsEuro, 75.0);
  near(rowAt(LOGGER_RING_DAYS, half).meter.networkCostsEuro, 75.0 / 31);

  //-- A contract without recurring charges leaves nc to the old setting.
  newContract();
  addRevision(1, "2026-01-01 00:00", 0.25, 0.25, 0.0, 1.0, NAN);
  freshLogger();
  drainAt(half);
  double euro = 0.0;
  assert(!loggerTariffsPricingGetOpenFixedCosts(LOGGER_RING_MONTHS, 2701, &euro));
}

//-- Step 3: an accrual of an unaccepted document follows the migrated charge,
//-- and a month without any charge keeps its row instead of becoming zero.
static void testMigratedAccrual(void)
{
  const uint64_t jan = at(2027, 1, 1, 0, 0);
  const uint64_t half = at(2027, 1, 16, 0, 0);
  const uint64_t feb = at(2027, 2, 1, 0, 0);
  januaryContract(10.00, 10.00);
  freshLogger();
  idle(jan, half, 3600);
  snapshot(half);

  januaryContract(75.00, 75.00);
  migrationResult = LOGGER_CONTRACT_MIGRATE_COMMIT;
  migrationMarks = 0;
  restartLogger();
  drainAt(half);
  assert(migrationMarks == 1);
  snapshot(half);
  near(rowAt(LOGGER_RING_MONTHS, jan).meter.networkCostsEuro, 75.0 * 15 / 31);

  //-- The accepted document has no recurring charge.
  newContract();
  addRevision(1, "2026-01-01 00:00", 0.25, 0.25, 0.0, 1.0, NAN);
  loggerTariffsPricingRequestReload();
  drainAt(half);
  idle(half, feb, 3600);
  near(rowAt(LOGGER_RING_MONTHS, jan).meter.networkCostsEuro, 75.0 * 15 / 31);

  const loggerMeterRecord stored = {.networkCostsEuro = 42.0f};
  uint64_t key = periodKeyFor(LOGGER_RING_MONTHS, feb);
  assert(ringFileUpsert(handles[LOGGER_RING_MONTHS], stampFor(LOGGER_RING_MONTHS, key), &stored) ==
         ESP_OK);
  snapshot(feb + 600);
  near(rowAt(LOGGER_RING_MONTHS, feb).meter.networkCostsEuro, 42.0);
  idle(feb + 600, at(2027, 3, 1, 1, 0), 6 * 3600);
  near(rowAt(LOGGER_RING_MONTHS, feb).meter.networkCostsEuro, 42.0);
}
#endif

int main(void)
{
  setup();
#ifndef SABOTAGE_OLD
  testWithoutContract();
#endif
  testDynamicPriority();
#ifndef SABOTAGE_OLD
  testAmounts();
  testBoundaries();
  testFixedCosts();
  testUpgrade();
  testMarkImported();
  testMigratedAccrual();
#endif
  closeRings();
  removeFiles();
  puts("pricing contract tests passed");
  return 0;
}
