/* Tight integer loop. Time this under wow64x86 and under wow64cpu. */
#include <windows.h>

void __cdecl mainCRTStartup(void)
{
    volatile unsigned n = 20000000u;
    unsigned i, x = 1;
    char buf[32];
    DWORD wrote = 0;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    int p = 0;
    static const char hexd[] = "0123456789abcdef";

    for (i = 0; i < n; i++)
        x = x * 1664525u + 1013904223u;
    buf[p++] = 'b'; buf[p++] = 'e'; buf[p++] = 'n'; buf[p++] = 'c'; buf[p++] = 'h'; buf[p++] = ' ';
    for (i = 0; i < 8; i++)
        buf[p++] = hexd[(x >> (28 - 4 * i)) & 0xf];
    buf[p++] = '\r'; buf[p++] = '\n';
    WriteFile(out, buf, (DWORD)p, &wrote, NULL);
    ExitProcess(0);
}
