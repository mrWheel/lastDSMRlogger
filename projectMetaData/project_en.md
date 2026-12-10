<!--
fileVersion: [3] - 10-12-2026 - 14:19
Buildnumber: 1
Last update-date: 2026-12-10
-->
# lastDSMRlogger

## Overview

lastDSMRlogger is a complete, self-contained P1 smart-meter logger for the
ESP32-S3, built for the TFT LCD Display EC11 and the
<a href="https://willem.aandewiel.nl/index.php/2026/05/19/tft-lcd-display-ec11-piggy-back-board/" target="_blank" rel="noopener">Piggyback Board</a>. The logger
reads the telegrams that smart meters send out on their
P1 port, validates and decodes them with the parserDSMR library
(framing, CRC check, country and protocol profiles, OBIS field decoding and
M-Bus submeter interpretation)
and makes every result available on the local network and on the device's own
TFT screen — without a cloud account, without an external service,
without vendor lock-in.

The project was created to give energy-conscious households and `makers`
a small, readable and fully documented logger that answers the
practical questions around a P1 meter: what is flowing through my
connection right now, what it has cost this month, and whether I can keep the
history locally in a reliable format. It shows live
power bars per phase on the panel and in the browser, stores
cumulative counters per hour, day and month on its own LittleFS volume, and
values every period with manual tariff prices or with a dynamic
price schedule supplied by your own supplier integration.

The main features: 
- a single-page web application
with which you can query and configure nearly everything from the device:
telegrams, live power per phase, stored periods, graphs,
tariffs, status and settings, including an Edit view that
restores stored periods transactionally; 
- a
telnet console for diagnostics, csv import/export,
settings ini export/import and volume management; 
- a read/write SMB share
of the storage volume; 
- MQTT publication of the latest telegram plus a
QoS 1 subscription for dynamic tariff schedules; 
- TFT screens on
the device itself (power bars, import/export per channel with active
prices and system information), fully operated with the board's
rotary encoder. Telegrams are kept in RAM, counted
with honest reception statistics and forwarded byte-for-byte on
the UART0 TX pin for a second receiver.

The target audience is the homeowner with a P1 meter who wants local insight and
history, and the developer who wants a worked-out example of a
solid embedded application: versioned settings with migration,
idempotent Wi-Fi recovery, per-channel control slots, durable
journal-based ring operations, a bounded tariff validator and
host-side Python publishers for real (EnergyZero) and random
test prices.

Technically the device is an ESP32-S3 (8 MB flash, 8 MB octal PSRAM) on
the EC11 piggyback board (ST7789 TFT, rotary encoder, buttons). The meter
hangs on the fixed UART0 pins (RX GPIO44, TX GPIO43); the polarity of both
lines can be set to "Non-Inverting" or "Inverting". The
meter store keeps three ring files (49 hours, 32 days, 25 months).

The firmware runs on any ESP32-S3 N8R8 board. For the best experience, use the
<a href="https://willem.aandewiel.nl/index.php/2026/05/19/tft-lcd-display-ec11-piggy-back-board/" target="_blank" rel="noopener">Piggyback Board</a> with a TFT LCD and a rotary encoder.

## Features

- P1 reception via <a href="https://github.com/mrWheel/parserDSMR" target="_blank" rel="noopener">parserDSMR</a> with per-frame CRC and profile validation, honest counters and UART0 TX forwarding
- Single-page web app with which everything can be queried and configured, including a transactional history editor
- Meter rings on LittleFS (49 hours / 32 days / 25 months) with csv import/export and SMB share
- Dynamic tariffs via MQTT (retained QoS 1) or HTTP POST, with time-weighted hour/day/month averages
- Live power on the TFT panel, operated with the rotary encoder, and in the browser
- Telnet console with ini export/import, migration of <a href="https://willem.aandewiel.nl/index.php/2024/09/24/slimme-meter-uitlezer-nieuwe-functionaliteit/" target="_blank" rel="noopener">DSMRlogger32</a> files and various query commands

## Installation

Connect the board to the USB port of your computer, open the site and flash the software to the board.
Flash both the
firmware and the file system the first time; flash only the firmware for later
firmware updates, because re-flashing the file system erases the stored
history.

## Usage

Open the SPA and set the data source, RX/TX polarity,
read interval, country and profile in Settings, then view Telegrams or
Phase Load. Publish a price schedule with `tools/getPrices.py` (real
prices) or `tools/randomEnergyTariffs.py` (test prices), or POST it to
`/api/v3/newTariffs`. Use the telnet console (`telnet <ip> 23`) for
`ring2csv`, `populate`, `settings save` and diagnostics, and the SMB share
`DSMRLOGGER` to reach the volume from any desktop (within your own network).

## Requirements

- The firmware runs on any ESP32-S3 board with 8 MiB flash memory and 8 MiB PSRAM. For the best experience, use the esp32_s3_piggyback board with a TFT LCD and a rotary encoder.
- A smart meter as used in the Netherlands, Belgium, Hungary, Sweden, Finland, Lithuania, Ireland, Luxembourg and Switzerland.

## License

This project is licensed under the MIT license.
