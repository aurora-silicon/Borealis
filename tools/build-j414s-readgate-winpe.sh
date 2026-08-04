#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Build a STRICTLY READ-ONLY read-verification WinPE RAM disk.
#
#   usage: build-j414s-readgate-winpe.sh <new-version> <base-version>
#   e.g.   build-j414s-readgate-winpe.sh v14 v13
#
# It reuses the boot.wim of an already-proven image (so the boot plumbing that
# took six fixes to get right is not disturbed) and changes only two things:
# the startup action, and the addition of the gate executable.
#
# THE REFUSALS BELOW ARE THE POINT OF THIS SCRIPT. Three whole classes of bug
# that have already cost this project runs are made unpackageable:
#
#   1. A write slipping into a "read-only" image. Every write-capable verb is
#      searched for in the action. Finding one aborts the build.
#   2. The v12 logging divergence. Any `>` redirect aimed at a device path
#      aborts the build, and the action must route every port write through a
#      single `:send` routine that its own probe also calls.
#   3. A stale artifact masquerading as a fresh one. The build tag, the gate
#      binary hash and the driver hash are all read back OUT OF THE BUILT WIM
#      and compared, not assumed from the inputs.
set -euo pipefail

cd /Users/dj/Developer/AuroraSilicon/AuroraSilicon
HERE=${0:a:h}
SP=/private/tmp/claude-501/-Users-dj-Developer-AuroraSilicon/f2fbc98c-fa4a-4273-82d5-2244251fba49/scratchpad

IV=${1:?new image version, e.g. v14}
PV=${2:?base image version to inherit boot.wim from, e.g. v13}
ACTION=${3:-integration/hardware/m2-pro/ans-nvme/internal-winpe-readgate.cmd}
# Write policy. Default is READ-ONLY: no write verb of any kind may appear.
#   AURORA_WRITE_POLICY=driver-install  permits EXACTLY the offline driver
#   install (Dism /Add-Driver, reg load/add/unload) and STILL refuses bcdedit,
#   format and destructive diskpart. It is opt-in per build and is recorded in
#   the build tag, so an image cannot acquire write capability by accident or
#   carry it silently.
WRITE_POLICY=${AURORA_WRITE_POLICY:-read-only}
[[ $WRITE_POLICY == read-only || $WRITE_POLICY == driver-install ]] || {
  print -u2 "REFUSING: unknown AURORA_WRITE_POLICY=$WRITE_POLICY"; exit 2; }

NVME=build/apple-nvme-internal-boot-stage-v6-0.23.0.0/package
GATE=tools/readgate/build/aurora-readgate.exe
OUT=build/j414s-ans-audit-winpe-$IV
BCD_SHA=dd15841b4a1018f5412334ceb30964341b9ddbf4f94934a6a9be963ab9612be7
EXPECT_DISK_GUID=F6C7D874-116F-4156-AD0B-CF6D313330FB

[[ ! -e $OUT ]] || { print -u2 "REFUSING: $OUT exists -- never overwrite a built image, always make a new version"; exit 2; }
# A build that dies partway must not leave a directory that looks like a
# finished image. Anything short of the final `print "BUILD OK"` removes it.
BUILD_COMPLETE=0
cleanup() { (( BUILD_COMPLETE )) || { print -u2 "build failed -- removing partial $OUT"; rm -rf "$OUT"; } }
trap cleanup EXIT
[[ -f $GATE ]] || { print -u2 "REFUSING: $GATE missing -- run tools/readgate/build-readgate.sh first"; exit 2; }
[[ -f build/j414s-ans-audit-winpe-$PV/boot.wim ]] || { print -u2 "REFUSING: base $PV has no boot.wim"; exit 2; }

# ---------------------------------------------------------------------------
# REFUSAL 1 + 2: audit the action before it goes anywhere near a WIM
# ---------------------------------------------------------------------------
print "== action audit =="
python3 - "$ACTION" "$WRITE_POLICY" <<'PY'
import re, sys

path = sys.argv[1]
policy = sys.argv[2]
text = open(path, encoding="utf-8").read()

# Strip `rem` comment lines first: this file documents the very commands it
# must not contain, and a scanner that matched its own explanatory prose would
# be the same mistake as a test asserting on its own comment.
body = "\n".join(
    ln for ln in text.splitlines()
    if not re.match(r'^\s*(rem\b|::)', ln, re.I)
)

# bcdedit is refused under EVERY policy. The BCD path is frozen: a boot
# manager that cannot find its loader is recoverable, a corrupted BCD store on
# the only ESP is a bench trip. Nothing here may write it.
ALWAYS_REFUSED = [
    (r'\bbcdedit(\.exe)?\b.*?/(set|delete|create|import|export|default)\b',
     'bcdedit writes the BCD -- refused under every policy, the BCD path is frozen'),
    (r'\bformat\b', 'format destroys a volume'),
    (r'\bDism(\.exe)?\b.*?/Apply', 'Dism /Apply writes a whole image'),
]
# Permitted only when the build explicitly opts into driver-install.
DRIVER_INSTALL_VERBS = [
    (r'\bDism(\.exe)?\b.*?/Add-Driver', 'Dism /Add-Driver writes the offline image'),
    (r'\breg(\.exe)?\s+(load|add|unload)\b', 'reg writes a hive'),
]
# Never permitted regardless of policy.
WRITE_VERBS = [
    (r'\breg(\.exe)?\s+(delete|import|copy)\b', 'reg delete/import/copy writes a hive destructively'),
]
problems = []
for pat, why in ALWAYS_REFUSED:
    m = re.search(pat, body, re.I | re.S)
    if m:
        problems.append(f"write verb {m.group(0)[:60]!r}: {why}")
for pat, why in WRITE_VERBS:
    m = re.search(pat, body, re.I | re.S)
    if m:
        problems.append(f"write verb {m.group(0)[:60]!r}: {why}")
for pat, why in DRIVER_INSTALL_VERBS:
    m = re.search(pat, body, re.I | re.S)
    if m and policy != "driver-install":
        problems.append(
            f"write verb {m.group(0)[:60]!r}: {why}. This build is "
            f"AURORA_WRITE_POLICY={policy}; set it to driver-install to "
            f"permit exactly the offline driver install.")
print(f"  write policy: {policy}")

# diskpart script contents: only reporting commands are permitted.
DISKPART_WRITE = r'\becho\s+(create|delete|format|assign|remove|active|inactive|clean|convert|shrink|extend|set\s+id|attributes|online|offline|gpt|expand)\b'
m = re.search(DISKPART_WRITE, body, re.I)
if m:
    problems.append(f"diskpart write command {m.group(0)!r}")

# Any copy/move/del whose destination is not the X: RAM disk or the log port.
for m in re.finditer(r'^\s*(copy|xcopy|move|del|erase|md|mkdir|rd|rmdir)\b(.*)$',
                     body, re.I | re.M):
    verb, rest = m.group(1), m.group(2)
    ok = ('%OUT%' in rest or '"X:' in rest or '%COM%' in rest
          or '"%~1"' in rest or '%STAGE%' in rest)
    if not ok:
        problems.append(f"{verb} with a destination that is not X: or the port: {m.group(0).strip()!r}")

# REFUSAL 2: the v12 bug. This is a WHITELIST, not a blacklist, and that
# distinction is the whole point.
#
# The first version of this check searched for `>` aimed at a literal device
# path (\\.\... or COMn). Executing it against a deliberately reintroduced v12
# bug showed it PASSED: the realistic form of the bug is `>"%COM%"`, a
# variable, which no blacklist of literal paths can catch. Blacklists here
# enumerate the mistakes we have already made; a whitelist covers the ones we
# have not.
#
# So: every redirect target must be nul, another file descriptor, or a path on
# the X: RAM disk. Anything else -- device path, variable, drive letter -- is
# refused.
for m in re.finditer(r'(\d?)(>>?)\s*(&\d|"[^"]*"|[^\s"]+)', body):
    target = m.group(3)
    bare = target.strip('"')
    ok = (
        bare.lower() == 'nul'
        or target.startswith('&')
        or bare.startswith('%OUT%')
        or bare.upper().startswith('X:')
    )
    if not ok:
        problems.append(
            f"redirect {m.group(0).strip()!r} targets {target!r}; only nul, "
            f"a file descriptor, %OUT% or X: are permitted -- writes to the "
            f"log port must go through :send"
        )

# The port must be touched in exactly one place, and the probe must go
# through it.
#
# The first version anchored on `:probe`, which also matches every `call
# :probe` line, so `.*?call :send` found the one inside :emit and the check
# could never fail. Split the file into labelled routines and inspect the
# BODY of the :probe label instead -- assert on structure, not on a substring
# that happens to appear nearby.
routines = {}
current = '<top>'
for ln in body.splitlines():
    m = re.match(r'^\s*:([A-Za-z_][A-Za-z0-9_]*)\s*$', ln)
    if m:
        current = m.group(1)
        routines[current] = []
    else:
        routines.setdefault(current, []).append(ln)

com_writers = [name for name, lines in routines.items()
               if re.search(r'"%COM%"', '\n'.join(lines))]
if com_writers != ['send']:
    problems.append(
        f"expected exactly ONE routine to write to %COM% and for it to be "
        f":send, found {com_writers}"
    )
probe_body = '\n'.join(routines.get('probe', []))
if not probe_body:
    problems.append("no :probe routine found")
elif not re.search(r'call\s+:send\b', probe_body, re.I):
    problems.append("the :probe routine does not call :send, so probe and emit can diverge")
emit_body = '\n'.join(routines.get('emit', []))
if emit_body and not re.search(r'call\s+:send\b', emit_body, re.I):
    problems.append("the :emit routine does not call :send")

for p in problems:
    print("  REFUSE:", p)
if problems:
    sys.exit(3)
print("  OK: no write verb, no device-path redirect, single :send used by :probe")
PY

# ---------------------------------------------------------------------------
# assemble
# ---------------------------------------------------------------------------
mkdir -p "$OUT/runtime"
cp -c "build/j414s-ans-audit-winpe-$PV/boot.wim" "$OUT/boot.wim"

GATE_SHA=$(shasum -a 256 "$GATE" | awk '{print $1}')
SYS_SHA=$(shasum -a 256 "$NVME/AppleNvme.sys" | awk '{print $1}')
BUILD_TAG="$IV gate=${GATE_SHA:0:8} nvme=${SYS_SHA:0:8} policy=$WRITE_POLICY"

python3 - "$ACTION" "$OUT/runtime/aurora-ans-internal.cmd" "$BUILD_TAG" "$EXPECT_DISK_GUID" <<'PY'
from pathlib import Path
import sys
src, dst, tag, guid = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3], sys.argv[4]
text = src.read_text(encoding="utf-8").replace("\r\n", "\n")
assert "__AURORA_BUILD__" in text, "action lost its build-tag placeholder"
assert "__EXPECT_DISK_GUID__" in text, "action lost its disk-GUID placeholder"
text = text.replace("__AURORA_BUILD__", tag).replace("__EXPECT_DISK_GUID__", guid)
data = text.replace("\n", "\r\n").encode("utf-8")
assert b"__AURORA_BUILD__" not in data and b"__EXPECT_DISK_GUID__" not in data
dst.write_bytes(data)
print("  action bytes", len(data), "tag", tag)
PY

mkdir -p "$OUT/runtime/readgate"
cp -c "$GATE" "$OUT/runtime/readgate/aurora-readgate.exe"

print "== inject into WIM image 2 =="
{
  print -r -- "delete --force '\\Windows\\System32\\aurora-ans-internal.cmd'"
  print -r -- "add '$PWD/$OUT/runtime/aurora-ans-internal.cmd' '\\Windows\\System32\\aurora-ans-internal.cmd'"
  print -r -- "delete --force --recursive '\\readgate'"
  print -r -- "add '$PWD/$OUT/runtime/readgate' '\\readgate'"
} | wimlib-imagex update "$OUT/boot.wim" 2 --check >/dev/null

# ---------------------------------------------------------------------------
# REFUSAL 3: read everything back OUT OF THE WIM
# ---------------------------------------------------------------------------
print "== readback =="
rm -rf "$OUT/wim-readback"; mkdir -p "$OUT/wim-readback"
wimlib-imagex extract "$OUT/boot.wim" 2 \
  Windows/System32/aurora-ans-internal.cmd \
  readgate/aurora-readgate.exe \
  package/AppleNvme.sys \
  --preserve-dir-structure --dest-dir="$OUT/wim-readback" >/dev/null

RB_CMD="$OUT/wim-readback/Windows/System32/aurora-ans-internal.cmd"
grep -Fq "AURORA_BUILD=$BUILD_TAG" "$RB_CMD" || { print -u2 "REFUSING: build tag missing from the WIM copy"; exit 3; }
grep -Fq "$EXPECT_DISK_GUID" "$RB_CMD" || { print -u2 "REFUSING: disk GUID missing from the WIM copy"; exit 3; }
[[ $(shasum -a 256 "$OUT/wim-readback/readgate/aurora-readgate.exe" | awk '{print $1}') == "$GATE_SHA" ]] \
  || { print -u2 "REFUSING: gate binary in the WIM does not match the one built"; exit 3; }
[[ $(shasum -a 256 "$OUT/wim-readback/package/AppleNvme.sys" | awk '{print $1}') == "$SYS_SHA" ]] \
  || { print -u2 "REFUSING: AppleNvme.sys drifted from the sealed stage"; exit 3; }
print "  OK: action tag, disk GUID, gate hash and driver hash all verified from inside the WIM"

# ---------------------------------------------------------------------------
# ramdisk
# ---------------------------------------------------------------------------
print "== FAT ramdisk =="
zsh tools/build-winpe-fat-ramdisk.sh "$OUT/boot.wim" "$OUT/j414s-ans-audit-winpe-nobcd.img" >/dev/null
IMG=$PWD/$OUT/j414s-ans-audit-winpe-nobcd.img
ATT=$(hdiutil attach -nobrowse -imagekey diskimage-class=CRawDiskImage "$IMG" 2>/dev/null)
DEV=$(print -r -- "$ATT" | awk 'NR==1{print $1}')
MNT=$(print -r -- "$ATT" | awk -F'\t' 'NF>=3 && $NF ~ /^\/Volumes\//{m=$NF} END{print m}')
COPYFILE_DISABLE=1 cp "$SP/v7work/bcd-v6.hive" "$MNT/efi/microsoft/boot/bcd"
sync
if [[ $(shasum -a 256 "$MNT/efi/microsoft/boot/bcd" | awk '{print $1}') != "$BCD_SHA" ]]; then
  hdiutil detach "$DEV" >/dev/null
  print -u2 "REFUSING: ramdisk BCD hash mismatch"
  exit 3
fi
/usr/sbin/dot_clean -m "$MNT" || true
sync
hdiutil detach "$DEV" >/dev/null
mv "$OUT/j414s-ans-audit-winpe-nobcd.img" "$OUT/j414s-ans-audit-winpe.img"

# The header goes INSIDE the versioned output directory, not into a shared
# scratch dir. It used to live in $SP/v7work/$IV-header.bin, which meant
# deleting a build directory did NOT delete its header -- so a rebuild of the
# same version hit prepare-appended-fat-ramdisk.py's (correct) refusal to
# overwrite, and failed AFTER the image had already been moved into place,
# leaving a half-built directory. Versioned artifacts belong together.
python3 tools/prepare-appended-fat-ramdisk.py \
  --input "$OUT/j414s-ans-audit-winpe.img" \
  --header-output "$OUT/appended-header.bin" \
  | python3 -c "import json,sys; d=json.load(sys.stdin); print('  CRC', d['image_crc32'])"

IMG_SHA=$(shasum -a 256 "$OUT/j414s-ans-audit-winpe.img" | awk '{print $1}')
print "IMAGE   $PWD/$OUT/j414s-ans-audit-winpe.img"
print "SHA256  $IMG_SHA"
print "GATE    $GATE_SHA"
BUILD_COMPLETE=1
print "BUILD OK $IV"
