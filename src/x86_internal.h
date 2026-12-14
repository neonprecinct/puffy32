/* Shared by the slow interpreter and the decoded-block cache. Not a public API. */
#ifndef WOW64X86_X86_INTERNAL_H
#define WOW64X86_X86_INTERNAL_H

#include "x86.h"

int x86_step(struct x86cpu *cpu);

void flags_add(struct x86cpu *cpu, uint32_t a, uint32_t b, uint32_t r, int n);
void flags_sub(struct x86cpu *cpu, uint32_t a, uint32_t b, uint32_t r, int n);
void flags_logic(struct x86cpu *cpu, uint32_t r, int n);
void mul_flags(struct x86cpu *cpu, int overflow);
uint32_t getr(struct x86cpu *cpu, int reg, int n);
void setr(struct x86cpu *cpu, int reg, uint32_t v, int n);
int cond(struct x86cpu *cpu, int cc);
void push_bytes(struct x86cpu *cpu, uint32_t v, int n);
uint32_t pop_bytes(struct x86cpu *cpu, int n);

void x86_shift_reg(struct x86cpu *cpu, int reg, int op, int n, uint32_t count);
void x86_sse_addps(struct x86cpu *cpu, int dst, int src_mem, int src, uint32_t addr);
void x86_sse_movups_ld(struct x86cpu *cpu, int dst, uint32_t addr);
void x86_sse_movdqu_ld(struct x86cpu *cpu, int dst, uint32_t addr);
void x86_sse_paddd(struct x86cpu *cpu, int dst, int src);

void x86_flags_commit(struct x86cpu *cpu);
void x86_mxcsr_arm(struct x86cpu *cpu);
void x86_mxcsr_flush(struct x86cpu *cpu);
void x86_mxcsr_capture(struct x86cpu *cpu);

#endif
