/* SPDX-License-Identifier: MIT
 * Native Windows ARM64 diagnostic client, no installation side effects. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <setupapi.h>
#include <shellapi.h>
#include <winioctl.h>

#include "../drivers/AppleCpuFreq/AppleCpuFreqIoctl.h"

/* No CRT dependency: the SDK import libraries are sufficient to build this
 * diagnostic on the existing macOS clang/lld cross toolchain. */
#pragma function(memcpy, memset)
void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *dst = d;
    const unsigned char *src = s;
    while (n--)
        *dst++ = *src++;
    return d;
}
void *memset(void *d, int v, size_t n)
{
    unsigned char *dst = d;
    while (n--)
        *dst++ = (unsigned char)v;
    return d;
}
static BOOL output_failed;
static void text(const char *s)
{
    DWORD n = 0;
    if (output_failed)
        return;
    while (s[n])
        ++n;
    while (n != 0)
    {
        DWORD done = 0;
        if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, n, &done, NULL) || done == 0 || done > n)
        {
            output_failed = TRUE;
            return;
        }
        s += done;
        n -= done;
    }
}
static void number(uint64_t v)
{
    char s[24];
    unsigned i = sizeof(s) - 1;
    s[i] = 0;
    do
    {
        s[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    text(s + i);
}
static int equal(const wchar_t *a, const wchar_t *b)
{
    while (*a && *a == *b)
    {
        ++a;
        ++b;
    }
    return *a == *b;
}
static int parse(const wchar_t *s, unsigned *v)
{
    unsigned n = 0;
    if (!*s)
        return 0;
    while (*s)
    {
        if (*s < L'0' || *s > L'9' || n > 100)
            return 0;
        n = n * 10 + (unsigned)(*s++ - L'0');
    }
    *v = n;
    return 1;
}
static void error(const char *stage, DWORD code)
{
    text("{\"error\":\"");
    text(stage);
    text("\",\"win32\":");
    number(code);
    text("}\n");
}
static int valid_query(const APPLE_CPUFREQ_QUERY_RESULT *q, DWORD bytes)
{
    unsigned c;
    if (bytes != sizeof(*q) || q->Version != APPLE_CPUFREQ_ABI_VERSION || q->Size != sizeof(*q) ||
        q->ClusterCount != 2 || q->Flags != APPLE_CPUFREQ_FLAG_COMMANDED_ONLY)
        return 0;
    for (c = 0; c < 2; ++c)
    {
        const APPLE_CPUFREQ_CLUSTER_INFO *p = &q->Clusters[c];
        if (p->OppCount != (c ? 10u : 2u) || p->CurrentLevel == 0 || p->CurrentLevel > p->OppCount ||
            p->Reserved != 0 || p->CurrentKHz != p->OppKHz[p->CurrentLevel - 1])
            return 0;
    }
    return 1;
}
static void show_query(const char *phase, const APPLE_CPUFREQ_QUERY_RESULT *q)
{
    unsigned c, i;
    text("{\"phase\":\"");
    text(phase);
    text("\",\"commanded_only\":true,\"clusters\":[");
    for (c = 0; c < 2; ++c)
    {
        const APPLE_CPUFREQ_CLUSTER_INFO *p = &q->Clusters[c];
        if (c)
            text(",");
        text("{\"id\":");
        number(c);
        text(" ,\"boot_level\":");
        number(p->BootLevel);
        text(",\"level\":");
        number(p->CurrentLevel);
        text(",\"commanded_khz\":");
        number(p->CurrentKHz);
        text(",\"ceiling_khz\":");
        number(p->CeilingKHz);
        text(",\"command\":");
        number(p->Command);
        text(",\"flags\":");
        number(p->Flags);
        text(",\"opp_khz\":[");
        for (i = 0; i < p->OppCount; ++i)
        {
            if (i)
                text(",");
            number(p->OppKHz[i]);
        }
        text("]}");
    }
    text("]}\n");
}

static uint64_t topology_le(const unsigned char *p, unsigned size)
{
    uint64_t result = 0;
    unsigned i;
    for (i = 0; i < size; ++i)
        result |= (uint64_t)p[i] << (8 * i);
    return result;
}
static int topology_uid(uint64_t mpidr, unsigned *uid)
{
    if (mpidr <= 5) { *uid = (unsigned)mpidr; return 1; }
    if (mpidr >= 0x10100 && mpidr <= 0x10103) { *uid = 6 + (unsigned)(mpidr - 0x10100); return 1; }
    return 0;
}
static int show_topology(HANDLE device)
{
    APPLE_CPUFREQ_TOPOLOGY_RESULT snapshot;
    static unsigned char madt[4096];
    uint64_t tableMpidr[APPLE_CPUFREQ_TOPOLOGY_COUNT];
    unsigned tableUid[APPLE_CPUFREQ_TOPOLOGY_COUNT], joinedUid[APPLE_CPUFREQ_TOPOLOGY_COUNT];
    DWORD bytes = 0, length;
    unsigned i, j, offset, count = 0, checksum = 0;
    if (!DeviceIoControl(device, IOCTL_APPLE_CPUFREQ_TOPOLOGY, NULL, 0, &snapshot, sizeof(snapshot), &bytes, NULL))
    { error("topology snapshot", GetLastError()); return 0; }
    if (bytes != sizeof(snapshot) || snapshot.Version != APPLE_CPUFREQ_ABI_VERSION ||
        snapshot.Size != sizeof(snapshot) || snapshot.Count != APPLE_CPUFREQ_TOPOLOGY_COUNT || snapshot.Reserved != 0)
        goto InvalidSnapshot;
    for (i = 0; i < snapshot.Count; ++i)
    {
        const APPLE_CPUFREQ_PROCESSOR_ID *p = &snapshot.Cpu[i];
        if (p->Reserved != 0 || p->Group >= 0xffff || p->Number >= 64 || p->Index >= snapshot.Count)
            goto InvalidSnapshot;
        for (j = 0; j < i; ++j)
            if (p->Index == snapshot.Cpu[j].Index ||
                (p->Group == snapshot.Cpu[j].Group && p->Number == snapshot.Cpu[j].Number) ||
                (p->Mpidr & APPLE_CPUFREQ_MPIDR_AFFINITY_MASK) ==
                    (snapshot.Cpu[j].Mpidr & APPLE_CPUFREQ_MPIDR_AFFINITY_MASK))
                goto InvalidSnapshot;
    }
    /* Provider 'ACPI'; table ID is little-endian bytes 'APIC'. */
    length = GetSystemFirmwareTable(0x41435049u, 0x43495041u, NULL, 0);
    if (length < 44 || length > sizeof(madt) ||
        GetSystemFirmwareTable(0x41435049u, 0x43495041u, madt, length) != length)
        goto InvalidMadt;
    if (madt[0] != 'A' || madt[1] != 'P' || madt[2] != 'I' || madt[3] != 'C' || topology_le(madt + 4, 4) != length)
        goto InvalidMadt;
    for (i = 0; i < length; ++i) checksum += madt[i];
    if ((checksum & 255) != 0) goto InvalidMadt;
    for (offset = 44; offset < length; offset += madt[offset + 1])
    {
        unsigned entryLength;
        if (length - offset < 2) goto InvalidMadt;
        entryLength = madt[offset + 1];
        if (entryLength < 2 || entryLength > length - offset) goto InvalidMadt;
        if (madt[offset] != 11) continue;
        if (entryLength < 80 || count >= APPLE_CPUFREQ_TOPOLOGY_COUNT || !(topology_le(madt + offset + 12, 4) & 1))
            goto InvalidMadt;
        tableMpidr[count] = topology_le(madt + offset + 68, 8) & APPLE_CPUFREQ_MPIDR_AFFINITY_MASK;
        tableUid[count] = (unsigned)topology_le(madt + offset + 8, 4);
        if (!topology_uid(tableMpidr[count], &i) || tableUid[count] != i) goto InvalidMadt;
        for (j = 0; j < count; ++j)
            if (tableMpidr[j] == tableMpidr[count] || tableUid[j] == tableUid[count]) goto InvalidMadt;
        ++count;
    }
    if (count != APPLE_CPUFREQ_TOPOLOGY_COUNT) goto InvalidMadt;
    for (i = 0; i < snapshot.Count; ++i)
    {
        uint64_t mpidr = snapshot.Cpu[i].Mpidr & APPLE_CPUFREQ_MPIDR_AFFINITY_MASK;
        for (j = 0; j < count; ++j) if (tableMpidr[j] == mpidr) break;
        if (j == count) goto InvalidMadt;
        joinedUid[i] = tableUid[j];
    }
    /* Publish only after the entire snapshot and live-table join is validated. */
    text("{\"phase\":\"topology\",\"read_only\":true,\"madt_length\":"); number(length);
    text(",\"madt_hex\":\"");
    for (i = 0; i < length; ++i)
    {
        static const char digits[] = "0123456789abcdef";
        char hex[3] = {digits[madt[i] >> 4], digits[madt[i] & 15], 0};
        text(hex);
    }
    text("\",\"processors\":[");
    for (i = 0; i < snapshot.Count; ++i)
    {
        const APPLE_CPUFREQ_PROCESSOR_ID *p = &snapshot.Cpu[i];
        if (i) text(",");
        text("{\"group\":"); number(p->Group); text(",\"number\":"); number(p->Number);
        text(",\"index\":"); number(p->Index); text(",\"mpidr_raw\":"); number(p->Mpidr);
        text(",\"mpidr\":"); number(p->Mpidr & APPLE_CPUFREQ_MPIDR_AFFINITY_MASK);
        text(",\"uid\":"); number(joinedUid[i]); text("}");
    }
    text("]}\n");
    return !output_failed;
InvalidSnapshot:
    error("topology ABI or processor identity", ERROR_INVALID_DATA); return 0;
InvalidMadt:
    error("live MADT validation or MPIDR join", ERROR_INVALID_DATA); return 0;
}

void mainCRTStartup(void)
{
    output_failed = FALSE;
    int argc, code = 1;
    unsigned cluster = 0, level = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    HDEVINFO list = INVALID_HANDLE_VALUE;
    HANDLE device = INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA first, second;
    static union {
        ULONGLONG align;
        unsigned char bytes[4096];
    } detail;
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W path = (void *)detail.bytes;
    APPLE_CPUFREQ_QUERY_RESULT before, after;
    DWORD required = 0, bytes = 0;
    BOOL result, topology = FALSE;
    if (!argv)
    {
        error("arguments", GetLastError());
        goto Done;
    }
    topology = argc == 2 && equal(argv[1], L"topology");
    if (argc != 1 && !topology && !(argc == 4 && equal(argv[1], L"set") && parse(argv[2], &cluster) &&
                       parse(argv[3], &level) && cluster < 2 && level > 0 && level <= 19))
    {
        error("usage: cpufreq-control.exe [topology | set <0=E|1=P> <level>]", ERROR_INVALID_PARAMETER);
        goto Done;
    }
    list = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_APPLE_CPUFREQ, NULL, NULL,
                                DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (list == INVALID_HANDLE_VALUE)
    {
        error("enumeration", GetLastError());
        goto Done;
    }
    memset(&first, 0, sizeof(first));
    first.cbSize = sizeof(first);
    if (!SetupDiEnumDeviceInterfaces(list, NULL, &GUID_DEVINTERFACE_APPLE_CPUFREQ, 0, &first))
    {
        error("no admitted AURA8142 device", GetLastError());
        goto Done;
    }
    memset(&second, 0, sizeof(second));
    second.cbSize = sizeof(second);
    if (SetupDiEnumDeviceInterfaces(list, NULL, &GUID_DEVINTERFACE_APPLE_CPUFREQ, 1, &second) ||
        GetLastError() != ERROR_NO_MORE_ITEMS)
    {
        error("ambiguous interface set", ERROR_DUP_NAME);
        goto Done;
    }
    result = SetupDiGetDeviceInterfaceDetailW(list, &first, NULL, 0, &required, NULL);
    if (result || GetLastError() != ERROR_INSUFFICIENT_BUFFER || required > sizeof(detail) ||
        required < sizeof(*path))
    {
        error("interface path size", ERROR_INVALID_DATA);
        goto Done;
    }
    memset(&detail, 0, sizeof(detail));
    path->cbSize = sizeof(*path);
    if (!SetupDiGetDeviceInterfaceDetailW(list, &first, path, sizeof(detail), NULL, NULL))
    {
        error("interface path", GetLastError());
        goto Done;
    }
    device = CreateFileW(path->DevicePath, topology ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE), FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, OPEN_EXISTING, 0, NULL);
    if (device == INVALID_HANDLE_VALUE)
    {
        error("open (administrator required)", GetLastError());
        goto Done;
    }
    if (topology)
    {
        code = show_topology(device) ? 0 : 1;
        goto Done;
    }
    if (!DeviceIoControl(device, IOCTL_APPLE_CPUFREQ_QUERY, NULL, 0, &before, sizeof(before), &bytes, NULL))
    {
        error("query before", GetLastError());
        goto Done;
    }
    if (!valid_query(&before, bytes))
    {
        error("query ABI", ERROR_INVALID_DATA);
        goto Done;
    }
    show_query("before", &before);
    if (output_failed)
        goto Done;
    if (argc == 4)
    {
        APPLE_CPUFREQ_SET_REQUEST request = {1, sizeof(request), cluster, level, {0, 0}};
        APPLE_CPUFREQ_SET_RESULT reply;
        const APPLE_CPUFREQ_CLUSTER_INFO *p = &before.Clusters[cluster];
        if ((p->Flags & APPLE_CPUFREQ_FLAG_FAULTED) || level > p->OppCount ||
            p->OppKHz[level - 1] > p->CeilingKHz)
        {
            error("state outside admitted ceiling or faulted cluster", ERROR_ACCESS_DENIED);
            goto Done;
        }
        if (!DeviceIoControl(device, IOCTL_APPLE_CPUFREQ_SET, &request, sizeof(request), &reply,
                             sizeof(reply), &bytes, NULL))
        {
            error("set (not retried)", GetLastError());
            goto Done;
        }
        if (bytes != sizeof(reply) || reply.Version != 1 || reply.Size != sizeof(reply) ||
            reply.Cluster != cluster || reply.Level != level ||
            !(reply.Flags & APPLE_CPUFREQ_FLAG_COMMANDED_ONLY))
        {
            error("set ABI", ERROR_INVALID_DATA);
            goto Done;
        }
        text("{\"phase\":\"set\",\"cluster\":");
        number(cluster);
        text(",\"level\":");
        number(level);
        text(",\"before\":");
        number(reply.Before);
        text(",\"after\":");
        number(reply.After);
        text(",\"poll_reads\":");
        number(reply.PollReads);
        text(",\"flags\":");
        number(reply.Flags);
        text("}\n");
        if (output_failed)
            goto Done;
        if (!DeviceIoControl(device, IOCTL_APPLE_CPUFREQ_QUERY, NULL, 0, &after, sizeof(after), &bytes, NULL))
        {
            error("query after", GetLastError());
            goto Done;
        }
        if (!valid_query(&after, bytes) || after.Clusters[cluster].CurrentLevel != level)
        {
            error("command echo changed", ERROR_INVALID_DATA);
            goto Done;
        }
        show_query("after", &after);
    }
    code = 0;
Done:
    if (device != INVALID_HANDLE_VALUE)
        CloseHandle(device);
    if (list != INVALID_HANDLE_VALUE)
        SetupDiDestroyDeviceInfoList(list);
    if (argv)
        LocalFree(argv);
    if (output_failed)
        code = 1;
    ExitProcess((UINT)code);
}
