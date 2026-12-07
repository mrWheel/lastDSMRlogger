idf_component_register(
  SRCS "logger_contract.c" "logger_contract_store.c"
  INCLUDE_DIRS "include"
  REQUIRES logger_store logger_settings logger_control
)