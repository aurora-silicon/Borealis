/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Standalone AGXKMD_DIAG_SUBMIT_QUERY issuer.
 *
 * WHY THIS EXISTS. Until 0.12.0.0 the only code that issued the submit
 * diag query was the UMD's NTAGX_FENCE_LOG=1 path -- so the query could
 * never be exercised, or its counters read, without also running a full
 * Vulkan submission. When that combination bugchecked (the 0.11.0.0
 * paged-snapshot 0xD1), there was no way to separate "the query crashes"
 * from "the query racing a live submission crashes". This tool is the
 * separator: it opens \\.\AGXKMD, issues exactly one query with no
 * submission anywhere in flight, and prints the counters that decide the
 * current investigation:
 *
 *   event_chan_status/rptr/wptr  did firmware ever post a completion?
 *   isr_entries / drain polls    did an RX doorbell ever arrive / drain run?
 *   devctrl_*                    did firmware consume DeviceControl?
 *
 * Issuing the query also makes the driver sample the four RX-channel
 * watermarks (EVENT/FWLOG/KTRACE/STATS) into the AXGT registry record and
 * republish it, so a `reg` capture taken after running this tool carries
 * MEASURED values -- including the FWLOG wptr, which is not in this reply.
 *
 * Freestanding like agx-hardware-probe.c: no CRT, kernel32 only.
 */

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <stdint.h>

#include "kmd_diag.h"

static HANDLE g_stdout;
static HANDLE g_device = INVALID_HANDLE_VALUE;

static void
zero_bytes(void *pointer, uint32_t size)
{
    volatile uint8_t *bytes = (volatile uint8_t *)pointer;

    while (size-- != 0)
        *bytes++ = 0;
}

static void
write_bytes(const char *text, DWORD length)
{
    DWORD written;

    if (g_stdout != NULL && g_stdout != INVALID_HANDLE_VALUE)
        (void)WriteFile(g_stdout, text, length, &written, NULL);
}

static void
write_text(const char *text)
{
    DWORD length = 0;

    while (text[length] != '\0')
        length++;
    write_bytes(text, length);
}

static void
write_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char output[18];
    uint32_t i;

    output[0] = '0';
    output[1] = 'x';
    for (i = 0; i < 16; i++)
        output[2 + i] = digits[(value >> ((15u - i) * 4u)) & 0xfu];
    write_bytes(output, sizeof(output));
}

static void
write_u32(uint32_t value)
{
    char output[10];
    uint32_t length = 0;

    do {
        output[length++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0);
    while (length != 0) {
        length--;
        write_bytes(&output[length], 1);
    }
}

static void
write_key_u32(const char *key, uint32_t value)
{
    write_text(key);
    write_u32(value);
    write_text("\r\n");
}

static void
write_key_s32(const char *key, int32_t value)
{
    write_text(key);
    if (value < 0) {
        write_text("-");
        write_u32((uint32_t)(-(int64_t)value));
    } else {
        write_u32((uint32_t)value);
    }
    write_text("\r\n");
}

static void
write_key_hex64(const char *key, uint64_t value)
{
    write_text(key);
    write_hex64(value);
    write_text("\r\n");
}

__declspec(noreturn) static void
fail_last_error(const char *operation)
{
    DWORD error = GetLastError();

    write_text("FAIL operation=");
    write_text(operation);
    write_text(" win32_error=");
    write_hex64(error);
    write_text("\r\n");
    if (g_device != INVALID_HANDLE_VALUE)
        CloseHandle(g_device);
    ExitProcess(1);
}

/* The query struct is ~2.5 KiB with its dump windows; keep it out of the
 * stack in a zero-initialised image section. */
static struct agxkmd_diag_submit_query g_query;

int
mainCRTStartup(void)
{
    DWORD returned = 0;

    g_stdout = GetStdHandle(STD_OUTPUT_HANDLE);

    g_device = CreateFileA("\\\\.\\AGXKMD", GENERIC_READ | GENERIC_WRITE, 0,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_device == INVALID_HANDLE_VALUE)
        fail_last_error("open-agxkmd");

    zero_bytes(&g_query, sizeof(g_query));
    /* Optional single argument: a hex GPU VA to dump (probe_va). Lets the
     * USC pipeline / linked CDM chunk be read while --linger-ms keeps the
     * owning process alive. Freestanding: parse the raw command line. */
    {
        const char *cl = GetCommandLineA();
        uint64_t va = 0;
        int seen = 0, inTok = 0, tok = 0;

        while (*cl) {
            if (*cl == ' ') { inTok = 0; }
            else { if (!inTok) { inTok = 1; tok++; } }
            if (tok == 2 && inTok) {
                char c = *cl;
                if (c == '0' && (cl[1] == 'x' || cl[1] == 'X')) { cl += 2; continue; }
                if (c >= '0' && c <= '9') { va = va * 16u + (uint64_t)(c - '0'); seen = 1; }
                else if (c >= 'a' && c <= 'f') { va = va * 16u + (uint64_t)(c - 'a' + 10); seen = 1; }
                else if (c >= 'A' && c <= 'F') { va = va * 16u + (uint64_t)(c - 'A' + 10); seen = 1; }
            }
            cl++;
        }
        if (seen)
            g_query.probe_va = va;
    }
    /* queue_id 0 = report whatever was captured last; probe_va 0 = no
     * physical probe; pad0 MBZ. */
    if (!DeviceIoControl(g_device, AGXKMD_DIAG_SUBMIT_QUERY_CTL, &g_query,
                         sizeof(g_query), &g_query, sizeof(g_query),
                         &returned, NULL))
        fail_last_error("submit-query");
    if (returned < sizeof(g_query)) {
        write_key_u32("FAIL short_reply_bytes=", (uint32_t)returned);
        CloseHandle(g_device);
        ExitProcess(1);
    }

    write_key_u32("counters_version=", g_query.counters_version);
    write_key_hex64("counter_flags=", g_query.counter_flags);

    /* The decision fields, in decision order. */
    write_key_u32("event_chan_status=", g_query.event_chan_status);
    write_key_u32("event_chan_rptr=", g_query.event_chan_rptr);
    write_key_u32("event_chan_wptr=", g_query.event_chan_wptr);
    write_key_hex64("event_chan_state_dva=", g_query.event_chan_state_dva);
    write_key_hex64("event_chan_ring_dva=", g_query.event_chan_ring_dva);

    write_key_u32("isr_entries=", g_query.isr_entries);
    write_key_u32("isr_claims=", g_query.isr_claims);
    write_key_u32("isr_messages=", g_query.isr_messages);
    write_key_u32("isr_workitem_queues=", g_query.isr_workitem_queues);
    write_key_u32("interrupt_workitem_entries=",
                  g_query.interrupt_workitem_entries);
    write_key_u32("event_drain_polls=", g_query.event_drain_polls);
    write_key_u32("event_drain_events=", g_query.event_drain_events);

    write_key_u32("devctrl_valid=", g_query.devctrl_valid);
    write_key_u32("devctrl_rptr=", g_query.devctrl_rptr);
    write_key_u32("devctrl_wptr=", g_query.devctrl_wptr);
    write_key_u32("devctrl_poll_count=", g_query.devctrl_poll_count);

    write_key_u32("submit_ioctl_entries=", g_query.submit_ioctl_entries);
    write_key_u32("materialize_entries=", g_query.materialize_entries);
    write_key_u32("prepare_entries=", g_query.prepare_entries);
    write_key_u32("prepare_failures=", g_query.prepare_failures);
    write_key_u32("captured_generation=", g_query.generation);
    write_key_hex64("capture_flags=", g_query.flags);
    write_key_u32("captured_queue_id=", g_query.captured_queue_id);
    write_key_u32("captured_vm_slot=", g_query.vm_slot);
    write_key_u32("hardware_command_count=", g_query.hardware_command_count);
    write_key_hex64("usc_exec_base=", g_query.usc_exec_base);
    write_key_hex64("usc_exec_base_pa=", g_query.usc_exec_base_pa);
    write_key_hex64("cdm_ctrl_stream_base=", g_query.cdm_ctrl_stream_base);
    write_key_hex64("cdm_ctrl_stream_base_pa=",
                    g_query.cdm_ctrl_stream_base_pa);
    write_key_hex64("cdm_ctrl_stream_end=", g_query.cdm_ctrl_stream_end);
    write_key_hex64("compute_flags=", g_query.compute_flags);
    write_key_hex64("sampler_heap=", g_query.sampler_heap);
    write_key_hex64("helper_data=", g_query.helper_data);
    write_key_u32("helper_binary=", g_query.helper_binary);
    write_key_u32("helper_cfg=", g_query.helper_cfg);
    write_key_u32("usc_window_bindings=", g_query.usc_window_bindings);
    write_key_hex64("usc_window_lowest_va=", g_query.usc_window_lowest_va);
    write_key_hex64("usc_window_highest_end=",
                    g_query.usc_window_highest_end);
    write_key_u32("cdm_walk_status=", (uint32_t)g_query.cdm_walk_status);
    write_key_u32("cdm_bo_handle=", g_query.cdm_bo_handle);
    write_key_u32("cdm_dump_status=", g_query.cdm_dump_status);
    write_key_u32("cdm_dump_bytes=", g_query.cdm_dump_bytes);
    if (g_query.cdm_dump_bytes != 0) {
        uint32_t words = (g_query.cdm_dump_bytes + 3u) / 4u;

        if (words > 64u)
            words = 64u;
        write_text("cdm_dump=");
        for (uint32_t w = 0; w < words; w++) {
            write_hex64(g_query.cdm_dump[w]);
            write_text(w + 1u == words ? "\r\n" : " ");
        }
    }

    /* --- what signals the fence, and what noticed it --- */
    write_key_u32("outcome_dispatch_entries=",
                  g_query.outcome_dispatch_entries);
    write_key_u32("outcome_signals_hardware=",
                  g_query.outcome_signals_hardware);
    write_key_u32("outcome_signals_host=", g_query.outcome_signals_host);
    write_key_u32("output_signal_calls=", g_query.output_signal_calls);
    write_key_u32("output_arm_calls=", g_query.output_arm_calls);
    write_key_u32("output_arm_binary=", g_query.output_arm_binary);
    write_key_u32("output_arm_timeline=", g_query.output_arm_timeline);
    write_key_u32("sync_wait_pends=", g_query.sync_wait_pends);
    write_key_u32("sync_wait_timer_starts=", g_query.sync_wait_timer_starts);
    write_key_u32("sync_wait_timer_entries=",
                  g_query.sync_wait_timer_entries);
    write_key_u32("sync_wait_completions=", g_query.sync_wait_completions);
    write_key_u32("sync_wait_completions_from_timer=",
                  g_query.sync_wait_completions_from_timer);

    /* --- wait forensics --- */
    write_key_u32("syncobj_wait_ioctl_entries=",
                  g_query.syncobj_wait_ioctl_entries);
    write_key_u32("syncobj_timeline_wait_ioctl_entries=",
                  g_query.syncobj_timeline_wait_ioctl_entries);
    write_key_u32("wait_eval_entries=", g_query.wait_eval_entries);
    write_key_u32("wait_eval_satisfied=", g_query.wait_eval_satisfied);
    write_key_u32("wait_eval_satisfied_pre_submit=",
                  g_query.wait_eval_satisfied_pre_submit);
    write_key_u32("wait_eval_satisfied_post_submit=",
                  g_query.wait_eval_satisfied_post_submit);
    write_key_u32("wait_eval_pending=", g_query.wait_eval_pending);
    write_key_u32("wait_eval_enoent=", g_query.wait_eval_enoent);
    write_key_u32("wait_eval_timeout=", g_query.wait_eval_timeout);
    write_key_u32("wait_eval_error=", g_query.wait_eval_error);
    write_key_u32("syncobj_create_calls=", g_query.syncobj_create_calls);
    write_key_u32("syncobj_create_signaled=",
                  g_query.syncobj_create_signaled);
    write_key_u32("syncobj_create_signaled_pre_submit=",
                  g_query.syncobj_create_signaled_pre_submit);
    write_key_u32("syncobj_signal_calls=", g_query.syncobj_signal_calls);
    write_key_u32("syncobj_reset_calls=", g_query.syncobj_reset_calls);
    write_key_u32("syncobj_timeline_signal_calls=",
                  g_query.syncobj_timeline_signal_calls);

    write_key_u32("inline_valid=", g_query.inline_valid);
    if (g_query.inline_valid != 0) {
        write_key_u32("inline_submit_entries_at_capture=",
                      g_query.inline_submit_entries_at_capture);
        write_key_u32("inline_from_timeline_ioctl=",
                      g_query.inline_from_timeline_ioctl);
        write_key_u32("inline_handle=", g_query.inline_handle);
        write_key_u32("inline_count=", g_query.inline_count);
        write_key_hex64("inline_flags=", g_query.inline_flags);
        write_key_u32("inline_first_index=", g_query.inline_first_index);
        write_key_u32("inline_obj_in_use=", g_query.inline_obj_in_use);
        write_key_u32("inline_obj_kind=", g_query.inline_obj_kind);
        write_key_u32("inline_binary_signaled=",
                      g_query.inline_binary_signaled);
        write_key_u32("inline_submission_refs=",
                      g_query.inline_submission_refs);
        write_key_hex64("inline_requested_point=",
                        g_query.inline_requested_point);
        write_key_hex64("inline_signaled_point=",
                        g_query.inline_signaled_point);
        write_key_hex64("inline_submitted_point=",
                        g_query.inline_submitted_point);
        write_key_hex64("inline_timeout_nsec=",
                        (uint64_t)g_query.inline_timeout_nsec);
    }

    /* --- v5: where in the pipeline does firmware stop? --- */
    write_key_hex64("pipe_chan_sampled=", g_query.pipe_chan_sampled);
    for (uint32_t chan = 0; chan < 12; chan++) {
        static const char *names[12] = {
            "TA0", "3D0", "CL0", "TA1", "3D1", "CL1",
            "TA2", "3D2", "CL2", "TA3", "3D3", "CL3",
        };

        if ((g_query.pipe_chan_sampled & (1u << chan)) == 0)
            continue;
        write_text("pipe_chan_");
        write_text(names[chan]);
        write_text("_rptr_wptr=");
        write_u32(g_query.pipe_chan_rptr[chan]);
        write_text(" ");
        write_u32(g_query.pipe_chan_wptr[chan]);
        write_text("\r\n");
    }
    write_key_hex64("wq_sampled=", g_query.wq_sampled);
    for (uint32_t pipe = 0; pipe < 3; pipe++) {
        static const char *pipes[3] = { "vtx", "frag", "comp" };

        if ((g_query.wq_sampled & (1u << pipe)) == 0)
            continue;
        write_text("wq_");
        write_text(pipes[pipe]);
        write_text("_done_rptr_wptr=");
        write_u32(g_query.wq_gpu_doneptr[pipe]);
        write_text(" ");
        write_u32(g_query.wq_gpu_rptr[pipe]);
        write_text(" ");
        write_u32(g_query.wq_cpu_wptr[pipe]);
        write_text("\r\n");
    }
    write_key_u32("notifier_sampled=", g_query.notifier_sampled);
    write_key_u32("notifier_queue_id=", g_query.notifier_queue_id);
    write_key_hex64("notifier_threshold=", g_query.notifier_threshold);
    write_key_u32("notifier_generation=", g_query.notifier_generation);
    write_key_u32("notifier_cur_count=", g_query.notifier_cur_count);
    write_key_hex64("last_submit_pipe_mask=",
                    g_query.last_submit_pipe_mask);
    write_key_u32("last_submit_notification_count=",
                  g_query.last_submit_notification_count);
    for (uint32_t pipe = 0; pipe < 3; pipe++) {
        static const char *pipes[3] = { "vtx", "frag", "comp" };

        if (g_query.last_submit_event_slot[pipe] == 0xffffffffu)
            continue;
        write_text("last_submit_");
        write_text(pipes[pipe]);
        write_text("_slot_start_target=");
        write_u32(g_query.last_submit_event_slot[pipe]);
        write_text(" ");
        write_hex64(g_query.last_submit_start_stamp[pipe]);
        write_text(" ");
        write_hex64(g_query.last_submit_target_stamp[pipe]);
        write_text("\r\n");
    }
    /* v6: the gate the last submit stopped at. fate_sampled=0 means no
     * completed submission's fate is available (NOT SAMPLED, not "zero"). */
    write_key_u32("last_submit_fate_sampled=",
                  g_query.last_submit_fate_sampled);
    if (g_query.last_submit_fate_sampled) {
        static const char *fate[] = {
            "ENTRY", "MATERIALIZED", "OWNER_ARMED", "OP_ACQUIRED",
            "STAGED", "THRESHOLD_RAISED", "TRANSPORT_COMMITTED",
            "RETURNED_SUCCESS"
        };
        uint32_t r = g_query.last_submit_reached;

        write_text("last_submit_reached=");
        write_u32(r);
        if (r < sizeof(fate) / sizeof(fate[0])) {
            write_text(" ");
            write_text(fate[r]);
        }
        write_text("\r\n");
        /* NTSTATUS is a signed 32-bit; print zero-extended so e.g.
         * STATUS_IO_TIMEOUT (0xC0000095) reads cleanly. */
        write_key_hex64("last_submit_final_status=",
                        (uint64_t)(uint32_t)g_query.last_submit_final_status);
        write_key_hex64("last_submit_op_acquire_status=",
                        (uint64_t)(uint32_t)g_query.last_submit_op_acquire_status);
        write_key_hex64("last_submit_stage_status=",
                        (uint64_t)(uint32_t)g_query.last_submit_stage_status);
        write_key_hex64("last_submit_threshold_status=",
                        (uint64_t)(uint32_t)g_query.last_submit_threshold_status);
        write_key_hex64("last_submit_threshold_raise_rc=",
                        (uint64_t)(uint32_t)g_query.last_submit_threshold_raise_rc);
        write_key_hex64("last_submit_transport_status=",
                        (uint64_t)(uint32_t)g_query.last_submit_transport_status);
        write_key_hex64("last_submit_doorbell_sent_mask=",
                        (uint64_t)g_query.last_submit_doorbell_sent_mask);
    }
    /* v7: why materialize refused. rc_sampled=0 means materialize never ran
     * for this generation; rc=0 with sampled=1 means it returned OK. */
    write_key_u32("materialize_rc_sampled=", g_query.materialize_rc_sampled);
    if (g_query.materialize_rc_sampled) {
        static const char *mrc[] = {
            "OK", "ERR_ARGUMENT", "ERR_PLAN", "ERR_BINDING",
            "ERR_RESERVATION", "ERR_RESOURCE", "ERR_SERIALIZER"
        };
        int32_t rc = g_query.materialize_rc;
        uint32_t idx = (rc <= 0 && rc > -7) ? (uint32_t)(-rc) : 0xffffffffu;

        write_text("materialize_rc=");
        if (rc < 0) {
            write_text("-");
            write_u32((uint32_t)(-rc));
        } else {
            write_u32((uint32_t)rc);
        }
        if (idx != 0xffffffffu) {
            write_text(" ");
            write_text(mrc[idx]);
        }
        write_text("\r\n");
        write_key_u32("materialize_vm_slot=", g_query.materialize_vm_slot);
        write_key_u32("materialize_tvb_block_count=",
                      g_query.materialize_tvb_block_count);
        write_key_hex64("materialize_notifier_dva=",
                        g_query.materialize_notifier_dva);
        write_key_hex64("materialize_usc_exec_base=",
                        g_query.materialize_usc_exec_base);
        write_key_hex64("materialize_counter_base=",
                        g_query.materialize_counter_base);
        for (uint32_t p = 0; p < 3; p++) {
            static const char *pipes[3] = { "vtx", "frag", "comp" };

            write_text("materialize_");
            write_text(pipes[p]);
            write_text("_qinfo_stats_dva=");
            write_hex64(g_query.materialize_queue_info_dva[p]);
            write_text(" ");
            write_hex64(g_query.materialize_stats_dva[p]);
            write_text("\r\n");
        }
        write_key_hex64("materialize_plan_pipe_mask=",
                        (uint64_t)g_query.materialize_plan_pipe_mask);
        write_key_hex64("materialize_res_pipe_mask=",
                        (uint64_t)g_query.materialize_res_pipe_mask);
        for (uint32_t p = 0; p < 3; p++) {
            static const char *pipes[3] = { "vtx", "frag", "comp" };

            /* plan vs reservation, side by side: ERR_RESERVATION fires on a
             * disagreement and only both sides name the wrong one. */
            write_text("materialize_");
            write_text(pipes[p]);
            write_text("_cmd_plan_res__evt_plan_res__slot=");
            write_u32(g_query.materialize_plan_command_count[p]);
            write_text(" ");
            write_u32(g_query.materialize_res_command_count[p]);
            write_text("  ");
            write_u32(g_query.materialize_plan_event_count[p]);
            write_text(" ");
            write_u32(g_query.materialize_res_event_count[p]);
            write_text("  ");
            write_u32(g_query.materialize_res_event_slot[p]);
            write_text("\r\n");
        }
        write_key_u32("materialize_hw_command_count=",
                      g_query.materialize_hw_command_count);
        write_key_u32("materialize_memory_command_count=",
                      g_query.materialize_memory_command_count);
        write_key_u32("materialize_bindings_command_count=",
                      g_query.materialize_bindings_command_count);
    }
    /* v8: sticky failure from the stage before Materialize. */
    if (g_query.prepare_failures != 0) {
        static const char *prepare_stage[] = {
            "NONE", "PLAN_INITIAL", "TVB_GROW", "SCENE_BEGIN",
            "PLAN_FINAL", "TOPOLOGY", "GLOBAL_HEAP", "VM_HEAP",
            "TPC_VM_HEAP", "TPC_QUEUE", "TPC_RESOLVE", "BINDINGS"
        };
        uint32_t stage = g_query.prepare_failure_stage;

        write_text("prepare_failure_stage=");
        write_u32(stage);
        if (stage < sizeof(prepare_stage) / sizeof(prepare_stage[0])) {
            write_text(" ");
            write_text(prepare_stage[stage]);
        }
        write_text("\r\n");
        write_key_hex64("prepare_failure_status=",
                        (uint64_t)(uint32_t)g_query.prepare_failure_status);
        write_key_u32("prepare_hw_command_count=",
                      g_query.prepare_hw_command_count);
        write_key_u32("prepare_first_cmd_type=", g_query.prepare_first_cmd_type);
        write_key_u32("prepare_initial_global_count=",
                      g_query.prepare_initial_global_count);
        write_key_u32("prepare_initial_vm_count=",
                      g_query.prepare_initial_vm_count);
        write_key_u32("prepare_final_global_count=",
                      g_query.prepare_final_global_count);
        write_key_u32("prepare_final_vm_count=",
                      g_query.prepare_final_vm_count);
        write_key_u32("prepare_required_tvb_blocks=",
                      g_query.prepare_required_tvb_blocks);
        write_key_u32("prepare_tpc_count=", g_query.prepare_tpc_count);
        write_key_u32("prepare_has_render=", g_query.prepare_has_render);
        write_key_hex64("prepare_scene_mask=", g_query.prepare_scene_mask);
        write_key_hex64("prepare_final_tpc_size=",
                        g_query.prepare_final_tpc_size);
    }
    /* v9: sticky most-recent VM_BIND failure. Always print the cumulative count
     * and the sampled echo so a reader can prove "never failed" (both zero) vs
     * "tool too old to ask" -- the must-say-not-taken rule. The sticky op facts
     * only print when a failure actually occurred. */
    write_key_u32("vm_bind_failures=", g_query.vm_bind_failures);
    write_key_u32("vm_bind_fail_sampled=", g_query.vm_bind_fail_sampled);
    if (g_query.vm_bind_failures != 0) {
        static const char *vmbind_stage[] = {
            "NONE", "HEADER", "NOT_OWN_VM", "VM_LOOKUP", "ALLOC_OPS",
            "COPYIN", "VALIDATE_OP", "NOT_OWN_BO", "BO_LOOKUP", "BINDLOCK",
            "VALIDATE_BATCH", "UAT_BIND", "COMMIT"
        };
        uint32_t stage = g_query.vm_bind_failure_stage;

        write_text("vm_bind_failure_stage=");
        write_u32(stage);
        if (stage < sizeof(vmbind_stage) / sizeof(vmbind_stage[0])) {
            write_text(" ");
            write_text(vmbind_stage[stage]);
        }
        write_text("\r\n");
        write_key_hex64("vm_bind_failure_status=",
                        (uint64_t)(uint32_t)g_query.vm_bind_failure_status);
        if (g_query.vm_bind_failure_op_index ==
            AGXKMD_DIAG_VMBIND_OP_INDEX_NONE) {
            write_text("vm_bind_failure_op_index=NONE\r\n");
        } else {
            write_key_u32("vm_bind_failure_op_index=",
                          g_query.vm_bind_failure_op_index);
        }
        write_key_u32("vm_bind_last_vm_id=", g_query.vm_bind_last_vm_id);
        write_key_u32("vm_bind_last_num_binds=",
                      g_query.vm_bind_last_num_binds);
        write_key_hex64("vm_bind_op_flags=",
                        (uint64_t)g_query.vm_bind_op_flags);
        write_key_u32("vm_bind_op_handle=", g_query.vm_bind_op_handle);
        write_key_hex64("vm_bind_op_offset=", g_query.vm_bind_op_offset);
        write_key_hex64("vm_bind_op_range=", g_query.vm_bind_op_range);
        write_key_hex64("vm_bind_op_addr=", g_query.vm_bind_op_addr);
        /* Conflict record: the pre-existing committed binding the failing op
         * overlapped.  Only populated at the VALIDATE_BATCH conflict gate; zero
         * for every other failure (cleared by AgxkmdRecordVmBindFailure).  A
         * nonzero bo_handle means the clash was located in the VM snapshot. */
        if (g_query.vm_bind_conflict_bo_handle != 0) {
            write_key_u32("vm_bind_conflict_bo_handle=",
                          g_query.vm_bind_conflict_bo_handle);
            write_key_hex64("vm_bind_conflict_flags=",
                            (uint64_t)g_query.vm_bind_conflict_flags);
            write_key_hex64("vm_bind_conflict_offset=",
                            g_query.vm_bind_conflict_offset);
            write_key_hex64("vm_bind_conflict_range=",
                            g_query.vm_bind_conflict_range);
            write_key_hex64("vm_bind_conflict_addr=",
                            g_query.vm_bind_conflict_addr);
        }
    }
    write_key_u32("stamp_sampled=", g_query.stamp_sampled);
    if (g_query.stamp_sampled & 1u) {
        write_text("stamp_shared[0..15]=");
        for (uint32_t s = 0; s < 16; s++) {
            write_hex64(g_query.stamp_shared[s]);
            write_text(s == 15 ? "\r\n" : " ");
        }
    }
    if (g_query.stamp_sampled & 2u) {
        write_text("stamp_fw[0..15]=");
        for (uint32_t s = 0; s < 16; s++) {
            write_hex64(g_query.stamp_fw[s]);
            write_text(s == 15 ? "\r\n" : " ");
        }
    }
    write_key_u32("mailbox_state=", g_query.mailbox_state);
    write_key_u32("stats_dump_status=", g_query.stats_dump_status);
    write_key_u32("stats_msg_size=", g_query.stats_msg_size);
    write_key_u32("stats_msg_count=", g_query.stats_msg_count);
    write_key_u32("stats_rptr=", g_query.stats_rptr);
    write_key_u32("stats_wptr=", g_query.stats_wptr);
    write_key_u32("stats_dump_bytes=", g_query.stats_dump_bytes);
    if (g_query.stats_dump_bytes != 0) {
        uint32_t words = (g_query.stats_dump_bytes + 3u) / 4u;

        if (words > 64u)
            words = 64u;
        write_text("stats_dump=");
        for (uint32_t w = 0; w < words; w++) {
            write_hex64(g_query.stats_dump[w]);
            write_text(w + 1u == words ? "\r\n" : " ");
        }
    }

    write_text("NOTE fwlog/ktrace/stats wptrs were sampled into the AXGT "
               "registry record by this query; capture "
               "AppleAgxGpuStartTelemetryV1 and decode it for those.\r\n");

    /* v11: teardown/leak diagnostic. Always print the in-use slot counts and
     * the cumulative file-close counters so a reader can prove "nothing
     * leaked" (all zero after a clean process exit) vs "tool too old" -- the
     * must-say-not-taken rule. The in-use counts are a snapshot at query
     * time; close_* counters are cumulative since driver load. */
    write_key_u32("objtable_vm_in_use=", g_query.objtable_vm_in_use);
    write_key_u32("objtable_bo_in_use=", g_query.objtable_bo_in_use);
    write_key_u32("objtable_queue_in_use=", g_query.objtable_queue_in_use);
    write_key_u32("objtable_binding_in_use=", g_query.objtable_binding_in_use);
    write_key_u32("bo_backing_in_use=", g_query.bo_backing_in_use);
    write_key_u32("close_vms_destroyed=", g_query.close_vms_destroyed);
    write_key_u32("close_vms_retained=", g_query.close_vms_retained);
    write_key_u32("close_queues_destroyed=", g_query.close_queues_destroyed);
    write_key_u32("close_queues_retained_busy=", g_query.close_queues_retained_busy);
    write_key_u32("close_bos_released=", g_query.close_bos_released);
    write_key_u32("close_bos_skipped_bindings=", g_query.close_bos_skipped_bindings);
    write_key_u32("close_bos_skipped_timestamp=", g_query.close_bos_skipped_timestamp);
    write_key_u32("close_bindings_release_ok=", g_query.close_bindings_release_ok);
    write_key_u32("close_bindings_release_fail=", g_query.close_bindings_release_fail);
    /* v12: sticky last release-bindings failure. step: 0=none, 1=snapshot1,
     * 2=alloc, 3=snapshot2, 4=validate, 5=uat_bind, 6=commit. */
    write_key_u32("rel_bind_fail_step=", g_query.rel_bind_fail_step);
    write_key_hex64("rel_bind_fail_status=",
                    (uint64_t)(uint32_t)g_query.rel_bind_fail_status);
    write_key_u32("rel_bind_fail_vm_id=", g_query.rel_bind_fail_vm_id);
    write_key_u32("rel_bind_fail_op_index=", g_query.rel_bind_fail_op_index);
    write_key_hex64("rel_bind_fail_op_addr=", g_query.rel_bind_fail_op_addr);
    write_key_hex64("rel_bind_fail_op_range=", g_query.rel_bind_fail_op_range);
    write_key_hex64("rel_bind_fail_op_flags=",
                     (uint64_t)g_query.rel_bind_fail_op_flags);
    /* v12: sticky last terminal firmware event. kind: 0=none, 1=FAULT,
     * 2=TIMEOUT, 3=CHANNEL_ERROR. recover_rc: 1=recovered, 0=attempted+failed. */
    write_key_u32("term_event_count=", g_query.term_event_count);
    write_key_u32("term_event_kind=", g_query.term_event_kind);
    write_key_u32("term_event_pipe_type=", g_query.term_event_pipe_type);
    write_key_u32("term_event_slot=", g_query.term_event_slot);
    write_key_hex64("term_event_value=", (uint64_t)g_query.term_event_value);
    write_key_hex64("term_event_observed_stamp=",
                     (uint64_t)g_query.term_event_observed_stamp);
    write_key_s32("term_event_timeout_slot=", g_query.term_event_timeout_slot);
    write_key_u32("term_event_fired_count=", g_query.term_event_fired_count);
    write_key_hex64("term_event_fired_stamp0=",
                     (uint64_t)g_query.term_event_fired_stamp0);
    write_key_s32("term_event_recover_rc=", g_query.term_event_recover_rc);
    /* v15 (0.13.0.17): queue notifier + workqueue rings AS OF THE FAULT.
     * term_event_queue_sampled is the licence (bit0 threshold, bit1 notifier);
     * 0 means the capture never ran, so the rest is ABSENT, not zero. Printed
     * only when sampled, so an unsampled record cannot be misread as data. */
    write_key_hex64("term_event_queue_sampled=",
                     (uint64_t)g_query.term_event_queue_sampled);
    if (g_query.term_event_queue_sampled != 0) {
        static const char *const pipe_name[3] = {"TA", "3D", "CL"};
        unsigned pipe;

        write_key_u32("term_event_queue_id=", g_query.term_event_queue_id);
        write_key_hex64("term_event_threshold=", g_query.term_event_threshold);
        write_key_u32("term_event_notifier_generation=",
                      g_query.term_event_notifier_generation);
        write_key_u32("term_event_notifier_cur_count=",
                      g_query.term_event_notifier_cur_count);
        write_key_hex64("term_event_wq_sampled=",
                         (uint64_t)g_query.term_event_wq_sampled);
        for (pipe = 0; pipe < 3u; pipe++) {
            if ((g_query.term_event_wq_sampled & (1u << pipe)) == 0)
                continue;
            write_text("term_event_wq_");
            write_text(pipe_name[pipe]);
            write_text("_doneptr_rptr_wptr=");
            write_u32(g_query.term_event_wq_gpu_doneptr[pipe]);
            write_text(" ");
            write_u32(g_query.term_event_wq_gpu_rptr[pipe]);
            write_text(" ");
            write_u32(g_query.term_event_wq_cpu_wptr[pipe]);
            write_text("\r\n");
        }
    }
    /* v13 (0.13.0.15): sticky most-recent RENDER submit. DiagLastSubmit is
     * clobbered by the compute copy that follows a render, so the render
     * payload that faults the firmware is captured here. generation=0 means
     * no render has been seen. This is the decisive probe: if
     * fragment_helper/eot/bg/depth/stencil are zero the render submit itself
     * was malformed (Mesa side); if valid the fragment-phase hang is a KMD
     * scene/TVB or stamp/slot issue. */
    write_key_u32("render_submit_count=", g_query.render_submit_count);
    write_key_u32("compute_submit_count=", g_query.compute_submit_count);
    write_key_u32("last_render_generation=", g_query.last_render_generation);
    write_key_u32("last_render_pipe_mask=", g_query.last_render_pipe_mask);
    write_key_u32("last_render_event_slot0=",
                   g_query.last_render_event_slot[0]);
    write_key_u32("last_render_event_slot1=",
                   g_query.last_render_event_slot[1]);
    write_key_u32("last_render_event_slot2=",
                   g_query.last_render_event_slot[2]);
    write_key_hex64("last_render_start_stamp0=",
                    (uint64_t)g_query.last_render_start_stamp[0]);
    write_key_hex64("last_render_start_stamp1=",
                    (uint64_t)g_query.last_render_start_stamp[1]);
    write_key_hex64("last_render_start_stamp2=",
                    (uint64_t)g_query.last_render_start_stamp[2]);
    write_key_hex64("last_render_target_stamp0=",
                    (uint64_t)g_query.last_render_target_stamp[0]);
    write_key_hex64("last_render_target_stamp1=",
                    (uint64_t)g_query.last_render_target_stamp[1]);
    write_key_hex64("last_render_target_stamp2=",
                    (uint64_t)g_query.last_render_target_stamp[2]);
    write_key_hex64("last_render_vdm_ctrl_stream_base=",
                    g_query.last_render_vdm_ctrl_stream_base);
    write_key_u32("last_render_vertex_helper_binary=",
                  g_query.last_render_vertex_helper_binary);
    write_key_u32("last_render_vertex_helper_cfg=",
                  g_query.last_render_vertex_helper_cfg);
    write_key_hex64("last_render_vertex_helper_data=",
                    g_query.last_render_vertex_helper_data);
    write_key_u32("last_render_fragment_helper_binary=",
                  g_query.last_render_fragment_helper_binary);
    write_key_u32("last_render_fragment_helper_cfg=",
                  g_query.last_render_fragment_helper_cfg);
    write_key_hex64("last_render_fragment_helper_data=",
                    g_query.last_render_fragment_helper_data);
    write_key_u32("last_render_bg_usc=", g_query.last_render_bg_usc);
    write_key_u32("last_render_bg_rsrc_spec=", g_query.last_render_bg_rsrc_spec);
    write_key_u32("last_render_eot_usc=", g_query.last_render_eot_usc);
    write_key_u32("last_render_eot_rsrc_spec=",
                  g_query.last_render_eot_rsrc_spec);
    write_key_u32("last_render_partial_bg_usc=",
                  g_query.last_render_partial_bg_usc);
    write_key_u32("last_render_partial_bg_rsrc_spec=",
                   g_query.last_render_partial_bg_rsrc_spec);
    write_key_u32("last_render_partial_eot_usc=",
                  g_query.last_render_partial_eot_usc);
    write_key_u32("last_render_partial_eot_rsrc_spec=",
                  g_query.last_render_partial_eot_rsrc_spec);
    write_key_hex64("last_render_depth_base=",
                    g_query.last_render_depth_base);
    write_key_hex64("last_render_depth_stride=",
                    g_query.last_render_depth_stride);
    write_key_hex64("last_render_stencil_base=",
                    g_query.last_render_stencil_base);
    write_key_hex64("last_render_stencil_stride=",
                    g_query.last_render_stencil_stride);
    write_key_hex64("last_render_zls_ctrl=", g_query.last_render_zls_ctrl);
    write_key_u32("last_render_isp_zls_pixels=",
                  g_query.last_render_isp_zls_pixels);
    write_key_u32("last_render_width_px=",
                  (uint32_t)g_query.last_render_width_px);
    write_key_u32("last_render_height_px=",
                  (uint32_t)g_query.last_render_height_px);
    write_key_u32("last_render_layers=",
                  (uint32_t)g_query.last_render_layers);
    write_key_u32("last_render_samples=",
                  (uint32_t)g_query.last_render_samples);
    write_key_u32("last_render_sample_size_b=",
                  (uint32_t)g_query.last_render_sample_size_b);
    write_key_hex64("last_render_usc_exec_base=",
                    g_query.last_render_usc_exec_base);
    write_key_u32("last_render_tvb_block_count=",
                  g_query.last_render_tvb_block_count);
    write_key_u32("last_render_queue_id=", g_query.last_render_queue_id);
    /* v16: what the render actually published. Printed only when sampled, so
     * an absent record cannot be misread as measured zeros. */
    write_key_u32("render_materialize_sampled=",
                  g_query.render_materialize_sampled);
    if (g_query.render_materialize_sampled != 0) {
        write_key_s32("render_materialize_rc=", g_query.render_materialize_rc);
        write_key_s32("render_ring_compose_rc=",
                      g_query.render_ring_compose_rc);
        write_key_u32("render_materialize_site=",
                      g_query.render_materialize_site);
        write_key_u32("render_materialize_pipe=",
                      g_query.render_materialize_pipe);
        write_key_u32("render_materialize_expected=",
                      g_query.render_materialize_expected);
        write_key_u32("render_materialize_actual=",
                      g_query.render_materialize_actual);
    }
    write_key_u32("render_submit_sampled=", g_query.render_submit_sampled);
    if (g_query.render_submit_sampled != 0) {
        write_key_u32("render_submit_reached=", g_query.render_submit_reached);
        write_key_u32("render_submit_stage=", g_query.render_submit_stage);
        write_key_u32("render_publish_guard_sampled=",
                      g_query.render_publish_guard_sampled);
        write_key_hex64("render_publish_guard=",
                         (uint64_t)g_query.render_publish_guard);
        write_key_u32("render_publish_step=", g_query.render_publish_step);
    }
    write_key_u32("fwlog_dump_status=", (uint32_t)g_query.fwlog_dump_status);
    write_key_u32("fwlog_rptr=", g_query.fwlog_rptr);
    write_key_u32("fwlog_wptr=", g_query.fwlog_wptr);
    write_key_u32("fwlog_msg_size=", g_query.fwlog_msg_size);
    write_key_u32("fwlog_msg_count=", g_query.fwlog_msg_count);
    write_key_u32("fwlog_dump_bytes=", g_query.fwlog_dump_bytes);
    if (g_query.fwlog_dump_bytes != 0) {
        unsigned w;

        write_text("fwlog_dump=");
        for (w = 0; w * 8u < g_query.fwlog_dump_bytes && w < 64u; w++) {
            write_hex64(g_query.fwlog_dump[w]);
            write_text(" ");
        }
        write_text("\r\n");
    }
    {
        write_key_hex64("render_submit_status=",
                         (uint64_t)(uint32_t)g_query.render_submit_status);
        write_key_hex64("render_submit_stage_status=",
                         (uint64_t)(uint32_t)g_query.render_submit_stage_status);
        write_key_hex64("render_submit_op_acquire_status=",
                         (uint64_t)(uint32_t)
                             g_query.render_submit_op_acquire_status);
    }
    /* Stage is meaningful even when the publication never completed, so it is
     * printed outside the sampled gate -- 0 means the publication function was
     * never entered with a render pipe armed. */
    write_key_u32("render_pub_stage=", g_query.render_pub_stage);
    write_key_u32("render_pub_sampled=", g_query.render_pub_sampled);
    if (g_query.render_pub_sampled != 0) {
        write_key_hex64("render_pub_status=",
                         (uint64_t)(uint32_t)g_query.render_pub_status);
        write_key_u32("render_pub_queue_id=", g_query.render_pub_queue_id);
        write_key_hex64("render_pub_pipe_mask=",
                         (uint64_t)g_query.render_pub_pipe_mask);
        write_key_hex64("render_pub_doorbell_mask=",
                         (uint64_t)g_query.render_pub_doorbell_mask);
        write_key_hex64("render_pub_threshold=", g_query.render_pub_threshold);
        write_key_u32("render_pub_end_wptr_TA=", g_query.render_pub_end_wptr[0]);
        write_key_u32("render_pub_end_wptr_3D=", g_query.render_pub_end_wptr[1]);
        write_key_u32("render_pub_end_wptr_CL=", g_query.render_pub_end_wptr[2]);
    }
    /* v24: live TVB Buffer state of the last render's queue. Everything here
     * except ctl_total/ctl_wptr is firmware-written, so nonzero == the TA
     * reached the buffer manager. */
    write_key_hex64("live_buf_sampled=", (uint64_t)g_query.live_buf_sampled);
    if (g_query.live_buf_sampled != 0) {
        write_key_u32("live_buf_queue_id=", g_query.live_buf_queue_id);
        write_key_u32("live_buf_gpu_counter=", g_query.live_buf_gpu_counter);
        write_key_s32("live_buf_last_id=", g_query.live_buf_last_id);
        write_key_s32("live_buf_cur_id=", g_query.live_buf_cur_id);
        write_key_u32("live_buf_gpu_counter2=", g_query.live_buf_gpu_counter2);
        write_key_u32("live_buf_page_count=", g_query.live_buf_page_count);
        write_key_u32("live_buf_block_count=", g_query.live_buf_block_count);
        write_key_u32("live_buf_last_page=", g_query.live_buf_last_page);
        write_key_u32("live_buf_gpu_page_ptr1=", g_query.live_buf_gpu_page_ptr1);
        write_key_u32("live_buf_gpu_page_ptr2=", g_query.live_buf_gpu_page_ptr2);
        write_key_u32("live_buf_ctl_total=", g_query.live_buf_ctl_total);
        write_key_u32("live_buf_ctl_wptr=", g_query.live_buf_ctl_wptr);
        write_key_u32("live_buf_ctl_unk=", g_query.live_buf_ctl_unk);
        write_key_u32("live_buf_stats_max_pages=",
                      g_query.live_buf_stats_max_pages);
        write_key_u32("live_buf_stats_max_b=", g_query.live_buf_stats_max_b);
        write_key_u32("live_buf_stats_overflow=",
                      g_query.live_buf_stats_overflow);
        write_key_u32("live_buf_stats_gpu_c=", g_query.live_buf_stats_gpu_c);
        write_key_u32("live_buf_stats_reset=", g_query.live_buf_stats_reset);
    }
    {
        static const char *const tvbNames[8] = {
            "scene", "tvb_tilemap", "tvb_heapmeta", "render_preempt",
            "aux_fb", "tpc", "cluster_tilemaps", "cluster_meta"
        };
        uint32_t t;
        {
            uint32_t q;
            write_key_u32("live_ppp_count=", g_query.live_ppp_count);
            for (q = 0; q < g_query.live_ppp_count && q < 4u; q++) {
                write_text("live_ppp va=");
                write_hex64(g_query.live_ppp_va[q]);
                write_text(" pa=");
                write_hex64(g_query.live_ppp_pa[q]);
                write_text(" words=");
                write_u32(g_query.live_ppp_words[q]);
                write_text(" mapped=");
                write_u32((g_query.live_ppp_mapped >> q) & 1u);
                write_text("\r\n");
            }
        }
        write_key_hex64("live_pipeline_offset=",
                        (uint64_t)g_query.live_pipeline_offset);
        write_key_hex64("live_pipeline_va=", g_query.live_pipeline_va);
        write_key_hex64("live_pipeline_pa=", g_query.live_pipeline_pa);
        write_key_u32("live_pipeline_mapped=", g_query.live_pipeline_mapped);
        write_key_s32("live_pipeline_walk_status=",
                      g_query.live_pipeline_walk_status);
        write_key_hex64("live_usc_va=", g_query.live_usc_va);
        write_key_hex64("live_usc_pa=", g_query.live_usc_pa);
        write_key_u32("live_usc_mapped=", g_query.live_usc_mapped);
        write_key_s32("live_usc_walk_status=", g_query.live_usc_walk_status);
        write_key_u32("live_globals_sampled=", g_query.live_globals_sampled);
    write_key_hex64("live_globals_fault_control=",
                    (uint64_t)g_query.live_globals_fault_control);
    write_key_hex64("live_globals_do_init=",
                    (uint64_t)g_query.live_globals_do_init);
    write_key_u32("live_bmctl_words_sampled=",
                  g_query.live_bmctl_words_sampled);
    if (g_query.live_bmctl_words_sampled != 0) {
        uint32_t w;
        write_text("live_bmctl_words=");
        for (w = 0; w < 16u; w++) {
            write_hex64((uint64_t)g_query.live_bmctl_words[w]);
            write_text(" ");
        }
        write_text("\r\n");
    }
    write_key_hex64("probe_va=", g_query.probe_va);
    if (g_query.probe_va != 0) {
        write_key_u32("probe_dump_status=", g_query.probe_dump_status);
        write_key_u32("probe_dump_bytes=", g_query.probe_dump_bytes);
        write_key_u32("probe_bo_handle=", g_query.probe_bo_handle);
        if (g_query.probe_dump_bytes != 0) {
            uint32_t w;
            write_text("probe_dump=");
            for (w = 0; w < g_query.probe_dump_bytes / 4u && w < 64u; w++) {
                write_hex64((uint64_t)g_query.probe_dump[w]);
                write_text(" ");
            }
            write_text("\r\n");
        }
    }
    write_key_hex64("live_bmctl_mapped=", (uint64_t)g_query.live_bmctl_mapped);
    write_key_hex64("live_bmctl_low_pa=", g_query.live_bmctl_pa[0]);
    write_key_hex64("live_bmctl_high_pa=", g_query.live_bmctl_pa[1]);
    write_key_s32("live_bmctl_low_walk=", g_query.live_bmctl_walk[0]);
    write_key_s32("live_bmctl_high_walk=", g_query.live_bmctl_walk[1]);
    {
        static const char *const bmNames[3] = {
            "bm_page_list", "bm_block_list", "bm_tvb_block0"
        };
        uint32_t b;
        for (b = 0; b < 3u; b++) {
            if (g_query.live_bm_va[b] == 0)
                continue;
            write_text("live_bm ");
            write_text(bmNames[b]);
            write_text(" va=");
            write_hex64(g_query.live_bm_va[b]);
            write_text(" pa=");
            write_hex64(g_query.live_bm_pa[b]);
            write_text(" mapped=");
            write_u32((g_query.live_bm_mapped >> b) & 1u);
            write_text(" walk=");
            write_u32((uint32_t)g_query.live_bm_walk_status[b]);
            write_text("\r\n");
        }
    }
    write_key_hex64("live_qi_sampled=", (uint64_t)g_query.live_qi_sampled);
    if (g_query.live_qi_sampled != 0) {
        uint32_t pp, w;
        for (pp = 0; pp < 2u; pp++) {
            write_text(pp == 0 ? "live_qi_vtx=" : "live_qi_frag=");
            for (w = 0; w < 44u; w++) {
                write_hex64((uint64_t)g_query.live_qi_words[pp][w]);
                write_text(" ");
            }
            write_text("\r\n");
            write_text(pp == 0 ? "live_ring_vtx=" : "live_ring_frag=");
            for (w = 0; w < 7u; w++) {
                write_hex64((uint64_t)g_query.live_ring_words[pp][w]);
                write_text(" ");
            }
            write_text("\r\n");
        }
    }
    write_key_u32("live_ti_valid=", g_query.live_ti_valid);
    if (g_query.live_ti_valid != 0) {
        write_key_u32("live_ti_utile_wh_px=", g_query.live_ti_utile_w);
        write_key_u32("live_ti_utile_h_px=", g_query.live_ti_utile_h);
        write_key_u32("live_ti_tiles_x=", g_query.live_ti_tiles_x);
        write_key_u32("live_ti_tiles_y=", g_query.live_ti_tiles_y);
        write_key_u32("live_ti_tpm_x=", g_query.live_ti_tiles_per_mtile_x);
        write_key_u32("live_ti_tpm_y=", g_query.live_ti_tiles_per_mtile_y);
        write_key_u32("live_ti_rgn_size=", g_query.live_ti_rgn_size);
        write_key_u32("live_ti_tpc_stride=", g_query.live_ti_tpc_stride);
        write_key_hex64("live_ti_utile_config=",
                        (uint64_t)g_query.live_ti_utile_config);
        write_key_hex64("live_ti_te_screen=",
                        (uint64_t)g_query.live_ti_te_screen);
        write_key_hex64("live_ti_te_mtile1=",
                        (uint64_t)g_query.live_ti_te_mtile1);
        write_key_hex64("live_ti_te_mtile2=",
                        (uint64_t)g_query.live_ti_te_mtile2);
        write_key_hex64("live_ti_target_max=",
                        (uint64_t)g_query.live_ti_target_max);
        write_key_hex64("live_ti_tiling_control=",
                        (uint64_t)g_query.live_ti_tiling_control);
        write_key_u32("live_ti_min_tvb_blocks=",
                      g_query.live_ti_min_tvb_blocks);
        write_key_u32("live_ti_meta1_blocks=", g_query.live_ti_meta1_blocks);
        write_key_hex64("live_ti_tilemap_size=", g_query.live_ti_tilemap_size);
        write_key_hex64("live_ti_tpc_size=", g_query.live_ti_tpc_size);
        write_key_hex64("live_ti_ppp_ctrl=",
                        (uint64_t)g_query.live_ti_ppp_ctrl);
    }
    write_key_u32("live_num_clusters_total=", g_query.live_num_clusters_total);
    write_key_u32("live_render_clustering=", g_query.live_render_clustering);
    write_key_hex64("term_fault_info=", g_query.term_fault_info);
    write_key_hex64("term_fault_addr=", g_query.term_fault_addr);
    write_key_hex64("live_fault_info=", g_query.live_fault_info);
    write_key_hex64("live_fault_addr=", g_query.live_fault_addr);
    write_key_u32("live_fw_status_valid=", g_query.live_fw_status_valid);
    if (g_query.live_fw_status_valid != 0) {
        write_key_hex64("live_fw_halt_count=", g_query.live_fw_halt_count);
        write_key_u32("live_fw_halted=", g_query.live_fw_halted);
        write_key_u32("live_fw_resume=", g_query.live_fw_resume);
        write_key_u32("live_fw_unk_ctr=", g_query.live_fw_unk_ctr);
        write_key_hex64("live_fw_unk40=", (uint64_t)g_query.live_fw_unk40);
    }
    write_key_hex64("live_tvb_mapped=", (uint64_t)g_query.live_tvb_mapped);
        for (t = 0; t < 8u; t++) {
            if (g_query.live_tvb_va[t] == 0)
                continue;
            write_text("live_tvb ");
            write_text(tvbNames[t]);
            write_text(" va=");
            write_hex64(g_query.live_tvb_va[t]);
            write_text(" pa=");
            write_hex64(g_query.live_tvb_pa[t]);
            write_text(" mapped=");
            write_u32((g_query.live_tvb_mapped >> t) & 1u);
            write_text(" walk=");
            write_u32((uint32_t)g_query.live_tvb_walk_status[t]);
            write_text("\r\n");
        }
    }
    write_key_hex64("live_vdm_va=", g_query.live_vdm_va);
    if (g_query.live_vdm_va != 0) {
        write_key_u32("live_vdm_vm_id=", g_query.live_vdm_vm_id);
        write_key_u32("live_vdm_mapped=", g_query.live_vdm_mapped);
        write_key_s32("live_vdm_walk_status=", g_query.live_vdm_walk_status);
        write_key_hex64("live_vdm_pa=", g_query.live_vdm_pa);
        write_key_u32("live_vdm_bo_handle=", g_query.live_vdm_bo_handle);
        write_key_u32("live_vdm_dump_status=", g_query.live_vdm_dump_status);
        write_key_u32("live_vdm_dump_bytes=", g_query.live_vdm_dump_bytes);
        if (g_query.live_vdm_dump_bytes != 0) {
            uint32_t w;
            write_text("live_vdm_dump=");
            for (w = 0; w < g_query.live_vdm_dump_bytes / 4u && w < 64u; w++) {
                write_hex64((uint64_t)g_query.live_vdm_dump[w]);
                write_text(" ");
            }
            write_text("\r\n");
        }
    }
    write_text("PASS submit-query\r\n");

    CloseHandle(g_device);
    ExitProcess(0);
}
