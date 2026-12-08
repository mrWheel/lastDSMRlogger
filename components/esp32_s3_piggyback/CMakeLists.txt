idf_component_register(SRCS "esp32_s3_piggyback.c" "esp32_s3_piggyback_text.c"
  INCLUDE_DIRS "include" PRIV_INCLUDE_DIRS "."
  PRIV_REQUIRES esp_lcd driver esp_timer)

# Reference monospaced family (DejaVu Sans Mono Bold, see
# assets/DejaVuSansMono-LICENSE.txt). Embedded by default so callers need
# no filesystem setup; a LittleFS-only build turns CONFIG_TFT_EC11_FONT_EMBED
# off to save the (roughly 324 KiB) asset bytes in every app/OTA slot and
# opens the file from a mounted path through tft_ec11_font_set_source().
if(CONFIG_TFT_EC11_FONT_EMBED)
  target_add_binary_data(${COMPONENT_LIB} "assets/DejaVuSansMono-Bold.ttf" BINARY
    RENAME_TO "dejavu_sans_mono_bold")
endif()
