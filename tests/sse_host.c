/* Interpreter vs host-intrinsic checks for SSE/SSE2 wiring. */
#include "../src/x86.h"

#include <emmintrin.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static int fails;

static void expect(const char *what, int cond)
{
    if (!cond) {
        fprintf(stderr, "FAIL %s\n", what);
        fails++;
    }
}

static int same16(const void *a, const void *b)
{
    return memcmp(a, b, 16) == 0;
}

static struct x86cpu *boot(void *mem, uint32_t base)
{
    struct x86cpu *cpu = calloc(1, sizeof(*cpu));
    x86_reset(cpu);
    cpu->r[X86_ESP] = base + 0xf000;
    cpu->eip = base;
    return cpu;
}

static void run(struct x86cpu *cpu, void *mem, uint32_t base, const uint8_t *code, int n)
{
    uint8_t hlt = 0xF4;
    memcpy((uint8_t *)mem, code, (size_t)n);
    memcpy((uint8_t *)mem + n, &hlt, 1);
    x86_invalidate(base, 64);
    cpu->eip = base;
    cpu->stop = X86_RUN_OK;
    x86_run(cpu);
}

int main(void)
{
    void *mem = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    uint32_t base;
    struct x86cpu *cpu;
    __m128 a, b, expect_ps;
    __m128d ad, bd;
    __m128i ai, bi, expect_i;
    float f[4], g[4];
    uint8_t code[32];

    if (mem == MAP_FAILED) return 1;
    base = (uint32_t)(uintptr_t)mem;
    cpu = boot(mem, base);

    f[0] = 1; f[1] = 2; f[2] = 3; f[3] = 4;
    g[0] = 10; g[1] = -1; g[2] = 0.5f; g[3] = 7;
    memcpy(cpu->xmm[0], f, 16);
    memcpy(cpu->xmm[1], g, 16);
    /* addps xmm0, xmm1 */
    code[0] = 0x0f; code[1] = 0x58; code[2] = 0xC1;
    run(cpu, mem, base, code, 3);
    memcpy(&a, f, 16);
    memcpy(&b, g, 16);
    expect_ps = _mm_add_ps(a, b);
    expect("addps", same16(cpu->xmm[0], &expect_ps));

    /* addss must keep the upper lanes of xmm0 */
    memcpy(cpu->xmm[0], f, 16);
    memcpy(cpu->xmm[1], g, 16);
    code[0] = 0xF3; code[1] = 0x0f; code[2] = 0x58; code[3] = 0xC1;
    run(cpu, mem, base, code, 4);
    memcpy(&a, f, 16);
    memcpy(&b, g, 16);
    expect_ps = _mm_add_ss(a, b);
    expect("addss", same16(cpu->xmm[0], &expect_ps));

    /* paddw xmm0, xmm1 */
    {
        uint16_t x[8] = {1, 2, 0xffff, 100, 7, 8, 9, 10};
        uint16_t y[8] = {5, 0xffff, 2, 50, 1, 1, 1, 1};
        memcpy(cpu->xmm[0], x, 16);
        memcpy(cpu->xmm[1], y, 16);
        code[0] = 0x66; code[1] = 0x0f; code[2] = 0xFD; code[3] = 0xC1;
        run(cpu, mem, base, code, 4);
        memcpy(&ai, x, 16);
        memcpy(&bi, y, 16);
        expect_i = _mm_add_epi16(ai, bi);
        expect("paddw", same16(cpu->xmm[0], &expect_i));
    }

    /* pshufd xmm0, xmm1, 0x1B */
    {
        uint32_t y[4] = {0x11111111, 0x22222222, 0x33333333, 0x44444444};
        memcpy(cpu->xmm[1], y, 16);
        code[0] = 0x66; code[1] = 0x0f; code[2] = 0x70; code[3] = 0xC1; code[4] = 0x1B;
        run(cpu, mem, base, code, 5);
        memcpy(&bi, y, 16);
        expect_i = _mm_shuffle_epi32(bi, 0x1B);
        expect("pshufd", same16(cpu->xmm[0], &expect_i));
    }

    /* comiss: 1 < 2 sets CF */
    {
        float z[4] = {1, 0, 0, 0};
        float w[4] = {2, 0, 0, 0};
        memcpy(cpu->xmm[0], z, 16);
        memcpy(cpu->xmm[1], w, 16);
        cpu->eflags = 0x202;
        code[0] = 0x0f; code[1] = 0x2f; code[2] = 0xC1;
        run(cpu, mem, base, code, 3);
        expect("comiss cf", (cpu->eflags & X86_CF) != 0);
        expect("comiss zf", (cpu->eflags & X86_ZF) == 0);
    }

    /* ucomiss NaN sets ZF PF CF */
    {
        float z[4] = {NAN, 0, 0, 0};
        float w[4] = {1, 0, 0, 0};
        memcpy(cpu->xmm[0], z, 16);
        memcpy(cpu->xmm[1], w, 16);
        cpu->mxcsr = 0x1F80;
        code[0] = 0x0f; code[1] = 0x2e; code[2] = 0xC1;
        run(cpu, mem, base, code, 3);
        expect("ucomiss nan", (cpu->eflags & (X86_CF | X86_ZF | X86_PF)) == (X86_CF | X86_ZF | X86_PF));
        expect("ucomiss no fault", cpu->stop == X86_RUN_FAULT && cpu->eip == base + 3);
    }

    /* cvttss2si eax, xmm0 of 1.9 -> 1 */
    {
        float z[4] = {1.9f, 0, 0, 0};
        memcpy(cpu->xmm[0], z, 16);
        code[0] = 0xF3; code[1] = 0x0f; code[2] = 0x2c; code[3] = 0xC0;
        run(cpu, mem, base, code, 4);
        expect("cvttss2si", cpu->r[X86_EAX] == 1);
    }

    /* ldmxcsr truncate, cvtss2si of 1.9 -> 1 */
    {
        float z[4] = {1.9f, 0, 0, 0};
        uint32_t mx = 0x7F80; /* RC = toward zero (3), exceptions masked. bits 13-14 = 11 -> 0x6000, masks 0x1F80 = 0x7F80 */
        memcpy(cpu->xmm[0], z, 16);
        *(uint32_t *)((uint8_t *)mem + 0x200) = mx;
        /* ldmxcsr [base+0x200] = 0F AE 15 disp32 */
        code[0] = 0x0f; code[1] = 0xae; code[2] = 0x15;
        {
            uint32_t addr = base + 0x200;
            memcpy(code + 3, &addr, 4);
        }
        /* cvtss2si eax, xmm0 */
        code[7] = 0xF3; code[8] = 0x0f; code[9] = 0x2d; code[10] = 0xC0;
        run(cpu, mem, base, code, 11);
        expect("cvt trunc", cpu->r[X86_EAX] == 1);
        expect("mxcsr rc", (cpu->mxcsr & 0x6000) == 0x6000);
    }

    /* addpd */
    {
        double x[2] = {1.5, -2.25};
        double y[2] = {0.5, 4.0};
        memcpy(cpu->xmm[0], x, 16);
        memcpy(cpu->xmm[1], y, 16);
        code[0] = 0x66; code[1] = 0x0f; code[2] = 0x58; code[3] = 0xC1;
        run(cpu, mem, base, code, 4);
        memcpy(&ad, x, 16);
        memcpy(&bd, y, 16);
        ad = _mm_add_pd(ad, bd);
        expect("addpd", same16(cpu->xmm[0], &ad));
    }

    /* pmovmskb */
    {
        uint8_t b[16] = {0x80, 0x01, 0x80, 0, 0, 0, 0, 0, 0xff, 0, 0, 0, 0, 0, 0, 0x80};
        memcpy(cpu->xmm[1], b, 16);
        code[0] = 0x66; code[1] = 0x0f; code[2] = 0xd7; code[3] = 0xC1; /* eax, xmm1 */
        run(cpu, mem, base, code, 4);
        memcpy(&bi, b, 16);
        expect("pmovmskb", cpu->r[X86_EAX] == (uint32_t)_mm_movemask_epi8(bi));
    }

    /* fxsave / fxrstor keeps xmm0 */
    {
        float z[4] = {3, 4, 5, 6};
        memcpy(cpu->xmm[0], z, 16);
        cpu->mxcsr = 0x1F80;
        /* fxsave [base+0x400] */
        {
            uint32_t addr = base + 0x400;
            code[0] = 0x0f; code[1] = 0xae; code[2] = 0x05;
            memcpy(code + 3, &addr, 4);
        }
        run(cpu, mem, base, code, 7);
        memset(cpu->xmm[0], 0, 16);
        code[2] = 0x0d; /* fxrstor m32 /1 : modrm 00 001 101 = 0x0D */
        run(cpu, mem, base, code, 7);
        expect("fxrstor", same16(cpu->xmm[0], z));
    }

    printf(fails ? "%d failed\n" : "sse host ok\n", fails);
    return fails ? 1 : 0;
}
