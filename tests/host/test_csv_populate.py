#!/usr/bin/env python3
"""Host regression tests for issue #141 CSV populate validation.

The ESP-IDF store has many target-only dependencies. This runner extracts the
real parser functions from logger_store.c and compiles them with small host
stubs, rather than testing a handwritten copy of the parser.
"""

from pathlib import Path
import subprocess
import tempfile

repo = Path(__file__).resolve().parents[2]
source = (repo / "components/logger_store/logger_store.c").read_text(encoding="utf-8")


def function(name):
    start = source.index(name + "(")
    start = source.rfind("\n", 0, start) + 1
    line_start = source.rfind("\n", 0, start - 1) + 1
    if line_start != start:
        start = line_start
    brace = source.index("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[start : pos + 1]
    raise RuntimeError(name)


def definition(signature):
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[start : pos + 1]
    raise RuntimeError(signature)


helpers_start = source.index("typedef enum\n{\n  IMPORT_FIELD_NONE")
helpers_end = source.index("//-- Readable name for the ring_file_store result codes", helpers_start)
helpers = source[helpers_start:helpers_end]
import_fn = function("importRingFile")
number_fn = definition("static bool consumptionImportNumber(const char* text, float* outValue)\n{")
days_fn = definition("static uint8_t importDaysInMonth(uint8_t year2, uint8_t month)\n{")
editor_fns = "\n".join(
    [
        definition("static float editorMaxConsumption(loggerMeterRing_t ring)\n{"),
        definition("static float* editorChannelField(loggerMeterRecord* record, uint32_t channel)\n{"),
        definition(
            "static const float* editorChannelFieldConst(const loggerMeterRecord* record, uint32_t channel)\n{"
        ),
        definition("static const char* editorChannelName(uint32_t channel)\n{"),
        definition("static float editorRound3(float value)\n{"),
        definition("static float editorRound2(float value)\n{"),
        definition("static int consumptionImportRowCompare(const void* left, const void* right)\n{"),
    ]
)
consumption_fn = definition(
    "static esp_err_t importConsumptionRingFile(loggerMeterRing_t ring, const char* relativePath,"
)
amount_fn = definition("static float importedAmount(float quantity, float rate, bool* unpriced)\n{")
pair_fn = definition("static void completeImportPair(loggerMeterRing_t ring, ImportPendingRow* pending,")
zero_fn = definition("static void zeroPendingImportAmounts(ImportPendingRow* pending)\n{")
next_fn = definition("static uint64_t importNextPeriodKey(loggerMeterRing_t ring, uint64_t key)\n{")

preamble = r'''
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "logger_store.h"
#define STORE_IMPORT_LINE_BYTES 256
#define STORE_IMPORT_MAX_COLUMNS 40
#define STORE_IMPORT_MAX_ROWS 80u
#define STORE_IMPORT_PATH_BYTES 320
#define STORE_MOUNT_POINT "."
#define LOGGER_LOGW(...) ((void)0)
#define LOGGER_LOGI(...) ((void)0)
typedef struct { const char* name; } MeterRing;
static MeterRing rings[] = {{"hours"}, {"days"}, {"months"}};
static bool meterRingKey(const MeterRing* ring, uint64_t timeStamp, uint64_t* outKey) {
  if (ring == &rings[LOGGER_RING_HOURS]) {
    *outKey = (timeStamp / 10000u) % 100000000u;
  } else if (ring == &rings[LOGGER_RING_DAYS]) {
    *outKey = (timeStamp / 1000000u) % 1000000u;
  } else {
    *outKey = (timeStamp / 100000000u) % 10000u;
  }
  return true;
}
const char* loggerStoreRingName(loggerMeterRing_t ring) {
  static const char* names[] = {"hours", "days", "months"};
  return names[ring];
}
static void* storeAllocateZeroed(size_t count, size_t size) { return calloc(count, size); }
//-- Stand-ins for the contract: mean rates 3 and 2, gas 5.
static float importedFixedCosts(loggerMeterRing_t ring, uint64_t stamp) {
  (void)ring; (void)stamp; return 0.0f;
}
static bool noPrice;
static void importedRates(loggerMeterRing_t ring, uint64_t stamp, float rates[3]) {
  (void)ring; (void)stamp; rates[0] = 3.0f; rates[1] = 2.0f; rates[2] = 5.0f;
  if (noPrice) { rates[0] = NAN; rates[1] = NAN; rates[2] = NAN; }
}
//-- How the imported rows were marked.
static unsigned markedEstimated;
static unsigned markedUnpriced;
static void markImportedRow(loggerMeterRing_t ring, uint64_t stamp, bool unpriced) {
  (void)ring; (void)stamp; markedEstimated++; markedUnpriced += unpriced ? 1u : 0u;
}
typedef struct {
  bool valid;
  uint64_t timeStamp;
  loggerMeterRecord record;
  bool missingImport;
  bool missingExport;
  bool missingGas;
  bool derived;
  bool unpriced;
  char keyText[STORE_IMPORT_LINE_BYTES];
} ImportPendingRow;
typedef struct {
  bool valid;
  uint64_t timeStamp;
  uint32_t order;
  loggerMeterRecord record;
  float consumption[LOGGER_STORE_EDITOR_CHANNELS];
  bool missingImport;
  bool missingExport;
  bool missingGas;
  bool unpriced;
  char keyText[STORE_IMPORT_LINE_BYTES];
} ConsumptionImportRow;
static unsigned writes;
static loggerMeterRecord imported[STORE_IMPORT_MAX_ROWS];
static esp_err_t storeImportedRow(uint64_t stamp, const loggerMeterRecord* record,
                                  const char* key, loggerStoreImportResult* result) {
  (void)stamp; (void)key;
  result->bucketsWritten++;
  imported[writes] = *record;
  writes++;
  return ESP_OK;
}
static const char* populateModeName(loggerPopulateMode_t mode) { (void)mode; return "merge"; }
'''

tests = r'''
static void reset(void) { writes = 0; markedEstimated = 0; markedUnpriced = 0; }
static esp_err_t run(const char* name, const char* text, loggerMeterRing_t ring,
                     loggerStoreImportResult* result) {
  FILE* file = fopen(name, "w");
  assert(file != NULL);
  fputs(text, file);
  assert(fclose(file) == 0);
  reset();
  memset(result, 0, sizeof *result);
  esp_err_t outcome = importRingFile(ring, name, LOGGER_POPULATE_MERGE, result);
  remove(name);
  return outcome;
}
static esp_err_t runBytes(const char* name, const void* data, size_t length,
                          loggerMeterRing_t ring, loggerStoreImportResult* result) {
  FILE* file = fopen(name, "wb");
  assert(file != NULL);
  assert(fwrite(data, 1, length, file) == length);
  assert(fclose(file) == 0);
  reset();
  memset(result, 0, sizeof *result);
  esp_err_t outcome = importRingFile(ring, name, LOGGER_POPULATE_MERGE, result);
  remove(name);
  return outcome;
}
static void expectBytesRejected(const char* name, const void* data, size_t length) {
  loggerStoreImportResult result;
  esp_err_t outcome = runBytes(name, data, length, LOGGER_RING_HOURS, &result);
  if (outcome == ESP_OK || writes != 0) {
    printf("%s: outcome=%d writes=%u error=%s\n", name, outcome, writes, result.firstError);
    exit(1);
  }
}
static void expectRejected(const char* name, const char* text, loggerMeterRing_t ring) {
  loggerStoreImportResult result;
  esp_err_t outcome = run(name, text, ring, &result);
  if (outcome == ESP_OK || writes != 0) {
    printf("%s: outcome=%d writes=%u error=%s\n", name, outcome, writes, result.firstError);
    exit(1);
  }
}
static esp_err_t runConsumption(const char* name, const char* text, loggerMeterRing_t ring,
                                loggerStoreImportResult* result) {
  FILE* file = fopen(name, "w");
  assert(file != NULL);
  fputs(text, file);
  assert(fclose(file) == 0);
  reset();
  memset(result, 0, sizeof *result);
  loggerMeterRecord anchor = {0};
  anchor.energyDeliveredTariff1Kwh = 100.0f;
  anchor.energyDeliveredTariff2Kwh = 100.0f;
  anchor.energyReturnedTariff1Kwh = 100.0f;
  anchor.energyReturnedTariff2Kwh = 100.0f;
  anchor.gasDeliveredM3 = 100.0f;
  esp_err_t outcome = importConsumptionRingFile(ring, name, LOGGER_POPULATE_MERGE, false,
                                                &anchor, result);
  remove(name);
  return outcome;
}
static void expectConsumptionRejected(const char* name, const char* text) {
  loggerStoreImportResult result;
  esp_err_t outcome = runConsumption(name, text, LOGGER_RING_HOURS, &result);
  if (outcome == ESP_OK || writes != 0) {
    printf("%s: outcome=%d writes=%u error=%s\n", name, outcome, writes, result.firstError);
    exit(1);
  }
}
static void expectAccepted(const char* name, const char* text, unsigned expectedWrites) {
  loggerStoreImportResult result;
  esp_err_t outcome = run(name, text, LOGGER_RING_HOURS, &result);
  if (outcome != ESP_OK || writes != expectedWrites) {
    printf("%s: outcome=%d writes=%u error=%s\n", name, outcome, writes, result.firstError);
    exit(1);
  }
}
static void expectConsumptionAccepted(const char* name, const char* text, unsigned expectedWrites) {
  loggerStoreImportResult result;
  esp_err_t outcome = runConsumption(name, text, LOGGER_RING_HOURS, &result);
  if (outcome != ESP_OK || writes != expectedWrites) {
    printf("%s: outcome=%d writes=%u error=%s\n", name, outcome, writes, result.firstError);
    exit(1);
  }
}
static void expectExistingConsumption(const char* path, loggerMeterRing_t ring, unsigned rows) {
  loggerStoreImportResult result;
  loggerMeterRecord anchor = {0};
  reset();
  memset(&result, 0, sizeof result);
  esp_err_t outcome =
      importConsumptionRingFile(ring, path, LOGGER_POPULATE_MERGE, false, &anchor, &result);
  if (outcome != ESP_OK || writes != rows) {
    printf("%s: outcome=%d writes=%u expected=%u error=%s\n", path, outcome, writes, rows,
           result.firstError);
    exit(1);
  }
}
static void expectReadError(void) {
  const char* name = "read-error.csv";
  FILE* file = fopen(name, "w+");
  assert(file != NULL);
  fputs("x", file);
  assert(fflush(file) == 0);
  int descriptor = fileno(file);
  assert(descriptor >= 0);
  assert(close(descriptor) == 0);
  char buffer[32];
  bool truncated = false;
  bool hasNul = false;
  esp_err_t outcome = readCsvLine(file, buffer, sizeof buffer, &truncated, &hasNul);
  if (outcome != ESP_FAIL) {
    printf("read error: outcome=%d, want ESP_FAIL\n", outcome);
    exit(1);
  }
  fclose(file);
  remove(name);
}
static void expectImportReadError(void) {
  loggerStoreImportResult result;
  memset(&result, 0, sizeof result);
  writes = 0;
  esp_err_t outcome = importRingFile(LOGGER_RING_HOURS, ".", LOGGER_POPULATE_MERGE, &result);
  if ((outcome != ESP_FAIL) || (writes != 0)) {
    printf("import read error: outcome=%d writes=%u error=%s\n", outcome, writes, result.firstError);
    exit(1);
  }
}
static void expectConsumptionImportReadError(void) {
  loggerStoreImportResult result;
  memset(&result, 0, sizeof result);
  loggerMeterRecord anchor = {0};
  anchor.energyDeliveredTariff1Kwh = 100.0f;
  anchor.energyDeliveredTariff2Kwh = 100.0f;
  anchor.energyReturnedTariff1Kwh = 100.0f;
  anchor.energyReturnedTariff2Kwh = 100.0f;
  anchor.gasDeliveredM3 = 100.0f;
  writes = 0;
  esp_err_t outcome = importConsumptionRingFile(LOGGER_RING_HOURS, ".", LOGGER_POPULATE_MERGE,
                                                false, &anchor, &result);
  if ((outcome != ESP_FAIL) || (writes != 0)) {
    printf("consumption read error: outcome=%d writes=%u error=%s\n", outcome, writes,
           result.firstError);
    exit(1);
  }
}
static void expectExistingLegacy(const char* name, loggerMeterRing_t ring, unsigned expectedWrites) {
  loggerStoreImportResult result;
  memset(&result, 0, sizeof result);
  reset();
  esp_err_t outcome = importRingFile(ring, name, LOGGER_POPULATE_MERGE, &result);
  if ((outcome != ESP_OK) || (writes != expectedWrites)) {
    printf("%s: outcome=%d writes=%u expected=%u error=%s\n", name, outcome, writes,
           expectedWrites, result.firstError);
    exit(1);
  }
}
int main(void) {
  char overflow[128];
  strcpy(overflow, "YYMMDDHH");
  for (unsigned index = 0; index <= STORE_IMPORT_MAX_COLUMNS; index++)
  {
    strcat(overflow, ";");
  }
  expectRejected("overflow.csv", overflow, LOGGER_RING_HOURS);
  expectReadError();
  expectImportReadError();
  expectConsumptionImportReadError();
  expectRejected("unknown.csv", "YYMMDDHH;EDT1;GDT\n26122710;1;2\n", LOGGER_RING_HOURS);
  expectRejected("mixed.csv", "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0;EDT1\n26122710;1;2;3;4;5;6\n", LOGGER_RING_HOURS);
  expectRejected("rubric.csv", "YYMM;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0\n2612;1;2;3;4;5\n", LOGGER_RING_HOURS);
  expectRejected("width.csv", "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0\n261227;1;2;3;4;5\n", LOGGER_RING_HOURS);
  expectRejected("duplicate.csv", "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0\n26122710;1;2;3;4;5\n26122710;2;3;4;5;6\n", LOGGER_RING_HOURS);
  expectRejected("badrow.csv", "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0\n26122710;1;2;3;4;5\nnot-a-key;2;3;4;5;6\n", LOGGER_RING_HOURS);
  expectAccepted("valid-legacy.csv",
                 "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0;ti;te;tg;nc\n"
                 "26122710;1;2;3;4;5;6;7;8;9\n26122711;2;3;4;5;6;7;8;9;10\n", 2);
  expectAccepted("missing-amounts.csv",
                 "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0\n"
                 "26122710;100;200;300;400;500\n26122711;101;202;303;404;505\n", 2);
  if ((fabsf(imported[1].tariffAmountImportEuro - 9.0f) > 0.001f) ||
      (fabsf(imported[1].tariffAmountExportEuro - 14.0f) > 0.001f) ||
      (fabsf(imported[1].tariffAmountGasEuro - 25.0f) > 0.001f)) {
    printf("missing amounts: import=%.3f export=%.3f gas=%.3f\n",
           imported[1].tariffAmountImportEuro, imported[1].tariffAmountExportEuro,
           imported[1].tariffAmountGasEuro);
    exit(1);
  }
  expectAccepted("decimal-exponent.csv",
                 "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0\n"
                 "26122710;1e-3;2;3;4;5\n", 1);
  expectRejected("hex-number.csv",
                 "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0\n"
                 "26122710;0x1p2;2;3;4;5\n", LOGGER_RING_HOURS);
  const char nulDocument[] =
      "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0\n"
      "26122710;1;2;3;4;5\n"
      "26122711;6;7;8;9;10\0;not-a-number\n";
  expectBytesRejected("embedded-nul.csv", nulDocument, sizeof nulDocument - 1u);
  expectRejected("bad-number.csv",
                 "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0;ti;te;tg;nc\n"
                 "26122710;1;2;3;4;5;6;7;8;9\n26122711;bad;3;4;5;6;7;8;9;10\n",
                 LOGGER_RING_HOURS);
  expectRejected("bad-date.csv",
                 "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0;ti;te;tg;nc\n"
                 "26022923;1;2;3;4;5;6;7;8;9\n", LOGGER_RING_HOURS);
  expectRejected("column-count.csv",
                 "YYMMDDHH;1-0:1.8.1;1-0:1.8.2;1-0:2.8.1;1-0:2.8.2;0-1:24.1.0\n26122710;1;2\n",
                 LOGGER_RING_HOURS);
  expectConsumptionAccepted("valid-consumption.csv",
                            "YYMMDDHH;Import T1;Import T2;Export T1;Export T2;Gas consumption;ti;te;tg;nc\n"
                            "26122710;0;0;0;0;0;1;1;1;1\n"
                            "26122711;1;2;3;4;5;2;2;2;2\n", 2);
  expectConsumptionRejected("consumption-duplicate.csv",
                            "YYMMDDHH;Import T1;Import T2;Export T1;Export T2;Gas consumption;ti;te;tg;nc\n"
                            "26122710;0;0;0;0;0;1;1;1;1\n"
                            "26122710;1;2;3;4;5;2;2;2;2\n");
  expectConsumptionRejected("consumption-bad-number.csv",
                            "YYMMDDHH;Import T1;Import T2;Export T1;Export T2;Gas consumption;ti;te;tg;nc\n"
                            "26122710;0;0;0;0;0;1;1;1;1\n"
                            "26122711;bad;2;3;4;5;2;2;2;2\n");
  //-- Amounts left blank: the contract prices them (estimated), or without a
  //-- price they are flagged; supplied amounts are kept and unflagged.
  const char* blanks =
      "YYMMDDHH;Import T1;Import T2;Export T1;Export T2;Gas consumption;ti;te;tg;nc\n"
      "26122710;0;0;0;0;0;1;1;1;1\n"
      "26122711;1;2;0;0;4;;;;1\n";
  expectConsumptionAccepted("blank-amounts.csv", blanks, 2);
  assert(markedEstimated == 1 && markedUnpriced == 0);
  assert(imported[1].tariffAmountImportEuro == 9.0f && imported[1].tariffAmountGasEuro == 20.0f);
  assert(imported[0].tariffAmountImportEuro == 1.0f);
  noPrice = true;
  expectConsumptionAccepted("blank-unpriced.csv", blanks, 2);
  assert(markedEstimated == 1 && markedUnpriced == 1);
  assert(imported[1].tariffAmountImportEuro == 0.0f && imported[0].tariffAmountImportEuro == 1.0f);
  noPrice = false;
  expectExistingConsumption("RINGhours.csv", LOGGER_RING_HOURS, 73u);
  expectExistingConsumption("RINGdays.csv", LOGGER_RING_DAYS, 47u);
  expectExistingConsumption("RINGmonths.csv", LOGGER_RING_MONTHS, 37u);
  expectExistingLegacy("asset-RINGhours.csv", LOGGER_RING_HOURS, 49u);
  expectExistingLegacy("asset-RINGdays.csv", LOGGER_RING_DAYS, 32u);
  expectExistingLegacy("asset-RINGmonths.csv", LOGGER_RING_MONTHS, 25u);
  expectExistingLegacy("asset-RINGmonths-norm.csv", LOGGER_RING_MONTHS, 25u);
  expectExistingLegacy("asset-preHours.csv", LOGGER_RING_HOURS, 49u);
  puts("csv validation tests passed");
  return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="lastdsmr-csv-") as directory:
    for name in ("RINGhours.csv", "RINGdays.csv", "RINGmonths.csv"):
        (Path(directory) / name).write_bytes((repo / "storageImage" / name).read_bytes())
    for name in ("RINGhours.csv", "RINGdays.csv", "RINGmonths.csv", "RINGmonths-norm.csv"):
        (Path(directory) / ("asset-" + name)).write_bytes((repo / "assets" / name).read_bytes())
    (Path(directory) / "asset-preHours.csv").write_bytes((repo / "assets" / "preHours.csv").read_bytes())
    out = Path(directory) / "csv_harness.c"
    out.write_text(
        preamble
        + "\n"
        + days_fn
        + "\n"
        + helpers
        + "\n"
        + editor_fns
        + "\n"
        + number_fn
        + "\n"
        + next_fn
        + "\n"
        + amount_fn
        + "\n"
        + pair_fn
        + "\n"
        + zero_fn
        + "\n"
        + import_fn
        + "\n"
        + consumption_fn
        + "\n"
        + tests,
        encoding="utf-8",
    )
    binary = out.with_suffix("")
    subprocess.run(
        [
            "cc",
            "-fsanitize=address,undefined",
            "-g",
            "-Itests/host/stubs",
            "-Icomponents/logger_store/include",
            str(out),
            "-lm",
            "-o",
            str(binary),
        ],
        cwd=repo,
        check=True,
    )
    subprocess.run([str(binary)], cwd=directory, check=True)
