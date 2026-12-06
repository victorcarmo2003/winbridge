/* misc.c - the smaller kernel32 functions Qt and the MSVC runtime reach for:
 * message formatting, extended file information, processor topology and
 * features, volume paths, change notifications, time zone conversion and
 * a handful of no-ops for things WinBridge does not model (debugger, beeps,
 * thread priorities, file locks).
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "k32.h"
#include <stdarg.h>

#define ERROR_FILE_NOT_FOUND       2
#define ERROR_NO_MORE_FILES        18
#define ERROR_MR_MID_NOT_FOUND     317
#define ERROR_NOT_A_REPARSE_POINT  4390
#define ERROR_NOT_FOUND            1168
#define ERROR_PRIVILEGE_NOT_HELD   1314
#define ERROR_NO_MORE_ITEMS        259
#define ERROR_FILENAME_EXCED_RANGE 206

HANDLE CreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manual, BOOL initial, LPCWSTR name);
BOOL   CloseHandle(HANDLE h);
HANDLE CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                   DWORD disposition, DWORD flags, HANDLE template_file);
BOOL   CopyFileW(LPCWSTR src, LPCWSTR dst, BOOL fail_if_exists);
BOOL   FreeLibrary(HMODULE m);
__attribute__((noreturn)) void ExitThread(DWORD code);
DWORD  GetFullPathNameW(LPCWSTR name, DWORD size, LPWSTR buf, LPWSTR *file_part);
BOOL   DuplicateHandle(HANDLE sp, HANDLE sh, HANDLE tp, LPHANDLE th, DWORD access, BOOL inherit, DWORD options);
HLOCAL LocalAlloc(UINT flags, SIZE_T size);
BOOL   FileTimeToSystemTime(const FILETIME *ft, LPSYSTEMTIME st);
BOOL   SystemTimeToFileTime(const SYSTEMTIME *st, LPFILETIME ft);
DWORD  GetCurrentProcessId(void);

/* ======================================================================
 * Trivial and no-op functions
 * ====================================================================== */

K32 BOOL  AreFileApisANSI(void)                 { return TRUE; }
K32 BOOL  Beep(DWORD freq, DWORD ms)            { (void)freq; (void)ms; return TRUE; }
K32 DWORD WTSGetActiveConsoleSessionId(void)    { return 1; }

/* every process runs in the interactive session 1 (as WTSGetActiveConsoleSessionId says) */
K32 BOOL ProcessIdToSessionId(DWORD pid, DWORD *session)
{
    (void)pid;
    if (!session) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *session = 1;
    return TRUE;
}
K32 void  FlushProcessWriteBuffers(void)        { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

K32 BOOL CheckRemoteDebuggerPresent(HANDLE process, PBOOL present)
{
    (void)process;
    if (!present) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *present = FALSE;
    return TRUE;
}


static UINT error_mode;

K32 UINT SetErrorMode(UINT mode)
{
    return __atomic_exchange_n(&error_mode, mode, __ATOMIC_SEQ_CST);
}

K32 UINT GetErrorMode(void) { return __atomic_load_n(&error_mode, __ATOMIC_SEQ_CST); }

/* priorities are not modelled: every thread is THREAD_PRIORITY_NORMAL */
K32 int  GetThreadPriority(HANDLE thread)            { (void)thread; return 0; }
K32 BOOL SetThreadPriority(HANDLE thread, int prio)  { (void)thread; (void)prio; return TRUE; }

K32 BOOL TerminateThread(HANDLE thread, DWORD code)
{
    NTSTATUS st = NtTerminateThread(thread, (NTSTATUS)code);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 __attribute__((noreturn)) void FreeLibraryAndExitThread(HMODULE m, DWORD code)
{
    FreeLibrary(m);
    ExitThread(code);
}

/* nobody listens: without a debugger Windows drops these too */
K32 void OutputDebugStringA(LPCSTR s) { (void)s; }
K32 void OutputDebugStringW(LPCWSTR s) { (void)s; }

K32 BOOL SetLocalTime(const SYSTEMTIME *st)
{
    (void)st;
    SetLastError(ERROR_PRIVILEGE_NOT_HELD);
    return FALSE;
}

/* ---- console input: there is no console input buffer yet ---- */

K32 BOOL PeekConsoleInputA(HANDLE h, LPVOID records, DWORD len, LPDWORD read)
{
    (void)h; (void)records; (void)len;
    if (read) *read = 0;
    return TRUE;
}

K32 BOOL ReadConsoleInputW(HANDLE h, LPVOID records, DWORD len, LPDWORD read)
{
    (void)h; (void)records; (void)len;
    if (read) *read = 0;
    SetLastError(ERROR_INVALID_HANDLE);
    return FALSE;
}

/* ---- asynchronous I/O with completion routines: needs user APCs ---- */

K32 BOOL ReadFileEx(HANDLE h, LPVOID buf, DWORD len, LPVOID overlapped, LPVOID completion)
{
    (void)h; (void)buf; (void)len; (void)overlapped; (void)completion;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

K32 BOOL WriteFileEx(HANDLE h, LPCVOID buf, DWORD len, LPVOID overlapped, LPVOID completion)
{
    (void)h; (void)buf; (void)len; (void)overlapped; (void)completion;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

/* ---- byte range locks: no host support yet, so every lock is granted ---- */

K32 BOOL LockFileEx(HANDLE h, DWORD flags, DWORD reserved, DWORD low, DWORD high, LPVOID overlapped)
{
    (void)h; (void)flags; (void)reserved; (void)low; (void)high; (void)overlapped;
    return TRUE;
}

K32 BOOL UnlockFileEx(HANDLE h, DWORD reserved, DWORD low, DWORD high, LPVOID overlapped)
{
    (void)h; (void)reserved; (void)low; (void)high; (void)overlapped;
    return TRUE;
}

/* ---- heap inspection ---- */

K32 SIZE_T HeapCompact(HANDLE heap, DWORD flags) { (void)heap; (void)flags; return 0x10000; }
K32 BOOL   HeapValidate(HANDLE heap, DWORD flags, LPCVOID p) { (void)heap; (void)flags; (void)p; return TRUE; }

K32 BOOL HeapWalk(HANDLE heap, LPVOID entry)
{
    (void)heap; (void)entry;
    SetLastError(ERROR_NO_MORE_ITEMS);
    return FALSE;
}

K32 BOOL HeapQueryInformation(HANDLE heap, int cls, PVOID info, SIZE_T len, PSIZE_T ret_len)
{
    (void)heap;
    if (cls != 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }   /* HeapCompatibilityInformation */
    if (ret_len) *ret_len = sizeof(ULONG);
    if (len < sizeof(ULONG)) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    *(ULONG *)info = 2;                                                       /* low fragmentation heap */
    return TRUE;
}

/* ======================================================================
 * Processes
 * ====================================================================== */

/* the current process through DuplicateHandle (keeps access and inherit);
 * any other pid through NtOpenProcess, which watches it with a pidfd */
K32 HANDLE OpenProcess(DWORD access, BOOL inherit, DWORD pid)
{
    HANDLE h;
    if (pid == GetCurrentProcessId()) {
        if (!DuplicateHandle(NtCurrentProcess(), NtCurrentProcess(), NtCurrentProcess(), &h, access, inherit, 0))
            return NULL;
        return h;
    }
    CLIENT_ID cid = { (HANDLE)(ULONG_PTR)pid, NULL };
    h = NULL;
    NTSTATUS st = NtOpenProcess(&h, access, NULL, &cid);
    if (!NT_SUCCESS(st)) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
    return h;
}

K32 BOOL GetProcessTimes(HANDLE process, LPFILETIME create, LPFILETIME exit_time, LPFILETIME kernel, LPFILETIME user)
{
    LARGE_INTEGER t[4];
    NTSTATUS st = NtQueryInformationProcess(process, 4 /* ProcessTimes */, t, sizeof t, NULL);
    if (!NT_SUCCESS(st)) return k32_fail(st);
    *create = k32_ft(t[0]);
    *exit_time = k32_ft(t[1]);
    *kernel = k32_ft(t[2]);
    *user = k32_ft(t[3]);
    return TRUE;
}

/* ======================================================================
 * Modules
 * ====================================================================== */

#define GET_MODULE_HANDLE_EX_FLAG_PIN                 1
#define GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT  2
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS        4

K32 BOOL GetModuleHandleExW(DWORD flags, LPCWSTR name, HMODULE *out)
{
    if (!out) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *out = NULL;
    if ((flags & ~7u) || ((flags & GET_MODULE_HANDLE_EX_FLAG_PIN) && (flags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT))) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    LDR_DATA_TABLE_ENTRY *e = NULL;
    if (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
        NTSTATUS st = LdrFindEntryForAddress((PVOID)name, &e);
        if (!NT_SUCCESS(st)) { SetLastError(ERROR_MOD_NOT_FOUND); return FALSE; }
    } else {
        HMODULE m = GetModuleHandleW(name);
        if (!m) return FALSE;
        if (!name) { *out = m; return TRUE; }                 /* the exe is never unloaded */
        if (!NT_SUCCESS(LdrFindEntryForAddress(m, &e))) { *out = m; return TRUE; }
    }
    if (flags & GET_MODULE_HANDLE_EX_FLAG_PIN) {
        e->wb_load_count = -1;
    } else if (!(flags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT) && e->wb_load_count > 0) {
        PVOID base;
        LdrLoadDll(NULL, NULL, &e->FullDllName, &base);       /* one more reference */
    }
    *out = (HMODULE)e->DllBase;
    return TRUE;
}

K32 BOOL GetModuleHandleExA(DWORD flags, LPCSTR name, HMODULE *out)
{
    if ((flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) || !name)
        return GetModuleHandleExW(flags, (LPCWSTR)name, out);
    WCHAR *w = k32_a_to_w(name);
    if (!w) return FALSE;
    BOOL ok = GetModuleHandleExW(flags, w, out);
    k32_free(w);
    return ok;
}

/* ======================================================================
 * Files
 * ====================================================================== */

typedef struct {
    DWORD dwSize, dwFileAttributes, dwFileFlags, dwSecurityQosFlags;
    LPSECURITY_ATTRIBUTES lpSecurityAttributes;
    HANDLE hTemplateFile;
} CREATEFILE2_EXTENDED_PARAMETERS;

K32 HANDLE CreateFile2(LPCWSTR name, DWORD access, DWORD share, DWORD disposition,
                       const CREATEFILE2_EXTENDED_PARAMETERS *p)
{
    if (!p) return CreateFileW(name, access, share, NULL, disposition, 0, NULL);
    return CreateFileW(name, access, share, p->lpSecurityAttributes, disposition,
                       p->dwFileAttributes | p->dwFileFlags | p->dwSecurityQosFlags, p->hTemplateFile);
}

typedef struct {
    DWORD  dwSize, dwCopyFlags;
    BOOL  *pfCancel;
    LPVOID pProgressRoutine, pvCallbackContext;
} COPYFILE2_EXTENDED_PARAMETERS;

K32 HRESULT CopyFile2(LPCWSTR src, LPCWSTR dst, const COPYFILE2_EXTENDED_PARAMETERS *p)
{
    BOOL fail_if_exists = p && (p->dwCopyFlags & 1);           /* COPY_FILE_FAIL_IF_EXISTS */
    if (CopyFileW(src, dst, fail_if_exists)) return 0;
    DWORD e = GetLastError();
    return (HRESULT)(0x80070000u | (e & 0xFFFF));
}

K32 BOOL CreateHardLinkW(LPCWSTR link, LPCWSTR target, LPSECURITY_ATTRIBUTES sa)
{
    (void)link; (void)target; (void)sa;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

/* an unprivileged process without developer mode gets exactly this on Windows */
K32 BOOLEAN CreateSymbolicLinkW(LPCWSTR link, LPCWSTR target, DWORD flags)
{
    (void)link; (void)target; (void)flags;
    SetLastError(ERROR_PRIVILEGE_NOT_HELD);
    return FALSE;
}

/* change notifications: an event nobody ever signals (callers poll anyway) */
K32 HANDLE FindFirstChangeNotificationW(LPCWSTR path, BOOL subtree, DWORD filter)
{
    (void)subtree; (void)filter;
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return INVALID_HANDLE_VALUE;
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    return ev ? ev : INVALID_HANDLE_VALUE;
}

K32 BOOL FindNextChangeNotification(HANDLE h)  { (void)h; return TRUE; }
K32 BOOL FindCloseChangeNotification(HANDLE h) { return CloseHandle(h); }

/* FILE_INFO_BY_HANDLE_CLASS */
enum {
    FileBasicInfo = 0, FileStandardInfo = 1, FileNameInfo = 2, FileRenameInfo = 3, FileDispositionInfo = 4,
    FileAllocationInfo = 5, FileEndOfFileInfo = 6, FileAttributeTagInfo = 9, FileIdBothDirectoryInfo = 10,
    FileIdBothDirectoryRestartInfo = 11, FileFullDirectoryInfo = 14, FileFullDirectoryRestartInfo = 15,
    FileIdInfo = 18, FileDispositionInfoEx = 21,
};

K32 BOOL GetFileInformationByHandleEx(HANDLE h, int cls, LPVOID buf, DWORD size)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS st;
    switch (cls) {
    case FileBasicInfo:        st = NtQueryInformationFile(h, &iosb, buf, size, FileBasicInformation); break;
    case FileStandardInfo:     st = NtQueryInformationFile(h, &iosb, buf, size, FileStandardInformation); break;
    case FileNameInfo:         st = NtQueryInformationFile(h, &iosb, buf, size, FileNameInformation); break;
    case FileAttributeTagInfo: st = NtQueryInformationFile(h, &iosb, buf, size, FileAttributeTagInformation); break;
    case FileIdBothDirectoryInfo:
    case FileIdBothDirectoryRestartInfo:
        st = NtQueryDirectoryFile(h, NULL, NULL, NULL, &iosb, buf, size, FileIdBothDirectoryInformation,
                                  FALSE, NULL, cls == FileIdBothDirectoryRestartInfo);
        break;
    case FileFullDirectoryInfo:
    case FileFullDirectoryRestartInfo:
        st = NtQueryDirectoryFile(h, NULL, NULL, NULL, &iosb, buf, size, FileFullDirectoryInformation,
                                  FALSE, NULL, cls == FileFullDirectoryRestartInfo);
        break;
    case FileIdInfo: {
        /* FILE_ID_INFO: 64-bit volume serial + 128-bit file id */
        if (size < 24) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        uint64_t id = 0;
        st = NtQueryInformationFile(h, &iosb, &id, sizeof id, FileInternalInformation);
        if (!NT_SUCCESS(st)) return k32_fail(st);
        uint8_t vol[64];                                     /* FILE_FS_VOLUME_INFORMATION + label */
        uint64_t serial = 0;
        if (NT_SUCCESS(NtQueryVolumeInformationFile(h, &iosb, vol, sizeof vol, FileFsVolumeInformation)))
            serial = *(ULONG *)(vol + 8);
        memset(buf, 0, 24);
        memcpy(buf, &serial, 8);
        memcpy((uint8_t *)buf + 8, &id, 8);
        return TRUE;
    }
    default:
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (st == STATUS_NO_MORE_FILES) { SetLastError(ERROR_NO_MORE_FILES); return FALSE; }
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL SetFileInformationByHandle(HANDLE h, int cls, LPVOID buf, DWORD size)
{
    ULONG nt;
    switch (cls) {
    case FileBasicInfo:         nt = FileBasicInformation; break;
    case FileRenameInfo:        nt = FileRenameInformation; break;
    case FileDispositionInfo:   nt = FileDispositionInformation; break;
    case FileAllocationInfo:    nt = FileAllocationInformation; break;
    case FileEndOfFileInfo:     nt = FileEndOfFileInformation; break;
    case FileDispositionInfoEx: nt = FileDispositionInformationEx; break;
    default:
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    IO_STATUS_BLOCK iosb;
    NTSTATUS st = NtSetInformationFile(h, &iosb, buf, size, nt);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

/* ======================================================================
 * Volumes: one volume per drive letter, named \\?\Volume{57420000-...-0000000000XX}\
 * with XX the letter in hex, so the name can be mapped back to the drive.
 * ====================================================================== */

K32 BOOL GetDiskFreeSpaceW(LPCWSTR root, LPDWORD spc, LPDWORD bps, LPDWORD free_clusters, LPDWORD total_clusters)
{
    HANDLE h;
    NTSTATUS st = k32_open(root ? root : u".", 0x80, FILE_DIRECTORY_FILE, &h);
    if (!NT_SUCCESS(st)) return k32_fail(st);
    IO_STATUS_BLOCK iosb;
    int64_t q[4];
    st = NtQueryVolumeInformationFile(h, &iosb, q, sizeof q, FileFsFullSizeInformation);
    NtClose(h);
    if (!NT_SUCCESS(st)) return k32_fail(st);
    ULONG *u = (ULONG *)(q + 3);
    if (spc) *spc = u[0];
    if (bps) *bps = u[1];
    if (free_clusters) *free_clusters = q[2] > 0xFFFFFFFFLL ? 0xFFFFFFFFu : (DWORD)q[2];
    if (total_clusters) *total_clusters = q[0] > 0xFFFFFFFFLL ? 0xFFFFFFFFu : (DWORD)q[0];
    return TRUE;
}

static const WCHAR volume_prefix[] = u"\\\\?\\Volume{57420000-0000-0000-0000-0000000000";

static WCHAR up(WCHAR c) { return c >= 'a' && c <= 'z' ? (WCHAR)(c - 32) : c; }

K32 BOOL GetVolumePathNameW(LPCWSTR file, LPWSTR buf, DWORD size)
{
    WCHAR full[MAX_PATH + 1];
    DWORD n = GetFullPathNameW(file, MAX_PATH + 1, full, NULL);
    if (!n || n > MAX_PATH) { SetLastError(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
    DWORD len;
    if (full[0] == '\\' && full[1] == '\\') {                  /* \\server\share\ */
        int slashes = 0;
        for (len = 0; full[len]; len++)
            if (full[len] == '\\' && ++slashes == 4) { len++; break; }
        if (slashes < 4) { full[len++] = '\\'; }
    } else {
        len = 3;                                               /* X:\ */
    }
    if (size < len + 1) { SetLastError(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
    memcpy(buf, full, len * sizeof(WCHAR));
    buf[len] = 0;
    return TRUE;
}

K32 BOOL GetVolumeNameForVolumeMountPointW(LPCWSTR mount, LPWSTR buf, DWORD size)
{
    if (!mount || !mount[0] || mount[1] != ':' || mount[2] != '\\' || mount[3]) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    WCHAR letter = up(mount[0]);
    if (letter < 'A' || letter > 'Z') { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    WCHAR root[4] = { letter, ':', '\\', 0 };
    if (GetFileAttributesW(root) == INVALID_FILE_ATTRIBUTES) { SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
    DWORD plen = sizeof volume_prefix / sizeof(WCHAR) - 1;
    if (size < plen + 5) { SetLastError(ERROR_FILENAME_EXCED_RANGE); return FALSE; }
    static const char hex[] = "0123456789ABCDEF";
    memcpy(buf, volume_prefix, plen * sizeof(WCHAR));
    buf[plen] = (WCHAR)hex[letter >> 4];
    buf[plen + 1] = (WCHAR)hex[letter & 15];
    buf[plen + 2] = '}';
    buf[plen + 3] = '\\';
    buf[plen + 4] = 0;
    return TRUE;
}

K32 BOOL GetVolumePathNamesForVolumeNameW(LPCWSTR volume, LPWSTR buf, DWORD size, PDWORD ret_len)
{
    DWORD plen = sizeof volume_prefix / sizeof(WCHAR) - 1;
    for (DWORD i = 0; i < plen; i++)
        if (!volume || up(volume[i]) != up(volume_prefix[i])) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    int hi = volume[plen] - '0', lo = up(volume[plen + 1]);
    lo = lo >= 'A' ? lo - 'A' + 10 : lo - '0';
    WCHAR letter = (WCHAR)(hi * 16 + lo);
    if (letter < 'A' || letter > 'Z' || volume[plen + 2] != '}') { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (ret_len) *ret_len = 5;                                 /* "X:\" NUL NUL */
    if (size < 5) { SetLastError(234 /* ERROR_MORE_DATA */); return FALSE; }
    buf[0] = letter; buf[1] = ':'; buf[2] = '\\'; buf[3] = 0; buf[4] = 0;
    return TRUE;
}

/* ======================================================================
 * Time zones: no DST rules yet, so a zone is its Bias (+ StandardBias)
 * ====================================================================== */

typedef struct {
    LONG       Bias;
    WCHAR      StandardName[32];
    SYSTEMTIME StandardDate;
    LONG       StandardBias;
    WCHAR      DaylightName[32];
    SYSTEMTIME DaylightDate;
    LONG       DaylightBias;
} TIME_ZONE_INFORMATION;

DWORD GetTimeZoneInformation(TIME_ZONE_INFORMATION *tz);

static int64_t zone_bias_100ns(const TIME_ZONE_INFORMATION *tz)
{
    TIME_ZONE_INFORMATION cur;
    if (!tz) { GetTimeZoneInformation(&cur); tz = &cur; }
    return (int64_t)(tz->Bias + (tz->StandardDate.wMonth ? tz->StandardBias : 0)) * 600000000LL;
}

static BOOL shift_time(const SYSTEMTIME *in, LPSYSTEMTIME out, int64_t delta)
{
    FILETIME ft;
    if (!SystemTimeToFileTime(in, &ft)) return FALSE;
    int64_t t = k32_ft64(&ft) + delta;
    LARGE_INTEGER li = { .QuadPart = t };
    ft = k32_ft(li);
    return FileTimeToSystemTime(&ft, out);
}

K32 BOOL SystemTimeToTzSpecificLocalTime(const TIME_ZONE_INFORMATION *tz, const SYSTEMTIME *utc, LPSYSTEMTIME local)
{
    return shift_time(utc, local, -zone_bias_100ns(tz));
}

K32 BOOL TzSpecificLocalTimeToSystemTime(const TIME_ZONE_INFORMATION *tz, const SYSTEMTIME *local, LPSYSTEMTIME utc)
{
    return shift_time(local, utc, zone_bias_100ns(tz));
}

/* ======================================================================
 * Processor: features from cpuid, number from rdtscp, topology
 * ====================================================================== */

static void cpuid(unsigned leaf, unsigned sub, unsigned r[4])
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

K32 DWORD GetCurrentProcessorNumber(void)
{
    unsigned lo, hi, aux;
    __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux));
    (void)lo; (void)hi;
    return aux & 0xFFF;                                         /* Linux puts (node << 12) | cpu in TSC_AUX */
}

K32 BOOL IsProcessorFeaturePresent(DWORD feature)
{
    unsigned l1[4], l7[4] = { 0 }, e1[4] = { 0 }, max[4];
    cpuid(0, 0, max);
    cpuid(1, 0, l1);
    if (max[0] >= 7) cpuid(7, 0, l7);
    unsigned emax[4];
    cpuid(0x80000000u, 0, emax);
    if (emax[0] >= 0x80000001u) cpuid(0x80000001u, 0, e1);
    BOOL osxsave = (l1[2] >> 27) & 1;
    switch (feature) {
    case 2:  /* PF_COMPARE_EXCHANGE_DOUBLE */
    case 3:  /* PF_MMX_INSTRUCTIONS_AVAILABLE */
    case 6:  /* PF_XMMI_INSTRUCTIONS_AVAILABLE */
    case 8:  /* PF_RDTSC_INSTRUCTION_AVAILABLE */
    case 9:  /* PF_PAE_ENABLED */
    case 10: /* PF_XMMI64_INSTRUCTIONS_AVAILABLE */
    case 12: /* PF_NX_ENABLED */
    case 20: /* PF_SECOND_LEVEL_ADDRESS_TRANSLATION */
    case 23: /* PF_FASTFAIL_AVAILABLE */
        return TRUE;
    case 13: return (l1[2] >> 0) & 1;                           /* PF_SSE3_INSTRUCTIONS_AVAILABLE */
    case 14: return (l1[2] >> 13) & 1;                          /* PF_COMPARE_EXCHANGE128 */
    case 17: return (l1[2] >> 26) & 1;                          /* PF_XSAVE_ENABLED */
    case 22: return (l7[1] >> 0) & 1;                           /* PF_RDWRFSGSBASE_AVAILABLE */
    case 28: return (l1[2] >> 30) & 1;                          /* PF_RDRAND_INSTRUCTION_AVAILABLE */
    case 32: return (e1[3] >> 27) & 1;                          /* PF_RDTSCP_INSTRUCTION_AVAILABLE */
    case 33: return (l7[2] >> 22) & 1;                          /* PF_RDPID_INSTRUCTION_AVAILABLE */
    case 36: return (l1[2] >> 9) & 1;                           /* PF_SSSE3_INSTRUCTIONS_AVAILABLE */
    case 37: return (l1[2] >> 19) & 1;                          /* PF_SSE4_1_INSTRUCTIONS_AVAILABLE */
    case 38: return (l1[2] >> 20) & 1;                          /* PF_SSE4_2_INSTRUCTIONS_AVAILABLE */
    case 39: return osxsave && ((l1[2] >> 28) & 1);             /* PF_AVX_INSTRUCTIONS_AVAILABLE */
    case 40: return osxsave && ((l7[1] >> 5) & 1);              /* PF_AVX2_INSTRUCTIONS_AVAILABLE */
    case 41: return osxsave && ((l7[1] >> 16) & 1);             /* PF_AVX512F_INSTRUCTIONS_AVAILABLE */
    case 42: return (l7[1] >> 9) & 1;                           /* PF_ERMS_AVAILABLE */
    default: return FALSE;
    }
}

/* SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX */
enum { RelationProcessorCore = 0, RelationNumaNode = 1, RelationCache = 2, RelationProcessorPackage = 3,
       RelationGroup = 4, RelationAll = 0xFFFF };

typedef struct { ULONG_PTR Mask; WORD Group, Reserved[3]; } GROUP_AFFINITY;

typedef struct {
    DWORD Relationship, Size;
    union {
        struct { BYTE Flags, EfficiencyClass, Reserved[20]; WORD GroupCount; GROUP_AFFINITY GroupMask[1]; } Processor;
        struct { DWORD NodeNumber; BYTE Reserved[18]; WORD GroupCount; GROUP_AFFINITY GroupMask; } NumaNode;
        struct { BYTE Level, Associativity; WORD LineSize; DWORD CacheSize, Type; BYTE Reserved[18];
                 WORD GroupCount; GROUP_AFFINITY GroupMask; } Cache;
        struct { WORD MaximumGroupCount, ActiveGroupCount; BYTE Reserved[20];
                 struct { BYTE MaximumProcessorCount, ActiveProcessorCount, Reserved[38]; ULONG_PTR ActiveProcessorMask; }
                 GroupInfo[1]; } Group;
    };
} SLPI_EX;

_Static_assert(__builtin_offsetof(SLPI_EX, Processor.GroupMask) == 32, "processor relationship");
_Static_assert(__builtin_offsetof(SLPI_EX, Cache.GroupMask) == 40, "cache relationship");
_Static_assert(__builtin_offsetof(SLPI_EX, Group.GroupInfo) == 32, "group relationship");

typedef struct { BYTE level, type; WORD line; DWORD size, ways, share; } cache_desc;

/* deterministic cache parameters: leaf 4 (Intel) or 0x8000001D (AMD) */
static int cpu_caches(cache_desc *out, int max)
{
    unsigned r[4], leaf = 4;
    cpuid(0, 0, r);
    if (r[1] == 0x68747541) {                                   /* "Auth"enticAMD */
        unsigned e[4];
        cpuid(0x80000000u, 0, e);
        if (e[0] < 0x8000001Du) return 0;
        leaf = 0x8000001Du;
    } else if (r[0] < 4) {
        return 0;
    }
    int n = 0;
    for (unsigned i = 0; n < max && i < 16; i++) {
        cpuid(leaf, i, r);
        unsigned type = r[0] & 31;
        if (!type) break;
        cache_desc *c = &out[n++];
        c->level = (BYTE)((r[0] >> 5) & 7);
        c->type = (BYTE)(type == 1 ? 2 : type == 2 ? 1 : 0);    /* CacheData 2, CacheInstruction 1, CacheUnified 0 */
        c->line = (WORD)((r[1] & 0xFFF) + 1);
        c->ways = ((r[1] >> 22) & 0x3FF) + 1;
        c->size = c->ways * (((r[1] >> 12) & 0x3FF) + 1) * c->line * (r[2] + 1);
        c->share = ((r[0] >> 14) & 0xFFF) + 1;
    }
    return n;
}

K32 BOOL GetLogicalProcessorInformationEx(int rel, LPVOID buffer, PDWORD len)
{
    if (!len) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    SYSTEM_BASIC_INFORMATION b;
    unsigned cpus = 1;
    if (NT_SUCCESS(NtQuerySystemInformation(SystemBasicInformation, &b, sizeof b, NULL))) cpus = b.NumberOfProcessors;
    if (cpus > 64) cpus = 64;
    if (!cpus) cpus = 1;
    ULONG_PTR all = cpus == 64 ? ~(ULONG_PTR)0 : (((ULONG_PTR)1 << cpus) - 1);
    cache_desc caches[8];
    int ncache = cpu_caches(caches, 8);

    /* two passes: count the bytes, then write if they fit */
    uint8_t *out = buffer;
    DWORD need = 0, cap = *len;
    for (int pass = 0; pass < 2; pass++) {
        need = 0;
#define EMIT(kind, sz, fill) do {                                              \
            if (pass == 1) { SLPI_EX *e = (SLPI_EX *)(out + need);             \
                memset(e, 0, sz); e->Relationship = kind; e->Size = sz; fill; } \
            need += sz; } while (0)
        if (rel == RelationProcessorCore || rel == RelationAll)
            for (unsigned i = 0; i < cpus; i++)                /* SMT siblings are not known: one core per CPU */
                EMIT(RelationProcessorCore, 48, { e->Processor.GroupCount = 1;
                     e->Processor.GroupMask[0].Mask = (ULONG_PTR)1 << i; });
        if (rel == RelationNumaNode || rel == RelationAll)
            EMIT(RelationNumaNode, 48, { e->NumaNode.GroupCount = 1; e->NumaNode.GroupMask.Mask = all; });
        if (rel == RelationCache || rel == RelationAll)
            for (int c = 0; c < ncache; c++) {
                unsigned share = caches[c].share ? caches[c].share : 1;
                for (unsigned first = 0; first < cpus; first += share) {
                    unsigned cnt = cpus - first < share ? cpus - first : share;
                    ULONG_PTR m = (cnt == 64 ? ~(ULONG_PTR)0 : (((ULONG_PTR)1 << cnt) - 1)) << first;
                    EMIT(RelationCache, 56, { e->Cache.Level = caches[c].level;
                         e->Cache.Associativity = caches[c].ways > 255 ? 255 : (BYTE)caches[c].ways;
                         e->Cache.LineSize = caches[c].line; e->Cache.CacheSize = caches[c].size;
                         e->Cache.Type = caches[c].type; e->Cache.GroupCount = 1; e->Cache.GroupMask.Mask = m; });
                }
            }
        if (rel == RelationProcessorPackage || rel == RelationAll)
            EMIT(RelationProcessorPackage, 48, { e->Processor.GroupCount = 1; e->Processor.GroupMask[0].Mask = all; });
        if (rel == RelationGroup || rel == RelationAll)
            EMIT(RelationGroup, 80, { e->Group.MaximumGroupCount = 1; e->Group.ActiveGroupCount = 1;
                 e->Group.GroupInfo[0].MaximumProcessorCount = (BYTE)cpus;
                 e->Group.GroupInfo[0].ActiveProcessorCount = (BYTE)cpus;
                 e->Group.GroupInfo[0].ActiveProcessorMask = all; });
#undef EMIT
        if (pass == 0 && (need > cap || !buffer)) {
            *len = need;
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        if (need == 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    }
    *len = need;
    return TRUE;
}

/* ======================================================================
 * FormatMessage
 * ====================================================================== */

#define FORMAT_MESSAGE_ALLOCATE_BUFFER  0x0100
#define FORMAT_MESSAGE_IGNORE_INSERTS   0x0200
#define FORMAT_MESSAGE_FROM_STRING      0x0400
#define FORMAT_MESSAGE_FROM_HMODULE     0x0800
#define FORMAT_MESSAGE_FROM_SYSTEM      0x1000
#define FORMAT_MESSAGE_ARGUMENT_ARRAY   0x2000
#define FORMAT_MESSAGE_MAX_WIDTH_MASK   0x00FF

static const struct { DWORD id; const WCHAR *text; } system_messages[] = {
    { 0,    u"The operation completed successfully." },
    { 1,    u"Incorrect function." },
    { 2,    u"The system cannot find the file specified." },
    { 3,    u"The system cannot find the path specified." },
    { 4,    u"The system cannot open the file." },
    { 5,    u"Access is denied." },
    { 6,    u"The handle is invalid." },
    { 8,    u"Not enough memory resources are available to process this command." },
    { 14,   u"Not enough memory resources are available to complete this operation." },
    { 18,   u"There are no more files." },
    { 32,   u"The process cannot access the file because it is being used by another process." },
    { 50,   u"The request is not supported." },
    { 80,   u"The file exists." },
    { 87,   u"The parameter is incorrect." },
    { 109,  u"The pipe has been ended." },
    { 120,  u"This function is not supported on this system." },
    { 122,  u"The data area passed to a system call is too small." },
    { 123,  u"The filename, directory name, or volume label syntax is incorrect." },
    { 126,  u"The specified module could not be found." },
    { 127,  u"The specified procedure could not be found." },
    { 145,  u"The directory is not empty." },
    { 183,  u"Cannot create a file when that file already exists." },
    { 193,  u"%1 is not a valid Win32 application." },
    { 203,  u"The system could not find the environment option that was entered." },
    { 206,  u"The filename or extension is too long." },
    { 231,  u"All pipe instances are busy." },
    { 232,  u"The pipe is being closed." },
    { 233,  u"No process is on the other end of the pipe." },
    { 234,  u"More data is available." },
    { 258,  u"The wait operation timed out." },
    { 259,  u"No more data is available." },
    { 267,  u"The directory name is invalid." },
    { 995,  u"The I/O operation has been aborted because of either a thread exit or an application request." },
    { 996,  u"Overlapped I/O event is not in a signaled state." },
    { 997,  u"Overlapped I/O operation is in progress." },
    { 1004, u"Invalid flags." },
    { 1113, u"No mapping for the Unicode character exists in the target multi-byte code page." },
    { 1168, u"Element not found." },
    { 1314, u"A required privilege is not held by the client." },
    { 1400, u"Invalid window handle." },
    { 1460, u"This operation returned because the timeout period expired." },
    { 4390, u"The file or directory is not a reparse point." },
    { 0x80004001u, u"Not implemented" },
    { 0x80004002u, u"No such interface supported" },
    { 0x80004005u, u"Unspecified error" },
    { 0x8000FFFFu, u"Catastrophic failure" },
};

static const WCHAR *system_message(DWORD id)
{
    for (unsigned i = 0; i < sizeof system_messages / sizeof system_messages[0]; i++)
        if (system_messages[i].id == id) return system_messages[i].text;
    if ((id & 0xFFFF0000u) == 0x80070000u) return system_message(id & 0xFFFF);   /* HRESULT_FROM_WIN32 */
    return NULL;
}

/* growable output */
typedef struct { WCHAR *p; DWORD len, cap; BOOL oom; } wbuf;

static void put(wbuf *b, WCHAR c)
{
    if (b->oom) return;
    if (b->len + 1 >= b->cap) {
        DWORD cap = b->cap ? b->cap * 2 : 256;
        WCHAR *n = k32_alloc(cap * sizeof(WCHAR));
        if (!n) { b->oom = TRUE; return; }
        if (b->p) { memcpy(n, b->p, b->len * sizeof(WCHAR)); k32_free(b->p); }
        b->p = n;
        b->cap = cap;
    }
    b->p[b->len++] = c;
}

static void put_pad(wbuf *b, WCHAR c, int n) { while (n-- > 0) put(b, c); }

/* one printf conversion of an insert, e.g. "08x", "-10s", "I64u" */
static int fmt_insert(wbuf *b, const WCHAR *spec, int speclen, const DWORD_PTR *args, int idx, int nargs, BOOL ansi)
{
    BOOL left = FALSE, zero = FALSE, plus = FALSE, space = FALSE, alt = FALSE;
    int width = -1, prec = -1, i = 0, used = 0, longmod = 0, shortmod = 0, wide = -1;
#define NEXT_ARG() (idx + used < nargs || nargs < 0 ? args[idx + used++] : 0)
    for (; i < speclen; i++) {
        WCHAR c = spec[i];
        if (c == '-') left = TRUE; else if (c == '0') zero = TRUE; else if (c == '+') plus = TRUE;
        else if (c == ' ') space = TRUE; else if (c == '#') alt = TRUE; else break;
    }
    if (i < speclen && spec[i] == '*') { width = (int)NEXT_ARG(); i++; }
    else for (width = -1; i < speclen && spec[i] >= '0' && spec[i] <= '9'; i++) width = (width < 0 ? 0 : width * 10) + (spec[i] - '0');
    if (width < -1) { left = TRUE; width = -width; }
    if (i < speclen && spec[i] == '.') {
        i++;
        prec = 0;
        if (i < speclen && spec[i] == '*') { prec = (int)NEXT_ARG(); i++; }
        else for (; i < speclen && spec[i] >= '0' && spec[i] <= '9'; i++) prec = prec * 10 + (spec[i] - '0');
    }
    for (; i < speclen; i++) {
        WCHAR c = spec[i];
        if (c == 'l') { longmod++; if (wide < 0) wide = 1; }
        else if (c == 'h') { shortmod = 1; wide = 0; }
        else if (c == 'w') wide = 1;
        else if (c == 'z' || c == 't' || c == 'j') longmod = 2;
        else if (c == 'I') {
            if (i + 2 < speclen && spec[i + 1] == '6' && spec[i + 2] == '4') { longmod = 2; i += 2; }
            else if (i + 2 < speclen && spec[i + 1] == '3' && spec[i + 2] == '2') { longmod = 0; i += 2; }
            else longmod = 2;
        } else break;
    }
    WCHAR conv = i < speclen ? spec[i] : 's';
    DWORD_PTR v = NEXT_ARG();
    WCHAR tmp[72];
    int n = 0;
    const WCHAR *ws = NULL;
    const char *as = NULL;
    switch (conv) {
    case 's': case 'S': {
        BOOL is_wide = wide >= 0 ? wide : ((conv == 's') != ansi);
        if (is_wide) ws = v ? (const WCHAR *)v : u"(null)";
        else as = v ? (const char *)v : "(null)";
        break;
    }
    case 'c': case 'C':
        tmp[n++] = (WCHAR)(((wide >= 0 ? wide : ((conv == 'c') != ansi))) ? (WCHAR)v : (WCHAR)(BYTE)v);
        prec = -1;
        break;
    case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
        uint64_t u = v;
        BOOL neg = FALSE;
        if (conv == 'p') { longmod = 2; prec = 16; conv = 'X'; }
        if (longmod < 2) u = shortmod ? (uint16_t)u : (uint32_t)u;
        if (conv == 'd' || conv == 'i') {
            int64_t s = longmod >= 2 ? (int64_t)u : shortmod ? (int16_t)u : (int32_t)u;
            if (s < 0) { neg = TRUE; u = (uint64_t)-s; }
        }
        unsigned base = conv == 'x' || conv == 'X' ? 16 : conv == 'o' ? 8 : 10;
        const char *digits = conv == 'x' ? "0123456789abcdef" : "0123456789ABCDEF";
        WCHAR rev[24];
        int r = 0;
        do { rev[r++] = (WCHAR)digits[u % base]; u /= base; } while (u);
        if (prec == 0 && r == 1 && rev[0] == '0') r = 0;
        if (neg) tmp[n++] = '-'; else if (plus && (conv == 'd' || conv == 'i')) tmp[n++] = '+';
        else if (space && (conv == 'd' || conv == 'i')) tmp[n++] = ' ';
        if (alt && base == 16 && v) { tmp[n++] = '0'; tmp[n++] = conv; }
        if (alt && base == 8) tmp[n++] = '0';
        int lead = n;
        for (int z = r; z < prec; z++) tmp[n++] = '0';
        if (zero && !left && prec < 0) for (int z = n + r; z < width; z++) tmp[n++] = '0';
        (void)lead;
        while (r) tmp[n++] = rev[--r];
        prec = -1;
        break;
    }
    default:
        tmp[n++] = conv;
        break;
    }
    int len;
    if (ws) { for (len = 0; ws[len] && (prec < 0 || len < prec); len++) {} }
    else if (as) { for (len = 0; as[len] && (prec < 0 || len < prec); len++) {} }
    else len = n;
    /* UTF-8 strings: convert once so width counts characters */
    WCHAR *conv_ws = NULL;
    if (as) {
        char *copy = k32_alloc((SIZE_T)len + 1);
        if (copy) {
            memcpy(copy, as, (size_t)len);
            copy[len] = 0;
            conv_ws = k32_a_to_w(copy);
            k32_free(copy);
        }
        ws = conv_ws ? conv_ws : u"";
        len = (int)wcslen(ws);
    }
    if (!left) put_pad(b, ' ', width - len);
    for (int k = 0; k < len; k++) put(b, ws ? ws[k] : tmp[k]);
    if (left) put_pad(b, ' ', width - len);
    if (conv_ws) k32_free(conv_ws);
    return used;
#undef NEXT_ARG
}

/* the message engine: src (UTF-16) -> b. args are 8-byte slots either way:
 * a DWORD_PTR array, or the slots of an x64 va_list. */
static BOOL format_message(wbuf *b, DWORD flags, const WCHAR *src, const DWORD_PTR *args, BOOL ansi)
{
    DWORD width = flags & FORMAT_MESSAGE_MAX_WIDTH_MASK;
    for (const WCHAR *p = src; *p; ) {
        if (*p == '%') {
            WCHAR c = p[1];
            if (c >= '1' && c <= '9') {
                const WCHAR *start = p;
                int n = c - '0';
                p += 2;
                if (*p >= '0' && *p <= '9') n = n * 10 + (*p++ - '0');
                const WCHAR *spec = u"s";
                int speclen = 1;
                if (*p == '!') {
                    const WCHAR *e = p + 1;
                    while (*e && *e != '!') e++;
                    if (!*e) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
                    spec = p + 1;
                    speclen = (int)(e - spec);
                    p = e + 1;
                }
                if (flags & FORMAT_MESSAGE_IGNORE_INSERTS) {
                    while (start < p) put(b, *start++);
                } else {
                    if (!args) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
                    fmt_insert(b, spec, speclen, args, n - 1, -1, ansi);
                }
                continue;
            }
            p += 2;
            switch (c) {
            case '0': return TRUE;                              /* end, no trailing newline */
            case 'n': put(b, '\r'); put(b, '\n'); break;
            case 'r': put(b, '\r'); break;
            case 't': put(b, '\t'); break;
            case 0:   p--; break;                               /* lone % at the end */
            default:
                if (flags & FORMAT_MESSAGE_IGNORE_INSERTS) put(b, '%');
                put(b, c);                                      /* %% %. %! %space */
                break;
            }
            continue;
        }
        if (width && (*p == '\r' || *p == '\n')) {             /* MAX_WIDTH: line breaks in the text go */
            if (*p == '\r' && p[1] == '\n') p++;
            p++;
            if (*p) put(b, ' ');
            continue;
        }
        put(b, *p++);
    }
    return TRUE;
}

static int format_message_w(DWORD flags, LPCVOID source, DWORD id, DWORD lang, wbuf *b, const DWORD_PTR *args, BOOL ansi)
{
    (void)lang;
    const WCHAR *src = NULL;
    WCHAR *own = NULL;
    if (flags & FORMAT_MESSAGE_FROM_STRING) {
        if (ansi) { own = k32_a_to_w((const char *)source); src = own; }
        else src = (const WCHAR *)source;
    } else if (flags & FORMAT_MESSAGE_FROM_SYSTEM) {
        src = system_message(id);
    }
    if (!src) { SetLastError((flags & (FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_FROM_HMODULE)) ? ERROR_MR_MID_NOT_FOUND
                                                                                                   : ERROR_INVALID_PARAMETER); return -1; }
    BOOL ok = format_message(b, flags, src, args, ansi);
    /* system texts end in a newline, unless MAX_WIDTH drops it */
    if (ok && !(flags & FORMAT_MESSAGE_FROM_STRING) && !(flags & FORMAT_MESSAGE_MAX_WIDTH_MASK)) { put(b, '\r'); put(b, '\n'); }
    if (own) k32_free(own);
    if (!ok) return -1;
    put(b, 0);
    if (b->oom) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return -1; }
    return (int)b->len - 1;
}

static const DWORD_PTR *message_args(DWORD flags, va_list *args)
{
    if (!args) return NULL;
    if (flags & FORMAT_MESSAGE_ARGUMENT_ARRAY) return (const DWORD_PTR *)args;
    return *(const DWORD_PTR **)args;                           /* x64 va_list: a pointer to 8-byte slots */
}

K32 DWORD FormatMessageW(DWORD flags, LPCVOID source, DWORD id, DWORD lang, LPWSTR buffer, DWORD size, va_list *args)
{
    wbuf b = { 0 };
    int r = format_message_w(flags, source, id, lang, &b, message_args(flags, args), FALSE);
    if (r < 0) { k32_free(b.p); return 0; }
    DWORD n = (DWORD)r;
    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {
        DWORD bytes = (n + 1 > size ? n + 1 : size) * sizeof(WCHAR);
        WCHAR *out = LocalAlloc(0, bytes);
        if (!out) { k32_free(b.p); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
        memcpy(out, b.p, (n + 1) * sizeof(WCHAR));
        *(WCHAR **)buffer = out;
    } else {
        if (n + 1 > size) { k32_free(b.p); SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
        memcpy(buffer, b.p, (n + 1) * sizeof(WCHAR));
    }
    k32_free(b.p);
    return n;
}

K32 DWORD FormatMessageA(DWORD flags, LPCVOID source, DWORD id, DWORD lang, LPSTR buffer, DWORD size, va_list *args)
{
    wbuf b = { 0 };
    if (format_message_w(flags, source, id, lang, &b, message_args(flags, args), TRUE) < 0) { k32_free(b.p); return 0; }
    char *a = k32_w_to_a(b.p);
    k32_free(b.p);
    if (!a) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    DWORD len = (DWORD)strlen(a);
    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {
        char *out = LocalAlloc(0, len + 1 > size ? len + 1 : size);
        if (!out) { k32_free(a); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
        memcpy(out, a, len + 1);
        *(char **)buffer = out;
    } else {
        if (len + 1 > size) { k32_free(a); SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
        memcpy(buffer, a, len + 1);
    }
    k32_free(a);
    return len;
}

/* ======================================================================
 * Affinity and thread times (concrt140). One processor group, one NUMA
 * node; affinity is reported, not enforced (the host scheduler decides)
 * ====================================================================== */

typedef struct { WORD Group; BYTE Number; BYTE Reserved; } PROCESSOR_NUMBER;

static ULONG_PTR active_mask(void)
{
    SYSTEM_BASIC_INFORMATION b;
    if (!NT_SUCCESS(NtQuerySystemInformation(SystemBasicInformation, &b, sizeof b, NULL))) return 1;
    return b.ActiveProcessorsAffinityMask ? b.ActiveProcessorsAffinityMask : 1;
}

K32 BOOL GetProcessAffinityMask(HANDLE process, DWORD_PTR *proc_mask, DWORD_PTR *sys_mask)
{
    (void)process;
    if (!proc_mask || !sys_mask) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *proc_mask = *sys_mask = active_mask();
    return TRUE;
}

K32 BOOL SetProcessAffinityMask(HANDLE process, DWORD_PTR mask)
{
    (void)process;
    if (!mask || (mask & ~active_mask())) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    return TRUE;
}

K32 BOOL GetThreadGroupAffinity(HANDLE thread, GROUP_AFFINITY *aff)
{
    (void)thread;
    if (!aff) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(aff, 0, sizeof *aff);
    aff->Mask = active_mask();
    return TRUE;
}

K32 BOOL SetThreadGroupAffinity(HANDLE thread, const GROUP_AFFINITY *aff, GROUP_AFFINITY *prev)
{
    if (!aff || aff->Group || !aff->Mask || (aff->Mask & ~active_mask())) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (prev) GetThreadGroupAffinity(thread, prev);
    return TRUE;
}

K32 void GetCurrentProcessorNumberEx(PROCESSOR_NUMBER *n)
{
    if (!n) return;
    n->Group = 0;
    n->Number = (BYTE)GetCurrentProcessorNumber();
    n->Reserved = 0;
}

K32 BOOL GetNumaHighestNodeNumber(PULONG node)
{
    if (!node) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *node = 0;
    return TRUE;
}

K32 BOOL GetThreadTimes(HANDLE thread, LPFILETIME create, LPFILETIME exit_time, LPFILETIME kernel, LPFILETIME user)
{
    LARGE_INTEGER t[4];
    NTSTATUS st = NtQueryInformationThread(thread, 1 /* ThreadTimes */, t, sizeof t, NULL);
    if (!NT_SUCCESS(st)) return k32_fail(st);
    *create = k32_ft(t[0]);
    *exit_time = k32_ft(t[1]);
    *kernel = k32_ft(t[2]);
    *user = k32_ft(t[3]);
    return TRUE;
}
