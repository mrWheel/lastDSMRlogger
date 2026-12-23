// lastDSMRlogger SPA
// Date: 2026-11-25 · Build: 39
//
// Views share one page and are listed in the VIEWS registry: the tab bar
// (an iOS-style segmented control) is built from it, so a new feature only
// needs one registry entry plus a matching section in index.html and a
// command on the device (the API view needs no device command: it fetches
// the published endpoint index over plain HTTP instead — see its refresh
// hook). Every registry entry also carries a bar group: the logger bar shows
// the feature views and ends with [System], the system bar shows the
// settings views (Settings, Show RingFile, Events, Edit, Tariffs, API) and ends with
// [Back], which returns to the logger screen last shown. Every bar is named
// by a macOS-style leading caption ("Logger:" / "System:"). The realtime
// Phase Load view opens first (at every start and reload of the page).
// All dynamic data travels over one WebSocket at /ws: the
// device pushes status, the telegram list and the realtime power frame, the
// browser sends form-urlencoded commands (cmd=config, cmd=save,
// cmd=telegram, cmd=raw, cmd=view, cmd=telegrams, cmd=power,
// cmd=ringfile, cmd=graph&ring=hours|days|months, cmd=actualgraph,
// cmd=sync, cmd=restart — the system bar's [Restart] button). Raw telegram
// bytes arrive as a binary frame
// behind their JSON header. Every rendering path uses textContent so
// telegram text is never interpreted as HTML. The active screen name is
// reported to the device so the on-device debug lines show what the browser
// is displaying. If the link drops, the client reconnects and re-requests
// what the current view needs. Only one browser page holds the web control
// slot at a time (the telnet console has its own slot and never displaces a
// page): when another browser page claims control, the device sends a
// "takenover" message and closes this socket; the page then
// shows its takeover popup (no auto-reconnect, or control would bounce back
// on its own) and the Take back control button reloads the page so its
// first frame claims control again.

"use strict";

const state =
{
  // The realtime Phase Load view opens first (at every start and reload).
  screen: "power",
  // Which tab bar the header shows: "logger" (feature views + System) or
  // "system" (settings views + Back).
  bar: "logger",
  // The logger-group view shown before the system bar opened: the Back
  // button restores this screen.
  lastLoggerView: "power",
  config: null,
  selectedSeq: null,
  latestSeq: null,
  // Live follow is on from the start: the newest accepted telegram is shown
  // until the user freezes the pane with Pause (the button then reads Show).
  followLatest: true,
  pendingRawSeq: null,
  ws: null,
  wsReady: false,
  // True once the device reports that another browser page took control: the
  // popup is open and the auto-reconnect loop must stay halted until the
  // user presses Take back control (which reloads the page).
  controlHalted: false,
  // Anti ping-pong guard: a session that is closed again within seconds of
  // opening (three times in a row) means control keeps moving to a browser
  // page that never halts — typically a stale page running an app.js older than
  // the takeover popup, which reconnects and re-claims forever. The page
  // then stops retrying and hands the decision to the user through the
  // takeover popup. A moment of real traffic resets the streak.
  wsOpenedAt: 0,
  rapidCloseStreak: 0,
  // The [Restart] flow of the system bar: restartSyncPending waits for the
  // device's sync answer before the restart popup opens, restartSent marks
  // the reboot command on its way (see startRestartFlow).
  restartSyncPending: false,
  restartSent: false,
  // The [Sync] flow of the system bar: syncFlowRing names the ring file whose
  // sync answer is awaited ("" when no sync walk runs); each answer lifts
  // that file's popup and moves on to the next ring (see startSyncFlow).
  syncFlowRing: "",
  lastStatus: null,
  powerLastSeq: null,
  powerHistory: [],
  // The MQTT password never travels from the device (security rule): the
  // field is never prefilled and stays empty until the operator types a new
  // password. Only then does a save carry the mqttPassword field at all;
  // while untouched, the device keeps the stored password.
  mqttPasswordChanged: false,
};

const WS_RAPID_CLOSE_MS = 3000;
const WS_RAPID_CLOSE_LIMIT = 3;

// One entry per feature view: the tab bar and the view switching are driven
// by this registry. To add a feature: add an entry here, add a matching
// <section class="card" hidden id="viewXxx"> to index.html and answer the
// view's command on the device. The group property assigns the view to one
// of the two bars: the logger bar ("logger", ended by the [System] button)
// and the system bar ("system", ended by the [Back] button).
const VIEWS =
[
  {id: "settings", label: "Settings", section: "viewSettings", command: "cmd=config",
   group: "system"},
  {id: "telegrams", label: "Telegrams", section: "viewTelegrams", command: "cmd=telegrams",
   group: "logger"},
  {id: "power", label: "Phase Load", section: "viewPower", command: "cmd=power",
   group: "logger"},
  {id: "ringfile", label: "Show RingFile", section: "viewRingFile",
   command: () => "cmd=ringfile&ring=" + selectedRing(), group: "system"},
  // The persistent event log is read over plain HTTP, oldest first, like the
  // Status and Tariffs views; there is no browser write path for events.rfs.
  {id: "events", label: "Events", section: "viewEvents", command: null,
   refresh: refreshEventsView, group: "system"},
  // The RFS history editor (see the ring editor module below): reading and
  // saving run over plain HTTP (GET/POST /api/v3/ringedit) like the Tariffs
  // view. Nothing is fetched when the view opens or when the ring radio
  // group changes — [Load] does that — so the entry carries a refresh hook
  // that only repaints what is already loaded.
  {id: "ringEdit", label: "Edit", section: "viewRingEdit", command: null,
   refresh: ringEditViewOpened, group: "system"},
  {id: "hoursGraph", label: "Hours", section: "viewHoursGraph",
   command: "cmd=graph&ring=hours", group: "logger"},
  {id: "daysGraph", label: "Days", section: "viewDaysGraph",
   command: "cmd=graph&ring=days", group: "logger"},
  {id: "monthsGraph", label: "Months", section: "viewMonthsGraph",
   command: "cmd=graph&ring=months", group: "logger"},
  {id: "actualGraph", label: "Actual", section: "viewActualGraph",
   command: "cmd=actualgraph", group: "logger"},
  // The Status view shows the device's full status report — the same
  // information the telnet console's "status long" command prints (see
  // refreshStatusView). It reads GET /api/v3/status plus GET /api/v3/device
  // over plain HTTP, so it carries a refresh hook instead of a command.
  {id: "status", label: "Status", section: "viewStatus", command: null,
   refresh: refreshStatusView, group: "logger"},
  // The Tariffs view reads the stored schedule over plain HTTP (see
  // refreshTariffs), so it carries a refresh hook like the API view
  // instead of a WebSocket command.
  {id: "tariffs", label: "Tariffs", section: "viewTariffs", command: null,
   refresh: refreshTariffs, group: "system"},
  // The API view needs no WebSocket command: it fetches the device's own
  // endpoint index from GET /api/v3 (see refreshApiList), so it carries a
  // refresh hook instead of a command.
  {id: "api", label: "API", section: "viewApi", command: null,
   refresh: refreshApiList, group: "system"},
];

// Resolves a view's command: either a fixed string or a function evaluated
// when the view is (re)requested, so the ring file view always asks for the
// ring its radio group has selected.
function viewCommand(view)
{
  return (typeof view.command === "function") ? view.command() : view.command;
}

const el = {};

// Filled by buildTabBar() for the active bar; maps a view id to its tab
// button (only the buttons of the shown bar are in the map).
const tabButtons = {};

function bindElements()
{
  const ids = ["tabBar", "tabBarCaption", "statusStrip", "settingsMessage", "settingsForm",
               "headerVersion", "headerClock",
               "srcToggle", "srcLiveLabel", "srcTestLabel",
               "rxPolarityToggle", "polNormalLabel", "polInvertedLabel",
               "txPolarityToggle", "txPolNormalLabel", "txPolInvertedLabel", "inpInterval",
               "displayBoardToggle", "boardPiggybackLabel", "boardNoneLabel",
               "displayRotationToggle", "rotNormalLabel", "rotUpsideDownLabel",
               "inpDisplayTimeout",
               "selCountry", "selProfile", "selMbus1", "selMbus2", "selMbus3", "selMbus4",
               "inpMqttBroker", "inpMqttPort", "inpMqttUser", "inpMqttPassword", "inpMqttTopic",
               "inpMqttClientId", "inpMqttSubTopic",
               "inpMqttInterval", "inpHostname", "inpFixedIp",
               "inpRfsSyncHours", "rfsWearEstimateHours",
               "inpRfsSyncDays", "rfsWearEstimateDays",
               "inpRfsSyncMonths", "rfsWearEstimateMonths", "inpDynamicTariffs",
               "dynOffLabel", "dynOnLabel",
               "inpTariff1", "inpTariff2", "inpTariff1Export", "inpTariff2Export",
               "inpTariffGas", "inpNetworkCosts",
               "inpTariff1Scheduled", "inpTariff1From",
               "inpTariff2Scheduled", "inpTariff2From",
               "inpTariff1ExportScheduled", "inpTariff1ExportFrom",
               "inpTariff2ExportScheduled", "inpTariff2ExportFrom",
               "inpTariffGasScheduled", "inpTariffGasFrom",
               "saveSettings", "telegramState", "showTelegram",
               "telegramDetail", "recordMeta", "recordNotes", "summaryTable", "rawView", "footerInfo",
               "powerPanel", "powerTelegram", "powerRows",
               "powerScaleLabel", "powerSpark",
               "ringFileState", "refreshRingFile", "ringFileTable", "ringFileKeyHeader",
               "eventsState", "refreshEvents", "eventsTable",
               "ringEditState", "ringEditHint", "ringEditTableWrap", "ringEditTable",
               "ringEditKeyHeader", "ringEditLoad", "ringEditCancel", "ringEditSave",
               "ringEditSaveTop", "ringEditFillGaps", "ringEditAddTariffs",
               "hoursGraphState", "refreshHoursGraph", "hoursGraphCanvas",
               "hoursGraphCanvasWrap", "hoursGraphTableWrap", "hoursGraphTable",
               "daysGraphState", "refreshDaysGraph", "daysGraphCanvas",
               "daysGraphCanvasWrap", "daysGraphTableWrap", "daysGraphTable",
               "monthsGraphState", "refreshMonthsGraph", "monthsGraphCanvas",
               "monthsGraphCanvasWrap", "monthsGraphTableWrap", "monthsGraphTable",
               "monthsGraphCostsTableWrap", "monthsGraphCostsTable",
               "actualGraphState", "refreshActualGraph", "actualGraphCanvas", "actualGraphChecks",
               "statusState", "refreshStatus", "statusTable",
               "tariffsState", "refreshTariffs", "tariffsTable", "tariffsTableWrap",
               "tariffsGraphCanvasWrap", "tariffsGraphCanvas",
               "viewSettings", "viewTelegrams", "viewPower", "viewRingFile", "viewEvents", "viewRingEdit",
               "viewHoursGraph",
               "viewDaysGraph", "viewMonthsGraph", "viewActualGraph", "viewStatus",
               "viewTariffs", "viewApi",
               "apiState", "apiList",
               "takeoverModal", "takeoverMessage", "takeoverTakeBack",
               "restartModal", "restartMessage", "restartConfirm", "restartCancel",
               "contractInstalled", "contractActiveRevision", "contractRevisionList",
               "tariffContractNotice",
               "contractCurrency", "contractEffectiveFrom",
               "contractImportMode", "contractImportRate1", "contractImportRate2",
               "contractImportRate1Row", "contractImportRate2Row",
               "contractExportMode", "contractExportRate1", "contractExportRate2",
               "contractExportRate1Row", "contractExportRate2Row",
               "contractGasMode", "contractGasRate", "contractGasRateRow",
               "contractImportModeHint", "contractExportModeHint", "contractGasModeHint",
               "contractBuild", "contractIni", "contractValidate",
               "contractDownload", "contractSeed", "contractMessage",
               "contractHelp", "contractHelpModal", "contractHelpClose",
               "contractHelpBody", "contractHelpMessage",
               "waitingModal"];

  ids.forEach((id) =>
  {
    el[id] = document.getElementById(id);
  });
}

function formatUptime(ms)
{
  const totalSeconds = Math.floor(ms / 1000);
  const hours = Math.floor(totalSeconds / 3600);
  const minutes = Math.floor((totalSeconds % 3600) / 60);
  const seconds = totalSeconds % 60;
  return hours + "h " + String(minutes).padStart(2, "0") + "m " + String(seconds).padStart(2, "0") + "s";
}

//-- --------------------------------------------------------------------------
//-- WebSocket transport
//-- --------------------------------------------------------------------------

function wsSend(command)
{
  if (state.wsReady && (state.ws !== null))
  {
    state.ws.send(command);
  }
}

function viewById(name)
{
  return VIEWS.find((view) => view.id === name);
}

function requestCurrentView()
{
  reportActiveScreen();

  const view = viewById(state.screen);

  if (view !== undefined)
  {
    if (view.command !== null)
    {
      wsSend(viewCommand(view));
    }
  }
}

//-- Retires the waiting-for-data popup: it rides from the page load until
// the first data frame lands, or until the link drops (so the status strip
// can report the connection problem instead). Hiding it more than once is
// harmless (the user ruling of 10-12-2026).
function hideWaitingOverlay()
{
  if ((el.waitingModal !== null) && (el.waitingModal.hidden === false))
  {
    el.waitingModal.hidden = true;

    // The screen request is over: restore the popup's own wording so the
    // [Retry] button of the load-failure popup (see the loader in index.html)
    // can never ride into the next screen.
    el.waitingModal.querySelector("h2").textContent = "Waiting for data…";
    el.waitingModal.querySelector("p").textContent = "Waiting for the first data from the logger…";
  }
}

//-- The "Loading data..." popup of a screen in transition. Every view that
// reads its content from the device (a WebSocket command, an HTTP fetch or a
// load button) shows this popup the moment its request goes out, and hides it
// again when the answer lands (see the per-view request sites). The state
// line of the view carries the same message underneath; the popup keeps the
// loading visible while a slow screen (a ring walk of 1-3 s) paints nothing.
function showScreenLoading(text, heading)
{
  if (el.waitingModal === null)
  {
    return;
  }

  el.waitingModal.hidden = false;
  // The heading defaults to the screen-loading wording; the ring editor's
  // save raises the same popup under "Saving in progress..." (issue #50).
  el.waitingModal.querySelector("h2").textContent = heading || "Loading data...";
  el.waitingModal.querySelector("p").textContent = text;

  // The [Retry] button only rides the load-failure popup (see the loader in
  // index.html): a screen request never fails on its own.
  const retry = document.getElementById("waitingRetry");

  if (retry !== null)
  {
    retry.hidden = true;
  }
}

function wsConnect()
{
  const proto = (location.protocol === "https:") ? "wss:" : "ws:";
  const socket = new WebSocket(proto + "//" + location.host + "/ws");
  state.ws = socket;

  socket.binaryType = "arraybuffer";

  socket.onopen = () =>
  {
    state.wsReady = true;
    state.wsOpenedAt = Date.now();
    el.statusStrip.textContent = "Connected to the logger.";
    requestCurrentView();
    updatePowerPolling();
  };

  socket.onclose = () =>
  {
    //-- The link dropped: retire the waiting popup so the status strip can
    // report the connection problem instead (the user ruling of 10-12-2026).
    hideWaitingOverlay();

    state.wsReady = false;
    state.ws = null;

    //-- The restart popup only lives while the link holds: a closing socket
    // (the reboot itself, or a network blip) retires it and re-arms its
    // button; the reconnect loop below takes the page back when the device
    // is up again. The [Sync] walk retires with it (its popup already lifted
    // with the overlays above), so a blip never leaves the walk half-run.
    closeRestartModal();
    state.syncFlowRing = "";

    // Control was taken over (or the socket was closed right after the
    // takeover message): the popup owns the screen now and auto-reconnect
    // would silently steal control back, so it stays halted.
    if (state.controlHalted)
    {
      el.statusStrip.textContent = "Control was taken over by another browser page.";
      return;
    }

    // Ping-pong guard: closed again seconds after opening means another
    // browser page keeps claiming control without ever halting. After three such
    // quick cycles the page stops fighting and shows the popup instead of
    // reconnecting forever.
    const livedFor = state.wsOpenedAt ? Date.now() - state.wsOpenedAt : Number.MAX_SAFE_INTEGER;

    if (livedFor < WS_RAPID_CLOSE_MS)
    {
      state.rapidCloseStreak++;
    }
    else
    {
      state.rapidCloseStreak = 0;
    }

    if (state.rapidCloseStreak >= WS_RAPID_CLOSE_LIMIT)
    {
      showTakeoverModal("Another browser page keeps taking control of the logger. Press the " +
                        "button to reconnect and take control again.");
      return;
    }

    el.statusStrip.textContent = "Connection to the logger lost: reconnecting...";
    setTimeout(() =>
    {
      if (!state.controlHalted)
      {
        wsConnect();
      }
    }, 2000);
  };

  socket.onerror = () =>
  {
    try
    {
      socket.close();
    }
    catch (error)
    {
      // The close handler schedules the reconnect.
    }
  };

  socket.onmessage = (event) =>
  {
    // Real traffic means the link is healthy: forget earlier quick closes.
    // Only a session that survived the rapid-close window counts as healthy;
    // the periodic status push arrives within the first second, so resetting
    // on every message would let two fighting tabs ping-pong forever.
    if (state.wsOpenedAt && (Date.now() - state.wsOpenedAt) >= WS_RAPID_CLOSE_MS)
    {
      state.rapidCloseStreak = 0;
    }

    if (typeof event.data === "string")
    {
      try
      {
        handleTextMessage(JSON.parse(event.data));
      }
      catch (error)
      {
        // Anything that is not a valid protocol message is ignored, but a
        // handler exception is surfaced in the console for field debugging.
        console.error("ws message handling failed:", error, event.data);
      }
    }
    else
    {
      handleRawFrame(event.data);
    }
  };
}

function handleTextMessage(message)
{
  switch (message.type)
  {
    case "status":
      //-- The tab title follows the device hostname from the live status
      //-- frame (issue #40): the per-second push carries it, so a rename in
      //-- the Settings view shows through without a reload. Until the first
      //-- frame with a hostname arrives the static product name stands.
      if (message.hostname)
      {
        document.title = message.hostname;
      }
      renderStatus(message);
      break;

    case "telegrams":
      renderTelegramList(message.telegrams || []);
      break;

    case "config":
      renderSettings(message);
      //-- the tariffs graph reads the five fixed prices from the config
      //-- frame, so redraw the view when it arrives while the view is open
      if (state.screen === "tariffs")
      {
        showTariffsView();
      }
      break;

    case "telegram":
      renderDetail(message);
      break;

    case "power":
      renderPower(message);
      break;

    case "ringfile":
      renderRingFileList(message);
      break;

    case "graph":
      handleGraphMessage(message);
      break;

    case "hoursgraph":
      // Legacy frame (the old cmd=hoursgraph spelling answers under the
      // original type name): route it to the hours view.
      handleGraphMessage({ring: message.ring || "hours", records: message.records,
                          available: message.available});
      break;

    case "actualgraph":
      renderActualGraph(message);
      break;

    case "raw":
      state.pendingRawSeq = message.sequence;
      break;

    case "save":
      handleSaveResult(message);
      break;

    case "sync":
      handleSyncResult(message);
      break;

    case "restart":
      handleRestartResult(message);
      break;

    case "takenover":
      showTakeoverModal(message.message);
      break;

    case "error":
      handleServerError(message);
      break;

    default:
      break;
  }
}

//-- Control-takeover popup (markup at the end of index.html). The device
//-- sends this message just before it closes the socket of a page that lost
//-- the web control slot to another browser page.
//-- Auto-reconnect stays halted while the popup is open; Take back control
//-- reloads the page, and the fresh page's first frame claims control back.
function showTakeoverModal(message)
{
  state.controlHalted = true;
  state.wsReady = false;

  if (typeof message === "string" && message.length > 0)
  {
    el.takeoverMessage.textContent = message;
  }

  el.statusStrip.textContent = "Control was taken over by another browser page.";
  el.takeoverModal.hidden = false;
}

//-- --------------------------------------------------------------------------
//-- Restart flow (the [Restart] button of the system bar)
//-- --------------------------------------------------------------------------
//
// The button's first job is synchronising the ring files (the tables): it
// asks the device for cmd=sync, which commits all three rings at once like
// the telnet sync command. Only the device's answer opens the popup with
// the [Are you sure] button, so the operator knows the staged records
// reached storage before deciding. [Are you sure] sends cmd=restart: the
// device synchronises the rings once more (bounded, like the telnet
// restart) and reboots, the socket drops right after its answer and the
// reconnect loop below brings the page back. The popup closes without
// restarting when its dim overlay is clicked or Escape is pressed.

function startRestartFlow()
{
  if (!state.wsReady)
  {
    el.statusStrip.textContent = "Not connected to the logger — the [Restart] button needs the web link.";
    return;
  }

  state.restartSyncPending = true;
  el.statusStrip.textContent = "Synchronising the ring files ...";
  wsSend("cmd=sync");
}

// The sync answer of the [Sync] walk or of the restart flow: the walk
// consumes the answer of the ring file it named (its popup lifts and the
// walk moves on), the restart flow's plain answer opens the popup with the
// [Are you sure] button.
function handleSyncResult(message)
{
  if (state.syncFlowRing !== "")
  {
    //-- Only the answer of the ring this walk awaits moves it on; an
    // unrelated sync answer (the restart flow's plain request) stays out.
    if (message.ring === state.syncFlowRing)
    {
      advanceSyncFlow(message);
    }

    return;
  }

  if (!state.restartSyncPending)
  {
    return;
  }

  state.restartSyncPending = false;

  el.restartMessage.textContent = message.ok
      ? "The ring files are synchronized. Restart the device now?"
      : "The ring files could not be synchronized (is the meter store running?). Restart the device now anyway?";

  el.restartModal.hidden = false;
}

// The restart answer confirms the reboot is under way: the device
// synchronises the rings once more and reboots, so the socket drops right
// after this frame.
function handleRestartResult(message)
{
  if (!state.restartSent)
  {
    return;
  }

  el.restartMessage.textContent = message.ok
      ? "The device is restarting ..."
      : "The device is restarting (the ring synchronisation did not confirm) ...";
}

// Retires the restart popup and its pending state — a cancel (overlay or
// Escape), a closing socket or a finished flow. The [Are you sure] button
// is re-armed for the next press.
function closeRestartModal()
{
  el.restartModal.hidden = true;
  state.restartSyncPending = false;
  state.restartSent = false;
  el.restartConfirm.disabled = false;
}

//-- --------------------------------------------------------------------------
//-- Sync flow (the [Sync] button of the system bar)
//-- --------------------------------------------------------------------------
//
// The button synchronises the three ring files one after another: each file
// gets its own request (cmd=sync&ring=<file>) and its own popup naming that
// file, which lifts when the device's answer for it lands. The walk moves on
// with the next ring and ends after the last one with the result on the
// status line; a file the store cannot confirm stops the walk and names it.
// A closing socket retires the walk (the popup rides with the other
// overlays), so a blip never leaves a popup standing.

const SYNC_FLOW_RINGS = ["hours", "days", "months"];

function startSyncFlow()
{
  if (!state.wsReady)
  {
    el.statusStrip.textContent = "Not connected to the logger — the [Sync] button needs the web link.";
    return;
  }

  showSyncPopup(SYNC_FLOW_RINGS[0]);
  wsSend("cmd=sync&ring=" + SYNC_FLOW_RINGS[0]);
}

// Shows the per-file sync popup: the heading names the action, the body the
// ring file being synchronized right now.
function showSyncPopup(ring)
{
  state.syncFlowRing = ring;
  showScreenLoading("Synchronising " + ring + ".rfs ...", "Syncing the ring files ...");
  el.statusStrip.textContent = "Synchronising " + ring + ".rfs ...";
}

// Ends the [Sync] walk: the popup lifts and the status line carries the
// result (or the failure that stopped the walk).
function endSyncFlow(text)
{
  state.syncFlowRing = "";
  hideWaitingOverlay();
  el.statusStrip.textContent = text;
}

// The answer of the ring file the walk awaits: a confirmed file lifts its
// popup and moves the walk on to the next ring (the walk ends after the
// last one); a refused file stops the walk and names it on the status line.
function advanceSyncFlow(message)
{
  const done = state.syncFlowRing;

  if (!message.ok)
  {
    endSyncFlow(done + ".rfs could not be synchronized (is the meter store running?).");
    return;
  }

  const next = SYNC_FLOW_RINGS[SYNC_FLOW_RINGS.indexOf(done) + 1];

  if (next === undefined)
  {
    endSyncFlow("The ring files are synchronized.");
    return;
  }

  showSyncPopup(next);
  wsSend("cmd=sync&ring=" + next);
}

function handleRawFrame(buffer)
{
  // A binary frame is only ever the answer to cmd=raw: fill the view even
  // when the header was missed, so the raw telegram can never stay blank.
  // textContent preserves the original line endings and never interprets
  // the telegram text as HTML.
  el.rawView.textContent = new TextDecoder("utf-8").decode(buffer);
  state.pendingRawSeq = null;
}

function handleServerError(message)
{
  // A device error ends the screen's request too: retire the loading popup
  // so the state line underneath can report the reason.
  hideWaitingOverlay();

  if (message.request === "telegram")
  {
    // The last shown detail stays on screen: a failed refresh must never
    // blank the pane, only the state line reports the reason.
    setTelegramState(message.error || "Telegram unavailable.");
  }
  else if (message.request === "raw")
  {
    el.rawView.textContent = "(" + (message.error || "raw bytes unavailable") + ")";
    state.pendingRawSeq = null;
  }
  else if (message.request === "save")
  {
    el.settingsMessage.textContent = "Rejected: " + message.error + ". The active configuration is preserved.";
  }
  else if (message.request === "ringfile")
  {
    setRingFileState(message.error || "Ring file unavailable.");
  }
  else if (message.request === "hoursgraph")
  {
    setPeriodGraphState("hoursGraph", message.error || "Hours graph unavailable.");
  }
  else if (message.request === "graph")
  {
    // The frame echoes the ring when the device knew it; without it (the
    // error came before the selector was parsed) report on the open graph
    // view, since only that one requests series.
    const viewId = graphViewByRing(message.ring) ||
                   ((state.screen in PERIOD_GRAPHS) ? state.screen : null);

    if (viewId !== null)
    {
      setPeriodGraphState(viewId, message.error || "Graph unavailable.");
    }
  }
  else if (message.request === "actualgraph")
  {
    setActualGraphState(message.error || "Actual graph unavailable.");
  }
  else
  {
    el.settingsMessage.textContent = "Device error: " + message.error;
  }
}

function reportActiveScreen()
{
  wsSend("cmd=view&screen=" + encodeURIComponent(state.screen));
}

//-- --------------------------------------------------------------------------
//-- Status strip
//-- --------------------------------------------------------------------------

const STATE_LABELS =
{
  awaitingConfiguration: "Input awaiting configuration",
  awaitingData: "Input awaiting data",
  ok: "Accepted telegram",
  stale: "Stale last reading",
  error: "Receiver or parser error",
};

function renderStatus(status)
{
  // The realtime view sizes its poll cadence from the active read interval.
  state.lastStatus = status;

  let text = "State: " + (STATE_LABELS[status.state] || status.state);

  if (status.activeProfileId)
  {
    text += "  ·  profile " + status.activeProfileId;
  }

  if (status.receiverRunning)
  {
    // A test selection has no UART; live data always arrives on the fixed
    // P1 UART0 pins.
    text += status.testMode ? "  ·  test data (no UART)" : "  ·  live data (UART0 GPIO43/44)";
  }

  if (status.intervalSeconds)
  {
    text += "  ·  read every " + status.intervalSeconds + " s";
  }

  // Wall clock time is unavailable in this release: show receive age and
  // uptime explicitly instead.
  text += "  ·  uptime " + formatUptime(status.uptimeMs);

  if (status.hasLastAccepted)
  {
    text += "  ·  last received " + formatUptime(status.lastAcceptedAgeMs) + " ago";
  }

  text += "  ·  accepted " + status.acceptedCount + ", rejected " + status.rejectedCount + ", data loss " + status.dataLossCount;

  if (status.lastDiagReason)
  {
    text += "  ·  last diagnostic: " + status.lastDiagReason;

    if (status.lastDiagObis)
    {
      text += " @ " + status.lastDiagObis;
    }
  }

  if (status.lastError)
  {
    text += "  ·  error: " + status.lastError;
  }

  el.statusStrip.textContent = text;
  el.statusStrip.classList.toggle("error", status.state === "error");
  el.footerInfo.textContent = "lastDSMRlogger · first release · telegram history stays in RAM";

  // The header carries the program version and the device wall clock from
  // the status push; the clock stays empty until SNTP has set the time.
  if (status.firmwareVersion)
  {
    el.headerVersion.textContent = status.firmwareVersion;
  }

  el.headerClock.textContent = status.deviceTime || "no time yet";
}

//-- --------------------------------------------------------------------------
//-- Settings view
//-- --------------------------------------------------------------------------

function fillSelect(select, values, labels)
{
  select.textContent = "";

  values.forEach((value, index) =>
  {
    const option = document.createElement("option");
    option.value = String(value);
    option.textContent = (labels !== undefined) ? labels[index] : String(value);
    select.appendChild(option);
  });
}

function mbusOptions(deviceTypes)
{
  const values = ["auto", "disabled"];
  const labels = ["Auto", "Disabled"];

  deviceTypes.forEach((type) =>
  {
    values.push("expected:" + type);
    labels.push(type.charAt(0).toUpperCase() + type.slice(1));
  });

  return {values: values, labels: labels};
}

function profilesForCountry(country)
{
  return (state.config.choices.profiles || []).filter((profile) => profile.country === country);
}

function fillProfiles(country, preferredId)
{
  const profiles = profilesForCountry(country);
  const values = profiles.map((profile) => profile.id);
  const labels = profiles.map((profile) => profile.label);
  fillSelect(el.selProfile, values, labels);

  if (preferredId && values.includes(preferredId))
  {
    el.selProfile.value = preferredId;
  }
}

//-- The two data-source selections as published by the device, with the
//-- firmware defaults as a fallback before the first config message.
function sourceChoices()
{
  const choices = (state.config !== null && state.config.choices) ? state.config.choices : {};

  return {
    liveGpio: (choices.liveGpio === undefined) ? 44 : choices.liveGpio,
    testGpio: (choices.testGpio === undefined) ? -1 : choices.testGpio,
  };
}

//-- Highlights the toggle end matching the current switch position.
function updateSourceLabels()
{
  const isTest = el.srcToggle.checked;
  el.srcLiveLabel.classList.toggle("active", !isTest);
  el.srcTestLabel.classList.toggle("active", isTest);
}

//-- Highlights the polarity end matching the RX polarity switch.
function updatePolarityLabels()
{
  const isInverted = el.rxPolarityToggle.checked;
  el.polNormalLabel.classList.toggle("active", !isInverted);
  el.polInvertedLabel.classList.toggle("active", isInverted);
}

//-- Highlights the polarity end matching the TX (Forwarding Data) switch.
function updateTxPolarityLabels()
{
  const isInverted = el.txPolarityToggle.checked;
  el.txPolNormalLabel.classList.toggle("active", !isInverted);
  el.txPolInvertedLabel.classList.toggle("active", isInverted);
}

//-- Highlights the orientation end matching the display rotation switch.
function updateRotationLabels()
{
  const isFlipped = el.displayRotationToggle.checked;
  el.rotNormalLabel.classList.toggle("active", !isFlipped);
  el.rotUpsideDownLabel.classList.toggle("active", isFlipped);
}

//-- Highlights the board mode end matching the board display switch:
//-- unchecked drives the piggyback board (panel, encoder and buttons),
//-- checked selects "No Display" (the board is left untouched).
function updateBoardModeLabels()
{
  const isNone = el.displayBoardToggle.checked;
  el.boardPiggybackLabel.classList.toggle("active", !isNone);
  el.boardNoneLabel.classList.toggle("active", isNone);
}

//-- Highlights the end matching the Dynamic Tariffs switch position.
function updateDynamicTariffsLabels()
{
  const isOn = el.inpDynamicTariffs.checked;
  el.dynOffLabel.classList.toggle("active", !isOn);
  el.dynOnLabel.classList.toggle("active", isOn);
}

//-- Shows only the fields of one settings section: the radio bar on top of
//-- the settings screen picks which .settingsGroup div of index.html stays
//-- on screen (p1port, display, mbus, mqtt, network, store or tariffs — the
//-- same groups the telnet settings ini writes). Hidden fields keep their
//-- values and Save always submits the complete configuration (see
//-- saveSettings), so the picker only changes what is visible.
function showSettingsGroup(group)
{
  document.querySelectorAll(".settingsGroup").forEach((section) =>
  {
    section.hidden = (section.dataset.group !== group);
  });
}

//-- --------------------------------------------------------------------------
//-- Energy contract panel (System → Settings → Contract)
//-- --------------------------------------------------------------------------

// The contract panel's own state, kept beside the settings state: the
// generation token the device handed out with the loaded document (every
// save bumps it; a save with a stale token is refused as a concurrent
// edit), the last loaded frame and the in-flight guard.
const contract =
{
  generation: 0,
  loaded: false,
  loading: false,
  busy: false,
  installed: false,
  activeRevisionId: ""
};

//-- Fills the message line of the panel (the settings message stays free
//-- for the main Save flow).
function contractMessage(text)
{
  el.contractMessage.textContent = text || "";
}

//-- Shows or hides the rate fields that belong to the chosen plan modes:
//-- the dual-rate fields appear with the fixed dual modes, the gas field
//-- with the fixed gas mode. The hint rows under the three plan drop-downs
//-- are refreshed with the explanation of the chosen option.
function contractUpdateBasicVisibility()
{
  //-- The dual import mode prices both registers (Import € = ΔT1 × rate 1 +
  //-- ΔT2 × rate 2), so it shows both import rate rows exactly like the
  //-- export side shows its two rates for a fixed dual plan (issue #72).
  const importMode = el.contractImportMode.value;
  el.contractImportRate1Row.hidden = !(importMode === "fixed1" || importMode === "fixed2");
  el.contractImportRate2Row.hidden = (importMode !== "fixed2");
  el.contractExportRate1Row.hidden = (el.contractExportMode.value === "none" ||
                                          el.contractExportMode.value === "dynamic");
  el.contractExportRate2Row.hidden = (el.contractExportMode.value !== "fixed2");
  el.contractGasRateRow.hidden = (el.contractGasMode.value !== "fixed1");
  contractUpdateModeHints();
}

//-- What each plan drop-down choice means for the calculations: one
//-- sentence per choice, shown in the hint row under the select. The
//-- help popup documents the same rules in full.
const contractModeHintText =
{
  contractImportMode:
  {
    fixed1: "Every imported kilowatt-hour is charged with Import rate 1, no matter which register (T1 or T2) it ran through: Import € = (ΔT1 + ΔT2) × rate 1. The meter's tariff indicator plays no role in pricing.",
    fixed2: "Each import register is charged with its own rate: Import € = ΔT1 × rate 1 + ΔT2 × rate 2. Rate 1 prices register 1-0:1.8.1 (tariff 1), rate 2 prices register 1-0:1.8.2 (tariff 2). The tariff indicator only shows which tariff is active now — it never re-prices stored history.",
    dynamic: "No manual import rate is used: every priced slice takes the import price of the tariff-table interval that is active at that moment (the schedule published over MQTT or POST /api/v3/newTariffs). A slice the table does not cover falls back to the manual Tariff 1 Delivered price of the Tariffs settings."
  },
  contractExportMode:
  {
    none: "The revision gets no export plan: exported kilowatt-hours earn no credit and the export amount stays 0 (the console logs this once per boot).",
    fixed1: "Every exported kilowatt-hour is credited with Export rate 1: Export € = (ΔErT1 + ΔErT2) × rate 1 — a credit; a negative rate turns it into a charge.",
    fixed2: "Each export register is credited with its own rate: Export € = ΔErT1 × rate 1 + ΔErT2 × rate 2. Rate 1 prices register 1-0:2.8.1, rate 2 prices register 1-0:2.8.2.",
    dynamic: "No manual export rate is used: every priced slice takes the export price of the tariff-table interval that is active at that moment. A slice the table does not cover falls back to the manual Tariff 1 Received price of the Tariffs settings."
  },
  contractGasMode:
  {
    none: "The revision gets no gas plan: the gas amount stays 0 no matter how much gas the meter reports.",
    fixed1: "Every cubic metre is charged with the Gas rate: Gas € = Δm³ × rate. The full document can add a volume correction factor and a billing-unit conversion (kWh, MWh or therm)."
  }
};

//-- Writes the explanation of the currently chosen option into the hint
//-- row under each plan drop-down. Called whenever a plan select changes
//-- or the Contract group opens (contractUpdateBasicVisibility).
function contractUpdateModeHints()
{
  const hintPairs =
  [
    ["contractImportMode", "contractImportModeHint"],
    ["contractExportMode", "contractExportModeHint"],
    ["contractGasMode", "contractGasModeHint"]
  ];

  hintPairs.forEach((pair) =>
  {
    const hintText = (contractModeHintText[pair[0]] || {})[el[pair[0]].value] || "";
    const hintParagraph = el[pair[1]];
    const hintRow = hintParagraph.parentElement;

    hintRow.hidden = (hintText.length === 0);
    hintParagraph.textContent = hintText;
  });
}

//-- Renders the installed state, the active revision and the revision
//-- summary of one /api/v3/contract frame.
function contractRender(data)
{
  // The contract document has landed: retire the loading popup of the
  // Settings screen.
  hideWaitingOverlay();

  contract.generation = data.generation || 0;
  contract.installed = !!data.installed;
  el.contractInstalled.textContent = data.installed ? "yes (pricing runs on it)" : "no";

  const active = (data.revisions || []).find((revision) => revision.active);
  contract.activeRevisionId = active ? active.id : (data.state.activeRevision || "");
  el.contractActiveRevision.textContent = active ? active.id : (data.state.activeRevision || "—");

  const list = (data.revisions || []).map((revision) =>
  {
    let tag = "";

    if (revision.active)
    {
      tag = " (active)";
    }
    else if (revision.scheduled)
    {
      tag = " (scheduled)";
    }
    else if (revision.past)
    {
      tag = " (superseded)";
    }

    return revision.id + " from " + (revision.effectiveFrom || "?") + tag;
  });

  el.contractRevisionList.textContent = (list.length > 0) ? list.join(" · ") : "none";

  //-- The document box carries the stored text; an unsaved edit survives a
  //-- reload only while the text still matches what was loaded (the busy
  //-- guard keeps a save from racing this). The basic setup is restored
  //-- from the same document so saved values never have to be re-entered
  //-- (issue #72).
  if (!contract.busy)
  {
    el.contractIni.value = data.ini || "";
    contractRestoreBasicSetup(data);
  }

  contract.loaded = true;
  renderTariffContractNotice();
}

//-- Restores the Contract group's basic setup from the stored document
//-- (issue #72): the currency, the active revision's effective-from, the
//-- three plan drop-downs and the rate inputs. The plans are read from
//-- the ini text this panel (and the device's Seed) writes: a "register"
//-- plan carries its registers in order, a "fixed" plan its rateId and a
//-- "dynamic" plan no rates at all. A channel's mode follows the plan's
//-- shape, not its id — a seeded "ImportFixed" in register mode with two
//-- registers is the dual mode. The restore runs only on an explicit
//-- load (the busy guard above), so it never clobbers an in-flight edit.
function contractRestoreBasicSetup(data)
{
  const revisions = data.revisions || [];
  const active = revisions.find((revision) => revision.active) || revisions[0] || null;

  //-- Flat ini map: a [Section] line followed by key = value lines.
  const sections = {};
  let current = null;

  (data.ini || "").split("\n").forEach((rawLine) =>
  {
    const line = rawLine.trim();

    if ((line.length === 0) || line.startsWith(";"))
    {
      return;
    }

    if (line.startsWith("[") && line.endsWith("]"))
    {
      current = line.slice(1, -1);
      sections[current] = {};
      return;
    }

    const eq = line.indexOf("=");

    if ((eq > 0) && current)
    {
      sections[current][line.slice(0, eq).trim()] = line.slice(eq + 1).trim();
    }
  });

  const contractSection = sections["Contract"];

  if (contractSection && contractSection.contractCurrency)
  {
    el.contractCurrency.value = contractSection.contractCurrency;
  }

  if (active === null)
  {
    return;
  }

  const fromText = active.effectiveFrom || "";
  el.contractEffectiveFrom.value = fromText.replace(" ", "T");

  const rateOf = (rateId) =>
  {
    const rate = sections["Rate." + rateId];
    return (rate && rate.unitRate) ? rate.unitRate : "";
  };

  const registerRate = (registerId) =>
  {
    const register = sections["Register." + registerId];
    return register ? rateOf(register.rateId) : "";
  };

  //-- Fills one channel's rate inputs from its plan and reports the mode
  //-- the plan's shape stands for.
  const restoreChannel = (planId, rate1El, rate2El) =>
  {
    if (!planId)
    {
      return "none";
    }

    const plan = sections["Plan." + planId];
    const mode = plan ? plan.pricingMode : "";
    const registerIds = (plan && plan.registerIds)
        ? plan.registerIds.split(",").map((entry) => entry.trim())
                       .filter((entry) => entry.length > 0)
        : [];

    if (mode === "dynamic")
    {
      return "dynamic";
    }

    if (mode === "register")
    {
      rate1El.value = registerIds[0] ? registerRate(registerIds[0]) : "";
      rate2El.value = registerIds[1] ? registerRate(registerIds[1]) : "";
      return (registerIds.length > 1) ? "fixed2" : "fixed1";
    }

    rate1El.value = rateOf(plan ? plan.rateId : "");

    if (rate2El !== null)
    {
      rate2El.value = "";
    }

    return "fixed1";
  };

  el.contractImportMode.value = restoreChannel(active.importPlan, el.contractImportRate1,
                                               el.contractImportRate2);
  el.contractExportMode.value = restoreChannel(active.exportPlan, el.contractExportRate1,
                                               el.contractExportRate2);
  el.contractGasMode.value = restoreChannel(active.gasPlan, el.contractGasRate, null);

  contractUpdateBasicVisibility();
}

//-- The Tariffs-group notice (issue #6, wording of issue #70): an installed
//-- energy contract no longer prices the records - the group's own live
//-- prices do, in both dynamic-tariff states. The notice names the active
//-- revision and states that the contract is a stored document; it stays
//-- hidden while no contract is installed.
function renderTariffContractNotice()
{
  if (!el.tariffContractNotice)
  {
    return;
  }

  if (!contract.installed)
  {
    el.tariffContractNotice.hidden = true;
    el.tariffContractNotice.textContent = "";
    return;
  }

  const revision = contract.activeRevisionId ? (" (" + contract.activeRevisionId + ")") : "";
  el.tariffContractNotice.textContent =
      "An energy contract" + revision + " is installed and stored on the device. The " +
      "records are priced with the manual prices below (and their Effective-from " +
      "changes) in both dynamic-tariff states; the contract document is kept for " +
      "export and audit and does not price the records.";
  el.tariffContractNotice.hidden = false;
}

//-- Silent contract fetch for the Tariffs-group notice: unlike loadContract
//-- it never raises the loading overlay — the notice is secondary text and
//-- the group must open instantly. A failed fetch leaves the notice hidden.
function refreshTariffContractNotice()
{
  if (contract.loading)
  {
    return;
  }

  fetch("/api/v3/contract", {cache: "no-store"})
    .then((response) =>
    {
      return response.json().then((data) =>
      {
        if (!response.ok)
        {
          throw new Error(data.error || ("HTTP " + response.status));
        }

        contract.installed = !!data.installed;
        const active = (data.revisions || []).find((revision) => revision.active);
        contract.activeRevisionId = active ? active.id : (data.state.activeRevision || "");
        renderTariffContractNotice();
      });
    })
    .catch(() =>
    {
      renderTariffContractNotice();
    });
}

//-- Loads the contract frame and renders it. Called when the panel opens.
function loadContract()
{
  if (contract.loading)
  {
    return;
  }

  contract.loading = true;
  contractMessage("Loading the contract...");
  showScreenLoading("Loading the energy contract...");

  fetch("/api/v3/contract", {cache: "no-store"})
    .then((response) =>
    {
      return response.json().then((data) =>
      {
        if (!response.ok)
        {
          throw new Error(data.error || ("HTTP " + response.status));
        }

        return data;
      });
    })
    .then((data) =>
    {
      contract.loading = false;
      contractRender(data);

      if (data.parse && !data.parse.ok)
      {
        contractMessage("The document on the device does not parse: " + data.parse.problem +
                        " (line " + data.parse.line + "). The pricing keeps running on the " +
                        "last valid document.");
      }
      else
      {
        contractMessage("");
      }
    })
    .catch((error) =>
    {
      contract.loading = false;
      contractMessage("The contract could not be loaded: " + error.message);
      hideWaitingOverlay();
    });
}

//-- The Validate button: parses the document box on the device without
//-- saving anything and reports the verdict.
function contractValidate()
{
  if (contract.busy)
  {
    return;
  }

  contract.busy = true;
  contractMessage("Validating...");

  fetch("/api/v3/contract?validateOnly=1", {method: "POST", cache: "no-store",
                                            body: el.contractIni.value})
    .then((response) =>
    {
      return response.json().then((data) =>
      {
        if (!response.ok)
        {
          throw new Error(data.error || ("HTTP " + response.status));
        }

        return data;
      });
    })
    .then((data) =>
    {
      contract.busy = false;

      if (data.ok)
      {
        contractMessage("The document parses and validates. Press Save to apply it.");
      }
      else
      {
        contractMessage("Refused: " + (data.problem || "the document does not parse") +
                        " (line " + (data.line || 0) + ").");
      }
    })
    .catch((error) =>
    {
      contract.busy = false;
      contractMessage("Validation failed: " + error.message);
    });
}

//-- The Save button: sends the document box with the generation token; a
//-- stale token (another page saved in between) is refused by the device.
function contractSave()
{
  if (contract.busy)
  {
    return;
  }

  contract.busy = true;
  contractMessage("Saving...");

  fetch("/api/v3/contract?generation=" + contract.generation,
        {method: "POST", cache: "no-store", body: el.contractIni.value})
    .then((response) =>
    {
      return response.json().then((data) =>
      {
        if (!response.ok)
        {
          throw new Error(data.error || ("HTTP " + response.status));
        }

        return data;
      });
    })
    .then((data) =>
    {
      contract.busy = false;
      contractMessage("Saved. Reloading...");
      loadContract();
    })
    .catch((error) =>
    {
      contract.busy = false;
      contractMessage("Save refused: " + error.message);
      loadContract();
    });
}

//-- The Download button: saves the document box as energyContract.ini.
function contractDownload()
{
  const blob = new Blob([el.contractIni.value], {type: "text/plain;charset=utf-8"});
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  link.href = url;
  link.download = "energyContract.ini";
  document.body.appendChild(link);
  link.click();
  document.body.removeChild(link);
  URL.revokeObjectURL(url);
}

//-- The Seed button: builds the document from the current Tariffs settings
//-- on the device and saves it (the legacy pricing keeps running until the
//-- save installs the contract).
function contractSeed()
{
  if (contract.busy)
  {
    return;
  }

  if (!window.confirm("Build the contract from the current Tariffs settings and save it? " +
                      "The legacy pricing keeps running until the save installs it."))
  {
    return;
  }

  contract.busy = true;
  contractMessage("Seeding from the current rates...");

  fetch("/api/v3/contract/seed?generation=" + contract.generation,
        {method: "POST", cache: "no-store"})
    .then((response) =>
    {
      return response.json().then((data) =>
      {
        if (!response.ok)
        {
          throw new Error(data.error || ("HTTP " + response.status));
        }

        return data;
      });
    })
    .then(() =>
    {
      contract.busy = false;
      contractMessage("Seeded. Reloading...");
      loadContract();
    })
    .catch((error) =>
    {
      contract.busy = false;
      contractMessage("Seed refused: " + error.message);
    });
}

//-- The Build INI button: assembles a minimal document from the basic setup
//-- fields into the (hidden) document box. The box is not on screen any
//-- more, so a rebuild can never lose a hand-edited document and the old
//-- confirmation guard is gone with the visible box.
function contractBuild()
{
  if (contractBuildDocument())
  {
    contractMessage("Document built. Press Save to apply it.");
  }
}

//-- Builds the document from the basic setup fields and writes it into the
//-- document box; returns false (with the missing field named in the
//-- contract message) when a required field is empty. The bottom [Save] of
//-- the Contract group runs this before it saves the contract.
function contractBuildDocument()
{
  const currency = (el.contractCurrency.value || "EUR").trim().toUpperCase() || "EUR";

  //-- The effective-from text: the browser's date/time control yields
  //-- "YYYY-MM-DDTHH:mm"; the contract wants "YYYY-MM-DD HH:mm".
  let effectiveFrom = "";

  if (el.contractEffectiveFrom.value)
  {
    effectiveFrom = el.contractEffectiveFrom.value.replace("T", " ");
  }

  if (!effectiveFrom)
  {
    contractMessage("Set the effective-from date and time first.");
    return;
  }

  const importMode = el.contractImportMode.value;
  const exportMode = el.contractExportMode.value;
  const gasMode = el.contractGasMode.value;

  const importRate1 = parseFloat(el.contractImportRate1.value);
  const importRate2 = parseFloat(el.contractImportRate2.value);
  const exportRate1 = parseFloat(el.contractExportRate1.value);
  const exportRate2 = parseFloat(el.contractExportRate2.value);
  const gasRate = parseFloat(el.contractGasRate.value);

  if (!Number.isFinite(importRate1) && (importMode !== "dynamic"))
  {
    contractMessage("Enter the import rate 1 first.");
    return;
  }

  if ((importMode === "fixed2") && !Number.isFinite(importRate2))
  {
    contractMessage("Enter the import rate 2 first.");
    return;
  }

  if ((exportMode === "fixed1") && !Number.isFinite(exportRate1))
  {
    contractMessage("Enter the export rate 1 first.");
    return;
  }

  if ((exportMode === "fixed2") && !Number.isFinite(exportRate2))
  {
    contractMessage("Enter the export rate 2 first.");
    return;
  }

  if ((gasMode === "fixed1") && !Number.isFinite(gasRate))
  {
    contractMessage("Enter the gas rate first.");
    return;
  }

  //-- The plan ids the revision points at; "none" leaves the channel
  //-- without a plan (its amount stays unknown).
  const importPlanId = (importMode === "dynamic") ? "ImportDynamic"
                       : (importMode === "fixed2") ? "ImportDual" : "ImportFixed";
  const exportPlanId = (exportMode === "none") ? ""
                       : (exportMode === "dynamic") ? "ExportDynamic"
                       : (exportMode === "fixed2") ? "ExportDual" : "ExportFixed";
  const gasPlanId = (gasMode === "fixed1") ? "GasFixed" : "";

  const lines = [];

  lines.push("[Contract]");
  lines.push("schemaVersion = 1");
  lines.push("contractCurrency = " + currency);
  lines.push("");
  lines.push("[Revision.R1]");
  lines.push("effectiveFrom = " + effectiveFrom);
  lines.push("importPlan = " + importPlanId);

  if (exportPlanId.length > 0)
  {
    lines.push("exportPlan = " + exportPlanId);
  }

  if (gasPlanId.length > 0)
  {
    lines.push("gasPlan = " + gasPlanId);
  }

  //-- The import plan and its rates.
  lines.push("");

  if (importMode === "dynamic")
  {
    lines.push("[Plan.ImportDynamic]");
    lines.push("channel = import");
    lines.push("pricingMode = dynamic");
  }
  else if (importMode === "fixed2")
  {
    lines.push("[Register.ImportT1]");
    lines.push("registerId = 1-0:1.8.1");
    lines.push("rateId = ImportRate1");
    lines.push("");
    lines.push("[Register.ImportT2]");
    lines.push("registerId = 1-0:1.8.2");
    lines.push("rateId = ImportRate2");
    lines.push("");
    lines.push("[Plan.ImportDual]");
    lines.push("channel = import");
    lines.push("pricingMode = register");
    lines.push("registerIds = ImportT1,ImportT2");
    lines.push("");
    lines.push("[Rate.ImportRate1]");
    lines.push("unitRate = " + importRate1);
    lines.push("rateUnit = kwh");
    lines.push("priceBasis = finalGross");
    lines.push("");
    lines.push("[Rate.ImportRate2]");
    lines.push("unitRate = " + importRate2);
    lines.push("rateUnit = kwh");
    lines.push("priceBasis = finalGross");
  }
  else
  {
    lines.push("[Plan.ImportFixed]");
    lines.push("channel = import");
    lines.push("pricingMode = fixed");
    lines.push("rateId = ImportRate");
    lines.push("");
    lines.push("[Rate.ImportRate]");
    lines.push("unitRate = " + importRate1);
    lines.push("rateUnit = kwh");
    lines.push("priceBasis = finalGross");
  }

  //-- The export plan and its rates.
  if (exportMode !== "none")
  {
    lines.push("");

    if (exportMode === "dynamic")
    {
      lines.push("[Plan.ExportDynamic]");
      lines.push("channel = export");
      lines.push("pricingMode = dynamic");
    }
    else if (exportMode === "fixed2")
    {
      lines.push("[Register.ExportT1]");
      lines.push("registerId = 1-0:2.8.1");
      lines.push("rateId = ExportRate1");
      lines.push("");
      lines.push("[Register.ExportT2]");
      lines.push("registerId = 1-0:2.8.2");
      lines.push("rateId = ExportRate2");
      lines.push("");
      lines.push("[Plan.ExportDual]");
      lines.push("channel = export");
      lines.push("pricingMode = register");
      lines.push("registerIds = ExportT1,ExportT2");
      lines.push("");
      lines.push("[Rate.ExportRate1]");
      lines.push("unitRate = " + exportRate1);
      lines.push("rateUnit = kwh");
      lines.push("priceBasis = finalGross");
      lines.push("");
      lines.push("[Rate.ExportRate2]");
      lines.push("unitRate = " + exportRate2);
      lines.push("rateUnit = kwh");
      lines.push("priceBasis = finalGross");
    }
    else
    {
      lines.push("[Plan.ExportFixed]");
      lines.push("channel = export");
      lines.push("pricingMode = fixed");
      lines.push("rateId = ExportRate");
      lines.push("");
      lines.push("[Rate.ExportRate]");
      lines.push("unitRate = " + exportRate1);
      lines.push("rateUnit = kwh");
      lines.push("priceBasis = finalGross");
    }
  }

  //-- The gas plan and its rate.
  if (gasMode === "fixed1")
  {
    lines.push("");
    lines.push("[Plan.GasFixed]");
    lines.push("channel = gas");
    lines.push("pricingMode = fixed");
    lines.push("rateId = GasRate");
    lines.push("gasBillingUnit = m3");
    lines.push("");
    lines.push("[Rate.GasRate]");
    lines.push("unitRate = " + gasRate);
    lines.push("rateUnit = m3");
    lines.push("priceBasis = finalGross");
  }

  el.contractIni.value = lines.join("\r\n") + "\r\n";

  return true;
}

//-- The Contract group's share of the bottom [Save]: rebuilds the document
//-- from the basic setup fields and saves it beside the settings POST of
//-- the same button press. A build that misses a required field reports
//-- itself in the contract message and skips the contract save; the
//-- settings save of the press is unaffected.
function contractSaveFromSettings()
{
  if (contractBuildDocument())
  {
    contractSave();
  }
}

//-- --------------------------------------------------------------------------
//-- Contract help popup (the [Help] button of the Contract settings group)
//-- --------------------------------------------------------------------------
//
// The popup shows the contract help document as markdown: GET
// /api/v3/help?doc=contractHelp_en or contractHelp_nl returns the
// storage-volume copy when the volume carries one (upload it through the
// SMB share to customise the text) and the built-in default otherwise.
// The English/Dutch radios pick the document and the choice is
// remembered in localStorage (English is the default). [Close], clicking
// the dim overlay or pressing Escape closes the popup.
//
// The tiny markdown renderer below covers the documents' own subset:
// comments, headings, --- rules, pipe tables, (nested) lists and the
// **bold** and `code` runs. The text is HTML-escaped before anything
// else happens, so a document on the volume can never inject markup.

const contractHelp =
{
  loading: false
};

//-- The language the popup shows: the checked radio, English when none
//-- is checked.
function contractHelpLang()
{
  const checked = el.contractHelpModal.querySelector("input[name='contractHelpLang']:checked");
  return (checked && (checked.value === "en" || checked.value === "nl")) ? checked.value : "en";
}

//-- Opens the popup: restores the remembered language choice (English is
//-- the default), then loads the document.
function contractHelpOpen()
{
  el.contractHelpMessage.textContent = "";

  const savedLang = localStorage.getItem("contractHelpLang");
  if (savedLang === "en" || savedLang === "nl")
  {
    const radio = el.contractHelpModal.querySelector(
        "input[name='contractHelpLang'][value='" + savedLang + "']");
    if (radio)
      radio.checked = true;
  }

  el.contractHelpModal.hidden = false;
  contractHelpLoad();
}

// Retires the popup; the loaded text stays in the body for the next open.
function closeContractHelpModal()
{
  el.contractHelpModal.hidden = true;
}

//-- Fetches the help document of the checked language and renders it into
//-- the popup body. The language choice is remembered for the next open.
function contractHelpLoad()
{
  if (contractHelp.loading)
    return;

  const lang = contractHelpLang();
  contractHelp.loading = true;
  el.contractHelpMessage.textContent = "Loading the help text ...";

  fetch("/api/v3/help?doc=contractHelp_" + lang, {cache: "no-store"})
    .then((response) =>
    {
      if (!response.ok)
        throw new Error("HTTP " + response.status);
      return response.text();
    })
    .then((text) =>
    {
      localStorage.setItem("contractHelpLang", lang);
      el.contractHelpBody.innerHTML = contractHelpRenderMarkdown(text);
      el.contractHelpMessage.textContent = "";
    })
    .catch((error) =>
    {
      el.contractHelpBody.innerHTML = "";
      el.contractHelpMessage.textContent =
          "The help text could not be loaded: " + error.message;
    })
    .finally(() =>
    {
      contractHelp.loading = false;
    });
}

//-- Renders the help document (markdown) into safe HTML. The text is
//-- escaped first, so nothing in the document can inject markup; the
//-- renderer then walks the lines over the documents' own subset:
//-- comments, headings, --- rules, pipe tables, nested lists and the
//-- inline **bold** and `code` runs.
function contractHelpRenderMarkdown(markdown)
{
  const escapeHtml = (text) => text
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;");

  //-- The inline runs on already-escaped text: **bold** and `code`.
  const inline = (text) => text
      .replace(/\*\*([^*]+)\*\*/g, "<strong>$1</strong>")
      .replace(/`([^`]+)`/g, "<code>$1</code>");

  const lines = escapeHtml(markdown.replace(/<!--[\s\S]*?-->/g, "")).split("\n");
  const html = [];        // every tag is its own entry; the join order is
                          // the document order, so nesting falls out right
  const listStack = [];   // tags of the open lists, innermost last
  const liStack = [];     // liStack[d]: html index of the <li> open at
                          // depth d, or -1 when no item of that depth runs
  const liParts = [];     // liParts[d]: the raw text fragments of the <li>
                          // open at depth d; they join into one run so a
                          // **bold** may span the soft wraps of the item
  let tableOpen = false;

  //-- Closes the <li> open at depth: its text rides on its own entry (so
  //-- it stays ahead of any nested list that opened inside it) while the
  //-- closing tag rides as its own entry at the close point (so it lands
  //-- behind that nested list).
  const closeLiAt = (depth) =>
  {
    if ((depth >= 0) && (depth < liStack.length) && (liStack[depth] >= 0))
    {
      const parts = liParts[depth] || [];
      html[liStack[depth]] += " " + inline(parts.join(" "));
      html.push("</li>");
      liStack[depth] = -1;
      liParts[depth] = null;
    }
  };

  const closeTable = () =>
  {
    if (tableOpen)
    {
      html.push("</tbody></table>");
      tableOpen = false;
    }
  };

  //-- Paragraph fragments (soft-wrapped lines) join into one <p> so a
  //-- **bold** or `code` run may span the wrap.
  let paraParts = [];

  const flushPara = () =>
  {
    if (paraParts.length > 0)
    {
      html.push("<p>" + inline(paraParts.join(" ")) + "</p>");
      paraParts = [];
    }
  };

  //-- Closes the lists and items deeper than depth: the list at depth
  //-- itself stays open for the next item of that depth (one list per
  //-- level, no re-opening between items). depth -1 closes everything —
  //-- a blank line, heading, rule, table or paragraph ends the list.
  const closeListTo = (depth) =>
  {
    while (listStack.length > depth + 1)
    {
      closeLiAt(listStack.length - 1);
      html.push("</" + listStack.pop() + ">");
      liStack.length = listStack.length;
      liParts.length = listStack.length;
    }
  };

  lines.forEach((rawLine) =>
  {
    const line = rawLine.replace(/\s+$/, "");

    if (line.trim().length === 0)
    {
      flushPara();
      closeListTo(-1);
      closeTable();
      return;
    }

    const heading = line.match(/^(#{1,4})\s+(.*)$/);
    if (heading)
    {
      flushPara();
      closeListTo(-1);
      closeTable();
      const level = heading[1].length;
      html.push("<h" + level + ">" + inline(heading[2].trim()) + "</h" + level + ">");
      return;
    }

    if (/^---+$/.test(line.trim()))
    {
      flushPara();
      closeListTo(-1);
      closeTable();
      html.push("<hr>");
      return;
    }

    if (line.trim().startsWith("|"))
    {
      flushPara();
      closeListTo(-1);
      const cells = line.trim().replace(/^\|/, "").replace(/\|$/, "").split("|");

      //-- The |---|---| row right under the header opens the body; it is
      //-- not a data row.
      if (cells.every((cell) => /^[\s:.-]*$/.test(cell)))
        return;

      if (!tableOpen)
      {
        tableOpen = true;
        html.push("<table><thead><tr>" +
                  cells.map((cell) => "<th>" + inline(cell.trim()) + "</th>").join("") +
                  "</tr></thead><tbody>");
      }
      else
      {
        html.push("<tr>" +
                  cells.map((cell) => "<td>" + inline(cell.trim()) + "</td>").join("") +
                  "</tr>");
      }

      return;
    }

    closeTable();

    const unordered = line.match(/^(\s*)[-*]\s+(.*)$/);
    const ordered = line.match(/^(\s*)\d+\.\s+(.*)$/);
    const item = unordered || ordered;

    if (item)
    {
      const kind = unordered ? "ul" : "ol";
      const depth = Math.floor(item[1].length / 2);

      //-- A list item ends a running paragraph; close everything deeper
      //-- than this item, open the lists missing up to its depth and
      //-- close the previous sibling item.
      flushPara();
      closeListTo(depth);

      while (listStack.length < depth + 1)
      {
        html.push("<" + kind + ">");
        listStack.push(kind);
      }

      closeLiAt(depth);

      html.push("<li>");
      liStack[depth] = html.length - 1;
      liParts[depth] = [item[2]];
      return;
    }

    //-- A plain line continues the list item its indentation belongs to
    //-- (the deepest open one when the indentation matches none) or
    //-- stands as a paragraph.
    const plainDepth = Math.floor((line.length - line.trimStart().length) / 2);
    let targetDepth = (plainDepth < listStack.length) ? plainDepth : -1;

    if ((targetDepth < 0) || (liStack[targetDepth] === undefined) || (liStack[targetDepth] < 0))
    {
      targetDepth = (listStack.length > 0) ? listStack.length - 1 : -1;
    }

    if ((targetDepth >= 0) && (liStack[targetDepth] >= 0))
    {
      if (liParts[targetDepth] === undefined)
        liParts[targetDepth] = [];
      liParts[targetDepth].push(line.trim());
      return;
    }

    //-- A running paragraph swallows the line; the blank-line, heading,
    //-- rule, table and item branches above flush it.
    closeListTo(-1);
    paraParts.push(line.trim());
  });

  flushPara();
  closeListTo(-1);
  closeTable();
  return html.join("");
}

// The bounds of the rfs sync interval, taken from the published choices
// with the documented fallback when the frame carries none.
function rfsSyncBounds()
{
  const choices = (state.config && state.config.choices) ? state.config.choices : {};

  return {
    min: Number.isFinite(choices.rfsSyncMin) ? choices.rfsSyncMin : 1,
    max: Number.isFinite(choices.rfsSyncMax) ? choices.rfsSyncMax : 1440
  };
}

// The bounds of the TFT display timeout in minutes, taken from the
// published choices with the documented fallback when the frame carries
// none.
function displayTimeoutBounds()
{
  const choices = (state.config && state.config.choices) ? state.config.choices : {};

  return {
    min: Number.isFinite(choices.displayTimeoutMin) ? choices.displayTimeoutMin : 1,
    max: Number.isFinite(choices.displayTimeoutMax) ? choices.displayTimeoutMax : 60
  };
}

// Clamps the entered display timeout to the published bounds and writes the
// accepted value back into the field.
function clampDisplayTimeout()
{
  const bounds = displayTimeoutBounds();
  let minutes = parseInt(el.inpDisplayTimeout.value, 10);

  if (!Number.isFinite(minutes) || (minutes < bounds.min))
  {
    minutes = bounds.min;
  }

  if (minutes > bounds.max)
  {
    minutes = bounds.max;
  }

  el.inpDisplayTimeout.value = String(minutes);
  return minutes;
}

// Clamps one entered per-ring rfs sync interval to the published bounds and
// writes the accepted value back into its field.
function clampRfsSync(input)
{
  const bounds = rfsSyncBounds();
  let minutes = parseInt(input.value, 10);

  if (!Number.isFinite(minutes) || (minutes < bounds.min))
  {
    minutes = bounds.min;
  }

  if (minutes > bounds.max)
  {
    minutes = bounds.max;
  }

  input.value = String(minutes);
  return minutes;
}

// The three per-ring rfs sync fields paired with their wear estimate spans.
function rfsSyncFields()
{
  return [
    { input: el.inpRfsSyncHours, estimate: el.rfsWearEstimateHours },
    { input: el.inpRfsSyncDays, estimate: el.rfsWearEstimateDays },
    { input: el.inpRfsSyncMonths, estimate: el.rfsWearEstimateMonths }
  ];
}

// System-wide LittleFS wear estimate behind the three sync interval fields:
// wear depends on all three ring files sharing the volume's blocks, so the
// estimate sums the three rings' write rates (synchronisations per year of
// each ring times its block writes per synchronisation, from the
// device-published inputs) over the volume's blocks, against the flash
// program/erase cycle rating — the shortest interval dominates the wear of
// the whole system. The same estimate shows behind all three fields and
// moves (a little) when any of the three intervals changes. A deliberately
// pessimistic figure, worded as the estimate it is.
function updateRfsWearEstimate()
{
  const choices = (state.config && state.config.choices) ? state.config.choices : {};
  const wear = choices.rfsWear;
  const fields = rfsSyncFields();

  if (!wear || !Number.isFinite(wear.totalBlocks) || (wear.totalBlocks <= 0) ||
      !Number.isFinite(wear.blockWritesPerSync) || !Number.isFinite(wear.flashWriteCycles))
  {
    fields.forEach((entry) =>
    {
      if (entry.estimate)
      {
        entry.estimate.textContent = "";
      }
    });

    return;
  }

  let cyclesPerBlockPerYear = 0;

  fields.forEach((entry) =>
  {
    const minutes = clampRfsSync(entry.input);
    const syncsPerYear = (365 * 24 * 60) / minutes;
    cyclesPerBlockPerYear += (syncsPerYear * wear.blockWritesPerSync) / wear.totalBlocks;
  });

  // Safety margin on the raw lifetime: the uniform-wear model is optimistic,
  // so the shown figure is cut to 50 % of the raw estimate (issue #100). This
  // is a display-layer derating - the device's published wear inputs stay
  // factual; only the computed lifetime is shortened.
  const LIFETIME_SAFETY_FACTOR = 0.5;
  const years = (wear.flashWriteCycles / cyclesPerBlockPerYear) * LIFETIME_SAFETY_FACTOR;

  if (!Number.isFinite(years) || (years <= 0))
  {
    fields.forEach((entry) =>
    {
      if (entry.estimate)
      {
        entry.estimate.textContent = "";
      }
    });

    return;
  }

  const shown = (years >= 10) ? String(Math.round(years)) : years.toFixed(1);
  const text = "~ " + shown + " year LittleFS wear estimate";

  fields.forEach((entry) =>
  {
    if (entry.estimate)
    {
      entry.estimate.textContent = text;
    }
  });
}

// Clamps one manual tariff price to the device bounds and writes the
// accepted value back into the field.
function clampTariff(input)
{
  let value = parseFloat(input.value);

  if (!Number.isFinite(value))
  {
    value = 0;
  }

  if (value < -5)
  {
    value = -5;
  }

  if (value > 5)
  {
    value = 5;
  }

  input.value = String(value);
  return value;
}

// Clamps the fixed monthly network and transport amount to the device
// bounds (0 .. 1000 EUR) and writes the accepted value back into the
// field.
function clampNetworkCosts(input)
{
  let value = parseFloat(input.value);

  if (!Number.isFinite(value))
  {
    value = 0;
  }

  if (value < 0)
  {
    value = 0;
  }

  if (value > 1000)
  {
    value = 1000;
  }

  input.value = String(value);
  return value;
}

// Formats a UTC epoch second as the "YYYY-MM-DDTHH:MM" a datetime-local
// field holds, in the browser's local time: the schedule travels as an
// absolute instant and comes back as the local time it was set to. Empty
// when the instant is absent or unusable.
function epochToDatetimeLocalText(epochSeconds)
{
  if (!Number.isFinite(epochSeconds) || (epochSeconds <= 0))
  {
    return "";
  }

  const date = new Date(epochSeconds * 1000);

  if (Number.isNaN(date.getTime()))
  {
    return "";
  }

  const pad = (value) => String(value).padStart(2, "0");

  return date.getFullYear() + "-" + pad(date.getMonth() + 1) + "-" + pad(date.getDate()) +
         "T" + pad(date.getHours()) + ":" + pad(date.getMinutes());
}

// Reads a datetime-local field back as a UTC epoch second: the absolute
// instant the browser converts the local date-time to (a date-time without
// an offset is local time). 0 when the field is empty or unusable, which
// means no scheduled change.
function datetimeLocalToEpochSeconds(value)
{
  const text = (value || "").trim();

  if (text === "")
  {
    return 0;
  }

  const date = new Date(text);

  if (Number.isNaN(date.getTime()))
  {
    return 0;
  }

  return Math.floor(date.getTime() / 1000);
}

// The five scheduled tariff changes ("Effective from"), each as its rate
// field, its date field, the two config keys the schedule travels under and
// the English name for the rejection message. Built on call because the
// element bindings only exist after bindElements ran.
function tariffScheduleFields()
{
  return [
    {rate: el.inpTariff1Scheduled, from: el.inpTariff1From,
     scheduledKey: "tariff1Scheduled", fromKey: "tariff1From", label: "Tariff 1 Delivered"},
    {rate: el.inpTariff2Scheduled, from: el.inpTariff2From,
     scheduledKey: "tariff2Scheduled", fromKey: "tariff2From", label: "Tariff 2 Delivered"},
    {rate: el.inpTariff1ExportScheduled, from: el.inpTariff1ExportFrom,
     scheduledKey: "tariff1ExportScheduled", fromKey: "tariff1ExportFrom", label: "Tariff 1 Received"},
    {rate: el.inpTariff2ExportScheduled, from: el.inpTariff2ExportFrom,
     scheduledKey: "tariff2ExportScheduled", fromKey: "tariff2ExportFrom", label: "Tariff 2 Received"},
    {rate: el.inpTariffGasScheduled, from: el.inpTariffGasFrom,
     scheduledKey: "tariffGasScheduled", fromKey: "tariffGasFrom", label: "Tariff Gas"},
  ];
}

function renderSettings(message)
{
  state.config = message;

  // The settings screen has loaded (the config frame landed).
  hideWaitingOverlay();

  const choices = message.choices;
  const settings = message.settings;

  if (message.hasStored)
  {
    el.settingsMessage.textContent = "Stored configuration shown. It is applied as one operation and survives a power cycle.";
  }
  else if (message.hasActive)
  {
    el.settingsMessage.textContent = "Active configuration shown; it could not be read back from storage.";
  }
  else
  {
    el.settingsMessage.textContent = "No valid configuration yet: reception awaits a valid configuration below.";
  }

  // The data source is a two-position toggle: live data on the fixed P1
  // UART0 pins (GPIO43/44) or the internal test generator.
  const source = sourceChoices();
  el.srcToggle.checked = !!(settings && (settings.rxGpio === source.testGpio));
  updateSourceLabels();

  // The P1 RX polarity switch maps to the stored rxInverted flag: normal
  // reads the idle-high signal directly, inverted flips the receive line.
  // With no settings data yet the switch starts inverted — the built-in
  // default (issue #41): the interface boards in use invert the signal.
  el.rxPolarityToggle.checked = !settings || !!settings.rxInverted;
  updatePolarityLabels();

  // The P1 Tx polarity (Forwarding Data) switch maps to the stored
  // txInverted flag: both copies of a burst go out at this polarity.
  // With no settings data yet it starts inverted, like the RX switch.
  el.txPolarityToggle.checked = !settings || !!settings.txInverted;
  updateTxPolarityLabels();

  // The board display switch maps to the stored displayEnabled flag:
  // unchecked drives the piggyback board (panel, encoder and buttons),
  // checked selects "No Display" (the board is left untouched). A settings
  // frame without the flag (older device) keeps the piggyback board.
  el.displayBoardToggle.checked = !!(settings && (settings.displayEnabled === false));
  updateBoardModeLabels();

  // The display rotation switch maps to the stored displayFlipped flag:
  // normal is the assembled landscape, upside down turns it 180 degrees.
  el.displayRotationToggle.checked = !!(settings && settings.displayFlipped);
  updateRotationLabels();

  // The display timeout field holds the stored idle minutes before the
  // panel backlight goes off; any physical button action restarts the
  // timer and the AUX button lights a dark panel again.
  el.inpDisplayTimeout.value =
      (settings && settings.displayTimeoutMinutes) ? String(settings.displayTimeoutMinutes) : "10";

  el.inpInterval.value = (settings && settings.intervalSeconds) ? String(settings.intervalSeconds) : "10";

  // MQTT publication and network identity prefill straight from storage;
  // an absent broker simply keeps publication off.
  el.inpMqttBroker.value = (settings && settings.mqttBroker) ? settings.mqttBroker : "";
  el.inpMqttPort.value = (settings && settings.mqttPort) ? String(settings.mqttPort) : "1883";
  el.inpMqttUser.value = (settings && settings.mqttUser) ? settings.mqttUser : "";
  // The settings frame never carries the password, so the field is always
  // cleared on (re)fill: it shows nothing stored and only travels back when
  // the operator types a new password (see state.mqttPasswordChanged).
  el.inpMqttPassword.value = "";
  state.mqttPasswordChanged = false;
  el.inpMqttTopic.value = (settings && settings.mqttTopTopic) ? settings.mqttTopTopic : "";
  // The tariff topic is <top topic>/<client id>/<sub topic>: an empty
  // client id leaves the device segment out and an empty sub topic means
  // newTariffs (see loggerTariffsEffectiveTopic on the device).
  el.inpMqttClientId.value = (settings && settings.mqttClientId) ? settings.mqttClientId : "";
  el.inpMqttSubTopic.value = (settings && settings.mqttSubTopic) ? settings.mqttSubTopic : "";
  el.inpMqttInterval.value =
      (settings && settings.mqttIntervalSeconds) ? String(settings.mqttIntervalSeconds) : "0";
  el.inpHostname.value = (settings && settings.hostname) ? settings.hostname : "";
  el.inpFixedIp.value = (settings && settings.fixedIpLastOctet) ? String(settings.fixedIpLastOctet) : "0";

  // Meter store and tariffs prefill from storage: the three per-ring sync
  // intervals, the manual tariff prices (the import and export price of both
  // energy tariffs and the gas price) and the dynamic tariffs switch.
  el.inpRfsSyncHours.value =
      (settings && settings.rfsSyncHoursMinutes) ? String(settings.rfsSyncHoursMinutes) : "10";
  el.inpRfsSyncDays.value =
      (settings && settings.rfsSyncDaysMinutes) ? String(settings.rfsSyncDaysMinutes) : "60";
  el.inpRfsSyncMonths.value =
      (settings && settings.rfsSyncMonthsMinutes) ? String(settings.rfsSyncMonthsMinutes) : "360";
  el.inpTariff1.value =
      (settings && Number.isFinite(settings.tariff1ImportPricePerKwh)) ? String(settings.tariff1ImportPricePerKwh) : "0";
  el.inpTariff2.value =
      (settings && Number.isFinite(settings.tariff2ImportPricePerKwh)) ? String(settings.tariff2ImportPricePerKwh) : "0";
  el.inpTariff1Export.value =
      (settings && Number.isFinite(settings.tariff1ExportPricePerKwh)) ? String(settings.tariff1ExportPricePerKwh) : "0";
  el.inpTariff2Export.value =
      (settings && Number.isFinite(settings.tariff2ExportPricePerKwh)) ? String(settings.tariff2ExportPricePerKwh) : "0";
  el.inpTariffGas.value =
      (settings && Number.isFinite(settings.tariffGasPricePerM3)) ? String(settings.tariffGasPricePerM3) : "0";

  // The scheduled tariff changes ("Effective from"): only a pending schedule
  // (a non-zero effective instant) fills both fields — the rate it takes over
  // at and the local date-time it arrives at. An empty date means no change
  // is scheduled, so both fields stay empty.
  tariffScheduleFields().forEach((entry) =>
  {
    const fromEpoch = (settings && Number.isFinite(settings[entry.fromKey])) ? settings[entry.fromKey] : 0;
    const scheduledRate = (settings && Number.isFinite(settings[entry.scheduledKey])) ? settings[entry.scheduledKey] : 0;

    if (fromEpoch > 0)
    {
      entry.rate.value = String(scheduledRate);
      entry.from.value = epochToDatetimeLocalText(fromEpoch);
    }
    else
    {
      entry.rate.value = "";
      entry.from.value = "";
    }
  });

  el.inpNetworkCosts.value =
      (settings && Number.isFinite(settings.networkCostsPerMonthEuro)) ? String(settings.networkCostsPerMonthEuro) : "0";
  el.inpDynamicTariffs.checked = !!(settings && settings.dynamicTariffsEnabled);
  updateDynamicTariffsLabels();
  updateRfsWearEstimate();

  fillSelect(el.selCountry, choices.countries);

  const mbus = mbusOptions(choices.mbusTypes || []);

  [el.selMbus1, el.selMbus2, el.selMbus3, el.selMbus4].forEach((select) =>
  {
    fillSelect(select, mbus.values, mbus.labels);
  });

  const savedMbus = (settings && settings.mbus) || [];

  if (settings)
  {
    el.selCountry.value = settings.country;
    fillProfiles(settings.country, settings.profileId);

    const channels = [el.selMbus1, el.selMbus2, el.selMbus3, el.selMbus4];

    savedMbus.forEach((selection, index) =>
    {
      if (channels[index] && mbus.values.includes(selection))
      {
        channels[index].value = selection;
      }
    });
  }
  else
  {
    el.selCountry.value = (choices.countries && choices.countries[0]) || "NL";
    fillProfiles(el.selCountry.value, null);
  }

  //-- A device without a stored M-Bus selection defaults channel 1 to the
  //-- gas meter: an Auto channel is never declared to the parser, so its
  //-- readings are never decoded and gas logging would stay off until the
  //-- operator sets the type by hand. A stored selection — an explicit Auto
  //-- included — always round-trips unchanged.
  const gasValue = "expected:gas";

  if (!savedMbus[0] && mbus.values.includes(gasValue))
  {
    el.selMbus1.value = gasValue;
  }
}

function saveSettings(event)
{
  event.preventDefault();
  el.settingsMessage.textContent = "Saving...";

  // The switch position maps to the stored RX selection: the fixed live
  // UART0 pin or the test generator marker.
  const source = sourceChoices();
  const rxGpio = el.srcToggle.checked ? source.testGpio : source.liveGpio;

  // The interval is validated by clamping: below the minimum becomes the
  // minimum, above the maximum becomes the maximum, and the field shows the
  // value that will actually be applied.
  let interval = parseInt(el.inpInterval.value, 10);

  if (!Number.isFinite(interval) || (interval < 2))
  {
    interval = 2;
  }

  if (interval > 600)
  {
    interval = 600;
  }

  el.inpInterval.value = String(interval);

  // The polarity switch position maps to the stored rxInverted flag; it only
  // affects live reception, the test generator opens no UART.
  const rxInverted = el.rxPolarityToggle.checked ? "1" : "0";

  // The Tx polarity switch position maps to the stored txInverted flag; it
  // governs both copies of every UART0 forwarding burst.
  const txInverted = el.txPolarityToggle.checked ? "1" : "0";

  // The board display switch position maps to the stored displayEnabled
  // flag (1 drives the piggyback board, 0 selects "No Display"); the
  // rotation switch position maps to the stored displayFlipped flag; the
  // timeout field is clamped to the published bounds.
  const displayEnabled = el.displayBoardToggle.checked ? "0" : "1";
  const displayFlipped = el.displayRotationToggle.checked ? "1" : "0";
  const displayTimeoutMinutes = clampDisplayTimeout();

  // The broker port is clamped like the interval: an unusable value becomes
  // the default 1883 whenever a broker is named at all.
  let mqttPort = parseInt(el.inpMqttPort.value, 10);
  const mqttBroker = (el.inpMqttBroker.value || "").trim();

  if (!Number.isFinite(mqttPort) || (mqttPort < 1) || (mqttPort > 65535))
  {
    mqttPort = (mqttBroker.length > 0) ? 1883 : 0;
  }

  el.inpMqttPort.value = String(mqttPort);

  // The broadcast interval is clamped to 0..86400; 0 keeps publication off.
  let mqttInterval = parseInt(el.inpMqttInterval.value, 10);

  if (!Number.isFinite(mqttInterval) || (mqttInterval < 0))
  {
    mqttInterval = 0;
  }

  if (mqttInterval > 86400)
  {
    mqttInterval = 86400;
  }

  el.inpMqttInterval.value = String(mqttInterval);

  // The hostname is stored lowercase; the fixed IP keeps only a valid last
  // octet (anything unusable means plain DHCP).
  const hostname = (el.inpHostname.value || "").trim().toLowerCase();
  el.inpHostname.value = hostname;

  let fixedIp = parseInt(el.inpFixedIp.value, 10);

  if (!Number.isFinite(fixedIp) || (fixedIp < 1))
  {
    fixedIp = 0;
  }

  if (fixedIp > 254)
  {
    fixedIp = 254;
  }

  el.inpFixedIp.value = String(fixedIp);

  // The three per-ring rfs sync intervals and the manual tariff prices (the
  // import and export price of both energy tariffs and the gas price) are
  // clamped to the published bounds; the wear estimates follow the values
  // that will be applied. The switch position maps to the stored
  // dynamicTariffsEnabled flag.
  const rfsSyncHours = clampRfsSync(el.inpRfsSyncHours);
  const rfsSyncDays = clampRfsSync(el.inpRfsSyncDays);
  const rfsSyncMonths = clampRfsSync(el.inpRfsSyncMonths);
  updateRfsWearEstimate();
  const tariff1 = clampTariff(el.inpTariff1);
  const tariff2 = clampTariff(el.inpTariff2);
  const tariff1Export = clampTariff(el.inpTariff1Export);
  const tariff2Export = clampTariff(el.inpTariff2Export);
  const tariffGas = clampTariff(el.inpTariffGas);
  const networkCosts = clampNetworkCosts(el.inpNetworkCosts);
  const dynamicTariffs = el.inpDynamicTariffs.checked ? "1" : "0";

  // The scheduled tariff changes ("Effective from"): a date demands a usable
  // rate (the save is refused otherwise, so a schedule can never go pending
  // without a price); an empty date clears the schedule and nothing travels.
  // The instant rides as the UTC epoch second the browser converts the local
  // date-time to, and the rate is clamped to the device bounds like the live
  // prices.
  let scheduleError = "";
  let scheduleBody = "";

  tariffScheduleFields().forEach((entry) =>
  {
    const fromText = (entry.from.value || "").trim();

    if (fromText === "")
    {
      return;
    }

    const fromEpoch = datetimeLocalToEpochSeconds(fromText);
    const rateText = (entry.rate.value || "").trim();

    if (rateText === "")
    {
      scheduleError = entry.label + ": a scheduled rate is required with the effective date";
      return;
    }

    if (!Number.isFinite(parseFloat(rateText)))
    {
      scheduleError = entry.label + ": the scheduled rate is not a usable price";
      return;
    }

    const clampedRate = clampTariff(entry.rate);
    scheduleBody += "&" + entry.scheduledKey + "=" + encodeURIComponent(clampedRate) +
                    "&" + entry.fromKey + "=" + encodeURIComponent(fromEpoch);
  });

  if (scheduleError !== "")
  {
    el.settingsMessage.textContent = "Rejected: " + scheduleError + ". The active configuration is preserved.";
    return;
  }

  const body = "cmd=save" +
               "&rxGpio=" + encodeURIComponent(rxGpio) +
               "&rxInverted=" + rxInverted +
               "&txInverted=" + txInverted +
               "&displayEnabled=" + displayEnabled +
               "&displayFlipped=" + displayFlipped +
               "&displayTimeoutMinutes=" + encodeURIComponent(displayTimeoutMinutes) +
               "&interval=" + encodeURIComponent(interval) +
               "&country=" + encodeURIComponent(el.selCountry.value) +
               "&profileId=" + encodeURIComponent(el.selProfile.value) +
               "&mbus1=" + encodeURIComponent(el.selMbus1.value) +
               "&mbus2=" + encodeURIComponent(el.selMbus2.value) +
               "&mbus3=" + encodeURIComponent(el.selMbus3.value) +
               "&mbus4=" + encodeURIComponent(el.selMbus4.value) +
               "&mqttBroker=" + encodeURIComponent(mqttBroker) +
               "&mqttPort=" + encodeURIComponent(mqttPort) +
               "&mqttUser=" + encodeURIComponent((el.inpMqttUser.value || "").trim()) +
               // The password field only travels when the operator typed a
               // new one: an absent field keeps the stored password (an
               // explicitly emptied field after typing clears it).
               (state.mqttPasswordChanged
                   ? "&mqttPassword=" + encodeURIComponent(el.inpMqttPassword.value || "")
                   : "") +
               "&mqttTopTopic=" + encodeURIComponent((el.inpMqttTopic.value || "").trim()) +
               "&mqttClientId=" + encodeURIComponent((el.inpMqttClientId.value || "").trim()) +
               "&mqttSubTopic=" + encodeURIComponent((el.inpMqttSubTopic.value || "").trim()) +
               "&mqttInterval=" + encodeURIComponent(mqttInterval) +
               "&hostname=" + encodeURIComponent(hostname) +
               "&fixedIp=" + encodeURIComponent(fixedIp) +
               "&rfsSyncHours=" + encodeURIComponent(rfsSyncHours) +
               "&rfsSyncDays=" + encodeURIComponent(rfsSyncDays) +
               "&rfsSyncMonths=" + encodeURIComponent(rfsSyncMonths) +
               "&tariff1=" + encodeURIComponent(tariff1) +
               "&tariff2=" + encodeURIComponent(tariff2) +
               "&tariff1Export=" + encodeURIComponent(tariff1Export) +
               "&tariff2Export=" + encodeURIComponent(tariff2Export) +
               "&tariffGas=" + encodeURIComponent(tariffGas) +
               "&networkCosts=" + encodeURIComponent(networkCosts) +
               "&dynamicTariffs=" + dynamicTariffs +
               scheduleBody;

  wsSend(body);

  //-- On the Contract group the same [Save] press also saves the energy
  //-- contract: the document is rebuilt from the basic setup fields (the
  //-- box stays hidden, so a rebuild can never lose a hand edit) and
  //-- posted beside the settings save. A build that misses a required
  //-- field reports itself and skips the contract save only.
  if (document.querySelector('input[name="settingsSection"]:checked').value === "contract")
  {
    contractSaveFromSettings();
  }
}

function handleSaveResult(message)
{
  if (message.ok)
  {
    el.settingsMessage.textContent = "Configuration activated and stored.";
  }
  else
  {
    el.settingsMessage.textContent = "Rejected: " + message.error + ". The active configuration is preserved.";
  }
}

//-- --------------------------------------------------------------------------
//-- Telegrams view
//-- --------------------------------------------------------------------------

function setTelegramState(message)
{
  el.telegramState.textContent = message;
}

// The plain scrolling log window over the retained records was dropped from
// this view: the newest accepted telegram is shown directly in the decoded
// summary and its raw view, so the pushed list only names the newest
// sequence here. The detail pane is filled once automatically and then stays
// frozen on that record. Show starts a live follow (the button becomes
// Pause): every newly accepted telegram is shown until Pause freezes the
// shown record again.
function renderTelegramList(telegrams)
{
  // The telegram list has landed: retire the loading popup of the screen
  // (the decoded record itself lands with the telegram frame).
  hideWaitingOverlay();

  if (telegrams.length === 0)
  {
    // Only a never-filled pane is hidden: a shown detail survives an empty
    // list so the decode summary and raw telegram never blink away.
    if (state.selectedSeq === null)
    {
      el.telegramDetail.hidden = true;
      setTelegramState("No telegram accepted yet.");
    }
    return;
  }

  state.latestSeq = telegrams[0].sequence;

  // While Show is running every newly accepted telegram replaces the shown
  // record in the decode summary and raw view; after Pause the pane stays
  // frozen on the last shown record. Without any selection yet the pane is
  // filled once so it is never empty.
  if (state.followLatest && (telegrams[0].sequence !== state.selectedSeq))
  {
    selectTelegram(telegrams[0].sequence);
  }
  else if (state.selectedSeq === null)
  {
    selectTelegram(state.latestSeq);
  }
}

function selectTelegram(sequence)
{
  state.selectedSeq = sequence;
  el.telegramDetail.hidden = false;
  wsSend("cmd=telegram&seq=" + encodeURIComponent(sequence));
  wsSend("cmd=raw&seq=" + encodeURIComponent(sequence));
}

// The device stores field timestamps as ISO 8601 (2026-11-18T12:15:07); the
// summary table shows them day first instead: 18-11-2026 - 12:15:07. Text
// that does not match the ISO shape is returned unchanged.
function formatFieldTimestamp(text)
{
  const iso = /^(\d{4})-(\d{2})-(\d{2})T(\d{2}:\d{2}:\d{2})/.exec(text || "");

  if (!iso)
  {
    return text || "";
  }

  return iso[3] + "-" + iso[2] + "-" + iso[1] + " - " + iso[4];
}

function renderDetail(detail)
{
  const meta = detail.meta;

  // A message without a usable meta must never blank the shown record:
  // keep the previous summary and raw view untouched instead.
  if (!meta || (typeof meta.sequence !== "number"))
  {
    return;
  }

  // The decoded record has landed: retire the loading popup of the screen.
  hideWaitingOverlay();

  el.recordMeta.textContent = "#" + meta.sequence + " · meter time " + (meta.meterTimeText || "unavailable") +
                              " · captured " + formatUptime(meta.receivedUptimeMs) +
                              " after boot · profile " + meta.profileId +
                              " · meter version " + meta.reportedVersion +
                              " · " + (meta.crcVerified ? "CRC verified" : "CRC absent") +
                              " · " + meta.rawLength + " raw bytes";

  el.recordNotes.textContent = meta.notes ? ("Diagnostics: " + meta.notes) : "";

  const tbody = el.summaryTable.tBodies[0];
  tbody.textContent = "";

  const disabledMask = meta.disabledChannelsMask || 0;
  const presentChannels = new Set();
  const readingChannels = new Set();

  (detail.fields || []).forEach((field) =>
  {
    if (field.mbusChannel > 0)
    {
      presentChannels.add(field.mbusChannel);

      if (field.obis === ("0-" + field.mbusChannel + ":24.2.1") && field.value !== "")
      {
        readingChannels.add(field.mbusChannel);
      }
    }
  });

  (detail.fields || []).forEach((field) =>
  {
    // Disabled channels are omitted from the decoded summary while their
    // lines remain visible in the raw telegram below.
    if (field.mbusChannel > 0 && ((disabledMask >> field.mbusChannel) & 1))
    {
      return;
    }

    const row = document.createElement("tr");
    const cells = [
      field.obis,
      field.name,
      // An empty value string marks an unavailable reading; a measured zero
      // keeps its own text and stays distinguishable.
      (field.value === "") ? "(unavailable)" : field.value,
      field.unit,
      field.hasTimestamp ? formatFieldTimestamp(field.timestamp) : "",
      (field.mbusChannel > 0) ? ("ch " + field.mbusChannel) : "",
    ];

    cells.forEach((text, index) =>
    {
      const cell = document.createElement("td");
      cell.textContent = text;

      // The value column (index 2): measured numbers align right so the
      // digits line up, text values and unavailable readings align left.
      if (index === 2)
      {
        cell.className = (field.value !== "" && !field.valueIsText) ? "valueNumeric" : "valueText";
      }

      row.appendChild(cell);
    });

    tbody.appendChild(row);
  });

  // A channel that published fields but no reading is shown as unavailable.
  presentChannels.forEach((channel) =>
  {
    if ((disabledMask >> channel) & 1)
    {
      return;
    }

    if (!readingChannels.has(channel))
    {
      const row = document.createElement("tr");
      const cells = ["0-" + channel + ":24.2.1", "mbusRdng", "(unavailable)", "", "", "ch " + channel];

      cells.forEach((text, index) =>
      {
        const cell = document.createElement("td");
        cell.textContent = text;

        if (index === 2)
        {
          cell.className = "valueText";
        }

        row.appendChild(cell);
      });

      tbody.appendChild(row);
    }
  });

  setTelegramState("");
}

//-- --------------------------------------------------------------------------
//-- Realtime power view
//-- --------------------------------------------------------------------------

// Replica of the TFT power panel: one centre-zero bar per phase plus Total
// on the same ladder the display uses (the device sends the picked scale,
// so both present the same numbers). One head line above each bar carries
// the phase name left, the measured watt centred (the only coloured text:
// red consumption, green feed-in) and the ampere and volt chips right.
// Below the bars a vertical-bar history follows the total power
// across the last 100 accepted measurements kept by the device: one
// centre-zero bar per accepted telegram on hairline scale division lines.
const POWER_ROWS =
[
  {label: "Phase 1"},
  {label: "Phase 2"},
  {label: "Phase 3"},
  {label: "Total"},
];

// The device keeps and sends the newest 100 accepted total watts for the
// bar history (one sample per accepted telegram, oldest first); this cap
// also guards the local fallback of older firmware without the array.
const POWER_HISTORY_MAX = 100;

const powerRowRefs = [];
let powerTimer = null;

// Hover popup of the total power history: with the mouse over the plot the
// bar under the cursor is labelled with its meter time and its total watts.
// powerSparkLayout keeps the drawing geometry of the newest frame,
// powerHoverX the x position of the mouse inside the canvas (null: outside).
let powerSparkLayout = null;
let powerHoverX = null;
let powerTip = null;

// Scale ladder step of the newest power frame: kept for redraws (resizes)
// that happen without a fresh message.
let lastPowerScale = 500;

function buildPowerRows()
{
  el.powerRows.textContent = "";
  powerRowRefs.length = 0;

  POWER_ROWS.forEach((row) =>
  {
    const rowDiv = document.createElement("div");
    rowDiv.className = "powerRow";

    // One head line per bar: phase name left, measured watt centred and
    // the ampere and volt chips right (only the watt is coloured).
    const value = document.createElement("div");
    value.className = "powerWatt";

    const label = document.createElement("span");
    label.className = "powerPhaseLabel";
    label.textContent = row.label;

    const watts = document.createElement("span");
    watts.className = "powerWattValue";

    const chips = document.createElement("span");
    chips.className = "powerChips";

    const ampsChip = document.createElement("span");
    ampsChip.className = "chip";

    const voltsChip = document.createElement("span");
    voltsChip.className = "chip";

    chips.appendChild(ampsChip);
    chips.appendChild(voltsChip);
    value.appendChild(label);
    value.appendChild(watts);
    value.appendChild(chips);

    const track = document.createElement("div");
    track.className = "powerBarTrack";

    const consumeFill = document.createElement("div");
    consumeFill.className = "powerBarFill consume";

    const produceFill = document.createElement("div");
    produceFill.className = "powerBarFill produce";

    const zeroLine = document.createElement("div");
    zeroLine.className = "powerBarZero";

    const tickLeft = document.createElement("span");
    tickLeft.className = "powerTick left";

    const tickMid = document.createElement("span");
    tickMid.className = "powerTick mid";
    tickMid.textContent = "0";

    const tickRight = document.createElement("span");
    tickRight.className = "powerTick right";

    track.appendChild(consumeFill);
    track.appendChild(produceFill);
    track.appendChild(zeroLine);
    track.appendChild(tickLeft);
    track.appendChild(tickMid);
    track.appendChild(tickRight);

    rowDiv.appendChild(value);
    rowDiv.appendChild(track);
    el.powerRows.appendChild(rowDiv);

    powerRowRefs.push({label: label, watts: watts, ampsChip: ampsChip, voltsChip: voltsChip,
                       consumeFill: consumeFill, produceFill: produceFill, tickLeft: tickLeft,
                       tickRight: tickRight});
  });
}

function formatWatt(watts)
{
  const rounded = Math.round(watts);
  const sign = (rounded < 0) ? "-" : ((rounded > 0) ? "+" : "");
  return sign + Math.abs(rounded).toLocaleString("en-GB") + " W";
}

function renderPower(message)
{
  // The realtime frame has landed (valid or not): retire the loading popup
  // of the Phase Load screen.
  hideWaitingOverlay();

  if (state.screen !== "power")
  {
    return;
  }

  if (!message.valid)
  {
    el.powerPanel.hidden = true;
    return;
  }

  el.powerPanel.hidden = false;

  if (powerRowRefs.length === 0)
  {
    buildPowerRows();
  }

  el.powerTelegram.textContent = message.testMode ? "test data" : "";
  el.powerScaleLabel.textContent = "Bar scale " + message.scale + " W · the same ladder the display uses";
  lastPowerScale = message.scale;

  const values = [message.phases[0], message.phases[1], message.phases[2], message.total];

  values.forEach((entry, index) =>
  {
    const row = powerRowRefs[index];
    const watts = (typeof entry.watts === "number") ? entry.watts : 0;
    const fraction = Math.min(1, Math.abs(watts) / message.scale);

    row.consumeFill.style.width = (watts < 0) ? (fraction * 50).toFixed(2) + "%" : "0%";
    row.produceFill.style.width = (watts > 0) ? (fraction * 50).toFixed(2) + "%" : "0%";

    row.tickLeft.textContent = "-" + message.scale;
    row.tickRight.textContent = String(message.scale);

    // Only the watt text takes the red/green colouring; the phase label and
    // the chips keep their own fixed styling.
    row.watts.textContent = formatWatt(watts);
    row.watts.classList.toggle("consume", watts < 0);
    row.watts.classList.toggle("produce", watts > 0);

    const amps = (typeof entry.amps === "number") ? entry.amps : 0;
    const volts = (typeof entry.volts === "number") ? entry.volts : 0;
    row.ampsChip.textContent = (amps >= 0 ? "" : "-") + Math.abs(amps).toFixed(2) + " A";
    row.voltsChip.textContent = volts.toFixed(1) + " V";
    row.voltsChip.classList.toggle("dim", volts <= 0);
  });

  // The device keeps the last 100 accepted total watts and sends them with
  // every frame, oldest first: the history then always shows the last 100
  // accepted measurements, across reloads, reconnects and view switches.
  // Without the array (older firmware) fall back to sampling the pushed
  // frames locally: one sample per newly accepted telegram.
  if (Array.isArray(message.history))
  {
    state.powerHistory = message.history.slice(-POWER_HISTORY_MAX).map((entry) =>
    {
      // Current firmware sends {watts, time} objects; a plain number from
      // older firmware still renders (the tooltip then shows a dash).
      return (typeof entry === "number") ? {total: entry} : {total: entry.watts, time: entry.time};
    });
  }
  else if (message.sequence !== state.powerLastSeq)
  {
    state.powerLastSeq = message.sequence;
    state.powerHistory.push({seq: message.sequence, total: message.total.watts});

    while (state.powerHistory.length > POWER_HISTORY_MAX)
    {
      state.powerHistory.shift();
    }
  }

  drawPowerSpark(message.scale);
}

function cssVar(name, fallback)
{
  const value = getComputedStyle(document.documentElement).getPropertyValue(name).trim();
  return value || fallback;
}

function drawPowerSpark(scale)
{
  const canvas = el.powerSpark;

  if (canvas === null)
  {
    return;
  }

  const wrap = canvas.parentElement;
  const cssWidth = Math.max(240, wrap.clientWidth);
  const cssHeight = 130;
  const dpr = window.devicePixelRatio || 1;

  canvas.width = Math.round(cssWidth * dpr);
  canvas.height = Math.round(cssHeight * dpr);
  canvas.style.width = cssWidth + "px";
  canvas.style.height = cssHeight + "px";

  const ctx = canvas.getContext("2d");
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, cssWidth, cssHeight);

  const mid = cssHeight / 2;
  const padY = 10;
  const halfSpan = mid - padY;
  const consumeColor = "#ff3b30";
  const produceColor = "#34c759";
  const gridColor = cssVar("--separator", "rgba(60, 60, 67, 0.12)");
  const zeroColor = cssVar("--hairline", "rgba(60, 60, 67, 0.29)");
  const secondaryColor = cssVar("--secondary", "#6e6e73");

  // Very thin scale division lines every quarter of the ladder step, above
  // and below the zero line; the zero line itself stays a touch stronger.
  ctx.lineWidth = 0.5;

  [0.25, 0.5, 0.75, 1].forEach((fraction) =>
  {
    const offset = fraction * halfSpan;
    ctx.strokeStyle = gridColor;
    ctx.beginPath();
    ctx.moveTo(0, mid - offset);
    ctx.lineTo(cssWidth, mid - offset);
    ctx.moveTo(0, mid + offset);
    ctx.lineTo(cssWidth, mid + offset);
    ctx.stroke();
  });

  ctx.strokeStyle = zeroColor;
  ctx.beginPath();
  ctx.moveTo(0, mid);
  ctx.lineTo(cssWidth, mid);
  ctx.stroke();

  // Ladder labels follow the bar sides: consumption (the signed-negative
  // watts) grows up so its scale reads at the top, feed-in hangs down with
  // its scale at the bottom, like the used/returned panels of the graphs.
  ctx.font = "10px " + cssVar("--mono", "monospace");
  ctx.fillStyle = secondaryColor;
  ctx.textBaseline = "top";
  ctx.fillText("-" + scale + " W", 4, padY - 8 < 0 ? 0 : padY - 8);
  ctx.textBaseline = "bottom";
  ctx.fillText("+" + scale + " W", 4, cssHeight);

  const samples = state.powerHistory;

  if (samples.length === 0)
  {
    powerSparkLayout = null;
    updatePowerTooltip();
    return;
  }

  // One slot per retained sample so the bars keep a steady pitch as the
  // history fills up; the bar stays inside its slot.
  const slot = cssWidth / samples.length;
  const barWidth = Math.max(1, Math.min(10, Math.floor(slot * 0.65)));

  // Mirrored ladder like the used/returned graph panels: the signed-negative
  // consumption watts map above the zero line and the positive feed-in ones
  // below it, so red consumption grows up and green feed-in hangs down.
  function yOf(total)
  {
    const clamped = Math.max(-scale, Math.min(scale, total));
    return mid + (clamped / scale) * halfSpan;
  }

  function centreOf(index)
  {
    return (samples.length === 1) ? (cssWidth / 2) : ((index + 0.5) * slot);
  }

  // Centre-zero bars: consumption grows red above the zero line, feed-in
  // hangs green below it (the same sides the used/returned graph panels
  // use), with a brighter cap at the value end so even the thinnest bars
  // stay readable.
  samples.forEach((sample, index) =>
  {
    const produce = sample.total >= 0;
    const barHeight = Math.max(1, Math.abs(yOf(sample.total) - mid));
    const x = centreOf(index) - barWidth / 2;

    ctx.fillStyle = produce ? "rgba(52, 199, 89, 0.7)" : "rgba(255, 59, 48, 0.7)";
    ctx.fillRect(x, produce ? mid : (mid - barHeight), barWidth, barHeight);

    ctx.fillStyle = produce ? produceColor : consumeColor;
    ctx.fillRect(x, produce ? (mid + barHeight - 1) : (mid - barHeight), barWidth, 1);
  });

  // The latest reading as a glowing dot above the newest bar.
  const last = samples[samples.length - 1];
  const lastX = centreOf(samples.length - 1);
  const lastY = yOf(last.total);
  const lastColor = (last.total < 0) ? consumeColor : produceColor;

  ctx.beginPath();
  ctx.arc(lastX, lastY, 6, 0, Math.PI * 2);
  ctx.fillStyle = (last.total < 0) ? "rgba(255, 59, 48, 0.25)" : "rgba(52, 199, 89, 0.25)";
  ctx.fill();
  ctx.beginPath();
  ctx.arc(lastX, lastY, 3, 0, Math.PI * 2);
  ctx.fillStyle = lastColor;
  ctx.fill();

  // Keep the hover popup in step with the freshly drawn bars (a redraw runs
  // on every power frame and on every resize while the mouse may still sit
  // over the plot).
  powerSparkLayout = {samples: samples, slot: slot, cssWidth: cssWidth};
  updatePowerTooltip();
}

function updatePowerTooltip()
{
  if (powerTip === null)
  {
    powerTip = document.createElement("div");
    powerTip.className = "powerTooltip";
    powerTip.hidden = true;
    el.powerSpark.parentElement.appendChild(powerTip);
  }

  const layout = powerSparkLayout;

  if ((layout === null) || (layout.samples.length === 0) || (powerHoverX === null))
  {
    powerTip.hidden = true;
    return;
  }

  const index = Math.min(layout.samples.length - 1,
                         Math.max(0, Math.floor(powerHoverX / layout.slot)));
  const sample = layout.samples[index];

  // One slot per sample (the drawing's own pitch): the bar centre of the
  // hovered slot; a lone sample sits in the middle like on the canvas.
  const centre = (layout.samples.length === 1) ? (layout.cssWidth / 2) : ((index + 0.5) * layout.slot);

  powerTip.textContent = (sample.time || "--:--:--") + "  ·  " + formatWatt(sample.total);
  powerTip.hidden = false;

  // Centre the popup above the hovered bar and push it back from the edges
  // so it never sticks out of the plot.
  const half = powerTip.offsetWidth / 2;
  const left = Math.min(layout.cssWidth - half, Math.max(half, centre));
  powerTip.style.left = (el.powerSpark.offsetLeft + left) + "px";
  powerTip.style.top = (el.powerSpark.offsetTop + 2) + "px";
}

function powerPollDelayMs()
{
  const intervalSeconds = (state.lastStatus && state.lastStatus.intervalSeconds) ? state.lastStatus.intervalSeconds : 5;
  const delay = Math.min(5000, intervalSeconds * 1000);
  return Math.max(1000, delay);
}

// The realtime view refreshes at least every five seconds; with a shorter
// read interval it follows that cadence instead. Device pushes on every
// accepted telegram keep the bars fresh in between.
function updatePowerPolling()
{
  clearTimeout(powerTimer);
  powerTimer = null;

  if (state.screen !== "power")
  {
    return;
  }

  powerTimer = setTimeout(() =>
  {
    wsSend("cmd=power");
    updatePowerPolling();
  }, powerPollDelayMs());
}

//-- --------------------------------------------------------------------------
//-- RingFile view
//-- --------------------------------------------------------------------------

// The device walks the ring its answer names ("ring" echoes the requested
// period) newest to oldest and answers cmd=ringfile&ring=<period> with
// every retained record in that order: the table simply follows the frame.
// Rows are built with textContent only.

// One entry per on-device ring: digits = width of the wall-clock period key
// the device sends (YYMMDDhh / YYMMDD / YYMM), title = first column header,
// unit = singular wording of the state line.
const RINGS =
{
  hours: {digits: 8, title: "Hour", unit: "hour"},
  days: {digits: 6, title: "Day", unit: "day"},
  months: {digits: 4, title: "Month", unit: "month"},
};

function setRingFileState(message)
{
  el.ringFileState.textContent = message;
}

// The ring the radio group currently selects; unknown or missing states
// fall back to the hours default.
function selectedRing()
{
  const checked = document.querySelector('input[name="ringFileChoice"]:checked');

  return (checked && RINGS[checked.value]) ? checked.value : "hours";
}

// Requests the table of the currently selected ring.
function sendRingFile()
{
  wsSend("cmd=ringfile&ring=" + selectedRing());
}

// The wall-clock period key as the user reads it: 26111916 becomes
// "2026-11-19 16" in the hours ring, 261119 becomes "2026-11-19" in the
// days ring and 2611 becomes "2026-11" in the months ring. Text that is
// not all digits is returned unchanged.
function formatRingKey(key, digits)
{
  const text = String(key).padStart(digits, "0");

  if (!/^\d+$/.test(text))
  {
    return text;
  }

  const date = "20" + text.slice(0, 2) + "-" + text.slice(2, 4);

  if (digits <= 4)
  {
    return date;
  }

  const full = date + "-" + text.slice(4, 6);

  return (digits <= 6) ? full : (full + " " + text.slice(6, 8));
}

function renderRingFileList(message)
{
  // The ring table has landed: retire the loading popup of the screen.
  hideWaitingOverlay();

  const tbody = el.ringFileTable.tBodies[0];
  tbody.textContent = "";

  const ring = RINGS[message.ring] ? message.ring : selectedRing();
  const info = RINGS[ring];
  el.ringFileKeyHeader.textContent = info.title;

  const records = message.records || [];

  if (records.length === 0)
  {
    setRingFileState(message.available
                     ? "No " + info.unit + " records stored yet (is the clock synchronised?)."
                     : "The meter store is not running on the device.");
    return;
  }

  setRingFileState(records.length + " " + info.unit +
                   ((records.length === 1) ? " record" : " records") + " shown, newest first" +
                   (message.available ? "" : " (the device walk did not finish)"));

  records.forEach((record) =>
  {
    const row = document.createElement("tr");
    const cells = [
      formatRingKey(record.key, info.digits),
      (typeof record.edT1 === "number") ? record.edT1.toFixed(3) : "-",
      (typeof record.edT2 === "number") ? record.edT2.toFixed(3) : "-",
      (typeof record.erT1 === "number") ? record.erT1.toFixed(3) : "-",
      (typeof record.erT2 === "number") ? record.erT2.toFixed(3) : "-",
      (typeof record.gas === "number") ? record.gas.toFixed(3) : "-",
      (typeof record.ti === "number") ? record.ti.toFixed(2) : "-",
      (typeof record.te === "number") ? record.te.toFixed(2) : "-",
      (typeof record.tG === "number") ? record.tG.toFixed(2) : "-",
      (typeof record.nc === "number") ? record.nc.toFixed(2) : "-",
    ];

    cells.forEach((text, index) =>
    {
      const cell = document.createElement("td");
      cell.textContent = text;

      // The measured columns align right so the digits of successive
      // periods line up; the period column keeps the default left.
      if (index > 0)
      {
        cell.className = "valueNumeric";
      }

      row.appendChild(cell);
    });

    tbody.appendChild(row);
  });
}

//-- --------------------------------------------------------------------------
//-- Events view
//-- --------------------------------------------------------------------------

// The ring stores EEYYMMDDhhmmss as a number. Format its wall-clock fields
// directly instead of passing them through the browser's time-zone conversion.
function formatEventTimestamp(timestamp)
{
  const text = String(timestamp).padStart(14, "0");

  if (!/^\d{14}$/.test(text))
  {
    return text;
  }

  return text.slice(0, 4) + "-" + text.slice(4, 6) + "-" + text.slice(6, 8) + " " +
         text.slice(8, 10) + ":" + text.slice(10, 12) + ":" + text.slice(12, 14);
}

function setEventsState(message)
{
  el.eventsState.textContent = message;
}

function renderEvents(message)
{
  hideWaitingOverlay();

  const tbody = el.eventsTable.tBodies[0];
  tbody.textContent = "";

  // The API keeps its oldest-first contract for other clients; this view is
  // presented newest first as requested in #112.
  const records = (message && Array.isArray(message.records)) ? message.records.slice().reverse() : [];

  if (!message || !message.available)
  {
    setEventsState("The event log is not available on the device.");
    return;
  }

  if (records.length === 0)
  {
    setEventsState("No events retained yet.");
    return;
  }

  setEventsState(records.length + " event" + ((records.length === 1) ? "" : "s") +
                 " shown, newest first.");

  records.forEach((record) =>
  {
    const row = document.createElement("tr");
    const cells = [
      formatEventTimestamp(record.timestamp),
      String(record.subsystem || ""),
      String(record.reason || ""),
    ];

    cells.forEach((text) =>
    {
      const cell = document.createElement("td");
      cell.textContent = text;
      row.appendChild(cell);
    });

    tbody.appendChild(row);
  });
}

function refreshEventsView()
{
  setEventsState("Loading the event log from /api/v3/events...");

  fetch("/api/v3/events", {cache: "no-store"})
    .then((response) =>
    {
      if (!response.ok)
      {
        throw new Error("HTTP " + response.status);
      }

      return response.json();
    })
    .then((data) =>
    {
      renderEvents(data);
    })
    .catch((error) =>
    {
      setEventsState("Could not load the event log: " + error.message + ".");
      hideWaitingOverlay();
    });
}

//-- --------------------------------------------------------------------------
//-- RFS history editor (Edit view)
//-- --------------------------------------------------------------------------

// The Edit view reads and revises one meter ring through the bounded typed
// SPA API (GET/POST /api/v3/ringedit). Opening the view always shows an
// empty screen: selecting Hours, Days or Months only names the ring and
// nothing is read until [Load] fetches the snapshot. [Cancel] discards the
// pending edits of the shown ring (and an in-flight load) and returns to
// that empty state; typed drafts survive switching the radio group and
// leaving the view, and reappear when the ring is loaded again. [Save]
// (below the table) posts the candidate as one transaction: the store
// validates every value and pin, repairs the calendar keys it previewed and
// swaps the ring atomically, so the browser never touches a file or a path.
// A successful save clears the table back to the empty screen; a failed one
// keeps the draft and names the reason.
//
// Each row shows the period key and the five cumulative readings read-only,
// a consumption input next to each reading (kWh or m³) and the three
// editable period amounts; the stored network costs figure stays a
// separate read-only historical value. A consumption edit keeps the row's
// current draft reading and sets the immediately older reading to the
// difference — the same explicit-edits-newest-to-oldest rebuild the store
// applies, so the result never depends on typing order. The newest (open
// period) record is locked: the logger rewrites it every minute and the
// store refuses its edit; the oldest row has no older baseline, so its use
// cells stay unavailable. Cumulative readings must not rise going back in
// time per recorded channel: equal readings (genuine zero use — a register
// that did not advance, say Tariff 1 flat while Tariff 2 moves) are valid
// and never red; only reversed readings (the older row above the newer
// row) are invalid, shown red with a tooltip. A channel that never advances
// (every period holds the same reading) records no use at all and reads as
// unavailable.
//
// Descent issues do not refuse a Save outright: the first [Save] press
// turns the button into [Are you sure?] and the second posts the ring
// anyway with a confirm flag, which makes the store accept the candidate
// as it stands (the values themselves are still bound-checked). Fields
// that can never be saved (unusable entries, broken keys, out-of-range
// amounts) keep blocking the button.
//
// [Fill gaps] answers the runs this rule punishes: when periods between two
// correct readings stored the same value, or only crept by one stored 0.001
// step — the pattern left behind when the device stood switched off and the
// meter value only resurfaces, relatively high, at the first reading after
// it was plugged in again — the difference between the newer and the older
// correct reading is spread evenly over the empty periods as pending use
// edits, the spike above the run included: the high reading itself is the
// correct newer anchor, its consumption to the run becomes one of the
// spread steps. These are the same explicit consumption edits an operator
// would type, reviewable in the table and discarded by [Cancel]. Runs the
// editor cannot anchor (no correct reading above or below) are reported
// instead of invented; a run whose two correct readings sit closer than one
// stored 0.001 step per gap cannot be spread at all — no three-decimal
// descent fits — so its equal readings stay valid as the meter not
// measurably advancing (the store re-checks the same rule). A strict-
// descending creep that reaches the oldest row has no lower anchor and is
// valid history: it is left as it stands.
//
// At [Load] every row that an [Fill gaps] pass would move (its readings do
// not advance on from the row below) gets a checked box in front of its
// period key. The operator can turn boxes off to keep single empty periods
// empty: turning one off also turns off the older empty periods below it
// (the spread simply stops there). [Fill gaps] then spreads over the
// checked rows only, the correct reading above them staying the anchor as
// always.
//
// A missed period — a record that carries neither Tariff 1 nor Tariff 2
// for Import nor Export (all four electricity registers zero: no telegram
// arrived during its period) — is badged "Missed", and [Load] enters its
// repair proposal right away: a pending use edit on the row above spreads
// the difference between the correct readings above and below (the same
// millivalue spread as above), or, when no three-decimal spread fits,
// carries the older reading forward with a zero use (the meter did not
// measurably advance through the missed periods; a zero use is valid and
// the never-advancing rule keeps such a channel unavailable). [Save] stays
// disabled until the draft holds edits; the status line names that state.
//
// [Add Tariffs] answers the records the store never priced: when a record
// holds no tariff amounts at all (all three EUR amounts zero), the button
// fills its three amounts heuristically for whichever ring is loaded
// (Hours, Days or Months) — the record's own usage (its readings minus the
// immediately older row's) times the fixed tariff prices from Settings,
// each register priced with its own rate — as ordinary pending amount
// edits. Records that already carry amounts (history is never repriced),
// the locked newest record and the oldest row (no older baseline) are left
// alone and reported.

// Wire names of the five channels' consumption edits and the three period
// amounts (the typed API's keys), in payload order.
const RING_EDIT_CONSUMPTION_FIELDS = ["edT1", "edT2", "erT1", "erT2", "gas"];
const RING_EDIT_AMOUNT_FIELDS = ["ti", "te", "tg"];

// Where the values come from and go: per-channel units for the tooltips.
const RING_EDIT_CHANNEL_UNITS = ["kWh", "kWh", "kWh", "kWh", "m³"];
const RING_EDIT_CHANNEL_NAMES = ["Import T1", "Import T2", "Export T1", "Export T2", "gas"];
const RING_EDIT_AMOUNT_NAMES = ["Import €", "Export € (credit)", "Gas €"];

const ringEditor =
{
  // Ring whose snapshot is currently shown (null: nothing loaded yet).
  loadedRing: null,
  // The last server snapshot (the single source of truth for pins).
  snapshot: null,
  // Per-ring pending edits, kept when switching rings or leaving the view:
  // rows[key] = {consumption: {channel: cell}, amounts: {index: cell}}
  // with cell = {text, value, invalid}; value is the entered number and
  // invalid the field-level explanation (null when the entry is usable).
  drafts: {hours: null, days: null, months: null},
  // Per-ring gap selection built at [Load] (null until then): checked[row]
  // is true while the row's gap box is on, false once the operator turned
  // it off, and undefined on rows without a box.
  gapSelection: {hours: null, days: null, months: null},
  // True while a Save is in flight (buttons and inputs are frozen).
  saving: false,
  // True while [Fill gaps] or [Save] runs: every editor control (radio
  // group, all buttons and the gap checkboxes) is disabled until the
  // operation is done, so nothing can be pressed underneath it.
  busy: false,
  // True after a [Save] press found descent issues left: the button reads
  // [Are you sure?] and the next press posts the ring anyway (any typed
  // edit, fill or load disarms it again).
  confirmForce: false,
  // Token of the latest [Load] fetch; a [Cancel] or a newer load bumps it,
  // so a response that arrives after the table was cleared is dropped
  // instead of resurrecting the table.
  loadSeq: 0,
};

function ringEditRing()
{
  const checked = document.querySelector('input[name="ringEditChoice"]:checked');

  return (checked && RINGS[checked.value]) ? checked.value : "hours";
}

function setRingEditState(message)
{
  el.ringEditState.textContent = message;
}

function setRingEditHint(message)
{
  el.ringEditHint.textContent = message;
  el.ringEditHint.hidden = (message === "");
}

function ringEditDraft(ring)
{
  if (ringEditor.drafts[ring] === null)
  {
    ringEditor.drafts[ring] = {rows: {}};
  }

  return ringEditor.drafts[ring];
}

function ringEditDraftRow(draft, key)
{
  if (draft.rows[key] === undefined)
  {
    draft.rows[key] = {consumption: {}, amounts: {}};
  }

  return draft.rows[key];
}

function ringEditHasEdits(draft)
{
  return Object.keys(draft.rows).some((key) =>
  {
    const row = draft.rows[key];

    return (Object.keys(row.consumption).length > 0) ||
           (Object.keys(row.amounts).length > 0);
  });
}

// Parses one entered value the way the store validates it: a finite
// number, positive use (amounts may go negative: the export is a credit),
// inside the supported range and not finer than the stored precision.
function ringEditParse(text, isConsumption)
{
  const trimmed = text.trim();

  if (trimmed === "")
  {
    return {value: null, invalid: "empty — clear the field to undo the edit"};
  }

  const value = Number(trimmed.replace(",", "."));

  if (!Number.isFinite(value))
  {
    return {value: null, invalid: "not a number"};
  }

  if (isConsumption)
  {
    if (value < 0.0)
    {
      return {value: null, invalid: "use must not be negative (a zero use carries the older " +
                                    "reading forward through a missed period)"};
    }

    if (value > 99999.999)
    {
      return {value: null, invalid: "use is out of range (max 99999.999)"};
    }

    if (Math.abs(value * 1000 - Math.round(value * 1000)) > 0.001)
    {
      return {value: null, invalid: "use accepts at most three decimals (kWh and m³ precision)"};
    }
  }
  else
  {
    if (Math.abs(value) > 99999.99)
    {
      return {value: null, invalid: "amount is out of range (-99999.99 .. 99999.99)"};
    }

    if (Math.abs(value * 100 - Math.round(value * 100)) > 0.001)
    {
      return {value: null, invalid: "amount accepts at most two decimals (EUR cents)"};
    }
  }

  return {value: value, invalid: null};
}

// Rebuilds the draft readings from the snapshot plus the explicit
// consumption edits, newest to oldest per channel (the store's algorithm):
// an edit to A's use keeps A's current draft reading and sets the reading
// of the immediately older row to reading(A) − use. The result is
// independent of the order the edits were typed in.
function ringEditRebuild(snapshot, draft)
{
  const count = snapshot.records.length;
  const readings = snapshot.records.map((record) => record.readings.slice());
  const edited = snapshot.records.map(() => ({}));

  for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
  {
    for (let index = 0; index < count; index++)
    {
      const row = draft.rows[String(snapshot.records[index].key)];
      const cell = (row !== undefined) ? row.consumption[channel] : undefined;

      if ((cell === undefined) || (cell.value === null) || (index + 1 >= count))
      {
        continue;
      }

      readings[index + 1][channel] =
        Math.round((readings[index][channel] - cell.value) * 1000) / 1000;
      edited[index + 1][channel] = true;
    }
  }

  return {readings: readings, edited: edited};
}

// True when the row's use input cannot be edited: the newest row and the
// row carrying the open period are rewritten by the logger with every
// store snapshot, so the store refuses any edit that leans on them.
function ringEditIsLockedRow(snapshot, index)
{
  return (index === 0) || (snapshot.clockSynced &&
                           (snapshot.records[index].key === snapshot.openPeriodKey));
}

// True when the pair at index advanced by no more than one stored step: the
// older reading stored the same value (the gap itself) or sits exactly one
// 0.001 below it — the creep a device outage leaves behind, where the logger
// could not reach the meter and the period only advanced by the smallest
// --------------------------------------------------------------------------
// Well-formed-ring repair model (issue #28)
//
// A well-formed ring (the months.rfs model) runs sequential keys, monotonic
// cumulative readings per register, non-negative plausible use, and amounts
// filled for every row with use. The classifier walks each channel's chain
// from the newest row and marks every record:
//   trusted     — on the monotonic chain (step to the nearest trusted newer
//                 row within 0..cap, the cap per ring kind)
//   missing     — inside a zero run between non-zero rows (no telegram
//                 arrived: the record carries nothing)
//   unavailable — inside a zero run at either end of the channel (the
//                 register did not exist or was off there)
//   suspect     — broke the chain (negative step or implausibly large)
// Contiguous runs of suspect+missing records are the repair regions: each is
// spread per channel between the nearest trusted readings above and below
// (equal anchors come out flat — the valid state in which one register held
// while another rose), and the repaired rows' amounts are recomputed from
// the repaired use times the fixed tariff prices.
const RING_PLAUSIBILITY_CAP = {
  hours: {elec: 100, gas: 10},
  days: {elec: 1000, gas: 100},
  months: {elec: 3000, gas: 300},
};

//-- The smallest plausible step per ring kind: the median-cap walk never
//-- drops below it, so a channel that legitimately sits at zero steps
//-- (a flat register) keeps its real jumps.
const RING_PLAUSIBILITY_FLOOR = {
  hours: {elec: 5, gas: 5},
  days: {elec: 60, gas: 60},
  months: {elec: 300, gas: 300},
};

function ringEditClassify(snapshot)
{
  const count = snapshot.records.length;
  const caps = (RING_PLAUSIBILITY_CAP[snapshot.ring] !== undefined)
    ? RING_PLAUSIBILITY_CAP[snapshot.ring]
    : RING_PLAUSIBILITY_CAP.hours;
  const floor = RING_PLAUSIBILITY_FLOOR[snapshot.ring] !== undefined
    ? RING_PLAUSIBILITY_FLOOR[snapshot.ring]
    : RING_PLAUSIBILITY_FLOOR.hours;
  const kind = [];
  const regions = [];

  for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
  {
    const values = snapshot.records.map((record) => record.readings[channel]);
    const cap = (channel < 4) ? caps.elec : caps.gas;
    const base = (channel < 4) ? floor.elec : floor.gas;

    // Zero runs: at either end of the channel they are unavailable, in
    // between they are missing records.
    const kinds = new Array(count).fill("suspect");
    let runStart = -1;

    for (let row = 0; row <= count; row++)
    {
      const zero = (row < count) && (values[row] === 0);

      if (zero && (runStart < 0))
      {
        runStart = row;
        continue;
      }

      if (!zero && (runStart >= 0))
      {
        const atEnd = (runStart === 0) || (row - 1 === count - 1);

        for (let index = runStart; index < row; index++)
        {
          kinds[index] = atEnd ? "unavailable" : "missing";
        }

        runStart = -1;
      }
    }

    // The plausibility limit for this channel: the floor, raised by twenty
    // times the median of ALL consecutive steps. The median of every step
    // (not only the trusted ones) cannot be polluted by a corrupted
    // neighbourhood: a halved reading reads as one outlier jump against an
    // otherwise flat channel, so the limit stays at the floor and the jump
    // breaks the chain instead of becoming the anchor that condemns the
    // whole older half of the channel.
    const diffs = [];

    for (let row = 0; row + 1 < count; row++)
    {
      diffs.push(Math.abs(values[row] - values[row + 1]));
    }

    diffs.sort((a, b) => a - b);

    const median = diffs.length > 0 ? diffs[Math.floor(diffs.length / 2)] : 0;
    const limit = Math.min(cap, Math.max(base, 20 * median));

    // The monotonic chain from the newest row over the trusted rows.
    let lastTrusted = -1;

    for (let row = 0; row < count; row++)
    {
      if (kinds[row] !== "suspect")
      {
        continue;
      }

      if (lastTrusted < 0)
      {
        kinds[row] = "trusted";
        lastTrusted = row;
        continue;
      }

      const step = values[lastTrusted] - values[row];

      if ((step >= 0) && (step <= limit))
      {
        kinds[row] = "trusted";
        lastTrusted = row;
      }
    }

    kind.push(kinds);

    // Contiguous runs of suspect+missing records are the repair regions.
    let regionStart = -1;

    for (let row = 0; row < count; row++)
    {
      const repair = (kinds[row] === "suspect") || (kinds[row] === "missing");

      if (repair && (regionStart < 0))
      {
        regionStart = row;
      }
      else if (!repair && (regionStart >= 0))
      {
        regions.push({channel: channel, start: regionStart, end: row - 1});
        regionStart = -1;
      }
    }

    if (regionStart >= 0)
    {
      regions.push({channel: channel, start: regionStart, end: count - 1});
    }
  }

  return {kind: kind, regions: regions};
}

// Spreads one repair region per channel between the nearest trusted readings
// above and below it. Equal anchors come out flat (zero use — the valid state
// in which the register held while another rose); a positive difference
// spreads evenly with the rounding remainder; a reversed or missing anchor is
// reported, never invented. The operator's checkboxes trim the region; the
// use edits enter on the row above each moved reading, the same shape the
// table's use fields take. Pure — it reads the stored readings and writes
// nothing.
function ringEditPlanRepairs(snapshot, selection)
{
  const count = snapshot.records.length;
  const digits = RINGS[snapshot.ring].digits;
  const classified = ringEditClassify(snapshot);
  const fills = [];
  const skipped = [];
  const checked = (selection !== undefined) ? selection.checked : undefined;

  for (const region of classified.regions)
  {
    const channel = region.channel;
    const kinds = classified.kind[channel];
    const name = RING_EDIT_CHANNEL_NAMES[channel];

    let start = region.start;
    let end = region.end;

    if (checked !== undefined)
    {
      while ((start <= end) && (checked[start] === false))
      {
        start++;
      }

      while ((end >= start) && (checked[end] === false))
      {
        end--;
      }

      if (start > end)
      {
        continue;
      }
    }

    const range = formatRingKey(snapshot.records[start].key, digits) + ".." +
                  formatRingKey(snapshot.records[end].key, digits);

    let top = -1;

    for (let row = start - 1; row >= 0; row--)
    {
      if (kinds[row] === "trusted")
      {
        top = row;
        break;
      }
    }

    let bottom = -1;

    for (let row = end + 1; row < count; row++)
    {
      if (kinds[row] === "trusted")
      {
        bottom = row;
        break;
      }
    }

    if (top < 0)
    {
      skipped.push(name + " " + range + ": no trusted reading above the region");
      continue;
    }

    if (bottom < 0)
    {
      skipped.push(name + " " + range + ": no trusted reading below the region");
      continue;
    }

    const values = snapshot.records.map((record) => record.readings[channel]);
    const topM = Math.round(values[top] * 1000);
    const bottomM = Math.round(values[bottom] * 1000);
    const diffM = topM - bottomM;

    if (diffM < 0)
    {
      skipped.push(name + " " + range + ": the older reading sits above the newer one");
      continue;
    }

    const steps = end - start + 1;
    const cells = [];
    let current = topM;
    let broken = false;

    for (let row = top; row <= end - 1; row++)
    {
      const target = topM - Math.round(diffM * (row - top + 1) / (steps + 1));
      const useM = current - target;

      if ((useM < 0) || (useM > 99999999))
      {
        skipped.push(name + " " + range + ": the spread could not be expressed as use");
        broken = true;
        break;
      }

      cells.push({row: row, use: useM / 1000});
      current = target;
    }

    if (broken)
    {
      continue;
    }

    fills.push({channel: channel, first: start, start: start, end: end,
                status: "filled", reason: "", cells: cells});
  }

  return {fills: fills, skipped: skipped, classified: classified};
}

// Analyses one channel's maximal runs of readings that never measurably
// advanced (a gap where the same value — or one stored 0.001 step lower —
// was stored between two correct readings, the pattern left behind when the
// device was switched off and the meter value only resurfaces at the next
// correct reading) and classifies each run the way [Fill gaps] treats it —
// the single classification both the fill pass and the Save validation
// share, so they can never disagree:
//  filled     — evenly spreadable; cells holds the use edits to enter
//  minDescent — equal run reaching the oldest row; smallest-step spread
//  thin       — the bounding correct readings sit closer than one stored
//               step per gap, so no three-decimal spread exists: the
//               equal readings inside the zone (the moved rows through
//               the lower boundary pair) are tolerated as no measurable
//               use, exactly what such history cannot distinguish
//  blocked    — leans on a row the editor cannot move (locked, oldest)
//  noAnchor   — the gap sits under no newer correct reading
//  none       — nothing to move (its pair rides on the locked rule, or a
//               strictly descending creep reaches the oldest row)
// selection — optional row mask of the [Fill gaps] plan pass: rows whose
//             gap box is turned off (false) take no part in the spread.
// Pure — it reads the draft values and writes nothing.

// A record of a missed period: no telegram arrived during its period, so
// the record carries neither Tariff 1 nor Tariff 2 for Import nor Export —
// all four electricity registers are zero. Gas is irrelevant to the rule.
function ringEditIsMissedRecord(record)
{
  return (record.readings[0] === 0) && (record.readings[1] === 0) &&
         (record.readings[2] === 0) && (record.readings[3] === 0);
}


// Enters the repair proposal of every missed period as a pending (auto
// tagged) use edit on the newer row, at [Load] time: the operator sees a
// calculated value in the field and [Save] is enabled right away. A
// channel that already carries an edit keeps it; [Cancel] discards the
// proposals like any other pending edit.



// Plans the [Fill gaps] pass over the current draft readings: every run of
// equal readings ringEditAnalyzeRuns classifies as spreadable is entered
// as use edits; thin, blocked and unanchored runs are reported with their
// reason instead of invented. Checked groups no run covers are replaced by
// the per-channel spread between the trustworthy rows outside them
// (ringEditPlanCheckedRegions). The optional selection is the gap checkbox
// mask (rows turned off are left empty). Pure — it writes nothing and
// returns {fills: [run], skipped: [reason]} so the pass is reviewable in
// tests.
function ringEditPlanGapFills(snapshot, rebuilt, selection)
{
  //-- The repair model reads the stored readings; the rebuilt draft rides
  //-- along for the callers that hand it in.
  return ringEditPlanRepairs(snapshot, selection);
}

// Plans the [Add Tariffs] pass over the current candidate: every record
// that stores no tariff amounts at all (all three EUR amounts zero) is
// valued heuristically with the fixed tariff prices from Settings — the
// record's own usage times the price of its own register, the same pair
// difference the store values a blank amount with when it imports a csv:
//   Import € = used T1 × Tariff 1 Delivered + used T2 × Tariff 2 Delivered
//   Export € = returned T1 × Tariff 1 Received + returned T2 × Tariff 2 Received
//   Gas €    = gas m³ × Tariff Gas
// for whichever ring is loaded (Hours, Days or Months): the usage is the
// record's readings minus the immediately older row's readings, clamped at
// zero (counters never fall), taken from the rebuilt draft readings so a
// pending consumption edit is priced too. Records that already carry
// amounts (history is never repriced), records with pending amount edits
// of their own, the locked newest (open-period) record and the oldest row
// (no older baseline) are left alone and reported. Pure — it reads the
// draft values and writes nothing, returning {fills: [{index, amounts,
// changed}], skipped: [{index, reason}]} so the pass is reviewable in
// tests.
function ringEditPlanTariffFills(snapshot, draft, rebuilt, settings)
{
  const count = snapshot.records.length;
  const digits = RINGS[snapshot.ring].digits;
  const fills = [];
  const skipped = [];

  for (let index = 0; index < count; index++)
  {
    const record = snapshot.records[index];
    const rowDraft = draft.rows[String(record.key)];

    //-- A record carries tariffs when any of its three stored amounts is
    //-- non-zero: only the records with none are filled.
    if (record.amounts.some((amount) => Math.abs(amount) >= 0.005))
    {
      continue;
    }

    if (ringEditIsLockedRow(snapshot, index))
    {
      skipped.push({index: index,
                    reason: formatRingKey(record.key, digits) +
                            ": the locked newest (open-period) record is recalculated by " +
                            "the logger"});
      continue;
    }

    if (index === count - 1)
    {
      skipped.push({index: index,
                    reason: formatRingKey(record.key, digits) +
                            ": the oldest record has no older baseline to derive its usage " +
                            "from"});
      continue;
    }

    if ((rowDraft !== undefined) && (Object.keys(rowDraft.amounts).length > 0))
    {
      skipped.push({index: index,
                    reason: formatRingKey(record.key, digits) +
                            ": already carries pending amount edits"});
      continue;
    }

    //-- The record's own usage per channel: the pair difference towards
    //-- the immediately older row, clamped at zero.
    const used = [];

    for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
    {
      const delta = rebuilt.readings[index][channel] - rebuilt.readings[index + 1][channel];

      used.push(Math.max(0.0, delta));
    }

    //-- Each register prices with its own fixed rate (a dual-register
    //-- meter's T2 energy never rides the T1 rate), rounded to EUR cents.
    const amounts =
    [
      Math.round((used[0] * settings.tariff1ImportPricePerKwh +
                  used[1] * settings.tariff2ImportPricePerKwh) * 100.0) / 100.0,
      Math.round((used[2] * settings.tariff1ExportPricePerKwh +
                  used[3] * settings.tariff2ExportPricePerKwh) * 100.0) / 100.0,
      Math.round(used[4] * settings.tariffGasPricePerM3 * 100.0) / 100.0,
    ];

    //-- An amount that computes to what the record already stores is no
    //-- edit at all; a record whose three amounts all stay is left alone.
    const changed = [];

    for (let amount = 0; amount < amounts.length; amount++)
    {
      if (Math.abs(amounts[amount] - record.amounts[amount]) >= 0.005)
      {
        changed.push(amount);
      }
    }

    if (changed.length > 0)
    {
      fills.push({index: index, amounts: amounts, changed: changed});
    }
  }

  return {fills: fills, skipped: skipped};
}

// Reads the gap selection of a fresh snapshot (built at [Load], the moment
// the empty periods are constated): every row an [Fill gaps] pass would
// move — a run's rows between two correct readings, on any channel that
// advances — gets its box, initially on. The stored readings classify the
// rows, so the boxes stay put while the operator types.
function ringEditDetectGaps(snapshot)
{
  const classified = ringEditClassify(snapshot);
  const checked = new Array(snapshot.records.length).fill(undefined);

  //-- Every row a repair region covers arrives checked: the operator turns
  //-- boxes off to keep a row out of the repair, there is no cascade.
  for (const region of classified.regions)
  {
    for (let row = region.start; row <= region.end; row++)
    {
      checked[row] = true;
    }
  }

  return {checked: checked};
}

// One gap checkbox changed. Turning a box off also turns off every older
// gap row (the operator left that empty period out, so the spread simply
// stops there — re-checking the older rows one by one re-arms them). The
// pending automatic spreads no longer match the selection and are dropped
// (typed use and amount edits stay kept): [Fill gaps] redoes them over the
// checked rows only.
function ringEditGapToggled(index, checked)
{
  if (ringEditor.saving || ringEditor.busy)
  {
    return;
  }

  const snapshot = ringEditor.snapshot;
  const selection = ringEditor.gapSelection[snapshot.ring];

  if (selection === null)
  {
    return;
  }

  selection.checked[index] = checked;

  //-- The candidate changed under an armed confirmation: it has to be armed
  //-- again. Entered repairs stay; [Fill gaps] redoes them over the checked
  //-- rows.
  ringEditor.confirmForce = false;
  renderRingEditorTable();

  setRingEditState("Gap selection changed — press [Fill gaps] to repair the checked " +
                   "records.");
  setRingEditHint("");
}

// Field-level validity of the whole candidate: entered values plus the
// reversal rule over the rebuilt draft readings of every
// recorded channel. Returns per-row maps of invalid explanations for the
// consumption inputs, the amount inputs, the reading cells and the key.
function ringEditValidate(snapshot, draft, rebuilt)
{
  const count = snapshot.records.length;
  const invalidConsumption = snapshot.records.map(() => ({}));
  const invalidAmount = snapshot.records.map(() => ({}));
  const invalidReading = snapshot.records.map(() => ({}));
  const invalidKey = new Array(count).fill(null);

  // Split of the issues: fields that can never be saved at all (hard:
  // unusable entries, amounts out of range, broken keys) versus the
  // descent rule's own flags, which a confirmed [Save] may accept.
  let hardIssues = 0;
  let descentIssues = 0;

  for (let index = 0; index < count; index++)
  {
    const record = snapshot.records[index];
    const row = draft.rows[String(record.key)];

    // A key the store previewed a repair for is not an issue: the Save
    // relabels it itself (the row shows the preview instead). Only a key
    // problem the anchor cannot resolve (no repair offered) blocks.
    if ((record.keyProblem !== "") && !record.keyRepair)
    {
      invalidKey[index] = record.keyProblem;
      hardIssues++;
    }

    if (row === undefined)
    {
      continue;
    }

    for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
    {
      const cell = row.consumption[channel];

      if ((cell !== undefined) && (cell.invalid !== null))
      {
        invalidConsumption[index][channel] = cell.invalid;
        hardIssues++;
      }
    }

    for (let amount = 0; amount < RING_EDIT_AMOUNT_FIELDS.length; amount++)
    {
      const cell = row.amounts[amount];

      if ((cell !== undefined) && (cell.invalid !== null))
      {
        invalidAmount[index][amount] = cell.invalid;
        hardIssues++;
      }
    }
  }

  for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
  {
    let advances = false;

    for (let index = 1; index < count; index++)
    {
      if (rebuilt.readings[index][channel] !== rebuilt.readings[0][channel])
      {
        advances = true;
        break;
      }
    }

    if (!advances)
    {
      // A channel that never advances records no use at all (an unused
      // tariff register, a meter without gas): unavailable, equal readings
      // stay valid.
      continue;
    }

    for (let index = 0; index + 1 < count; index++)
    {
      // The pair under the locked newest row cannot be repaired while the
      // logger keeps rewriting that record, so it is checked again (and
      // fillable) once the period closes instead of blocking the Save of
      // every other row.
      if (ringEditIsLockedRow(snapshot, index))
      {
        continue;
      }

      const newer = rebuilt.readings[index][channel];
      const older = rebuilt.readings[index + 1][channel];

      // Equal readings are valid zero use: a register that did not advance
      // (the meter's Tariff 1 flat while Tariff 2 moves, say) is real
      // history and never red. Only a reversed pair (the older row above
      // the newer row) is a descent issue.
      if (older > newer)
      {
        // A missed record (no telegram arrived: the record carries neither
        // Tariff 1 nor Tariff 2 for Import nor Export) explains its own
        // zero readings: the repair proposal enters on the row above it.
        const reason = ringEditIsMissedRecord(snapshot.records[index])
          ? "missed period " +
            formatRingKey(snapshot.records[index].key, RINGS[snapshot.ring].digits) +
            ": no telegram arrived — the record carries neither Tariff 1 nor Tariff 2 for " +
            "Import nor Export; the repair proposal enters on the use field of the row above " +
            "(or run [Fill gaps])"
          : "the " + RING_EDIT_CHANNEL_NAMES[channel] + " reading of " +
            formatRingKey(snapshot.records[index + 1].key, RINGS[snapshot.ring].digits) +
            " is not lower than the newer reading (a meter reset or discontinuity)";

        invalidReading[index][channel] = reason;
        invalidReading[index + 1][channel] = reason;
        descentIssues++;

        //-- The use input of the newer row produced this pair: mark it too
        //-- unless its own entry already explained the field.
        if (invalidConsumption[index][channel] === undefined)
        {
          invalidConsumption[index][channel] = reason;
        }
      }
    }
  }

  return {consumption: invalidConsumption, amounts: invalidAmount, readings: invalidReading,
          key: invalidKey, hard: hardIssues, descent: descentIssues};
}

// ---------------------------------------------------------------- Load / Cancel / Save

// Return the view to its empty, not-loaded screen: no table, Save off, the
// given state line. Typed drafts are left untouched (only [Cancel] discards
// the shown ring's edits, a successful [Save] its own). A pending [Load]
// response is invalidated so it cannot repaint the cleared table.
function ringEditShowEmpty(message)
{
  ringEditor.loadSeq++;
  ringEditor.snapshot = null;
  ringEditor.loadedRing = null;
  ringEditor.gapSelection = {hours: null, days: null, months: null};
  el.ringEditTableWrap.hidden = true;
  el.ringEditTable.tBodies[0].textContent = "";
  ringEditSetBusy(false);
  el.ringEditLoad.disabled = false;
  el.ringEditCancel.disabled = false;
  el.ringEditFillGaps.disabled = true;
  el.ringEditAddTariffs.disabled = true;
  ringEditor.confirmForce = false;
  ringEditUpdateSaveButtons(0);
  el.ringEditSave.disabled = true;
  el.ringEditSaveTop.disabled = true;
  setRingEditHint("");
  setRingEditState(message);
}

function ringEditLoad()
{
  const ring = ringEditRing();
  const seq = ++ringEditor.loadSeq;

  // A fresh snapshot is a fresh candidate: an armed [Are you sure?] from a
  // previous table never carries over to it.
  ringEditor.confirmForce = false;

  setRingEditState("Loading the " + ring + " ring from /api/v3/ringedit...");
  setRingEditHint("");
  el.ringEditLoad.disabled = true;

  fetch("/api/v3/ringedit?ring=" + ring, {cache: "no-store"})
    .then((response) =>
    {
      return response.json().then((data) =>
      {
        if (!response.ok)
        {
          throw new Error(data.error || ("HTTP " + response.status));
        }

        return data;
      });
    })
    .then((data) =>
    {
      // A [Cancel] or a newer [Load] cleared the view while this request was
      // in flight: drop the stale snapshot instead of repainting the table.
      if (seq !== ringEditor.loadSeq)
      {
        return;
      }

      ringEditor.snapshot = data;
      ringEditor.loadedRing = data.ring;

      // The gap boxes are read off the stored readings of this very
      // snapshot: [Load] is the moment the repair regions are classified.
      ringEditor.gapSelection[data.ring] = ringEditDetectGaps(data);

      renderRingEditorTable();

      const regions = ringEditClassify(data).regions;

      if (regions.length > 0)
      {
        const channels = new Set(regions.map((region) => region.channel));

        setRingEditHint("Repair regions detected on " + channels.size + " channel(s) — " +
                        "press [Fill gaps] to propose the repairs.");
      }
      else
      {
        setRingEditHint("");
      }
    })
    .catch((error) =>
    {
      if (seq !== ringEditor.loadSeq)
      {
        return;
      }

      ringEditShowEmpty("Could not load the " + ring + " ring: " + error.message + ".");
    });
}

// [Cancel]: discards the pending edits of the shown ring (and any load or
// repaint still in flight) and returns the view to its empty state
// (drafts of the other rings stay kept).
function ringEditCancel()
{
  const ring = ringEditor.loadedRing;

  if (ring !== null)
  {
    ringEditor.drafts[ring] = null;
  }

  ringEditShowEmpty("Edits discarded. Pick Hours, Days or Months and press Load to read a ring.");
}

// The hint line below the toolbar: while the loaded ring cannot anchor its
// calendar keys, explain why repairs are blocked.
function ringEditApplyAnchorHint()
{
  const snapshot = ringEditor.snapshot;

  if ((snapshot !== null) && !snapshot.anchorOk && (snapshot.anchorProblem !== ""))
  {
    setRingEditHint("Calendar keys: " + snapshot.anchorProblem + " — key repairs are blocked " +
                    "until it can be resolved.");
    return;
  }

  setRingEditHint("");
}

function ringEditChoiceChanged()
{
  const ring = ringEditRing();

  if (ringEditor.loadedRing === null)
  {
    setRingEditState("Pick a ring and press Load to read it (nothing is read until then).");
    setRingEditHint("");
    return;
  }

  if (ring === ringEditor.loadedRing)
  {
    ringEditApplyAnchorHint();
    return;
  }

  // Switching to another ring empties the screen: the table of the shown
  // ring is dropped and the view waits for a fresh [Load] of the newly
  // named ring (its typed draft stays kept in memory and reappears when
  // that ring is loaded again; a [Load] still in flight is dropped).
  ringEditShowEmpty("Screen cleared: press Load to read the " + ring +
                    " ring (its pending edits stay kept).");
}

function ringEditBuildRequest(snapshot, draft)
{
  const records = [];

  snapshot.records.forEach((record) =>
  {
    const row = draft.rows[String(record.key)];

    if ((row === undefined) ||
        ((Object.keys(row.consumption).length === 0) && (Object.keys(row.amounts).length === 0)))
    {
      return;
    }

    const entry = {index: record.index, checksum: record.checksum};
    const consumption = {};
    const amounts = {};

    Object.keys(row.consumption).forEach((channel) =>
    {
      const cell = row.consumption[channel];

      if (cell.value !== null)
      {
        consumption[RING_EDIT_CONSUMPTION_FIELDS[channel]] = cell.value;
      }
    });

    Object.keys(row.amounts).forEach((amount) =>
    {
      const cell = row.amounts[amount];

      if (cell.value !== null)
      {
        amounts[RING_EDIT_AMOUNT_FIELDS[amount]] = cell.value;
      }
    });

    if ((Object.keys(consumption).length === 0) && (Object.keys(amounts).length === 0))
    {
      return;
    }

    entry.consumption = consumption;
    entry.amounts = amounts;
    records.push(entry);
  });

  return {ring: snapshot.ring, count: snapshot.count,
          newestKey: (snapshot.records.length > 0) ? snapshot.records[0].key : 0,
          records: records};
}

function ringEditSave()
{
  const snapshot = ringEditor.snapshot;

  if ((snapshot === null) || ringEditor.saving)
  {
    return;
  }

  const ring = snapshot.ring;
  const draft = ringEditor.drafts[ring] || {rows: {}};
  const rebuilt = ringEditRebuild(snapshot, draft);
  const invalid = ringEditValidate(snapshot, draft, rebuilt);

  if (invalid.hard > 0)
  {
    setRingEditState("Save blocked: fix the red fields first.");
    return;
  }

  // Descent issues do not refuse the Save outright: the first press arms
  // the confirmation (the button becomes [Are you sure?]) and the second
  // posts the ring anyway, flag included, so the store accepts the
  // non-descending candidate as it stands.
  if ((invalid.descent > 0) && !ringEditor.confirmForce)
  {
    ringEditor.confirmForce = true;
    ringEditUpdateSaveButtons(invalid.hard);
    setRingEditState(invalid.descent + " descent issue(s) remain (readings not strictly " +
                     "descending). Press [Are you sure?] to save the " + ring + " ring anyway.");
    return;
  }

  const request = ringEditBuildRequest(snapshot, draft);

  if (ringEditor.confirmForce)
  {
    request.force = true;
  }

  ringEditor.confirmForce = false;
  const body = JSON.stringify(request);

  ringEditor.saving = true;
  ringEditSetBusy(true);
  ringEditUpdateSaveButtons(0);
  setRingEditState("Saving the " + ring + " ring...");

  // The write can take a very long time (the store rebuilds, journals and
  // swaps the ring): raise the popup the moment the request goes out, so a
  // frozen editor never looks like a stuck page (issue #50).
  showScreenLoading("The store rebuilds the " + ring + " ring, journals it and " +
                    "swaps it into place — this can take a while.",
                    "Saving in progress...");

  fetch("/api/v3/ringedit", {method: "POST", cache: "no-store",
                             headers: {"Content-Type": "application/json"}, body: body})
    .then((response) =>
    {
      return response.json().then((data) =>
      {
        if (!response.ok)
        {
          throw new Error(data.error || ("HTTP " + response.status));
        }

        return data;
      });
    })
    .then(() =>
    {
      // The store answered: the ring is durably in place — retire the
      // saving popup first, then clear the draft and return the view to
      // its empty screen, ready for the next Load.
      hideWaitingOverlay();
      ringEditor.drafts[ring] = null;
      ringEditor.saving = false;
      ringEditShowEmpty("The " + ring + " ring was saved (" + request.records.length +
                        " edited row(s) applied). Press Load to read it back.");
    })
    .catch((error) =>
    {
      // Validation, conflict or storage failure: the draft stays exactly
      // as typed so the operator can correct it. A refused confirmed Save
      // has to be confirmed again. Repaint first (restores the buttons and
      // Save's enabled state), then report the reason — reporting first
      // would let the repaint overwrite it.
      ringEditor.saving = false;
      ringEditor.confirmForce = false;
      ringEditSetBusy(false);
      // A refused save lifts the popup as well: the reason stays reported
      // in the status line below (issue #50).
      hideWaitingOverlay();
      renderRingEditorTable();

      // A descent refusal for a candidate the browser itself validated as
      // sound means the two sides classified the readings differently:
      // arm the confirmation right away, so the very next press posts the
      // ring anyway instead of refusing on every try.
      const refusedDescent = (request.force !== true) &&
                             (String(error.message).indexOf("must stay lower") >= 0);

      if (refusedDescent)
      {
        ringEditor.confirmForce = true;
        ringEditUpdateSaveButtons(0);
      }

      setRingEditState("Save failed: " + error.message +
                       (refusedDescent ? " Press [Are you sure?] to save the " + ring +
                                        " ring anyway." : " (your edits are kept)."));
    });
}

function ringEditDirty()
{
  const ring = ringEditor.loadedRing;

  return (ring !== null) && (ringEditor.drafts[ring] !== null) &&
         ringEditHasEdits(ringEditor.drafts[ring]);
}

// [Fill gaps]: spreads the difference between the two correct readings
// around every run of equal readings over the empty periods in between,
// as ordinary pending use edits (reviewable in the table, undoable per
// field or by [Cancel]). Runs the editor cannot anchor on both sides are
// reported instead of guessed at.
function ringEditFillGaps()
{
  const snapshot = ringEditor.snapshot;

  if ((snapshot === null) || ringEditor.saving || ringEditor.busy ||
      (snapshot.records.length < 2))
  {
    return;
  }

  // Every control is frozen until the pass is done and the table repainted.
  // A failure inside the pass must never leave the editor frozen: the
  // finally releases the freeze again and the catch reports the failure
  // (issue #26).
  ringEditSetBusy(true);

  try
  {
    ringEditRunFillGaps(snapshot);
  }
  catch (error)
  {
    setRingEditState("Fill gaps could not run: " + error.message + ".");
  }
  finally
  {
    ringEditSetBusy(false);
  }
}

// The [Fill gaps] pass itself; the freeze around it has a single owner
// (ringEditFillGaps). Pure planning plus the draft writes — the repaint and
// the status follow once the freeze is released.
function ringEditRunFillGaps(snapshot)
{
  const ring = snapshot.ring;
  const existing = ringEditor.drafts[ring] || {rows: {}};
  const selection = ringEditor.gapSelection[ring];
  const plan = ringEditPlanGapFills(snapshot, ringEditRebuild(snapshot, existing),
                                    (selection !== null) ? selection : undefined);

  if (plan.fills.length === 0)
  {
    setRingEditState("No repairable region found in the " + ring + " ring.");
    setRingEditHint(plan.skipped.length > 0 ? ("Not repaired: " +
                                               plan.skipped.join("; ")) : "");
    return;
  }

  const draft = ringEditDraft(ring);
  let cellsWritten = 0;

  plan.fills.forEach((fill) =>
  {
    for (let row = fill.first - 1; row <= fill.end; row++)
    {
      const rowDraft = draft.rows[String(snapshot.records[row].key)];

      if (rowDraft !== undefined)
      {
        delete rowDraft.consumption[fill.channel];
      }
    }

    fill.cells.forEach((cell) =>
    {
      const rowDraft = ringEditDraftRow(draft, String(snapshot.records[cell.row].key));

      rowDraft.consumption[fill.channel] = {text: cell.use.toFixed(3), value: cell.use,
                                            invalid: null};
      cellsWritten++;
    });
  });

  // The repaired rows' amounts follow from the repaired use: rebuild with
  // the use edits in, price every repaired record with the fixed tariff
  // prices, and enter the three amounts as pending edits.
  const settings = (state.config !== null) ? state.config.settings : null;
  const pricesReady = (settings !== null) &&
                      Number.isFinite(settings.tariff1ImportPricePerKwh) &&
                      Number.isFinite(settings.tariff2ImportPricePerKwh) &&
                      Number.isFinite(settings.tariff1ExportPricePerKwh) &&
                      Number.isFinite(settings.tariff2ExportPricePerKwh) &&
                      Number.isFinite(settings.tariffGasPricePerM3);

  const repaired = new Set();

  plan.fills.forEach((fill) =>
  {
    for (let row = fill.start; row <= fill.end; row++)
    {
      repaired.add(row);
    }
  });

  let amountsWritten = 0;
  const withUse = ringEditRebuild(snapshot, draft);

  if (pricesReady)
  {
    for (const row of repaired)
    {
      if (row >= snapshot.records.length - 1)
      {
        continue;   // the oldest row has no older baseline to use against
      }

      const used = withUse.readings[row].map((value, channel) =>
        Math.max(0, value - withUse.readings[row + 1][channel]));

      const amounts = [
        Math.round((used[0] * settings.tariff1ImportPricePerKwh +
                    used[1] * settings.tariff2ImportPricePerKwh) * 100.0) / 100.0,
        Math.round((used[2] * settings.tariff1ExportPricePerKwh +
                    used[3] * settings.tariff2ExportPricePerKwh) * 100.0) / 100.0,
        Math.round(used[4] * settings.tariffGasPricePerM3 * 100.0) / 100.0,
      ];

      const rowDraft = ringEditDraftRow(draft, String(snapshot.records[row].key));

      for (let amount = 0; amount < amounts.length; amount++)
      {
        rowDraft.amounts[amount] = {text: amounts[amount].toFixed(2),
                                    value: amounts[amount],
                                    invalid: null};
      }

      amountsWritten++;
    }
  }

  const rebuilt = ringEditRebuild(snapshot, draft);
  const invalid = ringEditValidate(snapshot, draft, rebuilt);

  // The candidate changed under an armed confirmation: the operator has to
  // arm [Are you sure?] again.
  ringEditor.confirmForce = false;

  const channels = new Set(plan.fills.map((fill) => fill.channel)).size;

  // Repaint first (restores the buttons and Save's enabled state), then
  // report what the pass did and what still blocks or needs a confirmation;
  // the freeze is released by the wrapper around this function.
  renderRingEditorTable();

  setRingEditState("Repaired " + repaired.size + " record(s) over " + channels +
                   " channel(s) — " + cellsWritten + " use value(s) and " + amountsWritten +
                   " amount row(s) entered, pending until saved." +
                   ((invalid.hard > 0) ? (" " + invalid.hard + " issue(s) block " + "Save.")
                             : ((invalid.descent > 0) ? (" " + invalid.descent +
                                                         " descent issue(s) remain: Save will " +
                                                         "ask you to confirm them.")
                                                      : " Save is ready.")));

  const hints = [];

  if (!snapshot.anchorOk && (snapshot.anchorProblem !== ""))
  {
    hints.push("Calendar keys: " + snapshot.anchorProblem + " — key repairs are blocked " +
               "until it can be resolved.");
  }

  if (!pricesReady)
  {
    hints.push("Amounts not recomputed: the fixed tariff prices have not arrived yet.");
  }

  if (plan.skipped.length > 0)
  {
    hints.push("Not repaired: " + plan.skipped.join("; "));
  }

  setRingEditHint(hints.join(" "));
}

// [Add Tariffs]: fills the three period amounts of every record that
// stores none (all three EUR amounts zero) with the heuristic
// ringEditPlanTariffFills computes — the record's own usage times the
// fixed tariff prices from Settings — as ordinary pending amount edits
// (reviewable with the modified tint, correctable per field, discarded by
// [Cancel] like any edit). Works on whichever ring is loaded (Hours, Days
// or Months); records that already carry amounts, records with pending
// amount edits of their own, the locked newest record and the oldest row
// are left alone and reported in the hint line.
function ringEditAddTariffs()
{
  const snapshot = ringEditor.snapshot;

  if ((snapshot === null) || ringEditor.saving || ringEditor.busy ||
      (snapshot.records.length < 2))
  {
    return;
  }

  const settings = (state.config !== null) ? state.config.settings : null;

  if ((settings === null) ||
      !Number.isFinite(settings.tariff1ImportPricePerKwh) ||
      !Number.isFinite(settings.tariff2ImportPricePerKwh) ||
      !Number.isFinite(settings.tariff1ExportPricePerKwh) ||
      !Number.isFinite(settings.tariff2ExportPricePerKwh) ||
      !Number.isFinite(settings.tariffGasPricePerM3))
  {
    //-- The fixed prices ride the config frame (the view open already asked
    //-- for it): ask again and name what is missing instead of guessing.
    wsSend("cmd=config");
    setRingEditState("The fixed tariff prices are not available yet: no configuration frame " +
                     "was received. Press [Add Tariffs] again once the Settings data has " +
                     "arrived.");
    return;
  }

  //-- Every control is frozen until the pass is done and the table repainted.
  ringEditSetBusy(true);

  const ring = snapshot.ring;
  const draft = ringEditDraft(ring);
  const plan = ringEditPlanTariffFills(snapshot, draft, ringEditRebuild(snapshot, draft),
                                       settings);

  let cellsWritten = 0;

  plan.fills.forEach((fill) =>
  {
    const rowDraft = ringEditDraftRow(draft, String(snapshot.records[fill.index].key));

    fill.changed.forEach((amount) =>
    {
      rowDraft.amounts[amount] = {text: fill.amounts[amount].toFixed(2),
                                  value: fill.amounts[amount],
                                  invalid: null};
      cellsWritten++;
    });
  });

  //-- The candidate changed under an armed confirmation: it has to be armed
  //-- again.
  ringEditor.confirmForce = false;

  // Release the freeze and repaint first (restores the buttons and Save's
  // enabled state), then report what the pass did and what it left alone.
  ringEditSetBusy(false);
  renderRingEditorTable();

  if (plan.fills.length === 0)
  {
    setRingEditState("No tariff amounts were added in the " + ring + " ring: " +
                     (plan.skipped.length === 0 ?
                      "no record without amounts has usage to price." :
                      "every record without amounts was left alone."));
  }
  else
  {
    setRingEditState("Added tariff amounts to " + plan.fills.length + " record(s) of the " +
                     ring + " ring: " + cellsWritten + " amount(s) entered from the fixed " +
                     "Tariff prices (usage × price), pending until [Save].");
  }

  const hints = [];

  if (plan.skipped.length > 0)
  {
    hints.push("Left alone: " + plan.skipped.map((item) => item.reason).join("; ") + ".");
  }

  setRingEditHint(hints.join(" "));
}

// ----------------------------------------------------------------------- rendering

function ringEditCell(text, className, tooltip)
{
  const cell = document.createElement("td");
  cell.textContent = text;
  cell.className = className;

  if (tooltip !== "")
  {
    cell.title = tooltip;
  }

  return cell;
}

// (Re)paints the whole table of the loaded snapshot, layering the kept
// draft of its ring over the stored values.
// The Save control exists twice — above the table (toolbar) and below it —
// and always as an identical pair: same label (Save / Are you sure?) and
// the same enabled state, driven from one place so the two can never
// disagree about what the next press will do.
function ringEditUpdateSaveButtons(hardIssues)
{
  const label = ringEditor.confirmForce ? "Are you sure?" : "Save";

  el.ringEditSave.textContent = label;
  el.ringEditSaveTop.textContent = label;
  el.ringEditSave.disabled = ringEditor.saving || ringEditor.busy || !ringEditDirty() ||
                             (hardIssues > 0);
  el.ringEditSaveTop.disabled = el.ringEditSave.disabled;
}

// Freezes (or releases) every ring editor control while [Fill gaps],
// [Add Tariffs] or [Save] is running: the ring radios, all six buttons
// and the gap checkboxes are disabled until the operation is done, so no
// press can slip in underneath it.
function ringEditSetBusy(busy)
{
  ringEditor.busy = busy;
  el.ringEditLoad.disabled = busy;
  el.ringEditCancel.disabled = busy;
  el.ringEditFillGaps.disabled = busy;
  el.ringEditAddTariffs.disabled = busy;
  el.ringEditSave.disabled = busy;
  el.ringEditSaveTop.disabled = busy;

  document.querySelectorAll('input[name="ringEditChoice"]').forEach((radio) =>
  {
    radio.disabled = busy;
  });

  el.ringEditTable.querySelectorAll("input.ringEditGapCheck").forEach((box) =>
  {
    box.disabled = busy || ringEditor.saving;
  });
}

function renderRingEditorTable()
{
  const snapshot = ringEditor.snapshot;
  const tbody = el.ringEditTable.tBodies[0];

  el.ringEditLoad.disabled = ringEditor.saving || ringEditor.busy;
  el.ringEditCancel.disabled = ringEditor.saving || ringEditor.busy;
  el.ringEditFillGaps.disabled = ringEditor.saving || ringEditor.busy ||
                                 (snapshot.records.length < 2);
  el.ringEditAddTariffs.disabled = ringEditor.saving || ringEditor.busy ||
                                   (snapshot.records.length < 2);

  tbody.textContent = "";
  el.ringEditTableWrap.hidden = false;
  el.ringEditKeyHeader.textContent = RINGS[snapshot.ring].title;

  const ring = snapshot.ring;
  const draft = ringEditor.drafts[ring] || {rows: {}};
  const rebuilt = ringEditRebuild(snapshot, draft);
  const invalid = ringEditValidate(snapshot, draft, rebuilt);
  const digits = RINGS[ring].digits;
  const count = snapshot.records.length;
  const selection = (ringEditor.gapSelection[ring] !== null) ? ringEditor.gapSelection[ring]
                                                             : {checked: []};

  if (count === 0)
  {
    setRingEditState("The " + ring + " ring holds no records yet (is the clock synchronised?).");
    ringEditor.confirmForce = false;
    ringEditUpdateSaveButtons(0);
    el.ringEditSave.disabled = true;
    el.ringEditSaveTop.disabled = true;
    ringEditApplyAnchorHint();
    return;
  }

  // A channel that never advances (every period holds the same reading)
  // records no use at all: it reads as unavailable, and the descent rule
  // (and the store's check) skips such channels.
  const channelUnavailable = RING_EDIT_CONSUMPTION_FIELDS.map((field, channel) =>
    !rebuilt.readings.some((row) => row[channel] !== rebuilt.readings[0][channel]));

  let problems = 0;

  snapshot.records.forEach((record, index) =>
  {
    const locked = (index === 0) || (snapshot.clockSynced && (record.key === snapshot.openPeriodKey));
    const oldest = (index === count - 1);
    const rowDraft = draft.rows[String(record.key)];

    const tr = document.createElement("tr");

    if (locked)
    {
      tr.className = "ringEditLockedRow";
    }

    //-- The period key, read-only; repaired keys show the original in red
    //-- with the proposed replacement as a preview.
    let keyText = formatRingKey(record.key, digits);
    let keyClass = "valueText";
    let keyTooltip = "";

    if (record.keyRepair)
    {
      keyText = formatRingKey(record.key, digits) + " → " + formatRingKey(record.expectedKey, digits);
      keyClass = "cellInvalid";
      keyTooltip = record.keyProblem + " (applied when the Save lands)";
      problems++;
    }
    else if (invalid.key[index] !== null)
    {
      keyClass = "cellInvalid";
      keyTooltip = invalid.key[index];
      problems++;
    }

    if (locked)
    {
      const lockedNote = "the newest (open-period) record is rewritten by the logger and " +
                         "cannot be edited";
      keyTooltip = (keyTooltip === "") ? lockedNote : (keyTooltip + " — " + lockedNote);
    }

    // Missed period: no telegram arrived — the record carries neither
    // Tariff 1 nor Tariff 2 for Import nor Export. The repair proposal
    // enters on the use field of the row above it.
    const missedRow = ringEditIsMissedRecord(record);

    if (missedRow)
    {
      const missedNote = "missed period: no telegram arrived — the record carries neither " +
                         "Tariff 1 nor Tariff 2 for Import nor Export; the repair proposal " +
                         "enters on the use field of the row above";
      keyTooltip = (keyTooltip === "") ? missedNote : (keyTooltip + " — " + missedNote);
    }

    //-- Gap selection column before the period key: a box on every row the
    //-- spread can move (the locked newest record and the oldest baseline
    //-   row have none); the automatic proposal arrives checked, every
    //-- other row starts unchecked for the operator to put in herself.
    const gapCell = document.createElement("td");
    gapCell.className = "ringEditGapCell";

    if ((index > 0) && (index < count - 1))
    {
      const box = document.createElement("input");
      box.type = "checkbox";
      box.className = "ringEditGapCheck";
      box.checked = (selection.checked[index] === true);
      box.disabled = ringEditor.saving || ringEditor.busy;
      box.title = "include this period in [Fill gaps]: the checked rows are spread between " +
                  "the nearest correct readings above and below them (an equal register stays " +
                  "equal, zero use); turning a box off also turns off the older rows below it";
      box.addEventListener("change", () =>
      {
        ringEditGapToggled(index, box.checked);
      });
      gapCell.appendChild(box);
    }

    tr.appendChild(gapCell);

    const keyCell = ringEditCell(keyText, keyClass, keyTooltip);

    if (missedRow)
    {
      const badge = document.createElement("span");
      badge.className = "ringEditHighBadge";
      badge.textContent = "Missed";
      badge.title = "missed period: no telegram arrived — the repair proposal entered on the " +
                    "use field of the row above spreads the difference between the correct " +
                    "readings above and below";
      keyCell.appendChild(badge);
    }

    tr.appendChild(keyCell);

    for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
    {
      const stored = record.readings[channel];
      const draftReading = rebuilt.readings[index][channel];
      const channelUnusable = channelUnavailable[channel];
      const cellDraft = (rowDraft !== undefined) ? rowDraft.consumption[channel] : undefined;

      let readingText = draftReading.toFixed(3);
      let readingClass = "valueNumeric";
      let readingTooltip = "";

      if (channelUnusable)
      {
        readingText = "—";
        readingTooltip = "this channel never advances (every period holds the same " +
                         "reading): no use was ever recorded — unavailable";
      }
      else if (Math.abs(draftReading - stored) > 0.0005)
      {
        readingClass = "valueNumeric cellPending";
        readingTooltip = "reading recalculated from a use edit (pending until saved)";
      }

      if (invalid.readings[index][channel] !== undefined)
      {
        readingClass = "valueNumeric cellInvalid";
        readingTooltip = invalid.readings[index][channel];
        problems++;
      }

      tr.appendChild(ringEditCell(readingText, readingClass, readingTooltip));

      if (locked || oldest || channelUnusable)
      {
        tr.appendChild(ringEditCell("—", "valueNumeric ringEditNoInput",
                                    locked ? "the newest (open-period) record cannot be edited"
                                           : (oldest ? "the oldest record has no older baseline"
                                                      : "unavailable channel")));
        continue;
      }

      const input = document.createElement("input");
      input.type = "text";
      input.inputMode = "decimal";
      input.className = "ringEditInput";
      input.dataset.row = String(index);
      input.dataset.channel = String(channel);

      // The placeholder shows the use this row currently implies against
      // its older neighbour (the value an edit would replace).
      const impliedUse = draftReading - rebuilt.readings[index + 1][channel];
      input.placeholder = impliedUse.toFixed(3);

      if (cellDraft !== undefined)
      {
        input.value = cellDraft.text;
        input.classList.add("modified");
      }

      if (invalid.consumption[index][channel] !== undefined)
      {
        input.classList.add("cellInvalid");
        input.title = invalid.consumption[index][channel];
        problems++;
      }
      else if (cellDraft !== undefined)
      {
        input.title = "explicit use edit (pending until saved)";
      }

      input.addEventListener("input", () =>
      {
        ringEditEdited("consumption", index, channel, input);
      });

      const wrapper = document.createElement("td");
      wrapper.className = "valueNumeric ringEditInputCell";
      wrapper.appendChild(input);
      tr.appendChild(wrapper);
    }

    for (let amount = 0; amount < RING_EDIT_AMOUNT_FIELDS.length; amount++)
    {
      const stored = record.amounts[amount];
      const cellDraft = (rowDraft !== undefined) ? rowDraft.amounts[amount] : undefined;
      const effective = (cellDraft !== undefined && cellDraft.value !== null) ? cellDraft.value
                                                                               : stored;

      if (locked)
      {
        tr.appendChild(ringEditCell(effective.toFixed(2), "valueNumeric",
                                    "the newest (open-period) record is recalculated by the " +
                                    "logger: read-only until the period closes"));
        continue;
      }

      const input = document.createElement("input");
      input.type = "text";
      input.inputMode = "decimal";
      input.className = "ringEditInput ringEditAmountInput";
      input.dataset.row = String(index);
      input.dataset.amount = String(amount);
      input.placeholder = stored.toFixed(2);

      if (cellDraft !== undefined)
      {
        input.value = cellDraft.text;
        input.classList.add("modified");
      }

      if (invalid.amounts[index][amount] !== undefined)
      {
        input.classList.add("cellInvalid");
        input.title = invalid.amounts[index][amount];
        problems++;
      }
      else if (cellDraft !== undefined)
      {
        input.title = "edited period amount (pending until saved; " +
                      RING_EDIT_AMOUNT_NAMES[amount] + ")";
      }

      input.addEventListener("input", () =>
      {
        ringEditEdited("amount", index, amount, input);
      });

      const wrapper = document.createElement("td");
      wrapper.className = "valueNumeric ringEditInputCell";
      wrapper.appendChild(input);
      tr.appendChild(wrapper);
    }

    tr.appendChild(ringEditCell(record.network.toFixed(2), "valueNumeric",
                                "network and transport costs stored with this record " +
                                "(historical figure, read-only)"));

    tbody.appendChild(tr);
  });

  // Only hard issues refuse the Save; descent issues are reported as what
  // the (second) Save press will confirm, key repair previews as what lands.
  let issueNote = "";

  if (invalid.hard > 0)
  {
    issueNote = " · " + invalid.hard + " issue(s) block Save";
  }
  else if (invalid.descent > 0)
  {
    issueNote = " · " + invalid.descent + " descent issue(s) — Save will ask to confirm";
  }
  else if (problems > 0)
  {
    issueNote = " · " + problems + " key repair(s) applied on Save";
  }

  const stateLine = count + " " + RINGS[ring].unit + ((count === 1) ? " record" : " records") +
                    " loaded, newest first" + (snapshot.clockSynced ? "" : " (device clock not " +
                    "synchronised)") + (ringEditDirty() ? " — pending edits"
                     : " — no pending edits: [Save] stays disabled until a field is edited " +
                       "or [Fill gaps] proposes a repair") + issueNote;

  setRingEditState(stateLine);

  ringEditApplyAnchorHint();

  // An armed [Are you sure?] only survives while the very candidate it was
  // armed on still shows descent issues.
  if (ringEditor.confirmForce && ((invalid.hard > 0) || (invalid.descent === 0)))
  {
    ringEditor.confirmForce = false;
  }

  ringEditUpdateSaveButtons(invalid.hard);
}

// One entered value changed: update the draft and repaint (the repaint
// rebuilds the table, which is why focus is restored to the same input).
function ringEditEdited(kind, index, field, input)
{
  if (ringEditor.saving)
  {
    return;
  }

  // Typing revises the candidate: an armed [Are you sure?] no longer
  // describes what the operator saw and has to be armed again.
  ringEditor.confirmForce = false;

  const snapshot = ringEditor.snapshot;
  const ring = snapshot.ring;
  const draft = ringEditDraft(ring);
  const record = snapshot.records[index];
  const rowDraft = ringEditDraftRow(draft, String(record.key));

  const target = (kind === "consumption") ? rowDraft.consumption : rowDraft.amounts;
  const text = input.value;

  if (text.trim() === "")
  {
    delete target[field];
  }
  else
  {
    const parsed = ringEditParse(text, kind === "consumption");

    // Reverting to the value this cell already implies is no edit at all:
    // drop the draft cell so the modified highlight disappears (a cell only
    // marks pending while it really deviates from what it would produce).
    let reverts = false;

    if (parsed.invalid === null && kind === "amount")
    {
      reverts = Math.abs(parsed.value - record.amounts[field]) < 0.0001;
    }
    else if (parsed.invalid === null && index + 1 < snapshot.records.length)
    {
      const before = ringEditRebuild(snapshot, draft);
      const impliedUse = before.readings[index][field] - before.readings[index + 1][field];
      reverts = Math.abs(parsed.value - impliedUse) < 0.0002;
    }

    if (reverts)
    {
      delete target[field];
    }
    else
    {
      target[field] = {text: text, value: parsed.value, invalid: parsed.invalid};
    }
  }

  const focusRow = input.dataset.row;
  const focusField = (kind === "consumption") ? input.dataset.channel : input.dataset.amount;

  renderRingEditorTable();

  const restored = el.ringEditTable.querySelector(
    'input.ringEditInput[data-row="' + focusRow + '"][data-' +
    (kind === "consumption" ? "channel" : "amount") + '="' + focusField + '"]');

  if (restored !== null)
  {
    restored.focus();
    const end = restored.value.length;
    restored.setSelectionRange(end, end);
  }
}

// Called when the Edit view opens (and on every return to it): the editor
// always starts empty — no ring is read until [Load] is pressed. Typed
// drafts of the rings stay kept internally and are re-applied when that
// ring is loaded again; a response of a load still in flight is dropped.
// The view also asks for the config frame: [Add Tariffs] values the empty
// records with the fixed tariff prices, which ride that frame (the same
// ask the Tariffs view makes for its reference lines).
function ringEditViewOpened()
{
  wsSend("cmd=config");
  ringEditShowEmpty("Pick Hours, Days or Months and press Load to read the ring (nothing is " +
                    "read until then).");
}

//-- --------------------------------------------------------------------------
//-- Period Graph views (Hours, Days and Months)
//-- --------------------------------------------------------------------------

// The device turns the retained cumulative counters of one meter ring into
// per-period amounts (cmd=graph&ring=<hours|days|months>) and sends them
// oldest first, so every graph reads left to right like its mockup: two
// stacked panels on one shared period axis. The upper panel carries one bar
// per period on a zero line: the used kWh (red) grow upwards and the
// returned kWh (green) hang below the zero line, with a centred legend; the
// lower panel carries a blue line of the gas m³ per period with its own
// legend. The months view draws the newest twelve periods only (the
// mockup's December .. November run) and pairs every period with the same
// month of the year before (YY-MM against (YY-1)-MM): the left bar is the
// month one year back, the right bar the period itself. The used pair
// (orange previous, red this period) stands side by side above the zero
// line, the returned pair (light green previous, dark green this period)
// below it, and the gas panel draws both lines (light blue one year back,
// blue this period). A month whose year-ago counterpart the ring no longer
// retains draws its pair alone. Each panel has grid lines, y labels and rotated period
// labels; the label band reserves exactly the room the slanted text
// needs, so nothing is cut off and no dead space is left between the
// panels. Hovering pops up exactly one chip on the energy panel, named
// for and riding along the bar the cursor sits on: above the zero line a
// used (red) bar, below it a returned (green) one. The gas m³ gets one
// chip over the gas panel.
// The state line names the on-device API that serves the underlying ring
// records. Everything is drawn straight from the frame's numbers, nothing
// is interpreted. The toolbar radio group picks the presentation (see
// showPeriodGraphView): Graph draws the canvas above, Table lists the very
// same per-period amounts as a newest-first table (period, each quantity
// followed by its own money column — Import (kWh) and Import (€) and the
// electricity import tariff (amount ÷ kWh, four decimals), Export (kWh)
// and Export (€) and the electricity export tariff (amount ÷ kWh),
// Gas (m³) and Gas (€), the four-decimal Netw. (€)
// share, closing with Total (€) —
// per row, never a summed row),
// built by renderPeriodGraphTable from the
// cached frame — like the old DSMRlogger32 history tables. The months
// view's Table is the two-year comparison of the old history page
// (assets/oldMonthsTabel.png): the drawn twelve months, newest on top,
// each row pairing every amount with the same month one year back and
// closing with a Total row and the single Balance amount of the twelve
// months. Its third option Costs lists the month's money amounts in the
// layout of the old costs page (assets/DSMR32costsView.png): Energy (the
// import and export tariff amounts added together, the returned kWh as a
// credit), Gas (the gas m³ times the gas tariff), Netw. (the network
// amount the ring stores with the record) and the bold euro-signed Total,
// with an Average monthly amount row averaging the twelve complete months
// immediately before the open month, and the drawn months' year-ago
// partners, each over the months its window holds (the old page's
// Voorschot Bedrag / Gemiddeld Maandbedrag).

const PERIOD_GRAPHS =
{
  hoursGraph: {ring: "hours", unitWord: "hour", api: "/api/v3/ringfile?ring=hours", labelsHeight: 46},
  daysGraph: {ring: "days", unitWord: "day", api: "/api/v3/ringfile?ring=days", labelsHeight: 68},
  monthsGraph: {ring: "months", unitWord: "month", api: "/api/v3/ringfile?ring=months", labelsHeight: 40},
};

const GRAPH_COLORS =
{
  used: "#ff3b30",
  returned: "#34c759",
  usedPrevious: "#ff9500",
  returnedPrevious: "#8ce99a",
  gas: "#007aff",
  gasPrevious: "#a5d8ff",
};

const GRAPH_LAYOUT =
{
  marginLeft: 46,
  marginRight: 10,
  legendHeight: 16,
  panelHeight: 140,
  gasPanelHeight: 100,
  panelGap: 14,
  bottomPad: 8,
};

// Grid ladders: the smallest step whose fifth grid line still reaches the
// panel's maximum (an empty panel keeps the given plain scale).
const KWH_STEPS = [0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50, 100, 200, 500, 1000];
const WATT_STEPS = [50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000, 50000];

// Per-view rendering state: the newest frame's records and availability
// flag, the presentation mode picked by the view's radio group ("graph"
// draws the canvas, "table" fills the record table, "costs" the months
// view's money table), the drawing geometry of the newest canvas frame
// (for the hover popup), the mouse position inside the canvas (null:
// outside) and the popup chips.
const periodGraphs = {};

Object.keys(PERIOD_GRAPHS).forEach((viewId) =>
{
  periodGraphs[viewId] = {records: [], available: false, mode: "graph",
                          layout: null, hoverX: null, hoverY: null, tips: null};
});

function graphStep(maxValue, steps, emptyStep)
{
  if (!(maxValue > 0))
  {
    return emptyStep;
  }

  for (const step of steps)
  {
    if (maxValue <= step * 5)
    {
      return step;
    }
  }

  return steps[steps.length - 1];
}

function graphScale(maxValue, step)
{
  return Math.max(step, Math.ceil(maxValue / step) * step);
}

function graphViewByRing(ring)
{
  const found = Object.keys(PERIOD_GRAPHS).find((viewId) => PERIOD_GRAPHS[viewId].ring === ring);

  return found || null;
}

function setPeriodGraphState(viewId, message)
{
  el[viewId + "State"].textContent = message;
}

function handleGraphMessage(message)
{
  const viewId = graphViewByRing(message.ring);

  if (viewId !== null)
  {
    renderPeriodGraph(viewId, message);
  }
}

function renderPeriodGraph(viewId, message)
{
  // The ring records have landed: retire the loading popup of the screen.
  hideWaitingOverlay();

  const graph = periodGraphs[viewId];
  graph.records = Array.isArray(message.records) ? message.records : [];
  graph.available = Boolean(message.available);

  showPeriodGraphView(viewId);
}

// Puts the view in the presentation its radio group selects: the record
// table or the canvas with the two stacked panels. The newest frame stays
// in periodGraphs, so switching modes never needs a device round trip.
function showPeriodGraphView(viewId)
{
  const config = PERIOD_GRAPHS[viewId];
  const graph = periodGraphs[viewId];
  const tableMode = (graph.mode === "table");
  const costsMode = (graph.mode === "costs");
  const recordMode = tableMode || costsMode;

  el[viewId + "CanvasWrap"].hidden = recordMode;
  el[viewId + "TableWrap"].hidden = !tableMode;

  if (viewId === "monthsGraph")
  {
    el.monthsGraphCostsTableWrap.hidden = !costsMode;
  }

  if (graph.records.length === 0)
  {
    setPeriodGraphState(viewId, graph.available
                                ? "No complete " + config.unitWord +
                                  " records stored yet (is the clock synchronised?)."
                                : "The meter store is not running on the device.");
    return;
  }

  if (recordMode)
  {
    //-- The months tables show the drawn twelve, the other views every
    // retained period.
    const shown = (viewId === "monthsGraph")
                ? periodGraphWindow(viewId, graph.records).length
                : graph.records.length;

    setPeriodGraphState(viewId, shown + " " + config.unitWord +
                                " records shown, newest first · " + config.api +
                                (graph.available ? "" : " (the device walk did not finish)"));

    if (costsMode)
    {
      renderMonthsCostsTable();
    }
    else
    {
      renderPeriodGraphTable(viewId);
    }
    return;
  }

  //-- The months view plots the newest twelve only, each paired with the
  // same month one year back; the state line names the drawn groups.
  const plotted = periodGraphWindow(viewId, graph.records).length;

  setPeriodGraphState(viewId, plotted + " " + config.unitWord + "(s) plotted" +
                              ((viewId === "monthsGraph")
                               ? ", each paired with the same month one year back"
                               : "") +
                              " · " + config.api +
                              (graph.available ? "" : " (the device walk did not finish)"));

  drawPeriodGraph(viewId);
}

// The period key as the table's first column reads it, styled after the
// old DSMRlogger32 history tables: "19-11 16:00 - 16:59" in the hours
// ring, "Friday 21-11-2026" in the days ring and "November 2026" in the
// months ring. Text that is not the ring's digit pattern is returned
// unchanged.
function periodGraphTableLabel(ring, key)
{
  const digits = (ring === "hours") ? 8 : ((ring === "days") ? 6 : 4);
  const text = String(key).padStart(digits, "0");

  if (!new RegExp("^\\d{" + digits + "}$").test(text))
  {
    return String(key);
  }

  const year2 = Number(text.slice(0, 2));
  const month = Number(text.slice(2, 4));

  if (ring === "months")
  {
    if (month < 1 || month > 12)
    {
      return text;
    }

    return MONTH_NAMES[month - 1] + " 20" + text.slice(0, 2);
  }

  const day = Number(text.slice(4, 6));

  if (ring === "days")
  {
    if (month < 1 || month > 12 || day < 1 || day > daysInMonth2000(year2, month))
    {
      return text;
    }

    return dayNameOf2000(year2, month, day) + " " + text.slice(4, 6) + "-" +
           text.slice(2, 4) + "-20" + text.slice(0, 2);
  }

  return text.slice(4, 6) + "-" + text.slice(2, 4) + " " + text.slice(6, 8) +
         ":00 - " + text.slice(6, 8) + ":59";
}

// The table presentation of the Hours and Days views: one row per
// retained period, newest first (the frame arrives oldest first, so the
// cached array is walked reversed), carrying the same per-period amounts
// the bars are drawn from, each quantity directly followed by its own
// money column so the two Import and the two Export columns sit side by
// side: Import (kWh) then Import (€) (the EUR amount the ring stores for
// the import) then the electricity import tariff the period was valued
// with on four decimals (back-calculated: stored amount ÷ used kWh),
// Export (kWh) then Export (€)
// (the exported EUR amount, a positive compensation) then the electricity
// export tariff (stored amount ÷ returned kWh), Gas (m³) then Gas (€) (the gas
// EUR amount the ring stores), the Netw. (€) column of the prorated network
// amount the ring stores with the record (four decimals, the share is
// small) and closing with Total (€) (import minus the
// export credit plus gas plus that network amount). The two electricity
// tariff columns divide the stored amounts by the period's kWh, so a
// fixed tariff returns the manual price and a variable tariff its
// energy-weighted mean. Every figure stands
// on its own row; no row sums the table. The months view's table is the
// two-year comparison built by renderMonthsCompareTable. Rows are built
// with textContent only.
function renderPeriodGraphTable(viewId)
{
  if (viewId === "monthsGraph")
  {
    renderMonthsCompareTable();
    return;
  }

  const config = PERIOD_GRAPHS[viewId];
  const tbody = el[viewId + "Table"].tBodies[0];
  tbody.textContent = "";

  periodGraphs[viewId].records.slice().reverse().forEach((record) =>
  {
    //-- The row's money amounts from the shared periodCostsOf — the very
    // rule the months Costs table prints: the ring stores each
    // direction's EUR amount with the record (valued minute by minute
    // against the tariff active at that instant), so electra, exported
    // (a positive credit the total nets), gas and the prorated network
    // share are the stored figures as they are. A dash prints only when
    // the record carries
    // none of the four figures.
    const costs = periodCostsOf(record);

    //-- Each quantity is followed by its own money amount and, for the
    // two electricity directions, by the tariff the period was valued
    // with on four decimals: back-calculated from the stored amount
    // (amount ÷ kWh), which is the manual price under a fixed tariff and
    // the energy-weighted mean of the intervals under a variable one; a
    // dash when the direction saw no kWh.
    // The network share prints over four decimals: the day's or hour's
    // prorated slice of the monthly amount is small and the columns are
    // read against the Total, where it is part of the sum.
    const cells = [
      periodGraphTableLabel(config.ring, record.key),
      (typeof record.used === "number") ? record.used.toFixed(3) : "-",
      graphCellNumber(costs.electra, 2),
      graphCellNumber(periodTariffEuroPerKwh(record.ti, record.used), 4),
      (typeof record.returned === "number") ? record.returned.toFixed(3) : "-",
      graphCellNumber(costs.exported, 2),
      graphCellNumber(periodTariffEuroPerKwh(record.te, record.returned), 4),
      (typeof record.gas === "number") ? record.gas.toFixed(3) : "-",
      graphCellNumber(costs.gas, 2),
      graphCellNumber(costs.netw, 4),
      graphCellNumber(costs.total, 2),
    ];

    appendGraphTableRow(tbody, cells);
  });
}

const DAY_NAMES = ["Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"];
const MONTH_NAMES = ["January", "February", "March", "April", "May", "June", "July", "August",
                     "September", "October", "November", "December"];

// Days of a 2-digit year (20YY): the calendar the period keys need to ask
// whether two keys name directly consecutive periods.
function daysInMonth2000(year2, month)
{
  const daysPerMonth = [31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31];

  if ((month === 2) && (((2000 + year2) % 4) === 0) &&
      (((2000 + year2) % 100) !== 0 || ((2000 + year2) % 400) === 0))
  {
    return 29;
  }

  return (month >= 1 && month <= 12) ? daysPerMonth[month - 1] : 31;
}

// Weekday of a 20YY calendar day (Zeller's congruence), as DAY_NAMES index.
function dayNameOf2000(year2, month, day)
{
  let year = 2000 + year2;
  let monthIndex = month;

  if (monthIndex < 3)
  {
    monthIndex += 12;
    year -= 1;
  }

  const century = Math.floor(year / 100);
  const yearOfCentury = year % 100;
  const zeller = (day + Math.floor((13 * (monthIndex + 1)) / 5) + yearOfCentury +
                  Math.floor(yearOfCentury / 4) + Math.floor(century / 4) + (5 * century)) % 7;

  return DAY_NAMES[(zeller + 6) % 7];
}

// The tooltip's first line (issue #77): the hours ring names the hour as
// "hh:mm" and the days ring the date as "dd-mm" — right aligned over the
// Import and Export lines of the combined chip. Unparseable keys fall back
// to the axis label so the chip never loses its period.
function periodTipLabel(ring, key)
{
  const digits = (ring === "hours") ? 8 : 6;
  const text = String(key).padStart(digits, "0");

  if (!new RegExp("^\\d{" + digits + "}$").test(text))
  {
    return periodGraphLabel(ring, key);
  }

  if (ring === "hours")
  {
    return text.slice(6, 8) + ":00";
  }

  return text.slice(4, 6) + "-" + text.slice(2, 4);
}

// The period key as the axis reads it: 26111916 becomes "19-11 16:00" on
// the hours ring, 261119 becomes "Thursday 22-10" on the days ring and 2611
// becomes "November" on the months ring (January carries the two-digit
// year, so every year opens under a named month).
function periodGraphLabel(ring, key)
{
  const digits = (ring === "hours") ? 8 : ((ring === "days") ? 6 : 4);
  const text = String(key).padStart(digits, "0");

  if (!new RegExp("^\\d{" + digits + "}$").test(text))
  {
    return String(key);
  }

  const year2 = Number(text.slice(0, 2));
  const month = Number(text.slice(2, 4));

  if (ring === "months")
  {
    if (month < 1 || month > 12)
    {
      return text;
    }

    return (month === 1) ? (MONTH_NAMES[0] + " " + text.slice(0, 2)) : MONTH_NAMES[month - 1];
  }

  const day = Number(text.slice(4, 6));

  if (ring === "days")
  {
    const name = dayNameOf2000(year2, month, day);

    if (day < 1 || day > daysInMonth2000(year2, month) || month < 1 || month > 12)
    {
      return text;
    }

    return name + " " + text.slice(4, 6) + "-" + text.slice(2, 4);
  }

  return text.slice(4, 6) + "-" + text.slice(2, 4) + " " + text.slice(6, 8) + ":00";
}

// One panel's furniture: the centred legend row above it, the horizontal
// grid lines with their y labels, the zero baseline, the left axis and the
// unit above the axis. The scale spans scaleBottom .. scaleTop (both on the
// shared step; scaleBottom is negative when the panel hangs bars below the
// zero line, zero for a plain 0-based panel). The bars or line of the panel
// are drawn by the caller on top of this.
function drawGraphPanelFrame(ctx, panel, step, scaleTop, scaleBottom, unit, legendEntries, plotLeft, plotWidth)
{
  const gridColor = cssVar("--separator", "rgba(60, 60, 67, 0.12)");
  const axisColor = cssVar("--hairline", "rgba(60, 60, 67, 0.29)");
  const secondaryColor = cssVar("--secondary", "#6e6e73");
  const decimals = (step >= 1) ? 0 : 1;
  const range = (scaleTop - scaleBottom) || step;

  function yOf(value)
  {
    return panel.y + ((scaleTop - value) / range) * panel.height;
  }

  // Centred legend row: colour chip + name per entry.
  ctx.font = "10px " + cssVar("--font", "sans-serif");
  let rowWidth = 0;
  legendEntries.forEach((entry) =>
  {
    rowWidth += 11 + 4 + ctx.measureText(entry.label).width + 16;
  });
  let legendX = plotLeft + Math.max(0, (plotWidth - rowWidth) / 2);

  legendEntries.forEach((entry) =>
  {
    ctx.fillStyle = entry.color;
    ctx.fillRect(legendX, panel.y - 13, 11, 11);
    ctx.fillStyle = secondaryColor;
    ctx.textAlign = "left";
    ctx.textBaseline = "middle";
    ctx.fillText(entry.label, legendX + 15, panel.y - 7);
    legendX += 11 + 4 + ctx.measureText(entry.label).width + 16;
  });

  // Grid lines every step above and below the zero line, labels left of
  // the axis; the amounts below the line are the returned kWh, so they are
  // labelled as the negative mirror of their magnitude.
  ctx.font = "9px " + cssVar("--mono", "monospace");
  ctx.lineWidth = 0.5;
  ctx.textAlign = "right";
  ctx.textBaseline = "middle";

  for (let value = step; value <= scaleTop + (step / 100); value += step)
  {
    const y = yOf(value);
    ctx.strokeStyle = gridColor;
    ctx.beginPath();
    ctx.moveTo(plotLeft, y);
    ctx.lineTo(plotLeft + plotWidth, y);
    ctx.stroke();
    ctx.fillStyle = secondaryColor;
    ctx.fillText(value.toFixed(decimals), plotLeft - 4, y);
  }

  for (let value = step; value <= -scaleBottom + (step / 100); value += step)
  {
    const y = yOf(-value);
    ctx.strokeStyle = gridColor;
    ctx.beginPath();
    ctx.moveTo(plotLeft, y);
    ctx.lineTo(plotLeft + plotWidth, y);
    ctx.stroke();
    ctx.fillStyle = secondaryColor;
    ctx.fillText((-value).toFixed(decimals), plotLeft - 4, y);
  }

  //-- Zero line: the baseline the used bars grow from and the returned
  // bars hang from (the panel bottom itself when the scale ends at zero).
  ctx.strokeStyle = axisColor;
  ctx.lineWidth = 1;
  ctx.beginPath();
  ctx.moveTo(plotLeft, yOf(0));
  ctx.lineTo(plotLeft + plotWidth, yOf(0));
  ctx.moveTo(plotLeft, panel.y + panel.height);
  ctx.lineTo(plotLeft + plotWidth, panel.y + panel.height);
  ctx.moveTo(plotLeft, panel.y);
  ctx.lineTo(plotLeft, panel.y + panel.height);
  ctx.stroke();

  ctx.fillStyle = secondaryColor;
  ctx.textAlign = "left";
  ctx.textBaseline = "top";
  ctx.fillText(unit, 6, panel.y - 2);

  return yOf;
}

//-- The x-axis label face: a little larger than the 9 px face the y scale
// labels use, so the period labels are clearly legible.
const GRAPH_AXIS_LABEL_FONT_PX = 11;

function graphAxisLabelFont()
{
  return GRAPH_AXIS_LABEL_FONT_PX + "px " + cssVar("--mono", "monospace");
}

//-- The slant of the period labels below the horizontal. The label band's
// vertical extent grows with the label width (roughly width x sin(angle)),
// and the band reserves are fixed (46/68/40 px per view): at the 11 px
// face a 45-degree slant would overhang its reserve, 30 degrees keeps
// every view inside it (the odd pixel falls into the panel gap, less than
// the old face already did).
const GRAPH_LABEL_SLANT = Math.PI / 6;

// The label pitch: every labelEvery-th slot carries a label. k is picked
// from the widest label so the slanted text never collides at narrower
// pitches (the slant runs its width down and as far to the left).
function graphTimeLabelEvery(ctx, records, labelOf, slot)
{
  ctx.save();
  ctx.font = graphAxisLabelFont();

  let widest = 0;

  records.forEach((record) =>
  {
    widest = Math.max(widest, ctx.measureText(String(labelOf(record))).width);
  });

  ctx.restore();

  return Math.max(1, Math.ceil((widest * Math.sin(GRAPH_LABEL_SLANT) + 8) / slot));
}

// Vertical guides at the labelled slots: full-height lines in the grid
// colour behind the bars, so a bar's period reads straight down to the
// axis instead of being eyeballed across the plot.
function drawGraphTimeGuides(ctx, records, panel, labelEvery, slot, plotLeft, firstSlot)
{
  ctx.save();
  ctx.strokeStyle = cssVar("--separator", "rgba(60, 60, 67, 0.12)");
  ctx.lineWidth = 0.5;
  ctx.beginPath();

  records.forEach((record, index) =>
  {
    if ((index % labelEvery) !== 0)
    {
      return;
    }

    const x = plotLeft + ((firstSlot || 0) + index + 0.5) * slot;
    ctx.moveTo(x, panel.y);
    ctx.lineTo(x, panel.y + panel.height);
  });

  ctx.stroke();
  ctx.restore();
}

// Rotated period labels under a panel, hung from their tick to the lower
// left like the mockups, plus a small tick at the axis for every unlabelled
// slot so each bar still maps to its period. firstSlot shifts the ticks
// right, so a right-aligned series (the Actual Graph's newest window in the
// last slot) gets its labels under its bars and not under the empty left
// of the plot. A label whose slanted text would run past the canvas' left
// edge is nudged right just far enough to stay whole; its guide still
// marks the true slot.
function drawGraphTimeLabels(ctx, records, panel, labelEvery, slot, plotLeft, labelOf, firstSlot)
{
  const belowY = panel.y + panel.height;

  ctx.save();
  ctx.font = graphAxisLabelFont();
  ctx.fillStyle = cssVar("--secondary", "#6e6e73");
  ctx.strokeStyle = cssVar("--hairline", "rgba(60, 60, 67, 0.29)");
  ctx.lineWidth = 1;
  ctx.textAlign = "right";
  ctx.textBaseline = "middle";

  records.forEach((record, index) =>
  {
    const x = plotLeft + ((firstSlot || 0) + index + 0.5) * slot;

    if ((index % labelEvery) !== 0)
    {
      ctx.beginPath();
      ctx.moveTo(x, belowY);
      ctx.lineTo(x, belowY + 4);
      ctx.stroke();
      return;
    }

    const text = String(labelOf(record));
    const textWidth = ctx.measureText(text).width;

    //-- Leftmost point of the slanted text box, kept on the canvas.
    const leftExtent = (textWidth * Math.cos(GRAPH_LABEL_SLANT)) +
                       (0.5 * GRAPH_AXIS_LABEL_FONT_PX * Math.sin(GRAPH_LABEL_SLANT));
    let anchorX = x;

    if ((anchorX - leftExtent) < 2)
    {
      anchorX = 2 + leftExtent;
    }

    ctx.save();
    ctx.translate(anchorX, belowY + 6);
    ctx.rotate(-GRAPH_LABEL_SLANT);
    ctx.fillText(text, 0, 0);
    ctx.restore();
  });

  ctx.restore();
}

// Blue line of a panel value with a dot per record (the gas series of the
// period graphs and the Actual Graph). Null values start a new segment, so
// the previous-period line of the months graph simply breaks where the
// ring holds no predecessor.
function drawGraphLine(ctx, values, firstSlot, slot, plotLeft, yOf, color)
{
  ctx.strokeStyle = color;
  ctx.lineWidth = 1.5;
  ctx.beginPath();

  let open = false;

  values.forEach((value, index) =>
  {
    if (value === null)
    {
      open = false;
      return;
    }

    const x = plotLeft + (firstSlot + index + 0.5) * slot;
    const y = yOf(value);

    if (open)
    {
      ctx.lineTo(x, y);
    }
    else
    {
      ctx.moveTo(x, y);
      open = true;
    }
  });

  ctx.stroke();

  ctx.fillStyle = color;

  values.forEach((value, index) =>
  {
    if (value === null)
    {
      return;
    }

    ctx.beginPath();
    ctx.arc(plotLeft + (firstSlot + index + 0.5) * slot, yOf(value), 1.8, 0, Math.PI * 2);
    ctx.fill();
  });
}

// The record that pairs with a drawn period on the months view: the ring
// entry of the same month one year back (the YYMM key minus a hundred, so
// 2611 pairs with 2511), or null when the ring no longer retains that
// month. The lookup runs over all retained records, not just the drawn
// window: the year-ago months live outside the newest twelve.
function periodYearAgoRecordByKey(records, key)
{
  const yearAgoKey = Number(key) - 100;

  if (yearAgoKey < 0)
  {
    return null;
  }

  return records.find((candidate) => Number(candidate.key) === yearAgoKey) || null;
}

// The ring's period key `steps` months before `key`. The months ring keys
// carry YYMM, so stepping back crosses the year boundary by carrying into
// the year digits; a step that would leave the key space yields 0.
function monthsKeyBack(key, steps)
{
  const total = (Math.floor(Number(key) / 100) * 12) + ((Number(key) % 100) - 1) - steps;

  if (total < 0)
  {
    return 0;
  }

  return (Math.floor(total / 12) * 100) + ((total % 12) + 1);
}

// Months view window: the graph draws the newest twelve periods, the run
// the mockup shows (December .. November). Every retained month older than
// that only serves as the pair partner of its own successor. Fewer
// retained periods simply draw fewer groups; the other views are untouched.
const MONTHS_WINDOW_SIZE = 12;

// The Costs view's average window: the twelve complete months immediately
// before the open month. The open month itself stays out of both the sum
// and the divisor, so a month still accumulating cannot drag the figure
// down.
const MONTHS_AVERAGE_WINDOW = 12;

function periodGraphWindow(viewId, records)
{
  if ((viewId !== "monthsGraph") || (records.length <= MONTHS_WINDOW_SIZE))
  {
    return records;
  }

  return records.slice(records.length - MONTHS_WINDOW_SIZE);
}

// One table row for the period views: every cell carries plain text and
// the value columns (everything but the leading label) align right so the
// digits of successive periods line up. A cell is plain text or an object
// {text, colspan, cls} for the footer rows that merge several columns
// (the Average monthly amount labels of the Costs table) and for
// cells that carry an extra style (the bold Costs totals). A footer row
// (the Totals, Difference Import/Export and Average monthly usage rows
// of the months comparison table, the Average monthly amount row of the
// Costs table) gets the .tableFooterRow style.
function appendGraphTableRow(tbody, cells, footer)
{
  const row = document.createElement("tr");

  if (footer)
  {
    row.className = "tableFooterRow";
  }

  cells.forEach((entry, index) =>
  {
    const cell = document.createElement("td");
    const cellText = (typeof entry === "object") ? entry.text : entry;

    cell.textContent = cellText;

    if (typeof entry === "object")
    {
      if (entry.colspan)
      {
        cell.colSpan = entry.colspan;
      }

      if (entry.cls)
      {
        cell.className = entry.cls;
      }
    }

    if (!cell.className && index > 0)
    {
      cell.className = "valueNumeric";
    }

    row.appendChild(cell);
  });

  tbody.appendChild(row);
}

// Cell text of a measured amount: fixed decimals, or a dash when the
// ring holds no value for it (a year the pairing has nothing for).
function graphCellNumber(value, digits)
{
  return ((typeof value === "number") && Number.isFinite(value)) ? value.toFixed(digits) : "-";
}

// Cell text of a money total: the figure with the euro sign and two
// decimals ("€ 264.39", the old costs page's Totaal style), or a dash
// when the ring holds no value for it.
function graphCellEuro(value)
{
  return ((typeof value === "number") && Number.isFinite(value)) ? "€ " + value.toFixed(2) : "-";
}

// Cell text of an average monthly amount: the figure with the euro sign and
// two decimals, or n/a when the window holds no month at all — a zero would
// read as "nothing spent" rather than as "no month to average".
function graphCellAverage(value)
{
  return ((typeof value === "number") && Number.isFinite(value)) ? "€ " + value.toFixed(2) : "n/a";
}

// The months tables' period key split: the month name and the "20YY"
// year labels of the month and of the same month one year back (year
// wrap included) from a YYMM key; null when the text is not four digits.
function monthsTableParts(key)
{
  const text = String(key).padStart(4, "0");

  if (!new RegExp("^\\d{4}$").test(text))
  {
    return null;
  }

  const year2 = Number(text.slice(0, 2));
  const month = Number(text.slice(2, 4));

  if (month < 1 || month > 12)
  {
    return null;
  }

  return {monthName: MONTH_NAMES[month - 1],
          yearLabel: "20" + text.slice(0, 2),
          yearAgoLabel: "20" + String((year2 + 99) % 100).padStart(2, "0")};
}

// The months view's Table presentation (the old DSMRlogger32 history
// page, assets/oldMonthsTabel.png): the drawn twelve months newest on
// top, every row showing used, returned and gas twice — this month and
// the same month one year back (the partner is looked up over all
// retained records, so the year-ago months may live outside the window);
// a year the ring no longer retains shows dashes. The Totals row sums
// the drawn rows column by column; the Difference Import/Export row
// prints the net amount per year pair (the import total minus the export
// total, signs kept: a net export prints with its minus sign); the
// Average monthly usage row divides those nets and both gas totals by
// twelve. Rows are built with textContent only.
function renderMonthsCompareTable()
{
  const tbody = el.monthsGraphTable.tBodies[0];
  tbody.textContent = "";

  const records = periodGraphs.monthsGraph.records;
  const drawn = periodGraphWindow("monthsGraph", records).slice().reverse();

  const totals = {used: 0, returned: 0, gas: 0, yearAgoUsed: 0, yearAgoReturned: 0, yearAgoGas: 0};

  const addTo = (value) => ((typeof value === "number") && Number.isFinite(value)) ? value : 0;

  drawn.forEach((record) =>
  {
    const parts = monthsTableParts(record.key);

    if (parts === null)
    {
      appendGraphTableRow(tbody, [String(record.key)]);
      return;
    }

    const previous = periodYearAgoRecordByKey(records, record.key);

    totals.used += addTo(record.used);
    totals.returned += addTo(record.returned);
    totals.gas += addTo(record.gas);
    totals.yearAgoUsed += addTo(previous ? previous.used : null);
    totals.yearAgoReturned += addTo(previous ? previous.returned : null);
    totals.yearAgoGas += addTo(previous ? previous.gas : null);

    appendGraphTableRow(tbody,
    [
      parts.monthName,
      parts.yearLabel, graphCellNumber(record.used, 3),
      parts.yearAgoLabel, graphCellNumber(previous ? previous.used : null, 3),
      parts.yearLabel, graphCellNumber(record.returned, 3),
      parts.yearAgoLabel, graphCellNumber(previous ? previous.returned : null, 3),
      parts.yearLabel, graphCellNumber(record.gas, 3),
      parts.yearAgoLabel, graphCellNumber(previous ? previous.gas : null, 3),
    ]);
  });

  appendGraphTableRow(tbody,
  [
    "Totals",
    "", graphCellNumber(totals.used, 3), "", graphCellNumber(totals.yearAgoUsed, 3),
    "", graphCellNumber(totals.returned, 3), "", graphCellNumber(totals.yearAgoReturned, 3),
    "", graphCellNumber(totals.gas, 3), "", graphCellNumber(totals.yearAgoGas, 3),
  ], true);

  //-- Net amount per year pair of the drawn twelve months: the import
  // total minus the export total (signs kept, a net export prints with
  // its minus sign); both figures sit under the Import value columns.
  appendGraphTableRow(tbody,
  [
    "Difference Import/Export",
    "", graphCellNumber(totals.used - totals.returned, 3),
    "", graphCellNumber(totals.yearAgoUsed - totals.yearAgoReturned, 3),
    "", "", "", "",
    "", "", "", "",
  ], true);

  //-- Average monthly usage: each net amount and each gas total of the
  // drawn twelve months divided by twelve. The row keeps the sketched
  // places: the current-year net under the Import value column, the
  // year-ago net under the Export value column, the gas averages under
  // their own value columns.
  appendGraphTableRow(tbody,
  [
    "Average monthly usage",
    "", graphCellNumber((totals.used - totals.returned) / 12, 3),
    "", "",
    "", graphCellNumber((totals.yearAgoUsed - totals.yearAgoReturned) / 12, 3),
    "", "",
    "", graphCellNumber(totals.gas / 12, 3),
    "", graphCellNumber(totals.yearAgoGas / 12, 3),
  ], true);
}

// One stored money rubric of a record (ti, te, tG or nc): the EUR figure
// exactly as the ring keeps it — the calculator valued every minute of the
// period against the tariff active at that instant, so the stored figure
// already is the period's amount (its weighted mean tariff shows up in
// amount ÷ usage). Null when the record carries no figure, so the row
// prints dashes instead of inventing one.
function monthsStoredEuro(value)
{
  return ((typeof value === "number") && Number.isFinite(value)) ? value : null;
}

// The month's import amount in EUR: the figure the ring stores under the
// ti rubric (what the grid delivered to the home cost in the period), or
// null when the record carries none.
function monthsElectraEuro(record)
{
  return monthsStoredEuro(record.ti);
}

// The month's export credit in EUR: the figure the ring stores under the
// te rubric (what the delivered-back energy earned — the net compensation
// per delivered-back kWh, a positive figure), or null when the record
// carries none. The Costs
// Energy column and periodCostsOf net it as a credit against the import
// amount.
function monthsExportEuro(record)
{
  return monthsStoredEuro(record.te);
}

// The electricity tariff the period was valued with, back-calculated from
// the amount the ring stores: the direction's EUR amount divided by its
// kWh. Under a fixed tariff this returns the manual price itself; under a
// variable tariff it is the energy-weighted mean of the intervals that
// made up the period (a quarter hour that used much energy against
// tariff X weighs more than a quiet quarter hour against tariff Y). Null
// when either figure is missing or no energy flowed through the
// direction: there is nothing to divide.
function periodTariffEuroPerKwh(amountEuro, kwh)
{
  const isFigure = (value) => ((typeof value === "number") && Number.isFinite(value));

  return (isFigure(amountEuro) && isFigure(kwh) && (kwh > 0)) ? (amountEuro / kwh) : null;
}

// The month's network and transport amount in EUR (the Netw. column): the
// figure the ring stores with the record (the Settings "Network & transport
// costs (month)" amount as it was when the record was written), or null
// when the record carries none.
function monthsNetworkCostsEuro(record)
{
  return ((typeof record.nc === "number") && Number.isFinite(record.nc)) ? record.nc : null;
}

// The single money rule every period view shares (the months Costs table
// and the Hours and Days tables' amount columns alike): the ring stores
// each direction's EUR amount with the record (import, export credit and
// gas, each valued minute by minute against the tariff active at that
// instant), so the columns print the stored figures as they are —
// electra (ti), exported (te, a positive credit), gas (tG) and the
// period's prorated network share (netw). The Total column prints the
// device-derived all-in figure when the graph record carries one (allin:
// import − export + gas + the grid/fixed line — the recurring charge
// accrual under an energy contract, the legacy network amount without
// one); without it the total falls back to the local rule dynamicPricing.md
// documents for the Costs presentations: import minus export plus gas
// plus network. All fields are null when the record carries none of the
// figures.
function periodCostsOf(record)
{
  const electra = monthsElectraEuro(record);
  const exported = monthsExportEuro(record);
  const gas = monthsStoredEuro(record.tG);
  const netw = monthsNetworkCostsEuro(record);

  if ((electra === null) && (exported === null) && (gas === null) && (netw === null))
  {
    return {electra: null, exported: null, gas: null, netw: null, total: null};
  }

  const allin = monthsStoredEuro(record.allin);

  return {
    electra: electra,
    exported: exported,
    gas: gas,
    netw: netw,
    total: ((allin !== null)
            ? allin
            : ((electra || 0) - (exported || 0) + (gas || 0) + (netw || 0)))
  };
}

// The month's Energy amount in EUR (the Costs table's Energy column):
// the import and export amounts added together — the stored import amount
// minus the stored export amount (the credit the delivered-back energy
// earned nets against the cost) — or null when the record carries neither
// figure, so the column
// prints dashes instead of inventing a figure.
function monthsEnergyEuro(costs)
{
  return ((costs.electra === null) && (costs.exported === null))
    ? null
    : (costs.electra || 0) - (costs.exported || 0);
}

// The Costs view's Average monthly amount: the mean of the twelve complete
// months immediately before the open month. The open month is the ring's
// newest record — the store stages the period the clock names — so the
// window steps back one month at a time from that key and collects the
// months the ring still holds inside it. The divisor is the number of those
// months actually present, never a hard-coded twelve; a window the ring
// holds nothing of reports null and the row prints n/a. The window is
// anchored on the ring's own period keys, never on the browser clock.
function monthsPrecedingAverage(records)
{
  if (records.length === 0)
  {
    return null;
  }

  const openKey = Number(records[records.length - 1].key);

  let sum = 0;
  let count = 0;

  for (let step = 1; step <= MONTHS_AVERAGE_WINDOW; step++)
  {
    const key = monthsKeyBack(openKey, step);

    if (key === 0)
    {
      break;
    }

    const match = records.find((candidate) => Number(candidate.key) === key);

    if (!match)
    {
      continue;
    }

    const costs = periodCostsOf(match);

    sum += costs.total || 0;
    count++;
  }

  return (count > 0) ? (sum / count) : null;
}

// The months view's Costs presentation, laid out after the old
// DSMRlogger32 costs page (assets/DSMR32costsView.png): per drawn month
// the money amounts, each the EUR figure the ring stores with the record
// — Energy (the import and export amounts added together:
// the used kWh against the import tariff minus the returned kWh against
// the export tariff), Gas (the gas m³ times the gas tariff), Netw. (the
// network and transport amount the ring stores with the record, the
// Settings month amount as it was when the record was written) and their
// bold euro-signed Total (Energy plus Gas plus Netw., from the shared
// periodCostsOf) — each month paired with the same month one year back,
// the ring partner supplying the right half. A month the ring does not
// retain shows dashes. The Average monthly amount row prints the average
// monthly amount of the twelve complete months immediately before the open
// month, and of the drawn months' year-ago partners, each divided by the
// months its window actually holds (the old page's Voorschot Bedrag /
// Gemiddeld Maandbedrag), each label spanning the four columns left of its
// total. Rows are built with textContent only.

function renderMonthsCostsTable()
{
  const tbody = el.monthsGraphCostsTable.tBodies[0];
  tbody.textContent = "";

  const records = periodGraphs.monthsGraph.records;
  const drawn = periodGraphWindow("monthsGraph", records).slice().reverse();

  let columnTotalYearAgo = 0;
  let yearAgoCount = 0;

  drawn.forEach((record) =>
  {
    const parts = monthsTableParts(record.key);

    if (parts === null)
    {
      appendGraphTableRow(tbody, [String(record.key)]);
      return;
    }

    const previous = periodYearAgoRecordByKey(records, record.key);
    const costs = periodCostsOf(record);
    const yearAgo = previous
        ? periodCostsOf(previous)
        : {electra: null, exported: null, gas: null, netw: null, total: null};

    //-- The year-ago half keeps its own window — the drawn months' partners
    // one year back — but divides by the partners the ring actually holds,
    // never by a hard-coded twelve.
    if (previous !== null)
    {
      columnTotalYearAgo += yearAgo.total || 0;
      yearAgoCount++;
    }

    //-- One row exactly as the old costs page prints it: Month, Year,
    // Energy, Gas, Netw. and the bold euro-signed Total (Energy plus Gas
    // plus Netw.), then the same five columns of the year-ago partner.
    appendGraphTableRow(tbody,
    [
      parts.monthName,
      parts.yearLabel,
      graphCellNumber(monthsEnergyEuro(costs), 2),
      graphCellNumber(costs.gas, 2),
      graphCellNumber(costs.netw, 2),
      {text: graphCellEuro(costs.total), cls: "valueNumeric graphMoneyTotal"},
      parts.yearAgoLabel,
      graphCellNumber(monthsEnergyEuro(yearAgo), 2),
      graphCellNumber(yearAgo.gas, 2),
      previous ? graphCellNumber(yearAgo.netw, 2) : "-",
      {text: graphCellEuro(yearAgo.total), cls: "valueNumeric graphMoneyTotal"},
    ]);
  });

  const precedingAverage = monthsPrecedingAverage(records);
  const yearAgoAverage = (yearAgoCount > 0) ? (columnTotalYearAgo / yearAgoCount) : null;

  //-- Each label spans the four columns left of its half's Total, so the
  // words always fit on one line while the amount keeps its own column.
  appendGraphTableRow(tbody,
  [
    "",
    {text: "Average monthly amount", colspan: 4}, {text: graphCellAverage(precedingAverage), cls: "valueNumeric graphMoneyTotal"},
    {text: "Average monthly amount", colspan: 4}, {text: graphCellAverage(yearAgoAverage), cls: "valueNumeric graphMoneyTotal"},
  ], true);
}

// Used/returned bars on the energy panel: one bar pair per record (red
// upwards from the zero line, green hanging below it).
function drawPeriodBars(ctx, records, slot, plotLeft, yOfEnergy)
{
  const barWidth = Math.max(2, slot * 0.6);
  const zeroY = yOfEnergy(0);

  records.forEach((record, index) =>
  {
    const centre = plotLeft + (index + 0.5) * slot;
    const barX = centre - barWidth / 2;

    const entries =
    [
      {value: record.used || 0, color: GRAPH_COLORS.used, to: yOfEnergy(record.used || 0)},
      {value: record.returned || 0, color: GRAPH_COLORS.returned, to: yOfEnergy(-(record.returned || 0))},
    ];

    entries.forEach((bar) =>
    {
      if (bar.value <= 0)
      {
        return;
      }

      const top = Math.min(zeroY, bar.to);
      const bottom = Math.max(zeroY, bar.to);
      ctx.fillStyle = bar.color;
      ctx.globalAlpha = 0.85;
      ctx.fillRect(barX, top, barWidth, bottom - top);
      ctx.globalAlpha = 1;
    });
  });
}

// Months view: every drawn period stands as one group of two bars: the
// left bar the same month of the year before (orange used, light green
// returned), the right bar the period itself (red used, dark green
// returned). The year-ago partner is looked up among all retained records,
// not just the drawn window. A period whose year-ago month the ring no
// longer retains draws its pair alone, like the mockup's first months.
function drawPeriodBarsPaired(ctx, drawn, records, slot, plotLeft, yOfEnergy)
{
  const pairWidth = Math.max(4, slot * 0.7);
  const barWidth = Math.max(1, (pairWidth - 1) / 2);
  const zeroY = yOfEnergy(0);

  drawn.forEach((record, index) =>
  {
    const centre = plotLeft + (index + 0.5) * slot;
    const leftX = centre - pairWidth / 2;
    const rightX = leftX + barWidth + 1;
    const previous = periodYearAgoRecordByKey(records, record.key);

    const bars =
    [
      {x: leftX, value: previous ? (previous.used || 0) : 0, color: GRAPH_COLORS.usedPrevious, above: true},
      {x: rightX, value: record.used || 0, color: GRAPH_COLORS.used, above: true},
      {x: leftX, value: previous ? (previous.returned || 0) : 0, color: GRAPH_COLORS.returnedPrevious, above: false},
      {x: rightX, value: record.returned || 0, color: GRAPH_COLORS.returned, above: false},
    ];

    bars.forEach((bar) =>
    {
      if (bar.value <= 0)
      {
        return;
      }

      const end = bar.above ? yOfEnergy(bar.value) : yOfEnergy(-bar.value);
      const top = Math.min(zeroY, end);
      const bottom = Math.max(zeroY, end);
      ctx.fillStyle = bar.color;
      ctx.globalAlpha = 0.85;
      ctx.fillRect(bar.x, top, barWidth, bottom - top);
      ctx.globalAlpha = 1;
    });
  });
}

function drawPeriodGraph(viewId)
{
  const canvas = el[viewId + "Canvas"];

  if (canvas === null)
  {
    return;
  }

  const config = PERIOD_GRAPHS[viewId];
  const graph = periodGraphs[viewId];
  const wrap = canvas.parentElement;
  const cssWidth = Math.max(320, wrap.clientWidth - 16);
  const cssHeight = GRAPH_LAYOUT.legendHeight + GRAPH_LAYOUT.panelHeight + config.labelsHeight +
                    GRAPH_LAYOUT.panelGap + GRAPH_LAYOUT.legendHeight +
                    GRAPH_LAYOUT.gasPanelHeight + config.labelsHeight + GRAPH_LAYOUT.bottomPad;
  const dpr = window.devicePixelRatio || 1;

  canvas.width = Math.round(cssWidth * dpr);
  canvas.height = Math.round(cssHeight * dpr);
  canvas.style.width = cssWidth + "px";
  canvas.style.height = cssHeight + "px";

  const ctx = canvas.getContext("2d");
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, cssWidth, cssHeight);

  const records = graph.records;

  //-- Months view: only the newest twelve periods take the axis (one paired
  // group each); every older retained month only serves as a pair partner.
  const paired = (viewId === "monthsGraph");
  const drawn = paired ? periodGraphWindow(viewId, records) : records;

  const plotLeft = GRAPH_LAYOUT.marginLeft;
  const plotWidth = Math.max(10, cssWidth - plotLeft - GRAPH_LAYOUT.marginRight);
  const slot = (drawn.length > 0) ? (plotWidth / drawn.length) : plotWidth;

  // Both panels share the period axis; the lower one sits under the rotated
  // labels of the upper panel with its own legend row in between. The label
  // band is exactly as tall as the slanted text needs (see
  // drawGraphTimeLabels), so no dead space survives between the panels.
  const panel1 =
  {
    y: GRAPH_LAYOUT.legendHeight,
    height: GRAPH_LAYOUT.panelHeight,
  };
  const panel2 =
  {
    y: panel1.y + panel1.height + config.labelsHeight + GRAPH_LAYOUT.panelGap +
       GRAPH_LAYOUT.legendHeight,
    height: GRAPH_LAYOUT.gasPanelHeight,
  };

  let maxUsed = 0;
  let maxReturned = 0;
  let maxGas = 0;

  drawn.forEach((record) =>
  {
    maxUsed = Math.max(maxUsed, record.used || 0);
    maxReturned = Math.max(maxReturned, record.returned || 0);
    maxGas = Math.max(maxGas, record.gas || 0);

    //-- The months view adds the left bars and the light blue line of the
    // same month one year back (outside the drawn window): their amounts
    // have to be on the scales too or they would tower over the panels.
    if (paired)
    {
      const previous = periodYearAgoRecordByKey(records, record.key);

      if (previous !== null)
      {
        maxUsed = Math.max(maxUsed, previous.used || 0);
        maxReturned = Math.max(maxReturned, previous.returned || 0);
        maxGas = Math.max(maxGas, previous.gas || 0);
      }
    }
  });

  //-- One kWh scale serves both directions so a red and a green bar of the
  // same value have the same length; the zero line ends up between the
  // scaled used span above and the scaled returned span below.
  const kwhStep = graphStep(Math.max(maxUsed, maxReturned), KWH_STEPS, 1);
  const kwhTop = (maxUsed > 0) ? graphScale(maxUsed, kwhStep) : 0;
  const kwhBottom = (maxReturned > 0) ? -graphScale(maxReturned, kwhStep) : 0;

  // An empty panel still needs a scale to sit its zero line on.
  if ((kwhTop === 0) && (kwhBottom === 0))
  {
    kwhTop = kwhStep;
  }
  const gasStep = graphStep(maxGas, KWH_STEPS, 1);
  const gasMax = graphScale(maxGas, gasStep);

  //-- Upper panel: the used/returned bars (grouped per period on the months
  // view) on the zero line.
  const yOfEnergy = drawGraphPanelFrame(ctx, panel1, kwhStep, kwhTop, kwhBottom, "kWh",
                                        paired
                                        ? [{color: GRAPH_COLORS.used, label: "Import (this period)"},
                                           {color: GRAPH_COLORS.usedPrevious, label: "Import (previous)"},
                                           {color: GRAPH_COLORS.returned, label: "Export (this period)"},
                                           {color: GRAPH_COLORS.returnedPrevious, label: "Export (previous)"}]
                                        : [{color: GRAPH_COLORS.used, label: "Import"},
                                           {color: GRAPH_COLORS.returned, label: "Export"}],
                                        plotLeft, plotWidth);

  const energyLabelEvery = graphTimeLabelEvery(ctx, drawn,
                      (record) => periodGraphLabel(config.ring, record.key), slot);

  drawGraphTimeGuides(ctx, drawn, panel1, energyLabelEvery, slot, plotLeft);

  if (paired)
  {
    drawPeriodBarsPaired(ctx, drawn, records, slot, plotLeft, yOfEnergy);
  }
  else
  {
    drawPeriodBars(ctx, drawn, slot, plotLeft, yOfEnergy);
  }

  drawGraphTimeLabels(ctx, drawn, panel1, energyLabelEvery, slot, plotLeft,
                      (record) => periodGraphLabel(config.ring, record.key));

  //-- Lower panel: the gas m³ per period as a blue line (the months view
  // adds the light blue line of the same months one year back).
  const yOfGas = drawGraphPanelFrame(ctx, panel2, gasStep, gasMax, 0, "m³",
                                     paired
                                     ? [{color: GRAPH_COLORS.gas, label: "Gas (this period)"},
                                        {color: GRAPH_COLORS.gasPrevious, label: "Gas (previous)"}]
                                     : [{color: GRAPH_COLORS.gas, label: "Gas"}],
                                     plotLeft, plotWidth);

  drawGraphTimeGuides(ctx, drawn, panel2, energyLabelEvery, slot, plotLeft);

  if (drawn.length > 0)
  {
    drawGraphLine(ctx, drawn.map((record) => record.gas || 0), 0, slot, plotLeft, yOfGas,
                  GRAPH_COLORS.gas);

    if (paired)
    {
      drawGraphLine(ctx, drawn.map((record) =>
      {
        const previous = periodYearAgoRecordByKey(records, record.key);

        return previous ? (previous.gas || 0) : null;
      }), 0, slot, plotLeft, yOfGas, GRAPH_COLORS.gasPrevious);
    }
  }

  drawGraphTimeLabels(ctx, drawn, panel2, energyLabelEvery, slot, plotLeft,
                      (record) => periodGraphLabel(config.ring, record.key));

  graph.layout =
  {
    records: drawn,
    //-- All retained records behind the drawn window: the months view looks
    // up each group's year-ago partner here.
    allRecords: records,
    slot: slot,
    plotLeft: plotLeft,
    cssWidth: cssWidth,
    panelEnergy: panel1,
    panelGas: panel2,
    // Cursor above this y belongs to the kWh panel, below it to the gas
    // panel (the rotated period labels in between stay with the kWh panel).
    panelSplitY: (panel1.y + panel1.height + panel2.y) / 2,
    yOfEnergy: yOfEnergy,
    yOfGas: yOfGas,
  };
  updatePeriodGraphTooltip(viewId);
}

// Hover popups: separate chips per series (same chip style as the power
// history popup). Every view reads one bar at a time: while the cursor is
// over the energy panel it gets exactly one chip, for the bar it sits on
// (above the zero line that bar is a used (red) bar, below it a returned
// (green) one), riding along that bar. The months view additionally
// splits the slot in two columns (left the same month one year back,
// right this period); the hours and days views read the hovered period's
// own bars. Over the gas panel a single chip shows the gas m³. The chips
// centre on their own bar and stay inside the plot.
function updatePeriodGraphTooltip(viewId)
{
  const graph = periodGraphs[viewId];
  const canvas = el[viewId + "Canvas"];

  if (canvas === null)
  {
    return;
  }

  const paired = (viewId === "monthsGraph");

  if (graph.tips === null)
  {
    graph.tips = {};

    // The months view rides four energy bars (this period and the same
    // month of last year, used and returned), the other views two. The
    // hours and days views add one combined chip (issue #77): Import and
    // Export of the hovered period in a single chip under the right
    // aligned period label.
    const series = [["used", "tipUsed"], ["returned", "tipReturned"]];

    if (paired)
    {
      series.push(["usedPrevious", "tipUsedPrevious"], ["returnedPrevious", "tipReturnedPrevious"]);
    }
    else
    {
      series.push(["combined", "tipBoth"]);
    }

    series.push(["gas", "tipGas"]);

    series.forEach((entry) =>
    {
      const tip = document.createElement("div");
      tip.className = "hoursGraphTooltip " + entry[1];
      tip.hidden = true;

      //-- The combined chip carries three lines: the chip style collapses
      // newlines otherwise, so it keeps its own pre face like the Actual
      // view's chip.
      if (entry[0] === "combined")
      {
        tip.style.whiteSpace = "pre";
      }

      canvas.parentElement.appendChild(tip);
      graph.tips[entry[0]] = tip;
    });
  }

  const tips = graph.tips;

  Object.keys(tips).forEach((name) =>
  {
    tips[name].hidden = true;
  });

  const layout = graph.layout;

  if ((layout === null) || (layout.records.length === 0) ||
      (graph.hoverX === null) || (graph.hoverY === null))
  {
    return;
  }

  const index = Math.min(layout.records.length - 1,
                         Math.max(0, Math.floor((graph.hoverX - layout.plotLeft) / layout.slot)));
  const record = layout.records[index];
  const centre = layout.plotLeft + (index + 0.5) * layout.slot;

  function place(tip, top, x)
  {
    tip.hidden = false;

    const half = tip.offsetWidth / 2;
    const left = Math.min(layout.cssWidth - half, Math.max(half, x));
    tip.style.left = (canvas.offsetLeft + left) + "px";
    tip.style.top = (canvas.offsetTop + top) + "px";
  }

  if (graph.hoverY >= layout.panelSplitY)
  {
    // The chip carries the period's effective gas price when the record
    // has one (the graph API derives it: the gas amount ÷ m³, null at
    // zero use).
    const gasEff = ((typeof record.gaseff === "number") && Number.isFinite(record.gaseff))
                   ? (" · " + record.gaseff.toFixed(4) + " €/m³")
                   : "";

    tips.gas.textContent = (record.gas || 0).toFixed(3) + " m³" + gasEff;
    place(tips.gas, layout.panelGas.y + 2, centre);
    return;
  }

  const energy = layout.panelEnergy;

  if (!paired)
  {
    // Hours and days views show one combined chip per hovered period (issue
    // #77): the period label right aligned on the first line — "hh:mm" on
    // the hours ring, "dd-mm" on the days ring — over the Import and the
    // Export value of that period below. The chip rides along the period's
    // bars, clamped inside the panel.
    const usedValue = record.used || 0;
    const returnedValue = record.returned || 0;
    const usedLine = "Import " + usedValue.toFixed(3) + " kWh";
    const returnedLine = "Export " + returnedValue.toFixed(3) + " kWh";
    const label = periodTipLabel(PERIOD_GRAPHS[viewId].ring, record.key);
    const width = Math.max(label.length, usedLine.length, returnedLine.length);

    tips.combined.textContent = label.padStart(width, " ") + "\n" + usedLine + "\n" + returnedLine;

    // Three lines stand about 54 px: the chip sits above the taller bar of
    // the period (the used one; the returned bar hangs below the zero
    // line), clamped inside the energy panel.
    const chipTop = Math.max(energy.y + 2,
                             Math.min(layout.yOfEnergy(Math.max(usedValue, 0)) - 56,
                                      energy.y + energy.height - 56));

    place(tips.combined, chipTop, centre);

    return;
  }

  // Months view: one chip for the hovered bar only. The slot geometry
  // mirrors drawPeriodBarsPaired (left column the same month of last year,
  // right column this period); above the zero line the cursor reads a
  // used bar, below it a returned one.
  const pairWidth = Math.max(4, layout.slot * 0.7);
  const barWidth = Math.max(1, (pairWidth - 1) / 2);
  const leftX = centre - pairWidth / 2;
  const rightX = leftX + barWidth + 1;

  const fromPrevious = (graph.hoverX < centre);
  const previous = periodYearAgoRecordByKey(layout.allRecords, record.key);

  // The left column only holds bars when the ring retains the month of
  // last year; hovering that empty column shows nothing.
  if (fromPrevious && (previous === null))
  {
    return;
  }

  const source = fromPrevious ? previous : record;
  const isUsed = (graph.hoverY < layout.yOfEnergy(0));
  const value = (isUsed ? source.used : source.returned) || 0;
  const tipName = isUsed ? (fromPrevious ? "usedPrevious" : "used")
                         : (fromPrevious ? "returnedPrevious" : "returned");
  const label = (isUsed ? "Import" : "Export") +
                (fromPrevious ? " (previous)" : " (this period)");

  tips[tipName].textContent = label + " " + value.toFixed(3) + " kWh";

  const chipTop = isUsed
                ? Math.max(energy.y + 2,
                           Math.min(layout.yOfEnergy(value) - 22, energy.y + energy.height - 22))
                : Math.max(energy.y + 2,
                           Math.min(layout.yOfEnergy(-value) + 3, energy.y + energy.height - 22));

  place(tips[tipName], chipTop, (fromPrevious ? rightX : leftX) + barWidth / 2);
}

//-- --------------------------------------------------------------------------
//-- Actual Graph view
//-- --------------------------------------------------------------------------

// The device aggregates the accepted telegrams into five-minute energy
// windows (issue #74): per window the delivered and returned energy in Wh
// of each phase, the time-weighted held gas m³/h average and the window's
// "HH:MM:SS" start time. Each bar carries the consumption or the feed-in
// of its five minutes instead of the instantaneous watts of single
// telegrams. The ring holds a hundred windows; cmd=actualgraph echoes the
// window length as "windowSeconds" and the slot count as "capacity", and
// the view plots on that pitch. The view draws the windows right aligned
// in the full-capacity plot, so the newest windows fill the graph at the
// right edge — the window in progress grows in the right-most column and a
// full ring shifts one slot to the left with every closed window. Three
// used (L1..L3) and three returned (L1..L3) checkboxes switch each phase's
// stacked series on and off; the energy scale follows the visible series
// only. The lower panel carries the gas line, like the actualGraph mockup.
// The view follows the telegram cadence: the device pushes nothing here, so
// the SPA polls cmd=actualgraph on the Phase Load timer while it is open.

// Baseline plot geometry: the device reports its real window-ring size in
// every cmd=actualgraph frame (message.capacity) and the view adopts it, so
// these values only serve until the first frame arrives.
const ACTUAL_GRAPH =
{
  capacity: 100,
  windowSeconds: 300,
  marginLeft: 46,
  marginRight: 10,
  legendHeight: 16,
  panelHeight: 150,
  gasPanelHeight: 90,
  labelsHeight: 40,
  panelGap: 14,
  bottomPad: 8,
};

// Scale ladder of the five-minute energy bars: whole watt-hour steps from
// 5 Wh up, on the same "smallest step whose fifth grid line reaches the
// largest bar" rule the watt views use (graphStep).
const WH_STEPS = [5, 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000, 50000];

// Three shades per direction like the actualGraph mockup: light L1, mid
// L2, dark L3, so the stacked series stay readable on top of each other.
const ACTUAL_COLORS =
{
  used: ["#ffc2c2", "#ff453a", "#b4000e"],
  returned: ["#a7f3c0", "#34c759", "#0a7d2c"],
  gas: "#007aff",
};

const actualGraph = {records: [], layout: null, hoverX: null, hoverY: null, tip: null};
let actualGraphTimer = null;

function setActualGraphState(message)
{
  el.actualGraphState.textContent = message;
}

function renderActualGraph(message)
{
  // The rolling table has landed: retire the loading popup of the screen.
  hideWaitingOverlay();

  actualGraph.records = Array.isArray(message.records) ? message.records : [];

  //-- The device reports the real size of its window ring and the window
  // length it aggregates on: the plot always uses that pitch.
  if (Number.isFinite(message.capacity) && (message.capacity > 0))
  {
    ACTUAL_GRAPH.capacity = Math.round(message.capacity);
  }

  if (Number.isFinite(message.windowSeconds) && (message.windowSeconds > 0))
  {
    ACTUAL_GRAPH.windowSeconds = Math.round(message.windowSeconds);
  }

  if (actualGraph.records.length === 0)
  {
    setActualGraphState("No five-minute windows retained yet (is a telegram arriving?).");
  }
  else
  {
    setActualGraphState(actualGraph.records.length + " of " + ACTUAL_GRAPH.capacity +
                        " five-minute windows plotted · /api/v3/actualgraph");
  }

  drawActualGraph();
}

// The six checkboxes of the toolbar: which phase series currently take
// part in the stacked bars and the scale.
function actualGraphVisible()
{
  const visible = {used: [true, true, true], returned: [true, true, true]};

  el.actualGraphChecks.querySelectorAll('input[type="checkbox"]').forEach((box) =>
  {
    const series = box.dataset.series;
    const phase = Number(box.dataset.phase);

    if ((series in visible) && (phase >= 0) && (phase < 3))
    {
      visible[series][phase] = box.checked;
    }
  });

  return visible;
}

function drawActualGraph()
{
  const canvas = el.actualGraphCanvas;

  if (canvas === null)
  {
    return;
  }

  const wrap = canvas.parentElement;
  const cssWidth = Math.max(320, wrap.clientWidth - 16);
  const cssHeight = ACTUAL_GRAPH.legendHeight + ACTUAL_GRAPH.panelHeight + ACTUAL_GRAPH.labelsHeight +
                    ACTUAL_GRAPH.panelGap + ACTUAL_GRAPH.legendHeight +
                    ACTUAL_GRAPH.gasPanelHeight + ACTUAL_GRAPH.labelsHeight + ACTUAL_GRAPH.bottomPad;
  const dpr = window.devicePixelRatio || 1;

  canvas.width = Math.round(cssWidth * dpr);
  canvas.height = Math.round(cssHeight * dpr);
  canvas.style.width = cssWidth + "px";
  canvas.style.height = cssHeight + "px";

  const ctx = canvas.getContext("2d");
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, cssWidth, cssHeight);

  const records = actualGraph.records;
  const visible = actualGraphVisible();
  const plotLeft = ACTUAL_GRAPH.marginLeft;
  const plotWidth = Math.max(10, cssWidth - plotLeft - ACTUAL_GRAPH.marginRight);

  // Steady capacity-slot pitch (the device's window-ring size): the newest
  // window always sits in the rightmost slot, so a filling ring grows in
  // from the right edge and a full one shifts left with every closed window.
  const slot = plotWidth / ACTUAL_GRAPH.capacity;
  const firstSlot = ACTUAL_GRAPH.capacity - records.length;

  const panel1 =
  {
    y: ACTUAL_GRAPH.legendHeight,
    height: ACTUAL_GRAPH.panelHeight,
  };
  const panel2 =
  {
    y: panel1.y + panel1.height + ACTUAL_GRAPH.labelsHeight + ACTUAL_GRAPH.panelGap +
       ACTUAL_GRAPH.legendHeight,
    height: ACTUAL_GRAPH.gasPanelHeight,
  };

  let maxUsed = 0;
  let maxReturned = 0;
  let maxGas = 0;

  records.forEach((record) =>
  {
    const used = Array.isArray(record.used) ? record.used : [];
    const returned = Array.isArray(record.returned) ? record.returned : [];
    let usedSum = 0;
    let returnedSum = 0;

    for (let phase = 0; phase < 3; phase++)
    {
      if (visible.used[phase])
      {
        usedSum += Math.max(0, used[phase] || 0);
      }

      if (visible.returned[phase])
      {
        returnedSum += Math.max(0, returned[phase] || 0);
      }
    }

    maxUsed = Math.max(maxUsed, usedSum);
    maxReturned = Math.max(maxReturned, returnedSum);
    maxGas = Math.max(maxGas, record.gas || 0);
  });

  const energyStep = graphStep(Math.max(maxUsed, maxReturned), WH_STEPS, 5);
  const energyTop = (maxUsed > 0) ? graphScale(maxUsed, energyStep) : 0;
  const energyBottom = (maxReturned > 0) ? -graphScale(maxReturned, energyStep) : 0;

  // An empty panel still needs a scale to sit its zero line on.
  if ((energyTop === 0) && (energyBottom === 0))
  {
    energyTop = energyStep;
  }
  const gasStep = graphStep(maxGas, KWH_STEPS, 1);
  const gasMax = graphScale(maxGas, gasStep);

  //-- Upper panel: one bar per five-minute window in which every phase
  // keeps its own colour and its own slab — the window's used energy stacks
  // upwards from the zero line (light L1 at the bottom, mid L2, dark L3 on
  // top) and the returned energy stacks downwards the same way; a white
  // hairline at each phase boundary keeps neighbouring slabs clearly
  // separated.
  const yOfEnergy = drawGraphPanelFrame(ctx, panel1, energyStep, energyTop, energyBottom, "Wh",
                                        [{color: ACTUAL_COLORS.used[0], label: "Import L1"},
                                         {color: ACTUAL_COLORS.used[1], label: "Import L2"},
                                         {color: ACTUAL_COLORS.used[2], label: "Import L3"},
                                         {color: ACTUAL_COLORS.returned[0], label: "Export L1"},
                                         {color: ACTUAL_COLORS.returned[1], label: "Export L2"},
                                         {color: ACTUAL_COLORS.returned[2], label: "Export L3"}],
                                        plotLeft, plotWidth);

  const actualLabelEvery = graphTimeLabelEvery(ctx, records,
                      (record) => record.time || "--:--:--", slot);

  drawGraphTimeGuides(ctx, records, panel1, actualLabelEvery, slot, plotLeft, firstSlot);

  const barWidth = Math.max(2, slot * 0.7);

  records.forEach((record, index) =>
  {
    const centre = plotLeft + (firstSlot + index + 0.5) * slot;
    const barX = centre - barWidth / 2;
    const used = Array.isArray(record.used) ? record.used : [];
    const returned = Array.isArray(record.returned) ? record.returned : [];
    let stackedUsed = 0;
    let stackedReturned = 0;

    for (let phase = 0; phase < 3; phase++)
    {
      const usedValue = visible.used[phase] ? Math.max(0, used[phase] || 0) : 0;

      if (usedValue > 0)
      {
        ctx.fillStyle = ACTUAL_COLORS.used[phase];
        ctx.globalAlpha = 0.9;
        ctx.fillRect(barX, yOfEnergy(stackedUsed + usedValue), barWidth,
                     yOfEnergy(stackedUsed) - yOfEnergy(stackedUsed + usedValue));
        ctx.globalAlpha = 1;

        //-- Hairline on the boundary to the phase stacked below, so each
        // phase slab of the bar reads as its own bar.
        if (stackedUsed > 0)
        {
          ctx.fillStyle = "rgba(255, 255, 255, 0.85)";
          ctx.fillRect(barX, yOfEnergy(stackedUsed) - 0.5, barWidth, 1);
        }

        stackedUsed += usedValue;
      }

      const returnedValue = visible.returned[phase] ? Math.max(0, returned[phase] || 0) : 0;

      if (returnedValue > 0)
      {
        ctx.fillStyle = ACTUAL_COLORS.returned[phase];
        ctx.globalAlpha = 0.9;
        ctx.fillRect(barX, yOfEnergy(-stackedReturned), barWidth,
                     yOfEnergy(-(stackedReturned + returnedValue)) - yOfEnergy(-stackedReturned));
        ctx.globalAlpha = 1;

        //-- Hairline on the boundary to the phase stacked further down.
        if (stackedReturned > 0)
        {
          ctx.fillStyle = "rgba(255, 255, 255, 0.85)";
          ctx.fillRect(barX, yOfEnergy(-stackedReturned) - 0.5, barWidth, 1);
        }

        stackedReturned += returnedValue;
      }
    }
  });

  drawGraphTimeLabels(ctx, records, panel1, actualLabelEvery, slot, plotLeft,
                      (record) => record.time || "--:--:--", firstSlot);

  //-- Lower panel: the held gas rate as a blue line.
  const yOfGas = drawGraphPanelFrame(ctx, panel2, gasStep, gasMax, 0, "m³/h",
                                     [{color: ACTUAL_COLORS.gas, label: "Gas"}],
                                     plotLeft, plotWidth);

  drawGraphTimeGuides(ctx, records, panel2, actualLabelEvery, slot, plotLeft, firstSlot);

  if (records.length > 0)
  {
    drawGraphLine(ctx, records.map((record) => record.gas || 0), firstSlot, slot, plotLeft,
                  yOfGas, ACTUAL_COLORS.gas);
  }

  drawGraphTimeLabels(ctx, records, panel2, actualLabelEvery, slot, plotLeft,
                      (record) => record.time || "--:--:--", firstSlot);

  actualGraph.layout =
  {
    records: records,
    slot: slot,
    firstSlot: firstSlot,
    plotLeft: plotLeft,
    cssWidth: cssWidth,
    panelEnergy: panel1,
    panelGas: panel2,
    panelSplitY: (panel1.y + panel1.height + panel2.y) / 2,
    zeroY: yOfEnergy(0),
    visible: visible,
  };
  updateActualGraphTooltip();
}

// Hover popup: one chip over the hovered slot. The energy panel splits at
// its zero line: hovering the red (delivered) half shows the window's
// delivered energy only, the green (returned) half the returned energy
// only — always for the phases the checkboxes keep visible — and hovering
// the gas panel below shows the gas m³/h only.
function updateActualGraphTooltip()
{
  const canvas = el.actualGraphCanvas;

  if (canvas === null)
  {
    return;
  }

  if (actualGraph.tip === null)
  {
    actualGraph.tip = document.createElement("div");
    actualGraph.tip.className = "hoursGraphTooltip";
    actualGraph.tip.style.whiteSpace = "pre";
    actualGraph.tip.hidden = true;
    canvas.parentElement.appendChild(actualGraph.tip);
  }

  const tip = actualGraph.tip;
  const layout = actualGraph.layout;

  if ((layout === null) || (layout.records.length === 0) ||
      (actualGraph.hoverX === null) || (actualGraph.hoverY === null))
  {
    tip.hidden = true;
    return;
  }

  const index = Math.min(layout.records.length - 1,
                         Math.max(0, Math.floor((actualGraph.hoverX - layout.plotLeft) / layout.slot) -
                                       layout.firstSlot));
  const record = layout.records[index];
  const inGasPanel = (actualGraph.hoverY >= layout.panelSplitY);
  const timeText = record.time || "--:--:--";
  let tipText;

  if (inGasPanel)
  {
    //-- The gas chip carries the gas trace's value and the window's start
    // time only: the electricity consumption stays out of it (issue #92).
    tipText = "gas  m³/h  " + (record.gas || 0).toFixed(3) + "   " + timeText;
  }
  else
  {
    const used = Array.isArray(record.used) ? record.used : [];
    const returned = Array.isArray(record.returned) ? record.returned : [];
    const body = [];

    // The energy panel reads both directions at once (issue #82): the
    // Import line and the Export line of the window, each listing the
    // phases the checkboxes keep visible with the window's energy in Wh; a
    // direction whose series are all switched off stays out of the chip.
    const usedParts = [];
    const returnedParts = [];

    for (let phase = 0; phase < 3; phase++)
    {
      if (layout.visible.used[phase])
      {
        usedParts.push("L" + (phase + 1) + " " + Math.round(used[phase] || 0));
      }

      if (layout.visible.returned[phase])
      {
        returnedParts.push("L" + (phase + 1) + " " + Math.round(returned[phase] || 0));
      }
    }

    if ((usedParts.length === 0) && (returnedParts.length === 0))
    {
      //-- Every series is switched off: nothing to read there.
      tip.hidden = true;
      return;
    }

    if (usedParts.length > 0)
    {
      body.push("Import Wh  " + usedParts.join("  "));
    }

    if (returnedParts.length > 0)
    {
      body.push("Export Wh  " + returnedParts.join("  "));
    }

    //-- The first line (issues #77 and #82): the window's total Import +
    // Export energy left aligned — the sum of the phases the checkboxes keep
    // visible — with the window's start time right aligned on that same
    // line, over the Import and the Export lines below.
    let usedSum = 0;
    let returnedSum = 0;

    for (let phase = 0; phase < 3; phase++)
    {
      if (layout.visible.used[phase])
      {
        usedSum += Math.max(0, used[phase] || 0);
      }

      if (layout.visible.returned[phase])
      {
        returnedSum += Math.max(0, returned[phase] || 0);
      }
    }

    const totalText = (usedSum + returnedSum).toFixed(1) + " Wh";
    const headWidth = Math.max((body.length > 0) ? body[0].length : 0,
                               totalText.length + timeText.length + 1);
    const head = totalText + " ".repeat(headWidth - totalText.length - timeText.length) + timeText;

    tipText = [head].concat(body).join("\n");
  }

  tip.textContent = tipText;
  tip.hidden = false;

  const centre = layout.plotLeft + (layout.firstSlot + index + 0.5) * layout.slot;
  const half = tip.offsetWidth / 2;
  const left = Math.min(layout.cssWidth - half, Math.max(half, centre));
  const panel = inGasPanel ? layout.panelGas : layout.panelEnergy;
  tip.style.left = (canvas.offsetLeft + left) + "px";
  tip.style.top = (canvas.offsetTop + panel.y + 2) + "px";
}

// The realtime table refreshes at least every five seconds; with a shorter
// read interval it follows that cadence instead (same timer rules as the
// Phase Load view, own handle so both views poll independently).
function updateActualGraphPolling()
{
  clearTimeout(actualGraphTimer);
  actualGraphTimer = null;

  if (state.screen !== "actualGraph")
  {
    return;
  }

  actualGraphTimer = setTimeout(() =>
  {
    wsSend("cmd=actualgraph");
    updateActualGraphPolling();
  }, powerPollDelayMs());
}

//-- --------------------------------------------------------------------------
//-- API view
//-- --------------------------------------------------------------------------

function setApiState(message)
{
  el.apiState.textContent = message;
}

// Self-contained styling for the result tab (see openApiResult): the tab
// is its own blank document, so it cannot rely on style.css; the palette
// follows the SPA (light iOS look, dark mode variant) and the JSON token
// colours are used by appendHighlightedJson.
const API_RESULT_CSS =
  "body{margin:0;background:#f2f2f7;color:#1c1c1e;" +
  "font-family:-apple-system,'Segoe UI',Helvetica,Arial,sans-serif;}" +
  "header{padding:14px 18px;background:#fff;border-bottom:1px solid #d1d1d6;" +
  "font-size:0.95rem;font-weight:600;word-break:break-all;}" +
  "main{padding:16px 18px;}" +
  "pre{margin:0;font-family:ui-monospace,Menlo,Consolas,monospace;" +
  "font-size:0.85rem;white-space:pre-wrap;word-break:break-word;}" +
  ".json .key{color:#0a3d91}.json .str{color:#0a7d2c}.json .num{color:#7a3eb5}" +
  ".json .bool{color:#c2410c}.json .nullt{color:#6e6e73;font-style:italic}" +
  ".error{color:#c0392b;font-weight:600}" +
  "@media (prefers-color-scheme:dark){body{background:#1c1c1e;color:#f2f2f7}" +
  "header{background:#2c2c2e;border-bottom-color:#3a3a3c}" +
  ".json .key{color:#7fb3ff}.json .str{color:#6fe08a}.json .num{color:#c9a0ff}" +
  ".json .bool{color:#ffb366}.json .nullt{color:#9a9aa0}.error{color:#ff6961}}";

// Appends an already indented JSON document to a <pre> in the result tab,
// one coloured <span> per token (key, string, number, boolean, null). The
// text only ever travels through textContent — like every other rendering
// path in this app, so telegram bytes are never interpreted as HTML.
function appendHighlightedJson(doc, pre, text)
{
  const tokenPattern =
    /("(\\u[a-zA-Z0-9]{4}|\\[^u]|[^\\"])*"(\s*:)?|\b(?:true|false)\b|\bnull\b|-?\d+(?:\.\d*)?(?:[eE][+-]?\d+)?)/g;

  let lastEnd = 0;
  let match = tokenPattern.exec(text);

  while (match !== null)
  {
    if (match.index > lastEnd)
    {
      pre.appendChild(doc.createTextNode(text.slice(lastEnd, match.index)));
    }

    const token = doc.createElement("span");
    let cls = "num";

    if (match[0].startsWith("\""))
    {
      cls = match[0].trimEnd().endsWith(":") ? "key" : "str";
    }
    else if ((match[0] === "true") || (match[0] === "false"))
    {
      cls = "bool";
    }
    else if (match[0] === "null")
    {
      cls = "nullt";
    }

    token.className = cls;
    token.textContent = match[0];
    pre.appendChild(token);

    lastEnd = tokenPattern.lastIndex;
    match = tokenPattern.exec(text);
  }

  if (lastEnd < text.length)
  {
    pre.appendChild(doc.createTextNode(text.slice(lastEnd)));
  }
}

// Opens the result of one GET endpoint in a new browser tab as a readable
// page: the tab is created inside the click gesture (a later window.open
// after the await would be popup-blocked), filled once the fetch settles.
// JSON answers arrive indented and token-coloured; the plain-text (raw
// telegram) and csv answers keep their exact bytes in a <pre>.
function openApiResult(url)
{
  const tab = window.open("", "_blank");

  if (tab === null)
  {
    setApiState("The browser blocked the result tab: allow pop-ups for this page.");
    return;
  }

  const doc = tab.document;
  doc.title = url;

  const style = doc.createElement("style");
  style.textContent = API_RESULT_CSS;

  const header = doc.createElement("header");
  header.textContent = "Loading " + url + " ...";

  const main = doc.createElement("main");

  doc.head.appendChild(style);
  doc.body.appendChild(header);
  doc.body.appendChild(main);

  fetch(url, {cache: "no-store"})
    .then((response) =>
    {
      const contentType = response.headers.get("content-type") || "";

      return response.text().then((text) =>
      {
        return {status: response.status, contentType: contentType, text: text};
      });
    })
    .then((result) =>
    {
      header.textContent = url + "  —  HTTP " + result.status;
      main.textContent = "";

      const pre = doc.createElement("pre");

      if (result.contentType.indexOf("application/json") >= 0)
      {
        let formatted = result.text;

        try
        {
          formatted = JSON.stringify(JSON.parse(result.text), null, 2);
        }
        catch (error)
        {
          //-- Not parseable after all: show the bytes as they arrived.
        }

        pre.className = "json";
        appendHighlightedJson(doc, pre, formatted);
      }
      else
      {
        pre.textContent = result.text;
      }

      main.appendChild(pre);
    })
    .catch((error) =>
    {
      header.textContent = url;
      main.textContent = "Could not load the endpoint: " + error.message;
      main.className = "error";
    });
}

// The query parameters the API view turns into radio buttons: the device
// publishes each choice list inside the endpoint URI (ring=<hours|days|
// months>, doc=contractHelp_en|contractHelp_nl, ini=<off|on>), wrapped in
// angle brackets or bare. The radios sit between the URI button and the
// row's description; their selection feeds the composed call of the GET
// button, so every parameterised endpoint opens with a concrete value (the
// device refuses an empty one). options lists the radio buttons in display
// order as [value, label] pairs; default is the device's own documented
// default and starts checked.
const API_RADIO_PARAMS =
{
  ring: {options: [["hours", "Hours"], ["days", "Days"], ["months", "Months"]],
         default: "hours"},
  doc: {options: [["contractHelp_nl", "Dutch"], ["contractHelp_en", "English"]],
        default: "contractHelp_en"},
  ini: {options: [["off", "Off"], ["on", "On"]],
        default: "off"},
};

// Finds the radio parameter of one published endpoint URI: a query
// parameter listed in API_RADIO_PARAMS whose pipe-separated choice list
// carries exactly the configured options. Returns the exact placeholder
// text inside the URI, the option list and the default, or null when the
// URI carries no radio parameter (such entries keep dropping their
// placeholders with the whole query, see apiOpenUrl).
function apiRadioParam(uri)
{
  const text = String(uri);
  const queryStart = text.indexOf("?");

  if (queryStart < 0)
  {
    return null;
  }

  const pairs = text.slice(queryStart + 1).split("&");

  for (let index = 0; index < pairs.length; index++)
  {
    const eq = pairs[index].indexOf("=");

    if (eq < 0)
    {
      continue;
    }

    const config = API_RADIO_PARAMS[pairs[index].slice(0, eq)];

    if (config === undefined)
    {
      continue;
    }

    const placeholder = pairs[index].slice(eq + 1);
    const bare = placeholder.replace(/^</, "").replace(/>$/, "");
    const values = bare.split("|");
    const expected = config.options.map((option) => option[0]);

    if ((values.length === expected.length) &&
        expected.every((value) => values.includes(value)))
    {
      return {placeholder: placeholder, options: config.options, default: config.default};
    }
  }

  return null;
}

// Turns a listed endpoint URI into one a browser tab can actually open:
// templated entries drop their placeholders and the whole query, and the
// device then answers with its documented defaults (the newest accepted
// telegram), so every GET row without radio parameters is openable as
// listed. Radio-parameterised endpoints never reach this path: their call
// is composed from the checked radio (see renderApiList).
function apiOpenUrl(uri)
{
  let url = String(uri);
  const queryStart = url.indexOf("?");

  if (queryStart >= 0)
  {
    url = url.slice(0, queryStart);
  }

  const placeholderStart = url.indexOf("<");

  if (placeholderStart >= 0)
  {
    url = url.slice(0, placeholderStart);
  }

  if (url.endsWith("/"))
  {
    url = url.slice(0, -1);
  }

  return url;
}

// Fetches the device's own published index (GET /api/v3, served straight
// from the same table the console and handlers use), so the documentation
// can never drift from the endpoints that are really registered.
function refreshApiList()
{
  setApiState("Loading the endpoint index from /api/v3...");

  fetch("/api/v3", {cache: "no-store"})
    .then((response) =>
    {
      if (!response.ok)
      {
        throw new Error("HTTP " + response.status);
      }

      return response.json();
    })
    .then((data) =>
    {
      renderApiList(data);
    })
    .catch((error) =>
    {
      setApiState("Could not load the endpoint index: " + error.message + ".");
      hideWaitingOverlay();
    });
}

// Builds the radio group of one parameterised endpoint row: one button per
// configured option in display order, the device's own default checked.
// Each row keeps its own group (a unique radio name per row), so picking
// an option never changes another row; the click reads the checked radio
// and composes the call from it (see renderApiList).
function buildApiParamRadios(radio, groupName)
{
  const group = document.createElement("div");
  group.className = "ringRadioGroup";

  radio.options.forEach((option) =>
  {
    const label = document.createElement("label");
    const input = document.createElement("input");
    input.type = "radio";
    input.name = groupName;
    input.value = option[0];
    input.checked = (option[0] === radio.default);
    label.appendChild(input);
    label.appendChild(document.createTextNode(" " + option[1]));
    group.appendChild(label);
  });

  // Safety net: a default outside the option list would leave the group
  // unchecked and the composed call valueless — check the first option.
  if ((group.querySelector("input:checked") === null) && (group.firstChild !== null))
  {
    group.firstChild.querySelector("input").checked = true;
  }

  return group;
}

// Builds one row per endpoint, mirroring the classic API documentation
// page: a blue button with the URI on the left and the description beside
// it. A GET button opens its result in a new browser tab; POST entries
// cannot be opened that way, so their button is greyed out and the
// description names the method. All text goes in through textContent.
// Endpoints whose URI carries a choice list (ring, doc, ini) show the URI
// with the choice list stripped — the radios between the button and the
// description carry the value — and their button composes the call from
// the checked radio. Every other row opens as listed.
function renderApiList(data)
{
  // The endpoint index has landed: retire the loading popup of the screen.
  hideWaitingOverlay();

  el.apiList.textContent = "";

  const endpoints = (data && Array.isArray(data.endpoints)) ? data.endpoints : [];

  if (endpoints.length === 0)
  {
    setApiState("The device reported no endpoints.");
    return;
  }

  let hasRadioRow = false;

  endpoints.forEach((endpoint, rowIndex) =>
  {
    const row = document.createElement("div");
    row.className = "apiRow";

    // A radio-parameterised row shows its URI with the choice list
    // stripped (the radios carry the value); every other row shows the
    // URI as published.
    const radio = apiRadioParam(endpoint.uri);
    const shownUri = (radio !== null)
      ? endpoint.uri.replace(radio.placeholder, "")
      : endpoint.uri;

    const button = document.createElement("button");
    button.type = "button";
    button.className = "apiButton";
    button.textContent = shownUri;

    row.appendChild(button);

    if (endpoint.method === "GET")
    {
      if (radio !== null)
      {
        hasRadioRow = true;

        const group = buildApiParamRadios(radio, "apiParam" + rowIndex);

        // The click reads the checked radio, so the call always carries
        // the selection the row shows; the tooltip follows the pick.
        const composeUrl = () =>
          endpoint.uri.replace(radio.placeholder, group.querySelector("input:checked").value);

        const refreshTitle = () =>
        {
          button.title = "Open " + composeUrl() + " in a new browser tab";
        };

        group.querySelectorAll("input").forEach((input) =>
        {
          input.addEventListener("change", refreshTitle);
        });

        button.addEventListener("click", () =>
        {
          openApiResult(composeUrl());
        });

        refreshTitle();
        row.appendChild(group);
      }
      else
      {
        const openUrl = apiOpenUrl(endpoint.uri);
        button.title = "Open " + openUrl + " in a new browser tab";
        button.addEventListener("click", () =>
        {
          openApiResult(openUrl);
        });
      }
    }
    else
    {
      button.disabled = true;
      button.title = endpoint.method + " endpoint: it cannot be opened in a browser tab";
    }

    const description = document.createElement("span");
    description.className = "apiDescription";
    description.textContent = (endpoint.method === "GET")
      ? endpoint.description
      : "[" + endpoint.method + "] " + endpoint.description;

    row.appendChild(description);
    el.apiList.appendChild(row);
  });

  setApiState(endpoints.length + " endpoints published under /api/v3: a GET button " +
              "opens its result in a new browser tab." +
              (hasRadioRow ? " The radio buttons between a URI and its description " +
                           "pick the parameters of the composed call." : ""));
}

//-- --------------------------------------------------------------------------
//-- Status view
//-- --------------------------------------------------------------------------

function setStatusState(message)
{
  el.statusState.textContent = message;
}

//-- The Status view shows the device's full status report — the same
//-- information the telnet console's "status long" command prints: the
//-- reception state and P1 pins, the counters, the boot statistics, MQTT,
//-- the clock, Wi-Fi, the control owners and the device state block. Both
//-- answers are read over plain HTTP: GET /api/v3/status carries the live
//-- facts (the per-second WebSocket status push does not carry the sent
//-- counter, the boot statistics, the TX polarity or the MQTT fields) and
//-- GET /api/v3/device carries the device state block the long form adds.
//-- The view loads when it opens and on [Refresh]; it does not poll.
function refreshStatusView()
{
  setStatusState("Loading the device status ...");

  Promise.all(
    ["/api/v3/status", "/api/v3/device"].map((url) =>
      fetch(url, {cache: "no-store"}).then((response) =>
      {
        if (!response.ok)
        {
          throw new Error("HTTP " + response.status + " from " + url);
        }

        return response.json();
      })
    )
  )
    .then((frames) =>
    {
      renderStatusView(frames[0], frames[1]);
    })
    .catch((error) =>
    {
      setStatusState("Could not load the device status: " + error.message + ".");
      hideWaitingOverlay();
    });
}

//-- Formats a byte count in the unit that fits the value best, exactly as
//-- the console's state block does: plain bytes below a kibibyte, Kbytes
//-- up to a mebibyte and Mbytes from there up.
function formatStatusBytes(bytes)
{
  if (bytes < 1024)
  {
    return bytes + " bytes";
  }

  if (bytes < 1024 * 1024)
  {
    return (bytes / 1024).toFixed(1) + " Kbytes";
  }

  return (bytes / (1024 * 1024)).toFixed(1) + " Mbytes";
}

//-- Formats an uptime in milliseconds the way the console prints it: whole
//-- days, then the rest of the day as a zero-padded hh:mm:ss.mmm clock.
function formatStatusUptime(ms)
{
  const days = Math.floor(ms / 86400000);
  const hours = Math.floor(ms / 3600000) % 24;
  const minutes = Math.floor(ms / 60000) % 60;
  const seconds = Math.floor(ms / 1000) % 60;
  const pad = (value) => String(value).padStart(2, "0");

  return days + " d, " + pad(hours) + ":" + pad(minutes) + ":" + pad(seconds) +
         "." + String(ms % 1000).padStart(3, "0");
}

//-- Appends one label/value row to the status table; all text goes in
//-- through textContent.
function addStatusRow(tbody, label, value)
{
  const row = document.createElement("tr");

  const labelCell = document.createElement("td");
  labelCell.textContent = label;

  const valueCell = document.createElement("td");
  valueCell.textContent = value;

  row.appendChild(labelCell);
  row.appendChild(valueCell);
  tbody.appendChild(row);
}

//-- Builds the report: the live status lines first (in the console's own
//-- order, its labels kept), then the device state block the "status
//-- long" form adds, separated by the copyright line like the console.
function renderStatusView(status, device)
{
  // The status report has landed: retire the loading popup of the screen.
  hideWaitingOverlay();

  const tbody = el.statusTable.tBodies[0];

  tbody.textContent = "";

  // The identity the operator checks first (issues #76 and #80): the
  // actual firmware version, its compile date and the toolchain it was
  // compiled with, then the hostname, the address and the copyright — each
  // field exactly once, before any other fact. The device block below
  // carries only the facts not named here.
  addStatusRow(tbody, "firmware", status.firmwareVersion);
  addStatusRow(tbody, "compile date", device.compileDate);
  addStatusRow(tbody, "compiled with",
                "ESP-IDF " + device.idfVersion + ", gcc " + device.compilerVersion);
  addStatusRow(tbody, "hostname", status.hostname);
  addStatusRow(tbody, "ip address", status.wifiIp);
  addStatusRow(tbody, "copyright", device.copyright);

  addStatusRow(tbody, "state",
                status.state + " (" + (status.receiverRunning ? "receiver running"
                                                             : "receiver stopped") + ")");

  // The RX pin: the test generator has no UART and ignores the polarity;
  // live data always arrives on the fixed P1 input.
  addStatusRow(tbody, "rx gpio",
                status.testMode
                  ? status.rxGpio + " (test data)"
                  : status.rxGpio + " (live P1, " + (status.rxInverted ? "inverted" : "normal") +
                    ")");

  addStatusRow(tbody, "tx gpio",
                status.txGpio + " (" + (status.txInverted ? "inverted" : "normal") + ")");
  addStatusRow(tbody, "profile", status.activeProfileId);
  addStatusRow(tbody, "interval", status.intervalSeconds + " s");
  addStatusRow(tbody, "uptime", formatStatusUptime(status.uptimeMs));
  addStatusRow(tbody, "counters",
                "accepted " + status.acceptedCount + ", rejected " + status.rejectedCount +
                ", sent " + status.sentCount + ", data loss " + status.dataLossCount);
  addStatusRow(tbody, "boot count", status.bootCount + " (since zerocounters)");
  addStatusRow(tbody, "last reset", status.lastResetReasonText);

  addStatusRow(tbody, "last accept",
                status.hasLastAccepted ? status.lastAcceptedAgeMs + " ms ago" : "none yet");

  // The diagnostic and the error line only exist when something was
  // recorded, like the console (they stay out of the report otherwise).
  const diagText = [status.lastDiagReason, status.lastDiagObis]
    .filter((text) => text && text.length > 0).join(" ");

  if (diagText !== "")
  {
    addStatusRow(tbody, "last diag", diagText);
  }

  if (status.lastError && status.lastError.length > 0)
  {
    addStatusRow(tbody, "last error", status.lastError);
  }

  addStatusRow(tbody, "device time",
                status.wallClock ? status.deviceTime : "clock not synchronised");
  addStatusRow(tbody, "wifi", "'" + status.wifiSsid + "' at " + status.wifiIp);

  // The MQTT broker block (issues #76 and #79): the broker URL first — it
  // says where the device publishes to — then the link state, the running
  // totals of sent and received messages and the topics and client id the
  // client works with; never the password. An empty field reads as "-"
  // while the built-in default stays in force on the wire.
  addStatusRow(tbody, "mqtt broker url", status.mqttBrokerUrl || "-");
  addStatusRow(tbody, "mqtt broker",
                status.mqttIntervalSeconds > 0
                  ? (status.mqttConnected ? "connected" : "not connected")
                  : "off (no broadcast interval)");
  addStatusRow(tbody, "mqtt sent", String(status.mqttPublishedCount));
  addStatusRow(tbody, "mqtt received", String(status.mqttReceivedCount));
  addStatusRow(tbody, "mqtt top topic", status.mqttTopTopic || "-");
  addStatusRow(tbody, "mqtt client id", status.mqttClientId || "-");
  addStatusRow(tbody, "mqtt sub topic", status.mqttSubTopic || "-");

  addStatusRow(tbody, "control",
                "web " + (status.controlWebClaimed ? "claimed" : "free") +
                ", telnet " + (status.controlTelnetClaimed ? "claimed" : "free"));

  //-- The device state block (the console's printState): chip, memory and
  //-- flash facts only — the identity facts lead the table now (issue
  //-- #80), so no field is named twice. Every size is formatted in the
  //-- unit that fits the value best.
  addStatusRow(tbody, "chip model",
                device.chipModel + " (revision " + device.chipRevisionMajor + "." +
                device.chipRevisionMinor + ", " + device.chipCores + " core(s))");
  addStatusRow(tbody, "chip ID",
                "0x" + Number(device.chipId).toString(16).toUpperCase().padStart(12, "0") +
                " (efuse mac)");
  addStatusRow(tbody, "CPU freq", device.cpuFreqMhz + " MHz (configured)");
  addStatusRow(tbody, "free heap", formatStatusBytes(device.freeHeapBytes));
  addStatusRow(tbody, "min free heap",
                formatStatusBytes(device.minFreeHeapBytes) + " (lowest since boot)");
  addStatusRow(tbody, "max block",
                formatStatusBytes(device.largestFreeBlockBytes) + " (largest free block)");
  addStatusRow(tbody, "free PSRAM", formatStatusBytes(device.psramFreeBytes));
  addStatusRow(tbody, "PSRAM size", formatStatusBytes(device.psramTotalBytes));
  addStatusRow(tbody, "free internal", formatStatusBytes(device.internalFreeBytes));
  addStatusRow(tbody, "internal size", formatStatusBytes(device.internalTotalBytes));
  addStatusRow(tbody, "max int block",
                formatStatusBytes(device.internalLargestFreeBlockBytes) +
                " (largest free internal block)");

  if (device.hasAppPartition)
  {
    addStatusRow(tbody, "program size",
                  formatStatusBytes(device.appPartitionBytes) + " (running app partition)");

    if (device.imageVerified)
    {
      addStatusRow(tbody, "program used", formatStatusBytes(device.imageBytes));
      addStatusRow(tbody, "free sketch",
                    formatStatusBytes(device.appPartitionBytes - device.imageBytes));
    }
    else
    {
      addStatusRow(tbody, "program used", "not verified");
    }

    if (device.hasImageHeader)
    {
      addStatusRow(tbody, "flash mode", device.flashMode);
      addStatusRow(tbody, "flash speed", device.flashSpeed);
    }
  }

  addStatusRow(tbody, "flash size",
                device.flashSizeReadable
                  ? formatStatusBytes(device.flashBytes)
                  : "unreadable (" + device.flashSizeError + ")");
  addStatusRow(tbody, "littlefs size",
                device.hasStoragePartition
                  ? formatStatusBytes(device.storageKb * 1024)
                  : "no storage partition");

  setStatusState("The device status as the telnet console's \"status long\" command " +
                 "reports it: GET /api/v3/status plus GET /api/v3/device.");
}

//-- --------------------------------------------------------------------------
//-- Tariffs view
//-- --------------------------------------------------------------------------

function setTariffsState(message)
{
  el.tariffsState.textContent = message;
}

// Formats a Date as the "YYYY-MM-DDTHH:MM:SSZ" the tariff query API
// expects for its from and to parameters (always UTC, whole seconds).
function toUtcIsoText(date)
{
  const pad = (value) => String(value).padStart(2, "0");

  return date.getUTCFullYear() + "-" + pad(date.getUTCMonth() + 1) + "-" + pad(date.getUTCDate()) +
         "T" + pad(date.getUTCHours()) + ":" + pad(date.getUTCMinutes()) + ":" +
         pad(date.getUTCSeconds()) + "Z";
}

// Formats one tariff boundary the way the device prints its wall clock
// ("DD-MM-YYYY HH:MM") in the browser's local time zone, so a quarter-hour
// price reads as the local instant it applies to. Text that does not parse
// as a date is shown verbatim instead of blanking the cell.
function formatTariffDateTime(isoText)
{
  const date = new Date(isoText);

  if (!Number.isFinite(date.getTime()))
  {
    return String(isoText);
  }

  const pad = (value) => String(value).padStart(2, "0");

  return pad(date.getDate()) + "-" + pad(date.getMonth() + 1) + "-" + date.getFullYear() +
         " " + pad(date.getHours()) + ":" + pad(date.getMinutes());
}

// The view's cached schedule: the intervals and the currency of the newest
// successful read (both presentations draw from this cache) and the
// presentation the radio group selected ("table" or "graph"). Switching
// the presentation never needs a device round trip. The layout and the tip
// carry the graph's hover state: the drawing geometry of the newest canvas
// frame (null until drawn or after a redraw) and the tooltip card.
const tariffsView = {intervals: [], currency: "EUR", mode: "table",
                     layout: null, tip: null};

// Reads the stored schedule from GET /api/v3/tariffs with resolution=raw
// (the same answer the API view can open in a tab): the query window starts
// a week back so an interval that covers the present but started earlier
// (a gas day spanning many quarter-hours) is never cut off — and so the
// recently expired records come back into the table and the graph — and
// runs a year ahead so it reaches the last stored interval whatever the
// supplier posted. The walk returns every interval overlapping the window.
// The graph's lighter reference lines need the fixed manual prices, so the
// view asks for the config frame as well (state.config rides along and the
// Settings view refreshes it the same way). Plain HTTP like the API view:
// no WebSocket command answers the schedule itself.
function refreshTariffs()
{
  setTariffsState("Reading the tariff schedule from /api/v3/tariffs...");

  //-- The graph draws the fixed manual prices (Tariff 1/2 Delivered,
  // Tariff 1/2 Received and Tariff Gas Delivered) as lighter reference
  // lines; the config frame carries them and keeps them current.
  wsSend("cmd=config");

  const nowMs = Date.now();
  const from = new Date(nowMs - 7 * 24 * 60 * 60 * 1000);
  const to = new Date(nowMs + 366 * 24 * 60 * 60 * 1000);
  const url = "/api/v3/tariffs?from=" + toUtcIsoText(from) +
              "&to=" + toUtcIsoText(to) + "&resolution=raw";

  fetch(url, {cache: "no-store"})
    .then((response) =>
    {
      // The device answers refusals with a small {"ok":false,"error":...}
      // document: its reason is shown instead of the bare status code.
      return response.json().then((data) =>
      {
        if (!response.ok)
        {
          throw new Error(data.error || ("HTTP " + response.status));
        }

        return data;
      });
    })
    .then((data) =>
    {
      tariffsView.intervals = (data && Array.isArray(data.intervals)) ? data.intervals : [];
      tariffsView.currency = (data && data.currency) ? data.currency : "EUR";
      showTariffsView();
    })
    .catch((error) =>
    {
      setTariffsState("Could not read the tariff schedule: " + error.message + ".");
      hideWaitingOverlay();
    });
}

// The schedule's last boundary: the newest finite end across all intervals
// and its ISO text. The present at or past it means the dynamic prices are
// over and the fixed manual prices take over — the graph then rides them
// alone. Returns -Infinity and "" when no interval carries a parsable end.
function tariffsLastEnd(intervals)
{
  let lastEndMs = -Infinity;
  let lastEndIso = "";

  intervals.forEach((interval) =>
  {
    const endMs = Date.parse(interval.end);

    if (Number.isFinite(endMs) && (endMs >= lastEndMs))
    {
      lastEndMs = endMs;
      lastEndIso = interval.end;
    }
  });

  return {lastEndMs: lastEndMs, lastEndIso: lastEndIso};
}

// Puts the view in the presentation its radio group selects: the table rows
// or the graph canvas, both drawn from the cached schedule. The table empties
// when no dynamic price is stored at all or the present lies at or past the
// last interval's end; in that ended state the graph keeps the fixed manual
// prices as its only lines instead of vanishing (the user ruling of
// 10-12-2026), while the table has no fixed-price rows to show.
function showTariffsView()
{
  // The tariff schedule (or the refreshed config frame) has landed: retire
  // the loading popup of the screen.
  hideWaitingOverlay();

  const graphMode = (tariffsView.mode === "graph");

  //-- The sticky head (title, status line and presentation toolbar) only
  // rides in Table mode, where the row list is the long part of the card
  // (the user ruling of 07-12-2026); the graph stays at its natural place.
  el.viewTariffs.classList.toggle("isTableMode", !graphMode);

  el.tariffsTableWrap.hidden = graphMode;
  el.tariffsGraphCanvasWrap.hidden = !graphMode;

  const intervals = tariffsView.intervals;
  const nowMs = Date.now();

  //-- The schedule's last boundary (the newest finite end): the present at
  // or past it means the dynamic prices are over.
  const lastEnd = tariffsLastEnd(intervals);
  const scheduleOver = (intervals.length > 0) &&
                       (!Number.isFinite(lastEnd.lastEndMs) || (nowMs >= lastEnd.lastEndMs));

  if ((intervals.length === 0) || scheduleOver)
  {
    el.tariffsTable.tBodies[0].textContent = "";

    setTariffsState((intervals.length === 0)
                      ? "No dynamic tariff prices are stored on the device."
                      : "The dynamic price schedule ended at " + formatTariffDateTime(lastEnd.lastEndIso) +
                        " — the fixed prices are used from now on.");

    //-- Once the dynamic schedule is over the graph keeps the fixed manual
    // prices as its only lines (the user ruling of 10-12-2026): the expired
    // dynamic step lines must not ride along, and this redraw clears any
    // canvas left over from before the schedule ended.
    if (graphMode && scheduleOver)
    {
      drawTariffsGraph();
    }

    return;
  }

  if (graphMode)
  {
    setTariffsState(intervals.length + ((intervals.length === 1) ? " interval" : " intervals") +
                    " plotted · prices in " + tariffsView.currency +
                    " per kWh (import and export) and per m³ (gas) · the fixed manual prices" +
                    " ride as lighter lines · read at " + new Date().toLocaleTimeString("en-GB"));

    drawTariffsGraph();
    return;
  }

  renderTariffRows(intervals);
}

// Builds the table presentation: one row per fetched interval, oldest first
// — expired records are shown again. The row that covers the present moment
// carries the tariffNowRow highlight (light blue background, bold values).
// All text goes in through textContent.
function renderTariffRows(intervals)
{
  const tbody = el.tariffsTable.tBodies[0];
  tbody.textContent = "";

  const nowMs = Date.now();

  intervals.forEach((interval) =>
  {
    const startMs = Date.parse(interval.start);
    const endMs = Date.parse(interval.end);

    const row = document.createElement("tr");

    if (Number.isFinite(startMs) && Number.isFinite(endMs) &&
        (startMs <= nowMs) && (nowMs < endMs))
    {
      row.className = "tariffNowRow";
    }

    const cells = [
      formatTariffDateTime(interval.start),
      formatTariffDateTime(interval.end),
      graphCellNumber(interval.importPricePerKwh, 4),
      graphCellNumber(interval.exportPricePerKwh, 4),
      graphCellNumber(interval.gasPricePerM3, 4),
    ];

    cells.forEach((text, index) =>
    {
      const cell = document.createElement("td");
      cell.textContent = text;

      // The price columns align right so the digits of successive
      // intervals line up; the two time columns keep the default left.
      if (index > 1)
      {
        cell.className = "valueNumeric";
      }

      row.appendChild(cell);
    });

    tbody.appendChild(row);
  });

  setTariffsState(intervals.length + ((intervals.length === 1) ? " interval" : " intervals") +
                  " shown (expired records included) · prices in " + tariffsView.currency +
                  " per kWh (delivered and returned) and per m³ (gas) · read at " +
                  new Date().toLocaleTimeString("en-GB"));

  //-- Seat the view on the active record: the current row lands five rows
  // below the top of the visible window (a little expired context above
  // it, the user ruling of 07-12-2026), so the eye lands on "now" when the
  // table opens instead of at the end of a long expired-record list. The
  // table wrap scrolls the page itself (no inner vertical scrollbar).
  const nowRow = tbody.querySelector("tr.tariffNowRow");

  if (nowRow !== null)
  {
    const rowAbove = nowRow.previousElementSibling;
    const rowHeight = (rowAbove !== null ? rowAbove.offsetHeight : nowRow.offsetHeight) || 32;
    const rowPageTop = nowRow.getBoundingClientRect().top + window.scrollY;
    //-- The sticky head covers the top of the visible window once it pins,
    // so the seat counts its five rows from below the head (the user ruling
    // of 07-12-2026); without a pinned head the offset stays zero.
    const head = document.querySelector("#viewTariffs.isTableMode .tariffsHead");
    const headHeight = (head !== null) ? head.offsetHeight : 0;

    window.scrollTo(0, Math.max(0, rowPageTop - headHeight - 5 * rowHeight));
  }
}

//-- Price ladder of the graph's y axis: the smallest step whose grid lines
//-- stay sparse enough for the plotted range (the same smallest-step-that-
//-- fits idea as the kWh ladder of the period graphs).
const TARIFF_PRICE_STEPS = [0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1, 2, 5];

//-- Time tick ladder of the graph's x axis (milliseconds): the smallest step
//-- that keeps the ticks at least 80 px apart on the plot.
const TARIFF_TICK_STEPS_MS = [15 * 60e3, 30 * 60e3, 3600e3, 2 * 3600e3, 3 * 3600e3, 6 * 3600e3,
                              12 * 3600e3, 86400e3, 2 * 86400e3, 7 * 86400e3, 14 * 86400e3,
                              30 * 86400e3];

//-- The graph's series colours: the dynamic step lines ride the established
//-- red/green/blue of the period graphs, the fixed manual prices the same
//-- hues in lighter shades (Tariff 1 and Tariff 2 get one shade each).
const TARIFF_GRAPH_COLORS =
{
  import: "#ff3b30",
  export: "#34c759",
  gas: "#007aff",
  importFixed1: "#ff8a80",
  importFixed2: "#ffc9c4",
  exportFixed1: "#8ce99a",
  exportFixed2: "#c9f5d5",
  gasFixed: "#a5d8ff",
};

// The fixed manual prices of the config frame as graph entries (null when
// the frame has not arrived or the value is unusable): Tariff 1 and Tariff 2
// Delivered (import), Tariff 1 and Tariff 2 Received (export) and Tariff Gas
// Delivered, each riding its own lighter colour. The export pair carries
// dash: true: a supplier may publish one price for both directions, and a
// solid light-green line drawn over the solid lighter import shade would
// hide it completely (the same ruling as the dynamic export line).
function tariffFixedPrices()
{
  const settings = (state.config && state.config.settings) ? state.config.settings : null;

  const pick = (name) => (settings && Number.isFinite(settings[name])) ? settings[name] : null;

  return [
    {color: TARIFF_GRAPH_COLORS.importFixed1, label: "Fixed import T1", unit: "/kWh", value: pick("tariff1ImportPricePerKwh"), dash: false},
    {color: TARIFF_GRAPH_COLORS.importFixed2, label: "Fixed import T2", unit: "/kWh", value: pick("tariff2ImportPricePerKwh"), dash: false},
    {color: TARIFF_GRAPH_COLORS.exportFixed1, label: "Fixed export T1", unit: "/kWh", value: pick("tariff1ExportPricePerKwh"), dash: true},
    {color: TARIFF_GRAPH_COLORS.exportFixed2, label: "Fixed export T2", unit: "/kWh", value: pick("tariff2ExportPricePerKwh"), dash: true},
    {color: TARIFF_GRAPH_COLORS.gasFixed, label: "Fixed gas", unit: "/m³", value: pick("tariffGasPricePerM3"), dash: false},
  ];
}

// The cached schedule as plottable records: the interval boundaries as
// millisecond instants (NaN when the text does not parse) beside the three
// prices, so the table and the graph read one and the same cache.
function tariffIntervalsWithTimes(intervals)
{
  return intervals.map((interval) =>
  {
    return {
      startMs: Date.parse(interval.start),
      endMs: Date.parse(interval.end),
      import: interval.importPricePerKwh,
      export: interval.exportPricePerKwh,
      gas: interval.gasPricePerM3,
    };
  });
}

// One series as step-plot points: every plottable interval contributes its
// start and end at its price (a flat segment), an unusable price contributes
// nulls that break the line, so gaps and unknown prices never invent a value.
function tariffSeriesPoints(records, pick)
{
  const points = [];

  records.forEach((record) =>
  {
    const value = pick(record);

    if (Number.isFinite(value) && Number.isFinite(record.startMs) && Number.isFinite(record.endMs))
    {
      points.push({t: record.startMs, v: value}, {t: record.endMs, v: value});
    }
    else
    {
      points.push(null, null);
    }
  });

  return points;
}

// A step-plot polyline through the points (see tariffSeriesPoints): nulls
// close the line, so a missing price leaves a gap instead of a false value.
function drawTariffStepLine(ctx, points, xOf, yOf, color)
{
  ctx.strokeStyle = color;
  ctx.lineWidth = 1.5;
  ctx.beginPath();

  let open = false;

  points.forEach((point) =>
  {
    if (point === null)
    {
      open = false;
      return;
    }

    const x = xOf(point.t);
    const y = yOf(point.v);

    if (open)
    {
      ctx.lineTo(x, y);
    }
    else
    {
      ctx.moveTo(x, y);
      open = true;
    }
  });

  ctx.stroke();
}

// The legend above the panel: colour chip + label per entry, packed into as
// many centred rows as the plot width needs (the tariff graph carries up to
// eight entries: three dynamic step lines and five fixed ones). Returns the
// height the legend occupies so the caller can seat the panel below it.
function drawTariffLegend(ctx, entries, plotLeft, plotWidth, topY)
{
  ctx.font = "10px " + cssVar("--font", "sans-serif");

  const secondaryColor = cssVar("--secondary", "#6e6e73");
  const widths = entries.map((entry) => 11 + 4 + ctx.measureText(entry.label).width + 16);
  const rows = [[]];
  let rowWidth = 0;

  entries.forEach((entry, index) =>
  {
    if ((rowWidth + widths[index] > plotWidth) && (rows[rows.length - 1].length > 0))
    {
      rows.push([]);
      rowWidth = 0;
    }

    rows[rows.length - 1].push(index);
    rowWidth += widths[index];
  });

  rows.forEach((row, rowIndex) =>
  {
    const total = row.reduce((sum, index) => sum + widths[index], 0);
    let legendX = plotLeft + Math.max(0, (plotWidth - total) / 2);
    const rowY = topY + rowIndex * 15;

    row.forEach((index) =>
    {
      const entry = entries[index];

      //-- A dashed series shows its chip as a dashed stroke so the legend
      // tells the eye which line rides dashed on the plot.
      if (entry.dash)
      {
        ctx.strokeStyle = entry.color;
        ctx.lineWidth = 2;
        ctx.setLineDash([4, 3]);
        ctx.beginPath();
        ctx.moveTo(legendX, rowY - 2);
        ctx.lineTo(legendX + 11, rowY - 2);
        ctx.stroke();
        ctx.setLineDash([]);
      }
      else
      {
        ctx.fillStyle = entry.color;
        ctx.fillRect(legendX, rowY - 8, 11, 11);
      }

      ctx.fillStyle = secondaryColor;
      ctx.textAlign = "left";
      ctx.textBaseline = "middle";
      ctx.fillText(entry.label, legendX + 15, rowY - 2);
      legendX += widths[index];
    });
  });

  return rows.length * 15 + 6;
}

// The x-axis ticks of the graph: the ladder step whose ticks stay at least
// 80 px apart, both ladders aligned to local midnight (the sub-day ladder
// steps on from that midnight, so a midnight tick — the one labelled with
// the day — always exists on the axis; epoch-aligned ticks would land an
// hour off local midnight and never label a day).
function tariffTickList(t0, t1, step)
{
  const ticks = [];

  const cursor = new Date(t0);
  cursor.setHours(0, 0, 0, 0);

  if (step >= 86400e3)
  {
    while (cursor.getTime() <= t1)
    {
      if (cursor.getTime() >= t0)
      {
        ticks.push(cursor.getTime());
      }

      cursor.setDate(cursor.getDate() + Math.round(step / 86400e3));
    }
  }
  else
  {
    while (cursor.getTime() < t0)
    {
      cursor.setTime(cursor.getTime() + step);
    }

    while (cursor.getTime() <= t1)
    {
      ticks.push(cursor.getTime());
      cursor.setTime(cursor.getTime() + step);
    }
  }

  return ticks;
}

// One x-axis tick label: the local "DD-MM" day for the day-scale ticks and
// for a sub-day tick landing on local midnight, the local "HH:MM" clock
// time otherwise (a tick that is not midnight keeps its clock time — an
// earlier "&&" here sent every on-the-hour tick to the day branch and
// printed the same day twice per day-scale tick step).
function tariffTickLabel(ms, step)
{
  const date = new Date(ms);
  const pad = (value) => String(value).padStart(2, "0");

  if ((step < 86400e3) && ((date.getHours() !== 0) || (date.getMinutes() !== 0)))
  {
    return pad(date.getHours()) + ":" + pad(date.getMinutes());
  }

  return pad(date.getDate()) + "-" + pad(date.getMonth() + 1);
}

// Draws the graph presentation: the import (red), export (green, dashed so
// an identical import price stays visible) and gas (blue) prices of every
// cached interval as step lines on a scaled time axis, with the fixed
// manual prices of the config frame as lighter reference lines (the fixed
// export pair rides dashed like the dynamic export line, see
// TARIFF_GRAPH_COLORS). The y axis scales over every
// plotted value — dynamic and fixed alike, zero included — on the price
// ladder; the x axis carries the schedule's own span with clock ticks.
// Null prices break their line, gaps stay gaps.
function drawTariffsGraph()
{
  const canvas = el.tariffsGraphCanvas;

  if (canvas === null)
  {
    return;
  }

  //-- A redraw invalidates the hover geometry and the tooltip card riding
  // on it (the cursor may sit on another price after the rescale).
  tariffsView.layout = null;

  if (tariffsView.tip !== null)
  {
    tariffsView.tip.hidden = true;
  }

  const wrap = canvas.parentElement;
  const cssWidth = Math.max(320, wrap.clientWidth - 16);
  const ctx = canvas.getContext("2d");

  const records = tariffIntervalsWithTimes(tariffsView.intervals)
                    .filter((record) => Number.isFinite(record.startMs) && Number.isFinite(record.endMs));

  //-- Once the dynamic schedule is over (the present at or past the newest
  // stored end) the graph rides the fixed manual prices alone: the expired
  // dynamic step lines are left out and the y scale and the legend follow
  // (the user ruling of 10-12-2026).
  const lastEnd = tariffsLastEnd(tariffsView.intervals);
  const fixedOnly = (tariffsView.intervals.length > 0) &&
                    (!Number.isFinite(lastEnd.lastEndMs) || (Date.now() >= lastEnd.lastEndMs));

  //-- The export line is dashed: a supplier may publish one price for both
  // directions (import == export on every interval), and a solid green line
  // drawn over the solid red one would hide the import line completely —
  // with the dashes the red stays visible underneath the green.
  const dynamicEntries = [
    {color: TARIFF_GRAPH_COLORS.import, label: "Import", pick: (record) => record.import, dash: false},
    {color: TARIFF_GRAPH_COLORS.export, label: "Export", pick: (record) => record.export, dash: true},
    {color: TARIFF_GRAPH_COLORS.gas, label: "Gas", pick: (record) => record.gas, dash: false},
  ];

  const fixedEntries = tariffFixedPrices();

  //-- The legend entries: a dynamic series only when its price appears at
  // least once, every fixed price that arrived with the config frame.
  const legendEntries = [];

  if (!fixedOnly)
  {
    dynamicEntries.forEach((entry) =>
    {
      if (records.some((record) => Number.isFinite(entry.pick(record))))
      {
        legendEntries.push({color: entry.color, label: entry.label, dash: entry.dash});
      }
    });
  }

  fixedEntries.forEach((entry) =>
  {
    if (entry.value !== null)
    {
      legendEntries.push({color: entry.color, label: entry.label, dash: entry.dash});
    }
  });

  const plotLeft = GRAPH_LAYOUT.marginLeft;
  const plotWidth = Math.max(10, cssWidth - plotLeft - GRAPH_LAYOUT.marginRight);

  //-- The legend is measured before the canvas is sized: its packed rows
  // decide the canvas height, the panel and the label band keep their
  // fixed reserves (the legend may wrap to more rows on a narrow screen).
  ctx.font = "10px " + cssVar("--font", "sans-serif");

  const legendWidths = legendEntries.map((entry) => 11 + 4 + ctx.measureText(entry.label).width + 16);
  let legendRows = 1;
  let rowWidth = 0;

  legendWidths.forEach((width) =>
  {
    if ((rowWidth + width > plotWidth) && (rowWidth > 0))
    {
      legendRows++;
      rowWidth = 0;
    }

    rowWidth += width;
  });

  const legendHeight = legendRows * 15 + 6;
  const panelHeight = 280;
  const labelsHeight = 38;
  const bottomPad = 8;
  const cssHeight = legendHeight + panelHeight + labelsHeight + bottomPad;
  const dpr = window.devicePixelRatio || 1;

  canvas.width = Math.round(cssWidth * dpr);
  canvas.height = Math.round(cssHeight * dpr);
  canvas.style.width = cssWidth + "px";
  canvas.style.height = cssHeight + "px";
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, cssWidth, cssHeight);

  if (records.length === 0)
  {
    return;
  }

  const panel = {y: legendHeight + 4, height: panelHeight};

  let t0 = records[0].startMs;
  let t1 = records[0].endMs;

  records.forEach((record) =>
  {
    t0 = Math.min(t0, record.startMs);
    t1 = Math.max(t1, record.endMs);
  });

  if (!(t1 > t0))
  {
    return;
  }

  //-- The y scale spans every plotted value — the three dynamic series and
  // the fixed prices alike — with zero always inside, so a negative price
  // hangs below the baseline like anywhere else in the SPA.
  let lo = 0;
  let hi = 0;

  if (!fixedOnly)
  {
    dynamicEntries.forEach((entry) =>
    {
      records.forEach((record) =>
      {
        const value = entry.pick(record);

        if (Number.isFinite(value))
        {
          lo = Math.min(lo, value);
          hi = Math.max(hi, value);
        }
      });
    });
  }

  fixedEntries.forEach((entry) =>
  {
    if (entry.value !== null)
    {
      lo = Math.min(lo, entry.value);
      hi = Math.max(hi, entry.value);
    }
  });

  if (hi === lo)
  {
    hi = lo + 1;
  }

  let step = TARIFF_PRICE_STEPS[TARIFF_PRICE_STEPS.length - 1];

  for (const candidate of TARIFF_PRICE_STEPS)
  {
    if ((hi - lo) <= candidate * 8)
    {
      step = candidate;
      break;
    }
  }

  const scaleTop = (hi > 0) ? Math.ceil(hi / step) * step : 0;
  const scaleBottom = (lo < 0) ? -Math.ceil(-lo / step) * step : 0;
  const range = (scaleTop - scaleBottom) || step;
  const decimals = (step >= 0.1) ? 1 : 2;

  function yOf(value)
  {
    return panel.y + ((scaleTop - value) / range) * panel.height;
  }

  function xOf(timeMs)
  {
    return plotLeft + ((timeMs - t0) / (t1 - t0)) * plotWidth;
  }

  //-- The drawing geometry of this frame for the hover tooltip: the time
  // span, the plot box, the canvas size and the plottable records plus the
  // fixed entries (the tooltip maps the cursor back to a time through it).
  tariffsView.layout = {t0: t0, t1: t1, plotLeft: plotLeft, plotWidth: plotWidth,
                        panelY: panel.y, panelHeight: panel.height,
                        cssWidth: cssWidth, cssHeight: cssHeight,
                        records: records, fixed: fixedEntries, fixedOnly: fixedOnly};

  const gridColor = cssVar("--separator", "rgba(60, 60, 67, 0.12)");
  const axisColor = cssVar("--hairline", "rgba(60, 60, 67, 0.29)");
  const secondaryColor = cssVar("--secondary", "#6e6e73");

  //-- Horizontal grid lines with their price labels left of the axis, above
  // and below the zero line (a negative price is a real value here, so the
  // lower labels carry their own minus sign).
  ctx.font = "9px " + cssVar("--mono", "monospace");
  ctx.lineWidth = 0.5;
  ctx.textAlign = "right";
  ctx.textBaseline = "middle";

  for (let value = step; value <= scaleTop + (step / 100); value += step)
  {
    const y = yOf(value);
    ctx.strokeStyle = gridColor;
    ctx.beginPath();
    ctx.moveTo(plotLeft, y);
    ctx.lineTo(plotLeft + plotWidth, y);
    ctx.stroke();
    ctx.fillStyle = secondaryColor;
    ctx.fillText(value.toFixed(decimals), plotLeft - 4, y);
  }

  for (let value = -step; value >= scaleBottom - (step / 100); value -= step)
  {
    const y = yOf(value);
    ctx.strokeStyle = gridColor;
    ctx.beginPath();
    ctx.moveTo(plotLeft, y);
    ctx.lineTo(plotLeft + plotWidth, y);
    ctx.stroke();
    ctx.fillStyle = secondaryColor;
    ctx.fillText(value.toFixed(decimals), plotLeft - 4, y);
  }

  //-- Vertical grid lines and clock labels of the x axis: the ticks of the
  // chosen ladder step, a label skipped when it would clip the canvas edge.
  let tickStep = TARIFF_TICK_STEPS_MS[TARIFF_TICK_STEPS_MS.length - 1];

  for (const candidate of TARIFF_TICK_STEPS_MS)
  {
    if ((plotWidth / ((t1 - t0) / candidate)) >= 80)
    {
      tickStep = candidate;
      break;
    }
  }

  ctx.lineWidth = 0.5;

  tariffTickList(t0, t1, tickStep).forEach((tick) =>
  {
    const x = xOf(tick);
    ctx.strokeStyle = gridColor;
    ctx.beginPath();
    ctx.moveTo(x, panel.y);
    ctx.lineTo(x, panel.y + panel.height);
    ctx.stroke();

    const label = tariffTickLabel(tick, tickStep);
    ctx.font = graphAxisLabelFont();
    ctx.fillStyle = secondaryColor;
    ctx.textAlign = "center";
    ctx.textBaseline = "middle";

    const labelWidth = ctx.measureText(label).width;

    if ((x - labelWidth / 2 >= 0) && (x + labelWidth / 2 <= cssWidth))
    {
      ctx.fillText(label, x, panel.y + panel.height + 12);
    }
  });

  //-- Zero line, plot bottom and left axis (the same furniture as the
  // period graphs) and the currency above the axis.
  ctx.strokeStyle = axisColor;
  ctx.lineWidth = 1;
  ctx.beginPath();
  ctx.moveTo(plotLeft, yOf(0));
  ctx.lineTo(plotLeft + plotWidth, yOf(0));
  ctx.moveTo(plotLeft, panel.y + panel.height);
  ctx.lineTo(plotLeft + plotWidth, panel.y + panel.height);
  ctx.moveTo(plotLeft, panel.y);
  ctx.lineTo(plotLeft, panel.y + panel.height);
  ctx.stroke();

  ctx.fillStyle = secondaryColor;
  ctx.textAlign = "left";
  ctx.textBaseline = "top";
  ctx.fillText(tariffsView.currency, 6, panel.y - 2);

  //-- The fixed manual prices as lighter reference lines across the whole
  // plot, then the dynamic step lines on top of them. The fixed export pair
  // rides dashed for the same reason the dynamic export line does: where the
  // config carries one price for both directions, a solid export shade drawn
  // over the solid import shade would hide the import line completely.
  fixedEntries.forEach((entry) =>
  {
    if (entry.value === null)
    {
      return;
    }

    ctx.setLineDash(entry.dash ? [6, 4] : []);
    ctx.strokeStyle = entry.color;
    ctx.lineWidth = 1.5;
    ctx.beginPath();
    ctx.moveTo(plotLeft, yOf(entry.value));
    ctx.lineTo(plotLeft + plotWidth, yOf(entry.value));
    ctx.stroke();
  });

  ctx.setLineDash([]);

  if (!fixedOnly)
  {
    dynamicEntries.forEach((entry) =>
    {
      ctx.setLineDash(entry.dash ? [6, 4] : []);
      drawTariffStepLine(ctx, tariffSeriesPoints(records, entry.pick), xOf, yOf, entry.color);
    });
  }

  ctx.setLineDash([]);

  //-- The light vertical line at the present moment: it marks where "now"
  // sits on the time axis, straight across the tariff lines of the interval
  // that covers the present (the user ruling of 08-12-2026). It is drawn
  // over the series and only shows when the present falls inside the
  // plotted span; a light system-gray shade stays visible in both themes.
  const nowMs = Date.now();

  if ((nowMs >= t0) && (nowMs <= t1))
  {
    const nowX = xOf(nowMs);
    ctx.strokeStyle = "rgba(142, 142, 147, 0.6)";
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(nowX, panel.y);
    ctx.lineTo(nowX, panel.y + panel.height);
    ctx.stroke();
  }

  //-- The legend last, above the panel (it was measured for the canvas
  // height before the sizing above).
  drawTariffLegend(ctx, legendEntries, plotLeft, plotWidth, panel.y - 10);
}

// The hover tooltip of the tariffs graph: one card for the interval the
// cursor sits on — the dynamic period on top, the three dynamic prices
// below and the fixed reference prices last, every amount riding its own
// line colour (swatch and value; the card keeps a dark ground so the light
// fixed shades stay readable in both themes). A price the schedule or the
// settings do not carry shows a dash like the table. Where the schedule
// carries a hole (two published blocks with a gap between them) the step
// line still ramps across the hole, so the card falls back to the nearest
// interval instead of vanishing there. The card follows the cursor and
// flips back from the wrap's right and bottom edges.
function updateTariffsTooltip(hoverX, hoverY)
{
  const canvas = el.tariffsGraphCanvas;

  if (canvas === null)
  {
    return;
  }

  if (tariffsView.tip === null)
  {
    tariffsView.tip = document.createElement("div");
    tariffsView.tip.className = "tariffsTooltip";
    tariffsView.tip.hidden = true;
    canvas.parentElement.appendChild(tariffsView.tip);
  }

  const tip = tariffsView.tip;
  const layout = tariffsView.layout;

  if ((layout === null) || (layout.records.length === 0) ||
      (hoverX < layout.plotLeft) || (hoverX > layout.plotLeft + layout.plotWidth) ||
      (hoverY < layout.panelY) || (hoverY > layout.panelY + layout.panelHeight))
  {
    tip.hidden = true;
    return;
  }

  const timeMs = layout.t0 +
                 ((hoverX - layout.plotLeft) / layout.plotWidth) * (layout.t1 - layout.t0);
  const covered = layout.records.find((entry) => (entry.startMs <= timeMs) && (timeMs < entry.endMs));

  //-- The covering interval wins; where the schedule carries a hole the
  // step line still ramps across it, so the nearest interval answers and
  // the card keeps riding the ramp the cursor sits on.
  let record = covered;

  if (record === undefined)
  {
    let bestDistance = Infinity;

    layout.records.forEach((entry) =>
    {
      const distance = (timeMs < entry.startMs) ? (entry.startMs - timeMs) : (timeMs - entry.endMs);

      if (distance < bestDistance)
      {
        bestDistance = distance;
        record = entry;
      }
    });
  }

  if (record === undefined)
  {
    tip.hidden = true;
    return;
  }

  tip.textContent = "";

  //-- The period header and the three dynamic prices describe the schedule's
  // interval; once the schedule is over the graph rides the fixed prices
  // alone, so the card carries only those (the user ruling of 10-12-2026).
  const rows = [];

  if (!layout.fixedOnly)
  {
    const period = document.createElement("div");
    period.className = "tipPeriod";
    period.textContent = formatTariffDateTime(record.startMs) + " – " +
                        formatTariffDateTime(record.endMs);
    tip.appendChild(period);

    rows.push(
      {color: TARIFF_GRAPH_COLORS.import, name: "Import",
       value: graphCellNumber(record.import, 4) + " " + tariffsView.currency + "/kWh"},
      {color: TARIFF_GRAPH_COLORS.export, name: "Export",
       value: graphCellNumber(record.export, 4) + " " + tariffsView.currency + "/kWh"},
      {color: TARIFF_GRAPH_COLORS.gas, name: "Gas",
       value: graphCellNumber(record.gas, 4) + " " + tariffsView.currency + "/m³"},
    );
  }

  layout.fixed.forEach((entry) =>
  {
    if (entry.value !== null)
    {
      rows.push({color: entry.color, name: entry.label,
                 value: graphCellNumber(entry.value, 4) + " " + tariffsView.currency + entry.unit});
    }
  });

  rows.forEach((row) =>
  {
    const line = document.createElement("div");
    line.className = "tipRow";

    const swatch = document.createElement("span");
    swatch.className = "tipSwatch";
    swatch.style.background = row.color;

    const name = document.createElement("span");
    name.className = "tipName";
    name.textContent = row.name;

    const value = document.createElement("span");
    value.className = "tipValue";
    value.style.color = row.color;
    value.textContent = row.value;

    line.appendChild(swatch);
    line.appendChild(name);
    line.appendChild(value);
    tip.appendChild(line);
  });

  tip.hidden = false;

  const tipWidth = tip.offsetWidth;
  const tipHeight = tip.offsetHeight;
  let left = hoverX + 14;
  let top = hoverY + 14;

  if ((left + tipWidth) > layout.cssWidth)
  {
    left = hoverX - 14 - tipWidth;
  }

  if ((top + tipHeight) > layout.cssHeight)
  {
    top = hoverY - 14 - tipHeight;
  }

  tip.style.left = (canvas.offsetLeft + Math.max(0, left)) + "px";
  tip.style.top = (canvas.offsetTop + Math.max(0, top)) + "px";
}

//-- --------------------------------------------------------------------------
//-- View switching and boot
//-- --------------------------------------------------------------------------

// Builds the segmented control from the VIEWS registry for the active bar:
// the logger bar shows the logger views and ends with [System], the system
// bar shows the system views (Settings, Show RingFile, Events, Edit, Tariffs, API) and
// ends with [Back]. Every button carries the same .tab pill styling, so the
// look and feel of the bar stays as it was and every future feature button
// gets the styling and click wiring for free.
function buildTabBar()
{
  // The macOS-style bar caption names the active bar left of the pills:
  // "Logger:" before the feature buttons and "System:" before the settings
  // buttons (the span in the .tabRow of index.html).
  el.tabBarCaption.textContent = (state.bar === "logger") ? "Logger:" : "System:";

  el.tabBar.textContent = "";
  Object.keys(tabButtons).forEach((id) =>
  {
    delete tabButtons[id];
  });

  VIEWS.filter((view) => view.group === state.bar).forEach((view) =>
  {
    const button = document.createElement("button");
    button.type = "button";
    button.className = "tab";
    button.textContent = view.label;
    button.setAttribute("role", "tab");
    button.addEventListener("click", () => showScreen(view.id));
    el.tabBar.appendChild(button);
    tabButtons[view.id] = button;
  });

  //-- The [Sync] and [Restart] buttons ride the system bar ([Sync] between
  // the last view and [Restart], [Restart] just before [Back]): [Sync] walks
  // the three ring files one by one behind a popup per file (see
  // startSyncFlow), [Restart] synchronises the ring files and then asks for
  // the reboot confirmation in the popup (see startRestartFlow). They are
  // actions, not views, so they carry no tab role and never join the tab map.
  if (state.bar === "system")
  {
    const syncButton = document.createElement("button");
    syncButton.type = "button";
    syncButton.className = "tab";
    syncButton.textContent = "Sync";
    syncButton.addEventListener("click", startSyncFlow);
    el.tabBar.appendChild(syncButton);

    const restartButton = document.createElement("button");
    restartButton.type = "button";
    restartButton.className = "tab";
    restartButton.textContent = "Restart";
    restartButton.addEventListener("click", startRestartFlow);
    el.tabBar.appendChild(restartButton);
  }

  // The bar switch sits at the right end of every bar: [System] opens the
  // system bar, [Back] returns to the logger screen last shown.
  const switchButton = document.createElement("button");
  switchButton.type = "button";
  switchButton.className = "tab";
  switchButton.textContent = (state.bar === "logger") ? "System" : "Back";
  switchButton.setAttribute("role", "tab");
  switchButton.addEventListener("click", () => switchBar());
  el.tabBar.appendChild(switchButton);

  markActiveTab();
}

// Marks the button of the shown view as the active tab; only the buttons of
// the active bar live in the bar, so the map is walked.
function markActiveTab()
{
  Object.keys(tabButtons).forEach((id) =>
  {
    tabButtons[id].classList.toggle("active", id === state.screen);
    tabButtons[id].setAttribute("aria-selected", String(id === state.screen));
  });
}

// Swaps the two bars: [System] switches to the system bar and opens its
// first view, [Back] switches back to the logger bar and restores the
// logger screen last shown before the system bar opened.
function switchBar()
{
  if (state.bar === "logger")
  {
    const firstSystemView = VIEWS.find((view) => view.group === "system");

    state.bar = "system";
    buildTabBar();
    showScreen(firstSystemView.id);
    return;
  }

  state.bar = "logger";
  buildTabBar();
  showScreen(state.lastLoggerView);
}

function showScreen(name)
{
  const view = viewById(name);

  if (view === undefined)
  {
    return;
  }

  state.screen = view.id;

  // The Back button restores this screen once the system bar opened.
  if (view.group === "logger")
  {
    state.lastLoggerView = view.id;
  }

  VIEWS.forEach((entry) =>
  {
    el[entry.section].hidden = (entry.id !== view.id);
  });

  markActiveTab();

  if (view.command !== null)
  {
    wsSend(viewCommand(view));
  }

  // Views backed by a plain HTTP source (the API view fetches its endpoint
  // index) reload through their refresh hook instead of a WebSocket command.
  if (typeof view.refresh === "function")
  {
    view.refresh();
  }

  // The popup covers the transition while the view's request is in flight
  // (the HTTP-refresh views set their own state line to the same message).
  // The Edit view loads its ring on demand ([Load] only), so it never blocks
  // the screen.
  if ((view.command !== null) || (typeof view.refresh === "function"))
  {
    showScreenLoading("Loading " + view.label + " from the logger...");
  }
  else
  {
    hideWaitingOverlay();
  }

  reportActiveScreen();
  updatePowerPolling();
  updateActualGraphPolling();
}

//-- The app header is sticky at the top of the page and wraps to more rows
// on narrow screens: its measured height rides the --appHeaderHeight
// variable so the Tariffs sticky head pins right below it (see the
// #viewTariffs.isTableMode .tariffsHead rule in style.css).
function syncAppHeaderHeight()
{
  const header = document.querySelector("header");

  if (header !== null)
  {
    document.documentElement.style.setProperty("--appHeaderHeight", header.offsetHeight + "px");
  }
}

function boot()
{
  bindElements();
  buildTabBar();
  syncAppHeaderHeight();

  // The page opens with the waiting popup visible ("Waiting for data...")
  // until the first frame lands; the screen's own "Loading data..." popup
  // then takes over from boot's showScreen("power") below.
  showScreenLoading("Loading the Phase Load view from the logger...");

  el.settingsForm.addEventListener("submit", saveSettings);

  // The device never sends the stored MQTT password: the save only carries
  // the mqttPassword field once the operator has typed into this field
  // (state.mqttPasswordChanged), so an untouched field keeps the password.
  el.inpMqttPassword.addEventListener("input", () =>
  {
    state.mqttPasswordChanged = true;
  });

  el.srcToggle.addEventListener("change", updateSourceLabels);
  el.rxPolarityToggle.addEventListener("change", updatePolarityLabels);
  el.inpDynamicTariffs.addEventListener("change", updateDynamicTariffsLabels);
  el.txPolarityToggle.addEventListener("change", updateTxPolarityLabels);
  el.displayBoardToggle.addEventListener("change", updateBoardModeLabels);
  el.displayRotationToggle.addEventListener("change", updateRotationLabels);
  rfsSyncFields().forEach((entry) =>
  {
    entry.input.addEventListener("input", updateRfsWearEstimate);
  });

  // The settings section picker: one radio button per group shows only the
  // fields of that group; the Save button below the groups stays visible on
  // every section. The contract panel loads its document when it opens.
  document.querySelectorAll('input[name="settingsSection"]').forEach((radio) =>
  {
    radio.addEventListener("change", () =>
    {
      showSettingsGroup(radio.value);

      if (radio.value === "contract")
      {
        contractUpdateBasicVisibility();
        loadContract();
      }
      else if (radio.value === "tariffs")
      {
        //-- The Tariffs group opens with the installed-contract notice
        //-- (issue #6); a silent fetch keeps the group instant.
        refreshTariffContractNotice();
      }
    });
  });

  // The basic setup shows the rate fields that belong to the chosen plan
  // modes only.
  el.contractImportMode.addEventListener("change", contractUpdateBasicVisibility);
  el.contractExportMode.addEventListener("change", contractUpdateBasicVisibility);
  el.contractGasMode.addEventListener("change", contractUpdateBasicVisibility);

  // The contract panel's own buttons (all type="button": the settings Save
  // below never fires for them). The contract Save rides the settings Save
  // of the Contract group (contractSaveFromSettings in saveSettings).
  el.contractBuild.addEventListener("click", contractBuild);
  el.contractValidate.addEventListener("click", contractValidate);
  el.contractDownload.addEventListener("click", contractDownload);
  el.contractSeed.addEventListener("click", contractSeed);

  // The contract help popup: [Help] opens it, the language radios reload
  // the document in the chosen language, [Close], the dim overlay and the
  // Escape key close it (the Escape handling lives with the restart
  // popup's below).
  el.contractHelp.addEventListener("click", contractHelpOpen);

  el.contractHelpClose.addEventListener("click", closeContractHelpModal);

  el.contractHelpModal.addEventListener("click", (event) =>
  {
    if (event.target === el.contractHelpModal)
    {
      closeContractHelpModal();
    }
  });

  el.contractHelpModal.querySelectorAll("input[name='contractHelpLang']").forEach((radio) =>
  {
    radio.addEventListener("change", contractHelpLoad);
  });

  // Show starts the live follow of every newly accepted telegram (the
  // button becomes Pause); Pause freezes the shown telegram again.
  el.showTelegram.addEventListener("click", () =>
  {
    state.followLatest = !state.followLatest;

    if (state.followLatest && (state.latestSeq !== null))
    {
      selectTelegram(state.latestSeq);
    }

    el.showTelegram.textContent = state.followLatest ? "Pause" : "Show";
  });

  el.selCountry.addEventListener("change", () =>
  {
    fillProfiles(el.selCountry.value, null);
  });

  // The ring records follow the latest telegram and the view does not poll:
  // this button re-requests the newest frame of the selected ring on demand,
  // and picking another radio button fetches that ring immediately.
  el.refreshRingFile.addEventListener("click", () =>
  {
    sendRingFile();
  });

  document.querySelectorAll('input[name="ringFileChoice"]').forEach((radio) =>
  {
    radio.addEventListener("change", () =>
    {
      sendRingFile();
    });
  });

  // The Events view reads the persistent log on demand and whenever it opens.
  el.refreshEvents.addEventListener("click", () =>
  {
    refreshEventsView();
  });

  // The Edit view never reads a ring on its own: the radio group only names
  // the ring (kept drafts stay untouched) and [Load] fetches the snapshot.
  // [Cancel] discards the shown ring's pending edits, [Save] posts the whole
  // candidate as one transaction.
  el.ringEditLoad.addEventListener("click", () =>
  {
    ringEditLoad();
  });

  el.ringEditCancel.addEventListener("click", () =>
  {
    ringEditCancel();
  });

  el.ringEditSave.addEventListener("click", () =>
  {
    ringEditSave();
  });

  // The toolbar twin of the Save button below the table: same handler, so
  // the operator can reach [Save] / [Are you sure?] without scrolling.
  el.ringEditSaveTop.addEventListener("click", () =>
  {
    ringEditSave();
  });

  el.ringEditFillGaps.addEventListener("click", () =>
  {
    ringEditFillGaps();
  });

  // [Add Tariffs] fills the three period amounts of every record that
  // stores none from the fixed tariff prices in Settings (see
  // ringEditPlanTariffFills): the amounts enter as pending edits.
  el.ringEditAddTariffs.addEventListener("click", () =>
  {
    ringEditAddTariffs();
  });

  document.querySelectorAll('input[name="ringEditChoice"]').forEach((radio) =>
  {
    radio.addEventListener("change", () =>
    {
      ringEditChoiceChanged();
    });
  });

  // The period records follow the ring: the period views do not poll, these
  // buttons re-request the usage series on demand (switching to a view
  // requests it as well, like every other view command). The presentation
  // radio group switches the same cached frame between canvas and table, so
  // it only redraws without asking the device again.
  Object.keys(PERIOD_GRAPHS).forEach((viewId) =>
  {
    el["refresh" + viewId.charAt(0).toUpperCase() + viewId.slice(1)]
      .addEventListener("click", () =>
      {
        wsSend("cmd=graph&ring=" + PERIOD_GRAPHS[viewId].ring);
      });

    document.querySelectorAll('input[name="' + viewId + 'Mode"]').forEach((radio) =>
    {
      radio.addEventListener("change", () =>
      {
        // The radio values are the modes themselves: graph, table and
        // (months view only) costs; anything unexpected falls back to the
        // canvas.
        periodGraphs[viewId].mode = (radio.value === "table") ? "table"
                                        : ((radio.value === "costs") ? "costs" : "graph");
        showPeriodGraphView(viewId);
      });
    });
  });

  // The Actual Graph polls while it is open; this button re-requests the
  // rolling per-phase table right away, and the six phase checkboxes
  // restyle the stacked series (and the scale) without a device round trip.
  el.refreshActualGraph.addEventListener("click", () =>
  {
    wsSend("cmd=actualgraph");
  });

  el.actualGraphChecks.addEventListener("change", () =>
  {
    drawActualGraph();
  });

  // The status report is read on demand (and when the view opens): this
  // button re-reads /api/v3/status and /api/v3/device right away.
  el.refreshStatus.addEventListener("click", () =>
  {
    refreshStatusView();
  });

  // The tariff schedule is read on demand (and when the view opens): tariff
  // batches arrive at their own pace, so the view does not poll and this
  // button re-reads the schedule from /api/v3/tariffs right away.
  el.refreshTariffs.addEventListener("click", () =>
  {
    refreshTariffs();
  });

  // The tariff presentation radio group switches the same cached schedule
  // between the table rows and the graph canvas, so it only redraws without
  // asking the device again (like the period graphs' presentation group).
  document.querySelectorAll('input[name="tariffsMode"]').forEach((radio) =>
  {
    radio.addEventListener("change", () =>
    {
      tariffsView.mode = (radio.value === "graph") ? "graph" : "table";
      showTariffsView();
    });
  });

  // Take over control again after another browser page evicted this page:
  // a reload claims control with the first frame of the fresh WebSocket
  // session.
  el.takeoverTakeBack.addEventListener("click", () =>
  {
    location.reload();
  });

  // The restart popup: [Are you sure] sends the reboot command (the device
  // synchronises the rings once more and restarts); [Cancel], the dim overlay
  // and the Escape key close the popup without restarting.
  el.restartConfirm.addEventListener("click", () =>
  {
    if (!state.wsReady)
    {
      el.statusStrip.textContent = "Not connected to the logger — the restart was not sent.";
      return;
    }

    state.restartSent = true;
    el.restartConfirm.disabled = true;
    el.restartMessage.textContent = "Restarting the device ...";
    wsSend("cmd=restart");
  });

  el.restartModal.addEventListener("click", (event) =>
  {
    if (event.target === el.restartModal)
    {
      closeRestartModal();
    }
  });

  document.addEventListener("keydown", (event) =>
  {
    if ((event.key === "Escape") && (el.restartModal.hidden === false))
    {
      closeRestartModal();
    }

    if ((event.key === "Escape") && (el.contractHelpModal.hidden === false))
    {
      closeContractHelpModal();
    }
  });

  // The bar history is drawn to the container width: redraw on resize while
  // the realtime view is open (before the first frame there is no scale to
  // draw with, so the last known one is guarded inside).
  window.addEventListener("resize", () =>
  {
    syncAppHeaderHeight();

    if (state.screen === "power")
    {
      drawPowerSpark(lastPowerScale);
    }

    if (state.screen in periodGraphs)
    {
      drawPeriodGraph(state.screen);
    }

    if ((state.screen === "tariffs") && (tariffsView.mode === "graph"))
    {
      drawTariffsGraph();
    }

    if (state.screen === "actualGraph")
    {
      drawActualGraph();
    }
  });

  // Hovering the history plot pops up the meter time and total watts of
  // the bar under the cursor; leaving the plot hides the popup again.
  el.powerSpark.addEventListener("mousemove", (event) =>
  {
    const rect = el.powerSpark.getBoundingClientRect();
    powerHoverX = event.clientX - rect.left;
    updatePowerTooltip();
  });

  el.powerSpark.addEventListener("mouseleave", () =>
  {
    powerHoverX = null;
    updatePowerTooltip();
  });

  // Hovering a graph pops up its chips for the slot under the cursor (the
  // period graphs separate chips for used, returned and gas, the Actual
  // Graph one per-phase chip); leaving the plot hides them again.
  Object.keys(periodGraphs).forEach((viewId) =>
  {
    const canvas = el[viewId + "Canvas"];

    canvas.addEventListener("mousemove", (event) =>
    {
      const rect = canvas.getBoundingClientRect();
      periodGraphs[viewId].hoverX = event.clientX - rect.left;
      periodGraphs[viewId].hoverY = event.clientY - rect.top;
      updatePeriodGraphTooltip(viewId);
    });

    canvas.addEventListener("mouseleave", () =>
    {
      periodGraphs[viewId].hoverX = null;
      periodGraphs[viewId].hoverY = null;
      updatePeriodGraphTooltip(viewId);
    });
  });

  el.actualGraphCanvas.addEventListener("mousemove", (event) =>
  {
    const rect = el.actualGraphCanvas.getBoundingClientRect();
    actualGraph.hoverX = event.clientX - rect.left;
    actualGraph.hoverY = event.clientY - rect.top;
    updateActualGraphTooltip();
  });

  el.actualGraphCanvas.addEventListener("mouseleave", () =>
  {
    actualGraph.hoverX = null;
    actualGraph.hoverY = null;
    updateActualGraphTooltip();
  });

  // Hovering the tariffs graph pops up the interval card under the cursor
  // (period on top, dynamic prices, fixed prices last); leaving the plot
  // hides the card again.
  el.tariffsGraphCanvas.addEventListener("mousemove", (event) =>
  {
    const rect = el.tariffsGraphCanvas.getBoundingClientRect();
    updateTariffsTooltip(event.clientX - rect.left, event.clientY - rect.top);
  });

  el.tariffsGraphCanvas.addEventListener("mouseleave", () =>
  {
    if (tariffsView.tip !== null)
    {
      tariffsView.tip.hidden = true;
    }
  });

  // [Cancel] retires the restart popup without sending the reboot.
  el.restartCancel.addEventListener("click", closeRestartModal);

  wsConnect();
  // The realtime Phase Load view is the default screen at every start and
  // reload of the page (reset and startup).
  showScreen("power");
}

//-- boot() runs when the DOM is ready. The SPA script is normally parsed at
//-- the end of the body (DOMContentLoaded still pending), but the page also
//-- loads it through the bounded-retry script element in index.html, which can
//-- finish after the DOM is already interactive — so boot immediately in that
//-- case instead of waiting for a DOMContentLoaded event that already fired.
if (document.readyState === "loading")
{
  document.addEventListener("DOMContentLoaded", boot);
}
else
{
  boot();
}
