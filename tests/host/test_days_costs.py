#!/usr/bin/env python3
"""Days and Months Costs (issue #197): weekday and month pairing, missing days, boundaries."""
import re
import subprocess
from pathlib import Path

app = (Path(__file__).resolve().parents[2] / "components/logger_web/web/app.js").read_text()


def js_function(name):
    match = re.search(r"^function %s\(.*?^\}\n" % name, app, re.M | re.S)
    assert match, name
    return match.group(0)


script = "".join(js_function(n) for n in ("daysKeyBack", "daysCostsLayout", "monthsKeyBack",
                                          "monthsCostsLayout", "hoursKeyBack", "hoursCostsLayout")) + """
const assert = require("assert");
assert.strictEqual(daysKeyBack(270101, 1), 261231);
assert.strictEqual(daysKeyBack(280301, 1), 280229);
assert.strictEqual(daysCostsLayout([]), null);
const records = [];
for (let back = 16; back >= 0; back--)
{
  if (back !== 3) records.push({key: daysKeyBack(270105, back)});
}
const layout = daysCostsLayout(records);
const weekday = (key) => new Date(Date.UTC(2000 + Math.floor(key / 10000),
  Math.floor(key / 100) % 100 - 1, key % 100)).getUTCDay();
assert.strictEqual(layout.today.key, 270105);
assert.deepStrictEqual(layout.recent.map((e) => e.key),
  [270104, 270103, 270102, 270101, 261231, 261230, 261229]);
assert.deepStrictEqual(layout.previous.map((e) => e.key),
  [261228, 261227, 261226, 261225, 261224, 261223, 261222]);
assert.strictEqual(layout.recent[2].record, null);
assert.strictEqual(layout.recent[3].record.key, 270101);
layout.recent.forEach((e, i) => assert.strictEqual(weekday(e.key), weekday(layout.previous[i].key)));
"""
script += """
const months = [];
for (let back = 30; back >= 0; back--)
{
  if (back !== 2) months.push({key: monthsKeyBack(2701, back)});
}
const years = monthsCostsLayout(months);
assert.strictEqual(years.current.key, 2701);
assert.strictEqual(years.recent[0].key, 2612);
assert.strictEqual(years.recent[11].key, 2601);
assert.strictEqual(years.previous[0].key, 2512);
assert.strictEqual(years.previous[11].key, 2501);
assert.strictEqual(years.recent[1].record, null);
years.recent.forEach((e, i) => assert.strictEqual(e.key % 100, years.previous[i].key % 100));
"""
script += """
assert.strictEqual(hoursKeyBack(27010100, 1), 26123123);
assert.strictEqual(hoursKeyBack(28030100, 1), 28022923);
// spring (28-03-2027 has no 02:00) and autumn (31-10-2027 has one 02:00 record)
for (const [now, missing] of [[27032905, 27032802], [27110105, null], [27010105, 26123103]])
{
  const hours = [];
  for (let back = 60; back >= 0; back--)
  {
    const key = hoursKeyBack(now, back);
    if (key !== missing && key !== 27032802) hours.push({key: key});
  }
  const days = hoursCostsLayout(hours);
  assert.strictEqual(days.current.key, now);
  assert.strictEqual(days.recent.length, 24);
  assert.strictEqual(days.previous.length, 24);
  days.recent.forEach((e, i) => assert.strictEqual(e.key % 100, days.previous[i].key % 100));
  const all = days.recent.concat(days.previous);
  assert.strictEqual(new Set(all.map((e) => e.key)).size, 48);
  if (missing) assert.strictEqual(all.find((e) => e.key === missing).record, null);
}
"""
subprocess.run(["node", "-e", script], check=True)
print("days costs tests passed")

# every Costs element app.js asks for exists in the page
page = (Path(__file__).resolve().parents[2] / "components/logger_web/web/index.html").read_text()
wanted = set(re.findall(r'"((?:hours|days|months)(?:Graph)?Costs\w+)"', app))
missing = [ident for ident in wanted if 'id="%s"' % ident not in page]
assert len(wanted) >= 12 and not missing, (wanted, missing)
print("costs elements exist")
