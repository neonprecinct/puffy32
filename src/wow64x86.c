/*
 * wow64x86.dll — interpreter-only WoW64 CPU backend.
 *
 * Loaded in place of wow64cpu.dll when
 * HKLM\Software\Microsoft\Wow64\x86 is set to "wow64x86.dll".
 * The 32-bit guest never runs in hardware compatibility mode, so the
 * host does not need a 32-bit code segment or an LDT.
 *
 * ISC license. See LICENSE.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>

#include "x86.h"
#include "x86_internal.h"

/* Wine's set_thread_wow64_context rejects any other size. */
typedef char wow64_context_size_ok[(sizeof(WOW64_CONTEXT) == 0x2cc) ? 1 : -1];

#include <stddef.h>
#include <stdint.h>

/* Mingw's winternl.h doesn't carry Wine's TEB layout. These offsets match
 * Wine's TEB64 in include/winternl.h (WowTebOffset at 0x180c, TlsSlots at 0x1480). */
#define TEB_TLS_SLOTS     0x1480
#define TEB_WOWTEB_OFFSET 0x180c
#define WOW64_TLS_CPURESERVED 1
#define WOW64_TLS_WOW64INFO   10
#define WOW64_CPUFLAGS_SOFTWARE 0x02
#define THREAD_WOW64_CONTEXT 29

#ifndef STATUS_INVALID_ADDRESS
#define STATUS_INVALID_ADDRESS ((NTSTATUS)0xC0000141)
#endif
#ifndef STATUS_DLL_NOT_FOUND
#define STATUS_DLL_NOT_FOUND ((NTSTATUS)0xC0000135)
#endif
#ifndef STATUS_ENTRYPOINT_NOT_FOUND
#define STATUS_ENTRYPOINT_NOT_FOUND ((NTSTATUS)0xC0000139)
#endif

typedef struct _WOW64_CPURESERVED {
    USHORT Flags;
    USHORT Machine;
} WOW64_CPURESERVED;

#ifndef WOW64_CPURESERVED_FLAG_RESET_STATE
#define WOW64_CPURESERVED_FLAG_RESET_STATE 1
#endif

typedef struct _SYSTEM_CPU_INFORMATION_W {
    USHORT ProcessorArchitecture;
    USHORT ProcessorLevel;
    USHORT ProcessorRevision;
    USHORT MaximumProcessors;
    ULONG  ProcessorFeatureBits;
} SYSTEM_CPU_INFORMATION_W;

typedef NTSTATUS (WINAPI *Wow64SystemServiceEx_fn)(UINT num, UINT *args);
typedef NTSTATUS (WINAPI *unix_call_fn)(UINT64 handle, unsigned int code, void *args);

NTSTATUS WINAPI LdrGetDllHandle(LPCWSTR path, ULONG flags, const UNICODE_STRING *name, HMODULE *base);
PVOID WINAPI RtlFindExportedRoutineByName(HMODULE module, const char *name);
NTSTATUS WINAPI LdrDisableThreadCalloutsForDll(HMODULE module);
NTSTATUS WINAPI NtTerminateProcess(HANDLE, NTSTATUS);
NTSTATUS WINAPI RtlQueryEnvironmentVariable_U(PWSTR, PUNICODE_STRING, PUNICODE_STRING);

static void log_str(const char *s)
{
    static int (__cdecl *fn)(const char *);
    static int ready;

    if (!ready) {
        static const WCHAR ntdllW[] = { 'n','t','d','l','l','.','d','l','l', 0 };
        UNICODE_STRING name;
        HMODULE mod = NULL;
        ready = 1;
        name.Buffer = (PWSTR)ntdllW;
        name.Length = sizeof(ntdllW) - sizeof(WCHAR);
        name.MaximumLength = sizeof(ntdllW);
        if (!LdrGetDllHandle(NULL, 0, &name, &mod))
            fn = RtlFindExportedRoutineByName(mod, "__wine_dbg_output");
    }
    if (fn) fn(s);
}

static Wow64SystemServiceEx_fn pWow64SystemServiceEx;
static unix_call_fn pUnixCall;
static int log_on;

static const uint8_t bopcode[16] = { 0xcd, 0x2e, 0xc3, 0x90 };
static const uint8_t unxcode[16] = { 0xcd, 0x2e, 0xc3, 0x90 };

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = dst;
    while (n--) *d++ = (unsigned char)c;
    return dst;
}

static uint8_t *teb64(void)
{
    return (uint8_t *)NtCurrentTeb();
}

static uint64_t *tls_slots(void)
{
    return (uint64_t *)(teb64() + TEB_TLS_SLOTS);
}

static uint8_t *teb32(void)
{
    int32_t off = *(int32_t *)(teb64() + TEB_WOWTEB_OFFSET);
    return teb64() + off;
}

static WOW64_CPURESERVED *reserved_cpu(void)
{
    return (WOW64_CPURESERVED *)(uintptr_t)tls_slots()[WOW64_TLS_CPURESERVED];
}

static WOW64_CONTEXT *guest_context(void)
{
    return (WOW64_CONTEXT *)(reserved_cpu() + 1);
}

static void refresh_fs(struct x86cpu *cpu)
{
    uint8_t *t32 = teb32();
    cpu->fs_base = (uint32_t)(uintptr_t)t32;
}

static void save_cpu(struct x86cpu *cpu, WOW64_CONTEXT *ctx)
{
    x86_flags_commit(cpu);
    ctx->ContextFlags = WOW64_CONTEXT_ALL;
    ctx->Eax = cpu->r[X86_EAX];
    ctx->Ecx = cpu->r[X86_ECX];
    ctx->Edx = cpu->r[X86_EDX];
    ctx->Ebx = cpu->r[X86_EBX];
    ctx->Esp = cpu->r[X86_ESP];
    ctx->Ebp = cpu->r[X86_EBP];
    ctx->Esi = cpu->r[X86_ESI];
    ctx->Edi = cpu->r[X86_EDI];
    ctx->Eip = cpu->eip;
    ctx->EFlags = cpu->eflags | 2u;
    ctx->SegEs = cpu->seg[X86_ES];
    ctx->SegCs = cpu->seg[X86_CS];
    ctx->SegSs = cpu->seg[X86_SS];
    ctx->SegDs = cpu->seg[X86_DS];
    ctx->SegFs = cpu->seg[X86_FS];
    ctx->SegGs = cpu->seg[X86_GS];
    ctx->FloatSave.ControlWord = cpu->fpu_cw;
    ctx->FloatSave.StatusWord = cpu->fpu_sw;
    x86_commit_fpstate(cpu);
    memcpy(ctx->ExtendedRegisters, cpu->fxsave, sizeof(cpu->fxsave));
}

static void load_cpu(struct x86cpu *cpu, WOW64_CONTEXT *ctx)
{
    cpu->r[X86_EAX] = ctx->Eax;
    cpu->r[X86_ECX] = ctx->Ecx;
    cpu->r[X86_EDX] = ctx->Edx;
    cpu->r[X86_EBX] = ctx->Ebx;
    cpu->r[X86_ESP] = ctx->Esp;
    cpu->r[X86_EBP] = ctx->Ebp;
    cpu->r[X86_ESI] = ctx->Esi;
    cpu->r[X86_EDI] = ctx->Edi;
    cpu->eip = ctx->Eip;
    cpu->eflags = ctx->EFlags | 2u;
    cpu->flag_pend = 0;
    cpu->seg[X86_ES] = ctx->SegEs;
    cpu->seg[X86_CS] = ctx->SegCs;
    cpu->seg[X86_SS] = ctx->SegSs;
    cpu->seg[X86_DS] = ctx->SegDs;
    cpu->seg[X86_FS] = ctx->SegFs;
    cpu->seg[X86_GS] = ctx->SegGs;
    cpu->fpu_cw = ctx->FloatSave.ControlWord ? ctx->FloatSave.ControlWord : 0x037f;
    cpu->fpu_sw = ctx->FloatSave.StatusWord;
    memcpy(cpu->fxsave, ctx->ExtendedRegisters, sizeof(cpu->fxsave));
    x86_apply_fpstate(cpu);
    refresh_fs(cpu);
}

static uint32_t rd32(uint32_t addr)
{
    uint32_t v;
    memcpy(&v, (void *)(uintptr_t)addr, 4);
    return v;
}

static int service(struct x86cpu *cpu, int kind)
{
    WOW64_CONTEXT *ctx = guest_context();
    WOW64_CPURESERVED *res = reserved_cpu();
    uint32_t esp = cpu->r[X86_ESP];
    uint32_t ret = rd32(esp);
    uint32_t result;

    if (kind == 0) {
        uint32_t id = cpu->r[X86_EAX];
        uint32_t args = esp + 8;
        cpu->eip = ret;
        cpu->r[X86_ESP] = esp + 4;
        save_cpu(cpu, ctx);
        if (log_on)
            log_str("wow64x86: syscall\n");
        result = (uint32_t)pWow64SystemServiceEx(id, (UINT *)(uintptr_t)args);
    } else {
        uint32_t hlo = rd32(esp + 4);
        uint32_t hhi = rd32(esp + 8);
        uint32_t code = rd32(esp + 12);
        uint32_t args = rd32(esp + 16);
        cpu->eip = ret;
        cpu->r[X86_ESP] = esp + 20;
        save_cpu(cpu, ctx);
        if (log_on)
            log_str("wow64x86: unix call\n");
        result = (uint32_t)pUnixCall(((uint64_t)hhi << 32) | hlo, code, (void *)(uintptr_t)args);
    }

    cpu->r[X86_EBX] = ctx->Ebx;
    cpu->r[X86_ESI] = ctx->Esi;
    cpu->r[X86_EDI] = ctx->Edi;
    cpu->r[X86_EBP] = ctx->Ebp;
    cpu->r[X86_ESP] = ctx->Esp;
    cpu->eip = ctx->Eip;
    if (res->Flags & WOW64_CPURESERVED_FLAG_RESET_STATE) {
        res->Flags = (USHORT)(res->Flags & ~WOW64_CPURESERVED_FLAG_RESET_STATE);
        cpu->r[X86_ECX] = ctx->Ecx;
        cpu->r[X86_EDX] = ctx->Edx;
        cpu->eflags = ctx->EFlags | 2u;
        cpu->flag_pend = 0;
        cpu->seg[X86_FS] = ctx->SegFs;
        cpu->seg[X86_ES] = ctx->SegEs;
        cpu->seg[X86_DS] = ctx->SegDs;
        cpu->seg[X86_SS] = ctx->SegSs;
        cpu->seg[X86_GS] = ctx->SegGs;
        cpu->fpu_cw = ctx->FloatSave.ControlWord;
        refresh_fs(cpu);
    }
    /* XMM, MXCSR and x87 are in ExtendedRegisters across the syscall. */
    memcpy(cpu->fxsave, ctx->ExtendedRegisters, sizeof(cpu->fxsave));
    x86_apply_fpstate(cpu);
    cpu->r[X86_EAX] = result;
    ctx->Eax = result;
    return 0;
}

static void emit_log(struct x86cpu *cpu, const char *msg)
{
    (void)cpu;
    log_str("wow64x86: ");
    log_str(msg);
}

static int env_flag(const WCHAR *name)
{
    WCHAR buf[8];
    UNICODE_STRING n, v;
    n.Length = 0;
    n.MaximumLength = 0;
    n.Buffer = (PWSTR)name;
    while (name[n.Length / sizeof(WCHAR)])
        n.Length = (USHORT)(n.Length + sizeof(WCHAR));
    v.Buffer = buf;
    v.Length = 0;
    v.MaximumLength = sizeof(buf);
    if (RtlQueryEnvironmentVariable_U(NULL, &n, &v))
        return 0;
    return buf[0] != L'0';
}

BOOL WINAPI DllMainCRTStartup(HINSTANCE inst, DWORD reason, void *reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
        LdrDisableThreadCalloutsForDll(inst);
    return TRUE;
}

__declspec(dllexport) void *WINAPI BTCpuGetBopCode(void)
{
    return (void *)bopcode;
}

__declspec(dllexport) void *WINAPI __wine_get_unix_opcode(void)
{
    return (void *)unxcode;
}

__declspec(dllexport) NTSTATUS WINAPI BTCpuProcessInit(void)
{
    static const WCHAR wow64W[] = { 'w','o','w','6','4','.','d','l','l', 0 };
    static const WCHAR ntdllW[] = { 'n','t','d','l','l','.','d','l','l', 0 };
    static const WCHAR logW[] = { 'W','O','W','6','4','X','8','6','_','L','O','G', 0 };
    UNICODE_STRING name;
    HMODULE mod;
    uint8_t *info;
    void **slot;

    if (((uintptr_t)bopcode >> 32) || ((uintptr_t)unxcode >> 32)) {
        log_str("wow64x86: DLL loaded above 4GB, refusing\n");
        return STATUS_INVALID_ADDRESS;
    }

    name.Buffer = (PWSTR)wow64W;
    name.Length = sizeof(wow64W) - sizeof(WCHAR);
    name.MaximumLength = sizeof(wow64W);
    if (LdrGetDllHandle(NULL, 0, &name, &mod))
        return STATUS_DLL_NOT_FOUND;
    pWow64SystemServiceEx = RtlFindExportedRoutineByName(mod, "Wow64SystemServiceEx");

    name.Buffer = (PWSTR)ntdllW;
    name.Length = sizeof(ntdllW) - sizeof(WCHAR);
    name.MaximumLength = sizeof(ntdllW);
    if (LdrGetDllHandle(NULL, 0, &name, &mod))
        return STATUS_DLL_NOT_FOUND;
    slot = RtlFindExportedRoutineByName(mod, "__wine_unix_call_dispatcher");
    if (!slot || !*slot)
        return STATUS_ENTRYPOINT_NOT_FOUND;
    pUnixCall = (unix_call_fn)*slot;

    info = (uint8_t *)(uintptr_t)tls_slots()[WOW64_TLS_WOW64INFO];
    if (info)
        *(uint32_t *)(info + 4) |= WOW64_CPUFLAGS_SOFTWARE;

    log_on = env_flag(logW);
    if (log_on)
        log_str("wow64x86: interpreter backend\n");
    return 0;
}

__declspec(dllexport) NTSTATUS WINAPI BTCpuThreadInit(void)
{
    return 0;
}

__declspec(dllexport) void WINAPI BTCpuSimulate(void)
{
    struct x86cpu cpu;
    int rc;

    x86_reset(&cpu);
    cpu.service = service;
    cpu.emit = emit_log;
    cpu.bop = (uint32_t)(uintptr_t)bopcode;
    cpu.unx = (uint32_t)(uintptr_t)unxcode;
    if (log_on) {
        static const WCHAR traceW[] = { 'W','O','W','6','4','X','8','6','_','T','R','A','C','E', 0 };
        if (env_flag(traceW)) cpu.trace = -1;
    }
    load_cpu(&cpu, guest_context());
    rc = x86_run(&cpu);
    log_str(rc == X86_RUN_UNIMPL ? "wow64x86: stopped on unimplemented opcode\n"
                             : "wow64x86: stopped\n");
    save_cpu(&cpu, guest_context());
    NtTerminateProcess((HANDLE)-1, rc == X86_RUN_OK ? 0 : 1);
}

__declspec(dllexport) NTSTATUS WINAPI BTCpuGetContext(HANDLE thread, HANDLE process, void *unknown, WOW64_CONTEXT *ctx)
{
    (void)process;
    (void)unknown;
    return NtQueryInformationThread(thread, (THREADINFOCLASS)THREAD_WOW64_CONTEXT, ctx, sizeof(*ctx), NULL);
}

__declspec(dllexport) NTSTATUS WINAPI BTCpuSetContext(HANDLE thread, HANDLE process, void *unknown, WOW64_CONTEXT *ctx)
{
    (void)process;
    (void)unknown;
    /* Wine's set_thread_wow64_context sets WOW64_CPURESERVED_FLAG_RESET_STATE
     * on the thread that was updated. Don't touch this thread's flag here:
     * `thread` may be some other thread. */
    return NtSetInformationThread(thread, (THREADINFOCLASS)THREAD_WOW64_CONTEXT, ctx, sizeof(*ctx));
}

__declspec(dllexport) NTSTATUS WINAPI BTCpuResetToConsistentState(EXCEPTION_POINTERS *ptrs)
{
    /* Faults in this DLL are host faults inside the interpreter. The guest
     * context published at the last syscall is what exception delivery reads.
     * Guard-page growth is handled by Wine's signal handler before we get here. */
    (void)ptrs;
    return 0;
}

__declspec(dllexport) BOOLEAN WINAPI BTCpuIsProcessorFeaturePresent(UINT feature)
{
    /* Report the CPU the interpreter actually implements, not the host. */
    switch (feature) {
    case PF_COMPARE_EXCHANGE_DOUBLE:
    case PF_MMX_INSTRUCTIONS_AVAILABLE:
    case PF_XMMI_INSTRUCTIONS_AVAILABLE:
    case PF_RDTSC_INSTRUCTION_AVAILABLE:
    case PF_XMMI64_INSTRUCTIONS_AVAILABLE:
    case PF_SSE_DAZ_MODE_AVAILABLE:
        return TRUE;
    default:
        return FALSE;
    }
}

__declspec(dllexport) void WINAPI BTCpuUpdateProcessorInformation(SYSTEM_CPU_INFORMATION_W *info)
{
    if (!info) return;
    info->ProcessorArchitecture = PROCESSOR_ARCHITECTURE_INTEL;
    info->ProcessorLevel = 6;
    info->ProcessorRevision = 0x0801;
    info->ProcessorFeatureBits = (1u << 0) | (1u << 8) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
}

static void invalidate_ptr(const void *addr, SIZE_T size)
{
    uintptr_t p = (uintptr_t)addr;
    if (!addr || p > 0xffffffffu) {
        x86_invalidate(0, 0);
        return;
    }
    x86_invalidate((uint32_t)p, size ? (uint32_t)size : 1u);
}

__declspec(dllexport) void WINAPI BTCpuFlushInstructionCache2(const void *addr, SIZE_T size)
{
    invalidate_ptr(addr, size);
}

__declspec(dllexport) void WINAPI BTCpuFlushInstructionCacheHeavy(const void *addr, SIZE_T size)
{
    invalidate_ptr(addr, size);
}

__declspec(dllexport) NTSTATUS WINAPI BTCpuNotifyMapViewOfSection(void *a, void *b, void *c, SIZE_T d, ULONG e, ULONG f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 0;
}

__declspec(dllexport) void WINAPI BTCpuNotifyMemoryAlloc(void *a, SIZE_T b, ULONG c, ULONG d, BOOL e, NTSTATUS f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}

__declspec(dllexport) void WINAPI BTCpuNotifyMemoryDirty(void *a, SIZE_T b)
{
    invalidate_ptr(a, b);
}

__declspec(dllexport) void WINAPI BTCpuNotifyMemoryFree(void *a, SIZE_T b, ULONG c, BOOL d, NTSTATUS e)
{
    (void)c; (void)d; (void)e;
    invalidate_ptr(a, b);
}

__declspec(dllexport) void WINAPI BTCpuNotifyMemoryProtect(void *a, SIZE_T b, ULONG c, BOOL d, NTSTATUS e)
{
    (void)c; (void)d; (void)e;
    invalidate_ptr(a, b);
}

__declspec(dllexport) void WINAPI BTCpuNotifyProcessExecuteFlagsChange(ULONG flags)
{
    (void)flags;
}

__declspec(dllexport) void WINAPI BTCpuNotifyReadFile(HANDLE h, void *a, SIZE_T b, BOOL c, NTSTATUS d)
{
    (void)h; (void)a; (void)b; (void)c; (void)d;
}

__declspec(dllexport) void WINAPI BTCpuNotifyUnmapViewOfSection(void *a, BOOL b, NTSTATUS c)
{
    (void)b; (void)c;
    invalidate_ptr(a, 0);
}

__declspec(dllexport) void WINAPI BTCpuProcessTerm(HANDLE p, BOOL b, NTSTATUS s)
{
    (void)p; (void)b; (void)s;
}

__declspec(dllexport) void WINAPI BTCpuThreadTerm(HANDLE t, LONG c)
{
    (void)t; (void)c;
}
