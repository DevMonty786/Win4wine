# Desktop icons and wallpaper

* **Move**: drag a desktop icon anywhere. It snaps to the grid when *Align icons to the grid* is on
  (right-click the desktop, or Settings > Desktop). The position is remembered.
* **Change the picture**: right-click an icon > *Change icon picture...* and pick any .ico .bmp .png .jpg .gif.
  *Use the original icon* undoes it.
* **Resize**: right-click an icon > *Icon size* (32 / 48 / 64 / 96 / 128 / default) for that icon only;
  right-click the desktop > *View (icon size)* or hold **Ctrl** and turn the mouse wheel for all icons.
* **Reset icon positions**: right-click the desktop (or Settings > Desktop).
* **Wallpaper**: right-click the desktop > *Change wallpaper...* or Settings > Personalization > Background
  (any .bmp .png .jpg .gif; non-bitmaps are converted to a bitmap in your AppData folder; fit: fill / fit / stretch /
  tile / center).
* **Programs without an icon** show the first letter of their name on a coloured rounded square (the colour is
  derived from the name, so it is stable). The same tile is used in the taskbar and the Start panel.

Saved in `HKCU\Software\Wine\Explorer\DesktopIcons`: one value per icon (lower-case title) = `x|y|size|placed|image`.
Default size and grid: `DeskIconSize`, `DeskSnap` in `HKCU\Software\Wine\Explorer\Taskbar`.

# Selecting icons (like the Windows 10 desktop)
* **Drag a box** on empty desktop space to select every icon it touches; hold **Ctrl** or **Shift** to add to the selection.
* **Ctrl+click** toggles one icon, **Ctrl+A** selects all, **Esc** clears, **Enter** opens the selection, **Del** deletes it (recycle bin if available), **F5** refreshes.
* Dragging one selected icon moves the **whole selection**; right-click inside a selection keeps it (Open / Delete apply to all).
* Icon menu: Open, Open file location, Delete, Properties. Desktop menu: Sort by (Name / Item type / Date modified), Show desktop icons, Select all.
