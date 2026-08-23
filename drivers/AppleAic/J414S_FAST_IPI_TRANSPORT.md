# J414s Fast-IPI transport

Status: measured and host-modelled. No new HAL, m1n1, or Mu artifact was
deployed for this result.

## Hardware contract

J414s exposes ten present CPUs with these Windows logical-index/MPIDR pairs:

```text
0:  0x00000    1:  0x00001    2:  0x00002    3:  0x00003
4:  0x10100    5:  0x10101    6:  0x10102
8:  0x10200    9:  0x10201   10:  0x10202
```

Apple AIC2 Fast IPI is the only target-specific hardware primitive measured
on this machine:

- same Aff1 cluster: write `SYS_IMP_APL_IPI_RR_LOCAL_EL1` with target Aff0;
- different Aff1 cluster: write `SYS_IMP_APL_IPI_RR_GLOBAL_EL1` with
  `target Aff0 | (target Aff1 << 16)`;
- acknowledge/commit the target latch with `SYS_IMP_APL_IPI_SR_EL1` bit 0.

The AIC2 `IRQ_CFG` target nibble is not part of this transport. The live
target-code/SW_SET experiment delivered target zero to CPU0 regardless of
writer CPU and delivered no tested target 1–15, so it must not be used as a
per-CPU doorbell selector.

The complete ten-by-ten source/target matrix is checked by
`tests/test_aic2.c`. It verifies both the local and global request forms,
including an explicit global request within one cluster.

## Windows/m1n1 ownership

The HAL owns two separate lifetimes. It writes the Apple RR register for the
target. m1n1 traps that write, publishes the target tag before issuing the
physical Fast IPI, acknowledges the target FIQ, and turns a guest-tagged
arrival into the native-AIC synthetic type-4 EVENT. After publishing the exact
EVENT token in the per-CPU Windows active set, the HAL writes `IPI_SR_EL1` to
retire the m1n1 wake before it returns the Windows line. The token remains
active until the matching Windows controller EOI.

This ordering matches the native Asahi irqchip: it acknowledges the physical
Fast-IPI latch before processing the software IPI mux. Holding the m1n1 wake
until Windows EOI instead serializes every later class behind the active class.
That can block the reschedule IPI needed to let the active handler finish and
exhaust Windows' 300 ms IPI-watchdog budget.

Therefore this is hardware-backed per-CPU wake/transport, but it is not yet a
zero-EL2 Windows interrupt path: `HCR_EL2.FMO` remains set because raw Fast-IPI
FIQ delivery to Windows has not been proven safe. The synthetic EVENT/HCR.VI
bridge must remain until a separate raw-FIQ audit and clean hardware trace
prove otherwise.

## J414s live evidence

The read-only sample used the exact running internal-storage artifacts already
validated at login:

```text
m1n1 image: d9149af3a258c22ae0d926d398400cf5d44b889b7d8c1c250e6dc7b4bad92d1c
Mu image:   ab7aed0b0938aff81c7b9ca74b96b90ea41fee07aaba6fe467613e5edb234981
```

The resident m1n1 ELF places `pcpu` at image offset `0xf9300`, with stride
`0x800`. The following are two-second deltas of the per-target counters
`guest_ipi_send_count`, `guest_ipi_tag_take_count`,
`guest_ipi_event_emit_count`, and `guest_ipi_commit_count`:

| CPU | MPIDR | sends | FIQ tags | EVENT emits | transport commits |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | `0x00000` | 33703 | 33691 | 33679 | 33680 |
| 1 | `0x00001` | 32934 | 32925 | 32909 | 32909 |
| 2 | `0x00002` | 18685 | 18682 | 18673 | 18673 |
| 3 | `0x00003` | 21474 | 21470 | 21467 | 21467 |
| 4 | `0x10100` | 1260 | 1231 | 1013 | 1013 |
| 5 | `0x10101` | 11 | 11 | 11 | 11 |
| 6 | `0x10102` | 8 | 8 | 8 | 8 |
| 8 | `0x10200` | 7 | 7 | 7 | 7 |
| 9 | `0x10201` | 3 | 3 | 3 | 3 |
| 10 | `0x10202` | 11 | 11 | 11 | 11 |

CPU7 is not present on this ten-core topology. Every present CPU has a
nonzero target-specific hardware-send count and corresponding target-side
FIQ/EVENT/EOI activity. Small counter differences are expected at the sample
boundary and represent in-flight/retried transactions. The transport wake and
the Windows active token remain separate state; only the latter survives to
controller EOI.

## Decision

Use Apple Fast IPI as the proven per-CPU transport for Windows Fast IPI and
AIC2 forwarding. Do not migrate either path to the invalidated AIC2 private
SW_SET target-field map. Do not migrate timer reflection to that map: retain
timer-write rearm and the current timer bridge while its own delivery and
affinity contract is audited. Do not remove the synthetic EVENT/HCR.VI bridge
until raw FIQ handling is separately proven.
