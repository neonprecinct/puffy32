/* 32-bit console hello. No CRT: Wine's ntdll/kernel32 do the startup. */
#include <windows.h>

void __cdecl mainCRTStartup(void)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD wrote = 0;
    static const char msg[] = "hello from i386\r\n";
    WriteFile(out, msg, sizeof(msg) - 1, &wrote, NULL);
    ExitProcess(0);
}
