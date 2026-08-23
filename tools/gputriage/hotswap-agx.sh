#!/usr/bin/env bash
# Copyright (c) 2026 Aurora Silicon

# Swap in a new AppleAgxWddm build WITHOUT a reboot: disable the devnode,
# install + purge, re-enable so PnP rebinds to the new Best Ranked package.
#
# This works because Disable-PnpDevice takes the driver fully out of service, so
# pnputil's /install cannot race a live start (the STATUS_CANCELLED trap that
# makes /restart-device useless), and Enable-PnpDevice then does a clean bind of
# whatever package now ranks best. Verified 2026-08-14: 0.1.310 bound this way.
#
# LIMIT: this only works if the GPU has NOT already started this boot. AGX
# refuses a second start in the same boot -- re-enabling after the driver has
# run once yields CM_PROB_FAILED_POST_START with the service Stopped. So it is
# good for "the devnode was disabled at boot, now bind the new build", and
# useless for "swap the build that is currently running". For that, and for any
# boot-time behaviour (StartDevice ordering, Mu handoff, initdata), cold boot
# with reboot-into.sh.
#
# Usage: hotswap-agx.sh <stage-dir>
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
stage="${1:?usage: hotswap-agx.sh <stage-dir>}"

echo "==> disabling the GPU devnode"
AURORA_GUEST_TIMEOUT=120 "$HERE/guest-ps.sh" '
  try { Disable-PnpDevice -InstanceId "ACPI\NTAS0024\0" -Confirm:$false -ErrorAction Stop } catch {}
  Start-Sleep -Seconds 3
  "    gpu: " + (Get-PnpDevice -InstanceId "ACPI\NTAS0024\0" -ErrorAction SilentlyContinue).Problem'

"$HERE/deploy-agx.sh" "$stage"

echo "==> re-enabling the GPU devnode (PnP rebinds to the new package)"
AURORA_GUEST_TIMEOUT=180 "$HERE/guest-ps.sh" '
  try { Enable-PnpDevice -InstanceId "ACPI\NTAS0024\0" -Confirm:$false -ErrorAction Stop } catch { "    enable: " + $_.Exception.Message }
  Start-Sleep -Seconds 6
  "    gpu: " + (Get-PnpDevice -InstanceId "ACPI\NTAS0024\0" -ErrorAction SilentlyContinue).Problem
  "    drv: {0}" -f (Get-CimInstance Win32_VideoController | Select-Object -First 1).DriverVersion
  $s = Get-Service AppleAgxWddm -ErrorAction SilentlyContinue
  "    svc: {0}" -f $(if($s){$s.Status}else{"absent"})'
