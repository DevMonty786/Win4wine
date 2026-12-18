# How the taskbar is drawn

The first half of `systray.c` handles the tray-icon protocol (Shell_NotifyIcon, balloons). Everything visible
on the bar is now in the taskbar section of `systray.c`, painted by us into one off-screen 32-bit bitmap per repaint:

1. **Cached background** (rebuilt only when size, style, colour, transparency or wallpaper change)
   * solid: the style/custom colour;
   * transparent: a snapshot of the wallpaper under the bar (via `PaintDesktop` into a memory DC)
     blended with the colour at the chosen transparency;
   * **liquid glass**: the same snapshot is box-blurred first, tinted (at least 35 % see-through, so
     the effect is always visible), then given a soft highlight falling from the inner edge, a 1 px
     bright specular line on that edge and a thin dark rim on the screen edge;
   * classic style adds a white top highlight; other styles a faint 1 px inner border.
2. **Overlays** blended by hand: hover / pressed / active fills in the text colour at low alpha,
   the Start logo, the separator, the running-app lines, the show-desktop strip.
3. **Icons and text** drawn with GDI (Segoe UI if installed, otherwise the system message font).

Why by hand: no msimg32 (AlphaBlend), no layered windows. Both are unreliable on some Wine display
drivers; plain DIB sections work everywhere. Tray icons stay real child windows and erase themselves
from the cached background so they sit correctly on glass/transparent bars.

**Running-app line**: drawn on the screen-edge side of each button. Active window = the configured
length; other running windows = half of it. Colour per app: dominant colour of its icon (computed by
rendering the icon on black and on white to recover alpha), a stable random colour, or one custom colour.

**Window title bars**: Wine draws non-client areas itself, so the *Windows* tab only changes the
system colours (flat white / dark / accent, no gradient, flat 3D-face grey). Button shapes and
caption height are unchanged.

Limitations: glass blurs the wallpaper, not windows behind the bar; no hover animation; fixed Win10
metrics (not tied to Windows' own accent/theme settings).
