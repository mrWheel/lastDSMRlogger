//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: wifi_strongest_ap.c - join the strongest access point
//-- Date: 2026-12-28 · Build: 1
//--
//-- The driver's default "fast scan" joins the first access point that
//-- answers for the stored SSID. With several access points under one name
//-- the logger could so end up on a distant one, where small packets still
//-- pass but most large ones are lost. The provisioner builds the station
//-- configuration itself, so the choice is made here, on its way to the
//-- driver (linked with --wrap=esp_wifi_set_config).
//--
//-- After a crash the access point still holds the old, protected session and
//-- can leave the first attempt unanswered; without retries the driver moves
//-- on to a weaker one at once.
//-- ==========================================================================

#include "esp_wifi.h"

//-- Attempts on the strongest access point before the next one is tried.
#define WIFI_STRONGEST_AP_RETRIES 5

esp_err_t __real_esp_wifi_set_config(wifi_interface_t interface, wifi_config_t* config);

esp_err_t __wrap_esp_wifi_set_config(wifi_interface_t interface, wifi_config_t* config)
{
  if ((interface != WIFI_IF_STA) || (config == NULL))
  {
    return __real_esp_wifi_set_config(interface, config);
  }

  wifi_config_t adjusted = *config;
  adjusted.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  adjusted.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
  adjusted.sta.failure_retry_cnt = WIFI_STRONGEST_AP_RETRIES;

  return __real_esp_wifi_set_config(interface, &adjusted);
}
