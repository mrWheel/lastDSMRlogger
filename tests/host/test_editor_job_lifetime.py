#!/usr/bin/env python3
"""Guard the editor-job lifetime contract from issue #146."""

from __future__ import annotations

import sys
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SOURCE = REPO_ROOT / "components" / "logger_store" / "logger_store.c"


def main() -> None:
  source_path = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_SOURCE
  source = source_path.read_text(encoding="utf-8")
  start = source.find("esp_err_t loggerStoreApplyRingEdits(")
  if start < 0:
    raise AssertionError("loggerStoreApplyRingEdits was not found")
  end = source.find("//-- Resolves the volume companions", start)
  if end < 0:
    raise AssertionError("end of loggerStoreApplyRingEdits was not found")
  body = source[start:end]

  wait = "xSemaphoreTake(done, portMAX_DELAY)"
  wait_index = body.find(wait)
  if wait_index < 0:
    raise AssertionError("editor job must wait without a timeout")
  delete_index = body.find("vSemaphoreDelete(done)", wait_index)
  if delete_index < 0:
    raise AssertionError("editor job semaphore must be deleted only after the answer")
  if "pdMS_TO_TICKS(120000)" in body or "ESP_ERR_TIMEOUT" in body:
    raise AssertionError("editor job must not return while the store task still owns it")

  print("editor job lifetime regression test passed")


if __name__ == "__main__":
  main()
