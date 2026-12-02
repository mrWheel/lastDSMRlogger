#!/usr/bin/env python3
"""
Fetches electricity and gas tariffs (today plus, once published, tomorrow)
for lastDSMRlogger and hands the schedule to the device on two paths:

  * file - writes the records to 'tariffs.dat', the binary tariff file the
           logger reads back from its LittleFS storage volume (copy the
           file onto the DSMRLOGGER SMB share and restart the logger to
           load it);
  * MQTT - publishes the same schedule as one retained QoS 1 JSON document
           to the broker the logger subscribes to (existing behaviour).

The tool is split into two parts so an end user can adapt it to the
supplier the prices come from:

  part 1 - fetch_supplier_prices() retrieves the raw price data from the
           supplier REST API. Every supplier detail (URL, energy types,
           expected dates, time zone, ...) is a standard setting in the
           configuration blocks at the top of this file.
  part 2 - write_tariff_records() writes the actual records to the
           tariffs.dat file through one standard function; the layout of
           the records is documented in that function's docstring and is
           the only contract between the two parts.

Reads 'configEnergy.cfg' from the folder of this script by default.
Self-contained: uses only the Python standard library.
"""

import argparse
import configparser
import json
import math
import os
import secrets
import socket
import ssl
import struct
import sys
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime, timedelta, timezone
from pathlib import Path
from zoneinfo import ZoneInfo


# =====================================================================
# PART 1 CONFIGURATION - supplier API standard settings
# ---------------------------------------------------------------------
# Everything that names the supplier lives here. To take the prices
# from another supplier, adapt these settings and the two part 1
# functions fetch_supplier_prices() / build_price_schedule(); the file
# writer of part 2 keeps working as long as the records keep their keys.
# =====================================================================
SUPPLIER_NAME = "EnergyZero"
SUPPLIER_API_URL = "https://public.api.energyzero.nl/public/v1/prices"
SUPPLIER_ACCEPT = "application/json"
USER_AGENT = "DSMRlogger-TariffFetcher/2.0"

# Energy types and price intervals the supplier API understands.
ENERGY_TYPE_ELECTRICITY = "ENERGY_TYPE_ELECTRICITY"
ENERGY_TYPE_GAS = "ENERGY_TYPE_GAS"
INTERVAL_QUARTER = "INTERVAL_QUARTER"
INTERVAL_DAY = "INTERVAL_DAY"

# Expected price data: the schedule always covers COVERAGE_DAYS local
# days starting today (the day-ahead prices of tomorrow are expected
# from about DAY_AHEAD_PUBLISH_HOUR local time, so a cron entry runs
# this script shortly after that hour).
LOCAL_TIME_ZONE = "Europe/Amsterdam"
COVERAGE_DAYS = 2
DAY_AHEAD_PUBLISH_HOUR = 14

HTTP_TIMEOUT_S = 15
CA_FILE = "/etc/ssl/cert.pem"  # used when present, system default otherwise

# =====================================================================
# PART 2 CONFIGURATION - tariffs.dat standard settings
# ---------------------------------------------------------------------
# The binary format below mirrors serializeSchedule() in the firmware
# component components/logger_tariffs/logger_tariffs.c; the record
# layout is documented in write_tariff_records().
# =====================================================================
TARIFF_FILE_NAME = "tariffs.dat"
TARIFF_FILE_MAGIC = b"LDTF"
TARIFF_FILE_VERSION = 2
TARIFF_PRESENCE_IMPORT = 0x01
TARIFF_PRESENCE_EXPORT = 0x02
TARIFF_PRESENCE_GAS = 0x04
TARIFF_CURRENCY = "EUR"
TARIFF_STORED_INTERVALS_MAX = 8192  # the firmware's stored-interval bound
TARIFF_EPOCH_MIN = 946684800        # 2000-01-01T00:00:00Z
TARIFF_EPOCH_MAX = 4102444800       # 2100-01-01T00:00:00Z
PRICE_DECIMALS = 4

# =====================================================================
# MQTT delivery (existing functionality - the broker settings come from
# the [mqtt] section of configEnergy.cfg, the topic from [logger])
# =====================================================================
CONFIG_FILE_NAME = "configEnergy.cfg"
MQTT_DEFAULT_PORT = 1883
MQTT_KEEPALIVE_S = 60


# =====================================================================
# Built-in minimal MQTT v3.1.1 client (no external libraries needed)
# =====================================================================
class MinimalMQTTClient:
    def __init__(self, client_id: str, username: str = "", password: str = ""):
        self.client_id = client_id.encode("utf-8")
        self.username = username.encode("utf-8") if username else None
        self.password = password.encode("utf-8") if password else None
        self.sock = None

    @staticmethod
    def _encode_str(data: bytes) -> bytes:
        return struct.pack("!H", len(data)) + data

    @staticmethod
    def _encode_remaining_length(length: int) -> bytes:
        encoded = bytearray()
        while True:
            digit = length % 128
            length //= 128
            if length > 0:
                digit |= 0x80
            encoded.append(digit)
            if length == 0:
                break
        return bytes(encoded)

    def connect(self, host: str, port: int, use_tls: bool = False, ca_file: str = "", timeout: int = 10):
        raw_sock = socket.create_connection((host, port), timeout=timeout)
        if use_tls:
            context = ssl.create_default_context()
            try:
                if ca_file:
                    context.load_verify_locations(cafile=ca_file)
                self.sock = context.wrap_socket(raw_sock, server_hostname=host)
            except Exception:
                raw_sock.close()
                raise
        else:
            self.sock = raw_sock

        # Build the CONNECT packet (MQTT 3.1.1)
        var_header = bytearray(b"\x00\x04MQTT\x04")
        connect_flags = 0x02  # Clean session
        if self.username is not None:
            connect_flags |= 0x80
        if self.password is not None:
            connect_flags |= 0x40
        var_header.append(connect_flags)
        var_header.extend(struct.pack("!H", MQTT_KEEPALIVE_S))

        payload = bytearray(self._encode_str(self.client_id))
        if self.username is not None:
            payload.extend(self._encode_str(self.username))
        if self.password is not None:
            payload.extend(self._encode_str(self.password))

        remaining = bytes(var_header) + bytes(payload)
        packet = b"\x10" + self._encode_remaining_length(len(remaining)) + remaining
        self.sock.sendall(packet)

        # Wait for the CONNACK (4 bytes: 0x20, 0x02, flags, return_code)
        connack = self._recv_exact(4)
        if connack[:3] != b"\x20\x02\x00":
            raise ConnectionError("Invalid MQTT CONNACK received.")
        if connack[3] != 0:
            raise ConnectionError(f"MQTT connection refused (code {connack[3]}).")

    def publish(self, topic: str, message: str, retain: bool = True):
        topic_bytes = self._encode_str(topic.encode("utf-8"))
        msg_bytes = message.encode("utf-8")
        packet_id = b"\x00\x01"
        remaining = topic_bytes + packet_id + msg_bytes
        header_byte = 0x33 if retain else 0x32  # QoS 1
        packet = bytes([header_byte]) + self._encode_remaining_length(len(remaining)) + remaining
        self.sock.sendall(packet)
        if self._recv_exact(4) != b"\x40\x02" + packet_id:
            raise ConnectionError("Invalid MQTT PUBACK received.")

    def disconnect(self):
        if self.sock:
            try:
                self.sock.sendall(b"\xe0\x00")
            except OSError:
                pass
            finally:
                self.sock.close()
                self.sock = None

    def _recv_exact(self, num_bytes: int) -> bytes:
        buf = bytearray()
        while len(buf) < num_bytes:
            chunk = self.sock.recv(num_bytes - len(buf))
            if not chunk:
                raise ConnectionError("MQTT connection closed unexpectedly")
            buf.extend(chunk)
        return bytes(buf)


# =====================================================================
# PART 1 - fetch the supplier data (API) and build the records
# =====================================================================
def _http_get_json(url: str) -> dict:
    context = ssl.create_default_context(cafile=CA_FILE if Path(CA_FILE).is_file() else None)
    request = urllib.request.Request(url, headers={
        "Accept": SUPPLIER_ACCEPT,
        "User-Agent": USER_AGENT,
    })
    with urllib.request.urlopen(request, timeout=HTTP_TIMEOUT_S, context=context) as response:
        result = json.load(response)
    if not isinstance(result, dict):
        raise ValueError(f"{SUPPLIER_NAME} returned no JSON object.")
    return result


def fetch_supplier_prices(date_local: datetime, energy_type: str, interval: str) -> dict:
    """
    Standard API fetch of part 1: retrieves one price series from the
    supplier endpoint SUPPLIER_API_URL (the electricity series of today
    also carries tomorrow as soon as the supplier has published it).

    date_local: date to request, sent in the supplier's dd-mm-yyyy form
    energy_type: ENERGY_TYPE_ELECTRICITY or ENERGY_TYPE_GAS
    interval:    INTERVAL_QUARTER (electricity) or INTERVAL_DAY (gas)

    Returns the raw JSON object the supplier answered. To take the
    prices from another supplier, adapt this function and the parsers
    below - the records handed to part 2 keep their shape.
    """
    params = {
        "date": date_local.strftime("%d-%m-%Y"),
        "energyType": energy_type,
        "interval": interval,
    }
    url = f"{SUPPLIER_API_URL}?{urllib.parse.urlencode(params)}"
    return _http_get_json(url)


def parse_zulu(ts: str) -> datetime:
    value = datetime.fromisoformat(ts.replace("Z", "+00:00"))
    if value.utcoffset() is None:
        raise ValueError(f"{SUPPLIER_NAME}: time zone missing in timestamp {ts}")
    return value.astimezone(timezone.utc)


def format_zulu(dt: datetime) -> str:
    return dt.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def price_slots(response, start, end, label):
    entries = response.get("base_with_vat")
    if not isinstance(entries, list):
        raise ValueError(f"{SUPPLIER_NAME} {label}: base_with_vat field missing or invalid.")

    slots = {}
    for entry in entries:
        slot_start = parse_zulu(entry["start"])
        slot_end = parse_zulu(entry["end"])
        if slot_end <= slot_start:
            raise ValueError(f"{SUPPLIER_NAME} {label}: invalid price interval.")
        if slot_start >= end or slot_end <= start:
            continue
        price = float(entry["price"]["value"])
        if not math.isfinite(price):
            raise ValueError(f"{SUPPLIER_NAME} {label}: invalid price.")
        key = (slot_start, slot_end)
        if key in slots and slots[key] != price:
            raise ValueError(f"{SUPPLIER_NAME} {label}: contradictory prices for the same interval.")
        slots[key] = price

    result = []
    for (slot_start, slot_end), price in sorted(slots.items()):
        if result and slot_start < result[-1][1]:
            raise ValueError(f"{SUPPLIER_NAME} {label}: overlapping price intervals.")
        result.append((slot_start, slot_end, price))
    return result


def build_price_schedule(tariffs_cfg, now=None):
    now = datetime.now(timezone.utc) if now is None else now
    local_now = now.astimezone(ZoneInfo(LOCAL_TIME_ZONE))
    today = local_now.replace(hour=0, minute=0, second=0, microsecond=0)
    start = today.astimezone(timezone.utc)
    end = (today + timedelta(days=COVERAGE_DAYS)).astimezone(timezone.utc)

    # One request for today already returns tomorrow, once published.
    electricity = fetch_supplier_prices(today, ENERGY_TYPE_ELECTRICITY, INTERVAL_QUARTER)
    gas = fetch_supplier_prices(today, ENERGY_TYPE_GAS, INTERVAL_DAY)
    electric_slots = price_slots(electricity, start, end, "electricity")
    gas_slots = price_slots(gas, start, end, "gas")
    if not any(a <= now < b for a, b, _ in electric_slots):
        raise ValueError(f"No current electricity tariff received from {SUPPLIER_NAME}.")
    if not any(a <= now < b for a, b, _ in gas_slots):
        raise ValueError(f"No current gas tariff received from {SUPPLIER_NAME}.")

    imp_extra = tariffs_cfg["import_surcharge_kwh"] + tariffs_cfg["energy_tax_kwh"]
    gas_extra = tariffs_cfg["gas_surcharge_m3"] + tariffs_cfg["energy_tax_m3"]
    export_extra = tariffs_cfg["export_surcharge_kwh"]
    intervals = []
    for a, b, price in electric_slots:
        # A quarter-hour only gets a price when the gas day covers it fully.
        gas_price = next((value for day_start, day_end, value in gas_slots
                          if day_start <= a and b <= day_end), None)
        if gas_price is None:
            continue
        intervals.append({
            "start": format_zulu(a),
            "end": format_zulu(b),
            "importPricePerKwh": round(price + imp_extra, PRICE_DECIMALS),
            "exportPricePerKwh": round(price + export_extra, PRICE_DECIMALS),
            "gasPricePerM3": round(gas_price + gas_extra, PRICE_DECIMALS),
        })
    if not any(parse_zulu(item["start"]) <= now < parse_zulu(item["end"]) for item in intervals):
        raise ValueError("No current quarter-hour with both an electricity and a gas price received.")
    if len(intervals) < len(electric_slots):
        print("Quarter-hours without a valid gas price were skipped.", file=sys.stderr)
    return {"schemaVersion": 1, "currency": TARIFF_CURRENCY, "intervals": intervals}


# =====================================================================
# PART 2 - write the actual records to the tariffs.dat file
# =====================================================================
def _encode_uvarint(value: int) -> bytes:
    # Unsigned LEB128: seven data bits per byte, high bit set on every
    # byte that is followed by another one.
    encoded = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value != 0:
            byte |= 0x80
        encoded.append(byte)
        if value == 0:
            break
    return bytes(encoded)


def write_tariff_records(records, currency, output_path):
    """
    Writes the actual tariff records to the binary tariffs.dat file the
    logger reads back from its LittleFS storage volume. The layout below
    matches serializeSchedule() in the firmware component
    components/logger_tariffs/logger_tariffs.c byte for byte.

    Layout of the file
    ==================

    Header:
      offset  size   field
      0       4      magic text 'LDTF'
      4       2      format version, uint16 little-endian (here: 2)
      6       2      currency text length, uint16 little-endian
      8       var    currency text, three ASCII letters (e.g. 'EUR')
      then    4      number of records, uint32 little-endian

    Records: exactly that many, ordered by ascending start (oldest
    interval first). Each record:
      size   field
      1..10  start delta over the previous record's start as an unsigned
             LEB128 varint (the first record stores its absolute start
             seconds)
      1..10  duration in seconds (end minus start, always above 0), the
             same unsigned LEB128 varint
      4      import price per kWh, IEEE-754 binary32, little-endian
      4      export price per kWh, IEEE-754 binary32, little-endian
      4      gas price per m3, IEEE-754 binary32, little-endian
      1      presence bits of the three prices in the order above:
             0x01 import, 0x02 export, 0x04 gas. A cleared bit marks the
             price unknown (its stored value is then ignored); at least
             one bit must be set per record.
    The file ends right after the last presence byte - no padding and no
    checksum. On any inconsistency the logger simply starts with an
    empty schedule, it never takes the file as half valid.

    records: iterable of dicts, one dict per interval, with the keys
      'start', 'end'         'YYYY-MM-DDTHH:MM:SSZ' UTC strings (start
                             inclusive, end exclusive, end strictly after
                             start, both inside the firmware's supported
                             window 2000..2100)
      'importPricePerKwh'    optional number; None or absent = unknown
      'exportPricePerKwh'    optional number; None or absent = unknown
      'gasPricePerM3'        optional number; None or absent = unknown
    At least one of the three prices must be set per record and the
    records may touch but never overlap.

    currency:    the three-letter currency code stored in the header.
    output_path: path of the tariffs.dat file to (re)write; the bytes go
                 to a temporary name first and are moved into place, so
                 an interrupted run never leaves a half-written file.

    Returns the number of records written. Raises ValueError for a
    schedule the device would refuse.

    Adapting this tool to another supplier: this function only knows the
    record dicts above. Build those in part 1 whatever the supplier API
    returns, and this writer keeps working unchanged.
    """
    if not isinstance(currency, str) or len(currency) != 3 or not currency.isalpha():
        raise ValueError("currency must be a three-letter code")

    parsed = []
    for record in records:
        try:
            start = int(parse_zulu(record["start"]).timestamp())
            end = int(parse_zulu(record["end"]).timestamp())
        except (KeyError, ValueError, TypeError) as error:
            raise ValueError(f"invalid interval timestamps: {error}") from error

        import_price = record.get("importPricePerKwh")
        export_price = record.get("exportPricePerKwh")
        gas_price = record.get("gasPricePerM3")
        for name, price in (("importPricePerKwh", import_price),
                            ("exportPricePerKwh", export_price),
                            ("gasPricePerM3", gas_price)):
            if price is not None and not math.isfinite(float(price)):
                raise ValueError(f"{name} must be a finite number or None")

        if end <= start:
            raise ValueError("the interval end must be after its start")
        if start < TARIFF_EPOCH_MIN or end > TARIFF_EPOCH_MAX:
            raise ValueError("the interval falls outside the supported window 2000..2100")
        if import_price is None and export_price is None and gas_price is None:
            raise ValueError("every record must carry at least one price")

        parsed.append((start, end, import_price, export_price, gas_price))

    if not parsed:
        raise ValueError("the records list is empty")
    if len(parsed) > TARIFF_STORED_INTERVALS_MAX:
        raise ValueError(f"the schedule exceeds {TARIFF_STORED_INTERVALS_MAX} records")

    parsed.sort(key=lambda item: (item[0], item[1]))
    for index in range(1, len(parsed)):
        previous = parsed[index - 1]
        if parsed[index][0] < previous[1] or parsed[index][0] <= previous[0]:
            raise ValueError("overlapping records in the schedule")

    payload = bytearray()
    payload += TARIFF_FILE_MAGIC
    payload += struct.pack("<H", TARIFF_FILE_VERSION)
    currency_bytes = currency.upper().encode("ascii")
    payload += struct.pack("<H", len(currency_bytes))
    payload += currency_bytes
    payload += struct.pack("<I", len(parsed))

    previous_start = 0
    for start, end, import_price, export_price, gas_price in parsed:
        payload += _encode_uvarint(start - previous_start)
        payload += _encode_uvarint(end - start)
        payload += struct.pack("<f", float(import_price) if import_price is not None else 0.0)
        payload += struct.pack("<f", float(export_price) if export_price is not None else 0.0)
        payload += struct.pack("<f", float(gas_price) if gas_price is not None else 0.0)

        presence = 0
        if import_price is not None:
            presence |= TARIFF_PRESENCE_IMPORT
        if export_price is not None:
            presence |= TARIFF_PRESENCE_EXPORT
        if gas_price is not None:
            presence |= TARIFF_PRESENCE_GAS
        payload.append(presence)
        previous_start = start

    output_path = Path(output_path)
    temporary_path = output_path.with_name(output_path.name + ".tmp")
    temporary_path.write_bytes(bytes(payload))
    os.replace(temporary_path, output_path)
    return len(parsed)


# =====================================================================
# Configuration file and MQTT topic helpers
# =====================================================================
def load_config(config_path):
    cfg = configparser.ConfigParser(interpolation=None)
    with config_path.open(encoding="utf-8") as source:
        cfg.read_file(source)
    return cfg


def resolve_topic(cfg):
    hostname = cfg.get("logger", "hostname").strip().lower()
    if hostname.endswith(".local"):
        hostname = hostname[:-6]
    suffix = cfg.get("logger", "topic").strip().strip("/")
    topic = f"{hostname}/{suffix}"
    if not hostname or "/" in hostname or not suffix or any(c in topic for c in "+#\x00"):
        raise ValueError("Invalid hostname or topic in [logger].")
    return topic


def resolve_ca_file(cfg, config_dir):
    raw = cfg.get("mqtt", "ca_file", fallback="").strip()
    return str((config_dir / raw).resolve()) if raw else ""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("config", nargs="?", type=Path,
                        default=Path(__file__).resolve().with_name(CONFIG_FILE_NAME))
    parser.add_argument("--dry-run", action="store_true",
                        help="fetch the tariffs and show the JSON, without publishing or writing the file")
    parser.add_argument("--output", type=Path, default=None,
                        help=f"path of the {TARIFF_FILE_NAME} file to write "
                             f"(default: {TARIFF_FILE_NAME} beside the config file)")
    args = parser.parse_args()

    try:
        cfg = load_config(args.config)
        topic = resolve_topic(cfg)
        keys = ("import_surcharge_kwh", "energy_tax_kwh", "gas_surcharge_m3", "energy_tax_m3")
        tariffs_cfg = {key: cfg.getfloat("tariffs", key) for key in keys}
        export = cfg.get("tariffs", "export_surcharge_kwh", fallback="").strip()
        if not export:
            raise ValueError("Set [tariffs] export_surcharge_kwh. Use 0 for the VAT-included market price as export price.")
        tariffs_cfg["export_surcharge_kwh"] = float(export)
        if not all(math.isfinite(price) for price in tariffs_cfg.values()):
            raise ValueError("Invalid number in [tariffs].")

        if not args.dry_run:
            mqtt_host = cfg.get("mqtt", "host").strip()
            mqtt_port = cfg.getint("mqtt", "port", fallback=MQTT_DEFAULT_PORT)
            mqtt_user = cfg.get("mqtt", "username", fallback="")
            mqtt_client_id = cfg.get("mqtt", "client_id", fallback="").strip()
            if not mqtt_client_id:
                mqtt_client_id = "tariff-pub-" + secrets.token_hex(6)
            if "\x00" in mqtt_client_id or len(mqtt_client_id.encode("utf-8")) > 65535:
                raise ValueError("Invalid MQTT client_id in [mqtt].")
            mqtt_password = cfg.get("mqtt", "password", fallback="")
            mqtt_tls = cfg.getboolean("mqtt", "tls", fallback=False)
            ca_file = resolve_ca_file(cfg, args.config.resolve().parent)
            if not mqtt_host or mqtt_host == "YOUR_MQTT_BROKER" or not 1 <= mqtt_port <= 65535:
                raise ValueError("Set a valid broker address and port in [mqtt].")
            if mqtt_password and not mqtt_user:
                raise ValueError("Set [mqtt] username as well when using a password.")

        schedule = build_price_schedule(tariffs_cfg)
        payload = json.dumps(schedule, separators=(",", ":"), allow_nan=False)
        if args.dry_run:
            print(json.dumps(schedule, indent=2))
            return 0

        output_path = args.output if args.output is not None else \
            args.config.resolve().parent / TARIFF_FILE_NAME
        written = write_tariff_records(schedule["intervals"], schedule["currency"], output_path)
        print(f"{written} records written to {output_path}.")

        mqtt = MinimalMQTTClient(mqtt_client_id, mqtt_user, mqtt_password)
        try:
            mqtt.connect(mqtt_host, mqtt_port, mqtt_tls, ca_file)
            mqtt.publish(topic, payload, retain=True)
        finally:
            mqtt.disconnect()
        print(f"{len(schedule['intervals'])} intervals confirmed by the broker on {topic}.")
        return 0
    except urllib.error.HTTPError as error:
        print(f"{SUPPLIER_NAME} HTTP {error.code}: {error.reason}", file=sys.stderr)
    except (OSError, ValueError, TypeError, KeyError, configparser.Error) as error:
        print(f"Error: {error}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
