//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: app_main.c - application entry
//-- Date: 2026-12-12 · Build: 31
//--
//-- Boot order: NVS comes up first and the stored settings are read, because
//-- the stored display mode decides whether the board stays up ("No Display"
//-- is brought up for a reliable boot and torn down once the station has
//-- joined); then the
//-- board debug lines (when enabled). The logger always boots completely
//-- first — Wi-Fi task, ready line, SPA — and the P1 receiver only starts
//-- afterwards, on a small task of its own: with no meter on the P1 port
//-- (a floating RX line) booting must never wait on the port, reception
//-- simply begins as soon as the task gets its turn and then continues
//-- while Wi-Fi is disconnected. The Wi-Fi provisioner runs in its
//-- own task because its start path blocks while it retries saved credentials;
//-- the SPA server, the telnet console, the SMB share and the OTA upload
//-- listener start after the first successful connection because the captive
//-- portal owns port 80 during provisioning and the OTA component needs a
//-- station address.
//--
//-- The Wi-Fi task also owns runtime link recovery (recoveryWiFi.md): a
//-- connection manager keeps the live association and IP picture, retries a
//-- dropped station with backoff and jitter, watches separate association and
//-- IP deadlines, escalates with a rate-limited adapter restart and brings
//-- every network service back through the regular startup path when the
//-- address is granted again. Keeping the link up is a first-class goal: the
//-- station is the route to the SPA, the console, the SMB share and MQTT.
//-- ==========================================================================

//-- never remove or change in this line,
//-- it indicates the program version (the part "x.y.z" can and will change)
static const char* PROG_VERSION = "v1.5.4";

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "dsmr_parser.h"
#include "logger_board.h"
#include "logger_contract.h"
#include "logger_control.h"
#include "logger_coredump.h"
#include "logger_events.h"
#include "logger_mqtt.h"
#include "logger_pricing.h"
#include "logger_receiver.h"
#include "logger_settings.h"
#include "logger_store.h"
#include "logger_tariffs.h"
#include "logger_telnet.h"
#include "logger_web.h"
#include "mdns.h"
#include "nvs_flash.h"
#include "ota_upload.h"
#include "smb_server.h"
#include "wifi_provisioner.h"

static const char* tag = "appMain";

//-- The provisioner's start path blocks while it retries saved credentials,
//-- so it runs in a task of its own and never delays P1 reception.
#define WIFI_TASK_STACK_BYTES 6144
#define WIFI_TASK_PRIORITY 4

//-- The recovery manager wakes on queued link signals and on this tick:
//-- short enough to keep the retry timing honest, long enough to idle.
#define WIFI_MANAGER_TICK_MS 500

//-- Association and IP assignment get separate deadlines so the log names
//-- the phase in which an attempt stalled (recoveryWiFi.md section 6).
#define WIFI_ASSOC_DEADLINE_MS 15000
#define WIFI_IP_DEADLINE_MS 15000

//-- Reconnect backoff: a short first delay, doubled after every failed
//-- attempt up to the cap, plus jitter so several devices that lost the
//-- same AP do not come back in lockstep. The policy resets as soon as the
//-- station has a usable address again.
#define WIFI_RETRY_BASE_MS 2000
#define WIFI_RETRY_MAX_MS 60000
#define WIFI_RETRY_JITTER_FRACTION 4

//-- Escalation for attempts that keep failing while the retry policy itself
//-- runs healthy: one adapter restart per throttle window, through the
//-- manager, always logged (recoveryWiFi.md section 6).
#define WIFI_ADAPTER_RESTART_AFTER_ATTEMPTS 8
#define WIFI_ADAPTER_RESTART_THROTTLE_MS 600000

//-- Safety net behind the events: every window the manager compares its
//-- picture with the driver and netif, so a lost signal cannot stall
//-- recovery for longer than this.
#define WIFI_RECONCILE_MS 30000

//-- The captive portal access point of the first-boot setup: one name per
//-- device, built from the last three bytes of the factory MAC (issue #39)
//-- — dsmr-BBCCDD-Setup for MAC 80:25:AA:BB:CC:DD, 17 characters well
//-- inside the 32-byte SSID limit, so two loggers in setup range show two
//-- different access points. wifiBuildPortalApSsid() fills it once per boot
//-- before the provisioner starts; the status reporters read it through
//-- wifiManagerPortalApSsid().
#define WIFI_PROV_AP_SSID_MAX 24
static char wifiPortalApSsid[WIFI_PROV_AP_SSID_MAX];

//-- After a completed portal setup the device restarts into the regular
//-- boot path: the staged ring records reach storage first (bounded), then
//-- a short pause lets the operator read the joined SSID and IP on the
//-- panel before the reboot tears the screen down.
#define WIFI_PORTAL_RESTART_SYNC_MS 10000
#define WIFI_PORTAL_RESTART_PAUSE_MS 5000

static volatile bool wifiEverConnected = false;

//-- True from the moment the captive portal opens until the station joins
//-- through it: the join that follows a portal setup ends in a restart so
//-- the device comes up the way every boot does (issue #16).
static volatile bool wifiPortalUsed = false;

//-- The 802.11 reason code of the most recent station drop, for the telnet
//-- `wifi show` command (issue #47): the recovery manager stores it when
//-- the station comes down and clears it when the station associates again.
//-- 0 means no drop is recorded.
static volatile uint8_t lastDropReason = 0;

//-- Set when the stored display mode is "No Display": the panel comes up
//-- for a reliable boot and the tear-down follows the first join (see
//-- wifiTask and app_main).
static volatile bool pendingDisplayOff = false;

//-- --------------------------------------------------------------------------
//-- Network identity and MQTT (settings fields outside the receive path)
//-- --------------------------------------------------------------------------

//-- Hostname announced to DHCP and mDNS when the settings carry none.
#define LOGGER_HOSTNAME_DEFAULT "dsmrlogger"

//-- The configuration last saved (or loaded at boot), kept here because the
//-- network services re-apply it after every station reconnect. All-zero
//-- (no stored settings yet) simply means: default hostname, DHCP.
static loggerSettingsConfig activeNetworkConfig;

//-- True while the station address is the fixed one from the settings.
static volatile bool fixedIpApplied = false;

//-- True when a fixed-mode session must obtain a fresh lease before the
//-- requested last octet is pinned again. The network part comes from that
//-- lease, so retaining an old static address across a reconnect is not enough.
static volatile bool fixedIpRenewLease = false;

//-- Lease work requested by a settings save, performed later by the Wi-Fi
//-- task. Re-announcing the hostname or moving the address briefly leaves
//-- the station interface and aborts every open TCP connection on it, so it
//-- must not run inside the save handler: the save could never send its own
//-- reply (the browser would see a reset while the save did succeed).
static volatile bool pendingFixedIp = false;
static volatile bool pendingHostnameAnnounce = false;

//-- Live link state from the recovery manager. The provisioner's
//-- wifi_prov_is_connected() latches its very first success and cannot
//-- report a runtime outage (recoveryWiFi.md section 2), so every "is the
//-- station usable" question in this file answers from here instead.
static volatile bool stationHasIp = false;

//-- True once the mDNS responder is up (one init per boot; the retry path
//-- lives in announceMdns).
static bool mdnsStarted = false;

//-- mDNS: announces the stored hostname so the SPA is reachable as
//-- http://<hostname>.local whatever the DHCP lease currently is, plus an
//-- _http._tcp service so browsers and service browsers find the logger on
//-- the local network without any address knowledge. The responder is
//-- inited once and the hostname is re-set on every application, so a save
//-- that renames the device moves the .local name along with the DHCP
//-- announcement. A failure (typically esp_netif not up yet before the
//-- first join) is not fatal: the next application — at the station join or
//-- on the next save — tries again.
static void announceMdns(const char* hostname)
{
  if (!mdnsStarted)
  {
    esp_err_t result = mdns_init();

    if (result != ESP_OK)
    {
      LOGGER_LOGW(tag, "mDNS could not start yet: %s (retrying at the next application)",
                  esp_err_to_name(result));
      return;
    }

    mdnsStarted = true;
  }

  //-- The hostname must be set before a service is added: the responder
  //-- refuses a service while the server still has no hostname, and the
  //-- service records the host name it was created under — so a rename
  //-- re-creates the service instead of leaving it pointing at the old name.
  mdns_hostname_set(hostname);
  mdns_instance_name_set("lastDSMRlogger");
  mdns_service_remove_all();

  esp_err_t serviceResult = mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);

  if (serviceResult != ESP_OK)
  {
    LOGGER_LOGW(tag, "mDNS _http._tcp service could not be added: %s",
                esp_err_to_name(serviceResult));
  }

  //-- The OTA upload listener is announced next to it (see startOtaUpload):
  //-- service browsers find the update port without any address knowledge,
  //-- and a rename moves this record along with the rest because the
  //-- responder stays owned here alone.
  esp_err_t otaServiceResult =
      mdns_service_add(NULL, "_esp-ota", "_tcp", CONFIG_OTA_UPLOAD_PORT, NULL, 0);

  if (otaServiceResult != ESP_OK)
  {
    LOGGER_LOGW(tag, "mDNS _esp-ota._tcp service could not be added: %s",
                esp_err_to_name(otaServiceResult));
  }
}

//-- Applies the stored hostname and fixed IP to the station interface. Safe
//-- before the join (only the hostname is stored then); after the join a
//-- changed hostname is re-announced through a DHCP re-request and the fixed
//-- IP replaces the granted address (the network part comes from the lease).
static void applyNetworkIdentity(const loggerSettingsConfig* config, bool connected,
                                 bool deferLeaseWork)
{
  esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

  if (station == NULL)
  {
    return;
  }

  const char* wanted = (config->hostname[0] != '\0') ? config->hostname : LOGGER_HOSTNAME_DEFAULT;
  const char* current = NULL;

  if ((esp_netif_get_hostname(station, &current) != ESP_OK) || (current == NULL))
  {
    current = "";
  }

  bool hostnameChanged = (strcmp(current, wanted) != 0);

  if (hostnameChanged && (esp_netif_set_hostname(station, wanted) != ESP_OK))
  {
    LOGGER_LOGW(tag, "hostname '%s' could not be set", wanted);
  }

  //-- The very same name travels over mDNS (see announceMdns): the lease
  //-- address may come and go with the router, the .local name must not.
  announceMdns(wanted);

  if (config->fixedIpLastOctet == 0u)
  {
    fixedIpRenewLease = false;
  }

  if (!connected)
  {
    return;
  }

  esp_netif_ip_info_t ipInfo;

  if (config->fixedIpLastOctet != 0u)
  {
    if (esp_netif_get_ip_info(station, &ipInfo) != ESP_OK)
    {
      return;
    }

    uint8_t* octets = (uint8_t*)&ipInfo.ip.addr;
    esp_netif_dhcp_status_t dhcpStatus = ESP_NETIF_DHCP_INIT;
    esp_err_t statusResult = esp_netif_dhcpc_get_status(station, &dhcpStatus);
    bool completeLease =
        (ipInfo.ip.addr != 0) && (ipInfo.netmask.addr != 0) && (ipInfo.gw.addr != 0);

    //-- A fixed-mode reconnect starts with a fresh DHCP lease. A static GOT_IP
    //-- carries the old address and must not be mistaken for that lease.
    if (fixedIpRenewLease)
    {
      if (deferLeaseWork)
      {
        pendingFixedIp = true;
        return;
      }

      if ((statusResult == ESP_OK) && (dhcpStatus == ESP_NETIF_DHCP_STARTED) && completeLease)
      {
        fixedIpRenewLease = false;
      }
      else
      {
        esp_err_t startResult = esp_netif_dhcpc_start(station);

        if ((startResult != ESP_OK) && (startResult != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED))
        {
          LOGGER_LOGW(tag, "DHCP client could not be re-armed for fixed IP: %s",
                      esp_err_to_name(startResult));
        }

        fixedIpApplied = false;
        return;
      }
    }

    bool alreadyFixed = (statusResult == ESP_OK) && (dhcpStatus == ESP_NETIF_DHCP_STOPPED) &&
                        completeLease && (octets[3] == config->fixedIpLastOctet);

    //-- A matching last octet is not enough while DHCP is still running: the
    //-- next lease or reconnect could replace the address again. Only an
    //-- already stopped DHCP client with the requested address is idempotent.
    if (!alreadyFixed)
    {
      if (deferLeaseWork)
      {
        pendingFixedIp = true;
        return;
      }

      if (!completeLease)
      {
        LOGGER_LOGW(tag, "fixed IP waits for a complete DHCP lease");
        return;
      }

      octets[3] = config->fixedIpLastOctet;
      esp_err_t stopResult = esp_netif_dhcpc_stop(station);

      if ((stopResult != ESP_OK) && (stopResult != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED))
      {
        LOGGER_LOGW(tag, "DHCP client could not be stopped for fixed IP: %s",
                    esp_err_to_name(stopResult));
        return;
      }

      if (esp_netif_set_ip_info(station, &ipInfo) == ESP_OK)
      {
        fixedIpApplied = true;
        fixedIpRenewLease = false;
        LOGGER_LOGI(tag, "station fixed to " IPSTR " (DHCP released)", IP2STR(&ipInfo.ip));

        //-- esp_netif_set_ip_info() can emit GOT_IP before the mDNS responder
        //-- has announced the new address. Re-create the records now so OTA,
        //-- telnet and SMB clients resolve the fixed address, not the lease.
        announceMdns(wanted);
      }
      else
      {
        LOGGER_LOGW(tag, "fixed IP could not be set, staying on DHCP");
        esp_netif_dhcpc_start(station);
        fixedIpApplied = false;
      }
    }
    else
    {
      fixedIpApplied = true;
    }
  }
  else if (fixedIpApplied)
  {
    if (deferLeaseWork)
    {
      pendingFixedIp = true;
      return;
    }

    esp_err_t startResult = esp_netif_dhcpc_start(station);

    if ((startResult == ESP_OK) || (startResult == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED))
    {
      fixedIpApplied = false;
      fixedIpRenewLease = false;
      LOGGER_LOGI(tag, "fixed IP withdrawn, the station is on DHCP again");
      announceMdns(wanted);
    }
    else
    {
      LOGGER_LOGW(tag, "DHCP client could not be restarted after fixed IP: %s",
                  esp_err_to_name(startResult));
    }
  }
  else if (hostnameChanged)
  {
    //-- The lease stands but the name is new: re-request so the router
    //-- records the station under its new hostname.
    if (deferLeaseWork)
    {
      pendingHostnameAnnounce = true;
      return;
    }

    esp_netif_dhcpc_stop(station);
    esp_netif_dhcpc_start(station);
  }
}

//-- Return a fixed-mode session to DHCP before the next association. The
//-- next lease supplies a current network part; the requested last octet is
//-- pinned again only after that lease arrives.
static void requestFixedIpRenewal(void)
{
  if (activeNetworkConfig.fixedIpLastOctet == 0u)
  {
    fixedIpRenewLease = false;
  }

  if ((activeNetworkConfig.fixedIpLastOctet == 0u) && !fixedIpApplied)
  {
    return;
  }

  if (activeNetworkConfig.fixedIpLastOctet != 0u)
  {
    fixedIpRenewLease = true;
  }

  esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

  if (station == NULL)
  {
    return;
  }

  esp_netif_dhcp_status_t dhcpStatus = ESP_NETIF_DHCP_INIT;
  esp_err_t statusResult = esp_netif_dhcpc_get_status(station, &dhcpStatus);

  if ((statusResult == ESP_OK) && (dhcpStatus == ESP_NETIF_DHCP_STARTED))
  {
    fixedIpApplied = false;
    return;
  }

  esp_err_t startResult = esp_netif_dhcpc_start(station);

  if ((startResult == ESP_OK) || (startResult == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED))
  {
    fixedIpApplied = false;
    LOGGER_LOGI(tag, "fixed IP session released for a fresh DHCP lease");
  }
  else
  {
    LOGGER_LOGW(tag, "DHCP client could not be re-armed during recovery: %s",
                esp_err_to_name(startResult));
  }
}

//-- Services are armed only after the address and the selected address mode
//-- agree. In particular, a fixed-to-DHCP withdrawal waits for the new lease
//-- instead of starting listeners while lwIP is resetting the interface.
static bool stationAddressReady(void)
{
  esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  esp_netif_ip_info_t ipInfo;

  if ((station == NULL) || (esp_netif_get_ip_info(station, &ipInfo) != ESP_OK) ||
      (ipInfo.ip.addr == 0))
  {
    return false;
  }

  if (activeNetworkConfig.fixedIpLastOctet != 0u)
  {
    if (fixedIpRenewLease)
    {
      return false;
    }

    esp_netif_dhcp_status_t dhcpStatus = ESP_NETIF_DHCP_INIT;
    esp_err_t statusResult = esp_netif_dhcpc_get_status(station, &dhcpStatus);
    uint8_t* octets = (uint8_t*)&ipInfo.ip.addr;

    return (statusResult == ESP_OK) && (dhcpStatus == ESP_NETIF_DHCP_STOPPED) &&
           (ipInfo.netmask.addr != 0) && (ipInfo.gw.addr != 0) &&
           (octets[3] == activeNetworkConfig.fixedIpLastOctet);
  }

  return !fixedIpApplied;
}

//-- Notification from the settings view: the complete configuration was
//-- applied and persisted, so the network services adopt it right away.
static void onSettingsSaved(const loggerSettingsConfig* config)
{
  activeNetworkConfig = *config;

  //-- A save that re-enables the display cancels a still-pending deferred
  //-- "No Display" boot tear-down: the operator explicitly wants the panel
  //-- up now, so the Wi-Fi task must not switch it off again afterwards.
  if (config->displayEnabled)
  {
    pendingDisplayOff = false;
  }

  //-- The lease work is deferred to the Wi-Fi task: it would abort this
  //-- very save's own reply along with every other open connection.
  applyNetworkIdentity(&activeNetworkConfig, stationHasIp, true);
  loggerMqttApplyConfig(config);
  loggerCoredumpSetSaveDump(config->saveCoredump);
}

//-- Wall clock: SNTP sets the system clock once the station has joined. The
//-- European time zone with the EU daylight-saving rules lets the SPA header
//-- show the local date and time the way the user reads it.
#define LOGGER_TIMEZONE "CET-1CEST,M3.5.0/2,M10.5.0/3"
#define SNTP_SERVER "pool.ntp.org"

static volatile bool sntpStarted = false;

static void onSntpSynced(struct timeval* tv)
{
  (void)tv;
  LOGGER_LOGI(tag, "clock synchronised via %s", SNTP_SERVER);
}

//-- Keeps an existing boot-log line on the panel while also handing its text
//-- to the persistent serious-event ring. The panel keeps its established
//-- wrapping; the ring stores the subsystem and reason as separate fields.
static void logBootEvent(const char* subsystem, const char* line)
{
  loggerBoardBootLog(line);
  loggerEventsRecord(subsystem, line);
}

//-- The SMB share exposes the meter store's mounted LittleFS volume to the
//-- local network through mrwheel's smb_server component. The share is
//-- read/write and guest-accessible: a visitor can inspect, copy, replace,
//-- upload and delete files. The ring files the store keeps open stay
//-- protected by their own lock: esp_littlefs refuses to unlink a path whose
//-- file descriptor the firmware still holds, so the live records cannot be
//-- corrupted while the logger runs.
static void startSmbShare(void)
{
  if (smb_server_is_running())
  {
    //-- A repeated station reconnect reports another connect: one share per
    //-- boot is enough.
    return;
  }

  const char* mountPoint = loggerStoreMountPoint();

  if (mountPoint == NULL)
  {
    LOGGER_LOGW(tag, "storage volume not mounted, the SMB share stays off");
    return;
  }

  smb_server_config_t config = SMB_SERVER_DEFAULT_CONFIG();
  config.share_name = "DSMRLOGGER";
  config.mount_point = mountPoint;
  config.read_only = false;

  esp_err_t result = smb_server_start(&config);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "SMB share could not start: %s", esp_err_to_name(result));
    return;
  }

  LOGGER_LOGI(tag, "SMB share '%s' open on port %u (read/write, guest access)", config.share_name,
              (unsigned)config.port);
  logBootEvent("smb", "smb share up");
}

//-- Direct firmware upload from the local network through mrwheel's
//-- ota_upload component: the host pushes the built image over TCP (the
//-- idf.py ota host tool), the component validates it with the ESP-IDF OTA
//-- APIs, writes the inactive slot of the partition table and reboots into
//-- it. The custom table carries two 3 MiB app slots against the current
//-- ~1.6 MiB image, so an update always lands with ample headroom. The
//-- listener opens with the station address like every other network
//-- service; the component's own mDNS advertisement stays off because this
//-- file owns the single responder (see announceMdns).
#define OTA_PREPARE_SYNC_TIMEOUT_MS 10000u

//-- Runs in the OTA task before the inactive slot is written. The upload
//-- ends in an immediate reboot, so the staged period records reach the
//-- volume first — bounded like the telnet `restart` command, and a store
//-- that cannot commit in time never aborts the update.
static esp_err_t prepareForOtaUpload(void* ctx)
{
  (void)ctx;

  if (!loggerStoreRequestSyncAndWait(OTA_PREPARE_SYNC_TIMEOUT_MS))
  {
    LOGGER_LOGW(tag, "meter store did not synchronise within the OTA bound, continuing");
  }

  loggerEventsLog("system", "restart (OTA upload)");

  if (!loggerEventsFlushAndWait(2000u))
  {
    LOGGER_LOGW(tag, "event log did not flush before the OTA restart");
  }

  return ESP_OK;
}

static void startOtaUpload(void)
{
  if (ota_upload_is_running())
  {
    //-- A repeated station reconnect reports another connect: one listener
    //-- per boot is enough.
    return;
  }

  const char* hostname = (activeNetworkConfig.hostname[0] != '\0') ? activeNetworkConfig.hostname
                                                                   : LOGGER_HOSTNAME_DEFAULT;

  ota_upload_config_t config = OTA_UPLOAD_CONFIG_DEFAULT();
  config.hostname = hostname;
  config.enable_mdns = false;
  config.prepare_cb = prepareForOtaUpload;

  esp_err_t result = ota_upload_start(&config);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "OTA upload could not start: %s", esp_err_to_name(result));
    return;
  }

  LOGGER_LOGI(tag, "OTA upload ready on TCP port %u (idf.py ota --host %s.local)",
              (unsigned)config.port, hostname);
  logBootEvent("ota", "ota listener up");
}

//-- ==========================================================================
//-- Wi-Fi recovery manager (recoveryWiFi.md)
//--
//-- One owner of the station's desired state: the Wi-Fi task. The persistent
//-- event callbacks only copy signals into the queue; the task serialises
//-- reconnects, deadlines, escalation and the (re)start of every dependent
//-- service. The provisioner keeps its own retry handlers scoped to the
//-- initial attempts: runtime recovery stays disabled until its on_connected
//-- callback posts the handoff signal, and the manager takes the live link
//-- picture over from there. Recovery reuses the regular service startup
//-- path (handleStationUp), and every service keeps its own started guard,
//-- so a duplicated signal can never build a second session or listener.
//-- ==========================================================================

typedef enum
{
  WIFI_MGR_HANDOFF,      //-- the provisioner finished: the manager takes over
  WIFI_MGR_STATION_UP,   //-- WIFI_EVENT_STA_CONNECTED (associated, IP pending)
  WIFI_MGR_STATION_DOWN, //-- WIFI_EVENT_STA_DISCONNECTED (reason copied)
  WIFI_MGR_IP_GRANTED,   //-- IP_EVENT_STA_GOT_IP on the station interface
  WIFI_MGR_IP_LOST       //-- IP_EVENT_STA_LOST_IP on the station interface
} wifiManagerEventKind;

typedef struct
{
  wifiManagerEventKind kind;
  uint8_t reason; //-- 802.11 status code of a disconnect, 0 otherwise
} wifiManagerEvent;

#define WIFI_MANAGER_QUEUE_LEN 16

static QueueHandle_t wifiManagerQueue = NULL;

//-- The link picture, written by the Wi-Fi task only; stationHasIp also
//-- answers the live-status questions of the other tasks.
static bool managerActive = false;
static bool stationAssociated = false;
static bool servicesUp = false;

//-- True while a runtime Wi-Fi outage is open: set on the first station
//-- drop after the handoff and cleared when the address returns, so the
//-- loss and the recovery are each logged once per outage (issue #104).
static bool wifiOutagePending = false;

//-- Attempt bookkeeping for the current outage, owned by the Wi-Fi task.
static bool reconnectDue = false;
static int64_t reconnectAtMs = 0;
static uint32_t retryDelayMs = WIFI_RETRY_BASE_MS;
static bool connectRequested = false;
static int64_t connectRequestedAtMs = 0;
static int64_t ipDeadlineMs = 0;
static bool dhcpRetried = false;
static uint32_t failedAttempts = 0;
static int64_t lastAdapterRestartMs = 0;
static int64_t lastReconcileMs = 0;
static volatile bool managerResync = false;

static int64_t managerNowMs(void)
{
  return esp_timer_get_time() / 1000;
}

static void postWifiManagerEvent(wifiManagerEventKind kind, uint8_t reason)
{
  if (wifiManagerQueue == NULL)
  {
    return;
  }

  wifiManagerEvent event;
  event.kind = kind;
  event.reason = reason;

  if (xQueueSend(wifiManagerQueue, &event, 0) != pdTRUE)
  {
    //-- Never block the event task: a dropped signal is covered by the
    //-- manager reconciling with the live driver state (section 5.1).
    managerResync = true;
  }
}

//-- Short callbacks: copy each signal with its reason and get out (section
//-- 5.1). Every decision is taken later, in the manager task.
static void wifiManagerEventHandler(void* arg, esp_event_base_t base, int32_t id, void* data)
{
  (void)arg;

  if ((base == WIFI_EVENT) && (id == WIFI_EVENT_STA_DISCONNECTED))
  {
    wifi_event_sta_disconnected_t* event = (wifi_event_sta_disconnected_t*)data;
    postWifiManagerEvent(WIFI_MGR_STATION_DOWN, (event != NULL) ? event->reason : 0);
  }
  else if ((base == WIFI_EVENT) && (id == WIFI_EVENT_STA_CONNECTED))
  {
    postWifiManagerEvent(WIFI_MGR_STATION_UP, 0);
  }
  else if ((base == IP_EVENT) && (id == IP_EVENT_STA_GOT_IP))
  {
    ip_event_got_ip_t* event = (ip_event_got_ip_t*)data;
    esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

    //-- Only the station interface drives this manager (section 4).
    if ((event != NULL) && (station != NULL) && (event->esp_netif == station))
    {
      postWifiManagerEvent(WIFI_MGR_IP_GRANTED, 0);
    }
  }
  else if ((base == IP_EVENT) && (id == IP_EVENT_STA_LOST_IP))
  {
    postWifiManagerEvent(WIFI_MGR_IP_LOST, 0);
  }
}

static void wifiManagerResetPolicy(void)
{
  failedAttempts = 0;
  retryDelayMs = WIFI_RETRY_BASE_MS;
  reconnectDue = false;
  connectRequested = false;
  ipDeadlineMs = 0;
  dhcpRetried = false;
}

//-- Arms every network-dependent service for the current session. The first
//-- join and every recovery enter through this same regular startup path
//-- (section 5.3) and the started guards inside SNTP, web, telnet, SMB, the
//-- OTA upload listener and the MQTT gate make repeated calls harmless
//-- (section 4: idempotent).
static void handleStationUp(void)
{
  //-- Reapply the identity on every address event, including the event
  //-- generated by esp_netif_set_ip_info(). The fixed-IP path is idempotent,
  //-- so this cannot recurse; it also refreshes mDNS after a lease change.
  applyNetworkIdentity(&activeNetworkConfig, true, false);

  if (servicesUp)
  {
    //-- A duplicated address signal (re-granted lease, or the periodic
    //-- reconciliation meeting the join event) must not stack a second
    //-- anything: the first arm of this session stands.
    return;
  }

  if (!stationAddressReady())
  {
    stationHasIp = false;
    ipDeadlineMs = managerNowMs() + WIFI_IP_DEADLINE_MS;
    dhcpRetried = false;
    loggerMqttSetNetworkReady(false);
    LOGGER_LOGW(tag, "network services wait for a usable station address");
    return;
  }

  servicesUp = true;

  //-- One start per boot is enough: the SNTP service keeps refreshing the
  //-- system time on its own once it runs.
  if (!sntpStarted)
  {
    sntpStarted = true;
    esp_sntp_config_t sntpConfig = ESP_NETIF_SNTP_DEFAULT_CONFIG(SNTP_SERVER);
    sntpConfig.sync_cb = onSntpSynced;

    if (esp_netif_sntp_init(&sntpConfig) != ESP_OK)
    {
      LOGGER_LOGW(tag, "SNTP could not start: the header clock stays unavailable");
    }
  }

  wifi_config_t stationConfig;
  memset(&stationConfig, 0, sizeof stationConfig);
  const char* ssid = "?";

  if (esp_wifi_get_config(WIFI_IF_STA, &stationConfig) == ESP_OK)
  {
    ssid = (const char*)stationConfig.sta.ssid;
  }

  esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  esp_netif_ip_info_t ipInfo;
  char ip[16] = "?";

  memset(&ipInfo, 0, sizeof ipInfo);

  if ((station != NULL) && (esp_netif_get_ip_info(station, &ipInfo) == ESP_OK))
  {
    snprintf(ip, sizeof ip, IPSTR, IP2STR(&ipInfo.ip));
  }

  loggerBoardWifiConnected(ssid, ip);
  LOGGER_LOGI(tag, "station joined '%s' with IP %s, SPA reachable there", ssid, ip);

  //-- The identity was applied before the address was read above, so the
  //-- panel and log name the fixed address and every service starts there.

  //-- LWIP is up with the join: this is the moment the MQTT client may
  //-- resolve its broker, so publication is released here (it stays off
  //-- while the station is down). On a recovery this is the re-arm the old
  //-- code missed: publication must travel again after the outage.
  loggerMqttSetNetworkReady(true);
  logBootEvent("mqtt", "mqtt network ready");

  //-- The captive portal released port 80 when it stopped: serve the SPA and
  //-- open the telnet console. Each channel arbitrates its own clients: one
  //-- browser page and one telnet session may be active at the same time.
  loggerWebStart();
  logBootEvent("web", "web server up");

  esp_err_t telnetStarted = loggerTelnetStart();

  if (telnetStarted != ESP_OK)
  {
    LOGGER_LOGE(tag, "telnet console could not start: %s", esp_err_to_name(telnetStarted));
    logBootEvent("telnet", "telnet failed");
  }
  else
  {
    LOGGER_LOGI(tag, "telnet console open on port 23");
    logBootEvent("telnet", "telnet console up");
  }

  startSmbShare();

  //-- The component needs a station address before it can listen (and the
  //-- host tool needs a resolved name), so the OTA listener opens here.
  startOtaUpload();

  //-- The join came through the captive portal: the credentials are stored
  //-- and the station has an address, so restart into the regular boot
  //-- path — the operator gets the full boot log and a device that comes
  //-- up the way every boot does instead of a portal session that just
  //-- quietly carries on (issue #16). The staged ring records reach
  //-- storage first, then a short pause lets the joined SSID and IP be
  //-- read on the panel before the reboot tears the screen down.
  if (wifiPortalUsed)
  {
    wifiPortalUsed = false;

    LOGGER_LOGW(tag, "portal setup complete: restarting into the stored credentials");
    logBootEvent("system", "setup done, restarting");

    if (loggerStoreRequestSyncAndWait(WIFI_PORTAL_RESTART_SYNC_MS))
    {
      LOGGER_LOGI(tag, "ring files synchronised before the portal restart");
    }

    //-- The restart event is queued before the reboot; give the single event
    //-- writer a bounded chance to commit it as well.
    if (!loggerEventsFlushAndWait(2000u))
    {
      LOGGER_LOGW(tag, "event log did not flush before the portal restart");
    }

    vTaskDelay(pdMS_TO_TICKS(WIFI_PORTAL_RESTART_PAUSE_MS));
    esp_restart();
  }
}

//-- One reconnect slot per outage: the next attempt gets a due time, the
//-- backoff doubles for the failure after this one and the phase timers
//-- start over (sections 4 and 6).
static void wifiManagerScheduleReconnect(const char* cause)
{
  int64_t now = managerNowMs();
  uint32_t jitterMs = 0;

  if (retryDelayMs > 0)
  {
    jitterMs = (uint32_t)(esp_random() % (retryDelayMs / WIFI_RETRY_JITTER_FRACTION + 1));
  }

  reconnectAtMs = now + (int64_t)retryDelayMs + (int64_t)jitterMs;
  reconnectDue = true;
  connectRequested = false;
  ipDeadlineMs = 0;
  dhcpRetried = false;
  failedAttempts++;

  LOGGER_LOGW(tag,
              "station down (%s): attempt %" PRIu32 " in %" PRId64 " ms (backoff %" PRIu32 " ms)",
              cause, failedAttempts, (int64_t)retryDelayMs + (int64_t)jitterMs, retryDelayMs);

  uint32_t grown = retryDelayMs * 2u;
  retryDelayMs = (grown > WIFI_RETRY_MAX_MS) ? WIFI_RETRY_MAX_MS : grown;
}

//-- Compares the manager's picture with the driver and netif state, so a
//-- lost event or an overflowed queue cannot stall recovery (sections 4 and
//-- 5.1). Uses the documented live checks: association, interface and
//-- address.
static void wifiManagerResync(void)
{
  esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  esp_netif_ip_info_t ipInfo;
  bool hasIp = false;

  memset(&ipInfo, 0, sizeof ipInfo);

  if ((station != NULL) && (esp_netif_get_ip_info(station, &ipInfo) == ESP_OK))
  {
    hasIp = (ipInfo.ip.addr != 0);
  }

  wifi_ap_record_t apRecord;
  bool associated = (esp_wifi_sta_get_ap_info(&apRecord) == ESP_OK);

  if (hasIp)
  {
    stationAssociated = true;
    stationHasIp = true;

    //-- Arm on 'address present but services not armed', never on a
    //-- perceived change: the very first GOT_IP may have arrived before
    //-- the handoff (section 2.3), so by reconciliation time the picture
    //-- can be right while nothing was ever started. The guard inside
    //-- handleStationUp keeps repeated calls harmless.
    if (managerActive && !servicesUp)
    {
      wifiManagerResetPolicy();
      LOGGER_LOGI(tag, "station address confirmed: arming the network services");
      handleStationUp();
    }

    return;
  }

  if (stationHasIp)
  {
    stationHasIp = false;

    if (managerActive)
    {
      LOGGER_LOGW(tag, "address gone (seen by the link reconciliation)");
      servicesUp = false;
      loggerMqttSetNetworkReady(false);
      requestFixedIpRenewal();
      ipDeadlineMs = managerNowMs() + WIFI_IP_DEADLINE_MS;
      dhcpRetried = false;
    }
  }

  if (!associated)
  {
    stationAssociated = false;
  }

  if (managerActive && !associated && !reconnectDue && !connectRequested)
  {
    wifiManagerScheduleReconnect("link reconciled down");
  }
}

static void wifiManagerProcessEvent(const wifiManagerEvent* event)
{
  int64_t now = managerNowMs();

  switch (event->kind)
  {
  case WIFI_MGR_HANDOFF:
    if (managerActive)
    {
      break;
    }

    managerActive = true;
    wifiManagerResetPolicy();
    lastReconcileMs = now;

    LOGGER_LOGI(tag, "provisioning done: the recovery manager owns the station link");

    //-- The first GOT_IP may have arrived before the handoff and the link
    //-- may even have dropped since: read the live picture and let it
    //-- schedule recovery when the address is not there (section 2.3).
    wifiManagerResync();
    break;

  case WIFI_MGR_STATION_UP:
    //-- Associated, the address is next: start the IP deadline. The old
    //-- drop reason is history from now on (issue #47).
    lastDropReason = 0;
    stationAssociated = true;
    connectRequested = false;
    ipDeadlineMs = now + WIFI_IP_DEADLINE_MS;
    dhcpRetried = false;
    break;

  case WIFI_MGR_STATION_DOWN:
  {
    //-- The reason rides along for the telnet `wifi show` command
    //-- (issue #47), also while the provisioner still owns the retries.
    lastDropReason = event->reason;

    bool wasAssociated = stationAssociated;
    bool hadIp = stationHasIp;

    stationAssociated = false;
    stationHasIp = false;
    connectRequested = false;

    if (!managerActive)
    {
      //-- The provisioner owns retries while it is setting the station up.
      break;
    }

    LOGGER_LOGW(tag, "station dropped (reason %" PRIu8 ", was associated %s, had address %s)",
                event->reason, wasAssociated ? "yes" : "no", hadIp ? "yes" : "no");

    //-- Wi-Fi loss is a serious event (issue #104): logged once per outage
    //-- (edge-triggered); the recovery is logged when the address returns.
    if (!wifiOutagePending)
    {
      wifiOutagePending = true;
      loggerEventsLog("wifi", "station down (reason %" PRIu8 ")", event->reason);
    }

    //-- Publication goes down with the link: without a station there is
    //-- no route to the broker. handleStationUp releases it again.
    servicesUp = false;
    loggerMqttSetNetworkReady(false);
    requestFixedIpRenewal();

    if (!reconnectDue)
    {
      wifiManagerScheduleReconnect("link lost");
    }
    break;
  }

  case WIFI_MGR_IP_GRANTED:
    //-- The outage is over: reset the backoff, cancel every pending
    //-- attempt and arm the sessions through the regular path.
    wifiManagerResetPolicy();
    stationAssociated = true;
    stationHasIp = true;

    //-- Wi-Fi recovery after a logged loss is a serious event (issue
    //-- #104). The first join of a run is recorded quietly because the
    //-- established Wi-Fi panel lines already show it.
    if (wifiOutagePending)
    {
      wifiOutagePending = false;
      loggerEventsLog("wifi", "station up (recovered)");
    }
    else
    {
      loggerEventsRecord("wifi", "station joined");
    }

    if (managerActive)
    {
      handleStationUp();
    }
    break;

  case WIFI_MGR_IP_LOST:
    if (!stationHasIp)
    {
      break;
    }

    stationHasIp = false;

    if (!managerActive)
    {
      break;
    }

    LOGGER_LOGW(tag, "station lost its address while still associated");
    servicesUp = false;
    loggerMqttSetNetworkReady(false);
    requestFixedIpRenewal();
    ipDeadlineMs = now + WIFI_IP_DEADLINE_MS;
    dhcpRetried = false;
    break;
  }
}

static void wifiManagerTick(void)
{
  int64_t now = managerNowMs();

  if (managerResync)
  {
    managerResync = false;
    wifiManagerResync();
  }

  //-- "No Display" boot: now that the station has joined, remove the panel
  //-- and the board inputs again (a tear-down while the network stack is
  //-- still coming up crashes the logger, so this waits).
  if (pendingDisplayOff && wifiEverConnected)
  {
    pendingDisplayOff = false;
    loggerBoardSetEnabled(false);
  }

  //-- Deferred lease work from a settings save (see applyNetworkIdentity):
  //-- performed here, well after the save has answered its browser.
  if (stationHasIp)
  {
    if (pendingFixedIp)
    {
      pendingFixedIp = false;
      applyNetworkIdentity(&activeNetworkConfig, true, false);
    }
    else if (pendingHostnameAnnounce)
    {
      pendingHostnameAnnounce = false;

      //-- Only meaningful while the station stays on DHCP; the fixed-IP
      //-- branch above owns the address when one is configured.
      if (activeNetworkConfig.fixedIpLastOctet == 0u)
      {
        esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

        if (station != NULL)
        {
          LOGGER_LOGI(tag, "re-announcing the hostname to DHCP");
          esp_netif_dhcpc_stop(station);
          esp_netif_dhcpc_start(station);
        }
      }
    }
  }

  if (!managerActive)
  {
    //-- Runtime reconnect actions stay disabled while the provisioner is
    //-- setting up (section 2.1).
    return;
  }

  if (!stationHasIp)
  {
    if (connectRequested)
    {
      if ((now - connectRequestedAtMs) >= WIFI_ASSOC_DEADLINE_MS)
      {
        LOGGER_LOGW(tag, "association deadline expired");
        wifiManagerScheduleReconnect("association deadline");
      }
    }
    else if (stationAssociated)
    {
      //-- Associated with no address: wait with a deadline, re-request DHCP
      //-- once, then break the association and let the retry policy start a
      //-- fresh attempt (section 4, second row).
      if (now >= ipDeadlineMs)
      {
        if (!dhcpRetried)
        {
          dhcpRetried = true;
          ipDeadlineMs = now + WIFI_IP_DEADLINE_MS;

          LOGGER_LOGW(tag, "IP deadline expired: re-requesting the address from DHCP");

          esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

          if (station != NULL)
          {
            esp_netif_dhcpc_stop(station);
            esp_netif_dhcpc_start(station);
          }
        }
        else
        {
          LOGGER_LOGW(tag, "IP deadline expired again: restarting the association");
          stationAssociated = false;
          esp_wifi_disconnect();
          wifiManagerScheduleReconnect("IP deadline");
        }
      }
    }
    else if (reconnectDue && (now >= reconnectAtMs))
    {
      if ((failedAttempts >= WIFI_ADAPTER_RESTART_AFTER_ATTEMPTS) &&
          ((lastAdapterRestartMs == 0) ||
           ((now - lastAdapterRestartMs) >= WIFI_ADAPTER_RESTART_THROTTLE_MS)))
      {
        lastAdapterRestartMs = now;

        LOGGER_LOGW(tag, "connection keeps failing: restarting the Wi-Fi adapter (escalation)");
        esp_wifi_stop();
        esp_wifi_start();
      }

      esp_err_t result = esp_wifi_connect();

      if (result == ESP_OK)
      {
        //-- One attempt in flight: the next one is scheduled only by its
        //-- failure or by the association deadline.
        reconnectDue = false;
        connectRequested = true;
        connectRequestedAtMs = now;
        LOGGER_LOGI(tag, "reconnect attempt %" PRIu32 " requested", failedAttempts);
      }
      else
      {
        //-- Check the request result before waiting for its outcome
        //-- (section 5.2).
        LOGGER_LOGW(tag, "connect request rejected: %s", esp_err_to_name(result));
        wifiManagerScheduleReconnect("connect request rejected");
      }
    }
  }

  if ((now - lastReconcileMs) >= WIFI_RECONCILE_MS)
  {
    lastReconcileMs = now;
    wifiManagerResync();
  }
}

static void onWifiConnected(void)
{
  wifiEverConnected = true;

  //-- The provisioner only ever calls this after a successful join: stored
  //-- credentials at boot or a completed portal setup. Hand the runtime link
  //-- over to the recovery manager — the callback runs on the provisioner's
  //-- context, so it only posts; the manager reads the live association and
  //-- IP state itself when it handles the handoff (section 2.3).
  postWifiManagerEvent(WIFI_MGR_HANDOFF, 0);
}

//-- Builds the per-device portal access point name from the factory MAC
//-- (issue #39): the last three bytes as uppercase hex — dsmr-BBCCDD-Setup.
//-- The efuse read cannot fail in practice; the fallback still keeps the
//-- access point nameable if it ever does.
static void wifiBuildPortalApSsid(void)
{
  uint8_t mac[6];

  if (esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY) == ESP_OK)
  {
    snprintf(wifiPortalApSsid, sizeof wifiPortalApSsid, "dsmr-%02X%02X%02X-Setup", mac[3], mac[4],
             mac[5]);
  }
  else
  {
    snprintf(wifiPortalApSsid, sizeof wifiPortalApSsid, "dsmr-Setup");
  }
}

static void onWifiPortalStart(void)
{
  //-- The operator must see this on the serial monitor (the WARN level
  //-- survives the quiet default) and on the panel: on a fresh device the
  //-- portal is the only way to enter the Wi-Fi credentials. The flag arms
  //-- the restart that follows the join through the portal.
  wifiPortalUsed = true;
  loggerBoardWifiPortal(wifiPortalApSsid, "http://192.168.4.1/");
  loggerEventsRecord("wifi", "setup portal open");
  LOGGER_LOGW(tag,
              "WIFI SETUP: captive portal open - join access point '%s' and open "
              "http://192.168.4.1/ to enter the Wi-Fi credentials",
              wifiPortalApSsid);
}

//-- The AUX restart gesture (issue #23, expanded by issue #36): one long
//-- AUX press arms it — the panel carries the armed question "Restart"
//-- over "Are you sure?" — and a short or medium press within the
//-- five-second window completes it; the board task shows "Syncing.." and
//-- calls this callback with the gesture completed. The ring files
//-- synchronise first (bounded, like the telnet restart) and then the
//-- device reboots.
static void onAuxGestureRestart(void)
{
  LOGGER_LOGW(tag, "AUX gesture completed: restarting the device, ring files synchronise first");
  logBootEvent("system", "aux gesture: restart");

  loggerStoreRequestSyncAndWait(10000);

  if (!loggerEventsFlushAndWait(2000u))
  {
    LOGGER_LOGW(tag, "event log did not flush before the panel restart");
  }

  vTaskDelay(pdMS_TO_TICKS(1000));
  esp_restart();
}

static void wifiTask(void* argument)
{
  (void)argument;

  //-- The portal access point name is built once per boot, before anything
  //-- can read it (issue #39).
  wifiBuildPortalApSsid();

  wifiManagerQueue = xQueueCreate(WIFI_MANAGER_QUEUE_LEN, sizeof(wifiManagerEvent));

  if (wifiManagerQueue == NULL)
  {
    LOGGER_LOGE(tag, "could not create the Wi-Fi recovery queue");
    vTaskDelete(NULL);
    return;
  }

  //-- Bring up NVS, ESP-NETIF and the default event loop once before
  //-- subscribing, coordinated with the application start (section 2.1);
  //-- wifi_prov_start() reuses the very same initialised resources.
  esp_err_t initialised = wifi_prov_init();

  if (initialised != ESP_OK)
  {
    LOGGER_LOGE(tag, "Wi-Fi stack could not initialise: %s", esp_err_to_name(initialised));
  }

  //-- The persistent link handlers are registered before the provisioner
  //-- starts connecting, so not even the very first signals are missed;
  //-- until the handoff every signal only updates the picture and never
  //-- triggers a reconnect, because the component owns retries during
  //-- provisioning. The instances live for the whole boot.
  esp_event_handler_instance_t stationDownHandler = NULL;
  esp_event_handler_instance_t stationUpHandler = NULL;
  esp_event_handler_instance_t ipGrantedHandler = NULL;
  esp_event_handler_instance_t ipLostHandler = NULL;

  ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                      &wifiManagerEventHandler, NULL,
                                                      &stationDownHandler));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &wifiManagerEventHandler, NULL, &stationUpHandler));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, &wifiManagerEventHandler, NULL, &ipGrantedHandler));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_LOST_IP, &wifiManagerEventHandler, NULL, &ipLostHandler));

  wifi_prov_config_t provisionerConfig = WIFI_PROV_DEFAULT_CONFIG();
  provisionerConfig.ap_ssid = wifiPortalApSsid;
  provisionerConfig.on_connected = onWifiConnected;
  provisionerConfig.on_portal_start = onWifiPortalStart;

  logBootEvent("wifi", "wifi connecting...");

  esp_err_t result = wifi_prov_start(&provisionerConfig);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "provisioner start failed: %s", esp_err_to_name(result));
  }

  //-- The station never dozes: in the default PWR_SAVE mode (the IDF
  //-- default is WIFI_PS_MIN_MODEM) the radio sleeps between beacons and
  //-- the bursty TX of a large SPA asset transfer (app.js is over 200 KB)
  //-- backs up until the transfer dies mid-body. This logger runs on
  //-- power, so throughput wins over saving. The call sits here because
  //-- the provisioner initialises the Wi-Fi driver inside
  //-- wifi_prov_start(); before that point every call returns
  //-- ESP_ERR_WIFI_NOT_INIT and the warning used to appear on every boot.
  //-- The setting lives in the driver, so it survives the recovery
  //-- manager's stop/start escalations and every later reconnect.
  esp_err_t powerSave = esp_wifi_set_ps(WIFI_PS_NONE);

  if (powerSave != ESP_OK)
  {
    LOGGER_LOGW(tag, "Wi-Fi power save could not be disabled: %s", esp_err_to_name(powerSave));
  }

  //-- The manager loop: every queued signal is handled first, then the tick
  //-- runs the timers (backoff, association and IP deadlines, the periodic
  //-- reconciliation) and the deferred lease work. P1 telegrams keep being
  //-- processed while the station is disconnected.
  for (;;)
  {
    wifiManagerEvent event;

    if (xQueueReceive(wifiManagerQueue, &event, pdMS_TO_TICKS(WIFI_MANAGER_TICK_MS)) == pdTRUE)
    {
      wifiManagerProcessEvent(&event);
    }

    wifiManagerTick();
  }
}

static void initialiseNvs(void)
{
  esp_err_t result = nvs_flash_init();

  if ((result == ESP_ERR_NVS_NO_FREE_PAGES) || (result == ESP_ERR_NVS_NEW_VERSION_FOUND))
  {
    LOGGER_LOGW(tag, "NVS unusable, erasing and reinitialising");
    ESP_ERROR_CHECK(nvs_flash_erase());
    result = nvs_flash_init();
  }

  ESP_ERROR_CHECK(result);
}

//-- Read-only accessor for the firmware version. The components read the
//-- version through this getter instead of extern-ing the global PROG_VERSION,
//-- which keeps the application string static and free of any name clash with
//-- a component that defines a PROG_VERSION of its own.
const char* getAppVersion(void)
{
  return PROG_VERSION;
}

//-- Read-only live link state for the status reporters. The provisioner's
//-- wifi_prov_is_connected() latches its very first success and its IP
//-- getter can keep reporting the last address over an outage, so the SPA
//-- status and the telnet `status` answer the Wi-Fi questions from the
//-- recovery manager's live picture instead (recoveryWiFi.md section 2).
bool wifiManagerStationHasIp(void)
{
  return stationHasIp;
}

//-- Read-only captive-portal state for the status reporters: true from the
//-- moment the provisioner opens the setup portal until the station joins
//-- through it (the portal-setup restart follows the join). The telnet
//-- `wifi show` command answers from this instead of the provisioner's
//-- latched flag (recoveryWiFi.md section 3).
bool wifiManagerPortalActive(void)
{
  return wifiPortalUsed;
}

//-- Read-only per-device portal access point name for the status reporters
//-- (issue #39): dsmr-<last 3 MAC bytes>-Setup, built by wifiTask before the
//-- provisioner starts. The telnet `wifi erase` text names the device's own
//-- access point through it.
const char* wifiManagerPortalApSsid(void)
{
  return wifiPortalApSsid;
}

//-- Read-only last drop reason for the status reporters (issue #47): the
//-- 802.11 reason code of the most recent station down, cleared when the
//-- station associates again; 0 means none recorded. The telnet `wifi show`
//-- command names it while a drop is recorded.
uint8_t wifiManagerLastDropReason(void)
{
  return lastDropReason;
}

//-- --------------------------------------------------------------------------
//-- Boot statistics in NVS (start counter and last reset reason)
//-- --------------------------------------------------------------------------

//-- The boot statistics live in the same NVS namespace as the telegram
//-- counters (the receiver owns that namespace; these keys are its own).
#define BOOT_NVS_NAMESPACE "dsmrlog"
#define BOOT_NVS_KEY_BOOT_COUNT "bootCount"
#define BOOT_NVS_KEY_LAST_RESET "lastResetReason"

//-- The running copies the console status answers from: how often the
//-- logger has started since the counters were last zeroed, and the reason
//-- this boot happened for (power-on, software reset, panic, watchdog,
//-- brownout, ...). Both are restored and written back at boot.
static uint32_t bootStartCount = 0u;
static uint32_t bootLastResetReason = (uint32_t)ESP_RST_UNKNOWN;

#if CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
#define BOOT_CPU_COUNT 1u
#else
#define BOOT_CPU_COUNT 2u
#endif

//-- The ROM keeps a separate reset cause for each CPU. Keep those raw values
//-- beside the combined esp_reset_reason() value used by the status reporters.
static soc_reset_reason_t bootCpuResetReasons[BOOT_CPU_COUNT];

//-- Counts this start and stores the reason it happened for. Runs once per
//-- boot, right after NVS comes up; a failed NVS access only costs the
//-- persistence, the running counter still counts from zero.
static void bootStatsInit(void)
{
  bootLastResetReason = (uint32_t)esp_reset_reason();

  for (uint32_t cpu = 0u; cpu < BOOT_CPU_COUNT; cpu++)
  {
    bootCpuResetReasons[cpu] = esp_rom_get_reset_reason((int)cpu);
  }

  nvs_handle_t handle;
  esp_err_t result = nvs_open(BOOT_NVS_NAMESPACE, NVS_READWRITE, &handle);

  if (result != ESP_OK)
  {
    LOGGER_LOGW(tag, "boot statistics could not open NVS: %s (counting from zero)",
                esp_err_to_name(result));
    bootStartCount = 1u;
    return;
  }

  uint32_t storedCount = 0u;

  if (nvs_get_u32(handle, BOOT_NVS_KEY_BOOT_COUNT, &storedCount) == ESP_OK)
  {
    bootStartCount = storedCount;
  }

  bootStartCount++;
  nvs_set_u32(handle, BOOT_NVS_KEY_BOOT_COUNT, bootStartCount);
  nvs_set_u32(handle, BOOT_NVS_KEY_LAST_RESET, bootLastResetReason);

  result = nvs_commit(handle);
  nvs_close(handle);

  if (result != ESP_OK)
  {
    LOGGER_LOGW(tag, "boot statistics could not be stored: %s", esp_err_to_name(result));
  }

  LOGGER_LOGI(tag, "start #%u since the counters were last zeroed, last reset reason %u",
              (unsigned)bootStartCount, (unsigned)bootLastResetReason);
}

//-- Read-only accessors for the boot statistics, read by the telnet console
//-- through the same extern pattern as getAppVersion(): `status` shows both
//-- values and `zerocounters` zeroes the start counter.
uint32_t bootCountGet(void)
{
  return bootStartCount;
}

uint32_t bootResetReasonGet(void)
{
  return bootLastResetReason;
}

//-- Short, readable name of a boot's reset reason for the event log: the
//-- telnet console's full names are too long for the 48-character event
//-- reason. A crash reason names the crash and a software reset names the
//-- restart, so the boot event tells why the logger came up (issue #104).
static const char* bootResetShortName(uint32_t reason)
{
  switch (reason)
  {
  case ESP_RST_POWERON:
    return "power-on";
  case ESP_RST_SW:
    return "software restart";
  case ESP_RST_PANIC:
    return "crash: panic";
  case ESP_RST_INT_WDT:
    return "crash: interrupt watchdog";
  case ESP_RST_TASK_WDT:
    return "crash: task watchdog";
  case ESP_RST_WDT:
    return "crash: watchdog";
  case ESP_RST_BROWNOUT:
    return "brownout";
  case ESP_RST_DEEPSLEEP:
    return "deep-sleep wake";
  case ESP_RST_EXT:
    return "external pin";
  case ESP_RST_USB:
    return "USB";
  case ESP_RST_JTAG:
    return "JTAG";
  default:
    return "unknown reset";
  }
}

//-- Short name of one CPU's raw ROM reset cause. Software resets use the
//-- combined esp_reset_reason() name so a panic hint is not lost; the other
//-- ROM values are mapped without relying on CPU0/CPU1 alias numbers.
static const char* bootCpuResetShortName(uint32_t cpu)
{
  soc_reset_reason_t reason = bootCpuResetReasons[cpu];

  if ((reason == RESET_REASON_CORE_SW) || (reason == RESET_REASON_CPU0_SW))
  {
    return bootResetShortName(bootLastResetReason);
  }

  switch (reason)
  {
  case RESET_REASON_CHIP_POWER_ON:
    return "power-on";
  case RESET_REASON_CORE_DEEP_SLEEP:
    return "deep-sleep wake";
  case RESET_REASON_CORE_MWDT0:
  case RESET_REASON_CORE_MWDT1:
  case RESET_REASON_CORE_RTC_WDT:
  case RESET_REASON_CPU0_MWDT0:
  case RESET_REASON_CPU0_RTC_WDT:
  case RESET_REASON_CPU0_MWDT1:
  case RESET_REASON_SYS_RTC_WDT:
  case RESET_REASON_SYS_SUPER_WDT:
    return "watchdog reset";
  case RESET_REASON_SYS_BROWN_OUT:
    return "brownout";
  case RESET_REASON_SYS_CLK_GLITCH:
    return "clock glitch";
  case RESET_REASON_CORE_EFUSE_CRC:
    return "efuse CRC error";
  case RESET_REASON_CORE_USB_UART:
  case RESET_REASON_CORE_USB_JTAG:
    return "USB reset";
  case RESET_REASON_CORE_PWR_GLITCH:
    return "power glitch";
  default:
    return "unknown reset";
  }
}

//-- Zeroes the start counter on operator request (telnet `zerocounters`):
//-- the running counter and its NVS copy are cleared together, so the next
//-- start counts one again. The last reset reason is kept.
void bootCountZero(void)
{
  bootStartCount = 0u;

  nvs_handle_t handle;

  if (nvs_open(BOOT_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK)
  {
    nvs_set_u32(handle, BOOT_NVS_KEY_BOOT_COUNT, 0u);
    nvs_commit(handle);
    nvs_close(handle);
  }

  LOGGER_LOGI(tag, "boot counter zeroed by the console");
}

//-- Tariff price provider of the phase power price boxes: answers with the
//-- prices that value the energy at this very moment — the dynamic table's
//-- prices while the dynamic tariffs switch is on and the table covers this
//-- instant, otherwise the manual price of the tariff the meter's indicator
//-- names (indicator 0 prices like tariff 1) — exactly the rule the meter
//-- store calculator follows. The board never depends on the tariff or
//-- settings components itself, so the application wires them together here.
static void tftTariffPrices(uint8_t tariffIndicator, float* importPricePerKwh,
                            float* exportPricePerKwh, char* currencyOut, size_t currencySize)
{
  loggerSettingsConfig settings;
  bool haveSettings = (loggerSettingsLoad(&settings) == ESP_OK);
  bool tariff2Active = (tariffIndicator == 2u);

  *importPricePerKwh = haveSettings ? (tariff2Active ? settings.tariff2ImportPricePerKwh
                                                     : settings.tariff1ImportPricePerKwh)
                                    : 0.0f;
  *exportPricePerKwh = haveSettings ? (tariff2Active ? settings.tariff2ExportPricePerKwh
                                                     : settings.tariff1ExportPricePerKwh)
                                    : 0.0f;

  if (haveSettings && settings.dynamicTariffsEnabled)
  {
    loggerTariffInterval active;

    //-- Also false while the clock is not synchronised: then the manual
    //-- prices stand.
    if (loggerTariffsActiveInterval(time(NULL), &active))
    {
      if (active.hasImport)
      {
        *importPricePerKwh = active.importPricePerKwh;
      }

      if (active.hasExport)
      {
        *exportPricePerKwh = active.exportPricePerKwh;
      }
    }
  }

  snprintf(currencyOut, currencySize, "%s", loggerTariffsCurrency());
}

//-- Device facts provider of the SYSTEM INFO (Device) screen: the effective
//-- hostname (the stored one, or the built-in default when none is stored),
//-- the rfs synchronisation interval, the energy contract state and the
//-- MQTT broker state. The board never depends on the settings, contract or
//-- MQTT components, so the application wires them together here, exactly
//-- like the tariff getter above. The contract reads Dynamic when the
//-- active revision has a single channel plan pricing off the dynamic
//-- tariff feed, Fixed when all its plans carry contract rates; while no
//-- revision is active yet (the clock not past any effectiveFrom) the whole
//-- document answers.
static void tftDeviceInfo(loggerBoardDeviceInfo* out)
{
  loggerSettingsConfig settings;
  bool haveSettings = (loggerSettingsLoad(&settings) == ESP_OK);

  memset(out, 0, sizeof *out);

  if (haveSettings)
  {
    snprintf(out->hostname, sizeof out->hostname, "%s",
             (settings.hostname[0] != '\0') ? settings.hostname : LOGGER_HOSTNAME_DEFAULT);
    out->rfsSyncHoursMinutes = settings.rfsSyncHoursMinutes;
    out->rfsSyncDaysMinutes = settings.rfsSyncDaysMinutes;
    out->rfsSyncMonthsMinutes = settings.rfsSyncMonthsMinutes;
    out->mqttBrokerConfigured = (settings.mqttBroker[0] != '\0');
  }

  out->mqttConnected = loggerMqttIsConnected();
  out->contractInstalled = loggerContractInstalled();

  if (out->contractInstalled)
  {
    const loggerContract* model = NULL;
    const loggerContractRevision* revision = NULL;

    loggerContractLock();
    model = loggerContractActive();

    if (model != NULL)
    {
      revision = loggerContractActiveRevisionAt(model, time(NULL));

      if (revision != NULL)
      {
        const char* const planRefs[3] = {revision->importPlan, revision->exportPlan,
                                         revision->gasPlan};

        for (int index = 0; index < 3; index++)
        {
          const loggerContractPlan* plan = loggerContractFindPlan(model, planRefs[index]);

          if ((plan != NULL) && (plan->pricingMode == LOGGER_CONTRACT_MODE_DYNAMIC))
          {
            out->contractDynamic = true;
            break;
          }
        }
      }
      else
      {
        for (uint8_t index = 0; index < model->planCount; index++)
        {
          if (model->plans[index].pricingMode == LOGGER_CONTRACT_MODE_DYNAMIC)
          {
            out->contractDynamic = true;
            break;
          }
        }
      }
    }

    loggerContractUnlock();
  }
}

//-- MQTT facts provider of the SYSTEM INFO (MQTT) screen: the broker URL/IP,
//-- the effective port (the settings default when the stored one is zero),
//-- the broadcast interval in seconds, whether a broker is configured at
//-- all, the client's connection state and the message counts since boot
//-- (published telegram documents and complete messages received on the
//-- tariff topic). The board never depends on the settings or MQTT
//-- components, so the application wires them together here, exactly like
//-- the device info provider above.
static void tftMqttInfo(loggerBoardMqttInfo* out)
{
  memset(out, 0, sizeof *out);

  loggerSettingsConfig settings;

  if (loggerSettingsLoad(&settings) == ESP_OK)
  {
    out->configured = (settings.mqttBroker[0] != '\0');

    //-- The broker text can outgrow the board's room (the screen clips a
    //-- long value anyway): copy at most what fits.
    snprintf(out->broker, sizeof out->broker, "%.*s", (int)sizeof out->broker - 1,
             settings.mqttBroker);
    out->port = (settings.mqttPort != 0u) ? settings.mqttPort : LOGGER_SETTINGS_MQTT_PORT_DEFAULT;
    out->intervalSeconds = settings.mqttIntervalSeconds;
  }

  loggerMqttStatus mqttStatus;
  loggerMqttGetStatus(&mqttStatus);
  out->connected = mqttStatus.connected;
  out->publishedCount = mqttStatus.publishedCount;
  out->receivedCount = mqttStatus.receivedCount;
}

//-- --------------------------------------------------------------------------
//-- Deferred receiver start (the boot must never wait on the P1 port)
//-- --------------------------------------------------------------------------

//-- The copy of the stored configuration the deferred start task opens the
//-- P1 port with (the receiver keeps its own copy after the start).
static loggerSettingsConfig bootReceiverSettings;

//-- The receiver opens UART0 and installs the adapter task; with no meter
//-- attached the RX pad floats and the line is noisy. Starting the receiver
//-- on this small task after the ready line keeps every boot path - the
//-- panel, the Wi-Fi task, the SPA - independent of the state of the P1
//-- port.
#define RECEIVER_START_TASK_STACK_BYTES 4096
#define RECEIVER_START_TASK_PRIORITY 2

static void receiverStartTask(void* argument)
{
  const loggerSettingsConfig* config = (const loggerSettingsConfig*)argument;

  esp_err_t started = loggerReceiverStart(config);

  if (started != ESP_OK)
  {
    LOGGER_LOGE(tag, "receiver could not start with stored settings: %s", esp_err_to_name(started));
    logBootEvent("receiver", "p1 receiver failed");
  }
  else
  {
    //-- The last boot line before the first telegram takes the screen over:
    //-- the panel keeps this log until then, and the log screen keeps it
    //-- alive afterwards (issue #18).
    logBootEvent("receiver", "Waiting for Telegram");
  }

  vTaskDelete(NULL);
}

void app_main(void)
{
  //-- Serial quiet mode: the console shows warnings and errors only. The
  //-- tariff store stays at info level so every tariff batch fetched through
  //-- the HTTP API or MQTT remains visible, and the telnet console keeps its
  //-- per-session connect and disconnect lines.
  esp_log_level_set("*", ESP_LOG_WARN);
  esp_log_level_set("loggerTariffs", ESP_LOG_INFO);
  esp_log_level_set("loggerTelnet", ESP_LOG_INFO);

  //-- The application tag runs at INFO so the serial monitor tells the
  //-- Wi-Fi setup story on its own: the provisioning start, the captive
  //-- portal, the joined network with its address and the service startup
  //-- (issue #16 — on a fresh device the monitor must make the state clear
  //-- without opening the panel or the SPA).
  esp_log_level_set("appMain", ESP_LOG_INFO);

  LOGGER_LOGI(tag, "lastDSMRlogger %s starting", PROG_VERSION);
  LOGGER_LOGI(tag, "parserDSMR library version %s", dsmrParserVersion());

  initialiseNvs();

  //-- The boot statistics (start counter and last reset reason) are read,
  //-- counted and written back before anything else touches NVS.
  bootStatsInit();

  //-- The board is brought up from the stored settings: the display mode
  //-- decides whether the panel and the board inputs are driven ("No
  //-- Display" leaves them off). Without stored settings the piggyback
  //-- board is the default, the boot debug lines being part of the product;
  //-- a later save can switch the mode without a restart.
  //--
  //-- The panel is always brought up while the logger starts: a boot that
  //-- never drives the panel crashes before the network comes up, so the
  //-- tear-down of the "No Display" mode waits until the station has
  //-- joined, when a tear-down is known to be safe (the settings view
  //-- toggles it the same way at runtime).
  loggerSettingsConfig settings;
  bool haveSettings = (loggerSettingsLoad(&settings) == ESP_OK);
  bool displayEnabled = haveSettings ? settings.displayEnabled : true;

  loggerBoardSetEnabled(true);

  //-- The clock survives a restart, so local time is needed from the first
  //-- record on, not only once SNTP starts.
  setenv("TZ", LOGGER_TIMEZONE, 1);
  tzset();

  //-- Start the persistent event writer before the first boot line. The
  //-- writer waits for the store's volume-ready signal, so early boot events
  //-- are queued rather than lost.
  esp_err_t eventsStarted = loggerEventsStart();

  if (eventsStarted != ESP_OK)
  {
    LOGGER_LOGE(tag, "event log could not start: %s", esp_err_to_name(eventsStarted));
  }

  //-- Keep the reset cause for each CPU in the persistent log. The combined
  //-- status reason remains available through bootResetReasonGet().
  for (uint32_t cpu = 0u; cpu < BOOT_CPU_COUNT; cpu++)
  {
    loggerEventsLog("system", "boot CPU%" PRIu32 " (%s)", cpu, bootCpuResetShortName(cpu));
  }

  //-- A stored crash dump is summarised into the event log (issue #167).
  if (haveSettings)
  {
    loggerCoredumpSetSaveDump(settings.saveCoredump);
  }

  loggerCoredumpStart(PROG_VERSION, loggerTelnetResetReasonName((uint32_t)esp_reset_reason()));

  //-- The AUX button carries the physical restart gesture (issue #23): the
  //-- board task completes the gesture and calls the callback above.
  loggerBoardSetGestureRestartCallback(onAuxGestureRestart);

  //-- The scrolling boot log starts with the firmware identity line; from
  //-- here every boot step appends one line until the first telegram takes
  //-- the screen over with the power screens.
  char bootLine[48];
  snprintf(bootLine, sizeof bootLine, "start %s", PROG_VERSION);
  logBootEvent("system", bootLine);

  //-- The phase power price boxes ask this application for the active price
  //-- per kWh (the board itself never depends on the tariff or settings
  //-- components): dynamic prices with the manual fallback, installed after
  //-- the board state is prepared so the registration is never wiped.
  loggerBoardSetTariffGetter(tftTariffPrices);

  //-- The SYSTEM INFO (Device) screen asks this application for the device
  //-- facts the board does not own (hostname, rfs interval, energy contract
  //-- state and MQTT broker state), wired the same way as the tariff getter.
  loggerBoardSetDeviceInfoGetter(tftDeviceInfo);

  //-- The SYSTEM INFO (MQTT) screen asks this application for the MQTT facts
  //-- (broker, port, interval, connection state and message counts) the
  //-- board does not own, wired the same way as the device info provider.
  loggerBoardSetMqttInfoGetter(tftMqttInfo);

  if (!displayEnabled)
  {
    pendingDisplayOff = true;
  }

  //-- The parser library version rides along on the boot log so the panel
  //-- shows which parser build is decoding the telegrams.
  loggerBoardShowParserVersion(dsmrParserVersion());
  loggerEventsRecord("parser", dsmrParserVersion());

  //-- The single-operator arbiter for the web and telnet control channels:
  //-- ready before any server can claim control.
  ESP_ERROR_CHECK(loggerControlInit());

  ESP_ERROR_CHECK(loggerReceiverInit());

  //-- On first boot, or when saved settings cannot be loaded, reception
  //-- awaits a valid configuration from the settings view.
  if (haveSettings)
  {
    //-- The panel orientation and the idle display time-out are part of the
    //-- stored configuration: apply them before reception takes the screen
    //-- over.
    loggerBoardSetRotation(settings.displayFlipped);
    loggerBoardSetDisplayTimeoutMinutes(settings.displayTimeoutMinutes);

    //-- The receiver itself opens the P1 port at the end of this function,
    //-- on its own task, after the ready line and the Wi-Fi task (see
    //-- receiverStartTask): the boot never waits on the P1 port.
    bootReceiverSettings = settings;

    //-- The network identity takes the stored hostname (the fixed IP waits
    //-- for the first lease) and the MQTT client starts when the settings
    //-- request publication and the station has joined; both re-apply on
    //-- every station reconnect and on every save through the settings view.
    activeNetworkConfig = settings;
    applyNetworkIdentity(&settings, false, false);
    loggerMqttApplyConfig(&settings);
  }
  else
  {
    LOGGER_LOGI(tag, "no valid stored settings, awaiting configuration");

    //-- The boot still ends on the same final line: with no stored
    //-- configuration the receiver task never starts, and without this
    //-- line the boot log would end mid-sequence (issue #18).
    logBootEvent("receiver", "Waiting for Telegram");
  }

  //-- The settings view notifies this application after a complete save so
  //-- the services outside the receive path adopt the stored values.
  loggerWebSetSettingsSavedCallback(onSettingsSaved);

  //-- The meter store runs on its own task: it mounts the LittleFS storage
  //-- partition and keeps the last 73 hour, 47 day and 37 month records in
  //-- three buffered ring files, synchronized together at every hour change.
  logBootEvent("littlefs", "store task starting");

  esp_err_t storeStarted = loggerStoreInit();

  if (storeStarted != ESP_OK)
  {
    LOGGER_LOGE(tag, "meter store could not start: %s", esp_err_to_name(storeStarted));
    logBootEvent("littlefs", "store task failed");
  }

  //-- The dynamic electricity tariffs: shared ingestion for the MQTT
  //-- tariff topic and the API, with the accepted schedule persisted on the
  //-- meter store's volume (loaded lazily once that volume is mounted).
  logBootEvent("tariffs", "tariffs task starting");

  esp_err_t tariffsStarted = loggerTariffsInit();

  if (tariffsStarted != ESP_OK)
  {
    LOGGER_LOGE(tag, "tariffs could not start: %s", esp_err_to_name(tariffsStarted));
    logBootEvent("tariffs", "tariffs task failed");
  }
  else
  {
    //-- The single pricing path for the meter rings: the receiver feeds
    //-- every accepted telegram into the engine; the store adds the open
    //-- period's amounts to its rows and late slices amend rows directly (dynamic tariff prices
    //-- with the manual fallback inside the engine).
    esp_err_t pricingStarted = loggerTariffsPricingInit();

    if (pricingStarted != ESP_OK)
    {
      LOGGER_LOGE(tag, "pricing could not start: %s", esp_err_to_name(pricingStarted));
    }
    else
    {
      static const loggerStorePricingHooks pricingHooks = {
          .drain = loggerTariffsPricingDrain,
          .getOpenPeriod = loggerTariffsPricingGetOpenBucket,
          .consumeOpenPeriod = loggerTariffsPricingConsumeOpenBucket,
          .discardOpenAmount = loggerTariffsPricingDiscardOpenAmount,
      };

      loggerReceiverSetReadingHook(loggerTariffsPricingFeedReading);
      loggerStoreSetPricingHooks(&pricingHooks);
    }
  }

  logBootEvent("wifi", "wifi task starting");

  BaseType_t created =
      xTaskCreate(wifiTask, "wifiProvision", WIFI_TASK_STACK_BYTES, NULL, WIFI_TASK_PRIORITY, NULL);

  if (created != pdPASS)
  {
    LOGGER_LOGE(tag, "could not create the Wi-Fi provisioner task");
  }

  //-- The boot is complete: panel, store, tariffs and the Wi-Fi task are up.
  //-- Only now the receiver opens the P1 port. Starting it last and on a
  //-- task of its own means a missing meter (floating RX, noisy line) can
  //-- never hold the boot screen, the Wi-Fi join or the SPA hostage.
  if (haveSettings)
  {
    BaseType_t receiverStarted =
        xTaskCreate(receiverStartTask, "p1Start", RECEIVER_START_TASK_STACK_BYTES,
                    &bootReceiverSettings, RECEIVER_START_TASK_PRIORITY, NULL);

    if (receiverStarted != pdPASS)
    {
      LOGGER_LOGE(tag, "could not create the receiver start task, starting reception inline");

      esp_err_t started = loggerReceiverStart(&bootReceiverSettings);

      if (started != ESP_OK)
      {
        LOGGER_LOGE(tag, "receiver could not start with stored settings: %s",
                    esp_err_to_name(started));
      }
    }
  }
}
