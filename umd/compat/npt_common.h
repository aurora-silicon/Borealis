/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Aurora substitution for Neptune's npt_common.h.
 *
 * The vendored Triton translation units (umd/vendor/triton/) include this
 * header by name.  Upstream it is a C11-threads-on-Win32 shim plus a handful
 * of utilities, a Mesa list header, and -- at the very end -- the virtio
 * capset id and Wine unixlib bridge.  Only that tail is transport-specific,
 * which is why the substitution is small: the threading shim is ordinary
 * Win32 and is reproduced here rather than depended upon.
 *
 * Providing this file ourselves, instead of vendoring Neptune's, is what
 * keeps umd/vendor/triton/ a verbatim copy: a re-vendor is a straight
 * overwrite, and the seam moves in this directory instead.
 */

#ifndef NPT_COMMON_H
#define NPT_COMMON_H

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#include <windows.h>

#if defined(_MSC_VER)
#define NPT_TLS __declspec(thread)
#else
#define NPT_TLS __thread
#endif

/* C11 <threads.h> subset over Win32 primitives.  Identical semantics to the
 * upstream shim; mingw does not ship <threads.h> for this target. */
typedef CRITICAL_SECTION mtx_t;
enum { mtx_plain = 0 };
enum { thrd_success = 0, thrd_error = -1 };

static inline int  mtx_init(mtx_t *m, int type) { (void)type; InitializeCriticalSection(m); return 0; }
static inline void mtx_destroy(mtx_t *m)        { DeleteCriticalSection(m); }
static inline int  mtx_lock(mtx_t *m)           { EnterCriticalSection(m); return 0; }
static inline int  mtx_unlock(mtx_t *m)         { LeaveCriticalSection(m); return 0; }
static inline void thrd_yield(void)             { SwitchToThread(); }

typedef CONDITION_VARIABLE cnd_t;
static inline int  cnd_init(cnd_t *c)      { InitializeConditionVariable(c); return thrd_success; }
static inline void cnd_destroy(cnd_t *c)   { (void)c; }
static inline int  cnd_signal(cnd_t *c)    { WakeConditionVariable(c); return thrd_success; }
static inline int  cnd_broadcast(cnd_t *c) { WakeAllConditionVariable(c); return thrd_success; }
static inline int  cnd_wait(cnd_t *c, mtx_t *m)
{
    return SleepConditionVariableCS(c, m, INFINITE) ? thrd_success : thrd_error;
}

typedef DWORD tss_t;
typedef void (*tss_dtor_t)(void *);
static inline int tss_create(tss_t *key, tss_dtor_t dtor)
{
    *key = FlsAlloc(dtor);
    return (*key == FLS_OUT_OF_INDEXES) ? thrd_error : thrd_success;
}
static inline void *tss_get(tss_t key)             { return FlsGetValue(key); }
static inline int   tss_set(tss_t key, void *value){ return FlsSetValue(key, value) ? thrd_success : thrd_error; }
static inline void  tss_delete(tss_t key)          { FlsFree(key); }

#define likely(x)   (x)
#define unlikely(x) (x)

static inline bool util_is_power_of_two_nonzero(unsigned v) { return v && !(v & (v - 1)); }

static inline unsigned util_last_bit(unsigned v)
{
    unsigned n = 0;
    while (v) { ++n; v >>= 1; }
    return n;
}

static inline void npt_relax_sleep_us(unsigned us)
{
    if (us < 1000u) { YieldProcessor(); return; }
    Sleep(us / 1000u);
}

#ifndef AGX_GPU_DIAG
#define AGX_GPU_DIAG 0
#endif

/* Diagnostic logging. Level 2 is an explicit forensic build. Production and
 * count-only builds do not even evaluate the arguments, so logging cannot add
 * formatting, debugger, environment, or filesystem work to a DDI path. */
void AuroraUmdLogImpl(const char *fmt, ...);
#if AGX_GPU_DIAG >= 2
#define npt_log(fmt, ...)   AuroraUmdLogImpl("aurora-umd: " fmt "\n", ##__VA_ARGS__)
#define npt_debug(fmt, ...) AuroraUmdLogImpl("aurora-umd: " fmt "\n", ##__VA_ARGS__)
#else
#define npt_log(...) ((void)0)
#define npt_debug(...) ((void)0)
#endif

/* Deliberately absent, and this is the substitution:
 *
 *   NPT_CAPSET_ID / struct npt_capset -- the virtio-gpu capset the Neptune
 *   transport negotiates.  Aurora has no virtio device; the backend is
 *   reached through D3DKMT and AppleAgxWddm.  Nothing in the vendored
 *   translation units references these, which is precisely the evidence
 *   that the DDI layer is transport-independent (umd/README.md SS10.2).
 *
 *   The Wine unixlib bridge prototypes -- not applicable to a native
 *   Windows UMD.
 */

#endif /* NPT_COMMON_H */
