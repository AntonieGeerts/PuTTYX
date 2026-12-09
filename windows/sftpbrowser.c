/*
 * sftpbrowser.c: PuTTYX's SFTP file browser, opened from the session
 * menus as "Upload File..." and "Download File...". See sftpbrowser.h.
 *
 * Design notes:
 *
 *  - SSH side. The browser owns one Channel, opened on the terminal's
 *    own SSH-2 connection with ssh_extra_session_open(), on which it
 *    starts the "sftp" subsystem. So nothing logs in again. Incoming
 *    channel data is split into SFTP packets and handed to whichever
 *    operation is in progress. sftp.c builds and parses the packets,
 *    and its xfer_* helpers keep a window of reads or writes in flight
 *    during file transfers. sftp.c keeps its request table in globals;
 *    that's fine, because there's one session, and so at most one
 *    browser, per PuTTY process.
 *
 *  - Everything runs on PuTTY's GUI thread, from its event loop. One
 *    operation (a directory listing, or a batch of transfers) runs at
 *    a time; the window's buttons are disabled meanwhile. Nothing
 *    modal (message boxes, file dialogs) is ever shown from inside an
 *    SSH callback: only in response to user input, or from a posted
 *    window message.
 *
 *  - When the SSH layer is done with our Channel it calls its free
 *    method. That can happen synchronously inside our own call to
 *    sshfwd_initiate_close(), so the Channel lives inside the
 *    long-lived browser state rather than being freed with it, and
 *    anything that wants to close the channel from inside an SSH
 *    callback does it from a toplevel callback instead (sb_fail).
 *
 *  - Downloads are written to "<name>.part" and renamed over the
 *    target only when complete, so a failed or cancelled download
 *    never destroys an existing local file. Uploads write the remote
 *    file directly (as pscp and psftp do).
 */

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#include "putty.h"
#include "ssh.h"
#include "ssh/channel.h"
#include "ssh/sftp.h"
#include "putty-rc.h"
#include "sftpbrowser.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#define SB_CLASS L"PuTTYX.FileTransfer"

enum {
    IDC_SB_UP = 1001,
    IDC_SB_REFRESH,
    IDC_SB_PATH,
    IDC_SB_LIST,
    IDC_SB_STATUS,
    IDC_SB_PROGRESS,
    IDC_SB_UPLOAD,
    IDC_SB_DOWNLOAD,
    IDC_SB_STOP,
    /* the Close button is IDCANCEL, so Esc does the same */
};

#define WM_SB_REPORT (WM_APP + 1)       /* show sb->report in a box */
#define WM_SB_SELCHANGED (WM_APP + 2)   /* coalesced list selection change */

#define SB_CHUNK 32768                  /* upload write size */
#define SB_UPLOAD_INFLIGHT 32           /* write requests in flight */
#define SB_MAX_PACKET (4U << 20)        /* sanity limit on SFTP packets */
#define SB_MAX_ENTRIES 100000           /* stop reading huge directories */
#define SB_MAX_LINKSTATS 2000           /* symlinks we resolve per listing */

#define SB_S_IFMT  0170000
#define SB_S_IFDIR 0040000
#define SB_S_IFLNK 0120000

static inline int sb_imax(int a, int b) { return a > b ? a : b; }
static inline int sb_imin(int a, int b) { return a < b ? a : b; }

typedef struct SbEntry {
    char *name;                 /* file name as the server sent it */
    wchar_t *wname;             /* the same, for display */
    struct fxp_attrs attrs;
    bool is_dir;                /* a directory, or a symlink to one */
    bool is_link;
} SbEntry;

typedef struct SbItem {         /* one file in a transfer batch */
    wchar_t *local;             /* full local path */
    char *remote;               /* full remote path */
    char *name;                 /* file name (UTF-8), for messages */
    uint64_t size;              /* expected size, or 0 if unknown */
} SbItem;

typedef struct SbIcon {
    wchar_t *key;               /* lower-case extension, or "/" (folder) */
    int index;                  /* in the system image list */
} SbIcon;

typedef enum {
    SBC_NONE,                   /* no channel */
    SBC_OPENING,                /* CHANNEL_OPEN sent */
    SBC_SUBSYSTEM,              /* asked for the "sftp" subsystem */
    SBC_INIT,                   /* sent FXP_INIT, awaiting FXP_VERSION */
    SBC_READY,                  /* SFTP session is up */
} SbConn;

typedef enum {
    SBOP_NONE,
    SBOP_REALPATH,              /* listing: canonicalise the path */
    SBOP_OPENDIR,               /* listing: open the directory */
    SBOP_READDIR,               /* listing: read its entries */
    SBOP_CLOSEDIR,              /* listing: close it */
    SBOP_LINKSTAT,              /* listing: see which symlinks are dirs */
    SBOP_XFER_OPEN,             /* transfer: open the remote file */
    SBOP_XFER_DATA,             /* transfer: xfer_* moving the data */
    SBOP_XFER_CLOSE,            /* transfer: close the remote file */
} SbOp;

typedef struct SftpBrowser {
    /* --- the SSH channel --- */
    Channel chan;
    Backend *backend;
    SshChannel *sc;             /* NULL when we have no channel */
    SbConn conn;
    bool failing;               /* closing because of an error */
    bool input_wanted;          /* the SSH layer is happy for us to send */
    size_t backlog;             /* unsent data after our last write */
    bufchain inbuf;             /* received data short of a whole packet */
    char *close_reason;         /* why the channel went away */

    /* --- directory listing in progress --- */
    SbOp op;
    char *list_path;
    bool list_fallback;         /* list the home directory if this fails */
    struct fxp_handle *dirh;
    char *list_error;
    SbEntry *newents;
    size_t nnew, newsize;
    size_t linkstats;           /* STATs outstanding */
    char *after_list_status;    /* status to show when the listing ends */

    /* --- the directory on show --- */
    char *cwd;                  /* NULL until the first listing */
    SbEntry *ents;
    size_t nents, entsize;

    /* --- transfer batch --- */
    bool batch;                 /* a batch is running */
    bool upload;
    SbItem *items;
    size_t nitems, cur;
    bool cancel;
    size_t nok, nfailed;
    strbuf *errors;             /* one line per failed file */
    uint64_t bytes_total, bytes_done;
    DWORD start_tick, last_tick;

    /* --- the file in progress --- */
    HANDLE lfile;               /* NULL when not open */
    wchar_t *partial;           /* download: the .part file */
    struct fxp_handle *fh;
    struct fxp_xfer *xfer;
    bool local_eof;
    char *file_error;           /* first error on this file */
    int inflight;               /* upload write requests outstanding */
    char *iobuf;

    /* --- user interface --- */
    HWND hwnd, w_up, w_refresh, w_path, w_list, w_status, w_progress,
        w_upload, w_download, w_stop, w_close;
    HWND focus;                 /* control to refocus on activation */
    HFONT font;
    bool font_is_stock;
    int dpi;
    bool mode_upload;           /* opened via Upload File... */
    bool populating;
    bool destroying;
    bool xfer_ui_shown;         /* progress bar and Cancel are showing */
    bool selchange_pending;     /* WM_SB_SELCHANGED is in the queue */
    char *title_host;           /* user@host, for the title */
    char *report;               /* text for WM_SB_REPORT */
    wchar_t *last_local_dir;
    SbIcon *icons;
    size_t nicons, iconsize;
} SftpBrowser;

static SftpBrowser *sb;
static int sb_mainchan_ctx;     /* context for the 'main channel gone'
                                 * callback; anything but sb itself */

/* Optional Windows functions, loaded at run time. */
DECL_WINDOWS_FUNCTION(static, UINT, GetDpiForWindow, (HWND));
DECL_WINDOWS_FUNCTION(static, BOOL, SystemParametersInfoForDpi,
                      (UINT, UINT, PVOID, UINT, UINT));
DECL_WINDOWS_FUNCTION(static, HRESULT, SetWindowTheme,
                      (HWND, LPCWSTR, LPCWSTR));
DECL_WINDOWS_FUNCTION(static, HRESULT, SHCreateItemFromParsingName,
                      (PCWSTR, IBindCtx *, REFIID, void **));

static void sb_load_functions(void)
{
    static bool done;
    HMODULE user32, uxtheme, shell32;

    if (done)
        return;
    done = true;
    user32 = GetModuleHandleW(L"user32.dll");
    GET_WINDOWS_FUNCTION_NO_TYPECHECK(user32, GetDpiForWindow);
    GET_WINDOWS_FUNCTION_NO_TYPECHECK(user32, SystemParametersInfoForDpi);
    uxtheme = load_system32_dll("uxtheme.dll");
    GET_WINDOWS_FUNCTION_NO_TYPECHECK(uxtheme, SetWindowTheme);
    shell32 = GetModuleHandleW(L"shell32.dll");
    GET_WINDOWS_FUNCTION_NO_TYPECHECK(shell32, SHCreateItemFromParsingName);
}

/* ----------------------------------------------------------------------
 * Small helpers.
 */

static wchar_t *sb_wide(const char *utf8)
{
    return dup_mb_to_wc(CP_UTF8, utf8);
}

static char *sb_utf8(const wchar_t *w)
{
    return dup_wc_to_mb(CP_UTF8, w, "?");
}

static void sb_set_text(HWND w, const char *utf8)
{
    wchar_t *ws = sb_wide(utf8);
    SetWindowTextW(w, ws);
    sfree(ws);
}

static char *sb_join(const char *dir, const char *name)
{
    size_t n = strlen(dir);
    if (n && dir[n - 1] == '/')
        return dupcat(dir, name);
    return dupcat(dir, "/", name);
}

static char *sb_parent(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (!slash)
        return dupstr(".");
    if (slash == path)
        return dupstr("/");
    return dupprintf("%.*s", (int)(slash - path), path);
}

static char *sb_size_str(uint64_t n)
{
    static const char *const units[] = { "KB", "MB", "GB", "TB", "PB" };
    double v = (double)n;
    int u = -1;

    if (n < 1024)
        return dupprintf("%u bytes", (unsigned)n);
    do {
        v /= 1024;
        u++;
    } while (v >= 1024 && u < (int)lenof(units) - 1);
    return dupprintf(v < 10 ? "%.1f %s" : "%.0f %s", v, units[u]);
}

static char *sb_time_str(unsigned long mtime)
{
    ULARGE_INTEGER t;
    FILETIME ft;
    SYSTEMTIME st, lt;

    t.QuadPart = (ULONGLONG)mtime * 10000000ULL + 116444736000000000ULL;
    ft.dwLowDateTime = t.LowPart;
    ft.dwHighDateTime = t.HighPart;
    if (!FileTimeToSystemTime(&ft, &st) ||
        !SystemTimeToTzSpecificLocalTime(NULL, &st, &lt))
        return dupstr("");
    return dupprintf("%04d-%02d-%02d %02d:%02d", lt.wYear, lt.wMonth,
                     lt.wDay, lt.wHour, lt.wMinute);
}

static char *sb_perms_str(const SbEntry *e)
{
    unsigned long p = e->attrs.permissions;
    char s[11];
    int i;

    if (!(e->attrs.flags & SSH_FILEXFER_ATTR_PERMISSIONS))
        return dupstr("");
    switch (p & SB_S_IFMT) {
      case SB_S_IFDIR: s[0] = 'd'; break;
      case SB_S_IFLNK: s[0] = 'l'; break;
      case 0100000:    s[0] = '-'; break;
      case 0020000:    s[0] = 'c'; break;
      case 0060000:    s[0] = 'b'; break;
      case 0010000:    s[0] = 'p'; break;
      case 0140000:    s[0] = 's'; break;
      default:         s[0] = '?'; break;
    }
    for (i = 0; i < 9; i++)
        s[1 + i] = (p & (0400 >> i)) ? "rwxrwxrwx"[i] : '-';
    if (p & 04000) s[3] = (p & 0100) ? 's' : 'S';
    if (p & 02000) s[6] = (p & 0010) ? 's' : 'S';
    if (p & 01000) s[9] = (p & 0001) ? 't' : 'T';
    s[10] = '\0';
    return dupstr(s);
}

/* A local file name for a remote one: replace what Windows forbids. */
static wchar_t *sb_local_name(const wchar_t *remote)
{
    wchar_t *s = dupwcs(remote), *p;
    size_t n;

    for (p = s; *p; p++)
        if (*p < 32 || wcschr(L"<>:\"/\\|?*", *p))
            *p = L'_';
    for (n = wcslen(s); n > 0 && (s[n - 1] == L'.' || s[n - 1] == L' ');
         n--)
        s[n - 1] = L'_';
    if (!*s) {
        sfree(s);
        s = dupwcs(L"download");
    }
    return s;
}

static const wchar_t *sb_basename_w(const wchar_t *path)
{
    const wchar_t *p, *base = path;
    for (p = path; *p; p++)
        if (*p == L'\\' || *p == L'/')
            base = p + 1;
    return base;
}

static void sb_remember_local_dir(const wchar_t *file)
{
    const wchar_t *base = sb_basename_w(file);
    sfree(sb->last_local_dir);
    sb->last_local_dir = snewn(base - file + 1, wchar_t);
    memcpy(sb->last_local_dir, file, (base - file) * sizeof(wchar_t));
    sb->last_local_dir[base - file] = L'\0';
}

static void sb_free_handle(struct fxp_handle *h)
{
    if (h) {
        sfree(h->hstring);
        sfree(h);
    }
}

static void sb_free_entries(SbEntry **ents, size_t *n, size_t *size)
{
    size_t i;
    for (i = 0; i < *n; i++) {
        sfree((*ents)[i].name);
        sfree((*ents)[i].wname);
    }
    sfree(*ents);
    *ents = NULL;
    *n = *size = 0;
}

static void sb_free_items(void)
{
    size_t i;
    for (i = 0; i < sb->nitems; i++) {
        sfree(sb->items[i].local);
        sfree(sb->items[i].remote);
        sfree(sb->items[i].name);
    }
    sfree(sb->items);
    sb->items = NULL;
    sb->nitems = sb->cur = 0;
}

static bool sb_is_listing(SbOp op)
{
    return op >= SBOP_REALPATH && op <= SBOP_LINKSTAT;
}

static void sb_status(const char *fmt, ...) PRINTF_LIKE(1, 2);
static void sb_status(const char *fmt, ...)
{
    va_list ap;
    char *s;

    if (!sb->hwnd || sb->destroying)
        return;
    va_start(ap, fmt);
    s = dupvprintf(fmt, ap);
    va_end(ap);
    sb_set_text(sb->w_status, s);
    sfree(s);
}

static void sb_update_ui(void);
static void sb_list_start(const char *path, bool fallback);
static void sb_batch_next(void);

/* ----------------------------------------------------------------------
 * The SSH channel.
 */

/* sftp.c sends every packet through here. */
bool sftp_senddata(const char *data, size_t len)
{
    if (!sb || !sb->sc || sb->failing)
        return false;
    sb->backlog = sshfwd_write(sb->sc, data, len);
    return true;
}

size_t sftp_sendbuffer(void)
{
    return (sb && sb->sc) ? sb->backlog : 0;
}

/* Only sftp.c's blocking sftp_recv() and fxp_init() use this, and we
 * never call them: packets are fed in from sbchan_send instead. */
bool sftp_recvdata(char *buf, size_t len)
{
    return false;
}

static void sb_close_cb(void *ctx)
{
    if (sb && sb->sc) {
        char *why = sb->failing && sb->close_reason ?
            dupstr(sb->close_reason) : NULL;
        sshfwd_initiate_close(sb->sc, why);
        sfree(why);
    }
}

/* Give up on the SFTP session (from anywhere, including callbacks). */
static void sb_fail(const char *fmt, ...) PRINTF_LIKE(1, 2);
static void sb_fail(const char *fmt, ...)
{
    if (!sb->close_reason) {
        va_list ap;
        va_start(ap, fmt);
        sb->close_reason = dupvprintf(fmt, ap);
        va_end(ap);
    }
    if (!sb->failing && sb->sc) {
        sb->failing = true;
        queue_toplevel_callback(sb_close_cb, sb);
    }
}

/* Drop whatever operation was in progress (the channel has gone). */
static void sb_abort_op(void)
{
    sb_free_handle(sb->dirh);
    sb->dirh = NULL;
    sb_free_entries(&sb->newents, &sb->nnew, &sb->newsize);
    sfree(sb->list_path);
    sb->list_path = NULL;
    sfree(sb->list_error);
    sb->list_error = NULL;
    sb->linkstats = 0;

    if (sb->xfer) {
        xfer_cleanup(sb->xfer);
        sb->xfer = NULL;
    }
    sb_free_handle(sb->fh);
    sb->fh = NULL;
    if (sb->lfile) {
        CloseHandle(sb->lfile);
        sb->lfile = NULL;
    }
    if (sb->partial) {
        DeleteFileW(sb->partial);
        sfree(sb->partial);
        sb->partial = NULL;
    }
    sfree(sb->file_error);
    sb->file_error = NULL;
    sb_free_items();
    if (sb->errors) {
        strbuf_free(sb->errors);
        sb->errors = NULL;
    }
    sb->batch = false;
    sb->op = SBOP_NONE;
}

/* The SSH layer has finished with our channel. */
static void sb_detach(void)
{
    bool was_batch = sb->batch;
    const char *why;

    sb->sc = NULL;
    sb->conn = SBC_NONE;
    sb->failing = false;
    bufchain_clear(&sb->inbuf);
    delete_callbacks_for_context(sb);
    sb_abort_op();
    sftp_cleanup_request();

    why = sb->close_reason ? sb->close_reason :
        "The SFTP session has closed.";
    if (was_batch)
        sb_status("Transfer stopped. %s", why);
    else if (sftpbrowser_available(sb->backend))
        sb_status("%s Click Refresh to reconnect.", why);
    else
        sb_status("%s", why);
    sfree(sb->close_reason);
    sb->close_reason = NULL;
    sb_update_ui();
}

static void sbchan_free(Channel *chan)
{
    if (sb && &sb->chan == chan)
        sb_detach();
}

static void sbchan_open_confirmation(Channel *chan)
{
    sb->conn = SBC_SUBSYSTEM;
    if (!sshfwd_start_subsystem(sb->sc, true, "sftp"))
        sb_fail("This connection can't run SFTP.");
}

static void sbchan_open_failed(Channel *chan, const char *error_text)
{
    if (!sb->close_reason)
        sb->close_reason = dupprintf(
            "The server refused a file transfer channel: %s", error_text);
    /* the SSH layer frees the channel next, which calls sb_detach */
}

static void sbchan_request_response(Channel *chan, bool success)
{
    struct sftp_packet *pkt;

    if (sb->conn != SBC_SUBSYSTEM)
        return;
    if (!success) {
        sb_fail("The server refused to start SFTP (its \"sftp\" "
                "subsystem may be disabled).");
        return;
    }
    pkt = sftp_pkt_init(SSH_FXP_INIT);
    put_uint32(pkt, SFTP_PROTO_VERSION);
    sftp_send_prepare(pkt);
    sftp_senddata(pkt->data, pkt->length);
    sftp_pkt_free(pkt);
    sb->conn = SBC_INIT;
}

static void sb_got_packet(struct sftp_packet *pkt);

static size_t sbchan_send(Channel *chan, bool is_stderr,
                          const void *buf, size_t len)
{
    if (is_stderr || !sb->sc)
        return 0;                      /* sftp-server's stderr: ignore */

    bufchain_add(&sb->inbuf, buf, len);
    while (sb->sc && !sb->failing) {
        unsigned char lenbuf[4];
        size_t avail = bufchain_size(&sb->inbuf);
        unsigned pktlen;
        struct sftp_packet *pkt;

        if (avail < 4)
            break;
        bufchain_fetch(&sb->inbuf, lenbuf, 4);
        pktlen = GET_32BIT_MSB_FIRST(lenbuf);
        if (pktlen == 0 || pktlen > SB_MAX_PACKET) {
            bufchain_clear(&sb->inbuf);
            sb_fail("The server sent a malformed SFTP packet.");
            break;
        }
        if (avail - 4 < pktlen)
            break;
        bufchain_consume(&sb->inbuf, 4);
        pkt = sftp_recv_prepare(pktlen);
        bufchain_fetch_consume(&sb->inbuf, pkt->data, pktlen);
        if (!sftp_recv_finish(pkt)) {
            sftp_pkt_free(pkt);
            sb_fail("The server sent a malformed SFTP packet.");
            break;
        }
        sb_got_packet(pkt);
    }
    return 0;                          /* we never hold on to data */
}

static void sbchan_send_eof(Channel *chan)
{
    if (!sb->close_reason)
        sb->close_reason = dupstr("The server closed the SFTP session.");
    /* sbchan_want_close now says yes, so the SSH layer closes it */
}

static void sb_pump_cb(void *ctx);

static void sbchan_set_input_wanted(Channel *chan, bool wanted)
{
    sb->input_wanted = wanted;
    if (wanted) {
        sb->backlog = 0;
        /* Not directly: this can be called from inside our own
         * sshfwd_write(). */
        queue_toplevel_callback(sb_pump_cb, sb);
    }
}

static char *sbchan_log_close_msg(Channel *chan)
{
    return dupstr("SFTP file transfer channel closed");
}

static bool sbchan_want_close(Channel *chan, bool sent_eof, bool rcvd_eof)
{
    return rcvd_eof;
}

static const ChannelVtable sbchan_vt = {
    .free = sbchan_free,
    .open_confirmation = sbchan_open_confirmation,
    .open_failed = sbchan_open_failed,
    .send = sbchan_send,
    .send_eof = sbchan_send_eof,
    .set_input_wanted = sbchan_set_input_wanted,
    .log_close_msg = sbchan_log_close_msg,
    .want_close = sbchan_want_close,
    .rcvd_exit_status = chan_no_exit_status,
    .rcvd_exit_signal = chan_no_exit_signal,
    .rcvd_exit_signal_numeric = chan_no_exit_signal_numeric,
    .run_shell = chan_no_run_shell,
    .run_command = chan_no_run_command,
    .run_subsystem = chan_no_run_subsystem,
    .enable_x11_forwarding = chan_no_enable_x11_forwarding,
    .enable_agent_forwarding = chan_no_enable_agent_forwarding,
    .allocate_pty = chan_no_allocate_pty,
    .set_env = chan_no_set_env,
    .send_break = chan_no_send_break,
    .send_signal = chan_no_send_signal,
    .change_window_size = chan_no_change_window_size,
    .request_response = sbchan_request_response,
};

/* The terminal's own session channel has gone (e.g. the shell
 * exited): close ours too, or it would keep the connection open. */
static void sb_mainchan_gone(void *ctx)
{
    if (sb && sb->sc) {
        if (!sb->close_reason)
            sb->close_reason = dupstr("The terminal session has ended.");
        sshfwd_initiate_close(sb->sc, NULL);
    }
}

static void sb_connect(void)
{
    if (sb->sc)
        return;
    if (!sftpbrowser_available(sb->backend)) {
        sb_status("Not connected. File transfer needs a logged-in SSH "
                  "session.");
        sb_update_ui();
        return;
    }
    sb->chan.vt = &sbchan_vt;
    sb->chan.initial_fixed_window_size = 0;
    sb->input_wanted = true;
    sb->backlog = 0;
    sb->failing = false;
    sfree(sb->close_reason);
    sb->close_reason = NULL;
    sb->sc = ssh_extra_session_open(sb->backend, &sb->chan,
                                    sb_mainchan_gone, &sb_mainchan_ctx);
    if (!sb->sc) {
        sb_status("Could not open a file transfer channel.");
    } else {
        sb->conn = SBC_OPENING;
        sb_status("Starting SFTP...");
    }
    sb_update_ui();
}

/* ----------------------------------------------------------------------
 * Directory listings.
 */

static void sb_list_cleanup(void)
{
    sb_free_handle(sb->dirh);
    sb->dirh = NULL;
    sb_free_entries(&sb->newents, &sb->nnew, &sb->newsize);
    sfree(sb->list_error);
    sb->list_error = NULL;
    sb->linkstats = 0;
}

static void sb_list_failed(const char *error)
{
    char *msg = dupprintf("Can't open %s: %s", sb->list_path, error);
    bool fallback = sb->list_fallback;

    sb_list_cleanup();
    sfree(sb->list_path);
    sb->list_path = NULL;
    sb->op = SBOP_NONE;
    if (fallback) {
        /* e.g. the folder we were showing before a reconnect is gone */
        sfree(sb->after_list_status);
        sb->after_list_status = msg;
        sb_list_start(".", false);
        return;
    }
    sb_status("%s", msg);
    sfree(msg);
    if (sb->cwd)
        sb_set_text(sb->w_path, sb->cwd);
    sb_update_ui();
}

static void sb_list_start(const char *path, bool fallback)
{
    if (sb->conn != SBC_READY || sb->failing || sb->op != SBOP_NONE)
        return;
    sfree(sb->list_path);
    sb->list_path = dupstr(path);
    sb->list_fallback = fallback;
    sftp_register(fxp_realpath_send(path));
    sb->op = SBOP_REALPATH;
    sb_status("Opening %s...", path);
    sb_update_ui();
}

static int sb_entry_cmp(const void *av, const void *bv)
{
    const SbEntry *a = (const SbEntry *)av, *b = (const SbEntry *)bv;
    int c;

    if (a->is_dir != b->is_dir)
        return a->is_dir ? -1 : +1;
    c = lstrcmpiW(a->wname, b->wname);
    return c ? c : strcmp(a->name, b->name);
}

static int sb_icon_index(const wchar_t *key, const wchar_t *probe,
                         DWORD attrs)
{
    SHFILEINFOW sfi;
    size_t i;

    for (i = 0; i < sb->nicons; i++)
        if (!wcscmp(sb->icons[i].key, key))
            return sb->icons[i].index;
    memset(&sfi, 0, sizeof(sfi));
    SHGetFileInfoW(probe, attrs, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX |
                   SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    sgrowarray(sb->icons, sb->iconsize, sb->nicons);
    sb->icons[sb->nicons].key = dupwcs(key);
    sb->icons[sb->nicons].index = sfi.iIcon;
    return sb->icons[sb->nicons++].index;
}

static int sb_entry_icon(const SbEntry *e)
{
    const wchar_t *dot;
    wchar_t ext[24], probe[32];
    size_t i;

    if (!e || e->is_dir)
        return sb_icon_index(L"/", L"folder", FILE_ATTRIBUTE_DIRECTORY);
    dot = wcsrchr(e->wname, L'.');
    if (!dot || dot == e->wname || wcslen(dot) >= lenof(ext))
        dot = L"";
    for (i = 0; dot[i]; i++)
        ext[i] = towlower(dot[i]);
    ext[i] = L'\0';
    wcscpy(probe, L"file");
    wcscat(probe, ext);
    return sb_icon_index(ext, probe, FILE_ATTRIBUTE_NORMAL);
}

static void sb_set_subitem(int row, int col, const char *utf8)
{
    LVITEMW it;
    wchar_t *ws = sb_wide(utf8);

    memset(&it, 0, sizeof(it));
    it.iSubItem = col;
    it.pszText = ws;
    SendMessageW(sb->w_list, LVM_SETITEMTEXTW, row, (LPARAM)&it);
    sfree(ws);
}

static void sb_populate_list(void)
{
    HWND lv = sb->w_list;
    LVITEMW it;
    int row = 0;
    size_t i;

    sb->populating = true;
    SendMessageW(lv, WM_SETREDRAW, FALSE, 0);
    SendMessageW(lv, LVM_DELETEALLITEMS, 0, 0);

    if (strcmp(sb->cwd, "/")) {
        memset(&it, 0, sizeof(it));
        it.mask = LVIF_TEXT | LVIF_IMAGE | LVIF_PARAM;
        it.iItem = row++;
        it.pszText = L"..";
        it.iImage = sb_entry_icon(NULL);
        it.lParam = -1;
        SendMessageW(lv, LVM_INSERTITEMW, 0, (LPARAM)&it);
    }

    for (i = 0; i < sb->nents; i++) {
        const SbEntry *e = &sb->ents[i];
        char *s;

        memset(&it, 0, sizeof(it));
        it.mask = LVIF_TEXT | LVIF_IMAGE | LVIF_PARAM;
        it.iItem = row;
        it.pszText = e->wname;
        it.iImage = sb_entry_icon(e);
        it.lParam = (LPARAM)i;
        if (SendMessageW(lv, LVM_INSERTITEMW, 0, (LPARAM)&it) < 0)
            continue;
        if (!e->is_dir && (e->attrs.flags & SSH_FILEXFER_ATTR_SIZE)) {
            s = sb_size_str(e->attrs.size);
            sb_set_subitem(row, 1, s);
            sfree(s);
        }
        if (e->attrs.flags & SSH_FILEXFER_ATTR_ACMODTIME) {
            s = sb_time_str(e->attrs.mtime);
            sb_set_subitem(row, 2, s);
            sfree(s);
        }
        s = sb_perms_str(e);
        sb_set_subitem(row, 3, s);
        sfree(s);
        row++;
    }

    if (row > 0) {
        memset(&it, 0, sizeof(it));
        it.stateMask = it.state = LVIS_FOCUSED;
        SendMessageW(lv, LVM_SETITEMSTATE, 0, (LPARAM)&it);
        SendMessageW(lv, LVM_ENSUREVISIBLE, 0, FALSE);
    }
    SendMessageW(lv, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(lv, NULL, TRUE);
    sb->populating = false;
}

static void sb_list_finished(void)
{
    sb_free_entries(&sb->ents, &sb->nents, &sb->entsize);
    sb->ents = sb->newents;
    sb->nents = sb->nnew;
    sb->entsize = sb->newsize;
    sb->newents = NULL;
    sb->nnew = sb->newsize = 0;
    sfree(sb->cwd);
    sb->cwd = sb->list_path;
    sb->list_path = NULL;
    sb->op = SBOP_NONE;

    qsort(sb->ents, sb->nents, sizeof(*sb->ents), sb_entry_cmp);
    if (sb->hwnd && !sb->destroying) {
        sb_populate_list();
        sb_set_text(sb->w_path, sb->cwd);
        if (sb->after_list_status) {
            sb_status("%s", sb->after_list_status);
        } else {
            sb_status("%u item%s. %s", (unsigned)sb->nents,
                      sb->nents == 1 ? "" : "s", sb->mode_upload ?
                      "Open the folder to upload into, then click "
                      "Upload Files (or drop files here)." :
                      "Select files, then click Download.");
        }
    }
    sfree(sb->after_list_status);
    sb->after_list_status = NULL;
    sb_update_ui();
}

static void sb_got_realpath(struct sftp_packet *pkt,
                            struct sftp_request *req)
{
    char *real = fxp_realpath_recv(pkt, req);
    if (!real) {
        sb_list_failed(fxp_error());
        return;
    }
    sfree(sb->list_path);
    sb->list_path = real;
    sftp_register(fxp_opendir_send(real));
    sb->op = SBOP_OPENDIR;
}

static void sb_got_opendir(struct sftp_packet *pkt,
                           struct sftp_request *req)
{
    sb->dirh = fxp_opendir_recv(pkt, req);
    if (!sb->dirh) {
        sb_list_failed(fxp_error());
        return;
    }
    sb_free_entries(&sb->newents, &sb->nnew, &sb->newsize);
    sftp_register(fxp_readdir_send(sb->dirh));
    sb->op = SBOP_READDIR;
}

static void sb_got_readdir(struct sftp_packet *pkt,
                           struct sftp_request *req)
{
    struct fxp_names *names = fxp_readdir_recv(pkt, req);
    int i;

    if (!names || names->nnames == 0 || sb->nnew >= SB_MAX_ENTRIES) {
        if (!names && fxp_error_type() != SSH_FX_EOF)
            sb->list_error = dupstr(fxp_error());
        if (names)
            fxp_free_names(names);
        sftp_register(fxp_close_send(sb->dirh));  /* frees dirh */
        sb->dirh = NULL;
        sb->op = SBOP_CLOSEDIR;
        return;
    }

    for (i = 0; i < names->nnames; i++) {
        struct fxp_name *n = &names->names[i];
        unsigned long type = 0;
        SbEntry *e;

        if (!strcmp(n->filename, ".") || !strcmp(n->filename, "..") ||
            strchr(n->filename, '/'))
            continue;
        if (n->attrs.flags & SSH_FILEXFER_ATTR_PERMISSIONS)
            type = n->attrs.permissions & SB_S_IFMT;
        else if (n->longname && n->longname[0] == 'd')
            type = SB_S_IFDIR;
        else if (n->longname && n->longname[0] == 'l')
            type = SB_S_IFLNK;

        sgrowarray(sb->newents, sb->newsize, sb->nnew);
        e = &sb->newents[sb->nnew++];
        e->name = dupstr(n->filename);
        e->wname = sb_wide(n->filename);
        e->attrs = n->attrs;
        e->is_dir = (type == SB_S_IFDIR);
        e->is_link = (type == SB_S_IFLNK);
    }
    fxp_free_names(names);
    sftp_register(fxp_readdir_send(sb->dirh));
}

static void sb_got_closedir(struct sftp_packet *pkt,
                            struct sftp_request *req)
{
    size_t i;

    fxp_close_recv(pkt, req);
    if (sb->list_error) {
        char *err = sb->list_error;
        sb->list_error = NULL;
        sb_list_failed(err);
        sfree(err);
        return;
    }

    /* Find out which symlinks point at directories. */
    sb->linkstats = 0;
    for (i = 0; i < sb->nnew && sb->linkstats < SB_MAX_LINKSTATS; i++) {
        if (sb->newents[i].is_link) {
            char *path = sb_join(sb->list_path, sb->newents[i].name);
            struct sftp_request *sreq = fxp_stat_send(path);
            sfree(path);
            fxp_set_userdata(sreq, (void *)(uintptr_t)(i + 1));
            sftp_register(sreq);
            sb->linkstats++;
        }
    }
    if (sb->linkstats) {
        sb->op = SBOP_LINKSTAT;
        return;
    }
    sb_list_finished();
}

static void sb_got_linkstat(struct sftp_packet *pkt,
                            struct sftp_request *req)
{
    size_t idx = (uintptr_t)fxp_get_userdata(req) - 1;
    struct fxp_attrs a;

    if (fxp_stat_recv(pkt, req, &a) && idx < sb->nnew) {
        SbEntry *e = &sb->newents[idx];
        if (a.flags & SSH_FILEXFER_ATTR_PERMISSIONS)
            e->is_dir = (a.permissions & SB_S_IFMT) == SB_S_IFDIR;
        if (!e->is_dir && (a.flags & SSH_FILEXFER_ATTR_SIZE)) {
            e->attrs.size = a.size;     /* the target's size */
            e->attrs.flags |= SSH_FILEXFER_ATTR_SIZE;
        }
    }
    if (sb->linkstats && --sb->linkstats == 0)
        sb_list_finished();
}

/* ----------------------------------------------------------------------
 * File transfers.
 */

static void sb_progress(bool force)
{
    DWORD now = GetTickCount();
    char *done, *total, *rate = NULL;
    double secs;

    if (!sb->hwnd || sb->destroying || !sb->batch)
        return;
    if (!force && now - sb->last_tick < 150)
        return;
    sb->last_tick = now;

    if (sb->bytes_total) {
        uint64_t pos = sb->bytes_done >= sb->bytes_total ? 1000 :
            sb->bytes_done * 1000 / sb->bytes_total;
        SendMessageW(sb->w_progress, PBM_SETPOS, (WPARAM)pos, 0);
    }
    if (sb->cancel) {
        sb_status("Cancelling...");
        return;
    }

    done = sb_size_str(sb->bytes_done);
    total = sb_size_str(sb->bytes_total);
    secs = (now - sb->start_tick) / 1000.0;
    if (secs >= 1.0) {
        char *r = sb_size_str((uint64_t)(sb->bytes_done / secs));
        rate = dupprintf(", %s/s", r);
        sfree(r);
    }
    if (sb->nitems > 1)
        sb_status("%s %s (%u of %u): %s of %s%s",
                  sb->upload ? "Uploading" : "Downloading",
                  sb->items[sb->cur].name, (unsigned)sb->cur + 1,
                  (unsigned)sb->nitems, done, total, rate ? rate : "");
    else
        sb_status("%s %s: %s of %s%s",
                  sb->upload ? "Uploading" : "Downloading",
                  sb->items[sb->cur].name, done, total, rate ? rate : "");
    sfree(done);
    sfree(total);
    sfree(rate);
}

static void sb_file_error(const char *fmt, ...) PRINTF_LIKE(1, 2);
static void sb_file_error(const char *fmt, ...)
{
    if (!sb->file_error) {
        va_list ap;
        va_start(ap, fmt);
        sb->file_error = dupvprintf(fmt, ap);
        va_end(ap);
    }
}

/* Record one failed file in the batch report. */
static void sb_record_failure(const char *name, const char *error)
{
    if (!sb->errors)
        sb->errors = strbuf_new();
    put_fmt(sb->errors, "%s: %s\n", name, error);
    sb->nfailed++;
}

static void sb_batch_finish(void)
{
    char *size, *summary;
    double secs = (GetTickCount() - sb->start_tick) / 1000.0;
    bool upload = sb->upload;

    size = sb_size_str(sb->bytes_done);
    if (sb->cancel)
        summary = dupprintf("Transfer cancelled after %u of %u file%s.",
                            (unsigned)sb->nok, (unsigned)sb->nitems,
                            sb->nitems == 1 ? "" : "s");
    else if (sb->nfailed)
        summary = dupprintf("%u of %u file%s failed to %s.",
                            (unsigned)sb->nfailed, (unsigned)sb->nitems,
                            sb->nitems == 1 ? "" : "s",
                            upload ? "upload" : "download");
    else if (sb->nok == 1)
        summary = dupprintf("%s %s (%s) in %.1f s.",
                            upload ? "Uploaded" : "Downloaded",
                            sb->items[0].name, size, secs);
    else
        summary = dupprintf("%s %u files (%s) in %.1f s.",
                            upload ? "Uploaded" : "Downloaded",
                            (unsigned)sb->nok, size, secs);
    sfree(size);

    if (sb->errors && !sb->cancel) {
        sfree(sb->report);
        sb->report = dupprintf("%s\n\n%s", summary, sb->errors->s);
        if (sb->hwnd && !sb->destroying)
            PostMessageW(sb->hwnd, WM_SB_REPORT, 0, 0);
    }
    if (sb->errors) {
        strbuf_free(sb->errors);
        sb->errors = NULL;
    }
    sb_free_items();
    sb->batch = false;
    sb->cancel = false;
    sb->op = SBOP_NONE;

    if (upload && sb->cwd) {
        /* show the new files, keeping the summary on the status line */
        sfree(sb->after_list_status);
        sb->after_list_status = summary;
        sb_update_ui();
        sb_list_start(sb->cwd, false);
    } else {
        sb_status("%s", summary);
        sfree(summary);
        sb_update_ui();
    }
}

/* The current file is finished with (successfully or not). */
static void sb_file_finish(void)
{
    SbItem *it = &sb->items[sb->cur];

    if (sb->lfile) {
        CloseHandle(sb->lfile);
        sb->lfile = NULL;
    }
    if (sb->partial) {
        if (!sb->file_error && !sb->cancel &&
            !MoveFileExW(sb->partial, it->local, MOVEFILE_REPLACE_EXISTING))
            sb_file_error("can't replace the local file: %s",
                          win_strerror(GetLastError()));
        if (sb->file_error || sb->cancel)
            DeleteFileW(sb->partial);
        sfree(sb->partial);
        sb->partial = NULL;
    }
    if (sb->file_error)
        sb_record_failure(it->name, sb->file_error);
    else if (!sb->cancel)
        sb->nok++;
    sfree(sb->file_error);
    sb->file_error = NULL;
    sb->cur++;
    sb->op = SBOP_NONE;
    sb_batch_next();
}

static void sb_file_close_remote(void)
{
    sftp_register(fxp_close_send(sb->fh));      /* frees fh */
    sb->fh = NULL;
    sb->op = SBOP_XFER_CLOSE;
}

static void sb_xfer_finished(void)
{
    xfer_cleanup(sb->xfer);
    sb->xfer = NULL;
    sb_file_close_remote();
}

static void sb_upload_pump(void)
{
    if (!sb || sb->op != SBOP_XFER_DATA || !sb->upload || !sb->xfer)
        return;

    while (!sb->local_eof && !sb->file_error && !sb->cancel &&
           !sb->failing && sb->sc && sb->input_wanted &&
           sb->backlog == 0 && sb->inflight < SB_UPLOAD_INFLIGHT) {
        DWORD got = 0;
        if (!ReadFile(sb->lfile, sb->iobuf, SB_CHUNK, &got, NULL)) {
            sb_file_error("can't read the local file: %s",
                          win_strerror(GetLastError()));
            break;
        }
        if (got == 0) {
            sb->local_eof = true;
            break;
        }
        xfer_upload_data(sb->xfer, sb->iobuf, got);
        sb->inflight++;
        sb->bytes_done += got;
    }

    if ((sb->local_eof || sb->file_error || sb->cancel) &&
        xfer_done(sb->xfer))
        sb_xfer_finished();
    else
        sb_progress(false);
}

static void sb_pump_cb(void *ctx)
{
    sb_upload_pump();
}

static void sb_upload_packet(struct sftp_packet *pkt)
{
    int ret = xfer_upload_gotpkt(sb->xfer, pkt);

    if (ret == INT_MIN) {
        sftp_pkt_free(pkt);
        sb_fail("Unexpected SFTP reply during upload (%s).", fxp_error());
        return;
    }
    sb->inflight--;
    if (ret < 0)
        sb_file_error("%s", fxp_error());
    sb_upload_pump();
}

static void sb_download_packet(struct sftp_packet *pkt)
{
    int ret = xfer_download_gotpkt(sb->xfer, pkt);
    void *vbuf;
    int len;

    if (ret == INT_MIN) {
        sftp_pkt_free(pkt);
        sb_fail("Unexpected SFTP reply during download (%s).",
                fxp_error());
        return;
    }
    if (ret < 0)
        sb_file_error("%s", fxp_error());

    while (xfer_download_data(sb->xfer, &vbuf, &len)) {
        if (!sb->file_error && !sb->cancel && len > 0) {
            DWORD written = 0;
            if (!WriteFile(sb->lfile, vbuf, len, &written, NULL) ||
                written != (DWORD)len) {
                sb_file_error("can't write the local file: %s",
                              win_strerror(GetLastError()));
                xfer_set_error(sb->xfer);
            } else {
                sb->bytes_done += len;
            }
        }
        sfree(vbuf);
    }
    if (!sb->file_error && !sb->cancel)
        xfer_download_queue(sb->xfer);

    if (xfer_done(sb->xfer))
        sb_xfer_finished();
    else
        sb_progress(false);
}

static void sb_got_xfer_open(struct sftp_packet *pkt,
                             struct sftp_request *req)
{
    SbItem *it = &sb->items[sb->cur];

    sb->fh = fxp_open_recv(pkt, req);
    if (!sb->fh) {
        sb_file_error("%s", fxp_error());
        sb_file_finish();
        return;
    }
    if (sb->cancel) {
        sb_file_close_remote();
        return;
    }

    if (!sb->upload) {
        /* Download into <name>.part; renamed over the target when
         * complete (sb_file_finish). */
        sb->partial = dupwcscat(it->local, L".part");
        sb->lfile = CreateFileW(sb->partial, GENERIC_WRITE, FILE_SHARE_READ,
                                NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL |
                                FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (sb->lfile == INVALID_HANDLE_VALUE) {
            sb->lfile = NULL;
            sb_file_error("can't create the local file: %s",
                          win_strerror(GetLastError()));
            sfree(sb->partial);
            sb->partial = NULL;
            sb_file_close_remote();
            return;
        }
        sb->op = SBOP_XFER_DATA;
        sb->xfer = xfer_download_init(sb->fh, 0);
    } else {
        sb->op = SBOP_XFER_DATA;
        sb->xfer = xfer_upload_init(sb->fh, 0);
        sb_upload_pump();
    }
}

static void sb_got_xfer_close(struct sftp_packet *pkt,
                              struct sftp_request *req)
{
    if (!fxp_close_recv(pkt, req) && sb->upload && !sb->cancel)
        sb_file_error("closing the remote file failed: %s", fxp_error());
    sb_file_finish();
}

/* Start the next file in the batch, or finish. */
static void sb_batch_next(void)
{
    while (sb->cur < sb->nitems && !sb->cancel && !sb->failing) {
        SbItem *it = &sb->items[sb->cur];

        sb->local_eof = false;
        sb->inflight = 0;
        if (sb->upload) {
            sb->lfile = CreateFileW(it->local, GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    NULL, OPEN_EXISTING,
                                    FILE_FLAG_SEQUENTIAL_SCAN, NULL);
            if (sb->lfile == INVALID_HANDLE_VALUE) {
                sb->lfile = NULL;
                sb_record_failure(it->name, win_strerror(GetLastError()));
                sb->cur++;
                continue;
            }
            sftp_register(fxp_open_send(
                it->remote, SSH_FXF_WRITE | SSH_FXF_CREAT | SSH_FXF_TRUNC,
                NULL));
        } else {
            sftp_register(fxp_open_send(it->remote, SSH_FXF_READ, NULL));
        }
        sb->op = SBOP_XFER_OPEN;
        sb_progress(true);
        return;
    }
    sb_batch_finish();
}

/* Takes ownership of items. */
static void sb_batch_start(bool upload, SbItem *items, size_t n)
{
    size_t i;

    if (!n) {
        sfree(items);
        return;
    }
    sb->batch = true;
    sb->upload = upload;
    sb->items = items;
    sb->nitems = n;
    sb->cur = 0;
    sb->cancel = false;
    sb->nok = sb->nfailed = 0;
    sb->bytes_total = sb->bytes_done = 0;
    for (i = 0; i < n; i++)
        sb->bytes_total += items[i].size;
    sb->start_tick = GetTickCount();
    sb->last_tick = 0;
    if (!sb->iobuf)
        sb->iobuf = snewn(SB_CHUNK, char);
    SendMessageW(sb->w_progress, PBM_SETRANGE32, 0, 1000);
    SendMessageW(sb->w_progress, PBM_SETPOS, 0, 0);
    sb_update_ui();
    sb_batch_next();
    sb_update_ui();
}

static void sb_cancel_transfer(void)
{
    if (!sb->batch || sb->cancel)
        return;
    sb->cancel = true;
    if (sb->xfer && !sb->upload)
        xfer_set_error(sb->xfer);
    sb_status("Cancelling...");
    sb_update_ui();
    sb_upload_pump();                  /* an idle upload can finish now */
}

/* ----------------------------------------------------------------------
 * Packet dispatch.
 */

static void sb_got_packet(struct sftp_packet *pkt)
{
    struct sftp_request *req;

    if (sb->conn == SBC_INIT) {
        unsigned long version;
        bool ok;

        ok = (pkt->type == SSH_FXP_VERSION);
        version = ok ? get_uint32(pkt) : 0;
        ok = ok && !get_err(pkt) && version <= SFTP_PROTO_VERSION;
        sftp_pkt_free(pkt);
        if (!ok) {
            sb_fail("The server's SFTP subsystem didn't start properly.");
            return;
        }
        sb->conn = SBC_READY;
        if (sb->cwd) {
            char *path = dupstr(sb->cwd);
            sb_list_start(path, true);
            sfree(path);
        } else {
            sb_list_start(".", false);
        }
        return;
    }
    if (sb->conn != SBC_READY) {
        sftp_pkt_free(pkt);
        return;
    }

    if (sb->op == SBOP_XFER_DATA && sb->xfer) {
        if (sb->upload)
            sb_upload_packet(pkt);
        else
            sb_download_packet(pkt);
        return;
    }

    req = sftp_find_request(pkt);
    if (!req) {
        sftp_pkt_free(pkt);
        sb_fail("Unexpected SFTP reply (%s).", fxp_error());
        return;
    }
    switch (sb->op) {
      case SBOP_REALPATH:   sb_got_realpath(pkt, req); break;
      case SBOP_OPENDIR:    sb_got_opendir(pkt, req); break;
      case SBOP_READDIR:    sb_got_readdir(pkt, req); break;
      case SBOP_CLOSEDIR:   sb_got_closedir(pkt, req); break;
      case SBOP_LINKSTAT:   sb_got_linkstat(pkt, req); break;
      case SBOP_XFER_OPEN:  sb_got_xfer_open(pkt, req); break;
      case SBOP_XFER_CLOSE: sb_got_xfer_close(pkt, req); break;
      default:
        sfree(req);
        sftp_pkt_free(pkt);
        sb_fail("Unexpected SFTP reply.");
        break;
    }
}

/* ----------------------------------------------------------------------
 * User actions.
 */

static bool sb_idle(void)
{
    return sb->conn == SBC_READY && !sb->failing && sb->op == SBOP_NONE &&
        !sb->batch;
}

/* Index into sb->ents of a list row; -1 for "..", -2 for nothing. */
static int sb_row_entry(int row)
{
    LVITEMW it;

    if (row < 0)
        return -2;
    memset(&it, 0, sizeof(it));
    it.mask = LVIF_PARAM;
    it.iItem = row;
    if (!SendMessageW(sb->w_list, LVM_GETITEMW, 0, (LPARAM)&it))
        return -2;
    if (it.lParam < -1 || it.lParam >= (LPARAM)sb->nents)
        return -2;
    return (int)it.lParam;
}

/* The selected files (not folders), as indices into sb->ents. */
static size_t sb_selected_files(size_t **out, size_t *ndirs)
{
    size_t n = 0, size = 0;
    int row = -1;

    *out = NULL;
    if (ndirs)
        *ndirs = 0;
    while ((row = (int)SendMessageW(sb->w_list, LVM_GETNEXTITEM, row,
                                    LVNI_SELECTED)) >= 0) {
        int idx = sb_row_entry(row);
        if (idx < 0)
            continue;
        if (sb->ents[idx].is_dir) {
            if (ndirs)
                (*ndirs)++;
            continue;
        }
        sgrowarray(*out, size, n);
        (*out)[n++] = idx;
    }
    return n;
}

static void sb_go_up(void)
{
    char *parent;

    if (!sb_idle() || !sb->cwd || !strcmp(sb->cwd, "/"))
        return;
    parent = sb_parent(sb->cwd);
    sb_list_start(parent, false);
    sfree(parent);
}

static void sb_go_path(void)
{
    int len = GetWindowTextLengthW(sb->w_path);
    wchar_t *w = snewn(len + 1, wchar_t);
    char *path;

    GetWindowTextW(sb->w_path, w, len + 1);
    path = sb_utf8(w);
    sfree(w);
    if (sb_idle() && *path)
        sb_list_start(path, false);
    sfree(path);
}

static wchar_t *sb_pick_folder(const wchar_t *title)
{
    static const CLSID clsid_FileOpenDialog = {
        0xDC1C5A9C, 0xE88A, 0x4DDE,
        { 0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7 } };
    static const IID iid_IFileOpenDialog = {
        0xD57C7288, 0xD4AD, 0x4768,
        { 0xBE, 0x02, 0x9D, 0x96, 0x95, 0x32, 0xD9, 0x60 } };
    static const IID iid_IShellItem = {
        0x43826D1E, 0xE718, 0x42EE,
        { 0xBC, 0x55, 0xA1, 0xE2, 0x61, 0xC3, 0x7B, 0xFE } };
    IFileOpenDialog *dlg = NULL;
    wchar_t *ret = NULL;

    if (SUCCEEDED(CoCreateInstance(&clsid_FileOpenDialog, NULL,
                                   CLSCTX_INPROC_SERVER,
                                   &iid_IFileOpenDialog, (void **)&dlg))) {
        DWORD opts = 0;
        IShellItem *item;

        dlg->lpVtbl->GetOptions(dlg, &opts);
        dlg->lpVtbl->SetOptions(dlg, opts | FOS_PICKFOLDERS |
                                FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        dlg->lpVtbl->SetTitle(dlg, title);
        dlg->lpVtbl->SetOkButtonLabel(dlg, L"Download Here");
        if (sb->last_local_dir && p_SHCreateItemFromParsingName &&
            SUCCEEDED(p_SHCreateItemFromParsingName(
                          sb->last_local_dir, NULL, &iid_IShellItem,
                          (void **)&item))) {
            dlg->lpVtbl->SetFolder(dlg, item);
            item->lpVtbl->Release(item);
        }
        if (SUCCEEDED(dlg->lpVtbl->Show(dlg, sb->hwnd)) &&
            SUCCEEDED(dlg->lpVtbl->GetResult(dlg, &item))) {
            PWSTR path;
            if (SUCCEEDED(item->lpVtbl->GetDisplayName(
                              item, SIGDN_FILESYSPATH, &path))) {
                ret = dupwcs(path);
                CoTaskMemFree(path);
            }
            item->lpVtbl->Release(item);
        }
        dlg->lpVtbl->Release(dlg);
    } else {
        /* Pre-Vista: the old folder browser. */
        BROWSEINFOW bi;
        LPITEMIDLIST pidl;
        wchar_t buf[MAX_PATH];

        memset(&bi, 0, sizeof(bi));
        bi.hwndOwner = sb->hwnd;
        bi.lpszTitle = title;
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        if ((pidl = SHBrowseForFolderW(&bi)) != NULL) {
            if (SHGetPathFromIDListW(pidl, buf))
                ret = dupwcs(buf);
            CoTaskMemFree(pidl);
        }
    }
    return ret;
}

static int sb_message(const char *text, UINT flags)
{
    wchar_t *wt = sb_wide(text);
    int ret = MessageBoxW(sb->hwnd, wt, L"File Transfer", flags);
    sfree(wt);
    return ret;
}

/*
 * Ask before replacing files that already exist at the destination.
 * 'total' files are being transferred, 'nexist' of them already exist;
 * 'one_name' names the file when total is 1. Returns IDYES (replace),
 * IDNO (skip the existing ones) or IDCANCEL.
 */
static int sb_confirm_replace(size_t total, size_t nexist,
                              const char *one_name, const char *where)
{
    char *msg;
    int r;

    if (total == 1) {
        msg = dupprintf("\"%s\" already exists in %s.\n\nReplace it?",
                        one_name, where);
        r = sb_message(msg, MB_YESNO | MB_ICONQUESTION);
        sfree(msg);
        return r == IDYES ? IDYES : IDCANCEL;
    }
    if (nexist == 1)
        msg = dupprintf("1 of these files already exists in %s.\n\n"
                        "Replace it? (No skips it.)", where);
    else
        msg = dupprintf("%u of these files already exist in %s.\n\n"
                        "Replace them? (No skips them.)",
                        (unsigned)nexist, where);
    r = sb_message(msg, MB_YESNOCANCEL | MB_ICONQUESTION);
    sfree(msg);
    return r;
}

static void sb_download_selected(void)
{
    size_t *sel, nsel, ndirs, i, n = 0;
    SbItem *items;

    if (!sb_idle())
        return;
    nsel = sb_selected_files(&sel, &ndirs);
    if (!nsel) {
        sb_message(ndirs ? "Folders can't be downloaded. Select one or "
                   "more files instead." :
                   "Select the files to download first.",
                   MB_OK | MB_ICONINFORMATION);
        return;
    }

    items = snewn(nsel, SbItem);
    if (nsel == 1) {
        SbEntry *e = &sb->ents[sel[0]];
        OPENFILENAMEW ofn;
        wchar_t buf[4096];
        wchar_t *suggest = sb_local_name(e->wname);

        wcsncpy(buf, suggest, lenof(buf) - 1);
        buf[lenof(buf) - 1] = L'\0';
        sfree(suggest);
        memset(&ofn, 0, sizeof(ofn));
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = sb->hwnd;
        ofn.lpstrFilter = L"All Files (*.*)\0*.*\0";
        ofn.lpstrFile = buf;
        ofn.nMaxFile = lenof(buf);
        ofn.lpstrInitialDir = sb->last_local_dir;
        ofn.lpstrTitle = L"Download File As";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER |
            OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetSaveFileNameW(&ofn)) {
            sfree(items);
            sfree(sel);
            return;
        }
        sb_remember_local_dir(buf);
        items[0].local = dupwcs(buf);
        items[0].remote = sb_join(sb->cwd, e->name);
        items[0].name = dupstr(e->name);
        items[0].size = (e->attrs.flags & SSH_FILEXFER_ATTR_SIZE) ?
            e->attrs.size : 0;
        n = 1;
    } else {
        wchar_t *dir = sb_pick_folder(L"Download Files To");
        size_t nexist = 0;
        bool skip_existing = false;

        if (!dir) {
            sfree(items);
            sfree(sel);
            return;
        }
        for (i = 0; i < nsel; i++) {
            SbEntry *e = &sb->ents[sel[i]];
            wchar_t *lname = sb_local_name(e->wname);
            items[i].local = dupwcscat(dir, L"\\", lname);
            sfree(lname);
            if (GetFileAttributesW(items[i].local) != INVALID_FILE_ATTRIBUTES)
                nexist++;
        }
        if (nexist) {
            int r = sb_confirm_replace(nsel, nexist,
                                       sb->ents[sel[0]].name, "that folder");
            if (r == IDCANCEL) {
                for (i = 0; i < nsel; i++)
                    sfree(items[i].local);
                sfree(items);
                sfree(sel);
                sfree(dir);
                return;
            }
            skip_existing = (r == IDNO);
        }
        for (i = 0; i < nsel; i++) {
            SbEntry *e = &sb->ents[sel[i]];
            if (skip_existing && GetFileAttributesW(items[i].local) !=
                INVALID_FILE_ATTRIBUTES) {
                sfree(items[i].local);
                continue;
            }
            items[n].local = items[i].local;
            items[n].remote = sb_join(sb->cwd, e->name);
            items[n].name = dupstr(e->name);
            items[n].size = (e->attrs.flags & SSH_FILEXFER_ATTR_SIZE) ?
                e->attrs.size : 0;
            n++;
        }
        sfree(sb->last_local_dir);
        sb->last_local_dir = dir;
    }
    sfree(sel);
    if (!n) {
        sfree(items);
        sb_status("Nothing to download.");
        return;
    }
    sb_batch_start(false, items, n);
}

/* Upload these local files into the folder on show. */
static void sb_upload_paths(wchar_t **paths, size_t npaths)
{
    SbItem *items = snewn(npaths, SbItem);
    size_t i, j, n = 0, nfolders = 0, nexist = 0;
    bool skip_existing = false;
    strbuf *problems = NULL;

    if (!sb_idle() || !sb->cwd) {
        sfree(items);
        return;
    }

    for (i = 0; i < npaths; i++) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        char *name;
        bool exists = false;

        if (!GetFileAttributesExW(paths[i], GetFileExInfoStandard, &fad))
            continue;
        if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            nfolders++;
            continue;
        }
        name = sb_utf8(sb_basename_w(paths[i]));
        for (j = 0; j < sb->nents; j++) {
            if (!strcmp(sb->ents[j].name, name)) {
                exists = true;
                if (sb->ents[j].is_dir) {
                    if (!problems)
                        problems = strbuf_new();
                    put_fmt(problems, "%s: a folder with that name "
                            "already exists\n", name);
                    sfree(name);
                    name = NULL;
                }
                break;
            }
        }
        if (!name)
            continue;
        if (exists)
            nexist++;
        items[n].local = dupwcs(paths[i]);
        items[n].remote = sb_join(sb->cwd, name);
        items[n].name = name;
        items[n].size = ((uint64_t)fad.nFileSizeHigh << 32) |
            fad.nFileSizeLow;
        n++;
    }

    if (nfolders || problems) {
        char *msg = dupprintf(
            "%s%s%s", nfolders ? "Folders can't be uploaded, so they "
            "will be skipped.\n" : "", problems ? "\n" : "",
            problems ? problems->s : "");
        sb_message(msg, MB_OK | MB_ICONINFORMATION);
        sfree(msg);
    }
    if (problems)
        strbuf_free(problems);

    if (nexist) {
        int r = sb_confirm_replace(n, nexist, items[0].name, sb->cwd);
        skip_existing = (r == IDNO);
        if (r == IDCANCEL) {
            for (i = 0; i < n; i++) {
                sfree(items[i].local);
                sfree(items[i].remote);
                sfree(items[i].name);
            }
            sfree(items);
            return;
        }
    }

    for (i = j = 0; i < n; i++) {
        bool drop = false;
        if (skip_existing) {
            size_t k;
            for (k = 0; k < sb->nents; k++)
                if (!strcmp(sb->ents[k].name, items[i].name))
                    drop = true;
        }
        if (drop) {
            sfree(items[i].local);
            sfree(items[i].remote);
            sfree(items[i].name);
        } else {
            items[j++] = items[i];
        }
    }
    sb_batch_start(true, items, j);
}

static void sb_upload_dialog(void)
{
    OPENFILENAMEW ofn;
    const size_t bufsize = 65536;
    wchar_t *buf, *title, *wcwd, **paths = NULL;
    size_t npaths = 0, pathsize = 0, i;

    if (!sb_idle() || !sb->cwd)
        return;
    buf = snewn(bufsize, wchar_t);
    buf[0] = L'\0';
    wcwd = sb_wide(sb->cwd);
    title = dupwcscat(L"Upload Files to ", wcwd);
    sfree(wcwd);

    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = sb->hwnd;
    ofn.lpstrFilter = L"All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = bufsize;
    ofn.lpstrInitialDir = sb->last_local_dir;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST |
        OFN_NOCHANGEDIR | OFN_HIDEREADONLY;

    if (GetOpenFileNameW(&ofn)) {
        if (ofn.nFileOffset > 0 && buf[ofn.nFileOffset - 1] == L'\0') {
            /* several files: directory, then each name */
            const wchar_t *dir = buf, *p = buf + ofn.nFileOffset;
            sfree(sb->last_local_dir);
            sb->last_local_dir = dupwcscat(dir, L"\\");
            for (; *p; p += wcslen(p) + 1) {
                sgrowarray(paths, pathsize, npaths);
                paths[npaths++] = dupwcscat(dir, L"\\", p);
            }
        } else {
            sb_remember_local_dir(buf);
            sgrowarray(paths, pathsize, npaths);
            paths[npaths++] = dupwcs(buf);
        }
    } else if (CommDlgExtendedError() == FNERR_BUFFERTOOSMALL) {
        sb_message("Too many files selected at once.",
                   MB_OK | MB_ICONWARNING);
    }
    sfree(buf);
    sfree(title);

    if (npaths)
        sb_upload_paths(paths, npaths);
    for (i = 0; i < npaths; i++)
        sfree(paths[i]);
    sfree(paths);
}

static void sb_dropfiles(HDROP drop)
{
    UINT n = DragQueryFileW(drop, 0xFFFFFFFF, NULL, 0), i;
    wchar_t **paths = snewn(n ? n : 1, wchar_t *);

    for (i = 0; i < n; i++) {
        UINT len = DragQueryFileW(drop, i, NULL, 0);
        paths[i] = snewn(len + 1, wchar_t);
        DragQueryFileW(drop, i, paths[i], len + 1);
    }
    DragFinish(drop);

    if (!sb_idle() || !sb->cwd)
        sb_message("Wait for the current operation to finish, then drop "
                   "the files again.", MB_OK | MB_ICONINFORMATION);
    else if (n)
        sb_upload_paths(paths, n);
    for (i = 0; i < n; i++)
        sfree(paths[i]);
    sfree(paths);
}

/* Enter or double-click on a list row. */
static void sb_open_row(int row)
{
    int idx = sb_row_entry(row);
    char *path;

    if (idx == -2 || !sb_idle())
        return;
    if (idx == -1) {
        sb_go_up();
    } else if (sb->ents[idx].is_dir) {
        path = sb_join(sb->cwd, sb->ents[idx].name);
        sb_list_start(path, false);
        sfree(path);
    } else {
        sb_download_selected();
    }
}

static void sb_try_close(void)
{
    if (sb->batch && sb_message("A file transfer is in progress. Cancel it "
                                "and close this window?", MB_YESNO |
                                MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
        return;
    DestroyWindow(sb->hwnd);
}

/* ----------------------------------------------------------------------
 * The window.
 */

#define S(x) MulDiv((x), sb->dpi, 96)

static const struct {
    const wchar_t *title;
    int width;                         /* at 96dpi */
    int fmt;
} sb_columns[] = {
    { L"Name", 280, LVCFMT_LEFT },
    { L"Size", 90, LVCFMT_RIGHT },
    { L"Modified", 130, LVCFMT_LEFT },
    { L"Permissions", 95, LVCFMT_LEFT },
};

static int sb_window_dpi(HWND hwnd)
{
    if (p_GetDpiForWindow && hwnd) {
        UINT d = p_GetDpiForWindow(hwnd);
        if (d)
            return d;
    }
    {
        HDC dc = GetDC(NULL);
        int d = GetDeviceCaps(dc, LOGPIXELSY);
        ReleaseDC(NULL, dc);
        return d ? d : 96;
    }
}

static void sb_apply_font(void)
{
    NONCLIENTMETRICSW ncm;
    HFONT old = sb->font;
    bool was_stock = sb->font_is_stock;
    bool got = false;
    HWND child;

    memset(&ncm, 0, sizeof(ncm));
    ncm.cbSize = sizeof(ncm);
    if (p_SystemParametersInfoForDpi)
        got = p_SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS,
                                           sizeof(ncm), &ncm, 0, sb->dpi);
    if (!got && SystemParametersInfoW(SPI_GETNONCLIENTMETRICS,
                                      sizeof(ncm), &ncm, 0)) {
        HDC dc = GetDC(NULL);
        int sysdpi = GetDeviceCaps(dc, LOGPIXELSY);
        ReleaseDC(NULL, dc);
        ncm.lfMessageFont.lfHeight =
            MulDiv(ncm.lfMessageFont.lfHeight, sb->dpi, sysdpi ? sysdpi : 96);
        got = true;
    }
    sb->font = got ? CreateFontIndirectW(&ncm.lfMessageFont) : NULL;
    sb->font_is_stock = !sb->font;
    if (!sb->font)
        sb->font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);

    for (child = GetWindow(sb->hwnd, GW_CHILD); child;
         child = GetWindow(child, GW_HWNDNEXT))
        SendMessageW(child, WM_SETFONT, (WPARAM)sb->font, TRUE);
    if (old && !was_stock)
        DeleteObject(old);
}

static void sb_layout(void)
{
    RECT rc;
    int m, gap, bh, x, y, statusy, buttony, listh, pw, sw, w;
    bool xfer;

    if (!sb || !sb->hwnd || !sb->w_close)
        return;
    GetClientRect(sb->hwnd, &rc);
    m = S(10);
    gap = S(6);
    bh = S(26);
    xfer = sb->xfer_ui_shown;

    x = m;
    y = m;
    MoveWindow(sb->w_up, x, y, S(64), bh, TRUE);
    x += S(64) + gap;
    MoveWindow(sb->w_refresh, x, y, S(76), bh, TRUE);
    x += S(76) + gap;
    MoveWindow(sb->w_path, x, y, sb_imax(S(40), rc.right - m - x), bh, TRUE);
    y += bh + gap;

    buttony = rc.bottom - m - bh;
    statusy = buttony - gap - S(20);
    listh = sb_imax(S(40), statusy - gap - y);
    MoveWindow(sb->w_list, m, y, rc.right - 2 * m, listh, TRUE);

    pw = xfer ? S(220) : 0;
    sw = rc.right - 2 * m - (pw ? pw + gap : 0);
    MoveWindow(sb->w_status, m, statusy, sb_imax(0, sw), S(20), TRUE);
    MoveWindow(sb->w_progress, rc.right - m - S(220), statusy + S(3),
               S(220), S(14), TRUE);

    x = rc.right - m;
    w = S(88);
    x -= w;
    MoveWindow(sb->w_close, x, buttony, w, bh, TRUE);
    if (xfer) {
        x -= gap + w;
        MoveWindow(sb->w_stop, x, buttony, w, bh, TRUE);
    }
    w = S(96);
    x -= gap + w;
    MoveWindow(sb->w_download, x, buttony, w, bh, TRUE);
    w = S(116);
    x -= gap + w;
    MoveWindow(sb->w_upload, x, buttony, w, bh, TRUE);

    /* Let the Name column take up the slack. */
    {
        RECT lr;
        int i, others = 0;
        GetClientRect(sb->w_list, &lr);
        for (i = 1; i < (int)lenof(sb_columns); i++)
            others += (int)SendMessageW(sb->w_list, LVM_GETCOLUMNWIDTH, i, 0);
        SendMessageW(sb->w_list, LVM_SETCOLUMNWIDTH, 0,
                     sb_imax(S(150), lr.right - others));
    }
}

static void sb_update_title(void)
{
    char *t = dupprintf("%s - %s", sb->mode_upload ?
                        "Upload File" : "Download File", sb->title_host);
    sb_set_text(sb->hwnd, t);
    sfree(t);
}

static void sb_update_ui(void)
{
    bool ready, idle, xfer, has_files;
    HWND focus;
    size_t *sel;

    if (!sb || !sb->hwnd || sb->destroying || !sb->w_close)
        return;
    ready = sb->conn == SBC_READY && !sb->failing;
    idle = sb_idle();
    xfer = sb->batch;
    has_files = false;
    if (idle) {
        has_files = sb_selected_files(&sel, NULL) > 0;
        sfree(sel);
    }

    EnableWindow(sb->w_up, idle && sb->cwd && strcmp(sb->cwd, "/"));
    EnableWindow(sb->w_refresh, idle || (sb->conn == SBC_NONE &&
                                         sftpbrowser_available(sb->backend)));
    EnableWindow(sb->w_path, ready);
    EnableWindow(sb->w_upload, idle && sb->cwd);
    EnableWindow(sb->w_download, has_files);
    EnableWindow(sb->w_stop, xfer && !sb->cancel);

    if (sb->xfer_ui_shown != xfer) {
        sb->xfer_ui_shown = xfer;
        ShowWindow(sb->w_stop, xfer ? SW_SHOWNA : SW_HIDE);
        ShowWindow(sb->w_progress, xfer ? SW_SHOWNA : SW_HIDE);
        sb_layout();
    }

    SendMessageW(sb->w_upload, BM_SETSTYLE, sb->mode_upload ?
                 BS_DEFPUSHBUTTON : BS_PUSHBUTTON, TRUE);
    SendMessageW(sb->w_download, BM_SETSTYLE, sb->mode_upload ?
                 BS_PUSHBUTTON : BS_DEFPUSHBUTTON, TRUE);

    /* Don't strand the keyboard focus on a control we just disabled. */
    focus = GetFocus();
    if (focus && GetParent(focus) == sb->hwnd && !IsWindowEnabled(focus))
        SetFocus(sb->w_list);
}

static void sb_create_controls(HWND hwnd)
{
    DWORD btn = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;
    LVCOLUMNW col;
    SHFILEINFOW sfi;
    HIMAGELIST il;
    int i;

#define SB_CHILD(ex, cls, text, style, id)                              \
    CreateWindowExW(ex, cls, text, style, 0, 0, 0, 0, hwnd,             \
                    (HMENU)(INT_PTR)(id), hinst, NULL)

    sb->w_up = SB_CHILD(0, L"BUTTON", L"Up", btn, IDC_SB_UP);
    sb->w_refresh = SB_CHILD(0, L"BUTTON", L"Refresh", btn, IDC_SB_REFRESH);
    sb->w_path = SB_CHILD(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD |
                          WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                          IDC_SB_PATH);
    sb->w_list = SB_CHILD(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD |
                          WS_VISIBLE | WS_TABSTOP | LVS_REPORT |
                          LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS,
                          IDC_SB_LIST);
    sb->w_status = SB_CHILD(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE |
                            SS_LEFTNOWORDWRAP | SS_CENTERIMAGE |
                            SS_ENDELLIPSIS | SS_NOPREFIX, IDC_SB_STATUS);
    sb->w_progress = SB_CHILD(0, PROGRESS_CLASSW, L"", WS_CHILD | PBS_SMOOTH,
                              IDC_SB_PROGRESS);
    sb->w_upload = SB_CHILD(0, L"BUTTON", L"&Upload Files...", btn,
                            IDC_SB_UPLOAD);
    sb->w_download = SB_CHILD(0, L"BUTTON", L"&Download", btn,
                              IDC_SB_DOWNLOAD);
    sb->w_stop = SB_CHILD(0, L"BUTTON", L"Cancel", WS_CHILD | WS_TABSTOP |
                          BS_PUSHBUTTON, IDC_SB_STOP);
    sb->w_close = SB_CHILD(0, L"BUTTON", L"Close", btn, IDCANCEL);
#undef SB_CHILD

    SendMessageW(sb->w_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER |
                 LVS_EX_LABELTIP);
    if (p_SetWindowTheme)
        p_SetWindowTheme(sb->w_list, L"Explorer", NULL);
    memset(&sfi, 0, sizeof(sfi));
    il = (HIMAGELIST)SHGetFileInfoW(
        L"file", FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
        SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    if (il)
        SendMessageW(sb->w_list, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)il);
    for (i = 0; i < (int)lenof(sb_columns); i++) {
        memset(&col, 0, sizeof(col));
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        col.fmt = sb_columns[i].fmt;
        col.cx = S(sb_columns[i].width);
        col.pszText = (wchar_t *)sb_columns[i].title;
        SendMessageW(sb->w_list, LVM_INSERTCOLUMNW, i, (LPARAM)&col);
    }
    SendMessageW(sb->w_path, EM_SETLIMITTEXT, 4096, 0);
}

static LRESULT sb_notify(NMHDR *nm)
{
    if (nm->idFrom != IDC_SB_LIST)
        return 0;
    switch (nm->code) {
      case NM_DBLCLK: {
        NMITEMACTIVATE *ia = (NMITEMACTIVATE *)nm;
        if (ia->iItem >= 0)
            sb_open_row(ia->iItem);
        break;
      }
      case LVN_ITEMCHANGED: {
        NMLISTVIEW *lv = (NMLISTVIEW *)nm;
        if (!sb->populating && (lv->uChanged & LVIF_STATE) &&
            ((lv->uOldState ^ lv->uNewState) & LVIS_SELECTED) &&
            !sb->selchange_pending) {
            /* One update per burst (Ctrl+A sends one per item). */
            sb->selchange_pending = true;
            PostMessageW(sb->hwnd, WM_SB_SELCHANGED, 0, 0);
        }
        break;
      }
      case LVN_KEYDOWN: {
        NMLVKEYDOWN *kd = (NMLVKEYDOWN *)nm;
        if (kd->wVKey == VK_BACK) {
            sb_go_up();
        } else if (kd->wVKey == VK_F5) {
            if (sb_idle() && sb->cwd)
                sb_list_start(sb->cwd, false);
        } else if (kd->wVKey == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            LVITEMW it;
            memset(&it, 0, sizeof(it));
            it.stateMask = it.state = LVIS_SELECTED;
            SendMessageW(sb->w_list, LVM_SETITEMSTATE, (WPARAM)-1,
                         (LPARAM)&it);
        }
        break;
      }
    }
    return 0;
}

static void sb_command(int id)
{
    switch (id) {
      case IDC_SB_UP:
        sb_go_up();
        break;
      case IDC_SB_REFRESH:
        if (sb->conn == SBC_NONE)
            sb_connect();
        else if (sb_idle() && sb->cwd)
            sb_list_start(sb->cwd, false);
        break;
      case IDC_SB_UPLOAD:
        sb_upload_dialog();
        break;
      case IDC_SB_DOWNLOAD:
        sb_download_selected();
        break;
      case IDC_SB_STOP:
        sb_cancel_transfer();
        break;
      case IDOK: {                     /* Enter */
        HWND focus = GetFocus();
        if (focus == sb->w_path)
            sb_go_path();
        else if (focus == sb->w_list)
            sb_open_row((int)SendMessageW(sb->w_list, LVM_GETNEXTITEM,
                                          (WPARAM)-1, LVNI_FOCUSED));
        else if (sb->mode_upload)
            sb_upload_dialog();
        else
            sb_download_selected();
        break;
      }
      case IDCANCEL:                   /* Esc, or the Close button */
        sb_try_close();
        break;
    }
}

static void sb_destroyed(void)
{
    size_t i;

    sb->destroying = true;
    if (sb->sc)
        sshfwd_initiate_close(sb->sc, NULL);   /* calls sb_detach */
    else
        sb_abort_op();
    delete_callbacks_for_context(sb);
    sftp_cleanup_request();

    sb_free_entries(&sb->ents, &sb->nents, &sb->entsize);
    sfree(sb->cwd);
    sfree(sb->after_list_status);
    sfree(sb->close_reason);
    sfree(sb->title_host);
    sfree(sb->report);
    sfree(sb->last_local_dir);
    sfree(sb->iobuf);
    for (i = 0; i < sb->nicons; i++)
        sfree(sb->icons[i].key);
    sfree(sb->icons);
    bufchain_clear(&sb->inbuf);
    if (sb->font && !sb->font_is_stock)
        DeleteObject(sb->font);
    sfree(sb);
    sb = NULL;
}

static LRESULT CALLBACK sb_wndproc(HWND hwnd, UINT msg,
                                   WPARAM wParam, LPARAM lParam)
{
    if (!sb || (sb->hwnd && sb->hwnd != hwnd))
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
      case WM_SIZE:
        sb_layout();
        return 0;
      case WM_GETMINMAXINFO: {
        MINMAXINFO *mmi = (MINMAXINFO *)lParam;
        if (sb->dpi) {
            mmi->ptMinTrackSize.x = S(520);
            mmi->ptMinTrackSize.y = S(320);
        }
        return 0;
      }
      case WM_DPICHANGED: {
        RECT *r = (RECT *)lParam;
        int i;
        sb->dpi = HIWORD(wParam);
        sb_apply_font();
        for (i = 1; i < (int)lenof(sb_columns); i++)
            SendMessageW(sb->w_list, LVM_SETCOLUMNWIDTH, i,
                         S(sb_columns[i].width));
        SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left,
                     r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        sb_layout();
        return 0;
      }
      case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            HWND f = GetFocus();
            if (f && GetParent(f) == hwnd)
                sb->focus = f;
        } else if (sb->focus && IsWindowEnabled(sb->focus)) {
            SetFocus(sb->focus);
            return 0;
        }
        break;
      case WM_COMMAND:
        if (lParam == 0 || HIWORD(wParam) == BN_CLICKED)
            sb_command(LOWORD(wParam));
        return 0;
      case WM_NOTIFY:
        return sb_notify((NMHDR *)lParam);
      case WM_DROPFILES:
        sb_dropfiles((HDROP)wParam);
        return 0;
      case WM_SB_REPORT:
        if (sb->report) {
            char *r = sb->report;
            sb->report = NULL;
            sb_message(r, MB_OK | MB_ICONWARNING);
            sfree(r);
        }
        return 0;
      case WM_SB_SELCHANGED:
        sb->selchange_pending = false;
        sb_update_ui();
        return 0;
      case WM_CLOSE:
        sb_try_close();
        return 0;
      case WM_DESTROY:
        sb_destroyed();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void sb_register_class(void)
{
    static bool done;
    WNDCLASSEXW wc;

    if (done)
        return;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = sb_wndproc;
    wc.hInstance = hinst;
    wc.hIcon = LoadIconW(hinst, MAKEINTRESOURCEW(IDI_MAINICON));
    wc.hIconSm = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_MAINICON),
                                   IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = SB_CLASS;
    if (RegisterClassExW(&wc))
        done = true;
}

/* A system-codepage string from Conf, as UTF-8. */
static char *sb_acp_utf8(const char *s)
{
    wchar_t *w = dup_mb_to_wc(CP_ACP, s);
    char *u = sb_utf8(w);
    sfree(w);
    return u;
}

/* "user@host" for the title, as UTF-8. */
static char *sb_host_label(Conf *conf)
{
    bool user_utf8;
    const char *user = conf_get_str_ambi(conf, CONF_username, &user_utf8);
    char *host = sb_acp_utf8(conf_get_str(conf, CONF_host));
    char *u, *ret;

    if (strchr(host, '@') || !*user) {  /* "user@host" typed as the host */
        if (*host)
            return host;
        sfree(host);
        return dupstr("server");
    }
    u = user_utf8 ? dupstr(user) : sb_acp_utf8(user);
    ret = dupprintf("%s@%s", u, host);
    sfree(u);
    sfree(host);
    return ret;
}

static bool sb_create(Conf *conf, HWND termwnd)
{
    HWND root = termwnd ? GetAncestor(termwnd, GA_ROOT) : NULL;
    RECT nr, wa;
    HMONITOR mon;
    MONITORINFO mi;
    int w, h, x, y;

    sb_load_functions();
    sb_register_class();

    sb = snew(SftpBrowser);
    memset(sb, 0, sizeof(*sb));
    bufchain_init(&sb->inbuf);
    sb->title_host = sb_host_label(conf);
    sb->dpi = sb_window_dpi(root);

    w = S(780);
    h = S(520);
    if (root && GetWindowRect(root, &nr)) {
        x = (nr.left + nr.right - w) / 2;
        y = (nr.top + nr.bottom - h) / 2;
        mon = MonitorFromRect(&nr, MONITOR_DEFAULTTONEAREST);
    } else {
        x = y = CW_USEDEFAULT;
        mon = NULL;
    }
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfo(mon, &mi)) {
        wa = mi.rcWork;
        x = sb_imax(wa.left, sb_imin(x, wa.right - w));
        y = sb_imax(wa.top, sb_imin(y, wa.bottom - h));
    }

    sb->hwnd = CreateWindowExW(0, SB_CLASS, L"File Transfer",
                               WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                               x, y, w, h, NULL, NULL, hinst, NULL);
    if (!sb->hwnd) {
        sfree(sb->title_host);
        sfree(sb);
        sb = NULL;
        return false;
    }
    /* The window may have landed on a monitor with a different DPI. */
    sb->dpi = sb_window_dpi(sb->hwnd);
    sb_create_controls(sb->hwnd);
    sb_apply_font();
    sb_layout();
    DragAcceptFiles(sb->hwnd, TRUE);
    sb_status("Not connected.");
    return true;
}

/* ----------------------------------------------------------------------
 * Interface to window.c.
 */

bool sftpbrowser_supported(void)
{
    return true;
}

bool sftpbrowser_available(Backend *backend)
{
    return backend && ssh_extra_session_available(backend);
}

void sftpbrowser_open(Backend *backend, Conf *conf, HWND termwnd, bool upload)
{
    if (!sb) {
        if (!sftpbrowser_available(backend)) {
            MessageBoxW(termwnd, L"File transfer needs an SSH connection that "
                        L"has finished logging in.", L"File Transfer",
                        MB_OK | MB_ICONINFORMATION);
            return;
        }
        if (!sb_create(conf, termwnd))
            return;
        ShowWindow(sb->hwnd, SW_SHOW);
    } else {
        if (IsIconic(sb->hwnd))
            ShowWindow(sb->hwnd, SW_RESTORE);
    }
    SetForegroundWindow(sb->hwnd);

    sb->mode_upload = upload;
    sb_update_title();
    if (backend && sb->backend != backend) {
        sb->backend = backend;         /* e.g. after Restart Session */
        sfree(sb->title_host);
        sb->title_host = sb_host_label(conf);
        sb_update_title();
    }
    if (sb->conn == SBC_NONE)
        sb_connect();
    else if (sb_idle() && sb->cwd)
        sb_status("%s", upload ?
                  "Open the folder to upload into, then click Upload "
                  "Files (or drop files here)." :
                  "Select files, then click Download.");
    sb_update_ui();
    SetFocus(sb->w_list);
}

void sftpbrowser_backend_gone(Backend *backend)
{
    if (!sb || sb->backend != backend)
        return;
    sb->backend = NULL;
    if (!sb->close_reason)
        sb->close_reason = dupstr("The session has been disconnected.");
    if (!sb->sc) {
        sb_status("%s", sb->close_reason);
        sfree(sb->close_reason);
        sb->close_reason = NULL;
        sb_update_ui();
    }
    /* otherwise freeing the backend frees our channel: sb_detach */
}

bool sftpbrowser_dialog_message(MSG *msg)
{
    if (!sb || !sb->hwnd || sb->destroying)
        return false;
    if (msg->hwnd != sb->hwnd && !IsChild(sb->hwnd, msg->hwnd))
        return false;
    /* Enter in the path box or the list acts on that control. */
    if (msg->message == WM_KEYDOWN && msg->wParam == VK_RETURN) {
        if (msg->hwnd == sb->w_path) {
            sb_go_path();
            return true;
        }
        if (msg->hwnd == sb->w_list) {
            sb_open_row((int)SendMessageW(sb->w_list, LVM_GETNEXTITEM,
                                          (WPARAM)-1, LVNI_FOCUSED));
            return true;
        }
    }
    return IsDialogMessageW(sb->hwnd, msg);
}
