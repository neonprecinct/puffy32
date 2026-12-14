/* Call- and branch-heavy integer code. Compiled without SSE.
 * A tiny bytecode loop: every iteration is an indirect call plus a
 * conditional branch, which is the shape of a compressor or an interpreter. */
#include <windows.h>

enum { N = 4000000 };

typedef unsigned (*op_fn)(unsigned);

static unsigned op_add(unsigned x) { return x + 0x9e3779b9u; }
static unsigned op_xor(unsigned x) { return x ^ (x << 5); }
static unsigned op_mix(unsigned x) { return (x >> 3) | (x << 7); }
static unsigned op_sub(unsigned x) { return x - 0x85ebca6bu; }

void __cdecl mainCRTStartup(void)
{
    static const op_fn ops[4] = { op_add, op_xor, op_mix, op_sub };
    unsigned i, x = 1, acc = 0;
    char buf[40];
    int p = 0;
    DWORD wrote = 0;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    static const char hexd[] = "0123456789abcdef";

    for (i = 0; i < (unsigned)N; i++) {
        x = ops[x & 3](x);
        if (x & 1)
            acc += x;
        else
            acc ^= x >> 1;
        if (acc == 0x80000000u)
            acc++;
    }
    {
        const char *t = "branch ";
        while (*t) buf[p++] = *t++;
        for (i = 0; i < 8; i++)
            buf[p++] = hexd[(acc >> (28 - 4 * i)) & 0xf];
        buf[p++] = ' ';
        for (i = 0; i < 8; i++)
            buf[p++] = hexd[(x >> (28 - 4 * i)) & 0xf];
        buf[p++] = '\r';
        buf[p++] = '\n';
    }
    WriteFile(out, buf, (DWORD)p, &wrote, NULL);
    ExitProcess(0);
}
