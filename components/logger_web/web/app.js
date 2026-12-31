// lastDSMRlogger SPA
// Date: 2026-12-24 · Build: 40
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

//-- Native selects remain the form-value source of truth. The custom trigger
//-- and listbox are enhancements; the native control stays in the form but is
//-- removed from the tab order and accessibility tree.
const customSelectComponents = new WeakMap();
let openCustomSelect = null;
let customSelectSequence = 0;
let customSelectEventsBound = false;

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
               "inpSaveCoredump",
               "dynOffLabel", "dynOnLabel",
               "saveSettings", "telegramState", "showTelegram",
               "telegramDetail", "recordMeta", "recordNotes", "summaryTable", "rawView", "footerInfo",
               "powerPanel", "powerTelegram", "powerRows",
               "powerScaleLabel", "powerSpark",
               "ringFileState", "refreshRingFile", "ringFileTable", "ringFileKeyHeader",
               "eventsState", "refreshEvents", "eventsTable",
               "ringEditState", "ringEditHint", "ringEditTableWrap", "ringEditTable",
               "ringEditKeyHeader", "ringEditLoad", "ringEditCancel", "ringEditSave",
               "ringEditSaveTop", "ringEditAddTariffs",
               "hoursGraphState", "refreshHoursGraph", "hoursGraphCanvas",
               "hoursGraphCanvasWrap", "hoursGraphTableWrap", "hoursGraphTable",
               "daysGraphState", "refreshDaysGraph", "daysGraphCanvas",
               "daysGraphCanvasWrap", "daysGraphTableWrap", "daysGraphTable",
               "daysGraphCostsWrap", "daysCostsToday", "daysCostsRecent", "daysCostsPrevious",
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
               "contractInstalled", "contractActiveRevision",
               "tariffContractNotice",
               "contractNextChange", "contractRevisionTable", "contractPrices",
               "contractAddFrom", "contractAddCopy", "contractAdd",
               "contractEditor", "contractEditorTitle", "contractEditorBody",
               "contractSaveRevision", "contractCancelRevision",
               "contractValidate", "contractImport", "contractImportFile",
               "contractDownload", "contractMessage",
               "contractReview", "contractReviewText", "contractReviewDownload",
               "contractReviewDismiss", "contractReviewAccept",
               "contractHelp", "contractHelpModal", "contractHelpClose",
               "contractHelpBody", "contractHelpMessage",
               "waitingModal"];

  ids.forEach((id) =>
  {
    el[id] = document.getElementById(id);
  });
}

//-- --------------------------------------------------------------------------
//-- Themed dropdown menus
//-- --------------------------------------------------------------------------

//-- Keeps the native select as the form value and change-event source, while
//-- providing a browser-independent listbox with the SPA's light/dark colors.
function initializeCustomSelects()
{
  document.querySelectorAll("select").forEach((select) =>
  {
    if (select.multiple || customSelectComponents.has(select))
    {
      return;
    }

    customSelectSequence++;
    const id = select.id || ("customSelect" + customSelectSequence);

    if (!select.id)
    {
      select.id = id;
    }

    const component =
    {
      select: select,
      trigger: document.createElement("button"),
      menu: document.createElement("div"),
      value: document.createElement("span"),
      optionElements: [],
      activeIndex: -1
    };

    component.trigger.id = id + "CustomTrigger";
    component.trigger.type = "button";
    component.trigger.className = "customSelectTrigger";
    component.trigger.setAttribute("role", "combobox");
    component.trigger.setAttribute("aria-haspopup", "listbox");
    component.trigger.setAttribute("aria-expanded", "false");
    component.trigger.setAttribute("aria-controls", id + "CustomMenu");
    component.trigger.setAttribute("aria-autocomplete", "none");
    component.value.className = "customSelectValue";
    component.trigger.appendChild(component.value);

    component.menu.id = id + "CustomMenu";
    component.menu.className = "customSelectMenu";
    component.menu.setAttribute("role", "listbox");
    component.menu.setAttribute("aria-labelledby", component.trigger.id);
    component.menu.hidden = true;

    //-- A visible label names the combobox, not the hidden native select.
    const labels = Array.from(select.labels || []);
    const labelIds = [];

    labels.forEach((label, index) =>
    {
      if (!label.id)
      {
        label.id = id + "CustomLabel" + index;
      }

      labelIds.push(label.id);
      label.addEventListener("click", (event) =>
      {
        event.preventDefault();
        component.trigger.focus();
      });
    });

    if (labelIds.length > 0)
    {
      component.trigger.setAttribute("aria-labelledby", labelIds.join(" "));
    }
    else if (select.getAttribute("aria-label"))
    {
      component.trigger.setAttribute("aria-label", select.getAttribute("aria-label"));
    }
    else
    {
      component.trigger.setAttribute("aria-label", "Select an option");
    }

    ["aria-describedby", "aria-required", "aria-invalid"].forEach((attribute) =>
    {
      if (select.hasAttribute(attribute))
      {
        component.trigger.setAttribute(attribute, select.getAttribute(attribute));
      }
    });

    select.classList.add("customSelectNative");
    select.tabIndex = -1;
    select.setAttribute("aria-hidden", "true");
    select.parentNode.insertBefore(component.trigger, select);
    document.body.appendChild(component.menu);
    customSelectComponents.set(select, component);
    refreshCustomSelect(select);

    component.trigger.addEventListener("click", () =>
    {
      if (select.disabled)
      {
        return;
      }

      if (openCustomSelect === component)
      {
        closeCustomSelectMenu(false);
      }
      else
      {
        openCustomSelectMenu(component);
      }
    });

    component.trigger.addEventListener("keydown", (event) =>
    {
      customSelectKeyDown(component, event);
    });

    //-- Keep keyboard focus on the combobox while the pointer uses the menu.
    component.menu.addEventListener("mousedown", (event) =>
    {
      if (event.target.closest && event.target.closest(".customSelectOption"))
      {
        event.preventDefault();
      }
    });

    component.menu.addEventListener("click", (event) =>
    {
      const option = event.target.closest ? event.target.closest(".customSelectOption") : null;

      if (option && component.menu.contains(option))
      {
        chooseCustomSelectOption(component, Number(option.dataset.index));
      }
    });

    select.addEventListener("change", () =>
    {
      if (openCustomSelect === component)
      {
        closeCustomSelectMenu(false);
      }

      refreshCustomSelect(select);
    });
  });

  if (!customSelectEventsBound)
  {
    customSelectEventsBound = true;

    document.addEventListener("click", (event) =>
    {
      if (openCustomSelect === null)
      {
        return;
      }

      const target = event.target;

      if (target.closest && (target.closest(".customSelectTrigger") ||
                             target.closest(".customSelectMenu")))
      {
        return;
      }

      closeCustomSelectMenu(false);
    });

    //-- A fixed menu must not stay behind after the page or viewport moves.
    //-- Scrolling inside the menu itself is allowed.
    document.addEventListener("scroll", (event) =>
    {
      if (openCustomSelect === null)
      {
        return;
      }

      if ((event.target instanceof Node) && openCustomSelect.menu.contains(event.target))
      {
        return;
      }

      closeCustomSelectMenu(false);
    }, true);

    window.addEventListener("resize", closeCustomSelectMenus);
  }
}

function refreshCustomSelect(select)
{
  const component = customSelectComponents.get(select);

  if (!component)
  {
    return;
  }

  const selectedIndex = select.selectedIndex;
  const selectedOption = (selectedIndex >= 0) ? select.options[selectedIndex] : null;
  component.value.textContent = selectedOption ? selectedOption.textContent : "";
  component.trigger.disabled = select.disabled;

  if (select.disabled && (openCustomSelect === component))
  {
    closeCustomSelectMenu(false);
  }

  if (openCustomSelect === component)
  {
    renderCustomSelectOptions(component);
    setCustomSelectActive(component, selectedIndex);
    positionCustomSelectMenu(component);
  }
}

function refreshCustomSelects()
{
  document.querySelectorAll("select.customSelectNative").forEach((select) =>
  {
    refreshCustomSelect(select);
  });
}

function renderCustomSelectOptions(component)
{
  const selectedIndex = component.select.selectedIndex;
  component.menu.textContent = "";
  component.optionElements = [];

  Array.from(component.select.options).forEach((option, index) =>
  {
    const item = document.createElement("div");
    item.id = component.menu.id + "Option" + index;
    item.className = "customSelectOption";
    item.dataset.index = String(index);
    item.setAttribute("role", "option");
    item.setAttribute("aria-selected", String(index === selectedIndex));
    item.setAttribute("aria-disabled", String(option.disabled || option.hidden));
    item.textContent = option.textContent;

    if (index === selectedIndex)
    {
      item.classList.add("selected");
    }

    if (option.disabled || option.hidden)
    {
      item.classList.add("disabled");
    }

    component.menu.appendChild(item);
    component.optionElements.push(item);
  });
}

function setCustomSelectActive(component, index)
{
  const options = component.optionElements;

  if (options.length === 0)
  {
    component.activeIndex = -1;
    component.trigger.removeAttribute("aria-activedescendant");
    return;
  }

  let next = index;

  if ((next < 0) || (next >= options.length) ||
      (options[next].getAttribute("aria-disabled") === "true"))
  {
    next = options.findIndex((item) => item.getAttribute("aria-disabled") !== "true");

    if (next < 0)
    {
      next = 0;
    }
  }

  component.activeIndex = next;
  options.forEach((item, itemIndex) =>
  {
    item.classList.toggle("active", itemIndex === next);
  });

  const active = options[next];
  component.trigger.setAttribute("aria-activedescendant", active.id);

  //-- Scroll only the popup, never the page behind it.
  const top = active.offsetTop;
  const bottom = top + active.offsetHeight;

  if (top < component.menu.scrollTop)
  {
    component.menu.scrollTop = top;
  }
  else if (bottom > component.menu.scrollTop + component.menu.clientHeight)
  {
    component.menu.scrollTop = bottom - component.menu.clientHeight;
  }
}

function moveCustomSelectActive(component, direction)
{
  const options = component.optionElements;

  if (options.length === 0)
  {
    return;
  }

  let next = component.activeIndex;

  for (let count = 0; count < options.length; count++)
  {
    next = (next + direction + options.length) % options.length;

    if (options[next].getAttribute("aria-disabled") !== "true")
    {
      setCustomSelectActive(component, next);
      return;
    }
  }
}

function positionCustomSelectMenu(component)
{
  const margin = 8;
  const gap = 4;
  const rect = component.trigger.getBoundingClientRect();
  const availableWidth = Math.max(1, window.innerWidth - margin * 2);
  const width = Math.min(Math.max(rect.width, 160), availableWidth);
  const left = Math.max(margin, Math.min(rect.left, window.innerWidth - width - margin));

  component.menu.style.width = width + "px";
  component.menu.style.left = left + "px";
  component.menu.style.visibility = "hidden";
  component.menu.hidden = false;

  const maxHeight = Math.max(1, Math.min(320, window.innerHeight - margin * 2));
  component.menu.style.maxHeight = maxHeight + "px";
  const height = Math.min(component.menu.scrollHeight, maxHeight);
  const below = window.innerHeight - rect.bottom - gap - margin;
  const above = rect.top - gap - margin;
  let top = (height <= below || below >= above) ? rect.bottom + gap : rect.top - gap - height;
  top = Math.max(margin, Math.min(top, window.innerHeight - height - margin));

  component.menu.style.top = top + "px";
  component.menu.style.visibility = "visible";
}

function openCustomSelectMenu(component)
{
  if (component.select.disabled || component.select.options.length === 0)
  {
    return;
  }

  closeCustomSelectMenu(false);
  renderCustomSelectOptions(component);
  openCustomSelect = component;
  component.menu.hidden = false;
  component.trigger.setAttribute("aria-expanded", "true");
  component.trigger.focus();
  setCustomSelectActive(component, component.select.selectedIndex);
  positionCustomSelectMenu(component);
}

function closeCustomSelectMenu(restoreFocus)
{
  if (openCustomSelect === null)
  {
    return;
  }

  const component = openCustomSelect;
  openCustomSelect = null;
  component.menu.hidden = true;
  component.menu.style.visibility = "";
  component.trigger.setAttribute("aria-expanded", "false");
  component.trigger.removeAttribute("aria-activedescendant");
  component.optionElements.forEach((item) => item.classList.remove("active"));

  if (restoreFocus)
  {
    component.trigger.focus();
  }
}

function closeCustomSelectMenus()
{
  closeCustomSelectMenu(false);
}

function chooseCustomSelectOption(component, index)
{
  const option = component.select.options[index];

  if (!option || option.disabled)
  {
    return;
  }

  closeCustomSelectMenu(false);
  component.select.selectedIndex = index;
  component.select.dispatchEvent(new Event("change", {bubbles: true}));
  component.trigger.focus();
}

function customSelectKeyDown(component, event)
{
  if (component.select.disabled)
  {
    return;
  }

  const key = event.key;

  if (key === "Tab")
  {
    if (openCustomSelect === component)
    {
      closeCustomSelectMenu(false);
    }

    return;
  }

  if (key === "Escape")
  {
    if (openCustomSelect === component)
    {
      event.preventDefault();
      closeCustomSelectMenu(true);
    }

    return;
  }

  if (key === "ArrowDown" || key === "ArrowUp")
  {
    event.preventDefault();

    if (openCustomSelect !== component)
    {
      openCustomSelectMenu(component);
    }
    else
    {
      moveCustomSelectActive(component, key === "ArrowDown" ? 1 : -1);
    }

    return;
  }

  if ((key === "Home" || key === "End") && (openCustomSelect === component))
  {
    event.preventDefault();
    const options = component.optionElements;
    const index = key === "Home" ? 0 : options.length - 1;
    setCustomSelectActive(component, index);
    return;
  }

  if (key === "Enter" || key === " " || key === "Spacebar")
  {
    event.preventDefault();

    if (openCustomSelect !== component)
    {
      openCustomSelectMenu(component);
    }
    else
    {
      chooseCustomSelectOption(component, component.activeIndex);
    }
  }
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
function hideWaitingOverlay(force)
{
  //-- A running ring-editor Save owns the popup until its response and the
  //-- editor clear have completed. Background power and config frames must
  //-- not dismiss it while the store is still writing the ring.
  if (!force && ringEditor.saving)
  {
    return;
  }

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
    hideWaitingOverlay(true);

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

  refreshCustomSelect(select);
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

  refreshCustomSelect(el.selProfile);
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
  closeCustomSelectMenus();
  document.querySelectorAll(".settingsGroup").forEach((section) =>
  {
    section.hidden = (section.dataset.group !== group);
  });
  //-- The revision editor has its own Save; this one stores no contract.
  el.saveSettings.hidden = (group === "contract");
  refreshCustomSelects();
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
  activeRevisionId: "",
  revisions: [],
  storedIni: "",
  editor: null
};

//-- Fills the message line of the panel (the settings message stays free
//-- for the main Save flow).
function contractMessage(text)
{
  el.contractMessage.textContent = text || "";
}

//-- ---- contract document model (begin) ----
//-- Pure functions on energyContract.ini, without DOM access so the host test
//-- can run them. A document is a list of sections; entries the editor does not
//-- know are kept. A definition that something else also references is copied
//-- before it is changed (copy-on-write), so editing one revision never changes
//-- another.

const CONTRACT_CHANNELS =
[
  {name: "import", key: "importPlan", prefix: "Import", obis: ["1-0:1.8.1", "1-0:1.8.2"]},
  {name: "export", key: "exportPlan", prefix: "Export", obis: ["1-0:2.8.1", "1-0:2.8.2"]},
  {name: "gas", key: "gasPlan", prefix: "Gas", obis: []}
];

function contractParseIni(text)
{
  const sections = [];
  let current = null;

  String(text || "").replace(/^\uFEFF/, "").split("\n").forEach((rawLine) =>
  {
    const line = rawLine.trim();

    if ((line.length === 0) || line.startsWith(";"))
    {
      return;
    }

    if (line.startsWith("[") && line.endsWith("]"))
    {
      current = {name: line.slice(1, -1), entries: []};
      sections.push(current);
      return;
    }

    const equals = line.indexOf("=");

    if ((equals > 0) && (current !== null))
    {
      current.entries.push({key: line.slice(0, equals).trim(),
                            value: line.slice(equals + 1).split(";")[0].trim()});
    }
  });

  return sections;
}

function contractWriteIni(sections)
{
  return sections.map((section) =>
    ["[" + section.name + "]"]
      .concat(section.entries.map((entry) => entry.key + " = " + entry.value))
      .join("\r\n") + "\r\n").join("\r\n");
}

function contractSection(doc, type, id)
{
  const wanted = (id === undefined) ? type : (type + "." + id);

  return doc.find((section) => section.name.toLowerCase() === wanted.toLowerCase()) || null;
}

function contractGet(section, key)
{
  const entry = section
      ? section.entries.find((item) => item.key.toLowerCase() === key.toLowerCase())
      : null;

  return entry ? entry.value : "";
}

//-- Sets a key; an empty value removes it.
function contractSet(section, key, value)
{
  const index = section.entries.findIndex((item) => item.key.toLowerCase() === key.toLowerCase());
  const text = String(value);

  if (text === "")
  {
    if (index >= 0)
    {
      section.entries.splice(index, 1);
    }
  }
  else if (index >= 0)
  {
    section.entries[index].value = text;
  }
  else
  {
    section.entries.push({key: key, value: text});
  }
}

function contractList(section, key)
{
  return contractGet(section, key).split(",").map((item) => item.trim())
      .filter((item) => item.length > 0);
}

function contractIds(doc, type)
{
  const prefix = type.toLowerCase() + ".";

  return doc.filter((section) => section.name.toLowerCase().startsWith(prefix))
      .map((section) => section.name.slice(prefix.length));
}

//-- How many references a definition has.
function contractReferences(doc, type, id)
{
  let count = 0;
  const same = (value) => (value === id) ? 1 : 0;

  doc.forEach((section) =>
  {
    const kind = section.name.split(".")[0].toLowerCase();

    if ((type === "Plan") && (kind === "revision"))
    {
      CONTRACT_CHANNELS.forEach((channel) => count += same(contractGet(section, channel.key)));
    }
    else if ((type === "Charge") && (kind === "revision"))
    {
      contractList(section, "chargeIds").forEach((item) => count += same(item));
    }
    else if ((type === "Register") && (kind === "plan"))
    {
      contractList(section, "registerIds").forEach((item) => count += same(item));
    }
    else if ((type === "Schedule") && (kind === "plan"))
    {
      contractList(section, "scheduleIds").forEach((item) => count += same(item));
    }
    else if ((type === "Rate") && ((kind === "plan") || (kind === "register") ||
                                   (kind === "schedule")))
    {
      count += same(contractGet(section, "rateId"));
    }
  });

  return count;
}

//-- A free id of at most 31 characters.
function contractNewId(doc, type, base)
{
  const stem = base.replace(/_\d+$/, "").slice(0, 26);
  const taken = contractIds(doc, type).map((id) => id.toLowerCase());
  let candidate = stem;
  let number = 2;

  while (taken.includes(candidate.toLowerCase()))
  {
    candidate = stem + "_" + number;
    number++;
  }

  return candidate;
}

function contractAddSection(doc, type, id, pairs)
{
  const section = {name: type + "." + id,
                   entries: pairs.map((pair) => ({key: pair[0], value: String(pair[1])}))};
  doc.push(section);
  return section;
}

//-- The id to change for one referrer: the definition itself when only that
//-- referrer uses it, else a copy under a new id.
function contractOwn(doc, type, id)
{
  if (contractReferences(doc, type, id) <= 1)
  {
    return id;
  }

  const source = contractSection(doc, type, id);
  const copy = contractNewId(doc, type, id);

  contractAddSection(doc, type, copy,
                     source.entries.map((entry) => [entry.key, entry.value]));
  return copy;
}

//-- Removes the released definitions nothing references any more, and then what
//-- only they referenced. Definitions never released stay.
function contractPrune(doc, released)
{
  const queue = released.slice();

  while (queue.length > 0)
  {
    const item = queue.shift();
    const section = contractSection(doc, item[0], item[1]);

    if (!section || (contractReferences(doc, item[0], item[1]) > 0))
    {
      continue;
    }

    doc.splice(doc.indexOf(section), 1);
    contractList(section, "registerIds").forEach((id) => queue.push(["Register", id]));
    contractList(section, "scheduleIds").forEach((id) => queue.push(["Schedule", id]));

    if (contractGet(section, "rateId"))
    {
      queue.push(["Rate", contractGet(section, "rateId")]);
    }
  }
}

//-- One rate as the editor shows it. VAT is added by the engine only for a
//-- retail price with taxTreatment add (also the default) that does not
//-- include VAT already; every other combination is a price as entered.
function contractRateForm(doc, rateId)
{
  const rate = rateId ? contractSection(doc, "Rate", rateId) : null;
  const added = !!rate && (contractGet(rate, "priceBasis").toLowerCase() === "retail") &&
      ((contractGet(rate, "taxTreatment") || "add").toLowerCase() === "add") &&
      !contractList(rate, "includedComponents").map((item) => item.toLowerCase()).includes("vat");

  return {value: rate ? contractGet(rate, "unitRate") : "",
          addVat: added,
          vat: added ? contractGet(rate, "vatPercentOverride") : ""};
}

//-- The register of a plan that reads one OBIS code.
function contractRegisterFor(doc, plan, obis)
{
  return contractList(plan, "registerIds").find(
      (id) => contractGet(contractSection(doc, "Register", id), "registerId") === obis) || "";
}

function contractChannelForm(doc, revision, channel)
{
  const planId = contractGet(revision, channel.key);
  const plan = planId ? contractSection(doc, "Plan", planId) : null;
  const form = {mode: "none", unit: (channel.name === "gas") ? "m3" : "kwh",
                rates: [contractRateForm(doc, ""), contractRateForm(doc, "")]};

  if (plan === null)
  {
    return form;
  }

  const mode = contractGet(plan, "pricingMode").toLowerCase();

  if (channel.name === "gas")
  {
    form.unit = contractGet(plan, "gasBillingUnit").toLowerCase() || "kwh";
  }

  if (mode === "dynamic")
  {
    //-- The contract rate for when the feed has no price (final, VAT included).
    const used = contractGet(plan, "missingPricePolicy").toLowerCase() === "fallback";
    form.mode = "dynamic";
    form.rates[0] = {value: used ? contractGet(plan, "fallbackUnitRate") : "",
                     addVat: false, vat: ""};
  }
  else if (mode === "fixed")
  {
    const rateId = contractGet(plan, "rateId");
    form.mode = "single";
    form.rates[0] = contractRateForm(doc, rateId);
    form.unit = contractGet(contractSection(doc, "Rate", rateId), "rateUnit").toLowerCase() ||
        form.unit;
  }
  else if ((mode === "register") && (channel.name !== "gas"))
  {
    form.mode = "dual";
    channel.obis.forEach((obis, slot) =>
    {
      const registerId = contractRegisterFor(doc, plan, obis);
      const rateId = contractGet(contractSection(doc, "Register", registerId), "rateId");
      form.rates[slot] = contractRateForm(doc, registerId ? rateId : "");
    });
  }
  else
  {
    form.mode = "keep";
  }

  return form;
}

//-- Everything the editor shows of one revision.
function contractRevisionForm(doc, revisionId)
{
  const revision = contractSection(doc, "Revision", revisionId);
  const form = {effectiveFrom: contractGet(revision, "effectiveFrom"),
                defaultVat: contractGet(contractSection(doc, "Contract"), "defaultVatPercent"),
                channels: {}, charges: [], otherCharges: []};

  CONTRACT_CHANNELS.forEach((channel) =>
  {
    form.channels[channel.name] = contractChannelForm(doc, revision, channel);
  });

  contractList(revision, "chargeIds").forEach((id) =>
  {
    const charge = contractSection(doc, "Charge", id);

    if (contractGet(charge, "basis").toLowerCase() !== "recurring")
    {
      form.otherCharges.push(id);
      return;
    }

    const tax = contractGet(charge, "taxTreatment") || "add";

    form.charges.push({id: id, name: contractGet(charge, "chargeName"),
                       category: contractGet(charge, "category") || "variableSupply",
                       amount: contractGet(charge, "amount"),
                       period: contractGet(charge, "period") || "day",
                       tax: tax,
                       vat: (tax === "add") ? contractGet(charge, "vatPercentOverride") : ""});
  });

  return form;
}

function contractApplyRate(rate, after, before)
{
  contractSet(rate, "unitRate", after.value);

  if (before && (before.addVat === after.addVat) && (before.vat === after.vat))
  {
    return;
  }

  if (after.addVat)
  {
    contractSet(rate, "priceBasis", "retail");
    contractSet(rate, "taxTreatment", "add");
    contractSet(rate, "vatPercentOverride", after.vat);
    contractSet(rate, "includedComponents",
                contractList(rate, "includedComponents")
                    .filter((item) => item.toLowerCase() !== "vat").join(","));
  }
  else
  {
    contractSet(rate, "priceBasis", "finalGross");
    contractSet(rate, "taxTreatment", "gross");
    contractSet(rate, "vatPercentOverride", "");
  }
}

function contractNewRate(doc, base, form, unit)
{
  const id = contractNewId(doc, "Rate", base);

  contractApplyRate(contractAddSection(doc, "Rate", id, [["rateUnit", unit]]), form, null);
  return id;
}

function contractNewRegister(doc, base, obis, rateId)
{
  const id = contractNewId(doc, "Register", base);

  contractAddSection(doc, "Register", id, [["registerId", obis], ["rateId", rateId]]);
  return id;
}

//-- A new plan for a channel whose kind of pricing changed.
function contractNewPlan(doc, revision, channel, after)
{
  const oldId = contractGet(revision, channel.key);
  const old = oldId ? contractSection(doc, "Plan", oldId) : null;

  if (after.mode === "none")
  {
    contractSet(revision, channel.key, "");
  }
  else
  {
    const name = channel.prefix + revision.name.slice("Revision.".length);
    const id = contractNewId(doc, "Plan", name);
    const modes = {single: "fixed", dual: "register", dynamic: "dynamic"};
    const plan = contractAddSection(doc, "Plan", id, [["channel", channel.name],
                                                     ["pricingMode", modes[after.mode]]]);
    let unit = "kwh";

    if (channel.name === "gas")
    {
      //-- The gas conversion settings belong to the meter, not to the mode.
      ["gasBillingUnit", "gasVolumeCorrectionFactor", "gasEnergyPerCorrectedM3",
       "gasDayStartHour"].forEach((key) => contractSet(plan, key, contractGet(old, key)));

      if (!old)
      {
        contractSet(plan, "gasBillingUnit", "m3");
      }

      unit = contractGet(plan, "gasBillingUnit") || "kwh";
    }

    if (after.mode === "single")
    {
      contractSet(plan, "rateId", contractNewRate(doc, name, after.rates[0], unit));
    }
    else if (after.mode === "dynamic")
    {
      contractSet(plan, "missingPricePolicy", "fallback");
      contractSet(plan, "fallbackUnitRate", after.rates[0].value);
    }
    else if (after.mode === "dual")
    {
      const registers = [];

      channel.obis.forEach((obis, slot) =>
      {
        if (after.rates[slot].value !== "")
        {
          const base = channel.prefix + "T" + (slot + 1) + revision.name.slice("Revision.".length);
          registers.push(contractNewRegister(doc, base, obis,
              contractNewRate(doc, base, after.rates[slot], unit)));
        }
      });

      contractSet(plan, "registerIds", registers.join(","));
    }

    contractSet(revision, channel.key, id);
  }

  if (old)
  {
    contractPrune(doc, [["Plan", oldId]]);
  }
}

//-- Changes the rates of a channel that keeps its mode, copying what is shared.
function contractApplyRates(doc, revision, channel, after, before)
{
  let planId = contractOwn(doc, "Plan", contractGet(revision, channel.key));
  contractSet(revision, channel.key, planId);
  const plan = contractSection(doc, "Plan", planId);
  const changedSlot = (slot) =>
      JSON.stringify(after.rates[slot]) !== JSON.stringify(before.rates[slot]);

  if (after.mode === "dynamic")
  {
    contractSet(plan, "missingPricePolicy", "fallback");
    contractSet(plan, "fallbackUnitRate", after.rates[0].value);
    return;
  }

  if (after.mode === "single")
  {
    const rateId = contractOwn(doc, "Rate", contractGet(plan, "rateId"));
    contractSet(plan, "rateId", rateId);
    contractApplyRate(contractSection(doc, "Rate", rateId), after.rates[0], before.rates[0]);
    return;
  }

  channel.obis.forEach((obis, slot) =>
  {
    if (!changedSlot(slot))
    {
      return;
    }

    const registers = contractList(plan, "registerIds");
    const oldRegister = contractRegisterFor(doc, plan, obis);
    const base = channel.prefix + "T" + (slot + 1) + revision.name.slice("Revision.".length);

    if (after.rates[slot].value === "")
    {
      contractSet(plan, "registerIds", registers.filter((id) => id !== oldRegister).join(","));
      contractPrune(doc, [["Register", oldRegister]]);
    }
    else if (oldRegister === "")
    {
      const other = contractSection(doc, "Register", registers[0]);
      const otherRate = contractSection(doc, "Rate", contractGet(other, "rateId"));
      const rateId = contractNewRate(doc, base, after.rates[slot],
                                     contractGet(otherRate, "rateUnit") || "kwh");
      registers.push(contractNewRegister(doc, base, obis, rateId));
      contractSet(plan, "registerIds", registers.join(","));
    }
    else
    {
      const registerId = contractOwn(doc, "Register", oldRegister);
      contractSet(plan, "registerIds",
                  registers.map((id) => (id === oldRegister) ? registerId : id).join(","));
      const register = contractSection(doc, "Register", registerId);
      const rateId = contractOwn(doc, "Rate", contractGet(register, "rateId"));
      contractSet(register, "rateId", rateId);
      contractApplyRate(contractSection(doc, "Rate", rateId), after.rates[slot],
                        before.rates[slot]);
    }
  });
}

function contractWriteCharge(section, after, before)
{
  contractSet(section, "chargeName", after.name);
  contractSet(section, "category", after.category);
  contractSet(section, "amount", after.amount);
  contractSet(section, "period", after.period);

  if (!before || (before.tax !== after.tax) || (before.vat !== after.vat))
  {
    contractSet(section, "taxTreatment", after.tax);
    contractSet(section, "vatPercentOverride", (after.tax === "add") ? after.vat : "");
  }
}

function contractApplyCharges(doc, revision, charges, before)
{
  let ids = contractList(revision, "chargeIds");
  const released = [];

  before.forEach((old) =>
  {
    if (!charges.some((charge) => charge.id === old.id))
    {
      ids = ids.filter((id) => id !== old.id);
      released.push(["Charge", old.id]);
    }
  });

  charges.forEach((charge) =>
  {
    const old = before.find((item) => item.id === charge.id);

    if (old === undefined)
    {
      const id = contractNewId(doc, "Charge", "Fixed" + revision.name.slice("Revision.".length));
      contractWriteCharge(contractAddSection(doc, "Charge", id,
          [["channel", "import"], ["basis", "recurring"], ["proration", "calendarDays"]]),
          charge, null);
      ids.push(id);
    }
    else if (JSON.stringify(old) !== JSON.stringify(charge))
    {
      const id = contractOwn(doc, "Charge", charge.id);
      ids = ids.map((item) => (item === charge.id) ? id : item);
      contractWriteCharge(contractSection(doc, "Charge", id), charge, old);
    }
  });

  contractSet(revision, "chargeIds", ids.join(","));
  contractPrune(doc, released);
}

//-- Writes the editor form into the document. Only changed values are written.
function contractApplyForm(doc, revisionId, after)
{
  const before = contractRevisionForm(doc, revisionId);
  const revision = contractSection(doc, "Revision", revisionId);

  if (after.effectiveFrom !== before.effectiveFrom)
  {
    contractSet(revision, "effectiveFrom", after.effectiveFrom);
    contractSet(revision, "effectiveOffsetMinutes", "");
  }

  contractSet(contractSection(doc, "Contract"), "defaultVatPercent", after.defaultVat);

  CONTRACT_CHANNELS.forEach((channel) =>
  {
    const next = after.channels[channel.name];
    const old = before.channels[channel.name];

    if (next.mode !== old.mode)
    {
      contractNewPlan(doc, revision, channel, next);
    }
    else if (((next.mode === "single") || (next.mode === "dual") || (next.mode === "dynamic")) &&
             (JSON.stringify(next.rates) !== JSON.stringify(old.rates)))
    {
      contractApplyRates(doc, revision, channel, next, old);
    }
  });

  if (JSON.stringify(after.charges) !== JSON.stringify(before.charges))
  {
    contractApplyCharges(doc, revision, after.charges, before.charges);
  }
}

//-- What is missing before the form can be written ("" when complete).
function contractFormProblem(form)
{
  const vatKnown = (own) => (own !== "") || (form.defaultVat !== "");

  for (const channel of CONTRACT_CHANNELS)
  {
    const entry = form.channels[channel.name];
    const used = (entry.mode === "single") ? [entry.rates[0]]
                 : (entry.mode === "dual") ? entry.rates.filter((rate) => rate.value !== "") : [];

    if (entry.mode === "none")
    {
      return "Choose a plan for " + channel.name + " (a rate of 0 is allowed).";
    }

    if ((entry.mode === "dynamic") && (entry.rates[0].value === ""))
    {
      return "Enter the " + channel.name + " contract rate for when the feed has no price " +
             "(0 is allowed).";
    }

    if (((entry.mode === "single") && (entry.rates[0].value === "")) ||
        ((entry.mode === "dual") && (used.length !== 2)))
    {
      return "Enter the " + channel.name + " rate" + ((entry.mode === "dual") ? "s T1 and T2" : "") +
             " (0 is allowed).";
    }

    if (used.some((rate) => rate.addVat && !vatKnown(rate.vat)))
    {
      return "Enter the VAT percentage of the " + channel.name + " rate, or the contract default.";
    }
  }

  for (const charge of form.charges)
  {
    if (charge.amount === "")
    {
      return "Enter the amount of every recurring charge.";
    }

    if ((charge.tax === "add") && !vatKnown(charge.vat))
    {
      return "Enter the VAT percentage of the charge '" + charge.name + "', or the contract default.";
    }
  }

  return "";
}

//-- Appends a revision, sharing the definitions of copyId until it is edited.
//-- Creates the document when there is none. Returns the new id.
function contractAddRevision(doc, effectiveFrom, copyId)
{
  if (contractSection(doc, "Contract") === null)
  {
    doc.unshift({name: "Contract", entries: [{key: "schemaVersion", value: "1"},
                                             {key: "contractCurrency", value: "EUR"}]});
  }

  let number = 1;

  while (contractSection(doc, "Revision", "R" + number) !== null)
  {
    number++;
  }

  const source = copyId ? contractSection(doc, "Revision", copyId) : null;
  const revision = contractAddSection(doc, "Revision", "R" + number, []);
  contractSet(revision, "effectiveFrom", effectiveFrom);
  ["importPlan", "exportPlan", "gasPlan", "chargeIds"].forEach(
      (key) => contractSet(revision, key, contractGet(source, key)));

  return "R" + number;
}
//-- ---- contract document model (end) ----

//-- Removes the themed menus of selects that are about to be discarded.
function contractDisposeSelects(container)
{
  container.querySelectorAll("select").forEach((select) =>
  {
    const component = customSelectComponents.get(select);

    if (component)
    {
      closeCustomSelectMenus();
      component.menu.remove();
      customSelectComponents.delete(select);
    }
  });
}

//-- One labelled row of the editor.
function contractRow(container, label, control, tip)
{
  const row = document.createElement("div");
  const caption = document.createElement("label");
  row.className = "iosRow";
  caption.textContent = label;

  if (tip)
  {
    caption.dataset.tip = tip;
  }

  if (control.tagName !== "BUTTON")
  {
    contractControlSequence++;
    control.id = "contractEdit" + contractControlSequence;
    caption.htmlFor = control.id;
  }

  row.appendChild(caption);
  row.appendChild(control);
  container.appendChild(row);
  return row;
}

let contractControlSequence = 0;

function contractInput(type, value, placeholder)
{
  const input = document.createElement("input");
  input.type = type;
  input.value = value;
  input.placeholder = placeholder || "";

  if (type === "number")
  {
    input.step = "any";
    input.inputMode = "decimal";
  }

  return input;
}

//-- options: [value, text] pairs. A value outside them is added, so an
//-- advanced setting survives a save.
function contractSelect(options, value)
{
  const select = document.createElement("select");
  const all = options.some((option) => option[0] === value)
      ? options
      : options.concat([[value, value]]);

  all.forEach((option) =>
  {
    const element = document.createElement("option");
    element.value = option[0];
    element.textContent = option[1];
    select.appendChild(element);
  });

  select.value = value;
  return select;
}

//-- The rows of one rate; returns a function that reads them back.
function contractRateRows(container, label, rate)
{
  const value = contractInput("number", rate.value, "price per unit");
  const tax = contractSelect([["gross", "VAT included in the price"],
                              ["add", "Add VAT to the price"]], rate.addVat ? "add" : "gross");
  const vat = contractInput("number", rate.vat, "contract default");

  contractRow(container, label, value);
  contractRow(container, label + " VAT", tax);
  const vatRow = contractRow(container, label + " VAT %", vat,
      "Added to this price. Empty: the contract default percentage.");
  const update = () => vatRow.hidden = (tax.value !== "add");
  tax.addEventListener("change", update);
  update();

  return () => ({value: value.value.trim(), addVat: (tax.value === "add"),
                 vat: (tax.value === "add") ? vat.value.trim() : ""});
}

function contractChannelRows(container, channel, entry)
{
  const titles = {import: "Electricity import", export: "Electricity export", gas: "Gas"};
  //-- Only a revision that lacks a plan offers the empty choice.
  const options = (entry.mode === "none") ? [["none", "Choose a plan"]] : [];
  options.push(["single", "Fixed single rate"]);

  if (channel.name !== "gas")
  {
    options.push(["dual", "Fixed dual rate (T1 + T2)"]);
  }

  options.push(["dynamic", "Dynamic tariff feed"]);

  if (entry.mode === "keep")
  {
    options.push(["keep", "Advanced plan (kept as it is)"]);
  }

  const mode = contractSelect(options, entry.mode);
  contractRow(container, titles[channel.name] + " plan", mode);

  const group = document.createElement("div");
  group.className = "contractRateGroup";
  container.appendChild(group);
  let readers = [];

  const render = () =>
  {
    contractDisposeSelects(group);
    group.textContent = "";
    const unit = (entry.unit === "kwh") ? "kWh" : ((entry.unit === "m3") ? "m³" : entry.unit);
    const count = (mode.value === "single") ? 1 : ((mode.value === "dual") ? 2 : 0);
    readers = [];

    for (let slot = 0; slot < count; slot++)
    {
      const tariff = (count === 2) ? (" T" + (slot + 1)) : "";
      readers.push(contractRateRows(group, titles[channel.name] + tariff + " rate (per " + unit +
                                    ")", entry.rates[slot]));
    }

    if (mode.value === "dynamic")
    {
      const own = contractInput("number",
                                (entry.mode === "dynamic") ? entry.rates[0].value : "", "");
      contractRow(group, titles[channel.name] + " contract rate (per " + unit + ", incl. VAT)", own,
                  "Used whenever the feed has no price, also with Dynamic Tariffs off.");
      readers.push(() => ({value: own.value.trim(), addVat: false, vat: ""}));
    }

    initializeCustomSelects();
  };

  mode.addEventListener("change", render);
  render();

  return () => ({mode: mode.value, unit: entry.unit,
                 rates: [0, 1].map((slot) => readers[slot] ? readers[slot]() : entry.rates[slot])});
}

//-- The rows of one recurring charge; returns a function that reads them back
//-- (null once removed).
function contractChargeRows(container, charge)
{
  const group = document.createElement("div");
  group.className = "contractRateGroup";
  container.appendChild(group);

  const name = contractInput("text", charge.name, "name");
  name.maxLength = 60;
  const category = contractSelect([["fixedSupply", "Fixed supply"], ["network", "Network"],
                                   ["tax", "Tax or tax credit"], ["exportFee", "Feed-in fee"],
                                   ["credit", "Credit"]], charge.category);
  const amount = contractInput("number", charge.amount, "negative is a credit");
  const period = contractSelect([["day", "Per day"], ["month", "Per month"], ["year", "Per year"]],
                                charge.period);
  const tax = contractSelect([["gross", "VAT included in the amount"],
                              ["add", "Add VAT to the amount"], ["zero", "Zero rated"],
                              ["exempt", "VAT exempt"]], charge.tax);
  const vat = contractInput("number", charge.vat, "contract default");
  const remove = document.createElement("button");
  remove.type = "button";
  remove.textContent = "Remove charge";

  contractRow(group, "Recurring charge", name);
  contractRow(group, "Category", category);
  contractRow(group, "Amount", amount);
  contractRow(group, "Period", period);
  contractRow(group, "VAT", tax);
  const vatRow = contractRow(group, "VAT %", vat,
      "Added to this amount. Empty: the contract default percentage.");
  contractRow(group, "", remove);

  const update = () => vatRow.hidden = (tax.value !== "add");
  tax.addEventListener("change", update);
  update();

  let removed = false;
  remove.addEventListener("click", () =>
  {
    removed = true;
    contractDisposeSelects(group);
    group.remove();
  });

  return () => removed ? null : {id: charge.id, name: name.value.trim(), category: category.value,
                                 amount: amount.value.trim(), period: period.value,
                                 tax: tax.value,
                                 vat: (tax.value === "add") ? vat.value.trim() : ""};
}

function contractCloseEditor()
{
  contractDisposeSelects(el.contractEditorBody);
  el.contractEditorBody.textContent = "";
  el.contractEditor.hidden = true;
  contract.editor = null;
}

//-- Opens the editor on a revision of doc. isNew: the revision exists only in
//-- this draft until Save.
function contractOpenEditor(doc, revisionId, isNew)
{
  contractCloseEditor();

  const form = contractRevisionForm(doc, revisionId);
  const body = el.contractEditorBody;
  const from = contractInput("datetime-local", form.effectiveFrom.replace(" ", "T"));
  const defaultVat = contractInput("number", form.defaultVat, "none");

  el.contractEditorTitle.textContent = (isNew ? "New revision " : "Edit revision ") + revisionId;
  contractRow(body, "Effective from", from,
              "Local date and time. Only the first revision may be left empty.");
  contractRow(body, "Contract default VAT % (all revisions)", defaultVat,
      "Used by every price with 'Add VAT' that has no percentage of its own, in all revisions.");

  const channels = CONTRACT_CHANNELS.map((channel) =>
      contractChannelRows(body, channel, form.channels[channel.name]));

  const chargeList = document.createElement("div");
  chargeList.className = "contractRateGroup";
  body.appendChild(chargeList);
  const charges = form.charges.map((charge) => contractChargeRows(chargeList, charge));

  const add = document.createElement("button");
  add.type = "button";
  add.textContent = "Add recurring charge";
  add.addEventListener("click", () =>
  {
    charges.push(contractChargeRows(chargeList,
        {id: null, name: "", category: "network", amount: "", period: "month", tax: "gross",
         vat: ""}));
    initializeCustomSelects();
  });
  contractRow(body, "", add);

  if (form.otherCharges.length > 0)
  {
    const note = document.createElement("p");
    note.className = "settingsNote";
    note.textContent = "Per-unit charges and other lines of this revision are kept: " +
                       form.otherCharges.join(", ") + ". Change them through Import .ini.";
    body.appendChild(note);
  }

  contract.editor =
  {
    doc: doc,
    revisionId: revisionId,
    isNew: isNew,
    generation: contract.generation,
    read: () =>
    {
      const after = {effectiveFrom: from.value.replace("T", " "),
                     defaultVat: defaultVat.value.trim(), channels: {},
                     charges: charges.map((read) => read()).filter((charge) => charge !== null),
                     otherCharges: form.otherCharges};
      CONTRACT_CHANNELS.forEach((channel, index) =>
      {
        after.channels[channel.name] = channels[index]();
      });
      return after;
    }
  };

  el.contractEditor.hidden = false;
  initializeCustomSelects();
  contractMessage("");
}

//-- The document the open editor would save; null (with a message) when a
//-- field is missing.
function contractDraft()
{
  const editor = contract.editor;
  const after = editor.read();
  const problem = contractFormProblem(after);

  if (problem)
  {
    contractMessage(problem);
    return null;
  }

  const doc = JSON.parse(JSON.stringify(editor.doc));
  contractApplyForm(doc, editor.revisionId, after);

  return {ini: contractWriteIni(doc), after: after,
          before: contractRevisionForm(editor.doc, editor.revisionId)};
}

//-- One POST of the contract API; resolves with the answer, rejects on an HTTP
//-- error.
function contractPost(url, body)
{
  return fetch(url, {method: "POST", cache: "no-store", body: body})
    .then((response) => response.json().then((data) =>
    {
      if (!response.ok)
      {
        throw new Error(data.error || ("HTTP " + response.status));
      }

      return data;
    }));
}

//-- Validates a document on the device, asks the question (if any) and saves.
function contractStore(ini, query, question)
{
  if (contract.busy)
  {
    return;
  }

  contract.busy = true;
  contractMessage("Validating...");

  contractPost("/api/v3/contract?validateOnly=1", ini)
    .then((verdict) =>
    {
      if (!verdict.ok)
      {
        throw new Error(verdict.problem + (verdict.line ? (" (line " + verdict.line + ")") : ""));
      }

      if (question && !window.confirm(question))
      {
        contract.busy = false;
        contractMessage("Not saved.");
        return null;
      }

      contractMessage("Saving...");
      return contractPost("/api/v3/contract?" + query, ini).then(() =>
      {
        contract.busy = false;
        contractCloseEditor();
        loadContract();
      });
    })
    .catch((error) =>
    {
      //-- The editor stays open: nothing typed is lost.
      contract.busy = false;
      contractMessage("Refused: " + error.message);
    });
}

function contractEditorSave()
{
  const draft = contractDraft();

  if (draft === null)
  {
    return;
  }

  const editor = contract.editor;
  const known = (contract.revisions || []).find((item) => item.id === editor.revisionId);
  const now = Date.now() / 1000;
  const warnings = [];

  if (!editor.isNew && known && (known.fromUnix <= now))
  {
    warnings.push("Revision " + editor.revisionId + " is or was in effect. Stored amounts are " +
                  "not recalculated: the change only prices what is measured from now on. For " +
                  "a change from a date, add a revision instead.");
  }

  if (!editor.isNew && (draft.after.effectiveFrom !== draft.before.effectiveFrom))
  {
    warnings.push("The effective interval changes, also that of the revision before it.");
  }

  if (editor.isNew && draft.after.effectiveFrom &&
      (new Date(draft.after.effectiveFrom.replace(" ", "T")).getTime() <= now * 1000))
  {
    warnings.push("The start lies in the past. Stored amounts are not recalculated.");
  }

  if (draft.after.defaultVat !== draft.before.defaultVat)
  {
    warnings.push("The contract default VAT percentage applies to all revisions that have no " +
                  "percentage of their own.");
  }

  contractStore(draft.ini, "generation=" + editor.generation,
                warnings.length ? (warnings.join("\n\n") + "\n\nSave?") : "");
}

function contractAddClicked()
{
  const doc = contractParseIni(contract.storedIni);
  const from = el.contractAddFrom.value.replace("T", " ");

  if (!from && (contractIds(doc, "Revision").length > 0))
  {
    contractMessage("Enter the date and time the new revision starts.");
    return;
  }

  const id = contractAddRevision(doc, from, el.contractAddCopy.value);
  contractOpenEditor(doc, id, true);
}

function contractDeleteRevision(revision, until)
{
  if (contract.busy || !window.confirm(
      "Delete revision " + revision.id + (revision.scheduled ? ", scheduled from " : ", in effect from ") +
      (revision.effectiveFrom || "the beginning") + " until " + until + "?\n\nIts rate " +
      "definitions are removed. Stored amounts and history remain. Download the .ini first " +
      "to keep a backup."))
  {
    return;
  }

  contract.busy = true;
  contractPost("/api/v3/contract/delete?revision=" + encodeURIComponent(revision.id) +
               "&generation=" + contract.generation)
    .then(() =>
    {
      contract.busy = false;
      loadContract();
    })
    .catch((error) =>
    {
      contract.busy = false;
      contractMessage("Delete refused: " + error.message);
    });
}

//-- The table of all revisions, oldest first; the end of each is the start of
//-- the next.
function contractRenderRevisions(revisions)
{
  const sorted = revisions.slice().sort((first, second) => first.fromUnix - second.fromUnix);
  const tbody = el.contractRevisionTable.tBodies[0];
  tbody.textContent = "";
  el.contractAddCopy.textContent = "";

  const empty = document.createElement("option");
  empty.value = "";
  empty.textContent = "Nothing (start empty)";
  el.contractAddCopy.appendChild(empty);

  sorted.forEach((revision, index) =>
  {
    const next = sorted[index + 1];
    const until = next ? next.effectiveFrom : "—";
    const status = revision.removed ? "Removed (no prices)"
                   : revision.active ? "Active" : revision.scheduled ? "Scheduled" : "Historical";
    const row = document.createElement("tr");

    [revision.id, revision.effectiveFrom || "beginning", until, status].forEach((text) =>
    {
      const cell = document.createElement("td");
      cell.textContent = text;
      row.appendChild(cell);
    });

    const actions = document.createElement("td");

    if (!revision.removed)
    {
      const edit = document.createElement("button");
      edit.type = "button";
      edit.textContent = "Edit";
      edit.addEventListener("click", () =>
          contractOpenEditor(contractParseIni(contract.storedIni), revision.id, false));

      const remove = document.createElement("button");
      remove.type = "button";
      remove.textContent = "Delete";
      remove.disabled = !revision.deletable;
      remove.title = revision.deletable
          ? (revision.scheduled ? "Delete this scheduled revision" : "Delete this historical revision")
          : "Only a scheduled revision or one that ended at least one year ago can be deleted";
      remove.addEventListener("click", () => contractDeleteRevision(revision, until));

      actions.appendChild(edit);
      actions.appendChild(remove);

      const option = document.createElement("option");
      option.value = revision.id;
      option.textContent = revision.id;
      option.selected = !!revision.active;
      el.contractAddCopy.appendChild(option);
    }

    row.appendChild(actions);
    tbody.appendChild(row);
  });

  const upcoming = sorted.find((revision) => revision.scheduled);
  el.contractNextChange.textContent =
      upcoming ? (upcoming.id + " on " + upcoming.effectiveFrom) : "none";
  initializeCustomSelects();
  refreshCustomSelects();
}

//-- The prices of this moment with their source, from the resolver the pricing
//-- engine uses (GET /api/v3/tariffs).
function contractLoadPrices()
{
  fetch("/api/v3/tariffs", {cache: "no-store"})
    .then((response) => response.json())
    .then((data) =>
    {
      el.contractPrices.textContent = "";
      const effective = data.effective;

      if (!effective)
      {
        el.contractPrices.textContent = "Not available (the clock is not set).";
        return;
      }

      const lines = [];

      [["import", "Import", ["T1", "T2"]], ["export", "Export", ["T1", "T2"]],
       ["gas", "Gas", [""]]].forEach((channel) =>
      {
        const price = effective[channel[0]];
        const notes = (price.rejected ? ", feed currency differs" : "") +
                      (price.fallback ? ", no dynamic price now" : "") +
                      (price.estimated ? ", fallback rate" : "");

        channel[2].forEach((tariff, index) =>
        {
          lines.push(channel[1] + (tariff ? " " + tariff : "") + ": " +
                     ((price.price[index] === null)
                          ? "unpriced"
                          : (price.price[index].toFixed(5) + " " + effective.currency + " (" +
                             price.source[index] + ")")) + notes);
        });
      });

      lines.push("Revision: " + (effective.revision || "none"));
      lines.push("Fixed costs: " +
                 (effective.fixedCostsConfigured ? "configured" : "not configured"));

      lines.forEach((line) =>
      {
        const item = document.createElement("div");
        item.textContent = line;
        el.contractPrices.appendChild(item);
      });
    })
    .catch(() =>
    {
      el.contractPrices.textContent = "The prices could not be read.";
    });
}

//-- The Import button: replaces the whole document with a file, after the
//-- device validated it and the operator confirmed.
function contractImport()
{
  const file = el.contractImportFile.files[0];

  if (!file)
  {
    return;
  }

  file.text().then((text) =>
  {
    el.contractImportFile.value = "";
    const offered = contractIds(contractParseIni(text), "Revision");
    const dropped = contractIds(contractParseIni(contract.storedIni), "Revision")
        .filter((id) => !offered.includes(id));

    contractCloseEditor();
    contractStore(text, "replace=1&generation=" + contract.generation,
        "Replace the whole contract with " + file.name + "?" +
        (dropped.length ? (" It does not contain revision " + dropped.join(", ") + ".") : "") +
        " Stored amounts are not recalculated.");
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

  contract.revisions = data.revisions || [];
  contract.storedIni = data.ini || "";
  contractRenderRevisions(contract.revisions);
  contractLoadPrices();

  //-- A draft belongs to the document it was opened on.
  if (contract.editor && (contract.editor.generation !== contract.generation))
  {
    contractCloseEditor();
  }

  contract.loaded = true;
  contractRenderReview(data.migration);
  renderTariffContractNotice();
}

//-- The Tariffs-group notice: the contract holds the prices, and an imported
//-- contract may await its review.
function renderTariffContractNotice()
{
  if (!el.tariffContractNotice)
  {
    return;
  }

  const revision = contract.activeRevisionId ? (" (revision " + contract.activeRevisionId + ")") : "";
  el.tariffContractNotice.textContent = (contract.installed
      ? "Prices and fixed costs come from the energy contract" + revision + "."
      : "No energy contract is installed: only dynamic tariffs are priced.") +
      (contract.reviewPending ? " An imported contract awaits your review in the Contract group." : "");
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
        contract.reviewPending = !!data.migration && (data.migration.state === "review");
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

//-- The Validate button: checks the open draft, else the stored document,
//-- without saving anything.
function contractValidate()
{
  const draft = contract.editor ? contractDraft() : {ini: contract.storedIni};

  if (contract.busy || (draft === null))
  {
    return;
  }

  contract.busy = true;
  contractMessage("Validating...");

  contractPost("/api/v3/contract?validateOnly=1", draft.ini)
    .then((data) =>
    {
      contract.busy = false;
      contractMessage(data.ok
          ? "The document parses and validates."
          : ("Refused: " + data.problem + (data.line ? (" (line " + data.line + ")") : "") + "."));
    })
    .catch((error) =>
    {
      contract.busy = false;
      contractMessage("Validation failed: " + error.message);
    });
}

//-- The Download button: the stored document as energyContract.ini.
function contractDownload()
{
  const link = document.createElement("a");
  link.href = "/api/v3/contract?ini=on";
  link.download = "energyContract.ini";
  document.body.appendChild(link);
  link.click();
  document.body.removeChild(link);
}

//-- The review of a contract the price migration set aside: what it would
//-- change, then accept it or keep the current prices.
function contractRenderReview(migration)
{
  const state = (migration && migration.state) || "none";
  contract.review = (state === "review") ? migration : null;
  contract.reviewPending = (contract.review !== null);
  el.contractReview.hidden = (state === "none");
  el.contractReviewDownload.hidden = (contract.review === null);
  el.contractReviewDismiss.hidden = (contract.review === null);
  el.contractReviewAccept.hidden = (contract.review === null) || !migration.valid;

  if (state === "failed")
  {
    el.contractReviewText.textContent =
        "The price migration could not be stored. The previous settings are kept and the " +
        "device tries again after a restart.";
    return;
  }

  if (contract.review === null)
  {
    return;
  }

  if (!migration.valid)
  {
    el.contractReviewText.textContent =
        "The contract that was on the device does not parse and is not used.";
    return;
  }

  const names = ["Import T1", "Import T2", "Export T1", "Export T2", "Gas", "Fixed costs/month"];
  const show = (value) => (value === null) ? "none" : String(value);
  const differences = names
      .map((name, index) => (migration.live[index] === migration.offered[index]) ? "" :
           name + ": now " + show(migration.live[index]) + ", imported " +
           show(migration.offered[index]))
      .filter((line) => line !== "");

  if (migration.futureRevisions > 0)
  {
    differences.push("Scheduled revisions in the imported contract: " +
                     migration.futureRevisions);
  }

  el.contractReviewText.textContent =
      "Your previous settings are the contract now. The contract that was already on the " +
      "device differs and is not used until you accept it. " +
      (differences.join("; ") || "Rates of this moment are equal.") +
      ". Accepting replaces the current contract for what is measured from then on.";
}

function contractReviewResolve(action)
{
  if (contract.busy || (contract.review === null) ||
      ((action === "accept") &&
       !window.confirm("Replace the current prices with the imported contract?")))
  {
    return;
  }

  contract.busy = true;
  fetch("/api/v3/contract/migration?action=" + action + "&generation=" + contract.generation,
        {method: "POST", cache: "no-store"})
    .then((response) => response.json().then((data) =>
    {
      if (!response.ok)
      {
        throw new Error(data.error || ("HTTP " + response.status));
      }
    }))
    .then(() =>
    {
      contract.busy = false;
      loadContract();
    })
    .catch((error) =>
    {
      contract.busy = false;
      contractMessage("Refused: " + error.message);
      loadContract();
    });
}

function contractReviewDownload()
{
  if (contract.review === null)
  {
    return;
  }

  const url = URL.createObjectURL(new Blob([contract.review.ini], {type: "text/plain"}));
  const link = document.createElement("a");
  link.href = url;
  link.download = "energyContract.imported.ini";
  document.body.appendChild(link);
  link.click();
  document.body.removeChild(link);
  URL.revokeObjectURL(url);
}

//-- --------------------------------------------------------------------------
//-- Contract help popup (the [Help] button of the Contract settings group)
//-- --------------------------------------------------------------------------
//
// The popup shows the contract help document as markdown: GET
// /api/v3/help?doc=contractHelp_en or contractHelp_nl returns the text built
// into the firmware.
// The English/Dutch radios pick the document and the choice is
// remembered in localStorage (English is the default). [Close], clicking
// the dim overlay or pressing Escape closes the popup.
//
// The tiny markdown renderer below covers the documents' own subset:
// comments, headings, --- rules, pipe tables, (nested) lists and the
// **bold** and `code` runs. The text is HTML-escaped before anything
// else happens, so a document can never inject markup.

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
    { input: el.inpRfsSyncHours, estimate: el.rfsWearEstimateHours, periodMinutes: 60 },
    { input: el.inpRfsSyncDays, estimate: el.rfsWearEstimateDays, periodMinutes: 1440 },
    { input: el.inpRfsSyncMonths, estimate: el.rfsWearEstimateMonths, periodMinutes: 44640 }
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
    // A ring is also written when a new period opens.
    const minutes = Math.min(clampRfsSync(entry.input), entry.periodMinutes);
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

  el.inpSaveCoredump.checked = !!(settings && settings.saveCoredump);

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
  // intervals and the dynamic tariffs switch.
  el.inpRfsSyncHours.value =
      (settings && settings.rfsSyncHoursMinutes) ? String(settings.rfsSyncHoursMinutes) : "10";
  el.inpRfsSyncDays.value =
      (settings && settings.rfsSyncDaysMinutes) ? String(settings.rfsSyncDaysMinutes) : "60";
  el.inpRfsSyncMonths.value =
      (settings && settings.rfsSyncMonthsMinutes) ? String(settings.rfsSyncMonthsMinutes) : "360";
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

  refreshCustomSelects();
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

  // The three per-ring rfs sync intervals are clamped to the published
  // bounds; the wear estimates follow the values that will be applied. The
  // switch position maps to the stored dynamicTariffsEnabled flag.
  const rfsSyncHours = clampRfsSync(el.inpRfsSyncHours);
  const rfsSyncDays = clampRfsSync(el.inpRfsSyncDays);
  const rfsSyncMonths = clampRfsSync(el.inpRfsSyncMonths);
  updateRfsWearEstimate();
  const dynamicTariffs = el.inpDynamicTariffs.checked ? "1" : "0";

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
               "&dynamicTariffs=" + dynamicTariffs +
               "&saveCoredump=" + (el.inpSaveCoredump.checked ? "1" : "0");

  wsSend(body);

  //-- On the Contract group the same [Save] press also saves the energy
  //-- contract: the document is rebuilt from the basic setup fields (the
  //-- box stays hidden, so a rebuild can never lose a hand edit) and
  //-- posted beside the settings save. A build that misses a required
  //-- field reports itself and skips the contract save only.
  if (document.querySelector('input[name="settingsSection"]:checked').value === "contract")
  {
    if (contract.editor)
    {
      contractMessage("The open revision is not saved: use Save in the revision editor.");
    }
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

//-- The editor shows period consumption and unit rates, not cumulative
//-- readings. The snapshot's readings are the anchor at [Load]. A Save sends
//-- the complete consumption chain so the store can derive every older
//-- cumulative reading from that anchor. The oldest row has no older baseline;
//-- the live/open row keeps its amounts read-only and can anchor older rows.

const RING_EDIT_CONSUMPTION_FIELDS = ["edT1", "edT2", "erT1", "erT2", "gas"];
const RING_EDIT_AMOUNT_FIELDS = ["ti", "te", "tg"];
const RING_EDIT_DIRECTIONS = ["import", "export", "gas"];
const RING_EDIT_MAX_CONSUMPTION = {hours: 20, days: 200, months: 2000};
const RING_EDIT_MAX_RATE = 99999.9999;

const ringEditor =
{
  loadedRing: null,
  snapshot: null,
  drafts: {hours: null, days: null, months: null},
  //-- fixed2 enables the T1/T2 choice. fixed1 and dynamic use T1 only.
  plans: {import: "fixed2", export: "fixed2"},
  plansLoaded: false,
  planRequest: null,
  saving: false,
  busy: false,
  confirmForce: false,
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

function ringEditDraftRow(draft, key, create)
{
  if ((draft.rows[key] === undefined) && create)
  {
    draft.rows[key] = {tariff: null, tariffEdited: false, totals: {}, rates: {}};
  }

  return draft.rows[key];
}

function ringEditHasEdits(draft)
{
  return Object.keys(draft.rows).some((key) =>
  {
    const row = draft.rows[key];

    return row.tariffEdited || (Object.keys(row.totals).length > 0) ||
           (Object.keys(row.rates).length > 0);
  });
}

//-- A consumption-affecting edit starts the chain that the Save rebuilds.
//-- Rate-only edits change an amount and do not move any meter reading.
function ringEditRowHasConsumptionEdit(rowDraft)
{
  return (rowDraft !== undefined) &&
         (rowDraft.tariffEdited === true || (Object.keys(rowDraft.totals || {}).length > 0));
}

function ringEditFirstConsumptionEdit(snapshot, draft)
{
  for (let index = 0; index < snapshot.records.length; index++)
  {
    const rowDraft = ringEditDraftRow(draft, String(snapshot.records[index].key), false);

    if (ringEditRowHasConsumptionEdit(rowDraft))
    {
      return index;
    }
  }

  return -1;
}

function ringEditRound(value, decimals)
{
  const factor = Math.pow(10, decimals);
  const scaled = value * factor;

  //-- Match the store's roundf()/lroundf() rule for negative readings too:
  //-- halfway values round away from zero, not towards positive infinity.
  const rounded = (scaled < 0) ? -Math.round(-scaled) : Math.round(scaled);

  return rounded / factor;
}

function ringEditBaseline(snapshot, index)
{
  if (index + 1 >= snapshot.records.length)
  {
    return null;
  }

  const newer = snapshot.records[index].readings;
  const older = snapshot.records[index + 1].readings;
  const baseline = [];

  for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
  {
    baseline.push(ringEditRound(newer[channel] - older[channel], 3));
  }

  return baseline;
}

function ringEditDual(plans, direction)
{
  return plans[direction] === "fixed2";
}

function ringEditRadioEnabled(plans)
{
  return ringEditDual(plans, "import") || ringEditDual(plans, "export");
}

function ringEditDefaultTariff(baseline, plans)
{
  if (!ringEditDual(plans, "import") || (baseline === null))
  {
    return 0;
  }

  //-- Prefer the register that actually moved. T1 wins when both moved.
  if (Math.abs(baseline[0]) >= 0.0005)
  {
    return 0;
  }

  if (Math.abs(baseline[1]) >= 0.0005)
  {
    return 1;
  }

  return 0;
}

function ringEditIsLockedRow(snapshot, index)
{
  const record = snapshot.records[index];

  return (index === 0) || ((record !== undefined) && (record.locked === true)) ||
         (snapshot.clockSynced && (record !== undefined) &&
          (record.key === snapshot.openPeriodKey));
}

function ringEditConsumptionBlocked(snapshot, index)
{
  return (index + 1 >= snapshot.records.length) || ringEditIsLockedRow(snapshot, index + 1);
}

function ringEditModel(snapshot, index, rowDraft, plans)
{
  const record = snapshot.records[index];
  const baseline = ringEditBaseline(snapshot, index);
  const dualImport = ringEditDual(plans, "import");
  const dualExport = ringEditDual(plans, "export");
  const radioEnabled = ringEditRadioEnabled(plans);
  const tariff = (!radioEnabled) ? 0 :
                 ((rowDraft && (rowDraft.tariff !== null)) ? rowDraft.tariff :
                  ringEditDefaultTariff(baseline, plans));
  const originalTotals = {import: 0, export: 0, gas: 0};
  const originalRates = {import: 0, export: 0, gas: 0};

  if (baseline !== null)
  {
    originalTotals.import = dualImport ? (baseline[0] + baseline[1]) : baseline[0];
    originalTotals.export = dualExport ? (baseline[2] + baseline[3]) : baseline[2];
    originalTotals.gas = baseline[4];

    RING_EDIT_DIRECTIONS.forEach((direction, directionIndex) =>
    {
      originalRates[direction] = (originalTotals[direction] !== 0) ?
                                 (record.amounts[directionIndex] / originalTotals[direction]) : 0;
    });
  }

  const totals = {};
  const rates = {};

  RING_EDIT_DIRECTIONS.forEach((direction) =>
  {
    const totalCell = (rowDraft && rowDraft.totals[direction]) || null;
    const rateCell = (rowDraft && rowDraft.rates[direction]) || null;

    totals[direction] = (totalCell && (totalCell.value !== null)) ?
                        totalCell.value : originalTotals[direction];
    rates[direction] = (rateCell && (rateCell.value !== null)) ?
                       rateCell.value : originalRates[direction];
  });

  //-- null means that this register is not part of the selected contract
  //-- plan; the store then leaves that register's stored readings untouched.
  const channels = [null, null, null, null, null];

  if (baseline !== null)
  {
    if (dualImport)
    {
      if (tariff === 0)
      {
        channels[0] = ringEditRound(totals.import - baseline[1], 3);
        channels[1] = baseline[1];
      }
      else
      {
        channels[0] = baseline[0];
        channels[1] = ringEditRound(totals.import - baseline[0], 3);
      }
    }
    else
    {
      channels[0] = totals.import;
    }

    if (dualExport)
    {
      if (tariff === 0)
      {
        channels[2] = ringEditRound(totals.export - baseline[3], 3);
        channels[3] = baseline[3];
      }
      else
      {
        channels[2] = baseline[2];
        channels[3] = ringEditRound(totals.export - baseline[2], 3);
      }
    }
    else
    {
      channels[2] = totals.export;
    }

    channels[4] = totals.gas;
  }

  return {baseline: baseline, originalTotals: originalTotals, originalRates: originalRates,
          totals: totals, rates: rates, channels: channels, tariff: tariff,
          dualImport: dualImport, dualExport: dualExport,
          locked: ringEditIsLockedRow(snapshot, index),
          oldest: (index + 1 >= snapshot.records.length)};
}

function ringEditCurrentPrices()
{
  const settings = (state.config && state.config.settings) ? state.config.settings : null;

  if (settings === null)
  {
    return null;
  }

  const names = ["tariff1ImportPricePerKwh", "tariff2ImportPricePerKwh",
                 "tariff1ExportPricePerKwh", "tariff2ExportPricePerKwh",
                 "tariffGasPricePerM3"];

  return names.every((name) => Number.isFinite(settings[name])) ? settings : null;
}

//-- The table shows one effective rate per direction. For a dual-register
//-- plan that rate is the consumption-weighted mean of the two register
//-- prices; the same rule is used when a Save changes the register split.
function ringEditWeightedRate(model, direction, prices)
{
  const fallback = model.rates[direction];

  if (prices === null)
  {
    return fallback;
  }

  if (direction === "gas")
  {
    return prices.tariffGasPricePerM3;
  }

  const dual = (direction === "import") ? model.dualImport : model.dualExport;
  const first = (direction === "import") ? 0 : 2;
  const rate1 = (direction === "import") ? prices.tariff1ImportPricePerKwh :
                                           prices.tariff1ExportPricePerKwh;
  const rate2 = (direction === "import") ? prices.tariff2ImportPricePerKwh :
                                           prices.tariff2ExportPricePerKwh;

  if (!dual)
  {
    return rate1;
  }

  const total = model.totals[direction];

  if (!(total > 0) || (model.channels[first] === null) ||
      (model.channels[first + 1] === null))
  {
    return fallback;
  }

  return ((model.channels[first] * rate1) + (model.channels[first + 1] * rate2)) / total;
}

function ringEditParseConsumption(text, ring)
{
  const value = Number(text.trim().replace(",", "."));
  const maximum = RING_EDIT_MAX_CONSUMPTION[ring];

  if (!Number.isFinite(value))
  {
    return {value: null, invalid: "not a number"};
  }

  if (value < 0)
  {
    return {value: null, invalid: "value must not be negative"};
  }

  if (value > maximum)
  {
    return {value: null, invalid: "value is out of range (0 .. " + maximum.toFixed(3) + ")"};
  }

  if (Math.abs(value * 1000 - Math.round(value * 1000)) > 0.001)
  {
    return {value: null, invalid: "value accepts at most three decimals"};
  }

  return {value: value, invalid: null};
}

function ringEditParseRate(text)
{
  const value = Number(text.trim().replace(",", "."));

  if (!Number.isFinite(value))
  {
    return {value: null, invalid: "not a number"};
  }

  if (value < 0)
  {
    return {value: null, invalid: "rate must not be negative"};
  }

  if (value > RING_EDIT_MAX_RATE)
  {
    return {value: null, invalid: "rate is out of range"};
  }

  if (Math.abs(value * 10000 - Math.round(value * 10000)) > 0.001)
  {
    return {value: null, invalid: "rate accepts at most four decimals"};
  }

  return {value: value, invalid: null};
}

function ringEditRebuild(snapshot, draft, plans)
{
  const readings = snapshot.records.map((record) => record.readings.slice());
  const firstConsumptionEdit = ringEditFirstConsumptionEdit(snapshot, draft);

  if (firstConsumptionEdit < 0)
  {
    return {readings: readings};
  }

  for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
  {
    for (let index = firstConsumptionEdit; index + 1 < snapshot.records.length; index++)
    {
      const rowDraft = draft.rows[String(snapshot.records[index].key)];
      const model = ringEditModel(snapshot, index, rowDraft, plans);
      const use = model.channels[channel];

      if (use === null)
      {
        continue;
      }

      readings[index + 1][channel] = ringEditRound(readings[index][channel] - use, 3);
    }
  }

  return {readings: readings};
}

function ringEditValidate(snapshot, draft, plans)
{
  const count = snapshot.records.length;
  const invalidTotals = snapshot.records.map(() => ({}));
  const invalidRates = snapshot.records.map(() => ({}));
  const invalidKey = new Array(count).fill(null);
  let hard = 0;
  let descent = 0;

  for (let index = 0; index < count; index++)
  {
    const record = snapshot.records[index];
    const rowDraft = ringEditDraftRow(draft, String(record.key), false);
    const model = ringEditModel(snapshot, index, rowDraft, plans);

    if ((record.keyProblem !== "") && !record.keyRepair)
    {
      invalidKey[index] = record.keyProblem;
      hard++;
    }

    if (rowDraft !== undefined)
    {
      RING_EDIT_DIRECTIONS.forEach((direction) =>
      {
        const totalCell = rowDraft.totals[direction];
        const rateCell = rowDraft.rates[direction];

        if ((totalCell !== undefined) && (totalCell.invalid !== null))
        {
          invalidTotals[index][direction] = totalCell.invalid;
          hard++;
        }

        if ((rateCell !== undefined) && (rateCell.invalid !== null))
        {
          invalidRates[index][direction] = rateCell.invalid;
          hard++;
        }
      });

      if ((model.locked || model.oldest) && ringEditHasEdits({rows: {[String(record.key)]: rowDraft}}))
      {
        invalidTotals[index].import = "the live/open row and the oldest baseline row are read-only";
        hard++;
      }
    }

    if (model.baseline !== null)
    {
      const maximum = RING_EDIT_MAX_CONSUMPTION[snapshot.ring];

      //-- The limits apply to the values shown in the table, including the
      //-- combined T1+T2 totals, not only to each register's derived step.
      RING_EDIT_DIRECTIONS.forEach((direction) =>
      {
        const total = ringEditRound(model.totals[direction], 3);

        if (!Number.isFinite(total) || (total < 0) || (total > maximum))
        {
          if (invalidTotals[index][direction] === undefined)
          {
            invalidTotals[index][direction] = "value must be between 0 and " +
                                              maximum.toFixed(3);
            hard++;
          }
        }
      });

      for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
      {
        const use = model.channels[channel];

        if (use === null)
        {
          continue;
        }

        if (!Number.isFinite(use) || (use < 0) || (use > maximum) ||
            (Math.abs(use * 1000 - Math.round(use * 1000)) > 0.001))
        {
          const direction = (channel < 2) ? "import" : ((channel < 4) ? "export" : "gas");

          if (invalidTotals[index][direction] === undefined)
          {
            invalidTotals[index][direction] = "derived consumption must be between 0 and " +
                                              maximum.toFixed(3);
            hard++;
          }
        }
      }
    }
  }

  //-- A consumption edit keeps its own row as the anchor and rewrites the
  //-- immediately older row. The complete chain therefore cannot cross a
  //-- live/open row: doing so would make the logger rewrite the candidate
  //-- underneath the Save. Rate-only edits do not start this chain.
  const firstConsumptionEdit = ringEditFirstConsumptionEdit(snapshot, draft);

  if ((firstConsumptionEdit >= 0) && !ringEditIsLockedRow(snapshot, firstConsumptionEdit))
  {
    for (let index = firstConsumptionEdit; index + 1 < count; index++)
    {
      if (ringEditIsLockedRow(snapshot, index) || ringEditIsLockedRow(snapshot, index + 1))
      {
        if (invalidTotals[firstConsumptionEdit].import === undefined)
        {
          invalidTotals[firstConsumptionEdit].import =
              "consumption edits cannot cross the live/open row; reload after the period closes";
          hard++;
        }

        break;
      }
    }
  }

  const rebuilt = ringEditRebuild(snapshot, draft, plans);

  for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
  {
    for (let index = 0; index + 1 < count; index++)
    {
      if (ringEditIsLockedRow(snapshot, index))
      {
        continue;
      }

      if (rebuilt.readings[index + 1][channel] > rebuilt.readings[index][channel])
      {
        descent++;
      }
    }
  }

  return {totals: invalidTotals, rates: invalidRates, key: invalidKey,
          hard: hard, descent: descent};
}

function ringEditBuildRequest(snapshot, draft, plans, prices)
{
  const records = [];
  const firstConsumptionEdit = ringEditFirstConsumptionEdit(snapshot, draft);
  const hasPrices = (prices !== undefined) && (prices !== null);

  snapshot.records.forEach((record, index) =>
  {
    const rowDraft = ringEditDraftRow(draft, String(record.key), false);
    const model = ringEditModel(snapshot, index, rowDraft, plans);
    const consumption = {};
    const amounts = {};
    const consumptionEdit = ringEditRowHasConsumptionEdit(rowDraft);

    //-- Rows before the first consumption edit keep their stored readings.
    //-- From that row onward, send the complete chain so every older reading
    //-- is derived from the displayed consumption, not left inconsistent.
    if ((model.baseline !== null) && (firstConsumptionEdit >= 0) &&
        (index >= firstConsumptionEdit))
    {
      for (let channel = 0; channel < RING_EDIT_CONSUMPTION_FIELDS.length; channel++)
      {
        if (model.channels[channel] !== null)
        {
          consumption[RING_EDIT_CONSUMPTION_FIELDS[channel]] =
              ringEditRound(model.channels[channel], 3);
        }
      }
    }

    if ((rowDraft !== undefined) && !model.locked && !model.oldest)
    {
      RING_EDIT_DIRECTIONS.forEach((direction, directionIndex) =>
      {
        const totalEdited = (rowDraft.totals[direction] !== undefined);
        const rateCell = rowDraft.rates[direction];
        const tariffAffected = (rowDraft.tariffEdited === true) && (direction !== "gas");
        const rateTouched = (rateCell !== undefined) &&
                            (!consumptionEdit || totalEdited || tariffAffected ||
                             (rateCell.automatic !== true));

        if (totalEdited || tariffAffected || rateTouched)
        {
          //-- An automatically filled rate follows a later consumption or
          //-- register change and is weighted again. A manually entered rate
          //-- remains the operator's explicit override.
          const reweight = hasPrices && consumptionEdit && (totalEdited || tariffAffected) &&
                           ((rateCell === undefined) || (rateCell.automatic === true));
          const rate = reweight ? ringEditWeightedRate(model, direction, prices) :
                                  model.rates[direction];

          amounts[RING_EDIT_AMOUNT_FIELDS[directionIndex]] =
              ringEditRound(model.totals[direction] * rate, 2);
        }
      });
    }

    if ((Object.keys(consumption).length > 0) || (Object.keys(amounts).length > 0))
    {
      records.push({index: record.index, checksum: record.checksum,
                    consumption: consumption, amounts: amounts});
    }
  });

  return {ring: snapshot.ring, count: snapshot.count,
          newestKey: (snapshot.records.length > 0) ? snapshot.records[0].key : 0,
          records: records};
}

function ringEditParseContractPlans(data)
{
  const sections = {};
  let current = null;

  (data.ini || "").split("\n").forEach((rawLine) =>
  {
    const line = rawLine.trim();

    if ((line === "") || line.startsWith(";"))
    {
      return;
    }

    if (line.startsWith("[") && line.endsWith("]"))
    {
      current = line.slice(1, -1);
      sections[current] = {};
      return;
    }

    const equals = line.indexOf("=");

    if ((equals > 0) && (current !== null))
    {
      sections[current][line.slice(0, equals).trim()] = line.slice(equals + 1).trim();
    }
  });

  const revisions = data.revisions || [];
  const active = revisions.find((revision) => revision.active) || revisions[0] || null;

  if (active === null)
  {
    return null;
  }

  const modeFor = (planId) =>
  {
    const plan = sections["Plan." + planId];

    if (!plan)
    {
      return "fixed1";
    }

    if (plan.pricingMode === "dynamic")
    {
      return "dynamic";
    }

    if (plan.pricingMode === "register")
    {
      const registers = (plan.registerIds || "").split(",").filter((entry) => entry.trim() !== "");

      return (registers.length > 1) ? "fixed2" : "fixed1";
    }

    return "fixed1";
  };

  return {import: modeFor(active.importPlan), export: modeFor(active.exportPlan)};
}

function ringEditEnsurePlans()
{
  if (ringEditor.plansLoaded)
  {
    return Promise.resolve();
  }

  if (ringEditor.planRequest !== null)
  {
    return ringEditor.planRequest;
  }

  ringEditor.planRequest = fetch("/api/v3/contract", {cache: "no-store"})
    .then((response) => response.json().then((data) =>
    {
      if (!response.ok)
      {
        throw new Error(data.error || ("HTTP " + response.status));
      }

      return data;
    }))
    .then((data) =>
    {
      const plans = ringEditParseContractPlans(data);

      if (plans !== null)
      {
        ringEditor.plans = plans;
      }

      ringEditor.plansLoaded = true;
    })
    .catch(() =>
    {
      //-- Without a readable contract, retain the dual-register default and
      //-- let the operator correct the plan in Settings.
      ringEditor.plansLoaded = true;
    })
    .finally(() =>
    {
      ringEditor.planRequest = null;
    });

  return ringEditor.planRequest;
}

function ringEditPause()
{
  return new Promise((resolve) => setTimeout(resolve, 0));
}

function ringEditShowProgress(action, key)
{
  showScreenLoading("Please wait while the editor processes the records.", action + " " + key);
}

function ringEditShowEmpty(message)
{
  ringEditor.loadSeq++;
  ringEditor.snapshot = null;
  ringEditor.loadedRing = null;
  el.ringEditTableWrap.hidden = true;
  el.ringEditTable.tBodies[0].textContent = "";
  ringEditor.saving = false;
  ringEditor.confirmForce = false;
  ringEditSetBusy(false);
  el.ringEditLoad.disabled = false;
  el.ringEditCancel.disabled = false;
  el.ringEditAddTariffs.disabled = true;
  el.ringEditSave.disabled = true;
  el.ringEditSaveTop.disabled = true;
  setRingEditHint("");
  setRingEditState(message);
  hideWaitingOverlay();
}

async function ringEditLoad()
{
  const ring = ringEditRing();
  const seq = ++ringEditor.loadSeq;

  ringEditor.confirmForce = false;
  setRingEditState("Loading the " + ring + " ring...");
  setRingEditHint("");
  el.ringEditLoad.disabled = true;
  ringEditShowProgress("Reading", "…");

  try
  {
    await ringEditEnsurePlans();
    const response = await fetch("/api/v3/ringedit?ring=" + ring, {cache: "no-store"});
    const data = await response.json();

    if (!response.ok)
    {
      throw new Error(data.error || ("HTTP " + response.status));
    }

    if (seq !== ringEditor.loadSeq)
    {
      return;
    }

    ringEditor.snapshot = data;
    ringEditor.loadedRing = data.ring;

    for (const record of data.records)
    {
      if (seq !== ringEditor.loadSeq)
      {
        return;
      }

      ringEditShowProgress("Reading", formatRingKey(record.key, RINGS[data.ring].digits));
      await ringEditPause();
    }

    hideWaitingOverlay();
    renderRingEditorTable();
  }
  catch (error)
  {
    if (seq !== ringEditor.loadSeq)
    {
      return;
    }

    ringEditShowEmpty("Could not load the " + ring + " ring: " + error.message + ".");
  }
}

function ringEditCancel()
{
  const ring = ringEditor.loadedRing;

  if (ring !== null)
  {
    ringEditor.drafts[ring] = null;
  }

  ringEditShowEmpty("Edits discarded. Pick Hours, Days or Months and press Load to read a ring.");
}

function ringEditApplyAnchorHint()
{
  const snapshot = ringEditor.snapshot;

  if ((snapshot !== null) && !snapshot.anchorOk && (snapshot.anchorProblem !== ""))
  {
    setRingEditHint("Calendar keys: " + snapshot.anchorProblem + " — key repairs are blocked.");
  }
  else
  {
    setRingEditHint("");
  }
}

function ringEditChoiceChanged()
{
  const ring = ringEditRing();

  if (ringEditor.loadedRing === null)
  {
    //-- This also invalidates an in-flight Load. Otherwise its response can
    //-- paint the previously selected ring after the operator changed the
    //-- radio group while the request was still running.
    ringEditShowEmpty("Pick a ring and press Load to read it (nothing is read until then).");
    return;
  }

  if (ring === ringEditor.loadedRing)
  {
    ringEditApplyAnchorHint();
    return;
  }

  ringEditShowEmpty("Screen cleared: press Load to read the " + ring +
                    " ring (its pending edits stay kept).");
}

async function ringEditSave()
{
  const snapshot = ringEditor.snapshot;

  if ((snapshot === null) || ringEditor.saving || ringEditor.busy)
  {
    return;
  }

  const ring = snapshot.ring;
  const draft = ringEditor.drafts[ring] || {rows: {}};
  const invalid = ringEditValidate(snapshot, draft, ringEditor.plans);

  if (invalid.hard > 0)
  {
    renderRingEditorTable();
    setRingEditState("Save blocked: fix the red fields first.");
    return;
  }

  if ((invalid.descent > 0) && !ringEditor.confirmForce)
  {
    ringEditor.confirmForce = true;
    renderRingEditorTable();
    setRingEditState(invalid.descent + " descent issue(s) remain. Press [Are you sure?] to save anyway.");
    return;
  }

  const request = ringEditBuildRequest(snapshot, draft, ringEditor.plans, ringEditCurrentPrices());

  if (request.records.length === 0)
  {
    setRingEditState("There are no editable records to save.");
    return;
  }

  if (ringEditor.confirmForce)
  {
    request.force = true;
  }

  ringEditor.confirmForce = false;
  ringEditor.saving = true;
  ringEditSetBusy(true);

  try
  {
    for (const record of snapshot.records)
    {
      ringEditShowProgress("Updating", formatRingKey(record.key, RINGS[ring].digits));
      await ringEditPause();
    }

    const response = await fetch("/api/v3/ringedit", {
      method: "POST", cache: "no-store", headers: {"Content-Type": "application/json"},
      body: JSON.stringify(request),
    });
    const data = await response.json();

    if (!response.ok)
    {
      throw new Error(data.error || ("HTTP " + response.status));
    }

    //-- Keep the popup up while the editor table is cleared. ringEditShowEmpty()
    //-- lifts it only after that clear has finished, so the two transitions
    //-- happen together instead of exposing a long empty-looking delay.
    ringEditor.drafts[ring] = null;
    ringEditor.saving = false;
    ringEditShowEmpty("The " + ring + " ring was saved (" + request.records.length +
                      " edited row(s) applied). Press Load to read it back.");
  }
  catch (error)
  {
    ringEditor.saving = false;
    ringEditor.confirmForce = false;
    ringEditSetBusy(false);
    hideWaitingOverlay();
    renderRingEditorTable();
    setRingEditState("Save failed: " + error.message + " (your edits are kept).");
  }
}

function ringEditDirty()
{
  const ring = ringEditor.loadedRing;

  return (ring !== null) && (ringEditor.drafts[ring] !== null) &&
         ringEditHasEdits(ringEditor.drafts[ring]);
}

function ringEditAddTariffs()
{
  const snapshot = ringEditor.snapshot;

  if ((snapshot === null) || ringEditor.saving || ringEditor.busy)
  {
    return;
  }

  const settings = (state.config !== null) ? state.config.settings : null;

  if ((settings === null) || !Number.isFinite(settings.tariff1ImportPricePerKwh) ||
      !Number.isFinite(settings.tariff2ImportPricePerKwh) ||
      !Number.isFinite(settings.tariff1ExportPricePerKwh) ||
      !Number.isFinite(settings.tariff2ExportPricePerKwh) ||
      !Number.isFinite(settings.tariffGasPricePerM3))
  {
    wsSend("cmd=config");
    setRingEditState("The fixed tariff prices are not available yet; request the configuration again.");
    return;
  }

  const ring = snapshot.ring;
  const draft = ringEditDraft(ring);
  let filled = 0;

  snapshot.records.forEach((record, index) =>
  {
    const existing = ringEditDraftRow(draft, String(record.key), false);
    const model = ringEditModel(snapshot, index, existing, ringEditor.plans);

    if (model.locked || model.oldest || (model.baseline === null) ||
        record.amounts.some((amount) => Math.abs(amount) >= 0.005) ||
        ((existing !== undefined) &&
         (existing.tariffEdited || (Object.keys(existing.totals).length > 0) ||
          (Object.keys(existing.rates).length > 0))))
    {
      return;
    }

    const rowDraft = ringEditDraftRow(draft, String(record.key), true);
    const rates = RING_EDIT_DIRECTIONS.map((direction) =>
                   ringEditWeightedRate(model, direction, settings));

    RING_EDIT_DIRECTIONS.forEach((direction, directionIndex) =>
    {
      rowDraft.rates[direction] = {text: rates[directionIndex].toFixed(4),
                                   value: rates[directionIndex], invalid: null, automatic: true};
    });
    filled++;
  });

  ringEditor.confirmForce = false;
  renderRingEditorTable();
  setRingEditState(filled > 0 ? ("Added unit rates to " + filled + " record(s), pending until [Save].") :
                                "No records without tariff amounts were found.");
}

function ringEditCell(text, className, tooltip)
{
  const cell = document.createElement("td");
  cell.textContent = text;
  cell.className = className;

  if (tooltip)
  {
    cell.title = tooltip;
  }

  return cell;
}

function ringEditUpdateSaveButtons(hardIssues)
{
  const label = ringEditor.confirmForce ? "Are you sure?" : "Save";

  el.ringEditSave.textContent = label;
  el.ringEditSaveTop.textContent = label;
  el.ringEditSave.disabled = ringEditor.saving || ringEditor.busy || !ringEditDirty() ||
                             (hardIssues > 0);
  el.ringEditSaveTop.disabled = el.ringEditSave.disabled;
}

function ringEditSetBusy(busy)
{
  ringEditor.busy = busy;
  el.ringEditLoad.disabled = busy;
  el.ringEditCancel.disabled = busy;
  el.ringEditAddTariffs.disabled = busy;
  el.ringEditSave.disabled = busy;
  el.ringEditSaveTop.disabled = busy;

  document.querySelectorAll('input[name="ringEditChoice"]').forEach((radio) =>
  {
    radio.disabled = busy;
  });

  el.ringEditTable.querySelectorAll("input.ringEditInput, input.ringEditTariff").forEach((input) =>
  {
    input.disabled = busy || ringEditor.saving;
  });
}

function ringEditInputCell(snapshot, index, direction, kind, model, rowDraft, invalid)
{
  const consumptionBlocked = (kind === "totals") && ringEditConsumptionBlocked(snapshot, index);
  const readOnly = model.locked || model.oldest || consumptionBlocked;
  const cellDraft = rowDraft ? rowDraft[kind][direction] : undefined;
  const value = (kind === "totals") ? model.totals[direction] : model.rates[direction];
  const decimals = (kind === "totals") ? 3 : 4;
  if (readOnly || (model.baseline === null))
  {
    const text = (model.baseline === null) ? "—" : value.toFixed(decimals);
    const note = model.locked ? "the live/open row is rewritten by the logger" :
                 (model.oldest ? "the oldest record has no older baseline" :
                  "the next older row is live/open and cannot be rewritten");
    return ringEditCell(text, "valueNumeric ringEditNoInput", note);
  }

  const wrapper = document.createElement("td");
  wrapper.className = "valueNumeric ringEditInputCell";
  const input = document.createElement("input");
  input.type = "text";
  input.inputMode = "decimal";
  input.className = "ringEditInput";
  input.dataset.row = String(index);
  input.dataset.kind = kind;
  input.dataset.field = direction;
  input.placeholder = value.toFixed(decimals);

  if (cellDraft !== undefined)
  {
    input.value = cellDraft.text;
    input.classList.add("modified");
  }
  else
  {
    input.value = value.toFixed(decimals);
  }

  const problem = invalid[kind][index][direction];

  if (problem !== undefined)
  {
    input.classList.add("cellInvalid");
    input.title = problem;
  }
  else if (cellDraft !== undefined)
  {
    input.title = "pending edit";
  }

  input.addEventListener("input", () => ringEditEdited(kind, index, direction, input));
  wrapper.appendChild(input);
  return wrapper;
}

function renderRingEditorTable()
{
  const snapshot = ringEditor.snapshot;

  if (snapshot === null)
  {
    return;
  }

  const tbody = el.ringEditTable.tBodies[0];
  const ring = snapshot.ring;
  const draft = ringEditor.drafts[ring] || {rows: {}};
  const invalid = ringEditValidate(snapshot, draft, ringEditor.plans);

  el.ringEditLoad.disabled = ringEditor.saving || ringEditor.busy;
  el.ringEditCancel.disabled = ringEditor.saving || ringEditor.busy;
  el.ringEditAddTariffs.disabled = ringEditor.saving || ringEditor.busy ||
                                   (snapshot.records.length === 0);
  tbody.textContent = "";
  el.ringEditTableWrap.hidden = false;
  el.ringEditKeyHeader.textContent = RINGS[ring].title;

  if (snapshot.records.length === 0)
  {
    setRingEditState("The " + ring + " ring holds no records yet.");
    ringEditUpdateSaveButtons(0);
    ringEditApplyAnchorHint();
    return;
  }

  const radioEnabled = ringEditRadioEnabled(ringEditor.plans);

  snapshot.records.forEach((record, index) =>
  {
    const rowDraft = ringEditDraftRow(draft, String(record.key), false);
    const model = ringEditModel(snapshot, index, rowDraft, ringEditor.plans);
    const tr = document.createElement("tr");

    if (model.locked)
    {
      tr.className = "ringEditLockedRow";
    }

    let keyText = formatRingKey(record.key, RINGS[ring].digits);
    let keyClass = "valueText";
    let keyTooltip = "";

    if (record.keyRepair)
    {
      keyText += " → " + formatRingKey(record.expectedKey, RINGS[ring].digits);
      keyClass = "cellInvalid";
      keyTooltip = record.keyProblem + " (applied on Save)";
    }
    else if (invalid.key[index] !== null)
    {
      keyClass = "cellInvalid";
      keyTooltip = invalid.key[index];
    }

    if (model.locked)
    {
      keyTooltip = (keyTooltip === "") ? "the live/open row is rewritten by the logger" :
                   keyTooltip + " — the live/open row is rewritten by the logger";
    }

    tr.appendChild(ringEditCell(keyText, keyClass, keyTooltip));

    const tariffCell = document.createElement("td");
    tariffCell.className = "valueText";

    [0, 1].forEach((tariff) =>
    {
      const label = document.createElement("label");
      const radio = document.createElement("input");
      radio.type = "radio";
      radio.name = "ringEditTariff" + index;
      radio.className = "ringEditTariff";
      radio.value = String(tariff);
      radio.checked = (model.tariff === tariff);
      radio.disabled = model.locked || model.oldest || ringEditor.saving || ringEditor.busy ||
                       ringEditConsumptionBlocked(snapshot, index) || !radioEnabled;
      radio.title = ringEditConsumptionBlocked(snapshot, index) ?
                    "the next older row is live/open and cannot be rewritten" :
                    (radioEnabled ? "select the register used for consumption edits" :
                     "the active contract uses T1 only");
      radio.addEventListener("change", () => ringEditTariffChanged(index, tariff));
      label.appendChild(radio);
      label.appendChild(document.createTextNode(tariff === 0 ? "T1" : "T2"));
      tariffCell.appendChild(label);
    });

    tr.appendChild(tariffCell);

    RING_EDIT_DIRECTIONS.forEach((direction) =>
    {
      tr.appendChild(ringEditInputCell(snapshot, index, direction, "totals", model, rowDraft,
                                       invalid));
    });

    RING_EDIT_DIRECTIONS.forEach((direction) =>
    {
      tr.appendChild(ringEditInputCell(snapshot, index, direction, "rates", model, rowDraft,
                                       invalid));
    });

    tbody.appendChild(tr);
  });

  let note = "";

  if (invalid.hard > 0)
  {
    note = " · " + invalid.hard + " issue(s) block Save";
  }
  else if (invalid.descent > 0)
  {
    note = " · " + invalid.descent + " descent issue(s) — Save will ask to confirm";
  }

  setRingEditState(snapshot.records.length + " " + RINGS[ring].unit +
                   (snapshot.records.length === 1 ? " record" : " records") + " loaded" +
                   (ringEditDirty() ? " — pending edits" : " — no pending edits") + note);
  ringEditApplyAnchorHint();

  if (ringEditor.confirmForce && ((invalid.hard > 0) || (invalid.descent === 0)))
  {
    ringEditor.confirmForce = false;
  }

  ringEditUpdateSaveButtons(invalid.hard);
}

function ringEditEdited(kind, index, direction, input)
{
  if (ringEditor.saving || ringEditor.busy)
  {
    return;
  }

  const snapshot = ringEditor.snapshot;
  const ring = snapshot.ring;
  const draft = ringEditDraft(ring);
  const record = snapshot.records[index];
  const rowDraft = ringEditDraftRow(draft, String(record.key), true);
  const target = (kind === "totals") ? rowDraft.totals : rowDraft.rates;
  const text = input.value;

  ringEditor.confirmForce = false;

  if (text.trim() === "")
  {
    delete target[direction];
  }
  else
  {
    const parsed = (kind === "totals") ? ringEditParseConsumption(text, ring) :
                                         ringEditParseRate(text);
    const model = ringEditModel(snapshot, index, rowDraft, ringEditor.plans);
    const original = (kind === "totals") ? model.originalTotals[direction] :
                                           model.originalRates[direction];
    const tolerance = (kind === "totals") ? 0.0005 : 0.00005;

    if ((parsed.invalid === null) && (Math.abs(parsed.value - original) < tolerance))
    {
      delete target[direction];
    }
    else
    {
      const cell = {text: text, value: parsed.value, invalid: parsed.invalid};

      if (kind === "rates")
      {
        cell.automatic = false;
      }

      target[direction] = cell;
    }
  }

  renderRingEditorTable();

  const restored = el.ringEditTable.querySelector(
      'input.ringEditInput[data-row="' + index + '"][data-kind="' + kind +
      '"][data-field="' + direction + '"]');

  if (restored !== null)
  {
    restored.focus();
    restored.setSelectionRange(restored.value.length, restored.value.length);
  }
}

function ringEditTariffChanged(index, tariff)
{
  if (ringEditor.saving || ringEditor.busy)
  {
    return;
  }

  const snapshot = ringEditor.snapshot;
  const ring = snapshot.ring;
  const draft = ringEditDraft(ring);
  const record = snapshot.records[index];
  const rowDraft = ringEditDraftRow(draft, String(record.key), true);
  const baseline = ringEditBaseline(snapshot, index);

  rowDraft.tariff = tariff;
  rowDraft.tariffEdited = (tariff !== ringEditDefaultTariff(baseline, ringEditor.plans));
  ringEditor.confirmForce = false;
  renderRingEditorTable();
}

function ringEditViewOpened()
{
  //-- Contract plans can change in Settings while this view is closed. Refresh
  //-- them on every entry so the T1/T2 radio editability follows the active
  //-- contract rather than a stale cached answer.
  ringEditor.plansLoaded = false;
  ringEditEnsurePlans();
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
// mockup's December .. November run) and compares every period with the
// same month 12 and 24 months before. Each month has three bars: prev. 24
// months on the left, prev. 12 months in the middle and this period on the
// right. Used bars stand above the zero line and returned bars below it;
// the gas panel draws the same three periods as lines. A comparison month
// the ring no longer retains leaves its column or line empty. Each panel
// has grid lines, y labels and rotated period labels; the label band reserves
// exactly the room the slanted text needs, so nothing is cut off and no dead
// space is left between the panels. Hovering the hours and days energy panel
// pops up one combined Import/Export chip per period (issue #77). The months
// view instead shows one Import, Export or Gas chip per hovered month. Its
// rows run from this month back two years, with right-aligned values (issue
// #128).
// The state line names the on-device API that serves the underlying ring
// records. Everything is drawn straight from the frame's numbers, nothing
// is interpreted. The toolbar radio group picks the presentation (see
// showPeriodGraphView): Graph draws the canvas above, Table lists the very
// same per-period amounts as a newest-first table (period, each quantity
// followed by its own money column — Import (kWh) and Import (€) and the
// electricity import tariff (amount ÷ kWh, four decimals), Export (kWh)
// and Export (€) and the electricity export tariff (amount ÷ kWh),
// Gas (m³) and Gas (€), the four-decimal Fixed costs (€)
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
// credit), Gas (the gas m³ times the gas tariff), Fixed costs (the network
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
  gas: "#007aff",
};

//-- The Months graph has its own single-hue ramps, so the Hours and Days
// graphs keep their existing colours. Each ramp runs from the oldest period
// (light) to this period (dark).
const MONTHS_GRAPH_COLORS =
{
  used: {twoYearsAgo: "#ff6b6b", previous: "#f03e3e", current: "#c92a2a"},
  returned: {twoYearsAgo: "#52b788", previous: "#2f9e44", current: "#237a3b"},
  gas: {twoYearsAgo: "#4dabf7", previous: "#007aff", current: "#1864ab"},
};

//-- The Months graph compares the same calendar month in three periods.
//-- The order is left to right: oldest period, previous year, this period.
const MONTHS_GRAPH_PERIODS =
[
  {key: "twoYearsAgo", steps: 24, label: "prev. 24 months",
   usedColor: MONTHS_GRAPH_COLORS.used.twoYearsAgo,
   returnedColor: MONTHS_GRAPH_COLORS.returned.twoYearsAgo,
   gasColor: MONTHS_GRAPH_COLORS.gas.twoYearsAgo},
  {key: "previous", steps: 12, label: "prev. 12 months",
   usedColor: MONTHS_GRAPH_COLORS.used.previous,
   returnedColor: MONTHS_GRAPH_COLORS.returned.previous,
   gasColor: MONTHS_GRAPH_COLORS.gas.previous},
  {key: "current", steps: 0, label: "this period",
   usedColor: MONTHS_GRAPH_COLORS.used.current,
   returnedColor: MONTHS_GRAPH_COLORS.returned.current,
   gasColor: MONTHS_GRAPH_COLORS.gas.current},
];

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

  if (viewId === "daysGraph")
  {
    el.daysGraphCostsWrap.hidden = !costsMode;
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

    if (costsMode && (viewId === "daysGraph"))
    {
      renderDaysCostsTables();
    }
    else if (costsMode)
    {
      renderMonthsCostsTable();
    }
    else
    {
      renderPeriodGraphTable(viewId);
    }
    return;
  }

  //-- The months view plots the newest twelve only, each with the same
  // month 12 and 24 months back; the state line names the drawn groups.
  const plotted = periodGraphWindow(viewId, graph.records).length;

  setPeriodGraphState(viewId, plotted + " " + config.unitWord + "(s) plotted" +
                              ((viewId === "monthsGraph")
                               ? ", showing prev. 24 months, prev. 12 months and this period"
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
// EUR amount the ring stores), the Fixed costs (€) column of the prorated network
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
    const cells = [
      periodMarkedLabel(periodGraphTableLabel(config.ring, record.key), record),
      (typeof record.used === "number") ? record.used.toFixed(3) : "-",
      graphCellNumber(costs.electra, 2),
      graphCellNumber(periodTariffEuroPerKwh(record.ti, record.used), 4),
      (typeof record.returned === "number") ? record.returned.toFixed(3) : "-",
      graphCellNumber(costs.exported, 2),
      graphCellNumber(periodTariffEuroPerKwh(record.te, record.returned), 4),
      (typeof record.gas === "number") ? record.gas.toFixed(3) : "-",
      graphCellNumber(costs.gas, 2),
      graphCellNumber(costs.netw, 2),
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

// The record used by the Months Table and Costs presentations: the ring
// entry of the same month one year back (the YYMM key minus a hundred, so
// 2611 pairs with 2511), or null when the ring no longer retains that
// month. The lookup runs over all retained records, not just the drawn
// window: the year-ago months live outside the newest twelve. The graph has
// its own 12- and 24-month lookup below so these presentations stay unchanged.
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

//-- Graph-only lookup for a calendar month a number of months back. The
// Months Table and Costs presentations keep using periodYearAgoRecordByKey
// above, so their two-year comparison is deliberately unchanged.
function periodGraphBackRecordByKey(records, key, steps)
{
  const backKey = monthsKeyBack(key, steps);

  if (backKey === 0)
  {
    return null;
  }

  return records.find((candidate) => Number(candidate.key) === backKey) || null;
}

//-- The three graph columns in left-to-right order. A missing comparison
// record is represented by null and leaves its column empty.
function monthsGraphSeries(records, record)
{
  return MONTHS_GRAPH_PERIODS.map((period) =>
  {
    return {
      period: period,
      record: (period.steps === 0) ? record :
              periodGraphBackRecordByKey(records, record.key, period.steps),
    };
  });
}

//-- Months tooltip rows carry the calendar month of each comparison, with the
// current month first and the previous two years below it.
function monthsGraphTipDate(key)
{
  const parts = monthsTableParts(key);

  return parts === null ? String(key) : parts.monthName + "-" + parts.yearLabel;
}

function monthsGraphTipLines(series, anchorKey, field, unit)
{
  const ordered = series.slice().sort((left, right) => left.period.steps - right.period.steps);
  const dates = ordered.map((entry) =>
  {
    const key = (entry.period.steps === 0) ? anchorKey : monthsKeyBack(anchorKey, entry.period.steps);

    return monthsGraphTipDate(key || anchorKey);
  });
  const values = ordered.map((entry) =>
  {
    return entry.record ? ((entry.record[field] || 0).toFixed(3) + " " + unit) : "-";
  });
  const labelWidth = Math.max.apply(null, dates.map((date) => date.length));
  const valueWidth = Math.max.apply(null, values.map((value) => value.length));

  return dates.map((date, index) =>
  {
    return date.padEnd(labelWidth) + "  " + values[index].padStart(valueWidth);
  });
}

function monthsGraphLegendEntries(direction)
{
  const word = (direction === "used") ? "Import" : ((direction === "returned") ? "Export" : "Gas");

  return MONTHS_GRAPH_PERIODS.map((period) =>
  {
    return {color: period[direction + "Color"], label: word + " (" + period.label + ")"};
  });
}

//-- Shared geometry for the three bars. Keeping the calculation in one place
// keeps the drawing consistent when the group width changes.
function monthsGraphBarGeometry(slot, centre)
{
  //-- Three bars stay at most 24 px wide with a 2 px surface gap between
  // them; the group remains centred in its month slot.
  const groupWidth = Math.min(Math.max(7, slot * 0.85), 76);
  const barWidth = Math.max(1, Math.min(24, (groupWidth - 4) / 3));

  return {leftX: centre - groupWidth / 2, barWidth: barWidth, gap: 2};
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
      if (entry.title)
      {
        cell.title = entry.title;
      }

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

// The period's applied fixed costs in EUR (the Fixed costs column): the amount
// the ring stores with the record, or null when the record carries none.
function monthsNetworkCostsEuro(record)
{
  return ((typeof record.nc === "number") && Number.isFinite(record.nc)) ? record.nc : null;
}

// The days ring key (YYMMDD) `days` calendar days before `key`.
function daysKeyBack(key, days)
{
  const value = Number(key);
  const date = new Date(Date.UTC(2000 + Math.floor(value / 10000),
                                 (Math.floor(value / 100) % 100) - 1, (value % 100) - days));

  return ((date.getUTCFullYear() % 100) * 10000) + ((date.getUTCMonth() + 1) * 100) +
         date.getUTCDate();
}

// The Days Costs layout: the newest record is the current day, then the seven
// days before it and the seven before those. Entries are picked by date, so a
// missing day stays in its place (record null) and row n of both weeks is the
// same weekday.
function daysCostsLayout(records)
{
  if (records.length === 0)
  {
    return null;
  }

  const byKey = new Map(records.map((record) => [Number(record.key), record]));
  const today = Number(records[records.length - 1].key);
  const entry = (back) =>
  {
    const key = daysKeyBack(today, back);

    return {key: key, record: byKey.get(key) || null};
  };
  const week = (first) => [0, 1, 2, 3, 4, 5, 6].map((index) => entry(first + index));

  return {today: entry(0), recent: week(1), previous: week(8)};
}

// The Days view's Costs presentation: the money rule of periodCostsOf, with
// the export credit netted into Electricity.
function renderDaysCostsTables()
{
  const layout = daysCostsLayout(periodGraphs.daysGraph.records);

  if (layout === null)
  {
    return;
  }

  const fill = (table, entries) =>
  {
    const tbody = table.tBodies[0];

    tbody.textContent = "";
    entries.forEach((entry) =>
    {
      const label = periodGraphTableLabel("days", entry.key)
                      .replace(/^(\w{3})\w* (\d\d-\d\d)-\d{4}$/, "$1 $2");
      const costs = (entry.record === null) ? null : periodCostsOf(entry.record);

      appendGraphTableRow(tbody, [
        (entry.record === null) ? label : periodMarkedLabel(label, entry.record),
        graphCellEuro(costs && monthsEnergyEuro(costs)),
        graphCellEuro(costs && costs.gas),
        graphCellEuro(costs && costs.netw),
        {text: graphCellEuro(costs && costs.total), cls: "valueNumeric daysCostsTotal"},
      ]);
    });
  };

  fill(el.daysCostsToday, [layout.today]);
  fill(el.daysCostsRecent, layout.recent);
  fill(el.daysCostsPrevious, layout.previous);
}

// Marks a period whose amounts are incomplete or came from the dynamic feed.
function periodMarkedLabel(text, record)
{
  const unpriced = (record.unpriced === true);
  const dynamic = (record.dyn === true);
  const titles = [];

  if (unpriced)
  {
    titles.push("Part of this period had no price: the amounts are incomplete");
  }

  if (dynamic)
  {
    titles.push("Dynamic tariffs were used");
  }

  return {text: text + (unpriced ? " ⚠" : "") + (dynamic ? " ⚡" : ""),
          title: titles.join(". "), cls: ""};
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

    if (costs.total === null)
    {
      continue;
    }

    sum += costs.total;
    count++;
  }

  return (count > 0) ? (sum / count) : null;
}

// Says when the average rests on fewer than twelve complete months ("" when
// it does not).
function monthsAverageNote(records)
{
  if (records.length === 0)
  {
    return "";
  }

  const openKey = Number(records[records.length - 1].key);
  let count = 0;
  let unpriced = 0;

  for (let step = 1; step <= MONTHS_AVERAGE_WINDOW; step++)
  {
    const key = monthsKeyBack(openKey, step);
    const match = records.find((candidate) => Number(candidate.key) === key);

    if ((key !== 0) && match && (periodCostsOf(match).total !== null))
    {
      count++;
      unpriced += (match.unpriced === true) ? 1 : 0;
    }
  }

  if ((count === MONTHS_AVERAGE_WINDOW) && (unpriced === 0))
  {
    return "";
  }

  return "Incomplete: " + count + " of " + MONTHS_AVERAGE_WINDOW + " months" +
         (unpriced ? (", " + unpriced + " with unpriced use") : "");
}

// The months view's Costs presentation, laid out after the old
// DSMRlogger32 costs page (assets/DSMR32costsView.png): per drawn month
// the money amounts, each the EUR figure the ring stores with the record
// — Energy (the import and export amounts added together:
// the used kWh against the import tariff minus the returned kWh against
// the export tariff), Gas (the gas m³ times the gas tariff), Fixed costs (the
// network and transport amount the ring stores with the record, the
// Settings month amount as it was when the record was written) and their
// bold euro-signed Total (Energy plus Gas plus Fixed costs, from the shared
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
    // Energy, Gas, Fixed costs and the bold euro-signed Total (Energy plus Gas
    // plus Fixed costs), then the same five columns of the year-ago partner.
    appendGraphTableRow(tbody,
    [
      periodMarkedLabel(parts.monthName, record),
      parts.yearLabel,
      graphCellNumber(monthsEnergyEuro(costs), 2),
      graphCellNumber(costs.gas, 2),
      graphCellNumber(costs.netw, 2),
      {text: graphCellEuro(costs.total), cls: "valueNumeric graphMoneyTotal"},
      previous ? periodMarkedLabel(parts.yearAgoLabel, previous) : parts.yearAgoLabel,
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
    {text: "Average monthly amount", colspan: 4},
    {text: graphCellAverage(precedingAverage) + (monthsAverageNote(records) ? " *" : ""),
     title: monthsAverageNote(records), cls: "valueNumeric graphMoneyTotal"},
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

// Months view: every drawn period stands as one group of three bars. The
// left bar is 24 months back (light red used, light green returned), the
// middle bar is 12 months back (red used, green returned), and the right bar
// is this period (dark red used, dark green returned). All partners are
// looked up among all retained records, not just the drawn window. A missing
// comparison month leaves its column empty.
function drawPeriodBarsMonths(ctx, drawn, records, slot, plotLeft, yOfEnergy)
{
  const zeroY = yOfEnergy(0);

  drawn.forEach((record, index) =>
  {
    const centre = plotLeft + (index + 0.5) * slot;
    const geometry = monthsGraphBarGeometry(slot, centre);
    const series = monthsGraphSeries(records, record);

    series.forEach((entry, periodIndex) =>
    {
      const x = geometry.leftX + periodIndex * (geometry.barWidth + geometry.gap);
      const bars =
      [
        {value: entry.record ? (entry.record.used || 0) : 0,
         color: entry.period.usedColor, above: true},
        {value: entry.record ? (entry.record.returned || 0) : 0,
         color: entry.period.returnedColor, above: false},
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
        ctx.fillRect(x, top, geometry.barWidth, bottom - top);
        ctx.globalAlpha = 1;
      });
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

    //-- The months view adds the 12- and 24-month comparison bars and gas
    // lines (outside the drawn window): their amounts have to be on the
    // scales too or they would tower over the panels.
    if (paired)
    {
      monthsGraphSeries(records, record).forEach((entry) =>
      {
        if (entry.record !== null)
        {
          maxUsed = Math.max(maxUsed, entry.record.used || 0);
          maxReturned = Math.max(maxReturned, entry.record.returned || 0);
          maxGas = Math.max(maxGas, entry.record.gas || 0);
        }
      });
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
                                        ? monthsGraphLegendEntries("used").concat(
                                              monthsGraphLegendEntries("returned"))
                                        : [{color: GRAPH_COLORS.used, label: "Import"},
                                           {color: GRAPH_COLORS.returned, label: "Export"}],
                                        plotLeft, plotWidth);

  const energyLabelEvery = graphTimeLabelEvery(ctx, drawn,
                      (record) => periodGraphLabel(config.ring, record.key), slot);

  drawGraphTimeGuides(ctx, drawn, panel1, energyLabelEvery, slot, plotLeft);

  if (paired)
  {
    drawPeriodBarsMonths(ctx, drawn, records, slot, plotLeft, yOfEnergy);
  }
  else
  {
    drawPeriodBars(ctx, drawn, slot, plotLeft, yOfEnergy);
  }

  drawGraphTimeLabels(ctx, drawn, panel1, energyLabelEvery, slot, plotLeft,
                      (record) => periodGraphLabel(config.ring, record.key));

  //-- Lower panel: the gas m³ per period as lines. The months view draws
  // the 24-month, 12-month and current periods in that order.
  const yOfGas = drawGraphPanelFrame(ctx, panel2, gasStep, gasMax, 0, "m³",
                                     paired
                                     ? monthsGraphLegendEntries("gas")
                                     : [{color: GRAPH_COLORS.gas, label: "Gas"}],
                                     plotLeft, plotWidth);

  drawGraphTimeGuides(ctx, drawn, panel2, energyLabelEvery, slot, plotLeft);

  if (drawn.length > 0)
  {
    if (paired)
    {
      MONTHS_GRAPH_PERIODS.forEach((period, periodIndex) =>
      {
        drawGraphLine(ctx, drawn.map((record) =>
        {
          const entry = monthsGraphSeries(records, record)[periodIndex];

          return entry.record ? (entry.record.gas || 0) : null;
        }), 0, slot, plotLeft, yOfGas, period.gasColor);
      });
    }
    else
    {
      drawGraphLine(ctx, drawn.map((record) => record.gas || 0), 0, slot, plotLeft, yOfGas,
                    GRAPH_COLORS.gas);
    }
  }

  drawGraphTimeLabels(ctx, drawn, panel2, energyLabelEvery, slot, plotLeft,
                      (record) => periodGraphLabel(config.ring, record.key));

  graph.layout =
  {
    records: drawn,
    //-- All retained records behind the drawn window: the months view looks
    // up each group's 12- and 24-month partners here.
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

// Hover popups use the same chip style as the power history popup. Hours and
// days show their combined Import/Export chip for the hovered period and a gas
// chip over the lower panel. The months view shows one combined Import, Export
// or Gas chip per hovered month: the title names only the direction, followed
// by this month and the previous two years with right-aligned values. No
// individual bar or gas line gets its own tooltip (issue #128). Chips stay
// inside the plot.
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

    // The months view uses one combined chip per direction and panel: each
    // chip lists this month and the previous two years with aligned values.
    // The hours and days views keep their two energy chips plus one combined
    // chip (issue #77) and a single gas chip.
    const series = paired
                   ? [["used", "tipMonthsUsed"], ["returned", "tipMonthsReturned"],
                      ["gas", "tipMonthsGas"]]
                   : [["used", "tipUsed"], ["returned", "tipReturned"],
                      ["combined", "tipBoth"], ["gas", "tipGas"]];

    series.forEach((entry) =>
    {
      const tip = document.createElement("div");
      tip.className = "hoursGraphTooltip " + entry[1];
      tip.hidden = true;

      //-- Combined chips carry several lines: the chip style collapses
      // newlines otherwise, so they keep their own pre face like the Actual
      // view's chip.
      if (paired || (entry[0] === "combined"))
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
  const monthsSeries = paired ? monthsGraphSeries(layout.allRecords, record) : null;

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
    if (paired)
    {
      // One gas chip per hovered month, with the current month and the two
      // earlier years. Missing comparison records stay visible as a dash.
      const lines = monthsGraphTipLines(monthsSeries, record.key, "gas", "m³");

      tips.gas.textContent = ["Gas"].concat(lines).join("\n");
      place(tips.gas, layout.panelGas.y + 2, centre);
      return;
    }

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

  // Months view: one Import or Export chip per hovered month. The chip lists
  // all three comparison periods, regardless of which bar the cursor is on.
  const isUsed = (graph.hoverY < layout.yOfEnergy(0));
  const field = isUsed ? "used" : "returned";
  const direction = isUsed ? "Import" : "Export";
  const tip = isUsed ? tips.used : tips.returned;
  const lines = monthsGraphTipLines(monthsSeries, record.key, field, "kWh");

  tip.textContent = [direction].concat(lines).join("\n");

  // Four lines need room for the title and three values. Ride above the
  // tallest Import bar or below the tallest Export bar, clamped to the panel.
  const values = monthsSeries.map((entry) => entry.record ? (entry.record[field] || 0) : 0);
  const maxValue = Math.max.apply(null, values);
  const chipHeight = 74;
  const chipTop = isUsed
                ? Math.max(energy.y + 2,
                           Math.min(layout.yOfEnergy(maxValue) - chipHeight - 2,
                                    energy.y + energy.height - chipHeight - 2))
                : Math.max(energy.y + 2,
                           Math.min(layout.yOfEnergy(-maxValue) + 3,
                                    energy.y + energy.height - chipHeight - 2));

  place(tip, chipTop, centre);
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
  addStatusRow(tbody, "core dump", status.coredumpText);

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
// The graph's lighter reference lines need the contract prices, so the
// view asks for the config frame as well (state.config rides along and the
// Settings view refreshes it the same way). Plain HTTP like the API view:
// no WebSocket command answers the schedule itself.
function refreshTariffs()
{
  setTariffsState("Reading the tariff schedule from /api/v3/tariffs...");

  //-- The graph draws the contract prices (Tariff 1/2 Delivered,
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
// over and the contract prices take over — the graph then rides them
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
// last interval's end; in that ended state the graph keeps the contract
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

    //-- Once the dynamic schedule is over the graph keeps the contract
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
                    " per kWh (import and export) and per m³ (gas) · the contract prices" +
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
//-- red/green/blue of the period graphs, the contract prices the same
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
  // stored end) the graph rides the contract prices alone: the expired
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
  closeCustomSelectMenus();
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
  initializeCustomSelects();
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

  el.contractAdd.addEventListener("click", contractAddClicked);
  el.contractSaveRevision.addEventListener("click", contractEditorSave);
  el.contractCancelRevision.addEventListener("click", () =>
  {
    contractCloseEditor();
    contractMessage("");
  });
  el.contractImport.addEventListener("click", () => el.contractImportFile.click());
  el.contractImportFile.addEventListener("change", contractImport);
  //-- Enter in the editor must not submit the settings form.
  el.contractEditor.addEventListener("keydown", (event) =>
  {
    if ((event.key === "Enter") && (event.target.tagName === "INPUT"))
    {
      event.preventDefault();
    }
  });
  el.contractValidate.addEventListener("click", contractValidate);
  el.contractDownload.addEventListener("click", contractDownload);
  el.contractReviewDownload.addEventListener("click", contractReviewDownload);
  el.contractReviewDismiss.addEventListener("click", () => contractReviewResolve("dismiss"));
  el.contractReviewAccept.addEventListener("click", () => contractReviewResolve("accept"));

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

  // [Add Tariffs] fills the editable unit rates of records that store no
  // tariff amounts, using the current prices of the energy contract.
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
