# Copyright (c) 2026 Aurora Silicon

import tempfile
import threading
import time
import unittest
from pathlib import Path

from auroradbg.events import EventJournal


class EventJournalTests(unittest.TestCase):
    def test_close_wakes_empty_long_poll(self):
        with tempfile.TemporaryDirectory() as temporary:
            journal = EventJournal(Path(temporary))
            finished = threading.Event()
            result = {}

            def query():
                result.update(journal.query(after=0, wait=60))
                finished.set()

            worker = threading.Thread(target=query)
            worker.start()
            time.sleep(0.02)
            journal.close()
            self.assertTrue(finished.wait(1))
            worker.join(timeout=1)
            self.assertEqual(result["events"], [])

    def test_persists_and_queries_in_order(self):
        with tempfile.TemporaryDirectory() as tmp:
            journal = EventJournal(Path(tmp), max_bytes=4096, backups=2)
            first = journal.publish("one", {"value": 1})
            second = journal.publish("two", {"value": 2})
            result = journal.query(after=first["id"])
            self.assertEqual([second], result["events"])
            reopened = EventJournal(Path(tmp), max_bytes=4096, backups=2)
            self.assertEqual(second["id"], reopened.status()["latest"])

    def test_long_poll_wakes_on_publish(self):
        with tempfile.TemporaryDirectory() as tmp:
            journal = EventJournal(Path(tmp))
            result = {}

            def wait():
                result.update(journal.query(after=0, wait=2))

            thread = threading.Thread(target=wait)
            thread.start()
            journal.publish("ready")
            thread.join(1)
            self.assertFalse(thread.is_alive())
            self.assertEqual("ready", result["events"][0]["kind"])


if __name__ == "__main__":
    unittest.main()
