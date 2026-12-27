#!/usr/bin/env python3
"""Guard the web-client resilience contract from issue #145."""

from __future__ import annotations

import sys
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SOURCE = REPO_ROOT / "components" / "logger_web" / "logger_web.c"


def main() -> None:
  source_path = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_SOURCE
  source = source_path.read_text(encoding="utf-8")

  required = [
    "config.keep_alive_enable = true;",
    "config.lru_purge_enable = true;",
    "config.recv_wait_timeout = WEB_RECV_WAIT_TIMEOUT_S;",
    "httpd_sess_update_lru_counter",
    "WEB_BODY_DEADLINE_MS",
    "recvBodyWhole",
  ]
  for token in required:
    if token not in source:
      raise AssertionError(f"missing web resilience mechanism: {token}")

  forbidden = [
    "httpd_req_recv(req, body + received",
    "httpd_req_recv(req, buffer + received",
  ]
  for token in forbidden:
    if token in source:
      raise AssertionError(f"body loop still uses an unbounded recv: {token}")

  print("web client resilience regression test passed")


if __name__ == "__main__":
  main()
