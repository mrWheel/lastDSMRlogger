# lastDSMRlogger - application component
# Date: 2026-12-10 · Build: 9

idf_component_register(
  SRCS "app_main.c" "wifi_strongest_ap.c"
  INCLUDE_DIRS "."
  REQUIRES logger_board logger_settings logger_receiver logger_store logger_web logger_telnet
           logger_control logger_mqtt logger_tariffs logger_contract logger_events
           logger_coredump
           nvs_flash esp_wifi esp_netif esp-idf-wifi-provisioner parserdsmr smb_server mdns
)

#-- The station joins the strongest access point (see wifi_strongest_ap.c).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_wifi_set_config"
                      "-u __wrap_esp_wifi_set_config")
