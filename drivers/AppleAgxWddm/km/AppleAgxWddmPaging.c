/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddm.h"
#include "agxw_paging.h"

/* VidMm supplies logical 4 KiB PTEs even for a 16 KiB GPU page. Do not
 * reinterpret a segment offset as a physical address: aperture translation
 * needs its own residency map, which is not connected to this miniport yet. */
static NTSTATUS AgxwReadSystemPte(const DXGK_PTE *Source,
                                  struct agxw_dxgk_pte *Destination) {
  /* Invalid entries have no physical target. Ignore retained address and
   * protection metadata so a valid unmap cannot be blocked by stale fields.
   * Zero has different semantics and is not advertised by this miniport. */
  RtlZeroMemory(Destination, sizeof(*Destination));
  if (!Source->Valid && !Source->Zero) {
    return STATUS_SUCCESS;
  }
  if (Source->Zero || Source->LargePage || Source->PhysicalAdapterIndex ||
      Source->PageTablePageSize || Source->SystemReserved0 ||
      Source->Reserved || Source->NoExecute) {
    return STATUS_NOT_SUPPORTED;
  }
  if (Source->Valid && Source->Segment != 0) {
    return STATUS_NOT_SUPPORTED;
  }

  Destination->valid = (UINT8)Source->Valid;
  Destination->page_address_4k = Source->PageAddress;
  Destination->cache_coherent = (UINT8)Source->CacheCoherent;
  Destination->read_only = (UINT8)Source->ReadOnly;
  return STATUS_SUCCESS;
}

NTSTATUS AgxwBuildPagingBuffer(const HANDLE hAdapter,
                               DXGKARG_BUILDPAGINGBUFFER *Args) {
  PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
  DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *update;
  UINT groupSize, count, first, i, j;
  UINT64 *staged;
  volatile UINT64 *destination;
  NTSTATUS status = STATUS_SUCCESS;

  if (adapter == NULL || Args == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (!adapter->Started || !adapter->StartPolicy.submit_work ||
      !adapter->HardwarePrepared || !adapter->FirmwareBooted) {
    return STATUS_INVALID_DEVICE_STATE;
  }
  if (Args->Operation != DXGK_OPERATION_UPDATE_PAGE_TABLE) {
    /* In particular, do not acknowledge FLUSH_TLB until the real
     * per-ASID firmware/hardware invalidation path is connected. */
    return STATUS_NOT_SUPPORTED;
  }
  update = &Args->UpdatePageTable;
  if (update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
      update->Flags.Use64KBPages || update->Flags.NativeFence ||
      update->Flags.NotifyEviction || update->Flags.Reserved ||
      update->pPageTableEntries64KB != NULL ||
      (update->DriverProtection &
       ~(UINT64)(AGXW_VAPROT_USC | AGXW_VAPROT_WRITE_ONLY))) {
    return STATUS_NOT_SUPPORTED;
  }
  if (Args->MultipassOffset || update->Reserved0 ||
      update->pPageTableEntries == NULL ||
      update->PageTableAddress.CpuVirtual == NULL ||
      ((ULONG_PTR)update->PageTableAddress.CpuVirtual & 7u)) {
    return STATUS_INVALID_PARAMETER;
  }
  groupSize = update->PageTableLevel == 0 ? AGXW_PTE_GROUP_COALESCE_4K
                                          : AGXW_PTE_GROUP_NATIVE_16K;
  if (agxw_update_page_table_validate(
          update->PageTableLevel, update->StartIndex,
          update->NumPageTableEntries, groupSize) != 0 ||
      (update->PageTableLevel != 0 && update->DriverProtection)) {
    return STATUS_INVALID_PARAMETER;
  }
  count = update->NumPageTableEntries / groupSize;
  first = update->StartIndex / groupSize;
  staged = ExAllocatePool2(POOL_FLAG_NON_PAGED, count * sizeof(*staged),
                           AGXW_POOL_TAG);
  if (staged == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  /* At most one 16 KiB hardware table. Stage the whole operation so a
   * malformed final group cannot leave earlier mappings published. The
   * dxgkrnl-owned source array is stable for the duration of the callback. */
  for (i = 0; i < count; i++) {
    struct agxw_dxgk_pte group[AGXW_PTE_GROUP_COALESCE_4K];
    for (j = 0; j < groupSize; j++) {
      UINT index = update->Flags.Repeat ? 0 : i * groupSize + j;
      status = AgxwReadSystemPte(&update->pPageTableEntries[index], &group[j]);
      if (!NT_SUCCESS(status)) {
        goto done;
      }
    }
    if (update->PageTableLevel == 0) {
      if (agxw_pte_group_coalesce(group, groupSize, update->DriverProtection,
                                  &staged[i]) != 0) {
        status = STATUS_INVALID_PARAMETER;
        goto done;
      }
    } else if (!group[0].valid) {
      staged[i] = 0;
    } else {
      UINT64 pa;
      if (group[0].page_address_4k > (NTASI_AGX_UAT_OFFSET_MASK >> 12)) {
        status = STATUS_INVALID_PARAMETER;
        goto done;
      }
      pa = group[0].page_address_4k << 12;
      if (pa & AGXW_PAGE_MASK) {
        status = STATUS_INVALID_PARAMETER;
        goto done;
      }
      /* Public Linux pgtable.rs: table descriptors are PA | 3, not
       * leaf permissions or an ASID-bearing TTBAT entry. */
      staged[i] = pa | NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    }
  }

  destination = (volatile UINT64 *)update->PageTableAddress.CpuVirtual;
  for (i = 0; i < count; i++) {
    destination[first + i] = staged[i];
  }
  /* PageTableUpdateRequireAddressSpaceIdle is reported. These CPU-virtual
   * tables use VidMm's uncached mapping; CachedPageTables is not advertised.
   * The separate explicit FLUSH_TLB operation remains mandatory before use.
   * No DMA bytes or completion fence are manufactured by this CPU update. */
  KeMemoryBarrier();
done:
  ExFreePoolWithTag(staged, AGXW_POOL_TAG);
  return status;
}
