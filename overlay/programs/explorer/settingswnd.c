/*
 * Explorer settings: a Windows 10 "Settings" style window.
 *
 *   Home page    big title, "Find a setting" search box, a grid of category tiles with icons.
 *   Category     left navigation list (with icons and an accent bar on the current one), a back
 *                button, a light page title, then sections made of toggle switches, sliders, drop-down
 *                boxes, colour swatches, buttons and list rows.
 *
 * Everything is drawn by this file on a DIB canvas (no stock controls except two edit boxes), so it looks
 * the same on every Wine setup. Every change is applied and saved immediately (live preview).
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>

#include "explorer_private.h"
#include "resource.h"

#ifndef EM_SETCUEBANNER
#define EM_SETCUEBANNER 0x1501
#endif
#ifndef GET_WHEEL_DELTA_WPARAM
#define GET_WHEEL_DELTA_WPARAM(w) ((short)HIWORD(w))
#endif
#ifndef WHEEL_DELTA
#define WHEEL_DELTA 120
#endif

#define SETTINGS_CLASS  L"WineExplorerSettings"
#define ID_EDIT_TEXT    1
#define ID_EDIT_SEARCH  2
#define S(x) ui_scale( x )

#define MAX_WIDGETS 200
#define MAX_RESULTS 40
#define CAT_COUNT   7

enum { W_HEADING, W_NOTE, W_TOGGLE, W_SLIDER, W_COMBO, W_COLOR, W_BUTTON, W_ROW, W_TEXT };

enum
{
    ACT_NONE, ACT_WALLPAPER, ACT_START_IMAGE, ACT_START_DEFAULT, ACT_USER_IMAGE, ACT_USER_IMAGE_CLEAR,
    ACT_SHUFFLE, ACT_PIN_ADD, ACT_PIN_REMOVE, ACT_TILE_ADD, ACT_TILE_REMOVE, ACT_LINK_ADD_BUILTIN,
    ACT_LINK_ADD_FILE, ACT_LINK_REMOVE, ACT_RESET, ACT_DESK_SIZE, ACT_DESK_RESETPOS,
    ACT_APP_LIST, ACT_APP_TILE, ACT_APP_PIN, ACT_APP_DESK, ACT_ICON_POWER, ACT_ICON_DOCS, ACT_ICON_PICS,
    ACT_ICON_SETTINGS, ACT_ICON_USER, ACT_ICON_MENU, ACT_ICON_RESET_ALL
};

struct widget
{
    int type;
    WCHAR label[200];
    int *value;                 /* toggle / slider / combo */
    COLORREF *color;
    WCHAR *text;                /* W_TEXT buffer */
    int text_max;
    int min, max;
    const WCHAR *suffix;
    const WCHAR *const *items;
    int nitems;
    int action, index, glyph;
    const int *dep;             /* enabled only while *dep == dep_val */
    int dep_val;
    RECT lab, ctl, aux;         /* content coordinates */
    int y, h;
};

struct result { int cat; WCHAR label[160]; };

static const WCHAR offset_marker[] = L"@offset";

static HWND win, edit_text, edit_search;
static HFONT f_title, f_head, f_body, f_small, f_tile;
static struct ui_canvas canvas;
static struct widget widgets[MAX_WIDGETS];
static int nwidgets;
static struct result results[MAX_RESULTS];
static int nresults;
static int cur_cat = -1;                 /* -1 = home page */
static int scroll, content_h;
static int hover_kind, hover_idx;        /* 0 none, 1 widget, 2 nav, 3 tile, 4 result, 5 back */
static int drag_widget = -1;
static int active_text = -1;             /* widget that owns edit_text */
static int tmp_desk_idx;
static WCHAR search_text[80];

static const struct { const WCHAR *name, *sub; int glyph; } cats[CAT_COUNT] =
{
    { L"Taskbar",          L"Position, size, auto-hide, icons, clock",        GLYPH_TASKBAR },
    { L"Personalization",  L"Background, colours, glass, window colours",     GLYPH_BRUSH },
    { L"Time & language",  L"Time zone, clock and date format",               GLYPH_CLOCK },
    { L"Start",            L"Layout, tiles, user picture, power column",      GLYPH_START },
    { L"Apps",             L"Pinned shortcuts, tiles, links, file manager",   GLYPH_APPS },
    { L"Desktop",          L"Icon size, grid, moving and resizing icons",     GLYPH_MONITOR },
    { L"About",            L"Reset settings and information",                 GLYPH_INFO },
};

static const WCHAR *const edge_names[]   = { L"Bottom", L"Top", L"Left", L"Right" };
static const WCHAR *const align_names[]  = { L"Start", L"Center", L"End" };
static const WCHAR *const style_names[]  = { L"Windows 10 dark", L"Windows 10 light", L"Accent colour", L"Classic" };
static const WCHAR *const sep_names[]    = { L"None", L"Thin", L"Medium", L"Bold" };
static const WCHAR *const ind_names[]    = { L"From the app icon", L"Random per app", L"Custom colour" };
static const WCHAR *const zone_names[]   = { L"India (IST, UTC+5:30)", L"System local time", L"UTC", L"Custom offset" };
static const WCHAR *const date_names[]   = { L"28-12-2026  (dd-MM-yyyy)", L"28/12/2026  (dd/MM/yyyy)", L"12/28/2026  (MM/dd/yyyy)",
                                             L"2026-12-28  (yyyy-MM-dd)", L"Mon, 28 Dec 2026" };
static const WCHAR *const theme_names[]  = { L"System default", L"Windows 10 light", L"Windows 10 dark", L"Accent colour" };
static const WCHAR *const wall_names[]   = { L"Fill", L"Fit", L"Stretch", L"Tile", L"Center" };
static const WCHAR *const layout_names[] = { L"App list left, tiles right", L"App list on top, tiles below", L"Tiles on top, app list below", L"App list right, tiles left" };
static const WCHAR *const view_names[]   = { L"List", L"Two columns", L"Grid of 4 icons", L"Grid of 5 icons", L"Tiles (random size and colour)" };
static const WCHAR *const pane_names[]   = { L"Tiles only", L"Links only", L"Tiles on top, links below", L"Links on top, tiles below" };
static const WCHAR *const power_names[]  = { L"Left (vertical)", L"Right (vertical)", L"Top (horizontal)", L"Bottom (horizontal)" };
static const WCHAR *const shape_names[]  = { L"Circle", L"Rounded square", L"Square" };
static const WCHAR *const desk_names[]   = { L"System default", L"Small (32)", L"Medium (48)", L"Large (64)", L"Extra large (96)", L"Huge (128)" };
static const int desk_sizes[]            = { 0, 32, 48, 64, 96, 128 };

/* ------------------------------------------------------------------ */
/* widget factory                                                       */
/* ------------------------------------------------------------------ */

static struct widget *add_widget( int type, const WCHAR *label )
{
    struct widget *w;

    if (nwidgets >= MAX_WIDGETS) return NULL;
    w = &widgets[nwidgets++];
    memset( w, 0, sizeof(*w) );
    w->type = type;
    lstrcpynW( w->label, label ? label : L"", ARRAY_SIZE(w->label) );
    return w;
}

static void heading( const WCHAR *t )                         { add_widget( W_HEADING, t ); }
static void note( const WCHAR *t )                            { add_widget( W_NOTE, t ); }

static struct widget *toggle( const WCHAR *t, int *v )
{
    struct widget *w = add_widget( W_TOGGLE, t );

    if (w) w->value = v;
    return w;
}

static struct widget *slider( const WCHAR *t, int *v, int min, int max, const WCHAR *suffix )
{
    struct widget *w = add_widget( W_SLIDER, t );

    if (w) { w->value = v; w->min = min; w->max = max; w->suffix = suffix; }
    return w;
}

static struct widget *combo( const WCHAR *t, int *v, const WCHAR *const *items, int n )
{
    struct widget *w = add_widget( W_COMBO, t );

    if (w) { w->value = v; w->items = items; w->nitems = n; }
    return w;
}

static struct widget *colorw( const WCHAR *t, COLORREF *c )
{
    struct widget *w = add_widget( W_COLOR, t );

    if (w) w->color = c;
    return w;
}

static struct widget *button( const WCHAR *t, int action, int glyph )
{
    struct widget *w = add_widget( W_BUTTON, t );

    if (w) { w->action = action; w->glyph = glyph; }
    return w;
}

static struct widget *row( const WCHAR *t, int glyph, int action, int index )
{
    struct widget *w = add_widget( W_ROW, t );

    if (w) { w->glyph = glyph; w->action = action; w->index = index; }
    return w;
}

static struct widget *textw( const WCHAR *t, WCHAR *buf, int max )
{
    struct widget *w = add_widget( W_TEXT, t );

    if (w) { w->text = buf; w->text_max = max; }
    return w;
}

static void depends( struct widget *w, const int *dep, int val )
{
    if (w) { w->dep = dep; w->dep_val = val; }
}

static BOOL widget_enabled( const struct widget *w )
{
    return !w->dep || *w->dep == w->dep_val;
}

static void link_text( const WCHAR *entry, WCHAR *out, int len )
{
    static const struct { const WCHAR *token, *label; } names[] =
    {
        { L"@computer", L"This PC" }, { L"@documents", L"Documents" }, { L"@pictures", L"Pictures" },
        { L"@downloads", L"Downloads" }, { L"@desktop", L"Desktop" }, { L"@control", L"Control Panel" },
        { L"@settings", L"Settings" },
    };
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(names); i++)
        if (!lstrcmpiW( entry, names[i].token )) { lstrcpynW( out, names[i].label, len ); return; }
    ui_display_name( entry, out, len );
}

/* ------------------------------------------------------------------ */
/* pages                                                                */
/* ------------------------------------------------------------------ */

static void build_taskbar(void)
{
    struct widget *w;

    heading( L"Position and size" );
    combo( L"Taskbar location on screen", &tb_cfg.edge, edge_names, 4 );
    slider( L"Taskbar height (width when it is on the left or right)", &tb_cfg.thickness, 24, 128, L" px" );
    slider( L"Taskbar length along the screen edge", &tb_cfg.length_pct, 30, 100, L" %" );
    combo( L"Where a shorter taskbar sits on the edge", &tb_cfg.placement, align_names, 3 );
    combo( L"Alignment of the Start button and app icons", &tb_cfg.item_align, align_names, 3 );

    heading( L"Behaviour" );
    toggle( L"Keep the taskbar above all windows, including maximized and full-screen apps", &tb_cfg.always_on_top );
    toggle( L"Automatically hide the taskbar", &tb_cfg.autohide );
    w = slider( L"Hide it again after", &tb_cfg.autohide_delay, 0, 30, L" s" );            depends( w, &tb_cfg.autohide, TRUE );
    w = toggle( L"Show a reveal bar while the taskbar is hidden", &tb_cfg.reveal_enabled ); depends( w, &tb_cfg.autohide, TRUE );
    toggle( L"Show the reveal bar automatically when an app is maximized or full screen", &tb_cfg.reveal_auto );
    w = slider( L"Reveal bar thickness", &tb_cfg.reveal_thickness, 1, 12, L" px" );         depends( w, &tb_cfg.reveal_enabled, TRUE );
    w = slider( L"Reveal bar length", &tb_cfg.reveal_length_pct, 5, 100, L" %" );           depends( w, &tb_cfg.reveal_enabled, TRUE );
    w = combo( L"Reveal bar position", &tb_cfg.reveal_align, align_names, 3 );              depends( w, &tb_cfg.reveal_enabled, TRUE );
    w = colorw( L"Reveal bar colour", &tb_cfg.reveal_color );                               depends( w, &tb_cfg.reveal_enabled, TRUE );

    heading( L"Taskbar items" );
    toggle( L"Show window titles next to the icons", &tb_cfg.show_titles );
    toggle( L"Show the clock", &tb_cfg.show_clock );
    w = toggle( L"Show the date under the time", &tb_cfg.show_date );                       depends( w, &tb_cfg.show_clock, TRUE );
    toggle( L"Show the 'show desktop' button", &tb_cfg.show_desktop_btn );
    toggle( L"Show system tray icons", &tb_cfg.show_tray );
    combo( L"Line between pinned shortcuts and running apps", &tb_cfg.separator, sep_names, 4 );

    heading( L"Line under running apps" );
    combo( L"Line colour", &tb_cfg.indicator_mode, ind_names, 3 );
    w = colorw( L"Custom line colour", &tb_cfg.indicator_color );                           depends( w, &tb_cfg.indicator_mode, TB_IND_CUSTOM );
    slider( L"Line thickness", &tb_cfg.indicator_thickness, 1, 6, L" px" );
    slider( L"Line length (100% covers the whole icon and title)", &tb_cfg.indicator_length_pct, 10, 100, L" %" );
}

static void build_personal(void)
{
    struct widget *w;

    heading( L"Background" );
    button( L"Choose a picture for the desktop...", ACT_WALLPAPER, GLYPH_PICTURE );
    combo( L"Choose a fit", &tb_cfg.wall_style, wall_names, 5 );
    if (tb_cfg.wallpaper[0]) note( tb_cfg.wallpaper );

    heading( L"Taskbar and Start colours" );
    combo( L"Taskbar style", &tb_cfg.style, style_names, 4 );
    toggle( L"Use a custom taskbar colour", &tb_cfg.custom_color );
    w = colorw( L"Taskbar colour", &tb_cfg.color );                                         depends( w, &tb_cfg.custom_color, TRUE );
    slider( L"Transparency", &tb_cfg.transparency, 0, 90, L" %" );
    toggle( L"Liquid glass effect (blurred, glossy)", &tb_cfg.glass );
    w = slider( L"Glass blur", &tb_cfg.glass_blur, 1, 12, L" px" );                         depends( w, &tb_cfg.glass, TRUE );
    colorw( L"Accent colour", &tb_cfg.accent );

    heading( L"Window title bars" );
    combo( L"Title bars and frames of all windows", &tb_cfg.window_theme, theme_names, 4 );
    note( L"Changes the title bar and frame colours of every window. The shape of the minimize / maximize / close buttons is drawn by Wine itself. 'System default' restores your colours." );
}

static void build_clock(void)
{
    struct widget *w;

    heading( L"Date and time" );
    combo( L"Time zone shown on the taskbar", &tb_cfg.clock_zone, zone_names, 4 );
    w = slider( L"Custom offset from UTC", &tb_cfg.clock_offset_min, -720, 840, offset_marker ); depends( w, &tb_cfg.clock_zone, TB_CLOCK_CUSTOM );
    toggle( L"24-hour clock", &tb_cfg.clock_24h );
    toggle( L"Show seconds", &tb_cfg.clock_seconds );
    combo( L"Date format", &tb_cfg.date_format, date_names, 5 );
    note( L"The default is Indian Standard Time. Wine cannot change the host's real clock, so this only changes what the taskbar and the calendar show." );
}

static void build_start(void)
{
    struct widget *w;

    heading( L"Layout" );
    combo( L"Start panel layout", &tb_cfg.sp_layout, layout_names, 4 );
    combo( L"All apps view", &tb_cfg.sp_list_mode, view_names, 5 );
    combo( L"Right pane", &tb_cfg.sp_pane_mode, pane_names, 4 );
    toggle( L"Random tile background colours", &tb_cfg.sp_random_colors );
    toggle( L"Collapse the app list", &tb_cfg.sp_list_collapsed );
    toggle( L"Collapse the tiles", &tb_cfg.sp_tiles_collapsed );
    toggle( L"Use the classic Start menu instead of the Start panel", &tb_cfg.classic_start );
    button( L"Shuffle the tiles: random size, position and colour", ACT_SHUFFLE, GLYPH_SHUFFLE );

    heading( L"Power column" );
    combo( L"Place the power column", &tb_cfg.sp_power_pos, power_names, 4 );
    toggle( L"Attach it to the screen edge when the taskbar is on the left", &tb_cfg.sp_power_attach );

    heading( L"User picture and name" );
    toggle( L"Show the user section in the Start panel", &tb_cfg.sp_show_user );
    toggle( L"Liquid glass on the Start panel (background only)", &tb_cfg.sp_glass );
    button( L"Choose a picture...", ACT_USER_IMAGE, GLYPH_PICTURE );
    button( L"Remove the picture", ACT_USER_IMAGE_CLEAR, GLYPH_CLOSE );
    combo( L"Picture shape", &tb_cfg.sp_user_shape, shape_names, 3 );
    slider( L"Picture size", &tb_cfg.sp_user_size, 24, 128, L" px" );
    textw( L"Name (empty = the Windows user name)", tb_cfg.sp_user_name, ARRAY_SIZE(tb_cfg.sp_user_name) );
    w = slider( L"Name size", &tb_cfg.sp_user_name_size, 10, 28, L" px" );
    (void)w;

    heading( L"Start button" );
    button( L"Choose an image for the Start button...", ACT_START_IMAGE, GLYPH_PICTURE );
    button( L"Use the default nine squares", ACT_START_DEFAULT, GLYPH_START );
    if (tb_cfg.start_image[0]) note( tb_cfg.start_image );
}

static void build_apps(void)
{
    WCHAR name[96];
    int i;

    heading( L"Taskbar shortcuts" );
    for (i = 0; i < tb_cfg.pin_count; i++)
    {
        ui_display_name( tb_cfg.pins[i], name, ARRAY_SIZE(name) );
        row( name, GLYPH_APPS, ACT_PIN_REMOVE, i );
    }
    button( L"Add a shortcut or program...", ACT_PIN_ADD, GLYPH_PIN );
    button( L"Add a custom app (any program or picture)...", ACT_APP_PIN, GLYPH_PIN );

    heading( L"Start tiles" );
    for (i = 0; i < tb_cfg.tile_count; i++)
    {
        ui_display_name( tb_cfg.tiles[i].path, name, ARRAY_SIZE(name) );
        row( name, GLYPH_START, ACT_TILE_REMOVE, i );
    }
    button( L"Add a tile...", ACT_TILE_ADD, GLYPH_PIN );
    button( L"Add a custom app as a tile...", ACT_APP_TILE, GLYPH_PIN );
    button( L"Add a custom app to the app list...", ACT_APP_LIST, GLYPH_PIN );
    button( L"Add a custom app to the desktop...", ACT_APP_DESK, GLYPH_PIN );
    heading( L"Start panel icons (power, documents, pictures...)" );
    button( L"Change the power button icon...", ACT_ICON_POWER, GLYPH_POWER );
    button( L"Change the documents icon...", ACT_ICON_DOCS, GLYPH_DOC );
    button( L"Change the pictures icon...", ACT_ICON_PICS, GLYPH_PICTURE );
    button( L"Change the settings icon...", ACT_ICON_SETTINGS, GLYPH_GEAR );
    button( L"Change the user icon...", ACT_ICON_USER, GLYPH_USER );
    button( L"Change the menu icon...", ACT_ICON_MENU, GLYPH_MENU );
    button( L"Use all original built-in icons", ACT_ICON_RESET_ALL, GLYPH_REFRESH );
    note( L"Drag tiles in the Start panel to move them, right-click a tile for its size (square 1-8, vertical or horizontal rectangle 1-5) and colour." );

    heading( L"Start links" );
    for (i = 0; i < tb_cfg.link_count; i++)
    {
        link_text( tb_cfg.links[i], name, ARRAY_SIZE(name) );
        row( name, GLYPH_FOLDER, ACT_LINK_REMOVE, i );
    }
    button( L"Add a built-in link...", ACT_LINK_ADD_BUILTIN, GLYPH_PIN );
    button( L"Add a program or file as a link...", ACT_LINK_ADD_FILE, GLYPH_RUN );

}

static void build_desktop(void)
{
    int i;

    heading( L"Desktop icons" );
    tmp_desk_idx = 0;
    for (i = 0; i < (int)ARRAY_SIZE(desk_sizes); i++)
        if (desk_sizes[i] == tb_cfg.desk_icon_size) tmp_desk_idx = i;
    {
        struct widget *w = combo( L"Icon size", &tmp_desk_idx, desk_names, 6 );

        if (w) w->action = ACT_DESK_SIZE;
    }
    toggle( L"Align icons to the grid when they are dropped", &tb_cfg.desk_snap );
    button( L"Reset icon positions", ACT_DESK_RESETPOS, GLYPH_REFRESH );
    note( L"Drag a desktop icon to move it. Right-click an icon to change its picture (any image file) or its size. Hold Ctrl and turn the mouse wheel to resize all icons. Right-click the desktop to change the wallpaper." );
}

static void build_about(void)
{
    heading( L"About" );
    note( L"Custom Wine explorer: Windows 10 style taskbar, Start panel, desktop and settings. the file manager is built in." );
    if (tb_safe_mode)
        note( L"The last start did not finish, so glass, transparency, window colours, the custom Start button and auto-hide were switched off. You can turn them back on in the other pages." );
    heading( L"Reset" );
    button( L"Reset every setting to its default", ACT_RESET, GLYPH_REFRESH );
}

static void build_page( int cat )
{
    nwidgets = 0;
    switch (cat)
    {
    case 0: build_taskbar(); break;
    case 1: build_personal(); break;
    case 2: build_clock(); break;
    case 3: build_start(); break;
    case 4: build_apps(); break;
    case 5: build_desktop(); break;
    case 6: build_about(); break;
    }
}

/* "Find a setting": every labelled setting of every page that contains the text */
static void collect_results(void)
{
    int c, i, j;

    nresults = 0;
    if (!search_text[0]) return;
    for (c = 0; c < CAT_COUNT; c++)
    {
        build_page( c );
        for (i = 0; i < nwidgets; i++)
        {
            WCHAR a[200], b[80];

            if (widgets[i].type == W_HEADING || widgets[i].type == W_NOTE || !widgets[i].label[0]) continue;
            lstrcpynW( a, widgets[i].label, ARRAY_SIZE(a) );
            lstrcpynW( b, search_text, ARRAY_SIZE(b) );
            CharLowerBuffW( a, lstrlenW( a ) );
            CharLowerBuffW( b, lstrlenW( b ) );
            if (!wcsstr( a, b ) || nresults >= MAX_RESULTS) continue;
            results[nresults].cat = c;
            lstrcpynW( results[nresults].label, widgets[i].label, ARRAY_SIZE(results[0].label) );
            for (j = 0; j < nresults; j++)     /* no duplicates */
                if (!lstrcmpW( results[j].label, results[nresults].label )) break;
            if (j == nresults) nresults++;
        }
    }
    build_page( cur_cat );
}

/* ------------------------------------------------------------------ */
/* layout                                                               */
/* ------------------------------------------------------------------ */

#define NAV_W        S( 260 )
#define VIEW_TOP     S( 96 )
#define HOME_TOP     S( 136 )

static void client_size( int *w, int *h )
{
    RECT rc;

    GetClientRect( win, &rc );
    *w = rc.right;
    *h = rc.bottom;
}

static int content_left(void)
{
    return NAV_W + S( 40 );
}

static int content_width( int W )
{
    return max( S( 260 ), min( S( 720 ), W - NAV_W - S( 80 ) ));
}

static void layout_widgets( int cw )
{
    HDC hdc = GetDC( NULL );
    HGDIOBJ old = SelectObject( hdc, f_small );
    int y = 0, i;

    for (i = 0; i < nwidgets; i++)
    {
        struct widget *w = &widgets[i];

        w->y = y;
        switch (w->type)
        {
        case W_HEADING:
            w->h = i == 0 ? S( 34 ) : S( 52 );
            SetRect( &w->lab, 0, y + w->h - S( 34 ), cw, y + w->h );
            break;
        case W_NOTE:
        {
            RECT m = { 0, 0, cw, 0 };

            DrawTextW( hdc, w->label, -1, &m, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX );
            w->h = m.bottom + S( 14 );
            SetRect( &w->lab, 0, y + S( 4 ), cw, y + S( 4 ) + m.bottom );
            break;
        }
        case W_TOGGLE:
            w->h = S( 48 );
            SetRect( &w->lab, 0, y, cw - S( 130 ), y + w->h );
            SetRect( &w->ctl, cw - S( 112 ), y + S( 14 ), cw - S( 112 ) + S( 44 ), y + S( 34 ));
            SetRect( &w->aux, w->ctl.right + S( 10 ), y, cw, y + w->h );
            break;
        case W_SLIDER:
            w->h = S( 66 );
            SetRect( &w->lab, 0, y, cw - S( 110 ), y + S( 28 ));
            SetRect( &w->aux, cw - S( 110 ), y, cw, y + S( 28 ));
            SetRect( &w->ctl, 0, y + S( 30 ), min( cw, S( 560 ) ), y + S( 56 ));
            break;
        case W_COMBO:
        case W_TEXT:
            w->h = S( 74 );
            SetRect( &w->lab, 0, y, cw, y + S( 28 ));
            SetRect( &w->ctl, 0, y + S( 30 ), min( cw, S( 340 ) ), y + S( 64 ));
            break;
        case W_COLOR:
            w->h = S( 48 );
            SetRect( &w->lab, 0, y, cw - S( 110 ), y + w->h );
            SetRect( &w->ctl, cw - S( 100 ), y + S( 10 ), cw - S( 20 ), y + S( 38 ));
            break;
        case W_BUTTON:
            w->h = S( 52 );
            SetRect( &w->ctl, 0, y + S( 6 ), min( cw, S( 460 ) ), y + S( 46 ));
            w->lab = w->ctl;
            break;
        case W_ROW:
            w->h = S( 48 );
            SetRect( &w->lab, S( 44 ), y, cw - S( 130 ), y + w->h );
            SetRect( &w->aux, 0, y + S( 6 ), S( 36 ), y + S( 42 ));
            SetRect( &w->ctl, cw - S( 116 ), y + S( 10 ), cw, y + S( 38 ));
            break;
        }
        y += w->h;
    }
    content_h = y + S( 30 );
    SelectObject( hdc, old );
    ReleaseDC( NULL, hdc );
}

static int viewport_top(void)
{
    return cur_cat < 0 ? HOME_TOP : VIEW_TOP;
}

static int max_scroll(void)
{
    int W, H;

    client_size( &W, &H );
    return max( 0, content_h - (H - viewport_top()) );
}

static RECT to_window( const RECT *r )
{
    RECT o = *r;
    int dx = cur_cat < 0 ? S( 40 ) : content_left(), dy = viewport_top() - scroll;

    OffsetRect( &o, dx, dy );
    return o;
}

/* the edit boxes sit on top of the canvas: keep them where the layout says */
static void position_edits(void)
{
    int W, H;
    BOOL show_search = cur_cat < 0;

    client_size( &W, &H );
    if (edit_search)
    {
        if (show_search)
            SetWindowPos( edit_search, NULL, S( 40 ) + S( 14 ), S( 84 ) + S( 8 ), min( S( 520 ), W - S( 80 ) ) - S( 28 ), S( 22 ),
                          SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW );
        else ShowWindow( edit_search, SW_HIDE );
    }
    if (edit_text)
    {
        BOOL shown = FALSE;

        if (cur_cat >= 0 && active_text >= 0 && active_text < nwidgets && widgets[active_text].type == W_TEXT)
        {
            RECT c = to_window( &widgets[active_text].ctl );

            if (c.top >= viewport_top() && c.bottom <= H)
            {
                SetWindowPos( edit_text, NULL, c.left + S( 8 ), c.top + S( 6 ), c.right - c.left - S( 16 ), S( 22 ),
                              SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW );
                shown = TRUE;
            }
        }
        if (!shown) ShowWindow( edit_text, SW_HIDE );
    }
}

static void focus_edit( HWND e )
{
    if (e && IsWindowVisible( e )) SetFocus( e );
}

static void force_foreground_win( HWND hwnd )
{
    HWND fg = GetForegroundWindow();
    DWORD me = GetCurrentThreadId(), other = fg ? GetWindowThreadProcessId( fg, NULL ) : 0;
    BOOL attached = other && other != me && AttachThreadInput( me, other, TRUE );

    SetForegroundWindow( hwnd );
    BringWindowToTop( hwnd );
    SetActiveWindow( hwnd );
    if (attached) AttachThreadInput( me, other, FALSE );
}

static void relayout(void)
{
    int W, H, i;

    client_size( &W, &H );
    if (cur_cat >= 0)
    {
        layout_widgets( content_width( W ));
        active_text = -1;
        for (i = 0; i < nwidgets; i++)
            if (widgets[i].type == W_TEXT) { active_text = i; break; }
        if (edit_text && active_text >= 0)
        {
            WCHAR cur[200];

            GetWindowTextW( edit_text, cur, ARRAY_SIZE(cur) );
            if (lstrcmpW( cur, widgets[active_text].text )) SetWindowTextW( edit_text, widgets[active_text].text );
        }
    }
    else
    {
        int cols = max( 1, (W - S( 80 )) / S( 340 )), rows;

        rows = (search_text[0] ? nresults : CAT_COUNT + cols - 1) / (search_text[0] ? 1 : cols);
        content_h = rows * (search_text[0] ? S( 56 ) : S( 108 )) + S( 30 );
    }
    scroll = max( 0, min( max_scroll(), scroll ));
    position_edits();
}

static void go_page( int cat )
{
    cur_cat = cat;
    scroll = 0;
    hover_kind = 0;
    drag_widget = -1;
    if (cat >= 0) build_page( cat );
    else collect_results();
    relayout();
    if (win) InvalidateRect( win, NULL, FALSE );
}

void settings_window_sync(void)
{
    if (!win) return;
    if (cur_cat >= 0) build_page( cur_cat );
    relayout();
    InvalidateRect( win, NULL, FALSE );
}

/* ------------------------------------------------------------------ */
/* painting                                                             */
/* ------------------------------------------------------------------ */

#define C_BG       RGB(255,255,255)
#define C_TEXT     RGB(0,0,0)
#define C_SUB      RGB(96,96,96)
#define C_BORDER   RGB(122,122,122)
#define C_HOVER    RGB(230,230,230)
#define C_BUTTON   RGB(204,204,204)
#define C_OFF      RGB(160,160,160)

static void value_text( const struct widget *w, WCHAR *out )
{
    if (w->suffix == offset_marker)
    {
        int v = *w->value, a = v < 0 ? -v : v;

        wsprintfW( out, L"UTC%c%d:%02d", v < 0 ? '-' : '+', a / 60, a % 60 );
    }
    else wsprintfW( out, L"%d%s", *w->value, w->suffix ? w->suffix : L"" );
}

static void frame_rect( const RECT *r, COLORREF border, COLORREF fill )
{
    RECT in = *r;

    ui_fill( &canvas, r, border, 255 );
    InflateRect( &in, -1, -1 );
    ui_fill( &canvas, &in, fill, 255 );
}

static void paint_widget_shapes( const struct widget *w, int idx )
{
    RECT c = to_window( &w->ctl );
    BOOL en = widget_enabled( w ), hot = hover_kind == 1 && hover_idx == idx;
    COLORREF acc = tb_cfg.accent;

    switch (w->type)
    {
    case W_TOGGLE:
    {
        BOOL on = *w->value != 0;
        int h = c.bottom - c.top, k = h - S( 8 );
        RECT knob;

        if (hot && en) { RECT row_rc = to_window( &w->lab ); row_rc.right = to_window( &w->aux ).right; ui_fill( &canvas, &row_rc, C_HOVER, 120 ); }
        if (on)
        {
            ui_fill_round( &canvas, &c, en ? acc : C_OFF, 255, h / 2 );
            SetRect( &knob, c.right - S( 4 ) - k - S( 1 ), c.top + S( 4 ), c.right - S( 4 ) - S( 1 ), c.top + S( 4 ) + k );
            ui_fill_round( &canvas, &knob, C_BG, 255, k / 2 );
        }
        else
        {
            RECT in = c;

            ui_fill_round( &canvas, &c, en ? RGB(90,90,90) : C_OFF, 255, h / 2 );
            InflateRect( &in, -S( 2 ), -S( 2 ) );
            ui_fill_round( &canvas, &in, C_BG, 255, (in.bottom - in.top) / 2 );
            SetRect( &knob, c.left + S( 4 ) + S( 1 ), c.top + S( 4 ), c.left + S( 4 ) + S( 1 ) + k, c.top + S( 4 ) + k );
            ui_fill_round( &canvas, &knob, en ? RGB(90,90,90) : C_OFF, 255, k / 2 );
        }
        break;
    }
    case W_SLIDER:
    {
        int tw = S( 10 ), span = c.right - c.left - tw, cy = (c.top + c.bottom) / 2;
        int pos = c.left + (*w->value - w->min) * span / max( 1, w->max - w->min );
        RECT rail, fill, thumb;

        SetRect( &rail, c.left + tw / 2, cy - S( 2 ), c.right - tw / 2, cy + S( 2 ));
        ui_fill( &canvas, &rail, en ? RGB(170,170,170) : RGB(210,210,210), 255 );
        fill = rail;
        fill.right = pos + tw / 2;
        ui_fill( &canvas, &fill, en ? acc : C_OFF, 255 );
        SetRect( &thumb, pos, cy - S( 11 ), pos + tw, cy + S( 11 ));
        ui_fill_round( &canvas, &thumb, !en ? C_OFF : (hot || drag_widget == idx ? acc : RGB(50,50,50)), 255, S( 4 ) );
        break;
    }
    case W_COMBO:
        frame_rect( &c, hot && en ? RGB(40,40,40) : (en ? C_BORDER : RGB(200,200,200)), hot && en ? RGB(245,245,245) : C_BG );
        break;
    case W_COLOR:
        frame_rect( &c, hot && en ? RGB(40,40,40) : C_BORDER, C_BG );
        {
            RECT in = c;

            InflateRect( &in, -S( 4 ), -S( 4 ) );
            ui_fill( &canvas, &in, w->color ? *w->color : RGB(0,0,0), 255 );
        }
        break;
    case W_BUTTON:
        ui_fill( &canvas, &c, hot && en ? RGB(188,188,188) : C_BUTTON, 255 );
        if (hot) frame_rect( &c, acc, hot ? RGB(188,188,188) : C_BUTTON );
        break;
    case W_ROW:
        ui_fill( &canvas, &c, hot ? RGB(188,188,188) : C_BUTTON, 255 );
        break;
    case W_TEXT:
        frame_rect( &c, C_BORDER, C_BG );
        break;
    }
}

static void paint_widget_text( HDC hdc, const struct widget *w, int idx )
{
    RECT lab = to_window( &w->lab ), c = to_window( &w->ctl ), aux = to_window( &w->aux );
    BOOL en = widget_enabled( w );
    COLORREF fg = en ? C_TEXT : RGB(150,150,150);
    HGDIOBJ old;
    WCHAR buf[64];

    SetBkMode( hdc, TRANSPARENT );
    switch (w->type)
    {
    case W_HEADING:
        old = SelectObject( hdc, f_head );
        SetTextColor( hdc, C_TEXT );
        DrawTextW( hdc, w->label, -1, &lab, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX );
        SelectObject( hdc, old );
        break;
    case W_NOTE:
        old = SelectObject( hdc, f_small );
        SetTextColor( hdc, C_SUB );
        DrawTextW( hdc, w->label, -1, &lab, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX );
        SelectObject( hdc, old );
        break;
    case W_TOGGLE:
        old = SelectObject( hdc, f_body );
        SetTextColor( hdc, fg );
        DrawTextW( hdc, w->label, -1, &lab, DT_LEFT | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS );
        DrawTextW( hdc, *w->value ? L"On" : L"Off", -1, &aux, DT_LEFT | DT_VCENTER | DT_SINGLELINE );
        SelectObject( hdc, old );
        break;
    case W_SLIDER:
        old = SelectObject( hdc, f_body );
        SetTextColor( hdc, fg );
        DrawTextW( hdc, w->label, -1, &lab, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        value_text( w, buf );
        SetTextColor( hdc, en ? C_SUB : RGB(150,150,150) );
        DrawTextW( hdc, buf, -1, &aux, DT_RIGHT | DT_VCENTER | DT_SINGLELINE );
        SelectObject( hdc, old );
        break;
    case W_COMBO:
    {
        RECT t = c;
        int sel = w->value ? *w->value : 0;

        old = SelectObject( hdc, f_body );
        SetTextColor( hdc, fg );
        DrawTextW( hdc, w->label, -1, &lab, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        t.left += S( 10 ); t.right -= S( 30 );
        if (sel >= 0 && sel < w->nitems)
            DrawTextW( hdc, w->items[sel], -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        SelectObject( hdc, old );
        ui_draw_glyph( hdc, GLYPH_DOWN, c.right - S( 16 ), (c.top + c.bottom) / 2, S( 16 ), fg );
        break;
    }
    case W_TEXT:
        old = SelectObject( hdc, f_body );
        SetTextColor( hdc, fg );
        DrawTextW( hdc, w->label, -1, &lab, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        SelectObject( hdc, old );
        break;
    case W_COLOR:
        old = SelectObject( hdc, f_body );
        SetTextColor( hdc, fg );
        DrawTextW( hdc, w->label, -1, &lab, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        SelectObject( hdc, old );
        break;
    case W_BUTTON:
    {
        RECT t = c;

        if (w->glyph != GLYPH_NONE) ui_draw_glyph( hdc, w->glyph, c.left + S( 22 ), (c.top + c.bottom) / 2, S( 18 ), C_TEXT );
        t.left += S( 44 ); t.right -= S( 8 );
        old = SelectObject( hdc, f_body );
        SetTextColor( hdc, C_TEXT );
        DrawTextW( hdc, w->label, -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        SelectObject( hdc, old );
        break;
    }
    case W_ROW:
        ui_draw_glyph( hdc, w->glyph, (aux.left + aux.right) / 2, (aux.top + aux.bottom) / 2, S( 22 ), C_TEXT );
        old = SelectObject( hdc, f_body );
        SetTextColor( hdc, C_TEXT );
        DrawTextW( hdc, w->label, -1, &lab, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        DrawTextW( hdc, L"Remove", -1, &c, DT_CENTER | DT_VCENTER | DT_SINGLELINE );
        SelectObject( hdc, old );
        break;
    }
    (void)idx;
}

static void paint_home( HDC hdc, int W, int H )
{
    int cols = max( 1, (W - S( 80 )) / S( 340 )), gap = S( 16 ), i;
    int tw = min( S( 380 ), (W - S( 80 ) - (cols - 1) * gap) / cols ), th = S( 92 );
    RECT box, view = { 0, HOME_TOP, W, H }, frame;
    HGDIOBJ old;

    /* search box frame (the edit control sits inside it) */
    SetRect( &frame, S( 40 ), S( 84 ), S( 40 ) + min( S( 520 ), W - S( 80 ) ), S( 84 ) + S( 36 ));
    frame_rect( &frame, C_BORDER, C_BG );

    if (!search_text[0])
        for (i = 0; i < CAT_COUNT; i++)
        {
            SetRect( &box, S( 40 ) + (i % cols) * (tw + gap), HOME_TOP - scroll + (i / cols) * (th + gap),
                     S( 40 ) + (i % cols) * (tw + gap) + tw, HOME_TOP - scroll + (i / cols) * (th + gap) + th );
            if (hover_kind == 3 && hover_idx == i)
            {
                RECT clipped;

                if (IntersectRect( &clipped, &box, &view )) ui_fill( &canvas, &clipped, C_HOVER, 255 );
            }
        }
    else
        for (i = 0; i < nresults; i++)
        {
            SetRect( &box, S( 40 ), HOME_TOP - scroll + i * S( 56 ), W - S( 40 ), HOME_TOP - scroll + (i + 1) * S( 56 ) );
            if (hover_kind == 4 && hover_idx == i)
            {
                RECT clipped;

                if (IntersectRect( &clipped, &box, &view )) ui_fill( &canvas, &clipped, C_HOVER, 255 );
            }
        }
    GdiFlush();

    SetBkMode( hdc, TRANSPARENT );
    old = SelectObject( hdc, f_title );
    SetTextColor( hdc, C_TEXT );
    {
        RECT t = { S( 40 ), S( 20 ), W - S( 40 ), S( 76 ) };

        DrawTextW( hdc, L"Settings", -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE );
    }
    SelectObject( hdc, old );
    ui_draw_glyph( hdc, GLYPH_SEARCH, frame.right - S( 20 ), (frame.top + frame.bottom) / 2, S( 18 ), C_SUB );

    SaveDC( hdc );
    IntersectClipRect( hdc, 0, HOME_TOP, W, H );
    if (!search_text[0])
        for (i = 0; i < CAT_COUNT; i++)
        {
            RECT t;
            int x = S( 40 ) + (i % cols) * (tw + gap), y = HOME_TOP - scroll + (i / cols) * (th + gap);

            ui_draw_glyph( hdc, cats[i].glyph, x + S( 36 ), y + th / 2, S( 36 ), C_TEXT );
            SetRect( &t, x + S( 76 ), y + S( 14 ), x + tw - S( 8 ), y + S( 40 ));
            old = SelectObject( hdc, f_tile );
            SetTextColor( hdc, C_TEXT );
            DrawTextW( hdc, cats[i].name, -1, &t, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
            SelectObject( hdc, old );
            SetRect( &t, x + S( 76 ), y + S( 42 ), x + tw - S( 8 ), y + th - S( 6 ));
            old = SelectObject( hdc, f_small );
            SetTextColor( hdc, C_SUB );
            DrawTextW( hdc, cats[i].sub, -1, &t, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX );
            SelectObject( hdc, old );
        }
    else
    {
        if (!nresults)
        {
            RECT t = { S( 40 ), HOME_TOP, W - S( 40 ), HOME_TOP + S( 40 ) };

            old = SelectObject( hdc, f_body );
            SetTextColor( hdc, C_SUB );
            DrawTextW( hdc, L"No settings found.", -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE );
            SelectObject( hdc, old );
        }
        for (i = 0; i < nresults; i++)
        {
            RECT t;
            int y = HOME_TOP - scroll + i * S( 56 );

            ui_draw_glyph( hdc, cats[results[i].cat].glyph, S( 40 ) + S( 24 ), y + S( 28 ), S( 24 ), C_TEXT );
            SetRect( &t, S( 40 ) + S( 56 ), y + S( 6 ), W - S( 48 ), y + S( 30 ));
            old = SelectObject( hdc, f_body );
            SetTextColor( hdc, C_TEXT );
            DrawTextW( hdc, results[i].label, -1, &t, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
            SelectObject( hdc, old );
            SetRect( &t, S( 40 ) + S( 56 ), y + S( 30 ), W - S( 48 ), y + S( 52 ));
            old = SelectObject( hdc, f_small );
            SetTextColor( hdc, C_SUB );
            DrawTextW( hdc, cats[results[i].cat].name, -1, &t, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS );
            SelectObject( hdc, old );
        }
    }
    RestoreDC( hdc, -1 );
}

static void paint_category( HDC hdc, int W, int H )
{
    int i, vt = VIEW_TOP;
    RECT r, view = { NAV_W, vt, W, H };
    HGDIOBJ old;

    /* back button and navigation list */
    SetRect( &r, S( 8 ), S( 8 ), S( 8 ) + S( 40 ), S( 8 ) + S( 40 ));
    if (hover_kind == 5) ui_fill_round( &canvas, &r, C_HOVER, 255, S( 20 ) );
    for (i = 0; i < CAT_COUNT; i++)
    {
        SetRect( &r, 0, S( 74 ) + i * S( 46 ), NAV_W - S( 8 ), S( 74 ) + i * S( 46 ) + S( 44 ));
        if (i == cur_cat || (hover_kind == 2 && hover_idx == i)) ui_fill( &canvas, &r, C_HOVER, 255 );
        if (i == cur_cat)
        {
            RECT bar = { 0, r.top + S( 10 ), S( 4 ), r.bottom - S( 10 ) };

            ui_fill( &canvas, &bar, tb_cfg.accent, 255 );
        }
    }
    {
        RECT sep = { NAV_W - 1, S( 8 ), NAV_W, H - S( 8 ) };

        ui_fill( &canvas, &sep, RGB(225,225,225), 255 );
    }

    for (i = 0; i < nwidgets; i++)
    {
        RECT wr = to_window( &widgets[i].ctl ), v;

        wr.top -= S( 12 ); wr.bottom += S( 12 );
        if (!IntersectRect( &v, &wr, &view )) continue;
        paint_widget_shapes( &widgets[i], i );
    }
    /* the shapes of widgets scrolled partly under the page title are covered again */
    {
        RECT top = { NAV_W, 0, W, vt };

        ui_fill( &canvas, &top, C_BG, 255 );
    }
    if (max_scroll() > 0)
    {
        int vh = H - vt, th = max( S( 30 ), vh * vh / max( 1, content_h ));
        int ty = vt + (vh - th) * scroll / max( 1, max_scroll() );
        RECT sb = { W - S( 8 ), ty, W - S( 4 ), ty + th };

        ui_fill_round( &canvas, &sb, RGB(150,150,150), 255, S( 2 ) );
    }
    GdiFlush();

    SetBkMode( hdc, TRANSPARENT );
    ui_draw_glyph( hdc, GLYPH_BACK, S( 28 ), S( 28 ), S( 20 ), C_TEXT );
    old = SelectObject( hdc, f_head );
    SetTextColor( hdc, C_TEXT );
    {
        RECT t = { S( 56 ), S( 14 ), NAV_W - S( 8 ), S( 50 ) };

        DrawTextW( hdc, L"Settings", -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE );
    }
    SelectObject( hdc, old );
    for (i = 0; i < CAT_COUNT; i++)
    {
        RECT t = { S( 56 ), S( 74 ) + i * S( 46 ), NAV_W - S( 12 ), S( 74 ) + i * S( 46 ) + S( 44 ) };

        ui_draw_glyph( hdc, cats[i].glyph, S( 28 ), t.top + S( 22 ), S( 20 ), C_TEXT );
        old = SelectObject( hdc, f_body );
        SetTextColor( hdc, C_TEXT );
        DrawTextW( hdc, cats[i].name, -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
        SelectObject( hdc, old );
    }

    SaveDC( hdc );
    IntersectClipRect( hdc, NAV_W, vt, W, H );
    for (i = 0; i < nwidgets; i++) paint_widget_text( hdc, &widgets[i], i );
    RestoreDC( hdc, -1 );

    old = SelectObject( hdc, f_title );
    SetTextColor( hdc, C_TEXT );
    {
        RECT t = { content_left(), S( 24 ), W - S( 24 ), vt - S( 8 ) };

        DrawTextW( hdc, cats[cur_cat].name, -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS );
    }
    SelectObject( hdc, old );
}

static void paint_window( HDC hdc )
{
    int W, H;
    RECT all;

    client_size( &W, &H );
    if (!ui_canvas_resize( &canvas, W, H )) return;
    SetRect( &all, 0, 0, W, H );
    ui_fill( &canvas, &all, C_BG, 255 );
    if (cur_cat < 0) paint_home( canvas.dc, W, H );
    else paint_category( canvas.dc, W, H );
    BitBlt( hdc, 0, 0, W, H, canvas.dc, 0, 0, SRCCOPY );
}

/* ------------------------------------------------------------------ */
/* input and actions                                                    */
/* ------------------------------------------------------------------ */

static BOOL in_rect( const RECT *r, int x, int y )
{
    return x >= r->left && x < r->right && y >= r->top && y < r->bottom;
}

/* kinds: 0 nothing, 1 widget, 2 navigation item, 3 home tile, 4 search result, 5 back button */
static void hit_test( int x, int y, int *kind, int *idx )
{
    int W, H, i;

    *kind = 0;
    *idx = -1;
    client_size( &W, &H );

    if (cur_cat >= 0)
    {
        RECT back = { S( 8 ), S( 8 ), S( 48 ), S( 48 ) };

        if (in_rect( &back, x, y )) { *kind = 5; return; }
        if (x < NAV_W)
        {
            for (i = 0; i < CAT_COUNT; i++)
            {
                RECT r = { 0, S( 74 ) + i * S( 46 ), NAV_W, S( 74 ) + i * S( 46 ) + S( 44 ) };

                if (in_rect( &r, x, y )) { *kind = 2; *idx = i; return; }
            }
            return;
        }
        if (y < VIEW_TOP) return;
        for (i = 0; i < nwidgets; i++)
        {
            const struct widget *w = &widgets[i];
            RECT c = to_window( &w->ctl );
            BOOL hit = FALSE;

            switch (w->type)
            {
            case W_TOGGLE:
            {
                RECT row = to_window( &w->lab );

                row.right = to_window( &w->aux ).right;
                hit = in_rect( &row, x, y ) || in_rect( &c, x, y );
                break;
            }
            case W_SLIDER:
                c.top -= S( 8 ); c.bottom += S( 8 );
                hit = in_rect( &c, x, y );
                break;
            case W_COMBO: case W_COLOR: case W_BUTTON: case W_ROW:
                hit = in_rect( &c, x, y );
                break;
            }
            if (hit && widget_enabled( w )) { *kind = 1; *idx = i; return; }
        }
        return;
    }

    /* home page */
    if (y < HOME_TOP) return;
    if (!search_text[0])
    {
        int cols = max( 1, (W - S( 80 )) / S( 340 )), gap = S( 16 );
        int tw = min( S( 380 ), (W - S( 80 ) - (cols - 1) * gap) / cols ), th = S( 92 );

        for (i = 0; i < CAT_COUNT; i++)
        {
            RECT r;

            SetRect( &r, S( 40 ) + (i % cols) * (tw + gap), HOME_TOP - scroll + (i / cols) * (th + gap),
                     S( 40 ) + (i % cols) * (tw + gap) + tw, HOME_TOP - scroll + (i / cols) * (th + gap) + th );
            if (in_rect( &r, x, y )) { *kind = 3; *idx = i; return; }
        }
    }
    else
        for (i = 0; i < nresults; i++)
        {
            RECT r = { S( 40 ), HOME_TOP - scroll + i * S( 56 ), W - S( 40 ), HOME_TOP - scroll + (i + 1) * S( 56 ) };

            if (in_rect( &r, x, y )) { *kind = 4; *idx = i; return; }
        }
}

static const WCHAR img_filter[] = L"Pictures (*.bmp;*.png;*.jpg;*.jpeg;*.gif;*.ico)\0*.bmp;*.png;*.jpg;*.jpeg;*.gif;*.ico\0All files (*.*)\0*.*\0\0";
static const WCHAR exe_filter[] = L"Programs and shortcuts (*.exe;*.lnk)\0*.exe;*.lnk\0All files (*.*)\0*.*\0\0";

static void rebuild_current(void)
{
    if (cur_cat >= 0) build_page( cur_cat );
    relayout();
    InvalidateRect( win, NULL, FALSE );
}

static void do_action( const struct widget *w, int x, int y )
{
    WCHAR path[MAX_PATH];
    int action = w->action, index = w->index;

    switch (action)
    {
    case ACT_WALLPAPER:
        if (ui_pick_wallpaper( win )) rebuild_current();
        break;
    case ACT_START_IMAGE:
        if (ui_browse_file( win, path, ARRAY_SIZE(path), img_filter ))
        {
            lstrcpynW( tb_cfg.start_image, path, MAX_PATH );
            tb_settings_apply();
            rebuild_current();
        }
        break;
    case ACT_START_DEFAULT:
        tb_cfg.start_image[0] = 0;
        tb_settings_apply();
        rebuild_current();
        break;
    case ACT_USER_IMAGE:
        if (ui_browse_file( win, path, ARRAY_SIZE(path), img_filter ))
        {
            lstrcpynW( tb_cfg.sp_user_image, path, MAX_PATH );
            tb_settings_apply();
        }
        break;
    case ACT_USER_IMAGE_CLEAR:
        tb_cfg.sp_user_image[0] = 0;
        tb_settings_apply();
        break;
    case ACT_SHUFFLE:
        tb_tiles_shuffle();
        tb_settings_apply();
        break;
    case ACT_PIN_ADD:
        if (ui_browse_file( win, path, ARRAY_SIZE(path), exe_filter ) && tb_pin_add( path )) { tb_settings_apply(); rebuild_current(); }
        break;
    case ACT_APP_LIST:
    case ACT_APP_TILE:
    case ACT_APP_PIN:
    case ACT_APP_DESK:
    {
        WCHAR lnk[MAX_PATH];

        if (ui_fake_app_create( win, action == ACT_APP_DESK ? CSIDL_DESKTOPDIRECTORY : CSIDL_PROGRAMS, lnk, ARRAY_SIZE(lnk) ))
        {
            if (action == ACT_APP_TILE) tb_tile_add( lnk );
            else if (action == ACT_APP_PIN) tb_pin_add( lnk );
            else if (action == ACT_APP_DESK) desktop_icons_changed();
            tb_settings_apply();
            rebuild_current();
        }
        break;
    }
    case ACT_ICON_POWER:    ui_choose_icon( win, L"@power" );     tb_settings_apply(); break;
    case ACT_ICON_DOCS:     ui_choose_icon( win, L"@documents" ); tb_settings_apply(); break;
    case ACT_ICON_PICS:     ui_choose_icon( win, L"@pictures" );  tb_settings_apply(); break;
    case ACT_ICON_SETTINGS: ui_choose_icon( win, L"@settings" );  tb_settings_apply(); break;
    case ACT_ICON_USER:     ui_choose_icon( win, L"@user" );      tb_settings_apply(); break;
    case ACT_ICON_MENU:     ui_choose_icon( win, L"@menu" );      tb_settings_apply(); break;
    case ACT_ICON_RESET_ALL:
    {
        static const WCHAR *const keys[] = { L"@power", L"@documents", L"@pictures", L"@settings", L"@user", L"@menu" };
        int k;

        for (k = 0; k < (int)ARRAY_SIZE(keys); k++) ui_icon_override_set( keys[k], NULL );
        tb_settings_apply();
        break;
    }
    case ACT_PIN_REMOVE:
        tb_pin_remove( index );
        tb_settings_apply();
        rebuild_current();
        break;
    case ACT_TILE_ADD:
        if (ui_browse_file( win, path, ARRAY_SIZE(path), exe_filter ) && tb_tile_add( path )) { tb_settings_apply(); rebuild_current(); }
        break;
    case ACT_TILE_REMOVE:
        tb_tile_remove( index );
        tb_settings_apply();
        rebuild_current();
        break;
    case ACT_LINK_ADD_BUILTIN:
    {
        static const struct { const WCHAR *token, *label; } names[] =
        {
            { L"@computer", L"This PC" }, { L"@documents", L"Documents" }, { L"@pictures", L"Pictures" },
            { L"@downloads", L"Downloads" }, { L"@desktop", L"Desktop" }, { L"@control", L"Control Panel" },
            { L"@settings", L"Settings" },
        };
        HMENU menu = CreatePopupMenu();
        unsigned int i;
        int cmd, count = 0;
        POINT pt = { x, y };

        for (i = 0; i < ARRAY_SIZE(names); i++)
        {
            int j;
            BOOL present = FALSE;

            for (j = 0; j < tb_cfg.link_count; j++)
                if (!lstrcmpiW( tb_cfg.links[j], names[i].token )) present = TRUE;
            if (!present) { AppendMenuW( menu, MF_STRING, 200 + i, names[i].label ); count++; }
        }
        ClientToScreen( win, &pt );
        cmd = count ? ui_track_menu( menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, win ) : 0;
        DestroyMenu( menu );
        if (cmd >= 200 && cmd < 200 + (int)ARRAY_SIZE(names) && tb_link_add( names[cmd - 200].token ))
        {
            tb_settings_apply();
            rebuild_current();
        }
        break;
    }
    case ACT_LINK_ADD_FILE:
        if (ui_browse_file( win, path, ARRAY_SIZE(path), exe_filter ) && tb_link_add( path )) { tb_settings_apply(); rebuild_current(); }
        break;
    case ACT_LINK_REMOVE:
        tb_link_remove( index );
        tb_settings_apply();
        rebuild_current();
        break;
    case ACT_RESET:
        if (MessageBoxW( win, L"Reset every taskbar, Start panel, desktop and appearance setting to its default?",
                         L"Reset settings", MB_YESNO | MB_ICONQUESTION ) == IDYES)
        {
            tb_settings_reset();
            tb_settings_apply();
            rebuild_current();
        }
        break;
    case ACT_DESK_RESETPOS:
        desktop_reset_positions();
        break;
    }
}

static void slider_from_x( struct widget *w, int x )
{
    RECT c = to_window( &w->ctl );
    int tw = S( 10 ), span = max( 1, c.right - c.left - tw );
    int v = w->min + (x - c.left - tw / 2) * (w->max - w->min) / span;

    v = max( w->min, min( w->max, v ));
    if (v != *w->value)
    {
        *w->value = v;
        tb_settings_apply();
        InvalidateRect( win, NULL, FALSE );
    }
}

static void activate_widget( int idx, int x, int y )
{
    struct widget *w = &widgets[idx];

    switch (w->type)
    {
    case W_TOGGLE:
        *w->value = !*w->value;
        tb_settings_apply();
        rebuild_current();
        break;
    case W_COMBO:
    {
        HMENU menu = CreatePopupMenu();
        RECT c = to_window( &w->ctl );
        POINT pt = { c.left, c.bottom };
        int i, cmd;

        for (i = 0; i < w->nitems; i++)
            AppendMenuW( menu, MF_STRING | (i == *w->value ? MF_CHECKED : 0), 100 + i, w->items[i] );
        ClientToScreen( win, &pt );
        cmd = ui_track_menu( menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, win );
        DestroyMenu( menu );
        if (cmd >= 100 && cmd < 100 + w->nitems)
        {
            *w->value = cmd - 100;
            if (w->action == ACT_DESK_SIZE) tb_cfg.desk_icon_size = desk_sizes[cmd - 100];
            tb_settings_apply();
            rebuild_current();
        }
        break;
    }
    case W_COLOR:
        if (w->color && ui_choose_color( win, w->color ))
        {
            tb_settings_apply();
            InvalidateRect( win, NULL, FALSE );
        }
        break;
    case W_BUTTON:
    case W_ROW:
        do_action( w, x, y );
        break;
    }
}

static int press_kind, press_idx;

static LRESULT CALLBACK settings_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_CREATE:
    {
        HINSTANCE inst = GetModuleHandleW( NULL );

        win = hwnd;
        f_title = ui_create_font( S( 28 ), FW_LIGHT );
        f_head  = ui_create_font( S( 18 ), FW_SEMIBOLD );
        f_body  = ui_create_font( S( 14 ), FW_NORMAL );
        f_small = ui_create_font( S( 12 ), FW_NORMAL );
        f_tile  = ui_create_font( S( 17 ), FW_NORMAL );

        edit_search = CreateWindowExW( 0, L"EDIT", NULL, WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd,
                                       (HMENU)ID_EDIT_SEARCH, inst, NULL );
        edit_text = CreateWindowExW( 0, L"EDIT", NULL, WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd,
                                     (HMENU)ID_EDIT_TEXT, inst, NULL );
        if (edit_search)
        {
            SendMessageW( edit_search, WM_SETFONT, (WPARAM)f_body, TRUE );
            SendMessageW( edit_search, EM_SETCUEBANNER, TRUE, (LPARAM)L"Find a setting" );
            SendMessageW( edit_search, EM_SETLIMITTEXT, ARRAY_SIZE(search_text) - 1, 0 );
        }
        if (edit_text) SendMessageW( edit_text, WM_SETFONT, (WPARAM)f_body, TRUE );
        return 0;
    }

    case WM_GETMINMAXINFO:
    {
        MINMAXINFO *mm = (MINMAXINFO *)lp;

        mm->ptMinTrackSize.x = min( S( 640 ), GetSystemMetrics( SM_CXSCREEN ) );
        mm->ptMinTrackSize.y = min( S( 460 ), GetSystemMetrics( SM_CYSCREEN ) );
        return 0;
    }

    case WM_SIZE:
        if (f_body) relayout();
        InvalidateRect( hwnd, NULL, FALSE );
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint( hwnd, &ps );

        paint_window( hdc );
        EndPaint( hwnd, &ps );
        return 0;
    }

    case WM_CTLCOLOREDIT:
        SetTextColor( (HDC)wp, C_TEXT );
        SetBkColor( (HDC)wp, C_BG );
        return (LRESULT)GetStockObject( WHITE_BRUSH );

    case WM_COMMAND:
        if (HIWORD( wp ) == EN_CHANGE)
        {
            if (LOWORD( wp ) == ID_EDIT_SEARCH)
            {
                GetWindowTextW( edit_search, search_text, ARRAY_SIZE(search_text) );
                collect_results();
                scroll = 0;
                relayout();
                InvalidateRect( hwnd, NULL, FALSE );
            }
            else if (LOWORD( wp ) == ID_EDIT_TEXT && active_text >= 0 && active_text < nwidgets && widgets[active_text].text)
            {
                GetWindowTextW( edit_text, widgets[active_text].text, widgets[active_text].text_max );
                tb_settings_apply();
            }
        }
        return 0;

    case WM_MEASUREITEM:
    case WM_DRAWITEM:
    {
        LRESULT res;

        if (ui_menu_handle( msg, lp, &res )) return res;
        break;
    }

    case WM_MOUSEMOVE:
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp ), kind, idx;
        static BOOL tracking;

        if (!tracking)
        {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            if (TrackMouseEvent( &tme )) tracking = TRUE;
        }
        if (drag_widget >= 0 && drag_widget < nwidgets)
        {
            slider_from_x( &widgets[drag_widget], x );
            return 0;
        }
        hit_test( x, y, &kind, &idx );
        if (kind != hover_kind || idx != hover_idx)
        {
            hover_kind = kind;
            hover_idx = idx;
            InvalidateRect( hwnd, NULL, FALSE );
        }
        (void)tracking;
        return 0;
    }

    case WM_MOUSELEAVE:
        hover_kind = 0;
        hover_idx = -1;
        InvalidateRect( hwnd, NULL, FALSE );
        {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_CANCEL, hwnd, 0 };
            TrackMouseEvent( &tme );
        }
        return 0;

    case WM_LBUTTONDOWN:
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp ), kind, idx;

        hit_test( x, y, &kind, &idx );
        press_kind = kind;
        press_idx = idx;
        if (kind == 1 && widgets[idx].type == W_TEXT) focus_edit( edit_text );
        else if (cur_cat < 0 && edit_search && IsWindowVisible( edit_search ))
        {
            RECT er;
            POINT pt = { x, y };

            GetWindowRect( edit_search, &er );
            MapWindowPoints( NULL, hwnd, (POINT *)&er, 2 );
            InflateRect( &er, S( 10 ), S( 8 ) );
            if (PtInRect( &er, pt )) focus_edit( edit_search );
        }
        if (kind == 1 && widgets[idx].type == W_SLIDER)
        {
            drag_widget = idx;
            SetCapture( hwnd );
            slider_from_x( &widgets[idx], x );
        }
        return 0;
    }

    case WM_LBUTTONUP:
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp ), kind, idx;

        if (drag_widget >= 0)
        {
            drag_widget = -1;
            ReleaseCapture();
            InvalidateRect( hwnd, NULL, FALSE );
            return 0;
        }
        hit_test( x, y, &kind, &idx );
        if (kind != press_kind || idx != press_idx) return 0;
        switch (kind)
        {
        case 1: activate_widget( idx, x, y ); break;
        case 2: go_page( idx ); break;
        case 3: go_page( idx ); break;
        case 4:
            search_text[0] = 0;
            if (edit_search) SetWindowTextW( edit_search, L"" );
            go_page( results[idx].cat );
            break;
        case 5: go_page( -1 ); break;
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        drag_widget = -1;
        return 0;

    case WM_MOUSEWHEEL:
    {
        int step = S( 70 ) * GET_WHEEL_DELTA_WPARAM( wp ) / WHEEL_DELTA;

        scroll = max( 0, min( max_scroll(), scroll - step ));
        position_edits();
        InvalidateRect( hwnd, NULL, FALSE );
        return 0;
    }

    case WM_SETFOCUS:
        if (cur_cat < 0) focus_edit( edit_search ); else focus_edit( edit_text );
        return 0;

    case WM_CHAR:
        if (wp >= 32)
        {
            HWND e = cur_cat < 0 ? edit_search : edit_text;

            if (e && IsWindowVisible( e )) { SetFocus( e ); SendMessageW( e, WM_CHAR, wp, lp ); }
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow( hwnd );
        return 0;

    case WM_DESTROY:
        if (f_title) DeleteObject( f_title );
        if (f_head)  DeleteObject( f_head );
        if (f_body)  DeleteObject( f_body );
        if (f_small) DeleteObject( f_small );
        if (f_tile)  DeleteObject( f_tile );
        f_title = f_head = f_body = f_small = f_tile = NULL;
        ui_canvas_free( &canvas );
        win = edit_text = edit_search = NULL;
        nwidgets = 0;
        search_text[0] = 0;
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

/* ------------------------------------------------------------------ */
/* entry point                                                          */
/* ------------------------------------------------------------------ */

void show_settings_window( HWND owner, int page )
{
    static BOOL registered;
    HINSTANCE inst = GetModuleHandleW( NULL );
    int sw = GetSystemMetrics( SM_CXSCREEN ), sh = GetSystemMetrics( SM_CYSCREEN ), w, h;
    DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    RECT rc;

    if (page < -1 || page >= CAT_COUNT) page = -1;

    if (win)
    {
        if (IsIconic( win )) ShowWindow( win, SW_RESTORE );
        go_page( page );
        ShowWindow( win, SW_SHOW );
        force_foreground_win( win );
        return;
    }

    if (!registered)
    {
        WNDCLASSEXW wc;
        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES };

        InitCommonControlsEx( &icc );
        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = settings_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
        wc.lpszClassName = SETTINGS_CLASS;
        if (!RegisterClassExW( &wc )) return;
        registered = TRUE;
    }

    w = min( S( 1000 ), sw * 92 / 100 );
    h = min( S( 680 ), sh * 90 / 100 );
    SetRect( &rc, 0, 0, w, h );
    AdjustWindowRect( &rc, style, FALSE );

    win = NULL;
    CreateWindowExW( 0, SETTINGS_CLASS, L"Settings", style, max( 0, (sw - (rc.right - rc.left)) / 2 ),
                     max( 0, (sh - (rc.bottom - rc.top)) / 2 ), rc.right - rc.left, rc.bottom - rc.top,
                     NULL, NULL, inst, NULL );
    if (!win) return;
    go_page( page );
    ShowWindow( win, SW_SHOW );
    force_foreground_win( win );
}
