#!/usr/bin/env python3
"""Recurring contract charges accrue over local civil periods (issue #135)."""
import os
import re
import subprocess
import tempfile
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
source = (repo / "components/logger_contract/logger_contract.c").read_text()


def definition(name):
    match = re.search(
        r"^(?:static )?[\w \*]+\b%s\([^;{]*\)\n\{\n.*?^\}\n" % name, source, re.M | re.S
    )
    return match.group(0) if match else ""


pricing = (repo / "components/logger_tariffs/logger_pricing.c").read_text()
period_start = re.search(
    r"^static bool periodStartFor\(.*?^\}\n", pricing, re.M | re.S
).group(0)

functions = "".join(
    definition(name)
    for name in (
        "copyField",
        "daysFromCivil",
        "civilToUnix",
        "findChargeIndex",
        "chargeGrossFactor",
        "loggerContractActiveRevisionAt",
        "civilPeriodStart",
        "recurringFraction",
        "nextRevisionStart",
        "revisionHasCharge",
        "chargeFraction",
        "loggerContractResolveCharges",
    )
)

harness = r"""
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "logger_contract.h"
#include "logger_store.h"

""" + functions + period_start + r"""
static loggerContract contract;
static int failures;

static int64_t at(int year, int month, int day, int hour)
{
  struct tm parts = {.tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = day,
                     .tm_hour = hour, .tm_isdst = -1};
  return (int64_t)mktime(&parts);
}

static double accrue(int64_t from, int64_t to)
{
  loggerContractChargeAccrual out[2];
  return loggerContractResolveCharges(&contract, from, to, out, 2) ? out[0].amount : 0.0;
}

static void expect(const char* name, double got, double want)
{
  if (fabs(got - want) > 1e-6)
  {
    printf("%s: got %.6f, want %.6f\n", name, got, want);
    failures++;
  }
}

static double sumHours(int64_t from, int64_t to)
{
  double total = 0.0;
  for (int64_t hour = from; hour < to; hour += 3600)
  {
    total += accrue(hour, hour + 3600);
  }
  return total;
}

int main(void)
{
  loggerContractCharge* charge = &contract.charges[0];
  loggerContractRevision* revision = &contract.revisions[0];
  contract.chargeCount = 1;
  strcpy(charge->id, "fee");
  charge->basis = LOGGER_CONTRACT_CHARGE_RECURRING;
  charge->hasAmount = true;
  charge->amount = 10.0;
  revision->chargeCount = 1;
  strcpy(revision->chargeIds[0], "fee");
  contract.revisionCount = 1;

  const int modes[] = {LOGGER_CONTRACT_PRORATE_ELAPSED, LOGGER_CONTRACT_PRORATE_DAYS};

  for (int index = 0; index < 2; index++)
  {
    charge->proration = modes[index];
    charge->period = LOGGER_CONTRACT_PERIOD_MONTH;
    expect("january row", accrue(at(2026, 1, 1, 0), at(2026, 2, 1, 0)), 10.0);
    expect("march row (DST)", accrue(at(2026, 3, 1, 0), at(2026, 4, 1, 0)), 10.0);
    expect("january day", accrue(at(2026, 1, 15, 0), at(2026, 1, 16, 0)), 10.0 / 31);
    expect("january hours", sumHours(at(2026, 1, 1, 0), at(2026, 2, 1, 0)), 10.0);
    expect("two months", accrue(at(2026, 1, 1, 0), at(2026, 3, 1, 0)), 20.0);
    charge->period = LOGGER_CONTRACT_PERIOD_YEAR;
    expect("year", accrue(at(2026, 1, 1, 0), at(2027, 1, 1, 0)), 10.0);
    charge->period = LOGGER_CONTRACT_PERIOD_DAY;
    expect("day", accrue(at(2026, 10, 25, 0), at(2026, 10, 26, 0)), 10.0);
    expect("day hours (25 h)", sumHours(at(2026, 10, 25, 0), at(2026, 10, 26, 0)), 10.0);
  }

  //-- A charge starting at noon on the 17th of a 31 day month.
  charge->period = LOGGER_CONTRACT_PERIOD_MONTH;
  charge->hasEffectiveFrom = true;
  charge->effectiveFromUnix = at(2026, 1, 17, 12);
  charge->proration = LOGGER_CONTRACT_PRORATE_DAYS;
  expect("partial days", accrue(at(2026, 1, 1, 0), at(2026, 2, 1, 0)), 10.0 * 15 / 31);
  expect("partial day hours", sumHours(at(2026, 1, 17, 0), at(2026, 1, 18, 0)), 10.0 / 31);
  charge->proration = LOGGER_CONTRACT_PRORATE_PERIODS;
  expect("incomplete period", accrue(at(2026, 1, 1, 0), at(2026, 2, 1, 0)), 0.0);
  expect("complete period", accrue(at(2026, 2, 1, 0), at(2026, 3, 1, 0)), 10.0);
  expect("open period", accrue(at(2026, 2, 1, 0), at(2026, 2, 20, 0)), 0.0);

  //-- A first revision that starts on 15 January.
  charge->hasEffectiveFrom = false;
  charge->proration = LOGGER_CONTRACT_PRORATE_DAYS;
  revision->hasEffectiveFrom = true;
  revision->effectiveFromUnix = at(2026, 1, 15, 0);
  expect("mid-month start", accrue(at(2026, 1, 1, 0), at(2026, 2, 1, 0)), 10.0 * 17 / 31);
  expect("year of start", accrue(at(2026, 1, 16, 0), at(2026, 1, 17, 0)), 10.0 / 31);

  //-- A fee that changes mid-month: the second revision lists another charge.
  loggerContractCharge* raised = &contract.charges[1];
  *raised = *charge;
  strcpy(raised->id, "fee2");
  raised->amount = 31.0;
  contract.chargeCount = 2;
  contract.revisions[1] = *revision;
  contract.revisions[1].effectiveFromUnix = at(2026, 1, 21, 0);
  strcpy(contract.revisions[1].chargeIds[0], "fee2");
  contract.revisionCount = 2;
  loggerContractChargeAccrual both[2];
  expect("two charges", loggerContractResolveCharges(&contract, at(2026, 1, 1, 0),
                                                     at(2026, 2, 1, 0), both, 2), 2);
  expect("old fee", both[0].amount, 10.0 * 6 / 31);
  expect("new fee", both[1].amount, 11.0);

  //-- A revision that keeps the charge does not split its period.
  strcpy(contract.revisions[1].chargeIds[0], "fee");
  charge->proration = LOGGER_CONTRACT_PRORATE_PERIODS;
  revision->effectiveFromUnix = at(2025, 1, 1, 0);
  expect("kept charge", accrue(at(2026, 1, 1, 0), at(2026, 2, 1, 0)), 10.0);

  uint64_t start = 0;
  expect("hour key", periodStartFor(LOGGER_RING_HOURS, 26122809, &start) ? (double)start : 0,
         (double)at(2026, 12, 28, 9));
  expect("day key", periodStartFor(LOGGER_RING_DAYS, 261228, &start) ? (double)start : 0,
         (double)at(2026, 12, 28, 0));
  expect("month key", periodStartFor(LOGGER_RING_MONTHS, 2612, &start) ? (double)start : 0,
         (double)at(2026, 12, 1, 0));

  if (failures == 0)
  {
    puts("recurring charge tests passed");
  }
  return failures != 0;
}
"""

with tempfile.TemporaryDirectory(prefix="lastdsmr-charges-") as directory:
    out = Path(directory) / "charges.c"
    out.write_text(harness)
    binary = Path(directory) / "charges"
    subprocess.run(
        [
            "cc",
            "-fsanitize=address,undefined",
            "-I" + str(repo / "components/logger_contract/include"),
            "-I" + str(repo / "components/logger_store/include"),
            "-I" + str(repo / "tests/host/stubs"),
            str(out),
            "-o",
            str(binary),
        ],
        check=True,
    )
    environment = dict(os.environ, TZ="CET-1CEST,M3.5.0,M10.5.0/3")
    subprocess.run([str(binary)], env=environment, check=True)
