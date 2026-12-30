#!/usr/bin/env python3
"""Costs, API, CSV/JSON export agree on the applied amounts (issue #187, AT14,
AT17): the firmware's graph, ring file JSON and CSV formatters run on one set
of rows, and app.js computes the Costs figures from the graph frame."""
import json
import re
import subprocess
import tempfile
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
web = (repo / "components/logger_web/logger_web.c").read_text()
store = (repo / "components/logger_store/logger_store.c").read_text()
app = (repo / "components/logger_web/web/app.js").read_text()


def c_block(source, name):
    match = re.search(r"^(?:static )?[\w \*]+\b%s\([^;{]*\)\n\{\n.*?^\}\n" % name, source, re.M | re.S)
    assert match, name
    return match.group(0)


def c_type(source, name):
    end = source.index("} %s;" % name)
    return source[source.rindex("typedef struct", 0, end):end] + "} %s;\n" % name


def js_function(name):
    match = re.search(r"^function %s\(.*?^\}\n" % name, app, re.M | re.S)
    assert match, name
    return match.group(0)


graph = "".join(c_block(web, name) for name in (
    "sbInit", "sbAppend", "sbAppendFmt", "daysInMonth2000", "nextHourKey", "nextDayKey",
    "nextMonthKey", "nextPeriodKey"))
collect = (c_type(web, "PeriodGraphCollect") + c_block(web, "collectPeriodGraphRecord") +
           c_block(web, "usageDelta") + c_block(web, "appendPeriodGraphFrame"))
exports = (c_block(store, "editorChannelField") + c_block(store, "editorChannelFieldConst") + c_block(web, "ringFileConsumptionDelta") + c_block(web, "appendRingFileRecordJson") +
           c_block(store, "exportConsumptionDelta") + c_block(store, "exportFormatCsvLine"))
limit = re.search(r"^#define WEB_HOURSGRAPH_MAX_RECORDS .*$", web, re.M)

harness = r"""
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "logger_pricing.h"
#include "logger_store.h"
#include "ring_file_store.h"
""" + limit.group(0) + r"""
typedef struct { ringFileKeyFields_t keys; loggerMeterRecord meter; } MeterRingEntry;
typedef struct { uint64_t centuryModulus; } MeterRing;
static MeterRing rings[3] = {{100000000u}, {1000000u}, {10000u}};
""" + c_type(web, "stringBuilder") + r"""
//-- Months 2512..2612: twelve closed months at 120 euro and the open one.
static loggerMeterRecord rows[14];
static uint64_t keys[14];
static int rowCount;

const char* loggerStoreRingName(loggerMeterRing_t ring) { (void)ring; return "months"; }

esp_err_t loggerStoreListRecords(loggerMeterRing_t ring, loggerStoreRecordVisitor visitor, void* user)
{
  (void)ring;

  for (int index = rowCount - 1; index >= 0; index--)
  {
    if (!visitor(keys[index], &rows[index], user)) break;
  }

  return ESP_OK;
}

bool loggerTariffsPricingGetAux(loggerMeterRing_t ring, uint64_t key, loggerPricingAuxRecord* out)
{
  (void)ring;
  memset(out, 0, sizeof *out);
  return key != 2601u; //-- 2601 was never priced
}

static void* webAllocateZeroed(size_t count, size_t size) { return calloc(count, size); }
""" + graph + collect + exports + r"""
int main(int argc, char** argv)
{
  const float open = strtof(argv[1], NULL);
  static const uint64_t months[14] = {2511, 2512, 2601, 2602, 2603, 2604, 2605,
                                      2606, 2607, 2608, 2609, 2610, 2611, 2612};
  (void)argc;

  for (rowCount = 0; rowCount < 14; rowCount++)
  {
    loggerMeterRecord* row = &rows[rowCount];
    keys[rowCount] = months[rowCount];
    row->energyDeliveredTariff1Kwh = 100.0f * (float)rowCount;
    row->gasDeliveredM3 = 10.0f * (float)rowCount;
    row->tariffAmountImportEuro = 34.16f;
    row->tariffAmountExportEuro = 0.0f;
    row->tariffAmountGasEuro = 45.94f;
    row->networkCostsEuro = 39.90f; //-- 120.00 in total
  }

  //-- AT09: 34.16 + 45.94 + 75.00, and a negative fixed cost.
  rows[12].networkCostsEuro = 75.0f;
  rows[11].networkCostsEuro = -10.0f;
  rows[13].tariffAmountImportEuro = open - 45.94f - 39.90f;
  //-- 2601 has use and no amount at all; 2603 an explicit zero and no use.
  rows[2].tariffAmountImportEuro = rows[2].tariffAmountGasEuro = 0.0f;
  rows[4] = rows[3];
  rows[4].tariffAmountImportEuro = rows[4].tariffAmountGasEuro = 0.0f;
  rows[4].networkCostsEuro = 0.0f;

  static char text[65536];
  stringBuilder sb;
  sbInit(&sb, text, sizeof text);
  appendPeriodGraphFrame(&sb, LOGGER_RING_MONTHS, "graph");
  puts(text);

  static MeterRingEntry entries[14];

  for (int index = 0; index < 14; index++)
  {
    entries[index].keys.usedKey = 200000u + keys[13 - index];
    entries[index].meter = rows[13 - index];
  }

  for (int index = 0; index < 13; index++)
  {
    char line[512];
    size_t length = 0;
    exportFormatCsvLine(LOGGER_RING_MONTHS, entries, 14, (uint32_t)index, line, sizeof line, &length);
    fputs(line, stdout);
  }

  puts("--");

  for (int index = 0; index < 13; index++)
  {
    loggerStoreEditorRecord row = {.key = keys[13 - index], .record = rows[13 - index]};
    loggerStoreEditorRecord older = {.key = keys[12 - index], .record = rows[12 - index]};
    sbInit(&sb, text, sizeof text);
    appendRingFileRecordJson(&sb, (uint32_t)index, &row, &older, true);
    puts(text);
  }

  return 0;
}
"""

script = "".join(js_function(name) for name in (
    "monthsStoredEuro", "monthsElectraEuro", "monthsExportEuro", "monthsNetworkCostsEuro",
    "periodCostsOf", "monthsEnergyEuro", "monthsKeyBack", "monthsPrecedingAverage",
    "monthsAverageNote"))
script = "const MONTHS_AVERAGE_WINDOW = 12;\n" + script + r"""
const fs = require("fs");
const records = JSON.parse(fs.readFileSync("graph.json", "utf8")).records;
console.log(JSON.stringify({
  costs: records.map((r) => Object.assign({key: r.key, unpriced: r.unpriced === true},
                                          periodCostsOf(r), {energy: monthsEnergyEuro(periodCostsOf(r))})),
  average: monthsPrecedingAverage(records),
  note: monthsAverageNote(records),
}));
"""


def near(got, want, tolerance=0.005):
    assert abs(got - want) <= tolerance, (got, want)


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    (work / "check.c").write_text(harness)
    (work / "check.js").write_text(script)
    subprocess.run(
        ["cc", "-I", str(repo / "tests/host/stubs"),
         "-I", str(repo / "components/logger_store/include"),
         "-I", str(repo / "components/logger_tariffs/include"),
         "-I", str(repo / "components/logger_contract/include"),
         "-I", str(repo / "managed_components/mrwheel__ring_file_store/include"),
         "check.c", "-lm", "-o", "check"], cwd=work, check=True)

    for open_total in (999.0, 1999.0):
        out = subprocess.run(["./check", str(open_total)], cwd=work, check=True,
                             capture_output=True, text=True).stdout.split("\n")
        (work / "graph.json").write_text(out[0])
        spa = json.loads(subprocess.run(["node", "check.js"], cwd=work, check=True,
                                        capture_output=True, text=True).stdout)
        split = out.index("--")
        csv = {int(line.split(";")[0]): [float(v) for v in line.strip().split(";")[6:]]
               for line in out[1:split] if line.strip()}
        api = {row["key"]: row for row in (json.loads(line) for line in out[split + 1:] if line)}
        graph_rows = {row["key"]: row for row in json.loads(out[0])["records"]}

        assert len(spa["costs"]) == 13
        for row in spa["costs"]:
            key = row["key"]
            ti, te, tg, nc = csv[key]
            # CSV, ring file JSON and graph carry the same applied amounts.
            for got, want in zip((api[key]["ti"], api[key]["te"], api[key]["tG"], api[key]["nc"]),
                                 (ti, te, tg, nc)):
                near(got, want)
            near(row["electra"], ti)
            near(row["gas"], tg)
            near(row["netw"], nc)
            # Total = Energy + Gas + Fixed, on screen and in the API.
            near(row["total"], row["energy"] + row["gas"] + row["netw"], 0.001)
            near(row["total"], ti - te + tg + nc, 0.02)
            near(graph_rows[key]["allin"], row["total"], 0.001)

        # AT14: the open month changes, the average of the closed ones does not.
        closed = [row["total"] for row in spa["costs"][:-1]]
        near(spa["average"], sum(closed) / 12, 0.001)
        near(spa["costs"][-1]["total"], open_total, 0.01)
        totals = {row["key"]: row["total"] for row in spa["costs"]}
        near(totals[2611], 155.10)
        near(totals[2610], 70.10)
        near(spa["average"], (8 * 120.0 + 155.10 + 70.10 + 39.90 + 0.0) / 12, 0.01)
        # An explicit zero counts and is not marked; a month with use that was
        # never priced is marked and reported.
        assert [row["key"] for row in spa["costs"] if row["unpriced"]] == [2601]
        assert "1 with unpriced use" in spa["note"], spa["note"]

print("costs agreement: ok")
