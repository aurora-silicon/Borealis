/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioPlat.c — Windows/KMDF backing for touchid_plat.h. See the header
 * for the one-instance rule and the dart-sep position.
 */

#include "AppleMesaBioPlat.h"

#include <ntstrsafe.h>
#include <bcrypt.h>

#include "touchid_plat.h"
#include "touchid_compat.h"   /* errno values; the kernel has no <errno.h> */

#ifndef MESA_PLAT_TAG
#define MESA_PLAT_TAG 'BseM'    /* "MesB" */
#endif

#define MESA_PLAT_LOG(_level, _format, ...)                                     \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                   \
               "AppleMesaBioPlat: " _format, __VA_ARGS__))

/*
 * The single SEP. See the header: tp_* has only a sep_dev_t to work from, and a
 * machine has one enclave.
 */
static PMESA_PLAT g_Plat;

static PMESA_PLAT MesaPlatOf(sep_dev_t *s)
{
    UNREFERENCED_PARAMETER(s);
    NT_ASSERT(g_Plat != NULL);
    return g_Plat;
}

/* ------------------------------------------------------------------ */
/* resources                                                           */
/* ------------------------------------------------------------------ */

/*
 * Where the staged regions come from.
 *
 * m1n1 hands SEPFW and the lpol/ibot boot-object manifests to the OS through
 * the flattened device tree (kboot.c dt_set_sep). Nothing carries a device tree
 * into Windows, so the boot tooling republishes the three physical ranges as
 * REG_QWORD pairs under the device's hardware key:
 *
 *   SepFwPhysical / SepFwSize
 *   LpolPhysical  / LpolSize
 *   IbotPhysical  / IbotSize
 *
 * Absent values are not an error here — they are an error at sep_boot(), which
 * is where the failure is actionable ("no SEPFW staged" rather than "device
 * failed to start").
 */
static VOID
MesaPlatReadRegion(
    WDFKEY            Key,
    PCWSTR            PhysicalName,
    PCWSTR            SizeName,
    PPHYSICAL_ADDRESS Physical,
    SIZE_T           *Size
    )
{
    UNICODE_STRING name;
    ULONG          low = 0;
    ULONG          high = 0;
    ULONG          sizeValue = 0;

    Physical->QuadPart = 0;
    *Size = 0;

    /*
     * REG_QWORD has no WdfRegistryQueryValue helper, so the pair is stored as
     * two DWORDs: <name> (low 32 bits) and <name>High. Every staged region on
     * this hardware fits in 32 bits of length, and the physical addresses do
     * not, hence the split on the address only.
     */
    RtlInitUnicodeString(&name, PhysicalName);
    if (!NT_SUCCESS(WdfRegistryQueryULong(Key, &name, &low)))
        return;

    {
        DECLARE_UNICODE_STRING_SIZE(highName, 64);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&highName, L"%wsHigh", PhysicalName)))
            (void)WdfRegistryQueryULong(Key, &highName, &high);
    }

    RtlInitUnicodeString(&name, SizeName);
    if (!NT_SUCCESS(WdfRegistryQueryULong(Key, &name, &sizeValue)))
        return;

    Physical->QuadPart = ((LONGLONG)high << 32) | low;
    *Size = sizeValue;
}

NTSTATUS
MesaPlatCreate(
    PMESA_PLAT   Plat,
    WDFDEVICE    Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    ULONG    count;
    ULONG    i;
    NTSTATUS status;
    WDFKEY   hwKey = NULL;
    ULONG    dartMode = 0;

    if (g_Plat != NULL) {
        /* Two biometric devices means one of them is not the SEP. */
        MESA_PLAT_LOG(DPFLTR_ERROR_LEVEL, "a second instance was offered; refusing\n");
        return STATUS_DEVICE_ALREADY_ATTACHED;
    }

    RtlZeroMemory(Plat, sizeof(*Plat));
    Plat->Device = Device;

    /* Resource 0 (first memory descriptor) is the SEP ASC mailbox block. */
    count = (ResourcesTranslated != NULL) ? WdfCmResourceListGetCount(ResourcesTranslated) : 0;
    for (i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);

        if (desc == NULL || desc->Type != CmResourceTypeMemory)
            continue;

        Plat->MailboxLength = desc->u.Memory.Length;
        Plat->MailboxBase = (PUCHAR)MmMapIoSpaceEx(desc->u.Memory.Start,
                                                   desc->u.Memory.Length,
                                                   PAGE_READWRITE | PAGE_NOCACHE);
        if (Plat->MailboxBase == NULL) {
            MESA_PLAT_LOG(DPFLTR_ERROR_LEVEL, "mailbox MmMapIoSpaceEx failed\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        MESA_PLAT_LOG(DPFLTR_INFO_LEVEL, "mailbox at %llx len %lx\n",
                      desc->u.Memory.Start.QuadPart, desc->u.Memory.Length);
        break;
    }

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                      KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &hwKey);
    if (NT_SUCCESS(status)) {
        DECLARE_CONST_UNICODE_STRING(dartModeName, L"DartSepMode");

        if (NT_SUCCESS(WdfRegistryQueryULong(hwKey, &dartModeName, &dartMode)) &&
            dartMode == (ULONG)MesaDartModeIdentity) {
            Plat->DartMode = MesaDartModeIdentity;
            MESA_PLAT_LOG(DPFLTR_WARNING_LEVEL,
                          "DartSepMode=1: treating SEP IOVA as physical. This is "
                          "only correct if the bootloader left dart-sep bypassing "
                          "or identity-mapped.\n");
        }

        MesaPlatReadRegion(hwKey, L"SepFwPhysical", L"SepFwSize",
                           &Plat->SepFwPhysical, &Plat->SepFwSize);
        MesaPlatReadRegion(hwKey, L"LpolPhysical", L"LpolSize",
                           &Plat->LpolPhysical, &Plat->LpolSize);
        MesaPlatReadRegion(hwKey, L"IbotPhysical", L"IbotSize",
                           &Plat->IbotPhysical, &Plat->IbotSize);
        WdfRegistryClose(hwKey);
    }

    /* xART blob store lives in the software key so it survives a reinstall of
     * the same device instance. */
    (void)WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DRIVER,
                                   KEY_READ | KEY_WRITE,
                                   WDF_NO_OBJECT_ATTRIBUTES, &Plat->NvKey);

    (void)sep_init(&Plat->Sep, 0, 0);

    g_Plat = Plat;
    return STATUS_SUCCESS;
}

VOID
MesaPlatDestroy(
    PMESA_PLAT Plat
    )
{
    ULONG i;

    if (Plat == NULL)
        return;

    for (i = 0; i < MESA_PLAT_MAX_MAPS; i++) {
        PMESA_PLAT_MAP map = &Plat->Maps[i];
        if (map->InUse && map->Owned && map->Va != NULL)
            MmFreeContiguousMemory(map->Va);
        RtlZeroMemory(map, sizeof(*map));
    }

    if (Plat->MailboxBase != NULL) {
        MmUnmapIoSpace(Plat->MailboxBase, Plat->MailboxLength);
        Plat->MailboxBase = NULL;
    }
    if (Plat->NvKey != NULL) {
        WdfRegistryClose(Plat->NvKey);
        Plat->NvKey = NULL;
    }
    if (g_Plat == Plat)
        g_Plat = NULL;
}

BOOLEAN
MesaPlatIsUsable(
    PMESA_PLAT Plat
    )
{
    return Plat != NULL &&
           Plat->MailboxBase != NULL &&
           Plat->DartMode != MesaDartModeNone;
}

/* ------------------------------------------------------------------ */
/* MMIO                                                                */
/* ------------------------------------------------------------------ */

/*
 * Offsets come from sep_proto.h and are all inside the ASC block. Bounds are
 * checked on every access rather than trusted: an out-of-range offset from a
 * mis-sized resource would otherwise be a wild kernel write.
 */
static PUCHAR MesaPlatReg(PMESA_PLAT plat, uint64_t off, SIZE_T width)
{
    if (plat->MailboxBase == NULL)
        return NULL;
    if (off > plat->MailboxLength || plat->MailboxLength - off < width)
        return NULL;
    return plat->MailboxBase + off;
}

uint32_t tp_mmio_read32(sep_dev_t *s, uint64_t off)
{
    PUCHAR reg = MesaPlatReg(MesaPlatOf(s), off, sizeof(ULONG));

    if (reg == NULL)
        return 0xFFFFFFFFu;   /* looks like a dead bus, which is the truth */
    return READ_REGISTER_ULONG((volatile ULONG *)reg);
}

void tp_mmio_write32(sep_dev_t *s, uint64_t off, uint32_t v)
{
    PUCHAR reg = MesaPlatReg(MesaPlatOf(s), off, sizeof(ULONG));

    if (reg != NULL)
        WRITE_REGISTER_ULONG((volatile ULONG *)reg, v);
}

uint64_t tp_mmio_read64(sep_dev_t *s, uint64_t off)
{
    PUCHAR reg = MesaPlatReg(MesaPlatOf(s), off, sizeof(ULONG64));

    if (reg == NULL)
        return ~0ull;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)reg);
}

void tp_mmio_write64(sep_dev_t *s, uint64_t off, uint64_t v)
{
    PUCHAR reg = MesaPlatReg(MesaPlatOf(s), off, sizeof(ULONG64));

    if (reg != NULL)
        WRITE_REGISTER_ULONG64((volatile ULONG64 *)reg, v);
}

/* ------------------------------------------------------------------ */
/* dart-sep                                                            */
/* ------------------------------------------------------------------ */

static PMESA_PLAT_MAP MesaPlatFindFreeMap(PMESA_PLAT plat)
{
    ULONG i;

    for (i = 0; i < MESA_PLAT_MAX_MAPS; i++) {
        if (!plat->Maps[i].InUse)
            return &plat->Maps[i];
    }
    return NULL;
}

static PMESA_PLAT_MAP MesaPlatFindMapByVa(PMESA_PLAT plat, PVOID va)
{
    ULONG i;

    for (i = 0; i < MESA_PLAT_MAX_MAPS; i++) {
        if (plat->Maps[i].InUse && plat->Maps[i].Va == va)
            return &plat->Maps[i];
    }
    return NULL;
}

void *tp_dart_map(sep_dev_t *s, size_t size, uint64_t *iova)
{
    PMESA_PLAT       plat = MesaPlatOf(s);
    PMESA_PLAT_MAP   slot;
    PHYSICAL_ADDRESS low, high, boundary;
    PVOID            va;

    if (iova == NULL || size == 0)
        return NULL;
    *iova = 0;

    if (plat->DartMode != MesaDartModeIdentity) {
        MESA_PLAT_LOG(DPFLTR_ERROR_LEVEL,
                      "dart-sep mapping unavailable (mode %u); refusing to hand "
                      "the SEP an address it cannot translate\n",
                      (ULONG)plat->DartMode);
        return NULL;
    }

    slot = MesaPlatFindFreeMap(plat);
    if (slot == NULL)
        return NULL;

    /*
     * Physically contiguous because the identity mode equates IOVA with a
     * single physical base: a scattered allocation has no such address. The
     * SBIO OOL-out buffer is 5 MB (sep_proto.h SBIO_OOL_OUT_SIZE), so this must
     * run at PASSIVE_LEVEL early in device start, before memory fragments.
     */
    low.QuadPart = 0;
    high.QuadPart = MAXLONGLONG;
    boundary.QuadPart = 0;

    va = MmAllocateContiguousMemorySpecifyCache(size, low, high, boundary, MmCached);
    if (va == NULL) {
        MESA_PLAT_LOG(DPFLTR_ERROR_LEVEL, "contiguous alloc of %Iu bytes failed\n", size);
        return NULL;
    }
    RtlZeroMemory(va, size);

    slot->Va       = va;
    slot->Physical = MmGetPhysicalAddress(va);
    slot->Size     = size;
    slot->Owned    = TRUE;
    slot->InUse    = TRUE;

    *iova = (uint64_t)slot->Physical.QuadPart;
    MESA_PLAT_LOG(DPFLTR_INFO_LEVEL, "dart map %Iu bytes -> pa/iova %llx\n",
                  size, *iova);
    return va;
}

void tp_dart_unmap(sep_dev_t *s, void *vap, uint64_t iova, size_t size)
{
    PMESA_PLAT     plat = MesaPlatOf(s);
    PMESA_PLAT_MAP map;

    UNREFERENCED_PARAMETER(iova);
    UNREFERENCED_PARAMETER(size);

    map = MesaPlatFindMapByVa(plat, vap);
    if (map == NULL)
        return;
    if (map->Owned && map->Va != NULL)
        MmFreeContiguousMemory(map->Va);
    RtlZeroMemory(map, sizeof(*map));
}

int tp_dart_map_phys(sep_dev_t *s, uint64_t phys, size_t size, uint64_t iova)
{
    PMESA_PLAT plat = MesaPlatOf(s);

    if (plat->DartMode != MesaDartModeIdentity)
        return -EINVAL;

    /*
     * In identity mode the only IOVA a physical range can have is its own
     * address. A caller asking for a different one is asking for a translation
     * this mode cannot install, and silently mapping it elsewhere would put the
     * SEPROM's SEPFW pointer somewhere the SEPROM does not read.
     */
    if (iova != phys) {
        MESA_PLAT_LOG(DPFLTR_ERROR_LEVEL,
                      "identity dart-sep cannot map pa %llx at iova %llx\n",
                      phys, iova);
        return -EINVAL;
    }
    UNREFERENCED_PARAMETER(size);
    return 0;
}

void tp_dart_unmap_iova(sep_dev_t *s, uint64_t iova, size_t size)
{
    UNREFERENCED_PARAMETER(s);
    UNREFERENCED_PARAMETER(iova);
    UNREFERENCED_PARAMETER(size);
    /* Identity mode installs no translation, so there is none to tear down. */
}

/*
 * Windows on this hardware maps driver memory write-back coherent with device
 * DMA, so no cache maintenance is required. Kept as the explicit barriers the
 * ordering does depend on: the SEP must not observe a partially-written OOL-in
 * buffer, and we must not read an OOL-out buffer through a stale reordered load.
 */
void tp_dart_sync_for_device(sep_dev_t *s, void *vap, uint64_t iova, size_t size)
{
    UNREFERENCED_PARAMETER(s);
    UNREFERENCED_PARAMETER(vap);
    UNREFERENCED_PARAMETER(iova);
    UNREFERENCED_PARAMETER(size);
    KeMemoryBarrier();
}

void tp_dart_sync_for_cpu(sep_dev_t *s, void *vap, uint64_t iova, size_t size)
{
    UNREFERENCED_PARAMETER(s);
    UNREFERENCED_PARAMETER(vap);
    UNREFERENCED_PARAMETER(iova);
    UNREFERENCED_PARAMETER(size);
    KeMemoryBarrier();
}

int tp_read_phys(sep_dev_t *s, uint64_t phys, size_t size, void *dst)
{
    PHYSICAL_ADDRESS pa;
    PVOID            va;

    UNREFERENCED_PARAMETER(s);

    if (dst == NULL || size == 0)
        return -EINVAL;

    pa.QuadPart = (LONGLONG)phys;
    va = MmMapIoSpaceEx(pa, size, PAGE_READWRITE);
    if (va == NULL)
        return -EIO;

    RtlCopyMemory(dst, va, size);
    MmUnmapIoSpace(va, size);
    return 0;
}

/* ------------------------------------------------------------------ */
/* staged firmware regions                                             */
/* ------------------------------------------------------------------ */

int tp_get_sepfw(sep_dev_t *s, uint64_t *phys, size_t *size)
{
    PMESA_PLAT plat = MesaPlatOf(s);

    if (phys == NULL || size == NULL)
        return -EINVAL;
    if (plat->SepFwPhysical.QuadPart == 0 || plat->SepFwSize == 0) {
        MESA_PLAT_LOG(DPFLTR_ERROR_LEVEL,
                      "no SEPFW staged (SepFwPhysical/SepFwSize unset)\n");
        return -ENOENT;
    }
    *phys = (uint64_t)plat->SepFwPhysical.QuadPart;
    *size = plat->SepFwSize;
    return 0;
}

int tp_get_boot_manifest(sep_dev_t *s, const char *name, uint64_t *phys,
                         size_t *size)
{
    PMESA_PLAT plat = MesaPlatOf(s);

    if (name == NULL || phys == NULL || size == NULL)
        return -EINVAL;

    if (strcmp(name, "lpol") == 0) {
        if (plat->LpolPhysical.QuadPart == 0 || plat->LpolSize == 0)
            return -ENOENT;
        *phys = (uint64_t)plat->LpolPhysical.QuadPart;
        *size = plat->LpolSize;
        return 0;
    }
    if (strcmp(name, "ibot") == 0) {
        if (plat->IbotPhysical.QuadPart == 0 || plat->IbotSize == 0)
            return -ENOENT;
        *phys = (uint64_t)plat->IbotPhysical.QuadPart;
        *size = plat->IbotSize;
        return 0;
    }
    return -ENOENT;
}

/* ------------------------------------------------------------------ */
/* interrupt / timing                                                  */
/* ------------------------------------------------------------------ */

int tp_wait_outbox(sep_dev_t *s, uint64_t usec_timeout)
{
    uint64_t waited = 0;

    /*
     * Polled. The SEP mailbox interrupt is a real resource on the ADT side, but
     * nothing in this tree has a verified interrupt mapping for it yet, and a
     * driver that connects the wrong vector is worse than one that polls: it
     * takes the interrupt away from whoever it belongs to. Convert to a KEVENT
     * signalled from the ISR when the mapping is confirmed.
     */
    for (;;) {
        uint32_t ctrl = tp_mmio_read32(s, SEP_ASC_OUTBOX_CTRL);

        if (ctrl != 0xFFFFFFFFu && !SEP_MBOX_EMPTY(ctrl))
            return 0;
        if (waited >= usec_timeout)
            return -ETIMEDOUT;
        tp_udelay(20);
        waited += 20;
    }
}

void tp_udelay(uint64_t us)
{
    /*
     * KeStallExecutionProcessor is documented for short stalls only; long ones
     * are split so a multi-millisecond SEPROM wait does not hold the processor
     * in one uninterruptible call.
     */
    while (us > 50) {
        KeStallExecutionProcessor(50);
        us -= 50;
    }
    if (us != 0)
        KeStallExecutionProcessor((ULONG)us);
}

int tp_gpio_set(sep_dev_t *s, const char *node, uint32_t pin, int val)
{
    UNREFERENCED_PARAMETER(s);
    UNREFERENCED_PARAMETER(node);
    UNREFERENCED_PARAMETER(pin);
    UNREFERENCED_PARAMETER(val);

    /*
     * NEEDS-DRIVER. The Mesa sensor's power rail is GPIO 0xc4 on /arm-io/gpio0,
     * which belongs to ../AppleGpio, not to us. Reaching it means a cross-driver
     * interface, and it is only on the SIO sensor path — SEP boot and every SBIO
     * management op work without it — so it is left unimplemented rather than
     * poked behind another driver's back.
     */
    return -ENOSYS;
}

/* ------------------------------------------------------------------ */
/* misc                                                                */
/* ------------------------------------------------------------------ */

void tp_log(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vDbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, fmt, args);
    va_end(args);
}

int tp_rand(void *buf, size_t len)
{
    NTSTATUS status;

    if (buf == NULL || len == 0 || len > MAXULONG)
        return -EINVAL;

    status = BCryptGenRandom(NULL, (PUCHAR)buf, (ULONG)len,
                             BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return NT_SUCCESS(status) ? 0 : -EIO;
}

int tp_ct_eq(const void *a, const void *b, size_t n)
{
    const volatile unsigned char *pa = (const volatile unsigned char *)a;
    const volatile unsigned char *pb = (const volatile unsigned char *)b;
    unsigned char diff = 0;
    size_t        i;

    if (a == NULL || b == NULL)
        return 0;

    for (i = 0; i < n; i++)
        diff |= (unsigned char)(pa[i] ^ pb[i]);

    return diff == 0;
}

/* ------------------------------------------------------------------ */
/* xART blob store                                                     */
/* ------------------------------------------------------------------ */
/*
 * These are the SEP's own wrapped anti-replay blobs. The AP must hand back the
 * exact bytes it was given or the SEP cannot unwrap them, so nothing here
 * interprets, pads or re-encodes a payload. The registry is the store because
 * the blobs are small, must survive reboot, and are already only reachable by
 * SYSTEM — they are ciphertext to us either way.
 */

static NTSTATUS MesaPlatNvName(const char *key, PUNICODE_STRING out)
{
    ANSI_STRING ansi;

    if (key == NULL || key[0] == '\0')
        return STATUS_INVALID_PARAMETER;

    RtlInitAnsiString(&ansi, key);
    return RtlAnsiStringToUnicodeString(out, &ansi, TRUE);
}

int tp_nvstore_put(sep_dev_t *s, const char *key, const void *buf, size_t len)
{
    PMESA_PLAT     plat = MesaPlatOf(s);
    UNICODE_STRING name;
    NTSTATUS       status;

    if (plat->NvKey == NULL || buf == NULL || len == 0 || len > MAXULONG)
        return -EINVAL;
    if (!NT_SUCCESS(MesaPlatNvName(key, &name)))
        return -EINVAL;

    status = WdfRegistryAssignValue(plat->NvKey, &name, REG_BINARY,
                                    (ULONG)len, (PVOID)buf);
    RtlFreeUnicodeString(&name);
    return NT_SUCCESS(status) ? 0 : -EIO;
}

int tp_nvstore_get(sep_dev_t *s, const char *key, void *buf, size_t cap,
                   size_t *out_len)
{
    PMESA_PLAT     plat = MesaPlatOf(s);
    UNICODE_STRING name;
    ULONG          length = 0;
    ULONG          type = 0;
    NTSTATUS       status;

    if (plat->NvKey == NULL || buf == NULL || cap == 0 || cap > MAXULONG)
        return -EINVAL;
    if (!NT_SUCCESS(MesaPlatNvName(key, &name)))
        return -EINVAL;

    status = WdfRegistryQueryValue(plat->NvKey, &name, (ULONG)cap, buf,
                                   &length, &type);
    RtlFreeUnicodeString(&name);

    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
        return -ENOENT;
    if (!NT_SUCCESS(status))
        return (status == STATUS_BUFFER_OVERFLOW ||
                status == STATUS_BUFFER_TOO_SMALL) ? -ENOSPC : -EIO;
    if (type != REG_BINARY)
        return -EIO;

    if (out_len != NULL)
        *out_len = length;
    return 0;
}

int tp_nvstore_del(sep_dev_t *s, const char *key)
{
    PMESA_PLAT     plat = MesaPlatOf(s);
    UNICODE_STRING name;
    NTSTATUS       status;

    if (plat->NvKey == NULL)
        return -EINVAL;
    if (!NT_SUCCESS(MesaPlatNvName(key, &name)))
        return -EINVAL;

    status = WdfRegistryRemoveValue(plat->NvKey, &name);
    RtlFreeUnicodeString(&name);

    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
        return -ENOENT;
    return NT_SUCCESS(status) ? 0 : -EIO;
}

int tp_nvstore_enum(sep_dev_t *s, int (*cb)(const char *key, void *ctx), void *ctx)
{
    PMESA_PLAT plat = MesaPlatOf(s);
    HANDLE     handle;
    ULONG      index;
    int        rc = 0;
    PKEY_VALUE_BASIC_INFORMATION info;
    ULONG      infoSize = sizeof(KEY_VALUE_BASIC_INFORMATION) + 256;

    if (plat->NvKey == NULL || cb == NULL)
        return -EINVAL;

    /* WDF has no value enumeration, so drop to the WDM handle it wraps. */
    handle = WdfRegistryWdmGetHandle(plat->NvKey);
    if (handle == NULL)
        return -EIO;

    info = (PKEY_VALUE_BASIC_INFORMATION)ExAllocatePool2(POOL_FLAG_PAGED, infoSize,
                                                         MESA_PLAT_TAG);
    if (info == NULL)
        return -ENOMEM;

    for (index = 0; ; index++) {
        ULONG      returned = 0;
        NTSTATUS   status;
        ANSI_STRING ansi;
        UNICODE_STRING unicode;

        status = ZwEnumerateValueKey(handle, index, KeyValueBasicInformation,
                                     info, infoSize, &returned);
        if (status == STATUS_NO_MORE_ENTRIES)
            break;
        if (!NT_SUCCESS(status)) {
            rc = -EIO;
            break;
        }

        unicode.Buffer        = info->Name;
        unicode.Length        = (USHORT)info->NameLength;
        unicode.MaximumLength = (USHORT)info->NameLength;

        if (!NT_SUCCESS(RtlUnicodeStringToAnsiString(&ansi, &unicode, TRUE)))
            continue;

        rc = cb(ansi.Buffer, ctx);
        RtlFreeAnsiString(&ansi);
        if (rc != 0)
            break;
    }

    ExFreePoolWithTag(info, MESA_PLAT_TAG);
    return rc;
}
