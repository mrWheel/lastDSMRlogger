# lastDSMRlogger
<!--
fileVersion: [150] - 28-12-2026 - 11:37

Buildnumber: 135
ring_file_store 0.1.4 (registry dependency and cache fix)
1497b15 (Bump parserDSMR to 0.10.0: undeclared M-Bus channels decode)
Last update-date: 2026-12-30
-->
**Read your smart meter with plain, off-the-shelf hardware.** lastDSMRlogger
is an ESP-IDF application for the ESP32-S3 that reads P1 telegrams from the
meter's P1 port, decodes them through
[parserDSMR](https://github.com/mrWheel/parserDSMR) — a parser that knows the
telegram structure of the smart meters used in all the countries that deploy
them — and makes the result available everywhere you want it: live on the
device's own TFT panel, in a single-page web application on your local
network, on an MQTT broker and through a plain HTTP/JSON API. It keeps a
long-term history of your consumption and production, values every minute
against the dynamic tariffs your supplier publishes, and lets you inspect,
export and even correct that history from the browser. No cloud and no
external service: everything runs on the device and on your local network.

Earlier DSMR projects from mrWheel — such as DSMRlogger32 — were built around
specially developed PCBs. lastDSMRlogger deliberately turns that around and
runs on standard hardware. Either:

- the **TFT LCD Display EC11 Piggyback Board v3** — an off-the-shelf ESP32-S3
  board with display, rotary encoder and buttons — which drives the on-device
  panel as well as all network services; or
- a **plain ESP32-S3 development board without display**, to which the
  specially developed **RJ12 P1 interface board** is attached with three
  soldered wires (wiring in section 4); the logger then serves everything
  over the network only.

<div align="center">
<img src="./assets/images/RJ12board_top.png" width="50%">
</div>

<div align="center">
<img src="./assets/images/RJ12board_back.png" width="50%">
</div>

What the logger offers, in short — every topic is covered in its own section:

- **Single-page web application** — thirteen views (Settings, Telegrams, Phase
  Load, Show RingFile, Events, Edit, Hours/Days/Months Graph, Actual Graph, Status,
  Tariffs and API), iOS-style, served by the device itself (section 6);
- **HTTP API and WebSocket** — everything the console and the SPA show is
  also a plain GET under `/api/v3/`, listed live by the device (section 6,
  *API — standard data calls*);
- **Telnet console** — an operator console on port 23 with tab completion,
  confirmation prompts and the volume maintenance commands (section 6);
- **SMB file share** — the storage volume published read/write as the guest
  share `DSMRLOGGER`, so files reach the device without reflashing
  (section 6);
- **MQTT** — the newest accepted telegram published on an interval, the
  dynamic tariff schedule subscribed retained (section 6);
- **Contract pricing** — every minute of use valued against the energy
  contract (`energyContract.ini`, dated revisions), or against the dynamic
  tariff feed while **Dynamic Tariffs** is on; recurring costs accrue into the
  Fixed costs column (section 6, `contractPricing.md`, `dynamicPricing.md`,
  `how2GetTariffs.md`, examples in `examples/`);
- **Meter store and history editor** — three ring files (hours, days,
  months) with `ring2csv` and exact-API-JSON `ring2json` exports and `populate`
  import from CSV or JSON, plus an in-browser editor (the **Edit** view header
  marks it experimental) that repairs keys and consumption in one durable
  transaction; monthly rings are resized and backfilled to 37 periods without
  discarding retained history, and added periods remain editable through the
  normal row rules; while the ring is written its **Save** raises a *Saving in
  progress...* popup that lifts when the save answer lands (section 6);
- **On-device TFT panel** — fourteen user screens (watt bars, per-minute
  import/export history, per-phase import/export with live price boxes,
  system info and the scrolling log of **serious events only** — state
  transitions, diagnostics, Wi-Fi/MQTT link changes, web/telnet control
  events, boots/restarts and real storage errors; panel and web navigation
  and button events are not logged). The newest line stays at the bottom
  row, older ones shift up one row per new line, and each serious
  notification is drawn on one truncated line. The 100 newest events also
  persist in `events.rfs` across reboots; a per-telegram line is not logged,
  and the accepted counter rides the status row of every screen. Browsed
  with the rotary encoder; piggyback-board mode only (section 6);
- **OTA firmware upload** — push a fresh build over the local network, no
  screwdriver needed (section 2);
- **Wi-Fi provisioning and recovery** — captive-portal first boot and a
  self-healing station link (section 5, `recoveryWiFi.md`).

Configuration lives in NVS and survives a power cycle; the recent telegram
history sits in RAM and the long-term meter history in three LittleFS ring
files on the device. Serious events are retained separately in `events.rfs`
(100 records with timestamp, subsystem and reason). Boot events include the reset
cause for each CPU where the ROM exposes it. The current SMB component
exposes no file-action callback, so SMB uploads, downloads, deletes and
renames are not yet included in that persistent event set.

## 1. Project layout

|Path                              |Role                                                                                   |
|----------------------------------|---------------------------------------------------------------------------------------|
|`main/`                           |Application entry, NVS init, Wi-Fi provisioner and recovery manager task, board bring-up, SMB share, SNTP, mDNS and the OTA upload listener |
|`components/logger_settings/`     |Versioned NVS settings service, validation against parser profiles, data source and interval rules, telnet ini export/import |
|`components/logger_receiver/`     |Receive task ownership of UART adapter + parser, diagnostics, RAM telegram history, power history, UART0 TX forwarding, test-data generator |
|`components/logger_store/`        |Meter store: three LittleFS ring files (hours, days, months), snapshot task, ring2csv/ring2json/populate, ring editor transactions |
|`components/logger_events/`       |Persistent serious-event ring (`events.rfs`, 100 records), single writer task and panel notifications |
|`components/logger_web/`          |esp_http_server: SPA assets, JSON API under `/api/v3/` and the WebSocket transport     |
|`components/logger_tariffs/`      |Dynamic electricity tariffs: JSON validation, atomic merge, LittleFS persistence (`tariffs.dat`), aggregation, per-minute tariff calculator |
|`components/logger_mqtt/`         |MQTT client: telegram publication and the retained tariff subscription                 |
|`components/logger_telnet/`       |Telnet console on port 23: operator commands plus the verbose event channel            |
|`components/logger_control/`      |Per-channel control slots (one web page, one telnet session), console event lines and the verbose-level serial mirror |
|`components/logger_board/`        |On-device TFT panels (power, tariff and system screens) plus boot debug lines through the esp32_s3_piggyback component |
|`components/esp32_s3_piggyback/`  |Board component from mrWheel — the one third-party dependency vendored here because it is not published in the ESP Component Registry (pinned, see section 3) |
|`managed_components/`             |Every registry dependency, resolved at configure time: parserDSMR, ring_file_store, littlefs, smb_server, mqtt, cjson, mdns, esp-idf-wifi-provisioner, ota_upload (see section 3) |

## 2. Build, flash, monitor

Activate ESP-IDF 6.0.2 first (the ESP-IDF exports script is provided by the
installer):

```
source "$HOME/.espressif/tools/activate_idf_v6.0.2.sh"
```

Normal build path:

```
idf.py set-target esp32s3
idf.py build
idf.py -p PORT flash monitor
```

### OTA firmware upload over the local network

The partition table carries two app slots (`ota_0` 0x3D0000 and `ota_1`
0x3C0000 bytes, against the current ~2.7 MB image: about 30% free), so a new firmware can
be pushed over the network without opening the enclosure. Once the station
has an address the device opens a TCP listener (default port 3232, through
the registry component `mrwheel/ota_upload`) and advertises it as
`_esp-ota._tcp` under the stored hostname.

The push comes from the component repository's host tool, installed once
into the same Python environment that runs `idf.py`:

```
git clone https://github.com/mrWheel/ota_upload.git
python -m pip install -e ./ota_upload/host_tools
```

Then, from this project with a fresh build:

```
idf.py build
idf.py ota --host <hostname>.local
```

(`<hostname>` is the Network group's hostname, e.g. `lastlogger`; an IP
address works too.) Before the write begins the device synchronises the
meter store (bounded at 10 s, like the telnet `restart`); it then writes
the inactive slot, validates the image with the ESP-IDF OTA APIs and
reboots into it. A refused push (bad protocol, oversized or invalid image)
leaves the running firmware bootable.

The protocol is unencrypted and unauthenticated: keep the OTA port on a
trusted local network only.

### Crash dumps

A panic (bad memory access, failed assert, `abort()`, stack overflow,
interrupt watchdog) writes a core dump in ELF format into the 64 KiB
`coredump` partition. The newest crash replaces the older dump. A task
watchdog warning does not panic and therefore leaves no dump.

**Devices installed before this release need one flash over USB** (`idf.py
-p PORT flash`, or the web flasher with *Flash Firmware* on and both
*Filesystem* and *Erase all flash* off): an OTA push never changes the
partition table. Settings and the storage volume keep their place. Until
then the firmware runs as before and reports `core dump : no partition`.

A stack overflow that jumps far past its stack can damage memory before the
guard catches it; such a crash may leave no dump (the event log then says
`crash left no new dump`, or only shows the restart).

After a crash:

- the event log (`events`, the Events view, `GET /api/v3/events`) carries the
  crashed task, the panic text or exception cause, the program counter, the
  backtrace addresses and the leading part of the ELF hash of the build. No
  memory contents, so no passwords, go into these records;
- `status` and the Status view report that a dump is stored;
- the dump itself is served by `GET /api/v3/coredump`.

**The dump holds RAM, so it can contain the Wi-Fi and MQTT passwords**, and
it is served without authentication, like the OTA port and the SMB share:
trusted local network only, and do not attach a dump to a public issue.

#### Crash files on the storage volume

A new dump is also written as readable text in the root of the volume, so it
can be fetched over the SMB share or read with `filesystem show`:

|File              |Contents                  |
|------------------|--------------------------|
|`crashLog.txt`    |the newest crash          |
|`crashLog-1.txt`  |the crash before that     |
|`crashLog-2.txt`  |the oldest one kept       |

A log names the crashed task, the panic text or exception cause, the program
counter and backtrace, the ELF hash and firmware version, the reset reason,
the date it was recorded and the last 20 events from before the crash. It holds
no memory contents. A crash that left no new dump writes no log; a crash loop
can fill all three with the same fault.

**Settings → Coredump → Save last coredump** (off by default) also keeps the
newest raw dump as `coredump.bin`; switching it off deletes the file. The file
takes up to 64 KiB of the 256 KiB volume and is left out when that would leave
less than 32 KiB free. **It can contain the Wi-Fi and MQTT passwords and the
SMB share is open to guests.** The telnet settings ini carries the switch as
`saveLastCoredump` in `[coredump]`.

The blob of stored settings grew with this switch. Firmware from before it,
installed again, does not accept the newer blob and waits for a new
configuration: run `settings save` first if you may go back.

Decode it with the `.elf` of the exact build that crashed:

```
curl -o coredump.bin http://<hostname>.local/api/v3/coredump
esp-coredump info_corefile --core coredump.bin --core-format raw path/to/lastDSMRlogger.elf
```

`createProjectStructure.py` keeps the ELF of every release in
`elfArchive/<version>/`; for a development build keep
`build/lastDSMRlogger.elf` next to the image you flashed. The event record
`elf <hash> (this build)` / `(other build)` tells whether the running build is
the one that crashed.

## 3. Dependencies and pinned revisions

|Dependency                |Source                                                                                                     |Pin                                                          |
|--------------------------|-----------------------------------------------------------------------------------------------------------|-------------------------------------------------------------|
|parserDSMR                |ESP Component Registry `mrwheel/parserdsmr`, published from `https://github.com/mrWheel/parserDSMR`           |`^0.10.0` — added with `idf.py add-dependency "mrwheel/parserDSMR^0.10.0"` (registry names are lowercase; the `REQUIRES` name and the console `version` command report the lowercase `parserdsmr`) |
|esp32_s3_piggyback        |`https://github.com/mrWheel/esp32-s3-Piggyback`, component directory `components/esp32_s3_piggyback`       |component version `v1.7.4` (the `PROG_VERSION` string in `esp32_s3_piggyback.c`), vendored under `components/` — the only dependency not taken from the registry (see below); its text engine adds the registry dependency `espressif/freetype ==2.15.0` |
|esp-idf-wifi-provisioner  |ESP Component Registry `michmich/esp-idf-wifi-provisioner`                                                  |version `0.4.0` (upstream commit `2c7aaa6aa0e319a429186ee470e137b8579f632f`) |
|ring_file_store           |ESP Component Registry `mrwheel/ring_file_store`                                                            |`^0.1.4` |
|littlefs                  |ESP Component Registry `joltwallet/littlefs`                                                                |`^1.23.1` |
|smb_server                |ESP Component Registry `mrwheel/smb_server`                                                                 |`^0.4.0` (GPL-3.0, guest-only read/write SMB2/SMB3 file server) |
|mqtt                      |ESP Component Registry `espressif/mqtt`                                                                     |`^1.1.0` (MQTT client for telegram publication and the tariff subscription) |
|cjson                     |ESP Component Registry `espressif/cjson`                                                                    |`^1.7.19` (tariff document parsing) |
|mdns                      |ESP Component Registry `espressif/mdns`                                                                     |`^1.15.1` (hostname and `_http._tcp` discovery on the local network) |
|ota_upload                |ESP Component Registry `mrwheel/ota_upload`                                                                 |`^1.0.0` (GPL-3.0, direct TCP firmware upload on the local network; the `idf.py ota` host tool ships in the component repository's `host_tools/`) |

parserDSMR is consumed as the ESP Component Registry release
`mrwheel/parserdsmr`, resolved into `managed_components/` by the component
manager at configure time. Add or bump it with:

```
idf.py add-dependency "mrwheel/parserDSMR^<version>"
```

The registry component name is lowercase: `idf.py add-dependency`
normalises `parserDSMR` to `parserdsmr`, `REQUIRES` must name the component
`parserdsmr`, and the console `version` command reports it under that name. No sibling
checkout is involved any more.

The raw byte view on `dsmrTelegramResult` (`rawBytes`/`rawLength`, the exact
accepted frame including every original line ending and trailer byte), the
UART overflow/framing error reporting in the adapter and the corrected phase
tables are part of the 0.9.2 release. The 0.10.0 release decodes the
profile-defined M-Bus fields on channels the application has not declared
(parserDSMR issue #1), so an M-Bus channel left on Auto logs its readings
instead of publishing them as unknown raw text. The 0.9.2 release exposes
`dsmrParserVersion()`; the application logs that version at boot and shows
it on the display's boot debug lines.

The profile phase tables publish the objects the meters really use and that
dsmr2Lib and the verified sample fixtures confirm — per-phase delivered kW on
`1-0:21/41/61.7.0`, per-phase returned kW on `1-0:22/42/62.7.0`, phase
current on `1-0:31/51/71.7.0` and phase voltage on `1-0:32/52/72.7.0`.

Why is the board component the only one under `components/`?
`esp32_s3_piggyback` is not published in the ESP Component Registry (yet),
so its sources are vendored under `components/esp32_s3_piggyback/` and
bumped by hand from `https://github.com/mrWheel/esp32-s3-Piggyback`. Its
manifest already carries the registry metadata (namespace `mrwheel`), so the
day the component appears in the registry, `idf.py add-dependency
"mrwheel/esp32_s3_piggyback^<version>"` replaces the vendored folder and it
moves to `managed_components/` like every other dependency.

The provisioner is resolved into `managed_components/` by the ESP-IDF
component manager at configure time.

## 4. Hardware and P1 wiring

The P1 link works in both directions. The meter's telegrams come in on the
**P1 RX** line, passing through a P1 interface board (the RJ12 board of the
introduction) that provides signal conditioning and a 3.3 V-compatible
signal at the ESP32-S3 input; every frame the logger reads in goes back out
on the **P1 TX** line as a byte-exact copy for a second consumer on the
same meter port (see *UART0 TX forwarding*). Both lines ride the fixed
UART0 pin pair.

|Signal                       |Connection                                                                                              |
|-----------------------------|--------------------------------------------------------------------------------------------------------|
|P1 RX (meter → logger)       |P1 interface output → **GPIO44** (the fixed UART0 RX pin; there is no pin selection)                    |
|P1 TX (logger → meter port)  |**GPIO43** (the fixed UART0 TX pin): every read-in frame is forwarded byte-for-byte here (see *UART0 TX forwarding*); the meter itself never needs our TX |
|P1 GND                       |P1 interface GND → board GND (common ground with the meter interface)                                   |
|P1 request                   |Externally enabled in this release (the meter's request line stays asserted)                            |
|Console                      |Native USB serial/JTAG (the `usbmodem` port used for flashing), never UART0                             |

The receiver always uses hardware UART0 on the fixed P1 pins RX GPIO44 and
TX GPIO43; the P1 port selection is no longer configurable. The console runs
on the native USB serial/JTAG peripheral so GPIO43/44 are free for P1. The board component
reserves the display (2, 4, 5, 11, 12, 15) and, for the panel views
described in section 6, the AUX button (1), the encoder (16/17) and the
unused encoder push button (6). The former J5 RX pin selection is
retired: P1 always uses the fixed UART0 pin pair 43/44.

RX polarity is a runtime setting in the SPA (Settings view → *P1 RX
polarity*): *Normal* reads the idle-high signal directly and *Inverted* flips
the receive line for interface boards that invert before the ESP32-S3. Both
polarity switches default to **Inverted** — the interface boards in use
invert the signal — so a fresh logger is set correctly out of the box; the
default only fills in what is not stored, a saved *Normal* stays *Normal*.
The choice is stored with the configuration and applied on the next receiver
start; the console confirms it with `P1 RX on UART0 gpio 44, polarity
...`. If a live source stays *awaiting data* and the monitor only shows
`diagnostic: size limit` or `diagnostic: inter-byte timeout`, the bytes are
arriving but are unreadable — a wrong RX polarity (or a baud/frame mismatch)
is the usual cause, so try the other switch position. The former build-time
Kconfig polarity choice is retired. The *P1 Tx polarity (Forwarding Data)*
toggle of the same Settings group picks the polarity of the copy that leaves
the TX pin during a forwarding burst (see *UART0 TX forwarding*).

## 5. Wi-Fi first-boot setup

1. Flash and monitor. On first boot (no stored credentials) the device opens
   the captive portal access point `dsmr-<last 3 hex bytes of the MAC>-Setup`
   (for example `dsmr-BBCCDD-Setup` for MAC `80:25:AA:BB:CC:DD`; open
   network) — one name per device, so two loggers in setup range stay
   distinguishable. The serial monitor states it straight away — a
   `WIFI SETUP: captive portal open` line at warning level, visible under
   the quiet default — and the board display shows the setup state, the
   access point to join and the address to open.
2. Connect a phone or laptop to that AP and open `http://192.168.4.1/`.
3. Submit your SSID and password. The device stores the credentials, joins
   the network and then **restarts itself** into the regular boot path with
   the stored credentials (the staged ring files reach storage first). After
   the restart the display shows the joined SSID and the assigned IP address
   as boot log lines — a line longer than the panel wraps onto the row below
   instead of being cut off — and the monitor prints it as well
   (`station joined '<SSID>' with IP <ip>`).
4. Open `http://<ip>/` on the local network.

With stored credentials the device connects directly and never opens the
portal. P1 reception keeps running while Wi-Fi is disconnected; after a
reconnect the web interface is reachable again without a reboot. To
re-provision, erase NVS: `idf.py -p PORT erase-flash` before flashing.

With several access points under one name the logger scans all channels, joins
the strongest one and retries it a few times before it tries a weaker one.

### 5.1 Keeping the connection up

A recovery manager in the Wi-Fi task owns the station link after the
provisioner's first join (design in `recoveryWiFi.md`): persistent station
and IP event handlers feed a queue that one task serialises. On a runtime
drop the station reconnects with exponential backoff (2 s first delay,
doubling to a 60 s cap, plus jitter); the backoff resets as soon as an
address is in hand again. The SPA server, the telnet console, the SMB share
and MQTT publication are re-armed through the same idempotent startup path
on every join (SNTP starts once per boot), so a duplicate signal can never
start a second anything. Association and IP assignment have separate 15 s deadlines: a
missing address is retried once through a DHCP re-request and then through a
fresh connection attempt. When attempts keep failing, the manager escalates
with a rate-limited adapter restart (at most one per 10 minutes, always
logged). The transitions worth watching are logged — drop with 802.11
reason, scheduled retry with attempt number and backoff, deadlines, the
adapter restart and the re-join line (`station joined '<SSID>' with IP
<ip>`). While the captive portal is up the provisioner owns the station and
the manager keeps reconnecting disabled; a boot while the AP is down
therefore ends in the portal, where joining the stored network again needs
the portal itself or a reboot once the AP is back.

How to find the IP: the serial monitor line above, or the DHCP client list of
your router for the host name `esp32-s3-<mac>`.

## 6. Web interface

The SPA is served by the device from the same origin as the API, with all
assets embedded in the firmware. No external service is required. All
dynamic data (status, telegram list, settings, details, raw frames) travels
over one WebSocket at `/ws`: the device pushes status every second and the
telegram list whenever a telegram was accepted, the browser sends
form-urlencoded commands, and raw telegram bytes arrive as a binary frame.
The HTTP API is versioned: the only surface is `/api/v3/` (see API below),
there are no unversioned `/api/` paths, so a future v4 can introduce its
own syntax without an unversioned layer beside it. The SPA opens with the
**Phase Load** view at every start and reload of the page. Embedded
assets are served with `Cache-Control: no-store` so a browser reload never
runs a stale `app.js` after a firmware update. The web server task runs on
a 10 KB stack: WebSocket command handling builds its JSON answers (string
builders plus `vsnprintf`) on that stack and the 4 KB default overflowed,
which previously killed the server and blanked the detail panes.

The interface uses an iOS/macOS look and feel (system fonts, translucent
header, grouped cards, an iOS blue accent, automatic light/dark mode). The
tab bar is an iOS-style segmented control built by `app.js` from the `VIEWS`
registry: adding a feature button takes one registry entry in `app.js`
(including its `group`), a matching `<section>` in `index.html`, and an
answer to the view's command on the device. The registry's `group` property
assigns every view to one of the two bars: the **logger bar** shows the
feature views (Telegrams, Phase Load, Hours, Days, Months, Actual, Status)
and ends with a **System** button, the **system bar** shows the settings views
(Settings, Show RingFile, Events, Edit, Tariffs, API), carries a **Restart**
action button and ends with a **Back** button.
Pressing System swaps to the system bar and opens its first view (Settings);
pressing Back swaps to the logger bar and restores the logger screen last
shown. Each
bar is named by a macOS-style leading caption left of the pills: **Logger:**
before the feature buttons and **System:** before the settings buttons.

The system bar's **Restart** button is an action, not a view: it asks the
device to synchronise the three ring files (`cmd=sync`) and, once the device
answers, opens a popup — *The ring files are synchronized. Restart the
device now?* — with an **Are you sure** button and a **Cancel** button
(`cmd=restart`, which synchronises the rings once more, bounded at 10 s,
and only then reboots, the same order as the telnet `restart`). [Cancel],
the dim overlay or Escape closes the popup without rebooting, and it also
closes when the web link drops; a cancelled or failed sync still offers the
restart, with the popup saying so.

- **Settings**: prefilled with the configuration currently stored in NVS and
  refilled after every save, so the form always shows the settings in force.
  The form is switched by a radio-style group bar — **P1 port**, **Display**,
  **M-Bus**, **MQTT**, **Network**, **Store**, **Tariffs** and **Contract** —
  the first seven the same groups the telnet settings ini writes; one
  **Save** button submits the whole configuration.
  A *Data source* toggle (iOS-style switch) switches between **Live data**
  (the fixed P1 input on UART0, GPIO43/44) and **Test data** (the internal
  generator); a *P1 RX polarity* toggle (iOS-style switch) selects **Normal**
  or **Inverted** reading of the live signal (ignored by the test generator);
  a *P1 Tx polarity (Forwarding Data)* toggle (iOS-style switch) selects
  **Normal** or **Inverted** for the copy each forwarding burst sends out
  on the UART0 TX pin (see *UART0 TX forwarding*);
  an **Interval** field in seconds sets how often a telegram is
  read: only one telegram is accepted per interval. The interval is
  validated by clamping — a value below 2 becomes 2 and a value above 600
  becomes 600 — so a save never fails over the interval alone. Country, protocol
  profile (human-readable label, stable ID persisted, kept separate from the
  version reported by the meter), and M-Bus channels 1–4 with Auto, Disabled
  or an explicit device type (gas, water, heat, cooling, electricity or
  other). All dropdowns are filled from the valid
  choices the device reports. A configuration that carries no channel-1
  selection yet (a fresh install, an ini import without the section)
  defaults channel 1 to gas and channels 2–4 to Auto: an undeclared
  channel is never decoded by the parser, so its readings — gas included
  — would never reach the rings; a stored selection, an explicit Auto
  included, always round-trips unchanged. A **Display** group holds the **Board display**
  toggle (**Piggyback board** / **No Display**), the **Display orientation**
  toggle (**Normal** / **Upside down**) and the **Display timeout
  (minutes)** field (1–60, default 10 — the backlight goes off that many
  minutes after the last physical button action); an **MQTT** group enters the broker IP/URL,
  broker port, user, password, top topic, **Client ID** (the device segment
  of the tariff topic and the id the broker sees; empty leaves the segment
  out) and **Sub topic** of the tariff topic (empty selects `newTariffs`)
  and the broadcast interval (the stored password is never shown by the
  device: the password field starts empty
  and a save only sends it when the operator typed a new one)
  (0 = no broadcast); a **Network** group enters the hostname and the fixed
  IP (only the last part — empty or 0 means plain DHCP); a **Meter store**
  group sets three **rfs Sync Interval** fields (minutes, 1–1440) — one per
  ring file: **hours.rfs** (default 10), **days.rfs** (default 60) and
  **months.rfs** (default 360) — the store task commits each ring's staged
  records at least this often and also when a new period opens (until then
  the newest values live in RAM, so a power loss can lose up to one interval
  of them), and the three spans behind the fields carry
  one system-wide LittleFS wear estimate: the sum of the three ring files'
  write rates (interval capped at the ring's period) over the volume's blocks, against
  the flash cycle rating (uniform wear assumed). The shortest interval
  dominates the wear of the whole system, so changing any interval moves
  all three estimates (a little);
  a **Tariffs** group carries the **Dynamic Tariffs** switch. All fixed
  prices and recurring costs live in the energy contract (the **Contract**
  group); the former price and network-cost settings were removed and are
  turned into the contract once, on the first start with this firmware
  (section *Migration to contract pricing*).
  A **Contract** group holds the revision manager: the active revision, the
  next change, the prices of this moment and a table of all revisions
  (Effective from/until, status) with **Edit** and **Delete**, plus **Add
  revision**, **Validate**, **Import .ini**, **Download .ini** and **Help**
  (English or Dutch). The editor has its own **Save** and **Cancel**; the
  settings **Save** is hidden on this group. Saving a setting elsewhere never
  touches the contract.

  *Prices.* Per channel: the dynamic price covering the moment when **Dynamic
  Tariffs** is on, else the active revision's rate (T1/T2 where configured),
  A tariff always applies: **Save** and import refuse a revision without a
  price for import, export or gas (0 is a price), and a dynamic plan needs a
  contract rate for the moments without a feed price. Zero and negative prices are prices. Revisions
  take effect by themselves at their local start time. Stored amounts are
  never recalculated; a row with use and no price is marked ⚠.

  *Editing and deleting.* A scheduled revision can be changed or deleted
  freely (it disappears; the previous one continues). A historical revision
  can be deleted once it ended at least one calendar year ago and leaves a
  *Removed* interval. The active revision and more recent history cannot be
  deleted. All deletion needs a synchronised clock. The same rule applies to
  an imported or loaded document that leaves revisions out (web Import, the
  migration's Accept, telnet `contract load`), which also may not move a
  started revision into the future. A file copied over `energyContract.ini`
  through the SMB share is not checked.

  *Recurring costs.* Daily or monthly charges of the revision in effect,
  negative credits included, prorated per local day or period, also without
  telegrams. 75.00 per month for 1–7 January and 44.08 for 8–31 January is
  51.06.

  *Examples.* [`examples/energyContract.single.ini`](examples/energyContract.single.ini)
  (one revision) and
  [`examples/energyContract.multi.ini`](examples/energyContract.multi.ini)
  (three dated revisions). Their values are illustrations, not supplier rates.

  *Migration to contract pricing.* The legacy settings (five prices, pending
  "effective from" changes, network amount) become the contract: revision R1
  holds the live values from the beginning of time, each pending change
  instant adds a revision, and the network amount is a monthly charge
  prorated by calendar days. A contract already on the device that bills
  something else is kept as `energyContract.imported.ini` and is only used
  after **Accept imported contract**. The retired values are also written to
  `premigration-settings.ini`; the NVS values are not changed.
- **Telegrams**: opens directly with the **decoded summary** of the newest
  accepted telegram; the read-only **scrolling log window** over the retained
  records was dropped from this view, so the sequence number, the **meter
  time of OBIS `0-0:1.0.0`** — the `YYMMDDHHMMSSW` stamp (for example
  `260208173738S`, `2026-02-08T17:37:38`) shown as `17:37:38`, `--:--:--`
  when the frame publishes no usable timestamp — the active profile, the
  meter-reported version and the CRC verdict ride along in the summary
  header line. The title row carries the button **Pause**, which
  freezes the shown record (new telegrams are then ignored) and **Show**,
  which returns to following the last telegram that was read in. Each record shows sequence, meter time, receive
  time (uptime since boot and age; once SNTP has set the clock the header
  also prints the device's wall clock),
  active profile, reported meter version, validation status, the decoded
  summary (parser-supplied values, units and timestamps; disabled channels
  omitted; a channel without a reading shows `(unavailable)` while a
  measured zero stays visible) and the raw frame shown as plain text with
  original line endings and trailer.
- **Phase Load**: a web replica of the on-device power panel, opening with a
  blue name bar that prints **Phase Load** left aligned and the
  telegram counter right aligned. One centre-zero bar per phase plus
  **Total** — consumption red to the left of centre, feed-in green to the
  right — on the very same scale ladder the display uses
  (100/200/400/800/1500/3000/6000/12000/18000 W, the device picks the step
  and sends it), each row carrying its current and voltage chips and its
  signed watt value centred above the bar with animated fills. Below
  the bars a vertical-bar history follows the total power across the last
  100 accepted measurements kept by the device (one sample per accepted
  telegram, so the history survives page reloads, reconnects and view
  switches): one centre-zero bar per telegram — consumption red growing
  upward, feed-in green hanging down — with a glowing dot on the newest
  value, drawn over very thin scale division lines every quarter step
  and a zero line. The view refreshes
  at least every five seconds, and every read interval when the interval
  is shorter: the device pushes the newest power frame the moment a
  telegram is accepted and the SPA polls `cmd=power` on its own timer as
  well. `GET /api/v3/power` serves the same JSON without WebSocket support.
- **Show RingFile**: the stored records of one on-device meter ring (hours,
  days or months; a radio group picks the ring, a Refresh button re-requests
  it), newest period first: one table row per stored period with the five
  meter counters (kWh and m³), the three tariff amounts (EUR) per
  direction of the energy — *Import* (what the used energy costs), *Export*
  (what the delivered-back energy earns) and *Gas* — fictional billing cents
  while no tariff calculator runs — and the stored *Fixed costs €* figure.
  `cmd=ringfile&ring=<period>` on the WebSocket, `GET /api/v3/ringfile` with
  the optional `?ring=` query serve the same JSON.
- **Events**: the complete persistent serious-event log from `GET /api/v3/events`.
  The SPA shows the newest event on top and the oldest at the bottom; the read-only
  API response remains oldest first for other clients. Each row shows the date/time,
  subsystem and reason (log line); the view uses the shared table styling and is
  read-only. It loads when opened and on **Refresh**, without a WebSocket command.
- **Hours Graph / Days Graph / Months Graph**: the usage overview of one
  meter ring (the months view styled after the `assets/MonthlyNew.png` and
  `assets/MonthlyOld.png` mockups): two stacked
  panels on one shared period axis (oldest period left, newest right). The
  upper panel carries bars for the used (red) and returned (green) kWh on a
  zero line with a centred legend; the lower panel a blue line of the gas
  m³ per period with its own legend. The months view draws the newest
  twelve months and compares every period with the same month 12 and 24
  months before: the used bars are light red prev. 24 months, red prev. 12
  months and dark red this period, left to right above the zero line; the
  returned bars use matching light green, green and dark green shades below
  it, and the gas panel draws the same three periods as blue lines. A
  comparison month the ring no longer retains leaves its column or line empty.
  Each panel has grid lines with y labels, a unit label and rotated period
  labels (hours `19-11 16:00`, days `Thursday 22-10`, months `November`,
  January carrying the year); the label band is sized to the slanted text,
  so nothing is cut off and no dead space survives between the panels.
  Hovering pops up chips on the energy and gas panels: the hours and days
  views show one combined chip per hovered period (issue #77) — the period
  label right aligned on the first line (`hh:mm` on hours, `dd-mm` on days)
  over the Import and the Export value of that period. The months view shows
  one combined chip per hovered month and direction (issue #128): the title
  is `Import`, `Export` or `Gas`; the following rows show this month and the
  previous two years as `<month>-<year>`, with right-aligned values from the
  corresponding bars/lines. Missing comparison records are shown as `-`. The
  state line names the API the records come from
  (`/api/v3/ringfile?ring=hours|days|months`). The device turns the retained
  cumulative counters into per-period differences
  (`cmd=graph&ring=<period>`, or `GET /api/v3/graph?ring=<period>`;
  `cmd=hoursgraph` remains as the hours spelling on the WebSocket):
  the oldest record has no predecessor and is left out, a counter reset is
  clamped to zero, a period that does not directly follow its retained
  predecessor (imported history ending in the past, periods aged out of the
  ring) is left out so the gap shows as a hole instead of one giant bar,
  and a Refresh button re-requests the series (switching to the view
  requests it too). Note the P1 telegram publishes energy counters only as
  totals — the days and months graphs therefore aggregate all three phases
  (the per-phase mockup bars are not derivable from stored data).
  A *Presentation:* radio group in each of the three views switches the
  same cached frame between presentations without asking the device again:
  **Graph** draws the panels described above, **Table** lists the same
  per-period amounts newest first. The Hours and Days tables show one row
  per retained period: period, then each electricity quantity followed by
  its own money column and the tariff that valued it — *Import (kWh)*,
  *Import (€)* and *Import (€/kWh)*, *Export (kWh)*, *Export (€)* and
  *Export (€/kWh)* — then *Gas (m³)*, *Gas (€)*, *Fixed costs (€)* and
  *Total (€)*. The money columns print the EUR amounts stored with the
  record (the tariff calculator valued every minute of the period against
  the tariff active at that instant); the two electricity tariff columns
  back-calculate what the period was valued with — stored amount ÷ kWh on
  four decimals: the contract price itself under a fixed tariff, the
  energy-weighted mean of the price intervals under a variable one, a dash
  when the direction saw no kWh. Every figure stands on its own row, these
  tables never
  carry a summed row. The months
  Table is the two-year comparison of the old DSMRlogger32 history page:
  the drawn twelve months, newest on top, grouped under
  *Import (kWh)*, *Export (kWh)* and *Gas (m³)* — each group showing this
  month and the same month one year back (a year the ring no longer retains
  shows dashes) —
  closing with a **Totals** row that sums the drawn rows column by column,
  a **Difference Import/Export** row that nets used against returned per
  year pair, and an **Average monthly usage** row (those nets and the gas
  totals divided by twelve). The
  days view has a third option **Costs** too (euros): the current, incomplete
  day on its own, below it the last 7 days beside the 7 days before them, so
  each row compares the same weekday, with the columns *Electricity* (import
  minus export credit), *Gas*, *Network and other* and *Grand total*; a day
  without a record shows dashes. The
  months view's third option **Costs** is the old costs page:
  per drawn month the *Energy* amount (the import EUR amount the ring
  stores with the record minus the stored export EUR amount — what the used
  energy cost, the delivered-back energy netted out as a credit), the
  *Gas* amount (the stored gas EUR
  amount), *Fixed costs* (the recurring contract costs accrued over the month)
  and their *Total* (Energy plus Gas plus Fixed costs — the rule the Hours and
  Days *Total (€)* columns, the API's `allin` and the CSV/JSON exports share),
  each month paired with the same month one year back, and an
  **Average monthly amount** row: the left half averages the twelve complete
  months immediately before the open month — the open month left out of both
  the sum and the divisor, the divisor being the months the ring actually
  holds and the row reading `n/a` when it holds none — and the right half
  averages the drawn months' year-ago partners over the partners the ring
  holds (the old page's *Gemiddeld Maandbedrag*).
- **Actual Graph**: the realtime per-phase energy overview (issue #74). The
  device aggregates the accepted telegrams into **five-minute energy
  windows** in RAM — a ring of 100 windows (the real slot count is
  published as `capacity`, the window length as `windowSeconds`): per window
  the consumed and returned **energy in Wh** of each phase (integrated from
  the per-phase delivered and returned watts of every accepted telegram,
  OBIS `1-0:21/41/61.7.0` and `1-0:22/42/62.7.0`, over the time since the
  previous one), the time-weighted gas m³/h average and the window's start
  time. `cmd=actualgraph` (or `GET /api/v3/actualgraph`) hands the windows
  over oldest first, the window in progress last with `"open":true`. The
  upper panel stacks the used energy upwards (light red
  L1, red L2, dark red L3) and the returned energy downwards (light green
  L1, green L2, dark green L3), every phase keeping its own colour and its
  own slab with a white hairline on each phase boundary; six checkboxes
  (*Import L1..L3*, *Export L1..L3*) switch each phase series on and off and
  the Wh scale follows the
  visible series only. The lower panel carries the blue gas line. The
  rotated time labels hang under the plotted bars, not under the empty
  left of the plot. The newest window always sits at the
  right edge of the plot — the window in progress grows there — so the
  graph fills from the right and
  shifts one slot left with every closed window. The view polls on the
  Phase Load timer; hovering a slot pops up a
  chip: the window's total Import + Export energy left aligned with the
  window start time right aligned on that first line, and below it the
  Import and the Export Wh lines (issues #77 and #82), and the gas m³/h
  over the gas panel.
- **Status**: the device's full status report — the same information the
  telnet console's `status long` command prints. The table opens with the
  identity header (issues #76 and #80): the actual **firmware version**,
  its **compile date**, the **compiled with** toolchain, the **hostname**,
  the **IP address** and the **copyright** — in that order, each field
  exactly once. Then
  `GET /api/v3/status` carries the reception state and P1 pins with their
  polarity, profile and interval, uptime, the accepted/rejected/sent/
  data-loss counters, the boot count and last reset reason, the last
  acceptance, diagnostic and error, the device clock, Wi-Fi, the MQTT
  broker block (the broker URL first, then the link state, the sent and
  received message counts, the top
  topic, the client id and the sub topic — never the password) and the
  control owners; `GET /api/v3/device` adds the device state block: memory,
  chip and flash facts — the identity facts stay in the header so no field
  is named twice — both read over plain HTTP when the
  view opens; the **Refresh** button re-reads both answers. The rows are
  listed in the console's own order.
- **Tariffs**: the stored dynamic tariff schedule in two presentations
  behind a **Table/Graph** radio (Table is the default). The **table** lists
  every fetched interval oldest first — **expired records included** — with
  the columns *Date/Time from*, *Date/Time to*, *Tariff Delivered*,
  *Tariff Returned* and *Tariff Gas* (prices per kWh and per m³ in the
  document currency; an unknown price shows a dash). The row covering the
  present moment is tinted light blue and all of its values are bold, and
  when the table opens the page is scrolled so that row sits five rows
  below the top of the visible window. In Table mode the title, the status
  line and the presentation toolbar stay pinned under the app header while
  the records scroll; the graph presentation stays at its natural place.
  The
  **graph** draws the same window as step lines — dynamic import/export/gas
  in clear colours (red, green — dashed, so a schedule publishing one price
  for both directions keeps its import line visible — and blue) plus the
  contract's current prices as lighter reference lines (fixed import T1/T2
  solid, fixed export T1/T2 dashed so an identical fixed import price stays
  visible underneath, fixed gas) — with a wrapping legend, a price scale and
  time labels, and scales with the window and the canvas size. Hovering the
  plot pops up a card for the interval under the cursor: the dynamic period
  on top, the dynamic prices below and the fixed prices last, every amount
  in its own line colour. Over a hole in the schedule (a gap between two
  published blocks, which the step line ramps across) the card falls back to
  the nearest interval instead of vanishing. Both stay empty (one status line
  only) while no interval is stored or the current time is past the last
  stored end. The view reads `GET /api/v3/tariffs?from=<now-7d>&to=<now+366d>&resolution=raw`
  over plain HTTP when the view opens and on **Refresh** (like the API
  view the tariff table needs no WebSocket command; the graph's fixed
  reference lines come from the `config` frame, derived from the contract), so it always shows
  what the tariff store holds right now.

On-device TFT debug lines show the parserDSMR version, the active browser
screen, the P1 input note, and the Wi-Fi portal/connected state with the
assigned IP address. With the first accepted
telegram the screen is cleared and fully taken over by the **ten user
screens** (no debug lines remain). Every screen opens with a light blue
**heading row** carrying the screen name left aligned in black text —
`PHASE LOAD`, `ACTUAL`, `PHASE 1`/`PHASE 2`/`PHASE 3`/`TOTAL` or `SYSTEM INFO` — and
the screen function right aligned, and closes with a light blue **status
row** carrying only the reception counters, left aligned, as
`Telegrms <n> | Err. <n>` (no date/time, no button hints); the body of
every screen stays fully white and all texts are English, drawn in the
component's DejaVu Sans Mono Bold face. All panel text uses the component's
FreeType pixel-height font API (`tft_ec11_draw_text_px`, requestable
heights 12..30 px snapping up to the exposed 16..30 px sizes),
so each text carries exactly the size its role asks for.
The [PHASE LOAD] screen (heading function `Watt bars`) shows one row per
phase plus **Total**, labelled `Phase 1`, `Phase 2`, `Phase 3` and
`Total`. Each row has a header band (phase current `…A` left, the phase
label centred and phase voltage `…V` right, all in the 16 px face; the
total row shows the summed current and the average voltage) and a
centre-zero watt bar carrying its integer scale labels (`-<scale>`, `0`,
`<scale>`) inside the bar, with the whole bar track a few pixels away from
both panel edges; below the bar the signed value `%.1f Watt` in the 16 px
face, coloured like the bar. Like the DSMRlogger32 power bars, the net
power is *returned minus delivered*: consumption reads negative and is
drawn **red** to the left of centre, feed-in reads positive and is drawn
**green** to the right. The bar scale adapts to the size of the largest
absolute watt of the frame: the smallest step of
100/200/400/800/1500/3000/6000/12000/18000 W that fits it (a frame above
18000 W stays on the 18000 W step, covering the theoretical maximum of a
three-phase 25 A / 230 V connection). The SPA realtime view shares this
ladder, so both presentations scale identically. The [ACTUAL] screen
(heading function `Wh / 5 min`) shows ~60 bars of five minutes each — the
last 5 hours (issue #74) — newest at the right edge: every column carries
the **energy** its window consumed as a **red** bar above the zero line
and the energy it returned as a **green** bar below it, in Wh — the total
channel without phase distinction, like the SPA Actual Graph. The window
in progress grows in the right-most column with every accepted telegram;
when the window closes its bar joins the ring and the whole chart
scrolls one column to the left, the oldest column leaving the screen. An
accepted telegram refreshes only the status row on this screen — the body,
the open window's bar above all, follows a one-minute cadence, and the
window close refreshes it too. The
bar scale follows the Wh ladder (5..10000 Wh) on the largest window energy,
with the step labels in a narrow left column beside the plot. The
four **PHASE POWER**
screens — `PHASE 1`, `PHASE 2`, `PHASE 3` and `TOTAL` (heading function
`Import / export`) — each show their channel's delivered and returned
watts as two large values stacked on the white body: **Delivered
(Import)** drawn red and **Returned (Export)** drawn green, each under its
left aligned caption and beside a black-framed tariff price box (`Cost
kWh` and `Return kWh`) carrying the active price per kWh of its direction
as `<currency> <price>`. Those prices follow the same rule as the meter
store calculator: the dynamic table's prices while the dynamic tariffs
switch is on and the table covers the frame's instant, the contract prices
otherwise, picked by the frame's tariff indicator (OBIS `0-0:96.14.0`; a
frame naming none prices like tariff 1). The three **SYSTEM INFO**
screens group the device facts in `name : value` sections (a line too
long for the panel is split over two lines at the last space): `Reception`
shows `TELEGRAMS` (Accepted, Rejected) and `P1 INPUT` (country/profile,
RX polarity); `Meter & net` shows `METER` (the meter date and time of OBIS
`0-0:1.0.0` as `DD-MM-YYYY HH:MM` without seconds, `none` when the frame
carries none) and `NETWORK` (SSID and IP); `Device` shows `DEVICE` (uptime
as `Dd HH:MM:SS` and the firmware version). The panel layout adapts to
the orientation reported by the board component (320×240 or 240×320).

The *Board display* switch of the Display section of the Settings view
picks the display mode: **Piggyback board** drives the panel, the encoder
and the buttons as described below; **No Display** leaves the board
untouched — the backlight stays off, the board inputs are never started
and every panel view and button handling is simply off. The boot sequence
always brings the panel up first so the boot debug lines are visible on
every start; with **No Display** the panel and the board inputs are torn
down again right after the station has first joined — a tear-down while
the network stack is still coming up would crash the logger, so it waits
for that moment. At runtime the mode applies immediately on Save in both
directions (no restart needed) and is stored with the other settings; the
telnet settings ini carries it as `board = piggyback|none` in the
`[display]` section.

The board inputs are driven through the component's event queue. The
**rotary encoder** is the only means to browse: it walks through all ten
screens one by one and wraps — `PHASE LOAD` → `ACTUAL` → `PHASE 1` →
`PHASE 2` →
`PHASE 3` → `TOTAL` → `SYSTEM INFO (Reception)` → `SYSTEM INFO (Meter &
net)` → `SYSTEM INFO (Device)` → `SYSTEM INFO (Mqtt)` and back. The **AUX button** never
switches a screen: it only lights a panel the idle timeout has darkened —
and it carries the physical **restart gesture**: one long AUX press arms
it — the panel is emptied and shows **Restart** with **Are you sure?**
(30 px) below it and the hint **Press Short to Restart** in a slightly
smaller face (24 px) under that — and a short or medium press within
**five seconds** completes it: the panel shows **Syncing..** while the ring files
synchronise (bounded, like the telnet `restart`) and the device reboots.
When AUX is not pressed within the five seconds the previous screen comes
back and normal operation resumes; while the question is armed the panel
is modal (the encoder does not navigate). A long press on its own does
nothing extra, so an ordinary hold never restarts the logger.
After the idle display timeout — the *Display timeout (minutes)* field
(1..60) of the Display section of the Settings view — with no physical
button action the backlight goes off; every event on any button (encoder
turns, the encoder button, AUX) restarts the timer, lit or dark, and an
**AUX press** on a dark panel lights it again and restarts the timer from
that moment. New telegrams refresh the screen currently on view; the
others show the latest frame when the encoder brings them forward.

Console diagnostics are deduplicated: an identical diagnostic text (for
example a repeating `M-Bus device type mismatch @ 0-1:24.1.0`) reaches the
console at most once per reception session — it shows again after a boot or
a settings change, which resets the deduplication. The reception counters
and the web status strip stay complete regardless.

Only a telegram that failed its CRC check raises the rejected count: a CRC
mismatch, or no CRC at all where the profile requires one. Nothing else
does: the other faulty-frame diagnostics (a syntax error, an oversized or
malformed frame) do not raise it, telegrams skipped because they arrive
inside the read interval stay out of every counter, and an abandoned
partial frame (the parser's inter-byte or frame timeout, the meter pausing
between bursts) is not an error — the logger simply awaits the next
complete telegram. Data loss has its own counter and an M-Bus type mismatch
annotates an accepted telegram, so neither adds to the rejected total.
Every telegram whose forwarded frame reaches the TX pin raises the **sent**
count instead (accepted and interval-skipped alike; kept in NVS like the
accepted and rejected totals and shown by the `status` command). Because
earlier firmware totals also counted non-CRC diagnostics, the persisted
rejected total is rebased to zero once after this firmware boots
(`rejected counter rebased: earlier totals also counted non-CRC
diagnostics`).

### API — standard data calls under /api/v3/

Everything the telnet console and the SPA can request and show is
retrievable as a plain GET under `/api/v3/`, each endpoint under a short
descriptive English name. The JSON frames answer exactly what the console
prints and what the SPA receives (they carry the same `type` tag); the
index at `/api/v3` lists the surface live from the device. The SPA
actions (save settings, report the viewed screen, save a meter-ring
editor edit) and the tariff-schedule upload are POSTs in the same
namespace; CSV import is available as `POST /api/v3/csv`. There is no unversioned
`/api/` surface: all endpoints are versioned so a future v4 can define its
own syntax.

The MQTT password never leaves the device: no settings frame (HTTP or
WebSocket) carries `mqttPassword`, the SPA's password field starts empty,
and a save that omits the `mqttPassword` field keeps the stored password
(a present empty value clears it explicitly). A save that changes the broker
or its port without supplying a password clears the stored one.

HTTP requests and the WebSocket upgrade are only accepted when `Host` (and
`Origin`, when present) names the device: its IP address, its hostname, or the
hostname followed by `.local`, `.lan`, `.home`, `.home.arpa`, `.fritz.box`,
`.localdomain` or `.internal`. Other names, such as a public name on a reverse
proxy, are refused.

|Method |Path                                    |Purpose                                                       |
|-------|----------------------------------------|--------------------------------------------------------------|
|WS     |`/ws`                                   |SPA transport: status/telegram/power pushes + `cmd=config\|save\|status\|telegrams\|telegram\|raw\|power\|ringfile\|graph\|actualgraph\|hoursgraph\|view\|sync\|restart`, raw bytes as binary frame |
|GET    |`/api/v3`                               |Index: lists all v3 endpoints with descriptions               |
|GET    |`/api/v3/config`                        |NVS settings + active state + valid choices (data sources, interval bounds, countries, profiles); never includes `mqttPassword` |
|POST   |`/api/v3/config`                        |Save form-urlencoded settings incl. `rxGpio`, `rxInverted` (0/1) and `interval` (interval clamped to 2..600; one atomic operation; omitted `mqttPassword` keeps the stored password). An ini body is accepted too; its `hostname` is never used: a valid stored name is kept, else `dsmrlogger` (only the form field `hostname` changes the name) |
|GET    |`/api/v3/status`                        |Reception state, counters, last diagnostic, uptime **plus** the console's extra facts: `wifiSsid`, `wifiIp`, `wifiConnected`, `controlWebClaimed`, `controlTelnetClaimed`, the RX/TX polarity (`rxInverted`, `txInverted`), the `sentCount`, the boot statistics (`bootCount`, `lastResetReason`, `lastResetReasonText`) and the MQTT broker block (`mqttBrokerUrl`, `mqttIntervalSeconds`, `mqttConnected`, `mqttPublishedCount`, `mqttReceivedCount`, `mqttTopTopic`, `mqttClientId`, `mqttSubTopic` — never the password) — together the facts the SPA's **Status** view shows |
|GET    |`/api/v3/version`                       |Console version line as JSON: firmware, parserDSMR, ESP-IDF and gcc versions, compile stamp **and** the component versions (the table also names the vendored `esp32_s3_piggyback` board component) |
|GET    |`/api/v3/device`                        |Console state block as JSON: copyright, hostname, versions, chip, heap, PSRAM, image and flash facts |
|GET    |`/api/v3/telegram`                      |Decoded fields of the most recently accepted telegram         |
|GET    |`/api/v3/raw`                           |Exact bytes of the most recently accepted telegram (`text/plain`) |
|GET    |`/api/v3/power`                         |Realtime power frame of the newest accepted telegram (phases and total watts/amps/volts, meter time, scale ladder step, history of the newest 100 accepted total watts) |
|GET    |`/api/v3/ringfile?ring=hours\|days\|months` |Records of one meter ring (hours by default), newest first, with cumulative readings, consumption deltas, amounts and editor row pins |
|POST   |`/api/v3/ringfile`                      |Imports a complete `"type":"ringfile"` JSON document with overwrite semantics; any other JSON body applies pinned consumption/amount edits like `/api/v3/ringedit`; a binary body replaces the selected ring with a complete raw `.rfs` upload |
|GET    |`/api/v3/events`                        |Complete persistent serious-event log, oldest first, with timestamp, subsystem and reason |
|GET    |`/api/v3/graph?ring=hours\|days\|months`|Per-period used/returned kWh and gas m³ of one ring (hours by default; differences of consecutive counters), plus the tariff amounts (`ti`/`te`/`tG`) and fixed costs (`nc`) stored with the period, their total (`allin`) and the `est`, `unpriced` and `dyn` flags, oldest first |
|GET    |`/api/v3/actualgraph`                   |Rolling table of the newest ~100 accepted telegrams: delivered and returned watts per phase, held gas m³/h and sample time, oldest first |
|GET    |`/api/v3/store`                         |Console `filesystem list` command as JSON: every LittleFS volume file with its size, plus capacity, used and free bytes |
|GET    |`/api/v3/csv?ring=hours\|days\|months`  |Console `ring2csv` content as a `text/csv` download: English consumption columns and per-period deltas, re-importable through populate with the latest-telegram anchor (the download lists oldest first while the volume file lists newest first), without touching the volume; bounded chunked streaming from a consistent ring snapshot |
|POST   |`/api/v3/csv?ring=hours\|days\|months`  |Imports a CSV body through the same populate conversion as the console; required `ring`, optional `mode=merge\|overwrite\|update` (default `merge`) |
|POST   |`/api/v3/view`                          |Reports the active browser screen name to the device display  |
|GET    |`/api/v3/ringedit?ring=hours\|days\|months` |Editor snapshot of one meter ring: records newest first (the staged record and automatically backfilled monthly periods included) with row pins, checksums and calendar key repair previews; answers `storeRunning`, `clockSynced` and the anchor verdict the editor needs |
|POST   |`/api/v3/ringedit`                      |Applies one editor save (ring selector, snapshot pins, per-row consumption and tariff amount edits, optional `force` to accept non-descending readings) as a single ring transaction through a journal; a stale snapshot answers 409 |
|GET    |`/api/v3/tariffs`                       |The active electricity tariff interval, or an explicit unavailable report |
|GET    |`/api/v3/tariffs?from=<utc>&to=<utc>&resolution=raw\|hour\|day\|month` |Stored intervals (`raw`) or time-weighted price averages for the UTC range; gas prices only come back with `raw` — averaged buckets do not carry them |
|POST   |`/api/v3/newTariffs`                    |Accepts the shared newTariff schedule JSON document (the exact same format as on the MQTT topic); invalid documents answer 400 with the validator's reason |
|GET    |`/api/v3/contract`                      |The stored energy contract (`energyContract.ini`) with its parse verdict and activation state: installed flag, generation, revisions with their effective-from instants and states |
|POST   |`/api/v3/contract`                      |Validates a candidate document (`?validateOnly=1`) or saves it (`?generation=N`). A stale generation or a document that drops a revision answers 409; `?replace=1` (import) allows dropping scheduled revisions and those that ended at least one year ago. A document that does not parse answers `ok:false` with line and reason |
|POST   |`/api/v3/contract/delete?revision=ID&generation=N` |Deletes a scheduled revision, or one that ended at least one calendar year ago; 404 unknown id, 409 refused |
|POST   |`/api/v3/contract/migration`            |Ends the review of a contract preserved by the price migration (`?action=accept|dismiss&generation=N`); `GET /api/v3/contract` reports it under `migration` |
|GET    |`/api/v3/help?doc=contractHelp_en\|contractHelp_nl` |The contract help document as markdown (`text/markdown`), built into the firmware (copies an earlier firmware left on the storage volume are removed at boot) — the text behind the SPA's Contract panel [Help] popup |

### Test data mode

Selecting **Test data** on the data-source toggle (RX GPIO `-1`) in the
Settings view starts an internal generator instead of the UART receiver. It
feeds complete, CRC-correct synthetic telegrams through the same parser and
event path once per configured interval (2–600 s), randomising the timestamps and the
measurement values (power, energy totals, tariff, voltages, currents and,
once an M-Bus channel is declared as an expected device type, its reading).
A (re)started generator reads at least one complete telegram right away —
after an interval change or any reconfiguration the view never waits a whole
interval for the first reading.
The frames are shaped by the selected profile — its version line and the
fields that profile defines — so a generated telegram decodes exactly like a
real one. The status strip then shows
*test data (no UART)*. Both data-source selections (live on GPIO44, test on
`-1`) and the interval bounds are validated by the settings service for
every save path.

### UART0 TX forwarding

Every read-in telegram — accepted **and** interval-skipped alike — schedules
one forwarding burst: exactly one copy of the exact accepted frame bytes
goes out on the UART0 TX pin (GPIO43). Every burst that reaches the wire
raises the **sent** counter the `status` command shows next to the accepted
and rejected totals.

The gas reading of a forwarded telegram is stored, not just forwarded
(issue #84): the gas meter publishes its counter only now and then, so the
logger keeps the newest gas reading of **every** complete frame — accepted
or interval-skipped alike — and the rings' gas counter (and the gas amount
behind it) follows that reading. A reading that arrives in a frame the read
interval skips therefore reaches the ring files right away instead of
waiting for the next accepted telegram to repeat it.

UART0 keeps **one driver installed for the whole run** and no burst
installs, reconfigures or removes it. In live mode the forwarding transmits
through the parserDSMR adapter's driver: its zero-sized TX ring makes
`uart_write_bytes()` block until the whole frame reached the hardware FIFO,
and `uart_wait_tx_done()` confirms the copy left the pin. Test mode opens no
receive UART; there the receiver installs its own TX driver at start (TX
ring = frame plus 512 bytes of slack) and keeps it installed across bursts.
A driver is (re)installed only at a real configuration change, and the
console proves it: every installation, removal and line-inversion change is
logged once with its occurrence number (`UART0 driver installed (install
#n)`, `UART0 driver removed (remove #n)`, `UART0 line inversion ... (change
#n)`), so a long forwarding test verifies that no per-telegram driver churn
and no polarity switching happens.

The receive task stages the exact bytes of the read-in frame under the
history lock; the burst copies them into its own private buffer, so the next
frame can already be staged while the bytes are on the wire and the
forwarded bytes are exactly the bytes that were read in. Each burst uses the
profile's line settings (the same baud, data bits, parity and stop bits the
meter uses) and runs on its own forwarding task. The copy is confirmed on
the wire with `uart_wait_tx_done()` (5 s timeout; a maximum-sized copy takes
≈1.5 s at 115200 baud); a partial write or timeout is reported (`UART0 TX
copy incomplete` / `... did not finish on the wire`) and the burst ends
safely. A settings change that arrives mid-burst waits for the burst to
finish and applies to the next operation, so the copy of one telegram always
carries one polarity.

The RX and TX polarity settings are **independent** and combine into one
line-inverse mask — `UART_SIGNAL_RXD_INV` for the *P1 RX polarity*,
`UART_SIGNAL_TXD_INV` for the *P1 Tx polarity* — applied at UART
initialization and changed only when a setting changes, never before,
during or after a burst. GPIO43 therefore idles at the configured *P1 Tx
polarity* before, between and after forwarded telegrams (idle HIGH for
*Normal*, idle LOW for *Inverted*), and the first start bit of a copy is the
first intentional transition away from that idle level. The TX idle level no
longer follows the RX polarity setting.

The logger's TX rides back onto the meter port its own RX listens to, so
the forwarded copy itself arrives on RX while the burst runs. A telegram
that completes while the burst — plus a short 250 ms echo guard — owns the
wire is ignored: it is neither accepted, counted nor forwarded again, so the
logger never loops on its own copy. Reception otherwise continues through
the whole burst: the UART driver's RX path is independent of the blocking TX
write and its ring absorbs the meter cadence. If the meter is mid-telegram
when a burst starts, the overlapping frame is skipped whole when it completes
inside the ignore window and the next complete telegram is processed
normally. Test mode discards the generator frames during a burst the same
way.

Bursts carry no extra pacing: every read-in telegram schedules exactly one
copy and bursts queue behind each other — the newest scheduled frame always
wins the wire. The console runs on USB-Serial-JTAG and never touches UART0.
The console reports every burst with `forwarded <n> bytes on UART0 TX, tx
polarity ..., sent in <ms> ms, free heap <n>` (`aborted` in place of `sent`
after a partial write or timeout).

After a reconfiguration IDF may log `uart: GPIO 43/44 is not usable, maybe
used by others` once per driver (re)install. This is a cosmetic bookkeeping
quirk of ESP-IDF 6.0.2: `uart_driver_delete()` keeps its revoked-pin mask in
a 32-bit variable, so reservations of GPIOs ≥ 32 are never revoked and the
next install reports them busy. The pin routing itself is applied normally
and forwarding works; the warning can be ignored.

### Telnet console and the per-channel control slots

Together with the SPA the device opens a telnet console on port 23
(`telnet <device-ip> 23` from any machine on the local network). Exactly one
operator per channel may control the logger: the SPA's WebSocket session and
one telnet session each hold their own control slot, so a browser page and a
telnet session run side by side. Ordinary page and API requests are not
operators.

- A telnet client connecting while a browser page is open never displaces
  the page: both stay active and the page keeps receiving its pushes.
- A second telnet client displaces the first: the first session receives
  `*** The telnet console was taken over by another telnet client.` and is
  closed. The browser page is not disturbed.
- A second browser page displaces the first: the evicted page shows a popup
  that control was taken over by another browser page, with a **Take back
  control** button that reloads the page and claims the web slot back.
  While the popup is open the page does not auto-reconnect. The telnet
  session is not disturbed.

The console greets with the firmware version and the peer address and answers
these commands (read-only except `populate`, `ring2csv` and `ring2json`, which write to
the LittleFS volume, `filesystem delete` and `filesystem rename`, which remove
or rename one volume file after a typed confirmation, `settings save` and
`settings load`, which export the NVS settings to an ini file on the volume
and import one back (the device keeps its own hostname, or gets `dsmrlogger`
when it has no valid one; the file's `hostname` is not used, so a file from
another logger never renames this one; a file that is not a settings export is reported with
the section, key and line that broke it, and the answer names the route for
that document), `contract load`, which reads an `energyContract.ini` back
from the volume into the contract store through the same parser and save
path as the SPA's contract panel, `sync`, which commits the ring files to storage,
`zerocounters`, which zeroes the reception, boot and MQTT counters after a typed
confirmation, `bucketfix`, which replaces one amount of a ring's open period
and commits the ring files, `restart`, which synchronises the ring files
and reboots the device after a typed confirmation, and `wifi erase`, which
erases the stored Wi-Fi credentials after a typed confirmation and then
synchronises the ring files and reboots into the setup portal):

|Command          |Shows                                                            |
|-----------------|-----------------------------------------------------------------|
|`help`           |the command list with every command's options and explanations (a bare [Enter] on an empty line shows just the commands with their parameters) |
|`status {short\|long}` |both forms open with the identity header — the actual firmware version, its compile date, the toolchain it was compiled with, the hostname, the IP address and the copyright, in that order, each field exactly once (issues #76 and #80) — and then report the reception state, the P1 pins with their polarity (`rx gpio` with `normal`/`inverted`, `tx gpio` with `normal`/`inverted`), counters (accepted, rejected — CRC failures only —, sent over the TX pin, data loss), the boot counter (how often the logger has started since the counters were last zeroed, kept in NVS) and the last reset reason (the ESP-IDF reset reason of the latest boot; a crash reads as `PANIC` or a watchdog reason), the MQTT broker link and published-message count (only while a broadcast interval is configured), clock, Wi-Fi and control owner (`short` the default) — `long` adds the device state block (memory and flash sizes scaled to bytes/Kbytes/Mbytes, hexadecimal chip id — the identity facts stay out of it so no field is named twice); uptime reads `<n> d, hh:mm:ss.mmm`; the retained telegrams are no longer listed here |
|`version`        |firmware, parserDSMR and component versions (the table also names the vendored `esp32_s3_piggyback` board component) |
|`telegram`       |decoded fields of the most recently accepted telegram (there is no `[seq]` argument any more) |
|`raw`            |exact accepted bytes of the most recently accepted telegram, same newest-only rule |
|`power`          |the realtime power frame of the newest accepted telegram         |
|`events`         |complete persistent serious-event log from `events.rfs`, oldest first (up to 100 records), with date/time, subsystem and reason; read-only |
|`showring <ring>`|stored records of one meter ring: `month`, `days` or `hours` (hours by default; `ringfile` stays as the old synonym), or `events` for the event log, newest first |
|`ring2csv <ring> [csv]`|writes one meter ring to the volume; the ring selector is required (exporting is a write), the csv file name is asked unless it follows the command (empty = `YYMMDDhhmm-<ring>.csv`, newest period first) (see below) |
|`ring2json <ring> [json]`|writes the exact `GET /api/v3/ringfile` JSON document to a `.json` file on the volume; the ring selector is required and the filename rules match `ring2csv` (empty = `YYMMDDhhmm-<ring>.json`) |
|`populate <ring> [mode] [file]`|imports a LittleFS CSV or ringfile JSON file into one meter ring: `hours`, `days` or `months`, mode `merge` (the default), `overwrite` or `update`; the file may follow the command directly (see below) |
|`filesystem <action> [file]`|LittleFS volume: `list` shows files with sizes, capacity and free space (the old `store` command); `delete` asks `delete what file: ` and, when the file exists, `Are you sure (N/y)?` — deleting a **live ring file** (`hours.rfs`, `days.rfs` or `months.rfs`, which the logger holds open and littlefs refuses to unlink with EBUSY) asks one more question, `Are you sure to remove this system file?`; yes releases the file in the store task, removes the ring file and its `.rfs.lck` lock file and freezes write access to that ring for one minute, so a replacement can be uploaded over the SMB share — when the freeze expires the ring reopens with its retained records, or is rebuilt empty on the empty volume and reseeded from the next telegram; anything else cancels; `rename` asks the old name, the new name and `Are you sure (N/y)?`; `show` asks `show what file` and prints its contents skipping every control character (only visible characters); the file name may follow the action directly; a ring file the firmware has to rebuild is kept on the volume as `<ring>.rfs.v<layout>.bak`, which you can copy off over the share and delete Deleting one of the logger's state files (`baseline.state`, `contract.state`, `fixed.state`, `pricing.aux`, `ringlayout.ver`) first explains what that file holds and what is lost, and only `yes` (any letter case) deletes it; `y` cancels. |
|`settings <action> [file]`|`save` asks the ini file name (empty = `YYMMDDhhmm-settings.ini`, a plain name gets the `.ini` suffix) and writes every NVS entry to the volume; `load` asks the file and stores its values back into NVS (a restart applies them); the file name may follow the action directly |
|`sync`           |write all ring files to storage at once and restart the synchronisation interval |
|`verbose {0..3}`  |set console event reporting: 0 no debug lines, 1 events + errors, 2 + telegram related, 3 + info + warnings (see below) |
|`zerocounters`   |zero the accepted, rejected, sent, boot and mqtt counters (asks `zero the accepted, rejected, sent, boot and mqtt counters? are you sure (N/y)?`, anything but `y`/`yes` cancels; the last reset reason is kept) |
|`restart`        |synchronise the ring files and reboot the device (asks `restart the device now? are you sure (N/y)?`, anything but `y`/`yes` cancels) |
|`wifi <action>`  |`show` reports the live Wi-Fi picture: the connection state (connected / captive portal / not connected), the SSID the driver holds, the IP while joined, whether Wi-Fi credentials are stored, and the radio facts read live from the driver — the joined access point's BSSID, channel and band, the negotiated PHY mode, the signal strength (RSSI), the device's own station MAC, the power-save mode and, while a drop is recorded, the 802.11 reason code of the most recent one (the password is never shown); `erase` explains in English that the credentials must be entered again through the setup portal and that the device stays unreachable on the network until then, asks `erase the Wi-Fi credentials and restart? are you sure (N/y)?` — yes erases only the stored Wi-Fi credentials (settings, counters and history are kept), synchronises the ring files and reboots into the captive portal; anything else cancels |
|`bucketfix <ring> <amount> <euro>`|replace one amount of the **open period** of one ring with the typed value: the ring `hours`, `days` or `months`, the amount `import`, `export` or `gas`, and the euro value. The newest row of a ring is rewritten by the store every minute, so the Edit view locks it and a wrong amount in an open period cannot be repaired by editing that row; the correction replaces the amount in the ring row, drops what the pricing engine had not yet written for it, and the ring files are committed right after, so it reaches storage and survives a reboot inside the period |
|`quit`           |close the session (`exit` is the synonym)                          |

Commands are case-insensitive and may be shortened to any leading part that
names exactly one command (`show` and `showri` both mean `showring`); a word
that matches nothing is unknown and one that matches several commands is
reported as ambiguous. `ringfile` stays available as the old synonym of
`showring`. The option words of the commands (ring selectors, the filesystem,
settings and wifi actions, the populate mode and the amount kinds) shorten the same
way — `popu m`
names `populate months` — and a file name a command would ask for may follow
the command directly (`filesystem show RINGmonths.csv`,
`settings load my.ini`, `ring2csv months out.csv`). `[Tab]` completes the
word under the cursor: command words, option words and volume file names — a
unique match is typed out for you, several matches are listed and the prompt
or question is re-printed below the list.

`verbose {0,1,2,3}` sets how loudly the console reports background lines:
0 prints no debug lines, 1 prints one tagged line per notable event — every
line is framed by its wall-clock time and its reason kind, for instance
`[hh:mm:ss Event]`, `[hh:mm:ss Error]`, `[hh:mm:ss Telegram]`,
`[hh:mm:ss Info]` or `[hh:mm:ss Warning]` (the stamp reads `--:--:--` until
the clock is synchronised) — (ring
file synchronisations, MQTT connects, incoming MQTT messages and tariff
schedule updates, settings updates through the API) together with the error
lines (refused schedules and settings updates, broker connection errors), 2
adds the telegram-related lines (telegrams published to the broker) and 3
also adds the chatty info lines (csv downloads). Without an argument the
command shows the usage with the level currently set, and `help` shows it on
the command line itself (`verbose 2 {0,1,2,3}`). The level is device-wide:
whoever owns the telnet slot reads the events, and an event line never
interleaves into a command answer.

`sync` asks the store task to commit the three ring files immediately
instead of waiting for each ring's configured rfs synchronisation interval
(every ring's interval timer restarts from that moment). `restart` always synchronises the
rings first — the `sync` commit of all three ring files, waited for with a
10 s bound (`ring synchronisation did not confirm in time (is the meter
store running?)` when even that is not enough) — so no staged records are
lost by the reboot. It reboots the device and
only does so after a typed `y` (or `yes`); an empty line or anything else
cancels. `zerocounters` follows the same confirm-before-write pattern and
resets only the accepted, rejected and sent reception counters, the boot
counter (how often the logger has started since the counters were last
zeroed) and the MQTT published and received counters; the last reset reason
is kept.

### SMB network share

Once the station has joined and the meter store has mounted the LittleFS
storage partition, the device also runs an SMB2/SMB3 file server on port 445
(mrwheel's `smb_server` component). It publishes the whole storage volume as
the guest share `DSMRLOGGER` **read/write**: the three ring files
`hours.rfs`, `days.rfs` and `months.rfs`, the tariff schedule `tariffs.dat`
and the csv/json files are inspectable, downloadable and uploadable from any
machine on the local network — which is how a `tools/getPrices.py`
`tariffs.dat` or a populate CSV/JSON file reaches the device without reflashing. The
volume is small (256 KiB), so keep uploads modest. The logger's live ring
records are still protected: littlefs refuses to unlink a file whose
descriptor the firmware holds, so the open ring files cannot be replaced
under the running logger.

- macOS: `smbutil view -G //guest@<device-ip>`, then
  `open smb://guest@<device-ip>/DSMRLOGGER` (or Finder → Connect to Server).
  Finder copies write in blocks, which the server handles; `cat >` and `cp`
  write bit-exact too (verify with `cmp` after an upload).
- Linux: `mount -t cifs //<device-ip>/DSMRLOGGER /mnt/dsmrlogger -o guest`
- Windows: map `\\<device-ip>\DSMRLOGGER` in Explorer (any credentials work).

The server is guest-only and never signs or encrypts traffic: there are no
user accounts and no transport security, so only trusted local networks
should reach the device. When the storage volume could not be mounted the
share stays off and the console logs the reason (`storage volume not
mounted, the SMB share stays off`); the console confirms an open share with
`SMB share 'DSMRLOGGER' open on port 445 (read/write, guest access)`.

Import files can also land on the volume through the storage partition image
(next subsection) instead of the share.

### MQTT publication

The **MQTT** group in the Settings view publishes the meter data to a broker
on the local network (the broker may be any IP, host name or full
`mqtt://` URI; an empty broker keeps publication off; TLS (`mqtts://`) is not
supported):

|Setting                |Effect                                                                                     |
|-----------------------|-------------------------------------------------------------------------------------------|
|Broker IP or URL       |the broker to connect to; empty disables MQTT                                              |
|Broker port            |used when the broker text carries no port (default 1883)                                   |
|User / Password        |broker credentials; both empty for an anonymous broker. The stored password is never sent to the browser: an empty password field keeps it, typing a new value replaces it |
|Top topic              |every broadcast goes to `<top topic>/telegram` (empty selects `lastdsmrlogger`)            |
|Client id              |the MQTT client id (empty lets the broker assign one); also names the middle level of the tariff subscription topic |
|Sub topic              |last level of the tariff subscription topic (empty selects `newTariffs`)                   |
|Broadcast interval (s) |how often the latest telegram is published; **0 = no broadcast**                           |

When publication is on, the device publishes the **most recently accepted
telegram** as one JSON document every interval seconds — and once right
after every broker connect, so a fresh subscriber sees the latest frame
without waiting. The publish is **QoS 0, non-retained**: subscribers must
be listening when the frame goes out (the tariff schedule direction, in
contrast, is a retained **QoS 1** subscription — see the dynamic tariffs
section). The document is `{"actual":{…}}` with one entry per
decoded field. The entry name is the field's display label when it has one
— an adjusted label wins over the built-in name of the active profile's
field table — and the **OBIS code** when the field carries no label. The
entry value is the parsed value as a JSON **number** when its text spells
a decimal number (so graphs, calculations and automations can consume it
directly) and as a JSON **string** in every other case (timestamps, device
ids, status words). Two fields sharing a label publish the second one
under its OBIS code so the object never holds a duplicate key:

```json
{"actual":{"1-0:1.8.1":1260.013,"electricity_imported_total":1260.013,
 "tarif_indicator":"1","0-0:1.0.0":"2026-11-21T17:37:38+0100"}}
```

Publication runs only while the station has joined: the client comes up at
every Wi-Fi connect (a broker lookup before LWIP is up would crash the
device, so it never starts on a disconnected station), goes down when the
link drops, retries on its own when the broker disappears, and reconfigures
live when the settings are saved.

The hostname and fixed IP in the **Network** group take effect at the same
save: the hostname is stored right away and announced to DHCP and mDNS, and
the fixed IP pins the last octet of the granted address (the network part
comes from the router's lease; empty or 0 returns to plain DHCP). A complete
lease is required before DHCP is stopped and the static address is installed,
even when the router happened to assign the requested last octet already. The
mDNS records are refreshed after the address change so the SPA, OTA, telnet
and SMB names resolve to the fixed address. On a fixed-mode reconnect a fresh
lease is obtained first, and services are armed only when the address and the
selected address mode agree; withdrawing the fixed IP likewise waits for the
new DHCP lease. The mDNS announcement comes from the `espressif/mdns`
responder started with the network identity: the SPA is reachable as
`http://<hostname>.local/` whatever the current lease address is (the default
hostname gives `http://dsmrlogger.local/` when no name is configured), and the
responder also publishes an `_http._tcp` service for service browsers. A save
that renames the device moves the `.local` name along with the DHCP name. Work
that touches the lease itself — re-requesting it for a new name, pinning or
withdrawing a fixed address — is performed by the Wi-Fi task within seconds
after the save replies, because it briefly leaves the station interface and
would otherwise abort the very browser request that saved it.

### Dynamic electricity tariffs

The device keeps **per-kWh electricity prices** for imported and exported
energy so tariff-aware views and automations can ask what a kWh costs (or
earned) at any instant. The logger does not fetch prices itself: an
application on the network publishes them — the supplier feed, Home
Assistant, Node-RED or the example scripts `tools/getPrices.py` (EnergyZero
day-ahead feed) and `tools/randomEnergyTariffs.py` (synthetic test schedule).
End-user guidance lives in `dynamicPricing.md` and `how2GetTariffs.md`.
Both delivery paths share one validator and one store (the
`logger_tariffs` component), so a publisher does not need to know which
path carried its document.

**One document, two paths.** A batch is a single JSON document:

```json
{"schemaVersion":1,"currency":"EUR","intervals":[
  {"start":"2026-12-01T00:00:00Z","end":"2026-12-01T00:15:00Z",
   "importPricePerKwh":0.235,"exportPricePerKwh":0.08,"gasPricePerM3":1.09},
  {"start":"2026-12-01T00:15:00Z","end":"2026-12-01T00:30:00Z",
   "importPricePerKwh":-0.042,"gasPricePerM3":1.09}
]}
```

- `schemaVersion` must be `1`; `currency` is a three-letter code.
- Timestamps are exactly `YYYY-MM-DDTHH:MM:SSZ` in **UTC**. `start` is
  inclusive, `end` exclusive; any positive duration is allowed (quarter
  hours, hours, a whole day — whatever the feed delivers; a gas day may
  span many electricity quarter-hours).
- Each interval carries at least one of `importPricePerKwh`,
  `exportPricePerKwh` and `gasPricePerM3`; every submitted price is a
  finite number and **zero and negative prices are valid** (negative spot
  prices happen). A missing or `null` price means **unknown, never zero**.
  A dynamic tariff is one price that always applies — there is no
  normal/off-peak distinction.
- Electricity prices are per kWh and the gas price per m³, in the document
  currency, taken as submitted: whether VAT and taxes are included is the
  feed's choice and should be documented by the publisher (the logger only
  echoes the currency).

**Validation is all-or-nothing.** A batch failing any check is refused
whole, the reply and the log carry the reason, and the stored schedule
stays untouched. An interval whose start **and** end equal a stored
interval replaces it (so re-delivering the same document — what a retained
message does on every new subscription — is harmless); any other overlap
with the stored schedule is a conflict and refuses the batch. Intervals
outside the submitted batch keep standing, so history survives partial
updates.

**MQTT input.** The device subscribes (QoS 1) to
`<top topic>/<client id>/<sub topic>` whenever a broker is configured and
the station has joined; all three segments come from the Settings **MQTT**
group — the top topic (empty selects `lastdsmrlogger`), the **Client ID**
(the device segment; while empty the segment is left out, and the same id
is what the broker sees when the client connects) and the **Sub topic**
(empty selects `newTariffs`). The effective topic is reported by the
current-price endpoint, so it never has to be assembled by hand. Large documents are
reassembled from MQTT fragments before validation; oversized or malformed
payloads are dropped with a log line naming the reason. **Publish
retained** (`-r`) and the device recovers the last schedule on every boot
without waiting for the next update. Publish whenever prices change —
daily for day-ahead feeds, per update for intraday spot feeds; duplicate
or overlapping redelivery of the same document is a no-op.

```
mosquitto_pub -h <broker> -p 1883 -q 1 -r \
  -t 'lastdsmrlogger/newTariffs' \
  -s < batch.json
```

**HTTP API** (same document on the `POST`, route `/api/v3/newTariffs`):

```
curl -s -X POST -H 'Content-Type: application/json' \
  --data-binary @batch.json http://<device>/api/v3/newTariffs
# -> {"ok":true,"storedIntervals":192,"currency":"EUR"}
#    400 (or 500 for store problems) with {"ok":false,"error":"…"} on refusal

curl -s http://<device>/api/v3/tariffs
# -> current: mqttTopic, clockSynced, currency, storedIntervals and, when
#    available, the interval active now with its start/end/prices

curl -s 'http://<device>/api/v3/tariffs?from=2026-12-01T00:00:00Z&to=2026-12-02T00:00:00Z&resolution=raw'
curl -s 'http://<device>/api/v3/tariffs?from=2026-12-01T00:00:00Z&to=2026-12-02T00:00:00Z&resolution=hour'
curl -s '…&resolution=day'
curl -s '…&resolution=month'
```

`from` and `to` use the same UTC form, `to` is exclusive; `resolution`
defaults to `raw`.

**Calendar buckets and averages.** Hour, day and month buckets follow the
**local** calendar of the device time zone (CET/CEST), while their reported
`start`/`end` stay authoritative UTC instants. On the autumn transition the
repeated local hour returns as **two buckets with the same label and
different UTC boundaries**; the spring-forward skipped hour produces no
bucket at all. Prices aggregate as **time-weighted averages**: every bucket
carries the seconds actually covered by an import (or export) price next to
the bucket's total seconds, so partial coverage is distinguishable from
full coverage; a bucket with no coverage reports `null` prices and 0
covered seconds — unknown stays unknown. Gas is deliberately **not**
averaged into the buckets — gas bills per day, not per quarter-hour — so a
gas price only comes back with `resolution=raw`.

**Stored tariff amounts.** The ring stores three tariff amounts per period,
named for the direction of the energy they value: the **import** amount
(what the grid delivered to the home — the used energy, a cost), the
**export** amount (what the home delivered back to the grid — returned
energy, a credit) and the **gas** amount. With the **Dynamic Tariffs**
switch on (Settings view, **Tariffs** group) the meter store values every
ring record from the table instead of the fictional demo amounts: each
minute of used energy is priced with the single `importPricePerKwh` the
table holds for that instant and each minute of delivered-back energy with
the `exportPricePerKwh` it holds (a dynamic tariff has no normal/off-peak
distinction); minutes the table does not cover — or prices it does not
carry — fall back to the contract. Gas is priced with the
**gasPricePerM3** the table holds for that instant when it carries one, and
with the contract gas rate otherwise. With the
switch off all three amounts use the contract.

The meter's tariff indicator (OBIS `0-0:96.14.0`) is not needed for pricing:
a dual-register contract plan prices each register's own counter. The
amounts accumulate inside the current period; a new period starts from
nothing, and a reboot inside an open period continues the amounts the ring
already holds for that period (the store hands the stored row to the
calculator on the period's first snapshot since boot). Energy used while the
logger was down, or priced but not yet synchronised, is priced at the first
reading after the start (marked estimated, never twice); counter jumps (a meter
replacement, or a meter that never published a telegram) move the baseline
instead of producing a giant amount.

**Persistence and retention.** The accepted schedule is stored on the
meter store's LittleFS volume and reloaded after every reboot. At ingest
time everything older than the start of the previous calendar month is
pruned, so at least the current and the previous month always remain
queryable.

**Documented bounds.** Payload ≤ 96 KiB per document (both paths) carrying
printable ASCII only (bytes 0x20–0x7E): the document must be **one single
line**, pretty-printed JSON with newlines or tabs is refused, so minify it
first (for example `jq -c`), JSON nesting ≤ 6 levels deep (`the document
nests too deeply` — the bound protects the parser's stack, the shared
format nests only a few levels), ≤ 1024 intervals per batch, ≤ 8192 stored
intervals (over 60 days of quarter-hour prices), ≤ 744 buckets per
aggregation (a full local month at hour resolution). A submission or query
over a bound is refused — payload
and batch problems as 400, storage problems as 500 — and never applies
partially.

**MQTT and HTTP together.** The paths are interchangeable for a single
device: an HTTP `POST` and an MQTT publish validate and apply through the
same code. The broker is not affected by an HTTP submission, so after a
reboot a retained MQTT document is applied again: keep the retained
message current (publish retained on every change) or do not use retained
messages at all, otherwise an old retained document can re-apply prices a
later HTTP `POST` had replaced.

### Importing historical periods (`populate`)

The console command `populate {hours|days|months}` imports historical
periods from a semicolon separated CSV file or a ringfile JSON file on the
LittleFS volume into one meter ring. After the ring selector the command asks
`input file on LittleFS (e.g. RINGmonths.csv or RINGmonths.json, empty line cancels): `
for the input file, relative to the volume root (typically `RINGmonths.csv` or
`RINGmonths.json`); an empty line cancels.

The ring files carry a record layout marker on the volume (the tariff
amounts moved from one per tariff — `t1`, `t2` — to one per direction of the
energy — `ti`, `te`, `tg` — so the old amounts would read back under the
wrong heading, and every record later grew the `nc` fixed costs
field). A volume whose marker names another layout rebuilds its
three rings empty once, and the log asks for a repopulate; a retained file
whose header disagrees with the current record size rebuilds the same way.
A configured capacity change instead resizes `months.rfs` through the
verified ring-library transaction and backfills missing monthly records to
37, preserving retained readings; hours and days keep the empty-rebuild path.
The tariff schedule and the import csv files on the volume are untouched.
Export the rings with `ring2csv` before flashing a firmware that bumps the
layout if the retained periods matter.

A `.json` input uses the exact `ringfile` document produced by
`GET /api/v3/ringfile?ring=<hours|days|months>` (or by `ring2json`). Its
`records` entries supply the cumulative `edT1`, `edT2`, `erT1`, `erT2` and
`gas` readings plus `ti`, `te`, `tG` and `nc`; the document's ring selector
must match the command's ring. The complete JSON document and every record
are validated before the first write, then those cumulative values are
written directly through the selected merge, overwrite or update mode. The
CSV consumption-anchor rules below apply only to CSV input. The same complete
document can be posted to `/api/v3/ringfile?ring=<hours|days|months>` with
`Content-Type: application/json`; that endpoint imports it with overwrite
semantics. Complete ringfile JSON imports are bounded to 64 KiB; other JSON
bodies retain the 20 KiB pinned-editor bound.

The file starts with a header line. Its first column must be the period-key
rubric of the selected ring: `YYMMDDHH` for hours, `YYMMDD` for days or `YYMM`
for months. The current quantity columns contain period consumption and yield,
not cumulative meter readings, and all five must be present exactly once:

|Column          |Ring value                 |Unit|
|----------------|---------------------------|----|
|`Import T1`     |import consumption T1      |kWh |
|`Import T2`     |import consumption T2      |kWh |
|`Export T1`     |export yield T1            |kWh |
|`Export T2`     |export yield T2            |kWh |
|`Gas consumption`|gas consumption           |m³  |
|`ti`            |import amount (used)       |€   |
|`te`            |export amount (returned)   |€   |
|`tg`            |gas amount                 |€   |
|`nc`            |fixed costs                |€   |

A blank or missing `ti`, `te` or `tg` is priced with the contract's rates at
the start of that period (T1/T2 averaged) and the row is flagged estimated;
where the contract has no price the amount is 0 and the row is flagged
unpriced (⚠). Supplied amounts are kept unchanged.

Legacy files whose quantity columns are named by OBIS code (with or without
the `*255` method suffix) remain accepted as cumulative-reading imports for
migration, under the same rubric and column rules. New exports always use the
English names above.

A file whose header names columns differently than the standard ones does
not fail outright in the console: it asks
`Import file column names are not standard - Continue (N/y)? ` — a `y`
(or `yes`) takes the value columns **positionally in the ring's own
consumption order** (Import T1, Import T2, Export T1, Export T2, Gas
consumption, `ti`, `te`, `tg`, `nc`), anything else (the empty line included)
cancels before a single line is read. The positional override still requires
the matching key rubric and all five quantity columns. The HTTP API has no
interactive override and refuses non-standard or mixed mappings.

In the normal named mapping, unknown non-empty columns are refused rather
than silently ignored; empty columns may be present. Every data line starts
with a period key whose width and calendar date match the selected ring and
carries the same number of columns as the header. Values must use finite
decimal grammar (hexadecimal floats and other `strtof` extensions are refused);
a blank quantity becomes 0. Embedded NUL bytes, truncated lines, column
overflow and stream read errors also reject the import. Duplicate periods,
malformed rows and invalid numbers reject the whole CSV before the first write. The
newest row is anchored to the latest accepted telegram (the import waits up
to 60 seconds for one when no telegram is retained), rows are sorted by
period, and each older cumulative reading is rebuilt as
`reading(older) = reading(newer) − consumption(newer)` on the rounded integer
millivalue grid. The oldest row is the baseline and carries zero quantity. A
blank or missing `ti`, `te`, `tg` or `nc` is stored anyway: the tariff amounts
become the entered period usage times the contract price at the start of the
period (the mean of the two registers), and `nc` becomes the contract's
recurring costs of that period. Without a contract price the amount stays 0
and the log says so.

The optional mode argument picks what happens to the records the ring
already holds:

|Mode (default)            |Effect                                                          |
|--------------------------|----------------------------------------------------------------|
|`merge`                   |keeps stored records and backfills only missing periods of the retained window; existing periods are left unchanged, and periods older than the ring capacity (73 hours, 47 days, 37 months) are refused and reported |
|`overwrite`               |replaces the ring with the validated file, so the file alone names the stored periods |
|`update`                  |only revises periods the ring already stores; every key it does not hold is refused as not stored, nothing is ever added |

An invalid header, a malformed or duplicate row, or an import that never
reaches a valid data line leaves the ring untouched in all three modes.

```
logger> populate hours overwrite
importing into the hours ring (overwrite).
input file on LittleFS (e.g. RINGmonths.csv, empty line cancels): RINGhours.csv

49 line(s) read, 49 edit(s) written, 0 line(s) rejected, 0 refused
logger> showring hours
```

### Exporting a ring (`ring2csv`)

The console command `ring2csv {hours|days|months}` writes one meter ring
back to the LittleFS volume as a semicolon separated csv file at the volume
root; it first asks for the file name — an empty answer keeps the default
`YYMMDDhhmm-<ring>.csv` (the wall-clock stamp of the export moment plus the
ring selector, so exports never overwrite each other), a plain name gets a
`.csv` suffix, and a name that tries
to leave the volume root is refused. The header starts with the selected
ring's key rubric (`YYMMDDHH`, `YYMMDD` or `YYMM`) and continues
`Import T1;Import T2;Export T1;Export T2;Gas consumption;ti;te;tg;nc`.
It is followed by one line per retained record, newest period first. Each
quantity is the period's consumption or yield against the immediately older
retained row at three decimals; the oldest baseline row carries zero. The
three tariff amounts and the network costs remain at two decimals. The file
is re-importable through `populate` when the same latest-telegram anchor is
used (the import reads the key from every line, so the row order is free),
and the `DSMRLOGGER` SMB share exposes it for inspection or editing on any
machine.

```
logger> ring2csv hours
exporting the hours ring.
new csv file name (empty = YYMMDDhhmm-hours.csv):
wrote 73 record(s) to 2611240735-hours.csv on the volume (newest first)
logger> populate hours overwrite
importing into the hours ring (overwrite).
input file on LittleFS (e.g. RINGmonths.csv, empty line cancels): 2611240735-hours.csv

73 line(s) read, 73 edit(s) written, 0 line(s) rejected, 0 refused
```

### Exporting a ring as JSON (`ring2json`)

`ring2json {hours|days|months} [json]` writes the exact JSON document returned
by `GET /api/v3/ringfile?ring=<hours|days|months>` to the LittleFS volume. It
uses the same cumulative readings, consumption deltas, amounts, row pins and
snapshot metadata as the API, newest period first. The filename prompt and
safety rules match `ring2csv`; an empty answer keeps
`YYMMDDhhmm-<ring>.json`, and a plain name gets the `.json` suffix. The resulting
file can be imported directly with `populate <ring> [mode] <file>.json`.

Input files land on the device through the storage partition image: drop
them into `storageImage/` — the folder the image is built from, and the
import csv files land at the volume root (the sample `RINGhours.csv`,
`RINGdays.csv` and `RINGmonths.csv` ship there). The day and month samples use
the corresponding `YYMMDD` and `YYMM` key rubrics —
rebuild and write `build/storage.bin` to the device. macOS Finder leaves
`.DS_Store` files in every folder it browses; the image is built from a
staged copy of the folder that filters `.DS_Store` (and AppleDouble `._`
companions) out, so Finder junk never reaches the LittleFS volume.

```
python $IDF_PATH/components/partition_table/parttool.py \
  -p PORT write_partition --partition-name storage --input build/storage.bin
```

Note: `ring_file_store` 0.1.4 keeps a per-handle slot directory cache. A
full-ring listing needs one storage scan per disk epoch; subsequent membership
and ranking queries use RAM. The directory and scan buffer use PSRAM-preferred
allocation during handle setup and before resize. Handle setup and resize report
allocation failure with `ESP_ERR_NO_MEM`; query paths do not allocate the directory.

## 7. RAM limits (documented target configuration)

|Item                                    |Size                                                            |
|----------------------------------------|----------------------------------------------------------------|
|Parser workspace (telegram + raw copy)  |`DSMR_DEFAULT_WORKSPACE_BYTES` ≈ 40 KB (2 × 12 KB + tables)     |
|Telegram history                        |2 records × (12 KB raw + up to 96 field snapshots) ≈ 23 KB each |
|Per-burst UART0 TX driver               |TX ring = frame length + 512 B, internal heap, only during a burst |
|Requirement                             |accommodates at least two maximum-sized telegram records        |

The module carries 8 MB of octal PSRAM (@80 MHz, verified at boot:
`Found 8MB PSRAM device`): the parser workspace, the staging record and the
telegram history are allocated with `heap_caps_malloc(MALLOC_CAP_SPIRAM)`
in `loggerReceiverInit()` and fall back to internal RAM when PSRAM is
absent. Only task code touches those buffers — never an ISR or a DMA
descriptor — so the radios, task stacks and drivers keep the internal DRAM
heap (~200 KB free at rest) entirely to themselves.

CSV API downloads take an 80-record snapshot in PSRAM-preferred memory, release
the store access lock before network writes, and send bounded chunks of at most
1 KiB. They do not allocate a per-export 12 KiB task stack or a whole-file
memory stream.

The oldest record is evicted first. Rejected candidates only update
diagnostics and counters; the last accepted record stays intact. HTTP
handlers copy consistent snapshots and never hold the receive-side lock while
writing to the network, so slow or disconnected browser clients have no
effect on UART reception.

## 8. Hardware verification

1. `idf.py -p PORT flash monitor` shows the board debug lines after boot.
2. Open the SPA, set the data-source slider to **Live data**, choose the P1
   RX polarity (Normal/Inverted) matching the interface board, choose the
   P1 Tx polarity (Normal/Inverted) for the forwarded copies, choose an
   interval (2–600 s), country and profile, then Save. The console shows
   `P1 RX on UART0 gpio 44, polarity ..., tx idles at ...` plus
   `receiving on UART 0 at ... baud, profile ...` and the status strip moves
   from *awaiting configuration* to *awaiting data* to *accepted telegram*.
   Every accepted telegram then also produces a
   `forwarded <n> bytes on UART0 TX, tx polarity ..., sent in <ms> ms,
   free heap <n>` line.
3. With a conditioned P1 signal on GPIO44, one telegram per configured
   interval is read into the Telegrams view; console and reception operate
   together. The TFT switches to the power screens with the first accepted
   telegram and shows the four watt-bar rows of `PHASE LOAD`. The rotary
   encoder walks the ten screens (`PHASE LOAD` → `ACTUAL` with its
   per-minute bars → `PHASE 1..3`/`TOTAL`
   with their red/green delivered/returned values and price boxes → the
   four `SYSTEM INFO` screens); the AUX button only lights a panel the
   idle timeout has darkened. The meter date/time is shown on the
   `SYSTEM INFO (Meter & net)` screen.
4. Power-cycle the device: the configuration survives and reception restarts.
5. Reserved peripheral pins (display, encoder, buttons, SD connector, I²C
   header) remain available for their board functions.
6. Belgian profile acceptance is pending: fixtures must be independently
   verified against Fluvius publications before release sign-off.

## 9. Repository notes

- Never remove existing functionality; this repository keeps Allman braces,
  2-space indentation, lowerCamelCase names and `//--` comments per
  `codingRules.md`.
- The Markdown files of this project stay in English and carry Buildnumber
  and Last update-date metadata near the top.
