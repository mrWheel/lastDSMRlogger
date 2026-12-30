# lastDSMRlogger - dynamic electricity tariff schedules
# Date: 2026-12-07 · Build: 3
#
# The shared tariff domain: cJSON parses the versioned schedule documents
# (the component was moved to the ESP Component Registry when ESP-IDF 6.0
# dropped it from the core), logger_settings names the MQTT topic prefix and
# logger_store provides the LittleFS mount the binary schedule file lives
# on. logger_pricing.c adds the single energy pricing path for the meter
# rings, which reads the accepted telegrams through the receiver hook and
# prices through logger_contract when a contract file is installed.

idf_component_register(
  SRCS "logger_tariffs.c" "logger_pricing.c"
  INCLUDE_DIRS "include"
  REQUIRES espressif__cjson logger_settings logger_store logger_control logger_receiver logger_contract logger_events
)
