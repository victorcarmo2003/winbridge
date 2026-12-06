/* win_surface.c - top-level pixels: surfaces, presenting, painting
 *
 * A top-level's frame waits for the last EndPaint of its tree, so the
 * parent's background never shows on screen without its children.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#define _GNU_SOURCE
#include "win_private.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static void shot_start(void);

int surface_resize(wwin *w, int cw, int ch)
{
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    wb_surface *s = w->surf;
    if (!s) {
        s = calloc(1, sizeof *s);
        if (!s) return -1;
        w->surf = s;
    }
    if (s->bits && s->width == cw && s->height == ch) return 0;
    size_t size = (size_t)cw * ch * 4;
    /* top-levels of a process with an HWND slot: in a memfd other processes can map */
    int fd = win_slot && !(w->style & WS_CHILD) ? memfd_create("wb-window", MFD_CLOEXEC) : -1;
    size_t total = fd >= 0 ? WB_SHARED_HDR + size : size;
    if (fd >= 0 && ftruncate(fd, (off_t)total) < 0) { close(fd); fd = -1; total = size; }
    void *base = mmap(NULL, total, PROT_READ | PROT_WRITE, fd >= 0 ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS, fd, 0);
    if (base == MAP_FAILED) { if (fd >= 0) close(fd); return -1; }
    struct wb_shared_hdr *hdr = fd >= 0 ? base : NULL;
    uint32_t *bits = hdr ? (uint32_t *)((char *)base + WB_SHARED_HDR) : base;
    /* what no one paints shows black, as under Windows' compositor: Studio's
     * dark panels leave gaps around their D3D children, and white showed there */
    for (size_t i = 0; i < (size_t)cw * ch; i++) bits[i] = 0xFF000000;
    if (s->bits) {
        int cpw = s->width < cw ? s->width : cw, cph = s->height < ch ? s->height : ch;
        for (int y = 0; y < cph; y++) memcpy(bits + (size_t)y * cw, s->bits + (size_t)y * s->stride, (size_t)cpw * 4);
        if (w->old_bits) munmap(w->old_bits, w->old_size);    /* two resizes ago: nobody draws there now */
        w->old_bits = w->bits_base;
        w->old_size = w->bits_size;
        if (w->shared) w->shared->stale = 1;
    }
    w->bits_base = base;
    w->bits_size = total;
    w->shared = hdr;
    if (hdr) {
        hdr->magic = WB_SHARED_MAGIC;
        hdr->width = cw;
        hdr->height = ch;
        hdr->stride = cw;
    }
    s->bits = bits;
    s->width = cw;
    s->height = ch;
    s->stride = cw;
    s->dirty = (wb_rect){ 0, 0, cw, ch };
    s->generation++;
    s->layout = &win_layout;
    layout_changed();
    if (hdr) {
        share_sync_style(w);
        win_publish(w, fd);
        close(fd);
    }
    return 0;
}

typedef struct { void *drv; const uint32_t *bits; int stride, w, h; wb_rect r; int use_fx; wb_present_fx fx; int scale; } present_job;

/* a visible window of top's tree still waits for WM_PAINT: presenting now would show
 * the parent's background where the children have not drawn yet (flicker on resize) */
static int tree_paint_pending(wwin *top)
{
    if (!top->visible) return 0;
    if (top->has_update) return 1;
    for (int i = 1; i < win_hi; i++) {
        wwin *c = windows[i];
        if (!c || !c->used || !c->has_update || !c->visible || !(c->style & WS_CHILD)) continue;
        wwin *p = c;
        while (p && (p->style & WS_CHILD) && p->visible) p = get_win(p->parent);
        if (p == top) return 1;
    }
    return 0;
}

/* take the dirty rectangle of w for presenting; lock held */
static int take_present(wwin *w, present_job *j)
{
    wb_surface *s = w->surf;
    if (!s || !w->drv || !w->drv_shown || rect_empty(&s->dirty)) return 0;
    if (gl_waiting(w->hwnd)) return 0;            /* a GL child draws at the new size first */
    if (tree_paint_pending(w)) {                  /* the tree's last EndPaint presents */
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
        if (!w->defer_ms) w->defer_ms = ms;
        if (ms - w->defer_ms < 100) return 0;     /* an app that never paints still shows up */
    }
    w->defer_ms = 0;
    wb_rect full = { 0, 0, s->width, s->height }, d;
    if (!rect_intersect(&d, &s->dirty, &full)) { s->dirty = (wb_rect){ 0, 0, 0, 0 }; return 0; }
    j->drv = w->drv;
    j->bits = s->bits;
    j->stride = s->stride;
    j->w = s->width;
    j->h = s->height;
    j->r = d;
    j->scale = (int)render_scale(w);
    j->use_fx = (w->lflags & WB_LAYERED_ON) != 0;
    if (j->use_fx) {
        j->fx.per_pixel = (w->lflags & WB_LAYERED_PIXEL) != 0;
        j->fx.use_key = (w->lflags & WB_LAYERED_KEY) != 0;
        j->fx.key = w->lkey;
        j->fx.const_alpha = (w->lflags & WB_LAYERED_ALPHA) ? (int)w->lalpha : 255;
    }
    s->dirty = (wb_rect){ 0, 0, 0, 0 };
    return 1;
}

static void do_present(const present_job *j)
{
    static int fps = -1;
    if (fps < 0) fps = getenv("WB_FPS") != NULL;
    struct timespec a, b;
    if (fps) clock_gettime(CLOCK_MONOTONIC, &a);
    if (drv) drv->present(j->drv, j->bits, j->stride, j->w, j->h, j->r.left, j->r.top,
                          j->r.right - j->r.left, j->r.bottom - j->r.top, j->use_fx ? &j->fx : NULL, j->scale);
    if (!fps) return;
    /* WB_FPS=1: GDI frames per second, pixels copied, time in the driver */
    clock_gettime(CLOCK_MONOTONIC, &b);
    static uint64_t n, px, us, since;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    uint64_t now = (uint64_t)b.tv_sec * 1000000 + (uint64_t)b.tv_nsec / 1000;
    pthread_mutex_lock(&m);
    if (!since) since = now;
    n++;
    px += (uint64_t)j->w * j->h;
    us += now - ((uint64_t)a.tv_sec * 1000000 + (uint64_t)a.tv_nsec / 1000);
    if (now - since >= 2000000) {
        double s = (now - since) / 1e6;
        fprintf(stderr, "[fps] gdi: %.1f presents/s, %.1f Mpx/s copied, %.2f ms avg in the driver\n",
                n / s, px / s / 1e6, us / 1000.0 / n);
        n = px = us = 0;
        since = now;
    }
    pthread_mutex_unlock(&m);
}

/* present every dirty top-level window of a thread; call without the lock */
void flush_thread(uint32_t tid)
{
    static pthread_once_t shot_once = PTHREAD_ONCE_INIT;
    pthread_once(&shot_once, shot_start);
    present_job jobs[16];
    int n = 0;
    pthread_mutex_lock(&win_lock);
    for (int i = 1; i < win_hi && n < 16; i++) {
        wwin *w = windows[i];
        if (w && w->used && w->tid == tid && w->surf && take_present(w, &jobs[n])) n++;
    }
    pthread_mutex_unlock(&win_lock);
    for (int i = 0; i < n; i++) do_present(&jobs[i]);
}


NTSTATUS wb_NtUserInvalidateRect(HANDLE Window, PVOID Rect, ULONG Erase)
{
    pthread_mutex_lock(&win_lock);
    NTSTATUS st = STATUS_SUCCESS;
    int all = !Window;                     /* NULL: every window (of the process, here) */
    for (int i = 1; i < win_hi; i++) {
        wwin *w = windows[i];
        if (!w || !w->used || (!all && w->hwnd != (uint64_t)Window)) continue;
        invalidate(w, all ? NULL : (const wb_rect *)Rect, Erase != 0);
    }
    if (!all && !get_win((uint64_t)Window)) st = STATUS_INVALID_HANDLE;
    pthread_mutex_unlock(&win_lock);
    return st;
}

NTSTATUS wb_NtUserValidateRect(HANDLE Window, PVOID Rect)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win((uint64_t)Window);
    if (!w) { pthread_mutex_unlock(&win_lock); return STATUS_INVALID_HANDLE; }
    const wb_rect *r = Rect;
    /* bounding-rectangle update regions: validating a part that covers it clears it */
    if (!r || (r->left <= w->update.left && r->top <= w->update.top && r->right >= w->update.right && r->bottom >= w->update.bottom)) {
        w->has_update = 0;
        w->erase = 0;
        w->update = (wb_rect){ 0, 0, 0, 0 };
    }
    pthread_mutex_unlock(&win_lock);
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtUserBeginPaint(HANDLE Window, PVOID PaintStruct)
{
    w_paintstruct *ps = PaintStruct;
    if (!ps) return STATUS_ACCESS_VIOLATION;
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win((uint64_t)Window);
    if (!w) { pthread_mutex_unlock(&win_lock); return STATUS_INVALID_HANDLE; }
    memset(ps, 0, sizeof *ps);
    ps->fErase = w->erase;
    ps->rcPaint = w->has_update ? w->update : (wb_rect){ 0, 0, 0, 0 };
    w->has_update = 0;
    w->erase = 0;
    w->update = (wb_rect){ 0, 0, 0, 0 };
    pthread_mutex_unlock(&win_lock);
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtUserGetUpdateRect(HANDLE Window, PVOID Rect, PULONG NonEmpty)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win((uint64_t)Window);
    if (!w) { pthread_mutex_unlock(&win_lock); return STATUS_INVALID_HANDLE; }
    wb_rect r = w->has_update ? w->update : (wb_rect){ 0, 0, 0, 0 };
    int ne = w->has_update;
    pthread_mutex_unlock(&win_lock);
    if (Rect) memcpy(Rect, &r, sizeof r);
    if (NonEmpty) *NonEmpty = (ULONG)ne;
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtUserGetSurface(HANDLE Window, PVOID Info)
{
    wb_surface_info *si = Info;
    if (!si) return STATUS_ACCESS_VIOLATION;
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win((uint64_t)Window);
    if (!w) { pthread_mutex_unlock(&win_lock); return remote_get_surface((uint64_t)Window, si); }
    wwin *top = top_of(w);
    memset(si, 0, sizeof *si);
    if (top && top->surf) {
        int ox, oy;
        origin_in_top(w, &ox, &oy);
        si->surface = top->surf;
        si->org_x = ox;
        si->org_y = oy;
        wb_rect full = { 0, 0, top->surf->width, top->surf->height };
        int n = really_visible(w) ? vis_region(w, si->clips, WB_MAX_CLIP) : 0;
        if (n < 0) {
            /* too fragmented: the bounding box of the client area (may paint over siblings) */
            wb_rect c = { ox, oy, ox + client_w(w), oy + client_h(w) };
            n = rect_intersect(&si->clips[0], &c, &full);
        }
        int k = 0;
        for (int i = 0; i < n; i++) if (rect_intersect(&si->clips[k], &si->clips[i], &full)) k++;
        si->nclip = (uint32_t)k;
        si->clip = wbr_box(si->clips, k);
    }
    pthread_mutex_unlock(&win_lock);
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtUserFlushSurface(HANDLE Window)
{
    present_job j;
    int have = 0;
    pthread_mutex_lock(&win_lock);
    wwin *w = top_of(get_win((uint64_t)Window));
    if (w) have = take_present(w, &j);
    pthread_mutex_unlock(&win_lock);
    if (!w) return remote_flush((uint64_t)Window);
    if (have) do_present(&j);
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtUserWbSetLayered(HANDLE Window, ULONG Flags, ULONG Key, ULONG Alpha)
{
    pthread_mutex_lock(&win_lock);
    wwin *w = get_win((uint64_t)Window);
    if (!w) { pthread_mutex_unlock(&win_lock); return STATUS_INVALID_HANDLE; }
    w->lflags = Flags;
    /* COLORREF 0x00BBGGRR -> pixel 0x00RRGGBB */
    w->lkey = ((Key & 0xFF) << 16) | (Key & 0xFF00) | ((Key >> 16) & 0xFF);
    w->lalpha = Alpha > 255 ? 255 : Alpha;
    if (w->surf) {
        w->surf->alpha = (Flags & WB_LAYERED_ON) && (Flags & WB_LAYERED_PIXEL);
        w->surf->dirty = (wb_rect){ 0, 0, w->surf->width, w->surf->height };
    }
    pthread_mutex_unlock(&win_lock);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* debugging: with WB_SHOT_DIR set, touching "$WB_SHOT_DIR/shot" makes  */
/* every process write its visible top-levels' pixels there as PPM     */
/* files (only this process's windows, never the screen)               */

int wb_debug_click(uint32_t hwnd, int x, int y);   /* win_input.c */
int wb_debug_type(uint32_t hwnd, const char *s);
int wb_debug_drop(uint32_t hwnd, int x, int y, const char *paths);

static void shot_dump(const char *dir)
{
    char list[PATH_MAX];
    snprintf(list, sizeof list, "%s/%d-windows.txt", dir, (int)getpid());
    FILE *lf = fopen(list, "w");
    pthread_mutex_lock(&win_lock);
    for (int i = 1; i < win_hi; i++) {
        wwin *t = windows[i];
        if (lf && t && t->used && t->visible && t->surf) {
            char title[256] = "";
            if (t->text) wb_utf16_to_utf8(t->text, -1, title, sizeof title);
            fprintf(lf, "%llx %ld %ld %ld %ld %s\n", (unsigned long long)t->hwnd, (long)t->wr.left, (long)t->wr.top,
                    (long)t->wr.right, (long)t->wr.bottom, title);
        }
    }
    if (lf) fclose(lf);
    for (int i = 1; i < win_hi; i++) {
        wwin *w = windows[i];
        if (!w || !w->used || !w->visible || !w->surf || !w->surf->bits) continue;
        wb_surface *s = w->surf;
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%d-win-%llx-%dx%d.ppm", dir, (int)getpid(), (unsigned long long)w->hwnd, s->width, s->height);
        FILE *f = fopen(path, "wb");
        if (!f) continue;
        fprintf(f, "P6\n%d %d\n255\n", s->width, s->height);
        for (int y = 0; y < s->height; y++)
            for (int x = 0; x < s->width; x++) {
                uint32_t p = s->bits[(size_t)y * s->stride + x];
                unsigned char rgb[3] = { (unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p };
                fwrite(rgb, 1, 3, f);
            }
        fclose(f);
    }
    pthread_mutex_unlock(&win_lock);
}

static void *shot_thread(void *arg)
{
    const char *dir = arg;
    char trig[PATH_MAX];
    snprintf(trig, sizeof trig, "%s/shot", dir);
    struct stat st;
    struct timespec last = { 0, 0 };
    if (stat(trig, &st) == 0) last = st.st_mtim;       /* only touches after we started */
    for (;;) {
        char clk[PATH_MAX];
        snprintf(clk, sizeof clk, "%s/click", dir);
        FILE *cf = fopen(clk, "r");
        if (cf) {                                     /* "hwnd x y": a left click, by the window's owner */
            unsigned long long h;
            int x, y;
            int n = fscanf(cf, "%llx %d %d", &h, &x, &y);
            fclose(cf);
            if (n == 3 && wb_debug_click((uint32_t)h, x, y)) unlink(clk);
        }
        snprintf(clk, sizeof clk, "%s/type", dir);
        cf = fopen(clk, "r");
        if (cf) {                                     /* "hwnd text...": keys typed into that window */
            static char text[16384];
            size_t got = fread(text, 1, sizeof text - 1, cf);
            fclose(cf);
            text[got] = 0;
            char *sp = strchr(text, ' ');
            if (sp) {
                *sp = 0;
                size_t tl = strlen(sp + 1);
                if (tl && sp[tl] == '\n') sp[tl] = 0;  /* the file's own final newline */
                if (wb_debug_type((uint32_t)strtoull(text, NULL, 16), sp + 1)) unlink(clk);
            }
        }
        snprintf(clk, sizeof clk, "%s/drop", dir);
        cf = fopen(clk, "r");
        if (cf) {                                     /* "hwnd x y" then a path per line: files dropped there */
            static char list[16384];
            unsigned long long h;
            int x, y, n = fscanf(cf, "%llx %d %d\n", &h, &x, &y);
            size_t got = n == 3 ? fread(list, 1, sizeof list - 1, cf) : 0;
            fclose(cf);
            list[got] = 0;
            while (got && list[got - 1] == '\n') list[--got] = 0;
            if (n == 3 && got && wb_debug_drop((uint32_t)h, x, y, list)) unlink(clk);
        }
        if (stat(trig, &st) == 0 && (st.st_mtim.tv_sec != last.tv_sec || st.st_mtim.tv_nsec != last.tv_nsec)) {
            last = st.st_mtim;
            shot_dump(dir);
        }
        struct timespec ts = { 0, 500 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void shot_start(void)
{
    const char *dir = getenv("WB_SHOT_DIR");
    if (!dir || !*dir) return;
    pthread_t t;
    if (pthread_create(&t, NULL, shot_thread, (void *)dir) == 0) pthread_detach(t);
}

/* present what other processes drew into our shared top-levels (win_remote.c) */
void share_present_pending(void)
{
    present_job jobs[16];
    int n = 0;
    pthread_mutex_lock(&win_lock);
    for (int i = 1; i < win_hi && n < 16; i++) {
        wwin *w = windows[i];
        struct wb_shared_hdr *h = w && w->used ? w->shared : NULL;
        if (!h || !__atomic_load_n(&h->pending, __ATOMIC_ACQUIRE)) continue;
        while (__atomic_exchange_n(&h->lock, 1, __ATOMIC_ACQUIRE)) {}
        wb_rect d = h->dirty;
        h->dirty = (wb_rect){ 0, 0, 0, 0 };
        h->pending = 0;
        __atomic_store_n(&h->lock, 0, __ATOMIC_RELEASE);
        rect_union(&w->surf->dirty, &d);
        if (take_present(w, &jobs[n])) n++;
    }
    pthread_mutex_unlock(&win_lock);
    for (int i = 0; i < n; i++) do_present(&jobs[i]);
}
