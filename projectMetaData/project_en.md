<!--
fileVersion: [2] - 09-12-2026 - 08:11
-->
# lastDSMRlogger

## Overview

lastDSMRlogger is a complete, self-contained P1 smart-meter logger for the
ESP32-S3, built as a native ESP-IDF 6.0.2 application for the TFT LCD
Display EC11 Piggyback Board v3. It reads the telegrams a Dutch or Belgian
smart meter publishes on its P1 port, validates and decodes them with the
parserDSMR component (framing, CRC check, country and protocol profiles,
OBIS field decoding and M-Bus submeter interpretation), and makes every
result available on the local network and on the device's own TFT panel —
no cloud account, no external service, no vendor lock-in.

The project was created to give energy-conscious households and tinkerers a
small, readable and fully documented logger that answers the practical
questions around a P1 meter: what is flowing through my connection right
now, what did it cost me this month, and can I keep the history locally in
a form I trust. It shows live per-phase power bars on the panel and in the
browser, stores cumulative readings per hour, day and month on a dedicated
LittleFS volume, and values every period with either manual tariff prices
or a dynamic price schedule pushed from your own supplier integration.

Its main features: a single-page web application with twelve views
(Settings, Telegrams, Phase Load, Show RingFile, an Edit view that revises
stored periods transactionally, Hours/Days/Months/Actual graphs, a Status
report, Tariffs and a live API listing); a telnet console with eighteen commands for
diagnostics, csv import/export, settings ini export/import and volume
maintenance; a read/write SMB share of the storage volume; MQTT
publication of the latest telegram plus a QoS 1 subscription for dynamic
tariff schedules; and nine on-device TFT screens (power bars, per-channel
import/export with active prices, and three system-information screens)
navigated with the board's rotary encoder. Telegrams are retained in RAM,
counted with honest reception statistics, and forwarded byte-for-byte on
the UART0 TX pin for a second consumer.

The target audience is homeowners with a P1-capable meter who want local
insight and history, and developers who want a worked example of a serious
ESP-IDF application: versioned NVS settings with migration, idempotent
Wi-Fi recovery, control slots per channel, durable journal-based ring
edits, a bounded tariff validator, and host-side Python publishers for
real (EnergyZero) and random test prices.

Technically the device is an ESP32-S3 (8 MB flash, 8 MB octal PSRAM) on the
EC11 piggy-back board (ST7789 TFT, rotary encoder, buttons). The meter
hangs on fixed UART0 pins (RX GPIO44, TX GPIO43) while the console runs on
USB-Serial-JTAG; polarity of both lines is a setting. The SPA, the telnet
console, the SMB share and MQTT are re-armed through one idempotent
startup path on every Wi-Fi join. The meter store keeps three ring files
(49 hours, 32 days, 25 months) with nine values per record including the
three tariff amounts and prorated network costs; the tariff store keeps one
compact binary document fed by both MQTT and HTTP.

It works like this: the meter sends a telegram, the parser accepts or
rejects it with exact counters, the SPA and panel refresh from one owner
task, the store minutes out the used energy at the active price, and every
hour, day and month closes as a stored period — downloadable as csv,
editable through the browser, shareable over SMB, and always queryable
offline at `http://<hostname>.local/`.

## Features

- P1 reception via parserDSMR with per-frame CRC and profile validation, honest counters and UART0 TX forwarding
- Single-page web app with twelve views over one WebSocket, including a transactional history editor
- Meter rings on LittleFS (49 hours / 32 days / 25 months) with csv import/export and SMB share
- Dynamic tariffs over MQTT (retained QoS 1) or HTTP POST, with time-weighted hourly/daily/monthly averages
- Live power on the on-device TFT panel (nine screens, encoder navigation) and in the browser
- Telnet console (18 commands) and versioned NVS settings with ini export/import and migration
- Robust Wi-Fi recovery: backoff, deadlines, idempotent service re-arm, captive-portal provisioning

## Installation

Flash with ESP-IDF 6.0.2: `idf.py set-target esp32s3`, `idf.py build`,
`idf.py -p /dev/cu.usbmodem… flash monitor`. Wire the meter's P1 port
through a conditioning interface to the board's UART0 RX pad, power on,
provision Wi-Fi via the captive portal `lastDSMRlogger-Setup`, then open
`http://lastlogger.local/` (or the reported IP). Full wiring and build
instructions are in the repository README.

## Usage

Open the SPA and set the data source, RX/TX polarity, read interval,
country and profile in Settings, then watch Telegrams or Phase Load.
Publish a price schedule with `tools/getPrices.py` (real prices) or
`tools/randomEnergyTariffs.py` (test prices), or POST it to
`/api/v3/newTariffs`. Use the telnet console (`telnet <ip> 23`) for
`ring2csv`, `populate`, `settings save` and diagnostics, and the SMB share
`DSMRLOGGER` to reach the volume from any desktop.

## Requirements

- ESP-IDF 6.0.2 for building; an ESP32-S3 TFT LCD EC11 Piggyback Board v3 as target
- A P1-capable smart meter with a 3.3 V-compatible conditioned signal on UART0 RX
- Python 3.8 or higher on the host for the supplier/publisher tools

## License

This project is licensed under the MIT license.

## Contact

Questions and issues: the GitHub repository
[github.com/mrWheel/lastDSMRlogger](https://github.com/mrWheel/lastDSMRlogger),
or via [willem.aandewiel.nl](https://willem.aandewiel.nl/).
