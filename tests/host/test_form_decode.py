#!/usr/bin/env python3
"""The form parser needs no body-sized stack buffer (issue #144)."""
import re
import subprocess
import tempfile
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
source = (repo / "components/logger_web/logger_web.c").read_text()


def extract(pattern):
    match = re.search(pattern, source, re.M | re.S)
    if match is None:
        raise SystemExit("not found: " + pattern)
    return match.group(0)


harness = (
    r"""
#include <assert.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WEB_BODY_MAX (8u * 1024u)
"""
    + extract(r"^static bool hexDigit\(.*?^\}\n")
    + extract(r"^static void urlDecode\(.*?^\}\n")
    + extract(r"^static bool formGet\(.*?^\}\n")
    + r"""
static void expect(const char* body, const char* key, size_t size, const char* value)
{
  char out[64];
  assert(size <= sizeof out);
  assert(formGet(body, key, out, size));
  assert(strcmp(out, value) == 0);
}

int main(void)
{
  expect("a=1&mode=expected%3Agas&z=+x", "mode", 64, "expected:gas");
  expect("z=+x%20", "z", 64, " x ");
  //-- An escape cut off by the separator or the end stays literal.
  expect("a=%4&b=1", "a", 64, "%4");
  expect("a=%&41=1", "a", 64, "%");
  expect("a=%4", "a", 64, "%4");
  expect("a=&b=2", "a", 64, "");
  expect("a=abcdef", "a", 4, "abc");
  char out[8];
  assert(!formGet("aa=1", "a", out, sizeof out));
  puts("form decode tests passed");
  return 0;
}
"""
)

with tempfile.TemporaryDirectory(prefix="lastdsmr-form-") as directory:
    out = Path(directory) / "form.c"
    out.write_text(harness)
    binary = Path(directory) / "form"
    #-- No function of the parser may need a large stack frame. Checked in a
    #-- plain compile: the sanitizers switch this warning off.
    subprocess.run(
        ["cc", "-Wframe-larger-than=1024", "-Werror", "-c", str(out),
         "-o", str(Path(directory) / "form.o")],
        check=True,
    )
    subprocess.run(
        ["cc", "-fsanitize=address,undefined", str(out), "-o", str(binary)], check=True
    )
    subprocess.run([str(binary)], check=True)
