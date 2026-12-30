#!/usr/bin/env python3
"""The revision editor's document model (issue #187, AT11): app.js edits are
run in node and every resulting document is checked by the firmware parser."""
import json
import subprocess
import tempfile
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
app = (repo / "components/logger_web/web/app.js").read_text()
model = app.split("//-- ---- contract document model (begin) ----")[1].split(
    "//-- ---- contract document model (end) ----")[0]
contract = repo / "components/logger_contract"


def rate(name, value, unit="kwh"):
    # finalGross with the default taxTreatment (add): VAT is not applied.
    return f"[Rate.{name}]\nunitRate = {value}\nrateUnit = {unit}\npriceBasis = finalGross\n"


document = """[Contract]
schemaVersion = 1
[Revision.R1]
importPlan = I
exportPlan = E
gasPlan = G
chargeIds = N
[Revision.R2]
effectiveFrom = 2027-01-01 00:00
importPlan = I
exportPlan = E
gasPlan = G
chargeIds = N
advanced = 7
[Plan.I]
channel = import
pricingMode = register
registerIds = T1,T2
[Plan.E]
channel = export
pricingMode = fixed
rateId = X
[Plan.G]
channel = gas
pricingMode = fixed
rateId = Gas
gasBillingUnit = m3
[Register.T1]
registerId = 1-0:1.8.1
rateId = Both
[Register.T2]
registerId = 1-0:1.8.2
rateId = Both
""" + rate("Both", 0.2) + rate("X", 0.05) + rate("Gas", 1.2, "m3") + """[Charge.N]
basis = recurring
category = network
amount = 75
period = month
proration = calendarDays
taxTreatment = gross
[Vendor.Z]
kept = yes
"""

script = model + r"""
const assert = require("assert");
const fs = require("fs");
const source = fs.readFileSync("source.ini", "utf8");
const save = (name, doc) => fs.writeFileSync(name, contractWriteIni(doc));
const edit = (doc, id, change) =>
{
  const form = contractRevisionForm(doc, id);
  change(form);
  assert.strictEqual(contractFormProblem(form), "");
  contractApplyForm(doc, id, form);
  return doc;
};

//-- An unchanged form changes nothing.
const same = edit(contractParseIni(source), "R2", () => {});
assert.deepStrictEqual(same, contractParseIni(source));

//-- A shared plan, register, rate and charge are copied for the edited
//-- revision; VAT added to one rate and to the charge.
const edited = edit(contractParseIni(source), "R2", (form) =>
{
  form.defaultVat = "21";
  form.channels.import.rates[1] = {value: "0.3", addVat: true, vat: ""};
  form.channels.export.rates[0].value = "0.002";
  form.channels.gas.rates[0] = {value: "1.0", addVat: true, vat: "9"};
  form.charges[0] = Object.assign({}, form.charges[0], {amount: "40", tax: "add", vat: ""});
});
assert.strictEqual(contractGet(contractSection(edited, "Revision", "R1"), "importPlan"), "I");
assert.notStrictEqual(contractGet(contractSection(edited, "Revision", "R2"), "importPlan"), "I");
assert.strictEqual(contractGet(contractSection(edited, "Rate", "Both"), "unitRate"), "0.2");
assert.strictEqual(contractGet(contractSection(edited, "Charge", "N"), "amount"), "75");
assert.strictEqual(contractGet(contractSection(edited, "Revision", "R2"), "advanced"), "7");
assert.strictEqual(contractGet(contractSection(edited, "Vendor", "Z"), "kept"), "yes");
save("edited.ini", edited);

//-- Editing the other revision afterwards changes its definitions in place.
const count = edited.length;
edit(edited, "R2", (form) => { form.channels.export.rates[0].value = "0.003"; });
assert.strictEqual(edited.length, count);

//-- A new revision copies another; a mode change and a removed charge leave
//-- the source untouched.
const added = contractParseIni(source);
assert.strictEqual(contractAddRevision(added, "2028-01-01 00:00", "R2"), "R3");
edit(added, "R3", (form) =>
{
  form.channels.import.mode = "single";
  form.channels.import.rates[0] = {value: "0.4", addVat: false, vat: ""};
  form.channels.export.mode = "dynamic";
  form.channels.export.rates[0] = {value: "0", addVat: false, vat: ""};
  form.channels.gas.mode = "dynamic";
  form.channels.gas.rates[0] = {value: "1.1", addVat: false, vat: ""};
  form.charges = [{id: null, name: "Tax credit", category: "tax", amount: "-5",
                   period: "month", tax: "gross", vat: ""}];
});
save("added.ini", added);

//-- The contract rate of a dynamic plan is shown, kept and editable.
assert.strictEqual(contractRevisionForm(added, "R3").channels.gas.rates[0].value, "1.1");
const again = edit(contractParseIni(contractWriteIni(added)), "R3", () => {});
assert.deepStrictEqual(again, contractParseIni(contractWriteIni(added)));
edit(again, "R3", (form) => { form.channels.gas.rates[0].value = "1.3"; });
assert.strictEqual(contractRevisionForm(again, "R3").channels.gas.rates[0].value, "1.3");

//-- No plan, a missing register rate and a dynamic plan without a contract
//-- rate are refused.
for (const change of [
  (form) => { form.channels.gas.mode = "none"; },
  (form) => { form.channels.import.rates[1].value = ""; },
  (form) => { form.channels.export.mode = "dynamic";
              form.channels.export.rates[0].value = ""; }])
{
  const form = contractRevisionForm(contractParseIni(source), "R1");
  change(form);
  assert.notStrictEqual(contractFormProblem(form), "");
}

//-- A new document from nothing.
const fresh = [];
contractAddRevision(fresh, "", "");
edit(fresh, "R1", (form) =>
{
  form.defaultVat = "21";
  form.channels.import.mode = "dual";
  form.channels.import.rates[0] = {value: "0.1", addVat: true, vat: ""};
  form.channels.import.rates[1] = {value: "0.2", addVat: false, vat: ""};
  form.channels.export.mode = "single";
  form.channels.export.rates[0] = {value: "0", addVat: false, vat: ""};
  form.channels.gas.mode = "single";
  form.channels.gas.rates[0] = {value: "1.5", addVat: false, vat: ""};
  form.charges = [{id: null, name: "Net", category: "network", amount: "12",
                   period: "year", tax: "add", vat: "10"}];
});
save("fresh.ini", fresh);

//-- A missing VAT percentage is refused before anything is written.
const missing = contractRevisionForm(contractParseIni(source), "R1");
missing.channels.export.rates[0].addVat = true;
assert.notStrictEqual(contractFormProblem(missing), "");

//-- finalGross with taxTreatment add is shown as VAT included.
assert.strictEqual(missing.channels.gas.rates[0].addVat, false);
"""

with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    (work / "source.ini").write_text(document)
    (work / "model.js").write_text(script)
    subprocess.run(["node", "model.js"], cwd=work, check=True)
    subprocess.run(
        ["cc", "-I", str(repo / "tests/host/stubs"), "-I", str(contract / "include"),
         "-I", str(repo / "components/logger_store/include"),
         "-I", str(repo / "managed_components/mrwheel__ring_file_store/include"),
         str(repo / "tests/host/test_contract_edit.c"), str(contract / "logger_contract.c"),
         str(contract / "logger_contract_store.c"), str(contract / "logger_contract_edit.c"),
         "-lm", "-o", "check"], cwd=work, check=True)
    cases = [("source.ini", 2027, 6), ("edited.ini", 2026, 6), ("edited.ini", 2027, 6),
             ("added.ini", 2027, 6), ("added.ini", 2028, 6), ("fresh.ini", 2026, 6)]
    # The documented examples parse and price as they say.
    for name in ("single", "multi"):
        (work / f"{name}.ini").write_text((repo / f"examples/energyContract.{name}.ini").read_text())

    cases += [("single.ini", 2027, 6), ("multi.ini", 2026, 6), ("multi.ini", 2027, 6)]
    out = subprocess.run(["./check"] + [str(item) for case in cases for item in case],
                         cwd=work, check=True, capture_output=True, text=True).stdout.split("\n")

# import T1 T2, export T1 T2, gas T1 T2, fixed costs of the month
expected = [
    "0.200000 0.200000 0.050000 0.050000 1.200000 1.200000 75.0000",
    "0.200000 0.200000 0.050000 0.050000 1.200000 1.200000 75.0000",
    "0.200000 0.363000 0.002000 0.002000 1.090000 1.090000 48.4000",
    "0.200000 0.200000 0.050000 0.050000 1.200000 1.200000 75.0000",
    "0.400000 0.400000 0.000000 0.000000 1.100000 1.100000 -5.0000",
    "0.121000 0.200000 0.000000 0.000000 1.500000 1.500000 1.0849",
    "0.250000 0.250000 0.050000 0.050000 1.200000 1.200000 75.0000",
    "0.184690 0.184690 0.184690 0.184690 1.205910 1.205910 75.0000",
    "0.253720 0.307990 0.002000 0.002000 1.734680 1.734680 44.0800",
]
for case, line, want in zip(cases, out, expected):
    assert line.strip() == want, f"{case}: {line.strip()} != {want}"

subprocess.run(["node", str(repo / "tests/host/contract_panel_check.mjs")], check=True)
print("contract editor: ok")
