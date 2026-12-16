#!/usr/bin/env node
// ==========================================================================
// lastDSMRlogger - direct-invocation harness for the ring-edit logic
// File: tools/ringedit_check.mjs - host-side, no device needed
// Date: 2026-12-16
//
// Most ring-edit PRs touch pure logic in components/logger_web/web/app.js
// (run classification, spreads, validation). This harness loads that file in
// a vm sandbox with DOM stubs and runs the ring-edit functions against a
// ring snapshot read from a JSON file - no device, no browser, no flash.
// The companion run-skill (.claude/skills/run-lastdsmrlogger) documents it.
//
// usage: node tools/ringedit_check.mjs <ring.json> [row-window]
//
// <ring.json> holds either
//   { "ring": "hours", "records": [ { "key": 26121615, "readings": [a,b,c,d,e],
//                                     "amounts": [x,y,z] } , ... ] }
// or the /api/v3/ringfile shape
//   { "ring": "hours", "records": [ { "key": ..., "edT1": a, ..., "gas": e,
//                                     "ti": x, "te": y, "tG": z, "nc": n } ] }
// newest first, exactly as the store keeps it.
//
// It prints: the suspect rows (equality-pair rule), the checked mask, the
// plan's fills and skipped reasons, and the rebuilt readings after entering
// the fills - the same numbers the Edit view would carry into a save.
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
    style: { setProperty() {}, removeProperty() {}, getPropertyValue() { return ""; } },
    classList: { add() {}, remove() {}, toggle() {}, contains() { return false; } },
    dataset: {},
    addEventListener() {}, removeEventListener() {},
    appendChild() {}, removeChild() {}, insertBefore() {}, replaceChildren() {},
    querySelectorAll() { return []; },
    querySelector() { return makeEl(); },
    setAttribute() {}, getAttribute() { return null; },
    focus() {}, blur() {}, click() {},
    value: "", textContent: "", innerHTML: "",
    checked: false, disabled: false,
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
  localStorage: { getItem() { return null; }, setItem() {}, removeItem() {} },
  location: { href: "http://harness/", origin: "http://harness", search: "", hash: "" },
  navigator: { onLine: true, userAgent: "harness" },
  history: { pushState() {}, replaceState() {} },
  alert() {},
  URL: { createObjectURL() { return ""; }, revokeObjectURL() {} },
  Blob: function () {},
  Image: function () {},
  MutationObserver: function () { this.observe = () => {}; },
  requestAnimationFrame() { return 0; },
  matchMedia() { return { matches: false, addEventListener() {}, addListener() {} }; },
  addEventListener() {}, removeEventListener() {}, dispatchEvent() { return true; },
  getComputedStyle() { return { getPropertyValue() { return ""; } }; },
  screen: { width: 1280, height: 800 },
};

sandbox.window = sandbox;
sandbox.globalThis = sandbox;
sandbox.self = sandbox;

const context = vm.createContext(sandbox);

const source = fs.readFileSync(new URL("../components/logger_web/web/app.js", import.meta.url), "utf8");
vm.runInContext(source, context, { filename: "app.js" });

//-- Normalise either JSON shape into the snapshot the app functions expect.
const raw = JSON.parse(fs.readFileSync(ringPath, "utf8"));

const records = raw.records.map((record) =>
{
  const readings = Array.isArray(record.readings)
    ? record.readings.slice(0, 5)
    : [record.edT1, record.edT2, record.erT1, record.erT2, record.gas];

  const amounts = Array.isArray(record.amounts)
    ? record.amounts.slice(0, 3)
    : [record.ti, record.te, record.tG];

  return { key: record.key, readings: readings.map((v) => Number(v) || 0),
           amounts: amounts.map((v) => Number(v) || 0),
           keyProblem: "", keyRepair: null };
});

const snapshot = { ring: raw.ring !== undefined ? raw.ring : "hours", records: records };

const result = vm.runInContext(`
  (function ()
  {
    const snap = ${JSON.stringify(snapshot)};
    const selection = ringEditDetectGaps(snap);
    const rebuilt = ringEditRebuild(snap, { rows: {} });
    const plan = ringEditPlanGapFills(snap, rebuilt, selection);

    //-- Enter the plan's fills as pending use edits, then rebuild: these are
    //-- the readings a save would carry.
    const draft = { rows: {} };

    for (const fill of plan.fills)
    {
      for (const cell of fill.cells)
      {
        const key = String(snap.records[cell.row].key);

        if (draft.rows[key] === undefined)
        {
          draft.rows[key] = { consumption: {}, amounts: {} };
        }

        draft.rows[key].consumption[fill.channel] = { text: cell.use.toFixed(3), value: cell.use, invalid: null };
      }
    }

    const after = ringEditRebuild(snap, draft);
    const invalid = ringEditValidate(snap, draft, after);

    return {
      checked: selection.checked,
      regions: ringEditClassify(snap).regions,
      fills: plan.fills.map((fill) => ({
        channel: fill.channel, first: fill.first, end: fill.end, cells: fill.cells,
      })),
      skipped: plan.skipped,
      rows: after.readings.slice(0, ${WINDOW}).map((row) => row.map((v) => v.toFixed(3))),
      invalid: { hard: invalid.hard, descent: invalid.descent },
    };
  })()
`, context);

const rows = result.rows.map((row, index) => `  ${String(index).padStart(2)} | ${row.join(" | ")}`);

console.log(`ring ${snapshot.ring}, ${snapshot.records.length} records`);
console.log("regions      :", result.regions.map((r) => `ch${r.channel} ${r.start}..${r.end}`).join(", "));
console.log("checked rows :", result.checked.map((v, i) => (v === true ? i : null)).filter((v) => v !== null));
console.log("fills        :", result.fills.length);

for (const fill of result.fills)
{
  console.log(`  channel ${fill.channel} rows ${fill.first}..${fill.end}:`,
              fill.cells.map((c) => `${c.row}:${c.use.toFixed(3)}`).join(" "));
}

console.log("skipped      :");
for (const reason of result.skipped)
{
  console.log("  " + reason);
}

console.log(`rebuilt readings after the plan (first ${WINDOW} rows, edT1|edT2|erT1|erT2|gas):`);
for (const line of rows)
{
  console.log(line);
}

console.log(`validation   : hard ${result.invalid.hard}, descent ${result.invalid.descent}`);