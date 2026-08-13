# SPDX-License-Identifier: MIT
"""Contracts for the J813 Centauri ACIPC transport decoder.

MEASURED 2026-08-12. The Centauri part (Apple t2026) speaks a transport Apple
calls `acipc`, and macOS ships a machine-readable description of it per PCIe
function in AirshipDK.framework. tools/decode-centauri-acipc-plist.py reads
those plists so the tables in drivers/AppleCentauriCommon/PROTOCOL.md are derived
from the artifact rather than hand-copied.

That is exactly why these contracts exist. A generated table is only
trustworthy if a change in the generator, or in macOS, is loud. The register
offsets pinned below were read on macOS 27.0 (26A5388g) and are quoted in the
protocol document; if a future macOS moves them, these tests fail and the
document gets corrected instead of silently going stale.

Two things are deliberately NOT asserted:

  * That the offsets are correct for silicon. Nothing has been run against a
    Centauri part -- J813 cannot enumerate PCIe at all (see
    docs/j813-apcie-blocker.md). These pin what Apple SAYS, not what the
    hardware does.

  * The FPGA plist variants. They describe pre-silicon bring-up boards and are
    not authoritative for J813.

Tests that need the plists skip when AirshipDK is absent, so this suite stays
green on a host that does not ship Centauri support.
"""

from __future__ import annotations

import importlib.util
import pathlib
import sys

import pytest


REPO = pathlib.Path(__file__).resolve().parent.parent
TOOL = REPO / "tools" / "decode-centauri-acipc-plist.py"


def load_tool():
    spec = importlib.util.spec_from_file_location("centauri_acipc", TOOL)
    assert spec and spec.loader, f"cannot load {TOOL}"
    module = importlib.util.module_from_spec(spec)
    sys.modules["centauri_acipc"] = module
    spec.loader.exec_module(module)
    return module


acipc = load_tool()

HAVE_PLISTS = (acipc.AIRSHIP_DIR / "t2026-CentauriBeta.plist").is_file()
needs_plists = pytest.mark.skipif(
    not HAVE_PLISTS,
    reason="AirshipDK.framework not present; needs a macOS host shipping Centauri support",
)

# Pinned from Apple's own description, macOS 27.0 (26A5388g).
# These are the offsets quoted in drivers/AppleCentauriCommon/PROTOCOL.md.
EXPECTED_REGISTERS = {
    "control": {
        "ipc_status": 0x8050,
        "context_info_address_lo": 0x8054,
        "context_info_address_hi": 0x8058,
        "window_base_lo": 0x4014,
        "window_base_hi": 0x4018,
        "window_size": 0x401C,
        "sleep_control": 0x9078,
        "ipc_control": 0x907C,
    },
    "alpha": {
        "ipc_status": 0x000C,
        "context_info_address_lo": 0x0010,
        "context_info_address_hi": 0x0014,
        "window_base_lo": 0x0018,
        "window_base_hi": 0x001C,
        "window_size": 0x0020,
        "sleep_control": 0x1024,
        "ipc_control": 0x1028,
    },
    "beta": {
        "ipc_status": 0x0000,
        "context_info_address_lo": 0x0004,
        "context_info_address_hi": 0x0008,
        "window_base_lo": 0x000C,
        "window_base_hi": 0x0010,
        "window_size": 0x0014,
        "sleep_control": 0x1078,
        "ipc_control": 0x107C,
    },
}

EXPECTED_EXEC_STAGE_REGISTER = {"control": 0x8000, "alpha": 0x0008, "beta": 0x0018}

# Bluetooth ring id -> (name, doorbell selector). The Beta function is the
# nearest-term driver target, so its ring map is pinned in full.
EXPECTED_BETA_RINGS = {
    1: "hci-tx", 2: "acl-tx", 3: "sco-tx", 4: "le-tx", 5: "lea-tx",
    6: "lla-tx", 7: "hci-rx", 8: "acl-rx", 9: "sco-rx", 10: "le-rx",
    11: "lea-rx", 12: "debug-rx", 13: "lmp-rx", 14: "tsi-tx", 15: "tsi-rx",
}

EXPECTED_ALPHA_RINGS = {
    1: "cmd-request", 2: "cmd-response", 3: "events", 4: "management",
    5: "hw_debug", 6: "fw_debug", 12: "data-rx", 13: "data-rx-llw",
    14: "monitor", 24: "eapol", 25: "data-tx",
}


@pytest.fixture(scope="module")
def decoded():
    return acipc.decode_all(acipc.AIRSHIP_DIR, "ship")


@needs_plists
def test_all_three_functions_decode(decoded):
    assert set(decoded["functions"]) == {"control", "alpha", "beta"}
    for name, fn in decoded["functions"].items():
        assert fn["protocol"] == "acipc", f"{name} is not an acipc device"
        assert fn["chipset"] == "t2026", f"{name} is not t2026"


@needs_plists
@pytest.mark.parametrize("function", sorted(EXPECTED_REGISTERS))
def test_register_offsets_match_the_documented_values(decoded, function):
    registers = decoded["functions"][function]["main_ipc_stages"]["os"]["registers"]
    actual = {name: item["offset"] for name, item in registers.items()}
    for name, offset in EXPECTED_REGISTERS[function].items():
        assert name in actual, f"{function}: {name} disappeared from the plist"
        assert actual[name] == offset, (
            f"{function}.{name}: plist says 0x{actual[name]:x}, "
            f"drivers/AppleCentauriCommon/PROTOCOL.md says 0x{offset:x}"
        )


@needs_plists
@pytest.mark.parametrize("function", sorted(EXPECTED_EXEC_STAGE_REGISTER))
def test_exec_stage_register_offsets(decoded, function):
    info = decoded["functions"][function]["device_info"]
    assert info["exec_stage"]["offset"] == EXPECTED_EXEC_STAGE_REGISTER[function]
    assert info["exec_stage_interrupt"] == "main"


@needs_plists
def test_every_function_uses_ipc_version_0x300(decoded):
    for name, fn in decoded["functions"].items():
        for stage_name, stage in fn["main_ipc_stages"].items():
            assert stage["version"] == 0x300, f"{name}/{stage_name}"


@needs_plists
def test_only_control_has_rom_boot_and_low_power_stages(decoded):
    """Alpha and Beta are brought up by Control; they do not boot alone."""
    control = decoded["functions"]["control"]["exec_stages"]
    assert control == {
        "rom": 0, "boot": 1, "os": 2, "abort": 3,
        "preboot": 4, "lpm-boot": 6, "lpm-os": 7,
    }
    for name in ("alpha", "beta"):
        assert decoded["functions"][name]["exec_stages"] == {"os": 2, "abort": 3}


@needs_plists
def test_bluetooth_ring_map(decoded):
    rings = {r["id"]: r["name"] for r in decoded["functions"]["beta"]["transfer_rings"]}
    assert rings == EXPECTED_BETA_RINGS
    # Beta's doorbell is index-mode with selector == ring id; a driver that
    # assumed otherwise would ring the wrong ring.
    for ring in decoded["functions"]["beta"]["transfer_rings"]:
        assert ring["doorbell"] == "ringdb"
        assert ring["doorbell_selector"] == ring["id"]


@needs_plists
def test_wifi_ring_map_and_doorbell_grouping(decoded):
    alpha = decoded["functions"]["alpha"]
    rings = {r["id"]: r["name"] for r in alpha["transfer_rings"]}
    assert rings == EXPECTED_ALPHA_RINGS

    # Alpha groups rings behind three shared_constant doorbells rather than
    # one indexed doorbell -- the structural difference from Beta.
    grouping = {r["name"]: r["doorbell"] for r in alpha["transfer_rings"]}
    assert grouping["cmd-request"] == "ringdb-control"
    assert grouping["data-tx"] == "ringdb-data-tx"
    assert grouping["data-rx"] == "ringdb-data-rx"
    for doorbell in alpha["doorbells"].values():
        assert doorbell["mode"] == "shared_constant"
        assert doorbell["value"] == 1


@needs_plists
def test_beta_doorbell_is_indexed_with_sixteen_selectors(decoded):
    ringdb = decoded["functions"]["beta"]["doorbells"]["ringdb"]
    assert ringdb["mode"] == "index"
    assert ringdb["count"] == 16
    assert ringdb["register"]["offset"] == 0x1000


@needs_plists
def test_generated_header_defines_every_pinned_register(decoded):
    header = acipc.emit_header(decoded)
    assert "NTASI_CENTAURI_ACIPC_H" in header
    for function, registers in EXPECTED_REGISTERS.items():
        for name, offset in registers.items():
            macro = f"NTASI_CENTAURI_{function.upper()}_OS_{name.upper()} 0x{offset:04x}u"
            assert macro in header, f"missing or wrong: {macro}"


@needs_plists
def test_decoder_reports_a_missing_framework_clearly(tmp_path):
    with pytest.raises(acipc.DecodeError, match="not found"):
        acipc.decode_all(tmp_path, "ship")
