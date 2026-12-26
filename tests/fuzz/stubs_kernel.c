/*
 * stubs_kernel.c - what the kernel library has elsewhere, for harnesses
 * built from a few kernel files: the log (silent) and SecureZeroMemory.
 */
#include <stddef.h>
#include <string.h>

void xbox_log(int level, const char *subsystem, const char *fmt, ...)
{
    (void)level; (void)subsystem; (void)fmt;
}

void SecureZeroMemory(void *ptr, size_t cnt)
{
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (cnt--)
        *p++ = 0;
}
