/* open_other.c - another, unrelated WinBridge process seen from this one, the
 * way Roblox Studio looks for the Studio that began a browser sign-in:
 * a Toolhelp32 snapshot lists it, OpenProcess opens it, it is still active
 * (exit code and a zero wait), and its exe name comes back.
 *
 *   open_other.exe          waits 30 s: the target
 *   open_other.exe <pid>    checks the target
 *
 * Two processes, so not in `make test`: build/winbridge build/tests/open_other.exe &
 * then build/winbridge build/tests/open_other.exe <the pid it prints>.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "testlib.h"
#include <tlhelp32.h>

TESTLIB_CRT

DWORD WINAPI K32GetModuleFileNameExW(HANDLE, HMODULE, LPWSTR, DWORD);

static int ends_with(const WCHAR *s, DWORD n, const char *tail)
{
    DWORD t = (DWORD)t_strlen(tail);
    if (n < t) return 0;
    for (DWORD i = 0; i < t; i++) {
        WCHAR a = s[n - t + i], b = (WCHAR)tail[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return 0;
    }
    return 1;
}

void start(void)
{
    /* the pid: the last word of the command line, if it is a number */
    const char *cl = GetCommandLineA();
    const char *last = cl;
    for (const char *c = cl; *c; c++) if (*c == ' ' && c[1] && c[1] != ' ') last = c + 1;
    DWORD pid = 0;
    int digits = 0;
    for (const char *c = last; *c >= '0' && *c <= '9'; c++, digits++) pid = pid * 10 + (DWORD)(*c - '0');
    if (last == cl || !digits) {
        t_out("waiting pid ");
        t_out_u(GetCurrentProcessId());
        t_out("\n");
        Sleep(30000);
        ExitProcess(0);
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    t_check(snap != INVALID_HANDLE_VALUE, "snapshot", GetLastError());
    static PROCESSENTRY32W e;
    e.dwSize = sizeof e;
    int found = 0, self = 0;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
        if (e.th32ProcessID == pid && ends_with(e.szExeFile, (DWORD)lstrlenW(e.szExeFile), "open_other.exe")) found = 1;
        if (e.th32ProcessID == GetCurrentProcessId()) self = 1;
    }
    CloseHandle(snap);
    t_check(self, "snapshot lists this process", 0);
    t_check(found, "snapshot lists the other process by pid and exe name", 0);

    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    t_check(h != NULL, "OpenProcess(other pid)", GetLastError());
    DWORD code = 0;
    t_check(h && GetExitCodeProcess(h, &code) && code == STILL_ACTIVE, "GetExitCodeProcess = STILL_ACTIVE", code);
    t_check(h && WaitForSingleObject(h, 0) == WAIT_TIMEOUT, "WaitForSingleObject(other, 0) = WAIT_TIMEOUT", 0);
    t_check(h && GetProcessId(h) == pid, "GetProcessId(other)", h ? GetProcessId(h) : 0);
    static WCHAR name[1024];
    DWORD n = h ? K32GetModuleFileNameExW(h, NULL, name, 1024) : 0;
    t_check(n && name[1] == ':' && ends_with(name, n, "\\open_other.exe"), "K32GetModuleFileNameExW(other) = X:\\...\\open_other.exe", n);
    static WCHAR full[1024];
    DWORD fn = 1024;
    t_check(h && QueryFullProcessImageNameW(h, 0, full, &fn) && ends_with(full, fn, "\\open_other.exe"), "QueryFullProcessImageNameW(other)", fn);
    if (h) CloseHandle(h);

    SetLastError(0);
    HANDLE none = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0x7ffffff0);
    t_check(none == NULL && GetLastError() == ERROR_INVALID_PARAMETER, "OpenProcess(pid that does not exist) = ERROR_INVALID_PARAMETER", GetLastError());

    t_out(t_failures ? "open_other: FAILED\n" : "open_other: ok\n");
    ExitProcess(t_failures ? 1 : 0);
}
