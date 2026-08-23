/*
 * vkfault.h -- turn a silent Windows access violation into a symbolizable
 * module+RVA stack trace, with no debugger, no symbols and no dump file on the
 * target.
 *
 * Why this exists: on 2026-08-06 vkcompute-arm64.exe died with 0xC0000005 on
 * real J414s hardware immediately after vkCreateShaderModule, printing
 * nothing, with no WER record. A bare exit code names neither the module nor
 * the instruction, and the interesting code is in a stripped
 * vulkan_asahi.dll -- so the target cannot symbolize it and the host has no
 * Windows to run a debugger on.
 *
 * What it prints is chosen so the HOST can finish the job offline:
 *
 *     FAULT code=0xC0000005 ACCESS_VIOLATION op=read addr=0x0
 *       pc=0x7ffb1234abcd  vulkan_asahi.dll+0x1a2b3c  base=0x7ffb10000000
 *       #00 vulkan_asahi.dll+0x1a2b3c
 *       #01 vulkan_asahi.dll+0x0f1122
 *       ...
 *
 * `<module>+<RVA>` is stable across ASLR, so
 * `gpu/vktests/symbolize-fault.py` resolves each frame against the matching
 * *.unstripped.dll on the build host. That is the whole design: the target
 * emits addresses, the host owns the symbols, and neither needs the other's
 * toolchain.
 *
 * Unwinding uses RtlLookupFunctionEntry + RtlVirtualUnwind, resolved from
 * ntdll at runtime rather than through <winnt.h>. Two reasons: the mingw
 * headers do not declare them identically across targets, and a frame-pointer
 * walk is not viable here -- Mesa is built -O2 without frame pointers, so the
 * only correct unwinder on ARM64 is the one that reads .pdata, which is
 * exactly what these do.
 *
 * Copyright (c) 2026 Aurora Silicon
 * SPDX-License-Identifier: MIT
 */
#ifndef VKFAULT_H
#define VKFAULT_H

#include <windows.h>
#include <stdio.h>

#ifndef VKFAULT_MAX_FRAMES
#define VKFAULT_MAX_FRAMES 48
#endif

typedef PVOID(WINAPI *vkfault_lookup_fn)(ULONG_PTR, PULONG_PTR, PVOID);
typedef PVOID(WINAPI *vkfault_unwind_fn)(DWORD, ULONG_PTR, ULONG_PTR, PVOID,
                                         PCONTEXT, PVOID *, PULONG_PTR, PVOID);

#if defined(__aarch64__) || defined(_M_ARM64)
#define VKFAULT_PC(c) ((ULONG_PTR)(c)->Pc)
#elif defined(__x86_64__) || defined(_M_X64)
#define VKFAULT_PC(c) ((ULONG_PTR)(c)->Rip)
#else
#error "vkfault: unsupported architecture"
#endif

static LONG vkfault_reported = 0;

/* Name and load address of whatever module owns `addr`. */
static void vkfault_describe(ULONG_PTR addr, char *name, size_t name_size,
                             ULONG_PTR *base)
{
    HMODULE mod = NULL;
    name[0] = '\0';
    *base = 0;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)addr, &mod) ||
        mod == NULL) {
        snprintf(name, name_size, "<unmapped>");
        return;
    }

    char full[MAX_PATH];
    full[0] = '\0';
    if (GetModuleFileNameA(mod, full, MAX_PATH)) {
        const char *leaf = full;
        for (const char *p = full; *p; p++)
            if (*p == '\\' || *p == '/')
                leaf = p + 1;
        snprintf(name, name_size, "%s", leaf);
    } else {
        snprintf(name, name_size, "<module>");
    }
    *base = (ULONG_PTR)mod;
}

static void vkfault_print_frame(int index, ULONG_PTR pc)
{
    char name[64];
    ULONG_PTR base = 0;
    vkfault_describe(pc, name, sizeof name, &base);
    if (base)
        printf("  #%02d %s+0x%llx\n", index, name,
               (unsigned long long)(pc - base));
    else
        printf("  #%02d %s 0x%llx\n", index, name, (unsigned long long)pc);
}

static LONG CALLBACK vkfault_handler(PEXCEPTION_POINTERS info)
{
    const DWORD code = info->ExceptionRecord->ExceptionCode;

    /* Only fatal codes. C++ EH (0xE06D7363), OutputDebugString notifications
     * and breakpoints are normal traffic through a vectored handler and must
     * be passed through untouched, or a working program looks like a crash. */
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_NONCONTINUABLE_EXCEPTION:
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (InterlockedExchange(&vkfault_reported, 1) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    const char *what = "EXCEPTION";
    if (code == EXCEPTION_ACCESS_VIOLATION)
        what = "ACCESS_VIOLATION";
    else if (code == EXCEPTION_ILLEGAL_INSTRUCTION)
        what = "ILLEGAL_INSTRUCTION";
    else if (code == EXCEPTION_IN_PAGE_ERROR)
        what = "IN_PAGE_ERROR";
    else if (code == EXCEPTION_STACK_OVERFLOW)
        what = "STACK_OVERFLOW";
    else if (code == EXCEPTION_DATATYPE_MISALIGNMENT)
        what = "DATATYPE_MISALIGNMENT";

    printf("\n=== VKFAULT ===\n");
    printf("code=0x%08lX %s\n", (unsigned long)code, what);

    if ((code == EXCEPTION_ACCESS_VIOLATION ||
         code == EXCEPTION_IN_PAGE_ERROR) &&
        info->ExceptionRecord->NumberParameters >= 2) {
        const ULONG_PTR kind = info->ExceptionRecord->ExceptionInformation[0];
        const ULONG_PTR addr = info->ExceptionRecord->ExceptionInformation[1];
        const char *op = kind == 0 ? "read" : kind == 1 ? "write"
                       : kind == 8 ? "execute" : "?";
        printf("op=%s addr=0x%llx\n", op, (unsigned long long)addr);
        /* A tiny operand address is a null-pointer dereference at a struct
         * offset, which names the field far more precisely than the pc does. */
        if (addr < 0x10000)
            printf("note: operand < 64 KiB -- null dereference at "
                   "+0x%llx\n", (unsigned long long)addr);
    }

    ULONG_PTR pc = VKFAULT_PC(info->ContextRecord);
    char name[64];
    ULONG_PTR base = 0;
    vkfault_describe(pc, name, sizeof name, &base);
    printf("pc=0x%llx %s+0x%llx base=0x%llx\n", (unsigned long long)pc, name,
           (unsigned long long)(base ? pc - base : 0),
           (unsigned long long)base);

    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    vkfault_lookup_fn lookup =
        ntdll ? (vkfault_lookup_fn)(void *)GetProcAddress(
                    ntdll, "RtlLookupFunctionEntry")
              : NULL;
    vkfault_unwind_fn unwind =
        ntdll ? (vkfault_unwind_fn)(void *)GetProcAddress(
                    ntdll, "RtlVirtualUnwind")
              : NULL;

    if (!lookup || !unwind) {
        printf("stack: unavailable (no RtlVirtualUnwind)\n");
    } else {
        /* Unwinding mutates the context, and this one belongs to the OS. */
        CONTEXT ctx = *info->ContextRecord;
        for (int frame = 0; frame < VKFAULT_MAX_FRAMES; frame++) {
            ULONG_PTR frame_pc = VKFAULT_PC(&ctx);
            if (!frame_pc)
                break;
            vkfault_print_frame(frame, frame_pc);

            ULONG_PTR image_base = 0;
            PVOID entry = lookup(frame_pc, &image_base, NULL);
            if (!entry) {
                /* A leaf frame with no .pdata entry cannot be unwound by
                 * RtlVirtualUnwind; stopping is correct, guessing is not. */
                printf("  (no unwind info for this frame; stack truncated)\n");
                break;
            }
            PVOID handler_data = NULL;
            ULONG_PTR establisher = 0;
            unwind(0 /* UNW_FLAG_NHANDLER */, image_base, frame_pc, entry,
                   &ctx, &handler_data, &establisher, NULL);
            if (VKFAULT_PC(&ctx) == frame_pc)
                break;
        }
    }

    printf("=== END VKFAULT ===\n");
    fflush(stdout);
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void vkfault_install(void)
{
    /* First in the chain, so this runs before anything inside Mesa or the
     * loader can swallow the exception. */
    AddVectoredExceptionHandler(1, vkfault_handler);
}

/* Progress marker. The crash we built this for happened between two printfs
 * with three API calls in the gap, so "the last line printed" named the wrong
 * call. Every Vulkan call that can plausibly reach driver code gets one. */
#define VKSTEP(label)                                                          \
    do {                                                                       \
        printf("-> %s\n", label);                                              \
    } while (0)

#endif /* VKFAULT_H */
