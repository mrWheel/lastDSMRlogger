//-- Use while the logger was off (issue #189): the real pricing engine, row
//-- amendment and ring file store across restarts and power cuts. Run from the
//-- repository root (managed_components must be present):
//--
//--   R=$PWD/managed_components/mrwheel__ring_file_store; C=$PWD/components; T=$PWD/tests/host
//--   (cd $TMPDIR && cc -I$T/stubs -I$C/logger_store/include -I$C/logger_tariffs/include \
//--      -I$C/logger_contract/include -I$R/include -I$R/src $T/test_restart_gap.c \
//--      $C/logger_contract/logger_contract.c $C/logger_store/logger_store_amend.c $R/src/*.c \
//--      -lm -o test_restart_gap && ./test_restart_gap)
//--
//-- Sabotage check: with the engine before issue #189 the first scenario must
//-- fail. Add -DSABOTAGE_NO_RESUME -DPRICING_SOURCE='"old_pricing.c"' -I$TMPDIR
//-- after `git show 7df60f0:components/logger_tariffs/logger_pricing.c >
//-- $TMPDIR/old_pricing.c`.

#include "pricing_harness.h"

#define IMPORT_PRICE 0.30
#define EXPORT_PRICE 0.10
#define GAS_PRICE 1.20

//-- Per minute: 10 Wh taken (T1), 4 Wh returned (T2), 1 litre of gas.
static uint64_t origin;
static uint32_t meterId = 1u;

static loggerTelegramReading readingAt(uint64_t now)
{
  const int64_t minutes = (int64_t)((now - origin) / 60u);
  const loggerTelegramReading value = {.hasTime = true,
                                       .timeUnix = now,
                                       .hasEdT1 = true,
                                       .edT1Wh = 1000000 + (10 * minutes),
                                       .hasErT2 = true,
                                       .erT2Wh = 500000 + (4 * minutes),
                                       .hasGas = true,
                                       .gasMilliM3 = 100000 + minutes,
                                       .hasGasTime = true,
                                       .gasTimeUnix = now,
                                       .meterId = meterId,
                                       .gasMeterId = meterId + 1u};
  return value;
}

static void deliver(const loggerTelegramReading* value, uint64_t now)
{
  testNow = (time_t)now;
  loggerTariffsPricingFeedReading(value);
  loggerTariffsPricingDrain();
  assert(lockDepth == 0);
}

static void snapshotCounters(const loggerTelegramReading* value, uint64_t now)
{
  testNow = (time_t)now;

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    uint64_t key = periodKeyFor(ring, now);
    loggerMeterRecord record = {.energyDeliveredTariff1Kwh = (float)value->edT1Wh / 1000.0f,
                                .energyReturnedTariff2Kwh = (float)value->erT2Wh / 1000.0f,
                                .gasDeliveredM3 = (float)value->gasMilliM3 / 1000.0f};
    assert(loggerStoreUpsertOpenRow(handles[ring], &hooks, ring, key, (20u * modulus[ring]) + key,
                                    stampFor(ring, key), &record) == ESP_OK);
  }
}

//-- One reading per minute with its snapshot.
static void run(uint64_t from, uint64_t to)
{
  for (uint64_t now = from; now <= to; now += 60u)
  {
    const loggerTelegramReading value = readingAt(now);
    deliver(&value, now);
    snapshotCounters(&value, now);
  }
}

static void syncRings(void)
{
  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
#ifndef SABOTAGE_NO_RESUME
    loggerTariffsPricingRingSync(ring);
#endif
    assert(ringFileSync(handles[ring]) == ESP_OK);
  }
}

//-- ---- power loss: the ring files as committed, the RAM gone ----

static unsigned char* disk[LOGGER_RING_COUNT];
static long diskLength[LOGGER_RING_COUNT];

static void keepDisk(void)
{
  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    char path[32];
    snprintf(path, sizeof path, "ring%d.rfs", ring);
    FILE* file = fopen(path, "rb");
    assert(file != NULL);
    fseek(file, 0, SEEK_END);
    diskLength[ring] = ftell(file);
    rewind(file);
    disk[ring] = realloc(disk[ring], (size_t)diskLength[ring]);
    assert(fread(disk[ring], 1u, (size_t)diskLength[ring], file) == (size_t)diskLength[ring]);
    fclose(file);
  }
}

static void reopenRings(void)
{
  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    char path[32];
    snprintf(path, sizeof path, "ring%d.rfs", ring);
    const ringFileOpenConfig_t config = {.expectedSchemaId = schema[ring],
                                         .expectedRecordSize = sizeof(loggerMeterRecord),
                                         .persistMode = RING_FILE_PERSIST_BUFFERED};
    assert(ringFileOpen(path, &config, &handles[ring]) == ESP_OK);
  }
}

static void restoreDisk(void)
{
  closeRings();

  for (int ring = 0; ring < LOGGER_RING_COUNT; ring++)
  {
    char path[32];
    snprintf(path, sizeof path, "ring%d.rfs", ring);
    FILE* file = fopen(path, "wb");
    assert(file != NULL);
    assert(fwrite(disk[ring], 1u, (size_t)diskLength[ring], file) == (size_t)diskLength[ring]);
    fclose(file);
  }

  reopenRings();
}

static void powerCut(void)
{
  keepDisk();
  restoreDisk();
  restartLogger();
}

static void freshRun(void)
{
  freshLogger();
  meterId = 1u;
}

//-- Sum of the rows of one ring over the periods of [from, to].
static void sumRows(loggerMeterRing_t ring, uint64_t from, uint64_t to, double sum[3])
{
  uint64_t last = 0u;
  sum[0] = sum[1] = sum[2] = 0.0;

  for (uint64_t at = from; at <= to; at += 600u)
  {
    const uint64_t key = periodKeyFor(ring, at);
    Row row;

    if ((key == last) ||
        (ringFileReadByKey(handles[ring], (20u * modulus[ring]) + key, &row) != ESP_OK))
    {
      continue;
    }

    last = key;
    sum[0] += row.meter.tariffAmountImportEuro;
    sum[1] += row.meter.tariffAmountExportEuro;
    sum[2] += row.meter.tariffAmountGasEuro;
  }
}

//-- Every ring holds exactly the use of [from, to], once.
static void expectTotals(uint64_t from, uint64_t to, int line)
{
  const double minutes = (double)(to - from) / 60.0;

  for (loggerMeterRing_t ring = LOGGER_RING_HOURS; ring < LOGGER_RING_COUNT; ring++)
  {
    double sum[3];
    sumRows(ring, from, to, sum);
    const double want[3] = {minutes * 0.010 * IMPORT_PRICE, minutes * 0.004 * EXPORT_PRICE,
                            minutes * 0.001 * GAS_PRICE};

    for (int index = 0; index < 3; index++)
    {
      if (fabs(sum[index] - want[index]) > 0.001)
      {
        printf("line %d: ring %d amount %d is %.5f, want %.5f\n", line, (int)ring, index,
               sum[index], want[index]);
        exit(1);
      }
    }
  }
}

#define totals(from, to) expectTotals((from), (to), __LINE__)

//-- Off from 'stop' until 'back': every missed hour has its amount and the
//-- counter at its end, flagged estimated.
static void testRestart(void)
{
  const uint64_t stop = origin + 1800u;
  const uint64_t back = origin + (30u * 3600u) + 900u;

  freshRun();
  run(origin, stop);
  syncRings();
  restartLogger();
  run(back, back + 600u);
  totals(origin, back + 600u);

  for (uint64_t hour = 1u; hour < 30u; hour++)
  {
    const Row row = rowAt(LOGGER_RING_HOURS, origin + (hour * 3600u));
    near(row.meter.tariffAmountImportEuro, 60.0 * 0.010 * IMPORT_PRICE);
    near(row.meter.tariffAmountGasEuro, 60.0 * 0.001 * GAS_PRICE);
    near(row.meter.energyDeliveredTariff1Kwh, 1000.0 + ((double)(hour + 1u) * 0.6));
    near(row.meter.gasDeliveredM3, 100.0 + ((double)(hour + 1u) * 0.06));
    loggerPricingAuxRecord aux;
    assert(loggerTariffsPricingGetAux(
        LOGGER_RING_HOURS, periodKeyFor(LOGGER_RING_HOURS, origin + (hour * 3600u)), &aux));
    assert((aux.flags & LOGGER_PRICING_AUX_ESTIMATED) != 0u);
  }

  //-- A second restart right after it adds nothing again.
  syncRings();
  restartLogger();
  run(back + 660u, back + 900u);
  totals(origin, back + 900u);
}

//-- The amounts priced after the last synchronisation are lost with the power;
//-- they are priced again, once, also with a second cut before any snapshot.
static void testPowerCut(void)
{
  const uint64_t synced = origin + 3000u;
  const uint64_t cut = origin + (2u * 3600u) + 1200u;
  const uint64_t back = cut + (3u * 3600u);

  freshRun();
  run(origin, synced);
  syncRings();
  run(synced + 60u, cut);
  powerCut();
  run(back, back + 300u);
  totals(origin, back + 300u);

  //-- Each ring resumes from its own synchronisation.
  freshRun();
  run(origin, synced);
  syncRings();
  run(synced + 60u, cut);
#ifndef SABOTAGE_NO_RESUME
  loggerTariffsPricingRingSync(LOGGER_RING_HOURS);
#endif
  assert(ringFileSync(handles[LOGGER_RING_HOURS]) == ESP_OK);
  powerCut();
  run(back, back + 300u);
  totals(origin, back + 300u);
}

//-- A synchronisation while a reading is priced but not yet in a row, after
//-- snapshots that did write rows: the old baseline may not stay.
static void testSyncWithWaitingAmounts(void)
{
  const uint64_t stop = origin + 1800u;
  const uint64_t waiting = stop + 1260u;
  const uint64_t back = origin + (5u * 3600u);
  double sum[3];

  freshRun();
  run(origin, stop);
  syncRings();
  run(stop + 60u, waiting - 60u);
  const loggerTelegramReading value = readingAt(waiting);
  deliver(&value, waiting);
  syncRings();
  powerCut();
  run(back, back);
  sumRows(LOGGER_RING_DAYS, origin, back, sum);
  assert(sum[0] <= (((double)(back - origin) / 60.0) * 0.010 * IMPORT_PRICE) + 0.001);
}

//-- A cut in the middle of a write may lose the gap but never doubles it.
static void testNeverDouble(void)
{
  const uint64_t stop = origin + 1800u;
  const uint64_t back = origin + (20u * 3600u);
  double sum[3];

  //-- Between the baselines and the ring commit of a synchronisation.
  freshRun();
  run(origin, stop);
  syncRings();
  run(stop + 60u, stop + 1200u);
  keepDisk();
  syncRings();
  restoreDisk();
  restartLogger();
  run(back, back);
  sumRows(LOGGER_RING_DAYS, origin, back, sum);
  assert(sum[0] <= (((double)(back - origin) / 60.0) * 0.010 * IMPORT_PRICE) + 0.001);

  //-- While the restart gap is being priced: every row committed by then
  //-- stays, and the next boot starts after the gap.
  freshRun();
  run(origin, stop);
  syncRings();
  restartLogger();
  const loggerTelegramReading value = readingAt(back);
  deliver(&value, back);
  closeRings();
  reopenRings();
  restartLogger();
  run(back + 60u, back + 120u);
  sumRows(LOGGER_RING_HOURS, origin, back + 120u, sum);
  assert(sum[0] <= (((double)(back + 120u - origin) / 60.0) * 0.010 * IMPORT_PRICE) + 0.001);
}

//-- Earlier firmware left no baselines; another meter, test data or an
//-- implausible jump are not priced.
static void testNotResumed(void)
{
  const uint64_t stop = origin + 1800u;
  const uint64_t back = origin + (5u * 3600u);
  double sum[3];

  for (int scenario = 0; scenario < 3; scenario++)
  {
    freshRun();
    run(origin, stop);
    syncRings();

    if (scenario == 0)
    {
      remove("baseline.state");
    }

    restartLogger();
    loggerTelegramReading value = readingAt(back);

    if (scenario == 1)
    {
      value.meterId = 77u;
      value.gasMeterId = 78u;
    }

    if (scenario == 2)
    {
      value.edT1Wh += 100000000;
      value.erT2Wh = 0;
      value.gasMilliM3 = 90000000;
    }

    deliver(&value, back);
    snapshotCounters(&value, back);
    sumRows(LOGGER_RING_DAYS, origin, back, sum);
    near(sum[0], 30.0 * 0.010 * IMPORT_PRICE);
    near(sum[1], 30.0 * 0.004 * EXPORT_PRICE);
    near(sum[2], 30.0 * 0.001 * GAS_PRICE);
  }

  //-- A meter exchanged while running starts its own count.
  freshRun();
  run(origin, stop);
  meterId = 9u;
  run(stop + 60u, stop + 120u);
  sumRows(LOGGER_RING_DAYS, origin, back, sum);
  near(sum[0], 31.0 * 0.010 * IMPORT_PRICE);
}

//-- Readings without a clock and skipped gas-only frames keep the baselines.
static void testFirstFrames(void)
{
  const uint64_t stop = origin + 1800u;
  const uint64_t back = origin + (6u * 3600u);

  freshRun();
  run(origin, stop);
  syncRings();
  restartLogger();

  loggerTelegramReading value = readingAt(back - 120u);
  value.hasTime = false;
  value.hasGasTime = false;
  deliver(&value, back - 120u);
  syncRings();

  loggerTelegramReading gasOnly = readingAt(back - 60u);
  gasOnly.hasEdT1 = false;
  gasOnly.hasErT2 = false;
  deliver(&gasOnly, back - 60u);

  run(back, back + 300u);
  totals(origin, back + 300u);
}

//-- Longer than the hour ring holds: the days and months still get it all.
static void testLongGap(void)
{
  const uint64_t stop = origin + 1800u;
  const uint64_t back = origin + (6u * 86400u);
  double sum[3];

  freshRun();
  run(origin, stop);
  syncRings();
  restartLogger();
  run(back, back + 60u);

  for (loggerMeterRing_t ring = LOGGER_RING_DAYS; ring < LOGGER_RING_COUNT; ring++)
  {
    sumRows(ring, origin, back + 60u, sum);
    near(sum[0], ((double)(back + 60u - origin) / 60.0) * 0.010 * IMPORT_PRICE);
  }

  near(rowAt(LOGGER_RING_HOURS, back - 3600u).meter.tariffAmountImportEuro,
       60.0 * 0.010 * IMPORT_PRICE);
  near(rowAt(LOGGER_RING_HOURS, back - (70u * 3600u)).meter.tariffAmountImportEuro,
       60.0 * 0.010 * IMPORT_PRICE);
}

//-- The stored dynamic schedule prices the part of the gap it covers.
static void testDynamicGap(void)
{
  const uint64_t stop = origin + 3540u;
  const uint64_t back = origin + (4u * 3600u);

  freshRun();
  run(origin, stop);
  syncRings();
  restartLogger();
  dynamicOn = true;
  feedIntervals[0] = (loggerTariffInterval){.startEpochS = (time_t)(origin + 7200u),
                                            .endEpochS = (time_t)(origin + 10800u),
                                            .hasImport = true,
                                            .importPricePerKwh = 0.50f};
  feedCount = 1u;
  run(back, back);

  near(rowAt(LOGGER_RING_HOURS, origin + 3600u).meter.tariffAmountImportEuro, 0.6 * IMPORT_PRICE);
  near(rowAt(LOGGER_RING_HOURS, origin + 7200u).meter.tariffAmountImportEuro, 0.6 * 0.50);
  near(rowAt(LOGGER_RING_HOURS, origin + 10800u).meter.tariffAmountImportEuro, 0.6 * IMPORT_PRICE);
  dynamicOn = false;
}

int main(void)
{
  setup();
  origin = at(2026, 12, 30, 10, 0);
  newContract();
  addRevision(1, "2026-01-01 00:00", IMPORT_PRICE, IMPORT_PRICE, EXPORT_PRICE, GAS_PRICE, NAN);

  testRestart();
  testPowerCut();
  testNeverDouble();
  testSyncWithWaitingAmounts();
#ifndef SABOTAGE_NO_RESUME
  testNotResumed();
#endif
  testFirstFrames();
  testLongGap();
  testDynamicGap();

  closeRings();
  removeFiles();
  puts("restart gap tests passed");
  return 0;
}
