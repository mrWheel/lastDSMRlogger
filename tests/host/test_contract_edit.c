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

  //-- Active, scheduled, unknown and an unset clock.
  assert(!loggerContractRevisionDeletable(&contract, "C", at(2027, 2, 1, 0)));
  assert(!loggerContractRevisionDeletable(&contract, "D", at(2027, 2, 1, 0)));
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

static void testTombstoneValidation(void)
{
  loggerContractParseResult result;
  const char* bad = "[Contract]\nschemaVersion = 1\n[Revision.A]\nremoved = true\n"
                    "importPlan = P\n" PLAN("P", "R") RATE("R", "0.2");
  assert(loggerContractParse(bad, strlen(bad), &contract, &result) == ESP_OK);
  assert(!result.ok);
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
  testTombstoneValidation();
  testVat();
  puts("contract edit: ok");
  return 0;
}
