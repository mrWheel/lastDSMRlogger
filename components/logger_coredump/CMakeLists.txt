# lastDSMRlogger - core dump of the last crash, kept in flash
# Date: 2026-12-29 · Build: 2

idf_component_register(
  SRCS "logger_coredump.c" "logger_crashfile.c"
  INCLUDE_DIRS "include"
  REQUIRES espcoredump esp_partition esp_app_format esp_system nvs_flash logger_control
           logger_events logger_store
)
