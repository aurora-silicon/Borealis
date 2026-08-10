/* SPDX-License-Identifier: MIT
 *
 * One-shot SYSTEM helper for the headless J414s bring-up console.  It starts
 * the fixed display-topology probe on WinSta0\\Winlogon by duplicating the
 * already-running winlogon token from the physical console session.  The
 * helper is intentionally not a general command runner: no argument, shell,
 * network, credential, persistence, or arbitrary executable path exists.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <wchar.h>

#define AGXW_DISPLAY_PROBE_TIMEOUT_MS 120000u

static BOOL enable_privilege(const wchar_t *name)
{
    TOKEN_PRIVILEGES privileges;
    HANDLE token = NULL;
    BOOL ok = FALSE;

    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
        return FALSE;
    ZeroMemory(&privileges, sizeof(privileges));
    privileges.PrivilegeCount = 1;
    if (LookupPrivilegeValueW(NULL, name,
                              &privileges.Privileges[0].Luid)) {
        privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        SetLastError(ERROR_SUCCESS);
        ok = AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL) &&
             GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(token);
    return ok;
}

static DWORD find_console_winlogon(DWORD console_session)
{
    PROCESSENTRY32W entry;
    HANDLE snapshot;
    DWORD result = 0;

    snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0;
    ZeroMemory(&entry, sizeof(entry));
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            DWORD session = 0;

            if (_wcsicmp(entry.szExeFile, L"winlogon.exe") == 0 &&
                ProcessIdToSessionId(entry.th32ProcessID, &session) &&
                session == console_session) {
                result = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

int wmain(void)
{
    static wchar_t command_line[] =
        L"C:\\NTASI\\agxw-display-config-supply.exe";
    static wchar_t desktop[] = L"WinSta0\\Winlogon";
    STARTUPINFOW startup;
    PROCESS_INFORMATION process_info;
    DWORD console_session;
    DWORD winlogon_pid;
    DWORD exit_code = ERROR_GEN_FAILURE;
    HANDLE process = NULL;
    HANDLE token = NULL;
    HANDLE primary = NULL;
    BOOL created = FALSE;
    int result = 1;

    console_session = WTSGetActiveConsoleSessionId();
    if (console_session == 0xffffffffu)
        return 2;
    (void)enable_privilege(SE_DEBUG_NAME);
    (void)enable_privilege(SE_ASSIGNPRIMARYTOKEN_NAME);
    (void)enable_privilege(SE_INCREASE_QUOTA_NAME);

    winlogon_pid = find_console_winlogon(console_session);
    if (winlogon_pid == 0)
        return 3;
    process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                          winlogon_pid);
    if (process == NULL)
        goto cleanup;
    if (!OpenProcessToken(process, TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY |
                                   TOKEN_QUERY, &token))
        goto cleanup;
    if (!DuplicateTokenEx(token, MAXIMUM_ALLOWED, NULL,
                          SecurityImpersonation, TokenPrimary, &primary))
        goto cleanup;
    if (!SetTokenInformation(primary, TokenSessionId, &console_session,
                             sizeof(console_session)))
        goto cleanup;

    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.lpDesktop = desktop;
    ZeroMemory(&process_info, sizeof(process_info));
    created = CreateProcessAsUserW(primary, NULL, command_line, NULL, NULL,
                                   FALSE, CREATE_NEW_CONSOLE, NULL,
                                   L"C:\\NTASI", &startup, &process_info);
    if (!created)
        goto cleanup;
    if (WaitForSingleObject(process_info.hProcess,
                            AGXW_DISPLAY_PROBE_TIMEOUT_MS) != WAIT_OBJECT_0) {
        TerminateProcess(process_info.hProcess, ERROR_TIMEOUT);
        goto cleanup_process;
    }
    result = GetExitCodeProcess(process_info.hProcess, &exit_code)
                 ? (int)exit_code
                 : 4;

cleanup_process:
    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
cleanup:
    if (primary != NULL)
        CloseHandle(primary);
    if (token != NULL)
        CloseHandle(token);
    if (process != NULL)
        CloseHandle(process);
    return result;
}
