//-- Drives the contract panel of app.js in a minimal DOM (issue #187). Run by
//-- test_contract_editor.py.
import fs from "node:fs";
import vm from "node:vm";
import assert from "node:assert";

const web = new URL("../../components/logger_web/web", import.meta.url).pathname;

class Element {
  constructor(tag) {
    this.tagName = tag.toUpperCase();
    this.children = [];
    this.listeners = {};
    this.dataset = {};
    this.hidden = false;
    this.value = "";
    this._text = "";
    this.options = [];
    this.tBodies = [];
    this.classList = { add() {}, remove() {}, toggle() {}, contains: () => false };
  }
  set textContent(v) { this._text = String(v); this.children = []; this.options = []; }
  get textContent() { return this._text + this.children.map((c) => c.textContent).join(""); }
  appendChild(c) {
    c.parentElement = this;
    this.children.push(c);
    if (c.tagName === "OPTION") { this.options.push(c); if (c.selected) this.value = c.value; }
    return c;
  }
  remove() { const p = this.parentElement; if (p) p.children.splice(p.children.indexOf(this), 1); }
  removeChild(c) { c.remove(); }
  addEventListener(n, f) { (this.listeners[n] ||= []).push(f); }
  fire(n) { (this.listeners[n] || []).forEach((f) => f({ target: this, preventDefault() {} })); }
  all(tag) {
    return this.children.flatMap((c) => [...(c.tagName === tag ? [c] : []), ...c.all(tag)]);
  }
  querySelectorAll(tag) { return /^[a-z]+$/.test(tag) ? this.all(tag.toUpperCase()) : []; }
  setAttribute() {}
  click() { this.fire("click"); }
}

const ids = new Map();
const html = fs.readFileSync(web + "/index.html", "utf8");
for (const match of html.matchAll(/<(\w+)[^>]*?\sid="(\w+)"/g)) {
  ids.set(match[2], new Element(match[1]));
}
ids.get("contractRevisionTable").tBodies = [new Element("tbody")];
ids.get("contractAddCopy").parentElement = new Element("div");

const posts = [];
const questions = [];
const stored = `[Contract]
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
[Plan.E]
channel = export
pricingMode = fixed
rateId = A
[Plan.G]
channel = gas
pricingMode = dynamic
missingPricePolicy = fallback
fallbackUnitRate = 1.2
[Plan.I]
channel = import
pricingMode = fixed
rateId = A
[Rate.A]
unitRate = 0.25
rateUnit = kwh
priceBasis = finalGross
[Charge.N]
basis = recurring
category = network
amount = 75
period = month
taxTreatment = gross
`;
const revision = (id, from, unix, extra) => ({ id, effectiveFrom: from, fromUnix: unix, ...extra });
const context = {
  console,
  setTimeout, clearTimeout, setInterval: () => 0, clearInterval() {},
  window: { addEventListener() {}, confirm: (q) => (questions.push(q), true), location: {} },
  localStorage: { getItem: () => null, setItem() {} },
  document: {
    createElement: (t) => new Element(t),
    getElementById: (i) => ids.get(i) || null,
    querySelectorAll: () => [],
    querySelector: () => null,
    addEventListener() {},
    body: new Element("body"),
  },
  Node: class {},
  fetch: (url, options = {}) => {
    if (options.method === "POST") posts.push({ url, body: options.body });
    const data = url.startsWith("/api/v3/tariffs")
      ? { effective: null }
      : { ok: true };
    return Promise.resolve({ ok: true, json: () => Promise.resolve(data) });
  },
};
vm.createContext(context);
const source = fs.readFileSync(web + "/app.js", "utf8").replace(/\n\s*boot\(\);/g, "");
vm.runInContext(source, context);
const run = (code) => vm.runInContext(code, context);
const tick = () => new Promise((r) => setTimeout(r, 20));
const el = (id) => ids.get(id);

context.ids = ids;
run(`ids.forEach((v, k) => el[k] = v);
     initializeCustomSelects = () => {}; refreshCustomSelects = () => {};
     closeCustomSelectMenus = () => {}; hideWaitingOverlay = () => {}; loadContract = () => {};`);
context.frame = {
  installed: true, generation: 4, ini: stored, state: {},
  revisions: [revision("R1", "", 0, { active: true, deletable: true }),
              revision("R2", "2027-01-01 00:00", 1798758000, { scheduled: true })],
};
run("contractRender(frame)");

const rows = el("contractRevisionTable").tBodies[0].children;
assert.deepStrictEqual(rows.map((r) => r.children.slice(0, 4).map((c) => c.textContent)),
  [["R1", "beginning", "2027-01-01 00:00", "Active"], ["R2", "2027-01-01 00:00", "—", "Scheduled"]]);
const button = (row, name) => rows[row].all("BUTTON").find((b) => b.textContent === name);
assert.strictEqual(button(0, "Delete").disabled, false);
assert.strictEqual(button(1, "Delete").disabled, true);

// The settings Save does not save the contract: hidden on that tab only.
run('showSettingsGroup("contract")');
assert.strictEqual(el("saveSettings").hidden, true);
run('showSettingsGroup("p1port")');
assert.strictEqual(el("saveSettings").hidden, false);
run('showSettingsGroup("contract")');

// Edit R2, add VAT to the rate.
button(1, "Edit").click();
assert.strictEqual(el("contractEditor").hidden, false);
const body = el("contractEditorBody");
const row = (label) => {
  const find = (node) => node.children.flatMap((c) =>
    (c.tagName === "DIV" && c.children[0]?.tagName === "LABEL" && c.children[0].textContent === label)
      ? [c] : find(c));
  return find(body)[0];
};
const tax = row("Electricity import rate (per kWh) VAT").children[1];
assert.strictEqual(tax.value, "gross");
assert.strictEqual(row("Electricity import rate (per kWh) VAT %").hidden, true);
tax.value = "add";
tax.fire("change");
assert.strictEqual(row("Electricity import rate (per kWh) VAT %").hidden, false);

// Without any percentage the save is refused locally.
el("contractSaveRevision").listeners.click = [() => run("contractEditorSave()")];
el("contractSaveRevision").click();
assert.strictEqual(posts.length, 0);
assert.match(el("contractMessage").textContent, /VAT percentage/);

row("Electricity import rate (per kWh) VAT %").children[1].value = "21";
el("contractSaveRevision").click();
await tick();
assert.deepStrictEqual(posts.map((p) => p.url),
  ["/api/v3/contract?validateOnly=1", "/api/v3/contract?generation=4"]);
assert.match(posts[1].body, /\[Rate\.A_2\][^\[]*priceBasis = retail[^\[]*vatPercentOverride = 21/);
assert.match(posts[1].body, /\[Rate\.A\]\r\nunitRate = 0\.25\r\nrateUnit = kwh\r\npriceBasis = finalGross/);
assert.strictEqual(el("contractEditor").hidden, true);

// Add, then cancel: nothing is posted.
posts.length = 0;
el("contractAddFrom").value = "2028-01-01T00:00";
el("contractAddCopy").value = "R2";
run("contractAddClicked()");
assert.strictEqual(el("contractEditorTitle").textContent, "New revision R3");
run("contractCloseEditor()");
assert.strictEqual(posts.length, 0);

// Delete asks and posts to the backend action.
button(0, "Delete").click();
await tick();
assert.strictEqual(posts[0].url, "/api/v3/contract/delete?revision=R1&generation=4");
assert.match(questions.at(-1), /Delete revision R1.*until 2027-01-01 00:00/s);

// A scheduled revision the device marks deletable can be deleted.
context.frame.revisions[1].deletable = true;
run("contractRender(frame)");
posts.length = 0;
button(1, "Delete").click();
await tick();
assert.strictEqual(posts[0].url, "/api/v3/contract/delete?revision=R2&generation=4");
assert.match(questions.at(-1), /Delete revision R2, scheduled from/);

// Import: a file lacking a revision is named in the question and sent with replace.
posts.length = 0;
el("contractImportFile").files = [{ name: "a.ini",
  text: () => Promise.resolve(stored.replace(/\[Revision\.R2\][^\[]*/, "")) }];
run("contractImport()");
await tick();
assert.match(questions.at(-1), /does not contain revision R2/);
assert.strictEqual(posts[1].url, "/api/v3/contract?replace=1&generation=4");
console.log("contract UI: ok");
process.exit(0);
