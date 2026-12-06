/* gui.h - interface between the host (winbridge) and its GUI driver,
 * winbridge-gui.so. The driver is dlopen'ed on the first window or text
 * request, so console programs never load libwayland or FreeType.
 *
 *   host -> driver: wb_gui_driver (Wayland surfaces, text rasterization)
 *   driver -> host: wb_gui_host   (input and window events, from the
 *                                  driver's event thread)
 *
 * Windows are identified on the driver side by an opaque `void *surf` and
 * on the host side by the `uint32_t win` cookie passed at creation.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef WB_GUI_H
#define WB_GUI_H

#include <stddef.h>
#include <stdint.h>
#include "wb/guiinfo.h"

#define WB_GUI_VERSION 10

enum wb_ptr_kind { WB_PTR_ENTER = 1, WB_PTR_LEAVE, WB_PTR_MOTION, WB_PTR_BUTTON, WB_PTR_WHEEL, WB_PTR_HWHEEL,
                   WB_PTR_RELATIVE /* v7: pointer locked, x/y = motion in pixels */,
                   WB_PTR_RAW      /* v9: x/y = device motion without acceleration (raw input) */ };
enum wb_button   { WB_BTN_LEFT = 1, WB_BTN_RIGHT, WB_BTN_MIDDLE, WB_BTN_X1, WB_BTN_X2 };

/* configure flags */
#define WB_CFG_ACTIVATED  0x1
#define WB_CFG_MAXIMIZED  0x2
#define WB_CFG_FULLSCREEN 0x4

typedef struct {
    /* xdg_toplevel configure: new client size (0 = keep), WB_CFG_* */
    void (*configure)(uint32_t win, int width, int height, int flags);
    void (*close)(uint32_t win);
    /* x, y in surface (client) pixels; wheel: value in WHEEL_DELTA units (+ = away from user / right) */
    void (*pointer)(uint32_t win, int kind, int x, int y, int button, int pressed, int wheel, uint32_t time);
    /* vk: Windows virtual key; scan: PC set-1 scancode (bit 8 = extended);
     * ch: UTF-32 character the key produces with the current modifiers (0: none) */
    void (*key)(uint32_t win, uint32_t vk, uint32_t scan, int pressed, int repeat, uint32_t ch, uint32_t time);
    void (*focus)(uint32_t win, int gained);
    /* xdg_popup configure: position relative to the parent surface, size */
    void (*popup_configure)(uint32_t win, int x, int y, int width, int height);
    void (*popup_done)(uint32_t win);
    /* another client took the selection (clipboard) */
    void (*selection_lost)(void);
    /* the compositor's preferred scale for a surface changed, in 120ths (v5) */
    void (*scale)(uint32_t win, int scale120);
    /* the modifiers held, from wl_keyboard.modifiers: WB_MOD_* (v8). Compositors
     * can report modifiers with no key events for them (Hyprland's sendshortcut,
     * keys already held when the focus enters) */
    void (*mods)(uint32_t win, uint32_t mods);
    /* drag and drop of files (v10): kind WB_DND_*, x/y in surface pixels;
     * uris: the text/uri-list of the drag, on WB_DND_ENTER only (else NULL) */
    void (*dnd)(uint32_t win, int kind, int x, int y, const char *uris);
} wb_gui_host;

#define WB_MOD_SHIFT 0x1
#define WB_MOD_CTRL  0x2
#define WB_MOD_ALT   0x4               /* Alt or AltGr */
#define WB_MOD_WIN   0x8

enum { WB_SURF_TOPLEVEL = 0, WB_SURF_POPUP, WB_SURF_TRANSIENT };

typedef struct {
    int      kind;             /* WB_SURF_* */
    void    *parent;           /* popup / transient: the parent driver surface */
    int      x, y;             /* popup: position relative to the parent surface */
    int      decorations;      /* toplevel: ask for server-side decorations */
    int      scale120;         /* the render scale of the first present (v5) */
    int      fixed;            /* toplevel without a sizing border: min = max size, so tiling
                                * compositors float it at its own size (v7) */
} wb_surf_opts;

/* layered windows: how present() turns pixels into an ARGB buffer */
typedef struct {
    int      per_pixel;        /* pixels are premultiplied ARGB */
    int      use_key;          /* pixels equal to key (RGB) become transparent */
    uint32_t key;
    int      const_alpha;      /* 0..255, multiplies everything; 255 = opaque */
} wb_present_fx;

typedef struct {
    int  version;
    int  (*init)(const wb_gui_host *host);          /* connect to the compositor; 0 = ok */
    void *(*create)(uint32_t win, const char *title, int width, int height, const wb_surf_opts *opts);
    void (*destroy)(void *surf);
    void (*set_title)(void *surf, const char *title);
    void (*show)(void *surf, int visible);
    /* copy the dirty rectangle of a full-size BGRX frame to the screen;
     * size changes come with a new width/height; fx NULL = opaque; scale120:
     * the scale the pixels are drawn at (120 = 1:1 with surface units, v5).
     * Input and configure sizes come back in these pixels. */
    void (*present)(void *surf, const uint32_t *pixels, int stride_px, int width, int height,
                    int dx, int dy, int dw, int dh, const wb_present_fx *fx, int scale120);
    void (*screen_info)(wb_screen_info *out);
    /* popups: new position relative to the parent surface */
    void (*move_popup)(void *surf, int x, int y, int width, int height);
    void (*set_cursor)(const wb_cursor *c);         /* NULL or kind 0: hide */
    /* interactive move (edges 0) or resize (xdg_toplevel resize edges) from the last button press */
    void (*begin_move)(void *surf, int edges);
    void (*set_state)(void *surf, int state);       /* WB_STATE_* */
    void (*set_decorations)(void *surf, int on);
    /* clipboard text (UTF-8); get returns a malloc'ed string or NULL */
    void (*set_selection)(const char *utf8, size_t len);
    char *(*get_selection)(size_t *len);

    /* text (works without a display) */
    int  (*font_metrics)(const wb_font_req *req, wb_font_metrics *out);
    /* advance widths of each character; returns the total width */
    int  (*text_extent)(const wb_font_req *req, const uint32_t *text, int n, int *advances);
    /* render into an 8-bit coverage bitmap (w x h, pitch = w); origin at the
     * top of the cell; returns 0 = ok */
    int  (*text_render)(const wb_font_req *req, const uint32_t *text, int n, uint8_t *bitmap, int w, int h);

    /* the host applied the last configure: the next present acknowledges it (v3) */
    void (*configured)(void *surf);

    /* installed font families (v4): records of a flags byte (bit 0 monospace),
     * the UTF-8 family and a NUL; returns the bytes needed, < 0 on failure */
    int  (*font_list)(char *buf, int len);

    /* NtWbUnixCall libraries the driver serves (v6): WB_UNIX_GL and WB_UNIX_EGL,
     * see wb/glinfo.h and egl.c; returns 0 = ok */
    int  (*unix_call)(uint32_t lib, uint32_t func, void *params);

    /* lock the pointer where it is and report WB_PTR_RELATIVE motion instead (v7):
     * Wayland cannot warp the pointer, so this is how SetCursorPos-driven drags
     * (camera look, endless sliders) work; the compositor may end it on its own */
    void (*lock_pointer)(int on);
} wb_gui_driver;

/* exported by winbridge-gui.so */
typedef const wb_gui_driver *(*wb_gui_entry_fn)(void);
#define WB_GUI_ENTRY "wb_gui_driver_get"

#endif
