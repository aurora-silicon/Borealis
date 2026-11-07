/* SPDX-License-Identifier: MIT
 * Execute the verbatim production PrepareHardware admission boundary.
 * See docs/j813-n1-resource-admission.md for the pre-change failure model.
 * The host descriptor ABI is a model; the native build checks the WDK ABI. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/AppleCentauriCommon/CentauriPlatformCore.h"
#include "../../drivers/AppleCentauriCommon/CentauriPcieCore.h"

typedef uint32_t ULONG;
typedef uint64_t UINT64;
typedef int32_t NTSTATUS;
typedef struct { int64_t QuadPart; } PHYSICAL_ADDRESS;
typedef struct {
    uint8_t Type, ShareDisposition;
    uint16_t Flags;
    union {
        struct { PHYSICAL_ADDRESS Start; ULONG Length; } Memory;
        uint32_t DevicePrivate[4];
    } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct {
    CM_PARTIAL_RESOURCE_DESCRIPTOR d[25];
    ULONG count;
    int null_index;
} RESOURCE_LIST, *WDFCMRESLIST;
typedef struct {
    int ResourcesHeld, Closing;
    void *Mapped[5], *Lock, *Firmware;
    ULONG FirmwareLength;
    struct cen_pcie Pcie;
    unsigned Provider;
} BUS_CONTEXT, *WDFDEVICE;
#define BusContext(d) (d)
#define TRUE 1
#define NT_SUCCESS(s) ((s) >= 0)
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xc0000182)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009a)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xc0000483)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define CmResourceTypeMemory 3
#define CmResourceTypeDevicePrivate 129
#define CmResourceShareDeviceExclusive 1
#define CM_RESOURCE_MEMORY_READ_WRITE 0
#define PAGE_READWRITE 4
#define PAGE_NOCACHE 0x200

static unsigned firmware, maps, references, unmaps, count_reads, descriptor_reads;
static const char *scenario;
static void event(const char *name) {
    printf("{\"case\":\"%s\",\"event\":\"%s\"}\n", scenario, name);
}
static ULONG WdfCmResourceListGetCount(WDFCMRESLIST r) { ++count_reads; return r->count; }
static PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(WDFCMRESLIST r, ULONG i) {
    ++descriptor_reads;
    assert(i < r->count && i < 25);
    return i == (ULONG)r->null_index ? NULL : &r->d[i];
}
static NTSTATUS LoadFirmware(BUS_CONTEXT *b) {
    (void)b; ++firmware; event("firmware-boundary"); return STATUS_OBJECT_NAME_NOT_FOUND;
}
static void Unmap(BUS_CONTEXT *b) { (void)b; ++unmaps; event("cleanup"); }
static void *MmMapIoSpaceEx(PHYSICAL_ADDRESS p, ULONG n, ULONG f) {
    (void)p; (void)n; (void)f; ++maps; abort();
}
static void WdfObjectReference(WDFDEVICE d) { (void)d; ++references; abort(); }
/* These dependencies must never execute in an admission-boundary replay. */
static int ReadPcie(void *c, enum cen_pcie_space s, unsigned f, uint32_t o, unsigned w, uint32_t *v) {
    (void)c; (void)s; (void)f; (void)o; (void)w; (void)v; abort();
}
static int WritePcie(void *c, enum cen_pcie_space s, unsigned f, uint32_t o, unsigned w, uint32_t v) {
    (void)c; (void)s; (void)f; (void)o; (void)w; (void)v; abort();
}
static void DelayUs(void *c, unsigned n) { (void)c; (void)n; abort(); }
static int Allocate(void *c, size_t n, struct cen_memory *m) { (void)c; (void)n; (void)m; abort(); }
static void Free(void *c, struct cen_memory *m) { (void)c; (void)m; abort(); }
static int ReadCore(void *c, enum cen_space s, unsigned f, uint32_t o, uint32_t *v) {
    (void)c; (void)s; (void)f; (void)o; (void)v; abort();
}
static int WriteCore(void *c, enum cen_space s, unsigned f, uint32_t o, uint32_t v) {
    (void)c; (void)s; (void)f; (void)o; (void)v; abort();
}
static int Barrier(void *c) { (void)c; abort(); }
static void DelayMs(void *c, unsigned n) { (void)c; (void)n; abort(); }
static int Quiet(void *c, int f) { (void)c; (void)f; abort(); }
static int PrepareRadio(void *c, unsigned f, uint64_t a) { (void)c; (void)f; (void)a; abort(); }
static int Cycle(void *c) { (void)c; abort(); }
static int Authenticate(void *c, const void *p, size_t n) { (void)c; (void)p; (void)n; abort(); }
int cen_pcie_init(struct cen_pcie *p, const struct cen_pcie_io *i) { (void)p; (void)i; abort(); }
static int MapBar(BUS_CONTEXT *b, unsigned f) { (void)b; (void)f; abort(); }
static NTSTATUS CenPlatformProviderInitialize(unsigned *p, WDFDEVICE d, void *l,
                                             const struct cen_host *h, const struct cen_config *c) {
    (void)p; (void)d; (void)l; (void)h; (void)c; abort();
}
static NTSTATUS CenPlatformProviderBoot(unsigned *p, void *f, ULONG n) { (void)p; (void)f; (void)n; abort(); }
static NTSTATUS MakeChildren(BUS_CONTEXT *b) { (void)b; abort(); }

#include "bus-prepare-production.inc"

/* Independent expected ownership contract; do not initialize fixtures from
 * production Bases/Sizes, otherwise an accidental resource change could pass. */
static const uint64_t expected_base[6] = {
    0x1cb0000000, 0x488000000, 0x488028000, 0x48f010000, 0x39a000300, 0xb80000000
};
static const uint32_t expected_size[6] = {0x200000, 0x20000, 0x4000, 0x1000, 4, 0x600000};
static RESOURCE_LIST raw, translated;
static BUS_CONTEXT bus;
static unsigned cases, failures;
static void fresh(void) {
    memset(&raw, 0, sizeof(raw)); memset(&bus, 0, sizeof(bus));
    raw.count = 6; raw.null_index = -1;
    for (unsigned i = 0; i < 6; ++i) {
        raw.d[i].Type = CmResourceTypeMemory;
        raw.d[i].ShareDisposition = CmResourceShareDeviceExclusive;
        raw.d[i].Flags = CM_RESOURCE_MEMORY_READ_WRITE;
        raw.d[i].u.Memory.Start.QuadPart = (int64_t)expected_base[i];
        raw.d[i].u.Memory.Length = expected_size[i];
    }
    translated = raw;
}
static void private_descriptor(CM_PARTIAL_RESOURCE_DESCRIPTOR *d, unsigned seed) {
    memset(d, (int)seed, sizeof(*d));
    d->Type = CmResourceTypeDevicePrivate;
}
static void insert_private(RESOURCE_LIST *r, unsigned index, unsigned seed) {
    assert(r->count < 25 && index <= r->count);
    memmove(&r->d[index + 1], &r->d[index], (r->count - index) * sizeof(r->d[0]));
    private_descriptor(&r->d[index], seed); ++r->count;
}
static void run(const char *name, NTSTATUS expected, unsigned expected_firmware) {
    scenario = name; firmware = maps = references = unmaps = count_reads = descriptor_reads = 0;
    NTSTATUS actual = BusPrepare(&bus, &raw, &translated);
    int passed = actual == expected && firmware == expected_firmware && !maps && !references &&
                 unmaps == expected_firmware &&
                 (expected != STATUS_INVALID_DEVICE_STATE || (!count_reads && !descriptor_reads));
    ++cases; if (!passed) ++failures;
    printf("{\"case\":\"%s\",\"event\":\"%s\",\"status\":%u,\"expected_status\":%u,"
           "\"firmware_calls\":%u,\"maps\":%u,\"references\":%u,\"cleanup_calls\":%u,"
           "\"count_reads\":%u,\"descriptor_reads\":%u}\n", name, passed ? "pass" : "fail",
           (uint32_t)actual, (uint32_t)expected, firmware, maps, references, unmaps, count_reads, descriptor_reads);
}
static void reject(const char *name) { run(name, STATUS_DEVICE_CONFIGURATION_ERROR, 0); }
static void admit(const char *name) { run(name, STATUS_OBJECT_NAME_NOT_FOUND, 1); }

int main(void) {
    char name[96];
    fresh(); admit("six-exact-memory-ranges");
    fresh(); bus.ResourcesHeld = 1; run("owner-already-held", STATUS_INVALID_DEVICE_STATE, 0);
    fresh(); bus.Closing = 1; run("owner-closing", STATUS_INVALID_DEVICE_STATE, 0);
    for (unsigned i = 0; i <= 6; ++i) {
        fresh(); insert_private(&raw, i, 0xa5); insert_private(&translated, i, 0x5a);
        snprintf(name, sizeof(name), "opaque-metadata-at-%u", i); admit(name);
    }
    fresh();
    for (unsigned i = 0; i < 6; ++i) {
        insert_private(&raw, i * 2 + 1, 0xa5 + i);
        insert_private(&translated, i * 2 + 1, 0x5a + i);
    }
    admit("windows-interleaved-private-metadata");
    fresh();
    for (unsigned i = 0; i < 18; ++i) {
        insert_private(&raw, i, i + 1); insert_private(&translated, i, i + 127);
    }
    admit("maximum-24-descriptors");
    insert_private(&raw, 24, 17); insert_private(&translated, 24, 43);
    reject("over-limit-25-descriptors");
    fresh(); raw.count = translated.count = 0; reject("empty-lists");
    fresh(); raw.count = translated.count = 5; reject("too-few-descriptors");
    fresh(); raw.count = 5; reject("raw-count-mismatch");
    fresh(); translated.count = 5; reject("translated-count-mismatch");
    fresh(); raw.count = translated.count = UINT32_MAX; reject("unbounded-count");
    fresh();
    for (unsigned i = 0; i < 6; ++i) {
        private_descriptor(&raw.d[i], 0x31); private_descriptor(&translated.d[i], 0x91);
    }
    reject("all-private-no-memory");
    for (unsigned range = 0; range < 6; ++range) {
        /* Distinct memory orderings cannot change the six-range identity. */
        fresh();
        for (unsigned i = 0; i < 6; ++i) translated.d[i] = raw.d[(i + range) % 6];
        raw = translated; snprintf(name, sizeof(name), "memory-rotation-%u", range); admit(name);
        for (unsigned mutation = 0; mutation < 18; ++mutation) {
            fresh();
            switch (mutation) {
            case 0: raw.null_index = (int)range; break;
            case 1: translated.null_index = (int)range; break;
            case 2: raw.d[range].Type = 1; break;
            case 3: translated.d[range].Type = 1; break;
            case 4: raw.d[range].Type = translated.d[range].Type = 1; break;
            case 5: raw.d[range].u.Memory.Start.QuadPart += 4; break;
            case 6: translated.d[range].u.Memory.Start.QuadPart += 4; break;
            case 7: raw.d[range].u.Memory.Length += 4; break;
            case 8: translated.d[range].u.Memory.Length += 4; break;
            case 9: raw.d[range].ShareDisposition = 3; break;
            case 10: translated.d[range].ShareDisposition = 3; break;
            case 11: raw.d[range].Flags = 1; break;
            case 12: translated.d[range].Flags = 1; break;
            case 13: raw.d[range].u.Memory.Start.QuadPart += 4; translated = raw; break;
            case 14: raw.d[range].u.Memory.Length += 4; translated = raw; break;
            case 15: raw.d[range] = raw.d[(range + 1) % 6]; translated = raw; break;
            case 16: private_descriptor(&raw.d[range], 0xa5); translated = raw; break;
            case 17: raw.d[range].Type = translated.d[range].Type = 7; break;
            }
            snprintf(name, sizeof(name), "range-%u-reject-mutation-%u", range, mutation); reject(name);
        }
        /* No unsupported protection bit may be accepted on either side. */
        for (unsigned bit = 0; bit < 16; ++bit) {
            fresh(); raw.d[range].Flags = translated.d[range].Flags = (uint16_t)(1u << bit);
            snprintf(name, sizeof(name), "range-%u-reject-protection-bit-%u", range, bit); reject(name);
        }
    }
    printf("{\"result\":\"%s\",\"cases\":%u,\"failures\":%u,\"hardware_accessed\":false}\n",
           failures ? "failed" : "passed", cases, failures);
    return failures ? 1 : 0;
}
