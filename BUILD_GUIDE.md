# Custom explorer.exe for Winlator — build and install guide

## 0. Read this first

**None of this code has been compiled or run.** The sandbox I work in has no mingw-w64 and no Wine
headers, so the most I could do was a stub-header check that catches typos, undeclared variables and
wrong struct-member names in the new files (it passed). Real compiler errors against Wine's headers
are still possible. The workflow below uploads the full build log, so if anything fails, paste me
`build.log` and I can fix the exact line instead of guessing.

## 1. What is in this bundle

```
.github/workflows/build.yml        <- replaces your current workflow (same pipeline + safety checks)
setup/setup_explorer.c + .rc       <- source of setup_explorer.exe (built by the workflow, embeds everything)
                                      put your app.ico here too (it was not in the files you sent)
install_custom_explorer.bat        <- older script alternative to setup_explorer.exe
overlay/programs/explorer/
    appbar.c            unchanged (your original)
    desktop.c           unchanged (your original)
    explorer.c          changed   - contains the native File Explorer window (ribbon, navigation pane, details pane)
    explorer.manifest   unchanged
    explorer.rc         changed   - removed the old settings dialog, added a search-box string
    explorer_private.h  changed   - shared declarations + the settings structure
    resource.h          changed   - menu command IDs, string IDs
    Makefile.in         changed   - SOURCES now lists the new files
    systray.c           changed   - tray-icon code kept; taskbar buttons now live in taskbar.c
    startmenu.c         changed   - opens the Start panel; classic menu kept as a fallback
    settings.c          NEW       - settings, registry, pins/tiles lists, window-colour theme
    uiutil.c            NEW       - DIB canvas, blur, icons, image loading, glyphs, dialogs
    taskbar.c           NEW       - the whole taskbar (layout, drawing, mouse, auto-hide, clock...)
    startpanel.c        NEW       - Windows 10 style Start panel
    settingswnd.c       REWRITTEN - tabbed settings window (live preview)
```

`explorer.c` is now **changed** too: it contains the native File Explorer window (see FILE_MANAGER_NOTES.md) and
keeps an upgraded built-in window as the fallback (see FILE_MANAGER_NOTES.md).

New in this round: Windows 10 style Settings app and menus, rebuilt Start panel (layouts, views, tile sizes, shuffle, power column,
user section), desktop icon move/resize/picture, wallpaper, letter-tile icons, taskbar icon fix, always-on-top fix
(see START_PANEL_NOTES.md, DESKTOP_NOTES.md, TASKBAR_SETTINGS_NOTES.md).

Documentation: `TASKBAR_SETTINGS_NOTES.md` (every option + registry keys), `TASKBAR_WIN10_LOOK_NOTES.md`
(how the taskbar is drawn), `START_PANEL_NOTES.md`, `FILE_MANAGER_NOTES.md`.

## 2. Files I still do NOT need

Your upload of the `programs/explorer` sources was complete: `Makefile.in` lists exactly
appbar, desktop, explorer, startmenu, systray (+ rc and manifest) and all of them are here. No other
files are required to build explorer.exe.

## 3. Build it on GitHub (phone-friendly)

1. In your repo, add the `setup/` folder, and replace `overlay/programs/explorer/` with the folder from this bundle (every file,
   including the 5 new `.c` files — the workflow's first step fails early if a file listed in
   `Makefile.in` is missing).
2. Replace `.github/workflows/build.yml` with the one in this bundle.
   If you prefer to keep your own workflow, you only need its clone/overlay/configure/make steps to
   stay as they are: nothing new is required from the build environment (no extra apt packages, no
   new configure flags, no new import libraries).
3. Commit. The workflow runs on pushes touching `overlay/**`, or start it from **Actions → Build
   custom explorer.exe → Run workflow**.
4. When it finishes:
   * **Success** → download the artifact **explorer-exe**: `setup_explorer.exe` (installs everything),
     the loose `explorer_*.exe`, and `setup_explorer_x86.exe`.
   * **Failure** → download **build-logs**: `build.log` is the explorer build, `build_fm_x86.log` /
     `build_fm_x64.log` are the Files builds. Send me the red `error:` lines of the one that failed.
     The Files build is allowed to fail on its own: explorer.exe and the setup are still produced

Notes on the workflow: the build runs in parallel and, if it fails, is re-run serially so the first
real error is at the end of `build.log`. It also warns (does not fail) if a built file lacks the
"Wine builtin DLL" marker.

## 4. Install on Winlator

**Easiest: `setup_explorer.exe`** (from the `explorer-exe` artifact; it contains both explorer builds).

1. Copy `setup_explorer.exe` into the container (for example `C:\`) and run it from Winlator.
   (`setup_explorer_x86.exe` is the 32-bit twin for a plain 32-bit prefix.)
2. Press **Install custom explorer**, confirm, then **restart the container**.
3. **Restore original** puts every `explorer.exe.orig` back; **Reset settings** deletes the saved
   taskbar/Start settings. A log is written to `setup_explorer.log` next to the program.
4. Silent use: `setup_explorer.exe /install`, `/restore` or `/reset` (exit code 0 = success).

What setup does for safety: refuses to run outside Wine, checks that each embedded file is a valid PE
of the right architecture, backs each original up once, writes `explorer.exe.new` and renames it over the
target (the running explorer is never half-written), verifies sizes, and detects 32/64-bit prefixes.
It patches `C:\windows`, `system32`, `syswow64` and every `explorer.exe` found under `Z:\opt\wine\lib`.

**Crash protection inside explorer itself:** explorer marks "starting" in the registry and clears the
mark after the taskbar has been up for 6 seconds. If a start never gets that far (crash or kill), the
next start comes up with safe settings: glass, transparency, window theme, custom start image and
auto-hide off, classic Start menu on, bar back at the bottom. Pins and tiles are kept. (Stopping the
container within the first 6 seconds also counts as a failed start.)

`install_custom_explorer.bat` still works if you prefer a script (`... restore` to undo).

## 5. First-launch checklist

* Taskbar appears at the bottom, dark, with a 9-square Start button and a File Explorer shortcut.
* Click Start → the Start panel opens (power bar, search box, app list, tiles).
* Right-click empty taskbar space → quick toggles, position submenu, **Taskbar settings...**
* Drag the taskbar's inner edge to resize it; drag a taskbar button to reorder it.
* Open File Explorer from the taskbar or Start panel: your **Files** app opens (tabs, themes, ribbon, navigation
  pane...). Its side panel shows only the big icon and properties of the selected item.


## 6. If something goes wrong

* **Taskbar looks wrong after changing settings** — reset the settings:
  `reg delete "HKCU\Software\Wine\Explorer\Taskbar" /f` (in Wine's cmd), then restart the container.
* **Explorer crashes at startup** — run `install_custom_explorer.bat restore`, then send me the
  Wine log (`WINEDEBUG=err+all,warn+explorer` if you can set it in Winlator) together with what you
  were doing.
* **Start panel never opens** — tick *Use the classic Start menu* in Settings → Start (or set
  `ClassicStart` = 1 in the registry key above) while we investigate.
