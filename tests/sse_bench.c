/* Float and integer-SIMD work, compiled -msse2 -mfpmath=sse.
 * Prints a checksum. Timed against native wow64cpu. */
#include <windows.h>
#include <emmintrin.h>
#include <string.h>

enum { N = 2000000 };

void __cdecl mainCRTStartup(void)
{
    static float a[N], b[N], c[N];
    unsigned i, acc = 1;
    __m128 v = _mm_setzero_ps();
    __m128i s = _mm_setzero_si128();
    char msg[80];
    int p = 0;
    DWORD wrote = 0;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    static const char hexd[] = "0123456789abcdef";

    for (i = 0; i < N; i++) {
        a[i] = (float)((i * 17) % 1000) * 0.001f;
        b[i] = (float)((i * 13) % 100) * 0.01f;
    }
    /* Scalar saxpy. -mfpmath=sse turns this into mulss/addss. */
    for (i = 0; i < N; i++)
        c[i] = a[i] * b[i] + a[i] + 0.5f;
    for (i = 0; i < N; i += 4) {
        v = _mm_add_ps(v, _mm_loadu_ps(&c[i]));
        s = _mm_add_epi32(s, _mm_loadu_si128((const __m128i *)(const void *)&a[i]));
    }
    {
        float lane[4];
        unsigned lanes[4];
        _mm_storeu_ps(lane, v);
        _mm_storeu_si128((__m128i *)(void *)lanes, s);
        acc = *(unsigned *)&lane[0] ^ *(unsigned *)&lane[1]
            ^ *(unsigned *)&lane[2] ^ *(unsigned *)&lane[3]
            ^ lanes[0] ^ lanes[1] ^ lanes[2] ^ lanes[3];
    }
    {
        const char *t = "ssebench ";
        while (*t) msg[p++] = *t++;
        for (i = 0; i < 8; i++)
            msg[p++] = hexd[(acc >> (28 - 4 * i)) & 0xf];
        msg[p++] = '\r';
        msg[p++] = '\n';
    }
    WriteFile(out, msg, (DWORD)p, &wrote, NULL);
    ExitProcess(0);
}
