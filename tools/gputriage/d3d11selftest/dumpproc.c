#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <stdio.h>
#include <stdlib.h>

int wmain(int argc, wchar_t **argv)
{
    MINIDUMP_TYPE type;
    HANDLE process;
    HANDLE file;
    DWORD pid;
    BOOL ok;

    if (argc != 3) {
        fwprintf(stderr, L"usage: dumpproc.exe <pid> <output.dmp>\n");
        return 2;
    }

    pid = wcstoul(argv[1], NULL, 10);
    process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ |
                          PROCESS_DUP_HANDLE, FALSE, pid);
    if (!process) {
        fwprintf(stderr, L"OpenProcess failed: %lu\n", GetLastError());
        return 3;
    }

    file = CreateFileW(argv[2], GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"CreateFile failed: %lu\n", GetLastError());
        CloseHandle(process);
        return 4;
    }

    type = (MINIDUMP_TYPE)(MiniDumpNormal |
                           MiniDumpWithDataSegs |
                           MiniDumpWithHandleData |
                           MiniDumpWithUnloadedModules |
                           MiniDumpWithIndirectlyReferencedMemory |
                           MiniDumpScanMemory |
                           MiniDumpWithProcessThreadData |
                           MiniDumpWithThreadInfo |
                           MiniDumpWithFullMemoryInfo);
    ok = MiniDumpWriteDump(process, pid, file, type, NULL, NULL, NULL);
    if (!ok)
        fwprintf(stderr, L"MiniDumpWriteDump failed: %lu\n", GetLastError());

    FlushFileBuffers(file);
    CloseHandle(file);
    CloseHandle(process);
    return ok ? 0 : 5;
}
