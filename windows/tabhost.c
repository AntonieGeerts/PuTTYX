/*
 * tabhost.c - PuTTYX tab frame host process.
 *
 * Started as "putty.exe -tabhost <hwnd> [<hwnd>]" (see tabs.h). The
 * frame owns no sessions: the terminal windows of other PuTTY
 * processes re-parent themselves into it, and the frame only lays
 * them out, shows/hides and focuses them, draws the tab strip, and
 * sends protocol messages.
 *
 * Because every child belongs to another process, anything that
 * touches a child must tolerate that process dying or hanging at any
 * moment: we post rather than send, position children with
 * SWP_ASYNCWINDOWPOS / ShowWindowAsync, read titles with a timeout,
 * and never DestroyWindow() the frame while a child is attached
 * (that would destroy the other process's window and its session).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "putty.h"
#include "putty-rc.h"
#include "tabs.h"

#include <commctrl.h>

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#ifndef TTTOOLINFOW_V2_SIZE
#define TTTOOLINFOW_V2_SIZE sizeof(TTTOOLINFOW)
#endif

/* Geometry in 96-DPI pixels; scaled with S(). */
#define STRIP_H          30     /* tab strip height */
#define TAB_TOP          4      /* gap above the tabs */
#define STRIP_MARGIN     6      /* strip left/right margin */
#define TAB_MAX_W        220
#define TAB_MIN_W        60     /* inactive tabs below this get no x */
#define TAB_TINY_W       36     /* never narrower than this (then clip) */
#define TAB_ALL_CLOSE_W  90     /* every tab shows its x at this width */
#define TAB_RADIUS       6
#define TAB_PAD          10
#define CLOSE_SZ         16
#define CLOSE_PAD        8
#define PLUS_SZ          26
#define PLUS_GAP         4
#define DOT_SZ           8
#define DETACH_SLOP      24
#define DETACH_OFFSET    32
#define MIN_TRACK_W      320
#define MIN_TRACK_H      200

/* Timers */
enum {
    TIMER_POLL = 1,     /* liveness polling */
    TIMER_STARTUP,      /* nobody attached in time: give up */
    TIMER_CLOSE_ALL,    /* "close all" safety net */
    TIMER_MIGRATE,      /* "migrate to another frame" safety net */
    TIMER_EXIT,         /* waiting for stray children before exiting */
    TIMER_DISSOLVE,     /* dissolve deferred until the mouse button is up */
};
#define POLL_MS            500
#define STARTUP_MS         5000
#define CLOSE_ALL_MS       10000
#define MIGRATE_MS         5000
#define EXIT_RETRY_MS      100
#define STRAY_UNDOCK_MS    1000
#define DISSOLVE_RETRY_MS  3000
#define PENDING_EXPIRE_MS  30000
#define GETTEXT_TIMEOUT_MS 200
#define DISSOLVE_CHECK_MS  100

/* System menu items: < 0xF000 with the low four bits clear. */
#define IDM_NEW_TAB         0x0100
#define IDM_DUPLICATE       0x0110
#define IDM_SESSION_MENU    0x0120
#define IDM_NEXT_TAB        0x0130
#define IDM_PREV_TAB        0x0140
#define IDM_DETACH_TAB      0x0150
#define IDM_CLOSE_OTHERS    0x0160
#define IDM_CLOSE_OTHER_WIN 0x0170

/* Posted to ourselves from WM_PARENTNOTIFY(WM_DESTROY): lParam = child. */
#define WM_APP_CHILD_GONE   (WM_APP + 1)

typedef struct Tab {
    HWND hwnd;
    wchar_t *title;
    bool activity;
    bool bell;
    bool pos_valid;     /* 'pos' holds the last position we requested */
    RECT pos;
} Tab;

typedef struct Pending {
    HWND hwnd;
    int index;
    DWORD tick;
} Pending;

typedef enum { HIT_NONE, HIT_TAB, HIT_CLOSE, HIT_PLUS, HIT_STRIP } HitKind;

typedef struct Hit {
    HitKind kind;
    int tab;
} Hit;

typedef struct StripGeom {
    int width;          /* client width */
    int height;         /* strip height */
    int tab_top;
    int x0;             /* left edge of tab 0 */
    int tab_w;
    int tabs_right;     /* tabs are clipped at this x */
    RECT plus;
} StripGeom;

typedef struct Palette {
    COLORREF strip, active, hover, text, text_dim, accent, sep, bell;
} Palette;

/* The one and only frame of this process. */
static struct Frame {
    HINSTANCE inst;
    HWND hwnd;
    HWND tooltip;
    UINT pxt_msg;
    wchar_t *appname_w;

    Tab *tabs;
    int ntabs;
    size_t tabsize;
    int active;

    Pending *pending;
    int npending;
    size_t pendingsize;

    /* mouse */
    Hit hover;
    bool mouse_inside;      /* TME_LEAVE tracking armed */
    int press_tab;          /* tab under a left-button press, or -1 */
    bool press_close;       /* ...and the press was on its close button */
    bool press_plus;
    POINT press_pt;         /* client coordinates of the press */
    bool tab_dragging;
    wchar_t tipbuf[512];

    /* state */
    bool shown, start_maximized, destroyed;
    bool closing_all, migrating;
    bool dissolving;
    bool dissolve_deferred; /* waiting for a tab drag-out to finish */
    bool startup_done;      /* initial terminals have docked or timed out */
    DWORD dissolve_tick;
    bool exit_pending;
    DWORD exit_tick;
    bool check_enable;
    int modal;              /* nesting depth of our own message boxes */

    bool fullscreen;
    LONG_PTR saved_style;
    WINDOWPLACEMENT saved_placement;

    bool in_sizemove;
    PxtDrag drag;

    UINT dpi;
    HFONT font;
} fr;

static void tab_detached(HWND child);
static void frame_exit(void);

/* ------------------------------------------------------------------
 * Small helpers
 */

static int S(int x)
{
    return MulDiv(x, (int)fr.dpi, 96);
}

static wchar_t *wdup(const wchar_t *s)
{
    size_t n = wcslen(s);
    wchar_t *d = snewn(n + 1, wchar_t);
    memcpy(d, s, (n + 1) * sizeof(wchar_t));
    return d;
}

static COLORREF mix(COLORREF a, COLORREF b, int pct_b)
{
    int pa = 100 - pct_b;
    return RGB((GetRValue(a) * pa + GetRValue(b) * pct_b) / 100,
               (GetGValue(a) * pa + GetGValue(b) * pct_b) / 100,
               (GetBValue(a) * pa + GetBValue(b) * pct_b) / 100);
}

static bool elapsed(DWORD since, DWORD ms)
{
    return (DWORD)(GetTickCount() - since) >= ms;
}

static int find_tab(HWND h)
{
    int i;
    if (!h)
        return -1;
    for (i = 0; i < fr.ntabs; i++)
        if (fr.tabs[i].hwnd == h)
            return i;
    return -1;
}

static int frame_message_box(const char *text, const char *title, UINT flags)
{
    wchar_t *wtext = dup_mb_to_wc(DEFAULT_CODEPAGE, text);
    wchar_t *wtitle = dup_mb_to_wc(DEFAULT_CODEPAGE, title);
    int ret;

    fr.modal++;
    ret = MessageBoxW(fr.hwnd, wtext, wtitle, flags);
    fr.modal--;
    sfree(wtext);
    sfree(wtitle);
    return ret;
}

/* rcNormalPosition is in workspace coordinates (unless the window is
 * a tool window); convert to screen coordinates. */
static void normal_rect_to_screen(HWND h, const WINDOWPLACEMENT *wp, RECT *out)
{
    MONITORINFO mi;

    *out = wp->rcNormalPosition;
    if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)
        return;
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
        OffsetRect(out, mi.rcWork.left - mi.rcMonitor.left,
                   mi.rcWork.top - mi.rcMonitor.top);
}

/* Where a terminal leaving the frame should go: the frame's restored
 * top-left corner, and whether it should come out maximised. */
static POINT frame_origin(bool *maximized)
{
    POINT pt = { 0, 0 };
    RECT r;
    bool max = false;

    if (fr.fullscreen) {
        normal_rect_to_screen(fr.hwnd, &fr.saved_placement, &r);
        max = (fr.saved_placement.showCmd == SW_SHOWMAXIMIZED);
    } else if (IsZoomed(fr.hwnd) || IsIconic(fr.hwnd)) {
        WINDOWPLACEMENT wp;
        memset(&wp, 0, sizeof(wp));
        wp.length = sizeof(wp);
        GetWindowPlacement(fr.hwnd, &wp);
        normal_rect_to_screen(fr.hwnd, &wp, &r);
        max = IsZoomed(fr.hwnd) ||
            (wp.flags & WPF_RESTORETOMAXIMIZED) != 0;
    } else if (!GetWindowRect(fr.hwnd, &r)) {
        SetRectEmpty(&r);
    }
    pt.x = r.left;
    pt.y = r.top;
    if (maximized)
        *maximized = max;
    return pt;
}

/* ------------------------------------------------------------------
 * Pending insertion indices (for PXT_DOCKs we have asked for)
 */

static void pending_set(HWND h, int index)
{
    int i;
    for (i = 0; i < fr.npending; i++)
        if (fr.pending[i].hwnd == h)
            break;
    if (i == fr.npending) {
        sgrowarray(fr.pending, fr.pendingsize, (size_t)fr.npending);
        fr.npending++;
    }
    fr.pending[i].hwnd = h;
    fr.pending[i].index = index;
    fr.pending[i].tick = GetTickCount();
}

static void pending_remove(int i)
{
    memmove(&fr.pending[i], &fr.pending[i + 1],
            (size_t)(fr.npending - i - 1) * sizeof(Pending));
    fr.npending--;
}

static int pending_take(HWND h)
{
    int i, index;
    for (i = 0; i < fr.npending; i++) {
        if (fr.pending[i].hwnd == h) {
            index = fr.pending[i].index;
            pending_remove(i);
            return index;
        }
    }
    return -1;
}

static void pending_prune(void)
{
    int i;
    for (i = fr.npending - 1; i >= 0; i--)
        if (!IsWindow(fr.pending[i].hwnd) ||
            elapsed(fr.pending[i].tick, PENDING_EXPIRE_MS))
            pending_remove(i);
}

/* ------------------------------------------------------------------
 * Strip geometry and hit testing
 */

static void strip_geom(StripGeom *g)
{
    RECT rc;
    int avail, w, plus_x, max_plus_x;
    int plus_sz = S(PLUS_SZ), gap = S(PLUS_GAP), margin = S(STRIP_MARGIN);

    if (!GetClientRect(fr.hwnd, &rc))
        SetRectEmpty(&rc);
    g->width = rc.right - rc.left;
    g->height = S(STRIP_H);
    g->tab_top = S(TAB_TOP);
    g->x0 = margin;

    avail = g->width - 2 * margin - plus_sz - gap;
    w = fr.ntabs > 0 ? avail / fr.ntabs : S(TAB_MAX_W);
    if (w > S(TAB_MAX_W))
        w = S(TAB_MAX_W);
    if (w < S(TAB_TINY_W))
        w = S(TAB_TINY_W);
    g->tab_w = w;

    /* The + button follows the last tab, but stays inside the strip;
     * if the tabs don't fit, they are clipped before it. */
    plus_x = g->x0 + w * fr.ntabs + gap;
    max_plus_x = g->width - margin - plus_sz;
    if (plus_x > max_plus_x)
        plus_x = max_plus_x;
    if (plus_x < g->x0 + gap)
        plus_x = g->x0 + gap;
    g->tabs_right = plus_x - gap;
    g->plus.left = plus_x;
    g->plus.right = plus_x + plus_sz;
    g->plus.top = (g->tab_top + g->height - plus_sz) / 2;
    g->plus.bottom = g->plus.top + plus_sz;
}

static void tab_rect(const StripGeom *g, int i, RECT *r)
{
    r->left = g->x0 + i * g->tab_w;
    r->right = r->left + g->tab_w;
    r->top = g->tab_top;
    r->bottom = g->height;
}

static void close_rect(const StripGeom *g, int i, RECT *r)
{
    RECT t;
    int sz = S(CLOSE_SZ), cy;

    tab_rect(g, i, &t);
    cy = (t.top + t.bottom) / 2;
    r->right = t.right - S(CLOSE_PAD);
    r->left = r->right - sz;
    r->top = cy - sz / 2;
    r->bottom = r->top + sz;
}

static bool close_visible(const StripGeom *g, int i, bool hovered)
{
    if (i == fr.active)
        return true;
    if (g->tab_w < S(TAB_MIN_W))
        return false;
    return hovered || g->tab_w >= S(TAB_ALL_CLOSE_W);
}

static Hit hit_test(int x, int y)
{
    Hit h = { HIT_NONE, -1 };
    StripGeom g;
    POINT pt;

    strip_geom(&g);
    if (y < 0 || y >= g.height || x < 0 || x >= g.width)
        return h;
    pt.x = x;
    pt.y = y;
    if (PtInRect(&g.plus, pt)) {
        h.kind = HIT_PLUS;
        return h;
    }
    /* Tabs extend to the top edge of the strip (easy to hit when
     * maximised), even though they are drawn from tab_top. */
    if (x >= g.x0 && x < g.tabs_right) {
        int i = (x - g.x0) / g.tab_w;
        if (i < fr.ntabs) {
            RECT cr;
            h.tab = i;
            h.kind = HIT_TAB;
            close_rect(&g, i, &cr);
            if (close_visible(&g, i, true) && PtInRect(&cr, pt))
                h.kind = HIT_CLOSE;
            return h;
        }
    }
    h.kind = HIT_STRIP;
    return h;
}

/* Insertion index for a tab dropped at client x. */
static int insert_slot_at(int x)
{
    StripGeom g;
    int i;

    strip_geom(&g);
    for (i = 0; i < fr.ntabs; i++)
        if (x < g.x0 + i * g.tab_w + g.tab_w / 2)
            return i;
    return fr.ntabs;
}

static void invalidate_strip(void)
{
    RECT rc;
    if (fr.destroyed || !GetClientRect(fr.hwnd, &rc))
        return;
    rc.bottom = S(STRIP_H);
    InvalidateRect(fr.hwnd, &rc, FALSE);
}

static int hover_tab(void)
{
    if (fr.hover.kind == HIT_TAB || fr.hover.kind == HIT_CLOSE)
        return fr.hover.tab;
    return -1;
}

/* ------------------------------------------------------------------
 * Tooltip with the full title of the hovered tab
 */

static void tooltip_create(void)
{
    TTTOOLINFOW ti;

    fr.tooltip = CreateWindowExW(
        WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
        WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        fr.hwnd, NULL, fr.inst, NULL);
    if (!fr.tooltip)
        return;
    memset(&ti, 0, sizeof(ti));
    ti.cbSize = TTTOOLINFOW_V2_SIZE;
    ti.uFlags = TTF_SUBCLASS;
    ti.hwnd = fr.hwnd;
    ti.uId = 1;
    ti.lpszText = LPSTR_TEXTCALLBACKW;
    SetRectEmpty(&ti.rect);
    SendMessageW(fr.tooltip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    SendMessageW(fr.tooltip, TTM_SETMAXTIPWIDTH, 0, S(480));
}

/* Point the tool at the hovered tab (or nowhere). */
static void tooltip_update(void)
{
    TTTOOLINFOW ti;
    int t = hover_tab();

    if (!fr.tooltip)
        return;
    memset(&ti, 0, sizeof(ti));
    ti.cbSize = TTTOOLINFOW_V2_SIZE;
    ti.hwnd = fr.hwnd;
    ti.uId = 1;
    if (t >= 0 && t < fr.ntabs && !fr.tab_dragging) {
        StripGeom g;
        strip_geom(&g);
        tab_rect(&g, t, &ti.rect);
        ti.rect.top = 0;
    } else {
        SetRectEmpty(&ti.rect);
    }
    SendMessageW(fr.tooltip, TTM_POP, 0, 0);
    SendMessageW(fr.tooltip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
}

static void set_hover(Hit h, bool force_tip)
{
    int old_tab = hover_tab();

    if (h.kind != fr.hover.kind || h.tab != fr.hover.tab) {
        fr.hover = h;
        invalidate_strip();
    }
    if (force_tip || hover_tab() != old_tab)
        tooltip_update();
}

/* Recompute hover from the cursor position, e.g. after tabs moved. */
static void refresh_hover(void)
{
    Hit h = { HIT_NONE, -1 };
    POINT pt;

    if (fr.destroyed)
        return;
    if ((fr.mouse_inside || GetCapture() == fr.hwnd) && GetCursorPos(&pt)) {
        ScreenToClient(fr.hwnd, &pt);
        h = hit_test(pt.x, pt.y);
    }
    set_hover(h, true);
}

/* ------------------------------------------------------------------
 * Font
 */

typedef BOOL (WINAPI *SPIForDpiFn)(UINT, UINT, PVOID, UINT, UINT);

static void create_font(void)
{
    NONCLIENTMETRICSW ncm;
    LOGFONTW lf;
    bool got = false;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    SPIForDpiFn spi_for_dpi = NULL;
    HFONT f;

    if (user32)
        spi_for_dpi = (SPIForDpiFn)(void (*)(void))
            GetProcAddress(user32, "SystemParametersInfoForDpi");

    memset(&ncm, 0, sizeof(ncm));
    ncm.cbSize = sizeof(ncm);
    if (spi_for_dpi &&
        spi_for_dpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, fr.dpi)) {
        lf = ncm.lfMessageFont;
        got = true;
    }
    if (!got) {
        memset(&ncm, 0, sizeof(ncm));
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm),
                                  &ncm, 0)) {
            /* Metrics come at the system DPI; rescale to ours. */
            HDC sdc = GetDC(NULL);
            int sys_dpi = sdc ? GetDeviceCaps(sdc, LOGPIXELSY) : 96;
            if (sdc)
                ReleaseDC(NULL, sdc);
            if (sys_dpi <= 0)
                sys_dpi = 96;
            lf = ncm.lfMessageFont;
            lf.lfHeight = MulDiv(lf.lfHeight, (int)fr.dpi, sys_dpi);
            got = true;
        }
    }
    if (!got) {
        memset(&lf, 0, sizeof(lf));
        lf.lfHeight = -MulDiv(9, (int)fr.dpi, 72);
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        wcscpy(lf.lfFaceName, L"Segoe UI");
    }

    f = CreateFontIndirectW(&lf);
    if (f) {
        if (fr.font)
            DeleteObject(fr.font);
        fr.font = f;
    }
}

/* ------------------------------------------------------------------
 * Children: layout, visibility, focus
 */

/* A tab's window can already belong to another frame (migration, or
 * re-docking elsewhere) before its PXT_DETACHED reaches us; never move,
 * show or hide such a window. */
static bool tab_is_ours(HWND h)
{
    return IsWindow(h) && GetAncestor(h, GA_PARENT) == fr.hwnd;
}

static bool primary_button_down(void)
{
    int vk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static void child_area(RECT *r)
{
    if (!GetClientRect(fr.hwnd, r))
        SetRectEmpty(r);
    r->top = S(STRIP_H);
    if (r->bottom < r->top + 1)
        r->bottom = r->top + 1;
    if (r->right < 1)
        r->right = 1;
}

/* Position tab i's child over the child area. 'raise' also puts it at
 * the top of the sibling Z-order (used for the tab being activated). */
static void position_child(int i, bool raise)
{
    Tab *t = &fr.tabs[i];
    RECT a, cur;

    if (!tab_is_ours(t->hwnd))
        return;
    if (IsIconic(fr.hwnd)) {
        /* A minimised frame has an empty client area; don't shrink
         * the terminals to nothing. */
        if (raise)
            SetWindowPos(t->hwnd, HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                         SWP_ASYNCWINDOWPOS);
        return;
    }
    child_area(&a);
    /* Skip redundant moves -- but only if our last (asynchronous)
     * request was also for this rect; otherwise an older request
     * still in the child's queue could win. */
    if (!raise && t->pos_valid && EqualRect(&t->pos, &a) &&
        GetWindowRect(t->hwnd, &cur)) {
        MapWindowPoints(NULL, fr.hwnd, (POINT *)&cur, 2);
        if (EqualRect(&cur, &a))
            return;
    }
    t->pos = a;
    t->pos_valid = true;
    SetWindowPos(t->hwnd, raise ? HWND_TOP : NULL, a.left, a.top,
                 a.right - a.left, a.bottom - a.top,
                 SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS |
                 (raise ? 0 : SWP_NOZORDER));
}

/* All children, not just the active one, so that hidden tabs already
 * have the right terminal size when they are shown. */
static void layout_children(void)
{
    int i;
    if (fr.destroyed)
        return;
    for (i = 0; i < fr.ntabs; i++)
        if (IsWindow(fr.tabs[i].hwnd))
            position_child(i, false);
}

static void set_caption(void)
{
    const wchar_t *t = NULL;
    if (fr.active >= 0 && fr.active < fr.ntabs)
        t = fr.tabs[fr.active].title;
    SetWindowTextW(fr.hwnd, (t && *t) ? t : fr.appname_w);
}

/* Give keyboard focus to the active child if the frame is active.
 * Cross-process children share the frame's input queue, so SetFocus
 * works; but it is synchronous, so skip children that are hung. */
static bool focus_active_child(void)
{
    HWND h;

    if (fr.destroyed || fr.active < 0 || fr.active >= fr.ntabs)
        return false;
    h = fr.tabs[fr.active].hwnd;
    if (!IsWindow(h) || IsHungAppWindow(h))
        return false;
    if (GetForegroundWindow() != fr.hwnd && GetActiveWindow() != fr.hwnd)
        return false;
    SetFocus(h);
    return true;
}

static void activate_tab(int idx, bool focus)
{
    HWND h;
    int i, prev = fr.active;

    if (idx < 0 || idx >= fr.ntabs)
        return;
    h = fr.tabs[idx].hwnd;
    fr.active = idx;
    fr.tabs[idx].activity = false;
    fr.tabs[idx].bell = false;

    if (tab_is_ours(h) &&
        (prev != idx || !(GetWindowLongPtrW(h, GWL_STYLE) & WS_VISIBLE))) {
        /* Show the new one on top first, then hide the others, so
         * there is no gap showing the frame background. */
        position_child(idx, true);
        ShowWindowAsync(h, SW_SHOW);
        pxt_post(h, PXT_TAB_VISIBLE, 0, 1);
    }
    for (i = 0; i < fr.ntabs; i++) {
        HWND o = fr.tabs[i].hwnd;
        if (i == idx || !tab_is_ours(o))
            continue;
        if (i == prev || (GetWindowLongPtrW(o, GWL_STYLE) & WS_VISIBLE)) {
            ShowWindowAsync(o, SW_HIDE);
            pxt_post(o, PXT_TAB_VISIBLE, 0, 0);
        }
    }

    set_caption();
    invalidate_strip();
    tooltip_update();
    if (focus)
        focus_active_child();          /* last: may re-enter */
}

static void cycle_tabs(int dir)
{
    int cur;
    if (fr.ntabs < 2)
        return;
    cur = fr.active < 0 ? 0 : fr.active;
    activate_tab((cur + dir + fr.ntabs) % fr.ntabs, true);
}

/* Read a child's title. WM_GETTEXT with a timeout: GetWindowText can
 * come back empty for caption-less windows of other processes. */
static void fetch_title(HWND h)
{
    wchar_t buf[1024];
    DWORD_PTR res = 0;
    int i;

    buf[0] = L'\0';
    if (!SendMessageTimeoutW(h, WM_GETTEXT, lenof(buf), (LPARAM)buf,
                             SMTO_NORMAL | SMTO_ABORTIFHUNG,
                             GETTEXT_TIMEOUT_MS, &res))
        return;                        /* keep whatever we had */
    buf[lenof(buf) - 1] = L'\0';
    if (res < lenof(buf))
        buf[res] = L'\0';

    /* The send may have dispatched other messages; look again. */
    i = find_tab(h);
    if (i < 0)
        return;
    sfree(fr.tabs[i].title);
    fr.tabs[i].title = wdup(buf);
}

/* ------------------------------------------------------------------
 * Tab list maintenance
 */

static void end_press(void)
{
    bool was_dragging = fr.tab_dragging;

    fr.press_tab = -1;
    fr.press_close = false;
    fr.press_plus = false;
    fr.tab_dragging = false;
    if (was_dragging && fr.tooltip)
        SendMessageW(fr.tooltip, TTM_ACTIVATE, TRUE, 0);
}

static void insert_tab(int idx, HWND h)
{
    Tab *t;

    sgrowarray(fr.tabs, fr.tabsize, (size_t)fr.ntabs);
    memmove(&fr.tabs[idx + 1], &fr.tabs[idx],
            (size_t)(fr.ntabs - idx) * sizeof(Tab));
    t = &fr.tabs[idx];
    t->hwnd = h;
    t->title = NULL;
    t->activity = false;
    t->bell = false;
    t->pos_valid = false;
    fr.ntabs++;
    if (fr.active >= idx)
        fr.active++;
    if (fr.press_tab >= idx)
        fr.press_tab++;
}

static void remove_tab(int i)
{
    sfree(fr.tabs[i].title);
    memmove(&fr.tabs[i], &fr.tabs[i + 1],
            (size_t)(fr.ntabs - i - 1) * sizeof(Tab));
    fr.ntabs--;

    if (fr.active == i)
        fr.active = -1;
    else if (fr.active > i)
        fr.active--;

    if (fr.press_tab == i) {
        end_press();
        if (GetCapture() == fr.hwnd)
            ReleaseCapture();
    } else if (fr.press_tab > i) {
        fr.press_tab--;
    }
    fr.hover.kind = HIT_NONE;
    fr.hover.tab = -1;
}

static int remap_moved(int k, int from, int to)
{
    if (k == from)
        return to;
    if (from < to && k > from && k <= to)
        return k - 1;
    if (from > to && k >= to && k < from)
        return k + 1;
    return k;
}

static void move_tab(int from, int to)
{
    Tab t = fr.tabs[from];

    if (from < to)
        memmove(&fr.tabs[from], &fr.tabs[from + 1],
                (size_t)(to - from) * sizeof(Tab));
    else
        memmove(&fr.tabs[to + 1], &fr.tabs[to],
                (size_t)(from - to) * sizeof(Tab));
    fr.tabs[to] = t;
    if (fr.active >= 0)
        fr.active = remap_moved(fr.active, from, to);
    if (fr.press_tab >= 0)
        fr.press_tab = remap_moved(fr.press_tab, from, to);
}

/* Down to one tab: hand the last terminal back to the desktop at our
 * position. The frame goes away when its PXT_DETACHED arrives. */
static void dissolve(void)
{
    HWND child;
    POINT pt;
    bool max = false;
    UINT flags = PXT_UNDOCK_ACTIVATE;

    if (fr.ntabs != 1)
        return;
    /*
     * If a tab was just torn off and is still being dragged, wait for
     * the drop: popping the last tab out now would put it on top of
     * (and take the foreground from) the window being dragged, and the
     * user may yet drop that tab back onto us.
     */
    if (primary_button_down()) {
        if (!fr.dissolve_deferred) {
            fr.dissolve_deferred = true;
            SetTimer(fr.hwnd, TIMER_DISSOLVE, DISSOLVE_CHECK_MS, NULL);
        }
        return;
    }
    if (fr.dissolve_deferred) {
        /* The user just dropped something elsewhere: leave the focus
         * with it. */
        fr.dissolve_deferred = false;
        KillTimer(fr.hwnd, TIMER_DISSOLVE);
        flags = 0;
    }
    child = fr.tabs[0].hwnd;
    if (fr.active != 0)
        activate_tab(0, false);
    pt = frame_origin(&max);
    if (max)
        flags |= PXT_UNDOCK_MAXIMIZE;
    pxt_allow_foreground(child);
    pxt_post(child, PXT_UNDOCK, flags, PXT_PACK_POINT(pt.x, pt.y));
    fr.dissolving = true;
    fr.dissolve_tick = GetTickCount();
}

/* Exit, or dissolve, if the tab count calls for it. */
static bool check_tab_count(void)
{
    if (fr.ntabs == 0) {
        frame_exit();
        return true;
    }
    if (fr.ntabs == 1 && !fr.closing_all && !fr.migrating) {
        dissolve();
        return true;
    }
    return false;
}

static void tab_detached(HWND child)
{
    int i = find_tab(child);
    bool was_active;

    if (i < 0)
        return;
    was_active = (i == fr.active);
    remove_tab(i);
    fr.check_enable = true;     /* a dead child may have left us disabled */

    if (fr.migrating) {
        /* Our tabs are moving into another frame and may already be
         * its children: don't activate or lay out any of them. */
        if (fr.ntabs == 0)
            frame_exit();
        else
            invalidate_strip();
        return;
    }
    if (check_tab_count())
        return;
    if (was_active || fr.active < 0)
        activate_tab(i < fr.ntabs ? i : fr.ntabs - 1, true);
    layout_children();
    invalidate_strip();
    refresh_hover();
}

/* Destroy the frame (the process then exits) -- but only once no
 * window of another process is still our child, since destroying the
 * frame would take such windows (and their sessions) with it. */
static void frame_exit(void)
{
    HWND c;
    bool strays = false;
    bool undock;

    if (fr.destroyed)
        return;
    if (!fr.exit_pending) {
        fr.exit_pending = true;
        fr.exit_tick = GetTickCount();
    }
    /* A terminal may be just finishing its exit or its docking; only
     * after a grace period do we ask it to leave. */
    undock = elapsed(fr.exit_tick, STRAY_UNDOCK_MS);
    for (c = GetWindow(fr.hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        strays = true;
        if (undock) {
            POINT pt = frame_origin(NULL);
            pxt_allow_foreground(c);
            pxt_post(c, PXT_UNDOCK, PXT_UNDOCK_ACTIVATE,
                     PXT_PACK_POINT(pt.x, pt.y));
        }
    }
    if (undock)
        fr.exit_tick = GetTickCount();
    if (strays) {
        SetTimer(fr.hwnd, TIMER_EXIT, EXIT_RETRY_MS, NULL);
        return;
    }
    KillTimer(fr.hwnd, TIMER_EXIT);
    DestroyWindow(fr.hwnd);
}

static void on_attached(HWND child)
{
    int idx;

    if (!child || !IsWindow(child) || find_tab(child) >= 0)
        return;
    if (GetAncestor(child, GA_PARENT) != fr.hwnd)
        return;

    idx = pending_take(child);
    if (idx < 0 || idx > fr.ntabs)
        idx = fr.ntabs;
    insert_tab(idx, child);
    fetch_title(child);
    idx = find_tab(child);
    if (idx < 0)
        return;                         /* vanished during the fetch */

    fr.dissolving = false;
    if (fr.exit_pending) {
        fr.exit_pending = false;
        KillTimer(fr.hwnd, TIMER_EXIT);
    }

    if (!fr.shown && fr.start_maximized) {
        /* Lay out once at the final size rather than twice. */
        fr.shown = true;
        ShowWindow(fr.hwnd, SW_SHOWMAXIMIZED);
    }
    layout_children();
    activate_tab(idx, false);
    if (!fr.shown) {
        fr.shown = true;
        ShowWindow(fr.hwnd, SW_SHOWNORMAL);
    }
    /* Startup is over once every terminal we were started for has
     * docked (otherwise TIMER_STARTUP ends it). */
    if (!fr.startup_done && fr.npending == 0) {
        fr.startup_done = true;
        KillTimer(fr.hwnd, TIMER_STARTUP);
    }
    SetForegroundWindow(fr.hwnd);
    refresh_hover();
    focus_active_child();

    /* E.g. a stray or late arrival rescued a frame that was exiting:
     * a lone tab still turns back into an ordinary window. */
    if (fr.startup_done && fr.ntabs == 1 && fr.npending == 0 &&
        !fr.closing_all && !fr.migrating)
        check_tab_count();
}

/* ------------------------------------------------------------------
 * Liveness polling
 */

static BOOL CALLBACK owned_window_cb(HWND w, LPARAM lp)
{
    /* A real modal box is visible and enabled; the per-thread IME
     * windows Windows parks under us are hidden and disabled. */
    if (w != fr.tooltip && IsWindowVisible(w) && IsWindowEnabled(w) &&
        GetWindow(w, GW_OWNER) == fr.hwnd) {
        *(bool *)lp = true;
        return FALSE;
    }
    return TRUE;
}

/* Any top-level window (ours or a child process's dialog) owned by
 * the frame? Such a window is the legitimate reason for it to be
 * disabled. Dialogs are created before they disable their owner, so
 * this doesn't race with a dialog that is just opening. */
static bool frame_has_owned_windows(void)
{
    bool found = false;
    EnumWindows(owned_window_cb, (LPARAM)&found);
    return found;
}

static void poll_tabs(void)
{
    for (;;) {
        int i, gone = -1;
        for (i = 0; i < fr.ntabs; i++) {
            HWND h = fr.tabs[i].hwnd;
            if (!IsWindow(h) || GetAncestor(h, GA_PARENT) != fr.hwnd) {
                gone = i;
                break;
            }
        }
        if (gone < 0)
            break;
        tab_detached(fr.tabs[gone].hwnd);
        if (fr.destroyed)
            return;
    }

    pending_prune();

    if (fr.check_enable) {
        if (IsWindowEnabled(fr.hwnd)) {
            fr.check_enable = false;
        } else if (!frame_has_owned_windows()) {
            EnableWindow(fr.hwnd, TRUE);
            fr.check_enable = false;
        }
    }

    /* A dissolving terminal that was busy may have ignored us. */
    if (fr.dissolving && fr.ntabs == 1 &&
        elapsed(fr.dissolve_tick, DISSOLVE_RETRY_MS))
        dissolve();
}

/* ------------------------------------------------------------------
 * Commands
 */

static void toggle_fullscreen(void)
{
    HWND h = fr.hwnd;

    if (!fr.fullscreen) {
        MONITORINFO mi;
        if (IsIconic(h))
            return;
        memset(&fr.saved_placement, 0, sizeof(fr.saved_placement));
        fr.saved_placement.length = sizeof(fr.saved_placement);
        if (!GetWindowPlacement(h, &fr.saved_placement))
            return;
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST),
                             &mi))
            return;
        fr.saved_style = GetWindowLongPtrW(h, GWL_STYLE);
        fr.fullscreen = true;
        SetWindowLongPtrW(h, GWL_STYLE,
                          fr.saved_style & ~(LONG_PTR)(WS_CAPTION |
                                                       WS_THICKFRAME));
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        fr.fullscreen = false;
        SetWindowLongPtrW(h, GWL_STYLE, fr.saved_style);
        SetWindowPos(h, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        if (fr.saved_placement.showCmd == SW_SHOWMINIMIZED)
            fr.saved_placement.showCmd = SW_SHOWNORMAL;
        SetWindowPlacement(h, &fr.saved_placement);
    }
    layout_children();
    InvalidateRect(h, NULL, FALSE);
}

static void close_other_tabs(HWND keep, bool confirm)
{
    int i, others;
    HWND *victims;

    if (find_tab(keep) < 0)
        return;
    others = fr.ntabs - 1;
    if (others <= 0)
        return;
    /* Only the tabs the user was asked about: one that arrives while
     * the confirmation is up must not be closed unasked. */
    victims = snewn(others, HWND);
    others = 0;
    for (i = 0; i < fr.ntabs; i++)
        if (fr.tabs[i].hwnd != keep)
            victims[others++] = fr.tabs[i].hwnd;
    if (confirm) {
        char *text, *title;
        int ret;

        if (fr.modal) {
            sfree(victims);
            return;
        }
        text = dupprintf("Close %d other tab%s? Their sessions will be "
                         "ended.", others, others == 1 ? "" : "s");
        title = dupprintf("%s Close Other Tabs", appname);
        ret = frame_message_box(text, title,
                                MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON1);
        sfree(text);
        sfree(title);
        if (ret != IDOK || fr.destroyed || find_tab(keep) < 0) {
            sfree(victims);
            return;
        }
    }
    for (i = 0; i < others; i++)
        if (find_tab(victims[i]) >= 0)
            pxt_post(victims[i], PXT_CLOSE_NOCONFIRM, 0, 0);
    sfree(victims);
}

static void on_close(void)
{
    char *text, *title;
    int i, ret;

    if (fr.ntabs == 0) {
        frame_exit();
        return;
    }
    if (fr.ntabs == 1) {
        /* Let PuTTY ask its own "are you sure" if configured. */
        pxt_allow_foreground(fr.tabs[0].hwnd);
        PostMessageW(fr.tabs[0].hwnd, WM_CLOSE, 0, 0);
        return;
    }
    if (fr.closing_all || fr.modal)
        return;

    text = dupprintf("Close all %d sessions in this window?", fr.ntabs);
    title = dupprintf("%s Exit Confirmation", appname);
    ret = frame_message_box(text, title,
                            MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON1);
    sfree(text);
    sfree(title);
    if (ret != IDOK || fr.destroyed)
        return;
    if (fr.ntabs == 0) {
        frame_exit();
        return;
    }

    /* Don't destroy anything ourselves: the frame goes away when the
     * last child has detached. */
    fr.closing_all = true;
    SetTimer(fr.hwnd, TIMER_CLOSE_ALL, CLOSE_ALL_MS, NULL);
    for (i = 0; i < fr.ntabs; i++)
        pxt_post(fr.tabs[i].hwnd, PXT_CLOSE_NOCONFIRM, 0, 0);
}

static void migrate_to(HWND target)
{
    int i;

    fr.migrating = true;
    SetTimer(fr.hwnd, TIMER_MIGRATE, MIGRATE_MS, NULL);
    pxt_allow_foreground(target);
    for (i = 0; i < fr.ntabs; i++)
        pxt_post(fr.tabs[i].hwnd, PXT_DOCK, 0, (LPARAM)target);
}

static void detach_active_tab(void)
{
    HWND c;
    POINT pt;

    if (fr.ntabs < 2 || fr.active < 0)
        return;
    c = fr.tabs[fr.active].hwnd;
    pt = frame_origin(NULL);
    pxt_allow_foreground(c);
    pxt_post(c, PXT_UNDOCK, PXT_UNDOCK_ACTIVATE,
             PXT_PACK_POINT(pt.x + S(DETACH_OFFSET), pt.y + S(DETACH_OFFSET)));
}

static void show_session_menu(int tab, POINT screen_pt)
{
    HWND c;
    if (tab < 0 || tab >= fr.ntabs)
        return;
    c = fr.tabs[tab].hwnd;
    pxt_allow_foreground(c);
    pxt_post(c, PXT_SHOW_MENU, 0, PXT_PACK_POINT(screen_pt.x, screen_pt.y));
}

static void run_command_in_active(UINT rc)
{
    HWND c;
    if (fr.active < 0 || fr.active >= fr.ntabs)
        return;
    c = fr.tabs[fr.active].hwnd;
    pxt_allow_foreground(c);
    pxt_post(c, PXT_RUN_COMMAND, 0, (LPARAM)rc);
}

static void close_tab_window(int tab)
{
    HWND c;
    if (tab < 0 || tab >= fr.ntabs)
        return;
    c = fr.tabs[tab].hwnd;
    pxt_allow_foreground(c);
    PostMessageW(c, WM_CLOSE, 0, 0);
}

/* ------------------------------------------------------------------
 * Protocol messages
 */

static LRESULT on_drop(HWND term)
{
    POINT pt;

    if (!term || term == fr.hwnd || find_tab(term) >= 0)
        return 0;
    if (!pxt_is_terminal(term))
        return 0;
    if (fr.destroyed || fr.dissolving || fr.exit_pending ||
        fr.closing_all || fr.migrating)
        return 0;
    if (!GetCursorPos(&pt))
        pt.x = pt.y = 0;
    ScreenToClient(fr.hwnd, &pt);
    pending_set(term, insert_slot_at(pt.x));
    pxt_post(term, PXT_DOCK, 0, (LPARAM)fr.hwnd);
    return 1;
}

static LRESULT on_protocol(WPARAM wParam, LPARAM lParam)
{
    UINT cmd = PXT_CMD_OF(wParam), flags = PXT_FLAGS_OF(wParam);
    HWND arg = (HWND)lParam;
    int i;

    switch (cmd) {
      case PXT_PING:
        /* While dissolving, closing or exiting, don't look like a
         * frame: terminals then won't offer us as a drop target or
         * dock into us, so nothing can attach as we go away. */
        if (fr.dissolving || fr.exit_pending || fr.closing_all ||
            fr.migrating || fr.destroyed)
            return 0;
        return PXT_MAGIC_FRAME;

      case PXT_GET_STRIP_HEIGHT:
        return S(STRIP_H);

      case PXT_ATTACHED:
        on_attached(arg);
        return 0;

      case PXT_DETACHED:
        if (find_tab(arg) < 0) {
            /* A terminal we asked to dock declined (busy, or it couldn't
             * re-parent). Stop waiting for it; a lone tab dissolves. */
            if (pending_take(arg) >= 0 && fr.npending == 0) {
                if (!fr.startup_done) {
                    fr.startup_done = true;
                    KillTimer(fr.hwnd, TIMER_STARTUP);
                }
                if (fr.ntabs <= 1 && fr.shown)
                    check_tab_count();
            }
            return 0;
        }
        tab_detached(arg);
        return 0;

      case PXT_TITLE_CHANGED:
        if (find_tab(arg) < 0)
            return 0;
        fetch_title(arg);
        i = find_tab(arg);
        if (i >= 0 && i == fr.active)
            set_caption();
        invalidate_strip();
        return 0;

      case PXT_ACTIVITY:
        i = find_tab(arg);
        if (i >= 0 && i != fr.active && !fr.tabs[i].activity) {
            fr.tabs[i].activity = true;
            invalidate_strip();
        }
        return 0;

      case PXT_BELL: {
        bool fg = (GetForegroundWindow() == fr.hwnd);
        i = find_tab(arg);
        if (i < 0)
            return 0;
        if (i != fr.active || !fg) {
            fr.tabs[i].bell = true;
            invalidate_strip();
        }
        /* Taskbar flashing follows the session's "bell indication"
         * setting, which the terminal passes as PXT_FLAG_FLASH. */
        if (!fg && (flags & PXT_FLAG_FLASH)) {
            FLASHWINFO fi;
            memset(&fi, 0, sizeof(fi));
            fi.cbSize = sizeof(fi);
            fi.hwnd = fr.hwnd;
            fi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
            FlashWindowEx(&fi);
        }
        return 0;
      }

      case PXT_NEXT_TAB:
        cycle_tabs(+1);
        return 0;

      case PXT_PREV_TAB:
        cycle_tabs(-1);
        return 0;

      case PXT_TOGGLE_FULLSCREEN:
        toggle_fullscreen();
        return 0;

      case PXT_CLOSE_OTHER_TABS:
        close_other_tabs(arg, (flags & PXT_FLAG_CONFIRM) != 0);
        return 0;

      case PXT_DROP:
        return on_drop(arg);
    }
    return 0;
}

/* ------------------------------------------------------------------
 * Mouse on the strip
 */

static void on_lbutton_down(int x, int y, bool dbl)
{
    Hit h = hit_test(x, y);

    switch (h.kind) {
      case HIT_CLOSE:
        if (dbl)
            return;     /* a second WM_CLOSE could stack two prompts */
        fr.press_tab = h.tab;
        fr.press_close = true;
        SetCapture(fr.hwnd);
        invalidate_strip();
        break;
      case HIT_TAB: {
        HWND th = fr.tabs[h.tab].hwnd;
        activate_tab(h.tab, true);
        /* SetFocus may have dispatched messages that changed the tabs */
        h.tab = find_tab(th);
        if (fr.destroyed || h.tab < 0)
            return;
        fr.press_tab = h.tab;
        fr.press_close = false;
        fr.press_pt.x = x;
        fr.press_pt.y = y;
        fr.tab_dragging = false;
        SetCapture(fr.hwnd);
        break;
      }
      case HIT_PLUS:
        fr.press_plus = true;
        SetCapture(fr.hwnd);
        invalidate_strip();
        break;
      case HIT_STRIP:
        if (dbl)
            pxt_spawn_session_into(fr.hwnd);
        break;
      default:
        break;
    }
}

static void on_lbutton_up(int x, int y)
{
    Hit h = hit_test(x, y);
    int ptab = fr.press_tab;
    bool pclose = fr.press_close, pplus = fr.press_plus;

    if (GetCapture() == fr.hwnd)
        ReleaseCapture();               /* WM_CAPTURECHANGED ends the press */
    end_press();

    if (pclose && h.kind == HIT_CLOSE && h.tab == ptab)
        close_tab_window(ptab);
    else if (pplus && h.kind == HIT_PLUS)
        pxt_spawn_session_into(fr.hwnd);
    invalidate_strip();
    refresh_hover();
}

/* Mouse moved with the left button down on a tab. */
static void on_tab_drag(void)
{
    POINT sp, cp, strip_bottom;
    RECT wr;
    StripGeom g;
    int i = fr.press_tab, target, slop;

    if (i < 0 || i >= fr.ntabs || !GetCursorPos(&sp))
        return;
    cp = sp;
    ScreenToClient(fr.hwnd, &cp);

    if (!fr.tab_dragging) {
        if (abs(cp.x - fr.press_pt.x) <= GetSystemMetrics(SM_CXDRAG) &&
            abs(cp.y - fr.press_pt.y) <= GetSystemMetrics(SM_CYDRAG))
            return;
        fr.tab_dragging = true;
        if (fr.tooltip) {
            SendMessageW(fr.tooltip, TTM_POP, 0, 0);
            SendMessageW(fr.tooltip, TTM_ACTIVATE, FALSE, 0);
        }
    }

    /* Pulled well away from the strip: tear the tab off. The terminal
     * continues the drag as an ordinary window move. */
    slop = S(DETACH_SLOP);
    strip_bottom.x = 0;
    strip_bottom.y = S(STRIP_H);
    ClientToScreen(fr.hwnd, &strip_bottom);
    if (fr.ntabs >= 2 && GetWindowRect(fr.hwnd, &wr) &&
        (sp.y < wr.top - slop || sp.y > strip_bottom.y + slop ||
         sp.x < wr.left - slop || sp.x > wr.right + slop)) {
        HWND child = fr.tabs[i].hwnd;
        if (GetCapture() == fr.hwnd)
            ReleaseCapture();
        end_press();
        pxt_allow_foreground(child);
        pxt_post(child, PXT_UNDOCK, PXT_UNDOCK_DRAG | PXT_UNDOCK_ACTIVATE,
                 PXT_PACK_POINT(sp.x, sp.y));
        invalidate_strip();
        refresh_hover();
        return;
    }

    /* Otherwise reorder: the dragged tab takes the slot under the cursor. */
    strip_geom(&g);
    target = cp.x < g.x0 ? 0 : (cp.x - g.x0) / g.tab_w;
    if (target >= fr.ntabs)
        target = fr.ntabs - 1;
    if (target != i) {
        move_tab(i, target);
        invalidate_strip();
    }
    refresh_hover();
}

static void on_mouse_move(int x, int y)
{
    if (!fr.mouse_inside) {
        TRACKMOUSEEVENT tme;
        memset(&tme, 0, sizeof(tme));
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = fr.hwnd;
        if (TrackMouseEvent(&tme))
            fr.mouse_inside = true;
    }
    if (fr.press_tab >= 0 && !fr.press_close && GetCapture() == fr.hwnd) {
        on_tab_drag();
        return;
    }
    set_hover(hit_test(x, y), false);
}

/* ------------------------------------------------------------------
 * Painting
 */

static void get_palette(Palette *p)
{
    p->strip = mix(GetSysColor(COLOR_BTNFACE), RGB(0, 0, 0), 7);
    p->active = GetSysColor(COLOR_WINDOW);
    p->hover = mix(p->strip, p->active, 45);
    p->text = GetSysColor(COLOR_WINDOWTEXT);
    p->text_dim = mix(p->text, p->strip, 30);
    p->accent = GetSysColor(COLOR_HIGHLIGHT);
    p->sep = mix(p->strip, p->text, 25);
    p->bell = RGB(232, 72, 35);
}

static void fill_rect(HDC dc, const RECT *r, COLORREF c)
{
    COLORREF old = SetBkColor(dc, c);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, r, NULL, 0, NULL);
    SetBkColor(dc, old);
}

/* Filled rounded rectangle (ellipse == true: filled ellipse). */
static void fill_shape(HDC dc, int l, int t, int r, int b, int rad,
                       COLORREF c, bool ellipse)
{
    HBRUSH br = CreateSolidBrush(c);
    HPEN pen = CreatePen(PS_SOLID, 1, c);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);

    if (ellipse)
        Ellipse(dc, l, t, r, b);
    else
        RoundRect(dc, l, t, r, b, 2 * rad, 2 * rad);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pen);
}

/* An x (plus == false) or a + centred in r. */
static void draw_glyph(HDC dc, const RECT *r, int half, COLORREF c, bool plus)
{
    int cx = (r->left + r->right) / 2, cy = (r->top + r->bottom) / 2;
    int pw = S(1) > 0 ? S(1) : 1;
    HPEN pen = CreatePen(PS_SOLID, pw, c);
    HGDIOBJ op = SelectObject(dc, pen);

    if (plus) {
        MoveToEx(dc, cx - half, cy, NULL);
        LineTo(dc, cx + half + 1, cy);
        MoveToEx(dc, cx, cy - half, NULL);
        LineTo(dc, cx, cy + half + 1);
    } else {
        MoveToEx(dc, cx - half, cy - half, NULL);
        LineTo(dc, cx + half + 1, cy + half + 1);
        MoveToEx(dc, cx + half, cy - half, NULL);
        LineTo(dc, cx - half - 1, cy + half + 1);
    }
    SelectObject(dc, op);
    DeleteObject(pen);
}

static void draw_tab(HDC dc, const StripGeom *g, const Palette *p,
                     int i, int hov)
{
    const Tab *t = &fr.tabs[i];
    bool active = (i == fr.active), hovered = (i == hov);
    bool show_close = close_visible(g, i, hovered);
    int rad = S(TAB_RADIUS), x, right;
    COLORREF bg = p->strip;
    RECT r, cr, tr;

    tab_rect(g, i, &r);
    if (r.left >= g->tabs_right)
        return;

    if (active)
        bg = p->active;
    else if (hovered)
        bg = p->hover;
    if (active || hovered) {
        /* Rounded top corners only: the bottom corners fall outside
         * the strip bitmap. */
        fill_shape(dc, r.left, r.top, r.right, r.bottom + rad, rad, bg, false);
    }
    if (active) {
        RECT a;
        SetRect(&a, r.left + rad, r.top, r.right - rad, r.top + S(2));
        fill_rect(dc, &a, p->accent);
    }

    x = r.left + S(TAB_PAD);
    right = r.right - S(TAB_PAD);
    if (show_close) {
        close_rect(g, i, &cr);
        right = cr.left - S(4);
    }

    if (t->bell || t->activity) {
        int d = S(DOT_SZ), cy = (r.top + r.bottom) / 2;
        if (x + d <= right) {
            fill_shape(dc, x, cy - d / 2, x + d, cy - d / 2 + d, 0,
                       t->bell ? p->bell : p->accent, true);
            x += d + S(6);
        }
    }

    if (right > x) {
        const wchar_t *title = (t->title && *t->title) ? t->title
                                                        : fr.appname_w;
        SetRect(&tr, x, r.top, right, r.bottom);
        SetTextColor(dc, active ? p->text : p->text_dim);
        DrawTextW(dc, title, -1, &tr, DT_LEFT | DT_SINGLELINE | DT_VCENTER |
                  DT_END_ELLIPSIS | DT_NOPREFIX);
    }

    if (show_close) {
        bool chover = (fr.hover.kind == HIT_CLOSE && fr.hover.tab == i);
        bool cpress = chover && fr.press_close && fr.press_tab == i;
        if (chover)
            fill_shape(dc, cr.left, cr.top, cr.right, cr.bottom, S(4),
                       mix(bg, p->text, cpress ? 28 : 15), false);
        draw_glyph(dc, &cr, S(4), (active || chover) ? p->text : p->text_dim,
                   false);
    }
}

static void draw_strip(HDC dc, const StripGeom *g)
{
    Palette p;
    RECT r;
    int i, hov = hover_tab();
    HGDIOBJ oldfont;
    bool plus_hover, plus_press;

    get_palette(&p);
    SetRect(&r, 0, 0, g->width, g->height);
    fill_rect(dc, &r, p.strip);
    SetBkMode(dc, TRANSPARENT);
    oldfont = SelectObject(dc, fr.font ? (HGDIOBJ)fr.font
                                       : GetStockObject(DEFAULT_GUI_FONT));

    IntersectClipRect(dc, 0, 0, g->tabs_right, g->height);
    /* 1px separators between tabs that are neither active nor hovered */
    for (i = 1; i < fr.ntabs; i++) {
        int sx = g->x0 + i * g->tab_w;
        if (i == fr.active || i - 1 == fr.active || i == hov || i - 1 == hov)
            continue;
        SetRect(&r, sx, g->tab_top + S(7), sx + 1, g->height - S(6));
        fill_rect(dc, &r, p.sep);
    }
    for (i = 0; i < fr.ntabs; i++)
        draw_tab(dc, g, &p, i, hov);
    SelectClipRgn(dc, NULL);

    plus_hover = (fr.hover.kind == HIT_PLUS);
    plus_press = plus_hover && fr.press_plus;
    if (plus_hover)
        fill_shape(dc, g->plus.left + S(2), g->plus.top + S(2),
                   g->plus.right - S(2), g->plus.bottom - S(2), S(4),
                   mix(p.strip, p.text, plus_press ? 22 : 12), false);
    draw_glyph(dc, &g->plus, S(5), plus_hover ? p.text : p.text_dim, true);

    SelectObject(dc, oldfont);
}

static void on_paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc;
    StripGeom g;

    if (!dc)
        return;
    GetClientRect(hwnd, &rc);
    strip_geom(&g);

    if (g.width > 0 && g.height > 0) {
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = mem ? CreateCompatibleBitmap(dc, g.width, g.height)
                          : NULL;
        if (bmp) {
            HGDIOBJ old = SelectObject(mem, bmp);
            draw_strip(mem, &g);
            BitBlt(dc, 0, 0, g.width, g.height, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteObject(bmp);
        } else {
            draw_strip(dc, &g);
        }
        if (mem)
            DeleteDC(mem);
    }

    /* Below the strip. WS_CLIPCHILDREN keeps us off the visible active
     * child, so this only shows where there is none (yet). */
    if (rc.bottom > g.height) {
        RECT below;
        SetRect(&below, 0, g.height, rc.right, rc.bottom);
        FillRect(dc, &below, (HBRUSH)GetStockObject(BLACK_BRUSH));
    }
    EndPaint(hwnd, &ps);
}

/* ------------------------------------------------------------------
 * System menu
 */

static void add_system_menu_items(void)
{
    HMENU m = GetSystemMenu(fr.hwnd, FALSE);
    if (!m)
        return;
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_NEW_TAB, L"&New Session in Tab");
    AppendMenuW(m, MF_STRING, IDM_DUPLICATE, L"&Duplicate Session");
    AppendMenuW(m, MF_STRING, IDM_SESSION_MENU, L"Session &Menu...");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_NEXT_TAB, L"Ne&xt Tab\tCtrl+Tab");
    AppendMenuW(m, MF_STRING, IDM_PREV_TAB, L"Pre&vious Tab\tCtrl+Shift+Tab");
    AppendMenuW(m, MF_STRING, IDM_DETACH_TAB, L"Detac&h Tab");
    AppendMenuW(m, MF_STRING, IDM_CLOSE_OTHERS, L"Close &Other Tabs");
    AppendMenuW(m, MF_STRING, IDM_CLOSE_OTHER_WIN,
                L"Close All Other PuTTY &Windows");
}

static void update_system_menu(HMENU m)
{
    UINT multi = MF_BYCOMMAND | (fr.ntabs >= 2 ? MF_ENABLED : MF_GRAYED);
    UINT one = MF_BYCOMMAND | (fr.active >= 0 ? MF_ENABLED : MF_GRAYED);

    EnableMenuItem(m, IDM_DUPLICATE, one);
    EnableMenuItem(m, IDM_SESSION_MENU, one);
    EnableMenuItem(m, IDM_CLOSE_OTHER_WIN, one);
    EnableMenuItem(m, IDM_NEXT_TAB, multi);
    EnableMenuItem(m, IDM_PREV_TAB, multi);
    EnableMenuItem(m, IDM_DETACH_TAB, multi);
    EnableMenuItem(m, IDM_CLOSE_OTHERS, multi);
}

static bool on_syscommand(WPARAM wParam)
{
    POINT pt;

    switch (wParam & 0xFFF0) {
      case IDM_NEW_TAB:
        pxt_spawn_session_into(fr.hwnd);
        return true;
      case IDM_DUPLICATE:
        run_command_in_active(PXT_RC_DUPLICATE_SESSION);
        return true;
      case IDM_SESSION_MENU:
        if (!GetCursorPos(&pt))
            pt.x = pt.y = 0;
        show_session_menu(fr.active, pt);
        return true;
      case IDM_NEXT_TAB:
        cycle_tabs(+1);
        return true;
      case IDM_PREV_TAB:
        cycle_tabs(-1);
        return true;
      case IDM_DETACH_TAB:
        detach_active_tab();
        return true;
      case IDM_CLOSE_OTHERS:
        if (fr.active >= 0)
            close_other_tabs(fr.tabs[fr.active].hwnd, true);
        return true;
      case IDM_CLOSE_OTHER_WIN:
        run_command_in_active(PXT_RC_CLOSE_OTHER_WINDOWS);
        return true;
      case SC_MAXIMIZE:
      case SC_RESTORE:
        /* Restoring from minimised returns to full screen (the normal
         * rect is the monitor); only a restore of the visible window
         * leaves full screen. */
        if (fr.fullscreen && !IsIconic(fr.hwnd)) {
            toggle_fullscreen();
            return true;
        }
        return false;
    }
    return false;
}

/* ------------------------------------------------------------------
 * Window procedure
 */

static void post_to_all(UINT cmd, LPARAM arg)
{
    int i;
    for (i = 0; i < fr.ntabs; i++)
        pxt_post(fr.tabs[i].hwnd, cmd, 0, arg);
}

static LRESULT CALLBACK frame_wndproc(HWND hwnd, UINT msg,
                                      WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE)
        fr.hwnd = hwnd;
    if (fr.pxt_msg && msg == fr.pxt_msg)
        return on_protocol(wParam, lParam);

    switch (msg) {
      case WM_ERASEBKGND:
        return 1;

      case WM_PAINT:
        on_paint(hwnd);
        return 0;

      case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            layout_children();
            invalidate_strip();
            tooltip_update();
        }
        break;

      case WM_GETMINMAXINFO: {
        MINMAXINFO *mmi = (MINMAXINFO *)lParam;
        mmi->ptMinTrackSize.x = S(MIN_TRACK_W);
        mmi->ptMinTrackSize.y = S(MIN_TRACK_H);
        return 0;
      }

      case WM_DPICHANGED: {
        const RECT *r = (const RECT *)lParam;
        UINT dpi = HIWORD(wParam);
        fr.dpi = dpi ? dpi : pxt_window_dpi(hwnd);
        if (!fr.dpi)
            fr.dpi = 96;
        create_font();
        if (fr.tooltip)
            SendMessageW(fr.tooltip, TTM_SETMAXTIPWIDTH, 0, S(480));
        if (r)
            SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left,
                         r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout_children();
        InvalidateRect(hwnd, NULL, FALSE);
        post_to_all(PXT_DPI_CHANGED, (LPARAM)fr.dpi);
        return 0;
      }

      case WM_SETTINGCHANGE:
        if (wParam == SPI_SETNONCLIENTMETRICS) {
            create_font();
            invalidate_strip();
        }
        break;

      case WM_SYSCOLORCHANGE:
      case WM_THEMECHANGED: {
        int i;
        InvalidateRect(hwnd, NULL, FALSE);
        /* Windows only tells top-level windows; pass it on so tabs
         * using "system colours" recolour too. */
        if (msg == WM_SYSCOLORCHANGE)
            for (i = 0; i < fr.ntabs; i++)
                PostMessageW(fr.tabs[i].hwnd, WM_SYSCOLORCHANGE, 0, 0);
        break;
      }

      case WM_ACTIVATE:
        if (LOWORD(wParam) != WA_INACTIVE && !HIWORD(wParam) &&
            fr.active >= 0) {
            if (fr.tabs[fr.active].bell) {
                fr.tabs[fr.active].bell = false;
                invalidate_strip();
            }
            if (!focus_active_child())
                SetFocus(hwnd);
            return 0;
        }
        break;

      case WM_SETFOCUS:
        focus_active_child();
        return 0;

      case WM_KEYDOWN:
        if (GetKeyState(VK_CONTROL) < 0) {
            if (wParam == VK_TAB) {
                cycle_tabs(GetKeyState(VK_SHIFT) < 0 ? -1 : +1);
                return 0;
            }
            if (wParam == VK_NEXT) {
                cycle_tabs(+1);
                return 0;
            }
            if (wParam == VK_PRIOR) {
                cycle_tabs(-1);
                return 0;
            }
        }
        break;

      case WM_MOUSEMOVE:
        on_mouse_move((int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam));
        return 0;

      case WM_MOUSELEAVE:
        fr.mouse_inside = false;
        if (GetCapture() != hwnd) {
            Hit none = { HIT_NONE, -1 };
            set_hover(none, false);
        }
        return 0;

      case WM_LBUTTONDOWN:
      case WM_LBUTTONDBLCLK:
        on_lbutton_down((int)(short)LOWORD(lParam),
                        (int)(short)HIWORD(lParam),
                        msg == WM_LBUTTONDBLCLK);
        return 0;

      case WM_LBUTTONUP:
        on_lbutton_up((int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam));
        return 0;

      case WM_CAPTURECHANGED:
        if ((HWND)lParam != hwnd) {
            end_press();
            invalidate_strip();
        }
        return 0;

      case WM_MBUTTONUP: {
        Hit h = hit_test((int)(short)LOWORD(lParam),
                         (int)(short)HIWORD(lParam));
        if (h.kind == HIT_TAB || h.kind == HIT_CLOSE)
            close_tab_window(h.tab);
        return 0;
      }

      case WM_RBUTTONUP: {
        POINT pt;
        Hit h;
        pt.x = (int)(short)LOWORD(lParam);
        pt.y = (int)(short)HIWORD(lParam);
        h = hit_test(pt.x, pt.y);
        if (h.kind == HIT_TAB || h.kind == HIT_CLOSE) {
            ClientToScreen(hwnd, &pt);
            show_session_menu(h.tab, pt);
            return 0;
        }
        break;
      }

      case WM_NOTIFY: {
        NMHDR *nm = (NMHDR *)lParam;
        if (nm && fr.tooltip && nm->hwndFrom == fr.tooltip &&
            nm->code == TTN_GETDISPINFOW) {
            NMTTDISPINFOW *di = (NMTTDISPINFOW *)lParam;
            int t = hover_tab();
            fr.tipbuf[0] = L'\0';
            if (t >= 0 && t < fr.ntabs && fr.tabs[t].title) {
                wcsncpy(fr.tipbuf, fr.tabs[t].title, lenof(fr.tipbuf) - 1);
                fr.tipbuf[lenof(fr.tipbuf) - 1] = L'\0';
            }
            di->lpszText = fr.tipbuf;
            di->hinst = NULL;
            return 0;
        }
        break;
      }

      case WM_TIMER:
        switch (wParam) {
          case TIMER_POLL:
            poll_tabs();
            break;
          case TIMER_STARTUP:
            /* Whoever hasn't docked by now (busy, refused, or a
             * different integrity level) isn't coming. */
            KillTimer(hwnd, TIMER_STARTUP);
            fr.startup_done = true;
            while (fr.npending > 0)
                pending_remove(0);
            if (fr.ntabs <= 1)
                check_tab_count();
            break;
          case TIMER_DISSOLVE:
            if (fr.ntabs != 1 || fr.closing_all || fr.migrating) {
                KillTimer(hwnd, TIMER_DISSOLVE);
                fr.dissolve_deferred = false;
            } else if (!primary_button_down()) {
                dissolve();
            }
            break;
          case TIMER_CLOSE_ALL:
            KillTimer(hwnd, TIMER_CLOSE_ALL);
            if (fr.closing_all) {
                fr.closing_all = false;
                check_tab_count();
            }
            break;
          case TIMER_MIGRATE:
            KillTimer(hwnd, TIMER_MIGRATE);
            if (fr.migrating) {
                fr.migrating = false;
                if (!check_tab_count() && fr.active < 0)
                    activate_tab(0, true);
            }
            break;
          case TIMER_EXIT:
            KillTimer(hwnd, TIMER_EXIT);
            if (fr.ntabs == 0) {
                frame_exit();
            } else {
                fr.exit_pending = false;
                check_tab_count();
            }
            break;
        }
        return 0;

      case WM_PARENTNOTIFY:
        /* Sent synchronously by the dying child's thread: just note it
         * and deal with it once that thread has moved on. */
        if (LOWORD(wParam) == WM_DESTROY)
            PostMessageW(hwnd, WM_APP_CHILD_GONE, 0, lParam);
        return 0;

      case WM_APP_CHILD_GONE:
        tab_detached((HWND)lParam);
        return 0;

      case WM_ENTERSIZEMOVE:
        fr.in_sizemove = true;
        post_to_all(PXT_SIZEMOVE, 1);
        if (fr.tooltip)
            SendMessageW(fr.tooltip, TTM_POP, 0, 0);
        pxtdrag_begin(&fr.drag, hwnd, false);
        break;

      case WM_MOVING:
        if (fr.in_sizemove)
            pxtdrag_update(&fr.drag);
        break;

      case WM_EXITSIZEMOVE: {
        bool is_frame = false;
        HWND target;

        fr.in_sizemove = false;
        post_to_all(PXT_SIZEMOVE, 0);
        target = pxtdrag_end(&fr.drag, &is_frame);
        if (target && target != hwnd && IsWindow(target)) {
            if (is_frame) {
                migrate_to(target);
            } else if (find_tab(target) < 0) {
                /* Dropped onto a lone terminal: it joins us. */
                pxt_allow_foreground(target);
                pxt_post(target, PXT_DOCK, 0, (LPARAM)hwnd);
            }
        }
        layout_children();
        break;
      }

      case WM_INITMENUPOPUP:
        if (HIWORD(lParam) || (HMENU)wParam == GetSystemMenu(hwnd, FALSE)) {
            HMENU sm = GetSystemMenu(hwnd, FALSE);
            if (sm)
                update_system_menu(sm);
        }
        break;

      case WM_SYSCOMMAND:
        if (on_syscommand(wParam))
            return 0;
        break;

      case WM_CLOSE:
        on_close();
        return 0;

      case WM_DESTROY:
        fr.destroyed = true;
        KillTimer(hwnd, TIMER_POLL);
        KillTimer(hwnd, TIMER_STARTUP);
        KillTimer(hwnd, TIMER_CLOSE_ALL);
        KillTimer(hwnd, TIMER_MIGRATE);
        KillTimer(hwnd, TIMER_EXIT);
        if (fr.in_sizemove) {
            bool dummy;
            fr.in_sizemove = false;
            pxtdrag_end(&fr.drag, &dummy);
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ------------------------------------------------------------------
 * Startup
 */

bool tabhost_is_cmdline(const char *cmdline)
{
    size_t n = strlen(PXT_TABHOST_ARG);

    if (!cmdline)
        return false;
    while (*cmdline == ' ' || *cmdline == '\t')
        cmdline++;
    if (strncmp(cmdline, PXT_TABHOST_ARG, n) != 0)
        return false;
    return cmdline[n] == '\0' || cmdline[n] == ' ' || cmdline[n] == '\t';
}

/* Parse up to 'max' hex HWNDs (as printed by %p, with or without 0x)
 * following the -tabhost switch. */
static int parse_hwnds(const char *p, HWND *out, int max)
{
    int n = 0;

    while (*p == ' ' || *p == '\t')
        p++;
    p += strlen(PXT_TABHOST_ARG);
    while (n < max) {
        unsigned long long v;
        char *end;

        while (*p == ' ' || *p == '\t' || *p == '"')
            p++;
        if (!*p)
            break;
        v = strtoull(p, &end, 16);
        if (end == p)
            break;
        out[n++] = (HWND)(UINT_PTR)v;
        p = end;
    }
    return n;
}

/* Outer rect (screen coordinates) and maximised state of a terminal. */
static void terminal_rect(HWND term, RECT *out, bool *maximized)
{
    WINDOWPLACEMENT wp;
    bool is_child = (GetWindowLongPtrW(term, GWL_STYLE) & WS_CHILD) != 0;
    bool have_wp;

    memset(&wp, 0, sizeof(wp));
    wp.length = sizeof(wp);
    have_wp = !is_child && GetWindowPlacement(term, &wp);
    *maximized = have_wp &&
        (IsZoomed(term) || wp.showCmd == SW_SHOWMAXIMIZED ||
         (IsIconic(term) && (wp.flags & WPF_RESTORETOMAXIMIZED)));

    if (have_wp && (IsZoomed(term) || IsIconic(term)))
        normal_rect_to_screen(term, &wp, out);
    else if (!GetWindowRect(term, out))
        SetRect(out, CW_USEDEFAULT, CW_USEDEFAULT, 0, 0);
}

/* Keep a frame that grew by the strip height on its monitor. */
static void fit_to_work_area(RECT *r)
{
    MONITORINFO mi;

    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromRect(r, MONITOR_DEFAULTTONEAREST), &mi))
        return;
    if (r->bottom > mi.rcWork.bottom) {
        int d = r->bottom - mi.rcWork.bottom;
        if (d > r->top - mi.rcWork.top)
            d = r->top - mi.rcWork.top;
        if (d > 0)
            OffsetRect(r, 0, -d);
    }
}

static void free_frame(void)
{
    int i;
    for (i = 0; i < fr.ntabs; i++)
        sfree(fr.tabs[i].title);
    sfree(fr.tabs);
    sfree(fr.pending);
    sfree(fr.appname_w);
    if (fr.font)
        DeleteObject(fr.font);
    memset(&fr, 0, sizeof(fr));
}

int tabhost_main(HINSTANCE inst, const char *cmdline)
{
    HWND cand[2], terms[2];
    int ncand, nterms = 0, nposted = 0, i, ret = 0;
    WNDCLASSW wc;
    RECT r;
    bool maximized = false;
    UINT dpi;
    MSG msg;
    BOOL gm;

    memset(&fr, 0, sizeof(fr));
    fr.inst = inst;
    fr.active = -1;
    fr.press_tab = -1;
    fr.hover.kind = HIT_NONE;
    fr.hover.tab = -1;
    fr.dpi = 96;

    fr.pxt_msg = pxt_message();
    if (!fr.pxt_msg)
        return 0;

    ncand = parse_hwnds(cmdline, cand, (int)lenof(cand));
    for (i = 0; i < ncand; i++) {
        if (nterms > 0 && cand[i] == terms[0])
            continue;
        if (pxt_is_terminal(cand[i]))
            terms[nterms++] = cand[i];
    }
    if (nterms == 0)
        return 0;

    fr.appname_w = dup_mb_to_wc(DEFAULT_CODEPAGE, appname);
    init_common_controls();            /* for the tooltip class */

    memset(&wc, 0, sizeof(wc));
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = frame_wndproc;
    wc.hInstance = inst;
    wc.hIcon = LoadIcon(inst, MAKEINTRESOURCE(IDI_MAINICON));
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = pxt_frame_class();
    if (!RegisterClassW(&wc) &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        free_frame();
        return 0;
    }

    /* Take the first terminal's place, growing by the strip height so
     * its client area keeps its size. */
    dpi = pxt_window_dpi(terms[0]);
    fr.dpi = dpi ? dpi : 96;
    terminal_rect(terms[0], &r, &maximized);
    fr.start_maximized = maximized;
    if (r.left != CW_USEDEFAULT) {
        r.bottom += S(STRIP_H);
        fit_to_work_area(&r);
    }

    CreateWindowExW(0, pxt_frame_class(), fr.appname_w,
                    WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                    r.left, r.top,
                    r.left == CW_USEDEFAULT ? CW_USEDEFAULT : r.right - r.left,
                    r.left == CW_USEDEFAULT ? CW_USEDEFAULT : r.bottom - r.top,
                    NULL, NULL, inst, NULL);
    if (!fr.hwnd || !IsWindow(fr.hwnd)) {
        free_frame();
        return 0;
    }
    /* Consume the "first ShowWindow uses STARTUPINFO" behaviour now,
     * so that our real ShowWindow later does what we ask. */
    ShowWindow(fr.hwnd, SW_HIDE);

    dpi = pxt_window_dpi(fr.hwnd);
    if (dpi && dpi != fr.dpi) {
        RECT wr;
        int old_strip = S(STRIP_H);
        fr.dpi = dpi;
        if (GetWindowRect(fr.hwnd, &wr))
            SetWindowPos(fr.hwnd, NULL, 0, 0, wr.right - wr.left,
                         wr.bottom - wr.top + S(STRIP_H) - old_strip,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    create_font();
    tooltip_create();
    add_system_menu_items();
    SetTimer(fr.hwnd, TIMER_POLL, POLL_MS, NULL);
    SetTimer(fr.hwnd, TIMER_STARTUP, STARTUP_MS, NULL);

    for (i = 0; i < nterms; i++)
        pending_set(terms[i], i);
    for (i = 0; i < nterms; i++)
        if (pxt_post(terms[i], PXT_DOCK, 0, (LPARAM)fr.hwnd))
            nposted++;
    if (nposted == 0)
        DestroyWindow(fr.hwnd);         /* no children: safe */

    while ((gm = GetMessageW(&msg, NULL, 0, 0)) != 0) {
        if (gm == -1)
            break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (gm == 0)
        ret = (int)msg.wParam;

    free_frame();
    return ret;
}
