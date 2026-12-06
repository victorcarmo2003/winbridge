/* guiinfo.h - structures shared by the host window manager (src/wbcore/window.c),
 * its GUI driver (src/gui) and the PE user32/gdi32. Plain C, stdint only.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef WB_GUIINFO_H
#define WB_GUIINFO_H

#include <stdint.h>

typedef struct { int32_t left, top, right, bottom; } wb_rect;
typedef struct { int32_t x, y; } wb_point;

/* MSG, x64 layout */
typedef struct {
    uint64_t hwnd;
    uint32_t message;
    uint32_t pad;
    uint64_t wparam;
    uint64_t lparam;
    uint32_t time;
    wb_point pt;
    uint32_t private_;
} wb_msg;
_Static_assert(sizeof(wb_msg) == 48, "MSG");

/* The pixels of a top-level window (client area), owned by the host.
 * The pointer stays valid for the window's lifetime; bits/width/height
 * change on resize (the previous bits stay mapped one more resize, so a DC
 * caught in the middle of a draw does not fault). gdi32 adds what it
 * draws to `dirty`; the host presents dirty pixels on flush and before
 * each GetMessage/PeekMessage of the owning thread. */
typedef struct {
    uint32_t *bits;            /* BGRX, top-down */
    int32_t   width, height;
    int32_t   stride;          /* in pixels */
    wb_rect   dirty;           /* surface coordinates; empty = left >= right */
    uint32_t  generation;      /* bumped on resize */
    uint32_t  alpha;           /* 1: pixels carry premultiplied alpha (layered windows, ULW_ALPHA) */
    const volatile uint32_t *layout;  /* bumped when any window moves, resizes, shows or hides: window DCs re-read their origin and clip */
} wb_surface;

/* NtUserGetSurface: where a window draws */
#define WB_MAX_CLIP 64
typedef struct {
    wb_surface *surface;       /* NULL: window has no pixels (not shown yet, or no GUI) */
    int32_t     org_x, org_y;  /* client origin in surface coordinates */
    wb_rect     clip;          /* bounding box of the visible region, surface coordinates */
    uint32_t    nclip;         /* visible region (y-x banded, see rgnops.h); 0 = empty */
    wb_rect     clips[WB_MAX_CLIP];
} wb_surface_info;

/* gdi32 text requests (host -> winbridge-gui.so) */
typedef struct {
    int  height;               /* LOGFONT lfHeight: < 0 em height, > 0 cell height, 0 default */
    int  weight;               /* 400 normal, 700 bold */
    int  italic;
    int  fixed;                /* prefer a monospace face */
    char face[64];             /* UTF-8 family name, "" = default */
} wb_font_req;

typedef struct {
    int  ascent, descent, height, internal_leading;
    int  ave_char_width, max_char_width;
    int  weight, italic, pitch_fixed;
    char face[64];
} wb_font_metrics;

/* NtUserGetMessage flags / kinds */
#define WB_GM_REMOVE   0x0001   /* PM_REMOVE */
#define WB_GM_WAIT     0x0100   /* block until a message (GetMessage) */
#define WB_MSG_POSTED  0
#define WB_MSG_SENT    1        /* call the window procedure, then NtUserReplyMessage */

/* NtUserSendMessage flags / kinds */
#define WB_SM_NOTIFY   0x1      /* SendNotifyMessage: do not wait */
#define WB_SM_CONTINUE 0x2      /* keep waiting for the reply of the pending send */
#define WB_SEND_DONE   0        /* *Result holds the reply */
#define WB_SEND_INCOMING 1      /* *Incoming is a message sent to us meanwhile: dispatch, reply, continue */
#define WB_SEND_LOCAL  2        /* the window belongs to this thread: call it directly */

/* NtUserGetWindowRect */
#define WB_RECT_WINDOW 0        /* screen coordinates */
#define WB_RECT_CLIENT 1        /* client coordinates (left = top = 0) */

/* NtUserGetThreadState / NtUserSetThreadState */
#define WB_TS_FOCUS      1
#define WB_TS_ACTIVE     2
#define WB_TS_FOREGROUND 3
#define WB_TS_CAPTURE    4
#define WB_TS_CURSORPOS  5      /* get: wb_point; set: Window = x | (uint64_t)y << 32 (SetCursorPos) */
#define WB_TS_QUEUE_EVENT 6     /* get: HANDLE of the thread's queue event (MsgWaitForMultipleObjects) */
#define WB_TS_QUEUE_STATUS 7    /* get: uint32_t, HIWORD-less QS_* bits */
#define WB_TS_DESKTOP    8      /* get: HWND */
#define WB_TS_NEXT_TIMER 9      /* get: uint64_t ms until the next timer of this thread, ~0 = none */
#define WB_TS_RAWMOUSE   10     /* set: Window = 0 off, else target HWND (or 1 = the focus window) | flags << 32 */
#define WB_TS_CLIP       11     /* set: Window = 1 while ClipCursor confines the cursor, 0 when released */

/* WM_INPUT lParam (HRAWINPUT) of a mouse event: the data travels in the handle */
#define WB_RAW_MARK      (1ull << 63)
#define WB_RAW_PACK(dx, dy, flags, data) (WB_RAW_MARK | (uint64_t)(uint16_t)(int16_t)(dx) | \
        (uint64_t)(uint16_t)(int16_t)(dy) << 16 | (uint64_t)(uint16_t)(flags) << 32 | (uint64_t)((uint16_t)(int16_t)(data) & 0x7FFF) << 48)

/* NtUserWbGetRelative: GW_* (z-order: first = topmost); Window 0 = the desktop */
#define WB_REL_FIRST   0
#define WB_REL_LAST    1
#define WB_REL_NEXT    2
#define WB_REL_PREV    3
#define WB_REL_OWNER   4
#define WB_REL_CHILD   5

/* NtUserWbWindowFromPoint flags */
#define WB_WFP_TOPLEVEL  0x1    /* stop at the top-level window */
#define WB_WFP_CHILDREN  0x2    /* only direct children of Parent (ChildWindowFromPoint), Parent's client coordinates */
#define WB_WFP_SKIPINVISIBLE 0x4
#define WB_WFP_SKIPDISABLED  0x8

/* NtUserWbSetCursor */
typedef struct {
    int32_t   kind;            /* 0 hidden, 1 named theme cursor, 2 image */
    char      name[32];        /* kind 1: cursor theme name ("left_ptr", "xterm", ...) */
    int32_t   width, height, hot_x, hot_y;
    const uint32_t *pixels;    /* kind 2: premultiplied ARGB, width * height, top-down */
    uint64_t  id;              /* same id = same cursor (the host skips repeats) */
} wb_cursor;

/* NtUserWbClipboard ops */
#define WB_CB_OPEN     1        /* Window may be 0 */
#define WB_CB_CLOSE    2
#define WB_CB_EMPTY    3        /* the opener becomes the owner */
#define WB_CB_SET      4        /* Format, Data/Size */
#define WB_CB_GET      5        /* Format; Data NULL or Size too small: *Out = size, STATUS_BUFFER_TOO_SMALL */
#define WB_CB_HAS      6        /* *Out = 1 if Format is available */
#define WB_CB_FORMATS  7        /* Data: ULONG array of Size entries; *Out = count */
#define WB_CB_SEQ      8        /* *Out = sequence number */
#define WB_CB_OWNER    9        /* *Out = owner HWND */
#define WB_CB_OPENER   10       /* *Out = HWND that has it open */
#define WB_CB_DND      11       /* the files of the drag in progress as CF_HDROP (DROPFILES + paths); like WB_CB_GET */

/* drag and drop of files from other programs: the host posts this to the
 * top-level under the pointer; user32's DispatchMessage hands it to ole32,
 * which calls the IDropTarget RegisterDragDrop recorded */
#define WB_WM_DND      0x03F0   /* wParam: WB_DND_*; lParam: screen x | y << 16 */
#define WB_DND_ENTER   1
#define WB_DND_OVER    2
#define WB_DND_LEAVE   3
#define WB_DND_DROP    4

/* NtUserWbSetLayered flags */
#define WB_LAYERED_ON    0x100  /* WS_EX_LAYERED set */
#define WB_LAYERED_KEY   0x001  /* LWA_COLORKEY */
#define WB_LAYERED_ALPHA 0x002  /* LWA_ALPHA */
#define WB_LAYERED_PIXEL 0x200  /* per-pixel alpha (UpdateLayeredWindow ULW_ALPHA) */

/* NtUserWbSetWindowState */
#define WB_STATE_NORMAL    0
#define WB_STATE_MAXIMIZED 1
#define WB_STATE_MINIMIZED 2
#define WB_STATE_FULLSCREEN 3

/* NtUserWbGetScreenInfo */
typedef struct {
    int32_t  width, height;    /* pixels */
    int32_t  refresh_mhz;      /* 60000 = 60 Hz */
    int32_t  scale;            /* integer output scale */
    int32_t  phys_w_mm, phys_h_mm;
    char     name[64];         /* output model */
    int32_t  scale120;         /* fractional scale in 120ths (0: use scale) */
} wb_screen_info;

/* NtUserWbDpi operations (src/wbcore/win_dpi.c) */
#define WB_DPI_GET_PROCESS 0   /* Out: wb_dpi_info */
#define WB_DPI_SET_PROCESS 1   /* Arg: awareness | WB_DPIF_* << 8; STATUS_ACCESS_DENIED once set */
#define WB_DPI_WINDOW      2   /* Arg: HWND; Out: ULONG dpi */
#define WB_DPI_MONITOR     3   /* Arg: monitor; Out: ULONG effective dpi */
#define WB_DPI_METRIC      4   /* Arg: index | dpi << 16 (0: system dpi); Out: LONG */
#define WB_DPI_TEST_SCALE  5   /* Arg: scale in 120ths; no display only (tests) */

#define WB_DPIF_SET        0x1 /* set explicitly (manifest or API) */
#define WB_DPIF_V2         0x2 /* per monitor v2 */
#define WB_DPIF_GDISCALED  0x4 /* unaware, GDI scaled */

typedef struct {
    int32_t  awareness;        /* DPI_AWARENESS: 0 unaware, 1 system, 2 per monitor */
    uint32_t flags;            /* WB_DPIF_* */
    uint32_t system_dpi;       /* what an unaware process sees: 96 */
} wb_dpi_info;

/* window handles: the desktop and the first window */
#define WB_HWND_DESKTOP  0x10010u

#endif
