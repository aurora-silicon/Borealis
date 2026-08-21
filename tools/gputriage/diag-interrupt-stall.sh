#!/usr/bin/env bash
# Capture the EL2 + guest state that identifies WHY interrupt delivery stopped.
#
# RUN THIS BEFORE REBOOTING A WEDGED GUEST. The signature is: every CPU parked in
# ntoskrnl!HalProcessorIdle, no bugcheck, no 0x101 clock watchdog, and TCP
# connections accepted while no deferred work ever runs. EL2 state survives the
# wedge; a reboot destroys the only evidence.
#
# The discriminator, in one capture:
#   timers healthy + an IPI owed with no doorbell  -> LOST IPI WAKE   (candidate 1)
#   v_last_event > v_last_rearm, self-heal quiet    -> DEAD CLOCK      (candidate 2)
#   rearm_deferred == 1 on stalled cores            -> DEFERRED-IRQ GUARD (candidate 3)
#   HCR.FMO clear anywhere                          -> FIQ passthrough fired (should be impossible)
#
# Offsets are re-resolved from the DEPLOYED m1n1.elf every run -- never hardcoded,
# because a different m1n1 build shifts every symbol.
#
# Usage: diag-interrupt-stall.sh [cpu-count]   (default 11)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
NCPU="${1:-11}"
stamp=$(date +%Y%m%d-%H%M%S)
out="$REPO/build/gputriage/irqstall-$stamp"
mkdir -p "$out"

elf="${AURORA_M1N1_ELF:-}"
if [ -z "$elf" ]; then
  elf=$(find "$REPO/build/m1n1-unified" "$REPO/../m1n1/build" \
          -type f -name m1n1.elf -print 2>/dev/null | \
        xargs ls -t 2>/dev/null | head -1 || true)
fi
[ -n "$elf" ] || { echo "no m1n1.elf found -- cannot resolve offsets" >&2; exit 2; }
[ -f "$elf" ] || { echo "m1n1.elf does not exist: $elf" >&2; exit 2; }
echo "m1n1.elf : $elf" >&2

sym() { nm "$elf" 2>/dev/null | awk -v s="$2" '$3==s {print "0x"$1; exit}'; }
PC=$(sym x pcpu); TD=$(sym x native_aic_timer_diag); RD=$(sym x native_irq_rearm_deferred)
WE=$(sym x windows_aic_enabled); NA=$(sym x native_aic_active)
for n in PC TD RD WE; do
  eval "v=\$$n"; [ -n "$v" ] || { echo "could not resolve symbol for $n" >&2; exit 3; }
done
echo "pcpu=$PC timer_diag=$TD rearm_deferred=$RD windows_aic_enabled=$WE native_aic_active=${NA:-?}" | tee "$out/symbols.txt" >&2

echo "--- step 0: cpu states ---" >&2
(cd "$REPO" && timeout 120 abg hv state) >"$out/hv-state.txt" 2>&1 || true
idle_count=$(grep -cE 'HalProcessorIdle' "$out/hv-state.txt" || true)
echo "cpus idle: $idle_count" >&2

# Two captures ~1s apart: anything that does NOT advance between them is stopped,
# and a field that is non-zero-but-frozen names the layer that owes the wake.
capture() {
  (cd "$REPO" && timeout 180 abg hv eval "
import json
B=hv.u.base; PC=B+$PC; TD=B+$TD; RD=B+$RD; WE=B+$WE
rows=[]
for c in range($NCPU):
    b=PC+c*0x800
    rows.append(dict(cpu=c,
      ipi_queued=hv.p.read32(b+0x0), ipi_pending=hv.p.read32(b+0x4),
      v_refl_pending=hv.p.read8(b+0x7d9), v_event_unread=hv.p.read8(b+0x7db),
      doorbell=hv.p.read8(b+0x7dc), carrier=hv.p.read8(b+0x7e1),
      rearm_deferred=hv.p.read8(RD+c),
      v_event=hv.p.read64(TD+c*256+0x88), v_last_event=hv.p.read64(TD+c*256+0x38),
      v_last_rearm=hv.p.read64(TD+c*256+0x48), v_selfheal=hv.p.read64(TD+c*256+0xe8),
      v_late=hv.p.read64(TD+c*256+0x58)))
print(json.dumps(dict(windows_aic_enabled=hv.p.read8(WE), cpus=rows)))
") 2>&1
}
echo "--- step 1: reflector state (capture A) ---" >&2
capture >"$out/capA.json" 2>&1 || true
i=0; until [ $i -ge 1 ]; do i=$((i+1)); sleep 1; done
capture >"$out/capB.json" 2>&1 || true

echo "--- step 2: per-cpu EL2/guest regs ---" >&2
: >"$out/regs.txt"
c=0
while [ $c -lt "$NCPU" ]; do
  (cd "$REPO" && timeout 90 abg hv eval "
hv.cpu($c)
print('cpu=$c hcr=0x%x isr_el1=0x%x ipi_sr=0x%x cntv_ctl=0x%x cntv_cval=0x%x cntvct=0x%x' % (
  hv.u.mrs((3,4,1,1,0)), hv.u.mrs((3,0,12,1,0)), hv.u.mrs((3,5,15,1,1)),
  hv.u.mrs((3,4,14,3,1)), hv.u.mrs((3,4,14,3,2)), hv.u.mrs('CNTVCT_EL0')))
") >>"$out/regs.txt" 2>&1 || true
  c=$((c+1))
done

echo "--- step 3: HAL counters ---" >&2
(cd "$REPO" && timeout 120 abg hv call debug win_msi_halext) >"$out/halext.txt" 2>&1 || true

echo >&2
echo "capture written to $out" >&2
echo "READ IN THIS ORDER:" >&2
echo "  1. regs.txt   -- HCR.FMO (0x8) must be SET on every cpu; if clear, FIQ passthrough fired" >&2
echo "  2. capA/capB  -- windows_aic_enabled must be 1" >&2
echo "  3. LOST IPI   -- timers healthy (v_last_rearm >= v_last_event, v_selfheal quiet, v_late small)" >&2
echo "                   AND (ipi_pending & 0x3) != 0 with doorbell == 0   [DELIVERABLE=1 INFLIGHT=2]" >&2
echo "                   or regs ipi_sr&1 == 1 while hcr&0x80 == 0" >&2
echo "  4. DEAD CLOCK -- v_last_event > v_last_rearm and v_selfheal NOT advancing A->B" >&2
echo "  5. GUARD      -- rearm_deferred == 1 on the stalled cpus" >&2
echo "  Anything identical between capA and capB is fully stopped." >&2
