/*
 * SSE and SSE2 for the i386 interpreter.
 *
 * Each guest instruction is decoded and then performed with the host's
 * SSE2 unit (one operation, then MXCSR is restored). Nothing is copied
 * into an executable buffer. The host is x86_64, which has SSE2; that is
 * the CPU Wine is running on, not a translator.
 *
 * Prefix id: 0 none, 1 = 66, 2 = F2, 3 = F3. The last of those wins,
 * matching the hardware.
 *
 * MMX (mm0-mm7) is implemented for the SSE/SSE2 opcodes that read or
 * write those registers. It is not aliased with the x87 stack.
 */

#include "x86.h"

#include <emmintrin.h>
#include <string.h>

/* MXCSR: flags 0-5, DAZ 6, masks 7-12, RC 13-14, FTZ 15. */
#define MXCSR_FLAGS 0x3fu
#define MXCSR_DAZ   0x40u
#define MXCSR_RCFTZ 0xE000u
#define MXCSR_MASKS 0x1F80u
#define MXCSR_KNOWN 0xFFFFu

static int gp(struct x86cpu *cpu, uint32_t start, const char *why)
{
    x86_unimpl(cpu, start, why);
    cpu->stop = X86_RUN_FAULT;
    return -1;
}

/* Leave the guest control word installed across a run of SSE ops.
 * LDMXCSR is serializing; doing it on every instruction dominated the
 * saxpy loop. Sticky flags stay in the hardware register until a flush
 * (stmxcsr, fxsave, a syscall, or the interpreter returning to Wine). */
void x86_mxcsr_capture(struct x86cpu *cpu)
{
    if (cpu->host_mxcsr_valid) return;
    cpu->host_mxcsr = _mm_getcsr();
    cpu->host_mxcsr_valid = 1;
}

void x86_mxcsr_arm(struct x86cpu *cpu)
{
    uint32_t ctrl = cpu->mxcsr & (MXCSR_DAZ | MXCSR_RCFTZ);
    x86_mxcsr_capture(cpu);
    if (cpu->mxcsr_live && cpu->mxcsr_ctrl == ctrl) return;
    if (cpu->mxcsr_live) {
        uint32_t after = _mm_getcsr();
        cpu->mxcsr |= after & MXCSR_FLAGS;
    }
    _mm_setcsr((cpu->mxcsr & (MXCSR_DAZ | MXCSR_RCFTZ | MXCSR_FLAGS)) | MXCSR_MASKS);
    cpu->mxcsr_ctrl = ctrl;
    cpu->mxcsr_live = 1;
}

void x86_mxcsr_flush(struct x86cpu *cpu)
{
    uint32_t after, neu, masks;
    if (!cpu->mxcsr_live) return;
    after = _mm_getcsr();
    neu = after & MXCSR_FLAGS;
    masks = (cpu->mxcsr >> 7) & MXCSR_FLAGS;
    cpu->mxcsr |= neu;
    if (cpu->host_mxcsr_valid) _mm_setcsr(cpu->host_mxcsr);
    cpu->mxcsr_live = 0;
    if (neu & ~masks) gp(cpu, cpu->eip, "mxcsr");
}

static uint32_t mxcsr_begin(struct x86cpu *cpu)
{
    x86_mxcsr_arm(cpu);
    return 0;
}

static int mxcsr_end(struct x86cpu *cpu, uint32_t saved, uint32_t start)
{
    (void)cpu;
    (void)saved;
    (void)start;
    return 0;
}

static __m128 ps_ld(const void *p)
{
    __m128 v;
    memcpy(&v, p, 16);
    return v;
}

static __m128d pd_ld(const void *p)
{
    __m128d v;
    memcpy(&v, p, 16);
    return v;
}

static __m128i pi_ld(const void *p)
{
    __m128i v;
    memcpy(&v, p, 16);
    return v;
}

static void ps_st(void *p, __m128 v) { memcpy(p, &v, 16); }
static void pd_st(void *p, __m128d v) { memcpy(p, &v, 16); }
static void pi_st(void *p, __m128i v) { memcpy(p, &v, 16); }

static int mem16(struct x86cpu *cpu, struct x86_ea *ea, int align, uint32_t start)
{
    if (ea->is_reg) return 0;
    if (align && (ea->addr & 15)) return gp(cpu, start, "align");
    return 0;
}

static __m128 xmm_ps(struct x86cpu *cpu, int i) { return ps_ld(cpu->xmm[i & 7]); }
static __m128d xmm_pd(struct x86cpu *cpu, int i) { return pd_ld(cpu->xmm[i & 7]); }
static __m128i xmm_pi(struct x86cpu *cpu, int i) { return pi_ld(cpu->xmm[i & 7]); }

static void set_xmm_ps(struct x86cpu *cpu, int i, __m128 v) { ps_st(cpu->xmm[i & 7], v); }
static void set_xmm_pd(struct x86cpu *cpu, int i, __m128d v) { pd_st(cpu->xmm[i & 7], v); }
static void set_xmm_pi(struct x86cpu *cpu, int i, __m128i v) { pi_st(cpu->xmm[i & 7], v); }

static __m128i mm_pi(struct x86cpu *cpu, int i)
{
    __m128i v = _mm_setzero_si128();
    memcpy(&v, &cpu->mm[i & 7], 8);
    return v;
}

static void set_mm(struct x86cpu *cpu, int i, __m128i v)
{
    memcpy(&cpu->mm[i & 7], &v, 8);
}

static int load_pi(struct x86cpu *cpu, struct x86_ea *ea, int mand, __m128i *out, uint32_t start)
{
    if (mand == X86_MAND_66) {
        if (mem16(cpu, ea, 0, start)) return -1;
        if (ea->is_reg) *out = xmm_pi(cpu, ea->reg);
        else *out = pi_ld(x86_guest_ptr(ea->addr));
        return 0;
    }
    if (ea->is_reg) *out = mm_pi(cpu, ea->reg);
    else {
        __m128i v = _mm_setzero_si128();
        memcpy(&v, x86_guest_ptr(ea->addr), 8);
        *out = v;
    }
    return 0;
}

static int store_pi(struct x86cpu *cpu, struct x86_ea *ea, int mand, __m128i v, uint32_t start)
{
    if (mand == X86_MAND_66) {
        if (!ea->is_reg && mem16(cpu, ea, 0, start)) return -1;
        if (ea->is_reg) set_xmm_pi(cpu, ea->reg, v);
        else pi_st(x86_guest_ptr(ea->addr), v);
        return 0;
    }
    if (ea->is_reg) set_mm(cpu, ea->reg, v);
    else memcpy(x86_guest_ptr(ea->addr), &v, 8);
    return 0;
}

static void flags_logic_clear_oszap(struct x86cpu *cpu, uint32_t fl)
{
    cpu->eflags &= ~(X86_CF | X86_PF | X86_AF | X86_ZF | X86_SF | X86_OF);
    cpu->eflags |= fl & (X86_CF | X86_PF | X86_ZF);
    cpu->eflags |= 2;
}

static int comis(struct x86cpu *cpu, int mand, __m128d dst, __m128d src, int pd, uint32_t start)
{
    uint32_t saved = mxcsr_begin(cpu);
    uint64_t fl = 0;
    if (pd) {
        if (mand == X86_MAND_66)
            __asm__ volatile("comisd %[s], %[d]\n\tpushfq\n\tpopq %[f]"
                             : [f] "=r"(fl) : [d] "x"(dst), [s] "x"(src) : "cc");
        else
            __asm__ volatile("ucomisd %[s], %[d]\n\tpushfq\n\tpopq %[f]"
                             : [f] "=r"(fl) : [d] "x"(dst), [s] "x"(src) : "cc");
    } else {
        __m128 a = _mm_castpd_ps(dst), b = _mm_castpd_ps(src);
        if (mand == X86_MAND_NONE)
            __asm__ volatile("comiss %[s], %[d]\n\tpushfq\n\tpopq %[f]"
                             : [f] "=r"(fl) : [d] "x"(a), [s] "x"(b) : "cc");
        else
            __asm__ volatile("ucomiss %[s], %[d]\n\tpushfq\n\tpopq %[f]"
                             : [f] "=r"(fl) : [d] "x"(a), [s] "x"(b) : "cc");
    }
    flags_logic_clear_oszap(cpu, (uint32_t)fl);
    return mxcsr_end(cpu, saved, start);
}

static __m128 ss_mem(uint32_t addr)
{
    float f;
    memcpy(&f, x86_guest_ptr(addr), 4);
    return _mm_load_ss(&f);
}

static __m128d sd_mem(uint32_t addr)
{
    double d;
    memcpy(&d, x86_guest_ptr(addr), 8);
    return _mm_load_sd(&d);
}

static int cmp_ps(struct x86cpu *cpu, int mand, __m128 a, __m128 b, __m128 *dst, unsigned imm, int scalar)
{
    imm &= 7;
    if (!scalar) {
        switch (imm) {
        case 0: *dst = _mm_cmpeq_ps(a, b); break;
        case 1: *dst = _mm_cmplt_ps(a, b); break;
        case 2: *dst = _mm_cmple_ps(a, b); break;
        case 3: *dst = _mm_cmpunord_ps(a, b); break;
        case 4: *dst = _mm_cmpneq_ps(a, b); break;
        case 5: *dst = _mm_cmpnlt_ps(a, b); break;
        case 6: *dst = _mm_cmpnle_ps(a, b); break;
        default: *dst = _mm_cmpord_ps(a, b); break;
        }
    } else {
        __m128 r;
        switch (imm) {
        case 0: r = _mm_cmpeq_ss(a, b); break;
        case 1: r = _mm_cmplt_ss(a, b); break;
        case 2: r = _mm_cmple_ss(a, b); break;
        case 3: r = _mm_cmpunord_ss(a, b); break;
        case 4: r = _mm_cmpneq_ss(a, b); break;
        case 5: r = _mm_cmpnlt_ss(a, b); break;
        case 6: r = _mm_cmpnle_ss(a, b); break;
        default: r = _mm_cmpord_ss(a, b); break;
        }
        *dst = r;
    }
    (void)cpu;
    (void)mand;
    return 0;
}

static int cmp_pd(struct x86cpu *cpu, __m128d a, __m128d b, __m128d *dst, unsigned imm, int scalar)
{
    imm &= 7;
    if (!scalar) {
        switch (imm) {
        case 0: *dst = _mm_cmpeq_pd(a, b); break;
        case 1: *dst = _mm_cmplt_pd(a, b); break;
        case 2: *dst = _mm_cmple_pd(a, b); break;
        case 3: *dst = _mm_cmpunord_pd(a, b); break;
        case 4: *dst = _mm_cmpneq_pd(a, b); break;
        case 5: *dst = _mm_cmpnlt_pd(a, b); break;
        case 6: *dst = _mm_cmpnle_pd(a, b); break;
        default: *dst = _mm_cmpord_pd(a, b); break;
        }
    } else {
        switch (imm) {
        case 0: *dst = _mm_cmpeq_sd(a, b); break;
        case 1: *dst = _mm_cmplt_sd(a, b); break;
        case 2: *dst = _mm_cmple_sd(a, b); break;
        case 3: *dst = _mm_cmpunord_sd(a, b); break;
        case 4: *dst = _mm_cmpneq_sd(a, b); break;
        case 5: *dst = _mm_cmpnlt_sd(a, b); break;
        case 6: *dst = _mm_cmpnle_sd(a, b); break;
        default: *dst = _mm_cmpord_sd(a, b); break;
        }
    }
    (void)cpu;
    return 0;
}

/* Runtime counts. Intrinsics that require a constant immediate are avoided. */
static __m128i sh_w(__m128i a, __m128i count, int kind)
{
    if (kind == 0) return _mm_srl_epi16(a, count);
    if (kind == 1) return _mm_sra_epi16(a, count);
    return _mm_sll_epi16(a, count);
}

static __m128i sh_d(__m128i a, __m128i count, int kind)
{
    if (kind == 0) return _mm_srl_epi32(a, count);
    if (kind == 1) return _mm_sra_epi32(a, count);
    return _mm_sll_epi32(a, count);
}

static __m128i sh_q(__m128i a, __m128i count, int kind)
{
    if (kind == 0) return _mm_srl_epi64(a, count);
    return _mm_sll_epi64(a, count);
}

static __m128i shuf_bytes(__m128i a, int imm, int lane)
{
    /* pshuflw lane=0 (low 64), pshufhw lane=1 (high 64). imm selects words. */
    uint16_t w[8], o[8];
    int base = lane ? 4 : 0;
    int i;
    memcpy(w, &a, 16);
    memcpy(o, w, 16);
    for (i = 0; i < 4; i++)
        o[base + i] = w[base + ((imm >> (2 * i)) & 3)];
    memcpy(&a, o, 16);
    return a;
}

static __m128i pshufd_imm(__m128i a, int imm)
{
    uint32_t d[4], o[4];
    int i;
    memcpy(d, &a, 16);
    for (i = 0; i < 4; i++)
        o[i] = d[(imm >> (2 * i)) & 3];
    memcpy(&a, o, 16);
    return a;
}

static __m128i pslldq(__m128i a, int imm)
{
    uint8_t b[16], o[16];
    if (imm >= 16) return _mm_setzero_si128();
    if (imm < 0) imm = 0;
    memcpy(b, &a, 16);
    memset(o, 0, 16);
    memcpy(o + imm, b, (size_t)(16 - imm));
    memcpy(&a, o, 16);
    return a;
}

static __m128i psrldq(__m128i a, int imm)
{
    uint8_t b[16], o[16];
    if (imm >= 16) return _mm_setzero_si128();
    if (imm < 0) imm = 0;
    memcpy(b, &a, 16);
    memset(o, 0, 16);
    memcpy(o, b + imm, (size_t)(16 - imm));
    memcpy(&a, o, 16);
    return a;
}

static int binary_pi(struct x86cpu *cpu, struct x86_ea *ea, int reg, int mand,
                      __m128i (*op)(__m128i, __m128i), uint32_t start)
{
    __m128i a, b, r;
    if (mand == X86_MAND_66) a = xmm_pi(cpu, reg);
    else a = mm_pi(cpu, reg);
    if (load_pi(cpu, ea, mand, &b, start)) return -1;
    r = op(a, b);
    if (mand == X86_MAND_66) set_xmm_pi(cpu, reg, r);
    else set_mm(cpu, reg, r);
    return 0;
}

#define BIN(name, intrinsic) \
    static __m128i name(__m128i a, __m128i b) { return intrinsic(a, b); }

BIN(op_paddb, _mm_add_epi8)
BIN(op_paddw, _mm_add_epi16)
BIN(op_paddd, _mm_add_epi32)
BIN(op_paddq, _mm_add_epi64)
BIN(op_paddsb, _mm_adds_epi8)
BIN(op_paddsw, _mm_adds_epi16)
BIN(op_paddusb, _mm_adds_epu8)
BIN(op_paddusw, _mm_adds_epu16)
BIN(op_psubb, _mm_sub_epi8)
BIN(op_psubw, _mm_sub_epi16)
BIN(op_psubd, _mm_sub_epi32)
BIN(op_psubq, _mm_sub_epi64)
BIN(op_psubsb, _mm_subs_epi8)
BIN(op_psubsw, _mm_subs_epi16)
BIN(op_psubusb, _mm_subs_epu8)
BIN(op_psubusw, _mm_subs_epu16)
BIN(op_pmullw, _mm_mullo_epi16)
BIN(op_pmulhw, _mm_mulhi_epi16)
BIN(op_pmulhuw, _mm_mulhi_epu16)
BIN(op_pmuludq, _mm_mul_epu32)
BIN(op_pmaddwd, _mm_madd_epi16)
BIN(op_psadbw, _mm_sad_epu8)
BIN(op_pavgb, _mm_avg_epu8)
BIN(op_pavgw, _mm_avg_epu16)
BIN(op_pminub, _mm_min_epu8)
BIN(op_pmaxub, _mm_max_epu8)
BIN(op_pminsw, _mm_min_epi16)
BIN(op_pmaxsw, _mm_max_epi16)
BIN(op_pcmpeqb, _mm_cmpeq_epi8)
BIN(op_pcmpeqw, _mm_cmpeq_epi16)
BIN(op_pcmpeqd, _mm_cmpeq_epi32)
BIN(op_pcmpgtb, _mm_cmpgt_epi8)
BIN(op_pcmpgtw, _mm_cmpgt_epi16)
BIN(op_pcmpgtd, _mm_cmpgt_epi32)
BIN(op_packsswb, _mm_packs_epi16)
BIN(op_packssdw, _mm_packs_epi32)
BIN(op_packuswb, _mm_packus_epi16)
BIN(op_punpcklbw, _mm_unpacklo_epi8)
BIN(op_punpcklwd, _mm_unpacklo_epi16)
BIN(op_punpckldq, _mm_unpacklo_epi32)
BIN(op_punpcklqdq, _mm_unpacklo_epi64)
BIN(op_punpckhbw, _mm_unpackhi_epi8)
BIN(op_punpckhwd, _mm_unpackhi_epi16)
BIN(op_punpckhdq, _mm_unpackhi_epi32)
BIN(op_punpckhqdq, _mm_unpackhi_epi64)
BIN(op_pand, _mm_and_si128)
BIN(op_pandn, _mm_andnot_si128)
BIN(op_por, _mm_or_si128)
BIN(op_pxor, _mm_xor_si128)
BIN(op_psrlw, _mm_srl_epi16)
BIN(op_psrld, _mm_srl_epi32)
BIN(op_psrlq, _mm_srl_epi64)
BIN(op_psraw, _mm_sra_epi16)
BIN(op_psrad, _mm_sra_epi32)
BIN(op_psllw, _mm_sll_epi16)
BIN(op_pslld, _mm_sll_epi32)
BIN(op_psllq, _mm_sll_epi64)

static int do_int(struct x86cpu *cpu, unsigned op, int mand, struct x86_ea *ea, int reg, uint32_t start)
{
    __m128i (*fn)(__m128i, __m128i) = 0;
    /* punpcklqdq/hqdq and paddq/psubq/pmuludq exist for MMX too in SSE2,
     * except punpckl/hqdq which are XMM-only. */
    switch (op) {
    case 0x60: fn = op_punpcklbw; break;
    case 0x61: fn = op_punpcklwd; break;
    case 0x62: fn = op_punpckldq; break;
    case 0x63: fn = op_packsswb; break;
    case 0x64: fn = op_pcmpgtb; break;
    case 0x65: fn = op_pcmpgtw; break;
    case 0x66: fn = op_pcmpgtd; break;
    case 0x67: fn = op_packuswb; break;
    case 0x68: fn = op_punpckhbw; break;
    case 0x69: fn = op_punpckhwd; break;
    case 0x6A: fn = op_punpckhdq; break;
    case 0x6B: fn = op_packssdw; break;
    case 0x6C: if (mand != X86_MAND_66) return 0; fn = op_punpcklqdq; break;
    case 0x6D: if (mand != X86_MAND_66) return 0; fn = op_punpckhqdq; break;
    case 0x74: fn = op_pcmpeqb; break;
    case 0x75: fn = op_pcmpeqw; break;
    case 0x76: fn = op_pcmpeqd; break;
    case 0xD1: fn = op_psrlw; break;
    case 0xD2: fn = op_psrld; break;
    case 0xD3: fn = op_psrlq; break;
    case 0xD4: fn = op_paddq; break;
    case 0xD5: fn = op_pmullw; break;
    case 0xD8: fn = op_psubusb; break;
    case 0xD9: fn = op_psubusw; break;
    case 0xDA: fn = op_pminub; break;
    case 0xDB: fn = op_pand; break;
    case 0xDC: fn = op_paddusb; break;
    case 0xDD: fn = op_paddusw; break;
    case 0xDE: fn = op_pmaxub; break;
    case 0xDF: fn = op_pandn; break;
    case 0xE0: fn = op_pavgb; break;
    case 0xE1: fn = op_psraw; break;
    case 0xE2: fn = op_psrad; break;
    case 0xE3: fn = op_pavgw; break;
    case 0xE4: fn = op_pmulhuw; break;
    case 0xE5: fn = op_pmulhw; break;
    case 0xE8: fn = op_psubsb; break;
    case 0xE9: fn = op_psubsw; break;
    case 0xEA: fn = op_pminsw; break;
    case 0xEB: fn = op_por; break;
    case 0xEC: fn = op_paddsb; break;
    case 0xED: fn = op_paddsw; break;
    case 0xEE: fn = op_pmaxsw; break;
    case 0xEF: fn = op_pxor; break;
    case 0xF1: fn = op_psllw; break;
    case 0xF2: fn = op_pslld; break;
    case 0xF3: fn = op_psllq; break;
    case 0xF4: fn = op_pmuludq; break;
    case 0xF5: fn = op_pmaddwd; break;
    case 0xF6: fn = op_psadbw; break;
    case 0xF8: fn = op_psubb; break;
    case 0xF9: fn = op_psubw; break;
    case 0xFA: fn = op_psubd; break;
    case 0xFB: fn = op_psubq; break;
    case 0xFC: fn = op_paddb; break;
    case 0xFD: fn = op_paddw; break;
    case 0xFE: fn = op_paddd; break;
    default: return 0;
    }
    if (mand != X86_MAND_NONE && mand != X86_MAND_66) return 0;
    return binary_pi(cpu, ea, reg, mand == X86_MAND_66 ? X86_MAND_66 : X86_MAND_NONE, fn, start) ? -1 : 1;
}

static int imm_shift(struct x86cpu *cpu, unsigned op, int mand, struct x86_ea *ea, int reg, uint32_t start)
{
    unsigned imm = x86_fetch8(cpu);
    __m128i a, r, count;
    int xmm = (mand == X86_MAND_66);
    if (mand != X86_MAND_NONE && mand != X86_MAND_66) return 0;
    if (!ea->is_reg) return gp(cpu, start, "shift");
    a = xmm ? xmm_pi(cpu, ea->reg) : mm_pi(cpu, ea->reg);
    count = _mm_cvtsi32_si128((int)imm);
    r = a;
    if (op == 0x71) {
        if (reg == 2) r = sh_w(a, count, 0);
        else if (reg == 4) r = sh_w(a, count, 1);
        else if (reg == 6) r = sh_w(a, count, 2);
        else return 0;
    } else if (op == 0x72) {
        if (reg == 2) r = sh_d(a, count, 0);
        else if (reg == 4) r = sh_d(a, count, 1);
        else if (reg == 6) r = sh_d(a, count, 2);
        else return 0;
    } else {
        if (reg == 2) r = sh_q(a, count, 0);
        else if (reg == 3 && xmm) r = psrldq(a, (int)imm);
        else if (reg == 6) r = sh_q(a, count, 2);
        else if (reg == 7 && xmm) r = pslldq(a, (int)imm);
        else return 0;
    }
    if (xmm) set_xmm_pi(cpu, ea->reg, r);
    else set_mm(cpu, ea->reg, r);
    return 1;
}

static int do_fp(struct x86cpu *cpu, unsigned op, int mand, struct x86_ea *ea, int reg, unsigned imm, int have_imm, uint32_t start)
{
    uint32_t saved;
    int rc = 0;
    __m128 ps, src_ps, dst_ps;
    __m128d pd, src_pd, dst_pd;

    saved = mxcsr_begin(cpu);
    switch (op) {
    case 0x58: case 0x59: case 0x5C: case 0x5E: case 0x5D: case 0x5F:
    case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        if (mand == X86_MAND_NONE || mand == X86_MAND_F3) {
            dst_ps = xmm_ps(cpu, reg);
            if (ea->is_reg) src_ps = xmm_ps(cpu, ea->reg);
            else if (mand == X86_MAND_F3) src_ps = ss_mem(ea->addr);
            else {
                if (mem16(cpu, ea, op != 0x10, start)) { rc = -1; break; }
                src_ps = ps_ld(x86_guest_ptr(ea->addr));
            }
            if (mand == X86_MAND_F3) {
                if (op == 0x58) dst_ps = _mm_add_ss(dst_ps, src_ps);
                else if (op == 0x59) dst_ps = _mm_mul_ss(dst_ps, src_ps);
                else if (op == 0x5C) dst_ps = _mm_sub_ss(dst_ps, src_ps);
                else if (op == 0x5E) dst_ps = _mm_div_ss(dst_ps, src_ps);
                else if (op == 0x5D) dst_ps = _mm_min_ss(dst_ps, src_ps);
                else if (op == 0x5F) dst_ps = _mm_max_ss(dst_ps, src_ps);
                else if (op == 0x51) dst_ps = _mm_sqrt_ss(_mm_move_ss(dst_ps, src_ps));
                else if (op == 0x52) dst_ps = _mm_rsqrt_ss(_mm_move_ss(dst_ps, src_ps));
                else if (op == 0x53) dst_ps = _mm_rcp_ss(_mm_move_ss(dst_ps, src_ps));
                else { rc = 0; break; }
            } else {
                if (op == 0x58) dst_ps = _mm_add_ps(dst_ps, src_ps);
                else if (op == 0x59) dst_ps = _mm_mul_ps(dst_ps, src_ps);
                else if (op == 0x5C) dst_ps = _mm_sub_ps(dst_ps, src_ps);
                else if (op == 0x5E) dst_ps = _mm_div_ps(dst_ps, src_ps);
                else if (op == 0x5D) dst_ps = _mm_min_ps(dst_ps, src_ps);
                else if (op == 0x5F) dst_ps = _mm_max_ps(dst_ps, src_ps);
                else if (op == 0x51) dst_ps = _mm_sqrt_ps(src_ps);
                else if (op == 0x52) dst_ps = _mm_rsqrt_ps(src_ps);
                else if (op == 0x53) dst_ps = _mm_rcp_ps(src_ps);
                else if (op == 0x54) dst_ps = _mm_and_ps(dst_ps, src_ps);
                else if (op == 0x55) dst_ps = _mm_andnot_ps(dst_ps, src_ps);
                else if (op == 0x56) dst_ps = _mm_or_ps(dst_ps, src_ps);
                else if (op == 0x57) dst_ps = _mm_xor_ps(dst_ps, src_ps);
                else { rc = 0; break; }
            }
            set_xmm_ps(cpu, reg, dst_ps);
            rc = 1;
        } else {
            dst_pd = xmm_pd(cpu, reg);
            if (ea->is_reg) src_pd = xmm_pd(cpu, ea->reg);
            else if (mand == X86_MAND_F2) src_pd = sd_mem(ea->addr);
            else {
                if (mem16(cpu, ea, 1, start)) { rc = -1; break; }
                src_pd = pd_ld(x86_guest_ptr(ea->addr));
            }
            if (mand == X86_MAND_F2) {
                if (op == 0x58) dst_pd = _mm_add_sd(dst_pd, src_pd);
                else if (op == 0x59) dst_pd = _mm_mul_sd(dst_pd, src_pd);
                else if (op == 0x5C) dst_pd = _mm_sub_sd(dst_pd, src_pd);
                else if (op == 0x5E) dst_pd = _mm_div_sd(dst_pd, src_pd);
                else if (op == 0x5D) dst_pd = _mm_min_sd(dst_pd, src_pd);
                else if (op == 0x5F) dst_pd = _mm_max_sd(dst_pd, src_pd);
                else if (op == 0x51) dst_pd = _mm_sqrt_sd(dst_pd, src_pd);
                else { rc = 0; break; }
            } else if (mand == X86_MAND_66) {
                if (op == 0x58) dst_pd = _mm_add_pd(dst_pd, src_pd);
                else if (op == 0x59) dst_pd = _mm_mul_pd(dst_pd, src_pd);
                else if (op == 0x5C) dst_pd = _mm_sub_pd(dst_pd, src_pd);
                else if (op == 0x5E) dst_pd = _mm_div_pd(dst_pd, src_pd);
                else if (op == 0x5D) dst_pd = _mm_min_pd(dst_pd, src_pd);
                else if (op == 0x5F) dst_pd = _mm_max_pd(dst_pd, src_pd);
                else if (op == 0x51) dst_pd = _mm_sqrt_pd(src_pd);
                else if (op == 0x54) dst_pd = _mm_and_pd(dst_pd, src_pd);
                else if (op == 0x55) dst_pd = _mm_andnot_pd(dst_pd, src_pd);
                else if (op == 0x56) dst_pd = _mm_or_pd(dst_pd, src_pd);
                else if (op == 0x57) dst_pd = _mm_xor_pd(dst_pd, src_pd);
                else { rc = 0; break; }
            } else { rc = 0; break; }
            set_xmm_pd(cpu, reg, dst_pd);
            rc = 1;
        }
        break;
    case 0xC2: {
        if (!have_imm) imm = x86_fetch8(cpu);
        if ((mand == X86_MAND_NONE || mand == X86_MAND_66) && !ea->is_reg && mem16(cpu, ea, 1, start)) {
            rc = -1;
            break;
        }
        if (mand == X86_MAND_NONE || mand == X86_MAND_F3) {
            dst_ps = xmm_ps(cpu, reg);
            src_ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : (mand == X86_MAND_F3 ? ss_mem(ea->addr) : ps_ld(x86_guest_ptr(ea->addr)));
            if (cmp_ps(cpu, mand, dst_ps, src_ps, &ps, imm, mand == X86_MAND_F3)) { rc = -1; break; }
            set_xmm_ps(cpu, reg, ps);
        } else {
            dst_pd = xmm_pd(cpu, reg);
            src_pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : (mand == X86_MAND_F2 ? sd_mem(ea->addr) : pd_ld(x86_guest_ptr(ea->addr)));
            if (cmp_pd(cpu, dst_pd, src_pd, &pd, imm, mand == X86_MAND_F2)) { rc = -1; break; }
            set_xmm_pd(cpu, reg, pd);
        }
        rc = 1;
        break;
    }
    default:
        rc = 0;
        break;
    }
    if (rc > 0) {
        if (mxcsr_end(cpu, saved, start)) return -1;
        return 1;
    }
    (void)saved;
    return rc;
}

/* Moves, converts, compares that set flags, shuffles, MXCSR, FXSAVE. */
static int do_misc(struct x86cpu *cpu, unsigned op, int mand, struct x86_ea *ea, int reg, uint32_t start)
{
    __m128 ps, src_ps;
    __m128d pd, src_pd;
    __m128i pi;
    unsigned imm;

    switch (op) {
    case 0x10: /* movups / movupd / movss / movsd load */
    case 0x11: /* store */
        if (mand == X86_MAND_NONE || mand == X86_MAND_66) {
            int align = (op == 0x28);
            (void)align;
            if (!ea->is_reg && (op == 0x28)) return 0;
            if (mand == X86_MAND_66) {
                if (!ea->is_reg && mem16(cpu, ea, 0, start)) return -1;
                if (op == 0x10) {
                    src_pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : pd_ld(x86_guest_ptr(ea->addr));
                    set_xmm_pd(cpu, reg, src_pd);
                } else if (ea->is_reg) set_xmm_pd(cpu, ea->reg, xmm_pd(cpu, reg));
                else pd_st(x86_guest_ptr(ea->addr), xmm_pd(cpu, reg));
            } else {
                if (op == 0x10) {
                    src_ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ps_ld(x86_guest_ptr(ea->addr));
                    set_xmm_ps(cpu, reg, src_ps);
                } else if (ea->is_reg) set_xmm_ps(cpu, ea->reg, xmm_ps(cpu, reg));
                else ps_st(x86_guest_ptr(ea->addr), xmm_ps(cpu, reg));
            }
            return 1;
        }
        if (mand == X86_MAND_F3) {
            if (op == 0x10) {
                src_ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ss_mem(ea->addr);
                ps = ea->is_reg ? _mm_move_ss(xmm_ps(cpu, reg), src_ps) : src_ps;
                set_xmm_ps(cpu, reg, ps);
            } else {
                ps = xmm_ps(cpu, reg);
                if (ea->is_reg) set_xmm_ps(cpu, ea->reg, _mm_move_ss(xmm_ps(cpu, ea->reg), ps));
                else {
                    float f;
                    _mm_store_ss(&f, ps);
                    memcpy(x86_guest_ptr(ea->addr), &f, 4);
                }
            }
            return 1;
        }
        if (mand == X86_MAND_F2) {
            if (op == 0x10) {
                src_pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : sd_mem(ea->addr);
                pd = ea->is_reg ? _mm_move_sd(xmm_pd(cpu, reg), src_pd) : src_pd;
                set_xmm_pd(cpu, reg, pd);
            } else {
                pd = xmm_pd(cpu, reg);
                if (ea->is_reg) set_xmm_pd(cpu, ea->reg, _mm_move_sd(xmm_pd(cpu, ea->reg), pd));
                else {
                    double d;
                    _mm_store_sd(&d, pd);
                    memcpy(x86_guest_ptr(ea->addr), &d, 8);
                }
            }
            return 1;
        }
        return 0;
    case 0x28: /* movaps / movapd */
    case 0x29:
        if (mand != X86_MAND_NONE && mand != X86_MAND_66) return 0;
        if (!ea->is_reg && mem16(cpu, ea, 1, start)) return -1;
        if (mand == X86_MAND_66) {
            if (op == 0x28) set_xmm_pd(cpu, reg, ea->is_reg ? xmm_pd(cpu, ea->reg) : pd_ld(x86_guest_ptr(ea->addr)));
            else if (ea->is_reg) set_xmm_pd(cpu, ea->reg, xmm_pd(cpu, reg));
            else pd_st(x86_guest_ptr(ea->addr), xmm_pd(cpu, reg));
        } else {
            if (op == 0x28) set_xmm_ps(cpu, reg, ea->is_reg ? xmm_ps(cpu, ea->reg) : ps_ld(x86_guest_ptr(ea->addr)));
            else if (ea->is_reg) set_xmm_ps(cpu, ea->reg, xmm_ps(cpu, reg));
            else ps_st(x86_guest_ptr(ea->addr), xmm_ps(cpu, reg));
        }
        return 1;
    case 0x12: /* movlps/movhlps, movlpd, movsldup=SSE3 */
    case 0x16: /* movhps/movlhps, movhpd, movshdup=SSE3 */
        if (mand == X86_MAND_F3 || mand == X86_MAND_F2) {
            x86_unimpl(cpu, start, "sse3");
            return -1;
        }
        if (mand == X86_MAND_NONE) {
            ps = xmm_ps(cpu, reg);
            if (ea->is_reg) {
                src_ps = xmm_ps(cpu, ea->reg);
                ps = (op == 0x12) ? _mm_movehl_ps(ps, src_ps) : _mm_movelh_ps(ps, src_ps);
            } else {
                float tmp[4];
                memcpy(tmp, &ps, 16);
                if (op == 0x12) memcpy(tmp, x86_guest_ptr(ea->addr), 8);
                else memcpy(tmp + 2, x86_guest_ptr(ea->addr), 8);
                memcpy(&ps, tmp, 16);
            }
            set_xmm_ps(cpu, reg, ps);
            return 1;
        }
        if (mand == X86_MAND_66 && !ea->is_reg) {
            double lane[2];
            memcpy(lane, cpu->xmm[reg], 16);
            if (op == 0x12) memcpy(lane, x86_guest_ptr(ea->addr), 8);
            else memcpy(lane + 1, x86_guest_ptr(ea->addr), 8);
            memcpy(cpu->xmm[reg], lane, 16);
            return 1;
        }
        return 0;
    case 0x13: /* movlps/movlpd store */
    case 0x17:
        if (ea->is_reg) return gp(cpu, start, "movhp");
        if (mand == X86_MAND_NONE || mand == X86_MAND_66) {
            if (op == 0x13) memcpy(x86_guest_ptr(ea->addr), cpu->xmm[reg], 8);
            else memcpy(x86_guest_ptr(ea->addr), cpu->xmm[reg] + 8, 8);
            return 1;
        }
        return 0;
    case 0x14: /* unpcklps / unpcklpd */
    case 0x15:
        if (mand == X86_MAND_NONE) {
            src_ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ps_ld(x86_guest_ptr(ea->addr));
            ps = (op == 0x14) ? _mm_unpacklo_ps(xmm_ps(cpu, reg), src_ps)
                              : _mm_unpackhi_ps(xmm_ps(cpu, reg), src_ps);
            set_xmm_ps(cpu, reg, ps);
            return 1;
        }
        if (mand == X86_MAND_66) {
            src_pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : pd_ld(x86_guest_ptr(ea->addr));
            pd = (op == 0x14) ? _mm_unpacklo_pd(xmm_pd(cpu, reg), src_pd)
                              : _mm_unpackhi_pd(xmm_pd(cpu, reg), src_pd);
            set_xmm_pd(cpu, reg, pd);
            return 1;
        }
        return 0;
    case 0x2B: /* movntps / movntpd — architecturally a plain store */
        if (ea->is_reg) return gp(cpu, start, "movnt");
        if (mand == X86_MAND_NONE) {
            if (mem16(cpu, ea, 1, start)) return -1;
            ps_st(x86_guest_ptr(ea->addr), xmm_ps(cpu, reg));
            return 1;
        }
        if (mand == X86_MAND_66) {
            if (mem16(cpu, ea, 1, start)) return -1;
            pd_st(x86_guest_ptr(ea->addr), xmm_pd(cpu, reg));
            return 1;
        }
        return 0;
    case 0x50: /* movmskps / movmskpd */
        if (mand == X86_MAND_NONE)
            cpu->r[reg] = (uint32_t)_mm_movemask_ps(ea->is_reg ? xmm_ps(cpu, ea->reg) : ps_ld(x86_guest_ptr(ea->addr)));
        else if (mand == X86_MAND_66)
            cpu->r[reg] = (uint32_t)_mm_movemask_pd(ea->is_reg ? xmm_pd(cpu, ea->reg) : pd_ld(x86_guest_ptr(ea->addr)));
        else return 0;
        return 1;
    case 0x2E: /* ucomiss / ucomisd */
    case 0x2F: /* comiss / comisd */
        if (mand == X86_MAND_NONE || mand == X86_MAND_66) {
            int pd = mand == X86_MAND_66;
            int u = (op == 0x2E);
            __m128d a, b;
            if (!pd) {
                a = _mm_castps_pd(xmm_ps(cpu, reg));
                b = _mm_castps_pd(ea->is_reg ? xmm_ps(cpu, ea->reg) : ss_mem(ea->addr));
            } else {
                a = xmm_pd(cpu, reg);
                b = ea->is_reg ? xmm_pd(cpu, ea->reg) : sd_mem(ea->addr);
            }
            return comis(cpu, u ? X86_MAND_F2 : (pd ? X86_MAND_66 : X86_MAND_NONE), a, b, pd, start) ? -1 : 1;
        }
        return 0;
    case 0xC6: /* shufps / shufpd */
        imm = x86_fetch8(cpu);
        if (mand == X86_MAND_NONE) {
            src_ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ps_ld(x86_guest_ptr(ea->addr));
            {
                float a[4], b[4], o[4];
                __m128 da = xmm_ps(cpu, reg);
                memcpy(a, &da, 16);
                memcpy(b, &src_ps, 16);
                o[0] = a[imm & 3];
                o[1] = a[(imm >> 2) & 3];
                o[2] = b[(imm >> 4) & 3];
                o[3] = b[(imm >> 6) & 3];
                memcpy(&da, o, 16);
                set_xmm_ps(cpu, reg, da);
            }
            return 1;
        }
        if (mand == X86_MAND_66) {
            src_pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : pd_ld(x86_guest_ptr(ea->addr));
            {
                double a[2], b[2], o[2];
                __m128d da = xmm_pd(cpu, reg);
                memcpy(a, &da, 16);
                memcpy(b, &src_pd, 16);
                o[0] = a[imm & 1];
                o[1] = b[(imm >> 1) & 1];
                memcpy(&da, o, 16);
                set_xmm_pd(cpu, reg, da);
            }
            return 1;
        }
        return 0;
    default:
        break;
    }
    (void)pi;
    (void)src_ps;
    return 0;
}

static int do_cvt(struct x86cpu *cpu, unsigned op, int mand, struct x86_ea *ea, int reg, uint32_t start)
{
    uint32_t saved = mxcsr_begin(cpu);
    int rc = 1;
    int32_t s32;
    __m128 ps;
    __m128d pd;
    __m128i pi;

    switch (op) {
    case 0x2A: /* cvtsi2ss / cvtsi2sd / cvtpi2ps / cvtpi2pd */
        s32 = (int32_t)(ea->is_reg ? cpu->r[ea->reg] : x86_mem_read(ea->addr, 4));
        if (mand == X86_MAND_F3) {
            set_xmm_ps(cpu, reg, _mm_cvtsi32_ss(xmm_ps(cpu, reg), s32));
        } else if (mand == X86_MAND_F2) {
            set_xmm_pd(cpu, reg, _mm_cvtsi32_sd(xmm_pd(cpu, reg), s32));
        } else if (mand == X86_MAND_NONE || mand == X86_MAND_66) {
            __m64 m;
            memcpy(&m, ea->is_reg ? (void *)&cpu->mm[ea->reg] : x86_guest_ptr(ea->addr), 8);
            if (mand == X86_MAND_NONE) set_xmm_ps(cpu, reg, _mm_cvtpi32_ps(xmm_ps(cpu, reg), m));
            else set_xmm_pd(cpu, reg, _mm_cvtpi32_pd(m));
        } else rc = 0;
        break;
    case 0x2C: /* cvtt*2si */
    case 0x2D: {
        int trunc = (op == 0x2C);
        if (mand == X86_MAND_F3) {
            ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ss_mem(ea->addr);
            s32 = trunc ? _mm_cvttss_si32(ps) : _mm_cvtss_si32(ps);
            cpu->r[reg] = (uint32_t)s32;
        } else if (mand == X86_MAND_F2) {
            pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : sd_mem(ea->addr);
            s32 = trunc ? _mm_cvttsd_si32(pd) : _mm_cvtsd_si32(pd);
            cpu->r[reg] = (uint32_t)s32;
        } else if (mand == X86_MAND_NONE) {
            ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ps_ld(x86_guest_ptr(ea->addr));
            {
                __m64 m = trunc ? _mm_cvttps_pi32(ps) : _mm_cvtps_pi32(ps);
                memcpy(&cpu->mm[reg & 7], &m, 8);
            }
        } else if (mand == X86_MAND_66) {
            pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : pd_ld(x86_guest_ptr(ea->addr));
            {
                __m64 m = trunc ? _mm_cvttpd_pi32(pd) : _mm_cvtpd_pi32(pd);
                memcpy(&cpu->mm[reg & 7], &m, 8);
            }
        } else rc = 0;
        break;
    }
    case 0x5A: /* cvtps2pd / cvtpd2ps / cvtsd2ss / cvtss2sd */
        if (mand == X86_MAND_NONE) {
            ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ps_ld(x86_guest_ptr(ea->addr));
            set_xmm_pd(cpu, reg, _mm_cvtps_pd(ps));
        } else if (mand == X86_MAND_66) {
            pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : pd_ld(x86_guest_ptr(ea->addr));
            set_xmm_ps(cpu, reg, _mm_cvtpd_ps(pd));
        } else if (mand == X86_MAND_F2) {
            pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : sd_mem(ea->addr);
            set_xmm_ps(cpu, reg, _mm_cvtsd_ss(xmm_ps(cpu, reg), pd));
        } else if (mand == X86_MAND_F3) {
            ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ss_mem(ea->addr);
            set_xmm_pd(cpu, reg, _mm_cvtss_sd(xmm_pd(cpu, reg), ps));
        } else rc = 0;
        break;
    case 0x5B: /* cvtdq2ps / cvtps2dq / cvttps2dq */
        if (mand == X86_MAND_NONE) {
            pi = ea->is_reg ? xmm_pi(cpu, ea->reg) : pi_ld(x86_guest_ptr(ea->addr));
            set_xmm_ps(cpu, reg, _mm_cvtepi32_ps(pi));
        } else if (mand == X86_MAND_66) {
            ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ps_ld(x86_guest_ptr(ea->addr));
            set_xmm_pi(cpu, reg, _mm_cvtps_epi32(ps));
        } else if (mand == X86_MAND_F3) {
            ps = ea->is_reg ? xmm_ps(cpu, ea->reg) : ps_ld(x86_guest_ptr(ea->addr));
            set_xmm_pi(cpu, reg, _mm_cvttps_epi32(ps));
        } else rc = 0;
        break;
    case 0xE6: /* cvttpd2dq / cvtpd2dq / cvtdq2pd */
        if (mand == X86_MAND_66) {
            pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : pd_ld(x86_guest_ptr(ea->addr));
            set_xmm_pi(cpu, reg, _mm_cvttpd_epi32(pd));
        } else if (mand == X86_MAND_F2) {
            pd = ea->is_reg ? xmm_pd(cpu, ea->reg) : pd_ld(x86_guest_ptr(ea->addr));
            set_xmm_pi(cpu, reg, _mm_cvtpd_epi32(pd));
        } else if (mand == X86_MAND_F3) {
            pi = ea->is_reg ? xmm_pi(cpu, ea->reg) : pi_ld(x86_guest_ptr(ea->addr));
            set_xmm_pd(cpu, reg, _mm_cvtepi32_pd(pi));
        } else rc = 0;
        break;
    default:
        rc = 0;
        break;
    }
    if (rc > 0) {
        if (mxcsr_end(cpu, saved, start)) return -1;
        return 1;
    }
    (void)saved;
    if (rc < 0) return -1;
    return 0;
}

static int do_movint(struct x86cpu *cpu, unsigned op, int mand, struct x86_ea *ea, int reg, uint32_t start)
{
    unsigned imm;
    __m128i a, r;
    switch (op) {
    case 0x6E: /* movd mm/xmm, r/m32 */
        if (mand != X86_MAND_NONE && mand != X86_MAND_66) return 0;
        {
            uint32_t v = ea->is_reg ? cpu->r[ea->reg] : x86_mem_read(ea->addr, 4);
            r = _mm_cvtsi32_si128((int)v);
            if (mand == X86_MAND_66) set_xmm_pi(cpu, reg, r);
            else set_mm(cpu, reg, r);
        }
        return 1;
    case 0x7E:
        if (mand == X86_MAND_66) { /* movd r/m32, xmm */
            uint32_t v;
            memcpy(&v, cpu->xmm[reg], 4);
            if (ea->is_reg) cpu->r[ea->reg] = v;
            else x86_mem_write(ea->addr, v, 4);
            return 1;
        }
        if (mand == X86_MAND_F3) { /* movq xmm, xmm/m64 ; zeros the high half */
            __m128i z = _mm_setzero_si128();
            if (ea->is_reg) memcpy(&z, cpu->xmm[ea->reg], 8);
            else memcpy(&z, x86_guest_ptr(ea->addr), 8);
            set_xmm_pi(cpu, reg, z);
            return 1;
        }
        if (mand == X86_MAND_NONE) { /* movd r/m32, mm */
            uint32_t v;
            memcpy(&v, &cpu->mm[reg & 7], 4);
            if (ea->is_reg) cpu->r[ea->reg] = v;
            else x86_mem_write(ea->addr, v, 4);
            return 1;
        }
        return 0;
    case 0x6F: /* movq mm / movdqa / movdqu */
        if (mand == X86_MAND_66 || mand == X86_MAND_F3) {
            int align = mand == X86_MAND_66;
            if (!ea->is_reg && mem16(cpu, ea, align, start)) return -1;
            if (ea->is_reg) set_xmm_pi(cpu, reg, xmm_pi(cpu, ea->reg));
            else set_xmm_pi(cpu, reg, pi_ld(x86_guest_ptr(ea->addr)));
            return 1;
        }
        if (mand == X86_MAND_NONE) {
            if (load_pi(cpu, ea, X86_MAND_NONE, &a, start)) return -1;
            set_mm(cpu, reg, a);
            return 1;
        }
        return 0;
    case 0x7F:
        if (mand == X86_MAND_66 || mand == X86_MAND_F3) {
            int align = mand == X86_MAND_66;
            if (!ea->is_reg && mem16(cpu, ea, align, start)) return -1;
            if (ea->is_reg) set_xmm_pi(cpu, ea->reg, xmm_pi(cpu, reg));
            else pi_st(x86_guest_ptr(ea->addr), xmm_pi(cpu, reg));
            return 1;
        }
        if (mand == X86_MAND_NONE) {
            if (store_pi(cpu, ea, X86_MAND_NONE, mm_pi(cpu, reg), start)) return -1;
            return 1;
        }
        return 0;
    case 0xD6: /* movq xmm/m64, xmm (66) ; movq2dq (F3) ; movdq2q (F2) */
        if (mand == X86_MAND_66) {
            if (ea->is_reg) {
                __m128i z = _mm_setzero_si128();
                memcpy(&z, cpu->xmm[reg], 8);
                set_xmm_pi(cpu, ea->reg, z);
            } else memcpy(x86_guest_ptr(ea->addr), cpu->xmm[reg], 8);
            return 1;
        }
        if (mand == X86_MAND_F3) { /* movq2dq xmm, mm */
            __m128i z = _mm_setzero_si128();
            if (ea->is_reg) memcpy(&z, &cpu->mm[ea->reg & 7], 8);
            else memcpy(&z, x86_guest_ptr(ea->addr), 8);
            set_xmm_pi(cpu, reg, z);
            return 1;
        }
        if (mand == X86_MAND_F2) { /* movdq2q mm, xmm */
            if (ea->is_reg) memcpy(&cpu->mm[reg & 7], cpu->xmm[ea->reg], 8);
            else memcpy(&cpu->mm[reg & 7], x86_guest_ptr(ea->addr), 8);
            return 1;
        }
        return 0;
    case 0xE7: /* movntdq / movntq */
        if (ea->is_reg) return gp(cpu, start, "movnt");
        if (mand == X86_MAND_66) {
            if (mem16(cpu, ea, 1, start)) return -1;
            pi_st(x86_guest_ptr(ea->addr), xmm_pi(cpu, reg));
            return 1;
        }
        if (mand == X86_MAND_NONE) {
            memcpy(x86_guest_ptr(ea->addr), &cpu->mm[reg & 7], 8);
            return 1;
        }
        return 0;
    case 0x70: /* pshufw / pshufd / pshufhw / pshuflw */
        imm = x86_fetch8(cpu);
        if (mand == X86_MAND_66) {
            a = ea->is_reg ? xmm_pi(cpu, ea->reg) : pi_ld(x86_guest_ptr(ea->addr));
            set_xmm_pi(cpu, reg, pshufd_imm(a, (int)imm));
            return 1;
        }
        if (mand == X86_MAND_F3 || mand == X86_MAND_F2) {
            a = ea->is_reg ? xmm_pi(cpu, ea->reg) : pi_ld(x86_guest_ptr(ea->addr));
            set_xmm_pi(cpu, reg, shuf_bytes(a, (int)imm, mand == X86_MAND_F3));
            return 1;
        }
        if (mand == X86_MAND_NONE) {
            uint16_t w[4], o[4];
            int i;
            if (ea->is_reg) memcpy(w, &cpu->mm[ea->reg & 7], 8);
            else memcpy(w, x86_guest_ptr(ea->addr), 8);
            for (i = 0; i < 4; i++) o[i] = w[(imm >> (2 * i)) & 3];
            memcpy(&cpu->mm[reg & 7], o, 8);
            return 1;
        }
        return 0;
    case 0xC4: /* pinsrw */
        imm = x86_fetch8(cpu) & 7;
        {
            uint16_t w = (uint16_t)(ea->is_reg ? cpu->r[ea->reg] : x86_mem_read(ea->addr, 2));
            uint8_t *d = (mand == X86_MAND_66) ? cpu->xmm[reg] : (uint8_t *)&cpu->mm[reg & 7];
            memcpy(d + imm * 2, &w, 2);
        }
        return (mand == X86_MAND_NONE || mand == X86_MAND_66) ? 1 : 0;
    case 0xC5: /* pextrw */
        imm = x86_fetch8(cpu) & 7;
        {
            uint16_t w = 0;
            const uint8_t *s = (mand == X86_MAND_66) ? cpu->xmm[ea->is_reg ? ea->reg : reg] : (const uint8_t *)&cpu->mm[(ea->is_reg ? ea->reg : reg) & 7];
            /* reg field is the GPR destination; rm is the simd reg. Our decoder
             * puts the modrm.reg in `reg` and rm in ea->reg. pextrw r32, xmm, imm. */
            if (ea->is_reg) memcpy(&w, (mand == X86_MAND_66 ? cpu->xmm[ea->reg] : (uint8_t *)&cpu->mm[ea->reg & 7]) + imm * 2, 2);
            else return gp(cpu, start, "pextrw");
            cpu->r[reg] = w;
            (void)s;
        }
        return (mand == X86_MAND_NONE || mand == X86_MAND_66) ? 1 : 0;
    case 0xD7: /* pmovmskb */
        if (!ea->is_reg) return gp(cpu, start, "pmovmskb");
        if (mand == X86_MAND_66)
            cpu->r[reg] = (uint32_t)_mm_movemask_epi8(xmm_pi(cpu, ea->reg));
        else if (mand == X86_MAND_NONE) {
            uint8_t b[8];
            int i, m = 0;
            memcpy(b, &cpu->mm[ea->reg & 7], 8);
            for (i = 0; i < 8; i++) if (b[i] & 0x80) m |= 1 << i;
            cpu->r[reg] = (uint32_t)m;
        } else return 0;
        return 1;
    case 0xF7: /* maskmovq / maskmovdqu */
        if (!ea->is_reg) return gp(cpu, start, "maskmov");
        if (mand == X86_MAND_66) {
            uint8_t src[16], mask[16];
            uint32_t addr = cpu->r[X86_EDI];
            int i;
            memcpy(src, cpu->xmm[reg], 16);
            memcpy(mask, cpu->xmm[ea->reg], 16);
            for (i = 0; i < 16; i++)
                if (mask[i] & 0x80) x86_guest_ptr(addr)[i] = src[i];
            return 1;
        }
        if (mand == X86_MAND_NONE) {
            uint8_t src[8], mask[8];
            uint32_t addr = cpu->r[X86_EDI];
            int i;
            memcpy(src, &cpu->mm[reg & 7], 8);
            memcpy(mask, &cpu->mm[ea->reg & 7], 8);
            for (i = 0; i < 8; i++)
                if (mask[i] & 0x80) x86_guest_ptr(addr)[i] = src[i];
            return 1;
        }
        return 0;
    case 0x77: /* emms */
        cpu->fpu_tw = 0xffff;
        cpu->fpu_top = 0;
        return 1;
    case 0xC3: /* movnti */
        if (mand != X86_MAND_NONE) return 0;
        if (ea->is_reg) return gp(cpu, start, "movnti");
        x86_mem_write(ea->addr, cpu->r[reg], 4);
        return 1;
    default:
        return 0;
    }
}

static void ld_to_d(const uint8_t src[10], double *out)
{
    unsigned char tmp[16];
    memset(tmp, 0, sizeof(tmp));
    memcpy(tmp, src, 10);
    __asm__ volatile("fldt %1\n\tfstpl %0" : "=m"(*out) : "m"(tmp) : "st");
}

static void d_to_ld(double in, uint8_t out[10])
{
    unsigned char tmp[16];
    memset(tmp, 0, sizeof(tmp));
    __asm__ volatile("fldl %1\n\tfstpt %0" : "=m"(tmp) : "m"(in) : "st");
    memcpy(out, tmp, 10);
}

void x86_commit_fpstate(struct x86cpu *cpu)
{
    uint8_t *f = cpu->fxsave;
    x86_mxcsr_flush(cpu);
    uint16_t sw;
    uint8_t tags = 0;
    int i;
    memset(f, 0, 512);
    memcpy(f + 0, &cpu->fpu_cw, 2);
    sw = (uint16_t)((cpu->fpu_sw & ~0x3800u) | ((cpu->fpu_top & 7u) << 11));
    memcpy(f + 2, &sw, 2);
    for (i = 0; i < 8; i++) {
        uint8_t ld[10];
        if (((cpu->fpu_tw >> (2 * i)) & 3) != 3) tags |= (uint8_t)(1u << i);
        d_to_ld(cpu->fpu_st[i], ld);
        memcpy(f + 32 + i * 16, ld, 10);
    }
    f[4] = tags;
    memcpy(f + 24, &cpu->mxcsr, 4);
    *(uint32_t *)(f + 28) = MXCSR_KNOWN;
    memcpy(f + 160, cpu->xmm, 128);
}

void x86_apply_fpstate(struct x86cpu *cpu)
{
    const uint8_t *f = cpu->fxsave;
    x86_mxcsr_flush(cpu);
    uint16_t sw = 0;
    uint8_t tags;
    int i;
    memcpy(&cpu->fpu_cw, f + 0, 2);
    memcpy(&sw, f + 2, 2);
    cpu->fpu_sw = sw;
    cpu->fpu_top = (uint8_t)((sw >> 11) & 7);
    tags = f[4];
    cpu->fpu_tw = 0;
    for (i = 0; i < 8; i++) {
        double d = 0;
        if (tags & (1u << i)) cpu->fpu_tw |= 0;
        else cpu->fpu_tw |= (uint16_t)(3u << (2 * i));
        ld_to_d(f + 32 + i * 16, &d);
        cpu->fpu_st[i] = d;
    }
    memcpy(&cpu->mxcsr, f + 24, 4);
    if ((cpu->mxcsr & MXCSR_MASKS) == 0) cpu->mxcsr = 0x1F80;
    cpu->mxcsr_live = 0;
    memcpy(cpu->xmm, f + 160, 128);
}

static int do_ae(struct x86cpu *cpu, int reg, struct x86_ea *ea, uint32_t start)
{
    /* stmxcsr / ldmxcsr / fxsave must observe sticky flags before they
     * read or replace MXCSR. */
    x86_mxcsr_flush(cpu);
    if (cpu->stop) return -1;
    if (ea->is_reg) {
        if (reg == 5 || reg == 6 || reg == 7) return 1; /* lfence/mfence/sfence */
        return 0;
    }
    switch (reg) {
    case 0: /* fxsave */
        x86_commit_fpstate(cpu);
        memcpy(x86_guest_ptr(ea->addr), cpu->fxsave, 512);
        return 1;
    case 1: /* fxrstor */
        memcpy(cpu->fxsave, x86_guest_ptr(ea->addr), 512);
        x86_apply_fpstate(cpu);
        return 1;
    case 2: { /* ldmxcsr */
        uint32_t v = x86_mem_read(ea->addr, 4);
        if (v & ~MXCSR_KNOWN) return gp(cpu, start, "mxcsr");
        cpu->mxcsr = v;
        return 1;
    }
    case 3:
        x86_mem_write(ea->addr, cpu->mxcsr, 4);
        return 1;
    case 7: /* clflush */
        return 1;
    case 5: case 6:
        return 1;
    default:
        return 0;
    }
}

int x86_sse_0f(struct x86cpu *cpu, unsigned op, int mand, int addr16, int segov, uint32_t start)
{
    struct x86_ea ea;
    int reg;
    int rc;

    switch (op) {
    case 0x10: case 0x11: case 0x12: case 0x13:
    case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x28: case 0x29: case 0x2B:
    case 0x2E: case 0x2F: case 0x50: case 0xC6:
        reg = x86_decode_modrm(cpu, addr16, segov, &ea);
        rc = do_misc(cpu, op, mand, &ea, reg, start);
        if (rc == 0) x86_unimpl(cpu, start, "sse");
        return rc < 0 || cpu->stop ? -1 : 1;
    case 0x2A: case 0x2C: case 0x2D: case 0x5A: case 0x5B: case 0xE6:
        reg = x86_decode_modrm(cpu, addr16, segov, &ea);
        rc = do_cvt(cpu, op, mand, &ea, reg, start);
        if (rc == 0) x86_unimpl(cpu, start, "cvt");
        return rc < 0 || cpu->stop ? -1 : 1;
    case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57:
    case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
    case 0xC2:
        reg = x86_decode_modrm(cpu, addr16, segov, &ea);
        rc = do_fp(cpu, op, mand, &ea, reg, 0, 0, start);
        if (rc == 0) x86_unimpl(cpu, start, "sse");
        return rc < 0 || cpu->stop ? -1 : 1;
    case 0x60: case 0x61: case 0x62: case 0x63:
    case 0x64: case 0x65: case 0x66: case 0x67:
    case 0x68: case 0x69: case 0x6A: case 0x6B:
    case 0x6C: case 0x6D:
    case 0x74: case 0x75: case 0x76:
    case 0xD1: case 0xD2: case 0xD3: case 0xD4: case 0xD5:
    case 0xD8: case 0xD9: case 0xDA: case 0xDB:
    case 0xDC: case 0xDD: case 0xDE: case 0xDF:
    case 0xE0: case 0xE1: case 0xE2: case 0xE3:
    case 0xE4: case 0xE5:
    case 0xE8: case 0xE9: case 0xEA: case 0xEB:
    case 0xEC: case 0xED: case 0xEE: case 0xEF:
    case 0xF1: case 0xF2: case 0xF3: case 0xF4:
    case 0xF5: case 0xF6:
    case 0xF8: case 0xF9: case 0xFA: case 0xFB:
    case 0xFC: case 0xFD: case 0xFE:
        reg = x86_decode_modrm(cpu, addr16, segov, &ea);
        rc = do_int(cpu, op, mand, &ea, reg, start);
        if (rc == 0) x86_unimpl(cpu, start, "simd");
        return rc < 0 || cpu->stop ? -1 : 1;
    case 0x6E: case 0x6F: case 0x7E: case 0x7F:
    case 0xD6: case 0xD7: case 0xE7: case 0xF7:
    case 0x70: case 0xC4: case 0xC5: case 0xC3:
    case 0x77:
        if (op == 0x77) {
            cpu->fpu_tw = 0xffff;
            cpu->fpu_top = 0;
            return 1;
        }
        reg = x86_decode_modrm(cpu, addr16, segov, &ea);
        rc = do_movint(cpu, op, mand, &ea, reg, start);
        if (rc == 0) x86_unimpl(cpu, start, "movint");
        return rc < 0 || cpu->stop ? -1 : 1;
    case 0x71: case 0x72: case 0x73:
        reg = x86_decode_modrm(cpu, addr16, segov, &ea);
        rc = imm_shift(cpu, op, mand, &ea, reg, start);
        if (rc == 0) x86_unimpl(cpu, start, "pshift");
        return rc < 0 || cpu->stop ? -1 : 1;
    case 0x18: /* prefetch* */
        x86_decode_modrm(cpu, addr16, segov, &ea);
        return 1;
    case 0xAE:
        reg = x86_decode_modrm(cpu, addr16, segov, &ea);
        rc = do_ae(cpu, reg, &ea, start);
        if (rc == 0) x86_unimpl(cpu, start, "ae");
        return rc < 0 || cpu->stop ? -1 : 1;
    default:
        return 0;
    }
}

void x86_sse_addps(struct x86cpu *cpu, int dst, int src_mem, int src, uint32_t addr)
{
    __m128 b;
    x86_mxcsr_arm(cpu);
    if (src_mem) memcpy(&b, x86_guest_ptr(addr), 16);
    else b = xmm_ps(cpu, src);
    set_xmm_ps(cpu, dst, _mm_add_ps(xmm_ps(cpu, dst), b));
}

void x86_sse_movups_ld(struct x86cpu *cpu, int dst, uint32_t addr)
{
    __m128 v;
    memcpy(&v, x86_guest_ptr(addr), 16);
    set_xmm_ps(cpu, dst, v);
}

void x86_sse_movdqu_ld(struct x86cpu *cpu, int dst, uint32_t addr)
{
    __m128i v;
    memcpy(&v, x86_guest_ptr(addr), 16);
    set_xmm_pi(cpu, dst, v);
}

void x86_sse_paddd(struct x86cpu *cpu, int dst, int src)
{
    set_xmm_pi(cpu, dst, _mm_add_epi32(xmm_pi(cpu, dst), xmm_pi(cpu, src)));
}
