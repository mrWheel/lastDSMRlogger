#!/usr/bin/env python3
"""The editor and export walk returns every row once (issues #139 and #147)."""
import re
import subprocess
import tempfile
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
source = (repo / "components/logger_store/logger_store.c").read_text()
library = repo / "managed_components/mrwheel__ring_file_store"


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
#include "ring_file_store.h"
#define EDITOR_MAX_ENTRIES 80u
#define LOGGER_LOGW(tag, ...) ((void)0)
#define esp_err_to_name(code) ""
typedef int loggerMeterRing_t;
typedef struct { ringFileKeyFields_t keys; uint32_t meter; } MeterRingEntry;
typedef struct { ringFileHandle_t* handle; uint32_t maxRecords; const char* name; } MeterRing;
static MeterRing rings[1];
//-- Runs once in the middle of a walk, as a concurrent writer would.
static void (*duringWalk)(void);
static uint32_t delays;
static void vTaskDelay(int ticks)
{
  (void)ticks;
  if ((++delays == 3u) && (duringWalk != NULL))
  {
    duringWalk();
  }
}
"""
    + extract(r"^#define STORE_PENDING_RECORDS .*?\n")
    + extract(r"^static esp_err_t editorWalkRing\([^;]*?\n\{.*?^\}\n")
    + r"""
static uint64_t stamp(uint32_t hour)
{
  return 20261228000000ull + hour * 10000u;
}

static void put(uint32_t hour, uint32_t value)
{
  assert(ringFileUpsert(rings[0].handle, stamp(hour), &value) == ESP_OK);
}

static void syncNow(void)
{
  assert(ringFileSync(rings[0].handle) == ESP_OK);
}

static void openNextHour(void)
{
  duringWalk = NULL;
  put(11, 11);
}

//-- The walk must list the hours newest..6 exactly once, newest first.
static void expectHours(uint32_t newest, uint32_t stagedRows)
{
  MeterRingEntry entries[EDITOR_MAX_ENTRIES];
  bool staged[EDITOR_MAX_ENTRIES];
  uint32_t count = 0, capacity = 0, stagedCount = 0;
  delays = 0;
  assert(editorWalkRing(0, entries, staged, EDITOR_MAX_ENTRIES, &count, &capacity) == ESP_OK);
  assert(count == newest - 5u);
  for (uint32_t i = 0; i < count; i++)
  {
    assert(entries[i].keys.timeStamp == stamp(newest - i));
    stagedCount += staged[i] ? 1u : 0u;
  }
  assert(stagedCount == stagedRows);
}

int main(void)
{
  ringFileConfig_t config = {.maxRecords = 73,
                             .schemaId = RING_FILE_SCHEMA_YYMMDDHH,
                             .recordSize = 4,
                             .persistMode = RING_FILE_PERSIST_BUFFERED,
                             .maxPendingRecords = STORE_PENDING_RECORDS};
  assert(ringFileCreate("hours.rfs", &config, &rings[0].handle) == ESP_OK);
  rings[0].maxRecords = 73;
  rings[0].name = "hours";

  for (uint32_t hour = 6; hour <= 10; hour++)
  {
    put(hour, hour);
    syncNow();
  }

  expectHours(10, 0);
  //-- The open hour and an amended closed hour are both still in RAM.
  put(10, 110);
  put(9, 109);
  expectHours(10, 2);
  //-- A new period arrives in the middle of a walk: it starts over.
  syncNow();
  duringWalk = openNextHour;
  expectHours(11, 1);
  duringWalk = NULL;
  ringFileClose(rings[0].handle);

  //-- After a gap the ring keeps rows that are more than capacity periods
  //-- old; they report the same slot number as newer rows and must stay.
  config.maxRecords = 8;
  assert(ringFileCreate("gap.rfs", &config, &rings[0].handle) == ESP_OK);
  rings[0].maxRecords = 8;
  const uint32_t hours[] = {1, 2, 3, 9, 10};

  for (uint32_t index = 0; index < 5; index++)
  {
    put(hours[index], hours[index]);
    syncNow();
  }

  MeterRingEntry entries[EDITOR_MAX_ENTRIES];
  uint32_t count = 0, capacity = 0;
  assert(editorWalkRing(0, entries, NULL, EDITOR_MAX_ENTRIES, &count, &capacity) == ESP_OK);
  assert(count == 5u);
  ringFileClose(rings[0].handle);
  puts("ring walk tests passed");
  return 0;
}
"""
)

with tempfile.TemporaryDirectory(prefix="lastdsmr-walk-") as directory:
    out = Path(directory) / "walk.c"
    out.write_text(harness)
    binary = Path(directory) / "walk"
    subprocess.run(
        ["cc", "-fsanitize=address,undefined", "-I" + str(repo / "tests/host/stubs"),
         "-I" + str(library / "include"), "-I" + str(library / "src"), str(out)]
        + [str(path) for path in sorted((library / "src").glob("*.c"))]
        + ["-o", str(binary)],
        check=True,
    )
    subprocess.run([str(binary)], cwd=directory, check=True)
