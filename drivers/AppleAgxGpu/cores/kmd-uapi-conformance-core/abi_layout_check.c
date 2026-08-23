/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * ABI conformance test, layer 1: STRUCT LAYOUT.
 *
 * Side A (upstream, authoritative): the REAL, unmodified MIT-licensed
 *   include/drm-uapi/asahi_drm.h + include/drm-uapi/drm.h from the mesa
 *   worktree "mesa-agx-failclosed-g15-g17" @ 47c7d2f27d3718c43a4c8acee63d
 *   6883ecb0fe01 (tag 26.2-branchpoint-308-g47c7d2f27d3) -- included here
 *   with NO shim, NO overlay, NO Windows compat layer of any kind, exactly
 *   as they ship. This is deliberate: this file's whole job is to catch a
 *   transcription error in OUR OWN code, so it must never route Side A
 *   through anything we wrote.
 *
 *   On this Darwin host, drm.h's own non-Linux "else" branch (drm.h:47-62,
 *   the one guarded "One of the BSDs or GNU" in its own source comment) is
 *   what actually compiles (neither __linux__ nor
 *   __GNU__ is defined), pulling in the real macOS <sys/ioccom.h> for the
 *   _IOC family and defining __u8..__u64/drm_handle_t itself. This is fine
 *   for THIS file: it only needs the STRUCT bodies (which don't depend on
 *   which _IOC flavor is in scope) and the fixed-width integer typedefs
 *   (which drm.h's non-Linux branch defines identically to Linux's, VERIFIED
 *   drm.h:53-62). It is NOT fine for ioctl-NUMBER comparisons -- BSD
 *   ioccom.h's dir-bit values differ from Linux's asm-generic/ioctl.h ones
 *   (e.g. BSD IOC_IN=0x80000000 vs Linux _IOC_WRITE<<30=0x40000000), so a
 *   `DRM_IOCTL_ASAHI_SUBMIT` computed via this path on a Mac is a real but
 *   DIFFERENT-and-not-comparable 32-bit value from what a Linux
 *   <sys/ioctl.h> would compute (VERIFIED by hand during this task: native
 *   host DRM_IOCTL_ASAHI_SUBMIT=0x8028644a vs the Linux-encoding literal
 *   kmd_uapi.h pins, 0x4028644a -- direction bits swapped, NOT a real ABI
 *   bug, just the wrong _IOC family for the question being asked). That
 *   question is answered instead by abi_ioctl_numbers_check.c, which uses
 *   the project's existing Windows overlay (a Linux-style _IOC shim,
 *   independent of this host's native ioccom.h) for exactly that reason.
 *
 * Side B (derived, ours): src/kmd-uapi-core/kmd_uapi.h, our hand-
 *   transcription of the same ABI.
 *
 * Method: every corresponding struct pair is checked for equal `sizeof`,
 * and every field is checked for equal `offsetof` AND equal field width
 * (`sizeof(((struct X *)0)->field)`), comparing the two sides' expressions
 * DIRECTLY to each other -- never against a hand-copied numeric literal.
 * That is the actual point of this file: a human reading two headers side
 * by side and copying down "offset 552" twice is exactly the failure mode
 * this project's memo asked for a mechanical check against, so this file
 * contains no such literal for any Side A/Side B comparison.
 *
 * All checks are `_Static_assert`, so a mismatch fails `make` itself (the
 * compile step), before a test binary is ever produced or run -- the
 * earliest, loudest possible signal, and one that cannot be skipped by
 * forgetting to run a test suite. The `_Static_assert` message string
 * names the exact struct and field, so a failure is immediately
 * actionable without needing a diff tool. This is why this task's choice
 * landed on `_Static_assert` in a single combining TU over the
 * two-TUs-plus-diff-driver alternative also suggested: for a field-count
 * this large (110 fields across 23 struct pairs), a compile-time table of
 * named failures beats a runtime-printed diff, and it runs automatically
 * as part of `make` in the gate, not just `make test`.
 *
 * What this file does NOT (and structurally cannot) check: see README.md
 * "What this proves / What this does NOT prove".
 */

#include "drm-uapi/asahi_drm.h" /* real, unmodified upstream (via -I to the mesa worktree's include/) */
#include "drm-uapi/drm.h"       /* real, unmodified upstream (same include/) */

#include "kmd_uapi.h" /* our transcription (via -I ../kmd-uapi-core) */

#include <stddef.h> /* offsetof */
#include <stdio.h>

/* Supplementary SUBMIT payload surface: 8 struct pairs / 56 fields / 120
 * direct compile-time comparisons. The historical 23-pair table below is
 * the ioctl argument surface; these are the out-of-line records carried by
 * SUBMIT's cmdbuf pointer. */
#define PAYLOAD_PAIR(upstream, ours) \
    _Static_assert(sizeof(struct upstream) == sizeof(struct ours), \
                   "sizeof: " #upstream " vs " #ours)
#define PAYLOAD_FIELD(upstream, ours, field) \
    _Static_assert(offsetof(struct upstream, field) == offsetof(struct ours, field), \
                   "offsetof: " #upstream "." #field " vs " #ours "." #field); \
    _Static_assert(sizeof(((struct upstream *)0)->field) == \
                       sizeof(((struct ours *)0)->field), \
                   "field width: " #upstream "." #field " vs " #ours "." #field)

PAYLOAD_PAIR(drm_asahi_attachment, ntasi_kmd_uapi_attachment);
PAYLOAD_FIELD(drm_asahi_attachment, ntasi_kmd_uapi_attachment, pointer);
PAYLOAD_FIELD(drm_asahi_attachment, ntasi_kmd_uapi_attachment, size);
PAYLOAD_FIELD(drm_asahi_attachment, ntasi_kmd_uapi_attachment, pad);
PAYLOAD_FIELD(drm_asahi_attachment, ntasi_kmd_uapi_attachment, flags);
PAYLOAD_PAIR(drm_asahi_zls_buffer, ntasi_kmd_uapi_zls_buffer);
PAYLOAD_FIELD(drm_asahi_zls_buffer, ntasi_kmd_uapi_zls_buffer, base);
PAYLOAD_FIELD(drm_asahi_zls_buffer, ntasi_kmd_uapi_zls_buffer, comp_base);
PAYLOAD_FIELD(drm_asahi_zls_buffer, ntasi_kmd_uapi_zls_buffer, stride);
PAYLOAD_FIELD(drm_asahi_zls_buffer, ntasi_kmd_uapi_zls_buffer, comp_stride);
PAYLOAD_PAIR(drm_asahi_timestamp, ntasi_kmd_uapi_timestamp);
PAYLOAD_FIELD(drm_asahi_timestamp, ntasi_kmd_uapi_timestamp, handle);
PAYLOAD_FIELD(drm_asahi_timestamp, ntasi_kmd_uapi_timestamp, offset);
PAYLOAD_PAIR(drm_asahi_timestamps, ntasi_kmd_uapi_timestamps);
PAYLOAD_FIELD(drm_asahi_timestamps, ntasi_kmd_uapi_timestamps, start);
PAYLOAD_FIELD(drm_asahi_timestamps, ntasi_kmd_uapi_timestamps, end);
PAYLOAD_PAIR(drm_asahi_helper_program, ntasi_kmd_uapi_helper_program);
PAYLOAD_FIELD(drm_asahi_helper_program, ntasi_kmd_uapi_helper_program, binary);
PAYLOAD_FIELD(drm_asahi_helper_program, ntasi_kmd_uapi_helper_program, cfg);
PAYLOAD_FIELD(drm_asahi_helper_program, ntasi_kmd_uapi_helper_program, data);
PAYLOAD_PAIR(drm_asahi_bg_eot, ntasi_kmd_uapi_bg_eot);
PAYLOAD_FIELD(drm_asahi_bg_eot, ntasi_kmd_uapi_bg_eot, usc);
PAYLOAD_FIELD(drm_asahi_bg_eot, ntasi_kmd_uapi_bg_eot, rsrc_spec);
PAYLOAD_PAIR(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, flags);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, isp_zls_pixels);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, vdm_ctrl_stream_base);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, vertex_helper);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, fragment_helper);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, isp_scissor_base);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, isp_dbias_base);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, isp_oclqry_base);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, depth);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, stencil);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, zls_ctrl);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, ppp_multisamplectl);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, sampler_heap);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, ppp_ctrl);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, width_px);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, height_px);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, layers);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, sampler_count);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, utile_width_px);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, utile_height_px);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, samples);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, sample_size_B);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, isp_merge_upper_x);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, isp_merge_upper_y);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, bg);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, eot);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, partial_bg);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, partial_eot);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, isp_bgobjdepth);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, isp_bgobjvals);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, ts_vtx);
PAYLOAD_FIELD(drm_asahi_cmd_render, ntasi_kmd_uapi_cmd_render, ts_frag);
PAYLOAD_PAIR(drm_asahi_cmd_compute, ntasi_kmd_uapi_cmd_compute);
PAYLOAD_FIELD(drm_asahi_cmd_compute, ntasi_kmd_uapi_cmd_compute, flags);
PAYLOAD_FIELD(drm_asahi_cmd_compute, ntasi_kmd_uapi_cmd_compute, sampler_count);
PAYLOAD_FIELD(drm_asahi_cmd_compute, ntasi_kmd_uapi_cmd_compute, cdm_ctrl_stream_base);
PAYLOAD_FIELD(drm_asahi_cmd_compute, ntasi_kmd_uapi_cmd_compute, cdm_ctrl_stream_end);
PAYLOAD_FIELD(drm_asahi_cmd_compute, ntasi_kmd_uapi_cmd_compute, sampler_heap);
PAYLOAD_FIELD(drm_asahi_cmd_compute, ntasi_kmd_uapi_cmd_compute, helper);
PAYLOAD_FIELD(drm_asahi_cmd_compute, ntasi_kmd_uapi_cmd_compute, ts);

#undef PAYLOAD_FIELD
#undef PAYLOAD_PAIR

/* -------------------------------------------------------------------------
 * Struct field layout: 23 struct pairs, 110 fields, generated mechanically
 * (see this task's report for the generator) from a field-name
 * correspondence table that was itself cross-checked against a fresh regex
 * extraction of both real headers -- not retyped by eye a second time here.
 * ------------------------------------------------------------------------- */

/* ==========================================================================
 * PART 1: the 15 core drm_asahi_* uapi structs (asahi_drm.h) vs their
 * ntasi_kmd_uapi_* mirrors (kmd_uapi.h PART 1).
 * ========================================================================== */

/* drm_asahi_params_global (asahi_drm.h:105-194) <-> ntasi_kmd_uapi_params_global (kmd_uapi.h:185-202). */
_Static_assert(sizeof(struct drm_asahi_params_global) == sizeof(struct ntasi_kmd_uapi_params_global),
               "sizeof: drm_asahi_params_global vs ntasi_kmd_uapi_params_global");
_Static_assert(offsetof(struct drm_asahi_params_global, features) == offsetof(struct ntasi_kmd_uapi_params_global, features),
               "offsetof: drm_asahi_params_global.features vs ntasi_kmd_uapi_params_global.features");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->features) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->features),
               "field width: drm_asahi_params_global.features vs ntasi_kmd_uapi_params_global.features");
_Static_assert(offsetof(struct drm_asahi_params_global, gpu_generation) == offsetof(struct ntasi_kmd_uapi_params_global, gpu_generation),
               "offsetof: drm_asahi_params_global.gpu_generation vs ntasi_kmd_uapi_params_global.gpu_generation");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->gpu_generation) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->gpu_generation),
               "field width: drm_asahi_params_global.gpu_generation vs ntasi_kmd_uapi_params_global.gpu_generation");
_Static_assert(offsetof(struct drm_asahi_params_global, gpu_variant) == offsetof(struct ntasi_kmd_uapi_params_global, gpu_variant),
               "offsetof: drm_asahi_params_global.gpu_variant vs ntasi_kmd_uapi_params_global.gpu_variant");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->gpu_variant) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->gpu_variant),
               "field width: drm_asahi_params_global.gpu_variant vs ntasi_kmd_uapi_params_global.gpu_variant");
_Static_assert(offsetof(struct drm_asahi_params_global, gpu_revision) == offsetof(struct ntasi_kmd_uapi_params_global, gpu_revision),
               "offsetof: drm_asahi_params_global.gpu_revision vs ntasi_kmd_uapi_params_global.gpu_revision");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->gpu_revision) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->gpu_revision),
               "field width: drm_asahi_params_global.gpu_revision vs ntasi_kmd_uapi_params_global.gpu_revision");
_Static_assert(offsetof(struct drm_asahi_params_global, chip_id) == offsetof(struct ntasi_kmd_uapi_params_global, chip_id),
               "offsetof: drm_asahi_params_global.chip_id vs ntasi_kmd_uapi_params_global.chip_id");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->chip_id) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->chip_id),
               "field width: drm_asahi_params_global.chip_id vs ntasi_kmd_uapi_params_global.chip_id");
_Static_assert(offsetof(struct drm_asahi_params_global, num_dies) == offsetof(struct ntasi_kmd_uapi_params_global, num_dies),
               "offsetof: drm_asahi_params_global.num_dies vs ntasi_kmd_uapi_params_global.num_dies");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->num_dies) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->num_dies),
               "field width: drm_asahi_params_global.num_dies vs ntasi_kmd_uapi_params_global.num_dies");
_Static_assert(offsetof(struct drm_asahi_params_global, num_clusters_total) == offsetof(struct ntasi_kmd_uapi_params_global, num_clusters_total),
               "offsetof: drm_asahi_params_global.num_clusters_total vs ntasi_kmd_uapi_params_global.num_clusters_total");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->num_clusters_total) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->num_clusters_total),
               "field width: drm_asahi_params_global.num_clusters_total vs ntasi_kmd_uapi_params_global.num_clusters_total");
_Static_assert(offsetof(struct drm_asahi_params_global, num_cores_per_cluster) == offsetof(struct ntasi_kmd_uapi_params_global, num_cores_per_cluster),
               "offsetof: drm_asahi_params_global.num_cores_per_cluster vs ntasi_kmd_uapi_params_global.num_cores_per_cluster");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->num_cores_per_cluster) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->num_cores_per_cluster),
               "field width: drm_asahi_params_global.num_cores_per_cluster vs ntasi_kmd_uapi_params_global.num_cores_per_cluster");
_Static_assert(offsetof(struct drm_asahi_params_global, max_frequency_khz) == offsetof(struct ntasi_kmd_uapi_params_global, max_frequency_khz),
               "offsetof: drm_asahi_params_global.max_frequency_khz vs ntasi_kmd_uapi_params_global.max_frequency_khz");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->max_frequency_khz) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->max_frequency_khz),
               "field width: drm_asahi_params_global.max_frequency_khz vs ntasi_kmd_uapi_params_global.max_frequency_khz");
_Static_assert(offsetof(struct drm_asahi_params_global, core_masks) == offsetof(struct ntasi_kmd_uapi_params_global, core_masks),
               "offsetof: drm_asahi_params_global.core_masks vs ntasi_kmd_uapi_params_global.core_masks");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->core_masks) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->core_masks),
               "field width: drm_asahi_params_global.core_masks vs ntasi_kmd_uapi_params_global.core_masks");
_Static_assert(offsetof(struct drm_asahi_params_global, vm_start) == offsetof(struct ntasi_kmd_uapi_params_global, vm_start),
               "offsetof: drm_asahi_params_global.vm_start vs ntasi_kmd_uapi_params_global.vm_start");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->vm_start) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->vm_start),
               "field width: drm_asahi_params_global.vm_start vs ntasi_kmd_uapi_params_global.vm_start");
_Static_assert(offsetof(struct drm_asahi_params_global, vm_end) == offsetof(struct ntasi_kmd_uapi_params_global, vm_end),
               "offsetof: drm_asahi_params_global.vm_end vs ntasi_kmd_uapi_params_global.vm_end");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->vm_end) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->vm_end),
               "field width: drm_asahi_params_global.vm_end vs ntasi_kmd_uapi_params_global.vm_end");
_Static_assert(offsetof(struct drm_asahi_params_global, vm_kernel_min_size) == offsetof(struct ntasi_kmd_uapi_params_global, vm_kernel_min_size),
               "offsetof: drm_asahi_params_global.vm_kernel_min_size vs ntasi_kmd_uapi_params_global.vm_kernel_min_size");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->vm_kernel_min_size) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->vm_kernel_min_size),
               "field width: drm_asahi_params_global.vm_kernel_min_size vs ntasi_kmd_uapi_params_global.vm_kernel_min_size");
_Static_assert(offsetof(struct drm_asahi_params_global, max_commands_per_submission) == offsetof(struct ntasi_kmd_uapi_params_global, max_commands_per_submission),
               "offsetof: drm_asahi_params_global.max_commands_per_submission vs ntasi_kmd_uapi_params_global.max_commands_per_submission");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->max_commands_per_submission) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->max_commands_per_submission),
               "field width: drm_asahi_params_global.max_commands_per_submission vs ntasi_kmd_uapi_params_global.max_commands_per_submission");
_Static_assert(offsetof(struct drm_asahi_params_global, max_attachments) == offsetof(struct ntasi_kmd_uapi_params_global, max_attachments),
               "offsetof: drm_asahi_params_global.max_attachments vs ntasi_kmd_uapi_params_global.max_attachments");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->max_attachments) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->max_attachments),
               "field width: drm_asahi_params_global.max_attachments vs ntasi_kmd_uapi_params_global.max_attachments");
_Static_assert(offsetof(struct drm_asahi_params_global, command_timestamp_frequency_hz) == offsetof(struct ntasi_kmd_uapi_params_global, command_timestamp_frequency_hz),
               "offsetof: drm_asahi_params_global.command_timestamp_frequency_hz vs ntasi_kmd_uapi_params_global.command_timestamp_frequency_hz");
_Static_assert(sizeof(((struct drm_asahi_params_global *)0)->command_timestamp_frequency_hz) == sizeof(((struct ntasi_kmd_uapi_params_global *)0)->command_timestamp_frequency_hz),
               "field width: drm_asahi_params_global.command_timestamp_frequency_hz vs ntasi_kmd_uapi_params_global.command_timestamp_frequency_hz");

/* drm_asahi_get_params (asahi_drm.h:221-237) <-> ntasi_kmd_uapi_get_params (kmd_uapi.h:228-233). */
_Static_assert(sizeof(struct drm_asahi_get_params) == sizeof(struct ntasi_kmd_uapi_get_params),
               "sizeof: drm_asahi_get_params vs ntasi_kmd_uapi_get_params");
_Static_assert(offsetof(struct drm_asahi_get_params, param_group) == offsetof(struct ntasi_kmd_uapi_get_params, param_group),
               "offsetof: drm_asahi_get_params.param_group vs ntasi_kmd_uapi_get_params.param_group");
_Static_assert(sizeof(((struct drm_asahi_get_params *)0)->param_group) == sizeof(((struct ntasi_kmd_uapi_get_params *)0)->param_group),
               "field width: drm_asahi_get_params.param_group vs ntasi_kmd_uapi_get_params.param_group");
_Static_assert(offsetof(struct drm_asahi_get_params, pad) == offsetof(struct ntasi_kmd_uapi_get_params, pad),
               "offsetof: drm_asahi_get_params.pad vs ntasi_kmd_uapi_get_params.pad");
_Static_assert(sizeof(((struct drm_asahi_get_params *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_get_params *)0)->pad),
               "field width: drm_asahi_get_params.pad vs ntasi_kmd_uapi_get_params.pad");
_Static_assert(offsetof(struct drm_asahi_get_params, pointer) == offsetof(struct ntasi_kmd_uapi_get_params, pointer),
               "offsetof: drm_asahi_get_params.pointer vs ntasi_kmd_uapi_get_params.pointer");
_Static_assert(sizeof(((struct drm_asahi_get_params *)0)->pointer) == sizeof(((struct ntasi_kmd_uapi_get_params *)0)->pointer),
               "field width: drm_asahi_get_params.pointer vs ntasi_kmd_uapi_get_params.pointer");
_Static_assert(offsetof(struct drm_asahi_get_params, size) == offsetof(struct ntasi_kmd_uapi_get_params, size),
               "offsetof: drm_asahi_get_params.size vs ntasi_kmd_uapi_get_params.size");
_Static_assert(sizeof(((struct drm_asahi_get_params *)0)->size) == sizeof(((struct ntasi_kmd_uapi_get_params *)0)->size),
               "field width: drm_asahi_get_params.size vs ntasi_kmd_uapi_get_params.size");

/* drm_asahi_vm_create (asahi_drm.h:242-269) <-> ntasi_kmd_uapi_vm_create (kmd_uapi.h:241-246). */
_Static_assert(sizeof(struct drm_asahi_vm_create) == sizeof(struct ntasi_kmd_uapi_vm_create),
               "sizeof: drm_asahi_vm_create vs ntasi_kmd_uapi_vm_create");
_Static_assert(offsetof(struct drm_asahi_vm_create, kernel_start) == offsetof(struct ntasi_kmd_uapi_vm_create, kernel_start),
               "offsetof: drm_asahi_vm_create.kernel_start vs ntasi_kmd_uapi_vm_create.kernel_start");
_Static_assert(sizeof(((struct drm_asahi_vm_create *)0)->kernel_start) == sizeof(((struct ntasi_kmd_uapi_vm_create *)0)->kernel_start),
               "field width: drm_asahi_vm_create.kernel_start vs ntasi_kmd_uapi_vm_create.kernel_start");
_Static_assert(offsetof(struct drm_asahi_vm_create, kernel_end) == offsetof(struct ntasi_kmd_uapi_vm_create, kernel_end),
               "offsetof: drm_asahi_vm_create.kernel_end vs ntasi_kmd_uapi_vm_create.kernel_end");
_Static_assert(sizeof(((struct drm_asahi_vm_create *)0)->kernel_end) == sizeof(((struct ntasi_kmd_uapi_vm_create *)0)->kernel_end),
               "field width: drm_asahi_vm_create.kernel_end vs ntasi_kmd_uapi_vm_create.kernel_end");
_Static_assert(offsetof(struct drm_asahi_vm_create, vm_id) == offsetof(struct ntasi_kmd_uapi_vm_create, vm_id),
               "offsetof: drm_asahi_vm_create.vm_id vs ntasi_kmd_uapi_vm_create.vm_id");
_Static_assert(sizeof(((struct drm_asahi_vm_create *)0)->vm_id) == sizeof(((struct ntasi_kmd_uapi_vm_create *)0)->vm_id),
               "field width: drm_asahi_vm_create.vm_id vs ntasi_kmd_uapi_vm_create.vm_id");
_Static_assert(offsetof(struct drm_asahi_vm_create, pad) == offsetof(struct ntasi_kmd_uapi_vm_create, pad),
               "offsetof: drm_asahi_vm_create.pad vs ntasi_kmd_uapi_vm_create.pad");
_Static_assert(sizeof(((struct drm_asahi_vm_create *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_vm_create *)0)->pad),
               "field width: drm_asahi_vm_create.pad vs ntasi_kmd_uapi_vm_create.pad");

/* drm_asahi_vm_destroy (asahi_drm.h:274-280) <-> ntasi_kmd_uapi_vm_destroy (kmd_uapi.h:254-257). */
_Static_assert(sizeof(struct drm_asahi_vm_destroy) == sizeof(struct ntasi_kmd_uapi_vm_destroy),
               "sizeof: drm_asahi_vm_destroy vs ntasi_kmd_uapi_vm_destroy");
_Static_assert(offsetof(struct drm_asahi_vm_destroy, vm_id) == offsetof(struct ntasi_kmd_uapi_vm_destroy, vm_id),
               "offsetof: drm_asahi_vm_destroy.vm_id vs ntasi_kmd_uapi_vm_destroy.vm_id");
_Static_assert(sizeof(((struct drm_asahi_vm_destroy *)0)->vm_id) == sizeof(((struct ntasi_kmd_uapi_vm_destroy *)0)->vm_id),
               "field width: drm_asahi_vm_destroy.vm_id vs ntasi_kmd_uapi_vm_destroy.vm_id");
_Static_assert(offsetof(struct drm_asahi_vm_destroy, pad) == offsetof(struct ntasi_kmd_uapi_vm_destroy, pad),
               "offsetof: drm_asahi_vm_destroy.pad vs ntasi_kmd_uapi_vm_destroy.pad");
_Static_assert(sizeof(((struct drm_asahi_vm_destroy *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_vm_destroy *)0)->pad),
               "field width: drm_asahi_vm_destroy.pad vs ntasi_kmd_uapi_vm_destroy.pad");

/* drm_asahi_gem_create (asahi_drm.h:303-320) <-> ntasi_kmd_uapi_gem_create (kmd_uapi.h:269-275). */
_Static_assert(sizeof(struct drm_asahi_gem_create) == sizeof(struct ntasi_kmd_uapi_gem_create),
               "sizeof: drm_asahi_gem_create vs ntasi_kmd_uapi_gem_create");
_Static_assert(offsetof(struct drm_asahi_gem_create, size) == offsetof(struct ntasi_kmd_uapi_gem_create, size),
               "offsetof: drm_asahi_gem_create.size vs ntasi_kmd_uapi_gem_create.size");
_Static_assert(sizeof(((struct drm_asahi_gem_create *)0)->size) == sizeof(((struct ntasi_kmd_uapi_gem_create *)0)->size),
               "field width: drm_asahi_gem_create.size vs ntasi_kmd_uapi_gem_create.size");
_Static_assert(offsetof(struct drm_asahi_gem_create, flags) == offsetof(struct ntasi_kmd_uapi_gem_create, flags),
               "offsetof: drm_asahi_gem_create.flags vs ntasi_kmd_uapi_gem_create.flags");
_Static_assert(sizeof(((struct drm_asahi_gem_create *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_gem_create *)0)->flags),
               "field width: drm_asahi_gem_create.flags vs ntasi_kmd_uapi_gem_create.flags");
_Static_assert(offsetof(struct drm_asahi_gem_create, vm_id) == offsetof(struct ntasi_kmd_uapi_gem_create, vm_id),
               "offsetof: drm_asahi_gem_create.vm_id vs ntasi_kmd_uapi_gem_create.vm_id");
_Static_assert(sizeof(((struct drm_asahi_gem_create *)0)->vm_id) == sizeof(((struct ntasi_kmd_uapi_gem_create *)0)->vm_id),
               "field width: drm_asahi_gem_create.vm_id vs ntasi_kmd_uapi_gem_create.vm_id");
_Static_assert(offsetof(struct drm_asahi_gem_create, handle) == offsetof(struct ntasi_kmd_uapi_gem_create, handle),
               "offsetof: drm_asahi_gem_create.handle vs ntasi_kmd_uapi_gem_create.handle");
_Static_assert(sizeof(((struct drm_asahi_gem_create *)0)->handle) == sizeof(((struct ntasi_kmd_uapi_gem_create *)0)->handle),
               "field width: drm_asahi_gem_create.handle vs ntasi_kmd_uapi_gem_create.handle");
_Static_assert(offsetof(struct drm_asahi_gem_create, pad) == offsetof(struct ntasi_kmd_uapi_gem_create, pad),
               "offsetof: drm_asahi_gem_create.pad vs ntasi_kmd_uapi_gem_create.pad");
_Static_assert(sizeof(((struct drm_asahi_gem_create *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_gem_create *)0)->pad),
               "field width: drm_asahi_gem_create.pad vs ntasi_kmd_uapi_gem_create.pad");

/* drm_asahi_gem_mmap_offset (asahi_drm.h:326-335) <-> ntasi_kmd_uapi_gem_mmap_offset (kmd_uapi.h:284-288). */
_Static_assert(sizeof(struct drm_asahi_gem_mmap_offset) == sizeof(struct ntasi_kmd_uapi_gem_mmap_offset),
               "sizeof: drm_asahi_gem_mmap_offset vs ntasi_kmd_uapi_gem_mmap_offset");
_Static_assert(offsetof(struct drm_asahi_gem_mmap_offset, handle) == offsetof(struct ntasi_kmd_uapi_gem_mmap_offset, handle),
               "offsetof: drm_asahi_gem_mmap_offset.handle vs ntasi_kmd_uapi_gem_mmap_offset.handle");
_Static_assert(sizeof(((struct drm_asahi_gem_mmap_offset *)0)->handle) == sizeof(((struct ntasi_kmd_uapi_gem_mmap_offset *)0)->handle),
               "field width: drm_asahi_gem_mmap_offset.handle vs ntasi_kmd_uapi_gem_mmap_offset.handle");
_Static_assert(offsetof(struct drm_asahi_gem_mmap_offset, flags) == offsetof(struct ntasi_kmd_uapi_gem_mmap_offset, flags),
               "offsetof: drm_asahi_gem_mmap_offset.flags vs ntasi_kmd_uapi_gem_mmap_offset.flags");
_Static_assert(sizeof(((struct drm_asahi_gem_mmap_offset *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_gem_mmap_offset *)0)->flags),
               "field width: drm_asahi_gem_mmap_offset.flags vs ntasi_kmd_uapi_gem_mmap_offset.flags");
_Static_assert(offsetof(struct drm_asahi_gem_mmap_offset, offset) == offsetof(struct ntasi_kmd_uapi_gem_mmap_offset, offset),
               "offsetof: drm_asahi_gem_mmap_offset.offset vs ntasi_kmd_uapi_gem_mmap_offset.offset");
_Static_assert(sizeof(((struct drm_asahi_gem_mmap_offset *)0)->offset) == sizeof(((struct ntasi_kmd_uapi_gem_mmap_offset *)0)->offset),
               "field width: drm_asahi_gem_mmap_offset.offset vs ntasi_kmd_uapi_gem_mmap_offset.offset");

/* drm_asahi_gem_bind_op (asahi_drm.h:366-399) <-> ntasi_kmd_uapi_gem_bind_op (kmd_uapi.h:304-310). */
_Static_assert(sizeof(struct drm_asahi_gem_bind_op) == sizeof(struct ntasi_kmd_uapi_gem_bind_op),
               "sizeof: drm_asahi_gem_bind_op vs ntasi_kmd_uapi_gem_bind_op");
_Static_assert(offsetof(struct drm_asahi_gem_bind_op, flags) == offsetof(struct ntasi_kmd_uapi_gem_bind_op, flags),
               "offsetof: drm_asahi_gem_bind_op.flags vs ntasi_kmd_uapi_gem_bind_op.flags");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_op *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_gem_bind_op *)0)->flags),
               "field width: drm_asahi_gem_bind_op.flags vs ntasi_kmd_uapi_gem_bind_op.flags");
_Static_assert(offsetof(struct drm_asahi_gem_bind_op, handle) == offsetof(struct ntasi_kmd_uapi_gem_bind_op, handle),
               "offsetof: drm_asahi_gem_bind_op.handle vs ntasi_kmd_uapi_gem_bind_op.handle");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_op *)0)->handle) == sizeof(((struct ntasi_kmd_uapi_gem_bind_op *)0)->handle),
               "field width: drm_asahi_gem_bind_op.handle vs ntasi_kmd_uapi_gem_bind_op.handle");
_Static_assert(offsetof(struct drm_asahi_gem_bind_op, offset) == offsetof(struct ntasi_kmd_uapi_gem_bind_op, offset),
               "offsetof: drm_asahi_gem_bind_op.offset vs ntasi_kmd_uapi_gem_bind_op.offset");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_op *)0)->offset) == sizeof(((struct ntasi_kmd_uapi_gem_bind_op *)0)->offset),
               "field width: drm_asahi_gem_bind_op.offset vs ntasi_kmd_uapi_gem_bind_op.offset");
_Static_assert(offsetof(struct drm_asahi_gem_bind_op, range) == offsetof(struct ntasi_kmd_uapi_gem_bind_op, range),
               "offsetof: drm_asahi_gem_bind_op.range vs ntasi_kmd_uapi_gem_bind_op.range");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_op *)0)->range) == sizeof(((struct ntasi_kmd_uapi_gem_bind_op *)0)->range),
               "field width: drm_asahi_gem_bind_op.range vs ntasi_kmd_uapi_gem_bind_op.range");
_Static_assert(offsetof(struct drm_asahi_gem_bind_op, addr) == offsetof(struct ntasi_kmd_uapi_gem_bind_op, addr),
               "offsetof: drm_asahi_gem_bind_op.addr vs ntasi_kmd_uapi_gem_bind_op.addr");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_op *)0)->addr) == sizeof(((struct ntasi_kmd_uapi_gem_bind_op *)0)->addr),
               "field width: drm_asahi_gem_bind_op.addr vs ntasi_kmd_uapi_gem_bind_op.addr");

/* drm_asahi_vm_bind (asahi_drm.h:405-426) <-> ntasi_kmd_uapi_vm_bind (kmd_uapi.h:321-327). */
_Static_assert(sizeof(struct drm_asahi_vm_bind) == sizeof(struct ntasi_kmd_uapi_vm_bind),
               "sizeof: drm_asahi_vm_bind vs ntasi_kmd_uapi_vm_bind");
_Static_assert(offsetof(struct drm_asahi_vm_bind, vm_id) == offsetof(struct ntasi_kmd_uapi_vm_bind, vm_id),
               "offsetof: drm_asahi_vm_bind.vm_id vs ntasi_kmd_uapi_vm_bind.vm_id");
_Static_assert(sizeof(((struct drm_asahi_vm_bind *)0)->vm_id) == sizeof(((struct ntasi_kmd_uapi_vm_bind *)0)->vm_id),
               "field width: drm_asahi_vm_bind.vm_id vs ntasi_kmd_uapi_vm_bind.vm_id");
_Static_assert(offsetof(struct drm_asahi_vm_bind, num_binds) == offsetof(struct ntasi_kmd_uapi_vm_bind, num_binds),
               "offsetof: drm_asahi_vm_bind.num_binds vs ntasi_kmd_uapi_vm_bind.num_binds");
_Static_assert(sizeof(((struct drm_asahi_vm_bind *)0)->num_binds) == sizeof(((struct ntasi_kmd_uapi_vm_bind *)0)->num_binds),
               "field width: drm_asahi_vm_bind.num_binds vs ntasi_kmd_uapi_vm_bind.num_binds");
_Static_assert(offsetof(struct drm_asahi_vm_bind, stride) == offsetof(struct ntasi_kmd_uapi_vm_bind, stride),
               "offsetof: drm_asahi_vm_bind.stride vs ntasi_kmd_uapi_vm_bind.stride");
_Static_assert(sizeof(((struct drm_asahi_vm_bind *)0)->stride) == sizeof(((struct ntasi_kmd_uapi_vm_bind *)0)->stride),
               "field width: drm_asahi_vm_bind.stride vs ntasi_kmd_uapi_vm_bind.stride");
_Static_assert(offsetof(struct drm_asahi_vm_bind, pad) == offsetof(struct ntasi_kmd_uapi_vm_bind, pad),
               "offsetof: drm_asahi_vm_bind.pad vs ntasi_kmd_uapi_vm_bind.pad");
_Static_assert(sizeof(((struct drm_asahi_vm_bind *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_vm_bind *)0)->pad),
               "field width: drm_asahi_vm_bind.pad vs ntasi_kmd_uapi_vm_bind.pad");
_Static_assert(offsetof(struct drm_asahi_vm_bind, userptr) == offsetof(struct ntasi_kmd_uapi_vm_bind, userptr),
               "offsetof: drm_asahi_vm_bind.userptr vs ntasi_kmd_uapi_vm_bind.userptr");
_Static_assert(sizeof(((struct drm_asahi_vm_bind *)0)->userptr) == sizeof(((struct ntasi_kmd_uapi_vm_bind *)0)->userptr),
               "field width: drm_asahi_vm_bind.userptr vs ntasi_kmd_uapi_vm_bind.userptr");

/* drm_asahi_gem_bind_object (asahi_drm.h:454-478) <-> ntasi_kmd_uapi_gem_bind_object (kmd_uapi.h:347-356). */
_Static_assert(sizeof(struct drm_asahi_gem_bind_object) == sizeof(struct ntasi_kmd_uapi_gem_bind_object),
               "sizeof: drm_asahi_gem_bind_object vs ntasi_kmd_uapi_gem_bind_object");
_Static_assert(offsetof(struct drm_asahi_gem_bind_object, op) == offsetof(struct ntasi_kmd_uapi_gem_bind_object, op),
               "offsetof: drm_asahi_gem_bind_object.op vs ntasi_kmd_uapi_gem_bind_object.op");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_object *)0)->op) == sizeof(((struct ntasi_kmd_uapi_gem_bind_object *)0)->op),
               "field width: drm_asahi_gem_bind_object.op vs ntasi_kmd_uapi_gem_bind_object.op");
_Static_assert(offsetof(struct drm_asahi_gem_bind_object, flags) == offsetof(struct ntasi_kmd_uapi_gem_bind_object, flags),
               "offsetof: drm_asahi_gem_bind_object.flags vs ntasi_kmd_uapi_gem_bind_object.flags");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_object *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_gem_bind_object *)0)->flags),
               "field width: drm_asahi_gem_bind_object.flags vs ntasi_kmd_uapi_gem_bind_object.flags");
_Static_assert(offsetof(struct drm_asahi_gem_bind_object, handle) == offsetof(struct ntasi_kmd_uapi_gem_bind_object, handle),
               "offsetof: drm_asahi_gem_bind_object.handle vs ntasi_kmd_uapi_gem_bind_object.handle");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_object *)0)->handle) == sizeof(((struct ntasi_kmd_uapi_gem_bind_object *)0)->handle),
               "field width: drm_asahi_gem_bind_object.handle vs ntasi_kmd_uapi_gem_bind_object.handle");
_Static_assert(offsetof(struct drm_asahi_gem_bind_object, vm_id) == offsetof(struct ntasi_kmd_uapi_gem_bind_object, vm_id),
               "offsetof: drm_asahi_gem_bind_object.vm_id vs ntasi_kmd_uapi_gem_bind_object.vm_id");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_object *)0)->vm_id) == sizeof(((struct ntasi_kmd_uapi_gem_bind_object *)0)->vm_id),
               "field width: drm_asahi_gem_bind_object.vm_id vs ntasi_kmd_uapi_gem_bind_object.vm_id");
_Static_assert(offsetof(struct drm_asahi_gem_bind_object, offset) == offsetof(struct ntasi_kmd_uapi_gem_bind_object, offset),
               "offsetof: drm_asahi_gem_bind_object.offset vs ntasi_kmd_uapi_gem_bind_object.offset");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_object *)0)->offset) == sizeof(((struct ntasi_kmd_uapi_gem_bind_object *)0)->offset),
               "field width: drm_asahi_gem_bind_object.offset vs ntasi_kmd_uapi_gem_bind_object.offset");
_Static_assert(offsetof(struct drm_asahi_gem_bind_object, range) == offsetof(struct ntasi_kmd_uapi_gem_bind_object, range),
               "offsetof: drm_asahi_gem_bind_object.range vs ntasi_kmd_uapi_gem_bind_object.range");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_object *)0)->range) == sizeof(((struct ntasi_kmd_uapi_gem_bind_object *)0)->range),
               "field width: drm_asahi_gem_bind_object.range vs ntasi_kmd_uapi_gem_bind_object.range");
_Static_assert(offsetof(struct drm_asahi_gem_bind_object, object_handle) == offsetof(struct ntasi_kmd_uapi_gem_bind_object, object_handle),
               "offsetof: drm_asahi_gem_bind_object.object_handle vs ntasi_kmd_uapi_gem_bind_object.object_handle");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_object *)0)->object_handle) == sizeof(((struct ntasi_kmd_uapi_gem_bind_object *)0)->object_handle),
               "field width: drm_asahi_gem_bind_object.object_handle vs ntasi_kmd_uapi_gem_bind_object.object_handle");
_Static_assert(offsetof(struct drm_asahi_gem_bind_object, pad) == offsetof(struct ntasi_kmd_uapi_gem_bind_object, pad),
               "offsetof: drm_asahi_gem_bind_object.pad vs ntasi_kmd_uapi_gem_bind_object.pad");
_Static_assert(sizeof(((struct drm_asahi_gem_bind_object *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_gem_bind_object *)0)->pad),
               "field width: drm_asahi_gem_bind_object.pad vs ntasi_kmd_uapi_gem_bind_object.pad");

/* drm_asahi_queue_create (asahi_drm.h:557-585) <-> ntasi_kmd_uapi_queue_create (kmd_uapi.h:387-393). */
_Static_assert(sizeof(struct drm_asahi_queue_create) == sizeof(struct ntasi_kmd_uapi_queue_create),
               "sizeof: drm_asahi_queue_create vs ntasi_kmd_uapi_queue_create");
_Static_assert(offsetof(struct drm_asahi_queue_create, flags) == offsetof(struct ntasi_kmd_uapi_queue_create, flags),
               "offsetof: drm_asahi_queue_create.flags vs ntasi_kmd_uapi_queue_create.flags");
_Static_assert(sizeof(((struct drm_asahi_queue_create *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_queue_create *)0)->flags),
               "field width: drm_asahi_queue_create.flags vs ntasi_kmd_uapi_queue_create.flags");
_Static_assert(offsetof(struct drm_asahi_queue_create, vm_id) == offsetof(struct ntasi_kmd_uapi_queue_create, vm_id),
               "offsetof: drm_asahi_queue_create.vm_id vs ntasi_kmd_uapi_queue_create.vm_id");
_Static_assert(sizeof(((struct drm_asahi_queue_create *)0)->vm_id) == sizeof(((struct ntasi_kmd_uapi_queue_create *)0)->vm_id),
               "field width: drm_asahi_queue_create.vm_id vs ntasi_kmd_uapi_queue_create.vm_id");
_Static_assert(offsetof(struct drm_asahi_queue_create, priority) == offsetof(struct ntasi_kmd_uapi_queue_create, priority),
               "offsetof: drm_asahi_queue_create.priority vs ntasi_kmd_uapi_queue_create.priority");
_Static_assert(sizeof(((struct drm_asahi_queue_create *)0)->priority) == sizeof(((struct ntasi_kmd_uapi_queue_create *)0)->priority),
               "field width: drm_asahi_queue_create.priority vs ntasi_kmd_uapi_queue_create.priority");
_Static_assert(offsetof(struct drm_asahi_queue_create, queue_id) == offsetof(struct ntasi_kmd_uapi_queue_create, queue_id),
               "offsetof: drm_asahi_queue_create.queue_id vs ntasi_kmd_uapi_queue_create.queue_id");
_Static_assert(sizeof(((struct drm_asahi_queue_create *)0)->queue_id) == sizeof(((struct ntasi_kmd_uapi_queue_create *)0)->queue_id),
               "field width: drm_asahi_queue_create.queue_id vs ntasi_kmd_uapi_queue_create.queue_id");
_Static_assert(offsetof(struct drm_asahi_queue_create, usc_exec_base) == offsetof(struct ntasi_kmd_uapi_queue_create, usc_exec_base),
               "offsetof: drm_asahi_queue_create.usc_exec_base vs ntasi_kmd_uapi_queue_create.usc_exec_base");
_Static_assert(sizeof(((struct drm_asahi_queue_create *)0)->usc_exec_base) == sizeof(((struct ntasi_kmd_uapi_queue_create *)0)->usc_exec_base),
               "field width: drm_asahi_queue_create.usc_exec_base vs ntasi_kmd_uapi_queue_create.usc_exec_base");

/* drm_asahi_queue_destroy (asahi_drm.h:591-597) <-> ntasi_kmd_uapi_queue_destroy (kmd_uapi.h:402-405). */
_Static_assert(sizeof(struct drm_asahi_queue_destroy) == sizeof(struct ntasi_kmd_uapi_queue_destroy),
               "sizeof: drm_asahi_queue_destroy vs ntasi_kmd_uapi_queue_destroy");
_Static_assert(offsetof(struct drm_asahi_queue_destroy, queue_id) == offsetof(struct ntasi_kmd_uapi_queue_destroy, queue_id),
               "offsetof: drm_asahi_queue_destroy.queue_id vs ntasi_kmd_uapi_queue_destroy.queue_id");
_Static_assert(sizeof(((struct drm_asahi_queue_destroy *)0)->queue_id) == sizeof(((struct ntasi_kmd_uapi_queue_destroy *)0)->queue_id),
               "field width: drm_asahi_queue_destroy.queue_id vs ntasi_kmd_uapi_queue_destroy.queue_id");
_Static_assert(offsetof(struct drm_asahi_queue_destroy, pad) == offsetof(struct ntasi_kmd_uapi_queue_destroy, pad),
               "offsetof: drm_asahi_queue_destroy.pad vs ntasi_kmd_uapi_queue_destroy.pad");
_Static_assert(sizeof(((struct drm_asahi_queue_destroy *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_queue_destroy *)0)->pad),
               "field width: drm_asahi_queue_destroy.pad vs ntasi_kmd_uapi_queue_destroy.pad");

/* drm_asahi_sync (asahi_drm.h:613-622) <-> ntasi_kmd_uapi_sync (kmd_uapi.h:418-422). */
_Static_assert(sizeof(struct drm_asahi_sync) == sizeof(struct ntasi_kmd_uapi_sync),
               "sizeof: drm_asahi_sync vs ntasi_kmd_uapi_sync");
_Static_assert(offsetof(struct drm_asahi_sync, sync_type) == offsetof(struct ntasi_kmd_uapi_sync, sync_type),
               "offsetof: drm_asahi_sync.sync_type vs ntasi_kmd_uapi_sync.sync_type");
_Static_assert(sizeof(((struct drm_asahi_sync *)0)->sync_type) == sizeof(((struct ntasi_kmd_uapi_sync *)0)->sync_type),
               "field width: drm_asahi_sync.sync_type vs ntasi_kmd_uapi_sync.sync_type");
_Static_assert(offsetof(struct drm_asahi_sync, handle) == offsetof(struct ntasi_kmd_uapi_sync, handle),
               "offsetof: drm_asahi_sync.handle vs ntasi_kmd_uapi_sync.handle");
_Static_assert(sizeof(((struct drm_asahi_sync *)0)->handle) == sizeof(((struct ntasi_kmd_uapi_sync *)0)->handle),
               "field width: drm_asahi_sync.handle vs ntasi_kmd_uapi_sync.handle");
_Static_assert(offsetof(struct drm_asahi_sync, timeline_value) == offsetof(struct ntasi_kmd_uapi_sync, timeline_value),
               "offsetof: drm_asahi_sync.timeline_value vs ntasi_kmd_uapi_sync.timeline_value");
_Static_assert(sizeof(((struct drm_asahi_sync *)0)->timeline_value) == sizeof(((struct ntasi_kmd_uapi_sync *)0)->timeline_value),
               "field width: drm_asahi_sync.timeline_value vs ntasi_kmd_uapi_sync.timeline_value");

/* drm_asahi_cmd_header (asahi_drm.h:639-689) <-> ntasi_kmd_uapi_cmd_header (kmd_uapi.h:437-442). */
_Static_assert(sizeof(struct drm_asahi_cmd_header) == sizeof(struct ntasi_kmd_uapi_cmd_header),
               "sizeof: drm_asahi_cmd_header vs ntasi_kmd_uapi_cmd_header");
_Static_assert(offsetof(struct drm_asahi_cmd_header, cmd_type) == offsetof(struct ntasi_kmd_uapi_cmd_header, cmd_type),
               "offsetof: drm_asahi_cmd_header.cmd_type vs ntasi_kmd_uapi_cmd_header.cmd_type");
_Static_assert(sizeof(((struct drm_asahi_cmd_header *)0)->cmd_type) == sizeof(((struct ntasi_kmd_uapi_cmd_header *)0)->cmd_type),
               "field width: drm_asahi_cmd_header.cmd_type vs ntasi_kmd_uapi_cmd_header.cmd_type");
_Static_assert(offsetof(struct drm_asahi_cmd_header, size) == offsetof(struct ntasi_kmd_uapi_cmd_header, size),
               "offsetof: drm_asahi_cmd_header.size vs ntasi_kmd_uapi_cmd_header.size");
_Static_assert(sizeof(((struct drm_asahi_cmd_header *)0)->size) == sizeof(((struct ntasi_kmd_uapi_cmd_header *)0)->size),
               "field width: drm_asahi_cmd_header.size vs ntasi_kmd_uapi_cmd_header.size");
_Static_assert(offsetof(struct drm_asahi_cmd_header, vdm_barrier) == offsetof(struct ntasi_kmd_uapi_cmd_header, vdm_barrier),
               "offsetof: drm_asahi_cmd_header.vdm_barrier vs ntasi_kmd_uapi_cmd_header.vdm_barrier");
_Static_assert(sizeof(((struct drm_asahi_cmd_header *)0)->vdm_barrier) == sizeof(((struct ntasi_kmd_uapi_cmd_header *)0)->vdm_barrier),
               "field width: drm_asahi_cmd_header.vdm_barrier vs ntasi_kmd_uapi_cmd_header.vdm_barrier");
_Static_assert(offsetof(struct drm_asahi_cmd_header, cdm_barrier) == offsetof(struct ntasi_kmd_uapi_cmd_header, cdm_barrier),
               "offsetof: drm_asahi_cmd_header.cdm_barrier vs ntasi_kmd_uapi_cmd_header.cdm_barrier");
_Static_assert(sizeof(((struct drm_asahi_cmd_header *)0)->cdm_barrier) == sizeof(((struct ntasi_kmd_uapi_cmd_header *)0)->cdm_barrier),
               "field width: drm_asahi_cmd_header.cdm_barrier vs ntasi_kmd_uapi_cmd_header.cdm_barrier");

/* drm_asahi_submit (asahi_drm.h:694-742) <-> ntasi_kmd_uapi_submit (kmd_uapi.h:450-459). */
_Static_assert(sizeof(struct drm_asahi_submit) == sizeof(struct ntasi_kmd_uapi_submit),
               "sizeof: drm_asahi_submit vs ntasi_kmd_uapi_submit");
_Static_assert(offsetof(struct drm_asahi_submit, syncs) == offsetof(struct ntasi_kmd_uapi_submit, syncs),
               "offsetof: drm_asahi_submit.syncs vs ntasi_kmd_uapi_submit.syncs");
_Static_assert(sizeof(((struct drm_asahi_submit *)0)->syncs) == sizeof(((struct ntasi_kmd_uapi_submit *)0)->syncs),
               "field width: drm_asahi_submit.syncs vs ntasi_kmd_uapi_submit.syncs");
_Static_assert(offsetof(struct drm_asahi_submit, cmdbuf) == offsetof(struct ntasi_kmd_uapi_submit, cmdbuf),
               "offsetof: drm_asahi_submit.cmdbuf vs ntasi_kmd_uapi_submit.cmdbuf");
_Static_assert(sizeof(((struct drm_asahi_submit *)0)->cmdbuf) == sizeof(((struct ntasi_kmd_uapi_submit *)0)->cmdbuf),
               "field width: drm_asahi_submit.cmdbuf vs ntasi_kmd_uapi_submit.cmdbuf");
_Static_assert(offsetof(struct drm_asahi_submit, flags) == offsetof(struct ntasi_kmd_uapi_submit, flags),
               "offsetof: drm_asahi_submit.flags vs ntasi_kmd_uapi_submit.flags");
_Static_assert(sizeof(((struct drm_asahi_submit *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_submit *)0)->flags),
               "field width: drm_asahi_submit.flags vs ntasi_kmd_uapi_submit.flags");
_Static_assert(offsetof(struct drm_asahi_submit, queue_id) == offsetof(struct ntasi_kmd_uapi_submit, queue_id),
               "offsetof: drm_asahi_submit.queue_id vs ntasi_kmd_uapi_submit.queue_id");
_Static_assert(sizeof(((struct drm_asahi_submit *)0)->queue_id) == sizeof(((struct ntasi_kmd_uapi_submit *)0)->queue_id),
               "field width: drm_asahi_submit.queue_id vs ntasi_kmd_uapi_submit.queue_id");
_Static_assert(offsetof(struct drm_asahi_submit, in_sync_count) == offsetof(struct ntasi_kmd_uapi_submit, in_sync_count),
               "offsetof: drm_asahi_submit.in_sync_count vs ntasi_kmd_uapi_submit.in_sync_count");
_Static_assert(sizeof(((struct drm_asahi_submit *)0)->in_sync_count) == sizeof(((struct ntasi_kmd_uapi_submit *)0)->in_sync_count),
               "field width: drm_asahi_submit.in_sync_count vs ntasi_kmd_uapi_submit.in_sync_count");
_Static_assert(offsetof(struct drm_asahi_submit, out_sync_count) == offsetof(struct ntasi_kmd_uapi_submit, out_sync_count),
               "offsetof: drm_asahi_submit.out_sync_count vs ntasi_kmd_uapi_submit.out_sync_count");
_Static_assert(sizeof(((struct drm_asahi_submit *)0)->out_sync_count) == sizeof(((struct ntasi_kmd_uapi_submit *)0)->out_sync_count),
               "field width: drm_asahi_submit.out_sync_count vs ntasi_kmd_uapi_submit.out_sync_count");
_Static_assert(offsetof(struct drm_asahi_submit, cmdbuf_size) == offsetof(struct ntasi_kmd_uapi_submit, cmdbuf_size),
               "offsetof: drm_asahi_submit.cmdbuf_size vs ntasi_kmd_uapi_submit.cmdbuf_size");
_Static_assert(sizeof(((struct drm_asahi_submit *)0)->cmdbuf_size) == sizeof(((struct ntasi_kmd_uapi_submit *)0)->cmdbuf_size),
               "field width: drm_asahi_submit.cmdbuf_size vs ntasi_kmd_uapi_submit.cmdbuf_size");
_Static_assert(offsetof(struct drm_asahi_submit, pad) == offsetof(struct ntasi_kmd_uapi_submit, pad),
               "offsetof: drm_asahi_submit.pad vs ntasi_kmd_uapi_submit.pad");
_Static_assert(sizeof(((struct drm_asahi_submit *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_submit *)0)->pad),
               "field width: drm_asahi_submit.pad vs ntasi_kmd_uapi_submit.pad");

/* drm_asahi_get_time (asahi_drm.h:1152-1158) <-> ntasi_kmd_uapi_get_time (kmd_uapi.h:471-474). */
_Static_assert(sizeof(struct drm_asahi_get_time) == sizeof(struct ntasi_kmd_uapi_get_time),
               "sizeof: drm_asahi_get_time vs ntasi_kmd_uapi_get_time");
_Static_assert(offsetof(struct drm_asahi_get_time, flags) == offsetof(struct ntasi_kmd_uapi_get_time, flags),
               "offsetof: drm_asahi_get_time.flags vs ntasi_kmd_uapi_get_time.flags");
_Static_assert(sizeof(((struct drm_asahi_get_time *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_get_time *)0)->flags),
               "field width: drm_asahi_get_time.flags vs ntasi_kmd_uapi_get_time.flags");
_Static_assert(offsetof(struct drm_asahi_get_time, gpu_timestamp) == offsetof(struct ntasi_kmd_uapi_get_time, gpu_timestamp),
               "offsetof: drm_asahi_get_time.gpu_timestamp vs ntasi_kmd_uapi_get_time.gpu_timestamp");
_Static_assert(sizeof(((struct drm_asahi_get_time *)0)->gpu_timestamp) == sizeof(((struct ntasi_kmd_uapi_get_time *)0)->gpu_timestamp),
               "field width: drm_asahi_get_time.gpu_timestamp vs ntasi_kmd_uapi_get_time.gpu_timestamp");

/* ==========================================================================
 * PART 2: the 8 generic-DRM structs (drm.h: 7 syncobj + gem_close) vs
 * their ntasi_kmd_uapi_* mirrors (kmd_uapi.h PART 2, ext ids 11-20).
 * ids 21 (GEM_MMAP) / 22 (GEM_MUNMAP) are OUR DESIGN with no upstream
 * struct at all -- deliberately absent here, see README "NOT covered".
 * ========================================================================== */

/* drm_syncobj_create (drm.h:894-898) <-> ntasi_kmd_uapi_syncobj_create (kmd_uapi.h:649-652). */
_Static_assert(sizeof(struct drm_syncobj_create) == sizeof(struct ntasi_kmd_uapi_syncobj_create),
               "sizeof: drm_syncobj_create vs ntasi_kmd_uapi_syncobj_create");
_Static_assert(offsetof(struct drm_syncobj_create, handle) == offsetof(struct ntasi_kmd_uapi_syncobj_create, handle),
               "offsetof: drm_syncobj_create.handle vs ntasi_kmd_uapi_syncobj_create.handle");
_Static_assert(sizeof(((struct drm_syncobj_create *)0)->handle) == sizeof(((struct ntasi_kmd_uapi_syncobj_create *)0)->handle),
               "field width: drm_syncobj_create.handle vs ntasi_kmd_uapi_syncobj_create.handle");
_Static_assert(offsetof(struct drm_syncobj_create, flags) == offsetof(struct ntasi_kmd_uapi_syncobj_create, flags),
               "offsetof: drm_syncobj_create.flags vs ntasi_kmd_uapi_syncobj_create.flags");
_Static_assert(sizeof(((struct drm_syncobj_create *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_syncobj_create *)0)->flags),
               "field width: drm_syncobj_create.flags vs ntasi_kmd_uapi_syncobj_create.flags");

/* drm_syncobj_destroy (drm.h:900-903) <-> ntasi_kmd_uapi_syncobj_destroy (kmd_uapi.h:658-661). */
_Static_assert(sizeof(struct drm_syncobj_destroy) == sizeof(struct ntasi_kmd_uapi_syncobj_destroy),
               "sizeof: drm_syncobj_destroy vs ntasi_kmd_uapi_syncobj_destroy");
_Static_assert(offsetof(struct drm_syncobj_destroy, handle) == offsetof(struct ntasi_kmd_uapi_syncobj_destroy, handle),
               "offsetof: drm_syncobj_destroy.handle vs ntasi_kmd_uapi_syncobj_destroy.handle");
_Static_assert(sizeof(((struct drm_syncobj_destroy *)0)->handle) == sizeof(((struct ntasi_kmd_uapi_syncobj_destroy *)0)->handle),
               "field width: drm_syncobj_destroy.handle vs ntasi_kmd_uapi_syncobj_destroy.handle");
_Static_assert(offsetof(struct drm_syncobj_destroy, pad) == offsetof(struct ntasi_kmd_uapi_syncobj_destroy, pad),
               "offsetof: drm_syncobj_destroy.pad vs ntasi_kmd_uapi_syncobj_destroy.pad");
_Static_assert(sizeof(((struct drm_syncobj_destroy *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_syncobj_destroy *)0)->pad),
               "field width: drm_syncobj_destroy.pad vs ntasi_kmd_uapi_syncobj_destroy.pad");

/* drm_syncobj_array (drm.h:988-992) <-> ntasi_kmd_uapi_syncobj_array (kmd_uapi.h:669-673). */
_Static_assert(sizeof(struct drm_syncobj_array) == sizeof(struct ntasi_kmd_uapi_syncobj_array),
               "sizeof: drm_syncobj_array vs ntasi_kmd_uapi_syncobj_array");
_Static_assert(offsetof(struct drm_syncobj_array, handles) == offsetof(struct ntasi_kmd_uapi_syncobj_array, handles),
               "offsetof: drm_syncobj_array.handles vs ntasi_kmd_uapi_syncobj_array.handles");
_Static_assert(sizeof(((struct drm_syncobj_array *)0)->handles) == sizeof(((struct ntasi_kmd_uapi_syncobj_array *)0)->handles),
               "field width: drm_syncobj_array.handles vs ntasi_kmd_uapi_syncobj_array.handles");
_Static_assert(offsetof(struct drm_syncobj_array, count_handles) == offsetof(struct ntasi_kmd_uapi_syncobj_array, count_handles),
               "offsetof: drm_syncobj_array.count_handles vs ntasi_kmd_uapi_syncobj_array.count_handles");
_Static_assert(sizeof(((struct drm_syncobj_array *)0)->count_handles) == sizeof(((struct ntasi_kmd_uapi_syncobj_array *)0)->count_handles),
               "field width: drm_syncobj_array.count_handles vs ntasi_kmd_uapi_syncobj_array.count_handles");
_Static_assert(offsetof(struct drm_syncobj_array, pad) == offsetof(struct ntasi_kmd_uapi_syncobj_array, pad),
               "offsetof: drm_syncobj_array.pad vs ntasi_kmd_uapi_syncobj_array.pad");
_Static_assert(sizeof(((struct drm_syncobj_array *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_syncobj_array *)0)->pad),
               "field width: drm_syncobj_array.pad vs ntasi_kmd_uapi_syncobj_array.pad");

/* drm_syncobj_wait (drm.h:924-944) <-> ntasi_kmd_uapi_syncobj_wait (kmd_uapi.h:687-695). */
_Static_assert(sizeof(struct drm_syncobj_wait) == sizeof(struct ntasi_kmd_uapi_syncobj_wait),
               "sizeof: drm_syncobj_wait vs ntasi_kmd_uapi_syncobj_wait");
_Static_assert(offsetof(struct drm_syncobj_wait, handles) == offsetof(struct ntasi_kmd_uapi_syncobj_wait, handles),
               "offsetof: drm_syncobj_wait.handles vs ntasi_kmd_uapi_syncobj_wait.handles");
_Static_assert(sizeof(((struct drm_syncobj_wait *)0)->handles) == sizeof(((struct ntasi_kmd_uapi_syncobj_wait *)0)->handles),
               "field width: drm_syncobj_wait.handles vs ntasi_kmd_uapi_syncobj_wait.handles");
_Static_assert(offsetof(struct drm_syncobj_wait, timeout_nsec) == offsetof(struct ntasi_kmd_uapi_syncobj_wait, timeout_nsec),
               "offsetof: drm_syncobj_wait.timeout_nsec vs ntasi_kmd_uapi_syncobj_wait.timeout_nsec");
_Static_assert(sizeof(((struct drm_syncobj_wait *)0)->timeout_nsec) == sizeof(((struct ntasi_kmd_uapi_syncobj_wait *)0)->timeout_nsec),
               "field width: drm_syncobj_wait.timeout_nsec vs ntasi_kmd_uapi_syncobj_wait.timeout_nsec");
_Static_assert(offsetof(struct drm_syncobj_wait, count_handles) == offsetof(struct ntasi_kmd_uapi_syncobj_wait, count_handles),
               "offsetof: drm_syncobj_wait.count_handles vs ntasi_kmd_uapi_syncobj_wait.count_handles");
_Static_assert(sizeof(((struct drm_syncobj_wait *)0)->count_handles) == sizeof(((struct ntasi_kmd_uapi_syncobj_wait *)0)->count_handles),
               "field width: drm_syncobj_wait.count_handles vs ntasi_kmd_uapi_syncobj_wait.count_handles");
_Static_assert(offsetof(struct drm_syncobj_wait, flags) == offsetof(struct ntasi_kmd_uapi_syncobj_wait, flags),
               "offsetof: drm_syncobj_wait.flags vs ntasi_kmd_uapi_syncobj_wait.flags");
_Static_assert(sizeof(((struct drm_syncobj_wait *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_syncobj_wait *)0)->flags),
               "field width: drm_syncobj_wait.flags vs ntasi_kmd_uapi_syncobj_wait.flags");
_Static_assert(offsetof(struct drm_syncobj_wait, first_signaled) == offsetof(struct ntasi_kmd_uapi_syncobj_wait, first_signaled),
               "offsetof: drm_syncobj_wait.first_signaled vs ntasi_kmd_uapi_syncobj_wait.first_signaled");
_Static_assert(sizeof(((struct drm_syncobj_wait *)0)->first_signaled) == sizeof(((struct ntasi_kmd_uapi_syncobj_wait *)0)->first_signaled),
               "field width: drm_syncobj_wait.first_signaled vs ntasi_kmd_uapi_syncobj_wait.first_signaled");
_Static_assert(offsetof(struct drm_syncobj_wait, pad) == offsetof(struct ntasi_kmd_uapi_syncobj_wait, pad),
               "offsetof: drm_syncobj_wait.pad vs ntasi_kmd_uapi_syncobj_wait.pad");
_Static_assert(sizeof(((struct drm_syncobj_wait *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_syncobj_wait *)0)->pad),
               "field width: drm_syncobj_wait.pad vs ntasi_kmd_uapi_syncobj_wait.pad");
_Static_assert(offsetof(struct drm_syncobj_wait, deadline_nsec) == offsetof(struct ntasi_kmd_uapi_syncobj_wait, deadline_nsec),
               "offsetof: drm_syncobj_wait.deadline_nsec vs ntasi_kmd_uapi_syncobj_wait.deadline_nsec");
_Static_assert(sizeof(((struct drm_syncobj_wait *)0)->deadline_nsec) == sizeof(((struct ntasi_kmd_uapi_syncobj_wait *)0)->deadline_nsec),
               "field width: drm_syncobj_wait.deadline_nsec vs ntasi_kmd_uapi_syncobj_wait.deadline_nsec");

/* drm_syncobj_timeline_wait (drm.h:946-964) <-> ntasi_kmd_uapi_syncobj_timeline_wait (kmd_uapi.h:707-716). */
_Static_assert(sizeof(struct drm_syncobj_timeline_wait) == sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait),
               "sizeof: drm_syncobj_timeline_wait vs ntasi_kmd_uapi_syncobj_timeline_wait");
_Static_assert(offsetof(struct drm_syncobj_timeline_wait, handles) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, handles),
               "offsetof: drm_syncobj_timeline_wait.handles vs ntasi_kmd_uapi_syncobj_timeline_wait.handles");
_Static_assert(sizeof(((struct drm_syncobj_timeline_wait *)0)->handles) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_wait *)0)->handles),
               "field width: drm_syncobj_timeline_wait.handles vs ntasi_kmd_uapi_syncobj_timeline_wait.handles");
_Static_assert(offsetof(struct drm_syncobj_timeline_wait, points) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, points),
               "offsetof: drm_syncobj_timeline_wait.points vs ntasi_kmd_uapi_syncobj_timeline_wait.points");
_Static_assert(sizeof(((struct drm_syncobj_timeline_wait *)0)->points) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_wait *)0)->points),
               "field width: drm_syncobj_timeline_wait.points vs ntasi_kmd_uapi_syncobj_timeline_wait.points");
_Static_assert(offsetof(struct drm_syncobj_timeline_wait, timeout_nsec) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, timeout_nsec),
               "offsetof: drm_syncobj_timeline_wait.timeout_nsec vs ntasi_kmd_uapi_syncobj_timeline_wait.timeout_nsec");
_Static_assert(sizeof(((struct drm_syncobj_timeline_wait *)0)->timeout_nsec) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_wait *)0)->timeout_nsec),
               "field width: drm_syncobj_timeline_wait.timeout_nsec vs ntasi_kmd_uapi_syncobj_timeline_wait.timeout_nsec");
_Static_assert(offsetof(struct drm_syncobj_timeline_wait, count_handles) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, count_handles),
               "offsetof: drm_syncobj_timeline_wait.count_handles vs ntasi_kmd_uapi_syncobj_timeline_wait.count_handles");
_Static_assert(sizeof(((struct drm_syncobj_timeline_wait *)0)->count_handles) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_wait *)0)->count_handles),
               "field width: drm_syncobj_timeline_wait.count_handles vs ntasi_kmd_uapi_syncobj_timeline_wait.count_handles");
_Static_assert(offsetof(struct drm_syncobj_timeline_wait, flags) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, flags),
               "offsetof: drm_syncobj_timeline_wait.flags vs ntasi_kmd_uapi_syncobj_timeline_wait.flags");
_Static_assert(sizeof(((struct drm_syncobj_timeline_wait *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_wait *)0)->flags),
               "field width: drm_syncobj_timeline_wait.flags vs ntasi_kmd_uapi_syncobj_timeline_wait.flags");
_Static_assert(offsetof(struct drm_syncobj_timeline_wait, first_signaled) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, first_signaled),
               "offsetof: drm_syncobj_timeline_wait.first_signaled vs ntasi_kmd_uapi_syncobj_timeline_wait.first_signaled");
_Static_assert(sizeof(((struct drm_syncobj_timeline_wait *)0)->first_signaled) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_wait *)0)->first_signaled),
               "field width: drm_syncobj_timeline_wait.first_signaled vs ntasi_kmd_uapi_syncobj_timeline_wait.first_signaled");
_Static_assert(offsetof(struct drm_syncobj_timeline_wait, pad) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, pad),
               "offsetof: drm_syncobj_timeline_wait.pad vs ntasi_kmd_uapi_syncobj_timeline_wait.pad");
_Static_assert(sizeof(((struct drm_syncobj_timeline_wait *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_wait *)0)->pad),
               "field width: drm_syncobj_timeline_wait.pad vs ntasi_kmd_uapi_syncobj_timeline_wait.pad");
_Static_assert(offsetof(struct drm_syncobj_timeline_wait, deadline_nsec) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, deadline_nsec),
               "offsetof: drm_syncobj_timeline_wait.deadline_nsec vs ntasi_kmd_uapi_syncobj_timeline_wait.deadline_nsec");
_Static_assert(sizeof(((struct drm_syncobj_timeline_wait *)0)->deadline_nsec) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_wait *)0)->deadline_nsec),
               "field width: drm_syncobj_timeline_wait.deadline_nsec vs ntasi_kmd_uapi_syncobj_timeline_wait.deadline_nsec");

/* drm_syncobj_timeline_array (drm.h:995-999) <-> ntasi_kmd_uapi_syncobj_timeline_array (kmd_uapi.h:731-736). */
_Static_assert(sizeof(struct drm_syncobj_timeline_array) == sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array),
               "sizeof: drm_syncobj_timeline_array vs ntasi_kmd_uapi_syncobj_timeline_array");
_Static_assert(offsetof(struct drm_syncobj_timeline_array, handles) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, handles),
               "offsetof: drm_syncobj_timeline_array.handles vs ntasi_kmd_uapi_syncobj_timeline_array.handles");
_Static_assert(sizeof(((struct drm_syncobj_timeline_array *)0)->handles) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_array *)0)->handles),
               "field width: drm_syncobj_timeline_array.handles vs ntasi_kmd_uapi_syncobj_timeline_array.handles");
_Static_assert(offsetof(struct drm_syncobj_timeline_array, points) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, points),
               "offsetof: drm_syncobj_timeline_array.points vs ntasi_kmd_uapi_syncobj_timeline_array.points");
_Static_assert(sizeof(((struct drm_syncobj_timeline_array *)0)->points) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_array *)0)->points),
               "field width: drm_syncobj_timeline_array.points vs ntasi_kmd_uapi_syncobj_timeline_array.points");
_Static_assert(offsetof(struct drm_syncobj_timeline_array, count_handles) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, count_handles),
               "offsetof: drm_syncobj_timeline_array.count_handles vs ntasi_kmd_uapi_syncobj_timeline_array.count_handles");
_Static_assert(sizeof(((struct drm_syncobj_timeline_array *)0)->count_handles) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_array *)0)->count_handles),
               "field width: drm_syncobj_timeline_array.count_handles vs ntasi_kmd_uapi_syncobj_timeline_array.count_handles");
_Static_assert(offsetof(struct drm_syncobj_timeline_array, flags) == offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, flags),
               "offsetof: drm_syncobj_timeline_array.flags vs ntasi_kmd_uapi_syncobj_timeline_array.flags");
_Static_assert(sizeof(((struct drm_syncobj_timeline_array *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_syncobj_timeline_array *)0)->flags),
               "field width: drm_syncobj_timeline_array.flags vs ntasi_kmd_uapi_syncobj_timeline_array.flags");

/* drm_syncobj_transfer (drm.h:915-922) <-> ntasi_kmd_uapi_syncobj_transfer (kmd_uapi.h:747-753). */
_Static_assert(sizeof(struct drm_syncobj_transfer) == sizeof(struct ntasi_kmd_uapi_syncobj_transfer),
               "sizeof: drm_syncobj_transfer vs ntasi_kmd_uapi_syncobj_transfer");
_Static_assert(offsetof(struct drm_syncobj_transfer, src_handle) == offsetof(struct ntasi_kmd_uapi_syncobj_transfer, src_handle),
               "offsetof: drm_syncobj_transfer.src_handle vs ntasi_kmd_uapi_syncobj_transfer.src_handle");
_Static_assert(sizeof(((struct drm_syncobj_transfer *)0)->src_handle) == sizeof(((struct ntasi_kmd_uapi_syncobj_transfer *)0)->src_handle),
               "field width: drm_syncobj_transfer.src_handle vs ntasi_kmd_uapi_syncobj_transfer.src_handle");
_Static_assert(offsetof(struct drm_syncobj_transfer, dst_handle) == offsetof(struct ntasi_kmd_uapi_syncobj_transfer, dst_handle),
               "offsetof: drm_syncobj_transfer.dst_handle vs ntasi_kmd_uapi_syncobj_transfer.dst_handle");
_Static_assert(sizeof(((struct drm_syncobj_transfer *)0)->dst_handle) == sizeof(((struct ntasi_kmd_uapi_syncobj_transfer *)0)->dst_handle),
               "field width: drm_syncobj_transfer.dst_handle vs ntasi_kmd_uapi_syncobj_transfer.dst_handle");
_Static_assert(offsetof(struct drm_syncobj_transfer, src_point) == offsetof(struct ntasi_kmd_uapi_syncobj_transfer, src_point),
               "offsetof: drm_syncobj_transfer.src_point vs ntasi_kmd_uapi_syncobj_transfer.src_point");
_Static_assert(sizeof(((struct drm_syncobj_transfer *)0)->src_point) == sizeof(((struct ntasi_kmd_uapi_syncobj_transfer *)0)->src_point),
               "field width: drm_syncobj_transfer.src_point vs ntasi_kmd_uapi_syncobj_transfer.src_point");
_Static_assert(offsetof(struct drm_syncobj_transfer, dst_point) == offsetof(struct ntasi_kmd_uapi_syncobj_transfer, dst_point),
               "offsetof: drm_syncobj_transfer.dst_point vs ntasi_kmd_uapi_syncobj_transfer.dst_point");
_Static_assert(sizeof(((struct drm_syncobj_transfer *)0)->dst_point) == sizeof(((struct ntasi_kmd_uapi_syncobj_transfer *)0)->dst_point),
               "field width: drm_syncobj_transfer.dst_point vs ntasi_kmd_uapi_syncobj_transfer.dst_point");
_Static_assert(offsetof(struct drm_syncobj_transfer, flags) == offsetof(struct ntasi_kmd_uapi_syncobj_transfer, flags),
               "offsetof: drm_syncobj_transfer.flags vs ntasi_kmd_uapi_syncobj_transfer.flags");
_Static_assert(sizeof(((struct drm_syncobj_transfer *)0)->flags) == sizeof(((struct ntasi_kmd_uapi_syncobj_transfer *)0)->flags),
               "field width: drm_syncobj_transfer.flags vs ntasi_kmd_uapi_syncobj_transfer.flags");
_Static_assert(offsetof(struct drm_syncobj_transfer, pad) == offsetof(struct ntasi_kmd_uapi_syncobj_transfer, pad),
               "offsetof: drm_syncobj_transfer.pad vs ntasi_kmd_uapi_syncobj_transfer.pad");
_Static_assert(sizeof(((struct drm_syncobj_transfer *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_syncobj_transfer *)0)->pad),
               "field width: drm_syncobj_transfer.pad vs ntasi_kmd_uapi_syncobj_transfer.pad");

/* drm_gem_close (drm.h:598-601) <-> ntasi_kmd_uapi_gem_close (kmd_uapi.h:769-772). */
_Static_assert(sizeof(struct drm_gem_close) == sizeof(struct ntasi_kmd_uapi_gem_close),
               "sizeof: drm_gem_close vs ntasi_kmd_uapi_gem_close");
_Static_assert(offsetof(struct drm_gem_close, handle) == offsetof(struct ntasi_kmd_uapi_gem_close, handle),
               "offsetof: drm_gem_close.handle vs ntasi_kmd_uapi_gem_close.handle");
_Static_assert(sizeof(((struct drm_gem_close *)0)->handle) == sizeof(((struct ntasi_kmd_uapi_gem_close *)0)->handle),
               "field width: drm_gem_close.handle vs ntasi_kmd_uapi_gem_close.handle");
_Static_assert(offsetof(struct drm_gem_close, pad) == offsetof(struct ntasi_kmd_uapi_gem_close, pad),
               "offsetof: drm_gem_close.pad vs ntasi_kmd_uapi_gem_close.pad");
_Static_assert(sizeof(((struct drm_gem_close *)0)->pad) == sizeof(((struct ntasi_kmd_uapi_gem_close *)0)->pad),
               "field width: drm_gem_close.pad vs ntasi_kmd_uapi_gem_close.pad");

/* -------------------------------------------------------------------------
 * Enum ordinals and flag/macro values. Struct layout alone doesn't catch a
 * flag BIT or an enum ORDINAL drifting (e.g. if DRM_ASAHI_BIND_WRITE were
 * ever renumbered upstream, gem_bind_op's layout would be untouched but
 * every existing binding would silently flip read/write permission) -- so
 * these are checked too, same "compare directly, no shared literal" rule.
 * ------------------------------------------------------------------------- */

/* enum drm_asahi_ioctl_id (asahi_drm.h:60-96) vs enum ntasi_kmd_uapi_ioctl_id
 * (kmd_uapi.h:164-176) -- ordinal AND declaration-order both matter here,
 * since ntasi_kmd_uapi_cmd_to_ctl() computes ioctl numbers from `id`
 * (kmd_uapi.c) and a reordering would silently misroute an ioctl to a
 * different command index without touching any struct layout at all. */
_Static_assert((int)DRM_ASAHI_GET_PARAMS == (int)NTASI_KMD_UAPI_GET_PARAMS, "id: GET_PARAMS");
_Static_assert((int)DRM_ASAHI_GET_TIME == (int)NTASI_KMD_UAPI_GET_TIME, "id: GET_TIME");
_Static_assert((int)DRM_ASAHI_VM_CREATE == (int)NTASI_KMD_UAPI_VM_CREATE, "id: VM_CREATE");
_Static_assert((int)DRM_ASAHI_VM_DESTROY == (int)NTASI_KMD_UAPI_VM_DESTROY, "id: VM_DESTROY");
_Static_assert((int)DRM_ASAHI_VM_BIND == (int)NTASI_KMD_UAPI_VM_BIND, "id: VM_BIND");
_Static_assert((int)DRM_ASAHI_GEM_CREATE == (int)NTASI_KMD_UAPI_GEM_CREATE, "id: GEM_CREATE");
_Static_assert((int)DRM_ASAHI_GEM_MMAP_OFFSET == (int)NTASI_KMD_UAPI_GEM_MMAP_OFFSET, "id: GEM_MMAP_OFFSET");
_Static_assert((int)DRM_ASAHI_GEM_BIND_OBJECT == (int)NTASI_KMD_UAPI_GEM_BIND_OBJECT, "id: GEM_BIND_OBJECT");
_Static_assert((int)DRM_ASAHI_QUEUE_CREATE == (int)NTASI_KMD_UAPI_QUEUE_CREATE, "id: QUEUE_CREATE");
_Static_assert((int)DRM_ASAHI_QUEUE_DESTROY == (int)NTASI_KMD_UAPI_QUEUE_DESTROY, "id: QUEUE_DESTROY");
_Static_assert((int)DRM_ASAHI_SUBMIT == (int)NTASI_KMD_UAPI_SUBMIT, "id: SUBMIT");

/* enum drm_asahi_feature (asahi_drm.h:202-216) */
_Static_assert((unsigned long long)DRM_ASAHI_FEATURE_SOFT_FAULTS == (unsigned long long)NTASI_KMD_UAPI_FEATURE_SOFT_FAULTS,
               "flag: FEATURE_SOFT_FAULTS");

/* enum drm_asahi_gem_flags (asahi_drm.h:285-298) */
_Static_assert((long)DRM_ASAHI_GEM_WRITEBACK == (long)NTASI_KMD_UAPI_GEM_WRITEBACK, "flag: GEM_WRITEBACK");
_Static_assert((long)DRM_ASAHI_GEM_VM_PRIVATE == (long)NTASI_KMD_UAPI_GEM_VM_PRIVATE, "flag: GEM_VM_PRIVATE");

/* enum drm_asahi_bind_flags (asahi_drm.h:340-361) */
_Static_assert((long)DRM_ASAHI_BIND_UNBIND == (long)NTASI_KMD_UAPI_BIND_UNBIND, "flag: BIND_UNBIND");
_Static_assert((long)DRM_ASAHI_BIND_READ == (long)NTASI_KMD_UAPI_BIND_READ, "flag: BIND_READ");
_Static_assert((long)DRM_ASAHI_BIND_WRITE == (long)NTASI_KMD_UAPI_BIND_WRITE, "flag: BIND_WRITE");
_Static_assert((long)DRM_ASAHI_BIND_SINGLE_PAGE == (long)NTASI_KMD_UAPI_BIND_SINGLE_PAGE, "flag: BIND_SINGLE_PAGE");

/* enum drm_asahi_bind_object_op (asahi_drm.h:431-437) */
_Static_assert((int)DRM_ASAHI_BIND_OBJECT_OP_BIND == (int)NTASI_KMD_UAPI_BIND_OBJECT_OP_BIND, "enum: BIND_OBJECT_OP_BIND");
_Static_assert((int)DRM_ASAHI_BIND_OBJECT_OP_UNBIND == (int)NTASI_KMD_UAPI_BIND_OBJECT_OP_UNBIND, "enum: BIND_OBJECT_OP_UNBIND");

/* enum drm_asahi_bind_object_flags (asahi_drm.h:442-448) */
_Static_assert((long)DRM_ASAHI_BIND_OBJECT_USAGE_TIMESTAMPS == (long)NTASI_KMD_UAPI_BIND_OBJECT_USAGE_TIMESTAMPS,
               "flag: BIND_OBJECT_USAGE_TIMESTAMPS");

/* enum drm_asahi_cmd_type (asahi_drm.h:483-522) */
_Static_assert((int)DRM_ASAHI_CMD_RENDER == (int)NTASI_KMD_UAPI_CMD_RENDER, "enum: CMD_RENDER");
_Static_assert((int)DRM_ASAHI_CMD_COMPUTE == (int)NTASI_KMD_UAPI_CMD_COMPUTE, "enum: CMD_COMPUTE");
_Static_assert((int)DRM_ASAHI_SET_VERTEX_ATTACHMENTS == (int)NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS, "enum: SET_VERTEX_ATTACHMENTS");
_Static_assert((int)DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS == (int)NTASI_KMD_UAPI_SET_FRAGMENT_ATTACHMENTS, "enum: SET_FRAGMENT_ATTACHMENTS");
_Static_assert((int)DRM_ASAHI_SET_COMPUTE_ATTACHMENTS == (int)NTASI_KMD_UAPI_SET_COMPUTE_ATTACHMENTS, "enum: SET_COMPUTE_ATTACHMENTS");

/* enum drm_asahi_render_flags (asahi_drm.h:769-811) */
_Static_assert((unsigned)DRM_ASAHI_RENDER_VERTEX_SCRATCH == (unsigned)NTASI_KMD_UAPI_RENDER_VERTEX_SCRATCH,
               "flag: RENDER_VERTEX_SCRATCH");
_Static_assert((unsigned)DRM_ASAHI_RENDER_PROCESS_EMPTY_TILES == (unsigned)NTASI_KMD_UAPI_RENDER_PROCESS_EMPTY_TILES,
               "flag: RENDER_PROCESS_EMPTY_TILES");
_Static_assert((unsigned)DRM_ASAHI_RENDER_NO_VERTEX_CLUSTERING == (unsigned)NTASI_KMD_UAPI_RENDER_NO_VERTEX_CLUSTERING,
               "flag: RENDER_NO_VERTEX_CLUSTERING");
_Static_assert((unsigned)DRM_ASAHI_RENDER_DBIAS_IS_INT == (unsigned)NTASI_KMD_UAPI_RENDER_DBIAS_IS_INT,
               "flag: RENDER_DBIAS_IS_INT");

/* enum drm_asahi_priority (asahi_drm.h:531-551) */
_Static_assert((int)DRM_ASAHI_PRIORITY_LOW == (int)NTASI_KMD_UAPI_PRIORITY_LOW, "enum: PRIORITY_LOW");
_Static_assert((int)DRM_ASAHI_PRIORITY_MEDIUM == (int)NTASI_KMD_UAPI_PRIORITY_MEDIUM, "enum: PRIORITY_MEDIUM");
_Static_assert((int)DRM_ASAHI_PRIORITY_HIGH == (int)NTASI_KMD_UAPI_PRIORITY_HIGH, "enum: PRIORITY_HIGH");
_Static_assert((int)DRM_ASAHI_PRIORITY_REALTIME == (int)NTASI_KMD_UAPI_PRIORITY_REALTIME, "enum: PRIORITY_REALTIME");

/* enum drm_asahi_sync_type (asahi_drm.h:602-608) */
_Static_assert((int)DRM_ASAHI_SYNC_SYNCOBJ == (int)NTASI_KMD_UAPI_SYNC_SYNCOBJ, "enum: SYNC_SYNCOBJ");
_Static_assert((int)DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ == (int)NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ, "enum: SYNC_TIMELINE_SYNCOBJ");

/* DRM_ASAHI_BARRIER_NONE / DRM_ASAHI_MAX_CLUSTERS (asahi_drm.h:631,98) */
_Static_assert((unsigned long long)DRM_ASAHI_BARRIER_NONE == (unsigned long long)NTASI_KMD_UAPI_BARRIER_NONE, "macro: BARRIER_NONE");
_Static_assert((unsigned long long)DRM_ASAHI_MAX_CLUSTERS == (unsigned long long)NTASI_KMD_UAPI_MAX_CLUSTERS, "macro: MAX_CLUSTERS");

/* Real generic-DRM syncobj/gem_close flag macros (drm.h:896,924-927,994). */
_Static_assert((unsigned long long)DRM_SYNCOBJ_CREATE_SIGNALED == (unsigned long long)NTASI_KMD_UAPI_SYNCOBJ_CREATE_SIGNALED,
               "flag: SYNCOBJ_CREATE_SIGNALED");
_Static_assert((unsigned long long)DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL == (unsigned long long)NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
               "flag: SYNCOBJ_WAIT_FLAGS_WAIT_ALL");
_Static_assert((unsigned long long)DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT == (unsigned long long)NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
               "flag: SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT");
_Static_assert((unsigned long long)DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE == (unsigned long long)NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE,
               "flag: SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE");
_Static_assert((unsigned long long)DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE == (unsigned long long)NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE,
               "flag: SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE");
_Static_assert((unsigned long long)DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED == (unsigned long long)NTASI_KMD_UAPI_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED,
               "flag: SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED");

/* -------------------------------------------------------------------------
 * Runtime layer: exhaustively prove ntasi_kmd_uapi_cmd_to_ctl()'s derived
 * in_size/out_size (recall: kmd_uapi.c derives these from the dir+size bits
 * already embedded in the matched NTASI_KMD_UAPI_IOCTL_* literal itself,
 * NOT from a second table -- see kmd_uapi.c's own header comment) equal
 * BOTH `sizeof(struct ntasi_kmd_uapi_<X>)` (our struct) AND, transitively
 * via the _Static_assert block above, `sizeof(struct drm_asahi_<X>)` /
 * `sizeof(struct drm_syncobj_<X>)` (the real struct) for every one of the
 * 23 recognized commands. This is the task's "cmd_to_ctl()'s size table
 * agrees with the actual sizeof of the corresponding structs" requirement,
 * run for real at runtime rather than inferred.
 * ------------------------------------------------------------------------- */
struct cmd_expect {
    const char *name;
    uint32_t drm_cmd;
    uint32_t expect_in;  /* 0 if this cmd has no WRITE-direction payload */
    uint32_t expect_out; /* 0 if this cmd has no READ-direction payload */
};

/* dir convention mirrors kmd_uapi.c: in_size is populated iff DIR_WRITE is
 * set, out_size iff DIR_READ is set (DRM_IOWR/READWRITE sets both, to the
 * SAME struct size -- asahi_drm.h/drm.h never split one struct's size
 * across separate in/out halves). */
static const struct cmd_expect g_expect[] = {
    /* PART 1 */
    {"GET_PARAMS", NTASI_KMD_UAPI_IOCTL_GET_PARAMS, sizeof(struct ntasi_kmd_uapi_get_params), 0},
    {"GET_TIME", NTASI_KMD_UAPI_IOCTL_GET_TIME, sizeof(struct ntasi_kmd_uapi_get_time), sizeof(struct ntasi_kmd_uapi_get_time)},
    {"VM_CREATE", NTASI_KMD_UAPI_IOCTL_VM_CREATE, sizeof(struct ntasi_kmd_uapi_vm_create), sizeof(struct ntasi_kmd_uapi_vm_create)},
    {"VM_DESTROY", NTASI_KMD_UAPI_IOCTL_VM_DESTROY, sizeof(struct ntasi_kmd_uapi_vm_destroy), 0},
    {"VM_BIND", NTASI_KMD_UAPI_IOCTL_VM_BIND, sizeof(struct ntasi_kmd_uapi_vm_bind), 0},
    {"GEM_CREATE", NTASI_KMD_UAPI_IOCTL_GEM_CREATE, sizeof(struct ntasi_kmd_uapi_gem_create), sizeof(struct ntasi_kmd_uapi_gem_create)},
    {"GEM_MMAP_OFFSET", NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET, sizeof(struct ntasi_kmd_uapi_gem_mmap_offset), sizeof(struct ntasi_kmd_uapi_gem_mmap_offset)},
    {"GEM_BIND_OBJECT", NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT, sizeof(struct ntasi_kmd_uapi_gem_bind_object), sizeof(struct ntasi_kmd_uapi_gem_bind_object)},
    {"QUEUE_CREATE", NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, sizeof(struct ntasi_kmd_uapi_queue_create), sizeof(struct ntasi_kmd_uapi_queue_create)},
    {"QUEUE_DESTROY", NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY, sizeof(struct ntasi_kmd_uapi_queue_destroy), 0},
    {"SUBMIT", NTASI_KMD_UAPI_IOCTL_SUBMIT, sizeof(struct ntasi_kmd_uapi_submit), 0},
    /* PART 2 */
    {"SYNCOBJ_CREATE", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, sizeof(struct ntasi_kmd_uapi_syncobj_create), sizeof(struct ntasi_kmd_uapi_syncobj_create)},
    {"SYNCOBJ_DESTROY", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY, sizeof(struct ntasi_kmd_uapi_syncobj_destroy), sizeof(struct ntasi_kmd_uapi_syncobj_destroy)},
    {"SYNCOBJ_SIGNAL", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL, sizeof(struct ntasi_kmd_uapi_syncobj_array), sizeof(struct ntasi_kmd_uapi_syncobj_array)},
    {"SYNCOBJ_RESET", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET, sizeof(struct ntasi_kmd_uapi_syncobj_array), sizeof(struct ntasi_kmd_uapi_syncobj_array)},
    {"SYNCOBJ_TIMELINE_SIGNAL", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array), sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array)},
    {"SYNCOBJ_TIMELINE_WAIT", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT, sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait), sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait)},
    {"SYNCOBJ_WAIT", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, sizeof(struct ntasi_kmd_uapi_syncobj_wait), sizeof(struct ntasi_kmd_uapi_syncobj_wait)},
    {"SYNCOBJ_QUERY", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array), sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array)},
    {"SYNCOBJ_TRANSFER", NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER, sizeof(struct ntasi_kmd_uapi_syncobj_transfer), sizeof(struct ntasi_kmd_uapi_syncobj_transfer)},
    {"GEM_CLOSE", NTASI_KMD_UAPI_IOCTL_GEM_CLOSE, sizeof(struct ntasi_kmd_uapi_gem_close), 0},
    /* GEM_MMAP / GEM_MUNMAP: OUR DESIGN, no upstream struct -- still
     * exercised here (cmd_to_ctl() must still be internally self-
     * consistent for them), just not cross-checked against Side A. */
    {"GEM_MMAP", NTASI_KMD_UAPI_IOCTL_GEM_MMAP, sizeof(struct ntasi_kmd_uapi_gem_mmap), sizeof(struct ntasi_kmd_uapi_gem_mmap)},
    {"GEM_MUNMAP", NTASI_KMD_UAPI_IOCTL_GEM_MUNMAP, sizeof(struct ntasi_kmd_uapi_gem_munmap), 0},
};
#define G_EXPECT_COUNT (sizeof(g_expect) / sizeof(g_expect[0]))

static int g_fail_count = 0;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("kmd-uapi-conformance: FAIL: %s\n", what);
        g_fail_count++;
    }
}

int main(void)
{
    /* NTASI_KMD_UAPI_IOCTL_ID_COUNT (11) + NTASI_KMD_UAPI_EXT_IOCTL_ID_COUNT
     * (12) == 23, matching this file's own table and the _Static_assert
     * block above (dead-simple arithmetic guard against silently dropping
     * an entry from g_expect on a future edit). */
    check(NTASI_KMD_UAPI_IOCTL_ID_COUNT + NTASI_KMD_UAPI_EXT_IOCTL_ID_COUNT == 23,
          "expected 11 + 12 == 23 recognized commands");
    check(G_EXPECT_COUNT == 23, "g_expect table has 23 entries");

    for (size_t i = 0; i < G_EXPECT_COUNT; i++) {
        uint32_t ctl = 0, in_size = 0xdeadbeef, out_size = 0xdeadbeef;
        int rc = ntasi_kmd_uapi_cmd_to_ctl(g_expect[i].drm_cmd, &ctl, &in_size, &out_size);
        char msg[160];

        snprintf(msg, sizeof(msg), "%s: cmd_to_ctl() must recognize this drm_cmd", g_expect[i].name);
        check(rc == 0, msg);

        snprintf(msg, sizeof(msg), "%s: in_size == sizeof(struct ntasi_kmd_uapi_*)", g_expect[i].name);
        check(in_size == g_expect[i].expect_in, msg);

        snprintf(msg, sizeof(msg), "%s: out_size == sizeof(struct ntasi_kmd_uapi_*)", g_expect[i].name);
        check(out_size == g_expect[i].expect_out, msg);
    }

    /* An unrecognized cmd must be rejected, not silently zero-filled. */
    {
        uint32_t ctl, in_size, out_size;
        check(ntasi_kmd_uapi_cmd_to_ctl(0xffffffffu, &ctl, &in_size, &out_size) == -1,
              "unrecognized drm_cmd must return -1");
    }

    if (g_fail_count == 0) {
        printf("kmd-uapi-conformance: abi_layout_check: PASS "
               "(23 ioctl struct pairs / 110 fields / 289 base assertions; "
               "8 SUBMIT payload pairs / 56 fields / 120 direct assertions "
               "compiled clean; %zu commands runtime-verified against "
               "cmd_to_ctl())\n",
               G_EXPECT_COUNT);
        return 0;
    }
    printf("kmd-uapi-conformance: abi_layout_check: FAIL (%d check(s) failed)\n", g_fail_count);
    return 1;
}
