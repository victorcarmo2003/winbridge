/* wbcore.h - internal interfaces of the user-space NT "kernel".
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef WB_WBCORE_H
#define WB_WBCORE_H

#include "wb/nttypes.h"
#include "ntsvc_impl.h"   /* generated: wb_Nt* prototypes */

#include <pthread.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <time.h>

/* ---------------- objects ---------------- */

typedef enum {
    WB_OBJ_FILE = 1,
    WB_OBJ_EVENT,
    WB_OBJ_MUTANT,
    WB_OBJ_SEMAPHORE,
    WB_OBJ_THREAD,
    WB_OBJ_SECTION,
    WB_OBJ_KEY,
    WB_OBJ_PROCESS,
    WB_OBJ_IOCP,
    WB_OBJ_TIMER,
    WB_OBJ_JOB,
} wb_obj_type;

struct wb_sock;
struct wb_iocp_pkt;
struct wb_apc;

typedef struct wb_object wb_object;

typedef struct {
    pthread_t   pt;
    uint32_t    tid;
    int         started;
    int         released;   /* the creator is back from NtCreateThreadEx */
    int         exited;
    NTSTATUS    exit_code;
    uint32_t    suspend_count;
    void       *teb;
    void       *start;
    void       *arg;
    size_t      stack_size;
    jmp_buf     exit_jmp;     /* NtTerminateThread(self) unwinds to here */
    wb_object  *remote;       /* main thread of a child process (process object) */
    wb_object  *next_live;    /* list of running threads of this process (thread.c) */
    int         entered;      /* between entering user mode and its return (thread.c) */
    struct wb_apc *apc_head, *apc_tail;   /* queued user APCs (wb_disp_lock) */
    /* suspension of a running thread (thread.c, signal.c) */
    _Atomic uint32_t susp_req, susp_ack;  /* request / acknowledge sequence numbers */
    int         susp_state;   /* WB_SUSP_*: where the signal found the thread */
    void       *susp_ctx;     /* CONTEXT captured there (malloc'd by the suspender) */
} wb_thread_state;

enum { WB_SUSP_NONE, WB_SUSP_PE, WB_SUSP_SERVICE, WB_SUSP_HOST };

struct wb_object {
    wb_obj_type type;
    atomic_int  refs;
    int32_t     sid;          /* > 0: named object kept by the wbserver (server.h) */
    union {
        struct {
            int   fd;
            int   owns_fd;
            char *path;            /* Unix path (NULL for std streams / pipes) */
            int   is_dir;
            int   is_pipe;
            int   append;          /* FILE_APPEND_DATA without FILE_WRITE_DATA */
            int   delete_on_close;
            int   sync_io;         /* opened with FILE_SYNCHRONOUS_IO_*: I/O never pends */
            /* directory enumeration (NtQueryDirectoryFile) */
            char **names;
            size_t nnames, pos;
            WCHAR *mask;
            /* named pipes (pipe.c) */
            int    npipe;              /* 1 server end, 2 client end, 3 \??\pipe\ itself */
            int    msg_type, msg_read, connected;
            WCHAR *pname;              /* pipe name (as created or opened, no prefix) for FileNameInformation */
            uint32_t pname_len;        /* chars */
            char  *rem;                /* rest of a message longer than the last read */
            size_t rem_len, rem_off;
            /* sockets (sock.c): files opened on \Device\Afd */
            struct wb_sock *sock;
            /* completion port association (FileCompletionInformation) */
            wb_object *cport;
            ULONG_PTR  ckey;
            ULONG      cflags;             /* FILE_SKIP_COMPLETION_PORT_ON_SUCCESS... */
        } file;
        struct { int manual; int signaled; } event;
        struct {                               /* timer.c */
            int        manual, signaled, active;
            int64_t    due;                    /* CLOCK_MONOTONIC, 100 ns units */
            uint32_t   period;                 /* ms, 0 = one-shot */
            void      *apc, *apc_ctx;
            wb_object *owner;                  /* thread that gets the APC */
            wb_object *next;                   /* armed list */
        } timer;
        struct { struct wb_iocp_pkt *head, *tail; ULONG count; } iocp;   /* iocp.c */
        struct {                               /* sync.c */
            wb_object *owner;
            uint32_t   recursion;
            int        abandoned;              /* owner exited holding it */
            wb_object *prev, *next;            /* list of local mutants */
        } mutant;
        struct { int32_t count, max; } sem;
        struct {                               /* section.c */
            wb_object *file;                   /* SEC_IMAGE: the image file */
            int      fd;                       /* data section: memfd or file, -1 for images */
            int64_t  size;
            ULONG    prot;                     /* maximum page protection of views */
        } section;
        struct { struct rkey *key; } key;      /* registry.c */
        struct {                               /* process.c */
            int      pid;
            int      self;                     /* the current process */
            int      exited;
            NTSTATUS exit_code;
            int      killed;                   /* TerminateProcess: exit code is forced */
            NTSTATUS forced_code;
            int      status_fd, resume_fd;
            int      ctl_fd;                   /* control socket to a child we created (handle duplication), -1: none */
        } process;
        wb_thread_state thread;
        struct wb_job *job;                    /* job.c */
    } u;
};

wb_object *wb_obj_new(wb_obj_type type);
void       wb_obj_ref(wb_object *o);
void       wb_obj_release(wb_object *o);

/* Handle table. Handles are multiples of 4, like on Windows. */
NTSTATUS   wb_handle_alloc(wb_object *o, HANDLE *out);           /* takes its own ref */
wb_object *wb_handle_ref(HANDLE h, wb_obj_type want, NTSTATUS *st); /* want=0: any type */
/* per-handle flags (HANDLE_FLAG_INHERIT, HANDLE_FLAG_PROTECT_FROM_CLOSE) */
#define WB_HANDLE_INHERIT 0x1
#define WB_HANDLE_PROTECT 0x2
#define WB_HANDLE_NOWRITE 0x4   /* a section handle without SECTION_MAP_WRITE (DuplicateHandle with less access) */
NTSTATUS   wb_handle_alloc_at(wb_object *o, HANDLE h, ULONG flags);   /* inherited: same value as in the parent */
NTSTATUS   wb_handle_get_flags(HANDLE h, ULONG *flags);
NTSTATUS   wb_handle_set_flags(HANDLE h, ULONG mask, ULONG flags);
NTSTATUS   wb_handle_apply_oa(NTSTATUS st, const HANDLE *h, const OBJECT_ATTRIBUTES *oa); /* OBJ_INHERIT; returns st */
size_t     wb_handle_inheritable(const HANDLE *list, size_t nlist, HANDLE **hs, wb_object ***os, uint8_t **fl);

/* ---------------- dispatcher (waits) ---------------- */

extern pthread_mutex_t wb_disp_lock;
void wb_disp_wake_all(void);          /* call with wb_disp_lock held */
extern _Atomic uint32_t wb_disp_gen;  /* bumped by wb_disp_wake_all: futex word for mixed local/shared waits */
int  wb_timeout_deadline(const LARGE_INTEGER *t, struct timespec *abs_mono); /* 0 = infinite */
int  wb_disp_wait_until(const struct timespec *abs_mono_or_null); /* returns ETIMEDOUT or 0 */
void wb_event_signal(wb_object *ev, int state);                  /* host-internal event objects */
int  wb_event_wait(wb_object *ev, const struct timespec *abs_mono_or_null);
void wb_event_set_obj(wb_object *ev);                            /* NtSetEvent on an object, local or named */

/* ---------------- threads, APCs, timers (thread.c, timer.c, signal.c) ---------------- */

struct wb_apc { struct wb_apc *next; void *routine, *a1, *a2, *a3; };
void wb_apc_queue_locked(wb_object *thread, void *routine, void *a1, void *a2, void *a3); /* wb_disp_lock held */
#ifndef IS_ERROR
#define IS_ERROR(st) (((uint32_t)(st) >> 30) == 3)
#endif
void wb_io_apc(wb_object *thread, void *routine, void *ctx, IO_STATUS_BLOCK *iosb);  /* takes wb_disp_lock */
int  wb_apc_pending_locked(void);       /* the current thread has user APCs queued */
void wb_timer_destroy(wb_object *t);
wb_object *wb_thread_find(uint32_t tid);
void wb_thread_enum_locked(void (*cb)(wb_object *t, void *ctx), void *ctx);   /* live threads; wb_disp_lock held */
int      wb_other_process_image(int pid, char *win, size_t cap);              /* sysinfo.c: "Z:\\...exe" of another WinBridge process */
size_t   wb_other_process_image_w(int pid, WCHAR *out, size_t cap);           /* same, UTF-16 */
NTSTATUS wb_sysinfo_query(ULONG cls, PVOID buf, ULONG len, PULONG ret);       /* sysinfo.c */  /* live thread of this process by id, referenced */
extern void *wb_rtl_user_thread_start;
extern __thread const uint64_t *wb_gate_regs;  /* innermost gate frame (gate.S layout), NULL outside services */
void wb_thread_service_exit(void);      /* dispatch.c: park here if the thread was suspended */
void wb_terminate_other_threads(NTSTATUS code);   /* NtTerminateProcess(NULL): freeze the others for good */
int  wb_suspend_signal(void);           /* the signal SuspendThread sends */
void wb_context_from_gate(void *ctx, const uint64_t *regs);       /* CONTEXT of the caller of a service */
void wb_context_from_ucontext(void *ctx, const void *uc);         /* CONTEXT of interrupted PE code */

/* ---------------- asynchronous I/O (iocp.c, sock.c) ---------------- */

/* queue a completion packet; port is a WB_OBJ_IOCP */
void wb_iocp_post(wb_object *port, ULONG_PTR key, ULONG_PTR ctx, NTSTATUS st, ULONG_PTR info);
void wb_iocp_destroy(wb_object *port);
/* finish an I/O started with (event, ApcContext): IOSB, event, port */
void wb_io_complete(wb_object *file, IO_STATUS_BLOCK *iosb, wb_object *event, PVOID apc_ctx,
                    NTSTATUS st, ULONG_PTR info, int synchronous);

int      wb_sock_is_path(const OBJECT_ATTRIBUTES *oa);
NTSTATUS wb_sock_open(PHANDLE out, const OBJECT_ATTRIBUTES *oa, PIO_STATUS_BLOCK iosb);
void     wb_sock_destroy(wb_object *file);
NTSTATUS wb_sock_io(wb_object *file, HANDLE event, PVOID apc_ctx, PIO_STATUS_BLOCK iosb,
                    void *buf, ULONG len, int is_write);   /* ReadFile/WriteFile on a socket */
NTSTATUS wb_sock_cancel(wb_object *file, PIO_STATUS_BLOCK which);  /* NULL: all */

/* ---------------- threads / process ---------------- */

extern __thread wb_object *wb_cur_thread;

int  wb_thread_init_main(void);                     /* object + TEB for the initial thread */
NTSTATUS wb_thread_run_main(void *entry, void *peb); /* never returns normally */
extern void *wb_rtl_user_thread_start;              /* ntdll!RtlUserThreadStart, set at boot */
void wb_mutant_destroy(wb_object *o);               /* sync.c: unlink from the mutant list */
void wb_thread_on_exit_locked(wb_object *t);        /* release mutants etc. */
__attribute__((noreturn)) void wb_process_exit(int code);

/* ---------------- process environment ---------------- */

int   wb_peb_init(void *image_base, int argc, char **argv);
void *wb_peb(void);
void *wb_teb(void);
void *wb_teb_create(void);           /* TEB for the calling thread, loads GS */

/* ---------------- files ---------------- */

NTSTATUS wb_file_from_fd(int fd, int owns_fd, HANDLE *out);
NTSTATUS wb_errno_to_status(int err);

void     wb_file_destroy(wb_object *o);     /* close fd, delete-on-close, free enumeration */

/* named pipes (pipe.c) */
int      wb_pipe_is_path(const OBJECT_ATTRIBUTES *oa);
NTSTATUS wb_pipe_open(PHANDLE out, const OBJECT_ATTRIBUTES *oa, PIO_STATUS_BLOCK iosb);
NTSTATUS wb_pipe_io(wb_object *o, void *buf, size_t len, int is_write, size_t *done);
NTSTATUS wb_pipe_io_async(wb_object *o, wb_object *event, PVOID apc, PVOID apc_ctx, IO_STATUS_BLOCK *iosb,
                          void *buf, size_t len, int is_write);   /* may return STATUS_PENDING */
NTSTATUS wb_pipe_cancel(wb_object *o, PIO_STATUS_BLOCK which);    /* which NULL: all of the file */
int      wb_pipe_pending(wb_object *o);
NTSTATUS wb_pipe_set_info(wb_object *o, const void *info, ULONG len, ULONG cls);

/* ---------------- processes (process.c) ---------------- */

/* Startup data handed to a child process by its creator. */
typedef struct {
    WCHAR  *cmdline;
    WCHAR  *cwd;
    WCHAR  *env;
    size_t  env_bytes;
    void   *handles;          /* inherited handle records (inherit.c), installed by wb_child_install_handles */
    size_t  handles_bytes;
} wb_startup_info;

extern wb_startup_info *wb_startup;        /* NULL: started from the Linux shell */
int  wb_child_init(void);                  /* read WB_STARTUP_FD & co, if any */
void wb_child_wait_resume(void);           /* CREATE_SUSPENDED: block until resumed */
int  wb_child_take_ctl_fd(void);           /* the creator's control socket, once */
void wb_child_report_exit(int code);       /* full 32-bit exit code to the parent */
NTSTATUS wb_resume_remote(wb_object *thread);

/* handle inheritance (inherit.c) */
typedef struct {
    int    *fds;              /* parent-side copies (close-on-exec cleared in the child) */
    size_t  nfds;
    void   *blob;             /* records for the startup memfd */
    size_t  blob_len;
    int     gives_self;       /* a handle to the creator itself goes along */
} wb_inherit_set;
NTSTATUS wb_inherit_prepare(const HANDLE *list, size_t nlist, wb_inherit_set *set);
void     wb_inherit_free(wb_inherit_set *set);
void     wb_child_install_handles(void);   /* after wb_prefix_init: needs the wbserver */
wb_object *wb_process_from_pid(int pid);  /* a process object for an unrelated pid (process.c) */

/* handles in another process through its control socket (inherit.c) */
NTSTATUS wb_remote_put(wb_object *proc, wb_object *o, uint32_t hflags, HANDLE *out);
NTSTATUS wb_remote_get(wb_object *proc, HANDLE h, int close_source, wb_object **out, uint32_t *hflags);
NTSTATUS wb_remote_close(wb_object *proc, HANDLE h);
void     wb_child_start_control(int fd);   /* child: serve the creator's requests on fd */
wb_object *wb_process_ref(HANDLE h, NTSTATUS *st);   /* process handle or NtCurrentProcess() (process.c) */
void       wb_job_destroy(wb_object *o);                 /* job.c */
void       wb_job_on_child(wb_object *p, int breakaway);
NTSTATUS wb_sync_share(wb_object *o);      /* unnamed event/mutant/semaphore -> wbserver (sync.c) */

/* ---------------- registry (registry.c) ---------------- */

void wb_registry_save(void);                /* write dirty hives (process exit, NtFlushKey) */
int wb_registry_dirty(void);                /* some hive has unsaved changes */
void wb_key_release(wb_object *o);
/* the registry engine itself; runs in the wbserver (registry_client.c forwards the Nt*Key services) */
NTSTATUS wbr_NtCreateKey(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ULONG, PUNICODE_STRING, ULONG, PULONG);
NTSTATUS wbr_NtOpenKeyEx(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ULONG);
NTSTATUS wbr_NtOpenKey(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
NTSTATUS wbr_NtDeleteKey(HANDLE);
NTSTATUS wbr_NtSetValueKey(HANDLE, PUNICODE_STRING, ULONG, ULONG, PVOID, ULONG);
NTSTATUS wbr_NtDeleteValueKey(HANDLE, PUNICODE_STRING);
NTSTATUS wbr_NtQueryValueKey(HANDLE, PUNICODE_STRING, ULONG, PVOID, ULONG, PULONG);
NTSTATUS wbr_NtEnumerateValueKey(HANDLE, ULONG, ULONG, PVOID, ULONG, PULONG);
NTSTATUS wbr_NtQueryKey(HANDLE, ULONG, PVOID, ULONG, PULONG);
NTSTATUS wbr_NtEnumerateKey(HANDLE, ULONG, ULONG, PVOID, ULONG, PULONG);
NTSTATUS wbr_NtFlushKey(HANDLE);

/* ---------------- prefix (prefix.c) ---------------- */

int         wb_prefix_init(void);
const char *wb_prefix_dir(void);
const char *wb_user_name(void);

/* ---------------- system (kuser.c) ---------------- */

int  wb_kuser_init(void);                   /* KUSER_SHARED_DATA at 0x7FFE0000 + updater thread */
void wb_unix_time_to_nt(const struct timespec *ts, LARGE_INTEGER *out);

/* ---------------- paths (path.c) ---------------- */

const char *wb_builtin_dir(void);
int wb_self_exe(char *buf, size_t size);   /* path of the winbridge binary on disk; -1 if unknown */
NTSTATUS wb_nt_path_to_unix(const OBJECT_ATTRIBUTES *oa, char *out, size_t outsz);
int      wb_unix_to_dos_path(const char *unix_path, char *out, size_t outsz);
int      wb_utf16_to_utf8(const WCHAR *in, size_t n, char *out, size_t outsz);
int      wb_utf8_to_utf16(const char *in, WCHAR *out, size_t outsz);

/* ---------------- memory ---------------- */

/* Register an image mapped by the loader (whole range committed). */
void     wb_vm_register_image(void *base, size_t size);
/* Remove an image region registered above; unmaps it. */
NTSTATUS wb_vm_unmap_image(void *base);
/* Map a view of a data section (fd) at a 64K-aligned address (*base: hint or 0). */
NTSTATUS wb_vm_map_view(int fd, uint64_t offset, size_t len, ULONG win_prot, void **base);
/* Unmap a view or an image mapped at base. */
NTSTATUS wb_vm_unmap_view(void *base);
/* mprotect + bookkeeping for a range inside an image or allocation. */
NTSTATUS wb_vm_protect_range(void *addr, size_t len, ULONG win_prot, ULONG *old);
int      wb_win_prot_to_posix(ULONG win_prot, int *posix);

/* Signal-safe (trylock) queries for the fault handler. */
int      wb_vm_is_windows_code(void *ip);    /* inside memory the NT memory manager owns */
uintptr_t wb_vm_image_base(uintptr_t addr);  /* debugging: image holding addr, or 0 */
void     wb_dbg_win_stack(const char *why);  /* WB_DEBUG: Windows return addresses of the current service call */
int      wb_vm_take_guard(void *addr);       /* PAGE_GUARD hit: clear guard, return 1 */

/* ---------------- exceptions (signal.c) ---------------- */

extern void *wb_ki_user_exception_dispatcher;   /* ntdll export, set at boot */
int wb_signal_init(void);
int wb_signal_thread_init(void);                /* alternate stack, per thread */

/* ---------------- diagnostics ---------------- */

/* crypto.c (phase 8d): NtWbUnixCall(WB_UNIX_CRYPTO) */
NTSTATUS wb_crypto_call(ULONG func, void *params);

/* audio.c (phase 8f): NtWbUnixCall(WB_UNIX_AUDIO) */
NTSTATUS wb_audio_call(ULONG func, void *params);
NTSTATUS wb_shell_call(ULONG func, void *params);       /* shellopen.c */

extern int wb_trace;   /* WB_TRACE=1: every gate call (1); =fail: the failing ones (2); =main: main threads (3) */
void wb_stats_dump(void);

/* process.c: KERNEL_USER_TIMES from a /proc stat file */
NTSTATUS wb_stat_times(const char *path, int64_t out[4]);

#endif
