# Taskbar settings — every option

Open with: right-click empty taskbar space → **Taskbar settings...**, or Start panel → gear icon.
Every control applies and saves immediately (sliders give a live preview).

## Settings app (Windows 10 style)

Open with: right-click empty taskbar space > **Taskbar settings...**, the gear in the Start panel, or right-click the
desktop > Personalize. A home page shows a **Find a setting** box and category tiles with icons; each category has
a left navigation list, a back button and sections with toggle switches, sliders, drop-down boxes, colour swatches and
buttons. Every change is applied and saved immediately (live preview).

| Category | What is in it |
|---|---|
| **Taskbar** | location, height/length, placement, alignment, always on top, auto-hide + delay, reveal bar, titles, clock/date, show-desktop button, tray, separator, running-app line colour/thickness/length |
| **Personalization** | wallpaper (pick + fit), taskbar style/colour/transparency/glass/blur, accent colour, window title bars |
| **Time & language** | time zone (India default / system / UTC / custom), 12/24 h, seconds, date format |
| **Start** | layout, all-apps view, right pane, random tile colours, collapse, classic menu, shuffle, power column, user picture/name, Start button image |
| **Apps** | taskbar shortcuts, Start tiles, links, built-in File Explorer switch |
| **Desktop** | icon size, align to grid, reset positions (and how to move/resize icons) |
| **About** | information, reset to defaults |

Context menus (taskbar, Start panel, desktop, drop-downs) are drawn in the Windows 10 look: flat, with icons, check
marks and cascading sub-menus.

## Things you can do on the taskbar itself

* **Resize**: hover the bar's inner edge (cursor changes), drag, release.
* **Reorder**: drag a running-app button or a pinned shortcut left/right (up/down when vertical).
* **Pin**: right-click a running app → *Pin to taskbar*. Unpin: right-click the shortcut.
* **Show desktop**: the thin strip at the far end (click again to restore the windows).
* **Clock**: click for the calendar flyout; right-click → *Adjust date/time*.
* **Shift + right-click** a running app → that application's own system menu.

## Behaviours worth knowing

* **Right edge = mirrored**: icon on the right of each button, text right-aligned, running-app line on
  the right, Start panel mirrored (power bar on the right).
* **Vertical bars** show titles only when the bar is at least ~120 px wide; the clock uses a compact
  format when the bar is narrow.
* **Auto-hide**: the bar collapses after the delay once the pointer leaves it. With the reveal bar off,
  touching the screen edge brings it back; with it on, hover the visible strip. The bar never hides
  while a menu, the Start panel, the calendar or a drag is active.
* **Always on top**: every 150 ms, if a window of another program ended up above the bar (a full-screen game raising itself),
  the bar (or the reveal bar) is put back on top without being activated.
* **Work area**: when not auto-hiding, the bar asks Wine to reserve its strip (`SPI_SETWORKAREA`). If the driver ignores it
  (read back and checked), maximized windows that have a title bar are trimmed to stay above the bar; borderless
  full-screen windows are left alone on purpose.

## Registry (`HKCU\Software\Wine\Explorer\Taskbar`)

DWORD values unless noted. Delete the key to reset everything.

`Edge` 0 bottom/1 top/2 left/3 right · `Thickness` · `LengthPercent` · `Placement` 0/1/2 ·
`ItemAlign` 0/1/2 · `AlwaysOnTop` · `AutoHide` · `AutoHideDelay` · `RevealEnabled` ·
`RevealThickness` · `RevealLengthPercent` · `RevealAlign` · `RevealColor` (0x00BBGGRR) ·
`ShowTitles` · `ShowClock` · `ShowDate` · `ShowDesktopButton` · `ShowTray` · `Separator` 0–3 ·
`Style` 0 dark/1 light/2 accent/3 classic · `CustomColorOn` · `Color` · `Transparency` · `Glass` ·
`GlassBlur` · `Accent` · `IndicatorMode` 0 icon/1 random/2 custom · `IndicatorColor` ·
`IndicatorThickness` · `IndicatorLength` · `StartImage` (string) · `ClockZone` 0 India/1 system/2 UTC/
3 custom · `ClockOffsetMinutes` (signed) · `Clock24h` · `ClockSeconds` · `DateFormat` 0–4 ·
`SpLayout` · `SpListMode` · `SpPaneMode` · `SpListCollapsed` · `SpTilesCollapsed` · `SpRandomColors` · `SpSeed` ·
`SpPowerPos` · `SpPowerAttach` · `SpShowUser` · `SpUserSize` · `SpUserShape` · `SpUserNameSize` · `SpUserName` · `SpUserImage` ·
`DeskIconSize` · `DeskSnap` · `WallpaperStyle` · `WallpaperPath` · `LinksInitialized` ·
`ClassicStart` · `BuiltinFileManager` (1 = never use Files, always Wine's built-in window) ·
`FileManagerPath` (string, optional: full path of the Files exe to use instead of the installed one) ·
`WindowTheme` 0–3 · `PinsInitialized` · `TilesInitialized` · `Booting` (crash guard, managed by explorer).
Subkeys: `Pinned` (paths), `Tiles` (`<shape><level>|<colour hex or ->|<path>`; shape 0 square, 1 vertical,
2 horizontal) and `Links` (`@token` or a path).

## Known limitations

* Not compiled or tested yet (see BUILD_GUIDE.md section 0).
* Taskbar icons: a window's own icon is used when Wine allows it, else the icon of a Start-menu/desktop shortcut that starts
  the program, else the program file's icon, else a coloured letter tile.
* No hover tooltips on icon-only buttons, no window grouping, jump lists or thumbnail previews.
* A pinned shortcut is a launcher: it is not merged with, and does not show a line for, its running window.
* If Wine's display driver ignores `SPI_SETWORKAREA`, maximized windows may still overlap the bar.
* Primary monitor only.
* Wine cannot change the host's real clock; the clock setting changes only what is displayed.

## Notifications and quick actions button (Action Center)

A speech-bubble button sits between the clock and the show-desktop strip (Settings > Taskbar > "Show the notifications and
quick actions button"; registry `ShowActionCenter`). A badge shows the number of unread notifications.
Click it to open the flyout:
* **Notifications / messages**: every tray balloon (Shell_NotifyIcon) is kept here (newest first, last 30). Click one to dismiss it, "Clear all" empties the list.
* **Quick actions**: Wi-Fi, Bluetooth, Flight mode, Do not disturb, Night light, VPN. State is saved (`AcStates`).
  **Do not disturb really works**: tray pop-ups are suppressed and only stored in the list. The others are switches that
  are remembered but Wine has no radio/VPN/night-light to control.
* **Sliders**: brightness (remembered only) and volume (sets the wave-out volume through winmm when Wine allows it).
* **Footer**: battery percentage (or "Plugged in"), edit (opens Taskbar settings) and the settings gear.

## Backup and restore (.eb file)
Settings > About > Backup and restore, or right-click the desktop > "Back up all settings (.eb)..." / "Restore settings from a backup (.eb)...".
A .eb file holds everything under `HKCU\Software\Wine\Explorer` (taskbar, Start panel, tiles, pins, links, desktop icon positions / sizes / pictures,
custom icons, file manager), the wallpaper and colour values of `Control Panel\Desktop` and `Control Panel\Colors`, the shortcuts on the desktop and
every picture / icon file (.png .jpg .bmp .gif .ico, up to 32 MB each) those settings point to (wallpaper, Start button image, user picture, custom icons).
Restore first checks the whole file (nothing is changed if it is damaged), replaces `Software\Wine\Explorer`, writes the files back to their original
paths (desktop shortcuts into the current desktop folder), then reloads the settings. Only those registry keys and picture files can ever be written.

## Show open windows through a transparent bar (Settings > Personalization)
Off by default. When on (and Transparency > 0 or Liquid glass is on) the taskbar background is built from a screen capture of what lies under the bar,
not only the wallpaper. The capture is taken while the bar is hidden for ~0.1 s, only after the windows under the bar changed (open, move, close,
re-order) and settled for 0.4 s, so the bar flickers once then. The Start panel is captured once when it opens (it is not on screen yet, so no flicker).
If the display driver returns a blank capture the wallpaper is used instead. Safe mode switches this off too.
