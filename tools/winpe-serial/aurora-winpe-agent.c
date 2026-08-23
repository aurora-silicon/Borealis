/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Authenticated, bounded recovery command server for J414s WinPE.
 *
 * This is intentionally a native ARM64 executable.  The hardware-proven
 * recovery WIM does not contain the optional WinPE-PowerShell component, so
 * the command channel must not depend on PowerShell merely to open COM1.
 * CMD is always available; PS is enabled automatically when powershell.exe is
 * present in a serviced image.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define AGENT_VERSION "aurora-winpe-2026.08.12.1"
#define MAX_LINE 2048u
#define MAX_B64_REQUEST 131072u
#define MAX_REQUEST_BYTES 65536u
#define MAX_REQUEST_CHUNKS 256u
#define OUTPUT_CHUNK 300u
#define OUTPUT_LIMIT (16u * 1024u * 1024u)
#define DEFAULT_TIMEOUT_MS 120000u
#define PORT_OPEN_TIMEOUT_MS 60000u
#define SEND_PACE_MS 12u

static HANDLE g_port = INVALID_HANDLE_VALUE;
static BCRYPT_ALG_HANDLE g_hmac_algorithm = NULL;
static uint8_t g_key[32];
static char g_session[33];
static uint32_t g_stream_index;

static void secure_clear(void *buffer, size_t length)
{
    volatile uint8_t *bytes = (volatile uint8_t *)buffer;
    while (length-- != 0u)
        *bytes++ = 0u;
}

static int hex_nibble(char value)
{
    if (value >= '0' && value <= '9')
        return value - '0';
    if (value >= 'a' && value <= 'f')
        return value - 'a' + 10;
    if (value >= 'A' && value <= 'F')
        return value - 'A' + 10;
    return -1;
}

static void bytes_to_hex(const uint8_t *bytes, size_t count, char *output)
{
    static const char digits[] = "0123456789abcdef";
    size_t index;

    for (index = 0u; index < count; index++) {
        output[index * 2u] = digits[bytes[index] >> 4];
        output[index * 2u + 1u] = digits[bytes[index] & 0x0fu];
    }
    output[count * 2u] = '\0';
}

static int constant_time_hex_equal(const uint8_t *bytes, size_t count,
                                   const char *hex)
{
    unsigned difference = 0u;
    size_t index;

    if (strlen(hex) != count * 2u)
        return 0;
    for (index = 0u; index < count; index++) {
        int high = hex_nibble(hex[index * 2u]);
        int low = hex_nibble(hex[index * 2u + 1u]);
        unsigned decoded = (unsigned)((high < 0 ? 0 : high) << 4) |
                           (unsigned)(low < 0 ? 0 : low);
        difference |= (unsigned)(high < 0 || low < 0);
        difference |= decoded ^ bytes[index];
    }
    return difference == 0u;
}

static int load_key(const wchar_t *path)
{
    HANDLE file;
    char text[80];
    DWORD got = 0u;
    size_t length;
    size_t index;

    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return 0;
    memset(text, 0, sizeof(text));
    if (!ReadFile(file, text, (DWORD)sizeof(text) - 1u, &got, NULL)) {
        CloseHandle(file);
        return 0;
    }
    CloseHandle(file);
    text[got] = '\0';
    length = strcspn(text, "\r\n \t");
    if (length != 64u)
        return 0;
    for (index = length; index < got; index++) {
        if (text[index] != '\r' && text[index] != '\n' &&
            text[index] != ' ' && text[index] != '\t') {
            secure_clear(text, sizeof(text));
            return 0;
        }
    }
    for (index = 0u; index < 32u; index++) {
        int high = hex_nibble(text[index * 2u]);
        int low = hex_nibble(text[index * 2u + 1u]);
        if (high < 0 || low < 0) {
            secure_clear(text, sizeof(text));
            return 0;
        }
        g_key[index] = (uint8_t)((high << 4) | low);
    }
    secure_clear(text, sizeof(text));
    return 1;
}

static int hmac_sha256(const char *text, uint8_t digest[32])
{
    BCRYPT_HASH_HANDLE hash = NULL;
    NTSTATUS status;

    status = BCryptCreateHash(g_hmac_algorithm, &hash, NULL, 0u,
                              g_key, (ULONG)sizeof(g_key), 0u);
    if (status < 0)
        return 0;
    status = BCryptHashData(hash, (PUCHAR)(uintptr_t)text,
                            (ULONG)strlen(text), 0u);
    if (status >= 0)
        status = BCryptFinishHash(hash, digest, 32u, 0u);
    BCryptDestroyHash(hash);
    return status >= 0;
}

static int write_wire(const char *line)
{
    DWORD length = (DWORD)strlen(line);
    DWORD written = 0u;

    if (g_port == INVALID_HANDLE_VALUE)
        return 0;
    if (!WriteFile(g_port, line, length, &written, NULL) || written != length)
        return 0;
    if (!WriteFile(g_port, "\r\n", 2u, &written, NULL) || written != 2u)
        return 0;
    Sleep(SEND_PACE_MS);
    return 1;
}

static int send_tagged(const char *prefix)
{
    uint8_t digest[32];
    char tag[65];
    char line[MAX_LINE];
    int result;

    if (!hmac_sha256(prefix, digest))
        return 0;
    bytes_to_hex(digest, sizeof(digest), tag);
    result = snprintf(line, sizeof(line), "%s|%s", prefix, tag);
    secure_clear(digest, sizeof(digest));
    if (result < 0 || (size_t)result >= sizeof(line))
        return 0;
    return write_wire(line);
}

static const char base64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64_encode(const uint8_t *input, size_t length,
                            char *output, size_t capacity)
{
    size_t needed = ((length + 2u) / 3u) * 4u;
    size_t in = 0u;
    size_t out = 0u;

    if (capacity <= needed)
        return 0u;
    while (in < length) {
        uint32_t value = (uint32_t)input[in++] << 16;
        unsigned have = 1u;
        if (in < length) {
            value |= (uint32_t)input[in++] << 8;
            have++;
        }
        if (in < length) {
            value |= input[in++];
            have++;
        }
        output[out++] = base64_table[(value >> 18) & 0x3fu];
        output[out++] = base64_table[(value >> 12) & 0x3fu];
        output[out++] = have >= 2u ? base64_table[(value >> 6) & 0x3fu] : '=';
        output[out++] = have >= 3u ? base64_table[value & 0x3fu] : '=';
    }
    output[out] = '\0';
    return out;
}

static int base64_value(char value)
{
    const char *found;
    if (value == '=')
        return -2;
    found = strchr(base64_table, value);
    return found == NULL ? -1 : (int)(found - base64_table);
}

static size_t base64_decode(const char *input, uint8_t *output,
                            size_t capacity)
{
    size_t length = strlen(input);
    size_t in;
    size_t out = 0u;

    if ((length & 3u) != 0u)
        return SIZE_MAX;
    for (in = 0u; in < length; in += 4u) {
        int a = base64_value(input[in]);
        int b = base64_value(input[in + 1u]);
        int c = base64_value(input[in + 2u]);
        int d = base64_value(input[in + 3u]);
        uint32_t value;

        if (a < 0 || b < 0 || c == -1 || d == -1 ||
            (c == -2 && d != -2) ||
            (in + 4u != length && (c == -2 || d == -2)))
            return SIZE_MAX;
        value = (uint32_t)a << 18 | (uint32_t)b << 12;
        if (c >= 0)
            value |= (uint32_t)c << 6;
        if (d >= 0)
            value |= (uint32_t)d;
        if (out >= capacity)
            return SIZE_MAX;
        output[out++] = (uint8_t)(value >> 16);
        if (c >= 0) {
            if (out >= capacity)
                return SIZE_MAX;
            output[out++] = (uint8_t)(value >> 8);
        }
        if (d >= 0) {
            if (out >= capacity)
                return SIZE_MAX;
            output[out++] = (uint8_t)value;
        }
    }
    return out;
}

static int send_stream(uint32_t sequence, const char *kind,
                       const uint8_t *bytes, size_t length)
{
    char encoded[OUTPUT_CHUNK * 2u];
    char prefix[MAX_LINE];
    size_t encoded_length;
    int result;

    encoded_length = base64_encode(bytes, length, encoded, sizeof(encoded));
    if (length != 0u && encoded_length == 0u)
        return 0;
    g_stream_index++;
    result = snprintf(prefix, sizeof(prefix),
                      "RSP2|%s|%lu|%s|%lu|%s",
                      g_session, (unsigned long)sequence, kind,
                      (unsigned long)g_stream_index, encoded);
    if (result < 0 || (size_t)result >= sizeof(prefix))
        return 0;
    return send_tagged(prefix);
}

static int send_text(uint32_t sequence, const char *kind, const char *text)
{
    size_t length = strlen(text);
    size_t offset;

    if (length == 0u)
        return send_stream(sequence, kind, (const uint8_t *)"", 0u);
    for (offset = 0u; offset < length; offset += OUTPUT_CHUNK) {
        size_t count = length - offset;
        if (count > OUTPUT_CHUNK)
            count = OUTPUT_CHUNK;
        if (!send_stream(sequence, kind,
                         (const uint8_t *)text + offset, count))
            return 0;
    }
    return 1;
}

static int send_done(uint32_t sequence, LONG exit_code, const char *reason,
                     uint64_t output_bytes, int replayed)
{
    char prefix[320];
    int result = snprintf(prefix, sizeof(prefix),
                          "DONE2|%s|%lu|%ld|%s|%llu|%d",
                          g_session, (unsigned long)sequence, (long)exit_code,
                          reason, (unsigned long long)output_bytes, replayed);
    if (result < 0 || (size_t)result >= sizeof(prefix))
        return 0;
    return send_tagged(prefix);
}

static int send_error(uint32_t sequence, const char *code, const char *message)
{
    char encoded[1024];
    char prefix[MAX_LINE];
    size_t length = strlen(message);
    int result;

    if (length > 600u)
        length = 600u;
    if (base64_encode((const uint8_t *)message, length,
                      encoded, sizeof(encoded)) == 0u && length != 0u)
        return 0;
    result = snprintf(prefix, sizeof(prefix), "ERROR2|%s|%lu|%s|%s",
                      g_session, (unsigned long)sequence, code, encoded);
    if (result < 0 || (size_t)result >= sizeof(prefix))
        return 0;
    return send_tagged(prefix);
}

static HANDLE open_serial_port(const wchar_t *name)
{
    wchar_t path[64];
    HANDLE port;
    DCB dcb;
    COMMTIMEOUTS timeouts;
    ULONGLONG deadline = GetTickCount64() + PORT_OPEN_TIMEOUT_MS;

    if (swprintf(path, sizeof(path) / sizeof(path[0]), L"\\\\.\\%ls", name) < 0)
        return INVALID_HANDLE_VALUE;
    do {
        port = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0u, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (port != INVALID_HANDLE_VALUE)
            break;
        Sleep(250u);
    } while (GetTickCount64() < deadline);
    if (port == INVALID_HANDLE_VALUE)
        return port;
    SetupComm(port, 16384u, 16384u);
    memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(port, &dcb)) {
        CloseHandle(port);
        return INVALID_HANDLE_VALUE;
    }
    dcb.BaudRate = CBR_115200;
    dcb.ByteSize = 8u;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_DISABLE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fRtsControl = RTS_CONTROL_DISABLE;
    if (!SetCommState(port, &dcb)) {
        CloseHandle(port);
        return INVALID_HANDLE_VALUE;
    }
    memset(&timeouts, 0, sizeof(timeouts));
    timeouts.ReadIntervalTimeout = 20u;
    timeouts.ReadTotalTimeoutConstant = 100u;
    timeouts.WriteTotalTimeoutConstant = 5000u;
    if (!SetCommTimeouts(port, &timeouts)) {
        CloseHandle(port);
        return INVALID_HANDLE_VALUE;
    }
    PurgeComm(port, PURGE_RXCLEAR | PURGE_TXCLEAR);
    return port;
}

static int read_line(char *line, size_t capacity)
{
    size_t used = 0u;
    int overflow = 0;

    for (;;) {
        char byte;
        DWORD got = 0u;
        if (!ReadFile(g_port, &byte, 1u, &got, NULL))
            return 0;
        if (got == 0u)
            continue;
        if (byte == '\n') {
            if (overflow) {
                used = 0u;
                overflow = 0;
                continue;
            }
            if (used != 0u && line[used - 1u] == '\r')
                used--;
            line[used] = '\0';
            return 1;
        }
        if (overflow)
            continue;
        if (used + 1u >= capacity) {
            overflow = 1;
            continue;
        }
        line[used++] = byte;
    }
}

static int valid_verb(const char *verb)
{
    return strcmp(verb, "PING") == 0 || strcmp(verb, "INFO") == 0 ||
           strcmp(verb, "CMD") == 0 || strcmp(verb, "PS") == 0;
}

static int write_script_file(const char *verb, const uint8_t *payload,
                             size_t length, wchar_t path[MAX_PATH])
{
    wchar_t temp[MAX_PATH];
    wchar_t *extension;
    HANDLE file;
    DWORD written;
    size_t index;

    for (index = 0u; index < length; index++) {
        if (payload[index] == 0u)
            return 0;
        if (strcmp(verb, "CMD") == 0 && payload[index] >= 0x80u)
            return 0;
    }
    if (GetTempPathW(MAX_PATH, temp) == 0u ||
        GetTempFileNameW(temp, L"awr", 0u, path) == 0u)
        return 0;
    DeleteFileW(path);
    extension = wcsrchr(path, L'.');
    if (extension == NULL ||
        wcscpy_s(extension, (size_t)(path + MAX_PATH - extension),
                 strcmp(verb, "PS") == 0 ? L".ps1" : L".cmd") != 0)
        return 0;
    file = CreateFileW(path, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return 0;
    if (strcmp(verb, "PS") == 0) {
        static const uint8_t bom[] = {0xefu, 0xbbu, 0xbfu};
        if (!WriteFile(file, bom, sizeof(bom), &written, NULL) ||
            written != sizeof(bom)) {
            CloseHandle(file);
            DeleteFileW(path);
            return 0;
        }
    }
    if (!WriteFile(file, payload, (DWORD)length, &written, NULL) ||
        written != (DWORD)length) {
        CloseHandle(file);
        DeleteFileW(path);
        return 0;
    }
    CloseHandle(file);
    return 1;
}

static int drain_pipe(HANDLE pipe, uint32_t sequence, const char *kind,
                      uint64_t *total_output, int *limit_hit)
{
    uint8_t buffer[OUTPUT_CHUNK];
    DWORD available = 0u;

    for (;;) {
        DWORD got = 0u;
        DWORD wanted;
        if (!PeekNamedPipe(pipe, NULL, 0u, NULL, &available, NULL))
            return 1;
        if (available == 0u)
            return 1;
        wanted = available > sizeof(buffer) ? (DWORD)sizeof(buffer) : available;
        if (!ReadFile(pipe, buffer, wanted, &got, NULL))
            return 1;
        if (got == 0u)
            return 1;
        if (*total_output + got > OUTPUT_LIMIT) {
            *limit_hit = 1;
            return 0;
        }
        *total_output += got;
        if (!send_stream(sequence, kind, buffer, got))
            return 0;
    }
}

static LONG execute_command(uint32_t sequence, const char *verb,
                            const uint8_t *payload, size_t length,
                            DWORD timeout_ms, const char **reason,
                            uint64_t *output_bytes)
{
    SECURITY_ATTRIBUTES security;
    HANDLE stdout_read = NULL, stdout_write = NULL;
    HANDLE stderr_read = NULL, stderr_write = NULL;
    HANDLE null_input = INVALID_HANDLE_VALUE;
    HANDLE job = NULL;
    PROCESS_INFORMATION process;
    STARTUPINFOW startup;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits;
    wchar_t script[MAX_PATH];
    wchar_t executable[MAX_PATH];
    wchar_t command_line[MAX_PATH * 3u];
    wchar_t system_root[MAX_PATH];
    ULONGLONG deadline;
    DWORD exit_code = 127u;
    int limit_hit = 0;
    int launched = 0;

    memset(&process, 0, sizeof(process));
    memset(&startup, 0, sizeof(startup));
    memset(script, 0, sizeof(script));
    *output_bytes = 0u;
    *reason = "launch-failed";
    if (!write_script_file(verb, payload, length, script)) {
        send_text(sequence, "ERR", "command payload is invalid or could not be staged\r\n");
        goto cleanup;
    }
    if (GetEnvironmentVariableW(L"SystemRoot", system_root,
                                MAX_PATH) == 0u)
        wcscpy_s(system_root, MAX_PATH, L"X:\\Windows");
    if (strcmp(verb, "CMD") == 0) {
        swprintf(executable, MAX_PATH, L"%ls\\System32\\cmd.exe", system_root);
        swprintf(command_line, MAX_PATH * 3u,
                 L"\"%ls\" /d /q /s /c \"\"%ls\"\"", executable, script);
    } else {
        swprintf(executable, MAX_PATH,
                 L"%ls\\System32\\WindowsPowerShell\\v1.0\\powershell.exe",
                 system_root);
        if (GetFileAttributesW(executable) == INVALID_FILE_ATTRIBUTES) {
            send_text(sequence, "ERR",
                      "PowerShell is not installed in this WinPE; use CMD or a PowerShell-serviced base WIM\r\n");
            *reason = "powershell-unavailable";
            goto cleanup;
        }
        swprintf(command_line, MAX_PATH * 3u,
                 L"\"%ls\" -NoLogo -NoProfile -NonInteractive "
                 L"-ExecutionPolicy Bypass -File \"%ls\"", executable, script);
    }
    memset(&security, 0, sizeof(security));
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    if (!CreatePipe(&stdout_read, &stdout_write, &security, 0u) ||
        !CreatePipe(&stderr_read, &stderr_write, &security, 0u))
        goto cleanup;
    SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0u);
    SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0u);
    null_input = CreateFileW(L"NUL", GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (null_input == INVALID_HANDLE_VALUE)
        goto cleanup;
    memset(&startup, 0, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdInput = null_input;
    startup.hStdOutput = stdout_write;
    startup.hStdError = stderr_write;
    job = CreateJobObjectW(NULL, NULL);
    if (job == NULL)
        goto cleanup;
    memset(&job_limits, 0, sizeof(job_limits));
    job_limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                 &job_limits, sizeof(job_limits)))
        goto cleanup;
    if (!CreateProcessW(executable, command_line, NULL, NULL, TRUE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, NULL,
                        &startup, &process))
        goto cleanup;
    if (!AssignProcessToJobObject(job, process.hProcess)) {
        TerminateProcess(process.hProcess, 126u);
        goto cleanup;
    }
    ResumeThread(process.hThread);
    launched = 1;
    CloseHandle(stdout_write);
    stdout_write = NULL;
    CloseHandle(stderr_write);
    stderr_write = NULL;
    deadline = GetTickCount64() + timeout_ms;
    *reason = "ok";
    for (;;) {
        DWORD state;
        if (!drain_pipe(stdout_read, sequence, "OUT", output_bytes,
                        &limit_hit) ||
            !drain_pipe(stderr_read, sequence, "ERR", output_bytes,
                        &limit_hit)) {
            if (limit_hit)
                *reason = "output-limit";
            else
                *reason = "transport-failed";
            TerminateJobObject(job, 125u);
            break;
        }
        state = WaitForSingleObject(process.hProcess, 20u);
        if (state == WAIT_OBJECT_0)
            break;
        if (GetTickCount64() >= deadline) {
            *reason = "timeout";
            TerminateJobObject(job, 124u);
            break;
        }
    }
    WaitForSingleObject(process.hProcess, 5000u);
    (void)drain_pipe(stdout_read, sequence, "OUT", output_bytes, &limit_hit);
    (void)drain_pipe(stderr_read, sequence, "ERR", output_bytes, &limit_hit);
    if (!GetExitCodeProcess(process.hProcess, &exit_code))
        exit_code = 127u;

cleanup:
    if (stdout_write != NULL)
        CloseHandle(stdout_write);
    if (stderr_write != NULL)
        CloseHandle(stderr_write);
    if (stdout_read != NULL)
        CloseHandle(stdout_read);
    if (stderr_read != NULL)
        CloseHandle(stderr_read);
    if (null_input != INVALID_HANDLE_VALUE)
        CloseHandle(null_input);
    if (process.hThread != NULL)
        CloseHandle(process.hThread);
    if (process.hProcess != NULL)
        CloseHandle(process.hProcess);
    if (job != NULL)
        CloseHandle(job);
    if (script[0] != L'\0')
        DeleteFileW(script);
    return launched ? (LONG)exit_code : 127;
}

static unsigned split_fields(char *line, char **fields, unsigned capacity)
{
    unsigned count = 0u;
    char *cursor = line;

    while (count < capacity) {
        char *separator;
        fields[count++] = cursor;
        separator = strchr(cursor, '|');
        if (separator == NULL)
            break;
        *separator = '\0';
        cursor = separator + 1;
    }
    return count;
}

static int parse_u32(const char *text, uint32_t *value)
{
    char *end = NULL;
    unsigned long parsed;
    if (text[0] == '\0' || text[0] == '-')
        return 0;
    parsed = strtoul(text, &end, 10);
    if (end == NULL || *end != '\0' || parsed > UINT32_MAX)
        return 0;
    *value = (uint32_t)parsed;
    return 1;
}

int wmain(int argc, wchar_t **argv)
{
    const wchar_t *key_path = NULL;
    const wchar_t *port_name = L"COM1";
    DWORD timeout_ms = DEFAULT_TIMEOUT_MS;
    uint8_t nonce[16];
    char ready[256];
    char line[MAX_LINE];
    char parse_buffer[MAX_LINE];
    char *request_b64 = NULL;
    size_t request_b64_length = 0u;
    uint32_t request_sequence = 0u;
    uint32_t request_total = 0u;
    uint32_t request_next = 0u;
    char request_verb[16] = "";
    uint32_t last_sequence = 0u;
    char last_verb[16] = "";
    uint8_t *last_payload = NULL;
    size_t last_payload_length = 0u;
    LONG last_exit = 0;
    char last_reason[32] = "";
    uint64_t last_output = 0u;
    int argument;
    int result = 1;

    for (argument = 1; argument < argc; argument++) {
        if (wcscmp(argv[argument], L"--key") == 0 && argument + 1 < argc)
            key_path = argv[++argument];
        else if (wcscmp(argv[argument], L"--port") == 0 && argument + 1 < argc)
            port_name = argv[++argument];
        else if (wcscmp(argv[argument], L"--timeout-seconds") == 0 &&
                 argument + 1 < argc) {
            wchar_t *end = NULL;
            unsigned long seconds = wcstoul(argv[++argument], &end, 10);
            if (end == NULL || *end != L'\0' || seconds < 1u || seconds > 600u)
                goto cleanup;
            timeout_ms = (DWORD)seconds * 1000u;
        } else {
            fwprintf(stderr, L"usage: %ls --key FILE [--port COM1] "
                             L"[--timeout-seconds 1..600]\n", argv[0]);
            goto cleanup;
        }
    }
    if (key_path == NULL || !load_key(key_path)) {
        fwprintf(stderr, L"invalid or unreadable 256-bit recovery key\n");
        goto cleanup;
    }
    if (BCryptOpenAlgorithmProvider(&g_hmac_algorithm,
                                    BCRYPT_SHA256_ALGORITHM, NULL,
                                    BCRYPT_ALG_HANDLE_HMAC_FLAG) < 0 ||
        BCryptGenRandom(NULL, nonce, sizeof(nonce),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        fwprintf(stderr, L"BCrypt initialization failed\n");
        goto cleanup;
    }
    bytes_to_hex(nonce, sizeof(nonce), g_session);
    secure_clear(nonce, sizeof(nonce));
    g_port = open_serial_port(port_name);
    if (g_port == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"could not open %ls within %u seconds\n",
                 port_name, PORT_OPEN_TIMEOUT_MS / 1000u);
        goto cleanup;
    }
    snprintf(ready, sizeof(ready),
             "READY2|%s|%s|%u|%lu|CMD,PS",
             g_session, AGENT_VERSION, MAX_REQUEST_BYTES,
             (unsigned long)(timeout_ms / 1000u));
    if (!write_wire(ready))
        goto cleanup;
    request_b64 = (char *)calloc(MAX_B64_REQUEST + 1u, 1u);
    if (request_b64 == NULL)
        goto cleanup;

    for (;;) {
        char *fields[9];
        unsigned field_count;
        char *last_separator;
        uint8_t expected_tag[32];
        uint32_t sequence, index, total;
        size_t piece_length;

        if (!read_line(line, sizeof(line)))
            break;
        if (strncmp(line, "REQ2|", 5u) != 0)
            continue;
        last_separator = strrchr(line, '|');
        if (last_separator == NULL)
            continue;
        *last_separator = '\0';
        if (!hmac_sha256(line, expected_tag) ||
            !constant_time_hex_equal(expected_tag, sizeof(expected_tag),
                                     last_separator + 1u)) {
            secure_clear(expected_tag, sizeof(expected_tag));
            continue;
        }
        secure_clear(expected_tag, sizeof(expected_tag));
        strncpy(parse_buffer, line, sizeof(parse_buffer) - 1u);
        parse_buffer[sizeof(parse_buffer) - 1u] = '\0';
        field_count = split_fields(parse_buffer, fields,
                                   sizeof(fields) / sizeof(fields[0]));
        if (field_count != 7u || strcmp(fields[0], "REQ2") != 0 ||
            strcmp(fields[1], g_session) != 0 || !valid_verb(fields[3]) ||
            !parse_u32(fields[2], &sequence) ||
            !parse_u32(fields[4], &index) ||
            !parse_u32(fields[5], &total) || sequence == 0u || index == 0u ||
            total == 0u || index > total || total > MAX_REQUEST_CHUNKS)
            continue;
        piece_length = strlen(fields[6]);
        if (piece_length > 1024u)
            continue;
        if (index == 1u) {
            if (sequence < last_sequence ||
                (sequence == last_sequence && last_payload == NULL)) {
                send_error(sequence, "STALE_SEQUENCE", "sequence is stale");
                continue;
            }
            request_sequence = sequence;
            request_total = total;
            request_next = 1u;
            request_b64_length = 0u;
            strncpy(request_verb, fields[3], sizeof(request_verb) - 1u);
            request_verb[sizeof(request_verb) - 1u] = '\0';
        }
        if (sequence != request_sequence || total != request_total ||
            strcmp(fields[3], request_verb) != 0) {
            send_error(sequence, "REASSEMBLY", "request chunk identity changed");
            continue;
        }
        if (index < request_next) {
            char ack[192];
            snprintf(ack, sizeof(ack), "ACK2|%s|%lu|%lu", g_session,
                     (unsigned long)sequence, (unsigned long)index);
            send_tagged(ack);
            continue;
        }
        if (index != request_next ||
            request_b64_length + piece_length > MAX_B64_REQUEST) {
            send_error(sequence, "REASSEMBLY", "request chunk is out of order or too large");
            request_sequence = 0u;
            continue;
        }
        memcpy(request_b64 + request_b64_length, fields[6], piece_length);
        request_b64_length += piece_length;
        request_b64[request_b64_length] = '\0';
        request_next++;
        {
            char ack[192];
            snprintf(ack, sizeof(ack), "ACK2|%s|%lu|%lu", g_session,
                     (unsigned long)sequence, (unsigned long)index);
            if (!send_tagged(ack))
                break;
        }
        if (index == total) {
            uint8_t *payload = (uint8_t *)malloc(MAX_REQUEST_BYTES + 1u);
            size_t payload_length;
            LONG exit_code;
            const char *reason = "ok";
            uint64_t output_bytes = 0u;

            if (payload == NULL)
                break;
            payload_length = base64_decode(request_b64, payload,
                                           MAX_REQUEST_BYTES);
            if (payload_length == SIZE_MAX) {
                send_error(sequence, "BAD_BASE64", "request payload is not valid base64");
                free(payload);
                request_sequence = 0u;
                continue;
            }
            payload[payload_length] = 0u;
            g_stream_index = 0u;
            if (sequence == last_sequence && strcmp(request_verb, last_verb) == 0 &&
                payload_length == last_payload_length &&
                memcmp(payload, last_payload, payload_length) == 0) {
                send_done(sequence, last_exit, last_reason, last_output, 1);
                secure_clear(payload, payload_length);
                free(payload);
                request_sequence = 0u;
                continue;
            }
            if (sequence <= last_sequence) {
                send_error(sequence, "SEQUENCE_REUSE", "sequence was reused with different content");
                secure_clear(payload, payload_length);
                free(payload);
                request_sequence = 0u;
                continue;
            }
            if (strcmp(request_verb, "PING") == 0) {
                send_text(sequence, "OUT", "PONG\r\n");
                output_bytes = strlen("PONG\r\n");
                exit_code = 0;
            } else if (strcmp(request_verb, "INFO") == 0) {
                wchar_t ps_path[MAX_PATH];
                wchar_t root[MAX_PATH];
                int have_ps = 0;
                char info[320];
                if (GetEnvironmentVariableW(L"SystemRoot", root, MAX_PATH) != 0u) {
                    swprintf(ps_path, MAX_PATH,
                             L"%ls\\System32\\WindowsPowerShell\\v1.0\\powershell.exe",
                             root);
                    have_ps = GetFileAttributesW(ps_path) != INVALID_FILE_ATTRIBUTES;
                }
                snprintf(info, sizeof(info),
                         "VERSION=%s PROTOCOL=AUTH-STREAM-2 CMD=1 PS=%d "
                         "MAX_REQUEST=%u MAX_OUTPUT=%u TIMEOUT_MS=%lu\r\n",
                         AGENT_VERSION, have_ps, MAX_REQUEST_BYTES,
                         OUTPUT_LIMIT, (unsigned long)timeout_ms);
                send_text(sequence, "OUT", info);
                output_bytes = strlen(info);
                exit_code = 0;
            } else {
                exit_code = execute_command(sequence, request_verb, payload,
                                            payload_length, timeout_ms,
                                            &reason, &output_bytes);
            }
            if (!send_done(sequence, exit_code, reason, output_bytes, 0)) {
                secure_clear(payload, payload_length);
                free(payload);
                break;
            }
            free(last_payload);
            last_payload = payload;
            last_payload_length = payload_length;
            last_sequence = sequence;
            strncpy(last_verb, request_verb, sizeof(last_verb) - 1u);
            last_verb[sizeof(last_verb) - 1u] = '\0';
            last_exit = exit_code;
            strncpy(last_reason, reason, sizeof(last_reason) - 1u);
            last_reason[sizeof(last_reason) - 1u] = '\0';
            last_output = output_bytes;
            request_sequence = 0u;
        }
    }
    result = 0;

cleanup:
    if (last_payload != NULL) {
        secure_clear(last_payload, last_payload_length);
        free(last_payload);
    }
    if (request_b64 != NULL) {
        secure_clear(request_b64, MAX_B64_REQUEST + 1u);
        free(request_b64);
    }
    if (g_port != INVALID_HANDLE_VALUE)
        CloseHandle(g_port);
    if (g_hmac_algorithm != NULL)
        BCryptCloseAlgorithmProvider(g_hmac_algorithm, 0u);
    secure_clear(g_key, sizeof(g_key));
    return result;
}
