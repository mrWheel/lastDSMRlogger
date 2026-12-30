//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_board.c - on-device TFT debug lines and user screens
//-- Date: 2026-12-11 · Build: 42
//--
//-- Everything is drawn through the documented API of the esp32_s3_piggyback
//-- component: tft_ec11_init once, then filled rectangles and fixed-width
//-- text. Every text on every screen is drawn through the component's
//-- FreeType pixel-height API in its single face (component v1.7.4:
//-- DejaVu Sans Mono Bold, exposed cell sizes 16..30 px).
//-- The component inputs are started so a small poll task can act on
//-- the AUX button, the encoder and the idle display time-out. Drawing is
//-- serialized with a mutex because WiFi callbacks, the receive task and the
//-- HTTP handlers all report state. Since component v1.7.2 every text
//-- renders through the FreeType engine, whose glyph rasterizer needs a
//-- deep call chain: only this poll task ever draws, external callers just
//-- store the state and request a redraw, so the rasterizer never runs on
//-- a foreign task stack.
//--
//-- Before the first accepted telegram the panel shows the scrolling boot
//-- log: one line per boot step, the newest at the bottom, older ones
//-- scrolling off the top. When the power screens become active the screen
//-- is fully cleared first.
//-- Every screen starts with one dark blue heading row carrying the screen
//-- name left aligned and the screen function right aligned in the 21 px
//-- face (the four power screens read Import/Export on the left and Phase
//-- 1..3 or Total on the right), and ends with a dark blue status row in
//-- the 21 px face carrying the accepted telegram counter only (`Telgrms
//-- <n>`); the heading and status texts are white and the body of every
//-- screen stays fully white with dark text. A redraw rewrites only the
//-- positions whose content actually changed: the heading band and the
//-- unchanged system information lines stay untouched on the glass. All
//-- screen text uses the component's FreeType pixel-height API
//-- (tft_ec11_draw_text_px, requestable heights 12..30 px snapping up to
//-- the exposed sizes 16..30 px). Ten screens exist: PHASE LOAD (one signed
//-- watt bar row per phase plus the total: the three phase rows carry the
//-- channel label
//-- left of the bar and the import or export watts under it, the total row
//-- keeps its header band — row name left, absolute current and voltage
//-- right — its bar scale labels beside the watt figure and the bars
//-- starting right of the label column, their scale following the ladder
//-- 100..18000 W), ACTUAL (the last 5 hours as one bar column per five-minute
//-- window (issue #74): the consumed energy of a window as a red bar above
//-- the zero line and its returned energy as a green bar below it, in Wh —
//-- the total channel without phase distinction, like the SPA Actual Graph,
//-- on the same proportional scale: the 5..10000 Wh ladder with the fifth-
//-- grid-line rule and both directions rounded to whole steps, so the zero
//-- line sits where the data needs its space, each direction carrying an
//-- edge line at its largest window energy plus up to two roughly equally
//-- spaced division lines on rounded values; the window in progress grows
//-- in the right-most column while the
//-- closed windows scroll one column to the left and the oldest leaves the
//-- screen),
//-- one PHASE POWER screen per phase plus a TOTAL screen
//-- (each showing only the active direction of its channel: the word
//-- Import or Export — Total in black on the total screen — in the 20 px
//-- face left aligned just under the heading row, the watts of that
//-- direction as 90 px digit bitmaps — three times the largest exposed
//-- face, blitted from board_big_digits — optically centred in the body,
//-- with the unit W behind them at the 30 px face on the same baseline,
//-- and the running cost of that channel's own flow (its kilowatts times
//-- the direction's price per kWh) as a plain frameless 19 px line above
//-- the status row) and seven SYSTEM INFO screens: every fact stands as a
//-- title-case label on its own line in the 20 px face with its value
//-- indented three characters on the line below, so no fact is ever cut
//-- short. The Reception screen shows the telegram counters, the P1 Input
//-- screen the country, profile and RX and TX polarity, the Meter & Net
//-- screen the meter date, the meter time and the network SSID and IP, the
//-- Device screen the uptime, the firmware version and the hostname, the
//-- Device 2 screen the display and rfs intervals, the energy contract
//-- state and the MQTT broker state, the MQTT screen the broker URL, port
//-- and broadcast interval, and the MQTT 2 screen the connection state and
//-- the published and received message counts.
//-- The rotary encoder is the only means to walk through all screens one by
//-- one; the AUX button never switches a screen. Like every other physical
//-- button action it restarts the idle time-out. After the configured
//-- idle time (loggerBoardSetDisplayTimeoutMinutes, mirrored by the SPA
//-- display settings) the backlight goes off; any event on any button — an
//-- encoder turn, the encoder button or the AUX button — lights the panel
//-- again and restarts the timer, whether it is lit or dark.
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

#include "board_big_digits.h"
#include "esp32_s3_piggyback.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "logger_control.h"

static const char* tag = "loggerBoard";

//-- The scrolling boot log draws on the 18 px FreeType face (2 px above the
//-- old 16 px fixed cell) with a 2 px gap, so 12 rows fit the 240 pixel
//-- landscape panel; 25 characters fit the 320 pixel width with a small
//-- left margin. The legacy fixed face stays configured as the board
//-- default (white, scale 2) but no boot line draws with it any more.
#define BOARD_FONT_SCALE 2
#define BOARD_BOOT_LOG_FONT_PX 18
#define BOARD_CHARS_PER_LINE 25
#define BOARD_LEFT_X 4
#define BOARD_LINE_PITCH (BOARD_BOOT_LOG_FONT_PX + 2)

//-- The scrolling boot log holds this many lines; the panel shows as many
//-- of them as fit its height and the newest ones stay on the glass.
#define BOARD_BOOT_LOG_LINES 15

//-- Upper bound of the log screen's drawn-row cache (issue #51): the panel
//-- rows a refreshDebugLines pass can address (12 in the 240-pixel
//-- landscape geometry, 16 in the 320-pixel portrait one). Indexed by
//-- panel row.
#define BOARD_LOG_MAX_ROWS 16

//-- A logical boot log line longer than the panel width is wrapped into
//-- this many physical rows (whole words moved to the next row, an over-long
//-- word broken), so a joined SSID or IP never loses its tail to the clip.
//-- The boot lines this logger writes never need more than two rows.
#define BOARD_BOOT_LOG_WRAP_MAX_ROWS 3

//-- The pause before the power screens take over: the first accepted
//-- telegram arms it so the boot lines can be read; the first telegram
//-- after the pause clears the log and shows PHASE LOAD. Telegram lines
//-- stay out of the log while the pause runs.
#define BOARD_BOOT_PAUSE_MS 5000

//-- The restart gesture (issue #23, expanded by issue #36): one long AUX
//-- press arms it - the panel is cleared and carries the armed question
//-- "Restart" over "Are you sure?" - and a short or medium AUX press within
//-- this window completes it: the panel shows "Syncing..", the callback
//-- synchronises the ring files and reboots the device. When the window
//-- runs out without a completing press the previous screen comes back and
//-- normal operation resumes. A long press alone arms nothing that survives
//-- the window, so a single hold never restarts.
#define BOARD_AUX_GESTURE_WINDOW_MS 5000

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

//-- Heading row (dark blue, white screen name left aligned and the screen
//-- function right aligned), then the PHASE LOAD rows and, at the very
//-- bottom of every screen, a dark blue status row carrying the accepted
//-- telegram counter only; the body stays white.
//-- Within a PHASE LOAD row: the channel label left of a centre-zero bar
//-- carrying its centre zero label and the import or export watt figure
//-- under the bar; the total row additionally carries its header band
//-- above the bar and the integer scale labels beside the watt figure.
//-- The total row stacks header band + bar + watt row exactly
//-- (17 + 18 + 17 = 52 px); the three phase rows share the remaining body
//-- height equally and centre their bar and watt row inside their row.
#define PANEL_NAME_H 24
#define PANEL_TITLE_H PANEL_NAME_H
#define PANEL_BAR_H 18
#define PANEL_STATUS_H 24
#define PANEL_ROWS 4

#define PANEL_TOTAL_ROW_H (FONT_HEADER_ROW_PX + PANEL_BAR_H + FONT_WATT_PX)
#define PANEL_EDGE_MARGIN 4

//-- The bar track and its fill keep this many pixels away from both panel
//-- edges, so a full-scale bar never touches the border of the screen.
#define PANEL_BAR_MARGIN 6

//-- All panel text uses the documented pixel-height API of the component:
//-- tft_ec11_draw_text_px() renders the DejaVu Sans Mono Bold face
//-- through FreeType at a requested cell height of 12..30 physical pixels,
//-- snapping up to the exposed sizes 16, 17, 18, 19, 20, 22, 24, 26 and
//-- 30 px; the cell is exactly that tall and the monospaced advance
//-- (including the spacing columns) comes from
//-- tft_ec11_get_font_metrics_px(). No face below 16 px exists any more,
//-- so every role sits on an exposed size: the heading row (screen name
//-- and function) and the status row request 21 px (snapping up to the
//-- exposed 22 px, which still fits the 24 px bands), the body texts
//-- (bar row headers, bar zero label, scale labels, watt figures) the
//-- 17 px face, the
//-- system information lines the 20 px face, the phase power direction
//-- word the 20 px face and the phase power unit W the 30 px face — the
//-- largest exposed size. The watt digits of the phase power value are
//-- three times that size (90 px) and draw from the embedded digit
//-- bitmaps of board_big_digits instead, because the text engine stops
//-- at 30 px. The component's single face is DejaVu Sans Mono Bold
//-- (since v1.7.4); every text draws in it.
#define FONT_TITLE_PX 21
#define FONT_STAMP_PX 21
#define FONT_VALUE_PX 17
#define FONT_HEADER_ROW_PX 17
#define FONT_DIRECTION_PX 20
#define FONT_UNIT_PX 30

//-- The cost line of the phase power screens uses the 19 px face; the
//-- system information screens use the 20 px face. The FreeType Bold
//-- face spells true lowercase at every exposed height, so "Cost kWh.
//-- EUR ..." reads exactly as written.
#define FONT_COST_PX 19

//-- The body lines of the system information screens use the 20 px face,
//-- so the title-case texts read as written; the heading and status rows
//-- request the 21 px face on every screen while their bands keep their
//-- 24 px height. At most seven lines stand in a body, so the 20 px cells
//-- with the 21 px line pitch stay inside the body of every screen.
#define FONT_SYSTEM_PX 20
#define FONT_WATT_PX 17

//-- The scale labels of the [Actual] energy bars use the 16 px face, the
//-- smallest exposed size, so the five-digit grid line label (50000) still
//-- fits the narrow label column beside the plot.
#define FONT_ACTUAL_LABEL_PX 16

//-- The armed restart question ("Restart" / "Are you sure?") and the
//-- syncing notice of the AUX gesture (issue #36) draw in the largest
//-- exposed face — the same 30 px the phase power unit W uses. The
//-- completing-press hint "Press Short to Restart" under the question
//-- (issue #52) draws one step smaller: its 21 characters stay inside
//-- the 320-pixel panel width with margin to spare.
#define BOARD_GESTURE_FONT_PX 30
#define BOARD_GESTURE_HINT_FONT_PX 24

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
//-- a dark real blue with white text; the body stays white with dark text.
#define PANEL_HEADER_COLOR TFT_EC11_RGB565(43, 60, 94)
#define PANEL_HEADING_COLOR TFT_EC11_RGB565(24, 80, 160)
#define PANEL_BAR_BG TFT_EC11_RGB565(232, 232, 236)
#define PANEL_TICK_COLOR TFT_EC11_RGB565(90, 90, 98)
//-- The scale division lines of the [Actual] plot stay lighter than the
//-- zero line, like the hairline grid of the SPA graphs.
#define PANEL_GRID_COLOR TFT_EC11_RGB565(190, 190, 196)
#define PANEL_CONSUME_COLOR TFT_EC11_RGB565(255, 59, 48)
#define PANEL_PRODUCE_COLOR TFT_EC11_RGB565(34, 160, 60)

//-- Screens after the first accepted telegram; the rotary encoder walks
//-- through them in this order and nothing else: the bar screen, the actual
//-- screen, one power screen per phase plus the total and seven system
//-- information screens.
typedef enum
{
  BOARD_SCREEN_PHASE_LOAD = 0,
  BOARD_SCREEN_ACTUAL,
  BOARD_SCREEN_PHASE_POWER_1,
  BOARD_SCREEN_PHASE_POWER_2,
  BOARD_SCREEN_PHASE_POWER_3,
  BOARD_SCREEN_PHASE_POWER_TOTAL,
  BOARD_SCREEN_SYSTEM_1,
  BOARD_SCREEN_SYSTEM_2,
  BOARD_SCREEN_SYSTEM_3,
  BOARD_SCREEN_SYSTEM_4,
  BOARD_SCREEN_SYSTEM_5,
  BOARD_SCREEN_SYSTEM_6,
  BOARD_SCREEN_SYSTEM_7,
  BOARD_SCREEN_LOG, //-- the scrolling log lines, after the last System Info screen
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

//-- One cached body line of the system information screens: its row and
//-- its last drawn text, so a redraw only touches the lines that changed.
typedef struct
{
  int y;
  char text[64];
} SystemLineSlot;

//-- The system information screens carry at most nine body lines; the
//-- cache holds one slot per line with room to spare.
#define SYSTEM_LINE_CACHE_MAX 12

//-- The [Actual] screen history: one column per five-minute window, ~60
//-- bars as before — now 1 bar = 5 minutes, so the last 5 hours (issue
//-- #74, bar-count ruling 18-12-2026). windowRing holds the closed windows
//-- oldest first (at most BOARD_WINDOW_SLOTS - 1 of them — the right-most
//-- column always belongs to the window in progress, whose accumulated
//-- energy is kept separately), so closing a window makes the oldest one
//-- leave the screen on the left.
#define BOARD_WINDOW_SLOTS 60
#define BOARD_WINDOW_SECONDS 300u

typedef struct
{
  //-- Consumed energy of the window in Wh (red bar above the zero line).
  float importWh;

  //-- Returned energy of the window in Wh (green bar below the zero line).
  float exportWh;
} WindowSlot;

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

  //-- The restart gesture (issue #23): the tick of the last long AUX press
  //-- that armed it (0 = not armed) and the callback the application
  //-- registered for the completed gesture. Both are board-task state.
  TickType_t auxGestureTick;
  void (*gestureRestartCallback)(void);

  //-- A redraw was requested by an external caller (a new boot line string,
  //-- a power snapshot or a rotation change); the board task renders it on
  //-- its own stack.
  bool redrawRequested;

  //-- The ACTUAL screen's body redraw pace (issue #74): an accepted telegram
  //-- changes only the open window's bar, and the minute tick is the pace
  //-- that bar needs. The board task answers this flag once a minute on the
  //-- ACTUAL screen; every telegram redraws only the status row through
  //-- redrawRequested (the accepted counter rides it).
  bool redrawRequestedActualBody;

  //-- A telegram only refreshes the status row (the accepted counter rides
  //-- it), never the whole screen (issue #74): the board task answers this
  //-- flag by redrawing the status band alone. The first telegram after the
  //-- takeover still asks for the full screen through redrawRequested.
  bool redrawStatusOnly;

  //-- Tick of the last ACTUAL body refresh (issue #74): the minute cadence
  //-- that paces the open window's bar.
  TickType_t actualBodyTick;
  uint16_t displayTimeoutMinutes;
  loggerPowerSnapshot panel;

  //-- The scrolling boot log: the newest line stands at the bottom, older
  //-- ones scroll off the top once the array is full. Written under the
  //-- mutex by every boot-step reporter, read by the drawing context.
  char bootLog[BOARD_BOOT_LOG_LINES][BOARD_TEXT_MAX];
  uint8_t bootLogCount;

  //-- The pre-takeover pause: the first power frame that finds the boot
  //-- log still on the glass arms BOARD_BOOT_PAUSE_MS before the power
  //-- screens take over. Written and read under the mutex.
  bool bootPauseArmed;
  TickType_t bootPauseUntilTick;

  //-- The [Actual] window history: the closed five-minute energy bars oldest
  //-- first (see WindowSlot) and the accumulated energy of the window in
  //-- progress, integrated from the total watts of the accepted snapshots
  //-- over the time since the previous one (issue #74). windowStartTick
  //-- anchors the five-minute window clock, armed by the snapshot that takes
  //-- the screens over. Written by the receive side
  //-- (loggerBoardShowPower) and by the window tick in the board task, read
  //-- by the drawing context, all under the mutex.
  WindowSlot windowRing[BOARD_WINDOW_SLOTS];
  uint8_t windowCount;
  float windowImportWh;
  float windowExportWh;
  float windowPrevDeliveredW;
  float windowPrevReturnedW;

  //-- True once the first snapshot of the run seeded the integration
  // baseline: until then a snapshot carries no energy of its own, after
  // it every snapshot integrates over the time since the previous one.
  // Closing a window does not re-seed — the baseline carries over.
  bool windowSeeded;
  TickType_t windowPrevTick;
  TickType_t windowStartTick;

  char ssid[BOARD_TEXT_MAX];
  char ip[BOARD_TEXT_MAX];

  //-- Change-only redraw state: the heading band and the system information
  //-- body lines are only rewritten when their content actually changes;
  //-- every panel clear invalidates them (invalidateScreenContent). Written
  //-- and read only in the drawing context under the mutex.
  bool headerDrawn;
  bool systemBodyFilled;
  uint8_t systemLineCount;
  SystemLineSlot systemLines[SYSTEM_LINE_CACHE_MAX];

  //-- The log screen's drawn-row cache (issue #51): the text standing on
  //-- each panel row from the last draw pass, indexed by panel row (an
  //-- empty slot means "nothing drawn on that row"). Every panel clear
  //-- empties the cache (invalidateScreenContent), so a redraw pass
  //-- rewrites only the rows whose text actually changed. Written and
  //-- read only in the drawing context under the mutex.
  char logRowText[BOARD_LOG_MAX_ROWS][BOARD_TEXT_MAX];

  //-- Provider of the active tariff prices per kWh for the phase power
  //-- price boxes (installed by the application; see logger_board.h).
  loggerBoardTariffGetter tariffGetter;

  //-- Provider of the device facts for the SYSTEM INFO (Device) screen
  //-- (installed by the application; see logger_board.h).
  loggerBoardDeviceInfoGetter deviceInfoGetter;

  //-- Provider of the MQTT facts for the SYSTEM INFO (MQTT) screen
  //-- (installed by the application; see logger_board.h).
  loggerBoardMqttInfoGetter mqttInfoGetter;
} LoggerBoard;

static LoggerBoard board;

//-- Channel labels left of the bar rows on the PHASE LOAD screen; the
//-- total row has no bar label (its header band names the row) and the
//-- encoder pages further to the PHASE POWER screens for the full names.
static const char* const phaseLabels[PANEL_ROWS] = {"L1", "L2", "L3", "Total"};

//-- Heading names of the four power screens (one per phase plus the total).
static const char* const powerScreenNames[PANEL_ROWS] = {"Phase 1", "Phase 2", "Phase 3", "Total"};

static int fontAdvancePx(int height_px);

//-- One boot log line at its row, clipped to the characters the panel
//-- width carries (the 18 px FreeType cell).
static void drawLine(uint8_t row, const char* text)
{
  int chars = ((int)tft_ec11_width() - BOARD_LEFT_X) / fontAdvancePx(BOARD_BOOT_LOG_FONT_PX);

  if (chars > BOARD_CHARS_PER_LINE)
  {
    chars = BOARD_CHARS_PER_LINE;
  }

  char line[BOARD_TEXT_MAX];
  snprintf(line, sizeof line, "%.*s", chars, (text != NULL) ? text : "");

  tft_ec11_draw_text_px(BOARD_LEFT_X, (int)(row * BOARD_LINE_PITCH), line, BOARD_BOOT_LOG_FONT_PX,
                        TFT_EC11_BLACK, TFT_EC11_WHITE);

  //-- The text engine paints only the cells of the text it draws, so the
  //-- tail of a longer previous line would stay on the glass beside a
  //-- shorter one (issue #24). Clear the remainder of the row - from the
  //-- end of the NEW TEXT to the panel's right edge - with the log's
  //-- background: a partial clear per row, never a full repaint. The end
  //-- is the drawn text's own end (issue #60): starting the clear at the
  //-- clip width left every line shorter than the panel carrying the
  //-- previous row's tail beside it.
  int advance = fontAdvancePx(BOARD_BOOT_LOG_FONT_PX);
  int textEnd = BOARD_LEFT_X + (int)strlen(line) * advance;
  int right = (int)tft_ec11_width();
  int y = (int)(row * BOARD_LINE_PITCH);
  int height = BOARD_LINE_PITCH;

  if ((textEnd < right) && (y + height > (int)tft_ec11_height()))
  {
    height = (int)tft_ec11_height() - y;
  }

  if ((textEnd < right) && (height > 0))
  {
    tft_ec11_fill_rect(textEnd, y, right - textEnd, height, TFT_EC11_BLACK);
  }
}

//-- Draws the scrolling log: the newest line stands on the panel's bottom
//-- row and the older ones stack upward from there (issue #51) — while the
//-- log holds fewer lines than the panel shows, the block climbs from the
//-- bottom, so every new line shifts the preceding ones up one row and
//-- lands on the bottom row. Each row is only redrawn when its text
//-- actually changed (the drawn-row cache, emptied by every panel clear):
//-- a redraw pass over an unchanged log — the window tick's, a wake's —
//-- leaves the glass untouched instead of repainting every row.
static void refreshDebugLines(void)
{
  int panelRows = (int)tft_ec11_height() / BOARD_LINE_PITCH;

  if (panelRows > BOARD_LOG_MAX_ROWS)
  {
    panelRows = BOARD_LOG_MAX_ROWS;
  }

  int rows = panelRows;

  if (rows > BOARD_BOOT_LOG_LINES)
  {
    rows = BOARD_BOOT_LOG_LINES;
  }

  //-- The window is the panel height, never the stored line count: once the
  //-- log holds more rows than the panel shows, the oldest ones scroll off
  //-- the top and the newest stay pinned at the bottom row.
  if ((int)board.bootLogCount < rows)
  {
    rows = (int)board.bootLogCount;
  }

  if (rows <= 0)
  {
    return;
  }

  //-- The oldest line the panel still shows and the top row of the block:
  //-- the rows above the block stay empty glass.
  uint8_t first = (board.bootLogCount > (uint8_t)rows) ? (uint8_t)(board.bootLogCount - rows) : 0u;
  int topRow = panelRows - rows;

  //-- The rows redraw bottom-up (issue #56): the sweep follows the block
  //-- that grows upward — the newest line lands first, the shifted rows
  //-- resolve above it.
  for (int row = panelRows - 1; row >= topRow; row--)
  {
    const char* text = board.bootLog[first + (uint8_t)(row - topRow)];

    if (strcmp(board.logRowText[row], text) != 0)
    {
      drawLine((uint8_t)row, text);
      snprintf(board.logRowText[row], sizeof board.logRowText[row], "%s", text);
    }
  }
}

static bool boardEnsurePrepared(void);

//-- Wraps one logical boot log line into physical rows of at most
//-- BOARD_CHARS_PER_LINE characters: words move whole to the next row and a
//-- word longer than the row is broken at its edge, so no line ever loses
//-- its tail to the panel-width clip. At most BOARD_BOOT_LOG_WRAP_MAX_ROWS
//-- rows come out; the boot lines this logger writes never need more.
static uint8_t bootLogWrapLines(const char* text, char rows[][BOARD_TEXT_MAX])
{
  uint8_t count = 0;
  size_t length = strlen(text);
  size_t pos = 0;

  while ((pos < length) && (count < BOARD_BOOT_LOG_WRAP_MAX_ROWS))
  {
    size_t remaining = length - pos;
    size_t take = (remaining <= BOARD_CHARS_PER_LINE) ? remaining : BOARD_CHARS_PER_LINE;

    if (take < remaining)
    {
      //-- Break at the last space inside the row so words stay whole; with
      //-- no space in sight the row breaks hard at its edge.
      size_t split = BOARD_CHARS_PER_LINE;

      for (size_t index = BOARD_CHARS_PER_LINE; index > 1; index--)
      {
        if (text[pos + index - 1] == ' ')
        {
          split = index - 1;
          break;
        }
      }

      take = split;
    }

    memcpy(rows[count], text + pos, take);
    rows[count][take] = '\0';
    pos += take;
    count++;

    //-- Consume the spaces the break ran into so a row never starts with one.
    while ((pos < length) && (text[pos] == ' '))
    {
      pos++;
    }
  }

  return count;
}

//-- Pushes one physical row into the scrolling log: the oldest row makes
//-- room when the log is full. Called with the drawing mutex held.
static void bootLogPushRowLocked(const char* row)
{
  if (board.bootLogCount >= BOARD_BOOT_LOG_LINES)
  {
    //-- Scroll: every stored row moves up one row and the oldest one
    //-- leaves the log for good.
    memmove(&board.bootLog[0], &board.bootLog[1],
            (BOARD_BOOT_LOG_LINES - 1u) * sizeof board.bootLog[0]);
    board.bootLogCount = (uint8_t)(BOARD_BOOT_LOG_LINES - 1u);
  }

  snprintf(board.bootLog[board.bootLogCount], sizeof board.bootLog[0], "%s", row);
  board.bootLogCount++;
}

//-- The append body, called with the drawing mutex held: the line is
//-- wrapped into the physical rows the panel width carries and the oldest
//-- rows make room when the log is full, while the board task renders the
//-- scrolled log on its own stack. The public reporters reach it through
//-- bootLogAppend (which takes the mutex); the encoder navigation in
//-- gotoScreen already holds it and calls this directly (issue #56).
//-- Telegram lines (telegramLine true) stay out while the pre-takeover
//-- pause runs: the pause exists to read the boot lines and a telegram per
//-- second would scroll them off the glass.
static void bootLogAppendLocked(const char* line, bool telegramLine)
{
  if ((line == NULL) || (line[0] == '\0') || !board.available)
  {
    return;
  }

  char rows[BOARD_BOOT_LOG_WRAP_MAX_ROWS][BOARD_TEXT_MAX];
  uint8_t rowCount = bootLogWrapLines(line, rows);

  if (rowCount == 0u)
  {
    return;
  }

  if (telegramLine && board.bootPauseArmed &&
      ((int32_t)(xTaskGetTickCount() - board.bootPauseUntilTick) < 0))
  {
    return;
  }

  for (uint8_t index = 0; index < rowCount; index++)
  {
    bootLogPushRowLocked(rows[index]);
  }

  board.redrawRequested = true;
}

//-- Appends one serious event as a single line: the line is stored whole
//-- and clipped to the panel width when it is drawn (issue #104), never
//-- wrapped onto the rows below the way a long boot line is. The full
//-- reason also reaches the persistent event ring; only the panel copy is
//-- clipped. Called with the drawing mutex held.
static void bootLogAppendEventLocked(const char* line)
{
  if ((line == NULL) || (line[0] == '\0') || !board.available)
  {
    return;
  }

  bootLogPushRowLocked(line);
  board.redrawRequested = true;
}

//-- Appends one line to the scrolling log under the drawing mutex: the log
//-- keeps collecting after the power screens take over, because the log
//-- screen keeps showing the newest lines (issue #18).
static void bootLogAppend(const char* line, bool telegramLine)
{
  if (!boardEnsurePrepared())
  {
    return;
  }

  xSemaphoreTake(board.mutex, portMAX_DELAY);
  bootLogAppendLocked(line, telegramLine);
  xSemaphoreGive(board.mutex);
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

//-- Ascent rows of one pixel-height face: the baseline of the face sits at
//-- row ascent - 1 inside its cell, which lets a 90 px digit bitmap share
//-- its baseline with a 30 px unit text. Safe estimate if the query fails.
static int fontAscentPx(int height_px)
{
  tft_ec11_font_metrics_t metrics = {0, 0, 0, 0};

  if (tft_ec11_get_font_metrics_px(height_px, &metrics) != ESP_OK)
  {
    return (height_px * 3) / 4;
  }

  return (int)metrics.ascent_px;
}

//-- All panel text goes through the component's FreeType pixel-height
//-- rendering: tft_ec11_draw_text_px() clears exactly the cells the text
//-- occupies and paints the Bold face, so the advance and the cell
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

//-- Every screen starts with one dark blue heading row: the screen name
//-- left aligned and the screen function right aligned, both in white on
//-- the dark blue bar. The heading row uses the 21 px face for the
//-- name and the function on every screen alike. The heading never changes within a screen:
//-- while the band already carries it, a data redraw leaves it untouched
//-- (the only-changed-positions agreement); a screen change or a panel
//-- clear invalidates it first (invalidateScreenContent).
static void drawScreenTitle(int panelWidth, const char* name, const char* rightText)
{
  if (board.headerDrawn)
  {
    return;
  }

  tft_ec11_fill_rect(0, 0, panelWidth, PANEL_NAME_H, PANEL_HEADING_COLOR);
  tft_ec11_draw_text_px(PANEL_EDGE_MARGIN, (PANEL_NAME_H - FONT_TITLE_PX) / 2, name, FONT_TITLE_PX,
                        PANEL_HEADING_COLOR, TFT_EC11_WHITE);

  if ((rightText != NULL) && (rightText[0] != '\0'))
  {
    drawRightAlignedText((PANEL_NAME_H - FONT_TITLE_PX) / 2, panelWidth, rightText,
                         PANEL_EDGE_MARGIN, FONT_TITLE_PX, PANEL_HEADING_COLOR, TFT_EC11_WHITE);
  }

  board.headerDrawn = true;
}

//-- Centre-zero bar of the given height starting at trackX and carrying
//-- only its centre zero label; the integer scale labels of the ladder sit
//-- in the watt row below the bar (see drawPowerRow). The whole track
//-- keeps PANEL_BAR_MARGIN pixels from the panel edges, so even a
//-- full-scale bar never touches the border.
static void drawBar(int y, int trackX, int trackWidth, float watts, uint16_t scale, int barHeight)
{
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
  int labelWidth = fontAdvancePx(FONT_VALUE_PX);
  tft_ec11_draw_text_px(mid - labelWidth / 2, labelY, "0", FONT_VALUE_PX, PANEL_BAR_BG,
                        PANEL_TICK_COLOR);

  //-- The centre tick stays on top so the zero label never covers it.
  tft_ec11_fill_rect(mid - 1, y, 2, barHeight, PANEL_TICK_COLOR);
}

//-- One PHASE LOAD row. The three phase rows carry no header band any
//-- more: the channel label stands left of the bar and the import or
//-- export watts of the phase under it. The total row keeps its header
//-- band (row name left, absolute current and voltage right), its bar and
//-- the row under it carrying the integer scale labels beside the import
//-- or export watts. Every bar track starts right of the label column so
//-- all centre ticks line up; the track keeps PANEL_BAR_MARGIN pixels from
//-- the panel edges.
static void drawPowerRow(int index, float watts, float amps, float volts, int y, int rowHeight,
                         int panelWidth, uint16_t scale, bool isTotal)
{
  char text[32];
  int trackX = PANEL_EDGE_MARGIN + 2 * fontAdvancePx(FONT_HEADER_ROW_PX) + 8;
  int trackWidth = panelWidth - PANEL_BAR_MARGIN - trackX;
  int contentHeight = PANEL_BAR_H + 2 + FONT_WATT_PX;
  int barY = isTotal ? y + FONT_HEADER_ROW_PX : y + (rowHeight - contentHeight) / 2;
  int wattY = barY + PANEL_BAR_H + 2;

  //-- The whole row body is white: the bar margins and the strip under the
  //-- bar never show the cleared black background.
  tft_ec11_fill_rect(0, y, panelWidth, rowHeight, TFT_EC11_WHITE);

  if (isTotal)
  {
    //-- Header band of the total row: row name left and the absolute
    //-- current right before the voltage, in the 17 px face in black on
    //-- white. The amperage always reads as a magnitude, never with a sign.
    drawLeftText(y, phaseLabels[index], FONT_HEADER_ROW_PX, TFT_EC11_WHITE, TFT_EC11_BLACK);

    snprintf(text, sizeof text, "%.1fA  %.1fV", (double)fabsf(amps), (double)volts);
    drawRightAlignedText(y, panelWidth, text, PANEL_EDGE_MARGIN, FONT_HEADER_ROW_PX, TFT_EC11_WHITE,
                         TFT_EC11_BLACK);
  }
  else
  {
    //-- Channel label left of the bar (L1..L3); the total row names
    //-- itself in its header band instead of a bar label.
    drawLeftText(barY, phaseLabels[index], FONT_HEADER_ROW_PX, TFT_EC11_WHITE, TFT_EC11_BLACK);
  }

  drawBar(barY, trackX, trackWidth, watts, scale, PANEL_BAR_H);

  //-- Under every bar the import or export watts of that row: the direction
  //-- word of the net flow (consumption red, feed-in green, a measured zero
  //-- black) with the unsigned watt figure, centred under the bar track.
  if (watts < -0.049f)
  {
    snprintf(text, sizeof text, "Import %.1f W", (double)fabsf(watts));
  }
  else if (watts > 0.049f)
  {
    snprintf(text, sizeof text, "Export %.1f W", (double)fabsf(watts));
  }
  else
  {
    snprintf(text, sizeof text, "%.1f W", (double)fabsf(watts));
  }

  int wattTextWidth = (int)strlen(text) * fontAdvancePx(FONT_WATT_PX);
  int wattTextX = trackX + (trackWidth - wattTextWidth) / 2;

  if (wattTextX < 0)
  {
    wattTextX = 0;
  }

  tft_ec11_draw_text_px(wattTextX, wattY, text, FONT_WATT_PX, TFT_EC11_WHITE,
                        signedValueColor(watts));

  //-- The integer scale labels of the ladder sit in the total row only,
  //-- beside the watt figure and lined up with the bar track edges.
  if (isTotal)
  {
    snprintf(text, sizeof text, "-%" PRIu16, scale);
    tft_ec11_draw_text_px(trackX, wattY, text, FONT_VALUE_PX, TFT_EC11_WHITE, PANEL_TICK_COLOR);

    snprintf(text, sizeof text, "%" PRIu16, scale);
    drawRightAlignedText(wattY, panelWidth, text, PANEL_BAR_MARGIN, FONT_VALUE_PX, TFT_EC11_WHITE,
                         PANEL_TICK_COLOR);
  }

  //-- Thin divider under the row keeps the rows apart.
  tft_ec11_fill_rect(PANEL_EDGE_MARGIN, y + rowHeight - 1, panelWidth - 2 * PANEL_EDGE_MARGIN, 1,
                     PANEL_BAR_BG);
}

//-- Dark blue status row at the very bottom of every screen: only the
//-- accepted telegram count, left aligned in white. The rejected counter
//-- stays on the SYSTEM INFO (Reception) screen instead. No date/time and
//-- no button hints.
static void drawStatusLine(int panelWidth, int panelHeight)
{
  int y = panelHeight - PANEL_STATUS_H;
  int textY = y + (PANEL_STATUS_H - FONT_STAMP_PX) / 2;
  char status[BOARD_TEXT_MAX + 24];

  //-- The accepted-telegram label reads `Telgrms`; the 21 px face keeps the
  //-- whole count at realistic digit counts.
  snprintf(status, sizeof status, "Telgrms %" PRIu32, board.panel.acceptedCount);

  int maxChars = (panelWidth - 2 * PANEL_EDGE_MARGIN) / fontAdvancePx(FONT_STAMP_PX);

  if ((maxChars >= 0) && ((int)strlen(status) > maxChars))
  {
    status[maxChars] = '\0';
  }

  tft_ec11_fill_rect(0, y, panelWidth, PANEL_STATUS_H, PANEL_HEADING_COLOR);
  drawLeftText(textY, status, FONT_STAMP_PX, PANEL_HEADING_COLOR, TFT_EC11_WHITE);
}

static void drawPanel(void)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  uint16_t scale = loggerBoardPickPowerScale(snapshot);
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  int bodyTop = PANEL_TITLE_H;
  int bodyHeight = height - PANEL_TITLE_H - PANEL_STATUS_H;
  int phaseRowHeight = (bodyHeight - PANEL_TOTAL_ROW_H) / 3;

  //-- The heading row prints the screen name left and the screen function
  //-- right; the meter date/time travels on the status row instead.
  drawScreenTitle(width, "Phase Load", "Watt bars");

  for (int row = 0; row < PANEL_ROWS; row++)
  {
    int y = bodyTop + row * phaseRowHeight;
    int rowHeight = (row < 3) ? phaseRowHeight : bodyHeight - 3 * phaseRowHeight;
    float watts = (row < 3) ? snapshot->phaseWatts[row] : snapshot->totalWatts;
    float amps = (row < 3) ? snapshot->phaseAmps[row] : snapshot->totalAmps;
    float volts = (row < 3) ? snapshot->phaseVolts[row] : snapshot->totalVolts;

    drawPowerRow(row, watts, amps, volts, y, rowHeight, width, scale, (row == PANEL_ROWS - 1));
  }

  drawStatusLine(width, height);
}

//-- --------------------------------------------------------------------------
//-- [Actual] screen: the last 5 hours as one bar column per five-minute window
//-- --------------------------------------------------------------------------

//-- Scale ladder of the [Actual] energy bars: whole watt-hour steps from
//-- 5 Wh up to 10000 Wh, on the same ladder-and-rule shape as the SPA
//-- Actual Graph (WH_STEPS in app.js) — the smallest step whose fifth grid
//-- line still reaches the largest window energy — so the panel scales
//-- identically to the web view; a window above that stays on the top step.
static const uint16_t windowScaleLadder[] = {5u,   10u,   20u,   50u,   100u,  200u,
                                             500u, 1000u, 2000u, 5000u, 10000u};

#define WINDOW_SCALE_LADDER_COUNT (sizeof(windowScaleLadder) / sizeof(windowScaleLadder[0]))

static uint16_t windowScaleFor(float maxWh)
{
  for (size_t index = 0u; index < WINDOW_SCALE_LADDER_COUNT; index++)
  {
    if (maxWh <= 5.0f * (float)windowScaleLadder[index])
    {
      return windowScaleLadder[index];
    }
  }

  return windowScaleLadder[WINDOW_SCALE_LADDER_COUNT - 1u];
}

//-- One scale edge of the [Actual] plot: the smallest whole number of steps
//-- that fits the energy value, at least one step — the rounding of the SPA
//-- graphScale, so each direction that carries data spans whole steps of
//-- the shared ladder.
static float windowScaleEdge(float wh, uint16_t step)
{
  float steps = ceilf(wh / (float)step);

  if (steps < 1.0f)
  {
    steps = 1.0f;
  }

  return steps * (float)step;
}

//-- Closes the window in progress into the ring (called under the drawing
//-- mutex): its bar carries the energy the window consumed and returned,
//-- integrated from the snapshots that arrived within it; a window without
//-- a single telegram closes as an empty bar. The ring keeps at most
//-- BOARD_WINDOW_SLOTS - 1 closed windows — the right-most column always
//-- belongs to the window in progress — so closing makes the oldest one
//-- leave the screen on the left.
static void windowCloseCurrent(void)
{
  if (board.windowCount >= (BOARD_WINDOW_SLOTS - 1u))
  {
    memmove(&board.windowRing[0], &board.windowRing[1],
            (BOARD_WINDOW_SLOTS - 2u) * sizeof board.windowRing[0]);
    board.windowCount = (uint8_t)(BOARD_WINDOW_SLOTS - 2u);
  }

  board.windowRing[board.windowCount].importWh = board.windowImportWh;
  board.windowRing[board.windowCount].exportWh = board.windowExportWh;
  board.windowCount++;

  board.windowImportWh = 0.0f;
  board.windowExportWh = 0.0f;
}

//-- Closes every elapsed five-minute window into the ring (called under the
//-- drawing mutex): the right-most column always belongs to the window in
//-- progress, so closing scrolls the window one column to the left. The
//-- bounded loop keeps one call cheap; a silence far longer than the whole
//-- ring resynchronises the clock instead of replaying empty windows.
static void windowAdvanceLocked(TickType_t nowTick)
{
  const TickType_t windowTicks = pdMS_TO_TICKS(BOARD_WINDOW_SECONDS * 1000u);
  uint8_t closed = 0u;

  while (((int32_t)(nowTick - board.windowStartTick) >= (int32_t)windowTicks) &&
         (closed < BOARD_WINDOW_SLOTS))
  {
    windowCloseCurrent();
    board.windowStartTick += windowTicks;

    //-- The integration baseline carries over: the watts of the last
    //-- snapshot are the best estimate of the window boundary, and the
    //-- clock restarts at the new anchor so the next snapshot integrates
    //-- from here.
    board.windowPrevTick = board.windowStartTick;
    board.redrawRequestedActualBody = true;
    closed++;
  }

  if ((int32_t)(nowTick - board.windowStartTick) >= (int32_t)windowTicks)
  {
    board.windowStartTick = nowTick;
  }
}

//-- Advances the [Actual] window clock (called from the board task under
//-- the drawing mutex, lit or dark): every five minutes the window in
//-- progress closes into the ring and a new one starts in the right-most
//-- column, so the screen presents the newest window the moment it is
//-- looked at.
static void windowTickAdvance(void)
{
  if (!board.available || !board.panelActive)
  {
    return;
  }

  windowAdvanceLocked(xTaskGetTickCount());
}

//-- One scale label of the [Actual] plot: right-aligned in the narrow left
//-- column beside the plot, vertically centred on the given plot row and
//-- clamped into the plot body so a label at an edge stays on the glass.
static void drawWindowLabel(int plotLeft, int lineY, const char* text, int plotTop, int plotBottom)
{
  int x = plotLeft - 4 - (int)strlen(text) * fontAdvancePx(FONT_ACTUAL_LABEL_PX);
  int y = lineY - FONT_ACTUAL_LABEL_PX / 2;

  if (y < plotTop)
  {
    y = plotTop;
  }

  if (y > plotBottom - FONT_ACTUAL_LABEL_PX)
  {
    y = plotBottom - FONT_ACTUAL_LABEL_PX;
  }

  tft_ec11_draw_text_px(x, y, text, FONT_ACTUAL_LABEL_PX, TFT_EC11_WHITE, PANEL_TICK_COLOR);
}

//-- Draws the division lines of one direction of the [Actual] plot: the
//-- largest window energy of the direction becomes the edge line right at
//-- the plot edge, and the side between the zero line and that edge is
//-- split into roughly equal parts whose boundaries are rounded to a nice
//-- multiple — half a decade of the boundary's own magnitude — so the
//-- lines stay on round values and keep about the same distance. Tall
//-- sides carry two division lines besides the edge (three lines plus the
//-- zero line), mid-sized sides one, short sides keep the edge line only
//-- so their labels stay readable. The lines grow upwards for import and
//-- downwards for export.
static void drawWindowScaleSide(int plotLeft, int plotWidth, int plotTop, int plotBottom, int zeroY,
                                float scaleSpan, float edge, int upward)
{
  char text[16];
  int plotHeight = plotBottom - plotTop;
  int sideHeight;
  int count;
  float previous = 0.0f;
  int edgeY;
  int lineY;

  if (edge <= 0.0f)
  {
    return;
  }

  //-- How many division lines fit between the zero line and the edge with
  //-- readable labels: about 24 px per line at the very least.
  sideHeight = (int)((float)plotHeight * edge / scaleSpan);

  if (sideHeight >= 72)
  {
    count = 2;
  }
  else if (sideHeight >= 48)
  {
    count = 1;
  }
  else
  {
    count = 0;
  }

  //-- The edge line carries the largest window energy of the direction.
  edgeY = upward ? plotTop : plotBottom - 1;

  tft_ec11_fill_rect(plotLeft, edgeY, plotWidth, 1, PANEL_GRID_COLOR);

  snprintf(text, sizeof text, "%u", (unsigned)edge);
  drawWindowLabel(plotLeft, edgeY, text, plotTop, plotBottom);

  //-- The division lines at the rounded part boundaries below the edge.
  for (int index = 1; index <= count; index++)
  {
    float value = edge * (float)index / (float)(count + 1);
    float decade = powf(10.0f, floorf(log10f(value)));
    float unit = decade / 2.0f;
    float nice = roundf(value / unit) * unit;

    //-- Keep the boundaries rising towards the edge and clear of it.
    if (nice <= previous)
    {
      nice = previous + unit;
    }

    if (nice >= edge)
    {
      break;
    }

    previous = nice;

    lineY = upward ? (zeroY - (int)(nice * (float)plotHeight / scaleSpan))
                   : (zeroY + (int)(nice * (float)plotHeight / scaleSpan));

    if (lineY < plotTop)
    {
      lineY = plotTop;
    }

    if (lineY > plotBottom - 1)
    {
      lineY = plotBottom - 1;
    }

    tft_ec11_fill_rect(plotLeft, lineY, plotWidth, 1, PANEL_GRID_COLOR);

    snprintf(text, sizeof text, "%u", (unsigned)nice);
    drawWindowLabel(plotLeft, lineY, text, plotTop, plotBottom);
  }
}

//-- The [Actual] screen: ~60 bars of five minutes each (the last 5 hours,
//-- window, newest at the right edge (issue #74). Every column carries the
//-- energy its window consumed as a red bar above the zero line and the
//-- energy it returned as a green bar below it, in Wh — the total channel
//-- without phase distinction, like the SPA Actual Graph. The right-most
//-- column is the window in progress: its bar carries the energy integrated
//-- from the snapshots that arrived within it and grows with every accepted
//-- telegram; when the window closes its bar joins the ring and the whole
//-- plot scrolls one column to the left, the oldest column leaving the
//-- screen. The scale follows the SPA Actual Graph: the smallest ladder
//-- step (5..10000 Wh) whose fifth grid line reaches the largest window
//-- energy, each direction rounded up to whole steps (at least one), so the
//-- zero line sits proportionally where the two directions need their
//-- space. Each direction carries its edge line at the plot edge — the
//-- largest window energy of that direction — plus up to two further
//-- division lines at roughly equal distance, all on rounded values and
//-- labelled in a narrow left column beside the plot; the zero line carries
//-- its 0 label.
static void drawActualView(void)
{
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  int labelAdvance = fontAdvancePx(FONT_ACTUAL_LABEL_PX);
  int labelColumn = 5 * labelAdvance + 6;
  int plotLeft = PANEL_EDGE_MARGIN + labelColumn;
  int plotWidth = width - PANEL_EDGE_MARGIN - plotLeft;
  int plotTop = PANEL_TITLE_H;
  int plotBottom = height - PANEL_STATUS_H;
  int plotHeight = plotBottom - plotTop;
  int lastColumn = BOARD_WINDOW_SLOTS - 1;
  float maxImport = 0.0f;
  float maxExport = 0.0f;

  drawScreenTitle(width, "ACTUAL", "Wh / 5 min");

  //-- The plot body stays white.
  tft_ec11_fill_rect(0, PANEL_TITLE_H, width, plotBottom - PANEL_TITLE_H, TFT_EC11_WHITE);

  //-- The window: the closed windows of the ring and the accumulated energy
  //-- of the window in progress; the scale follows the largest of them.
  for (uint8_t index = 0u; index < board.windowCount; index++)
  {
    if (board.windowRing[index].importWh > maxImport)
    {
      maxImport = board.windowRing[index].importWh;
    }

    if (board.windowRing[index].exportWh > maxExport)
    {
      maxExport = board.windowRing[index].exportWh;
    }
  }

  if (board.windowImportWh > maxImport)
  {
    maxImport = board.windowImportWh;
  }

  if (board.windowExportWh > maxExport)
  {
    maxExport = board.windowExportWh;
  }

  uint16_t step = windowScaleFor((maxImport > maxExport) ? maxImport : maxExport);

  //-- The two scale edges follow the SPA Actual Graph rounding: each side
  //-- that carries data spans the smallest whole number of steps that fits
  //-- its largest window energy (at least one step), so the zero line sits
  //-- proportionally where the two directions really need their space —
  //-- the import share of the span above the line, like the web view.
  float scaleTop = (maxImport > 0.0f) ? windowScaleEdge(maxImport, step) : 0.0f;
  float scaleBottom = (maxExport > 0.0f) ? -windowScaleEdge(maxExport, step) : 0.0f;
  float scaleSpan = scaleTop - scaleBottom;

  //-- The zero line stays one row clear of the status band so the status
  //-- fill cannot cover it.
  int zeroY = plotBottom;

  if (scaleSpan > 0.0f)
  {
    zeroY = plotTop + (int)((float)plotHeight * scaleTop / scaleSpan);
  }

  if (zeroY > plotBottom - 1)
  {
    zeroY = plotBottom - 1;
  }

  //-- The division lines of both directions: the import side grows upwards
  //-- from the zero line to the import edge, the export side downwards to
  //-- the export edge. Each side carries its edge line — the largest window
  //-- energy of the direction — plus as many roughly equally spaced
  //-- division lines as its height allows, all on rounded values.
  drawWindowScaleSide(plotLeft, plotWidth, plotTop, plotBottom, zeroY, scaleSpan, scaleTop, 1);
  drawWindowScaleSide(plotLeft, plotWidth, plotTop, plotBottom, zeroY, scaleSpan, -scaleBottom, 0);

  tft_ec11_fill_rect(plotLeft, zeroY, plotWidth, 1, PANEL_TICK_COLOR);
  drawWindowLabel(plotLeft, zeroY, "0", plotTop, plotBottom);

  //-- The columns: the window in progress in the right-most column, the
  //-- closed windows of the ring left of it, the newest closed window
  //-- closest to it. Empty columns stay white.
  for (int offset = 0; offset <= (int)board.windowCount; offset++)
  {
    int column = lastColumn - offset;
    float importWh;
    float exportWh;

    if (offset == 0)
    {
      importWh = board.windowImportWh;
      exportWh = board.windowExportWh;
    }
    else
    {
      importWh = board.windowRing[board.windowCount - (uint8_t)offset].importWh;
      exportWh = board.windowRing[board.windowCount - (uint8_t)offset].exportWh;
    }

    if ((importWh <= 0.0f) && (exportWh <= 0.0f))
    {
      continue;
    }

    int slotStart = plotLeft + (column * plotWidth) / BOARD_WINDOW_SLOTS;
    int slotEnd = plotLeft + ((column + 1) * plotWidth) / BOARD_WINDOW_SLOTS;
    int slotWidth = slotEnd - slotStart;
    int barWidth = slotWidth - 1;

    if (barWidth < 2)
    {
      barWidth = 2;
    }

    int barX = slotStart + (slotWidth - barWidth) / 2;

    if (importWh > 0.0f)
    {
      int barHeight = (int)(importWh * (float)plotHeight / scaleSpan);
      int importLimit = zeroY - plotTop;

      if (barHeight > importLimit)
      {
        barHeight = importLimit;
      }

      if (barHeight > 0)
      {
        tft_ec11_fill_rect(barX, zeroY - barHeight, barWidth, barHeight, PANEL_CONSUME_COLOR);
      }
    }

    if (exportWh > 0.0f)
    {
      int barHeight = (int)(exportWh * (float)plotHeight / scaleSpan);
      int exportLimit = plotBottom - zeroY - 1;

      if (barHeight > exportLimit)
      {
        barHeight = exportLimit;
      }

      if (barHeight > 0)
      {
        tft_ec11_fill_rect(barX, zeroY + 1, barWidth, barHeight, PANEL_PRODUCE_COLOR);
      }
    }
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

//-- Blit one 90 px digit bitmap of the PHASE POWER value: the bits are
//-- packed one per pixel (rows MSB first), so every horizontal run of lit
//-- bits becomes one fill-rect through the component primitive.
static void drawBigDigit(int x, int y, char digit, uint16_t color)
{
  int index = digit - '0';

  if ((index < 0) || (index >= BOARD_BIG_DIGIT_COUNT))
  {
    return;
  }

  for (int row = 0; row < BOARD_BIG_DIGIT_CELL_H; row++)
  {
    const uint8_t* rowBits = &boardBigDigitBits[index][row * BOARD_BIG_DIGIT_ROW_BYTES];
    int column = 0;

    while (column < BOARD_BIG_DIGIT_CELL_W)
    {
      while ((column < BOARD_BIG_DIGIT_CELL_W) &&
             !((rowBits[column >> 3] >> (7 - (column & 7))) & 1u))
      {
        column++;
      }

      int runStart = column;

      while ((column < BOARD_BIG_DIGIT_CELL_W) &&
             ((rowBits[column >> 3] >> (7 - (column & 7))) & 1u))
      {
        column++;
      }

      if (column > runStart)
      {
        tft_ec11_fill_rect(x + runStart, y + row, column - runStart, 1, color);
      }
    }
  }
}

//-- Phase power screen: one per phase plus the total. The channel shows
//-- only its active direction on the white body: the word Import (net
//-- delivered, red) or Export (net returned, green) left aligned just under
//-- the heading row in the 20 px face — the total screen reads Total in
//-- black instead — the watts of that direction (never signed, the
//-- direction word carries the sign) as 90 px digit bitmaps — three times
//-- the largest exposed face of the text engine — with the unit W behind
//-- them at the 30 px face on the same baseline, the whole value optically
//-- centred in the display body (the digit ink block sits exactly on the
//-- body centre; it steps down to one 30 px face string when the digits
//-- would not fit), and the running cost of
//-- exactly that channel's flow — its own kilowatts times the direction's
//-- price per kWh — as a plain black 19 px line above the status row; no
//-- frames anywhere.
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
  //-- The total screen names its channel instead of a direction: Total in
  //-- black, the neutral colour every total label on the panel carries.
  const char* directionLabel = isTotal ? "Total" : (isImport ? "Import" : "Export");
  uint16_t labelColor = isTotal ? TFT_EC11_BLACK : directionColor;
  //-- The direction word sits a little lower than right under the header.
  int labelY = PANEL_TITLE_H + 12;
  int costY = height - PANEL_STATUS_H - FONT_COST_PX - 4;
  float costPerKwh = NAN;
  float returnPerKwh = NAN;
  uint8_t dynamicPrices = 0u;
  char currency[LOGGER_BOARD_CURRENCY_MAX] = "EUR";
  char text[32];

  //-- The effective price per kWh for both directions, from the provider the
  //-- application installed.
  if (board.tariffGetter != NULL)
  {
    dynamicPrices = board.tariffGetter(snapshot->tariffIndicator, &costPerKwh, &returnPerKwh,
                                       currency, sizeof currency);
  }

  if (currency[0] == '\0')
  {
    snprintf(currency, sizeof currency, "EUR");
  }

  //-- The heading names the screen kind left aligned and the channel right
  //-- aligned: Import/Export on the left, Phase 1..3 or Total on the right.
  drawScreenTitle(width, "Import/Export", powerScreenNames[powerIndex]);
  tft_ec11_fill_rect(0, PANEL_TITLE_H, width, height - PANEL_TITLE_H - PANEL_STATUS_H,
                     TFT_EC11_WHITE);

  drawLeftText(labelY, directionLabel, FONT_DIRECTION_PX, TFT_EC11_WHITE, labelColor);

  //-- The value is optically centred in the display body: the ink block of
  //-- the 90 px digit bitmaps (the rows the generator measured, not the
  //-- full cell with its empty rows) sits exactly on the body centre, the
  //-- unit W at the 30 px face shares the baseline of the digits; the whole
  //-- value only steps down to one 30 px face string when the digits would
  //-- not fit.
  int bodyTop = PANEL_TITLE_H;
  int bodyHeight = height - PANEL_TITLE_H - PANEL_STATUS_H;
  char valueText[16];
  int digitCount = 0;
  int unitAdvance = fontAdvancePx(FONT_UNIT_PX);
  int bigValueWidth = 0;

  snprintf(valueText, sizeof valueText, "%.0f", (double)shownWatts);
  digitCount = (int)strlen(valueText);
  bigValueWidth = digitCount * BOARD_BIG_DIGIT_CELL_W + 2 * unitAdvance;

  if ((bigValueWidth <= width - 2 * PANEL_EDGE_MARGIN) && (BOARD_BIG_DIGIT_CELL_H <= bodyHeight))
  {
    int valueX = (width - bigValueWidth) / 2;
    int inkCenter = (BOARD_BIG_DIGIT_INK_TOP + BOARD_BIG_DIGIT_INK_BOTTOM + 1) / 2;
    int cellY = bodyTop + bodyHeight / 2 - inkCenter;
    int baselineY = cellY + BOARD_BIG_DIGIT_BASELINE;

    if (valueX < 0)
    {
      valueX = 0;
    }

    for (int index = 0; index < digitCount; index++)
    {
      drawBigDigit(valueX + index * BOARD_BIG_DIGIT_CELL_W, cellY, valueText[index],
                   directionColor);
    }

    tft_ec11_draw_text_px(valueX + digitCount * BOARD_BIG_DIGIT_CELL_W,
                          baselineY - fontAscentPx(FONT_UNIT_PX), " W", FONT_UNIT_PX,
                          TFT_EC11_WHITE, directionColor);
  }
  else
  {
    snprintf(text, sizeof text, "%.0f W", (double)shownWatts);

    int valueHeight = bigValueHeight(text, width - 2 * PANEL_EDGE_MARGIN, bodyHeight);
    int valueY = bodyTop + (bodyHeight - valueHeight) / 2;

    drawCenteredText(valueY, width, text, valueHeight, TFT_EC11_WHITE, directionColor);
  }

  //-- The cost line is the money rate of this channel's own flow: its
  //-- kilowatts times the price per kWh of the shown direction (import
  //-- price while Importing, return price while Exporting), so every phase
  //-- screen and the total show their own amount instead of the one shared
  //-- price. Kilowatts times euro per kWh is the cost per hour.
  float pricePerKwh = isImport ? costPerKwh : returnPerKwh;
  double costAmount = ((double)shownWatts / 1000.0) * (double)pricePerKwh;

  uint8_t dynamicBit =
      isImport ? LOGGER_BOARD_PRICE_IMPORT_DYNAMIC : LOGGER_BOARD_PRICE_EXPORT_DYNAMIC;

  if (isnan(pricePerKwh))
  {
    snprintf(text, sizeof text, "Cost kWh. no price");
  }
  else
  {
    snprintf(text, sizeof text, "Cost kWh. %s %.2f%s", currency, costAmount,
             ((dynamicPrices & dynamicBit) != 0u) ? " dyn" : "");
  }
  drawLeftText(costY, text, FONT_COST_PX, TFT_EC11_WHITE, TFT_EC11_BLACK);

  drawStatusLine(width, height);
}

//-- Line pitch of the system information screens: the 20 px cell plus a
//-- 1 px gap, so every line stays on its own row; at most eight lines
//-- stand in a body (four label/value fields), well inside the 192 px
//-- body of a landscape panel.
#define SYSTEM_LINE_PITCH 21

//-- One body line of the system information screens in its colour (a label
//-- in the dark navy tone, a value in black). No line ever carries an
//-- ellipsis: every screen holds at most four label/value fields, so a
//-- label (at most 15 characters) and an indented value always fit the
//-- panel width; the clip below is only a guard against abnormal data.
//--
//-- Only-changed-positions redraw: every body line keeps its last drawn
//-- text in the line cache (keyed by its row, unique within a screen). A
//-- line whose text is unchanged already stands on the glass and is left
//-- untouched; a changed line first wipes its previous cells, because the
//-- text engine clears only the cells the new text occupies and a shorter
//-- new text would otherwise leave the tail of the old one behind. The
//-- cache is emptied by every panel clear (invalidateScreenContent).
static void drawSystemLine(int* y, const char* text, int panelWidth, uint16_t color)
{
  char clipped[64];
  int maxChars = (panelWidth - 2 * PANEL_EDGE_MARGIN) / fontAdvancePx(FONT_SYSTEM_PX);

  if ((int)strlen(text) > maxChars)
  {
    snprintf(clipped, sizeof clipped, "%.*s", maxChars, text);
    text = clipped;
  }

  SystemLineSlot* slot = NULL;

  for (uint8_t index = 0; index < board.systemLineCount; index++)
  {
    if (board.systemLines[index].y == *y)
    {
      slot = &board.systemLines[index];
      break;
    }
  }

  if (slot == NULL)
  {
    if (board.systemLineCount < SYSTEM_LINE_CACHE_MAX)
    {
      slot = &board.systemLines[board.systemLineCount];
      slot->y = *y;
      board.systemLineCount++;
    }
  }
  else if (strcmp(slot->text, text) == 0)
  {
    //-- Unchanged: the line already stands on the glass at this row.
    *y += SYSTEM_LINE_PITCH;
    return;
  }
  else
  {
    //-- Changed: wipe the previous cells first so the tail of a longer old
    //-- text cannot survive under a shorter new one.
    int oldWidth = (int)strlen(slot->text) * fontAdvancePx(FONT_SYSTEM_PX);
    tft_ec11_fill_rect(PANEL_EDGE_MARGIN, *y, oldWidth, FONT_SYSTEM_PX, TFT_EC11_WHITE);
  }

  drawLeftText(*y, text, FONT_SYSTEM_PX, TFT_EC11_WHITE, color);

  if (slot != NULL)
  {
    snprintf(slot->text, sizeof slot->text, "%s", text);
  }

  *y += SYSTEM_LINE_PITCH;
}

//-- One labelled fact of the system information screens: the label stands
//-- alone on its line in the dark navy tone and the value follows on the
//-- line below, indented by three characters in black. Splitting label and
//-- value over two lines keeps every fact whole — no value is ever cut
//-- short with an ellipsis on a realistic reading.
static void drawSystemField(int* y, int panelWidth, const char* label, const char* value)
{
  drawSystemLine(y, label, panelWidth, PANEL_HEADER_COLOR);

  char line[64];

  snprintf(line, sizeof line, "   %s", value);
  drawSystemLine(y, line, panelWidth, TFT_EC11_BLACK);
}

//-- The heading band, the white body fill, the cached system lines and the
//-- log screen's drawn rows only describe what is currently on the glass;
//-- every panel clear invalidates them, so the next draw presents them in
//-- full again. Called under the drawing mutex, right after every
//-- tft_ec11_clear().
static void invalidateScreenContent(void)
{
  board.headerDrawn = false;
  board.systemBodyFilled = false;
  board.systemLineCount = 0;
  memset(board.logRowText, 0, sizeof board.logRowText);
}

//-- The white body of the system information screens is only repainted when
//-- the glass was cleared: the change-only line redraw leaves the unchanged
//-- lines standing on the existing white instead of wiping the whole body.
static void systemBodyFill(int panelWidth, int panelHeight)
{
  if (board.systemBodyFilled)
  {
    return;
  }

  tft_ec11_fill_rect(0, PANEL_TITLE_H, panelWidth, panelHeight - PANEL_TITLE_H - PANEL_STATUS_H,
                     TFT_EC11_WHITE);
  board.systemBodyFilled = true;
}

//-- --------------------------------------------------------------------------
//-- The armed restart question (issue #23, expanded by issue #36)
//-- --------------------------------------------------------------------------

//-- The question of the armed gesture: "Restart" with "Are you sure?"
//-- below it and the hint "Press Short to Restart" in the smaller face
//-- under that (issue #52), centred on the cleared glass as one block —
//-- white on the black clear, like the boot log. The texts stand alone:
//-- the armed question carries no heading or status row.
static void drawGestureQuestion(void)
{
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  int gap = BOARD_GESTURE_FONT_PX / 2;
  int blockHeight = 2 * BOARD_GESTURE_FONT_PX + BOARD_GESTURE_HINT_FONT_PX + 2 * gap;
  int y = (height - blockHeight) / 2;

  if (y < 0)
  {
    y = 0;
  }

  drawCenteredText(y, width, "Restart", BOARD_GESTURE_FONT_PX, TFT_EC11_BLACK, TFT_EC11_WHITE);
  drawCenteredText(y + BOARD_GESTURE_FONT_PX + gap, width, "Are you sure?", BOARD_GESTURE_FONT_PX,
                   TFT_EC11_BLACK, TFT_EC11_WHITE);
  drawCenteredText(y + 2 * BOARD_GESTURE_FONT_PX + 2 * gap, width, "Press Short to Restart",
                   BOARD_GESTURE_HINT_FONT_PX, TFT_EC11_BLACK, TFT_EC11_WHITE);
}

//-- The long press that arms the gesture: the panel is emptied and the
//-- question takes the glass over until the completing press or the
//-- expiry of the window ends it.
static void showGestureArmed(void)
{
  tft_ec11_clear();
  invalidateScreenContent();
  drawGestureQuestion();
}

//-- The completing press: the syncing notice owns the glass while the
//-- registered callback synchronises the ring files and reboots.
static void drawGestureSyncing(void)
{
  int height = (int)tft_ec11_height();

  tft_ec11_clear();
  invalidateScreenContent();
  drawCenteredText((height - BOARD_GESTURE_FONT_PX) / 2, (int)tft_ec11_width(), "Syncing..",
                   BOARD_GESTURE_FONT_PX, TFT_EC11_BLACK, TFT_EC11_WHITE);
}

//-- System information screen one: the telegram counters, every label
//-- title case in the 20 px face on its own line and its value indented
//-- three characters on the line below, so no fact is ever cut short.
static void drawSystemTelegramView(void)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  char value[32];
  int y = PANEL_TITLE_H + 2;

  drawScreenTitle(width, "System Info", "Reception");
  systemBodyFill(width, height);

  snprintf(value, sizeof value, "%" PRIu32, snapshot->acceptedCount);
  drawSystemField(&y, width, "Accepted", value);

  snprintf(value, sizeof value, "%" PRIu32, snapshot->rejectedCount);
  drawSystemField(&y, width, "Rejected", value);

  drawStatusLine(width, height);
}

//-- System information screen two: the P1 input facts (country, profile
//-- and both polarities), labels on their own lines and values indented
//-- three characters below them.
static void drawSystemP1InputView(void)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  int y = PANEL_TITLE_H + 2;

  drawScreenTitle(width, "System Info", "P1 Input");
  systemBodyFill(width, height);

  drawSystemField(&y, width, "Country",
                  (snapshot->countryCode[0] != '\0') ? snapshot->countryCode : "?");

  drawSystemField(&y, width, "Profile",
                  (snapshot->profileId[0] != '\0') ? snapshot->profileId : "?");

  drawSystemField(&y, width, "Rx Polarity", snapshot->rxInverted ? "Inverted" : "Normal");

  drawSystemField(&y, width, "Tx Polarity", snapshot->txInverted ? "Inverted" : "Normal");

  drawStatusLine(width, height);
}

//-- System information screen three: the meter date and time as their own
//-- facts and the network, labels on their own lines and values indented
//-- three characters below them. The panel's meter time arrives as
//-- "DD-MM-YYYY HH:MM" and is split at the space into the date and the
//-- clock, so neither value ever wraps. The two network acronyms stay
//-- fully upper case: SSID and IP.
static void drawSystemNetworkView(void)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  char meterDate[24];
  const char* meterClock = "none";
  int y = PANEL_TITLE_H + 2;

  drawScreenTitle(width, "System Info", "Meter & Net");
  systemBodyFill(width, height);

  snprintf(meterDate, sizeof meterDate, "%s",
           (snapshot->meterTime[0] != '\0') ? snapshot->meterTime : "none");

  char* clockSeparator = strchr(meterDate, ' ');

  if (clockSeparator != NULL)
  {
    *clockSeparator = '\0';
    meterClock = clockSeparator + 1;
  }

  drawSystemField(&y, width, "Meter Date", meterDate);
  drawSystemField(&y, width, "Meter Time", meterClock);
  drawSystemField(&y, width, "SSID", (board.ssid[0] != '\0') ? board.ssid : "none");
  drawSystemField(&y, width, "IP", (board.ip[0] != '\0') ? board.ip : "none");

  drawStatusLine(width, height);
}

//-- System information screen four: the identity facts of the device. The
//-- uptime and the firmware come from the frame and the application; the
//-- hostname comes from the device info provider the application installed
//-- (see logger_board.h). The remaining device facts stand on screen five.
static void drawSystemDeviceView(void)
{
  const loggerPowerSnapshot* snapshot = &board.panel;
  loggerBoardDeviceInfo info;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  char value[32];
  int y = PANEL_TITLE_H + 2;

  drawScreenTitle(width, "System Info", "Device");
  systemBodyFill(width, height);

  memset(&info, 0, sizeof info);

  if (board.deviceInfoGetter != NULL)
  {
    board.deviceInfoGetter(&info);
  }

  snprintf(value, sizeof value, "%" PRIu32 "d %02" PRIu32 ":%02" PRIu32 ":%02" PRIu32,
           snapshot->uptimeSeconds / 86400u, (snapshot->uptimeSeconds / 3600u) % 24u,
           (snapshot->uptimeSeconds / 60u) % 60u, snapshot->uptimeSeconds % 60u);
  drawSystemField(&y, width, "Uptime", value);

  drawSystemField(&y, width, "Firmware", getAppVersion());

  drawSystemField(&y, width, "Hostname", (info.hostname[0] != '\0') ? info.hostname : "none");

  drawStatusLine(width, height);
}

//-- System information screen five: the configured device facts. The
//-- display timeout comes from the board's own applied time-out; the rfs
//-- interval, the energy contract state and the MQTT broker state come
//-- from the device info provider the application installed (see
//-- logger_board.h).
static void drawSystemDevice2View(void)
{
  loggerBoardDeviceInfo info;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  char value[32];
  int y = PANEL_TITLE_H + 2;

  drawScreenTitle(width, "System Info", "Device 2");
  systemBodyFill(width, height);

  memset(&info, 0, sizeof info);

  if (board.deviceInfoGetter != NULL)
  {
    board.deviceInfoGetter(&info);
  }

  if (board.displayTimeoutMinutes > 0u)
  {
    snprintf(value, sizeof value, "%" PRIu16 " min", board.displayTimeoutMinutes);
  }
  else
  {
    snprintf(value, sizeof value, "always on");
  }

  drawSystemField(&y, width, "Display Timeout", value);

  snprintf(value, sizeof value, "%" PRIu16 "/%" PRIu16 "/%" PRIu16 " min", info.rfsSyncHoursMinutes,
           info.rfsSyncDaysMinutes, info.rfsSyncMonthsMinutes);
  drawSystemField(&y, width, "Rfs Interval H/D/M", value);

  if (!info.contractInstalled)
  {
    snprintf(value, sizeof value, "No");
  }
  else
  {
    snprintf(value, sizeof value, "Yes, %s", info.contractDynamic ? "Dynamic" : "Fixed");
  }

  drawSystemField(&y, width, "Energy Contract", value);

  if (!info.mqttBrokerConfigured)
  {
    snprintf(value, sizeof value, "Off");
  }
  else
  {
    snprintf(value, sizeof value, "%s", info.mqttConnected ? "Connected" : "Not connected");
  }

  drawSystemField(&y, width, "MQTT", value);

  drawStatusLine(width, height);
}

//-- System information screen six: the MQTT broker facts. The broker URL,
//-- port and broadcast interval come from the MQTT info provider the
//-- application installed (see logger_board.h); without a provider the
//-- screen reads them as unknown (no broker, off).
static void drawSystemMqttView(void)
{
  loggerBoardMqttInfo info;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  char value[48];
  int y = PANEL_TITLE_H + 2;

  drawScreenTitle(width, "System Info", "MQTT");
  systemBodyFill(width, height);

  memset(&info, 0, sizeof info);

  if (board.mqttInfoGetter != NULL)
  {
    board.mqttInfoGetter(&info);
  }

  drawSystemField(&y, width, "Broker",
                  (info.configured && (info.broker[0] != '\0')) ? info.broker : "none");

  //-- The provider answers the effective port (the settings default when
  //-- the stored one is zero); a zero here means "no port known".
  if (info.port != 0u)
  {
    snprintf(value, sizeof value, "%u", info.port);
  }
  else
  {
    snprintf(value, sizeof value, "none");
  }

  drawSystemField(&y, width, "Port", value);

  if (info.intervalSeconds > 0u)
  {
    snprintf(value, sizeof value, "%" PRIu32 " s", info.intervalSeconds);
  }
  else
  {
    snprintf(value, sizeof value, "off");
  }

  drawSystemField(&y, width, "Interval", value);

  drawStatusLine(width, height);
}

//-- System information screen seven: the MQTT activity facts. The
//-- connection state and the message counts come from the MQTT info
//-- provider the application installed (see logger_board.h).
static void drawSystemMqtt2View(void)
{
  loggerBoardMqttInfo info;
  int width = (int)tft_ec11_width();
  int height = (int)tft_ec11_height();
  char value[48];
  int y = PANEL_TITLE_H + 2;

  drawScreenTitle(width, "System Info", "MQTT 2");
  systemBodyFill(width, height);

  memset(&info, 0, sizeof info);

  if (board.mqttInfoGetter != NULL)
  {
    board.mqttInfoGetter(&info);
  }

  if (!info.configured)
  {
    snprintf(value, sizeof value, "Off");
  }
  else
  {
    snprintf(value, sizeof value, "%s", info.connected ? "Connected" : "Not connected");
  }

  drawSystemField(&y, width, "Status", value);

  snprintf(value, sizeof value, "%" PRIu32, info.publishedCount);
  drawSystemField(&y, width, "Sent", value);

  snprintf(value, sizeof value, "%" PRIu32, info.receivedCount);
  drawSystemField(&y, width, "Received", value);

  drawStatusLine(width, height);
}

static void drawActiveView(void)
{
  //-- While the restart gesture is armed its question owns the glass: a
  //-- clear-then-draw pass (a wake, a restore) presents the question over
  //-- the freshly cleared glass, and a plain redraw re-presents it
  //-- identically — the screens underneath never get a pass while armed.
  if (board.auxGestureTick != 0)
  {
    drawGestureQuestion();
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_ACTUAL)
  {
    drawActualView();
    return;
  }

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
    drawSystemP1InputView();
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_SYSTEM_3)
  {
    drawSystemNetworkView();
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_SYSTEM_4)
  {
    drawSystemDeviceView();
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_SYSTEM_5)
  {
    drawSystemDevice2View();
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_SYSTEM_6)
  {
    drawSystemMqttView();
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_SYSTEM_7)
  {
    drawSystemMqtt2View();
    return;
  }

  if (board.currentScreen == BOARD_SCREEN_LOG)
  {
    //-- The log screen carries no heading row and no status row: the log
    //-- lines use the whole panel, newest at the bottom.
    refreshDebugLines();
    return;
  }

  drawPanel();
}

static void drawActiveViewCleared(void)
{
  tft_ec11_clear();
  invalidateScreenContent();
  drawActiveView();
}

static void refreshAll(void)
{
  //-- The armed question owns the glass: data arriving while the gesture
  //-- is armed leaves it standing untouched.
  if (board.auxGestureTick != 0)
  {
    return;
  }

  if (board.panelActive)
  {
    drawActiveView();
    return;
  }

  refreshDebugLines();
}

//-- Brings the previous screen back after the armed restart question ends
//-- without a completing press (the window ran out) — or when a completion
//-- finds no callback to run. Expects the drawing mutex to be held.
static void restoreScreenAfterGesture(void)
{
  if (!board.available || !board.screenOn)
  {
    return;
  }

  tft_ec11_clear();
  invalidateScreenContent();

  if (board.panelActive)
  {
    drawActiveView();
  }
  else
  {
    //-- Still in the boot phase: the scrolling boot log comes back.
    refreshDebugLines();
  }

  //-- The restore just presented the newest state; a redraw request stored
  //-- while the question was armed is spent.
  board.redrawRequested = false;
}

//-- Screen navigation helpers; every caller holds the drawing mutex.

//-- Switch to the given screen; the rotary encoder is the only means to
//-- browse, so there is no history to remember. Navigation is deliberately
//-- not written to the serious-event log (issue #104).
static void gotoScreen(BoardScreen next)
{
  if (next == board.currentScreen)
  {
    return;
  }

  board.currentScreen = next;

  //-- Screen changes are navigation, not serious events (issue #104): the
  //-- encoder walk stays out of the log, which keeps only the events that
  //-- say something about the state of the logger.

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
  board.redrawStatusOnly = false;
  board.redrawRequestedActualBody = false;
}

//-- Registers the callback the AUX restart gesture runs (issue #23,
//-- expanded by issue #36): one long AUX press arms the gesture — the
//-- panel is cleared and carries the armed question "Restart" over "Are
//-- you sure?" — and a short or medium press within
//-- BOARD_AUX_GESTURE_WINDOW_MS completes it: the panel shows "Syncing.."
//-- and the board task calls this callback so the application can
//-- synchronise the ring files and reboot. When the window runs out
//-- without a completing press the previous screen comes back. Register
//-- once at boot; NULL (the default) keeps the gesture inert.
void loggerBoardSetGestureRestartCallback(void (*callback)(void))
{
  if (!boardEnsurePrepared())
  {
    return;
  }

  board.gestureRestartCallback = callback;
}

//-- Input handling: the rotary encoder is the only means to walk through
//-- all screens one by one. The AUX button never switches a screen; it
//-- carries the restart gesture (issue #23, expanded by issue #36): one
//-- long AUX press arms it — the panel is cleared and carries the armed
//-- question "Restart" over "Are you sure?" — and a short or medium press
//-- within BOARD_AUX_GESTURE_WINDOW_MS completes it: the panel shows
//-- "Syncing.." and the registered callback synchronises the ring files
//-- and reboots. When the window runs out without a completing press the
//-- previous screen comes back. While armed the panel is modal: encoder
//-- events are spent. While the panel is dark every event — an encoder
//-- turn, the encoder button and the AUX button — lights it again. Every
//-- event on any button, lit or dark, restarts the idle time-out.
//-- Navigation acts once the power screens have taken the display over;
//-- the gesture works at any time.
static void handleBoardEvent(const tft_ec11_event_t* event)
{
  xSemaphoreTake(board.mutex, portMAX_DELAY);

  //-- Any physical button action restarts the idle time-out, whether the
  //-- panel is lit or already dark.
  board.lastActivityTick = xTaskGetTickCount();

  if (event->type == TFT_EC11_EVENT_AUX_BUTTON)
  {
    if (event->press == TFT_EC11_PRESS_LONG)
    {
      //-- The long press arms the gesture and puts the armed question on
      //-- the glass right away (issue #36): a dark panel wakes into it,
      //-- a panel-less board simply runs the gesture blind. On its own it
      //-- does nothing else.
      board.auxGestureTick = xTaskGetTickCount();

      if (board.available)
      {
        if (!board.screenOn)
        {
          wakeScreen();
        }
        else
        {
          showGestureArmed();
        }
      }

      xSemaphoreGive(board.mutex);
      return;
    }
    else if ((board.auxGestureTick != 0) && ((xTaskGetTickCount() - board.auxGestureTick) <=
                                             pdMS_TO_TICKS(BOARD_AUX_GESTURE_WINDOW_MS)))
    {
      void (*callback)(void);

      board.auxGestureTick = 0;
      callback = board.gestureRestartCallback;

      if (callback != NULL)
      {
        //-- The syncing notice owns the glass while the callback
        //-- synchronises the ring files and reboots the device.
        if (board.available && board.screenOn)
        {
          drawGestureSyncing();
        }
      }
      else if (board.available)
      {
        //-- No callback is registered: the gesture is inert and the
        //-- screen comes back as if the window had expired.
        restoreScreenAfterGesture();
      }

      xSemaphoreGive(board.mutex);

      if (callback != NULL)
      {
        callback();
      }

      return;
    }
  }

  //-- While the restart question is armed the panel is modal (issue #36):
  //-- the encoder does not navigate and no wake pass runs — the arming
  //-- press, the completing press and the window expiry are the only
  //-- ways in and out.
  if (board.auxGestureTick != 0)
  {
    xSemaphoreGive(board.mutex);
    return;
  }

  if (!board.panelActive)
  {
    xSemaphoreGive(board.mutex);
    return;
  }

  //-- Dark panel: every event — an encoder turn, a press of the encoder
  //-- button or a press of the AUX button — lights it again; the event
  //-- that wakes the panel is spent (it does not also navigate).
  if (!board.screenOn)
  {
    wakeScreen();

    xSemaphoreGive(board.mutex);
    return;
  }

  if (event->type == TFT_EC11_EVENT_AUX_BUTTON)
  {
    //-- While the panel is lit the AUX button does nothing on the screens.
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

    //-- The armed restart question expires when its window runs out
    //-- without a completing press (issue #36): the previous screen comes
    //-- back and normal operation resumes.
    if ((board.auxGestureTick != 0) &&
        ((xTaskGetTickCount() - board.auxGestureTick) > pdMS_TO_TICKS(BOARD_AUX_GESTURE_WINDOW_MS)))
    {
      board.auxGestureTick = 0;
      restoreScreenAfterGesture();
    }

    //-- The [Actual] window clock runs here too, lit or dark: every five
    //-- minutes the window in progress closes into its ring, so the screen
    //-- presents the newest window the moment it is looked at.
    windowTickAdvance();

    //-- Issue #74: the ACTUAL screen's body follows a minute cadence — the
    //-- open window's bar is the only body content a telegram changes, and
    //-- a minute is the pace it needs. The window close queues the same
    //-- refresh; a telegram itself only asks for the status row.
    if (board.panelActive &&
        ((int32_t)(xTaskGetTickCount() - board.actualBodyTick) >= (int32_t)pdMS_TO_TICKS(60000u)))
    {
      board.actualBodyTick = xTaskGetTickCount();
      board.redrawRequestedActualBody = true;
    }

    if (board.redrawRequestedActualBody)
    {
      board.redrawRequestedActualBody = false;

      if (board.available && board.screenOn && (board.currentScreen == BOARD_SCREEN_ACTUAL))
      {
        refreshAll();
      }
    }

    if (board.redrawStatusOnly && board.available && board.screenOn)
    {
      board.redrawStatusOnly = false;

      if (board.currentScreen == BOARD_SCREEN_ACTUAL)
      {
        //-- The armed restart question owns the glass: no band under it.
        if (board.auxGestureTick == 0)
        {
          drawStatusLine((int)tft_ec11_width(), (int)tft_ec11_height());
        }
      }
      else
      {
        refreshAll();
      }
    }

    if (board.redrawRequested && board.available && board.screenOn)
    {
      board.redrawRequested = false;
      refreshAll();
    }

    xSemaphoreGive(board.mutex);

    //-- Idle time-out: the backlight goes off the configured number of
    //-- minutes after the last physical button action; any event on any
    //-- button lights the panel again.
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
  invalidateScreenContent();

  //-- The panel follows the rotation the settings carry even when it was
  //-- stored while the panel was down (boot with "No Display", re-enabled
  //-- later): tft_ec11_init comes up on the component default.
  tft_ec11_set_rotation(board.rotationUpsideDown ? BOARD_ROTATION_UPSIDE_DOWN
                                                 : BOARD_ROTATION_NORMAL);

  board.available = true;
  board.screenOn = true;
  board.lastActivityTick = xTaskGetTickCount();
  board.redrawRequested = true;

  //-- The [Actual] window history starts fresh with this bring-up: snapshots
  //-- were dropped while the panel was down, so a frozen window would tell a
  //-- stale story; the window clock re-arms with the next snapshot.
  board.windowCount = 0u;
  board.windowImportWh = 0.0f;
  board.windowExportWh = 0.0f;
  board.windowPrevDeliveredW = 0.0f;
  board.windowPrevReturnedW = 0.0f;
  board.windowSeeded = false;
  board.windowPrevTick = 0;

  //-- The ACTUAL body cadence starts with this bring-up (issue #74).
  board.actualBodyTick = xTaskGetTickCount();
  board.redrawStatusOnly = false;
  board.redrawRequestedActualBody = false;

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
  invalidateScreenContent();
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

void loggerBoardSetDeviceInfoGetter(loggerBoardDeviceInfoGetter getter)
{
  if (!boardEnsurePrepared())
  {
    return;
  }

  board.deviceInfoGetter = getter;
}

void loggerBoardSetMqttInfoGetter(loggerBoardMqttInfoGetter getter)
{
  if (!boardEnsurePrepared())
  {
    return;
  }

  board.mqttInfoGetter = getter;
}

void loggerBoardBootLog(const char* line)
{
  bootLogAppend(line, false);
}

void loggerBoardEventLog(const char* subsystem, const char* reason)
{
  if (!boardEnsurePrepared())
  {
    return;
  }

  //-- One serious event as a single line "subsystem : reason". The line is
  //-- clipped to the panel width when drawn and never wrapped (issue
  //-- #104); the persistent ring keeps the full reason.
  char line[BOARD_TEXT_MAX];
  snprintf(line, sizeof line, "%s : %s", (subsystem != NULL) ? subsystem : "?",
           (reason != NULL) ? reason : "");

  //-- A console or network task must never wait behind a long panel redraw.
  //-- The persistent event ring still receives the event when this short
  //-- panel update has to be skipped (issue #104).
  if (xSemaphoreTake(board.mutex, pdMS_TO_TICKS(50)) != pdPASS)
  {
    return;
  }

  bootLogAppendEventLocked(line);
  xSemaphoreGive(board.mutex);
}

void loggerBoardShowParserVersion(const char* version)
{
  char line[BOARD_TEXT_MAX];
  snprintf(line, sizeof line, "parser : %s", (version != NULL) ? version : "");
  bootLogAppend(line, false);
}

void loggerBoardWifiPortal(const char* apSsid, const char* url)
{
  //-- Three short lines that fit the panel width: the setup state, the
  //-- access point to join and the address to open. A longer access point
  //-- name wraps into the rows below instead of being clipped.
  bootLogAppend("wifi : setup portal open", false);

  char line[BOARD_TEXT_MAX];
  snprintf(line, sizeof line, "ap : %s", (apSsid != NULL) ? apSsid : "?");
  bootLogAppend(line, false);

  snprintf(line, sizeof line, "open %s", (url != NULL) ? url : "http://192.168.4.1/");
  bootLogAppend(line, false);
}

void loggerBoardWifiConnected(const char* ssid, const char* ip)
{
  if (!board.prepared)
  {
    return;
  }

  //-- Short lines that fit the panel width: the joined access point and
  //-- the plain address (no URL prefix), so the whole IP stays on one row.
  char line[BOARD_TEXT_MAX];
  snprintf(line, sizeof line, "wifi   : %s", (ssid != NULL) ? ssid : "?");
  bootLogAppend(line, false);

  snprintf(line, sizeof line, "ip     : %s", (ip != NULL) ? ip : "?");
  bootLogAppend(line, false);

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
  //-- lines are wiped before the panel is drawn. The first frame instead
  //-- arms a short pause so the boot lines can be read; the first frame
  //-- after that pause takes the screen over.
  bool takeover = !board.panelActive;

  if (!board.panelActive)
  {
    if (!board.bootPauseArmed)
    {
      board.bootPauseArmed = true;
      board.bootPauseUntilTick = xTaskGetTickCount() + pdMS_TO_TICKS(BOARD_BOOT_PAUSE_MS);
      xSemaphoreGive(board.mutex);
      return;
    }

    if ((int32_t)(xTaskGetTickCount() - board.bootPauseUntilTick) < 0)
    {
      //-- The pause still runs: the boot log stays on the glass.
      xSemaphoreGive(board.mutex);
      return;
    }

    tft_ec11_clear();
    invalidateScreenContent();
  }

  board.panelActive = true;

  //-- The [Actual] window history (issue #74): the snapshot that takes the
  //-- screens over arms the five-minute clock; every accepted telegram feeds
  //-- its total delivered and returned watts into the window in progress,
  //-- integrated over the time since the previous snapshot (trapezoid rule,
  //-- the step capped at one window). Elapsed windows close into the ring
  //-- here as well, so the window keeps advancing while the panel is dark;
  //-- the window tick in the board task closes the empty ones.
  TickType_t nowTick = xTaskGetTickCount();

  if (takeover)
  {
    board.windowStartTick = nowTick;
    board.windowSeeded = false;
  }

  windowAdvanceLocked(nowTick);

  if (!board.windowSeeded)
  {
    //-- The first snapshot of the run seeds the integration baseline; it
    //-- carries no energy of its own yet.
    board.windowSeeded = true;
    board.windowPrevDeliveredW = snapshot->totalDeliveredWatts;
    board.windowPrevReturnedW = snapshot->totalReturnedWatts;
    board.windowPrevTick = nowTick;
  }
  else
  {
    uint32_t deltaMs = pdTICKS_TO_MS(nowTick - board.windowPrevTick);
    const uint32_t windowMs = BOARD_WINDOW_SECONDS * 1000u;

    if (deltaMs > windowMs)
    {
      deltaMs = windowMs;
    }

    float hours = (float)deltaMs / 3600000.0f;

    board.windowImportWh +=
        0.5f * (board.windowPrevDeliveredW + snapshot->totalDeliveredWatts) * hours;
    board.windowExportWh +=
        0.5f * (board.windowPrevReturnedW + snapshot->totalReturnedWatts) * hours;

    board.windowPrevDeliveredW = snapshot->totalDeliveredWatts;
    board.windowPrevReturnedW = snapshot->totalReturnedWatts;
    board.windowPrevTick = nowTick;
  }

  //-- The board task renders the fresh frame on its own stack; while the
  //-- panel is dark nothing is drawn and the wake redraw presents it. A
  //-- telegram only refreshes the status row (issue #74): the ACTUAL
  //-- screen's body follows the minute cadence of actualBodyTick in the
  //-- board task. The telegram that takes the screens over still redraws
  //-- everything.
  if (takeover)
  {
    board.redrawRequested = true;
  }
  else
  {
    board.redrawStatusOnly = true;
  }

  xSemaphoreGive(board.mutex);
}
