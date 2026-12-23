# lastDSMRlogger - persistent serious-event log (events.rfs)
# Date: 2026-12-23 · Build: 1

idf_component_register(
  SRCS "logger_events.c"
  INCLUDE_DIRS "include"
  REQUIRES ring_file_store logger_board logger_receiver logger_control
)