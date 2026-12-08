# lastDSMRlogger - on-device debug lines via the board component
# Date: 2026-12-08 · Build: 3

idf_component_register(
  SRCS "board_big_digits.c" "logger_board.c"
  INCLUDE_DIRS "include"
  REQUIRES esp32_s3_piggyback logger_control
)
