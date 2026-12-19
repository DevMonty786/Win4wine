# Windows 10 file dialog, title bar buttons, auto reveal bar (this round)

## Files (overlay)
- `overlay/dlls/comdlg32/` - your uploaded comdlg32 sources; `itemdlg.c` and `filedlg.c` changed.
- `overlay/dlls/win32u/` - your uploaded win32u `defwnd.c` and `sysparams.c`, changed.
- `overlay/programs/explorer/` - `taskbar.c`, `startpanel.c`, `settings*.c`, `explorer_private.h`.

## File Open / Save dialog (comdlg32)
- `GetOpenFileName` / `GetSaveFileName` (A and W, no hook / template) now open the modern IFileDialog window.
  Programs that use their own hook or template keep the classic dialog. Switch back with
  `HKCU\Software\Wine\FileDialog` `Modern` = 0.
- Left pane: Recent files, Desktop, Documents, Pictures, Music, Videos, Downloads, This PC and the drives.
- Search box (top right): live search of the current folder (and sub-folders), Enter searches at once.
- Recent files = what you opened or saved; stored in `HKCU\Software\Wine\FileDialog` (`Recent0..19`, `Search0..19`)
  and in the system Recent folder. Suggestions drop down while typing in the File name box (recent files) and in the
  search box (earlier searches).
- Never compiled by the author. It is built in a separate, optional workflow step (log: `build_comdlg32.log`),
  so an error there cannot stop explorer.exe or setup from being built.

## Title bar buttons (win32u)
- Minimise / maximise (restore) / close are flat 46 x 30 cells with thin glyphs, grey hover, red close on hover.
- Switch off with `HKCU\Control Panel\Desktop\WindowMetrics` `Win10Titlebar` = 0.
- win32u is a core DLL. It must match the Wine build in your container. Setup installs it only if you tick it
  (default off), keeps `win32u.dll.orig`, and "Restore" puts it back. Log: `build_win32u.log`.

## Auto reveal bar
- Settings > Taskbar > "Show the reveal bar automatically when an app is maximized or full screen" (default on).
- While the foreground app is maximized / covers the screen the taskbar hides and the reveal bar is shown; it returns
  when you leave that app.

## Start panel
- Mouse wheel / dragging the app list now scrolls (a layout bug reset the scroll position every time).
- Folders of the Start menu appear as groups that open and close in the list like Windows 10.
- The user name / picture opens a menu.
- Applications stay behind the taskbar, reveal bar and Start panel (re-raised on every foreground change).

## Installer (setup_explorer.exe) - choose, replace, verify
- New page "Choose what to change": tick the files (explorer.exe, comdlg32.dll, win32u.dll, comctl32.dll, gdiplus.dll) and the
  folders (C:\windows\system32, syswow64, Z:\opt\wine\lib\wine\i386-windows, ...\x86_64-windows, found automatically).
- Order of work: back up each original once as `name.orig` -> write `name.new` and read it back -> swap it in
  (read-only flag cleared, old file moved aside if it is locked) -> read the real file back and compare byte for byte.
- A file that fails shows Retry / Ignore / Abort (switch off with "Ask me to retry..." or `/noretry`); Abort puts every
  file already replaced back from its `.orig`.
- DLL builds must carry Wine's "builtin DLL" mark and the right CPU type or Setup refuses them.
- Restore uses the same page and verifies each restored file.
- x86_64-unix (`*.so`) is never replaced on purpose: those files are host libraries built for the container and the
  changes here do not alter the syscall interface, so the container's own copies keep working.
- The workflow now also uploads `manual/` (windows/system32, syswow64, opt_wine_lib_wine/...) and `BUILD_REPORT.txt`
  with the CPU type, builtin mark and checksum of every built file.

## winsxs (C:\windows\winsxs)
Needed there: **comctl32.dll** (common controls 6.0: the `*microsoft.windows.common-controls_6595b64144ccf1df_6.0*` folders,
used by every program with a visual-styles manifest, also by the new File Explorer and file dialog) and **gdiplus.dll**
(`*microsoft.windows.gdiplus_6595b64144ccf1df*`). They are built unchanged from your uploaded sources. Setup lists
"C:\windows\winsxs" as one folder choice and only touches files that already exist there (`x86_` = 32-bit, `amd64_` = 64-bit).
Both are ticked off by default (advanced). Nothing else in winsxs is needed for these features.

## Stability / speed
- win32u: the title bar switch is read once per process (it was asked on every paint and metric query).
- comdlg32: every extra control is checked before use, a failed creation falls back to the plain dialog, system icon lookups are cached
  per file type, searches are limited to 300 results / 0.7 s.
- File Explorer: folders load with FindFirstFileEx (basic info, large fetch), icons are cached per file type, the list is emptied
  before its items are freed.

## File Explorer: new
ZIP (Share > Zip / Extract all, right-click menu; stored when compressing, stored + deflate when extracting, path-safe),
Undo (Ctrl+Z: rename, new item, move, copy, zip), drag and drop of the selection onto a folder in the list, the navigation pane or the
address bar (Ctrl = copy, Esc = cancel), Size all columns, Options, Clear Open/Save dialog history.

## WinShellFM removed
The Files (WinShellFM) app, its `winshellfm/` folder, workflow build step, setup entries and settings are gone. Setup (and the .bat) delete a
`winshellfm.exe` that an older install left in the Windows folders.

## Open / Save dialog - fast mode (this round)
- The slow shell view is no longer used. The dialog lists a folder itself (FindFirstFileEx, a virtual list, one icon lookup per file type), so
  opening folders and files is immediate. Back / Forward / Up / New folder, the file type box and the typed-path "browse" action all work on that list.
  `HKCU\Software\Wine\FileDialog\FastView` = 0 switches back to the shell view.
- Typing in the File name box drops down the recently opened / saved / selected files that match (plus files of the open folder); Up / Down / Enter / Esc work, a click picks one.
- Left pane: "Quick access" and "This PC" sections. "+ Add the current folder" pins the open folder; right-click a pinned folder to remove it.
  Drive labels are no longer read from the drives (that was slow).
- Bigger window, lighter left pane, Segoe UI font when present.

## Title bar (win32u)
White Windows 10 caption (grey text when inactive), flat 46 x 30 buttons, grey hover, red close. The earlier build step stopped before it started
(a grep inside `bash -e`); that is fixed, and `build_win32u.log` is always written now.

## Taskbar
Always raised above application windows: on every tick while another program has the focus, and at once when a window is shown or activated.
