/* SPDX-License-Identifier: MIT */
/* Actual WDK/DDI integration, executed in a freestanding QEMU ARM64 guest. */
#include "../../drivers/AppleAgxWddm/km/AppleAgxWddm.c"
#include "agx_uat.h"

static unsigned failures, checks, allocations, active;
static int fail_allocate;
static unsigned char pool[16384];
static UINT64 storage[3][4096];
static UINT64 *root, *middle, *leaf;
static UINT64 saved[2048], ttbat[128];
static DXGK_PTE entries[8192];
static AGXW_ADAPTER adapter;

static void puts_uart(const char *s) {
  while (*s)
    *(volatile unsigned int *)0x09000000 = (unsigned char)*s++;
}
static void check(int ok, const char *name) {
  checks++;
  puts_uart(ok ? "PASS " : "FAIL ");
  puts_uart(name);
  puts_uart("\n");
  if (!ok)
    failures++;
}
void *memset(void *p, int c, size_t n) {
  unsigned char *q = p;
  while (n--)
    *q++ = (unsigned char)c;
  return p;
}
void *memcpy(void *d, const void *s, size_t n) {
  unsigned char *q = d;
  const unsigned char *p = s;
  while (n--)
    *q++ = *p++;
  return d;
}
static int same(const void *a, const void *b, size_t n) {
  const unsigned char *x = a, *y = b;
  while (n--)
    if (*x++ != *y++)
      return 0;
  return 1;
}
static PVOID alloc_pool(POOL_FLAGS flags, SIZE_T size, ULONG tag) {
  (void)flags;
  (void)tag;
  allocations++;
  if (fail_allocate || active || size > sizeof(pool))
    return NULL;
  active = 1;
  memset(pool, 0, sizeof(pool));
  return pool;
}
static void free_pool(PVOID p, ULONG tag) {
  (void)tag;
  if (p == pool)
    active = 0;
  else
    failures++;
}
PVOID (*__imp_ExAllocatePool2)(POOL_FLAGS, SIZE_T, ULONG) = alloc_pool;
void (*__imp_ExFreePoolWithTag)(PVOID, ULONG) = free_pool;
VOID AgxwWriteProbeResult(DEVICE_OBJECT *p, const struct agxw_probe_result *r) {
  (void)p;
  (void)r;
}
static int read64(void *ctx, uint64_t pa, uint64_t *v) {
  (void)ctx;
  if ((pa >= (UINT64)root && pa + 8 <= (UINT64)(root + 2048)) ||
      (pa >= (UINT64)middle && pa + 8 <= (UINT64)(middle + 2048)) ||
      (pa >= (UINT64)leaf && pa + 8 <= (UINT64)(leaf + 2048)) ||
      (pa >= (UINT64)ttbat && pa + 8 <= (UINT64)(ttbat + 128))) {
    *v = *(UINT64 *)pa;
    return 0;
  }
  return -1;
}
static DXGKARG_BUILDPAGINGBUFFER request(UINT level, UINT start, UINT count,
                                         UINT64 *target) {
  DXGKARG_BUILDPAGINGBUFFER r;
  memset(&r, 0, sizeof(r));
  r.Operation = DXGK_OPERATION_UPDATE_PAGE_TABLE;
  r.UpdatePageTable.PageTableLevel = level;
  r.UpdatePageTable.StartIndex = start;
  r.UpdatePageTable.NumPageTableEntries = count;
  r.UpdatePageTable.PageTableAddress.CpuVirtual = target;
  r.UpdatePageTable.pPageTableEntries = entries;
  r.UpdatePageTable.UpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
  return r;
}
static void ptes(UINT count, UINT64 pa) {
  memset(entries, 0, sizeof(entries));
  for (UINT i = 0; i < count; i++) {
    entries[i].Valid = 1;
    entries[i].PageAddress = (pa >> 12) + i;
    entries[i].CacheCoherent = 1;
  }
}
static void refused(DXGKARG_BUILDPAGINGBUFFER *r, const char *name) {
  memcpy(saved, leaf, 16384);
  NTSTATUS s = AgxwBuildPagingBuffer(&adapter, r);
  check(!NT_SUCCESS(s) && same(saved, leaf, 16384) && !active, name);
}
static void run(void) {
  root = (UINT64 *)(((UINT64)storage[0] + 16383) & ~16383ull);
  middle = (UINT64 *)(((UINT64)storage[1] + 16383) & ~16383ull);
  leaf = (UINT64 *)(((UINT64)storage[2] + 16383) & ~16383ull);
  struct agxw_start_policy policy;
  agxw_start_policy_for_mode(AGXW_START_MODE_CAPS_PROBE, &policy);
  check(!policy.submit_work &&
            agxw_start_mode_from_registry(AGXW_START_MODE_FULL, 1) ==
                AGXW_START_MODE_DISABLED,
        "default remains disabled");
  DXGKARG_BUILDPAGINGBUFFER r = request(0, 0, 4, leaf);
  ptes(4, 0x810000000ull);
  refused(&r, "disabled refuses");
  check(allocations == 0, "disabled does not allocate");
  adapter.Started = TRUE;
  adapter.StartPolicy.submit_work = 1;
  refused(&r, "unprepared refuses");
  adapter.HardwarePrepared = TRUE;
  adapter.FirmwareBooted = TRUE;
  DXGK_QUERYPAGETABLELEVELDESCIN in = {0};
  DXGK_PAGE_TABLE_LEVEL_DESC desc;
  DXGKARG_QUERYADAPTERINFO q = {0};
  q.Type = DXGKQAITYPE_PAGETABLELEVELDESC;
  q.pInputData = &in;
  q.InputDataSize = sizeof(in);
  q.pOutputData = &desc;
  q.OutputDataSize = sizeof(desc);
  check(NT_SUCCESS(AgxwQueryAdapterInfo(&adapter, &q)) &&
            desc.PageTableIndexBitCount == 13 &&
            desc.PageTableSizeInBytes == 16384,
        "logical leaf geometry");
  in.LevelIndex = 2;
  check(NT_SUCCESS(AgxwQueryAdapterInfo(&adapter, &q)) &&
            desc.PageTableSizeInBytes >= 4096,
        "root CPU page sized");
  DXGK_GPUMMUCAPS caps;
  q.Type = DXGKQAITYPE_GPUMMUCAPS;
  q.pOutputData = &caps;
  q.OutputDataSize = sizeof(caps);
  check(NT_SUCCESS(AgxwQueryAdapterInfo(&adapter, &q)) &&
            !caps.NoExecuteMemorySupported &&
            caps.PageTableUpdateRequireAddressSpaceIdle,
        "honest MMU caps");
  r = request(0, 8188, 4, leaf);
  ptes(4, 0x810000000ull);
  check(NT_SUCCESS(AgxwBuildPagingBuffer(&adapter, &r)) && leaf[2047] != 0 &&
            !r.pDmaBuffer && !active,
        "high leaf index maps without DMA");
  ptes(1, (UINT64)leaf);
  r = request(1, 0, 1, middle);
  check(NT_SUCCESS(AgxwBuildPagingBuffer(&adapter, &r)),
        "middle table pointer");
  ptes(1, (UINT64)middle);
  r = request(2, 0, 1, root);
  check(NT_SUCCESS(AgxwBuildPagingBuffer(&adapter, &r)), "root table pointer");
  ttbat[2] = ntasi_agx_uat_ttbr_encode((UINT64)root, 1);
  uint64_t pa = 0, pte = 0;
  check(ntasi_agx_uat_walk(&ntasi_agx_uat_params_g13g14, read64, NULL,
                           (UINT64)ttbat, 1, (2047ull << 14) + 123, &pa,
                           &pte) == 0 &&
            pa == 0x81000007bull,
        "DDI to three-level hardware walk");
  check(ntasi_agx_uat_perm_gpu(pte) ==
            (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W),
        "GPU RW semantics");
  r = request(0, 8188, 4, leaf);
  ptes(4, 0x810000000ull);
  for (UINT i = 0; i < 4; i++)
    entries[i].ReadOnly = 1;
  check(NT_SUCCESS(AgxwBuildPagingBuffer(&adapter, &r)) &&
            ntasi_agx_uat_perm_gpu(leaf[2047]) == NTASI_AGX_UAT_PERM_R,
        "GPU RO semantics");
  ptes(4, 0x810000000ull);
  r.UpdatePageTable.DriverProtection = AGXW_VAPROT_WRITE_ONLY;
  check(NT_SUCCESS(AgxwBuildPagingBuffer(&adapter, &r)) &&
            ntasi_agx_uat_perm_gpu(leaf[2047]) == NTASI_AGX_UAT_PERM_W,
        "GPU WO semantics");
  r.UpdatePageTable.DriverProtection = AGXW_VAPROT_USC;
  check(NT_SUCCESS(AgxwBuildPagingBuffer(&adapter, &r)) &&
            (ntasi_agx_uat_perm_gpu(leaf[2047]) & NTASI_AGX_UAT_PERM_R),
        "USC remains GPU readable");
  r = request(0, 0, 8, leaf);
  ptes(8, 0x810000000ull);
  entries[7].PageAddress += 3;
  refused(&r, "later discontiguous group rolls back whole request");
  ptes(8, 0x810000000ull);
  entries[7].ReadOnly = 1;
  refused(&r, "mixed protections rolls back");
  entries[7].ReadOnly = 0;
  entries[7].Valid = 0;
  refused(&r, "mixed valid state rolls back");
  ptes(8, 0x810000000ull);
  fail_allocate = 1;
  refused(&r, "allocation failure rolls back");
  fail_allocate = 0;
  r.UpdatePageTable.StartIndex = 1;
  refused(&r, "partial start refuses");
  r.UpdatePageTable.StartIndex = 0;
  r.UpdatePageTable.NumPageTableEntries = 7;
  refused(&r, "partial count refuses");
  r.UpdatePageTable.NumPageTableEntries = 8196;
  refused(&r, "oversized request refuses before source read");
  r = request(0, 0, 4, leaf);
  ptes(4, 0x810000000ull);
  for (UINT i = 0; i < 4; i++)
    entries[i].Segment = 1;
  refused(&r, "unresolved segment is not physical memory");
  ptes(4, 0x810000000ull);
  entries[3].Zero = 1;
  refused(&r, "zero-page request refuses");
  ptes(4, 0x810000000ull);
  entries[3].PhysicalAdapterIndex = 1;
  refused(&r, "linked adapter refuses");
  ptes(4, 0x810000000ull);
  entries[3].NoExecute = 1;
  refused(&r, "unsupported NX refuses");
  ptes(4, 0x810000000ull);
  entries[3].LargePage = 1;
  refused(&r, "large page refuses");
  ptes(4, 0x810000000ull);
  entries[3].Reserved = 1;
  refused(&r, "reserved PTE bits refuse");
  ptes(4, 0x1000000000000ull);
  refused(&r, "unrepresentable PA refuses");
  ptes(4, 0x810001000ull);
  refused(&r, "unaligned hardware page refuses");
  ptes(4, 0x810000000ull);
  r.UpdatePageTable.DriverProtection = 1ull << 63;
  refused(&r, "unknown driver protection refuses");
  r.UpdatePageTable.DriverProtection = 0;
  r.UpdatePageTable.Flags.Use64KBPages = 1;
  refused(&r, "64K request refuses");
  r.UpdatePageTable.Flags.Use64KBPages = 0;
  r.UpdatePageTable.Flags.Repeat = 1;
  refused(&r, "repeated valid 4K page refuses");
  entries[0].Valid = 0;
  r = request(0, 0, 8192, leaf);
  r.UpdatePageTable.Flags.Repeat = 1;
  r.UpdatePageTable.Flags.InitialUpdate = 1;
  check(NT_SUCCESS(AgxwBuildPagingBuffer(&adapter, &r)),
        "repeated invalid initializes whole table");
  int zero = 1;
  for (UINT i = 0; i < 2048; i++)
    if (leaf[i])
      zero = 0;
  check(zero, "whole leaf is unmapped");
  check(ntasi_agx_uat_walk(&ntasi_agx_uat_params_g13g14, read64, NULL,
                           (UINT64)ttbat, 1, 2047ull << 14, &pa,
                           &pte) == NTASI_AGX_UAT_ERR_UNMAPPED,
        "unmap visible to hardware walker");
  entries[0].Valid = 0;
  entries[0].NoExecute = 1;
  entries[0].ReadOnly = 1;
  entries[0].Segment = 31;
  entries[0].PhysicalAdapterIndex = 63;
  entries[0].PageAddress = ~0ull;
  entries[0].Reserved = 1;
  check(NT_SUCCESS(AgxwBuildPagingBuffer(&adapter, &r)),
        "invalid metadata cannot block unmap");
  unsigned before = allocations;
  r.UpdatePageTable.NumPageTableEntries = 0;
  refused(&r, "zero-count refuses");
  check(before == allocations, "zero-count does not allocate");
  r.Operation = DXGK_OPERATION_FLUSH_TLB;
  refused(&r, "no invented TLB completion");
  check(!active, "no scratch allocations leaked");
}
void AgxwReplayMain(void) {
  run();
  puts_uart(failures ? "RESULT FAIL\n" : "RESULT PASS\n");
  UINT64 block[2] = {0x20026, failures ? 1 : 0};
  register UINT64 x0 __asm__("x0") = 0x20;
  register UINT64 x1 __asm__("x1") = (UINT64)block;
  __asm__ volatile("hlt #0xf000" ::"r"(x0), "r"(x1) : "memory");
  for (;;) {
  }
}
/* Unused entry-point dependencies fail loudly if reached by this replay. */
NTSTATUS DxgkInitialize(PDRIVER_OBJECT a, PUNICODE_STRING b,
                        PDRIVER_INITIALIZATION_DATA c) {
  (void)a;
  (void)b;
  (void)c;
  failures++;
  return STATUS_NOT_SUPPORTED;
}
enum agxw_start_mode AgxwReadStartMode(DEVICE_OBJECT *p) {
  (void)p;
  failures++;
  return AGXW_START_MODE_DISABLED;
}
NTSTATUS AgxwEscape(PAGXW_ADAPTER a, const DXGKARG_ESCAPE *b) {
  (void)a;
  (void)b;
  failures++;
  return STATUS_NOT_SUPPORTED;
}
