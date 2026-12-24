#!/usr/bin/env node
// ==========================================================================
// lastDSMRlogger - host-side check for the consumption-based ring editor
// File: tools/ringedit_check.mjs
// Date: 2026-12-24
//
// Loads app.js in a Node vm sandbox with DOM stubs. The input is either a
// /api/v3/ringedit snapshot or a /api/v3/ringfile-shaped object. No device or
// browser is needed. The optional raw.prices object carries the five Settings
// tariff prices and enables the SPA's weighted-rate Save calculation.
//
// usage: node tools/ringedit_check.mjs <ring.json> [row-window]
// ==========================================================================

import fs from "node:fs";
import vm from "node:vm";

const [ringPath, windowArg] = process.argv.slice(2);

if (ringPath === undefined)
{
  console.error("usage: node tools/ringedit_check.mjs <ring.json> [row-window]");
  process.exit(2);
}

const WINDOW = windowArg !== undefined ? Number(windowArg) : 10;

//-- DOM stubs: app.js touches the document at boot; none of it matters here.
function makeEl()
{
  return {
    style: {setProperty() {}, removeProperty() {}, getPropertyValue() { return ""; }},
    classList: {add() {}, remove() {}, toggle() {}, contains() { return false; }},
    dataset: {},
    addEventListener() {}, removeEventListener() {},
    appendChild() {}, removeChild() {}, insertBefore() {}, replaceChildren() {},
    querySelectorAll() { return []; },
    querySelector() { return makeEl(); },
    setAttribute() {}, getAttribute() { return null; },
    focus() {}, blur() {}, click() {}, setSelectionRange() {},
    value: "", textContent: "", innerHTML: "",
    checked: false, disabled: false, hidden: false,
    options: [], files: [],
  };
}

const elements = {};
const sandbox = {
  console,
  document: {
    getElementById(id)
    {
      if (!(id in elements))
      {
        elements[id] = makeEl();

        if (id === "ringEditTable")
        {
          elements[id].tBodies = [makeEl()];
        }
      }

      return elements[id];
    },
    createElement() { return makeEl(); },
    createTextNode() { return makeEl(); },
    querySelectorAll() { return []; },
    querySelector() { return makeEl(); },
    addEventListener() {}, removeEventListener() {},
    body: makeEl(), documentElement: makeEl(), head: makeEl(),
  },
  fetch() { return Promise.reject(new Error("no network in the harness")); },
  WebSocket: function () {},
  setInterval() { return 0; },
  clearInterval() {},
  setTimeout() { return 0; },
  clearTimeout() {},
  localStorage: {getItem() { return null; }, setItem() {}, removeItem() {}},
  location: {href: "http://harness/", origin: "http://harness", search: "", hash: ""},
  navigator: {onLine: true, userAgent: "harness"},
  history: {pushState() {}, replaceState() {}},
  alert() {},
  URL: {createObjectURL() { return ""; }, revokeObjectURL() {}},
  Blob: function () {},
  Image: function () {},
  MutationObserver: function () { this.observe = () => {}; },
  requestAnimationFrame(callback) { if (typeof callback === "function") { callback(); } return 0; },
  matchMedia() { return {matches: false, addEventListener() {}, addListener() {}}; },
  addEventListener() {}, removeEventListener() {}, dispatchEvent() { return true; },
  getComputedStyle() { return {getPropertyValue() { return ""; }}; },
  screen: {width: 1280, height: 800},
};

sandbox.window = sandbox;
sandbox.globalThis = sandbox;
sandbox.self = sandbox;

const context = vm.createContext(sandbox);
const source = fs.readFileSync(new URL("../components/logger_web/web/app.js", import.meta.url), "utf8");
vm.runInContext(source, context, {filename: "app.js"});

//-- Normalise either supported JSON shape into the editor snapshot.
const raw = JSON.parse(fs.readFileSync(ringPath, "utf8"));
const records = raw.records.map((record, index) =>
{
  const readings = Array.isArray(record.readings) ? record.readings.slice(0, 5) :
                   [record.edT1, record.edT2, record.erT1, record.erT2, record.gas];
  const amounts = Array.isArray(record.amounts) ? record.amounts.slice(0, 3) :
                  [record.ti, record.te, record.tG];

  return {
    index: record.index !== undefined ? record.index : index,
    checksum: record.checksum !== undefined ? record.checksum : index + 1,
    key: record.key,
    readings: readings.map((value) => Number(value) || 0),
    amounts: amounts.map((value) => Number(value) || 0),
    keyProblem: record.keyProblem || "",
    keyRepair: !!record.keyRepair,
    expectedKey: record.expectedKey || 0,
  };
});

const snapshot = {
  ring: raw.ring !== undefined ? raw.ring : "hours",
  count: raw.count !== undefined ? raw.count : records.length,
  clockSynced: raw.clockSynced !== false,
  openPeriodKey: raw.openPeriodKey !== undefined ? raw.openPeriodKey : -1,
  anchorOk: raw.anchorOk !== false,
  anchorProblem: raw.anchorProblem || "",
  records,
};

const result = vm.runInContext(`
  (function ()
  {
    const snap = ${JSON.stringify(snapshot)};
    const plans = ${JSON.stringify(raw.plans || {import: "fixed2", export: "fixed2"})};
    const draft = {rows: {}};
    let editIndex = -1;

    for (let index = 0; index < snap.records.length - 1; index++)
    {
      if (!ringEditIsLockedRow(snap, index))
      {
        editIndex = index;
        break;
      }
    }

    let before = null;

    if (editIndex >= 0)
    {
      const key = String(snap.records[editIndex].key);
      before = ringEditModel(snap, editIndex, null, plans);
      const value = Math.round((before.originalTotals.import > 0 ?
                                Math.max(0, before.originalTotals.import - 1) : 1) * 1000) / 1000;
      draft.rows[key] = {
        tariff: before.tariff,
        tariffEdited: false,
        totals: {import: {text: value.toFixed(3), value: value, invalid: null}},
        rates: {},
      };
    }

    const edited = (editIndex >= 0) ?
                   ringEditModel(snap, editIndex, draft.rows[String(snap.records[editIndex].key)], plans) :
                   null;
    const rebuilt = ringEditRebuild(snap, draft, plans);
    const invalid = ringEditValidate(snap, draft, plans);
    const request = ringEditBuildRequest(snap, draft, plans, ${JSON.stringify(raw.prices || null)});

    return {
      editIndex: editIndex,
      before: before,
      edited: edited,
      rows: rebuilt.readings.slice(0, ${WINDOW}).map((row) => row.map((value) => value.toFixed(3))),
      invalid: {hard: invalid.hard, descent: invalid.descent},
      requestRows: request.records.length,
      requestBytes: JSON.stringify(request).length,
      request: request.records.slice(0, 3),
    };
  })()
`, context);

console.log(`ring ${snapshot.ring}, ${snapshot.records.length} records`);

if (result.editIndex >= 0)
{
  console.log(`edit row ${result.editIndex}: import ${result.before.originalTotals.import.toFixed(3)} -> ` +
              `${result.edited.totals.import.toFixed(3)} kWh`);
  console.log("derived channels:", result.edited.channels.map((value) => value === null ? "—" : value.toFixed(3)).join(" | "));
}
else
{
  console.log("edit row: no editable closed row in this snapshot");
}

console.log(`validation: hard=${result.invalid.hard}, descent=${result.invalid.descent}`);
console.log(`request rows: ${result.requestRows}, bytes: ${result.requestBytes}`);
console.log("request sample:", JSON.stringify(result.request));
console.log(`rebuilt readings (first ${WINDOW} rows, edT1|edT2|erT1|erT2|gas):`);

for (const [index, row] of result.rows.entries())
{
  console.log(`  ${String(index).padStart(2)} | ${row.join(" | ")}`);
}
