//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_web.c - SPA, WebSocket transport and JSON API over esp_http_server
//-- Date: 2026-12-12 · Build: 39
//--
//-- The SPA transfers all dynamic data over one WebSocket at /ws: the device
//-- pushes status, telegram-list and realtime-power JSON and answers
//-- form-urlencoded commands (cmd=config, cmd=save, cmd=telegrams,
//-- cmd=telegram, cmd=raw, cmd=power, cmd=ringfile, cmd=graph,
//-- cmd=actualgraph, cmd=hoursgraph (alias of graph&ring=hours),
//-- cmd=view, cmd=sync and cmd=restart — the system bar's [Restart] button
//-- synchronises the rings and, after the popup confirmation, reboots);
//-- raw telegram bytes travel as a binary frame behind their JSON header so
//-- no client ever interprets telegram text as HTML. Browser to device
//-- messages stay form-urlencoded so no third-party JSON parser is required
//-- on the device. The HTTP API serves only the versioned surface: every
//-- datum the telnet console and the SPA can request is a plain GET under
//-- /api/v3/ (a short descriptive name per endpoint, the index at /api/v3
//-- lists them) and the two SPA actions (save, view) are POSTs there; the
//-- frames answer exactly what the console prints, in JSON. There is no
//-- unversioned /api/ layer so a future v4 can define its own syntax. No
//-- frame ever carries the MQTT password: the settings frames omit it and a
//-- save without that field keeps the stored password. Handlers copy consistent snapshots
//-- from the receiver and never hold its lock while writing to the network;
//-- pushes run in their own task so a slow browser cannot stall reception.
//-- ==========================================================================

#include "logger_web.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "logger_board.h"
#include "logger_control.h"
#include "logger_contract.h"
#include "logger_coredump.h"
#include "logger_events.h"
#include "logger_hostname.h"
#include "logger_json_guard.h"
#include "logger_mqtt.h"
#include "logger_pricing.h"
#include "logger_receiver.h"
#include "logger_settings.h"
#include "logger_store.h"
#include "logger_tariffs.h"
#include "logger_telnet.h"
#include "wifi_provisioner.h"

//-- The ring editor Save carries a typed JSON document (row positions,
//-- pins and entered values) — the one API body that is not
//-- form-urlencoded, parsed with the registry's cJSON like the tariff
//-- documents.
#include "cJSON.h"

static const char* tag = "loggerWeb";
static bool webRequestAllowed(httpd_req_t* req);

//-- The application's notification for a saved configuration (network
//-- identity and MQTT live in the application, not in this component);
//-- installed through loggerWebSetSettingsSavedCallback.
static loggerWebSettingsSavedCb settingsSavedCallback = NULL;

//-- The program version string is defined (static) by the application entry
//-- (main/app_main.c) and read through its getter; the SPA header shows it
//-- through the status JSON.
extern const char* getAppVersion(void);

//-- Live Wi-Fi link state from the recovery manager in the application
//-- entry (main/app_main.c): the provisioner's own state latches, this one
//-- follows the station.
extern bool wifiManagerStationHasIp(void);

//-- The boot statistics the application keeps in NVS (main/app_main.c): how
//-- often the logger has started since the counters were last zeroed and
//-- the reset reason of the latest boot. The telnet console reads them
//-- through the same externs for its status command; the v3 status frame
//-- reports them to the SPA's Status view.
extern uint32_t bootCountGet(void);
extern uint32_t bootResetReasonGet(void);

//-- Embedded SPA assets (EMBED_TXTFILES in CMakeLists.txt).
extern const char indexHtmlStart[] asm("_binary_index_html_start");
extern const char indexHtmlEnd[] asm("_binary_index_html_end");
extern const char appJsStart[] asm("_binary_app_js_start");
extern const char appJsEnd[] asm("_binary_app_js_end");
extern const char styleCssStart[] asm("_binary_style_css_start");
extern const char styleCssEnd[] asm("_binary_style_css_end");

//-- The built-in contract help documents (EMBED_TXTFILES in CMakeLists.txt):
//-- the [Help] popup defaults GET /api/v3/help falls back to when the
//-- storage volume carries no copy of its own.
extern const char contractHelpEnStart[] asm("_binary_contractHelp_en_md_start");
extern const char contractHelpEnEnd[] asm("_binary_contractHelp_en_md_end");
extern const char contractHelpNlStart[] asm("_binary_contractHelp_nl_md_start");
extern const char contractHelpNlEnd[] asm("_binary_contractHelp_nl_md_end");

#define WEB_CONFIG_BODY_MAX (8u * 1024u)
#define WEB_BODY_MAX WEB_CONFIG_BODY_MAX
//-- Body of the view report; small enough for the stack.
#define WEB_VIEW_BODY_MAX 128u
#define WEB_BODY_DEADLINE_MS 10000u
//-- How long one socket may keep the server task waiting, see webRecv().
#define WEB_STALL_BUDGET_MS 10000u
#define WEB_STALL_GAP_MS 1000u
#define WEB_RECV_WAIT_TIMEOUT_S 5
#define WEB_STATUS_JSON_BYTES 1024
#define WEB_LIST_JSON_BYTES 2048
#define WEB_CONFIG_JSON_BYTES 6144
//-- The settings POST body carries either the SPA's form-urlencoded save or
//-- a whole deviceConfig.ini file (the GET ?ini export, a few kB at most):
//-- one heap buffer sized for the larger of the two. The ?ini download
//-- buffer carries the exported ini with the same headroom.
#define WEB_CONFIG_INI_BYTES (8u * 1024u)
//-- The power JSON also carries the bar history of the newest 90 accepted
//-- samples (watts plus their "HH:MM:SS" time text), so it is sized for the
//-- frame plus that array with headroom.
#define WEB_POWER_JSON_BYTES 6144
#define WEB_DETAIL_JSON_BYTES (24u * 1024u)
//-- The ring file JSON lists every retained record of one ring (the hours
//-- ring is the largest at seventy-three) with cumulative readings,
//-- consumption deltas, amounts, row pins and snapshot metadata, so it has
//-- headroom above the fullest table.
#define WEB_RINGFILE_JSON_BYTES (40u * 1024u)
//-- The event log holds fifty records. JSON escaping can expand each fixed-
//-- width text field sixfold, so the frame needs room for the worst case as
//-- well as the timestamp and field names.
//-- One event is at most about 150 bytes of JSON.
#define WEB_EVENTS_JSON_BYTES (LOGGER_EVENTS_CAPACITY * 176u + 256u)
//-- Transfer block of the core dump download.
#define WEB_COREDUMP_CHUNK_BYTES 2048u
//-- The editor snapshot lists at most the largest ring capacity (seventy-
//-- three rows: key, five readings, three amounts, the row pin and the key
//-- repair preview each), and the Save request is bounded by the store's
//-- edit bound. Both travel as heap buffers of their own.
#define WEB_RINGEDIT_JSON_BYTES (40u * 1024u)
#define WEB_RINGEDIT_BODY_MAX (20u * 1024u)
//-- The ring file upload (issue #93) carries a complete ring file as the
//-- raw request body: the fullest ring file today is the hours ring at a
//-- few kilobytes, the bound leaves headroom above it and above any
//-- capacity the rings may grow to.
#define WEB_RINGUPLOAD_BODY_MAX (16u * 1024u)
//-- A complete ringfile JSON document may be much larger than the pinned
//-- editor request. The store's JSON importer accepts at most 64 KiB; use
//-- the same bound for the HTTP JSON import path.
#define WEB_RINGFILE_BODY_MAX (64u * 1024u)

//-- Result codes from the ring library up from this value (its documented
//-- error base) are storage trouble: the editor answers those as 500.
#define WEB_RINGEDIT_IO_BASE 0x5600
//-- The period graph JSON lists one line per retained period (seventy-three
//-- hours, forty-seven days, thirty-seven months at most): the key, the three
//-- deltas, the money totals and — since the auxiliary billing layer — the
//-- all-in total, the effective and all-in rates, the coverage and the
//-- currency metadata each. One record costs up to about 220 bytes, so the
//-- widest frame (the hours ring at seventy-two plotted rows) needs past
//-- the original 8 kB: a truncated frame reaches the SPA as malformed JSON
//-- and leaves the graph blank (the same trap the Actual Graph frame
//-- documents below). The buffer lives in PSRAM whenever it can carry it.
#define WEB_HOURSGRAPH_JSON_BYTES (24u * 1024u)

//-- The Actual Graph frame carries up to the full receiver power history
//-- (a hundred samples, twice that when the heap carried the wider table at
//-- boot) with six phase figures and the gas rate each. One record costs up
//-- to about 105 bytes, so two hundred of them plus the frame tail need
//-- well past the original 12 kB: a truncated frame used to reach the SPA
//-- as malformed JSON and left the view blank.
#define WEB_ACTUALGRAPH_JSON_BYTES 24576

//-- The v3 status frame carries the reception status plus the Wi-Fi, control
//-- owner, boot statistic and MQTT fields the console's status command
//-- reports next to it, so it is sized with headroom above the fullest
//-- answer (the reset reason text is the longest added field).
#define WEB_STATUS_V3_JSON_BYTES 2048
//-- The v3 device frame renders the console's state block and the v3 store
//-- frame lists every file on the LittleFS volume with the capacity block,
//-- so both are sized with headroom above the fullest answer.
#define WEB_DEVICE_JSON_BYTES 2048
#define WEB_STORE_JSON_BYTES 8192

//-- The energy contract GET answers the whole stored document (up to the
//-- parser's 16 KiB file limit) JSON-escaped beside the parse verdict, the
//-- activation state and the revision summary, so the frame needs room for
//-- roughly double the document plus the summary. The POST body carries one
//-- candidate document, raw (not form-encoded): the file limit plus headroom
//-- for the trailing NUL.
#define WEB_CONTRACT_JSON_BYTES (80u * 1024u)
#define WEB_CONTRACT_BODY_MAX (LOGGER_CONTRACT_FILE_MAX_BYTES + 64u)

//-- --------------------------------------------------------------------------
//-- WebSocket transport
//-- --------------------------------------------------------------------------

//-- Browser clients with an open /ws session. Exactly one browser client
//-- holds the web control slot via the logger_control arbiter (the telnet
//-- console has its own slot and never displaces a page), so in practice
//-- this table only ever carries the owning fd. Pushes run from a dedicated
//-- task so a stalled client cannot block the receive task or the parser.
#define WS_MAX_CLIENTS 4
#define WS_PUSH_INTERVAL_MS 1000u
#define WS_PUSH_TASK_STACK_BYTES 4096
#define WS_PUSH_TASK_PRIORITY 5

static httpd_handle_t server;
static int wsFds[WS_MAX_CLIENTS];
static SemaphoreHandle_t wsMutex;
static SemaphoreHandle_t wsSendMutex;
static TaskHandle_t wsPushTask;
static uint32_t wsPushedAcceptedCount;
static uint32_t wsPushedPowerSequence;

static void wsClientsInit(void)
{
  //-- The send mutex comes first: wsSendFrame tolerates a missing mutex by
  //-- sending unlocked, so a failed creation here degrades to the old
  //-- behaviour instead of stalling every frame.
  if (wsSendMutex == NULL)
  {
    wsSendMutex = xSemaphoreCreateMutex();
  }

  if (wsMutex == NULL)
  {
    wsMutex = xSemaphoreCreateMutex();

    if (wsMutex == NULL)
    {
      return;
    }
  }

  xSemaphoreTake(wsMutex, portMAX_DELAY);

  for (uint8_t index = 0u; index < WS_MAX_CLIENTS; index++)
  {
    wsFds[index] = -1;
  }

  xSemaphoreGive(wsMutex);
}

static void wsClientAdd(int fd)
{
  if (wsMutex == NULL)
  {
    return;
  }

  xSemaphoreTake(wsMutex, portMAX_DELAY);

  bool known = false;
  bool stored = false;

  for (uint8_t index = 0u; index < WS_MAX_CLIENTS; index++)
  {
    if (wsFds[index] == fd)
    {
      known = true;
      break;
    }
  }

  if (!known)
  {
    for (uint8_t index = 0u; index < WS_MAX_CLIENTS; index++)
    {
      if (wsFds[index] == -1)
      {
        wsFds[index] = fd;
        stored = true;
        break;
      }
    }
  }

  xSemaphoreGive(wsMutex);

  if (!known)
  {
    LOGGER_LOGI(tag, "websocket client %d %s", fd,
                stored ? "connected" : "rejected: client limit reached");
  }

  if (server != NULL)
  {
    (void)httpd_sess_update_lru_counter(server, fd);
  }
}

static void wsClientRemove(int fd)
{
  if (wsMutex == NULL)
  {
    return;
  }

  xSemaphoreTake(wsMutex, portMAX_DELAY);

  for (uint8_t index = 0u; index < WS_MAX_CLIENTS; index++)
  {
    if (wsFds[index] == fd)
    {
      wsFds[index] = -1;
      break;
    }
  }

  xSemaphoreGive(wsMutex);
}

static bool wsClientCount(void)
{
  bool any = false;

  if (wsMutex == NULL)
  {
    return false;
  }

  xSemaphoreTake(wsMutex, portMAX_DELAY);

  for (uint8_t index = 0u; index < WS_MAX_CLIENTS; index++)
  {
    if (wsFds[index] != -1)
    {
      any = true;
      break;
    }
  }

  xSemaphoreGive(wsMutex);
  return any;
}

//-- Sends one WebSocket frame with every other sender on the socket locked
//-- out. The push task (status/telegram/power), the command handlers
//-- (replies, raw bytes, PONG) and the eviction frame all write to the one
//-- client socket, and two overlapping send() calls on a single lwIP
//-- netconn make the second one fail with EINPROGRESS - the "Failed to
//-- send WS header" warnings that used to drop the browser session on
//-- every collision. The mutex is created with the client table, before
//-- the /ws route exists, so every frame goes through here.
static esp_err_t wsSendFrame(httpd_handle_t target, int fd, httpd_ws_frame_t* frame)
{
  esp_err_t result;

  if (wsSendMutex != NULL)
  {
    xSemaphoreTake(wsSendMutex, portMAX_DELAY);
  }

  result = httpd_ws_send_frame_async(target, fd, frame);

  if (wsSendMutex != NULL)
  {
    xSemaphoreGive(wsSendMutex);
  }

  return result;
}

//-- Sends one text frame to a single client from outside a request. A client
//-- that cannot be reached is dropped from the table.
static void wsSendToClient(int fd, const char* text)
{
  if ((server == NULL) || (fd < 0))
  {
    return;
  }

  if (httpd_ws_get_fd_info(server, fd) != HTTPD_WS_CLIENT_WEBSOCKET)
  {
    wsClientRemove(fd);
    return;
  }

  httpd_ws_frame_t frame;
  memset(&frame, 0, sizeof frame);
  frame.type = HTTPD_WS_TYPE_TEXT;
  frame.payload = (uint8_t*)(uintptr_t)text;
  frame.len = strlen(text);

  esp_err_t sent = wsSendFrame(server, fd, &frame);

  if (sent != ESP_OK)
  {
    wsClientRemove(fd);
    return;
  }

  //-- Keep the control WebSocket most-recently-used so LRU purge cannot evict it.
  (void)httpd_sess_update_lru_counter(server, fd);
}

//-- Copies the fd of the /ws client that currently holds the web control
//-- slot. False when no browser holds it (no page has reported itself yet
//-- or every page closed): then no browser may receive pushes at all. The
//-- telnet console has its own slot and never blocks web pushes.
static bool webControlOwnerFd(int* ownerFd)
{
  if (!loggerControlGetOwner(LOGGER_CONTROL_WEB, ownerFd))
  {
    *ownerFd = -1;
    return false;
  }

  return *ownerFd >= 0;
}

static void wsSendToAll(const char* text)
{
  //-- Single-browser rule: only the client holding the web control slot is
  //-- pushed to; every other tab was evicted by the arbiter when this one
  //-- claimed the slot, so the client table already only ever carries that
  //-- one fd.
  int ownerFd = -1;

  if (!webControlOwnerFd(&ownerFd))
  {
    return;
  }

  wsSendToClient(ownerFd, text);
}

//-- The arbiter calls this when a newer browser tab claims the web control
//-- slot from the current web client (the telnet console owns its own slot
//-- and never evicts a page). The evicted page first gets
//-- the takeover text frame, then its socket is force-closed — the async
//-- send is queued before the close, so the browser still shows its popup
//-- with the take-control-back button. Modelled on the single-/ws-client
//-- rule of the reference radio project.
static void webEvictCallback(loggerControlClient evicted, int evictedFd)
{
  (void)evicted;
  wsSendToClient(evictedFd, "{\"type\":\"takenover\",\"message\":\"Control of the logger was "
                            "taken over by another browser page.\"}");

  //-- Give the TCP stack a moment to push the popup frame into the wire
  //-- before the close queues its FIN. A page that loses the socket without
  //-- ever seeing the message does not halt and reconnects within two
  //-- seconds, stealing control back and starting a ping-pong with the new
  //-- owner: message delivery is the one thing that must never lose that
  //-- race, so the close is deliberately delayed a little.
  vTaskDelay(pdMS_TO_TICKS(50));

  httpd_sess_trigger_close(server, evictedFd);
}

//-- Sends one text frame back on the request that received the command.
static esp_err_t wsSendReply(httpd_req_t* req, const char* text)
{
  httpd_ws_frame_t frame;
  memset(&frame, 0, sizeof frame);
  frame.type = HTTPD_WS_TYPE_TEXT;
  frame.payload = (uint8_t*)(uintptr_t)text;
  frame.len = strlen(text);
  return wsSendFrame(req->handle, httpd_req_to_sockfd(req), &frame);
}

//-- --------------------------------------------------------------------------
//-- JSON string builder
//-- --------------------------------------------------------------------------

typedef struct
{
  char* buffer;
  size_t capacity;
  size_t length;
  bool overflow;
} stringBuilder;

//-- Response and request buffers are sized to whole telegrams (up to 24 KB)
//-- while the internal heap must also carry the network stacks: with plain
//-- malloc() those large allocations then fail now and then and the answers
//-- come back "out of memory" while the PSRAM sits idle. The buffers
//-- therefore live in PSRAM whenever it can carry them, falling back to the
//-- internal heap when it cannot (the pattern the receiver already uses).
static void* webAllocate(size_t size)
{
  void* buffer = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  if (buffer == NULL)
  {
    buffer = malloc(size);
  }

  return buffer;
}

//-- Zeroed variant of webAllocate for the collector and edit arrays.
static void* webAllocateZeroed(size_t count, size_t itemSize)
{
  void* buffer = heap_caps_calloc(count, itemSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  if (buffer == NULL)
  {
    buffer = calloc(count, itemSize);
  }

  return buffer;
}

static void sbInit(stringBuilder* sb, char* buffer, size_t capacity)
{
  sb->buffer = buffer;
  sb->capacity = capacity;
  sb->length = 0u;
  sb->overflow = false;
  buffer[0] = '\0';
}

static void sbAppend(stringBuilder* sb, const char* text)
{
  if (sb->overflow || (sb->length >= sb->capacity))
  {
    sb->overflow = true;
    return;
  }

  size_t remaining = sb->capacity - sb->length;
  int written = snprintf(sb->buffer + sb->length, remaining, "%s", text);

  if ((written < 0) || ((size_t)written >= remaining))
  {
    sb->overflow = true;
    return;
  }

  sb->length += (size_t)written;
}

static void sbAppendFmt(stringBuilder* sb, const char* format, ...)
{
  if (sb->overflow || (sb->length >= sb->capacity))
  {
    sb->overflow = true;
    return;
  }

  size_t remaining = sb->capacity - sb->length;
  va_list arguments;
  va_start(arguments, format);
  int written = vsnprintf(sb->buffer + sb->length, remaining, format, arguments);
  va_end(arguments);

  if ((written < 0) || ((size_t)written >= remaining))
  {
    sb->overflow = true;
    return;
  }

  sb->length += (size_t)written;
}

//-- Appends a JSON string token with quotes, escaping per RFC 8259.
static void sbAppendJsonString(stringBuilder* sb, const char* value)
{
  sbAppend(sb, "\"");

  for (const char* cursor = value; *cursor != '\0'; cursor++)
  {
    char character = *cursor;

    if ((character == '"') || (character == '\\'))
    {
      sbAppendFmt(sb, "\\%c", character);
    }
    else if ((unsigned char)character < 0x20u)
    {
      sbAppendFmt(sb, "\\u%04X", (unsigned)(unsigned char)character);
    }
    else
    {
      char single[2] = {character, '\0'};
      sbAppend(sb, single);
    }
  }

  sbAppend(sb, "\"");
}

static esp_err_t sendJson(httpd_req_t* req, const char* json)
{
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t sendError(httpd_req_t* req, httpd_err_code_t code, const char* message)
{
  char buffer[160];
  snprintf(buffer, sizeof buffer, "{\"ok\":false,\"error\":\"%s\"}", message);

  //-- The conflict code names the concurrent-edit refusal of the contract
  //-- endpoints; everything below 500 stays the plain bad-request answer.
  if (code >= 500)
  {
    httpd_resp_set_status(req, "500 Internal Server Error");
  }
  else if (code == 404)
  {
    httpd_resp_set_status(req, "404 Not Found");
  }
  else if (code == 403)
  {
    httpd_resp_set_status(req, "403 Forbidden");
  }
  else if (code == 409)
  {
    httpd_resp_set_status(req, "409 Conflict");
  }
  else
  {
    httpd_resp_set_status(req, "400 Bad Request");
  }

  return sendJson(req, buffer);
}

static esp_err_t sendAsset(httpd_req_t* req, const char* start, const char* end,
                           const char* contentType)
{
  //-- EMBED_TXTFILES appends a terminating NUL after the file bytes: never
  //-- send it. A trailing NUL makes browsers reject the JavaScript with a
  //-- syntax error, which silently kills the whole SPA (dead buttons).
  while ((end > start) && (end[-1] == '\0'))
  {
    end--;
  }

  //-- The assets are embedded in the firmware and change with every flash:
  //-- always revalidate so a browser reload never runs a stale app.js after
  //-- a firmware update.
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_type(req, contentType);

  //-- Chunked transfer keeps every socket write small: on a noisy link one
  //-- stalled burst then trips the per-send timeout on a single 4 KB chunk
  //-- instead of abandoning a 200 KB block in one send, and the bytes the
  //-- browser did receive never have to start over from a retry storm.
  const size_t chunkSize = 4096u;
  const char* cursor = start;

  while (cursor < end)
  {
    size_t remaining = (size_t)(end - cursor);
    size_t length = (remaining > chunkSize) ? chunkSize : remaining;
    esp_err_t result = httpd_resp_send_chunk(req, cursor, (ssize_t)length);

    if (result != ESP_OK)
    {
      LOGGER_LOGW(tag, "asset %s transfer stalled after %ld byte(s): %s", req->uri,
                  (long)(cursor - start), esp_err_to_name(result));
      return result;
    }

    cursor += length;
  }

  return httpd_resp_send_chunk(req, NULL, 0);
}

//-- --------------------------------------------------------------------------
//-- Form body parsing (browser to device updates)
//-- --------------------------------------------------------------------------

static uint64_t webNowMs(void)
{
  return (uint64_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
}

//-- Receive one body chunk with the remaining overall deadline as the socket
//-- timeout, then restore the server default for subsequent keep-alive requests.
static int recvBodyChunk(httpd_req_t* req, void* buffer, size_t size, uint64_t* deadlineMs)
{
  uint64_t nowMs = webNowMs();

  if (nowMs >= *deadlineMs)
  {
    (void)shutdown(httpd_req_to_sockfd(req), SHUT_RDWR);
    return -1;
  }

  uint64_t remainingMs = *deadlineMs - nowMs;
  struct timeval timeout;
  timeout.tv_sec = (time_t)(remainingMs / 1000u);
  timeout.tv_usec = (long)((remainingMs % 1000u) * 1000u);

  if ((timeout.tv_sec == 0) && (timeout.tv_usec == 0))
  {
    timeout.tv_usec = 1;
  }

  int fd = httpd_req_to_sockfd(req);

  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) != 0)
  {
    return -1;
  }

  int chunk = httpd_req_recv(req, buffer, size);
  if (webNowMs() >= *deadlineMs)
  {
    (void)shutdown(fd, SHUT_RDWR);
  }
  struct timeval defaultTimeout = {.tv_sec = WEB_RECV_WAIT_TIMEOUT_S, .tv_usec = 0};
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &defaultTimeout, sizeof defaultTimeout);
  return chunk;
}

//-- Read a complete body within one overall deadline, so a client that trickles
//-- bytes cannot hold the single httpd task forever.
static bool recvBodyWhole(httpd_req_t* req, void* buffer, size_t length)
{
  uint64_t deadlineMs = webNowMs() + WEB_BODY_DEADLINE_MS;
  size_t received = 0u;

  while (received < length)
  {
    int chunk = recvBodyChunk(req, (char*)buffer + received, length - received, &deadlineMs);

    if (chunk <= 0)
    {
      return false;
    }

    received += (size_t)chunk;
  }

  return true;
}

static int readBody(httpd_req_t* req, char* buffer, size_t bufferSize)
{
  uint64_t deadlineMs = webNowMs() + WEB_BODY_DEADLINE_MS;
  int length = recvBodyChunk(req, buffer, bufferSize - 1u, &deadlineMs);

  if (length <= 0)
  {
    return -1;
  }

  buffer[length] = '\0';
  return length;
}

static bool hexDigit(char character, unsigned* out)
{
  if ((character >= '0') && (character <= '9'))
  {
    *out = (unsigned)(character - '0');
    return true;
  }

  if ((character >= 'a') && (character <= 'f'))
  {
    *out = (unsigned)(character - 'a') + 10u;
    return true;
  }

  if ((character >= 'A') && (character <= 'F'))
  {
    *out = (unsigned)(character - 'A') + 10u;
    return true;
  }

  return false;
}

//-- Decodes an application/x-www-form-urlencoded token of sourceLength bytes.
static void urlDecode(const char* source, size_t sourceLength, char* out, size_t outSize)
{
  const char* end = source + sourceLength;
  size_t position = 0u;

  while ((source < end) && ((position + 1u) < outSize))
  {
    if (*source == '+')
    {
      out[position++] = ' ';
      source++;
    }
    else if ((*source == '%') && ((end - source) > 2) && isxdigit((unsigned char)source[1]) &&
             isxdigit((unsigned char)source[2]))
    {
      unsigned high = 0u;
      unsigned low = 0u;

      //-- Hex digits include A-F: the browser encodes the mode separator as
      //-- %3A, so requiring decimal digits broke every expected:<type> value.
      if (hexDigit(source[1], &high) && hexDigit(source[2], &low))
      {
        out[position++] = (char)((high << 4) | low);
        source += 3;
      }
      else
      {
        out[position++] = *source;
        source++;
      }
    }
    else
    {
      out[position++] = *source;
      source++;
    }
  }

  out[position] = '\0';
}

//-- Copies and decodes the value of key from the form body. False when the
//-- key is absent.
static bool formGet(const char* body, const char* key, char* out, size_t outSize)
{
  size_t keyLength = strlen(key);
  const char* cursor = body;

  while (cursor != NULL)
  {
    if ((strncmp(cursor, key, keyLength) == 0) && (cursor[keyLength] == '='))
    {
      const char* valueStart = cursor + keyLength + 1u;
      const char* valueEnd = strchr(valueStart, '&');
      size_t valueLength =
          (valueEnd != NULL) ? (size_t)(valueEnd - valueStart) : strlen(valueStart);

      //-- Decode in place from the body: a body-sized copy does not fit the
      //-- server task stack (issue #144).
      urlDecode(valueStart, valueLength, out, outSize);
      return true;
    }

    cursor = strchr(cursor, '&');
    cursor = (cursor != NULL) ? (cursor + 1) : NULL;
  }

  return false;
}

//-- True when the query string carries the named option as a flag, with or
//-- without a value: "?ini" and "?ini=1" both select it, "?ring=hours" and
//-- "?initial=1" never do. The one exception is the value "off", which
//-- explicitly deselects the flag: the API view of the SPA always carries
//-- the parameter ("?ini=off" is the plain answer, "?ini=on" selects the
//-- option). Used by the ?ini options of the config and the contract GETs.
static bool queryHasFlag(const char* query, const char* key)
{
  size_t keyLength = strlen(key);
  const char* cursor = query;

  while (cursor != NULL)
  {
    const char* separator = strchr(cursor, '&');
    size_t tokenLength = (separator != NULL) ? (size_t)(separator - cursor) : strlen(cursor);

    if ((tokenLength >= keyLength) && (strncmp(cursor, key, keyLength) == 0) &&
        ((cursor[keyLength] == '=') || (cursor[keyLength] == '\0')))
    {
      //-- "?key=off" deselects the flag on purpose; a bare "?key" and every
      //-- other value select it.
      if ((cursor[keyLength] == '=') && ((tokenLength - keyLength - 1) == 3) &&
          (strncmp(cursor + keyLength + 1, "off", 3) == 0))
      {
        cursor = (separator != NULL) ? (separator + 1) : NULL;
        continue;
      }

      return true;
    }

    cursor = (separator != NULL) ? (separator + 1) : NULL;
  }

  return false;
}

//-- True when the body text starts like an ini file: its first non-blank
//-- character is a comment (';' or '#') or a [section] header. The
//-- form-urlencoded save always starts with a field name, so the payload
//-- itself decides between the ini import and the current form path of the
//-- settings POST.
static bool bodyLooksLikeIni(const char* body)
{
  for (const char* cursor = body; *cursor != '\0'; cursor++)
  {
    if (!isspace((unsigned char)*cursor))
    {
      return ((*cursor == ';') || (*cursor == '#') || (*cursor == '['));
    }
  }

  return false;
}

//-- --------------------------------------------------------------------------
//-- Settings JSON
//-- --------------------------------------------------------------------------

static const char* mbusTypeToString(dsmrMbusDeviceType type)
{
  switch (type)
  {
  case DSMR_MBUS_DEVICE_GAS:
    return "gas";
  case DSMR_MBUS_DEVICE_WATER:
    return "water";
  case DSMR_MBUS_DEVICE_HEAT:
    return "heat";
  case DSMR_MBUS_DEVICE_COOLING:
    return "cooling";
  case DSMR_MBUS_DEVICE_ELECTRICITY:
    return "electricity";
  case DSMR_MBUS_DEVICE_OTHER:
    return "other";
  default:
    return "other";
  }
}

static bool mbusTypeFromString(const char* text, dsmrMbusDeviceType* out)
{
  struct
  {
    const char* name;
    dsmrMbusDeviceType type;
  } types[] = {
      {"gas", DSMR_MBUS_DEVICE_GAS},
      {"water", DSMR_MBUS_DEVICE_WATER},
      {"heat", DSMR_MBUS_DEVICE_HEAT},
      {"cooling", DSMR_MBUS_DEVICE_COOLING},
      {"electricity", DSMR_MBUS_DEVICE_ELECTRICITY},
      {"other", DSMR_MBUS_DEVICE_OTHER},
  };

  for (size_t index = 0; index < sizeof types / sizeof types[0]; index++)
  {
    if (strcmp(text, types[index].name) == 0)
    {
      *out = types[index].type;
      return true;
    }
  }

  return false;
}

//-- One derived price of the settings frame: null when unavailable.
static void appendPriceField(stringBuilder* sb, const char* name, double value)
{
  if (isnan(value))
  {
    sbAppendFmt(sb, ",\"%s\":null", name);
  }
  else
  {
    sbAppendFmt(sb, ",\"%s\":%.5f", name, value);
  }
}

//-- The former price settings as read-only fields: what the installed contract
//-- charges now (the SPA's ring editor and tariff graph read them).
static void appendContractPriceJson(stringBuilder* sb)
{
  static const char* const names[LOGGER_CONTRACT_TERMS] = {
      "tariff1ImportPricePerKwh", "tariff2ImportPricePerKwh", "tariff1ExportPricePerKwh",
      "tariff2ExportPricePerKwh", "tariffGasPricePerM3",      "networkCostsPerMonthEuro"};
  loggerContractTerms terms;

  loggerContractLock();
  loggerContractTermsAt(loggerContractActive(), (int64_t)time(NULL), &terms);
  loggerContractUnlock();

  for (int index = 0; index < LOGGER_CONTRACT_TERMS; index++)
  {
    appendPriceField(sb, names[index], terms.value[index]);
  }
}

static void appendSettingsJson(stringBuilder* sb, const loggerSettingsConfig* config)
{
  sbAppendFmt(sb, "{\"rxGpio\":%d,\"intervalSeconds\":%" PRIu32 ",\"country\":", config->rxGpio,
              config->intervalSeconds);
  sbAppendJsonString(sb, config->countryCode);
  sbAppend(sb, ",\"profileId\":");
  sbAppendJsonString(sb, config->profileId);

  //-- Live P1 RX polarity: false reads the idle-high signal directly, true
  //-- inverts the receive line for interfaces that invert.
  sbAppend(sb, ",\"rxInverted\":");
  sbAppend(sb, config->rxInverted ? "true" : "false");

  //-- P1 TX polarity for the forwarding copy: false lets TX idle high and
  //-- sends the copy as-is, true inverts TXD - the inversion stays in place
  //-- at all times, not only while a burst runs.
  sbAppend(sb, ",\"txInverted\":");
  sbAppend(sb, config->txInverted ? "true" : "false");

  //-- Board display mode: true drives the piggyback board (panel, encoder
  //-- and buttons), false selects "No Display" (the board stays untouched).
  sbAppend(sb, ",\"displayEnabled\":");
  sbAppend(sb, config->displayEnabled ? "true" : "false");

  //-- TFT display orientation: false is the assembled landscape, true turns
  //-- the panel 180 degrees.
  sbAppend(sb, ",\"displayFlipped\":");
  sbAppend(sb, config->displayFlipped ? "true" : "false");

  //-- TFT display time-out in minutes: the panel backlight goes off this
  //-- many minutes after the last physical button action.
  sbAppendFmt(sb, ",\"displayTimeoutMinutes\":%u", (unsigned)config->displayTimeoutMinutes);

  //-- MQTT publication and network identity, prefilled into the settings
  //-- view. The password rides along so the field can show what is stored.
  sbAppend(sb, ",\"mqttBroker\":");
  sbAppendJsonString(sb, config->mqttBroker);
  sbAppendFmt(sb, ",\"mqttPort\":%u", (unsigned)config->mqttPort);
  sbAppend(sb, ",\"mqttUser\":");
  sbAppendJsonString(sb, config->mqttUser);

  //-- The MQTT password is never sent out over any channel (security rule):
  //-- no settings frame on HTTP or WebSocket carries it. The SPA keeps the
  //-- field empty and only sends a password when the operator types a new
  //-- one; an omitted field keeps the stored password (see
  //-- applySettingsFromForm).
  sbAppend(sb, ",\"mqttTopTopic\":");
  sbAppendJsonString(sb, config->mqttTopTopic);
  sbAppend(sb, ",\"mqttClientId\":");
  sbAppendJsonString(sb, config->mqttClientId);
  sbAppend(sb, ",\"mqttSubTopic\":");
  sbAppendJsonString(sb, config->mqttSubTopic);
  sbAppendFmt(sb, ",\"mqttIntervalSeconds\":%" PRIu32, config->mqttIntervalSeconds);
  sbAppend(sb, ",\"hostname\":");
  sbAppendJsonString(sb, config->hostname);
  sbAppendFmt(sb, ",\"fixedIpLastOctet\":%u", (unsigned)config->fixedIpLastOctet);

  //-- Meter store and tariffs: the three per-ring rfs synchronisation
  //-- intervals, the contract's prices of this moment and the dynamic tariffs
  //-- switch.
  sbAppendFmt(sb, ",\"rfsSyncHoursMinutes\":%u", (unsigned)config->rfsSyncHoursMinutes);
  sbAppendFmt(sb, ",\"rfsSyncDaysMinutes\":%u", (unsigned)config->rfsSyncDaysMinutes);
  sbAppendFmt(sb, ",\"rfsSyncMonthsMinutes\":%u", (unsigned)config->rfsSyncMonthsMinutes);
  sbAppendFmt(sb, ",\"saveCoredump\":%s", config->saveCoredump ? "true" : "false");

  //-- The price fields are derived from the contract (read-only; NULL where it
  //-- does not say).
  appendContractPriceJson(sb);

  sbAppend(sb, ",\"dynamicTariffsEnabled\":");
  sbAppend(sb, config->dynamicTariffsEnabled ? "true" : "false");

  sbAppend(sb, ",\"mbus\":[");

  for (uint8_t channel = DSMR_MBUS_CHANNEL_MIN; channel <= DSMR_MBUS_CHANNEL_MAX; channel++)
  {
    if (channel != DSMR_MBUS_CHANNEL_MIN)
    {
      sbAppend(sb, ",");
    }

    if (config->mbusMode[channel] == LOGGER_MBUS_MODE_AUTO)
    {
      sbAppend(sb, "\"auto\"");
    }
    else if (config->mbusMode[channel] == LOGGER_MBUS_MODE_DISABLED)
    {
      sbAppend(sb, "\"disabled\"");
    }
    else
    {
      sbAppendFmt(sb, "\"expected:");
      sbAppend(sb, mbusTypeToString(config->mbusType[channel]));
      sbAppend(sb, "\"");
    }
  }

  sbAppend(sb, "]}");
}

//-- Configuration snapshot for the settings view. The prefill comes from the
//-- configuration currently stored in NVS; the receiver's active
//-- configuration is the fallback when NVS cannot be read back, and both
//-- presence flags are reported so the SPA can word its message correctly.
static void appendConfigJson(stringBuilder* sb)
{
  loggerSettingsConfig stored;
  bool hasStored = (loggerSettingsLoad(&stored) == ESP_OK);

  loggerSettingsConfig active;
  bool hasActive = loggerReceiverGetActiveConfig(&active);

  loggerSettingsConfig* settings;

  if (hasStored)
  {
    settings = &stored;
  }
  else if (hasActive)
  {
    settings = &active;
  }
  else
  {
    settings = NULL;
  }

  sbAppend(sb, "{\"type\":\"config\",\"hasStored\":");
  sbAppend(sb, hasStored ? "true" : "false");
  sbAppend(sb, ",\"hasActive\":");
  sbAppend(sb, hasActive ? "true" : "false");
  sbAppend(sb, ",\"settings\":");

  if (settings != NULL)
  {
    appendSettingsJson(sb, settings);
  }
  else
  {
    sbAppend(sb, "null");
  }

  //-- The data source is a two-position choice: live data on the fixed P1
  //-- UART0 pins or the internal test generator. The interval bounds are
  //-- published so the SPA can configure its interval field.
  sbAppendFmt(sb, ",\"choices\":{\"liveGpio\":%d", LOGGER_RX_GPIO_LIVE);
  sbAppendFmt(sb, ",\"testGpio\":%d", LOGGER_RX_GPIO_TEST);
  sbAppendFmt(sb, ",\"intervalMin\":%u", (unsigned)LOGGER_SETTINGS_INTERVAL_MIN_S);
  sbAppendFmt(sb, ",\"intervalMax\":%u", (unsigned)LOGGER_SETTINGS_INTERVAL_MAX_S);
  sbAppend(sb, ",\"countries\":[");
  uint16_t profileCount = loggerSettingsProfileCount();
  char knownCountries[8][LOGGER_SETTINGS_COUNTRY_MAX];
  uint8_t knownCountryCount = 0u;
  bool firstCountry = true;

  for (uint16_t index = 0; index < profileCount; index++)
  {
    loggerSettingsProfileInfo info;

    if (!loggerSettingsProfileAt(index, &info))
    {
      continue;
    }

    bool known = false;

    for (uint8_t other = 0u; other < knownCountryCount; other++)
    {
      if (strcmp(knownCountries[other], info.countryCode) == 0)
      {
        known = true;
        break;
      }
    }

    if (known)
    {
      continue;
    }

    snprintf(knownCountries[knownCountryCount], LOGGER_SETTINGS_COUNTRY_MAX, "%s",
             info.countryCode);
    knownCountryCount++;

    sbAppendFmt(sb, "%s", firstCountry ? "" : ",");
    firstCountry = false;
    sbAppendJsonString(sb, info.countryCode);
  }

  sbAppend(sb, "],\"profiles\":[");

  for (uint16_t index = 0; index < profileCount; index++)
  {
    loggerSettingsProfileInfo info;

    if (!loggerSettingsProfileAt(index, &info))
    {
      continue;
    }

    const dsmrProfile* profile = dsmrProfileLookup(info.profileId);

    sbAppendFmt(sb, "%s{\"id\":", (index > 0u) ? "," : "");
    sbAppendJsonString(sb, info.profileId);
    sbAppendFmt(sb, ",\"country\":");
    sbAppendJsonString(sb, info.countryCode);
    sbAppendFmt(sb, ",\"label\":");
    sbAppendJsonString(sb, info.versionLabel);
    sbAppendFmt(sb, ",\"intervalMs\":%" PRIu32, info.telegramIntervalMs);
    sbAppend(sb, ",\"versions\":[");

    if ((profile != NULL) && (profile->acceptedVersions != NULL))
    {
      bool firstVersion = true;

      for (uint8_t versionIndex = 0; profile->acceptedVersions[versionIndex] != NULL;
           versionIndex++)
      {
        sbAppendFmt(sb, "%s", firstVersion ? "" : ",");
        firstVersion = false;
        sbAppendJsonString(sb, profile->acceptedVersions[versionIndex]);
      }
    }

    sbAppend(sb, "]}");
  }

  sbAppend(sb,
           "],\"mbusTypes\":[\"gas\",\"water\",\"heat\",\"cooling\",\"electricity\",\"other\"]");

  //-- Bounds of the rfs synchronisation interval and the wear estimate
  //-- inputs for the settings view (block count of the volume, estimated
  //-- block-sized writes per synchronisation and the flash cycle rating);
  //-- the lifetime itself is computed by the SPA from the entered value.
  sbAppendFmt(sb, ",\"rfsSyncMin\":%u", (unsigned)LOGGER_SETTINGS_RFS_SYNC_MIN_MINUTES);
  sbAppendFmt(sb, ",\"rfsSyncMax\":%u", (unsigned)LOGGER_SETTINGS_RFS_SYNC_MAX_MINUTES);

  //-- Bounds of the TFT display time-out in minutes for the Display group
  //-- of the settings view.
  sbAppendFmt(sb, ",\"displayTimeoutMin\":%u",
              (unsigned)LOGGER_SETTINGS_DISPLAY_TIMEOUT_MIN_MINUTES);
  sbAppendFmt(sb, ",\"displayTimeoutMax\":%u",
              (unsigned)LOGGER_SETTINGS_DISPLAY_TIMEOUT_MAX_MINUTES);

  uint32_t totalBlocks = 0u;
  uint32_t blockWritesPerSync = 0u;
  uint32_t flashWriteCycles = 0u;

  if (loggerStoreRfsWearInfo(&totalBlocks, &blockWritesPerSync, &flashWriteCycles))
  {
    sbAppendFmt(sb, ",\"rfsWear\":{\"totalBlocks\":%" PRIu32, totalBlocks);
    sbAppendFmt(sb, ",\"blockWritesPerSync\":%" PRIu32, blockWritesPerSync);
    sbAppendFmt(sb, ",\"flashWriteCycles\":%" PRIu32 "}", flashWriteCycles);
  }
  else
  {
    sbAppend(sb, ",\"rfsWear\":null");
  }

  sbAppend(sb, "}}");
}

//-- Applies and persists a complete configuration from a form-urlencoded
//-- body. Used by the HTTP POST and by cmd=save on the WebSocket so both
//-- paths validate and roll back identically. NULL on success, otherwise the
//-- failure reason for the SPA.
//-- Copies src into dst with leading and trailing blanks removed,
//-- truncating instead of overflowing.
static void copyTrimmed(char* dst, size_t dstSize, const char* src)
{
  while ((*src == ' ') || (*src == '\t'))
  {
    src++;
  }

  size_t length = strlen(src);

  while ((length > 0u) && ((src[length - 1u] == ' ') || (src[length - 1u] == '\t')))
  {
    length--;
  }

  if (length >= dstSize)
  {
    length = dstSize - 1u;
  }

  memcpy(dst, src, length);
  dst[length] = '\0';
}

//-- Lowercases every letter of the buffer in place (hostname spelling).
static void lowercaseText(char* text)
{
  while (*text != '\0')
  {
    if ((*text >= 'A') && (*text <= 'Z'))
    {
      *text = (char)(*text + ('a' - 'A'));
    }

    text++;
  }
}

//-- Activates and persists one complete candidate configuration: the
//-- receiver takes it over (the previous configuration rolls back on a
//-- failure), the versioned blob is stored (the previous configuration is
//-- restored when persistence fails), the board display settings apply and
//-- the application's callback adopts the network identity and MQTT. NULL on
//-- success, otherwise the failure reason. Shared by the form save and the
//-- ini import of the settings POST.
static const char* applySettingsCandidate(loggerSettingsConfig* candidate,
                                          const char* mqttPasswordOutcome)
{
  //-- Keep the configuration the receiver is running with so a persistence
  //-- failure can be rolled back completely.
  loggerSettingsConfig previous;
  bool hadPrevious = loggerReceiverGetActiveConfig(&previous);

  esp_err_t applied = loggerReceiverApplyConfig(candidate);

  if (applied != ESP_OK)
  {
    //-- The receiver already restored the previous configuration on failure.
    return (applied == ESP_ERR_INVALID_ARG) ? "invalid configuration" : "activation failed";
  }

  esp_err_t saved = loggerSettingsSave(candidate);

  if (saved != ESP_OK)
  {
    if (hadPrevious)
    {
      loggerReceiverApplyConfig(&previous);
    }

    return "persistence failed";
  }

  //-- The persisted configuration owns the board display mode, the panel
  //-- orientation and the idle display time-out too: apply them only now,
  //-- after activation and persistence both succeeded. The mode goes first:
  //-- a save that re-enables the display brings the panel up before the
  //-- orientation and time-out are laid over it; a save that selects
  //-- "No Display" tears the board down (both calls then no-op).
  loggerBoardSetEnabled(candidate->displayEnabled);
  loggerBoardSetRotation(candidate->displayFlipped);
  loggerBoardSetDisplayTimeoutMinutes(candidate->displayTimeoutMinutes);

  //-- Services outside the receive path (network identity, MQTT) adopt the
  //-- stored values through the application's notification callback.
  if (settingsSavedCallback != NULL)
  {
    settingsSavedCallback(candidate);
  }

  //-- The password itself is never logged: only what happened to it.
  LOGGER_LOGI(
      tag,
      "configuration applied and stored: gpio %d, profile %s, rx polarity %s, tx polarity %s, "
      "display %s, board %s, mqtt password %s",
      candidate->rxGpio, candidate->profileId, candidate->rxInverted ? "inverted" : "normal",
      candidate->txInverted ? "inverted" : "normal",
      candidate->displayFlipped ? "upside down" : "normal",
      candidate->displayEnabled ? "piggyback" : "none", mqttPasswordOutcome);
  return NULL;
}

//-- True when the broker text (scheme included) or port differs: the stored
//-- password belongs to the old endpoint and must not travel to a new one.
static bool mqttEndpointChanged(const loggerSettingsConfig* from, const loggerSettingsConfig* to)
{
  return (strcmp(from->mqttBroker, to->mqttBroker) != 0) || (from->mqttPort != to->mqttPort);
}

//-- Set in place of the password while an ini is parsed, to tell an ini
//-- without a password line from one that carries a value.
#define WEB_INI_NO_PASSWORD "\x01"

//-- The password of an ini import: the file's own value when it has one,
//-- else the stored one, but only for the same broker.
static void resolveIniPassword(const loggerSettingsConfig* stored, loggerSettingsConfig* candidate)
{
  if (strcmp(candidate->mqttPassword, WEB_INI_NO_PASSWORD) != 0)
  {
    return;
  }

  snprintf(candidate->mqttPassword, sizeof candidate->mqttPassword, "%s",
           mqttEndpointChanged(stored, candidate) ? "" : stored->mqttPassword);
}

//-- The caller owns errText: a scheduled-tariff rejection writes its detailed
//-- reason there (the other failure paths return static literals), so the
//-- returned pointer always outlives the call.
static const char* applySettingsFromForm(const char* body, char* errText, size_t errSize)
{
  char text[LOGGER_MQTT_BROKER_MAX];
  loggerSettingsConfig candidate;
  memset(&candidate, 0, sizeof candidate);
  loggerSettingsConfig carried;
  memset(&carried, 0, sizeof carried);
  bool haveCarried =
      (loggerSettingsLoad(&carried) == ESP_OK) || loggerReceiverGetActiveConfig(&carried);
  candidate.structVersion = LOGGER_SETTINGS_VERSION;

  //-- The board display mode defaults to the piggyback board (today's
  //-- behaviour): an absent displayEnabled field keeps the panel on.
  candidate.displayEnabled = true;

  //-- The P1 polarity defaults follow the interface boards in use, which
  //-- invert the signal (issue #41): an absent toggle field keeps both
  //-- toggles inverted instead of reading the lines as-is.
  candidate.rxInverted = true;
  candidate.txInverted = true;

  if (!formGet(body, "rxGpio", text, sizeof text))
  {
    return "missing rxGpio";
  }

  candidate.rxGpio = atoi(text);

  //-- The read interval in seconds is validated by clamping: a value below
  //-- the minimum becomes the minimum, a value above the maximum becomes the
  //-- maximum, so a save never fails over the interval alone.
  if (!formGet(body, "interval", text, sizeof text))
  {
    return "missing interval";
  }

  int interval = atoi(text);

  if (interval < (int)LOGGER_SETTINGS_INTERVAL_MIN_S)
  {
    interval = (int)LOGGER_SETTINGS_INTERVAL_MIN_S;
  }

  if (interval > (int)LOGGER_SETTINGS_INTERVAL_MAX_S)
  {
    interval = (int)LOGGER_SETTINGS_INTERVAL_MAX_S;
  }

  candidate.intervalSeconds = (uint32_t)interval;

  //-- P1 RX polarity toggle: 1 inverts the receive line (interfaces that
  //-- invert before the ESP32-S3), 0 reads the idle-high signal directly;
  //-- an absent field keeps the inverted default above.
  if (formGet(body, "rxInverted", text, sizeof text))
  {
    candidate.rxInverted = (text[0] == '1');
  }

  //-- P1 TX polarity toggle for the forwarding copy: 1 inverts TXD (the
  //-- copy idles low and leaves inverted), 0 sends it as-is; an absent
  //-- field keeps the inverted default above.
  if (formGet(body, "txInverted", text, sizeof text))
  {
    candidate.txInverted = (text[0] == '1');
  }

  //-- Core dump file switch: an absent field keeps the stored choice.
  candidate.saveCoredump = haveCarried && carried.saveCoredump;

  //-- The retired price settings are never edited: what is stored stays, for
  //-- the migration and a firmware rollback.
  if (haveCarried)
  {
    candidate.tariff1ImportPricePerKwh = carried.tariff1ImportPricePerKwh;
    candidate.tariff2ImportPricePerKwh = carried.tariff2ImportPricePerKwh;
    candidate.tariff1ExportPricePerKwh = carried.tariff1ExportPricePerKwh;
    candidate.tariff2ExportPricePerKwh = carried.tariff2ExportPricePerKwh;
    candidate.tariffGasPricePerM3 = carried.tariffGasPricePerM3;
    candidate.networkCostsPerMonthEuro = carried.networkCostsPerMonthEuro;
    memcpy(candidate.tariffSchedules, carried.tariffSchedules, sizeof candidate.tariffSchedules);
  }

  if (formGet(body, "saveCoredump", text, sizeof text))
  {
    candidate.saveCoredump = (text[0] == '1');
  }

  //-- Board display mode toggle: 1 drives the piggyback board, 0 selects
  //-- "No Display" (panel and board inputs untouched); an absent field
  //-- keeps the piggyback board.
  if (formGet(body, "displayEnabled", text, sizeof text))
  {
    candidate.displayEnabled = (text[0] == '1');
  }

  //-- Display orientation toggle: 1 turns the panel 180 degrees, 0 or an
  //-- absent field keeps the assembled landscape orientation.
  if (formGet(body, "displayFlipped", text, sizeof text))
  {
    candidate.displayFlipped = (text[0] == '1');
  }

  //-- The display time-out is clamped like the rfs sync interval: an
  //-- unusable value becomes the documented default.
  int displayTimeoutMinutes = (int)LOGGER_SETTINGS_DISPLAY_TIMEOUT_DEFAULT_MINUTES;

  if (formGet(body, "displayTimeoutMinutes", text, sizeof text))
  {
    displayTimeoutMinutes = atoi(text);
  }

  if ((displayTimeoutMinutes < (int)LOGGER_SETTINGS_DISPLAY_TIMEOUT_MIN_MINUTES) ||
      (displayTimeoutMinutes > (int)LOGGER_SETTINGS_DISPLAY_TIMEOUT_MAX_MINUTES))
  {
    displayTimeoutMinutes = (int)LOGGER_SETTINGS_DISPLAY_TIMEOUT_DEFAULT_MINUTES;
  }

  candidate.displayTimeoutMinutes = (uint16_t)displayTimeoutMinutes;

  //-- MQTT publication fields. Absent fields leave the candidate zeroed,
  //-- which keeps publication disabled; blanks around the values are cut.
  if (formGet(body, "mqttBroker", text, sizeof text))
  {
    copyTrimmed(candidate.mqttBroker, sizeof candidate.mqttBroker, text);
  }

  if (formGet(body, "mqttUser", text, sizeof text))
  {
    copyTrimmed(candidate.mqttUser, sizeof candidate.mqttUser, text);
  }

  //-- The MQTT password never travels to the client (see appendSettingsJson),
  //-- so the SPA can only send one it just received from the operator: an
  //-- omitted field keeps the stored password (the settings frame simply does
  //-- not carry it), a present empty field is an explicit clear.
  const char* mqttPasswordOutcome = "kept";

  bool passwordSupplied = formGet(body, "mqttPassword", text, sizeof text);

  if (passwordSupplied)
  {
    copyTrimmed(candidate.mqttPassword, sizeof candidate.mqttPassword, text);
    mqttPasswordOutcome = (candidate.mqttPassword[0] != '\0') ? "updated" : "cleared";
  }
  else if (haveCarried)
  {
    snprintf(candidate.mqttPassword, sizeof candidate.mqttPassword, "%s", carried.mqttPassword);
  }

  if (formGet(body, "mqttTopTopic", text, sizeof text))
  {
    copyTrimmed(candidate.mqttTopTopic, sizeof candidate.mqttTopTopic, text);
  }

  //-- The MQTT client id (broker identity and optional tariff topic
  //-- segment) and the tariff sub topic (default newTariffs when blank).
  if (formGet(body, "mqttClientId", text, sizeof text))
  {
    copyTrimmed(candidate.mqttClientId, sizeof candidate.mqttClientId, text);
  }

  if (formGet(body, "mqttSubTopic", text, sizeof text))
  {
    copyTrimmed(candidate.mqttSubTopic, sizeof candidate.mqttSubTopic, text);
  }

  //-- The broker port is clamped like the read interval: an unusable value
  //-- becomes the default 1883 whenever a broker is named at all.
  int mqttPort = 0;

  if (formGet(body, "mqttPort", text, sizeof text))
  {
    mqttPort = atoi(text);
  }

  if ((candidate.mqttBroker[0] != '\0') && ((mqttPort < 1) || (mqttPort > 65535)))
  {
    mqttPort = (int)LOGGER_SETTINGS_MQTT_PORT_DEFAULT;
  }

  candidate.mqttPort = (uint16_t)((mqttPort < 0) ? 0 : mqttPort);

  bool brokerChanged = haveCarried && mqttEndpointChanged(&carried, &candidate);

  if (brokerChanged && !passwordSupplied)
  {
    candidate.mqttPassword[0] = '\0';
    mqttPasswordOutcome = "cleared";
  }

  //-- The broadcast interval is clamped to its bounds; 0 means no broadcast.
  int mqttInterval = 0;

  if (formGet(body, "mqttInterval", text, sizeof text))
  {
    mqttInterval = atoi(text);
  }

  if (mqttInterval < 0)
  {
    mqttInterval = 0;
  }

  if (mqttInterval > (int)LOGGER_SETTINGS_MQTT_INTERVAL_MAX_S)
  {
    mqttInterval = (int)LOGGER_SETTINGS_MQTT_INTERVAL_MAX_S;
  }

  candidate.mqttIntervalSeconds = (uint32_t)mqttInterval;

  //-- The hostname arrives in any casing: stored lowercase.
  if (formGet(body, "hostname", text, sizeof text))
  {
    copyTrimmed(candidate.hostname, sizeof candidate.hostname, text);
    lowercaseText(candidate.hostname);
  }

  //-- The fixed IP keeps only its last octet; out-of-range input becomes a
  //-- plain DHCP address (0).
  int fixedOctet = 0;

  if (formGet(body, "fixedIp", text, sizeof text))
  {
    fixedOctet = atoi(text);
  }

  candidate.fixedIpLastOctet =
      (uint8_t)((fixedOctet < 1) ? 0 : ((fixedOctet > 254) ? 254 : fixedOctet));

  //-- The three per-ring rfs synchronisation intervals are clamped like the
  //-- read interval: an unusable value becomes that ring's documented
  //-- default (10, 60 and 360 minutes).
  const struct
  {
    const char* field;
    uint16_t* target;
    uint16_t defaultMinutes;
  } ringSyncFields[] = {
      {"rfsSyncHours", &candidate.rfsSyncHoursMinutes,
       LOGGER_SETTINGS_RFS_SYNC_HOURS_DEFAULT_MINUTES},
      {"rfsSyncDays", &candidate.rfsSyncDaysMinutes, LOGGER_SETTINGS_RFS_SYNC_DAYS_DEFAULT_MINUTES},
      {"rfsSyncMonths", &candidate.rfsSyncMonthsMinutes,
       LOGGER_SETTINGS_RFS_SYNC_MONTHS_DEFAULT_MINUTES}};

  for (size_t index = 0u; index < (sizeof ringSyncFields / sizeof ringSyncFields[0]); index++)
  {
    int minutes = (int)ringSyncFields[index].defaultMinutes;

    if (formGet(body, ringSyncFields[index].field, text, sizeof text))
    {
      minutes = atoi(text);
    }

    if ((minutes < (int)LOGGER_SETTINGS_RFS_SYNC_MIN_MINUTES) ||
        (minutes > (int)LOGGER_SETTINGS_RFS_SYNC_MAX_MINUTES))
    {
      minutes = (int)ringSyncFields[index].defaultMinutes;
    }

    *ringSyncFields[index].target = (uint16_t)minutes;
  }

  //-- Dynamic tariffs switch: 1 lets the tariff table price the ring
  //-- records (contract prices as the fallback), 0 or an absent field always
  //-- uses the contract.
  if (formGet(body, "dynamicTariffs", text, sizeof text))
  {
    candidate.dynamicTariffsEnabled = (text[0] == '1');
  }

  if (!formGet(body, "country", candidate.countryCode, sizeof candidate.countryCode))
  {
    return "missing country";
  }

  if (!formGet(body, "profileId", candidate.profileId, sizeof candidate.profileId))
  {
    return "missing profileId";
  }

  for (uint8_t channel = DSMR_MBUS_CHANNEL_MIN; channel <= DSMR_MBUS_CHANNEL_MAX; channel++)
  {
    char key[8];
    snprintf(key, sizeof key, "mbus%u", (unsigned)channel);

    if (!formGet(body, key, text, sizeof text))
    {
      return "missing M-Bus channel selection";
    }

    if (strcmp(text, "auto") == 0)
    {
      candidate.mbusMode[channel] = LOGGER_MBUS_MODE_AUTO;
    }
    else if (strcmp(text, "disabled") == 0)
    {
      candidate.mbusMode[channel] = LOGGER_MBUS_MODE_DISABLED;
    }
    else if (strncmp(text, "expected:", 9) == 0)
    {
      candidate.mbusMode[channel] = LOGGER_MBUS_MODE_EXPECTED;

      if (!mbusTypeFromString(text + 9, &candidate.mbusType[channel]))
      {
        return "unknown M-Bus device type";
      }
    }
    else
    {
      return "unknown M-Bus channel mode";
    }
  }

  return applySettingsCandidate(&candidate, mqttPasswordOutcome);
}

//-- The settings POST fed a deviceConfig.ini file (the GET ?ini export or
//-- the telnet "settings save" file): the stored configuration seeds the
//-- candidate — keys the file omits keep their stored value, the mqtt
//-- password included (for the same broker only), which the HTTP export
//-- never carries — and the
//-- complete candidate is then validated, activated and persisted like any
//-- form save. The text is parsed in place (the parse splits it line by
//-- line), so the body buffer must stay writable for the whole call.
static const char* applySettingsFromIni(char* body, char* errText, size_t errSize)
{
  loggerSettingsConfig candidate;
  bool hadStored = (loggerSettingsLoad(&candidate) == ESP_OK);

  if (!hadStored)
  {
    memset(&candidate, 0, sizeof candidate);

    //-- Nothing stored to seed from: the interface boards in use invert the
    //-- P1 signal (issue #41), so a file that carries no polarity keys
    //-- leaves both toggles inverted.
    candidate.rxInverted = true;
    candidate.txInverted = true;

    //-- A fresh device defaults M-Bus channel 1 to the gas meter: an Auto
    //-- channel is never declared to the parser, so its readings are never
    //-- decoded and gas logging would stay off until the operator sets the
    //-- type by hand. A file that carries its own channel1 line still wins.
    candidate.mbusMode[1] = LOGGER_MBUS_MODE_EXPECTED;
    candidate.mbusType[1] = DSMR_MBUS_DEVICE_GAS;
  }

  //-- What the file is compared against (the HTTP export never carries the
  //-- password).
  const loggerSettingsConfig stored = candidate;
  snprintf(candidate.mqttPassword, sizeof candidate.mqttPassword, "%s", WEB_INI_NO_PASSWORD);

  //-- An ini never renames the device; the form field of the page does that.
  char ownHostname[LOGGER_HOSTNAME_MAX];
  loggerHostnameAfterLoad(candidate.hostname, ownHostname, sizeof ownHostname);

  uint32_t fields = 0u;
  uint32_t line = 0u;
  esp_err_t parsed = loggerSettingsParseIni(body, &candidate, &fields, &line);

  memcpy(candidate.hostname, ownHostname, sizeof candidate.hostname);

  if (parsed != ESP_OK)
  {
    snprintf(errText, errSize, "the settings ini stops at line %" PRIu32 ": %s", line,
             esp_err_to_name(parsed));
    return errText;
  }

  candidate.structVersion = LOGGER_SETTINGS_VERSION;
  resolveIniPassword(&stored, &candidate);

  if (!loggerSettingsValidate(&candidate))
  {
    snprintf(errText, errSize, "the settings ini leaves an invalid configuration");
    return errText;
  }

  const char* passwordOutcome = (strcmp(stored.mqttPassword, candidate.mqttPassword) == 0) ? "kept"
                                : (candidate.mqttPassword[0] == '\0') ? "cleared"
                                                                      : "updated";

  LOGGER_LOGI(tag, "settings ini import parsed %" PRIu32 " field(s) from the POST body", fields);
  return applySettingsCandidate(&candidate, passwordOutcome);
}

//-- --------------------------------------------------------------------------
//-- Status, list, detail and raw JSON builders
//-- --------------------------------------------------------------------------

static const char* stateName(loggerReceiverState state)
{
  switch (state)
  {
  case LOGGER_RECEIVER_AWAITING_CONFIGURATION:
    return "awaitingConfiguration";
  case LOGGER_RECEIVER_AWAITING_DATA:
    return "awaitingData";
  case LOGGER_RECEIVER_OK:
    return "ok";
  case LOGGER_RECEIVER_STALE:
    return "stale";
  case LOGGER_RECEIVER_ERROR:
    return "error";
  default:
    return "unknown";
  }
}

//-- Emits every status field but the closing brace: the plain status frame
//-- closes it right away, the v3 frame adds the console's Wi-Fi and control
//-- facts first.
static void appendStatusFields(stringBuilder* sb, const loggerReceiverStatus* status)
{
  sbAppend(sb, "{\"type\":\"status\",\"state\":");
  sbAppendJsonString(sb, stateName(status->state));
  sbAppendFmt(sb, ",\"receiverRunning\":%s", status->receiverRunning ? "true" : "false");
  sbAppendFmt(sb, ",\"rxGpio\":%d", status->rxGpio);
  sbAppend(sb, ",\"testMode\":");
  sbAppend(sb, (loggerSettingsIsTestGpio(status->rxGpio) && status->receiverRunning) ? "true"
                                                                                     : "false");
  sbAppendFmt(sb, ",\"intervalSeconds\":%" PRIu32, status->intervalSeconds);
  sbAppend(sb, ",\"activeProfileId\":");
  sbAppendJsonString(sb, status->activeProfileId);
  sbAppendFmt(sb, ",\"uptimeMs\":%" PRIu32, status->uptimeMs);
  sbAppendFmt(sb, ",\"staleAfterMs\":%" PRIu32, status->staleAfterMs);
  sbAppendFmt(sb, ",\"hasLastAccepted\":%s", status->hasLastAccepted ? "true" : "false");
  sbAppendFmt(sb, ",\"lastAcceptedAgeMs\":%" PRIu32, status->lastAcceptedAgeMs);
  sbAppendFmt(sb, ",\"acceptedCount\":%" PRIu32, status->acceptedCount);
  sbAppendFmt(sb, ",\"rejectedCount\":%" PRIu32, status->rejectedCount);
  sbAppendFmt(sb, ",\"dataLossCount\":%" PRIu32, status->dataLossCount);
  sbAppend(sb, ",\"lastDiagReason\":");
  sbAppendJsonString(sb, status->lastDiagReason);
  sbAppend(sb, ",\"lastDiagObis\":");
  sbAppendJsonString(sb, status->lastDiagObis);
  sbAppend(sb, ",\"lastError\":");
  sbAppendJsonString(sb, status->lastError);

  //-- Wall clock: the application's SNTP client sets the system clock after
  //-- the station joins. Until the first sync the header shows the uptime
  //-- instead, so the unavailability stays explicit.
  time_t now = time(NULL);
  bool wallClockAvailable = (now >= 1700000000);

  char deviceTime[20] = "";
  struct tm brokenTime;

  if (wallClockAvailable && (localtime_r(&now, &brokenTime) != NULL))
  {
    strftime(deviceTime, sizeof deviceTime, "%d-%m-%Y %H:%M", &brokenTime);
  }

  sbAppend(sb, ",\"firmwareVersion\":");
  sbAppendJsonString(sb, getAppVersion());
  sbAppend(sb, ",\"deviceTime\":");
  sbAppendJsonString(sb, deviceTime);
  sbAppendFmt(sb, ",\"wallClock\":%s", wallClockAvailable ? "true" : "false");

  //-- The browser tab title follows the configured hostname (issue #40):
  //-- the name announced to DHCP and mDNS — the built-in default when the
  //-- settings store none — read from the netif exactly like the Status
  //-- view's device block. Every status answer carries it, so the SPA can
  //-- title its tab from the first frame on and a settings rename shows
  //-- through without a reload.
  const char* appliedHostname = NULL;
  esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

  if ((station != NULL) && (esp_netif_get_hostname(station, &appliedHostname) == ESP_OK) &&
      (appliedHostname != NULL) && (appliedHostname[0] != '\0'))
  {
    sbAppend(sb, ",\"hostname\":");
    sbAppendJsonString(sb, appliedHostname);
  }
}

static void appendStatusJson(stringBuilder* sb, const loggerReceiverStatus* status)
{
  appendStatusFields(sb, status);
  sbAppend(sb, "}");
}

static void appendMetaJson(stringBuilder* sb, const loggerTelegramMeta* meta)
{
  sbAppendFmt(sb, "{\"sequence\":%" PRIu32, meta->sequence);
  sbAppendFmt(sb, ",\"receivedUptimeMs\":%" PRIu32, meta->receivedUptimeMs);
  sbAppend(sb, ",\"profileId\":");
  sbAppendJsonString(sb, meta->profileId);
  sbAppend(sb, ",\"reportedVersion\":");
  sbAppendJsonString(sb, meta->reportedVersion);

  //-- Meter time of OBIS 0-0:1.0.0 as "HH:MM:SS"; empty when unavailable.
  sbAppend(sb, ",\"meterTimeText\":");
  sbAppendJsonString(sb, meta->meterTimeText);
  sbAppendFmt(sb, ",\"crcVerified\":%s", meta->crcVerified ? "true" : "false");
  sbAppendFmt(sb, ",\"rawLength\":%u", (unsigned)meta->rawLength);
  sbAppendFmt(sb, ",\"fieldCount\":%u", (unsigned)meta->fieldCount);
  sbAppendFmt(sb, ",\"disabledChannelsMask\":%u", (unsigned)meta->disabledChannelsMask);
  sbAppend(sb, ",\"notes\":");
  sbAppendJsonString(sb, meta->notes);
  sbAppend(sb, "}");
}

static void appendTelegramListJson(stringBuilder* sb)
{
  loggerTelegramMeta list[LOGGER_HISTORY_CAPACITY];
  uint16_t count = loggerReceiverListRecords(list, LOGGER_HISTORY_CAPACITY);

  sbAppend(sb, "{\"type\":\"telegrams\",\"telegrams\":[");

  for (uint16_t index = 0u; index < count; index++)
  {
    sbAppendFmt(sb, "%s", (index > 0u) ? "," : "");
    appendMetaJson(sb, &list[index]);
  }

  sbAppend(sb, "]}");
}

//-- Power frame for the SPA realtime view: the signed watt, ampere and volt
//-- values of the three phases and the total of the most recently accepted
//-- telegram — the same frame the TFT panel draws. The scale is the panel's
//-- ladder step (loggerBoardPickPowerScale), so both presentations scale
//-- identically. The history array carries the newest retained samples (one
//-- per accepted telegram, oldest first): each sample is an object with its
//-- total watts and the "HH:MM:SS" time it belongs to, so the bar history of
//-- the SPA follows the device, not just what one browser happened to see,
//-- and a hovered bar can show its time and power. valid stays false until
//-- the first accepted telegram.
static void appendPowerJson(stringBuilder* sb)
{
  loggerPowerSnapshot snapshot;
  uint32_t capturedUptimeMs = 0u;
  bool valid = loggerReceiverGetPowerSnapshot(&snapshot, &capturedUptimeMs);

  sbAppend(sb, "{\"type\":\"power\",\"valid\":");
  sbAppend(sb, valid ? "true" : "false");

  if (!valid)
  {
    sbAppend(sb, "}");
    return;
  }

  loggerReceiverStatus status;
  loggerReceiverGetStatus(&status);

  sbAppendFmt(sb, ",\"sequence\":%" PRIu32, snapshot.sequence);
  sbAppendFmt(sb, ",\"capturedUptimeMs\":%" PRIu32, capturedUptimeMs);
  sbAppendFmt(sb, ",\"ageMs\":%" PRIu32, (uint32_t)(status.uptimeMs - capturedUptimeMs));
  sbAppendFmt(sb, ",\"testMode\":%s", snapshot.testData ? "true" : "false");
  sbAppend(sb, ",\"meterTime\":");
  sbAppendJsonString(sb, snapshot.meterTime);
  sbAppendFmt(sb, ",\"scale\":%" PRIu16, loggerBoardPickPowerScale(&snapshot));

  sbAppend(sb, ",\"phases\":[");

  for (uint8_t phase = 0u; phase < 3u; phase++)
  {
    sbAppendFmt(sb, "%s{\"watts\":%.1f,\"amps\":%.3f,\"volts\":%.1f}", (phase > 0u) ? "," : "",
                snapshot.phaseWatts[phase], snapshot.phaseAmps[phase], snapshot.phaseVolts[phase]);
  }

  sbAppendFmt(sb, "],\"total\":{\"watts\":%.1f,\"amps\":%.3f,\"volts\":%.1f}", snapshot.totalWatts,
              snapshot.totalAmps, snapshot.totalVolts);

  sbAppend(sb, ",\"country\":");
  sbAppendJsonString(sb, snapshot.countryCode);
  sbAppend(sb, ",\"profileId\":");
  sbAppendJsonString(sb, snapshot.profileId);
  sbAppendFmt(sb, ",\"intervalSeconds\":%" PRIu32, status.intervalSeconds);

  sbAppend(sb, ",\"history\":[");

  //-- The sample array is heap-allocated: appendPowerJson runs on the small
  //-- wsPush task stack too, where 90 samples do not fit. Out of memory
  //-- simply sends an empty history.
  loggerPowerHistorySample* history = webAllocate(sizeof *history * LOGGER_POWER_HISTORY_CAPACITY);

  if (history != NULL)
  {
    uint16_t historyCount = loggerReceiverGetPowerHistory(history, LOGGER_POWER_HISTORY_CAPACITY);

    for (uint16_t index = 0u; index < historyCount; index++)
    {
      sbAppendFmt(sb, "%s{\"watts\":%.1f,\"time\":", (index > 0u) ? "," : "",
                  (double)history[index].watts);
      sbAppendJsonString(sb, history[index].timeText);
      sbAppend(sb, "}");
    }

    free(history);
  }

  sbAppend(sb, "]}");
}

//-- Ring file frame for the SPA Show RingFile view and the v3 API. The
//-- established edT1/.../gas fields remain cumulative readings for existing
//-- clients. The consumption object carries the same per-period deltas and
//-- channel names as the editor POST, and the row pins make the snapshot
//-- suitable for the corresponding typed save API. The oldest row has no
//-- older baseline and therefore reports zero consumption with hasBaseline
//-- false.
static float ringFileConsumptionDelta(const loggerMeterRecord* newer,
                                      const loggerMeterRecord* older, uint32_t channel)
{
  const float* newerField = NULL;
  const float* olderField = NULL;

  switch (channel)
  {
  case 0u:
    newerField = &newer->energyDeliveredTariff1Kwh;
    olderField = &older->energyDeliveredTariff1Kwh;
    break;
  case 1u:
    newerField = &newer->energyDeliveredTariff2Kwh;
    olderField = &older->energyDeliveredTariff2Kwh;
    break;
  case 2u:
    newerField = &newer->energyReturnedTariff1Kwh;
    olderField = &older->energyReturnedTariff1Kwh;
    break;
  case 3u:
    newerField = &newer->energyReturnedTariff2Kwh;
    olderField = &older->energyReturnedTariff2Kwh;
    break;
  default:
    newerField = &newer->gasDeliveredM3;
    olderField = &older->gasDeliveredM3;
    break;
  }

  const int64_t newerMilli = llroundf(*newerField * 1000.0f);
  const int64_t olderMilli = llroundf(*olderField * 1000.0f);
  return (float)(newerMilli - olderMilli) / 1000.0f;
}

static void appendRingFileRecordJson(stringBuilder* sb, uint32_t index,
                                     const loggerStoreEditorRecord* row,
                                     const loggerStoreEditorRecord* older, bool first)
{
  static const char* const consumptionNames[LOGGER_STORE_EDITOR_CHANNELS] = {"edT1", "edT2", "erT1",
                                                                             "erT2", "gas"};
  const loggerMeterRecord* record = &row->record;

  sbAppendFmt(sb,
              "%s{\"key\":%" PRIu64 ",\"edT1\":%.3f,\"edT2\":%.3f,\"erT1\":%.3f,\"erT2\":%.3f,"
              "\"gas\":%.3f,\"ti\":%.2f,\"te\":%.2f,\"tG\":%.2f,\"nc\":%.2f",
              first ? "" : ",", row->key, record->energyDeliveredTariff1Kwh,
              record->energyDeliveredTariff2Kwh, record->energyReturnedTariff1Kwh,
              record->energyReturnedTariff2Kwh, record->gasDeliveredM3,
              record->tariffAmountImportEuro, record->tariffAmountExportEuro,
              record->tariffAmountGasEuro, record->networkCostsEuro);
  sbAppendFmt(sb, ",\"index\":%" PRIu32 ",\"checksum\":%" PRIu32 ",\"staged\":%s,\"locked\":%s",
              index, row->checksum, row->staged ? "true" : "false", row->locked ? "true" : "false");
  sbAppend(sb, ",\"consumption\":{");

  for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
  {
    const float value =
        (older != NULL) ? ringFileConsumptionDelta(record, &older->record, channel) : 0.0f;
    sbAppendFmt(sb, "%s\"%s\":%.3f", (channel > 0u) ? "," : "", consumptionNames[channel],
                (double)value);
  }

  sbAppendFmt(sb,
              "},\"amounts\":{\"ti\":%.2f,\"te\":%.2f,\"tg\":%.2f},\"network\":%.2f,"
              "\"hasBaseline\":%s}",
              (double)record->tariffAmountImportEuro, (double)record->tariffAmountExportEuro,
              (double)record->tariffAmountGasEuro, (double)record->networkCostsEuro,
              (older != NULL) ? "true" : "false");
}

//-- The optional ring selector of a ring file request: "ring=hours|days|"
//-- "month(s)" read from a form body or a URL query. Absent or empty keeps
//-- the hours default; an invalid name is reported as false so the caller
//-- can answer with an error.
static bool ringFromParameters(const char* parameters, loggerMeterRing_t* ring)
{
  *ring = LOGGER_RING_HOURS;

  if (parameters == NULL)
  {
    return true;
  }

  char name[16];

  if (!formGet(parameters, "ring", name, sizeof name))
  {
    return true;
  }

  return loggerStoreRingFromName(name, ring);
}

static void appendRingFileJson(stringBuilder* sb, loggerMeterRing_t ring)
{
  loggerStoreEditorMeta meta;
  memset(&meta, 0, sizeof meta);
  loggerStoreEditorRecord* rows =
      webAllocate(sizeof(loggerStoreEditorRecord) * LOGGER_STORE_EDITOR_MAX_EDITS);

  if (rows == NULL)
  {
    sbAppendFmt(sb, "{\"type\":\"ringfile\",\"ring\":\"%s\",\"records\":[],\"available\":false}",
                loggerStoreRingName(ring));
    return;
  }

  uint32_t count = 0u;
  const esp_err_t walked =
      loggerStoreEditorSnapshot(ring, &meta, rows, LOGGER_STORE_EDITOR_MAX_EDITS, &count);

  sbAppendFmt(sb, "{\"type\":\"ringfile\",\"ring\":\"%s\",\"records\":[",
              loggerStoreRingName(ring));

  for (uint32_t index = 0u; index < count; index++)
  {
    appendRingFileRecordJson(sb, index, &rows[index],
                             ((index + 1u) < count) ? &rows[index + 1u] : NULL, index == 0u);
  }

  sbAppendFmt(sb,
              "],\"available\":%s,\"count\":%" PRIu32 ",\"newestKey\":%" PRIu64
              ",\"capacity\":%" PRIu32 ",\"clockSynced\":%s,\"openPeriodKey\":%" PRIu64
              ",\"anchorOk\":%s,\"anchorProblem\":",
              (walked == ESP_OK) ? "true" : "false", meta.count, (count > 0u) ? rows[0].key : 0u,
              meta.capacity, meta.clockSynced ? "true" : "false", meta.openPeriodKey,
              meta.anchorOk ? "true" : "false");
  sbAppendJsonString(sb, meta.anchorProblem);
  sbAppend(sb, "}");
  free(rows);
}

//-- --------------------------------------------------------------------------
//-- Persistent event log (Events view)
//-- --------------------------------------------------------------------------

//-- The event reader walks oldest first, which is the order the SPA table
//-- displays. Each record keeps the ring's numeric timestamp alongside the
//-- two bounded text fields; the browser formats the timestamp for display.
typedef struct
{
  stringBuilder* sb;
  uint32_t emitted;
} EventsEmit;

static bool appendEventRecord(uint64_t timeStamp, const char* subsystem, const char* reason,
                              void* userData)
{
  EventsEmit* emit = (EventsEmit*)userData;
  stringBuilder* sb = emit->sb;

  sbAppendFmt(sb, "%s{\"timestamp\":%" PRIu64 ",\"subsystem\":", (emit->emitted > 0u) ? "," : "",
              timeStamp);
  sbAppendJsonString(sb, subsystem);
  sbAppend(sb, ",\"reason\":");
  sbAppendJsonString(sb, reason);
  sbAppend(sb, "}");
  emit->emitted++;

  return !sb->overflow;
}

static void appendEventsJson(stringBuilder* sb)
{
  EventsEmit emit;
  memset(&emit, 0, sizeof emit);
  emit.sb = sb;

  sbAppendFmt(sb, "{\"type\":\"events\",\"capacity\":%" PRIu32 ",\"records\":[",
              (uint32_t)LOGGER_EVENTS_CAPACITY);
  esp_err_t walked = loggerEventsListRecords(false, appendEventRecord, &emit);
  sbAppend(sb, "],\"available\":");
  sbAppendFmt(sb, "%s}", ((walked == ESP_OK) && !sb->overflow) ? "true" : "false");
}

//-- --------------------------------------------------------------------------
//-- Hours graph (Hours Graph view)
//-- --------------------------------------------------------------------------

//-- Period usage for the Hours, Days and Months Graph views. The ring
//-- stores the cumulative counters of every retained period, so the amount
//-- of one period is the difference between two consecutive retained
//-- records. The ring walk hands its records newest first; they are
//-- collected into this small array (the full capacity of the largest ring
//-- plus headroom) and rendered oldest first so the graph reads left to
//-- right. The oldest
//-- record has no predecessor and is left out. A difference below zero (a
//-- replaced meter resets its counters) is clamped to zero. A record that
//-- does not name the period directly after its retained predecessor
//-- (imported history that ends in the past, periods the ring no longer
//-- holds) would credit that whole gap to one bar, so such records are left
//-- out and the graph shows a hole.
#define WEB_HOURSGRAPH_MAX_RECORDS 80u

typedef struct
{
  uint64_t keys[WEB_HOURSGRAPH_MAX_RECORDS];
  loggerMeterRecord records[WEB_HOURSGRAPH_MAX_RECORDS];
  uint32_t collected;
} PeriodGraphCollect;

//-- Visitor of the period ring walk: stores each record newest first, the
//-- order the walk hands them. The walk stops once the ring capacity is
//-- reached; anything beyond would be a broken ring anyway.
static bool collectPeriodGraphRecord(uint64_t key, const loggerMeterRecord* record, void* userData)
{
  PeriodGraphCollect* collect = (PeriodGraphCollect*)userData;

  if (collect->collected >= WEB_HOURSGRAPH_MAX_RECORDS)
  {
    return false;
  }

  collect->keys[collect->collected] = key;
  collect->records[collect->collected] = *record;
  collect->collected++;
  return true;
}

//-- One hour's usage from two cumulative counter totals: the newer total
//-- minus the older one, clamped at zero for a counter reset.
static float usageDelta(float newerTotal, float olderTotal)
{
  float delta = newerTotal - olderTotal;
  return (delta > 0.0f) ? delta : 0.0f;
}

//-- Number of days in one month of a 2-digit year (20YY): the calendar
//-- needed to ask whether two YYMMDDhh keys name consecutive hours.
static uint8_t daysInMonth2000(unsigned year2, unsigned month)
{
  static const uint8_t daysPerMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

  if ((month == 2u) && (((2000u + year2) % 4u) == 0u) &&
      (((2000u + year2) % 100u) != 0u || ((2000u + year2) % 400u) == 0u))
  {
    return 29u;
  }

  return ((month >= 1u) && (month <= 12u)) ? daysPerMonth[month - 1u] : 31u;
}

//-- The hour key that follows a YYMMDDhh key (calendar carry over hour,
//-- day, month and year), so two retained records can be recognised as
//-- naming directly consecutive hours.
static uint64_t nextHourKey(uint64_t key)
{
  unsigned hour = (unsigned)(key % 100u);
  key /= 100u;
  unsigned day = (unsigned)(key % 100u);
  key /= 100u;
  unsigned month = (unsigned)(key % 100u);
  unsigned year2 = (unsigned)(key / 100u);

  hour++;

  if (hour > 23u)
  {
    hour = 0u;
    day++;

    if (day > daysInMonth2000(year2, month))
    {
      day = 1u;
      month++;

      if (month > 12u)
      {
        month = 1u;
        year2 = (year2 + 1u) % 100u;
      }
    }
  }

  return ((uint64_t)(year2 * 100u + month) * 100u + day) * 100u + hour;
}

//-- The day key that follows a YYMMDD key (calendar carry over day, month
//-- and year), so two retained records can be recognised as naming directly
//-- consecutive days.
static uint64_t nextDayKey(uint64_t key)
{
  unsigned day = (unsigned)(key % 100u);
  key /= 100u;
  unsigned month = (unsigned)(key % 100u);
  unsigned year2 = (unsigned)(key / 100u);

  day++;

  if (day > daysInMonth2000(year2, month))
  {
    day = 1u;
    month++;

    if (month > 12u)
    {
      month = 1u;
      year2 = (year2 + 1u) % 100u;
    }
  }

  return ((uint64_t)year2 * 100u + month) * 100u + day;
}

//-- The month key that follows a YYMM key (calendar carry over year), so
//-- two retained records can be recognised as naming directly consecutive
//-- months.
static uint64_t nextMonthKey(uint64_t key)
{
  unsigned month = (unsigned)(key % 100u);
  unsigned year2 = (unsigned)(key / 100u);

  month++;

  if (month > 12u)
  {
    month = 1u;
    year2 = (year2 + 1u) % 100u;
  }

  return (uint64_t)year2 * 100u + month;
}

//-- The key of the period that follows a retained key of one ring: the
//-- calendar successor in the ring's own key shape (YYMMDDhh, YYMMDD or
//-- YYMM).
static uint64_t nextPeriodKey(loggerMeterRing_t ring, uint64_t key)
{
  if (ring == LOGGER_RING_DAYS)
  {
    return nextDayKey(key);
  }

  if (ring == LOGGER_RING_MONTHS)
  {
    return nextMonthKey(key);
  }

  return nextHourKey(key);
}

//-- Emits one period graph frame under a caller-chosen type name: one line
//-- per retained period (except the oldest) with the per-period
//-- used/returned kWh and gas m³ plus that period's three direction amounts
//-- in EUR under the rubrics ti (import), te (export) and tG (gas) — the
//-- figures the tariff calculator valued minute by minute against the
//-- tariff active at each instant (the fictional billing figures while no
//-- calculator is registered, as the RingFile table prints them) — and its
//-- stored network and transport amount under the rubric nc, oldest first,
//-- plus the ring's selector name as the walk echoed it. The two
//-- electricity rubrics print on five decimals so the Hours and Days
//-- tables can back-calculate the tariff the period was valued with
//-- (amount ÷ kWh) on four decimals from full stored precision, and nc on
//-- the four decimals its Netw. column reads.
//--
//-- Backwards-compatible additions per period: the all-in amount (allin:
//-- Import − Export + Gas + the grid/fixed line — the auxiliary charge
//-- accrual under a contract, the legacy nc without one), the derived
//-- rates (ei: the effective import rate, airate: the all-in electricity
//-- rate, gaseff: the effective gas price — each null where its quantity
//-- is zero), and the quality metadata from the auxiliary layer (cov: the
//-- coverage seconds of the period, est: the estimated flag, cur: the
//-- currency). Older clients ignore the new keys.
static void appendPeriodGraphFrame(stringBuilder* sb, loggerMeterRing_t ring, const char* typeName)
{
  PeriodGraphCollect* collect = webAllocateZeroed(1u, sizeof *collect);

  if (collect == NULL)
  {
    sbAppendFmt(sb, "{\"type\":\"%s\",\"ring\":\"%s\",\"records\":[],\"available\":false}",
                typeName, loggerStoreRingName(ring));
    return;
  }

  esp_err_t walked = loggerStoreListRecords(ring, collectPeriodGraphRecord, collect);

  sbAppendFmt(sb, "{\"type\":\"%s\",\"ring\":\"%s\",\"records\":[", typeName,
              loggerStoreRingName(ring));

  uint32_t emitted = 0u;

  //-- Oldest first: the walk filled the arrays newest first, so the array
  //-- is walked backwards and the oldest entry (with no predecessor to
  //-- subtract) is skipped.
  for (uint32_t index = collect->collected; index > 1u;)
  {
    index--;

    //-- Only subtract when the two records name directly consecutive
    //-- periods: a retained gap (imported history ending in the past,
    //-- periods aged out of the ring) would credit the whole gap to one bar.
    if (nextPeriodKey(ring, collect->keys[index]) != collect->keys[index - 1u])
    {
      continue;
    }

    const loggerMeterRecord* newer = &collect->records[index - 1u];
    const loggerMeterRecord* older = &collect->records[index];

    float usedKwh = usageDelta(newer->energyDeliveredTariff1Kwh + newer->energyDeliveredTariff2Kwh,
                               older->energyDeliveredTariff1Kwh + older->energyDeliveredTariff2Kwh);
    float returnedKwh =
        usageDelta(newer->energyReturnedTariff1Kwh + newer->energyReturnedTariff2Kwh,
                   older->energyReturnedTariff1Kwh + older->energyReturnedTariff2Kwh);
    float gasM3 = usageDelta(newer->gasDeliveredM3, older->gasDeliveredM3);

    sbAppendFmt(sb,
                "%s{\"key\":%" PRIu64 ",\"used\":%.3f,\"returned\":%.3f,\"gas\":%.3f"
                ",\"ti\":%.5f,\"te\":%.5f,\"tG\":%.2f,\"nc\":%.4f",
                (emitted > 0u) ? "," : "", collect->keys[index - 1u], usedKwh, returnedKwh, gasM3,
                newer->tariffAmountImportEuro, newer->tariffAmountExportEuro,
                newer->tariffAmountGasEuro, newer->networkCostsEuro);

    //-- The auxiliary record of the period (when the layer holds one): the
    //-- coverage, the price flags and the currency.
    loggerPricingAuxRecord aux;
    bool haveAux = loggerTariffsPricingGetAux(ring, collect->keys[index - 1u], &aux);

    //-- The stored nc is the only fixed-cost amount.
    double allInEuro = (double)newer->tariffAmountImportEuro -
                       (double)newer->tariffAmountExportEuro + (double)newer->tariffAmountGasEuro +
                       (double)newer->networkCostsEuro;

    //-- The all-in amount and the derived rates: the effective import rate
    //-- (Import ÷ gross import kWh) and the all-in electricity rate (the
    //-- all-in amount ÷ gross import kWh), both null at zero import; the
    //-- effective gas price (Gas ÷ m³) at positive gas use. The all-in
    //-- total is Import − Export + Gas + fixed costs.
    sbAppendFmt(sb, ",\"allin\":%.5f", allInEuro);

    if (usedKwh > 0.0f)
    {
      sbAppendFmt(sb, ",\"ei\":%.5f", (double)newer->tariffAmountImportEuro / (double)usedKwh);
      sbAppendFmt(sb, ",\"airate\":%.5f", allInEuro / (double)usedKwh);
    }
    else
    {
      sbAppend(sb, ",\"ei\":null,\"airate\":null");
    }

    if (gasM3 > 0.0f)
    {
      sbAppendFmt(sb, ",\"gaseff\":%.5f", (double)newer->tariffAmountGasEuro / (double)gasM3);
    }
    else
    {
      sbAppend(sb, ",\"gaseff\":null");
    }

    //-- A row with use but no amount and no record of its pricing was never
    //-- priced: marked for display, the stored zeros stay.
    if (!haveAux && ((usedKwh > 0.0f) || (returnedKwh > 0.0f) || (gasM3 > 0.0f)) &&
        (newer->tariffAmountImportEuro == 0.0f) && (newer->tariffAmountExportEuro == 0.0f) &&
        (newer->tariffAmountGasEuro == 0.0f))
    {
      sbAppend(sb, ",\"unpriced\":true");
    }

    if (haveAux)
    {
      sbAppendFmt(sb, ",\"cov\":%" PRIu32 ",\"est\":%s", aux.coveredSec,
                  (aux.flags & 1u) ? "true" : "false");
      sbAppendFmt(sb, ",\"unpriced\":%s,\"dyn\":%s",
                  ((aux.flags & LOGGER_PRICING_AUX_UNPRICED) != 0u) ? "true" : "false",
                  ((aux.flags & LOGGER_PRICING_AUX_DYNAMIC) != 0u) ? "true" : "false");

      if (aux.currency[0] != '\0')
      {
        sbAppendFmt(sb, ",\"cur\":\"%s\"", aux.currency);
      }
    }

    sbAppend(sb, "}");
    emitted++;
  }

  sbAppend(sb, "],\"available\":");
  sbAppendFmt(sb, "%s}", (walked == ESP_OK) ? "true" : "false");

  free(collect);
}

//-- Period graph frames of the SPA: cmd=graph&ring=<hours|days|months>
//-- answers under type "graph" with the ring echoed.
static void appendPeriodGraphJson(stringBuilder* sb, loggerMeterRing_t ring)
{
  appendPeriodGraphFrame(sb, ring, "graph");
}

//-- Legacy spelling of the hours ring graph frame (cmd=hoursgraph on the
//-- WebSocket): the same frame as graph&ring=hours, answering under the
//-- original type name so existing clients keep working.
static void appendHoursGraphJson(stringBuilder* sb)
{
  appendPeriodGraphFrame(sb, LOGGER_RING_HOURS, "hoursgraph");
}

//-- Actual Graph frame: the five-minute energy windows of the Actual view
//-- (issue #74) kept by the receiver. Each record carries the window's
//-- "HH:MM:SS" start time, the per-phase delivered and returned energy in
//-- Wh and the held gas m³/h average, oldest window first; the window in
//-- progress follows as the last record with "open":true, so the right-most
//-- bar grows with every accepted telegram. The frame echoes the window
//-- length in seconds and the ring's slot count as "capacity" so the SPA
//-- plots on the matching pitch: the graph fills from the right and scrolls
//-- left once the ring is full. The window array is heap-allocated: this
//-- runs on the small wsPush and httpd task stacks too, where the windows
//-- do not fit. Out of memory sends an empty table.
static void appendActualGraphJson(stringBuilder* sb)
{
  sbAppend(sb, "{\"type\":\"actualgraph\",\"windowSeconds\":");
  sbAppendFmt(sb, "%u,\"records\":[", (unsigned)LOGGER_ACTUAL_WINDOW_SECONDS);

  uint16_t count = 0u;
  uint16_t capacity = LOGGER_ACTUAL_WINDOW_CAPACITY;
  loggerActualWindow* windows = webAllocate(sizeof *windows * (uint16_t)(capacity + 1u));

  if (windows != NULL)
  {
    count = loggerReceiverGetActualWindows(windows, (uint16_t)(capacity + 1u), true);

    for (uint16_t index = 0u; index < count; index++)
    {
      sbAppend(sb, (index > 0u) ? "," : "");
      sbAppend(sb, "{\"time\":");
      sbAppendJsonString(sb, windows[index].timeText);
      sbAppendFmt(sb, ",\"used\":[%.1f,%.1f,%.1f],\"returned\":[%.1f,%.1f,%.1f],\"gas\":%.3f%s}",
                  (double)windows[index].usedWh[0], (double)windows[index].usedWh[1],
                  (double)windows[index].usedWh[2], (double)windows[index].returnedWh[0],
                  (double)windows[index].returnedWh[1], (double)windows[index].returnedWh[2],
                  (double)windows[index].gasM3h, windows[index].open ? ",\"open\":true" : "");
    }

    free(windows);
  }

  sbAppend(sb, "],\"capacity\":");
  sbAppendFmt(sb, "%" PRIu16 ",\"available\":", capacity);
  sbAppendFmt(sb, "%s}", (count > 0u) ? "true" : "false");
}

//-- Callback of appendTelegramDetailJson: renders one retained record in
//-- place while the receive-side lock is held. Memory only: no network and
//-- no blocking, as required by the inspect contract.
static bool buildDetailFromRecord(const loggerTelegramRecord* record, void* userData)
{
  stringBuilder* sb = (stringBuilder*)userData;

  sbAppend(sb, "{\"type\":\"telegram\",\"meta\":");
  appendMetaJson(sb, &record->meta);
  sbAppend(sb, ",\"fields\":[");

  for (uint16_t index = 0u; index < record->meta.fieldCount; index++)
  {
    const loggerFieldSnapshot* field = &record->fields[index];

    sbAppendFmt(sb, "%s{\"obis\":", (index > 0u) ? "," : "");
    sbAppendJsonString(sb, field->obis);
    sbAppend(sb, ",\"name\":");
    sbAppendJsonString(sb, field->name);
    sbAppend(sb, ",\"value\":");
    sbAppendJsonString(sb, field->value);
    sbAppend(sb, ",\"unit\":");
    sbAppendJsonString(sb, field->unit);
    sbAppend(sb, ",\"timestamp\":");
    sbAppendJsonString(sb, field->timestamp);
    sbAppendFmt(sb, ",\"hasTimestamp\":%s", field->hasTimestamp ? "true" : "false");
    sbAppendFmt(sb, ",\"valueIsText\":%s", field->valueIsText ? "true" : "false");
    sbAppendFmt(sb, ",\"protocolInvalid\":%s", field->protocolInvalid ? "true" : "false");
    sbAppendFmt(sb, ",\"mbusChannel\":%u}", (unsigned)field->mbusChannel);
  }

  sbAppend(sb, "]}");
  return true;
}

//-- Builds the decoded detail JSON of one retained record. False when the
//-- sequence aged out; the caller reports that to the client. The JSON is
//-- rendered straight from the retained slot: copying the 23 KB record to
//-- the heap next to the JSON buffer exhausted the free heap on this build
//-- and made every detail request fail over as "aged out".
static bool appendTelegramDetailJson(stringBuilder* sb, uint32_t sequence)
{
  return loggerReceiverInspectRecord(sequence, buildDetailFromRecord, sb);
}

//-- --------------------------------------------------------------------------
//-- SPA asset handlers
//-- --------------------------------------------------------------------------

static esp_err_t handleRoot(httpd_req_t* req)
{
  return sendAsset(req, indexHtmlStart, indexHtmlEnd, "text/html; charset=utf-8");
}

static esp_err_t handleAppJs(httpd_req_t* req)
{
  return sendAsset(req, appJsStart, appJsEnd, "application/javascript; charset=utf-8");
}

static esp_err_t handleStyleCss(httpd_req_t* req)
{
  return sendAsset(req, styleCssStart, styleCssEnd, "text/css; charset=utf-8");
}

static esp_err_t handleFavicon(httpd_req_t* req)
{
  httpd_resp_set_status(req, "204 No Content");
  return httpd_resp_send(req, NULL, 0);
}

//-- --------------------------------------------------------------------------
//-- API handlers
//-- --------------------------------------------------------------------------

//-- Builds and serves the deviceConfig.ini download of the GET ?ini option:
//-- the complete stored configuration as the plain ascii ini of the telnet
//-- export, without the mqtt password (the HTTP rule: no settings frame
//-- carries it). An import of the downloaded file keeps the stored
//-- password, like the SPA's omitted-field rule.
static esp_err_t sendConfigIniDownload(httpd_req_t* req)
{
  char* ini = webAllocate(WEB_CONFIG_INI_BYTES);

  if (ini == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  uint32_t fields = 0u;
  esp_err_t result = loggerSettingsExportToBuffer(ini, WEB_CONFIG_INI_BYTES, false, &fields);

  if (result == ESP_ERR_NOT_FOUND)
  {
    free(ini);
    return sendError(req, 404, "no valid stored settings to export");
  }

  if (result != ESP_OK)
  {
    free(ini);
    return sendError(req, 500, "the settings ini could not be built");
  }

  httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"deviceConfig.ini\"");
  httpd_resp_set_type(req, "text/plain; charset=utf-8");

  LOGGER_LOGI(tag, "v3 config served %" PRIu32 " setting(s) as the deviceConfig.ini download",
              fields);

  esp_err_t sent = httpd_resp_send(req, ini, HTTPD_RESP_USE_STRLEN);
  free(ini);
  return sent;
}

static esp_err_t handleConfigGet(httpd_req_t* req)
{
  //-- The optional ?ini option serves the stored configuration as the
  //-- deviceConfig.ini download; without it the endpoint answers the
  //-- settings JSON as before.
  const char* query = strchr(req->uri, '?');

  if ((query != NULL) && queryHasFlag(query + 1, "ini"))
  {
    return sendConfigIniDownload(req);
  }

  char* buffer = webAllocate(WEB_CONFIG_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_CONFIG_JSON_BYTES);
  appendConfigJson(&sb);

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "config json overflow");
  }

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

//-- Reads the complete request body into the buffer (defined with the
//-- contract handlers below): the settings POST needs it because an ini body
//-- outgrows the form buffer's single-read pattern.
static bool readBodyWhole(httpd_req_t* req, char* buffer, size_t bufferSize);

static esp_err_t handleConfigSave(httpd_req_t* req)
{
  //-- The body carries either the SPA's form-urlencoded save or a whole
  //-- deviceConfig.ini file (the GET ?ini export, or the telnet "settings
  //-- save" file): both land in one heap buffer and the payload's first
  //-- non-blank character decides which path runs — an ini file is parsed
  //-- into the stored configuration and applied at once, anything else is
  //-- the current form implementation.
  char* body = webAllocate(WEB_CONFIG_BODY_MAX);

  if (body == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  if (!readBodyWhole(req, body, WEB_CONFIG_BODY_MAX))
  {
    free(body);
    return sendError(req, 400, "cannot read body");
  }

  char settingsError[96];
  const char* failure = bodyLooksLikeIni(body)
                            ? applySettingsFromIni(body, settingsError, sizeof settingsError)
                            : applySettingsFromForm(body, settingsError, sizeof settingsError);

  free(body);

  if (failure != NULL)
  {
    loggerControlConsoleEvent(LOGGER_VERBOSE_EVENTS, LOGGER_CONSOLE_ERROR,
                              "api: settings update via the web page refused - %s", failure);
    return sendError(req, 400, failure);
  }

  //-- An update through the API is exactly the event the verbose console
  //-- asks for (the values themselves are not printed, and esp_http_server
  //-- hands no peer address to a plain handler so the client is not named).
  loggerControlConsoleEvent(LOGGER_VERBOSE_EVENTS, LOGGER_CONSOLE_EVENT,
                            "api: settings updated via the web page");

  return sendJson(req, "{\"ok\":true}");
}

//-- Serves the exact accepted bytes of one retained record as plain text
//-- (original line endings and trailer preserved, so nothing can be
//-- interpreted as HTML). Used by the v3 raw endpoint; an aged-out sequence
//-- answers like the console reports it.
static esp_err_t serveTelegramRawBytes(httpd_req_t* req, uint32_t sequence)
{
  loggerTelegramRecord* record = webAllocate(sizeof *record);

  if (record == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  if (!loggerReceiverGetRecord(sequence, record))
  {
    free(record);

    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req, "aged out", HTTPD_RESP_USE_STRLEN);
  }

  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  esp_err_t result =
      httpd_resp_send(req, (const char*)record->rawBytes, (int)record->meta.rawLength);
  free(record);
  return result;
}

//-- Serves the decoded detail JSON of one retained record (the same frame
//-- the cmd=telegram answer sends). Used by the v3 telegram endpoint.
static esp_err_t serveTelegramDetailJson(httpd_req_t* req, uint32_t sequence)
{
  char* json = webAllocate(WEB_DETAIL_JSON_BYTES);

  if (json == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, json, WEB_DETAIL_JSON_BYTES);

  if (!appendTelegramDetailJson(&sb, sequence))
  {
    free(json);
    return sendError(req, 404, "aged out");
  }

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "detail json overflow for sequence %" PRIu32, sequence);
  }

  esp_err_t result = sendJson(req, json);
  free(json);
  return result;
}

static esp_err_t handlePowerGet(httpd_req_t* req)
{
  //-- The frame plus its 90-sample history is sized for the heap: the httpd
  //-- task stack stays free of the large buffer, as on the other JSON paths.
  char* buffer = webAllocate(WEB_POWER_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_POWER_JSON_BYTES);
  appendPowerJson(&sb);

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "power json overflow");
  }

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

static esp_err_t handleRingFileGet(httpd_req_t* req)
{
  //-- The ring table of one meter ring file for diagnostics: the same frame
  //-- the cmd=ringfile answer sends. The optional ?ring= query selects the
  //-- ring (hours by default).
  loggerMeterRing_t ring = LOGGER_RING_HOURS;
  const char* query = strchr(req->uri, '?');

  if ((query != NULL) && !ringFromParameters(query + 1, &ring))
  {
    return sendError(req, 400, "unknown ring");
  }

  char* buffer = webAllocate(WEB_RINGFILE_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_RINGFILE_JSON_BYTES);
  appendRingFileJson(&sb, ring);

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "ring file json overflow");
  }

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

//-- Read-only event log endpoint used by the SPA's Events view. The browser
//-- never supplies a path or writes events.rfs; the component opens its own
//-- read-only handle and returns the retained records oldest first.
static esp_err_t handleEventsGet(httpd_req_t* req)
{
  char* buffer = webAllocate(WEB_EVENTS_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_EVENTS_JSON_BYTES);
  appendEventsJson(&sb);

  if (sb.overflow)
  {
    free(buffer);
    return sendError(req, 500, "event log json overflow");
  }

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

//-- The stored crash dump as ESP-IDF wrote it, for `idf.py coredump-info`.
//-- It holds RAM, so it can contain credentials: the port belongs on a
//-- trusted local network, like the OTA listener and the SMB share.
static esp_err_t handleApiV3CoredumpGet(httpd_req_t* req)
{
  loggerCoredumpInfo info;
  loggerCoredumpGetInfo(&info);

  if (!info.present)
  {
    return sendError(req, 404,
                     info.partitionPresent ? "no core dump stored" : "no coredump partition");
  }

  char* chunk = webAllocate(WEB_COREDUMP_CHUNK_BYTES);

  if (chunk == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  httpd_resp_set_type(req, "application/octet-stream");
  httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"coredump.bin\"");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  esp_err_t result = ESP_OK;

  for (uint32_t offset = 0u; (result == ESP_OK) && (offset < info.sizeBytes);)
  {
    uint32_t length = info.sizeBytes - offset;

    if (length > WEB_COREDUMP_CHUNK_BYTES)
    {
      length = WEB_COREDUMP_CHUNK_BYTES;
    }

    result = loggerCoredumpRead(offset, chunk, length);

    if (result == ESP_OK)
    {
      result = httpd_resp_send_chunk(req, chunk, (ssize_t)length);
    }

    offset += length;
  }

  free(chunk);

  //-- A failed transfer must not be terminated as if it were complete.
  return (result == ESP_OK) ? httpd_resp_send_chunk(req, NULL, 0) : result;
}

//-- ------------------------------------------------------------------------
//-- v3 API: RFS history editor (the SPA's Edit view)
//--
//-- The bounded typed SPA API over the store's editor transaction: the GET
//-- answers one ring's snapshot (every populated logical record in ring
//-- order newest first — the staged newest record included — each with its
//-- content pin, locked/open flag and calendar key repair preview), the
//-- POST applies one Save (ring selector, snapshot pins and the per-row
//-- consumption and amount edits) as a single transaction. The browser
//-- never writes an RFS file nor supplies a filesystem path: it names a
//-- ring by selector and rows by snapshot position, and the store validates
//-- every value, key and pin itself. Like the settings POST this is the
//-- management channel of the single operator's own browser page, served
//-- from the same origin by this server.
//-- ------------------------------------------------------------------------

static void appendRingEditRecordJson(stringBuilder* sb, uint32_t index,
                                     const loggerStoreEditorRecord* row, bool first)
{
  sbAppendFmt(sb,
              "%s{\"index\":%" PRIu32 ",\"key\":%" PRIu64 ",\"checksum\":%" PRIu32
              ",\"staged\":%s,\"locked\":%s,\"keyOk\":%s,\"keyRepair\":%s,\"expectedKey\":%" PRIu64,
              first ? "" : ",", index, row->key, row->checksum, row->staged ? "true" : "false",
              row->locked ? "true" : "false", row->keyOk ? "true" : "false",
              row->keyRepair ? "true" : "false", row->expectedKey);
  sbAppend(sb, ",\"keyProblem\":");
  sbAppendJsonString(sb, row->keyProblem);
  sbAppendFmt(sb, ",\"readings\":[%.3f,%.3f,%.3f,%.3f,%.3f]", row->record.energyDeliveredTariff1Kwh,
              row->record.energyDeliveredTariff2Kwh, row->record.energyReturnedTariff1Kwh,
              row->record.energyReturnedTariff2Kwh, row->record.gasDeliveredM3);
  sbAppendFmt(sb, ",\"amounts\":[%.2f,%.2f,%.2f]", row->record.tariffAmountImportEuro,
              row->record.tariffAmountExportEuro, row->record.tariffAmountGasEuro);
  sbAppendFmt(sb, ",\"network\":%.2f}", row->record.networkCostsEuro);
}

static void appendRingEditSnapshotJson(stringBuilder* sb, loggerMeterRing_t ring, bool* outOk)
{
  loggerStoreEditorMeta meta;
  memset(&meta, 0, sizeof meta);

  loggerStoreEditorRecord* rows =
      webAllocate(sizeof(loggerStoreEditorRecord) * LOGGER_STORE_EDITOR_MAX_EDITS);

  if (rows == NULL)
  {
    *outOk = false;
    return;
  }

  uint32_t count = 0u;
  esp_err_t walked =
      loggerStoreEditorSnapshot(ring, &meta, rows, LOGGER_STORE_EDITOR_MAX_EDITS, &count);

  sbAppendFmt(sb,
              "{\"ok\":%s,\"type\":\"ringedit\",\"ring\":", (walked == ESP_OK) ? "true" : "false");
  sbAppendJsonString(sb, loggerStoreRingName(ring));
  sbAppendFmt(sb, ",\"capacity\":%" PRIu32 ",\"count\":%" PRIu32, meta.capacity, meta.count);
  sbAppendFmt(sb, ",\"storeRunning\":%s,\"clockSynced\":%s,\"anchorOk\":%s",
              meta.storeRunning ? "true" : "false", meta.clockSynced ? "true" : "false",
              meta.anchorOk ? "true" : "false");
  sbAppendFmt(sb, ",\"openPeriodKey\":%" PRIu64, meta.openPeriodKey);
  sbAppend(sb, ",\"anchorProblem\":");
  sbAppendJsonString(sb, meta.anchorProblem);
  sbAppend(sb, ",\"records\":[");

  for (uint32_t index = 0u; index < count; index++)
  {
    appendRingEditRecordJson(sb, index, &rows[index], (index == 0u));
  }

  sbAppend(sb, "]}");
  free(rows);
  *outOk = (walked == ESP_OK);
}

static esp_err_t handleRingEditGet(httpd_req_t* req)
{
  loggerMeterRing_t ring = LOGGER_RING_HOURS;
  const char* query = strchr(req->uri, '?');

  if ((query != NULL) && !ringFromParameters(query + 1, &ring))
  {
    return sendError(req, 400, "unknown ring");
  }

  char* buffer = webAllocate(WEB_RINGEDIT_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_RINGEDIT_JSON_BYTES);
  bool ok = false;
  appendRingEditSnapshotJson(&sb, ring, &ok);

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "ring editor snapshot json overflow");
  }

  esp_err_t result =
      ok ? sendJson(req, buffer) : sendError(req, 503, "the meter store is not running");
  free(buffer);
  return result;
}

static esp_err_t sendRingEditError(httpd_req_t* req, esp_err_t outcome, const char* reason)
{
  const char* status = "400 Bad Request";

  if (outcome == ESP_ERR_INVALID_STATE)
  {
    //-- Stale snapshot, conflict or a busy store: the client reloads.
    status = "409 Conflict";
  }
  else if ((outcome == ESP_ERR_NO_MEM) || (outcome == ESP_ERR_TIMEOUT) || (outcome == ESP_FAIL) ||
           (outcome >= WEB_RINGEDIT_IO_BASE))
  {
    status = "500 Internal Server Error";
  }

  char buffer[320];
  stringBuilder sb;
  sbInit(&sb, buffer, sizeof buffer);
  sbAppend(&sb, "{\"ok\":false,\"error\":");
  sbAppendJsonString(&sb, (reason != NULL) ? reason : "the save was refused");
  sbAppend(&sb, "}");

  httpd_resp_set_status(req, status);
  return sendJson(req, buffer);
}

//-- Reads one optional named number out of a JSON object: true when the
//-- member is present and numeric (value filled), false when absent or not
//-- a number (the caller refuses non-numeric junk explicitly).
static bool ringEditReadNumber(const cJSON* object, const char* name, float* outValue)
{
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, name);

  if ((item == NULL) || !cJSON_IsNumber(item))
  {
    return false;
  }

  *outValue = (float)item->valuedouble;
  return true;
}

static esp_err_t handleRingEditPostBounded(httpd_req_t* req, size_t bodyLimit)
{
  int contentLength = req->content_len;

  if (contentLength <= 0)
  {
    return sendError(req, 400, "missing JSON body");
  }

  if ((size_t)contentLength > bodyLimit)
  {
    return sendError(req, 400, "the request exceeds the editor bound");
  }

  char* body = webAllocate((size_t)contentLength + 1u);

  if (body == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  if (!recvBodyWhole(req, body, (size_t)contentLength))
  {
    free(body);
    return sendError(req, 400, "cannot read body");
  }

  body[contentLength] = '\0';

  char jsonReason[160] = "";

  if (!loggerJsonGuardValidate(body, (size_t)contentLength, jsonReason, sizeof jsonReason))
  {
    free(body);
    return sendError(req, 400, jsonReason);
  }

  cJSON* root = cJSON_Parse(body);

  if (root == NULL)
  {
    free(body);
    return sendError(req, 400, "malformed JSON body");
  }

  //-- A complete ringfile document is an import, not a pinned editor save.
  //-- Keep the existing pinned-edit path for bodies without this type tag.
  const cJSON* documentType = cJSON_GetObjectItemCaseSensitive(root, "type");

  if (cJSON_IsString(documentType) && (strcmp(documentType->valuestring, "ringfile") == 0))
  {
    loggerMeterRing_t documentRing = LOGGER_RING_HOURS;
    const cJSON* documentRingItem = cJSON_GetObjectItemCaseSensitive(root, "ring");
    const char* query = strchr(req->uri, '?');
    loggerMeterRing_t queryRing = documentRing;

    if (!cJSON_IsString(documentRingItem) ||
        !loggerStoreRingFromName(documentRingItem->valuestring, &documentRing) ||
        ((query != NULL) &&
         (!ringFromParameters(query + 1, &queryRing) || (queryRing != documentRing))))
    {
      free(body);
      cJSON_Delete(root);
      return sendError(req, 400, "the ringfile document needs a valid ring matching ?ring=");
    }

    loggerStoreImportResult importResult;
    memset(&importResult, 0, sizeof importResult);
    const esp_err_t importOutcome = loggerStorePopulateRingJsonText(
        documentRing, body, (size_t)contentLength, LOGGER_POPULATE_OVERWRITE, &importResult);
    free(body);
    cJSON_Delete(root);

    if (importOutcome != ESP_OK)
    {
      const char* reason = (importResult.firstError[0] != '\0') ? importResult.firstError
                                                                : "the ringfile import was refused";
      LOGGER_LOGW(tag, "ringfile JSON import refused (%s ring): %s",
                  loggerStoreRingName(documentRing), reason);
      return sendRingEditError(req, importOutcome, reason);
    }

    char reply[160];
    snprintf(reply, sizeof reply,
             "{\"ok\":true,\"type\":\"ringfile\",\"ring\":\"%s\",\"records\":%" PRIu32 "}",
             loggerStoreRingName(documentRing), importResult.rowsRead);
    return sendJson(req, reply);
  }

  if ((size_t)contentLength > WEB_RINGEDIT_BODY_MAX)
  {
    free(body);
    cJSON_Delete(root);
    return sendError(req, 400, "the request exceeds the editor bound");
  }

  free(body);

  esp_err_t refusal = ESP_OK;
  const char* reason = "the request was refused";
  loggerMeterRing_t ring = LOGGER_RING_HOURS;
  loggerStoreRowEdit* edits = NULL;
  uint32_t editCount = 0u;
  int requestSize = -1;
  uint32_t snapshotCount = 0u;
  uint64_t snapshotNewestKey = 0u;
  char storeReason[224] = "";

  const cJSON* ringItem = cJSON_GetObjectItemCaseSensitive(root, "ring");
  const cJSON* countItem = cJSON_GetObjectItemCaseSensitive(root, "count");
  const cJSON* newestItem = cJSON_GetObjectItemCaseSensitive(root, "newestKey");
  const cJSON* records = cJSON_GetObjectItemCaseSensitive(root, "records");

  //-- Optional confirmation of descent issues: set by the page's second
  //-- [Are you sure?] press, it lets the store accept a candidate whose
  //-- readings are not strictly descending (everything else is still
  //-- checked). Absent or any non-true JSON value means no confirmation.
  const bool force = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "force"));

  if (!cJSON_IsString(ringItem) || !loggerStoreRingFromName(ringItem->valuestring, &ring))
  {
    refusal = ESP_ERR_INVALID_ARG;
    reason = "unknown ring";
  }
  else if (!cJSON_IsNumber(countItem) || !cJSON_IsNumber(newestItem) || !cJSON_IsArray(records))
  {
    refusal = ESP_ERR_INVALID_ARG;
    reason = "the request needs ring, count, newestKey and a records array";
  }
  else if ((countItem->valuedouble < 0.0) || (newestItem->valuedouble < 0.0))
  {
    refusal = ESP_ERR_INVALID_ARG;
    reason = "count and newestKey must be positive";
  }
  else
  {
    snapshotCount = (uint32_t)countItem->valuedouble;
    snapshotNewestKey = (uint64_t)newestItem->valuedouble;
    const int size = cJSON_GetArraySize(records);

    if ((size < 0) || ((uint32_t)size > LOGGER_STORE_EDITOR_MAX_EDITS))
    {
      refusal = ESP_ERR_INVALID_ARG;
      reason = "the request is oversized";
    }
    else
    {
      requestSize = size;
    }
  }

  static const char* const consumptionNames[LOGGER_STORE_EDITOR_CHANNELS] = {"edT1", "edT2", "erT1",
                                                                             "erT2", "gas"};
  static const char* const amountNames[LOGGER_STORE_EDITOR_AMOUNTS] = {"ti", "te", "tg"};

  if (refusal == ESP_OK)
  {
    edits = webAllocateZeroed((size_t)(requestSize > 0 ? requestSize : 1), sizeof *edits);

    if (edits == NULL)
    {
      refusal = ESP_ERR_NO_MEM;
      reason = "out of memory";
    }
  }

  if (refusal == ESP_OK)
  {
    const cJSON* row = NULL;
    uint32_t index = 0u;

    cJSON_ArrayForEach(row, records)
    {
      loggerStoreRowEdit* edit = &edits[index];
      memset(edit, 0, sizeof *edit);

      const cJSON* indexItem = cJSON_GetObjectItemCaseSensitive(row, "index");
      const cJSON* pinItem = cJSON_GetObjectItemCaseSensitive(row, "checksum");

      if (!cJSON_IsNumber(indexItem) || !cJSON_IsNumber(pinItem) ||
          (indexItem->valuedouble < 0.0) || (pinItem->valuedouble < 0.0))
      {
        refusal = ESP_ERR_INVALID_ARG;
        reason = "every record needs a positive index and checksum";
        break;
      }

      edit->index = (uint32_t)indexItem->valuedouble;
      edit->checksum = (uint32_t)pinItem->valuedouble;

      const cJSON* consumption = cJSON_GetObjectItemCaseSensitive(row, "consumption");

      if ((consumption != NULL) && !cJSON_IsObject(consumption))
      {
        refusal = ESP_ERR_INVALID_ARG;
        reason = "consumption must be an object";
        break;
      }

      for (uint32_t channel = 0u; (consumption != NULL) && (channel < LOGGER_STORE_EDITOR_CHANNELS);
           channel++)
      {
        float value = 0.0f;

        if (ringEditReadNumber(consumption, consumptionNames[channel], &value))
        {
          edit->hasConsumption[channel] = true;
          edit->consumption[channel] = value;
        }
        else if (cJSON_GetObjectItemCaseSensitive(consumption, consumptionNames[channel]) != NULL)
        {
          refusal = ESP_ERR_INVALID_ARG;
          reason = "a consumption value is not a number";
          break;
        }
      }

      if (refusal != ESP_OK)
      {
        break;
      }

      const cJSON* amounts = cJSON_GetObjectItemCaseSensitive(row, "amounts");

      if ((amounts != NULL) && !cJSON_IsObject(amounts))
      {
        refusal = ESP_ERR_INVALID_ARG;
        reason = "amounts must be an object";
        break;
      }

      for (uint32_t amount = 0u; (amounts != NULL) && (amount < LOGGER_STORE_EDITOR_AMOUNTS);
           amount++)
      {
        float value = 0.0f;

        if (ringEditReadNumber(amounts, amountNames[amount], &value))
        {
          edit->hasAmount[amount] = true;
          edit->amount[amount] = value;
        }
        else if (cJSON_GetObjectItemCaseSensitive(amounts, amountNames[amount]) != NULL)
        {
          refusal = ESP_ERR_INVALID_ARG;
          reason = "an amount value is not a number";
          break;
        }
      }

      bool hasAny = false;

      for (uint32_t channel = 0u; channel < LOGGER_STORE_EDITOR_CHANNELS; channel++)
      {
        hasAny = hasAny || edit->hasConsumption[channel];
      }

      for (uint32_t amount = 0u; amount < LOGGER_STORE_EDITOR_AMOUNTS; amount++)
      {
        hasAny = hasAny || edit->hasAmount[amount];
      }

      if ((refusal == ESP_OK) && !hasAny)
      {
        refusal = ESP_ERR_INVALID_ARG;
        reason = "a record without any edit field is not a save";
        break;
      }

      if (refusal != ESP_OK)
      {
        break;
      }

      index++;
      editCount++;
    }
  }

  if (refusal == ESP_OK)
  {
    refusal = loggerStoreApplyRingEdits(ring, edits, editCount, snapshotCount, snapshotNewestKey,
                                        force, storeReason, sizeof storeReason);

    if (refusal == ESP_OK)
    {
      //-- A saved history edit is exactly the event the verbose console
      //-- asks for (the values themselves stay out of the log line).
      loggerControlConsoleEvent(LOGGER_VERBOSE_EVENTS, LOGGER_CONSOLE_EVENT,
                                "store: ring editor saved the %s ring via the web page",
                                loggerStoreRingName(ring));
    }
    else
    {
      reason = (storeReason[0] != '\0') ? storeReason : "the save was refused";
    }
  }

  cJSON_Delete(root);
  free(edits);

  if (refusal != ESP_OK)
  {
    LOGGER_LOGW(tag, "ring editor save refused (%s ring): %s", loggerStoreRingName(ring), reason);
    return sendRingEditError(req, refusal, reason);
  }

  return sendJson(req, "{\"ok\":true}");
}

static esp_err_t handleRingEditPost(httpd_req_t* req)
{
  return handleRingEditPostBounded(req, WEB_RINGEDIT_BODY_MAX);
}

//-- ------------------------------------------------------------------------
//-- v3 API: ring file upload (the complete-file replacement, issue #93)
//-- ------------------------------------------------------------------------

//-- A complete JSON ringfile document is imported as a full ring through the
//-- JSON populate path (overwrite). Any other JSON body applies the pinned
//-- consumption/amount edits exposed by the ring-file GET, using the same store
//-- transaction as the editor POST. A binary body instead replaces one ring
//-- file with an uploaded complete copy: the raw request body is the whole .rfs
//-- file as another device's
//-- volume carries it, and ?ring= names the ring file to replace. The store
//-- task validates raw bytes as a ring of the selected schema and publishes
//-- them as one transaction; the answer names the ring and its record count.
static esp_err_t handleRingUploadPost(httpd_req_t* req)
{
  int contentLength = req->content_len;

  if (contentLength <= 0)
  {
    return sendError(req, 400, "missing file body");
  }

  //-- A JSON body is the ring-file snapshot/edit form of the same API. Keep
  //-- the raw .rfs path for binary uploads, but let clients use the consumption
  //-- fields and row pins exposed by GET /api/v3/ringfile without another
  //-- endpoint or a filesystem path.
  char contentType[128];
  contentType[0] = '\0';
  const bool jsonBody = (httpd_req_get_hdr_value_str(req, "Content-Type", contentType,
                                                     sizeof contentType) == ESP_OK) &&
                        (strstr(contentType, "application/json") != NULL);

  if (jsonBody)
  {
    return handleRingEditPostBounded(req, WEB_RINGFILE_BODY_MAX);
  }

  if (contentLength > WEB_RINGUPLOAD_BODY_MAX)
  {
    return sendError(req, 400, "the upload exceeds the bound");
  }

  loggerMeterRing_t ring = LOGGER_RING_HOURS;
  const char* query = strchr(req->uri, '?');

  if ((query == NULL) || !ringFromParameters(query + 1, &ring))
  {
    return sendError(req, 400, "the upload needs ?ring=<hours|days|months>");
  }

  char* body = webAllocate((size_t)contentLength + 1u);

  if (body == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  if (!recvBodyWhole(req, body, (size_t)contentLength))
  {
    free(body);
    return sendError(req, 400, "cannot read body");
  }

  //-- The body is raw file bytes; the NUL only keeps string helpers away
  //-- from it — the store receives the length, never a string view.
  body[contentLength] = '\0';

  uint32_t records = 0u;
  char reason[224] = "";
  esp_err_t outcome =
      loggerStoreUploadRingFile(ring, body, (size_t)contentLength, &records, reason, sizeof reason);
  free(body);

  if (outcome != ESP_OK)
  {
    LOGGER_LOGW(tag, "ring file upload refused (%s ring): %s", loggerStoreRingName(ring), reason);
    return sendRingEditError(req, outcome, reason);
  }

  char reply[160];
  snprintf(reply, sizeof reply,
           "{\"ok\":true,\"type\":\"ringfile\",\"ring\":\"%s\",\"records\":%" PRIu32 "}",
           loggerStoreRingName(ring), records);

  return sendJson(req, reply);
}

static esp_err_t handleGraphGet(httpd_req_t* req)
{
  //-- The usage series of one ring for the Hours, Days and Months Graph
  //-- views for diagnostics: the same frame the cmd=graph answer sends. The
  //-- optional ?ring= query selects the ring (hours by default).
  loggerMeterRing_t ring = LOGGER_RING_HOURS;
  const char* query = strchr(req->uri, '?');

  if ((query != NULL) && !ringFromParameters(query + 1, &ring))
  {
    return sendError(req, 400, "unknown ring");
  }

  char* buffer = webAllocate(WEB_HOURSGRAPH_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_HOURSGRAPH_JSON_BYTES);
  appendPeriodGraphJson(&sb, ring);

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "period graph json overflow");
  }

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

static esp_err_t handleActualGraphGet(httpd_req_t* req)
{
  //-- The five-minute energy windows of the Actual Graph view for
  //-- diagnostics:
  //-- the same frame the cmd=actualgraph answer sends.
  char* buffer = webAllocate(WEB_ACTUALGRAPH_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_ACTUALGRAPH_JSON_BYTES);
  appendActualGraphJson(&sb);

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "actual graph json overflow");
    free(buffer);
    return sendError(req, 500, "actual graph json overflow");
  }

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

static esp_err_t handleViewReport(httpd_req_t* req)
{
  //-- Only "screen=<name>": keep the server task stack small (issue #144).
  char body[WEB_VIEW_BODY_MAX];

  if (readBody(req, body, sizeof body) < 0)
  {
    return sendError(req, 400, "cannot read body");
  }

  char screen[32];

  if (!formGet(body, "screen", screen, sizeof screen))
  {
    return sendError(req, 400, "missing screen");
  }

  //-- The viewed screen is navigation, not a serious event (issue #104):
  //-- the report is acknowledged but no longer reaches the panel log.
  (void)screen;
  return sendJson(req, "{\"ok\":true}");
}

//-- ------------------------------------------------------------------------
//-- v3 API: dynamic electricity tariffs
//-- ------------------------------------------------------------------------

//-- Room for the largest answer: the raw bound at the widest record
//-- framing (three optional prices plus timestamps) and the bucket bound at
//-- the widest bucket framing. The document is far too big for the internal
//-- heap, so the query buffer is asked of PSRAM (it lives in the same PSRAM
//-- as the tariff store itself).
#define WEB_TARIFF_QUERY_JSON_BYTES (384u * 1024u)

//-- A raw answer never lists more stored intervals than this: a caller
//-- wanting more must narrow the range.
#define WEB_TARIFF_RAW_JSON_MAX 2048u

//-- The bounded wait the [Restart] flow gives the store task for its commit
//-- (the same bound as the telnet restart): the rings must reach storage
//-- before the reboot tears the stack down.
#define WEB_RESTART_SYNC_TIMEOUT_MS 10000u

typedef struct
{
  stringBuilder* sb;
  bool first;
  uint32_t emitted;
  bool tooWide;
} TariffJsonEmit;

static bool tariffRawVisitor(const loggerTariffInterval* interval, void* userData)
{
  TariffJsonEmit* emit = (TariffJsonEmit*)userData;

  if (emit->emitted >= WEB_TARIFF_RAW_JSON_MAX)
  {
    emit->tooWide = true;
    return false;
  }

  char start[24];
  char end[24];
  loggerTariffsFormatUtc(interval->startEpochS, start, sizeof start);
  loggerTariffsFormatUtc(interval->endEpochS, end, sizeof end);

  sbAppend(emit->sb, emit->first ? "" : ",");
  emit->first = false;
  emit->emitted++;

  sbAppend(emit->sb, "{\"start\":");
  sbAppendJsonString(emit->sb, start);
  sbAppend(emit->sb, ",\"end\":");
  sbAppendJsonString(emit->sb, end);
  sbAppend(emit->sb, ",\"importPricePerKwh\":");

  if (interval->hasImport)
  {
    sbAppendFmt(emit->sb, "%.6f", (double)interval->importPricePerKwh);
  }
  else
  {
    sbAppend(emit->sb, "null");
  }

  sbAppend(emit->sb, ",\"exportPricePerKwh\":");

  if (interval->hasExport)
  {
    sbAppendFmt(emit->sb, "%.6f", (double)interval->exportPricePerKwh);
  }
  else
  {
    sbAppend(emit->sb, "null");
  }

  sbAppend(emit->sb, ",\"gasPricePerM3\":");

  if (interval->hasGas)
  {
    sbAppendFmt(emit->sb, "%.6f", (double)interval->gasPricePerM3);
  }
  else
  {
    sbAppend(emit->sb, "null");
  }

  sbAppend(emit->sb, "}");
  return true;
}

static bool tariffBucketVisitor(const loggerTariffBucket* bucket, void* userData)
{
  TariffJsonEmit* emit = (TariffJsonEmit*)userData;

  char start[24];
  char end[24];
  loggerTariffsFormatUtc(bucket->startUtcS, start, sizeof start);
  loggerTariffsFormatUtc(bucket->endUtcS, end, sizeof end);

  sbAppend(emit->sb, emit->first ? "" : ",");
  emit->first = false;
  emit->emitted++;

  sbAppend(emit->sb, "{\"start\":");
  sbAppendJsonString(emit->sb, start);
  sbAppend(emit->sb, ",\"end\":");
  sbAppendJsonString(emit->sb, end);
  sbAppend(emit->sb, ",\"localLabel\":");
  sbAppendJsonString(emit->sb, bucket->localLabel);
  sbAppend(emit->sb, ",\"importPricePerKwh\":");

  if (bucket->importCoveredSeconds > 0u)
  {
    sbAppendFmt(emit->sb, "%.6f", bucket->importPricePerKwh);
  }
  else
  {
    sbAppend(emit->sb, "null");
  }

  sbAppendFmt(emit->sb, ",\"importCoveredSeconds\":%" PRIu64, bucket->importCoveredSeconds);
  sbAppend(emit->sb, ",\"exportPricePerKwh\":");

  if (bucket->exportCoveredSeconds > 0u)
  {
    sbAppendFmt(emit->sb, "%.6f", bucket->exportPricePerKwh);
  }
  else
  {
    sbAppend(emit->sb, "null");
  }

  sbAppendFmt(emit->sb, ",\"exportCoveredSeconds\":%" PRIu64, bucket->exportCoveredSeconds);
  sbAppendFmt(emit->sb, ",\"totalSeconds\":%" PRIu64, bucket->totalSeconds);
  sbAppend(emit->sb, "}");
  return true;
}

//-- The effective prices of this moment with source, revision and coverage,
//-- from the same resolver the pricing engine uses.
static void appendEffectivePrices(stringBuilder* sb)
{
  static const char* const names[LOGGER_CONTRACT_CHANNEL_COUNT] = {"import", "export", "gas"};
  static const char* const sources[] = {"unavailable", "contract", "dynamic"};
  loggerContractPrices prices;
  bool fixedConfigured = false;

  if (!loggerTariffsPricingResolveNow(&prices, &fixedConfigured))
  {
    sbAppend(sb, ",\"effective\":null");
    return;
  }

  sbAppend(sb, ",\"effective\":{\"revision\":");
  sbAppendJsonString(sb, prices.revisionId);
  sbAppend(sb, ",\"currency\":");
  sbAppendJsonString(sb, prices.currency);
  sbAppendFmt(sb, ",\"fixedCostsConfigured\":%s", fixedConfigured ? "true" : "false");

  for (int channel = 0; channel < LOGGER_CONTRACT_CHANNEL_COUNT; channel++)
  {
    const loggerContractChannelPrice* price = &prices.channel[channel];

    //-- Index 0 is register T1, 1 is T2; gas fills both alike.
    sbAppendFmt(sb, ",\"%s\":{\"price\":[", names[channel]);

    for (int index = 0; index < 2; index++)
    {
      if (price->source[index] == LOGGER_CONTRACT_PRICE_UNAVAILABLE)
      {
        sbAppendFmt(sb, "%snull", (index > 0) ? "," : "");
      }
      else
      {
        sbAppendFmt(sb, "%s%.6f", (index > 0) ? "," : "", price->price[index]);
      }
    }

    sbAppendFmt(sb, "],\"source\":[\"%s\",\"%s\"]", sources[price->source[0]],
                sources[price->source[1]]);
    sbAppendFmt(sb, ",\"fallback\":%s,\"estimated\":%s,\"rejected\":%s}",
                price->dynamicFallback ? "true" : "false", price->estimated ? "true" : "false",
                price->dynamicRejected ? "true" : "false");
  }

  sbAppend(sb, "}");
}

static esp_err_t handleTariffsCurrentGet(httpd_req_t* req)
{
  char topic[LOGGER_TARIFF_TOPIC_MAX];
  loggerTariffsEffectiveTopic(topic, sizeof topic);

  bool clockSynced = loggerTariffsClockSynced();
  time_t now = time(NULL);
  loggerTariffInterval active;
  bool available = clockSynced && loggerTariffsActiveInterval(now, &active);

  char buffer[1792];
  stringBuilder sb;
  sbInit(&sb, buffer, sizeof buffer);

  sbAppend(&sb, "{\"type\":\"tariff\",\"mqttTopic\":");
  sbAppendJsonString(&sb, topic);
  sbAppendFmt(&sb, ",\"clockSynced\":%s", clockSynced ? "true" : "false");
  sbAppend(&sb, ",\"currency\":");
  sbAppendJsonString(&sb, loggerTariffsCurrency());
  sbAppendFmt(&sb, ",\"storedIntervals\":%u", (unsigned)loggerTariffsStoredCount());
  sbAppendFmt(&sb, ",\"available\":%s", available ? "true" : "false");

  if (available)
  {
    char start[24];
    char end[24];
    loggerTariffsFormatUtc(active.startEpochS, start, sizeof start);
    loggerTariffsFormatUtc(active.endEpochS, end, sizeof end);

    sbAppend(&sb, ",\"start\":");
    sbAppendJsonString(&sb, start);
    sbAppend(&sb, ",\"end\":");
    sbAppendJsonString(&sb, end);
    sbAppend(&sb, ",\"importPricePerKwh\":");

    if (active.hasImport)
    {
      sbAppendFmt(&sb, "%.6f", (double)active.importPricePerKwh);
    }
    else
    {
      sbAppend(&sb, "null");
    }

    sbAppend(&sb, ",\"exportPricePerKwh\":");

    if (active.hasExport)
    {
      sbAppendFmt(&sb, "%.6f", (double)active.exportPricePerKwh);
    }
    else
    {
      sbAppend(&sb, "null");
    }

    sbAppend(&sb, ",\"gasPricePerM3\":");

    if (active.hasGas)
    {
      sbAppendFmt(&sb, "%.6f", (double)active.gasPricePerM3);
    }
    else
    {
      sbAppend(&sb, "null");
    }
  }

  appendEffectivePrices(&sb);
  sbAppend(&sb, "}");

  if (sb.overflow)
  {
    return sendError(req, 500, "tariff answer overflow");
  }

  return sendJson(req, buffer);
}

static esp_err_t handleTariffsQueryGet(httpd_req_t* req, const char* query)
{
  char fromText[40] = "";
  char toText[40] = "";
  char resolutionText[16] = "";

  bool hasFrom = formGet(query, "from", fromText, sizeof fromText);
  bool hasTo = formGet(query, "to", toText, sizeof toText);
  bool hasResolution = formGet(query, "resolution", resolutionText, sizeof resolutionText);

  if (!hasFrom || !hasTo || !hasResolution)
  {
    return sendError(req, 400, "from, to and resolution are required together");
  }

  int64_t from = 0;
  int64_t to = 0;

  if (!loggerTariffsParseUtc(fromText, &from) || !loggerTariffsParseUtc(toText, &to))
  {
    return sendError(req, 400, "from and to must be UTC 'YYYY-MM-DDTHH:MM:SSZ'");
  }

  if (to <= from)
  {
    return sendError(req, 400, "to must be after from");
  }

  lowercaseText(resolutionText);
  loggerTariffResolution_t resolution;

  if (strcmp(resolutionText, "raw") == 0)
  {
    resolution = LOGGER_TARIFF_RAW;
  }
  else if (strcmp(resolutionText, "hour") == 0)
  {
    resolution = LOGGER_TARIFF_HOUR;
  }
  else if (strcmp(resolutionText, "day") == 0)
  {
    resolution = LOGGER_TARIFF_DAY;
  }
  else if (strcmp(resolutionText, "month") == 0)
  {
    resolution = LOGGER_TARIFF_MONTH;
  }
  else
  {
    return sendError(req, 400, "unknown resolution (raw, hour, day or month)");
  }

  char* buffer = webAllocate(WEB_TARIFF_QUERY_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_TARIFF_QUERY_JSON_BYTES);
  TariffJsonEmit emit = {&sb, true, 0u, false};

  sbAppend(&sb, "{\"type\":\"tariffQuery\",\"resolution\":");
  sbAppendJsonString(&sb, resolutionText);
  sbAppend(&sb, ",\"from\":");
  sbAppendJsonString(&sb, fromText);
  sbAppend(&sb, ",\"to\":");
  sbAppendJsonString(&sb, toText);
  sbAppend(&sb, ",\"currency\":");
  sbAppendJsonString(&sb, loggerTariffsCurrency());
  sbAppend(&sb, (resolution == LOGGER_TARIFF_RAW) ? ",\"intervals\":[" : ",\"buckets\":[");

  esp_err_t walk = ESP_OK;

  if (resolution == LOGGER_TARIFF_RAW)
  {
    walk = loggerTariffsForEachRaw((time_t)from, (time_t)to, tariffRawVisitor, &emit);
  }
  else
  {
    walk = loggerTariffsAggregate((time_t)from, (time_t)to, resolution, tariffBucketVisitor, &emit);
  }

  sbAppend(&sb, "]");
  sbAppendFmt(&sb, ",\"count\":%u}", (unsigned)emit.emitted);

  if (walk != ESP_OK)
  {
    free(buffer);
    return sendError(req, (walk == ESP_ERR_NO_MEM) ? 500 : 400,
                     (walk == ESP_ERR_NO_MEM) ? "out of memory" : "range refused (too wide)");
  }

  if (emit.tooWide)
  {
    free(buffer);
    return sendError(req, 400, "the range returns too many intervals, narrow the range");
  }

  if (sb.overflow)
  {
    free(buffer);
    return sendError(req, 500, "tariff answer too large");
  }

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

static esp_err_t handleTariffsElectricityGet(httpd_req_t* req)
{
  const char* query = strchr(req->uri, '?');

  if (query == NULL)
  {
    return handleTariffsCurrentGet(req);
  }

  return handleTariffsQueryGet(req, query + 1);
}

static esp_err_t handleTariffsElectricityPost(httpd_req_t* req)
{
  int contentLength = req->content_len;

  if (contentLength <= 0)
  {
    return sendError(req, 400, "missing JSON body");
  }

  if ((size_t)contentLength > LOGGER_TARIFF_JSON_MAX_BYTES)
  {
    return sendError(req, 400, "the document exceeds the tariff payload bound");
  }

  char* body = webAllocate((size_t)contentLength + 1u);

  if (body == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  if (!recvBodyWhole(req, body, (size_t)contentLength))
  {
    free(body);
    return sendError(req, 400, "cannot read body");
  }

  body[contentLength] = '\0';

  char reason[120] = "";
  loggerTariffIngestResult_t result =
      loggerTariffsIngestJson(body, (size_t)contentLength, "HTTP API", reason, sizeof reason);
  free(body);

  if (result == LOGGER_TARIFF_OK)
  {
    char json[256];
    stringBuilder sb;
    sbInit(&sb, json, sizeof json);
    sbAppend(&sb, "{\"ok\":true,\"storedIntervals\":");
    sbAppendFmt(&sb, "%u", (unsigned)loggerTariffsStoredCount());
    sbAppend(&sb, ",\"currency\":");
    sbAppendJsonString(&sb, loggerTariffsCurrency());
    sbAppend(&sb, "}");
    return sendJson(req, json);
  }

  LOGGER_LOGW(tag, "tariff submission refused: %s", reason);

  if ((result == LOGGER_TARIFF_NO_SPACE) || (result == LOGGER_TARIFF_IO_ERROR))
  {
    return sendError(req, 500, reason);
  }

  return sendError(req, 400, reason);
}

//-- --------------------------------------------------------------------------
//-- v3 API: standard data calls under /api/v3/
//-- --------------------------------------------------------------------------

//-- Every datum the telnet console and the SPA can request and show is also
//-- retrievable here as a plain GET, each endpoint under a short
//-- descriptive English name. The frames reuse the WebSocket JSON builders
//-- (so they carry the same "type" tag and fields the SPA receives); the
//-- console-only answers — version line, device state block, LittleFS
//-- volume listing and the csv rendering of a ring — are added as JSON (or
//-- csv text) in this section. The two actions the SPA normally sends over
//-- the WebSocket (save settings, report the viewed screen) are the POST
//-- endpoints below; CSV import has its own POST below. There is no
//-- unversioned /api/ surface anymore: everything lives under /api/v3/.

typedef struct
{
  const char* method;
  const char* uri;
  const char* description;
} ApiV3Entry;

//-- The published v3 surface, listed verbatim by the index endpoint.
static const ApiV3Entry apiV3Entries[] = {
    {"GET", "/api/v3", "this index of the v3 endpoints"},
    {"GET", "/api/v3/config?ini=<off|on>",
     "stored settings with the active state and valid choices; ?ini=on serves the same data as the "
     "deviceConfig.ini download (the mqtt password never leaves the device)"},
    {"POST", "/api/v3/config",
     "save form-urlencoded settings; omitting mqttPassword keeps the stored password; a body fed "
     "as a deviceConfig.ini file is imported and applied instead"},
    {"GET", "/api/v3/status",
     "reception state, counters, boot statistics, MQTT, clock, Wi-Fi and control owners"},
    {"GET", "/api/v3/version",
     "firmware, parser, ESP-IDF and compiler versions plus the managed component versions"},
    {"GET", "/api/v3/device",
     "device state block: identity, versions, memory, chip and flash facts"},
    {"GET", "/api/v3/telegram", "decoded fields of the most recently accepted telegram"},
    {"GET", "/api/v3/raw", "exact bytes of the most recently accepted telegram (text/plain)"},
    {"GET", "/api/v3/power", "realtime power frame of the newest telegram with its sample history"},
    {"GET", "/api/v3/ringfile?ring=<hours|days|months>",
     "stored records of one meter ring, newest first, with cumulative readings, consumption deltas "
     "and editor row pins"},
    {"POST", "/api/v3/ringfile",
     "applies a JSON ring-file snapshot/edit body like /api/v3/ringedit, or replaces one ring with "
     "an uploaded raw .rfs body; ?ring=<hours|days|months> selects a raw upload"},
    {"GET", "/api/v3/events",
     "persistent serious-event log, oldest first, with timestamp, subsystem and reason"},
    {"GET", "/api/v3/coredump",
     "raw core dump of the last crash (404 when none); it holds RAM, credentials included"},
    {"GET", "/api/v3/graph?ring=<hours|days|months>",
     "per-period used/returned kWh and gas m3 of one ring, oldest first"},
    {"GET", "/api/v3/actualgraph", "five-minute energy windows of the Actual view (Wh per phase)"},
    {"GET", "/api/v3/store", "LittleFS volume: files with sizes, capacity and free space"},
    {"GET", "/api/v3/csv?ring=<hours|days|months>",
     "one meter ring as consumption csv (text/csv, English columns and period deltas)"},
    {"POST", "/api/v3/csv",
     "imports a CSV body through the populate conversion; ?ring=<hours|days|months> is required "
     "and "
     "?mode=merge|overwrite|update is optional"},
    {"POST", "/api/v3/view", "reports the active browser screen name to the device display"},
    {"GET", "/api/v3/ringedit?ring=<hours|days|months>",
     "editor snapshot of one meter ring: retained records newest first with row pins and calendar "
     "key repair previews"},
    {"POST", "/api/v3/ringedit",
     "applies one editor save (ring selector, snapshot pins, per-row consumption and tariff amount "
     "edits) as a single ring transaction"},
    {"GET", "/api/v3/tariffs",
     "the active electricity tariff interval (or an explicit unavailable report)"},
    {"GET", "/api/v3/tariffs?from=<utc>&to=<utc>&resolution=<raw|hour|day|month>",
     "stored intervals or time-weighted price averages for the UTC range"},
    {"POST", "/api/v3/newTariffs",
     "accept the shared newTariff schedule JSON document (same format as the MQTT topic)"},
    {"GET", "/api/v3/contract?ini=<off|on>",
     "the stored energy contract with its parse verdict and activation state; ?ini=on serves the "
     "document as the energyContract.ini download"},
    {"POST", "/api/v3/contract",
     "validate a candidate document (?validateOnly=1) or save it (?generation=N); the body is "
     "the energyContract.ini document itself"},
    {"POST", "/api/v3/contract/delete?revision=<id>&generation=<n>",
     "delete a scheduled revision or one that ended at least one calendar year ago; stored amounts "
     "stay"},
    {"POST", "/api/v3/contract/migration",
     "accept or dismiss the contract preserved by the price migration "
     "(?action=accept|dismiss&generation=N)"},
    {"GET", "/api/v3/help?doc=contractHelp_en|contractHelp_nl",
     "the contract help document as markdown (text/markdown; the volume copy when the "
     "storage volume carries one, else the built-in default)"},
};

static esp_err_t handleApiV3IndexGet(httpd_req_t* req)
{
  char* buffer = webAllocate(WEB_CONFIG_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_CONFIG_JSON_BYTES);
  sbAppend(&sb, "{\"type\":\"api\",\"api\":\"v3\",\"endpoints\":[");

  for (size_t index = 0u; index < (sizeof apiV3Entries / sizeof apiV3Entries[0]); index++)
  {
    sbAppendFmt(&sb, "%s{\"method\":", (index > 0u) ? "," : "");
    sbAppendJsonString(&sb, apiV3Entries[index].method);
    sbAppend(&sb, ",\"uri\":");
    sbAppendJsonString(&sb, apiV3Entries[index].uri);
    sbAppend(&sb, ",\"description\":");
    sbAppendJsonString(&sb, apiV3Entries[index].description);
    sbAppend(&sb, "}");
  }

  sbAppend(&sb, "]}");

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

static esp_err_t handleApiV3StatusGet(httpd_req_t* req)
{
  loggerReceiverStatus status;
  loggerReceiverGetStatus(&status);

  char buffer[WEB_STATUS_V3_JSON_BYTES];
  stringBuilder sb;
  sbInit(&sb, buffer, sizeof buffer);
  appendStatusFields(&sb, &status);

  //-- The Wi-Fi facts the console's status command prints next to the
  //-- reception block: the configured SSID and the granted address.
  wifi_config_t stationConfig;
  memset(&stationConfig, 0, sizeof stationConfig);
  const char* ssid = "?";

  if (esp_wifi_get_config(WIFI_IF_STA, &stationConfig) == ESP_OK)
  {
    ssid = (const char*)stationConfig.sta.ssid;
  }

  sbAppend(&sb, ",\"wifiSsid\":");
  sbAppendJsonString(&sb, ssid);

  esp_netif_ip_info_t ipInfo;
  memset(&ipInfo, 0, sizeof ipInfo);
  char ip[16] = "not connected";

  //-- The recovery manager owns the live link state: the provisioner's
  //-- wifi_prov_get_ip_info() latches its first join and can keep reporting
  //-- the last address over an outage, so its answer only counts while the
  //-- manager actually sees an address in hand.
  bool wifiConnected = wifiManagerStationHasIp() && (wifi_prov_get_ip_info(&ipInfo) == ESP_OK);

  if (wifiConnected)
  {
    snprintf(ip, sizeof ip, IPSTR, IP2STR(&ipInfo.ip));
  }

  sbAppend(&sb, ",\"wifiIp\":");
  sbAppendJsonString(&sb, ip);
  sbAppendFmt(&sb, ",\"wifiConnected\":%s", wifiConnected ? "true" : "false");

  //-- One control slot per channel: a browser page and a telnet session can
  //-- each hold their own, so both claims are reported.
  int ownerFd = -1;
  bool webClaimed = loggerControlGetOwner(LOGGER_CONTROL_WEB, &ownerFd);
  ownerFd = -1;
  bool telnetClaimed = loggerControlGetOwner(LOGGER_CONTROL_TELNET, &ownerFd);

  sbAppendFmt(&sb, ",\"controlWebClaimed\":%s", webClaimed ? "true" : "false");
  sbAppendFmt(&sb, ",\"controlTelnetClaimed\":%s", telnetClaimed ? "true" : "false");

  //-- The remaining facts the console's status command prints that the plain
  //-- status frame does not carry: the RX polarity of the live input, the
  //-- sent counter over the TX pin with the TX GPIO and its polarity, the
  //-- NVS boot statistics (boot count since zerocounters and the reset
  //-- reason of the latest boot) and the MQTT publication side. Together
  //-- with the fields above they complete the "status long" information
  //-- the SPA's Status view shows.
  sbAppendFmt(&sb, ",\"rxInverted\":%s", status.rxInverted ? "true" : "false");
  sbAppendFmt(&sb, ",\"sentCount\":%" PRIu32, status.sentCount);
  sbAppendFmt(&sb, ",\"txGpio\":%d", LOGGER_P1_UART0_TX_GPIO);
  sbAppendFmt(&sb, ",\"txInverted\":%s", status.txInverted ? "true" : "false");
  sbAppendFmt(&sb, ",\"bootCount\":%u", (unsigned)bootCountGet());

  uint32_t resetReason = bootResetReasonGet();

  sbAppendFmt(&sb, ",\"lastResetReason\":%u", (unsigned)resetReason);
  sbAppend(&sb, ",\"lastResetReasonText\":");
  sbAppendJsonString(&sb, loggerTelnetResetReasonName(resetReason));

  loggerCoredumpInfo dump;
  loggerCoredumpGetInfo(&dump);

  sbAppend(&sb, ",\"coredumpText\":");
  sbAppendJsonString(&sb, !dump.partitionPresent ? "no partition (flash once over USB)"
                          : dump.present         ? "stored, see Events and /api/v3/coredump"
                                                 : "none");
  sbAppendFmt(&sb, ",\"coredumpPresent\":%s", dump.present ? "true" : "false");
  sbAppendFmt(&sb, ",\"coredumpBytes\":%" PRIu32, dump.sizeBytes);

  if (dump.present)
  {
    sbAppend(&sb, ",\"coredumpTask\":");
    sbAppendJsonString(&sb, dump.task);
    sbAppend(&sb, ",\"coredumpElfSha\":");
    sbAppendJsonString(&sb, dump.elfSha);
  }

  loggerMqttStatus mqttStatus;
  loggerMqttGetStatus(&mqttStatus);

  sbAppendFmt(&sb, ",\"mqttIntervalSeconds\":%" PRIu32, mqttStatus.intervalSeconds);
  sbAppendFmt(&sb, ",\"mqttConnected\":%s", mqttStatus.connected ? "true" : "false");
  sbAppendFmt(&sb, ",\"mqttPublishedCount\":%" PRIu32, mqttStatus.publishedCount);
  sbAppendFmt(&sb, ",\"mqttReceivedCount\":%" PRIu32, mqttStatus.receivedCount);

  //-- The broker URL, the topics and the client id of the broker block the
  //-- SPA Status view names (issues #76 and #79 — never the password): the
  //-- stored configuration; an empty field reads as "-" in the view while
  //-- the built-in default stays in force on the wire. The URL leads the
  //-- block: it says where the device publishes to.
  loggerSettingsConfig config;
  bool haveTopics = (loggerSettingsLoad(&config) == ESP_OK);

  if (!haveTopics)
  {
    haveTopics = loggerReceiverGetActiveConfig(&config);
  }

  if (haveTopics)
  {
    sbAppend(&sb, ",\"mqttBrokerUrl\":");
    sbAppendJsonString(&sb, config.mqttBroker);
    sbAppend(&sb, ",\"mqttTopTopic\":");
    sbAppendJsonString(&sb, config.mqttTopTopic);
    sbAppend(&sb, ",\"mqttClientId\":");
    sbAppendJsonString(&sb, config.mqttClientId);
    sbAppend(&sb, ",\"mqttSubTopic\":");
    sbAppendJsonString(&sb, config.mqttSubTopic);
  }

  sbAppend(&sb, "}");

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "status v3 json overflow");
  }

  return sendJson(req, buffer);
}

static esp_err_t handleApiV3VersionGet(httpd_req_t* req)
{
  //-- The console's version line as JSON, plus the compile facts the state
  //-- block prints above it.
  char compileStamp[32];
  snprintf(compileStamp, sizeof compileStamp, "%s %s", __DATE__, __TIME__);

  char buffer[1024];
  stringBuilder sb;
  sbInit(&sb, buffer, sizeof buffer);
  sbAppend(&sb, "{\"type\":\"version\",\"firmwareVersion\":");
  sbAppendJsonString(&sb, getAppVersion());
  sbAppend(&sb, ",\"parserVersion\":");
  sbAppendJsonString(&sb, dsmrParserVersion());
  sbAppend(&sb, ",\"idfVersion\":");
  sbAppendJsonString(&sb, esp_get_idf_version());
  sbAppend(&sb, ",\"compilerVersion\":");
  sbAppendJsonString(&sb, __VERSION__);
  sbAppend(&sb, ",\"compileStamp\":");
  sbAppendJsonString(&sb, compileStamp);

  //-- The managed component list the console's status and version commands
  //-- print, from the very table the console uses (logger_telnet owns it
  //-- together with the state block).
  size_t componentCount = 0u;
  const loggerTelnetComponentVersion* components =
      loggerTelnetGetComponentVersions(&componentCount);

  sbAppend(&sb, ",\"components\":[");

  for (size_t componentIndex = 0u; components != NULL && componentIndex < componentCount;
       componentIndex++)
  {
    if (componentIndex > 0u)
    {
      sbAppend(&sb, ",");
    }

    sbAppend(&sb, "{\"name\":");
    sbAppendJsonString(&sb, components[componentIndex].name);
    sbAppend(&sb, ",\"version\":");
    sbAppendJsonString(&sb, components[componentIndex].version);
    sbAppend(&sb, "}");
  }

  sbAppend(&sb, "]}");

  return sendJson(req, buffer);
}

static esp_err_t handleApiV3DeviceGet(httpd_req_t* req)
{
  //-- The console's state block as JSON: same facts, collected by the very
  //-- getter the console prints from (logger_telnet owns the state block).
  loggerTelnetDeviceInfo info;

  if (!loggerTelnetGetDeviceInfo(&info))
  {
    return sendError(req, 500, "device facts unavailable");
  }

  char* buffer = webAllocate(WEB_DEVICE_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_DEVICE_JSON_BYTES);

  sbAppend(&sb, "{\"type\":\"device\",\"copyright\":");
  sbAppendJsonString(&sb, info.copyright);
  sbAppend(&sb, ",\"hostname\":");
  sbAppendJsonString(&sb, info.hostname);
  sbAppend(&sb, ",\"firmwareVersion\":");
  sbAppendJsonString(&sb, info.firmwareVersion);
  sbAppend(&sb, ",\"compileDate\":");
  sbAppendJsonString(&sb, info.compileDate);
  sbAppend(&sb, ",\"compileStamp\":");
  sbAppendJsonString(&sb, info.compileStamp);
  sbAppend(&sb, ",\"idfVersion\":");
  sbAppendJsonString(&sb, info.idfVersion);
  sbAppend(&sb, ",\"parserVersion\":");
  sbAppendJsonString(&sb, info.parserVersion);
  sbAppend(&sb, ",\"compilerVersion\":");
  sbAppendJsonString(&sb, info.compilerVersion);
  sbAppend(&sb, ",\"chipModel\":");
  sbAppendJsonString(&sb, info.chipModel);
  sbAppendFmt(&sb, ",\"chipRevisionMajor\":%u,\"chipRevisionMinor\":%u,\"chipCores\":%d",
              info.chipRevisionMajor, info.chipRevisionMinor, info.chipCores);
  sbAppendFmt(&sb, ",\"chipId\":%" PRIu64, info.chipId);
  sbAppendFmt(&sb, ",\"cpuFreqMhz\":%d", info.cpuFreqMhz);
  sbAppendFmt(&sb, ",\"freeHeapBytes\":%" PRIu32, info.freeHeapBytes);
  sbAppendFmt(&sb, ",\"minFreeHeapBytes\":%" PRIu32, info.minFreeHeapBytes);
  sbAppendFmt(&sb, ",\"largestFreeBlockBytes\":%" PRIu32, info.largestFreeBlockBytes);
  sbAppendFmt(&sb, ",\"psramFreeBytes\":%" PRIu32, info.psramFreeBytes);
  sbAppendFmt(&sb, ",\"psramTotalBytes\":%" PRIu32, info.psramTotalBytes);
  sbAppendFmt(&sb, ",\"internalFreeBytes\":%" PRIu32, info.internalFreeBytes);
  sbAppendFmt(&sb, ",\"internalTotalBytes\":%" PRIu32, info.internalTotalBytes);
  sbAppendFmt(&sb, ",\"internalLargestFreeBlockBytes\":%" PRIu32,
              info.internalLargestFreeBlockBytes);
  sbAppendFmt(&sb, ",\"hasAppPartition\":%s", info.hasAppPartition ? "true" : "false");
  sbAppendFmt(&sb, ",\"appPartitionBytes\":%" PRIu32, info.appPartitionBytes);
  sbAppendFmt(&sb, ",\"imageVerified\":%s", info.imageVerified ? "true" : "false");
  sbAppendFmt(&sb, ",\"imageBytes\":%" PRIu32, info.imageBytes);
  sbAppendFmt(&sb, ",\"freeSketchBytes\":%" PRIu32,
              info.imageVerified ? (info.appPartitionBytes - info.imageBytes) : 0u);
  sbAppendFmt(&sb, ",\"hasImageHeader\":%s", info.hasImageHeader ? "true" : "false");
  sbAppend(&sb, ",\"flashMode\":");
  sbAppendJsonString(&sb, info.flashMode);
  sbAppend(&sb, ",\"flashSpeed\":");
  sbAppendJsonString(&sb, info.flashSpeed);
  sbAppendFmt(&sb, ",\"flashSizeReadable\":%s", info.flashSizeReadable ? "true" : "false");
  sbAppendFmt(&sb, ",\"flashBytes\":%" PRIu32, info.flashBytes);
  sbAppend(&sb, ",\"flashSizeError\":");
  sbAppendJsonString(&sb, info.flashSizeError);
  sbAppendFmt(&sb, ",\"hasStoragePartition\":%s", info.hasStoragePartition ? "true" : "false");
  sbAppendFmt(&sb, ",\"storageKb\":%" PRIu32, info.storageKb);
  sbAppend(&sb, "}");

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "device json overflow");
  }

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

//-- Visitor of the volume scan: renders one file as a JSON entry.
typedef struct
{
  stringBuilder* sb;
  uint32_t emitted;
} StoreFileEmit;

static bool appendStoreFileEntry(const char* name, bool isDirectory, bool readable,
                                 uint32_t sizeBytes, void* userData)
{
  StoreFileEmit* emit = (StoreFileEmit*)userData;
  stringBuilder* sb = emit->sb;

  sbAppendFmt(sb, "%s{\"name\":", (emit->emitted > 0u) ? "," : "");
  sbAppendJsonString(sb, name);
  sbAppendFmt(sb, ",\"directory\":%s,\"readable\":%s,\"sizeBytes\":%" PRIu32 "}",
              isDirectory ? "true" : "false", readable ? "true" : "false", sizeBytes);
  emit->emitted++;

  //-- Stop the scan the moment the buffer is full: the client receives the
  //-- entries that fit instead of a truncated JSON tail.
  return !sb->overflow;
}

static esp_err_t handleApiV3StoreGet(httpd_req_t* req)
{
  //-- The console's filesystem list command as JSON: every file on the
  //-- mounted LittleFS volume with its size, then the capacity block.
  char* buffer = webAllocate(WEB_STORE_JSON_BYTES);

  if (buffer == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, buffer, WEB_STORE_JSON_BYTES);

  bool mounted = (loggerStoreMountPoint() != NULL);
  sbAppendFmt(&sb, "{\"type\":\"store\",\"mounted\":%s,\"files\":[", mounted ? "true" : "false");

  StoreFileEmit emit;
  memset(&emit, 0, sizeof emit);
  emit.sb = &sb;
  esp_err_t scanned =
      mounted ? loggerStoreListFiles(appendStoreFileEntry, &emit) : ESP_ERR_INVALID_STATE;

  sbAppendFmt(&sb, "],\"available\":%s", (scanned == ESP_OK) ? "true" : "false");

  size_t totalBytes = 0u;
  size_t usedBytes = 0u;
  bool hasCapacity = loggerStoreVolumeInfo(&totalBytes, &usedBytes);

  sbAppendFmt(&sb, ",\"capacity\":{\"available\":%s", hasCapacity ? "true" : "false");

  if (hasCapacity)
  {
    sbAppendFmt(&sb, ",\"totalBytes\":%lu,\"usedBytes\":%lu,\"freeBytes\":%lu",
                (unsigned long)totalBytes, (unsigned long)usedBytes,
                (unsigned long)(totalBytes - usedBytes));
  }

  //-- Closes both the capacity object and the root object.
  sbAppend(&sb, "}}");

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "store json overflow");
  }

  esp_err_t result = sendJson(req, buffer);
  free(buffer);
  return result;
}

typedef struct
{
  httpd_req_t* req;
  loggerMeterRing_t ring;
  bool responseStarted;
} CsvHttpStream;

static esp_err_t csvHttpChunk(const char* data, size_t length, void* userData)
{
  CsvHttpStream* stream = (CsvHttpStream*)userData;

  if (!stream->responseStarted)
  {
    char disposition[64];
    snprintf(disposition, sizeof disposition, "attachment; filename=\"RING%s.csv\"",
             loggerStoreRingName(stream->ring));
    httpd_resp_set_hdr(stream->req, "Content-Disposition", disposition);
    httpd_resp_set_type(stream->req, "text/csv; charset=utf-8");
    stream->responseStarted = true;
  }

  return httpd_resp_send_chunk(stream->req, data, (ssize_t)length);
}

static esp_err_t handleApiV3CsvGet(httpd_req_t* req)
{
  //-- The consumption csv content the console's ring2csv command writes to
  //-- the volume, served as bounded chunks: same English header and period
  //-- deltas, re-importable through populate with the latest-telegram anchor.
  //-- The optional ?ring= query selects the ring (hours by default). Do not
  //-- use the legacy memstream plus 12 KiB one-shot task here: the target can
  //-- have ample total RAM but no contiguous internal block that large.
  loggerMeterRing_t ring = LOGGER_RING_HOURS;
  const char* query = strchr(req->uri, '?');

  if ((query != NULL) && !ringFromParameters(query + 1, &ring))
  {
    return sendError(req, 400, "unknown ring");
  }

  CsvHttpStream stream;
  memset(&stream, 0, sizeof stream);
  stream.req = req;
  stream.ring = ring;

  uint32_t records = 0u;
  esp_err_t outcome = loggerStoreRingCsvStream(ring, csvHttpChunk, &stream, &records);

  if (outcome != ESP_OK)
  {
    if (!stream.responseStarted)
    {
      return sendError(req, 500,
                       (outcome == ESP_ERR_INVALID_STATE) ? "meter store not running"
                                                          : esp_err_to_name(outcome));
    }

    //-- A chunked response cannot be changed into a JSON error after its
    //-- first chunk. Returning an error makes httpd close the session without
    //-- sending a successful final chunk or a misleading JSON response.
    LOGGER_LOGW(tag, "v3 csv transfer failed for the %s ring: %s", loggerStoreRingName(ring),
                esp_err_to_name(outcome));
    return outcome;
  }

  LOGGER_LOGI(tag, "v3 csv served %" PRIu32 " record(s) of the %s ring", records,
              loggerStoreRingName(ring));
  LOGGER_LOGI(tag, "httpd csv stack high-water mark: %u",
              (unsigned)uxTaskGetStackHighWaterMark(NULL));
  loggerControlConsoleEvent(LOGGER_VERBOSE_ALL, LOGGER_CONSOLE_INFO,
                            "api: csv download of the %s ring (%" PRIu32 " record(s))",
                            loggerStoreRingName(ring), records);

  //-- The zero-length chunk is sent only after every snapshot row was sent.
  return httpd_resp_send_chunk(req, NULL, 0);
}

static bool csvPopulateModeFromParameters(const char* parameters, loggerPopulateMode_t* outMode)
{
  *outMode = LOGGER_POPULATE_MERGE;
  char name[16];

  if (!formGet(parameters, "mode", name, sizeof name))
  {
    return true;
  }

  if (strcmp(name, "merge") == 0)
  {
    *outMode = LOGGER_POPULATE_MERGE;
  }
  else if (strcmp(name, "overwrite") == 0)
  {
    *outMode = LOGGER_POPULATE_OVERWRITE;
  }
  else if (strcmp(name, "update") == 0)
  {
    *outMode = LOGGER_POPULATE_UPDATE;
  }
  else
  {
    return false;
  }

  return true;
}

//-- Imports a CSV document through the same store path as the console's
//-- populate command. The ring and optional mode are query parameters; the
//-- body is CSV text, never a filesystem path or a raw RFS image.
static esp_err_t handleApiV3CsvPost(httpd_req_t* req)
{
  const int contentLength = req->content_len;

  if ((contentLength <= 0) || ((size_t)contentLength > WEB_RINGEDIT_BODY_MAX))
  {
    return sendError(req, 400,
                     (contentLength <= 0) ? "missing CSV body" : "the CSV body exceeds the bound");
  }

  const char* query = strchr(req->uri, '?');
  loggerMeterRing_t ring = LOGGER_RING_HOURS;
  loggerPopulateMode_t mode = LOGGER_POPULATE_MERGE;

  if ((query == NULL) || !ringFromParameters(query + 1, &ring))
  {
    return sendError(req, 400, "the CSV import needs ?ring=<hours|days|months>");
  }

  if (!csvPopulateModeFromParameters(query + 1, &mode))
  {
    return sendError(req, 400, "unknown populate mode");
  }

  char* body = webAllocate((size_t)contentLength);

  if (body == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  if (!recvBodyWhole(req, body, (size_t)contentLength))
  {
    free(body);
    return sendError(req, 400, "cannot read CSV body");
  }

  loggerStoreImportResult result;
  const esp_err_t outcome =
      loggerStorePopulateRingText(ring, body, (size_t)contentLength, mode, &result);
  free(body);

  if (outcome != ESP_OK)
  {
    LOGGER_LOGW(tag, "v3 csv import refused (%s ring): %s", loggerStoreRingName(ring),
                (result.firstError[0] != '\0') ? result.firstError : esp_err_to_name(outcome));
    return sendRingEditError(req, outcome,
                             (result.firstError[0] != '\0') ? result.firstError
                                                            : "the CSV import was refused");
  }

  char reply[192];
  snprintf(reply, sizeof reply,
           "{\"ok\":true,\"type\":\"csv\",\"ring\":\"%s\",\"rows\":%" PRIu32 ",\"written\":%" PRIu32
           "}",
           loggerStoreRingName(ring), result.rowsRead, result.bucketsWritten);
  return sendJson(req, reply);
}

//-- Sequence of the most recently accepted telegram (the newest entry of
//-- the retained list). False while no telegram was accepted at all, so the
//-- endpoints without a sequence can answer like the console does.
static bool latestAcceptedSequence(uint32_t* outSequence)
{
  loggerTelegramMeta newest;

  if (loggerReceiverListRecords(&newest, 1u) == 0u)
  {
    return false;
  }

  *outSequence = newest.sequence;
  return true;
}

//-- Answers the most recently accepted telegram only: there is no sequence
//-- argument, like the console's telegram command.
static esp_err_t handleApiV3TelegramGet(httpd_req_t* req)
{
  uint32_t sequence = 0u;

  if (!latestAcceptedSequence(&sequence))
  {
    return sendError(req, 404, "no accepted telegram yet");
  }

  return serveTelegramDetailJson(req, sequence);
}

//-- Answers the exact bytes of the most recently accepted telegram only:
//-- there is no sequence argument, like the console's raw command.
static esp_err_t handleApiV3RawGet(httpd_req_t* req)
{
  uint32_t sequence = 0u;

  if (!latestAcceptedSequence(&sequence))
  {
    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req, "no accepted telegram yet", HTTPD_RESP_USE_STRLEN);
  }

  return serveTelegramRawBytes(req, sequence);
}

//-- --------------------------------------------------------------------------
//-- WebSocket handlers
//-- --------------------------------------------------------------------------

//-- Answers one form-urlencoded command frame received on /ws. Responses are
//-- JSON text frames, except cmd=raw which sends a JSON header frame followed
//-- by a binary frame carrying the exact accepted bytes.
static void wsHandleCommand(httpd_req_t* req, const char* body)
{
  char command[16];

  if (!formGet(body, "cmd", command, sizeof command))
  {
    wsSendReply(req, "{\"type\":\"error\",\"request\":\"\",\"error\":\"missing cmd\"}");
    return;
  }

  if (strcmp(command, "config") == 0)
  {
    char* buffer = webAllocate(WEB_CONFIG_JSON_BYTES);

    if (buffer == NULL)
    {
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"config\",\"error\":\"out of memory\"}");
      return;
    }

    stringBuilder sb;
    sbInit(&sb, buffer, WEB_CONFIG_JSON_BYTES);
    appendConfigJson(&sb);
    wsSendReply(req, buffer);
    free(buffer);
    return;
  }

  if (strcmp(command, "status") == 0)
  {
    loggerReceiverStatus status;
    loggerReceiverGetStatus(&status);

    char buffer[WEB_STATUS_JSON_BYTES];
    stringBuilder sb;
    sbInit(&sb, buffer, sizeof buffer);
    appendStatusJson(&sb, &status);
    wsSendReply(req, buffer);
    return;
  }

  if (strcmp(command, "power") == 0)
  {
    char* buffer = webAllocate(WEB_POWER_JSON_BYTES);

    if (buffer == NULL)
    {
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"power\",\"error\":\"out of memory\"}");
      return;
    }

    stringBuilder sb;
    sbInit(&sb, buffer, WEB_POWER_JSON_BYTES);
    appendPowerJson(&sb);
    wsSendReply(req, buffer);
    free(buffer);
    return;
  }

  if (strcmp(command, "ringfile") == 0)
  {
    loggerMeterRing_t ring = LOGGER_RING_HOURS;

    if (!ringFromParameters(body, &ring))
    {
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"ringfile\",\"error\":\"unknown ring\"}");
      return;
    }

    char* buffer = webAllocate(WEB_RINGFILE_JSON_BYTES);

    if (buffer == NULL)
    {
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"ringfile\",\"error\":\"out of memory\"}");
      return;
    }

    stringBuilder sb;
    sbInit(&sb, buffer, WEB_RINGFILE_JSON_BYTES);
    appendRingFileJson(&sb, ring);

    if (sb.overflow)
    {
      LOGGER_LOGE(tag, "ring file json overflow");
    }

    wsSendReply(req, buffer);
    free(buffer);
    return;
  }

  if (strcmp(command, "graph") == 0)
  {
    //-- The usage series of one ring for the Hours, Days and Months Graph
    //-- views: the optional ring selector picks the ring (hours default).
    loggerMeterRing_t ring = LOGGER_RING_HOURS;

    if (!ringFromParameters(body, &ring))
    {
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"graph\",\"error\":\"unknown ring\"}");
      return;
    }

    char* buffer = webAllocate(WEB_HOURSGRAPH_JSON_BYTES);

    if (buffer == NULL)
    {
      char oom[96];
      snprintf(oom, sizeof oom,
               "{\"type\":\"error\",\"request\":\"graph\",\"ring\":\"%s\","
               "\"error\":\"out of memory\"}",
               loggerStoreRingName(ring));
      wsSendReply(req, oom);
      return;
    }

    stringBuilder sb;
    sbInit(&sb, buffer, WEB_HOURSGRAPH_JSON_BYTES);
    appendPeriodGraphJson(&sb, ring);

    if (sb.overflow)
    {
      LOGGER_LOGE(tag, "period graph json overflow");
    }

    wsSendReply(req, buffer);
    free(buffer);
    return;
  }

  if (strcmp(command, "hoursgraph") == 0)
  {
    char* buffer = webAllocate(WEB_HOURSGRAPH_JSON_BYTES);

    if (buffer == NULL)
    {
      wsSendReply(req,
                  "{\"type\":\"error\",\"request\":\"hoursgraph\",\"error\":\"out of memory\"}");
      return;
    }

    stringBuilder sb;
    sbInit(&sb, buffer, WEB_HOURSGRAPH_JSON_BYTES);
    appendHoursGraphJson(&sb);

    if (sb.overflow)
    {
      LOGGER_LOGE(tag, "hours graph json overflow");
    }

    wsSendReply(req, buffer);
    free(buffer);
    return;
  }

  if (strcmp(command, "actualgraph") == 0)
  {
    char* buffer = webAllocate(WEB_ACTUALGRAPH_JSON_BYTES);

    if (buffer == NULL)
    {
      wsSendReply(req,
                  "{\"type\":\"error\",\"request\":\"actualgraph\",\"error\":\"out of memory\"}");
      return;
    }

    stringBuilder sb;
    sbInit(&sb, buffer, WEB_ACTUALGRAPH_JSON_BYTES);
    appendActualGraphJson(&sb);

    if (sb.overflow)
    {
      //-- A truncated frame is malformed JSON: the SPA could not parse it
      //-- and the view stayed blank. Answer a clean error instead, which the
      //-- SPA shows as the view's state line.
      LOGGER_LOGE(tag, "actual graph json overflow");
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"actualgraph\","
                       "\"error\":\"frame too large\"}");
    }
    else
    {
      wsSendReply(req, buffer);
    }

    free(buffer);
    return;
  }

  if (strcmp(command, "telegrams") == 0)
  {
    char* buffer = webAllocate(WEB_LIST_JSON_BYTES);

    if (buffer == NULL)
    {
      wsSendReply(req,
                  "{\"type\":\"error\",\"request\":\"telegrams\",\"error\":\"out of memory\"}");
      return;
    }

    stringBuilder sb;
    sbInit(&sb, buffer, WEB_LIST_JSON_BYTES);
    appendTelegramListJson(&sb);
    wsSendReply(req, buffer);
    free(buffer);
    return;
  }

  if ((strcmp(command, "telegram") == 0) || (strcmp(command, "raw") == 0))
  {
    bool rawRequest = (strcmp(command, "raw") == 0);
    char sequenceText[16];

    if (!formGet(body, "seq", sequenceText, sizeof sequenceText))
    {
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"telegram\",\"error\":\"missing seq\"}");
      return;
    }

    uint32_t sequence = (uint32_t)strtoul(sequenceText, NULL, 10);

    if (rawRequest)
    {
      loggerTelegramRecord* record = webAllocate(sizeof *record);

      if (record == NULL)
      {
        wsSendReply(req, "{\"type\":\"error\",\"request\":\"raw\",\"error\":\"out of memory\"}");
        return;
      }

      if (!loggerReceiverGetRecord(sequence, record))
      {
        free(record);
        wsSendReply(req,
                    "{\"type\":\"error\",\"request\":\"raw\",\"seq\":0,\"error\":\"aged out\"}");
        return;
      }

      char header[64];
      snprintf(header, sizeof header, "{\"type\":\"raw\",\"sequence\":%" PRIu32 ",\"length\":%u}",
               sequence, (unsigned)record->meta.rawLength);
      wsSendReply(req, header);

      //-- Exact bytes of the accepted frame in a binary frame: original line
      //-- endings and trailer preserved, never interpreted as HTML.
      httpd_ws_frame_t frame;
      memset(&frame, 0, sizeof frame);
      frame.type = HTTPD_WS_TYPE_BINARY;
      frame.payload = record->rawBytes;
      frame.len = record->meta.rawLength;
      esp_err_t sent = wsSendFrame(req->handle, httpd_req_to_sockfd(req), &frame);
      (void)sent;
      free(record);
      return;
    }

    char* json = webAllocate(WEB_DETAIL_JSON_BYTES);

    if (json == NULL)
    {
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"telegram\",\"error\":\"out of memory\"}");
      return;
    }

    stringBuilder sb;
    sbInit(&sb, json, WEB_DETAIL_JSON_BYTES);

    if (!appendTelegramDetailJson(&sb, sequence))
    {
      free(json);
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"telegram\",\"error\":\"aged out\"}");
      return;
    }

    wsSendReply(req, json);
    free(json);
    return;
  }

  if (strcmp(command, "save") == 0)
  {
    char settingsError[96];
    const char* failure = applySettingsFromForm(body, settingsError, sizeof settingsError);

    if (failure != NULL)
    {
      char reply[160];
      snprintf(reply, sizeof reply, "{\"type\":\"save\",\"ok\":false,\"error\":\"%s\"}", failure);
      wsSendReply(req, reply);
      return;
    }

    wsSendReply(req, "{\"type\":\"save\",\"ok\":true}");

    //-- A successful save shows the active configuration: send the fresh
    //-- config snapshot right away.
    char* buffer = webAllocate(WEB_CONFIG_JSON_BYTES);

    if (buffer != NULL)
    {
      stringBuilder sb;
      sbInit(&sb, buffer, WEB_CONFIG_JSON_BYTES);
      appendConfigJson(&sb);
      wsSendReply(req, buffer);
      free(buffer);
    }
    return;
  }

  if (strcmp(command, "view") == 0)
  {
    char screen[32];

    if (!formGet(body, "screen", screen, sizeof screen))
    {
      wsSendReply(req, "{\"type\":\"error\",\"request\":\"view\",\"error\":\"missing screen\"}");
      return;
    }

    //-- The viewed screen is navigation, not a serious event (issue #104):
    //-- the report is acknowledged but no longer reaches the panel log.
    (void)screen;
    wsSendReply(req, "{\"type\":\"view\",\"ok\":true}");
    return;
  }

  if (strcmp(command, "sync") == 0)
  {
    //-- The SPA [Sync] flow names one ring per press of its per-file popup;
    //-- that request commits this single ring now. The plain request (the
    //-- first step of the [Restart] flow and the telnet sync command's
    //-- behaviour on the web side) commits all three ring files at once.
    char ringName[16];
    loggerMeterRing_t syncRing;

    if (formGet(body, "ring", ringName, sizeof ringName) &&
        loggerStoreRingFromName(ringName, &syncRing))
    {
      bool synced = loggerStoreSyncRingAndWait(syncRing, WEB_RESTART_SYNC_TIMEOUT_MS);
      char reply[160];

      snprintf(reply, sizeof reply, "{\"type\":\"sync\",\"ok\":%s,\"ring\":\"%s\"%s}",
               synced ? "true" : "false", ringName,
               synced ? "" : ",\"error\":\"the meter store did not confirm in time\"");
      wsSendReply(req, reply);
      return;
    }

    bool synced = loggerStoreRequestSyncAndWait(WEB_RESTART_SYNC_TIMEOUT_MS);

    wsSendReply(req, synced ? "{\"type\":\"sync\",\"ok\":true}"
                            : "{\"type\":\"sync\",\"ok\":false,"
                              "\"error\":\"the meter store did not confirm in time\"}");
    return;
  }

  if (strcmp(command, "restart") == 0)
  {
    //-- The confirmed [Are you sure] press of the SPA [Restart] button: the
    //-- rings are synchronised once more (bounded, like the telnet restart)
    //-- so records staged since the first sync also reach storage, the
    //-- answer leaves the socket and only then the device reboots.
    bool synced = loggerStoreRequestSyncAndWait(WEB_RESTART_SYNC_TIMEOUT_MS);

    wsSendReply(req, synced ? "{\"type\":\"restart\",\"ok\":true}"
                            : "{\"type\":\"restart\",\"ok\":false,"
                              "\"error\":\"the meter store did not confirm in time\"}");

    //-- A short grace period so the answer really leaves the socket before
    //-- the reboot takes the stack down.
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return;
  }

  char reply[96];
  snprintf(reply, sizeof reply,
           "{\"type\":\"error\",\"request\":\"%s\",\"error\":\"unknown command\"}", command);
  wsSendReply(req, reply);
}

static esp_err_t handleWebSocket(httpd_req_t* req)
{
  //-- ESP-IDF 6.0 answers the handshake inside httpd, after the origin guard,
  //-- and only enters this handler for data frames. A GET that arrives here
  //-- carries no upgrade header and skipped that guard: refuse it before it
  //-- can register a client or take the control slot (issue #143).
  if (req->method == HTTP_GET)
  {
    return sendError(req, 400, "websocket upgrade required");
  }

  //-- wsClientAdd ignores sockets it already knows, so calling it on every
  //-- frame is cheap and cannot miss a client.
  int clientFd = httpd_req_to_sockfd(req);
  wsClientAdd(clientFd);

  //-- Single-browser rule: the reporting of a session claims the web
  //-- control slot. The arbiter evicts the previous web client (popup)
  //-- through its registered callback; the telnet console owns a separate
  //-- slot and is never touched from here. For the current owner this is a
  //-- cheap no-op, same per-frame check as the reference project uses.
  //-- A browser taking the control slot (logging in or taking over) is a
  //-- serious event (issue #104); navigation within the session is not.
  if (loggerControlClaim(LOGGER_CONTROL_WEB, clientFd))
  {
    //-- Resolve the peer only when control changes hands; ordinary frames
    //-- must not pay for another socket lookup.
    char peerIp[INET6_ADDRSTRLEN] = "unknown";
    struct sockaddr_storage peer;
    socklen_t peerLength = sizeof peer;

    if (getpeername(clientFd, (struct sockaddr*)&peer, &peerLength) == 0)
    {
      if (peer.ss_family == AF_INET)
      {
        const struct sockaddr_in* peer4 = (const struct sockaddr_in*)&peer;
        (void)inet_ntop(AF_INET, &peer4->sin_addr, peerIp, sizeof peerIp);
      }
      else if (peer.ss_family == AF_INET6)
      {
        const struct sockaddr_in6* peer6 = (const struct sockaddr_in6*)&peer;

        if (IN6_IS_ADDR_V4MAPPED(&peer6->sin6_addr))
        {
          (void)inet_ntop(AF_INET, &peer6->sin6_addr.s6_addr[12], peerIp, sizeof peerIp);
        }
        else
        {
          (void)inet_ntop(AF_INET6, &peer6->sin6_addr, peerIp, sizeof peerIp);
        }
      }
    }

    loggerEventsLog("web", "browser took control from %s", peerIp);
  }

  httpd_ws_frame_t frame;
  memset(&frame, 0, sizeof frame);
  frame.type = HTTPD_WS_TYPE_TEXT;

  esp_err_t result = httpd_ws_recv_frame(req, &frame, 0u);

  if (result != ESP_OK)
  {
    LOGGER_LOGW(tag, "websocket frame header failed: %s", esp_err_to_name(result));
    wsClientRemove(httpd_req_to_sockfd(req));
    return result;
  }

  if (frame.type == HTTPD_WS_TYPE_CLOSE)
  {
    wsClientRemove(httpd_req_to_sockfd(req));
    return ESP_OK;
  }

  if (frame.type == HTTPD_WS_TYPE_PING)
  {
    esp_err_t pong = ESP_OK;

    //-- Drain the ping payload before answering, otherwise the unread bytes
    //-- would desynchronise the next frame read.
    if (frame.len > 0u)
    {
      char* payload = webAllocate(frame.len + 1u);

      if (payload != NULL)
      {
        frame.payload = (uint8_t*)payload;
        pong = httpd_ws_recv_frame(req, &frame, frame.len);
        free(payload);
      }
    }

    if (pong != ESP_OK)
    {
      return pong;
    }

    frame.type = HTTPD_WS_TYPE_PONG;
    frame.len = 0u;
    frame.payload = NULL;
    return wsSendFrame(req->handle, httpd_req_to_sockfd(req), &frame);
  }

  if ((frame.type != HTTPD_WS_TYPE_TEXT) || (!frame.final) || (frame.len == 0u))
  {
    //-- Consume the payload of anything ignored so the next frame header
    //-- stays aligned in the socket stream.
    if (frame.len > 0u)
    {
      char* payload = webAllocate(frame.len + 1u);

      if (payload != NULL)
      {
        frame.payload = (uint8_t*)payload;
        esp_err_t drained = httpd_ws_recv_frame(req, &frame, frame.len);
        free(payload);
        return drained;
      }
    }

    return ESP_OK;
  }

  if (frame.len >= WEB_BODY_MAX)
  {
    LOGGER_LOGW(tag, "websocket command too long (%u bytes); closing session", (unsigned)frame.len);
    (void)shutdown(clientFd, SHUT_RDWR);
    wsClientRemove(clientFd);
    return ESP_OK;
  }

  char* body = webAllocateZeroed(1u, frame.len + 1u);

  if (body == NULL)
  {
    wsSendReply(req, "{\"type\":\"error\",\"request\":\"\",\"error\":\"out of memory\"}");
    return ESP_ERR_NO_MEM;
  }

  frame.payload = (uint8_t*)body;
  result = httpd_ws_recv_frame(req, &frame, frame.len);

  if (result == ESP_OK)
  {
    wsHandleCommand(req, body);
  }

  free(body);
  return result;
}

//-- Pushes status every second and the telegram list when a new telegram was
//-- accepted. Runs in its own task: a slow or stalled client can only stall
//-- this task, never the receive task or the parser.
static void wsPushTaskLoop(void* argument)
{
  (void)argument;

  for (;;)
  {
    vTaskDelay(pdMS_TO_TICKS(WS_PUSH_INTERVAL_MS));

    if ((server == NULL) || (!wsClientCount()))
    {
      continue;
    }

    loggerReceiverStatus status;
    loggerReceiverGetStatus(&status);

    char buffer[WEB_STATUS_JSON_BYTES];
    stringBuilder sb;
    sbInit(&sb, buffer, sizeof buffer);
    appendStatusJson(&sb, &status);

    if (!sb.overflow)
    {
      wsSendToAll(buffer);
    }

    if (status.acceptedCount != wsPushedAcceptedCount)
    {
      char* list = webAllocate(WEB_LIST_JSON_BYTES);

      if (list != NULL)
      {
        stringBuilder listSb;
        sbInit(&listSb, list, WEB_LIST_JSON_BYTES);
        appendTelegramListJson(&listSb);

        if (!listSb.overflow)
        {
          wsSendToAll(list);
        }

        free(list);
      }

      wsPushedAcceptedCount = status.acceptedCount;
    }

    //-- Realtime power: push the panel frame of the newest accepted telegram
    //-- so the SPA diagram refreshes the moment a telegram arrives — every
    //-- interval when the interval is short, while the SPA's own timer keeps
    //-- it at least every five seconds regardless.
    loggerPowerSnapshot power;
    uint32_t powerUptimeMs = 0u;

    if (loggerReceiverGetPowerSnapshot(&power, &powerUptimeMs) &&
        (power.sequence != wsPushedPowerSequence))
    {
      char* powerJson = webAllocate(WEB_POWER_JSON_BYTES);

      if (powerJson != NULL)
      {
        stringBuilder powerSb;
        sbInit(&powerSb, powerJson, WEB_POWER_JSON_BYTES);
        appendPowerJson(&powerSb);

        if (!powerSb.overflow)
        {
          wsSendToAll(powerJson);
          wsPushedPowerSequence = power.sequence;
        }

        free(powerJson);
      }
    }
  }
}

//-- Every byte the server reads passes here: request headers, bodies (also the
//-- ones it drains after a refusal) and WebSocket frames, all on the single
//-- server task. A socket may keep that task waiting for WEB_STALL_BUDGET_MS
//-- in one stretch of reading; a pause between two reads of at least
//-- WEB_STALL_GAP_MS starts a new stretch, which a client cannot cause while
//-- the server is waiting on it (issue #145).
typedef struct
{
  uint64_t lastReadEndMs;
  uint32_t waitedMs;
} webStall;

static webStall webStalls[FD_SETSIZE];

static int webRecv(httpd_handle_t handle, int sockfd, char* buffer, size_t size, int flags)
{
  (void)handle;

  if ((buffer == NULL) || (sockfd < 0) || (sockfd >= FD_SETSIZE))
  {
    return HTTPD_SOCK_ERR_INVALID;
  }

  webStall* stall = &webStalls[sockfd];
  uint64_t startMs = webNowMs();

  if ((startMs - stall->lastReadEndMs) >= WEB_STALL_GAP_MS)
  {
    stall->waitedMs = 0u;
  }

  if (stall->waitedMs >= WEB_STALL_BUDGET_MS)
  {
    (void)shutdown(sockfd, SHUT_RDWR);
    return HTTPD_SOCK_ERR_FAIL;
  }

  int received = recv(sockfd, buffer, size, flags);
  int error = errno;
  stall->lastReadEndMs = webNowMs();
  stall->waitedMs += (uint32_t)(stall->lastReadEndMs - startMs);

  if (received < 0)
  {
    return ((error == EAGAIN) || (error == EINTR)) ? HTTPD_SOCK_ERR_TIMEOUT : HTTPD_SOCK_ERR_FAIL;
  }

  return received;
}

static esp_err_t webOpenFn(httpd_handle_t handle, int sockfd)
{
  if ((sockfd >= 0) && (sockfd < FD_SETSIZE))
  {
    memset(&webStalls[sockfd], 0, sizeof webStalls[sockfd]);
  }

  return httpd_sess_set_recv_override(handle, sockfd, webRecv);
}

//-- Clears the /ws registration and the web control slot when a socket really
//-- closes, so a reconnect after an ordinary disconnect is never locked out
//-- by a stale owner entry (only an actual close clears it — the reference
//-- project's pitfall: a reconnect must not look like a takeover). The
//-- close_fn contract: this function owns the close() call.
static void webCloseFn(httpd_handle_t handle, int sockfd)
{
  (void)handle;
  wsClientRemove(sockfd);
  loggerControlRelease(LOGGER_CONTROL_WEB, sockfd);
  close(sockfd);
}

//-- --------------------------------------------------------------------------
//-- Energy contract (the SPA's Settings panel)
//-- --------------------------------------------------------------------------

//-- The generation token of concurrent edits: every save or review through
//-- the API bumps it, the GET hands the current value to every open page,
//-- and a save carrying a stale token is refused before anything is
//-- written. The token is boot-local: after a restart every page re-reads
//-- it with the contract itself.
static uint32_t contractGeneration;

//-- Reads the complete request body (a candidate contract document, raw and
//-- not form-encoded) into the buffer. False when the body is larger than
//-- the buffer, arrives truncated or the socket fails mid-transfer.
static bool readBodyWhole(httpd_req_t* req, char* buffer, size_t bufferSize)
{
  int contentLength = req->content_len;

  if ((contentLength < 0) || ((size_t)contentLength >= bufferSize))
  {
    return false;
  }

  if (!recvBodyWhole(req, buffer, (size_t)contentLength))
  {
    return false;
  }

  buffer[contentLength] = '\0';
  return true;
}

//-- Appends one revision of the summary: its id, the effective-from text as
//-- written, the three plan ids and whether it is the revision in effect
//-- (active), still ahead (scheduled) or already superseded (past).
static void appendContractRevisionJson(stringBuilder* sb, const loggerContractRevision* revision,
                                       bool active, bool scheduled, bool past, bool deletable)
{
  sbAppendFmt(sb, "{\"id\":");
  sbAppendJsonString(sb, revision->id);
  sbAppendFmt(sb, ",\"effectiveFrom\":");
  sbAppendJsonString(sb, revision->hasEffectiveFrom ? revision->effectiveFromText : "");
  sbAppendFmt(sb, ",\"importPlan\":");
  sbAppendJsonString(sb, revision->importPlan);
  sbAppendFmt(sb, ",\"exportPlan\":");
  sbAppendJsonString(sb, revision->exportPlan);
  sbAppendFmt(sb, ",\"gasPlan\":");
  sbAppendJsonString(sb, revision->gasPlan);
  sbAppendFmt(sb, ",\"fromUnix\":%lld",
              (long long)(revision->hasEffectiveFrom ? revision->effectiveFromUnix : 0));
  sbAppendFmt(sb, ",\"removed\":%s,\"deletable\":%s", revision->removed ? "true" : "false",
              deletable ? "true" : "false");
  sbAppendFmt(sb, ",\"active\":%s,\"scheduled\":%s,\"past\":%s}", active ? "true" : "false",
              scheduled ? "true" : "false", past ? "true" : "false");
}

//-- Builds and serves the energyContract.ini download of the contract GET
//-- ?ini option: the stored document itself, the very bytes the POST
//-- consumes, under the file name it carries on the volume.
static esp_err_t sendContractIniDownload(httpd_req_t* req)
{
  char* ini = webAllocate(LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);

  if (ini == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  size_t iniLength = 0u;

  if (!loggerContractReadRaw(ini, LOGGER_CONTRACT_FILE_MAX_BYTES + 1u, &iniLength) ||
      (iniLength == 0u))
  {
    free(ini);
    return sendError(req, 404, "no contract document is stored on the volume");
  }

  httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"energyContract.ini\"");
  httpd_resp_set_type(req, "text/plain; charset=utf-8");

  LOGGER_LOGI(tag, "v3 contract served %u byte(s) as the energyContract.ini download",
              (unsigned)iniLength);

  esp_err_t result = httpd_resp_send(req, ini, (int)iniLength);
  free(ini);
  return result;
}

//-- The migration block of the contract GET: "review" while a preserved
//-- document awaits the operator, with the effective terms of both (import T1,
//-- T2, export T1, T2, gas, fixed costs per month) and that document.
static void appendContractMigrationJson(stringBuilder* sb)
{
  char* ini = webAllocate(LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);
  size_t length = 0u;
  bool failed = loggerContractMigrationFailed();
  bool review = !failed && loggerSettingsPricingMigrated() && (ini != NULL) &&
                loggerContractImportedRead(ini, LOGGER_CONTRACT_FILE_MAX_BYTES + 1u, &length);

  sbAppendFmt(sb, ",\"migration\":{\"state\":\"%s\"",
              failed ? "failed" : (review ? "review" : "none"));

  loggerContract* imported = review ? webAllocateZeroed(1u, sizeof(loggerContract)) : NULL;

  if (imported != NULL)
  {
    loggerContractParseResult parse;
    bool ok = (loggerContractParse(ini, length, imported, &parse) == ESP_OK) && parse.ok;
    int64_t now = (int64_t)time(NULL);
    loggerContractTerms terms[2];
    int future = 0;

    loggerContractLock();
    loggerContractTermsAt(loggerContractActive(), now, &terms[0]);
    loggerContractUnlock();
    loggerContractTermsAt(ok ? imported : NULL, now, &terms[1]);

    for (uint8_t index = 0; ok && (index < imported->revisionCount); index++)
    {
      future += (imported->revisions[index].hasEffectiveFrom &&
                 (imported->revisions[index].effectiveFromUnix > now))
                    ? 1
                    : 0;
    }

    static const char* const names[2] = {"live", "offered"};

    for (int side = 0; side < 2; side++)
    {
      sbAppendFmt(sb, ",\"%s\":[", names[side]);

      for (int index = 0; index < LOGGER_CONTRACT_TERMS; index++)
      {
        const char* separator = (index > 0) ? "," : "";

        if (isnan(terms[side].value[index]))
        {
          sbAppendFmt(sb, "%snull", separator);
        }
        else
        {
          sbAppendFmt(sb, "%s%.6f", separator, terms[side].value[index]);
        }
      }

      sbAppend(sb, "]");
    }

    sbAppendFmt(sb, ",\"valid\":%s,\"futureRevisions\":%d,\"ini\":", ok ? "true" : "false", future);
    sbAppendJsonString(sb, ini);
    free(imported);
  }

  sbAppend(sb, "}");
  free(ini);
}

//-- The GET: the stored document raw, its parse verdict, the activation
//-- state and the revision summary. A document edited on the volume behind
//-- the firmware's back is reported as it stands on the volume (the verdict
//-- of this very parse), while "installed" names the model the pricing
//-- runs on. The optional ?ini option serves the stored document itself as
//-- the energyContract.ini download instead of the JSON frame.
static esp_err_t handleApiV3ContractGet(httpd_req_t* req)
{
  const char* query = strchr(req->uri, '?');

  if ((query != NULL) && queryHasFlag(query + 1, "ini"))
  {
    return sendContractIniDownload(req);
  }

  char* json = webAllocate(WEB_CONTRACT_JSON_BYTES);

  if (json == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  stringBuilder sb;
  sbInit(&sb, json, WEB_CONTRACT_JSON_BYTES);

  //-- The stored document, raw (empty when none is on the volume).
  char* ini = webAllocate(LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);
  size_t iniLength = 0u;
  bool haveIni = loggerContractReadRaw(ini, LOGGER_CONTRACT_FILE_MAX_BYTES + 1u, &iniLength);

  if (!haveIni)
  {
    ini[0] = '\0';
    iniLength = 0u;
  }

  sbAppendFmt(&sb, "{\"type\":\"contract\",\"installed\":%s,\"generation\":%lu,",
              loggerContractInstalled() ? "true" : "false", (unsigned long)contractGeneration);

  sbAppendFmt(&sb, "\"ini\":");
  sbAppendJsonString(&sb, ini);

  //-- The parse verdict of the document as it stands on the volume.
  sbAppendFmt(&sb, ",\"parse\":");

  loggerContract* model = NULL;
  loggerContractParseResult parse;
  memset(&parse, 0, sizeof parse);
  bool haveVerdict = false;

  if (haveIni && (iniLength > 0u))
  {
    model = webAllocateZeroed(1u, sizeof(loggerContract));

    if (model != NULL)
    {
      esp_err_t parsed = loggerContractParse(ini, iniLength, model, &parse);

      if (parsed == ESP_OK)
      {
        haveVerdict = true;
      }
      else
      {
        free(model);
        model = NULL;
      }
    }
  }

  if (haveVerdict)
  {
    sbAppendFmt(&sb, "{\"ok\":%s,\"line\":%u,", parse.ok ? "true" : "false", (unsigned)parse.line);
    sbAppendFmt(&sb, "\"problem\":");
    sbAppendJsonString(&sb, parse.problem);
    sbAppend(&sb, "}");
  }
  else
  {
    sbAppend(&sb, "{\"ok\":false,\"line\":0,\"problem\":\"the document could not be read\"}");
  }

  //-- The activation state beside the file.
  loggerContractState state;
  loggerContractLoadState(&state);
  sbAppendFmt(&sb, ",\"state\":{\"activeRevision\":");
  sbAppendJsonString(&sb, state.activeRevision);
  sbAppendFmt(&sb, ",\"watermarkUnix\":%lld}", (long long)state.watermarkUnix);

  //-- The revision summary of the parsed document.
  sbAppend(&sb, ",\"revisions\":[");

  if (haveVerdict && parse.ok && (model != NULL))
  {
    const loggerContractRevision* active =
        loggerContractActiveRevisionAt(model, (int64_t)time(NULL));

    for (uint8_t index = 0; index < model->revisionCount; index++)
    {
      const loggerContractRevision* revision = &model->revisions[index];
      bool isActive = (revision == active);
      bool isScheduled =
          revision->hasEffectiveFrom && (revision->effectiveFromUnix > (int64_t)time(NULL));
      bool isPast =
          revision->hasEffectiveFrom && (revision->effectiveFromUnix <= (int64_t)time(NULL));

      if (index > 0)
      {
        sbAppend(&sb, ",");
      }

      bool deletable = loggerTariffsClockSynced() &&
                       loggerContractRevisionDeletable(model, revision->id, (int64_t)time(NULL));
      appendContractRevisionJson(&sb, revision, isActive, isScheduled, isPast, deletable);
    }
  }

  sbAppend(&sb, "]");
  appendContractMigrationJson(&sb);
  sbAppend(&sb, "}");

  if (sb.overflow)
  {
    LOGGER_LOGE(tag, "contract json overflow");
  }

  free(ini);
  free(model);

  esp_err_t result = sendJson(req, json);
  free(json);
  return result;
}

//-- The revision id of the stored document that a candidate would drop, copied
//-- into missing; empty when it keeps them all or no valid document is stored.
static void findDroppedRevision(const loggerContract* candidate, char* missing, size_t missingSize)
{
  char* ini = webAllocate(LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);
  loggerContract* stored = webAllocateZeroed(1u, sizeof(loggerContract));
  loggerContractParseResult parse;
  size_t length = 0u;
  missing[0] = '\0';

  if ((ini != NULL) && (stored != NULL) &&
      loggerContractReadRaw(ini, LOGGER_CONTRACT_FILE_MAX_BYTES + 1u, &length) &&
      (loggerContractParse(ini, length, stored, &parse) == ESP_OK) && parse.ok)
  {
    const char* id = loggerContractMissingRevision(stored, candidate);

    if (id != NULL)
    {
      snprintf(missing, missingSize, "%s", id);
    }
  }

  free(stored);
  free(ini);
}

//-- The answer of a save that the retention rule refuses.
static esp_err_t sendProtectedRevision(httpd_req_t* req, const char* id)
{
  char message[160];
  snprintf(message, sizeof message,
           "revision '%s' must stay: it took effect and has not ended at least one year ago", id);
  return sendError(req, 409, message);
}

//-- Writes a validated model and lets everything that depends on it follow.
//-- ESP_ERR_NOT_ALLOWED names the protected revision in kept.
static esp_err_t installContract(const loggerContract* model, char* kept, size_t keptSize)
{
  esp_err_t saved = loggerContractSaveOperator(model, (int64_t)time(NULL), kept, keptSize);

  if (saved != ESP_OK)
  {
    LOGGER_LOGE(tag, "contract save failed: %s", esp_err_to_name(saved));
    return saved;
  }

  //-- A contract the operator saves is authoritative: the legacy settings no
  //-- longer migrate over it.
  (void)loggerSettingsSetPricingMigrated();

  //-- The activation state follows the saved document.
  loggerContractState state;
  loggerContractLoadState(&state);
  const loggerContractRevision* active = loggerContractActiveRevisionAt(model, (int64_t)time(NULL));

  if (active != NULL)
  {
    strcpy(state.activeRevision, active->id);
  }

  state.watermarkUnix = (int64_t)time(NULL);
  loggerContractSaveState(&state);

  //-- The pricing worker swaps in the saved document at its next
  //-- reading-queue drain: readings queued before this save were priced
  //-- against the model they arrived under, and readings after it resolve
  //-- against the new revisions (by measurement time, so a revision that
  //-- starts now never rewrites earlier history).
  loggerTariffsPricingRequestReload();

  contractGeneration++;

  LOGGER_LOGI(tag, "contract saved through the web page (generation %lu, revision '%s')",
              (unsigned long)contractGeneration, state.activeRevision);
  return ESP_OK;
}

//-- The answer of a successful change: the new generation token.
static esp_err_t sendContractGeneration(httpd_req_t* req)
{
  char answer[96];
  snprintf(answer, sizeof answer, "{\"ok\":true,\"generation\":%lu}",
           (unsigned long)contractGeneration);
  return sendJson(req, answer);
}

//-- True when the query carries the current generation token.
static bool contractGenerationMatches(const char* text)
{
  char* end = NULL;
  unsigned long claimed = strtoul(text, &end, 10);

  return (end != text) && (*end == '\0') && (claimed <= 0xFFFFFFFFu) &&
         ((uint32_t)claimed == contractGeneration);
}

//-- The POST: with ?validateOnly=1 the body is parsed and the verdict
//-- answered without touching anything (the SPA's validation preview, no
//-- generation needed); without it the generation must match the current
//-- token, the document must parse whole and keep every revision (unless
//-- ?replace=1 confirms an import), and only then is it written
//-- atomically (last-known-good kept beside it) and installed. The
//-- activation state follows the save: the revision in effect and the
//-- watermark the pricing has caught up to.
static esp_err_t handleApiV3ContractPost(httpd_req_t* req)
{
  const char* query = strchr(req->uri, '?');
  char generationText[16] = {0};
  char validateText[8] = {0};
  char replaceText[8] = {0};

  if (query != NULL)
  {
    formGet(query + 1, "replace", replaceText, sizeof replaceText);
    formGet(query + 1, "generation", generationText, sizeof generationText);
    formGet(query + 1, "validateOnly", validateText, sizeof validateText);
  }

  bool validateOnly = (validateText[0] == '1');

  if (!validateOnly && (generationText[0] == '\0'))
  {
    return sendError(req, 400, "the save needs the generation token");
  }

  //-- The document buffer (16 KiB + 64) is far larger than the httpd task
  //-- stack: it lives on the PSRAM-preferred heap like the GET's json and
  //-- ini buffers. A stack array here overflowed the task on the first write
  //-- and took the whole device down with it.
  char* body = webAllocate(WEB_CONTRACT_BODY_MAX);

  if (body == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  if (!readBodyWhole(req, body, WEB_CONTRACT_BODY_MAX))
  {
    free(body);
    return sendError(req, 400, "cannot read the document");
  }

  loggerContract* model = webAllocateZeroed(1u, sizeof(loggerContract));

  if (model == NULL)
  {
    free(body);
    return sendError(req, 500, "out of memory");
  }

  loggerContractParseResult parse;
  esp_err_t parsed = loggerContractParse(body, strlen(body), model, &parse);

  if (parsed != ESP_OK)
  {
    free(model);
    free(body);
    return sendError(req, 500, esp_err_to_name(parsed));
  }

  if (!parse.ok)
  {
    //-- The validation preview and the save answer the same verdict shape.
    char* verdict = webAllocate(256);

    if (verdict == NULL)
    {
      free(model);
      return sendError(req, 500, "out of memory");
    }

    stringBuilder sb;
    sbInit(&sb, verdict, 256);
    sbAppendFmt(&sb, "{\"ok\":false,\"line\":%u,", (unsigned)parse.line);
    sbAppendFmt(&sb, "\"problem\":");
    sbAppendJsonString(&sb, parse.problem);
    sbAppend(&sb, "}");

    free(model);
    free(body);
    esp_err_t result = sendJson(req, verdict);
    free(verdict);
    return result;
  }

  if (validateOnly)
  {
    free(model);
    free(body);
    return sendJson(req, "{\"ok\":true}");
  }

  //-- The concurrent-edit check: a stale token means another page saved
  //-- since this one loaded, and this document must not overwrite that
  //-- work silently.
  if (!contractGenerationMatches(generationText))
  {
    free(model);
    free(body);
    return sendError(req, 409, "the contract was changed since this page loaded");
  }

  //-- A save never removes a revision: that is the retention-checked delete
  //-- action, or an import the operator confirmed as a replacement.
  if (replaceText[0] != '1')
  {
    char missing[LOGGER_CONTRACT_ID_MAX];
    findDroppedRevision(model, missing, sizeof missing);

    if (missing[0] != '\0')
    {
      char message[128];
      snprintf(message, sizeof message, "the document drops revision '%s'", missing);
      free(model);
      free(body);
      return sendError(req, 409, message);
    }
  }

  char kept[LOGGER_CONTRACT_ID_MAX];
  esp_err_t saved = installContract(model, kept, sizeof kept);
  free(model);
  free(body);

  if (saved == ESP_ERR_NOT_ALLOWED)
  {
    return sendProtectedRevision(req, kept);
  }

  if (saved != ESP_OK)
  {
    return sendError(req, 500, "the contract could not be written");
  }

  loggerControlConsoleEvent(LOGGER_VERBOSE_EVENTS, LOGGER_CONSOLE_EVENT,
                            "api: energy contract saved via the web page");
  return sendContractGeneration(req);
}

//-- Removes one scheduled or historical revision (?revision=ID&generation=N)
//-- under the retention rule. Stored amounts are not touched.
static esp_err_t handleApiV3ContractDeletePost(httpd_req_t* req)
{
  const char* query = strchr(req->uri, '?');
  char generationText[16] = {0};
  char revisionId[LOGGER_CONTRACT_ID_MAX] = {0};

  if (query != NULL)
  {
    formGet(query + 1, "generation", generationText, sizeof generationText);
    formGet(query + 1, "revision", revisionId, sizeof revisionId);
  }

  if (revisionId[0] == '\0')
  {
    return sendError(req, 400, "the revision id is missing");
  }

  if (!contractGenerationMatches(generationText))
  {
    return sendError(req, 409, "the contract was changed since this page loaded");
  }

  if (!loggerTariffsClockSynced())
  {
    return sendError(req, 409, "the clock is not synchronised");
  }

  char* ini = webAllocate(LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);
  loggerContract* model = webAllocateZeroed(1u, sizeof(loggerContract));
  loggerContractParseResult parse;
  size_t length = 0u;
  int status = 0;
  const char* problem = NULL;

  if ((ini == NULL) || (model == NULL))
  {
    status = 500;
    problem = "out of memory";
  }
  else if (!loggerContractReadRaw(ini, LOGGER_CONTRACT_FILE_MAX_BYTES + 1u, &length) ||
           (loggerContractParse(ini, length, model, &parse) != ESP_OK) || !parse.ok)
  {
    status = 409;
    problem = "there is no valid contract";
  }
  else
  {
    esp_err_t removed = loggerContractDeleteRevision(model, revisionId, (int64_t)time(NULL));

    if (removed != ESP_OK)
    {
      status = (removed == ESP_ERR_NOT_FOUND) ? 404 : 409;
      problem =
          (removed == ESP_ERR_NOT_FOUND)
              ? "no such revision"
              : "only a scheduled revision or one that ended at least one year ago can be deleted";
    }
    else
    {
      //-- The result must still be a valid document before it replaces one.
      int written = loggerContractWrite(model, ini, LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);

      char kept[LOGGER_CONTRACT_ID_MAX];

      if ((written <= 0) || (loggerContractParse(ini, (size_t)written, model, &parse) != ESP_OK) ||
          !parse.ok || (installContract(model, kept, sizeof kept) != ESP_OK))
      {
        status = 500;
        problem = "the contract could not be written";
      }
    }
  }

  free(model);
  free(ini);

  if (problem != NULL)
  {
    return sendError(req, status, problem);
  }

  loggerEventsLog("contract", "revision deleted");
  return sendContractGeneration(req);
}

//-- Ends the migration review (?action=accept|dismiss&generation=N). Accept
//-- makes the preserved document the contract; it prices what is measured from
//-- now on, stored amounts stay. Either way the file is kept as
//-- energyContract.original.ini.
static esp_err_t handleApiV3ContractMigrationPost(httpd_req_t* req)
{
  const char* query = strchr(req->uri, '?');
  char generationText[16] = {0};
  char action[8] = {0};

  if (query != NULL)
  {
    formGet(query + 1, "generation", generationText, sizeof generationText);
    formGet(query + 1, "action", action, sizeof action);
  }

  bool accept = (strcmp(action, "accept") == 0);

  if (!accept && (strcmp(action, "dismiss") != 0))
  {
    return sendError(req, 400, "the action must be accept or dismiss");
  }

  char* end = NULL;
  unsigned long claimed = strtoul(generationText, &end, 10);

  if ((end == generationText) || (*end != '\0') || (claimed > 0xFFFFFFFFu) ||
      ((uint32_t)claimed != contractGeneration))
  {
    return sendError(req, 409, "the contract was changed since this page loaded");
  }

  char* ini = webAllocate(LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);
  size_t length = 0u;

  if (ini == NULL)
  {
    return sendError(req, 500, "out of memory");
  }

  if (!loggerSettingsPricingMigrated() ||
      !loggerContractImportedRead(ini, LOGGER_CONTRACT_FILE_MAX_BYTES + 1u, &length))
  {
    free(ini);
    return sendError(req, 409, "there is no imported contract to review");
  }

  if (accept)
  {
    loggerContract* model = webAllocateZeroed(1u, sizeof(loggerContract));
    loggerContractParseResult parse;

    if (model == NULL)
    {
      free(ini);
      return sendError(req, 500, "out of memory");
    }

    bool ok = (loggerContractParse(ini, length, model, &parse) == ESP_OK) && parse.ok;
    char kept[LOGGER_CONTRACT_ID_MAX];
    esp_err_t saved = ok ? loggerContractSaveOperator(model, (int64_t)time(NULL), kept, sizeof kept)
                         : ESP_ERR_INVALID_ARG;
    free(model);

    if (saved == ESP_ERR_NOT_ALLOWED)
    {
      free(ini);
      return sendProtectedRevision(req, kept);
    }

    if (saved != ESP_OK)
    {
      free(ini);
      return sendError(req, ok ? 500 : 400,
                       ok ? "the contract could not be written"
                          : "the imported document does not validate");
    }
  }

  free(ini);

  if (loggerContractImportedResolve() != ESP_OK)
  {
    return sendError(req, 500, "the imported document could not be renamed");
  }

  if (accept)
  {
    loggerTariffsPricingRequestReload();
    loggerEventsLog("contract", "imported contract accepted");
  }

  contractGeneration++;

  char answer[96];
  snprintf(answer, sizeof answer, "{\"ok\":true,\"generation\":%lu}",
           (unsigned long)contractGeneration);
  return sendJson(req, answer);
}

//-- --------------------------------------------------------------------------
//-- Contract help documents (the SPA's [Help] button)
//-- --------------------------------------------------------------------------

//-- The largest help document the endpoint serves from the volume (the
//-- embedded defaults are far below it; a larger volume file is refused and
//-- the built-in text stands).
#define WEB_HELP_MAX_BYTES (32u * 1024u)

//-- The help texts earlier firmware put on the volume (size and FNV-1a). Such a
//-- copy is not a customisation and must not hide the text of this firmware.
static bool isShippedHelpCopy(const char* text, size_t length)
{
  static const struct
  {
    uint32_t size;
    uint32_t hash;
  } shipped[] = {
      {16385u, 0x208fd85du}, {16448u, 0x712e95b1u}, {16501u, 0x5e66fd44u}, {16503u, 0x86c4e93cu},
      {17839u, 0xd3d28c98u}, {17944u, 0xce971540u}, {18005u, 0x1f32d422u}, {18007u, 0xef15cd46u},
      {15320u, 0xeb805bf0u}, {16841u, 0x3bd956e1u},
  };
  uint32_t hash = 0x811C9DC5u;

  for (size_t position = 0; position < length; position++)
  {
    hash = (hash ^ (uint8_t)text[position]) * 0x01000193u;
  }

  for (size_t index = 0; index < (sizeof shipped / sizeof shipped[0]); index++)
  {
    if ((shipped[index].size == length) && (shipped[index].hash == hash))
    {
      return true;
    }
  }

  return false;
}

//-- The GET: ?doc=contractHelp_en|contractHelp_nl answers the contract help
//-- document as markdown. The storage volume copy wins when the volume
//-- carries one (the operator uploads it through the SMB share to customise
//-- the text); the built-in embedded default stands while the volume holds
//-- no file of its own. An unknown document name is refused.
static esp_err_t handleApiV3HelpGet(httpd_req_t* req)
{
  const char* query = strchr(req->uri, '?');
  char docText[32] = {0};

  if ((query == NULL) || !formGet(query + 1, "doc", docText, sizeof docText))
  {
    return sendError(req, 400, "the help document name is missing (?doc=contractHelp_en)");
  }

  const char* start;
  const char* end;

  if (strcmp(docText, "contractHelp_en") == 0)
  {
    start = contractHelpEnStart;
    end = contractHelpEnEnd;
  }
  else if (strcmp(docText, "contractHelp_nl") == 0)
  {
    start = contractHelpNlStart;
    end = contractHelpNlEnd;
  }
  else
  {
    return sendError(req, 400, "unknown help document");
  }

  //-- The volume copy first: uploading contractHelp_en.md / contractHelp_nl.md
  //-- to the volume root through the SMB share replaces the built-in text.
  //-- A file that cannot be read (or is larger than the bound) falls back to
  //-- the embedded default.
  const char* mountPoint = loggerStoreMountPoint();

  if (mountPoint != NULL)
  {
    char path[160];
    snprintf(path, sizeof path, "%s/%s.md", mountPoint, docText);

    FILE* file = fopen(path, "rb");

    if (file != NULL)
    {
      fseek(file, 0, SEEK_END);
      long fileSize = ftell(file);
      fseek(file, 0, SEEK_SET);

      if ((fileSize >= 0) && ((size_t)fileSize <= WEB_HELP_MAX_BYTES))
      {
        char* text = webAllocate((size_t)fileSize + 1u);

        if (text != NULL)
        {
          size_t readBytes = fread(text, 1, (size_t)fileSize, file);
          text[readBytes] = '\0';
          fclose(file);

          if (isShippedHelpCopy(text, readBytes))
          {
            free(text);
            return sendAsset(req, start, end, "text/markdown; charset=utf-8");
          }

          httpd_resp_set_hdr(req, "Cache-Control", "no-store");
          httpd_resp_set_type(req, "text/markdown; charset=utf-8");

          esp_err_t result = httpd_resp_send(req, text, (ssize_t)readBytes);
          free(text);
          return result;
        }
      }

      fclose(file);
      LOGGER_LOGW(tag,
                  "help document %s.md on the volume could not be read, the built-in text stands",
                  docText);
    }
  }

  return sendAsset(req, start, end, "text/markdown; charset=utf-8");
}

//-- --------------------------------------------------------------------------
//-- Server lifecycle
//-- --------------------------------------------------------------------------

typedef esp_err_t (*webRequestHandler)(httpd_req_t*);

//-- Compare a Host or Origin value with one device hostname/address. The value
//-- may carry a scheme and a port; both are ignored for this comparison.
static bool hostValueMatches(const char* value, const char* expected)
{
  if ((value == NULL) || (expected == NULL) || (expected[0] == '\0'))
  {
    return false;
  }

  const char* start = value;
  const char* scheme = strstr(start, "://");

  if (scheme != NULL)
  {
    start = scheme + 3;
  }

  const char* end = start;

  while ((*end != '\0') && (*end != '/') && (*end != '?') && (*end != '#'))
  {
    end++;
  }

  size_t length = (size_t)(end - start);

  if (length == 0u)
  {
    return false;
  }

  if (start[0] == '[')
  {
    const char* close = memchr(start, ']', length);

    if (close != NULL)
    {
      length = (size_t)(close - start) + 1u;
    }
  }
  else
  {
    const char* colon = memchr(start, ':', length);

    if (colon != NULL)
    {
      length = (size_t)(colon - start);
    }
  }

  //-- "name.local." is the fully qualified spelling of "name.local".
  if ((length > 1u) && (start[length - 1u] == '.'))
  {
    length--;
  }

  return (strlen(expected) == length) && (strncasecmp(start, expected, length) == 0);
}

//-- True when a Host or Origin value names this device: its address, its
//-- hostname, or the hostname under a suffix that only a local network can
//-- resolve. A public domain never matches, which keeps DNS rebinding out.
static bool hostNamesDevice(const char* value, const char* deviceIp, const char* hostname)
{
  static const char* const localSuffixes[] = {
      ".local", ".lan", ".home", ".home.arpa", ".fritz.box", ".localdomain", ".internal"};

  if (hostValueMatches(value, deviceIp) || hostValueMatches(value, hostname))
  {
    return true;
  }

  for (size_t index = 0u; index < (sizeof localSuffixes / sizeof localSuffixes[0]); index++)
  {
    char name[LOGGER_HOSTNAME_MAX + 16];
    snprintf(name, sizeof name, "%s%s", hostname, localSuffixes[index]);

    if (hostValueMatches(value, name))
    {
      return true;
    }
  }

  return false;
}

//-- A request is allowed only when Host names this device and, when present,
//-- Origin names the same device. This blocks DNS rebinding and cross-origin
//-- driving of the unauthenticated LAN API without requiring a login.
static bool webRequestAllowed(httpd_req_t* req)
{
  char host[256];

  if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof host) != ESP_OK)
  {
    return false;
  }

  char deviceIp[16] = "";
  char deviceHostname[LOGGER_HOSTNAME_MAX] = "";
  esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

  if (station != NULL)
  {
    esp_netif_ip_info_t ipInfo;

    if ((esp_netif_get_ip_info(station, &ipInfo) == ESP_OK) && (ipInfo.ip.addr != 0u))
    {
      struct in_addr address;
      address.s_addr = ipInfo.ip.addr;
      (void)inet_ntop(AF_INET, &address, deviceIp, sizeof deviceIp);
    }

    const char* current = NULL;

    if ((esp_netif_get_hostname(station, &current) == ESP_OK) && (current != NULL) &&
        (current[0] != '\0'))
    {
      snprintf(deviceHostname, sizeof deviceHostname, "%s", current);
    }
  }

  if (deviceHostname[0] == '\0')
  {
    snprintf(deviceHostname, sizeof deviceHostname, "dsmrlogger");
  }

  bool hostOk = hostNamesDevice(host, deviceIp, deviceHostname);

  if (!hostOk)
  {
    LOGGER_LOGW(tag, "web request refused: Host does not name this device");
    return false;
  }

  char origin[256];
  esp_err_t originResult = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof origin);

  if (originResult == ESP_OK)
  {
    bool originOk = hostNamesDevice(origin, deviceIp, deviceHostname);

    if (!originOk)
    {
      LOGGER_LOGW(tag, "web request refused: Origin does not name this device");
      return false;
    }
  }
  else if (originResult != ESP_ERR_NOT_FOUND)
  {
    return false;
  }

  return true;
}

static esp_err_t guardedRequestHandler(httpd_req_t* req)
{
  webRequestHandler original = (webRequestHandler)req->user_ctx;

  if (original == NULL)
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (!webRequestAllowed(req))
  {
    return sendError(req, 403, "forbidden host/origin");
  }

  return original(req);
}

static esp_err_t webSocketPreHandshake(httpd_req_t* req)
{
  if (!webRequestAllowed(req))
  {
    LOGGER_LOGW(tag, "websocket handshake refused: host/origin mismatch");
    return ESP_FAIL;
  }

  return ESP_OK;
}

static esp_err_t registerUri(httpd_handle_t handle, const char* uri, httpd_method_t method,
                             bool isWebSocket, esp_err_t (*handler)(httpd_req_t*))
{
  httpd_uri_t uriHandler;
  memset(&uriHandler, 0, sizeof uriHandler);
  uriHandler.uri = uri;
  uriHandler.method = method;
  uriHandler.handler = isWebSocket ? handler : guardedRequestHandler;
  uriHandler.user_ctx = isWebSocket ? NULL : (void*)handler;
  uriHandler.is_websocket = isWebSocket;

  if (isWebSocket)
  {
    uriHandler.ws_pre_handshake_cb = webSocketPreHandshake;
  }

  esp_err_t result = httpd_register_uri_handler(handle, &uriHandler);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "registering %s failed: %s", uri, esp_err_to_name(result));
  }

  return result;
}

esp_err_t loggerWebStart(void)
{
  if (server != NULL)
  {
    return ESP_OK;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();

  //-- Room for every URI below with headroom: the assets, the v2 API, the
  //-- /api/v3 data endpoints and the single /ws handler.
  config.max_uri_handlers = 38;

  //-- A single page load opens roughly five concurrent sockets; the default
  //-- of four was already too tight for one browser (see the sizing note in
  //-- sdkconfig.defaults). The telnet console and SNTP share the LWIP pool.
  config.max_open_sockets = 8;

  //-- Drop dead peers instead of leaving them in the fixed socket pool.
  config.keep_alive_enable = true;
  config.keep_alive_idle = 30;
  config.keep_alive_interval = 5;
  config.keep_alive_count = 3;
  config.recv_wait_timeout = WEB_RECV_WAIT_TIMEOUT_S;

  //-- WebSocket command handling builds the telegram detail JSON (nested
  //-- string builders plus vsnprintf) on the httpd task stack: the 4 KB
  //-- default overflows there, which silently killed the whole web server
  //-- (dropped telegrams and details, blank panes). The Show RingFile answer
  //-- also drives ring_file_store from this task, and the component
  //-- documents at least 8 KB of stack for any task using it; 10 KB covers
  //-- both paths with headroom.
  config.stack_size = 10240;

  //-- Purge idle ordinary clients when the socket pool is full. wsClientAdd and
  //-- wsSendToClient refresh the control WebSocket so it stays protected.
  config.lru_purge_enable = true;

  //-- Clears the web control slot and the /ws table when a socket closes.
  config.open_fn = webOpenFn;
  config.close_fn = webCloseFn;

  esp_err_t result = httpd_start(&server, &config);

  if (result != ESP_OK)
  {
    LOGGER_LOGE(tag, "starting http server failed: %s", esp_err_to_name(result));
    return result;
  }

  wsClientsInit();
  wsPushedAcceptedCount = 0u;
  wsPushedPowerSequence = 0u;
  loggerControlRegisterEvict(LOGGER_CONTROL_WEB, webEvictCallback);

  registerUri(server, "/", HTTP_GET, false, handleRoot);
  registerUri(server, "/app.js", HTTP_GET, false, handleAppJs);
  registerUri(server, "/style.css", HTTP_GET, false, handleStyleCss);
  registerUri(server, "/favicon.ico", HTTP_GET, false, handleFavicon);

  //-- The whole API lives under /api/v3/: everything the console and the
  //-- SPA can request is a plain GET here (the two SPA actions are POSTs).
  //-- There is deliberately no unversioned /api/ surface: an API version 4
  //-- can then introduce its own syntax without an unversioned layer beside
  //-- it. The frames are URI-agnostic, so several v3 routes re-enter the
  //-- shared builders' handlers.
  registerUri(server, "/api/v3", HTTP_GET, false, handleApiV3IndexGet);
  registerUri(server, "/api/v3/config", HTTP_GET, false, handleConfigGet);
  registerUri(server, "/api/v3/config", HTTP_POST, false, handleConfigSave);
  registerUri(server, "/api/v3/status", HTTP_GET, false, handleApiV3StatusGet);
  registerUri(server, "/api/v3/version", HTTP_GET, false, handleApiV3VersionGet);
  registerUri(server, "/api/v3/device", HTTP_GET, false, handleApiV3DeviceGet);
  registerUri(server, "/api/v3/telegram", HTTP_GET, false, handleApiV3TelegramGet);
  registerUri(server, "/api/v3/raw", HTTP_GET, false, handleApiV3RawGet);
  registerUri(server, "/api/v3/power", HTTP_GET, false, handlePowerGet);
  registerUri(server, "/api/v3/ringfile", HTTP_GET, false, handleRingFileGet);
  registerUri(server, "/api/v3/events", HTTP_GET, false, handleEventsGet);
  registerUri(server, "/api/v3/coredump", HTTP_GET, false, handleApiV3CoredumpGet);
  //-- The ring file upload (issue #93): the POST replaces one ring file with
  // an uploaded complete copy (the raw body is the whole .rfs file).
  registerUri(server, "/api/v3/ringfile", HTTP_POST, false, handleRingUploadPost);
  registerUri(server, "/api/v3/graph", HTTP_GET, false, handleGraphGet);
  registerUri(server, "/api/v3/actualgraph", HTTP_GET, false, handleActualGraphGet);
  registerUri(server, "/api/v3/store", HTTP_GET, false, handleApiV3StoreGet);
  registerUri(server, "/api/v3/csv", HTTP_GET, false, handleApiV3CsvGet);
  registerUri(server, "/api/v3/csv", HTTP_POST, false, handleApiV3CsvPost);
  registerUri(server, "/api/v3/view", HTTP_POST, false, handleViewReport);

  //-- The RFS history editor (the SPA's Edit view): the bounded typed SPA
  //-- API over the store's editor snapshot and single-transaction Save.
  registerUri(server, "/api/v3/ringedit", HTTP_GET, false, handleRingEditGet);
  registerUri(server, "/api/v3/ringedit", HTTP_POST, false, handleRingEditPost);

  //-- The dynamic electricity tariffs: the POST accepts the shared
  //-- schedule document, the GET answers the active interval or an
  //-- aggregated walk of the stored ones (README: Dynamic electricity
  //-- tariffs).
  registerUri(server, "/api/v3/tariffs", HTTP_GET, false, handleTariffsElectricityGet);
  registerUri(server, "/api/v3/newTariffs", HTTP_POST, false, handleTariffsElectricityPost);

  //-- The energy contract: the GET answers the stored document with its
  //-- parse verdict and activation state, the POST validates a candidate
  //-- (?validateOnly=1) or saves it (?generation=N), the migration action
  //-- accepts or dismisses the preserved document.
  registerUri(server, "/api/v3/contract", HTTP_GET, false, handleApiV3ContractGet);
  registerUri(server, "/api/v3/contract", HTTP_POST, false, handleApiV3ContractPost);
  registerUri(server, "/api/v3/contract/migration", HTTP_POST, false,
              handleApiV3ContractMigrationPost);
  registerUri(server, "/api/v3/contract/delete", HTTP_POST, false, handleApiV3ContractDeletePost);
  registerUri(server, "/api/v3/help", HTTP_GET, false, handleApiV3HelpGet);

  registerUri(server, "/ws", HTTP_GET, true, handleWebSocket);

  if (wsPushTask == NULL)
  {
    BaseType_t created = xTaskCreate(wsPushTaskLoop, "wsPush", WS_PUSH_TASK_STACK_BYTES, NULL,
                                     WS_PUSH_TASK_PRIORITY, &wsPushTask);

    if (created != pdPASS)
    {
      LOGGER_LOGE(tag, "could not create the websocket push task");
      wsPushTask = NULL;
    }
  }

  LOGGER_LOGI(tag, "serving SPA, API and WebSocket on port %d", config.server_port);
  return ESP_OK;
}

bool loggerWebIsRunning(void)
{
  return server != NULL;
}

void loggerWebSetSettingsSavedCallback(loggerWebSettingsSavedCb callback)
{
  settingsSavedCallback = callback;
}
