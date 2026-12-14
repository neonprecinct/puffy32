/* Deliberately executes one SSE instruction. The interpreter should stop. */
#include <windows.h>

void __cdecl mainCRTStartup(void)
{
    /* addps is not implemented. xorps is, so it is the wrong probe. */
    __asm__ volatile("addps %xmm0, %xmm0");
    ExitProcess(0);
}
