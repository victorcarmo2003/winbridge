/* thread_ctl.c - opening, suspending and inspecting threads; user APCs
 * (phase 9a).
 *
 * Suspension: NtSuspendThread raises the suspend count and, when a running
 * thread goes from 0 to 1, sends it wb_suspend_signal(). The handler
 * (signal.c) records where the thread is and the CONTEXT there; in PE code
 * it parks in the handler, inside a service it parks when the service
 * returns (wb_thread_service_exit, called by dispatch.c). NtResumeThread
 * (thread.c) wakes it through a futex on the suspend count.
 *
 * APCs: queued per thread. An alertable wait or SleepEx returns
 * STATUS_USER_APC when one is pending, and ntdll!NtTestAlert runs them in
 * user mode, one NtWbDequeueApc at a time; kernel32's alertable waits call
 * it before returning WAIT_IO_COMPLETION, which is what a program sees on
 * Windows.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#define _GNU_SOURCE
#include "wbcore.h"
#include "wb/context.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MAXIMUM_SUSPEND_COUNT          127
#define STATUS_SUSPEND_COUNT_EXCEEDED  ((NTSTATUS)0xC000004A)
#define STATUS_THREAD_IS_TERMINATING   ((NTSTATUS)0xC000004B)
#ifndef STATUS_INVALID_CID
#define STATUS_INVALID_CID             ((NTSTATUS)0xC000000B)
#endif
#ifndef STATUS_NO_MORE_ENTRIES
#define STATUS_NO_MORE_ENTRIES         ((NTSTATUS)0x8000001A)
#endif

NTSTATUS wb_NtResumeThread(HANDLE ThreadHandle, PULONG PreviousSuspendCount);

NTSTATUS wb_NtOpenThread(PHANDLE ThreadHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
                         PVOID ClientId)
{
    (void)DesiredAccess; (void)ObjectAttributes;
    if (!ThreadHandle || !ClientId) return STATUS_ACCESS_VIOLATION;
    const CLIENT_ID *cid = ClientId;
    if (cid->UniqueProcess && (uintptr_t)cid->UniqueProcess != (uintptr_t)getpid()) return STATUS_INVALID_CID;
    wb_object *t = wb_thread_find((uint32_t)(uintptr_t)cid->UniqueThread);
    if (!t) return STATUS_INVALID_CID;
    NTSTATUS st = wb_handle_alloc(t, ThreadHandle);
    wb_obj_release(t);
    return st;
}

/* ---------------- suspension ---------------- */

/* a running thread just went from 0 to 1 suspensions: wait until its
 * signal handler reported where it is */
static void stop_thread(wb_object *t)
{
    for (int tries = 0; tries < 2000; tries++) {
        uint32_t req = atomic_fetch_add(&t->u.thread.susp_req, 1) + 1;
        if (syscall(SYS_tgkill, getpid(), (pid_t)t->u.thread.tid, wb_suspend_signal()) != 0) return;   /* gone */
        struct timespec step = { 0, 50 * 1000 * 1000 };
        for (int w = 0; w < 20; w++) {
            uint32_t ack = atomic_load(&t->u.thread.susp_ack);
            if (ack == req || __atomic_load_n(&t->u.thread.exited, __ATOMIC_ACQUIRE)) break;
            syscall(SYS_futex, &t->u.thread.susp_ack, FUTEX_WAIT_PRIVATE, ack, &step, NULL, 0);
        }
        if (atomic_load(&t->u.thread.susp_ack) != req) {
            if (__atomic_load_n(&t->u.thread.exited, __ATOMIC_ACQUIRE)) return;
            continue;
        }
        if (t->u.thread.susp_state != WB_SUSP_HOST) return;
        /* caught between host code and user mode: let it reach one or the other */
        struct timespec nap = { 0, 100 * 1000 };
        nanosleep(&nap, NULL);
        if (!__atomic_load_n(&t->u.thread.suspend_count, __ATOMIC_ACQUIRE)) return;
    }
}

static NTSTATUS suspend(wb_object *t, PULONG prev)
{
    if (t->u.thread.remote) return STATUS_NOT_IMPLEMENTED;    /* main thread of a child process */
    if (!t->u.thread.susp_ctx) {
        void *c = aligned_alloc(16, sizeof(CONTEXT));
        if (!c) return STATUS_NO_MEMORY;
        memset(c, 0, sizeof(CONTEXT));
        pthread_mutex_lock(&wb_disp_lock);
        if (!t->u.thread.susp_ctx) { t->u.thread.susp_ctx = c; c = NULL; }
        pthread_mutex_unlock(&wb_disp_lock);
        free(c);
    }
    pthread_mutex_lock(&wb_disp_lock);
    if (t->u.thread.exited) { pthread_mutex_unlock(&wb_disp_lock); return STATUS_THREAD_IS_TERMINATING; }
    ULONG old = t->u.thread.suspend_count;
    if (old >= MAXIMUM_SUSPEND_COUNT) { pthread_mutex_unlock(&wb_disp_lock); return STATUS_SUSPEND_COUNT_EXCEEDED; }
    __atomic_store_n(&t->u.thread.suspend_count, old + 1, __ATOMIC_RELEASE);
    int self = t == wb_cur_thread;
    int signal_it = old == 0 && !self && t->u.thread.entered;
    if (old == 0 && self && wb_gate_regs) {             /* parks when this service returns */
        wb_context_from_gate(t->u.thread.susp_ctx, wb_gate_regs);
        t->u.thread.susp_state = WB_SUSP_SERVICE;
    } else if (old == 0 && !t->u.thread.entered) {
        t->u.thread.susp_state = WB_SUSP_NONE;          /* not in user mode yet: held at its start */
    }
    pthread_mutex_unlock(&wb_disp_lock);
    if (signal_it) stop_thread(t);
    if (prev) *prev = old;
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtSuspendThread(HANDLE ThreadHandle, PULONG PreviousSuspendCount)
{
    NTSTATUS st;
    wb_object *t = wb_handle_ref(ThreadHandle, WB_OBJ_THREAD, &st);
    if (!t) return st;
    st = suspend(t, PreviousSuspendCount);
    wb_obj_release(t);
    return st;
}

/* NtTerminateProcess(NULL): ExitProcess stops every other thread before the
 * DLL detach notifications, so a detach routine that joins a worker returns
 * at once. Here the others are suspended for good and count as exited
 * (their handles signaled, NtResumeThread no longer wakes them); the process
 * ends with the final NtTerminateProcess anyway. Parked threads hold no host
 * locks: in user mode they park in the signal handler, inside a service when
 * it returns, and a wait stays a wait. */
struct thread_list { wb_object **v; size_t n, cap; };

static void collect_thread(wb_object *t, void *ctx)
{
    struct thread_list *l = ctx;
    if (t == wb_cur_thread || t->u.thread.remote || t->u.thread.exited) return;
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 64;
        wb_object **v = realloc(l->v, cap * sizeof *v);
        if (!v) return;
        l->v = v;
        l->cap = cap;
    }
    wb_obj_ref(t);
    l->v[l->n++] = t;
}

void wb_terminate_other_threads(NTSTATUS code)
{
    struct thread_list l = { 0 };
    pthread_mutex_lock(&wb_disp_lock);
    wb_thread_enum_locked(collect_thread, &l);
    pthread_mutex_unlock(&wb_disp_lock);
    for (size_t i = 0; i < l.n; i++) {
        wb_object *t = l.v[i];
        if (suspend(t, NULL) == STATUS_SUCCESS) {
            pthread_mutex_lock(&wb_disp_lock);
            if (!t->u.thread.exited) {
                t->u.thread.exited = 1;
                t->u.thread.exit_code = code;
                wb_thread_on_exit_locked(t);
            }
            pthread_mutex_unlock(&wb_disp_lock);
        }
        wb_obj_release(t);
    }
    free(l.v);
}

void wb_thread_service_exit(void)
{
    wb_object *t = wb_cur_thread;
    if (!t || t->u.thread.remote || !t->u.thread.entered) return;
    uint32_t n;
    while ((n = __atomic_load_n(&t->u.thread.suspend_count, __ATOMIC_ACQUIRE)) != 0)
        syscall(SYS_futex, &t->u.thread.suspend_count, FUTEX_WAIT_PRIVATE, n, NULL, NULL, 0);
}

/* copy the parts of a CONTEXT that ContextFlags asks for */
static void copy_context(CONTEXT *dst, const CONTEXT *src)
{
    uint32_t f = dst->ContextFlags;
    if ((f & CONTEXT_CONTROL) == CONTEXT_CONTROL) {
        dst->SegCs = src->SegCs; dst->SegSs = src->SegSs; dst->EFlags = src->EFlags;
        dst->Rsp = src->Rsp; dst->Rip = src->Rip;
    }
    if ((f & CONTEXT_INTEGER) == CONTEXT_INTEGER) {
        dst->Rax = src->Rax; dst->Rcx = src->Rcx; dst->Rdx = src->Rdx; dst->Rbx = src->Rbx;
        dst->Rbp = src->Rbp; dst->Rsi = src->Rsi; dst->Rdi = src->Rdi;
        dst->R8 = src->R8; dst->R9 = src->R9; dst->R10 = src->R10; dst->R11 = src->R11;
        dst->R12 = src->R12; dst->R13 = src->R13; dst->R14 = src->R14; dst->R15 = src->R15;
    }
    if ((f & CONTEXT_SEGMENTS) == CONTEXT_SEGMENTS) {
        dst->SegDs = src->SegDs; dst->SegEs = src->SegEs; dst->SegFs = src->SegFs; dst->SegGs = src->SegGs;
    }
    if ((f & CONTEXT_FLOATING_POINT) == CONTEXT_FLOATING_POINT) {
        dst->FltSave = src->FltSave;
        dst->MxCsr = src->MxCsr;
    }
    if ((f & (CONTEXT_AMD64 | 0x10)) == (CONTEXT_AMD64 | 0x10))
        dst->Dr0 = dst->Dr1 = dst->Dr2 = dst->Dr3 = dst->Dr6 = dst->Dr7 = 0;   /* no hardware breakpoints */
}

NTSTATUS wb_NtGetContextThread(HANDLE ThreadHandle, PVOID Context)
{
    if (!Context) return STATUS_ACCESS_VIOLATION;
    NTSTATUS st;
    wb_object *t = wb_handle_ref(ThreadHandle, WB_OBJ_THREAD, &st);
    if (!t) return st;
    CONTEXT *c = aligned_alloc(16, sizeof(CONTEXT));
    if (!c) { wb_obj_release(t); return STATUS_NO_MEMORY; }
    memset(c, 0, sizeof *c);

    if (t == wb_cur_thread) {                           /* the state this call was made with */
        wb_context_from_gate(c, wb_gate_regs);
        st = STATUS_SUCCESS;
    } else if (t->u.thread.remote) {
        st = STATUS_NOT_IMPLEMENTED;
    } else {
        pthread_mutex_lock(&wb_disp_lock);
        int entered = t->u.thread.entered, exited = t->u.thread.exited;
        pthread_mutex_unlock(&wb_disp_lock);
        if (exited) {
            st = STATUS_THREAD_IS_TERMINATING;
        } else if (!entered) {                           /* about to start: RtlUserThreadStart(start, arg) */
            c->ContextFlags = CONTEXT_FULL | CONTEXT_SEGMENTS;
            c->SegCs = 0x33; c->SegSs = c->SegDs = c->SegEs = c->SegGs = 0x2b; c->SegFs = 0x53;
            c->Rip = (uint64_t)(uintptr_t)wb_rtl_user_thread_start;
            c->Rcx = (uint64_t)(uintptr_t)t->u.thread.start;
            c->Rdx = (uint64_t)(uintptr_t)t->u.thread.arg;
            c->EFlags = 0x200;
            c->MxCsr = c->FltSave.MxCsr = 0x1f80;
            st = STATUS_SUCCESS;
        } else {
            st = suspend(t, NULL);                       /* hold it still while reading, as the kernel does */
            if (NT_SUCCESS(st)) {
                int state = t->u.thread.susp_state;
                if (state == WB_SUSP_PE || state == WB_SUSP_SERVICE) memcpy(c, t->u.thread.susp_ctx, sizeof *c);
                else st = STATUS_UNSUCCESSFUL;
                wb_NtResumeThread(ThreadHandle, NULL);
            }
        }
    }
    if (NT_SUCCESS(st)) copy_context((CONTEXT *)Context, c);
    free(c);
    wb_obj_release(t);
    return st;
}

/* ---------------- NtSetInformationThread ---------------- */

enum {
    ThreadPriority_ = 2, ThreadBasePriority_ = 3, ThreadAffinityMask_ = 4, ThreadIdealProcessor_ = 13,
    ThreadPriorityBoost_ = 14, ThreadHideFromDebugger_ = 17, ThreadNameInformation_ = 38,
};

NTSTATUS wb_NtSetInformationThread(HANDLE ThreadHandle, ULONG ThreadInformationClass, PVOID ThreadInformation,
                                   ULONG ThreadInformationLength)
{
    NTSTATUS st;
    wb_object *t = wb_handle_ref(ThreadHandle, WB_OBJ_THREAD, &st);
    if (!t) return st;
    st = STATUS_SUCCESS;
    switch (ThreadInformationClass) {
    case ThreadAffinityMask_: {
        if (ThreadInformationLength != sizeof(ULONG_PTR)) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        if (!ThreadInformation) { st = STATUS_ACCESS_VIOLATION; break; }
        ULONG_PTR mask = *(ULONG_PTR *)ThreadInformation;
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        ULONG_PTR all = cpus >= 64 ? ~0ULL : ((1ULL << cpus) - 1);
        if (!mask || (mask & ~all)) { st = STATUS_INVALID_PARAMETER; break; }
        cpu_set_t set;
        CPU_ZERO(&set);
        for (int i = 0; i < 64; i++) if (mask & (1ULL << i)) CPU_SET(i, &set);
        if (!t->u.thread.remote && sched_setaffinity((pid_t)t->u.thread.tid, sizeof set, &set) != 0)
            st = STATUS_INVALID_PARAMETER;
        break;
    }
    case ThreadNameInformation_: {
        /* the host thread's name (15 bytes of UTF-8), what top and gdb show */
        if (ThreadInformationLength != sizeof(UNICODE_STRING)) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        const UNICODE_STRING *us = ThreadInformation;
        if (!us) { st = STATUS_ACCESS_VIOLATION; break; }
        if (t->u.thread.remote || !us->Length || !us->Buffer) break;
        /* the main thread's name is the process name on Linux: it stays the exe's */
        if (t->u.thread.tid == (uint32_t)getpid()) break;
        char name[16];
        size_t o = 0;
        for (size_t i = 0; i < us->Length / sizeof(WCHAR) && o < 15; i++) {
            WCHAR c = us->Buffer[i];
            if (c < 0x20) continue;
            if (c < 0x80) { name[o++] = (char)c; continue; }
            if (c < 0x800) { if (o + 2 > 15) break; name[o++] = (char)(0xC0 | c >> 6); name[o++] = (char)(0x80 | (c & 0x3F)); continue; }
            if (c >= 0xD800 && c < 0xE000) { name[o++] = '?'; continue; }
            if (o + 3 > 15) break;
            name[o++] = (char)(0xE0 | c >> 12); name[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); name[o++] = (char)(0x80 | (c & 0x3F));
        }
        name[o] = 0;
        char path[64];
        snprintf(path, sizeof path, "/proc/self/task/%u/comm", (unsigned)t->u.thread.tid);
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd >= 0) { if (write(fd, name, o) < 0) { /* the thread already exited */ } close(fd); }
        break;
    }
    case ThreadPriority_: case ThreadBasePriority_: case ThreadIdealProcessor_: case ThreadPriorityBoost_:
    case ThreadHideFromDebugger_:
        break;              /* scheduling hints and debugger metadata: nothing to change on the host */
    default:
        st = STATUS_NOT_IMPLEMENTED;
        break;
    }
    wb_obj_release(t);
    return st;
}

NTSTATUS wb_NtFlushInstructionCache(HANDLE ProcessHandle, PVOID BaseAddress, SIZE_T Length)
{
    (void)ProcessHandle; (void)BaseAddress; (void)Length;
    return STATUS_SUCCESS;                               /* x86-64 keeps instruction caches coherent */
}

/* ---------------- user APCs ---------------- */

void wb_apc_queue_locked(wb_object *thread, void *routine, void *a1, void *a2, void *a3)
{
    struct wb_apc *a = malloc(sizeof *a);
    if (!a) return;
    a->next = NULL;
    a->routine = routine; a->a1 = a1; a->a2 = a2; a->a3 = a3;
    if (thread->u.thread.apc_tail) thread->u.thread.apc_tail->next = a;
    else thread->u.thread.apc_head = a;
    thread->u.thread.apc_tail = a;
    wb_disp_wake_all();
}

/* the completion routine of an I/O (ReadFileEx, NtReadFile with an
 * ApcRoutine) runs on the thread that issued it, at its next alertable wait */
void wb_io_apc(wb_object *thread, void *routine, void *ctx, IO_STATUS_BLOCK *iosb)
{
    if (!thread || !routine) return;
    pthread_mutex_lock(&wb_disp_lock);
    if (!thread->u.thread.exited) wb_apc_queue_locked(thread, routine, ctx, iosb, NULL);
    pthread_mutex_unlock(&wb_disp_lock);
}

int wb_apc_pending_locked(void)
{
    return wb_cur_thread && wb_cur_thread->u.thread.apc_head != NULL;
}

NTSTATUS wb_NtQueueApcThread(HANDLE ThreadHandle, PVOID ApcRoutine, PVOID ApcArgument1, PVOID ApcArgument2,
                             PVOID ApcArgument3)
{
    if (!ApcRoutine) return STATUS_INVALID_PARAMETER;
    NTSTATUS st;
    wb_object *t = wb_handle_ref(ThreadHandle, WB_OBJ_THREAD, &st);
    if (!t) return st;
    pthread_mutex_lock(&wb_disp_lock);
    if (t->u.thread.remote) st = STATUS_NOT_IMPLEMENTED;
    else if (t->u.thread.exited) st = STATUS_THREAD_IS_TERMINATING;
    else wb_apc_queue_locked(t, ApcRoutine, ApcArgument1, ApcArgument2, ApcArgument3);
    pthread_mutex_unlock(&wb_disp_lock);
    wb_obj_release(t);
    return st;
}

/* private: pop the current thread's oldest APC into { routine, a1, a2, a3 } */
NTSTATUS wb_NtWbDequeueApc(PVOID Apc)
{
    if (!Apc) return STATUS_ACCESS_VIOLATION;
    wb_object *t = wb_cur_thread;
    if (!t) return STATUS_NO_MORE_ENTRIES;
    pthread_mutex_lock(&wb_disp_lock);
    struct wb_apc *a = t->u.thread.apc_head;
    if (a) {
        t->u.thread.apc_head = a->next;
        if (!a->next) t->u.thread.apc_tail = NULL;
    }
    pthread_mutex_unlock(&wb_disp_lock);
    if (!a) return STATUS_NO_MORE_ENTRIES;
    void **out = Apc;
    out[0] = a->routine; out[1] = a->a1; out[2] = a->a2; out[3] = a->a3;
    free(a);
    return STATUS_SUCCESS;
}
