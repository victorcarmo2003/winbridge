/* dnd_basic.c - files dropped from another program (WB_SHOT_DIR/drop plays
 * the drag): RegisterDragDrop, then the target gets DragEnter, DragOver and
 * Drop with a data object that offers CF_HDROP, as Qt's QWindowsOleDropTarget
 * reads it. WBTEST_DROP_CTL: the control file (Windows path),
 * WBTEST_DROP_UNIX: the file to drop, WBTEST_DROP_WIN: its expected Windows path.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "testlib.h"
#include <ole2.h>
#include <shlobj.h>

TESTLIB_CRT

static int enters, overs, leaves, drops, enum_hdrop, got_path;
static WCHAR want[512], got[512];

static HRESULT STDMETHODCALLTYPE t_qi(IDropTarget *s, REFIID r, void **o) { (void)r; *o = s; return S_OK; }
static ULONG STDMETHODCALLTYPE t_addref(IDropTarget *s) { (void)s; return 2; }
static ULONG STDMETHODCALLTYPE t_release(IDropTarget *s) { (void)s; return 1; }

static void read_files(IDataObject *d)
{
    IEnumFORMATETC *e = NULL;
    if (d->lpVtbl->EnumFormatEtc(d, DATADIR_GET, &e) == S_OK && e) {
        FORMATETC f;
        ULONG n;
        while (e->lpVtbl->Next(e, 1, &f, &n) == S_OK && n == 1) if (f.cfFormat == CF_HDROP) enum_hdrop = 1;
        e->lpVtbl->Release(e);
    }
    FORMATETC f = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM m;
    memset(&m, 0, sizeof m);
    if (d->lpVtbl->QueryGetData(d, &f) != S_OK || d->lpVtbl->GetData(d, &f, &m) != S_OK) return;
    const BYTE *p = GlobalLock(m.hGlobal);
    const DROPFILES *df = (const DROPFILES *)p;
    if (p && df->fWide) {
        const WCHAR *w = (const WCHAR *)(p + df->pFiles);
        int i = 0;
        while (w[i] && i < 511) { got[i] = w[i]; i++; }
        got[i] = 0;
        got_path = lstrcmpiW(got, want) == 0 && w[i + 1] == 0;
    }
    GlobalUnlock(m.hGlobal);
    ReleaseStgMedium(&m);
}

static HRESULT STDMETHODCALLTYPE t_enter(IDropTarget *s, IDataObject *d, DWORD k, POINTL pt, DWORD *eff)
{
    (void)s; (void)k; (void)pt;
    enters++;
    read_files(d);
    *eff = DROPEFFECT_COPY;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE t_over(IDropTarget *s, DWORD k, POINTL pt, DWORD *eff) { (void)s; (void)k; (void)pt; overs++; *eff = DROPEFFECT_COPY; return S_OK; }
static HRESULT STDMETHODCALLTYPE t_leave(IDropTarget *s) { (void)s; leaves++; return S_OK; }
static HRESULT STDMETHODCALLTYPE t_drop(IDropTarget *s, IDataObject *d, DWORD k, POINTL pt, DWORD *eff)
{
    (void)s; (void)k; (void)pt;
    drops++;
    got_path = 0;
    read_files(d);
    *eff = DROPEFFECT_COPY;
    PostQuitMessage(0);
    return S_OK;
}

static IDropTargetVtbl tvt = { t_qi, t_addref, t_release, t_enter, t_over, t_leave, t_drop };
static IDropTarget target = { &tvt };

static void hex(char *o, unsigned long long v) { const char *d = "0123456789abcdef"; char t[20]; int n = 0; do { t[n++] = d[v & 15]; v >>= 4; } while (v); while (n) *o++ = t[--n]; *o = 0; }

void start(void)
{
    WCHAR ctl[512], unixw[512];
    char line[1200];
    GetEnvironmentVariableW(L"WBTEST_DROP_CTL", ctl, 512);
    GetEnvironmentVariableW(L"WBTEST_DROP_UNIX", unixw, 512);
    GetEnvironmentVariableW(L"WBTEST_DROP_WIN", want, 512);

    t_check(OleInitialize(NULL) == S_OK, "OleInitialize", 0);
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = L"WbDnd";
    RegisterClassW(&wc);
    HWND top = CreateWindowExW(0, L"WbDnd", L"dnd", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 400, 300, NULL, NULL, NULL, NULL);
    HWND child = CreateWindowExW(0, L"WbDnd", L"", WS_CHILD | WS_VISIBLE, 50, 50, 200, 150, top, NULL, NULL, NULL);
    t_check(RegisterDragDrop(top, &target) == S_OK, "RegisterDragDrop", 0);
    t_check(RegisterDragDrop(top, &target) == DRAGDROP_E_ALREADYREGISTERED, "second RegisterDragDrop: already registered", 0);

    /* drop at 120,120 of the client area: over the child, which has no target, so the top-level's gets it */
    hex(line, (unsigned long long)(ULONG_PTR)top);
    char *e = line + t_strlen(line);
    const char *rest = " 120 120\n";
    while (*rest) *e++ = *rest++;
    e += WideCharToMultiByte(CP_UTF8, 0, unixw, -1, e, 600, NULL, NULL) - 1;
    *e++ = '\n';
    HANDLE f = CreateFileW(ctl, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD w;
    WriteFile(f, line, (DWORD)(e - line), &w, NULL);
    CloseHandle(f);

    SetTimer(NULL, 0, 10000, NULL);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_TIMER && !m.hwnd) break;
        DispatchMessageW(&m);
    }
    t_check(enters == 1, "DragEnter once", enters);
    t_check(overs >= 1, "DragOver", overs);
    t_check(drops == 1 && leaves == 0, "Drop, no DragLeave", drops);
    t_check(enum_hdrop, "EnumFormatEtc offers CF_HDROP", 0);
    t_check(got_path, "CF_HDROP has the file as a Windows path", 0);
    t_check(RevokeDragDrop(top) == S_OK && RevokeDragDrop(top) == DRAGDROP_E_NOTREGISTERED, "RevokeDragDrop", 0);
    DestroyWindow(child);
    DestroyWindow(top);
    t_out(t_failures ? "dnd_basic: FAILED\n" : "dnd_basic: all passed\n");
    ExitProcess(t_failures != 0);
}
