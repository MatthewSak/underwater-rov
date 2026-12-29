"""Shared CRC framing. The camera forwards these bytes without parsing JSON."""
import json
import math
import zlib

MAX_PAYLOAD = 3072
MAX_FRAME = MAX_PAYLOAD + 10


def encode(message):
    payload = json.dumps(message, separators=(",", ":"), allow_nan=False).encode("utf-8")
    if not payload or len(payload) > MAX_PAYLOAD:
        raise ValueError("Message exceeds link limit")
    return payload + b"*%08x\n" % (zlib.crc32(payload) & 0xFFFFFFFF)


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("Duplicate JSON key")
        result[key] = value
    return result


def strict_json(payload):
    def invalid_constant(_):
        raise ValueError("Non-finite JSON value")
    result = json.loads(payload, object_pairs_hook=unique_object, parse_constant=invalid_constant)
    # parse_constant does not catch legal JSON exponents such as 1e999, which
    # Python converts to infinity. Inspect nested values too, including arrays.
    pending = [result]
    while pending:
        value = pending.pop()
        if type(value) is float and not math.isfinite(value):
            raise ValueError("Non-finite JSON value")
        if isinstance(value, dict):
            pending.extend(value.values())
        elif isinstance(value, list):
            pending.extend(value)
    return result


class Decoder:
    def __init__(self):
        self.buffer = bytearray()
        self.dropping = False
        self.errors = 0

    def feed(self, data):
        messages = []
        for value in data:
            if value != 10:
                if self.dropping:
                    continue
                if value in (0, 13) or len(self.buffer) >= MAX_FRAME - 1:
                    self.dropping = True
                    continue
                self.buffer.append(value)
                continue
            line = bytes(self.buffer)
            self.buffer.clear()
            if self.dropping:
                self.dropping = False
                self.errors += 1
                continue
            try:
                if len(line) < 10 or line[-9] != ord("*"):
                    raise ValueError("Bad envelope")
                payload, checksum = line[:-9], line[-8:]
                if any(c not in b"0123456789abcdefABCDEF" for c in checksum):
                    raise ValueError("Bad checksum encoding")
                if int(checksum, 16) != zlib.crc32(payload) & 0xFFFFFFFF:
                    raise ValueError("CRC mismatch")
                message = strict_json(payload)
                if not isinstance(message, dict):
                    raise ValueError("Expected object")
                messages.append(message)
            except (ValueError, UnicodeError, RecursionError):
                self.errors += 1
        return messages


def valid_command(message):
    if not isinstance(message, dict):
        return False
    expected = {"type", "boot_id", "challenge_id", "seq", "left_us", "right_us", "pump"}
    if set(message) != expected or message["type"] != "command":
        return False
    if not valid_stamp(message):
        return False
    for key in ("left_us", "right_us"):
        if type(message[key]) is not int or not 1000 <= message[key] <= 1800:
            return False
    return type(message["pump"]) is int and message["pump"] in (-1, 0, 1)


def valid_stamp(message):
    return all(type(message.get(key)) is int and 1 <= message[key] <= 0xFFFFFFFF
               for key in ("boot_id", "challenge_id", "seq"))


def valid_configure(message):
    flags = {"mpu", "sonar", "ads", "left", "right", "pump"}
    expected = {"type", "boot_id", "challenge_id", "seq"} | flags
    return (isinstance(message, dict) and set(message) == expected and
            message["type"] == "configure" and valid_stamp(message) and
            all(type(message[key]) is bool for key in flags))


def bounded_number(value, lower, upper):
    # No coercion, bool-as-int, or overflowing conversion of a huge Python int.
    return (type(value) in (int, float) and lower <= value <= upper and
            (type(value) is int or math.isfinite(value)))


def valid_calibrate(message):
    ranges = {"battery_ratio": (1, 20), "battery_gain": (0.5, 2),
              "depth_v4": (0, 3.3), "depth_v20": (0, 3.3),
              "depth_range_m": (0.1, 100)}
    flags = {"battery_verified", "depth_verified", "depth_provisional"}
    expected = {"type", "boot_id", "challenge_id", "seq"} | ranges.keys() | flags
    return (isinstance(message, dict) and set(message) == expected and
            message["type"] == "calibrate" and valid_stamp(message) and
            all(type(message[key]) is bool for key in flags) and
            all(bounded_number(message[key], *limits) for key, limits in ranges.items()) and
            not (message["depth_verified"] and message["depth_provisional"]) and
            # Absorb binary floating-point rounding at a decimal 0.1 V span.
            (not (message["depth_verified"] or message["depth_provisional"]) or
             message["depth_v20"] - message["depth_v4"] >= 0.1 - 1e-12))
