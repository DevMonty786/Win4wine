/*
 * Copyright (C) 2008 Vincent Povirk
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

/*
 * startmenu.c - the Start menu of the custom explorer, in one file:
 *   part 1: the Windows 10 style Start panel (was startpanel.c)
 *   part 2: the classic popup Start menu, shortcut loading and the fallback
 */

#define COBJMACROS
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlguid.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include "wine/debug.h"
#include "wine/list.h"
#include "explorer_private.h"
#include "resource.h"

WINE_DEFAULT_DEBUG_CHANNEL(explorer);

/* ================================================================== */
/* Part 1 - Windows 10 style Start panel                                */
/* ================================================================== */

/*
 * Windows 10 style Start panel.
 *
 * Sections (every one can be moved / collapsed in the settings or with its own button):
 *   - power strip: menu, user folder, documents, pictures, settings, power. Left, right, top or bottom.
 *   - user section: picture (circle / rounded / square, any size) and name.
 *   - app list: search box + the Start Menu programs as a list, two columns, a grid of 4 or 5 icons, or
 *     tiles of random size and colour.
 *   - right pane: pinned tiles (square level 1-8, vertical / horizontal rectangle level 1-5, any colour,
 *     drag to move, right-click for the size menu, shuffle button) and/or quick links, in either order.
 *   Arrangements: list left | list top | tiles top | list right. The whole panel is mirrored when the
 *   taskbar is on the right edge.
 *
 * If anything goes wrong creating the panel, show_start_panel() returns FALSE and startmenu.c falls back
 * to the classic popup menu.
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

#ifndef EM_SETCUEBANNER
#define EM_SETCUEBANNER 0x1501
#endif
#ifndef GET_WHEEL_DELTA_WPARAM
#define GET_WHEEL_DELTA_WPARAM(w) ((short)HIWORD(w))
#endif
#ifndef WHEEL_DELTA
#define WHEEL_DELTA 120
#endif

#define ID_SEARCH_EDIT   1
#define TIMER_WATCH      1
#define WATCH_MS         100
#define SHOW_GRACE_MS    800
#define DRAG_START       5

#define S(x) ui_scale( x )

struct app_entry
{
    WCHAR name[96];
    WCHAR path[MAX_PATH];
    HICON icon;
    BOOL  icon_loaded;
    COLORREF color;            /* tile colour from the icon */
    BOOL  color_set;
    WCHAR group[64];           /* Start-menu folder (first level) the shortcut lives in, "" = none */
};

enum { BAR_MENU, BAR_USER, BAR_DOCS, BAR_PICS, BAR_SETTINGS, BAR_POWER, BAR_COUNT };
enum { CELL_APP, CELL_HEADER, CELL_FOLDER };
enum { HIT_NONE, HIT_BAR, HIT_USER, HIT_LCOLLAPSE, HIT_TCOLLAPSE, HIT_SHUFFLE, HIT_APP, HIT_TILE, HIT_LINK, HIT_FOLDER };

struct cell { RECT rc; int kind; int index; WCHAR letter; };
struct hit  { int kind; int index; };

static HWND panel, edit;
static WNDPROC edit_orig;
static HFONT font_ui, font_small, font_head, font_title;
static HBRUSH box_brush;
static struct ui_canvas cv;

static struct app_entry *entries;
static int n_entries, cap_entries;
static int *vis, n_vis;                 /* entries matching the search text, in order */
static struct cell *cells;
static int n_cells, cap_cells;
static DWORD last_scan, show_tick;

static HICON tile_icons[TB_MAX_TILES];
static BOOL  tile_loaded[TB_MAX_TILES];
static COLORREF tile_colors[TB_MAX_TILES];
static RECT tile_rc[TB_MAX_TILES];
static RECT link_rc[TB_MAX_LINKS];
static int app_content_h, tiles_content_h, links_content_h;

static int panel_w, panel_h, ncols;
static RECT r_bar_base, r_bar, r_user;
static RECT r_lhdr, r_lcollapse, r_search, r_lbody;
static RECT r_thdr, r_tcollapse, r_shuffle, r_tbody;
static RECT r_khdr, r_kbody;
static BOOL show_search, show_lbody, show_tbody, show_links;
static int list_scroll, tiles_scroll, links_scroll;

static struct hit hot;
static int sel_vis = -1;
static BOOL bar_expanded, menu_open, tracking, sb_dragging;

/* layout editor: drag an element of the panel to move it, drag its bottom-right corner to resize it */
static BOOL sp_edit, sp_ed_move, sp_ed_size;
static int sp_ed_el = -1;
static POINT sp_ed_last;
static int sp_edit_pick( int x, int y, BOOL *corner );
static BOOL pan_pending, panning;           /* drag the app list with the mouse or a finger */
static POINT pan_origin;
static int pan_start_scroll;
static int sb_grab;
static WCHAR filter[128];

/* tile drag */
static int drag_tile = -1, drop_tile = -1;
static BOOL tile_dragging;
static POINT drag_origin, drag_cursor;

/* user picture cache */
static DWORD *user_argb;
static int user_argb_size;
static WCHAR user_argb_path[MAX_PATH];

/* ------------------------------------------------------------------ */
/* basics                                                               */
/* ------------------------------------------------------------------ */

static BOOL mirrored(void)
{
    return tb_cfg.edge == TB_EDGE_RIGHT;
}

static void mirror_rect( RECT *rc )
{
    int l = panel_w - rc->right, r = panel_w - rc->left;

    rc->left = l;
    rc->right = r;
}

static COLORREF panel_bg(void)
{
    COLORREF base = tb_cfg.sp_use_color ? tb_cfg.sp_color : tb_base_color();

    if (tb_cfg.sp_use_color) return base;
    return ui_blend( base, ui_luma( base ) > 150 ? RGB(255,255,255) : RGB(0,0,0), 14 );
}

static COLORREF box_bg(void)
{
    return ui_luma( tb_base_color() ) > 150 ? RGB(255,255,255) : RGB(238,238,238);
}

/* the taskbar on the left edge may pull the power strip against the screen edge */
static int power_pos(void)
{
    if (tb_cfg.sp_power_attach && tb_cfg.edge == TB_EDGE_LEFT) return SP_POWER_LEFT;
    return tb_cfg.sp_power_pos;
}

static BOOL power_vertical(void)
{
    return power_pos() == SP_POWER_LEFT || power_pos() == SP_POWER_RIGHT;
}

static int bar_glyph( int idx )
{
    switch (idx)
    {
    case BAR_MENU:     return GLYPH_MENU;
    case BAR_USER:     return GLYPH_USER;
    case BAR_DOCS:     return GLYPH_DOC;
    case BAR_PICS:     return GLYPH_PICTURE;
    case BAR_SETTINGS: return GLYPH_GEAR;
    default:           return GLYPH_POWER;
    }
}

static const WCHAR *bar_label( int idx )
{
    switch (idx)
    {
    case BAR_MENU:     return L"START";
    case BAR_USER:     return L"User folder";
    case BAR_DOCS:     return L"Documents";
    case BAR_PICS:     return L"Pictures";
    case BAR_SETTINGS: return L"Settings";
    default:           return L"Power";
    }
}

static void get_bar_item_rect( int idx, RECT *rc )
{
    int t = S( tb_cfg.sp_rail_w );

    if (power_vertical())
    {
        int y = idx == BAR_MENU ? r_bar.top + S( 8 ) : r_bar.bottom - (BAR_COUNT - idx) * t;

        SetRect( rc, r_bar.left, y, r_bar.right, y + t );
    }
    else
    {
        int x = idx == BAR_MENU ? r_bar.left + S( 8 ) : r_bar.right - (BAR_COUNT - idx) * t;

        SetRect( rc, x, r_bar.top, x + t, r_bar.bottom );
    }
}

/* ------------------------------------------------------------------ */
/* app list data (scanning code kept from the earlier version)          */
/* ------------------------------------------------------------------ */

static void free_entries(void)
{
    int i;

    for (i = 0; i < n_entries; i++)
        if (entries[i].icon) DestroyIcon( entries[i].icon );
    free( entries );
    entries = NULL;
    n_entries = cap_entries = 0;
}

static void add_entry_g( const WCHAR *name, const WCHAR *path, const WCHAR *group )
{
    int i;

    for (i = 0; i < n_entries; i++)
        if (!lstrcmpiW( entries[i].name, name )) return;      /* user + common duplicates */

    if (n_entries == cap_entries)
    {
        int cap = cap_entries ? cap_entries * 2 : 64;
        struct app_entry *tmp = realloc( entries, cap * sizeof(*tmp) );

        if (!tmp) return;
        entries = tmp;
        cap_entries = cap;
    }
    memset( &entries[n_entries], 0, sizeof(entries[0]) );
    lstrcpynW( entries[n_entries].name, name, ARRAY_SIZE(entries[0].name) );
    lstrcpynW( entries[n_entries].path, path, MAX_PATH );
    if (group) lstrcpynW( entries[n_entries].group, group, ARRAY_SIZE(entries[0].group) );
    n_entries++;
}

static void add_entry( const WCHAR *name, const WCHAR *path )
{
    add_entry_g( name, path, NULL );
}

static void scan_dir( const WCHAR *dir, int depth, const WCHAR *group )
{
    WIN32_FIND_DATAW fd;
    WCHAR pattern[MAX_PATH];
    HANDLE h;

    if (lstrlenW( dir ) + 3 >= MAX_PATH) return;
    lstrcpyW( pattern, dir );
    lstrcatW( pattern, L"\\*" );
    if ((h = FindFirstFileW( pattern, &fd )) == INVALID_HANDLE_VALUE) return;

    do
    {
        WCHAR full[MAX_PATH], name[96];
        const WCHAR *dot;
        int len;

        if (fd.cFileName[0] == '.' && (!fd.cFileName[1] || (fd.cFileName[1] == '.' && !fd.cFileName[2])))
            continue;
        if (lstrlenW( dir ) + 1 + lstrlenW( fd.cFileName ) >= MAX_PATH) continue;
        lstrcpyW( full, dir );
        lstrcatW( full, L"\\" );
        lstrcatW( full, fd.cFileName );

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (depth < 4) scan_dir( full, depth + 1, depth == 0 ? fd.cFileName : group );
            continue;
        }
        dot = wcsrchr( fd.cFileName, '.' );
        if (!dot || lstrcmpiW( dot, L".lnk" )) continue;

        len = (int)(dot - fd.cFileName);
        if (len >= (int)ARRAY_SIZE(name)) len = ARRAY_SIZE(name) - 1;
        memcpy( name, fd.cFileName, len * sizeof(WCHAR) );
        name[len] = 0;
        if (StrStrIW( name, L"uninstall" )) continue;
        add_entry_g( name, full, group );
    }
    while (FindNextFileW( h, &fd ));
    FindClose( h );
}

static void add_builtin( const WCHAR *name, const WCHAR *exe )
{
    WCHAR path[MAX_PATH];

    if (!ExpandEnvironmentStringsW( exe, path, ARRAY_SIZE(path) )) return;
    if (GetFileAttributesW( path ) == INVALID_FILE_ATTRIBUTES) return;
    add_entry( name, path );
}

static int cmp_entries( const void *a, const void *b )
{
    return lstrcmpiW( ((const struct app_entry *)a)->name, ((const struct app_entry *)b)->name );
}

static void scan_start_menu(void)
{
    WCHAR path[MAX_PATH], self[MAX_PATH];

    free_entries();

    if (SUCCEEDED( SHGetFolderPathW( NULL, CSIDL_PROGRAMS, NULL, 0, path ))) scan_dir( path, 0, NULL );
    if (SUCCEEDED( SHGetFolderPathW( NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, path ))) scan_dir( path, 0, NULL );

    if (GetModuleFileNameW( NULL, self, ARRAY_SIZE(self) )) add_entry( L"File Explorer", self );
    add_builtin( L"Control Panel",      L"%SystemRoot%\\system32\\control.exe" );
    add_builtin( L"Notepad",            L"%SystemRoot%\\system32\\notepad.exe" );
    add_builtin( L"WordPad",            L"%SystemRoot%\\system32\\wordpad.exe" );
    add_builtin( L"Command Prompt",     L"%SystemRoot%\\system32\\cmd.exe" );
    add_builtin( L"Registry Editor",    L"%SystemRoot%\\regedit.exe" );
    add_builtin( L"Registry Editor",    L"%SystemRoot%\\system32\\regedit.exe" );
    add_builtin( L"Task Manager",       L"%SystemRoot%\\system32\\taskmgr.exe" );
    add_builtin( L"Wine Configuration", L"%SystemRoot%\\system32\\winecfg.exe" );
    add_builtin( L"Uninstaller",        L"%SystemRoot%\\system32\\uninstaller.exe" );

    if (n_entries > 1) qsort( entries, n_entries, sizeof(entries[0]), cmp_entries );
    last_scan = GetTickCount();
}

static HICON entry_icon( int i )
{
    if (!entries[i].icon_loaded)
    {
        entries[i].icon = ui_file_icon( entries[i].path, TRUE );
        entries[i].icon_loaded = TRUE;
    }
    return entries[i].icon;
}

static COLORREF entry_color( int i )
{
    if (!entries[i].color_set)
    {
        entries[i].color = ui_blend( ui_icon_color( entry_icon( i ) ), RGB(0,0,0), 38 );
        entries[i].color_set = TRUE;
    }
    return entries[i].color;
}

static WCHAR entry_letter( const WCHAR *name )
{
    WCHAR c = name[0];

    if (c >= 'a' && c <= 'z') c -= 32;
    return (c >= 'A' && c <= 'Z') ? c : '#';
}

static void apply_filter(void)
{
    int i;

    free( vis );
    vis = malloc( (size_t)(n_entries + 1) * sizeof(int) );
    n_vis = 0;
    list_scroll = 0;
    if (!vis) return;
    for (i = 0; i < n_entries; i++)
        if (!filter[0] || StrStrIW( entries[i].name, filter )) vis[n_vis++] = i;
    sel_vis = filter[0] && n_vis ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* tiles                                                                */
/* ------------------------------------------------------------------ */

static void free_tile_icons(void)
{
    int i;

    for (i = 0; i < TB_MAX_TILES; i++)
    {
        if (tile_icons[i]) DestroyIcon( tile_icons[i] );
        tile_icons[i] = NULL;
        tile_loaded[i] = FALSE;
    }
}

static HICON tile_icon( int i )
{
    if (!tile_loaded[i])
    {
        const struct tb_tile *t = &tb_cfg.tiles[i];

        tile_icons[i] = ui_file_icon( t->path, TRUE );
        tile_loaded[i] = TRUE;
        if (t->has_color) tile_colors[i] = t->color;
        else if (tb_cfg.sp_random_colors) tile_colors[i] = ui_blend( ui_hash_color( ui_hash_name( t->path ) ), RGB(0,0,0), 22 );
        else tile_colors[i] = ui_blend( ui_icon_color( tile_icons[i] ), RGB(0,0,0), 38 );
    }
    return tile_icons[i];
}

/* size in pixels of a tile: square level 1..8, vertical / horizontal rectangle level 1..5 */
static void tile_dims( int shape, int level, int max_w, int *w, int *h )
{
    int base = S( 40 + 24 * (level - 1) );

    switch (shape)
    {
    case TILE_SQUARE: *w = *h = S( 32 + 24 * (level - 1) ); break;
    case TILE_VRECT:  *w = base; *h = base * 2; break;
    default:          *w = base * 2; *h = base; break;
    }
    *w = *w * (50 + 5 * tb_cfg.tile_lv) / 100 * tb_cfg.tile_w_adj / 100;
    *h = *h * (50 + 5 * tb_cfg.tile_lv) / 100 * tb_cfg.tile_h_adj / 100;
    if (max_w > 0 && *w > max_w)
    {
        *h = *h * max_w / *w;
        *w = max_w;
    }
}

/* shelf packing: left to right, wrap when the next tile does not fit; returns the content height */
static int flow_layout( RECT *out, const int (*dims)[2], int n, const RECT *body, int scroll )
{
    int gap = S( 4 ), bw = body->right - body->left, x = 0, y = 0, row_h = 0, i;

    for (i = 0; i < n; i++)
    {
        int w = dims[i][0], h = dims[i][1];

        if (x > 0 && x + w > bw)
        {
            x = 0;
            y += row_h + gap;
            row_h = 0;
        }
        SetRect( &out[i], body->left + x, body->top + y - scroll, body->left + x + w, body->top + y + h - scroll );
        x += w + gap;
        if (h > row_h) row_h = h;
    }
    return y + row_h;
}

/* ------------------------------------------------------------------ */
/* quick links                                                          */
/* ------------------------------------------------------------------ */

struct link_info { const WCHAR *token; const WCHAR *label; int glyph; };

static const struct link_info link_infos[] =
{
    { L"@computer",  L"This PC",       GLYPH_MONITOR },
    { L"@documents", L"Documents",     GLYPH_DOC },
    { L"@pictures",  L"Pictures",      GLYPH_PICTURE },
    { L"@downloads", L"Downloads",     GLYPH_DOWN },
    { L"@desktop",   L"Desktop",       GLYPH_APPS },
    { L"@control",   L"Control Panel", GLYPH_GEAR },
    { L"@settings",  L"Settings",      GLYPH_GEAR },
};

static void link_label( const WCHAR *entry, WCHAR *out, int len, int *glyph )
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(link_infos); i++)
        if (!lstrcmpiW( entry, link_infos[i].token ))
        {
            lstrcpynW( out, link_infos[i].label, len );
            *glyph = link_infos[i].glyph;
            return;
        }
    ui_display_name( entry, out, len );
    *glyph = GetFileAttributesW( entry ) != INVALID_FILE_ATTRIBUTES &&
             (GetFileAttributesW( entry ) & FILE_ATTRIBUTE_DIRECTORY) ? GLYPH_FOLDER : GLYPH_RUN;
}

/* ------------------------------------------------------------------ */
/* user picture                                                         */
/* ------------------------------------------------------------------ */

static void user_display_name( WCHAR *out, int len )
{
    if (tb_cfg.sp_user_name[0]) lstrcpynW( out, tb_cfg.sp_user_name, len );
    else ui_user_name( out, len );
}

static const DWORD *user_picture( int size )
{
    static WCHAR failed_path[MAX_PATH];

    if (!tb_cfg.sp_user_image[0]) return NULL;
    if (user_argb && user_argb_size == size && !lstrcmpW( user_argb_path, tb_cfg.sp_user_image )) return user_argb;
    if (!lstrcmpW( failed_path, tb_cfg.sp_user_image )) return NULL;

    free( user_argb );
    user_argb = malloc( (size_t)size * size * sizeof(DWORD) );
    user_argb_size = size;
    lstrcpynW( user_argb_path, tb_cfg.sp_user_image, MAX_PATH );
    if (!user_argb || !ui_load_image_argb( tb_cfg.sp_user_image, size, user_argb ))
    {
        free( user_argb );
        user_argb = NULL;
        lstrcpynW( failed_path, tb_cfg.sp_user_image, MAX_PATH );
        return NULL;
    }
    failed_path[0] = 0;
    return user_argb;
}

/* coverage 0..4 of pixel (px,py) by the avatar shape, 2x2 sub-samples (antialiased edge) */
static int shape_cover( int px, int py, int size, int shape )
{
    int sx, sy, count = 0;
    int rr = shape == SP_SHAPE_CIRCLE ? 2 * size : (shape == SP_SHAPE_ROUNDED ? 4 * size / 6 : 0);

    for (sy = 0; sy < 2; sy++)
        for (sx = 0; sx < 2; sx++)
        {
            int X = 4 * px + 1 + 2 * sx, Y = 4 * py + 1 + 2 * sy, full = 4 * size, in = 1;

            if (shape == SP_SHAPE_CIRCLE)
                in = (X - 2 * size) * (X - 2 * size) + (Y - 2 * size) * (Y - 2 * size) <= 4 * size * size;
            else if (shape == SP_SHAPE_ROUNDED)
            {
                int cx = X < rr ? rr : (X > full - rr ? full - rr : X);
                int cy = Y < rr ? rr : (Y > full - rr ? full - rr : Y);

                in = (X - cx) * (X - cx) + (Y - cy) * (Y - cy) <= rr * rr;
            }
            count += in;
        }
    return count;
}

/* draws the avatar into the canvas; returns TRUE when it used a picture (else the caller adds a glyph) */
static BOOL draw_avatar( int x, int y, int size )
{
    const DWORD *pic = user_picture( size );
    int px, py;

    if (!pic)
    {
        RECT rc;
        int radius = tb_cfg.sp_user_shape == SP_SHAPE_CIRCLE ? size / 2 : (tb_cfg.sp_user_shape == SP_SHAPE_ROUNDED ? size / 6 : 0);

        SetRect( &rc, x, y, x + size, y + size );
        ui_fill_round( &cv, &rc, tb_cfg.accent, 255, radius );
        return FALSE;
    }
    for (py = 0; py < size; py++)
        for (px = 0; px < size; px++)
        {
            DWORD p = pic[py * size + px];
            int cover = shape_cover( px, py, size, tb_cfg.sp_user_shape ), a = (p >> 24) * cover / 4;

            if (a > 0) ui_blend_argb( &cv, x + px, y + py, &(DWORD){ (p & 0x00ffffff) | ((DWORD)a << 24) }, 1, 1 );
        }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* layout                                                               */
/* ------------------------------------------------------------------ */

static void free_cells(void)
{
    n_cells = 0;
}

static void add_cell( int kind, int index, WCHAR letter, int l, int t, int r, int b )
{
    if (n_cells == cap_cells)
    {
        int cap = cap_cells ? cap_cells * 2 : 128;
        struct cell *tmp = realloc( cells, cap * sizeof(*tmp) );

        if (!tmp) return;
        cells = tmp;
        cap_cells = cap;
    }
    cells[n_cells].kind = kind;
    cells[n_cells].index = index;
    cells[n_cells].letter = letter;
    SetRect( &cells[n_cells].rc, l, t, r, b );
    n_cells++;
}

/* ---- Windows 10 style groups: Start-menu folders open like an accordion inside the list ---- */
#define MAX_GROUPS 64
static WCHAR group_names[MAX_GROUPS][64];
static int   n_groups;
static WCHAR open_groups[MAX_GROUPS][64];
static int   n_open_groups;

static BOOL group_is_open( const WCHAR *name )
{
    int i;

    for (i = 0; i < n_open_groups; i++) if (!lstrcmpiW( open_groups[i], name )) return TRUE;
    return FALSE;
}

static void group_toggle( const WCHAR *name )
{
    int i;

    for (i = 0; i < n_open_groups; i++)
        if (!lstrcmpiW( open_groups[i], name ))
        {
            memmove( open_groups[i], open_groups[i + 1], (n_open_groups - i - 1) * sizeof(open_groups[0]) );
            n_open_groups--;
            return;
        }
    if (n_open_groups < MAX_GROUPS) lstrcpynW( open_groups[n_open_groups++], name, 64 );
}

static int group_id( const WCHAR *name )
{
    int i;

    for (i = 0; i < n_groups; i++) if (!lstrcmpiW( group_names[i], name )) return i;
    if (n_groups >= MAX_GROUPS) return -1;
    lstrcpynW( group_names[n_groups], name, 64 );
    return n_groups++;
}

struct list_item { int entry; int group; const WCHAR *key; };

static int cmp_list_items( const void *a, const void *b )
{
    return lstrcmpiW( ((const struct list_item *)a)->key, ((const struct list_item *)b)->key );
}

static int list_max_scroll(void)
{
    return max( 0, app_content_h - (r_lbody.bottom - r_lbody.top) );
}

static int tiles_max_scroll(void)
{
    return max( 0, tiles_content_h - (r_tbody.bottom - r_tbody.top) );
}

static int links_max_scroll(void)
{
    return max( 0, links_content_h - (r_kbody.bottom - r_kbody.top) );
}

/* positions of every app cell, tile and link inside the current regions and scroll offsets */
static void layout_cells_pass(void)
{
    int mode = tb_cfg.sp_list_mode, i;

    free_cells();
    app_content_h = tiles_content_h = links_content_h = 0;

    if (show_lbody)
    {
        int bw = r_lbody.right - r_lbody.left;

        if (mode == SP_VIEW_LIST)
        {
            WCHAR last = 0;
            int y = 0;
            struct list_item *li = malloc( (size_t)(n_vis + MAX_GROUPS + 1) * sizeof(*li) );
            int n_li = 0, k;

            n_groups = 0;
            if (li)
            {
                for (i = 0; i < n_vis; i++)
                {
                    int e = vis[i];

                    if (!filter[0] && entries[e].group[0])
                    {
                        int g = group_id( entries[e].group );

                        if (g >= 0)
                        {
                            for (k = 0; k < n_li; k++) if (li[k].group == g) break;
                            if (k == n_li) { li[n_li].entry = -1; li[n_li].group = g; li[n_li].key = group_names[g]; n_li++; }
                            continue;
                        }
                    }
                    li[n_li].entry = e; li[n_li].group = -1; li[n_li].key = entries[e].name; n_li++;
                }
                if (!filter[0]) qsort( li, n_li, sizeof(*li), cmp_list_items );

                for (k = 0; k < n_li; k++)
                {
                    WCHAR letter = entry_letter( li[k].key );
                    int e = li[k].entry;

                    if (!filter[0] && letter != last)
                    {
                        add_cell( CELL_HEADER, e >= 0 ? e : 0, letter, r_lbody.left, r_lbody.top + y - list_scroll,
                                  r_lbody.right, r_lbody.top + y + S( 30 ) - list_scroll );
                        y += S( 30 );
                        last = letter;
                    }
                    if (e >= 0)
                    {
                        add_cell( CELL_APP, e, 0, r_lbody.left, r_lbody.top + y - list_scroll, r_lbody.right,
                                  r_lbody.top + y + S( tb_cfg.sp_row_h ) - list_scroll );
                        y += S( tb_cfg.sp_row_h );
                        continue;
                    }
                    add_cell( CELL_FOLDER, li[k].group, 0, r_lbody.left, r_lbody.top + y - list_scroll, r_lbody.right,
                              r_lbody.top + y + S( tb_cfg.sp_row_h ) - list_scroll );
                    y += S( tb_cfg.sp_row_h );
                    if (group_is_open( group_names[li[k].group] ))
                        for (i = 0; i < n_vis; i++)
                            if (!lstrcmpiW( entries[vis[i]].group, group_names[li[k].group] ))
                            {
                                add_cell( CELL_APP, vis[i], 1, r_lbody.left, r_lbody.top + y - list_scroll, r_lbody.right,
                                          r_lbody.top + y + S( 38 ) - list_scroll );
                                y += S( 38 );
                            }
                }
            }
            free( li );
            app_content_h = y;
        }
        else if (mode == SP_VIEW_2COL || mode == SP_VIEW_GRID2 || mode == SP_VIEW_GRID3 || mode == SP_VIEW_GRID4 || mode == SP_VIEW_GRID5)
        {
            int cols = mode == SP_VIEW_2COL ? 2 : (mode == SP_VIEW_GRID2 ? 2 : (mode == SP_VIEW_GRID3 ? 3 : (mode == SP_VIEW_GRID4 ? 4 : 5)));
            int cw = max( 1, bw / cols), rh = mode == SP_VIEW_2COL ? S( 44 ) : S( 84 );

            for (i = 0; i < n_vis; i++)
            {
                int col = i % cols, row = i / cols;

                add_cell( CELL_APP, vis[i], 0, r_lbody.left + col * cw, r_lbody.top + row * rh - list_scroll,
                          r_lbody.left + (col + 1) * cw, r_lbody.top + (row + 1) * rh - list_scroll );
            }
            app_content_h = ((n_vis + cols - 1) / cols) * rh;
        }
        else    /* random tiles */
        {
            int (*dims)[2] = malloc( (size_t)(n_vis + 1) * sizeof(*dims) );
            RECT *rcs = malloc( (size_t)(n_vis + 1) * sizeof(RECT) );

            if (dims && rcs)
            {
                for (i = 0; i < n_vis; i++)
                {
                    UINT h = ui_hash_name( entries[vis[i]].name ) ^ (tb_cfg.sp_seed * 2654435761u);
                    int shape = h % 6 < 3 ? TILE_SQUARE : (h % 6 == 3 ? TILE_VRECT : TILE_HRECT);
                    int level = shape == TILE_SQUARE ? 2 + (h >> 8) % 4 : 2 + (h >> 8) % 3;

                    tile_dims( shape, level, bw, &dims[i][0], &dims[i][1] );
                }
                app_content_h = flow_layout( rcs, (const int (*)[2])dims, n_vis, &r_lbody, list_scroll );
                for (i = 0; i < n_vis; i++)
                    add_cell( CELL_APP, vis[i], 0, rcs[i].left, rcs[i].top, rcs[i].right, rcs[i].bottom );
            }
            free( dims );
            free( rcs );
        }
        list_scroll = max( 0, min( list_max_scroll(), list_scroll ));
    }

    if (show_tbody)
    {
        int (*dims)[2] = malloc( (size_t)(tb_cfg.tile_count + 1) * sizeof(*dims) );

        if (dims)
        {
            for (i = 0; i < tb_cfg.tile_count; i++)
                tile_dims( tb_cfg.tiles[i].shape, tb_cfg.tiles[i].level, r_tbody.right - r_tbody.left,
                           &dims[i][0], &dims[i][1] );
            tiles_content_h = flow_layout( tile_rc, (const int (*)[2])dims, tb_cfg.tile_count, &r_tbody, tiles_scroll );
            tiles_scroll = max( 0, min( tiles_max_scroll(), tiles_scroll ));
            free( dims );
        }
    }
    else for (i = 0; i < tb_cfg.tile_count; i++) SetRectEmpty( &tile_rc[i] );

    if (show_links)
    {
        int rh = S( tb_cfg.sp_row_h );

        for (i = 0; i < tb_cfg.link_count; i++)
            SetRect( &link_rc[i], r_kbody.left, r_kbody.top + i * rh - links_scroll, r_kbody.right,
                     r_kbody.top + (i + 1) * rh - links_scroll );
        links_content_h = tb_cfg.link_count * rh;
        links_scroll = max( 0, min( links_max_scroll(), links_scroll ));
    }
    else for (i = 0; i < tb_cfg.link_count; i++) SetRectEmpty( &link_rc[i] );
}

/* Scroll offsets can only be clamped once the content height is known, so lay out a second time
 * when a clamp moved them (a first clamp against the old, empty content used to reset every scroll). */
static void layout_cells(void)
{
    int l = list_scroll, t = tiles_scroll, k = links_scroll;

    layout_cells_pass();
    if (l != list_scroll || t != tiles_scroll || k != links_scroll) layout_cells_pass();
}

/* which side of the panel a pane sits on: 0 left, 1 right, 2 top, 3 bottom (after mirroring) */
static int pane_side( BOOL list )
{
    int layout = tb_cfg.sp_layout, side;

    switch (layout)
    {
    case SP_LIST_LEFT:  side = list ? 0 : 1; break;
    case SP_LIST_RIGHT: side = list ? 1 : 0; break;
    case SP_LIST_TOP:   side = list ? 2 : 3; break;
    default:            side = list ? 3 : 2; break;
    }
    if (mirrored() && side < 2) side ^= 1;
    return side;
}

static int chevron_for( BOOL list, BOOL collapsed )
{
    static const int toward[] = { GLYPH_LEFT, GLYPH_RIGHT, GLYPH_UP, GLYPH_DOWN };
    static const int away[]   = { GLYPH_RIGHT, GLYPH_LEFT, GLYPH_DOWN, GLYPH_UP };
    int side = pane_side( list );

    return collapsed ? away[side] : toward[side];
}

static void layout_panel(void)
{
    int sw = GetSystemMetrics( SM_CXSCREEN ), sh = GetSystemMetrics( SM_CYSCREEN );
    int bar_t = S( tb_cfg.sp_rail_w ), hdr = S( 36 ), strip = S( 40 ), unit = S( 100 );
    int layout = tb_cfg.sp_layout, lm = tb_cfg.sp_list_mode, pos = power_pos();
    BOOL stacked = layout == SP_LIST_TOP || layout == SP_TILES_TOP;
    BOOL list_col = tb_cfg.sp_list_collapsed;
    BOOL has_tiles = tb_cfg.sp_pane_mode != SP_PANE_LINKS, has_links = tb_cfg.sp_pane_mode != SP_PANE_TILES;
    BOOL right_collapsed = tb_cfg.sp_pane_mode == SP_PANE_TILES && tb_cfg.sp_tiles_collapsed;
    BOOL tiles_col = tb_cfg.sp_tiles_collapsed;
    int user_h = tb_cfg.sp_show_user ? max( S( 56 ), S( tb_cfg.sp_user_size ) + S( 16 ) ) : 0;
    int wl, wt, content_w, content_h, avail_h, bar_w;
    RECT C, A, R;

    switch (lm)
    {
    case SP_VIEW_2COL:  wl = S( 380 ); break;
    case SP_VIEW_GRID2: wl = S( 2 * 110 + 24 ); break;
    case SP_VIEW_GRID3: wl = S( 3 * 100 + 24 ); break;
    case SP_VIEW_GRID4: wl = S( 4 * 84 + 24 ); break;
    case SP_VIEW_GRID5: wl = S( 5 * 80 + 24 ); break;
    case SP_VIEW_TILES: wl = S( 360 ); break;
    default:            wl = S( 296 ); break;
    }
    if (tb_cfg.sp_list_w > 0 && (lm == SP_VIEW_LIST || lm == SP_VIEW_2COL || lm == SP_VIEW_TILES)) wl = S( tb_cfg.sp_list_w );
    bar_w = (bar_expanded && power_vertical()) ? S( 200 ) : S( tb_cfg.sp_rail_w );   /* expanded strip pushes the content aside */
    avail_h = sh - (tb_is_horizontal() ? tb_cfg.thickness : 0) - S( 8 );

    for (ncols = 3; ncols > 0; ncols--)
    {
        wt = ncols * unit + S( 24 );
        content_w = stacked ? max( wl, wt ) : wl + wt;
        if (content_w + (power_vertical() ? bar_w : 0) <= sw - S( 4 )) break;
    }
    if (!ncols) { wt = S( 124 ); ncols = 1; }
    wt = ncols * unit + S( 24 );
    content_w = stacked ? max( wl, wt ) : wl + wt;
    if (content_w + (power_vertical() ? bar_w : 0) > sw - S( 4 ))      /* very narrow screen */
    {
        content_w = sw - S( 4 ) - (power_vertical() ? bar_w : 0);
        wl = content_w * 55 / 100;
        wt = content_w - wl;
    }

    content_h = max( S( 320 ), min( stacked ? S( 720 ) : S( 620 ), avail_h - (power_vertical() ? 0 : bar_t) ));
    panel_w = content_w + (power_vertical() ? bar_w : 0);
    panel_h = content_h + (power_vertical() ? 0 : bar_t);

    /* power strip and the content rectangle */
    SetRect( &r_bar_base, 0, 0, panel_w, panel_h );
    SetRect( &C, 0, 0, panel_w, panel_h );
    switch (pos)
    {
    case SP_POWER_LEFT:   r_bar_base.right = bar_w; C.left = bar_w; break;
    case SP_POWER_RIGHT:  r_bar_base.left = panel_w - bar_w; C.right = panel_w - bar_w; break;
    case SP_POWER_TOP:    r_bar_base.bottom = bar_t; C.top = bar_t; break;
    default:              r_bar_base.top = panel_h - bar_t; C.bottom = panel_h - bar_t; break;
    }
    r_bar = r_bar_base;

    /* user section on top of the content */
    SetRectEmpty( &r_user );
    if (user_h)
    {
        SetRect( &r_user, C.left, C.top, C.right, C.top + user_h );
        C.top += user_h;
    }

    /* split the content into the list pane A and the right pane R */
    A = R = C;
    if (!stacked)
    {
        int cw_ = C.right - C.left, wa = list_col ? strip : (right_collapsed ? cw_ - strip : min( wl, cw_ - strip ));

        if (layout == SP_LIST_LEFT) { A.right = C.left + wa; R.left = A.right; }
        else                        { A.left = C.right - wa; R.right = A.left; }
    }
    else
    {
        int ch_ = C.bottom - C.top, ha = list_col ? hdr : (right_collapsed ? ch_ - hdr : ch_ * 50 / 100);

        if (layout == SP_LIST_TOP) { A.bottom = C.top + ha; R.top = A.bottom; }
        else                       { A.top = C.bottom - ha; R.bottom = A.top; }
    }

    /* list pane: header, search box, body */
    SetRectEmpty( &r_lhdr ); SetRectEmpty( &r_lcollapse ); SetRectEmpty( &r_search ); SetRectEmpty( &r_lbody );
    show_search = show_lbody = FALSE;
    if (!stacked && list_col)
    {
        SetRect( &r_lcollapse, A.left, A.top, A.right, A.top + hdr );
        r_lhdr = r_lcollapse;
    }
    else
    {
        int pad = S( 8 );

        SetRect( &r_lhdr, A.left, A.top, A.right, A.top + hdr );
        SetRect( &r_lcollapse, A.right - S( 32 ), A.top + S( 4 ), A.right - S( 4 ), A.top + hdr - S( 4 ));
        if (!list_col && A.bottom - A.top > hdr + S( 60 ))
        {
            SetRect( &r_search, A.left + pad, A.top + hdr, A.right - pad, A.top + hdr + S( 34 ));
            SetRect( &r_lbody, A.left, r_search.bottom + S( 8 ), A.right, A.bottom - S( 6 ));
            show_search = show_lbody = TRUE;
        }
    }

    /* right pane: tiles and/or links */
    SetRectEmpty( &r_thdr ); SetRectEmpty( &r_tcollapse ); SetRectEmpty( &r_shuffle ); SetRectEmpty( &r_tbody );
    SetRectEmpty( &r_khdr ); SetRectEmpty( &r_kbody );
    show_tbody = show_links = FALSE;
    {
        RECT T = R, K = R;
        BOOL right_strip = !stacked && right_collapsed;

        if (has_tiles && has_links)
        {
            int total = R.bottom - R.top, ht = tiles_col ? hdr : total * 62 / 100;

            if (tb_cfg.sp_pane_mode == SP_PANE_TILES_LINKS) { T.bottom = R.top + ht; K.top = T.bottom; }
            else { int hk = tiles_col ? total - hdr : total * 38 / 100; K.bottom = R.top + hk; T.top = K.bottom; }
        }
        if (has_tiles)
        {
            SetRect( &r_thdr, T.left, T.top, T.right, T.top + hdr );
            if (right_strip)
                SetRect( &r_tcollapse, T.left, T.top, T.right, T.top + hdr );
            else
            {
                SetRect( &r_tcollapse, T.right - S( 32 ), T.top + S( 4 ), T.right - S( 4 ), T.top + hdr - S( 4 ));
                SetRect( &r_shuffle, T.right - S( 64 ), T.top + S( 4 ), T.right - S( 36 ), T.top + hdr - S( 4 ));
            }
            if (!tiles_col && T.bottom - T.top > hdr + S( 24 ))
            {
                SetRect( &r_tbody, T.left + S( 10 ), T.top + hdr, T.right - S( 10 ), T.bottom - S( 6 ));
                show_tbody = TRUE;
            }
        }
        if (has_links)
        {
            SetRect( &r_khdr, K.left, K.top, K.right, K.top + hdr );
            if (K.bottom - K.top > hdr + S( 24 ))
            {
                SetRect( &r_kbody, K.left + S( 4 ), K.top + hdr, K.right - S( 4 ), K.bottom - S( 6 ));
                show_links = TRUE;
            }
        }
    }

    if (mirrored())
    {
        mirror_rect( &r_bar_base ); mirror_rect( &r_bar ); mirror_rect( &r_user );
        mirror_rect( &r_lhdr ); mirror_rect( &r_lcollapse ); mirror_rect( &r_search ); mirror_rect( &r_lbody );
        mirror_rect( &r_thdr ); mirror_rect( &r_tcollapse ); mirror_rect( &r_shuffle ); mirror_rect( &r_tbody );
        mirror_rect( &r_khdr ); mirror_rect( &r_kbody );
    }

    /* the user's own offsets / sizes (layout editor); the cells below follow the moved bodies */
    ui_el_apply( EL_SP_USER,   &r_user );
    ui_el_apply( EL_SP_SEARCH, &r_search );
    ui_el_apply( EL_SP_LIST,   &r_lbody );
    ui_el_apply( EL_SP_TILES,  &r_tbody );
    ui_el_apply( EL_SP_LINKS,  &r_kbody );

    if (edit)
    {
        if (show_search)
        {
            int eh = S( 20 ), pad_l = S( 36 ), pad_r = S( 8 );

            SetWindowPos( edit, NULL, r_search.left + pad_l, r_search.top + (r_search.bottom - r_search.top - eh) / 2,
                          r_search.right - r_search.left - pad_l - pad_r, eh, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW );
        }
        else ShowWindow( edit, SW_HIDE );
    }
    layout_cells();
}

/* ---- liquid glass: only the panel BACKGROUND is glass (blurred wallpaper + tint + light edge).
 * Icons, tiles, text and glyphs are drawn afterwards, on top, completely unchanged. ---- */
static struct ui_canvas glass_cv;

/* optional background picture: scaled to cover the panel, blended with sp_bg_alpha */
static DWORD *bgp_argb;
static int bgp_size;
static WCHAR bgp_path[MAX_PATH];

static void draw_bg_picture( struct ui_canvas *c, int w, int h )
{
    int x, y, side;

    if (!tb_cfg.sp_bg_image[0]) return;
    if (!bgp_argb || lstrcmpW( bgp_path, tb_cfg.sp_bg_image ))
    {
        free( bgp_argb );
        bgp_size = 256;
        bgp_argb = malloc( (size_t)bgp_size * bgp_size * sizeof(DWORD) );
        lstrcpynW( bgp_path, tb_cfg.sp_bg_image, MAX_PATH );
        if (!bgp_argb || !ui_load_image_argb( tb_cfg.sp_bg_image, bgp_size, bgp_argb ))
        {
            free( bgp_argb );
            bgp_argb = NULL;
            return;
        }
    }
    side = max( w, h );
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
        {
            DWORD p = bgp_argb[(y * bgp_size / side) * bgp_size + (x * bgp_size / side)];
            DWORD a = (p >> 24) * tb_cfg.sp_bg_alpha / 100;

            p = (p & 0x00ffffff) | (a << 24);
            ui_blend_argb( c, x, y, &p, 1, 1 );
        }
}
static BOOL glass_valid;
static int glass_x, glass_y;

static void rebuild_glass( int x, int y )
{
    RECT all, strip;
    COLORREF base = panel_bg();
    int transp = tb_cfg.sp_transparency, alpha = 255 * (100 - transp) / 100;

    glass_valid = FALSE;
    if (!tb_cfg.sp_glass || panel_w <= 0 || panel_h <= 0) return;
    if (!ui_canvas_resize( &glass_cv, panel_w, panel_h )) return;

    SetRect( &all, 0, 0, panel_w, panel_h );
    if (tb_cfg.show_behind && panel && !IsWindowVisible( panel ))
    {
        /* the panel is not on screen yet, so the screen under it shows the windows behind it */
        HDC scr = GetDC( NULL );

        if (scr)
        {
            BitBlt( glass_cv.dc, 0, 0, panel_w, panel_h, scr, x, y, SRCCOPY );
            ReleaseDC( NULL, scr );
            GdiFlush();
        }
    }
    if (!tb_cfg.show_behind || !panel || IsWindowVisible( panel ) || ui_canvas_looks_blank( &glass_cv ))
    {
        FillRect( glass_cv.dc, &all, GetSysColorBrush( COLOR_DESKTOP ) );
        SetViewportOrgEx( glass_cv.dc, -x, -y, NULL );
        PaintDesktop( glass_cv.dc );
        SetViewportOrgEx( glass_cv.dc, 0, 0, NULL );
        GdiFlush();
    }

    ui_box_blur( &glass_cv, max( 2, tb_cfg.glass_blur ));
    ui_fill( &glass_cv, &all, base, alpha );
    draw_bg_picture( &glass_cv, panel_w, panel_h );

    /* soft light falling from the top, plus specular rim lines */
    strip = all; strip.bottom = max( 4, panel_h * 40 / 100 );
    ui_fill_gradient( &glass_cv, &strip, RGB(255,255,255), 70, 0, TRUE );
    strip = all; strip.bottom = 1;
    ui_fill( &glass_cv, &strip, RGB(255,255,255), 130 );
    strip = all; strip.right = 1;
    ui_fill( &glass_cv, &strip, RGB(255,255,255), 70 );
    strip = all; strip.left = panel_w - 1;
    ui_fill( &glass_cv, &strip, RGB(0,0,0), 50 );
    strip = all; strip.top = panel_h - 1;
    ui_fill( &glass_cv, &strip, RGB(0,0,0), 60 );
    GdiFlush();
    glass_x = x; glass_y = y;
    glass_valid = TRUE;
}

static void position_panel(void)
{
    RECT bar, start;
    int sw = GetSystemMetrics( SM_CXSCREEN ), sh = GetSystemMetrics( SM_CYSCREEN );
    int x = 0, y = 0;

    if (!taskbar_get_bar_rect( &bar )) SetRect( &bar, 0, sh - 40, sw, sh );
    if (!taskbar_get_start_rect( &start )) start = bar;

    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:   x = start.left; y = bar.bottom; break;
    case TB_EDGE_LEFT:  x = tb_cfg.sp_power_attach ? 0 : bar.right; y = start.top; break;
    case TB_EDGE_RIGHT: x = bar.left - panel_w; y = start.top; break;
    default:            x = start.left; y = bar.top - panel_h; break;
    }
    x = max( 0, min( x, sw - panel_w ));
    y = max( 0, min( y, sh - panel_h ));
    rebuild_glass( x, y );
    SetWindowPos( panel, HWND_TOPMOST, x, y, panel_w, panel_h, SWP_NOACTIVATE );
}

/* ------------------------------------------------------------------ */
/* actions                                                              */
/* ------------------------------------------------------------------ */

static void close_panel(void)
{
    if (!panel) return;
    if (sp_edit) return;                 /* the layout editor keeps the panel open */
    ShowWindow( panel, SW_HIDE );
    KillTimer( panel, TIMER_WATCH );
    bar_expanded = FALSE;
    tile_dragging = FALSE;
    drag_tile = drop_tile = -1;
    if (edit) SetWindowTextW( edit, L"" );
    filter[0] = 0;
}

void hide_start_panel(void)
{
    close_panel();
}

/* the Start panel stays above every application window, also full-screen ones */
void start_panel_keep_on_top(void)
{
    HWND w;

    if (!panel || !IsWindowVisible( panel )) return;
    for (w = GetWindow( panel, GW_HWNDPREV ); w; w = GetWindow( w, GW_HWNDPREV ))
    {
        DWORD pid = 0;

        if (!IsWindowVisible( w )) continue;
        GetWindowThreadProcessId( w, &pid );
        if (pid != GetCurrentProcessId())
        {
            SetWindowPos( panel, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
            return;
        }
    }
}

BOOL start_panel_visible(void)
{
    return panel && IsWindowVisible( panel );
}

static void relayout(void)
{
    layout_panel();
    if (panel && IsWindowVisible( panel )) position_panel();
    if (panel) InvalidateRect( panel, NULL, FALSE );
}

static void launch( const WCHAR *path )
{
    WCHAR full[MAX_PATH];

    ui_expand_path( path, full, ARRAY_SIZE(full) );
    close_panel();
    ShellExecuteW( NULL, L"open", full, NULL, NULL, SW_SHOWNORMAL );
}

static void launch_text( const WCHAR *text )
{
    WCHAR cmd[256];
    HINSTANCE result;

    lstrcpynW( cmd, text, ARRAY_SIZE(cmd) );
    StrTrimW( cmd, L" \t" );
    if (!cmd[0]) return;
    close_panel();
    result = ShellExecuteW( NULL, L"open", cmd, NULL, NULL, SW_SHOWNORMAL );
    if ((INT_PTR)result <= 32) TRACE( "could not run %s\n", debugstr_w( cmd ));
}

static void open_special_folder( int csidl )
{
    WCHAR path[MAX_PATH];

    if (SUCCEEDED( SHGetFolderPathW( NULL, csidl | CSIDL_FLAG_CREATE, NULL, 0, path )))
    {
        close_panel();
        open_file_manager( path );
    }
}

static void shut_down_prompt(void)
{
    WCHAR prompt[256];

    if (!LoadStringW( NULL, IDS_EXIT_PROMPT, prompt, ARRAY_SIZE(prompt) )) return;
    close_panel();
    if (MessageBoxW( NULL, prompt, L"Wine", MB_YESNO | MB_ICONQUESTION | MB_SYSTEMMODAL ) == IDYES)
        ExitWindows( 0, 0 );
}

static void run_link( const WCHAR *entry )
{
    WCHAR path[MAX_PATH];

    if (!lstrcmpiW( entry, L"@computer" ))
    {
        WCHAR self[MAX_PATH];

        close_panel();
        if (GetModuleFileNameW( NULL, self, ARRAY_SIZE(self) )) ShellExecuteW( NULL, L"open", self, NULL, NULL, SW_SHOWNORMAL );
    }
    else if (!lstrcmpiW( entry, L"@documents" )) open_special_folder( CSIDL_PERSONAL );
    else if (!lstrcmpiW( entry, L"@pictures" ))  open_special_folder( CSIDL_MYPICTURES );
    else if (!lstrcmpiW( entry, L"@desktop" ))   open_special_folder( CSIDL_DESKTOPDIRECTORY );
    else if (!lstrcmpiW( entry, L"@downloads" ))
    {
        if (SUCCEEDED( SHGetFolderPathW( NULL, CSIDL_PROFILE, NULL, 0, path )) && lstrlenW( path ) + 12 < MAX_PATH)
        {
            lstrcatW( path, L"\\Downloads" );
            CreateDirectoryW( path, NULL );
            close_panel();
            open_file_manager( path );
        }
    }
    else if (!lstrcmpiW( entry, L"@control" )) launch( L"control.exe" );
    else if (!lstrcmpiW( entry, L"@settings" ))
    {
        close_panel();
        show_settings_window( NULL, SETTINGS_PAGE_TASKBAR );
    }
    else
    {
        DWORD attr;

        ui_expand_path( entry, path, ARRAY_SIZE(path) );
        attr = GetFileAttributesW( path );
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
        {
            close_panel();
            open_file_manager( path );
        }
        else launch( path );
    }
}

static void bar_action( int idx )
{
    switch (idx)
    {
    case BAR_MENU:
        if (power_vertical())
        {
            bar_expanded = !bar_expanded;
            relayout();
        }
        break;
    case BAR_USER:     open_special_folder( CSIDL_PROFILE ); break;
    case BAR_DOCS:     open_special_folder( CSIDL_PERSONAL ); break;
    case BAR_PICS:     open_special_folder( CSIDL_MYPICTURES ); break;
    case BAR_SETTINGS:
        close_panel();
        show_settings_window( NULL, SETTINGS_PAGE_TASKBAR );
        break;
    case BAR_POWER:
    {
        HMENU menu = CreatePopupMenu();
        RECT item;
        POINT pt;
        UINT flags = TPM_RIGHTBUTTON;
        int cmd;

        get_bar_item_rect( idx, &item );
        switch (power_pos())
        {
        case SP_POWER_RIGHT:  pt.x = item.left;  pt.y = item.bottom; flags |= TPM_RIGHTALIGN | TPM_BOTTOMALIGN; break;
        case SP_POWER_TOP:    pt.x = item.left;  pt.y = item.bottom; flags |= TPM_LEFTALIGN | TPM_TOPALIGN; break;
        case SP_POWER_BOTTOM: pt.x = item.left;  pt.y = item.top;    flags |= TPM_LEFTALIGN | TPM_BOTTOMALIGN; break;
        default:              pt.x = item.right; pt.y = item.bottom; flags |= TPM_LEFTALIGN | TPM_BOTTOMALIGN; break;
        }
        ClientToScreen( panel, &pt );
        AppendMenuW( menu, MF_STRING, ID_SP_SHUTDOWN, L"Shut down (exit desktop)" );
        menu_open = TRUE;
        cmd = ui_track_menu( menu, flags, pt.x, pt.y, panel );
        menu_open = FALSE;
        DestroyMenu( menu );
        if (cmd == ID_SP_SHUTDOWN) shut_down_prompt();
        break;
    }
    }
}

static void tiles_changed(void)
{
    free_tile_icons();
    relayout();
    {
        RECT wr;

        GetWindowRect( panel, &wr );
        rebuild_glass( wr.left, wr.top );
        InvalidateRect( panel, NULL, FALSE );
    }
}

static void pin_to_taskbar( const WCHAR *path )
{
    if (tb_pin_add( path )) tb_settings_apply();
}

static void refresh_all_icons(void)
{
    last_scan = 0;
    scan_start_menu();
    apply_filter();
    free_tile_icons();
    relayout();
    InvalidateRect( panel, NULL, FALSE );
}

/* create a fake app (any program / picture) and put it where the user asked */
static void add_custom_app( int where )
{
    WCHAR lnk[MAX_PATH];
    int csidl = where == ID_SP_ADD_APP_DESK ? CSIDL_DESKTOPDIRECTORY : CSIDL_PROGRAMS;

    menu_open = TRUE;
    if (ui_fake_app_create( panel, csidl, lnk, ARRAY_SIZE(lnk) ))
    {
        switch (where)
        {
        case ID_SP_ADD_APP_TILE: tb_tile_add( lnk ); break;
        case ID_SP_ADD_APP_PIN:  tb_pin_add( lnk ); tb_settings_apply(); break;
        case ID_SP_ADD_APP_DESK: desktop_icons_changed(); break;
        }
        refresh_all_icons();
    }
    menu_open = FALSE;
}

static void show_add_app_menu( POINT screen )
{
    HMENU menu = CreatePopupMenu();
    int cmd;

    AppendMenuW( menu, MF_STRING, ID_SP_ADD_APP_LIST, L"New app in the app list..." );
    AppendMenuW( menu, MF_STRING, ID_SP_ADD_APP_TILE, L"New app as a tile..." );
    AppendMenuW( menu, MF_STRING, ID_SP_ADD_APP_PIN,  L"New app on the taskbar..." );
    AppendMenuW( menu, MF_STRING, ID_SP_ADD_APP_DESK, L"New app on the desktop..." );
    menu_open = TRUE;
    cmd = ui_track_menu( menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, screen.x, screen.y, panel );
    menu_open = FALSE;
    DestroyMenu( menu );
    if (cmd >= ID_SP_ADD_APP_LIST && cmd <= ID_SP_ADD_APP_DESK + 1) add_custom_app( cmd );
}

static void show_bar_menu( int idx, POINT screen )
{
    const WCHAR *key = ui_glyph_override_key( bar_glyph( idx ));
    WCHAR src[MAX_PATH];
    HMENU menu;
    int cmd;

    if (!key) return;
    menu = CreatePopupMenu();
    AppendMenuW( menu, MF_STRING, ID_SP_CHANGE_ICON, L"Change icon..." );
    AppendMenuW( menu, MF_STRING | (ui_icon_override_get( key, src, ARRAY_SIZE(src) ) ? 0 : MF_GRAYED),
                 ID_SP_RESET_ICON, L"Use the original icon" );
    menu_open = TRUE;
    cmd = ui_track_menu( menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, screen.x, screen.y, panel );
    menu_open = FALSE;
    DestroyMenu( menu );
    if (cmd == ID_SP_CHANGE_ICON) { menu_open = TRUE; ui_choose_icon( panel, key ); menu_open = FALSE; }
    else if (cmd == ID_SP_RESET_ICON) ui_icon_override_set( key, NULL );
    else return;
    InvalidateRect( panel, NULL, FALSE );
}

static void show_row_menu( int entry, POINT screen )
{
    HMENU menu = CreatePopupMenu();
    int cmd;
    WCHAR path[MAX_PATH];

    lstrcpyW( path, entries[entry].path );
    AppendMenuW( menu, MF_STRING, ID_SP_OPEN, L"Open" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_SP_PIN_START, L"Pin to Start" );
    AppendMenuW( menu, MF_STRING, ID_SP_PIN_TASKBAR, L"Pin to taskbar" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_SP_CHANGE_ICON, L"Change icon..." );
    AppendMenuW( menu, MF_STRING, ID_SP_RESET_ICON, L"Use the original icon" );
    AppendMenuW( menu, MF_STRING, ID_SP_ADD_APP_LIST, L"Add a custom app..." );

    menu_open = TRUE;
    cmd = ui_track_menu( menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, screen.x, screen.y, panel );
    menu_open = FALSE;
    DestroyMenu( menu );

    switch (cmd)
    {
    case ID_SP_OPEN:        launch( path ); break;
    case ID_SP_PIN_START:   if (tb_tile_add( path )) tiles_changed(); break;
    case ID_SP_PIN_TASKBAR: pin_to_taskbar( path ); break;
    case ID_SP_CHANGE_ICON:
        menu_open = TRUE;
        if (ui_choose_icon( panel, path )) refresh_all_icons();
        menu_open = FALSE;
        break;
    case ID_SP_RESET_ICON:  ui_icon_override_set( path, NULL ); refresh_all_icons(); break;
    case ID_SP_ADD_APP_LIST: add_custom_app( ID_SP_ADD_APP_LIST ); break;
    }
}

static void show_tile_menu( int t, POINT screen )
{
    static const WCHAR *const shape_names[] = { L"Square (level 1-8)", L"Rectangle vertical (level 1-5)", L"Rectangle horizontal (level 1-5)" };
    HMENU menu = CreatePopupMenu(), size = CreatePopupMenu(), sub[3];
    WCHAR path[MAX_PATH], label[32];
    int cmd, shape, level, cur_shape = tb_cfg.tiles[t].shape, cur_level = tb_cfg.tiles[t].level;

    lstrcpyW( path, tb_cfg.tiles[t].path );
    for (shape = 0; shape < 3; shape++)
    {
        sub[shape] = CreatePopupMenu();
        for (level = 1; level <= TILE_MAX_LEVEL( shape ); level++)
        {
            wsprintfW( label, L"Level %d", level );
            AppendMenuW( sub[shape], MF_STRING | (shape == cur_shape && level == cur_level ? MF_CHECKED : 0),
                         ID_SP_SIZE_BASE + shape * 10 + level, label );
        }
        AppendMenuW( size, MF_POPUP, (UINT_PTR)sub[shape], shape_names[shape] );
    }

    AppendMenuW( menu, MF_STRING, ID_SP_OPEN, L"Open" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_POPUP, (UINT_PTR)size, L"Size" );
    AppendMenuW( menu, MF_STRING, ID_SP_RANDCOLOR, L"Random colour" );
    AppendMenuW( menu, MF_STRING, ID_SP_CHOOSECOLOR, L"Choose colour..." );
    AppendMenuW( menu, MF_STRING | (tb_cfg.tiles[t].has_color ? 0 : MF_GRAYED), ID_SP_AUTOCOLOR, L"Automatic colour" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_SP_UNPIN_START, L"Unpin from Start" );
    AppendMenuW( menu, MF_STRING, ID_SP_PIN_TASKBAR, L"Pin to taskbar" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_SP_CHANGE_ICON, L"Change icon..." );
    AppendMenuW( menu, MF_STRING, ID_SP_RESET_ICON, L"Use the original icon" );
    AppendMenuW( menu, MF_STRING, ID_SP_ADD_APP_TILE, L"Add a custom app tile..." );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING | (t == 0 ? MF_GRAYED : 0), ID_SP_MOVE_EARLIER, L"Move earlier" );
    AppendMenuW( menu, MF_STRING | (t == tb_cfg.tile_count - 1 ? MF_GRAYED : 0), ID_SP_MOVE_LATER, L"Move later" );

    menu_open = TRUE;
    cmd = ui_track_menu( menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, screen.x, screen.y, panel );
    menu_open = FALSE;
    DestroyMenu( menu );

    if (cmd >= ID_SP_SIZE_BASE + 1 && cmd <= ID_SP_SIZE_BASE + 25)
    {
        shape = (cmd - ID_SP_SIZE_BASE) / 10;
        level = (cmd - ID_SP_SIZE_BASE) % 10;
        if (shape >= 0 && shape <= 2 && level >= 1 && level <= TILE_MAX_LEVEL( shape ))
        {
            tb_cfg.tiles[t].shape = shape;
            tb_cfg.tiles[t].level = level;
            tb_tiles_save();
            tiles_changed();
        }
        return;
    }
    switch (cmd)
    {
    case ID_SP_OPEN:          launch( path ); return;
    case ID_SP_UNPIN_START:   tb_tile_remove( t ); break;
    case ID_SP_PIN_TASKBAR:   pin_to_taskbar( path ); return;
    case ID_SP_CHANGE_ICON:
        menu_open = TRUE;
        if (ui_choose_icon( panel, path )) refresh_all_icons();
        menu_open = FALSE;
        return;
    case ID_SP_RESET_ICON:    ui_icon_override_set( path, NULL ); refresh_all_icons(); return;
    case ID_SP_ADD_APP_TILE:  add_custom_app( ID_SP_ADD_APP_TILE ); return;
    case ID_SP_RANDCOLOR:
        tb_cfg.tiles[t].has_color = TRUE;
        tb_cfg.tiles[t].color = ui_hash_color( GetTickCount() * 2654435761u + (UINT)t );
        tb_tiles_save();
        break;
    case ID_SP_CHOOSECOLOR:
    {
        COLORREF c = tile_colors[t];

        if (!ui_choose_color( panel, &c )) return;
        tb_cfg.tiles[t].has_color = TRUE;
        tb_cfg.tiles[t].color = c;
        tb_tiles_save();
        break;
    }
    case ID_SP_AUTOCOLOR:     tb_cfg.tiles[t].has_color = FALSE; tb_tiles_save(); break;
    case ID_SP_MOVE_EARLIER:  tb_tile_move( t, -1 ); break;
    case ID_SP_MOVE_LATER:    tb_tile_move( t, +1 ); break;
    default: return;
    }
    tiles_changed();
}

/* ------------------------------------------------------------------ */
/* painting                                                             */
/* ------------------------------------------------------------------ */

static BOOL pt_in( const RECT *rc, int x, int y )
{
    return x >= rc->left && x < rc->right && y >= rc->top && y < rc->bottom;
}

static void fill_clipped( const RECT *rc, const RECT *clip, COLORREF color, int alpha )
{
    RECT r;

    if (IntersectRect( &r, rc, clip )) ui_fill( &cv, &r, color, alpha );
}

static BOOL is_hot( int kind, int index )
{
    return hot.kind == kind && hot.index == index;
}

static int selected_entry(void)
{
    return sel_vis >= 0 && sel_vis < n_vis ? vis[sel_vis] : -1;
}

static void section_title( HDC hdc, const RECT *hdr, const RECT *btn_zone, const WCHAR *text, COLORREF fg )
{
    RECT t = *hdr;
    HGDIOBJ old = SelectObject( hdc, font_head );

    t.left += S( 14 );
    t.right = btn_zone && !IsRectEmpty( btn_zone ) ? btn_zone->left - S( 4 ) : hdr->right - S( 8 );
    if (mirrored() && !IsRectEmpty( hdr ))
    {
        t.left = hdr->left + S( 8 );
        t.right = hdr->right - S( 14 );
    }
    SetTextColor( hdc, fg );
    DrawTextW( hdc, text, -1, &t, (mirrored() ? DT_RIGHT : DT_LEFT) | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
    SelectObject( hdc, old );
}

static void paint_panel( HDC hdc )
{
    COLORREF bg = panel_bg(), fg = tb_text_color(), dim = ui_blend( fg, bg, 45 );
    COLORREF bar_bg = ui_blend( bg, ui_luma( bg ) > 150 ? RGB(255,255,255) : RGB(0,0,0), 12 );
    BOOL light = ui_luma( bg ) > 150, avatar_pic = FALSE, tiles_mode = tb_cfg.sp_list_mode == SP_VIEW_TILES;
    int avatar_x = 0, avatar_y = 0, avatar_size = 0;
    RECT all, r, clip;
    HGDIOBJ old_font;
    int i, y;

    if (!ui_canvas_resize( &cv, panel_w, panel_h )) return;
    SetRect( &all, 0, 0, panel_w, panel_h );
    if (tb_cfg.sp_glass && glass_valid && glass_cv.w == panel_w && glass_cv.h == panel_h)
    {
        memcpy( cv.bits, glass_cv.bits, (size_t)panel_w * panel_h * sizeof(DWORD) );
        ui_fill( &cv, &r_bar, bar_bg, 90 );
    }
    else
    {
        ui_fill( &cv, &all, bg, 255 * (100 - tb_cfg.sp_transparency / 2) / 100 );
        draw_bg_picture( &cv, panel_w, panel_h );
        ui_fill( &cv, &r_bar, bar_bg, 255 );
    }
    if (bar_expanded && power_vertical()) ui_fill( &cv, &r_bar, bg, 40 );

    /* ---- user section ---- */
    if (!IsRectEmpty( &r_user ))
    {
        avatar_size = S( tb_cfg.sp_user_size );
        avatar_x = mirrored() ? r_user.right - S( 12 ) - avatar_size : r_user.left + S( 12 );
        avatar_y = r_user.top + (r_user.bottom - r_user.top - avatar_size) / 2;
        if (is_hot( HIT_USER, 0 )) ui_fill( &cv, &r_user, fg, 18 );
        avatar_pic = draw_avatar( avatar_x, avatar_y, avatar_size );
    }

    /* ---- section headers and buttons ---- */
    {
        const RECT *hdrs[3] = { &r_lhdr, &r_thdr, &r_khdr };

        for (i = 0; i < 3; i++)
            if (!IsRectEmpty( hdrs[i] )) ui_fill( &cv, hdrs[i], fg, 9 );
    }
    if (is_hot( HIT_LCOLLAPSE, 0 )) ui_fill( &cv, &r_lcollapse, fg, 30 );
    if (is_hot( HIT_TCOLLAPSE, 0 )) ui_fill( &cv, &r_tcollapse, fg, 30 );
    if (is_hot( HIT_SHUFFLE, 0 ))   ui_fill( &cv, &r_shuffle, fg, 30 );

    for (i = 0; i < BAR_COUNT; i++)
    {
        get_bar_item_rect( i, &r );
        if (is_hot( HIT_BAR, i )) ui_fill( &cv, &r, fg, 30 );
    }

    /* ---- search box ---- */
    if (show_search)
    {
        ui_fill( &cv, &r_search, box_bg(), 255 );
        r = r_search;
        r.bottom = r.top + 2;
        ui_fill( &cv, &r, tb_cfg.accent, 255 );
    }

    /* ---- app list: highlights and coloured tiles ---- */
    if (show_lbody)
        for (i = 0; i < n_cells; i++)
        {
            const struct cell *c = &cells[i];

            if (c->kind != CELL_APP) continue;
            if (tiles_mode)
            {
                RECT box = c->rc;

                InflateRect( &box, -1, -1 );
                fill_clipped( &box, &r_lbody, entry_color( c->index ), 255 );
                if (is_hot( HIT_APP, c->index )) fill_clipped( &box, &r_lbody, RGB(255,255,255), 40 );
                if (c->index == selected_entry()) fill_clipped( &box, &r_lbody, RGB(255,255,255), 70 );
            }
            else if (is_hot( HIT_APP, c->index ) || c->index == selected_entry())
                fill_clipped( &c->rc, &r_lbody, fg, c->index == selected_entry() ? 40 : 26 );
        }

    /* ---- pinned tiles ---- */
    if (show_tbody)
        for (i = 0; i < tb_cfg.tile_count; i++)
        {
            if (!IntersectRect( &clip, &tile_rc[i], &r_tbody )) continue;
            tile_icon( i );
            fill_clipped( &tile_rc[i], &r_tbody, tile_colors[i], tile_dragging && i == drag_tile ? 110 : 255 );
            if (is_hot( HIT_TILE, i ) && !tile_dragging)
            {
                RECT e;
                int b = max( 1, S( 2 ) );

                e = tile_rc[i]; e.bottom = e.top + b;  fill_clipped( &e, &r_tbody, RGB(255,255,255), 190 );
                e = tile_rc[i]; e.top = e.bottom - b;  fill_clipped( &e, &r_tbody, RGB(255,255,255), 190 );
                e = tile_rc[i]; e.right = e.left + b;  fill_clipped( &e, &r_tbody, RGB(255,255,255), 190 );
                e = tile_rc[i]; e.left = e.right - b;  fill_clipped( &e, &r_tbody, RGB(255,255,255), 190 );
            }
        }
    if (tile_dragging && drop_tile >= 0 && drop_tile < tb_cfg.tile_count && drop_tile != drag_tile)
    {
        RECT m = tile_rc[drop_tile];
        BOOL after = drop_tile > drag_tile;

        if (after) m.left = m.right - S( 3 ); else m.right = m.left + S( 3 );
        fill_clipped( &m, &r_tbody, tb_cfg.accent, 255 );
    }

    /* ---- links ---- */
    if (show_links)
        for (i = 0; i < tb_cfg.link_count; i++)
            if (is_hot( HIT_LINK, i )) fill_clipped( &link_rc[i], &r_kbody, fg, 26 );

    /* ---- list scrollbar ---- */
    if (show_lbody && list_max_scroll() > 0)
    {
        int view = r_lbody.bottom - r_lbody.top, thumb_h = max( S( 24 ), view * view / max( 1, app_content_h ));
        int thumb_y = r_lbody.top + (view - thumb_h) * list_scroll / list_max_scroll(), w = S( 4 );

        if (mirrored()) SetRect( &r, r_lbody.left + 1, thumb_y, r_lbody.left + 1 + w, thumb_y + thumb_h );
        else SetRect( &r, r_lbody.right - w - 1, thumb_y, r_lbody.right - 1, thumb_y + thumb_h );
        ui_fill( &cv, &r, fg, sb_dragging ? 150 : 80 );
    }
    GdiFlush();

    /* ================= GDI pass: glyphs, icons, text ================= */
    SetBkMode( cv.dc, TRANSPARENT );

    for (i = 0; i < BAR_COUNT; i++)
    {
        int gx, gy;

        get_bar_item_rect( i, &r );
        gx = (r.left + r.right) / 2;
        gy = (r.top + r.bottom) / 2;
        if (power_vertical() && bar_expanded) gx = mirrored() ? r.right - S( 24 ) : r.left + S( 24 );
        ui_draw_glyph( cv.dc, bar_glyph( i ), gx, gy, S( 20 ), fg );
        if (bar_expanded && power_vertical())
        {
            RECT t = r;

            if (mirrored()) { t.right = gx - S( 26 ); t.left += S( 8 ); }
            else { t.left = gx + S( 26 ); t.right -= S( 8 ); }
            SetTextColor( cv.dc, fg );
            old_font = SelectObject( cv.dc, i == BAR_MENU ? font_head : font_ui );
            DrawTextW( cv.dc, bar_label( i ), -1, &t, (mirrored() ? DT_RIGHT : DT_LEFT) | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
            SelectObject( cv.dc, old_font );
        }
    }

    if (!IsRectEmpty( &r_user ))
    {
        WCHAR name[96];
        RECT t = r_user;
        int ns = max( 10, tb_cfg.sp_user_name_size );
        HFONT nf = ui_create_font( S( ns ), FW_SEMIBOLD );

        if (!avatar_pic)
            ui_draw_glyph( cv.dc, GLYPH_USER, avatar_x + avatar_size / 2, avatar_y + avatar_size / 2, avatar_size * 6 / 10, RGB(255,255,255) );
        user_display_name( name, ARRAY_SIZE(name) );
        if (mirrored()) { t.right = avatar_x - S( 12 ); t.left += S( 8 ); }
        else { t.left = avatar_x + avatar_size + S( 12 ); t.right -= S( 8 ); }
        SetTextColor( cv.dc, fg );
        old_font = SelectObject( cv.dc, nf );
        DrawTextW( cv.dc, name, -1, &t, (mirrored() ? DT_RIGHT : DT_LEFT) | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
        SelectObject( cv.dc, old_font );
        DeleteObject( nf );
    }

    /* headers */
    if (!IsRectEmpty( &r_lhdr ))
    {
        BOOL strip = !IsRectEmpty( &r_lcollapse ) && r_lcollapse.right - r_lcollapse.left > S( 36 );

        if (!strip) section_title( cv.dc, &r_lhdr, &r_lcollapse, L"All apps", fg );
        ui_draw_glyph( cv.dc, chevron_for( TRUE, tb_cfg.sp_list_collapsed ), (r_lcollapse.left + r_lcollapse.right) / 2,
                       (r_lcollapse.top + r_lcollapse.bottom) / 2, S( 16 ), fg );
    }
    if (!IsRectEmpty( &r_thdr ))
    {
        BOOL strip = !IsRectEmpty( &r_tcollapse ) && r_tcollapse.right - r_tcollapse.left > S( 36 );

        if (!strip) section_title( cv.dc, &r_thdr, &r_shuffle, L"Tiles", fg );
        ui_draw_glyph( cv.dc, chevron_for( FALSE, tb_cfg.sp_tiles_collapsed ), (r_tcollapse.left + r_tcollapse.right) / 2,
                       (r_tcollapse.top + r_tcollapse.bottom) / 2, S( 16 ), fg );
        if (!IsRectEmpty( &r_shuffle ))
            ui_draw_glyph( cv.dc, GLYPH_SHUFFLE, (r_shuffle.left + r_shuffle.right) / 2, (r_shuffle.top + r_shuffle.bottom) / 2, S( 16 ), fg );
    }
    if (!IsRectEmpty( &r_khdr )) section_title( cv.dc, &r_khdr, NULL, L"Links", fg );

    if (show_search)
        ui_draw_glyph( cv.dc, GLYPH_SEARCH, mirrored() ? r_search.right - S( 20 ) : r_search.left + S( 20 ),
                       (r_search.top + r_search.bottom) / 2, S( 18 ), RGB(70,70,70) );

    /* app cells */
    if (show_lbody)
    {
        SaveDC( cv.dc );
        IntersectClipRect( cv.dc, r_lbody.left, r_lbody.top, r_lbody.right, r_lbody.bottom );
        for (i = 0; i < n_cells; i++)
        {
            const struct cell *c = &cells[i];
            const struct app_entry *e = &entries[c->index];

            if (c->rc.bottom < r_lbody.top || c->rc.top > r_lbody.bottom) continue;
            if (c->kind == CELL_FOLDER)
            {
                RECT t = c->rc;
                int h = c->rc.bottom - c->rc.top, open = group_is_open( group_names[c->index] );
                int ix = mirrored() ? c->rc.right - S( 22 ) : c->rc.left + S( 22 );

                if (is_hot( HIT_FOLDER, c->index )) ui_fill( &cv, &t, fg, 26 );
                ui_draw_glyph( cv.dc, GLYPH_FOLDER, ix, c->rc.top + h / 2, S( 22 ), fg );
                if (mirrored()) { t.right = ix - S( 22 ); t.left += S( 30 ); }
                else { t.left = ix + S( 22 ); t.right -= S( 30 ); }
                SetTextColor( cv.dc, fg );
                old_font = SelectObject( cv.dc, font_ui );
                DrawTextW( cv.dc, group_names[c->index], -1, &t, (mirrored() ? DT_RIGHT : DT_LEFT) | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
                SelectObject( cv.dc, old_font );
                ui_draw_glyph( cv.dc, chevron_for( FALSE, !open ), mirrored() ? c->rc.left + S( 16 ) : c->rc.right - S( 16 ),
                               c->rc.top + h / 2, S( 14 ), fg );
                continue;
            }
            if (c->kind == CELL_HEADER)
            {
                WCHAR letter[2] = { c->letter, 0 };
                RECT t = c->rc;

                t.left += S( 16 ); t.right -= S( 8 );
                SetTextColor( cv.dc, light ? RGB(0,100,190) : tb_cfg.accent );
                old_font = SelectObject( cv.dc, font_head );
                DrawTextW( cv.dc, letter, -1, &t, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX );
                SelectObject( cv.dc, old_font );
            }
            else if (tiles_mode)
            {
                int w = c->rc.right - c->rc.left, h = c->rc.bottom - c->rc.top;
                int isz = max( S( 16 ), min( S( 96 ), min( w, h ) * 55 / 100 ));
                RECT t = c->rc;

                DrawIconEx( cv.dc, (c->rc.left + c->rc.right - isz) / 2, c->rc.top + (h - isz) / 2 - (h >= S( 72 ) ? S( 8 ) : 0),
                            entry_icon( c->index ), isz, isz, 0, NULL, DI_NORMAL );
                if (w >= S( 64 ) && h >= S( 64 ))
                {
                    t.left += S( 6 ); t.right -= S( 4 ); t.bottom -= S( 4 );
                    SetTextColor( cv.dc, RGB(255,255,255) );
                    old_font = SelectObject( cv.dc, font_small );
                    DrawTextW( cv.dc, e->name, -1, &t, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
                    SelectObject( cv.dc, old_font );
                }
            }
            else if (tb_cfg.sp_list_mode == SP_VIEW_GRID2 || tb_cfg.sp_list_mode == SP_VIEW_GRID3 || tb_cfg.sp_list_mode == SP_VIEW_GRID4 || tb_cfg.sp_list_mode == SP_VIEW_GRID5)
            {
                RECT t = c->rc;
                int isz = S( 32 );

                DrawIconEx( cv.dc, (c->rc.left + c->rc.right - isz) / 2, c->rc.top + S( 8 ), entry_icon( c->index ), isz, isz, 0, NULL, DI_NORMAL );
                t.left += 2; t.right -= 2; t.top += S( 46 ); t.bottom -= 2;
                SetTextColor( cv.dc, fg );
                old_font = SelectObject( cv.dc, font_small );
                DrawTextW( cv.dc, e->name, -1, &t, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX );
                SelectObject( cv.dc, old_font );
            }
            else   /* list and two columns */
            {
                int isz = S( 24 ), h = c->rc.bottom - c->rc.top;
                int indent = c->letter == 1 ? S( 24 ) : 0;
                int ix = mirrored() ? c->rc.right - S( 10 ) - indent - isz : c->rc.left + S( 10 ) + indent;
                RECT t = c->rc;

                DrawIconEx( cv.dc, ix, c->rc.top + (h - isz) / 2, entry_icon( c->index ), isz, isz, 0, NULL, DI_NORMAL );
                if (mirrored()) { t.right = ix - S( 10 ); t.left += S( 8 ); }
                else { t.left = ix + isz + S( 10 ); t.right -= S( 8 ); }
                SetTextColor( cv.dc, fg );
                old_font = SelectObject( cv.dc, font_ui );
                DrawTextW( cv.dc, e->name, -1, &t, (mirrored() ? DT_RIGHT : DT_LEFT) | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
                SelectObject( cv.dc, old_font );
            }
        }
        if (!n_vis)
        {
            RECT t = r_lbody;

            t.top += S( 12 );
            SetTextColor( cv.dc, dim );
            old_font = SelectObject( cv.dc, font_ui );
            DrawTextW( cv.dc, filter[0] ? L"No matching apps. Press Enter to run what you typed." : L"No apps found.", -1, &t,
                       DT_CENTER | DT_WORDBREAK | DT_NOPREFIX );
            SelectObject( cv.dc, old_font );
        }
        RestoreDC( cv.dc, -1 );
    }

    /* pinned tiles */
    if (show_tbody)
    {
        SaveDC( cv.dc );
        IntersectClipRect( cv.dc, r_tbody.left, r_tbody.top, r_tbody.right, r_tbody.bottom );
        for (i = 0; i < tb_cfg.tile_count; i++)
        {
            RECT t = tile_rc[i];
            int w = t.right - t.left, h = t.bottom - t.top;
            int isz = max( S( 16 ), min( S( 96 ), min( w, h ) * 55 / 100 ));
            WCHAR name[96];

            if (!IntersectRect( &r, &tile_rc[i], &r_tbody )) continue;
            if (tile_icons[i])
                DrawIconEx( cv.dc, (t.left + t.right - isz) / 2, t.top + (h - isz) / 2 - (h >= S( 72 ) ? S( 8 ) : 0),
                            tile_icons[i], isz, isz, 0, NULL, DI_NORMAL );
            if (w >= S( 64 ) && h >= S( 64 ))
            {
                ui_display_name( tb_cfg.tiles[i].path, name, ARRAY_SIZE(name) );
                t.left += S( 8 ); t.right -= S( 6 ); t.bottom -= S( 6 );
                SetTextColor( cv.dc, RGB(255,255,255) );
                old_font = SelectObject( cv.dc, font_small );
                DrawTextW( cv.dc, name, -1, &t, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
                SelectObject( cv.dc, old_font );
            }
        }
        RestoreDC( cv.dc, -1 );
    }

    /* links */
    if (show_links)
    {
        SaveDC( cv.dc );
        IntersectClipRect( cv.dc, r_kbody.left, r_kbody.top, r_kbody.right, r_kbody.bottom );
        for (i = 0; i < tb_cfg.link_count; i++)
        {
            WCHAR label[96];
            int glyph;
            RECT t = link_rc[i];
            int gx = mirrored() ? t.right - S( 22 ) : t.left + S( 22 );

            if (t.bottom < r_kbody.top || t.top > r_kbody.bottom) continue;
            link_label( tb_cfg.links[i], label, ARRAY_SIZE(label), &glyph );
            ui_draw_glyph( cv.dc, glyph, gx, (t.top + t.bottom) / 2, S( 18 ), fg );
            if (mirrored()) { t.right = gx - S( 20 ); t.left += S( 8 ); }
            else { t.left = gx + S( 20 ); t.right -= S( 8 ); }
            SetTextColor( cv.dc, fg );
            old_font = SelectObject( cv.dc, font_ui );
            DrawTextW( cv.dc, label, -1, &t, (mirrored() ? DT_RIGHT : DT_LEFT) | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
            SelectObject( cv.dc, old_font );
        }
        RestoreDC( cv.dc, -1 );
    }

    /* the tile being dragged follows the pointer */
    if (tile_dragging && drag_tile >= 0 && drag_tile < tb_cfg.tile_count)
    {
        RECT g = tile_rc[drag_tile];
        int w = g.right - g.left, h = g.bottom - g.top;

        OffsetRect( &g, drag_cursor.x - (drag_origin.x), drag_cursor.y - (drag_origin.y) );
        GdiFlush();
        {
            RECT box;
            IntersectRect( &box, &g, &all );
            ui_fill( &cv, &box, tile_colors[drag_tile], 200 );
        }
        GdiFlush();
        if (tile_icons[drag_tile])
        {
            int isz = max( S( 16 ), min( S( 96 ), min( w, h ) * 55 / 100 ));
            DrawIconEx( cv.dc, (g.left + g.right - isz) / 2, g.top + (h - isz) / 2, tile_icons[drag_tile], isz, isz, 0, NULL, DI_NORMAL );
        }
    }

    if (sp_edit)
    {
        RECT *els[5] = { &r_user, &r_search, &r_lbody, &r_tbody, &r_kbody };
        int k;

        for (k = 0; k < 5; k++)
        {
            RECT e = *els[k], s;
            int hs = S( 9 ), t = (EL_SP_USER + k == sp_ed_el) ? 3 : 2;

            if (IsRectEmpty( &e )) continue;
            s = e; s.bottom = s.top + t;    ui_fill( &cv, &s, tb_cfg.accent, 255 );
            s = e; s.top = s.bottom - t;    ui_fill( &cv, &s, tb_cfg.accent, 255 );
            s = e; s.right = s.left + t;    ui_fill( &cv, &s, tb_cfg.accent, 255 );
            s = e; s.left = s.right - t;    ui_fill( &cv, &s, tb_cfg.accent, 255 );
            SetRect( &s, e.right - hs, e.bottom - hs, e.right, e.bottom );
            ui_fill( &cv, &s, RGB(255,255,255), 255 );
        }
        GdiFlush();
    }

    BitBlt( hdc, 0, 0, panel_w, panel_h, cv.dc, 0, 0, SRCCOPY );
    (void)y;
}

/* ------------------------------------------------------------------ */
/* input                                                                */
/* ------------------------------------------------------------------ */

static struct hit hit_test( int x, int y )
{
    struct hit h = { HIT_NONE, -1 };
    int i;

    for (i = 0; i < BAR_COUNT; i++)
    {
        RECT r;

        get_bar_item_rect( i, &r );
        if (pt_in( &r, x, y )) { h.kind = HIT_BAR; h.index = i; return h; }
    }
    if (bar_expanded && power_vertical() && pt_in( &r_bar, x, y )) { h.kind = HIT_BAR; return h; }
    if (!IsRectEmpty( &r_user ) && pt_in( &r_user, x, y )) { h.kind = HIT_USER; h.index = 0; return h; }
    if (!IsRectEmpty( &r_lcollapse ) && pt_in( &r_lcollapse, x, y )) { h.kind = HIT_LCOLLAPSE; h.index = 0; return h; }
    if (!IsRectEmpty( &r_shuffle ) && pt_in( &r_shuffle, x, y )) { h.kind = HIT_SHUFFLE; h.index = 0; return h; }
    if (!IsRectEmpty( &r_tcollapse ) && pt_in( &r_tcollapse, x, y )) { h.kind = HIT_TCOLLAPSE; h.index = 0; return h; }

    if (show_lbody && pt_in( &r_lbody, x, y ))
        for (i = n_cells - 1; i >= 0; i--)
            if ((cells[i].kind == CELL_APP || cells[i].kind == CELL_FOLDER) && pt_in( &cells[i].rc, x, y ))
            {
                h.kind = cells[i].kind == CELL_APP ? HIT_APP : HIT_FOLDER;
                h.index = cells[i].index;
                return h;
            }
    if (show_tbody && pt_in( &r_tbody, x, y ))
        for (i = 0; i < tb_cfg.tile_count; i++)
            if (pt_in( &tile_rc[i], x, y )) { h.kind = HIT_TILE; h.index = i; return h; }
    if (show_links && pt_in( &r_kbody, x, y ))
        for (i = 0; i < tb_cfg.link_count; i++)
            if (pt_in( &link_rc[i], x, y )) { h.kind = HIT_LINK; h.index = i; return h; }
    return h;
}

static void do_shuffle(void)
{
    tb_tiles_shuffle();            /* new random size, order and colour; the seed also reshuffles the app tiles */
    free_tile_icons();
    relayout();
}

/* the user name / picture opens a menu like Windows 10 */
static void show_user_menu( POINT screen )
{
    HMENU menu = CreatePopupMenu();
    int cmd;
    WCHAR path[MAX_PATH];

    AppendMenuW( menu, MF_STRING, 1, L"Change account name and picture..." );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, 2, L"Open your user folder" );
    AppendMenuW( menu, MF_STRING, 3, L"Open Documents" );
    AppendMenuW( menu, MF_STRING, 4, L"Open Desktop" );
    menu_open = TRUE;
    cmd = ui_track_menu( menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, screen.x, screen.y, panel );
    menu_open = FALSE;
    DestroyMenu( menu );
    if (!cmd) return;
    close_panel();
    switch (cmd)
    {
    case 1: show_settings_window( NULL, SETTINGS_PAGE_START ); break;
    case 2: if (SUCCEEDED( SHGetFolderPathW( NULL, CSIDL_PROFILE, NULL, 0, path ))) ShellExecuteW( NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL ); break;
    case 3: if (SUCCEEDED( SHGetFolderPathW( NULL, CSIDL_PERSONAL, NULL, 0, path ))) ShellExecuteW( NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL ); break;
    case 4: if (SUCCEEDED( SHGetFolderPathW( NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, path ))) ShellExecuteW( NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL ); break;
    }
}

static void activate( const struct hit *h )
{
    switch (h->kind)
    {
    case HIT_BAR:
        if (h->index >= 0) bar_action( h->index );
        break;
    case HIT_USER:
    {
        POINT pt = { r_user.left, r_user.bottom };

        ClientToScreen( panel, &pt );
        show_user_menu( pt );
        break;
    }
    case HIT_FOLDER:
        if (h->index >= 0 && h->index < n_groups) group_toggle( group_names[h->index] );
        layout_cells();
        InvalidateRect( panel, NULL, FALSE );
        break;
    case HIT_LCOLLAPSE:
        tb_cfg.sp_list_collapsed = !tb_cfg.sp_list_collapsed;
        tb_settings_save();
        relayout();
        break;
    case HIT_TCOLLAPSE:
        tb_cfg.sp_tiles_collapsed = !tb_cfg.sp_tiles_collapsed;
        tb_settings_save();
        relayout();
        break;
    case HIT_SHUFFLE:
        do_shuffle();
        break;
    case HIT_APP:
        if (h->index >= 0 && h->index < n_entries) launch( entries[h->index].path );
        break;
    case HIT_TILE:
        if (h->index >= 0 && h->index < tb_cfg.tile_count) launch( tb_cfg.tiles[h->index].path );
        break;
    case HIT_LINK:
        if (h->index >= 0 && h->index < tb_cfg.link_count) run_link( tb_cfg.links[h->index] );
        break;
    }
}

static void ensure_selection_visible(void)
{
    int e = selected_entry(), i;

    if (e < 0 || !show_lbody) return;
    for (i = 0; i < n_cells; i++)
    {
        if (cells[i].kind != CELL_APP || cells[i].index != e) continue;
        if (cells[i].rc.top < r_lbody.top) list_scroll -= r_lbody.top - cells[i].rc.top;
        else if (cells[i].rc.bottom > r_lbody.bottom) list_scroll += cells[i].rc.bottom - r_lbody.bottom;
        layout_cells();
        return;
    }
}

static void move_selection( int dir )
{
    int mode = tb_cfg.sp_list_mode;
    int cols = mode == SP_VIEW_2COL || mode == SP_VIEW_GRID2 ? 2 : (mode == SP_VIEW_GRID3 ? 3 : (mode == SP_VIEW_GRID4 ? 4 : (mode == SP_VIEW_GRID5 ? 5 : 1)));

    if (!n_vis) return;
    if (sel_vis < 0) sel_vis = dir > 0 ? 0 : n_vis - 1;
    else sel_vis = max( 0, min( n_vis - 1, sel_vis + dir * cols ));
    ensure_selection_visible();
    if (panel) InvalidateRect( panel, NULL, FALSE );
}

static void commit_selection(void)
{
    int e = selected_entry();

    if (e >= 0) launch( entries[e].path );
    else if (filter[0] && !n_vis) launch_text( filter );
}

static LRESULT CALLBACK edit_subproc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_KEYDOWN:
        switch (wp)
        {
        case VK_DOWN:   move_selection( +1 ); return 0;
        case VK_UP:     move_selection( -1 ); return 0;
        case VK_RETURN: commit_selection(); return 0;
        case VK_ESCAPE: sp_edit = FALSE; close_panel(); return 0;
        }
        break;
    case WM_CHAR:
        if (wp == VK_RETURN || wp == VK_ESCAPE) return 0;
        break;
    case WM_MOUSEWHEEL:           /* scroll the app list even while the search box has the focus */
        return SendMessageW( panel, msg, wp, lp );
    }
    return CallWindowProcW( edit_orig, hwnd, msg, wp, lp );
}

static void free_fonts_and_brush(void)
{
    if (font_ui) DeleteObject( font_ui );
    if (font_small) DeleteObject( font_small );
    if (font_head) DeleteObject( font_head );
    if (font_title) DeleteObject( font_title );
    if (box_brush) DeleteObject( box_brush );
    font_ui = font_small = font_head = font_title = NULL;
    box_brush = NULL;
}

static void create_fonts_and_brush(void)
{
    free_fonts_and_brush();
    font_ui    = ui_create_font( S( 14 ), FW_NORMAL );
    font_small = ui_create_font( S( 12 ), FW_NORMAL );
    font_head  = ui_create_font( S( 13 ), FW_SEMIBOLD );
    font_title = ui_create_font( S( 16 ), FW_SEMIBOLD );
    box_brush  = CreateSolidBrush( box_bg() );
}

static void watch_panel(void)
{
    POINT pt;
    RECT rc, bar;
    HWND fg;

    if (!start_panel_visible() || menu_open) return;
    if (GetTickCount() - show_tick < SHOW_GRACE_MS) return;

    fg = GetForegroundWindow();
    if (fg && fg != panel && GetAncestor( fg, GA_ROOT ) != panel && GetAncestor( fg, GA_ROOTOWNER ) != panel)
    {
        close_panel();
        return;
    }
    if ((GetAsyncKeyState( VK_LBUTTON ) | GetAsyncKeyState( VK_RBUTTON )) & 0x8000)
    {
        GetCursorPos( &pt );
        GetWindowRect( panel, &rc );
        if (!PtInRect( &rc, pt ) && !(taskbar_get_bar_rect( &bar ) && PtInRect( &bar, pt )))
            close_panel();
    }
}

static void update_hover( int x, int y )
{
    struct hit h = hit_test( x, y );

    if (h.kind != hot.kind || h.index != hot.index)
    {
        hot = h;
        InvalidateRect( panel, NULL, FALSE );
    }
}

static BOOL in_scrollbar( int x, int y )
{
    RECT sb = r_lbody;

    if (!show_lbody || list_max_scroll() <= 0) return FALSE;
    if (mirrored()) sb.right = sb.left + S( 12 ); else sb.left = sb.right - S( 12 );
    return pt_in( &sb, x, y );
}

static void drag_scrollbar( int y )
{
    int view = r_lbody.bottom - r_lbody.top, thumb_h = max( S( 24 ), view * view / max( 1, app_content_h ));
    int range = max( 1, view - thumb_h );

    list_scroll = (y - r_lbody.top - sb_grab) * list_max_scroll() / range;
    layout_cells();
    InvalidateRect( panel, NULL, FALSE );
}

static LRESULT CALLBACK panel_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_CREATE:
    {
        WCHAR hint[64];

        create_fonts_and_brush();
        edit = CreateWindowExW( 0, L"EDIT", NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_LEFT, 0, 0, 10, 10,
                                hwnd, (HMENU)ID_SEARCH_EDIT, GetModuleHandleW( NULL ), NULL );
        if (edit)
        {
            SendMessageW( edit, WM_SETFONT, (WPARAM)font_ui, TRUE );
            if (LoadStringW( NULL, IDS_SEARCH_HINT, hint, ARRAY_SIZE(hint) ))
                SendMessageW( edit, EM_SETCUEBANNER, TRUE, (LPARAM)hint );
            SendMessageW( edit, EM_SETLIMITTEXT, ARRAY_SIZE(filter) - 1, 0 );
            edit_orig = (WNDPROC)SetWindowLongPtrW( edit, GWLP_WNDPROC, (LONG_PTR)edit_subproc );
        }
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint( hwnd, &ps );

        paint_panel( hdc );
        EndPaint( hwnd, &ps );
        return 0;
    }

    case WM_CTLCOLOREDIT:
        if ((HWND)lp == edit)
        {
            SetTextColor( (HDC)wp, RGB(20,20,20) );
            SetBkColor( (HDC)wp, box_bg() );
            return (LRESULT)box_brush;
        }
        break;

    case WM_COMMAND:
        if (LOWORD( wp ) == ID_SEARCH_EDIT && HIWORD( wp ) == EN_CHANGE)
        {
            GetWindowTextW( edit, filter, ARRAY_SIZE(filter) );
            apply_filter();
            layout_cells();
            InvalidateRect( hwnd, NULL, FALSE );
        }
        return 0;

    case WM_MEASUREITEM:
    case WM_DRAWITEM:
    {
        LRESULT res;

        if (ui_menu_handle( msg, lp, &res )) return res;
        break;
    }

    case WM_LBUTTONDOWN:
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp );

        if (sp_edit)
        {
            BOOL corner;

            sp_ed_el = sp_edit_pick( x, y, &corner );
            if (sp_ed_el >= 0)
            {
                sp_ed_move = !corner; sp_ed_size = corner;
                sp_ed_last.x = x; sp_ed_last.y = y;
                SetCapture( hwnd );
            }
            InvalidateRect( hwnd, NULL, FALSE );
            return 0;
        }
        if (edit && IsWindowVisible( edit ) && pt_in( &r_search, x, y )) { SetFocus( edit ); return 0; }
        if (in_scrollbar( x, y ))
        {
            int view = r_lbody.bottom - r_lbody.top, thumb_h = max( S( 24 ), view * view / max( 1, app_content_h ));
            int thumb_y = r_lbody.top + (view - thumb_h) * list_scroll / max( 1, list_max_scroll() );

            sb_grab = (y >= thumb_y && y < thumb_y + thumb_h) ? y - thumb_y : thumb_h / 2;
            sb_dragging = TRUE;
            SetCapture( hwnd );
            drag_scrollbar( y );
        }
        else
        {
            struct hit h = hit_test( x, y );

            if (h.kind == HIT_APP || h.kind == HIT_FOLDER)     /* a click, or the list is dragged */
            {
                pan_pending = TRUE; panning = FALSE;
                pan_origin.x = x; pan_origin.y = y;
                pan_start_scroll = list_scroll;
                SetCapture( hwnd );
            }
            else if (h.kind == HIT_TILE)             /* a click, or the start of a drag */
            {
                drag_tile = h.index;
                drop_tile = -1;
                tile_dragging = FALSE;
                drag_origin.x = drag_cursor.x = x;
                drag_origin.y = drag_cursor.y = y;
                SetCapture( hwnd );
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE:
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp );

        if (sp_edit)
        {
            if (sp_ed_move || sp_ed_size)
            {
                ui_el_drag( sp_ed_el, x - sp_ed_last.x, y - sp_ed_last.y, sp_ed_size );
                sp_ed_last.x = x; sp_ed_last.y = y;
                layout_panel();
                InvalidateRect( hwnd, NULL, FALSE );
            }
            return 0;
        }
        if (!tracking)
        {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            if (TrackMouseEvent( &tme )) tracking = TRUE;
        }
        if (sb_dragging) { drag_scrollbar( y ); return 0; }
        if (pan_pending)
        {
            if (!panning && abs( y - pan_origin.y ) > S( 8 )) panning = TRUE;
            if (panning)
            {
                list_scroll = pan_start_scroll - (y - pan_origin.y);
                layout_cells();
                InvalidateRect( hwnd, NULL, FALSE );
            }
            return 0;
        }
        if (drag_tile >= 0)
        {
            int i;

            drag_cursor.x = x;
            drag_cursor.y = y;
            if (!tile_dragging && (abs( x - drag_origin.x ) > DRAG_START || abs( y - drag_origin.y ) > DRAG_START))
                tile_dragging = TRUE;
            if (tile_dragging)
            {
                for (i = 0; i < tb_cfg.tile_count; i++)
                    if (i != drag_tile && pt_in( &tile_rc[i], x, y )) { drop_tile = i; break; }
                InvalidateRect( hwnd, NULL, FALSE );
            }
            return 0;
        }
        update_hover( x, y );
        return 0;
    }

    case WM_MOUSELEAVE:
        tracking = FALSE;
        hot.kind = HIT_NONE;
        hot.index = -1;
        InvalidateRect( hwnd, NULL, FALSE );
        return 0;

    case WM_LBUTTONUP:
        if (sp_edit)
        {
            if (sp_ed_move || sp_ed_size) { sp_ed_move = sp_ed_size = FALSE; ReleaseCapture(); tb_settings_save(); }
            return 0;
        }
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp );

        if (sb_dragging)
        {
            sb_dragging = FALSE;
            ReleaseCapture();
            InvalidateRect( hwnd, NULL, FALSE );
            return 0;
        }
        if (pan_pending)
        {
            BOOL was_pan = panning;

            pan_pending = panning = FALSE;
            ReleaseCapture();
            if (!was_pan) { struct hit h = hit_test( x, y ); activate( &h ); }
            else update_hover( x, y );
            return 0;
        }
        if (drag_tile >= 0)
        {
            int from = drag_tile, to = drop_tile;
            BOOL moved = tile_dragging;

            drag_tile = drop_tile = -1;
            tile_dragging = FALSE;
            ReleaseCapture();
            if (moved)
            {
                if (to >= 0 && to != from)
                {
                    tb_tile_move_to( from, to );
                    free_tile_icons();
                    relayout();
                }
                else InvalidateRect( hwnd, NULL, FALSE );
            }
            else
            {
                struct hit h = hit_test( x, y );

                if (h.kind == HIT_TILE && h.index == from) activate( &h );
            }
            return 0;
        }
        {
            struct hit h = hit_test( x, y );

            activate( &h );
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        sb_dragging = FALSE;
        pan_pending = panning = FALSE;
        if (tile_dragging) InvalidateRect( hwnd, NULL, FALSE );
        tile_dragging = FALSE;
        drag_tile = drop_tile = -1;
        return 0;

    case WM_RBUTTONUP:
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp );
        POINT screen = { x, y };
        struct hit h;

        if (sp_edit)
        {
            HMENU m = CreatePopupMenu();
            BOOL corner;
            int el = sp_edit_pick( x, y, &corner ), cmd;

            ClientToScreen( hwnd, &screen );
            if (el >= 0) { AppendMenuW( m, MF_STRING, ID_TB_EL_RESET, L"Reset this element" ); AppendMenuW( m, MF_SEPARATOR, 0, NULL ); }
            AppendMenuW( m, MF_STRING, ID_TB_EL_RESET_ALL, L"Reset all elements" );
            AppendMenuW( m, MF_STRING, ID_TB_EDIT_DONE, L"Done editing" );
            menu_open = TRUE;
            cmd = ui_track_menu( m, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, screen.x, screen.y, hwnd );
            menu_open = FALSE;
            DestroyMenu( m );
            if (cmd == ID_TB_EL_RESET) ui_el_reset( el );
            else if (cmd == ID_TB_EL_RESET_ALL) ui_el_reset( -1 );
            else if (cmd == ID_TB_EDIT_DONE) sp_edit = FALSE;
            else return 0;
            tb_settings_save();
            layout_panel();
            InvalidateRect( hwnd, NULL, FALSE );
            return 0;
        }
        h = hit_test( x, y );
        ClientToScreen( hwnd, &screen );
        if (h.kind == HIT_APP) show_row_menu( h.index, screen );
        else if (h.kind == HIT_TILE) show_tile_menu( h.index, screen );
        else if (h.kind == HIT_BAR && h.index >= 0) show_bar_menu( h.index, screen );
        else if (h.kind == HIT_NONE) show_add_app_menu( screen );
        return 0;
    }

    case WM_MOUSEWHEEL:
    {
        POINT pt = { (short)LOWORD( lp ), (short)HIWORD( lp ) };
        int step = S( 60 ) * GET_WHEEL_DELTA_WPARAM( wp ) / WHEEL_DELTA;

        ScreenToClient( hwnd, &pt );
        if (show_tbody && pt_in( &r_thdr, pt.x, pt.y ) | pt_in( &r_tbody, pt.x, pt.y )) tiles_scroll -= step;
        else if (show_links && (pt_in( &r_khdr, pt.x, pt.y ) || pt_in( &r_kbody, pt.x, pt.y ))) links_scroll -= step;
        else list_scroll -= step;
        layout_cells();
        update_hover( pt.x, pt.y );
        InvalidateRect( hwnd, NULL, FALSE );
        return 0;
    }

    case WM_KEYDOWN:
        switch (wp)
        {
        case VK_ESCAPE: sp_edit = FALSE; close_panel(); return 0;
        case VK_DOWN:   move_selection( +1 ); return 0;
        case VK_UP:     move_selection( -1 ); return 0;
        case VK_RETURN: commit_selection(); return 0;
        }
        break;

    case WM_ACTIVATE:
        if (LOWORD( wp ) == WA_INACTIVE && !menu_open && GetTickCount() - show_tick > SHOW_GRACE_MS)
            close_panel();
        else if (LOWORD( wp ) != WA_INACTIVE && edit && IsWindowVisible( edit )) SetFocus( edit );
        return 0;

    /* the search box must always get the typing, even if focus landed on the panel itself */
    case WM_SETFOCUS:
        if (edit && IsWindowVisible( edit )) SetFocus( edit );
        return 0;

    case WM_CHAR:
        if (edit && IsWindowVisible( edit ) && wp >= 32)
        {
            SetFocus( edit );
            SendMessageW( edit, WM_CHAR, wp, lp );
        }
        return 0;

    case WM_TIMER:
        if (wp == TIMER_WATCH) watch_panel();
        return 0;

    case WM_MOUSEACTIVATE:
        return MA_ACTIVATE;

    case WM_CLOSE:
        close_panel();
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

static BOOL ensure_panel(void)
{
    static BOOL registered;
    HINSTANCE inst = GetModuleHandleW( NULL );

    if (panel) return TRUE;

    if (!registered)
    {
        WNDCLASSEXW wc;

        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = panel_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
        wc.lpszClassName = L"WineStartPanel";
        if (!RegisterClassExW( &wc )) return FALSE;
        registered = TRUE;
    }

    layout_panel();
    panel = CreateWindowExW( WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"WineStartPanel", NULL,
                             WS_POPUP | WS_CLIPCHILDREN, 0, 0, panel_w, panel_h, NULL, NULL, inst, NULL );
    return panel != NULL;
}

/* SetForegroundWindow alone is refused when explorer is not the foreground process (typical on
 * Winlator), which leaves the keyboard on another window: attach to its input queue first. */
static void force_foreground( HWND hwnd )
{
    HWND fg = GetForegroundWindow();
    DWORD me = GetCurrentThreadId(), other = fg ? GetWindowThreadProcessId( fg, NULL ) : 0;
    BOOL attached = other && other != me && AttachThreadInput( me, other, TRUE );

    SetForegroundWindow( hwnd );
    BringWindowToTop( hwnd );
    SetActiveWindow( hwnd );
    if (attached) AttachThreadInput( me, other, FALSE );
}

static int sp_edit_pick( int x, int y, BOOL *corner )
{
    RECT *els[5] = { &r_user, &r_search, &r_lbody, &r_tbody, &r_kbody };
    int k;

    if (corner) *corner = FALSE;
    for (k = 4; k >= 0; k--)
        if (ui_el_hit( els[k], x, y, corner )) return EL_SP_USER + k;
    return -1;
}

BOOL show_start_panel( HWND owner )
{
    if (tb_cfg.classic_start) return FALSE;
    if (!ensure_panel()) return FALSE;

    if (!n_entries || GetTickCount() - last_scan > 60000) scan_start_menu();

    filter[0] = 0;
    if (edit) SetWindowTextW( edit, L"" );
    bar_expanded = FALSE;
    list_scroll = tiles_scroll = links_scroll = 0;
    hot.kind = HIT_NONE;
    hot.index = -1;
    apply_filter();
    layout_panel();
    position_panel();

    show_tick = GetTickCount();
    ShowWindow( panel, SW_SHOW );
    force_foreground( panel );
    if (edit && show_search) SetFocus( edit );
    SetTimer( panel, TIMER_WATCH, WATCH_MS, NULL );
    InvalidateRect( panel, NULL, FALSE );
    return TRUE;
}

/* opened from the taskbar menus: the panel stays up while its elements are moved and resized */
void start_panel_edit_layout(void)
{
    sp_edit = FALSE;
    if (!show_start_panel( NULL )) return;
    sp_edit = TRUE;
    sp_ed_el = -1;
    InvalidateRect( panel, NULL, FALSE );
}

/* called by tb_settings_apply(): layout, colours, tiles, picture may have changed */
void startpanel_settings_changed(void)
{
    if (!panel) return;
    create_fonts_and_brush();
    if (edit) SendMessageW( edit, WM_SETFONT, (WPARAM)font_ui, TRUE );
    free_tile_icons();
    relayout();
}

/* ================================================================== */
/* Part 2 - classic Start menu and shortcut helpers                     */
/* ================================================================== */

struct menu_item
{
    struct list entry;
    LPWSTR displayname;

    /* parent information */
    struct menu_item* parent;
    LPITEMIDLIST pidl; /* relative to parent; absolute if parent->pidl is NULL */

    /* folder information */
    IShellFolder* folder;
    struct menu_item* base;
    HMENU menuhandle;
    BOOL menu_filled;
    HBITMAP hbitmap;
};

static struct list items = LIST_INIT(items);

static struct menu_item root_menu;
static struct menu_item public_startmenu;
static struct menu_item user_startmenu;

extern IShellLinkW *load_shelllink(const WCHAR *path);
extern HICON extract_icon(IShellLinkW *link, BOOL large_icon);

#define MENU_ID_RUN 1
#define MENU_ID_EXIT 2
#define MENU_ID_FILE_EXPLORER 3

/* Launches a new instance of this same explorer.exe binary with the given
 * command line arguments (e.g. L"/root,\"C:\\\\foo\""), which is how the
 * native file-manager window (see explorer.c's make_explorer_window) is
 * opened: explorer.exe acts as a file manager when started without
 * /desktop. Using GetModuleFileNameW rather than a hardcoded path
 * guarantees we relaunch this exact binary, wherever it's installed. */
static BOOL spawn_explorer_window(const WCHAR *args)
{
    WCHAR self_path[MAX_PATH];
    WCHAR cmdline[MAX_PATH * 3];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    BOOL ret;

    if (!GetModuleFileNameW(NULL, self_path, ARRAY_SIZE(self_path)))
    {
        WARN( "GetModuleFileNameW failed, error %lu\n", GetLastError() );
        return FALSE;
    }

    swprintf(cmdline, ARRAY_SIZE(cmdline), L"\"%s\" %s", self_path, args ? args : L"");

    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);

    ret = CreateProcessW(self_path, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    if (!ret)
    {
        WARN( "failed to relaunch %s, error %lu\n", debugstr_w(self_path), GetLastError() );
        return FALSE;
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return TRUE;
}

/* opens the native file-manager window for the given folder path */
void open_file_manager(const WCHAR *path)
{
    WCHAR args[MAX_PATH + 16];

    swprintf(args, ARRAY_SIZE(args), L"/root,\"%s\"", path);
    spawn_explorer_window(args);
}

static ULONG copy_pidls(struct menu_item* item, LPITEMIDLIST dest)
{
    ULONG item_size;
    ULONG bytes_copied = 2;

    if (item->parent->pidl)
    {
        bytes_copied = copy_pidls(item->parent, dest);
    }

    item_size = ILGetSize(item->pidl);

    if (dest)
        memcpy(((char*)dest) + bytes_copied - 2, item->pidl, item_size);

    return bytes_copied + item_size - 2;
}

static LPITEMIDLIST build_pidl(struct menu_item* item)
{
    ULONG length;
    LPITEMIDLIST result;

    length = copy_pidls(item, NULL);

    result = CoTaskMemAlloc(length);

    copy_pidls(item, result);

    return result;
}

static void exec_item(struct menu_item* item)
{
    LPITEMIDLIST abs_pidl;
    SHELLEXECUTEINFOW sei;

    abs_pidl = build_pidl(item);

    if (item->folder)
    {
        WCHAR path[MAX_PATH];

        /* real filesystem folder: open our own file-manager window directly,
         * instead of depending on a registry association round-trip */
        if (SHGetPathFromIDListW(abs_pidl, path))
        {
            open_file_manager(path);
            CoTaskMemFree(abs_pidl);
            return;
        }
        /* virtual folder (Control Panel etc.) has no filesystem path; fall
         * through to ShellExecuteExW below, same as before this change */
    }

    ZeroMemory(&sei, sizeof(sei));
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_IDLIST;
    sei.nShow = SW_SHOWNORMAL;
    sei.lpIDList = abs_pidl;

    ShellExecuteExW(&sei);

    CoTaskMemFree(abs_pidl);
}

static HRESULT pidl_to_shellfolder(LPITEMIDLIST pidl, LPWSTR *displayname, IShellFolder **out_folder)
{
    IShellFolder* parent_folder=NULL;
    LPCITEMIDLIST relative_pidl=NULL;
    STRRET strret;
    HRESULT hr;

    hr = SHBindToParent(pidl, &IID_IShellFolder, (void**)&parent_folder, &relative_pidl);

    if (displayname)
    {
        if (SUCCEEDED(hr))
            hr = IShellFolder_GetDisplayNameOf(parent_folder, relative_pidl, SHGDN_INFOLDER, &strret);

        if (SUCCEEDED(hr))
            hr = StrRetToStrW(&strret, NULL, displayname);
    }

    if (SUCCEEDED(hr))
        hr = IShellFolder_BindToObject(parent_folder, relative_pidl, NULL, &IID_IShellFolder, (void**)out_folder);

    if (parent_folder)
        IShellFolder_Release(parent_folder);

    return hr;
}

static BOOL shell_folder_is_empty(IShellFolder* folder)
{
    IEnumIDList* enumidl;
    LPITEMIDLIST pidl=NULL;

    if (IShellFolder_EnumObjects(folder, NULL, SHCONTF_NONFOLDERS, &enumidl) == S_OK)
    {
        if (IEnumIDList_Next(enumidl, 1, &pidl, NULL) == S_OK)
        {
            CoTaskMemFree(pidl);
            IEnumIDList_Release(enumidl);
            return FALSE;
        }

        IEnumIDList_Release(enumidl);
    }

    if (IShellFolder_EnumObjects(folder, NULL, SHCONTF_FOLDERS, &enumidl) == S_OK)
    {
        BOOL found = FALSE;
        IShellFolder *child_folder;

        while (!found && IEnumIDList_Next(enumidl, 1, &pidl, NULL) == S_OK)
        {
            if (IShellFolder_BindToObject(folder, pidl, NULL, &IID_IShellFolder, (void *)&child_folder) == S_OK)
            {
                if (!shell_folder_is_empty(child_folder))
                    found = TRUE;

                IShellFolder_Release(child_folder);
            }

            CoTaskMemFree(pidl);
        }

        IEnumIDList_Release(enumidl);

        if (found)
            return FALSE;
    }

    return TRUE;
}

static HBITMAP icon_to_bitmap(HICON hicon) 
{
    ICONINFO iconInfo;
    BITMAP bitmapInfo;
    HBITMAP hbitmap;
    HBITMAP hOldBitmap;
    HDC hdc = NULL;
    RECT rect;

    GetIconInfo(hicon, &iconInfo);
    GetObjectW(iconInfo.hbmColor, sizeof(BITMAP), &bitmapInfo);

    hdc = CreateCompatibleDC(NULL);
    hbitmap = CreateBitmap(bitmapInfo.bmWidth, bitmapInfo.bmHeight, 1, 32, NULL);
    hOldBitmap = SelectObject(hdc, hbitmap);

    SetRect(&rect, 0, 0, bitmapInfo.bmWidth, bitmapInfo.bmHeight);
    FillRect(hdc, &rect, (HBRUSH)(COLOR_MENU + 1));
    DrawIconEx(hdc, 0, 0, hicon, bitmapInfo.bmWidth, bitmapInfo.bmHeight, 0, 0, DI_NORMAL);

    SelectObject(hdc, hOldBitmap);
    DeleteDC(hdc);
    DestroyIcon(hicon);
    return hbitmap;
}

static int get_icon_index(WCHAR *name, BOOL folder)
{
    int iconIndex;

    if (!lstrcmpW(L"Control Panel", name))
    {
        iconIndex = 36;
    }
    else if (!lstrcmpW(L"Programs", name))
    {
        iconIndex = 513;
    }
    else if (!lstrcmpW(L"Internet Settings", name))
    {
        iconIndex = 14;
    }
    else if (!lstrcmpW(L"System Tools", name))
    {
        iconIndex = 37;
    }
    else if (!lstrcmpW(L"Game Controllers", name))
    {
        iconIndex = 514;
    }
    else if (!lstrcmpW(L"Add/Remove Programs", name))
    {
        iconIndex = 148;
    }
    else if (!lstrcmpW(L"Display Settings", name))
    {
        iconIndex = 177;
    }
    else
    {
        iconIndex = folder ? 4 : 30;
    }

    return -iconIndex;
}

/* add an individual file or folder to the menu, takes ownership of pidl */
static struct menu_item* add_shell_item(struct menu_item* parent, LPITEMIDLIST pidl)
{
    struct menu_item* item;
    MENUITEMINFOW mii;
    HMENU parent_menu;
    int existing_item_count, i;
    BOOL match = FALSE;
    SFGAOF flags;

    item = calloc( 1, sizeof(struct menu_item) );

    if (parent->pidl == NULL)
    {
        pidl_to_shellfolder(pidl, &item->displayname, &item->folder);
    }
    else
    {
        STRRET strret;

        if (SUCCEEDED(IShellFolder_GetDisplayNameOf(parent->folder, pidl, SHGDN_INFOLDER, &strret)))
            StrRetToStrW(&strret, NULL, &item->displayname);

        flags = SFGAO_FOLDER;
        IShellFolder_GetAttributesOf(parent->folder, 1, (LPCITEMIDLIST*)&pidl, &flags);

        if (flags & SFGAO_FOLDER)
            IShellFolder_BindToObject(parent->folder, pidl, NULL, &IID_IShellFolder, (void *)&item->folder);
    }

    if (item->folder && shell_folder_is_empty(item->folder))
    {
        IShellFolder_Release(item->folder);
        free( item->displayname );
        free( item );
        CoTaskMemFree(pidl);
        return NULL;
    }

    parent_menu = parent->menuhandle;

    item->parent = parent;
    item->pidl = pidl;
    item->hbitmap = NULL;

    existing_item_count = GetMenuItemCount(parent_menu);
    mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_SUBMENU|MIIM_DATA;

    /* search for an existing menu item with this name or the spot to insert this item */
    if (parent->pidl != NULL)
    {
        for (i=0; i<existing_item_count; i++)
        {
            struct menu_item* existing_item;
            int cmp;

            GetMenuItemInfoW(parent_menu, i, TRUE, &mii);
            existing_item = ((struct menu_item*)mii.dwItemData);

            if (!existing_item)
                continue;

            /* folders before files */
            if (existing_item->folder && !item->folder)
                continue;
            if (!existing_item->folder && item->folder)
                break;

            cmp = CompareStringW(LOCALE_USER_DEFAULT, NORM_IGNORECASE, item->displayname, -1, existing_item->displayname, -1);

            if (cmp == CSTR_LESS_THAN)
                break;

            if (cmp == CSTR_EQUAL)
            {
                match = TRUE;
                break;
            }
        }
    }
    else
        /* This item manually added to the root menu, so put it at the end */
        i = existing_item_count;

    if (!match)
    {
        HICON hicon = NULL;
        WCHAR wszPath[MAX_PATH];
        LPITEMIDLIST abs_pidl;
        IShellLinkW *link;        

        /* no existing item with the same name; just add it */
        mii.fMask = MIIM_STRING|MIIM_DATA|MIIM_BITMAP;
        mii.dwTypeData = item->displayname;
        mii.dwItemData = (ULONG_PTR)item;

        abs_pidl = build_pidl(item);
        SHGetPathFromIDListW(abs_pidl, wszPath);
        CoTaskMemFree(abs_pidl);

        if (item->folder)
        {
            MENUINFO mi;
            item->menuhandle = CreatePopupMenu();
            mii.fMask |= MIIM_SUBMENU;
            mii.hSubMenu = item->menuhandle;

            mi.cbSize = sizeof(mi);
            mi.fMask = MIM_MENUDATA|MIM_STYLE;
            mi.dwStyle = MNS_CHECKORBMP;
            mi.dwMenuData = (ULONG_PTR)item;
            SetMenuInfo(item->menuhandle, &mi);
        }
        else if ((link = load_shelllink(wszPath))) 
        {
            hicon = extract_icon(link, FALSE);
            IShellLinkW_Release(link);
        }        

        if (!hicon)
        {
            int iconIndex = get_icon_index(item->displayname, item->folder ? TRUE : FALSE);
            ExtractIconExA("shell32.dll", iconIndex, NULL, &hicon, 1);
        }

        item->hbitmap = icon_to_bitmap(hicon);
        mii.hbmpItem = item->hbitmap;
        InsertMenuItemW(parent->menuhandle, i, TRUE, &mii);

        list_add_tail(&items, &item->entry);
    }
    else if (item->folder)
    {
        /* there is an existing folder with the same name, combine them */
        MENUINFO mi;

        item->base = (struct menu_item*)mii.dwItemData;
        item->menuhandle = item->base->menuhandle;

        mii.dwItemData = (ULONG_PTR)item;
        SetMenuItemInfoW(parent_menu, i, TRUE, &mii);

        mi.cbSize = sizeof(mi);
        mi.fMask = MIM_MENUDATA|MIM_STYLE;
        mi.dwStyle = MNS_CHECKORBMP;
        mi.dwMenuData = (ULONG_PTR)item;
        SetMenuInfo(item->menuhandle, &mi);

        list_add_tail(&items, &item->entry);
    }
    else {
        /* duplicate shortcut, do nothing */
        free( item->displayname );
        free( item );
        CoTaskMemFree(pidl);
        item = NULL;
    }

    return item;
}

static void add_folder_contents(struct menu_item* parent)
{
    IEnumIDList* enumidl;

    if (IShellFolder_EnumObjects(parent->folder, NULL,
        SHCONTF_FOLDERS|SHCONTF_NONFOLDERS, &enumidl) == S_OK)
    {
        LPITEMIDLIST rel_pidl=NULL;
        while (S_OK == IEnumIDList_Next(enumidl, 1, &rel_pidl, NULL))
        {
            add_shell_item(parent, rel_pidl);
        }

        IEnumIDList_Release(enumidl);
    }
}

static void destroy_menus(void)
{
    if (!root_menu.menuhandle)
        return;

    DestroyMenu(root_menu.menuhandle);
    root_menu.menuhandle = NULL;

    if (root_menu.hbitmap)
    {
        DeleteObject(root_menu.hbitmap);
        root_menu.hbitmap = NULL;
    }    

    while (!list_empty(&items))
    {
        struct menu_item* item;

        item = LIST_ENTRY(list_head(&items), struct menu_item, entry);

        if (item->folder)
            IShellFolder_Release(item->folder);

        if (item->hbitmap)
        {
            DeleteObject(item->hbitmap);
            item->hbitmap = NULL;            
        }

        CoTaskMemFree(item->pidl);
        CoTaskMemFree(item->displayname);

        list_remove(&item->entry);
        free( item );
    }
}

static void fill_menu(struct menu_item* item)
{
    if (!item->menu_filled)
    {
        add_folder_contents(item);

        if (item->base)
        {
            fill_menu(item->base);
        }

        item->menu_filled = TRUE;
    }
}

static void run_dialog(void)
{
    void (WINAPI *pRunFileDlg)(HWND owner, HICON icon, const char *dir,
                               const char *title, const char *desc, DWORD flags);
    HMODULE hShell32;

    hShell32 = LoadLibraryW(L"shell32");
    pRunFileDlg = (void*)GetProcAddress(hShell32, (LPCSTR)61);

    pRunFileDlg(NULL, NULL, NULL, NULL, NULL, 0);

    FreeLibrary(hShell32);
}

static void shut_down(HWND hwnd)
{
    WCHAR prompt[256];
    int ret;

    LoadStringW(NULL, IDS_EXIT_PROMPT, prompt, ARRAY_SIZE(prompt));
    ret = MessageBoxW(hwnd, prompt, L"Wine", MB_YESNO|MB_ICONQUESTION|MB_SYSTEMMODAL);
    if (ret == IDYES)
        ExitWindows(0, 0);
}

LRESULT menu_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg)
    {
    case WM_INITMENUPOPUP:
        {
            HMENU hmenu = (HMENU)wparam;
            struct menu_item* item;
            MENUINFO mi;

            mi.cbSize = sizeof(mi);
            mi.fMask = MIM_MENUDATA;
            GetMenuInfo(hmenu, &mi);
            item = (struct menu_item*)mi.dwMenuData;

            if (item)
                fill_menu(item);
            return 0;
        }
        break;

    case WM_MENUCOMMAND:
        {
            HMENU hmenu = (HMENU)lparam;
            struct menu_item* item;
            MENUITEMINFOW mii;

            mii.cbSize = sizeof(mii);
            mii.fMask = MIIM_DATA|MIIM_ID;
            GetMenuItemInfoW(hmenu, wparam, TRUE, &mii);
            item = (struct menu_item*)mii.dwItemData;

            if (item)
                exec_item(item);
            else if (mii.wID == MENU_ID_RUN)
                run_dialog();
            else if (mii.wID == MENU_ID_FILE_EXPLORER)
                spawn_explorer_window(L"");
            else if (mii.wID == MENU_ID_EXIT)
                shut_down(hwnd);

            destroy_menus();

            return 0;
        }
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void do_startmenu(HWND hwnd)
{
    LPITEMIDLIST pidl;
    MENUINFO mi;
    MENUITEMINFOW mii;
    RECT rc={0,0,0,0};
    TPMPARAMS tpm;
    HICON hicon = NULL;
    WCHAR label[64];

    /* Windows 10 style start panel first; classic popup menu only as a fallback
     * (or when "classic start menu" is selected in the settings) */
    if (show_start_panel(hwnd)) return;

    destroy_menus();

    TRACE( "creating start menu\n" );

    root_menu.menuhandle = public_startmenu.menuhandle = user_startmenu.menuhandle = CreatePopupMenu();
    if (!root_menu.menuhandle)
    {
        return;
    }

    user_startmenu.parent = public_startmenu.parent = &root_menu;
    user_startmenu.base = &public_startmenu;
    user_startmenu.menu_filled = public_startmenu.menu_filled = FALSE;

    if (!user_startmenu.pidl)
        SHGetSpecialFolderLocation(NULL, CSIDL_STARTMENU, &user_startmenu.pidl);

    if (!user_startmenu.folder)
        pidl_to_shellfolder(user_startmenu.pidl, NULL, &user_startmenu.folder);

    if (!public_startmenu.pidl)
        SHGetSpecialFolderLocation(NULL, CSIDL_COMMON_STARTMENU, &public_startmenu.pidl);

    if (!public_startmenu.folder)
        pidl_to_shellfolder(public_startmenu.pidl, NULL, &public_startmenu.folder);

    if ((user_startmenu.folder && !shell_folder_is_empty(user_startmenu.folder)) ||
        (public_startmenu.folder && !shell_folder_is_empty(public_startmenu.folder)))
    {
        fill_menu(&user_startmenu);

        AppendMenuW(root_menu.menuhandle, MF_SEPARATOR, 0, NULL);
    }

    LoadStringW(NULL, IDS_FILE_EXPLORER_LABEL, label, ARRAY_SIZE(label));
    mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_STRING|MIIM_ID|MIIM_BITMAP;
    mii.dwTypeData = label;
    mii.wID = MENU_ID_FILE_EXPLORER;

    /* classic shell32.dll "My Computer" icon; falls back to a generic icon
     * if this index doesn't resolve to it in this shell32 build */
    ExtractIconExA("shell32.dll", -15, NULL, &hicon, 1);
    root_menu.hbitmap = icon_to_bitmap(hicon);
    mii.hbmpItem = root_menu.hbitmap;
    InsertMenuItemW(root_menu.menuhandle, -1, TRUE, &mii);

    if (SUCCEEDED(SHGetSpecialFolderLocation(NULL, CSIDL_CONTROLS, &pidl)))
        add_shell_item(&root_menu, pidl);

    LoadStringW(NULL, IDS_RUN, label, ARRAY_SIZE(label));
    mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_STRING|MIIM_ID|MIIM_BITMAP;
    mii.dwTypeData = label;
    mii.wID = MENU_ID_RUN;

    ExtractIconExA("shell32.dll", -515, NULL, &hicon, 1);
    root_menu.hbitmap = icon_to_bitmap(hicon);
    mii.hbmpItem = root_menu.hbitmap;
    InsertMenuItemW(root_menu.menuhandle, -1, TRUE, &mii);

    mii.fMask = MIIM_FTYPE;
    mii.fType = MFT_SEPARATOR;
    InsertMenuItemW(root_menu.menuhandle, -1, TRUE, &mii);

    LoadStringW(NULL, IDS_EXIT_LABEL, label, ARRAY_SIZE(label));
    mii.fMask = MIIM_STRING|MIIM_ID|MIIM_BITMAP;
    mii.dwTypeData = label;
    mii.wID = MENU_ID_EXIT;

    ExtractIconExA("shell32.dll", -28, NULL, &hicon, 1);
    root_menu.hbitmap = icon_to_bitmap(hicon);
    mii.hbmpItem = root_menu.hbitmap;
    InsertMenuItemW(root_menu.menuhandle, -1, TRUE, &mii);

    mi.cbSize = sizeof(mi);
    mi.fMask = MIM_STYLE;
    mi.dwStyle = MNS_NOTIFYBYPOS|MNS_CHECKORBMP;
    SetMenuInfo(root_menu.menuhandle, &mi);

    {
        UINT flags;
        int x, y;

        if (!taskbar_get_start_rect(&rc)) GetWindowRect(hwnd, &rc);

        switch (tb_cfg.edge)
        {
        case TB_EDGE_TOP:   flags = TPM_LEFTALIGN|TPM_TOPALIGN|TPM_VERTICAL;  x = rc.left;  y = rc.bottom; break;
        case TB_EDGE_LEFT:  flags = TPM_LEFTALIGN|TPM_TOPALIGN|TPM_HORIZONTAL; x = rc.right; y = rc.top;    break;
        case TB_EDGE_RIGHT: flags = TPM_RIGHTALIGN|TPM_TOPALIGN|TPM_HORIZONTAL; x = rc.left; y = rc.top;    break;
        default:            flags = TPM_LEFTALIGN|TPM_BOTTOMALIGN|TPM_VERTICAL; x = rc.left;  y = rc.top;    break;
        }

        tpm.cbSize = sizeof(tpm);
        tpm.rcExclude = rc;

        taskbar_set_menu_active(TRUE);
        if (!TrackPopupMenuEx(root_menu.menuhandle, flags, x, y, hwnd, &tpm))
        {
            ERR( "couldn't display menu\n" );
        }
        taskbar_set_menu_active(FALSE);
    }
}
