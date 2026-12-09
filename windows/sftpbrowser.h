/*
 * sftpbrowser.h: PuTTYX's SFTP file browser, opened from the session
 * menus as "Upload File..." / "Download File...".
 *
 * The browser runs the "sftp" subsystem on an extra channel of the
 * terminal's own SSH-2 connection (no second login), and shows the
 * remote files in a small Explorer-style window. Local files are
 * picked with the standard Windows file dialogs.
 *
 * sftpbrowser.c implements this for PuTTY; no-sftpbrowser.c is the
 * stub linked into PuTTYtel, which has no SSH.
 */

#ifndef PUTTY_WINDOWS_SFTPBROWSER_H
#define PUTTY_WINDOWS_SFTPBROWSER_H

/* Does this program have the file browser at all? (Not in PuTTYtel.) */
bool sftpbrowser_supported(void);

/* Can a browser be opened on this backend right now? (An SSH-2
 * session whose shell or command is up.) */
bool sftpbrowser_available(Backend *backend);

/* Open the browser window (or bring it to the front), in upload or
 * download mode. 'termwnd' is the terminal window to centre on. */
void sftpbrowser_open(Backend *backend, Conf *conf, HWND termwnd, bool upload);

/* The terminal is about to free this backend (session closed). */
void sftpbrowser_backend_gone(Backend *backend);

/* For the main message loop: give the browser window a chance to
 * handle keyboard navigation (Tab, Enter, Esc). Returns true if the
 * message was consumed. */
bool sftpbrowser_dialog_message(MSG *msg);

#endif
