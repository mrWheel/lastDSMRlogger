#pragma once

//-- Private contract between the panel/transfer side (esp32_s3_piggyback.c)
//-- and the FreeType text engine (esp32_s3_piggyback_text.c). Not a public
//-- header: applications must only include esp32_s3_piggyback.h.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp32_s3_piggyback_port.h"

#ifdef __cplusplus
extern "C"
{
#endif

  //-- Panel state queries used by the text engine for clipping decisions.
  bool piggy_display_ready(void);
  int piggy_display_width(void);
  int piggy_display_height(void);

  //-- Solid clipped RGB565 rectangle through the existing DMA transfer path
  //-- (the same service tft_ec11_fill_rect() uses). Returns
  //-- ESP_ERR_INVALID_ARG for an empty or fully off-screen rectangle.
  esp_err_t piggy_fill_rect(int x, int y, int width, int height, uint16_t color_rgb565);

  //-- Chunked opaque text transfer through the same DMA buffer and
  //-- transfer-completion mechanism as every other drawing operation. The
  //-- caller (the text engine) must surround the whole compose-and-flush
  //-- sequence with begin/end; between them it owns the transfer mutex and
  //-- the shared chunk buffer, so no other drawing task can interleave.
  //--
  //-- The chunk buffer holds TFT_EC11_TRANSFER_CHUNK_COLS columns per row in
  //-- panel byte order (RGB565 already byte-swapped); the engine fills each
  //-- chunk and hands it back with flush(). flush() never returns before the
  //-- SPI transfer completed, so the buffer is safe to overwrite afterwards.
#define TFT_EC11_TRANSFER_CHUNK_COLS 320
#define TFT_EC11_TRANSFER_CHUNK_ROWS 16

  esp_err_t piggy_text_chunk_begin(void);
  uint16_t* piggy_text_chunk_buffer(void);
  esp_err_t piggy_text_chunk_flush(int x, int y, int width, int rows);
  void piggy_text_chunk_end(void);

#ifdef __cplusplus
}
#endif
