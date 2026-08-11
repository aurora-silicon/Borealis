import importlib.util
from pathlib import Path
import struct
import unittest


ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools" / "patch-windows-arm64-pmu.py"
SPEC = importlib.util.spec_from_file_location("patch_windows_arm64_pmu", SCRIPT)
MODULE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(MODULE)


def synthetic_arm64_pe() -> bytearray:
    data = bytearray(0x204)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x80)
    data[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<HH", data, 0x84, MODULE.IMAGE_FILE_MACHINE_ARM64, 1)
    struct.pack_into("<H", data, 0x94, 0xF0)

    optional = 0x98
    struct.pack_into("<H", data, optional, MODULE.PE32_PLUS_MAGIC)
    struct.pack_into("<I", data, optional + 64, 0xDEADBEEF)

    section = optional + 0xF0
    data[section:section + 8] = b".text\0\0\0"
    struct.pack_into("<II", data, section + 16, 4, 0x200)
    struct.pack_into("<I", data, section + 36, MODULE.IMAGE_SCN_MEM_EXECUTE)
    struct.pack_into("<I", data, 0x200, MODULE.AARCH64_MRS_PMCR_EL0 | 3)
    return data


class PatchWindowsArm64PmuTest(unittest.TestCase):
    def test_patch_recomputes_and_stores_pe_checksum(self) -> None:
        data = synthetic_arm64_pe()

        count, sections, checksum = MODULE.patch_pe(data)

        self.assertEqual(count, 1)
        self.assertEqual(sections, [(".text", 1)])
        self.assertEqual(
            struct.unpack_from("<I", data, 0x98 + 64)[0], checksum
        )
        self.assertEqual(
            checksum, MODULE.calculate_pe_checksum(data, 0x98 + 64)
        )
        self.assertEqual(
            struct.unpack_from("<I", data, 0x200)[0],
            MODULE.AARCH64_MOV_XD_ZERO | 3,
        )

    def test_checksum_covers_odd_length_tail(self) -> None:
        data = synthetic_arm64_pe()
        data.append(0x5A)
        _, _, checksum = MODULE.patch_pe(data)

        self.assertEqual(
            checksum, MODULE.calculate_pe_checksum(data, 0x98 + 64)
        )


if __name__ == "__main__":
    unittest.main()
