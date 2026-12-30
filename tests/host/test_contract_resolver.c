//-- The single price resolver and fixed costs (issue #187). Build and run:
//--
//--   cc -Itests/host/stubs -Icomponents/logger_contract/include \
//--      tests/host/test_contract_resolver.c -lm -o $TMPDIR/test_contract_resolver
//--   $TMPDIR/test_contract_resolver

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../components/logger_contract/logger_contract.c"

#define IMPORT LOGGER_CONTRACT_CHANNEL_IMPORT
#define EXPORT LOGGER_CONTRACT_CHANNEL_EXPORT
#define GAS LOGGER_CONTRACT_CHANNEL_GAS
#define NONE LOGGER_CONTRACT_PRICE_UNAVAILABLE
#define CONTRACT LOGGER_CONTRACT_PRICE_CONTRACT
#define DYNAMIC LOGGER_CONTRACT_PRICE_DYNAMIC

static loggerContract contract;
static char document[LOGGER_CONTRACT_FILE_MAX_BYTES];
static size_t used;

static void add(const char* format, ...)
{
  va_list arguments;
  va_start(arguments, format);
  used += (size_t)vsnprintf(document + used, sizeof document - used, format, arguments);
  va_end(arguments);
  assert(used < sizeof document);
}

static void parse(void)
{
  loggerContractParseResult result;
  assert(loggerContractParse(document, used, &contract, &result) == ESP_OK);

  if (!result.ok)
  {
    puts(result.problem);
    abort();
  }

  used = 0;
}

static int64_t at(int year, int month, int day, int hour, int minute)
{
  struct tm parts = {.tm_year = year - 1900,
                     .tm_mon = month - 1,
                     .tm_mday = day,
                     .tm_hour = hour,
                     .tm_min = minute,
                     .tm_isdst = -1};
  return (int64_t)mktime(&parts);
}

static void near(double got, double want)
{
  if (fabs(got - want) > 1e-6)
  {
    printf("got %.8f, want %.8f\n", got, want);
    abort();
  }
}

//-- One revision of the issue's fixture: register plans and one gas plan.
static void addRevision(int n, const char* from, double t1, double t2, double out, double gas,
                        double fee)
{
  add("[Revision.R%d]\neffectiveFrom = %s\nimportPlan = I%d\nexportPlan = E%d\ngasPlan = G%d\n"
      "chargeIds = F%d\n",
      n, from, n, n, n, n);
  add("[Plan.I%d]\nchannel = import\npricingMode = register\nregisterIds = A%d,B%d\n", n, n, n);
  add("[Plan.E%d]\nchannel = export\npricingMode = register\nregisterIds = C%d,D%d\n", n, n, n);
  add("[Plan.G%d]\nchannel = gas\npricingMode = fixed\nrateId = g%d\ngasBillingUnit = m3\n", n, n);
  add("[Register.A%d]\nregisterId = 1-0:1.8.1\nrateId = a%d\n", n, n);
  add("[Register.B%d]\nregisterId = 1-0:1.8.2\nrateId = b%d\n", n, n);
  add("[Register.C%d]\nregisterId = 1-0:2.8.1\nrateId = c%d\n", n, n);
  add("[Register.D%d]\nregisterId = 1-0:2.8.2\nrateId = c%d\n", n, n);

  const char* ids = "abcg";
  const double values[4] = {t1, t2, out, gas};

  for (int index = 0; index < 4; index++)
  {
    add("[Rate.%c%d]\nunitRate = %.6f\nrateUnit = %s\npriceBasis = finalGross\n"
        "taxTreatment = gross\n",
        ids[index], n, values[index], (index == 3) ? "m3" : "kwh");
  }

  add("[Charge.F%d]\ncategory = network\nchannel = import\nbasis = recurring\namount = %.2f\n"
      "period = month\nproration = calendarDays\ntaxTreatment = gross\n",
      n, fee);
}

static loggerContractPrices resolve(int64_t when, bool enabled,
                                    const loggerContractDynamicPrice* dynamic)
{
  loggerContractPrices prices;
  loggerContractResolvePrices(&contract, when, enabled, dynamic, &prices);
  return prices;
}

//-- The issue's three revisions; R2 carries synthetic values.
static void testRevisionsAndDynamic(void)
{
  add("[Contract]\nschemaVersion = 1\n");
  addRevision(1, "2026-01-17 20:09", 0.184690, 0.184690, 0.184690, 1.205910, 75.00);
  addRevision(2, "2027-01-01 00:00", 0.21, 0.22, 0.03, 1.5, 75.00);
  addRevision(3, "2027-01-08 00:00", 0.253720, 0.307990, 0.002000, 1.734680, 44.08);
  parse();

  //-- Before the first revision nothing is priced; never zero by default.
  loggerContractPrices p = resolve(at(2026, 1, 17, 20, 8), false, NULL);
  assert(p.revisionId[0] == '\0');
  assert(p.channel[IMPORT].source[0] == NONE && p.channel[GAS].source[0] == NONE);

  p = resolve(at(2026, 1, 17, 20, 9), false, NULL);
  assert(strcmp(p.revisionId, "R1") == 0 && strcmp(p.currency, "EUR") == 0);
  near(p.channel[IMPORT].price[0], 0.184690);

  //-- Half-open boundaries, the non-hour one included.
  assert(loggerContractNextPriceBoundary(&contract, at(2026, 1, 1, 0, 0)) ==
         at(2026, 1, 17, 20, 9));
  assert(loggerContractNextPriceBoundary(&contract, at(2026, 6, 1, 0, 0)) == at(2027, 1, 1, 0, 0));
  assert(loggerContractNextPriceBoundary(&contract, at(2027, 1, 8, 0, 0)) == INT64_MAX);
  assert(strcmp(resolve(at(2027, 1, 1, 0, 0) - 1, false, NULL).revisionId, "R1") == 0);
  assert(strcmp(resolve(at(2027, 1, 1, 0, 0), false, NULL).revisionId, "R2") == 0);

  p = resolve(at(2027, 1, 8, 0, 0), false, NULL);
  assert(strcmp(p.revisionId, "R3") == 0);
  //-- AT06 dual registers, AT07 export, AT08 gas.
  near(100.0 * p.channel[IMPORT].price[0] + 100.0 * p.channel[IMPORT].price[1], 56.171);
  near(p.channel[EXPORT].price[0], 0.002);
  near(10.0 * p.channel[GAS].price[0], 17.3468);
  assert(p.channel[IMPORT].source[1] == CONTRACT && !p.channel[IMPORT].dynamicFallback);

  //-- AT04: dynamic first, per channel; zero and negative are prices.
  const int64_t when = at(2027, 2, 1, 12, 0);
  loggerContractDynamicPrice dynamic = {
      .currency = "EUR", .hasPrice = {true, true, false}, .price = {0.31, -0.05, 0.0}};
  p = resolve(when, true, &dynamic);
  assert(p.channel[IMPORT].source[0] == DYNAMIC && p.channel[IMPORT].source[1] == DYNAMIC);
  near(p.channel[IMPORT].price[1], 0.31);
  near(p.channel[EXPORT].price[0], -0.05);
  assert(p.channel[GAS].source[0] == CONTRACT && p.channel[GAS].dynamicFallback);

  p = resolve(when, false, &dynamic);
  assert(p.channel[IMPORT].source[0] == CONTRACT && !p.channel[IMPORT].dynamicFallback);
  p = resolve(when, true, NULL);
  assert(p.channel[IMPORT].source[0] == CONTRACT && p.channel[IMPORT].dynamicFallback);

  dynamic.price[IMPORT] = 0.0;
  dynamic.hasPrice[GAS] = true;
  dynamic.price[GAS] = 0.99;
  p = resolve(when, true, &dynamic);
  assert(p.channel[IMPORT].source[0] == DYNAMIC && p.channel[IMPORT].price[0] == 0.0);
  near(p.channel[GAS].price[0], 0.99);

  //-- Another currency is refused, not mixed.
  strcpy(dynamic.currency, "SEK");
  p = resolve(when, true, &dynamic);
  assert(p.channel[IMPORT].source[0] == CONTRACT && p.channel[IMPORT].dynamicRejected);

  //-- No contract: only the feed prices.
  strcpy(dynamic.currency, "EUR");
  loggerContractResolvePrices(NULL, when, true, &dynamic, &p);
  assert(p.channel[IMPORT].source[0] == DYNAMIC && strcmp(p.currency, "EUR") == 0);
  loggerContractResolvePrices(NULL, when, false, &dynamic, &p);
  assert(p.channel[IMPORT].source[0] == NONE);

  //-- AT10: 75.00 for 7 days and 44.08 for 24 days.
  loggerContractFixedCosts fixed;
  loggerContractResolveFixedCosts(&contract, at(2027, 1, 1, 0, 0), at(2027, 2, 1, 0, 0), &fixed);
  near(fixed.amount, 7.0 / 31 * 75.00 + 24.0 / 31 * 44.08);
  assert(fixed.configured && fixed.complete);
  double days = 0.0;

  for (int day = 1; day <= 31; day++)
  {
    loggerContractResolveFixedCosts(&contract, at(2027, 1, day, 0, 0), at(2027, 1, day + 1, 0, 0),
                                    &fixed);
    days += fixed.amount;
  }

  near(days, 7.0 / 31 * 75.00 + 24.0 / 31 * 44.08);

  //-- Partly and wholly before the first revision.
  loggerContractResolveFixedCosts(&contract, at(2026, 1, 1, 0, 0), at(2026, 2, 1, 0, 0), &fixed);
  assert(fixed.configured && !fixed.complete);
  loggerContractResolveFixedCosts(&contract, at(2025, 1, 1, 0, 0), at(2025, 2, 1, 0, 0), &fixed);
  assert(!fixed.configured && !fixed.complete && fixed.amount == 0.0);
}

//-- Charges, unit conversion, schedules, fallbacks, partial plans and a
//-- revision without plans (the coverage tombstone of a deleted revision).
static void testRules(void)
{
  add("[Contract]\nschemaVersion = 1\ndefaultVatPercent = 21\n"
      "[Revision.R1]\nimportPlan = I\nexportPlan = E\ngasPlan = G\n"
      "chargeIds = tax,fee,zero\n"
      "[Revision.gone]\neffectiveFrom = 2027-01-01 00:00\n"
      "[Revision.R3]\neffectiveFrom = 2027-02-01 00:00\nimportPlan = S\nexportPlan = D\n"
      "gasPlan = DG\n"
      "[Plan.I]\nchannel = import\npricingMode = register\nregisterIds = A\n"
      "[Register.A]\nregisterId = 1-0:1.8.1\nrateId = mwh\n"
      "[Plan.E]\nchannel = export\npricingMode = fixed\nrateId = out\n"
      "[Plan.G]\nchannel = gas\npricingMode = fixed\nrateId = gas\ngasBillingUnit = kwh\n"
      "gasEnergyPerCorrectedM3 = 10\ngasVolumeCorrectionFactor = 1.1\n"
      "[Plan.S]\nchannel = import\npricingMode = schedule\nscheduleIds = night\n"
      "[Schedule.night]\nrateId = out\nweekdays = mon,tue,wed,thu,fri,sat,sun\n"
      "localStartTime = 23:00\nlocalEndTime = 07:00\n"
      "[Plan.D]\nchannel = export\npricingMode = dynamic\nmissingPricePolicy = fallback\n"
      "fallbackUnitRate = 0.04\n"
      "[Plan.DG]\nchannel = gas\npricingMode = dynamic\ngasBillingUnit = m3\n"
      "[Rate.mwh]\nunitRate = 100\nrateUnit = mwh\npriceBasis = retail\ntaxTreatment = add\n"
      "[Rate.out]\nunitRate = 0.07215\npriceBasis = finalGross\ntaxTreatment = gross\n"
      "[Rate.gas]\nunitRate = 0.1\nrateUnit = kwh\npriceBasis = finalGross\n"
      "taxTreatment = gross\n"
      "[Charge.tax]\ncategory = tax\nchannel = import\nbasis = unit\namount = 10\nunit = mwh\n"
      "[Charge.fee]\ncategory = exportFee\nchannel = export\nbasis = unit\namount = 0.07015\n"
      "unit = kwh\ntaxTreatment = gross\n"
      "[Charge.zero]\ncategory = network\nchannel = import\nbasis = recurring\namount = 0\n"
      "period = month\n");
  parse();

  loggerContractPrices p = resolve(at(2026, 6, 1, 12, 0), false, NULL);
  near(p.channel[IMPORT].price[0], 0.121 + 0.0121);
  assert(p.channel[IMPORT].source[1] == NONE); //-- T2 has no rate
  near(p.channel[EXPORT].price[0], 0.002);
  near(p.channel[GAS].price[0], 0.1 * 10 * 1.1);

  //-- A configured zero differs from no configuration.
  loggerContractFixedCosts fixed;
  loggerContractResolveFixedCosts(&contract, at(2026, 6, 1, 0, 0), at(2026, 7, 1, 0, 0), &fixed);
  assert(fixed.configured && fixed.complete && fixed.amount == 0.0);

  p = resolve(at(2027, 1, 15, 0, 0), false, NULL);
  assert(strcmp(p.revisionId, "gone") == 0);
  assert(p.channel[IMPORT].source[0] == NONE && p.channel[EXPORT].source[0] == NONE);
  loggerContractResolveFixedCosts(&contract, at(2027, 1, 1, 0, 0), at(2027, 2, 1, 0, 0), &fixed);
  assert(!fixed.configured);

  p = resolve(at(2027, 3, 1, 3, 0), false, NULL);
  near(p.channel[IMPORT].price[0], 0.07215);
  near(p.channel[EXPORT].price[0], 0.04);
  assert(p.channel[EXPORT].estimated && p.channel[GAS].source[0] == NONE);
  assert(resolve(at(2027, 3, 1, 12, 0), false, NULL).channel[IMPORT].source[0] == NONE);
  assert(loggerContractNextPriceBoundary(&contract, at(2027, 3, 1, 3, 30)) == at(2027, 3, 1, 7, 0));
  assert(loggerContractNextPriceBoundary(&contract, at(2027, 3, 1, 12, 0)) ==
         at(2027, 3, 1, 23, 0));
}

int main(void)
{
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
  tzset();
  testRevisionsAndDynamic();
  testRules();
  puts("contract resolver tests passed");
  return 0;
}
