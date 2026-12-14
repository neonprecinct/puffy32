/*
 * i386 interpreter state. No JIT, no executable translations.
 * Guest linear addresses are host pointers: Wine maps the 32-bit
 * address space in the low 4GB of this process.
 */
#ifndef WOW64X86_X86_H
#define WOW64X86_X86_H

#include <stdint.h>

enum {
    X86_EAX, X86_ECX, X86_EDX, X86_EBX,
    X86_ESP, X86_EBP, X86_ESI, X86_EDI
};

enum {
    X86_ES, X86_CS, X86_SS, X86_DS, X86_FS, X86_GS
};

#define X86_CF 0x0001u
#define X86_PF 0x0004u
#define X86_AF 0x0010u
#define X86_ZF 0x0040u
#define X86_SF 0x0080u
#define X86_TF 0x0100u
#define X86_IF 0x0200u
#define X86_DF 0x0400u
#define X86_OF 0x0800u

#define X86_RUN_OK      0
#define X86_RUN_STOP    1
#define X86_RUN_UNIMPL  2
#define X86_RUN_FAULT   3

struct x86cpu {
    uint32_t r[8];
    uint32_t eip;
    uint32_t eflags;
    uint32_t seg[6];
    uint32_t fs_base;   /* 32-bit TEB, host address truncated to 32 bits */
    uint32_t gs_base;
    uint32_t bop;       /* address of the NT syscall thunk */
    uint32_t unx;       /* address of the Unix-call thunk */
    uint16_t fpu_cw;
    uint16_t fpu_sw;
    uint16_t fpu_tw;
    uint8_t  fpu_top;
    double   fpu_st[8];
    uint32_t mxcsr;
    uint8_t  xmm[8][16];
    uint8_t  fxsave[512];
    uint64_t icount;
    int      trace;
    int      stop;
    /* Service hook: kind 0 = NT syscall, kind 1 = Unix call.
     * Updates eip/esp/eax. Returns 0 to keep running. */
    int    (*service)(struct x86cpu *cpu, int kind);
    void   (*emit)(struct x86cpu *cpu, const char *msg);
};

void x86_reset(struct x86cpu *cpu);
int  x86_run(struct x86cpu *cpu);

#endif
