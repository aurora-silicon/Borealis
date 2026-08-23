/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_KMD_DIAG_H
#define NTASI_KMD_DIAG_H

/*
 * agxkmd.sys -- diagnostic (non-UAPI) IOCTL surface.
 *
 * WHY THIS IS A SEPARATE HEADER FROM kmd_uapi.h, in the same directory:
 * kmd_uapi.h pins the 23 Linux-shaped DRM ioctls this driver implements, and
 * kmd-uapi-conformance-core asserts their count and their exact numbers
 * against the real asahi_drm.h. A debugging facility has no upstream
 * counterpart and must not perturb that surface, so it gets its own file and
 * its own Windows control code well outside the UAPI's function-code range
 * (UAPI uses functions 0x800..0x816; this uses 0xA00). agxkmd's dispatcher
 * checks for it before the UAPI table. kmd_uapi.h does not include this file
 * and nothing here is reachable from the conformance assertions.
 *
 * It lives beside kmd_uapi.h so that the one definition serves both sides:
 * the KMD reaches it via src/driver/agxkmd.h, and the Mesa winsys already
 * builds with -I on this directory (gpu/honeykrisp-port/build-windows.sh).
 * Neither side redeclares the struct, so the two cannot drift.
 *
 * This header is deliberately includable from user mode: fixed-width types
 * only, no <ntddk.h>, no WDF.
 *
 * WHAT IT ANSWERS. Given a GPU VA and the VM it should live in, it reports
 * the whole translation chain the firmware would follow, alongside the two
 * independent facts that chain is supposed to agree with:
 *
 *   - the TTBAT slot the FIRMWARE reads (ttbat_ttb0/1) versus the page-table
 *     root the DRIVER writes into (context_root_pa). A mismatch means the
 *     firmware is walking tables the driver is not maintaining -- every
 *     address in a command stream is then valid-looking and wrong.
 *   - the leaf PTE's output physical address versus the physical page the
 *     BO's own MDL actually occupies (bo_expected_pa). A mismatch means the
 *     GPU writes to real, mapped, non-faulting memory that simply is not the
 *     memory the CPU sees -- which produces "the work ran, took time, and
 *     landed nowhere" with no error anywhere.
 *
 * It also reports the queue's VM so "are the commands executing in the VM the
 * BOs are bound in?" is answered by the driver rather than inferred from logs.
 */

#include <stdint.h>

/*
 * CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, 0xA00, METHOD_BUFFERED=0,
 * FILE_ANY_ACCESS=0) == (0x22 << 16) | (0xA00 << 2) == 0x00222800.
 * Spelled out rather than built from <devioctl.h> so user-mode callers that
 * only have this header still agree byte for byte.
 */
#define AGXKMD_DIAG_UAT_QUERY_CTL 0x00222800u

/* Reported state. Every bit is a fact the driver observed, not an inference. */
#define AGXKMD_DIAG_F_FIRMWARE_BOOTED   (1u << 0)
#define AGXKMD_DIAG_F_CONTEXT_INUSE     (1u << 1)
#define AGXKMD_DIAG_F_CONTEXT_PUBLISHED (1u << 2)
#define AGXKMD_DIAG_F_TTBAT_READABLE    (1u << 3)
#define AGXKMD_DIAG_F_TTBAT_VALID       (1u << 4)
/* The firmware's root for this VM == the root the driver maintains. */
#define AGXKMD_DIAG_F_TTBAT_ROOT_MATCH  (1u << 5)
#define AGXKMD_DIAG_F_LEAF_VALID        (1u << 6)
#define AGXKMD_DIAG_F_BO_PA_KNOWN       (1u << 7)
/* The leaf PTE's output page == the BO's own physical page. THE key bit. */
#define AGXKMD_DIAG_F_BO_PA_MATCH       (1u << 8)
#define AGXKMD_DIAG_F_QUEUE_KNOWN       (1u << 9)
#define AGXKMD_DIAG_F_QUEUE_VM_MATCH    (1u << 10)
/* Soft faults as actually advertised by GET_PARAMS, so the question "does an
 * unmapped GPU access fault or get silently dropped?" is answered from the
 * driver's own state rather than from Mesa's view of it. */
#define AGXKMD_DIAG_F_SOFT_FAULTS       (1u << 11)

struct agxkmd_diag_uat_query {
    /* ---- in ---- */
    uint32_t vm_id;     /* 1..63; the VM whose page tables to walk */
    uint32_t bo_handle; /* 0 = skip the BO physical-page cross-check */
    uint64_t gpu_va;    /* the GPU VA to translate (16 KiB aligned) */
    uint64_t bo_offset; /* byte offset into the BO that gpu_va should map */
    uint32_t queue_id;  /* 0 = skip the queue-VM cross-check */
    uint32_t pad0;      /* MBZ */

    /* ---- out ---- */
    uint32_t flags;            /* AGXKMD_DIAG_F_* */
    uint32_t walk_level_count; /* descriptor levels reached, 0..3 */
    int32_t  walk_status;      /* enum ntasi_agx_uat_status */
    uint32_t gpu_perm;         /* NTASI_AGX_UAT_PERM_* of the leaf */
    uint64_t context_root_pa;  /* driver's L1 root PA for this VM */
    uint64_t ttbat_ttb0;       /* raw TTBAT slot, as firmware reads it */
    uint64_t ttbat_ttb1;
    uint64_t ttbat_root_pa;    /* decoded from whichever half gpu_va selects */
    uint64_t leaf_pte;         /* raw L3 descriptor */
    uint64_t translated_pa;    /* leaf page base | page offset */
    uint64_t bo_expected_pa;   /* BO's real physical page for bo_offset */
    uint64_t path_pa[3];       /* L1/L2/L3 descriptor addresses */
    uint64_t path_value[3];    /* L1/L2/L3 descriptor values */
    uint32_t ttbat_asid;
    uint32_t queue_vm_id;      /* the VM the queue executes in */
    uint64_t bo_uat_page_count;
};

/*
 * ---------------------------------------------------------------------------
 * Submission work-item query.
 *
 * WHAT IT ANSWERS. The UAT query above proved the BOs' translations correct,
 * which moved the remaining suspicion to what the GPU is actually told to do.
 * The submit path was previously "exonerated" by cmdbuf_size=72 and a zero
 * ioctl return -- which only prove userspace handed over 72 bytes and the
 * ioctl succeeded, and say nothing about the firmware work item the driver
 * materialized from them.
 *
 * This reports that work item: the vm_slot actually written into the firmware
 * command, the USC execution base the shader runs from, and the CDM control
 * stream the dispatch reads. It ALSO walks the page tables for the USC and
 * CDM addresses in the queue's own VM, because those are GPU VAs and an
 * unmapped or wrongly-mapped one is exactly a shader that runs to completion,
 * stores nothing observable, and never faults.
 *
 * The queue's VM is reported alongside, closing the gap left by the UAT query
 * (the winsys binds before any queue exists, so it can only pass queue_id=0
 * there and QUEUE_KNOWN is always clear in bind-time output).
 * ---------------------------------------------------------------------------
 */
#define AGXKMD_DIAG_SUBMIT_QUERY_CTL 0x00222804u

/* A submission has been captured since the driver loaded. */
#define AGXKMD_DIAG_S_VALID          (1u << 0)
/* The captured work item carries a compute (dispatch) command. */
#define AGXKMD_DIAG_S_HAS_COMPUTE    (1u << 1)
/* vm_slot in the firmware command == the queue's VM. */
#define AGXKMD_DIAG_S_QUEUE_VM_MATCH (1u << 2)
/*
 * usc_exec_base itself resolves to a valid leaf PTE. INFORMATIONAL ONLY --
 * do NOT treat a clear bit as a defect.
 *
 * usc_exec_base is a REGISTER VALUE, not a pointer the GPU ever fetches:
 * "USC addresses are 32-bit relative to this 64-bit base [...] we expect
 * userspace to fix a 4GiB VA carveout for USC memory and pass its base
 * address here" (asahi_drm.h, drm_asahi_queue_create::usc_exec_base). Mesa
 * picks the BOTTOM of that carveout and allocates shaders near the top, so
 * the base page is normally unmapped and that is correct. An earlier revision
 * of this diagnostic reported the unmapped base as fatal; it was wrong.
 */
#define AGXKMD_DIAG_S_USC_MAPPED     (1u << 3)
/* cdm_ctrl_stream_base resolves to a valid leaf PTE in the queue's VM. */
#define AGXKMD_DIAG_S_CDM_MAPPED     (1u << 4)
/*
 * At least one BO is bound inside [usc_exec_base, usc_exec_base + 4 GiB) in
 * this VM. THIS is the meaningful USC check: the carveout base is only
 * correct if the shaders it addresses actually live inside it. A clear bit
 * means every 32-bit USC address on this queue resolves outside every
 * mapping -- shaders executing from nowhere.
 */
#define AGXKMD_DIAG_S_USC_WINDOW_OK  (1u << 5)

struct agxkmd_diag_submit_query {
    /* ---- in ---- */
    uint32_t queue_id; /* 0 = report whatever was captured last */
    uint32_t pad0;     /* MBZ */
    /*
     * An arbitrary GPU VA to dump in the queue's VM, or 0 for none. Used to
     * look at the shader binary itself once the CDM stream has named where it
     * lives. The KMD does not derive this address -- the caller supplies it --
     * so no opcode-table reading is smuggled into the kernel.
     */
    uint64_t probe_va;
    /* The generation the caller had already seen. Echoed back as
     * `prior_generation` so "nothing was captured" and "nothing NEW was
     * captured" are different answers instead of one silent negative. */
    uint32_t prior_generation;
    uint32_t pad1;     /* MBZ */

    /* ---- out ---- */
    uint32_t flags;              /* AGXKMD_DIAG_S_* */
    uint32_t generation;         /* increments once per captured submission */
    uint32_t captured_queue_id;
    uint32_t queue_vm_id;        /* VM the queue was created against */
    uint32_t vm_slot;            /* vm_slot written into the firmware command */
    uint32_t cmdbuf_size;
    uint64_t usc_exec_base;      /* GPU VA the shader executes from */
    uint64_t usc_exec_base_pa;   /* its translation, 0 if unmapped */
    uint64_t cdm_ctrl_stream_base;
    uint64_t cdm_ctrl_stream_base_pa;
    uint64_t cdm_ctrl_stream_end;
    uint64_t sampler_heap;
    uint64_t helper_data;
    uint32_t helper_binary;
    uint32_t helper_cfg;
    uint32_t compute_flags;
    uint32_t hardware_command_count;
    uint32_t command_count[3];   /* vertex, fragment, compute ring entries */
    uint32_t event_count[3];
    int32_t  usc_walk_status;    /* enum ntasi_agx_uat_status */
    int32_t  cdm_walk_status;

    /*
     * Unconditional path counters, incremented before any validation.
     * SUBMISSION IS ASYNCHRONOUS: AgxkmdIoctlSubmit completes the request as
     * soon as the work is enqueued to the passive worker, and the firmware
     * work item is materialized later on that worker. A reader that queries
     * the instant the ioctl returns therefore races the capture and can
     * legitimately observe a stale generation -- which is not the same
     * finding as "no work item was ever built", and these two counters are
     * what tells them apart:
     *
     *   submit_ioctl_entries > 0 && materialize_entries == 0
     *       -> the work item is genuinely never constructed.
     *   both > 0, generation <= prior_generation
     *       -> it is constructed; the reader looked too early.
     */
    uint32_t submit_ioctl_entries;
    uint32_t materialize_entries;
    uint32_t prior_generation_echo;
    uint32_t requested_queue_id_echo;

    /* Bindings falling inside the 4 GiB USC carveout, and their extent. */
    uint32_t usc_window_bindings;
    uint32_t pad2;
    uint64_t usc_window_lowest_va;
    uint64_t usc_window_highest_end;

    /*
     * A prefix of the CDM control stream, read through the physical page the
     * leaf PTE names -- i.e. the bytes the GPU would fetch, not the bytes
     * userspace believes it wrote. This is the last link in the chain nobody
     * had looked inside.
     *
     * Bounded to one page and to cdm_ctrl_stream_end. cdm_bo_handle names the
     * BO the binding attributes the stream to, so the dump can be correlated
     * with the BO log.
     *
     * NOT DECODED HERE. Turning these words into "N threadgroups of M" needs
     * the CDM opcode tables, and this project has been burned twice by
     * confident readings of structures nobody verified. Raw words plus the
     * address they came from is a fact; a decode would be an assertion.
     */
    uint32_t cdm_bo_handle;
    uint32_t cdm_dump_bytes;
    /*
     * WHY THE READ DID OR DID NOT HAPPEN -- see AGXKMD_DIAG_CDM_*.
     *
     * This field exists because an all-zero dump is the headline hypothesis
     * for this bug, and a FAILED READ must never be mistaken for a genuinely
     * zeroed stream. Zero bytes and zero content are different findings, and
     * a diagnostic that cannot tell you which one it saw is worse than none.
     * Every non-read says which non-read it was.
     */
    uint32_t cdm_dump_status;
    uint32_t cdm_dump[64];

    /* The probe_va dump, same contract and same status vocabulary. */
    uint64_t probe_pa;
    uint32_t probe_bo_handle;
    uint32_t probe_dump_bytes;
    uint32_t probe_dump_status; /* AGXKMD_DIAG_CDM_* */
    uint32_t probe_dump[64];

    /*
     * -----------------------------------------------------------------------
     * COMPLETION-PATH COUNTERS. See AGXKMD_DIAG_COUNTERS_VERSION below for the
     * "I was not taken" rule these obey.
     *
     * WHAT THEY ANSWER. The fence signals, and its latency is CONSTANT within
     * one process while differing across processes (~0.02 ms, ~3.2 ms,
     * ~10-15 ms; eight submissions in one process spanned 3.19-3.30 ms). A GPU
     * doing variable work does not look like that. Something whose phase is
     * fixed once per process or per device state does: a timer, a deferred
     * drain, or completions noticed by something other than a per-dispatch
     * interrupt.
     *
     * Nothing before this block could distinguish "the mailbox interrupt
     * delivers and the completion path runs" from "the interrupt never fires
     * and the fence is signalled by some other mechanism whose period is what
     * we are actually measuring". AgxkmdEvtDeviceD0EntryPostInterruptsEnabled
     * proves only that IoConnectInterruptEx ACCEPTED the line -- not that it
     * ever asserts. This machine has a documented precedent for exactly that
     * (BCM4388: MSI connects, never delivers, Bluetooth lives entirely off a
     * poll timer), which is an analogy that predicts the measured signature,
     * NOT evidence about this driver. These counters are the evidence.
     *
     * Every one is incremented unconditionally at the top of the path it
     * names, BEFORE any validation, so a path that is entered and then
     * rejected still counts as entered. All are cumulative since driver load
     * and are never reset by a query.
     * -----------------------------------------------------------------------
     */

    /*
     * NONZERO IFF THIS KMD WROTE THE BLOCK BELOW.
     *
     * This is the field that lets every counter say "I was not taken" as
     * something other than zero. Without it, a KMD that predates the block --
     * or any future path that returns before publishing it -- yields an
     * all-zero block that reads exactly like "the interrupt never fired",
     * which is the headline hypothesis. Eight values in this project have
     * already been read as measurements while being unmeasured; four cost a
     * full debugging round each. A reader that sees counters_version == 0 must
     * report "not measured" and must NOT report zero interrupts.
     */
    uint32_t counters_version;
    uint32_t counter_flags; /* AGXKMD_DIAG_C_* */

    /* --- the mailbox ISR (DIRQL) --- */
    /* AgxkmdEvtInterruptIsr entered with a device context, before the
     * MessageID / replay-window / transport-readable guard. Zero here, with
     * AGXKMD_DIAG_C_INTERRUPTS_CONNECTED set, means AIC line 1146 was
     * connected and has never once asserted. */
    uint32_t isr_entries;
    /* ...of which returned TRUE (claimed the interrupt). */
    uint32_t isr_claims;
    /* ASC messages lifted off the hardware FIFO into the mailbox ring. */
    uint32_t isr_messages;
    /* WdfInterruptQueueWorkItemForIsr calls. */
    uint32_t isr_workitem_queues;

    /* --- the passive drain --- */
    /* AgxkmdEvtInterruptWorkItem entered, before any validation. */
    uint32_t interrupt_workitem_entries;
    /* ntasi_agx_event_drain_prepare calls -- the Event ring was looked at. */
    uint32_t event_drain_polls;
    /* ...of which returned something other than EMPTY: a real firmware event
     * was present. THIS is "the completion FIFO was actually consumed". */
    uint32_t event_drain_events;

    /* --- what signals the fence --- */
    /* AgxkmdCompletionDispatchNextOutcomeInternal entered. */
    uint32_t outcome_dispatch_entries;
    /*
     * Output syncobjs signalled -- i.e. the fence -- split by what drove it.
     * HARDWARE is the Event-channel path (a firmware completion event).
     * HOST is every other caller: submit-failure conversion, queue_fail,
     * poison and recovery. A fence signalled on the HOST path is a fence that
     * reports something other than this dispatch finishing, and Mesa cannot
     * tell the difference because the syncobj is signalled either way.
     */
    uint32_t outcome_signals_hardware;
    uint32_t outcome_signals_host;

    /* --- what NOTICES the fence, and when --- */
    /* AgxkmdSyncWaitPendLocked entered: a wait ioctl that did not complete
     * inline and is now parked. */
    uint32_t sync_wait_pends;
    /* WdfTimerStart calls on the 1 ms sync-wait poll timer. Note the timer is
     * armed ONLY for finite deadlines; an infinite wait is never polled. */
    uint32_t sync_wait_timer_starts;
    /* AgxkmdEvtSyncWaitTimer entered. */
    uint32_t sync_wait_timer_entries;
    /* Parked waits completed back to user mode. Incremented BEFORE
     * WdfRequestComplete, so a user-mode reader that samples immediately
     * after its wait returns cannot race ahead of its own completion. */
    uint32_t sync_wait_completions;
    /* ...of which were completed from inside the timer callback. If the fence
     * is noticed by the poll timer rather than by the completion path, the
     * measured latency is that timer's phase. */
    uint32_t sync_wait_completions_from_timer;
    /* Named so the struct ends on its natural 8-byte boundary with no
     * implicit tail padding: this shape crosses the kernel boundary and is
     * compiled by two different toolchains, so every byte in it is a field
     * one of them wrote, never a gap either of them chose. */
    uint32_t pad3; /* MBZ */
    uint32_t pad4; /* MBZ */

    /*
     * -----------------------------------------------------------------------
     * WAIT FORENSICS (counters_version >= 2).
     *
     * WHY. The v1 counters proved the fence is never signalled by the driver
     * -- neither outcome path ever ran -- while vkWaitForFences still returned
     * success, and sync_wait_pends stayed 0, meaning the wait was satisfied
     * INLINE every time. Those counters cannot say WHY it was satisfied, and
     * static reading eliminates every clause of the evaluator that should be
     * able to satisfy it: the fence's syncobj is BINARY, binary_signaled
     * should be false, and nothing in the driver signals it. When every
     * explanation is eliminated, one premise is wrong, and guessing which is
     * how this project has lost rounds before.
     *
     * So instead of another hypothesis, this records the actual evaluation:
     * which wait ioctl ran, how it was classified, who has ever touched the
     * binary payload, and -- once -- the complete object state at the instant
     * a wait was satisfied without pending. That names the clause outright
     * rather than inviting it to be inferred.
     * -----------------------------------------------------------------------
     */

    /* Which wait ioctl ran at all. Distinguishes "satisfied inline" from
     * "never issued" -- the two are identical in the v1 counters, and that
     * ambiguity is the reason for this block. */
    uint32_t syncobj_wait_ioctl_entries;          /* binary SYNCOBJ_WAIT */
    uint32_t syncobj_timeline_wait_ioctl_entries; /* TIMELINE_WAIT */

    /* How AgxkmdSyncobjWaitEvaluate classified each wait. These sum to
     * wait_eval_entries; any shortfall is a path that returned without
     * classifying, which is itself a defect. */
    uint32_t wait_eval_entries;
    uint32_t wait_eval_satisfied; /* satisfied INLINE, never pended */
    /* ...split by whether any SUBMIT had been issued yet. Everything before
     * the first submit is init-time probing and cannot be a fence reporting
     * GPU work; only the post-submit count can be the bug. */
    uint32_t wait_eval_satisfied_pre_submit;
    uint32_t wait_eval_satisfied_post_submit;
    uint32_t wait_eval_pending;
    uint32_t wait_eval_enoent;
    uint32_t wait_eval_timeout;
    uint32_t wait_eval_error; /* wait_begin returned a non-OK rc */

    /*
     * Everything that can make a binary payload read as signalled. If the
     * fence is satisfied and signal_calls is 0 and output_signal_calls is 0
     * and create_signaled is 0, then nothing in this driver signalled it and
     * the evaluator is satisfying an unsignalled object -- a core bug rather
     * than a driver one.
     */
    uint32_t syncobj_create_calls;
    uint32_t syncobj_create_signaled;    /* ...with CREATE_SIGNALED */
    /*
     * ...of which happened BEFORE the first SUBMIT ioctl.
     *
     * THIS FIELD EXISTS BECAUSE ITS ABSENCE PRODUCED A FALSE POSITIVE.
     * Mesa's vk_drm_syncobj_get_type_from_provider() (vk_drm_syncobj.c:718)
     * probes the KMD at device init by creating a syncobj with
     * DRM_SYNCOBJ_CREATE_SIGNALED, waiting on it with timeout 0 and
     * WAIT_ALL, and destroying it. That wait MUST return 0 or Mesa clears
     * VK_SYNC_FEATURE_CPU_WAIT and wait_many, and vkWaitForFences stops
     * working altogether. So a create-signaled followed by an
     * inline-satisfied zero-timeout wait, before any submission exists, is
     * REQUIRED BEHAVIOUR and not a defect. Version 2 of this block reported
     * it as the bug. Any nonzero value here that equals
     * syncobj_create_signaled is that probe and nothing else.
     */
    uint32_t syncobj_create_signaled_pre_submit;
    uint32_t syncobj_signal_calls;       /* SYNCOBJ_SIGNAL ioctl */
    uint32_t syncobj_reset_calls;        /* SYNCOBJ_RESET ioctl */
    uint32_t syncobj_timeline_signal_calls;
    uint32_t output_signal_calls;        /* completion-driven fence signal */
    /*
     * What SUBMIT derived from the ioctl as OUTPUT syncs, by kind. The async
     * worker arms the syncobj store only when this count is nonzero, so
     * output_arm_binary == 0 means the fence was never registered as an
     * output of any submission: nothing un-signalled it, nothing raised its
     * submission_refs, and no completion could ever have signalled it.
     */
    uint32_t output_arm_calls;    /* submissions whose outputs were derived */
    uint32_t output_arm_binary;   /* binary out-syncs seen (VkFence shape) */
    uint32_t output_arm_timeline; /* timeline out-syncs seen */

    /*
     * ONE-SHOT: the complete state at the FIRST wait satisfied without
     * pending. Captured under SyncLock, from the store the evaluator itself
     * read, at that instant -- not re-sampled later, when it would describe a
     * different moment. Never overwritten, so it always describes the first
     * occurrence rather than the most recent one.
     *
     * inline_valid is the sampled bit: 0 means this never happened, which is
     * a different reading from every field being zero.
     *
     * ONLY POST-SUBMIT WAITS ARE CAPTURED. Version 2 captured the first
     * inline satisfaction of any kind, which is always Mesa's init-time
     * feature probe (see syncobj_create_signaled_pre_submit) -- so the record
     * described a legitimate probe every time and never the fence. The probe
     * is still counted, just never mistaken for the subject.
     */
    uint32_t inline_valid;
    /* DiagSubmitIoctlEntries at the instant of capture, so the record says
     * where in the timeline it was taken instead of leaving it assumed. */
    uint32_t inline_submit_entries_at_capture;
    uint32_t inline_from_timeline_ioctl; /* which ioctl produced it */
    uint32_t inline_handle;              /* the syncobj that satisfied it */
    uint32_t inline_count;               /* count_handles in the request */
    uint32_t inline_flags;               /* NTASI_KMD_SYNCOBJ_WAIT_* */
    uint32_t inline_first_index;
    uint32_t inline_obj_in_use;
    uint32_t inline_obj_kind;            /* enum ntasi_kmd_syncobj_kind */
    uint32_t inline_binary_signaled;     /* THE field the binary clause reads */
    uint32_t inline_submission_refs;
    uint64_t inline_requested_point;     /* 0 for a binary wait */
    uint64_t inline_signaled_point;
    uint64_t inline_submitted_point;
    int64_t  inline_timeout_nsec;        /* as userspace asked for it */

    /*
     * -----------------------------------------------------------------------
     * HAS FIRMWARE EVER DONE ANYTHING? (counters_version >= 4)
     *
     * THIS BLOCK EXISTS BECAUSE event_drain_polls AND event_drain_events ARE
     * NOT WHAT THEY LOOK LIKE. Both are incremented inside the mailbox work
     * item, which is reached ONLY from WdfInterruptQueueWorkItemForIsr, and
     * only after an RX doorbell has been decoded. The driver has exactly one
     * reader of the Event channel and no fallback poller anywhere -- the
     * settle timer and the recovery path re-observe DeviceControl only.
     *
     * So "polls=0, events=0" is ONE fact, not two: no RX doorbell was
     * delivered through the interrupt. It does NOT show that firmware never
     * posted an Event. The Event ring's write pointer could be non-zero right
     * now and nothing in this driver would ever look at it. Reporting those
     * zeroes as "firmware accepts work and reports nothing" over-read them.
     *
     * The two fields below are read from state the driver already owns and
     * has already mapped, with no dependence on the interrupt at all.
     * -----------------------------------------------------------------------
     */

    /*
     * The DeviceControl channel pointers, as the boot path last observed
     * them. THE CHEAP CHECK, AND IT COMES FIRST: DeviceControl is the channel
     * the driver writes and firmware reads. If rptr is still 0 while wptr is
     * 1 and poll_count is nonzero, firmware has never consumed a single
     * message from ANY channel -- which explains a missing RX doorbell with
     * no Event-channel defect at all, and moves the investigation off this
     * seam entirely. Note FirmwareBooted is set TRUE even when the
     * DeviceControl Initialize token is still PENDING, so "booted" does not
     * imply firmware ever consumed anything.
     */
    uint32_t devctrl_rptr;
    uint32_t devctrl_wptr;
    uint32_t devctrl_poll_count;
    uint32_t devctrl_valid; /* 0 = never sampled by the boot path */

    /*
     * The Event channel's own pointers, read straight from the shared
     * initdata mapping the driver already holds -- NOT through the interrupt,
     * and NOT through a new physical mapping. Firmware is the producer of
     * this ring, so a nonzero wptr means firmware DID post a completion and
     * the notification is what went missing; wptr == 0 after a submission
     * means firmware never completed the work at all. That is the single
     * distinction the whole investigation now turns on, and nothing measured
     * so far could make it.
     *
     * Safe by construction: this allocation is FW_SHARED_RW and therefore
     * uncached, already mapped by the driver, and read at a bounded offset.
     * No MmMapIoSpaceEx, no second mapping, no cache-attribute alias -- the
     * hazard that cost two machines is not present on this path.
     */
    uint32_t event_chan_status; /* AGXKMD_DIAG_EVCHAN_* */
    uint32_t event_chan_rptr;
    uint32_t event_chan_wptr;
    uint32_t event_chan_cache_type; /* MEMORY_CACHING_TYPE as recorded */
    uint64_t event_chan_state_dva;
    uint64_t event_chan_ring_dva;

    /*
     * -----------------------------------------------------------------------
     * WHERE IN THE PIPELINE DOES FIRMWARE STOP? (counters_version >= 5)
     *
     * The v4 fields established ONE fact: firmware runs (Stats wptr moves)
     * and posts no Events. That single fact is compatible with at least four
     * different failures, and nothing measured so far can tell them apart:
     *
     *   1. firmware never CONSUMES the RunCmdQueue message
     *        -> pipe_chan CL rptr stays behind wptr
     *   2. firmware consumes it but never reads the workqueue
     *        -> CL rptr == wptr, wq_gpu_rptr stays 0
     *   3. firmware executes the work but never completes it
     *        -> wq_gpu_rptr advances, wq_gpu_doneptr stays behind
     *   4. firmware completes the work and withholds the notification
     *        -> wq_gpu_doneptr advances, notifier_cur_count/stamps move,
     *           event_chan_wptr stays 0 (the threshold gate, or a doorbell
     *           lost because no interrupt ever delivers on this machine --
     *           mailbox_state names a message sitting undelivered)
     *
     * Every field below is a plain read of memory the driver already owns
     * and maps (or, for mailbox_state, one status-register read behind the
     * same guards the ISR uses). Nothing is written, nothing is consumed,
     * no new mapping is created.
     * -----------------------------------------------------------------------
     */

    /*
     * The twelve global pipe channels (initdata TA0,3D0,CL0 .. TA3,3D3,CL3;
     * index = priority*3 + pipe). The DRIVER writes the ring and wptr; the
     * FIRMWARE advances rptr as it consumes RunCmdQueue messages. After one
     * compute submission on priority P, channel P*3+2 must show wptr=1; its
     * rptr is fact 1 above. Bit i of pipe_chan_sampled licenses reading
     * entry i; a clear bit means NOT SAMPLED, never "zero".
     */
    uint32_t pipe_chan_sampled;
    uint32_t pipe_chan_rptr[12];
    uint32_t pipe_chan_wptr[12];

    /*
     * The captured queue's per-pipe workqueue ring state (RingState, shared
     * uncached; offsets pinned in agx_queue_backing.h). cpu_wptr is the
     * driver's publish cursor; gpu_rptr and gpu_doneptr are FIRMWARE-written
     * consumption and completion cursors -- facts 2 and 3 above. Bit `pipe`
     * of wq_sampled licenses that pipe's three values.
     */
    uint32_t wq_sampled;
    uint32_t wq_gpu_doneptr[3];
    uint32_t wq_gpu_rptr[3];
    uint32_t wq_cpu_wptr[3];

    /*
     * The captured queue's notifier, per Asahi fw/event.rs raw::Notifier:
     * +0x00 threshold pointer, +0x08 generation, +0x0c cur_count. The
     * threshold VALUE is read from the separate Threshold object the raise
     * in publication.c writes -- so notifier_threshold is the direct
     * verification that the 0.9.0.0 raise actually lands (it must equal the
     * last submission's notification_count after one submission), and
     * notifier_cur_count is firmware's own processed-command count: nonzero
     * means firmware EXECUTED work regardless of what it reported.
     * notifier_cur_count crossing notifier_threshold is the documented gate
     * on the completion event (queue/mod.rs:284-330).
     */
    uint32_t notifier_sampled; /* 1 = threshold read; +2 = notifier read */
    uint32_t notifier_queue_id;
    uint32_t notifier_generation;
    uint32_t notifier_cur_count;
    uint32_t pad5; /* MBZ; keeps the u64 below 8-byte aligned */
    uint64_t notifier_threshold;

    /*
     * What the last submission reserved, straight from the queue
     * reservation the materializer consumed: which pipes were armed, the
     * global event slot each armed pipe signals, and the notification_count
     * whose raise notifier_threshold must reflect. event_slot is
     * 0xffffffff for a pipe outside pipe_mask.
     */
    uint32_t last_submit_pipe_mask;
    uint32_t last_submit_notification_count;
    uint32_t last_submit_event_slot[3];
    /* The stamp value each armed pipe started from and the value firmware
     * must write to its SHARED stamp slot on completion. stamp_shared[slot]
     * equal to start_stamp is work not completed; equal to target_stamp is
     * work completed whether or not any Event reported it. */
    uint32_t last_submit_start_stamp[3];
    uint32_t last_submit_target_stamp[3];

    /*
     * The first 16 slots of both event stamp arrays. stamp_shared is the
     * SHARED array firmware reports completion values through (Asahi
     * event.rs `stamps`, initialised to slot<<24); stamp_fw is the
     * fw-private array (read through an invalidated cached alias, so a
     * stale value is possible there but not in stamp_shared). A shared
     * stamp that moved off slot<<24 is firmware writing completion state.
     * Bit 0 of stamp_sampled licenses stamp_shared, bit 1 stamp_fw.
     */
    uint32_t stamp_sampled;
    uint32_t stamp_shared[16];
    uint32_t stamp_fw[16];

    /*
     * Is at least one ASC message sitting in the I2A hardware FIFO right
     * now, undelivered because the interrupt never fires on this machine?
     * One i2a_control status read behind the ISR's own readability guards;
     * nothing is consumed. PENDING after a submission is an RX doorbell (or
     * other firmware message) that nobody will ever service -- the poll-
     * drain gap made measurable.
     */
    uint32_t mailbox_state; /* AGXKMD_DIAG_MBX_* */

    /*
     * A bounded window of the newest Stats-channel ring entries (up to 8
     * messages / 256 bytes, ending at stats_wptr). The Stats channel is the
     * one channel firmware demonstrably writes, so its content is the
     * cheapest window into what firmware thinks it is doing. Raw words,
     * deliberately undecoded, same rule as cdm_dump.
     */
    uint32_t stats_dump_status; /* AGXKMD_DIAG_EVCHAN_* vocabulary */
    uint32_t stats_msg_size;
    uint32_t stats_msg_count;
    uint32_t stats_rptr;
    uint32_t stats_wptr;
    uint32_t stats_dump_bytes;
    uint32_t stats_dump[64];

    /*
     * -----------------------------------------------------------------------
     * WHERE EXACTLY DID THE SUBMIT PATH STOP? (counters_version >= 6)
     *
     * v5 proved the pipe-channel wptr never advances (CL0 wptr == 0) and that
     * the fence is satisfied by the host wait timer, not the GPU. That is
     * compatible with every gate on the submit path rolling back to a zero
     * wptr -- op-acquire (KICKFW), staging (coordinator), the post-staging
     * notifier-threshold raise, or transport -- and nothing in v5 distinguishes
     * them. v6 records the breadcrumb and the per-gate NTSTATUS so the failed
     * gate is read directly off the query.
     *
     * last_submit_fate_sampled licenses the block: it is 1 only when the
     * device-context FateFence equals the Prepare-record Generation, i.e. the
     * fate belongs to the same submission the rest of the last_submit block
     * describes. A plain 0 means NOT SAMPLED (no completed submission, or a
     * newer submit overwrote the record), never "reached zero" -- the project
     * rule that a telemetry field must be able to say "not taken."
     * -----------------------------------------------------------------------
     */
    uint32_t last_submit_fate_sampled; /* 1 = fate block valid for Generation */
    uint32_t last_submit_reached;      /* highest gate reached; AGXKMD_DIAG_FATE_* */
    int32_t  last_submit_final_status;  /* NTSTATUS returned to the ioctl */
    int32_t  last_submit_op_acquire_status;  /* op-acquire (KICKFW) result */
    int32_t  last_submit_stage_status;       /* StagePreDoorbell return */
    int32_t  last_submit_threshold_status;    /* AgxkmdQueueMemoryNotifierThreshold */
    uint32_t last_submit_threshold_raise_rc;  /* ntasi_agx_notifier_threshold_raise rc */
    int32_t  last_submit_transport_status;    /* transport commit result */
    uint32_t last_submit_doorbell_sent_mask;   /* transport sent_pipe_mask */

    /*
     * -----------------------------------------------------------------------
     * WHY DID MATERIALIZE REFUSE? (counters_version >= 7)
     *
     * v6 answered "where": last_submit_reached == ENTRY with a non-zero
     * final_status, i.e. the submit died inside
     * AgxkmdSubmissionMemoryMaterialize -- after it published
     * DiagLastSubmit.Generation but before submit.c could mark MATERIALIZED.
     * The one observed status, STATUS_DEVICE_CONFIGURATION_ERROR, is what the
     * driver returns for a non-OK ntasi_agx_submission_materialize(), and the
     * core has 27 distinct returns that all collapse into it. v7 records the
     * core's own rc plus the resource facts validate_topology() gates on, so
     * the exact refusal is read off the query instead of guessed.
     *
     * materialize_rc_sampled licenses the block: 1 only when a materialize
     * call actually ran for this Generation. A plain 0 means NOT SAMPLED,
     * never "returned OK" -- OK is rc == 0 with sampled == 1.
     * -----------------------------------------------------------------------
     */
    uint32_t materialize_rc_sampled;  /* 1 = the rc/resource block is valid */
    int32_t  materialize_rc;          /* NTASI_AGX_SUBMISSION_MATERIALIZE_* */
    /* The validate_topology() inputs, captured where they are final. Each is
     * a value the gate actually tests, so a bad one names its own gate. */
    uint32_t materialize_vm_slot;         /* must be nonzero and < 64 */
    uint32_t materialize_tvb_block_count; /* must be nonzero and <= MAX */
    uint64_t materialize_notifier_dva;    /* must be nonzero, 8-aligned */
    uint64_t materialize_usc_exec_base;   /* must be nonzero, 8-aligned */
    uint64_t materialize_counter_base;
    uint64_t materialize_queue_info_dva[3]; /* per pipe; 8-aligned if armed */
    uint64_t materialize_stats_dva[3];      /* per pipe; 8-aligned if armed */
    /* The reservation-vs-plan comparison operands. ERR_RESERVATION fires when
     * these disagree, and only both sides say which one is wrong. */
    uint32_t materialize_plan_pipe_mask;
    uint32_t materialize_res_pipe_mask;
    uint32_t materialize_plan_command_count[3];
    uint32_t materialize_res_command_count[3];
    uint32_t materialize_plan_event_count[3];
    uint32_t materialize_res_event_count[3];
    uint32_t materialize_res_event_slot[3];
    uint32_t materialize_memory_command_count; /* memory->command_count */
    uint32_t materialize_bindings_command_count;
    uint32_t materialize_hw_command_count;     /* submit->hardware_command_count */

    uint32_t pad6; /* MBZ; ends the struct on its 8-byte boundary */

    /*
     * -----------------------------------------------------------------------
     * WHY DID PREPARE REFUSE? (counters_version >= 8)
     *
     * A render submit can mutate persistent queue state (for example grow
     * the TVB pool) and still fail before Materialize is entered.  In that
     * case the v7 materialize record necessarily describes the later command
     * that completed the Vulkan submit, not the render command that vanished.
     * Keep the most recent PREPARE failure as a separate, sticky record so a
     * later successful compute/copy command cannot erase the evidence.
     * -----------------------------------------------------------------------
     */
    uint32_t prepare_entries;
    uint32_t prepare_failures;
    uint32_t prepare_failure_stage; /* AGXKMD_DIAG_PREPARE_* */
    int32_t  prepare_failure_status; /* original NTSTATUS, before cleanup */
    uint32_t prepare_hw_command_count;
    uint32_t prepare_first_cmd_type;
    uint32_t prepare_initial_global_count;
    uint32_t prepare_initial_vm_count;
    uint32_t prepare_final_global_count;
    uint32_t prepare_final_vm_count;
    uint32_t prepare_required_tvb_blocks;
    uint32_t prepare_tpc_count;
    uint32_t prepare_has_render;
    uint32_t pad7; /* MBZ; aligns the u64 facts below */
    uint64_t prepare_scene_mask;
    uint64_t prepare_final_tpc_size;
    /* v9: sticky most-recent VM_BIND failure. Vulkan compute buffers bind fine,
     * but Honeykrisp's swapchain image bind is refused; this names the exact
     * KMD gate. vm_bind_failures is cumulative (0 = never failed), and the
     * sampled bit enforces the "must be able to say not taken" rule. */
    uint32_t vm_bind_failures;         /* cumulative count of refused VM_BINDs */
    uint32_t vm_bind_fail_sampled;     /* echoes vm_bind_failures; 0 = never failed */
    uint32_t vm_bind_failure_stage;    /* AGXKMD_DIAG_VMBIND_* */
    int32_t  vm_bind_failure_status;   /* NTSTATUS the KMD returned */
    uint32_t vm_bind_failure_op_index; /* 0xFFFFFFFF = header-level, no op yet */
    uint32_t vm_bind_last_vm_id;
    uint32_t vm_bind_last_num_binds;
    uint32_t vm_bind_op_flags;         /* the failing bind op's flags */
    uint32_t vm_bind_op_handle;        /* the failing bind op's GEM handle */
    uint64_t vm_bind_op_offset;        /* failing op offset (page-aligned?) */
    uint64_t vm_bind_op_range;         /* failing op range (page-aligned?) */
    uint64_t vm_bind_op_addr;          /* failing op GPU VA (page-aligned?) */
    /* v10: the pre-existing binding the failing op collided with, when the
     * refusal was AGXKMD_ERR_CONFLICT from AgxkmdObjBindingValidateBatch
     * (the swapchain image case). Zero if this failure was not a conflict or
     * the colliding record was not located. bo_handle=0 means "no conflict
     * recorded", since handles are 1-based. */
    uint32_t vm_bind_conflict_bo_handle; /* 0 = no conflict recorded */
    uint32_t vm_bind_conflict_flags;     /* READ/WRITE/SINGLE_PAGE of the colliding binding */
    uint64_t vm_bind_conflict_offset;    /* colliding binding's BO offset */
    uint64_t vm_bind_conflict_range;     /* colliding binding's range */
    uint64_t vm_bind_conflict_addr;      /* colliding binding's GPU VA */
    /* v11: teardown / resource-leak probe.  The render path (vkcube) leaks
     * kernel state across process exit: a second vkcube run fails at
     * vkEnumeratePhysicalDevices with "Failed to bind zero page" because the
     * first run's BO backing (MDLs + physical pages) was never released, so
     * the next MmAllocatePagesForMdlEx fails.  The close_* counters are
     * cumulative across file closes and name the exact retention path; the
     * objtable_*_in_use / bo_backing_in_use fields are sampled at query time
     * and show how much is currently leaked.  Compute (which waits on its
     * fence before exit) does not leak; render (whose present fails before it
     * waits on the render fence) does -- the difference is named here. */
    uint32_t close_vms_destroyed;
    uint32_t close_vms_retained;          /* vm had bo/queue/binding_count != 0 */
    uint32_t close_queues_destroyed;
    uint32_t close_queues_retained_busy; /* AgxkmdQueueHwDestroy != SUCCESS */
    uint32_t close_bos_released;          /* AgxkmdBoReleaseBacking succeeded */
    uint32_t close_bos_skipped_bindings; /* bo.binding_count != 0 at close */
    uint32_t close_bos_skipped_timestamp;/* timestampDeferred at close */
    uint32_t close_bindings_release_ok;  /* AgxkmdReleaseFileBindings SUCCESS */
    uint32_t close_bindings_release_fail;/* AgxkmdReleaseFileBindings failure */
    uint32_t objtable_vm_in_use;         /* live VM slots, sampled at query */
    uint32_t objtable_bo_in_use;         /* live BO slots, sampled at query */
    uint32_t objtable_queue_in_use;      /* live queue slots, sampled at query */
    uint32_t objtable_binding_in_use;    /* live binding records, sampled */
    uint32_t bo_backing_in_use;          /* live MDLs = leaked physical pages */
    /* v12: sticky last release-bindings failure inside AgxkmdReleaseFileBindings.
     * rel_bind_fail_step: 0=none recorded, 1=snapshot1, 2=alloc, 3=snapshot2,
     * 4=validate, 5=uat_bind, 6=commit. The op fields describe the op being
     * processed when the batch path failed (uat_bind/commit); for validate they
     * describe the first op of the failing batch. */
    uint32_t rel_bind_fail_step;
    uint32_t rel_bind_fail_status;       /* NTSTATUS of the failing step */
    uint32_t rel_bind_fail_vm_id;
    uint32_t rel_bind_fail_op_index;     /* op index within the VM's snapshot */
    uint64_t rel_bind_fail_op_addr;
    uint64_t rel_bind_fail_op_range;
    uint32_t rel_bind_fail_op_flags;
    /* v12: sticky last terminal firmware event. term_event_kind: 0=none recorded,
     * 1=FAULT, 2=TIMEOUT, 3=CHANNEL_ERROR. The pipe/slot/value/stamp fields name
     * where the firmware stopped; recover_rc is the NTSTATUS of the
     * AgxkmdCompletionTryRecoverFirmware attempt (0=ran and succeeded, nonzero or
     * -1=attempted-and-failed/not-run). */
    uint32_t term_event_count;
    uint32_t term_event_kind;
    uint32_t term_event_pipe_type;
    uint32_t term_event_slot;
    uint32_t term_event_value;
    uint32_t term_event_observed_stamp;
    int32_t term_event_timeout_slot;
    uint32_t term_event_fired_count;
    uint32_t term_event_fired_stamp0;
    int32_t term_event_recover_rc;
    /* v15 (0.13.0.17): the queue's notifier + workqueue rings AS OF THE FAULT.
     *
     * The plain notifier_ and wq_ fields above are sampled when the ioctl runs,
     * and by then the faulting queue is unpublished -- the driver resolves the
     * submission itself right after the terminal event, and teardown follows.
     * Every such read came back all-zero with notifier_sampled == 0, which
     * means NOT MEASURED, not "measured as zero". These fields are captured
     * inside the completion work item at the instant the terminal event is
     * recorded, so they survive teardown.
     *
     * term_event_queue_sampled is the licence and mirrors NotifierSampled:
     * bit0 = threshold read, bit1 = notifier read. 0 means the capture never
     * ran (no terminal event yet, or the queue was already gone) and the rest
     * of this block must be treated as absent rather than as zeros.
     *
     * WHAT THEY DECIDE. term_event_threshold vs term_event_notifier_cur_count
     * answers "did firmware withhold the completion because the notifier
     * threshold gated it?" -- Asahi documents that gate as the thing that
     * makes firmware go silent while still executing the work
     * (queue/mod.rs:284-330). term_event_wq_gpu_rptr/doneptr vs
     * term_event_wq_cpu_wptr answers "did firmware ever CONSUME the fragment
     * work item, or was it still sitting in the ring?" -- which separates a
     * fragment that ran and hung from one that was never dispatched. */
    uint32_t term_event_queue_sampled;
    uint32_t term_event_queue_id;
    uint64_t term_event_threshold;
    uint32_t term_event_notifier_generation;
    uint32_t term_event_notifier_cur_count;
    uint32_t term_event_wq_sampled;
    uint32_t term_event_wq_gpu_doneptr[3];
    uint32_t term_event_wq_gpu_rptr[3];
    uint32_t term_event_wq_cpu_wptr[3];
    /* v13 (0.13.0.15): sticky most-recent RENDER submit. DiagLastSubmit is
     * overwritten by the compute copy that follows a render, so the render
     * payload that faults the firmware is captured here. render_submit_count/
     * compute_submit_count are monotonic over the device lifetime.
     * last_render_generation is a fence (0 = no render seen). */
    uint32_t render_submit_count;
    uint32_t compute_submit_count;
    uint32_t last_render_generation;
    uint32_t last_render_pipe_mask;
    uint32_t last_render_event_slot[3];
    uint32_t last_render_start_stamp[3];
    uint32_t last_render_target_stamp[3];
    uint64_t last_render_vdm_ctrl_stream_base;
    uint32_t last_render_vertex_helper_binary;
    uint32_t last_render_vertex_helper_cfg;
    uint64_t last_render_vertex_helper_data;
    uint32_t last_render_fragment_helper_binary;
    uint32_t last_render_fragment_helper_cfg;
    uint64_t last_render_fragment_helper_data;
    uint32_t last_render_bg_usc;
    uint32_t last_render_bg_rsrc_spec;
    uint32_t last_render_eot_usc;
    uint32_t last_render_eot_rsrc_spec;
    uint32_t last_render_partial_bg_usc;
    uint32_t last_render_partial_bg_rsrc_spec;
    uint32_t last_render_partial_eot_usc;
    uint32_t last_render_partial_eot_rsrc_spec;
    uint64_t last_render_depth_base;
    uint64_t last_render_depth_stride;
    uint64_t last_render_stencil_base;
    uint64_t last_render_stencil_stride;
    uint64_t last_render_zls_ctrl;
    uint32_t last_render_isp_zls_pixels;
    uint16_t last_render_width_px;
    uint16_t last_render_height_px;
    uint16_t last_render_layers;
    uint8_t  last_render_samples;
    uint8_t  last_render_sample_size_b;
    uint64_t last_render_usc_exec_base;
    uint32_t last_render_tvb_block_count;
    uint32_t last_render_queue_id;
    /* v16 (0.13.0.19): what the driver PUBLISHED for the render, recorded in
     * the publication path. Queue ids are REUSED -- the render's queue is
     * destroyed after it faults and the trailing compute copy's new queue
     * reclaims the id -- so any fault-time sample of "the render's queue"
     * silently reads the copy's fresh rings instead. This block is the
     * render's own reservation and cannot be aliased by a later queue.
     * render_pub_sampled is the licence (0 = no render ever published).
     * render_pub_end_wptr[pipe] is the ring write pointer the render
     * committed for that pipe; render_pub_doorbell_mask is what the transport
     * actually rang; render_pub_threshold is the notifier gate right after the
     * render's own raise. Bit 0 = vertex pipe, bit 1 = fragment pipe. */
    /* v17: the RENDER submit ioctl's own fate (render_submit_reached uses the
     * AGXKMD_DIAG_FATE_* scale). The compute copy that trails every render
     * overwrites last_submit_*, so these are the only readable account of how
     * far the render's submit got. Sampled == 0 means no render submit was
     * ever completed and the rest is ABSENT, not zero. */
    /* The render's own materialize / ring-compose returns. Both are collapsed
     * to STATUS_DEVICE_CONFIGURATION_ERROR by the caller, so only these name
     * which one refused. Sampled == 0 means ABSENT, not zero. */
    uint32_t render_materialize_sampled;
    int32_t  render_materialize_rc;
    int32_t  render_ring_compose_rc;
    /* Which reconciliation refused and by how much. See
     * NTASI_AGX_MATERIALIZE_SITE_* in agx_submission_materialize.h: 5 =
     * ring-count (what this pass appended vs what the reservation promised),
     * 2 = topology command count, 6 = event ordinal. expected is the
     * reservation's promise, actual is what materialize produced. */
    uint32_t render_materialize_site;
    uint32_t render_materialize_pipe;
    uint32_t render_materialize_expected;
    uint32_t render_materialize_actual;
    uint32_t render_submit_sampled;
    uint32_t render_submit_reached;
    uint32_t render_submit_stage; /* AGXKMD_DIAG_RSUB_* */
    /* PublishBacking's guard, one bit per term in source order:
     * 0 Materialized==NULL, 1 ShadowRing==NULL, 2 BackingPublished,
     * 3 TpcPublished, 4 DetachedTpcValid, 5 !Global.Valid, 6 !Vm.Valid,
     * 7 Global tx not OPEN, 8 Vm tx not OPEN, 9 render/TpcPrepared mismatch,
     * 10 TpcVm tx not OPEN, 11 TpcVm.Valid without TpcPrepared.
     * sampled==0 means the guard was never reached. */
    uint32_t render_publish_guard_sampled;
    uint32_t render_publish_guard;
    /* Last call entered inside PublishBacking: 1 Vm publish, 2 TpcVm publish,
     * 3 TpcVm detach, 4 Global publish, 5 queue TPC publish, 99 completed. */
    uint32_t render_publish_step;
    /* The firmware's own log ring, newest messages last. Same shape as the
     * Stats dump. This is the last party that knows why the TA consumes a
     * vertex job and never signals idle. */
    int32_t  fwlog_dump_status;
    uint32_t fwlog_rptr;
    uint32_t fwlog_wptr;
    uint32_t fwlog_msg_size;
    uint32_t fwlog_msg_count;
    uint32_t fwlog_dump_bytes;
    uint64_t fwlog_dump[64];
    int32_t  render_submit_status;
    int32_t  render_submit_stage_status;
    int32_t  render_submit_op_acquire_status;
    uint32_t render_pub_stage;
    int32_t  render_pub_status;
    uint32_t render_pub_sampled;
    uint32_t render_pub_queue_id;
    uint32_t render_pub_pipe_mask;
    uint32_t render_pub_doorbell_mask;
    uint32_t render_pub_end_wptr[3];
    uint64_t render_pub_threshold;

    /* v24: LIVE sample of the last render queue's persistent TVB Buffer,
     * taken while this query runs -- not a sticky record. The TA stall posts
     * no event, no fault and no timeout, so nothing in the driver is ever
     * called back to snapshot state; the only way to see whether the firmware
     * touched the buffer manager is to look while it is still stuck.
     *
     * Every field below is firmware-written. live_buf_ctl_total/wptr are
     * seeded by the driver to the block count, so they are the exception:
     * compare them against live_buf_block_count. Reading gpu_counter,
     * gpu_page_ptr1/2, stats_max_pages or stats_gpu_c as nonzero proves the
     * TA reached the tiled vertex buffer. All still at their initial values
     * proves it never did, which separates "TA ran and hung in the control
     * stream" from "the firmware never started the TA at all".
     *
     * live_buf_sampled: bit0 Info, bit1 BlockControl, bit2 Stats. Zero means
     * the queue was gone or unreadable -- never report the values as zero. */
    uint32_t live_buf_sampled;
    uint32_t live_buf_queue_id;
    uint32_t live_buf_gpu_counter;
    int32_t  live_buf_last_id;
    int32_t  live_buf_cur_id;
    uint32_t live_buf_gpu_counter2;
    uint32_t live_buf_page_count;
    uint32_t live_buf_block_count;
    uint32_t live_buf_last_page;
    uint32_t live_buf_gpu_page_ptr1;
    uint32_t live_buf_gpu_page_ptr2;
    uint32_t live_buf_ctl_total;
    uint32_t live_buf_ctl_wptr;
    uint32_t live_buf_ctl_unk;
    uint32_t live_buf_stats_max_pages;
    uint32_t live_buf_stats_max_b;
    uint32_t live_buf_stats_overflow;
    uint32_t live_buf_stats_gpu_c;
    uint32_t live_buf_stats_reset;

    /* v24: the last render's VDM control stream, translated and dumped in the
     * render queue's own VM. Compute exonerates usc_exec_base and the CDM
     * stream, so the VDM stream is the one input the stalling TA consumes that
     * a working compute never touches. Three outcomes, all decisive:
     *   walk fails            -> the TA is fetching from an unmapped VA
     *   dump is all zeroes    -> Mesa handed us an empty stream
     *   dump has real opcodes -> the stream is real and the fault is elsewhere
     * live_vdm_walk_status is enum ntasi_agx_uat_status; live_vdm_dump_status
     * is AGXKMD_DIAG_CDM_*. */
    uint64_t live_vdm_va;
    uint64_t live_vdm_pa;
    uint32_t live_vdm_vm_id;
    int32_t  live_vdm_walk_status;
    uint32_t live_vdm_mapped;
    uint32_t live_vdm_dump_bytes;
    uint32_t live_vdm_dump_status;
    uint32_t live_vdm_bo_handle;
    uint32_t live_vdm_dump[64];

    /* v25: the six vertex-only buffers the TA writes into, translated in the
     * render VM. Index: 0 scene, 1 tvb_tilemap, 2 tvb_heapmeta,
     * 3 render_preempt, 4 aux_fb, 5 tpc. A zero VA means the role was never
     * bound; a zero PA with a nonzero VA means it is bound but UNMAPPED --
     * which is exactly what a TA that starts, writes one tile and dies
     * without a fault report would look like. */
    /* v26: the tile geometry the driver actually computed for the stalled
     * render, plus the Mesa cmdbuf inputs it came from. Every one of these was
     * previously only ever checked by recomputing it on the host from ASSUMED
     * inputs; a wrong utile size or sample count yields a self-consistent but
     * wrong tiling, which is exactly a TA that starts and never finishes. */
    /* v27: the buffer manager's own pointers, walked in the render VM. If
     * the hardware cannot read the page/block lists or reach the TVB blocks,
     * the TA can never take a page: it starts, allocates nothing, and waits
     * forever without faulting -- the exact observed stall. */
    /* v27: the firmware-global buffer_mgr_ctl table's two mappings, walked
     * in the KERNEL context (vm 0). The hardware buffer manager reads the
     * LOW (0x2000000000, GPU-shared) alias; the firmware reads the HIGH
     * (0xffffffaeffff0000, fw-shared) alias. Compute never touches either,
     * so a broken LOW mapping stalls exactly and only the TA. */
    uint32_t live_globals_fault_control;
    uint32_t live_globals_do_init;
    uint32_t live_globals_sampled;
    uint32_t live_globals_pad;
    uint32_t live_bmctl_words[16]; /* buffer_mgr_ctl[0..3], 0x10 each */
    uint32_t live_gpuctx_words[12]; /* gpu_context first 0x30 bytes */
    uint32_t live_gpuctx_sampled;
    uint32_t live_bmctl_words_sampled;
    uint64_t live_bmctl_pa[2]; /* low, high */
    int32_t  live_bmctl_walk[2];
    uint32_t live_bmctl_mapped; /* bit0 low, bit1 high */
    uint32_t live_bmctl_pad;
    uint64_t live_bm_va[3]; /* page_list, block_list, tvb_block0 */
    uint64_t live_bm_pa[3];
    int32_t  live_bm_walk_status[3];
    uint32_t live_bm_mapped; /* bit per index */
    uint32_t live_qi_sampled; /* bit pipe: vertex, fragment */
    uint32_t live_qi_words[2][44];
    uint32_t live_ring_words[2][7];
    uint32_t live_ti_tiles_x;
    uint32_t live_ti_tiles_y;
    uint32_t live_ti_tiles_per_mtile_x;
    uint32_t live_ti_tiles_per_mtile_y;
    uint32_t live_ti_rgn_size;
    uint32_t live_ti_tpc_stride;
    uint32_t live_ti_utile_config;
    uint32_t live_ti_te_screen;
    uint32_t live_ti_te_mtile1;
    uint32_t live_ti_te_mtile2;
    uint32_t live_ti_target_max;
    uint32_t live_ti_tiling_control;
    uint32_t live_ti_min_tvb_blocks;
    uint32_t live_ti_meta1_blocks;
    uint64_t live_ti_tilemap_size;
    uint64_t live_ti_tpc_size;
    uint32_t live_ti_ppp_ctrl;
    uint32_t live_ti_utile_w;
    uint32_t live_ti_utile_h;
    uint32_t live_ti_valid;
    uint32_t live_num_clusters_total;
    uint32_t live_render_clustering;
    uint64_t term_fault_info; /* SGX 0xd8c0 at terminal-event time */
    uint64_t term_fault_addr; /* SGX 0xd8c8 at terminal-event time */
    uint64_t live_fault_info; /* SGX 0xd8c0 (G14X) */
    uint64_t live_fault_addr; /* SGX 0xd8c8 (G14X) */
    uint64_t live_fw_halt_count;
    uint32_t live_fw_halted;
    uint32_t live_fw_resume;
    uint32_t live_fw_unk_ctr;
    uint32_t live_fw_unk40;
    uint32_t live_fw_status_valid;
    uint32_t live_fw_pad;
    uint64_t live_ppp_va[4];
    uint64_t live_ppp_pa[4];
    int32_t  live_ppp_walk_status[4];
    uint32_t live_ppp_words[4];
    uint32_t live_ppp_count;
    uint32_t live_ppp_mapped;
    uint64_t live_pipeline_va;
    uint64_t live_pipeline_pa;
    uint32_t live_pipeline_offset;
    int32_t  live_pipeline_walk_status;
    uint32_t live_pipeline_mapped;
    uint32_t live_pipeline_pad;
    uint64_t live_usc_va;
    uint64_t live_usc_pa;
    int32_t  live_usc_walk_status;
    uint32_t live_usc_mapped;
    uint64_t live_tvb_va[8];
    uint64_t live_tvb_pa[8];
    int32_t  live_tvb_walk_status[8];
    uint32_t live_tvb_mapped; /* bit per index */
};

/* last_submit_reached. The highest gate the submit path passed before it
 * either returned success or rolled back. Each gate writes its own value only
 * on success, so the value names the exact stage that stopped. */
#define AGXKMD_DIAG_FATE_ENTRY              0u
#define AGXKMD_DIAG_FATE_MATERIALIZED       1u /* Prepare/Materialize/PublishBacking done */
#define AGXKMD_DIAG_FATE_OWNER_ARMED       2u /* completion owner armed */
#define AGXKMD_DIAG_FATE_OP_ACQUIRED        3u /* KICKFW op-acquire accepted */
#define AGXKMD_DIAG_FATE_STAGED             4u /* coordinator wrote queue+channel+wptr */
#define AGXKMD_DIAG_FATE_THRESHOLD_RAISED   5u /* notifier threshold raised */
#define AGXKMD_DIAG_FATE_TRANSPORT_COMMITTED 6u /* per-pipe doorbell(s) accepted */
#define AGXKMD_DIAG_FATE_RETURNED_SUCCESS   7u /* ioctl returned STATUS_SUCCESS */

/*
 * render_pub_stage. The gate inside
 * AgxkmdSubmissionPublicationStagePreDoorbellLocked that the RENDER reached.
 * Every gate in that function returns the same STATUS_INVALID_DEVICE_STATE,
 * so the status alone cannot name one. Recorded only for submissions that arm
 * a render pipe (mask bit 0 or 1), and never overwritten by the compute copy
 * that follows. RAISED is the success terminal.
 */
#define AGXKMD_DIAG_RPUB_NONE          0u /* no render publication seen */
#define AGXKMD_DIAG_RPUB_ENTERED       1u /* entered with a render pipe armed */
#define AGXKMD_DIAG_RPUB_QUEUE_LEDGER  2u /* queue ledger/generation gate passed */
#define AGXKMD_DIAG_RPUB_COMPLETION    3u /* completion view obtained */
#define AGXKMD_DIAG_RPUB_SHADOW_MATCH  4u /* shadow token/id/gen/pipe_mask matched */
#define AGXKMD_DIAG_RPUB_WPTR_MATCH    5u /* shadow end_wptr == reservation end_wptr */
#define AGXKMD_DIAG_RPUB_OWNER         6u /* owner snapshot taken */
#define AGXKMD_DIAG_RPUB_RINGS         7u /* ring live view obtained */
#define AGXKMD_DIAG_RPUB_RESOURCES     8u /* queue submission resources resolved */
#define AGXKMD_DIAG_RPUB_CHANNELS      9u /* per-pipe channel views mapped */
#define AGXKMD_DIAG_RPUB_PREPARED     10u /* coordinator prepare accepted */
#define AGXKMD_DIAG_RPUB_STAGED       11u /* coordinator stage accepted */
#define AGXKMD_DIAG_RPUB_THRESHOLD    12u /* threshold buffer resolved */
#define AGXKMD_DIAG_RPUB_RAISED       13u /* threshold raised -- success */

/* AgxkmdSubmissionMemoryPrepare stage being attempted when its sticky failure
 * record was captured.  SUCCESS is never a failure-stage value. */
#define AGXKMD_DIAG_PREPARE_NONE          0u
#define AGXKMD_DIAG_PREPARE_PLAN_INITIAL  1u
#define AGXKMD_DIAG_PREPARE_TVB_GROW      2u
#define AGXKMD_DIAG_PREPARE_SCENE_BEGIN   3u
#define AGXKMD_DIAG_PREPARE_PLAN_FINAL    4u
#define AGXKMD_DIAG_PREPARE_TOPOLOGY      5u
#define AGXKMD_DIAG_PREPARE_GLOBAL_HEAP   6u
#define AGXKMD_DIAG_PREPARE_VM_HEAP       7u
#define AGXKMD_DIAG_PREPARE_TPC_VM_HEAP   8u
#define AGXKMD_DIAG_PREPARE_TPC_QUEUE     9u
#define AGXKMD_DIAG_PREPARE_TPC_RESOLVE  10u
#define AGXKMD_DIAG_PREPARE_BINDINGS     11u
/* The live InitBuffer conditions disagreed with the prediction the reservation
 * was sized from. The ring window would be the wrong size, so the submission is
 * refused here rather than corrupting end_wptr. */
#define AGXKMD_DIAG_PREPARE_INIT_PREDICTION 12u

/* render_submit_stage: the post-materialize gate a RENDER submission reached.
 * These were unreachable for renders until the reservation stopped miscounting
 * the vertex-pipe InitBuffer entry. 0 = none recorded. */
#define AGXKMD_DIAG_RSUB_NONE               0u
#define AGXKMD_DIAG_RSUB_PUBLISH_BACKING    1u
#define AGXKMD_DIAG_RSUB_DETACH_COMPLETION  2u
#define AGXKMD_DIAG_RSUB_MEMORY_RELEASE     3u
#define AGXKMD_DIAG_RSUB_OWNER_REGISTER     4u
#define AGXKMD_DIAG_RSUB_OWNER_ARM          5u

/* AgxkmdIoctlVmBind stage being attempted when its sticky failure record was
 * captured.  SUCCESS is never a failure-stage value.  These mirror the gate
 * order in src/driver/ioctl_vm.c so that vm_bind_failure_stage names the exact
 * point that refused the bind.  Vulkan compute buffers bind fine, but
 * Honeykrisp's swapchain image bind is refused; this is the probe that names
 * the refusing gate. */
#define AGXKMD_DIAG_VMBIND_NONE           0u  /* never failed */
#define AGXKMD_DIAG_VMBIND_HEADER        1u  /* agxkmd_validate_vm_bind_header */
#define AGXKMD_DIAG_VMBIND_NOT_OWN_VM     2u  /* AgxkmdFileOwnsVm */
#define AGXKMD_DIAG_VMBIND_VM_LOOKUP      3u  /* AgxkmdObjVmLookup */
#define AGXKMD_DIAG_VMBIND_ALLOC_OPS      4u  /* ExAllocatePool2 (bind array) */
#define AGXKMD_DIAG_VMBIND_COPYIN        5u  /* AgxkmdCopyInFromUser */
#define AGXKMD_DIAG_VMBIND_VALIDATE_OP    6u  /* agxkmd_validate_gem_bind_op */
#define AGXKMD_DIAG_VMBIND_NOT_OWN_BO     7u  /* AgxkmdFileOwnsBo */
#define AGXKMD_DIAG_VMBIND_BO_LOOKUP      8u  /* AgxkmdObjBoLookup */
#define AGXKMD_DIAG_VMBIND_BINDLOCK       9u  /* WdfWaitLockAcquire */
#define AGXKMD_DIAG_VMBIND_VALIDATE_BATCH 10u /* AgxkmdObjBindingValidateBatch */
#define AGXKMD_DIAG_VMBIND_UAT_BIND       11u /* AgxkmdUatBindBatch */
#define AGXKMD_DIAG_VMBIND_COMMIT         12u /* AgxkmdObjBindingCommitBatch */
/* op_index sentinel: header-level failures have no op yet. */
#define AGXKMD_DIAG_VMBIND_OP_INDEX_NONE  0xFFFFFFFFu

/* event_chan_status. Every non-read says which non-read it was. */
#define AGXKMD_DIAG_EVCHAN_NOT_ATTEMPTED 0u
#define AGXKMD_DIAG_EVCHAN_OK            1u
/* The initdata graph is not built or not published; there is no channel. */
#define AGXKMD_DIAG_EVCHAN_NO_INITDATA   2u
/* The shared allocation has no live CPU mapping to read through. */
#define AGXKMD_DIAG_EVCHAN_NOT_MAPPED    3u
/* The channel layout could not be computed. */
#define AGXKMD_DIAG_EVCHAN_LAYOUT_FAILED 4u
/* The layout's offsets fall outside the allocation. */
#define AGXKMD_DIAG_EVCHAN_OUT_OF_RANGE  5u
/* A read through the mapping faulted (SEH-caught: firmware teardown/race left
 * the CPU VA present but no longer backed). Diagnostic-only; not a defect in
 * the thing being sampled. */
#define AGXKMD_DIAG_EVCHAN_MAP_FAILED    6u

/*
 * Bumped whenever a counter is added, removed or given different semantics.
 * A reader must compare for equality, not >=: an unrecognised version means
 * the fields do not mean what the reader thinks, which is worse than absent.
 */
#define AGXKMD_DIAG_COUNTERS_VERSION 24u

/* counter_flags. Each is a fact read from live device state at query time. */
/* A WDFINTERRUPT exists at all. Cleared when the calibration/stage gate
 * refused to create one -- in which case isr_entries == 0 is expected and
 * says nothing about interrupt delivery. */
#define AGXKMD_DIAG_C_MAILBOX_INTERRUPT (1u << 0)
/* AgxkmdEvtDeviceD0EntryPostInterruptsEnabled ran, i.e. IoConnectInterruptEx
 * ACCEPTED every interrupt on this device. Proof of connection, NOT of
 * delivery -- which is the whole reason isr_entries exists. */
#define AGXKMD_DIAG_C_INTERRUPTS_CONNECTED (1u << 1)
#define AGXKMD_DIAG_C_FIRMWARE_BOOTED (1u << 2)
#define AGXKMD_DIAG_C_ASC_CPU_STARTED (1u << 3)
#define AGXKMD_DIAG_C_RTKIT_INITIALIZED (1u << 4)
/* The completion path is fail-closed. Every subsequent ISR entry drains and
 * discards, and no event is interpreted. */
#define AGXKMD_DIAG_C_COMPLETION_POISONED (1u << 5)
/* The ISR could not drain the hardware FIFO within its bound, or the ring
 * filled. Either desynchronizes the RTKit protocol. */
#define AGXKMD_DIAG_C_MAILBOX_OVERFLOW (1u << 6)
/* The sync-wait poll timer is armed right now. */
#define AGXKMD_DIAG_C_SYNC_TIMER_ARMED (1u << 7)

/* cdm_dump_status values. */
#define AGXKMD_DIAG_CDM_NOT_ATTEMPTED 0u /* no compute command, or base 0 */
#define AGXKMD_DIAG_CDM_OK            1u /* cdm_dump_bytes are real bytes */
#define AGXKMD_DIAG_CDM_UNTRANSLATED  2u /* no valid leaf PTE for the base */
#define AGXKMD_DIAG_CDM_MAP_FAILED    3u /* MmMapIoSpaceEx refused the page */
#define AGXKMD_DIAG_CDM_RANGE_EMPTY   4u /* stream/page window under 4 bytes */
/*
 * The page's EXISTING cache attribute could not be established, so no mapping
 * was attempted. This is a refusal, not a failure.
 *
 * On ARM64 a second mapping of a page under a different cacheability than the
 * one it already has is an attribute alias, and Windows bugchecks rather than
 * returning a wrong read. Measured on J414s 2026-08-06: a probe that mapped a
 * write-combining BO page as cached took the machine down with an SMC/PSCI
 * reset. A diagnostic that can crash the box is worse than one that declines,
 * so the read is only ever attempted when the backing BO -- and therefore the
 * attribute the page already carries -- is known.
 */
#define AGXKMD_DIAG_CDM_ATTR_UNKNOWN  5u

/* mailbox_state values (v5). */
#define AGXKMD_DIAG_MBX_NOT_SAMPLED 0u /* transport not safely readable */
#define AGXKMD_DIAG_MBX_EMPTY       1u /* FIFO read; nothing pending */
#define AGXKMD_DIAG_MBX_PENDING     2u /* >=1 message sitting undelivered */

#endif /* NTASI_KMD_DIAG_H */
