/* iocp.c - I/O completion ports, overlapped I/O results, cancellation.
 * The port lives in wbcore (NtCreateIoCompletion & co); an OVERLAPPED is
 * the IO_STATUS_BLOCK of the operation (Internal = status, InternalHigh =
 * bytes), and its address is the ApcContext that the port hands back,
 * unless the low bit of hEvent is set.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "k32.h"

typedef struct {
    ULONG_PTR Internal, InternalHigh;
    DWORD     Offset, OffsetHigh;
    HANDLE    hEvent;
} OVERLAPPED;

#define ERROR_IO_INCOMPLETE 996
#define ERROR_IO_PENDING    997
#define ERROR_NOT_FOUND     1168
#define ERROR_HANDLE_EOF    38
#define STATUS_NOT_FOUND    ((NTSTATUS)0xC0000225)

/* event, ApcContext of an overlapped operation */
static HANDLE ov_event(const OVERLAPPED *ov) { return (HANDLE)((ULONG_PTR)ov->hEvent & ~(ULONG_PTR)1); }
static PVOID  ov_ctx(OVERLAPPED *ov)         { return ((ULONG_PTR)ov->hEvent & 1) ? NULL : ov; }

/* ReadFile/WriteFile with an OVERLAPPED (io.c calls these) */
BOOL k32_overlapped_io(HANDLE h, void *buf, DWORD len, LPDWORD done, void *ovp, int is_write)
{
    OVERLAPPED *ov = ovp;
    LARGE_INTEGER off;
    off.QuadPart = (int64_t)(((uint64_t)ov->OffsetHigh << 32) | ov->Offset);
    ov->Internal = (ULONG_PTR)STATUS_PENDING;
    ov->InternalHigh = 0;
    PIO_STATUS_BLOCK iosb = (PIO_STATUS_BLOCK)ov;
    NTSTATUS st = is_write
        ? NtWriteFile(h, ov_event(ov), NULL, ov_ctx(ov), iosb, buf, len, &off, NULL)
        : NtReadFile(h, ov_event(ov), NULL, ov_ctx(ov), iosb, buf, len, &off, NULL);
    if (st == STATUS_PENDING) { SetLastError(ERROR_IO_PENDING); return FALSE; }
    if (done) *done = (DWORD)ov->InternalHigh;
    if (st == STATUS_END_OF_FILE) { SetLastError(ERROR_HANDLE_EOF); return FALSE; }
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

/* ReadFileEx/WriteFileEx: the host queues k32_rw_apc to this thread when
 * the I/O ends (even at once), and the next alertable wait runs it */
typedef void (*k32_io_routine)(DWORD err, DWORD bytes, OVERLAPPED *ov);

static void k32_rw_apc(void *routine, IO_STATUS_BLOCK *iosb, ULONG reserved)
{
    (void)reserved;
    ((k32_io_routine)routine)(RtlNtStatusToDosError(iosb->u.Status), (DWORD)iosb->Information, (OVERLAPPED *)iosb);
}

BOOL k32_io_ex(HANDLE h, void *buf, DWORD len, void *ovp, void *routine, int is_write)
{
    OVERLAPPED *ov = ovp;
    if (!ov || !routine) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    LARGE_INTEGER off;
    off.QuadPart = (int64_t)(((uint64_t)ov->OffsetHigh << 32) | ov->Offset);
    ov->Internal = (ULONG_PTR)STATUS_PENDING;
    ov->InternalHigh = 0;
    PIO_STATUS_BLOCK iosb = (PIO_STATUS_BLOCK)ov;
    NTSTATUS st = is_write
        ? NtWriteFile(h, NULL, (PVOID)k32_rw_apc, routine, iosb, buf, len, &off, NULL)
        : NtReadFile(h, NULL, (PVOID)k32_rw_apc, routine, iosb, buf, len, &off, NULL);
    if (st == STATUS_PENDING || st == STATUS_SUCCESS) { SetLastError(ERROR_SUCCESS); return TRUE; }
    return k32_fail(st);
}

/* ConnectNamedPipe & co with an OVERLAPPED (pipe.c) */
NTSTATUS k32_overlapped_fsctl(HANDLE h, ULONG code, void *ovp)
{
    OVERLAPPED *ov = ovp;
    ov->Internal = (ULONG_PTR)STATUS_PENDING;
    ov->InternalHigh = 0;
    return NtFsControlFile(h, ov_event(ov), NULL, ov_ctx(ov), (PIO_STATUS_BLOCK)ov, code, NULL, 0, NULL, 0);
}

K32 HANDLE CreateIoCompletionPort(HANDLE file, HANDLE existing, ULONG_PTR key, DWORD threads)
{
    HANDLE port = existing;
    NTSTATUS st;
    if (!port) {
        st = NtCreateIoCompletion(&port, 0x1F0003 /* IO_COMPLETION_ALL_ACCESS */, NULL, threads);
        if (!NT_SUCCESS(st)) { k32_fail(st); return NULL; }
    }
    if (file != INVALID_HANDLE_VALUE) {
        struct { HANDLE port; ULONG_PTR key; } info = { port, key };
        IO_STATUS_BLOCK iosb;
        st = NtSetInformationFile(file, &iosb, &info, sizeof info, 30 /* FileCompletionInformation */);
        if (!NT_SUCCESS(st)) {
            if (!existing) NtClose(port);
            k32_fail(st);
            return NULL;
        }
    } else if (existing) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    return port;
}

K32 BOOL GetQueuedCompletionStatus(HANDLE port, LPDWORD bytes, PULONG_PTR key, OVERLAPPED **ov, DWORD ms)
{
    if (!bytes || !key || !ov) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    LARGE_INTEGER t;
    IO_STATUS_BLOCK iosb;
    ULONG_PTR ctx;
    NTSTATUS st = NtRemoveIoCompletion(port, key, &ctx, &iosb, k32_timeout(ms, &t));
    if (st == STATUS_TIMEOUT) { *ov = NULL; SetLastError(WAIT_TIMEOUT); return FALSE; }
    if (!NT_SUCCESS(st)) { *ov = NULL; return k32_fail(st); }
    *ov = (OVERLAPPED *)ctx;
    *bytes = (DWORD)iosb.Information;
    if (!NT_SUCCESS(iosb.u.Status)) return k32_fail(iosb.u.Status);
    return TRUE;
}

/* OVERLAPPED_ENTRY has the layout of FILE_IO_COMPLETION_INFORMATION */
K32 BOOL GetQueuedCompletionStatusEx(HANDLE port, void *entries, ULONG count, PULONG removed, DWORD ms, BOOL alertable)
{
    if (!entries || !count || !removed) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    LARGE_INTEGER t;
    NTSTATUS st = NtRemoveIoCompletionEx(port, entries, count, removed, k32_timeout(ms, &t), (BOOLEAN)alertable);
    if (st == STATUS_TIMEOUT) { *removed = 0; SetLastError(WAIT_TIMEOUT); return FALSE; }
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL PostQueuedCompletionStatus(HANDLE port, DWORD bytes, ULONG_PTR key, OVERLAPPED *ov)
{
    NTSTATUS st = NtSetIoCompletion(port, key, (ULONG_PTR)ov, STATUS_SUCCESS, bytes);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL GetOverlappedResultEx(HANDLE h, OVERLAPPED *ov, LPDWORD bytes, DWORD ms, BOOL alertable)
{
    (void)h; (void)alertable;
    if (!ov) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (__atomic_load_n(&ov->Internal, __ATOMIC_ACQUIRE) == (ULONG_PTR)STATUS_PENDING) {
        if (!ms) { SetLastError(ERROR_IO_INCOMPLETE); return FALSE; }
        HANDLE ev = ov_event(ov);
        LARGE_INTEGER t;
        if (ev) {
            NTSTATUS w = NtWaitForSingleObject(ev, FALSE, k32_timeout(ms, &t));
            if (w == STATUS_TIMEOUT) { SetLastError(WAIT_TIMEOUT); return FALSE; }
        }
        /* no event (file handles are not waitable here) or a racing reset: poll */
        DWORD waited = 0;
        while (__atomic_load_n(&ov->Internal, __ATOMIC_ACQUIRE) == (ULONG_PTR)STATUS_PENDING) {
            if (ms != INFINITE && waited >= ms) { SetLastError(WAIT_TIMEOUT); return FALSE; }
            t.QuadPart = -10000;                     /* 1 ms */
            NtDelayExecution(FALSE, &t);
            waited++;
        }
    }
    if (bytes) *bytes = (DWORD)ov->InternalHigh;
    NTSTATUS st = (NTSTATUS)ov->Internal;
    if (st == STATUS_END_OF_FILE) { SetLastError(ERROR_HANDLE_EOF); return FALSE; }
    if (!NT_SUCCESS(st)) return k32_fail(st);
    return TRUE;
}

K32 BOOL GetOverlappedResult(HANDLE h, OVERLAPPED *ov, LPDWORD bytes, BOOL wait)
{
    return GetOverlappedResultEx(h, ov, bytes, wait ? INFINITE : 0, FALSE);
}

K32 BOOL CancelIo(HANDLE h)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS st = NtCancelIoFile(h, &iosb);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL CancelIoEx(HANDLE h, OVERLAPPED *ov)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS st = NtCancelIoFileEx(h, (PIO_STATUS_BLOCK)ov, &iosb);
    if (st == STATUS_NOT_FOUND) { SetLastError(ERROR_NOT_FOUND); return FALSE; }
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

/* blocking calls wait inside the host, where another thread cannot reach them yet */
K32 BOOL CancelSynchronousIo(HANDLE thread)
{
    (void)thread;
    SetLastError(ERROR_NOT_FOUND);
    return FALSE;
}

K32 BOOL SetFileCompletionNotificationModes(HANDLE h, BYTE flags)
{
    ULONG f = flags;
    IO_STATUS_BLOCK iosb;
    NTSTATUS st = NtSetInformationFile(h, &iosb, &f, sizeof f, 41 /* FileIoCompletionNotificationInformation */);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

#define FSCTL_GET_REPARSE_POINT 0x000900A8
#define ERROR_NOT_A_REPARSE_POINT 4390

K32 BOOL DeviceIoControl(HANDLE h, DWORD code, LPVOID in, DWORD in_len, LPVOID out, DWORD out_len,
                         LPDWORD returned, OVERLAPPED *ov)
{
    if (returned) *returned = 0;
    if (code == FSCTL_GET_REPARSE_POINT) {                     /* no reparse points on Linux files */
        SetLastError(ERROR_NOT_A_REPARSE_POINT);
        return FALSE;
    }
    IO_STATUS_BLOCK local;
    PIO_STATUS_BLOCK iosb = ov ? (PIO_STATUS_BLOCK)ov : &local;
    HANDLE ev = ov ? ov_event(ov) : NULL;
    PVOID ctx = ov ? ov_ctx(ov) : NULL;
    if (ov) { ov->Internal = (ULONG_PTR)STATUS_PENDING; ov->InternalHigh = 0; }
    NTSTATUS st = (code >> 16) == 9                            /* FILE_DEVICE_FILE_SYSTEM */
        ? NtFsControlFile(h, ev, NULL, ctx, iosb, code, in, in_len, out, out_len)
        : NtDeviceIoControlFile(h, ev, NULL, ctx, iosb, code, in, in_len, out, out_len);
    /* without event and ApcContext the host finishes the call before returning */
    if (st == STATUS_PENDING && ov) { SetLastError(ERROR_IO_PENDING); return FALSE; }
    if (returned) *returned = (DWORD)iosb->Information;
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}
