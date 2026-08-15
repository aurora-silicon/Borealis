/* SPDX-License-Identifier: MIT */
#include "../AppleNvmeCore.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-nvme: FAIL: %s\n", what);
        exit(1);
    }
}

/* ------------------------------------------------------------------ */
/* Struct sizes and offsets -- compile-time asserts live in the header;
 * these are the same facts re-checked at runtime via sizeof/offsetof. */
/* ------------------------------------------------------------------ */

static void test_sqe_layout(void)
{
    check(sizeof(struct ntasi_ans_sqe) == 64, "sizeof(sqe) == 64");
    check(offsetof(struct ntasi_ans_sqe, opcode) == 0x00, "sqe.opcode @ 0x00");
    check(offsetof(struct ntasi_ans_sqe, flags) == 0x01, "sqe.flags @ 0x01");
    check(offsetof(struct ntasi_ans_sqe, tag) == 0x02, "sqe.tag @ 0x02");
    check(offsetof(struct ntasi_ans_sqe, rsvd) == 0x03, "sqe.rsvd @ 0x03");
    check(offsetof(struct ntasi_ans_sqe, nsid) == 0x04, "sqe.nsid @ 0x04");
    check(offsetof(struct ntasi_ans_sqe, cdw2) == 0x08, "sqe.cdw2 @ 0x08");
    check(offsetof(struct ntasi_ans_sqe, cdw3) == 0x0c, "sqe.cdw3 @ 0x0c");
    check(offsetof(struct ntasi_ans_sqe, metadata) == 0x10, "sqe.metadata @ 0x10");
    check(offsetof(struct ntasi_ans_sqe, prp1) == 0x18, "sqe.prp1 @ 0x18");
    check(offsetof(struct ntasi_ans_sqe, prp2) == 0x20, "sqe.prp2 @ 0x20");
    check(offsetof(struct ntasi_ans_sqe, cdw10) == 0x28, "sqe.cdw10 @ 0x28");
    check(offsetof(struct ntasi_ans_sqe, cdw11) == 0x2c, "sqe.cdw11 @ 0x2c");
    check(offsetof(struct ntasi_ans_sqe, cdw12) == 0x30, "sqe.cdw12 @ 0x30");
    check(offsetof(struct ntasi_ans_sqe, cdw13) == 0x34, "sqe.cdw13 @ 0x34");
    check(offsetof(struct ntasi_ans_sqe, cdw14) == 0x38, "sqe.cdw14 @ 0x38");
    check(offsetof(struct ntasi_ans_sqe, cdw15) == 0x3c, "sqe.cdw15 @ 0x3c");
}

static void test_cqe_layout(void)
{
    check(sizeof(struct ntasi_ans_cqe) == 16, "sizeof(cqe) == 16");
    check(offsetof(struct ntasi_ans_cqe, result) == 0x00, "cqe.result @ 0x00");
    check(offsetof(struct ntasi_ans_cqe, rsvd) == 0x08, "cqe.rsvd @ 0x08");
    check(offsetof(struct ntasi_ans_cqe, tag) == 0x0c, "cqe.tag @ 0x0c");
    check(offsetof(struct ntasi_ans_cqe, status) == 0x0e, "cqe.status @ 0x0e");
}

static void test_tcb_layout(void)
{
    check(sizeof(struct ntasi_ans_tcb) == 128, "sizeof(tcb) == 128");
    check(offsetof(struct ntasi_ans_tcb, opcode) == 0x00, "tcb.opcode @ 0x00");
    check(offsetof(struct ntasi_ans_tcb, dma_flags) == 0x01, "tcb.dma_flags @ 0x01");
    check(offsetof(struct ntasi_ans_tcb, command_id) == 0x02, "tcb.command_id @ 0x02");
    check(offsetof(struct ntasi_ans_tcb, _unk0) == 0x03, "tcb._unk0 @ 0x03");
    check(offsetof(struct ntasi_ans_tcb, length) == 0x04, "tcb.length @ 0x04");
    check(offsetof(struct ntasi_ans_tcb, _unk1) == 0x06, "tcb._unk1 @ 0x06");
    check(offsetof(struct ntasi_ans_tcb, prp1) == 0x18, "tcb.prp1 @ 0x18");
    check(offsetof(struct ntasi_ans_tcb, prp2) == 0x20, "tcb.prp2 @ 0x20");
    check(offsetof(struct ntasi_ans_tcb, _unk2) == 0x28, "tcb._unk2 @ 0x28");
    check(offsetof(struct ntasi_ans_tcb, aes_iv) == 0x38, "tcb.aes_iv @ 0x38");
    check(offsetof(struct ntasi_ans_tcb, _aes_unk) == 0x40, "tcb._aes_unk @ 0x40");
}

/* ------------------------------------------------------------------ */
/* Register offsets golden table (nvme.c:18-56, spec section 2)        */
/* ------------------------------------------------------------------ */

static void test_register_offsets_golden_table(void)
{
    check(NTASI_ANS_REG_CC == 0x14u, "REG_CC");
    check(NTASI_ANS_REG_CSTS == 0x1cu, "REG_CSTS");
    check(NTASI_ANS_REG_AQA == 0x24u, "REG_AQA");
    check(NTASI_ANS_REG_ASQ == 0x28u, "REG_ASQ");
    check(NTASI_ANS_REG_ACQ == 0x30u, "REG_ACQ");
    check(NTASI_ANS_REG_DB_ASQ == 0x1000u, "REG_DB_ASQ");
    check(NTASI_ANS_REG_DB_ACQ == 0x1004u, "REG_DB_ACQ");
    check(NTASI_ANS_REG_DB_IOSQ == 0x1008u, "REG_DB_IOSQ");
    check(NTASI_ANS_REG_DB_IOCQ == 0x100cu, "REG_DB_IOCQ");
    check(NTASI_ANS_REG_BOOT_STATUS == 0x1300u, "REG_BOOT_STATUS");
    check(NTASI_ANS_BOOT_STATUS_OK == 0xde71ce55u, "BOOT_STATUS_OK");
    check(NTASI_ANS_REG_MAX_PEND_CMDS == 0x1210u, "REG_MAX_PEND_CMDS");
    check(NTASI_ANS_REG_UNKNOWN_CTRL == 0x24008u, "REG_UNKNOWN_CTRL");
    check(NTASI_ANS_UNKCTRL_PRP_NULL_CHECK == (1u << 11), "UNKCTRL_PRP_NULL_CHECK");
    check(NTASI_ANS_REG_LINEAR_SQ_CTRL == 0x24908u, "REG_LINEAR_SQ_CTRL");
    check(NTASI_ANS_LINEAR_SQ_EN == 1u, "LINEAR_SQ_EN");
    check(NTASI_ANS_REG_DB_LINEAR_ASQ == 0x2490cu, "REG_DB_LINEAR_ASQ");
    check(NTASI_ANS_REG_DB_LINEAR_IOSQ == 0x24910u, "REG_DB_LINEAR_IOSQ");
    check(NTASI_ANS_REG_NVMMU_NUM == 0x28100u, "REG_NVMMU_NUM");
    check(NTASI_ANS_REG_NVMMU_ASQ_BASE == 0x28108u, "REG_NVMMU_ASQ_BASE");
    check(NTASI_ANS_REG_NVMMU_IOSQ_BASE == 0x28110u, "REG_NVMMU_IOSQ_BASE");
    check(NTASI_ANS_REG_NVMMU_TCB_INVAL == 0x28118u, "REG_NVMMU_TCB_INVAL");
    check(NTASI_ANS_REG_NVMMU_TCB_STAT == 0x28120u, "REG_NVMMU_TCB_STAT");

    check(NTASI_ANS_CC_EN == 1u, "CC_EN");
    check(NTASI_ANS_CC_IOSQES_64 == UINT32_C(0x00060000),
          "CC IOSQES encodes 64-byte SQEs");
    check(NTASI_ANS_CC_IOCQES_16 == UINT32_C(0x00400000),
          "CC IOCQES encodes 16-byte CQEs");
    check(NTASI_ANS_CSTS_RDY == 1u, "CSTS_RDY");
    check(NTASI_ANS_CC_SHN_NORMAL == 1u && NTASI_ANS_CC_SHN_ABRUPT == 2u, "CC_SHN values");
    check(NTASI_ANS_CSTS_SHST_BUSY == 1u && NTASI_ANS_CSTS_SHST_DONE == 2u, "CSTS_SHST values");

    check(NTASI_ANS_ADMIN_CMD_DELETE_SQ == 0x00u, "ADMIN_CMD_DELETE_SQ");
    check(NTASI_ANS_ADMIN_CMD_CREATE_SQ == 0x01u, "ADMIN_CMD_CREATE_SQ");
    check(NTASI_ANS_ADMIN_CMD_DELETE_CQ == 0x04u, "ADMIN_CMD_DELETE_CQ");
    check(NTASI_ANS_ADMIN_CMD_CREATE_CQ == 0x05u, "ADMIN_CMD_CREATE_CQ");
    check(NTASI_ANS_QUEUE_CONTIGUOUS == 1u, "QUEUE_CONTIGUOUS");
    check(NTASI_ANS_QUEUE_CQ_IRQ_ENABLED == 2u, "QUEUE_CQ_IRQ_ENABLED");
    check(NTASI_ANS_CMD_FLUSH == 0x00u, "CMD_FLUSH");
    check(NTASI_ANS_CMD_WRITE == 0x01u, "CMD_WRITE");
    check(NTASI_ANS_CMD_READ == 0x02u, "CMD_READ");
    check(NTASI_ANS_TCB_DMA_FROM_DEVICE == 1u, "TCB_DMA_FROM_DEVICE");
    check(NTASI_ANS_TCB_DMA_TO_DEVICE == 2u, "TCB_DMA_TO_DEVICE");

    check(NTASI_ANS_QUEUE_SLOTS == 64u, "QUEUE_SLOTS");
    check(NTASI_ANS_QUEUE_ALIGN == 16384u, "QUEUE_ALIGN");
    check(NTASI_ANS_DATA_ALIGN == 4096u, "DATA_ALIGN");
}

/* ------------------------------------------------------------------ */
/* Register-value arithmetic (nvme.c:353-355, 366)                     */
/* ------------------------------------------------------------------ */

static void test_register_math(void)
{
    check(ntasi_ans_aqa(64) == 0x003F003Fu, "aqa(64) == 0x003F003F");
    check(ntasi_ans_max_pend_cmds(64) == 0x00400040u, "max_pend_cmds(64) == 0x00400040");
    check(ntasi_ans_nvmmu_num(64) == 0x3Fu, "nvmmu_num(64) == 0x3F");
    check(ntasi_ans_cc_config() == UINT32_C(0x00460000),
          "standard controller configuration");

    /* n = 1: queue depth of one -> all-zero register value. */
    check(ntasi_ans_aqa(1) == 0x00000000u, "aqa(1) == 0");
    check(ntasi_ans_nvmmu_num(1) == 0u, "nvmmu_num(1) == 0");

    check(ntasi_ans_sq_bytes(64) == 4096, "sq_bytes(64) == 4096");
    check(ntasi_ans_cq_bytes(64) == 1024, "cq_bytes(64) == 1024");
    check(ntasi_ans_tcb_bytes(64) == 8192, "tcb_bytes(64) == 8192");
    check(ntasi_ans_hw_t8015.submission_mode ==
              NTASI_ANS_SUBMISSION_CONVENTIONAL &&
              ntasi_ans_hw_t8015.max_queue_depth == 16 &&
              ntasi_ans_hw_t8015.admin_queue_depth == 16 &&
              ntasi_ans_hw_t8015.io_command_stride == 128,
          "T8015 conventional queue contract");
    check(ntasi_ans_hw_t8103.submission_mode ==
              NTASI_ANS_SUBMISSION_LINEAR_NVMMU &&
              ntasi_ans_hw_t8103.max_queue_depth == 64 &&
              ntasi_ans_hw_t8103.admin_queue_depth == 2 &&
              ntasi_ans_hw_t8103.io_command_stride == 64,
          "T8103/ANS2/ANS3 linear queue contract");
    check(ntasi_ans_command_bytes(&ntasi_ans_hw_t8015, true, 16) == 1024,
          "T8015 admin SQ allocation size");
    check(ntasi_ans_command_bytes(&ntasi_ans_hw_t8015, false, 16) == 2048,
          "T8015 I/O SQ allocation includes 128-byte stride");
    check(ntasi_ans_command_bytes(&ntasi_ans_hw_t8103, false, 64) == 4096,
          "T8103 I/O SQ allocation size");
}

static void test_doorbell_offsets(void)
{
    check(ntasi_ans_sq_db_off(true) == 0x2490Cu, "sq_db_off(admin) == 0x2490C");
    check(ntasi_ans_sq_db_off(false) == 0x24910u, "sq_db_off(io) == 0x24910");
    check(ntasi_ans_conventional_sq_db_off(true) == 0x1000u,
          "conventional_sq_db_off(admin) == 0x1000");
    check(ntasi_ans_conventional_sq_db_off(false) == 0x1008u,
          "conventional_sq_db_off(io) == 0x1008");
    check(ntasi_ans_cq_db_off(true) == 0x1004u, "cq_db_off(admin) == 0x1004");
    check(ntasi_ans_cq_db_off(false) == 0x100Cu, "cq_db_off(io) == 0x100C");

    /* DSTRD=0 cross-check: 0x1000 + (2*qid+1)*4 (spec section 2.1 INFERENCE). */
    check((uint32_t)(0x1000u + (2u * 0u + 1u) * 4u) == ntasi_ans_cq_db_off(true),
          "DSTRD=0 formula reproduces admin CQ doorbell");
    check((uint32_t)(0x1000u + (2u * 1u + 1u) * 4u) == ntasi_ans_cq_db_off(false),
          "DSTRD=0 formula reproduces IO CQ doorbell");
}

/* ------------------------------------------------------------------ */
/* Command builders (nvme.c:373-396, 482-494, 522-525, 541-549)        */
/* ------------------------------------------------------------------ */

static void test_cmd_create_iocq(void)
{
    struct ntasi_ans_sqe c;
    uint64_t prp1 = 0x1122334455660000ull;

    ntasi_ans_cmd_create_iocq(&c, 1, 64, prp1);
    check(c.opcode == NTASI_ANS_ADMIN_CMD_CREATE_CQ, "create_iocq opcode == 0x05");
    check(c.prp1 == prp1, "create_iocq prp1");
    check(c.cdw10 == 0x003F0001u, "create_iocq cdw10 == 0x003F0001");
    check(c.cdw11 == 0x00000003u, "create_iocq cdw11 == 0x00000003");
    check(c.cdw12 == 0 && c.cdw13 == 0 && c.nsid == 0, "create_iocq other fields zero");
}

static void test_cmd_create_iosq(void)
{
    struct ntasi_ans_sqe c;
    uint64_t prp1 = 0xaabbccddeeff0000ull;

    ntasi_ans_cmd_create_iosq(&c, 1, 1, 64, prp1);
    check(c.opcode == NTASI_ANS_ADMIN_CMD_CREATE_SQ, "create_iosq opcode == 0x01");
    check(c.prp1 == prp1, "create_iosq prp1");
    check(c.cdw10 == 0x003F0001u, "create_iosq cdw10 == 0x003F0001");
    check(c.cdw11 == 0x00010001u, "create_iosq cdw11 == 0x00010001");
}

static void test_cmd_delete_q(void)
{
    struct ntasi_ans_sqe c;

    ntasi_ans_cmd_delete_q(&c, NTASI_ANS_ADMIN_CMD_DELETE_SQ, 1);
    check(c.opcode == 0x00u, "delete_sq opcode");
    check(c.cdw10 == 1u, "delete_sq cdw10 == 1");

    ntasi_ans_cmd_delete_q(&c, NTASI_ANS_ADMIN_CMD_DELETE_CQ, 1);
    check(c.opcode == 0x04u, "delete_cq opcode");
    check(c.cdw10 == 1u, "delete_cq cdw10 == 1");
}

static void test_cmd_flush(void)
{
    struct ntasi_ans_sqe c;

    ntasi_ans_cmd_flush(&c, 5);
    check(c.opcode == NTASI_ANS_CMD_FLUSH, "flush opcode == 0");
    check(c.nsid == 5u, "flush nsid == 5");
    check(c.prp1 == 0 && c.prp2 == 0 && c.cdw10 == 0 && c.cdw12 == 0, "flush other words zero");
}

static void test_cmd_rw(void)
{
    struct ntasi_ans_sqe c;
    uint64_t prp1 = 0x2000ull;

    ntasi_ans_cmd_rw(&c, NTASI_ANS_CMD_READ, 1, 0x123456789ull, 1, prp1, 0);
    check(c.opcode == NTASI_ANS_CMD_READ, "rw opcode == 2");
    check(c.nsid == 1u, "rw nsid == 1");
    check(c.cdw10 == 0x23456789u, "rw cdw10 == 0x23456789");
    check(c.cdw11 == 0x1u, "rw cdw11 == 0x1");
    check(c.cdw12 == 1u, "rw cdw12 == 1");
    check(c.prp1 == prp1, "rw prp1");
    check(c.prp2 == 0, "rw prp2 == 0");
}

/* ------------------------------------------------------------------ */
/* TCB fill from a command (nvme.c:222-228)                            */
/* ------------------------------------------------------------------ */

static void test_tcb_fill(void)
{
    struct ntasi_ans_sqe c;
    struct ntasi_ans_tcb tcb;
    uint64_t prp1 = 0x2000ull;

    ntasi_ans_cmd_rw(&c, NTASI_ANS_CMD_READ, 1, 0x123456789ull, 1, prp1, 0);
    c.tag = 7;

    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_FROM_DEVICE);
    check(tcb.opcode == NTASI_ANS_CMD_READ, "tcb.opcode == 0x02");
    check(tcb.dma_flags == NTASI_ANS_TCB_DMA_FROM_DEVICE, "read TCB is device-to-host");
    check(tcb.command_id == 7u, "tcb.command_id == 7");
    check(tcb.length == 1u, "tcb.length == low 16 bits of cdw12");
    check(tcb.prp1 == prp1, "tcb.prp1 == sqe.prp1");
    check(tcb.prp2 == 0, "tcb.prp2 == sqe.prp2 == 0");
    check(tcb._unk0 == 0, "tcb._unk0 zero");
    for (size_t i = 0; i < sizeof(tcb._unk1); i++)
        check(tcb._unk1[i] == 0, "tcb._unk1 zero");
    for (size_t i = 0; i < sizeof(tcb._unk2); i++)
        check(tcb._unk2[i] == 0, "tcb._unk2 zero");
    for (size_t i = 0; i < sizeof(tcb.aes_iv); i++)
        check(tcb.aes_iv[i] == 0, "tcb.aes_iv zero");
    for (size_t i = 0; i < sizeof(tcb._aes_unk); i++)
        check(tcb._aes_unk[i] == 0, "tcb._aes_unk zero");

    c.cdw12 = 0x1234abcd;
    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_TO_DEVICE);
    check(tcb.dma_flags == NTASI_ANS_TCB_DMA_TO_DEVICE, "write TCB is host-to-device");
    check(tcb.length == 0xabcdu, "TCB length is the wire-format u16");
}

/*
 * A no-data command must declare no DMA direction.  m1n1 nvme.c:409 does
 * `if (!queue_cmd->prp1) tcb->dma_flags = 0;` and its nvme_flush() succeeds on
 * J813; this driver set dma_flags unconditionally, so FLUSH -- the only command
 * with no buffer -- was the only one the controller refused.  That refusal
 * surfaced as SYNCHRONIZE CACHE failing and Windows Setup dying at 45% with
 * ERROR_IO_DEVICE.
 */
static void test_tcb_fill_no_data_command_has_no_direction(void)
{
    struct ntasi_ans_sqe c;
    struct ntasi_ans_tcb tcb;

    ntasi_ans_cmd_flush(&c, 1);
    c.tag = 3;
    check(c.prp1 == 0, "flush carries no data pointer");

    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_FROM_DEVICE);
    check(tcb.opcode == NTASI_ANS_CMD_FLUSH, "flush TCB carries the opcode");
    check(tcb.dma_flags == 0,
          "PRP1 == 0 means dma_flags 0, whatever direction the caller passed");
    check(tcb.length == 0, "flush TCB transfers nothing");
    check(tcb.command_id == 3u, "flush TCB keeps the tag");

    /* The same must hold for a host-to-device caller. */
    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_TO_DEVICE);
    check(tcb.dma_flags == 0, "no-data TCB ignores TO_DEVICE too");

    /* ...and a command that DOES carry a buffer keeps its direction. */
    ntasi_ans_cmd_rw(&c, NTASI_ANS_CMD_WRITE, 1, 0, 0, 0x3000ull, 0);
    ntasi_ans_tcb_fill(&tcb, &c, NTASI_ANS_DMA_TO_DEVICE);
    check(tcb.dma_flags == NTASI_ANS_TCB_DMA_TO_DEVICE,
          "a real transfer still declares its direction");
}

/* ------------------------------------------------------------------ */
/* CQ head/phase consumer state machine (nvme.c:153-154, 242-268, 282)  */
/* ------------------------------------------------------------------ */

static void test_cqe_ready_and_code(void)
{
    check(ntasi_ans_cqe_ready(0x0000, 1) == false, "cqe_ready(0x0000, phase=1) == false");
    check(ntasi_ans_cqe_ready(0x0001, 1) == true, "cqe_ready(0x0001, phase=1) == true");
    check(ntasi_ans_cqe_ready(0x0000, 0) == true, "cqe_ready(0x0000, phase=0) == true");
    check(ntasi_ans_cqe_ready(0x0001, 0) == false, "cqe_ready(0x0001, phase=0) == false");

    check(ntasi_ans_cqe_code(0x0001) == 0u, "cqe_code(0x0001) == 0 (success)");
    check(ntasi_ans_cqe_code(0x0003) == 1u, "cqe_code(0x0003) == 1 (failure)");
}

static void test_cq_state_init(void)
{
    struct ntasi_ans_cq_state st = NTASI_ANS_CQ_STATE_INIT;

    check(st.head == 0, "init head == 0");
    check(st.phase == 1, "init phase == 1");
}

static void test_cq_advance(void)
{
    struct ntasi_ans_cq_state st;

    /* No wrap: 62 -> 63, phase unchanged. */
    st.head = 62;
    st.phase = 1;
    ntasi_ans_cq_advance(&st, NTASI_ANS_QUEUE_SLOTS);
    check(st.head == 63 && st.phase == 1, "advance 62,1 -> 63,1");

    /* Wrap at the end of a depth-64 queue: 63 -> 0, phase flips 1 -> 0. */
    st.head = 63;
    st.phase = 1;
    ntasi_ans_cq_advance(&st, NTASI_ANS_QUEUE_SLOTS);
    check(st.head == 0 && st.phase == 0, "advance 63,1 -> 0,0");

    /* Second wrap flips phase back: 63 -> 0, phase flips 0 -> 1. */
    st.head = 63;
    st.phase = 0;
    ntasi_ans_cq_advance(&st, NTASI_ANS_QUEUE_SLOTS);
    check(st.head == 0 && st.phase == 1, "advance 63,0 -> 0,1");
}

/* ------------------------------------------------------------------ */
/* ps_ans2 PMGR reset transaction                                     */
/* ------------------------------------------------------------------ */

struct pmgr_model {
    uint32_t value;
    uint32_t unrelated;
    unsigned writes;
    unsigned stalls;
    unsigned reset_edges;
    int drop_write;
    int sticky_nvmmu;
};

static uint32_t pmgr_read(void *opaque)
{
    return ((struct pmgr_model *)opaque)->value;
}

static void pmgr_write(void *opaque, uint32_t value)
{
    struct pmgr_model *model = opaque;
    uint32_t old = model->value;

    model->writes++;
    if (model->drop_write == (int)model->writes)
        return;
    model->value = value;
    if ((old & NTASI_ANS_PMGR_RESET) == 0 &&
        (value & NTASI_ANS_PMGR_RESET) != 0) {
        model->reset_edges++;
        model->sticky_nvmmu = 0;
    }
}

static void pmgr_stall(void *opaque, uint32_t usec)
{
    struct pmgr_model *model = opaque;
    model->stalls += usec;
}

static void test_pmgr_rmw_values(void)
{
    const uint32_t unrelated = UINT32_C(0x4528a00f) &
        ~(NTASI_ANS_PMGR_RESET | NTASI_ANS_PMGR_PS_RESET |
          NTASI_ANS_PMGR_DEV_DISABLE |
          NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_ACTUAL_MASK);
    uint32_t value = unrelated | NTASI_ANS_PMGR_FLAGS |
                     NTASI_ANS_PMGR_ACTUAL_ACTIVE;

    value = ntasi_ans_pmgr_disable_value(value);
    check((value & unrelated) == unrelated, "PMGR disable preserves unrelated bits");
    check((value & NTASI_ANS_PMGR_FLAGS) == 0, "PMGR disable clears FLAGS");
    check((value & NTASI_ANS_PMGR_DEV_DISABLE) != 0, "PMGR disable sets bit 10");

    value = ntasi_ans_pmgr_assert_value(value);
    check((value & unrelated) == unrelated, "PMGR assert preserves unrelated bits");
    check((value & NTASI_ANS_PMGR_RESET) != 0, "PMGR assert sets bit 31");

    value = ntasi_ans_pmgr_deassert_value(value);
    check((value & unrelated) == unrelated, "PMGR deassert preserves unrelated bits");
    check((value & NTASI_ANS_PMGR_RESET) == 0, "PMGR deassert clears bit 31");
    check((value & NTASI_ANS_PMGR_DEV_DISABLE) != 0,
          "PMGR deassert keeps device disabled");

    value = ntasi_ans_pmgr_enable_value(value);
    check((value & unrelated) == unrelated, "PMGR enable preserves unrelated bits");
    check((value & (NTASI_ANS_PMGR_RESET | NTASI_ANS_PMGR_DEV_DISABLE |
                    NTASI_ANS_PMGR_FLAGS)) == 0,
          "PMGR enable clears reset, disable, and FLAGS");
}

static void test_pmgr_power_on_clears_stale_control(void)
{
    const uint32_t unrelated = UINT32_C(0x004a0000);
    const uint32_t stale = unrelated | NTASI_ANS_PMGR_ACTUAL_ACTIVE |
        NTASI_ANS_PMGR_AUTO_ENABLE | NTASI_ANS_PMGR_PS_RESET |
        NTASI_ANS_PMGR_DEV_DISABLE | NTASI_ANS_PMGR_FLAGS;
    uint32_t value = ntasi_ans_pmgr_power_on_value(stale);

    check((value & unrelated) == unrelated,
          "PMGR power-on preserves unrelated state");
    check((value & (NTASI_ANS_PMGR_DEV_DISABLE |
                    NTASI_ANS_PMGR_PS_RESET |
                    NTASI_ANS_PMGR_AUTO_ENABLE |
                    NTASI_ANS_PMGR_FLAGS)) == 0,
          "PMGR power-on clears stale disable/reset/auto/flags");
    check((value & NTASI_ANS_PMGR_TARGET_MASK) ==
              NTASI_ANS_PMGR_TARGET_ACTIVE,
          "PMGR power-on targets ACTIVE");
}

static void test_pmgr_power_on_contract(void)
{
    static const struct ntasi_ans_pmgr_reset_ops ops = {
        pmgr_read, pmgr_write, pmgr_stall,
    };
    const uint32_t controls = NTASI_ANS_PMGR_AUTO_ENABLE |
        NTASI_ANS_PMGR_PS_RESET | NTASI_ANS_PMGR_DEV_DISABLE |
        NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_TARGET_MASK;
    const uint32_t unrelated = UINT32_C(0x4528a000) & ~controls;
    uint32_t current = unrelated | NTASI_ANS_PMGR_ACTUAL_ACTIVE |
        NTASI_ANS_PMGR_DEV_DISABLE | NTASI_ANS_PMGR_PS_RESET |
        NTASI_ANS_PMGR_RESET |
        NTASI_ANS_PMGR_AUTO_ENABLE | NTASI_ANS_PMGR_FLAGS | 3u;
    uint32_t programmed = ntasi_ans_pmgr_power_on_value(current);
    struct pmgr_model model = {.value = current};

    check((programmed & unrelated) == unrelated,
          "PMGR power-on preserves unrelated bits");
    check((programmed & (NTASI_ANS_PMGR_AUTO_ENABLE |
                         NTASI_ANS_PMGR_FLAGS)) == 0,
          "PMGR power-on clears auto/flags");
    check((programmed & (NTASI_ANS_PMGR_DEV_DISABLE |
                         NTASI_ANS_PMGR_PS_RESET)) == 0,
          "PMGR power-on clears stale domain disable/reset bits");
    check((programmed & NTASI_ANS_PMGR_RESET) != 0,
          "PMGR power-on preserves unrelated reset-controller bit");
    check((programmed & NTASI_ANS_PMGR_TARGET_MASK) ==
              NTASI_ANS_PMGR_TARGET_ACTIVE,
          "PMGR power-on requests target state 0xf");
    check(ntasi_ans_pmgr_power_on(&ops, &model, 3) ==
              NTASI_ANS_PMGR_POWER_OK,
          "already-active PMGR domain powers on");
    check(model.writes == 2,
          "PMGR power-on writes target then AUTO_ENABLE");
    check((model.value & NTASI_ANS_PMGR_AUTO_ENABLE) != 0,
          "PMGR power-on enables automatic management after ACTUAL=0xf");

    model = (struct pmgr_model){.value = unrelated};
    check(ntasi_ans_pmgr_power_on(&ops, &model, 3) ==
              NTASI_ANS_PMGR_POWER_ERR_TIMEOUT,
          "PMGR inactive ACTUAL state times out bounded");
    check(model.writes == 1 && model.stalls == 3,
          "PMGR timeout never writes AUTO_ENABLE and stalls exactly limit");
    check((model.value & NTASI_ANS_PMGR_AUTO_ENABLE) == 0,
          "PMGR timeout leaves AUTO_ENABLE clear");
}

static void run_pmgr_cycle(struct pmgr_model *model)
{
    static const struct ntasi_ans_pmgr_reset_ops ops = {
        pmgr_read, pmgr_write, pmgr_stall,
    };

    check(ntasi_ans_pmgr_reset_assert(&ops, model, 4) ==
              NTASI_ANS_PMGR_RESET_OK,
          "PMGR reset assert succeeds");
    check(model->writes == 2, "PMGR assert uses disable then reset writes");
    check((model->value & (NTASI_ANS_PMGR_DEV_DISABLE |
                           NTASI_ANS_PMGR_RESET)) ==
              (NTASI_ANS_PMGR_DEV_DISABLE | NTASI_ANS_PMGR_RESET),
          "PMGR remains held in reset before driver initialization");
    check(ntasi_ans_pmgr_reset_deassert(&ops, model, 4) ==
              NTASI_ANS_PMGR_RESET_OK,
          "PMGR reset deassert succeeds");
    check(model->writes == 4, "PMGR full cycle uses four ordered writes");
    check((model->value & (NTASI_ANS_PMGR_DEV_DISABLE |
                           NTASI_ANS_PMGR_RESET |
                           NTASI_ANS_PMGR_FLAGS)) == 0,
          "PMGR fully deasserted before RTKit boot or doorbells");
}

static void test_pmgr_reset_cycle_and_second_boot(void)
{
    struct pmgr_model model = {
        .value = NTASI_ANS_PMGR_ACTUAL_ACTIVE | UINT32_C(0x0040000f),
        .unrelated = UINT32_C(0x0040000f),
        .sticky_nvmmu = 1,
    };

    run_pmgr_cycle(&model);
    check(model.sticky_nvmmu == 0, "PMGR reset clears sticky NVMMU model state");
    check(model.reset_edges == 1, "first boot produces one reset edge");
    check((model.value & model.unrelated) == model.unrelated,
          "first boot preserves unrelated PMGR state");

    /* Model a warm second boot with stale controller state reintroduced. */
    model.writes = 0;
    model.sticky_nvmmu = 1;
    run_pmgr_cycle(&model);
    check(model.sticky_nvmmu == 0, "second boot also clears sticky NVMMU state");
    check(model.reset_edges == 2, "second boot produces a fresh reset edge");
}

static void test_pmgr_fail_closed_and_timeout(void)
{
    static const struct ntasi_ans_pmgr_reset_ops ops = {
        pmgr_read, pmgr_write, pmgr_stall,
    };
    struct pmgr_model model = {
        .value = NTASI_ANS_PMGR_ACTUAL_ACTIVE,
        .drop_write = 1,
    };

    check(ntasi_ans_pmgr_reset_assert(&ops, &model, 3) ==
              NTASI_ANS_PMGR_RESET_ERR_DISABLE_TIMEOUT,
          "PMGR dropped disable write times out");
    check(model.stalls == 3, "PMGR timeout is bounded");

    model = (struct pmgr_model){.value = 0};
    check(ntasi_ans_pmgr_reset_assert(&ops, &model, 3) ==
              NTASI_ANS_PMGR_RESET_ERR_NOT_ACTIVE,
          "PMGR inactive domain fails closed");
    check(model.writes == 0, "PMGR inactive domain is never written");

    model = (struct pmgr_model){
        .value = NTASI_ANS_PMGR_ACTUAL_ACTIVE | NTASI_ANS_PMGR_RESET,
    };
    check(ntasi_ans_pmgr_reset_assert(&ops, &model, 3) ==
              NTASI_ANS_PMGR_RESET_ERR_STALE_CONTROL,
          "PMGR stale reset control fails closed");
    check(model.writes == 0, "PMGR stale control is never overwritten");
}

/* ------------------------------------------------------------------ */
/* PMGR domain ordering -- the whole correctness property              */
/* ------------------------------------------------------------------ */

/*
 * Ordering must be pinned even though all four domains are already ACTIVE on
 * the current J414s (measured 2026-07-30), because the driver has to be
 * correct on a machine where they are not, and because APCIE_ST_SYS has both
 * APCIE_ST and ANS2 as parents -- touching it first would mean touching a
 * domain whose parents are down, which stalls the bus instead of failing.
 */
static void test_pmgr_sequence_order_is_pinned(void)
{
    check(NTASI_ANS_PMGR_DOMAIN_COUNT == 4, "four ANS PMGR domains");

    check(ntasi_ans_pmgr_power_sequence[0].domain ==
              NTASI_ANS_PMGR_DOMAIN_APCIE_ST,
          "step 0 is APCIE_ST");
    check(ntasi_ans_pmgr_power_sequence[1].domain ==
              NTASI_ANS_PMGR_DOMAIN_ANS2,
          "step 1 is ANS2");
    check(ntasi_ans_pmgr_power_sequence[2].domain ==
              NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS,
          "step 2 is APCIE_ST_SYS");
    check(ntasi_ans_pmgr_power_sequence[3].domain ==
              NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS,
          "step 3 is APCIE_ST1_SYS");

    /* ADT spellings (UPPERCASE), not Linux devicetree ps_* names. */
    check(strcmp(ntasi_ans_pmgr_power_sequence[0].adt_name,
                 "APCIE_ST") == 0, "step 0 ADT name");
    check(strcmp(ntasi_ans_pmgr_power_sequence[1].adt_name,
                 "ANS2") == 0, "step 1 ADT name");
    check(strcmp(ntasi_ans_pmgr_power_sequence[2].adt_name,
                 "APCIE_ST_SYS") == 0, "step 2 ADT name");
    check(strcmp(ntasi_ans_pmgr_power_sequence[3].adt_name,
                 "APCIE_ST1_SYS") == 0, "step 3 ADT name");

    /*
     * _CRS ABI from Mu AcpiPlatformDxe: 3=ANS2 4=APCIE_ST 5=APCIE_ST_SYS
     * 6=APCIE_ST1_SYS.  Emission order deliberately differs from bring-up
     * order, which is exactly why this mapping is asserted explicitly.
     */
    check(ntasi_ans_pmgr_power_sequence[0].resource_index == 4,
          "APCIE_ST is _CRS resource 4");
    check(ntasi_ans_pmgr_power_sequence[1].resource_index == 3,
          "ANS2 is _CRS resource 3");
    check(ntasi_ans_pmgr_power_sequence[2].resource_index == 5,
          "APCIE_ST_SYS is _CRS resource 5");
    check(ntasi_ans_pmgr_power_sequence[3].resource_index == 6,
          "APCIE_ST1_SYS is _CRS resource 6");

    /* Offsets within the pmgr_east block (Asahi t602x-pmgr.dtsi). */
    check(ntasi_ans_pmgr_power_sequence[0].block_offset == 0x1a0u,
          "APCIE_ST at +0x1a0");
    check(ntasi_ans_pmgr_power_sequence[1].block_offset == 0x1a8u,
          "ANS2 at +0x1a8");
    check(ntasi_ans_pmgr_power_sequence[2].block_offset == 0x408u,
          "APCIE_ST_SYS at +0x408");
    check(ntasi_ans_pmgr_power_sequence[3].block_offset == 0x410u,
          "APCIE_ST1_SYS at +0x410");
}

/* Records the order in which domains are actually touched. */
struct pmgr_sequence_model {
    struct pmgr_model domains[NTASI_ANS_PMGR_DOMAIN_COUNT];
    int touched[NTASI_ANS_PMGR_DOMAIN_COUNT];
    unsigned touch_count;
    int begun[NTASI_ANS_PMGR_DOMAIN_COUNT];
    unsigned begin_count;
    int refuse_domain; /* domain that never reaches ACTUAL=ACTIVE, or -1 */
    /* Per-domain `done` status, indexed by domain id.  Seeded with a value
     * no status can take so "never reported" is distinguishable from
     * NTASI_ANS_PMGR_POWER_OK, which is zero. */
    int done_status[NTASI_ANS_PMGR_DOMAIN_COUNT];
};
#define PMGR_SEQUENCE_DONE_UNSET (-999)

static struct pmgr_sequence_model *sequence_model;
static int sequence_current_domain;

static uint32_t sequence_read(void *opaque)
{
    struct pmgr_model *model = opaque;
    int domain = (int)(model - sequence_model->domains);
    unsigned i;

    for (i = 0; i < sequence_model->touch_count; ++i)
        if (sequence_model->touched[i] == domain)
            break;
    if (i == sequence_model->touch_count)
        sequence_model->touched[sequence_model->touch_count++] = domain;
    sequence_current_domain = domain;
    return model->value;
}

static void sequence_write(void *opaque, uint32_t value)
{
    struct pmgr_model *model = opaque;
    int domain = (int)(model - sequence_model->domains);

    sequence_current_domain = domain;
    model->writes++;
    if (domain == sequence_model->refuse_domain) {
        /* Accept the write but never report ACTUAL=ACTIVE. */
        model->value = value & ~NTASI_ANS_PMGR_ACTUAL_MASK;
        return;
    }
    model->value = value;
}

static void sequence_stall(void *opaque, uint32_t usec)
{
    struct pmgr_model *model = opaque;
    model->stalls += usec;
}

static void *sequence_domain(void *context,
                             enum ntasi_ans_pmgr_domain_id domain)
{
    struct pmgr_sequence_model *model = context;

    /*
     * A resolver must report an unavailable domain rather than dereference,
     * which is exactly what the driver's PmgrSequenceDomain does when a PMGR
     * aperture failed to map.
     */
    if (model == NULL || domain >= NTASI_ANS_PMGR_DOMAIN_COUNT)
        return NULL;
    return &model->domains[domain];
}

static void sequence_begin(void *context,
                           const struct ntasi_ans_pmgr_domain_step *step)
{
    struct pmgr_sequence_model *model = context;

    model->begun[model->begin_count++] = (int)step->domain;
}

static const struct ntasi_ans_pmgr_reset_ops sequence_ops = {
    sequence_read, sequence_write, sequence_stall,
};
static void sequence_done(void *context,
                          const struct ntasi_ans_pmgr_domain_step *step,
                          int status)
{
    struct pmgr_sequence_model *model = context;

    model->done_status[step->domain] = status;
}

static const struct ntasi_ans_pmgr_sequence_ops sequence_seq_ops = {
    sequence_domain, sequence_begin, sequence_done,
};

static void init_sequence_model(struct pmgr_sequence_model *model,
                                uint32_t value, int refuse)
{
    unsigned i;

    memset(model, 0, sizeof(*model));
    model->refuse_domain = refuse;
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i) {
        model->domains[i].value = value;
        model->done_status[i] = PMGR_SEQUENCE_DONE_UNSET;
    }
    sequence_model = model;
    sequence_current_domain = -1;
}

static void test_pmgr_sequence_executes_in_table_order(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t602x =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T602X_ASC_BASE);
    struct pmgr_sequence_model model;
    unsigned int failed = 99;

    /* Cold: nothing active yet, every domain must be powered up in order. */
    init_sequence_model(&model, 0, -1);
    /* Make each domain reach ACTIVE as soon as it is written. */
    for (unsigned i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i)
        model.domains[i].value = NTASI_ANS_PMGR_ACTUAL_ACTIVE;
    /* ACTUAL is active but TARGET is not, so a corrective write is required. */
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x, &model, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_OK,
          "cold sequence powers on all four domains");
    check(failed == NTASI_ANS_PMGR_DOMAIN_COUNT,
          "successful sequence reports past-the-end step");
    check(model.touch_count == NTASI_ANS_PMGR_DOMAIN_COUNT,
          "every domain touched exactly once");
    check(model.touched[0] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST &&
              model.touched[1] == NTASI_ANS_PMGR_DOMAIN_ANS2 &&
              model.touched[2] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS &&
              model.touched[3] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS,
          "domains touched in APCIE_ST -> ANS2 -> APCIE_ST_SYS -> "
          "APCIE_ST1_SYS order");
    check(model.begin_count == NTASI_ANS_PMGR_DOMAIN_COUNT &&
              model.begun[0] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST &&
              model.begun[1] == NTASI_ANS_PMGR_DOMAIN_ANS2 &&
              model.begun[2] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS &&
              model.begun[3] == NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS,
          "telemetry begin hook fires in the same pinned order");
}

static void test_pmgr_sequence_already_active_is_a_noop(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t602x =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T602X_ASC_BASE);
    struct pmgr_sequence_model model;
    unsigned int failed = 99;
    unsigned i;

    /*
     * The measured J414s state: ACTUAL=0xf TARGET=0xf, no stale control bits.
     * Expect zero writes to every domain.
     */
    init_sequence_model(&model,
                        NTASI_ANS_PMGR_ACTUAL_ACTIVE |
                            NTASI_ANS_PMGR_TARGET_ACTIVE,
                        -1);
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x, &model, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_OK,
          "already-active sequence succeeds");
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i) {
        check(model.domains[i].writes == 0,
              "already-active domain is never written");
        check(model.domains[i].stalls == 0,
              "already-active domain adds no stall latency");
    }
    check(model.touch_count == NTASI_ANS_PMGR_DOMAIN_COUNT,
          "already-active domains are still each read once");
}

static void test_pmgr_sequence_stale_control_still_corrected(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t602x =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T602X_ASC_BASE);
    struct pmgr_sequence_model model;
    unsigned int failed = 99;

    /*
     * ACTUAL=0xf but DEV_DISABLE latched: must NOT be treated as a no-op,
     * because the stale bit would block the later ANS2 reset transaction.
     */
    init_sequence_model(&model,
                        NTASI_ANS_PMGR_ACTUAL_ACTIVE |
                            NTASI_ANS_PMGR_TARGET_ACTIVE |
                            NTASI_ANS_PMGR_DEV_DISABLE,
                        -1);
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x, &model, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_OK,
          "stale-control domains are corrected");
    check(model.domains[0].writes > 0,
          "domain with latched DEV_DISABLE is written");
    check((model.domains[0].value & NTASI_ANS_PMGR_DEV_DISABLE) == 0,
          "latched DEV_DISABLE is cleared");
}

static void test_pmgr_sequence_fails_closed_midway(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t602x =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T602X_ASC_BASE);
    struct pmgr_sequence_model model;
    unsigned int failed = 99;

    /*
     * ANS2 (step 1) refuses to go ACTIVE.  The sequence must stop there and
     * never touch APCIE_ST_SYS or APCIE_ST1_SYS, whose bring-up depends on
     * it -- that is the fail-closed property that keeps us off an unpowered
     * domain's MMIO.
     */
    init_sequence_model(&model, 0, NTASI_ANS_PMGR_DOMAIN_ANS2);
    model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST].value =
        NTASI_ANS_PMGR_ACTUAL_ACTIVE;
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x, &model, 3, &failed) ==
              NTASI_ANS_PMGR_POWER_ERR_TIMEOUT,
          "sequence reports the failing domain's timeout");
    check(failed == 1, "failed step is ANS2 at index 1");
    check(model.touch_count == 2,
          "sequence stops after the failing domain");
    check(model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS].writes == 0 &&
              model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS].stalls == 0,
          "APCIE_ST_SYS never touched after ANS2 failure");
    check(model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS].writes == 0 &&
              model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS].stalls == 0,
          "APCIE_ST1_SYS never touched after ANS2 failure");
}

static void test_pmgr_sequence_missing_resource_fails_closed(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t602x =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T602X_ASC_BASE);
    struct pmgr_sequence_model model;
    unsigned int failed = 99;

    init_sequence_model(&model, NTASI_ANS_PMGR_ACTUAL_ACTIVE, -1);
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x, NULL, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_ERR_ARGUMENT,
          "NULL context fails closed");
    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t602x, &model, 0, &failed) ==
              NTASI_ANS_PMGR_POWER_ERR_ARGUMENT,
          "zero poll limit fails closed");
}

/*
 * The layout guard exists because a wrong PMGR base is actively dangerous:
 * Mu's PcdAppleAnsPmgr*Base currently use the 0x28e080000 `pmgr` base, where
 * +0x1a0/+0x1a8 are ps_dcs_09/ps_dcs_10 -- always-on DRAM controller
 * power-state words.  Those addresses pass every relative/offset/alignment
 * check, so only an explicit block check catches them.
 */
static void test_pmgr_layout_validation(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t602x =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T602X_ASC_BASE);
    uint64_t good[NTASI_ANS_PMGR_DOMAIN_COUNT];
    uint64_t bad[NTASI_ANS_PMGR_DOMAIN_COUNT];
    unsigned int failed = 99;
    unsigned i;

    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i) {
        const struct ntasi_ans_pmgr_domain_step *step =
            &ntasi_ans_pmgr_power_sequence[i];
        good[step->domain] =
            NTASI_ANS_PMGR_T602X_EAST_BASE + step->block_offset;
    }
    check(ntasi_ans_pmgr_validate_layout(good, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_OK,
          "live-measured J414s PMGR addresses validate");
    check(failed == NTASI_ANS_PMGR_DOMAIN_COUNT,
          "successful validation reports past-the-end step");

    /* Exactly the four addresses Mu emits today. */
    memcpy(bad, good, sizeof(bad));
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i)
        bad[i] = good[i] - NTASI_ANS_PMGR_T602X_EAST_BASE +
                 UINT64_C(0x28e080000);
    check(ntasi_ans_pmgr_validate_layout(bad, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_BLOCK,
          "wrong pmgr block base (ps_dcs_09/10 aliases) is rejected");

    memcpy(bad, good, sizeof(bad));
    bad[NTASI_ANS_PMGR_DOMAIN_ANS2] += 1u;
    check(ntasi_ans_pmgr_validate_layout(bad, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_ALIGNMENT,
          "misaligned PMGR word is rejected");

    memcpy(bad, good, sizeof(bad));
    bad[NTASI_ANS_PMGR_DOMAIN_ANS2] =
        good[NTASI_ANS_PMGR_DOMAIN_APCIE_ST];
    check(ntasi_ans_pmgr_validate_layout(bad, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x, &failed) !=
              NTASI_ANS_PMGR_LAYOUT_OK,
          "duplicate/swapped PMGR addresses are rejected");

    memcpy(bad, good, sizeof(bad));
    bad[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
        NTASI_ANS_PMGR_T602X_EAST_BASE + UINT64_C(0x418);
    check(ntasi_ans_pmgr_validate_layout(bad, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_OFFSET,
          "right block but wrong offset (ps_apcie_gp_sys) is rejected");
    check(failed == 3, "offset failure reports the APCIE_ST1_SYS step");

    check(ntasi_ans_pmgr_validate_layout(NULL, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_ARGUMENT,
          "NULL address array fails closed");
    check(ntasi_ans_pmgr_validate_layout(good, 3, t602x, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_ARGUMENT,
          "short address array fails closed");
    check(ntasi_ans_pmgr_validate_layout(good, NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         NULL, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_ARGUMENT,
          "unknown SoC (NULL layout) fails closed rather than assuming T602x");
}

/*
 * The SoC table itself.  Every value below is what Mu's live-ADT walk printed
 * on the UART of the actual machine, so a regression here is a regression
 * against measured hardware rather than against a restatement of the code.
 */
static void test_pmgr_soc_layouts(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t602x =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T602X_ASC_BASE);
    const struct ntasi_ans_pmgr_soc_layout *t8142 =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T8142_ASC_BASE);
    uint64_t addresses[NTASI_ANS_PMGR_DOMAIN_COUNT];
    unsigned int failed = 99;
    unsigned i;

    check(t602x != NULL && t8142 != NULL, "both measured SoCs resolve");
    check(t602x != t8142, "the two SoCs are distinct rows");
    check(ntasi_ans_pmgr_soc_for_asc_base(0) == NULL,
          "a zero ASC aperture resolves to no SoC");
    check(ntasi_ans_pmgr_soc_for_asc_base(UINT64_C(0x38F400000)) == NULL,
          "an unmeasured SoC (T600x ANS base) resolves to no SoC");

    /*
     * The T602x row must still be the compile-time constants the rest of the
     * driver and these tests reference -- the refactor that introduced the
     * table must not have moved J414s by a byte.
     */
    check(t602x->block_base == NTASI_ANS_PMGR_T602X_EAST_BASE,
          "T602x block base unchanged by the SoC-table refactor");
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i) {
        const struct ntasi_ans_pmgr_domain_step *step =
            &ntasi_ans_pmgr_power_sequence[i];

        check(t602x->offset[step->domain] == step->block_offset,
              "T602x layout offset matches the domain table");
        check(t602x->policy[step->domain] == NTASI_ANS_PMGR_POLICY_REQUIRED,
              "every T602x domain is still required");
    }

    /* J813, measured 2026-08-12 from Mu's pmgr-domain-report. */
    check(t8142->block_base == UINT64_C(0x380700000),
          "T8142 pmgr block is reg tuple 0");
    check(t8142->block_base + t8142->offset[NTASI_ANS_PMGR_DOMAIN_ANS2] ==
              UINT64_C(0x380700300),
          "T8142 ANS word is 0x380700300");
    check(t8142->block_base + t8142->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] ==
              UINT64_C(0x380700410),
          "T8142 APCIE_ST word is 0x380700410");
    check(t8142->block_base +
              t8142->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] ==
              UINT64_C(0x380700520),
          "T8142 APCIE_SYS_ST word is 0x380700520");
    check(t8142->policy[NTASI_ANS_PMGR_DOMAIN_ANS2] ==
              NTASI_ANS_PMGR_POLICY_REQUIRED &&
          t8142->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] ==
              NTASI_ANS_PMGR_POLICY_REQUIRED,
          "T8142 requires ANS and APCIE_ST");
    check(t8142->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] ==
              NTASI_ANS_PMGR_POLICY_ADVISORY,
          "T8142 APCIE_SYS_ST is advisory -- read, never written");
    check(t8142->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] ==
              NTASI_ANS_PMGR_POLICY_ABSENT,
          "T8142 has no APCIE_ST1_SYS");
    /* Every offset must stay inside the single 4 KiB page the driver maps. */
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i)
        check(t8142->offset[i] < UINT64_C(0x1000),
              "T8142 offsets fit the one mapped page");

    /*
     * THE REGRESSION THIS WHOLE CHANGE EXISTS FOR: on 2026-08-12 the driver
     * refused to start on J813 with PMGR-preflight status NO_WORDS, because
     * validate_layout compared T8142 addresses against the T602x block.
     */
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i)
        addresses[i] = t8142->policy[i] == NTASI_ANS_PMGR_POLICY_ABSENT ?
                       0 : t8142->block_base + t8142->offset[i];
    check(ntasi_ans_pmgr_validate_layout(addresses,
                                         NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t8142, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_OK,
          "measured J813 PMGR addresses validate against the T8142 layout");
    check(failed == NTASI_ANS_PMGR_DOMAIN_COUNT,
          "successful T8142 validation reports past-the-end step");

    /* ...and are still rejected when judged as the wrong SoC, both ways. */
    check(ntasi_ans_pmgr_validate_layout(addresses,
                                         NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t602x, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_BLOCK,
          "T8142 addresses are rejected against the T602x layout");

    /* An absent domain that somehow resolved to an address is a refusal, not
     * a shrug: the driver would be about to write a word it cannot name. */
    addresses[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
        t8142->block_base + UINT64_C(0x530);
    check(ntasi_ans_pmgr_validate_layout(addresses,
                                         NTASI_ANS_PMGR_DOMAIN_COUNT,
                                         t8142, &failed) ==
              NTASI_ANS_PMGR_LAYOUT_ERR_BLOCK,
          "an address for a domain this SoC lacks is rejected");
}

/*
 * A non-required domain must be stepped over without a single register
 * access.  If this ever regresses, J813 takes a power-on timeout on
 * APCIE_SYS_ST -- whose PS_TARGET is already 0xF, so the write cannot help --
 * and the adapter fails at PMGR-power-on-sequence instead of starting.
 */
static void test_pmgr_sequence_skips_absent_and_advisory(void)
{
    const struct ntasi_ans_pmgr_soc_layout *t8142 =
        ntasi_ans_pmgr_soc_for_asc_base(NTASI_ANS_T8142_ASC_BASE);
    struct pmgr_sequence_model model;
    unsigned int failed = 99;
    unsigned i;

    /* Required domains already ACTIVE; the advisory one wedged exactly as
     * measured on J813 -- PS_ACTUAL 0 with PS_TARGET already ACTIVE. */
    init_sequence_model(&model,
                        NTASI_ANS_PMGR_ACTUAL_ACTIVE |
                            NTASI_ANS_PMGR_TARGET_ACTIVE,
                        -1);
    model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS].value =
        NTASI_ANS_PMGR_TARGET_ACTIVE;
    model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS].writes = 0;
    model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS].writes = 0;

    check(ntasi_ans_pmgr_power_on_sequence(&sequence_ops, &sequence_seq_ops,
                                           t8142, &model, 4, &failed) ==
              NTASI_ANS_PMGR_POWER_OK,
          "a wedged advisory domain does not fail the T8142 sequence");
    check(model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS].writes == 0,
          "the advisory domain was never written");
    check(model.domains[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS].writes == 0,
          "the absent domain was never written");
    for (i = 0; i < NTASI_ANS_PMGR_DOMAIN_COUNT; ++i)
        check(model.done_status[i] ==
                  (t8142->policy[i] == NTASI_ANS_PMGR_POLICY_REQUIRED ?
                       NTASI_ANS_PMGR_POWER_OK_ALREADY_ACTIVE :
                       NTASI_ANS_PMGR_POWER_OK_SKIPPED),
              "every domain reported the status its policy implies");
}

/*
 * The pre-flight predicate, against the exact word J813 presents.
 *
 * A bare PS_ACTUAL compare called APCIE_SYS_ST dead and ACPI\NTAS2003 came up
 * CM_PROB_FAILED_START.  Linux's apple_pmgr_ps_is_active() is the reference.
 */
static void test_pmgr_domain_is_active_matches_linux(void)
{
    /* MEASURED on J813 2026-08-14: PMGR "APCIE_SYS_ST" @0x380700520. */
    check(ntasi_ans_pmgr_domain_is_active(0x1000030Fu),
          "auto-PM domain with PS_TARGET ACTIVE counts as active");
    /* The two domains that arrive genuinely on, same boot. */
    check(ntasi_ans_pmgr_domain_is_active(0x0F0020FFu), "ANS reads active");
    check(ntasi_ans_pmgr_domain_is_active(0x000002FFu),
          "APCIE_ST reads active");

    /* ...and it must still be fail-closed.  Each of these is one bit away
     * from the auto-PM case above and none of them is usable. */
    check(!ntasi_ans_pmgr_domain_is_active(0x0000030Fu),
          "PS_TARGET ACTIVE without AUTO_ENABLE is NOT active");
    check(!ntasi_ans_pmgr_domain_is_active(0x10000300u),
          "AUTO_ENABLE without PS_TARGET ACTIVE is NOT active");
    check(!ntasi_ans_pmgr_domain_is_active(0x10000305u),
          "AUTO_ENABLE with a partial PS_TARGET is NOT active");
    check(!ntasi_ans_pmgr_domain_is_active(0u), "a zero word is NOT active");
}

/*
 * T8142 deleted three ANS2 control registers.  These flags are what stops the
 * driver reading them; a wrong default here is a fabric abort on hardware,
 * not a failed assertion, so pin every generation's row.
 */
static void test_ans_hw_register_generations(void)
{
    check(ntasi_ans_hw_t8142.submission_mode ==
              NTASI_ANS_SUBMISSION_LINEAR_NVMMU,
          "T8142 is linear-NVMMU");
    check(!ntasi_ans_hw_t8142.linear_sq_ctrl_present,
          "T8142 has no LINEAR_SQ_CTRL (+0x24908 aborts)");
    check(!ntasi_ans_hw_t8142.prp_null_check_ctrl_present,
          "T8142 has no PRP-null-check control (+0x24008)");
    check(!ntasi_ans_hw_t8142.max_pend_cmds_ctrl_present,
          "T8142 has no legacy MAX_PEND_CMDS (+0x1210 is IOQA)");
    check(ntasi_ans_hw_t8142.secure_io_queue_registers,
          "T8142 admits I/O queues through the secure BAR");

    /* The generation that DOES have them must not have been changed. */
    check(ntasi_ans_hw_t8103.linear_sq_ctrl_present &&
              ntasi_ans_hw_t8103.prp_null_check_ctrl_present &&
              ntasi_ans_hw_t8103.max_pend_cmds_ctrl_present &&
              !ntasi_ans_hw_t8103.secure_io_queue_registers,
          "T8103 keeps the full ANS2 register contract");
    check(!ntasi_ans_hw_t8015.secure_io_queue_registers,
          "T8015 has no secure I/O queue window");

    /* IOQA shares an offset with the register it replaced.  They are never
     * both present, and that is the only thing making the reuse safe. */
    check(NTASI_ANS_REG_T8142_IOQA == NTASI_ANS_REG_MAX_PEND_CMDS,
          "IOQA reuses the MAX_PEND_CMDS offset");
    check(NTASI_ANS_REG_T8142_IOSQ_ADDR == 0x1200u &&
              NTASI_ANS_REG_T8142_IOCQ_ADDR == 0x1208u,
          "T8142 secure I/O queue window is +0x1200/+0x1208");
}

/*
 * J813's REAL layout, transcribed from diskpart on the target 2026-08-14.
 * Sizes/offsets are diskpart's rounded display values converted to 4096-byte
 * LBAs, so they are approximate -- what matters is the SHAPE: four partitions,
 * the fourth ending at the last block, and all the free space in a gap in the
 * middle.  A tail-only search finds nothing usable on this disk, which is the
 * bug this test exists to prevent from coming back.
 */
#define J813_BLOCKS_PER_GB (1024ull * 1024ull * 1024ull / 4096ull)
#define J813_BLOCKS_PER_MB (1024ull * 1024ull / 4096ull)

static void test_largest_free_run_on_the_real_j813_layout(void)
{
    const uint64_t first_usable = 6;
    const uint64_t last_usable = 122138133ull - 34ull;
    struct ntasi_ans_lba_extent extents[4];
    uint64_t start = 0, end = 0, gap_start, gap_end;

    /* P1  550 MB at 24 KB */
    extents[0].start = 6;
    extents[0].end = extents[0].start + 550ull * J813_BLOCKS_PER_MB - 1u;
    /* P2  230 GB at 550 MB */
    extents[1].start = 550ull * J813_BLOCKS_PER_MB;
    extents[1].end = extents[1].start + 230ull * J813_BLOCKS_PER_GB - 1u;
    /* P3  3814 MB at 230 GB */
    extents[2].start = 230ull * J813_BLOCKS_PER_GB;
    extents[2].end = extents[2].start + 3814ull * J813_BLOCKS_PER_MB - 1u;
    /* P4  5119 MB at 460 GB, reaching the end of the disk */
    extents[3].start = 460ull * J813_BLOCKS_PER_GB;
    extents[3].end = last_usable;

    check(ntasi_ans_largest_free_run(extents, 4, first_usable, last_usable,
                                     &start, &end),
          "J813: a free run exists");
    gap_start = extents[2].end + 1u;
    gap_end = extents[3].start - 1u;
    check(start == gap_start, "J813: free run starts after partition 3");
    check(end == gap_end, "J813: free run ends before partition 4");
    /* ~226 GB, which is what diskpart reported as free. */
    check((end - start + 1u) / J813_BLOCKS_PER_GB >= 225ull &&
              (end - start + 1u) / J813_BLOCKS_PER_GB <= 227ull,
          "J813: free run is ~226 GB, matching diskpart");

    /* The block the write test would pick must belong to nobody. */
    check(!ntasi_ans_extent_intersects(extents, 4, start + 65536ull, 1),
          "J813: write-test target intersects no partition");
    /* ...and the partitions themselves must still read as occupied. */
    check(ntasi_ans_extent_intersects(extents, 4, extents[1].start, 1),
          "J813: partition 2 start reads as occupied");
    check(ntasi_ans_extent_intersects(extents, 4, extents[3].end, 1),
          "J813: partition 4 end reads as occupied");
}

static void test_largest_free_run_edge_cases(void)
{
    struct ntasi_ans_lba_extent extents[3];
    uint64_t start = 0, end = 0;

    /* Fully occupied: no run at all. */
    extents[0].start = 10;
    extents[0].end = 1000;
    check(!ntasi_ans_largest_free_run(extents, 1, 10, 1000, &start, &end),
          "fully occupied disk yields no free run");

    /* Unordered and overlapping extents must not confuse the sweep. */
    extents[0].start = 500;
    extents[0].end = 600;
    extents[1].start = 100;
    extents[1].end = 200;
    extents[2].start = 150; /* overlaps [1] */
    extents[2].end = 250;
    check(ntasi_ans_largest_free_run(extents, 3, 0, 2000, &start, &end),
          "unordered overlapping extents still yield a run");
    check(start == 601 && end == 2000,
          "unordered overlapping extents: tail is the largest run");

    /* The largest run is a middle gap, not the tail. */
    extents[0].start = 0;
    extents[0].end = 99;
    extents[1].start = 1000;
    extents[1].end = 1009;
    extents[2].start = 1010;
    extents[2].end = 1100;
    check(ntasi_ans_largest_free_run(extents, 3, 0, 1200, &start, &end),
          "middle-gap layout yields a run");
    check(start == 100 && end == 999,
          "middle gap is preferred over a smaller tail");

    /* No extents at all: refuse, rather than claim the disk is empty. */
    check(!ntasi_ans_largest_free_run(extents, 0, 0, 1000, &start, &end),
          "zero extents refuses instead of claiming the disk is free");
}

static void test_extent_intersects(void)
{
    struct ntasi_ans_lba_extent extents[1];

    extents[0].start = 100;
    extents[0].end = 199;
    check(!ntasi_ans_extent_intersects(extents, 1, 99, 1),
          "block just below an extent does not intersect");
    check(ntasi_ans_extent_intersects(extents, 1, 100, 1),
          "first block of an extent intersects");
    check(ntasi_ans_extent_intersects(extents, 1, 199, 1),
          "last block of an extent intersects (end is inclusive)");
    check(!ntasi_ans_extent_intersects(extents, 1, 200, 1),
          "block just above an extent does not intersect");
    /* A multi-block range that straddles the lower edge still intersects. */
    check(ntasi_ans_extent_intersects(extents, 1, 98, 4),
          "range straddling the lower edge intersects");
    /* Zero blocks is unanswerable and must refuse. */
    check(ntasi_ans_extent_intersects(extents, 1, 0, 0),
          "zero-length range refuses rather than reporting no overlap");
}

int main(void)
{
    test_sqe_layout();
    test_cqe_layout();
    test_tcb_layout();
    test_register_offsets_golden_table();
    test_register_math();
    test_doorbell_offsets();
    test_cmd_create_iocq();
    test_cmd_create_iosq();
    test_cmd_delete_q();
    test_cmd_flush();
    test_cmd_rw();
    test_tcb_fill();
    test_tcb_fill_no_data_command_has_no_direction();
    test_cqe_ready_and_code();
    test_cq_state_init();
    test_cq_advance();
    test_pmgr_rmw_values();
    test_pmgr_power_on_clears_stale_control();
    test_pmgr_power_on_contract();
    test_pmgr_reset_cycle_and_second_boot();
    test_pmgr_fail_closed_and_timeout();
    test_pmgr_sequence_order_is_pinned();
    test_pmgr_sequence_executes_in_table_order();
    test_pmgr_sequence_already_active_is_a_noop();
    test_pmgr_sequence_stale_control_still_corrected();
    test_pmgr_sequence_fails_closed_midway();
    test_pmgr_sequence_missing_resource_fails_closed();
    test_pmgr_layout_validation();
    test_pmgr_soc_layouts();
    test_pmgr_sequence_skips_absent_and_advisory();
    test_pmgr_domain_is_active_matches_linux();
    test_ans_hw_register_generations();
    test_largest_free_run_on_the_real_j813_layout();
    test_largest_free_run_edge_cases();
    test_extent_intersects();

    printf("apple-nvme: ANS2 SQE/CQE/TCB + linear-SQ + NVMMU contract passed\n");
    return 0;
}
