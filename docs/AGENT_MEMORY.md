## 2026-08-20 - Trust only contract-matched GPU telemetry

Trigger: A stale `agxw-memory-probe` repeatedly received the 48-byte adapter identity and its remaining buffer was misread as zero or nonzero counters. Diagnostics level 0 also legitimately hides most counters.
Rule: Rebuild the probe from the same `agxw_contract.h` as the deployed driver. Reject any version/size mismatch and never interpret counters after a 48-byte identity response. Treat diagnostics-gated zeroes as unavailable, not observed zeroes.
Verification: `tools/gputriage/agx-probe.sh` must print a full record whose version and byte size equal the deployed build's contract before any counter is cited.

## 2026-08-20 - Capture the active DCP scanout, not the boot framebuffer

Trigger: `win_capture_framebuffer` used the inherited Mu/m1n1 framebuffer base `0x103df798000`, producing an unchanged black image while the panel visibly showed desktop content.
Rule: After DCP takeover, obtain the live `SCANOUT_BASE` from the matching GPU probe. Linear capture is valid only when `contiguous=1`; otherwise capture page-by-page or refuse.
Verification: Correlate the capture with live `SCANOUT_FULL` data and a visible on-screen change. Never use the hardcoded inherited framebuffer to judge Windows desktop output.

## 2026-08-20 - Preserve interrupt-stall evidence before recovery

Trigger: Intermittent boots reached SSH/TCP and then left all CPUs idle; rebooting destroyed the EL2/HAL state needed to distinguish a lost IPI wake from timer or deferred-IRQ faults.
Rule: When the guest becomes unresponsive with all CPUs idle and no bugcheck, run `tools/gputriage/diag-interrupt-stall.sh` before any reboot. A retry of the same binary is evidence about determinism, not proof of a GPU regression.
Verification: The captured report must include all-CPU HV state plus the deployed m1n1 timer/IPI/doorbell fields; only then recover the target.

## 2026-08-20 - Do not wait for Wi-Fi keys before CONNECT_COMPLETE

Trigger: A proposed Wi-Fi experiment deferred `CONNECT_COMPLETE` until `WDI_SET_ADD_CIPHER_KEYS`, creating a circular wait because the host security flow and EAPOL exchange start after association/connect completion and the key property is serialized with the connect task.
Rule: Preserve the successful-association order: `ASSOCIATION_RESULT`, NetAdapter media transition, `LINK_STATE_CHANGE`, M3/M4 connect completion, then pre-authorization EAPOL and key installation. Keep `PortAuthorized=FALSE` until keys are installed.
Verification: Live traces must show `PORT_UP`, `CONNECT_COMPLETE` success, EAPOL crossing NDIS, then `WDI_SET_ADD_CIPHER_KEYS`; never make keys a prerequisite for M4.

## 2026-08-20 - Commit and push live-tested Wi-Fi fixes

Trigger: The user explicitly replaced the old "do not commit until fully working" rule.
Rule: Commit each concrete Wi-Fi fix after its live result is known and push it, staging only files in the Wi-Fi workstream and preserving unrelated dirty-tree changes.
Verification: Before each commit, review the staged diff and live evidence; after committing, push the current branch and report the commit hash.
