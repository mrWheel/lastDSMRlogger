# lastDSMRlogger - SPA and JSON API over esp_http_server
# Date: 2026-12-09 · Build: 7
#
# The SPA assets are embedded in the firmware image so the device serves the
# single-page web application and its API from the same origin without any
# external service. The single-operator rule (one web or telnet client at a
# time) is decided by the shared logger_control arbiter. The /api/v3 data
# endpoints answer the console's facts too: the device state block comes
# from the telnet console's own getter, the Wi-Fi facts from esp_wifi,
# esp_netif and the provisioner, hence those requirements. The two contract
# help documents are embedded as the built-in defaults of the [Help] popup:
# GET /api/v3/help serves the volume copy when the storage volume carries
# one (upload it through the SMB share to customise the text) and falls
# back to these embedded files otherwise.

idf_component_register(
  SRCS "logger_web.c"
  INCLUDE_DIRS "include"
  EMBED_TXTFILES "web/index.html" "web/app.js" "web/style.css"
                 "web/help/contractHelp_en.md" "web/help/contractHelp_nl.md"
  REQUIRES logger_control logger_receiver logger_settings logger_board logger_store logger_events
           logger_coredump
           logger_telnet logger_tariffs logger_contract logger_mqtt espressif__cjson
           esp_http_server esp_wifi esp_netif esp_system esp-idf-wifi-provisioner
)

#-- The server task has a 10240 byte stack: refuse large frames (issue #144).
target_compile_options(${COMPONENT_LIB} PRIVATE -Werror=frame-larger-than=4096)
