/* LZ77 compress and expand, the inner shape of deflate: hash chains,
 * match search, and a branch per output token. Not zlib itself. The
 * checksum has to match native wow64cpu. */
#include <windows.h>
#include <stdint.h>
#include <string.h>

enum { N = 64 * 1024, HASH = 4096, MINM = 3, MAXM = 64 };

static unsigned hash3(const unsigned char *p)
{
    return ((unsigned)p[0] * 31u + p[1] * 17u + p[2]) & (HASH - 1);
}

static unsigned compress(const unsigned char *in, unsigned n, unsigned char *out, unsigned outcap)
{
    static unsigned head[HASH];
    static unsigned prev[N];
    unsigned i, o = 0;
    memset(head, 0xff, sizeof(head));
    i = 0;
    while (i < n) {
        unsigned best = 0, bdist = 0;
        if (i + MINM <= n) {
            unsigned h = hash3(in + i);
            unsigned pos = head[h];
            unsigned tries = 0;
            prev[i] = pos;
            head[h] = i;
            while (pos != 0xffffffffu && tries < 24 && pos < i && (i - pos) < 32768u) {
                unsigned m = 0;
                while (m < MAXM && i + m < n && in[pos + m] == in[i + m])
                    m++;
                if (m >= MINM && m > best) {
                    best = m;
                    bdist = i - pos;
                }
                pos = prev[pos];
                tries++;
            }
        }
        if (best >= MINM) {
            if (o + 3 > outcap) return 0;
            out[o++] = 1;
            out[o++] = (unsigned char)best;
            out[o++] = (unsigned char)bdist;
            out[o++] = (unsigned char)(bdist >> 8);
            i += best;
        } else {
            if (o + 2 > outcap) return 0;
            out[o++] = 0;
            out[o++] = in[i++];
        }
    }
    return o;
}

static unsigned expand(const unsigned char *in, unsigned n, unsigned char *out, unsigned outcap)
{
    unsigned i = 0, o = 0;
    while (i < n) {
        if (in[i] == 0) {
            if (i + 1 >= n || o >= outcap) return 0;
            out[o++] = in[i + 1];
            i += 2;
        } else {
            unsigned m, dist, k;
            if (i + 3 >= n) return 0;
            m = in[i + 1];
            dist = (unsigned)in[i + 2] | ((unsigned)in[i + 3] << 8);
            if (dist == 0 || dist > o || o + m > outcap) return 0;
            for (k = 0; k < m; k++)
                out[o] = out[o - dist], o++;
            i += 4;
        }
    }
    return o;
}

static uint32_t adler(const unsigned char *p, unsigned n)
{
    uint32_t a = 1, b = 0;
    unsigned i;
    for (i = 0; i < n; i++) {
        a += p[i];
        if (a >= 65521u) a -= 65521u;
        b += a;
        if (b >= 65521u) b -= 65521u;
    }
    return (b << 16) | a;
}

void __cdecl mainCRTStartup(void)
{
    static unsigned char src[N], comp[N * 2], back[N];
    unsigned i, clen, blen, round;
    uint32_t sum = 0;
    char buf[48];
    int p = 0;
    DWORD wrote = 0;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    static const char hexd[] = "0123456789abcdef";

    for (i = 0; i < N; i++) {
        /* A mix of runs and incompressible bytes, like a small file. */
        if ((i % 64) < 40)
            src[i] = (unsigned char)('a' + (i / 64) % 26);
        else
            src[i] = (unsigned char)(i * 17u);
    }
    for (round = 0; round < 4; round++) {
        clen = compress(src, N, comp, sizeof(comp));
        blen = expand(comp, clen, back, N);
        if (blen != N || memcmp(src, back, N) != 0)
            ExitProcess(3);
        sum ^= adler(comp, clen);
        sum += clen;
    }
    {
        const char *t = "lz ";
        unsigned char be[4];
        while (*t) buf[p++] = *t++;
        be[0] = (unsigned char)(sum >> 24);
        be[1] = (unsigned char)(sum >> 16);
        be[2] = (unsigned char)(sum >> 8);
        be[3] = (unsigned char)sum;
        for (i = 0; i < 4; i++) {
            buf[p++] = hexd[be[i] >> 4];
            buf[p++] = hexd[be[i] & 15];
        }
        buf[p++] = '\r';
        buf[p++] = '\n';
    }
    WriteFile(out, buf, (DWORD)p, &wrote, NULL);
    ExitProcess(0);
}
