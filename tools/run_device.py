#!/usr/bin/env python3
#-- ==========================================================================
#-- lastDSMRlogger - run/verify/driver script for one device on the LAN
#-- File: tools/run_device.py - host-side harness for the run-skill
#-- Date: 2026-12-16
#--
#-- The firmware runs on an ESP32-S3 on the local network, so "running the
#-- app" means: build it, push it over the air, then drive the running
#-- device over HTTP (the SPA and the /api/v3 surface), telnet (the console)
#-- and headless Chrome (the SPA GUI, via the DevTools protocol). This
#-- script is that harness; the run-skill in .claude/skills/run-lastdsmrlogger
#-- documents it. Python stdlib only - the OTA wire protocol, the telnet
#-- socket and a minimal DevTools-protocol WebSocket client are all here.
#--
#-- usage: python3 tools/run_device.py <command> [args]
#--   build                          idf.py build under the IDF 6.0.2 script
#--   ota <host>                     push build/lastDSMRlogger.bin (retries)
#--   verify <host>                  device + status summary over HTTP
#--   telnet <host> <command>...     run console commands, print the answers
#--   shot <host> <out.png>          headless-Chrome screenshot of the SPA
#--   flow <host> <before.png> <after.png>
#--                                  open the SPA, walk to Edit, load the ring,
#--                                  edit one consumption value without saving,
#--                                  read the state line and take screenshots
#-- ==========================================================================

import base64
import json
import os
import socket
import socketserver
import struct
import subprocess
import sys
import threading
import time
import urllib.request
from pathlib import Path

CHROME = "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
IDF_ACTIVATE = os.path.expanduser("~/.espressif/tools/activate_idf_v6.0.2.sh")
OTA_MAGIC = b"OTAMGR01"
OTA_PORT = 3232
REPO = Path(__file__).resolve().parent.parent


#-- ------------------------------------------------------------------ HTTP

def http_get_json(url, timeout=15.0):
    with urllib.request.urlopen(url, timeout=timeout) as response:
        body = response.read().decode("utf-8", errors="replace")

    return json.loads(body)


#-- --------------------------------------------------------------- telnet

def telnet(host, commands, wait=1.5):
    sock = socket.create_connection((host, 23), timeout=8)
    sock.settimeout(wait)
    chunks = []

    def drain(deadline):
        while time.time() < deadline:
            try:
                part = sock.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                return
            if not part:
                return
            chunks.append(part)

    drain(time.time() + 0.5)

    for command in commands:
        sock.sendall(command.encode() + b"\r\n")
        drain(time.time() + wait)

    sock.close()
    return strip_telnet_negotiation(b"".join(chunks)).decode("utf-8", errors="replace")


def strip_telnet_negotiation(data):
    #-- The console negotiates server-side echo with IAC sequences; drop
    #-- them (and keep the payloads of any subnegotiation) so the printed
    #-- answers stay readable.
    out = bytearray()
    index = 0
    length = len(data)

    while index < length:
        byte = data[index]

        if byte != 0xFF:
            out.append(byte)
            index += 1
            continue

        if index + 1 >= length:
            break

        command = data[index + 1]

        if command == 0xFF:
            out.append(0xFF)
            index += 2
        elif command in (0xFA, 0xEB):
            #-- Subnegotiation: skip to its end (the console sends none).
            end = data.find(b"\xff\xf0", index)
            index = (end + 3) if end >= 0 else length
        elif command in (0xFB, 0xFC, 0xFD, 0xFE):
            index += 3
        else:
            index += 2

    return bytes(out)


#-- ---------------------------------------------------------------- OTA push

def ota_push(host, firmware):
    image = firmware.read_bytes()
    header = OTA_MAGIC + struct.pack(">I", len(image))

    sock = socket.create_connection((host, OTA_PORT), timeout=180)
    sock.sendall(header)
    sock.sendall(image)

    response = b""

    while not response.endswith(b"\n"):
        part = sock.recv(256)
        if not part:
            break
        response += part

    sock.close()
    text = response.decode("utf-8", errors="replace").strip()

    if not text.startswith("OK"):
        raise RuntimeError(f"device refused the push: {text or 'connection closed'}")

    return text


def ota_with_retry(host, firmware, attempts=8):
    last_error = None

    for attempt in range(attempts):
        try:
            return ota_push(host, firmware)
        except OSError as error:
            last_error = error
            print(f"attempt {attempt}: {error} - retrying in 5 s", flush=True)
            time.sleep(5)

    raise last_error


#-- ------------------------------------------- minimal DevTools WebSocket

class DevTools:
    #-- A plain WebSocket client for the Chrome DevTools endpoint: the
    #-- handshake, the masked client frames and the unmasked server frames,
    #-- enough for the handful of CDP calls and screenshots the flow needs.
    def __init__(self, ws_url):
        from urllib.parse import urlparse

        parsed = urlparse(ws_url)
        self.sock = socket.create_connection((parsed.hostname, parsed.port), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()

        target = parsed.path + (f"?{parsed.query}" if parsed.query else "")

        self.sock.sendall(
            f"GET {target} HTTP/1.1\r\n"
            f"Host: {parsed.netloc}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n".encode())

        head = b""

        while b"\r\n\r\n" not in head:
            part = self.sock.recv(4096)
            if not part:
                raise RuntimeError("devtools handshake: connection closed")
            head += part

        if not head.startswith(b"HTTP/1.1 101"):
            raise RuntimeError("devtools handshake failed: " + head.split(b"\r\n")[0].decode())

        self.buffer = head.split(b"\r\n\r\n", 1)[1]
        self.next_id = 1
        self.pending = {}
        self.listeners = []

    def _send(self, text):
        payload = text.encode()
        mask = os.urandom(4)
        length = len(payload)

        if length < 126:
            header = bytes([0x81, 0x80 | length])
        elif length < 65536:
            header = bytes([0x81, 0x80 | 126]) + struct.pack(">H", length)
        else:
            header = bytes([0x81, 0x80 | 127]) + struct.pack(">Q", length)

        masked = bytes(payload[i] ^ mask[i % 4] for i in range(length))
        self.sock.sendall(header + mask + masked)

    def _read_frames(self):
        while True:
            if len(self.buffer) < 2:
                return

            first, second = self.buffer[0], self.buffer[1]
            opcode = first & 0x0F
            masked = (second & 0x80) != 0
            length = second & 0x7F
            offset = 2

            if length == 126:
                if len(self.buffer) < offset + 2:
                    return
                length = struct.unpack(">H", self.buffer[offset:offset + 2])[0]
                offset += 2
            elif length == 127:
                if len(self.buffer) < offset + 8:
                    return
                length = struct.unpack(">Q", self.buffer[offset:offset + 8])[0]
                offset += 8

            mask = None

            if masked:
                if len(self.buffer) < offset + 4:
                    return
                mask = self.buffer[offset:offset + 4]
                offset += 4

            if len(self.buffer) < offset + length:
                return

            payload = bytearray(self.buffer[offset:offset + length])
            self.buffer = self.buffer[offset + length:]

            if mask is not None:
                for index in range(len(payload)):
                    payload[index] ^= mask[index % 4]

            if opcode == 0x8:
                self.sock.close()
                return

            if opcode != 0x1:
                continue

            try:
                message = json.loads(bytes(payload).decode("utf-8"))
            except ValueError:
                continue

            handler = self.pending.pop(message.get("id"), None) if "id" in message else None

            if handler is not None:
                handler(message)
            else:
                for listener in self.listeners:
                    listener(message)

    def _pump(self, deadline):
        while time.time() < deadline:
            self._read_frames()

            if not self.pending:
                return True

            try:
                self.sock.settimeout(max(0.2, deadline - time.time()))
                part = self.sock.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                return False

            if not part:
                return False

            self.buffer += part

        return not self.pending

    def call(self, method, params=None):
        message_id = self.next_id
        self.next_id += 1
        result = {}

        def handler(message):
            result["message"] = message

        self.pending[message_id] = handler
        self._send(json.dumps({"id": message_id, "method": method, "params": params or {}}))

        if not self._pump(time.time() + 30):
            self.pending.pop(message_id, None)
            raise RuntimeError(f"{method}: no reply")

        message = result.get("message", {})

        if "error" in message:
            raise RuntimeError(f"{method}: {message['error'].get('message', 'error')}")

        return message.get("result", {})

    def on_event(self, method, handler):
        self.listeners.append(
            lambda message: handler(message["params"]) if message.get("method") == method else None)

    def evaluate(self, expression):
        result = self.call("Runtime.evaluate", {
            "expression": expression,
            "returnByValue": True,
            "awaitPromise": True,
        })

        return result.get("result", {}).get("value")

    def wait_for(self, expression, timeout=20.0):
        #-- The expressions are booleans or strings: wait until one turns
        #-- truthy (a first-value return would accept `false` at once).
        deadline = time.time() + timeout

        while time.time() < deadline:
            value = self.evaluate(expression)

            if value:
                return value

            time.sleep(0.4)

        raise RuntimeError(f"waited too long for: {expression}")

    def screenshot(self, out_path):
        result = self.call("Page.captureScreenshot", {"format": "png"})
        Path(out_path).write_bytes(base64.b64decode(result["data"]))


def launch_chrome(port):
    profile = "/tmp/lastdsmr-chrome-" + str(port)
    subprocess.run(["rm", "-rf", profile], check=False)

    return subprocess.Popen([
        CHROME,
        "--headless=new",
        f"--remote-debugging-port={port}",
        f"--user-data-dir={profile}",
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-gpu",
        "--disable-dev-shm-usage",
        "about:blank",
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def wait_for_target(port, timeout=15.0):
    deadline = time.time() + timeout

    while time.time() < deadline:
        try:
            targets = http_get_json(f"http://127.0.0.1:{port}/json/list", timeout=3)
            for target in targets:
                if target.get("type") == "page" and target.get("webSocketDebuggerUrl"):
                    return target["webSocketDebuggerUrl"]
        except Exception:
            pass

        time.sleep(0.4)

    raise RuntimeError("no headless Chrome page target appeared")


#-- ------------------------------------------------- loopback TCP proxy
#-- Headless Chrome on macOS carries its own "Local Network" privacy
#-- permission (Google Chrome is typically not granted it, while the
#-- terminal running curl/python is), so a headless browser cannot reach
#-- a device on the LAN directly. Loopback needs no such permission: the
#-- commands below route the browser through a raw TCP proxy on 127.0.0.1
#-- that forwards every byte to the device - HTTP, the SPA's WebSocket and
#-- the screenshot flow all work through it.

class _ForwardHandler(socketserver.BaseRequestHandler):
    def handle(self):
        try:
            upstream = socket.create_connection(self.server.target, timeout=15)
        except OSError:
            self.request.close()
            return

        #-- The connect guard must not leak into the transfer: a long device
        #-- operation (a ring save can take minutes on a degraded link) answers
        #-- long after the request went out, and the 15 s socket timeout would
        #-- cut the connection mid-answer — the browser then sees "Failed to
        #-- fetch" while the device completes the write anyway (issue #57).
        upstream.settimeout(None)

        def pipe(source, sink):
            try:
                while True:
                    data = source.recv(65536)
                    if not data:
                        break
                    sink.sendall(data)
            except OSError:
                pass
            finally:
                try:
                    sink.shutdown(socket.SHUT_WR)
                except OSError:
                    pass

        worker = threading.Thread(target=pipe, args=(upstream, self.request), daemon=True)
        worker.start()
        pipe(self.request, upstream)
        worker.join(timeout=2)

        for sock in (upstream, self.request):
            try:
                sock.close()
            except OSError:
                pass


class _ProxyServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True
    target = None


def start_proxy(local_port, target):
    server = _ProxyServer(("127.0.0.1", local_port), _ForwardHandler)
    server.target = target
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


#-- -------------------------------------------------------------- commands

def command_build():
    #-- bash, not sh: the IDF activate script needs it.
    result = subprocess.run(
        ["/bin/bash", "-c", f"source {IDF_ACTIVATE} >/dev/null 2>&1 && idf.py build"],
        cwd=REPO)

    return result.returncode


def command_ota(host):
    firmware = REPO / "build" / "lastDSMRlogger.bin"

    if not firmware.exists():
        raise SystemExit("no build/lastDSMRlogger.bin - run `build` first")

    print(ota_with_retry(host, firmware))


def command_verify(host):
    device = http_get_json(f"http://{host}/api/v3/device")
    status = http_get_json(f"http://{host}/api/v3/status")

    print(f"firmware {device.get('firmwareVersion')} (compiled {device.get('compileStamp')}), "
          f"hostname {device.get('hostname')}")
    print(f"state {status.get('state')}, receiver {status.get('receiverRunning')}, "
          f"accepted {status.get('acceptedCount')}, rejected {status.get('rejectedCount')}, "
          f"wifi {status.get('wifiSsid')} @ {status.get('wifiIp')}")


def command_telnet(host, commands):
    print(telnet(host, commands))


def command_shot(host, out_path):
    server = start_proxy(18081, (host, 80))

    try:
        result = subprocess.run([
            CHROME,
            "--headless=new",
            "--disable-gpu",
            "--disable-dev-shm-usage",
            "--no-first-run",
            f"--screenshot={out_path}",
            "--window-size=1280,900",
            "--hide-scrollbars",
            "--virtual-time-budget=8000",
            "http://127.0.0.1:18081/",
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    finally:
        server.shutdown()
        server.server_close()

    if result.returncode != 0 or not Path(out_path).exists():
        raise SystemExit(f"Chrome wrote no screenshot at {out_path}")

    print(f"wrote {out_path}")


def command_flow(host, before_path, after_path):
    port = 9333
    proxy = start_proxy(18082, (host, 80))
    child = launch_chrome(port)

    try:
        client = DevTools(wait_for_target(port))
        client.call("Page.enable")
        client.call("Runtime.enable")
        client.call("Page.navigate", {"url": "http://127.0.0.1:18082/"})
        client.wait_for("document.readyState === 'complete'")
        client.wait_for("document.querySelector('#tabBar button') !== null")

        #-- Walk to the Edit view through the tab bar, the way a user does:
        #-- Edit rides the System bar, so switch there first.
        client.evaluate("[...document.querySelectorAll('#tabBar button')]"
                        ".find((button) => button.textContent.trim() === 'System').click()")
        client.wait_for("[...document.querySelectorAll('#tabBar button')]"
                        ".some((button) => button.textContent.trim() === 'Edit')")
        client.evaluate("[...document.querySelectorAll('#tabBar button')]"
                        ".find((button) => button.textContent.trim() === 'Edit').click()")
        client.wait_for("!document.querySelector('#viewRingEdit').hidden")

        #-- Load the hours ring and edit one closed-period consumption value.
        #-- Cancel afterwards so the device history is not changed by the test.
        client.evaluate("document.querySelector('#ringEditLoad').click()")
        loaded = client.wait_for(
            "(() => { const text = document.querySelector('#ringEditState').textContent;"
            "return /records loaded/.test(text) ? text : undefined; })()")
        client.wait_for("(document.querySelector('#waitingModal') || {}).hidden === true")
        print("state after load :", loaded)
        client.screenshot(before_path)
        print(f"wrote {before_path}")

        edited = client.evaluate(
            "(() => { const input = document.querySelector("
            "'input.ringEditInput[data-kind=\"totals\"][data-field=\"import\"]:not(:disabled)');"
            "if (!input) return false; const value = Number(input.value.replace(',', '.'));"
            "input.value = (value + 1).toFixed(3);"
            "input.dispatchEvent(new Event('input', {bubbles: true})); return true; })()")
        if not edited:
            raise SystemExit("no editable import consumption field was found")
        after = client.wait_for(
            "(() => { const text = document.querySelector('#ringEditState').textContent;"
            "return /pending edits/.test(text) ? text : undefined; })()", timeout=30)
        print("state after edit :", after)
        client.screenshot(after_path)
        print(f"wrote {after_path}")
        client.evaluate("document.querySelector('#ringEditCancel').click()")

        client.sock.close()
    finally:
        child.kill()
        proxy.shutdown()
        proxy.server_close()


COMMANDS = {
    "build": lambda args: command_build(),
    "ota": lambda args: command_ota(args[0]),
    "verify": lambda args: command_verify(args[0]),
    "telnet": lambda args: command_telnet(args[0], args[1:]),
    "shot": lambda args: command_shot(args[0], args[1]),
    "flow": lambda args: command_flow(args[0], args[1], args[2]),
}

if len(sys.argv) < 2 or sys.argv[1] not in COMMANDS:
    print("usage: python3 tools/run_device.py <build|ota|verify|telnet|shot|flow> ...",
          file=sys.stderr)
    sys.exit(2)

try:
    code = COMMANDS[sys.argv[1]](sys.argv[2:])
except SystemExit:
    raise
except Exception as error:  # noqa: BLE001 - the harness reports its own failures
    print(f"run_device: {error}", file=sys.stderr)
    sys.exit(1)

sys.exit(code or 0)