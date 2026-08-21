#!/usr/bin/env bash
# Dump m1n1's per-CPU timer-reflection diagnostics from the LIVE hypervisor.
#
# WHY: a CLOCK_WATCHDOG_TIMEOUT (0x101) names the stalled CPU in bugcheck
# param4 but says nothing about why its clock stopped. The reflector's own
# counters do: per CPU and per source (0=CNTP, 1=CNTV) they record when EL2
# observed the timer FIQ, when the guest read the AIC EVENT, and when the guest
# rearmed its timer. A CPU whose last EVENT is newer than its last rearm
# consumed a tick and never completed it -- the dead (pending, !unread) state
# in which the physical source stays masked forever. selfheal_repost_count
# says whether hv_update_fiq()'s self-heal rescued it.
#
# EL2 state survives a guest bugcheck, so run this BEFORE `abg hv reboot`.
#
# Usage: hv-timer-diag.sh [--cpus N]
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
cpus=10
[ "${1:-}" = "--cpus" ] && cpus="$2"

elf=$(ls -t "$REPO"/build/m1n1-unified/*/*/artifacts/m1n1.elf 2>/dev/null | head -1)
[ -n "$elf" ] || { echo "no m1n1.elf under build/m1n1-unified" >&2; exit 2; }
off=$(nm "$elf" | awk '$3=="native_aic_timer_diag"{print "0x"$1}')
[ -n "$off" ] || { echo "native_aic_timer_diag not in $elf" >&2; exit 2; }
echo "elf     : $elf"
echo "symbol  : native_aic_timer_diag @ +$off"

abg hv eval "[[hv.p.read64(hv.u.base + $off + c*256 + i*8) for i in range(32)] for c in range($cpus)]" \
  | python3 "$HERE/hv-timer-diag-decode.py"
