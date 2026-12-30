//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_receiver.c - P1 receiver, parser state and telegram history
//-- Date: 2026-12-17 · Build: 24
//--
//-- The parserDSMR adapter task owns the parser instance while it runs. The
//-- event callback copies the complete accepted frame and the decoded fields
//-- out of the parser workspace within the documented callback lifetime. A
//-- configuration change stops and joins the receive task, initializes the
//-- new parser profile and starts the UART with the new settings; on any
//-- failure the previous configuration is restored.
//--
//-- Every frame that is read is also forwarded on the UART0 TX pin by a
//-- small dedicated task: every accepted and every interval-skipped frame
//-- schedules one burst, the bursts queue behind each other, and every
//-- burst sends the exact frame once. UART0 keeps one driver installed for
//-- the whole run and no burst installs, reconfigures or removes it: the
//-- live path transmits through the parserDSMR adapter's driver (its TX
//-- ring of size zero makes uart_write_bytes() block until the whole frame
//-- reached the FIFO and uart_wait_tx_done() confirms the wire), the test
//-- path keeps its own TX driver installed across bursts.
//-- The P1 Rx and P1 Tx polarity settings are independent and combine into
//-- one line-inverse mask that is applied at UART initialization and only
//-- changed when a setting changes, so GPIO43 keeps its configured TX idle
//-- level at all times - the TX idle no longer follows the RX polarity.
//-- A telegram that completes while a burst - plus a short echo guard -
//-- owns the wire is ignored: on the shared meter port that is the logger's
//-- own forwarded copy coming back on its RX, which must never be accepted
//-- or forwarded again.
//-- ==========================================================================

#include "logger_receiver.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "driver/uart.h"
#include "dsmr_uart_esp32.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "logger_board.h"
#include "logger_control.h"
#include "logger_testdata.h"
#include "nvs.h"

static const char* tag = "loggerReceiver";

//-- The P1 port of the smart meter always uses UART0: RX on GPIO44 (the
//-- stored rxGpio of a live configuration) and TX on GPIO43. The console
//-- runs on the native USB serial/JTAG peripheral, so UART0 is free.
#define LOGGER_P1_UART_PORT UART_NUM_0

//-- Below the boot, Wi-Fi recovery and HTTP server tasks: with no meter on
//-- the P1 port the RX pad floats and picks up noise, and the receive task
//-- then runs on almost every poll round. At the old priority 6 such a
//-- storm starved the Wi-Fi task and the boot path (the logger stayed on
//-- the boot screen and the SPA never came up). Reception is soft
//-- real-time - one telegram per second into a 4 KB ring - so priority 3
//-- stays safe: the ring and the adapter's 100 ms poll period absorb a
//-- scheduler gap, and a slow browser never stalls reception because the
//-- handlers work from copied snapshots.
#define LOGGER_P1_TASK_PRIORITY 3
#define LOGGER_P1_TASK_STACK_BYTES 4096

//-- A last accepted record older than the larger of three profile intervals
//-- and this floor is reported as stale.
#define LOGGER_STALE_FLOOR_MS 15000u

//-- Bursts on the UART0 TX pin send the selected frame once; every telegram
//-- that is read schedules one burst and the bursts queue behind each other
//-- on the forwarding task and its control mutex.
#define LOGGER_FORWARD_TASK_STACK_BYTES 4096
#define LOGGER_FORWARD_TASK_PRIORITY 4

//-- TX ring of the test-mode TX driver the receiver installs itself (the
//-- live path transmits through the adapter's driver, whose TX ring of size
//-- zero makes uart_write_bytes() block until the frame reached the FIFO):
//-- sized to the frame plus slack, so the full copy is buffered in one call
//-- and the ISR drains it at line rate; uart_wait_tx_done() confirms the
//-- copy left the pin either way.
#define LOGGER_FORWARD_TX_SLACK_BYTES 512

//-- RX ring of the test-mode TX driver: test mode opens no receive path, so
//-- the ring only absorbs noise on the floating RX pin; those bytes are
//-- never read and never reach the parser.
#define LOGGER_FORWARD_RX_BUFFER_BYTES 256

//-- Budget for one copy to finish on the wire: a 13000-byte copy takes
//-- about 1.5 s at 115200 baud, the margin absorbs ISR jitter. A timeout
//-- aborts the burst safely; reception was never suspended and simply
//-- carries on.
#define LOGGER_FORWARD_TX_WAIT_MS 5000

//-- Budget for the test generator to leave a running dsmrParserFeed() call
//-- before a burst touches the parser state.
#define LOGGER_FORWARD_FEED_JOIN_MS 2000

//-- Echo guard after a burst: the logger's TX rides back onto the meter
//-- port its own RX listens to, so the forwarded copy arrives on RX while
//-- the burst runs. Telegrams completing inside the burst are ignored by
//-- the event callback; this guard keeps that ignore window open a little
//-- past the end of the transmission, covering the receive task's latency
//-- to feed the last echo bytes into the parser. Meter telegram periods
//-- (at least one second) are far longer than burst plus guard, so no
//-- legitimate frame ever falls into the window.
#define LOGGER_FORWARD_ECHO_GUARD_MS 250u

//-- Delay slice of the test data generator so a stop joins the task quickly
//-- even with a 600 s interval.
#define LOGGER_TEST_TASK_SLICE_MS 50u

//-- The accepted, rejected and sent telegram totals are persisted to NVS
//-- whenever any counter completes another block of 25: the first counter
//-- to reach +25 triggers the write, so the running counters survive a
//-- reset or a power cycle. All three always reach NVS in the same commit
//-- so the stored values stay consistent. On boot the receiver restores
//-- the last persisted values and counts on from there.
#define LOGGER_TELEGRAM_COUNTER_PERSIST_EVERY_N 25u
#define LOGGER_TELEGRAM_COUNTER_TASK_STACK_BYTES 4096
#define LOGGER_TELEGRAM_COUNTER_TASK_PRIORITY 3

//-- NVS storage of the counters; the namespace is shared with the settings
//-- service and the partition is initialised by the application at boot.
#define LOGGER_NVS_NAMESPACE "dsmrlog"
#define LOGGER_NVS_KEY_TELEGRAM_COUNT "telegramCount"
#define LOGGER_NVS_KEY_REJECTED_COUNT "rejectedCount"
#define LOGGER_NVS_KEY_SENT_COUNT "sentCount"
#define LOGGER_NVS_KEY_REJECTED_REBASE "rejectedRebase"

typedef struct
{
  bool initialized;
  bool receiverRunning;
  bool hasActiveConfig;
  loggerSettingsConfig activeConfig;

  dsmrParser parser;
  uint8_t* workspace;
  size_t workspaceSize;
  dsmrUart uart;

  uint32_t nextSequence;
  uint8_t writeIndex;
  bool slotUsed[LOGGER_HISTORY_CAPACITY];

  //-- Retained history, allocated at init from PSRAM when the module has
  //-- it: the slots are only ever touched by task code, so they do not
  //-- belong on the small internal heap (see allocTelegramBuffer).
  loggerTelegramRecord* records;

  bool hasLastAccepted;
  uint32_t lastAcceptedUptimeMs;

  //-- Power frame of the most recently accepted telegram: the same frame the
  //-- TFT panel shows, kept for the SPA realtime view. Stored under the
  //-- mutex when the accepted path hands it to the board as well.
  loggerPowerSnapshot lastPower;
  uint32_t lastPowerUptimeMs;
  bool hasLastPower;

  //-- Total watts of the newest accepted telegrams for the SPA realtime bar
  //-- history: one sample per accepted telegram in a ring, oldest first when
  //-- read back. Each sample also carries its "HH:MM:SS" time text so the
  //-- SPA can label a hovered bar. Stored under the same mutex as the last
  //-- power frame, so a reader never mixes two telegram cadences. Allocated
  //-- at init, preferring PSRAM: the doubled table is offered to the heap
  //-- first and the ring falls back to the baseline when it will not fit
  //-- (see loggerReceiverInit). powerHistoryCapacity is the slot count the
  //-- ring actually got.
  loggerPowerHistorySample* powerHistory;
  uint16_t powerHistoryCapacity;
  uint16_t powerHistoryCount;
  uint16_t powerHistoryNext;

  //-- Gas rate tracking behind the Actual Graph's held m³/h figure: the
  //-- last published gas counter value with the uptime it was seen at, and
  //-- the rate of its last increase (held until the counter moves again,
  //-- because the gas field only rides along with every tenth telegram or
  //-- so). Guarded by the same mutex as the power history ring.
  bool hasGasBase;
  float gasLastM3;
  uint32_t gasLastUptimeMs;
  float gasRateM3h;

  //-- Newest gas reading of any complete frame (issue #84): updated for
  //-- every telegram that is not ignored during forwarding, accepted or
  //-- interval-skipped alike. The store reads the rings' gas counter from
  //-- here, so a reading that only arrived in a forwarded frame still
  //-- reaches the rings. Guarded by the same mutex.
  bool hasLastGas;
  int64_t lastGasMilliM3;
  bool lastGasHasTime;
  uint64_t lastGasTimeUnix;

  //-- The five-minute energy windows behind the Actual view (issue #74):
  //-- the ring of closed windows plus the accumulator of the window in
  //-- progress. Every accepted telegram integrates its per-phase watts over
  //-- the time since the previous sample into the accumulator; elapsed
  //-- windows close into the ring lazily, on the next sample or on a read.
  //-- Guarded by the same mutex as the power history ring.
  loggerActualWindow actualRing[LOGGER_ACTUAL_WINDOW_CAPACITY];
  uint16_t actualRingCount;
  uint16_t actualRingNext;
  bool actualWindowStarted;
  uint32_t actualWindowAnchorMs;
  float actualUsedWh[3];
  float actualReturnedWh[3];
  float actualPrevUsedW[3];
  float actualPrevReturnedW[3];
  uint32_t actualPrevSampleMs;
  float actualGasRateMs;
  uint32_t actualGasMs;
  char actualWindowText[LOGGER_POWER_HISTORY_TIME_MAX];

  //-- True while a burst was selected and waits for the forwarding task.
  //-- The burst sends the exact bytes from the dedicated forward buffer
  //-- (forwardFrameBuffer), which the receive task fills under the mutex
  //-- for every forwarded telegram, accepted or only read: skipped frames
  //-- have no history slot, so both paths share this one source.
  bool forwardPending;
  uint16_t forwardFrameLength;

  //-- True while the receiver's own TX driver is installed on UART0 - test
  //-- mode only: that path opens no receive UART, so the receiver installs
  //-- the driver once at start and keeps it installed across bursts. In
  //-- live mode the parserDSMR adapter's driver serves reception and
  //-- forwarding alike and this flag stays false.
  bool ownsTxDriver;

  //-- True while a burst owns the wire, and during the echo guard that
  //-- follows it. Telegrams completing inside this window are ignored by
  //-- the event callback (the logger's own forwarded copy on the shared
  //-- meter port), and the test generator discards the frames it builds
  //-- meanwhile: they must never reach the parser, update logger data or
  //-- trigger another burst.
  bool forwarding;

  //-- True while the test generator is inside dsmrParserFeed(); a burst
  //-- waits for it to clear before touching the parser state.
  volatile bool generatorFeeding;

  //-- Line-inverse mask currently applied to UART0, or -1 when unknown
  //(freshly installed drivers start with the mask cleared). Identical
  //-- consecutive masks skip the hardware update.
  int appliedInverseMask;

  //-- Wakes the forwarding task after the callback selected a frame.
  SemaphoreHandle_t forwardWake;

  uint32_t acceptedCount;
  uint32_t rejectedCount;

  //-- Telegrams the forwarding task has sent on the UART0 TX pin (GPIO 43),
  //-- persisted to NVS like the accepted and rejected totals.
  uint32_t sentCount;
  uint32_t dataLossCount;
  char lastDiagReason[48];
  char lastDiagObis[LOGGER_SNAPSHOT_OBIS_MAX];
  char lastError[96];

  //-- Console deduplication: the reason and OBIS of the diagnostic that was
  //-- last logged. Repeated identical diagnostics (an M-Bus type mismatch
  //-- repeats for every subfield of every telegram) reach the console only
  //-- once per reception session; the counter and the web status stay
  //-- complete. Reset on every receiver (re)start so a boot or a settings
  //-- change shows the current diagnostics again.
  char loggedDiagText[70];
  bool loggedDiagValid;

  //-- mutex guards history, status and the active configuration for readers
  //-- and for the receive task's event callback. controlMutex serializes
  //-- start/stop/reconfigure. They are never held simultaneously with the
  //-- mutex, so stopping the receive task can never deadlock against a
  //-- callback that is taking the mutex.
  SemaphoreHandle_t mutex;
  SemaphoreHandle_t controlMutex;
} LoggerReceiver;

static LoggerReceiver instance;

//-- Handle of the counter persistence task, NULL when the task could not be
//-- created; the receive task signals it after every persisted block of
//-- accepted telegrams.
static TaskHandle_t counterTaskHandle = NULL;

//-- Telegram buffer, raw frame copy, field array, M-Bus and label copies are
//-- all carved from this workspace by the parser.
static uint8_t* parserWorkspace;

//-- Staging record filled by the parser event callback. The parser refuses
//-- reentrant calls, so exactly one receive task ever writes this buffer.
//-- Both buffers are allocated by loggerReceiverInit from PSRAM when the
//-- module carries it (see allocTelegramBuffer).
static loggerTelegramRecord* stagingRecord;

//-- Copy of the frame selected for the next UART0 TX burst. The receive
//-- task fills it under the mutex for every forwarded telegram: accepted
//-- frames and read-only (interval-skipped) frames share this one source.
//-- The burst task snapshots it under the same lock into forwardBurstBuffer
//-- (the only buffer the wire writes read from), so a frame never has to
//-- stay pinned in the staging record or the history while its copy goes
//-- out, and staging the next frame cannot mix bytes into a running burst.
static uint8_t* forwardFrameBuffer;
static uint8_t* forwardBurstBuffer;

//-- UART0 driver lifecycle and line-inversion diagnostics: every install,
//-- removal and mask change is counted and logged exactly once, so a long
//-- forwarding test can prove from the console that neither driver churn
//-- nor polarity switching happens per telegram. Every lifecycle operation
//-- runs serialized under the control mutex, so the counters need no lock
//-- of their own.
static uint32_t uartInstallCount;
static uint32_t uartRemoveCount;
static uint32_t maskChangeCount;

//-- Carves one of the big telegram buffers (parser workspace, staging
//-- record, retained history, forward frame), preferring PSRAM: they are
//-- only touched by
//-- task code, never by an ISR or a DMA descriptor. The internal fallback
//-- keeps the logger alive on a module without external RAM.
static void* allocTelegramBuffer(size_t size)
{
  void* buffer = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);

  if (buffer == NULL)
  {
    buffer = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }

  return buffer;
}

static void copyBounded(char* dst, size_t dstSize, const char* src)
{
  size_t length = strlen(src);

  if (length >= dstSize)
  {
    length = dstSize - 1u;
  }

  memcpy(dst, src, length);
  dst[length] = '\0';
}

static uint32_t uptimeMs(void)
{
  return (uint32_t)(esp_timer_get_time() / 1000LL);
}

//-- Appends a diagnostic note to a record, separated by semicolons.
static void appendNote(char* notes, size_t notesSize, const char* note)
{
  size_t length = strlen(notes);

  if ((length > 0u) && ((length + 2u) < notesSize))
  {
    snprintf(notes + length, notesSize - length, "; %s", note);
    return;
  }

  if (length == 0u)
  {
    snprintf(notes, notesSize, "%s", note);
  }
}

//-- True when the snapshot holds the published device type field of the
//-- given M-Bus channel (0-n:24.1.0).
static bool channelHasPublishedType(const loggerTelegramRecord* record, uint8_t channel)
{
  char obis[LOGGER_SNAPSHOT_OBIS_MAX];
  snprintf(obis, sizeof obis, "0-%u:24.1.0", (unsigned)channel);

  for (uint16_t index = 0u; index < record->meta.fieldCount; index++)
  {
    if (strcmp(record->fields[index].obis, obis) == 0)
    {
      return true;
    }
  }

  return false;
}

//-- True when the snapshot holds any field of the given M-Bus channel.
static bool channelPresent(const loggerTelegramRecord* record, uint8_t channel)
{
  for (uint16_t index = 0u; index < record->meta.fieldCount; index++)
  {
    if (record->fields[index].mbusChannel == channel)
    {
      return true;
    }
  }

  return false;
}

//-- True when the text is exactly "HH:MM:SS".
static bool isHmsText(const char* text)
{
  return isdigit((unsigned char)text[0]) && isdigit((unsigned char)text[1]) && (text[2] == ':') &&
         isdigit((unsigned char)text[3]) && isdigit((unsigned char)text[4]) && (text[5] == ':') &&
         isdigit((unsigned char)text[6]) && isdigit((unsigned char)text[7]);
}

//-- The Telegrams view shows the meter time published in OBIS 0-0:1.0.0:
//-- the YYMMDDHHMMSSW stamp (for example 260208173738S) read as 17:37:38.
//-- The parser timestamp of the field is preferred; a plain digit value is
//-- parsed as fallback. The text stays empty when the frame has no usable
//-- timestamp.
static void extractMeterTimeText(loggerTelegramRecord* record)
{
  record->meta.meterTimeText[0] = '\0';

  for (uint16_t index = 0u; index < record->meta.fieldCount; index++)
  {
    const loggerFieldSnapshot* field = &record->fields[index];

    if (strcmp(field->obis, "0-0:1.0.0") != 0)
    {
      continue;
    }

    if (field->hasTimestamp)
    {
      const char* timePart = strchr(field->timestamp, 'T');

      if ((timePart != NULL) && isHmsText(timePart + 1))
      {
        memcpy(record->meta.meterTimeText, timePart + 1, 8);
        record->meta.meterTimeText[8] = '\0';
      }

      return;
    }

    if (strlen(field->value) >= 12u)
    {
      bool allDigits = true;

      for (uint8_t position = 0u; position < 12u; position++)
      {
        if (!isdigit((unsigned char)field->value[position]))
        {
          allDigits = false;
          break;
        }
      }

      if (allDigits)
      {
        snprintf(record->meta.meterTimeText, sizeof record->meta.meterTimeText, "%c%c:%c%c:%c%c",
                 field->value[6], field->value[7], field->value[8], field->value[9],
                 field->value[10], field->value[11]);
      }
    }

    return;
  }
}

//-- --------------------------------------------------------------------------
//-- Accepted reading feed (pricing)
//-- --------------------------------------------------------------------------

//-- Hook the receiver calls with every accepted telegram's reading (see
//-- loggerReceiverSetReadingHook); NULL while no pricing consumer is wired.
static void (*readingHook)(const loggerTelegramReading* reading) = NULL;

void loggerReceiverSetReadingHook(void (*hook)(const loggerTelegramReading* reading))
{
  readingHook = hook;
}

//-- Days since the epoch for a civil calendar date (the days_from_civil
//-- algorithm): the exact day count behind a wall-clock timestamp that
//-- carries an explicit UTC offset.
static int64_t daysFromCivil(int64_t year, unsigned month, unsigned day)
{
  year -= (month <= 2u) ? 1 : 0;

  const int64_t era = (year >= 0) ? (year / 400) : ((year - 399) / 400);
  const unsigned yearOfEra = (unsigned)(year - era * 400);
  const unsigned dayOfYear = (153u * (month + ((month > 2u) ? 0u : 9u) - 3u) + 2u) / 5u + day - 1u;
  const unsigned dayOfEra = yearOfEra * 365u + yearOfEra / 4u - yearOfEra / 100u + dayOfYear;

  return era * 146097 + (int64_t)dayOfEra - 719468;
}

//-- Resolves a parser timestamp to UTC seconds. A timestamp with an
//-- explicit offset converts from its wall clock directly; one without is
//-- the meter's local wall clock and goes through mktime with the stamp's
//-- summer/winter hint (the application sets the CET/CEST rules). False
//-- when the timestamp is not valid or lands before the epoch floor the
//-- project uses for a usable clock.
static bool dsmrTimestampToUnix(const dsmrTimestamp* timestamp, uint64_t* outUnix)
{
  if ((timestamp == NULL) || !timestamp->valid)
  {
    return false;
  }

  if (timestamp->hasOffset)
  {
    int64_t unixSeconds =
        daysFromCivil(timestamp->year, timestamp->month, timestamp->day) * 86400LL +
        (int64_t)timestamp->hour * 3600LL + (int64_t)timestamp->minute * 60LL +
        (int64_t)timestamp->second - (int64_t)timestamp->offsetMinutes * 60LL;

    if (unixSeconds < 1700000000LL)
    {
      return false;
    }

    *outUnix = (uint64_t)unixSeconds;
    return true;
  }

  struct tm brokenTime;
  memset(&brokenTime, 0, sizeof brokenTime);
  brokenTime.tm_year = timestamp->year - 1900;
  brokenTime.tm_mon = timestamp->month - 1;
  brokenTime.tm_mday = timestamp->day;
  brokenTime.tm_hour = timestamp->hour;
  brokenTime.tm_min = timestamp->minute;
  brokenTime.tm_sec = timestamp->second;
  brokenTime.tm_isdst = (timestamp->dst == 'S') ? 1 : ((timestamp->dst == 'W') ? 0 : -1);

  time_t local = mktime(&brokenTime);

  if (local < 1700000000)
  {
    return false;
  }

  *outUnix = (uint64_t)local;
  return true;
}

//-- Resolves the plain YYMMDDHHMMSSW digit value of OBIS 0-0:1.0.0 (the
//-- fallback when the parser carries no field timestamp) to UTC seconds:
//-- the stamp is the meter's local wall clock, the trailing W/S character
//-- the summer/winter hint mktime resolves against the device time zone.
static bool meterStampTextToUnix(const char* text, uint64_t* outUnix)
{
  if ((text == NULL) || (strlen(text) < 12u))
  {
    return false;
  }

  for (uint8_t position = 0u; position < 12u; position++)
  {
    if (!isdigit((unsigned char)text[position]))
    {
      return false;
    }
  }

  struct tm brokenTime;
  memset(&brokenTime, 0, sizeof brokenTime);
  brokenTime.tm_year = 100 + (int)((text[0] - '0') * 10 + (text[1] - '0'));
  brokenTime.tm_mon = (text[2] - '0') * 10 + (text[3] - '0') - 1;
  brokenTime.tm_mday = (text[4] - '0') * 10 + (text[5] - '0');
  brokenTime.tm_hour = (text[6] - '0') * 10 + (text[7] - '0');
  brokenTime.tm_min = (text[8] - '0') * 10 + (text[9] - '0');
  brokenTime.tm_sec = (text[10] - '0') * 10 + (text[11] - '0');

  if (strlen(text) >= 13u)
  {
    brokenTime.tm_isdst = (text[12] == 'S') ? 1 : ((text[12] == 'W') ? 0 : -1);
  }

  time_t local = mktime(&brokenTime);

  if (local < 1700000000)
  {
    return false;
  }

  *outUnix = (uint64_t)local;
  return true;
}

//-- Converts one parser value to thousandths of its unit: the mantissa
//-- scaled by 10^(3-scale), so a kWh value lands in whole watt hours and a
//-- m³ value in whole millim³. A value finer than thousandths loses its
//-- surplus sub-unit digits (the counters publish at 0.001); a negative or
//-- protocol-invalid value counts as unavailable and the caller keeps its
//-- previous baseline for the channel.
static bool dsmrValueToThousandths(const dsmrValue* value, int64_t* outThousandths)
{
  if ((value == NULL) || (value->kind != DSMR_VALUE_NUMBER) || value->protocolInvalid ||
      (value->mantissa < 0) || (value->scale > 12u))
  {
    return false;
  }

  int64_t factor = 1;

  if (value->scale <= 3u)
  {
    for (uint8_t step = 0u; step < (3u - value->scale); step++)
    {
      factor *= 10;
    }

    *outThousandths = value->mantissa * factor;
  }
  else
  {
    for (uint8_t step = 0u; step < (value->scale - 3u); step++)
    {
      factor *= 10;
    }

    *outThousandths = value->mantissa / factor;
  }

  return true;
}

//-- Finds the first field with the given OBIS code and converts its value
//-- to thousandths of its unit. The first published value wins (the same
//-- convention the store's counter scan uses); an unusable value on the
//-- first match ends the search.
static bool findThousandthsField(const dsmrTelegramResult* result, const char* obis,
                                 int64_t* outThousandths)
{
  for (uint16_t index = 0u; index < result->fieldCount; index++)
  {
    const dsmrTelegramField* field = &result->fields[index];

    if ((field->obis != NULL) && (strcmp(field->obis, obis) == 0))
    {
      return dsmrValueToThousandths(&field->value, outThousandths);
    }
  }

  return false;
}

//-- Extracts the gas reading of one frame: the Dutch code first, the
//-- Belgian eMUCs code as fallback (the same pair the store collects), with
//-- the field's own timestamp when the frame carries one. The first
//-- published gas value wins; an unusable value on the first match ends the
//-- search and reports no reading (a negative or protocol-invalid value
//-- never counts as one).
static bool extractGasReading(const dsmrTelegramResult* result, loggerGasReading* outReading)
{
  outReading->gasMilliM3 = 0;
  outReading->hasGasTime = false;
  outReading->gasTimeUnix = 0u;

  for (uint16_t index = 0u; index < result->fieldCount; index++)
  {
    const dsmrTelegramField* field = &result->fields[index];

    if ((field->obis == NULL) ||
        ((strcmp(field->obis, "0-1:24.2.1") != 0) && (strcmp(field->obis, "0-1:24.2.3") != 0)))
    {
      continue;
    }

    if (dsmrValueToThousandths(&field->value, &outReading->gasMilliM3))
    {
      if (field->hasTimestamp)
      {
        outReading->hasGasTime = dsmrTimestampToUnix(&field->timestamp, &outReading->gasTimeUnix);
      }

      return true;
    }

    break;
  }

  return false;
}

//-- A hash of the first published equipment identifier among two codes.
static uint32_t equipmentHash(const dsmrTelegramResult* result, const char* obis,
                              const char* alternative)
{
  for (uint16_t index = 0u; index < result->fieldCount; index++)
  {
    const dsmrTelegramField* field = &result->fields[index];

    if ((field->obis == NULL) || (field->value.text == NULL) ||
        ((strcmp(field->obis, obis) != 0) && (strcmp(field->obis, alternative) != 0)))
    {
      continue;
    }

    uint32_t hash = 2166136261u;

    for (const char* at = field->value.text; *at != '\0'; at++)
    {
      hash = (hash ^ (uint8_t)*at) * 16777619u;
    }

    return hash;
  }

  return 0u;
}

//-- Builds the coherent reading of one accepted telegram (see
//-- loggerTelegramReading): the counters as integer thousandths, the
//-- measurement time from the meter's own timestamp with the device clock
//-- as fallback and the gas reading's own timestamp when the frame carries
//-- one. Runs in the receive task right after the record is retained.
static void extractReading(const dsmrTelegramResult* result, uint32_t sequence, bool testData,
                           loggerTelegramReading* reading)
{
  memset(reading, 0, sizeof *reading);
  reading->sequence = sequence;

  //-- Test data never continues a live counter, or the other way round.
  const uint32_t source = testData ? 0x54455354u : 0u;
  reading->meterId = equipmentHash(result, "0-0:96.1.1", "0-0:96.1.0") ^ source;
  reading->gasMeterId = equipmentHash(result, "0-1:96.1.0", "0-1:96.1.1") ^ source;

  //-- Cumulative electricity counters: whole watt hours, first published
  //-- value per OBIS code, negative refused as unavailable.
  reading->hasEdT1 = findThousandthsField(result, "1-0:1.8.1", &reading->edT1Wh);
  reading->hasEdT2 = findThousandthsField(result, "1-0:1.8.2", &reading->edT2Wh);
  reading->hasErT1 = findThousandthsField(result, "1-0:2.8.1", &reading->erT1Wh);
  reading->hasErT2 = findThousandthsField(result, "1-0:2.8.2", &reading->erT2Wh);

  //-- Gas: the Dutch code first, the Belgian eMUCs code as fallback (the
  //-- same pair the store collects), with the field's own timestamp when
  //-- the frame carries one.
  loggerGasReading gasReading;

  if (extractGasReading(result, &gasReading))
  {
    reading->hasGas = true;
    reading->gasMilliM3 = gasReading.gasMilliM3;
    reading->hasGasTime = gasReading.hasGasTime;
    reading->gasTimeUnix = gasReading.gasTimeUnix;
  }

  //-- The tariff indicator names the tariff the meter is on (001/002; the
  //-- thousandths conversion lands 1000/2000): it only labels the live
  //-- rate, the pricing follows the measured change in each register.
  int64_t indicatorThousandths = 0;

  if (findThousandthsField(result, "0-0:96.14.0", &indicatorThousandths))
  {
    const int64_t indicator = indicatorThousandths / 1000;

    if ((indicator >= 1) && (indicator <= 2))
    {
      reading->tariffIndicator = (uint8_t)indicator;
    }
  }

  //-- Measurement time: the meter's own timestamp (OBIS 0-0:1.0.0) first —
  //-- the parser field timestamp when it carries one, else the plain
  //-- digit value — and the device clock at reception as fallback. Without
  //-- any usable source hasTime stays false and the pricing engine moves
  //-- its baselines without pricing.
  bool haveMeterStamp = false;

  for (uint16_t index = 0u; index < result->fieldCount; index++)
  {
    const dsmrTelegramField* field = &result->fields[index];

    if ((field->obis == NULL) || (strcmp(field->obis, "0-0:1.0.0") != 0))
    {
      continue;
    }

    if (field->hasTimestamp)
    {
      haveMeterStamp = dsmrTimestampToUnix(&field->timestamp, &reading->timeUnix);
    }
    else
    {
      char stampText[24];

      if (dsmrFormatValue(&field->value, stampText, sizeof stampText) >= 0)
      {
        haveMeterStamp = meterStampTextToUnix(stampText, &reading->timeUnix);
      }
    }

    break;
  }

  if (!haveMeterStamp)
  {
    time_t now = time(NULL);

    if (now >= 1700000000)
    {
      reading->hasTime = true;
      reading->timeUnix = (uint64_t)now;
    }
  }
  else
  {
    reading->hasTime = true;
  }
}

//-- --------------------------------------------------------------------------
//-- Power panel snapshot for the TFT (receive task context)
//-- --------------------------------------------------------------------------

//-- Copies the first numeric value published for the given OBIS code. An
//-- unavailable reading (empty value) and a text field count as absent.
static bool findNumericField(const loggerTelegramRecord* record, const char* obis, float* outValue)
{
  for (uint16_t index = 0u; index < record->meta.fieldCount; index++)
  {
    const loggerFieldSnapshot* field = &record->fields[index];

    if ((strcmp(field->obis, obis) == 0) && (field->value[0] != '\0') && !field->valueIsText)
    {
      *outValue = (float)atof(field->value);
      return true;
    }
  }

  return false;
}

//-- The power panel title shows the meter date and time of OBIS 0-0:1.0.0
//-- as "DD-MM-YYYY HH:MM" (no seconds): the parser timestamp is preferred,
//-- a plain YYMMDDHHMMSSW digit value is the fallback. Empty when unusable.
static void extractPanelMeterTime(const loggerTelegramRecord* record, char* out, size_t outSize)
{
  out[0] = '\0';

  for (uint16_t index = 0u; index < record->meta.fieldCount; index++)
  {
    const loggerFieldSnapshot* field = &record->fields[index];

    if (strcmp(field->obis, "0-0:1.0.0") != 0)
    {
      continue;
    }

    if (field->hasTimestamp)
    {
      const char* timePart = strchr(field->timestamp, 'T');

      if ((timePart != NULL) && ((size_t)(timePart - field->timestamp) == 10u) &&
          isHmsText(timePart + 1))
      {
        snprintf(out, outSize, "%c%c-%c%c-%c%c%c%c %c%c:%c%c", field->timestamp[8],
                 field->timestamp[9], field->timestamp[5], field->timestamp[6], field->timestamp[0],
                 field->timestamp[1], field->timestamp[2], field->timestamp[3], timePart[1],
                 timePart[2], timePart[4], timePart[5]);
      }

      return;
    }

    if (strlen(field->value) >= 12u)
    {
      bool allDigits = true;

      for (uint8_t position = 0u; position < 12u; position++)
      {
        if (!isdigit((unsigned char)field->value[position]))
        {
          allDigits = false;
          break;
        }
      }

      if (allDigits)
      {
        snprintf(out, outSize, "%c%c-%c%c-20%c%c %c%c:%c%c", field->value[4], field->value[5],
                 field->value[2], field->value[3], field->value[0], field->value[1],
                 field->value[6], field->value[7], field->value[8], field->value[9]);
      }
    }

    return;
  }
}

//-- Builds the signed power frame for the TFT panel from the decoded fields,
//-- following the DSMRlogger32 power bars: the net power of a phase is
//-- returned minus delivered (negative is consumption, drawn red; positive
//-- is feed-in, drawn green). The profile publishes delivered kW on
//-- 1-0:21/41/61.7.0, returned kW on 1-0:22/42/62.7.0, current on
//-- 1-0:31/51/71.7.0 and voltage on 1-0:32/52/72.7.0 (cross-checked with
//-- dsmr2Lib). The header current is the signed net watt over the phase
//-- voltage; the published unsigned current is the fallback magnitude. The
//-- totals use the published total delivered/returned readings, with the
//-- phase sum as fallback.
static void extractPowerSnapshot(const loggerTelegramRecord* record, bool testData,
                                 uint32_t sequence, loggerPowerSnapshot* snapshot)
{
  static const char* const deliveredObis[3] = {"1-0:21.7.0", "1-0:41.7.0", "1-0:61.7.0"};
  static const char* const returnedObis[3] = {"1-0:22.7.0", "1-0:42.7.0", "1-0:62.7.0"};
  static const char* const ampObis[3] = {"1-0:31.7.0", "1-0:51.7.0", "1-0:71.7.0"};
  static const char* const voltObis[3] = {"1-0:32.7.0", "1-0:52.7.0", "1-0:72.7.0"};

  memset(snapshot, 0, sizeof *snapshot);
  snapshot->testData = testData;
  snapshot->sequence = sequence;

  float deliveredTotalKw = 0.0f;
  float returnedTotalKw = 0.0f;
  bool hasDeliveredTotal = findNumericField(record, "1-0:1.7.0", &deliveredTotalKw);
  bool hasReturnedTotal = findNumericField(record, "1-0:2.7.0", &returnedTotalKw);

  float wattSum = 0.0f;
  float deliveredSum = 0.0f;
  float returnedSum = 0.0f;
  float voltSum = 0.0f;
  uint8_t voltCount = 0u;

  for (uint8_t phase = 0u; phase < 3u; phase++)
  {
    float deliveredKw = 0.0f;
    float returnedKw = 0.0f;
    float publishedAmps = 0.0f;
    float volts = 0.0f;

    findNumericField(record, deliveredObis[phase], &deliveredKw);
    findNumericField(record, returnedObis[phase], &returnedKw);
    findNumericField(record, ampObis[phase], &publishedAmps);
    findNumericField(record, voltObis[phase], &volts);

    float watts = (returnedKw - deliveredKw) * 1000.0f;
    snapshot->phaseWatts[phase] = watts;
    snapshot->phaseDeliveredWatts[phase] = deliveredKw * 1000.0f;
    snapshot->phaseReturnedWatts[phase] = returnedKw * 1000.0f;
    snapshot->phaseVolts[phase] = volts;

    if (volts > 0.0f)
    {
      snapshot->phaseAmps[phase] = watts / volts;
      voltSum += volts;
      voltCount++;
    }
    else
    {
      snapshot->phaseAmps[phase] = (watts < 0.0f) ? -publishedAmps : publishedAmps;
    }

    wattSum += watts;
    deliveredSum += snapshot->phaseDeliveredWatts[phase];
    returnedSum += snapshot->phaseReturnedWatts[phase];
  }

  if (hasDeliveredTotal || hasReturnedTotal)
  {
    snapshot->totalWatts = (returnedTotalKw - deliveredTotalKw) * 1000.0f;
    snapshot->totalDeliveredWatts = deliveredTotalKw * 1000.0f;
    snapshot->totalReturnedWatts = returnedTotalKw * 1000.0f;
  }
  else
  {
    snapshot->totalWatts = wattSum;
    snapshot->totalDeliveredWatts = deliveredSum;
    snapshot->totalReturnedWatts = returnedSum;
  }

  snapshot->totalVolts = (voltCount > 0u) ? (voltSum / (float)voltCount) : 0.0f;
  snapshot->totalAmps =
      (snapshot->totalVolts > 0.0f) ? (snapshot->totalWatts / snapshot->totalVolts) : 0.0f;

  //-- The frame's active tariff indicator (OBIS 0-0:96.14.0) travels with
  //-- the snapshot so the phase power price boxes show the manual price of
  //-- the tariff the meter is actually on; 0 (prices like tariff 1) when the
  //-- frame names none or publishes an unexpected value.
  float tariffIndicator = 0.0f;

  if (findNumericField(record, "0-0:96.14.0", &tariffIndicator) && (tariffIndicator > 0.5f) &&
      (tariffIndicator < 2.5f))
  {
    snapshot->tariffIndicator = (uint8_t)(tariffIndicator + 0.5f);
  }

  extractPanelMeterTime(record, snapshot->meterTime, sizeof snapshot->meterTime);
}

//-- Time label of one bar history sample: the meter time of OBIS 0-0:1.0.0
//-- ("HH:MM:SS"), or the device wall clock when the frame published none.
//-- Empty when neither source is available; the SPA then shows a dash.
//-- Refreshes the held gas rate from the frame's gas counter: the counter
//-- rides on the M-Bus reading fields 0-1:24.2.1/0-1:24.2.3 (the same codes
//-- the store collects — the parser maps the channel's device type onto
//-- 0-1:24.1.0, a constant that must never be tracked as a counter), with
//-- the legacy direct 0-1:24.1.0 gas field kept as the last fallback:
//-- an increase since the last observation becomes
//-- its rate per hour, an unchanged counter keeps the previous rate and a
//-- decrease (a replaced meter) resets the base. The rate is held between
//-- gas arrivals so the Actual Graph line does not collapse to zero on
//-- every telegram without a gas reading. Runs on the accepted path under
//-- the receiver mutex.
static void updateGasRate(const loggerTelegramRecord* record, uint32_t receiveTimeMs)
{
  LoggerReceiver* self = &instance;
  float gasM3 = 0.0f;

  if (!findNumericField(record, "0-1:24.2.1", &gasM3) &&
      !findNumericField(record, "0-1:24.2.3", &gasM3) &&
      !findNumericField(record, "0-1:24.1.0", &gasM3))
  {
    return;
  }

  if (!self->hasGasBase)
  {
    self->hasGasBase = true;
    self->gasLastM3 = gasM3;
    self->gasLastUptimeMs = receiveTimeMs;
    return;
  }

  if (gasM3 == self->gasLastM3)
  {
    return;
  }

  uint32_t deltaMs = receiveTimeMs - self->gasLastUptimeMs;

  if ((deltaMs > 0u) && (gasM3 > self->gasLastM3))
  {
    self->gasRateM3h = (gasM3 - self->gasLastM3) / ((float)deltaMs / 3600000.0f);
  }
  else
  {
    //-- Counter reset (or two readings in the same millisecond): drop the
    // held rate instead of crediting a whole counter lifetime to one frame.
    self->gasRateM3h = 0.0f;
  }

  self->gasLastM3 = gasM3;
  self->gasLastUptimeMs = receiveTimeMs;
}

static void fillPowerHistoryTime(const loggerTelegramRecord* record, char* out, size_t outSize)
{
  if (record->meta.meterTimeText[0] != '\0')
  {
    snprintf(out, outSize, "%s", record->meta.meterTimeText);
    return;
  }

  time_t now = time(NULL);
  struct tm brokenTime;

  if ((now >= 1700000000) && (localtime_r(&now, &brokenTime) != NULL))
  {
    strftime(out, outSize, "%H:%M:%S", &brokenTime);
  }
  else
  {
    out[0] = '\0';
  }
}

//-- --------------------------------------------------------------------------
//-- Five-minute energy windows behind the Actual view (issue #74)
//-- --------------------------------------------------------------------------

//-- Closes the window in progress into the ring (called under the mutex):
//-- the accumulated per-phase energy and the held gas average become one
//-- closed window; a window that never saw a telegram closes empty. The
//-- accumulator starts fresh for the window that follows.
static void actualWindowCloseLocked(LoggerReceiver* self)
{
  loggerActualWindow* closed = &self->actualRing[self->actualRingNext];

  snprintf(closed->timeText, sizeof closed->timeText, "%s", self->actualWindowText);

  for (uint8_t phase = 0u; phase < 3u; phase++)
  {
    closed->usedWh[phase] = self->actualUsedWh[phase];
    closed->returnedWh[phase] = self->actualReturnedWh[phase];
  }

  closed->gasM3h =
      (self->actualGasMs > 0u) ? (self->actualGasRateMs / (float)self->actualGasMs) : 0.0f;
  closed->open = false;

  self->actualRingNext = (uint16_t)((self->actualRingNext + 1u) % LOGGER_ACTUAL_WINDOW_CAPACITY);

  if (self->actualRingCount < LOGGER_ACTUAL_WINDOW_CAPACITY)
  {
    self->actualRingCount++;
  }

  for (uint8_t phase = 0u; phase < 3u; phase++)
  {
    self->actualUsedWh[phase] = 0.0f;
    self->actualReturnedWh[phase] = 0.0f;
  }

  self->actualGasRateMs = 0.0f;
  self->actualGasMs = 0u;
  self->actualWindowText[0] = '\0';
}

//-- Feeds one accepted telegram into the five-minute window accumulator
//-- (called under the mutex): elapsed windows close into the ring first —
//-- a long gap closes empty windows instead of stretching one bar — then
//-- the sample's per-phase watts are integrated over the time since the
//-- previous sample (trapezoid rule; the step is capped at one window so a
//-- reception gap can never credit more than a window's worth of energy).
static void actualWindowSampleLocked(LoggerReceiver* self, uint32_t nowMs, const float usedW[3],
                                     const float returnedW[3], float gasM3h, const char* timeText)
{
  const uint32_t windowMs = LOGGER_ACTUAL_WINDOW_SECONDS * 1000u;

  if (!self->actualWindowStarted)
  {
    //-- The first accepted telegram anchors the window clock and seeds the
    //-- integration baseline; it carries no energy of its own yet.
    self->actualWindowStarted = true;
    self->actualWindowAnchorMs = nowMs;
    snprintf(self->actualWindowText, sizeof self->actualWindowText, "%s", timeText);

    for (uint8_t phase = 0u; phase < 3u; phase++)
    {
      self->actualPrevUsedW[phase] = usedW[phase];
      self->actualPrevReturnedW[phase] = returnedW[phase];
    }

    self->actualPrevSampleMs = nowMs;
    return;
  }

  //-- Close every elapsed window. The bounded loop keeps one call cheap; a
  //-- silence longer than eight windows resynchronises the clock to the
  //-- current sample instead of replaying empty windows.
  uint8_t closedCount = 0u;

  while ((nowMs - self->actualWindowAnchorMs) >= windowMs)
  {
    actualWindowCloseLocked(self);
    self->actualWindowAnchorMs += windowMs;

    //-- The integration baseline carries over: the watts of the last sample
    //-- are the best estimate of the window boundary, and the clock restarts
    //-- at the new anchor so the next sample integrates from here.
    self->actualPrevSampleMs = self->actualWindowAnchorMs;
    closedCount++;

    if (closedCount >= 8u)
    {
      self->actualWindowAnchorMs = nowMs;
      break;
    }
  }

  //-- The fresh open window takes the triggering sample's time when the
  //-- closes above left it unstamped.
  if (self->actualWindowText[0] == '\0')
  {
    snprintf(self->actualWindowText, sizeof self->actualWindowText, "%s", timeText);
  }

  uint32_t deltaMs = nowMs - self->actualPrevSampleMs;

  if (deltaMs > windowMs)
  {
    deltaMs = windowMs;
  }

  float hours = (float)deltaMs / 3600000.0f;

  for (uint8_t phase = 0u; phase < 3u; phase++)
  {
    self->actualUsedWh[phase] += 0.5f * (self->actualPrevUsedW[phase] + usedW[phase]) * hours;
    self->actualReturnedWh[phase] +=
        0.5f * (self->actualPrevReturnedW[phase] + returnedW[phase]) * hours;
  }

  //-- The held gas rate is a step figure: it weights the time since the
  //-- previous sample for the window's time-weighted average.
  self->actualGasRateMs += gasM3h * (float)deltaMs;
  self->actualGasMs += deltaMs;

  for (uint8_t phase = 0u; phase < 3u; phase++)
  {
    self->actualPrevUsedW[phase] = usedW[phase];
    self->actualPrevReturnedW[phase] = returnedW[phase];
  }

  self->actualPrevSampleMs = nowMs;
}

//-- --------------------------------------------------------------------------
//-- Parser event callback (receive task context)
//-- --------------------------------------------------------------------------

//-- Formats a parser timestamp as supplied by the parser.
static void formatTimestamp(const dsmrTimestamp* timestamp, char* out, size_t outSize)
{
  if (!timestamp->valid)
  {
    copyBounded(out, outSize, "invalid");
    return;
  }

  int written =
      snprintf(out, outSize, "%04u-%02u-%02uT%02u:%02u:%02u", (unsigned)timestamp->year,
               (unsigned)timestamp->month, (unsigned)timestamp->day, (unsigned)timestamp->hour,
               (unsigned)timestamp->minute, (unsigned)timestamp->second);

  if ((written < 0) || ((size_t)written >= outSize))
  {
    return;
  }

  if (timestamp->hasOffset)
  {
    int sign = (timestamp->offsetMinutes < 0) ? '-' : '+';
    int absolute =
        (timestamp->offsetMinutes < 0) ? (-timestamp->offsetMinutes) : timestamp->offsetMinutes;

    snprintf(out + written, outSize - (size_t)written, "%c%02d:%02d", sign, absolute / 60,
             absolute % 60);
  }
}

//-- Copies one decoded field into the snapshot. Values are formatted without
//-- locale dependence, so a measured zero and an unavailable reading remain
//-- distinguishable: the value string of an unavailable reading is empty.
static void copyFieldSnapshot(const dsmrTelegramField* field, loggerFieldSnapshot* snapshot)
{
  memset(snapshot, 0, sizeof *snapshot);
  copyBounded(snapshot->obis, sizeof snapshot->obis, (field->obis != NULL) ? field->obis : "");

  //-- The parser publishes the built-in default display name of the code
  //-- (NULL when the profile table carries none for the code).
  copyBounded(snapshot->name, sizeof snapshot->name, (field->name != NULL) ? field->name : "");

  copyBounded(snapshot->unit, sizeof snapshot->unit, (field->unit != NULL) ? field->unit : "");
  snapshot->mbusChannel = field->mbusChannel;
  snapshot->hasTimestamp = field->hasTimestamp;
  snapshot->protocolInvalid = field->value.protocolInvalid;

  if (field->hasTimestamp)
  {
    formatTimestamp(&field->timestamp, snapshot->timestamp, sizeof snapshot->timestamp);
  }

  switch (field->value.kind)
  {
  case DSMR_VALUE_TEXT:
  {
    snapshot->valueIsText = true;
    copyBounded(snapshot->value, sizeof snapshot->value,
                (field->value.text != NULL) ? field->value.text : "");
    break;
  }

  case DSMR_VALUE_NUMBER:
  {
    if (dsmrFormatValue(&field->value, snapshot->value, sizeof snapshot->value) < 0)
    {
      snapshot->value[0] = '\0';
    }

    break;
  }

  case DSMR_VALUE_ABSENT:
  default:
  {
    snapshot->value[0] = '\0';
    break;
  }
  }
}

//-- True when a parser diagnostic reports a telegram that failed its CRC
//-- check (a mismatch, or no CRC at all where the profile requires one):
//-- only a CRC error counts as rejected. The other faulty-frame diagnostics
//-- (a syntax error, an oversized or malformed frame, ...) do not. The
//-- timeout diagnostics merely abandon a partial frame after the meter
//-- paused - nothing is wrong with a telegram, the next complete one is
//-- simply awaited. Data loss is a stream event tracked by its own counter,
//-- and an M-Bus type mismatch annotates an already accepted telegram.
static bool diagnosticCountsAsRejection(dsmrDiagReason reason)
{
  switch (reason)
  {
  case DSMR_DIAG_MISSING_CRC:
  case DSMR_DIAG_CRC_MISMATCH:
    return true;
  default:
    return false;
  }
}

static void onParserEvent(const dsmrParser* parser, const dsmrParserEvent* event, void* userData)
{
  (void)parser;
  LoggerReceiver* self = (LoggerReceiver*)userData;

  if (event->type == DSMR_EVENT_TELEGRAM)
  {
    const dsmrTelegramResult* result = event->result;

    //-- Only one telegram is processed per configured interval: a complete
    //-- candidate arriving sooner than the interval after the last accepted
    //-- record is skipped. A skipped telegram stays out of the history and
    //-- the counters, but it is still logged and forwarded like any read
    //-- frame; the record is built first so the skip line can show the same
    //-- meter time, size, CRC verdict and profile as an accepted one.
    xSemaphoreTake(self->mutex, portMAX_DELAY);
    bool ignoreDuringForwarding = self->forwarding;
    bool tooEarly = !ignoreDuringForwarding && self->hasLastAccepted &&
                    ((uint32_t)(result->receiveTimeMs - self->lastAcceptedUptimeMs) <
                     (self->activeConfig.intervalSeconds * 1000u));
    xSemaphoreGive(self->mutex);

    //-- A telegram that completes while a burst - plus its echo guard -
    //-- owns the wire is ignored: on the shared meter port that is the
    //-- logger's own forwarded copy arriving back on its RX, and a frame
    //-- overlapping the burst is skipped whole, exactly like the reception
    //-- suspension of the earlier design did. The parser has already
    //-- consumed the bytes and re-armed for the next frame; no counter,
    //-- history slot or new burst is touched.
    if (ignoreDuringForwarding)
    {
      return;
    }

    //-- The newest gas reading of every complete frame (issue #84): the gas
    //-- meter publishes its counter only now and then, and a reading that
    //-- only arrived in an interval-skipped frame must still reach the
    //-- rings, so this runs before the skip branch and both paths share it.
    //-- The store reads the rings' gas counter from here (see
    //-- loggerReceiverGetLatestGasReading).
    loggerGasReading frameGas;

    if (extractGasReading(result, &frameGas))
    {
      xSemaphoreTake(self->mutex, portMAX_DELAY);
      self->hasLastGas = true;
      self->lastGasMilliM3 = frameGas.gasMilliM3;
      self->lastGasHasTime = frameGas.hasGasTime;
      self->lastGasTimeUnix = frameGas.gasTimeUnix;
      xSemaphoreGive(self->mutex);
    }

    memset(stagingRecord, 0, sizeof *stagingRecord);
    stagingRecord->meta.receivedUptimeMs = result->receiveTimeMs;
    stagingRecord->meta.crcVerified = (result->crcStatus == DSMR_CRC_STATUS_VERIFIED);
    copyBounded(stagingRecord->meta.profileId, sizeof stagingRecord->meta.profileId,
                (result->profileId != NULL) ? result->profileId : "");
    copyBounded(stagingRecord->meta.reportedVersion, sizeof stagingRecord->meta.reportedVersion,
                (result->reportedVersion != NULL) ? result->reportedVersion : "");

    //-- The exact accepted frame: header, body, trailer bytes and every
    //-- original line ending, preserved by the parser before decoding.
    if ((result->rawBytes != NULL) && (result->rawLength > 0u))
    {
      size_t rawLength = (result->rawLength > DSMR_MAX_TELEGRAM_BYTES) ? DSMR_MAX_TELEGRAM_BYTES
                                                                       : result->rawLength;
      memcpy(stagingRecord->rawBytes, result->rawBytes, rawLength);
      stagingRecord->meta.rawLength = (uint16_t)rawLength;
    }

    uint16_t snapshotCount = result->fieldCount;

    if (snapshotCount > LOGGER_SNAPSHOT_FIELDS_MAX)
    {
      snapshotCount = LOGGER_SNAPSHOT_FIELDS_MAX;
    }

    for (uint16_t index = 0; index < snapshotCount; index++)
    {
      copyFieldSnapshot(&result->fields[index], &stagingRecord->fields[index]);
    }

    stagingRecord->meta.fieldCount = snapshotCount;
    extractMeterTimeText(stagingRecord);

    if (tooEarly)
    {
      bool skipForwardScheduled = false;

      //-- A correct frame that arrives inside the interval is a skip, not a
      //-- processing: the log line carries the word skip where the accepted
      //-- line shows the telegram number.
      LOGGER_LOGI(tag, "correct telegram skip: meter %s, %u bytes, %s, profile %s",
                  (stagingRecord->meta.meterTimeText[0] != '\0') ? stagingRecord->meta.meterTimeText
                                                                 : "--:--:--",
                  (unsigned)stagingRecord->meta.rawLength,
                  stagingRecord->meta.crcVerified ? "crc ok" : "no crc",
                  stagingRecord->meta.profileId);

      //-- Read-only frames are forwarded too, so the wire keeps the meter
      //-- cadence: the newest scheduled frame takes the dedicated copy.
      if ((stagingRecord->meta.rawLength > 0u) && (forwardFrameBuffer != NULL))
      {
        xSemaphoreTake(self->mutex, portMAX_DELAY);
        memcpy(forwardFrameBuffer, stagingRecord->rawBytes, stagingRecord->meta.rawLength);
        self->forwardFrameLength = stagingRecord->meta.rawLength;
        self->forwardPending = true;
        xSemaphoreGive(self->mutex);
        skipForwardScheduled = true;
      }

      if (skipForwardScheduled && (self->forwardWake != NULL))
      {
        xSemaphoreGive(self->forwardWake);
      }

      //-- The gas reading of a skipped frame still reaches the pricing
      //-- engine (issue #84): only the gas channel moves, the electricity
      //-- channels stay out of the skipped frame like every other counter.
      if (readingHook != NULL)
      {
        loggerTelegramReading reading;
        xSemaphoreTake(self->mutex, portMAX_DELAY);
        const bool testData =
            self->hasActiveConfig && loggerSettingsIsTestGpio(self->activeConfig.rxGpio);
        xSemaphoreGive(self->mutex);
        extractReading(result, 0u, testData, &reading);

        if (reading.hasGas)
        {
          reading.hasEdT1 = false;
          reading.hasEdT2 = false;
          reading.hasErT1 = false;
          reading.hasErT2 = false;
          reading.tariffIndicator = 0u;
          readingHook(&reading);
        }
      }

      return;
    }

    bool doForward = false;
    bool counterPersistDue = false;
    bool testDataMode = false;
    bool haveShownConfig = false;
    loggerSettingsConfig shownConfig;
    uint32_t acceptedShown = 0u;
    uint32_t rejectedShown = 0u;
    memset(&shownConfig, 0, sizeof shownConfig);

    xSemaphoreTake(self->mutex, portMAX_DELAY);

    testDataMode = self->hasActiveConfig && loggerSettingsIsTestGpio(self->activeConfig.rxGpio);

    //-- Disabled is a display setting of the logger at capture time; the raw
    //-- view keeps every channel line regardless.
    uint8_t disabledMask = 0u;

    for (uint8_t channel = DSMR_MBUS_CHANNEL_MIN; channel <= DSMR_MBUS_CHANNEL_MAX; channel++)
    {
      if (self->hasActiveConfig &&
          (self->activeConfig.mbusMode[channel] == LOGGER_MBUS_MODE_DISABLED))
      {
        disabledMask |= (uint8_t)(1u << channel);
      }
    }

    stagingRecord->meta.disabledChannelsMask = disabledMask;

    //-- The parser reports a contradiction with a configured device type as a
    //-- diagnostic after the accepted telegram; the logger detects a missing
    //-- published type itself from the decoded fields.
    for (uint8_t channel = DSMR_MBUS_CHANNEL_MIN; channel <= DSMR_MBUS_CHANNEL_MAX; channel++)
    {
      if (channelPresent(stagingRecord, channel) &&
          !channelHasPublishedType(stagingRecord, channel))
      {
        char note[48];
        snprintf(note, sizeof note, "missing published device type on channel %u",
                 (unsigned)channel);
        appendNote(stagingRecord->meta.notes, sizeof stagingRecord->meta.notes, note);
      }
    }

    self->writeIndex = (uint8_t)((self->writeIndex + 1u) % LOGGER_HISTORY_CAPACITY);
    self->nextSequence++;
    stagingRecord->meta.sequence = self->nextSequence;
    self->slotUsed[self->writeIndex] = true;
    self->records[self->writeIndex] = *stagingRecord;
    self->acceptedCount++;
    self->hasLastAccepted = true;
    self->lastAcceptedUptimeMs = result->receiveTimeMs;
    self->lastError[0] = '\0';

    //-- Every 25th accepted telegram asks the counter task to write the
    //-- running totals to NVS; the rejected and sent counters trigger the
    //-- same joint write in their paths, whichever reaches +25 first.
    counterPersistDue = ((self->acceptedCount % LOGGER_TELEGRAM_COUNTER_PERSIST_EVERY_N) == 0u);

    //-- Snapshot of the counters and the active configuration for the TFT
    //-- system information view, taken under the same lock.
    haveShownConfig = self->hasActiveConfig;
    shownConfig = self->activeConfig;
    acceptedShown = self->acceptedCount;
    rejectedShown = self->rejectedCount;

    //-- Every processed telegram is forwarded on the UART0 TX pin: the
    //-- burst sends the exact frame once with reception suspended for its
    //-- duration. Skipped frames schedule the same burst in the skip path
    //-- above; the forwarding task queues the bursts behind each other, so
    //-- the newest scheduled frame always wins the wire.
    doForward = (stagingRecord->meta.rawLength > 0u) && (forwardFrameBuffer != NULL);

    if (doForward)
    {
      //-- The burst reads the exact bytes and length from the dedicated
      //-- copy; taken under this same lock, the copy can never mix two
      //-- frames.
      memcpy(forwardFrameBuffer, stagingRecord->rawBytes, stagingRecord->meta.rawLength);
      self->forwardFrameLength = stagingRecord->meta.rawLength;
      self->forwardPending = true;
    }

    xSemaphoreGive(self->mutex);

    //-- The pricing path consumes every accepted reading as it arrives: the
    //-- hook runs outside the receiver lock, in this task, and must never
    //-- block (see loggerReceiverSetReadingHook). Skipped frames only feed
    //-- their gas reading (issue #84, in the skip branch above); every
    //-- other channel of a skipped frame stays out.
    if (readingHook != NULL)
    {
      loggerTelegramReading reading;
      extractReading(result, stagingRecord->meta.sequence, testDataMode, &reading);
      readingHook(&reading);
    }

    if (doForward && (self->forwardWake != NULL))
    {
      xSemaphoreGive(self->forwardWake);
    }

    if (counterPersistDue && (counterTaskHandle != NULL))
    {
      xTaskNotifyGive(counterTaskHandle);
    }

    //-- The TFT power panel becomes the primary screen with the first
    //-- accepted telegram: signed per-phase and total watts, phase
    //-- currents and voltages and the meter date/time.
    loggerPowerSnapshot powerSnapshot;
    extractPowerSnapshot(stagingRecord, testDataMode, stagingRecord->meta.sequence, &powerSnapshot);
    powerSnapshot.acceptedCount = acceptedShown;
    powerSnapshot.rejectedCount = rejectedShown;
    powerSnapshot.uptimeSeconds = uptimeMs() / 1000u;

    if (haveShownConfig)
    {
      snprintf(powerSnapshot.countryCode, sizeof powerSnapshot.countryCode, "%s",
               shownConfig.countryCode);
      snprintf(powerSnapshot.profileId, sizeof powerSnapshot.profileId, "%s",
               shownConfig.profileId);
      powerSnapshot.rxInverted = shownConfig.rxInverted;
      powerSnapshot.txInverted = shownConfig.txInverted;
    }

    loggerBoardShowPower(&powerSnapshot);

    //-- The SPA realtime view reads the very same frame through
    //-- loggerReceiverGetPowerSnapshot: keep a copy under the mutex.
    xSemaphoreTake(self->mutex, portMAX_DELAY);
    self->lastPower = powerSnapshot;
    self->lastPowerUptimeMs = result->receiveTimeMs;
    self->hasLastPower = true;

    //-- One bar history sample per accepted telegram: the ring keeps the
    //-- newest totals, per-phase magnitudes and held gas rate (with the
    //-- meter time they belong to) for the SPA realtime views across
    //-- reloads and view switches, independent of what any browser is
    //-- watching. The Actual Graph reads its rolling phase table from the
    //-- very same ring.
    loggerPowerHistorySample* historySample = &self->powerHistory[self->powerHistoryNext];
    updateGasRate(stagingRecord, result->receiveTimeMs);
    historySample->watts = powerSnapshot.totalWatts;

    for (uint8_t phase = 0u; phase < 3u; phase++)
    {
      historySample->phaseUsedWatts[phase] = powerSnapshot.phaseDeliveredWatts[phase];
      historySample->phaseReturnedWatts[phase] = powerSnapshot.phaseReturnedWatts[phase];
    }

    historySample->gasM3h = self->gasRateM3h;
    fillPowerHistoryTime(stagingRecord, historySample->timeText, sizeof historySample->timeText);

    //-- The very same sample feeds the five-minute energy windows of the
    //-- Actual view (issue #74): elapsed windows close into their ring and
    //-- the per-phase watts join the window in progress.
    actualWindowSampleLocked(self, result->receiveTimeMs, powerSnapshot.phaseDeliveredWatts,
                             powerSnapshot.phaseReturnedWatts, historySample->gasM3h,
                             historySample->timeText);

    self->powerHistoryNext = (uint16_t)((self->powerHistoryNext + 1u) % self->powerHistoryCapacity);

    if (self->powerHistoryCount < self->powerHistoryCapacity)
    {
      self->powerHistoryCount++;
    }

    xSemaphoreGive(self->mutex);

    //-- One console line per accepted telegram: sequence, meter time from
    //-- OBIS 0-0:1.0.0, size, CRC verdict and active profile.
    LOGGER_LOGI(tag, "accepted telegram #%" PRIu32 ": meter %s, %u bytes, %s, profile %s",
                stagingRecord->meta.sequence,
                (stagingRecord->meta.meterTimeText[0] != '\0') ? stagingRecord->meta.meterTimeText
                                                               : "--:--:--",
                (unsigned)stagingRecord->meta.rawLength,
                stagingRecord->meta.crcVerified ? "crc ok" : "no crc",
                stagingRecord->meta.profileId);
  }
  else if (event->type == DSMR_EVENT_DIAGNOSTIC)
  {
    const dsmrDiagnostic* diagnostic = event->diagnostic;
    bool counterPersistDue = false;

    xSemaphoreTake(self->mutex, portMAX_DELAY);

    //-- Only a CRC failure counts as a rejection (see
    //-- diagnosticCountsAsRejection): the other faulty-frame diagnostics
    //-- and the timeout diagnostics for an abandoned partial frame are not
    //-- errors - the next complete telegram is simply awaited - and data
    //-- loss and M-Bus type mismatches have their own paths.
    if (diagnosticCountsAsRejection(diagnostic->reason))
    {
      //-- A CRC failure only raises the rejected counter when the failed
      //-- frame was a processing candidate: the read interval has elapsed
      //-- since the last accepted telegram, so the logger wanted to process
      //-- it. A failed frame inside the interval would have been skipped
      //-- anyway and stays out of the counter, like every other
      //-- interval-skipped telegram. The diagnostic carries no timestamp of
      //-- its own; the callback runs inside the feed of the frame's last
      //-- byte, so the current uptime is the frame's arrival time.
      bool processingCandidate =
          (!self->hasLastAccepted) || ((uint32_t)(uptimeMs() - self->lastAcceptedUptimeMs) >=
                                       (self->activeConfig.intervalSeconds * 1000u));

      if (processingCandidate)
      {
        self->rejectedCount++;

        //-- Every 25th rejected telegram asks the counter task to write the
        //-- running totals to NVS; the accepted and sent counters trigger the
        //-- same joint write in their paths, whichever reaches +25 first.
        counterPersistDue = ((self->rejectedCount % LOGGER_TELEGRAM_COUNTER_PERSIST_EVERY_N) == 0u);
      }
    }

    if (diagnostic->reason == DSMR_DIAG_DATA_LOSS)
    {
      self->dataLossCount++;
    }

    if (diagnostic->reason == DSMR_DIAG_MBUS_TYPE_MISMATCH)
    {
      //-- The parser delivers this diagnostic right after the accepted
      //-- telegram of the frame it belongs to: annotate that record.
      if (self->slotUsed[self->writeIndex])
      {
        appendNote(self->records[self->writeIndex].meta.notes,
                   sizeof self->records[self->writeIndex].meta.notes, "M-Bus device type mismatch");
      }
    }

    copyBounded(self->lastDiagReason, sizeof self->lastDiagReason,
                dsmrDiagReasonToString(diagnostic->reason));
    copyBounded(self->lastDiagObis, sizeof self->lastDiagObis,
                (diagnostic->obis != NULL) ? diagnostic->obis : "");

    //-- Diagnostics reach the console with their reason (and OBIS when the
    //-- parser names the offending line); totals stay visible in the web
    //-- status strip. Not every diagnostic is a rejection: an accepted
    //-- telegram can carry an M-Bus type mismatch. An identical diagnostic
    //-- text is logged once per reception session only, so a repeating
    //-- M-Bus mismatch stays quiet until the next start or settings
    //-- change, which resets the deduplication.
    char diagText[70];

    if (self->lastDiagObis[0] != '\0')
    {
      snprintf(diagText, sizeof diagText, "%s @ %s", self->lastDiagReason, self->lastDiagObis);
    }
    else
    {
      snprintf(diagText, sizeof diagText, "%s", self->lastDiagReason);
    }

    if (!self->loggedDiagValid || (strcmp(self->loggedDiagText, diagText) != 0))
    {
      copyBounded(self->loggedDiagText, sizeof self->loggedDiagText, diagText);
      self->loggedDiagValid = true;
      LOGGER_LOGW(tag, "diagnostic: %s", diagText);
    }

    xSemaphoreGive(self->mutex);

    if (counterPersistDue && (counterTaskHandle != NULL))
    {
      xTaskNotifyGive(counterTaskHandle);
    }
  }
}

//-- --------------------------------------------------------------------------
//-- Test data generator (RX selection LOGGER_RX_GPIO_TEST)
//-- --------------------------------------------------------------------------

//-- When the RX selection is -1 no UART is opened: this task becomes the
//-- single feed task for the parser (the ownership rule of the receive task
//-- still holds — exactly one task feeds the parser at any time). It builds
//-- a complete telegram per period with the shape of the verified parser
//-- fixtures, randomising at least the timestamps and the measurement
//-- values, and passes it through dsmrParserFeed into the same event
//-- callback the UART adapter uses. The line shapes are taken from the
//-- accepted fixtures of the parser repository so the frames verify their
//-- CRC and decode under the selected profile; lines a profile does not
//-- define are skipped by the parser's unknown-field policy.

#define TEST_TELEGRAM_BUFFER_BYTES 2048
#define TEST_TASK_JOIN_TIMEOUT_MS 15000u

static TaskHandle_t testTaskHandle;

typedef struct
{
  LoggerReceiver* self;
  const dsmrProfile* profile;
  uint32_t periodMs;

  //-- Per-run stop flag: the stopper clears it and the task observes it
  //-- within one delay slice, so a reconfigure never leaves a zombie
  //-- generator behind that could feed the parser alongside the next task.
  volatile bool running;

  //-- Every run owns its frame buffer: a zombie that has not observed its
  //-- stop flag yet can never interleave bytes with the next run's builder.
  char telegram[TEST_TELEGRAM_BUFFER_BYTES];
} TestTaskArguments;

//-- Two alternating argument blocks: a run never reuses the block of a run
//-- that might still be finishing, so a fast double reconfigure (save twice
//-- within one join window) cannot flip a zombie's stop flag back to true
//-- and leave two tasks feeding the same parser concurrently.
static TestTaskArguments testArgumentsPool[2];
static uint8_t testArgumentsNext;
static TestTaskArguments* testArgumentsActive;

//-- The frame builder lives in logger_testdata.c so it can also be checked
//-- on the host against the real parser; randomness comes from the ESP
//-- random source.
static uint32_t testRandomLimit(uint32_t limit)
{
  return esp_random() % limit;
}

static void testGeneratorTask(void* argument)
{
  TestTaskArguments* arguments = (TestTaskArguments*)argument;
  LoggerReceiver* self = arguments->self;
  const dsmrProfile* profile = arguments->profile;

  //-- Test data is produced at the configured read interval so the test
  //-- behaves exactly like a meter answering once per interval. Clamped
  //-- defensively to the validated interval bounds.
  uint32_t periodMs = arguments->periodMs;

  if (periodMs < (LOGGER_SETTINGS_INTERVAL_MIN_S * 1000u))
  {
    periodMs = LOGGER_SETTINGS_INTERVAL_MIN_S * 1000u;
  }

  if (periodMs > (LOGGER_SETTINGS_INTERVAL_MAX_S * 1000u))
  {
    periodMs = LOGGER_SETTINGS_INTERVAL_MAX_S * 1000u;
  }

  bool firstFrame = true;

  while (arguments->running)
  {
    //-- A (re)started generator reads at least one complete telegram right
    //-- away: after a configuration change the view never waits a whole
    //-- interval for the first reading. Subsequent frames follow the meter
    //-- cadence, one per interval, with the delay sliced so a stop joins
    //-- this task quickly even at 600 s.
    if (!firstFrame)
    {
      uint32_t sleptMs = 0u;

      while (arguments->running && (sleptMs < periodMs))
      {
        vTaskDelay(pdMS_TO_TICKS(LOGGER_TEST_TASK_SLICE_MS));
        sleptMs += LOGGER_TEST_TASK_SLICE_MS;
      }
    }

    firstFrame = false;

    if (!arguments->running)
    {
      break;
    }

    size_t length = loggerTestDataBuild(profile, arguments->telegram, sizeof arguments->telegram);

    if (length > 0u)
    {
      //-- While a burst owns UART0 the generated frames are discarded: they
      //-- must never reach the parser, update logger data or trigger another
      //-- burst. The flag and the feed marker change under one lock so a
      //-- burst starting right now either sees the discarded frame or the
      //-- running feed and waits for it to leave the parser.
      bool discardForBurst;

      xSemaphoreTake(self->mutex, portMAX_DELAY);
      discardForBurst = self->forwarding;

      if (!discardForBurst)
      {
        self->generatorFeeding = true;
      }

      xSemaphoreGive(self->mutex);

      if (!discardForBurst)
      {
        dsmrParserFeed(&self->parser, (const uint8_t*)arguments->telegram, length, uptimeMs(),
                       onParserEvent, self);
        self->generatorFeeding = false;
      }
    }
  }

  testTaskHandle = NULL;
  vTaskDelete(NULL);
}

static void stopTestGenerator(void);

static esp_err_t startTestGenerator(LoggerReceiver* self, const loggerSettingsConfig* config)
{
  //-- Defensive: a generator must never be started while one still runs.
  if (testTaskHandle != NULL)
  {
    stopTestGenerator();
  }

  TestTaskArguments* arguments = &testArgumentsPool[testArgumentsNext];

  //-- Consume this block for the coming run; the next run takes the other,
  //-- so the block of a still-finishing zombie is never handed out again.
  testArgumentsNext = (uint8_t)((testArgumentsNext + 1u) % 2u);

  arguments->self = self;
  arguments->profile = dsmrProfileLookup(config->profileId);
  arguments->periodMs = config->intervalSeconds * 1000u;

  //-- Random seeds so every run produces different measurement progressions.
  loggerTestDataSeed(testRandomLimit);

  arguments->running = true;

  BaseType_t created = xTaskCreate(testGeneratorTask, "p1TestData", LOGGER_P1_TASK_STACK_BYTES,
                                   arguments, LOGGER_P1_TASK_PRIORITY, &testTaskHandle);

  if (created != pdPASS)
  {
    arguments->running = false;
    testTaskHandle = NULL;
    return ESP_ERR_NO_MEM;
  }

  testArgumentsActive = arguments;
  LOGGER_LOGI(tag, "test data generator started: profile %s, one telegram per %" PRIu32 " s",
              config->profileId, config->intervalSeconds);
  return ESP_OK;
}

static void stopTestGenerator(void)
{
  if (testArgumentsActive != NULL)
  {
    testArgumentsActive->running = false;
    LOGGER_LOGI(tag, "test data generator stopping");
  }

  uint32_t waitedMs = 0u;

  //-- Join the generator task: it may be inside dsmrParserFeed right now and
  //-- the parser must not be reinitialised under a running feed.
  while ((testTaskHandle != NULL) && (waitedMs < TEST_TASK_JOIN_TIMEOUT_MS))
  {
    vTaskDelay(pdMS_TO_TICKS(20));
    waitedMs += 20u;
  }

  testArgumentsActive = NULL;
}

//-- --------------------------------------------------------------------------
//-- UART0 TX forwarding (dedicated task)
//-- --------------------------------------------------------------------------

//-- Line-inverse mask of the configured polarities: the RX bit the P1 Rx
//-- polarity setting requires, combined with the TX bit the P1 Tx polarity
//-- (Forwarding Data) setting selects. The two settings are independent and
//-- this is the only mask the receiver ever applies - there is no separate
//-- burst or idle mask and the TX idle never follows the RX polarity.
//-- uart_set_line_inverse() replaces the whole mask, so both bits must
//-- always travel together or the other side would flip.
static uint32_t lineInverseMask(bool rxInverted, bool txInverted)
{
  uint32_t mask = rxInverted ? (uint32_t)UART_SIGNAL_RXD_INV : 0u;

  if (txInverted)
  {
    mask |= (uint32_t)UART_SIGNAL_TXD_INV;
  }

  return mask;
}

//-- Applies the complete line-inverse mask to UART0. Identical consecutive
//-- masks skip the hardware update; the tracked mask becomes unknown
//-- whenever a driver is installed or deleted, because a fresh driver
//-- starts with the inversion cleared. Every actual change is counted and
//-- logged, so the console proves that the polarity never switches per
//-- telegram.
static void applyLineInverseMask(LoggerReceiver* self, uint32_t mask)
{
  if (!uart_is_driver_installed(LOGGER_P1_UART_PORT))
  {
    return;
  }

  if (self->appliedInverseMask == (int)mask)
  {
    return;
  }

  esp_err_t result = uart_set_line_inverse(LOGGER_P1_UART_PORT, mask);

  if (result != ESP_OK)
  {
    LOGGER_LOGW(tag, "UART0 line inversion 0x%02" PRIX32 " failed: %s", mask,
                esp_err_to_name(result));
    return;
  }

  LOGGER_LOGI(tag, "UART0 line inversion %d -> 0x%02" PRIX32 " (change #%u)",
              self->appliedInverseMask, mask, (unsigned)++maskChangeCount);
  self->appliedInverseMask = (int)mask;
}

//-- Installs the receiver's own TX driver on UART0 when none is installed.
//-- The line settings follow the resolved profile, mirroring the adapter
//-- configuration. Only the test path uses this: it opens no receive UART,
//-- so the receiver installs the driver once at start and keeps it
//-- installed across bursts. The live path never calls this - the
//-- parserDSMR adapter's driver serves reception and forwarding alike and
//-- stays installed for the whole run.
static void ensureForwardTxDriver(LoggerReceiver* self, bool rxInverted, bool txInverted,
                                  uint16_t frameLength)
{
  if (uart_is_driver_installed(LOGGER_P1_UART_PORT))
  {
    return;
  }

  const dsmrProfile* profile = self->parser.profile;

  uart_config_t uartConfig;
  memset(&uartConfig, 0, sizeof uartConfig);
  uartConfig.baud_rate = (profile != NULL) ? (int)profile->uartBaudRate : 115200;
  uartConfig.data_bits =
      ((profile != NULL) && (profile->uartDataBits == 7)) ? UART_DATA_7_BITS : UART_DATA_8_BITS;
  uartConfig.parity = ((profile == NULL) || (profile->uartParity == 0))
                          ? UART_PARITY_DISABLE
                          : ((profile->uartParity == 1) ? UART_PARITY_ODD : UART_PARITY_EVEN);
  uartConfig.stop_bits =
      ((profile != NULL) && (profile->uartStopBits == 2)) ? UART_STOP_BITS_2 : UART_STOP_BITS_1;
  uartConfig.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  uartConfig.source_clk = UART_SCLK_DEFAULT;

  esp_err_t result =
      uart_driver_install(LOGGER_P1_UART_PORT, LOGGER_FORWARD_RX_BUFFER_BYTES,
                          (int)frameLength + LOGGER_FORWARD_TX_SLACK_BYTES, 0, NULL, 0);

  if (result == ESP_OK)
  {
    result = uart_param_config(LOGGER_P1_UART_PORT, &uartConfig);
  }

  if (result == ESP_OK)
  {
    result = uart_set_pin(LOGGER_P1_UART_PORT, LOGGER_P1_UART0_TX_GPIO, LOGGER_P1_UART0_RX_GPIO,
                          UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
  }

  xSemaphoreTake(self->mutex, portMAX_DELAY);

  if (result != ESP_OK)
  {
    self->ownsTxDriver = false;
    self->appliedInverseMask = -1;
    xSemaphoreGive(self->mutex);

    LOGGER_LOGW(tag, "UART0 TX driver could not be installed: %s (burst skipped)",
                esp_err_to_name(result));

    if (uart_is_driver_installed(LOGGER_P1_UART_PORT))
    {
      uart_driver_delete(LOGGER_P1_UART_PORT);
    }

    return;
  }

  self->ownsTxDriver = true;
  self->appliedInverseMask = 0;
  xSemaphoreGive(self->mutex);

  uartInstallCount++;
  LOGGER_LOGI(tag, "UART0 driver installed (install #%u)", (unsigned)uartInstallCount);

  //-- The fresh driver starts with the inversion cleared: apply the
  //-- combined mask of both polarity settings and keep it for the whole
  //-- run.
  applyLineInverseMask(self, lineInverseMask(rxInverted, txInverted));
}

//-- Removes the test-mode TX driver the receiver installed. Only a real
//-- configuration change reaches this; no burst ever removes a driver.
static void releaseForwardTxDriver(LoggerReceiver* self)
{
  xSemaphoreTake(self->mutex, portMAX_DELAY);
  bool owned = self->ownsTxDriver;
  self->ownsTxDriver = false;
  self->appliedInverseMask = -1;
  xSemaphoreGive(self->mutex);

  if (owned && uart_is_driver_installed(LOGGER_P1_UART_PORT))
  {
    uart_driver_delete(LOGGER_P1_UART_PORT);
    uartRemoveCount++;
    LOGGER_LOGI(tag, "UART0 driver removed (remove #%u)", (unsigned)uartRemoveCount);
  }
}

//-- Marks the UART0 line-inverse mask as unknown after the adapter deleted
//-- its driver on stop, and counts the removal for the driver lifecycle
//-- diagnostics: a removal only ever happens at a configuration change.
static void forgetForwardMask(LoggerReceiver* self)
{
  xSemaphoreTake(self->mutex, portMAX_DELAY);
  self->appliedInverseMask = -1;
  xSemaphoreGive(self->mutex);
  uartRemoveCount++;
  LOGGER_LOGI(tag, "UART0 driver removed (remove #%u)", (unsigned)uartRemoveCount);
}

//-- Starts the live adapter task on UART0 with the given configuration.
//-- The adapter installs the driver and applies only the RX inverse, so the
//-- tracked mask starts from what it sets; the logger completes the
//-- line-inverse mask here with the TX bit of the P1 Tx polarity setting
//-- and keeps it for the whole run: TX idles at its own configured
//-- polarity and never switches before, during or after a burst.
static esp_err_t startLiveAdapter(LoggerReceiver* self, const loggerSettingsConfig* config)
{
  dsmrUartConfig uartConfig;
  memset(&uartConfig, 0, sizeof uartConfig);
  uartConfig.uartPort = LOGGER_P1_UART_PORT;
  uartConfig.rxPin = config->rxGpio;
  uartConfig.txPin = LOGGER_P1_UART0_TX_GPIO;

  //-- The first release uses an externally enabled request signal.
  uartConfig.requestGpio = -1;
  uartConfig.requestActiveHigh = true;
  uartConfig.taskStackSize = LOGGER_P1_TASK_STACK_BYTES;
  uartConfig.taskPriority = LOGGER_P1_TASK_PRIORITY;

  //-- RX polarity is a runtime setting chosen in the SPA: normal reads the
  //-- idle-high signal directly, inverted flips the receive line for
  //-- interface boards that invert before the ESP32-S3.
  uartConfig.invertRx = config->rxInverted;

  LOGGER_LOGI(tag, "P1 RX on UART0 gpio %d, polarity %s, tx idles at %s", config->rxGpio,
              config->rxInverted ? "inverted" : "normal",
              config->txInverted ? "inverted" : "normal");

  esp_err_t result = dsmrUartStart(&self->uart, &self->parser, &uartConfig, onParserEvent, self);

  xSemaphoreTake(self->mutex, portMAX_DELAY);
  self->appliedInverseMask =
      (result != ESP_OK) ? -1 : (config->rxInverted ? (int)UART_SIGNAL_RXD_INV : 0);
  xSemaphoreGive(self->mutex);

  if (result == ESP_OK)
  {
    uartInstallCount++;
    LOGGER_LOGI(tag, "UART0 driver installed (install #%u)", (unsigned)uartInstallCount);

    //-- The adapter applied its RX inverse; the logger completes the mask
    //-- with the TX bit of the P1 Tx polarity setting. The combined mask
    //-- stays for the whole run: no burst ever changes it.
    applyLineInverseMask(self, lineInverseMask(config->rxInverted, config->txInverted));

    //-- The driver is fresh; drop anything left in the hardware FIFO from
    //-- before the (re)start so the parser sees only new bytes.
    uart_flush_input(LOGGER_P1_UART_PORT);
  }

  return result;
}

//-- Waits until the test generator is not inside dsmrParserFeed(): the
//-- burst must not touch the parser state from two tasks at once.
static void forwardJoinTestFeed(LoggerReceiver* self)
{
  uint32_t waitedMs = 0u;

  while (self->generatorFeeding && (waitedMs < LOGGER_FORWARD_FEED_JOIN_MS))
  {
    vTaskDelay(pdMS_TO_TICKS(5));
    waitedMs += 5u;
  }
}

//-- Writes one copy of the selected frame to the already configured UART0
//-- driver and waits until it has finished transmitting on the wire. The
//-- payload points into the forwarding task's private burst copy, which
//-- stays untouched until the burst ends. The driver's TX ring decides how
//-- uart_write_bytes() behaves - a blocking write that ends when the whole
//-- frame reached the FIFO (the adapter's zero-sized ring in live mode) or
//-- a queueing write that returns once the bytes are enqueued (the
//-- frame-sized ring of the test driver) - and uart_wait_tx_done() confirms
//-- the physical completion either way. No line configuration is touched:
//-- the mask of the polarity settings has been in place since initialization.
//-- Returns false on a partial write or timeout.
static bool forwardCopy(const uint8_t* payload, uint16_t length)
{
  int written = uart_write_bytes(LOGGER_P1_UART_PORT, (const char*)payload, length);

  if (written != (int)length)
  {
    LOGGER_LOGW(tag, "UART0 TX copy incomplete: %d of %u bytes", written, (unsigned)length);
    return false;
  }

  esp_err_t result =
      uart_wait_tx_done(LOGGER_P1_UART_PORT, pdMS_TO_TICKS(LOGGER_FORWARD_TX_WAIT_MS));

  if (result != ESP_OK)
  {
    LOGGER_LOGW(tag, "UART0 TX copy did not finish on the wire within %d ms: %s",
                LOGGER_FORWARD_TX_WAIT_MS, esp_err_to_name(result));
    return false;
  }

  return true;
}

//-- Sends every selected burst once on the UART0 TX pin. The whole sequence
//-- runs under the control mutex, so a settings update or another task
//-- cannot interrupt it: a save arriving during a burst waits and applies
//-- to the next operation. The burst itself never touches the UART driver,
//-- the line configuration or the parser state: it writes the staged copy
//-- to the already configured UART, waits for the wire to finish and keeps
//-- the ignore window - the forwarding flag plus the echo guard - open
//-- until the logger's own copy can no longer come back on RX. The console
//-- never touches UART0 (it runs on USB-Serial-JTAG), so logging during a
//-- burst is safe. Blocking writes run in this task only, never in
//-- reception.
static void forwardTaskLoop(void* argument)
{
  LoggerReceiver* self = (LoggerReceiver*)argument;

  for (;;)
  {
    xSemaphoreTake(self->forwardWake, portMAX_DELAY);

    //-- Serialize the burst against start/stop/reconfigure.
    xSemaphoreTake(self->controlMutex, portMAX_DELAY);

    xSemaphoreTake(self->mutex, portMAX_DELAY);
    uint16_t length = 0u;
    const uint8_t* payload = NULL;

    if (self->forwardPending && (forwardBurstBuffer != NULL) && (forwardFrameBuffer != NULL) &&
        (self->forwardFrameLength > 0u))
    {
      self->forwardPending = false;

      //-- Snapshot into the task-owned buffer under the lock: the wire
      //-- copy then runs from a private buffer while the receive task may
      //-- already stage the next scheduled frame in the shared one.
      memcpy(forwardBurstBuffer, forwardFrameBuffer, self->forwardFrameLength);
      payload = forwardBurstBuffer;
      length = self->forwardFrameLength;
    }

    bool txInverted = self->hasActiveConfig && self->activeConfig.txInverted;
    bool testMode = self->hasActiveConfig && loggerSettingsIsTestGpio(self->activeConfig.rxGpio);
    bool configured = self->hasActiveConfig;

    if (length > 0u)
    {
      self->forwarding = true;
    }

    xSemaphoreGive(self->mutex);

    if ((length == 0u) || (!configured))
    {
      xSemaphoreGive(self->controlMutex);
      continue;
    }

    uint32_t startMs = uptimeMs();

    //-- Test mode: wait for the generator to leave a dsmrParserFeed() call
    //-- already in progress, so the burst's wire window opens with the
    //-- parser idle. The live path needs no join: reception keeps running
    //-- through the whole burst - the UART driver's RX path is independent
    //-- of the blocking TX write - and telegrams completing inside the
    //-- ignore window are dropped by the event callback instead.
    if (testMode)
    {
      forwardJoinTestFeed(self);
    }

    bool ok = uart_is_driver_installed(LOGGER_P1_UART_PORT);

    if (ok)
    {
      ok = forwardCopy(payload, length);
    }
    else
    {
      LOGGER_LOGW(tag, "UART0 driver is not installed, burst skipped");
    }

    uint32_t sentMs = uptimeMs();

    //-- Echo guard: the forwarded copy rides back onto the meter port the
    //-- logger's own RX listens to, so keep the ignore window open past the
    //-- end of the transmission until the last echo bytes can no longer
    //-- reach the parser.
    vTaskDelay(pdMS_TO_TICKS(LOGGER_FORWARD_ECHO_GUARD_MS));

    xSemaphoreTake(self->mutex, portMAX_DELAY);
    self->forwarding = false;

    //-- One count per telegram that reached the wire: the sent total the
    //-- status console shows next to the accepted and rejected counters.
    bool sentPersistDue = false;

    if (ok)
    {
      self->sentCount++;
      sentPersistDue = ((self->sentCount % LOGGER_TELEGRAM_COUNTER_PERSIST_EVERY_N) == 0u);
    }

    xSemaphoreGive(self->mutex);

    if (sentPersistDue && (counterTaskHandle != NULL))
    {
      xTaskNotifyGive(counterTaskHandle);
    }

    //-- The free heap after the burst lets memory pressure be read from the
    //-- console: web detail and raw requests malloc alongside the burst.
    //-- The reported duration is the pure wire time up to the end of the
    //-- transmission, the echo guard excluded.
    LOGGER_LOGI(tag, "forwarded %u bytes on UART0 TX, tx polarity %s, %s in %u ms, free heap %u",
                (unsigned)length, txInverted ? "inverted" : "normal", ok ? "sent" : "aborted",
                (unsigned)(sentMs - startMs), (unsigned)esp_get_free_heap_size());

    xSemaphoreGive(self->controlMutex);
  }
}

//-- --------------------------------------------------------------------------
//-- Accepted, rejected and sent telegram counter persistence (dedicated task)
//-- --------------------------------------------------------------------------

//-- Writes all three telegram totals to NVS. The write is skipped when no
//-- value has changed since the last persist so an idle or unconfigured
//-- meter does not wear the flash for nothing. All keys share one commit,
//-- so the stored values always belong to the same moment.
static void persistCounters(LoggerReceiver* self, uint32_t* lastPersistedAccepted,
                            uint32_t* lastPersistedRejected, uint32_t* lastPersistedSent)
{
  xSemaphoreTake(self->mutex, portMAX_DELAY);
  uint32_t accepted = self->acceptedCount;
  uint32_t rejected = self->rejectedCount;
  uint32_t sent = self->sentCount;
  xSemaphoreGive(self->mutex);

  if ((accepted == *lastPersistedAccepted) && (rejected == *lastPersistedRejected) &&
      (sent == *lastPersistedSent))
  {
    return;
  }

  nvs_handle_t handle;
  esp_err_t result = nvs_open(LOGGER_NVS_NAMESPACE, NVS_READWRITE, &handle);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "opening the counter namespace failed: %s", esp_err_to_name(result));
    return;
  }

  result = nvs_set_u32(handle, LOGGER_NVS_KEY_TELEGRAM_COUNT, accepted);

  if (result == ESP_OK)
  {
    result = nvs_set_u32(handle, LOGGER_NVS_KEY_REJECTED_COUNT, rejected);
  }

  if (result == ESP_OK)
  {
    result = nvs_set_u32(handle, LOGGER_NVS_KEY_SENT_COUNT, sent);
  }

  if (result == ESP_OK)
  {
    result = nvs_commit(handle);
  }

  nvs_close(handle);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "persisting the telegram counters failed: %s", esp_err_to_name(result));
    return;
  }

  *lastPersistedAccepted = accepted;
  *lastPersistedRejected = rejected;
  *lastPersistedSent = sent;
  LOGGER_LOGI(tag,
              "telegram counters persisted: %" PRIu32 " accepted, %" PRIu32 " rejected, %" PRIu32
              " sent",
              accepted, rejected, sent);
}

//-- Blocks until a task signals a new block of accepted, rejected or sent
//-- telegrams and then persists the three counters. The task never touches
//-- the parser or the receiver control state and only reads the counters
//-- under the data mutex, so it needs no join path.
static void telegramCounterTaskLoop(void* argument)
{
  LoggerReceiver* self = (LoggerReceiver*)argument;
  uint32_t lastPersistedAccepted = self->acceptedCount;
  uint32_t lastPersistedRejected = self->rejectedCount;
  uint32_t lastPersistedSent = self->sentCount;

  for (;;)
  {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    persistCounters(self, &lastPersistedAccepted, &lastPersistedRejected, &lastPersistedSent);
  }
}

//-- Zeroes all three telegram totals on operator request (the telnet
//-- zerocounters command): the running counters are cleared under the data
//-- mutex and the counter task is notified straight away, so the zeroed
//-- values reach NVS before any reboot could restore the old ones. The data
//-- loss counter and the telegram sequence are untouched; counting continues
//-- from zero.
void loggerReceiverZeroCounters(void)
{
  LoggerReceiver* self = &instance;

  xSemaphoreTake(self->mutex, portMAX_DELAY);
  self->acceptedCount = 0u;
  self->rejectedCount = 0u;
  self->sentCount = 0u;
  xSemaphoreGive(self->mutex);

  if (counterTaskHandle != NULL)
  {
    xTaskNotifyGive(counterTaskHandle);
  }

  LOGGER_LOGI(tag,
              "telegram counters zeroed by the console: accepted, rejected and sent are 0 again");
}

//-- --------------------------------------------------------------------------
//-- Receiver start / stop (callers hold the mutex)
//-- --------------------------------------------------------------------------

static esp_err_t startLocked(LoggerReceiver* self, const loggerSettingsConfig* config)
{
  dsmrParserConfig parserConfig;
  memset(&parserConfig, 0, sizeof parserConfig);
  parserConfig.countryCode = config->countryCode;
  parserConfig.profileId = config->profileId;

  //-- Explicit channel selections are submitted as expected device types.
  //-- Auto channels follow the type reported in 0-n:24.1.0, and Disabled is
  //-- a display-only setting handled when building the decoded summary.
  dsmrMbusDevice devices[DSMR_MAX_MBUS_DEVICES];
  uint8_t deviceCount = loggerSettingsBuildMbusDevices(config, devices, DSMR_MAX_MBUS_DEVICES);
  parserConfig.mbusDevices = (deviceCount > 0u) ? devices : NULL;
  parserConfig.mbusDeviceCount = deviceCount;

  //-- The parser initializes before any bytes are consumed, so a restarted
  //-- receiver cannot consume data for a half applied profile.
  dsmrParserStatus status =
      dsmrParserInit(&self->parser, &parserConfig, self->workspace, self->workspaceSize);

  if (status != DSMR_OK)
  {
    xSemaphoreTake(self->mutex, portMAX_DELAY);
    snprintf(self->lastError, sizeof self->lastError, "parser init failed: %s",
             dsmrStatusToString(status));
    LOGGER_LOGE(tag, "%s", self->lastError);
    xSemaphoreGive(self->mutex);
    return ESP_FAIL;
  }

  esp_err_t result;

  if (loggerSettingsIsTestGpio(config->rxGpio))
  {
    //-- No UART is opened: the test data generator becomes the single feed
    //-- task and passes synthetic frames through the same parser and event
    //-- callback as the UART adapter. Accepted test frames are still
    //-- forwarded on the TX pin, so the receiver installs its own driver.
    result = startTestGenerator(self, config);

    if (result == ESP_OK)
    {
      //-- The test driver stays installed across bursts, so its TX ring is
      //-- sized for the largest frame the generator can build; every copy
      //-- then queues in one non-blocking uart_write_bytes() call. The
      //-- combined polarity mask is applied here and kept for the whole run.
      ensureForwardTxDriver(self, config->rxInverted, config->txInverted,
                            TEST_TELEGRAM_BUFFER_BYTES);
    }
  }
  else
  {
    result = startLiveAdapter(self, config);
  }

  xSemaphoreTake(self->mutex, portMAX_DELAY);

  if (result != ESP_OK)
  {
    snprintf(self->lastError, sizeof self->lastError, "receiver start failed on GPIO %d: %s",
             config->rxGpio, esp_err_to_name(result));
  }
  else
  {
    self->receiverRunning = true;
    self->lastError[0] = '\0';

    //-- A boot or a settings change starts a new reception session: the
    //-- console deduplication is reset so the diagnostics of the new
    //-- configuration each show once, and stay quiet after that.
    self->loggedDiagValid = false;
  }

  xSemaphoreGive(self->mutex);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "%s", self->lastError);
    return result;
  }

  return ESP_OK;
}

//-- Stops and joins the receive task. Never called with the data mutex held:
//-- the callback of the task being joined takes that mutex.
static void stopJoined(LoggerReceiver* self)
{
  if (!self->receiverRunning)
  {
    return;
  }

  //-- The running feed task is either the UART adapter task or, with the
  //-- test selection, the test data generator task. Both are joined before
  //-- the parser is reinitialised.
  if (loggerSettingsIsTestGpio(self->activeConfig.rxGpio))
  {
    stopTestGenerator();
    releaseForwardTxDriver(self);
  }
  else
  {
    dsmrUartStop(&self->uart);
    forgetForwardMask(self);
  }

  xSemaphoreTake(self->mutex, portMAX_DELAY);
  self->receiverRunning = false;
  xSemaphoreGive(self->mutex);
}

//-- --------------------------------------------------------------------------
//-- Public operations
//-- --------------------------------------------------------------------------

esp_err_t loggerReceiverInit(void)
{
  //-- The UART0 driver re-attaches GPIO 43/44 each time it is (re)installed
  //-- at a configuration change; its pin reservation bookkeeping then reports
  //-- "GPIO 43/44 is not usable, maybe used by others" although both pins
  //-- serve UART0 on this board by design. Keep only the real errors of the
  //-- driver tag and drop that warning and info noise from the console.
  esp_log_level_set("uart", ESP_LOG_ERROR);

  LoggerReceiver* self = &instance;
  memset(self, 0, sizeof *self);

  self->mutex = xSemaphoreCreateMutex();
  self->controlMutex = xSemaphoreCreateMutex();
  self->forwardWake = xSemaphoreCreateBinary();

  if ((self->mutex == NULL) || (self->controlMutex == NULL) || (self->forwardWake == NULL))
  {
    return ESP_ERR_NO_MEM;
  }

  //-- The big telegram buffers (staging record, retained history, parser
  //-- workspace further down) are carved here, preferring PSRAM: they keep
  //-- more than a hundred kilobytes of frame storage off the small internal
  //-- heap that the radios, task stacks and drivers need.
  stagingRecord = (loggerTelegramRecord*)allocTelegramBuffer(sizeof *stagingRecord);
  self->records =
      (loggerTelegramRecord*)allocTelegramBuffer(sizeof(*self->records) * LOGGER_HISTORY_CAPACITY);
  forwardFrameBuffer = (uint8_t*)allocTelegramBuffer(DSMR_MAX_TELEGRAM_BYTES);
  forwardBurstBuffer = (uint8_t*)allocTelegramBuffer(DSMR_MAX_TELEGRAM_BYTES);

  if ((stagingRecord == NULL) || (self->records == NULL) || (forwardFrameBuffer == NULL) ||
      (forwardBurstBuffer == NULL))
  {
    LOGGER_LOGE(tag, "telegram buffers could not be allocated");
    return ESP_ERR_NO_MEM;
  }

  //-- The rolling sample table behind the Actual Graph: twice the baseline
  //-- is offered to the heap first (PSRAM preferred, see
  //-- allocTelegramBuffer) so the graph shows twice as many measurements
  //-- whenever the module can carry them; a tight heap falls back to the
  //-- baseline table instead of failing the boot.
  self->powerHistory = (loggerPowerHistorySample*)allocTelegramBuffer(
      sizeof(*self->powerHistory) * LOGGER_POWER_HISTORY_CAPACITY_MAX);
  self->powerHistoryCapacity = LOGGER_POWER_HISTORY_CAPACITY_MAX;

  if (self->powerHistory == NULL)
  {
    self->powerHistory = (loggerPowerHistorySample*)allocTelegramBuffer(
        sizeof(*self->powerHistory) * LOGGER_POWER_HISTORY_CAPACITY);
    self->powerHistoryCapacity = LOGGER_POWER_HISTORY_CAPACITY;
  }

  if (self->powerHistory == NULL)
  {
    LOGGER_LOGE(tag, "power history table could not be allocated");
    return ESP_ERR_NO_MEM;
  }

  LOGGER_LOGI(tag, "power history table: %" PRIu16 " measurement slots",
              self->powerHistoryCapacity);

  //-- The accepted, rejected and sent telegram totals continue across a
  //-- reset or power cycle: the values the counter task last persisted are
  //-- the starting point of the new reception session. Missing keys (first
  //-- boot) simply keep zero.
  nvs_handle_t handle;
  esp_err_t nvsResult = nvs_open(LOGGER_NVS_NAMESPACE, NVS_READONLY, &handle);

  if (nvsResult == ESP_OK)
  {
    uint32_t storedAccepted = 0u;
    uint32_t storedRejected = 0u;
    uint32_t storedSent = 0u;

    if (nvs_get_u32(handle, LOGGER_NVS_KEY_TELEGRAM_COUNT, &storedAccepted) == ESP_OK)
    {
      self->acceptedCount = storedAccepted;
    }

    if (nvs_get_u32(handle, LOGGER_NVS_KEY_REJECTED_COUNT, &storedRejected) == ESP_OK)
    {
      self->rejectedCount = storedRejected;
    }

    if (nvs_get_u32(handle, LOGGER_NVS_KEY_SENT_COUNT, &storedSent) == ESP_OK)
    {
      self->sentCount = storedSent;
    }

    nvs_close(handle);
    LOGGER_LOGI(tag,
                "telegram counters restored from NVS: %" PRIu32 " accepted, %" PRIu32 " rejected, "
                "%" PRIu32 " sent",
                self->acceptedCount, self->rejectedCount, self->sentCount);
  }
  else if (nvsResult == ESP_ERR_NVS_NOT_FOUND)
  {
    LOGGER_LOGI(tag, "no stored telegram counters yet, starting at zero");
  }
  else
  {
    LOGGER_LOGW(tag, "telegram counters could not be read from NVS: %s",
                esp_err_to_name(nvsResult));
  }

  //-- One-time rebase of the persisted rejected total whenever the counting
  //-- rule changed: earlier firmware counted every parser diagnostic as a
  //-- rejection, then every faulty frame, then every CRC failure (a mismatch
  //-- or a missing CRC) wherever it arrived, while this firmware counts only
  //-- the CRC failures on a telegram the read interval makes due, so a stored
  //-- total holds events the current rule does not count. The first boot
  //-- after such a firmware zeroes the rejected counter once; the marker key
  //-- keeps every later boot restoring the running total as usual.
  bool rejectedRebaseNeeded = false;

  if (nvsResult == ESP_OK)
  {
    if (nvs_open(LOGGER_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK)
    {
      uint32_t rebaseMarker = 0u;

      if ((nvs_get_u32(handle, LOGGER_NVS_KEY_REJECTED_REBASE, &rebaseMarker) != ESP_OK) ||
          (rebaseMarker < 3u))
      {
        rejectedRebaseNeeded = true;
      }

      nvs_close(handle);
    }
  }

  if (rejectedRebaseNeeded)
  {
    if (nvs_open(LOGGER_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK)
    {
      nvs_set_u32(handle, LOGGER_NVS_KEY_REJECTED_COUNT, 0u);
      nvs_set_u32(handle, LOGGER_NVS_KEY_REJECTED_REBASE, 3u);
      nvs_commit(handle);
      nvs_close(handle);
    }

    self->rejectedCount = 0u;
    LOGGER_LOGI(tag,
                "rejected counter rebased: earlier totals also counted frames the interval skips");
  }

  //-- The console line, the telegram list and the panel number accepted
  //-- telegrams by sequence; starting that sequence from the restored total
  //-- makes the visible telegram numbers continue across a reset or power
  //-- cycle as well, instead of beginning again at one every boot.
  self->nextSequence = self->acceptedCount;

  //-- The forwarding task lives for the whole run and blocks until the
  //-- callback stages a burst; without a driver installed a burst is skipped.
  if (xTaskCreate(forwardTaskLoop, "p1Forward", LOGGER_FORWARD_TASK_STACK_BYTES, self,
                  LOGGER_FORWARD_TASK_PRIORITY, NULL) != pdPASS)
  {
    LOGGER_LOGW(tag, "forwarding task could not be created: TX forwarding disabled");
  }
  else
  {
    LOGGER_LOGI(tag, "UART0 TX forwarding ready: every read telegram schedules a burst, each burst "
                     "sends the frame once through the installed UART0 driver at the configured TX "
                     "polarity, bursts queue behind each other");
  }

  //-- The counter task persists both running totals whenever either counter
  //-- completes another block of 25, so the totals survive a reset or power
  //-- cycle.
  if (xTaskCreate(telegramCounterTaskLoop, "p1Counter", LOGGER_TELEGRAM_COUNTER_TASK_STACK_BYTES,
                  self, LOGGER_TELEGRAM_COUNTER_TASK_PRIORITY, &counterTaskHandle) != pdPASS)
  {
    counterTaskHandle = NULL;
    LOGGER_LOGW(tag, "telegram counter task could not be created: counter persistence disabled");
  }

  dsmrParserConfig probe;
  memset(&probe, 0, sizeof probe);
  probe.countryCode = "NL";
  probe.profileId = "nl.dsmr.5.0";
  self->workspaceSize = dsmrParserWorkspaceSizeNeeded(&probe);

  if (self->workspaceSize > DSMR_DEFAULT_WORKSPACE_BYTES)
  {
    LOGGER_LOGE(tag, "workspace too small: need %u have %u", (unsigned)self->workspaceSize,
                (unsigned)DSMR_DEFAULT_WORKSPACE_BYTES);
    return ESP_ERR_INVALID_SIZE;
  }

  parserWorkspace = (uint8_t*)allocTelegramBuffer(DSMR_DEFAULT_WORKSPACE_BYTES);

  if (parserWorkspace == NULL)
  {
    LOGGER_LOGE(tag, "parser workspace could not be allocated");
    return ESP_ERR_NO_MEM;
  }

  self->workspace = parserWorkspace;
  self->initialized = true;
  return ESP_OK;
}

esp_err_t loggerReceiverStart(const loggerSettingsConfig* config)
{
  LoggerReceiver* self = &instance;

  if (!self->initialized || (config == NULL))
  {
    return ESP_ERR_INVALID_STATE;
  }

  //-- Serializes receiver control against a concurrent configuration change.
  xSemaphoreTake(self->controlMutex, portMAX_DELAY);
  esp_err_t result = startLocked(self, config);

  if (result == ESP_OK)
  {
    xSemaphoreTake(self->mutex, portMAX_DELAY);
    self->activeConfig = *config;
    self->hasActiveConfig = true;
    self->hasLastAccepted = false;
    xSemaphoreGive(self->mutex);
  }

  xSemaphoreGive(self->controlMutex);
  return result;
}

esp_err_t loggerReceiverApplyConfig(const loggerSettingsConfig* config)
{
  LoggerReceiver* self = &instance;

  if (!self->initialized)
  {
    return ESP_ERR_INVALID_STATE;
  }

  //-- Reject invalid candidates before touching the active configuration.
  if (!loggerSettingsValidate(config))
  {
    return ESP_ERR_INVALID_ARG;
  }

  //-- Serializes receiver control; the data mutex is only taken for short
  //-- field copies, never around stop/join, so the receive task's callback
  //-- cannot deadlock against a configuration change.
  xSemaphoreTake(self->controlMutex, portMAX_DELAY);

  xSemaphoreTake(self->mutex, portMAX_DELAY);
  loggerSettingsConfig previous = self->activeConfig;
  bool hadActive = self->hasActiveConfig;
  xSemaphoreGive(self->mutex);

  stopJoined(self);

  esp_err_t result = startLocked(self, config);

  if (result != ESP_OK)
  {
    //-- The previous configuration stays active; a failed change restores it.
    if (hadActive)
    {
      esp_err_t restore = startLocked(self, &previous);

      if (restore != ESP_OK)
      {
        xSemaphoreTake(self->mutex, portMAX_DELAY);
        snprintf(self->lastError, sizeof self->lastError,
                 "restore of previous configuration failed: %s", esp_err_to_name(restore));
        LOGGER_LOGE(tag, "%s", self->lastError);
        xSemaphoreGive(self->mutex);
      }
    }

    xSemaphoreGive(self->controlMutex);
    return result;
  }

  xSemaphoreTake(self->mutex, portMAX_DELAY);
  self->activeConfig = *config;
  self->hasActiveConfig = true;

  //-- Previously captured records stay available; the state returns to
  //-- awaiting data until the new profile accepts a telegram.
  self->hasLastAccepted = false;
  xSemaphoreGive(self->mutex);

  xSemaphoreGive(self->controlMutex);
  return ESP_OK;
}

bool loggerReceiverGetLatestGasReading(loggerGasReading* outReading)
{
  if (outReading == NULL)
  {
    return false;
  }

  xSemaphoreTake(instance.mutex, portMAX_DELAY);
  bool haveReading = instance.hasLastGas;

  if (haveReading)
  {
    outReading->gasMilliM3 = instance.lastGasMilliM3;
    outReading->hasGasTime = instance.lastGasHasTime;
    outReading->gasTimeUnix = instance.lastGasTimeUnix;
  }

  xSemaphoreGive(instance.mutex);
  return haveReading;
}

void loggerReceiverGetStatus(loggerReceiverStatus* status)
{
  LoggerReceiver* self = &instance;

  if (status == NULL)
  {
    return;
  }

  memset(status, 0, sizeof *status);
  xSemaphoreTake(self->mutex, portMAX_DELAY);

  status->receiverRunning = self->receiverRunning;
  status->acceptedCount = self->acceptedCount;
  status->rejectedCount = self->rejectedCount;
  status->sentCount = self->sentCount;
  status->dataLossCount = self->dataLossCount;
  copyBounded(status->lastDiagReason, sizeof status->lastDiagReason, self->lastDiagReason);
  copyBounded(status->lastDiagObis, sizeof status->lastDiagObis, self->lastDiagObis);
  copyBounded(status->lastError, sizeof status->lastError, self->lastError);

  if (self->hasActiveConfig)
  {
    status->rxGpio = self->activeConfig.rxGpio;
    status->rxInverted = self->activeConfig.rxInverted;
    status->txInverted = self->activeConfig.txInverted;
    status->intervalSeconds = self->activeConfig.intervalSeconds;
    copyBounded(status->activeProfileId, sizeof status->activeProfileId,
                self->activeConfig.profileId);
  }

  //-- A telegram is accepted at most once per read interval, so staleness
  //-- follows three configured intervals with the floor as minimum.
  uint32_t staleAfterMs = LOGGER_STALE_FLOOR_MS;

  if (self->hasActiveConfig)
  {
    uint32_t intervalStaleMs = self->activeConfig.intervalSeconds * 3000u;

    if (intervalStaleMs > staleAfterMs)
    {
      staleAfterMs = intervalStaleMs;
    }
  }

  status->staleAfterMs = staleAfterMs;
  status->uptimeMs = uptimeMs();

  if (!self->receiverRunning)
  {
    status->state = (self->lastError[0] != '\0') ? LOGGER_RECEIVER_ERROR
                                                 : LOGGER_RECEIVER_AWAITING_CONFIGURATION;
  }
  else if (!self->hasLastAccepted)
  {
    status->state = LOGGER_RECEIVER_AWAITING_DATA;
  }
  else
  {
    status->hasLastAccepted = true;
    status->lastAcceptedAgeMs = (uint32_t)(status->uptimeMs - self->lastAcceptedUptimeMs);
    status->state =
        (status->lastAcceptedAgeMs > staleAfterMs) ? LOGGER_RECEIVER_STALE : LOGGER_RECEIVER_OK;
  }

  xSemaphoreGive(self->mutex);
}

bool loggerReceiverGetPowerSnapshot(loggerPowerSnapshot* snapshot, uint32_t* capturedUptimeMs)
{
  LoggerReceiver* self = &instance;

  if ((snapshot == NULL) || (capturedUptimeMs == NULL))
  {
    return false;
  }

  xSemaphoreTake(self->mutex, portMAX_DELAY);
  bool found = self->hasLastPower;

  if (found)
  {
    *snapshot = self->lastPower;
    *capturedUptimeMs = self->lastPowerUptimeMs;
  }

  xSemaphoreGive(self->mutex);
  return found;
}

uint16_t loggerReceiverGetPowerHistory(loggerPowerHistorySample* outSamples, uint16_t maxSamples)
{
  LoggerReceiver* self = &instance;

  if ((outSamples == NULL) || (maxSamples == 0u))
  {
    return 0u;
  }

  xSemaphoreTake(self->mutex, portMAX_DELAY);

  uint16_t count = self->powerHistoryCount;

  if (count > maxSamples)
  {
    //-- Fewer samples asked than retained: give the newest ones.
    count = maxSamples;
  }

  //-- The ring's next write slot sits just past the oldest retained sample.
  uint16_t start = (uint16_t)((self->powerHistoryNext + self->powerHistoryCapacity - count) %
                              self->powerHistoryCapacity);

  for (uint16_t index = 0u; index < count; index++)
  {
    outSamples[index] = self->powerHistory[(start + index) % self->powerHistoryCapacity];
  }

  xSemaphoreGive(self->mutex);
  return count;
}

uint16_t loggerReceiverGetPowerHistoryCapacity(void)
{
  return instance.powerHistoryCapacity;
}

uint16_t loggerReceiverGetActualWindows(loggerActualWindow* outWindows, uint16_t maxWindows,
                                        bool includeOpen)
{
  if ((outWindows == NULL) || (maxWindows == 0u))
  {
    return 0u;
  }

  xSemaphoreTake(instance.mutex, portMAX_DELAY);

  //-- The closed windows oldest first, read out of the ring like the power
  //-- history above: the newest closed window sits closest to the open one.
  uint16_t count = instance.actualRingCount;

  if (count > maxWindows)
  {
    count = maxWindows;
  }

  uint16_t start = (uint16_t)((instance.actualRingNext + LOGGER_ACTUAL_WINDOW_CAPACITY - count) %
                              LOGGER_ACTUAL_WINDOW_CAPACITY);

  for (uint16_t index = 0u; index < count; index++)
  {
    outWindows[index] = instance.actualRing[(start + index) % LOGGER_ACTUAL_WINDOW_CAPACITY];
  }

  uint16_t written = count;

  if (includeOpen && instance.actualWindowStarted && (written < maxWindows))
  {
    loggerActualWindow* open = &outWindows[written];

    snprintf(open->timeText, sizeof open->timeText, "%s", instance.actualWindowText);

    for (uint8_t phase = 0u; phase < 3u; phase++)
    {
      open->usedWh[phase] = instance.actualUsedWh[phase];
      open->returnedWh[phase] = instance.actualReturnedWh[phase];
    }

    open->gasM3h = (instance.actualGasMs > 0u)
                       ? (instance.actualGasRateMs / (float)instance.actualGasMs)
                       : 0.0f;
    open->open = true;
    written++;
  }

  xSemaphoreGive(instance.mutex);
  return written;
}

bool loggerReceiverGetActiveConfig(loggerSettingsConfig* config)
{
  LoggerReceiver* self = &instance;

  if (config == NULL)
  {
    return false;
  }

  xSemaphoreTake(self->mutex, portMAX_DELAY);
  bool found = self->hasActiveConfig;

  if (found)
  {
    *config = self->activeConfig;
  }

  xSemaphoreGive(self->mutex);
  return found;
}

uint16_t loggerReceiverListRecords(loggerTelegramMeta* outRecords, uint16_t maxRecords)
{
  LoggerReceiver* self = &instance;

  if ((outRecords == NULL) || (maxRecords == 0u))
  {
    return 0u;
  }

  xSemaphoreTake(self->mutex, portMAX_DELAY);
  uint16_t written = 0u;

  //-- Newest first.
  for (uint16_t offset = 0u; (offset < LOGGER_HISTORY_CAPACITY) && (written < maxRecords); offset++)
  {
    uint8_t slot =
        (uint8_t)((self->writeIndex + LOGGER_HISTORY_CAPACITY - offset) % LOGGER_HISTORY_CAPACITY);

    if (!self->slotUsed[slot])
    {
      continue;
    }

    outRecords[written] = self->records[slot].meta;
    written++;
  }

  xSemaphoreGive(self->mutex);
  return written;
}

bool loggerReceiverInspectRecord(uint32_t sequence,
                                 bool (*inspect)(const loggerTelegramRecord* record,
                                                 void* userData),
                                 void* userData)
{
  LoggerReceiver* self = &instance;

  if (inspect == NULL)
  {
    return false;
  }

  bool found = false;
  xSemaphoreTake(self->mutex, portMAX_DELAY);

  for (uint8_t slot = 0; slot < LOGGER_HISTORY_CAPACITY; slot++)
  {
    if (self->slotUsed[slot] && (self->records[slot].meta.sequence == sequence))
    {
      found = inspect(&self->records[slot], userData);
      break;
    }
  }

  xSemaphoreGive(self->mutex);
  return found;
}

bool loggerReceiverGetRecord(uint32_t sequence, loggerTelegramRecord* outRecord)
{
  LoggerReceiver* self = &instance;

  if (outRecord == NULL)
  {
    return false;
  }

  bool found = false;
  xSemaphoreTake(self->mutex, portMAX_DELAY);

  for (uint8_t slot = 0; slot < LOGGER_HISTORY_CAPACITY; slot++)
  {
    if (self->slotUsed[slot] && (self->records[slot].meta.sequence == sequence))
    {
      *outRecord = self->records[slot];
      found = true;
      break;
    }
  }

  xSemaphoreGive(self->mutex);
  return found;
}
