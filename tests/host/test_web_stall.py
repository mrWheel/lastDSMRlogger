#!/usr/bin/env python3
"""A trickling client cannot hold the server task (issue #145)."""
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


if "config.open_fn = webOpenFn;" not in source:
    raise AssertionError("the receive override is not installed")

harness = (
    r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
typedef void* httpd_handle_t;
#define HTTPD_SOCK_ERR_FAIL -1
#define HTTPD_SOCK_ERR_INVALID -2
#define HTTPD_SOCK_ERR_TIMEOUT -3
#define SHUT_RDWR 2
static uint64_t now = 100000u;
static uint32_t recvTakesMs;
static int shutdowns;
static uint64_t webNowMs(void) { return now; }
static int recv(int fd, void* buffer, size_t size, int flags)
{
  (void)fd, (void)buffer, (void)size, (void)flags;
  now += recvTakesMs;
  return 1;
}
static int shutdown(int fd, int how)
{
  (void)fd, (void)how;
  shutdowns++;
  return 0;
}
"""
    + extract(r"^#define WEB_STALL_BUDGET_MS .*?\n")
    + extract(r"^#define WEB_STALL_GAP_MS .*?\n")
    + extract(r"^typedef struct\n\{\n  uint64_t lastReadEndMs;.*?^\} webStall;\n")
    + extract(r"^static webStall webStalls.*?\n")
    + extract(r"^static int webRecv\(.*?^\}\n")
    + r"""
//-- Reads until the socket is cut off; returns the time the server waited.
static uint64_t trickle(uint32_t perByteMs, uint32_t pauseMs, int bytes)
{
  char byte;
  uint64_t waited = 0u;
  recvTakesMs = perByteMs;
  now += 60000u;

  for (int index = 0; index < bytes; index++)
  {
    uint64_t before = now;

    if (webRecv(NULL, 5, &byte, 1u, 0) < 0)
    {
      break;
    }

    waited += now - before;
    now += pauseMs;
  }

  return waited;
}

int main(void)
{
  //-- A drip inside one request is cut off after the budget.
  assert(trickle(4000u, 0u, 1000000) <= 12000u);
  assert(shutdowns == 1);
  assert(trickle(100u, 0u, 1000000) == 10000u);
  assert(shutdowns == 2);
  //-- A long-lived WebSocket with separate messages is never cut off.
  assert(trickle(200u, 1000u, 1000) == 200000u);
  assert(shutdowns == 2);
  puts("web stall tests passed");
  return 0;
}
"""
)

with tempfile.TemporaryDirectory(prefix="lastdsmr-stall-") as directory:
    out = Path(directory) / "stall.c"
    out.write_text(harness)
    binary = Path(directory) / "stall"
    subprocess.run(["cc", str(out), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
