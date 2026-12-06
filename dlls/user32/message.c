/* message.c - user32: calling window procedures (with ANSI conversion),
 * sending, posting and retrieving messages, waiting, timers, the default
 * window procedure, focus/activation/capture and keyboard state.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "wb/keymap.h"
#include "user32.h"

#define STATUS_TIMEOUT_ ((NTSTATUS)0x00000102)
#define HWND_BROADCAST  ((uintptr_t)0xFFFF)
#define WM_CAPTURECHANGED 0x0215
#define WM_SYSTIMER     0x0118
#define WM_SETICON      0x0080

/* last retrieved message of the process (GetMessageTime/GetMessagePos) */
static DWORD last_time;
static POINT last_pt;

/* ---------------- ANSI <-> Unicode message conversion ---------------- */

typedef struct {
    WPARAM wp;
    LPARAM lp;
    WPARAM owp;
    LPARAM olp;
    void  *mem, *mem2;
    int    gettext;
    union { CREATESTRUCTA a; CREATESTRUCTW w; } cs;
} xconv;

static char *w_to_a_str(LPCWSTR s)
{
    if (!s || IS_INTRESOURCE(s)) return (char *)s;
    int n = WideCharToMultiByte(0, 0, s, -1, NULL, 0, NULL, NULL);
    char *a = u_malloc((size_t)(n > 0 ? n : 1));
    if (a && n > 0) WideCharToMultiByte(0, 0, s, -1, a, n, NULL, NULL);
    return a;
}

static int is_char_msg(UINT m) { return m == WM_CHAR || m == WM_SYSCHAR || m == WM_DEADCHAR || m == WM_SYSDEADCHAR; }

static WPARAM char_w_to_a(WPARAM wp)
{
    WCHAR c = (WCHAR)wp;
    char b[4] = { 0 };
    if (c < 0x80) return wp;
    if (WideCharToMultiByte(0, 0, &c, 1, b, sizeof b, NULL, NULL) <= 0) return '?';
    return (WPARAM)(BYTE)b[0];
}

static WPARAM char_a_to_w(WPARAM wp)
{
    char c = (char)wp;
    WCHAR w = 0;
    if ((BYTE)c < 0x80) return wp & 0xFF;
    if (MultiByteToWideChar(0, 0, &c, 1, &w, 1) <= 0) return '?';
    return w;
}

/* Unicode message -> what an ANSI procedure expects */
static void conv_w_to_a(xconv *c, UINT msg, WPARAM wp, LPARAM lp)
{
    memset(c, 0, sizeof *c);
    c->wp = c->owp = wp;
    c->lp = c->olp = lp;
    switch (msg) {
    case WM_NCCREATE:
    case WM_CREATE:
        if (lp) {
            const CREATESTRUCTW *w = (const CREATESTRUCTW *)lp;
            memcpy(&c->cs.a, w, sizeof c->cs.a);
            c->cs.a.lpszName = c->mem = w_to_a_str(w->lpszName);
            c->cs.a.lpszClass = c->mem2 = w_to_a_str(w->lpszClass);
            c->lp = (LPARAM)&c->cs.a;
        }
        break;
    case WM_SETTEXT:
        c->lp = (LPARAM)(c->mem = w_to_a_str((LPCWSTR)lp));
        break;
    case WM_GETTEXT:
        if (lp && wp) {
            c->wp = wp * 2;                          /* room for double-byte characters */
            c->lp = (LPARAM)(c->mem = u_malloc(c->wp + 1));
            c->gettext = 1;
        }
        break;
    default:
        if (is_char_msg(msg)) c->wp = char_w_to_a(wp);
    }
}

static LRESULT conv_w_to_a_done(xconv *c, LRESULT r)
{
    if (c->gettext && c->mem) {
        WCHAR *out = (WCHAR *)c->olp;
        int n = MultiByteToWideChar(0, 0, c->mem, -1, out, (int)c->owp);
        if (n <= 0) { out[c->owp - 1] = 0; n = wstrlen(out) + 1; }
        r = n - 1;
    }
    free_conv(c->mem, (void *)c->olp);
    if (c->mem2 && !IS_INTRESOURCE(c->mem2)) u_free(c->mem2);
    return r;
}

/* ANSI message (from an A function) -> Unicode */
static void conv_a_to_w(xconv *c, UINT msg, WPARAM wp, LPARAM lp)
{
    memset(c, 0, sizeof *c);
    c->wp = c->owp = wp;
    c->lp = c->olp = lp;
    switch (msg) {
    case WM_NCCREATE:
    case WM_CREATE:
        if (lp) {
            const CREATESTRUCTA *a = (const CREATESTRUCTA *)lp;
            memcpy(&c->cs.w, a, sizeof c->cs.w);
            c->cs.w.lpszName = c->mem = a_to_w(a->lpszName);
            c->cs.w.lpszClass = c->mem2 = a_to_w(a->lpszClass);
            c->lp = (LPARAM)&c->cs.w;
        }
        break;
    case WM_SETTEXT:
        c->lp = (LPARAM)(c->mem = a_to_w((LPCSTR)lp));
        break;
    case WM_GETTEXT:
        if (lp && wp) {
            c->lp = (LPARAM)(c->mem = u_malloc((wp + 1) * sizeof(WCHAR)));
            c->gettext = 1;
        }
        break;
    default:
        if (is_char_msg(msg)) c->wp = char_a_to_w(wp);
    }
}

static LRESULT conv_a_to_w_done(xconv *c, LRESULT r)
{
    if (c->gettext && c->mem) {
        char *out = (char *)c->olp;
        int n = WideCharToMultiByte(0, 0, c->mem, -1, out, (int)c->owp, NULL, NULL);
        if (n <= 0) { out[c->owp - 1] = 0; n = 1; while (out[n - 1]) n++; }
        r = n - 1;
    }
    free_conv(c->mem, (void *)c->olp);
    if (c->mem2 && !IS_INTRESOURCE(c->mem2)) u_free(c->mem2);
    return r;
}

/* ---------------- calling window procedures ---------------- */

LRESULT call_proc(WNDPROC proc, int ansi, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!proc) return 0;
    if (!ansi) return proc(hwnd, msg, wp, lp);
    xconv c;
    conv_w_to_a(&c, msg, wp, lp);
    LRESULT r = proc(hwnd, msg, c.wp, c.lp);
    return conv_w_to_a_done(&c, r);
}

LRESULT call_window(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    uint64_t proc = 0;
    if (!NT_SUCCESS(NtUserGetWindowLong(hwnd, GWLP_WNDPROC, &proc))) return 0;
    wininfo *wi = win_info(hwnd);
    return call_proc((WNDPROC)(uintptr_t)proc, wi ? wi->ansi : 0, hwnd, msg, wp, lp);
}

USER LRESULT CallWindowProcW(WNDPROC proc, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return proc ? proc(hwnd, msg, wp, lp) : 0;
}

USER LRESULT CallWindowProcA(WNDPROC proc, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return proc ? proc(hwnd, msg, wp, lp) : 0;
}

/* ---------------- sending ---------------- */

LRESULT send_w(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if ((uintptr_t)hwnd == HWND_BROADCAST || (uintptr_t)hwnd == WB_HWND_DESKTOP) return 0;
    uint64_t result = 0;
    wb_msg in;
    ULONG kind = 0;
    NTSTATUS st = NtUserSendMessage(hwnd, msg, wp, (ULONG_PTR)lp, 0, &result, &in, &kind);
    for (;;) {
        if (!NT_SUCCESS(st)) { set_nt_error(st); return 0; }
        if (kind == WB_SEND_LOCAL) return call_window(hwnd, msg, wp, lp);
        if (kind == WB_SEND_DONE) return (LRESULT)result;
        /* a message sent to this thread while we wait: run it, reply, keep waiting */
        LRESULT r = call_window(hwnd_of(in.hwnd), in.message, in.wparam, (LPARAM)in.lparam);
        NtUserReplyMessage((ULONG_PTR)r);
        st = NtUserSendMessage(hwnd, msg, wp, (ULONG_PTR)lp, WB_SM_CONTINUE, &result, &in, &kind);
    }
}

USER LRESULT SendMessageW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) { return send_w(hwnd, msg, wp, lp); }

USER LRESULT SendMessageA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    xconv c;
    conv_a_to_w(&c, msg, wp, lp);
    LRESULT r = send_w(hwnd, msg, c.wp, c.lp);
    return conv_a_to_w_done(&c, r);
}

USER BOOL SendNotifyMessageW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    uint64_t result;
    ULONG kind = 0;
    NTSTATUS st = NtUserSendMessage(hwnd, msg, wp, (ULONG_PTR)lp, WB_SM_NOTIFY, &result, NULL, &kind);
    if (!NT_SUCCESS(st)) { set_nt_error(st); return FALSE; }
    if (kind == WB_SEND_LOCAL) call_window(hwnd, msg, wp, lp);
    return TRUE;
}

USER BOOL SendNotifyMessageA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return SendNotifyMessageW(hwnd, msg, is_char_msg(msg) ? char_a_to_w(wp) : wp, lp);
}

USER LRESULT SendMessageTimeoutW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT flags, UINT timeout, DWORD_PTR *result)
{
    (void)flags; (void)timeout;
    if (!win_valid(hwnd)) { set_error(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    LRESULT r = send_w(hwnd, msg, wp, lp);
    if (result) *result = (DWORD_PTR)r;
    return 1;
}

USER LRESULT SendMessageTimeoutA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT flags, UINT timeout, DWORD_PTR *result)
{
    (void)flags; (void)timeout;
    if (!win_valid(hwnd)) { set_error(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    LRESULT r = SendMessageA(hwnd, msg, wp, lp);
    if (result) *result = (DWORD_PTR)r;
    return 1;
}

typedef void (*SENDASYNCPROC)(HWND, UINT, ULONG_PTR, LRESULT);

USER BOOL SendMessageCallbackW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, SENDASYNCPROC cb, ULONG_PTR data)
{
    LRESULT r = send_w(hwnd, msg, wp, lp);
    if (cb) cb(hwnd, msg, data, r);
    return TRUE;
}

USER BOOL InSendMessage(void) { return FALSE; }
USER DWORD InSendMessageEx(void *reserved) { (void)reserved; return 0; }
USER BOOL ReplyMessage(LRESULT r) { (void)r; return FALSE; }

/* ---------------- posting ---------------- */

USER BOOL PostMessageW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if ((uintptr_t)hwnd == HWND_BROADCAST) return TRUE;
    NTSTATUS st = NtUserPostMessage(hwnd, msg, wp, (ULONG_PTR)lp);
    if (!NT_SUCCESS(st)) { set_nt_error(st); return FALSE; }
    return TRUE;
}

USER BOOL PostMessageA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return PostMessageW(hwnd, msg, is_char_msg(msg) ? char_a_to_w(wp) : wp, lp);
}

USER BOOL PostThreadMessageW(DWORD tid, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_QUIT && tid == 0) { set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    NTSTATUS st = NtUserPostThreadMessage(tid, msg, wp, (ULONG_PTR)lp);
    if (!NT_SUCCESS(st)) { set_error(ERROR_INVALID_PARAMETER); return FALSE; }   /* ERROR_INVALID_THREAD_ID */
    return TRUE;
}

USER BOOL PostThreadMessageA(DWORD tid, UINT msg, WPARAM wp, LPARAM lp)
{
    return PostThreadMessageW(tid, msg, is_char_msg(msg) ? char_a_to_w(wp) : wp, lp);
}

USER void PostQuitMessage(int code) { NtUserPostThreadMessage(0, WM_QUIT, (ULONG_PTR)(LONG_PTR)code, 0); }

/* ---------------- retrieving ---------------- */

/* 1 message, 0 nothing (peek), -1 error; sent messages are dispatched on the way */
static int get_msg(MSG *msg, HWND hwnd, UINT min, UINT max, ULONG flags)
{
    for (;;) {
        ULONG kind = 0;
        NTSTATUS st = NtUserGetMessage(msg, hwnd, min, max, flags, &kind);
        if (st == STATUS_TIMEOUT_) return 0;
        if (!NT_SUCCESS(st)) { set_nt_error(st); return -1; }
        if (kind == WB_MSG_SENT) {
            LRESULT r = call_window(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            NtUserReplyMessage((ULONG_PTR)r);
            continue;
        }
        if (flags & WB_GM_REMOVE) {
            last_time = msg->time;
            last_pt = msg->pt;
            nc_translate(msg);
        }
        hooks_getmessage(msg, (flags & WB_GM_REMOVE) != 0);
        return 1;
    }
}

static int bad_filter(HWND hwnd)
{
    if (!hwnd || (intptr_t)hwnd == -1 || win_valid(hwnd)) return 0;
    set_error(ERROR_INVALID_WINDOW_HANDLE);
    return 1;
}

USER BOOL GetMessageW(MSG *msg, HWND hwnd, UINT min, UINT max)
{
    if (!msg || bad_filter(hwnd)) return -1;
    if (get_msg(msg, hwnd, min, max, WB_GM_REMOVE | WB_GM_WAIT) < 0) return -1;
    return msg->message != WM_QUIT;
}

USER BOOL GetMessageA(MSG *msg, HWND hwnd, UINT min, UINT max)
{
    BOOL r = GetMessageW(msg, hwnd, min, max);
    if (r > 0 && is_char_msg(msg->message)) msg->wParam = char_w_to_a(msg->wParam);
    return r;
}

USER BOOL PeekMessageW(MSG *msg, HWND hwnd, UINT min, UINT max, UINT flags)
{
    if (!msg || bad_filter(hwnd)) return FALSE;
    return get_msg(msg, hwnd, min, max, (flags & PM_REMOVE) ? WB_GM_REMOVE : 0) > 0;
}

USER BOOL PeekMessageA(MSG *msg, HWND hwnd, UINT min, UINT max, UINT flags)
{
    BOOL r = PeekMessageW(msg, hwnd, min, max, flags);
    if (r && is_char_msg(msg->message)) msg->wParam = char_w_to_a(msg->wParam);
    return r;
}

USER BOOL GetKeyboardState(BYTE *keys);

USER BOOL TranslateMessage(const MSG *msg)
{
    ULONG posted = 0;
    if (!msg || (msg->message != WM_KEYDOWN && msg->message != WM_SYSKEYDOWN)) return FALSE;
    NtUserTranslateMessage((PVOID)msg, &posted);
    if (posted == 2) {
        /* a PostMessage'd key: Windows makes the char from the key state */
        BYTE keys[256];
        GetKeyboardState(keys);
        WCHAR c = us_char((UINT)msg->wParam, keys);
        if (!c) return FALSE;
        PostMessageW(msg->hwnd, msg->message == WM_KEYDOWN ? WM_CHAR : WM_SYSCHAR, c, msg->lParam);
    }
    return posted != 0;
}

HMODULE GetModuleHandleW(LPCWSTR name);                 /* kernel32 */
void   *GetProcAddress(HMODULE m, const char *name);
HANDLE  GlobalAlloc(UINT, SIZE_T);
LPVOID  GlobalLock(HANDLE);
BOOL    GlobalUnlock(HANDLE);
HANDLE  GlobalFree(HANDLE);

/* a drag of files from another program (WB_WM_DND): ole32 calls the
 * IDropTarget of the window under the cursor. On enter it gets the files
 * as a CF_HDROP HGLOBAL, which it then owns. Without ole32 nobody
 * registered a drop target, so there is nothing to do. */
static void dnd_message(const MSG *msg)
{
    HMODULE ole = GetModuleHandleW(L"ole32.dll");
    void (*fn)(HWND, WPARAM, LPARAM, HANDLE) = ole ? (void (*)(HWND, WPARAM, LPARAM, HANDLE))GetProcAddress(ole, "WbDndMessage") : NULL;
    if (!fn) return;
    HANDLE files = NULL;
    if (msg->wParam == WB_DND_ENTER) {
        ULONG size = 0;
        NtUserWbClipboard(WB_CB_DND, NULL, 0, NULL, 0, &size);
        if (size && (files = GlobalAlloc(0x0002 /* GMEM_MOVEABLE */, size))) {
            void *p = GlobalLock(files);
            NTSTATUS st = p ? NtUserWbClipboard(WB_CB_DND, NULL, 0, p, size, &size) : STATUS_NO_MEMORY;
            GlobalUnlock(files);
            if (!NT_SUCCESS(st)) { GlobalFree(files); files = NULL; }
        }
        if (!files) return;
    }
    fn(msg->hwnd, msg->wParam, msg->lParam, files);
}

static LRESULT dispatch(const MSG *msg, WPARAM wp)
{
    if (msg->message == WB_WM_DND) { dnd_message(msg); return 0; }
    if ((msg->message == WM_TIMER || msg->message == WM_SYSTIMER) && msg->lParam) {
        ((TIMERPROC)(uintptr_t)msg->lParam)(msg->hwnd, msg->message, msg->wParam, GetTickCount());
        return 0;
    }
    if (!msg->hwnd) return 0;
    if (!win_valid(msg->hwnd)) { set_error(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    return call_window(msg->hwnd, msg->message, wp, msg->lParam);
}

USER LRESULT DispatchMessageW(const MSG *msg) { return msg ? dispatch(msg, msg->wParam) : 0; }

USER LRESULT DispatchMessageA(const MSG *msg)
{
    if (!msg) return 0;
    return dispatch(msg, is_char_msg(msg->message) ? char_a_to_w(msg->wParam) : msg->wParam);
}

USER DWORD GetMessageTime(void) { return last_time; }
USER DWORD GetMessagePos(void) { return (DWORD)MAKELONG((WORD)last_pt.x, (WORD)last_pt.y); }
USER LPARAM GetMessageExtraInfo(void) { return 0; }

/* ---------------- waiting ---------------- */

static uint32_t queue_status(void)
{
    uint64_t qs = 0;
    NtUserGetThreadState(WB_TS_QUEUE_STATUS, &qs);
    return (uint32_t)qs;
}

USER DWORD GetQueueStatus(UINT flags)
{
    uint32_t qs = queue_status() & flags;
    return (qs << 16) | qs;
}

USER BOOL GetInputState(void) { return (queue_status() & (QS_KEY | QS_MOUSEBUTTON)) != 0; }

USER DWORD MsgWaitForMultipleObjectsEx(DWORD count, const HANDLE *handles, DWORD timeout, DWORD mask, DWORD flags)
{
    HANDLE all[64];
    uint64_t qev = 0;
    if (count > 63) { set_error(ERROR_INVALID_PARAMETER); return WAIT_FAILED; }
    if (!NT_SUCCESS(NtUserGetThreadState(WB_TS_QUEUE_EVENT, &qev))) return WAIT_FAILED;
    if ((flags & MWMO_INPUTAVAILABLE) && (queue_status() & mask)) return WAIT_OBJECT_0 + count;
    for (DWORD i = 0; i < count; i++) all[i] = handles[i];
    all[count] = (HANDLE)(uintptr_t)qev;

    /* timers are not queued: wait no longer than the next one */
    DWORD wait = timeout;
    int by_timer = 0;
    if (mask & QS_TIMER) {
        uint64_t next = ~(uint64_t)0;
        NtUserGetThreadState(WB_TS_NEXT_TIMER, &next);
        if (next != ~(uint64_t)0 && (timeout == INFINITE || next < timeout)) { wait = (DWORD)next; by_timer = 1; }
    }
    if (by_timer && wait == 0) return WAIT_OBJECT_0 + count;
    DWORD r = WaitForMultipleObjectsEx(count + 1, all, (flags & MWMO_WAITALL) != 0, wait, (flags & MWMO_ALERTABLE) != 0);
    if (r == WAIT_TIMEOUT && by_timer) return WAIT_OBJECT_0 + count;
    return r;
}

USER DWORD MsgWaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL all, DWORD timeout, DWORD mask)
{
    return MsgWaitForMultipleObjectsEx(count, handles, timeout, mask, all ? MWMO_WAITALL : 0);
}

USER BOOL WaitMessage(void)
{
    return MsgWaitForMultipleObjectsEx(0, NULL, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE) != WAIT_FAILED;
}

USER DWORD WaitForInputIdle(HANDLE process, DWORD ms) { (void)process; (void)ms; return 0; }

/* ---------------- timers ---------------- */

USER UINT_PTR SetTimer(HWND hwnd, UINT_PTR id, UINT elapse, TIMERPROC proc)
{
    uint64_t out = 0;
    NTSTATUS st = NtUserSetTimer(hwnd, id, elapse, (PVOID)proc, &out);
    if (!NT_SUCCESS(st)) { set_nt_error(st); return 0; }
    return hwnd ? (id ? id : 1) : (UINT_PTR)out;
}

USER UINT_PTR SetCoalescableTimer(HWND hwnd, UINT_PTR id, UINT elapse, TIMERPROC proc, ULONG tolerance)
{
    (void)tolerance;
    return SetTimer(hwnd, id, elapse, proc);
}

USER BOOL KillTimer(HWND hwnd, UINT_PTR id)
{
    NTSTATUS st = NtUserKillTimer(hwnd, id);
    if (!NT_SUCCESS(st)) { set_error(1034); return FALSE; }   /* ERROR_INVALID_TIMER_ID */
    return TRUE;
}

/* ---------------- registered messages ---------------- */

static WCHAR *reg_names[256];
static int nreg;

USER UINT RegisterWindowMessageW(LPCWSTR name)
{
    if (!name || !name[0]) { set_error(ERROR_INVALID_PARAMETER); return 0; }
    for (int i = 0; i < nreg; i++) {
        const WCHAR *a = reg_names[i], *b = name;
        while (*a && (*a | 0x20) == (*b | 0x20)) { a++; b++; }
        if (!*a && !*b) return 0xC000 + (UINT)i;
    }
    if (nreg == 256) { set_error(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    int n = wstrlen(name);
    WCHAR *copy = u_malloc((size_t)(n + 1) * sizeof(WCHAR));
    if (!copy) return 0;
    memcpy(copy, name, (size_t)(n + 1) * sizeof(WCHAR));
    reg_names[nreg] = copy;
    return 0xC000 + (UINT)nreg++;
}

USER UINT RegisterWindowMessageA(LPCSTR name)
{
    WCHAR *w = a_to_w(name);
    UINT r = RegisterWindowMessageW(w);
    free_conv(w, name);
    return r;
}

/* ---------------- default window procedure ---------------- */

USER HWND SetFocus(HWND hwnd);
USER HWND GetFocus(void);
USER HCURSOR SetCursor(HCURSOR c);

USER LRESULT DefWindowProcW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    LRESULT nr;
    if (def_nc(hwnd, msg, wp, lp, &nr)) return nr;
    switch (msg) {
    case WM_NCCREATE:
        return TRUE;                                 /* the host stored the title at creation */
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_SETTEXT:
        return NT_SUCCESS(NtUserSetWindowText(hwnd, (PVOID)lp));
    case WM_GETTEXT: {
        ULONG n = 0;
        if (!wp || !lp) return 0;
        NtUserGetWindowText(hwnd, (PVOID)lp, (ULONG)wp, &n);
        return n;
    }
    case WM_GETTEXTLENGTH: {
        ULONG n = 0;
        NtUserGetWindowText(hwnd, NULL, 0, &n);
        return n;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        if (BeginPaint(hwnd, &ps)) EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND: {
        HBRUSH br = (HBRUSH)GetClassLongPtrW(hwnd, GCLP_HBRBACKGROUND);
        RECT rc;
        if (!br || !GetClientRect(hwnd, &rc)) return 0;
        FillRect((HDC)wp, &rc, br);
        return 1;
    }
    case WM_WINDOWPOSCHANGED: {
        const WINDOWPOS *p = (const WINDOWPOS *)lp;
        if (!p) return 0;
        if (!(p->flags & SWP_NOMOVE)) send_w(hwnd, WM_MOVE, 0, MAKELPARAM(p->x, p->y));
        if (!(p->flags & SWP_NOSIZE)) send_w(hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(p->cx, p->cy));
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE) {
            HWND f = GetFocus();
            if (f != hwnd && !IsChild(hwnd, f)) SetFocus(hwnd);
        }
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_F4 && (lp & (1 << 29))) send_w(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
        return 0;
    case WM_MOUSEACTIVATE:   return MA_ACTIVATE;
    case WM_NCHITTEST:       return HTCLIENT;
    case WM_NCACTIVATE:      return TRUE;
    case WM_QUERYENDSESSION: return TRUE;
    case WM_NCCALCSIZE:
        nccalc_default = hwnd;                       /* see frame_apply */
        return 0;
    case WM_SYSCHAR:
    case WM_GETMINMAXINFO:
    case WM_SHOWWINDOW:
    case WM_GETICON:
    case WM_SETICON:
    default:
        return 0;
    }
}

USER LRESULT DefWindowProcA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    xconv c;
    conv_a_to_w(&c, msg, wp, lp);
    LRESULT r = DefWindowProcW(hwnd, msg, c.wp, c.lp);
    return conv_a_to_w_done(&c, r);
}

/* ---------------- focus, activation, capture ---------------- */

static HWND get_state(ULONG which)
{
    uint64_t v = 0;
    NtUserGetThreadState(which, &v);
    return hwnd_of(v);
}

USER HWND GetFocus(void) { return get_state(WB_TS_FOCUS); }
USER HWND GetActiveWindow(void) { return get_state(WB_TS_ACTIVE); }
USER HWND GetForegroundWindow(void) { return get_state(WB_TS_FOREGROUND); }
USER HWND GetCapture(void) { return get_state(WB_TS_CAPTURE); }

USER HWND SetFocus(HWND hwnd)
{
    if (hwnd && !win_valid(hwnd)) { set_error(ERROR_INVALID_WINDOW_HANDLE); return NULL; }
    HANDLE old = NULL;
    NtUserSetThreadState(WB_TS_FOCUS, hwnd, &old);
    return old;
}

USER HWND SetActiveWindow(HWND hwnd)
{
    if (hwnd && !win_valid(hwnd)) { set_error(ERROR_INVALID_WINDOW_HANDLE); return NULL; }
    HANDLE old = NULL;
    NtUserSetThreadState(WB_TS_ACTIVE, hwnd, &old);
    if (old != hwnd) {
        if (old && win_valid(old)) send_w(old, WM_ACTIVATE, WA_INACTIVE, (LPARAM)hwnd);
        if (hwnd) send_w(hwnd, WM_ACTIVATE, WA_ACTIVE, (LPARAM)old);
    }
    return old;
}

USER BOOL SetForegroundWindow(HWND hwnd) { if (!win_valid(hwnd)) return FALSE; SetActiveWindow(hwnd); return TRUE; }
USER BOOL BringWindowToTop(HWND hwnd) { return win_valid(hwnd); }
USER BOOL AllowSetForegroundWindow(DWORD pid) { (void)pid; return TRUE; }

USER HWND SetCapture(HWND hwnd)
{
    HANDLE old = NULL;
    NtUserSetThreadState(WB_TS_CAPTURE, hwnd, &old);
    if (old && old != hwnd && win_valid(old)) send_w(old, WM_CAPTURECHANGED, 0, (LPARAM)hwnd);
    return old;
}

USER BOOL ReleaseCapture(void)
{
    HANDLE old = NULL;
    NtUserSetThreadState(WB_TS_CAPTURE, NULL, &old);
    if (old && win_valid(old)) send_w(old, WM_CAPTURECHANGED, 0, 0);
    return TRUE;
}

/* ---------------- keyboard and cursor state ---------------- */

USER SHORT GetKeyState(int vk)
{
    ULONG s = 0;
    NtUserGetKeyState((ULONG)vk, 0, &s);
    return (SHORT)(((s & 0x80) ? 0xFF80 : 0) | (s & 1));
}

USER SHORT GetAsyncKeyState(int vk)
{
    ULONG s = 0;
    NtUserGetKeyState((ULONG)vk, 1, &s);
    return (SHORT)((s & 0x80) ? 0x8000 : 0);
}

USER BOOL GetKeyboardState(BYTE *keys)
{
    if (!keys) return FALSE;
    for (int i = 0; i < 256; i++) {
        ULONG s = 0;
        NtUserGetKeyState((ULONG)i, 0, &s);
        keys[i] = (BYTE)(s & 0x81);
    }
    return TRUE;
}

USER UINT MapVirtualKeyW(UINT code, UINT type)
{
    switch (type) {
    case 0:                                          /* MAPVK_VK_TO_VSC */
    case 4: {                                        /* MAPVK_VK_TO_VSC_EX: E0 prefix in the high byte */
        if (type == 0 && (code == 0xA0 || code == 0xA1)) code = 0x10;    /* L/R keys map as the generic one */
        if (type == 0 && (code == 0xA2 || code == 0xA3)) code = 0x11;
        if (type == 0 && (code == 0xA4 || code == 0xA5)) code = 0x12;
        UINT sc = wb_vk_to_scan(code);
        return type == 4 && (sc & 0x100) ? 0xE000 | (sc & 0xFF) : sc & 0xFF;
    }
    case 1:                                          /* MAPVK_VSC_TO_VK: shift, ctrl, alt as one key */
    case 3: {                                        /* MAPVK_VSC_TO_VK_EX: left/right kept apart */
        UINT sc = (code & 0xFF00) == 0xE000 || (code & 0xFF00) == 0xE100 ? 0x100 | (code & 0xFF) : code & 0xFF;
        UINT vk = wb_scan_to_vk(sc);
        if (type == 3) {
            if (sc == 0x2A) vk = 0xA0; else if (sc == 0x36) vk = 0xA1;
            else if (sc == 0x1D) vk = 0xA2; else if (sc == 0x11D) vk = 0xA3;
            else if (sc == 0x38) vk = 0xA4; else if (sc == 0x138) vk = 0xA5;
        }
        return vk;
    }
    case 2:                                          /* MAPVK_VK_TO_CHAR */
        if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') || code == ' ') return code;
        return 0;
    }
    return 0;
}
USER UINT MapVirtualKeyA(UINT code, UINT type) { return MapVirtualKeyW(code, type); }

USER BOOL GetCursorPos(POINT *p)
{
    wb_point pt = { 0, 0 };
    if (!p) return FALSE;
    NtUserGetThreadState(WB_TS_CURSORPOS, &pt);
    p->x = pt.x;
    p->y = pt.y;
    return TRUE;
}

USER BOOL GetPhysicalCursorPos(POINT *p) { return GetCursorPos(p); }
/* Wayland cannot warp the pointer: the host moves its virtual cursor and, while
 * the cursor is hidden (camera look, endless drags), locks the real one */
USER BOOL SetCursorPos(int x, int y)
{
    HANDLE old;
    NtUserSetThreadState(WB_TS_CURSORPOS, (HANDLE)(ULONG_PTR)(((ULONGLONG)(UINT)y << 32) | (UINT)x), &old);
    return TRUE;
}
USER BOOL ClipCursor(const RECT *r)
{
    HANDLE old;
    NtUserSetThreadState(WB_TS_CLIP, (HANDLE)(ULONG_PTR)(r != NULL), &old);
    return TRUE;
}
