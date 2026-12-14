/* Small window. Needs user32, which pulls in more of the 32-bit startup. */
#include <windows.h>

void __cdecl mainCRTStartup(void)
{
    int rc = MessageBoxA(NULL, "hello from i386", "wow64x86", MB_OK);
    ExitProcess(rc == 0 ? 2 : (UINT)rc);
}
