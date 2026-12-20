# If the Winlator container does not start after Setup

Setup never deletes an original: every replaced file is kept next to it as `<name>.orig`.

1. Open Winlator's file manager (or any Android file manager with access to the container files).
2. Go to `.../imagefs/opt/wine/lib/wine/` (this is `Z:\opt\wine\lib\wine` inside the container).
3. In `x86_64-windows`, `i386-windows` and `x86_64-unix` look for `*.orig` files (`win32u.dll.orig`, `win32u.so.orig`, `comdlg32.dll.orig`,
   `comctl32.dll.orig`, `gdiplus.dll.orig`, `explorer.exe.orig`). For each one delete the new file and rename `.orig` back to the original name.
4. Do the same in `drive_c/windows/system32` and `syswow64` (and `winsxs` folders if you ticked comctl32 / gdiplus).
5. `win32u.dll` and `win32u.so` must always be restored together.

Quick checks that avoid the problem:
- Install one thing at a time and restart the container after each: first explorer.exe, then comdlg32.dll, last (only if you want it) win32u.
- win32u / comctl32 / gdiplus are core Wine DLLs. They only match if your container's Wine was built from the same source as the one this
  GitHub build uses (Wine 10.10 + your uploaded folders). If your Winlator build has other patches, leave them unticked.
- The File Explorer and Start menu run in safe mode automatically after a crash at start (glass, reveal bar and the always-on-top
  re-raising are switched off).
