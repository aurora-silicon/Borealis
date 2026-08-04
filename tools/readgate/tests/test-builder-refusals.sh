#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Prove the image builder's refusals actually fire.
#
# The builder promises that a read-only image cannot contain a write, and that
# the v12 logging divergence cannot be reintroduced. A promise that has never
# been observed to trigger is not evidence -- these cases make each refusal
# happen on purpose and require the build to abort.
set -uo pipefail
cd /Users/dj/Developer/AuroraSilicon/AuroraSilicon

BUILDER=tools/build-j414s-readgate-winpe.sh
CLEAN=integration/hardware/m2-pro/ans-nvme/internal-winpe-readgate.cmd
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"; rm -rf build/j414s-ans-audit-winpe-vREFUSALTEST' EXIT

fails=0

# `zsh builder ... | head` would report head's status, which is how a refusal
# test quietly turns into a test of nothing. Capture the builder's own status.
run_audit() {
  local action=$1
  local policy=${2:-read-only}
  AURORA_WRITE_POLICY=$policy zsh "$BUILDER" vREFUSALTEST v13 "$action" >"$TMP/out.txt" 2>&1
  print $?
}

expect_refused_under() {
  local name=$1 action=$2 policy=$3 needle=$4
  local rc=$(run_audit "$action" "$policy")
  rm -rf build/j414s-ans-audit-winpe-vREFUSALTEST
  if [[ $rc -eq 0 ]]; then
    print "FAIL  $name -- builder ACCEPTED it under policy=$policy"
    ((fails++)); return
  fi
  if ! grep -Fq "$needle" "$TMP/out.txt"; then
    print "FAIL  $name -- refused (rc=$rc) but not for the expected reason"
    grep 'REFUSE' "$TMP/out.txt" | sed 's/^/        got: /'
    ((fails++)); return
  fi
  print "ok    $name -- refused under policy=$policy (rc=$rc)"
}

expect_accepted_under() {
  local name=$1 action=$2 policy=$3
  run_audit "$action" "$policy" >/dev/null
  rm -rf build/j414s-ans-audit-winpe-vREFUSALTEST
  if ! grep -q "OK: no write verb" "$TMP/out.txt"; then
    print "FAIL  $name -- refused under policy=$policy, expected acceptance"
    grep 'REFUSE' "$TMP/out.txt" | sed 's/^/        /'
    ((fails++)); return
  fi
  print "ok    $name -- accepted under policy=$policy"
}

expect_refused() {
  local name=$1 action=$2 needle=$3
  local rc=$(run_audit "$action")
  rm -rf build/j414s-ans-audit-winpe-vREFUSALTEST
  if [[ $rc -eq 0 ]]; then
    print "FAIL  $name -- builder ACCEPTED it (rc=0)"
    ((fails++)); return
  fi
  if ! grep -Fq "$needle" "$TMP/out.txt"; then
    print "FAIL  $name -- refused (rc=$rc) but not for the expected reason"
    print "        wanted: $needle"
    grep 'REFUSE' "$TMP/out.txt" | sed 's/^/        got: /'
    ((fails++)); return
  fi
  print "ok    $name -- refused (rc=$rc)"
}

print "== the clean read-only action must PASS the audit =="
rc=$(run_audit "$CLEAN")
rm -rf build/j414s-ans-audit-winpe-vREFUSALTEST
if grep -q "OK: no write verb" "$TMP/out.txt"; then
  print "ok    clean action passes the audit"
else
  print "FAIL  clean action was refused by its own audit"
  grep 'REFUSE' "$TMP/out.txt" | sed 's/^/        /'
  ((fails++))
fi

print
print "== each defect must be refused =="

# The real v13 action, which genuinely writes.
expect_refused "v13 write-capable action" \
  build/j414s-ans-audit-winpe-v13/runtime/aurora-ans-internal.cmd \
  "Dism /Add-Driver writes the offline image"

# The v12 bug, reintroduced: an emit that redirects to the device path.
sed 's|call :send "%OUT%\\line.txt"|(echo %~1)>"%COM%"|' "$CLEAN" > "$TMP/redirect.cmd"
expect_refused "emit redirects to a device path (the v12 bug)" \
  "$TMP/redirect.cmd" "only nul, a file descriptor, %OUT% or X: are permitted"

# A second, divergent write to the port.
python3 - "$CLEAN" "$TMP/twosend.cmd" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
t = open(src).read()
t = t.replace(':emit\necho %~1', ':emit\necho %~1\ncopy /y "%OUT%\\line.txt" "%COM%" >nul 2>&1')
open(dst, 'w').write(t)
PY
expect_refused "a second, separate write to the port" \
  "$TMP/twosend.cmd" "expected exactly ONE routine to write to %COM%"

# The probe stops going through :send, so probe and emit can diverge again.
python3 - "$CLEAN" "$TMP/noprobe.cmd" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
t = open(src).read()
t = t.replace('(echo AURORA_V14_PROBE %~1)>"%OUT%\\line.txt"\ncall :send "%OUT%\\line.txt"',
              '(echo AURORA_V14_PROBE %~1)>"%OUT%\\line.txt"')
open(dst, 'w').write(t)
PY
expect_refused "probe no longer goes through :send" \
  "$TMP/noprobe.cmd" "does not call :send"

# A write verb sneaking in.
sed 's|^pnputil.exe /scan-devices.*|reg.exe add HKLM\\X /v Y /d 0 /f|' "$CLEAN" > "$TMP/regadd.cmd"
expect_refused "a reg write appears" "$TMP/regadd.cmd" "reg writes a hive"

# A destructive diskpart command inside the script block.
sed 's|^    echo list partition|    echo clean|' "$CLEAN" > "$TMP/dpclean.cmd"
expect_refused "a destructive diskpart command appears" \
  "$TMP/dpclean.cmd" "diskpart write command"

print
print "== write policy: driver-install permits ONLY the driver install =="
python3 "${0:a:h}/make-variant-actions.py" "$CLEAN" "$TMP" >/dev/null || {
  print "FAIL  could not generate driver-install variants"; ((fails++)); }

expect_refused_under "driver install under the default read-only policy" \
  "$TMP/drvinstall.cmd" read-only "set it to driver-install"
expect_accepted_under "driver install under policy=driver-install" \
  "$TMP/drvinstall.cmd" driver-install
expect_refused_under "bcdedit refused EVEN under policy=driver-install" \
  "$TMP/drvinstall-bcd.cmd" driver-install "the BCD path is frozen"

print
if [[ $fails -eq 0 ]]; then
  print "all builder refusal cases behaved correctly"
else
  print "$fails case(s) did not behave correctly"
fi
exit $(( fails ? 1 : 0 ))
