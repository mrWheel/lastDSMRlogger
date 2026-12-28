#!/usr/bin/env python3
"""The Wi-Fi recovery manager backs off and escalates during an outage (issue #137)."""
import re
import subprocess
import tempfile
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
source = (repo / "main/app_main.c").read_text()


def definition(name):
    match = re.search(r"^static void %s\([^;{]*\)\n\{\n.*?^\}\n" % name, source, re.M | re.S)
    if match is None:
        raise SystemExit("function not found: " + name)
    return match.group(0)


defines = "".join(re.findall(r"^#define WIFI_.*\n", source, re.M))
kinds = re.search(r"^typedef enum\n\{\n  WIFI_MGR_HANDOFF.*?\} wifiManagerEvent;\n", source,
                  re.M | re.S).group(0)
state = re.search(
    r"^static bool managerActive = false;.*?^static volatile bool managerResync = false;\n",
    source, re.M | re.S).group(0)

stubs = r"""
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int esp_err_t;
#define ESP_OK 0
#define LOGGER_LOGW(tag, ...)
#define LOGGER_LOGI(tag, ...)
typedef struct { int unused; } esp_netif_t;
typedef struct { struct { uint32_t addr; } ip; } esp_netif_ip_info_t;
typedef struct { int unused; } wifi_ap_record_t;
typedef struct { uint8_t fixedIpLastOctet; } loggerSettingsConfig;
static int64_t nowMs;
static int connects, restarts;
static int64_t failAt;
static esp_netif_t netif;
static esp_netif_t* esp_netif_get_handle_from_ifkey(const char* key) { (void)key; return &netif; }
static int esp_netif_get_ip_info(esp_netif_t* n, esp_netif_ip_info_t* i) { (void)n; (void)i; return 0; }
static int esp_netif_dhcpc_stop(esp_netif_t* n) { (void)n; return 0; }
static int esp_netif_dhcpc_start(esp_netif_t* n) { (void)n; return 0; }
static int esp_wifi_sta_get_ap_info(wifi_ap_record_t* r) { (void)r; return 1; }
static int esp_wifi_disconnect(void) { return 0; }
static int64_t firstRestartMs;
static int esp_wifi_stop(void)
{
  if (restarts++ == 0) firstRestartMs = nowMs;
  return 0;
}
static int esp_wifi_start(void) { return 0; }
static int64_t lastConnectMs, longestGapMs;
static int esp_wifi_connect(void)
{
  if ((connects > 0) && (nowMs - lastConnectMs > longestGapMs)) longestGapMs = nowMs - lastConnectMs;
  lastConnectMs = nowMs;
  connects++;
  failAt = nowMs + 2500;
  return 0;
}
static uint32_t esp_random(void) { return 0; }
static const char* esp_err_to_name(int e) { (void)e; return ""; }
static void loggerEventsLog(const char* s, const char* f, ...) { (void)s; (void)f; }
static void loggerEventsRecord(const char* s, const char* f, ...) { (void)s; (void)f; }
static void loggerMqttSetNetworkReady(bool ready) { (void)ready; }
static void loggerBoardSetEnabled(bool enabled) { (void)enabled; }
static void requestFixedIpRenewal(void) {}
static void handleStationUp(void) {}
static void applyNetworkIdentity(const loggerSettingsConfig* c, bool a, bool b) { (void)c; (void)a; (void)b; }
static int64_t managerNowMs(void) { return nowMs; }
static const char* tag = "test";
static bool stationHasIp, wifiEverConnected, pendingDisplayOff, pendingFixedIp, pendingHostnameAnnounce;
static uint8_t lastDropReason;
static loggerSettingsConfig activeNetworkConfig;
"""

main = r"""
//-- One hour without an access point. answered: the driver reports each failed
//-- attempt; otherwise only the association deadline ends it.
static int outage(bool answered)
{
  //-- Shortly after boot and before any adapter restart: the throttle must
  //-- not hold back the first escalation.
  nowMs = 1000;
  lastAdapterRestartMs = 0;
  connects = restarts = 0;
  longestGapMs = 0;
  failAt = 0;
  stationHasIp = false;
  stationAssociated = false;
  managerActive = true;
  wifiManagerResetPolicy();
  wifiManagerScheduleReconnect("link lost");

  for (int64_t end = nowMs + 3600000; nowMs < end; nowMs += WIFI_MANAGER_TICK_MS)
  {
    if (answered && (failAt != 0) && (nowMs >= failAt))
    {
      wifiManagerEvent event = {WIFI_MGR_STATION_DOWN, 201};
      failAt = 0;
      wifiManagerProcessEvent(&event);
    }

    wifiManagerTick();
  }

  printf("%s: %d connects, %u failed attempts, %d adapter restarts, longest gap %lld s\n",
         answered ? "answered" : "silent", connects, (unsigned)failedAttempts, restarts,
         (long long)(longestGapMs / 1000));
  return (connects >= 40) && (connects <= 70) && (restarts >= 5) && (restarts <= 6) && (firstRestartMs < 400000) &&
         (longestGapMs <= 80000);
}

int main(void)
{
  int ok = outage(true);
  ok &= outage(false);
  puts(ok ? "wifi reconnect tests passed" : "wifi reconnect tests FAILED");
  return !ok;
}
"""

harness = (
    stubs
    + defines
    + kinds
    + state
    + "".join(
        definition(name)
        for name in (
            "wifiManagerResetPolicy",
            "wifiManagerScheduleReconnect",
            "wifiManagerResync",
            "wifiManagerProcessEvent",
            "wifiManagerTick",
        )
    )
    + main
)

with tempfile.TemporaryDirectory(prefix="lastdsmr-wifi-") as directory:
    out = Path(directory) / "wifi.c"
    out.write_text(harness)
    binary = Path(directory) / "wifi"
    subprocess.run(["cc", "-fsanitize=address,undefined", str(out), "-o", str(binary)], check=True)
    raise SystemExit(subprocess.run([str(binary)]).returncode)
