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
    uint64_t mm[8];          /* MMX; not aliased with the x87 stack */
    uint32_t mxcsr;
    uint8_t  xmm[8][16];
    uint8_t  fxsave[512];
    uint64_t icount;
    int      trace;
    int      stop;
    /* Lazy arithmetic flags. 0 = eflags is current. 1 add, 2 sub, 3 logic. */
    uint8_t  flag_pend;
    uint8_t  flag_n;
    uint32_t flag_a, flag_b, flag_r;
    /* Host MXCSR captured at run start. mxcsr_live means the CPU still
     * holds the guest control word from the last SSE op. */
    uint32_t host_mxcsr;
    uint32_t mxcsr_ctrl;
    uint8_t  host_mxcsr_valid;
    uint8_t  mxcsr_live;
    /* Service hook: kind 0 = NT syscall, kind 1 = Unix call.
     * Updates eip/esp/eax. Returns 0 to keep running. */
    int    (*service)(struct x86cpu *cpu, int kind);
    void   (*emit)(struct x86cpu *cpu, const char *msg);
};

struct x86_ea {
    int is_reg;
    int reg;
    uint32_t offset;
    uint32_t addr;
};

/* mand: 0 none, 1 prefix 66, 2 prefix F2, 3 prefix F3. Last one wins. */
#define X86_MAND_NONE 0
#define X86_MAND_66   1
#define X86_MAND_F2   2
#define X86_MAND_F3   3

void x86_reset(struct x86cpu *cpu);
int  x86_run(struct x86cpu *cpu);

uint32_t x86_fetch8(struct x86cpu *cpu);
uint8_t *x86_guest_ptr(uint32_t addr);
uint32_t x86_mem_read(uint32_t addr, int n);
void     x86_mem_write(uint32_t addr, uint32_t v, int n);
int      x86_decode_modrm(struct x86cpu *cpu, int addr16, int segov, struct x86_ea *ea);
uint32_t x86_read_ea(struct x86cpu *cpu, struct x86_ea *ea, int n);
void     x86_write_ea(struct x86cpu *cpu, struct x86_ea *ea, uint32_t v, int n);
void     x86_unimpl(struct x86cpu *cpu, uint32_t start, const char *why);

/* SSE/SSE2. Returns 1 if this 0F opcode belongs to those maps. */
int x86_sse_0f(struct x86cpu *cpu, unsigned op, int mand, int addr16, int segov, uint32_t start);

/* Publish or reload XMM, MXCSR and x87 into cpu->fxsave (FXSAVE layout). */
void x86_commit_fpstate(struct x86cpu *cpu);
void x86_apply_fpstate(struct x86cpu *cpu);

/* Drop decoded blocks that cover [addr, addr+len). A zero length drops every block. */
void x86_invalidate(uint32_t addr, uint32_t len);
void x86_note_store(uint32_t addr, uint32_t len);
/* Bytes of the process-wide decoded-block cache, including its page map. */
uint32_t x86_cache_bytes(void);
void x86_cache_counts(uint32_t out[4]);

#endif
