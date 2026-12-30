idf_component_register(
  SRCS "logger_contract.c" "logger_contract_store.c" "logger_contract_migrate.c" "logger_contract_edit.c"
  INCLUDE_DIRS "include"
  REQUIRES logger_store logger_settings logger_control
)