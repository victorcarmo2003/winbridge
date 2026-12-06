/* win_state.c - thread and input state, metrics, text, clipboard, screen
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#define _GNU_SOURCE
#include "win_private.h"

NTSTATUS wb_NtUserGetThreadState(ULONG Which, PVOID Out)
{
    if (!Out) return STATUS_ACCESS_VIOLATION;
    pthread_mutex_lock(&win_lock);
    NTSTATUS st = STATUS_SUCCESS;
    uint64_t v = 0;
    switch (Which) {
    case WB_TS_FOCUS:      v = focus_hwnd && get_win(focus_hwnd) && get_win(focus_hwnd)->tid == cur_tid() ? focus_hwnd : 0; break;
    case WB_TS_ACTIVE:     v = active_hwnd && get_win(active_hwnd) && get_win(active_hwnd)->tid == cur_tid() ? active_hwnd : 0; break;
    case WB_TS_FOREGROUND: v = active_hwnd; break;
    case WB_TS_CAPTURE:    v = capture_hwnd; break;
    case WB_TS_CURSORPOS:  CTRACE("get %d,%d", cursor_pos.x, cursor_pos.y); cursor_seen = cursor_pos; memcpy(Out, &cursor_pos, sizeof cursor_pos); pthread_mutex_unlock(&win_lock); return STATUS_SUCCESS;
    case WB_TS_DESKTOP:    v = WB_HWND_DESKTOP; break;
    case WB_TS_NEXT_TIMER: {                       /* ms until this thread's next timer, ~0 = none */
        queue *q = get_queue(cur_tid(), 0);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        v = ~(uint64_t)0;
        for (timer *t = q ? q->timers : NULL; t; t = t->next) {
            int64_t ms = (int64_t)(t->due.tv_sec - now.tv_sec) * 1000 + (t->due.tv_nsec - now.tv_nsec) / 1000000;
            if (ms < 0) ms = 0;
            if ((uint64_t)ms < v) v = (uint64_t)ms;
        }
        break;
    }
    case WB_TS_QUEUE_EVENT: {
        queue *q = get_queue(cur_tid(), 1);
        if (!q) { st = STATUS_NO_MEMORY; break; }
        if (!q->event_handle) {
            HANDLE h;
            if (NT_SUCCESS(wb_handle_alloc(q->event, &h))) q->event_handle = h;
        }
        v = (uint64_t)(uintptr_t)q->event_handle;
        break;
    }
    case WB_TS_QUEUE_STATUS: {
        queue *q = get_queue(cur_tid(), 1);
        uint32_t qs = 0;
        if (q) {
            if (q->sent_head) qs |= 0x40;                               /* QS_SENDMESSAGE */
            for (size_t i = 0; i < q->n; i++) {
                uint32_t m = q->posted[i].m.message;
                if (m >= WM_KEYDOWN && m <= 0x0109) qs |= 0x01;         /* QS_KEY */
                else if (m >= WM_MOUSEMOVE && m <= 0x020E) qs |= m == WM_MOUSEMOVE ? 0x02 : 0x04;
                else qs |= 0x08;                                        /* QS_POSTMESSAGE */
            }
            if (q->timers) {                                            /* QS_TIMER: one is due */
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                for (timer *t = q->timers; t; t = t->next)
                    if (!ts_before(&now, &t->due)) { qs |= 0x10; break; }
            }
            if (next_paint(q, 0)) qs |= 0x20;                           /* QS_PAINT */
        }
        v = qs;
        break;
    }
    default: st = STATUS_INVALID_PARAMETER;
    }
    pthread_mutex_unlock(&win_lock);
    if (NT_SUCCESS(st)) memcpy(Out, &v, 8);
    return st;
}

NTSTATUS wb_NtUserSetThreadState(ULONG Which, HANDLE Window, PHANDLE Old)
{
    if (Which == WB_TS_CURSORPOS) {
        /* SetCursorPos: Window packs x (low 32 bits) and y (high 32 bits), screen coordinates.
         * Wayland cannot warp the pointer; when the cursor is hidden over one of our
         * windows (camera look, endless drags) lock it and move a virtual cursor instead. */
        uint64_t v = (uint64_t)(uintptr_t)Window;
        pthread_mutex_lock(&win_lock);
        wb_point old = cursor_pos;
        wb_point to = { (int32_t)(uint32_t)v, (int32_t)(uint32_t)(v >> 32) };
        cursor_pos = to;
        if (ptr_locked) {
            /* virtual cursor (camera look): the program recentres from the position it
             * last saw, but relative motion keeps arriving on the GUI thread. Keep what
             * moved since then, and move unread WM_MOUSEMOVEs along with the cursor,
             * or slow drags lose steps and a stale message jumps back (flicks). */
            int cx = old.x - cursor_seen.x, cy = old.y - cursor_seen.y;
            if (abs(cx) < 256 && abs(cy) < 256) { cursor_pos.x += cx; cursor_pos.y += cy; }
            int sx = cursor_pos.x - old.x, sy = cursor_pos.y - old.y;
            for (int i = 0; i < MAX_QUEUES && (sx || sy); i++) {
                queue *q = queues[i];
                for (size_t k = 0; q && k < q->n; k++) {
                    wb_msg *m = &q->posted[k].m;
                    if (q->posted[k].internal || m->message != WM_MOUSEMOVE) continue;
                    int mx = (int16_t)(uint16_t)m->lparam, my = (int16_t)(uint16_t)(m->lparam >> 16);
                    m->lparam = pack_pt(mx + sx, my + sy);
                    m->pt.x += sx;
                    m->pt.y += sy;
                }
            }
        }
        CTRACE("set %d,%d from %d,%d seen %d,%d locked %d -> %d,%d", to.x, to.y, old.x, old.y, cursor_seen.x, cursor_seen.y, ptr_locked, cursor_pos.x, cursor_pos.y);
        cursor_seen = to;
        /* asked every time: the compositor drops the lock on focus changes (the driver
         * ignores the request while its lock is still alive) */
        int buttons = (keystate[VK_LBUTTON] | keystate[VK_RBUTTON] | keystate[VK_MBUTTON]) & 0x80;
        int lock = (cursor_hidden || buttons || clip_on) && ptr_hwnd && display_state > 0;
        if (lock) ptr_locked = 1;
        int hid = cursor_hidden; uint32_t ph = ptr_hwnd;
        pthread_mutex_unlock(&win_lock);
        static int debug = -1, calls;
        if (debug < 0) debug = getenv("WB_DEBUG") != NULL;
        if (debug && (++calls <= 20 || calls % 200 == 0))
            fprintf(stderr, "winbridge: SetCursorPos #%d (%d,%d) from (%d,%d) hidden %d pointer-window %#x -> lock %d\n", calls,
                    (int32_t)(uint32_t)v, (int32_t)(uint32_t)(v >> 32), old.x, old.y, hid, ph, lock);
        if (lock) drv->lock_pointer(1);
        if (Old) *Old = (HANDLE)(uintptr_t)(((uint64_t)(uint32_t)old.y << 32) | (uint32_t)old.x);
        return STATUS_SUCCESS;
    }
    if (Which == WB_TS_RAWMOUSE || Which == WB_TS_CLIP) {
        pthread_mutex_lock(&win_lock);
        int lock = 0;
        if (Which == WB_TS_RAWMOUSE) raw_mouse = (uint64_t)(uintptr_t)Window;
        else {
            clip_on = Window != NULL;
            lock = lock_wanted();
        }
        pthread_mutex_unlock(&win_lock);
        if (lock) drv->lock_pointer(1);
        static int debug = -1;
        if (debug < 0) debug = getenv("WB_DEBUG") != NULL;
        if (debug) fprintf(stderr, "winbridge: %s %#llx\n", Which == WB_TS_RAWMOUSE ? "raw mouse" : "ClipCursor",
                           (unsigned long long)(uintptr_t)Window);
        if (Old) *Old = 0;
        return STATUS_SUCCESS;
    }
    pthread_mutex_lock(&win_lock);
    uint32_t h = (uint32_t)(uintptr_t)Window, old = 0;
    NTSTATUS st = STATUS_SUCCESS;
    wwin *w = h ? get_win(h) : NULL;
    if (h && !w) { pthread_mutex_unlock(&win_lock); return STATUS_INVALID_HANDLE; }
    switch (Which) {
    case WB_TS_FOCUS: {
        old = focus_hwnd;
        if (old != h) {
            focus_hwnd = h;
            wwin *o = get_win(old);
            if (o) post_win(o, WM_KILLFOCUS, h, 0);
            if (w) post_win(w, WM_SETFOCUS, old, 0);
        }
        break;
    }
    case WB_TS_ACTIVE:
    case WB_TS_FOREGROUND:
        old = active_hwnd;
        active_hwnd = w ? top_of(w)->hwnd : 0;
        if (old != active_hwnd && getenv("WB_DEBUG"))      /* who takes activation (Qt's app state follows it) */
            fprintf(stderr, "winbridge: active window %#x -> %#x (SetActiveWindow/ShowWindow, thread %u)\n",
                    old, active_hwnd, cur_tid());
        break;
    case WB_TS_CAPTURE:
        old = capture_hwnd;
        capture_hwnd = h;
        break;
    default:
        st = STATUS_INVALID_PARAMETER;
    }
    pthread_mutex_unlock(&win_lock);
    if (Old) *Old = (HANDLE)(uintptr_t)old;
    return st;
}

NTSTATUS wb_NtUserGetKeyState(ULONG Vk, ULONG Async, PULONG State)
{
    (void)Async;
    if (!State) return STATUS_ACCESS_VIOLATION;
    pthread_mutex_lock(&win_lock);
    uint8_t s = keystate[Vk & 0xFF];
    if ((Vk & 0xFF) == VK_SHIFT || (Vk & 0xFF) == VK_CONTROL || (Vk & 0xFF) == VK_MENU) {}
    else if (Vk == 0xA0 || Vk == 0xA1) s = keystate[VK_SHIFT];     /* L/R variants: not tracked apart */
    else if (Vk == 0xA2 || Vk == 0xA3) s = keystate[VK_CONTROL];
    else if (Vk == 0xA4 || Vk == 0xA5) s = keystate[VK_MENU];
    pthread_mutex_unlock(&win_lock);
    *State = s;
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtUserGetSystemMetrics(LONG Index, PLONG Value)
{
    if (!Value) return STATUS_ACCESS_VIOLATION;
    display();
    *Value = system_metric((int)Index, system_dpi());   /* win_dpi.c: scaled to the awareness */
    return STATUS_SUCCESS;
}


static int to_utf32(const WCHAR *s, ULONG n, uint32_t *out)
{
    int k = 0;
    for (ULONG i = 0; i < n; i++) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            i++;
        }
        out[k++] = c;
    }
    return k;
}

NTSTATUS wb_NtGdiWbFontMetrics(PVOID FontReq, PVOID Metrics)
{
    const wb_gui_driver *g = gui_driver();
    if (!g) return STATUS_NOT_SUPPORTED;
    return g->font_metrics(FontReq, Metrics) == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

NTSTATUS wb_NtGdiWbTextExtent(PVOID FontReq, PVOID Text, ULONG Count, PVOID Advances, PLONG Total)
{
    const wb_gui_driver *g = gui_driver();
    if (!g) return STATUS_NOT_SUPPORTED;
    if (Count > 65536) return STATUS_INVALID_PARAMETER;
    uint32_t *u = malloc((Count ? Count : 1) * sizeof *u);
    int *adv = malloc((Count ? Count : 1) * sizeof *adv);
    if (!u || !adv) { free(u); free(adv); return STATUS_NO_MEMORY; }
    int n = to_utf32(Text, Count, u);
    int total = g->text_extent(FontReq, u, n, adv);
    if (Advances) {
        /* per UTF-16 unit: a surrogate pair's advance goes on its first unit */
        int32_t *out = Advances;
        const WCHAR *s = Text;
        for (ULONG i = 0, k = 0; i < Count; i++) {
            int pair = s[i] >= 0xD800 && s[i] < 0xDC00 && i + 1 < Count && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000;
            out[i] = (int32_t)k < n ? adv[k] : 0;
            if (pair) out[++i] = 0;
            k++;
        }
    }
    free(u);
    free(adv);
    if (total < 0) return STATUS_UNSUCCESSFUL;
    if (Total) *Total = total;
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtGdiWbTextRender(PVOID FontReq, PVOID Text, ULONG Count, PVOID Bitmap, ULONG Width, ULONG Height)
{
    const wb_gui_driver *g = gui_driver();
    if (!g) return STATUS_NOT_SUPPORTED;
    if (Count > 65536 || !Bitmap || Width > 16384 || Height > 4096) return STATUS_INVALID_PARAMETER;
    uint32_t *u = malloc((Count ? Count : 1) * sizeof *u);
    if (!u) return STATUS_NO_MEMORY;
    int n = to_utf32(Text, Count, u);
    int r = g->text_render(FontReq, u, n, Bitmap, (int)Width, (int)Height);
    free(u);
    return r == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

NTSTATUS wb_NtGdiWbFontList(PVOID Buffer, ULONG Length, PULONG ReturnLength)
{
    const wb_gui_driver *g = gui_driver();
    if (!g) return STATUS_NOT_SUPPORTED;
    int need = g->font_list(Buffer, Buffer ? (int)Length : 0);
    if (need < 0) return STATUS_UNSUCCESSFUL;
    if (ReturnLength) *ReturnLength = (ULONG)need;
    return (ULONG)need > Length || !Buffer ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
}

static void cb_free_all(void)
{
    for (int i = 0; i < cb.n; i++) free(cb.items[i].data);
    cb.n = 0;
}

static cb_item *cb_find(uint32_t format)
{
    for (int i = 0; i < cb.n; i++) if (cb.items[i].format == format) return &cb.items[i];
    return NULL;
}

/* the selection of another client: fetch it as CF_UNICODETEXT; called with
 * win_lock held, drops it meanwhile (the transfer may take a while) */
static void cb_fetch_foreign(void)
{
    if (!cb.foreign || display_state <= 0) return;
    uint32_t seq = cb.seq;
    pthread_mutex_unlock(&win_lock);
    size_t len = 0;
    char *s = drv->get_selection(&len);
    WCHAR *u = NULL;
    int n = -1;
    if (s) {
        u = malloc((len + 1) * sizeof(WCHAR) * 2);
        if (u) n = wb_utf8_to_utf16(s, u, (len + 1) * 2);
    }
    free(s);
    pthread_mutex_lock(&win_lock);
    if (cb.seq != seq || !cb.foreign) { free(u); return; }
    cb.foreign = 0;
    if (n < 0) { free(u); return; }
    cb_free_all();
    cb.items[0] = (cb_item){ 13 /* CF_UNICODETEXT */, (uint32_t)(n + 1) * sizeof(WCHAR), (uint8_t *)u };
    cb.n = 1;
}

/* ---------------- drag and drop of files (win_lock) ----------------
 * The files of the drag in progress, as CF_HDROP: DROPFILES, then the
 * paths (UTF-16, each NUL-terminated, one more NUL at the end). */

static uint8_t *dnd_blob;
static size_t dnd_len;

static int hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }

void dnd_set_files(const char *uris)
{
    free(dnd_blob);
    dnd_blob = NULL;
    dnd_len = 0;
    if (!uris) return;
    size_t cap = 20 + 2, len = 20;
    uint8_t *b = calloc(1, cap);
    if (!b) return;
    const char *p = uris;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        while (n && (p[n - 1] == '\r' || p[n - 1] == ' ')) n--;
        /* file:///path or file://localhost/path; comments start with # */
        const char *u = p;
        size_t un = n;
        if (un > 7 && !strncmp(u, "file://", 7)) {
            u += 7; un -= 7;
            if (un >= 9 && !strncmp(u, "localhost", 9)) { u += 9; un -= 9; }
        } else un = 0;
        char path[PATH_MAX], dos[PATH_MAX + 8];
        size_t o = 0;
        for (size_t i = 0; i < un && o + 1 < sizeof path; i++) {
            int h, l;
            if (u[i] == '%' && i + 2 < un && (h = hexval(u[i + 1])) >= 0 && (l = hexval(u[i + 2])) >= 0) { path[o++] = (char)(h << 4 | l); i += 2; }
            else path[o++] = u[i];
        }
        path[o] = 0;
        if (o && path[0] == '/' && wb_unix_to_dos_path(path, dos, sizeof dos) == 0) {
            WCHAR w[PATH_MAX + 8];
            int wn = wb_utf8_to_utf16(dos, w, PATH_MAX + 8);
            if (wn > 0) {
                size_t need = len + (size_t)(wn + 1) * 2 + 2;
                if (need > cap) { uint8_t *nb = realloc(b, cap = need * 2); if (!nb) { free(b); return; } b = nb; }
                memcpy(b + len, w, (size_t)(wn + 1) * 2);
                len += (size_t)(wn + 1) * 2;
            }
        }
        if (!e) break;
        p = e + 1;
    }
    if (len == 20) { free(b); return; }                 /* no local files: nothing to drop */
    b[len] = b[len + 1] = 0;                            /* the list's final NUL */
    len += 2;
    memset(b, 0, 20);
    b[0] = 20;                                          /* DROPFILES.pFiles */
    b[16] = 1;                                          /* DROPFILES.fWide */
    dnd_blob = b;
    dnd_len = len;
}

int dnd_has_files(void) { return dnd_blob != NULL; }

NTSTATUS wb_NtUserWbClipboard(ULONG Op, HANDLE Window, ULONG Format, PVOID Data, ULONG Size, PULONG Out)
{
    uint32_t hwnd = (uint32_t)(uintptr_t)Window, tid = cur_tid();
    NTSTATUS st = STATUS_SUCCESS;
    ULONG out = 0;
    char *publish = NULL;
    size_t publish_len = 0;
    pthread_mutex_lock(&win_lock);
    switch (Op) {
    case WB_CB_OPEN:
        if (cb.open && cb.opener_tid != tid) { st = STATUS_ACCESS_DENIED; break; }
        cb.open = 1;
        cb.opener = hwnd;
        cb.opener_tid = tid;
        break;
    case WB_CB_CLOSE:
        if (!cb.open || cb.opener_tid != tid) { st = STATUS_ACCESS_DENIED; break; }
        cb.open = 0;
        cb.opener = 0;
        if (cb.dirty) {
            /* text goes to the Wayland selection */
            cb.dirty = 0;
            cb_item *t = cb_find(13);
            if (t && t->size >= 2) {
                size_t nch = t->size / 2;
                const WCHAR *ws = (const WCHAR *)t->data;
                while (nch && !ws[nch - 1]) nch--;
                publish = malloc(nch * 3 + 1);
                if (publish) {
                    int r = wb_utf16_to_utf8(ws, nch, publish, nch * 3 + 1);
                    if (r < 0) { free(publish); publish = NULL; }
                    else publish_len = (size_t)r;
                }
            }
        }
        break;
    case WB_CB_EMPTY:
        if (!cb.open || cb.opener_tid != tid) { st = STATUS_ACCESS_DENIED; break; }
        {
            wwin *o = get_win(cb.owner);
            if (o && cb.owner != cb.opener) post_win(o, WM_DESTROYCLIPBOARD, 0, 0);
        }
        cb_free_all();
        cb.owner = cb.opener;
        cb.foreign = 0;
        cb.seq++;
        cb.dirty = 1;
        break;
    case WB_CB_SET: {
        if (!cb.open || cb.opener_tid != tid) { st = STATUS_ACCESS_DENIED; break; }
        if (Size > (64u << 20)) { st = STATUS_INVALID_PARAMETER; break; }
        uint8_t *copy = NULL;
        if (Data && Size) {
            copy = malloc(Size);
            if (!copy) { st = STATUS_NO_MEMORY; break; }
            memcpy(copy, Data, Size);
        }
        cb_item *it = cb_find(Format);
        if (!it) {
            if (cb.n == 32) { free(copy); st = STATUS_NO_MEMORY; break; }
            it = &cb.items[cb.n++];
            it->format = Format;
        } else {
            free(it->data);
        }
        it->data = copy;
        it->size = copy ? Size : 0;
        cb.seq++;
        cb.dirty = 1;
        break;
    }
    case WB_CB_GET: {
        cb_fetch_foreign();
        cb_item *it = cb_find(Format);
        if (!it || !it->data) { st = STATUS_OBJECT_NAME_NOT_FOUND; break; }
        out = it->size;
        if (!Data || Size < it->size) { st = STATUS_BUFFER_TOO_SMALL; break; }
        memcpy(Data, it->data, it->size);
        break;
    }
    case WB_CB_DND:
        if (!dnd_blob) { st = STATUS_OBJECT_NAME_NOT_FOUND; break; }
        out = (ULONG)dnd_len;
        if (!Data || Size < dnd_len) { st = STATUS_BUFFER_TOO_SMALL; break; }
        memcpy(Data, dnd_blob, dnd_len);
        break;
    case WB_CB_HAS:
        if (cb.foreign && (Format == 13 || Format == 1 || Format == 7)) cb_fetch_foreign();
        out = cb_find(Format) != NULL;
        break;
    case WB_CB_FORMATS:
        cb_fetch_foreign();
        out = (ULONG)cb.n;
        if (Data) for (int i = 0; i < cb.n && (ULONG)i < Size; i++) ((ULONG *)Data)[i] = cb.items[i].format;
        break;
    case WB_CB_SEQ:    out = cb.seq; break;
    case WB_CB_OWNER:  out = cb.owner; break;
    case WB_CB_OPENER: out = cb.open ? cb.opener : 0; break;
    default:           st = STATUS_INVALID_PARAMETER;
    }
    int ok = display_state > 0;
    pthread_mutex_unlock(&win_lock);
    if (publish) {
        if (ok) drv->set_selection(publish, publish_len);
        free(publish);
    }
    if (Out) *Out = out;
    return st;
}

NTSTATUS wb_NtUserWbGetScreenInfo(PVOID Info)
{
    if (!Info) return STATUS_ACCESS_VIOLATION;
    wb_screen_info si;
    display();
    get_screen_app(&si);
    memcpy(Info, &si, sizeof si);
    return STATUS_SUCCESS;
}
