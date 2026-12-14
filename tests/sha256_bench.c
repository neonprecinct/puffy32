/* 32-bit program compiled -msse2 -mfpmath=sse.
 * Adler-32 is the checksum from RFC 1950 (the one zlib uses). SHA-256 is
 * the NIST hash. The float loop is what makes -mfpmath=sse emit scalar
 * SSE. The short digest is SHA-256("abc"), which is the published test
 * vector ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad. */
#include <windows.h>
#include <stdint.h>
#include <string.h>

enum { N = 256 * 1024 };

static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static uint32_t adler32(const unsigned char *p, unsigned n)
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

static void sha256(const unsigned char *msg, unsigned len, unsigned char out[32])
{
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
    };
    static unsigned char storage[N + 128];
    uint32_t h0 = 0x6a09e667, h1 = 0xbb67ae85, h2 = 0x3c6ef372, h3 = 0xa54ff53a;
    uint32_t h4 = 0x510e527f, h5 = 0x9b05688c, h6 = 0x1f83d9ab, h7 = 0x5be0cd19;
    unsigned total, nblocks, i;

    if (len + 72 > sizeof(storage)) ExitProcess(2);
    memcpy(storage, msg, len);
    storage[len] = 0x80;
    total = len + 1;
    while ((total % 64) != 56) storage[total++] = 0;
    {
        uint64_t bits = (uint64_t)len * 8u;
        for (i = 0; i < 8; i++)
            storage[total + 7 - i] = (unsigned char)(bits >> (8 * i));
        total += 8;
    }
    nblocks = total / 64;
    for (i = 0; i < nblocks; i++) {
        const unsigned char *block = storage + i * 64;
        uint32_t w[64];
        uint32_t a, b, c, d, e, f, g, h;
        unsigned t;
        for (t = 0; t < 16; t++)
            w[t] = ((uint32_t)block[t * 4] << 24) | ((uint32_t)block[t * 4 + 1] << 16)
                 | ((uint32_t)block[t * 4 + 2] << 8) | block[t * 4 + 3];
        for (t = 16; t < 64; t++) {
            uint32_t s0 = rotr(w[t - 15], 7) ^ rotr(w[t - 15], 18) ^ (w[t - 15] >> 3);
            uint32_t s1 = rotr(w[t - 2], 17) ^ rotr(w[t - 2], 19) ^ (w[t - 2] >> 10);
            w[t] = w[t - 16] + s0 + w[t - 7] + s1;
        }
        a = h0; b = h1; c = h2; d = h3; e = h4; f = h5; g = h6; h = h7;
        for (t = 0; t < 64; t++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = h + S1 + ch + K[t] + w[t];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e; h5 += f; h6 += g; h7 += h;
    }
    {
        uint32_t hs[8];
        hs[0] = h0; hs[1] = h1; hs[2] = h2; hs[3] = h3;
        hs[4] = h4; hs[5] = h5; hs[6] = h6; hs[7] = h7;
        for (i = 0; i < 8; i++) {
            out[i * 4] = (unsigned char)(hs[i] >> 24);
            out[i * 4 + 1] = (unsigned char)(hs[i] >> 16);
            out[i * 4 + 2] = (unsigned char)(hs[i] >> 8);
            out[i * 4 + 3] = (unsigned char)hs[i];
        }
    }
}

static void put_hex(char *dst, const unsigned char *p, int n)
{
    static const char h[] = "0123456789abcdef";
    int i;
    for (i = 0; i < n; i++) {
        dst[i * 2] = h[p[i] >> 4];
        dst[i * 2 + 1] = h[p[i] & 15];
    }
}

void __cdecl mainCRTStartup(void)
{
    static unsigned char buf[N];
    unsigned char dig_abc[32], dig[32];
    unsigned i;
    uint32_t sum;
    float acc = 0.f;
    char msg[220];
    int p = 0;
    DWORD wrote = 0;
    HANDLE outh = GetStdHandle(STD_OUTPUT_HANDLE);
    const char *t;
    static const unsigned char abc[] = { 'a', 'b', 'c' };
    unsigned bits;

    for (i = 0; i < N; i++)
        buf[i] = (unsigned char)((i * 131u + 17u) & 255u);
    sum = adler32(buf, N);
    sha256(abc, 3, dig_abc);
    /* Repeat the bulk hash so the timed region is the hash, not Wine startup. */
    for (i = 0; i < 8; i++)
        sha256(buf, N, dig);
    for (i = 0; i < N; i += 4)
        acc += (float)buf[i] * 0.5f + (float)buf[i + 1] * 0.25f;
    memcpy(&bits, &acc, 4);

    t = "crypt ";
    while (*t) msg[p++] = *t++;
    {
        unsigned char be[4];
        be[0] = (unsigned char)(sum >> 24);
        be[1] = (unsigned char)(sum >> 16);
        be[2] = (unsigned char)(sum >> 8);
        be[3] = (unsigned char)sum;
        put_hex(msg + p, be, 4);
        p += 8;
    }
    msg[p++] = ' ';
    put_hex(msg + p, dig_abc, 32);
    p += 64;
    msg[p++] = ' ';
    put_hex(msg + p, dig, 32);
    p += 64;
    msg[p++] = ' ';
    {
        unsigned char be[4];
        be[0] = (unsigned char)(bits >> 24);
        be[1] = (unsigned char)(bits >> 16);
        be[2] = (unsigned char)(bits >> 8);
        be[3] = (unsigned char)bits;
        put_hex(msg + p, be, 4);
        p += 8;
    }
    msg[p++] = '\r';
    msg[p++] = '\n';
    WriteFile(outh, msg, (DWORD)p, &wrote, NULL);
    ExitProcess(0);
}
