# v4 (explorer.exe only)
- setup_explorer.exe: fixed link error (PathFindFileNameW needs shlwapi: added include + -lshlwapi); step no longer hides failures; setup.log uploaded as artifact "setup-log".
- File Explorer: File tab now has buttons; Home tab is the default; double-click in the folder tree expands/collapses; icon/grid views re-announce all rows (folders) and never lack an image list.
- Start panel: hamburger strip now pushes the content aside instead of covering the app list; new Settings > Start: transparency slider, custom colour, optional background picture + strength.
- Taskbar: always-on-top re-asserted every 150 ms (also if the flag was lost or one of our own windows is above it).
- File dialog and Windows-10 title-bar buttons live in comdlg32/win32u (DLLs) - not part of this explorer-only build.

# v5 additions (WinShell port, explorer.exe only)
- Layout editor for taskbar (right-click bar > "Edit layout"): drag Start / tray / clock / notification / show-desktop to move, drag the bottom-right corner to resize, right-click for reset / hide / done. Offsets saved in the registry (El*Dx/Dy/Dw/Dh) and included in .eb backups.
- Layout editor for the Start panel (right-click Start button > "Edit Start panel layout"): user section, search box, app list, tiles, links. Esc or right-click > Done editing finishes.
- Taskbar pins: Move earlier / Move later.
- Not ported: dividers/categories, taskbar custom image buttons, title-bar auto-pin, animations, themes (.wstheme), quick-settings tile chooser.

# v6 additions (FileAngel port, explorer.c only)
- Own copy/move engine (paste, drag/drop, Copy to / Move to): progress window with percentage, current item and Cancel; same-name conflict window (Replace / Keep both / Skip / Cancel, "apply to all"); same-folder copy makes "name (2)"; a folder cannot be copied into itself; window flashes + beep when done in the background.
- Separate File Explorer options window (Options button / File tab / menu): General, View, Transfers, Icons, Archives & Backup, About pages. New settings: ask before copy/move, conflict policy, double-click empty space = up one folder (on/off).
- Icon changer: icon for a file type (all files with that extension), icon for all folders, icon for one item (shown in the list; stored with the existing icon overrides).
- Not ported (too large to merge blind): own Recycle Bin, Viewer window / document preview, Extract/Compress windows, Computer tab, draggable folder tabs, .fmb backup, modern icon set.
