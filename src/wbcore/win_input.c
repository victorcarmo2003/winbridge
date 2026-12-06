/* win_input.c - events from the display: configure, pointer, keys, focus
 *
 * The wb_gui_host callbacks run on the driver's event thread and only queue
 * work; cursors, interactive move/size and TrackMouseEvent sit here too.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#define _GNU_SOURCE
#include "win_private.h"
#include "wb/keymap.h"

static void h_configure(uint32_t hwnd, int width, int height, int flags)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win(hwnd);
    queue *q = w ? get_queue(w->tid, 1) : NULL;
    if (q) {
        entry e;
        memset(&e, 0, sizeof e);
        fill_msg(&e.m, hwnd, WM_NULL, 0, 0);
        e.internal = INT_CONFIGURE;
        e.a = width;
        e.b = height;
        e.c = flags;
        push_entry(q, &e);
    }
    pthread_mutex_unlock(&win_lock);
}

/* the compositor placed a popup: x, y relative to its parent surface */
static void h_popup_configure(uint32_t hwnd, int x, int y, int width, int height)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win(hwnd), *p = w ? get_win(w->pop_parent) : NULL;
    if (w && p) {
        /* the size stays the program's: the positioner only slides, and a 0-wide window
         * (a layered resize border) must not take the 1-unit minimum the driver asks for */
        (void)width; (void)height;
        int cw = client_w(w), ch = client_h(w);
        w->wr = (wb_rect){ p->wr.left + x, p->wr.top + y, p->wr.left + x + cw, p->wr.top + y + ch };
    }
    pthread_mutex_unlock(&win_lock);
}

/* the compositor dismissed a popup (its parent went away, or it decided so) */
static void h_popup_done(uint32_t hwnd)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win(hwnd);
    if (w) post_win(w, WM_CANCELMODE, 0, 0);
    pthread_mutex_unlock(&win_lock);
}

/* another client took the selection: the local clipboard is stale */
static void h_selection_lost(void)
{
    pthread_mutex_lock(&win_lock);
    for (int i = 0; i < cb.n; i++) free(cb.items[i].data);
    cb.n = 0;
    uint32_t old = cb.owner;
    cb.owner = 0;
    cb.foreign = 1;
    cb.seq++;
    wwin *o = get_win(old);
    if (o) post_win(o, WM_DESTROYCLIPBOARD, 0, 0);
    pthread_mutex_unlock(&win_lock);
}

static void h_close(uint32_t hwnd)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win(hwnd);
    if (w) send_notify(w, WM_CLOSE, 0, 0);
    pthread_mutex_unlock(&win_lock);
}

uint64_t mk_flags(void)
{
    uint64_t f = 0;
    if (keystate[VK_LBUTTON] & 0x80) f |= MK_LBUTTON;
    if (keystate[VK_RBUTTON] & 0x80) f |= MK_RBUTTON;
    if (keystate[VK_MBUTTON] & 0x80) f |= MK_MBUTTON;
    if (keystate[VK_SHIFT] & 0x80)   f |= MK_SHIFT;
    if (keystate[VK_CONTROL] & 0x80) f |= MK_CONTROL;
    if (keystate[VK_XBUTTON1] & 0x80) f |= MK_XBUTTON1;
    if (keystate[VK_XBUTTON2] & 0x80) f |= MK_XBUTTON2;
    return f;
}

/* the pointer left the tracked window: WM_MOUSELEAVE, tracking ends */
static void track_leave(void)
{
    wwin *t = get_win(track_hwnd);
    if (t && (track_flags & TME_LEAVE)) post_win(t, (track_flags & TME_NONCLIENT) ? WM_NCMOUSELEAVE : WM_MOUSELEAVE, 0, 0);
    track_hwnd = 0;
    track_flags = 0;
}

/* win_lock held: the pointer should be locked now. Hidden cursor over one of our
 * windows while a button is held (camera drags) or the cursor is clipped (games) */
int lock_wanted(void)
{
    int buttons = (keystate[VK_LBUTTON] | keystate[VK_RBUTTON] | keystate[VK_MBUTTON]) & 0x80;
    if (ptr_locked || !cursor_hidden || !ptr_hwnd || display_state <= 0 || !(buttons || clip_on)) return 0;
    ptr_locked = 1;
    return 1;
}

/* win_lock held: WM_INPUT for a RegisterRawInputDevices mouse */
/* WB_FPS=1: how raw mouse motion arrives, every 2 s (events, merged into an
 * unread WM_INPUT, the longest pause between two, the motion in counts) */
static void raw_stats(int dx, int dy, int merged)
{
    static int on = -1;
    if (on < 0) on = getenv("WB_FPS") != NULL;
    if (!on || (!dx && !dy)) return;
    static uint64_t since, last, events, merges, gap, dist;
    uint64_t now = fps_now_us();
    if (!since) since = now;
    if (last && now - last > gap && now - last < 500000) gap = now - last;   /* pauses in a drag, not between drags */
    last = now;
    events++;
    merges += merged;
    dist += (uint64_t)(abs(dx) + abs(dy));
    if (now - since >= 2000000) {
        double sec = (now - since) / 1e6;
        fprintf(stderr, "[fps] raw mouse: %.0f events/s, %.0f%% merged into an unread WM_INPUT, longest pause %.1f ms, "
                "%.0f counts/s\n", events / sec, events ? 100.0 * merges / events : 0, gap / 1000.0, dist / sec);
        since = now;
        events = merges = gap = dist = 0;
    }
}

static void post_raw(int dx, int dy, int flags, int data)
{
    if (!raw_mouse) return;
    uint32_t t = (uint32_t)raw_mouse;
    int sink = (raw_mouse >> 32) & 0x100;                    /* RIDEV_INPUTSINK: also in the background */
    wwin *w = t == 1 ? get_win(focus_hwnd) : get_win(t);
    if (!w || (!sink && !focus_hwnd)) return;
    queue *q = get_queue(w->tid, 1);
    if (!q) return;
    /* plain motion joins an unread motion at the end of the queue */
    if (!flags && q->n && q->posted[q->n - 1].m.message == 0x00FF && q->posted[q->n - 1].m.hwnd == w->hwnd &&
        !q->posted[q->n - 1].internal) {
        uint64_t v = q->posted[q->n - 1].m.lparam;
        if (!((v >> 32) & 0xFFFF)) {
            int ox = (int16_t)(uint16_t)v, oy = (int16_t)(uint16_t)(v >> 16);
            if (abs(ox + dx) < 32000 && abs(oy + dy) < 32000) {
                q->posted[q->n - 1].m.lparam = WB_RAW_PACK(ox + dx, oy + dy, 0, 0);
                wake(q);
                raw_stats(dx, dy, 1);
                return;
            }
        }
    }
    post_to(q, w->hwnd, 0x00FF /* WM_INPUT */, 0 /* RIM_INPUT */, WB_RAW_PACK(dx, dy, flags, data));
    if (!flags) raw_stats(dx, dy, 0);
}

/* win_lock held: the unread WM_MOUSEMOVE for hwnd with no other input after it */
static entry *pending_move(queue *q, uint64_t hwnd)
{
    for (size_t i = q->n; i-- > 0;) {
        entry *e = &q->posted[i];
        uint32_t m = e->m.message;
        if (e->internal) return NULL;
        if (m == WM_MOUSEMOVE && e->m.hwnd == hwnd) return e;
        if (m == 0x00FF || (m >= 0x100 && m <= 0x109) || (m >= 0x200 && m <= 0x20E) || (m >= 0xA0 && m <= 0xAD))
            return NULL;                       /* keyboard, mouse, raw input: order matters */
    }
    return NULL;
}

static void h_pointer(uint32_t hwnd, int kind, int x, int y, int button, int pressed, int wheel, uint32_t time)
{
    (void)time;
    pthread_mutex_lock(&win_lock);
    wwin *top = get_win(hwnd);
    if (!top) { pthread_mutex_unlock(&win_lock); return; }
    int lock_now = 0;
    int virt = ptr_locked || move_hwnd;            /* the cursor follows relative motion */
    if (kind == WB_PTR_RAW) {                        /* WM_INPUT only: the cursor moves by the other events */
        post_raw(x, y, 0, 0);
        pthread_mutex_unlock(&win_lock);
        return;
    }
    if (kind == WB_PTR_RELATIVE) {
        if (!button && !move_hwnd) { pthread_mutex_unlock(&win_lock); return; }   /* wl_pointer.motion moves it */
        /* locked pointer: move the virtual cursor (SetCursorPos may have put it anywhere) */
        cursor_pos.x += x;
        cursor_pos.y += y;
        CTRACE("rel %+d,%+d -> %d,%d", x, y, cursor_pos.x, cursor_pos.y);
        x = cursor_pos.x - top->wr.left;
        y = cursor_pos.y - top->wr.top;
        kind = WB_PTR_MOTION;
    } else if (move_hwnd && (kind == WB_PTR_MOTION || kind == WB_PTR_ENTER || kind == WB_PTR_LEAVE)) {
        pthread_mutex_unlock(&win_lock);          /* surface-local positions lag behind the moving popup */
        return;
    } else if (!(virt && (kind == WB_PTR_BUTTON || kind == WB_PTR_WHEEL || kind == WB_PTR_HWHEEL))) {
        cursor_pos = (wb_point){ top->wr.left + x, top->wr.top + y };
    } else {
        x = cursor_pos.x - top->wr.left;      /* the real pointer is frozen: buttons happen at the virtual one */
        y = cursor_pos.y - top->wr.top;
    }
    wwin *hit = kind == WB_PTR_LEAVE ? NULL : hit_window(top, x, y, 0);
    ptr_hwnd = hit ? hit->hwnd : 0;
    if (kind == WB_PTR_LEAVE && hover_hwnd == hwnd) hover_hwnd = 0;
    if (track_hwnd && track_hwnd != ptr_hwnd) track_leave();
    if (track_hwnd && (kind == WB_PTR_MOTION || kind == WB_PTR_ENTER) &&
        (abs(cursor_pos.x - hover_pt.x) > 2 || abs(cursor_pos.y - hover_pt.y) > 2)) {
        hover_pt = cursor_pos;                       /* moved beyond SM_CXMOUSEHOVER: restart the hover delay */
        clock_gettime(CLOCK_MONOTONIC, &hover_since);
    }
    wwin *w = get_win(capture_hwnd) ? get_win(capture_hwnd) : hit;
    if (!w) { pthread_mutex_unlock(&win_lock); return; }
    /* client coordinates of the target (the capture may be another window) */
    int ox, oy;
    screen_origin(w, &ox, &oy);
    int cx = cursor_pos.x - ox, cy = cursor_pos.y - oy;
    queue *q = get_queue(w->tid, 1);
    if (!q) { pthread_mutex_unlock(&win_lock); return; }

    switch (kind) {
    case WB_PTR_ENTER:
        hover_hwnd = hwnd;
        __attribute__((fallthrough));
    case WB_PTR_MOTION:
        /* coalesce with an unread WM_MOUSEMOVE, also past posted messages: Windows keeps
         * input in its own queue, so a PostMessage between two moves never leaves a
         * stale position behind (Roblox Studio's camera posts WM_USER all the time) */
        entry *pend = pending_move(q, w->hwnd);
        if (pend) {
            pend->m.lparam = pack_pt(cx, cy);
            pend->m.wparam = mk_flags();
            pend->m.pt = cursor_pos;
            wake(q);
        } else {
            post_to(q, w->hwnd, WM_MOUSEMOVE, mk_flags(), pack_pt(cx, cy));
        }
        break;
    case WB_PTR_LEAVE:
        if (hover_hwnd == hwnd) hover_hwnd = 0;
        break;
    case WB_PTR_BUTTON: {
        static const uint32_t down[] = { 0, WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN, WM_XBUTTONDOWN, WM_XBUTTONDOWN };
        static const uint32_t vks[] = { 0, VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
        if (button < 1 || button > 5) break;
        if (pressed) keystate[vks[button]] |= 0x80; else keystate[vks[button]] &= (uint8_t)~0x80;
        {   /* RI_MOUSE_*_DOWN / _UP */
            static const int rdown[] = { 0, 0x1, 0x4, 0x10, 0x40, 0x100 };
            post_raw(0, 0, rdown[button] << (pressed ? 0 : 1), 0);
        }
        if (pressed) lock_now = lock_wanted();
        /* a drag that recentred the cursor (SetCursorPos) ends with its last button */
        else if (ptr_locked && !cursor_hidden && !clip_on &&
                 !((keystate[VK_LBUTTON] | keystate[VK_RBUTTON] | keystate[VK_MBUTTON]) & 0x80)) {
            ptr_locked = 0;
            lock_now = -1;
        }
        if (track_hwnd) { hover_pt = cursor_pos; clock_gettime(CLOCK_MONOTONIC, &hover_since); }
        uint32_t msg = down[button] + (pressed ? 0 : 1);
        uint64_t xb = button == WB_BTN_X1 ? 1u << 16 : button == WB_BTN_X2 ? 2u << 16 : 0;   /* XBUTTON1/2 in HIWORD */
        if (pressed) {
            uint32_t t = now_ms();
            int dbl = (w->cls && (w->cls->style & CS_DBLCLKS)) && last_click_hwnd == w->hwnd && last_click_msg == msg &&
                      t - last_click_time <= 500 && abs(cursor_pos.x - last_click_pt.x) <= 2 && abs(cursor_pos.y - last_click_pt.y) <= 2;
            last_click_time = t;
            last_click_hwnd = w->hwnd;
            last_click_msg = msg;
            last_click_pt = cursor_pos;
            if (dbl) { msg += 2; last_click_hwnd = 0; }
        }
        post_to(q, w->hwnd, msg, mk_flags() | xb, pack_pt(cx, cy));
        break;
    }
    case WB_PTR_WHEEL:
    case WB_PTR_HWHEEL:
        post_raw(0, 0, kind == WB_PTR_WHEEL ? 0x400 : 0x800, wheel);   /* RI_MOUSE_(H)WHEEL */
        /* to the window under the pointer (Windows 10+ default), user32 bubbles it up */
        post_to(q, w->hwnd, kind == WB_PTR_WHEEL ? WM_MOUSEWHEEL : WM_MOUSEHWHEEL,
                ((uint64_t)(uint16_t)(int16_t)wheel << 16) | mk_flags(), pack_pt(cursor_pos.x, cursor_pos.y));
        break;
    }
    pthread_mutex_unlock(&win_lock);
    if (lock_now) drv->lock_pointer(lock_now > 0);
}

static void h_key(uint32_t hwnd, uint32_t vk, uint32_t scan, int pressed, int repeat, uint32_t ch, uint32_t time)
{
    (void)time;
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win(focus_hwnd);
    /* popups get no keyboard focus of their own: keys reach their parent surface */
    wwin *ft = w ? top_of(w) : NULL;
    for (int i = 0; i < 8 && ft && ft != get_win(hwnd) && ft->drv_kind == WB_SURF_POPUP && ft->pop_parent; i++)
        ft = top_of(get_win(ft->pop_parent));
    if (!w || ft != get_win(hwnd)) w = get_win(hwnd);
    queue *q = w ? get_queue(w->tid, 1) : NULL;
    if (!q) { pthread_mutex_unlock(&win_lock); return; }
    int was_down = (keystate[vk] & 0x80) != 0;
    if (pressed) {
        if (!was_down) keystate[vk] ^= 1;              /* toggle state (Caps Lock & co) */
        keystate[vk] |= 0x80;
    } else {
        keystate[vk] &= (uint8_t)~0x80;
    }
    int alt = (keystate[VK_MENU] & 0x80) != 0;
    int sys = (alt && !(keystate[VK_CONTROL] & 0x80)) || vk == VK_F10 || (vk == VK_MENU);
    uint32_t msg = pressed ? (sys ? WM_SYSKEYDOWN : WM_KEYDOWN) : (sys ? WM_SYSKEYUP : WM_KEYUP);
    uint64_t lp = 1 | ((uint64_t)(scan & 0xFF) << 16) | ((scan & 0x100) ? 1u << 24 : 0) | (alt ? 1u << 29 : 0) |
                  ((pressed ? (was_down || repeat) : 1) ? 1u << 30 : 0) | (pressed ? 0 : 1u << 31);
    entry e;
    memset(&e, 0, sizeof e);
    fill_msg(&e.m, w->hwnd, msg, vk, lp);
    if (pressed) {                                  /* also without a char: TranslateMessage tells them from posted keys */
        keychar *k = &q->chars[q->nchar++ % 16];
        k->time = e.m.time;
        k->lparam = (uint32_t)lp;
        k->vk = vk;
        k->ch = ch;
        k->live = 1;
    }
    push_entry(q, &e);
    pthread_mutex_unlock(&win_lock);
}

static void h_focus(uint32_t hwnd, int gained)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win(hwnd);
    queue *q = w ? get_queue(w->tid, 1) : NULL;
    if (q) {
        entry e;
        memset(&e, 0, sizeof e);
        fill_msg(&e.m, hwnd, WM_NULL, 0, 0);
        e.internal = INT_FOCUS;
        e.a = gained;
        push_entry(q, &e);
    }
    if (!gained) memset(keystate, 0, sizeof keystate);   /* keys released elsewhere are never reported */
    pthread_mutex_unlock(&win_lock);
}

/* the compositor moved a top-level to an output with another scale */
static void h_scale(uint32_t hwnd, int scale120)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win(hwnd);
    if (w && !(w->style & WS_CHILD) && !w->pop_parent) dpi_scale_changed(w, (uint32_t)scale120);
    pthread_mutex_unlock(&win_lock);
}

/* the compositor's modifier state: GetKeyState follows it even when no key event
 * came for the modifier (Hyprland's sendshortcut, Ctrl+Shift held while the
 * keyboard focus left and came back, which clears the key state) */
static void h_mods(uint32_t hwnd, uint32_t mods)
{
    (void)hwnd;
    static const struct { uint32_t bit, vk; } m[] = {
        { WB_MOD_SHIFT, VK_SHIFT }, { WB_MOD_CTRL, VK_CONTROL }, { WB_MOD_ALT, VK_MENU }, { WB_MOD_WIN, 0x5B /* VK_LWIN */ },
    };
    pthread_mutex_lock(&win_lock);
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++) {
        if (mods & m[i].bit) keystate[m[i].vk] |= 0x80;
        else if (m[i].vk != 0x5B || !(keystate[0x5C] & 0x80)) keystate[m[i].vk] &= (uint8_t)~0x80;
    }
    pthread_mutex_unlock(&win_lock);
}

/* a drag of files over a top-level: its window thread gets WB_WM_DND
 * (user32 hands it to ole32's IDropTarget), with the cursor in screen pixels */
static void h_dnd(uint32_t hwnd, int kind, int x, int y, const char *uris)
{
    pthread_mutex_lock(&win_lock);
    wwin *top = get_win(hwnd);
    if (kind == WB_DND_ENTER) dnd_set_files(uris);
    if (top && dnd_has_files()) {
        int sx = top->wr.left + x, sy = top->wr.top + y;
        cursor_pos = (wb_point){ sx, sy };
        post_win(top, WB_WM_DND, (uint64_t)kind, (uint64_t)(uint16_t)(int16_t)sx | (uint64_t)(uint16_t)(int16_t)sy << 16);
    }
    pthread_mutex_unlock(&win_lock);
}

const wb_gui_host host_callbacks = {
    h_configure, h_close, h_pointer, h_key, h_focus, h_popup_configure, h_popup_done, h_selection_lost, h_scale, h_mods,
    h_dnd,
};

NTSTATUS wb_NtUserWbSetCursor(PVOID Cursor)
{
    wb_cursor c;
    if (Cursor) memcpy(&c, Cursor, sizeof c);
    else memset(&c, 0, sizeof c);
    pthread_mutex_lock(&win_lock);
    int same = c.id && c.id == cursor_id;
    cursor_id = c.id;
    static int debug = -1;
    if (debug < 0) debug = getenv("WB_DEBUG") != NULL;
    if (debug && cursor_hidden != (c.kind == 0)) fprintf(stderr, "winbridge: cursor %s\n", c.kind ? "shown" : "hidden");
    cursor_hidden = c.kind == 0;
    int ok = display_state > 0;
    int unlock = ok && ptr_locked && !cursor_hidden;   /* cursor back: the look/drag is over */
    if (unlock) ptr_locked = 0;
    int lock = ok && lock_wanted();                   /* hidden during a drag: camera look */
    pthread_mutex_unlock(&win_lock);
    if (unlock) drv->lock_pointer(0);
    if (lock) drv->lock_pointer(1);
    if (!same && ok) drv->set_cursor(&c);   /* the driver copies the pixels before returning */
    return STATUS_SUCCESS;
}

/* interactive move (Edges 0) or resize (xdg resize edges) driven by the compositor */
NTSTATUS wb_NtUserWbBeginMoveSize(HANDLE Window, ULONG Edges)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = top_of(get_win((uint64_t)Window));
    if (Edges == 0xFFFFFFFFu) {                   /* user32's move loop ended */
        move_hwnd = 0;
        pthread_mutex_unlock(&win_lock);
        return STATUS_SUCCESS;
    }
    if (w && w->drv_shown && w->drv_kind == WB_SURF_POPUP) {
        /* popups are placed by us, not the compositor: user32 runs the loop and the
         * cursor follows relative motion meanwhile (the window moves under the pointer) */
        move_hwnd = w->hwnd;
        pthread_mutex_unlock(&win_lock);
        return STATUS_NOT_SUPPORTED;
    }
    void *d = w && w->drv_shown && w->drv_kind != WB_SURF_POPUP ? w->drv : NULL;
    if (w) {
        keystate[VK_LBUTTON] &= (uint8_t)~0x80;   /* the compositor eats the release */
        capture_hwnd = 0;
    }
    pthread_mutex_unlock(&win_lock);
    if (!w) return STATUS_INVALID_HANDLE;
    if (d && drv) drv->begin_move(d, (int)Edges);
    return STATUS_SUCCESS;
}

typedef struct { uint32_t cbSize, dwFlags; uint64_t hwndTrack; uint32_t dwHoverTime, pad; } w_trackmouseevent;
_Static_assert(sizeof(w_trackmouseevent) == 24, "TRACKMOUSEEVENT");

NTSTATUS wb_NtUserWbTrackMouseEvent(PVOID Tme)
{
    w_trackmouseevent *t = Tme;
    if (!t) return STATUS_ACCESS_VIOLATION;
    if (t->cbSize != sizeof *t) return STATUS_INVALID_PARAMETER;
    pthread_mutex_lock(&win_lock);
    NTSTATUS st = STATUS_SUCCESS;
    if (t->dwFlags & TME_QUERY) {
        t->dwFlags = track_flags;
        t->hwndTrack = track_hwnd;
        t->dwHoverTime = track_hover_ms;
    } else if (t->dwFlags & TME_CANCEL) {
        if (track_hwnd == t->hwndTrack) {
            track_flags &= ~(t->dwFlags & (TME_HOVER | TME_LEAVE));
            if (!(track_flags & (TME_HOVER | TME_LEAVE))) { track_hwnd = 0; track_flags = 0; }
        }
    } else {
        wwin *w = get_win(t->hwndTrack);
        if (!w) st = STATUS_INVALID_HANDLE;
        else if (ptr_hwnd != w->hwnd) {
            /* not under the pointer: leave right away */
            if (t->dwFlags & TME_LEAVE) post_win(w, (t->dwFlags & TME_NONCLIENT) ? WM_NCMOUSELEAVE : WM_MOUSELEAVE, 0, 0);
        } else {
            if (track_hwnd != w->hwnd) track_flags = 0;
            track_hwnd = w->hwnd;
            track_flags |= t->dwFlags & (TME_HOVER | TME_LEAVE | TME_NONCLIENT);
            if (t->dwFlags & TME_HOVER) {
                track_hover_ms = t->dwHoverTime == 0xFFFFFFFFu || !t->dwHoverTime ? 400 : t->dwHoverTime;
                hover_pt = cursor_pos;
                clock_gettime(CLOCK_MONOTONIC, &hover_since);
                queue *q = get_queue(w->tid, 0);
                if (q) wake(q);
            }
        }
    }
    pthread_mutex_unlock(&win_lock);
    return st;
}

/* debugging (WB_SHOT_DIR, win_surface.c): a left click at x, y of a
 * top-level's surface, as if the compositor had sent it */
int wb_debug_click(uint32_t hwnd, int x, int y)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win(hwnd);
    int ours = w != NULL;
    /* a real click on a top-level gives it keyboard focus first, and with it
       activation (ownerless menus hang from the active window); a headless
       compositor never does */
    int activate = w && w->drv_kind != WB_SURF_POPUP && active_hwnd != hwnd;
    pthread_mutex_unlock(&win_lock);
    if (!ours) return 0;
    if (activate) { h_focus(hwnd, 1); usleep(100000); }
    h_pointer(hwnd, WB_PTR_ENTER, x, y, 0, 0, 0, 0);
    h_pointer(hwnd, WB_PTR_MOTION, x, y, 0, 0, 0, 0);
    usleep(100000);
    h_pointer(hwnd, WB_PTR_BUTTON, x, y, WB_BTN_LEFT, 1, 0, 0);
    usleep(150000);          /* Qt reads GetAsyncKeyState while handling the press */
    h_pointer(hwnd, WB_PTR_BUTTON, x, y, WB_BTN_LEFT, 0, 0, 0);
    return 1;
}

/* debugging (WB_SHOT_DIR/drop, win_surface.c): drags files onto a
 * top-level and drops them at x, y (surface pixels); paths are Unix paths,
 * one per line */
int wb_debug_drop(uint32_t hwnd, int x, int y, const char *paths)
{
    pthread_mutex_lock(&win_lock);
    int ours = get_win(hwnd) != NULL;
    pthread_mutex_unlock(&win_lock);
    if (!ours) return 0;
    size_t cap = strlen(paths) * 3 + 64, o = 0;
    char *uris = malloc(cap);
    if (!uris) return 0;
    for (const char *p = paths; *p; p++) {
        if (p == paths || p[-1] == '\n') { memcpy(uris + o, "file://", 7); o += 7; }
        unsigned char c = (unsigned char)*p;
        if (c == '\n') { uris[o++] = '\r'; uris[o++] = '\n'; }
        else if (c == ' ' || c == '%' || c >= 0x80) o += (size_t)snprintf(uris + o, cap - o, "%%%02X", c);
        else uris[o++] = (char)c;
    }
    uris[o] = 0;
    h_dnd(hwnd, WB_DND_ENTER, x - 40, y - 40, uris);
    free(uris);
    usleep(100000);
    h_dnd(hwnd, WB_DND_OVER, x, y, NULL);
    usleep(100000);
    h_dnd(hwnd, WB_DND_DROP, x, y, NULL);
    return 1;
}

/* debugging (WB_SHOT_DIR/type, win_surface.c): types UTF-8 text into a
 * top-level as key presses. {enter} {tab} {esc} {back} {del} {f5} and
 * {ctrl+X} / {shift+X} name keys; other characters go as US-layout keys
 * with their character, so TranslateMessage gives the WM_CHAR. */
static void debug_key(uint32_t hwnd, uint32_t vk, uint32_t ch)
{
    h_key(hwnd, vk, wb_vk_to_scan(vk), 1, 0, ch, 0);
    usleep(20000);
    h_key(hwnd, vk, wb_vk_to_scan(vk), 0, 0, 0, 0);
    usleep(20000);
}

static uint32_t us_vk(uint32_t c, int *shift)
{
    static const char plain[] = "`-=[]\\;',./", shifted[] = "~_+{}|:\"<>?";
    static const uint8_t oem[] = { 0xC0, 0xBD, 0xBB, 0xDB, 0xDD, 0xDC, 0xBA, 0xDE, 0xBC, 0xBE, 0xBF };
    static const char digits_shifted[] = ")!@#$%^&*(";
    *shift = 0;
    if (c >= 'a' && c <= 'z') return c - 32;
    if (c >= 'A' && c <= 'Z') { *shift = 1; return c; }
    if (c >= '0' && c <= '9') return c;
    if (c == ' ') return 0x20;
    for (int i = 0; i < 10; i++) if ((char)c == digits_shifted[i]) { *shift = 1; return '0' + i; }
    for (int i = 0; plain[i]; i++) {
        if ((char)c == plain[i]) return oem[i];
        if ((char)c == shifted[i]) { *shift = 1; return oem[i]; }
    }
    return 0xE7;                                       /* VK_PACKET: the character only */
}

int wb_debug_type(uint32_t hwnd, const char *s)
{
    pthread_mutex_lock(&win_lock);
    int ours = get_win(hwnd) != NULL;
    pthread_mutex_unlock(&win_lock);
    if (!ours) return 0;
    static const struct { const char *name; uint32_t vk, ch; } named[] = {
        { "enter", 0x0D, 13 }, { "tab", 0x09, 9 }, { "esc", 0x1B, 27 }, { "back", 0x08, 8 },
        { "del", 0x2E, 0 }, { "f5", 0x74, 0 }, { "up", 0x26, 0 }, { "down", 0x28, 0 },
    };
    while (*s) {
        if (*s == '{') {
            const char *e = strchr(s, '}');
            if (e) {
                char name[32];
                size_t n = (size_t)(e - s - 1) < sizeof name - 1 ? (size_t)(e - s - 1) : sizeof name - 1;
                memcpy(name, s + 1, n);
                name[n] = 0;
                s = e + 1;
                uint32_t mod = 0;
                char *key = name;
                if (!strncmp(name, "ctrl+", 5)) { mod = VK_CONTROL; key += 5; }
                else if (!strncmp(name, "shift+", 6)) { mod = VK_SHIFT; key += 6; }
                uint32_t vk = 0, ch = 0;
                for (size_t i = 0; i < sizeof named / sizeof *named; i++)
                    if (!strcmp(key, named[i].name)) { vk = named[i].vk; ch = named[i].ch; }
                if (!vk && key[0] && !key[1]) {
                    int sh;
                    vk = us_vk((unsigned char)key[0], &sh);
                    ch = mod == VK_CONTROL ? (uint32_t)((key[0] | 0x20) - 'a' + 1) : (unsigned char)key[0];
                }
                if (!vk) continue;
                if (mod) h_key(hwnd, mod, wb_vk_to_scan(mod), 1, 0, 0, 0);
                debug_key(hwnd, vk, ch);
                if (mod) h_key(hwnd, mod, wb_vk_to_scan(mod), 0, 0, 0, 0);
                continue;
            }
        }
        /* one UTF-8 character */
        uint32_t c = (unsigned char)*s++;
        int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (extra) c &= 0x3F >> extra;
        while (extra-- && (*s & 0xC0) == 0x80) c = (c << 6) | (*s++ & 0x3F);
        if (c == '\n') { debug_key(hwnd, 0x0D, 13); continue; }
        int sh;
        uint32_t vk = us_vk(c, &sh);
        if (sh) h_key(hwnd, VK_SHIFT, 0x2A, 1, 0, 0, 0);
        debug_key(hwnd, vk, c);
        if (sh) h_key(hwnd, VK_SHIFT, 0x2A, 0, 0, 0, 0);
    }
    return 1;
}
