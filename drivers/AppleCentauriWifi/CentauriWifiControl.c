/* SPDX-License-Identifier: MIT */
/* User-mode utility; not linked into the driver. No password on the command
 * line or in a profile file. This source has not been built or executed. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "CentauriWifiIoctl.h"

static BOOL Control(HANDLE Device, DWORD Code, PVOID In, DWORD InLength, PVOID Out, DWORD OutLength) {
    DWORD returned = 0;
    if (!DeviceIoControl(Device, Code, In, InLength, Out, OutLength, &returned, NULL)) {
        fprintf(stderr, "Driver request failed: Win32 error %lu\n", GetLastError()); return FALSE;
    }
    if (OutLength && returned != OutLength) { fputs("Unexpected driver reply size\n", stderr); return FALSE; }
    return TRUE;
}
static VOID PrintSsid(const UCHAR *Bytes, ULONG Length) {
    ULONG i;
    for (i = 0; i < Length; ++i) {
        if (Bytes[i] >= 32 && Bytes[i] < 127 && Bytes[i] != '\\') putchar(Bytes[i]);
        else printf("\\x%02x", Bytes[i]);
    }
}
static BOOL Scan(HANDLE Device, CEN_WIFI_SCAN_RESULT *Result) {
    ULONG i;
    ZeroMemory(Result, sizeof(*Result));
    if (!Control(Device, IOCTL_CEN_WIFI_SCAN, NULL, 0, Result, sizeof(*Result))) return FALSE;
    if (Result->Version != CEN_WIFI_ABI || Result->Count > CEN_BSS_LIMIT) return FALSE;
    for (i = 0; i < Result->Count; ++i) {
        CEN_WIFI_BSS *b = &Result->Entries[i];
        if (b->SsidLength > sizeof(b->Ssid)) return FALSE;
        printf("%lu: ", i); PrintSsid(b->Ssid, b->SsidLength);
        printf("  channel=%u signal=%d WPA2/CCMP=%s\n", b->Channel, b->Rssi, b->Wpa2Ccmp ? "yes" : "no");
    }
    return TRUE;
}
static BOOL Password(UCHAR Bytes[64], UCHAR *Length) {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode, read = 0, i; WCHAR text[128] = {0}; BOOL ok = FALSE;
    if (!GetConsoleMode(input, &mode)) { fputs("An interactive console is required\n", stderr); return FALSE; }
    fputs("WPA2 passphrase: ", stdout); fflush(stdout);
    if (!SetConsoleMode(input, (mode | ENABLE_LINE_INPUT) & ~ENABLE_ECHO_INPUT)) return FALSE;
    if (ReadConsoleW(input, text, (DWORD)(sizeof(text) / sizeof(text[0]) - 1), &read, NULL)) {
        while (read && (text[read - 1] == '\r' || text[read - 1] == '\n')) --read;
        if (read >= 8 && read <= 63) {
            ok = TRUE;
            for (i = 0; i < read; ++i) {
                if (text[i] < 32 || text[i] > 126) { ok = FALSE; break; }
                Bytes[i] = (UCHAR)text[i];
            }
            if (ok) *Length = (UCHAR)read;
        }
    }
    SetConsoleMode(input, mode); putchar('\n'); SecureZeroMemory(text, sizeof(text));
    if (!ok) SecureZeroMemory(Bytes, 64);
    return ok;
}
static BOOL Connect(HANDLE Device) {
    CEN_WIFI_SCAN_RESULT scan;
    CEN_WIFI_CONNECT request;
    BCRYPT_ALG_HANDLE algorithm = NULL;
    char selection[32], *end; unsigned long index;
    BOOL ok = FALSE; NTSTATUS status;
    ZeroMemory(&request, sizeof(request));
    if (!Scan(Device, &scan)) return FALSE;
    fputs("Select the network number from this scan: ", stdout); fflush(stdout);
    if (!fgets(selection, sizeof(selection), stdin)) return FALSE;
    index = strtoul(selection, &end, 10);
    if (end == selection || (*end != '\n' && *end != '\0') || index >= scan.Count || !scan.Entries[index].Wpa2Ccmp)
        return FALSE;
    request.Version = CEN_WIFI_ABI; request.SsidLength = scan.Entries[index].SsidLength;
    CopyMemory(request.Bssid, scan.Entries[index].Bssid, 6);
    CopyMemory(request.Ssid, scan.Entries[index].Ssid, request.SsidLength);
    if (!Password(request.Passphrase, &request.PassphraseLength)) goto done;
    status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA1_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (status < 0) goto done;
    status = BCryptDeriveKeyPBKDF2(algorithm, request.Passphrase, request.PassphraseLength,
        request.Ssid, request.SsidLength, 4096, request.Pmk, sizeof(request.Pmk), 0);
    if (status < 0) goto done;
    ok = Control(Device, IOCTL_CEN_WIFI_CONNECT, &request, sizeof(request), NULL, 0);
done:
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    SecureZeroMemory(&request, sizeof(request));
    if (ok) puts("Association completed. The Windows IP stack can now request DHCP.");
    return ok;
}
int main(int argc, char **argv) {
    HANDLE device; BOOL ok = FALSE;
    if(!((argc==2 && (!strcmp(argv[1],"status") || !strcmp(argv[1],"scan") ||
        !strcmp(argv[1],"connect") || !strcmp(argv[1],"disconnect"))) ||
        (argc==3 && !strcmp(argv[1],"country") && strlen(argv[2])==2))) {
        fputs("Usage: CentauriWifiControl status|scan|connect|disconnect|country XX\n",stderr);return 2;
    }
    device = CreateFileW(L"\\\\.\\AppleCentauriWifi", GENERIC_READ | GENERIC_WRITE,
        0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (device == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "Cannot open the driver: Win32 error %lu\n", GetLastError()); return 1;
    }
    if (!strcmp(argv[1], "status")) {
        CEN_WIFI_STATUS status;
        ok = Control(device, IOCTL_CEN_WIFI_STATUS, NULL, 0, &status, sizeof(status));
        if (ok && status.Version != CEN_WIFI_ABI) ok = FALSE;
        if (ok) printf("ready=%lu connected=%lu faulted=%lu last=0x%08lx TX=%lu/%lu failed=%lu RX=%lu dropped=%lu\n",
            status.Ready, status.Connected, status.Faulted, (ULONG)status.LastStatus,
            status.TxSubmitted, status.TxCompleted, status.TxFailed, status.RxDelivered, status.RxDropped);
        if(ok) {
            if(status.CountryConfigured)printf("country=%c%c\n",status.Country[0],status.Country[1]);
            else puts("country=unset");
        }
    } else if(!strcmp(argv[1],"country")) {
        UCHAR country[2]={(UCHAR)argv[2][0],(UCHAR)argv[2][1]};
        ok=Control(device,IOCTL_CEN_WIFI_SET_COUNTRY,country,sizeof(country),NULL,0);
    } else if (!strcmp(argv[1], "scan")) {
        CEN_WIFI_SCAN_RESULT scan; ok = Scan(device, &scan);
    } else if (!strcmp(argv[1], "connect")) ok = Connect(device);
    else ok = Control(device, IOCTL_CEN_WIFI_DISCONNECT, NULL, 0, NULL, 0);
    CloseHandle(device); return ok ? 0 : 1;
}
