/* wayland.c - the Wayland side of winbridge-gui.so.
 *
 * One connection per process, one event thread that dispatches the default
 * queue and turns pointer/keyboard/configure events into host callbacks.
 *
 * Surfaces: a top-level Windows window is an xdg_toplevel whose content is
 * the client area; frames come from the compositor (xdg-decoration, when it
 * offers server-side decorations) or are absent (custom-frame windows,
 * tiling compositors). Owned popups (menus, tooltips, dropdowns) are
 * xdg_popups placed relative to their owner's surface, since Wayland gives
 * no absolute positions; their xdg_popup role lives only while shown.
 * Owned windows with a caption are toplevels with xdg_toplevel.set_parent.
 *
 * Frames: the host keeps the window's pixels; present() copies them into a
 * free wl_shm buffer (pool of up to 4 per window, reused once the
 * compositor releases them), damages the dirty rectangle and commits.
 * Layered windows get ARGB8888 buffers (per-pixel alpha, color key or
 * constant alpha applied while copying).
 *
 * Keyboard: xkbcommon keymap from the compositor; evdev codes map to
 * Windows virtual keys and set-1 scancodes; repeat runs on a timerfd in the
 * event thread with the compositor's rate and delay.
 *
 * Scale: the host draws each window at a "render scale" (120ths, from the
 * process DPI awareness) and passes it with every present. With
 * wp_viewporter the buffer is shown at size * 120 / scale surface units, so
 * a 150 % window has 1.5x the pixels in the same logical size; without it
 * only integer scales map (wl_surface.set_buffer_scale). Pointer, configure
 * and popup coordinates are converted to the window's pixels here. The
 * compositor's preferred scale (wp_fractional_scale_v1, or the output's
 * integer scale) goes to the host, which sends WM_DPICHANGED.
 *
 * Clipboard: wl_data_device selection, text only (UTF-8). Reading an offer
 * happens on the caller's thread through a pipe while the event thread
 * keeps dispatching (so reading our own selection does not deadlock).
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#define _GNU_SOURCE
#include "gui.h"
#include "wb/keymap.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

int wb_text_metrics(const wb_font_req *req, wb_font_metrics *out);
int wb_text_extent(const wb_font_req *req, const uint32_t *text, int n, int *adv);
int wb_text_render(const wb_font_req *req, const uint32_t *text, int n, uint8_t *bm, int w, int h);
int wb_font_list(char *buf, int len);
int wb_gui_unix_call(uint32_t lib, uint32_t func, void *params);   /* egl.c */

#define MAX_BUFFERS 4

typedef struct {
    struct wl_buffer *buf;
    uint32_t *pixels;
    size_t    size;
    int       w, h;
    uint32_t  format;
    int       busy;           /* attached, not released yet */
} shm_buffer;

typedef struct surf {
    uint32_t win;
    int      kind;            /* WB_SURF_* */
    struct surf *parent;
    struct surf *next;        /* all surfaces */
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *top;
    struct xdg_popup *popup;
    struct zxdg_toplevel_decoration_v1 *deco;
    int      decorations;
    shm_buffer bufs[MAX_BUFFERS];
    int configured;           /* first xdg_surface.configure seen */
    int mapped;               /* a buffer was attached */
    int visible;
    int w, h;                 /* last presented size */
    int px, py;               /* popup: requested position relative to the parent */
    int pending_w, pending_h, pending_flags;
    int ack_pending, ack_w, ack_h, ack_host;   /* configure not acknowledged yet (see xdg_configure) */
    uint32_t ack_serial;
    int pop_x, pop_y, pop_w, pop_h, pop_new;
    int rscale;               /* render scale of the presented pixels, 120ths */
    int pscale;               /* the compositor's preferred scale (0: not told) */
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *fscale;
    int fixed;                /* min = max size follows the presented size */
    int fixed_w, fixed_h;     /* last size announced (units) */
} surf;

static const wb_gui_host *host;
static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_compositor *compositor;
static struct wl_subcompositor *subcompositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static uint32_t wm_base_version;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct zxdg_decoration_manager_v1 *deco_mgr;
static struct wp_viewporter *viewporter;
static struct wp_fractional_scale_manager_v1 *fscale_mgr;
static struct wl_data_device_manager *ddm;
static struct wl_data_device *data_device;
static struct wl_cursor_theme *cursor_theme;
static struct wl_surface *cursor_surface;
static wb_screen_info screen = { 1920, 1080, 60000, 1, 0, 0, "", 0 };

/* Wayland outputs are all tracked: Windows sees one screen, the fastest one. */
#define MAX_OUTPUTS 8
typedef struct {
    struct wl_output *o;
    uint32_t global_name;
    int32_t  pw, ph;
    char     name[64];
    int32_t  scale;
    int32_t  w, h, refresh_mhz;
    int      has_mode;
} wl_output_state;
static wl_output_state outs[MAX_OUTPUTS];
static int nouts;
static uint32_t input_serial;      /* last input event: selection, popups */
static uint32_t button_serial;     /* last button press: interactive move/resize */
static surf *surfaces;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;   /* surfaces, buffers, cursor, selection */
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;

/* ---------------- scale ---------------- */

static int div_round(int64_t v, int d) { return (int)(v >= 0 ? (v + d / 2) / d : (v - d / 2) / d); }
/* surface units to the window's pixels and back */
static int to_px(const surf *s, int v) { return s->rscale == 120 ? v : div_round((int64_t)v * s->rscale, 120); }
static int to_units(const surf *s, int v) { return s->rscale == 120 ? v : div_round((int64_t)v * 120, s->rscale); }
static int fixed_px(const surf *s, wl_fixed_t v) { return (int)(wl_fixed_to_double(v) * s->rscale / 120.0); }

static void frac_preferred(void *data, struct wp_fractional_scale_v1 *f, uint32_t scale)
{
    (void)f;
    surf *s = data;
    pthread_mutex_lock(&lock);
    int changed = s->pscale != (int)scale;
    s->pscale = (int)scale;
    screen.scale120 = (int)scale;          /* the best guess for the primary output */
    pthread_mutex_unlock(&lock);
    if (changed) host->scale(s->win, (int)scale);
}
static const struct wp_fractional_scale_v1_listener frac_listener = { frac_preferred };

static int out_index(struct wl_output *o);

/* the integer fallback: the surface entered an output */
static void surf_enter(void *data, struct wl_surface *ws, struct wl_output *o)
{
    (void)ws;
    surf *s = data;
    if (s->fscale || s->kind == WB_SURF_POPUP) return;
    int i = out_index(o);
    int scale = i >= 0 ? outs[i].scale : 0;
    int sc = (scale > 0 ? scale : (screen.scale > 0 ? screen.scale : 1)) * 120;
    if (s->pscale == sc) return;
    s->pscale = sc;
    host->scale(s->win, sc);
}
static void surf_leave(void *d, struct wl_surface *ws, struct wl_output *o) { (void)d; (void)ws; (void)o; }
static const struct wl_surface_listener surface_listener = { surf_enter, surf_leave };

/* ---------------- buffers ---------------- */

static void buffer_release(void *data, struct wl_buffer *b)
{
    (void)b;
    shm_buffer *sb = data;
    pthread_mutex_lock(&lock);
    sb->busy = 0;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
}
static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void buffer_free(shm_buffer *b)
{
    if (b->buf) wl_buffer_destroy(b->buf);
    if (b->pixels) munmap(b->pixels, b->size);
    memset(b, 0, sizeof *b);
}

static int buffer_alloc(shm_buffer *b, int w, int h, uint32_t format)
{
    size_t size = (size_t)w * h * 4;
    int fd = memfd_create("wb-shm", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return -1; }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    b->buf = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    b->pixels = p;
    b->size = size;
    b->w = w;
    b->h = h;
    b->format = format;
    b->busy = 0;
    wl_buffer_add_listener(b->buf, &buffer_listener, b);
    return 0;
}

/* a free buffer of the right size and format; lock held */
static shm_buffer *get_buffer(surf *s, int w, int h, uint32_t format)
{
    for (int tries = 0; tries < 50; tries++) {
        for (int i = 0; i < MAX_BUFFERS; i++) {
            shm_buffer *b = &s->bufs[i];
            if (b->buf && !b->busy && (b->w != w || b->h != h || b->format != format)) buffer_free(b);
            if (b->buf && !b->busy) return b;
        }
        for (int i = 0; i < MAX_BUFFERS; i++)
            if (!s->bufs[i].buf) return buffer_alloc(&s->bufs[i], w, h, format) == 0 ? &s->bufs[i] : NULL;
        struct timespec ts;                 /* all held by the compositor: wait a bit */
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 4 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&cond, &lock, &ts);
    }
    return NULL;
}

/* ---------------- xdg shell ---------------- */

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t serial) { (void)d; xdg_wm_base_pong(b, serial); }
static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void xdg_configure(void *data, struct xdg_surface *x, uint32_t serial)
{
    surf *s = data;
    pthread_mutex_lock(&lock);
    int first = !s->configured;
    s->configured = 1;
    int w = s->pending_w, h = s->pending_h, fl = s->pending_flags, kind = s->kind;
    /* a new size is acknowledged by the present that has it: the host resizes on the
     * app's thread later, and frames committed meanwhile would carry the old size into
     * the new state (resizing from the left edge shows a gap) */
    if (first || kind == WB_SURF_POPUP || ((!w || w == s->w) && (!h || h == s->h))) {
        xdg_surface_ack_configure(x, serial);   /* under the lock: serials go out in order */
        s->ack_pending = 0;
    } else {
        s->ack_pending = 1;
        s->ack_serial = serial;
        s->ack_w = w;
        s->ack_h = h;
        s->ack_host = 0;
    }
    int pop = s->pop_new, px = s->pop_x, py = s->pop_y, pw = s->pop_w, ph = s->pop_h;
    s->pop_new = 0;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
    if (kind == WB_SURF_POPUP) { if (pop) host->popup_configure(s->win, px, py, pw, ph); }
    else if (!first || w || h) host->configure(s->win, w, h, fl);
}

static void top_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states)
{
    (void)t;
    surf *s = data;
    int fl = 0;
    uint32_t *st;
    wl_array_for_each(st, states) {
        if (*st == XDG_TOPLEVEL_STATE_ACTIVATED) fl |= WB_CFG_ACTIVATED;
        else if (*st == XDG_TOPLEVEL_STATE_MAXIMIZED) fl |= WB_CFG_MAXIMIZED;
        else if (*st == XDG_TOPLEVEL_STATE_FULLSCREEN) fl |= WB_CFG_FULLSCREEN;
    }
    pthread_mutex_lock(&lock);
    s->pending_w = w > 0 ? to_px(s, w) : 0;
    s->pending_h = h > 0 ? to_px(s, h) : 0;
    s->pending_flags = fl;
    pthread_mutex_unlock(&lock);
}

static void top_close(void *data, struct xdg_toplevel *t) { (void)t; host->close(((surf *)data)->win); }
static void top_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) { (void)d; (void)t; (void)w; (void)h; }
static void top_caps(void *d, struct xdg_toplevel *t, struct wl_array *c) { (void)d; (void)t; (void)c; }
static const struct xdg_toplevel_listener top_listener = { top_configure, top_close, top_bounds, top_caps };
static const struct xdg_surface_listener xdg_listener = { xdg_configure };

static void pop_configure(void *data, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)p;
    surf *s = data;
    pthread_mutex_lock(&lock);
    s->pop_x = to_px(s, x); s->pop_y = to_px(s, y); s->pop_w = to_px(s, w); s->pop_h = to_px(s, h); s->pop_new = 1;
    pthread_mutex_unlock(&lock);
}
static void pop_done(void *data, struct xdg_popup *p)
{
    (void)p;
    if (getenv("WB_DEBUG")) fprintf(stderr, "winbridge-gui: compositor dismissed popup %#x\n", ((surf *)data)->win);
    host->popup_done(((surf *)data)->win);
}
static void pop_repositioned(void *d, struct xdg_popup *p, uint32_t token) { (void)d; (void)p; (void)token; }
static const struct xdg_popup_listener pop_listener = { pop_configure, pop_done, pop_repositioned };

/* ---------------- pointer ---------------- */

static surf *ptr_focus;
static int ptr_x, ptr_y;
static uint32_t ptr_enter_serial;

typedef struct {
    int kind;                 /* 0 hidden, 1 named, 2 image */
    char name[32];
    struct wl_buffer *buf;    /* image */
    uint32_t *pixels;
    size_t size;
    int w, h, hx, hy;
    uint64_t id;
} cursor_state;
static cursor_state cur = { 1, "left_ptr", NULL, NULL, 0, 0, 0, 0, 0, 0 };
static struct wl_buffer *old_cursor_buf;
static uint32_t *old_cursor_pixels;
static size_t old_cursor_size;

static uint32_t win_of(struct wl_surface *s)
{
    surf *p = s ? wl_surface_get_user_data(s) : NULL;
    return p ? p->win : 0;
}

/* fallbacks for theme cursor names (xcursor themes differ) */
static struct wl_cursor *theme_cursor(const char *name)
{
    static const char *const alias[][4] = {
        { "left_ptr", "default", "arrow", NULL },
        { "xterm", "text", "ibeam", NULL },
        { "watch", "wait", NULL, NULL },
        { "left_ptr_watch", "progress", "watch", NULL },
        { "crosshair", "cross", "tcross", NULL },
        { "sb_h_double_arrow", "ew-resize", "h_double_arrow", "col-resize" },
        { "sb_v_double_arrow", "ns-resize", "v_double_arrow", "row-resize" },
        { "bd_double_arrow", "nwse-resize", "size_fdiag", NULL },
        { "fd_double_arrow", "nesw-resize", "size_bdiag", NULL },
        { "fleur", "move", "all-scroll", "size_all" },
        { "hand2", "pointer", "hand1", "pointing_hand" },
        { "crossed_circle", "not-allowed", "forbidden", NULL },
        { "question_arrow", "help", "whats_this", NULL },
        { "sb_up_arrow", "up-arrow", "center_ptr", NULL },
    };
    if (!cursor_theme) return NULL;
    struct wl_cursor *c = wl_cursor_theme_get_cursor(cursor_theme, name);
    if (c) return c;
    for (size_t i = 0; i < sizeof alias / sizeof alias[0]; i++) {
        int hit = 0;
        for (int j = 0; j < 4 && alias[i][j]; j++) if (!strcmp(alias[i][j], name)) hit = 1;
        if (!hit) continue;
        for (int j = 0; j < 4 && alias[i][j]; j++) if ((c = wl_cursor_theme_get_cursor(cursor_theme, alias[i][j]))) return c;
    }
    return wl_cursor_theme_get_cursor(cursor_theme, "left_ptr");
}

/* apply the current cursor to the pointer; lock held */
static void apply_cursor(void)
{
    if (!pointer || !ptr_focus) return;
    if (cur.kind == 0 || !cursor_surface) { wl_pointer_set_cursor(pointer, ptr_enter_serial, NULL, 0, 0); return; }
    if (cur.kind == 2 && cur.buf) {
        wl_pointer_set_cursor(pointer, ptr_enter_serial, cursor_surface, cur.hx, cur.hy);
        wl_surface_attach(cursor_surface, cur.buf, 0, 0);
        wl_surface_damage(cursor_surface, 0, 0, cur.w, cur.h);
        wl_surface_commit(cursor_surface);
        return;
    }
    struct wl_cursor *c = theme_cursor(cur.name);
    if (!c || !c->image_count) return;
    struct wl_cursor_image *img = c->images[0];
    wl_pointer_set_cursor(pointer, ptr_enter_serial, cursor_surface, (int32_t)img->hotspot_x, (int32_t)img->hotspot_y);
    wl_surface_attach(cursor_surface, wl_cursor_image_get_buffer(img), 0, 0);
    wl_surface_damage(cursor_surface, 0, 0, (int32_t)img->width, (int32_t)img->height);
    wl_surface_commit(cursor_surface);
}

static struct zwp_relative_pointer_manager_v1 *rel_mgr;
static struct zwp_relative_pointer_v1 *rel_ptr;
static const struct zwp_relative_pointer_v1_listener rel_listener;

static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{
    (void)d; (void)p;
    pthread_mutex_lock(&lock);
    ptr_focus = s ? wl_surface_get_user_data(s) : NULL;
    ptr_enter_serial = serial;
    input_serial = serial;
    if (rel_mgr && !rel_ptr && pointer) {       /* relative motion feeds raw input (WM_INPUT) too */
        rel_ptr = zwp_relative_pointer_manager_v1_get_relative_pointer(rel_mgr, pointer);
        zwp_relative_pointer_v1_add_listener(rel_ptr, &rel_listener, NULL);
    }
    ptr_x = ptr_focus ? fixed_px(ptr_focus, x) : wl_fixed_to_int(x);
    ptr_y = ptr_focus ? fixed_px(ptr_focus, y) : wl_fixed_to_int(y);
    apply_cursor();
    surf *f = ptr_focus;
    pthread_mutex_unlock(&lock);
    if (f) host->pointer(f->win, WB_PTR_ENTER, ptr_x, ptr_y, 0, 0, 0, 0);
}

static void p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
    (void)d; (void)p; (void)serial;
    uint32_t w = win_of(s);
    if (w) host->pointer(w, WB_PTR_LEAVE, ptr_x, ptr_y, 0, 0, 0, 0);
    pthread_mutex_lock(&lock);
    ptr_focus = NULL;
    pthread_mutex_unlock(&lock);
}

static void p_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)d; (void)p;
    if (!ptr_focus) return;
    ptr_x = fixed_px(ptr_focus, x);
    ptr_y = fixed_px(ptr_focus, y);
    host->pointer(ptr_focus->win, WB_PTR_MOTION, ptr_x, ptr_y, 0, 0, 0, time);
}

static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button, uint32_t state)
{
    (void)d; (void)p;
    int b = button == 0x110 ? WB_BTN_LEFT : button == 0x111 ? WB_BTN_RIGHT : button == 0x112 ? WB_BTN_MIDDLE :
            button == 0x113 ? WB_BTN_X1 : button == 0x114 ? WB_BTN_X2 : 0;
    int pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
    input_serial = serial;
    if (pressed) button_serial = serial;
    if (b && ptr_focus) host->pointer(ptr_focus->win, WB_PTR_BUTTON, ptr_x, ptr_y, b, pressed, 0, time);
}

static void p_axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)d; (void)p;
    if (!ptr_focus) return;
    /* 10 units per notch on most compositors; WHEEL_DELTA = 120 per notch, positive = up / right */
    int wheel = (int)(wl_fixed_to_double(value) * 12.0);
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) wheel = -wheel;
    if (wheel) host->pointer(ptr_focus->win, axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? WB_PTR_WHEEL : WB_PTR_HWHEEL,
                             ptr_x, ptr_y, 0, 0, wheel, time);
}

static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void p_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener pointer_listener = {
    p_enter, p_leave, p_motion, p_button, p_axis, p_frame, p_axis_source, p_axis_stop, p_axis_discrete,
};

/* the program's exe name, lowercase ("robloxstudiobeta.exe"), like other Windows
 * layers use for the window class: desktop files match it with StartupWMClass and
 * task bars group and label windows by it. The launcher put the exe first in
 * /proc/self/cmdline. */
static const char *app_id(void)
{
    static char id[128];
    if (id[0]) return id;
    snprintf(id, sizeof id, "winbridge");
    char buf[4096];
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return id;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return id;
    buf[n] = 0;
    const char *b = strrchr(buf, '/');
    b = b ? b + 1 : buf;
    size_t l = strlen(b);
    if (l < 5 || l >= sizeof id || strcasecmp(b + l - 4, ".exe")) return id;
    for (size_t i = 0; i <= l; i++) id[i] = (char)tolower((unsigned char)b[i]);
    return id;
}

/* ---------------- pointer lock ----------------
 * A program that hides the cursor and keeps putting it back with SetCursorPos
 * (camera look, endless drags) measures how far the mouse moved from there.
 * Wayland cannot move the pointer, so the host asks for a lock instead: the
 * pointer stays put and relative motion is reported as WB_PTR_RELATIVE. */

static struct zwp_pointer_constraints_v1 *constraints;
static struct zwp_locked_pointer_v1 *locked;
static surf *locked_on;
static int lock_active;                 /* the compositor said "locked" */
static double rel_fx, rel_fy;           /* sub-pixel remainder */
static double raw_fx, raw_fy;           /* the same for the unaccelerated motion (raw input) */

static void drop_lock(void)             /* lock held */
{
    if (locked) zwp_locked_pointer_v1_destroy(locked);
    locked = NULL;
    locked_on = NULL;
    lock_active = 0;
}

static void lk_locked(void *d, struct zwp_locked_pointer_v1 *l)
{
    (void)d;
    pthread_mutex_lock(&lock);
    if (l == locked) { lock_active = 1; rel_fx = rel_fy = 0; }
    if (getenv("WB_DEBUG")) fprintf(stderr, "winbridge-gui: pointer locked\n");
    pthread_mutex_unlock(&lock);
}
static void lk_unlocked(void *d, struct zwp_locked_pointer_v1 *l)
{
    (void)d;
    pthread_mutex_lock(&lock);
    if (getenv("WB_DEBUG")) fprintf(stderr, "winbridge-gui: pointer unlocked by the compositor\n");
    if (l == locked) drop_lock();      /* oneshot: the object is dead, the next request makes a new one */
    pthread_mutex_unlock(&lock);
}
static const struct zwp_locked_pointer_v1_listener locked_listener = { lk_locked, lk_unlocked };

static void rel_motion(void *d, struct zwp_relative_pointer_v1 *r, uint32_t hi, uint32_t lo,
                       wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t udx, wl_fixed_t udy)
{
    (void)d; (void)r;
    pthread_mutex_lock(&lock);
    surf *f = lock_active ? locked_on : ptr_focus;
    int is_locked = lock_active;
    int ix = 0, iy = 0, rx = 0, ry = 0;
    if (f) {
        /* the cursor moves by the accelerated motion, in the window's pixels */
        rel_fx += wl_fixed_to_double(dx) * f->rscale / 120.0;
        rel_fy += wl_fixed_to_double(dy) * f->rscale / 120.0;
        ix = (int)rel_fx; iy = (int)rel_fy;
        rel_fx -= ix; rel_fy -= iy;
        /* raw input is the device's motion: Windows never accelerates or scales it. The
         * accelerated one shrank slow moves to 0/1 steps and blew up fast ones (Roblox
         * Studio's right-drag camera moved in steps and flicked) */
        raw_fx += wl_fixed_to_double(udx);
        raw_fy += wl_fixed_to_double(udy);
        rx = (int)raw_fx; ry = (int)raw_fy;
        raw_fx -= rx; raw_fy -= ry;
    }
    uint32_t win = f ? f->win : 0;
    pthread_mutex_unlock(&lock);
    uint32_t t = (uint32_t)((((uint64_t)hi << 32) | lo) / 1000);
    if (win && (rx || ry)) host->pointer(win, WB_PTR_RAW, rx, ry, 0, 0, 0, t);
    if (win && (ix || iy)) host->pointer(win, WB_PTR_RELATIVE, ix, iy, is_locked, 0, 0, t);   /* also unlocked: panel moves */
}
static const struct zwp_relative_pointer_v1_listener rel_listener = { rel_motion };

static void drv_lock_pointer(int on)
{
    pthread_mutex_lock(&lock);
    if (on && !locked && constraints && rel_mgr && pointer && ptr_focus) {
        if (!rel_ptr) {
            rel_ptr = zwp_relative_pointer_manager_v1_get_relative_pointer(rel_mgr, pointer);
            zwp_relative_pointer_v1_add_listener(rel_ptr, &rel_listener, NULL);
        }
        locked = zwp_pointer_constraints_v1_lock_pointer(constraints, ptr_focus->surface, pointer, NULL,
                                                         ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        zwp_locked_pointer_v1_add_listener(locked, &locked_listener, NULL);
        locked_on = ptr_focus;
        lock_active = 0;
        if (getenv("WB_DEBUG")) fprintf(stderr, "winbridge-gui: lock requested on %#x\n", ptr_focus->win);
    } else if (!on && locked) {
        if (getenv("WB_DEBUG")) fprintf(stderr, "winbridge-gui: lock released\n");
        drop_lock();
    }
    pthread_mutex_unlock(&lock);
    wl_display_flush(display);
}

/* ---------------- keyboard ---------------- */

static struct xkb_context *xkb_ctx;
static struct xkb_keymap *keymap;
static struct xkb_state *xkb_st;
static surf *kb_focus;
static int repeat_rate = 25, repeat_delay = 600;
static int repeat_fd = -1;
static uint32_t repeat_key, repeat_time;

static void emit_key(uint32_t key, int pressed, int repeat, uint32_t time)
{
    if (!kb_focus || key >= 128 || !wb_evdev_vk[key]) return;
    uint32_t ch = 0;
    if (pressed && xkb_st) ch = xkb_state_key_get_utf32(xkb_st, key + 8);
    host->key(kb_focus->win, wb_evdev_vk[key], wb_evdev_scan(key), pressed, repeat, ch, time);
}

static void arm_repeat(uint32_t key, uint32_t time)
{
    if (repeat_fd < 0 || repeat_rate <= 0) return;
    if (keymap && !xkb_keymap_key_repeats(keymap, key + 8)) return;
    repeat_key = key;
    repeat_time = time;
    struct itimerspec it = { { 0, 1000000000L / repeat_rate }, { repeat_delay / 1000, (repeat_delay % 1000) * 1000000L } };
    timerfd_settime(repeat_fd, 0, &it, NULL);
}

static void stop_repeat(void)
{
    struct itimerspec it = { { 0, 0 }, { 0, 0 } };
    if (repeat_fd >= 0) timerfd_settime(repeat_fd, 0, &it, NULL);
    repeat_key = 0;
}

static void k_keymap(void *d, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size)
{
    (void)d; (void)k;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *km = xkb_keymap_new_from_string(xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km) return;
    if (xkb_st) xkb_state_unref(xkb_st);
    if (keymap) xkb_keymap_unref(keymap);
    keymap = km;
    xkb_st = xkb_state_new(km);
}

static void k_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys)
{
    (void)d; (void)k; (void)keys;
    input_serial = serial;
    kb_focus = s ? wl_surface_get_user_data(s) : NULL;
    if (kb_focus) host->focus(kb_focus->win, 1);
}

static void k_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s)
{
    (void)d; (void)k; (void)serial;
    stop_repeat();
    uint32_t w = win_of(s);
    if (w) host->focus(w, 0);
    kb_focus = NULL;
}

static void k_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
    (void)d; (void)k;
    input_serial = serial;
    int pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    emit_key(key, pressed, 0, time);
    if (pressed) arm_repeat(key, time);
    else if (key == repeat_key) stop_repeat();
}

static void k_mods(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock_, uint32_t group)
{
    (void)d; (void)k; (void)serial;
    if (!xkb_st) return;
    xkb_state_update_mask(xkb_st, dep, lat, lock_, 0, 0, group);
    if (!kb_focus) return;
    static const struct { const char *name; uint32_t bit; } m[] = {
        { XKB_MOD_NAME_SHIFT, WB_MOD_SHIFT }, { XKB_MOD_NAME_CTRL, WB_MOD_CTRL }, { XKB_MOD_NAME_ALT, WB_MOD_ALT },
        { "Mod5", WB_MOD_ALT } /* AltGr (ISO_Level3_Shift) */, { XKB_MOD_NAME_LOGO, WB_MOD_WIN },
    };
    uint32_t held = 0;
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++)
        if (xkb_state_mod_name_is_active(xkb_st, m[i].name, XKB_STATE_MODS_DEPRESSED) > 0) held |= m[i].bit;
    host->mods(kb_focus->win, held);
}

static void k_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay)
{
    (void)d; (void)k;
    repeat_rate = rate;
    repeat_delay = delay;
}

static const struct wl_keyboard_listener keyboard_listener = { k_keymap, k_enter, k_leave, k_key, k_mods, k_repeat };

/* ---------------- clipboard (selection) ---------------- */

static struct wl_data_offer *sel_offer;     /* current foreign selection */
static int sel_offer_text;                  /* it offers text */
static struct wl_data_offer *new_offer;     /* being introduced (mime types arriving) */
static int new_offer_text;
static struct wl_data_source *own_source;   /* our selection, while we hold it */
static char *own_text;
static size_t own_len;

static int new_offer_uris;                  /* it offers text/uri-list (files: drag and drop) */

static void offer_mime(void *d, struct wl_data_offer *o, const char *mime)
{
    (void)d;
    if (o == new_offer && (!strcmp(mime, "text/plain;charset=utf-8") || !strcmp(mime, "UTF8_STRING") ||
                           !strcmp(mime, "text/plain")))
        new_offer_text = 1;
    if (o == new_offer && !strcmp(mime, "text/uri-list")) new_offer_uris = 1;
}
static void offer_actions(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static void offer_action(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static const struct wl_data_offer_listener offer_listener = { offer_mime, offer_actions, offer_action };

static void dd_offer(void *d, struct wl_data_device *dd, struct wl_data_offer *o)
{
    (void)d; (void)dd;
    new_offer = o;
    new_offer_text = 0;
    new_offer_uris = 0;
    wl_data_offer_add_listener(o, &offer_listener, NULL);
}

/* ---------------- drag and drop (files in) ----------------
 * A drag that offers text/uri-list is accepted as a copy. Its list is read
 * on enter (programs look at the data in DragEnter to decide), the host
 * turns it into CF_HDROP and posts WB_WM_DND to the window. */

static struct wl_data_offer *dnd_offer;     /* the drag over one of our surfaces */
static uint32_t dnd_win;                    /* its window cookie */
static int dnd_x, dnd_y;                    /* last position, surface pixels */

static char *offer_read(struct wl_data_offer *o, const char *mime)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return NULL;
    wl_data_offer_receive(o, mime, p[1]);
    close(p[1]);
    wl_display_flush(display);
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    while (buf) {
        struct pollfd pf = { p[0], POLLIN, 0 };
        if (poll(&pf, 1, 2000) <= 0) break;            /* the source never answered: what came */
        if (len + 1024 > cap) { char *n = realloc(buf, cap *= 2); if (!n) { free(buf); buf = NULL; break; } buf = n; }
        ssize_t r = read(p[0], buf + len, cap - len - 1);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        len += (size_t)r;
        if (len > (16u << 20)) break;
    }
    close(p[0]);
    if (buf) buf[len] = 0;
    return buf;
}

static void dnd_end(void)
{
    if (dnd_offer) wl_data_offer_destroy(dnd_offer);
    dnd_offer = NULL;
    dnd_win = 0;
}

static void dd_enter(void *d, struct wl_data_device *dd, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y,
                     struct wl_data_offer *o)
{
    (void)d; (void)dd;
    int uris = o && o == new_offer && new_offer_uris;
    if (o == new_offer) new_offer = NULL;
    dnd_end();
    surf *sf = s ? wl_surface_get_user_data(s) : NULL;
    if (!o || !uris || !sf || !host->dnd) {
        if (o) { wl_data_offer_accept(o, serial, NULL); if (o != sel_offer) wl_data_offer_destroy(o); }
        return;
    }
    wl_data_offer_accept(o, serial, "text/uri-list");
    wl_data_offer_set_actions(o, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    dnd_offer = o;
    dnd_win = sf->win;
    dnd_x = fixed_px(sf, x);
    dnd_y = fixed_px(sf, y);
    char *list = offer_read(o, "text/uri-list");
    host->dnd(dnd_win, WB_DND_ENTER, dnd_x, dnd_y, list ? list : "");
    free(list);
}
static void dd_leave(void *d, struct wl_data_device *dd)
{
    (void)d; (void)dd;
    if (dnd_offer) host->dnd(dnd_win, WB_DND_LEAVE, dnd_x, dnd_y, NULL);
    dnd_end();
}
static void dd_motion(void *d, struct wl_data_device *dd, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
    (void)d; (void)dd; (void)t;
    if (!dnd_offer) return;
    pthread_mutex_lock(&lock);
    surf *sf = NULL;
    for (surf *z = surfaces; z; z = z->next) if (z->win == dnd_win) { sf = z; break; }
    if (sf) { dnd_x = fixed_px(sf, x); dnd_y = fixed_px(sf, y); }
    pthread_mutex_unlock(&lock);
    host->dnd(dnd_win, WB_DND_OVER, dnd_x, dnd_y, NULL);
}
static void dd_drop(void *d, struct wl_data_device *dd)
{
    (void)d; (void)dd;
    if (!dnd_offer) return;
    host->dnd(dnd_win, WB_DND_DROP, dnd_x, dnd_y, NULL);
    if (wl_data_offer_get_version(dnd_offer) >= 3) wl_data_offer_finish(dnd_offer);
    dnd_end();
}
static void dd_selection(void *d, struct wl_data_device *dd, struct wl_data_offer *o)
{
    (void)d; (void)dd;
    pthread_mutex_lock(&lock);
    if (sel_offer) wl_data_offer_destroy(sel_offer);
    sel_offer = o;
    sel_offer_text = o && o == new_offer ? new_offer_text : 0;
    if (o == new_offer) new_offer = NULL;
    int ours = own_source != NULL;
    pthread_mutex_unlock(&lock);
    if (!ours && o) host->selection_lost();
}
static const struct wl_data_device_listener dd_listener = { dd_offer, dd_enter, dd_leave, dd_motion, dd_drop, dd_selection };

static void src_target(void *d, struct wl_data_source *s, const char *mime) { (void)d; (void)s; (void)mime; }
static void src_send(void *d, struct wl_data_source *s, const char *mime, int32_t fd)
{
    (void)d; (void)mime;
    pthread_mutex_lock(&lock);
    if (s == own_source && own_text) {
        size_t off = 0;
        while (off < own_len) {
            ssize_t r = write(fd, own_text + off, own_len - off);
            if (r <= 0) { if (r < 0 && errno == EINTR) continue; break; }
            off += (size_t)r;
        }
    }
    pthread_mutex_unlock(&lock);
    close(fd);
}
static void src_cancelled(void *d, struct wl_data_source *s)
{
    (void)d;
    pthread_mutex_lock(&lock);
    if (s == own_source) { own_source = NULL; free(own_text); own_text = NULL; own_len = 0; }
    pthread_mutex_unlock(&lock);
    wl_data_source_destroy(s);
}
static void src_dnd_dropped(void *d, struct wl_data_source *s) { (void)d; (void)s; }
static void src_dnd_finished(void *d, struct wl_data_source *s) { (void)d; (void)s; }
static void src_action(void *d, struct wl_data_source *s, uint32_t a) { (void)d; (void)s; (void)a; }
static const struct wl_data_source_listener src_listener = {
    src_target, src_send, src_cancelled, src_dnd_dropped, src_dnd_finished, src_action,
};

static void drv_set_selection(const char *utf8, size_t len)
{
    if (!ddm || !data_device) return;
    char *copy = malloc(len + 1);
    if (!copy) return;
    memcpy(copy, utf8, len);
    copy[len] = 0;
    struct wl_data_source *src = wl_data_device_manager_create_data_source(ddm);
    wl_data_source_add_listener(src, &src_listener, NULL);
    wl_data_source_offer(src, "text/plain;charset=utf-8");
    wl_data_source_offer(src, "UTF8_STRING");
    wl_data_source_offer(src, "text/plain");
    pthread_mutex_lock(&lock);
    free(own_text);
    own_text = copy;
    own_len = len;
    own_source = src;              /* the old one gets cancelled by the compositor */
    pthread_mutex_unlock(&lock);
    wl_data_device_set_selection(data_device, src, input_serial);
    wl_display_flush(display);
}

static char *drv_get_selection(size_t *len)
{
    pthread_mutex_lock(&lock);
    if (own_source && own_text) {              /* ours: no round trip */
        char *r = malloc(own_len + 1);
        if (r) { memcpy(r, own_text, own_len + 1); *len = own_len; }
        pthread_mutex_unlock(&lock);
        return r;
    }
    if (!sel_offer || !sel_offer_text) { pthread_mutex_unlock(&lock); return NULL; }
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) { pthread_mutex_unlock(&lock); return NULL; }
    wl_data_offer_receive(sel_offer, "text/plain;charset=utf-8", fds[1]);
    pthread_mutex_unlock(&lock);
    close(fds[1]);
    wl_display_flush(display);
    size_t cap = 4096, n = 0;
    char *buf = malloc(cap);
    for (;;) {
        struct pollfd p = { fds[0], POLLIN, 0 };
        if (!buf || poll(&p, 1, 1000) <= 0) break;            /* a stuck source: give up after 1 s of silence */
        if (n + 1024 > cap) { char *b = realloc(buf, cap * 2); if (!b) break; buf = b; cap *= 2; }
        ssize_t r = read(fds[0], buf + n, cap - n - 1);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(fds[0]);
    if (!buf) return NULL;
    buf[n] = 0;
    *len = n;
    return buf;
}

/* ---------------- seat / output / registry ---------------- */

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &pointer_listener, NULL);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
        keyboard = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = { seat_caps, seat_name };

/* each output's geometry and current mode; the screen is the fastest one */
static int out_index(struct wl_output *o)
{
    for (int i = 0; i < nouts; i++) if (outs[i].o == o) return i;
    return -1;
}

static int out_slot(struct wl_output *o)
{
    int i = out_index(o);
    if (i >= 0) return i;
    if (nouts >= MAX_OUTPUTS) return -1;
    i = nouts++;
    memset(&outs[i], 0, sizeof outs[i]);
    outs[i].o = o;
    outs[i].scale = 1;
    return i;
}

/* Windows sees one screen: the output with the highest refresh rate. Programs
 * cap their frame rate to it (Roblox Studio ran at 60 on a 144 Hz monitor when
 * a 60 Hz second monitor was reported). Call with `lock` held. */
static void screen_update(void)
{
    int best = -1;
    for (int i = 0; i < nouts; i++) {
        if (!outs[i].has_mode || outs[i].w <= 0 || outs[i].h <= 0) continue;
        if (best < 0 || outs[i].refresh_mhz > outs[best].refresh_mhz) best = i;
    }
    if (best < 0) return;
    const wl_output_state *b = &outs[best];
    screen.width = b->w;
    screen.height = b->h;
    if (b->refresh_mhz > 0) screen.refresh_mhz = b->refresh_mhz;
    screen.phys_w_mm = b->pw;
    screen.phys_h_mm = b->ph;
    screen.scale = b->scale > 0 ? b->scale : 1;
    snprintf(screen.name, sizeof screen.name, "%s", b->name);
}

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub,
                         const char *make, const char *model, int32_t tr)
{
    (void)d; (void)x; (void)y; (void)sub; (void)make; (void)tr;
    pthread_mutex_lock(&lock);
    int i = out_slot(o);
    if (i >= 0) {
        outs[i].pw = pw;
        outs[i].ph = ph;
        snprintf(outs[i].name, sizeof outs[i].name, "%s", model ? model : "");
        screen_update();
    }
    pthread_mutex_unlock(&lock);
}
static void out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t r)
{
    (void)d;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    pthread_mutex_lock(&lock);
    int i = out_slot(o);
    if (i >= 0) {
        outs[i].w = w;
        outs[i].h = h;
        outs[i].refresh_mhz = r > 0 ? r : 0;
        outs[i].has_mode = 1;
        screen_update();
    }
    pthread_mutex_unlock(&lock);
}
static void out_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void out_scale(void *d, struct wl_output *o, int32_t f)
{
    (void)d;
    pthread_mutex_lock(&lock);
    int i = out_slot(o);
    if (i >= 0) {
        outs[i].scale = f > 0 ? f : 1;
        screen_update();
    }
    pthread_mutex_unlock(&lock);
}
static const struct wl_output_listener output_listener = { out_geometry, out_mode, out_done, out_scale };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
    (void)d;
    if (!strcmp(iface, wl_subcompositor_interface.name))
        subcompositor = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
    else if (!strcmp(iface, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        wm_base_version = ver < 3 ? ver : 3;          /* 3: xdg_popup.reposition */
        wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, wm_base_version);
        xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
    } else if (!strcmp(iface, wl_seat_interface.name) && !seat) {
        seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (!strcmp(iface, wl_output_interface.name)) {
        struct wl_output *o = wl_registry_bind(r, name, &wl_output_interface, ver < 2 ? ver : 2);
        pthread_mutex_lock(&lock);
        int i = out_slot(o);
        if (i >= 0) outs[i].global_name = name;
        pthread_mutex_unlock(&lock);
        if (i < 0) wl_output_destroy(o);
        else wl_output_add_listener(o, &output_listener, NULL);
    } else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name))
        deco_mgr = wl_registry_bind(r, name, &zxdg_decoration_manager_v1_interface, 1);
    else if (!strcmp(iface, wp_viewporter_interface.name))
        viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    else if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name))
        fscale_mgr = wl_registry_bind(r, name, &wp_fractional_scale_manager_v1_interface, 1);
    else if (!strcmp(iface, zwp_pointer_constraints_v1_interface.name))
        constraints = wl_registry_bind(r, name, &zwp_pointer_constraints_v1_interface, 1);
    else if (!strcmp(iface, zwp_relative_pointer_manager_v1_interface.name))
        rel_mgr = wl_registry_bind(r, name, &zwp_relative_pointer_manager_v1_interface, 1);
    else if (!strcmp(iface, wl_data_device_manager_interface.name))
        ddm = wl_registry_bind(r, name, &wl_data_device_manager_interface, ver < 3 ? ver : 3);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name)
{
    (void)d; (void)r;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nouts; i++) {
        if (outs[i].global_name != name) continue;
        wl_output_destroy(outs[i].o);
        outs[i] = outs[--nouts];
        screen_update();
        break;
    }
    pthread_mutex_unlock(&lock);
}
static const struct wl_registry_listener registry_listener = { reg_global, reg_remove };

/* ---------------- event thread ---------------- */

static volatile uint64_t ev_last_ms;     /* diagnostics: when the event thread last woke up */
static volatile int ev_busy;             /* ... and whether it is inside a dispatch now */

static void *event_thread(void *arg)
{
    (void)arg;
    int fd = wl_display_get_fd(display);
    for (;;) {
        while (wl_display_prepare_read(display) != 0) wl_display_dispatch_pending(display);
        wl_display_flush(display);
        struct pollfd p[2] = { { fd, POLLIN, 0 }, { repeat_fd, POLLIN, 0 } };
        int r = poll(p, repeat_fd >= 0 ? 2 : 1, -1);
        if (r < 0) {
            wl_display_cancel_read(display);
            if (errno == EINTR) continue;
            break;
        }
        if (p[0].revents & POLLIN) {
            if (wl_display_read_events(display) < 0) break;
        } else {
            wl_display_cancel_read(display);
        }
        if (p[0].revents & (POLLERR | POLLHUP)) break;
        { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); ev_last_ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000; }
        ev_busy = 1;
        wl_display_dispatch_pending(display);
        ev_busy = 0;
        if (repeat_fd >= 0 && (p[1].revents & POLLIN)) {
            uint64_t n;
            if (read(repeat_fd, &n, sizeof n) == sizeof n && repeat_key)
                for (uint64_t i = 0; i < n && i < 8; i++) emit_key(repeat_key, 1, 1, repeat_time);
        }
    }
    /* the compositor is gone (logout, crash): like ending a Windows session,
     * the process ends here; other threads (surface flushes, Vulkan WSI)
     * would otherwise fault on the dead display */
    fprintf(stderr, "winbridge: lost the Wayland connection, exiting\n");
    _exit(1);
}

static int drv_init(const wb_gui_host *h)
{
    host = h;
    display = wl_display_connect(NULL);
    if (!display) display = wl_display_connect("/mnt/wslg/runtime-dir/wayland-0");   /* WSLg as root */
    if (!display) return -1;
    xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);       /* globals */
    wl_display_roundtrip(display);       /* seat capabilities, output modes */
    if (!compositor || !shm || !wm_base) { wl_display_disconnect(display); display = NULL; return -1; }
    if (ddm && seat) {
        data_device = wl_data_device_manager_get_data_device(ddm, seat);
        wl_data_device_add_listener(data_device, &dd_listener, NULL);
    }
    cursor_theme = wl_cursor_theme_load(NULL, 24, shm);
    cursor_surface = wl_compositor_create_surface(compositor);
    repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(&t, &a, event_thread, NULL);
    pthread_attr_destroy(&a);
    return r == 0 ? 0 : -1;
}

/* ---------------- windows ---------------- */

static void set_deco(surf *s, int on)
{
    s->decorations = on;
    if (!deco_mgr || !s->top) return;
    if (!s->deco) s->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(deco_mgr, s->top);
    zxdg_toplevel_decoration_v1_set_mode(s->deco, on ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
                                                     : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static void *drv_create(uint32_t win, const char *title, int w, int h, const wb_surf_opts *o)
{
    surf *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->win = win;
    s->kind = o ? o->kind : WB_SURF_TOPLEVEL;
    s->parent = o ? o->parent : NULL;
    if (s->kind != WB_SURF_TOPLEVEL && !s->parent) s->kind = WB_SURF_TOPLEVEL;
    s->px = o ? o->x : 0;
    s->py = o ? o->y : 0;
    s->w = w > 0 ? w : 1;
    s->h = h > 0 ? h : 1;
    s->pending_w = w;
    s->pending_h = h;
    s->rscale = o && o->scale120 >= 60 ? o->scale120 : 120;
    s->fixed = o && o->fixed && s->kind != WB_SURF_POPUP;
    if (!viewporter && s->rscale % 120) s->rscale = 120;
    s->surface = wl_compositor_create_surface(compositor);
    wl_surface_add_listener(s->surface, &surface_listener, s);   /* also sets the user data */
    if (viewporter) s->viewport = wp_viewporter_get_viewport(viewporter, s->surface);
    if (fscale_mgr && viewporter && s->kind != WB_SURF_POPUP) {
        s->fscale = wp_fractional_scale_manager_v1_get_fractional_scale(fscale_mgr, s->surface);
        wp_fractional_scale_v1_add_listener(s->fscale, &frac_listener, s);
    }
    if (s->kind != WB_SURF_POPUP) {          /* popups get their role when shown */
        s->xdg = xdg_wm_base_get_xdg_surface(wm_base, s->surface);
        xdg_surface_add_listener(s->xdg, &xdg_listener, s);
        s->top = xdg_surface_get_toplevel(s->xdg);
        xdg_toplevel_add_listener(s->top, &top_listener, s);
        xdg_toplevel_set_title(s->top, title ? title : "");
        xdg_toplevel_set_app_id(s->top, app_id());
        if (s->kind == WB_SURF_TRANSIENT && s->parent->top) xdg_toplevel_set_parent(s->top, s->parent->top);
        set_deco(s, o ? o->decorations : 1);
        if (s->fixed) {                       /* before the first commit: the compositor decides tiling then */
            s->fixed_w = to_units(s, s->w);
            s->fixed_h = to_units(s, s->h);
            xdg_toplevel_set_min_size(s->top, s->fixed_w, s->fixed_h);
            xdg_toplevel_set_max_size(s->top, s->fixed_w, s->fixed_h);
        }
    }
    pthread_mutex_lock(&lock);
    s->next = surfaces;
    surfaces = s;
    pthread_mutex_unlock(&lock);
    return s;
}

static struct xdg_positioner *make_positioner(surf *s)
{
    struct xdg_positioner *p = xdg_wm_base_create_positioner(wm_base);
    /* in surface units: the parent's size, our position (both in pixels) and size */
    int pw = to_units(s->parent, s->parent->w), ph = to_units(s->parent, s->parent->h);
    int x = to_units(s, s->px), y = to_units(s, s->py), w = to_units(s, s->w), h = to_units(s, s->h);
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    /* the anchor point must lie in the parent; the rest goes in the offset */
    int ax = x < 0 ? 0 : x >= pw ? pw - 1 : x, ay = y < 0 ? 0 : y >= ph ? ph - 1 : y;
    xdg_positioner_set_size(p, w > 0 ? w : 1, h > 0 ? h : 1);
    xdg_positioner_set_anchor_rect(p, ax, ay, 1, 1);
    xdg_positioner_set_anchor(p, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(p, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_offset(p, x - ax, y - ay);
    xdg_positioner_set_constraint_adjustment(p, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
                                                XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
    return p;
}

static void popup_unmap(surf *s);
static void glsub_parent_gone(surf *s);

/* unmap the popups that hang from s (they must go before their parent); lock not held */
static void unmap_children(surf *s)
{
    for (;;) {
        surf *c = NULL;
        pthread_mutex_lock(&lock);
        for (surf *x = surfaces; x; x = x->next) if (x->parent == s && x->popup) { c = x; break; }
        pthread_mutex_unlock(&lock);
        if (!c) return;
        popup_unmap(c);
    }
}

static void popup_unmap(surf *s)
{
    unmap_children(s);
    if (s->popup) { xdg_popup_destroy(s->popup); s->popup = NULL; }
    if (s->xdg) { xdg_surface_destroy(s->xdg); s->xdg = NULL; }
    wl_surface_attach(s->surface, NULL, 0, 0);
    wl_surface_commit(s->surface);
    pthread_mutex_lock(&lock);
    s->mapped = 0;
    s->configured = 0;
    s->ack_pending = 0;
    s->visible = 0;
    pthread_mutex_unlock(&lock);
}

static void drv_show(void *p, int visible)
{
    surf *s = p;
    if (s->kind == WB_SURF_POPUP) {
        if (!visible) { popup_unmap(s); wl_display_flush(display); return; }
        if (s->popup) return;
        if (!s->parent->xdg) return;                 /* the parent is not mapped: nothing to hang from */
        s->xdg = xdg_wm_base_get_xdg_surface(wm_base, s->surface);
        xdg_surface_add_listener(s->xdg, &xdg_listener, s);
        struct xdg_positioner *pos = make_positioner(s);
        s->popup = xdg_surface_get_popup(s->xdg, s->parent->xdg, pos);
        xdg_positioner_destroy(pos);
        xdg_popup_add_listener(s->popup, &pop_listener, s);
    }
    pthread_mutex_lock(&lock);
    s->visible = visible;
    pthread_mutex_unlock(&lock);
    if (visible) {
        wl_surface_commit(s->surface);        /* no buffer: asks for the first configure */
        wl_display_flush(display);
        pthread_mutex_lock(&lock);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 2;
        while (!s->configured && pthread_cond_timedwait(&cond, &lock, &ts) == 0) {}
        int missed = !s->configured;
        pthread_mutex_unlock(&lock);
        if (missed) {
            struct timespec n;
            clock_gettime(CLOCK_MONOTONIC, &n);
            uint64_t now = (uint64_t)n.tv_sec * 1000 + (uint64_t)n.tv_nsec / 1000000;
            fprintf(stderr, "winbridge-gui: no configure for window %#x (kind %d, parent %#x, popup %p) in 2 s; "
                    "event thread woke %lu ms ago, %s\n", s->win, s->kind, s->parent ? s->parent->win : 0, (void *)s->popup,
                    (unsigned long)(now - ev_last_ms), ev_busy ? "still dispatching" : "idle");
        }
    } else {
        unmap_children(s);
        wl_surface_attach(s->surface, NULL, 0, 0);   /* unmap */
        wl_surface_commit(s->surface);
        pthread_mutex_lock(&lock);
        /* only unmapping a mapped surface resets it: one that never got a buffer
         * (a 0-wide frame, a window hidden before it painted) stays configured,
         * and the compositor sends no new configure on the next show */
        if (s->mapped) {
            s->configured = 0;
            s->ack_pending = 0;
        }
        s->mapped = 0;
        pthread_mutex_unlock(&lock);
        wl_display_flush(display);
    }
}

static void drv_move_popup(void *p, int x, int y, int w, int h)
{
    surf *s = p;
    if (s->kind != WB_SURF_POPUP) return;
    s->px = x;
    s->py = y;
    if (w > 0) s->w = w;
    if (h > 0) s->h = h;
    if (!s->popup || wm_base_version < 3) return;     /* takes effect on the next show */
    static uint32_t token;
    struct xdg_positioner *pos = make_positioner(s);
    xdg_popup_reposition(s->popup, pos, ++token);
    xdg_positioner_destroy(pos);
    wl_display_flush(display);
}

static inline uint32_t premul(uint32_t px, uint32_t a)
{
    uint32_t r = ((px >> 16) & 0xFF) * a / 255, g = ((px >> 8) & 0xFF) * a / 255, b = (px & 0xFF) * a / 255;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static int glsub_holes(surf *s, int w, int h, int (*out)[4], int max);

static void drv_present(void *p, const uint32_t *pixels, int stride, int w, int h, int dx, int dy, int dw, int dh,
                        const wb_present_fx *fx, int scale)
{
    surf *s = p;
    if (w <= 0 || h <= 0) return;
    pthread_mutex_lock(&lock);
    if (!s->visible || !s->configured) { pthread_mutex_unlock(&lock); return; }
    /* Vulkan/GL children cover parts of the window. What GDI left under them is never
     * painted again (Roblox Studio: the login window's frame, white): with a compositor
     * that draws windows translucent (Hyprland's opacity) it showed through. Under them
     * the window is transparent, so the desktop shows there, as with native apps. */
    int holes[16][4];
    int nh = fx ? 0 : glsub_holes(s, w, h, holes, 16);
    uint32_t format = fx || nh ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888;
    shm_buffer *b = get_buffer(s, w, h, format);
    if (!b) { pthread_mutex_unlock(&lock); return; }
    /* the buffer may hold an older frame: copy everything, damage only the change */
    if (nh) {
        for (int y = 0; y < h; y++) {
            const uint32_t *src = pixels + (size_t)y * stride;
            uint32_t *dst = b->pixels + (size_t)y * w;
            for (int x = 0; x < w; x++) dst[x] = src[x] | 0xFF000000u;
        }
        for (int i = 0; i < nh; i++)
            for (int y = holes[i][1]; y < holes[i][3]; y++)
                memset(b->pixels + (size_t)y * w + holes[i][0], 0, (size_t)(holes[i][2] - holes[i][0]) * 4);
        dx = 0; dy = 0; dw = w; dh = h;              /* holes move without the GDI pixels changing */
    } else if (!fx) {
        for (int y = 0; y < h; y++) memcpy(b->pixels + (size_t)y * w, pixels + (size_t)y * stride, (size_t)w * 4);
    } else {
        uint32_t ca = fx->const_alpha < 0 ? 0 : fx->const_alpha > 255 ? 255 : (uint32_t)fx->const_alpha;
        for (int y = 0; y < h; y++) {
            const uint32_t *src = pixels + (size_t)y * stride;
            uint32_t *dst = b->pixels + (size_t)y * w;
            for (int x = 0; x < w; x++) {
                uint32_t px = src[x];
                if (fx->use_key && (px & 0xFFFFFF) == (fx->key & 0xFFFFFF)) { dst[x] = 0; continue; }
                if (fx->per_pixel) {
                    if (ca == 255) dst[x] = px;
                    else {
                        uint32_t a = (px >> 24) * ca / 255;
                        uint32_t r = ((px >> 16) & 0xFF) * ca / 255, g = ((px >> 8) & 0xFF) * ca / 255, bl = (px & 0xFF) * ca / 255;
                        dst[x] = (a << 24) | (r << 16) | (g << 8) | bl;
                    }
                } else {
                    dst[x] = premul(px, ca);
                }
            }
        }
    }
    b->busy = 1;
    if (s->ack_pending && (s->ack_host || ((!s->ack_w || s->ack_w == w) && (!s->ack_h || s->ack_h == h)))) {
        xdg_surface_ack_configure(s->xdg, s->ack_serial);   /* this commit is the new state */
        s->ack_pending = 0;
    }
    if (scale < 60) scale = 120;
    if (!s->viewport && scale % 120) scale = 120;      /* integer buffer scales only */
    int rescale = !s->mapped || s->rscale != scale || s->w != w || s->h != h;
    if (rescale) { dx = 0; dy = 0; dw = w; dh = h; }
    s->mapped = 1;
    s->w = w;
    s->h = h;
    s->rscale = scale;
    pthread_mutex_unlock(&lock);
    if (s->fixed && s->top) {
        int uw = to_units(s, w), uh = to_units(s, h);
        if (uw != s->fixed_w || uh != s->fixed_h) {
            s->fixed_w = uw;
            s->fixed_h = uh;
            xdg_toplevel_set_min_size(s->top, uw, uh);
            xdg_toplevel_set_max_size(s->top, uw, uh);
        }
    }
    if (rescale && s->viewport) {
        if (scale == 120) wp_viewport_set_destination(s->viewport, -1, -1);
        else {
            int uw = to_units(s, w), uh = to_units(s, h);
            wp_viewport_set_destination(s->viewport, uw > 0 ? uw : 1, uh > 0 ? uh : 1);
        }
    } else if (rescale) {
        wl_surface_set_buffer_scale(s->surface, scale / 120);
    }
    wl_surface_attach(s->surface, b->buf, 0, 0);
    wl_surface_damage_buffer(s->surface, dx, dy, dw, dh);
    wl_surface_commit(s->surface);
    wl_display_flush(display);
}

/* the host applied the configure (maybe at another size): the next present acks it */
static void drv_configured(void *p)
{
    surf *s = p;
    pthread_mutex_lock(&lock);
    if (s->ack_pending) s->ack_host = 1;
    pthread_mutex_unlock(&lock);
}

static void drv_set_title(void *p, const char *title)
{
    surf *s = p;
    if (s->top) xdg_toplevel_set_title(s->top, title ? title : "");
    wl_display_flush(display);
}

static void drv_destroy(void *p)
{
    surf *s = p;
    unmap_children(s);
    pthread_mutex_lock(&lock);
    if (ptr_focus == s) ptr_focus = NULL;
    if (locked_on == s) drop_lock();
    pthread_mutex_unlock(&lock);
    glsub_parent_gone(s);           /* their wl_subsurfaces die with this surface */
    pthread_mutex_lock(&lock);
    if (kb_focus == s) { kb_focus = NULL; stop_repeat(); }
    for (surf **x = &surfaces; *x; x = &(*x)->next) if (*x == s) { *x = s->next; break; }
    for (surf *x = surfaces; x; x = x->next) if (x->parent == s) x->parent = NULL;   /* orphans stay unmapped */
    pthread_mutex_unlock(&lock);
    if (s->deco) zxdg_toplevel_decoration_v1_destroy(s->deco);
    if (s->fscale) wp_fractional_scale_v1_destroy(s->fscale);
    if (s->viewport) wp_viewport_destroy(s->viewport);
    if (s->popup) xdg_popup_destroy(s->popup);
    if (s->top) xdg_toplevel_destroy(s->top);
    if (s->xdg) xdg_surface_destroy(s->xdg);
    wl_surface_destroy(s->surface);
    wl_display_flush(display);
    /* buffers may still be referenced by events in flight: leak them with
     * the surf (a window is destroyed once; the amount is bounded) */
}

static void drv_screen_info(wb_screen_info *out)
{
    pthread_mutex_lock(&lock);
    *out = screen;
    pthread_mutex_unlock(&lock);
    if (out->scale120 < 60 || !viewporter) out->scale120 = (out->scale > 0 ? out->scale : 1) * 120;
}

static void drv_set_cursor(const wb_cursor *c)
{
    pthread_mutex_lock(&lock);
    if (!c || c->kind == 0) cur.kind = 0;
    else if (c->kind == 1) { cur.kind = 1; snprintf(cur.name, sizeof cur.name, "%s", c->name); }
    else if (c->kind == 2 && c->pixels && c->width > 0 && c->height > 0 && c->width <= 256 && c->height <= 256 && shm) {
        size_t size = (size_t)c->width * c->height * 4;
        int fd = memfd_create("wb-cursor", MFD_CLOEXEC);
        void *px = MAP_FAILED;
        if (fd >= 0 && ftruncate(fd, (off_t)size) == 0) px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (px != MAP_FAILED) {
            memcpy(px, c->pixels, size);
            struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
            struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, c->width, c->height, c->width * 4, WL_SHM_FORMAT_ARGB8888);
            wl_shm_pool_destroy(pool);
            /* keep the previous image one more change: the compositor may still show it */
            if (old_cursor_buf) wl_buffer_destroy(old_cursor_buf);
            if (old_cursor_pixels) munmap(old_cursor_pixels, old_cursor_size);
            old_cursor_buf = cur.buf;
            old_cursor_pixels = cur.pixels;
            old_cursor_size = cur.size;
            cur.buf = buf;
            cur.pixels = px;
            cur.size = size;
            cur.w = c->width; cur.h = c->height; cur.hx = c->hot_x; cur.hy = c->hot_y;
            cur.kind = 2;
        }
        if (fd >= 0) close(fd);
    }
    cur.id = c ? c->id : 0;
    apply_cursor();
    pthread_mutex_unlock(&lock);
    wl_display_flush(display);
}

static void drv_begin_move(void *p, int edges)
{
    surf *s = p;
    if (!s->top || !seat) return;
    if (edges) xdg_toplevel_resize(s->top, seat, button_serial, (uint32_t)edges);
    else xdg_toplevel_move(s->top, seat, button_serial);
    wl_display_flush(display);
}

static void drv_set_state(void *p, int state)
{
    surf *s = p;
    if (!s->top) return;
    switch (state) {
    case WB_STATE_MAXIMIZED:  xdg_toplevel_unset_fullscreen(s->top); xdg_toplevel_set_maximized(s->top); break;
    case WB_STATE_MINIMIZED:  xdg_toplevel_set_minimized(s->top); break;
    case WB_STATE_FULLSCREEN: xdg_toplevel_set_fullscreen(s->top, NULL); break;
    default:                  xdg_toplevel_unset_fullscreen(s->top); xdg_toplevel_unset_maximized(s->top); break;
    }
    wl_display_flush(display);
}

static void drv_set_decorations(void *p, int on)
{
    surf *s = p;
    set_deco(s, on);
    wl_display_flush(display);
}

/* ---------------- GL subsurfaces (egl.c, phase 7c-6) ----------------
 * A GL window is a wl_subsurface of its top-level in synchronized mode: a
 * frame it commits shows with the top-level's next commit, so a resize
 * lands in one compositor frame. Input goes to the top-level (empty input
 * region), whose host-side hit testing finds the child window. */

typedef struct glsub {
    surf *parent;
    struct wl_surface *surface;
    struct wl_subsurface *sub;
    struct wp_viewport *viewport;
    int bw, bh;                     /* size of the buffers the next commit brings (0: the window's) */
    int hole, hl, ht, hr, hb;       /* where it covers its parent, in the parent's pixels */
    struct glsub *next;
} glsub;

static glsub *glsubs;               /* all of them, under glsub_lock */
static pthread_mutex_t glsub_lock = PTHREAD_MUTEX_INITIALIZER;

/* lock held (glsub_lock is never held while taking it): the parts of s its
 * placed GL/Vulkan subsurfaces cover, clipped to w x h */
static int glsub_holes(surf *s, int w, int h, int (*out)[4], int max)
{
    int n = 0;
    pthread_mutex_lock(&glsub_lock);
    for (glsub *g = glsubs; g && n < max; g = g->next) {
        if (g->parent != s || !g->sub || !g->hole) continue;
        int l = g->hl < 0 ? 0 : g->hl, t = g->ht < 0 ? 0 : g->ht;
        int r = g->hr > w ? w : g->hr, b = g->hb > h ? h : g->hb;
        if (r <= l || b <= t) continue;
        out[n][0] = l; out[n][1] = t; out[n][2] = r; out[n][3] = b;
        n++;
    }
    pthread_mutex_unlock(&glsub_lock);
    return n;
}

/* a top-level / popup surface is destroyed: detach its GL subsurfaces, so the
 * next placement attaches them again (a new surf may reuse the address) */
static void glsub_parent_gone(surf *s)
{
    pthread_mutex_lock(&glsub_lock);
    for (glsub *g = glsubs; g; g = g->next)
        if (g->parent == s) {
            if (g->sub) wl_subsurface_destroy(g->sub);
            g->sub = NULL;
            g->parent = NULL;
        }
    pthread_mutex_unlock(&glsub_lock);
}

struct wl_display *wb_wl_display(void) { return display; }
void wb_wl_sub_attach(void *p, void *parent);

void *wb_wl_sub_create(void *parent, struct wl_surface **out)
{
    if (!display || !subcompositor || !compositor) return NULL;
    glsub *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->surface = wl_compositor_create_surface(compositor);
    struct wl_region *none = wl_compositor_create_region(compositor);
    wl_surface_set_input_region(g->surface, none);
    wl_region_destroy(none);
    if (viewporter) g->viewport = wp_viewporter_get_viewport(viewporter, g->surface);
    pthread_mutex_lock(&glsub_lock);
    g->next = glsubs;
    glsubs = g;
    pthread_mutex_unlock(&glsub_lock);
    wb_wl_sub_attach(g, parent);
    *out = g->surface;
    return g;
}

/* (re)attach to a top-level's surface: NULL leaves it off screen (a Vulkan
 * surface made before its window is shown, or a window that was hidden) */
void wb_wl_sub_attach(void *p, void *parent)
{
    glsub *g = p;
    surf *s = parent;
    if (!g) return;
    pthread_mutex_lock(&glsub_lock);
    if (g->parent == s && (g->sub || !s)) { pthread_mutex_unlock(&glsub_lock); return; }
    if (g->sub) wl_subsurface_destroy(g->sub);
    g->sub = NULL;
    g->hole = 0;
    g->parent = s && s->surface ? s : NULL;
    if (g->parent) {
        g->sub = wl_subcompositor_get_subsurface(subcompositor, g->surface, s->surface);
        wl_subsurface_set_sync(g->sub);
    }
    pthread_mutex_unlock(&glsub_lock);
    wl_display_flush(display);
}

/* the buffers its next commit brings are bw x bh (a swapchain not yet
 * recreated after a resize): crops must stay inside them */
void wb_wl_sub_buffer(void *p, int bw, int bh)
{
    glsub *g = p;
    if (g) { g->bw = bw; g->bh = bh; }
}

/* x, y, w, h: the GL window in the top-level's pixels; cropped to pw x ph */
void wb_wl_sub_place(void *p, int x, int y, int w, int h, int pw, int ph, int scale)
{
    glsub *g = p;
    if (!g || !g->sub) return;
    /* a crop past the buffer is a protocol error ("Box doesn't fit") that ends the
     * connection: crop as if the window were the buffer's size while they differ */
    if (g->bw > 0 && g->bh > 0) {
        if (w > g->bw) w = g->bw;
        if (h > g->bh) h = g->bh;
    }
    if (scale < 60 || (!g->viewport && scale % 120)) scale = 120;
    int l = x < 0 ? 0 : x, t = y < 0 ? 0 : y;
    int r = x + w > pw ? pw : x + w, b = y + h > ph ? ph : y + h;
    surf tmp = { 0 };
    tmp.rscale = scale;
    pthread_mutex_lock(&glsub_lock);
    g->hole = r > l && b > t;
    g->hl = l; g->ht = t; g->hr = r; g->hb = b;
    pthread_mutex_unlock(&glsub_lock);
    if (r <= l || b <= t) {                          /* nothing visible: park it outside */
        wl_subsurface_set_position(g->sub, -100000, -100000);
    } else {
        wl_subsurface_set_position(g->sub, to_units(&tmp, l), to_units(&tmp, t));
        if (g->viewport) {
            if (l == x && t == y && r == x + w && b == y + h && scale == 120) {
                wp_viewport_set_source(g->viewport, wl_fixed_from_int(-1), wl_fixed_from_int(-1),
                                       wl_fixed_from_int(-1), wl_fixed_from_int(-1));
                wp_viewport_set_destination(g->viewport, -1, -1);
            } else {
                wp_viewport_set_source(g->viewport, wl_fixed_from_int(l - x), wl_fixed_from_int(t - y),
                                       wl_fixed_from_int(r - l), wl_fixed_from_int(b - t));
                int uw = to_units(&tmp, r - l), uh = to_units(&tmp, b - t);
                wp_viewport_set_destination(g->viewport, uw > 0 ? uw : 1, uh > 0 ? uh : 1);
            }
        } else {
            wl_surface_set_buffer_scale(g->surface, scale / 120);
        }
    }
    struct wl_region *opaque = wl_compositor_create_region(compositor);
    wl_region_add(opaque, 0, 0, 0x7FFFFFFF, 0x7FFFFFFF);
    wl_surface_set_opaque_region(g->surface, opaque);
    wl_region_destroy(opaque);
}

/* after the GL frame was committed: apply it now if the top-level already
 * shows the size it belongs with; otherwise the top-level's next present does */
void wb_wl_sub_commit_parent(void *p, int pw, int ph)
{
    glsub *g = p;
    if (!g || !g->parent) return;
    pthread_mutex_lock(&lock);
    surf *s = g->parent;
    int alive = 0;
    for (surf *x = surfaces; x; x = x->next) if (x == s) { alive = 1; break; }
    int now = alive && s->mapped && s->w == pw && s->h == ph;
    pthread_mutex_unlock(&lock);
    if (now) wl_surface_commit(s->surface);
    wl_display_flush(display);
}

void wb_wl_sub_destroy(void *p)
{
    glsub *g = p;
    if (!g) return;
    pthread_mutex_lock(&glsub_lock);
    for (glsub **x = &glsubs; *x; x = &(*x)->next) if (*x == g) { *x = g->next; break; }
    pthread_mutex_unlock(&glsub_lock);
    if (g->viewport) wp_viewport_destroy(g->viewport);
    if (g->sub) wl_subsurface_destroy(g->sub);
    wl_surface_destroy(g->surface);
    wl_display_flush(display);
    free(g);
}

static const wb_gui_driver driver = {
    WB_GUI_VERSION, drv_init, drv_create, drv_destroy, drv_set_title, drv_show, drv_present, drv_screen_info,
    drv_move_popup, drv_set_cursor, drv_begin_move, drv_set_state, drv_set_decorations,
    drv_set_selection, drv_get_selection,
    wb_text_metrics, wb_text_extent, wb_text_render, drv_configured, wb_font_list, wb_gui_unix_call,
    drv_lock_pointer,
};

__attribute__((visibility("default"))) const wb_gui_driver *wb_gui_driver_get(void)
{
    return &driver;
}
