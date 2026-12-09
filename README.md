# PuTTYX: PuTTY with drag-and-drop tabs and file transfer

PuTTYX is an unofficial fork of [PuTTY](https://www.chiark.greenend.org.uk/~sgtatham/putty/)
0.85 for Windows. It adds three things that people running more than a couple
of sessions keep wishing PuTTY had:

1. **Drag-and-drop tab groups.** Drag one PuTTY window onto another and they
   become tabs in a single window. Drag a tab back out to split it off again.
2. **Close All Other PuTTY Windows.** One menu item closes every other session,
   whether it's a separate window or a tab, and keeps the one you're in.
3. **Upload and download files.** *Upload File...* and *Download File...* in
   the right-click menus open a small Explorer-style window onto the server
   you're logged in to. It uses the connection you already have, so there's
   no second login.

Everything else is plain PuTTY. It uses the same SSH code, the same
configuration dialog, and the same saved sessions (the same registry key, so
your existing sessions show up), and it works as a drop-in replacement for
`putty.exe`.

![Four sessions grouped as tabs](puttyx/screenshots/tabs.png)

## Why

If you work with a lot of servers, PuTTY gets messy fast:

- **Taskbar sprawl.** Ten sessions means ten identical PuTTY icons, and you
  hover over each one to find the right server. With PuTTYX you group them:
  one window per project, environment or customer, with the server names on the
  tabs.
- **No way to organise on the fly.** Tab features in other terminals usually
  make you decide up front ("open in new tab"). In PuTTYX you can rearrange
  any time by dragging: pull production into its own window, drop the staging
  boxes together, split a tab out to see two sessions side by side, then merge
  them back.
- **Cleaning up is tedious.** At the end of the day, or when you switch
  context, closing fifteen sessions means fifteen clicks and fifteen "Are you
  sure?" boxes. **Close All Other PuTTY Windows** does it in one step and
  asks you once.
- **Missing a background session.** Background tabs show a dot when new
  output arrives (blue) or the bell rings (orange). You can see a finished build
  or a `tail -f` hit without switching to it.

![Activity markers on background tabs](puttyx/screenshots/activity.png)

## How to use it

| To | Do this |
|----|---------|
| Group two windows as tabs | Drag a PuTTY window by its **title bar** onto another PuTTY window's **title bar**. A blue *"Drop to combine into tabs"* highlight shows when you're on target. **Esc** cancels. |
| Add a window to a group | Drag it onto the group's title bar or tab strip. It is inserted where you drop it. |
| Merge two groups | Drag one group's title bar onto the other's. |
| Split a tab off | Drag the tab out of the strip. It becomes a normal window that follows the mouse, and you can drop it straight onto another window or group. You can also right-click it and choose *Detach Tab*. |
| Reorder tabs | Drag a tab left or right along the strip. |
| Switch tabs | Click a tab, or press **Ctrl+Tab** / **Ctrl+Shift+Tab**. |
| Close a tab | Use the tab's **×**, middle-click it, or right-click it and choose *Close Tab*. PuTTY's usual "Are you sure?" setting still applies. |
| Open a new session in a group | Click the **+** button or double-click an empty part of the strip. *New Session* and *Duplicate Session* from a tab's menu also open in that group. |
| Get a session's PuTTY menu | Right-click its tab. Ctrl+right-click in the terminal still works too. |
| Close every other session | Open the window or context menu and choose **Close All Other PuTTY Windows**. |
| Close the other tabs in a group | Right-click a tab and choose **Close Other Tabs**. |
| Go full screen | Press Alt+Enter (if enabled) or choose *Full Screen*. The whole group goes full screen. |
| Download a file from the server | Right-click the title bar or tab (or Ctrl+right-click in the terminal) and choose **Download File...**. Select files and click **Download**. |
| Upload a file to the server | Choose **Upload File...**, open the target folder, then click **Upload Files...** or drag files from Explorer onto the window. |

A group that's down to one tab turns back into an ordinary PuTTY window.

![Right-clicking a tab gives you that session's PuTTY menu](puttyx/screenshots/tab-menu.png)

### Close All Other PuTTY Windows

The command is in every PuTTY window's system menu and context menu.

- **What it closes:** all other PuTTYX sessions, both separate windows and tabs in any group. The window you chose it from stays open.
- **Confirmation:** if *"Warn before closing window"* is on (the default), it asks once for all of them, not once per session.
- **Busy sessions:** sessions that are showing a dialog (for example a host-key prompt) are closed cleanly as well.
- **Stock PuTTY windows:** an unmodified PuTTY gets an ordinary close request, so it still asks its own question.

### Upload File / Download File

Both commands are in every SSH session's system menu (right-click the title
bar), context menu (Ctrl+right-click in the terminal) and tab menu. They're
greyed out until the session has logged in.

- **The window:** a list of the server's files and folders with size, date and
  permissions. Double-click a folder to open it, use **Up** or Backspace to go
  back, or type a path into the path box. **Refresh** (F5) reloads.
- **Download:** select one or more files and click **Download** (or
  double-click a file). One file asks where to save it; several ask for a
  folder. Files arrive as `name.part` and are renamed when complete, so a
  cancelled download leaves nothing behind.
- **Upload:** open the folder you want on the server, then click **Upload
  Files...** or drag files from Explorer onto the window.
- **Existing files:** you're asked whether to replace or skip them. Errors such
  as "permission denied" are listed together at the end.
- **Progress:** a progress bar with the transfer speed, and a **Cancel** button.
- **No second login:** the transfer runs over the SSH connection the terminal
  already has, using PuTTY's own SFTP code, so however you logged in (keys,
  Pageant, MFA, a proxy) covers the transfer too. The server must allow SFTP,
  which almost all do.

## Install

### Option 1: installer (easiest)

Download `PuTTYX-<version>-setup.exe` from the
[latest release](../../releases/latest) and run it. It installs PuTTYX and
its tools (PuTTYgen, Pageant, PSFTP, Plink, PSCP, PuTTYtel) into
`C:\Program Files\PuTTYX`, adds a Start Menu folder and a desktop icon, and
can be removed from *Settings → Apps*. It installs next to an existing PuTTY
without touching it, and both share your saved sessions. Running a newer
installer upgrades in place.

The installer isn't code-signed, so Windows may show *"Windows protected your
PC"*. Click **More info → Run anyway**. Each release lists SHA-256 checksums
in `SHA256SUMS` if you want to verify the download.

For unattended installs: `PuTTYX-<version>-setup.exe /S` (optionally
`/D=C:\path`, which must come last), and `uninstall.exe /S` in the install
folder to remove it.

### Option 2: just the program

Download `putty.exe` (or the zip with all the tools) from the
[latest release](../../releases/latest) and run it from anywhere. It's a
single 64-bit executable with no extra DLLs.

### Option 3: replace your installed PuTTY

This makes your existing PuTTY Start Menu entry, desktop icon, taskbar pin and
`putty` on your PATH all open PuTTYX. Close PuTTY first, then from PowerShell
in the unzipped release zip (or in `puttyx\` of the source):

```powershell
powershell -ExecutionPolicy Bypass -File install-windows.ps1 -Source .\putty.exe
```

The script asks for admin rights through UAC, because it writes to
`C:\Program Files\PuTTY`. On the first run it keeps the original as
`putty-original.exe`. `restore-windows.ps1` puts the original back.
Only `putty.exe` is replaced; pscp, plink, pageant and puttygen are left alone.
Repairing or upgrading PuTTY with the official installer puts a stock
`putty.exe` back, so re-run the script afterwards.

## Build from source

You can cross-compile from Linux or WSL with MinGW-w64:

```bash
sudo apt-get install -y mingw-w64 cmake make perl
puttyx/build-windows.sh          # results in dist/
```

To build the installer as well (needs NSIS: `sudo apt-get install -y nsis`):

```bash
puttyx/build-installer.sh        # dist/PuTTYX-<version>-setup.exe
```

The installer script is `puttyx/installer/puttyx.nsi`; the version comes
from `version.h`.

Building on Windows with Visual Studio works the same way as upstream PuTTY
(`cmake` + `cmake --build`).

## How it works

You only need this if you want to hack on PuTTYX.

- **One process per session.** Every session still runs in its own
  `putty.exe` process, exactly as in PuTTY. An SSH connection can't be moved
  between processes, so tabs work by re-parenting the terminal windows of
  several processes into one frame window.
- **The tab frame.** The frame is owned by a small separate process,
  `putty.exe -tabhost …`. It's the same executable, and it starts
  automatically when you drop one window onto another. It has no network code.
- **Docking.** Terminal windows dock and undock *themselves*: they change
  their own styles and call `SetParent`. The frame only lays out, shows, hides
  and focuses its tabs and draws the tab strip.
- **Messaging.** All coordination goes through one registered window message
  (`PuTTYX.Tabs.Protocol.v1`).
- **Source files:**
  - `windows/tabs.h`: the protocol. Start here.
  - `windows/tabs.c`: drop-target detection, the drop highlight, and Close All Others.
  - `windows/tabhost.c`: the tab frame.
  - `windows/window.c`: the terminal side. The additions are a block at the end plus small hooks.
  - `windows/sftpbrowser.c`: the Upload/Download File window. It opens an
    extra SSH channel with the `sftp` subsystem on the live connection (small
    hooks in `ssh/ssh.c` and `ssh/mainchan.c`) and drives PuTTY's SFTP client
    code (`ssh/sftp.c`) from the GUI event loop.

### Known limitations

- **Grouping only works within one program.** `putty.exe` windows group with
  `putty.exe` windows, and `puttytel`/`pterm` only with their own kind. Stock
  PuTTY windows are never drop targets.
- **Elevation.** An elevated (administrator) PuTTY and a normal one can't be
  grouped, because Windows blocks messages between the two integrity levels.
- **Killing the tab frame closes its sessions.** If you kill the small tab-host
  process (for example from Task Manager), the sessions inside it end too,
  because Windows destroys child windows along with their parent. Each docked
  session notices within a second and exits cleanly instead of lingering
  invisibly with an open connection.
- **Hung sessions.** Windows makes a docked window share its frame's input
  queue, so a session whose process hangs can briefly stall input to the rest
  of its group.
- **File transfer is files only.** You can't upload or download whole folders,
  or rename and delete files on the server. It needs SSH-2 and a server that
  allows SFTP.
- **Dialogs pause the session.** While a file picker or a question from the
  file-transfer window is open, that session (terminal and transfers) pauses
  and catches up when you close it. If the server has a very short keep-alive
  timeout, don't leave one open for minutes.

## Credits and licence

PuTTY is copyright © 1997–2026 Simon Tatham and contributors and is
distributed under the MIT licence (see [LICENCE](LICENCE)). PuTTYX keeps that
licence. PuTTYX is **not** affiliated with or endorsed by the PuTTY
developers. Please report PuTTYX issues here, not to the PuTTY team.

The original PuTTY README is in [README](README).
