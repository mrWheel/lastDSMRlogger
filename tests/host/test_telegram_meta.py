#!/usr/bin/env python3
"""The captured telegram keeps its profile id, version and notes (issue #138)."""
import re
import subprocess
import tempfile
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
source = (repo / "components/logger_receiver/logger_receiver.c").read_text()


def extract(pattern):
    match = re.search(pattern, source, re.M | re.S)
    if match is None:
        raise SystemExit("not found: " + pattern)
    return match.group(0)


helpers = extract(r"^static void copyBounded\(.*?^\}\n") + extract(
    r"^static void appendNote\(.*?^\}\n"
)
#-- The real statements that fill the three fields of the staged record.
statements = (
    extract(r"copyBounded\(stagingRecord->meta\.profileId,.*?;\n")
    + extract(r"copyBounded\(stagingRecord->meta\.reportedVersion,.*?;\n")
    + extract(r"appendNote\(stagingRecord->meta\.notes,.*?;\n")
)

harness = (
    r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "logger_receiver.h"
"""
    + helpers
    + r"""
int main(void)
{
  static loggerTelegramRecord record;
  loggerTelegramRecord* stagingRecord = &record;
  struct { const char* profileId; const char* reportedVersion; } parsed = {"nl.dsmr.5.0", "50"};
  const __typeof__(parsed)* result = &parsed;
  const char* note = "missing published device type on channel 1";
"""
    + statements
    + r"""
  assert(strcmp(record.meta.profileId, "nl.dsmr.5.0") == 0);
  assert(strcmp(record.meta.reportedVersion, "50") == 0);
  assert(strcmp(record.meta.notes, note) == 0);
  puts("telegram meta tests passed");
  return 0;
}
"""
)

with tempfile.TemporaryDirectory(prefix="lastdsmr-meta-") as directory:
    out = Path(directory) / "meta.c"
    out.write_text(harness)
    binary = Path(directory) / "meta"
    subprocess.run(
        [
            "cc",
            "-fsanitize=address,undefined",
            "-I" + str(repo / "components/logger_receiver/include"),
            "-I" + str(repo / "components/logger_settings/include"),
            "-I" + str(repo / "components/logger_board/include"),
            "-I" + str(repo / "managed_components/mrwheel__parserdsmr/include"),
            "-I" + str(repo / "tests/host/stubs"),
            str(out),
            "-o",
            str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
