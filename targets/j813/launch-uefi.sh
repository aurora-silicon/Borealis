#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
M1N1_DIR="${M1N1_DIR:-$(dirname "$REPO_DIR")/m1n1-windows}"
PYTHON="${M1N1_PYTHON:-$M1N1_DIR/.venv/bin/python}"
M1N1_DEVICE="${M1N1_DEVICE:-}"
MU_UART_DEVICE="${MU_UART_DEVICE:-}"
M1N1_ARTIFACT_DIR="${AURORA_M1N1_ARTIFACT_DIR:-}"
MU_ARTIFACT_DIR="${AURORA_MU_ARTIFACT_DIR:-}"
MU_LOG_DIR="${MU_LOG_DIR:-$REPO_DIR/build/m5-air-readiness/logs}"
REBOOT=1
CAPTURE_MU_UART=1
VALIDATE_ONLY=0
PAUSE_BEFORE_GUEST=0

usage() {
    printf 'Usage: %s [--no-reboot] [--pause-before-guest] [--validate-only] [--device PATH] [--uart-device PATH] [--no-uart-log] --m1n1-artifacts DIR --mu-artifacts DIR\n' "$0"
    printf '\nValidate the J813 artifacts, RAM-chainload m1n1, and launch the M5 UEFI shell.\n'
}

while (($#)); do
    case "$1" in
        --no-reboot) REBOOT=0; shift ;;
        --pause-before-guest) PAUSE_BEFORE_GUEST=1; shift ;;
        --validate-only) VALIDATE_ONLY=1; shift ;;
        --no-uart-log) CAPTURE_MU_UART=0; shift ;;
        --device) M1N1_DEVICE="$2"; shift 2 ;;
        --uart-device) MU_UART_DEVICE="$2"; shift 2 ;;
        --m1n1-artifacts) M1N1_ARTIFACT_DIR="$2"; shift 2 ;;
        --mu-artifacts) MU_ARTIFACT_DIR="$2"; shift 2 ;;
        # Accepted for command compatibility. The manifests seal their own files.
        --m1n1-manifest-sha256|--mu-manifest-sha256) shift 2 ;;
        --winpe-image|--winpe-image-sha256|--winpe-profile|--winpe-manifest-sha256)
            printf 'J813 is currently a UEFI-shell target; WinPE payloads are not enabled yet.\n' >&2
            exit 2
            ;;
        -h|--help) usage; exit 0 ;;
        *) printf 'Unknown argument: %s\n' "$1" >&2; usage >&2; exit 2 ;;
    esac
done

[[ -n "$M1N1_ARTIFACT_DIR" && -d "$M1N1_ARTIFACT_DIR" ]] || {
    printf 'Missing required m1n1 artifact directory: %s\n' "$M1N1_ARTIFACT_DIR" >&2
    exit 2
}
[[ -n "$MU_ARTIFACT_DIR" && -d "$MU_ARTIFACT_DIR" ]] || {
    printf 'Missing required Mu artifact directory: %s\n' "$MU_ARTIFACT_DIR" >&2
    exit 2
}

IFS=$'\t' read -r M1N1_IMAGE M1N1_SHA256 MU_FIRMWARE MU_SHA256 < <(
    python3 - "$M1N1_ARTIFACT_DIR" "$MU_ARTIFACT_DIR" <<'PY'
import hashlib
import json
from pathlib import Path
import sys


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


m1n1_dir = Path(sys.argv[1]).resolve()
m1n1_manifest = json.loads((m1n1_dir / "manifest.json").read_text(encoding="utf-8"))
if m1n1_manifest.get("schema") != "ntasi.j414s.m1n1-unified.v1":
    raise SystemExit("unsupported m1n1 manifest schema")
macho = m1n1_dir / "m1n1.macho"
record = m1n1_manifest.get("files", {}).get("m1n1.macho", {})
if not macho.is_file() or sha256(macho) != record.get("sha256"):
    raise SystemExit("m1n1.macho is missing or does not match its manifest")

mu_dir = Path(sys.argv[2]).resolve()
mu_manifest = json.loads((mu_dir / "manifest.json").read_text(encoding="utf-8"))
if mu_manifest.get("schema") != "aurora.j813.mu-profile.v1":
    raise SystemExit("unsupported J813 Mu manifest schema")
if mu_manifest.get("artifact_status") != "READY_FOR_SUPERVISED_HARDWARE_TEST":
    raise SystemExit("J813 Mu artifact is not ready for supervised hardware testing")
if mu_manifest.get("hardware_touched") is not False:
    raise SystemExit("J813 Mu manifest has an invalid hardware_touched state")
if mu_manifest.get("profile", {}).get("name") != "uefi-shell-aic":
    raise SystemExit("J813 Mu manifest is not the uefi-shell-aic profile")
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

if ((VALIDATE_ONLY)); then
    printf 'J813 UEFI artifact validation: PASS\n'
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

printf '[2/3] RAM-chainloading merged J813 m1n1...\n'
"$PYTHON" "$M1N1_DIR/proxyclient/tools/chainload.py" "$M1N1_IMAGE"

mkdir -p "$MU_LOG_DIR"
MU_LOG="$MU_LOG_DIR/uefi-$(date +%Y%m%d-%H%M%S).log"
if ((CAPTURE_MU_UART)) && [[ -n "$MU_UART_DEVICE" ]] && command -v screen >/dev/null 2>&1; then
    screen -S aurora-j813-uart -X quit >/dev/null 2>&1 || true
    TERM=xterm screen -dmS aurora-j813-uart "$MU_UART_DEVICE" 500000
    screen -S aurora-j813-uart -p 0 -X logfile "$MU_LOG_DIR/secondary-uart.log"
    screen -S aurora-j813-uart -p 0 -X log on
fi

printf '[3/3] Launching J813 Mu; primary trace: %s\n' "$MU_LOG"
args=(-r -E 0 -l "$MU_LOG" --abort-on-script-error)
((PAUSE_BEFORE_GUEST)) && args+=(-S)
cd "$M1N1_DIR"
exec "$PYTHON" proxyclient/tools/run_guest.py "${args[@]}" "$MU_FIRMWARE"
