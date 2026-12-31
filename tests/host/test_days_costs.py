#!/usr/bin/env python3
"""Days Costs (issue #197): weekday pairing, missing days, boundaries."""
import re
import subprocess
from pathlib import Path

app = (Path(__file__).resolve().parents[2] / "components/logger_web/web/app.js").read_text()


def js_function(name):
    match = re.search(r"^function %s\(.*?^\}\n" % name, app, re.M | re.S)
    assert match, name
    return match.group(0)


script = js_function("daysKeyBack") + js_function("daysCostsLayout") + """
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
subprocess.run(["node", "-e", script], check=True)
print("days costs tests passed")
