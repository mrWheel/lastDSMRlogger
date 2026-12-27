#!/usr/bin/env python3
"""Guard the snapshot/export access-lock contract from issue #147."""

from __future__ import annotations

import sys
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SOURCE = REPO_ROOT / "components" / "logger_store" / "logger_store.c"


def section(source: str, start: str, end: str, label: str) -> str:
  start_index = source.find(start)
  if start_index < 0:
    raise AssertionError(f"{label}: function start not found")
  end_index = source.find(end, start_index)
  if end_index < 0:
    raise AssertionError(f"{label}: function end not found")
  return source[start_index:end_index]


def require_order(body: str, first: str, second: str, label: str) -> None:
  first_index = body.find(first)
  second_index = body.find(second)
  if first_index < 0 or second_index < 0 or first_index > second_index:
    raise AssertionError(f"{label}: expected {first!r} before {second!r}")


def main() -> None:
  source_path = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_SOURCE
  source = source_path.read_text(encoding="utf-8")

  snapshot = section(
    source,
    "static bool storeSnapshot(uint64_t* outTimeStamp)",
    "//-- Commits the staged records",
    "storeSnapshot",
  )
  require_order(snapshot, "storeTakeAccess", "loggerStoreUpsertOpenRow", "storeSnapshot")
  require_order(snapshot, "loggerStoreUpsertOpenRow", "storeReleaseAccess", "storeSnapshot")

  export_task = section(
    source,
    "static void exportRingTask(void* argument)",
    "//-- Shared task dance",
    "exportRingTask",
  )
  require_order(export_task, "storeTakeAccess", "exportRingFile", "exportRingTask")
  require_order(export_task, "exportRingFile", "storeReleaseAccess", "exportRingTask")

  editor_snapshot = section(
    source,
    "esp_err_t loggerStoreEditorSnapshot(",
    "//-- The Save transaction",
    "loggerStoreEditorSnapshot",
  )
  require_order(
    editor_snapshot,
    "storeTakeAccess",
    "editorWalkRing",
    "loggerStoreEditorSnapshot",
  )
  require_order(
    editor_snapshot,
    "editorWalkRing",
    "storeReleaseAccess",
    "loggerStoreEditorSnapshot",
  )

  print("snapshot/export access-lock regression tests passed")


if __name__ == "__main__":
  main()
