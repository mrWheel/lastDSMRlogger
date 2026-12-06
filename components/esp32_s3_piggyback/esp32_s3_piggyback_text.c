//-- FreeType text engine for the ESP32-S3 Piggyback component.
//--
//-- One FreeType library instance owns the Regular face (DejaVu Sans Mono
//-- by default, flash-embedded or opened from a mounted VFS path). Every
//-- public text entry point of the component routes through this engine.
//-- The public size is the exact cell height in physical TFT pixels: for
//-- each height the engine calibrates the largest hinted pixel size whose
//-- rendered ink (accents, descenders and the fallback glyph included) fits
//-- the cell, records the baseline placement and the monospaced advance,
//-- and reuses that mapping for drawing.
//-- Glyphs are rasterised hinted monochrome (FT_LOAD_TARGET_MONO and
//-- FT_RENDER_MODE_MONO) and painted as opaque RGB565 through the shared
//-- chunked DMA transfer path.

#include "esp32_s3_piggyback_text.h"
#include "esp32_s3_piggyback_internal.h"
#include "esp32_s3_piggyback_port.h"
#include "freetype/freetype.h"
#include <limits.h>

#if CONFIG_TFT_EC11_FONT_EMBED
//-- Linker-provided flash-mapped copies of the assets embedded by the
//-- component's CMakeLists.txt. FT_New_Memory_Face() reads them in place;
//-- they stay valid for the whole face lifetime.
extern const uint8_t tft_font_embed_regular_start[] asm("_binary_dejavu_sans_mono_regular_start");
extern const uint8_t tft_font_embed_regular_end[] asm("_binary_dejavu_sans_mono_regular_end");
#endif

//-- Lowest pixel size the calibration search tries; below it the declared
//-- repertoire stops being readable and the size is reported unsupported.
#define TEXT_MIN_PPEM 4

//-- The pixel heights the public pixel-height API exposes (from the public
//-- header); every other requestable height snaps up to the next one.
static const int s_supported_heights[TFT_EC11_FONT_HEIGHT_COUNT_PX] = TFT_EC11_FONT_HEIGHTS_PX;

//-- Snap one requestable pixel height to the smallest exposed height at or
//-- above it: 12..15 -> 16, 21 -> 22, 23 -> 24, 25 -> 26, 27..29 -> 30.
//-- Callers validate the request range (TFT_EC11_FONT_MIN_HEIGHT_PX..
//-- TFT_EC11_FONT_MAX_HEIGHT_PX) first; the -1 result only guards a future
//-- range/table mismatch and is reported as ESP_ERR_INVALID_ARG.
static int text_snap_height(int height_px)
{
  for (int i = 0; i < TFT_EC11_FONT_HEIGHT_COUNT_PX; i++)
  {
    if (s_supported_heights[i] >= height_px)
    {
      return s_supported_heights[i];
    }
  }
  return -1;
}

//-- Declared repertoire: printable ASCII plus the Dutch accented Latin
//-- letters and the UI symbols listed in the component README. Anything
//-- outside this set (and anything malformed) renders the fallback box.
#define TEXT_ASCII_FIRST 0x20
#define TEXT_ASCII_LAST 0x7E
#define TEXT_ASCII_COUNT (TEXT_ASCII_LAST - TEXT_ASCII_FIRST + 1)

static const uint32_t s_extra_repertoire[] = {
    0x00B0,                                         //-- degree sign
    0x20AC,                                         //-- euro sign
    0x00C0, 0x00C1, 0x00C2, 0x00C3, 0x00C4, 0x00C5, //-- A accents
    0x00C7, 0x00C8, 0x00C9, 0x00CA, 0x00CB,         //-- C cedilla, E accents
    0x00CC, 0x00CD, 0x00CE, 0x00CF,                 //-- I accents
    0x00D1,                                         //-- N tilde
    0x00D2, 0x00D3, 0x00D4, 0x00D5, 0x00D6,         //-- O accents
    0x00D9, 0x00DA, 0x00DB, 0x00DC, 0x00DD,         //-- U accents, Y acute
    0x00E0, 0x00E1, 0x00E2, 0x00E3, 0x00E4, 0x00E5, //-- lowercase a accents
    0x00E7, 0x00E8, 0x00E9, 0x00EA, 0x00EB,         //-- c cedilla, e accents
    0x00EC, 0x00ED, 0x00EE, 0x00EF,                 //-- i accents
    0x00F1,                                         //-- n tilde
    0x00F2, 0x00F3, 0x00F4, 0x00F5, 0x00F6,         //-- o accents
    0x00F9, 0x00FA, 0x00FB, 0x00FC, 0x00FD          //-- u accents, y acute
};
#define TEXT_EXTRA_COUNT ((int)(sizeof(s_extra_repertoire) / sizeof(s_extra_repertoire[0])))

typedef struct
{
  const char* path;      //-- absolute path on an already-mounted VFS, or NULL
  const uint8_t* memory; //-- flash-mapped TTF bytes, or NULL
  size_t memory_length;  //-- length of memory
} text_source_t;

typedef struct
{
  bool valid;
  int key_advance; //-- fixed advance the mapping was calibrated for (0 = auto)
  int ppem;        //-- chosen hinted pixel size (FT_Set_Pixel_Sizes height)
  int advance;     //-- natural cell advance including the spacing column
  int ascent;      //-- cell rows up to and including the baseline row
  int descent;     //-- cell rows below the baseline
} text_size_entry_t;

static FT_Library s_library;
static FT_Face s_face[TFT_EC11_FONT_STYLE_COUNT];
static text_source_t s_source[TFT_EC11_FONT_STYLE_COUNT];
static text_size_entry_t s_size_cache[TFT_EC11_FONT_STYLE_COUNT][TFT_TEXT_MAX_HEIGHT_PX + 1];
static piggy_lock_t s_lock;

static uint16_t swap16(uint16_t color)
{
  return (uint16_t)((color >> 8) | (color << 8));
}

//-- Serialise every face, glyph slot and cache access. The lock is created
//-- on first use; applications initialise the engine through
//-- tft_ec11_init() (or piggy_text_init()) before starting drawing tasks.
static bool engineLock(void)
{
  if (!s_lock)
  {
    s_lock = piggyLockCreate();
    if (!s_lock)
    {
      PIGGY_LOGE("font: out of memory creating lock");
      return false;
    }
  }
  piggyLockTake(s_lock);
  return true;
}

static void engineUnlock(void)
{
  if (s_lock)
  {
    piggyLockGive(s_lock);
  }
}

//-- True when cp lies in the declared repertoire.
static bool code_point_supported(uint32_t cp)
{
  if (cp >= TEXT_ASCII_FIRST && cp <= TEXT_ASCII_LAST)
  {
    return true;
  }
  for (int i = 0; i < TEXT_EXTRA_COUNT; i++)
  {
    if (s_extra_repertoire[i] == cp)
    {
      return true;
    }
  }
  return false;
}

//-- Decode one code point from UTF-8 text. Valid 2-byte and 3-byte
//-- sequences decode to their code point; malformed bytes and 4-byte
//-- sequences consume a single byte and return 0 (the documented fallback
//-- marker), one glyph per offending lead byte, exactly as the measurement
//-- path counts them.
static uint32_t decode_code_point(const char* text, size_t length, size_t* index)
{
  const unsigned char* bytes = (const unsigned char*)text;
  unsigned char lead = bytes[*index];
  if (lead < 0x80)
  {
    (*index)++;
    return lead;
  }
  if (lead >= 0xC2 && lead <= 0xDF && *index + 1 < length && (bytes[*index + 1] & 0xC0) == 0x80)
  {
    uint32_t cp = (uint32_t)(((lead & 0x1F) << 6) | (bytes[*index + 1] & 0x3F));
    (*index) += 2;
    return cp;
  }
  if (lead >= 0xE0 && lead <= 0xEF && *index + 2 < length && (bytes[*index + 1] & 0xC0) == 0x80 &&
      (bytes[*index + 2] & 0xC0) == 0x80)
  {
    uint32_t cp = (uint32_t)(((lead & 0x0F) << 12) | ((bytes[*index + 1] & 0x3F) << 6) |
                             (bytes[*index + 2] & 0x3F));
    (*index) += 3;
    return cp;
  }
  (*index)++;
  return 0;
}

static void invalidate_caches(void)
{
  memset(s_size_cache, 0, sizeof(s_size_cache));
}

static esp_err_t ensure_context(void)
{
  if (!s_library)
  {
    if (FT_Init_FreeType(&s_library) != 0)
    {
      s_library = NULL;
      PIGGY_LOGE("font: FreeType library initialisation failed");
      return ESP_FAIL;
    }
  }
  return ESP_OK;
}

#if CONFIG_TFT_EC11_FONT_EMBED
static esp_err_t open_embedded_face(FT_Face* out)
{
  const uint8_t* start = tft_font_embed_regular_start;
  const uint8_t* end = tft_font_embed_regular_end;
  long length = (long)(end - start);
  if (length <= 0)
  {
    return ESP_ERR_INVALID_SIZE;
  }
  if (FT_New_Memory_Face(s_library, start, length, 0, out) != 0)
  {
    return ESP_FAIL;
  }
  return ESP_OK;
}
#endif

//-- Open one style's face: the configured file or memory asset, falling back
//-- to the embedded face of the same style when one is configured. The
//-- face's fixed-width flag is checked; actual advances are validated during
//-- calibration.
static esp_err_t open_face(int style, FT_Face* out)
{
  const text_source_t* src = &s_source[style];
  FT_Error err = 1;
  FT_Face face = NULL;

  if (src->path)
  {
    err = FT_New_Face(s_library, src->path, 0, &face);
    if (err != 0)
    {
      PIGGY_LOGW("font: style %d cannot open '%s' (error %d)", style, src->path, err);
    }
  }
  else if (src->memory)
  {
    if (src->memory_length == 0 || src->memory_length > LONG_MAX)
    {
      return ESP_ERR_INVALID_ARG;
    }
    err = FT_New_Memory_Face(s_library, src->memory, (FT_Long)src->memory_length, 0, &face);
    if (err != 0)
    {
      PIGGY_LOGW("font: style %d cannot open memory asset of %u bytes (error %d)", style,
                 (unsigned)src->memory_length, err);
    }
  }
#if CONFIG_TFT_EC11_FONT_EMBED
  //-- A missing, corrupt or incompatible file falls back to the embedded
  //-- face.
  if (err != 0)
  {
    esp_err_t e = open_embedded_face(&face);
    if (e != ESP_OK)
    {
      PIGGY_LOGE("font: style %d has no readable asset (embedded fallback did not open)", style);
      return (src->path || src->memory) ? ESP_ERR_NOT_FOUND : e;
    }
    if (src->path || src->memory)
    {
      PIGGY_LOGW("font: style %d using embedded face as fallback", style);
    }
  }
#else
  if (err != 0)
  {
    PIGGY_LOGE("font: style %d has no readable asset and embedded fonts are disabled", style);
    return ESP_ERR_NOT_FOUND;
  }
#endif

  if (!(face->face_flags & FT_FACE_FLAG_FIXED_WIDTH))
  {
    FT_Done_Face(face);
    PIGGY_LOGE("font: style %d asset is not a fixed-width family", style);
    return ESP_ERR_NOT_SUPPORTED;
  }
  *out = face;
  return ESP_OK;
}

//-- Open (once) and return the face of a style.
static esp_err_t ensure_face(int style, FT_Face* out)
{
  esp_err_t e = ensure_context();
  if (e != ESP_OK)
  {
    return e;
  }
  if (!s_face[style])
  {
    e = open_face(style, &s_face[style]);
    if (e != ESP_OK)
    {
      s_face[style] = NULL;
      return e;
    }
  }
  *out = s_face[style];
  return ESP_OK;
}

//-- Rasterise one code point hinted monochrome. Returns false when the face
//-- has no glyph for the code point or FreeType failed. The bitmap buffer
//-- belongs to the face's glyph slot and is only valid until the next load.
static bool load_glyph(FT_Face face, uint32_t cp, FT_Bitmap* out_bits, int* out_top, int* out_left,
                       int* out_advance)
{
  if (FT_Load_Char(face, (FT_ULong)cp, FT_LOAD_TARGET_MONO) != 0)
  {
    return false;
  }
  FT_GlyphSlot slot = face->glyph;
  if (FT_Render_Glyph(slot, FT_RENDER_MODE_MONO) != 0)
  {
    return false;
  }
  *out_bits = slot->bitmap;
  *out_top = slot->bitmap_top;
  *out_left = slot->bitmap_left;
  *out_advance = (int)(slot->advance.x >> 6);
  return true;
}

//-- Calibrate (and cache) the size mapping of one style for an exact cell
//-- height. fixed_advance_px > 0 is the legacy compatibility mode: the
//-- mapping must fit that established advance. With 0 the engine derives the
//-- natural advance.
static esp_err_t calibrate(int style, int cell_height_px, int fixed_advance_px,
                           const text_size_entry_t** out)
{
  if (cell_height_px < TFT_TEXT_MIN_HEIGHT_PX || cell_height_px > TFT_TEXT_MAX_HEIGHT_PX)
  {
    return ESP_ERR_INVALID_ARG;
  }
  text_size_entry_t* entry = &s_size_cache[style][cell_height_px];
  if (entry->valid && entry->key_advance == fixed_advance_px)
  {
    *out = entry;
    return ESP_OK;
  }

  FT_Face face = NULL;
  esp_err_t e = ensure_face(style, &face);
  if (e != ESP_OK)
  {
    return e;
  }

  for (int ppem = cell_height_px; ppem >= TEXT_MIN_PPEM; ppem--)
  {
    if (FT_Set_Pixel_Sizes(face, 0, (FT_UInt)ppem) != 0)
    {
      continue;
    }
    int ink_top = 0, ink_bottom = 0, min_left = 0, max_right = 0, max_advance = 0,
        advance_seen = -1;
    bool uniform = true, font_error = false;

    //-- Render the declared repertoire; a face that cannot render any of it
    //-- is rejected outright rather than silently unsupported at draw time.
    for (int ci = 0; ci < TEXT_ASCII_COUNT + TEXT_EXTRA_COUNT; ci++)
    {
      uint32_t cp = (ci < TEXT_ASCII_COUNT) ? (uint32_t)(TEXT_ASCII_FIRST + ci)
                                            : s_extra_repertoire[ci - TEXT_ASCII_COUNT];
      FT_Bitmap bits;
      int top = 0, left = 0, advance = 0;
      if (!load_glyph(face, cp, &bits, &top, &left, &advance))
      {
        PIGGY_LOGE("font: style %d cannot render U+%04X at %d px (asset incomplete?)", style,
                   (unsigned)cp, ppem);
        font_error = true;
        break;
      }
      if (advance <= 0)
      {
        font_error = true;
        break;
      }
      if (advance_seen < 0)
      {
        advance_seen = advance;
      }
      else if (advance != advance_seen)
      {
        uniform = false;
      }
      if (advance > max_advance)
      {
        max_advance = advance;
      }
      if (bits.width > 0)
      {
        //-- FreeType convention: row r occupies the band
        //-- [top - 1 - r, top - r). The highest lit band above the baseline
        //-- is therefore top - 1 (ink_top = top), and the lowest band below
        //-- it starts at top - rows (negative = descender rows).
        if (top > ink_top)
        {
          ink_top = top;
        }
        if (top - (int)bits.rows < ink_bottom)
        {
          ink_bottom = top - (int)bits.rows;
        }
        if (left < min_left)
        {
          min_left = left;
        }
        if (left + (int)bits.width > max_right)
        {
          max_right = left + (int)bits.width;
        }
      }
    }
    if (font_error)
    {
      return ESP_ERR_NOT_SUPPORTED;
    }
    if (!uniform)
    {
      PIGGY_LOGE("font: style %d asset is not monospaced (advance varies at %d px)", style, ppem);
      return ESP_ERR_NOT_SUPPORTED;
    }

    int ink_rows = ink_top - ink_bottom;
    int shift = (min_left < 0) ? -min_left : 0;
    if (ink_rows < 1 || ink_rows > cell_height_px)
    {
      continue;
    }
    int advance;
    if (fixed_advance_px > 0)
    {
      //-- Compatibility mode keeps the established advance; the ink may
      //-- consume the spacing column in these tight legacy cells but must
      //-- not spill outside the cell (adjacent glyph ink never overlaps:
      //-- a glyph's ink always starts at its own column 0 or further).
      if (max_right + shift > fixed_advance_px)
      {
        continue;
      }
      advance = fixed_advance_px;
    }
    else
    {
      int needed = (max_right + shift > max_advance) ? (max_right + shift) : max_advance;
      advance = needed + 1; //-- the advance includes the spacing column
      if (advance > INT8_MAX)
      {
        continue;
      }
    }

    int slack = cell_height_px - ink_rows;
    entry->valid = true;
    entry->key_advance = fixed_advance_px;
    entry->ppem = ppem;
    entry->advance = advance;
    entry->ascent = ink_top + (slack + 1) / 2;
    entry->descent = cell_height_px - entry->ascent;
    *out = entry;
    return ESP_OK;
  }

  PIGGY_LOGE("font: style %d has no readable mapping into cell %d px advance %d px", style,
             cell_height_px, fixed_advance_px);
  return ESP_ERR_NOT_SUPPORTED;
}

//-- Size mapping of a pixel height for the public API: the requested style
//-- calibrates and its natural advance is the reported advance.
static esp_err_t layout_auto(int style, int cell_height_px, const text_size_entry_t** out,
                             int* advance_out)
{
  const text_size_entry_t* entry = NULL;
  esp_err_t e = calibrate(style, cell_height_px, 0, &entry);
  if (e != ESP_OK)
  {
    return e;
  }
  *out = entry;
  *advance_out = entry->advance;
  return ESP_OK;
}

static void close_faces_locked(void)
{
  for (int style = 0; style < TFT_EC11_FONT_STYLE_COUNT; style++)
  {
    if (s_face[style])
    {
      FT_Done_Face(s_face[style]);
      s_face[style] = NULL;
    }
  }
  invalidate_caches();
}

esp_err_t piggy_text_init(void)
{
  if (!engineLock())
  {
    return ESP_ERR_NO_MEM;
  }
  esp_err_t e = ensure_context();
  engineUnlock();
  return e;
}

//-- Release faces before the library, as FreeType requires.
void piggy_text_deinit(void)
{
  if (!s_lock)
  {
    return;
  }
  piggyLockTake(s_lock);
  close_faces_locked();
  if (s_library)
  {
    FT_Done_FreeType(s_library);
    s_library = NULL;
  }
  piggyLockGive(s_lock);
}

esp_err_t piggy_text_set_source(tft_ec11_font_style_t style, const tft_ec11_font_source_t* source)
{
  if ((unsigned)style >= TFT_EC11_FONT_STYLE_COUNT)
  {
    return ESP_ERR_INVALID_ARG;
  }
  bool is_file = source && source->vfs_path;
  bool is_memory = source && source->memory_bytes;
  if (source && (is_file == is_memory))
  {
    //-- exactly one of vfs_path / memory_bytes must be set
    return ESP_ERR_INVALID_ARG;
  }
  if (is_memory && (source->memory_length == 0 || source->memory_length > LONG_MAX))
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (!engineLock())
  {
    return ESP_ERR_NO_MEM;
  }
  esp_err_t e = ensure_context();
  if (e == ESP_OK)
  {
    text_source_t previous = s_source[style];
    FT_Face previous_face = s_face[style];
    s_face[style] = NULL;
    s_source[style].path = is_file ? source->vfs_path : NULL;
    s_source[style].memory = is_memory ? source->memory_bytes : NULL;
    s_source[style].memory_length = is_memory ? source->memory_length : 0;
    if (previous_face)
    {
      FT_Done_Face(previous_face);
    }
    invalidate_caches();
    //-- Validate eagerly so a bad asset is reported at configuration time;
    //-- opening stays lazy when the style is not used yet.
    FT_Face probe = NULL;
    esp_err_t opened = open_face(style, &probe);
    if (opened == ESP_OK)
    {
      FT_Done_Face(probe);
    }
    else
    {
      s_source[style] = previous;
      s_face[style] = previous_face;
      e = opened;
    }
  }
  engineUnlock();
  return e;
}

esp_err_t piggy_text_metrics(int height_px, tft_ec11_font_style_t style,
                             tft_ec11_font_metrics_t* out)
{
  if (!out || (unsigned)style >= TFT_EC11_FONT_STYLE_COUNT)
  {
    return ESP_ERR_INVALID_ARG;
  }
  if (height_px < TFT_EC11_FONT_MIN_HEIGHT_PX || height_px > TFT_EC11_FONT_MAX_HEIGHT_PX)
  {
    return ESP_ERR_INVALID_ARG;
  }
  int snapped = text_snap_height(height_px);
  if (snapped < 0)
  {
    return ESP_ERR_INVALID_ARG;
  }
  height_px = snapped;
  if (!engineLock())
  {
    return ESP_ERR_NO_MEM;
  }
  const text_size_entry_t* entry = NULL;
  int advance = 0;
  esp_err_t e = layout_auto(style, height_px, &entry, &advance);
  if (e == ESP_OK)
  {
    out->advance_px = (uint8_t)advance;
    out->ascent_px = (uint8_t)entry->ascent;
    out->descent_px = (uint8_t)entry->descent;
    out->cell_height_px = (uint8_t)(entry->ascent + entry->descent);
  }
  engineUnlock();
  return e;
}

esp_err_t piggy_text_measure(const char* text, int cell_height_px, tft_ec11_font_style_t style,
                             int fixed_advance_px, size_t* glyph_count, int* width_px)
{
  if (!text || (unsigned)style >= TFT_EC11_FONT_STYLE_COUNT || fixed_advance_px < 0 ||
      fixed_advance_px > INT8_MAX)
  {
    return ESP_ERR_INVALID_ARG;
  }
  if (fixed_advance_px == 0)
  {
    //-- Public pixel-height path: requestable range, snapped up to the next
    //-- exposed size (12..15 -> 16, 21 -> 22, 23 -> 24, 25 -> 26, 27..29 -> 30).
    if (cell_height_px < TFT_EC11_FONT_MIN_HEIGHT_PX ||
        cell_height_px > TFT_EC11_FONT_MAX_HEIGHT_PX)
    {
      return ESP_ERR_INVALID_ARG;
    }
    int snapped = text_snap_height(cell_height_px);
    if (snapped < 0)
    {
      return ESP_ERR_INVALID_ARG;
    }
    cell_height_px = snapped;
  }
  else if (cell_height_px < TFT_TEXT_MIN_HEIGHT_PX || cell_height_px > TFT_TEXT_MAX_HEIGHT_PX)
  {
    //-- Legacy compatibility mode: engine-internal cell range.
    return ESP_ERR_INVALID_ARG;
  }
  if (!engineLock())
  {
    return ESP_ERR_NO_MEM;
  }
  const text_size_entry_t* entry = NULL;
  int advance = 0;
  esp_err_t e;
  if (fixed_advance_px > 0)
  {
    e = calibrate(style, cell_height_px, fixed_advance_px, &entry);
    advance = fixed_advance_px;
  }
  else
  {
    e = layout_auto(style, cell_height_px, &entry, &advance);
  }
  if (e == ESP_OK)
  {
    size_t length = strlen(text), index = 0, count = 0;
    while (index < length)
    {
      decode_code_point(text, length, &index);
      count++;
    }
    if (glyph_count)
    {
      *glyph_count = count;
    }
    if (width_px)
    {
      if (count > (size_t)INT32_MAX / (unsigned)advance)
      {
        e = ESP_ERR_INVALID_ARG;
      }
      else
      {
        *width_px = (int)count * advance;
      }
    }
  }
  engineUnlock();
  return e;
}

int piggy_text_glyph_source_count(int height_px)
{
  return (height_px >= TFT_EC11_FONT_MIN_HEIGHT_PX && height_px <= TFT_EC11_FONT_MAX_HEIGHT_PX) ? 1
                                                                                                : 0;
}

//-- One decoded glyph positioned for drawing.
typedef struct
{
  uint32_t code_point;
  bool fallback; //-- unsupported/malformed: draw the hollow box
  int rows, width, pitch, top, left, shift;
  const uint8_t* bits; //-- packed monochrome rows (MSB left), NULL until filled
} draw_glyph_t;

//-- Paint one monochrome glyph of packed bits into the compose buffer. The
//-- glyph's baseline row maps to cell_top_row (an absolute screen row).
static void overlay_glyph(uint16_t* buf, int cx0, int cw, int chunk_y0, int chunk_rows, int cell_x,
                          int cell_top_row, const draw_glyph_t* glyph, uint16_t foreground_sw)
{
  for (int r = 0; r < glyph->rows; r++)
  {
    int sy = cell_top_row + r;
    int row_in_chunk = sy - chunk_y0;
    if (row_in_chunk < 0 || row_in_chunk >= chunk_rows)
    {
      continue;
    }
    const uint8_t* row_bits = glyph->bits + (ptrdiff_t)r * glyph->pitch;
    for (int col = 0; col < glyph->width; col++)
    {
      if (!(row_bits[col >> 3] & (uint8_t)(0x80 >> (col & 7))))
      {
        continue;
      }
      int col_in_chunk = cell_x + glyph->left + glyph->shift + col - cx0;
      if (col_in_chunk < 0 || col_in_chunk >= cw)
      {
        continue;
      }
      buf[(ptrdiff_t)row_in_chunk * cw + col_in_chunk] = foreground_sw;
    }
  }
}

//-- Documented fallback for unsupported or malformed input: a hollow 1 px
//-- box inset one pixel from the cell edges.
static void overlay_fallback_box(uint16_t* buf, int cx0, int cw, int chunk_y0, int chunk_rows,
                                 int cell_x, int cell_y, int advance, int cell_height_px,
                                 uint16_t foreground_sw)
{
  for (int r = 1; r <= cell_height_px - 2; r++)
  {
    int row_in_chunk = cell_y + r - chunk_y0;
    if (row_in_chunk < 0 || row_in_chunk >= chunk_rows)
    {
      continue;
    }
    for (int c = 1; c <= advance - 2; c++)
    {
      if (r != 1 && r != cell_height_px - 2 && c != 1 && c != advance - 2)
      {
        continue;
      }
      int col_in_chunk = cell_x + c - cx0;
      if (col_in_chunk < 0 || col_in_chunk >= cw)
      {
        continue;
      }
      buf[(ptrdiff_t)row_in_chunk * cw + col_in_chunk] = foreground_sw;
    }
  }
}

esp_err_t piggy_text_draw(int x, int y, const char* text, size_t slots, int cell_height_px,
                          int fixed_advance_px, tft_ec11_font_style_t style, uint16_t background,
                          uint16_t foreground)
{
  if (!text || !slots || (unsigned)style >= TFT_EC11_FONT_STYLE_COUNT || fixed_advance_px < 0 ||
      fixed_advance_px > INT8_MAX)
  {
    return ESP_ERR_INVALID_ARG;
  }
  if (fixed_advance_px == 0)
  {
    //-- Public pixel-height path: requestable range, snapped up to the next
    //-- exposed size (12..15 -> 16, 21 -> 22, 23 -> 24, 25 -> 26, 27..29 -> 30).
    if (cell_height_px < TFT_EC11_FONT_MIN_HEIGHT_PX ||
        cell_height_px > TFT_EC11_FONT_MAX_HEIGHT_PX)
    {
      return ESP_ERR_INVALID_ARG;
    }
    int snapped = text_snap_height(cell_height_px);
    if (snapped < 0)
    {
      return ESP_ERR_INVALID_ARG;
    }
    cell_height_px = snapped;
  }
  else if (cell_height_px < TFT_TEXT_MIN_HEIGHT_PX || cell_height_px > TFT_TEXT_MAX_HEIGHT_PX)
  {
    //-- Legacy compatibility mode: engine-internal cell range.
    return ESP_ERR_INVALID_ARG;
  }
  if (!engineLock())
  {
    return ESP_ERR_NO_MEM;
  }

  //-- Resolve the size mapping and every arithmetic guard before issuing
  //-- any transfer.
  const text_size_entry_t* entry = NULL;
  int advance = 0;
  esp_err_t e;
  if (fixed_advance_px > 0)
  {
    e = calibrate(style, cell_height_px, fixed_advance_px, &entry);
    advance = fixed_advance_px;
  }
  else
  {
    e = layout_auto(style, cell_height_px, &entry, &advance);
  }
  if (e != ESP_OK)
  {
    engineUnlock();
    return e;
  }
  if (slots > (size_t)INT32_MAX / (unsigned)advance)
  {
    engineUnlock();
    return ESP_ERR_INVALID_ARG;
  }
  const int total_w = (int)slots * advance;

  FT_Face face = NULL;
  e = ensure_face(style, &face);
  if (e != ESP_OK)
  {
    engineUnlock();
    return e;
  }

  //-- The face carries one shared pixel size; calibrate sets it as a side
  //-- effect but a cached entry does not, so pin the calibrated ppem here
  //-- before any glyph is loaded (a cached draw after other heights were
  //-- calibrated would otherwise rasterise at the last size that ran).
  if (FT_Set_Pixel_Sizes(face, 0, (FT_UInt)entry->ppem) != 0)
  {
    engineUnlock();
    return ESP_ERR_NOT_SUPPORTED;
  }

  const int screen_w = piggy_display_width();
  const int screen_h = piggy_display_height();

  //-- Opaque background over exactly the cells the draw occupies; the
  //-- clipped transfer path reports empty or fully off-screen rectangles
  //-- like every existing entry point.
  e = piggy_fill_rect(x, y, total_w, cell_height_px, background);
  if (e != ESP_OK)
  {
    engineUnlock();
    return e;
  }

  size_t length = strlen(text);
  size_t byte_index = 0;
  size_t first_index = 0;
  if (x < 0)
  {
    //-- Glyphs fully left of the screen produce no pixels; skip their bytes
    //-- so the visible glyphs still decode from the right offset.
    int64_t skip = ((int64_t)-x) / advance;
    if (skip > (int64_t)slots)
    {
      skip = (int64_t)slots;
    }
    first_index = (size_t)skip;
    for (size_t i = 0; i < first_index && byte_index < length; i++)
    {
      decode_code_point(text, length, &byte_index);
    }
  }

  //-- Decode the visible glyphs (bounded by the screen width, never by a
  //-- scale-proportional allocation).
  draw_glyph_t* glyphs = NULL;
  size_t glyph_count = 0, capacity = 0;
  uint8_t* raster_scratch = NULL;
  int64_t pen = (int64_t)x + (int64_t)first_index * advance;
  for (size_t i = first_index; i < slots; i++)
  {
    if (pen >= screen_w)
    {
      break;
    }
    if (glyph_count == capacity)
    {
      capacity = capacity ? capacity * 2 : 32;
      draw_glyph_t* grown = (draw_glyph_t*)piggyMalloc(capacity * sizeof(draw_glyph_t));
      if (!grown)
      {
        e = ESP_ERR_NO_MEM;
        break;
      }
      if (glyphs)
      {
        memcpy(grown, glyphs, glyph_count * sizeof(draw_glyph_t));
        piggyFree(glyphs);
      }
      glyphs = grown;
    }
    draw_glyph_t* glyph = &glyphs[glyph_count++];
    memset(glyph, 0, sizeof(*glyph));
    uint32_t cp = byte_index < length ? decode_code_point(text, length, &byte_index) : ' ';
    glyph->code_point = cp;
    glyph->fallback = (cp == 0) || !code_point_supported(cp);
    pen += advance;
  }
  if (e != ESP_OK)
  {
    piggyFree(glyphs);
    engineUnlock();
    return e;
  }

  //-- Copy the rasterised bitmaps so they survive the next glyph load (the
  //-- glyph slot belongs to FreeType). If the scratch buffer cannot be
  //-- allocated the compose pass re-loads glyphs on demand instead.
  size_t raster_needed = 0;
  for (size_t i = 0; i < glyph_count; i++)
  {
    if (glyphs[i].fallback)
    {
      continue;
    }
    FT_Bitmap bits;
    int top, left, adv;
    if (!load_glyph(face, glyphs[i].code_point, &bits, &top, &left, &adv))
    {
      glyphs[i].fallback = true;
      continue;
    }
    raster_needed += (size_t)bits.pitch * bits.rows;
  }
  if (raster_needed)
  {
    raster_scratch = (uint8_t*)piggyMalloc(raster_needed);
  }
  if (raster_scratch)
  {
    size_t offset = 0;
    for (size_t i = 0; i < glyph_count; i++)
    {
      if (glyphs[i].fallback)
      {
        continue;
      }
      FT_Bitmap bits;
      int top, left, adv;
      if (!load_glyph(face, glyphs[i].code_point, &bits, &top, &left, &adv))
      {
        glyphs[i].fallback = true;
        continue;
      }
      glyphs[i].rows = (int)bits.rows;
      glyphs[i].width = (int)bits.width;
      glyphs[i].pitch = (int)bits.pitch;
      glyphs[i].top = top;
      glyphs[i].left = left;
      glyphs[i].shift = (left < 0) ? -left : 0;
      for (int r = 0; r < glyphs[i].rows; r++)
      {
        memcpy(raster_scratch + offset + (size_t)r * glyphs[i].pitch,
               bits.buffer + (ptrdiff_t)r * bits.pitch, (size_t)glyphs[i].pitch);
      }
      glyphs[i].bits = raster_scratch + offset;
      offset += (size_t)glyphs[i].pitch * glyphs[i].rows;
    }
  }

  //-- Compose the clipped text rectangle (opaque background plus glyph
  //-- pixels) into the shared DMA chunk buffer and transfer it in bounded
  //-- chunks through the existing completion mechanism.
  int cx0 = (x < 0) ? 0 : (x < screen_w ? x : screen_w);
  int64_t right = (int64_t)x + total_w;
  int cx1 = (right > screen_w) ? screen_w : (right > 0 ? (int)right : 0);
  int cy0 = (y < 0) ? 0 : (y < screen_h ? y : screen_h);
  int64_t bottom = (int64_t)y + cell_height_px;
  int cy1 = (bottom > screen_h) ? screen_h : (bottom > 0 ? (int)bottom : 0);

  const uint16_t background_sw = swap16(background);
  const uint16_t foreground_sw = swap16(foreground);

  if (e == ESP_OK && cx1 > cx0 && cy1 > cy0 && glyph_count > 0)
  {
    e = piggy_text_chunk_begin();
    if (e == ESP_OK)
    {
      uint16_t* buf = piggy_text_chunk_buffer();
      if (!buf)
      {
        e = ESP_ERR_NO_MEM;
      }
      else
      {
        int cw = cx1 - cx0;
        for (int chunk_y = cy0; chunk_y < cy1 && e == ESP_OK;
             chunk_y += TFT_EC11_TRANSFER_CHUNK_ROWS)
        {
          int rows = cy1 - chunk_y;
          if (rows > TFT_EC11_TRANSFER_CHUNK_ROWS)
          {
            rows = TFT_EC11_TRANSFER_CHUNK_ROWS;
          }
          for (int i = 0; i < cw * rows; i++)
          {
            buf[i] = background_sw;
          }
          for (size_t gi = 0; gi < glyph_count; gi++)
          {
            draw_glyph_t* glyph = &glyphs[gi];
            int cell_x = (int)((int64_t)x + (int64_t)(first_index + gi) * advance);
            if (glyph->fallback)
            {
              overlay_fallback_box(buf, cx0, cw, chunk_y, rows, cell_x, y, advance, cell_height_px,
                                   foreground_sw);
              continue;
            }
            bool cached = (glyph->bits != NULL);
            if (!cached)
            {
              //-- Uncached path: reload this glyph for every chunk (the
              //-- slot buffer stays valid while no other load runs).
              FT_Bitmap bits;
              int top, left, adv;
              if (!load_glyph(face, glyph->code_point, &bits, &top, &left, &adv))
              {
                continue;
              }
              glyph->rows = (int)bits.rows;
              glyph->width = (int)bits.width;
              glyph->pitch = (int)bits.pitch;
              glyph->top = top;
              glyph->left = left;
              glyph->shift = (left < 0) ? -left : 0;
              glyph->bits = bits.buffer;
            }
            //-- FreeType row convention: row r occupies the band
            //-- [top - 1 - r, top - r); the cell's baseline row (ascent - 1)
            //-- is the last row the cell uses above the baseline, so row r
            //-- maps to screen row y + ascent - top + r.
            overlay_glyph(buf, cx0, cw, chunk_y, rows, cell_x, y + entry->ascent - glyph->top,
                          glyph, foreground_sw);
            if (!cached)
            {
              glyph->bits = NULL;
            }
          }
          e = piggy_text_chunk_flush(cx0, chunk_y, cw, rows);
        }
      }
      piggy_text_chunk_end();
    }
  }

  piggyFree(raster_scratch);
  piggyFree(glyphs);
  engineUnlock();
  return e;
}
