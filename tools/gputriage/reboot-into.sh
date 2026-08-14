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
  AURORA_GUEST_TIMEOUT=60 "$HERE/guest-ps.sh" '
    $d = Get-PnpDevice -InstanceId "ACPI\NTAS0024\0" -ErrorAction SilentlyContinue
    if ($d -and $d.Problem -eq "CM_PROB_NONE") {
      try { Disable-PnpDevice -InstanceId "ACPI\NTAS0024\0" -Confirm:$false -ErrorAction Stop; "    gpu devnode disabled" }
      catch { "    disable failed: " + $_.Exception.Message }
    } else { "    gpu devnode not live ({0})" -f $d.Problem }' 2>/dev/null || true

  echo "==> asking the guest to shut down"
  timeout 30 ssh -o ConnectTimeout=10 -o BatchMode=yes "$GUEST" 'shutdown.exe /s /t 0 /f' 2>/dev/null || true

  for i in $(seq 1 12); do
    if ! timeout 5 ssh -o ConnectTimeout=4 -o BatchMode=yes "$GUEST" 'exit' 2>/dev/null; then
      echo "    down after ~$((i*5))s"; down=1; break
    fi
    sleep 5
  done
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
for i in $(seq 1 90); do
  if timeout 8 ssh -o ConnectTimeout=5 -o BatchMode=yes "$GUEST" 'exit' 2>/dev/null; then
    echo "    ssh up after ~$((i*10))s"
    "$HERE/guest-ps.sh" '"    booted: {0}" -f (Get-CimInstance Win32_OperatingSystem).LastBootUpTime'
    exit 0
  fi
  sleep 10
done
echo "    ssh did not return; the guest may still be RUNNING -- check passively before any reset" >&2
exit 1
