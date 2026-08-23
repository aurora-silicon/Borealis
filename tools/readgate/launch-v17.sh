#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Launch the v17 READ-ONLY re-measurement + read-verification image.
#
# THIS IS THE FIRST HARDWARE ACTION AFTER THE USER REPARTITIONS THE DISK.
# It runs SURVEY first (measures the new layout, applies no expectations, so a
# changed disk cannot make it fail) and then the GATE, which WILL report
# LAYOUT-IDENTITY until the pin is regenerated from the survey output. That
# failure is the correct result on a repartitioned disk, not a defect.
#
# v17 supersedes v16 (partition index >= 16 no longer silently skips its
# two-path check; survey no longer reports in the gate's authorization words).
# v16 superseded v15 (survey mode + one named LAYOUT-IDENTITY failure) which
# superseded v14 (whose gate assumed a 4096-byte sector size when the geometry
# IOCTL failed, making the UNMOUNTABLE verdict rest on a value nothing read).
#
# Guarded on purpose. There is exactly one target Mac and the orchestrator is
# the hardware arbiter; this refuses to run unless the slot has been granted
# explicitly:
#
#     AURORA_SLOT_GRANTED=1 zsh tools/readgate/launch-v17.sh
#
# It re-hashes the pinned artifact pair immediately before launching, because a
# pinned hash that was checked at build time and not at launch time is not a
# pin. It also refuses if the ABG daemon is running stale source, which is how
# a fix can silently fail to be in effect.
set -euo pipefail
# Resolve the script's own directory BEFORE the cd below. ${0:a} is relative
# to the CURRENT directory at the moment it is expanded, so using it after a
# cd resolved it against the wrong tree and the daemon check could not be
# found -- which failed the launch closed, correctly, but for a reason that
# had nothing to do with the daemon.
HERE=${0:a:h}
cd /Users/dj/Developer/AuroraSilicon

ABG=auroradbg/.venv/bin/abg
ROOT=/Users/dj/Developer/AuroraSilicon/AuroraSilicon

M1N1=$ROOT/build/m1n1-unified/aeda1dad3c5bb5b4ae4cb18176496431af5e6c57/artifacts
MU=$ROOT/build/m2-pro/internal-storage/fbd8fc9f0c82048f665b8e7145cb1b89f07dd0f4/artifacts
IMG=$ROOT/build/j414s-ans-audit-winpe-v17/j414s-ans-audit-winpe.img

M1N1_SHA=1eee037bc6a87833ec4b01c21721a7737d9ede2f84c8f70a4ae210f86c12563e
MU_SHA=604d666ace732e0960e418b321a77eabfa77556836428bbbbf1d6c2686622b19
MU_MANIFEST_SHA=86e0d0c934c9e8ef4598cb33016e71ae15346eca0a92ea42482dd54a33bddb3b
IMG_SHA=92b6a2e1e66d829b605d60634d884c3c328b290c2690409042cdef2016768218
GATE_SHA=4d9dc98f6b1140c0b88314b4715487be9d90d5a0bec7427dd08f87e745683326

[[ ${AURORA_SLOT_GRANTED:-0} == 1 ]] || {
  print -u2 "REFUSING: the hardware slot has not been granted."
  print -u2 "Run with AURORA_SLOT_GRANTED=1 only after the orchestrator grants it."
  exit 2
}

print "== re-hashing the pinned pair (a pin checked only at build time is not a pin) =="
check() {
  local got=$(shasum -a 256 "$1" | awk '{print $1}')
  if [[ $got != $2 ]]; then
    print -u2 "REFUSING: $1"
    print -u2 "  got  $got"
    print -u2 "  want $2"
    exit 3
  fi
  print "  OK $(basename $1)"
}
check "$M1N1/m1n1.macho" "$M1N1_SHA"
check "$MU/MACBOOKPROEARLY2023_EFI.fd" "$MU_SHA"
check "$MU/manifest.json" "$MU_MANIFEST_SHA"
check "$IMG" "$IMG_SHA"

print "== the Mu artifact must still be the profile this run depends on =="
# Re-pinning after someone else's rebuild is the moment a profile silently
# changes underneath us. The FD hash proves WHICH file; only the manifest
# proves WHAT it is. ANS Block I/O in particular is load-bearing: without it
# BDS never sees the internal disk and the run proves nothing.
python3 - "$MU/manifest.json" <<'PYCHECK'
import json, sys
m = json.load(open(sys.argv[1]))
want = {
    "profile name": (m.get("profile", {}).get("name"), "internal-storage"),
    "profile_abi": (m.get("profile", {}).get("profile_abi"),
                    "ntasi.j414s.windows.internal-storage-warm-handoff.v3"),
    "PcdAppleAnsPublishBlockIo": (m["build"]["pcds"].get("PcdAppleAnsPublishBlockIo"), 1),
    "PcdAppleAnsPreserveForOs": (m["build"]["pcds"].get("PcdAppleAnsPreserveForOs"), 1),
}
bad = [f"  {k}: got {got!r} want {exp!r}" for k, (got, exp) in want.items() if got != exp]
if bad:
    print("REFUSING: the re-pinned Mu artifact is not the profile this run needs:",
          file=sys.stderr)
    print("\n".join(bad), file=sys.stderr)
    raise SystemExit(5)
print("  OK profile, ABI and the two load-bearing ANS PCDs all as required")
PYCHECK

print "== daemon must be running current source =="
$ABG --compact status | python3 "$HERE/check-daemon-fresh.py"

print "== boot =="
# --profile is passed explicitly: without it, ABG revisions before the
# _safe_profile fix raise TypeError inside resolve_profile.
# No USB3/USB4 for an ANS run: --no-usb3-right, no --usb3-left, no Type5 action.
exec $ABG boot run \
  --profile internal-storage \
  --no-usb3-right \
  --m1n1-artifacts "$M1N1" \
  --mu-artifacts "$MU" \
  --winpe-image "$IMG" \
  --winpe-image-sha256 "$IMG_SHA"
