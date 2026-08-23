/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleNvmeBlockCore.h"
#include "../AppleNvmeControllerCore.h"
#include "../../AppleDart/AppleSartRuntimeCore.h"
#include "../../AppleRtkit/AppleAscCore.h"
#include "../../AppleRtkit/AppleRtkitRuntimeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ANS_MMIO_SIZE UINT32_C(0x2a000)
#define ANS_MMIO_WORDS (ANS_MMIO_SIZE / sizeof(uint32_t))
#define SART_MMIO_WORDS 64u
#define MESSAGE_CAPACITY 128u
#define DISK_BLOCK_SIZE 4096u
#define DISK_BLOCKS 16u
#define SHARED_BUFFER_COUNT 4u
#define SHARED_BUFFER_SIZE 4096u
#define INHERITED_SART_ENTRY_COUNT 8u
#define ADMIN_COMMAND_BYTES (16u * NTASI_ANS_SQE_SIZE)
#define IO_COMMAND_BYTES (NTASI_ANS_QUEUE_SLOTS * 128u)

#define ADMIN_COMMAND_DMA UINT64_C(0x100000)
#define ADMIN_COMPLETION_DMA UINT64_C(0x104000)
#define ADMIN_TCB_DMA UINT64_C(0x108000)
#define IO_COMMAND_DMA UINT64_C(0x10c000)
#define IO_COMPLETION_DMA UINT64_C(0x110000)
#define IO_TCB_DMA UINT64_C(0x114000)
#define BLOCK_DMA UINT64_C(0x200000)
#define SHARED_DMA_BASE UINT64_C(0x400000)
#define FIRMWARE_DMA UINT64_C(0x900000)

struct fixture {
    const char *name;
    const struct ntasi_ans_hw *ans_hw;
    const struct ntasi_asc_hw *asc_hw;
    const struct ntasi_sart_params *sart_params;

    uint32_t ans_mmio[ANS_MMIO_WORDS];
    uint32_t sart_mmio[SART_MMIO_WORDS];
    uint32_t cpu_control;
    uint64_t pending_payload;
    struct ntasi_asc_message incoming[MESSAGE_CAPACITY];
    size_t incoming_head;
    size_t incoming_count;

    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime rtkit;
    struct ntasi_sart_runtime sart;
    struct ntasi_ans_controller controller;
    struct ntasi_ans_block_device block;

    uint8_t admin_commands[ADMIN_COMMAND_BYTES];
    struct ntasi_ans_cqe admin_completions[NTASI_ANS_QUEUE_SLOTS];
    struct ntasi_ans_tcb admin_tcbs[NTASI_ANS_QUEUE_SLOTS];
    uint8_t io_commands[IO_COMMAND_BYTES];
    struct ntasi_ans_cqe io_completions[NTASI_ANS_QUEUE_SLOTS];
    struct ntasi_ans_tcb io_tcbs[NTASI_ANS_QUEUE_SLOTS];
    uint8_t block_dma[DISK_BLOCK_SIZE];
    uint8_t shared[SHARED_BUFFER_COUNT][SHARED_BUFFER_SIZE];
    uint8_t disk[DISK_BLOCKS][DISK_BLOCK_SIZE];

    unsigned int allocations;
    unsigned int releases;
    unsigned int flushes;
    unsigned int reads;
    unsigned int writes;
    unsigned int controller_services;
    unsigned int tcb_invalidations;
    unsigned int boots;
    unsigned int sleeps;
    int deferred_error;
};

static struct fixture g_fixture;

static void check(bool condition, const char *what)
{
    if (!condition) {
        printf("apple-ans-e2e: FAIL: %s\n", what);
        exit(1);
    }
}

static uint64_t typed(uint8_t type)
{
    return ntasi_rtkit_with_mgmt_type(0, type);
}

static uint64_t power(uint8_t type, enum ntasi_rtkit_power_state state)
{
    return typed(type) | (uint64_t)state;
}

static void enqueue(struct fixture *fixture, uint8_t endpoint,
                    uint64_t payload)
{
    check(fixture->incoming_count < MESSAGE_CAPACITY,
          "RTKit incoming queue capacity");
    fixture->incoming[fixture->incoming_count++] =
        (struct ntasi_asc_message){.payload = payload, .endpoint = endpoint};
}

static uint32_t asc_cpu_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    /* CPU_STATUS follows CPU_CONTROL: the request, then the answer. */
    if (offset == NTASI_ASC_CPU_STATUS)
        return (fixture->cpu_control & NTASI_ASC_CPU_CONTROL_START) != 0
                   ? NTASI_ASC_CPU_STATUS_RUNNING
                   : NTASI_ASC_CPU_STATUS_STOPPED;
    check(offset == NTASI_ASC_CPU_CONTROL, "ASC CPU read offset");
    return fixture->cpu_control;
}

static void asc_cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "ASC CPU write offset");
    fixture->cpu_control = value;
}

static uint32_t asc_mailbox_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    if (offset == fixture->asc_hw->a2i_control)
        return 0;
    if (offset == fixture->asc_hw->i2a_control)
        return fixture->incoming_head == fixture->incoming_count
                   ? NTASI_ASC_MBOX_CONTROL_EMPTY
                   : 0;
    check(false, "ASC mailbox control offset matches selected generation");
    return 0;
}

static uint64_t asc_mailbox_read64(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;
    struct ntasi_asc_message *message;

    check(fixture->incoming_head < fixture->incoming_count,
          "ASC receive has queued message");
    message = &fixture->incoming[fixture->incoming_head];
    if (offset == fixture->asc_hw->i2a_recv0)
        return message->payload;
    check(offset == fixture->asc_hw->i2a_recv1,
          "ASC receive endpoint offset matches selected generation");
    fixture->incoming_head++;
    return message->endpoint;
}

static void queue_boot_messages(struct fixture *fixture)
{
    uint32_t endpoints = UINT32_C(1) << NTASI_RTKIT_EP_MGMT |
                         UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_SYSLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_DEBUG |
                         UINT32_C(1) << NTASI_RTKIT_EP_IOREPORT |
                         UINT32_C(1) << NTASI_RTKIT_EP_OSLOG |
                         UINT32_C(1) << 0x0a;

    enqueue(fixture, NTASI_RTKIT_EP_MGMT,
            typed(NTASI_RTKIT_MGMT_EPMAP) | endpoints |
                NTASI_RTKIT_EPMAP_DONE);
}

static void queue_system_buffers(struct fixture *fixture)
{
    uint64_t page_request = typed(1) | (UINT64_C(1) << 44);

    enqueue(fixture, NTASI_RTKIT_EP_CRASHLOG, page_request);
    enqueue(fixture, NTASI_RTKIT_EP_SYSLOG, page_request);
    enqueue(fixture, NTASI_RTKIT_EP_IOREPORT, page_request);
    enqueue(fixture, NTASI_RTKIT_EP_OSLOG,
            (UINT64_C(1) << 56) | ((uint64_t)SHARED_BUFFER_SIZE << 36));
    enqueue(fixture, NTASI_RTKIT_EP_MGMT,
            power(7, NTASI_RTKIT_POWER_ON));
}

static void process_outgoing(struct fixture *fixture, uint8_t endpoint,
                             uint64_t payload)
{
    uint8_t type = ntasi_rtkit_mgmt_type(payload);
    enum ntasi_rtkit_power_state state =
        (enum ntasi_rtkit_power_state)(payload & UINT64_C(0xffff));

    if (endpoint != NTASI_RTKIT_EP_MGMT)
        return;
    if (type == 6 && state == NTASI_RTKIT_POWER_INIT) {
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                typed(NTASI_RTKIT_MGMT_HELLO) |
                    NTASI_RTKIT_MIN_VERSION |
                    (uint64_t)NTASI_RTKIT_MAX_VERSION << 16);
        fixture->boots++;
    } else if (type == NTASI_RTKIT_MGMT_HELLO_ACK) {
        queue_boot_messages(fixture);
    } else if (type == NTASI_RTKIT_MGMT_EPMAP) {
        queue_system_buffers(fixture);
    } else if (type == 0x0b && state == NTASI_RTKIT_POWER_ON) {
        /* SET_AP_PWR_STATE ACK -- Linux waits for it, rtkit.c:838. */
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                power(0x0b, NTASI_RTKIT_POWER_ON));
    } else if (type == 0x0b && state == NTASI_RTKIT_POWER_QUIESCED) {
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                power(0x0b, NTASI_RTKIT_POWER_QUIESCED));
    } else if (type == 6 && state == NTASI_RTKIT_POWER_SLEEP) {
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                power(7, NTASI_RTKIT_POWER_SLEEP));
        fixture->sleeps++;
    }
}

static void asc_mailbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    struct fixture *fixture = opaque;

    if (offset == fixture->asc_hw->a2i_send0) {
        fixture->pending_payload = value;
        return;
    }
    check(offset == fixture->asc_hw->a2i_send1,
          "ASC send endpoint offset matches selected generation");
    check(value < NTASI_RTKIT_EP_LIMIT, "ASC outgoing endpoint fits byte");
    process_outgoing(fixture, (uint8_t)value, fixture->pending_payload);
}

static void no_op_barrier(void *opaque)
{
    (void)opaque;
}

static void no_op_service(void *opaque)
{
    (void)opaque;
}

static const struct ntasi_asc_ops g_asc_ops = {
    .cpu_read32 = asc_cpu_read32,
    .cpu_write32 = asc_cpu_write32,
    .mailbox_read32 = asc_mailbox_read32,
    .mailbox_read64 = asc_mailbox_read64,
    .mailbox_write64 = asc_mailbox_write64,
    .dma_read_barrier = no_op_barrier,
    .dma_write_barrier = no_op_barrier,
    .service = no_op_service,
};

static uint32_t sart_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    check((offset & 3u) == 0 && offset / 4u < SART_MMIO_WORDS,
          "SART read is aligned and in range");
    return fixture->sart_mmio[offset / 4u];
}

static void sart_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = opaque;

    check((offset & 3u) == 0 && offset / 4u < SART_MMIO_WORDS,
          "SART write is aligned and in range");
    fixture->sart_mmio[offset / 4u] = value;
}

static const struct ntasi_sart_runtime_ops g_sart_ops = {
    .read32 = sart_read32,
    .write32 = sart_write32,
    .write_barrier = no_op_barrier,
};

static unsigned int shared_index(uint8_t endpoint)
{
    if (endpoint == NTASI_RTKIT_EP_CRASHLOG)
        return 0;
    if (endpoint == NTASI_RTKIT_EP_SYSLOG)
        return 1;
    if (endpoint == NTASI_RTKIT_EP_IOREPORT)
        return 2;
    check(endpoint == NTASI_RTKIT_EP_OSLOG,
          "RTKit allocation belongs to a supported system endpoint");
    return 3;
}

static int rtkit_allocate(void *opaque, uint8_t endpoint, size_t size,
                          struct ntasi_rtkit_shared_buffer *buffer)
{
    struct fixture *fixture = opaque;
    unsigned int index = shared_index(endpoint);
    uint64_t address = SHARED_DMA_BASE +
                       (uint64_t)index * SHARED_BUFFER_SIZE;
    int status;

    check(size == SHARED_BUFFER_SIZE, "RTKit requests one shared page");
    status = ntasi_sart_runtime_add(&fixture->sart, address, size, NULL);
    if (status != NTASI_SART_RUNTIME_OK)
        return status;
    memset(fixture->shared[index], 0, sizeof(fixture->shared[index]));
    *buffer = (struct ntasi_rtkit_shared_buffer){
        .cpu_address = fixture->shared[index],
        .device_address = address,
        .size = sizeof(fixture->shared[index]),
    };
    fixture->allocations++;
    return 0;
}

static void rtkit_release(void *opaque, uint8_t endpoint,
                          struct ntasi_rtkit_shared_buffer *buffer)
{
    struct fixture *fixture = opaque;
    int status;

    (void)endpoint;
    status = ntasi_sart_runtime_remove(&fixture->sart,
                                       buffer->device_address, buffer->size);
    if (status != NTASI_SART_RUNTIME_OK)
        fixture->deferred_error = status;
    fixture->releases++;
}

static void rtkit_crashed(void *opaque,
                          const struct ntasi_rtkit_shared_buffer *buffer)
{
    struct fixture *fixture = opaque;

    (void)buffer;
    fixture->deferred_error = NTASI_RTKIT_RUNTIME_ERR_CRASHED;
}

static const struct ntasi_rtkit_runtime_ops g_rtkit_ops = {
    .allocate_shared = rtkit_allocate,
    .release_shared = rtkit_release,
    .crashed = rtkit_crashed,
};

static uint8_t *dma_buffer(struct fixture *fixture, uint64_t address,
                           size_t size)
{
    if (address == BLOCK_DMA && size <= sizeof(fixture->block_dma))
        return fixture->block_dma;
    return NULL;
}

static void write_le64(uint8_t *bytes, uint64_t value)
{
    unsigned int index;

    for (index = 0; index < 8; ++index)
        bytes[index] = (uint8_t)(value >> (index * 8u));
}

static uint16_t execute_fake_command(struct fixture *fixture,
                                     const struct ntasi_ans_sqe *command,
                                     bool admin)
{
    uint64_t lba;
    uint32_t blocks;
    size_t bytes;
    uint8_t *buffer;

    if (admin) {
        if (command->opcode == NTASI_ANS_ADMIN_CMD_CREATE_CQ ||
            command->opcode == NTASI_ANS_ADMIN_CMD_CREATE_SQ ||
            command->opcode == NTASI_ANS_ADMIN_CMD_DELETE_CQ ||
            command->opcode == NTASI_ANS_ADMIN_CMD_DELETE_SQ)
            return 0;
        if (command->opcode != NTASI_ANS_ADMIN_CMD_IDENTIFY ||
            command->nsid != 1 ||
            command->cdw10 != NTASI_ANS_IDENTIFY_CNS_NAMESPACE)
            return 1;
        buffer = dma_buffer(fixture, command->prp1,
                            NTASI_ANS_IDENTIFY_DATA_SIZE);
        if (buffer == NULL)
            return 2;
        memset(buffer, 0, NTASI_ANS_IDENTIFY_DATA_SIZE);
        write_le64(buffer, DISK_BLOCKS);
        buffer[0x1a] = 0;
        buffer[0x82] = 12;
        return 0;
    }

    if (command->opcode == NTASI_ANS_CMD_FLUSH) {
        fixture->flushes++;
        return 0;
    }
    if (command->opcode != NTASI_ANS_CMD_READ &&
        command->opcode != NTASI_ANS_CMD_WRITE)
        return 1;
    lba = command->cdw10 | (uint64_t)command->cdw11 << 32;
    blocks = (command->cdw12 & UINT32_C(0xffff)) + 1u;
    if (blocks > DISK_BLOCKS || lba >= DISK_BLOCKS ||
        blocks > DISK_BLOCKS - lba)
        return 2;
    bytes = (size_t)blocks * DISK_BLOCK_SIZE;
    buffer = dma_buffer(fixture, command->prp1, bytes);
    if (buffer == NULL)
        return 3;
    if (command->opcode == NTASI_ANS_CMD_READ) {
        memcpy(buffer, fixture->disk[lba], bytes);
        fixture->reads++;
    } else {
        memcpy(fixture->disk[lba], buffer, bytes);
        fixture->writes++;
    }
    return 0;
}

static void complete_queue(struct fixture *fixture,
                           struct ntasi_ans_controller_queue *queue,
                           uint32_t slot)
{
    const struct ntasi_ans_sqe *command = (const struct ntasi_ans_sqe *)(
        (const uint8_t *)queue->memory.commands +
        (size_t)slot * queue->command_stride);
    struct ntasi_ans_cqe *completion =
        &queue->memory.completions[queue->completion.head];
    uint16_t code = execute_fake_command(fixture, command, queue->admin);

    *completion = (struct ntasi_ans_cqe){
        .tag = command->tag,
        .status = (uint16_t)((uint16_t)(code << 1) |
                            queue->completion.phase),
    };
}

static uint32_t ans_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    check((offset & 3u) == 0 && offset < ANS_MMIO_SIZE,
          "ANS read is aligned and in range");
    if (offset == NTASI_ANS_REG_NVMMU_TCB_STAT)
        return 0;
    return fixture->ans_mmio[offset / 4u];
}

static void ans_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = opaque;

    check((offset & 3u) == 0 && offset < ANS_MMIO_SIZE,
          "ANS write is aligned and in range");
    fixture->ans_mmio[offset / 4u] = value;
    if (offset == NTASI_ANS_REG_CC) {
        uint32_t *csts = &fixture->ans_mmio[NTASI_ANS_REG_CSTS / 4u];

        if ((value & NTASI_ANS_CC_EN) != 0)
            *csts |= NTASI_ANS_CSTS_RDY;
        else
            *csts &= ~NTASI_ANS_CSTS_RDY;
        if ((value & NTASI_ANS_CC_SHN_MASK) ==
            (NTASI_ANS_CC_SHN_NORMAL << NTASI_ANS_CC_SHN_SHIFT)) {
            *csts &= ~NTASI_ANS_CSTS_SHST_MASK;
            *csts |= NTASI_ANS_CSTS_SHST_DONE <<
                     NTASI_ANS_CSTS_SHST_SHIFT;
        }
    } else if (offset == NTASI_ANS_REG_NVMMU_TCB_INVAL) {
        fixture->tcb_invalidations++;
    } else if (offset == NTASI_ANS_REG_DB_LINEAR_ASQ) {
        complete_queue(fixture, &fixture->controller.admin, value);
    } else if (offset == NTASI_ANS_REG_DB_LINEAR_IOSQ) {
        complete_queue(fixture, &fixture->controller.io, value);
    } else if (offset == NTASI_ANS_REG_DB_ASQ) {
        uint32_t slot = value == 0 ? fixture->controller.admin.depth - 1u
                                   : value - 1u;
        complete_queue(fixture, &fixture->controller.admin, slot);
    } else if (offset == NTASI_ANS_REG_DB_IOSQ) {
        uint32_t slot = value == 0 ? fixture->controller.io.depth - 1u
                                   : value - 1u;
        complete_queue(fixture, &fixture->controller.io, slot);
    }
}

static void ans_service(void *opaque)
{
    struct fixture *fixture = opaque;
    int status;

    fixture->controller_services++;
    status = ntasi_rtkit_runtime_service(&fixture->rtkit, NULL);
    if (status < 0)
        fixture->deferred_error = status;
}

static const struct ntasi_ans_controller_ops g_ans_ops = {
    .read32 = ans_read32,
    .write32 = ans_write32,
    .dma_read_barrier = no_op_barrier,
    .dma_write_barrier = no_op_barrier,
    .service = ans_service,
};

static int block_execute(void *opaque, bool admin,
                         const struct ntasi_ans_sqe *command,
                         enum ntasi_ans_dma_direction direction,
                         uint64_t *result)
{
    struct fixture *fixture = opaque;
    struct ntasi_ans_controller_queue *queue =
        admin ? &fixture->controller.admin : &fixture->controller.io;

    return ntasi_ans_controller_execute(&fixture->controller, queue, command,
                                        direction, result);
}

static void seed_firmware_sart_entries(struct fixture *fixture)
{
    unsigned int entry;

    for (entry = 0; entry < INHERITED_SART_ENTRY_COUNT; ++entry) {
        struct ntasi_sart_entry_regs regs;

        check(ntasi_sart_entry_encode(
                  fixture->sart_params, entry,
                  fixture->sart_params->flags_allow,
                  FIRMWARE_DMA + (uint64_t)entry * UINT64_C(0x4000),
                  UINT64_C(0x4000), &regs) == NTASI_SART_OK,
              "firmware SART entry encodes");
        fixture->sart_mmio[regs.config.offset / 4u] = regs.config.value;
        fixture->sart_mmio[regs.paddr.offset / 4u] = regs.paddr.value;
        if (regs.num_writes == 3)
            fixture->sart_mmio[regs.size.offset / 4u] = regs.size.value;
    }
}

static void reset_protocol(struct fixture *fixture)
{
    fixture->incoming_head = 0;
    fixture->incoming_count = 0;
    fixture->pending_payload = 0;
    fixture->deferred_error = 0;
    memset(fixture->ans_mmio, 0, sizeof(fixture->ans_mmio));
    fixture->ans_mmio[NTASI_ANS_REG_BOOT_STATUS / 4u] =
        NTASI_ANS_BOOT_STATUS_OK;
}

static void start_stack(struct fixture *fixture)
{
    struct ntasi_ans_queue_memory admin = {
        .commands = fixture->admin_commands,
        .completions = fixture->admin_completions,
        .tcbs = fixture->admin_tcbs,
        .commands_dma = ADMIN_COMMAND_DMA,
        .completions_dma = ADMIN_COMPLETION_DMA,
        .tcbs_dma = ADMIN_TCB_DMA,
    };
    struct ntasi_ans_queue_memory io = {
        .commands = fixture->io_commands,
        .completions = fixture->io_completions,
        .tcbs = fixture->io_tcbs,
        .commands_dma = IO_COMMAND_DMA,
        .completions_dma = IO_COMPLETION_DMA,
        .tcbs_dma = IO_TCB_DMA,
    };

    reset_protocol(fixture);
    check(ntasi_sart_runtime_init(&fixture->sart, fixture->sart_params,
                                  &g_sart_ops, fixture) == 0,
          "SART runtime initializes");
    check(fixture->sart.protected_entries == UINT16_C(0x00ff),
          "all eight inherited Mu/iBoot SART mappings are protected");
    check(ntasi_asc_init_variant(&fixture->asc, &g_asc_ops, fixture->asc_hw,
                                 fixture, 32) == 0,
          "ASC transport initializes for selected mailbox generation");
    check(ntasi_rtkit_runtime_init(&fixture->rtkit, &fixture->asc,
                                   &g_rtkit_ops, fixture, 64) == 0,
          "RTKit runtime initializes");
    check(ntasi_rtkit_runtime_boot(&fixture->rtkit) == 0,
          "RTKit handshake and shared buffers complete");
    check(fixture->rtkit.ap_power_acked &&
              fixture->rtkit.ap_power == NTASI_RTKIT_POWER_ON,
          "the AP power-state ACK is observed, as Linux apple_rtkit_boot does");
    check(fixture->allocations == fixture->boots * SHARED_BUFFER_COUNT,
          "every boot maps all RTKit system buffers");
    check(ntasi_ans_controller_start_variant(
              &fixture->controller, &g_ans_ops, fixture->ans_hw, fixture,
              fixture->ans_hw->max_queue_depth, 64, &admin, &io) == 0,
          "ANS controller and I/O queues start");
    check(ntasi_ans_block_device_init(&fixture->block, block_execute, fixture,
                                      fixture->block_dma, BLOCK_DMA,
                                      sizeof(fixture->block_dma)) == 0,
          "firmware block device initializes");
    check(ntasi_ans_block_identify(&fixture->block, 1) == 0,
          "namespace Identify completes through emulated ANS");
    check(fixture->block.media.block_count == DISK_BLOCKS &&
              fixture->block.media.block_size == DISK_BLOCK_SIZE,
          "Identify publishes the emulated SSD geometry");
    check(fixture->deferred_error == 0,
          "controller polling observes no RTKit protocol failure");
}

static void stop_stack(struct fixture *fixture)
{
    check(ntasi_ans_controller_stop(&fixture->controller) == 0,
          "ANS deletes queues, shuts down, and disables");
    check(ntasi_rtkit_runtime_sleep(&fixture->rtkit) == 0,
          "RTKit quiesces AP and sleeps IOP");
    ntasi_rtkit_runtime_release_buffers(&fixture->rtkit);
    check(fixture->deferred_error == 0,
          "every RTKit buffer is removed from SART");
    ntasi_sart_runtime_clear_owned(&fixture->sart);
    check(fixture->sart.used_entries == 0,
          "shutdown leaves no driver-owned SART entries");
    check(fixture->sart_mmio[NTASI_SART_CONFIG_OFFSET(0) / 4u] != 0 &&
              fixture->sart_mmio[
                  NTASI_SART_CONFIG_OFFSET(INHERITED_SART_ENTRY_COUNT - 1u) /
                  4u] != 0,
          "shutdown preserves all inherited SART entries");
    check(!ntasi_asc_cpu_running(&fixture->asc),
          "shutdown stops the ANS coprocessor");
}

static void exercise_profile(const char *name,
                             const struct ntasi_ans_hw *ans_hw,
                             const struct ntasi_asc_hw *asc_hw,
                             const struct ntasi_sart_params *sart_params)
{
    struct fixture *fixture = &g_fixture;
    uint8_t written[2u * DISK_BLOCK_SIZE];
    uint8_t readback[2u * DISK_BLOCK_SIZE];
    size_t index;

    memset(fixture, 0, sizeof(*fixture));
    fixture->name = name;
    fixture->ans_hw = ans_hw;
    fixture->asc_hw = asc_hw;
    fixture->sart_params = sart_params;
    seed_firmware_sart_entries(fixture);
    for (index = 0; index < sizeof(written); ++index)
        written[index] = (uint8_t)(index ^ (index >> 8));

    start_stack(fixture);
    check(ntasi_ans_block_write(&fixture->block, 3, 2, written,
                                sizeof(written)) == 0,
          "two-block write reaches emulated SSD");
    memset(readback, 0, sizeof(readback));
    check(ntasi_ans_block_read(&fixture->block, 3, 2, readback,
                               sizeof(readback)) == 0,
          "two-block read returns from emulated SSD");
    check(memcmp(written, readback, sizeof(written)) == 0,
          "read data matches write data");
    check(ntasi_ans_block_flush(&fixture->block) == 0,
          "flush reaches emulated SSD");
    stop_stack(fixture);
    check(fixture->releases == SHARED_BUFFER_COUNT,
          "first shutdown releases all RTKit buffers");

    start_stack(fixture);
    memset(readback, 0, sizeof(readback));
    check(ntasi_ans_block_read(&fixture->block, 3, 2, readback,
                               sizeof(readback)) == 0,
          "read succeeds after complete controller restart");
    check(memcmp(written, readback, sizeof(written)) == 0,
          "emulated SSD data persists across power cycle");
    stop_stack(fixture);

    check(fixture->boots == 2 && fixture->sleeps == 2,
          "RTKit performs two full boot/sleep lifecycles");
    check(fixture->allocations == 2u * SHARED_BUFFER_COUNT &&
              fixture->releases == 2u * SHARED_BUFFER_COUNT,
          "SART-backed RTKit buffers balance across restarts");
    check(fixture->writes == 2 && fixture->reads == 4 &&
              fixture->flushes == 1,
          "expected block operations reached ANS backend");
    if (ans_hw->submission_mode == NTASI_ANS_SUBMISSION_LINEAR_NVMMU)
        check(fixture->tcb_invalidations != 0,
              "linear ANS profile exercises NVMMU TCB invalidation");
    else
        check(fixture->tcb_invalidations == 0,
              "T8015 profile never touches NVMMU registers");
    printf("apple-ans-e2e: %s boot/read/write/flush/restart passed\n", name);
}

/*
 * SARTv3 -- the generation this J414s/T6020 ("SARTv3" in the NTAS2003 device
 * description, ADT sart-version = 3, Asahi apple,t6020-sart -> apple,t6000-sart
 * -> sart_ops_v3) actually has -- pinned register by register against
 * drivers/soc/apple/sart.c.
 *
 * Zero armed entries at a stage-12 failure is a CONSEQUENCE, not the cause:
 * apple-nvme only ever adds SART regions from apple_nvme_sart_dma_setup(),
 * which RTKit calls from its shmem_setup op (apple.c:254-278), so a handshake
 * that dies at HELLO can never have armed one. That makes it all the more
 * important that the programming itself is provably right, because nothing
 * downstream will exercise it until the handshake works.
 *
 * The reference (sart.c:152-178, sart3_get_entry/sart3_set_entry/sart_ops_v3):
 *   APPLE_SART3_CONFIG(idx) = 0x00 + 4*idx   <- the RAW flags byte, no packing
 *   APPLE_SART3_PADDR(idx)  = 0x40 + 4*idx   <- paddr >> 12
 *   APPLE_SART3_SIZE(idx)   = 0x80 + 4*idx   <- size  >> 12
 *   flags_allow = 0xff, size_shift = paddr_shift = 12, size_max = GENMASK(29,0)
 * and the write order writel(paddr), writel(size), writel(flags).
 */
static void test_sartv3_matches_the_linux_register_contract(void)
{
    struct ntasi_sart_entry_regs regs;
    uint8_t flags = 0;
    uint64_t paddr = 0;
    uint64_t size = 0;
    struct ntasi_sart_entry_values values;
    unsigned int index;

    for (index = 0; index < NTASI_SART_MAX_ENTRIES; ++index) {
        check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, index, 0xff,
                                      UINT64_C(0x103d0169000),
                                      UINT64_C(0x4000),
                                      &regs) == NTASI_SART_OK,
              "SARTv3 encodes a 16 KiB grant at a 41-bit physical address");
        /* sart.c:53-60: CONFIG 0x00+4i, PADDR 0x40+4i, SIZE 0x80+4i. */
        check(regs.config.offset == 0x00u + 4u * index, "v3 CONFIG offset");
        check(regs.paddr.offset == 0x40u + 4u * index, "v3 PADDR offset");
        check(regs.size.offset == 0x80u + 4u * index, "v3 SIZE offset");
        check(regs.num_writes == 3, "v3 programs three registers");
        /* sart.c:163-169: raw flags byte, paddr>>12, size>>12. */
        check(regs.config.value == 0xffu,
              "v3 CONFIG carries the raw APPLE_SART3_FLAGS_ALLOW byte, not a "
              "packed field (contrast sart2_set_entry's FIELD_PREP)");
        check(regs.paddr.value == (uint32_t)(UINT64_C(0x103d0169000) >> 12),
              "v3 PADDR is paddr >> APPLE_SART3_PADDR_SHIFT");
        check(regs.size.value == (uint32_t)(UINT64_C(0x4000) >> 12),
              "v3 SIZE is size >> APPLE_SART3_SIZE_SHIFT");
    }

    /* sart.c:152-161: the decode is the exact inverse, including flags. */
    values.config = 0xff;
    values.paddr = (uint32_t)(UINT64_C(0x103d0169000) >> 12);
    values.size = 4;
    check(ntasi_sart_entry_decode(&ntasi_sart_params_v3, &values, &flags,
                                  &paddr, &size) == NTASI_SART_OK,
          "v3 decodes hardware read-back");
    check(flags == 0xff && paddr == UINT64_C(0x103d0169000) &&
              size == UINT64_C(0x4000),
          "v3 decode inverts v3 encode exactly");

    /*
     * A zero CONFIG is what apple_sart_probe() tests to decide an entry is
     * unused (sart.c:204-205, `if (!flags) continue;`). Our runtime uses the
     * same rule for protected_entries, so the two must agree that flags == 0
     * is the only "not armed" encoding.
     */
    values.config = 0;
    check(ntasi_sart_entry_decode(&ntasi_sart_params_v3, &values, &flags,
                                  &paddr, &size) == NTASI_SART_OK && flags == 0,
          "a cleared v3 CONFIG decodes as flags == 0, matching "
          "apple_sart_probe's unused-entry test");

    /* Grants must be page-granular; sart_set_entry rejects the rest. */
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, 0, 0xff,
                                  UINT64_C(0x1000), UINT64_C(0x800),
                                  &regs) == NTASI_SART_ERR_ALIGN,
          "a sub-page size is refused, as sart_set_entry does (sart.c:251-254)");
    /*
     * APPLE_SART3_FLAGS_ALLOW is 0xff (sart.c:62), i.e. the whole byte, so no
     * 8-bit value can be out of range on v3 -- which is itself the property
     * worth pinning, because SARTv0's is 0xf (sart.c:38) and getting the two
     * mixed up is how an entry ends up armed with flags hardware rejects.
     */
    check(ntasi_sart_params_v3.flags_allow == 0xffu,
          "v3 accepts the full flags byte, per APPLE_SART3_FLAGS_ALLOW");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xff, 0,
                                  UINT64_C(0x1000),
                                  &regs) == NTASI_SART_ERR_FLAGS,
          "the same flags byte is refused on v0, whose FLAGS_ALLOW is 0xf");
    puts("apple-ans-e2e: SARTv3 register contract matches Linux sart.c");
}

int main(void)
{
    test_sartv3_matches_the_linux_register_contract();
    exercise_profile("T8015 + ASC legacy + SARTv0", &ntasi_ans_hw_t8015,
                     &ntasi_asc_hw_t8015, &ntasi_sart_params_v0);
    exercise_profile("T8103+ + ASC v4 + SARTv2", &ntasi_ans_hw_t8103,
                     &ntasi_asc_hw_v4, &ntasi_sart_params_v2);
    exercise_profile("T6000+ + ASC v4 + SARTv3", &ntasi_ans_hw_t8103,
                     &ntasi_asc_hw_v4, &ntasi_sart_params_v3);
    puts("apple-ans-e2e: all supported ANS/SART generations passed");
    return 0;
}
