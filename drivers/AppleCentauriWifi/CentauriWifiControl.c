/* SPDX-License-Identifier: MIT */
/* User-mode utility; not linked into the driver. No password on the command
 * line or in a profile file. Uses only the Windows user-mode SDK. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <shellapi.h>
#include "CentauriWifiIoctl.h"
static BOOL OutputFailed;
static HANDLE PasswordInput;
static DWORD PasswordMode;
static volatile LONG RestorePasswordMode;
static VOID Text(const char *Value) {
    DWORD length = 0, written;
    while (Value[length]) ++length;
    while (length) {
        if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), Value, length, &written, NULL) ||
            !written || written > length) { OutputFailed = TRUE; return; }
        Value += written; length -= written;
    }
}
static VOID Number(ULONG Value, ULONG Radix) {
    char text[33]; ULONG pos = 32; text[pos] = 0;
    do { text[--pos] = "0123456789abcdef"[Value % Radix]; Value /= Radix; } while (Value);
    Text(text + pos);
}
static BOOL Line(WCHAR *Buffer, DWORD Capacity, DWORD *Length) {
    DWORD mode, length = 0; HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    if (!GetConsoleMode(input, &mode) || !(mode & ENABLE_LINE_INPUT)) return FALSE;
    if (!ReadConsoleW(input, Buffer, Capacity, &length, NULL) || !length || length >= Capacity ||
        Buffer[length - 1] != L'\n') return FALSE;
    while (length && (Buffer[length - 1] == L'\r' || Buffer[length - 1] == L'\n')) --length;
    *Length = length; return TRUE;
}
static BOOL WINAPI RestoreConsole(DWORD Event) {
    UNREFERENCED_PARAMETER(Event);
    if (InterlockedExchange(&RestorePasswordMode, 0)) SetConsoleMode(PasswordInput, PasswordMode);
    return FALSE;
}

static BOOL Control(HANDLE Device, DWORD Code, PVOID In, DWORD InLength, PVOID Out, DWORD OutLength) {
    DWORD returned = 0;
    if (!DeviceIoControl(Device, Code, In, InLength, Out, OutLength, &returned, NULL)) {
        DWORD error = GetLastError(); Text("Driver request failed: Win32 error "); Number(error, 10); Text("\n"); return FALSE;
    }
    if (returned != OutLength) { Text("Unexpected driver reply size\n"); return FALSE; }
    return TRUE;
}
static VOID PrintSsid(const UCHAR *Bytes, ULONG Length) {
    ULONG i;
    for (i = 0; i < Length; ++i) {
        char text[5] = {0};
        if (Bytes[i] >= 32 && Bytes[i] < 127 && Bytes[i] != '\\') text[0] = (char)Bytes[i];
        else { text[0] = '\\'; text[1] = 'x'; text[2] = "0123456789abcdef"[Bytes[i] >> 4]; text[3] = "0123456789abcdef"[Bytes[i] & 15]; }
        Text(text);
    }
}
static BOOL Scan(HANDLE Device, CEN_WIFI_SCAN_RESULT *Result) {
    ULONG i;
    ZeroMemory(Result, sizeof(*Result));
    if (!Control(Device, IOCTL_CEN_WIFI_SCAN, NULL, 0, Result, sizeof(*Result))) return FALSE;
    if (Result->Version != CEN_WIFI_ABI || Result->Count > CEN_BSS_LIMIT) return FALSE;
    for (i = 0; i < Result->Count; ++i)
        if (Result->Entries[i].SsidLength > 32 || Result->Entries[i].Band > 1) return FALSE;
    for (i = 0; i < Result->Count; ++i) {
        CEN_WIFI_BSS *b = &Result->Entries[i];
        if (b->SsidLength > sizeof(b->Ssid)) return FALSE;
        Number(i, 10); Text(": "); PrintSsid(b->Ssid, b->SsidLength);
        Text(" channel="); Number(b->Channel, 10); Text(" signal=");
        if (b->Rssi < 0) { Text("-"); Number((ULONG)-(LONG)b->Rssi, 10); } else Number((ULONG)b->Rssi, 10);
        Text(b->Wpa2Ccmp ? " WPA2/CCMP=yes\n" : " WPA2/CCMP=no\n");
    }
    return !OutputFailed;
}
static BOOL Password(UCHAR Bytes[64], UCHAR *Length) {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode, read = 0, i; WCHAR text[128] = {0}; BOOL ok = FALSE;
    if (!GetConsoleMode(input, &mode)) { Text("An interactive console is required\n"); return FALSE; }
    PasswordInput = input; PasswordMode = mode;
    if (!SetConsoleCtrlHandler(RestoreConsole, TRUE)) return FALSE;
    InterlockedExchange(&RestorePasswordMode, 1);
    if (!SetConsoleMode(input, (mode | ENABLE_LINE_INPUT) & ~ENABLE_ECHO_INPUT)) goto done;
    Text("WPA2 passphrase: ");
    if (!OutputFailed && Line(text, (DWORD)(sizeof(text) / sizeof(text[0])), &read)) {
        if (read >= 8 && read <= 63) {
            ok = TRUE;
            for (i = 0; i < read; ++i) {
                if (text[i] < 32 || text[i] > 126) { ok = FALSE; break; }
                Bytes[i] = (UCHAR)text[i];
            }
            if (ok) *Length = (UCHAR)read;
        }
    }
done:
    if (InterlockedExchange(&RestorePasswordMode, 0) && !SetConsoleMode(input, mode)) ok = FALSE;
    SetConsoleCtrlHandler(RestoreConsole, FALSE); Text("\n"); SecureZeroMemory(text, sizeof(text));
    if (!ok) SecureZeroMemory(Bytes, 64);
    return ok;
}
static BOOL Connect(HANDLE Device) {
    CEN_WIFI_SCAN_RESULT scan;
    CEN_WIFI_CONNECT request;
    BCRYPT_ALG_HANDLE algorithm = NULL;
    WCHAR selection[16] = {0}; DWORD length = 0, i; ULONG index = 0;
    BOOL ok = FALSE; NTSTATUS status;
    ZeroMemory(&request, sizeof(request));
    if (!Scan(Device, &scan)) return FALSE;
    Text("Select the network number from this scan: ");
    if (OutputFailed || !Line(selection, 16, &length) || !length || length > 2) return FALSE;
    for (i = 0; i < length; ++i) {
        if (selection[i] < L'0' || selection[i] > L'9') return FALSE;
        index = index * 10 + (ULONG)(selection[i] - L'0');
    }
    if (index >= scan.Count || !scan.Entries[index].Wpa2Ccmp) return FALSE;
    request.Version = CEN_WIFI_ABI; request.SsidLength = scan.Entries[index].SsidLength;
    CopyMemory(request.Bssid, scan.Entries[index].Bssid, 6);
    CopyMemory(request.Ssid, scan.Entries[index].Ssid, request.SsidLength);
    if (!Password(request.Passphrase, &request.PassphraseLength)) goto done;
    status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA1_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (status < 0 || OutputFailed) goto done;
    status = BCryptDeriveKeyPBKDF2(algorithm, request.Passphrase, request.PassphraseLength,
        request.Ssid, request.SsidLength, 4096, request.Pmk, sizeof(request.Pmk), 0);
    if (status < 0) goto done;
    ok = Control(Device, IOCTL_CEN_WIFI_CONNECT, &request, sizeof(request), NULL, 0);
done:
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    SecureZeroMemory(&request, sizeof(request));
    if (ok) Text("Association completed. DHCP and network traffic still require verification.\n");
    return ok && !OutputFailed;
}
int main(int argc, char **argv) {
    HANDLE device; BOOL ok = FALSE;
    if (argc != 2 || (lstrcmpA(argv[1], "status") && lstrcmpA(argv[1], "scan") &&
        lstrcmpA(argv[1], "connect") && lstrcmpA(argv[1], "disconnect"))) {
        Text("Usage: CentauriWifiControl status|scan|connect|disconnect\n"); return 2;
    }
    device = CreateFileW(L"\\\\.\\AppleCentauriWifi", GENERIC_READ | GENERIC_WRITE,
        0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (device == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError(); Text("Cannot open the driver: Win32 error "); Number(error, 10); Text("\n"); return 1;
    }
    if (!lstrcmpA(argv[1], "status")) {
        CEN_WIFI_STATUS status;
        ok = Control(device, IOCTL_CEN_WIFI_STATUS, NULL, 0, &status, sizeof(status));
        if (ok && status.Version != CEN_WIFI_ABI) ok = FALSE;
        if (ok) {
            Text("ready="); Number(status.Ready, 10); Text(" connected="); Number(status.Connected, 10);
            Text(" faulted="); Number(status.Faulted, 10); Text(" last=0x"); Number((ULONG)status.LastStatus, 16);
            Text(" TX="); Number(status.TxSubmitted, 10); Text("/"); Number(status.TxCompleted, 10);
            Text(" failed="); Number(status.TxFailed, 10); Text(" RX="); Number(status.RxDelivered, 10);
            Text(" dropped="); Number(status.RxDropped, 10); Text("\n");
        }
    } else if (!lstrcmpA(argv[1], "scan")) {
        CEN_WIFI_SCAN_RESULT scan; ok = Scan(device, &scan);
    } else if (!lstrcmpA(argv[1], "connect")) ok = Connect(device);
    else ok = Control(device, IOCTL_CEN_WIFI_DISCONNECT, NULL, 0, NULL, 0);
    CloseHandle(device); return ok && !OutputFailed ? 0 : 1;
}
#ifndef CEN_CONTROL_TEST
void __cdecl __security_init_cookie(void);
/* No CRT initialization is needed: all I/O, parsing and crypto use Win32. */
VOID WINAPI CentauriWifiControlEntry(VOID) {
    WCHAR **wide; int argc = 0, result; char *args[2] = {"CentauriWifiControl", "invalid"};
    __security_init_cookie();
    wide = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (wide && argc == 2) {
        if (!lstrcmpW(wide[1], L"status")) args[1] = "status";
        else if (!lstrcmpW(wide[1], L"scan")) args[1] = "scan";
        else if (!lstrcmpW(wide[1], L"connect")) args[1] = "connect";
        else if (!lstrcmpW(wide[1], L"disconnect")) args[1] = "disconnect";
    }
    result = main(argc, args);
    if (wide) LocalFree(wide);
    ExitProcess((UINT)result);
}
#endif
