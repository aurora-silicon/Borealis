/* SPDX-License-Identifier: MIT */
/* The Win32-only utility needs these compiler-emitted operations, but does
 * not need a C runtime startup or kernel runtime library. Volatile byte
 * access keeps the compiler from lowering these bodies back to themselves. */
#include <stddef.h>
void *memcpy(void *Destination, const void *Source, size_t Length) {
    volatile unsigned char *out = Destination;
    const volatile unsigned char *in = Source;
    size_t i;
    for (i = 0; i < Length; ++i) out[i] = in[i];
    return Destination;
}
void *memset(void *Destination, int Value, size_t Length) {
    volatile unsigned char *out = Destination;
    size_t i;
    for (i = 0; i < Length; ++i) out[i] = (unsigned char)Value;
    return Destination;
}
