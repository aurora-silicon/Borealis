#!/usr/bin/env bash
# Shut the guest down and cold boot a named profile, then wait for ssh.
#
# Two things bite every time and are handled here:
#  - The previous boot leaves a resident launcher holding m1n1. `abg boot run`
#    then refuses with "intentionally suspended by an active launcher". Clear it
#    AFTER the guest is down, never while it is running.
#  - A stale ssh answer from the OLD session looks like a successful boot, so we
#    only start polling once the guest has actually gone away.
#
# Usage: reboot-into.sh <profile> [extra abg boot run args...]
#        reboot-into.sh internal-storage-gpu-noacpi --no-gpu-initdata
#        reboot-into.sh internal-storage --gpu-initdata
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
GUEST="${AURORA_GUEST:-j414s}"
profile="${1:?usage: reboot-into.sh <profile> [args...]}"; shift

# With AppleAgxWddm loaded, Windows regularly wedges mid-shutdown: shutdown.exe
# returns 1115 "a system shutdown is in progress", /a will not clear it, and the
# box stays fully alive with every service running. The GPU devnode never enters
# stop. Disabling it first lets the transaction complete; if it still will not
# go, only an m1n1-level reset will.
# With AppleAgxWddm loaded Windows regularly wedges mid-shutdown: shutdown.exe
# returns 1115 "a system shutdown is in progress", /a will not clear it, and the
# guest stays fully alive with every service running. Give the graceful path a
# short, bounded window and then stop pretending -- the m1n1-level reset is what
# actually ends these sessions, and waiting longer only burns cycles.
down=0
if timeout 10 ssh -o ConnectTimeout=5 -o BatchMode=yes "$GUEST" 'exit' 2>/dev/null; then
  echo "==> releasing the GPU devnode so shutdown can complete"
  gpu_was_live=0
  disable_out=$(AURORA_GUEST_TIMEOUT=60 "$HERE/guest-ps.sh" '
    $d = Get-PnpDevice -InstanceId "ACPI\NTAS0024\0" -ErrorAction SilentlyContinue
    if ($d -and $d.Problem -eq "CM_PROB_NONE") {
      try { Disable-PnpDevice -InstanceId "ACPI\NTAS0024\0" -Confirm:$false -ErrorAction Stop; "    gpu devnode disabled" }
      catch { "    disable failed: " + $_.Exception.Message }
    } else { "    gpu devnode not live ({0})" -f $d.Problem }

    # Disable-PnpDevice does two things: it stops the device (which is the only
    # reason we are here -- shutdown wedges otherwise) and it PERSISTS the stop
    # as ConfigFlags=1 (CONFIGFLAG_DISABLED). We want the first and not the
    # second, or every boot this script performs comes up with the GPU disabled
    # and every "GPU on" test is really a post-hoc hot-enable that proves
    # nothing (LogonUI/DWM already composed on Basic Display by then).
    #
    # So clear the persisted flag while leaving the live device stopped, and
    # Flush() it: we end these sessions with an m1n1-level reset, and Windows
    # never writes the hive on a hard reset, so a lazy write would be lost.
    try {
      $k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(
             "SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0024\0", $true)
      if ($k) {
        $k.SetValue("ConfigFlags", 0, [Microsoft.Win32.RegistryValueKind]::DWord)
        $k.Flush(); $k.Close()
        "    persisted enable for next boot (ConfigFlags=0, flushed)"
      }
    } catch { "    ConfigFlags clear failed: " + $_.Exception.Message }' 2>/dev/null || true)
  printf '%s\n' "$disable_out"
  case "$disable_out" in *"gpu devnode disabled"*) gpu_was_live=1 ;; esac

  # Skip the graceful path entirely when we know it will wedge.
  #
  # With AppleAgxWddm loaded, shutdown.exe returns 1115 and the guest stays
  # fully alive -- every single time. Waiting 12x5s to rediscover that burned
  # ~60s of PURE WASTE on every iteration, before the boot even started, which
  # is the bulk of the "why is it taking so long" delay. If the GPU devnode was
  # live when we disabled it above, go straight to the m1n1-level reset that
  # actually ends these sessions.
  #
  # AURORA_FORCE_GRACEFUL=1 restores the old behaviour if a future build ever
  # shuts down cleanly and we want to prefer it.
  if [ "${gpu_was_live:-0}" = 1 ] && [ "${AURORA_FORCE_GRACEFUL:-0}" != 1 ]; then
    echo "    GPU was live -- skipping the graceful shutdown it always wedges"
  else
    echo "==> asking the guest to shut down"
    timeout 30 ssh -o ConnectTimeout=10 -o BatchMode=yes "$GUEST" 'shutdown.exe /s /t 0 /f' 2>/dev/null || true

    # 6x3s: a guest that is going to go down cleanly does so quickly; anything
    # slower is the wedge, and the reset below is faster than waiting for it.
    for i in $(seq 1 6); do
      if ! timeout 5 ssh -o ConnectTimeout=4 -o BatchMode=yes "$GUEST" 'exit' 2>/dev/null; then
        echo "    down after ~$((i*3))s"; down=1; break
      fi
      sleep 3
    done
  fi
else
  echo "==> guest already unreachable"
  down=1
fi

if [ "$down" = 0 ]; then
  echo "==> shutdown wedged; forcing the m1n1-level reset"
  # This ends with RpcError "connection closed" -- that IS the reboot dropping
  # the hv connection, not a failure.
  ( cd "$REPO/.." && timeout 120 abg hv reboot >/dev/null 2>&1 ) || true
  sleep 5
fi

echo "==> clearing any resident launcher"
for pid in $(pgrep -f 'proxyclient/tools/run_guest.py' || true); do kill "$pid" 2>/dev/null || true; done
sleep 3
for pid in $(pgrep -f 'proxyclient/tools/run_guest.py' || true); do kill -9 "$pid" 2>/dev/null || true; done

echo "==> re-enabling the GPU devnode for the next boot"
if timeout 10 ssh -o ConnectTimeout=5 -o BatchMode=yes "$GUEST" 'exit' 2>/dev/null; then
  AURORA_GUEST_TIMEOUT=90 "$HERE/guest-ps.sh" '
    $d = Get-PnpDevice -InstanceId "ACPI\NTAS0024\0" -ErrorAction SilentlyContinue
    if ($d -and $d.Problem -eq "CM_PROB_DISABLED") {
      try { Enable-PnpDevice -InstanceId "ACPI\NTAS0024\0" -Confirm:$false -ErrorAction Stop; "    gpu devnode re-enabled" }
      catch { "    enable failed: " + $_.Exception.Message }
    } else { "    gpu devnode not disabled" }' 2>/dev/null || true
fi

# ROTATE the guest logs so the coming boot gets a CLEAN epoch of its own.
#
# The deploy already clears these, but we boot several times per deploy, and the
# guest-side logs do NOT reset per boot: DXVK truncates <proc>_d3d11.log per
# PROCESS start, and honeykrisp-va.log / triton.log only append. Without this a
# single file mixes boots, and stale lines answer confidently and wrongly --
# measured 2026-08-15, when 52 "BOOTSTRAP COLLISION" entries from a previous
# build were read as current and sent an agent chasing a bug that no longer
# existed.
#
# ROTATE, do not delete: the previous boot stays available as .prev for
# comparison, so this can never destroy evidence that has not been read yet.
# The volume flush is mandatory -- we end sessions with an m1n1-level reset, so
# unflushed NTFS metadata is discarded and the rotation silently does nothing
# (measured: files "cleared" at 14:26 were still present after a 14:42 boot).
if timeout 10 ssh -o ConnectTimeout=5 -o BatchMode=yes "$GUEST" 'exit' 2>/dev/null; then
  echo "==> rotating guest logs for a clean boot epoch"
  AURORA_GUEST_TIMEOUT=120 "$HERE/guest-ps.sh" '
    $ErrorActionPreference = "Stop"
    $paths = @("C:\dxvklogs\*.log",
               "C:\aurora\logs\triton.log",
               "C:\aurora\logs\triton-abort.log",
               "C:\aurora\logs\agx_d3dkmt_fail.log",
               "C:\aurora\logs\agx-pack-assert.log",
               "C:\aurora\logs\autoprobe.txt",
               "C:\ProgramData\AuroraSilicon\honeykrisp-va.log",
               "C:\ProgramData\AuroraSilicon\honeykrisp-gpuva-guard.log",
               "C:\ProgramData\AuroraSilicon\kif-probe.log")
    $n = 0
    foreach ($p in $paths) {
      Get-Item $p -EA SilentlyContinue | ForEach-Object {
        Move-Item $_.FullName ($_.FullName + ".prev") -Force
        $n++
      }
    }
    $epochPath = "C:\aurora\logs\gpu-log-epoch.txt"
    if (Test-Path -LiteralPath $epochPath) {
      Move-Item $epochPath ($epochPath + ".prev") -Force
    }
    $epoch = [guid]::NewGuid().ToString("D")
    @("kind=boot", ("utc=" + [DateTime]::UtcNow.ToString("o")), ("epoch=" + $epoch)) |
      Set-Content -LiteralPath $epochPath -Encoding Ascii
    Write-VolumeCache -DriveLetter C
    "    rotated $n log file(s) to .prev; epoch=$epoch (volume flushed)"' 2>/dev/null
fi

echo "==> booting profile: $profile $*"
# Never swallow this: when the boot refuses (a resident launcher still owns
# m1n1, artifacts fail validation, the daemon is stale) the only evidence is on
# stdout, and a silent failure leaves the ssh wait below spinning forever
# against a guest that was never booted.
boot_log="${TMPDIR:-/tmp}/abg-boot-$$.log"
run_boot() {
  ( cd "$REPO/.." && timeout 900 abg boot run --profile "$profile" "$@" ) >"$boot_log" 2>&1 || true
  ! grep -q '"error"' "$boot_log"
}

if ! run_boot "$@"; then
  # Killing the launcher is not always enough: other processes can still own
  # the resident m1n1 proxy, and abg names them in the refusal as
  # owners=[pid,...]. Clear exactly those and try once more.
  owners=$(grep -oE 'owners=\[[0-9, ]*\]' "$boot_log" | head -1 | tr -cd '0-9,' | tr ',' ' ')
  if [ -n "$owners" ]; then
    echo "    clearing m1n1 proxy owners: $owners"
    for pid in $owners; do kill -9 "$pid" 2>/dev/null || true; done
    sleep 3
    run_boot "$@" || { echo "    boot run FAILED:" >&2; tail -20 "$boot_log" >&2; exit 2; }
  else
    echo "    boot run FAILED:" >&2
    tail -20 "$boot_log" >&2
    exit 2
  fi
fi

echo "==> waiting for ssh"
# Poll FAST. This used to sleep 10s between attempts with an 8s ssh timeout, so
# the guest could be serving ssh for ~18s before we noticed -- on a loop that
# boots dozens of times a day that is pure dead time, and it made the tooling
# feel wedged when it was not. A refused connection returns immediately; only a
# black-hole (booting) connection costs the timeout, so a 2s ConnectTimeout plus
# a 1s gap costs nothing extra and detects within ~1s of the guest coming up.
start=$SECONDS
for i in $(seq 1 400); do
  if timeout 4 ssh -o ConnectTimeout=2 -o BatchMode=yes "$GUEST" 'exit' 2>/dev/null; then
    echo "    ssh up after ~$((SECONDS-start))s"
    # NOT Get-CimInstance: WMI is broken on this guest ("Invalid namespace"),
    # so the old call added latency and returned nothing. The kernel's own
    # boot record is both reliable and what the health check scopes by.
    AURORA_GUEST_TIMEOUT=30 "$HERE/guest-ps.sh" '
      $b=(Get-WinEvent -FilterHashtable @{LogName="System";Id=12;ProviderName="Microsoft-Windows-Kernel-General"} -MaxEvents 1 -EA SilentlyContinue).TimeCreated
      if($b){ "    booted: {0:HH:mm:ss}" -f $b } else { "    booted: (no kernel boot event yet)" }' 2>/dev/null || true
    exit 0
  fi
  sleep 1
done
echo "    ssh did not return; the guest may still be RUNNING -- check passively before any reset" >&2
exit 1
