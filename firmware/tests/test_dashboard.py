"""Host-only protocol/backend checks; all sockets and camera requests are faked."""
from copy import deepcopy
from email.message import Message
from io import BytesIO
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "dashboard"))
import link
import server


_NETWORK_GUARDS = []


def setUpModule():
    # An accidentally added integration call must fail before opening a socket.
    for target, name in ((server.socket, "socket"), (server.socket, "create_connection"),
                         (server, "urlopen")):
        guard = patch.object(target, name, side_effect=AssertionError("Real network is forbidden in host tests"))
        guard.start()
        _NETWORK_GUARDS.append(guard)


def tearDownModule():
    for guard in reversed(_NETWORK_GUARDS):
        guard.stop()
    _NETWORK_GUARDS.clear()


def raw_frame(payload):
    return payload + b"*%08x\n" % (zlib.crc32(payload) & 0xFFFFFFFF)


def command(**changes):
    result = {"type": "command", "boot_id": 42, "challenge_id": 7,
              "seq": 1, "left_us": 1200, "right_us": 1400, "pump": 0}
    result.update(changes)
    return result


def configure(**changes):
    result = {"type": "configure", "boot_id": 42, "challenge_id": 7, "seq": 1,
              "mpu": True, "sonar": False, "ads": True,
              "left": False, "right": False, "pump": False}
    result.update(changes)
    return result


def calibrate(**changes):
    result = {"type": "calibrate", "boot_id": 42, "challenge_id": 7, "seq": 1,
              "battery_verified": True, "battery_ratio": 5, "battery_gain": 1.0,
              "depth_verified": True, "depth_v4": 0.6, "depth_v20": 3.0, "depth_range_m": 4,
              "depth_provisional": False}
    result.update(changes)
    return result


def integrated_state(**changes):
    result = state(configuration={"mpu": False, "sonar": False, "ads": False,
                                  "left": True, "right": True, "pump": True}, control_ready=True)
    result.update(changes)
    return result


def state(**changes):
    result = {"type": "state", "boot_id": 42, "challenge_id": 7,
              "last_seq": 0, "escs_armed": True, "actuators_enabled": True,
              "left_us": 1000, "right_us": 1000, "pump_on": False}
    result.update(changes)
    return result


class FakeSocket:
    def __init__(self, reads=(), send_error=None):
        self.reads = iter(reads)
        self.sent = []
        self.send_error = send_error
        self.closed = False

    def sendall(self, data):
        self.sent.append(data)
        if self.send_error:
            raise self.send_error

    def recv(self, _):
        value = next(self.reads, b"")
        if callable(value):
            value = value()
        if isinstance(value, Exception):
            raise value
        return value

    def settimeout(self, _):
        pass

    def setsockopt(self, *_):
        pass

    def close(self):
        self.closed = True


class FiniteEvent:
    """End a synchronous Bridge.run after a fixed number of connections."""
    def __init__(self, attempts=1):
        self.attempts = attempts
        self.stopped = False

    def is_set(self):
        return self.stopped

    def set(self):
        self.stopped = True

    def wait(self, _):
        self.attempts -= 1
        if self.attempts <= 0:
            self.stopped = True
        return self.stopped


class FramingTests(unittest.TestCase):
    def test_crc_golden_and_fragmentation(self):
        self.assertEqual(link.encode({}), b"{}*a3a6bf43\n")
        message = {"s": "asterisk*; newline\n; CR\r; NUL\0; é"}
        encoded = link.encode(message)
        decoder = link.Decoder()
        for byte in encoded[:-1]:
            self.assertEqual(decoder.feed(bytes([byte])), [])
        self.assertEqual(decoder.feed(encoded[-1:]), [message])
        self.assertEqual(decoder.errors, 0)

    def test_max_payload(self):
        message = {"s": "x" * (link.MAX_PAYLOAD - 8)}
        encoded = link.encode(message)
        self.assertEqual(len(encoded), link.MAX_FRAME)
        self.assertEqual(link.Decoder().feed(encoded), [message])
        with self.assertRaises(ValueError):
            link.encode({"s": "x" * (link.MAX_PAYLOAD - 7)})
        with self.assertRaises(ValueError):
            link.encode({"n": float("nan")})

    def test_corruption_and_oversize_resynchronize(self):
        good = link.encode({"ok": True})
        corrupt = b"[" + good[1:]
        for bad in (corrupt, b"\n", b"short\n", good[:-2] + b"g\n",
                    b"x" * (link.MAX_FRAME * 4) + b"\n",
                    good[:2] + b"\0" + good[2:],
                    good[:2] + b"\r" + good[2:]):
            with self.subTest(bad=bad[:30]):
                decoder = link.Decoder()
                self.assertEqual(decoder.feed(bad + good), [{"ok": True}])
                self.assertEqual(decoder.errors, 1)

    def test_strict_json_and_uppercase_checksum(self):
        for payload in (b'{"s":1,"s":2}', b'{"n":NaN}', b'{"n":Infinity}',
                        b'{"n":-Infinity}', b'[]', b'null', b'"string"',
                        b'{"bad":"\xff"}', b'{'):
            with self.subTest(payload=payload):
                decoder = link.Decoder()
                self.assertEqual(decoder.feed(raw_frame(payload)), [])
                self.assertEqual(decoder.errors, 1)
        good = link.encode({})
        self.assertEqual(link.Decoder().feed(good.upper()), [{}])

    def test_nested_nonfinite_exponents_and_duplicate_keys_rejected(self):
        for payload in (b'1e999', b'-1e999', b'{"x":[{"y":1e999}]}',
                        b'{"x":{"y":-1e999}}', b'{"x":[NaN]}',
                        b'{"x":{"y":1,"y":2}}', b'{"x":[Infinity]}'):
            with self.subTest(payload=payload):
                with self.assertRaises(ValueError):
                    link.strict_json(payload)
                decoder = link.Decoder()
                self.assertEqual(decoder.feed(raw_frame(payload) + link.encode({})), [{}])
                self.assertEqual(decoder.errors, 1)
        self.assertEqual(link.strict_json(b'{"x":[1e308,-1e308,true,null]}'),
                         {"x": [1e308, -1e308, True, None]})

    def test_json_parser_recursion_error_recovers(self):
        payload = b'{"x":' + b'[' * 1200 + b'0' + b']' * 1200 + b'}'
        self.assertLessEqual(len(payload), link.MAX_PAYLOAD)
        decoder = link.Decoder()
        # JSON nesting thresholds vary by Python version. Exercise the parser's
        # failure path deterministically without changing global recursion limits.
        with patch.object(link, "strict_json", side_effect=[RecursionError("JSON nesting"), {}]):
            self.assertEqual(decoder.feed(raw_frame(payload) + link.encode({})), [{}])
        self.assertEqual(decoder.errors, 1)


class CommandValidationTests(unittest.TestCase):
    def test_exact_shape_and_types(self):
        self.assertTrue(link.valid_command(command()))
        for value in (None, [], "command", True):
            self.assertFalse(link.valid_command(value))
        for key in command():
            altered = command()
            del altered[key]
            self.assertFalse(link.valid_command(altered), key)
        self.assertFalse(link.valid_command(command(extra=1)))
        self.assertFalse(link.valid_command(command(type="stop")))
        for key in ("boot_id", "challenge_id", "seq"):
            for bad in (0, -1, 0x100000000, True, False, 1.0, "1", None):
                self.assertFalse(link.valid_command(command(**{key: bad})), (key, bad))
            for good in (1, 0xFFFFFFFF):
                self.assertTrue(link.valid_command(command(**{key: good})))
        for key in ("left_us", "right_us"):
            for bad in (999, 1801, True, 1200.0, "1200", None):
                self.assertFalse(link.valid_command(command(**{key: bad})), (key, bad))
            for good in (1000, 1800):
                self.assertTrue(link.valid_command(command(**{key: good})))
        for bad in (True, False, -2, 2, 1.0, "1", None):
            self.assertFalse(link.valid_command(command(pump=bad)))
        for good in (-1, 0, 1):
            self.assertTrue(link.valid_command(command(pump=good)))

    def test_commissioning_exact_schemas_and_stamps(self):
        for factory, validator in ((configure, link.valid_configure), (calibrate, link.valid_calibrate)):
            self.assertTrue(validator(factory()))
            for value in (None, [], "configure", True, {}, factory(extra=1), factory(type="command")):
                self.assertFalse(validator(value), value)
            for key in factory():
                value = factory()
                del value[key]
                self.assertFalse(validator(value), key)
            for key in ("boot_id", "challenge_id", "seq"):
                for bad in (0, -1, 0x100000000, True, False, 1.0, "1", None):
                    self.assertFalse(validator(factory(**{key: bad})), (key, bad))
                for good in (1, 0xFFFFFFFF):
                    self.assertTrue(validator(factory(**{key: good})), (key, good))

    def test_configure_flags_are_boolean_only(self):
        for key in ("mpu", "sonar", "ads", "left", "right", "pump"):
            for good in (True, False):
                self.assertTrue(link.valid_configure(configure(**{key: good})))
            for bad in (0, 1, 0.0, 1.0, "false", None, [], {}):
                self.assertFalse(link.valid_configure(configure(**{key: bad})), (key, bad))

    def test_calibration_ranges_finite_numbers_and_verified_span(self):
        ranges = {"battery_ratio": (1, 20), "battery_gain": (0.5, 2),
                  "depth_v4": (0, 3.3), "depth_v20": (0, 3.3), "depth_range_m": (0.1, 100)}
        for key, (lower, upper) in ranges.items():
            for good in (lower, upper, (lower + upper) / 2):
                self.assertTrue(link.valid_calibrate(calibrate(depth_verified=False, **{key: good})), (key, good))
            for bad in (lower - 0.01, upper + 0.01, True, False, "1", None, [], {},
                        float("inf"), -float("inf"), float("nan"), 10 ** 1000):
                self.assertFalse(link.valid_calibrate(calibrate(**{key: bad})), (key, bad))
        for key in ("battery_verified", "depth_verified", "depth_provisional"):
            for bad in (0, 1, 0.0, "true", None):
                self.assertFalse(link.valid_calibrate(calibrate(**{key: bad})), (key, bad))
        self.assertTrue(link.valid_calibrate(calibrate(depth_v4=0, depth_v20=0.1)))
        self.assertTrue(link.valid_calibrate(calibrate(depth_v4=0.2, depth_v20=0.3)))
        for low, high in ((0, 0.09999), (1, 1), (1, 0.8)):
            self.assertFalse(link.valid_calibrate(calibrate(depth_v4=low, depth_v20=high)))
            self.assertTrue(link.valid_calibrate(calibrate(depth_verified=False, depth_v4=low, depth_v20=high)))
            self.assertFalse(link.valid_calibrate(calibrate(depth_verified=False, depth_provisional=True,
                                                            depth_v4=low, depth_v20=high)))
        self.assertTrue(link.valid_calibrate(calibrate(depth_verified=False, depth_provisional=True)))
        self.assertFalse(link.valid_calibrate(calibrate(depth_verified=True, depth_provisional=True)))


class BridgeTests(unittest.TestCase):
    def setUp(self):
        self.clock = patch.object(server.time, "monotonic", return_value=100.0)
        self.clock.start()
        self.addCleanup(self.clock.stop)
        self.bridge = server.Bridge("TEST-ONLY-NOT-A-HOST")
        self.bridge.sock = FakeSocket()
        self.bridge.state = state()
        self.bridge.state_at = 100.0

    def test_sends_exact_command_once_without_refreshing_token(self):
        # A still-valid earlier token is passed through, not replaced with state token 7.
        message = command(challenge_id=6)
        before = deepcopy(message)
        self.bridge.send(message)
        self.assertEqual(message, before)
        self.assertEqual(self.bridge.sock.sent, [link.encode(before)])
        self.assertEqual(self.bridge.last_sent_seq, 1)
        for _ in range(20):
            self.bridge.snapshot()
        self.assertEqual(len(self.bridge.sock.sent), 1)
        with self.assertRaises(ValueError):
            self.bridge.send(message)
        self.assertEqual(len(self.bridge.sock.sent), 1)

    def test_transport_failure_does_not_retry_or_keep_state(self):
        fake = FakeSocket(send_error=OSError("simulated partial write"))
        self.bridge.sock = fake
        with self.assertRaisesRegex(ConnectionError, "no retry"):
            self.bridge.send(command())
        self.assertEqual(fake.sent, [link.encode(command())])
        self.assertTrue(fake.closed)
        self.assertIsNone(self.bridge.sock)
        self.assertIsNone(self.bridge.state)
        self.assertEqual(self.bridge.last_sent_seq, 0)
        with self.assertRaises(ConnectionError):
            self.bridge.send(command())
        self.assertEqual(len(fake.sent), 1)

    def test_missing_stale_or_disabled_telemetry_blocks_commands(self):
        for alteration in ({"state": None}, {"state_at": 99.6},
                           {"state": state(boot_id=43)},
                           {"state": state(escs_armed=False)},
                           {"state": state(actuators_enabled=False)},
                           {"state": state(last_seq=1)}):
            with self.subTest(alteration=alteration):
                bridge = server.Bridge("TEST-ONLY-NOT-A-HOST")
                bridge.sock = FakeSocket()
                bridge.state = state()
                bridge.state_at = 100.0
                for key, value in alteration.items():
                    setattr(bridge, key, value)
                with self.assertRaises((ValueError, ConnectionError)):
                    bridge.send(command())
                self.assertEqual(bridge.sock.sent, [])
                bridge.send({"type": "stop"})
                self.assertEqual(bridge.sock.sent, [link.encode({"type": "stop"})])

    def test_snapshot_freshness_and_close(self):
        self.assertTrue(self.bridge.snapshot()["fresh"])
        self.bridge.state_at = 99.6
        self.assertFalse(self.bridge.snapshot()["fresh"])
        fake = self.bridge.sock
        self.bridge.close()
        self.assertTrue(fake.closed)
        self.assertFalse(self.bridge.snapshot()["connected"])
        self.assertIsNone(self.bridge.snapshot()["controller"])

    def test_run_reconnects_with_disarm_only_and_drops_corrupt_state(self):
        bridge = server.Bridge("TEST-ONLY-NOT-A-HOST")
        bridge.shutdown = FiniteEvent(attempts=2)
        bridge.last_sent_seq = 55
        first = FakeSocket([b"corruption\n"])
        observed = []

        def inspect_state():
            observed.append(bridge.snapshot())
            return b""

        second = FakeSocket([link.encode(state()), inspect_state])
        with patch.object(server.socket, "create_connection", side_effect=[first, second]) as connect:
            bridge.run()
        self.assertEqual(connect.call_count, 2)
        for fake in (first, second):
            self.assertEqual(fake.sent, [link.encode({"type": "disarm"})])
            self.assertTrue(fake.closed)
        self.assertEqual(len(observed), 1)
        self.assertTrue(observed[0]["fresh"])
        self.assertEqual(observed[0]["last_sent_seq"], 0)
        self.assertIsNone(bridge.sock)
        self.assertIsNone(bridge.state)

    def test_configuration_flags_are_authoritative_and_pump_needs_no_esc_arm(self):
        self.bridge.state = integrated_state(configuration={"left": False, "right": False, "pump": True},
                                             escs_armed=False, actuators_enabled=False)
        self.bridge.send(command(left_us=1000, right_us=1000, pump=1))
        self.assertEqual(len(self.bridge.sock.sent), 1)
        for message in (command(seq=2, left_us=1001, right_us=1000),
                        command(seq=2, left_us=1000, right_us=1001)):
            with self.assertRaisesRegex(ValueError, "Disabled ESC"):
                self.bridge.send(message)
        self.bridge.state["configuration"]["pump"] = False
        with self.assertRaisesRegex(ValueError, "Pump is disabled"):
            self.bridge.send(command(seq=2, left_us=1000, right_us=1000, pump=-1))
        # Idle is safe even when every enable/readiness gate is false.
        self.bridge.state["control_ready"] = False
        self.bridge.send(command(seq=2, left_us=1000, right_us=1000, pump=0))

    def test_control_ready_required_for_any_run_and_esc_arm_only_for_esc_run(self):
        for readiness in (False, None, 1, "true"):
            self.bridge.state = integrated_state(control_ready=readiness)
            for message in (command(), command(left_us=1000, right_us=1000, pump=1)):
                with self.assertRaisesRegex(ValueError, "control_ready"):
                    self.bridge.send(message)
        self.bridge.state = integrated_state(escs_armed=False)
        with self.assertRaisesRegex(ValueError, "ESC startup"):
            self.bridge.send(command())
        self.bridge.send(command(left_us=1000, right_us=1000, pump=-1))

    def test_configuration_never_falls_back_when_present(self):
        for value in (None, [], {}, {"left": 1, "right": "true", "pump": 1}):
            self.bridge.state = integrated_state(configuration=value)
            with self.assertRaises(ValueError):
                self.bridge.send(command())
        self.bridge.state = integrated_state()
        del self.bridge.state["control_ready"]
        with self.assertRaises(ValueError):
            self.bridge.send(command())

    def test_commissioning_bypasses_actuator_gates_but_stamps_and_freshness_remain(self):
        for factory in (configure, calibrate):
            for alteration in ({"state": None}, {"state_at": 99.6},
                               {"state": state(boot_id=43)}, {"state": state(last_seq=1)},
                               {"last_sent_seq": 1}):
                bridge = server.Bridge("TEST-ONLY-NOT-A-HOST")
                bridge.sock = FakeSocket()
                bridge.state = state()
                bridge.state_at = 100.0
                for key, value in alteration.items():
                    setattr(bridge, key, value)
                with self.assertRaises((ValueError, ConnectionError)):
                    bridge.send(factory())
                self.assertEqual(bridge.sock.sent, [])
            bridge = server.Bridge("TEST-ONLY-NOT-A-HOST")
            bridge.sock = FakeSocket()
            bridge.state = integrated_state(configuration={}, control_ready=False,
                                            actuators_enabled=False, escs_armed=False)
            bridge.state_at = 100.0
            message = factory(challenge_id=6)
            unchanged = deepcopy(message)
            bridge.send(message)
            self.assertEqual(message, unchanged)
            self.assertEqual(bridge.sock.sent, [link.encode(unchanged)])
            self.assertTrue(bridge.snapshot()["awaiting_boot_change"])
            self.assertFalse(bridge.snapshot()["fresh"])
            for retry in (message, factory(seq=2), command(seq=2)):
                with self.assertRaisesRegex(ConnectionError, "Awaiting"):
                    bridge.send(retry)
            self.assertEqual(len(bridge.sock.sent), 1)
            bridge.send({"type": "stop"})
            bridge.send({"type": "disarm"})
            self.assertTrue(bridge.snapshot()["awaiting_boot_change"])

    def test_commissioning_barrier_survives_uncertain_write_and_reconnect(self):
        bridge = self.bridge
        failed = FakeSocket(send_error=OSError("partial write"))
        bridge.sock = failed
        with self.assertRaises(ConnectionError):
            bridge.send(configure())
        self.assertEqual(failed.sent, [link.encode(configure())])
        self.assertEqual(bridge.awaiting_boot_change, 42)
        snapshots = []

        def inspect_old():
            snapshots.append(bridge.snapshot())
            with self.assertRaises(ConnectionError):
                bridge.send(calibrate(seq=2))
            return link.encode(state(boot_id=43))

        def inspect_new():
            snapshots.append(bridge.snapshot())
            bridge.send(calibrate(boot_id=43))
            return b""

        fake = FakeSocket([link.encode(state()), inspect_old, inspect_new])
        bridge.shutdown = FiniteEvent()
        with patch.object(server.socket, "create_connection", return_value=fake):
            bridge.run()
        self.assertFalse(snapshots[0]["fresh"])
        self.assertTrue(snapshots[0]["awaiting_boot_change"])
        self.assertTrue(snapshots[1]["fresh"])
        self.assertFalse(snapshots[1]["awaiting_boot_change"])
        self.assertEqual(snapshots[1]["last_sent_seq"], 0)
        self.assertEqual(fake.sent, [link.encode({"type": "disarm"}), link.encode(calibrate(boot_id=43))])

    def test_stop_and_disarm_bypass_telemetry_tokens_and_barrier_only(self):
        self.bridge.state = None
        self.bridge.awaiting_boot_change = 42
        self.bridge.commissioning_sent_at = 100.0
        for message in ({"type": "stop"}, {"type": "disarm"}):
            self.bridge.send(message)
        self.assertEqual(self.bridge.sock.sent, [link.encode({"type": "stop"}), link.encode({"type": "disarm"})])
        for bad in ({"type": "stop", "seq": 1}, {"type": "disarm", "boot_id": 42}, {}):
            with self.assertRaises(ValueError):
                self.bridge.send(bad)
        self.bridge.close()
        for message in ({"type": "stop"}, {"type": "disarm"}):
            with self.assertRaises(ConnectionError):
                self.bridge.send(message)

    def test_commissioning_timeout_is_visible_bounded_and_never_retries(self):
        self.bridge.send(configure())
        with patch.object(server.time, "monotonic", return_value=104.999):
            self.assertTrue(self.bridge.snapshot()["awaiting_boot_change"])
        self.bridge.state_at = 105.0
        with patch.object(server.time, "monotonic", return_value=105.0):
            snapshot = self.bridge.snapshot()
            self.assertFalse(snapshot["awaiting_boot_change"])
            self.assertTrue(snapshot["fresh"])
            self.assertIn("not confirmed", snapshot["commissioning_error"])
            self.assertEqual(snapshot["last_sent_seq"], 1)
            self.assertEqual(self.bridge.sock.sent, [link.encode(configure())])
            with self.assertRaisesRegex(ValueError, "Out-of-order"):
                self.bridge.send(configure())
            # Only a fresh explicit request with a newer sequence can try again.
            self.bridge.send(calibrate(seq=2))
            self.assertEqual(self.bridge.snapshot()["commissioning_error"], "")
            self.assertTrue(self.bridge.snapshot()["awaiting_boot_change"])
        self.assertEqual(self.bridge.sock.sent, [link.encode(configure()), link.encode(calibrate(seq=2))])

    def test_invalid_state_token_types_and_ranges_fail_closed(self):
        for key, values in {"boot_id": (0, -1, True, 42.0, 0x100000000),
                            "challenge_id": (-1, False, 7.0, 0x100000000),
                            "last_seq": (-1, True, 0.0, 0x100000000)}.items():
            for value in values:
                bridge = server.Bridge("TEST-ONLY-NOT-A-HOST")
                bridge.shutdown = FiniteEvent()
                fake = FakeSocket([link.encode(state(**{key: value}))])
                with patch.object(server.socket, "create_connection", return_value=fake):
                    bridge.run()
                self.assertIn("Invalid controller state", bridge.error)
                self.assertIsNone(bridge.state)

    def test_stop_zero_challenge_is_telemetry_not_a_disconnect_or_command_token(self):
        bridge = server.Bridge("TEST-ONLY-NOT-A-HOST", operating=True)
        bridge.shutdown = FiniteEvent()
        observed = []

        def inspect_stopped():
            observed.append(bridge.snapshot())
            with self.assertRaisesRegex(ValueError, "Invalid command"):
                bridge.send(command(challenge_id=0))
            return link.encode(integrated_state(operating_mode=True, challenge_id=8))

        def inspect_recovered():
            observed.append(bridge.snapshot())
            return b""

        fake = FakeSocket([link.encode(integrated_state(operating_mode=True)),
                           link.encode(integrated_state(operating_mode=True, challenge_id=0,
                                                        event="user_stop")),
                           inspect_stopped, inspect_recovered])
        with patch.object(server.socket, "create_connection", return_value=fake) as connect:
            bridge.run()
        self.assertEqual(len(observed), 2, "STOP must not close a valid telemetry connection")
        self.assertTrue(observed[0]["connected"])
        self.assertTrue(observed[0]["fresh"])
        self.assertEqual(observed[0]["controller"]["challenge_id"], 0)
        self.assertEqual(observed[1]["controller"]["challenge_id"], 8)
        self.assertEqual(connect.call_count, 1)
        self.assertEqual(fake.sent, [link.encode({"type": "stop"})])

    def test_run_resets_sequence_when_controller_boot_changes(self):
        bridge = server.Bridge("TEST-ONLY-NOT-A-HOST")
        bridge.shutdown = FiniteEvent()
        observed = []

        def next_boot():
            bridge.last_sent_seq = 50
            return link.encode(state(boot_id=43))

        def inspect_boot():
            observed.append(bridge.snapshot())
            return b""

        fake = FakeSocket([link.encode(state()), next_boot, inspect_boot])
        with patch.object(server.socket, "create_connection", return_value=fake):
            bridge.run()
        self.assertEqual(observed[0]["controller"]["boot_id"], 43)
        self.assertEqual(observed[0]["last_sent_seq"], 0)


class OperatingModeTests(unittest.TestCase):
    def test_disconnect_log_retains_last_reading_but_never_reuses_it_for_control(self):
        recorder = Mock()
        bridge = server.Bridge("TEST-ONLY-NOT-A-HOST", operating=True, recorder=recorder)
        bridge.shutdown = FiniteEvent(attempts=2)
        reading = integrated_state(operating_mode=True, uptime_ms=12345)
        first = FakeSocket([link.encode(reading)])
        with patch.object(server.socket, "create_connection", side_effect=[first, OSError("Host is down")]):
            bridge.run()
        records = [(call.args[0], call.kwargs) for call in recorder.call_args_list]
        self.assertIn(("telemetry", {"controller": reading}), records)
        self.assertIn(("connection_error", {"error": "Host is down", "last_controller": reading}), records)
        self.assertIsNone(bridge.snapshot()["controller"])
        self.assertFalse(bridge.snapshot()["fresh"])
        self.assertEqual(first.sent, [link.encode({"type": "stop"})])
        with self.assertRaises(ConnectionError):
            bridge.send(command())

    def test_failed_logger_does_not_break_telemetry_or_send_other_commands(self):
        bridge = server.Bridge("TEST-ONLY-NOT-A-HOST", operating=True,
                               recorder=Mock(side_effect=OSError("disk unavailable")))
        bridge.shutdown = FiniteEvent()
        observed = []
        def inspect():
            observed.append(bridge.snapshot())
            return b""
        fake = FakeSocket([link.encode(integrated_state(operating_mode=True)), inspect])
        with patch.object(server.socket, "create_connection", return_value=fake):
            bridge.run()
        self.assertTrue(observed[0]["fresh"])
        self.assertEqual(fake.sent, [link.encode({"type": "stop"})])

    def test_fixed_configuration_and_calibration_are_read_only(self):
        bridge = server.Bridge("TEST-ONLY-NOT-A-HOST", operating=True)
        bridge.sock = FakeSocket()
        bridge.state = integrated_state(operating_mode=True)
        with patch.object(server.time, "monotonic", return_value=100):
            bridge.state_at = 100
            for request in (configure(), calibrate()):
                with self.assertRaisesRegex(ValueError, "fixed hardware"):
                    bridge.send(request)
            self.assertEqual(bridge.sock.sent, [])
            bridge.send(command())
            self.assertEqual(bridge.sock.sent, [link.encode(command())])

    def test_operating_console_refuses_legacy_firmware_but_stop_still_works(self):
        bridge = server.Bridge("TEST-ONLY-NOT-A-HOST", operating=True)
        bridge.sock = FakeSocket()
        bridge.state = integrated_state()
        with patch.object(server.time, "monotonic", return_value=100):
            bridge.state_at = 100
            with self.assertRaisesRegex(ValueError, "Operating firmware"):
                bridge.send(command())
            bridge.send({"type": "stop"})
        self.assertEqual(bridge.sock.sent, [link.encode({"type": "stop"})])

    def test_reconnect_only_stops_never_replays_or_reconfigures(self):
        bridge = server.Bridge("TEST-ONLY-NOT-A-HOST", operating=True)
        bridge.shutdown = FiniteEvent(attempts=2)
        connections = [FakeSocket([link.encode(integrated_state(operating_mode=True))]), FakeSocket()]
        with patch.object(server.socket, "create_connection", side_effect=connections):
            bridge.run()
        for connection in connections:
            self.assertEqual(connection.sent, [link.encode({"type": "stop"})])
            self.assertTrue(connection.closed)

    def test_only_operating_assets_selected(self):
        def fake_init(instance, address, handler):
            instance.server_port = 54321
        with patch.object(server.ThreadingHTTPServer, "__init__", fake_init):
            dashboard = server.Dashboard(0, server.Bridge("TEST-ONLY-NOT-A-HOST", operating=True))
        self.assertIn(b"AUV Operations", dashboard.page)
        self.assertNotIn(b"SR04M", dashboard.page)
        self.assertNotIn(b"id=\"enable\"", dashboard.page)
        self.assertIn(b"function mix", dashboard.script)


class HttpSecurityTests(unittest.TestCase):
    def handler(self, path="/api/command", body=None, headers=None):
        handler = object.__new__(server.Handler)
        handler.path = path
        handler.server = SimpleNamespace(
            server_port=8080, origin="http://127.0.0.1:8080", token="session-secret",
            bridge=Mock(), page=b"page", script=b"script")
        handler.server.bridge.host = "TEST-ONLY-NOT-A-HOST"
        handler.connection = Mock()
        handler.reply = Mock()
        payload = b"{}" if body is None else body
        handler.rfile = BytesIO(payload)
        values = {"Host": "127.0.0.1:8080", "Origin": "http://127.0.0.1:8080",
                  "X-AUV-Token": "session-secret", "Content-Type": "application/json",
                  "Content-Length": str(len(payload))}
        values.update(headers or {})
        handler.headers = Message()
        for key, value in values.items():
            if value is not None:
                handler.headers[key] = value
        return handler

    def test_server_binds_only_literal_loopback_and_mints_nonce(self):
        bound = []

        def fake_init(instance, address, handler):
            bound.append(address)
            instance.server_port = 54321

        with patch.object(server.ThreadingHTTPServer, "__init__", fake_init), \
             patch.object(server.Path, "read_bytes", return_value=b"asset"):
            first = server.Dashboard(0, Mock())
            second = server.Dashboard(0, Mock())
        self.assertEqual(bound, [("127.0.0.1", 0), ("127.0.0.1", 0)])
        self.assertEqual(first.origin, "http://127.0.0.1:54321")
        self.assertNotEqual(first.token, second.token)
        self.assertGreaterEqual(len(first.token), 24)

    def test_every_post_requires_host_origin_nonce_and_json(self):
        for header, values in {
            "Host": [None, "localhost:8080", "evil.example:8080", "127.0.0.1:9999"],
            "Origin": [None, "null", "http://evil.example", "http://127.0.0.1:9999"],
            "X-AUV-Token": [None, "", "wrong"],
            "Content-Type": [None, "text/plain", "application/x-www-form-urlencoded"],
        }.items():
            for value in values:
                for path in ("/api/command", "/api/configure", "/api/calibrate", "/api/stop", "/api/disarm"):
                    with self.subTest(header=header, value=value, path=path):
                        handler = self.handler(path=path, headers={header: value})
                        handler.do_POST()
                        self.assertEqual(handler.reply.call_args.args[0], 403)
                        handler.server.bridge.send.assert_not_called()

    def test_valid_post_passes_exact_command(self):
        message = command(challenge_id=6)
        handler = self.handler(body=server.json.dumps(message).encode())
        handler.do_POST()
        self.assertEqual(handler.reply.call_args.args[0], 202)
        handler.server.bridge.send.assert_called_once_with(message)
        handler.connection.settimeout.assert_called_once_with(0.5)

    def test_bad_post_body_does_not_send(self):
        valid = server.json.dumps(command()).encode()
        cases = [(valid, {"Content-Length": "0"}), (valid, {"Content-Length": "1025"}),
                 (valid, {"Content-Length": "invalid"}), (b'{"seq":1,"seq":2}', {}),
                 (b'{"seq":NaN}', {}), (b'[]', {}), (b'{', {})]
        for body, headers in cases:
            with self.subTest(body=body, headers=headers):
                handler = self.handler(body=body, headers=headers)
                handler.do_POST()
                self.assertEqual(handler.reply.call_args.args[0], 400)
                handler.server.bridge.send.assert_not_called()

    def test_stop_endpoint_sends_only_stop(self):
        handler = self.handler(path="/api/stop")
        handler.do_POST()
        self.assertEqual(handler.reply.call_args.args[0], 202)
        handler.server.bridge.send.assert_called_once_with({"type": "stop"})

    def test_commissioning_routes_forward_exact_type_and_original_tokens_once(self):
        for path, factory in (("/api/configure", configure), ("/api/calibrate", calibrate)):
            message = factory(challenge_id=6, seq=123)
            handler = self.handler(path=path, body=server.json.dumps(message).encode())
            handler.do_POST()
            self.assertEqual(handler.reply.call_args.args[0], 202)
            self.assertIn("await", handler.reply.call_args.args[1]["event"])
            handler.server.bridge.send.assert_called_once_with(message)
            handler.server.bridge.snapshot.assert_not_called()
            other = calibrate if factory is configure else configure
            for malformed in (other(), factory(extra=1), factory(boot_id=True), factory(seq=1.0)):
                handler = self.handler(path=path, body=server.json.dumps(malformed).encode())
                handler.do_POST()
                self.assertEqual(handler.reply.call_args.args[0], 400)
                handler.server.bridge.send.assert_not_called()

    def test_safety_routes_require_exact_empty_object(self):
        for path in ("/api/stop", "/api/disarm"):
            handler = self.handler(path=path)
            handler.do_POST()
            self.assertEqual(handler.reply.call_args.args[0], 202)
            handler.server.bridge.send.assert_called_once_with({"type": path.rsplit("/", 1)[1]})
            for payload in (b'[]', b'null', b'true', b'1', b'""', b'{"type":"stop"}',
                            b'{"type":"disarm"}', b'{"seq":1}', b'{"x":1e999}'):
                handler = self.handler(path=path, body=payload)
                handler.do_POST()
                self.assertEqual(handler.reply.call_args.args[0], 400)
                handler.server.bridge.send.assert_not_called()

    def test_commissioning_http_rejects_duplicates_nonfinite_and_incomplete_bodies(self):
        for path, factory in (("/api/configure", configure), ("/api/calibrate", calibrate)):
            body = server.json.dumps(factory(), separators=(",", ":")).encode()
            malformed = [body[:-1] + b',"seq":2}', body[:-1] + b',"nested":[{"n":1e999}]}',
                         body.replace(b'"seq":1', b'"seq":1e999'),
                         body.replace(b'"seq":1', b'"seq":NaN'),
                         body.replace(b'"seq":1', b'"seq":Infinity'),
                         body.replace(b'"seq":1', b'"seq":-Infinity')]
            if path == "/api/calibrate":
                malformed.append(body.replace(b'"battery_ratio":5', b'"battery_ratio":1e999'))
            for payload in malformed:
                handler = self.handler(path=path, body=payload)
                handler.do_POST()
                self.assertEqual(handler.reply.call_args.args[0], 400, payload)
                handler.server.bridge.send.assert_not_called()
            handler = self.handler(path=path, body=body, headers={"Content-Length": str(len(body) + 1)})
            handler.do_POST()
            self.assertEqual(handler.reply.call_args.args[0], 400)
            handler.server.bridge.send.assert_not_called()

    def test_commissioning_transport_errors_do_not_retry(self):
        for path, factory in (("/api/configure", configure), ("/api/calibrate", calibrate)):
            handler = self.handler(path=path, body=server.json.dumps(factory()).encode())
            handler.server.bridge.send.side_effect = ConnectionError("uncertain transport; no retry")
            handler.do_POST()
            self.assertEqual(handler.reply.call_args.args[0], 503)
            handler.server.bridge.send.assert_called_once_with(factory())

    def test_camera_image_changes_reject_only_known_fresh_active_outputs(self):
        for snapshot in (
                {"fresh": True, "controller": state(pump_on=True)},
                {"fresh": True, "controller": state(left_us=1001)},
                {"fresh": True, "controller": state(right_us=1001)}):
            for body in (b'{"mode":"vga"}', b'{"quality":10}', b'{"quality":20,"lamp":0}'):
                with self.subTest(snapshot=snapshot, body=body):
                    handler = self.handler(path="/api/camera", body=body)
                    handler.server.bridge.snapshot.return_value = snapshot
                    handler.do_POST()
                    self.assertEqual(handler.reply.call_args.args[0], 400)
                    handler.server.bridge.send.assert_not_called()

    def test_camera_schema_strict_optional_fields(self):
        for mode in server.CAMERA_MODES:
            self.assertEqual(server.camera_parameters({"mode": mode}), {"mode": mode})
        for quality in range(10, 31):
            self.assertEqual(server.camera_parameters({"quality": quality}), {"quality": quality})
        for lamp in (0, 1):
            self.assertEqual(server.camera_parameters({"lamp": lamp}), {"lamp": lamp})
        for body in (None, [], {}, {"x": 1}, {"mode": "VGA"}, {"mode": []}, {"mode": True},
                     {"quality": 9}, {"quality": 31}, {"quality": True}, {"quality": 12.0},
                     {"quality": "12"}, {"quality": None}, {"lamp": True}, {"lamp": False},
                     {"lamp": 0.0}, {"lamp": 2}, {"lamp": "1"}, {"mode": "vga", "extra": 0}):
            with self.subTest(body=body), self.assertRaises(ValueError):
                server.camera_parameters(body)
        handler = self.handler(path="/api/camera", body=b'{"lamp":0,"lamp":1}')
        handler.do_POST()
        self.assertEqual(handler.reply.call_args.args[0], 400)

    def test_camera_settings_work_without_controller_and_forward_exact_values(self):
        for snapshot in ({"fresh": False, "controller": None},
                         {"fresh": False, "controller": state(pump_on=True, left_us=1400)},
                         {"fresh": True, "controller": state()}):
            with self.subTest(snapshot=snapshot):
                handler = self.handler(path="/api/camera", body=b'{"mode":"uxga","quality":10,"lamp":0}')
                handler.server.bridge.snapshot.return_value = snapshot
                response = BytesIO(b'{"event":"Camera request queued"}')
                response.status = 202
                with patch.object(server, "urlopen", return_value=response) as fetch:
                    handler.do_POST()
                self.assertEqual(handler.reply.call_args.args[0], 202)
                request = fetch.call_args.args[0]
                self.assertEqual(request.full_url, "http://TEST-ONLY-NOT-A-HOST/api/camera?mode=uxga&quality=10&lamp=0")
                self.assertEqual(request.get_method(), "POST")
                self.assertEqual(fetch.call_args.kwargs["timeout"], 0.6)
                handler.server.bridge.send.assert_not_called()

    def test_lamp_only_off_bypasses_active_outputs_and_missing_telemetry(self):
        for snapshot in ({"fresh": True, "controller": state(pump_on=True, left_us=1600)},
                         {"fresh": False, "controller": None}):
            handler = self.handler(path="/api/camera", body=b'{"lamp":0}')
            handler.server.bridge.snapshot.return_value = snapshot
            response = BytesIO(b'{"camera_lamp_on":false}')
            response.status = 200
            with patch.object(server, "urlopen", return_value=response) as fetch:
                handler.do_POST()
            self.assertEqual(handler.reply.call_args.args, (200, {"camera_lamp_on": False}))
            self.assertTrue(fetch.call_args.args[0].full_url.endswith("?lamp=0"))

    def test_camera_explicit_rejection_status_is_preserved(self):
        handler = self.handler(path="/api/camera", body=b'{"mode":"uxga"}')
        handler.server.bridge.snapshot.return_value = {"fresh": False, "controller": None}
        error = server.HTTPError("http://TEST-ONLY-NOT-A-HOST", 400, "Bad request", {},
                                 BytesIO(b'{"error":"Unsupported sensor mode"}'))
        with patch.object(server, "urlopen", side_effect=error):
            handler.do_POST()
        self.assertEqual(handler.reply.call_args.args, (400, {"error": "Unsupported sensor mode"}))

    def test_session_and_get_command_cannot_bypass_host_or_post(self):
        handler = self.handler(path="/api/session", headers={"Host": "evil.example"})
        handler.do_GET()
        self.assertEqual(handler.reply.call_args.args[0], 403)
        handler = self.handler(path="/api/session")
        handler.do_GET()
        self.assertEqual(handler.reply.call_args.args[0], 200)
        self.assertEqual(handler.reply.call_args.args[1]["token"], "session-secret")
        handler = self.handler(path="/api/command")
        handler.do_GET()
        self.assertEqual(handler.reply.call_args.args[0], 404)
        handler.server.bridge.send.assert_not_called()


if __name__ == "__main__":
    unittest.main()
