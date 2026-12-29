#!/usr/bin/env python3
"""Local-only AUV dashboard. No third-party Python packages; no command replay."""
import argparse
import json
from pathlib import Path
import secrets
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode
from urllib.request import Request, urlopen

from link import Decoder, encode, strict_json, valid_command, valid_configure, valid_calibrate
from diagnostics import DiagnosticLog


CAMERA_MODES = ("qvga", "vga", "svga", "xga", "sxga", "uxga")
COMMISSIONING_OBSERVATION_SECONDS = 5.0


def camera_parameters(body):
    """Validate the small camera schema without bool/int or string coercions."""
    if not isinstance(body, dict) or not body or not set(body) <= {"mode", "quality", "lamp"}:
        raise ValueError("Provide mode, quality and/or lamp only")
    if "mode" in body and (type(body["mode"]) is not str or body["mode"] not in CAMERA_MODES):
        raise ValueError("Invalid camera mode")
    if "quality" in body and (type(body["quality"]) is not int or not 10 <= body["quality"] <= 30):
        raise ValueError("JPEG quality must be an integer from 10 to 30")
    if "lamp" in body and (type(body["lamp"]) is not int or body["lamp"] not in (0, 1)):
        raise ValueError("Lamp must be the integer 0 or 1")
    return {key: body[key] for key in ("mode", "quality", "lamp") if key in body}


def fresh_outputs_active(snapshot):
    state = snapshot.get("controller") or {}
    return bool(snapshot.get("fresh") and
                (state.get("pump_on") or state.get("left_us", 1000) != 1000 or
                 state.get("right_us", 1000) != 1000))


class Bridge:
    def __init__(self, host, port=7777, operating=False, recorder=None):
        self.host, self.port = host, port
        self.operating = operating
        self.lock = threading.Lock()
        self.sock = None
        self.state = None
        self.state_at = 0.0
        self.last_sent_seq = 0
        # A commissioning write may rotate the epoch even if its ACK/connection
        # is lost. Keep this barrier across reconnects; never replay old tokens.
        self.awaiting_boot_change = None
        self.commissioning_sent_at = 0.0
        self.commissioning_error = ""
        self.error = "Waiting for camera bridge"
        self.shutdown = threading.Event()
        self.recorder = recorder

    def record(self, event, **fields):
        if self.recorder is not None:
            try:
                self.recorder(event, **fields)
            except Exception:
                pass  # Logging has no authority over the safety/control path.

    def start(self):
        threading.Thread(target=self.run, daemon=True, name="auv-link").start()

    def close(self):
        self.shutdown.set()
        with self.lock:
            if self.sock:
                self.sock.close()
            self.sock = None
            self.state = None

    def snapshot(self):
        with self.lock:
            now = time.monotonic()
            self._expire_commissioning(now)
            age = now - self.state_at
            fresh = bool(self.sock and self.state and age < 0.35 and
                         self.awaiting_boot_change is None)
            return {"connected": self.sock is not None, "fresh": fresh,
                    "age_ms": round(age * 1000) if self.state else None,
                    "controller": self.state, "error": self.error,
                    "last_sent_seq": self.last_sent_seq,
                    "awaiting_boot_change": self.awaiting_boot_change is not None,
                    "commissioning_error": self.commissioning_error}

    def _expire_commissioning(self, now):
        """Caller holds lock. A timeout is uncertainty, never application or retry."""
        if (self.awaiting_boot_change is not None and
                now - self.commissioning_sent_at >= COMMISSIONING_OBSERVATION_SECONDS):
            self.awaiting_boot_change = None
            self.commissioning_error = "Commissioning was not confirmed within 5 seconds; check telemetry before a new explicit attempt"
            self.error = self.commissioning_error

    def send(self, message):
        is_safety = message in ({"type": "stop"}, {"type": "disarm"})
        is_commissioning = valid_configure(message) or valid_calibrate(message)
        if self.operating and is_commissioning:
            raise ValueError("Operating console uses fixed hardware and saved calibration")
        if not is_safety and not is_commissioning and not valid_command(message):
            raise ValueError("Invalid command")
        with self.lock:
            self._expire_commissioning(time.monotonic())
            if not self.sock:
                raise ConnectionError("Camera bridge disconnected")
            if not is_safety:
                if self.operating and (not self.state or self.state.get("operating_mode") is not True):
                    raise ValueError("Operating firmware is required; no automatic bench setup")
                if self.awaiting_boot_change is not None:
                    raise ConnectionError("Awaiting a new controller epoch after commissioning; no retry")
                if not self.state or time.monotonic() - self.state_at >= 0.35:
                    raise ConnectionError("Controller telemetry is stale")
                if message["boot_id"] != self.state.get("boot_id"):
                    raise ValueError("Controller epoch changed; release controls and use fresh telemetry")
                if not is_commissioning:
                    if "configuration" in self.state:
                        configuration = self.state["configuration"]
                        if not isinstance(configuration, dict):
                            raise ValueError("Invalid controller configuration")
                        enabled = {key: configuration.get(key) is True for key in ("left", "right", "pump")}
                        ready = self.state.get("control_ready") is True
                    else:
                        # Retained older-controller telemetry has a single gate.
                        enabled = dict.fromkeys(("left", "right", "pump"),
                                                self.state.get("actuators_enabled") is True)
                        ready = self.state.get("control_ready", self.state.get("actuators_enabled")) is True
                    esc_run = message["left_us"] != 1000 or message["right_us"] != 1000
                    if any(not enabled[key] and message[key + "_us"] != 1000 for key in ("left", "right")):
                        raise ValueError("Disabled ESC channels must remain at 1000 us")
                    if message["pump"] != 0 and not enabled["pump"]:
                        raise ValueError("Pump is disabled")
                    if (esc_run or message["pump"] != 0) and not ready:
                        raise ValueError("Controller control_ready gate is not satisfied")
                    if esc_run and self.state.get("escs_armed") is not True:
                        raise ValueError("ESC startup gate is not satisfied")
                if message["seq"] <= max(self.last_sent_seq, self.state.get("last_seq", 0)):
                    raise ValueError("Out-of-order command")
            # No queue, heartbeat, retry or restamping with a newer challenge.
            # The browser's exact controller-issued token goes end-to-end.
            if is_commissioning:
                self.awaiting_boot_change = message["boot_id"]
                self.commissioning_sent_at = time.monotonic()
                self.commissioning_error = ""
                self.error = "Awaiting new controller epoch after commissioning request"
            try:
                self.sock.sendall(encode(message))
            except OSError:
                self.sock.close()
                self.sock = None
                self.state = None
                raise ConnectionError("Command transport failed; no retry")
            if not is_safety:
                self.last_sent_seq = message["seq"]
            elif message["type"] == "disarm":
                # Do not present pre-disarm readiness as current acceptance.
                self.state = None

    def run(self):
        last_error = None
        last_state = None
        while not self.shutdown.is_set():
            connection = None
            try:
                connection = socket.create_connection((self.host, self.port), timeout=0.5)
                connection.settimeout(0.1)
                connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                with self.lock:
                    self.sock = connection
                    self.state = None
                    self.last_sent_seq = 0
                    self.error = "Waiting for controller telemetry"
                    # Bench mode needs explicit commissioning. Operating firmware
                    # initializes fixed outputs at idle, never a previous command.
                    connection.sendall(encode({"type": "stop" if self.operating else "disarm"}))
                self.record("connected", host=self.host, port=self.port)
                last_error = None
                last_record_at = None
                last_signature = None
                decoder = Decoder()
                synchronised = False
                received_at = time.monotonic()
                while not self.shutdown.is_set():
                    try:
                        data = connection.recv(4096)
                    except socket.timeout:
                        if self.operating and time.monotonic() - received_at > 2.0:
                            raise ConnectionError("Controller telemetry lost; reconnecting at idle")
                        continue
                    if not data:
                        raise ConnectionError("Camera bridge closed")
                    received_at = time.monotonic()
                    previous_errors = decoder.errors
                    messages = decoder.feed(data)
                    # Opening the camera bridge can start halfway through a
                    # telemetry frame. Resynchronise at LF/CRC before treating
                    # data as a state; do not reconnect forever on that prefix.
                    if (synchronised and decoder.errors != previous_errors) or decoder.errors > 8:
                        raise ConnectionError("Corrupt controller frame; reconnecting safely")
                    for message in messages:
                        if message.get("type") != "state":
                            continue
                        # STOP legitimately revokes every command challenge and
                        # publishes 0 until the next challenge is issued. It is
                        # valid *telemetry*, never valid command authority. Closing
                        # here used to detach ESC PWM and restart the idle gate.
                        if (type(message.get("boot_id")) is not int or
                                not 1 <= message["boot_id"] <= 0xFFFFFFFF or
                                type(message.get("challenge_id")) is not int or
                                not 0 <= message["challenge_id"] <= 0xFFFFFFFF or
                                type(message.get("last_seq")) is not int or
                                not 0 <= message["last_seq"] <= 0xFFFFFFFF):
                            raise ConnectionError("Invalid controller state")
                        with self.lock:
                            if self.sock is not connection:
                                raise ConnectionError("Connection replaced")
                            if self.state and message["boot_id"] != self.state["boot_id"]:
                                self.last_sent_seq = 0
                                self.commissioning_error = ""
                            self.state = message
                            self.state_at = time.monotonic()
                            if (self.awaiting_boot_change is not None and
                                    message["boot_id"] != self.awaiting_boot_change):
                                self.awaiting_boot_change = None
                                self.last_sent_seq = 0
                                self.commissioning_error = ""
                            self._expire_commissioning(self.state_at)
                            self.error = ("Awaiting new controller epoch after commissioning request"
                                          if self.awaiting_boot_change is not None else self.commissioning_error)
                            synchronised = True
                        # The retained state is diagnostic only: never restore it
                        # as live telemetry or command authority on reconnect.
                        last_state = message
                        now = time.monotonic()
                        signature = (message["boot_id"], message.get("event"),
                                     message.get("control_errors"),
                                     json.dumps(message.get("leak_protection"), sort_keys=True))
                        if last_record_at is None or now - last_record_at >= 1 or signature != last_signature:
                            self.record("telemetry", controller=message)
                            last_record_at, last_signature = now, signature
            except (OSError, ValueError) as error:
                with self.lock:
                    self.error = str(error)
                if str(error) != last_error:
                    self.record("connection_error", error=str(error), last_controller=last_state)
                    last_error = str(error)
            finally:
                with self.lock:
                    if self.sock is connection:
                        self.sock = None
                        self.state = None
                if connection:
                    connection.close()
            self.shutdown.wait(0.5)


class Dashboard(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, port, bridge):
        super().__init__(("127.0.0.1", port), Handler)
        self.bridge = bridge
        self.token = secrets.token_urlsafe(24)
        self.origin = f"http://127.0.0.1:{self.server_port}"
        operating = getattr(bridge, "operating", False) is True
        self.page = Path(__file__).with_name("operating.html" if operating else "index.html").read_bytes()
        self.script = Path(__file__).with_name("operating.js" if operating else "app.js").read_bytes()


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, status, value, content_type="application/json"):
        body = json.dumps(value, allow_nan=False).encode() if content_type == "application/json" else value
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def trusted_host(self):
        return self.headers.get("Host") == f"127.0.0.1:{self.server.server_port}"

    def do_GET(self):
        if not self.trusted_host():
            return self.reply(403, {"error": "Use the printed localhost URL"})
        if self.path == "/":
            return self.reply(200, self.server.page, "text/html; charset=utf-8")
        if self.path == "/app.js":
            return self.reply(200, self.server.script, "text/javascript; charset=utf-8")
        if self.path == "/api/session":
            return self.reply(200, {"token": self.server.token,
                                    "stream_url": f"http://{self.server.bridge.host}:81/stream"})
        if self.path == "/api/state":
            return self.reply(200, self.server.bridge.snapshot())
        if self.path == "/api/camera":
            try:
                with urlopen(f"http://{self.server.bridge.host}/api/status", timeout=0.6) as response:
                    data = strict_json(response.read(16384))
                return self.reply(200, data)
            except (OSError, ValueError, URLError):
                return self.reply(503, {"error": "Camera status unavailable"})
        return self.reply(404, {"error": "Not found"})

    def do_POST(self):
        if (not self.trusted_host() or self.headers.get("Origin") != self.server.origin
                or self.headers.get("X-AUV-Token") != self.server.token
                or self.headers.get("Content-Type", "").split(";")[0] != "application/json"):
            return self.reply(403, {"error": "Local dashboard request required"})
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 1024:
                raise ValueError("Invalid request length")
            self.connection.settimeout(0.5)
            raw = self.rfile.read(length)
            if len(raw) != length:
                raise ValueError("Incomplete request body")
            body = strict_json(raw)
            if self.path == "/api/command":
                if not valid_command(body):
                    raise ValueError("Invalid command fields")
                self.server.bridge.send(body)
                return self.reply(202, {"event": "Sent; await controller telemetry to confirm acceptance"})
            if self.path in ("/api/configure", "/api/calibrate"):
                validator = valid_configure if self.path == "/api/configure" else valid_calibrate
                if not validator(body):
                    raise ValueError("Invalid commissioning fields")
                self.server.bridge.send(body)
                return self.reply(202, {"event": "Sent; await new-epoch telemetry to confirm application"})
            if self.path in ("/api/stop", "/api/disarm"):
                if type(body) is not dict or body:
                    raise ValueError("Safety request body must be an empty object")
                action = self.path.rsplit("/", 1)[1]
                self.server.bridge.send({"type": action})
                return self.reply(202, {"event": f"{action.capitalize()} sent; await controller telemetry"})
            if self.path == "/api/camera":
                parameters = camera_parameters(body)
                # Camera-only use must not depend on the separate controller.
                # Only known fresh active outputs block image reconfiguration.
                # Lamp-only OFF is always allowed, including while motors run.
                if ({"mode", "quality"} & parameters.keys() and
                        fresh_outputs_active(self.server.bridge.snapshot())):
                    raise ValueError("Stop active outputs before changing camera resolution or JPEG quality")
                request = Request(f"http://{self.server.bridge.host}/api/camera?{urlencode(parameters)}",
                                  data=b"", method="POST")
                with urlopen(request, timeout=0.6) as response:
                    return self.reply(response.status, strict_json(response.read(16384)))
            return self.reply(404, {"error": "Not found"})
        except (ValueError, TypeError, RecursionError) as error:
            return self.reply(400, {"error": str(error)})
        except HTTPError as error:
            # Preserve explicit camera rejections (e.g. unsupported sensor mode)
            # instead of misreporting them as a disconnected camera.
            try:
                data = strict_json(error.read(16384))
            except (ValueError, TypeError, RecursionError):
                data = {"error": f"Camera rejected request ({error.code})"}
            return self.reply(error.code, data)
        except (OSError, URLError) as error:
            return self.reply(503, {"error": str(error)})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--camera", default="192.168.50.2")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--operating", action="store_true", help="Fixed-hardware piloting console; no setup/arming panel")
    parser.add_argument("--diagnostic-log", help="Local rotating JSONL history; operating mode defaults to dashboard/logs/tether-events.jsonl")
    args = parser.parse_args()
    # Literal IPv4 only: this is a local tether client, not a URL proxy.
    socket.inet_pton(socket.AF_INET, args.camera)
    recorder = None
    log_path = args.diagnostic_log or (Path(__file__).with_name("logs") / "tether-events.jsonl" if args.operating else None)
    if log_path:
        try:
            recorder = DiagnosticLog(log_path)
            print(f"Local diagnostic log: {log_path}", flush=True)
        except OSError as error:
            print(f"Diagnostic log unavailable: {error}; control is unchanged", flush=True)
    bridge = Bridge(args.camera, operating=args.operating, recorder=recorder)
    server = Dashboard(args.port, bridge)
    bridge.start()
    print(f"Open {server.origin} — controller commands are OFF until explicitly held.", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        try:
            bridge.send({"type": "disarm"})
        except (OSError, ValueError):
            pass
    finally:
        bridge.close()
        server.server_close()
        if recorder:
            recorder.close()


if __name__ == "__main__":
    main()
