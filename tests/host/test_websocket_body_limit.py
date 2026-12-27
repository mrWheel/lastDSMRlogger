#!/usr/bin/env python3
"""Guard the WebSocket body-limit contract from issue #144."""

from __future__ import annotations

import sys
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SOURCE = REPO_ROOT / "components" / "logger_web" / "logger_web.c"


def main() -> None:
  source_path = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_SOURCE
  source = source_path.read_text(encoding="utf-8")

  if "#define WEB_CONFIG_BODY_MAX (8u * 1024u)" not in source:
    raise AssertionError("the HTTP configuration body limit must be 8 KiB")
  if "#define WEB_BODY_MAX WEB_CONFIG_BODY_MAX" not in source:
    raise AssertionError("WebSocket commands must use the HTTP body limit")

  start = source.find("if (frame.len >= WEB_BODY_MAX)")
  if start < 0:
    raise AssertionError("oversize WebSocket branch was not found")
  end = source.find("char* body = webAllocateZeroed", start)
  if end < 0:
    raise AssertionError("end of oversize WebSocket branch was not found")
  branch = source[start:end]
  if "shutdown" not in branch or "wsClientRemove" not in branch:
    raise AssertionError("oversize WebSocket frames must close the session")

  print("websocket body-limit regression test passed")


if __name__ == "__main__":
  main()
