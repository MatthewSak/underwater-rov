"""Local-only diagnostic persistence; no vehicle/socket access."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from queue import Full
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "dashboard"))
from diagnostics import DiagnosticLog


class DiagnosticTests(unittest.TestCase):
    def test_history_survives_restart_and_rotation_is_bounded(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "events.jsonl"
            log = DiagnosticLog(path)
            self.assertEqual(log.handler.maxBytes, 2_000_000)
            self.assertEqual(log.handler.backupCount, 2)
            self.assertEqual(log.queue.maxsize, 256)
            log("telemetry", controller={"uptime_ms": 10})
            log.close()
            log = DiagnosticLog(path)
            log("connection_error", error="Host is down")
            log.close()
            records = [json.loads(line) for line in path.read_text().splitlines()]
            self.assertEqual([r["event"] for r in records], ["telemetry", "connection_error"])
            self.assertTrue(all(r["at"] for r in records))

    def test_full_queue_drops_diagnostics_instead_of_blocking(self):
        with tempfile.TemporaryDirectory() as temp:
            log = DiagnosticLog(Path(temp) / "events.jsonl")
            with patch.object(log.queue, "put_nowait", side_effect=Full):
                log("telemetry", controller={})
            self.assertEqual(log.dropped, 1)
            log("connection_error", error="test only")
            log.close()
            record = json.loads((Path(temp) / "events.jsonl").read_text())
            self.assertEqual(record["dropped_records"], 1)


if __name__ == "__main__":
    unittest.main()
