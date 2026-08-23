/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleIsp -- the AVStream (KS) capture minidriver for the J414s FaceTime
 * camera.  DriverEntry, the KSDEVICE dispatch, the filter and pin descriptors,
 * the published formats, and the capture/streaming command sequence.
 *
 * Reimplemented from the GPL-2.0 Linux driver drivers/media/platform/apple/isp/
 * (isp-cam.c isp_ch_configure_capture(), isp-v4l2.c) at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  Command ordering and argument
 * values are firmware facts; the code is this project's own.  See LICENSES.md.
 */

#include "AppleIsp.h"

/* ------------------------------------------------------------------- GUIDs */

/*
 * NV12, as a KS media subtype.  The SDK's ksmedia.h does not define it, so it
 * is spelled out here in the standard FOURCC form: the four character codes in
 * Data1, then the fixed {0000-0010-8000-00AA00389B71} tail that every
 * FOURCC-derived DirectShow subtype carries.  'N''V''1''2' little-endian is
 * 0x3231564E.
 */
#define STATIC_NTASI_ISP_MEDIASUBTYPE_NV12                                         \
    0x3231564EL, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71

/* The private telemetry property set declared in AppleIsp.h.  No EXTERN_C on
 * the definition: in C that macro is a bare `extern`, and `extern ... = {...}`
 * is a definition with a redundant storage class.  A file-scope `const` in C
 * already has external linkage, so the header's declaration still matches. */
const GUID NTASI_ISP_PROPSETID_Telemetry = {
    0x0D5B2F21, 0x9E31, 0x4F7A,
    {0x9C, 0x2E, 0x4B, 0x1F, 0x1C, 0x9A, 0x5D, 0x80}
};

#ifndef MAKEFOURCC
#define MAKEFOURCC(a, b, c, d)                                                     \
    ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | ((DWORD)(BYTE)(c) << 16) |       \
     ((DWORD)(BYTE)(d) << 24))
#endif

/* ------------------------------------------------------- published formats */

/*
 * The five landscape modes, and only those.
 *
 * Asahi shipped all ten presets and then spent nine months on application bugs
 * caused by portrait entries being picked as "the biggest mode"
 * (AsahiLinux/linux#384).  There is no upside to publishing a 1080x1920 webcam
 * on a laptop lid, so entries 1/3/5/7/9 are simply not offered.
 *
 * biWidth carries the STRIDE, not the visible width, which is the Windows
 * convention for planar formats; rcSource/rcTarget carry the visible rect.
 * On these five modes the stride happens to equal the width -- 1920, 1280 and
 * 640 are all already multiples of 64 -- and that coincidence is exactly why
 * the values below are cross-checked against ntasi_isp_nv12_geometry() at
 * device-add time instead of being trusted.  The moment anyone adds a mode
 * whose width is not 64-aligned (every portrait entry: 1080 -> 1088,
 * 1440 -> 1472, 720 -> 768, 480 -> 512) a hand-written width*bpp would produce
 * the green diagonal tearing the Asahi author documented, and it would produce
 * it only for that one mode.
 */
#define NTASI_ISP_DECLARE_RANGE(w, h, stride)                                      \
    {                                                                              \
        {   /* KSDATARANGE */                                                      \
            sizeof(KS_DATARANGE_VIDEO2), 0, 0, 0,                                  \
            {STATIC_KSDATAFORMAT_TYPE_VIDEO},                                      \
            {STATIC_NTASI_ISP_MEDIASUBTYPE_NV12},                                  \
            {STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO2}                             \
        },                                                                         \
        TRUE,  /* bFixedSizeSamples   */                                           \
        FALSE, /* bTemporalCompression */                                          \
        0,     /* StreamDescriptionFlags */                                        \
        0,     /* MemoryAllocationFlags  */                                        \
        {                                                                          \
            {STATIC_KSDATAFORMAT_TYPE_VIDEO},                                      \
            0,                                                                     \
            {(w), (h)}, {(w), (h)}, {(w), (h)},                                    \
            1, 1, 1, 1,                                                            \
            {(w), (h)}, {(w), (h)},                                                \
            1, 1,                                                                  \
            0, 0, 0, 0,                                                            \
            NTASI_ISP_FRAME_INTERVAL_100NS,                                        \
            (LONGLONG)NTASI_ISP_FRAME_INTERVAL_100NS *                             \
                (NTASI_ISP_FRAME_RATE_FPS_MAX / NTASI_ISP_FRAME_RATE_FPS_MIN),     \
            (LONG)((stride) * (h) * 3 / 2 * 8 * NTASI_ISP_FRAME_RATE_FPS_MIN),     \
            (LONG)((stride) * (h) * 3 / 2 * 8 * NTASI_ISP_FRAME_RATE_FPS_MAX)      \
        },                                                                         \
        {   /* KS_VIDEOINFOHEADER2 -- the default format */                        \
            {0, 0, (w), (h)},                                                      \
            {0, 0, (w), (h)},                                                      \
            (DWORD)((stride) * (h) * 3 / 2 * 8 * NTASI_ISP_FRAME_RATE_FPS_MAX),    \
            0,                                                                     \
            NTASI_ISP_FRAME_INTERVAL_100NS,                                        \
            0, /* dwInterlaceFlags: progressive */                                 \
            0, /* dwCopyProtectFlags */                                            \
            (w), (h),                                                              \
            {0},                                                                   \
            0,                                                                     \
            {                                                                      \
                sizeof(KS_BITMAPINFOHEADER),                                       \
                (stride), /* biWidth carries the stride */                         \
                (h),                                                               \
                1,        /* biPlanes: always 1 for FOURCC formats */              \
                12,       /* biBitCount: NV12 is 12 bits per pixel  */             \
                MAKEFOURCC('N', 'V', '1', '2'),                                    \
                (DWORD)((stride) * (h) * 3 / 2),                                   \
                0, 0, 0, 0                                                         \
            }                                                                      \
        }                                                                          \
    }

/* Modes 0, 2, 4, 6, 8 of ntasi_isp_j414s_modes, in table order. */
static const KS_DATARANGE_VIDEO2 g_FormatNv12_1920x1080 =
    NTASI_ISP_DECLARE_RANGE(1920, 1080, 1920);
static const KS_DATARANGE_VIDEO2 g_FormatNv12_1920x1440 =
    NTASI_ISP_DECLARE_RANGE(1920, 1440, 1920);
static const KS_DATARANGE_VIDEO2 g_FormatNv12_1280x720 =
    NTASI_ISP_DECLARE_RANGE(1280, 720, 1280);
static const KS_DATARANGE_VIDEO2 g_FormatNv12_1280x960 =
    NTASI_ISP_DECLARE_RANGE(1280, 960, 1280);
static const KS_DATARANGE_VIDEO2 g_FormatNv12_640x480 =
    NTASI_ISP_DECLARE_RANGE(640, 480, 640);

static const PKSDATARANGE g_CapturePinRanges[] = {
    (PKSDATARANGE)&g_FormatNv12_1920x1080,
    (PKSDATARANGE)&g_FormatNv12_1920x1440,
    (PKSDATARANGE)&g_FormatNv12_1280x720,
    (PKSDATARANGE)&g_FormatNv12_1280x960,
    (PKSDATARANGE)&g_FormatNv12_640x480,
};

/*
 * The published ranges, paired with the mode-table index they came from, so the
 * cross-check below can be a loop rather than five hand-written comparisons.
 */
static const UCHAR g_PublishedModeIndex[NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT] = {
    0u, 2u, 4u, 6u, 8u,
};

/*
 * Confirm the static tables above still describe the host-tested mode table.
 * Called once per device-add.  This is the seam where a copy-paste slip in the
 * descriptors -- the single most likely bug in a file full of macro-expanded
 * struct literals -- turns into a refusal to start instead of into a corrupted
 * image on somebody's video call.
 */
static NTSTATUS AppleIspValidatePublishedFormats(VOID)
{
    ULONG i;

    if (RTL_NUMBER_OF(g_CapturePinRanges) !=
        NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT)
        return STATUS_INTERNAL_ERROR;
    if (ntasi_isp_landscape_mode_count() != NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT)
        return STATUS_INTERNAL_ERROR;

    for (i = 0; i < NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT; i++) {
        const KS_DATARANGE_VIDEO2 *range =
            (const KS_DATARANGE_VIDEO2 *)g_CapturePinRanges[i];
        const KS_VIDEOINFOHEADER2 *vih = &range->VideoInfoHeader;
        ULONG modeIndex = g_PublishedModeIndex[i];
        const struct ntasi_isp_mode *mode;
        struct ntasi_isp_frame_geometry geometry;

        if (modeIndex >= NTASI_ISP_J414S_MODE_COUNT)
            return STATUS_INTERNAL_ERROR;
        if (ntasi_isp_j414s_landscape_modes[i] != modeIndex)
            return STATUS_INTERNAL_ERROR;

        mode = &ntasi_isp_j414s_modes[modeIndex];
        if (!mode->landscape)
            return STATUS_INTERNAL_ERROR;

        if (!ntasi_isp_mode_geometry(modeIndex, &geometry))
            return STATUS_INTERNAL_ERROR;

        /* Visible rect is the mode's output size. */
        if (vih->rcTarget.right != (LONG)mode->output_width ||
            vih->rcTarget.bottom != (LONG)mode->output_height)
            return STATUS_INTERNAL_ERROR;

        /* biWidth is the 64-byte-aligned stride, computed, never assumed. */
        if (vih->bmiHeader.biWidth != (LONG)geometry.stride[0])
            return STATUS_INTERNAL_ERROR;
        if (vih->bmiHeader.biHeight != (LONG)mode->output_height)
            return STATUS_INTERNAL_ERROR;
        if (vih->bmiHeader.biSizeImage != geometry.total_size)
            return STATUS_INTERNAL_ERROR;

        /* And every one of them must be config index 0. */
        if (ntasi_isp_mode_config_index(modeIndex) != 0u)
            return STATUS_INTERNAL_ERROR;
    }

    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------- mode selection */

/*
 * Map a negotiated KS format back to a mode-table index.  Matching on the
 * visible rect rather than on biWidth: two different modes could in principle
 * share a stride, and the visible size is what the application asked for.
 */
static BOOLEAN AppleIspModeFromFormat(_In_ const KSDATAFORMAT *Format,
                                      _Out_ PULONG ModeIndex)
{
    const KS_DATAFORMAT_VIDEOINFOHEADER2 *video;
    ULONG i;

    *ModeIndex = 0;

    if (Format == NULL ||
        Format->FormatSize < sizeof(KS_DATAFORMAT_VIDEOINFOHEADER2))
        return FALSE;

    video = (const KS_DATAFORMAT_VIDEOINFOHEADER2 *)Format;

    for (i = 0; i < NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT; i++) {
        ULONG modeIndex = g_PublishedModeIndex[i];
        const struct ntasi_isp_mode *mode = &ntasi_isp_j414s_modes[modeIndex];

        if (video->VideoInfoHeader2.bmiHeader.biWidth ==
                (LONG)ntasi_isp_stride(mode->output_width, 1u) &&
            video->VideoInfoHeader2.rcTarget.right ==
                (LONG)mode->output_width &&
            video->VideoInfoHeader2.rcTarget.bottom ==
                (LONG)mode->output_height) {
            *ModeIndex = modeIndex;
            return TRUE;
        }
    }

    return FALSE;
}

/* ---------------------------------------------------- capture configuration */

/*
 * isp_ch_configure_capture(), reproduced in order.  The ordering IS the
 * contract -- the reference sends these as a fixed sequence and the firmware
 * validates state transitions between them, so a reordering fails at some
 * later command with an error that names the wrong thing.
 */
static NTSTATUS AppleIspConfigureCapture(_Inout_ PNTASI_ISP_DEVICE Device,
                                         _In_ ULONG ModeIndex)
{
    const struct ntasi_isp_mode *mode = &ntasi_isp_j414s_modes[ModeIndex];
    struct ntasi_isp_frame_geometry geometry;
    /* uint32_t, not ULONG: on this target ULONG is `unsigned long` and the core
     * takes `unsigned int`, and the two are distinct types even at equal width. */
    uint32_t strides[NTASI_ISP_OUTPUT_STRIDE_SLOTS];
    PUCHAR block = Device->CommandBlock;
    size_t space = (size_t)Device->Layout.cmd_space;
    size_t length;
    NTSTATUS status;

#define NTASI_ISP_SEND(expr, outsize)                                              \
    do {                                                                           \
        length = (expr);                                                           \
        if (length == 0u)                                                          \
            return STATUS_INVALID_PARAMETER;                                        \
        status = AppleIspCommandSend(Device, (ULONG)length, (outsize));             \
        if (!NT_SUCCESS(status))                                                    \
            return status;                                                          \
    } while (0)

    if (!ntasi_isp_mode_geometry(ModeIndex, &geometry))
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(strides, sizeof(strides));
    strides[0] = geometry.stride[0];
    strides[1] = geometry.stride[1];

    /*
     * THE PIN.  Config index 0, always, on every mode.  Every other preset on
     * this machine enables MLVNR, which runs on the Apple Neural Engine; there
     * is no ANE driver on Linux and none here, and the ISP firmware crashes
     * mid-stream with no host-side diagnostic if it is asked for one.  The
     * encoder itself refuses a non-zero preset -- there is no override
     * parameter -- so this cannot be loosened by accident from here.
     */
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_camera_config_select(
                       block, space, 0u, ntasi_isp_mode_config_index(ModeIndex)),
                   0u);
    AppleIspAdvancePhase(Device, NtasiIspPhaseConfigSelected);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_sbs_enable(block, space, 0u, 0u), 0u);

    /* Crop from the 1920x1920 square down to the mode's source rectangle. */
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_crop_set(
                       block, space, NTASI_ISP_T6020_SCL1, 0u, mode->crop_x,
                       mode->crop_y, (ULONG)mode->crop_x + mode->crop_width,
                       (ULONG)mode->crop_y + mode->crop_height),
                   0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_output_config_set(
                       block, space, NTASI_ISP_T6020_SCL1, 0u,
                       mode->output_width, mode->output_height, strides,
                       NTASI_ISP_COLORSPACE_REC709,
                       NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE),
                   0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_preview_stream_set(block, space, 0u, 1u), 0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_cnr_start(block, space, 0u), 0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_mbnr_enable(block, space, 0u, 0u,
                                                NTASI_ISP_MBNR_MODE_ENABLE, 1u),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_temporal_filter_start(block, space, 0u,
                                                                0u),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_motion_history_start(block, space, 0u),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_temporal_filter_enable(block, space, 0u),
                   0u);

    /* T6020 sets .lpdp -- the DisplayPort receiver needs its tuning command. */
#if NTASI_ISP_T6020_LPDP
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_lpdp_hs_receiver_tuning_set(
                       block, space, 0u, NTASI_ISP_LPDP_TUNING_UNK1,
                       NTASI_ISP_LPDP_TUNING_UNK2),
                   0u);
#endif

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_sif_pixel_format_set(block, space, 0u), 0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_ae_stability_set(block, space, 0u,
                                                     NTASI_ISP_AE_STABILITY),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_ae_stability_to_stable_set(
                       block, space, 0u, NTASI_ISP_AE_STABILITY_TO_STABLE),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_ae_metering_mode_set(
                       block, space, 0u, NTASI_ISP_AE_METERING_MODE),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_ae_fd_scene_metering_config_set(
                       block, space, 0u),
                   0u);

    /*
     * Frame rate is fixed point in 1/256 fps units and is expressed as the
     * denominator: 7680/256 = 30 and 3840/256 = 15.  The reference refuses
     * frame-rate SETs from userspace outright ("No use. Plus floats.") and so
     * do we -- the published KS ranges advertise exactly this pair.
     */
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_ae_frame_rate_max_set(
                       block, space, 0u, NTASI_ISP_FRAME_RATE_DEN_MAX),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_ae_frame_rate_min_set(
                       block, space, 0u, NTASI_ISP_FRAME_RATE_DEN_MIN),
                   0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_flicker_sensor_set(block, space, 0u), 0u);

    /*
     * Buffer pools.  The firmware TIMES OUT rather than erroring if more
     * buffers are submitted than the pool it was told about, so these two
     * counts and NTASI_ISP_FRAME_BUFFERS are one number in three places.
     */
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_buffer_pool_config_set(
                       block, space, 0u, NTASI_ISP_POOL_TYPE_META,
                       (USHORT)NTASI_ISP_FRAME_BUFFERS, NTASI_ISP_META_SIZE),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_buffer_pool_config_set(
                       block, space, 0u,
                       NTASI_ISP_T6020_SCL1 ? NTASI_ISP_POOL_TYPE_RENDERED_SCL1
                                            : NTASI_ISP_POOL_TYPE_RENDERED,
                       (USHORT)NTASI_ISP_FRAME_BUFFERS, 0u),
                   0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_buffer_recycle_mode_set(
                       block, space, 0u,
                       NTASI_ISP_BUFFER_RECYCLE_MODE_EMPTY_ONLY),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_buffer_recycle_start(block, space, 0u), 0u);

#undef NTASI_ISP_SEND

    Device->ActiveModeIndex = ModeIndex;
    AppleIspAdvancePhase(Device, NtasiIspPhaseCaptureConfigured);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- firmware identity */

static NTSTATUS AppleIspIdentifySensor(_Inout_ PNTASI_ISP_DEVICE Device)
{
    struct ntasi_isp_ch_info_result info;
    struct ntasi_isp_config_get_result config;
    PUCHAR block = Device->CommandBlock;
    size_t space = (size_t)Device->Layout.cmd_space;
    size_t length;
    NTSTATUS status;

    /* Hand the firmware the addresses it needs before asking it anything. */
    length = ntasi_isp_cmd_set_isp_pmu_base(block, space, NTASI_ISP_PMU_BASE);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, 0u);
    if (!NT_SUCCESS(status))
        return status;

    length = ntasi_isp_cmd_set_dsid_clr_req_base(block, space,
                                                 NTASI_ISP_T6020_DSID_CLR_BASE0,
                                                 NTASI_ISP_T6020_DSID_CLR_RANGE0);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, 0u);
    if (!NT_SUCCESS(status))
        return status;

    length = ntasi_isp_cmd_pmp_ctrl_set(
        block, space, NTASI_ISP_T6020_CLOCK_SCRATCH, NTASI_ISP_T6020_CLOCK_BASE,
        NTASI_ISP_T6020_CLOCK_BIT, NTASI_ISP_T6020_CLOCK_SIZE,
        NTASI_ISP_T6020_BANDWIDTH_SCRATCH, NTASI_ISP_T6020_BANDWIDTH_BASE,
        NTASI_ISP_T6020_BANDWIDTH_BIT, NTASI_ISP_T6020_BANDWIDTH_SIZE);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, 0u);
    if (!NT_SUCCESS(status))
        return status;

    AppleIspAdvancePhase(Device, NtasiIspPhaseCommandChannelLive);

    length = ntasi_isp_cmd_config_get(block, space);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, (ULONG)length);
    if (!NT_SUCCESS(status))
        return status;
    if (ntasi_isp_cmd_config_get_decode(block, space, &config)) {
        Device->Telemetry.TimestampFrequency = config.timestamp_freq;
        NTASI_ISP_INFO("firmware reports %lu channels, timestamp %lu Hz",
                       config.num_channels, config.timestamp_freq);
    }

    length = ntasi_isp_cmd_ch_info_get(block, space, 0u);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, (ULONG)length);
    if (!NT_SUCCESS(status))
        return status;

    if (!ntasi_isp_cmd_ch_info_decode(block, space, &info))
        return STATUS_DEVICE_PROTOCOL_ERROR;

    Device->Telemetry.SensorVersion = info.version;
    Device->Telemetry.PresetCount = info.num_presets;

    if (!ntasi_isp_sensor_version_is_supported(info.version)) {
        NTASI_ISP_ERR("sensor version %04lx is not one this driver knows",
                      info.version);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (info.version != NTASI_ISP_SENSOR_VERSION_IMX558) {
        NTASI_ISP_ERR("sensor is %04lx, not the IMX558 this machine should have",
                      info.version);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    /*
     * The firmware WILL report more than one preset and WILL accept a higher
     * config index, then crash mid-stream.  Log the count so the discrepancy is
     * on the record, and carry on using 0 regardless.
     */
    NTASI_ISP_INFO("IMX558 identified, sn '%s', firmware offers %lu presets "
                   "(this driver uses index 0 only)",
                   info.module_sn, info.num_presets);

    AppleIspAdvancePhase(Device, NtasiIspPhaseSensorIdentified);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------- boot the ISP */

static NTSTATUS AppleIspBring(_Inout_ PNTASI_ISP_DEVICE Device)
{
    NTSTATUS status;

    /*
     * Order matters and is not arbitrary.  The DART walk happens FIRST, before
     * a single power domain is raised, because it is the only step that can
     * distinguish "the firmware carveout was destroyed" from "the coprocessor
     * did not come up", and once the core has been reset into a destroyed image
     * those two look identical forever after.
     */
    status = AppleIspDartAdopt(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = ntasi_isp_iova_init(&Device->Iova, NTASI_ISP_DEFAULT_HEAP_TOP,
                                 NTASI_ISP_DART_VM_SIZE) == NTASI_ISP_IOVA_OK
                 ? STATUS_SUCCESS
                 : STATUS_INVALID_PARAMETER;
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspPowerUp(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspResetCoproc(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspStage1(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspStage2(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspStage3(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspIdentifySensor(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    return STATUS_SUCCESS;

failed:
    AppleIspRecordFailure(Device, status);
    return status;
}

/* ------------------------------------------------------------ interrupt path */

IO_WORKITEM_ROUTINE_EX AppleIspServiceWorkItem;

VOID AppleIspServiceWorkItem(_In_ PVOID IoObject, _In_opt_ PVOID Context,
                             _In_ PIO_WORKITEM IoWorkItem)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;

    UNREFERENCED_PARAMETER(IoObject);

    if (device != NULL)
        AppleIspServiceChannels(device);

    /* The Ex form hands us the work item precisely so we can free it here,
     * after the routine has run rather than before it was queued. */
    IoFreeWorkItem(IoWorkItem);
}

static VOID AppleIspDpc(_In_ PKDPC Dpc, _In_opt_ PVOID Context,
                        _In_opt_ PVOID Arg1, _In_opt_ PVOID Arg2)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;
    PIO_WORKITEM workItem;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);

    if (device == NULL || device->KsDevice == NULL)
        return;

    /*
     * Channel servicing runs at PASSIVE_LEVEL, not here.  A SHAREDMALLOC
     * request arrives on the same rings as everything else and is answered with
     * MmAllocateContiguousMemory, which cannot run at DISPATCH_LEVEL -- so the
     * DPC's only job is to get off DISPATCH_LEVEL.
     */
    workItem = IoAllocateWorkItem(device->KsDevice->FunctionalDeviceObject);
    if (workItem == NULL)
        return;

    IoQueueWorkItemEx(workItem, AppleIspServiceWorkItem, DelayedWorkQueue,
                      device);
}

static BOOLEAN AppleIspIsr(_In_ PKINTERRUPT Interrupt, _In_opt_ PVOID Context)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;
    PVOID mbox2;
    ULONG pending;

    UNREFERENCED_PARAMETER(Interrupt);

    if (device == NULL)
        return FALSE;

    mbox2 = device->Mapped[NTASI_ISP_RES_MBOX2];
    if (mbox2 == NULL)
        return FALSE;

    pending = AppleIspRead32(mbox2, NTASI_ISP_MBOX2_IRQ_ACK);
    if (pending == 0u)
        return FALSE;

    /* Acknowledge by writing the bits back, then hand off. */
    AppleIspWrite32(mbox2, NTASI_ISP_MBOX2_IRQ_ACK, pending);
    KeInsertQueueDpc(&device->Dpc, NULL, NULL);
    return TRUE;
}

/* -------------------------------------------------------------- resources */

static NTSTATUS AppleIspMapResources(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _In_ PCM_RESOURCE_LIST Translated)
{
    PCM_PARTIAL_RESOURCE_LIST partial;
    ULONG memoryIndex = 0;
    ULONG i;

    if (Translated == NULL || Translated->Count == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    partial = &Translated->List[0].PartialResourceList;

    for (i = 0; i < partial->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = &partial->PartialDescriptors[i];

        switch (desc->Type) {
        case CmResourceTypeMemory:
        case CmResourceTypeMemoryLarge:
            if (memoryIndex >= NTASI_ISP_RES_MAX)
                break;
            Device->Mapped[memoryIndex] =
                MmMapIoSpaceEx(desc->u.Memory.Start, desc->u.Memory.Length,
                               PAGE_READWRITE | PAGE_NOCACHE);
            if (Device->Mapped[memoryIndex] == NULL)
                return STATUS_INSUFFICIENT_RESOURCES;
            Device->MappedLength[memoryIndex] = desc->u.Memory.Length;
            memoryIndex++;
            break;

        case CmResourceTypeInterrupt:
            /*
             * AIC line 569.  Unlike the entire audio subsystem (1211-1222), it
             * is BELOW the GIC carrier's 1019 limit, so it is a legal plain
             * GSIV needing no CSRT ALI2 translation entry.  See ISP.asl.
             *
             * Take Level and Affinity from the TRANSLATED descriptor rather
             * than deriving them from the vector.  On ARM64 the translated
             * Level is the synchronisation IRQL and has no arithmetic relation
             * to the GSIV; computing one from the other happens to look
             * plausible and then raises to the wrong IRQL.
             */
            Device->Gsiv = desc->u.Interrupt.Vector;
            Device->InterruptLevel = (KIRQL)desc->u.Interrupt.Level;
            Device->InterruptAffinity = desc->u.Interrupt.Affinity;
            Device->InterruptLatched =
                (desc->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0;
            break;

        default:
            break;
        }
    }

    Device->ResourceCount = memoryIndex;
    Device->Telemetry.Gsiv = Device->Gsiv;

    if (memoryIndex < NTASI_ISP_RES_REQUIRED) {
        /*
         * Fail closed.  The _CRS order is a contract with
         * integration/hardware/m2-pro/isp/ISP.asl and a short list means the
         * SSDT and this driver disagree about which window is which -- which
         * would put a TTBR write into a coproc register.
         */
        NTASI_ISP_ERR("_CRS gave %lu memory windows, need %u", memoryIndex,
                      NTASI_ISP_RES_REQUIRED);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    return STATUS_SUCCESS;
}

static VOID AppleIspUnmapResources(_Inout_ PNTASI_ISP_DEVICE Device)
{
    ULONG i;

    for (i = 0; i < NTASI_ISP_RES_MAX; i++) {
        if (Device->Mapped[i] != NULL) {
            MmUnmapIoSpace(Device->Mapped[i], Device->MappedLength[i]);
            Device->Mapped[i] = NULL;
            Device->MappedLength[i] = 0;
        }
    }
    Device->ResourceCount = 0;
}

static VOID AppleIspReleaseSurfaces(_Inout_ PNTASI_ISP_DEVICE Device)
{
    ULONG i;

    for (i = 0; i < NTASI_ISP_FRAME_BUFFERS; i++)
        AppleIspSurfaceDestroy(Device, &Device->Frame[i]);

    AppleIspSurfaceDestroy(Device, &Device->MetaSurface);
    AppleIspSurfaceDestroy(Device, &Device->ExtraSurface);
    AppleIspSurfaceDestroy(Device, &Device->DataSurface);
    AppleIspSurfaceDestroy(Device, &Device->IpcSurface);

    Device->CommandBlock = NULL;
    Device->CommandIova = 0;
}

/* ------------------------------------------------------ KS device dispatch */

static NTSTATUS AppleIspDeviceAdd(_In_ PKSDEVICE Device)
{
    PNTASI_ISP_DEVICE device;
    NTSTATUS status;

    status = AppleIspValidatePublishedFormats();
    if (!NT_SUCCESS(status)) {
        NTASI_ISP_ERR("published KS formats disagree with the mode table -- "
                      "refusing to start");
        return status;
    }

    device = (PNTASI_ISP_DEVICE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(NTASI_ISP_DEVICE), NTASI_ISP_POOL_TAG);
    if (device == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(device, sizeof(*device));
    device->KsDevice = Device;
    device->Telemetry.Version = NTASI_ISP_TELEMETRY_VERSION;
    device->Telemetry.Size = sizeof(device->Telemetry);
    device->Telemetry.ConfigIndexPinned = 1u;
    device->Telemetry.PublishedModeCount =
        NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT;

    KeInitializeMutex(&device->CommandLock, 0);
    KeInitializeSpinLock(&device->StateLock);
    KeInitializeDpc(&device->Dpc, AppleIspDpc, device);

    Device->Context = device;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleIspDeviceStart(_In_ PKSDEVICE Device, _In_ PIRP Irp,
                                    _In_opt_ PCM_RESOURCE_LIST Translated,
                                    _In_opt_ PCM_RESOURCE_LIST Untranslated)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Device->Context;
    IO_CONNECT_INTERRUPT_PARAMETERS connect;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Irp);
    UNREFERENCED_PARAMETER(Untranslated);

    if (device == NULL || Translated == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    status = AppleIspMapResources(device, Translated);
    if (!NT_SUCCESS(status)) {
        AppleIspRecordFailure(device, status);
        return status;
    }
    AppleIspAdvancePhase(device, NtasiIspPhaseResourcesMapped);

    if (device->Gsiv != 0) {
        RtlZeroMemory(&connect, sizeof(connect));
        connect.Version = CONNECT_FULLY_SPECIFIED;
        connect.FullySpecified.PhysicalDeviceObject = Device->PhysicalDeviceObject;
        connect.FullySpecified.InterruptObject = &device->Interrupt;
        connect.FullySpecified.ServiceRoutine = AppleIspIsr;
        connect.FullySpecified.ServiceContext = device;
        connect.FullySpecified.Vector = device->Gsiv;
        connect.FullySpecified.Irql = device->InterruptLevel;
        connect.FullySpecified.SynchronizeIrql = device->InterruptLevel;
        connect.FullySpecified.InterruptMode =
            device->InterruptLatched ? Latched : LevelSensitive;
        connect.FullySpecified.ShareVector = FALSE;
        connect.FullySpecified.ProcessorEnableMask = device->InterruptAffinity;
        connect.FullySpecified.FloatingSave = FALSE;

        /*
         * A failure here is NOT fatal.  The entire bring-up below is polled, on
         * purpose: an interrupt that has never been observed to fire on this
         * machine must not be able to prevent the measurement that would tell
         * us whether it fires.
         */
        if (NT_SUCCESS(IoConnectInterruptEx(&connect))) {
            device->InterruptConnected = TRUE;
            device->Telemetry.InterruptConnected = 1u;
        } else {
            NTASI_ISP_ERR("could not connect GSIV %lu; continuing polled",
                          device->Gsiv);
        }
    }

    status = AppleIspBring(device);
    if (!NT_SUCCESS(status)) {
        /*
         * Stay loaded.  A driver that unloads on failure takes its telemetry
         * with it, and the telemetry is the entire point of the first boot.
         * The pin will refuse to run and say why.
         */
        NTASI_ISP_ERR("bring-up stopped at phase %lu with 0x%08lx",
                      device->Telemetry.Phase, status);
    }

    return STATUS_SUCCESS;
}

static VOID AppleIspDeviceStop(_In_ PKSDEVICE Device, _In_ PIRP Irp)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Device->Context;
    IO_DISCONNECT_INTERRUPT_PARAMETERS disconnect;

    UNREFERENCED_PARAMETER(Irp);

    if (device == NULL)
        return;

    AppleIspShutdownFirmware(device);

    if (device->InterruptConnected) {
        RtlZeroMemory(&disconnect, sizeof(disconnect));
        disconnect.Version = CONNECT_FULLY_SPECIFIED;
        disconnect.ConnectionContext.InterruptObject = device->Interrupt;
        IoDisconnectInterruptEx(&disconnect);
        device->InterruptConnected = FALSE;
        device->Interrupt = NULL;
    }

    KeFlushQueuedDpcs();

    AppleIspReleaseSurfaces(device);
    AppleIspDartRelease(device);
    AppleIspPowerDown(device);
    AppleIspUnmapResources(device);
}

static VOID AppleIspDeviceRemove(_In_ PKSDEVICE Device, _In_ PIRP Irp)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Device->Context;

    AppleIspDeviceStop(Device, Irp);

    if (device != NULL) {
        ExFreePoolWithTag(device, NTASI_ISP_POOL_TAG);
        Device->Context = NULL;
    }
}

static const KSDEVICE_DISPATCH g_DeviceDispatch = {
    AppleIspDeviceAdd,    /* Add          */
    AppleIspDeviceStart,  /* Start        */
    NULL,                 /* PostStart    */
    NULL,                 /* QueryStop    */
    NULL,                 /* CancelStop   */
    AppleIspDeviceStop,   /* Stop         */
    NULL,                 /* QueryRemove  */
    NULL,                 /* CancelRemove */
    AppleIspDeviceRemove, /* Remove       */
    NULL,                 /* QueryCapabilities */
    NULL,                 /* SurpriseRemoval   */
    NULL,                 /* QueryPower        */
    NULL,                 /* SetPower          */
    NULL,                 /* QueryInterface    */
};

/* --------------------------------------------------------------- telemetry */

static NTSTATUS AppleIspGetTelemetry(_In_ PIRP Irp, _In_ PKSPROPERTY Property,
                                     _Out_ PVOID Data)
{
    PKSFILTER filter = KsGetFilterFromIrp(Irp);
    PKSDEVICE ksDevice;
    PNTASI_ISP_DEVICE device;

    UNREFERENCED_PARAMETER(Property);

    if (filter == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;

    ksDevice = KsFilterGetDevice(filter);
    if (ksDevice == NULL || ksDevice->Context == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;

    device = (PNTASI_ISP_DEVICE)ksDevice->Context;
    RtlCopyMemory(Data, &device->Telemetry, sizeof(device->Telemetry));

    Irp->IoStatus.Information = sizeof(device->Telemetry);
    return STATUS_SUCCESS;
}

static const KSPROPERTY_ITEM g_TelemetryProperties[] = {
    DEFINE_KSPROPERTY_ITEM(NTASI_ISP_PROPERTY_TELEMETRY, AppleIspGetTelemetry,
                           sizeof(KSPROPERTY), sizeof(NTASI_ISP_TELEMETRY), NULL,
                           NULL, 0, NULL, NULL, 0),
};

static const KSPROPERTY_SET g_FilterPropertySets[] = {
    DEFINE_KSPROPERTY_SET(&NTASI_ISP_PROPSETID_Telemetry,
                          RTL_NUMBER_OF(g_TelemetryProperties),
                          g_TelemetryProperties, 0, NULL),
};

DEFINE_KSAUTOMATION_TABLE(g_FilterAutomation) {
    DEFINE_KSAUTOMATION_PROPERTIES(g_FilterPropertySets),
    DEFINE_KSAUTOMATION_METHODS_NULL,
    DEFINE_KSAUTOMATION_EVENTS_NULL
};

/* ------------------------------------------------------------- pin dispatch */

static NTSTATUS AppleIspPinSetDeviceState(_In_ PKSPIN Pin, _In_ KSSTATE ToState,
                                          _In_ KSSTATE FromState)
{
    PKSDEVICE ksDevice = KsPinGetDevice(Pin);
    PNTASI_ISP_DEVICE device;
    ULONG modeIndex = 0;
    NTSTATUS status;

    if (ksDevice == NULL || ksDevice->Context == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;

    device = (PNTASI_ISP_DEVICE)ksDevice->Context;

    if (ToState == FromState)
        return STATUS_SUCCESS;

    /*
     * Refuse anything above ACQUIRE unless the whole bring-up succeeded, and
     * say which step it stopped at rather than returning a generic failure.  A
     * camera application that gets "device not ready" here has a phase number
     * it can quote; one that gets a hang has nothing.
     */
    if (ToState > KSSTATE_ACQUIRE &&
        device->Telemetry.Phase < (ULONG)NtasiIspPhaseSensorIdentified) {
        NTASI_ISP_ERR("pin refused: bring-up reached phase %lu of %u (0x%08lx)",
                      device->Telemetry.Phase,
                      (ULONG)NtasiIspPhaseSensorIdentified,
                      device->Telemetry.FailureStatus);
        return STATUS_DEVICE_NOT_READY;
    }

    switch (ToState) {
    case KSSTATE_PAUSE:
        if (FromState != KSSTATE_ACQUIRE)
            return STATUS_SUCCESS;

        if (!AppleIspModeFromFormat(Pin->ConnectionFormat, &modeIndex)) {
            NTASI_ISP_ERR("negotiated format is not one of the five published "
                          "landscape modes");
            return STATUS_INVALID_PARAMETER;
        }

        status = AppleIspConfigureCapture(device, modeIndex);
        if (!NT_SUCCESS(status)) {
            AppleIspRecordFailure(device, status);
            return status;
        }

        device->CapturePin = Pin;
        break;

    case KSSTATE_RUN: {
        PUCHAR block = device->CommandBlock;
        size_t length = ntasi_isp_cmd_ch_start(
            block, (size_t)device->Layout.cmd_space, 0u);

        if (length == 0u)
            return STATUS_INVALID_PARAMETER;

        status = AppleIspCommandSend(device, (ULONG)length, 0u);
        if (!NT_SUCCESS(status)) {
            AppleIspRecordFailure(device, status);
            return status;
        }

        device->Streaming = TRUE;
        AppleIspAdvancePhase(device, NtasiIspPhaseStreaming);
        break;
    }

    case KSSTATE_STOP:
    case KSSTATE_ACQUIRE:
        if (device->Streaming) {
            PUCHAR block = device->CommandBlock;
            size_t length = ntasi_isp_cmd_ch_stop(
                block, (size_t)device->Layout.cmd_space, 0u);

            if (length != 0u)
                (VOID)AppleIspCommandSend(device, (ULONG)length, 0u);
            device->Streaming = FALSE;
        }
        device->CapturePin = NULL;
        break;

    default:
        break;
    }

    return STATUS_SUCCESS;
}

static const KSPIN_DISPATCH g_CapturePinDispatch = {
    NULL,                       /* Create         */
    NULL,                       /* Close          */
    NULL,                       /* Process        */
    NULL,                       /* Reset          */
    NULL,                       /* SetDataFormat  */
    AppleIspPinSetDeviceState,  /* SetDeviceState */
    NULL,                       /* Connect        */
    NULL,                       /* Disconnect     */
    NULL,                       /* Clock          */
    NULL,                       /* Allocator      */
};

/*
 * ==========================================================================
 * NO Process HANDLER: THIS PIN DOES NOT DELIVER FRAMES
 * ==========================================================================
 * That is deliberate and it is the scope this project set for itself in
 * drivers/AppleIsp/README.md section 0: "an AVStream driver that
 * enumerates, powers the domains, runs the documented three-stage handshake,
 * and reports exactly where it stopped".
 *
 * Everything up to and including CISP_CMD_CH_START is implemented and is
 * exercised by taking the pin to KSSTATE_RUN.  What is NOT implemented is the
 * buffer-exchange loop: submitting frame surfaces on BUF_H2T, decoding the
 * isp_bufexc_stat the firmware writes back on BUF_T2H, and copying the result
 * into a KS stream pointer.  The encoders and decoders for all of that already
 * exist and are host-tested in AppleIspIpcCore -- what does not exist is any
 * way to check that the sequence is right, and shipping an unverifiable frame
 * loop would make "the camera does not work" mean four different things at
 * once instead of one.
 *
 * The consequence a user sees: the camera enumerates, its five formats are
 * offered, and an application that opens it gets no samples.  The consequence
 * an engineer sees: NTASI_ISP_PROPSETID_Telemetry says exactly which of the
 * fifteen phases was reached, which is the measurement this driver exists to
 * take.
 *
 * AllocatorFraming is NULL for the same reason: with no Process handler there
 * is no allocation for the minidriver to constrain, and inventing framing
 * numbers that have never been exercised would be noise.
 */
static const KSPIN_DESCRIPTOR_EX g_PinDescriptors[] = {
    {
        &g_CapturePinDispatch,
        NULL, /* AutomationTable */
        {
            0, NULL, /* Interfaces */
            0, NULL, /* Mediums    */
            RTL_NUMBER_OF(g_CapturePinRanges),
            g_CapturePinRanges,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_BOTH,
            &PINNAME_VIDEO_CAPTURE, /* Category */
            &PINNAME_VIDEO_CAPTURE, /* Name     */
            {0},
        },
        KSPIN_FLAG_PROCESS_IN_RUN_STATE_ONLY | KSPIN_FLAG_FIXED_FORMAT,
        1, /* InstancesPossible: one consumer of the camera at a time */
        0, /* InstancesNecessary */
        NULL, /* AllocatorFraming -- see above */
        NULL, /* IntersectHandler: the default handles VIDEOINFOHEADER2 */
    },
};

static const GUID g_FilterCategories[] = {
    STATIC_KSCATEGORY_VIDEO_CAMERA,
    STATIC_KSCATEGORY_CAPTURE,
};

DEFINE_KSFILTER_DESCRIPTOR(g_FilterDescriptor)
{
    NULL, /* Dispatch */
    &g_FilterAutomation,
    KSFILTER_DESCRIPTOR_VERSION,
    0, /* Flags */
    NULL, /* ReferenceGuid */
    DEFINE_KSFILTER_PIN_DESCRIPTORS(g_PinDescriptors),
    DEFINE_KSFILTER_CATEGORIES(g_FilterCategories),
    DEFINE_KSFILTER_NODE_DESCRIPTORS_NULL,
    DEFINE_KSFILTER_DEFAULT_CONNECTIONS,
    NULL /* ComponentId */
};

DEFINE_KSFILTER_DESCRIPTOR_TABLE(g_FilterDescriptors)
{
    &g_FilterDescriptor,
};

const KSDEVICE_DESCRIPTOR g_AppleIspDeviceDescriptor = {
    &g_DeviceDispatch,
    RTL_NUMBER_OF(g_FilterDescriptors),
    g_FilterDescriptors,
    KSDEVICE_DESCRIPTOR_VERSION,
    0,
};

/* -------------------------------------------------------------- entry point */

DRIVER_INITIALIZE DriverEntry;

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject,
                     _In_ PUNICODE_STRING RegistryPath)
{
    /*
     * KsInitializeDriver installs AddDevice and the whole major-function table.
     * There is no WdfDriverCreate here and there cannot be one -- see the
     * comment at the top of AppleIsp.h.
     */
    return KsInitializeDriver(DriverObject, RegistryPath,
                              &g_AppleIspDeviceDescriptor);
}
