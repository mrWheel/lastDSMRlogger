# lastDSMRlogger - per-minute smart meter ring file store
# Date: 2026-11-22 · Build: 2

idf_component_register(
  SRCS "logger_store.c" "logger_json_guard.c" "logger_store_amend.c" "logger_store_import.c"
       "logger_store_backup.c"
  INCLUDE_DIRS "include"
  REQUIRES ring_file_store littlefs logger_receiver logger_settings logger_control logger_events
           espressif__cjson
)
