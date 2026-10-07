/* SPDX-License-Identifier: MIT
 * M5 diagnostic profile: normal resident SPTM queue/DMA ABI; no raw SART
 * writes, private firmware mapping, or replacement of a live pinned queue.
 */
struct m5_sptm_op { uint32_t op, flags; uint64_t arg[6], ret; };
struct m5_sptm_batch { uint32_t count, flags; int32_t status; uint32_t done;
                       struct m5_sptm_op ops[6]; };
C_ASSERT(sizeof(struct m5_sptm_op) == 64);
C_ASSERT(FIELD_OFFSET(struct m5_sptm_batch, ops) == 16);

static int M5Exec(PAPPLE_NVME_ADAPTER a, ULONG db, ULONG count)
{
    struct m5_sptm_batch *b = a->M5Batch;
    if (!b || !a->M5SptmBase || count == 0 || count > 6)
        return -1;
    b->count = count; b->flags = 0; b->status = -1; b->done = 0;
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(a->M5SptmBase + db), a->M5BatchIpa);
    KeMemoryBarrier();
    return b->status == 0 && b->done == count ? 0 : -1;
}
static void M5ClearBatch(PAPPLE_NVME_ADAPTER a)
{ RtlZeroMemory(a->M5Batch, sizeof(struct m5_sptm_batch)); }

static BOOLEAN M5PreparePool(PAPPLE_NVME_ADAPTER a)
{
    a->M5PoolIpa = a->Pool.PhysicalBase;
    a->M5Batch = a->Pool.Base;
    a->M5BatchIpa = a->M5PoolIpa;
    a->M5AllocatedBytes = 0x4000u;
    M5ClearBatch(a);
    struct m5_sptm_batch *b = a->M5Batch;
    b->ops[0].op = 9;
    if (M5Exec(a, 0x1010, 1) || !(b->ops[0].ret & 2u)) return FALSE;
    M5ClearBatch(a);
    b->ops[0].op = 8;
    b->ops[0].arg[0] = a->M5PoolIpa;
    b->ops[0].arg[1] = 0x4000u;
    if (M5Exec(a, 0x1010, 1) != 0 || b->ops[0].ret == 0) return FALSE;
    a->Pool.PhysicalBase = b->ops[0].ret;
    return TRUE;
}
static uint64_t M5ResolveDma(PAPPLE_NVME_ADAPTER a, uint64_t ipa, uint64_t size)
{
    M5ClearBatch(a);
    struct m5_sptm_batch *b = a->M5Batch;
    b->ops[0].op = 8; b->ops[0].arg[0] = ipa; b->ops[0].arg[1] = size;
    return M5Exec(a, 0x1010, 1) == 0 ? b->ops[0].ret : 0;
}

static BOOLEAN M5ResolveSegments(PAPPLE_NVME_ADAPTER a, ULONG count)
{
    /* Resolve each exact owned SG extent, using the resident ABI's existing
     * six-operation batch. This removes per-segment VM exits without assuming
     * a shared IPA/native offset or widening DMA access. */
    for (ULONG base = 0; base < count; base += 6u) {
        ULONG n = count - base;
        if (n > 6u) n = 6u;
        M5ClearBatch(a);
        struct m5_sptm_batch *b = a->M5Batch;
        for (ULONG i = 0; i < n; i++) {
            b->ops[i].op = 8;
            b->ops[i].arg[0] = a->DmaSegments[base + i].address;
            b->ops[i].arg[1] = a->DmaSegments[base + i].length;
        }
        if (M5Exec(a, 0x1010, n)) return FALSE;
        for (ULONG i = 0; i < n; i++) {
            if (!b->ops[i].ret) return FALSE;
            a->DmaSegments[base + i].address = b->ops[i].ret;
        }
    }
    return TRUE;
}

static struct apple_nvme_m5_dma_buffer *M5FindBuffer(PAPPLE_NVME_ADAPTER a,
                                                  ULONGLONG dma, SIZE_T size)
{
    if (!size) return NULL;
    for (ULONG i = 0; i < a->M5AllocationCount; i++) {
        struct apple_nvme_m5_dma_buffer *b = &a->M5Allocations[i];
        if (dma >= b->dma && size <= b->size && dma - b->dma <= b->size - size)
            return b;
    }
    return NULL;
}

static PVOID M5PoolAllocate(PAPPLE_NVME_ADAPTER a, SIZE_T size, ULONG alignment,
                           PULONGLONG dma)
{
    PHYSICAL_ADDRESS low = {0}, high, boundary = {0}, physical = {0};
    PVOID allocation = NULL;
    ULONG status;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !size ||
        size > APPLE_NVME_DMA_POOL_SIZE || !alignment ||
        (alignment & (alignment - 1u)) || alignment > APPLE_NVME_DMA_POOL_SIZE ||
        a->M5AllocationCount >= RTL_NUMBER_OF(a->M5Allocations)) return NULL;
    if (alignment < 0x4000u) alignment = 0x4000u;
    size = (size + 0x3fffu) & ~(SIZE_T)0x3fffu;
    SIZE_T bytes = size + alignment;
    if (bytes > APPLE_NVME_DMA_POOL_SIZE ||
        a->M5AllocatedBytes > APPLE_NVME_DMA_POOL_SIZE - bytes) return NULL;
    high.QuadPart = -1;
    status = StorPortAllocateDmaMemory(a, bytes, low, high, boundary,
                                      MmCached, MM_ANY_NODE_OK, &allocation, &physical);
    ANS_RECORD(11, status);
    if (status != STOR_STATUS_SUCCESS || !allocation) return NULL;
    struct apple_nvme_m5_dma_buffer *b = &a->M5Allocations[a->M5AllocationCount++];
    b->allocation = allocation; b->allocation_ipa = physical.QuadPart;
    b->allocation_size = (ULONG)bytes;
    a->M5AllocatedBytes += (ULONG)bytes;
    ULONGLONG native = M5ResolveDma(a, physical.QuadPart, bytes);
    ULONGLONG adjustment = (0u - (ULONGLONG)physical.QuadPart) & (alignment - 1u);
    if (!native || ((native + adjustment) & (alignment - 1u))) {
        return NULL;
    }
    b->cpu = (PUCHAR)allocation + adjustment;
    b->ipa = physical.QuadPart + adjustment; b->dma = native + adjustment;
    b->size = (ULONG)size;
    RtlZeroMemory(b->cpu, size);
    *dma = b->dma;
    return b->cpu;
}

static void M5DiscardUnpublishedBuffers(PAPPLE_NVME_ADAPTER a)
{
    if (a->M5Pinned || a->M5BuffersPublished) return;
    while (a->M5AllocationCount) {
        struct apple_nvme_m5_dma_buffer *b = &a->M5Allocations[a->M5AllocationCount - 1u];
        PHYSICAL_ADDRESS physical;
        physical.QuadPart = b->allocation_ipa;
        if (StorPortFreeDmaMemory(a, b->allocation, b->allocation_size,
                                 MmCached, physical) != STOR_STATUS_SUCCESS) {
            a->Fatal = TRUE;
            return; /* Keep the failed allocation tracked; never reuse it. */
        }
        a->M5AllocatedBytes -= b->allocation_size;
        RtlZeroMemory(b, sizeof(*b));
        a->M5AllocationCount--;
    }
}
static int M5Queues(void *opaque, const struct ntasi_ans_queue_memory *admin,
                    const struct ntasi_ans_queue_memory *io,
                    uint32_t adminDepth, uint32_t ioDepth)
{
    PAPPLE_NVME_ADAPTER a = opaque;
    struct m5_sptm_batch *b = a->M5Batch;
    /* SPTM pins these addresses for the machine boot. Do not replace them
     * on a restart; a clean reboot or an explicit queue handoff is required. */
    if (a->M5Pinned || adminDepth != 2 || ioDepth != 64) return -1;
    M5ClearBatch(a);
    b->ops[0].op = 3; b->ops[0].arg[0] = 253; b->ops[0].arg[1] = 2;
    b->ops[1].op = 0;
    b->ops[2].op = 4; b->ops[2].flags = 1;
    b->ops[2].arg[0] = admin->commands_dma; b->ops[2].arg[1] = adminDepth - 1;
    b->ops[2].arg[2] = admin->completions_dma; b->ops[2].arg[3] = adminDepth - 1;
    b->ops[3].op = 5; b->ops[3].arg[0] = b->ops[3].arg[1] = ioDepth - 1;
    b->ops[4].op = 7; b->ops[4].flags = 1; b->ops[4].arg[0] = io->completions_dma;
    b->ops[5].op = 6; b->ops[5].flags = 1; b->ops[5].arg[0] = io->commands_dma;
    int result = M5Exec(a, 0x1010, 6);
    if (b->done >= 3) a->M5Pinned = TRUE;
    return result;
}

static BOOLEAN M5GrantQueueBuffers(PAPPLE_NVME_ADAPTER a)
{
    /* Linux apple_nvme_queue_buffer_alloc() grants all six resident queue
     * and TCB allocations through apple_sart_add_allowed_region(). Native
     * table6 programs queue registers; it does not replace this SART grant.
     * Grant only the page-rounded buffers this driver owns. */
    const ULONGLONG dma[6] = {a->AdminMemory.commands_dma,
        a->AdminMemory.completions_dma, a->IoMemory.commands_dma,
        a->IoMemory.completions_dma, a->AdminMemory.tcbs_dma,
        a->IoMemory.tcbs_dma};
    M5ClearBatch(a);
    struct m5_sptm_batch *b = a->M5Batch;
    b->ops[0].op = 1;
    b->ops[0].arg[0] = 1;
    if (M5Exec(a, 0x1000, 1)) return FALSE;
    M5ClearBatch(a);
    for (ULONG i = 0; i < 6; i++) {
        struct apple_nvme_m5_dma_buffer *owned = M5FindBuffer(a, dma[i], 0x4000u);
        if (!owned || (dma[i] & 0x3fffu)) return FALSE;
        b->ops[i].op = 2;
        b->ops[i].arg[0] = owned->ipa + dma[i] - owned->dma;
        b->ops[i].arg[1] = 0x4000u;
        b->ops[i].arg[2] = 1;
    }
    int result = M5Exec(a, 0x1000, 6);
    if (b->done) a->M5BuffersPublished = TRUE;
    return result == 0;
}
static int M5MapCommand(void *opaque, bool admin, uint8_t tag, uint64_t tcb,
                         const struct ntasi_ans_sqe *command)
{
    PAPPLE_NVME_ADAPTER a = opaque;
    uint64_t bytes = 0;
    if (admin && command->opcode == NTASI_ANS_ADMIN_CMD_IDENTIFY) bytes = 4096;
    else if (!admin && (command->opcode == NTASI_ANS_CMD_READ ||
                        command->opcode == NTASI_ANS_CMD_WRITE)) {
        if (!a->BlockDevice.identified) return -1;
        bytes = ((uint64_t)(command->cdw12 & 0xffffu) + 1) * a->BlockDevice.media.block_size;
    }
    if (bytes > APPLE_NVME_MAX_TRANSFER) return -1;
    /* apple_nvme_submit_cmd_t8103() leaves this reserved byte zero.
     * M5's resident SPTM consumes the same template; the command opcode
     * belongs in the SQE, not in the DMA transfer descriptor. Keep legacy
     * profiles' historical TCB layout unchanged. */
    struct ntasi_ans_tcb *template = admin ? a->AdminMemory.tcbs : a->IoMemory.tcbs;
    if (!template || tag >= 64 || a->M5ReleaseRetry[tag]) return -1;
    template[tag].opcode = 0;
    M5ClearBatch(a);
    struct m5_sptm_batch *b = a->M5Batch;
    b->ops[0].op = 1; b->ops[0].flags = 1;
    b->ops[0].arg[0] = admin ? 0 : 1; b->ops[0].arg[1] = tag;
    b->ops[0].arg[2] = tcb; b->ops[0].arg[3] = bytes;
    return M5Exec(a, 0x1010, 1);
}
static int M5UnmapCommand(void *opaque, bool admin, uint16_t tag)
{
    PAPPLE_NVME_ADAPTER a = opaque;
    if (tag >= RTL_NUMBER_OF(a->M5ReleaseRetry)) return -1;
    M5ClearBatch(a);
    struct m5_sptm_batch *b = a->M5Batch;
    b->ops[0].op = 2; b->ops[0].flags = 2;
    b->ops[0].arg[0] = admin ? 0 : 1; b->ops[0].arg[1] = tag;
    b->ops[0].arg[2] = a->M5ReleaseRetry[tag] ? 1 : 0;
    if (M5Exec(a, 0x1010, 1)) return -1;
    if (b->ops[0].ret == 1) {
        a->M5ReleaseRetry[tag] = TRUE;
        return 1; /* Keep CQ head and native DMA tag for the next retry. */
    }
    if (b->ops[0].ret != 0) return -1;
    a->M5ReleaseRetry[tag] = FALSE;
    return 0;
}
static int M5AllocateShared(void *opaque, uint8_t endpoint, size_t size,
                            struct ntasi_rtkit_shared_buffer *buffer)
{
    PAPPLE_NVME_ADAPTER a = opaque;
    ULONGLONG dma;
    UNREFERENCED_PARAMETER(endpoint);
    if (!size || size > APPLE_NVME_DMA_POOL_SIZE) return -1;
    size = (size + 0x3fffu) & ~(size_t)0x3fffu;
    PVOID cpu = PoolAllocate(a, size, 0x4000, &dma);
    if (!cpu) return -1;
    struct apple_nvme_m5_dma_buffer *owned = M5FindBuffer(a, dma, size);
    if (!owned) return -1;
    M5ClearBatch(a);
    struct m5_sptm_batch *b = a->M5Batch;
    b->ops[0].op = 2;
    b->ops[0].arg[0] = owned->ipa;
    b->ops[0].arg[1] = size; b->ops[0].arg[2] = 1;
    if (M5Exec(a, 0x1000, 1)) return -1;
    a->M5BuffersPublished = TRUE;
    buffer->cpu_address = cpu; buffer->device_address = dma; buffer->size = size;
    return 0;
}
static void M5ReleaseShared(void *opaque, uint8_t endpoint,
                             struct ntasi_rtkit_shared_buffer *buffer)
{
    PAPPLE_NVME_ADAPTER a = opaque;
    UNREFERENCED_PARAMETER(endpoint);
    struct apple_nvme_m5_dma_buffer *owned = M5FindBuffer(a,
        buffer->device_address, buffer->size);
    if (!owned) {
        a->Fatal = TRUE; return;
    }
    M5ClearBatch(a);
    struct m5_sptm_batch *b = a->M5Batch;
    b->ops[0].op = 3;
    b->ops[0].arg[0] = owned->ipa + buffer->device_address - owned->dma;
    b->ops[0].arg[1] = buffer->size;
    /* Pool has monotonic lifetime; failure never frees/reuses this buffer. */
    if (M5Exec(a, 0x1000, 1)) a->Fatal = TRUE;
}
static BOOLEAN M5MapResources(PAPPLE_NVME_ADAPTER a, PPORT_CONFIGURATION_INFORMATION config)
{
    static const ULONGLONG bases[5] = {0x60200000, 0x60208000, 0x60300000,
                                        0x60400000, 0x61f00000};
    static const ULONG sizes[5] = {0x4000, 0x4000, 0x30000, 0x30000, 0x4000};
    PUCHAR *views[5] = {&a->CpuBase, &a->J873MailboxMapping, &a->NvmeBase,
                         &a->NvmeCtrlBase, &a->M5SptmBase};
    ANS_RECORD(6, 1);
#if NTASI_ANS_DEBUG_RECORD
    if (config->AccessRanges && *config->AccessRanges) {
        ULONG observed = config->NumberOfAccessRanges;
        if (observed > 7) observed = 7;
        for (ULONG i = 0; i < observed; i++) {
            ANS_RECORD(12 + i*2, (*config->AccessRanges)[i].RangeStart.QuadPart);
            ANS_RECORD(13 + i*2, (*config->AccessRanges)[i].RangeLength |
                       ((ULONGLONG)(*config->AccessRanges)[i].RangeInMemory << 32));
        }
    }
#endif
    /* Storport retains DriverEntry's seven-slot access-range capacity.
     * ACPI assigns five memory resources; the unused slots are not BARs. */
    if (config->NumberOfAccessRanges < 5 || config->NumberOfAccessRanges > 7 ||
        !config->AccessRanges || !*config->AccessRanges)
        return FALSE;
    PACCESS_RANGE ranges = *config->AccessRanges;
    for (ULONG i = 0; i < 5; i++) {
        ANS_RECORD(12 + i*2, ranges[i].RangeStart.QuadPart);
        ANS_RECORD(13 + i*2, ranges[i].RangeLength);
        if ((ULONGLONG)ranges[i].RangeStart.QuadPart != bases[i] ||
            ranges[i].RangeLength != sizes[i] || ranges[i].RangeInMemory == FALSE)
            return FALSE;
    }
    for (ULONG i = 5; i < config->NumberOfAccessRanges; i++) {
        if (ranges[i].RangeStart.QuadPart != 0 || ranges[i].RangeLength != 0)
            return FALSE;
    }
    for (ULONG i = 0; i < 5; i++) {
        *views[i] = StorPortGetDeviceBase(a, config->AdapterInterfaceType,
            config->SystemIoBusNumber, ranges[i].RangeStart, sizes[i], FALSE);
        if (!*views[i]) return FALSE;
    }
    ANS_RECORD(6, 2);
    a->MailboxBase = a->J873MailboxMapping;
    a->CpuLength = sizes[0]; a->NvmeLength = sizes[2]; a->NvmeCtrlLength = sizes[3];
    if (READ_REGISTER_ULONG64((volatile ULONG64 *)a->M5SptmBase) != 0x78316e31 ||
        READ_REGISTER_ULONG64((volatile ULONG64 *)(a->M5SptmBase + 8)) != 1 ||
        (READ_REGISTER_ULONG64((volatile ULONG64 *)(a->M5SptmBase + 0x18)) & 0x1a) != 0x1a ||
        READ_REGISTER_ULONG64((volatile ULONG64 *)(a->M5SptmBase + 0x20)) != 1 ||
        READ_REGISTER_ULONG64((volatile ULONG64 *)(a->M5SptmBase + 0x28)) != 2338)
        return FALSE;
    /* Host readiness includes observed ACTIVE in the normal ADT PMGR domain before this
     * synthetic ACPI device is published. No guessed M2 PMGR offsets. */
    ANS_RECORD(6, 3);
    a->PmgrDomainsActive = TRUE; a->ResourcesMapped = TRUE;
    return TRUE;
}
static BOOLEAN M5StartHardware(PAPPLE_NVME_ADAPTER a)
{
    const struct ntasi_asc_ops asc = {CpuRead32, CpuWrite32, MailboxRead32,
        MailboxRead64, MailboxWrite64, DmaBarrier, DmaBarrier, PollPause,
        MailboxReadPair, MailboxWritePair};
    const struct ntasi_rtkit_runtime_ops rtkit = {AllocateRtkitShared,
        ReleaseRtkitShared, RtkitCrashed, NULL, NULL, RtkitPollIdle};
    const struct ntasi_ans_controller_ops ctrl = {.read32=NvmeRead32,
        .write32=NvmeWrite32, .dma_read_barrier=DmaBarrier,
        .dma_write_barrier=DmaBarrier, .service=NvmeService,
        .configure_queues=M5Queues, .map_command=M5MapCommand,
        .unmap_command=M5UnmapCommand};
    enum apple_nvme_start_stage stage = AppleNvmeStartControllerMemory;
    int status = -1;
    /* The shared SCSI policy enforces the build/runtime write contract.
     * Refuse only re-entry into boot-pinned native allocations here. */
    if (a->M5Pinned || a->M5AllocationCount) goto Fail;
    a->Fatal = a->Stopping = a->HardwareReady = FALSE;
    if (!AllocateControllerMemory(a)) goto Fail;
    if (!M5GrantQueueBuffers(a)) goto Fail;
    stage = AppleNvmeStartAscInit;
    status = ntasi_asc_init_variant(&a->Asc, &asc, a->AscHw, a, APPLE_NVME_POLL_LIMIT);
    if (status) goto Fail;
    /* First candidate implements the Linux warm handoff. Cold reset requires
     * a qualified host power/reset contract and is deliberately refused. */
    a->EntryAscCpuControl = CpuRead32(a, NTASI_ASC_CPU_CONTROL);
    a->EntryAscCpuStatus = CpuRead32(a, NTASI_ASC_CPU_STATUS);
    a->EntryNvmeBootStatus = NvmeRead32(a, NTASI_ANS_REG_BOOT_STATUS);
    a->EntryProbe.NvmeCc = NvmeRead32(a, NTASI_ANS_REG_CC);
    a->EntryProbe.NvmeCsts = NvmeRead32(a, NTASI_ANS_REG_CSTS);
    ANS_RECORD(31, a->EntryProbe.NvmeCc |
                  ((ULONGLONG)a->EntryProbe.NvmeCsts << 32));
    a->EntrySampled = TRUE;
    a->AscWarmPath = ntasi_asc_cpu_running(&a->Asc);
    if (!a->AscWarmPath) { status = NTASI_RTKIT_RUNTIME_ERR_NOT_READY; goto Fail; }
    stage = AppleNvmeStartRtkitInit;
    status = ntasi_rtkit_runtime_init(&a->Rtkit, &a->Asc, &rtkit, a, APPLE_NVME_POLL_LIMIT);
    if (status) goto Fail;
    /* Match apple_nvme_can_adopt_rtkit()/apple_rtkit_adopt_running() in
     * Linux: an enabled, ready inherited controller is adopted without INIT
     * or a second HELLO/EPMAP negotiation. The host's ANS setup performs no
     * RTKit shutdown. CPU_RUN or BOOT_STATUS alone is not this proof.
     */
    if (a->EntryNvmeBootStatus == NTASI_ANS_BOOT_STATUS_OK &&
        (a->EntryProbe.NvmeCc & NTASI_ANS_CC_EN) &&
        (a->EntryProbe.NvmeCsts & 3u) == NTASI_ANS_CSTS_RDY) {
        a->RtkitBootPath = AppleNvmeRtkitPathAdoptLive;
        a->Rtkit.booted = true;
        a->Rtkit.iop_power = NTASI_RTKIT_POWER_ON;
        a->Rtkit.ap_power = NTASI_RTKIT_POWER_ON;
    } else {
        stage = AppleNvmeStartRtkitBoot;
        a->RtkitBootPath = AppleNvmeRtkitPathWarm;
        a->RtkitBootMode = NTASI_RTKIT_BOOT_MODE_WAKE;
        a->Rtkit.boot_mode = NTASI_RTKIT_BOOT_MODE_WAKE;
        a->RtkitBootAttempts++;
        status = ntasi_rtkit_runtime_boot(&a->Rtkit);
        if (status) goto Fail;
    }
    stage = AppleNvmeStartAnsStart;
    status = ntasi_ans_controller_start_variant(&a->Controller, &ctrl,
        a->NvmeHw, a, 64, APPLE_NVME_POLL_LIMIT, &a->AdminMemory, &a->IoMemory);
    if (status) goto Fail;
    stage = AppleNvmeStartBlockInit;
    status = ntasi_ans_block_device_init(&a->BlockDevice, BlockExecute, a,
        a->BlockDevice.dma_buffer, a->BlockDevice.dma_address, 4096);
    if (status) goto Fail;
    stage = AppleNvmeStartIdentifyNamespace;
    status = ntasi_ans_block_identify(&a->BlockDevice, 1);
    if (status) goto Fail;
    a->Controller.ops.synchronize = NvmeSynchronize;
#if NTASI_ANS_ASYNC_IO
    AsyncEnable(a);
#endif
    a->HardwareReady = TRUE;
    CaptureStartTelemetry(a, AppleNvmeStartIdentifyNamespace, 0);
    a->StartTelemetry.success_marker = APPLE_NVME_START_TELEMETRY_LIVE;
    return TRUE;
Fail:
    /* Captures recorded core state only: no diagnostic SART or private
     * firmware reads, and no reset/unmap after a failed pinned handoff. */
    CaptureStartTelemetry(a, stage, status);
    M5DiscardUnpublishedBuffers(a);
    return FALSE;
}
static BOOLEAN M5StopHardware(PAPPLE_NVME_ADAPTER a)
{
    a->Stopping = TRUE; a->HardwareReady = FALSE;
    /* Never reallocate/reinitialize boot-pinned queue pages. */
    return !a->Controller.enabled || ntasi_ans_controller_stop(&a->Controller) == 0;
}
