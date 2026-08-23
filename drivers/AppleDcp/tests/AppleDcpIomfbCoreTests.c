/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the IOMFB AP-client core: the version-gated method-tag
 * table, the boot-callback-storm handlers (replies byte-checked against the
 * m1n1 ipc.py V13_5 layouts and Asahi's cb_handlers behaviour), the nested
 * D120 boot chain, the A401..A411 open chain, and the fail-safe paths.
 */
#include "../AppleDcpIomfbCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dcp-iomfb: FAIL: %s\n", what);
        exit(1);
    }
}

/* ---- Fake platform ---- */

#define FAKE_MAX_CALLS 64u

struct fake_call {
    char tag[5];
    uint32_t in_len;
    uint32_t out_len;
    uint8_t input[64];
};

struct fake {
    struct asi_dcp_iomfb_client *client;
    struct fake_call calls[FAKE_MAX_CALLS];
    unsigned int call_count;
    /* Scripted behaviour */
    const char *fail_tag;      /* transport-fail this call */
    int storm_on_a401;         /* replay a callback storm inside A401 */
    int storm_boot1_only;      /* replay only D120 inside A401 */
    /* Ops accounting */
    unsigned int alloc_count;
    unsigned int release_count;
    unsigned int chunk_allocs;
    unsigned int chunk_frees;
    uint64_t next_dva;
    uint64_t wall_ms;
    int fail_alloc;
    /* Piodma ops accounting (the D201/D202 accept-path table). */
    unsigned int piodma_maps;
    unsigned int piodma_unmaps;
    uint64_t piodma_last_dva;
    int fail_piodma;
    /* Breadcrumb log: (chain << 8) | step, in emission order. */
    uint32_t notes[FAKE_MAX_CALLS];
    unsigned int note_count;
};

static int fake_dispatch_cb(struct fake *f, const char *tag,
                            const uint8_t *input, uint32_t in_len,
                            uint8_t *output, uint32_t out_len);

static int fake_call(void *opaque, const char tag[4], const void *input,
                     uint32_t input_len, uint32_t output_len, uint8_t *output,
                     size_t output_capacity)
{
    struct fake *f = opaque;
    struct fake_call *rec;

    check(output_capacity >= output_len, "call output capacity");
    check(f->call_count < FAKE_MAX_CALLS, "call log capacity");
    rec = &f->calls[f->call_count++];
    memcpy(rec->tag, tag, 4);
    rec->tag[4] = '\0';
    rec->in_len = input_len;
    rec->out_len = output_len;
    if (input_len != 0 && input_len <= sizeof(rec->input))
        memcpy(rec->input, input, input_len);
    if (f->fail_tag != NULL && memcmp(tag, f->fail_tag, 4) == 0)
        return -1;
    if (output_len != 0)
        memset(output, 0, output_len);
    if (memcmp(tag, "A401", 4) == 0 && (f->storm_on_a401 || f->storm_boot1_only)) {
        /* The storm arrives while A401 is outstanding, exactly as the real
         * runtime delivers it reentrantly from the call's wait loop. */
        uint8_t out4[4];
        uint8_t out_rtbw[0x3c];
        uint8_t out_membw[20];
        uint8_t in_membw[28];
        uint8_t out_time[8];

        if (f->storm_on_a401) {
            memset(out4, 0, sizeof(out4));
            check(fake_dispatch_cb(f, "D108", NULL, 0, out4, 4) ==
                      ASI_DCP_IOMFB_OK,
                  "storm D108 handled");
            check(out4[0] == 1 && out4[1] == 0 && out4[2] == 0 && out4[3] == 0,
                  "D108 create_provider_service replies true");

            memset(out_rtbw, 0, sizeof(out_rtbw));
            memset(out4, 0, sizeof(out4));
            check(fake_dispatch_cb(f, "D003", out4, 4, out_rtbw,
                                   sizeof(out_rtbw)) == ASI_DCP_IOMFB_OK,
                  "storm D3 handled");

            memset(in_membw, 0, sizeof(in_membw));
            in_membw[0] = 0x11; /* unk1 = 0x11 */
            in_membw[8] = 0x22; /* unk2 = 0x22 */
            memset(out_membw, 0, sizeof(out_membw));
            check(fake_dispatch_cb(f, "D129", in_membw, sizeof(in_membw),
                                   out_membw, sizeof(out_membw)) ==
                      ASI_DCP_IOMFB_OK,
                  "storm D129 handled");
            check(out_membw[0] == 0x11 && out_membw[8] == 0x22 &&
                      out_membw[16] == 1,
                  "D129 echoes unk1/unk2 and returns 1");

            memset(out_time, 0, sizeof(out_time));
            check(fake_dispatch_cb(f, "D209", NULL, 0, out_time,
                                   sizeof(out_time)) == ASI_DCP_IOMFB_OK,
                  "storm D209 handled");

            memset(out4, 0, sizeof(out4));
            check(fake_dispatch_cb(f, "D206", NULL, 0, out4, 4) ==
                      ASI_DCP_IOMFB_OK,
                  "storm D206 handled");
            check(out4[0] == 1, "D206 match_pmu_service_2 replies true");
        }

        memset(out4, 0, sizeof(out4));
        /* D120 boot_1 nests the whole A373..A463 chain before its ack. */
        if (fake_dispatch_cb(f, "D120", NULL, 0, out4, 4) ==
            ASI_DCP_IOMFB_OK) {
            check(out4[0] == 1, "boot_1 replies true after the chain");
        }
    }
    if (memcmp(tag, "A411", 4) == 0 && output_len >= 1)
        output[0] = 1; /* is_main_display: internal panel */
    return 0;
}

static int fake_dispatch_cb(struct fake *f, const char *tag,
                            const uint8_t *input, uint32_t in_len,
                            uint8_t *output, uint32_t out_len)
{
    /* The runtime hands the handler the DECODED, natural-order tag
     * (asi_dcpep_cb_plan.tag via asi_dcpep_tag_decode): "D120" with
     * tag[0]=='D', exactly what a caller writes here. */
    return asi_dcp_iomfb_client_callback(f->client, tag, input, in_len,
                                         output, out_len);
}

static int fake_alloc_map(void *opaque, uint64_t size, uint64_t *dva,
                          void **cookie)
{
    struct fake *f = opaque;

    (void)size;
    if (f->fail_alloc)
        return -1;
    f->alloc_count++;
    *dva = f->next_dva;
    f->next_dva += 0x100000u;
    *cookie = f;
    return 0;
}

static int fake_map_physical(void *opaque, uint64_t physical, uint64_t size,
                             uint64_t *dva, void **cookie)
{
    struct fake *f = opaque;

    (void)size;
    f->alloc_count++;
    *dva = physical | UINT64_C(0x8000000000);
    *cookie = f;
    return 0;
}

static void fake_release_mapping(void *opaque, void *cookie)
{
    struct fake *f = opaque;

    (void)cookie;
    f->release_count++;
}

static uint64_t fake_wall_clock_ms(void *opaque)
{
    struct fake *f = opaque;

    return f->wall_ms;
}

static int fake_chunk_alloc(void *opaque, size_t size, void **buffer)
{
    struct fake *f = opaque;

    f->chunk_allocs++;
    *buffer = malloc(size);
    return *buffer != NULL ? 0 : -1;
}

static void fake_chunk_free(void *opaque, void *buffer)
{
    struct fake *f = opaque;

    f->chunk_frees++;
    free(buffer);
}

static void fake_note(void *opaque, uint32_t chain, uint32_t step)
{
    struct fake *f = opaque;

    check(f->note_count < FAKE_MAX_CALLS, "note log capacity");
    f->notes[f->note_count++] = (chain << 8) | step;
}

#define NOTE_OPEN(step) ((ASI_DCP_IOMFB_NOTE_OPEN << 8) | (step))
#define NOTE_BOOT1(step) ((ASI_DCP_IOMFB_NOTE_BOOT1 << 8) | (step))

static const struct asi_dcp_iomfb_ops g_ops = {
    fake_call,
    fake_alloc_map,
    fake_map_physical,
    fake_release_mapping,
    NULL, /* map_piodma: reject path under test */
    NULL,
    fake_wall_clock_ms,
    fake_chunk_alloc,
    fake_chunk_free,
    fake_note,
};

/* The accept-path piodma ops, mirroring the platform contract: map echoes
 * the memdesc's own DVA (Asahi maps at memdesc->dva and replies with it,
 * iomfb_template.c:263-301). */
static int fake_map_piodma(void *opaque, void *cookie, uint64_t dva,
                           uint64_t *piodma_dva)
{
    struct fake *f = opaque;

    (void)cookie;
    if (f->fail_piodma)
        return -1;
    f->piodma_maps++;
    f->piodma_last_dva = dva;
    *piodma_dva = dva;
    return 0;
}

static void fake_unmap_piodma(void *opaque, void *cookie)
{
    struct fake *f = opaque;

    (void)cookie;
    f->piodma_unmaps++;
}

static const struct asi_dcp_iomfb_ops g_ops_piodma = {
    fake_call,
    fake_alloc_map,
    fake_map_physical,
    fake_release_mapping,
    fake_map_piodma,
    fake_unmap_piodma,
    fake_wall_clock_ms,
    fake_chunk_alloc,
    fake_chunk_free,
    fake_note,
};

/* J414s/t6020 register inventory (t602x-die0.dtsi:615-627). */
static const struct asi_dcp_iomfb_reg g_regs[5] = {
    {UINT64_C(0x388000000), UINT64_C(0x61c000)},
    {UINT64_C(0x389320000), UINT64_C(0x4000)},
    {UINT64_C(0x389344000), UINT64_C(0x4000)},
    {UINT64_C(0x389800000), UINT64_C(0x800000)},
    {UINT64_C(0x28e3d0000), UINT64_C(0x4000)},
};

static void fixture(struct fake *f, struct asi_dcp_iomfb_client *client)
{
    memset(f, 0, sizeof(*f));
    f->client = client;
    f->next_dva = UINT64_C(0x10010000);
    f->wall_ms = UINT64_C(1723600000123);
    check(asi_dcp_iomfb_client_init(client, ASI_DCP_IOMFB_FW_V13_5, &g_ops, f,
                                    g_regs, 5u, 4u, 0x1208u, true) ==
              ASI_DCP_IOMFB_OK,
          "client init");
}

/* Build the runtime-order tag for the client ("D451" -> handler sees
 * tag[3]=='D').  The dcpep plan hands the tag in dcpep decode order where
 * asi_dcpep_tag_decode yields e.g. {'4','5','1','D'} for wire "D451". */
static void cb(struct fake *f, const char *name, const uint8_t *in,
               uint32_t in_len, uint8_t *out, uint32_t out_len, int expect)
{
    check(fake_dispatch_cb(f, name, in, in_len, out, out_len) == expect,
          name);
}

/* ---- Tag table ---- */

static void test_version_gate(void)
{
    static const struct {
        enum asi_dcp_iomfb_method method;
        const char *v13_5;
        const char *v12_3;
    } rows[] = {
        {ASI_DCP_IOMFB_LATE_INIT_SIGNAL, "A000", "A000"},
        {ASI_DCP_IOMFB_SETUP_VIDEO_LIMITS, "A029", "A029"},
        {ASI_DCP_IOMFB_UPDATE_NOTIFY_CLIENTS, "A034", "A034"},
        {ASI_DCP_IOMFB_PMU_SERVICE_MATCHED, "A131", "A131"},
        {ASI_DCP_IOMFB_BACKLIGHT_SERVICE_MATCHED, "A132", "A132"},
        {ASI_DCP_IOMFB_SET_CREATE_DFB, "A373", "A357"},
        {ASI_DCP_IOMFB_VI_SET_TEMPERATURE_HINT, "A374", "A358"},
        {ASI_DCP_IOMFB_START_SIGNAL, "A401", "A401"},
        {ASI_DCP_IOMFB_IS_MAIN_DISPLAY, "A411", "A411"},
        {ASI_DCP_IOMFB_GET_COLOR_REMAP_MODE, "A426", "A426"},
        {ASI_DCP_IOMFB_CREATE_DEFAULT_FB, "A445", "A443"},
        {ASI_DCP_IOMFB_VIDEO_POWER_SAVINGS, "A449", "A447"},
        {ASI_DCP_IOMFB_FIRST_CLIENT_OPEN, "A456", "A454"},
        {ASI_DCP_IOMFB_LAST_CLIENT_CLOSE, "A457", "A455"},
        {ASI_DCP_IOMFB_SET_DISPLAY_REFRESH_PROPERTIES, "A463", "A460"},
        {ASI_DCP_IOMFB_FLUSH_SUPPORTS_POWER, "A466", "A463"},
        {ASI_DCP_IOMFB_ABORT_SWAPS, "A467", "A464"},
        {ASI_DCP_IOMFB_SET_POWER_STATE, "A472", "A468"},
        {ASI_DCP_IOMFB_IS_KEEP_ON_SCREEN, "A473", "A469"},
    };
    char tag[4];
    size_t i;

    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        check(asi_dcp_iomfb_call_tag(ASI_DCP_IOMFB_FW_V13_5, rows[i].method,
                                     tag) == ASI_DCP_IOMFB_OK &&
                  memcmp(tag, rows[i].v13_5, 4) == 0,
              "V13_5 method tag (ipc.py:793-831 else-branch)");
        check(asi_dcp_iomfb_call_tag(ASI_DCP_IOMFB_FW_V12_3, rows[i].method,
                                     tag) == ASI_DCP_IOMFB_OK &&
                  memcmp(tag, rows[i].v12_3, 4) == 0,
              "V12_3 method tag (ipc.py:793-808 if-branch)");
    }
    /* The dangerous renumbering pairs named in the task must actually differ
     * between the versions -- this is the whole point of the gate. */
    check(asi_dcp_iomfb_call_tag(ASI_DCP_IOMFB_FW_V13_5,
                                 ASI_DCP_IOMFB_FIRST_CLIENT_OPEN, tag) ==
                  ASI_DCP_IOMFB_OK &&
              memcmp(tag, "A456", 4) == 0,
          "first_client_open is A456 on V13_5, never A454");
    check(asi_dcp_iomfb_late_init_takes_arg(ASI_DCP_IOMFB_FW_V13_5) &&
              !asi_dcp_iomfb_late_init_takes_arg(ASI_DCP_IOMFB_FW_V12_3),
          "late_init_signal bool argument is V13_5-only (ipc.py:588-592)");
    check(asi_dcp_iomfb_call_tag(ASI_DCP_IOMFB_FW_V13_5,
                                 ASI_DCP_IOMFB_METHOD_COUNT, tag) ==
              ASI_DCP_IOMFB_ERR_ARGUMENT,
          "unknown method rejected");
}

static void test_init_refuses_wrong_firmware(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;

    memset(&f, 0, sizeof(f));
    check(asi_dcp_iomfb_client_init(&client, ASI_DCP_IOMFB_FW_V12_3, &g_ops,
                                    &f, g_regs, 5u, 4u, 0x1208u, true) ==
              ASI_DCP_IOMFB_ERR_ARGUMENT,
          "V12_3 client refused: the callback table is V13_5-numbered");
}

/* ---- Storm replies ---- */

static void test_constant_replies(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t out[8];
    static const char *true_cbs[] = {"D000", "D001", "D108", "D109", "D110",
                                     "D111", "D112", "D113", "D552", "D561",
                                     "D563", "D565", "D567", "D413", "D414",
                                     "D415", "D582"};
    static const char *void_or_zero_cbs[] = {
        "D002", "D102", "D103", "D104", "D107", "D121", "D122", "D101",
        "D115", "D577", "D584", "D588", "D594", "D596", "D597", "D598",
        "D574", "D208", "D300", "D404", "D406", "D591", "D593"};
    size_t i;

    fixture(&f, &client);
    for (i = 0; i < sizeof(true_cbs) / sizeof(true_cbs[0]); i++) {
        memset(out, 0, sizeof(out));
        cb(&f, true_cbs[i], NULL, 0, out, 4, ASI_DCP_IOMFB_OK);
        check(out[0] == 1 && out[1] == 0,
              "boolean-true reply is a single 1 byte (Asahi trampoline_true)");
    }
    for (i = 0; i < sizeof(void_or_zero_cbs) / sizeof(void_or_zero_cbs[0]);
         i++) {
        memset(out, 0, sizeof(out));
        cb(&f, void_or_zero_cbs[i], NULL, 0, out, 4, ASI_DCP_IOMFB_OK);
        check(out[0] == 0, "void/false/zero reply leaves the region zeroed");
    }
    /* D114 get_tiling_state: value 0, ret 1 at offset 4
     * (Asahi iomfb_template.c dcpep_cb_get_tiling_state). */
    {
        uint8_t zin[16];

        memset(zin, 0, sizeof(zin));
        memset(out, 0, sizeof(out));
        cb(&f, "D114", zin, 16, out, 8, ASI_DCP_IOMFB_OK);
    }
    check(out[0] == 0 && out[4] == 1, "D114 tiling {value=0, ret=1}");
    check(client.callbacks_unknown == 0, "no storm reply was unknown");
}

static void test_rt_bandwidth_reply(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t out[0x3c];
    uint64_t scratch;
    size_t i;

    fixture(&f, &client);
    memset(out, 0xAA, sizeof(out));
    /* in: config_null + pad = 4 bytes; out: rt_bw_config_t = 0x3c
     * (ipc.py:398-405; Asahi struct dcp_rt_bandwidth iomfb.h:121-128).  The
     * runtime pre-zeroes the reply region; emulate that. */
    {
        uint8_t zin[4] = {0, 0, 0, 0};

        memset(out, 0, sizeof(out));
        cb(&f, "D003", zin, 4, out, sizeof(out), ASI_DCP_IOMFB_OK);
    }
    scratch = 0;
    for (i = 0; i < 8; i++)
        scratch |= (uint64_t)out[8 + i] << (8 * i);
    check(scratch == UINT64_C(0x28e3d1208),
          "reg_scratch = pmgr_dcp + 0x1208 (t602x-die0.dtsi:627)");
    for (i = 16; i < sizeof(out); i++)
        check(out[i] == 0, "no doorbell on t602x: rest of D3 reply is zero");
}

static void test_memdesc_lifecycle(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[24];
    uint8_t out[28];
    uint32_t id;
    uint64_t dva;
    size_t i;

    fixture(&f, &client);

    /* D451 allocate_buffer: unk0@0, size u64@4 (ipc.py:889). */
    memset(in, 0, sizeof(in));
    in[4] = 0x00;
    in[5] = 0x50; /* size = 0x5000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D451", in, 20, out, 28, ASI_DCP_IOMFB_OK);
    dva = 0;
    for (i = 0; i < 8; i++)
        dva |= (uint64_t)out[8 + i] << (8 * i);
    check(dva == UINT64_C(0x10010000), "D451 returns the mapped dva at +8");
    check(out[16] == 0x00 && out[17] == 0x50,
          "D451 dva_size = align_up(size, 4096) at +16 "
          "(Asahi iomfb_template.c:350)");
    id = (uint32_t)out[24];
    /* THE ID-0 REGRESSION PIN.  mem_desc_id 0 is the wire's failure
     * sentinel (Asahi's overflow reject replies id 0, iomfb_template.c:
     * 350-356, and its bind reserves bit 0, dcp.c:1071-1073; m1n1's first
     * mapid is 1).  Handing out id 0 for the boot's first allocation made
     * DCP read success as failure and silently abandon late_init (J414s
     * 0.1.331/332: 178 callbacks ending on D451, then silence). */
    check(id == 1, "first allocation id is 1, never the id-0 sentinel");
    check(f.alloc_count == 1 && client.memdesc_active == 1,
          "allocation accounted");

    /* D454 release_mem_desc: u32 id, reply u8 1 (Asahi 13.3 slot 454 =
     * release_mem_desc; m1n1 disagrees and calls 454 "prepare" -- Asahi is
     * followed, see core). */
    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    memset(out, 0, sizeof(out));
    cb(&f, "D454", in, 4, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 1 && f.release_count == 1 && client.memdesc_active == 0,
          "D454 releases and replies true");

    /* Releasing it again: Asahi warns and replies 0. */
    memset(out, 0xFF, sizeof(out));
    out[0] = 0xFF;
    cb(&f, "D454", in, 4, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 0, "double release replies false");

    /* D452 map_physical inside REG0 succeeds... */
    memset(in, 0, sizeof(in));
    in[3] = 0x88;
    in[4] = 0x03; /* paddr = 0x388000000 */
    in[8] = 0x00;
    in[9] = 0x40; /* size = 0x4000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D452", in, 24, out, 20, ASI_DCP_IOMFB_OK);
    check(out[3] == 0x88 && out[4] == 0x83 && out[9] == 0x40,
          "in-range map_physical returns dva@0 and dva_size@8");
    /* ...and a range outside every display register window is refused with
     * the all-zero reply (Asahi iomfb_template.c:441-444). */
    memset(in, 0, sizeof(in));
    in[5] = 0x10; /* paddr = 0x1000000000 - not a disp register */
    in[8] = 0x00;
    in[9] = 0x40;
    memset(out, 0, sizeof(out));
    cb(&f, "D452", in, 24, out, 20, ASI_DCP_IOMFB_OK);
    for (i = 0; i < sizeof(out); i++)
        check(out[i] == 0, "out-of-range map_physical replies all-zero");

    /* D411 map_reg: valid index -> dva/addr/length/ret=0; invalid -> ret=1
     * (Asahi iomfb_template.c:465-495). */
    memset(in, 0, sizeof(in));
    in[4] = 2; /* index 2 */
    memset(out, 0, sizeof(out));
    cb(&f, "D411", in, 16, out, 28, ASI_DCP_IOMFB_OK);
    check(out[24] == 0, "valid map_reg ret 0");
    dva = 0;
    for (i = 0; i < 8; i++)
        dva |= (uint64_t)out[8 + i] << (8 * i);
    check(dva == UINT64_C(0x389344000), "map_reg echoes the register base");
    memset(in, 0, sizeof(in));
    in[4] = 7; /* out of range */
    memset(out, 0, sizeof(out));
    cb(&f, "D411", in, 16, out, 28, ASI_DCP_IOMFB_OK);
    check(out[24] == 1, "invalid map_reg index ret 1");

    /* D201 map_piodma with no piodma op: ret = EINVAL (22), the value
     * Asahi's own reject path returns (iomfb_template.c:295-298). */
    memset(in, 0, sizeof(in));
    memset(out, 0, sizeof(out));
    cb(&f, "D201", in, 12, out, 20, ASI_DCP_IOMFB_OK);
    check(out[16] == ASI_DCP_IOMFB_MAP_PIODMA_REJECT &&
              client.piodma_rejects == 1,
          "map_piodma rejected with EINVAL and counted");
}

/*
 * D201/D202 ACCEPT path -- the 0.1.330 boot-chain wall.  On hardware the
 * reject path (ops.map_piodma NULL) was measured as: 178 boot-storm
 * callbacks, exactly ONE declined, D120 chain stuck at Boot1Step=5 (A000
 * late_init_signal).  With the ops provided, D201 must map the memdesc at
 * its OWN DVA and reply {vaddr 0, dva, ret 0}, and D202 must unmap it --
 * matching Asahi dcpep_cb_map_piodma/dcpep_cb_unmap_piodma
 * (iomfb_template.c:263-332).
 */
static void test_piodma_map_unmap(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[28];
    uint8_t out[28];
    uint64_t dva;
    uint32_t id;
    unsigned int i;

    memset(&f, 0, sizeof(f));
    f.client = &client;
    f.next_dva = UINT64_C(0x10010000);
    f.wall_ms = UINT64_C(1723600000123);
    check(asi_dcp_iomfb_client_init(&client, ASI_DCP_IOMFB_FW_V13_5,
                                    &g_ops_piodma, &f, g_regs, 5u, 4u,
                                    0x1208u, true) == ASI_DCP_IOMFB_OK,
          "piodma client init");

    /* D451 allocate_buffer: unk0@0, size u64@4. */
    memset(in, 0, sizeof(in));
    in[5] = 0x20; /* size 0x2000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D451", in, 12, out, 28, ASI_DCP_IOMFB_OK);
    dva = 0;
    for (i = 0; i < 8; i++)
        dva |= (uint64_t)out[8 + i] << (8 * i);
    id = out[24];
    check(id == 1 && dva == UINT64_C(0x10010000) && client.memdesc[id].used,
          "allocate_buffer created memdesc id 1 (0 is the failure sentinel)");

    /* D201 map_piodma: buffer u64@0; resp vaddr@0=0, dva@8, ret@16=0. */
    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    memset(out, 0xFF, sizeof(out));
    cb(&f, "D201", in, 12, out, 20, ASI_DCP_IOMFB_OK);
    check(f.piodma_maps == 1 && f.piodma_last_dva == dva,
          "map_piodma op invoked with the memdesc's own DVA");
    {
        uint64_t reply_dva = 0;

        for (i = 0; i < 8; i++)
            reply_dva |= (uint64_t)out[8 + i] << (8 * i);
        check(reply_dva == dva, "D201 replies the piodma DVA at offset 8");
    }
    check(client.memdesc[id].piodma_mapped == 1u,
          "memdesc records the piodma mapping");
    check(client.piodma_rejects == 0, "accept path counts no reject");

    /* D202 unmap_piodma: buffer u64@0, vaddr u64@8, dva u64@16.  A dva
     * MISMATCH is warn-and-ignore (Asahi iomfb_template.c:322-327). */
    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    in[16] = 0xAA; /* wrong dva */
    cb(&f, "D202", in, 28, NULL, 0, ASI_DCP_IOMFB_OK);
    check(f.piodma_unmaps == 0 && client.memdesc[id].piodma_mapped == 1u,
          "dva mismatch does not unmap");

    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    for (i = 0; i < 8; i++)
        in[16 + i] = (uint8_t)(dva >> (8 * i));
    cb(&f, "D202", in, 28, NULL, 0, ASI_DCP_IOMFB_OK);
    check(f.piodma_unmaps == 1 && client.memdesc[id].piodma_mapped == 0u,
          "matching unmap_piodma unmaps and clears the flag");

    /* A second D202 for the now-unmapped buffer: warn-and-return. */
    cb(&f, "D202", in, 28, NULL, 0, ASI_DCP_IOMFB_OK);
    check(f.piodma_unmaps == 1, "double unmap is ignored");

    /* A failing platform map falls back to the EINVAL reject reply. */
    f.fail_piodma = 1;
    memset(in, 0, sizeof(in));
    in[0] = (uint8_t)id;
    memset(out, 0, sizeof(out));
    cb(&f, "D201", in, 12, out, 20, ASI_DCP_IOMFB_OK);
    check(out[16] == ASI_DCP_IOMFB_MAP_PIODMA_REJECT &&
              client.piodma_rejects == 1,
          "platform map failure produces Asahi's EINVAL reject");
}

static void test_prop_chunks(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t start_in[4] = {0x00, 0x20, 0, 0}; /* length 0x2000 */
    uint8_t *chunk_in;
    uint8_t out[4];

    fixture(&f, &client);
    chunk_in = calloc(1, 0x1008);
    check(chunk_in != NULL, "chunk buffer");

    memset(out, 0, sizeof(out));
    cb(&f, "D126", start_in, 4, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 1 && f.chunk_allocs == 1, "prop_start accepted");

    /* Spurious second start is refused (Asahi iomfb_template.c:514-517). */
    memset(out, 0, sizeof(out));
    cb(&f, "D126", start_in, 4, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 0, "spurious prop_start refused");

    /* chunk: data[0x1000], offset@0x1000, length@0x1004. */
    chunk_in[0x1000] = 0x00; /* offset 0 */
    chunk_in[0x1004] = 0x00;
    chunk_in[0x1005] = 0x10; /* length 0x1000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D127", chunk_in, 0x1008, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 1, "first chunk accepted");

    /* Overflowing chunk refused (Asahi iomfb_template.c:536-539). */
    chunk_in[0x1000] = 0x00;
    chunk_in[0x1001] = 0x18; /* offset 0x1800, 0x1800+0x1000 > 0x2000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D127", chunk_in, 0x1008, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 0, "overflowing chunk refused");

    memset(chunk_in, 0, 0x40);
    memset(out, 0, sizeof(out));
    cb(&f, "D128", chunk_in, 0x40, out, 4, ASI_DCP_IOMFB_OK);
    check(out[0] == 1 && f.chunk_frees == 1, "prop_end frees and accepts");
    free(chunk_in);
}

static void test_get_time_and_clock(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t out[8];
    uint64_t v;
    size_t i;

    fixture(&f, &client);
    memset(out, 0, sizeof(out));
    cb(&f, "D209", NULL, 0, out, 8, ASI_DCP_IOMFB_OK);
    v = 0;
    for (i = 0; i < 8; i++)
        v |= (uint64_t)out[i] << (8 * i);
    check(v == f.wall_ms, "D209 returns the platform wall clock in ms");

    {
        uint8_t zin[8];

        memset(zin, 0, sizeof(zin));
        memset(out, 0, sizeof(out));
        cb(&f, "D408", zin, 8, out, 8, ASI_DCP_IOMFB_OK);
    }
    v = 0;
    for (i = 0; i < 8; i++)
        v |= (uint64_t)out[i] << (8 * i);
    check(v == ASI_DCP_IOMFB_CLOCK_FREQUENCY,
          "D408 returns m1n1's clock constant (UNVERIFIED for t6020)");
}

static void test_mini_led_temperature(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[0x50];
    uint8_t out[12];
    uint64_t v;
    size_t i;

    fixture(&f, &client);
    /* obj bytes on the wire are 'S','U','M','P' (byte-reversed "PMUS"),
     * key "Temperature" (Asahi iomfb_template.c:225-236). */
    memset(in, 0, sizeof(in));
    in[0] = 'S';
    in[1] = 'U';
    in[2] = 'M';
    in[3] = 'P';
    memcpy(in + 4, "Temperature", 11);
    memset(out, 0, sizeof(out));
    cb(&f, "D401", in, sizeof(in), out, sizeof(out), ASI_DCP_IOMFB_OK);
    v = 0;
    for (i = 0; i < 8; i++)
        v |= (uint64_t)out[i] << (8 * i);
    check(v == ASI_DCP_IOMFB_MINI_LED_TEMPERATURE && out[8] == 1,
          "mini-LED SUMP/Temperature answered 3029/true");

    /* Any other property: value 0, ret false. */
    memset(in, 0, sizeof(in));
    memcpy(in, "XXXX", 4);
    memset(out, 0xFF, sizeof(out));
    memset(out, 0, sizeof(out));
    cb(&f, "D401", in, sizeof(in), out, sizeof(out), ASI_DCP_IOMFB_OK);
    check(out[8] == 0, "unknown sr_get_uint_prop stays false");
}

static void test_read_edt_data_echo(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[0x64];
    uint8_t out[36];

    fixture(&f, &client);
    /* key[0x40]@0, count@0x40, value[8]@0x44; Asahi echoes value[0] and
     * returns ret 0 (iomfb_template.c:487-494). */
    memset(in, 0, sizeof(in));
    in[0x44] = 0x5A;
    in[0x45] = 0xA5;
    memset(out, 0, sizeof(out));
    cb(&f, "D124", in, sizeof(in), out, sizeof(out), ASI_DCP_IOMFB_OK);
    check(out[0] == 0x5A && out[1] == 0xA5 && out[32] == 0,
          "read_edt_data echoes value[0] with ret 0");
}

static void test_unknown_callback_is_counted(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t out[8];

    fixture(&f, &client);
    memset(out, 0, sizeof(out));
    check(fake_dispatch_cb(&f, "D575", out, 4, out, 8) ==
              ASI_DCP_IOMFB_UNHANDLED,
          "unmodelled D575 declined (zeros ack via the runtime)");
    check(client.callbacks_unknown == 1 && client.last_unknown_id == 575,
          "first stranger recorded");
}

/* ---- Open chain ---- */

static void test_open_chain_success(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    static const char *expected[] = {
        "A401", /* start_signal, storm arrives inside */
        "A374", /* nested from D100? not scripted here */
    };
    unsigned int i;
    unsigned int idx;

    (void)expected;
    fixture(&f, &client);
    f.storm_on_a401 = 1;
    check(asi_dcp_iomfb_client_open(&client) == ASI_DCP_IOMFB_OK,
          "open chain succeeds");
    check(client.open_complete == 1 &&
              client.open_step == ASI_DCP_IOMFB_STEP_DONE,
          "open recorded as complete");
    check(client.is_main_display == 1, "is_main_display captured");
    check(client.boot1_seen == 1 && client.boot1_status == ASI_DCP_IOMFB_OK,
          "boot_1 chain ran to completion");

    /* Exact call order: A401 first; the D120 chain (A373 A445 A029 A466 A000
     * A463) nests INSIDE it, plus D206's A131; then A426 A449 A456 A411
     * (Asahi iomfb_template.c:1440-1476 + 606-656). */
    {
        static const char *want[] = {"A401", "A131", "A373", "A445", "A029",
                                     "A466", "A000", "A463", "A426", "A449",
                                     "A456", "A411"};
        check(f.call_count == sizeof(want) / sizeof(want[0]),
              "expected number of AP calls");
        for (i = 0; i < f.call_count; i++) {
            check(memcmp(f.calls[i].tag, want[i], 4) == 0,
                  "call order matches Asahi's chain");
        }
    }
    /* The version-gated wire details: A466/A000 carry a 4-byte padded true;
     * A000 is the V13_5 with-argument form. */
    for (idx = 0; idx < f.call_count; idx++) {
        if (memcmp(f.calls[idx].tag, "A466", 4) == 0 ||
            memcmp(f.calls[idx].tag, "A000", 4) == 0) {
            check(f.calls[idx].in_len == 4 && f.calls[idx].input[0] == 1 &&
                      f.calls[idx].input[1] == 0,
                  "flush_supports_power/late_init carry padded bool true");
        }
        if (memcmp(f.calls[idx].tag, "A426", 4) == 0) {
            check(f.calls[idx].in_len == 8 && f.calls[idx].input[0] == 6,
                  "get_color_remap_mode(mode=6) (Asahi iomfb_template.c:1464)");
        }
        if (memcmp(f.calls[idx].tag, "A449", 4) == 0) {
            check(f.calls[idx].in_len == 4 && f.calls[idx].input[0] == 0,
                  "enable_disable_video_power_savings(0)");
        }
        if (memcmp(f.calls[idx].tag, "A456", 4) == 0) {
            check(f.calls[idx].in_len == 0 && f.calls[idx].out_len == 0,
                  "first_client_open is void/void");
        }
    }
#if AGXW_ENABLE_IOMFB_CLIENT
    /* Breadcrumbs: every step announced BEFORE its call, the boot chain
     * nested inside step 1, and both chains explicitly completed.  This is
     * the record a hung boot leaves behind, so the exact order is the
     * contract. */
    {
        static const uint32_t want_notes[] = {
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_START_SIGNAL),
            NOTE_BOOT1(1u), NOTE_BOOT1(2u), NOTE_BOOT1(3u),
            NOTE_BOOT1(4u), NOTE_BOOT1(5u), NOTE_BOOT1(6u),
            NOTE_BOOT1(ASI_DCP_IOMFB_NOTE_BOOT1_DONE),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_COLOR_REMAP),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_POWER_SAVINGS),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_FIRST_CLIENT_OPEN),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_IS_MAIN_DISPLAY),
            NOTE_OPEN(ASI_DCP_IOMFB_STEP_DONE),
        };

        check(f.note_count == sizeof(want_notes) / sizeof(want_notes[0]),
              "expected number of breadcrumbs");
        for (i = 0; i < f.note_count; i++) {
            check(f.notes[i] == want_notes[i],
                  "breadcrumb order names each step before its call");
        }
    }
#endif
    /* Re-open without reset is refused. */
    check(asi_dcp_iomfb_client_open(&client) == ASI_DCP_IOMFB_ERR_STATE,
          "second open refused");
}

static void test_open_chain_fails_safe_on_late_step(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;

    fixture(&f, &client);
    f.storm_boot1_only = 1;
    f.fail_tag = "A456";
    check(asi_dcp_iomfb_client_open(&client) == ASI_DCP_IOMFB_ERR_CALL,
          "open fails when first_client_open fails");
    check(client.open_complete == 0 &&
              client.open_step == ASI_DCP_IOMFB_STEP_FIRST_CLIENT_OPEN,
          "failure records the exact step");
    check(client.open_status == ASI_DCP_IOMFB_ERR_CALL, "status retained");
#if AGXW_ENABLE_IOMFB_CLIENT
    check(f.note_count != 0 &&
              f.notes[f.note_count - 1u] ==
                  NOTE_OPEN(ASI_DCP_IOMFB_STEP_FIRST_CLIENT_OPEN),
          "last breadcrumb names the failing open step");
#endif
}

static void test_open_chain_fails_safe_on_boot1(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;

    fixture(&f, &client);
    f.storm_boot1_only = 1;
    f.fail_tag = "A029"; /* fail mid-boot-chain */
    check(asi_dcp_iomfb_client_open(&client) != ASI_DCP_IOMFB_OK,
          "open fails when the nested boot chain fails");
    check(client.boot1_seen == 1 && client.boot1_status != ASI_DCP_IOMFB_OK &&
              client.boot1_step == 3u,
          "boot chain failure names the failing nested call");
    check(client.open_complete == 0, "client not reported open");
#if AGXW_ENABLE_IOMFB_CLIENT
    /* The last breadcrumb is the dying call, never a completion marker --
     * exactly what a post-hang registry read must be able to rely on. */
    check(f.note_count == 4u && f.notes[f.note_count - 1u] == NOTE_BOOT1(3u),
          "last breadcrumb names the failing nested call");
#endif
}

static void test_reset_releases_everything(void)
{
    struct asi_dcp_iomfb_client client;
    struct fake f;
    uint8_t in[24];
    uint8_t out[28];

    fixture(&f, &client);
    memset(in, 0, sizeof(in));
    in[5] = 0x01; /* size 0x10000 */
    memset(out, 0, sizeof(out));
    cb(&f, "D451", in, 20, out, 28, ASI_DCP_IOMFB_OK);
    memset(in, 0, sizeof(in));
    in[4] = 1; /* map_reg index 1 */
    memset(out, 0, sizeof(out));
    cb(&f, "D411", in, 16, out, 28, ASI_DCP_IOMFB_OK);
    check(f.alloc_count == 2, "two mappings live");
    asi_dcp_iomfb_client_reset(&client);
    check(f.release_count == 2, "reset released every mapping");
    check(client.open_attempted == 0 && client.callbacks_handled == 0,
          "reset clears the open record");
    /* Static configuration survives so a re-open can run. */
    check(client.reg_count == 5u && client.bw_scratch_index == 4u,
          "reset preserves the register inventory");
}

int main(void)
{
    test_version_gate();
    test_init_refuses_wrong_firmware();
    test_constant_replies();
    test_rt_bandwidth_reply();
    test_memdesc_lifecycle();
    test_piodma_map_unmap();
    test_prop_chunks();
    test_get_time_and_clock();
    test_mini_led_temperature();
    test_read_edt_data_echo();
    test_unknown_callback_is_counted();
    test_open_chain_success();
    test_open_chain_fails_safe_on_late_step();
    test_open_chain_fails_safe_on_boot1();
    test_reset_releases_everything();
    puts("apple-dcp-iomfb: IOMFB AP-client bring-up contract passed");
    return 0;
}
