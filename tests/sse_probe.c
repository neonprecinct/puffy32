/* One SSE2 instruction. addps is implemented, so this exits 0.
 * An SSE3 opcode such as haddps is what stops the interpreter. */
#include <windows.h>

void __cdecl mainCRTStartup(void)
{
    __asm__ volatile("addps %xmm0, %xmm0");
    ExitProcess(0);
}
