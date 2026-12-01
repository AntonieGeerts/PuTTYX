/*
 * tabs.h - PuTTYX tab groups for the Windows GUI.
 *
 * Model
 * -----
 * Every PuTTY session still runs in its own process with its own
 * terminal window (that is how PuTTY works, and an SSH connection
 * cannot be moved between processes). A *tab frame* is a top-level
 * window owned by a separate, tiny host process started as
 *
 *     putty.exe -tabhost <hwnd-hex> [<hwnd-hex>]
 *
 * Grouping sessions as tabs means re-parenting the terminal windows
 * of several PuTTY processes into one frame (SetParent across
 * processes). Each terminal docks/undocks *itself* (it changes its
 * own window styles and calls SetParent on its own HWND); the frame
 * only lays out, shows/hides and focuses its child terminals.
 *
 * All coordination goes through one registered window message,
 * pxt_message(). wParam carries a command (low 16 bits) and flags
 * (high 16 bits); lParam carries the argument. Every process
 * registers the same message string, so the number is identical
 * across processes.
 *
 * Lifetimes
 * ---------
 *  - A frame exits when it has no tabs left.
 *  - When a frame is down to one tab (and is not in the middle of
 *    closing everything or migrating its tabs to another frame) it
 *    "dissolves": it tells the last terminal to undock at the
 *    frame's position, so a single session always looks like an
 *    ordinary PuTTY window.
 */

#ifndef PUTTY_WINDOWS_TABS_H
#define PUTTY_WINDOWS_TABS_H

#include <windows.h>
#include <stdbool.h>

#define PXT_PROTOCOL_MESSAGE L"PuTTYX.Tabs.Protocol.v1"
#define PXT_FRAME_CLASS_PREFIX L"PuTTYX.TabFrame."  /* + appname */
#define PXT_OVERLAY_CLASS    L"PuTTYX.DropOverlay"
#define PXT_DOCK_ENV         L"PUTTYX_DOCK_INTO"   /* hex HWND of a frame */
#define PXT_TABHOST_ARG      "-tabhost"

/* Values returned from PXT_PING, identifying what answered. */
#define PXT_MAGIC_TERMINAL  0x50585454      /* "PXTT" */
#define PXT_MAGIC_TERM_BUSY 0x50585442      /* "PXTB": a terminal that would
                                             * refuse PXT_DOCK right now
                                             * (dialog open, being moved) */
#define PXT_MAGIC_FRAME     0x50585446      /* "PXTF" */

/* wParam packing */
#define PXT_WPARAM(cmd, flags) \
    ((WPARAM)((((DWORD)(flags) & 0xFFFF) << 16) | ((DWORD)(cmd) & 0xFFFF)))
#define PXT_CMD_OF(wp)   ((UINT)((DWORD)(wp) & 0xFFFF))
#define PXT_FLAGS_OF(wp) ((UINT)(((DWORD)(wp) >> 16) & 0xFFFF))

/* lParam packing for a screen point (multi-monitor safe: signed 16-bit) */
#define PXT_PACK_POINT(x, y) \
    ((LPARAM)(DWORD)MAKELONG((WORD)(SHORT)(x), (WORD)(SHORT)(y)))
#define PXT_POINT_X(lp) ((int)(SHORT)LOWORD((DWORD)(lp)))
#define PXT_POINT_Y(lp) ((int)(SHORT)HIWORD((DWORD)(lp)))

enum {
    /* ---- to any PuTTYX window (terminal or frame) ---- */
    PXT_PING = 1,           /* returns PXT_MAGIC_TERMINAL (or _TERM_BUSY) /
                             * PXT_MAGIC_FRAME; 0 from a frame that is
                             * closing and won't accept tabs */

    /* ---- frame (or tab host) -> terminal ---- */
    PXT_DOCK = 0x10,        /* lParam = frame HWND. Re-parent yourself
                             * into that frame, then post PXT_ATTACHED to
                             * it. If already docked elsewhere, move.
                             * Ignored if the terminal is busy (modal
                             * dialog open) or lParam is not a frame. */
    PXT_UNDOCK,             /* lParam = packed screen point; flags =
                             * PXT_UNDOCK_*. Become a top-level window
                             * again, then post PXT_DETACHED to the frame.
                             * Without PXT_UNDOCK_DRAG the point is the
                             * new window's top-left corner; with it, the
                             * point is the cursor position and the
                             * terminal positions its caption under it and
                             * starts an interactive move (left button is
                             * still held down). */
    PXT_CLOSE_NOCONFIRM,    /* End the session and exit without asking. */
    PXT_SHOW_MENU,          /* lParam = packed screen point: pop up the
                             * terminal's PuTTY context menu there. */
    PXT_SIZEMOVE,           /* lParam = 1: frame entered an interactive
                             * move/resize; 0: it ended. Lets terminals
                             * defer backend resizes like PuTTY does for
                             * its own window. */
    PXT_DPI_CHANGED,        /* frame's DPI changed; re-evaluate fonts. */
    PXT_TAB_VISIBLE,        /* lParam = 1: you are now the active tab;
                             * 0: you were hidden. */
    PXT_RUN_COMMAND,        /* lParam = PXT_RC_*: run a menu command as if
                             * chosen from the terminal's own menu. */

    /* ---- terminal -> frame ---- */
    PXT_ATTACHED = 0x30,    /* lParam = terminal HWND, now a child of the
                             * frame. Frame adds a tab (at the pending
                             * insertion index if one was recorded for
                             * this HWND, else at the end), lays it out,
                             * activates it and shows itself. */
    PXT_DETACHED,           /* lParam = terminal HWND: it has left (undocked,
                             * moved to another frame, or is exiting), or
                             * it declined a PXT_DOCK from this frame.
                             * Frame removes the tab / pending entry.
                             * Idempotent. */
    PXT_TITLE_CHANGED,      /* lParam = terminal HWND: re-read its title
                             * (via SendMessageTimeout WM_GETTEXT). */
    PXT_ACTIVITY,           /* lParam = terminal HWND: output arrived while
                             * the tab was hidden. */
    PXT_BELL,               /* lParam = terminal HWND: terminal bell.
                             * Always marks the tab; the frame also
                             * flashes the taskbar if PXT_FLAG_FLASH. */
    PXT_NEXT_TAB,           /* lParam = terminal HWND (Ctrl+Tab) */
    PXT_PREV_TAB,           /* lParam = terminal HWND (Ctrl+Shift+Tab) */
    PXT_TOGGLE_FULLSCREEN,  /* lParam = terminal HWND (Alt+Enter etc.) */
    PXT_CLOSE_OTHER_TABS,   /* lParam = terminal HWND to keep; flags may
                             * include PXT_FLAG_CONFIRM. */
    PXT_GET_STRIP_HEIGHT,   /* returns the tab strip height in pixels. */

    /* ---- drag source (terminal) -> drop target frame ---- */
    PXT_DROP = 0x50,        /* lParam = terminal HWND dropped onto the
                             * frame's caption/tab strip at the current
                             * cursor position. Frame records the
                             * insertion index for it and posts PXT_DOCK
                             * back to it. */
};

/* flags for PXT_UNDOCK */
enum {
    PXT_UNDOCK_DRAG     = 0x0001,   /* start an interactive move */
    PXT_UNDOCK_ACTIVATE = 0x0002,   /* bring to foreground */
    PXT_UNDOCK_MAXIMIZE = 0x0004,   /* maximise after undocking */
};

/* general flags */
enum {
    PXT_FLAG_CONFIRM = 0x0001,      /* ask the user before doing it */
    PXT_FLAG_FLASH   = 0x0002,      /* PXT_BELL: also flash the taskbar */
};

/* commands for PXT_RUN_COMMAND */
enum {
    PXT_RC_CLOSE_OTHER_WINDOWS = 1, /* "Close All Other PuTTY Windows" */
    PXT_RC_DUPLICATE_SESSION,
    PXT_RC_NEW_SESSION,
    PXT_RC_CHANGE_SETTINGS,
};

/* ------------------------------------------------------------------
 * Shared helpers (windows/tabs.c)
 */

/* The registered protocol message number (registered on first use). */
UINT pxt_message(void);

/* Post a protocol message. Returns false if the post failed. */
bool pxt_post(HWND to, UINT cmd, UINT flags, LPARAM arg);

/* Send a protocol message with a timeout (SMTO_ABORTIFHUNG). On
 * failure/timeout returns 0 and sets *ok=false (ok may be NULL). */
LRESULT pxt_send(HWND to, UINT cmd, UINT flags, LPARAM arg,
                 UINT timeout_ms, bool *ok);

/* Window class name of this program's terminal windows (derived from
 * appname, e.g. L"PuTTY"). Valid for the life of the process. */
const wchar_t *pxt_terminal_class(void);

/* Window class of this program's tab frames: PXT_FRAME_CLASS_PREFIX
 * plus appname (e.g. L"PuTTYX.TabFrame.PuTTY"), so that PuTTY, PuTTYtel
 * and pterm each only ever group their own windows. */
const wchar_t *pxt_frame_class(void);

/* Class-name test only (cheap, no cross-process call). */
bool pxt_has_class(HWND hwnd, const wchar_t *classname);

/* Class check + PXT_PING round trip (short timeout). */
bool pxt_is_frame(HWND hwnd);
bool pxt_is_terminal(HWND hwnd);

/* Let the process owning hwnd take the foreground (wraps
 * AllowSetForegroundWindow with that window's process id). */
void pxt_allow_foreground(HWND hwnd);

/* Start a new tab host process grouping 'first' and 'second' (either
 * may be NULL but not both). The new frame takes first's position. */
bool pxt_spawn_tabhost(HWND first, HWND second);

/* Start a new PuTTY process (config dialog etc. as usual) that will
 * dock itself into 'frame' once its session window exists. */
bool pxt_spawn_session_into(HWND frame);

/* Environment-variable channel used to tell a child PuTTY process
 * which frame to dock into. Set before CreateProcess, clear after.
 * pxt_take_dock_env reads, validates (pxt_is_frame) and clears it. */
void pxt_set_dock_env(HWND frame);
void pxt_clear_dock_env(void);
HWND pxt_take_dock_env(void);

/* DPI of a window (GetDpiForWindow if available, else system DPI). */
UINT pxt_window_dpi(HWND hwnd);

/* ------------------------------------------------------------------
 * Drag-to-merge tracking, used by any window that the user drags
 * (an undocked terminal, or a whole frame).
 *
 * Call pxtdrag_begin() on WM_ENTERSIZEMOVE, pxtdrag_update() on every
 * WM_MOVING, and pxtdrag_end() on WM_EXITSIZEMOVE. While the cursor is
 * over a valid drop zone (the caption bar of another top-level PuTTYX
 * terminal, or the caption bar + tab strip of a frame) a translucent
 * highlight is shown over that zone. pxtdrag_end() returns the drop
 * target (or NULL if none, or if the move was cancelled: Escape puts
 * the window back where it started, and a move loop that ended without
 * the button being released was interrupted) and removes all visual
 * feedback. Busy (disabled) windows are never offered as targets.
 */
typedef struct PxtDrag {
    HWND self;              /* the window being dragged */
    RECT start_rect;        /* where it was when the move began */
    bool active;
    bool moved;             /* saw at least one WM_MOVING */
    bool translucent;       /* make 'self' translucent over a target */
    bool self_was_layered;
    bool self_is_faded;
    HWND target;            /* current drop target, or NULL */
    bool target_is_frame;
    RECT zone;              /* screen rect of current drop zone */
    HWND overlay;           /* highlight window */
    /* small cache so we don't ping the same window repeatedly */
    HWND cache_hwnd;
    int cache_kind;         /* 0 = not PuTTYX, 1 = terminal, 2 = frame */
    int cache_strip;        /* strip height for frames */
} PxtDrag;

void pxtdrag_begin(PxtDrag *d, HWND self, bool translucent);
void pxtdrag_update(PxtDrag *d);
HWND pxtdrag_end(PxtDrag *d, bool *target_is_frame);

/* ------------------------------------------------------------------
 * "Close All Other PuTTY Windows": find every other terminal window
 * of this program (top-level ones, and ones docked in any frame),
 * optionally confirm with the user (MessageBox owned by 'owner'),
 * then ask them all to close without further prompting. Windows of
 * the same class that don't speak the protocol (e.g. stock PuTTY)
 * get an ordinary WM_CLOSE. Returns the number of windows asked to
 * close.
 */
int pxt_close_other_terminals(HWND self, HWND owner, bool confirm);

/* ------------------------------------------------------------------
 * Tab host process (windows/tabhost.c)
 */
bool tabhost_is_cmdline(const char *cmdline);
int tabhost_main(HINSTANCE inst, const char *cmdline);

#endif /* PUTTY_WINDOWS_TABS_H */
