/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * KIF probe: measures whether the D3D runtime's kernel callback table
 * (D3DDDI_DEVICECALLBACKS) can serve as Honeykrisp's kernel interface on the
 * RUNTIME's device -- the port that would collapse the two-D3DKMT-device
 * split (see the gap analysis accompanying this change).
 *
 * Two invocation points, both file-gated and both once-per-process:
 *
 *   tritonKifMaybeProbeEarly()    from tritonCreateDevice, BEFORE the DXVK /
 *                                 Honeykrisp stack initializes, so the
 *                                 process GPU-VA space is still unreserved
 *                                 and the pinned-reservation semantics can be
 *                                 measured.  Runs ONLY when the gate file
 *                                 names this process image: creating kernel
 *                                 objects during CreateDevice is known to
 *                                 make some runtimes reject the adapter
 *                                 (tritonDDI.c), so DWM must never take this
 *                                 path.
 *
 *   tritonKifMaybeProbeStandard() from tritonPresentEnsureKernelContext, a
 *                                 point proven safe for kernel-object
 *                                 creation on hardware.  By then Honeykrisp
 *                                 holds the process VA lease, so the VA phase
 *                                 will typically report EXPECTED reservation
 *                                 refusals; every other phase measures
 *                                 normally.
 *
 * Gates (no registry, no reboot, writable over ssh):
 *   C:\ProgramData\AuroraSilicon\kif-probe.on        standard probe.  First
 *                                                    line, if non-empty, is a
 *                                                    process-image filter.
 *   C:\ProgramData\AuroraSilicon\kif-probe-early.on  early probe.  First
 *                                                    line MUST name the
 *                                                    process image (empty
 *                                                    matches any -- never
 *                                                    leave it empty with a
 *                                                    live desktop).
 * Results:
 *   C:\ProgramData\AuroraSilicon\kif-probe.log       appended, plus TR_LOG.
 */

#ifndef TRITON_KIF_H
#define TRITON_KIF_H

struct TRITON_DEVICE;

#ifdef __cplusplus
extern "C" {
#endif

void tritonKifMaybeProbeEarly(struct TRITON_DEVICE *pD);
void tritonKifMaybeProbeStandard(struct TRITON_DEVICE *pD);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_KIF_H */
