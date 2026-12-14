/* Host-side checks for the i386 interpreter. Runs on Linux x86_64. */
#include "../src/x86.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static int fails;

static void emit_fn(struct x86cpu *cpu, const char *msg)
{
    (void)cpu;
    fputs(msg, stderr);
}

static void expect(const char *what, int cond)
{
    if (!cond) {
        fprintf(stderr, "FAIL %s\n", what);
        fails++;
    }
}

static struct x86cpu *new_cpu(void *mem, uint32_t code, uint32_t stack)
{
    struct x86cpu *cpu = calloc(1, sizeof(*cpu));
    x86_reset(cpu);
    cpu->emit = emit_fn;
    cpu->trace = 0;
    cpu->eip = code;
    cpu->r[X86_ESP] = stack;
    cpu->r[X86_EBP] = stack;
    memset(mem, 0x90, 0x10000);
    /* The decoded-block cache is process-wide. Host writes are not guest stores. */
    x86_invalidate((uint32_t)(uintptr_t)mem, 0x10000);
    return cpu;
}

static void put(void *mem, uint32_t base, uint32_t off, const uint8_t *b, int n)
{
    memcpy((uint8_t *)mem + (off - base), b, (size_t)n);
    x86_invalidate(off, (uint32_t)n);
}

int main(void)
{
    uint32_t base;
    void *mem = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    struct x86cpu *cpu;
    const uint8_t prog[] = {
        0xB8, 0x78, 0x56, 0x34, 0x12,       /* mov eax, 0x12345678 */
        0x05, 0x01, 0x00, 0x00, 0x00,       /* add eax, 1 */
        0x83, 0xC0, 0x02,                   /* add eax, 2 */
        0xB9, 0x00, 0x00, 0x00, 0x00,       /* mov ecx, 0 */
        0x41,                               /* inc ecx */
        0x3D, 0x7B, 0x56, 0x34, 0x12,       /* cmp eax, 0x1234567b */
        0x75, 0x01,                         /* jne +1 */
        0x90,                               /* nop, executed when equal */
        0xC3                                /* ret */
    };
    /* eax becomes 0x12345678+1+2 = 0x1234567b, cmp equal, jne not taken, nop, ret.
     * ret pops stack. Put a sentinel return address. */

    if (mem == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    base = (uint32_t)(uintptr_t)mem;
    cpu = new_cpu(mem, base, base + 0x8000);
    put(mem, base, base, prog, (int)sizeof(prog));
    /* return address for the ret */
    *(uint32_t *)(uintptr_t)(base + 0x8000 - 4) = 0xdeadbeef;
    cpu->r[X86_ESP] = base + 0x8000 - 4;

    /* Stop when we reach the sentinel by making service unused and
     * planting HLT at deadbeef? ret jumps to deadbeef which isn't mapped
     * if it's not in our page. Use a halt inside the page instead. */
    {
        const uint8_t halt = 0xF4;
        /* rewrite ret target */
        *(uint32_t *)(uintptr_t)(cpu->r[X86_ESP]) = base + 0x100;
        put(mem, base, base + 0x100, &halt, 1);
    }
    x86_run(cpu);
    expect("eax", cpu->r[X86_EAX] == 0x1234567bu);
    expect("ecx", cpu->r[X86_ECX] == 1);
    expect("zf", (cpu->eflags & X86_ZF) != 0);
    expect("stopped", cpu->stop == X86_RUN_FAULT);

    /* call/ret and memory */
    {
        const uint8_t p2[] = {
            0x68, 0x78, 0x56, 0x34, 0x12,   /* push 0x12345678 */
            0x58,                           /* pop eax */
            0x89, 0x45, 0x00,               /* mov [ebp], eax */
            0x8B, 0x5D, 0x00,               /* mov ebx, [ebp] */
            0xE8, 0x02, 0x00, 0x00, 0x00,   /* call +2 */
            0xEB, 0x02,                     /* jmp +2, over the callee, onto hlt */
            0x40,                           /* inc eax */
            0xC3,                           /* ret */
            0xF4
        };
        cpu = new_cpu(mem, base, base + 0x8000);
        cpu->r[X86_EBP] = base + 0x200;
        put(mem, base, base, p2, (int)sizeof(p2));
        x86_run(cpu);
        expect("pop", cpu->r[X86_EAX] == 0x12345679u); /* inc once inside the call */
        expect("mem", *(uint32_t *)(uintptr_t)(base + 0x200) == 0x12345678u);
        expect("ebx", cpu->r[X86_EBX] == 0x12345678u);
    }

    /* lea, movzx, shifts, flags CF */
    {
        const uint8_t p3[] = {
            0xB8, 0xFF, 0x00, 0x00, 0x00,   /* mov eax, 255 */
            0x0F, 0xB6, 0xC0,               /* movzx eax, al */
            0xC1, 0xE0, 0x04,               /* shl eax, 4 */
            0xF4
        };
        cpu = new_cpu(mem, base, base + 0x8000);
        put(mem, base, base, p3, (int)sizeof(p3));
        x86_run(cpu);
        expect("shl", cpu->r[X86_EAX] == (255u << 4));
        expect("cf-clear", (cpu->eflags & X86_CF) == 0);
    }

    /* rep movsb */
    {
        const uint8_t p4[] = {
            0xBE, 0, 0, 0, 0,               /* mov esi, imm32 patched */
            0xBF, 0, 0, 0, 0,               /* mov edi, imm32 patched */
            0xB9, 0x04, 0x00, 0x00, 0x00,   /* mov ecx, 4 */
            0xF3, 0xA4,                     /* rep movsb */
            0xF4
        };
        uint8_t code[sizeof(p4)];
        uint32_t src = base + 0x300;
        uint32_t dst = base + 0x320;
        memcpy(code, p4, sizeof(p4));
        memcpy(code + 1, &src, 4);
        memcpy(code + 6, &dst, 4);
        cpu = new_cpu(mem, base, base + 0x8000);
        put(mem, base, base, code, (int)sizeof(code));
        memcpy((uint8_t *)mem + 0x300, "abcd", 4);
        x86_run(cpu);
        expect("movsb", memcmp((uint8_t *)mem + 0x320, "abcd", 4) == 0);
        expect("ecx0", cpu->r[X86_ECX] == 0);
    }

    /* fs override */
    {
        const uint8_t p5[] = {
            0x64, 0xA1, 0x18, 0x00, 0x00, 0x00, /* mov eax, fs:[0x18] */
            0xF4
        };
        uint32_t teb = base + 0x400;
        cpu = new_cpu(mem, base, base + 0x8000);
        cpu->fs_base = teb;
        cpu->seg[X86_FS] = 0x53;
        put(mem, base, base, p5, (int)sizeof(p5));
        *(uint32_t *)(uintptr_t)(teb + 0x18) = 0x11223344;
        x86_run(cpu);
        expect("fs", cpu->r[X86_EAX] == 0x11223344u);
    }

    /* lock cmpxchg */
    {
        const uint8_t p6[] = {
            0xB8, 0x01, 0x00, 0x00, 0x00,   /* mov eax, 1 */
            0xB9, 0x02, 0x00, 0x00, 0x00,   /* mov ecx, 2 */
            0xF0, 0x0F, 0xB1, 0x0D, 0, 0, 0, 0, /* lock cmpxchg [abs], ecx */
            0xF4
        };
        uint8_t code[sizeof(p6)];
        uint32_t slot = base + 0x500;
        memcpy(code, p6, sizeof(p6));
        memcpy(code + 14, &slot, 4);
        cpu = new_cpu(mem, base, base + 0x8000);
        put(mem, base, base, code, (int)sizeof(code));
        *(uint32_t *)(uintptr_t)slot = 1;
        x86_run(cpu);
        expect("cmpxchg", *(uint32_t *)(uintptr_t)slot == 2);
        expect("zf2", (cpu->eflags & X86_ZF) != 0);
    }

    /* The integer bench loop: imul/add/inc/cmp [esp]/jb. */
    {
        const uint8_t p7[] = {
            0xB9, 0x01, 0x00, 0x00, 0x00,             /* mov ecx, 1 */
            0xBA, 0x00, 0x00, 0x00, 0x00,             /* mov edx, 0 */
            0x6A, 0x05,                               /* push 5 */
            /* loop: */
            0x69, 0xC9, 0x0D, 0x66, 0x19, 0x00,       /* imul ecx, ecx, 0x19660d */
            0x81, 0xC1, 0x5F, 0xF3, 0x6E, 0x3C,       /* add ecx, 0x3c6ef35f */
            0x42,                                     /* inc edx */
            0x3B, 0x14, 0x24,                         /* cmp edx, [esp] */
            0x72, 0xEE,                               /* jb loop (rel -18) */
            0x58,                                     /* pop eax */
            0x89, 0xC8,                               /* mov eax, ecx */
            0xF4
        };
        unsigned x = 1, i;
        cpu = new_cpu(mem, base, base + 0x8000);
        put(mem, base, base, p7, (int)sizeof(p7));
        x86_run(cpu);
        for (i = 0; i < 5; i++)
            x = x * 0x19660du + 0x3c6ef35fu;
        expect("lcg", cpu->r[X86_ECX] == x);
        expect("lcg-edx", cpu->r[X86_EDX] == 5);
        expect("lcg-stop", cpu->stop == X86_RUN_FAULT);
    }

    printf("cache %u bytes\n", x86_cache_bytes());
    printf(fails ? "%d failed\n" : "host tests ok\n", fails);
    return fails ? 1 : 0;
}
