/*
 * tabs.c - shared helpers for PuTTYX tab groups. See tabs.h for the
 * overall design and the window-message protocol.
 *
 * Everything here may talk to windows owned by *other* processes, so
 * every cross-process call either posts (fire and forget) or uses a
 * short SendMessageTimeout, and every HWND is re-validated before use.
 */

#include "putty.h"
#include "tabs.h"

#ifndef WS_EX_NOACTIVATE
#define WS_EX_NOACTIVATE 0x08000000L
#endif
#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

#define PING_TIMEOUT_MS 250

/* ------------------------------------------------------------------
 * Basic protocol plumbing
 */

UINT pxt_message(void)
{
    static UINT msg;
    if (!msg)
        msg = RegisterWindowMessageW(PXT_PROTOCOL_MESSAGE);
    return msg;
}

bool pxt_post(HWND to, UINT cmd, UINT flags, LPARAM arg)
{
    if (!to || !IsWindow(to))
        return false;
    return PostMessageW(to, pxt_message(), PXT_WPARAM(cmd, flags), arg) != 0;
}

LRESULT pxt_send(HWND to, UINT cmd, UINT flags, LPARAM arg,
                 UINT timeout_ms, bool *ok)
{
    DWORD_PTR result = 0;
    if (ok)
        *ok = false;
    if (!to || !IsWindow(to))
        return 0;
    if (!SendMessageTimeoutW(to, pxt_message(), PXT_WPARAM(cmd, flags), arg,
                             SMTO_ABORTIFHUNG, timeout_ms, &result))
        return 0;
    if (ok)
        *ok = true;
    return (LRESULT)result;
}

const wchar_t *pxt_terminal_class(void)
{
    static wchar_t *classname = NULL;
    if (!classname)
        classname = dup_mb_to_wc(DEFAULT_CODEPAGE, appname);
    return classname;
}

const wchar_t *pxt_frame_class(void)
{
    static wchar_t *classname = NULL;
    if (!classname) {
        const wchar_t *term = pxt_terminal_class();
        size_t n = wcslen(PXT_FRAME_CLASS_PREFIX) + wcslen(term) + 1;
        classname = snewn(n, wchar_t);
        wcscpy(classname, PXT_FRAME_CLASS_PREFIX);
        wcscat(classname, term);
    }
    return classname;
}

bool pxt_has_class(HWND hwnd, const wchar_t *classname)
{
    wchar_t buf[128];
    if (!hwnd || !GetClassNameW(hwnd, buf, lenof(buf)))
        return false;
    return wcscmp(buf, classname) == 0;
}

bool pxt_is_frame(HWND hwnd)
{
    bool ok;
    if (!pxt_has_class(hwnd, pxt_frame_class()))
        return false;
    return pxt_send(hwnd, PXT_PING, 0, 0, PING_TIMEOUT_MS, &ok)
        == PXT_MAGIC_FRAME && ok;
}

bool pxt_is_terminal(HWND hwnd)
{
    bool ok;
    LRESULT r;
    if (!pxt_has_class(hwnd, pxt_terminal_class()))
        return false;
    r = pxt_send(hwnd, PXT_PING, 0, 0, PING_TIMEOUT_MS, &ok);
    return ok && (r == PXT_MAGIC_TERMINAL || r == PXT_MAGIC_TERM_BUSY);
}

/* A terminal that would accept PXT_DOCK right now. */
static bool terminal_is_dockable(HWND hwnd)
{
    bool ok;
    if (!pxt_has_class(hwnd, pxt_terminal_class()))
        return false;
    return pxt_send(hwnd, PXT_PING, 0, 0, PING_TIMEOUT_MS, &ok)
        == PXT_MAGIC_TERMINAL && ok;
}

void pxt_allow_foreground(HWND hwnd)
{
    DWORD pid = 0;
    if (hwnd && GetWindowThreadProcessId(hwnd, &pid) && pid)
        AllowSetForegroundWindow(pid);
}

UINT pxt_window_dpi(HWND hwnd)
{
    typedef UINT (WINAPI *t_GetDpiForWindow)(HWND);
    static bool tried = false;
    static t_GetDpiForWindow p_GetDpiForWindow = NULL;
    UINT dpi = 0;

    if (!tried) {
        HMODULE user32 = GetModuleHandleA("user32.dll");
        if (user32)
            p_GetDpiForWindow = (t_GetDpiForWindow)
                GetProcAddress(user32, "GetDpiForWindow");
        tried = true;
    }
    if (p_GetDpiForWindow && hwnd)
        dpi = p_GetDpiForWindow(hwnd);
    if (!dpi) {
        HDC hdc = GetDC(NULL);
        dpi = GetDeviceCaps(hdc, LOGPIXELSX);
        ReleaseDC(NULL, hdc);
    }
    return dpi ? dpi : 96;
}

/* ------------------------------------------------------------------
 * Starting other processes
 */

static bool spawn_self(const wchar_t *args)
{
    wchar_t exe[MAX_PATH * 2];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    wchar_t *cmdline;
    size_t len;
    bool ok;

    if (!GetModuleFileNameW(NULL, exe, lenof(exe)))
        return false;
    exe[lenof(exe) - 1] = L'\0';

    /* CreateProcessW may write to its command-line buffer */
    len = wcslen(args) + 1;
    cmdline = snewn(len, wchar_t);
    memcpy(cmdline, args, len * sizeof(wchar_t));

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    ok = CreateProcessW(exe, cmdline, NULL, NULL, FALSE,
                        NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi);
    if (ok) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    sfree(cmdline);
    return ok;
}

bool pxt_spawn_tabhost(HWND first, HWND second)
{
    char *args;
    wchar_t *wargs;
    bool ok;

    if (!first && !second)
        return false;
    if (!first) {
        first = second;
        second = NULL;
    }
    /* Same %p convention PuTTY already uses to pass handles to a
     * child copy of itself; the tab host parses it back with %p. */
    args = dupprintf("putty %s %p %p", PXT_TABHOST_ARG,
                     (void *)first, (void *)second);
    wargs = dup_mb_to_wc(DEFAULT_CODEPAGE, args);
    ok = spawn_self(wargs);
    sfree(wargs);
    sfree(args);
    return ok;
}

static void hwnd_to_hex(HWND hwnd, wchar_t *buf, size_t buflen)
{
    unsigned long long v = (unsigned long long)(ULONG_PTR)hwnd;
    wchar_t tmp[32];
    size_t n = 0, i;
    do {
        unsigned d = (unsigned)(v & 0xF);
        tmp[n++] = (wchar_t)(d < 10 ? L'0' + d : L'a' + d - 10);
        v >>= 4;
    } while (v && n < lenof(tmp));
    for (i = 0; i < n && i + 1 < buflen; i++)
        buf[i] = tmp[n - 1 - i];
    buf[i] = L'\0';
}

static HWND hex_to_hwnd(const wchar_t *s)
{
    unsigned long long v = 0;
    int digits = 0;
    for (; *s; s++) {
        unsigned d;
        if (*s >= L'0' && *s <= L'9')
            d = *s - L'0';
        else if (*s >= L'a' && *s <= L'f')
            d = *s - L'a' + 10;
        else if (*s >= L'A' && *s <= L'F')
            d = *s - L'A' + 10;
        else
            return NULL;
        if (++digits > 16)
            return NULL;
        v = (v << 4) | d;
    }
    return (HWND)(ULONG_PTR)v;
}

void pxt_set_dock_env(HWND frame)
{
    wchar_t buf[32];
    hwnd_to_hex(frame, buf, lenof(buf));
    SetEnvironmentVariableW(PXT_DOCK_ENV, buf);
}

void pxt_clear_dock_env(void)
{
    SetEnvironmentVariableW(PXT_DOCK_ENV, NULL);
}

HWND pxt_take_dock_env(void)
{
    wchar_t buf[64];
    DWORD n = GetEnvironmentVariableW(PXT_DOCK_ENV, buf, lenof(buf));
    HWND frame;

    if (n == 0 || n >= lenof(buf))
        return NULL;
    /* Consume it, so that processes *we* start don't inherit it. */
    pxt_clear_dock_env();
    frame = hex_to_hwnd(buf);
    if (!frame || !pxt_is_frame(frame))
        return NULL;
    return frame;
}

bool pxt_spawn_session_into(HWND frame)
{
    bool ok;
    pxt_set_dock_env(frame);
    ok = spawn_self(L"putty");
    pxt_clear_dock_env();
    return ok;
}

/* ------------------------------------------------------------------
 * Drop-zone highlight window
 */

static LRESULT CALLBACK overlay_wndproc(HWND hwnd, UINT msg,
                                        WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
      case WM_NCHITTEST:
        return HTTRANSPARENT;
      case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
      case WM_ERASEBKGND:
        return 1;
      case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT r;
        COLORREF accent = GetSysColor(COLOR_HIGHLIGHT);
        HBRUSH fill = CreateSolidBrush(accent);
        HBRUSH edge = CreateSolidBrush(GetSysColor(COLOR_HIGHLIGHTTEXT));
        int h, fh;
        HFONT font, oldfont;
        NONCLIENTMETRICSW ncm;

        GetClientRect(hwnd, &r);
        FillRect(hdc, &r, fill);
        FrameRect(hdc, &r, edge);
        InflateRect(&r, -1, -1);
        FrameRect(hdc, &r, edge);

        /* Label sized to the zone (which is usually a caption bar). */
        h = r.bottom - r.top;
        fh = h * 5 / 10;
        if (fh < 10)
            fh = 10;
        if (fh > 28)
            fh = 28;
        memset(&ncm, 0, sizeof(ncm));
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm),
                                  &ncm, 0)) {
            ncm.lfMessageFont.lfHeight = -fh;
            ncm.lfMessageFont.lfWeight = FW_SEMIBOLD;
            font = CreateFontIndirectW(&ncm.lfMessageFont);
        } else {
            font = NULL;
        }
        oldfont = font ? SelectObject(hdc, font) : NULL;
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, GetSysColor(COLOR_HIGHLIGHTTEXT));
        DrawTextW(hdc, L"Drop to combine into tabs", -1, &r,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX |
                  DT_END_ELLIPSIS);
        if (font) {
            SelectObject(hdc, oldfont);
            DeleteObject(font);
        }
        DeleteObject(fill);
        DeleteObject(edge);
        EndPaint(hwnd, &ps);
        return 0;
      }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static HWND create_overlay(void)
{
    static bool registered = false;
    HINSTANCE inst = GetModuleHandleW(NULL);
    HWND hwnd;

    if (!registered) {
        WNDCLASSW wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = overlay_wndproc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.lpszClassName = PXT_OVERLAY_CLASS;
        RegisterClassW(&wc);
        registered = true;
    }

    hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        PXT_OVERLAY_CLASS, L"", WS_POPUP,
        0, 0, 0, 0, NULL, NULL, inst, NULL);
    if (hwnd)
        SetLayeredWindowAttributes(hwnd, 0, 200, LWA_ALPHA);
    return hwnd;
}

/* ------------------------------------------------------------------
 * Drag-to-merge tracking
 */

static bool window_is_cloaked(HWND hwnd)
{
    typedef HRESULT (WINAPI *t_DwmGetWindowAttribute)(HWND, DWORD,
                                                      PVOID, DWORD);
    static bool tried = false;
    static t_DwmGetWindowAttribute p_DwmGetWindowAttribute = NULL;
    DWORD cloaked = 0;

    if (!tried) {
        HMODULE dwm = load_system32_dll("dwmapi.dll");
        if (dwm)
            p_DwmGetWindowAttribute = (t_DwmGetWindowAttribute)
                GetProcAddress(dwm, "DwmGetWindowAttribute");
        tried = true;
    }
    if (!p_DwmGetWindowAttribute)
        return false;
    if (p_DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                sizeof(cloaked)) != S_OK)
        return false;
    return cloaked != 0;
}

enum { KIND_NONE = 0, KIND_TERMINAL = 1, KIND_FRAME = 2 };

static int classify_window(PxtDrag *d, HWND hwnd, int *strip)
{
    if (hwnd == d->cache_hwnd) {
        *strip = d->cache_strip;
        return d->cache_kind;
    }

    d->cache_hwnd = hwnd;
    d->cache_kind = KIND_NONE;
    d->cache_strip = 0;

    if (pxt_has_class(hwnd, pxt_terminal_class())) {
        if (terminal_is_dockable(hwnd))
            d->cache_kind = KIND_TERMINAL;
    } else if (pxt_has_class(hwnd, pxt_frame_class())) {
        bool ok;
        if (pxt_is_frame(hwnd)) {
            LRESULT h = pxt_send(hwnd, PXT_GET_STRIP_HEIGHT, 0, 0,
                                 PING_TIMEOUT_MS, &ok);
            d->cache_kind = KIND_FRAME;
            d->cache_strip = ok && h > 0 && h < 1000 ? (int)h : 0;
        }
    }

    *strip = d->cache_strip;
    return d->cache_kind;
}

struct find_ctx {
    PxtDrag *d;
    POINT pt;
    HWND found;
    int kind;
    RECT zone;
};

static BOOL CALLBACK find_target_proc(HWND hwnd, LPARAM lParam)
{
    struct find_ctx *c = (struct find_ctx *)lParam;
    RECT wr, zone;
    POINT client_origin = { 0, 0 };
    LONG_PTR exstyle;
    int kind, strip;

    if (hwnd == c->d->self || hwnd == c->d->overlay)
        return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
        return TRUE;
    exstyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exstyle & WS_EX_TRANSPARENT)
        return TRUE;                   /* click-through overlays */
    if (GetWindow(hwnd, GW_OWNER) == c->d->self)
        return TRUE;                   /* our own popups (size tip etc.) */
    if (!GetWindowRect(hwnd, &wr) || !PtInRect(&wr, c->pt))
        return TRUE;
    if (window_is_cloaked(hwnd))
        return TRUE;                   /* on another virtual desktop */

    /*
     * This is the topmost real window under the cursor. Whatever it
     * is, the search stops here: a PuTTYX window hidden behind some
     * other application's window is not a drop target.
     */
    kind = classify_window(c->d, hwnd, &strip);
    /* A disabled window has a modal dialog up: it would refuse to dock. */
    if (kind != KIND_NONE && IsWindowEnabled(hwnd) &&
        GetAncestor(hwnd, GA_ROOT) == hwnd &&
        ClientToScreen(hwnd, &client_origin)) {
        zone.left = wr.left;
        zone.right = wr.right;
        zone.top = wr.top;
        zone.bottom = client_origin.y + (kind == KIND_FRAME ? strip : 0);
        if (zone.bottom > zone.top && PtInRect(&zone, c->pt)) {
            c->found = hwnd;
            c->kind = kind;
            c->zone = zone;
        }
    }
    return FALSE;
}

static void set_self_faded(PxtDrag *d, bool fade)
{
    LONG_PTR ex;

    if (!d->translucent || fade == d->self_is_faded || !IsWindow(d->self))
        return;

    ex = GetWindowLongPtrW(d->self, GWL_EXSTYLE);
    if (fade) {
        d->self_was_layered = (ex & WS_EX_LAYERED) != 0;
        if (!d->self_was_layered)
            SetWindowLongPtrW(d->self, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        SetLayeredWindowAttributes(d->self, 0, 170, LWA_ALPHA);
    } else {
        SetLayeredWindowAttributes(d->self, 0, 255, LWA_ALPHA);
        if (!d->self_was_layered) {
            SetWindowLongPtrW(d->self, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
            RedrawWindow(d->self, NULL, NULL,
                         RDW_ERASE | RDW_INVALIDATE | RDW_FRAME |
                         RDW_ALLCHILDREN);
        }
    }
    d->self_is_faded = fade;
}

static void set_target(PxtDrag *d, HWND target, int kind, const RECT *zone)
{
    if (!target) {
        if (d->overlay)
            ShowWindow(d->overlay, SW_HIDE);
        set_self_faded(d, false);
        d->target = NULL;
        d->target_is_frame = false;
        return;
    }

    if (target != d->target || !EqualRect(zone, &d->zone)) {
        if (!d->overlay)
            d->overlay = create_overlay();
        if (d->overlay) {
            SetWindowPos(d->overlay, HWND_TOPMOST, zone->left, zone->top,
                         zone->right - zone->left, zone->bottom - zone->top,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(d->overlay, NULL, FALSE);
        }
    }
    set_self_faded(d, true);
    d->target = target;
    d->target_is_frame = (kind == KIND_FRAME);
    d->zone = *zone;
}

void pxtdrag_begin(PxtDrag *d, HWND self, bool translucent)
{
    memset(d, 0, sizeof(*d));
    d->self = self;
    d->active = true;
    d->translucent = translucent;
    GetWindowRect(self, &d->start_rect);
}

void pxtdrag_update(PxtDrag *d)
{
    struct find_ctx c;

    if (!d->active)
        return;
    d->moved = true;

    memset(&c, 0, sizeof(c));
    c.d = d;
    if (!GetCursorPos(&c.pt))
        return;
    EnumWindows(find_target_proc, (LPARAM)&c);
    set_target(d, c.found, c.kind, &c.zone);
}

HWND pxtdrag_end(PxtDrag *d, bool *target_is_frame)
{
    HWND target = NULL;
    bool is_frame = false;

    if (d->active && d->moved) {
        int button = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
        RECT now;
        bool cancelled =
            (GetAsyncKeyState(VK_ESCAPE) & 0x8000) ||
            /* Escape puts the window back where it started */
            (GetWindowRect(d->self, &now) && EqualRect(&now, &d->start_rect)) ||
            /* the loop ended without a drop (capture lost, Win+L, UAC) */
            (GetAsyncKeyState(button) & 0x8000);
        if (!cancelled) {
            pxtdrag_update(d);        /* final cursor position */
            if (d->target) {
                target = d->target;
                is_frame = d->target_is_frame;
            }
        }
    }
    set_target(d, NULL, KIND_NONE, NULL);
    if (d->overlay) {
        DestroyWindow(d->overlay);
        d->overlay = NULL;
    }
    d->active = false;
    d->cache_hwnd = NULL;

    if (target_is_frame)
        *target_is_frame = is_frame;
    return target;
}

/* ------------------------------------------------------------------
 * "Close All Other PuTTY Windows"
 */

typedef struct HwndList {
    HWND *items;
    size_t n, size;
} HwndList;

static void hwndlist_add(HwndList *l, HWND h)
{
    size_t i;
    for (i = 0; i < l->n; i++)
        if (l->items[i] == h)
            return;
    sgrowarray(l->items, l->size, l->n);
    l->items[l->n++] = h;
}

struct close_ctx {
    HWND self;
    HwndList ours, foreign;
    HWND frame;                        /* frame being scanned, if any */
};

static void consider_terminal(struct close_ctx *c, HWND hwnd)
{
    bool ok;
    LRESULT r;

    if (hwnd == c->self)
        return;
    r = pxt_send(hwnd, PXT_PING, 0, 0, PING_TIMEOUT_MS, &ok);
    if (ok && (r == PXT_MAGIC_TERMINAL || r == PXT_MAGIC_TERM_BUSY))
        hwndlist_add(&c->ours, hwnd);
    else
        hwndlist_add(&c->foreign, hwnd);   /* stock PuTTY, or ours but busy */
}

static BOOL CALLBACK close_child_proc(HWND hwnd, LPARAM lParam)
{
    struct close_ctx *c = (struct close_ctx *)lParam;
    if (GetAncestor(hwnd, GA_PARENT) == c->frame &&
        pxt_has_class(hwnd, pxt_terminal_class()))
        consider_terminal(c, hwnd);
    return TRUE;
}

static BOOL CALLBACK close_top_proc(HWND hwnd, LPARAM lParam)
{
    struct close_ctx *c = (struct close_ctx *)lParam;
    if (pxt_has_class(hwnd, pxt_terminal_class())) {
        consider_terminal(c, hwnd);
    } else if (pxt_has_class(hwnd, pxt_frame_class())) {
        c->frame = hwnd;
        EnumChildWindows(hwnd, close_child_proc, lParam);
        c->frame = NULL;
    }
    return TRUE;
}

int pxt_close_other_terminals(HWND self, HWND owner, bool confirm)
{
    struct close_ctx c;
    size_t i, total;
    int ret = 0;

    memset(&c, 0, sizeof(c));
    c.self = self;
    EnumWindows(close_top_proc, (LPARAM)&c);

    total = c.ours.n + c.foreign.n;
    if (total == 0) {
        char *title = dupprintf("%s", appname);
        char *msg = dupprintf("There are no other %s windows open.",
                              appname);
        MessageBox(owner, msg, title, MB_OK | MB_ICONINFORMATION);
        sfree(msg);
        sfree(title);
        goto out;
    }

    if (confirm) {
        char *title = dupprintf("%s Exit Confirmation", appname);
        char *msg = dupprintf(
            "Close %u other %s session%s (windows and tabs)?\n\n"
            "This window stays open; the others will be disconnected.",
            (unsigned)total, appname, total == 1 ? "" : "s");
        int answer = MessageBox(owner, msg, title,
                                MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON1);
        sfree(msg);
        sfree(title);
        if (answer != IDOK)
            goto out;
    }

    for (i = 0; i < c.ours.n; i++)
        if (pxt_post(c.ours.items[i], PXT_CLOSE_NOCONFIRM, 0, 0))
            ret++;
    /*
     * A window that didn't answer may be one of ours that was briefly
     * busy (e.g. a hidden tab mid-DNS-lookup): it acts on the first,
     * no-prompt message and is gone before the WM_CLOSE. A stock
     * PuTTY ignores the first and handles WM_CLOSE as usual.
     */
    for (i = 0; i < c.foreign.n; i++) {
        HWND h = c.foreign.items[i];
        if (!IsWindow(h))
            continue;
        pxt_post(h, PXT_CLOSE_NOCONFIRM, 0, 0);
        if (PostMessageW(h, WM_CLOSE, 0, 0))
            ret++;
    }

  out:
    sfree(c.ours.items);
    sfree(c.foreign.items);
    return ret;
}
