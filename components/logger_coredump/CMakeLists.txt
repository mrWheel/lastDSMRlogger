# lastDSMRlogger - core dump of the last crash, kept in flash
# Date: 2026-12-28 · Build: 1

idf_component_register(
  SRCS "logger_coredump.c"
  INCLUDE_DIRS "include"
  REQUIRES espcoredump esp_partition esp_app_format esp_system nvs_flash logger_control
           logger_events
)
