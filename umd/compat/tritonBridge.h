/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Internal publisher side of the Aurora GPU in-process bridge.  The exported
 * consumer ABI is in aurora_gpu_bridge.h; this header is UMD-internal.
 *
 * Lifetime, leak-free by construction:
 *   tritonBridgeBeginHandoff(pD)  before the nested DXVK create: reserves a
 *                                 process entry and sets the current-thread
 *                                 handoff. A sole reservation is visible to a
 *                                 nested Vulkan factory worker.
 *   tritonBridgeCommit(pD)        on the guaranteed-S_OK path: marks that
 *                                 entry long-lived and clears thread-local
 *                                 handoff state.
 *   tritonBridgeUnpublish(pD)     DestroyDevice, and every failure return
 *                                 after BeginHandoff: clears the handoff if
 *                                 ours and removes either a reservation or a
 *                                 committed registry entry.
 */

#ifndef TRITON_BRIDGE_H
#define TRITON_BRIDGE_H

struct TRITON_DEVICE;

struct triton_bridge_resource_scope {
    struct TRITON_DEVICE *owner;
    void *hRTResource;
    unsigned int allocation_flags_set;
    unsigned int allocation_flags_clear;
    unsigned long long allocation_reserved;
    unsigned int allocation_info_flags;
    unsigned int vidpn_source_id;
    unsigned int secondary_enabled;
    unsigned int secondary_flags_set;
    unsigned int secondary_flags_clear;
    unsigned int secondary_info_flags;
    unsigned int secondary_vidpn_source_id;
    unsigned int status;
    unsigned int hKMResource;
    unsigned int hAllocation;
    unsigned int secondary_hAllocation;
    unsigned long long allocation_size;
    int consumer_expected;
    int claimed;
    int completed;
};

#ifdef __cplusplus
extern "C" {
#endif

void tritonBridgeBeginHandoff(struct TRITON_DEVICE *pD);
void tritonBridgeCommit(struct TRITON_DEVICE *pD);
void tritonBridgeUnpublish(struct TRITON_DEVICE *pD);
int tritonBridgeRuntimeDeviceRequested(void);

/* Returns 1 with a live scope, 0 only for the explicit non-bridge A/B mode,
 * and -1 when bridge mode was requested but no safe scope can be published. */
int tritonBridgeBeginResource(
    struct triton_bridge_resource_scope *scope,
    struct TRITON_DEVICE *pD, void *hRTResource,
    unsigned int allocation_flags_set,
    unsigned int allocation_flags_clear,
    unsigned long long allocation_reserved,
    unsigned int allocation_info_flags,
    unsigned int vidpn_source_id,
    unsigned int secondary_enabled,
    unsigned int secondary_flags_set,
    unsigned int secondary_flags_clear,
    unsigned int secondary_info_flags,
    unsigned int secondary_vidpn_source_id);
int tritonBridgeEndResource(
    struct triton_bridge_resource_scope *scope,
    unsigned int *hKMResource, unsigned int *hAllocation,
    unsigned int *secondary_hAllocation,
    unsigned long long *allocation_size);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_BRIDGE_H */
