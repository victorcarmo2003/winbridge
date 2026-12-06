/* procx.c - job objects and the process, memory and system odds and ends
 * Chromium-based programs import at load time (phase 10).
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "k32.h"

#define ERROR_NOT_FOUND           1168
#define ERROR_PARTIAL_COPY        299
#define APPMODEL_ERROR_NO_PACKAGE 15700
#define NORMAL_PRIORITY_CLASS     0x20
#define PRODUCT_PROFESSIONAL      0x30
#define ERROR_BAD_LENGTH          24
#define ERROR_MORE_DATA           234
#ifndef ERROR_RESOURCE_TYPE_NOT_FOUND
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813
#endif
#define IS_INTRESOURCE(p)         (((ULONG_PTR)(p) >> 16) == 0)

typedef uint64_t ULONG64, *PULONG64;
typedef uint32_t UINT32;
typedef WCHAR *PWSTR;
typedef const WCHAR *PCWSTR;
typedef intptr_t LONG_PTR;

HANDLE CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack, LPTHREAD_START_ROUTINE start, LPVOID param,
                    DWORD flags, LPDWORD tid);
DWORD  GetProcessId(HANDLE h);
DWORD  GetCurrentProcessId(void);
BOOL   DuplicateHandle(HANDLE sp, HANDLE s, HANDLE dp, PHANDLE d, DWORD access, BOOL inherit, DWORD options);
BOOL   GetComputerNameW(LPWSTR buf, LPDWORD size);
BOOL   GetDiskFreeSpaceW(LPCWSTR root, LPDWORD spc, LPDWORD bps, LPDWORD free_clusters, LPDWORD total_clusters);
BOOL   LockFileEx(HANDLE h, DWORD flags, DWORD reserved, DWORD low, DWORD high, LPVOID overlapped);
BOOL   UnlockFileEx(HANDLE h, DWORD reserved, DWORD low, DWORD high, LPVOID overlapped);
DWORD  GetModuleFileNameW(HMODULE m, LPWSTR buf, DWORD size);
LCID   LocaleNameToLCID(LPCWSTR name, DWORD flags);
int    GetUserDefaultLocaleName(LPWSTR buf, int len);
HANDLE CreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manual, BOOL initial, LPCWSTR name);
HANDLE CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags,
                   HANDLE tmpl);
BOOL   GetFileSizeEx(HANDLE h, LARGE_INTEGER *size);
BOOL   CloseHandle(HANDLE h);
BOOL   GetProcessTimes(HANDLE p, LPFILETIME c, LPFILETIME e, LPFILETIME k, LPFILETIME u);
BOOL   GetThreadTimes(HANDLE t, LPFILETIME c, LPFILETIME e, LPFILETIME k, LPFILETIME u);

static BOOL is_self(HANDLE process)
{
    return process == NtCurrentProcess() || GetProcessId(process) == GetCurrentProcessId();
}

/* ======================================================================
 * Job objects
 * ====================================================================== */

#define JOB_OBJECT_ALL_ACCESS 0x1F003F

K32 HANDLE CreateJobObjectW(LPSECURITY_ATTRIBUTES sa, LPCWSTR name)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    memset(&oa, 0, sizeof oa);
    oa.Length = sizeof oa;
    oa.Attributes = (sa && sa->bInheritHandle) ? OBJ_INHERIT : 0;
    if (name) { RtlInitUnicodeString(&us, name); oa.ObjectName = &us; }
    HANDLE h = NULL;
    NTSTATUS st = NtCreateJobObject(&h, JOB_OBJECT_ALL_ACCESS, &oa);
    if (!NT_SUCCESS(st)) { k32_fail(st); return NULL; }
    SetLastError(0);
    return h;
}

K32 HANDLE CreateJobObjectA(LPSECURITY_ATTRIBUTES sa, LPCSTR name)
{
    WCHAR *w = name ? k32_a_to_w(name) : NULL;
    HANDLE h = CreateJobObjectW(sa, w);
    if (w) k32_free(w);
    return h;
}

K32 HANDLE OpenJobObjectW(DWORD access, BOOL inherit, LPCWSTR name)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    memset(&oa, 0, sizeof oa);
    oa.Length = sizeof oa;
    oa.Attributes = inherit ? OBJ_INHERIT : 0;
    if (name) { RtlInitUnicodeString(&us, name); oa.ObjectName = &us; }
    HANDLE h = NULL;
    NTSTATUS st = NtOpenJobObject(&h, access, &oa);
    if (!NT_SUCCESS(st)) { k32_fail(st); return NULL; }
    return h;
}

K32 BOOL AssignProcessToJobObject(HANDLE job, HANDLE process)
{
    NTSTATUS st = NtAssignProcessToJobObject(job, process);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL TerminateJobObject(HANDLE job, UINT code)
{
    NTSTATUS st = NtTerminateJobObject(job, (NTSTATUS)code);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL IsProcessInJob(HANDLE process, HANDLE job, PBOOL result)
{
    NTSTATUS st = NtIsProcessInJob(process, job);
    if (!NT_SUCCESS(st)) return k32_fail(st);
    *result = st == 0x124;                    /* STATUS_PROCESS_IN_JOB */
    return TRUE;
}

K32 BOOL QueryInformationJobObject(HANDLE job, int cls, LPVOID info, DWORD len, LPDWORD ret)
{
    ULONG r = 0;
    NTSTATUS st = NtQueryInformationJobObject(job, (ULONG)cls, info, len, &r);
    if (ret) *ret = r;
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL SetInformationJobObject(HANDLE job, int cls, LPVOID info, DWORD len)
{
    NTSTATUS st = NtSetInformationJobObject(job, (ULONG)cls, info, len);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

/* ======================================================================
 * Threads and memory of a process (only the current one is reachable)
 * ====================================================================== */

K32 HANDLE CreateRemoteThreadEx(HANDLE process, LPSECURITY_ATTRIBUTES sa, SIZE_T stack,
                                LPTHREAD_START_ROUTINE start, LPVOID param, DWORD flags, LPVOID attrs,
                                LPDWORD tid)
{
    (void)attrs;
    if (!is_self(process)) { SetLastError(ERROR_ACCESS_DENIED); return NULL; }
    return CreateThread(sa, stack, start, param, flags, tid);
}

K32 HANDLE CreateRemoteThread(HANDLE process, LPSECURITY_ATTRIBUTES sa, SIZE_T stack,
                              LPTHREAD_START_ROUTINE start, LPVOID param, DWORD flags, LPDWORD tid)
{
    return CreateRemoteThreadEx(process, sa, stack, start, param, flags, NULL, tid);
}

K32 LPVOID VirtualAllocEx(HANDLE process, LPVOID addr, SIZE_T size, DWORD type, DWORD prot)
{
    PVOID base = addr;
    SIZE_T sz = size;
    NTSTATUS st = NtAllocateVirtualMemory(process, &base, 0, &sz, type, prot);
    if (!NT_SUCCESS(st)) { k32_fail(st); return NULL; }
    return base;
}

K32 BOOL VirtualFreeEx(HANDLE process, LPVOID addr, SIZE_T size, DWORD type)
{
    PVOID base = addr;
    SIZE_T sz = size;
    NTSTATUS st = NtFreeVirtualMemory(process, &base, &sz, type);
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

K32 BOOL VirtualProtectEx(HANDLE process, LPVOID addr, SIZE_T size, DWORD prot, PDWORD old)
{
    PVOID base = addr;
    SIZE_T sz = size;
    ULONG o = 0;
    NTSTATUS st = NtProtectVirtualMemory(process, &base, &sz, prot, &o);
    if (old) *old = o;
    return NT_SUCCESS(st) ? TRUE : k32_fail(st);
}

/* nothing is ever paged out here, and discarded pages may keep their data */
K32 BOOL  VirtualLock(LPVOID addr, SIZE_T size)   { (void)addr; (void)size; return TRUE; }
K32 BOOL  VirtualUnlock(LPVOID addr, SIZE_T size) { (void)addr; (void)size; return TRUE; }
K32 DWORD DiscardVirtualMemory(PVOID addr, SIZE_T size) { (void)addr; (void)size; return ERROR_SUCCESS; }

/* ======================================================================
 * Process information
 * ====================================================================== */

K32 DWORD GetPriorityClass(HANDLE process) { (void)process; return NORMAL_PRIORITY_CLASS; }
K32 BOOL  SetPriorityClass(HANDLE process, DWORD cls) { (void)process; (void)cls; return TRUE; }
K32 BOOL  GetThreadPriorityBoost(HANDLE thread, PBOOL disabled) { (void)thread; *disabled = FALSE; return TRUE; }
K32 BOOL  SetThreadPriorityBoost(HANDLE thread, BOOL disable) { (void)thread; (void)disable; return TRUE; }

K32 BOOL SetThreadInformation(HANDLE thread, int cls, LPVOID info, DWORD len)
{
    (void)thread; (void)cls; (void)info; (void)len;
    return TRUE;                                   /* memory priority, power throttling: hints */
}

K32 BOOL GetProcessInformation(HANDLE process, int cls, LPVOID info, DWORD len)
{
    (void)process; (void)cls;
    memset(info, 0, len);
    return TRUE;
}

K32 BOOL SetProcessInformation(HANDLE process, int cls, LPVOID info, DWORD len)
{
    (void)process; (void)cls; (void)info; (void)len;
    return TRUE;
}

/* no mitigation is on, and asking for one is accepted */
K32 BOOL GetProcessMitigationPolicy(HANDLE process, int policy, PVOID buf, SIZE_T len)
{
    (void)process; (void)policy;
    memset(buf, 0, len);
    return TRUE;
}

K32 BOOL SetProcessMitigationPolicy(int policy, PVOID buf, SIZE_T len)
{
    (void)policy; (void)buf; (void)len;
    return TRUE;
}

K32 BOOL GetProcessHandleCount(HANDLE process, PDWORD count)
{
    ULONG n = 0;
    if (NT_SUCCESS(NtQueryInformationProcess(process, 20 /* ProcessHandleCount */, &n, sizeof n, NULL))) {
        *count = n;
        return TRUE;
    }
    *count = 64;
    return TRUE;
}

K32 BOOL GetProcessIoCounters(HANDLE process, PVOID counters)
{
    if (!NT_SUCCESS(NtQueryInformationProcess(process, 2 /* ProcessIoCounters */, counters, 48, NULL)))
        memset(counters, 0, 48);
    return TRUE;
}

/* cycle counts from CPU time at a nominal 3 GHz */
static ULONG64 cycles(const FILETIME *k, const FILETIME *u)
{
    return (ULONG64)(k32_ft64(k) + k32_ft64(u)) * 300;
}

K32 BOOL QueryProcessCycleTime(HANDLE process, PULONG64 out)
{
    FILETIME c, e, k, u;
    if (!GetProcessTimes(process, &c, &e, &k, &u)) return FALSE;
    *out = cycles(&k, &u);
    return TRUE;
}

K32 BOOL QueryThreadCycleTime(HANDLE thread, PULONG64 out)
{
    FILETIME c, e, k, u;
    if (!GetThreadTimes(thread, &c, &e, &k, &u)) return FALSE;
    *out = cycles(&k, &u);
    return TRUE;
}

DWORD k32_other_image(HANDLE process, WCHAR *out, DWORD cap);   /* thread_ext.c */

K32 BOOL QueryFullProcessImageNameW(HANDLE process, DWORD flags, LPWSTR buf, PDWORD size)
{
    (void)flags;
    DWORD n = is_self(process) ? GetModuleFileNameW(NULL, buf, *size) : k32_other_image(process, buf, *size);
    if (!n || n >= *size) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    *size = n;
    return TRUE;
}

K32 HRESULT RegisterApplicationRestart(LPCWSTR cmdline, DWORD flags) { (void)cmdline; (void)flags; return 0; }

K32 BOOL GetProductInfo(DWORD major, DWORD minor, DWORD spmajor, DWORD spminor, PDWORD type)
{
    (void)major; (void)minor; (void)spmajor; (void)spminor;
    *type = PRODUCT_PROFESSIONAL;
    return TRUE;
}

/* ---- packages: a desktop app is never packaged ---- */

K32 LONG GetCurrentPackageFullName(UINT32 *len, PWSTR name) { (void)name; if (len) *len = 0; return APPMODEL_ERROR_NO_PACKAGE; }
K32 LONG GetPackageFamilyName(HANDLE process, UINT32 *len, PWSTR name) { (void)process; (void)name; if (len) *len = 0; return APPMODEL_ERROR_NO_PACKAGE; }
K32 LONG GetPackagePathByFullName(PCWSTR full, UINT32 *len, PWSTR path) { (void)full; (void)len; (void)path; return ERROR_NOT_FOUND; }

K32 LONG GetPackagesByPackageFamily(PCWSTR family, UINT32 *count, PWSTR *names, UINT32 *len, WCHAR *buf)
{
    (void)family; (void)names; (void)buf;
    *count = 0;
    if (len) *len = 0;
    return ERROR_SUCCESS;
}

/* ---- power requests: nothing to keep awake; handles are plain events ---- */

K32 HANDLE PowerCreateRequest(PVOID context) { (void)context; return CreateEventW(NULL, TRUE, FALSE, NULL); }
K32 BOOL   PowerSetRequest(HANDLE h, int type)   { (void)h; (void)type; return TRUE; }
K32 BOOL   PowerClearRequest(HANDLE h, int type) { (void)h; (void)type; return TRUE; }

/* ======================================================================
 * Heaps
 * ====================================================================== */

K32 DWORD GetProcessHeaps(DWORD n, PHANDLE heaps)
{
    if (n >= 1) heaps[0] = k32_heap();
    return 1;
}

K32 BOOL HeapLock(HANDLE heap)   { (void)heap; return TRUE; }
K32 BOOL HeapUnlock(HANDLE heap) { (void)heap; return TRUE; }
K32 BOOL HeapSetInformation(HANDLE heap, int cls, PVOID info, SIZE_T len)
{
    (void)heap; (void)cls; (void)info; (void)len;
    return TRUE;
}

/* ======================================================================
 * PSAPI (K32*): modules of the current process from PEB->Ldr
 * ====================================================================== */

typedef struct { LPVOID lpBaseOfDll; DWORD SizeOfImage; LPVOID EntryPoint; } MODULEINFO;

static LIST_ENTRY *ldr_head(void)
{
    PEB_LDR_DATA *ldr = *(PEB_LDR_DATA **)(k32_peb() + PEB_LDR);
    return &ldr->InLoadOrderModuleList;
}

static LDR_DATA_TABLE_ENTRY *ldr_find(HMODULE m)
{
    if (!m) m = *(HMODULE *)(k32_peb() + 0x10);   /* ImageBaseAddress */
    LIST_ENTRY *h = ldr_head();
    for (LIST_ENTRY *e = h->Flink; e != h; e = e->Flink) {
        LDR_DATA_TABLE_ENTRY *d = (LDR_DATA_TABLE_ENTRY *)e;
        if (d->DllBase == m) return d;
    }
    return NULL;
}

K32 BOOL K32EnumProcessModules(HANDLE process, HMODULE *mods, DWORD cb, LPDWORD needed)
{
    if (!is_self(process)) { SetLastError(ERROR_PARTIAL_COPY); return FALSE; }
    DWORD n = 0, cap = cb / sizeof(HMODULE);
    LIST_ENTRY *h = ldr_head();
    for (LIST_ENTRY *e = h->Flink; e != h; e = e->Flink) {
        if (n < cap) mods[n] = ((LDR_DATA_TABLE_ENTRY *)e)->DllBase;
        n++;
    }
    *needed = n * sizeof(HMODULE);
    return TRUE;
}

K32 BOOL K32EnumProcessModulesEx(HANDLE process, HMODULE *mods, DWORD cb, LPDWORD needed, DWORD filter)
{
    (void)filter;
    return K32EnumProcessModules(process, mods, cb, needed);
}

K32 DWORD K32GetModuleBaseNameW(HANDLE process, HMODULE m, LPWSTR buf, DWORD size)
{
    LDR_DATA_TABLE_ENTRY *e = is_self(process) ? ldr_find(m) : NULL;
    if (!e) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (!size) return 0;
    DWORD len = e->BaseDllName.Length / 2;
    if (len >= size) len = size - 1;
    memcpy(buf, e->BaseDllName.Buffer, len * 2);
    buf[len] = 0;
    return len;
}

K32 BOOL K32GetModuleInformation(HANDLE process, HMODULE m, MODULEINFO *mi, DWORD cb)
{
    LDR_DATA_TABLE_ENTRY *e = is_self(process) ? ldr_find(m) : NULL;
    if (!e) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (cb < sizeof *mi) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    mi->lpBaseOfDll = e->DllBase;
    mi->SizeOfImage = e->SizeOfImage;
    mi->EntryPoint = e->EntryPoint;
    return TRUE;
}

typedef struct {
    DWORD  cb;
    SIZE_T CommitTotal, CommitLimit, CommitPeak, PhysicalTotal, PhysicalAvailable, SystemCache;
    SIZE_T KernelTotal, KernelPaged, KernelNonpaged, PageSize;
    DWORD  HandleCount, ProcessCount, ThreadCount;
} PERFORMANCE_INFORMATION;

typedef struct {
    DWORD     dwLength, dwMemoryLoad;
    ULONGLONG ullTotalPhys, ullAvailPhys, ullTotalPageFile, ullAvailPageFile;
    ULONGLONG ullTotalVirtual, ullAvailVirtual, ullAvailExtendedVirtual;
} MEMSTATUSEX;
BOOL GlobalMemoryStatusEx(MEMSTATUSEX *m);

K32 BOOL K32GetPerformanceInfo(PERFORMANCE_INFORMATION *pi, DWORD cb)
{
    if (cb < sizeof *pi) { SetLastError(ERROR_BAD_LENGTH); return FALSE; }
    MEMSTATUSEX m;
    memset(&m, 0, sizeof m);
    m.dwLength = sizeof m;
    GlobalMemoryStatusEx(&m);
    const SIZE_T pg = 4096;
    memset(pi, 0, sizeof *pi);
    pi->cb = sizeof *pi;
    pi->PhysicalTotal = m.ullTotalPhys / pg;
    pi->PhysicalAvailable = m.ullAvailPhys / pg;
    pi->CommitLimit = m.ullTotalPageFile / pg;
    pi->CommitTotal = (m.ullTotalPageFile - m.ullAvailPageFile) / pg;
    pi->CommitPeak = pi->CommitTotal;
    pi->PageSize = pg;
    pi->HandleCount = 1000;
    pi->ProcessCount = 1;
    pi->ThreadCount = 16;
    return TRUE;
}

typedef struct {
    PVOID     BaseAddress, AllocationBase;
    DWORD     AllocationProtect;
    SIZE_T    RegionSize;
    DWORD     State, Protect, Type;
} MEMINFO;

/* Valid (bit 0) for committed pages, ShareCount 1, Win32Protection */
K32 BOOL K32QueryWorkingSetEx(HANDLE process, PVOID pv, DWORD cb)
{
    struct { PVOID va; ULONG_PTR attr; } *ws = pv;
    DWORD n = cb / sizeof *ws;
    for (DWORD i = 0; i < n; i++) {
        MEMINFO mi;
        ws[i].attr = 0;
        if (!NT_SUCCESS(NtQueryVirtualMemory(process, ws[i].va, 0, &mi, sizeof mi, NULL))) continue;
        if (mi.State == 0x1000 /* MEM_COMMIT */)
            ws[i].attr = 1 | (1u << 1) | ((ULONG_PTR)(mi.Protect & 0x7FF) << 4);
    }
    return TRUE;
}

/* ======================================================================
 * Files, disks, names
 * ====================================================================== */

K32 BOOL LockFile(HANDLE h, DWORD off_lo, DWORD off_hi, DWORD len_lo, DWORD len_hi)
{
    (void)off_lo; (void)off_hi;
    return LockFileEx(h, 3, 0, len_lo, len_hi, NULL);
}

K32 BOOL UnlockFile(HANDLE h, DWORD off_lo, DWORD off_hi, DWORD len_lo, DWORD len_hi)
{
    (void)off_lo; (void)off_hi;
    return UnlockFileEx(h, 0, len_lo, len_hi, NULL);
}

/* a new handle to the same open file */
K32 HANDLE ReOpenFile(HANDLE h, DWORD access, DWORD share, DWORD flags)
{
    (void)share; (void)flags;
    HANDLE out;
    if (!DuplicateHandle(NtCurrentProcess(), h, NtCurrentProcess(), &out, access, FALSE, access ? 0 : 2))
        return (HANDLE)(LONG_PTR)-1;
    return out;
}

K32 BOOL GetDiskFreeSpaceA(LPCSTR root, LPDWORD spc, LPDWORD bps, LPDWORD free_clusters, LPDWORD total_clusters)
{
    WCHAR *w = root ? k32_a_to_w(root) : NULL;
    BOOL r = GetDiskFreeSpaceW(w, spc, bps, free_clusters, total_clusters);
    if (w) k32_free(w);
    return r;
}

/* the search for an exe also looks in the current directory unless the
 * name has a path or NoDefaultCurrentDirectoryInExePath is set */
K32 BOOL NeedCurrentDirectoryForExePathW(LPCWSTR name)
{
    for (const WCHAR *p = name; p && *p; p++) if (*p == '\\') return TRUE;
    static const WCHAR var[] = { 'N','o','D','e','f','a','u','l','t','C','u','r','r','e','n','t','D','i','r','e','c','t',
                                 'o','r','y','I','n','E','x','e','P','a','t','h',0 };
    WCHAR v[2];
    return GetEnvironmentVariableW(var, v, 2) == 0;
}

/* ComputerNameNetBIOS, DnsHostname, DnsFullyQualified and the Physical*
 * variants are the host name; the domain formats are empty */
K32 BOOL GetComputerNameExW(int format, LPWSTR buf, LPDWORD size)
{
    if (format == 2 || format == 6) {                 /* DnsDomain, PhysicalDnsDomain */
        if (!buf || *size < 1) { *size = 1; SetLastError(ERROR_MORE_DATA); return FALSE; }
        buf[0] = 0;
        *size = 0;
        return TRUE;
    }
    if (format < 0 || format > 7) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    WCHAR name[64];
    DWORD n = 64;
    if (!GetComputerNameW(name, &n)) return FALSE;
    if (!buf || *size <= n) { *size = n + 1; SetLastError(ERROR_MORE_DATA); return FALSE; }
    memcpy(buf, name, (n + 1) * 2);
    *size = n;
    return TRUE;
}

/* a supported locale name stays as is; anything else falls back to en-US */
K32 int ResolveLocaleName(LPCWSTR name, LPWSTR buf, int len)
{
    WCHAR def[85];
    if (!name) { GetUserDefaultLocaleName(def, 85); name = def; }
    static const WCHAR en_us[] = { 'e','n','-','U','S',0 };
    const WCHAR *r = LocaleNameToLCID(name, 0) ? name : en_us;
    int n = (int)wcslen(r) + 1;
    if (!buf || !len) return n;
    if (len < n) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(buf, r, n * 2);
    return n;
}

/* ======================================================================
 * Resources: EnumResourceNamesW walks the PE resource directory
 * ====================================================================== */

typedef struct {
    DWORD Characteristics, TimeDateStamp;
    WORD  MajorVersion, MinorVersion, NumberOfNamedEntries, NumberOfIdEntries;
} RES_DIR;
typedef struct { DWORD Name, OffsetToData; } RES_ENTRY;
typedef BOOL (__attribute__((ms_abi)) *ENUMRESNAMEPROCW)(HMODULE, LPCWSTR, LPWSTR, LONG_PTR);

static uint8_t *res_root(HMODULE m, DWORD *size)
{
    uint8_t *b = (uint8_t *)m;
    uint8_t *nt = b + *(LONG *)(b + 0x3C);
    uint8_t *dir = nt + 24 + 112 + 2 * 8;             /* PE32+: data directory 2 */
    DWORD rva = *(DWORD *)dir;
    *size = *(DWORD *)(dir + 4);
    return rva ? b + rva : NULL;
}

static int name_eq(const uint8_t *root, DWORD name, LPCWSTR want)
{
    if (!(name & 0x80000000)) return IS_INTRESOURCE(want) && (WORD)(ULONG_PTR)want == (WORD)name;
    if (IS_INTRESOURCE(want)) return 0;
    const WORD *s = (const WORD *)(root + (name & 0x7FFFFFFF));
    WORD n = s[0];
    if (wcslen(want) != n) return 0;
    for (WORD i = 0; i < n; i++) {
        WCHAR a = s[1 + i], c = want[i];
        if (a >= 'a' && a <= 'z') a -= 32;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (a != c) return 0;
    }
    return 1;
}

K32 BOOL EnumResourceNamesW(HMODULE m, LPCWSTR type, ENUMRESNAMEPROCW fn, LONG_PTR param)
{
    if (!m) m = GetModuleHandleW(NULL);
    DWORD size;
    uint8_t *root = res_root(m, &size);
    if (!root) { SetLastError(ERROR_RESOURCE_TYPE_NOT_FOUND); return FALSE; }
    RES_DIR *d = (RES_DIR *)root;
    RES_ENTRY *e = (RES_ENTRY *)(d + 1);
    int n = d->NumberOfNamedEntries + d->NumberOfIdEntries;
    for (int i = 0; i < n; i++) {
        if (!name_eq(root, e[i].Name, type) || !(e[i].OffsetToData & 0x80000000)) continue;
        RES_DIR *nd = (RES_DIR *)(root + (e[i].OffsetToData & 0x7FFFFFFF));
        RES_ENTRY *ne = (RES_ENTRY *)(nd + 1);
        int nn = nd->NumberOfNamedEntries + nd->NumberOfIdEntries;
        for (int j = 0; j < nn; j++) {
            WCHAR tmp[256];
            LPWSTR name;
            if (ne[j].Name & 0x80000000) {
                const WORD *s = (const WORD *)(root + (ne[j].Name & 0x7FFFFFFF));
                WORD l = s[0] < 255 ? s[0] : 255;
                memcpy(tmp, s + 1, l * 2);
                tmp[l] = 0;
                name = tmp;
            } else {
                name = (LPWSTR)(ULONG_PTR)(WORD)ne[j].Name;
            }
            if (!fn(m, type, name, param)) return TRUE;
        }
        return TRUE;
    }
    SetLastError(ERROR_RESOURCE_TYPE_NOT_FOUND);
    return FALSE;
}

/* ======================================================================
 * GetPrivateProfileStringW: read-only INI lookup (UTF-16LE or UTF-8 file)
 * ====================================================================== */

static WCHAR *ini_load(LPCWSTR file, DWORD *nchars)
{
    HANDLE h = CreateFileW(file, 0x80000000 /* GENERIC_READ */, 3, NULL, 3 /* OPEN_EXISTING */, 0, NULL);
    if (h == (HANDLE)(LONG_PTR)-1) return NULL;
    LARGE_INTEGER sz;
    WCHAR *w = NULL;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart < (1 << 24)) {
        DWORD n = (DWORD)sz.QuadPart, got = 0;
        uint8_t *raw = k32_alloc(n + 2);
        if (raw && ReadFile(h, raw, n, &got, NULL)) {
            raw[got] = raw[got + 1 < n + 2 ? got + 1 : got] = 0;
            if (got >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
                w = k32_alloc(got);
                if (w) { memcpy(w, raw + 2, got - 2); *nchars = (got - 2) / 2; w[*nchars] = 0; }
            } else {
                uint8_t *s = raw;
                if (got >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF) { s += 3; got -= 3; }
                w = k32_alloc((got + 1) * 2);
                if (w) { *nchars = (DWORD)MultiByteToWideChar(65001, 0, (char *)s, (int)got, w, (int)got); w[*nchars] = 0; }
            }
        }
        if (raw) k32_free(raw);
    }
    CloseHandle(h);
    return w;
}

static int ieq(const WCHAR *a, int na, LPCWSTR b)
{
    if ((int)wcslen(b) != na) return 0;
    for (int i = 0; i < na; i++) {
        WCHAR x = a[i], y = b[i];
        if (x >= 'a' && x <= 'z') x -= 32;
        if (y >= 'a' && y <= 'z') y -= 32;
        if (x != y) return 0;
    }
    return 1;
}

static void trim(const WCHAR **s, int *n)
{
    while (*n && (**s == ' ' || **s == '\t')) { (*s)++; (*n)--; }
    while (*n && ((*s)[*n - 1] == ' ' || (*s)[*n - 1] == '\t' || (*s)[*n - 1] == '\r')) (*n)--;
}

/* append one string to a double-NUL list; returns FALSE once full */
static BOOL put_list(LPWSTR buf, DWORD size, DWORD *pos, const WCHAR *s, int n)
{
    if (*pos + n + 2 > size) return FALSE;
    memcpy(buf + *pos, s, n * 2);
    *pos += n;
    buf[(*pos)++] = 0;
    return TRUE;
}

K32 DWORD GetPrivateProfileStringW(LPCWSTR app, LPCWSTR key, LPCWSTR def, LPWSTR buf, DWORD size, LPCWSTR file)
{
    if (!buf || !size) return 0;
    if (!def) def = (LPCWSTR)L"";
    DWORD nchars = 0, pos = 0;
    WCHAR *text = file ? ini_load(file, &nchars) : NULL;
    int in_app = 0, found = 0;
    for (DWORD i = 0; text && i < nchars && !found;) {
        DWORD j = i;
        while (j < nchars && text[j] != '\n') j++;
        const WCHAR *l = text + i;
        int n = (int)(j - i);
        i = j + 1;
        trim(&l, &n);
        if (!n || l[0] == ';') continue;
        if (l[0] == '[') {
            int e = 1;
            while (e < n && l[e] != ']') e++;
            const WCHAR *sec = l + 1;
            int sn = e - 1;
            trim(&sec, &sn);
            if (!app) { if (!put_list(buf, size, &pos, sec, sn)) break; continue; }
            in_app = ieq(sec, sn, app);
            continue;
        }
        if (!app || !in_app) continue;
        int eq = 0;
        while (eq < n && l[eq] != '=') eq++;
        const WCHAR *k = l, *v = l + (eq < n ? eq + 1 : n);
        int kn = eq, vn = eq < n ? n - eq - 1 : 0;
        trim(&k, &kn);
        trim(&v, &vn);
        if (!key) { if (!put_list(buf, size, &pos, k, kn)) break; continue; }
        if (!ieq(k, kn, key)) continue;
        if (vn >= 2 && (v[0] == '"' || v[0] == '\'') && v[vn - 1] == v[0]) { v++; vn -= 2; }
        if ((DWORD)vn >= size) vn = (int)size - 1;
        memcpy(buf, v, vn * 2);
        buf[vn] = 0;
        pos = (DWORD)vn;
        found = 1;
    }
    if (text) k32_free(text);
    if (!app || !key) {                               /* list form: double NUL */
        if (size >= 2) { buf[pos] = 0; buf[pos + 1 < size ? pos + 1 : pos] = 0; }
        return pos;
    }
    if (!found) {
        DWORD n = (DWORD)wcslen(def);
        if (n >= size) n = size - 1;
        memcpy(buf, def, n * 2);
        buf[n] = 0;
        pos = n;
    }
    return pos;
}

K32 DWORD GetPrivateProfileStringA(LPCSTR app, LPCSTR key, LPCSTR def, LPSTR buf, DWORD size, LPCSTR file)
{
    WCHAR *wa = app ? k32_a_to_w(app) : NULL, *wk = key ? k32_a_to_w(key) : NULL;
    WCHAR *wd = def ? k32_a_to_w(def) : NULL, *wf = file ? k32_a_to_w(file) : NULL;
    WCHAR *wb = size ? k32_alloc(size * 2) : NULL;
    DWORD n = wb ? GetPrivateProfileStringW(wa, wk, wd, wb, size, wf) : 0;
    DWORD out = 0;
    if (wb && size) {
        ULONG bytes = 0;
        RtlUnicodeToUTF8N(buf, size - 1, &bytes, wb, (n + (!app || !key ? 1 : 0)) * 2);
        out = bytes;
        buf[out < size ? out : size - 1] = 0;
        if (!app || !key) out = n;
    }
    if (wa) k32_free(wa);
    if (wk) k32_free(wk);
    if (wd) k32_free(wd);
    if (wf) k32_free(wf);
    if (wb) k32_free(wb);
    return out;
}

/* ======================================================================
 * Serial ports: there are none, so no handle is ever a comm device
 * ====================================================================== */

#define COMM_FAIL { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
K32 BOOL ClearCommError(HANDLE h, LPDWORD errors, LPVOID stat) { (void)h; (void)errors; (void)stat; COMM_FAIL }
K32 BOOL EscapeCommFunction(HANDLE h, DWORD fn) { (void)h; (void)fn; COMM_FAIL }
K32 BOOL GetCommModemStatus(HANDLE h, LPDWORD st) { (void)h; (void)st; COMM_FAIL }
K32 BOOL GetCommState(HANDLE h, LPVOID dcb) { (void)h; (void)dcb; COMM_FAIL }
K32 BOOL SetCommState(HANDLE h, LPVOID dcb) { (void)h; (void)dcb; COMM_FAIL }
K32 BOOL SetCommTimeouts(HANDLE h, LPVOID t) { (void)h; (void)t; COMM_FAIL }
K32 BOOL PurgeComm(HANDLE h, DWORD flags) { (void)h; (void)flags; COMM_FAIL }

/* ======================================================================
 * Named pipe peers: the host pipe does not carry the peer's pid
 * ====================================================================== */

K32 BOOL GetNamedPipeClientProcessId(HANDLE pipe, PULONG pid)
{
    (void)pipe; (void)pid;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

K32 BOOL GetNamedPipeServerProcessId(HANDLE pipe, PULONG pid)
{
    (void)pipe; (void)pid;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

/* ---------------- Chromium probes (phase 10) ---------------- */

PVOID FlsGetValue(DWORD i);
K32 PVOID FlsGetValue2(DWORD i) { return FlsGetValue(i); }

/* 64-bit only: no WOW64, native machine AMD64 */
K32 BOOL IsWow64Process2(HANDLE process, USHORT *machine, USHORT *native)
{
    (void)process;
    if (machine) *machine = 0;                        /* IMAGE_FILE_MACHINE_UNKNOWN: not WOW64 */
    if (native) *native = 0x8664;
    return TRUE;
}

K32 BOOL GetFileInformationByName(LPCWSTR name, int cls, void *buf, ULONG len)
{
    (void)name; (void)cls; (void)buf; (void)len;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

K32 BOOL CompareObjectHandles(HANDLE a, HANDLE b) { return a == b; }

/* interrupt time in 100 ns units; the system never sleeps, so biased = unbiased */
K32 void QueryUnbiasedInterruptTimePrecise(ULONGLONG *t)
{
    LARGE_INTEGER c, f;
    NtQueryPerformanceCounter(&c, &f);
    *t = (ULONGLONG)(c.QuadPart / f.QuadPart) * 10000000ull + (ULONGLONG)(c.QuadPart % f.QuadPart) * 10000000ull / (ULONGLONG)f.QuadPart;
}
K32 BOOL QueryUnbiasedInterruptTime(ULONGLONG *t) { QueryUnbiasedInterruptTimePrecise(t); return TRUE; }
K32 void QueryInterruptTimePrecise(ULONGLONG *t) { QueryUnbiasedInterruptTimePrecise(t); }
K32 void QueryInterruptTime(ULONGLONG *t) { QueryUnbiasedInterruptTimePrecise(t); }

/* thread names go to the host thread (/proc/<pid>/task/<tid>/comm: top, btop, gdb);
 * GetThreadDescription still answers an empty name */
HLOCAL LocalAlloc(UINT flags, SIZE_T size);
K32 HRESULT SetThreadDescription(HANDLE thread, LPCWSTR desc)
{
    UNICODE_STRING us = { 0, 0, (PWSTR)desc };
    size_t n = 0;
    while (desc && desc[n] && n < 0x7FFF) n++;
    us.Length = us.MaximumLength = (USHORT)(n * sizeof(WCHAR));
    NTSTATUS st = NtSetInformationThread(thread, 38 /* ThreadNameInformation */, &us, sizeof us);
    return NT_SUCCESS(st) ? 0 : (HRESULT)(0x10000000 | st);   /* HRESULT_FROM_NT */
}
K32 HRESULT GetThreadDescription(HANDLE thread, LPWSTR *desc)
{
    (void)thread;
    *desc = LocalAlloc(0x40, sizeof(WCHAR));
    return *desc ? 0 : (HRESULT)0x8007000E;
}

/* app model policies: a desktop (not packaged) app */
K32 LONG AppPolicyGetThreadInitializationType(HANDLE token, int *policy) { (void)token; *policy = 0; return 0; }
K32 LONG AppPolicyGetProcessTerminationMethod(HANDLE token, int *policy) { (void)token; *policy = 0; return 0; }
K32 LONG AppPolicyGetWindowingModel(HANDLE token, int *policy) { (void)token; *policy = 2; /* ClassicDesktop */ return 0; }

/* idle, kernel (idle included, as on Windows) and user time over all CPUs */
K32 BOOL GetSystemTimes(LPFILETIME idle, LPFILETIME kernel, LPFILETIME user)
{
    static struct { int64_t idle, kernel, user, dpc, intr; ULONG count, pad; } cpu[256];
    ULONG len = 0;
    NTSTATUS st = NtQuerySystemInformation(8, cpu, sizeof cpu, &len);
    if (!NT_SUCCESS(st)) { SetLastError(RtlNtStatusToDosError(st)); return FALSE; }
    int64_t ti = 0, tk = 0, tu = 0;
    for (ULONG i = 0; i < len / sizeof cpu[0]; i++) { ti += cpu[i].idle; tk += cpu[i].kernel; tu += cpu[i].user; }
    if (idle)   { idle->dwLowDateTime = (DWORD)ti; idle->dwHighDateTime = (DWORD)(ti >> 32); }
    if (kernel) { kernel->dwLowDateTime = (DWORD)tk; kernel->dwHighDateTime = (DWORD)(tk >> 32); }
    if (user)   { user->dwLowDateTime = (DWORD)tu; user->dwHighDateTime = (DWORD)(tu >> 32); }
    return TRUE;
}

/* the console is not shared with other processes */
K32 DWORD GetConsoleProcessList(DWORD *list, DWORD count)
{
    if (count) list[0] = GetCurrentProcessId();
    return 1;
}

K32 BOOL GetAppContainerNamedObjectPath(HANDLE token, void *sid, ULONG len, LPWSTR path, ULONG *ret)
{
    (void)token; (void)sid; (void)len; (void)path; (void)ret;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}
