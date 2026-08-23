/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_KMD_EXTMEM_H
#define NTASI_KMD_EXTMEM_H

/*
 * Win32 external memory / external semaphore sharing, host-testable pure
 * state machine. Track 2 item N2d (drivers/AppleAgxGpu/README.md:482-485,
 * "New seam: kmd-extmem-core -- Win32 shared-handle/external-memory object
 * lifecycle contract (create/import/close, NT vs KMT semantics, refcounting),
 * pure C, host-tested; then hk KHR_external_memory_win32/_semaphore_win32 on
 * top.").
 *
 * WHY THIS EXISTS. On Linux, honeykrisp exports/imports GPU buffers and
 * timeline syncobjs as DMA-BUF/sync-file file descriptors
 * (KHR_external_memory_fd / KHR_external_semaphore_fd, both advertised at
 * hk_physical_device.c:70-73 in the mesa-agx-failclosed-g15-g17 worktree,
 * VERIFIED). Windows has no fds. This module designs and pins, as a pure
 * state machine, the KMD-level contract the Windows honeykrisp port will
 * need once it grows KHR_external_memory_win32 / KHR_external_semaphore_win32
 * (currently absent entirely -- drivers/AppleAgxGpu/README.md:304, "real
 * gap -- titles needing shared surfaces break").
 *
 * SCOPE (VERIFIED against real callers, not guessed -- see the task's own
 * "do not model handle types nothing asks for" rule). This project vendors
 * DXVK and vkd3d-proton as build trees (not copied into this repo, same
 * "build products, not sources" convention as gpu/dxvk-port/BUILD-STATUS.md
 * and gpu/vkd3d-port/BUILD-STATUS.md); grepping both trees for every
 * VkExternal{Memory,Semaphore}HandleTypeFlagBits literal actually written to
 * a Vulkan struct field (not just declared in a vendored header) gives:
 *
 *   MEMORY handle types requested:
 *     VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT (0x2)
 *       - DXVK D3D11: D3D11_RESOURCE_MISC_SHARED_NTHANDLE set
 *         (dxvk/src/d3d11/d3d11_texture.cpp:64-66)
 *       - DXVK format-sharing capability query
 *         (dxvk/src/d3d11/d3d11_features.cpp:295,312; d3d11_device.cpp:2470
 *         uses the KMT variant for its own probe, see below)
 *       - vkd3d-proton D3D12 CreateHeap/CreateCommittedResource with
 *         D3D12_HEAP_FLAG_SHARED (vkd3d-proton/libs/vkd3d/resource.c:749,
 *         4416,4425 -- export is ALWAYS requested as OPAQUE_WIN32_BIT, never
 *         the KMT bit, even when the resulting handle is later reinterpreted
 *         as KMT for D3D9/D3D11 interop, see d3dkmt.c below)
 *       - vkd3d-proton ID3D12Device::CreateSharedHandle /
 *         d3d12_resource_open_export_kmt (vkd3d-proton/libs/vkd3d/device.c:
 *         7628, d3dkmt.c:116)
 *     VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT (0x4)
 *       - DXVK D3D11: D3D11_RESOURCE_MISC_SHARED without _NTHANDLE (the
 *         legacy/default D3D11 shared-surface path) (d3d11_texture.cpp:66)
 *       - DXVK D3D9: ALWAYS KMT -- D3D9 has no NT-handle-shaped shared
 *         surface concept at all (d3d9_common_texture.cpp:410)
 *       - DXVK format-sharing capability query (d3d11_features.cpp:294;
 *         d3d11_device.cpp:2470)
 *       - vkd3d-proton resource IMPORT path: the handle's own bit pattern
 *         picks KMT vs NT at import time (resource.c:4413-4416, `(UINT_PTR)
 *         shared_handle & 0xc0000000`; d3dkmt.c:222,`device_open_resource_
 *         descriptor` uses the same 0xc0000000 test; command.c/device.c's
 *         `handle_is_kmt_style()` at device.c:7716-7719 uses a tighter test,
 *         `((ULONG_PTR)handle & 0x40000000) && ((ULONG_PTR)handle - 2) % 4
 *         == 0` -- both are real-source bit-pattern heuristics for telling
 *         an NT HANDLE value from a D3DKMT global-share handle value when
 *         the caller (e.g. IDXGIResource::GetSharedHandle vs
 *         IDXGIResource1::CreateSharedHandle) didn't say which; the EXACT
 *         meaning of the bit pattern beyond "this is how vkd3d-proton tells
 *         them apart" is UNKNOWN to this seam and NOT modeled -- see the
 *         README's "cannot be settled" list)
 *     NEVER requested by either tree (VERIFIED by exhaustive grep of every
 *     .c/.h under both build trees' src/libs -- zero matches):
 *       VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT
 *       VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP_BIT
 *       VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT
 *     These three are real Vulkan enumerants (Vulkan-Headers vulkan_core.h,
 *     see NTASI_KMD_EXTMEM_VKBIT_* below) but neither DXVK nor vkd3d-proton
 *     ever puts one in a VkExportMemoryAllocateInfo::handleTypes or
 *     VkImportMemoryWin32HandleInfoKHR::handleType field -- both trees
 *     always request the OPAQUE_WIN32{,_KMT} pair and, for D3D12 resources/
 *     heaps, separately re-derive a D3DKMT-level "resource" via the D3DKMT
 *     escape API (d3dkmt.c) rather than asking Vulkan for a D3D12-typed
 *     handle. Per the task's instruction, these three are NOT modeled here.
 *
 *   SEMAPHORE handle types requested:
 *     VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT (0x2) and
 *     VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT (0x4)
 *       - DXVK's DxvkFence (D3D9/D3D11 shared-fence path), which picks
 *         between them by inspecting the raw HANDLE value the SAME way
 *         resource import does (dxvk/src/dxvk/dxvk_fence.cpp:204,
 *         `m_info.sharedType == ...OPAQUE_WIN32_KMT_BIT`). DXVK never
 *         requests D3D12_FENCE_BIT -- it implements D3D8/9/10/11 only, no
 *         D3D12 (gpu/dxvk-port/BUILD-STATUS.md's own DLL list has no
 *         d3d12.dll).
 *     VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT (0x8)
 *       - vkd3d-proton's ID3D12Fence sharing, EXCLUSIVELY -- every one of
 *         its 4 call sites uses this literal and NONE uses OPAQUE_WIN32_BIT
 *         for a semaphore: vkd3d_create_timeline_semaphore (command.c:626,
 *         644, shared per-queue timeline), CreateSharedHandle for
 *         ID3D12Fence (device.c:7699), OpenSharedHandle importing an
 *         ID3D12Fence (device.c:7856), and the D3DKMT-escape bridge for
 *         D3D9/D3D11 interop (d3dkmt.c:67, d3d12_shared_fence_open_export_
 *         kmt). vkd3d-proton's own comment-free code additionally converts
 *         the resulting NT handle to a legacy D3DKMT sync object via
 *         D3DKMTOpenSyncObjectFromNtHandle (d3dkmt.c:73) purely for D3D9/11
 *         interop -- that is an OS-level re-open of an NT handle's payload,
 *         NOT a second distinct Vulkan export, and is out of this seam's
 *         scope (see "cannot be settled" in the README).
 *     Neither tree requests any other VkExternalSemaphoreHandleTypeFlagBits
 *     Windows literal.
 *
 *   HARD vs OPTIONAL. Neither tree treats ANY of these as a hard requirement
 *   at device-creation time: every VkGetPhysicalDeviceExternal{Memory,
 *   Semaphore}Properties query result is checked for EXPORTABLE_BIT/
 *   IMPORTABLE_BIT before use and a failed vkGetMemoryWin32HandleKHR /
 *   vkGetSemaphoreWin32HandleKHR / vkImportMemoryWin32HandleInfoKHR /
 *   vkImportSemaphoreWin32HandleInfoKHR is logged and the specific shared-
 *   resource-creation call fails (E_NOTIMPL / DXGI_ERROR_INVALID_CALL /
 *   Logger::warn), not the whole device (vkd3d-proton/libs/vkd3d/command.c:
 *   634-640 `if (!(...EXPORTABLE_BIT) || !(...IMPORTABLE_BIT) || ...)
 *   return E_NOTIMPL`; dxvk/src/dxvk/dxvk_fence.cpp:31-34, same pattern with
 *   Logger::warn instead of a hard error since DXVK's DxvkFence constructor
 *   has no error return). This mirrors this project's own prior finding
 *   that vkd3d-proton does NOT hard-require EXT_conditional_rendering
 *   (drivers/AppleAgxGpu/README.md:350) -- external memory/semaphore
 *   sharing is real, load-bearing functionality for shared-surface titles,
 *   but its ABSENCE fails a specific CreateSharedHandle/OpenSharedHandle
 *   call, not device creation or non-sharing rendering.
 *
 * NT vs KMT ASYMMETRY (VERIFIED, Vulkan 1.4.357 spec,
 * KhronosGroup/Vulkan-Docs @ d184375dcc5da2b06ca375a8d7d1f9d21ca64a76,
 * fetched 2026-07-23 -- not vendored in this repo, chapters/capabilities.adoc
 * and chapters/memory.adoc):
 *
 *   OPAQUE_WIN32_BIT ("NT handle"): "must be compatible with the functions
 *   DuplicateHandle, CloseHandle, CompareObjectHandles, GetHandleInformation,
 *   and SetHandleInformation. It owns a reference to the underlying memory
 *   resource[/synchronization primitive] represented by its Vulkan [memory/
 *   semaphore] object." (capabilities.adoc:581-588 memory, :1593-1600
 *   semaphore) D3D12_FENCE_BIT is likewise an NT handle that "owns a
 *   reference" (capabilities.adoc:1609-1614).
 *
 *   OPAQUE_WIN32_KMT_BIT ("global share handle"/KMT handle): "It is not
 *   compatible with any native APIs. It does not own a reference to the
 *   underlying memory resource[/synchronization primitive] ... and will
 *   therefore become invalid when all Vulkan [memory/semaphore] objects
 *   associated with it are destroyed." (capabilities.adoc:589-595 memory,
 *   :1601-1608 semaphore) I.e. KMT is NOT reference-counted by itself --
 *   it is kept alive only by whichever local Vulkan objects (the original
 *   exporter's, or any importer's) still exist, and "not compatible with
 *   any native APIs" specifically excludes CloseHandle: a real KMT value is
 *   not a valid CloseHandle argument at all.
 *
 *   Ownership on GET/IMPORT (memory.adoc:2314-2328,2395-2406, semaphore
 *   analog is the same rule applied via synchronization.adoc's reference-
 *   transference text below): "For handle types defined as NT handles, the
 *   handles returned by vkGetMemoryWin32HandleKHR are owned by the
 *   application and hold a reference to their payload. To avoid leaking
 *   resources, the application must release ownership of them using the
 *   CloseHandle system call when they are no longer needed." / "Importing
 *   memory object payloads from Windows handles does not transfer ownership
 *   of the handle to the Vulkan implementation. For handle types defined as
 *   NT handles, the application must release handle ownership using the
 *   CloseHandle system call when the handle is no longer needed. For handle
 *   types defined as NT handles, the imported memory object holds a
 *   reference to its payload." / "Non-NT handle import operations do not
 *   add a reference to their associated payload. If the original object
 *   owning the payload is destroyed, all resources and handles sharing that
 *   payload will become invalid." "Applications can import the same payload
 *   into multiple instances of Vulkan ... and multiple times into a given
 *   Vulkan instance. In all cases, each import operation must create a
 *   distinct VkDeviceMemory object."
 *
 *   "get called at most once per NT handle" (VUID-VkMemoryGetWin32HandleInfoKHR
 *   -handleType-00663 / VUID-VkSemaphoreGetWin32HandleInfoKHR-handleType-01127,
 *   both VERIFIED from validusage.json vendored at
 *   $TOOLCHAINS/src/dxvk/include/vulkan/registry/validusage.json,
 *   same DXVK build-tree pin as above): "If handleType is defined as an NT
 *   handle, vkGet{Memory,Semaphore}Win32HandleKHR must be called no more
 *   than once for each valid unique combination of {memory,semaphore} and
 *   handleType". No such restriction exists for the KMT bit -- the spec is
 *   silent, and this seam's OWN DESIGN choice (see ntasi_kmd_extmem_export()
 *   below) is that repeat KMT exports of the same (kind, object_id,
 *   vk_handle_type) are idempotent (return the existing handle value)
 *   rather than erroring, matching the "global share" (one shared
 *   identifier per resource, not per export call) framing of the KMT text
 *   above.
 *
 *   Issue resolution, appendices/VK_KHR_external_memory_win32.adoc "Issue
 *   1" (VERIFIED, same commit): "Do applications need to call CloseHandle()
 *   on the values returned from vkGetMemoryWin32HandleKHR when handleType is
 *   OPAQUE_WIN32_BIT? RESOLVED: Yes. A successful get call transfers
 *   ownership of the handle to the application. Destroying the memory
 *   object will not destroy the handle or the handle's reference to the
 *   underlying memory resource. Unlike file descriptor opaque handles,
 *   win32 opaque handle ownership can not be transferred back to a driver
 *   by an import operation." This is the textual basis for
 *   ntasi_kmd_extmem_notify_object_destroyed() being a documented no-op for
 *   NT-classed payloads: the NT handle (and anything imported through it)
 *   stays valid regardless of what happens to the object it was exported
 *   from.
 *
 *   Reference vs copy transference (synchronization.adoc:4864-4878,
 *   "Importing Semaphore Payloads", VERIFIED): all three Windows semaphore
 *   handle types (OPAQUE_WIN32_BIT, OPAQUE_WIN32_KMT_BIT, D3D12_FENCE_BIT)
 *   are listed with Transference=Reference in the "Handle Types Supported
 *   by VkImportSemaphoreWin32HandleInfoKHR" table (synchronization.adoc:
 *   5060-5068) -- "importing a payload to a semaphore adds the semaphore to
 *   the set of all semaphores sharing that payload ... signaling and
 *   waiting operations performed on any semaphore in the set must behave as
 *   if the set were a single semaphore" (as opposed to copy transference,
 *   used by e.g. OPAQUE_FD_BIT semaphores, where import duplicates the
 *   payload once and makes no further reference to the source). This is why
 *   this seam's import() adds a reference to the SAME payload record rather
 *   than cloning state.
 *
 *   Corroborating real-source evidence for "close the NT handle immediately
 *   after opening your own local reference through it" (used by this
 *   seam's tests as the canonical NT usage idiom): DXVK's own memory-import
 *   path calls CloseHandle(sharedHandle) immediately after a successful
 *   D3DKMTOpenResourceFromNtHandle (dxvk/src/dxvk/dxvk_memory.cpp:391, the
 *   NT-handle branch of DxvkResourceAllocation::initKmtHandles) and its
 *   fence-import path does the same (dxvk_fence.cpp:223) -- proving the
 *   locally-opened D3DKMT object, not the OS HANDLE, is what DXVK relies on
 *   to keep the payload alive going forward.
 *
 * COMPOSITION WITH OTHER SEAMS (loosely coupled, matching kmd-syncobj-core's
 * own precedent of "handle/point types intentionally match the kmd-uapi-core
 * mirror ... " without #including it, kmd_syncobj.h:126-130): `object_id`
 * here is a plain uint32_t and is exactly the GEM BO handle
 * (ntasi_kmd_uapi_gem_create::handle, kmd-uapi-core/kmd_uapi.h:273) for
 * NTASI_KMD_EXTMEM_KIND_MEMORY, or the syncobj handle
 * (ntasi_kmd_syncobj_create()'s out_handle, kmd-syncobj-core/kmd_syncobj.h:
 * 260-262) for NTASI_KMD_EXTMEM_KIND_SEMAPHORE. This module does not own,
 * validate, or reach into either sibling store -- a real KMD (or a future
 * combined integration test) is expected to call
 * ntasi_kmd_extmem_notify_object_destroyed() at the moment it processes a
 * GEM_CLOSE (kmd_uapi.h NTASI_KMD_UAPI_EXT_GEM_CLOSE) or
 * ntasi_kmd_syncobj_destroy() for a handle that has ever been exported here.
 * This seam cannot detect that on its own -- see the README's "cannot be
 * settled" list.
 *
 * Pure C11 (stdbool/stdint/stddef only), no malloc, no threads, no MMIO/WDK,
 * bounded fixed-size tables, deterministic.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Bounded, fixed-size tables -- no dynamic allocation, matching the rest of
 * this project's pure-model seams (kmd-syncobj-core, apple-dart-core,
 * vgic-model). MAX_HANDLES > MAX_PAYLOADS because one NT payload can have
 * many independently-closeable handle rows (DuplicateHandle), while a KMT
 * payload always has exactly one (see ntasi_kmd_extmem_export()). */
#define NTASI_KMD_EXTMEM_MAX_PAYLOADS 64u
#define NTASI_KMD_EXTMEM_MAX_HANDLES  128u
#define NTASI_KMD_EXTMEM_MAX_IMPORTS  64u

_Static_assert(NTASI_KMD_EXTMEM_MAX_HANDLES >= NTASI_KMD_EXTMEM_MAX_PAYLOADS,
               "every payload needs at least one handle row");

/* Structural/argument outcomes, returned by every entry point. */
enum ntasi_kmd_extmem_status {
    NTASI_KMD_EXTMEM_OK = 0,
    NTASI_KMD_EXTMEM_ERR_ARGUMENT = -1,          /* bad enum/NULL/zero */
    NTASI_KMD_EXTMEM_ERR_NOT_FOUND = -2,         /* handle/token unknown, closed, or
                                                   * invalidated (see "invalidation"
                                                   * in ntasi_kmd_extmem_notify_
                                                   * object_destroyed() below) */
    NTASI_KMD_EXTMEM_ERR_NO_SPACE = -3,          /* payload/handle/import table full */
    NTASI_KMD_EXTMEM_ERR_WRONG_KIND = -4,        /* kind or vk_handle_type mismatch
                                                   * on import; or an NT-only op
                                                   * (close/duplicate) attempted on a
                                                   * KMT-classed handle */
    NTASI_KMD_EXTMEM_ERR_ALREADY_EXPORTED = -5,  /* NT: export() called again for a
                                                   * (kind, object_id, vk_handle_type)
                                                   * that already has a live NT export
                                                   * -- VUID-VkMemoryGetWin32HandleInfoKHR
                                                   * -handleType-00663 /
                                                   * VUID-VkSemaphoreGetWin32HandleInfoKHR
                                                   * -handleType-01127 */
};

/* What the underlying object_id names in a sibling seam. */
enum ntasi_kmd_extmem_kind {
    NTASI_KMD_EXTMEM_KIND_MEMORY = 0,    /* object_id == a kmd-uapi-core GEM BO handle */
    NTASI_KMD_EXTMEM_KIND_SEMAPHORE = 1, /* object_id == a kmd-syncobj-core syncobj handle */
};

/* The exact Vulkan external handle type the payload was (or will be)
 * exported/imported as. Deliberately only the three types VERIFIED above as
 * actually requested by DXVK and/or vkd3d-proton -- see the file header's
 * SCOPE discussion for why D3D11_TEXTURE_BIT / D3D12_HEAP_BIT /
 * D3D12_RESOURCE_BIT are NOT modeled. */
enum ntasi_kmd_extmem_vk_handle_type {
    NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32 = 0,     /* NT handle. MEMORY or SEMAPHORE. */
    NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT = 1, /* KMT global share handle. MEMORY or SEMAPHORE. */
    NTASI_KMD_EXTMEM_VK_D3D12_FENCE = 2,      /* NT handle. SEMAPHORE only (no memory
                                                * equivalent exists in the Vulkan spec or
                                                * in vkd3d-proton's own usage). */
};

/* Real VkExternal{Memory,Semaphore}HandleTypeFlagBits numeric values,
 * informative only (this seam's own enum above is a plain 0/1/2
 * discriminant, not a bitmask, since one payload has exactly one handle
 * type at a time). VERIFIED against the vendored Vulkan-Headers in the DXVK
 * build tree, NOT copied into this repo (same "build products, not
 * sources" convention as gpu/dxvk-port/BUILD-STATUS.md):
 * $TOOLCHAINS/src/dxvk/include/vulkan/include/vulkan/vulkan_core.h
 * :5532-5534 (memory), :5609-5611 (semaphore). */
#define NTASI_KMD_EXTMEM_VKBIT_MEMORY_OPAQUE_WIN32        0x00000002u
#define NTASI_KMD_EXTMEM_VKBIT_MEMORY_OPAQUE_WIN32_KMT    0x00000004u
#define NTASI_KMD_EXTMEM_VKBIT_SEMAPHORE_OPAQUE_WIN32     0x00000002u
#define NTASI_KMD_EXTMEM_VKBIT_SEMAPHORE_OPAQUE_WIN32_KMT 0x00000004u
#define NTASI_KMD_EXTMEM_VKBIT_SEMAPHORE_D3D12_FENCE      0x00000008u
_Static_assert(NTASI_KMD_EXTMEM_VKBIT_MEMORY_OPAQUE_WIN32 == 0x2, "vulkan_core.h:5532");
_Static_assert(NTASI_KMD_EXTMEM_VKBIT_MEMORY_OPAQUE_WIN32_KMT == 0x4, "vulkan_core.h:5533");
_Static_assert(NTASI_KMD_EXTMEM_VKBIT_SEMAPHORE_OPAQUE_WIN32 == 0x2, "vulkan_core.h:5609");
_Static_assert(NTASI_KMD_EXTMEM_VKBIT_SEMAPHORE_OPAQUE_WIN32_KMT == 0x4, "vulkan_core.h:5610");
_Static_assert(NTASI_KMD_EXTMEM_VKBIT_SEMAPHORE_D3D12_FENCE == 0x8, "vulkan_core.h:5611");

/* Derived from vk_handle_type -- see ntasi_kmd_extmem_handle_class_of().
 * This is the axis the NT/KMT asymmetry rules key off. */
enum ntasi_kmd_extmem_handle_class {
    NTASI_KMD_EXTMEM_CLASS_NT = 0,
    NTASI_KMD_EXTMEM_CLASS_KMT = 1,
};

/* Pure classifier: OPAQUE_WIN32 and D3D12_FENCE are NT handles (VERIFIED,
 * capabilities.adoc:581,1593,1609 all describe them via the NT-handle
 * function-compatibility list); OPAQUE_WIN32_KMT is the KMT/"global share"
 * class (capabilities.adoc:589,1601). Returns NTASI_KMD_EXTMEM_CLASS_NT for
 * any value outside the enum (fail toward the MORE restrictive class: NT
 * handles support strictly fewer illegal operations here than KMT does,
 * since duplicate()/close() are NT-only and rejecting them for an
 * out-of-range type is the safe default -- callers must still pass a valid
 * enum to every mutating entry point, which independently validate it). */
enum ntasi_kmd_extmem_handle_class
ntasi_kmd_extmem_handle_class_of(enum ntasi_kmd_extmem_vk_handle_type vk_handle_type);

/* --- Internal storage. Part of this header only so the store can be a
 * plain stack/static value with no dynamic allocation (same convention as
 * kmd-syncobj-core); callers use the ntasi_kmd_extmem_* API below, not
 * these fields directly. --- */

/* One shared resource: a memory or semaphore object exported under exactly
 * one (kind, object_id, vk_handle_type) combination. Freed automatically
 * (in_use=false, together with every handle row and import token pointing
 * at it) the moment it becomes unreachable -- see the two liveness rules in
 * kmd_extmem.c's top-of-file comment. */
struct ntasi_kmd_extmem_payload_state {
    bool in_use;
    enum ntasi_kmd_extmem_kind kind;
    uint32_t object_id;
    enum ntasi_kmd_extmem_vk_handle_type vk_handle_type;
    enum ntasi_kmd_extmem_handle_class handle_class; /* cached handle_class_of(vk_handle_type) */
    bool source_alive;       /* KMT only: false after notify_object_destroyed().
                               * Always true and ignored for NT (Issue 1: NT
                               * survives source destruction unconditionally). */
    uint32_t nt_handle_refs; /* NT only: count of open handle rows (the
                               * export's own row + each duplicate()). Always
                               * 0 and ignored for KMT (a KMT handle VALUE
                               * does not itself own a reference). */
    uint32_t import_refs;    /* Both classes: count of open import tokens
                               * (one per successful ntasi_kmd_extmem_import()
                               * not yet released). */
};

/* One opaque, Win32-HANDLE-shaped value, as returned by export()/duplicate()
 * and consumed by import()/close(). */
struct ntasi_kmd_extmem_handle_state {
    bool in_use;
    uint32_t payload_index; /* valid only while in_use */
};

/* One "local reference created by importing a handle" -- models the local
 * VkDeviceMemory/VkSemaphore object a real importer would create, which is
 * what ntasi_kmd_extmem_import_release() below actually releases (NOT the
 * Win32 handle value itself -- reference transference means the input
 * handle is untouched by import(), see the file header comment). */
struct ntasi_kmd_extmem_import_state {
    bool in_use;
    uint32_t payload_index;
};

struct ntasi_kmd_extmem_store {
    struct ntasi_kmd_extmem_payload_state payloads[NTASI_KMD_EXTMEM_MAX_PAYLOADS];
    struct ntasi_kmd_extmem_handle_state handles[NTASI_KMD_EXTMEM_MAX_HANDLES];
    struct ntasi_kmd_extmem_import_state imports[NTASI_KMD_EXTMEM_MAX_IMPORTS];
};

void ntasi_kmd_extmem_store_init(struct ntasi_kmd_extmem_store *store);

/*
 * EXPORT: mint a Win32-shaped handle for a local GEM BO / syncobj object,
 * matching vkGetMemoryWin32HandleKHR / vkGetSemaphoreWin32HandleKHR.
 *
 * kind/object_id identify the sibling-seam object being shared (not
 * validated against kmd-uapi-core/kmd-syncobj-core -- see the file header's
 * COMPOSITION discussion). vk_handle_type must be one of the three modeled
 * types; NTASI_KMD_EXTMEM_VK_D3D12_FENCE is rejected with ERR_ARGUMENT for
 * kind == MEMORY (D3D12_FENCE_BIT has no memory equivalent, VERIFIED --
 * grep of VkExternalMemoryHandleTypeFlagBits finds no D3D12_FENCE entry).
 *
 * NT (OPAQUE_WIN32, D3D12_FENCE): calling this again for a (kind,
 * object_id, vk_handle_type) that already has a LIVE NT export returns
 * ERR_ALREADY_EXPORTED (VUID-VkMemoryGetWin32HandleInfoKHR-handleType-00663
 * / VUID-VkSemaphoreGetWin32HandleInfoKHR-handleType-01127, "must be called
 * no more than once for each valid unique combination"). Once that export
 * is closed (or otherwise dies), exporting the same triple again is legal
 * and mints a brand-new, independent payload/handle.
 *
 * KMT (OPAQUE_WIN32_KMT): idempotent. Calling this again for a (kind,
 * object_id, vk_handle_type) that already has a live KMT payload returns
 * NTASI_KMD_EXTMEM_OK with the SAME existing handle value in *out_handle,
 * rather than erroring or minting a second one -- OUR DESIGN, matching the
 * "global share" framing (one shared identifier per resource) and the
 * absence of a "call at most once" VUID for the KMT bit.
 */
int ntasi_kmd_extmem_export(struct ntasi_kmd_extmem_store *store,
                             enum ntasi_kmd_extmem_kind kind, uint32_t object_id,
                             enum ntasi_kmd_extmem_vk_handle_type vk_handle_type,
                             uint32_t *out_handle);

/*
 * IMPORT: given a handle value (from export()/duplicate(), or in a real
 * system from another process/API), validate it names a payload of the
 * requested kind/vk_handle_type and add a reference, matching
 * vkImportMemoryWin32HandleInfoKHR / vkImportSemaphoreWin32HandleInfoKHR's
 * Reference-transference behavior (synchronization.adoc:4864-4878; the
 * memory chapter has no separate transference concept but the "holds a
 * reference to its payload" / "each import operation must create a
 * distinct VkDeviceMemory object" language, memory.adoc:2319-2334, is the
 * same idea).
 *
 * Does NOT close, consume, or otherwise touch `handle` -- the caller still
 * owns it and (for NT) must still separately close() it when done (memory.
 * adoc:2314-2318, "does not transfer ownership of the handle ... the
 * application must release handle ownership using CloseHandle"). The same
 * handle may be imported again any number of times; each call creates an
 * independent *out_import_token that must be released on its own via
 * ntasi_kmd_extmem_import_release().
 *
 * ERR_NOT_FOUND: `handle` is unknown, already closed, or its payload has
 * been invalidated (the KMT case of notify_object_destroyed()) -- models
 * "importing a closed handle".
 * ERR_WRONG_KIND: `handle` exists but names a payload of a different kind
 * (MEMORY vs SEMAPHORE) or a different vk_handle_type than requested --
 * models "importing with the wrong kind" and the spec's "handleType must
 * have been included in ...::handleTypes when [the object]'s current
 * payload was created" VUIDs (VkMemoryGetWin32HandleInfoKHR-handleType-
 * 00662 / VkSemaphoreGetWin32HandleInfoKHR-handleType-01126), simplified
 * (OUR DESIGN) to "the exact type requested at export", since this seam
 * does not model VkSemaphoreCreateInfo::flags/semaphoreType bitmask
 * compatibility -- that lives one layer up, in a future honeykrisp
 * KHR_external_{memory,semaphore}_win32 implementation.
 */
int ntasi_kmd_extmem_import(struct ntasi_kmd_extmem_store *store, uint32_t handle,
                             enum ntasi_kmd_extmem_kind requested_kind,
                             enum ntasi_kmd_extmem_vk_handle_type requested_vk_handle_type,
                             uint32_t *out_object_id, uint32_t *out_import_token);

/* Release one import()-created local reference (models destroying the
 * local VkDeviceMemory/VkSemaphore object an importer created). Safe to
 * call at most once per successful import(); a second call on the same
 * token, or a token that was never issued, is ERR_NOT_FOUND -- the
 * "refcount underflow" abuse case: this function refuses to decrement a
 * reference count it does not have a live token for, rather than
 * underflowing the payload's unsigned import_refs counter. */
int ntasi_kmd_extmem_import_release(struct ntasi_kmd_extmem_store *store,
                                     uint32_t import_token);

/*
 * DUPLICATE, mirrors Win32 DuplicateHandle. NT-classed handles only --
 * OPAQUE_WIN32_BIT/D3D12_FENCE_BIT "must be compatible with ...
 * DuplicateHandle" (capabilities.adoc:584,596/1596). Mints a NEW,
 * independently-closeable handle value referencing the SAME payload;
 * closing one does not affect the other (tested explicitly -- see
 * test_kmd_extmem.c).
 *
 * ERR_WRONG_KIND on a KMT-classed handle: OPAQUE_WIN32_KMT_BIT "is not
 * compatible with any native APIs" (capabilities.adoc:592/1604), which
 * excludes DuplicateHandle just as much as CloseHandle.
 */
int ntasi_kmd_extmem_duplicate(struct ntasi_kmd_extmem_store *store, uint32_t handle,
                                uint32_t *out_new_handle);

/*
 * CLOSE, mirrors Win32 CloseHandle. NT-classed handles only.
 *
 * ERR_WRONG_KIND on a KMT-classed handle ("KMT-close-is-illegal" -- a real
 * D3DKMT global-share handle value is not a valid CloseHandle argument at
 * all, capabilities.adoc:592/1604 "not compatible with any native APIs").
 * The attempt is rejected before any state is touched: a KMT payload/handle
 * is left exactly as before a failed close() (tested explicitly).
 *
 * ERR_NOT_FOUND on an already-closed or unknown handle -- the "double
 * close" abuse case: closing frees the handle row, so a second close() on
 * the same value cannot find an in-use row and is rejected rather than
 * decrementing a reference count that no longer exists.
 */
int ntasi_kmd_extmem_close(struct ntasi_kmd_extmem_store *store, uint32_t handle);

/*
 * Sibling-seam composition hook (OUR DESIGN, loosely coupled -- see the
 * file header's COMPOSITION discussion). Call this when the underlying GEM
 * BO (a kmd-uapi-core GEM_CLOSE) or syncobj
 * (ntasi_kmd_syncobj_destroy()) for `object_id` is destroyed.
 *
 * NT-classed payloads referencing (kind, object_id): documented no-op.
 * "Destroying the memory object will not destroy the handle or the
 * handle's reference to the underlying memory resource"
 * (VK_KHR_external_memory_win32.adoc "Issue 1", VERIFIED) -- an NT export
 * survives its source's destruction unconditionally, kept alive purely by
 * its own nt_handle_refs/import_refs.
 *
 * KMT-classed payloads referencing (kind, object_id): marks the payload's
 * source as dead. If no import references are currently outstanding
 * (import_refs == 0), the payload -- and its one handle row -- is
 * IMMEDIATELY invalidated (freed): a subsequent import()/duplicate()/
 * close() against that handle value returns ERR_NOT_FOUND. If an import
 * reference IS still outstanding, the payload survives until the last
 * ntasi_kmd_extmem_import_release() against it, at which point it is
 * invalidated then instead. This matches "does not own a reference ... will
 * therefore become invalid when all Vulkan memory objects associated with
 * it are destroyed" (capabilities.adoc:589-595/1601-1608): "all ... objects
 * associated with it" means the original source object PLUS every
 * importer's local object, and this seam tracks the former via
 * `source_alive` and the latter via `import_refs`.
 */
void ntasi_kmd_extmem_notify_object_destroyed(struct ntasi_kmd_extmem_store *store,
                                               enum ntasi_kmd_extmem_kind kind,
                                               uint32_t object_id);

/* Read-only introspection for tests/callers. `handle` must be a currently
 * live (in_use) handle row. Every out-parameter is individually optional
 * (pass NULL to skip). *out_refcount is nt_handle_refs + import_refs (the
 * single "refcount" the task's own composition note names) -- callers that
 * need the two counts separately should track their own export()/
 * duplicate()/import()/import_release()/close() call counts, mirroring how
 * a real caller already knows what it did. */
int ntasi_kmd_extmem_get_info(const struct ntasi_kmd_extmem_store *store, uint32_t handle,
                               enum ntasi_kmd_extmem_kind *out_kind, uint32_t *out_object_id,
                               enum ntasi_kmd_extmem_vk_handle_type *out_vk_handle_type,
                               enum ntasi_kmd_extmem_handle_class *out_handle_class,
                               uint32_t *out_refcount);

#endif /* NTASI_KMD_EXTMEM_H */
