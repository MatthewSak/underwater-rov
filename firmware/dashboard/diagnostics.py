"""Bounded, local telemetry history. Disk I/O never runs on the control path."""
from datetime import datetime, timezone
import json
import logging
from logging.handlers import RotatingFileHandler
from pathlib import Path
from queue import Empty, Full, Queue
from threading import Event, Thread


class DiagnosticLog:
    def __init__(self, path):
        path = Path(path)
        path.parent.mkdir(parents=True, exist_ok=True)
        # Three files total; no unbounded disk or memory growth.
        self.handler = RotatingFileHandler(path, maxBytes=2_000_000, backupCount=2,
                                           encoding="utf-8")
        self.handler.setFormatter(logging.Formatter("%(message)s"))
        self.queue = Queue(maxsize=256)
        self.stopping = Event()
        self.dropped = 0
        self.thread = Thread(target=self._run, daemon=True, name="auv-diagnostics")
        self.thread.start()

    def __call__(self, event, **fields):
        record = {"at": datetime.now(timezone.utc).isoformat(), "event": event,
                  "dropped_records": self.dropped, **fields}
        try:
            self.queue.put_nowait(record)
        except Full:
            self.dropped += 1

    def _run(self):
        try:
            while not self.stopping.is_set() or not self.queue.empty():
                try:
                    entry = self.queue.get(timeout=0.1)
                except Empty:
                    continue
                try:
                    message = json.dumps(entry, separators=(",", ":"), allow_nan=False)
                    self.handler.handle(logging.LogRecord("auv", logging.INFO, "", 0,
                                                          message, (), None))
                except (OSError, ValueError, TypeError):
                    # Diagnostics must never take down control or restart a vehicle.
                    self.dropped += 1
        finally:
            self.handler.close()

    def close(self):
        self.stopping.set()
        self.thread.join(timeout=1)
