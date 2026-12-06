/* thread_ext.c - thread control, user APCs, waitable timers, fibers,
 * Toolhelp snapshots and system/process information (phase 9a).
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "k32.h"
#include "wb/context.h"

#define ERROR_NO_MORE_FILES   18
#define ERROR_NOACCESS        998
#define ERROR_ALREADY_FIBER   1280
#define ERROR_ALREADY_THREAD  1281
#define FILE_MAP_ALL_ACCESS   0xF001F

HANDLE CreateFileMappingW(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect, DWORD max_hi, DWORD max_lo, LPCWSTR name);
LPVOID MapViewOfFile(HANDLE mapping, DWORD access, DWORD off_hi, DWORD off_lo, SIZE_T size);
BOOL   UnmapViewOfFile(LPCVOID base);
DWORD  GetCurrentProcessId(void);
DWORD  GetProcessId(HANDLE h);
BOOL   CloseHandle(HANDLE h);
__attribute__((noreturn)) void ExitThread(DWORD code);

/* ---------------- threads ---------------- */

K32 HANDLE OpenThread(DWORD access, BOOL inherit, DWORD tid)
{
    OBJECT_ATTRIBUTES oa;
    memset(&oa, 0, sizeof oa);
    oa.Length = sizeof oa;
    oa.Attributes = inherit ? OBJ_INHERIT : 0;
    CLIENT_ID cid = { NULL, (HANDLE)(uintptr_t)tid };
    HANDLE h = NULL;
    NTSTATUS st = NtOpenThread(&h, access, &oa, &cid);
    if (!NT_SUCCESS(st)) { k32_fail(st); return NULL; }
    return h;
}

K32 DWORD SuspendThread(HANDLE h)
{
    ULONG prev;
    NTSTATUS st = NtSuspendThread(h, &prev);
    if (!NT_SUCCESS(st)) { k32_fail(st); return (DWORD)-1; }
    return prev;
}

K32 BOOL GetThreadContext(HANDLE h, CONTEXT *ctx)
{
    NTSTATUS st = NtGetContextThread(h, ctx);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

/* No NtSetContextThread yet. mingw-w64 14's winpthreads imports this (async
 * pthread_cancel redirects the target thread), so every DLL built with it, DXVK
 * included, needs the export to load. Nothing on the Studio path calls it; fail
 * the call the way a missing service would instead of pretending it worked. */
K32 BOOL SetThreadContext(HANDLE h, const CONTEXT *ctx)
{
    (void)h; (void)ctx;
    return k32_fail(STATUS_NOT_IMPLEMENTED);
}

#define ThreadAffinityMask 4

K32 DWORD_PTR SetThreadAffinityMask(HANDLE h, DWORD_PTR mask)
{
    THREAD_BASIC_INFORMATION tbi;
    NTSTATUS st = NtQueryInformationThread(h, ThreadBasicInformation, &tbi, sizeof tbi, NULL);
    if (!NT_SUCCESS(st)) { k32_fail(st); return 0; }
    st = NtSetInformationThread(h, ThreadAffinityMask, &mask, sizeof mask);
    if (!NT_SUCCESS(st)) { k32_fail(st); return 0; }
    return tbi.AffinityMask;
}

/* there is no separate overflow area for the stack: report what was asked */
static ULONG stack_guarantee;

K32 BOOL SetThreadStackGuarantee(PULONG size)
{
    if (!size) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ULONG prev = stack_guarantee;
    if (*size > stack_guarantee) stack_guarantee = *size;
    *size = prev;
    return TRUE;
}

#define TEB_DEALLOCATION_STACK 0x1478

K32 void GetCurrentThreadStackLimits(PULONG_PTR low, PULONG_PTR high)
{
    uint8_t *teb = k32_teb();
    ULONG_PTR lo = *(ULONG_PTR *)(teb + TEB_DEALLOCATION_STACK);
    if (!lo) lo = *(ULONG_PTR *)(teb + 0x10);
    *low = lo;
    *high = *(ULONG_PTR *)(teb + 0x08);
}

K32 BOOL FlushInstructionCache(HANDLE process, LPCVOID base, SIZE_T size)
{
    NTSTATUS st = NtFlushInstructionCache(process, (PVOID)base, size);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL PrefetchVirtualMemory(HANDLE process, ULONG_PTR count, PVOID entries, ULONG flags)
{
    (void)process; (void)count; (void)entries; (void)flags;
    return TRUE;                                   /* a hint; the host pages on demand */
}

K32 void DebugBreak(void)
{
    __asm__ volatile("int3");
}

/* ---------------- user APCs ---------------- */

K32 DWORD QueueUserAPC(PVOID fn, HANDLE thread, ULONG_PTR data)
{
    NTSTATUS st = NtQueueApcThread(thread, fn, (PVOID)data, NULL, NULL);
    if (!NT_SUCCESS(st)) { k32_fail(st); return 0; }
    return 1;
}

/* ---------------- waitable timers ---------------- */

#define CREATE_WAITABLE_TIMER_MANUAL_RESET 1
#define TIMER_ALL_ACCESS 0x1F0003

static HANDLE timer_create(LPSECURITY_ATTRIBUTES sa, LPCWSTR name, BOOL manual, DWORD access)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    memset(&oa, 0, sizeof oa);
    oa.Length = sizeof oa;
    oa.Attributes = (sa && sa->bInheritHandle) ? OBJ_INHERIT : 0;
    if (name) { RtlInitUnicodeString(&us, name); oa.ObjectName = &us; }
    HANDLE h = NULL;
    NTSTATUS st = NtCreateTimer(&h, access, &oa, manual ? 0 : 1);
    if (!NT_SUCCESS(st)) { k32_fail(st); return NULL; }
    SetLastError(0);
    return h;
}

K32 HANDLE CreateWaitableTimerW(LPSECURITY_ATTRIBUTES sa, BOOL manual, LPCWSTR name)
{
    return timer_create(sa, name, manual, TIMER_ALL_ACCESS);
}

K32 HANDLE CreateWaitableTimerA(LPSECURITY_ATTRIBUTES sa, BOOL manual, LPCSTR name)
{
    WCHAR *w = name ? k32_a_to_w(name) : NULL;
    HANDLE h = timer_create(sa, w, manual, TIMER_ALL_ACCESS);
    if (w) k32_free(w);
    return h;
}

K32 HANDLE CreateWaitableTimerExW(LPSECURITY_ATTRIBUTES sa, LPCWSTR name, DWORD flags, DWORD access)
{
    return timer_create(sa, name, (flags & CREATE_WAITABLE_TIMER_MANUAL_RESET) != 0, access);
}

K32 HANDLE OpenWaitableTimerW(DWORD access, BOOL inherit, LPCWSTR name)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    memset(&oa, 0, sizeof oa);
    oa.Length = sizeof oa;
    oa.Attributes = inherit ? OBJ_INHERIT : 0;
    if (name) { RtlInitUnicodeString(&us, name); oa.ObjectName = &us; }
    HANDLE h = NULL;
    NTSTATUS st = NtOpenTimer(&h, access, &oa);
    if (!NT_SUCCESS(st)) { k32_fail(st); return NULL; }
    return h;
}

K32 BOOL SetWaitableTimerEx(HANDLE h, const LARGE_INTEGER *due, LONG period, PVOID fn, LPVOID arg,
                            PVOID wake_context, ULONG tolerable_delay)
{
    (void)wake_context; (void)tolerable_delay;
    if (!due) { SetLastError(ERROR_NOACCESS); return FALSE; }
    LARGE_INTEGER d = *due;
    NTSTATUS st = NtSetTimer(h, &d, fn, arg, FALSE, period, NULL);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, PVOID fn, LPVOID arg, BOOL resume)
{
    (void)resume;
    return SetWaitableTimerEx(h, due, period, fn, arg, NULL, 0);
}

K32 BOOL CancelWaitableTimer(HANDLE h)
{
    NTSTATUS st = NtCancelTimer(h, NULL);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

/* ---------------- fibers ----------------
 * A fiber is a saved stack pointer; switching pushes the nonvolatile
 * registers of the Windows x64 ABI (rbx, rbp, rdi, rsi, r12-r15,
 * xmm6-xmm15) on the old stack and pops them from the new one. The TEB's
 * stack bounds and FiberData (gs:0x20, read by GetCurrentFiber) follow. */

typedef void (__stdcall *FIBER_START)(LPVOID);

typedef struct {
    LPVOID      param;               /* first: GetFiberData() reads *(void **)GetCurrentFiber() */
    ULONG_PTR   stack_base, stack_limit, dealloc;
    uint64_t    rsp;
    FIBER_START start;
    void       *stack_alloc;
    SIZE_T      stack_size;
    BOOL        from_thread;
} k32_fiber;

#define TEB_FIBER_DATA 0x20

void k32_fiber_switch(uint64_t *save_rsp, uint64_t new_rsp);
void k32_fiber_thunk(void);

__asm__(
    ".globl k32_fiber_switch\n"
    "k32_fiber_switch:\n"
    "    push %rbx\n push %rbp\n push %rdi\n push %rsi\n"
    "    push %r12\n push %r13\n push %r14\n push %r15\n"
    "    sub $168, %rsp\n"
    "    movdqu %xmm6, 0(%rsp)\n   movdqu %xmm7, 16(%rsp)\n  movdqu %xmm8, 32(%rsp)\n"
    "    movdqu %xmm9, 48(%rsp)\n  movdqu %xmm10, 64(%rsp)\n movdqu %xmm11, 80(%rsp)\n"
    "    movdqu %xmm12, 96(%rsp)\n movdqu %xmm13, 112(%rsp)\n movdqu %xmm14, 128(%rsp)\n"
    "    movdqu %xmm15, 144(%rsp)\n"
    "    mov %rsp, (%rcx)\n"
    "    mov %rdx, %rsp\n"
    "    movdqu 0(%rsp), %xmm6\n   movdqu 16(%rsp), %xmm7\n  movdqu 32(%rsp), %xmm8\n"
    "    movdqu 48(%rsp), %xmm9\n  movdqu 64(%rsp), %xmm10\n movdqu 80(%rsp), %xmm11\n"
    "    movdqu 96(%rsp), %xmm12\n movdqu 112(%rsp), %xmm13\n movdqu 128(%rsp), %xmm14\n"
    "    movdqu 144(%rsp), %xmm15\n"
    "    add $168, %rsp\n"
    "    pop %r15\n pop %r14\n pop %r13\n pop %r12\n"
    "    pop %rsi\n pop %rdi\n pop %rbp\n pop %rbx\n"
    "    ret\n"
    ".globl k32_fiber_thunk\n"
    "k32_fiber_thunk:\n"
    "    and $-16, %rsp\n"
    "    sub $32, %rsp\n"
    "    call k32_fiber_main\n"
    "    ud2\n");

static inline k32_fiber *cur_fiber(void) { return *(k32_fiber **)(k32_teb() + TEB_FIBER_DATA); }
static inline void set_cur_fiber(k32_fiber *f) { *(k32_fiber **)(k32_teb() + TEB_FIBER_DATA) = f; }

__attribute__((used, noreturn)) void k32_fiber_main(void)
{
    k32_fiber *f = cur_fiber();
    f->start(f->param);
    ExitThread(0);                                 /* a fiber routine that returns ends the thread */
}

K32 LPVOID ConvertThreadToFiberEx(LPVOID param, DWORD flags)
{
    (void)flags;
    k32_fiber *f = cur_fiber();
    if (f && f != (k32_fiber *)(uintptr_t)0x1E00) {   /* 0x1E00: Windows' "no fiber" marker */
        SetLastError(ERROR_ALREADY_FIBER);
        return NULL;
    }
    f = k32_alloc(sizeof *f);
    if (!f) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    memset(f, 0, sizeof *f);
    uint8_t *teb = k32_teb();
    f->param = param;
    f->stack_base = *(ULONG_PTR *)(teb + 0x08);
    f->stack_limit = *(ULONG_PTR *)(teb + 0x10);
    f->dealloc = *(ULONG_PTR *)(teb + TEB_DEALLOCATION_STACK);
    f->from_thread = TRUE;
    set_cur_fiber(f);
    return f;
}

K32 LPVOID ConvertThreadToFiber(LPVOID param) { return ConvertThreadToFiberEx(param, 0); }

K32 BOOL ConvertFiberToThread(void)
{
    k32_fiber *f = cur_fiber();
    if (!f || !f->from_thread) { SetLastError(ERROR_ALREADY_THREAD); return FALSE; }
    set_cur_fiber(NULL);
    k32_free(f);
    return TRUE;
}

K32 LPVOID CreateFiberEx(SIZE_T commit, SIZE_T reserve, DWORD flags, PVOID start, LPVOID param)
{
    (void)commit; (void)flags;
    SIZE_T size = reserve ? reserve : 1024 * 1024;
    size = (size + 0xFFFF) & ~(SIZE_T)0xFFFF;
    k32_fiber *f = k32_alloc(sizeof *f);
    if (!f) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    memset(f, 0, sizeof *f);
    PVOID base = NULL;
    NTSTATUS st = NtAllocateVirtualMemory(NtCurrentProcess(), &base, 0, &size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!NT_SUCCESS(st)) { k32_free(f); k32_fail(st); return NULL; }
    f->param = param;
    f->start = (FIBER_START)start;
    f->stack_alloc = base;
    f->stack_size = size;
    f->dealloc = (ULONG_PTR)base;
    f->stack_limit = (ULONG_PTR)base;
    f->stack_base = (ULONG_PTR)base + size;
    /* initial frame, as k32_fiber_switch leaves it: xmm area, 8 registers, return address */
    uint64_t *sp = (uint64_t *)(f->stack_base - 64);
    *--sp = (uint64_t)(uintptr_t)k32_fiber_thunk;
    for (int i = 0; i < 8; i++) *--sp = 0;
    sp = (uint64_t *)((uint8_t *)sp - 168);
    memset(sp, 0, 168);
    f->rsp = (uint64_t)(uintptr_t)sp;
    return f;
}

K32 LPVOID CreateFiber(SIZE_T stack, PVOID start, LPVOID param)
{
    return CreateFiberEx(stack, 0, 0, start, param);
}

K32 void DeleteFiber(LPVOID fiber)
{
    k32_fiber *f = fiber;
    if (!f) return;
    if (f == cur_fiber()) ExitThread(1);           /* deleting the running fiber ends the thread */
    if (f->stack_alloc) {
        SIZE_T zero = 0;
        PVOID base = f->stack_alloc;
        NtFreeVirtualMemory(NtCurrentProcess(), &base, &zero, MEM_RELEASE);
    }
    k32_free(f);
}

K32 void SwitchToFiber(LPVOID fiber)
{
    k32_fiber *to = fiber, *from = cur_fiber();
    if (!to || to == from || !from) return;
    uint8_t *teb = k32_teb();
    from->stack_base = *(ULONG_PTR *)(teb + 0x08);
    from->stack_limit = *(ULONG_PTR *)(teb + 0x10);
    from->dealloc = *(ULONG_PTR *)(teb + TEB_DEALLOCATION_STACK);
    *(ULONG_PTR *)(teb + 0x08) = to->stack_base;
    *(ULONG_PTR *)(teb + 0x10) = to->stack_limit;
    *(ULONG_PTR *)(teb + TEB_DEALLOCATION_STACK) = to->dealloc;
    set_cur_fiber(to);
    k32_fiber_switch(&from->rsp, to->rsp);
}

/* ---------------- system information ---------------- */

typedef struct {
    ULONG_PTR ProcessorMask;
    int       Relationship;
    union { BYTE Flags; DWORD NodeNumber; struct { BYTE Level, Associativity; WORD LineSize; DWORD Size; int Type; } Cache; ULONGLONG Reserved[2]; } u;
} SYSTEM_LOGICAL_PROCESSOR_INFORMATION;

K32 BOOL GetLogicalProcessorInformation(SYSTEM_LOGICAL_PROCESSOR_INFORMATION *buf, PDWORD len)
{
    if (!len) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    ULONG need = 0;
    NTSTATUS st = NtQuerySystemInformation(SystemLogicalProcessorInformation, buf, *len, &need);
    if (st == STATUS_INFO_LENGTH_MISMATCH) {
        *len = need;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    if (!NT_SUCCESS(st)) return k32_fail(st);
    *len = need;
    return TRUE;
}

static DWORD processor_count(void)
{
    SYSTEM_BASIC_INFORMATION b;
    if (!NT_SUCCESS(NtQuerySystemInformation(SystemBasicInformation, &b, sizeof b, NULL))) return 1;
    return b.NumberOfProcessors ? b.NumberOfProcessors : 1;
}

#define ALL_PROCESSOR_GROUPS 0xFFFF

K32 DWORD GetActiveProcessorCount(WORD group)
{
    if (group != 0 && group != ALL_PROCESSOR_GROUPS) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    return processor_count();
}

K32 DWORD GetMaximumProcessorCount(WORD group) { return GetActiveProcessorCount(group); }
K32 WORD  GetActiveProcessorGroupCount(void)   { return 1; }
K32 WORD  GetMaximumProcessorGroupCount(void)  { return 1; }

/* this process, from SystemProcessInformation (heap; free with k32_free) */
static uint8_t *self_process_info(void)
{
    ULONG size = 0x1000;
    for (int tries = 0; tries < 8; tries++) {
        uint8_t *buf = k32_alloc(size);
        if (!buf) return NULL;
        ULONG need = 0;
        NTSTATUS st = NtQuerySystemInformation(SystemProcessInformation, buf, size, &need);
        if (NT_SUCCESS(st)) return buf;
        k32_free(buf);
        if (st != STATUS_INFO_LENGTH_MISMATCH) return NULL;
        size = need > size ? need + 0x400 : size * 2;
    }
    return NULL;
}

/* offsets in SYSTEM_PROCESS_INFORMATION */
#define SPI_THREADS        0x04
#define SPI_IMAGE_NAME     0x38
#define SPI_PID            0x50
#define SPI_PARENT_PID     0x58
#define SPI_HANDLES        0x60
#define SPI_PEAK_VSIZE     0x70
#define SPI_VSIZE          0x78
#define SPI_PAGE_FAULTS    0x80
#define SPI_PEAK_WS        0x88
#define SPI_WS             0x90
#define SPI_PAGEFILE       0xB8
#define SPI_PEAK_PAGEFILE  0xC0
#define SPI_PRIVATE        0xC8
#define SPI_SIZE           0x100
#define STI_SIZE           0x50

typedef struct {
    DWORD     dwLength, dwMemoryLoad;
    ULONGLONG ullTotalPhys, ullAvailPhys, ullTotalPageFile, ullAvailPageFile;
    ULONGLONG ullTotalVirtual, ullAvailVirtual, ullAvailExtendedVirtual;
} MEMORYSTATUSEX;

K32 BOOL GlobalMemoryStatusEx(MEMORYSTATUSEX *m)
{
    if (!m || m->dwLength != sizeof *m) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    WB_MEMORY_INFORMATION mi;
    NTSTATUS st = NtQuerySystemInformation(SystemWbMemoryInformation, &mi, sizeof mi, NULL);
    if (!NT_SUCCESS(st)) return k32_fail(st);
    SYSTEM_BASIC_INFORMATION b;
    memset(&b, 0, sizeof b);
    NtQuerySystemInformation(SystemBasicInformation, &b, sizeof b, NULL);
    m->ullTotalPhys = mi.TotalPhys;
    m->ullAvailPhys = mi.AvailPhys;
    m->ullTotalPageFile = mi.TotalCommit;
    m->ullAvailPageFile = mi.AvailCommit;
    m->dwMemoryLoad = mi.TotalPhys ? (DWORD)((mi.TotalPhys - mi.AvailPhys) * 100 / mi.TotalPhys) : 0;
    m->ullTotalVirtual = (ULONGLONG)b.MaximumUserModeAddress - b.MinimumUserModeAddress + 1;
    ULONGLONG used = 0;
    uint8_t *p = self_process_info();
    if (p) { used = *(uint64_t *)(p + SPI_VSIZE); k32_free(p); }
    m->ullAvailVirtual = used < m->ullTotalVirtual ? m->ullTotalVirtual - used : 0;
    m->ullAvailExtendedVirtual = 0;
    return TRUE;
}

K32 BOOL GetPhysicallyInstalledSystemMemory(ULONGLONG *kb)
{
    if (!kb) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    WB_MEMORY_INFORMATION mi;
    NTSTATUS st = NtQuerySystemInformation(SystemWbMemoryInformation, &mi, sizeof mi, NULL);
    if (!NT_SUCCESS(st)) return k32_fail(st);
    *kb = mi.TotalPhys / 1024;
    return TRUE;
}

typedef struct {
    BYTE  ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag;
    DWORD BatteryLifeTime, BatteryFullLifeTime;
} SYSTEM_POWER_STATUS;

K32 BOOL GetSystemPowerStatus(SYSTEM_POWER_STATUS *s)
{
    if (!s) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    s->ACLineStatus = 1;                           /* online, no battery: a desktop */
    s->BatteryFlag = 128;
    s->BatteryLifePercent = 255;
    s->SystemStatusFlag = 0;
    s->BatteryLifeTime = s->BatteryFullLifeTime = (DWORD)-1;
    return TRUE;
}

/* ---------------- psapi (K32*) ---------------- */

typedef struct {
    DWORD  cb, PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage;
    SIZE_T PrivateUsage;                           /* PROCESS_MEMORY_COUNTERS_EX */
} PROCESS_MEMORY_COUNTERS_EX;

static BOOL is_self(HANDLE process)
{
    return process == NtCurrentProcess() || GetProcessId(process) == GetCurrentProcessId();
}

K32 BOOL K32GetProcessMemoryInfo(HANDLE process, PROCESS_MEMORY_COUNTERS_EX *pmc, DWORD cb)
{
    if (!pmc || cb < 72) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (!is_self(process)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    uint8_t *p = self_process_info();
    if (!p) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    PROCESS_MEMORY_COUNTERS_EX c;
    memset(&c, 0, sizeof c);
    c.cb = cb >= sizeof c ? (DWORD)sizeof c : 72;
    c.PageFaultCount = *(uint32_t *)(p + SPI_PAGE_FAULTS);
    c.PeakWorkingSetSize = *(uint64_t *)(p + SPI_PEAK_WS);
    c.WorkingSetSize = *(uint64_t *)(p + SPI_WS);
    c.PagefileUsage = *(uint64_t *)(p + SPI_PAGEFILE);
    c.PeakPagefileUsage = *(uint64_t *)(p + SPI_PEAK_PAGEFILE);
    c.PrivateUsage = *(uint64_t *)(p + SPI_PRIVATE);
    k32_free(p);
    memcpy(pmc, &c, c.cb);
    return TRUE;
}

DWORD GetModuleFileNameW(HMODULE m, LPWSTR buf, DWORD size);

/* the exe of another WinBridge process ("Z:\...") through
 * NtQueryInformationProcess(ProcessImageFileNameWin32); 0 if not visible */
DWORD k32_other_image(HANDLE process, WCHAR *out, DWORD cap)
{
    union { UNICODE_STRING u; uint8_t raw[sizeof(UNICODE_STRING) + 1040 * sizeof(WCHAR)]; } b;
    ULONG got = 0;
    NTSTATUS st = NtQueryInformationProcess(process, 43 /* ProcessImageFileNameWin32 */, &b, sizeof b, &got);
    if (!NT_SUCCESS(st)) { SetLastError(st == STATUS_PROCESS_IS_TERMINATING ? ERROR_INVALID_HANDLE : ERROR_ACCESS_DENIED); return 0; }
    DWORD n = b.u.Length / sizeof(WCHAR);
    if (n + 1 > cap) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(out, b.u.Buffer, n * sizeof(WCHAR));
    out[n] = 0;
    return n;
}

K32 DWORD K32GetModuleFileNameExW(HANDLE process, HMODULE module, LPWSTR buf, DWORD size)
{
    if (is_self(process)) return GetModuleFileNameW(module, buf, size);
    if (module) { SetLastError(ERROR_ACCESS_DENIED); return 0; }   /* other modules of other processes: not visible */
    WCHAR w[1040];
    DWORD n = k32_other_image(process, w, 1040);
    if (!n || !size) return 0;
    if (n >= size) n = size - 1;                                  /* truncates like the real one */
    memcpy(buf, w, n * sizeof(WCHAR));
    buf[n] = 0;
    return n;
}

K32 DWORD K32GetModuleFileNameExA(HANDLE process, HMODULE module, LPSTR buf, DWORD size)
{
    WCHAR w[1024];
    DWORD n = K32GetModuleFileNameExW(process, module, w, 1024);
    if (!n || !size) return 0;
    int got = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, buf, (int)size - 1, NULL, NULL);
    if (got < 0) got = 0;
    buf[got] = 0;
    return (DWORD)got;
}

/* "C:\x" -> "\Device\HarddiskVolumeN\x", N = drive index + 1 (C: is 3, as usual) */
DWORD k32_nt_device_path(const WCHAR *dos, WCHAR *out, DWORD cap)
{
    static const WCHAR pre[] = u"\\Device\\HarddiskVolume";
    DWORD n = 0;
    if (!(dos[0] && dos[1] == ':')) return 0;
    WCHAR drive = dos[0] & ~0x20;
    for (const WCHAR *s = pre; *s && n < cap; s++) out[n++] = *s;
    unsigned idx = (unsigned)(drive - 'A') + 1;
    if (idx >= 10 && n < cap) out[n++] = (WCHAR)('0' + idx / 10);
    if (n < cap) out[n++] = (WCHAR)('0' + idx % 10);
    for (const WCHAR *s = dos + 2; *s && n < cap; s++) out[n++] = *s;
    if (n >= cap) return 0;
    out[n] = 0;
    return n;
}

K32 DWORD K32GetProcessImageFileNameW(HANDLE process, LPWSTR buf, DWORD size)
{
    WCHAR dos[600], nt[640];
    if (is_self(process)) {
        if (!GetModuleFileNameW(NULL, dos, 600)) return 0;
    } else if (!k32_other_image(process, dos, 600)) {
        return 0;
    }
    DWORD n = k32_nt_device_path(dos, nt, 640);
    if (!n) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    if (n + 1 > size) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(buf, nt, (n + 1) * sizeof(WCHAR));
    return n;
}

K32 DWORD K32GetProcessImageFileNameA(HANDLE process, LPSTR buf, DWORD size)
{
    WCHAR w[640];
    DWORD n = K32GetProcessImageFileNameW(process, w, 640);
    if (!n) return 0;
    int need = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, NULL, 0, NULL, NULL);
    if ((DWORD)need + 1 > size) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    WideCharToMultiByte(CP_UTF8, 0, w, (int)n, buf, need, NULL, NULL);
    buf[need] = 0;
    return (DWORD)need;
}

/* ---------------- Toolhelp ----------------
 * The snapshot lives in an anonymous file mapping (as on Windows), so
 * CloseHandle frees it. Only this process is visible. */

#define TH32CS_SNAPHEAPLIST 0x1
#define TH32CS_SNAPPROCESS  0x2
#define TH32CS_SNAPTHREAD   0x4
#define TH32CS_SNAPMODULE   0x8

typedef struct {
    DWORD  dwSize, cntUsage, th32ProcessID;
    ULONG_PTR th32DefaultHeapID;
    DWORD  th32ModuleID, cntThreads, th32ParentProcessID;
    LONG   pcPriClassBase;
    DWORD  dwFlags;
    WCHAR  szExeFile[260];
} PROCESSENTRY32W;

typedef struct {
    DWORD  dwSize, cntUsage, th32ProcessID;
    ULONG_PTR th32DefaultHeapID;
    DWORD  th32ModuleID, cntThreads, th32ParentProcessID;
    LONG   pcPriClassBase;
    DWORD  dwFlags;
    char   szExeFile[260];
} PROCESSENTRY32;

typedef struct {
    DWORD dwSize, cntUsage, th32ThreadID, th32OwnerProcessID;
    LONG  tpBasePri, tpDeltaPri;
    DWORD dwFlags;
} THREADENTRY32;

/* this process first, then the other WinBridge processes SystemProcessInformation lists */
#define SNAP_MAX_PROCS 65
typedef struct {
    DWORD nproc, nthread, proc_pos, thread_pos;
    PROCESSENTRY32W proc[SNAP_MAX_PROCS];
    THREADENTRY32   threads[];
} snapshot;

K32 HANDLE CreateToolhelp32Snapshot(DWORD flags, DWORD pid)
{
    (void)pid;                                     /* modules/heaps of other processes: not visible */
    uint8_t *p = self_process_info();
    if (!p) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return INVALID_HANDLE_VALUE; }
    DWORD nthreads = (flags & TH32CS_SNAPTHREAD) ? *(uint32_t *)(p + SPI_THREADS) : 0;
    DWORD size = (DWORD)(sizeof(snapshot) + nthreads * sizeof(THREADENTRY32));
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, size, NULL);
    if (!map) { k32_free(p); return INVALID_HANDLE_VALUE; }
    snapshot *s = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!s) { k32_free(p); CloseHandle(map); return INVALID_HANDLE_VALUE; }
    memset(s, 0, size);
    if (flags & TH32CS_SNAPPROCESS) {
        uint8_t *q = p;
        for (;;) {
            PROCESSENTRY32W *e = &s->proc[s->nproc++];
            e->dwSize = sizeof *e;
            e->th32ProcessID = (DWORD)*(uint64_t *)(q + SPI_PID);
            e->th32ParentProcessID = (DWORD)*(uint64_t *)(q + SPI_PARENT_PID);
            e->cntThreads = *(uint32_t *)(q + SPI_THREADS);
            if (!e->cntThreads) e->cntThreads = 1;       /* other processes: threads not listed */
            e->pcPriClassBase = 8;
            UNICODE_STRING *name = (UNICODE_STRING *)(q + SPI_IMAGE_NAME);
            DWORD n = name->Length / 2;
            if (n > 259) n = 259;
            if (n) memcpy(e->szExeFile, name->Buffer, n * sizeof(WCHAR));
            e->szExeFile[n] = 0;
            uint32_t next = *(uint32_t *)q;              /* NextEntryOffset */
            if (!next || s->nproc >= SNAP_MAX_PROCS) break;
            q += next;
        }
    }
    for (DWORD i = 0; i < nthreads; i++) {
        uint8_t *t = p + SPI_SIZE + (size_t)i * STI_SIZE;
        THREADENTRY32 *e = &s->threads[i];
        e->dwSize = sizeof *e;
        e->th32OwnerProcessID = (DWORD)*(uint64_t *)(t + 0x28);    /* ClientId.UniqueProcess */
        e->th32ThreadID = (DWORD)*(uint64_t *)(t + 0x30);          /* ClientId.UniqueThread */
        e->tpBasePri = 8;
    }
    s->nthread = nthreads;
    k32_free(p);
    UnmapViewOfFile(s);
    return map;
}

static snapshot *snap_map(HANDLE h)
{
    snapshot *s = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!s) SetLastError(ERROR_INVALID_HANDLE);
    return s;
}

static BOOL proc_entry(HANDLE h, PROCESSENTRY32W *out, int first)
{
    if (!out || out->dwSize < sizeof *out) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    snapshot *s = snap_map(h);
    if (!s) return FALSE;
    if (first) s->proc_pos = 0;
    BOOL ok = s->proc_pos < s->nproc;
    if (ok) { DWORD sz = out->dwSize; *out = s->proc[s->proc_pos++]; out->dwSize = sz; }
    UnmapViewOfFile(s);
    if (!ok) SetLastError(ERROR_NO_MORE_FILES);
    return ok;
}

K32 BOOL Process32FirstW(HANDLE h, PROCESSENTRY32W *e) { return proc_entry(h, e, 1); }
K32 BOOL Process32NextW(HANDLE h, PROCESSENTRY32W *e)  { return proc_entry(h, e, 0); }

static BOOL proc_entry_a(HANDLE h, PROCESSENTRY32 *out, int first)
{
    if (!out || out->dwSize < sizeof *out) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    PROCESSENTRY32W w;
    w.dwSize = sizeof w;
    if (!proc_entry(h, &w, first)) return FALSE;
    DWORD sz = out->dwSize;
    memcpy(out, &w, __builtin_offsetof(PROCESSENTRY32, szExeFile));
    out->dwSize = sz;
    int n = WideCharToMultiByte(CP_UTF8, 0, w.szExeFile, -1, out->szExeFile, 260, NULL, NULL);
    if (n <= 0) out->szExeFile[0] = 0;
    return TRUE;
}

K32 BOOL Process32First(HANDLE h, PROCESSENTRY32 *e) { return proc_entry_a(h, e, 1); }
K32 BOOL Process32Next(HANDLE h, PROCESSENTRY32 *e)  { return proc_entry_a(h, e, 0); }

static BOOL thread_entry(HANDLE h, THREADENTRY32 *out, int first)
{
    if (!out || out->dwSize < sizeof *out) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    snapshot *s = snap_map(h);
    if (!s) return FALSE;
    if (first) s->thread_pos = 0;
    BOOL ok = s->thread_pos < s->nthread;
    if (ok) { DWORD sz = out->dwSize; *out = s->threads[s->thread_pos++]; out->dwSize = sz; }
    UnmapViewOfFile(s);
    if (!ok) SetLastError(ERROR_NO_MORE_FILES);
    return ok;
}

K32 BOOL Thread32First(HANDLE h, THREADENTRY32 *e) { return thread_entry(h, e, 1); }
K32 BOOL Thread32Next(HANDLE h, THREADENTRY32 *e)  { return thread_entry(h, e, 0); }

/* ---------------- misc ---------------- */

K32 int MulDiv(int a, int b, int c)
{
    if (!c) return -1;
    int64_t p = (int64_t)a * b;
    int neg = (p < 0) != (c < 0);
    uint64_t up = p < 0 ? (uint64_t)-p : (uint64_t)p, uc = c < 0 ? (uint64_t)-(int64_t)c : (uint64_t)c;
    uint64_t q = (up + uc / 2) / uc;              /* round half away from zero */
    if (q > 0x7FFFFFFFu + (uint64_t)neg) return -1;
    return neg ? (int)-(int64_t)q : (int)q;
}

K32 BOOL SetSearchPathMode(DWORD flags)
{
    (void)flags;
    return TRUE;
}

/* ---------------- other processes' memory ---------------- */

K32 BOOL ReadProcessMemory(HANDLE process, LPCVOID base, LPVOID buf, SIZE_T size, SIZE_T *done)
{
    SIZE_T n = 0;
    NTSTATUS st = NtReadVirtualMemory(process, (PVOID)base, buf, size, &n);
    if (done) *done = n;
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL WriteProcessMemory(HANDLE process, LPVOID base, LPCVOID buf, SIZE_T size, SIZE_T *done)
{
    SIZE_T n = 0;
    NTSTATUS st = NtWriteVirtualMemory(process, base, (PVOID)buf, size, &n);
    if (done) *done = n;
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 SIZE_T VirtualQueryEx(HANDLE process, LPCVOID addr, PMEMORY_BASIC_INFORMATION info, SIZE_T len)
{
    SIZE_T ret = 0;
    NTSTATUS st = NtQueryVirtualMemory(process, (PVOID)addr, MemoryBasicInformation, info, len, &ret);
    if (!NT_SUCCESS(st)) { k32_fail(st); return 0; }
    return ret;
}

/* no WOW64: every thread is a 64-bit one */
K32 BOOL Wow64GetThreadContext(HANDLE thread, void *ctx)
{
    (void)thread; (void)ctx;
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}

static DWORD shutdown_level = 0x280, shutdown_flags;

K32 BOOL SetProcessShutdownParameters(DWORD level, DWORD flags)
{
    if (level > 0x4FF) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    shutdown_level = level;
    shutdown_flags = flags;
    return TRUE;
}

K32 BOOL GetProcessShutdownParameters(DWORD *level, DWORD *flags)
{
    if (!level || !flags) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *level = shutdown_level;
    *flags = shutdown_flags;
    return TRUE;
}
