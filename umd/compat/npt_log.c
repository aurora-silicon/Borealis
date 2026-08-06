/* SPDX-License-Identifier: MIT
 *
 * Diagnostic output for the Aurora UMD and the vendored Triton code.
 *
 * OutputDebugStringA rather than stderr: a UMD is loaded into the application's
 * process, which usually has no console, and writing to its stderr would
 * interleave with -- or be swallowed by -- whatever the application is doing
 * with its own streams.  The debugger channel is the one place a driver can
 * emit without perturbing its host.
 */

#include <windows.h>
#include <stdarg.h>
#include <stdio.h>

void AuroraUmdLogImpl(const char *fmt, ...);

void
AuroraUmdLogImpl(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (n < 0)
        return;
    /* vsnprintf always NUL-terminates within the buffer; truncation is
     * acceptable for a diagnostic and is preferable to a heap allocation on
     * a path that may run during teardown. */
    OutputDebugStringA(buf);
}
