#!/usr/bin/env bash
# Copyright (c) 2026 Aurora Silicon

# One-shot "the screen is black again" triage for the AppleAgxWddm display path.
#
# Walks the display bring-up chain in causal order and names the FIRST broken
# link, because every later symptom follows from it:
#
#   devnode started -> DMM committed a VidPn -> source visible ->
#   presents reach the DDI -> presents EXECUTE -> pixels land in the primary ->
#   DCP scans that buffer out
#
# Everything here is read-only. It never reboots, never restarts a devnode and
# never touches DCP state.
#
#   ./gpu-triage.sh              full pass (rebuilds the probe from the tree)
#   ./gpu-triage.sh --fast       skip the probe rebuild and the hv capture
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
fast=0
[ "${1:-}" = "--fast" ] && fast=1

hdr() { printf '\n\033[1m== %s ==\033[0m\n' "$1"; }

hdr "1. guest reachable"
if ! "$HERE/guest-ps.sh" '
  "host    : {0}" -f $env:COMPUTERNAME
  "booted  : {0}"  -f (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
  "now     : {0}"  -f (Get-Date)'; then
  echo "SSH to the guest failed. The guest may still be RUNNING -- a dead"
  echo "launcher or serial link is not a dead target. Verify passively before"
  echo "even thinking about a reset."
  exit 1
fi

hdr "2. display devnode + driver"
"$HERE/guest-ps.sh" '
Get-PnpDevice -Class Display -ErrorAction SilentlyContinue |
  ForEach-Object { "{0,-24} {1,-22} {2}" -f $_.Problem,$_.InstanceId,$_.FriendlyName }
""
Get-CimInstance Win32_VideoController | ForEach-Object {
  "active  : {0}" -f $_.Name
  "driver  : {0}" -f $_.DriverVersion
  "mode    : {0}x{1}" -f $_.CurrentHorizontalResolution,$_.CurrentVerticalResolution
}
""
foreach ($n in @("dwm","winlogon","LogonUI","explorer")) {
  $p = Get-Process -Name $n -ErrorAction SilentlyContinue
  if ($p) { $p | ForEach-Object { "proc    : {0} pid={1} sess={2} cpu={3:N1}s" -f $_.ProcessName,$_.Id,$_.SessionId,$_.CPU } }
  else { "proc    : $n NOT RUNNING" }
}'

hdr "3. AppleDisplay runtime telemetry (DMM -> commit -> visibility -> present)"
rt=$("$HERE/pull-telemetry.sh" runtime 2>/dev/null || true)
if printf '%s' "$rt" | grep -q -- '--- verdicts'; then
  printf '%s\n' "$rt" | sed -n '/--- verdicts/,$p'
else
  echo "(no usable runtime record -- driver never published one, or the record"
  echo " version does not match the tree; do not read numbers from it)"
fi

hdr "4. AGX paging/CDD diagnostics (why presents do or do not execute)"
probe_args=(--paging-diagnostics)
if [ "$fast" = 1 ]; then set -- --no-build "${probe_args[@]}"; else set -- "${probe_args[@]}"; fi
"$HERE/agx-probe.sh" "$@" 2>&1 |
  grep -E "^(record|STALE|  ->)|^(CDD_PRESENT|CDD_ADMISSION|CDD_EXECUTE|CDD_SRC_RESOLVE|CDD_FALLBACK_FAIL|CDD_PATCH|CDD_VA|DISPLAY_SCANOUT|DISPLAY_FLIP|DISPLAY_COMPAT_COPY|SET_ROOT|SUBMIT |COMPLETION_NOTIFY|PAGING_FALLBACK)" || true

if [ "$fast" = 0 ]; then
  hdr "5. live scanout buffer (ground truth)"
  "$HERE/fb-capture.sh" || echo "(hv capture unavailable)"
fi

hdr "6. crash check"
"$HERE/guest-ps.sh" '
$d = Get-ChildItem "C:\Windows\Minidump\*.dmp" -ErrorAction SilentlyContinue |
     Sort-Object LastWriteTime -Descending | Select-Object -First 3
if ($d) { $d | ForEach-Object { "dump    : {0}  {1}" -f $_.LastWriteTime,$_.Name } }
else { "dump    : no minidumps" }
# Only events from THIS boot. Older bugchecks are history, not evidence.
$boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
$b = Get-WinEvent -FilterHashtable @{LogName="System";Id=41,1001,4101;StartTime=$boot} -MaxEvents 10 -ErrorAction SilentlyContinue
if ($b) { $b | ForEach-Object { "event   : {0} id={1} {2}" -f $_.TimeCreated,$_.Id,($_.Message -split "`n")[0] } }
else { "event   : no bugcheck/TDR events since boot ($boot)" }
$new = Get-ChildItem "C:\Windows\Minidump\*.dmp" -ErrorAction SilentlyContinue |
       Where-Object { $_.LastWriteTime -gt $boot }
"newdump : {0} minidump(s) from this boot" -f @($new).Count'
echo
