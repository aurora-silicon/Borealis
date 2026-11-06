/* SPDX-License-Identifier: MIT */
/* Real WDK profile boundary and command-copy path, run on ARM64 TCG. */
#include "AppleAgxWddm.h"
#include "agxw_profile.h"
NTSTATUS AgxwQueryGpuVersion(PAGXW_ADAPTER Adapter,
                             const DXGKARG_QUERYADAPTERINFO *Query);

static unsigned checks, failures, reads, payload_reads, forbidden_reads, backend_calls;
static int selector_status, selector_type, selector_bytes;
static ULONG selector;
static AGXW_ADAPTER adapter;
static UINT64 roots[2048], middle[2048], leaf[2048];
static UCHAR payload[64];
static void say(const char *s)
{
    while (*s)
        *(volatile ULONG *)0x09000000 = *s++;
}
static void check(int ok, const char *s)
{
    checks++;
    say(ok ? "PASS " : "FAIL ");
    say(s);
    say("\n");
    failures += !ok;
}
void *memset(void *p, int c, size_t n)
{
    UCHAR *b = p;
    while (n--)
        *b++ = (UCHAR)c;
    return p;
}
void *memcpy(void *d, const void *s, size_t n)
{
    UCHAR *a = d;
    const UCHAR *b = s;
    while (n--)
        *a++ = *b++;
    return d;
}
static int same(const void *a, const void *b, size_t n)
{
    const UCHAR *x = a, *y = b;
    while (n--)
        if (*x++ != *y++)
            return 0;
    return 1;
}
static NTSTATUS open_key(PDEVICE_OBJECT d, ULONG t, ACCESS_MASK a, PHANDLE k)
{
    (void)d;
    (void)t;
    (void)a;
    *k = (HANDLE)1;
    return STATUS_SUCCESS;
}
static NTSTATUS query(HANDLE k, PUNICODE_STRING n, KEY_VALUE_INFORMATION_CLASS c,
                      PVOID b, ULONG z, PULONG size)
{
    (void)k;
    (void)n;
    (void)c;
    (void)z;
    if (selector_status)
        return selector_status;
    KEY_VALUE_PARTIAL_INFORMATION *v = b;
    v->Type = selector_type;
    v->DataLength = selector_bytes;
    memcpy(v->Data, &selector, 4);
    *size = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + 4;
    return STATUS_SUCCESS;
}
static VOID unicode(PUNICODE_STRING s, PCWSTR p)
{
    s->Buffer = (PWSTR)p;
    s->Length = 0;
    while (p[s->Length / 2])
        s->Length += 2;
    s->MaximumLength = s->Length + 2;
}
static NTSTATUS close_key(HANDLE h)
{
    (void)h;
    return STATUS_SUCCESS;
}
NTSTATUS (*__imp_IoOpenDeviceRegistryKey)(PDEVICE_OBJECT, ULONG, ACCESS_MASK,
                                          PHANDLE) = open_key;
NTSTATUS (*__imp_ZwQueryValueKey)(HANDLE, PUNICODE_STRING, KEY_VALUE_INFORMATION_CLASS,
                                  PVOID, ULONG, PULONG) = query;
VOID (*__imp_RtlInitUnicodeString)(PUNICODE_STRING, PCWSTR) = unicode;
NTSTATUS (*__imp_ZwClose)(HANDLE) = close_key;

static int rd64(void *c, uint64_t pa, uint64_t *v)
{
    (void)c;
    reads++;
    if (pa >= (1ull << 42))
        forbidden_reads++;
    if (pa == 0x80010)
    {
        *v = 0x100001;
        return 0;
    }
    if (pa >= 0x100000 && pa < 0x104000)
    {
        *v = roots[(pa - 0x100000) / 8];
        return 0;
    }
    if (pa >= 0x104000 && pa < 0x108000)
    {
        *v = middle[(pa - 0x104000) / 8];
        return 0;
    }
    if (pa >= 0x108000 && pa < 0x10c000)
    {
        *v = leaf[(pa - 0x108000) / 8];
        return 0;
    }
    return -1;
}
static int rd(void *c, uint64_t pa, void *d, size_t n)
{
    (void)c;
    payload_reads++;
    if (pa < 0x10020000000ull || pa + n > 0x10020000000ull + sizeof(payload))
        return -1;
    memcpy(d, payload + pa - 0x10020000000ull, n);
    return 0;
}
static int32_t vm_backend(void *c, uint32_t id, const struct agxw_vm_description *d)
{
    (void)c;
    (void)id;
    (void)d;
    backend_calls++;
    return 0;
}
static void reset(enum agxw_start_mode mode)
{
    memset(&adapter, 0, sizeof(adapter));
    adapter.PhysicalDeviceObject = (PDEVICE_OBJECT)1;
    adapter.StartMode = mode;
    selector_status = 0;
    selector_type = REG_DWORD;
    selector_bytes = 4;
    selector = 1;
}
void AgxwReplayMain(void)
{
    DXGK_GPUMMUCAPS caps;
    DXGK_PAGE_TABLE_LEVEL_DESC desc;
    struct agxw_vm_description vm;
    reset(AGXW_START_MODE_FULL);
    selector_status = STATUS_OBJECT_NAME_NOT_FOUND;
    check(NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)),
          "absent selector preserves G14 full mode");
    check(adapter.HardwareProfile->id == AGXW_PROFILE_G14, "absent selects G14");
    WCHAR version[64], expected_version[64];
    DXGKARG_QUERYADAPTERINFO version_query = {0};
    version_query.pOutputData = version;
    version_query.OutputDataSize = sizeof(version);
    memset(expected_version, 0, sizeof(expected_version));
    memcpy(expected_version, L"m1n1/Mu", sizeof(L"m1n1/Mu"));
    memcpy(expected_version + 32, L"Apple T6020 G14S", sizeof(L"Apple T6020 G14S"));
    check(NT_SUCCESS(AgxwQueryGpuVersion(&adapter, &version_query)) &&
              same(version, expected_version, sizeof(version)),
          "legacy version query unchanged");
    memset(&caps, 0, sizeof(caps));
    AgxwProfileMmuCaps(&adapter, &caps);
    check(caps.VirtualAddressBitCount == 39, "legacy native MMU geometry");
    check(NT_SUCCESS(AgxwProfileLevelDesc(&adapter, 2, &desc)) &&
              desc.PageTableIndexBitCount == 3 && desc.PageTableSizeInBytes == 0x4000,
          "legacy root unchanged");
    for (UINT level = 0; level < 3; level++)
    {
        DXGK_PAGE_TABLE_LEVEL_DESC expected;
        memset(&expected, 0, sizeof(expected));
        expected.PageTableIndexBitCount = level == 0 ? 13 : level == 1 ? 11 : 3;
        expected.PageTableSizeInBytes = expected.PageTableAlignmentInBytes = 0x4000;
        expected.PageTableSegmentId = expected.PagingProcessPageTableSegmentId = 1;
        check(NT_SUCCESS(AgxwProfileLevelDesc(&adapter, level, &desc)) &&
                  same(&desc, &expected, sizeof(desc)),
              "complete legacy table descriptor preserved");
    }
    check(!agxw_vm_description_init_profile(&vm, adapter.HardwareProfile) &&
              vm.kernel_start == 0x7fdfff8000ull && vm.kernel_end == 0x7fffff8000ull,
          "legacy VM layout unchanged");
    adapter.FirmwareBooted = TRUE;
    check(NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)),
          "retained G14 epoch keeps same profile");
    reset(AGXW_START_MODE_FULL);
    check(AgxwSelectHardwareProfile(&adapter) == STATUS_NOT_SUPPORTED &&
              !adapter.HardwareProfile,
          "J813 full refused before publication");
    reset(AGXW_START_MODE_CAPS_PROBE);
    selector = 2;
    check(!NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)), "unknown selector refused");
    reset(AGXW_START_MODE_CAPS_PROBE);
    selector_type = REG_SZ;
    check(!NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)), "string selector refused");
    reset(AGXW_START_MODE_CAPS_PROBE);
    selector_bytes = 3;
    check(!NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)), "short selector refused");
    reset(AGXW_START_MODE_CAPS_PROBE);
    selector_status = STATUS_ACCESS_DENIED;
    check(!NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)),
          "unreadable selector refused");
    reset(AGXW_START_MODE_CAPS_PROBE);
    adapter.Started = TRUE;
    check(!NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)),
          "live profile cannot change");
    reset(AGXW_START_MODE_CAPS_PROBE);
    adapter.FirmwareBooted = TRUE;
    check(!NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)),
          "retained firmware cannot change profile");
    reset(AGXW_START_MODE_CAPS_PROBE);
    check(NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)),
          "explicit J813 diagnostic selection");
    selector = 0;
    check(!NT_SUCCESS(AgxwSelectHardwareProfile(&adapter)),
          "J813 selection cannot revert to G14 backend");
    selector = 1;
    check(adapter.Identity.chip_id == 0 && adapter.Identity.gpu_generation == 0,
          "requested profile is not measured identity");
    memset(&caps, 0, sizeof(caps));
    AgxwProfileMmuCaps(&adapter, &caps);
    check(caps.VirtualAddressBitCount == 42 && caps.PageTableLevelCount == 3 &&
              !caps.NoExecuteMemorySupported &&
              caps.PageTableUpdateRequireAddressSpaceIdle,
          "J813 native MMU geometry and conservative policy");
    check(NT_SUCCESS(AgxwProfileLevelDesc(&adapter, 2, &desc)) &&
              desc.PageTableIndexBitCount == 6 && desc.PageTableSizeInBytes == 0x4000,
          "J813 root has64 entries");
    check(NT_SUCCESS(AgxwProfileLevelDesc(&adapter, 0, &desc)) &&
              desc.PageTableIndexBitCount == 13,
          "J813 logical leaf remains4K to16K");
    check(!NT_SUCCESS(AgxwProfileLevelDesc(&adapter, 3, &desc)),
          "unknown page-table level refused");
    check(!agxw_vm_description_init_profile(&vm, adapter.HardwareProfile) &&
              vm.kernel_start == 0x1000000000ull && vm.kernel_end == 0x1800000000ull,
          "M5 compact private reservation");
    memset(expected_version, 0, sizeof(expected_version));
    memcpy(expected_version, L"Unverified", sizeof(L"Unverified"));
    memcpy(expected_version + 32, L"Requested J813 G17 (unverified)",
           sizeof(L"Requested J813 G17 (unverified)"));
    check(NT_SUCCESS(AgxwQueryGpuVersion(&adapter, &version_query)) &&
              same(version, expected_version, sizeof(version)),
          "J813 requested geometry is not detected identity");
    version_query.OutputDataSize = sizeof(version) - 1;
    check(AgxwQueryGpuVersion(&adapter, &version_query) == STATUS_BUFFER_TOO_SMALL,
          "version query refuses short output");

    struct agxw_vm_table table;
    struct agxw_vm_backend backend = {(void *)1, vm_backend, vm_backend};
    uint32_t vm_id = 0;
    int32_t backend_status = 0;
    agxw_vm_table_init(&table);
    vm.kernel_end = 0x2000000000ull;
    backend_calls = 0;
    check(agxw_vm_create_profile(adapter.HardwareProfile, &table, &backend, &vm, &vm_id,
                                 &backend_status) != 0 &&
              backend_calls == 0 && table.live_count == 0,
          "extended private reservation refused before backend");
    agxw_vm_table_init(&table);
    vm.kernel_start = 0x1000004000ull;
    vm.kernel_end = 0x1800000000ull;
    backend_calls = 0;
    check(agxw_vm_create_profile(adapter.HardwareProfile, &table, &backend, &vm, &vm_id,
                                 &backend_status) != 0 &&
              backend_calls == 0,
          "variable private prefix refused before backend");
    agxw_vm_table_init(&table);
    agxw_vm_description_init_profile(&vm, adapter.HardwareProfile);
    check(!agxw_vm_create_profile(adapter.HardwareProfile, &table, &backend, &vm,
                                  &vm_id, &backend_status) &&
              table.live_count == 1,
          "fixed private layout creates owned VM");
    check(!agxw_vm_destroy(&table, &backend, vm_id, &backend_status) &&
              !table.live_count,
          "fixed private VM releases through backend");
    struct agxw_dma_copy_source source = {rd64, rd, NULL, 0x80000, 1};
    struct agxw_dma_header h = {AGXW_DMA_MAGIC, sizeof(h), 8, 0};
    memcpy(payload, &h, sizeof(h));
    for (unsigned i = 0; i < 8; i++)
        payload[sizeof(h) + i] = (UCHAR)(0x90 + i);
    roots[63] = 0x104003;
    roots[7] = 0;
    middle[0] = 0x108003;
    /* Linux user RW: OS|UXN|AF|nG|AP2|AttrIndex2|page. */
    leaf[1] = 0x10020000000ull | (1ull << 55) | (1ull << 54) | 0xc8bull;
    UCHAR result[8] = {0};
    uint64_t fail = 0;
    struct agxw_dma_header got;
    uint64_t va = (63ull << 36) + 0x4000;
    check(!agxw_dma_fetch_command_profile(adapter.HardwareProfile, &source, va,
                                          sizeof(h) + 8, result, sizeof(result), &got,
                                          &fail) &&
              same(result, payload + sizeof(h), 8),
          "real UAT root63 fetches exact command");
    check(agxw_dma_fetch_command(&source, va, sizeof(h) + 8, result, sizeof(result),
                                 &got, &fail) != 0,
          "legacy rejects same high VA");
    unsigned before = reads;
    check(agxw_dma_copy_from_gpu_profile(adapter.HardwareProfile, &source,
                                         0x1000000000ull, result, 8, &fail) != 0 &&
              reads == before,
          "private arena refused before walk");
    check(agxw_dma_copy_from_gpu_profile(adapter.HardwareProfile, &source,
                                         0x1800000000ull - 4, result, 8, &fail) != 0 &&
              reads == before,
          "crossing private boundary refused");
    check(agxw_dma_copy_from_gpu_profile(adapter.HardwareProfile, &source,
                                         (1ull << 42) - 0x8000, result, 8,
                                         &fail) != 0 &&
              reads == before,
          "final reserved pages refused");
    check(agxw_dma_copy_from_gpu_profile(adapter.HardwareProfile, &source,
                                         0xfffffc2000000000ull, result, 8,
                                         &fail) != 0 &&
              reads == before,
          "upper canonical VA refused");
    check(agxw_dma_copy_from_gpu_profile(adapter.HardwareProfile, &source,
                                         UINT64_MAX - 3, result, 8, &fail) != 0 &&
              reads == before,
          "overflow refused");
    before = reads;
    source.ttbat_physical = UINT64_MAX - 15;
    check(agxw_dma_copy_from_gpu_profile(adapter.HardwareProfile, &source, va, result,
                                         8, &fail) != 0 &&
              reads == before,
          "wrapping TTBAT rejected before read");
    source.ttbat_physical = 0x80000;
    roots[63] = (1ull << 42) | 3;
    payload_reads = 0;
    forbidden_reads = 0;
    check(agxw_dma_copy_from_gpu_profile(adapter.HardwareProfile, &source, va, result,
                                         8, &fail) != 0 &&
              payload_reads == 0 && forbidden_reads == 0,
          "out of OAS table never read");
    roots[63] = 0x104003;
    leaf[1] = (1ull << 42) | (1ull << 55) | (1ull << 54) | 0xc8bull;
    check(agxw_dma_copy_from_gpu_profile(adapter.HardwareProfile, &source, va, result,
                                         8, &fail) != 0 &&
              payload_reads == 0,
          "out of OAS payload never read");
    leaf[1] = 0;
    check(agxw_dma_copy_from_gpu_profile(adapter.HardwareProfile, &source, va, result,
                                         8, &fail) != 0,
          "invalid leaf refused");
    leaf[1] = 0x10020000000ull | (1ull << 55) | (1ull << 54) | 0xc8bull;
    payload[0] ^= 1;
    check(agxw_dma_fetch_command_profile(adapter.HardwareProfile, &source, va,
                                         sizeof(h) + 8, result, sizeof(result), &got,
                                         &fail) != 0,
          "translated malformed header refused");
    say(failures ? "RESULT FAIL\n" : "RESULT PASS\n");
    uint64_t exit_block[2] = {0x20026, failures ? 1 : 0};
    register uint64_t op __asm__("x0") = 0x20;
    register uint64_t arg __asm__("x1") = (uint64_t)exit_block;
    __asm__ volatile("hlt #0xf000" ::"r"(op), "r"(arg) : "memory");
    for (;;)
    {
    }
}
