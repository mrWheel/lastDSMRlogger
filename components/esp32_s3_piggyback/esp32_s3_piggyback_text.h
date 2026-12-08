#pragma once

//-- Private API of the FreeType text engine (esp32_s3_piggyback_text.c).
//-- All public text entry points of esp32_s3_piggyback.c route through these
//-- calls; FreeType types stay inside the engine.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp32_s3_piggyback.h"
#include "esp32_s3_piggyback_port.h"

#ifdef __cplusplus
extern "C"
{
#endif

//-- Cell heights the engine can calibrate internally. The public pixel-height
//-- API serves requests in TFT_EC11_FONT_MIN_HEIGHT_PX..TFT_EC11_FONT_MAX_HEIGHT_PX
//-- (12..30 px) and snaps them up to the exposed sizes of
//-- TFT_EC11_FONT_HEIGHTS_PX (16..30 px); the extra room below and above
//-- serves the compatibility scale entry points (cell 8 x scale px with
//-- advance 6 x scale px for scale 1..3) and the calibration headroom.
#define TFT_TEXT_MIN_HEIGHT_PX 6
#define TFT_TEXT_MAX_HEIGHT_PX 40

  //-- Create the FreeType library handle and install the default font
  //-- sources (the embedded DejaVu Sans Mono Bold face when
  //-- CONFIG_TFT_EC11_FONT_EMBED). Idempotent; every other engine call
  //-- initialises lazily as well, so metrics queries keep working before
  //-- tft_ec11_init() as the public API documents.
  esp_err_t piggy_text_init(void);

  //-- Close all faces and release the library handle. The next call
  //-- re-initialises lazily.
  void piggy_text_deinit(void);

  //-- Map one style to a caller-provided asset (absolute path on an
  //-- already-mounted filesystem, or flash-mapped memory that must stay
  //-- valid until the style's face is closed). A file source that fails to
  //-- open falls back to the embedded face of the same style when embedded
  //-- fonts are configured; nothing ever falls back across styles. Pass NULL
  //-- to restore the default (embedded) source. Returns ESP_ERR_INVALID_ARG
  //-- for a bad style/source combination, ESP_ERR_NOT_FOUND when the source
  //-- cannot be opened and no embedded fallback is configured.
  esp_err_t piggy_text_set_source(tft_ec11_font_style_t style,
                                  const tft_ec11_font_source_t* source);

  //-- Monospaced advance and vertical metrics of one pixel height and style.
  //-- Height must lie in the public pixel range and be calibratable; the
  //-- advance is the calibrated advance of the style's face at that height.
  esp_err_t piggy_text_metrics(int height_px, tft_ec11_font_style_t style,
                               tft_ec11_font_metrics_t* out);

  //-- Width in pixels of text at the given cell geometry: decoded glyph
  //-- count times the cell advance. With fixed_advance_px == 0 the engine
  //-- uses the shared calibrated advance of the pixel height; legacy
  //-- compatibility callers pass their established advance explicitly.
  esp_err_t piggy_text_measure(const char* text, int cell_height_px, tft_ec11_font_style_t style,
                               int fixed_advance_px, size_t* glyph_count, int* width_px);

  //-- Draw text: clears exactly slots cells (slots x advance, cell_height_px
  //-- tall) with the opaque background colour and then paints the glyphs
  //-- (or the documented hollow-box fallback) through the chunked DMA text
  //-- transfer path. slots truncates to that many decoded glyphs and must be
  //-- > 0. fixed_advance_px == 0 selects the engine-calibrated advance.
  esp_err_t piggy_text_draw(int x, int y, const char* text, size_t slots, int cell_height_px,
                            int fixed_advance_px, tft_ec11_font_style_t style, uint16_t background,
                            uint16_t foreground);

  //-- For the inert pixel-browser development hooks: one drawing source per
  //-- height (the shipping FreeType face) for a calibratable height, else 0.
  int piggy_text_glyph_source_count(int height_px);

#ifdef __cplusplus
}
#endif
