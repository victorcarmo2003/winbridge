/* pipe_apc.c - ReadFileEx/WriteFileEx on a named pipe, as Qt 5's
 * QLocalSocket uses them: the completion routine runs as a user APC at
 * the next alertable wait of the thread that issued the I/O, also when the
 * I/O finished at once. Output must match tests/expected/pipe_apc.out.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "testlib.h"

TESTLIB_CRT

#define NAME L"\\\\.\\pipe\\WbTestApc"

static int calls;
static DWORD last_err, last_bytes;
static OVERLAPPED *last_ov;
static char rbuf[64], wbuf[16] = "hello-apc";
static OVERLAPPED ov_r, ov_w, ov_c;

static void __stdcall done(DWORD err, DWORD bytes, OVERLAPPED *ov)
{
    calls++;
    last_err = err;
    last_bytes = bytes;
    last_ov = ov;
}

void start(void)
{
    HANDLE srv = CreateNamedPipeW(NAME, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                  PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, NULL);
    t_check(srv != INVALID_HANDLE_VALUE, "CreateNamedPipe overlapped", GetLastError());
    ov_c.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    BOOL c = ConnectNamedPipe(srv, &ov_c);
    t_check(!c && GetLastError() == ERROR_IO_PENDING, "ConnectNamedPipe pends", GetLastError());
    HANDLE cli = CreateFileW(NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    t_check(cli != INVALID_HANDLE_VALUE, "client CreateFile", GetLastError());
    t_check(WaitForSingleObject(ov_c.hEvent, 5000) == WAIT_OBJECT_0, "connect completes", 0);

    /* 1: read pending until the client writes */
    BOOL r = ReadFileEx(srv, rbuf, sizeof rbuf, &ov_r, (LPOVERLAPPED_COMPLETION_ROUTINE)done);
    t_check(r, "ReadFileEx pending returns TRUE", GetLastError());
    t_check(calls == 0, "no routine before an alertable wait", calls);
    DWORD w = 0;
    OVERLAPPED ovw;
    memset(&ovw, 0, sizeof ovw);
    ovw.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    WriteFile(cli, wbuf, 9, &w, &ovw);
    t_check(WaitForSingleObject(ovw.hEvent, 5000) == WAIT_OBJECT_0, "client write", 0);
    DWORD s = SleepEx(5000, TRUE);
    t_check(s == WAIT_IO_COMPLETION, "SleepEx returns WAIT_IO_COMPLETION", s);
    t_check(calls == 1 && last_err == 0 && last_bytes == 9 && last_ov == &ov_r, "routine got 9 bytes", last_bytes);
    t_check(rbuf[0] == 'h' && rbuf[8] == 'c', "data read", (unsigned char)rbuf[0]);

    /* 2: data already there: ReadFileEx finishes at once, routine still queued */
    WriteFile(cli, wbuf, 5, &w, &ovw);
    WaitForSingleObject(ovw.hEvent, 5000);
    calls = 0;
    r = ReadFileEx(srv, rbuf, sizeof rbuf, &ov_r, (LPOVERLAPPED_COMPLETION_ROUTINE)done);
    t_check(r && calls == 0, "ReadFileEx immediate, routine deferred", calls);
    s = WaitForSingleObjectEx(ovw.hEvent, 5000, TRUE);   /* signaled, but the APC goes first */
    t_check(s == WAIT_IO_COMPLETION && calls == 1 && last_bytes == 5, "alertable wait runs it", s);

    /* 3: WriteFileEx */
    calls = 0;
    r = WriteFileEx(srv, wbuf, 4, &ov_w, (LPOVERLAPPED_COMPLETION_ROUTINE)done);
    t_check(r, "WriteFileEx", GetLastError());
    s = SleepEx(5000, TRUE);
    t_check(s == WAIT_IO_COMPLETION && calls == 1 && last_bytes == 4 && last_ov == &ov_w, "write routine", last_bytes);
    DWORD got = 0;
    memset(&ovw, 0, sizeof ovw);
    ovw.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ReadFile(cli, rbuf, sizeof rbuf, &got, &ovw) && GetLastError() == ERROR_IO_PENDING)
        GetOverlappedResult(cli, &ovw, &got, TRUE);
    t_check(got == 4, "client reads 4", got);

    /* 4: the other side closes while a read waits: the routine gets ERROR_BROKEN_PIPE */
    calls = 0;
    r = ReadFileEx(srv, rbuf, sizeof rbuf, &ov_r, (LPOVERLAPPED_COMPLETION_ROUTINE)done);
    t_check(r, "ReadFileEx before close", GetLastError());
    CloseHandle(cli);
    s = SleepEx(5000, TRUE);
    t_check(s == WAIT_IO_COMPLETION && calls == 1 && last_err == ERROR_BROKEN_PIPE, "broken pipe routine", last_err);

    CloseHandle(srv);
    t_out(t_failures ? "pipe_apc: FAILED\n" : "pipe_apc: all passed\n");
    ExitProcess(t_failures != 0);
}
