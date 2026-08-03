/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_GPU_INTERFACE_H
#define ASI_APPLE_DISPLAY_GPU_INTERFACE_H

/*
 * AppleDisplay <-> 3D/GPU driver contract (the interface the display side
 * exposes; the render side is a separate driver and is NOT designed here).
 *
 * STATUS: Version 1 exposes the inherited framebuffer. Version 2 is an
 * implemented, separately identified interface for mapping render-owned
 * linear surfaces into both scanout DART streams and synchronously publishing
 * one through DCP. Version 2 deliberately exposes neither a display-complete
 * fence nor VSync: SET_SURFACE command acceptance is not scanout completion.
 * Nothing in
 * this header invents DCP protocol constants: v2 semantics are pinned to
 * the already host-tested codecs in drivers/AppleDcp (iboot ep 0x23 swap
 * interface, AppleDcpIbootCore.h) and to the Asahi-documented DART
 * topology (disp0_dart stream 0, DVA window base 0x100_0000_0000 size
 * 0x10_0000_0000, 42-bit DMA -- Asahi linux t602x-die0.dtsi:580-599 and
 * drivers/gpu/drm/apple/dcp.c:990; cited in docs/j414s-display-driver.md).
 *
 * TRANSPORT: standard WDDM QueryInterface plumbing.  The render KMD sends
 * IRP_MN_QUERY_INTERFACE with the appropriate GUID to the
 * AppleDisplay PDO stack (or receives it via DxgkDdiQueryInterface once
 * both adapters are dxgkrnl-managed).  The returned struct is refcounted
 * through the standard INTERFACE header.
 *
 * WINDOWS-LEVEL MODEL (context for the render side): AppleDisplay is a
 * display-only adapter; the render driver is expected to come up as a
 * render-only adapter.  Windows itself composes the two through
 * cross-adapter resources (the hybrid-graphics path).  This private
 * interface exists for what dxgkrnl does NOT broker on this platform:
 * scanout placement and DART mapping of render-owned pages. A later interface
 * version, under another GUID, is required for interrupt-backed completion.
 */

#include <stdint.h>

/* {B5E8A7C4-3D41-4A08-9C56-7E014414D15F} -- unique to this project. */
/* DEFINE_GUID(GUID_APPLE_DISPLAY_GPU_INTERFACE,
 *     0xb5e8a7c4, 0x3d41, 0x4a08,
 *     0x9c, 0x56, 0x7e, 0x01, 0x44, 0x14, 0xd1, 0x5f); */
#define APPLE_DISPLAY_GPU_INTERFACE_V1_GUID_INITIALIZER                 \
    {0xb5e8a7c4, 0x3d41, 0x4a08,                                      \
     {0x9c, 0x56, 0x7e, 0x01, 0x44, 0x14, 0xd1, 0x5f}}

/* {72F0F898-E20D-495D-8A4F-6A5C9F5B1651} -- v2 surface-switch ABI. */
/* DEFINE_GUID(GUID_APPLE_DISPLAY_GPU_INTERFACE_V2,
 *     0x72f0f898, 0xe20d, 0x495d,
 *     0x8a, 0x4f, 0x6a, 0x5c, 0x9f, 0x5b, 0x16, 0x51); */
#define APPLE_DISPLAY_GPU_INTERFACE_V2_GUID_INITIALIZER                 \
    {0x72f0f898, 0xe20d, 0x495d,                                      \
     {0x8a, 0x4f, 0x6a, 0x5c, 0x9f, 0x5b, 0x16, 0x51}}

#define APPLE_DISPLAY_GPU_INTERFACE_VERSION_1 1u /* implemented: inherited fb */
#define APPLE_DISPLAY_GPU_INTERFACE_VERSION_2 2u /* implemented: new GUID */

/* Pixel formats the scanout path accepts.  Values are LOCAL to this
 * interface (they are not DCP wire values; the display side translates to
 * ASI_DCP_FMT_* from AppleDcpIbootCore.h when it talks to DCP). */
enum apple_display_scanout_format {
    APPLE_DISPLAY_FMT_BGRA8888 = 1, /* the only rung-(a) format (proven live) */
    APPLE_DISPLAY_FMT_X2R10G10B10 = 2, /* w30r; v2, pending DCP validation */
};

/* ---- Capabilities (v1) ---- */

struct apple_display_scanout_caps {
    uint32_t version;      /* highest interface version the display side implements */
    uint32_t width;        /* current scanout width in pixels */
    uint32_t height;       /* current scanout height */
    uint32_t stride;       /* current scanout stride in bytes */
    uint32_t format;       /* enum apple_display_scanout_format */
    /*
     * v1 truth: the scanout surface is FIXED -- one buffer, the inherited
     * framebuffer; no flips, no second buffer, stride == width*4.  A
     * render driver may treat the region below as a cross-adapter
     * scan-out target it can DMA/CPU-write into; tearing is unmitigated
     * (there is no vsync feedback in v1).
     */
    uint64_t scanout_physical;  /* PA of the inherited framebuffer */
    uint64_t scanout_size;      /* stride * height */
    /* Legacy reserved tail. All fields remain zero in v1 responses. V2 has
     * a separate GUID and capability structure; consumers must not infer
     * surface switching from this layout. */
    uint32_t max_layers;
    uint32_t supports_flip;
    uint64_t dva_window_base;
    uint64_t dva_window_size;
};

/* ---- Scanout surface interface (v2) ---- */

typedef void *APPLE_DISPLAY_SCANOUT_HANDLE;

/*
 * v2 allocation contract:
 *
 * 1. The RENDER driver owns surface memory (its segments, its residency).
 *    Scanout surfaces must be linear, stride = width*4 (only proven
 *    stride; other strides need DCP validation on hardware first), base
 *    and size aligned to the Apple DART's 16-KiB page size.
 *    Compressed/tiled scanout (AGX compression) is
 *    explicitly out of contract until someone proves DCP accepts it from a
 *    non-Apple producer.
 * 2. MapScanout receives PHYSICAL BYTE ADDRESSES, one per 16-KiB Apple DART
 *    page. They are not Windows 4-KiB PFNs. The render driver retains every
 *    backing page until UnmapScanout succeeds. The display driver maps the
 *    exact same DVA in DCP-DART stream 5 and DISP0-DART stream 0.
 * 3. PresentScanout synchronously submits DCP SET_SURFACE. A NULL handle
 *    restores the inherited framebuffer. Success means only that DCP accepted
 *    the command; it is not a WDDM fence completion or VSync indication.
 * 4. An active surface cannot be unmapped. Restore the inherited surface
 *    first. Because v2 has no display-complete signal, restore alone also
 *    cannot prove the old surface is retired: UnmapScanout remains busy until
 *    a successful adapter D3 panel-power-off + RTKit quiesce barrier. Failed
 *    DART invalidation retains the handle and page ownership requirement so
 *    the caller can retry safely.
 * 5. MapScanout can return STATUS_DEVICE_BUSY with a non-NULL handle when a
 *    failed map could not be rolled back safely. The surface is not
 *    presentable; retain its pages and call UnmapScanout until it succeeds.
 * 6. Every interface method is synchronous and must be called at
 *    PASSIVE_LEVEL. Methods serialize against display stop/restart; once the
 *    adapter is offline they return STATUS_DEVICE_NOT_READY rather than
 *    exposing a framebuffer mapping during teardown.
 * 7. A private surface must be restored to inherited scanout before a
 *    deliberate reset. Bugcheck-time callbacks cannot issue polling DCP
 *    commands, so AppleDisplay advertises SystemDisplayWrite only while the
 *    inherited surface is already active.
 */

struct apple_display_gpu_interface_v1 {
    /* Standard INTERFACE header fields (Size, Version, Context,
     * InterfaceReference, InterfaceDereference) precede these in the
     * kernel struct; omitted here so the header stays host-parsable. */
    void *context;

    /* v1 */
    int32_t (*query_scanout_caps)(void *context,
                                  struct apple_display_scanout_caps *out_caps);
};

struct apple_display_scanout_caps_v2 {
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t dart_page_size;
    uint32_t supports_surface_switch;
    uint32_t supports_present_completion;
    uint32_t supports_vsync;
    uint32_t requires_quiesce_for_retirement;
    uint64_t dva_window_base;
    uint64_t dva_window_size;
};

/* Host-parsable representation; the kernel structure below additionally has
 * the standard INTERFACE header as its first member. */
struct apple_display_gpu_interface_v2 {
    void *context;
    int32_t (*query_scanout_caps)(
        void *context, struct apple_display_scanout_caps_v2 *out_caps);
    int32_t (*map_scanout)(void *context,
                           const uint64_t *physical_page_addresses,
                           uint32_t page_count, uint32_t width,
                           uint32_t height, uint32_t stride, uint32_t format,
                           APPLE_DISPLAY_SCANOUT_HANDLE *out_handle,
                           uint64_t *out_dva);
    int32_t (*present_scanout)(void *context,
                               APPLE_DISPLAY_SCANOUT_HANDLE handle);
    int32_t (*unmap_scanout)(void *context,
                             APPLE_DISPLAY_SCANOUT_HANDLE handle);
};

#ifdef _KERNEL_MODE
/* Actual v1 kernel interface returned by DxgkDdiQueryInterface.  INTERFACE
 * must be first for IRP_MN_QUERY_INTERFACE compatibility.  V2 methods are
 * intentionally absent: extending this structure under the same GUID would
 * violate the Windows interface versioning rules. */
typedef NTSTATUS (*PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS)(
    PVOID Context, struct apple_display_scanout_caps *OutCaps);

typedef struct _APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1 {
    INTERFACE InterfaceHeader;
    PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS QueryScanoutCaps;
} APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1,
  *PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1;

typedef NTSTATUS (*PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS_V2)(
    PVOID Context, struct apple_display_scanout_caps_v2 *OutCaps);
typedef NTSTATUS (*PAPPLE_DISPLAY_MAP_SCANOUT)(
    PVOID Context, const uint64_t *PhysicalPageAddresses,
    uint32_t PageCount, uint32_t Width, uint32_t Height,
    uint32_t Stride, uint32_t Format,
    APPLE_DISPLAY_SCANOUT_HANDLE *OutHandle, uint64_t *OutDva);
typedef NTSTATUS (*PAPPLE_DISPLAY_PRESENT_SCANOUT)(
    PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle);
typedef NTSTATUS (*PAPPLE_DISPLAY_UNMAP_SCANOUT)(
    PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle);

typedef struct _APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2 {
    INTERFACE InterfaceHeader;
    PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS_V2 QueryScanoutCaps;
    PAPPLE_DISPLAY_MAP_SCANOUT MapScanout;
    PAPPLE_DISPLAY_PRESENT_SCANOUT PresentScanout;
    PAPPLE_DISPLAY_UNMAP_SCANOUT UnmapScanout;
} APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2,
  *PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2;
#endif

#endif
