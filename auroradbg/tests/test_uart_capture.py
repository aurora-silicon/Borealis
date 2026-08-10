import io
import threading
import unittest

from auroradbg.uart_capture import ReconnectingUartCapture


class FakePort:
    def __init__(self, reads, stop=None):
        self.reads = iter(reads)
        self.stop = stop
        self.closed = False

    @property
    def in_waiting(self):
        return 64

    def read(self, _size):
        value = next(self.reads)
        if value == b"second\n" and self.stop is not None:
            self.stop.set()
        if isinstance(value, Exception):
            raise value
        return value

    def close(self):
        self.closed = True


class UartCaptureTests(unittest.TestCase):
    def test_reopens_after_disconnect_and_preserves_both_sides(self):
        stop = threading.Event()
        first = FakePort([b"first\n", OSError("USB vanished")])
        second = FakePort([b"second\n"], stop=stop)
        ports = iter([first, second])
        events = []

        capture = ReconnectingUartCapture(
            "/dev/cu.test",
            poll_seconds=0,
            serial_factory=lambda *_args, **_kwargs: next(ports),
            path_exists=lambda _path: True,
            on_event=lambda state, detail: events.append((state, detail)),
        )
        sink = io.BytesIO()
        capture.run(sink, stop)

        self.assertEqual(sink.getvalue(), b"first\nsecond\n")
        self.assertTrue(first.closed)
        self.assertTrue(second.closed)
        self.assertEqual([state for state, _ in events].count("connected"), 2)
        self.assertIn(("disconnected", "OSError: USB vanished"), events)

    def test_waits_for_device_before_opening(self):
        stop = threading.Event()
        checks = iter([False, True])
        port = FakePort([b"second\n"], stop=stop)
        capture = ReconnectingUartCapture(
            "/dev/cu.test",
            poll_seconds=0,
            serial_factory=lambda *_args, **_kwargs: port,
            path_exists=lambda _path: next(checks),
        )

        sink = io.BytesIO()
        capture.run(sink, stop)

        self.assertEqual(sink.getvalue(), b"second\n")


if __name__ == "__main__":
    unittest.main()
