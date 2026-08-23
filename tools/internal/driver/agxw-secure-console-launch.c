/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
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
#define AGXW_SECURE_LAUNCH_LOG \
    L"C:\\NTASI\\agxw-secure-console-launch.txt"
#ifndef AGXW_SECURE_COMMAND_LINE
#define AGXW_SECURE_COMMAND_LINE \
    L"C:\\NTASI\\agxw-display-config-supply.exe"
#endif

static void zero_bytes(void *buffer, SIZE_T size)
{
    volatile BYTE *bytes = (volatile BYTE *)buffer;
    while (size-- != 0u)
        *bytes++ = 0u;
}

static BOOL image_name_equal(const wchar_t *left, const wchar_t *right)
{
    while (*left != L'\0' && *right != L'\0') {
        wchar_t a = *left++;
        wchar_t b = *right++;
        if (a >= L'A' && a <= L'Z')
            a = (wchar_t)(a + (L'a' - L'A'));
        if (b >= L'A' && b <= L'Z')
            b = (wchar_t)(b + (L'a' - L'A'));
        if (a != b)
            return FALSE;
    }
    return *left == *right;
}

static BOOL enable_token_privilege(HANDLE token, const wchar_t *name)
{
    TOKEN_PRIVILEGES privileges;
    BOOL ok = FALSE;

    if (token == NULL)
        return FALSE;
    zero_bytes(&privileges, sizeof(privileges));
    privileges.PrivilegeCount = 1;
    if (LookupPrivilegeValueW(NULL, name,
                              &privileges.Privileges[0].Luid)) {
        privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        SetLastError(ERROR_SUCCESS);
        ok = AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL) &&
             GetLastError() == ERROR_SUCCESS;
    }
    return ok;
}

static BOOL enable_privilege(const wchar_t *name)
{
    HANDLE token = NULL;
    BOOL ok;

    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
        return FALSE;
    ok = enable_token_privilege(token, name);
    CloseHandle(token);
    return ok;
}

static void write_stage(_In_ const wchar_t *stage, DWORD value)
{
    HANDLE file;
    wchar_t line[160];
    DWORD written;
    int length;

    file = CreateFileW(AGXW_SECURE_LAUNCH_LOG, FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return;
    length = wsprintfW(line, L"%ls value=%lu last=%lu\r\n",
                       stage, value, GetLastError());
    if (length > 0)
        (void)WriteFile(file, line, (DWORD)length * sizeof(wchar_t),
                        &written, NULL);
    CloseHandle(file);
}

static DWORD find_console_process(
    DWORD console_session, const wchar_t *image_name)
{
    PROCESSENTRY32W entry;
    HANDLE snapshot;
    DWORD result = 0;

    snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0;
    zero_bytes(&entry, sizeof(entry));
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            DWORD session = 0;

            if (image_name_equal(entry.szExeFile, image_name) &&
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
    static wchar_t command_line[] = AGXW_SECURE_COMMAND_LINE;
    static wchar_t desktop[] = L"WinSta0\\Winlogon";
    STARTUPINFOW startup;
    PROCESS_INFORMATION process_info;
    DWORD console_session;
    DWORD winlogon_pid;
    DWORD exit_code = ERROR_GEN_FAILURE;
    HANDLE process = NULL;
    HANDLE token = NULL;
    HANDLE primary = NULL;
    HANDLE impersonation = NULL;
    DWORD token_session = 0xffffffffu;
    DWORD token_session_size = sizeof(token_session);
    DWORD create_error = ERROR_SUCCESS;
    BOOL created = FALSE;
    int result = 1;

    console_session = WTSGetActiveConsoleSessionId();
    (void)DeleteFileW(AGXW_SECURE_LAUNCH_LOG);
    write_stage(L"console", console_session);
    if (console_session == 0xffffffffu)
        return 2;
    write_stage(L"debug_priv", enable_privilege(SE_DEBUG_NAME));
    write_stage(L"assign_priv", enable_privilege(SE_ASSIGNPRIMARYTOKEN_NAME));
    write_stage(L"quota_priv", enable_privilege(SE_INCREASE_QUOTA_NAME));
    write_stage(L"impersonate_priv", enable_privilege(SE_IMPERSONATE_NAME));

    /* LogonUI owns the active secure desktop before sign-in.  The LocalSystem
     * task context supplies CreateProcessAsUser's privileges; this exact token
     * and desktop pair lets CCD recognize the physical console source owner. */
    winlogon_pid = find_console_process(console_session, L"LogonUI.exe");
    write_stage(L"logonui", winlogon_pid);
    if (winlogon_pid == 0)
        winlogon_pid = find_console_process(
            console_session, L"winlogon.exe");
    write_stage(L"token_process", winlogon_pid);
    if (winlogon_pid == 0)
        return 3;
    process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                          winlogon_pid);
    if (process == NULL) {
        write_stage(L"open_process_fail", GetLastError());
        goto cleanup;
    }
    if (!OpenProcessToken(process, TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY |
                                   TOKEN_QUERY, &token)) {
        write_stage(L"open_token_fail", GetLastError());
        goto cleanup;
    }
    if (!DuplicateTokenEx(token, MAXIMUM_ALLOWED, NULL,
                          SecurityImpersonation, TokenPrimary, &primary)) {
        write_stage(L"duplicate_token_fail", GetLastError());
        goto cleanup;
    }
    if (!DuplicateTokenEx(token, MAXIMUM_ALLOWED, NULL,
                          SecurityImpersonation, TokenImpersonation,
                          &impersonation)) {
        write_stage(L"duplicate_impersonation_fail", GetLastError());
        goto cleanup;
    }
    write_stage(
        L"token_assign_priv",
        enable_token_privilege(impersonation, SE_ASSIGNPRIMARYTOKEN_NAME));
    write_stage(
        L"token_quota_priv",
        enable_token_privilege(impersonation, SE_INCREASE_QUOTA_NAME));
    if (!GetTokenInformation(primary, TokenSessionId, &token_session,
                             sizeof(token_session),
                             &token_session_size)) {
        write_stage(L"get_session_fail", GetLastError());
        goto cleanup;
    }
    write_stage(L"token_session", token_session);
    /* A token duplicated from the console winlogon already belongs to the
     * physical console session. Re-setting the same TokenSessionId requires
     * SeTcbPrivilege on current Windows builds and fails with 1314; skip the
     * redundant mutation so this remains a bounded fixed-command launcher. */
    if (token_session != console_session &&
        !SetTokenInformation(primary, TokenSessionId, &console_session,
                             sizeof(console_session))) {
        write_stage(L"set_session_fail", GetLastError());
        goto cleanup;
    }

    zero_bytes(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.lpDesktop = desktop;
    zero_bytes(&process_info, sizeof(process_info));
    created = CreateProcessAsUserW(primary, NULL, command_line, NULL, NULL,
                                   FALSE, CREATE_NO_WINDOW, NULL,
                                   L"C:\\NTASI", &startup, &process_info);
    create_error = created ? ERROR_SUCCESS : GetLastError();
    if (!created && create_error == ERROR_PRIVILEGE_NOT_HELD) {
        /* The serial/SSH recovery service can run as a restricted SYSTEM
         * token without SeAssignPrimaryTokenPrivilege.  Temporarily use the
         * already-authenticated console winlogon token for the privilege
         * check, then retry the same fixed CreateProcessAsUser request.  This
         * preserves session 1; CreateProcessWithTokenW would force the child
         * back into the caller's session 0. */
        write_stage(L"create_as_user_privilege", create_error);
        if (ImpersonateLoggedOnUser(impersonation)) {
            created = CreateProcessAsUserW(
                primary, NULL, command_line, NULL, NULL, FALSE,
                CREATE_NO_WINDOW, NULL, L"C:\\NTASI", &startup,
                &process_info);
            create_error = created ? ERROR_SUCCESS : GetLastError();
            write_stage(L"impersonated_create_error", create_error);
            (void)RevertToSelf();
        } else {
            create_error = GetLastError();
            write_stage(L"impersonate_fail", create_error);
        }
    }
    if (!created) {
        write_stage(L"create_process_fail", create_error);
        goto cleanup;
    }
    write_stage(L"created", process_info.dwProcessId);
    {
        DWORD child_session = 0xffffffffu;
        if (!ProcessIdToSessionId(process_info.dwProcessId, &child_session) ||
            child_session != console_session) {
            write_stage(L"child_session_fail", child_session);
            TerminateProcess(process_info.hProcess, ERROR_ACCESS_DENIED);
            goto cleanup_process;
        }
        write_stage(L"child_session", child_session);
    }
    if (WaitForSingleObject(process_info.hProcess,
                            AGXW_DISPLAY_PROBE_TIMEOUT_MS) != WAIT_OBJECT_0) {
        write_stage(L"wait_fail", GetLastError());
        TerminateProcess(process_info.hProcess, ERROR_TIMEOUT);
        goto cleanup_process;
    }
    result = GetExitCodeProcess(process_info.hProcess, &exit_code)
                 ? (int)exit_code
                 : 4;
    write_stage(L"exit", exit_code);

cleanup_process:
    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
cleanup:
    if (impersonation != NULL)
        CloseHandle(impersonation);
    if (primary != NULL)
        CloseHandle(primary);
    if (token != NULL)
        CloseHandle(token);
    if (process != NULL)
        CloseHandle(process);
    return result;
}
