#!/usr/bin/env python3
"""Guard the web origin/host and MQTT credential rules from issue #143."""

from __future__ import annotations

import sys
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SOURCE = REPO_ROOT / "components" / "logger_web" / "logger_web.c"


def main() -> None:
  source_path = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_SOURCE
  source = source_path.read_text(encoding="utf-8")

  for token in [
    "webRequestAllowed",
    "guardedRequestHandler",
    "webSocketPreHandshake",
    "ws_pre_handshake_cb",
    "brokerChanged",
  ]:
    if token not in source:
      raise AssertionError(f"missing web security mechanism: {token}")

  start = source.find("static const char* applySettingsFromForm")
  if start < 0:
    raise AssertionError("applySettingsFromForm was not found")
  end = source.find("static const char* applySettingsCandidate", start)
  if end < 0:
    end = len(source)
  body = source[start:end]
  for token in [
    "candidate.mqttBroker, carried.mqttBroker",
    "candidate.mqttPort != carried.mqttPort",
    "candidate.mqttPassword[0] = '\\0';",
  ]:
    if token not in body:
      raise AssertionError(f"MQTT credential change guard missing: {token}")

  for config_name in ["sdkconfig", "sdkconfig.defaults"]:
    config = (REPO_ROOT / config_name).read_text(encoding="utf-8")
    if "CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT=y" not in config:
      raise AssertionError(f"{config_name} must enable the WebSocket pre-handshake guard")

  print("web security guard regression test passed")


if __name__ == "__main__":
  main()
