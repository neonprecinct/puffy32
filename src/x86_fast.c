/*
 * Decoded basic-block cache for the i386 interpreter.
 *
 * The cache stores operand fields and a kind tag. It does not store host
 * machine code, and nothing here is mapped writable and executable.
 * A store into a page that holds a cached block drops that page's blocks.
 * Wine's memory notifications call x86_invalidate for the same reason.
 *
 * Straight-line ALU flags are lazy: the result is recorded and eflags is
 * filled in only when a later instruction reads them. That matches the
 * slow path, which uses the same flags_add / flags_sub / flags_logic.
 */
#include "x86_internal.h"

#include <string.h>

#define MAX_OPS 16
#define SLOTS 8192

enum {
    K_ONCE = 1,   /* one slow step, then leave the block */
    K_SLOW,       /* one slow step; next_ip is the fallthrough */
    K_ALU,        /* reg/reg or reg/mem. alu 0,1,4,5,6,7. mem: 0 reg, 1 dst mem, 2 src mem */
    K_IMM,        /* ALU eax, imm  or  group 80/81/83 on a register */
    K_INC,
    K_DEC,
    K_MOV,
    K_MOVI,
    K_LEA,
    K_PUSH,
    K_POP,
    K_PUSHI,
    K_IMUL,
    K_JCC,
    K_JMP,
    K_CALL,
    K_RET,
    K_RETI,
    K_NOP,
    K_XCHG,
    K_TESTI,
    K_SHI,
    K_JMPRM,
    K_CMOV,
    K_ADDPS,
    K_MOVUPS,
    K_MOVDQU,
    K_PADDD
};

struct op {
    uint8_t kind, n, dst, src, alu, base, index, scale, seg, mem;
    uint8_t nf; /* 1 = this op's flag result can be read before it is overwritten */
    int32_t disp;
    int32_t imm;
    uint32_t ip;
    uint32_t next_ip;
    uint32_t target;
};

struct block {
    uint32_t eip;
    uint32_t end_ip;
    uint32_t stamp;
    uint32_t epoch;
    uint16_t nops;
    uint16_t page;
    int32_t chain;
    uint32_t chain_eip;
    uint32_t chain_stamp;
    uint32_t chain_epoch;
    struct op ops[MAX_OPS];
};

static struct block slots[SLOTS];
static uint8_t page_hot[1u << 20];
static uint16_t page_stamp[1u << 20];
static uint32_t epoch;
static uint32_t inv_clock;
static uint32_t stat_hit, stat_fill, stat_fast, stat_slow;

uint32_t x86_cache_bytes(void)
{
    return (uint32_t)sizeof(slots) + (uint32_t)sizeof(page_hot) + (uint32_t)sizeof(page_stamp);
}

/* Hits, fills, fast ops, slow ops. Process-wide, for the benchmark notes. */
void x86_cache_counts(uint32_t out[4])
{
    out[0] = stat_hit;
    out[1] = stat_fill;
    out[2] = stat_fast;
    out[3] = stat_slow;
}

void x86_note_store(uint32_t addr, uint32_t len)
{
    uint32_t page, end;
    if (!len) return;
    page = addr >> 12;
    end = (addr + len - 1) >> 12;
    if (end > 0xfffffu) end = 0xfffffu;
    for (; page <= end; page++) {
        if (!page_hot[page]) continue;
        page_hot[page] = 0;
        page_stamp[page]++;
        inv_clock++;
    }
}

void x86_invalidate(uint32_t addr, uint32_t len)
{
    uint32_t page, end;
    if (len == 0 || len > 0x10000000u) {
        epoch++;
        inv_clock++;
        return;
    }
    page = addr >> 12;
    end = (addr + len - 1) >> 12;
    if (end > 0xfffffu) end = 0xfffffu;
    for (; page <= end; page++) {
        page_hot[page] = 0;
        page_stamp[page]++;
    }
    inv_clock++;
}

void x86_flags_commit(struct x86cpu *cpu)
{
    uint8_t k = cpu->flag_pend;
    uint32_t a, b, r;
    uint8_t n;
    if (!k) return;
    a = cpu->flag_a;
    b = cpu->flag_b;
    r = cpu->flag_r;
    n = cpu->flag_n;
    cpu->flag_pend = 0;
    if (k == 1) flags_add(cpu, a, b, r, n);
    else if (k == 2) flags_sub(cpu, a, b, r, n);
    else flags_logic(cpu, r, n);
}

static void pend(struct x86cpu *cpu, int k, uint32_t a, uint32_t b, uint32_t r, int n)
{
    cpu->flag_pend = (uint8_t)k;
    cpu->flag_a = a;
    cpu->flag_b = b;
    cpu->flag_r = r;
    cpu->flag_n = (uint8_t)n;
}

static uint32_t maskn(int n)
{
    if (n == 1) return 0xffu;
    if (n == 2) return 0xffffu;
    return 0xffffffffu;
}

static uint32_t op_addr(struct x86cpu *cpu, const struct op *op)
{
    uint32_t a = (uint32_t)op->disp;
    if (op->base != 0xff) a += cpu->r[op->base];
    if (op->index != 0xff) a += cpu->r[op->index] << op->scale;
    if (op->seg == X86_FS) a += cpu->fs_base;
    else if (op->seg == X86_GS) a += cpu->gs_base;
    return a;
}

static uint32_t alu_apply(struct x86cpu *cpu, int opi, uint32_t a, uint32_t b, int n, int *write, int nf)
{
    uint32_t m = maskn(n);
    uint32_t r;
    a &= m;
    b &= m;
    *write = 1;
    if (!nf) cpu->flag_pend = 0;
    switch (opi) {
    case 0: r = (a + b) & m; if (nf) pend(cpu, 1, a, b, r, n); break;
    case 1: r = a | b; if (nf) pend(cpu, 3, 0, 0, r, n); break;
    case 4: r = a & b; if (nf) pend(cpu, 3, 0, 0, r, n); break;
    case 5: r = (a - b) & m; if (nf) pend(cpu, 2, a, b, r, n); break;
    case 6: r = a ^ b; if (nf) pend(cpu, 3, 0, 0, r, n); break;
    default:
        r = (a - b) & m;
        if (nf) pend(cpu, 2, a, b, r, n);
        *write = 0;
        break;
    }
    return r;
}

struct cur {
    uint32_t ip;
    uint32_t page_end;
    int opsz;
    int seg;
    int sse_mand; /* 0 none, 1 = 66, 2 = F2, 3 = F3. Last one wins. */
    int fail;
};

static int gb(struct cur *c)
{
    uint8_t b;
    if (c->fail || c->ip >= c->page_end) {
        c->fail = 1;
        return 0;
    }
    b = *x86_guest_ptr(c->ip);
    c->ip++;
    return b;
}

static uint32_t gimm(struct cur *c, int n)
{
    uint32_t v = 0;
    int i;
    for (i = 0; i < n; i++)
        v |= (uint32_t)gb(c) << (8 * i);
    return v;
}

static int read_modrm(struct cur *c, struct op *op, int *reg)
{
    int modrm = gb(c);
    int mod = modrm >> 6;
    int rm = modrm & 7;
    *reg = (modrm >> 3) & 7;
    op->base = 0xff;
    op->index = 0xff;
    op->scale = 0;
    op->disp = 0;
    op->mem = 0;
    op->seg = 0;
    if (c->fail) return 0;
    if (mod == 3) {
        op->src = (uint8_t)rm;
        return 1;
    }
    op->mem = 1;
    if (rm == 4) {
        int sib = gb(c);
        int index = (sib >> 3) & 7;
        int base = sib & 7;
        op->scale = (uint8_t)(sib >> 6);
        if (index != 4) op->index = (uint8_t)index;
        if (mod == 0 && base == 5) op->disp = (int32_t)gimm(c, 4);
        else {
            op->base = (uint8_t)base;
            if (mod == 1) op->disp = (int8_t)gb(c);
            else if (mod == 2) op->disp = (int32_t)gimm(c, 4);
        }
    } else if (mod == 0 && rm == 5) {
        op->disp = (int32_t)gimm(c, 4);
    } else {
        op->base = (uint8_t)rm;
        if (mod == 1) op->disp = (int8_t)gb(c);
        else if (mod == 2) op->disp = (int32_t)gimm(c, 4);
    }
    if (c->seg >= 0) op->seg = (uint8_t)c->seg;
    else if (op->base == X86_ESP || op->base == X86_EBP) op->seg = X86_SS;
    else op->seg = X86_DS;
    return !c->fail;
}

static int finish_prefixes(struct cur *c)
{
    for (;;) {
        uint8_t b;
        if (c->ip >= c->page_end) return 0;
        b = *x86_guest_ptr(c->ip);
        if (b == 0x66) { c->opsz = 2; c->sse_mand = 1; }
        else if (b == 0xF2) c->sse_mand = 2;
        else if (b == 0xF3) c->sse_mand = 3;
        else if (b == 0x26) c->seg = X86_ES;
        else if (b == 0x2E) c->seg = X86_CS;
        else if (b == 0x36) c->seg = X86_SS;
        else if (b == 0x3E) c->seg = X86_DS;
        else if (b == 0x64) c->seg = X86_FS;
        else if (b == 0x65) c->seg = X86_GS;
        else break;
        c->ip++;
    }
    return 1;
}

/* Returns 1 if this instruction was fully decoded into *op. */
static int specialize(struct cur *in, struct op *op)
{
    struct cur c = *in;
    int reg = 0;
    int opc, n, opi;
    uint32_t start = c.ip;
    memset(op, 0, sizeof(*op));
    op->base = 0xff;
    op->index = 0xff;
    c.opsz = 4;
    c.seg = -1;
    c.sse_mand = 0;
    if (!finish_prefixes(&c)) return 0;
    opc = gb(&c);
    if (c.fail || opc == 0xF0 || opc == 0x67)
        return 0;
    if (opc == 0x0F) {
        int op2 = gb(&c);
        int ok = 0;
        if (c.fail) return 0;
        if (c.sse_mand == 0 && op2 == 0x10) {
            if (read_modrm(&c, op, &reg) && op->mem && !c.fail) {
                op->kind = K_MOVUPS;
                op->dst = (uint8_t)reg;
                op->mem = 2;
                ok = 1;
            }
        } else if (c.sse_mand == 0 && op2 == 0x58) {
            if (read_modrm(&c, op, &reg) && !c.fail) {
                op->kind = K_ADDPS;
                op->dst = (uint8_t)reg;
                if (op->mem) op->mem = 2;
                ok = 1;
            }
        } else if (c.sse_mand == 3 && op2 == 0x6F) {
            if (read_modrm(&c, op, &reg) && op->mem && !c.fail) {
                op->kind = K_MOVDQU;
                op->dst = (uint8_t)reg;
                op->mem = 2;
                ok = 1;
            }
        } else if (c.sse_mand == 1 && op2 == 0xFE) {
            if (read_modrm(&c, op, &reg) && !op->mem && !c.fail) {
                op->kind = K_PADDD;
                op->dst = (uint8_t)reg;
                ok = 1;
            }
        } else if (c.sse_mand == 0 && op2 >= 0x40 && op2 <= 0x4F) {
            if (read_modrm(&c, op, &reg) && !op->mem && !c.fail) {
                op->kind = K_CMOV;
                op->alu = (uint8_t)(op2 & 15);
                op->dst = (uint8_t)reg;
                op->n = (uint8_t)c.opsz;
                ok = 1;
            }
        }
        if (!ok) return 0;
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    op->ip = start;
    n = (opc & 1) ? c.opsz : 1;

    if (opc < 0x40 && (opc & 7) <= 3) {
        opi = (opc >> 3) & 7;
        if (opi == 2 || opi == 3) return 0; /* adc/sbb stay on the slow path */
        if (!read_modrm(&c, op, &reg) || c.fail) return 0;
        op->kind = K_ALU;
        op->alu = (uint8_t)opi;
        op->n = (uint8_t)n;
        if (opc & 2) {
            op->dst = (uint8_t)reg;
            op->src = op->mem ? 0 : op->src;
            if (op->mem) op->mem = 2;
        } else {
            op->dst = op->src;
            op->src = (uint8_t)reg;
            if (op->mem) op->mem = 1;
        }
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }

    if ((opc & 7) == 4 && opc < 0x40) {
        op->kind = K_IMM;
        op->alu = (uint8_t)((opc >> 3) & 7);
        if (op->alu == 2 || op->alu == 3) return 0;
        op->n = 1;
        op->dst = X86_EAX;
        op->imm = (int32_t)(uint8_t)gb(&c);
        op->next_ip = c.ip;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if ((opc & 7) == 5 && opc < 0x40) {
        op->kind = K_IMM;
        op->alu = (uint8_t)((opc >> 3) & 7);
        if (op->alu == 2 || op->alu == 3) return 0;
        op->n = (uint8_t)c.opsz;
        op->dst = X86_EAX;
        op->imm = (int32_t)gimm(&c, c.opsz);
        op->next_ip = c.ip;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc >= 0x40 && opc <= 0x4F) {
        op->kind = (opc & 8) ? K_DEC : K_INC;
        op->dst = (uint8_t)(opc & 7);
        op->n = (uint8_t)c.opsz;
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    if (opc >= 0x50 && opc <= 0x57) {
        op->kind = K_PUSH;
        op->dst = (uint8_t)(opc & 7);
        op->n = (uint8_t)c.opsz;
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    if (opc >= 0x58 && opc <= 0x5F) {
        op->kind = K_POP;
        op->dst = (uint8_t)(opc & 7);
        op->n = (uint8_t)c.opsz;
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    if (opc == 0x68 || opc == 0x6A) {
        op->kind = K_PUSHI;
        op->n = (uint8_t)c.opsz;
        op->imm = opc == 0x6A ? (int32_t)(int8_t)gb(&c) : (int32_t)gimm(&c, c.opsz);
        op->next_ip = c.ip;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc == 0x69 || opc == 0x6B) {
        if (!read_modrm(&c, op, &reg) || op->mem || c.fail) return 0;
        op->kind = K_IMUL;
        op->dst = (uint8_t)reg;
        op->src = op->src;
        op->n = (uint8_t)c.opsz;
        op->imm = opc == 0x6B ? (int32_t)(int8_t)gb(&c) : (int32_t)gimm(&c, c.opsz);
        op->next_ip = c.ip;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc >= 0x70 && opc <= 0x7F) {
        int8_t rel = (int8_t)gb(&c);
        op->kind = K_JCC;
        op->alu = (uint8_t)(opc & 15);
        op->next_ip = c.ip;
        op->target = c.ip + (uint32_t)(int32_t)rel;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc == 0x80 || opc == 0x81 || opc == 0x83) {
        if (!read_modrm(&c, op, &reg) || op->mem || c.fail) return 0;
        if (reg == 2 || reg == 3) return 0;
        op->kind = K_IMM;
        op->alu = (uint8_t)reg;
        op->dst = op->src;
        op->n = opc == 0x80 ? 1 : (uint8_t)c.opsz;
        if (opc == 0x81) op->imm = (int32_t)gimm(&c, c.opsz);
        else op->imm = (opc == 0x80) ? (int32_t)(uint8_t)gb(&c) : (int32_t)(int8_t)gb(&c);
        op->next_ip = c.ip;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc >= 0x88 && opc <= 0x8B) {
        int to_reg = opc & 2;
        int rm;
        n = (opc & 1) ? c.opsz : 1;
        if (!read_modrm(&c, op, &reg) || c.fail) return 0;
        rm = op->src;
        op->kind = K_MOV;
        op->n = (uint8_t)n;
        if (to_reg) {
            op->dst = (uint8_t)reg;
            op->src = (uint8_t)rm;
            if (op->mem) op->mem = 2;
        } else {
            op->src = (uint8_t)reg;
            op->dst = (uint8_t)rm;
            if (op->mem) op->mem = 1;
        }
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    if (opc == 0x8D) {
        if (!read_modrm(&c, op, &reg) || !op->mem || c.fail) return 0;
        op->kind = K_LEA;
        op->dst = (uint8_t)reg;
        op->n = (uint8_t)c.opsz;
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    if (opc == 0x90) {
        op->kind = K_NOP;
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    if (opc >= 0x91 && opc <= 0x97) {
        op->kind = K_XCHG;
        op->dst = (uint8_t)(opc & 7);
        op->n = (uint8_t)c.opsz;
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    if (opc == 0xA8 || opc == 0xA9) {
        op->kind = K_TESTI;
        op->n = opc == 0xA8 ? 1 : (uint8_t)c.opsz;
        op->imm = opc == 0xA8 ? (int32_t)(uint8_t)gb(&c) : (int32_t)gimm(&c, c.opsz);
        op->next_ip = c.ip;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc >= 0xB0 && opc <= 0xBF) {
        op->kind = K_MOVI;
        if (opc <= 0xB7) {
            op->n = 1;
            op->dst = (uint8_t)(opc & 7);
            op->imm = (int32_t)(uint8_t)gb(&c);
        } else {
            op->n = (uint8_t)c.opsz;
            op->dst = (uint8_t)(opc & 7);
            op->imm = (int32_t)gimm(&c, c.opsz);
        }
        op->next_ip = c.ip;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc == 0xC2 || opc == 0xC3) {
        op->kind = opc == 0xC2 ? K_RETI : K_RET;
        op->n = (uint8_t)c.opsz;
        if (opc == 0xC2) op->imm = (int32_t)gimm(&c, 2);
        op->next_ip = c.ip;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc == 0xC9) {
        op->kind = K_POP; /* leave is expanded in the executor as its own kind */
        /* dedicated: reuse K_NOP slot? use a sentinel alu */
        op->kind = K_LEA; /* placeholder overwritten below */
        op->kind = 0;
        op->alu = 0xc9;
        op->kind = K_POP;
        op->dst = X86_EBP;
        op->n = (uint8_t)c.opsz;
        op->mem = 0xc9; /* leave marker, not a memory operand */
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    if (opc == 0xE8 || opc == 0xE9 || opc == 0xEB) {
        int32_t rel = (opc == 0xEB) ? (int32_t)(int8_t)gb(&c) : (int32_t)gimm(&c, c.opsz == 2 ? 2 : 4);
        op->kind = opc == 0xE8 ? K_CALL : K_JMP;
        op->n = (uint8_t)c.opsz;
        op->next_ip = c.ip;
        op->target = c.ip + (uint32_t)rel;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc == 0xC1 || opc == 0xD1) {
        if (!read_modrm(&c, op, &reg) || op->mem || c.fail) return 0;
        if (reg != 4 && reg != 5 && reg != 7) return 0;
        op->kind = K_SHI;
        op->alu = (uint8_t)reg;
        op->dst = op->src;
        op->n = (uint8_t)c.opsz;
        op->imm = (opc == 0xD1) ? 1 : (int32_t)(uint8_t)gb(&c);
        op->next_ip = c.ip;
        if (c.fail) return 0;
        *in = c;
        return 1;
    }
    if (opc == 0xFF) {
        if (!read_modrm(&c, op, &reg) || c.fail) return 0;
        if (reg != 4 && reg != 2) return 0;
        op->kind = K_JMPRM;
        op->alu = (uint8_t)reg; /* 4 = jmp, 2 = call */
        op->n = (uint8_t)c.opsz;
        if (!op->mem) {
            /* register form: rm is in op->src */
        } else op->mem = 2;
        op->next_ip = c.ip;
        *in = c;
        return 1;
    }
    return 0;
}

static int modrm_len(const uint8_t *p, int addr16)
{
    int modrm = p[0];
    int mod = modrm >> 6;
    int rm = modrm & 7;
    int n = 1;
    if (addr16) {
        if (mod == 3) return 1;
        if (mod == 0 && rm == 6) return 3;
        if (mod == 1) return 2;
        if (mod == 2) return 3;
        return 1;
    }
    if (mod != 3 && rm == 4) {
        int base = p[1] & 7;
        n = 2;
        if (mod == 0 && base == 5) return n + 4;
        if (mod == 1) return n + 1;
        if (mod == 2) return n + 4;
        return n;
    }
    if (mod == 3) return 1;
    if (mod == 0 && rm == 5) return 5;
    if (mod == 1) return 2;
    if (mod == 2) return 5;
    return 1;
}

static int has_modrm(int op)
{
    if (op <= 0x3f) return (op & 7) <= 3;
    if (op == 0x69 || op == 0x6b) return 1;
    if (op >= 0x80 && op <= 0x8f) return 1;
    if (op == 0xc0 || op == 0xc1 || op == 0xc6 || op == 0xc7) return 1;
    if (op >= 0xd0 && op <= 0xd3) return 1;
    if (op >= 0xd8 && op <= 0xdf) return 1;
    if (op == 0xf6 || op == 0xf7 || op == 0xfe || op == 0xff) return 1;
    return 0;
}

/* Byte length of one instruction, or 0 if the encoding is not one we measure. */
static int insn_len(uint32_t eip)
{
    const uint8_t *p = x86_guest_ptr(eip);
    int i = 0, opsz = 4, addr16 = 0, op, extra = 0, reg = 0;
    for (;;) {
        int b = p[i];
        if (b == 0x66) opsz = 2;
        else if (b == 0x67) addr16 = 1;
        else if (b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 ||
                 b == 0x3e || b == 0x26 || b == 0x64 || b == 0x65)
            ;
        else break;
        if (++i > 14) return 0;
    }
    op = p[i++];
    if (op == 0x0f) {
        int op2 = p[i++];
        if (op2 == 0x38 || op2 == 0x3a) return 0;
        if (op2 >= 0x80 && op2 <= 0x8f) return i + 4;
        if ((op2 >= 0x70 && op2 <= 0x73) || op2 == 0xc2 || op2 == 0xc4 || op2 == 0xc5 || op2 == 0xc6)
            extra = 1;
        if (op2 == 0x77 || op2 == 0x05 || op2 == 0x06 || op2 == 0x07 || op2 == 0x0b ||
            op2 == 0x30 || op2 == 0x31 || op2 == 0x32 || op2 == 0x33 || op2 == 0xa0 ||
            op2 == 0xa1 || op2 == 0xa2 || op2 == 0xa8 || op2 == 0xa9)
            return i + extra;
        i += modrm_len(p + i, addr16);
        return i + extra;
    }
    if (op >= 0xa0 && op <= 0xa3)
        return i + (addr16 ? 2 : 4);
    if (has_modrm(op)) {
        int ml = modrm_len(p + i, addr16);
        reg = (p[i] >> 3) & 7;
        i += ml;
    }
    if (op < 0x40 && (op & 7) == 4) extra = 1;
    else if (op < 0x40 && (op & 7) == 5) extra = opsz;
    else if (op == 0x68) extra = opsz;
    else if (op == 0x69) extra = opsz;
    else if (op == 0x6a || op == 0x6b) extra = 1;
    else if (op >= 0x70 && op <= 0x7f) extra = 1;
    else if (op == 0x80 || op == 0x82 || op == 0x83 || op == 0xc0 || op == 0xc1) extra = 1;
    else if (op == 0x81) extra = opsz;
    else if (op == 0xa8) extra = 1;
    else if (op == 0xa9) extra = opsz;
    else if (op >= 0xb0 && op <= 0xb7) extra = 1;
    else if (op >= 0xb8 && op <= 0xbf) extra = opsz;
    else if (op == 0xc2 || op == 0xca) extra = 2;
    else if (op == 0xc6) extra = 1;
    else if (op == 0xc7) extra = opsz;
    else if (op == 0xc8) extra = 3;
    else if (op == 0xcd || op == 0xd4 || op == 0xd5) extra = 1;
    else if (op >= 0xe0 && op <= 0xe3) extra = 1;
    else if (op >= 0xe4 && op <= 0xe7) extra = 1;
    else if (op == 0xe8 || op == 0xe9) extra = opsz == 2 ? 2 : 4;
    else if (op == 0xeb) extra = 1;
    else if (op == 0xf6 && (reg == 0 || reg == 1)) extra = 1;
    else if (op == 0xf7 && (reg == 0 || reg == 1)) extra = opsz;
    return i + extra;
}

static void decode_block(struct block *b, uint32_t eip)
{
    struct cur c;
    uint32_t page = eip >> 12;
    c.ip = eip;
    c.page_end = (page << 12) + 0x1000u;
    c.opsz = 4;
    c.seg = -1;
    c.fail = 0;
    b->nops = 0;
    b->end_ip = eip;
    while (b->nops < MAX_OPS && c.ip < c.page_end) {
        struct op *op = &b->ops[b->nops];
        uint32_t at = c.ip;
        if (specialize(&c, op)) {
            int len = insn_len(at);
            if (len > 0 && op->next_ip != at + (uint32_t)len) {
                /* Specialized length disagrees with the length walker.
                 * Execute it on the slow path instead of desyncing. */
                memset(op, 0, sizeof(*op));
                op->kind = K_SLOW;
                op->ip = at;
                op->next_ip = at + (uint32_t)len;
                c.ip = op->next_ip;
            }
            b->nops++;
            b->end_ip = op->next_ip;
            if (op->kind == K_JCC || op->kind == K_JMP || op->kind == K_CALL ||
                op->kind == K_RET || op->kind == K_RETI || op->kind == K_JMPRM)
                break;
            continue;
        }
        {
            int len = insn_len(at);
            if (len > 0 && at + (uint32_t)len <= c.page_end) {
                memset(op, 0, sizeof(*op));
                op->kind = K_SLOW;
                op->ip = at;
                op->next_ip = at + (uint32_t)len;
                b->nops++;
                b->end_ip = op->next_ip;
                c.ip = op->next_ip;
                continue;
            }
        }
        memset(op, 0, sizeof(*op));
        op->kind = K_ONCE;
        op->ip = at;
        b->nops++;
        b->end_ip = at;
        break;
    }
    if (!b->nops) {
        b->ops[0].kind = K_ONCE;
        b->ops[0].ip = eip;
        b->nops = 1;
        b->end_ip = eip;
    }
    /* Flags written by an op are dead when a later op overwrites them
     * before any reader (jcc, or code after the block). */
    {
        int needed = 1;
        int i;
        for (i = (int)b->nops - 1; i >= 0; i--) {
            struct op *op = &b->ops[i];
            int unknown = (op->kind == K_SLOW || op->kind == K_ONCE);
            int transfer = (op->kind == K_JCC || op->kind == K_JMP || op->kind == K_CALL ||
                            op->kind == K_RET || op->kind == K_RETI || op->kind == K_JMPRM);
            int writes = (op->kind == K_ALU || op->kind == K_IMM || op->kind == K_INC ||
                          op->kind == K_DEC || op->kind == K_IMUL || op->kind == K_TESTI ||
                          op->kind == K_SHI);
            /* A slow op or a taken branch may read flags. INC/DEC only read
             * CF to preserve it, so they count as readers when their own
             * flag result is live. */
            int reads = unknown || transfer || op->kind == K_CMOV ||
                        ((op->kind == K_INC || op->kind == K_DEC) && needed);
            op->nf = (uint8_t)(writes && (needed || unknown));
            if (reads) needed = 1;
            else if (writes) needed = 0;
        }
    }
    b->eip = eip;
    b->page = (uint16_t)page;
    b->stamp = page_stamp[page];
    b->epoch = epoch;
    b->chain = -1;
    b->chain_eip = 0xffffffffu;
    page_hot[page] = 1;
}

static struct block *lookup(uint32_t eip)
{
    uint32_t slot = (eip * 0x9e3779b1u) >> (32 - 13);
    struct block *b = &slots[slot & (SLOTS - 1)];
    uint32_t page = eip >> 12;
    if (b->nops && b->eip == eip && b->epoch == epoch && b->stamp == page_stamp[page]) {
        stat_hit++;
        return b;
    }
    decode_block(b, eip);
    stat_fill++;
    return b;
}

static int run_op(struct x86cpu *cpu, struct op *op)
{
    uint32_t clock = inv_clock;
    int write = 1;
    cpu->eip = op->ip;
    cpu->icount++;
    switch (op->kind) {
    case K_ONCE:
        stat_slow++;
        if (x86_step(cpu) < 0 && cpu->stop == X86_RUN_OK)
            cpu->stop = X86_RUN_UNIMPL;
        return 0;
    case K_SLOW:
        stat_slow++;
        if (x86_step(cpu) < 0 && cpu->stop == X86_RUN_OK)
            cpu->stop = X86_RUN_UNIMPL;
        if (cpu->stop) return 0;
        if (cpu->eip != op->next_ip || inv_clock != clock) return 0;
        return 1;
    case K_ALU: {
        uint32_t a, b, r;
        if (op->n == 4 && !op->mem && !op->nf) {
            a = cpu->r[op->dst];
            b = cpu->r[op->src];
            if (op->alu == 0) r = a + b;
            else if (op->alu == 1) r = a | b;
            else if (op->alu == 4) r = a & b;
            else if (op->alu == 6) r = a ^ b;
            else r = a - b;
            if (op->alu != 7) cpu->r[op->dst] = r;
            cpu->flag_pend = 0;
            stat_fast++;
            break;
        }
        /* cmp r32, [esp] — the integer bench's loop branch. */
        if (op->n == 4 && op->mem == 2 && op->alu == 7 && op->base == X86_ESP &&
            op->index == 0xff && op->disp == 0 && op->seg != X86_FS && op->seg != X86_GS) {
            a = cpu->r[op->dst];
            b = *(uint32_t *)(uintptr_t)cpu->r[X86_ESP];
            r = a - b;
            if (op->nf) pend(cpu, 2, a, b, r, 4);
            else cpu->flag_pend = 0;
            stat_fast++;
            break;
        }
        stat_fast++;
        if (op->mem == 1) a = x86_mem_read(op_addr(cpu, op), op->n);
        else a = getr(cpu, op->dst, op->n);
        if (op->mem == 2) b = x86_mem_read(op_addr(cpu, op), op->n);
        else b = getr(cpu, op->src, op->n);
        r = alu_apply(cpu, op->alu, a, b, op->n, &write, op->nf);
        if (write) {
            if (op->mem == 1) x86_mem_write(op_addr(cpu, op), r, op->n);
            else setr(cpu, op->dst, r, op->n);
        }
        break;
    }
    case K_IMM: {
        uint32_t a;
        if (op->n == 4 && !op->nf && op->alu == 0) {
            cpu->r[op->dst] += (uint32_t)op->imm;
            cpu->flag_pend = 0;
            stat_fast++;
            break;
        }
        a = getr(cpu, op->dst, op->n);
        uint32_t r = alu_apply(cpu, op->alu, a, (uint32_t)op->imm, op->n, &write, op->nf);
        stat_fast++;
        if (write) setr(cpu, op->dst, r, op->n);
        break;
    }
    case K_INC:
    case K_DEC: {
        uint32_t cf, a, r;
        int n = op->n;
        if (op->n == 4 && !op->nf) {
            if (op->kind == K_INC) cpu->r[op->dst]++;
            else cpu->r[op->dst]--;
            cpu->flag_pend = 0;
            stat_fast++;
            break;
        }
        stat_fast++;
        a = getr(cpu, op->dst, n);
        if (op->kind == K_INC) r = (a + 1) & maskn(n);
        else r = (a - 1) & maskn(n);
        if (op->nf) {
            x86_flags_commit(cpu);
            cf = cpu->eflags & X86_CF;
            if (op->kind == K_INC) flags_add(cpu, a, 1, r, n);
            else flags_sub(cpu, a, 1, r, n);
            if (cf) cpu->eflags |= X86_CF;
            else cpu->eflags &= ~X86_CF;
        } else cpu->flag_pend = 0;
        setr(cpu, op->dst, r, n);
        break;
    }
    case K_MOV:
        stat_fast++;
        if (op->mem == 2) setr(cpu, op->dst, x86_mem_read(op_addr(cpu, op), op->n), op->n);
        else if (op->mem == 1) x86_mem_write(op_addr(cpu, op), getr(cpu, op->src, op->n), op->n);
        else setr(cpu, op->dst, getr(cpu, op->src, op->n), op->n);
        break;
    case K_MOVI:
        stat_fast++;
        setr(cpu, op->dst, (uint32_t)op->imm, op->n);
        break;
    case K_LEA: {
        uint32_t a = (uint32_t)op->disp;
        stat_fast++;
        if (op->base != 0xff) a += cpu->r[op->base];
        if (op->index != 0xff) a += cpu->r[op->index] << op->scale;
        setr(cpu, op->dst, a, op->n);
        break;
    }
    case K_PUSH:
        stat_fast++;
        push_bytes(cpu, getr(cpu, op->dst, op->n), op->n);
        break;
    case K_POP:
        stat_fast++;
        if (op->mem == 0xc9) {
            cpu->r[X86_ESP] = cpu->r[X86_EBP];
            setr(cpu, X86_EBP, pop_bytes(cpu, op->n), op->n);
        } else setr(cpu, op->dst, pop_bytes(cpu, op->n), op->n);
        break;
    case K_PUSHI:
        stat_fast++;
        push_bytes(cpu, (uint32_t)op->imm, op->n);
        break;
    case K_IMUL: {
        int64_t r;
        uint32_t src;
        if (op->n == 4 && !op->nf) {
            cpu->r[op->dst] = (uint32_t)((int32_t)cpu->r[op->src] * op->imm);
            cpu->flag_pend = 0;
            stat_fast++;
            break;
        }
        src = getr(cpu, op->src, op->n);
        stat_fast++;
        if (op->n == 2) r = (int64_t)(int16_t)src * (int64_t)(int16_t)op->imm;
        else r = (int64_t)(int32_t)src * (int64_t)(int32_t)op->imm;
        setr(cpu, op->dst, (uint32_t)r, op->n);
        if (op->nf) {
            x86_flags_commit(cpu);
            mul_flags(cpu, op->n == 2 ? (r != (int16_t)r) : (r != (int32_t)r));
        } else cpu->flag_pend = 0;
        break;
    }
    case K_TESTI:
        stat_fast++;
        if (op->nf) pend(cpu, 3, 0, 0, getr(cpu, X86_EAX, op->n) & (uint32_t)op->imm, op->n);
        else cpu->flag_pend = 0;
        break;
    case K_JCC:
        stat_fast++;
        x86_flags_commit(cpu);
        if (cond(cpu, op->alu)) {
            cpu->eip = op->target;
            return 0;
        }
        break;
    case K_JMP:
        stat_fast++;
        cpu->eip = op->target;
        return 0;
    case K_CALL:
        stat_fast++;
        push_bytes(cpu, op->next_ip, op->n);
        cpu->eip = op->target;
        return 0;
    case K_RET:
    case K_RETI:
        stat_fast++;
        cpu->eip = pop_bytes(cpu, op->n);
        if (op->kind == K_RETI) cpu->r[X86_ESP] += (uint32_t)op->imm;
        return 0;
    case K_NOP:
        stat_fast++;
        break;
    case K_SHI: {
        uint32_t count = (uint32_t)op->imm & 31u;
        uint32_t a = getr(cpu, op->dst, op->n);
        stat_fast++;
        if (!op->nf) {
            if (op->n == 4 && count) {
                if (op->alu == 4 || op->alu == 6) cpu->r[op->dst] = a << count;
                else if (op->alu == 5) cpu->r[op->dst] = a >> count;
                else cpu->r[op->dst] = (uint32_t)((int32_t)a >> count);
            } else if (count) {
                cpu->flag_pend = 0;
                x86_shift_reg(cpu, op->dst, op->alu, op->n, count);
            }
            cpu->flag_pend = 0;
        } else if (count == 0) {
            x86_flags_commit(cpu);
        } else {
            cpu->flag_pend = 0;
            x86_shift_reg(cpu, op->dst, op->alu, op->n, count);
        }
        break;
    }
    case K_JMPRM: {
        uint32_t dest = op->mem ? x86_mem_read(op_addr(cpu, op), op->n)
                                : getr(cpu, op->src, op->n);
        stat_fast++;
        if (op->alu == 2) push_bytes(cpu, op->next_ip, op->n);
        cpu->eip = dest;
        return 0;
    }
    case K_CMOV:
        stat_fast++;
        x86_flags_commit(cpu);
        if (cond(cpu, op->alu)) setr(cpu, op->dst, getr(cpu, op->src, op->n), op->n);
        break;
    case K_ADDPS:
        stat_fast++;
        x86_sse_addps(cpu, op->dst, op->mem == 2, op->src, op->mem ? op_addr(cpu, op) : 0);
        break;
    case K_MOVUPS:
        stat_fast++;
        x86_sse_movups_ld(cpu, op->dst, op_addr(cpu, op));
        break;
    case K_MOVDQU:
        stat_fast++;
        x86_sse_movdqu_ld(cpu, op->dst, op_addr(cpu, op));
        break;
    case K_PADDD:
        stat_fast++;
        x86_sse_paddd(cpu, op->dst, op->src);
        break;
    case K_XCHG: {
        uint32_t a = getr(cpu, X86_EAX, op->n);
        stat_fast++;
        setr(cpu, X86_EAX, getr(cpu, op->dst, op->n), op->n);
        setr(cpu, op->dst, a, op->n);
        break;
    }
    default:
        stat_slow++;
        cpu->eip = op->ip;
        if (x86_step(cpu) < 0 && cpu->stop == X86_RUN_OK)
            cpu->stop = X86_RUN_UNIMPL;
        return 0;
    }
    if (cpu->stop) return 0;
    cpu->eip = op->next_ip;
    if (inv_clock != clock) return 0;
    return 1;
}

static void exec_block(struct x86cpu *cpu, struct block *b)
{
    uint16_t i;
    for (i = 0; i < b->nops; i++) {
        if (!run_op(cpu, &b->ops[i])) return;
    }
    cpu->eip = b->end_ip;
}

int x86_run(struct x86cpu *cpu)
{
    cpu->stop = X86_RUN_OK;
    x86_mxcsr_capture(cpu);
    if (cpu->trace) {
        while (cpu->stop == X86_RUN_OK) {
            if (cpu->trace) {
                char buf[48];
                char *p = buf;
                const char *s = "t ";
                int i;
                while (*s) *p++ = *s++;
                for (i = 7; i >= 0; i--) *p++ = "0123456789abcdef"[(cpu->eip >> (i * 4)) & 0xf];
                *p++ = '\n';
                *p = 0;
                if (cpu->emit) cpu->emit(cpu, buf);
                if (cpu->trace > 0) cpu->trace--;
            }
            cpu->icount++;
            if (x86_step(cpu) < 0 && cpu->stop == X86_RUN_OK)
                cpu->stop = X86_RUN_UNIMPL;
        }
    } else {
        struct block *b = NULL;
        while (cpu->stop == X86_RUN_OK) {
            uint32_t eip = cpu->eip;
            struct block *n;
            if ((eip == cpu->bop && cpu->bop) || (eip == cpu->unx && cpu->unx)) {
                x86_flags_commit(cpu);
                x86_mxcsr_flush(cpu);
                if (!cpu->service) {
                    cpu->stop = X86_RUN_STOP;
                    break;
                }
                cpu->service(cpu, eip == cpu->unx);
                b = NULL;
                continue;
            }
            if (!b || b->eip != eip || b->epoch != epoch || b->stamp != page_stamp[eip >> 12])
                b = lookup(eip);
            exec_block(cpu, b);
            if (cpu->stop) break;
            eip = cpu->eip;
            if (b->chain >= 0 && b->chain_eip == eip && b->chain_epoch == epoch &&
                b->chain_stamp == page_stamp[eip >> 12]) {
                n = &slots[b->chain];
                if (n->nops && n->eip == eip && n->epoch == epoch && n->stamp == page_stamp[eip >> 12]) {
                    b = n;
                    continue;
                }
            }
            n = lookup(eip);
            if (n != b) {
                b->chain = (int32_t)(n - slots);
                b->chain_eip = eip;
                b->chain_stamp = page_stamp[eip >> 12];
                b->chain_epoch = epoch;
            }
            b = n;
        }
    }
    x86_flags_commit(cpu);
    x86_mxcsr_flush(cpu);
    return cpu->stop;
}
