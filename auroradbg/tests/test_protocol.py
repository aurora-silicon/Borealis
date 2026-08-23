# Copyright (c) 2026 Aurora Silicon

import io
import json
import unittest

from auroradbg.protocol import encode_frame, read_frame
from auroradbg.values import decode_typed, jsonable


class ProtocolTests(unittest.TestCase):
    def test_round_trip(self):
        value = {"id": "1", "method": "x", "params": {"n": 4}}
        self.assertEqual(read_frame(io.BytesIO(encode_frame(value))), value)

    def test_bytes_are_lossless(self):
        value = b"\x00\xffhello"
        self.assertEqual(decode_typed(jsonable(value)), value)

    def test_non_object_rejected(self):
        with self.assertRaises(ValueError):
            read_frame(io.BytesIO(b"[]\n"))


if __name__ == "__main__":
    unittest.main()
