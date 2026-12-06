//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_board.c - on-device TFT debug lines and user screens
//-- Date: 2026-12-06 · Build: 31
//--
//-- Everything is drawn through the documented API of the esp32_s3_piggyback
//-- component: tft_ec11_init once, then filled rectangles and fixed-width
//-- text. Every text on every screen is drawn through the component's
//-- FreeType pixel-height API in its Regular face (component v1.7.2:
//-- exposed cell sizes 16..30 px, no bold face any more).
//-- The component inputs are started so a small poll task can act on
//-- the AUX button, the encoder and the idle display time-out. Drawing is
//-- serialized with a mutex because WiFi callbacks, the receive task and the
//-- HTTP handlers all report state. Since component v1.7.2 every text
//-- renders through the FreeType engine, whose glyph rasterizer needs a
//-- deep call chain: only this poll task ever draws, external callers just
//-- store the state and request a redraw, so the rasterizer never runs on
//-- a foreign task stack.
//--
//-- Before the first accepted telegram the panel shows the four debug lines.
//-- When the power screens become active the screen is fully cleared first.
//-- Every screen starts with one light blue heading row carrying the screen
//-- name left aligned and the screen function right aligned in the 16 px
//-- face (the four power screens read IMPORT/EXPORT on the left and PHASE
//-- 1..3 or TOTAL on the right), and ends with a light blue status row in
//-- the 16 px face carrying the telegram and error counters; the body of
//-- every screen
//-- stays fully white with dark text. All screen text uses the component's
//-- FreeType pixel-height API (tft_ec11_draw_text_px, requestable heights
//-- 12..30 px snapping up to the exposed sizes 16..30 px). Nine
//-- screens exist: PHASE LOAD (one signed watt bar row per phase plus the
//-- total, the row header — channel label left, absolute current and voltage
//-- right — in the 16 px face, the watt value under the bar flanked by the
//-- bar scale labels in the 16 px face and the bar staying a few
//-- pixels away from both panel edges, its scale following the ladder
//-- 100..18000 W), one PHASE POWER screen per phase plus a TOTAL screen
//-- (each showing only the active direction of its channel: the word
//-- Import or Export in the 17 px face left aligned just under the heading
//-- row, the watts of that direction as the 30 px face value with the unit
//-- W behind it — the largest exposed face, stepping down only when the
//-- text would not fit — and the
//-- running cost of that channel's own flow (its kilowatts times the
//-- direction's price per kWh) as a plain frameless 16 px line above the
//-- status row) and three
//-- SYSTEM INFO screens (the device facts grouped in logical sections,
//-- every line title case in the 16 px face with the colons of a screen
//-- aligned on a shared label column; data never wraps — a line too long
//-- for the panel is clipped with a trailing ellipsis. The Reception
//-- screen shows the telegram counters plus the P1 country, profile and
//-- RX and TX polarity, the Meter & net screen the meter date, the meter
//-- time and the network SSID and IP, the Device screen the uptime and
//-- the firmware version).
//-- The rotary encoder is the only means to walk through all screens one by
//-- one; the AUX button never switches a screen. It wakes a dark panel and,
//-- like every other physical button action, restarts the idle time-out.
//-- After the configured
//-- idle time (loggerBoardSetDisplayTimeoutMinutes, mirrored by the SPA
//-- display settings) the backlight goes off; an AUX press lights the panel
//-- again and restarts the timer. Every event on any button restarts the
//-- timer, whether the panel is lit or dark.
//--
//-- The stored display mode (the settings view's "Piggyback board" /
//-- "No Display" toggle, applied through loggerBoardSetEnabled) decides
//-- whether the board is driven at all: with "No Display" the panel is
//-- never initialised, the backlight stays off and the board inputs never
//-- start, and every function here is a harmless no-op. The mode may
//-- switch at runtime in both directions.
//-- ==========================================================================

#include "logger_board.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp32_s3_piggyback.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "logger_control.h"

static const char* tag = "loggerBoard";

//-- Scale 2 gives a 12 by 16 pixel cell: 25 characters fit on the 320 pixel
//-- wide panel with a small left margin.
#define BOARD_FONT_SCALE 2
#define BOARD_CHARS_PER_LINE 25
#define BOARD_LEFT_X 4
#define BOARD_LINE_PITCH (8 * BOARD_FONT_SCALE)

#define BOARD_LINE_PARSER 1
#define BOARD_LINE_SCREEN 2
#define BOARD_LINE_P1 3
#define BOARD_LINE_WIFI 4
#define BOARD_LINE_IP 5

#define BOARD_TEXT_MAX 48

//-- The encoder and AUX-button task renders every screen on its own stack
//-- and, since component v1.7.2, is the single drawing context: every
//-- external caller only stores state and requests a redraw, so the deep
//-- FreeType text rendering never runs on a foreign task stack. The power
//-- views format watts and euro amounts with snprintf, which pulls in the
//-- newlib floating-point formatter with a deep call chain, and the
//-- pixel-height text API pulls in the FreeType glyph rasterizer, so the
//-- task needs a generous stack. The FreeType monochrome rasterizer alone
//-- puts a 16 KiB render pool on the calling stack (FT_RENDER_POOL_SIZE
//-- 16384 in ftraster.c: Long buffer[FT_MAX_BLACK_POOL] for every glyph
//-- whose pool estimate fits), so 8192 bytes corrupted the heap below the
//-- task instead of overflowing visibly; 24576 bytes leave ~4 KiB of
//-- margin over the ~20 KiB worst-case chain (raster pool + FreeType +
//-- engine + snprintf frames). The earlier 3072 bytes overflowed while
//-- drawing a PHASE POWER screen and the 4096 bytes of the parser receive
//-- task no longer hold the FreeType chain at all.
#define BOARD_INPUT_TASK_STACK_BYTES 24576

//-- --------------------------------------------------------------------------
//-- Power panel geometry (layout adapts to the panel orientation reported
//-- by the component: 320x240 landscape or 240x320 portrait)
//-- --------------------------------------------------------------------------

//-- Heading row (light blue, black screen name left aligned and the screen
//-- function right aligned), then four equal rows and, at the very bottom
//-- of every screen, a light blue status row carrying the accepted and
//-- rejected telegram counters; the body stays white.
//-- Within a row: header band and a centre-zero bar carrying its centre
//-- zero label; the watt value and the integer scale labels sit together at
//-- the bottom of the row. The heights
//-- add up exactly: header band 16 + bar 16 + watt row 16 = 48, the row
//-- height on the 240 pixel panel (240 - 24 - 24) / 4. Every face on the
//-- panel is at least 16 px, so the bar is as tall as its zero label and
//-- the white watt row never clips its bottom.
#define PANEL_NAME_H 24
#define PANEL_TITLE_H PANEL_NAME_H
#define PANEL_HEADER_H 16
#define PANEL_BAR_H 16
#define PANEL_WATT_H 16
#define PANEL_STATUS_H 24
#define PANEL_ROWS 4

#define PANEL_BAR_Y PANEL_HEADER_H
#define PANEL_EDGE_MARGIN 4

//-- The bar track and its fill keep this many pixels away from both panel
//-- edges, so a full-scale bar never touches the border of the screen.
#define PANEL_BAR_MARGIN 6

//-- All panel text uses the documented pixel-height API of the component:
//-- tft_ec11_draw_text_px() renders the DejaVu Sans Mono Regular face
//-- through FreeType at a requested cell height of 12..30 physical pixels,
//-- snapping up to the exposed sizes 16, 17, 18, 19, 20, 22, 24, 26 and
//-- 30 px; the cell is exactly that tall and the monospaced advance
//-- (including the spacing columns) comes from
//-- tft_ec11_get_font_metrics_px(). No face below 16 px exists any more,
//-- so every role sits on an exposed size: the heading row (screen name
//-- and function), the bar row headers (channel label, absolute current,
//-- voltage), the bar zero label, the scale labels beside the watt value,
//-- the row watt values, the phase power cost line, the system information
//-- lines and the status row all use the 16 px face, the phase power
//-- direction word the 17 px face and the phase power value the 30 px
//-- face — the largest exposed size, drawn for real instead of scaling a
//-- smaller strike. The component has no bold face any more (v1.7.2
//-- removed it); every text draws in Regular.
#define FONT_TITLE_PX 16
#define FONT_STAMP_PX 16
#define FONT_VALUE_PX 16
#define FONT_HEADER_ROW_PX 16
#define FONT_DIRECTION_PX 17

//-- The cost line and the system information screens share the 16 px
//-- face; the FreeType Regular face spells true lowercase at every
//-- exposed height, so "Cost kWh. EUR ..." reads exactly as written.
#define FONT_COST_PX 16

//-- The body lines of the system information screens use the 16 px face,
//-- so the title-case texts read as written; the heading and status rows
//-- stay the shared faces used on every screen.
#define FONT_SYSTEM_PX 16
#define FONT_WATT_PX 16

//-- Bar scale ladder: the smallest step that fits the largest absolute
//-- watt of the frame. The steps roughly double and stay on round numbers,
//-- from 100 W up to 18000 W, so the top step covers the theoretical
//-- maximum of a three-phase 25 A / 230 V connection (3 x 25 x 230 =
//-- 17250 W); frames above 18000 W stay on that step and frames below
//-- 100 W stay on the 100 W step.
//-- Published for the SPA realtime view so its bars scale identically to
//-- the panel (logger_board.h).
const uint16_t loggerPowerScales[LOGGER_POWER_SCALE_COUNT] = {100u,  200u,  400u,   800u,  1500u,
                                                              3000u, 6000u, 12000u, 18000u};

//-- Panel colours (RGB565). The heading and status rows of every screen are
//-- light blue with black text; the body stays white with dark text.
#define PANEL_HEADER_COLOR TFT_EC11_RGB565(43, 60, 94)
#define PANEL_HEADING_COLOR TFT_EC11_RGB565(150, 200, 225)
#define PANEL_BAR_BG TFT_EC11_RGB565(232, 232, 236)
#define PANEL_TICK_COLOR TFT_EC11_RGB565(90, 90, 98)
#define PANEL_CONSUME_COLOR TFT_EC11_RGB565(255, 59, 48)
#define PANEL_PRODUCE_COLOR TFT_EC11_RGB565(34, 160, 60)

//-- Screens after the first accepted telegram; the rotary encoder walks
//-- through them in this order and nothing else: the bar screen, one power
//-- screen per phase plus the total and three system information screens.
typedef enum
{
  BOARD_SCREEN_PHASE_LOAD = 0,
  BOARD_SCREEN_PHASE_POWER_1,
  BOARD_SCREEN_PHASE_POWER_2,
  BOARD_SCREEN_PHASE_POWER_3,
  BOARD_SCREEN_PHASE_POWER_TOTAL,
  BOARD_SCREEN_SYSTEM_1,
  BOARD_SCREEN_SYSTEM_2,
  BOARD_SCREEN_SYSTEM_3,
  BOARD_SCREEN_COUNT
} BoardScreen;

//-- Idle time-out used until the stored settings apply their own value.
#define BOARD_DISPLAY_TIMEOUT_DEFAULT_MINUTES 10u

//-- The firmware version travels through the application's read-only
//-- getter (see app_main.c), like the other components read it.
extern const char* getAppVersion(void);

#define BOARD_INPUT_QUEUE_LEN 16u

//-- Landscape rotations of the component: the assembled orientation is the
//-- Kconfig default (3); rotation 1 is that same landscape turned 180
//-- degrees, so the flip only swaps the vertical mirror.
#define BOARD_ROTATION_NORMAL 3u
#define BOARD_ROTATION_UPSIDE_DOWN 1u

typedef struct
{
  bool available;
  bool prepared;
  bool enabled;
  bool panelActive;
  bool rotationUpsideDown;
  SemaphoreHandle_t mutex;
  SemaphoreHandle_t teardownAck;

  //-- Serialises the bring-up and tear-down paths (web save, telnet command
  //-- and the deferred "No Display" boot tear-down can otherwise run them
  //-- at the same time from different tasks).
  SemaphoreHandle_t lifecycle;
  TaskHandle_t inputTask;
  BoardScreen currentScreen;
  bool screenOn;
  TickType_t lastActivityTick;

  //-- A redraw was requested by an external caller (a new boot line string,
  //-- a power snapshot or a rotation change); the board task renders it on
  //-- its own stack.
  bool redrawRequested;
  uint16_t displayTimeoutMinutes;
  loggerPowerSnapshot panel;
  char parserVersion[BOARD_TEXT_MAX];
  char screen[BOARD_TEXT_MAX];
  char p1Note[BOARD_TEXT_MAX];
  char wifiStatus[BOARD_TEXT_MAX];
  char wifiIp[BOARD_TEXT_MAX];
  char ssid[BOARD_TEXT_MAX];
  char ip[BOARD_TEXT_MAX];

  //-- Provider of the active tariff prices per kWh for the phase power
  //-- price boxes (installed by the application; see logger_board.h).
  loggerBoardTariffGetter tariffGetter;
} LoggerBoard;

static LoggerBoard board;

//-- Channel labels left of every bar row on the PHASE LOAD screen; the
//-- encoder pages further to the PHASE POWER screens for the full names.
static const char* const phaseLabels[PANEL_ROWS] = {"L1", "L2", "L3", "Total"};

//-- Heading names of the four power screens (one per phase plus the total).
static const char* const powerScreenNames[PANEL_ROWS] = {"PHASE 1", "PHASE 2", "PHASE 3", "TOTAL"};

static void drawLine(uint8_t row, const char* label, const char* value)
{
  char line[BOARD_CHARS_PER_LINE + 1];
  snprintf(line, sizeof line, "%s%s", label, value);

  tft_ec11_draw_text(BOARD_LEFT_X, (int)(row * BOARD_LINE_PITCH), BOARD_CHARS_PER_LINE, line);
}

static void refreshDebugLines(void)
{
  drawLine(BOARD_LINE_PARSER, "parser : ", board.parserVersion);
  drawLine(BOARD_LINE_SCREEN, "screen : ", board.screen);
  drawLine(BOARD_LINE_P1, "p1     : ", board.p1Note);
  drawLine(BOARD_LINE_WIFI, "wifi   : ", board.wifiStatus);
  drawLine(BOARD_LINE_IP, "ip     : ", board.wifiIp);
}

//-- --------------------------------------------------------------------------
//-- Power panel drawing
//-- --------------------------------------------------------------------------

//-- True colour for a signed watt value on the white screen body:
//-- consumption red, feed-in green and a measured zero black so it stays
//-- readable on white.
static uint16_t signedValueColor(float value)
{
  if (value < 0.0f)
  {
    return PANEL_CONSUME_COLOR;
  }

  if (value > 0.0f)
  {
    return PANEL_PRODUCE_COLOR;
  }

  return TFT_EC11_BLACK;
}

//-- Smallest ladder step that fits the largest absolute watt, so the bar
//-- scale follows the size of the consumption and feed-in of the frame.
//-- Also answers the scale for the SPA realtime view (logger_board.h).
uint16_t loggerBoardPickPowerScale(const loggerPowerSnapshot* snapshot)
{
  float maxAbs = 0.0f;
  const float values[PANEL_ROWS] = {snapshot->phaseWatts[0], snapshot->phaseWatts[1],
                                    snapshot->phaseWatts[2], snapshot->totalWatts};

  for (int index = 0; index < PANEL_ROWS; index++)
  {
    float magnitude = fabsf(values[index]);

    if (magnitude > maxAbs)
    {
      maxAbs = magnitude;
    }
  }

  for (size_t step = 0u; step < LOGGER_POWER_SCALE_COUNT; step++)
  {
    if (maxAbs <= (float)loggerPowerScales[step])
    {
      return loggerPowerScales[step];
    }
  }

  return loggerPowerScales[LOGGER_POWER_SCALE_COUNT - 1u];
}

//-- Monospaced advance of one pixel-height face from the component's
//-- metrics query (the advance already includes the spacing columns); the
//-- cell is exactly height_px tall, so a line height needs no lookup.
static int fontAdvancePx(int height_px)
{
  tft_ec11_font_metrics_t metrics = {0, 0, 0, 0};

  //-- Only a height outside the 12..30 px request range fails (the panel
  //-- uses the exposed 16..30 px sizes); keep the layout maths sane with a
  //-- safe estimate if it does.
  if (tft_ec11_get_font_metrics_px(height_px, &metrics) != ESP_OK)
  {
    return height_px;
  }

  return (int)metrics.advance_px;
}

//-- All panel text goes through the component's FreeType pixel-height
//-- rendering: tft_ec11_draw_text_px() clears exactly the cells the text
//-- occupies and paints the Regular face, so the advance and the cell
//-- height stay exactly what tft_ec11_get_font_metrics_px() reports.
static void drawLeftText(int y, const char* text, int height_px, uint16_t background,
                         uint16_t foreground)
{
  tft_ec11_draw_text_px(PANEL_EDGE_MARGIN, y, text, height_px, background, foreground);
}

static void drawCenteredText(int y, int panelWidth, const char* text, int height_px,
                             uint16_t background, uint16_t foreground)
{
  int x = (panelWidth - (int)strlen(text) * fontAdvancePx(height_px)) / 2;

  if (x < 0)
  {
    x = 0;
  }

  tft_ec11_draw_text_px(x, y, text, height_px, background, foreground);
}

static void drawRightAlignedText(int y, int panelWidth, const char* text, int rightMargin,
                                 int height_px, uint16_t background, uint16_t foreground)
{
  int x = panelWidth - (int)strlen(text) * fontAdvancePx(height_px) - rightMargin;

  if (x < 0)
  {
    x = 0;
  }

  tft_ec11_draw_text_px(x, y, text, height_px, background, foreground);
}

//-- Every screen starts with one light blue heading row: the screen name
//-- left aligned and the screen function right aligned, both in black on
//-- the light blue bar. The heading row is identical on every screen: the
//-- same 16 px face for the name and the function on the power screens and
//-- on the system information screens alike.
static void drawScreenTitle(int panelWidth, const char* name, const char* rightText)
{
  tft_ec11_fill_rect(0, 0, panelWidth, PANEL_NAME_H, PANEL_HEADING_COLOR);
  tft_ec11_draw_text_px(PANEL_EDGE_MARGIN, (PANEL_NAME_H - FONT_TITLE_PX) / 2, name, FONT_TITLE_PX,
                        PANEL_HEADING_COLOR, TFT_EC11_BLACK);

  if ((rightText != NULL) && (rightText[0] != '\0'))
  {
    drawRightAlignedText((PANEL_NAME_H - FONT_TITLE_PX) / 2, panelWidth, rightText,
                         PANEL_EDGE_MARGIN, FONT_TITLE_PX, PANEL_HEADING_COLOR, TFT_EC11_BLACK);
  }
}

//-- Centre-zero bar of the given height carrying only its centre zero
//-- label; the integer scale labels of the ladder sit in the watt row below
//-- the bar (see drawPowerRow). The whole track keeps PANEL_BAR_MARGIN
//-- pixels away from both panel edges, so even a full-scale bar never
//-- touches the border.
static void drawBar(int y, int panelWidth, float watts, uint16_t scale, int barHeight)
{
  int trackX = PANEL_BAR_MARGIN;
  int trackWidth = panelWidth - 2 * PANEL_BAR_MARGIN;
  int mid = trackX + trackWidth / 2;
  int halfSpan = trackWidth / 2 - 1;
  int labelY = y + (barHeight - FONT_VALUE_PX) / 2;

  tft_ec11_fill_rect(trackX, y, trackWidth, barHeight, PANEL_BAR_BG);

  int half = (int)(fabsf(watts) * (float)halfSpan / (float)scale);

  if (half > halfSpan)
  {
    half = halfSpan;
  }

  if ((watts < 0.0f) && (half > 0))
  {
    //-- Consumption grows to the left of centre.
    tft_ec11_fill_rect(mid - half, y, half, barHeight, PANEL_CONSUME_COLOR);
  }
  else if ((watts > 0.0f) && (half > 0))
  {
    //-- Feed-in grows to the right of centre.
    tft_ec11_fill_rect(mid + 1, y, half, barHeight, PANEL_PRODUCE_COLOR);
  }

  //-- The zero label stays inside the bar at the centre tick.
  drawCenteredText(labelY, panelWidth, "0", FONT_VALUE_PX, PANEL_BAR_BG, PANEL_TICK_COLOR);

  //-- The centre tick stays on top so the zero label never covers it.
  tft_ec11_fill_rect(mid - 1, y, 2, barHeight, PANEL_TICK_COLOR);
}

static void drawPowerRow(int index, float watts, float amps, float volts, int y, int panelWidth,
                         int rowHeight, uint16_t scale)
{
  char text[24];
  int textY = y + (PANEL_HEADER_H - FONT_HEADER_ROW_PX) / 2;
  int wattY = y + rowHeight - PANEL_WATT_H;
  int wattTextY = wattY + (PANEL_WATT_H - FONT_WATT_PX) / 2;
  int scaleTextY = wattY + (PANEL_WATT_H - FONT_VALUE_PX) / 2;

  //-- The whole row body is white: the header band, the bar margins and the
  //-- strip under the bar never show the cleared black background.
  tft_ec11_fill_rect(0, y, panelWidth, rowHeight, TFT_EC11_WHITE);

  //-- Header band on the white body: the channel label left (where the
  //-- current used to stand) and the absolute current right before the
  //-- voltage, all in the 16 px face in black on white. The amperage always
  //-- reads as a magnitude, never with a sign.

  drawLeftText(textY, phaseLabels[index], FONT_HEADER_ROW_PX, TFT_EC11_WHITE, TFT_EC11_BLACK);

  snprintf(text, sizeof text, "%.1fA  %.1fV", (double)fabsf(amps), (double)volts);
  drawRightAlignedText(textY, panelWidth, text, PANEL_EDGE_MARGIN, FONT_HEADER_ROW_PX,
                       TFT_EC11_WHITE, TFT_EC11_BLACK);

  drawBar(y + PANEL_BAR_Y, panelWidth, watts, scale, PANEL_BAR_H);

  //-- Full-width clear behind the watt row so a previous wider label never
  //-- leaves ghost pixels behind.
  tft_ec11_fill_rect(0, wattY, panelWidth, PANEL_WATT_H, TFT_EC11_WHITE);

  //-- The integer scale labels of the ladder sit under the bar, on both
  //-- sides of the watt value and lined up with the bar edges.
  snprintf(text, sizeof text, "-%" PRIu16, scale);
  tft_ec11_draw_text_px(PANEL_BAR_MARGIN, scaleTextY, text, FONT_VALUE_PX, TFT_EC11_WHITE,
                        PANEL_TICK_COLOR);

  snprintf(text, sizeof text, "%" PRIu16, scale);
  drawRightAlignedText(scaleTextY, panelWidth, text, PANEL_BAR_MARGIN, FONT_VALUE_PX,
                       TFT_EC11_WHITE, PANEL_TICK_COLOR);

  snprintf(text, sizeof text, "%.1f Watt", (double)watts);
  drawCenteredText(wattTextY, panelWidth, text, FONT_WATT_PX, TFT_EC11_WHITE,
                   signedValueColor(watts));

  //-- Thin divider under the row keeps the four white rows apart.
  tft_ec11_fill_rect(PANEL_EDGE_MARGIN, y + rowHeight - 1, panelWidth - 2 * PANEL_EDGE_MARGIN, 1,
                     PANEL_BAR_BG);
}

//-- Light blue status row at the very bottom of every screen: only the
//-- telegram counters, left aligned — the accepted telegrams and the ones
//-- received but rejected as erroneous. No date/time and no button hints.
static void drawStatusLine(int panelWidth, int panelHeight)
{
  int y = panelHeight - PANEL_STATUS_H;
  int textY = y + (PANEL_STATUS_H - FONT_STAMP_PX) / 2;
  char status[BOARD_TEXT_MAX + 24];

  //-- The accepted-telegram label stays abbreviated (`Tel.`); the 16 px
  //-- face keeps both counters whole at realistic digit counts.
  snprintf(status, sizeof status, "Tel. %" PRIu32 " | Err. %" PRIu32, board.panel.acceptedCount,
           board.panel.rejectedCount);

  int maxChars = (panelWidth - 2 * PANEL_EDGE_MARGIN) / fontAdvancePx(FONT_STAMP_PX);

  if ((maxChars >= 0) && ((int)strlen(status) > maxChars))
  {
    status[maxChars] = '\0';
  }

  tft_ec11_fill_rect(0, y, panelWidth, PANEL_STATUS_H, PANEL_HEADING_COLOR);
  drawLeftText(textY, status, FONT_STAMP_PX, PANEL_HEADING_COLOR, TFT_EC11_BLACK);
}

static void drawPanel(void)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  uint16_t scale = loggerBoardPickPowerScale(snapshot);
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  int rowHeight = (height - PANEL_TITLE_H - PANEL_STATUS_H) / PANEL_ROWS;

  //-- The heading row prints the screen name left and the screen function
  //-- right; the meter date/time travels on the status row instead.
  drawScreenTitle(width, "PHASE LOAD", "Watt bars");

  for (int row = 0; row < PANEL_ROWS; row++)
  {
    int y = PANEL_TITLE_H + row * rowHeight;
    float watts = (row < 3) ? snapshot->phaseWatts[row] : snapshot->totalWatts;
    float amps = (row < 3) ? snapshot->phaseAmps[row] : snapshot->totalAmps;
    float volts = (row < 3) ? snapshot->phaseVolts[row] : snapshot->totalVolts;

    drawPowerRow(row, watts, amps, volts, y, width, rowHeight, scale);
  }

  drawStatusLine(width, height);
}

//-- Largest exposed pixel height that still keeps the phase power value of
//-- the given text inside the free body area of the screen: the value is
//-- drawn with the real face at that height (no scaling any more), so the
//-- 30 px face wins unless the text would not fit.
static int bigValueHeight(const char* text, int availableWidth, int availableHeight)
{
  static const int exposedHeights[TFT_EC11_FONT_HEIGHT_COUNT_PX] = TFT_EC11_FONT_HEIGHTS_PX;

  for (int index = TFT_EC11_FONT_HEIGHT_COUNT_PX - 1; index >= 0; index--)
  {
    int height = exposedHeights[index];

    if ((height <= availableHeight) &&
        ((int)strlen(text) * fontAdvancePx(height) <= availableWidth))
    {
      return height;
    }
  }

  return exposedHeights[0];
}

//-- Phase power screen: one per phase plus the total. The channel shows
//-- only its active direction on the white body: the word Import (net
//-- delivered, red) or Export (net returned, green) left aligned just under
//-- the heading row, the watts of that direction as the 30 px face value
//-- with the unit W behind it (never signed, the direction word carries
//-- the sign; the height steps down through the exposed sizes only when
//-- the text would not fit), and the running cost of
//-- exactly that channel's flow — its own kilowatts times the direction's
//-- price per kWh — as a plain black line above the status row; no frames
//-- anywhere.
static void drawPhasePowerView(BoardScreen screen)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  int powerIndex = (int)screen - (int)BOARD_SCREEN_PHASE_POWER_1;
  bool isTotal = (powerIndex == PANEL_ROWS - 1);
  float delivered =
      isTotal ? snapshot->totalDeliveredWatts : snapshot->phaseDeliveredWatts[powerIndex];
  float returned =
      isTotal ? snapshot->totalReturnedWatts : snapshot->phaseReturnedWatts[powerIndex];
  bool isImport = (delivered >= returned);
  float shownWatts = fabsf(isImport ? delivered : returned);
  //-- Without any flow the screen reads black instead of alarming red.
  uint16_t directionColor = (shownWatts <= 0.0f)
                                ? TFT_EC11_BLACK
                                : (isImport ? PANEL_CONSUME_COLOR : PANEL_PRODUCE_COLOR);
  //-- The direction word sits a little lower than right under the header.
  int labelY = PANEL_TITLE_H + 12;
  int costY = height - PANEL_STATUS_H - FONT_COST_PX - 4;
  float costPerKwh = 0.0f;
  float returnPerKwh = 0.0f;
  char currency[LOGGER_BOARD_CURRENCY_MAX] = "EUR";
  char text[32];

  //-- The active price per kWh for both directions, from the tariff price
  //-- provider the application installed (dynamic prices with the manual
  //-- fallback, picked by the frame's tariff indicator); without a provider
  //-- the cost line simply shows zero on the default currency.
  if (board.tariffGetter != NULL)
  {
    board.tariffGetter(snapshot->tariffIndicator, &costPerKwh, &returnPerKwh, currency,
                       sizeof currency);
  }

  if (currency[0] == '\0')
  {
    snprintf(currency, sizeof currency, "EUR");
  }

  //-- The heading names the screen kind left aligned and the channel right
  //-- aligned: IMPORT/EXPORT on the left, PHASE 1..3 or TOTAL on the right.
  drawScreenTitle(width, "IMPORT/EXPORT", powerScreenNames[powerIndex]);
  tft_ec11_fill_rect(0, PANEL_TITLE_H, width, height - PANEL_TITLE_H - PANEL_STATUS_H,
                     TFT_EC11_WHITE);

  drawLeftText(labelY, isImport ? "Import" : "Export", FONT_DIRECTION_PX, TFT_EC11_WHITE,
               directionColor);

  snprintf(text, sizeof text, "%.0f W", (double)shownWatts);

  //-- The value sits between the direction word and the cost line at the
  //-- largest exposed face that fits (the 30 px face in practice; it only
  //-- steps down when the text would not fit there).
  int valueTop = labelY + FONT_DIRECTION_PX + 6;
  int valueBottom = costY - 6;
  int valueHeight = bigValueHeight(text, width - 2 * PANEL_EDGE_MARGIN, valueBottom - valueTop);
  int valueY = valueTop + (valueBottom - valueTop - valueHeight) / 2;
  int valueX = (width - (int)strlen(text) * fontAdvancePx(valueHeight)) / 2;

  if (valueX < 0)
  {
    valueX = 0;
  }

  tft_ec11_draw_text_px(valueX, valueY, text, valueHeight, TFT_EC11_WHITE, directionColor);

  //-- The cost line is the money rate of this channel's own flow: its
  //-- kilowatts times the price per kWh of the shown direction (import
  //-- price while Importing, return price while Exporting), so every phase
  //-- screen and the total show their own amount instead of the one shared
  //-- price. Kilowatts times euro per kWh is the cost per hour.
  float pricePerKwh = isImport ? costPerKwh : returnPerKwh;
  double costAmount = ((double)shownWatts / 1000.0) * (double)pricePerKwh;

  snprintf(text, sizeof text, "Cost kWh. %s %.2f", currency, costAmount);
  drawLeftText(costY, text, FONT_COST_PX, TFT_EC11_WHITE, TFT_EC11_BLACK);

  drawStatusLine(width, height);
}

//-- Line pitch of the system information screens: the 16 px cell plus a
//-- small gap, so every line stays on its own row.
#define SYSTEM_LINE_PITCH 20

//-- One group label of the system information screens: the section name in
//-- the dark navy tone, its facts in black on the white body below it.
static void drawSystemSection(int* y, const char* label)
{
  drawLeftText(*y, label, FONT_SYSTEM_PX, TFT_EC11_WHITE, PANEL_HEADER_COLOR);
  *y += SYSTEM_LINE_PITCH;
}

//-- One "name : value" line of the system information screens: data never
//-- wraps. A line too long for the panel is clipped to the last whole cell
//-- and marked with a trailing ellipsis, so the cut stays visible and every
//-- fact keeps its own row.
static void drawSystemLine(int* y, const char* text, int panelWidth)
{
  char clipped[64];
  int maxChars = (panelWidth - 2 * PANEL_EDGE_MARGIN) / fontAdvancePx(FONT_SYSTEM_PX);

  if ((int)strlen(text) > maxChars)
  {
    snprintf(clipped, sizeof clipped, "%.*s...", maxChars - 3, text);
    text = clipped;
  }

  drawLeftText(*y, text, FONT_SYSTEM_PX, TFT_EC11_WHITE, TFT_EC11_BLACK);
  *y += SYSTEM_LINE_PITCH;
}

//-- One labelled fact of the system information screens: the label is
//-- padded to the screen's shared label column, so the colons of every key
//-- and value line of the screen start on the same cell and the values
//-- line up underneath each other.
static void drawSystemKeyValue(int* y, int panelWidth, int labelColumn, const char* label,
                               const char* value)
{
  char line[64];

  snprintf(line, sizeof line, "%-*s : %s", labelColumn, label, value);
  drawSystemLine(y, line, panelWidth);
}

//-- System information screen one: the telegram counters and the P1 input
//-- facts (country, profile and both polarities), every line title case in
//-- the 16 px face; the colons sit on one shared label column (the longest
//-- label is "Rx Polarity").
static void drawSystemTelegramView(void)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  char value[32];
  int y = PANEL_TITLE_H + 2;
  const int labelColumn = 11;

  drawScreenTitle(width, "System Info", "Reception");
  tft_ec11_fill_rect(0, PANEL_TITLE_H, width, height - PANEL_TITLE_H - PANEL_STATUS_H,
                     TFT_EC11_WHITE);

  drawSystemSection(&y, "Telegrams");

  snprintf(value, sizeof value, "%" PRIu32, snapshot->acceptedCount);
  drawSystemKeyValue(&y, width, labelColumn, "Accepted", value);

  snprintf(value, sizeof value, "%" PRIu32, snapshot->rejectedCount);
  drawSystemKeyValue(&y, width, labelColumn, "Rejected", value);

  drawSystemSection(&y, "P1 Input");

  drawSystemKeyValue(&y, width, labelColumn, "Country",
                     (snapshot->countryCode[0] != '\0') ? snapshot->countryCode : "?");

  drawSystemKeyValue(&y, width, labelColumn, "Profile",
                     (snapshot->profileId[0] != '\0') ? snapshot->profileId : "?");

  drawSystemKeyValue(&y, width, labelColumn, "Rx Polarity",
                     snapshot->rxInverted ? "Inverted" : "Normal");

  drawSystemKeyValue(&y, width, labelColumn, "Tx Polarity",
                     snapshot->txInverted ? "Inverted" : "Normal");

  drawStatusLine(width, height);
}

//-- System information screen two: the meter date and time as their own
//-- facts and the network, every line title case in the 16 px face; the
//-- colons sit on one shared label column (the longest label is "Meter
//-- Date"). The panel's meter time arrives as "DD-MM-YYYY HH:MM" and is
//-- split at the space into the date and the clock, so neither value ever
//-- wraps.
static void drawSystemNetworkView(void)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  char meterDate[24];
  const char* meterClock = "none";
  int y = PANEL_TITLE_H + 2;
  const int labelColumn = 10;

  drawScreenTitle(width, "System Info", "Meter & Net");
  tft_ec11_fill_rect(0, PANEL_TITLE_H, width, height - PANEL_TITLE_H - PANEL_STATUS_H,
                     TFT_EC11_WHITE);

  snprintf(meterDate, sizeof meterDate, "%s",
           (snapshot->meterTime[0] != '\0') ? snapshot->meterTime : "none");

  char* clockSeparator = strchr(meterDate, ' ');

  if (clockSeparator != NULL)
  {
    *clockSeparator = '\0';
    meterClock = clockSeparator + 1;
  }

  drawSystemKeyValue(&y, width, labelColumn, "Meter Date", meterDate);
  drawSystemKeyValue(&y, width, labelColumn, "Meter Time", meterClock);

  drawSystemSection(&y, "Network");

  drawSystemKeyValue(&y, width, labelColumn, "Ssid", (board.ssid[0] != '\0') ? board.ssid : "none");

  drawSystemKeyValue(&y, width, labelColumn, "Ip", (board.ip[0] != '\0') ? board.ip : "none");

  drawStatusLine(width, height);
}

//-- System information screen three: the device facts, every line title
//-- case in the 16 px face; the colons sit on one shared label column (the
//-- longest label is "Firmware"). The screen name itself is already in the
//-- heading row, so it is not repeated as a body section.
static void drawSystemDeviceView(void)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  char value[32];
  int y = PANEL_TITLE_H + 2;
  const int labelColumn = 8;

  drawScreenTitle(width, "System Info", "Device");
  tft_ec11_fill_rect(0, PANEL_TITLE_H, width, height - PANEL_TITLE_H - PANEL_STATUS_H,
                     TFT_EC11_WHITE);

  snprintf(value, sizeof value, "%" PRIu32 "d %02" PRIu32 ":%02" PRIu32 ":%02" PRIu32,
           snapshot->uptimeSeconds / 86400u, (snapshot->uptimeSeconds / 3600u) % 24u,
           (snapshot->uptimeSeconds / 60u) % 60u, snapshot->uptimeSeconds % 60u);
  drawSystemKeyValue(&y, width, labelColumn, "Uptime", value);

  drawSystemKeyValue(&y, width, labelColumn, "Firmware", getAppVersion());

  drawStatusLine(width, height);
}

static void drawActiveView(void)
{
  if ((board.currentScreen >= BOARD_SCREEN_PHASE_POWER_1) &&
      (board.currentScreen <= BOARD_SCREEN_PHASE_POWER_TOTAL))
  {
    drawPhasePowerView(board.currentScreen);
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_SYSTEM_1)
  {
    drawSystemTelegramView();
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_SYSTEM_2)
  {
    drawSystemNetworkView();
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_SYSTEM_3)
  {
    drawSystemDeviceView();
    return;
  }

  drawPanel();
}

static void drawActiveViewCleared(void)
{
  tft_ec11_clear();
  drawActiveView();
}

static void refreshAll(void)
{
  if (board.panelActive)
  {
    drawActiveView();
    return;
  }

  refreshDebugLines();
}

//-- Screen navigation helpers; every caller holds the drawing mutex.

//-- Switch to the given screen; the rotary encoder is the only means to
//-- browse, so there is no history to remember.
static void gotoScreen(BoardScreen next)
{
  if (next == board.currentScreen)
  {
    return;
  }

  board.currentScreen = next;
  drawActiveViewCleared();
}

//-- Light the panel after the idle time-out took it dark and restart the
//-- idle timer from this moment.
static void wakeScreen(void)
{
  tft_ec11_set_backlight(true);
  board.screenOn = true;
  board.lastActivityTick = xTaskGetTickCount();
  drawActiveViewCleared();

  //-- The wake redraw just presented the newest state; a redraw request
  //-- stored while the panel was dark is spent.
  board.redrawRequested = false;
}

//-- Input handling: the rotary encoder is the only means to walk through
//-- all screens one by one. The AUX button never switches a screen (it is
//-- reserved for leaving a future menu) and only wakes a dark panel. Every
//-- event on any button — encoder turns, the encoder button and the AUX
//-- button, lit or dark — restarts the idle time-out. Events only act once
//-- the power screens have taken the display over.
static void handleBoardEvent(const tft_ec11_event_t* event)
{
  if (!board.panelActive)
  {
    return;
  }

  xSemaphoreTake(board.mutex, portMAX_DELAY);

  //-- Any physical button action restarts the idle time-out, whether the
  //-- panel is lit or already dark.
  board.lastActivityTick = xTaskGetTickCount();

  if (event->type == TFT_EC11_EVENT_AUX_BUTTON)
  {
    //-- Dark panel: any press of the AUX button lights it again. While the
    //-- panel is lit the AUX button does nothing on the screens.
    if (!board.screenOn)
    {
      wakeScreen();
    }

    xSemaphoreGive(board.mutex);
    return;
  }

  if ((event->type == TFT_EC11_EVENT_ROTATE) && (event->steps != 0) && board.screenOn)
  {
    int steps = (int)event->steps % (int)BOARD_SCREEN_COUNT;

    if (steps < 0)
    {
      steps += (int)BOARD_SCREEN_COUNT;
    }

    gotoScreen((BoardScreen)(((int)board.currentScreen + steps) % (int)BOARD_SCREEN_COUNT));
  }

  xSemaphoreGive(board.mutex);
}

static void boardInputsTask(void* arg)
{
  tft_ec11_event_t event;
  (void)arg;

  for (;;)
  {
    //-- A tear-down asked this task to leave (the display mode switched to
    //-- "No Display"): stop consuming and exit.
    if (!board.enabled)
    {
      break;
    }

    if (tft_ec11_get_event(&event, pdMS_TO_TICKS(200)))
    {
      handleBoardEvent(&event);
    }

    if (!board.enabled)
    {
      break;
    }

    //-- Render a redraw requested by an external caller (a new string, a
    //-- power snapshot or a rotation change) on this task's own stack;
    //-- while the panel is dark nothing is drawn and the wake redraw
    //-- presents the newest state.
    xSemaphoreTake(board.mutex, portMAX_DELAY);

    if (board.redrawRequested && board.available && board.screenOn)
    {
      board.redrawRequested = false;
      refreshAll();
    }

    xSemaphoreGive(board.mutex);

    //-- Idle time-out: the backlight goes off the configured number of
    //-- minutes after the last physical button action; the AUX button
    //-- lights the panel again.
    if (board.available && board.panelActive)
    {
      xSemaphoreTake(board.mutex, portMAX_DELAY);

      if (board.screenOn && (board.displayTimeoutMinutes > 0u) &&
          ((xTaskGetTickCount() - board.lastActivityTick) >=
           pdMS_TO_TICKS(60000u * (uint32_t)board.displayTimeoutMinutes)))
      {
        tft_ec11_set_backlight(false);
        board.screenOn = false;
      }

      xSemaphoreGive(board.mutex);
    }
  }

  //-- Exit path: only the consumer of the component's event queue may stop
  //-- the inputs, so the queue is never deleted while this task waits on
  //-- it; then announce the departure to a waiting tear-down and leave.
  tft_ec11_inputs_stop();
  board.inputTask = NULL;
  xSemaphoreGive(board.teardownAck);
  vTaskDelete(NULL);
}

static void update(char* field, size_t fieldSize, const char* value)
{
  if (!board.available)
  {
    return;
  }

  xSemaphoreTake(board.mutex, portMAX_DELAY);
  snprintf(field, fieldSize, "%s", (value != NULL) ? value : "");

  //-- While the power panel is active nothing else is drawn on the screen;
  //-- the strings stay stored for a future refresh. The board task renders
  //-- the change on its own stack; external callers never draw.
  if (!board.panelActive)
  {
    board.redrawRequested = true;
  }

  xSemaphoreGive(board.mutex);
}

//-- Prepares the board state once: the zeroed struct with its mutex and the
//-- input-task exit handshake semaphore, plus the boot defaults. A runtime
//-- re-enable must not redo this: it would drop the live mutex and reset
//-- the strings currently on view.
static bool boardEnsurePrepared(void)
{
  if (board.prepared)
  {
    return true;
  }

  memset(&board, 0, sizeof board);
  board.mutex = xSemaphoreCreateMutex();
  board.teardownAck = xSemaphoreCreateBinary();
  board.lifecycle = xSemaphoreCreateMutex();

  if ((board.mutex == NULL) || (board.teardownAck == NULL) || (board.lifecycle == NULL))
  {
    return false;
  }

  board.prepared = true;
  board.currentScreen = BOARD_SCREEN_PHASE_LOAD;
  board.displayTimeoutMinutes = BOARD_DISPLAY_TIMEOUT_DEFAULT_MINUTES;
  snprintf(board.screen, sizeof board.screen, "boot");
  snprintf(board.p1Note, sizeof board.p1Note, "waiting");
  snprintf(board.wifiStatus, sizeof board.wifiStatus, "starting");
  return true;
}

//-- Starts the panel and the board inputs (the "Piggyback board" side of
//-- the display mode). If the panel cannot be brought up, every other
//-- function becomes a harmless no-op so the logger keeps running without
//-- a display.
static esp_err_t boardBringUp(void)
{
  if (board.available)
  {
    return ESP_OK;
  }

  esp_err_t result = tft_ec11_init();

  if (result != ESP_OK)
  {
    //-- No panel: the logger stays fully functional without debug lines.
    LOGGER_LOGW(tag, "display init failed: %s, continuing without debug lines",
                esp_err_to_name(result));
    return result;
  }

  xSemaphoreTake(board.mutex, portMAX_DELAY);
  tft_ec11_set_background(TFT_EC11_BLACK);
  tft_ec11_set_text_style(TFT_EC11_WHITE, BOARD_FONT_SCALE);
  tft_ec11_clear();

  //-- The panel follows the rotation the settings carry even when it was
  //-- stored while the panel was down (boot with "No Display", re-enabled
  //-- later): tft_ec11_init comes up on the component default.
  tft_ec11_set_rotation(board.rotationUpsideDown ? BOARD_ROTATION_UPSIDE_DOWN
                                                 : BOARD_ROTATION_NORMAL);

  board.available = true;
  board.screenOn = true;
  board.lastActivityTick = xTaskGetTickCount();
  board.redrawRequested = true;
  xSemaphoreGive(board.mutex);

  //-- The encoder browses the panel views and the AUX button wakes a dark
  //-- panel; when the inputs cannot be started the panel keeps working
  //-- without them.
  esp_err_t inputs = tft_ec11_inputs_start(BOARD_INPUT_QUEUE_LEN);

  if (inputs == ESP_OK)
  {
    if (xTaskCreate(boardInputsTask, "boardInputs", BOARD_INPUT_TASK_STACK_BYTES, NULL, 4,
                    &board.inputTask) != pdPASS)
    {
      board.inputTask = NULL;

      //-- No consumer ever waited on the queue: stopping the inputs from
      //-- here is safe.
      tft_ec11_inputs_stop();
      LOGGER_LOGW(tag, "input task could not start, AUX button and encoder disabled");
    }
  }
  else
  {
    LOGGER_LOGW(tag, "board inputs not started: %s", esp_err_to_name(inputs));
  }

  //-- Degraded fallback: with no input task running nothing will ever
  //-- render the requested redraws, so draw the current (shallow boot
  //-- line) state once here instead of leaving the panel blank.
  if (board.inputTask == NULL)
  {
    xSemaphoreTake(board.mutex, portMAX_DELAY);
    refreshAll();
    xSemaphoreGive(board.mutex);
  }

  LOGGER_LOGI(tag, "debug lines ready on the board display");
  return ESP_OK;
}

//-- Stops the board inputs and tears the panel down (the "No Display" side
//-- of the display mode). The input task is the consumer of the component's
//-- event queue, so it is asked to leave (board.enabled dropped) and waits
//-- for the task to stop the inputs from its own context and delete itself;
//-- only then is the panel torn down under the drawing mutex.
static void boardTearDown(void)
{
  if (!board.available)
  {
    return;
  }

  board.enabled = false;

  if (board.inputTask != NULL)
  {
    if (xSemaphoreTake(board.teardownAck, pdMS_TO_TICKS(1500u)) != pdTRUE)
    {
      LOGGER_LOGW(tag, "board input task did not stop within time");
    }
  }

  xSemaphoreTake(board.mutex, portMAX_DELAY);
  tft_ec11_deinit();
  board.available = false;
  board.panelActive = false;
  xSemaphoreGive(board.mutex);

  LOGGER_LOGI(tag, "display off: panel and board inputs stopped");
}

esp_err_t loggerBoardSetEnabled(bool enabled)
{
  if (!boardEnsurePrepared())
  {
    return ESP_ERR_NO_MEM;
  }

  //-- One bring-up or tear-down at a time: the web save, the telnet command
  //-- and the deferred "No Display" boot tear-down run in different tasks
  //-- and may ask for a switch while another one is still busy; the whole
  //-- switch (init/deinit, input start/stop and the state flags) is atomic
  //-- under this lock, so a half-torn-down panel can never be re-animated.
  xSemaphoreTake(board.lifecycle, portMAX_DELAY);

  esp_err_t result = ESP_OK;

  if (enabled != board.enabled)
  {
    board.enabled = enabled;

    if (enabled)
    {
      result = boardBringUp();
    }
    else
    {
      boardTearDown();
    }
  }

  xSemaphoreGive(board.lifecycle);
  return result;
}

esp_err_t loggerBoardInit(void)
{
  return loggerBoardSetEnabled(true);
}

void loggerBoardSetRotation(bool upsideDown)
{
  if (!board.prepared)
  {
    return;
  }

  //-- The wanted rotation is remembered even while the panel is down (the
  //-- "No Display" mode): boardBringUp applies it on a later re-enable.
  board.rotationUpsideDown = upsideDown;

  if (!board.available)
  {
    return;
  }

  xSemaphoreTake(board.mutex, portMAX_DELAY);
  tft_ec11_set_rotation(upsideDown ? BOARD_ROTATION_UPSIDE_DOWN : BOARD_ROTATION_NORMAL);

  //-- The panel geometry follows the width and height the component reports;
  //-- the board task renders the full redraw for the new orientation on its
  //-- own stack.
  tft_ec11_clear();
  board.redrawRequested = true;
  xSemaphoreGive(board.mutex);

  LOGGER_LOGI(tag, "display orientation: %s", upsideDown ? "upside down" : "normal");
}

void loggerBoardSetDisplayTimeoutMinutes(uint16_t minutes)
{
  if (!board.prepared)
  {
    return;
  }

  xSemaphoreTake(board.mutex, portMAX_DELAY);
  board.displayTimeoutMinutes = minutes;

  //-- A freshly applied time-out starts counting from this moment; a dark
  //-- panel stays dark until the AUX button lights it again.
  board.lastActivityTick = xTaskGetTickCount();
  xSemaphoreGive(board.mutex);

  LOGGER_LOGI(tag, "display time-out: %" PRIu16 " minute(s)", minutes);
}

void loggerBoardSetTariffGetter(loggerBoardTariffGetter getter)
{
  if (!boardEnsurePrepared())
  {
    return;
  }

  board.tariffGetter = getter;
}

void loggerBoardShowScreen(const char* screen)
{
  update(board.screen, sizeof board.screen, screen);
}

void loggerBoardShowParserVersion(const char* version)
{
  update(board.parserVersion, sizeof board.parserVersion, version);
}

void loggerBoardNoteTelegram(uint32_t sequence)
{
  char note[BOARD_TEXT_MAX];
  snprintf(note, sizeof note, "telegram %lu accepted", (unsigned long)sequence);
  update(board.p1Note, sizeof board.p1Note, note);
}

void loggerBoardWifiPortal(const char* url)
{
  update(board.wifiStatus, sizeof board.wifiStatus, "portal open");

  char ipLine[BOARD_TEXT_MAX];
  snprintf(ipLine, sizeof ipLine, "%s", (url != NULL) ? url : "http://192.168.4.1/");
  update(board.wifiIp, sizeof board.wifiIp, ipLine);
}

void loggerBoardWifiConnected(const char* ssid, const char* ip)
{
  if (!board.prepared)
  {
    return;
  }

  char status[BOARD_TEXT_MAX];
  snprintf(status, sizeof status, "joined %s", (ssid != NULL) ? ssid : "?");
  update(board.wifiStatus, sizeof board.wifiStatus, status);

  char ipLine[BOARD_TEXT_MAX];
  snprintf(ipLine, sizeof ipLine, "http://%s", (ip != NULL) ? ip : "?");
  update(board.wifiIp, sizeof board.wifiIp, ipLine);

  //-- Plain SSID and IP for the system information view.
  xSemaphoreTake(board.mutex, portMAX_DELAY);
  snprintf(board.ssid, sizeof board.ssid, "%s", (ssid != NULL) ? ssid : "");
  snprintf(board.ip, sizeof board.ip, "%s", (ip != NULL) ? ip : "");
  xSemaphoreGive(board.mutex);
}

void loggerBoardShowPower(const loggerPowerSnapshot* snapshot)
{
  if (!board.available || (snapshot == NULL))
  {
    return;
  }

  xSemaphoreTake(board.mutex, portMAX_DELAY);
  board.panel = *snapshot;

  //-- The first power frame takes over the whole screen: the boot debug
  //-- lines are wiped before the panel is drawn.
  if (!board.panelActive)
  {
    tft_ec11_clear();
  }

  board.panelActive = true;

  //-- The board task renders the fresh frame on its own stack; while the
  //-- panel is dark nothing is drawn and the wake redraw presents it.
  board.redrawRequested = true;

  xSemaphoreGive(board.mutex);
}
