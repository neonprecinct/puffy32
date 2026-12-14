/*
 * Interpreter-only i386 core for the wow64x86 Wine CPU backend.
 *
 * Integer, string, a usable slice of x87, and the 0F opcodes a
 * -march=i686 -mno-sse compiler and Wine's own 32-bit ntdll emit.
 * Memory is the host address space. There is no code cache and nothing
 * is mapped writable and executable.
 *
 * ISC license. See LICENSE.
 */

#include "x86.h"

#include <string.h>

static void emit(struct x86cpu *cpu, const char *msg)
{
    if (cpu->emit) cpu->emit(cpu, msg);
}

static void hex_byte(char *p, unsigned v)
{
    static const char h[] = "0123456789abcdef";
    p[0] = h[(v >> 4) & 0xf];
    p[1] = h[v & 0xf];
}

static void log_unimpl(struct x86cpu *cpu, uint32_t start, const char *why)
{
    char buf[96];
    char *p = buf;
    const char *s;
    int i;

    for (s = "unimpl "; *s; ) *p++ = *s++;
    for (s = why; *s && p < buf + 40; ) *p++ = *s++;
    for (s = " eip="; *s; ) *p++ = *s++;
    for (i = 7; i >= 0; i--) {
        unsigned n = (start >> (i * 4)) & 0xf;
        *p++ = "0123456789abcdef"[n];
    }
    for (s = " bytes="; *s; ) *p++ = *s++;
    for (i = 0; i < 8 && p < buf + 90; i++) {
        hex_byte(p, *(uint8_t *)(uintptr_t)(start + (uint32_t)i));
        p += 2;
        *p++ = ' ';
    }
    *p++ = '\n';
    *p = 0;
    emit(cpu, buf);
    cpu->stop = X86_RUN_UNIMPL;
    cpu->eip = start;
}

void x86_reset(struct x86cpu *cpu)
{
    void (*emit_fn)(struct x86cpu *, const char *) = cpu->emit;
    int (*service)(struct x86cpu *, int) = cpu->service;
    memset(cpu, 0, sizeof(*cpu));
    cpu->emit = emit_fn;
    cpu->service = service;
    cpu->eflags = 2u | X86_IF;
    cpu->fpu_cw = 0x037f;
    cpu->fpu_tw = 0xffff;
    cpu->mxcsr = 0x1f80;
}

static uint8_t *hp(uint32_t addr)
{
    return (uint8_t *)(uintptr_t)addr;
}

static uint32_t mem_read(uint32_t addr, int n)
{
    uint32_t v = 0;
    memcpy(&v, hp(addr), (size_t)n);
    return v;
}

static void mem_write(uint32_t addr, uint32_t v, int n)
{
    memcpy(hp(addr), &v, (size_t)n);
}

static uint32_t fetch8(struct x86cpu *cpu)
{
    uint8_t b = *hp(cpu->eip);
    cpu->eip += 1;
    return b;
}

static uint32_t fetch16(struct x86cpu *cpu)
{
    uint32_t v = mem_read(cpu->eip, 2);
    cpu->eip += 2;
    return v;
}

static uint32_t fetch32(struct x86cpu *cpu)
{
    uint32_t v = mem_read(cpu->eip, 4);
    cpu->eip += 4;
    return v;
}

static int parity_even(uint32_t v)
{
    return !__builtin_parity(v & 0xff);
}

static uint32_t mask_of(int n)
{
    if (n == 1) return 0xff;
    if (n == 2) return 0xffff;
    return 0xffffffffu;
}

static uint32_t sign_of(int n)
{
    if (n == 1) return 0x80;
    if (n == 2) return 0x8000;
    return 0x80000000u;
}

static void set_szp(struct x86cpu *cpu, uint32_t r, int n)
{
    r &= mask_of(n);
    cpu->eflags &= ~(X86_ZF | X86_SF | X86_PF);
    if (r == 0) cpu->eflags |= X86_ZF;
    if (r & sign_of(n)) cpu->eflags |= X86_SF;
    if (parity_even(r)) cpu->eflags |= X86_PF;
    cpu->eflags |= 2;
}

static void set_af(struct x86cpu *cpu, uint32_t a, uint32_t b, uint32_t r)
{
    if ((a ^ b ^ r) & 0x10) cpu->eflags |= X86_AF;
    else cpu->eflags &= ~X86_AF;
}

static void flags_add(struct x86cpu *cpu, uint32_t a, uint32_t b, uint32_t r, int n)
{
    uint32_t m = mask_of(n);
    uint32_t s = sign_of(n);
    a &= m; b &= m; r &= m;
    if (r < a) cpu->eflags |= X86_CF;
    else cpu->eflags &= ~X86_CF;
    if (((a ^ r) & (b ^ r) & s)) cpu->eflags |= X86_OF;
    else cpu->eflags &= ~X86_OF;
    set_af(cpu, a, b, r);
    set_szp(cpu, r, n);
}

static void flags_sub(struct x86cpu *cpu, uint32_t a, uint32_t b, uint32_t r, int n)
{
    uint32_t m = mask_of(n);
    uint32_t s = sign_of(n);
    a &= m; b &= m; r &= m;
    if (a < b) cpu->eflags |= X86_CF;
    else cpu->eflags &= ~X86_CF;
    if (((a ^ b) & (a ^ r) & s)) cpu->eflags |= X86_OF;
    else cpu->eflags &= ~X86_OF;
    set_af(cpu, a, b, r);
    set_szp(cpu, r, n);
}

static void flags_logic(struct x86cpu *cpu, uint32_t r, int n)
{
    cpu->eflags &= ~(X86_CF | X86_OF);
    cpu->eflags &= ~X86_AF;
    set_szp(cpu, r, n);
}

static uint32_t get8(struct x86cpu *cpu, int reg)
{
    if (reg < 4) return cpu->r[reg] & 0xff;
    return (cpu->r[reg - 4] >> 8) & 0xff;
}

static void set8(struct x86cpu *cpu, int reg, uint32_t v)
{
    v &= 0xff;
    if (reg < 4) cpu->r[reg] = (cpu->r[reg] & ~0xffu) | v;
    else cpu->r[reg - 4] = (cpu->r[reg - 4] & ~0xff00u) | (v << 8);
}

static uint32_t getr(struct x86cpu *cpu, int reg, int n)
{
    if (n == 1) return get8(cpu, reg);
    if (n == 2) return cpu->r[reg] & 0xffff;
    return cpu->r[reg];
}

static void setr(struct x86cpu *cpu, int reg, uint32_t v, int n)
{
    if (n == 1) set8(cpu, reg, v);
    else if (n == 2) cpu->r[reg] = (cpu->r[reg] & ~0xffffu) | (v & 0xffff);
    else cpu->r[reg] = v;
}

static uint32_t segbase(struct x86cpu *cpu, int seg)
{
    if (seg == X86_FS) return cpu->fs_base;
    if (seg == X86_GS) return cpu->gs_base;
    return 0;
}

struct ea {
    int is_reg;
    int reg;
    uint32_t offset;
    uint32_t addr;
};

/* Returns the ModRM reg field. segov < 0 means the default segment. */
static int decode_modrm(struct x86cpu *cpu, int addr16, int segov, struct ea *ea)
{
    uint32_t modrm = fetch8(cpu);
    int mod = (int)(modrm >> 6);
    int reg = (int)((modrm >> 3) & 7);
    int rm = (int)(modrm & 7);
    int defseg = X86_DS;
    uint32_t off = 0;
    int disp = 0;

    ea->is_reg = (mod == 3);
    ea->reg = rm;
    if (mod == 3) return reg;

    if (addr16) {
        static const int b1[8] = {
            X86_EBX, X86_EBX, X86_EBP, X86_EBP, X86_ESI, X86_EDI, X86_EBP, X86_EBX
        };
        static const int b2[8] = {
            X86_ESI, X86_EDI, X86_ESI, X86_EDI, -1, -1, -1, -1
        };
        if (mod == 0 && rm == 6) {
            off = fetch16(cpu);
            defseg = X86_DS;
        } else {
            off = cpu->r[b1[rm]] & 0xffff;
            if (b2[rm] >= 0) off = (off + (cpu->r[b2[rm]] & 0xffff)) & 0xffff;
            if (mod == 1) off = (off + (uint32_t)(int8_t)fetch8(cpu)) & 0xffff;
            if (mod == 2) off = (off + fetch16(cpu)) & 0xffff;
            defseg = (rm == 2 || rm == 3 || (rm == 6 && mod != 0)) ? X86_SS : X86_DS;
        }
    } else if (rm == 4) {
        uint32_t sib = fetch8(cpu);
        int scale = (int)(sib >> 6);
        int index = (int)((sib >> 3) & 7);
        int base = (int)(sib & 7);
        if (mod == 0 && base == 5) {
            off = fetch32(cpu);
            defseg = X86_DS;
        } else {
            off = cpu->r[base];
            defseg = (base == X86_ESP || base == X86_EBP) ? X86_SS : X86_DS;
        }
        if (index != 4) off += cpu->r[index] << scale;
        disp = 1;
    } else if (mod == 0 && rm == 5) {
        off = fetch32(cpu);
        defseg = X86_DS;
    } else {
        off = cpu->r[rm];
        defseg = (rm == X86_EBP) ? X86_SS : X86_DS;
        disp = 1;
    }

    if (!addr16 && disp) {
        if (mod == 1) off += (uint32_t)(int8_t)fetch8(cpu);
        else if (mod == 2) off += fetch32(cpu);
    }

    if (segov >= 0) defseg = segov;
    ea->offset = off;
    ea->addr = off + segbase(cpu, defseg);
    return reg;
}

static uint32_t read_ea(struct x86cpu *cpu, struct ea *ea, int n)
{
    if (ea->is_reg) return getr(cpu, ea->reg, n);
    return mem_read(ea->addr, n);
}

static void write_ea(struct x86cpu *cpu, struct ea *ea, uint32_t v, int n)
{
    if (ea->is_reg) setr(cpu, ea->reg, v, n);
    else mem_write(ea->addr, v, n);
}

static void push_bytes(struct x86cpu *cpu, uint32_t v, int n)
{
    cpu->r[X86_ESP] -= (uint32_t)n;
    mem_write(cpu->r[X86_ESP], v, n);
}

static uint32_t pop_bytes(struct x86cpu *cpu, int n)
{
    uint32_t v = mem_read(cpu->r[X86_ESP], n);
    cpu->r[X86_ESP] += (uint32_t)n;
    return v;
}

static int cond(struct x86cpu *cpu, int cc)
{
    int cf = (cpu->eflags & X86_CF) != 0;
    int zf = (cpu->eflags & X86_ZF) != 0;
    int sf = (cpu->eflags & X86_SF) != 0;
    int of = (cpu->eflags & X86_OF) != 0;
    int pf = (cpu->eflags & X86_PF) != 0;
    switch (cc & 15) {
    case 0: return of;
    case 1: return !of;
    case 2: return cf;
    case 3: return !cf;
    case 4: return zf;
    case 5: return !zf;
    case 6: return cf || zf;
    case 7: return !cf && !zf;
    case 8: return sf;
    case 9: return !sf;
    case 10: return pf;
    case 11: return !pf;
    case 12: return sf != of;
    case 13: return sf == of;
    case 14: return zf || (sf != of);
    default: return !zf && (sf == of);
    }
}

static uint32_t alu(struct x86cpu *cpu, int op, uint32_t a, uint32_t b, int n, int *write)
{
    uint32_t m = mask_of(n);
    uint32_t r = 0;
    uint32_t cf;
    a &= m;
    b &= m;
    *write = 1;
    switch (op & 7) {
    case 0: /* add */
        r = (a + b) & m;
        flags_add(cpu, a, b, r, n);
        break;
    case 1: /* or */
        r = a | b;
        flags_logic(cpu, r, n);
        break;
    case 2: /* adc */
        cf = (cpu->eflags & X86_CF) ? 1u : 0u;
        r = (a + b + cf) & m;
        flags_add(cpu, a, b + cf, r, n);
        /* CF/OF for adc when b+cf overflows the add of the carry itself. */
        if (cf && b == m) cpu->eflags |= X86_CF;
        if (cf) {
            uint32_t s = sign_of(n);
            uint32_t mid = (b + cf) & m;
            int of1 = ((b ^ mid) & (cf ^ mid) & s) != 0;
            int of2 = ((a ^ r) & (mid ^ r) & s) != 0;
            if (of1 || of2) cpu->eflags |= X86_OF;
        }
        set_af(cpu, a, b, r);
        break;
    case 3: { /* sbb */
        uint32_t bb;
        cf = (cpu->eflags & X86_CF) ? 1u : 0u;
        bb = (b + cf) & m;
        r = (a - bb) & m;
        flags_sub(cpu, a, bb, r, n);
        if (cf && b == m) cpu->eflags |= X86_CF;
        set_af(cpu, a, b, r);
        break;
    }
    case 4: /* and */
        r = a & b;
        flags_logic(cpu, r, n);
        break;
    case 5: /* sub */
        r = (a - b) & m;
        flags_sub(cpu, a, b, r, n);
        break;
    case 6: /* xor */
        r = a ^ b;
        flags_logic(cpu, r, n);
        break;
    default: /* cmp */
        r = (a - b) & m;
        flags_sub(cpu, a, b, r, n);
        *write = 0;
        break;
    }
    return r;
}

static void do_incdec(struct x86cpu *cpu, uint32_t *slot_v, int inc, int n, int is_mem, struct ea *ea)
{
    uint32_t a = is_mem ? read_ea(cpu, ea, n) : *slot_v;
    uint32_t m = mask_of(n);
    uint32_t s = sign_of(n);
    uint32_t b = inc ? 1u : m; /* dec is add of -1, but flags differ */
    uint32_t r;
    uint32_t saved_cf = cpu->eflags & X86_CF;
    a &= m;
    if (inc) {
        r = (a + 1) & m;
        flags_add(cpu, a, 1, r, n);
    } else {
        r = (a - 1) & m;
        flags_sub(cpu, a, 1, r, n);
    }
    if (saved_cf) cpu->eflags |= X86_CF;
    else cpu->eflags &= ~X86_CF;
    (void)b; (void)s;
    if (is_mem) write_ea(cpu, ea, r, n);
    else *slot_v = (n == 4) ? r : ((*slot_v & ~m) | r);
}

static void shift_once(struct x86cpu *cpu, uint32_t *v, int op, int n, int count_one_of)
{
    uint32_t m = mask_of(n);
    uint32_t s = sign_of(n);
    uint32_t a = *v & m;
    uint32_t r = a;
    uint32_t cf = (cpu->eflags & X86_CF) ? 1u : 0u;
    int wide = n * 8;

    switch (op & 7) {
    case 0: /* rol */
        r = ((a << 1) | (a >> (wide - 1))) & m;
        if (r & 1) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        if (count_one_of) {
            if (((r & s) != 0) ^ ((cpu->eflags & X86_CF) != 0)) cpu->eflags |= X86_OF;
            else cpu->eflags &= ~X86_OF;
        }
        break;
    case 1: /* ror */
        if (a & 1) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        r = ((a >> 1) | ((a & 1) ? s : 0)) & m;
        if (count_one_of) {
            uint32_t prev = (a & s) ? 1u : 0u;
            uint32_t now = (r & (s >> 1)) ? 1u : 0u;
            if (wide == 8) now = (r & 0x40) ? 1u : 0u;
            else if (wide == 16) now = (r & 0x4000) ? 1u : 0u;
            else now = (r & 0x40000000u) ? 1u : 0u;
            if (prev ^ now) cpu->eflags |= X86_OF;
            else cpu->eflags &= ~X86_OF;
            (void)prev;
        }
        break;
    case 2: /* rcl */
        r = ((a << 1) | cf) & m;
        if (a & s) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        if (count_one_of) {
            if (((r & s) != 0) ^ ((cpu->eflags & X86_CF) != 0)) cpu->eflags |= X86_OF;
            else cpu->eflags &= ~X86_OF;
        }
        break;
    case 3: { /* rcr */
        uint32_t newcf = a & 1;
        r = ((a >> 1) | (cf ? s : 0)) & m;
        if (newcf) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        if (count_one_of) {
            if (((a & s) != 0) ^ (cf != 0)) cpu->eflags |= X86_OF;
            else cpu->eflags &= ~X86_OF;
        }
        break;
    }
    case 4: case 6: /* shl/sal */
        if (a & s) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        r = (a << 1) & m;
        if (count_one_of) {
            if (((r & s) != 0) ^ ((cpu->eflags & X86_CF) != 0)) cpu->eflags |= X86_OF;
            else cpu->eflags &= ~X86_OF;
        }
        set_szp(cpu, r, n);
        break;
    case 5: /* shr */
        if (a & 1) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        r = (a >> 1) & m;
        if (count_one_of) {
            if (a & s) cpu->eflags |= X86_OF;
            else cpu->eflags &= ~X86_OF;
        }
        set_szp(cpu, r, n);
        break;
    default: /* sar */
        if (a & 1) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        r = ((a >> 1) | (a & s)) & m;
        if (count_one_of) cpu->eflags &= ~X86_OF;
        set_szp(cpu, r, n);
        break;
    }
    *v = r;
}

static void do_shift(struct x86cpu *cpu, struct ea *ea, int op, int n, uint32_t count)
{
    uint32_t v = read_ea(cpu, ea, n);
    uint32_t mask = (n == 8) ? 63u : 31u; /* 64-bit not used; 8/16/32 all mask 31 */
    (void)mask;
    count &= 31u;
    if (count == 0) return;
    if ((op & 6) == 4 || (op & 7) == 5 || (op & 7) == 7) {
        /* shl/shr/sar: do it in one step so flags match the last bit */
        uint32_t m = mask_of(n);
        uint32_t s = sign_of(n);
        uint32_t a = v & m;
        uint32_t r;
        int wide = n * 8;
        if ((op & 7) == 4 || (op & 7) == 6) {
            if (count < 32) {
                uint64_t big = (uint64_t)a << count;
                r = (uint32_t)big & m;
                if ((big >> wide) & 1) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
            } else { r = 0; cpu->eflags &= ~X86_CF; }
            if (count == 1) {
                if (((r & s) != 0) ^ ((cpu->eflags & X86_CF) != 0)) cpu->eflags |= X86_OF;
                else cpu->eflags &= ~X86_OF;
            }
            set_szp(cpu, r, n);
        } else if ((op & 7) == 5) {
            if (count <= (uint32_t)wide)
                cpu->eflags = (a & (1u << (count - 1))) ? (cpu->eflags | X86_CF) : (cpu->eflags & ~X86_CF);
            else cpu->eflags &= ~X86_CF;
            r = (count >= (uint32_t)wide) ? 0 : (a >> count);
            if (count == 1) {
                if (a & s) cpu->eflags |= X86_OF; else cpu->eflags &= ~X86_OF;
            }
            set_szp(cpu, r, n);
        } else {
            uint32_t bit = (count > (uint32_t)wide) ? s : (1u << (count - 1));
            if (count > (uint32_t)wide) bit = s;
            if (a & ((count >= (uint32_t)wide) ? s : (1u << (count - 1)))) cpu->eflags |= X86_CF;
            else cpu->eflags &= ~X86_CF;
            if (a & s) r = count >= (uint32_t)wide ? m : ((a >> count) | (m << (wide - count)) ) & m;
            else r = count >= (uint32_t)wide ? 0 : (a >> count);
            /* fix the fill for sar */
            if (a & s) {
                if (count >= (uint32_t)wide) r = m;
                else r = (a >> count) | (m & ~((1u << (wide - count)) - 1u));
            } else {
                r = count >= (uint32_t)wide ? 0 : (a >> count);
            }
            if (count == 1) cpu->eflags &= ~X86_OF;
            set_szp(cpu, r, n);
            (void)bit;
        }
        write_ea(cpu, ea, r, n);
        return;
    }
    /* rotates, including through carry: iterate */
    {
        uint32_t i;
        for (i = 0; i < count; i++)
            shift_once(cpu, &v, op, n, i == count - 1);
        write_ea(cpu, ea, v, n);
    }
}

static void mul_flags(struct x86cpu *cpu, int overflow)
{
    if (overflow) cpu->eflags |= X86_CF | X86_OF;
    else cpu->eflags &= ~(X86_CF | X86_OF);
}

static int do_muldiv(struct x86cpu *cpu, struct ea *ea, int op, int n, uint32_t start)
{
    uint32_t src = read_ea(cpu, ea, n);
    uint32_t m = mask_of(n);
    if (op == 4) { /* mul */
        if (n == 1) {
            uint32_t r = (cpu->r[X86_EAX] & 0xff) * (src & 0xff);
            cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | (r & 0xffff);
            mul_flags(cpu, (r & 0xff00) != 0);
        } else if (n == 2) {
            uint32_t r = (cpu->r[X86_EAX] & 0xffff) * (src & 0xffff);
            cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | (r & 0xffff);
            cpu->r[X86_EDX] = (cpu->r[X86_EDX] & ~0xffffu) | ((r >> 16) & 0xffff);
            mul_flags(cpu, (r >> 16) != 0);
        } else {
            uint64_t r = (uint64_t)cpu->r[X86_EAX] * src;
            cpu->r[X86_EAX] = (uint32_t)r;
            cpu->r[X86_EDX] = (uint32_t)(r >> 32);
            mul_flags(cpu, cpu->r[X86_EDX] != 0);
        }
        return 0;
    }
    if (op == 5) { /* imul r/m */
        if (n == 1) {
            int32_t r = (int32_t)(int8_t)(cpu->r[X86_EAX] & 0xff) * (int32_t)(int8_t)src;
            cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | ((uint32_t)r & 0xffff);
            mul_flags(cpu, (int8_t)r != r);
        } else if (n == 2) {
            int32_t r = (int32_t)(int16_t)cpu->r[X86_EAX] * (int32_t)(int16_t)src;
            cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | ((uint32_t)r & 0xffff);
            cpu->r[X86_EDX] = (cpu->r[X86_EDX] & ~0xffffu) | (((uint32_t)r >> 16) & 0xffff);
            mul_flags(cpu, (int16_t)r != r);
        } else {
            int64_t r = (int64_t)(int32_t)cpu->r[X86_EAX] * (int64_t)(int32_t)src;
            cpu->r[X86_EAX] = (uint32_t)r;
            cpu->r[X86_EDX] = (uint32_t)((uint64_t)r >> 32);
            mul_flags(cpu, r != (int64_t)(int32_t)r);
        }
        return 0;
    }
    if (src == 0) {
        log_unimpl(cpu, start, "div0");
        cpu->stop = X86_RUN_FAULT;
        return -1;
    }
    if (op == 6) { /* div */
        if (n == 1) {
            uint32_t ax = cpu->r[X86_EAX] & 0xffff;
            uint32_t q = ax / (src & 0xff);
            uint32_t rem = ax % (src & 0xff);
            if (q > 0xff) { log_unimpl(cpu, start, "divof"); cpu->stop = X86_RUN_FAULT; return -1; }
            cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | ((rem & 0xff) << 8) | (q & 0xff);
        } else if (n == 2) {
            uint32_t dxax = ((cpu->r[X86_EDX] & 0xffff) << 16) | (cpu->r[X86_EAX] & 0xffff);
            uint32_t q = dxax / (src & 0xffff);
            uint32_t rem = dxax % (src & 0xffff);
            if (q > 0xffff) { log_unimpl(cpu, start, "divof"); cpu->stop = X86_RUN_FAULT; return -1; }
            cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | (q & 0xffff);
            cpu->r[X86_EDX] = (cpu->r[X86_EDX] & ~0xffffu) | (rem & 0xffff);
        } else {
            uint64_t num = ((uint64_t)cpu->r[X86_EDX] << 32) | cpu->r[X86_EAX];
            uint64_t q = num / src;
            if (q > 0xffffffffull) { log_unimpl(cpu, start, "divof"); cpu->stop = X86_RUN_FAULT; return -1; }
            cpu->r[X86_EAX] = (uint32_t)q;
            cpu->r[X86_EDX] = (uint32_t)(num % src);
        }
        return 0;
    }
    /* idiv */
    if (n == 1) {
        int32_t ax = (int16_t)(cpu->r[X86_EAX] & 0xffff);
        int32_t d = (int8_t)src;
        int32_t q = ax / d;
        int32_t rem = ax % d;
        if (q != (int8_t)q) { log_unimpl(cpu, start, "divof"); cpu->stop = X86_RUN_FAULT; return -1; }
        cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | (((uint32_t)rem & 0xff) << 8) | ((uint32_t)q & 0xff);
    } else if (n == 2) {
        int32_t num = (int32_t)(((cpu->r[X86_EDX] & 0xffff) << 16) | (cpu->r[X86_EAX] & 0xffff));
        int32_t d = (int16_t)src;
        int32_t q = num / d;
        int32_t rem = num % d;
        if (q != (int16_t)q) { log_unimpl(cpu, start, "divof"); cpu->stop = X86_RUN_FAULT; return -1; }
        cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | ((uint32_t)q & 0xffff);
        cpu->r[X86_EDX] = (cpu->r[X86_EDX] & ~0xffffu) | ((uint32_t)rem & 0xffff);
    } else {
        int64_t num = (int64_t)(((uint64_t)cpu->r[X86_EDX] << 32) | cpu->r[X86_EAX]);
        int64_t d = (int32_t)src;
        int64_t q, rem;
        if (d == -1 && num == (int64_t)((uint64_t)1 << 63)) {
            log_unimpl(cpu, start, "divof");
            cpu->stop = X86_RUN_FAULT;
            return -1;
        }
        q = num / d;
        rem = num % d;
        if (q != (int64_t)(int32_t)q) { log_unimpl(cpu, start, "divof"); cpu->stop = X86_RUN_FAULT; return -1; }
        cpu->r[X86_EAX] = (uint32_t)q;
        cpu->r[X86_EDX] = (uint32_t)rem;
    }
    (void)m;
    return 0;
}

static void fpu_push(struct x86cpu *cpu, double v)
{
    cpu->fpu_top = (uint8_t)((cpu->fpu_top - 1) & 7);
    cpu->fpu_st[cpu->fpu_top] = v;
    cpu->fpu_tw &= (uint16_t)~(3u << (cpu->fpu_top * 2));
}

static double fpu_pop(struct x86cpu *cpu)
{
    double v = cpu->fpu_st[cpu->fpu_top];
    cpu->fpu_tw |= (uint16_t)(3u << (cpu->fpu_top * 2));
    cpu->fpu_top = (uint8_t)((cpu->fpu_top + 1) & 7);
    return v;
}

static int sti(struct x86cpu *cpu, int i)
{
    return (cpu->fpu_top + i) & 7;
}

static int do_fpu(struct x86cpu *cpu, uint32_t op, int addr16, int segov, uint32_t start)
{
    uint32_t modrm, mod, reg, rm;
    struct ea ea;
    double v;
    int st;

    /* Peek by decoding modrm. Opcode already consumed. */
    modrm = *hp(cpu->eip);
    mod = modrm >> 6;
    reg = (modrm >> 3) & 7;
    rm = modrm & 7;

    if (mod == 3) {
        fetch8(cpu);
        st = sti(cpu, (int)rm);
        switch (op) {
        case 0xD8:
            v = cpu->fpu_st[cpu->fpu_top];
            switch (reg) {
            case 0: v += cpu->fpu_st[st]; break;
            case 1: v *= cpu->fpu_st[st]; break;
            case 2: cpu->fpu_st[st] = cpu->fpu_st[st] - v; goto store_rm_d8;
            case 3: cpu->fpu_st[st] = cpu->fpu_st[st] / v; goto store_rm_d8;
            case 4: v = cpu->fpu_st[st] - v; break;
            case 5: v = v - cpu->fpu_st[st]; break;
            case 6: v = cpu->fpu_st[st] / v; break;
            default: v = v / cpu->fpu_st[st]; break;
            }
            cpu->fpu_st[cpu->fpu_top] = v;
            return 0;
        store_rm_d8:
            return 0;
        case 0xD9:
            if (reg == 0) { /* fld st(i) */
                fpu_push(cpu, cpu->fpu_st[sti(cpu, (int)rm)]);
                return 0;
            }
            if (reg == 1) { /* fxch */
                double t = cpu->fpu_st[cpu->fpu_top];
                cpu->fpu_st[cpu->fpu_top] = cpu->fpu_st[st];
                cpu->fpu_st[st] = t;
                return 0;
            }
            if (rm == 0 && reg == 2) return 0; /* fnop D9 D0, rm field varies: D9 D0 is reg=2 rm=0 */
            if (reg == 4) {
                switch (rm) {
                case 0: cpu->fpu_st[cpu->fpu_top] = -cpu->fpu_st[cpu->fpu_top]; return 0; /* fchs */
                case 1: cpu->fpu_st[cpu->fpu_top] = cpu->fpu_st[cpu->fpu_top] < 0 ? -cpu->fpu_st[cpu->fpu_top] : cpu->fpu_st[cpu->fpu_top]; return 0;
                case 4: return 0; /* ftst: leave SW alone for now */
                case 5: cpu->fpu_st[cpu->fpu_top] = 1.0; return 0; /* fld1 is D9 E8 = reg 5 rm 0 */
                case 6: cpu->fpu_st[cpu->fpu_top] = 0.0; return 0;
                default: break;
                }
            }
            if (reg == 5 && rm == 0) { fpu_push(cpu, 1.0); return 0; } /* fld1 */
            if (reg == 5 && rm == 6) { fpu_push(cpu, 0.0); return 0; } /* fldz */
            if (reg == 6 && rm == 6) { cpu->fpu_top = (uint8_t)((cpu->fpu_top + 1) & 7); return 0; }
            if (reg == 6 && rm == 7) { cpu->fpu_top = (uint8_t)((cpu->fpu_top - 1) & 7); return 0; }
            if (reg == 7 && rm == 0) return 0; /* fnstsw is DF E0, not here */
            break;
        case 0xDA:
            if (reg == 5 && rm == 1) return 0; /* fucompp: ignore flags detail */
            break;
        case 0xDB:
            if (reg == 4 && rm == 3) { /* fninit */
                cpu->fpu_cw = 0x037f;
                cpu->fpu_sw = 0;
                cpu->fpu_tw = 0xffff;
                cpu->fpu_top = 0;
                memset(cpu->fpu_st, 0, sizeof(cpu->fpu_st));
                return 0;
            }
            break;
        case 0xDD:
            if (reg == 2) return 0; /* fst st(i) already there if same; copy */
            if (reg == 2) { cpu->fpu_st[st] = cpu->fpu_st[cpu->fpu_top]; return 0; }
            if (reg == 3) { cpu->fpu_st[st] = cpu->fpu_st[cpu->fpu_top]; fpu_pop(cpu); return 0; }
            if (reg == 4) return 0; /* fucom */
            if (reg == 5) { fpu_pop(cpu); return 0; } /* fucomp roughly */
            break;
        case 0xDE:
            if (reg == 3 && rm == 1) { fpu_pop(cpu); fpu_pop(cpu); return 0; } /* fcompp */
            v = cpu->fpu_st[cpu->fpu_top];
            switch (reg) {
            case 0: cpu->fpu_st[st] += v; fpu_pop(cpu); return 0;
            case 1: cpu->fpu_st[st] *= v; fpu_pop(cpu); return 0;
            case 4: cpu->fpu_st[st] -= v; fpu_pop(cpu); return 0;
            case 5: cpu->fpu_st[st] = v - cpu->fpu_st[st]; fpu_pop(cpu); return 0;
            case 6: cpu->fpu_st[st] /= v; fpu_pop(cpu); return 0;
            case 7: cpu->fpu_st[st] = v / cpu->fpu_st[st]; fpu_pop(cpu); return 0;
            default: break;
            }
            break;
        case 0xDF:
            if (reg == 4 && rm == 0) { /* fnstsw ax */
                cpu->fpu_sw = (uint16_t)((cpu->fpu_sw & ~0x3800) | ((cpu->fpu_top & 7) << 11));
                cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | cpu->fpu_sw;
                return 0;
            }
            break;
        default:
            break;
        }
        log_unimpl(cpu, start, "fpu");
        return -1;
    }

    /* memory forms */
    reg = (unsigned)decode_modrm(cpu, addr16, segov, &ea);
    switch (op) {
    case 0xD8: /* float32 arith */
    case 0xDC: { /* float64 arith */
        float f;
        double d;
        if (op == 0xD8) { memcpy(&f, hp(ea.addr), 4); d = f; }
        else d = 0, memcpy(&d, hp(ea.addr), 8);
        v = cpu->fpu_st[cpu->fpu_top];
        switch (reg) {
        case 0: v += d; break;
        case 1: v *= d; break;
        case 2: v -= d; break;
        case 3: v /= d; break;
        case 4: v = d - v; break; /* fsubr */
        case 5: v = d / v; break;
        case 6: v -= d; break;
        default: v /= d; break;
        }
        if (op == 0xDC && reg >= 6) { /* some DC forms pop; keep it simple */ }
        cpu->fpu_st[cpu->fpu_top] = v;
        return 0;
    }
    case 0xD9:
        if (reg == 0) { float f; memcpy(&f, hp(ea.addr), 4); fpu_push(cpu, f); return 0; }
        if (reg == 2 || reg == 3) {
            float f = (float)cpu->fpu_st[cpu->fpu_top];
            memcpy(hp(ea.addr), &f, 4);
            if (reg == 3) fpu_pop(cpu);
            return 0;
        }
        if (reg == 5) { cpu->fpu_cw = (uint16_t)mem_read(ea.addr, 2); return 0; } /* fldcw */
        if (reg == 7) { mem_write(ea.addr, cpu->fpu_cw, 2); return 0; } /* fnstcw */
        break;
    case 0xDD:
        if (reg == 0) { double d; memcpy(&d, hp(ea.addr), 8); fpu_push(cpu, d); return 0; }
        if (reg == 2 || reg == 3) {
            double d = cpu->fpu_st[cpu->fpu_top];
            memcpy(hp(ea.addr), &d, 8);
            if (reg == 3) fpu_pop(cpu);
            return 0;
        }
        if (reg == 7) {
            cpu->fpu_sw = (uint16_t)((cpu->fpu_sw & ~0x3800) | ((cpu->fpu_top & 7) << 11));
            mem_write(ea.addr, cpu->fpu_sw, 2);
            return 0;
        }
        break;
    case 0xDB:
        if (reg == 0) { fpu_push(cpu, (double)(int32_t)mem_read(ea.addr, 4)); return 0; }
        if (reg == 3) {
            mem_write(ea.addr, (uint32_t)(int32_t)cpu->fpu_st[cpu->fpu_top], 4);
            fpu_pop(cpu);
            return 0;
        }
        break;
    case 0xDF:
        if (reg == 0) { fpu_push(cpu, (double)(int16_t)mem_read(ea.addr, 2)); return 0; }
        if (reg == 5) { fpu_push(cpu, (double)(int64_t)((uint64_t)mem_read(ea.addr, 4) | ((uint64_t)mem_read(ea.addr + 4, 4) << 32))); return 0; }
        if (reg == 3) { mem_write(ea.addr, (uint32_t)(int16_t)cpu->fpu_st[cpu->fpu_top], 2); fpu_pop(cpu); return 0; }
        if (reg == 7) {
            int64_t q = (int64_t)cpu->fpu_st[cpu->fpu_top];
            mem_write(ea.addr, (uint32_t)q, 4);
            mem_write(ea.addr + 4, (uint32_t)((uint64_t)q >> 32), 4);
            fpu_pop(cpu);
            return 0;
        }
        break;
    default:
        break;
    }
    log_unimpl(cpu, start, "fpu");
    return -1;
}

static void string_op(struct x86cpu *cpu, int op, int n, int rep, int segov)
{
    int delta = (cpu->eflags & X86_DF) ? -n : n;
    int seg = segov >= 0 ? segov : X86_DS;
    uint32_t count = 1;
    int use_rep = (rep != 0);

    if (use_rep) {
        count = cpu->r[X86_ECX];
        if (count == 0) return;
    }
    while (count) {
        uint32_t srca = cpu->r[X86_ESI] + segbase(cpu, seg);
        uint32_t dsta = cpu->r[X86_EDI] + segbase(cpu, X86_ES);
        if (op == 0) { /* movs */
            mem_write(dsta, mem_read(srca, n), n);
            cpu->r[X86_ESI] += (uint32_t)delta;
            cpu->r[X86_EDI] += (uint32_t)delta;
        } else if (op == 1) { /* cmps */
            uint32_t a = mem_read(srca, n);
            uint32_t b = mem_read(dsta, n);
            flags_sub(cpu, a, b, (a - b) & mask_of(n), n);
            cpu->r[X86_ESI] += (uint32_t)delta;
            cpu->r[X86_EDI] += (uint32_t)delta;
        } else if (op == 2) { /* stos */
            mem_write(dsta, getr(cpu, X86_EAX, n), n);
            cpu->r[X86_EDI] += (uint32_t)delta;
        } else if (op == 3) { /* lods */
            setr(cpu, X86_EAX, mem_read(srca, n), n);
            cpu->r[X86_ESI] += (uint32_t)delta;
        } else { /* scas */
            uint32_t a = getr(cpu, X86_EAX, n);
            uint32_t b = mem_read(dsta, n);
            flags_sub(cpu, a, b, (a - b) & mask_of(n), n);
            cpu->r[X86_EDI] += (uint32_t)delta;
        }
        if (use_rep) {
            cpu->r[X86_ECX]--;
            count--;
            if ((op == 1 || op == 4) && count) {
                int zf = (cpu->eflags & X86_ZF) != 0;
                if (rep == 1 && !zf) break;       /* repe */
                if (rep == 2 && zf) break;        /* repne */
            }
        } else break;
    }
}

static uint32_t bit_off(uint32_t base, int32_t bit, int n, uint32_t *addr_io)
{
    int bits = n * 8;
    if (bit >= 0) {
        *addr_io = base + (uint32_t)((bit / bits) * n);
        return (uint32_t)(bit % bits);
    }
    {
        int32_t q = bit / bits;
        int32_t r = bit % bits;
        if (r) { q -= 1; r += bits; }
        *addr_io = base + (uint32_t)(q * n);
        return (uint32_t)r;
    }
}

static int do_0f(struct x86cpu *cpu, int opsize_n, int addr16, int segov, int pref, uint32_t start)
{
    uint32_t op = fetch8(cpu);
    struct ea ea;
    int reg, n = opsize_n;
    uint32_t v, count;

    if (pref == 3 && op == 0x1e) { /* endbr32: f3 0f 1e fb */
        if (*hp(cpu->eip) == 0xfb) fetch8(cpu);
        return 0;
    }
    switch (op) {
    case 0x05: /* syscall */
    case 0x34: /* sysenter */
        log_unimpl(cpu, start, "sysenter");
        return -1;
    case 0x0B:
        log_unimpl(cpu, start, "ud2");
        cpu->stop = X86_RUN_FAULT;
        return -1;
    case 0x18: /* prefetch */
    case 0x1F: /* nop */
        decode_modrm(cpu, addr16, segov, &ea);
        return 0;
    case 0x1E:
        fetch8(cpu);
        return 0;
    case 0x31: { /* rdtsc */
        uint64_t t = cpu->icount * 10u;
        cpu->r[X86_EAX] = (uint32_t)t;
        cpu->r[X86_EDX] = (uint32_t)(t >> 32);
        return 0;
    }
    case 0xA2: { /* cpuid: i686, no SSE. Wine then stays on the integer paths. */
        uint32_t leaf = cpu->r[X86_EAX];
        uint32_t a = 0, b = 0, c = 0, d = 0;
        if (leaf == 0) {
            a = 2; b = 0x756e6547; d = 0x49656e69; c = 0x6c65746e; /* "GenuineIntel" */
        } else if (leaf == 1) {
            a = 0x00000681; /* family 6, model 8 */
            d = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 8) | (1u << 15); /* FPU TSC MSR CX8 CMOV */
            c = 0;
            b = 0;
        } else if (leaf == 0x80000000) {
            a = 0x80000001;
        }
        cpu->r[X86_EAX] = a; cpu->r[X86_EBX] = b; cpu->r[X86_ECX] = c; cpu->r[X86_EDX] = d;
        return 0;
    }
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B:
    case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (cond(cpu, (int)op & 15))
            setr(cpu, reg, read_ea(cpu, &ea, n), n);
        return 0;
    case 0x80: case 0x81: case 0x82: case 0x83:
    case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8A: case 0x8B:
    case 0x8C: case 0x8D: case 0x8E: case 0x8F: {
        int32_t rel = (int32_t)fetch32(cpu);
        if (cond(cpu, (int)op & 15)) cpu->eip += (uint32_t)rel;
        return 0;
    }
    case 0x90: case 0x91: case 0x92: case 0x93:
    case 0x94: case 0x95: case 0x96: case 0x97:
    case 0x98: case 0x99: case 0x9A: case 0x9B:
    case 0x9C: case 0x9D: case 0x9E: case 0x9F:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        write_ea(cpu, &ea, cond(cpu, (int)op & 15) ? 1u : 0u, 1);
        (void)reg;
        return 0;
    case 0xA3: case 0xAB: case 0xB3: case 0xBB: { /* bt/bts/btr/btc reg */
        uint32_t bit;
        uint32_t addr;
        uint32_t base;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        bit = getr(cpu, reg, n);
        if (ea.is_reg) {
            bit &= (n * 8 - 1);
            base = getr(cpu, ea.reg, n);
            if (base & (1u << bit)) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
            if (op == 0xAB) base |= (1u << bit);
            if (op == 0xB3) base &= ~(1u << bit);
            if (op == 0xBB) base ^= (1u << bit);
            if (op != 0xA3) setr(cpu, ea.reg, base, n);
        } else {
            uint32_t b = bit_off(ea.addr, (int32_t)bit, n, &addr);
            base = mem_read(addr, n);
            if (base & (1u << b)) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
            if (op == 0xAB) base |= (1u << b);
            if (op == 0xB3) base &= ~(1u << b);
            if (op == 0xBB) base ^= (1u << b);
            if (op != 0xA3) mem_write(addr, base, n);
        }
        return 0;
    }
    case 0xA4: case 0xA5: case 0xAC: case 0xAD: { /* shld/shrd */
        uint32_t a, b, r;
        int width = n * 8;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        count = (op == 0xA4 || op == 0xAC) ? fetch8(cpu) : (cpu->r[X86_ECX] & 31);
        count &= 31;
        a = read_ea(cpu, &ea, n);
        b = getr(cpu, reg, n);
        if (count == 0) return 0;
        if (op == 0xA4 || op == 0xA5) {
            if (count < (uint32_t)width)
                r = (a << count) | (b >> (width - count));
            else r = b << (count - width);
            if (a & (1u << (width - count))) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        } else {
            if (count < (uint32_t)width)
                r = (a >> count) | (b << (width - count));
            else r = b >> (count - width);
            if (a & (1u << (count - 1))) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        }
        r &= mask_of(n);
        set_szp(cpu, r, n);
        write_ea(cpu, &ea, r, n);
        return 0;
    }
    case 0xAF: /* imul r, r/m */
        reg = decode_modrm(cpu, addr16, segov, &ea);
        {
            uint32_t a = getr(cpu, reg, n);
            uint32_t b = read_ea(cpu, &ea, n);
            if (n == 1) {
                int32_t r = (int32_t)(int8_t)a * (int32_t)(int8_t)b;
                setr(cpu, reg, (uint32_t)r, 1);
                mul_flags(cpu, r != (int8_t)r);
            } else if (n == 2) {
                int32_t r = (int32_t)(int16_t)a * (int32_t)(int16_t)b;
                setr(cpu, reg, (uint32_t)r, 2);
                mul_flags(cpu, r != (int16_t)r);
            } else {
                int64_t r = (int64_t)(int32_t)a * (int64_t)(int32_t)b;
                setr(cpu, reg, (uint32_t)r, 4);
                mul_flags(cpu, r != (int64_t)(int32_t)r);
            }
        }
        return 0;
    case 0xB0: case 0xB1: { /* cmpxchg */
        uint32_t dst, src, acc;
        int bytes = (op == 0xB0) ? 1 : n;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        dst = read_ea(cpu, &ea, bytes);
        src = getr(cpu, reg, bytes);
        acc = getr(cpu, X86_EAX, bytes);
        flags_sub(cpu, acc, dst, (acc - dst) & mask_of(bytes), bytes);
        if (acc == dst) write_ea(cpu, &ea, src, bytes);
        else setr(cpu, X86_EAX, dst, bytes);
        return 0;
    }
    case 0xB6: case 0xB7: /* movzx */
        reg = decode_modrm(cpu, addr16, segov, &ea);
        setr(cpu, reg, read_ea(cpu, &ea, op == 0xB6 ? 1 : 2), n);
        return 0;
    case 0xBE: case 0xBF: { /* movsx */
        uint32_t s;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        s = read_ea(cpu, &ea, op == 0xBE ? 1 : 2);
        if (op == 0xBE) s = (uint32_t)(int32_t)(int8_t)s;
        else s = (uint32_t)(int32_t)(int16_t)s;
        setr(cpu, reg, s, n);
        return 0;
    }
    case 0xBA: { /* bt/bts/btr/btc imm8 */
        uint32_t bit;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        bit = fetch8(cpu) & (n == 1 ? 7 : n == 2 ? 15 : 31);
        v = read_ea(cpu, &ea, n);
        if (v & (1u << bit)) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
        if (reg == 5) v |= (1u << bit);
        else if (reg == 6) v &= ~(1u << bit);
        else if (reg == 7) v ^= (1u << bit);
        else if (reg != 4) { log_unimpl(cpu, start, "0fba"); return -1; }
        if (reg != 4) write_ea(cpu, &ea, v, n);
        return 0;
    }
    case 0xBC: case 0xBD: { /* bsf / bsr */
        uint32_t src;
        int i, found = -1;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        src = read_ea(cpu, &ea, n);
        if (src == 0) {
            cpu->eflags |= X86_ZF;
            return 0;
        }
        cpu->eflags &= ~X86_ZF;
        if (op == 0xBC) {
            for (i = 0; i < n * 8; i++) if (src & (1u << i)) { found = i; break; }
        } else {
            for (i = n * 8 - 1; i >= 0; i--) if (src & (1u << i)) { found = i; break; }
        }
        setr(cpu, reg, (uint32_t)found, n);
        return 0;
    }
    case 0xC0: case 0xC1: { /* xadd */
        uint32_t dst, src, r;
        int bytes = (op == 0xC0) ? 1 : n;
        int write = 1;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        dst = read_ea(cpu, &ea, bytes);
        src = getr(cpu, reg, bytes);
        r = alu(cpu, 0, dst, src, bytes, &write);
        setr(cpu, reg, dst, bytes);
        write_ea(cpu, &ea, r, bytes);
        return 0;
    }
    case 0xC7: /* cmpxchg8b */
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (reg == 1 && !ea.is_reg) {
            uint64_t mem, exp, des;
            mem = (uint64_t)mem_read(ea.addr, 4) | ((uint64_t)mem_read(ea.addr + 4, 4) << 32);
            exp = (uint64_t)cpu->r[X86_EAX] | ((uint64_t)cpu->r[X86_EDX] << 32);
            des = (uint64_t)cpu->r[X86_EBX] | ((uint64_t)cpu->r[X86_ECX] << 32);
            if (mem == exp) {
                mem_write(ea.addr, (uint32_t)des, 4);
                mem_write(ea.addr + 4, (uint32_t)(des >> 32), 4);
                cpu->eflags |= X86_ZF;
            } else {
                cpu->r[X86_EAX] = (uint32_t)mem;
                cpu->r[X86_EDX] = (uint32_t)(mem >> 32);
                cpu->eflags &= ~X86_ZF;
            }
            return 0;
        }
        break;
    case 0xC8: case 0xC9: case 0xCA: case 0xCB:
    case 0xCC: case 0xCD: case 0xCE: case 0xCF: { /* bswap */
        uint32_t x = cpu->r[op & 7];
        if (n == 2) cpu->r[op & 7] = (cpu->r[op & 7] & ~0xffffu);
        else cpu->r[op & 7] = (x >> 24) | ((x >> 8) & 0xff00) | ((x << 8) & 0xff0000) | (x << 24);
        return 0;
    }
    case 0xAE: /* fences, ldmxcsr, stmxcsr, fxsave as nop-ish */
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (reg == 2 && !ea.is_reg) { cpu->mxcsr = mem_read(ea.addr, 4); return 0; }
        if (reg == 3 && !ea.is_reg) { mem_write(ea.addr, cpu->mxcsr, 4); return 0; }
        if (reg >= 5 || ea.is_reg) return 0; /* lfence/mfence/sfence/clflush */
        break;
    default:
        break;
    }
    /* SSE moves some compilers still emit despite -mno-sse (memset patterns). */
    if (op == 0x10 || op == 0x11 || op == 0x28 || op == 0x29 || op == 0x6F || op == 0x7F ||
        op == 0x6E || op == 0x7E || op == 0xEF || op == 0x57 || op == 0x56 || op == 0x54) {
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (op == 0xEF || op == 0x57) { /* pxor / xorps */
            int i;
            if (ea.is_reg) {
                for (i = 0; i < 16; i++) cpu->xmm[reg][i] ^= cpu->xmm[ea.reg][i];
            } else {
                for (i = 0; i < 16; i++) cpu->xmm[reg][i] ^= hp(ea.addr)[i];
            }
            return 0;
        }
        if (op == 0x10 || op == 0x28 || op == 0x6F) {
            if (ea.is_reg) memcpy(cpu->xmm[reg], cpu->xmm[ea.reg], 16);
            else memcpy(cpu->xmm[reg], hp(ea.addr), 16);
            return 0;
        }
        if (op == 0x11 || op == 0x29 || op == 0x7F) {
            if (ea.is_reg) memcpy(cpu->xmm[ea.reg], cpu->xmm[reg], 16);
            else memcpy(hp(ea.addr), cpu->xmm[reg], 16);
            return 0;
        }
        if (op == 0x6E) { /* movd xmm, r/m32 */
            memset(cpu->xmm[reg], 0, 16);
            v = read_ea(cpu, &ea, 4);
            memcpy(cpu->xmm[reg], &v, 4);
            return 0;
        }
        if (op == 0x7E && pref != 3) { /* movd r/m32, xmm */
            memcpy(&v, cpu->xmm[reg], 4);
            write_ea(cpu, &ea, v, 4);
            return 0;
        }
        if (op == 0x7E && pref == 3) { /* movq xmm, r/m64 with F3, or movq r/m64, xmm */
            if (ea.is_reg) memcpy(cpu->xmm[reg], cpu->xmm[ea.reg], 8);
            else memcpy(cpu->xmm[reg], hp(ea.addr), 8);
            memset(cpu->xmm[reg] + 8, 0, 8);
            return 0;
        }
    }
    log_unimpl(cpu, start, "0f");
    return -1;
}

static int step(struct x86cpu *cpu)
{
    uint32_t start = cpu->eip;
    int segov = -1;
    int opsz = 4;
    int addr16 = 0;
    int lock = 0;
    int rep = 0; /* 1 repe/rep, 2 repne */
    int pref66 = 0;
    int npref = 0;
    uint32_t op, reg, v, imm;
    struct ea ea;
    int write;
    int n;

    if (cpu->eip == cpu->bop && cpu->bop) {
        if (!cpu->service) { cpu->stop = X86_RUN_STOP; return -1; }
        return cpu->service(cpu, 0);
    }
    if (cpu->eip == cpu->unx && cpu->unx) {
        if (!cpu->service) { cpu->stop = X86_RUN_STOP; return -1; }
        return cpu->service(cpu, 1);
    }

    for (;;) {
        uint32_t b = *hp(cpu->eip);
        if (b == 0x26) segov = X86_ES;
        else if (b == 0x2E) segov = X86_CS;
        else if (b == 0x36) segov = X86_SS;
        else if (b == 0x3E) segov = X86_DS;
        else if (b == 0x64) segov = X86_FS;
        else if (b == 0x65) segov = X86_GS;
        else if (b == 0x66) { opsz = 2; pref66 = 1; }
        else if (b == 0x67) addr16 = 1;
        else if (b == 0xF0) lock = 1;
        else if (b == 0xF2) rep = 2;
        else if (b == 0xF3) rep = 1;
        else break;
        fetch8(cpu);
        if (++npref > 14) { log_unimpl(cpu, start, "prefix"); return -1; }
    }

    op = fetch8(cpu);
    n = opsz;

    if (op == 0x0F) return do_0f(cpu, n, addr16, segov, rep, start);

    if (op >= 0xD8 && op <= 0xDF) return do_fpu(cpu, op, addr16, segov, start);

    /* ALU r/m, r  and  r, r/m. Accumulator-immediate forms are x4/x5. */
    if (op < 0x40 && (op & 7) <= 3) {
        int bytes = (op & 1) ? n : 1;
        int opi = (int)((op >> 3) & 7);
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if ((op & 2) == 0) {
            /* r/m, r */
            uint32_t a = read_ea(cpu, &ea, bytes);
            uint32_t b = getr(cpu, reg, bytes);
            uint32_t r = alu(cpu, opi, a, b, bytes, &write);
            if (write) write_ea(cpu, &ea, r, bytes);
        } else {
            uint32_t a = getr(cpu, reg, bytes);
            uint32_t b = read_ea(cpu, &ea, bytes);
            uint32_t r = alu(cpu, opi, a, b, bytes, &write);
            if (write) setr(cpu, reg, r, bytes);
        }
        (void)lock;
        return 0;
    }

    switch (op) {
    case 0x04: case 0x0C: case 0x14: case 0x1C:
    case 0x24: case 0x2C: case 0x34: case 0x3C: {
        int opi = (int)((op >> 3) & 7);
        imm = fetch8(cpu);
        v = alu(cpu, opi, cpu->r[X86_EAX], imm, 1, &write);
        if (write) set8(cpu, X86_EAX, v);
        return 0;
    }
    case 0x05: case 0x0D: case 0x15: case 0x1D:
    case 0x25: case 0x2D: case 0x35: case 0x3D: {
        int opi = (int)((op >> 3) & 7);
        imm = n == 2 ? fetch16(cpu) : fetch32(cpu);
        v = alu(cpu, opi, getr(cpu, X86_EAX, n), imm, n, &write);
        if (write) setr(cpu, X86_EAX, v, n);
        return 0;
    }
    case 0x06: push_bytes(cpu, cpu->seg[X86_ES], n); return 0;
    case 0x07: cpu->seg[X86_ES] = pop_bytes(cpu, n); return 0;
    case 0x0E: push_bytes(cpu, cpu->seg[X86_CS], n); return 0;
    case 0x16: push_bytes(cpu, cpu->seg[X86_SS], n); return 0;
    case 0x17: cpu->seg[X86_SS] = pop_bytes(cpu, n); return 0;
    case 0x1E: push_bytes(cpu, cpu->seg[X86_DS], n); return 0;
    case 0x1F: cpu->seg[X86_DS] = pop_bytes(cpu, n); return 0;
    case 0x27: case 0x2F: case 0x37: case 0x3F: /* daa/das/aaa/aas */
        return 0;
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47: { /* inc */
        uint32_t t = getr(cpu, (int)op & 7, n);
        do_incdec(cpu, &t, 1, n, 0, NULL);
        setr(cpu, (int)op & 7, t, n);
        return 0;
    }
    case 0x48: case 0x49: case 0x4A: case 0x4B:
    case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
        uint32_t t = getr(cpu, (int)op & 7, n);
        do_incdec(cpu, &t, 0, n, 0, NULL);
        setr(cpu, (int)op & 7, t, n);
        return 0;
    }
    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57:
        push_bytes(cpu, getr(cpu, (int)op & 7, n), n);
        return 0;
    case 0x58: case 0x59: case 0x5A: case 0x5B:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        setr(cpu, (int)op & 7, pop_bytes(cpu, n), n);
        return 0;
    case 0x60: { /* pusha */
        uint32_t sp = cpu->r[X86_ESP];
        int i;
        for (i = 0; i < 8; i++) push_bytes(cpu, i == X86_ESP ? sp : getr(cpu, i, n), n);
        return 0;
    }
    case 0x61: { /* popa */
        int i;
        for (i = 7; i >= 0; i--) {
            uint32_t val = pop_bytes(cpu, n);
            if (i != X86_ESP) setr(cpu, i, val, n);
        }
        return 0;
    }
    case 0x68:
        push_bytes(cpu, n == 2 ? fetch16(cpu) : fetch32(cpu), n);
        return 0;
    case 0x6A:
        push_bytes(cpu, (uint32_t)(int32_t)(int8_t)fetch8(cpu), n);
        return 0;
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        int8_t rel = (int8_t)fetch8(cpu);
        if (cond(cpu, (int)op & 15)) cpu->eip += (uint32_t)(int32_t)rel;
        return 0;
    }
    case 0x80: case 0x82: {
        reg = decode_modrm(cpu, addr16, segov, &ea);
        imm = fetch8(cpu);
        v = alu(cpu, (int)reg, read_ea(cpu, &ea, 1), imm, 1, &write);
        if (write) write_ea(cpu, &ea, v, 1);
        return 0;
    }
    case 0x81: {
        reg = decode_modrm(cpu, addr16, segov, &ea);
        imm = n == 2 ? fetch16(cpu) : fetch32(cpu);
        v = alu(cpu, (int)reg, read_ea(cpu, &ea, n), imm, n, &write);
        if (write) write_ea(cpu, &ea, v, n);
        return 0;
    }
    case 0x83: {
        reg = decode_modrm(cpu, addr16, segov, &ea);
        imm = (uint32_t)(int32_t)(int8_t)fetch8(cpu);
        v = alu(cpu, (int)reg, read_ea(cpu, &ea, n), imm, n, &write);
        if (write) write_ea(cpu, &ea, v, n);
        return 0;
    }
    case 0x84: case 0x85: { /* test */
        int bytes = op == 0x84 ? 1 : n;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        flags_logic(cpu, read_ea(cpu, &ea, bytes) & getr(cpu, reg, bytes), bytes);
        return 0;
    }
    case 0x86: case 0x87: { /* xchg */
        int bytes = op == 0x86 ? 1 : n;
        uint32_t a, b;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        a = getr(cpu, reg, bytes);
        b = read_ea(cpu, &ea, bytes);
        setr(cpu, reg, b, bytes);
        write_ea(cpu, &ea, a, bytes);
        return 0;
    }
    case 0x88: case 0x89:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        write_ea(cpu, &ea, getr(cpu, reg, op == 0x88 ? 1 : n), op == 0x88 ? 1 : n);
        return 0;
    case 0x8A: case 0x8B:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        setr(cpu, reg, read_ea(cpu, &ea, op == 0x8A ? 1 : n), op == 0x8A ? 1 : n);
        return 0;
    case 0x8C: /* mov r/m, sreg */
        reg = decode_modrm(cpu, addr16, segov, &ea);
        write_ea(cpu, &ea, cpu->seg[reg & 7], n == 2 ? 2 : 2);
        if (!ea.is_reg && n == 4) {
            /* 32-bit store of a selector zero-extends */
            mem_write(ea.addr, cpu->seg[reg & 7], 4);
        } else if (ea.is_reg) setr(cpu, ea.reg, cpu->seg[reg & 7], n);
        return 0;
    case 0x8D: /* lea */
        reg = decode_modrm(cpu, addr16, -1, &ea);
        setr(cpu, reg, ea.offset, n);
        return 0;
    case 0x8E: { /* mov sreg, r/m */
        uint32_t sel;
        uint32_t old = cpu->seg[X86_FS];
        reg = decode_modrm(cpu, addr16, segov, &ea);
        sel = read_ea(cpu, &ea, 2);
        if ((reg & 7) == X86_CS) { log_unimpl(cpu, start, "mov cs"); return -1; }
        cpu->seg[reg & 7] = sel & 0xffff;
        if ((reg & 7) == X86_FS && (sel & 0xffff) != (old & 0xffff)) {
            /* No descriptor table. A reload of the selector Wine handed us keeps the TEB. */
            if ((sel & 0xffff) == 0) cpu->fs_base = 0;
        }
        return 0;
    }
    case 0x8F: /* pop r/m */
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (reg != 0) { log_unimpl(cpu, start, "pop"); return -1; }
        write_ea(cpu, &ea, pop_bytes(cpu, n), n);
        return 0;
    case 0x90: case 0x91: case 0x92: case 0x93:
    case 0x94: case 0x95: case 0x96: case 0x97:
        if (op == 0x90) return 0; /* nop, or pause if F3 */
        v = cpu->r[X86_EAX];
        setr(cpu, X86_EAX, getr(cpu, (int)op & 7, n), n);
        setr(cpu, (int)op & 7, v, n);
        return 0;
    case 0x98: /* cwde / cbw */
        if (n == 2) cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xffffu) | (uint32_t)(int16_t)(int8_t)cpu->r[X86_EAX];
        else cpu->r[X86_EAX] = (uint32_t)(int32_t)(int16_t)cpu->r[X86_EAX];
        return 0;
    case 0x99: /* cdq / cwd */
        if (n == 2) {
            uint32_t dx = (cpu->r[X86_EAX] & 0x8000) ? 0xffff : 0;
            cpu->r[X86_EDX] = (cpu->r[X86_EDX] & ~0xffffu) | dx;
        } else cpu->r[X86_EDX] = (cpu->r[X86_EAX] & 0x80000000u) ? 0xffffffffu : 0;
        return 0;
    case 0x9C: /* pushf */
        push_bytes(cpu, cpu->eflags | 2u, n);
        return 0;
    case 0x9D: { /* popf */
        uint32_t f = pop_bytes(cpu, n);
        uint32_t keep = cpu->eflags & (X86_IF | 0x3000u);
        cpu->eflags = (f & (X86_CF|X86_PF|X86_AF|X86_ZF|X86_SF|X86_TF|X86_DF|X86_OF|0x4000u|0x40000u|0x200000u)) | keep | 2u;
        return 0;
    }
    case 0x9E: { /* sahf */
        uint32_t ah = (cpu->r[X86_EAX] >> 8) & 0xff;
        cpu->eflags = (cpu->eflags & ~0xffu) | (ah & 0xd5) | 2u;
        return 0;
    }
    case 0x9F: /* lahf */
        cpu->r[X86_EAX] = (cpu->r[X86_EAX] & ~0xff00u) | ((cpu->eflags & 0xff) << 8);
        return 0;
    case 0xA0: case 0xA1: {
        uint32_t off = addr16 ? fetch16(cpu) : fetch32(cpu);
        int bytes = op == 0xA0 ? 1 : n;
        int seg = segov >= 0 ? segov : X86_DS;
        setr(cpu, X86_EAX, mem_read(off + segbase(cpu, seg), bytes), bytes);
        return 0;
    }
    case 0xA2: case 0xA3: {
        uint32_t off = addr16 ? fetch16(cpu) : fetch32(cpu);
        int bytes = op == 0xA2 ? 1 : n;
        int seg = segov >= 0 ? segov : X86_DS;
        mem_write(off + segbase(cpu, seg), getr(cpu, X86_EAX, bytes), bytes);
        return 0;
    }
    case 0xA4: string_op(cpu, 0, 1, rep, segov); return 0;
    case 0xA5: string_op(cpu, 0, n, rep, segov); return 0;
    case 0xA6: string_op(cpu, 1, 1, rep, segov); return 0;
    case 0xA7: string_op(cpu, 1, n, rep, segov); return 0;
    case 0xA8:
        flags_logic(cpu, (cpu->r[X86_EAX] & 0xff) & fetch8(cpu), 1);
        return 0;
    case 0xA9:
        imm = n == 2 ? fetch16(cpu) : fetch32(cpu);
        flags_logic(cpu, getr(cpu, X86_EAX, n) & imm, n);
        return 0;
    case 0xAA: string_op(cpu, 2, 1, rep, segov); return 0;
    case 0xAB: string_op(cpu, 2, n, rep, segov); return 0;
    case 0xAC: string_op(cpu, 3, 1, rep, segov); return 0;
    case 0xAD: string_op(cpu, 3, n, rep, segov); return 0;
    case 0xAE: string_op(cpu, 4, 1, rep, segov); return 0;
    case 0xAF: string_op(cpu, 4, n, rep, segov); return 0;
    case 0xB0: case 0xB1: case 0xB2: case 0xB3:
    case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        set8(cpu, (int)op & 7, fetch8(cpu));
        return 0;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB:
    case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        setr(cpu, (int)op & 7, n == 2 ? fetch16(cpu) : fetch32(cpu), n);
        return 0;
    case 0xC0: case 0xC1:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        imm = fetch8(cpu);
        do_shift(cpu, &ea, (int)reg, op == 0xC0 ? 1 : n, imm);
        return 0;
    case 0xC2:
        imm = fetch16(cpu);
        cpu->eip = pop_bytes(cpu, n);
        cpu->r[X86_ESP] += imm;
        return 0;
    case 0xC3:
        cpu->eip = pop_bytes(cpu, n);
        return 0;
    case 0xC6:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (reg != 0) { log_unimpl(cpu, start, "c6"); return -1; }
        write_ea(cpu, &ea, fetch8(cpu), 1);
        return 0;
    case 0xC7:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (reg != 0) { log_unimpl(cpu, start, "c7"); return -1; }
        write_ea(cpu, &ea, n == 2 ? fetch16(cpu) : fetch32(cpu), n);
        return 0;
    case 0xC8: /* enter */
        imm = fetch16(cpu);
        v = fetch8(cpu);
        push_bytes(cpu, cpu->r[X86_EBP], n);
        cpu->r[X86_EBP] = cpu->r[X86_ESP];
        cpu->r[X86_ESP] -= imm;
        if (v) { log_unimpl(cpu, start, "enter"); return -1; }
        return 0;
    case 0xC9: /* leave */
        cpu->r[X86_ESP] = cpu->r[X86_EBP];
        setr(cpu, X86_EBP, pop_bytes(cpu, n), n);
        return 0;
    case 0xCA: /* retf imm */
        imm = fetch16(cpu);
        cpu->eip = pop_bytes(cpu, n);
        cpu->seg[X86_CS] = pop_bytes(cpu, n);
        cpu->r[X86_ESP] += imm;
        return 0;
    case 0xCB:
        cpu->eip = pop_bytes(cpu, n);
        cpu->seg[X86_CS] = pop_bytes(cpu, n);
        return 0;
    case 0xCC:
        log_unimpl(cpu, start, "int3");
        cpu->stop = X86_RUN_FAULT;
        return -1;
    case 0xCD:
        imm = fetch8(cpu);
        if (imm == 0x2e && (start == cpu->bop || start == cpu->unx)) {
            cpu->eip = start;
            if (!cpu->service) { cpu->stop = X86_RUN_STOP; return -1; }
            return cpu->service(cpu, start == cpu->unx);
        }
        log_unimpl(cpu, start, "int");
        cpu->stop = X86_RUN_FAULT;
        return -1;
    case 0xCF: /* iret */
        cpu->eip = pop_bytes(cpu, n);
        cpu->seg[X86_CS] = pop_bytes(cpu, n);
        {
            uint32_t f = pop_bytes(cpu, n);
            uint32_t keep = cpu->eflags & (X86_IF | 0x3000u);
            cpu->eflags = (f & (X86_CF|X86_PF|X86_AF|X86_ZF|X86_SF|X86_TF|X86_DF|X86_OF|0x4000u|0x40000u|0x200000u)) | keep | 2u;
        }
        return 0;
    case 0xD0: case 0xD1:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        do_shift(cpu, &ea, (int)reg, op == 0xD0 ? 1 : n, 1);
        return 0;
    case 0xD2: case 0xD3:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        do_shift(cpu, &ea, (int)reg, op == 0xD2 ? 1 : n, cpu->r[X86_ECX]);
        return 0;
    case 0xD4: case 0xD5: /* aam/aad */
        fetch8(cpu);
        return 0;
    case 0xE0: case 0xE1: case 0xE2: case 0xE3: {
        int8_t rel = (int8_t)fetch8(cpu);
        uint32_t cx = addr16 ? (cpu->r[X86_ECX] & 0xffff) : cpu->r[X86_ECX];
        int take = 0;
        if (op != 0xE3) {
            cx -= 1;
            if (addr16) cpu->r[X86_ECX] = (cpu->r[X86_ECX] & ~0xffffu) | (cx & 0xffff);
            else cpu->r[X86_ECX] = cx;
        }
        if (op == 0xE2) take = cx != 0;
        else if (op == 0xE1) take = cx != 0 && (cpu->eflags & X86_ZF);
        else if (op == 0xE0) take = cx != 0 && !(cpu->eflags & X86_ZF);
        else take = cx == 0;
        if (take) cpu->eip += (uint32_t)(int32_t)rel;
        return 0;
    }
    case 0xE8: {
        int32_t rel = (int32_t)fetch32(cpu);
        push_bytes(cpu, cpu->eip, n);
        cpu->eip += (uint32_t)rel;
        return 0;
    }
    case 0xE9: {
        int32_t rel = (int32_t)fetch32(cpu);
        cpu->eip += (uint32_t)rel;
        return 0;
    }
    case 0xEB: {
        int8_t rel = (int8_t)fetch8(cpu);
        cpu->eip += (uint32_t)(int32_t)rel;
        return 0;
    }
    case 0xF6: case 0xF7: {
        int bytes = op == 0xF6 ? 1 : n;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (reg == 0 || reg == 1) {
            imm = (op == 0xF6) ? fetch8(cpu) : (n == 2 && op == 0xF7 ? fetch16(cpu) : fetch32(cpu));
            if (op == 0xF7 && n == 4) { /* already fetched */ }
            flags_logic(cpu, read_ea(cpu, &ea, bytes) & imm, bytes);
            return 0;
        }
        if (reg == 2) { write_ea(cpu, &ea, ~read_ea(cpu, &ea, bytes), bytes); return 0; }
        if (reg == 3) {
            uint32_t a = read_ea(cpu, &ea, bytes);
            uint32_t r = (0 - a) & mask_of(bytes);
            flags_sub(cpu, 0, a, r, bytes);
            if (a) cpu->eflags |= X86_CF; else cpu->eflags &= ~X86_CF;
            write_ea(cpu, &ea, r, bytes);
            return 0;
        }
        return do_muldiv(cpu, &ea, (int)reg, bytes, start);
    }
    case 0xE4: case 0xE5: case 0xEC: case 0xED:
    case 0xE6: case 0xE7: case 0xEE: case 0xEF:
        log_unimpl(cpu, start, "io");
        return -1;
    case 0xF1:
        log_unimpl(cpu, start, "int1");
        return -1;
    case 0xF4:
        cpu->stop = X86_RUN_FAULT;
        cpu->eip = start;
        return -1;
    case 0xF5:
        cpu->eflags ^= X86_CF;
        return 0;
    case 0xF8: cpu->eflags &= ~X86_CF; return 0;
    case 0xF9: cpu->eflags |= X86_CF; return 0;
    case 0xFA: return 0; /* cli: no-op in this user-mode model */
    case 0xFB: return 0; /* sti */
    case 0xFC: cpu->eflags &= ~X86_DF; return 0;
    case 0xFD: cpu->eflags |= X86_DF; return 0;
    case 0xFE:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (reg > 1) { log_unimpl(cpu, start, "fe"); return -1; }
        {
            uint32_t t = read_ea(cpu, &ea, 1);
            do_incdec(cpu, &t, reg == 0, 1, 0, NULL);
            write_ea(cpu, &ea, t, 1);
        }
        return 0;
    case 0xFF:
        reg = decode_modrm(cpu, addr16, segov, &ea);
        if (reg == 0 || reg == 1) {
            uint32_t t = read_ea(cpu, &ea, n);
            do_incdec(cpu, &t, reg == 0, n, 0, NULL);
            write_ea(cpu, &ea, t, n);
            return 0;
        }
        if (reg == 2) { /* call near */
            uint32_t dest = read_ea(cpu, &ea, n);
            push_bytes(cpu, cpu->eip, n);
            cpu->eip = dest;
            return 0;
        }
        if (reg == 3) { /* call far */
            uint32_t dest = mem_read(ea.addr, n);
            uint32_t cs = mem_read(ea.addr + (uint32_t)n, n);
            push_bytes(cpu, cpu->seg[X86_CS], n);
            push_bytes(cpu, cpu->eip, n);
            cpu->eip = dest;
            cpu->seg[X86_CS] = cs;
            return 0;
        }
        if (reg == 4) { cpu->eip = read_ea(cpu, &ea, n); return 0; }
        if (reg == 5) {
            cpu->eip = mem_read(ea.addr, n);
            cpu->seg[X86_CS] = mem_read(ea.addr + (uint32_t)n, n);
            return 0;
        }
        if (reg == 6) { push_bytes(cpu, read_ea(cpu, &ea, n), n); return 0; }
        log_unimpl(cpu, start, "ff");
        return -1;
    case 0x69: case 0x6B: { /* imul r, r/m, imm */
        int64_t r;
        reg = decode_modrm(cpu, addr16, segov, &ea);
        imm = (op == 0x6B) ? (uint32_t)(int32_t)(int8_t)fetch8(cpu) : (n == 2 ? fetch16(cpu) : fetch32(cpu));
        if (n == 2) r = (int64_t)(int16_t)read_ea(cpu, &ea, 2) * (int64_t)(int16_t)imm;
        else r = (int64_t)(int32_t)read_ea(cpu, &ea, 4) * (int64_t)(int32_t)imm;
        setr(cpu, reg, (uint32_t)r, n);
        mul_flags(cpu, n == 2 ? (r != (int16_t)r) : (r != (int32_t)r));
        return 0;
    }
    case 0x9A: { /* call far direct */
        uint32_t dest = n == 2 ? fetch16(cpu) : fetch32(cpu);
        uint32_t cs = fetch16(cpu);
        push_bytes(cpu, cpu->seg[X86_CS], n);
        push_bytes(cpu, cpu->eip, n);
        cpu->eip = dest;
        cpu->seg[X86_CS] = cs;
        return 0;
    }
    case 0xEA: {
        uint32_t dest = n == 2 ? fetch16(cpu) : fetch32(cpu);
        uint32_t cs = fetch16(cpu);
        cpu->eip = dest;
        cpu->seg[X86_CS] = cs;
        return 0;
    }
    case 0x62: /* bound */
    case 0x63: /* arpl */
        log_unimpl(cpu, start, "bound");
        return -1;
    default:
        break;
    }
    (void)pref66;
    (void)lock;
    log_unimpl(cpu, start, "op");
    return -1;
}

int x86_run(struct x86cpu *cpu)
{
    cpu->stop = X86_RUN_OK;
    while (cpu->stop == X86_RUN_OK) {
        if (cpu->trace) {
            char buf[48];
            char *p = buf;
            const char *s = "t ";
            int i;
            while (*s) *p++ = *s++;
            for (i = 7; i >= 0; i--) *p++ = "0123456789abcdef"[(cpu->eip >> (i * 4)) & 0xf];
            *p++ = ' ';
            hex_byte(p, *hp(cpu->eip));
            p += 2;
            *p++ = '\n';
            *p = 0;
            emit(cpu, buf);
            if (cpu->trace > 0) cpu->trace--;
        }
        cpu->icount++;
        if (step(cpu) < 0 && cpu->stop == X86_RUN_OK)
            cpu->stop = X86_RUN_UNIMPL;
    }
    return cpu->stop;
}
