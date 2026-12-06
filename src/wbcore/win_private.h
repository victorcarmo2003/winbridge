/* win_private.h - shared state of the window manager (window.c, win_*.c)
 *
 * Everything here runs under win_lock unless a comment says otherwise.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef WB_WIN_PRIVATE_H
#define WB_WIN_PRIVATE_H

#include "wbcore.h"
#include "gui/gui.h"
#include "wb/guiinfo.h"
#include "wb/rgnops.h"
#include "wb/fileinfo.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ---- Win32 constants used here ---- */
#define WM_DPICHANGED       0x02E0
#define WM_GETDPISCALEDSIZE 0x02E4
#define WM_NULL         0x0000
#define WM_SIZE         0x0005
#define WM_ACTIVATE     0x0006
#define WM_SETFOCUS     0x0007
#define WM_KILLFOCUS    0x0008
#define WM_PAINT        0x000F
#define WM_CLOSE        0x0010
#define WM_QUIT         0x0012
#define WM_KEYDOWN      0x0100
#define WM_KEYUP        0x0101
#define WM_CHAR         0x0102
#define WM_SYSKEYDOWN   0x0104
#define WM_SYSKEYUP     0x0105
#define WM_SYSCHAR      0x0106
#define WM_TIMER        0x0113
#define WM_MOUSEMOVE    0x0200
#define WM_LBUTTONDOWN  0x0201
#define WM_LBUTTONUP    0x0202
#define WM_LBUTTONDBLCLK 0x0203
#define WM_RBUTTONDOWN  0x0204
#define WM_RBUTTONUP    0x0205
#define WM_RBUTTONDBLCLK 0x0206
#define WM_MBUTTONDOWN  0x0207
#define WM_MBUTTONUP    0x0208
#define WM_MBUTTONDBLCLK 0x0209
#define WM_MOUSEWHEEL   0x020A
#define WM_XBUTTONDOWN  0x020B
#define WM_MOUSEHWHEEL  0x020E
#define WM_MOUSEHOVER   0x02A1
#define WM_NCMOUSELEAVE 0x02A2
#define WM_MOUSELEAVE   0x02A3
#define WM_CANCELMODE   0x001F
#define WM_DESTROYCLIPBOARD 0x0307
#define WM_USER         0x0400

#define WS_POPUP        0x80000000u
#define WS_CHILD        0x40000000u
#define WS_MINIMIZE     0x20000000u
#define WS_VISIBLE      0x10000000u
#define WS_DISABLED     0x08000000u
#define WS_CLIPSIBLINGS 0x04000000u
#define WS_CLIPCHILDREN 0x02000000u
#define WS_MAXIMIZE     0x01000000u
#define WS_CAPTION      0x00C00000u
#define WS_THICKFRAME   0x00040000u
#define WS_EX_TOPMOST   0x00000008u
#define WS_EX_TOOLWINDOW 0x00000080u
#define CS_DBLCLKS      0x0008u

#define SWP_NOZORDER    0x0004
#define HWND_TOP        0
#define HWND_BOTTOM     1
#define HWND_TOPMOST    ((uint64_t)-1)
#define HWND_NOTOPMOST  ((uint64_t)-2)

#define TME_HOVER     0x00000001u
#define TME_LEAVE     0x00000002u
#define TME_NONCLIENT 0x00000010u
#define TME_QUERY     0x40000000u
#define TME_CANCEL    0x80000000u

#define MK_XBUTTON1 0x20
#define MK_XBUTTON2 0x40
#define VK_XBUTTON1 0x05
#define VK_XBUTTON2 0x06
#define CW_USEDEFAULT   ((int32_t)0x80000000)

#define GWLP_WNDPROC    (-4)
#define GWLP_HINSTANCE  (-6)
#define GWLP_HWNDPARENT (-8)
#define GWLP_ID         (-12)
#define GWL_STYLE       (-16)
#define GWL_EXSTYLE     (-20)
#define GWLP_USERDATA   (-21)
#define GCLP_WNDPROC_   (-24)    /* class fields, via NtUserGetWindowLong(-1000 + index) */

#define SWP_NOSIZE      0x0001
#define SWP_NOMOVE      0x0002
#define SWP_SHOWWINDOW  0x0040
#define SWP_HIDEWINDOW  0x0080

#define SW_HIDE         0

#define MK_LBUTTON 0x01
#define MK_RBUTTON 0x02
#define MK_SHIFT   0x04
#define MK_CONTROL 0x08
#define MK_MBUTTON 0x10

#define VK_LBUTTON 0x01
#define VK_RBUTTON 0x02
#define VK_MBUTTON 0x04
#define VK_SHIFT   0x10
#define VK_CONTROL 0x11
#define VK_MENU    0x12
#define VK_F10     0x79

#define STATUS_CANNOT_FIND_CLASS ((NTSTATUS)0xC0000034)

/* ---- host-side views of Win32 structures (x64 layouts) ---- */
typedef struct {
    uint32_t cbSize, style;
    void    *lpfnWndProc;
    int32_t  cbClsExtra, cbWndExtra;
    void    *hInstance, *hIcon, *hCursor, *hbrBackground;
    const WCHAR *lpszMenuName, *lpszClassName;
    void    *hIconSm;
} w_wndclassex;
_Static_assert(sizeof(w_wndclassex) == 80, "WNDCLASSEXW");

typedef struct {
    void    *lpCreateParams, *hInstance, *hMenu, *hwndParent;
    int32_t  cy, cx, y, x;
    int32_t  style;
    const WCHAR *lpszName, *lpszClass;
    uint32_t dwExStyle;
} w_createstruct;
_Static_assert(sizeof(w_createstruct) == 80, "CREATESTRUCTW");

typedef struct {
    void    *hdc;
    int32_t  fErase;
    wb_rect  rcPaint;
    int32_t  fRestore, fIncUpdate;
    uint8_t  rgbReserved[32];
} w_paintstruct;
_Static_assert(sizeof(w_paintstruct) == 72, "PAINTSTRUCT");

/* ---- objects ---- */

#define MAX_CLASSES 256
#define MAX_WINDOWS 4096
#define MAX_QUEUES  256
#define CLASS_ATOM_BASE 0xC000

typedef struct {
    int      used;
    WCHAR    name[256];
    uint32_t style;
    void    *wndproc;
    int32_t  cls_extra, wnd_extra;
    void    *inst, *icon, *cursor, *brush, *icon_sm;
    void    *menu_name;
    uint8_t *extra;
} wclass;

typedef struct {
    int       used;
    uint32_t  hwnd;
    wclass   *cls;
    void     *wndproc;
    uint32_t  style, exstyle;
    uint32_t  parent, owner;       /* HWNDs */
    wb_rect   wr;                  /* window rect: screen coords (top-level) / parent client coords (child) */
    WCHAR    *text;
    uint32_t  tid;
    void     *inst;
    uint64_t  id;
    uint64_t  userdata;
    uint8_t  *extra;
    int       visible;
    int       has_update, erase;
    wb_rect   update;              /* client coords */
    /* top-level pixels */
    wb_surface *surf;
    void      *old_bits;           /* mapping of the bits before the last resize */
    size_t     old_size, bits_size;
    void      *bits_base;          /* mapping of the current bits (shared: the header page first) */
    struct wb_shared_hdr *shared;  /* published to the wbserver: other processes may draw here */
    void      *drv;                /* driver surface */
    int        drv_shown;
    int        drv_kind;           /* WB_SURF_* it was created as */
    uint32_t   pop_parent;         /* popup / transient: the top-level it hangs from */
    int64_t    z;                  /* among siblings: higher = above */
    int        custom_frame;       /* the app draws its own frame: no server decorations */
    uint32_t   lflags, lkey, lalpha;   /* layered: WB_LAYERED_*, color key (pixel), constant alpha */
    int64_t    defer_ms;           /* present held back since (CLOCK_MONOTONIC ms) while the tree paints */
    uint32_t   mon_scale;          /* top-level: its output's scale, 120ths (0: the primary's) */
    wb_rect    dpi_rect;           /* WM_DPICHANGED's suggested rect (the lParam points here) */
    int32_t    dpi_size[2];        /* WM_GETDPISCALEDSIZE's SIZE */
} wwin;

typedef struct entry {
    wb_msg m;
    int    internal;               /* INT_* */
    int    a, b, c;
} entry;

enum { INT_NONE = 0, INT_CONFIGURE, INT_FOCUS };

typedef struct sent {
    wb_msg m;
    struct sent *next;
    int    notify;
    int    done;
    uint64_t result;
    struct queue *from;
} sent;

typedef struct timer {
    uint32_t hwnd;
    uint64_t id;
    uint32_t elapse;
    void    *proc;
    struct timespec due;
    struct timer *next;
} timer;

/* a driver key press and its character (ch 0: none), for TranslateMessage */
typedef struct { uint32_t time, lparam, vk; uint32_t ch, live; } keychar;

typedef struct queue {
    uint32_t  tid;
    entry    *posted;
    size_t    n, cap;
    sent     *sent_head, *sent_tail;
    sent     *processing[32];
    int       nproc;
    sent     *waiting[32];
    int       nwait;
    timer    *timers;
    wb_object *event;              /* manual reset: set when something arrives */
    HANDLE    event_handle;
    int       quit;
    uint64_t  quit_code;
    keychar   chars[16];
    int       nchar;
    uint32_t *paint;               /* HWNDs that may wait for WM_PAINT (has_update set; may be stale) */
    int       npaint, paint_cap;
} queue;


/* clipboard: one store per process */
typedef struct { uint32_t format; uint32_t size; uint8_t *data; } cb_item;
typedef struct {
    cb_item  items[32];
    int      n;
    uint32_t seq, owner, opener, opener_tid;
    int      open, dirty;
    int      foreign;              /* another client holds the selection; not fetched yet */
} cb_store;

/* ---- state (win_core.c) ---- */

extern pthread_mutex_t win_lock;
extern wclass classes[MAX_CLASSES];
extern wwin  *windows[MAX_WINDOWS];
extern queue *queues[MAX_QUEUES];
extern uint32_t focus_hwnd, active_hwnd, capture_hwnd, hover_hwnd;
extern wb_point cursor_pos;
extern wb_point cursor_seen;
/* WB_CURSOR_TRACE=1: every relative move, cursor read/set and WM_MOUSEMOVE taken, with µs times */
extern int cursor_trace;
#define CTRACE(...) do { if (cursor_trace) cursor_trace_line(__VA_ARGS__); } while (0)
void cursor_trace_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern uint8_t keystate[256];
extern uint32_t last_click_time, last_click_hwnd, last_click_msg;
extern wb_point last_click_pt;
extern int next_x, next_y;
extern uint32_t win_layout;
static inline void layout_changed(void) { __atomic_add_fetch(&win_layout, 1, __ATOMIC_RELEASE); }
extern int win_hi;
extern int64_t z_top, z_bottom;
extern uint32_t track_hwnd, track_flags, track_hover_ms;
extern struct timespec hover_since;
extern wb_point hover_pt;
extern uint32_t ptr_hwnd;
extern cb_store cb;
extern uint64_t cursor_id;
extern int cursor_hidden, ptr_locked, clip_on;
extern uint64_t raw_mouse;
extern uint32_t move_hwnd;
int lock_wanted(void);                  /* win_lock held: the pointer should be locked now (marks it) */
extern wb_screen_info screen_default;
extern const wb_gui_driver *drv;
extern int drv_loaded;
extern int display_state;

/* ---- shared functions ---- */

const wb_gui_driver *gui_driver(void);
const wb_gui_driver *display(void);
void get_screen(wb_screen_info *si);
/* win_dpi.c */
extern int dpi_awareness;
extern uint32_t dpi_flags;
uint32_t primary_scale(void);
uint32_t system_dpi(void);
uint32_t render_scale(wwin *w);
uint32_t window_dpi(wwin *w);
void get_screen_app(wb_screen_info *si);
LONG system_metric(int index, uint32_t dpi);
void dpi_scale_changed(wwin *w, uint32_t scale);
/* win_gl.c */
typedef struct { int ok, w, h, x, y, scale, pw, ph; uint32_t top; void *parent; } placement;
placement place_of(uint32_t hwnd);
void gl_window_destroyed(uint32_t hwnd);
void gl_window_moved(uint32_t hwnd);
void gl_thread_sync(void);
int gl_waiting(uint32_t top);
/* win_vk.c */
void vk_windows_moved(void);
uint64_t fps_now_us(void);
void fps_note(uint64_t key, uint32_t w, uint32_t h, uint64_t blocked_us);
void vk_window_destroyed(uint32_t hwnd);
NTSTATUS vk_wsi_call(ULONG func, PVOID params);
uint32_t now_ms(void);
wwin *get_win(uint64_t h);
wwin *top_of(wwin *w);
void origin_in_top(wwin *w, int *x, int *y);
void screen_origin(wwin *w, int *x, int *y);
int really_visible(wwin *w);
int vis_region(wwin *w, wb_rect *out, int cap);
wwin *child_at(wwin *p, int x, int y, int flags, uint32_t skip);
wwin *hit_window(wwin *t, int x, int y, uint32_t skip);
int same_level(const wwin *a, const wwin *b);
void z_place(wwin *w, wwin *below);
void invalidate(wwin *w, const wb_rect *r, int erase);
void mark_update(wwin *w);
wwin *next_paint(queue *q, uint64_t hfilter);
WCHAR *wdup(const WCHAR *s);
void to_utf8(const WCHAR *s, char *out, size_t cap);
int wcsicmp_(const WCHAR *a, const WCHAR *b);
queue *get_queue(uint32_t tid, int create);
int push_entry(queue *q, const entry *e);
int post_to(queue *q, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp);
int post_win(wwin *w, uint32_t msg, uint64_t wp, uint64_t lp);
void dnd_set_files(const char *uris);   /* win_state.c, win_lock held: the drag's text/uri-list, NULL = none */
int  dnd_has_files(void);
void send_notify(wwin *w, uint32_t msg, uint64_t wp, uint64_t lp);
int surface_resize(wwin *w, int cw, int ch);

/* win_remote.c: top-level pixels shared with other processes.
 * Each process with a display gets an HWND slot from the wbserver, so HWNDs
 * are unique across processes: hwnd = WB_HWND_DESKTOP + 4 * (slot * MAX_WINDOWS + index).
 * A top-level's pixels live in a memfd (header page, then the bits) published
 * to the wbserver; another process (Chromium's GPU process) maps it, draws
 * through a window DC and signals the owner's eventfd, whose thread presents. */
#define WB_SHARED_HDR   4096
#define WB_SHARED_MAGIC 0x57425357u     /* "WSBW" */
struct wb_shared_hdr {
    uint32_t magic;
    volatile uint32_t stale;           /* owner resized or destroyed the window: query again */
    volatile uint32_t lock;            /* spinlock for dirty/pending */
    volatile uint32_t pending;         /* other processes drew; the owner has not presented yet */
    int32_t  width, height, stride;
    volatile uint32_t style, exstyle;
    wb_rect  dirty;                    /* drawn by other processes */
};
extern uint32_t win_slot;              /* 0: not shared (no display, or no wbserver) */
void win_share_init(void);             /* call without win_lock */
void win_publish(wwin *w, int fd);     /* win_lock held */
void win_unpublish(wwin *w);           /* win_lock held */
void share_sync_style(wwin *w);        /* win_lock held */
void share_present_pending(void);      /* call without win_lock */
NTSTATUS remote_get_surface(uint64_t hwnd, wb_surface_info *si);
NTSTATUS remote_flush(uint64_t hwnd);
NTSTATUS remote_window_long(uint64_t hwnd, LONG index, uint64_t *v);
void flush_thread(uint32_t tid);
uint64_t mk_flags(void);
extern const wb_gui_host host_callbacks;

/* ---- small helpers ---- */


static inline uint32_t cur_tid(void) { return wb_cur_thread ? wb_cur_thread->u.thread.tid : 0; }

static inline int rect_empty(const wb_rect *r) { return r->left >= r->right || r->top >= r->bottom; }

static inline void rect_union(wb_rect *d, const wb_rect *s)
{
    if (rect_empty(s)) return;
    if (rect_empty(d)) { *d = *s; return; }
    if (s->left < d->left) d->left = s->left;
    if (s->top < d->top) d->top = s->top;
    if (s->right > d->right) d->right = s->right;
    if (s->bottom > d->bottom) d->bottom = s->bottom;
}

static inline int rect_intersect(wb_rect *d, const wb_rect *a, const wb_rect *b)
{
    d->left = a->left > b->left ? a->left : b->left;
    d->top = a->top > b->top ? a->top : b->top;
    d->right = a->right < b->right ? a->right : b->right;
    d->bottom = a->bottom < b->bottom ? a->bottom : b->bottom;
    if (rect_empty(d)) { memset(d, 0, sizeof *d); return 0; }
    return 1;
}

static inline int client_w(const wwin *w) { return w->wr.right - w->wr.left; }
static inline int client_h(const wwin *w) { return w->wr.bottom - w->wr.top; }

static inline int is_child(const wwin *w) { return (w->style & WS_CHILD) != 0; }

static inline uint32_t parent_of(const wwin *w) { return is_child(w) ? w->parent : 0; }

static inline int wlen(const WCHAR *s) { int n = 0; if (s) while (s[n]) n++; return n; }

static inline void wake(queue *q) { wb_event_signal(q->event, 1); }

static inline void fill_msg(wb_msg *m, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp)
{
    memset(m, 0, sizeof *m);
    m->hwnd = hwnd;
    m->message = msg;
    m->wparam = wp;
    m->lparam = lp;
    m->time = now_ms();
    m->pt = cursor_pos;
}

static inline uint64_t pack_pt(int x, int y) { return ((uint64_t)(uint16_t)(int16_t)y << 16) | (uint16_t)(int16_t)x; }

static inline int ts_before(const struct timespec *a, const struct timespec *b)
{
    return a->tv_sec < b->tv_sec || (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}

static inline void ts_add_ms(struct timespec *t, uint32_t ms)
{
    t->tv_sec += ms / 1000;
    t->tv_nsec += (long)(ms % 1000) * 1000000;
    if (t->tv_nsec >= 1000000000) { t->tv_sec++; t->tv_nsec -= 1000000000; }
}

#endif
