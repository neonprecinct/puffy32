/* 32-bit SSE/SSE2 suite. Output is deterministic hex so it can be
 * compared bit for bit between wow64x86 and wow64cpu. */
#include <windows.h>
#include <emmintrin.h>
#include <xmmintrin.h>
#include <string.h>

static char outb[1500000];
static unsigned outn;

static void wr(const char *s)
{
    while (*s && outn + 1 < sizeof(outb)) outb[outn++] = *s++;
}

static void hex2(unsigned v)
{
    static const char h[] = "0123456789abcdef";
    char t[3];
    t[0] = h[(v >> 4) & 15];
    t[1] = h[v & 15];
    t[2] = 0;
    wr(t);
}

static void hex8(unsigned v)
{
    int i;
    static const char h[] = "0123456789abcdef";
    char t[9];
    for (i = 0; i < 8; i++) t[i] = h[(v >> (28 - 4 * i)) & 15];
    t[8] = 0;
    wr(t);
}

static void dump(const char *name, const void *p, int n)
{
    const unsigned char *b = p;
    int i;
    wr(name);
    wr(" ");
    for (i = 0; i < n; i++) hex2(b[i]);
    wr("\n");
}

static float bits_f(unsigned u)
{
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static double bits_d(unsigned long long u)
{
    double d;
    memcpy(&d, &u, 8);
    return d;
}

/* Normals, signed zero, inf, qNaN, sNaN, denormals, large finite. */
static const unsigned fpat[] = {
    0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x3fc00000,
    0x3f000000, 0x7f800000, 0xff800000, 0x7fc00001, 0x7f800001,
    0x00800000, 0x00000001, 0x7f7fffff, 0x3eaaaaab
};
static const unsigned long long dpat[] = {
    0x0000000000000000ull, 0x8000000000000000ull,
    0x3ff0000000000000ull, 0xbff0000000000000ull,
    0x7ff0000000000000ull, 0xfff0000000000000ull,
    0x7ff8000000000001ull, 0x7ff0000000000001ull,
    0x0000000000000001ull, 0x3fd5555555555555ull
};

#define NFP (int)(sizeof(fpat) / sizeof(fpat[0]))
#define NDP (int)(sizeof(dpat) / sizeof(dpat[0]))

static void bin_ps(const char *name, __m128 (*fn)(__m128, __m128))
{
    int i, j;
    for (i = 0; i < NFP; i++) {
        for (j = 0; j < NFP; j++) {
            __m128 a = _mm_set_ps(bits_f(fpat[(i + 1) % NFP]), bits_f(fpat[(i + 2) % NFP]),
                                  bits_f(fpat[(i + 3) % NFP]), bits_f(fpat[i]));
            __m128 b = _mm_set_ps(bits_f(fpat[(j + 2) % NFP]), bits_f(fpat[(j + 1) % NFP]),
                                  bits_f(fpat[j]), bits_f(fpat[(j + 3) % NFP]));
            __m128 r = fn(a, b);
            char lab[64];
            int k = 0;
            const char *s;
            for (s = name; *s; ) lab[k++] = *s++;
            lab[k++] = ' ';
            lab[k++] = "0123456789abcdef"[i];
            lab[k++] = "0123456789abcdef"[j];
            lab[k] = 0;
            dump(lab, &r, 16);
        }
    }
}

static void bin_pd(const char *name, __m128d (*fn)(__m128d, __m128d))
{
    int i, j;
    for (i = 0; i < NDP; i++) {
        for (j = 0; j < NDP; j++) {
            __m128d a = _mm_set_pd(bits_d(dpat[(i + 1) % NDP]), bits_d(dpat[i]));
            __m128d b = _mm_set_pd(bits_d(dpat[(j + 1) % NDP]), bits_d(dpat[j]));
            __m128d r = fn(a, b);
            char lab[64];
            int k = 0;
            const char *s;
            for (s = name; *s; ) lab[k++] = *s++;
            lab[k++] = ' ';
            lab[k++] = "0123456789abcdef"[i];
            lab[k++] = "0123456789abcdef"[j];
            lab[k] = 0;
            dump(lab, &r, 16);
        }
    }
}

static void bin_ss(const char *name, __m128 (*fn)(__m128, __m128))
{
    int i, j;
    for (i = 0; i < NFP; i++) {
        for (j = 0; j < NFP; j++) {
            __m128 a = _mm_set_ps(4, 3, 2, bits_f(fpat[i]));
            __m128 b = _mm_set_ps(8, 7, 6, bits_f(fpat[j]));
            __m128 r = fn(a, b);
            char lab[64];
            int k = 0;
            const char *s;
            for (s = name; *s; ) lab[k++] = *s++;
            lab[k++] = ' ';
            lab[k++] = "0123456789abcdef"[i];
            lab[k++] = "0123456789abcdef"[j];
            lab[k] = 0;
            dump(lab, &r, 16);
        }
    }
}

static const unsigned ipat[] = {
    0x00000000, 0x00000001, 0xffffffff, 0x7fffffff, 0x80000000,
    0x00000080, 0x0000007f, 0x00ff00ff, 0x0f0f0f0f, 0x12345678,
    0x80000001, 0x7fff0000, 0xffff0001, 0x01020304
};
#define NIP (int)(sizeof(ipat) / sizeof(ipat[0]))

static __m128i ivec(int i)
{
    return _mm_set_epi32(ipat[(i + 3) % NIP], ipat[(i + 2) % NIP],
                         ipat[(i + 1) % NIP], ipat[i % NIP]);
}

static void bin_pi(const char *name, __m128i (*fn)(__m128i, __m128i))
{
    int i, j;
    for (i = 0; i < NIP; i++) {
        for (j = 0; j < 4; j++) {
            __m128i r = fn(ivec(i), ivec(i + j + 1));
            char lab[64];
            int k = 0;
            const char *s;
            for (s = name; *s; ) lab[k++] = *s++;
            lab[k++] = ' ';
            lab[k++] = "0123456789abcdef"[i];
            lab[k++] = "0123456789abcdef"[j];
            lab[k] = 0;
            dump(lab, &r, 16);
        }
    }
}

static void cvt_tests(void)
{
    int i;
    static const unsigned rcs[] = { 0x1F80, 0x3F80, 0x5F80, 0x7F80 };
    int rc, k;
    for (i = 0; i < NFP; i++) {
        __m128 s = _mm_set_ss(bits_f(fpat[i]));
        int a = _mm_cvtss_si32(s);
        int b = _mm_cvttss_si32(s);
        char lab[32];
        lab[0] = 'c'; lab[1] = 'v'; lab[2] = 't'; lab[3] = ' ';
        lab[4] = "0123456789abcdef"[i]; lab[5] = 0;
        dump(lab, &a, 4);
        lab[2] = 'T';
        dump(lab, &b, 4);
    }
    for (rc = 0; rc < 4; rc++) {
        _mm_setcsr(rcs[rc]);
        for (k = 0; k < NFP; k++) {
            int a = _mm_cvtss_si32(_mm_set_ss(bits_f(fpat[k])));
            unsigned mx = _mm_getcsr();
            char lab[40];
            int p = 0;
            const char *s = "rcvt ";
            while (*s) lab[p++] = *s++;
            lab[p++] = "0123"[rc];
            lab[p++] = "0123456789abcdef"[k];
            lab[p] = 0;
            dump(lab, &a, 4);
            wr("mx ");
            hex8(mx);
            wr("\n");
        }
    }
    _mm_setcsr(0x1F80);
}

static void denorm_tests(void)
{
    unsigned modes[] = { 0x1F80, 0x1F80 | 0x8000, 0x1F80 | 0x40, 0x1F80 | 0x8040 };
    int m, i;
    unsigned tiny[] = { 0x00000001, 0x00400000, 0x00800000, 0x00000080 };
    for (m = 0; m < 4; m++) {
        _mm_setcsr(modes[m]);
        for (i = 0; i < 4; i++) {
            __m128 a = _mm_set_ss(bits_f(tiny[i]));
            __m128 r = _mm_mul_ss(a, _mm_set_ss(2.0f));
            __m128 q = _mm_add_ss(a, a);
            unsigned mx = _mm_getcsr();
            char lab[32];
            lab[0] = 'd'; lab[1] = 'n'; lab[2] = "0123"[m]; lab[3] = "0123"[i]; lab[4] = 0;
            dump(lab, &r, 16);
            lab[0] = 'd'; lab[1] = 'a';
            dump(lab, &q, 16);
            wr("dmx ");
            hex8(mx);
            wr("\n");
        }
    }
    _mm_setcsr(0x1F80);
}

/* Deterministic LCG (Numerical Recipes). Same bits on both backends. */
static unsigned lcg_next(unsigned *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s;
}

static void random_tests(void)
{
    unsigned s = 0xC0FFEE01u;
    int n;
    for (n = 0; n < 48; n++) {
        unsigned fa[4], fb[4], ia[4], ib[4];
        unsigned long long da[2], db[2];
        int k;
        __m128 a, b, r;
        __m128d pda, pdb, pdr;
        __m128i ia128, ib128, ir;
        int cmp, ucmp;
        char lab[24];
        for (k = 0; k < 4; k++) {
            fa[k] = lcg_next(&s);
            fb[k] = lcg_next(&s);
            ia[k] = lcg_next(&s);
            ib[k] = lcg_next(&s);
        }
        /* Sprinkle the same edge values the fixed patterns use, so a
         * random draw still hits NaN, inf, and a denormal. */
        if ((n % 7) == 0) fa[0] = 0x7fc00001;
        if ((n % 7) == 1) fb[1] = 0x7f800000;
        if ((n % 7) == 2) fa[2] = 0x00000001;
        if ((n % 7) == 3) fb[3] = 0xff800000;
        memcpy(&a, fa, 16);
        memcpy(&b, fb, 16);
        memcpy(&ia128, ia, 16);
        memcpy(&ib128, ib, 16);
        da[0] = ((unsigned long long)lcg_next(&s) << 32) | lcg_next(&s);
        da[1] = ((unsigned long long)lcg_next(&s) << 32) | lcg_next(&s);
        db[0] = ((unsigned long long)lcg_next(&s) << 32) | lcg_next(&s);
        db[1] = ((unsigned long long)lcg_next(&s) << 32) | lcg_next(&s);
        if ((n % 5) == 0) da[0] = 0x7ff8000000000001ull;
        memcpy(&pda, da, 16);
        memcpy(&pdb, db, 16);

        lab[0] = 'r'; lab[1] = 'a'; lab[2] = "0123456789abcdef"[n >> 4];
        lab[3] = "0123456789abcdef"[n & 15]; lab[4] = 0;
        r = _mm_add_ps(a, b); dump(lab, &r, 16);
        lab[1] = 'd'; r = _mm_div_ps(a, b); dump(lab, &r, 16);
        lab[1] = 'n'; r = _mm_andnot_ps(a, b); dump(lab, &r, 16);
        lab[1] = 'q'; r = _mm_sqrt_ps(a); dump(lab, &r, 16);
        pdr = _mm_mul_pd(pda, pdb); lab[1] = 'm'; dump(lab, &pdr, 16);
        ir = _mm_add_epi16(ia128, ib128); lab[1] = 'w'; dump(lab, &ir, 16);
        ir = _mm_mul_epu32(ia128, ib128); lab[1] = 'u'; dump(lab, &ir, 16);
        switch (n & 7) {
        case 0: ir = _mm_shuffle_epi32(ia128, 0x1B); break;
        case 1: ir = _mm_shuffle_epi32(ia128, 0x4E); break;
        case 2: ir = _mm_shuffle_epi32(ia128, 0xB1); break;
        case 3: ir = _mm_shuffle_epi32(ia128, 0xE4); break;
        case 4: ir = _mm_shuffle_epi32(ia128, 0x00); break;
        case 5: ir = _mm_shuffle_epi32(ia128, 0xFF); break;
        case 6: ir = _mm_shuffle_epi32(ia128, 0x39); break;
        default: ir = _mm_shuffle_epi32(ia128, 0x8D); break;
        }
        lab[1] = 'h'; dump(lab, &ir, 16);
        cmp = _mm_comieq_ss(a, b);
        ucmp = _mm_ucomigt_ss(a, b);
        wr("rc ");
        hex2((unsigned)n);
        wr(" ");
        hex2((unsigned)cmp);
        hex2((unsigned)ucmp);
        wr(" ");
        hex8(_mm_getcsr());
        wr("\n");
        _mm_setcsr(0x1F80);
    }
}

static void more_tests(void)
{
    int i;
    for (i = 0; i < NFP; i++) {
        __m128 a = _mm_set_ps(bits_f(fpat[(i + 1) % NFP]), bits_f(fpat[(i + 2) % NFP]),
                              bits_f(fpat[(i + 3) % NFP]), bits_f(fpat[i]));
        __m128 b = _mm_set_ps(1.f, -2.f, 0.5f, bits_f(fpat[(i + 4) % NFP]));
        __m128d da = _mm_set_pd(bits_d(dpat[(i + 1) % NDP]), bits_d(dpat[i % NDP]));
        __m128i vi = ivec(i);
        __m128 r;
        __m128d rd;
        __m128i ri;
        int m;
        char lab[16];
        lab[0] = 'm'; lab[1] = '0' + (i % 10); lab[2] = 0;
        r = _mm_rsqrt_ps(a); lab[1] = 'r'; dump(lab, &r, 16);
        r = _mm_rcp_ps(a); lab[1] = 'c'; dump(lab, &r, 16);
        r = _mm_sqrt_ss(_mm_move_ss(a, b)); lab[1] = 's'; dump(lab, &r, 16);
        rd = _mm_sqrt_pd(da); lab[1] = 'd'; dump(lab, &rd, 16);
        rd = _mm_max_pd(da, _mm_set_pd(-1.0, 2.0)); lab[1] = 'x'; dump(lab, &rd, 16);
        r = _mm_shuffle_ps(a, b, 0x1B); lab[1] = 'h'; dump(lab, &r, 16);
        r = _mm_cvtepi32_ps(vi); lab[1] = 'v'; dump(lab, &r, 16);
        ri = _mm_cvtps_epi32(a); lab[1] = 'i'; dump(lab, &ri, 16);
        ri = _mm_sub_epi64(vi, ivec(i + 1)); lab[1] = 'q'; dump(lab, &ri, 16);
        ri = _mm_packs_epi32(vi, ivec(i + 2)); lab[1] = 'k'; dump(lab, &ri, 16);
        m = _mm_movemask_ps(a);
        wr("msk "); hex2((unsigned)i); wr(" "); hex2((unsigned)m); wr("\n");
        m = _mm_movemask_epi8(vi);
        wr("pmk "); hex2((unsigned)i); wr(" "); hex8((unsigned)m); wr("\n");
    }
    {
        __attribute__((aligned(16))) unsigned char fx[512];
        __asm__ volatile("fxsave %0" : "=m"(fx) : : "memory");
        dump("fxm", fx + 24, 4);   /* MXCSR */
        dump("fxx", fx + 160, 16); /* XMM0 */
        __asm__ volatile("fxrstor %0" : : "m"(fx) : "memory");
    }
}

static void div0_test(void)
{
    __m128 r = _mm_div_ps(_mm_set_ps(1, -1, 0, 1), _mm_set_ps(0, 0, 0, 2));
    unsigned mx;
    dump("div0", &r, 16);
    mx = _mm_getcsr();
    wr("div0mx ");
    hex8(mx);
    wr("\n");
    _mm_setcsr(0x1F80);
}

void __cdecl mainCRTStartup(void)
{
    HANDLE out;
    DWORD wrote = 0;
    bin_ps("addps", _mm_add_ps);
    bin_ps("subps", _mm_sub_ps);
    bin_ps("mulps", _mm_mul_ps);
    bin_ps("divps", _mm_div_ps);
    bin_ps("minps", _mm_min_ps);
    bin_ps("maxps", _mm_max_ps);
    bin_ps("andps", _mm_and_ps);
    bin_ps("andnps", _mm_andnot_ps);
    bin_ps("orps", _mm_or_ps);
    bin_ps("xorps", _mm_xor_ps);
    bin_ps("cmpeqps", _mm_cmpeq_ps);
    bin_ps("cmpltps", _mm_cmplt_ps);
    bin_ps("cmpunordps", _mm_cmpunord_ps);
    bin_ss("addss", _mm_add_ss);
    bin_ss("mulss", _mm_mul_ss);
    bin_ss("divss", _mm_div_ss);
    bin_ss("minss", _mm_min_ss);
    bin_ss("maxss", _mm_max_ss);
    bin_pd("addpd", _mm_add_pd);
    bin_pd("mulpd", _mm_mul_pd);
    bin_pd("divpd", _mm_div_pd);
    bin_pd("minpd", _mm_min_pd);
    bin_pi("paddb", _mm_add_epi8);
    bin_pi("paddw", _mm_add_epi16);
    bin_pi("paddd", _mm_add_epi32);
    bin_pi("paddq", _mm_add_epi64);
    bin_pi("psubb", _mm_sub_epi8);
    bin_pi("psubw", _mm_sub_epi16);
    bin_pi("paddusb", _mm_adds_epu8);
    bin_pi("psubsw", _mm_subs_epi16);
    bin_pi("pmullw", _mm_mullo_epi16);
    bin_pi("pmulhw", _mm_mulhi_epi16);
    bin_pi("pmulhuw", _mm_mulhi_epu16);
    bin_pi("pmuludq", _mm_mul_epu32);
    bin_pi("pmaddwd", _mm_madd_epi16);
    bin_pi("psadbw", _mm_sad_epu8);
    bin_pi("pavgb", _mm_avg_epu8);
    bin_pi("pminub", _mm_min_epu8);
    bin_pi("pmaxsw", _mm_max_epi16);
    bin_pi("pcmpeqb", _mm_cmpeq_epi8);
    bin_pi("pcmpgtw", _mm_cmpgt_epi16);
    bin_pi("packsswb", _mm_packs_epi16);
    bin_pi("packuswb", _mm_packus_epi16);
    bin_pi("punpcklbw", _mm_unpacklo_epi8);
    bin_pi("punpcklqdq", _mm_unpacklo_epi64);
    bin_pi("pand", _mm_and_si128);
    bin_pi("pandn", _mm_andnot_si128);
    bin_pi("por", _mm_or_si128);
    bin_pi("pxor", _mm_xor_si128);
    {
        int i;
        for (i = 0; i < NFP; i++) {
            __m128 r = _mm_sqrt_ps(_mm_set1_ps(bits_f(fpat[i])));
            char lab[16];
            lab[0] = 's'; lab[1] = 'q'; lab[2] = "0123456789abcdef"[i]; lab[3] = 0;
            dump(lab, &r, 16);
        }
        for (i = 0; i < NIP; i++) {
            __m128i r = _mm_shuffle_epi32(ivec(i), 0x1B);
            char lab[16];
            lab[0] = 's'; lab[1] = 'h'; lab[2] = "0123456789abcdef"[i]; lab[3] = 0;
            dump(lab, &r, 16);
            r = _mm_slli_epi16(ivec(i), 3);
            lab[1] = 'l';
            dump(lab, &r, 16);
            r = _mm_srli_si128(ivec(i), 2);
            lab[1] = 'r';
            dump(lab, &r, 16);
            r = _mm_unpacklo_ps(_mm_castsi128_ps(ivec(i)), _mm_castsi128_ps(ivec(i + 1)));
            lab[1] = 'u';
            dump(lab, &r, 16);
        }
    }
    cvt_tests();
    denorm_tests();
    random_tests();
    more_tests();
    div0_test();
    wr("DONE\n");
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    WriteFile(out, outb, outn, &wrote, NULL);
    ExitProcess(0);
}
