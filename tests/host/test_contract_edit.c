//-- Revision editing backend: retention, safe deletion, coverage tombstones,
//-- round-trips and VAT (issue #187, AT12, AT13, AT16). Run from the
//-- repository root:
//--
//--   C=$PWD/components; T=$PWD/tests/host
//--   (cd $TMPDIR && cc -I$T/stubs -I$C/logger_contract/include \
//--      -I$C/logger_store/include \
//--      -I$PWD/managed_components/mrwheel__ring_file_store/include \
//--      $T/test_contract_edit.c $C/logger_contract/logger_contract.c \
//--      $C/logger_contract/logger_contract_store.c \
//--      $C/logger_contract/logger_contract_edit.c -lm -o test_contract_edit \
//--      && ./test_contract_edit)
//--
//-- With file arguments it checks documents instead: each is parsed and its
//-- prices and fixed costs at the given instant are printed (used by
//-- test_contract_editor.py).

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "logger_contract.h"

//-- ---- what the store component needs from the rest ----

const char* loggerStoreMountPoint(void)
{
  return ".";
}

static loggerContract contract;
static loggerContract other;
static char text[LOGGER_CONTRACT_FILE_MAX_BYTES + 1];

static int64_t at(int year, int month, int day, int hour)
{
  struct tm parts = {
      .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = day, .tm_hour = hour, .tm_isdst = -1};
  return (int64_t)mktime(&parts);
}

static void parse(const char* document, loggerContract* model)
{
  loggerContractParseResult result;
  assert(loggerContractParse(document, strlen(document), model, &result) == ESP_OK);

  if (!result.ok)
  {
    fprintf(stderr, "%s (line %u)\n%s\n", result.problem, result.line, document);
    assert(result.ok);
  }
}

static void roundTrip(void)
{
  int written = loggerContractWrite(&contract, text, sizeof text);
  assert(written > 0);
  parse(text, &contract);
}

static double importPrice(int64_t instant)
{
  loggerContractPrices prices;
  loggerContractResolvePrices(&contract, instant, false, NULL, &prices);
  return (prices.channel[0].source[0] == LOGGER_CONTRACT_PRICE_UNAVAILABLE)
             ? -999.0
             : prices.channel[0].price[0];
}

static double fixedFor(int year, int month)
{
  loggerContractFixedCosts costs;
  loggerContractResolveFixedCosts(&contract, at(year, month, 1, 0), at(year, month + 1, 1, 0),
                                  &costs);
  return costs.configured ? costs.amount : -999.0;
}

#define RATE(id, value)                                                                            \
  "[Rate." id "]\nunitRate = " value "\nrateUnit = kwh\npriceBasis = finalGross\n"                 \
  "taxTreatment = gross\n"
#define PLAN(id, rate) "[Plan." id "]\nchannel = import\npricingMode = fixed\nrateId = " rate "\n"
#define CHARGE(id, amount)                                                                         \
  "[Charge." id "]\nbasis = recurring\ncategory = network\namount = " amount "\n"                  \
  "period = month\nproration = calendarDays\ntaxTreatment = gross\n"

//-- A shares rate and charge with C; B has its own.
static const char* const fixture =
    "[Contract]\nschemaVersion = 1\n"
    "[Revision.A]\neffectiveFrom = 2024-01-01 00:00\nimportPlan = PA\nchargeIds = Shared\n"
    "[Revision.B]\neffectiveFrom = 2025-01-01 00:00\nimportPlan = PB\nchargeIds = Own\nnote = "
    "keep\n"
    "[Revision.C]\neffectiveFrom = 2026-01-08 00:00\nimportPlan = PC\nchargeIds = Shared\n"
    "[Revision.D]\neffectiveFrom = 2027-03-01 00:00\nimportPlan = PA\n" PLAN("PA", "RA")
        PLAN("PB", "RB") PLAN("PC", "RA") RATE("RA", "0.25")
            RATE("RB", "0.30") "extra = 1\n" CHARGE("Shared", "10")
                CHARGE("Own", "20") "[Plan.Unused]\nchannel = import\n"
                                    "pricingMode = dynamic\n[Vendor.X]\nkept = yes\n";

static void testRetention(void)
{
  parse(fixture, &contract);

  //-- B ends 2026-01-08 00:00: eligible exactly one calendar year later.
  assert(!loggerContractRevisionDeletable(&contract, "B", at(2027, 1, 7, 23)));
  assert(loggerContractRevisionDeletable(&contract, "B", at(2027, 1, 8, 0)));
  assert(!loggerContractRevisionDeletable(&contract, "B", at(2027, 1, 8, 0) - 1));

  //-- Active, unknown and an unset clock. D is scheduled: it may go.
  assert(!loggerContractRevisionDeletable(&contract, "C", at(2027, 2, 1, 0)));
  assert(loggerContractRevisionDeletable(&contract, "D", at(2027, 2, 1, 0)));
  assert(!loggerContractRevisionDeletable(&contract, "D", 1000));
  assert(!loggerContractRevisionDeletable(&contract, "Z", at(2030, 1, 1, 0)));
  assert(!loggerContractRevisionDeletable(&contract, "B", 1000));

  //-- A revision that began years ago and is still active.
  assert(!loggerContractRevisionDeletable(&contract, "D", at(2040, 1, 1, 0)));

  //-- Refusals leave the model untouched.
  memcpy(&other, &contract, sizeof contract);
  assert(loggerContractDeleteRevision(&contract, "C", at(2027, 6, 1, 0)) == ESP_ERR_INVALID_STATE);
  assert(loggerContractDeleteRevision(&contract, "Z", at(2027, 6, 1, 0)) == ESP_ERR_NOT_FOUND);
  assert(memcmp(&other, &contract, sizeof contract) == 0);
}

static void testDeletion(void)
{
  parse(fixture, &contract);
  const int64_t now = at(2027, 6, 1, 0);

  //-- A middle revision leaves a tombstone; only its own definitions go.
  assert(loggerContractDeleteRevision(&contract, "B", now) == ESP_OK);
  roundTrip();
  assert(contract.revisionCount == 4);
  assert(loggerContractFindPlan(&contract, "PB") == NULL);
  assert(loggerContractFindRate(&contract, "RB") == NULL);
  assert(loggerContractFindRate(&contract, "RA") != NULL);
  assert(loggerContractFindPlan(&contract, "Unused") != NULL);
  assert(contract.chargeCount == 1);
  assert(strstr(text, "removed = true") != NULL);
  assert(strstr(text, "extra = 1") == NULL);
  assert(strstr(text, "note = keep") == NULL);
  assert(strstr(text, "kept = yes") != NULL);

  //-- A does not stretch over the removed interval; the others are unchanged.
  assert(importPrice(at(2025, 6, 1, 12)) == -999.0);
  assert(fixedFor(2025, 6) == -999.0);
  assert(fabs(importPrice(at(2024, 6, 1, 12)) - 0.25) < 1e-9);
  assert(fabs(fixedFor(2024, 6) - 10.0) < 1e-9);
  assert(fabs(fixedFor(2026, 6) - 10.0) < 1e-9);
  assert(!loggerContractRevisionDeletable(&contract, "B", now));

  //-- The first revision goes completely, and the tombstone with it.
  assert(loggerContractDeleteRevision(&contract, "A", now) == ESP_OK);
  roundTrip();
  assert(contract.revisionCount == 2);
  assert(importPrice(at(2024, 6, 1, 12)) == -999.0);
  assert(loggerContractFindRate(&contract, "RA") != NULL);
}

//-- A scheduled revision goes completely: no tombstone, the one before it
//-- continues, and only what it alone used goes with it.
static void testDeleteScheduled(void)
{
  const int64_t now = at(2025, 6, 1, 0);
  parse(fixture, &contract);

  //-- At this time B is in effect, C and D are scheduled.
  assert(loggerContractDeleteRevision(&contract, "B", now) == ESP_ERR_INVALID_STATE);
  assert(loggerContractDeleteRevision(&contract, "C", now) == ESP_OK);
  roundTrip();
  assert(contract.revisionCount == 3);
  assert(strstr(text, "removed = true") == NULL);
  assert(loggerContractFindPlan(&contract, "PC") == NULL);
  assert(loggerContractFindRate(&contract, "RA") != NULL);
  assert(contract.chargeCount == 2);
  assert(fabs(importPrice(at(2026, 6, 1, 12)) - 0.30) < 1e-9);
  assert(fabs(fixedFor(2026, 6) - 20.0) < 1e-9);

  //-- The only revision stays, scheduled or not.
  parse("[Contract]\nschemaVersion = 1\n[Revision.A]\neffectiveFrom = 2030-01-01 00:00\n"
        "importPlan = P\n" PLAN("P", "R") RATE("R", "0.2"),
        &contract);
  assert(!loggerContractRevisionDeletable(&contract, "A", now));
}

static void testMergedTombstones(void)
{
  parse("[Contract]\nschemaVersion = 1\n"
        "[Revision.A]\nimportPlan = P\n"
        "[Revision.B]\neffectiveFrom = 2021-01-01 00:00\nimportPlan = P\n"
        "[Revision.C]\neffectiveFrom = 2022-01-01 00:00\nimportPlan = P\n"
        "[Revision.D]\neffectiveFrom = 2023-01-01 00:00\nimportPlan = P\n" PLAN("P", "R")
            RATE("R", "0.2"),
        &contract);
  const int64_t now = at(2030, 1, 1, 0);
  assert(loggerContractDeleteRevision(&contract, "C", now) == ESP_OK);
  assert(loggerContractDeleteRevision(&contract, "B", now) == ESP_OK);
  roundTrip();
  assert(contract.revisionCount == 3);
  assert(contract.revisions[1].removed && (strcmp(contract.revisions[1].id, "B") == 0));
  assert(importPrice(at(2022, 6, 1, 0)) == -999.0);
  assert(fabs(importPrice(at(2023, 6, 1, 0)) - 0.2) < 1e-9);
}

static void testKeepsRevisions(void)
{
  parse(fixture, &contract);
  parse(fixture, &other);
  assert(loggerContractMissingRevision(&contract, &other) == NULL);
  other.revisionCount--;
  assert(strcmp(loggerContractMissingRevision(&contract, &other), "D") == 0);
}

//-- A replacement document (the .ini import, ?replace=1) obeys the retention
//-- rule for every revision it drops.
static void testReplacementRetention(void)
{
  parse(fixture, &contract);
  const int64_t now = at(2027, 6, 1, 0);
  char kept[LOGGER_CONTRACT_ID_MAX];
  char stored[LOGGER_CONTRACT_FILE_MAX_BYTES + 1];
  size_t length = 0u;

  remove("energyContract.ini");
  assert(loggerContractSaveOperator(&contract, now, kept, sizeof kept) == ESP_OK);

  //-- A ended 2025 and may go; B ended 2026-01-08; C is active.
  const char* const dropped[] = {"B", "C"};

  for (int index = 0; index < 2; index++)
  {
    parse(fixture, &other);

    for (int revision = 0; revision < other.revisionCount; revision++)
    {
      if (strcmp(other.revisions[revision].id, dropped[index]) == 0)
      {
        other.revisions[revision] = other.revisions[--other.revisionCount];
      }
    }

    //-- B's retention ends 2027-01-08; before that it stays.
    const int64_t when = (index == 0) ? at(2027, 1, 7, 0) : now;
    assert(loggerContractSaveOperator(&other, when, kept, sizeof kept) == ESP_ERR_NOT_ALLOWED);
    assert(strcmp(kept, dropped[index]) == 0);
  }

  //-- From here C is in effect and D scheduled.
  const int64_t then = at(2027, 2, 1, 0);

  //-- Marking the active revision removed drops it too.
  parse(fixture, &other);
  other.revisions[2].removed = true;
  assert(strcmp(loggerContractProtectedDrop(&contract, &other, then), "C") == 0);

  //-- Rescheduling the active revision into the future would make it
  //-- deletable: refused like a drop.
  parse(fixture, &other);
  other.revisions[2].effectiveFromUnix = at(2028, 1, 1, 0);
  assert(strcmp(loggerContractProtectedDrop(&contract, &other, then), "C") == 0);

  //-- An unset clock protects even an expired revision, and a scheduled one.
  parse(fixture, &other);
  other.revisionCount--;
  assert(loggerContractSaveOperator(&other, 1000, kept, sizeof kept) == ESP_ERR_NOT_ALLOWED);
  assert(strcmp(kept, "D") == 0);
  parse(fixture, &other);
  other.revisions[0] = other.revisions[--other.revisionCount];
  assert(loggerContractSaveOperator(&other, 1000, kept, sizeof kept) == ESP_ERR_NOT_ALLOWED);

  //-- Nothing was written by a refusal.
  assert(loggerContractReadRaw(stored, sizeof stored, &length));
  parse(stored, &other);
  assert(other.revisionCount == 4);

  //-- A scheduled revision may be changed, or dropped by a replacement.
  other.revisions[3].effectiveFromUnix = at(2029, 1, 1, 0);
  assert(loggerContractProtectedDrop(&contract, &other, then) == NULL);
  other.revisionCount--;
  assert(loggerContractSaveOperator(&other, then, kept, sizeof kept) == ESP_OK);

  //-- So may an expired one.
  other.revisions[0] = other.revisions[--other.revisionCount];
  assert(loggerContractSaveOperator(&other, now, kept, sizeof kept) == ESP_OK);
  remove("energyContract.ini");
}

static void testTombstoneValidation(void)
{
  loggerContractParseResult result;
  const char* bad = "[Contract]\nschemaVersion = 1\n[Revision.A]\nremoved = true\n"
                    "importPlan = P\n" PLAN("P", "R") RATE("R", "0.2");
  assert(loggerContractParse(bad, strlen(bad), &contract, &result) == ESP_OK);
  assert(!result.ok);
}

//-- AT16: a document that is wrong anywhere is refused whole.
static void testInvalidDocuments(void)
{
  static const char* const bad[] = {
      "[Contract]\nschemaVersion = 2\n",
      "[Contract]\nschemaVersion = 1\n[Revision.A]\neffectiveFrom = 2027-02-30 00:00\n"
      "importPlan = P\n" PLAN("P", "R") RATE("R", "0.2"),
      "[Contract]\nschemaVersion = 1\n[Revision.A]\neffectiveFrom = 2027-01-01 00:00\n"
      "importPlan = P\n[Revision.B]\neffectiveFrom = 2027-01-01 00:00\nimportPlan = P\n" PLAN(
          "P", "R") RATE("R", "0.2"),
      "[Contract]\nschemaVersion = 1\n[Revision.A]\nimportPlan = Missing\n",
      "[Contract]\nschemaVersion = 1\n[Revision.A]\nimportPlan = P\n" PLAN("P", "Missing"),
      "[Contract]\nschemaVersion = 1\n[Revision.A]\nimportPlan = P\n" PLAN("P", "R")
          RATE("R", "cheap")};

  for (size_t index = 0; index < sizeof bad / sizeof bad[0]; index++)
  {
    loggerContractParseResult result;
    assert(loggerContractParse(bad[index], strlen(bad[index]), &other, &result) == ESP_OK);

    if (result.ok)
    {
      fprintf(stderr, "accepted invalid document %zu\n", index);
      assert(!result.ok);
    }
  }
}

//-- VAT is added to a retail price and to a charge with 'add'; a recurring
//-- charge is written without a quantity unit.
static void testVat(void)
{
  parse("[Contract]\nschemaVersion = 1\ndefaultVatPercent = 21\n"
        "[Revision.A]\nimportPlan = P\nchargeIds = F\n" PLAN(
            "P", "R") "[Rate.R]\nunitRate = 0.20\nrateUnit = kwh\npriceBasis = "
                      "retail\ntaxTreatment = add\n"
                      "[Charge.F]\nbasis = recurring\namount = 10\nperiod = month\n"
                      "proration = calendarDays\ntaxTreatment = add\nvatPercentOverride = 9\n",
        &contract);
  roundTrip();
  assert(fabs(importPrice(at(2026, 6, 1, 0)) - 0.242) < 1e-9);
  assert(fabs(fixedFor(2026, 6) - 10.9) < 1e-9);
  assert(strstr(text, "unit = kwh") == NULL);
  assert(strstr(text, "rateUnit = kwh") != NULL);
}

//-- One document per argument: "<file> <year> <month>".
static int report(int argc, char** argv)
{
  for (int index = 1; (index + 2) < argc; index += 3)
  {
    FILE* file = fopen(argv[index], "rb");
    assert(file != NULL);
    size_t length = fread(text, 1u, sizeof text - 1u, file);
    fclose(file);
    text[length] = '\0';
    parse(text, &contract);
    roundTrip();

    const int year = atoi(argv[index + 1]);
    const int month = atoi(argv[index + 2]);
    loggerContractPrices prices;
    loggerContractResolvePrices(&contract, at(year, month, 15, 12), false, NULL, &prices);

    for (int channel = 0; channel < 3; channel++)
    {
      for (int slot = 0; slot < 2; slot++)
      {
        if (prices.channel[channel].source[slot] == LOGGER_CONTRACT_PRICE_UNAVAILABLE)
        {
          printf("- ");
        }
        else
        {
          printf("%.6f ", prices.channel[channel].price[slot]);
        }
      }
    }

    const double fixed = fixedFor(year, month);
    printf("%.4f\n", fixed);
  }

  return 0;
}

//-- A rate needs an amount, a floor may stand without a cap, and an id
//-- that does not fit its buffer is refused.
static void testRateAndIdRules(void)
{
  static loggerContract contract;
  loggerContractParseResult report;
  char text[1024];
  const char* form = "[Contract]\nschemaVersion = 1\ncontractCurrency = EUR\n"
                     "[Revision.A]\neffectiveFrom = 2027-01-01 00:00\nimportPlan = P\n"
                     "[Plan.P]\nchannel = import\npricingMode = fixed\nrateId = %s\n"
                     "[Rate.%s]\n%srateUnit = kwh\npriceBasis = finalGross\ntaxTreatment = gross\n";
  const char* fits = "R234567890123456789012345678901"; //-- 31 characters
  const char* tooLong = "R2345678901234567890123456789012";

  snprintf(text, sizeof text, form, fits, fits, "unitRate = 0.2\n");
  assert(loggerContractParse(text, strlen(text), &contract, &report) == ESP_OK && report.ok);
  snprintf(text, sizeof text, form, "R", "R", "");
  assert(loggerContractParse(text, strlen(text), &contract, &report) == ESP_OK && !report.ok);
  snprintf(text, sizeof text, form, "R", "R", "unitRate = 0.2\nrateFloor = 0.1\n");
  assert(loggerContractParse(text, strlen(text), &contract, &report) == ESP_OK && report.ok);
  snprintf(text, sizeof text, form, tooLong, tooLong, "unitRate = 0.2\n");
  assert(loggerContractParse(text, strlen(text), &contract, &report) == ESP_OK && !report.ok);
}

int main(int argc, char** argv)
{
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
  tzset();

  if (argc > 1)
  {
    return report(argc, argv);
  }

  testRetention();
  testDeletion();
  testMergedTombstones();
  testKeepsRevisions();
  testReplacementRetention();
  testDeleteScheduled();
  testInvalidDocuments();
  testTombstoneValidation();
  testVat();
  testRateAndIdRules();
  puts("contract edit: ok");
  return 0;
}
