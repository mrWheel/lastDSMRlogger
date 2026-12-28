#!/usr/bin/env python3
"""Web origin/host guard and MQTT credential rules (issue #143)."""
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


#-- A GET without upgrade headers must leave before it can register a client.
handler = extract(r"^static esp_err_t handleWebSocket\([^;]*?\n\{.*?^\}\n")
if not 0 <= handler.find("req->method == HTTP_GET") < handler.find("wsClientAdd(clientFd)"):
    raise AssertionError("a plain GET /ws must be refused before the client is added")

for name in ["sdkconfig", "sdkconfig.defaults"]:
    if "CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT=y" not in (repo / name).read_text():
        raise AssertionError(f"{name} must enable the WebSocket pre-handshake guard")

harness = (
    r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#define LOGGER_HOSTNAME_MAX 33
typedef struct { char mqttBroker[64]; uint16_t mqttPort; char mqttPassword[32]; } loggerSettingsConfig;
"""
    + extract(r"^#define WEB_INI_NO_PASSWORD .*?\n")
    + extract(r"^static bool mqttEndpointChanged\(.*?^\}\n")
    + extract(r"^static void resolveIniPassword\(.*?^\}\n")
    + extract(r"^static bool hostValueMatches\(.*?^\}\n")
    + extract(r"^static bool hostNamesDevice\(.*?^\}\n")
    + r"""
static void expectPassword(const char* broker, uint16_t port, const char* filed,
                           const char* expected)
{
  const loggerSettingsConfig stored = {"mqtt://home", 1883, "secret"};
  loggerSettingsConfig candidate = stored;
  snprintf(candidate.mqttBroker, sizeof candidate.mqttBroker, "%s", broker);
  candidate.mqttPort = port;
  snprintf(candidate.mqttPassword, sizeof candidate.mqttPassword, "%s", filed);
  resolveIniPassword(&stored, &candidate);
  assert(strcmp(candidate.mqttPassword, expected) == 0);
}

int main(void)
{
  expectPassword("mqtt://home", 1883, WEB_INI_NO_PASSWORD, "secret");
  expectPassword("mqtt://evil", 1883, WEB_INI_NO_PASSWORD, "");
  expectPassword("mqtt://home", 1884, WEB_INI_NO_PASSWORD, "");
  expectPassword("mqtt://evil", 1883, "new", "new");
  expectPassword("mqtt://home", 1883, "", "");

  const char* good[] = {"192.168.1.5", "192.168.1.5:80", "http://dsmr", "DSMR.local",
                        "dsmr.local.", "dsmr.lan:80", "http://dsmr.fritz.box",
                        "dsmr.home.arpa"};
  const char* bad[] = {"", "null", "192.168.1.50", "dsmr.evil.com", "dsmr.lan.evil.com",
                       "evil.lan", "dsmrx", "http://evil.com/dsmr.local"};

  for (size_t i = 0; i < sizeof good / sizeof good[0]; i++)
  {
    assert(hostNamesDevice(good[i], "192.168.1.5", "dsmr"));
  }

  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
  {
    assert(!hostNamesDevice(bad[i], "192.168.1.5", "dsmr"));
  }

  //-- Without an address yet, nothing matches an empty one.
  assert(!hostNamesDevice("evil.com", "", "dsmr"));
  puts("web security guard tests passed");
  return 0;
}
"""
)

with tempfile.TemporaryDirectory(prefix="lastdsmr-guard-") as directory:
    out = Path(directory) / "guard.c"
    out.write_text(harness)
    binary = Path(directory) / "guard"
    subprocess.run(
        ["cc", "-fsanitize=address,undefined", str(out), "-o", str(binary)], check=True
    )
    subprocess.run([str(binary)], check=True)
