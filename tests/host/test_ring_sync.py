#!/usr/bin/env python3
"""Minute snapshots reach flash at the sync interval, not every minute (issue #139)."""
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
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "ring_file_store.h"
#include "rfs_file_io.h"
"""
    + extract(r"^#define STORE_PENDING_RECORDS .*?\n")
    + extract(r"^static bool ringSyncDue\(.*?^\}\n")
    + r"""
//-- The newest hour key on storage, read the way a power cut would leave it.
static uint64_t storedKey(void)
{
  ringFileOpenConfig_t open = {.expectedSchemaId = RING_FILE_SCHEMA_YYMMDDHH,
                               .expectedRecordSize = 4,
                               .readOnly = true};
  ringFileHandle_t* reader = NULL;
  struct { ringFileKeyFields_t keys; uint32_t value; } record = {0};
  assert(ringFileOpen("hours.rfs", &open, &reader) == ESP_OK);
  esp_err_t result = ringFileReadNewest(reader, &record);
  ringFileClose(reader);
  return (result == ESP_OK) ? record.keys.usedKey : 0;
}

int main(void)
{
  ringFileConfig_t config = {.maxRecords = 73,
                             .schemaId = RING_FILE_SCHEMA_YYMMDDHH,
                             .recordSize = 4,
                             .persistMode = RING_FILE_PERSIST_BUFFERED,
                             .maxPendingRecords = STORE_PENDING_RECORDS};
  ringFileHandle_t* handle = NULL;
  assert(ringFileCreate("hours.rfs", &config, &handle) == ESP_OK);

  bool syncedOnce = false;
  uint64_t syncedKey = 0, lastSyncMs = 0;
  rfsIoStats_t before, after;
  ringFileStoreGetIoStats(&before);

  //-- Three hours of minute snapshots with a ten minute interval.
  for (uint32_t minute = 0; minute < 180; minute++)
  {
    uint32_t hour = 8 + minute / 60;
    uint64_t key = 2026122800u + hour;
    uint64_t stamp = 20261228000000ull + hour * 10000u + (minute % 60) * 100u;
    uint64_t nowMs = minute * 60000ull;
    assert(ringFileUpsert(handle, stamp, &minute) == ESP_OK);

    if (ringSyncDue(syncedOnce, key, syncedKey, nowMs - lastSyncMs, 600000u))
    {
      assert(ringFileSync(handle) == ESP_OK);
      syncedOnce = true;
      syncedKey = key;
      lastSyncMs = nowMs;
    }

    //-- A period is on storage from the minute it opens.
    if (minute % 60 == 0)
    {
      assert(storedKey() == key);
    }
  }

  ringFileStoreGetIoStats(&after);
  uint32_t syncs = after.fsyncs - before.fsyncs;
  printf("180 snapshots: %u fsyncs\n", (unsigned)syncs);
  assert(syncs >= 18 && syncs <= 24);
  ringFileClose(handle);
  puts("ring sync tests passed");
  return 0;
}
"""
)

with tempfile.TemporaryDirectory(prefix="lastdsmr-sync-") as directory:
    out = Path(directory) / "sync.c"
    out.write_text(harness)
    binary = Path(directory) / "sync"
    subprocess.run(
        ["cc", "-fsanitize=address,undefined", "-I" + str(repo / "tests/host/stubs"),
         "-I" + str(library / "include"), "-I" + str(library / "src"), str(out)]
        + [str(path) for path in sorted((library / "src").glob("*.c"))]
        + ["-o", str(binary)],
        check=True,
    )
    subprocess.run([str(binary)], cwd=directory, check=True)
