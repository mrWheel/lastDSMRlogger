//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_board.h - on-device TFT debug lines and user screens
//-- Date: 2026-12-11 · Build: 28
//--
//-- Before the first telegram the TFT shows a scrolling boot log: the
//-- application appends one line per boot step (the tasks it starts, the
//-- Wi-Fi connection, the joined SSID or the portal address, the wait for
//-- the first telegram) and the newest lines stand on the panel, older ones
//-- scrolling off the top. Once the first telegram arrives the screen is
//-- cleared and taken over by the user screens: PHASE LOAD (signed watt
//-- bars per phase plus the total, consumption red and feed-in green, the
//-- channel label left of every bar and the import or export watts under
//-- it, the bar track a few pixels away from both panel edges on a fully
//-- white body, the bar scale following the ladder 100..18000 W), ACTUAL
//-- (the last 5 hours as one bar column per five-minute window (issue #74) —
//-- the energy the window consumed above the zero line in red, the energy
//-- it returned below in green, both in Wh, the total channel without
//-- phase distinction, the window in progress growing in the right-most
//-- column while the closed windows scroll to the left), one
//-- PHASE POWER screen per phase plus a TOTAL screen (each showing only
//-- the active direction of its channel: the direction word, the watts of
//-- that direction as 90 px digit bitmaps with the unit W behind them and
//-- the running cost line), seven SYSTEM INFO screens (every fact as a
//-- title-case label on its own line in the 20 px face with its value
//-- indented three characters on the line below, so no fact is ever cut
//-- short) and, after the System Info screens, a scrolling log screen
//-- showing the newest log lines with no heading and no status rows.
//-- Every screen except the log screen has a dark blue heading row with
//-- the screen name left and its function right in white, a dark blue
//-- status row at the bottom carrying the accepted telegram counter only
//-- (`Telgrms <n>`, in white) and a fully
//-- white body; every text is drawn through the component's FreeType
//-- pixel-height API (Bold face), all
//-- texts are English and no line wraps. A redraw rewrites only the
//-- positions whose content actually changed: the heading band and the
//-- unchanged system information lines stay untouched on the glass.
//-- The rotary encoder is the only
//-- means to browse the screens; the AUX button never switches a screen, it
//-- only lights a dark panel, and every event on any button restarts the
//-- idle time-out, the idle time-out being a setting of the SPA Display
//-- group.
//-- All drawing goes through the esp32_s3_piggyback component; the board is
//-- never driven directly.
//-- ==========================================================================

#ifndef LOGGER_BOARD_H
#define LOGGER_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

//-- Initializes the board through the component. If the panel cannot be
//-- brought up, every other function becomes a harmless no-op so the logger
//-- keeps running without a display.
esp_err_t loggerBoardInit(void);

//-- --------------------------------------------------------------------------
//-- Display mode (the stored displayEnabled setting, the Display group's
//-- "Piggyback board" / "No Display" toggle of the settings view)
//-- --------------------------------------------------------------------------

//-- Brings the board up or tears it down following the stored display mode.
//-- True ("Piggyback board") drives the panel, the encoder and the buttons;
//-- false ("No Display") leaves the board untouched: the panel is never
//-- initialised, the backlight stays off and the board inputs are not
//-- started. Both calls are idempotent; the mode may switch at any time,
//-- also before any first init (the first "Piggyback board" selection brings
//-- the panel up on the spot, without a restart). While the mode is
//-- "No Display" every drawing and input function stays a harmless no-op.
esp_err_t loggerBoardSetEnabled(bool enabled);

//-- Turns the display 180 degrees through the component's rotation API so
//-- enclosures that mount the board the other way round read the panel
//-- correctly. False restores the assembled landscape orientation, true
//-- flips it. The active view is immediately redrawn for the new geometry;
//-- without a usable panel the call is a no-op.
void loggerBoardSetRotation(bool upsideDown);

//-- Applies the idle display time-out in minutes: the backlight goes off
//-- this many minutes after the last physical button action (an encoder
//-- turn or a button press). Every physical action while the panel is on
//-- restarts the timer; when the panel is dark any event on any button —
//-- an encoder turn, the encoder button or the AUX button — lights it
//-- again and restarts the timer from that moment. A value of 0 keeps
//-- the panel permanently on. Without a usable panel the call is a no-op.
void loggerBoardSetDisplayTimeoutMinutes(uint16_t minutes);

//-- --------------------------------------------------------------------------
//-- Boot log (the scrolling lines before the first telegram)
//-- --------------------------------------------------------------------------

//-- Appends one line to the scrolling log: the newest lines stand at the
//-- bottom of the panel and older ones scroll off the top once the log is
//-- full. A line longer than the panel width wraps into the rows below
//-- (whole words moved to the next row). The log keeps collecting after
//-- the power screens take over — the log screen keeps showing the newest
//-- lines. A NULL or empty line appends nothing.
void loggerBoardBootLog(const char* line);

//-- Shows one serious event on the log screen as a single line
//-- "subsystem : reason" (issue #104). The line is clipped to the panel
//-- width and never wrapped onto the rows below; the persistent event ring
//-- (events.rfs) keeps the full reason. Navigation and button events are
//-- deliberately not shown here.
void loggerBoardEventLog(const char* subsystem, const char* reason);

//-- Shows the parserDSMR library version on the boot log ("parser : <v>"),
//-- taken from dsmrParserVersion(). An empty or NULL value leaves the
//-- version blank.
void loggerBoardShowParserVersion(const char* version);

//-- Notes an accepted telegram on the P1 input as a boot log line.

//-- Registers the callback the AUX restart gesture runs (issue #23,
//-- expanded by issue #36): one long AUX press arms the gesture — the
//-- panel is cleared and carries the armed question "Restart" over "Are
//-- you sure?" — and a short or medium press within the five-second
//-- window completes it: the panel shows "Syncing.." and the board task
//-- calls this callback so the application can synchronise the ring
//-- files and reboot. When the window runs out without a completing
//-- press the previous screen comes back. Register once at boot; NULL
//-- (the default) keeps the gesture inert.
void loggerBoardSetGestureRestartCallback(void (*callback)(void));

//-- Notes that the captive portal is active as boot log lines: the setup
//-- state, the access point to join (apSsid) and the URL to open. A longer
//-- access point name wraps into the rows below instead of being clipped.
void loggerBoardWifiPortal(const char* apSsid, const char* url);

//-- Notes the joined network and the assigned IP address as boot log lines
//-- (and feeds the SSID and IP of the SYSTEM INFO (Meter & Net) screen).
void loggerBoardWifiConnected(const char* ssid, const char* ip);

//-- --------------------------------------------------------------------------
//-- Power panel (primary screen once the first telegram has been accepted)
//-- --------------------------------------------------------------------------

//-- One power panel frame. Watts are signed the way the panel reads them:
//-- negative is consumption (drawn red, bar to the left of centre) and
//-- positive is feed-in (green, to the right). The delivered and returned
//-- watts are the unsigned magnitudes behind the net figure (always >= 0).
//-- The totals aggregate the frame;
//-- sequence is the number of the accepted telegram and meterTime carries
//-- the date and time published in OBIS 0-0:1.0.0 as "DD-MM-YYYY HH:MM"
//-- (empty when the frame has none). The reception counters serve the
//-- status row; the other system fields serve the encoder-reached SYSTEM
//-- INFO screens: the active country and profile, the P1 RX and TX polarity
//-- and the device uptime.
typedef struct
{
  float phaseWatts[3];
  float phaseAmps[3];
  float phaseVolts[3];
  float phaseDeliveredWatts[3];
  float phaseReturnedWatts[3];
  float totalWatts;
  float totalAmps;
  float totalVolts;
  float totalDeliveredWatts;
  float totalReturnedWatts;
  uint32_t sequence;
  char meterTime[20];
  bool testData;
  uint32_t acceptedCount;
  uint32_t rejectedCount;
  char countryCode[4];
  char profileId[32];
  bool rxInverted;
  bool txInverted;
  uint32_t uptimeSeconds;

  //-- The meter's active tariff indicator (OBIS 0-0:96.14.0) of the frame:
  //-- 1 or 2 as published, 0 when the frame names none (which prices like
  //-- tariff 1). It lets the phase power price boxes show the manual price
  //-- of the direction the meter is actually on.
  uint8_t tariffIndicator;
} loggerPowerSnapshot;

//-- --------------------------------------------------------------------------
//-- Tariff prices for the phase power price boxes
//-- --------------------------------------------------------------------------

//-- Room for the currency name the provider hands back ("EUR" by default).
#define LOGGER_BOARD_CURRENCY_MAX 8

//-- Provider of the prices that value the energy at this very moment: the
//-- tariff indicator is the frame's meter indicator (0 prices like tariff 1),
//-- the two prices are EUR per kWh for the import (cost) and the export
//-- (return) direction and currencyOut receives the active currency name.
//-- The provider mirrors the meter store calculator's rule: the dynamic
//-- table's prices while the dynamic tariffs switch is on and the table
//-- covers this instant, the manual prices otherwise. The board itself
//-- never depends on the tariff or settings components; the application
//-- wires them together through this callback.
typedef void (*loggerBoardTariffGetter)(uint8_t tariffIndicator, float* importPricePerKwh,
                                        float* exportPricePerKwh, char* currencyOut,
                                        size_t currencySize);

//-- Installs the tariff price provider the phase power screens query while
//-- drawing (a NULL getter keeps both prices at zero on the "EUR" default).
void loggerBoardSetTariffGetter(loggerBoardTariffGetter getter);

//-- --------------------------------------------------------------------------
//-- Device facts for the SYSTEM INFO (Device) screen
//-- --------------------------------------------------------------------------

//-- Room for the hostname string the provider hands back (the settings
//-- hostname is at most 32 characters plus the NUL).
#define LOGGER_BOARD_HOSTNAME_MAX 33

//-- The device facts of the SYSTEM INFO (Device) screen the board does not
//-- own: the effective hostname, the three per-ring rfs synchronisation
//-- intervals in minutes (hours, days and months), the energy contract state
//-- (installed, and whether its active revision prices any channel off the
//-- dynamic tariff feed) and the MQTT broker state (broker configured,
//-- client connected). The board never depends on the settings, contract or
//-- MQTT components, so the application wires them together through this
//-- provider, like the tariff getter above; without a provider the screen
//-- reads the facts as unknown (no hostname, zero interval, no contract,
//-- MQTT off).
typedef struct
{
  char hostname[LOGGER_BOARD_HOSTNAME_MAX];
  uint16_t rfsSyncHoursMinutes;
  uint16_t rfsSyncDaysMinutes;
  uint16_t rfsSyncMonthsMinutes;
  bool contractInstalled;
  bool contractDynamic; //-- an active channel plan prices off the tariff feed
  bool mqttBrokerConfigured;
  bool mqttConnected;
} loggerBoardDeviceInfo;

typedef void (*loggerBoardDeviceInfoGetter)(loggerBoardDeviceInfo* out);

//-- Installs the device info provider the SYSTEM INFO (Device) screen
//-- queries while drawing (a NULL provider keeps the facts unknown).
void loggerBoardSetDeviceInfoGetter(loggerBoardDeviceInfoGetter getter);

//-- --------------------------------------------------------------------------
//-- MQTT facts for the SYSTEM INFO (MQTT) screen
//-- --------------------------------------------------------------------------

//-- Room for the broker string the provider hands back; the screen clips a
//-- longer value with a trailing ellipsis, so this only bounds the struct.
#define LOGGER_BOARD_MQTT_BROKER_MAX 64

//-- The MQTT facts of the SYSTEM INFO (MQTT) screen the board does not
//-- own: the broker URL/IP, its port, the broadcast interval in seconds,
//-- whether a broker is configured at all, whether the client is connected
//-- to the broker right now and the message counts since boot (published
//-- telegram documents and complete messages received on the tariff
//-- topic). The board never depends on the settings or MQTT components, so
//-- the application wires them together through this provider; without a
//-- provider the screen reads the facts as unknown (no broker, off).
typedef struct
{
  char broker[LOGGER_BOARD_MQTT_BROKER_MAX];
  uint16_t port;
  uint32_t intervalSeconds;
  bool configured;
  bool connected;
  uint32_t publishedCount;
  uint32_t receivedCount;
} loggerBoardMqttInfo;

typedef void (*loggerBoardMqttInfoGetter)(loggerBoardMqttInfo* out);

//-- Installs the MQTT info provider the SYSTEM INFO (MQTT) screen queries
//-- while drawing (a NULL provider keeps the facts unknown).
void loggerBoardSetMqttInfoGetter(loggerBoardMqttInfoGetter getter);

//-- Watt scale ladder shared by the panel bars and the SPA realtime view:
//-- the smallest step that fits the largest absolute watt of a frame is
//-- picked, so both presentations scale identically. The steps roughly
//-- double and stay on round numbers, 100/200/400/800/1500/3000/6000/
//-- 12000/18000 W, so the top step covers the theoretical maximum of a
//-- three-phase 25 A / 230 V connection (17250 W). Frames above the
//-- largest step stay on that step.
#define LOGGER_POWER_SCALE_COUNT 9u
extern const uint16_t loggerPowerScales[LOGGER_POWER_SCALE_COUNT];

//-- Smallest ladder step that fits the largest absolute watt of the frame
//-- (the three phases and the total). Falls back to the largest step.
uint16_t loggerBoardPickPowerScale(const loggerPowerSnapshot* snapshot);

//-- Clears the screen and takes it over completely with the power screens:
//-- every screen starts with one dark blue heading row (white screen name
//-- left aligned, screen function right aligned, both in the 21 px face)
//-- and ends with a dark blue status row in the 21 px face carrying the
//-- accepted telegram counter only (`Telgrms <n>`, in white); the body
//-- stays fully white. Every text on every screen is drawn through the
//-- component's FreeType pixel-height API (tft_ec11_draw_text_px, Bold
//-- face, exposed sizes 16..30 px) except the 90 px watt digits of the
//-- PHASE POWER screens, which blit the embedded bitmaps of
//-- board_big_digits. The PHASE LOAD screen shows a
//-- row per phase plus Total: the three phase rows carry the channel label
//-- left of the centre-zero watt bar (its 17 px zero label) and the import
//-- or export watts under it, the total row keeps its header band (row
//-- name left, absolute current and voltage right) and the integer scale
//-- labels beside its watt figure; every track starts right of the label
//-- column and keeps a few pixels from both panel edges, and the scale
//-- follows the largest absolute watt on the smallest of the steps
//-- 100/200/400/800/1500/3000/6000/12000/18000 W. The
//-- ACTUAL screen shows ~60 bars of five minutes each (the last 5 hours)
//-- window (issue #74): the energy the window consumed as a red bar above
//-- the zero line and the energy it returned as a green bar below it, both
//-- in Wh, the total channel without phase distinction, like the SPA
//-- Actual Graph; the window in progress grows in the right-most column
//-- and closes into the ring every five minutes, scrolling the plot one
//-- column to the left while the oldest column leaves the screen. The
//-- PHASE POWER screens are four
//-- separate screens — one per phase plus the total — each showing only
//-- the active direction of its channel: the word Import (red) or Export
//-- (green) — Total in black on the total screen — left aligned just under
//-- the heading row in the 20 px face, the
//-- watts of that direction as 90 px digit bitmaps optically centred in
//-- the body with the unit W behind them at the 30 px face, and the
//-- running cost of that channel's own flow as a plain 19 px line above
//-- the status row.
//-- The seven
//-- SYSTEM INFO screens stand every fact as a title-case label on its own
//-- line in the 20 px face with its value indented three characters on
//-- the line below; no fact is ever cut short.
//-- No debug lines are drawn while the power screens are active, and new
//-- telegrams refresh the screen currently on view — rewriting only the
//-- positions whose content actually changed. Every accepted telegram also
//-- integrates its total delivered and returned watts into the five-minute
//-- window in progress of the ACTUAL screen (issue #74), which the board
//-- task closes into its 60-window ring every five minutes. A telegram
//-- refreshes only the status row on the glass (the accepted counter rides
//-- it); the ACTUAL screen's body — the open window's bar above all —
//-- follows a one-minute cadence, and the window close refreshes it too.
void loggerBoardShowPower(const loggerPowerSnapshot* snapshot);

//-- --------------------------------------------------------------------------
//-- Screen navigation (driven by the board component input events)
//-- --------------------------------------------------------------------------
//-- The rotary encoder is the only means to browse: it walks through all
//-- screens one by one, PHASE LOAD -> ACTUAL -> PHASE 1 -> PHASE 2 ->
//-- PHASE 3 -> TOTAL -> SYSTEM INFO (reception) -> SYSTEM INFO (meter &
//-- net) -> SYSTEM INFO (device) -> SYSTEM INFO (mqtt) and back. The AUX
//-- button never switches a screen
//-- (it is reserved for leaving a future menu); while the idle time-out has
//-- the panel dark, any AUX press lights it again. Every event on any
//-- button — encoder turns, the encoder button and the AUX button —
//-- restarts the idle timer, lit or dark.

#endif //-- LOGGER_BOARD_H
