#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
M1N1_DIR="${M1N1_DIR:-$(dirname "$REPO_DIR")/m1n1}"
PYTHON="${M1N1_PYTHON:-$M1N1_DIR/.venv/bin/python}"
M1N1_DEVICE="${M1N1_DEVICE:-}"
MU_UART_DEVICE="${MU_UART_DEVICE:-}"
M1N1_ARTIFACT_DIR="${AURORA_M1N1_ARTIFACT_DIR:-}"
MU_ARTIFACT_DIR="${AURORA_MU_ARTIFACT_DIR:-}"
EXPECTED_MU_PROFILE="${AURORADBG_MU_PROFILE:-uefi-shell-aic}"
MU_LOG_DIR="${MU_LOG_DIR:-$REPO_DIR/build/m5-air-readiness/logs}"
MU_UART_CAPTURE_GRACE_SECONDS="${MU_UART_CAPTURE_GRACE_SECONDS:-12}"
J813_DECLARED_FD_SIZE=$((0x1e00000))
WINPE_IMAGE="${AURORA_WINPE_IMAGE:-}"
WINPE_IMAGE_SHA256="${AURORA_WINPE_IMAGE_SHA256:-}"
REBOOT=1
CHAINLOAD=1
CAPTURE_MU_UART=1
QUIET_RXDIAG=1
VALIDATE_ONLY=0
PAUSE_BEFORE_GUEST=0
M1N1_PRELOAD_SCRIPT="${M1N1_PRELOAD_SCRIPT:-}"
T8142_RESIDENT_TIMER_PATCH="$REPO_DIR/tools/t8142-resident-timer-hotpatch.py"
UART_CAPTURE_PID=""
UART_CAPTURE_READY=""
RUNTIME_TMP=""

cleanup_uart_capture() {
    if [[ -n "$UART_CAPTURE_PID" ]] && kill -0 "$UART_CAPTURE_PID" >/dev/null 2>&1; then
        kill "$UART_CAPTURE_PID" >/dev/null 2>&1 || true
        wait "$UART_CAPTURE_PID" >/dev/null 2>&1 || true
    fi
    [[ -z "$UART_CAPTURE_READY" ]] || rm -f "$UART_CAPTURE_READY"
    [[ -z "$RUNTIME_TMP" ]] || rm -rf -- "$RUNTIME_TMP"
}

trap cleanup_uart_capture EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

usage() {
    printf 'Usage: %s [--no-reboot] [--no-chainload] [--keep-rxdiag] [--pause-before-guest] [--m1n1-script PATH|--no-m1n1-script] [--validate-only] [--device PATH] [--uart-device PATH] [--no-uart-log] --m1n1-artifacts DIR --mu-artifacts DIR [--winpe-image PATH] [--winpe-image-sha256 SHA256]\n' "$0"
    printf '\nValidate the J813 artifacts, RAM-chainload m1n1, and launch the M5 UEFI shell or an appended WinPE disk.\n'
}

while (($#)); do
    case "$1" in
        --no-reboot) REBOOT=0; shift ;;
        --no-chainload) CHAINLOAD=0; shift ;;
        --keep-rxdiag) QUIET_RXDIAG=0; shift ;;
        --pause-before-guest) PAUSE_BEFORE_GUEST=1; shift ;;
        --m1n1-script) M1N1_PRELOAD_SCRIPT="$2"; shift 2 ;;
        --no-m1n1-script) M1N1_PRELOAD_SCRIPT=""; shift ;;
        --validate-only) VALIDATE_ONLY=1; shift ;;
        --no-uart-log) CAPTURE_MU_UART=0; shift ;;
        --device) M1N1_DEVICE="$2"; shift 2 ;;
        --uart-device) MU_UART_DEVICE="$2"; shift 2 ;;
        --m1n1-artifacts) M1N1_ARTIFACT_DIR="$2"; shift 2 ;;
        --mu-artifacts) MU_ARTIFACT_DIR="$2"; shift 2 ;;
        --winpe-image) WINPE_IMAGE="$2"; shift 2 ;;
        --winpe-image-sha256) WINPE_IMAGE_SHA256="$2"; shift 2 ;;
        # Accepted for command compatibility. The manifests seal their own files.
        --m1n1-manifest-sha256|--mu-manifest-sha256) shift 2 ;;
        --winpe-profile|--winpe-manifest-sha256) shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) printf 'Unknown argument: %s\n' "$1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ "$EXPECTED_MU_PROFILE" == "storage-probe" && -z "$WINPE_IMAGE" ]]; then
    printf 'The storage-probe Mu profile requires --winpe-image (or AURORA_WINPE_IMAGE); refusing to fall back to the firmware-volume application.\n' >&2
    exit 2
fi

# T8142 currently takes a pre-Mu EL2 timer-probe exception when any m1n1
# run_guest preload is installed.  Keep WinPE launches preload-free by default;
# observability remains opt-in through --m1n1-script once that path is safe.

[[ -n "$M1N1_ARTIFACT_DIR" && -d "$M1N1_ARTIFACT_DIR" ]] || {
    printf 'Missing required m1n1 artifact directory: %s\n' "$M1N1_ARTIFACT_DIR" >&2
    exit 2
}
if [[ -n "$M1N1_PRELOAD_SCRIPT" ]]; then
    [[ -f "$M1N1_PRELOAD_SCRIPT" ]] || {
        printf 'Missing m1n1 preload script: %s\n' "$M1N1_PRELOAD_SCRIPT" >&2
        exit 2
    }
    M1N1_PRELOAD_SCRIPT="$(cd "$(dirname "$M1N1_PRELOAD_SCRIPT")" && pwd)/$(basename "$M1N1_PRELOAD_SCRIPT")"
fi
[[ -n "$MU_ARTIFACT_DIR" && -d "$MU_ARTIFACT_DIR" ]] || {
    printf 'Missing required Mu artifact directory: %s\n' "$MU_ARTIFACT_DIR" >&2
    exit 2
}

IFS=$'\t' read -r M1N1_IMAGE M1N1_SHA256 MU_FIRMWARE MU_SHA256 < <(
    python3 - "$M1N1_ARTIFACT_DIR" "$MU_ARTIFACT_DIR" "$EXPECTED_MU_PROFILE" <<'PY'
import hashlib
import json
from pathlib import Path
import sys


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


m1n1_dir = Path(sys.argv[1]).resolve()
m1n1_manifest = json.loads((m1n1_dir / "manifest.json").read_text(encoding="utf-8"))
if m1n1_manifest.get("schema") != "aurora.j813.m1n1-unified.v1":
    raise SystemExit("unsupported J813 m1n1 manifest schema")
if m1n1_manifest.get("target_profile") != "j813":
    raise SystemExit("m1n1 artifact was not sealed for J813")
target = m1n1_manifest.get("profile", {}).get("target", {})
if target.get("board") != "J813" or target.get("soc") != "T8142":
    raise SystemExit("m1n1 artifact target identity is not J813/T8142")
macho = m1n1_dir / "m1n1.macho"
record = m1n1_manifest.get("files", {}).get("m1n1.macho", {})
if not macho.is_file() or sha256(macho) != record.get("sha256"):
    raise SystemExit("m1n1.macho is missing or does not match its manifest")

mu_dir = Path(sys.argv[2]).resolve()
expected_mu_profile = sys.argv[3]
mu_manifest = json.loads((mu_dir / "manifest.json").read_text(encoding="utf-8"))
if mu_manifest.get("schema") != "aurora.j813.mu-profile.v1":
    raise SystemExit("unsupported J813 Mu manifest schema")
if mu_manifest.get("artifact_status") != "READY_FOR_SUPERVISED_HARDWARE_TEST":
    raise SystemExit("J813 Mu artifact is not ready for supervised hardware testing")
if mu_manifest.get("hardware_touched") is not False:
    raise SystemExit("J813 Mu manifest has an invalid hardware_touched state")
actual_mu_profile = mu_manifest.get("profile", {}).get("name")
if actual_mu_profile != expected_mu_profile:
    raise SystemExit(
        f"J813 Mu manifest is {actual_mu_profile!r}, expected {expected_mu_profile!r}"
    )
firmware_record = mu_manifest.get("firmware", {})
firmware = (mu_dir.parent / firmware_record.get("path", "")).resolve()
if mu_dir.parent not in firmware.parents:
    raise SystemExit("J813 Mu firmware path escapes its artifact root")
if not firmware.is_file():
    raise SystemExit("J813 Mu firmware is missing")
firmware_sha = sha256(firmware)
if firmware.stat().st_size != firmware_record.get("size") or firmware_sha != firmware_record.get("sha256"):
    raise SystemExit("J813 Mu firmware does not match its manifest")

print(macho, sha256(macho), firmware, firmware_sha, sep="\t")
PY
)

printf 'J813 m1n1: %s\n' "$M1N1_IMAGE"
printf 'J813 m1n1 SHA-256: %s\n' "$M1N1_SHA256"
printf 'J813 Mu firmware: %s\n' "$MU_FIRMWARE"
printf 'J813 Mu SHA-256: %s\n' "$MU_SHA256"

WINPE_HEADER=""
MU_GUEST_FIRMWARE="$MU_FIRMWARE"
if [[ -n "$WINPE_IMAGE" ]]; then
    [[ -f "$WINPE_IMAGE" ]] || {
        printf 'Missing WinPE image: %s\n' "$WINPE_IMAGE" >&2
        exit 2
    }
    WINPE_IMAGE="$(cd "$(dirname "$WINPE_IMAGE")" && pwd)/$(basename "$WINPE_IMAGE")"
    WINPE_ACTUAL_SHA256="$(python3 - "$WINPE_IMAGE" <<'PY'
import hashlib
from pathlib import Path
import sys

image = Path(sys.argv[1])
digest = hashlib.sha256()
with image.open("rb") as stream:
    for block in iter(lambda: stream.read(8 * 1024 * 1024), b""):
        digest.update(block)
print(digest.hexdigest())
PY
)"
    if [[ -n "$WINPE_IMAGE_SHA256" && "$WINPE_ACTUAL_SHA256" != "$WINPE_IMAGE_SHA256" ]]; then
        printf 'WinPE image SHA-256 mismatch: expected %s, got %s\n' \
            "$WINPE_IMAGE_SHA256" "$WINPE_ACTUAL_SHA256" >&2
        exit 2
    fi
    RUNTIME_TMP="$(mktemp -d "${TMPDIR:-/tmp}/aurora-j813-winpe.XXXXXX")"
    WINPE_HEADER="$RUNTIME_TMP/appended-ramdisk-header.bin"
    MU_GUEST_FIRMWARE="$RUNTIME_TMP/J813MACBOOKAIR2026_EFI.padded.fd"
    python3 - "$MU_FIRMWARE" "$MU_GUEST_FIRMWARE" "$J813_DECLARED_FD_SIZE" <<'PY'
from pathlib import Path
import shutil
import sys

source = Path(sys.argv[1])
destination = Path(sys.argv[2])
declared_size = int(sys.argv[3])
source_size = source.stat().st_size
if source_size > declared_size:
    raise SystemExit(
        f"J813 firmware is larger than its declared FD region: "
        f"{source_size:#x} > {declared_size:#x}"
    )
with source.open("rb") as input_stream, destination.open("xb") as output_stream:
    shutil.copyfileobj(input_stream, output_stream, 8 * 1024 * 1024)
    output_stream.write(b"\xff" * (declared_size - source_size))
PY
    python3 "$REPO_DIR/tools/prepare-appended-fat-ramdisk.py" \
        --input "$WINPE_IMAGE" --header-output "$WINPE_HEADER" >/dev/null
    printf 'J813 padded Mu FD: %s (%#x bytes; NTASI header follows at FdTop)\n' \
        "$MU_GUEST_FIRMWARE" "$J813_DECLARED_FD_SIZE"
    printf 'J813 WinPE image: %s\n' "$WINPE_IMAGE"
    printf 'J813 WinPE SHA-256: %s\n' "$WINPE_ACTUAL_SHA256"
fi

if ((VALIDATE_ONLY)); then
    if [[ -n "$WINPE_IMAGE" ]]; then
        printf 'J813 UEFI + appended WinPE validation: PASS\n'
    else
        printf 'J813 UEFI artifact validation: PASS\n'
    fi
    exit 0
fi

[[ -x "$PYTHON" ]] || PYTHON="$(command -v python3)"
for required in \
    "$M1N1_DIR/proxyclient/tools/reboot.py" \
    "$M1N1_DIR/proxyclient/tools/chainload.py" \
    "$M1N1_DIR/proxyclient/tools/run_guest.py"; do
    [[ -f "$required" ]] || { printf 'Missing m1n1 runtime file: %s\n' "$required" >&2; exit 1; }
done

discover_devices() {
    local candidate peer
    shopt -s nullglob
    for candidate in /dev/cu.usbmodem*1; do
        peer="${candidate%1}3"
        if [[ -e "$peer" ]]; then
            [[ -n "$M1N1_DEVICE" ]] || M1N1_DEVICE="$candidate"
            [[ -n "$MU_UART_DEVICE" ]] || MU_UART_DEVICE="$peer"
            break
        fi
    done
    shopt -u nullglob
}

discover_devices
[[ -n "$M1N1_DEVICE" && -e "$M1N1_DEVICE" ]] || {
    printf 'No m1n1 USB proxy endpoint found; pass --device PATH.\n' >&2
    exit 1
}
export M1N1DEVICE="$M1N1_DEVICE"
export M1N1TIMEOUT="${M1N1TIMEOUT:-5}"
export PYTHONUNBUFFERED=1

if ((REBOOT)); then
    printf '[1/3] Rebooting the resident m1n1 proxy...\n'
    previous_device_identity="$(stat -f '%d:%i:%r' "$M1N1_DEVICE")"
    "$PYTHON" "$M1N1_DIR/proxyclient/tools/reboot.py" || true
    PYTHONPATH="$REPO_DIR/auroradbg/src${PYTHONPATH:+:$PYTHONPATH}" \
        "$PYTHON" -m auroradbg.device_wait "$M1N1_DEVICE" \
        --previous "$previous_device_identity" --timeout 90
fi

if ((CHAINLOAD)); then
    printf '[2/3] RAM-chainloading merged J813 m1n1...\n'
    "$PYTHON" "$M1N1_DIR/proxyclient/tools/chainload.py" "$M1N1_IMAGE"
else
    # The sealed artifact above was validated but is NOT what runs here; the
    # machine runs whatever m1n1 is installed on it. Say so, because the
    # digest printed a few lines up otherwise reads as a guarantee about the
    # running image, and a stale install would look like a code regression.
    printf '[2/3] Reusing installed resident m1n1 proxy.\n'
    printf '      Running image is the INSTALLED m1n1, not the artifact above.\n'
    printf '      Re-run the installer if that artifact has moved on.\n'
fi
if ((QUIET_RXDIAG)); then
    PYTHONPATH="$M1N1_DIR/proxyclient${PYTHONPATH:+:$PYTHONPATH}" \
        "$PYTHON" "$REPO_DIR/tools/quiet-m1n1-rxdiag.py"
fi
PYTHONPATH="$M1N1_DIR/proxyclient${PYTHONPATH:+:$PYTHONPATH}" \
    "$PYTHON" "$T8142_RESIDENT_TIMER_PATCH"

mkdir -p "$MU_LOG_DIR"
RUN_STAMP="$(date +%Y%m%d-%H%M%S)"
MU_LOG="$MU_LOG_DIR/uefi-$RUN_STAMP.log"
if ((CAPTURE_MU_UART)) && [[ -n "$MU_UART_DEVICE" ]]; then
    screen -S aurora-j813-uart -X quit >/dev/null 2>&1 || true
    MU_UART_LOG="$MU_LOG_DIR/secondary-uart-$RUN_STAMP.log"
    MU_UART_EVENTS="$MU_LOG_DIR/secondary-uart-$RUN_STAMP.events.log"
    UART_CAPTURE_READY="$MU_LOG_DIR/.secondary-uart-$RUN_STAMP.ready"
    PYTHONPATH="$REPO_DIR/auroradbg/src${PYTHONPATH:+:$PYTHONPATH}" \
        "$PYTHON" -m auroradbg.uart_capture \
        --device "$MU_UART_DEVICE" --baudrate 500000 \
        --output "$MU_UART_LOG" --ready-file "$UART_CAPTURE_READY" \
        >"$MU_UART_EVENTS" 2>&1 &
    UART_CAPTURE_PID=$!
    for _ in {1..50}; do
        [[ -e "$UART_CAPTURE_READY" ]] && break
        kill -0 "$UART_CAPTURE_PID" >/dev/null 2>&1 || break
        sleep 0.1
    done
    if [[ -e "$UART_CAPTURE_READY" ]]; then
        printf '[3/3] Reconnecting Mu UART capture: %s\n' "$MU_UART_LOG"
    else
        printf '[3/3] Mu UART capture is waiting for %s; it will connect automatically.\n' \
            "$MU_UART_DEVICE" >&2
    fi
fi

printf '[3/3] Launching J813 Mu; primary trace: %s\n' "$MU_LOG"
args=(-r -E 0 -l "$MU_LOG" --abort-on-script-error)
((PAUSE_BEFORE_GUEST)) && args+=(-S)
[[ -z "$M1N1_PRELOAD_SCRIPT" ]] || args+=(-m "$M1N1_PRELOAD_SCRIPT")
[[ "${AURORADBG_HOOK_EXCEPTIONS:-0}" == "1" ]] && args+=(-e)
if [[ -n "$WINPE_IMAGE" ]]; then
    args+=(-a "$WINPE_HEADER" -a "$WINPE_IMAGE")
fi

# Direct invocations of this launcher bypass auroradbg.boot._environment().
# Recreate that child-process contract here so the preload script is not
# dependent on whatever happened to be exported in the caller's shell.
export AURORADBG_MU_PROFILE="$EXPECTED_MU_PROFILE"
export AURORADBG_M1N1_CONTROL_SOCKET="${AURORADBG_M1N1_CONTROL_SOCKET:-/tmp/auroradbg-hv-$(id -u).sock}"
export AURORADBG_DRIVERS="${AURORADBG_DRIVERS:-$REPO_DIR/drivers}"
export WINDOWS_DEBUG_MODULE="${WINDOWS_DEBUG_MODULE:-$REPO_DIR/auroradbg/src/auroradbg/m1n1_plugin.py}"
export WINDOWS_KERNEL_SYMBOL_MODE="${WINDOWS_KERNEL_SYMBOL_MODE:-public-corroboration}"
export AURORADBG_WIRELESS="${AURORADBG_WIRELESS:-0}"
export AURORADBG_GPU_INITDATA="${AURORADBG_GPU_INITDATA:-0}"
export AURORADBG_USB3_LEFT="${AURORADBG_USB3_LEFT:-0}"
export AURORADBG_USB3_RIGHT="${AURORADBG_USB3_RIGHT:-0}"
export AURORADBG_USB4_LEFT="${AURORADBG_USB4_LEFT:-0}"
export NTASI_ATCPHY_ARM_GUEST_USB3="${NTASI_ATCPHY_ARM_GUEST_USB3:-$AURORADBG_USB3_RIGHT}"
export NTASI_ATCPHY_PIPE_POLICY="${NTASI_ATCPHY_PIPE_POLICY:-defer}"

cd "$M1N1_DIR"
set +e
PYTHONPATH="$REPO_DIR/auroradbg/src${PYTHONPATH:+:$PYTHONPATH}" \
    "$PYTHON" proxyclient/tools/run_guest.py "${args[@]}" "$MU_GUEST_FIRMWARE"
guest_status=$?
set -e
if [[ -n "$UART_CAPTURE_PID" ]] && kill -0 "$UART_CAPTURE_PID" >/dev/null 2>&1; then
    printf 'Primary transport ended (status %d); capturing UART for %ss across reset.\n' \
        "$guest_status" "$MU_UART_CAPTURE_GRACE_SECONDS" >&2
    sleep "$MU_UART_CAPTURE_GRACE_SECONDS"
fi
exit "$guest_status"
