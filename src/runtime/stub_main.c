/* tm2pc.exe: the old name, kept for a few versions after the game became OpenTM2.exe (v1.0.25). It starts OpenTM2.exe
 * from its own folder with the same options and waits for it (a shortcut, Steam's non-Steam game entry or a launcher
 * pointed at tm2pc.exe still starts the game, and still sees it running until it ends), then exits with its code. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR args, int show)
{
    (void)inst, (void)prev, (void)show;
    char exe[MAX_PATH + 32];
    DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    while (n > 0 && exe[n - 1] != '\\' && exe[n - 1] != '/') n--;
    exe[n] = 0;
    strcat(exe, "OpenTM2.exe");
    static char cmd[32768];
    snprintf(cmd, sizeof cmd, "\"%s\" %s", exe, args ? args : ""); /* (its own options, as given) */
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        MessageBoxA(NULL, "OpenTM2.exe was not found next to tm2pc.exe. Start OpenTM2.exe instead.", "OpenTM2", MB_OK | MB_ICONERROR);
        return 1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}
