# Native File Explorer (explorer.exe) - ribbon window

The File Explorer window is part of `overlay/programs/explorer/explorer.c` (section "Native File Explorer window"), inside
explorer.exe. It replaces Wine's own folder window (Wine's window is only a last fallback if this one cannot be created).
The separate Files (WinShellFM) app has been removed from the project.

Look: Windows 10 File Explorer.
- Ribbon with **File / Home / Share / View** tabs (collapsible with the arrow, double-click a tab or Ctrl+F1).
- Navigation row: Back / Forward / Up, clickable **breadcrumb address bar** (click empty space to type a path), Refresh, **search box**
  (live filter; Enter searches sub-folders; Esc clears).
- **Navigation pane**: Quick access (Desktop, Documents, Pictures, Music, Videos + folders you pin), This PC with drives and folders; drag the splitter.
- File list: Details / Tiles / Large / Extra large / Small / List, sortable columns, natural name sort, rename (F2), rubber-band select.
- **Details pane** (Alt+P): big icon and properties (size, type, dates, attributes, location, drive usage). No file content preview.
- Status bar with item / selection counts and view buttons.

Commands: Copy, Cut, Paste, Paste shortcut, Copy path, Move to / Copy to, Delete (Recycle Bin; Shift+Del = permanent), Rename,
New folder, New text document, New shortcut, Properties, Open, Open with, Select all / none / invert, Create shortcut, Desktop shortcut,
Pin to Quick access, New window, Command prompt, Show hidden items, File name extensions.
Right-click menus for items, empty space and navigation pane folders. Keyboard: Ctrl+C/X/V/A, Del, F2, F5, F4 / Ctrl+L, Ctrl+E / Ctrl+F,
Ctrl+N, Ctrl+Shift+N, Ctrl+W, Alt+Left / Right / Up, Backspace, Enter.
The list refreshes by itself when the folder changes. View, sort, panes and window size are remembered
(`HKCU\Software\Wine\Explorer\FileManager`).

Not done: tabs, archives as folders, file preview, UNC/network browsing.
This code was never compiled or run by its author; send the first build log if it fails.

# File manager (File Explorer window) and file dialogs

**Which window opens?** The built-in File Explorer window.
Everything in the next section describes Wine's *built-in* window, which is now the **fallback** (used if
Files is missing, fails to start, or you switch to it in Settings > Start).

## File Explorer window - what changed in `explorer.c`

The original COM core (IExplorerBrowser hosting, navigation events, address-bar dropdown,
`SHOpenFolderAndSelectItems`, window de-duplication) is untouched. Everything below is additive and
guarded: if a part fails to create, the window still works as before.

* **Command row** with text next to the icons: Back, Forward, Up, **Refresh**, **New folder**,
  **View** (drop-down: Large icons / Small icons / List / Details). The old code passed a toolbar
  style as a window style by mistake; that is fixed. Rebar grippers removed for the flat look.
* **New folder** creates "New folder", "New folder (2)"... in the current folder and puts the new
  item into rename mode (real file-system folders only).
* **Status bar**: "N items" and "N items selected", refreshed 3x a second.
* **Keyboard**: Alt+Left / Alt+Right / Alt+Up (back / forward / up), F5 refresh, Ctrl+Shift+N new folder.
* **Look**: UI font (Segoe UI if installed, otherwise the system font) on the toolbar, address box and
  status bar; white client background; folder icon on the window and its taskbar button; default size
  900x560, never larger than 90 % x 85 % of the screen. The **Windows** tab of Settings recolours the
  frame and title bar.
* The browser area is now sized from the client rectangle minus the status bar (the old code used the
  outer window height).

Still not done: breadcrumb address bar, a search box, a details/preview pane, ribbon-style tabs, dark mode
for the file list. The left navigation pane is Wine's own (`EBO_SHOWFRAMES`).

## Open / Save dialogs - why explorer.exe cannot change them

The common file dialogs are not part of explorer.exe. The classic one lives in Wine's `comdlg32.dll`;
the Vista-style one is `comdlg32` (`itemdlg.c`) hosting `explorerframe.dll`. Every application loads
those DLLs itself, so replacing explorer.exe cannot restyle them.

What does carry over: the dialogs are ordinary windows, so the system colours and fonts set by the
**Windows** tab (title bar, frame, dialog face colour) apply to them too.

A real restyle would be a separate overlay of Wine's `dlls/comdlg32` (and possibly `explorerframe`),
built by the same workflow. That is a bigger and riskier change than anything here: a bug in it would
crash *every* program that opens a file dialog, and the crash guard in explorer cannot protect
other processes. Recommended only after this build is confirmed stable, as an opt-in DLL with its own
restore option in `setup_explorer.exe`.
