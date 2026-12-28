# lastDSMRlogger - versioned settings service
# Date: 2026-11-24 · Build: 3

idf_component_register(
  SRCS "logger_settings.c" "logger_settings_migrate.c"
  INCLUDE_DIRS "include"
  REQUIRES nvs_flash parserdsmr logger_control
)
