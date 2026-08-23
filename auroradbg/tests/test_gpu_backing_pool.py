# Copyright (c) 2026 Aurora Silicon

import struct
import unittest
import zlib

from auroradbg.gpu_backing_pool import (
    DATA_SIZE,
    HEADER_FORMAT,
    PAGE_COUNT,
    PAGE_SIZE,
    REQUIRED_FINAL_FLAGS,
    RESERVATION_SIZE,
    SIGNATURE,
    STRUCT_SIZE,
    VERSION,
    GpuBackingPoolState,
    _validate_header,
)


class GpuBackingPoolHeaderTests(unittest.TestCase):
    def setUp(self):
        self.base = 0x1039B298000
        self.guest_base = 0x10010000000
        self.physical_top = 0x10400000000
        self.state = GpuBackingPoolState(
            self.base, RESERVATION_SIZE, self.base + PAGE_SIZE, DATA_SIZE,
            self.base + RESERVATION_SIZE, self.guest_base, self.physical_top
        )

    def make_header(self, *, flags=REQUIRED_FINAL_FLAGS | 0x60):
        values = [
            SIGNATURE, VERSION, STRUCT_SIZE, flags, 0,
            self.base, RESERVATION_SIZE, self.base + PAGE_SIZE, DATA_SIZE,
            self.guest_base, self.base + RESERVATION_SIZE, self.physical_top,
            14, PAGE_COUNT, 0x6020, 14, ord("S"), 0,
            0x103FFBDC000, 0x24000, 0x103FFFF0000, 0x10000, 0,
        ]
        header = bytearray(struct.pack(HEADER_FORMAT, *values))
        struct.pack_into("<I", header, 12, zlib.crc32(header) & 0xFFFFFFFF)
        return bytes(header) + bytes(PAGE_SIZE - STRUCT_SIZE)

    def test_exact_final_header_passes(self):
        _validate_header(self.make_header(), self.state)

    def test_provisional_header_is_refused(self):
        with self.assertRaises(RuntimeError):
            _validate_header(self.make_header(flags=0x15), self.state)

    def test_tampering_is_refused(self):
        raw = bytearray(self.make_header())
        raw[40] ^= 1
        with self.assertRaises(RuntimeError):
            _validate_header(bytes(raw), self.state)

    def test_nonzero_trailing_header_page_is_refused(self):
        raw = bytearray(self.make_header())
        raw[-1] = 1
        with self.assertRaises(RuntimeError):
            _validate_header(bytes(raw), self.state)


if __name__ == "__main__":
    unittest.main()
