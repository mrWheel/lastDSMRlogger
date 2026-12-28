#!/usr/bin/env python3
"""Rings are synchronised also without a snapshot (issue #140)."""
import re
import subprocess
import tempfile
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
source = (repo / "components/logger_store/logger_store.c").read_text()


def extract(pattern):
    match = re.search(pattern, source, re.M | re.S)
    if match is None:
        raise SystemExit("not found: " + pattern)
    return match.group(0)


harness = (
    r"""
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int loggerMeterRing_t;
enum { LOGGER_RING_HOURS, LOGGER_RING_DAYS, LOGGER_RING_MONTHS, LOGGER_RING_COUNT };
typedef struct { void* handle; } MeterRing;
static MeterRing rings[LOGGER_RING_COUNT] = {{rings}, {rings}, {rings}};
typedef struct { uint16_t rfsSyncHoursMinutes, rfsSyncDaysMinutes, rfsSyncMonthsMinutes; } loggerSettingsConfig;
#define ESP_OK 0
#define LOGGER_SETTINGS_RFS_SYNC_HOURS_DEFAULT_MINUTES 10
#define LOGGER_SETTINGS_RFS_SYNC_DAYS_DEFAULT_MINUTES 60
#define LOGGER_SETTINGS_RFS_SYNC_MONTHS_DEFAULT_MINUTES 360
#define LOGGER_SETTINGS_RFS_SYNC_MIN_MINUTES 1
#define LOGGER_SETTINGS_RFS_SYNC_MAX_MINUTES 1440
#define LOGGER_LOGI(tag, ...) ((void)0)
#define loggerControlConsoleEvent(...) ((void)0)
#define portTICK_PERIOD_MS 1
static uint64_t ticks = 1000u;
static uint64_t xTaskGetTickCount(void) { return ticks; }
static int loggerSettingsLoad(loggerSettingsConfig* out) { memset(out, 0, sizeof *out); return ESP_OK; }
static bool syncRequested;
static int8_t syncForcedRing = -1;
static int token;
static int* syncDoneSem = &token;
static void xSemaphoreGive(int* sem) { (*sem)++; }
static int syncs[LOGGER_RING_COUNT];
static void syncRing(loggerMeterRing_t ring) { syncs[ring]++; }
static bool meterRingKey(const MeterRing* ring, uint64_t stamp, uint64_t* key)
{
  (void)ring;
  *key = stamp;
  return true;
}
"""
    + extract(r"^static bool ringSyncDue\(.*?^\}\n")
    + extract(r"^typedef struct\n\{\n  uint64_t lastSyncMs\[.*?^\} RingSyncState;\n")
    + extract(r"^static void runSyncPass\(.*?^\}\n")
    + r"""
int main(void)
{
  RingSyncState state = {0};
  runSyncPass(&state, 5u);
  assert(syncs[0] == 1 && syncs[1] == 1 && syncs[2] == 1 && token == 1);

  //-- No telegram: nothing is due before the interval.
  ticks += 60000u;
  runSyncPass(&state, 0u);
  assert(syncs[0] == 1 && token == 1);

  //-- A requested sync runs and answers, for all rings or one.
  syncRequested = true;
  runSyncPass(&state, 0u);
  assert(syncs[0] == 2 && syncs[2] == 2 && token == 2);
  syncForcedRing = LOGGER_RING_DAYS;
  runSyncPass(&state, 0u);
  assert(syncs[0] == 2 && syncs[1] == 3 && token == 3);

  //-- The interval still commits staged amendments.
  ticks += 10u * 60000u;
  runSyncPass(&state, 0u);
  assert(syncs[0] == 3 && syncs[1] == 3);
  puts("sync pass tests passed");
  return 0;
}
"""
)

#-- A refused snapshot must not end the round before the sync pass.
task = extract(r"^static void storeTask\(void\* argument\)\n\{.*?^\}\n")
if not re.search(r"timeStamp = 0u;\n    \}\n\n    runSyncPass\(&syncState, timeStamp\);", task):
    raise AssertionError("the store task must run the sync pass after a refused snapshot")

with tempfile.TemporaryDirectory(prefix="lastdsmr-pass-") as directory:
    out = Path(directory) / "pass.c"
    out.write_text(harness)
    binary = Path(directory) / "pass"
    subprocess.run(["cc", "-fsanitize=address,undefined", str(out), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
