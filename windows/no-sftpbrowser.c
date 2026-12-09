/*
 * no-sftpbrowser.c: stub of the PuTTYX file browser for programs
 * without SSH (PuTTYtel). See sftpbrowser.h.
 */

#include "putty.h"
#include "sftpbrowser.h"

bool sftpbrowser_supported(void) { return false; }
bool sftpbrowser_available(Backend *backend) { return false; }
void sftpbrowser_open(Backend *backend, Conf *conf, HWND termwnd, bool upload)
{ }
void sftpbrowser_backend_gone(Backend *backend) { }
bool sftpbrowser_dialog_message(MSG *msg) { return false; }
