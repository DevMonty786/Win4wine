# FileAngel features in the built-in File Explorer (explorer.c) - status

Done (in `overlay/programs/explorer/explorer.c`):
- **Tabs** (Ctrl+T, Ctrl+W, Ctrl+Tab, middle-click closes, "+" button) and **session restore** (the open tabs come back).
- **Themes**: light / dark and 7 accent colours (View > Theme). **Striped rows**, **Ctrl + mouse wheel** zoom between list / details / icons.
- **Lock view for this folder** (layout + sort remembered per folder).
- **Preview** in the details pane: pictures (bmp, jpg, gif, png, ico) and text files. Documents and video are not previewed (as asked).
- **Properties window** with a pie chart of the drive, live folder size (files / folders), dates, read-only / hidden attributes.
- **Batch rename** ([N] name, [E] extension, [C] counter, [D] date, find / replace, letter case, live preview, conflicts checked, undoable).
- **Undo** (Ctrl+Z) for rename, batch rename, new item, move, copy, ZIP, restore.
- **ZIP** create / extract, **7-Zip / WinRAR** launch buttons (shown only when installed).
- **Game saves (.gs)**: Games > Back up (folder -> .gs with a manifest) and Restore (the old folder is moved aside, never deleted).
- **Winlator container backups (.wcb)**: Games > Back up container (skips `dosdevices`) / Restore .wcb.
- **Search history** drop-down while typing in the search box, **folder names** drop-down while typing a path,
  **Recent folders** in the navigation pane, right-click Back / Forward for the history list, drag and drop, type-to-find.

Not done (too large to add safely without a compiler): dual / quad panes, own Recycle Bin and conflict window, file rules / automation,
archives opened as folders, .wel encryption, layout editor, ribbon customisation, game library scan / notes, Office / video previews.

# Start menu
`startpanel.c` was merged into `startmenu.c` (one file, "part 1 Start panel" + "part 2 classic menu"); `Makefile.in` lists only `startmenu.c`.

# DLLs / installer
- Workflow builds: explorer.exe, comdlg32.dll, win32u.dll **and win32u.so** (x86_64-unix), comctl32.dll, gdiplus.dll (+ `manual/` folders and `BUILD_REPORT.txt`).
- Setup: tick files and folders; win32u.dll and win32u.so are always installed together; comctl32/gdiplus also go into the winsxs folders;
  optional `wfm.exe` makes Winlator's file manager button open this File Explorer.
- The recent-files drop-down while typing in the Open / Save dialog lives in **comdlg32.dll** (the dialog's own DLL), next to a drop-down button
  with the recently opened / saved / selected names.
