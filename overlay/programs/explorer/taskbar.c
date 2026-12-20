/*
 * Windows 10 style taskbar: layout, rendering, input, auto-hide, clock,
 * pinned shortcuts, drag-reorder, show-desktop button.
 *
 * The tray icon protocol itself (Shell_NotifyIcon, balloons...) still lives in
 * systray.c; this file owns everything else drawn on the Shell_TrayWnd window.
 *
 * Rendering model: the whole bar is painted by us into an off-screen DIB:
 *   1. a cached background (wallpaper snapshot -> optional blur -> tint ->
 *      glass highlights) is copied in,
 *   2. translucent hover/active overlays and the running-app indicators are
 *      blended in by hand,
 *   3. icons and text are drawn with GDI on top.
 * Tray icons remain real child windows and erase themselves from the cached
 * background (see taskbar_erase_child).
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
#include <shellapi.h>
#include <shlobj.h>

#include <wine/debug.h>
#include <wine/list.h>

#include "explorer_private.h"
#include "resource.h"

WINE_DEFAULT_DEBUG_CHANNEL(explorer);

#define TIMER_POLL        20
#define TIMER_SYNC        21
#define TIMER_BOOT        22
#define TIMER_TOP         23
#define TOP_MS            40
#define WM_FG_CHANGED     (WM_APP + 17)
#define BOOT_OK_MS        6000
#define POLL_MS           100
#define SYNC_MS           500
#define DRAG_THRESHOLD    5
#define EDGE_GRAB         4
#define ICON_REFRESH_MS   3000
#define MIN_LINGER_MS     700

/* ------------------------------------------------------------------ */
/* state                                                                */
/* ------------------------------------------------------------------ */

struct app_item
{
    struct list entry;
    HWND        hwnd;
    HICON       icon;        /* borrowed (window icon, exe icon cache) or == owned */
    HICON       owned;       /* letter tile made for this window, destroyed with it */
    WCHAR       exe[MAX_PATH];
    BOOL        exe_tried;
    DWORD       icon_tick;
    COLORREF    color;       /* dominant icon colour, valid if has_color */
    BOOL        has_color;
    WCHAR       title[128];
    BOOL        active;
    BOOL        visible;     /* window is a taskbar candidate */
    BOOL        shown;       /* got a slot in the current layout */
    RECT        rc;
};

struct pin_state
{
    HICON    icon;           /* owned */
    BOOL     big;            /* icon was loaded at the large size */
    WCHAR    path[MAX_PATH]; /* path the icon was loaded for */
    RECT     rc;
};

enum { HIT_NONE, HIT_START, HIT_PIN, HIT_APP, HIT_CLOCK, HIT_DESK, HIT_EDGE };

struct hit
{
    int              kind;
    int              index;  /* HIT_PIN */
    struct app_item *app;    /* HIT_APP */
};

static HWND tray_wnd, reveal_wnd, cal_wnd;
static struct list apps = LIST_INIT( apps );
static struct pin_state pin_states[TB_MAX_PINS];

static BOOL hidden;              /* auto-hidden right now */
static RECT desired_wa;          /* work area we asked for */
static BOOL workarea_honored = TRUE;
static BOOL menu_active;
static BOOL bg_valid;
static DWORD last_inside_tick, expand_tick;

static RECT bar_rect;            /* screen coordinates of the visible bar */
static int  cw, ch;              /* client size */
static RECT start_rc, sep_rc, tray_rc, clock_rc, desk_rc;
static BOOL sep_shown, clock_shown, desk_shown;
static int  icon_sz, btn_len, app_len;
static BOOL titled;
static int  tray_rows = 1, tray_cols = 1;
static int  last_tray_count = -1;
static BOOL icons_big;
static RECT last_tray_rc;

static HFONT font_ui, font_small, font_big;
static struct ui_canvas bg, bb;

static DWORD *logo_argb;
static int    logo_size;
static COLORREF logo_color;
static WCHAR logo_path[MAX_PATH];
static BOOL logo_custom;

static struct hit hover, pressed;
static BOOL tracking_leave;
static POINT press_pt;
static BOOL dragging;
static struct app_item *drag_app;
static int  drag_pin = -1;
static int  drag_grab;           /* cursor offset inside the dragged item (main axis) */
static int  drag_cursor;         /* cursor position on the main axis, client coords */
static BOOL resizing;

static HWND shown_by_desktop_btn[128];
static int  nb_desktop_hidden;
static BOOL desktop_shown;

static LRESULT CALLBACK reveal_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp );
static LRESULT CALLBACK calendar_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp );

static void layout_taskbar(void);
static void apply_bar_position(void);
static void redraw_all(void);

/* ------------------------------------------------------------------ */
/* small helpers                                                        */
/* ------------------------------------------------------------------ */

static BOOL is_mirrored(void)
{
    return tb_cfg.edge == TB_EDGE_RIGHT;
}

static int main_start( const RECT *rc )
{
    return tb_is_horizontal() ? rc->left : rc->top;
}

static int main_len( const RECT *rc )
{
    return tb_is_horizontal() ? rc->right - rc->left : rc->bottom - rc->top;
}

static void make_rect( RECT *rc, int pos, int len )
{
    if (tb_is_horizontal()) SetRect( rc, pos, 0, pos + len, ch );
    else SetRect( rc, 0, pos, cw, pos + len );
}

static void invalidate_rect( const RECT *rc )
{
    if (tray_wnd && IsWindowVisible( tray_wnd )) InvalidateRect( tray_wnd, rc, FALSE );
}

static void get_screen_size( int *w, int *h )
{
    *w = GetSystemMetrics( SM_CXSCREEN );
    *h = GetSystemMetrics( SM_CYSCREEN );
}

/* ------------------------------------------------------------------ */
/* clock                                                                */
/* ------------------------------------------------------------------ */

static const WCHAR *const date_formats[] =
{
    L"dd-MM-yyyy", L"dd/MM/yyyy", L"MM/dd/yyyy", L"yyyy-MM-dd", L"ddd, dd MMM yyyy"
};

static void get_clock_time( SYSTEMTIME *st )
{
    FILETIME ft;
    ULARGE_INTEGER u;
    int offset;

    if (tb_cfg.clock_zone == TB_CLOCK_SYSTEM)
    {
        GetLocalTime( st );
        return;
    }
    switch (tb_cfg.clock_zone)
    {
    case TB_CLOCK_UTC:    offset = 0; break;
    case TB_CLOCK_CUSTOM: offset = tb_cfg.clock_offset_min; break;
    default:              offset = 330; break;    /* India Standard Time, UTC+5:30 */
    }

    GetSystemTimeAsFileTime( &ft );
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    u.QuadPart = (ULONGLONG)((LONGLONG)u.QuadPart + (LONGLONG)offset * 600000000LL);
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    FileTimeToSystemTime( &ft, st );
}

static BOOL clock_is_compact(void)
{
    return !tb_is_horizontal() && tb_cfg.thickness < ui_scale( 90 );
}

static void format_clock( const SYSTEMTIME *st, WCHAR *tbuf, int tlen, WCHAR *dbuf, int dlen )
{
    BOOL compact = clock_is_compact();
    const WCHAR *tf, *df;

    if (tb_cfg.clock_24h) tf = (tb_cfg.clock_seconds && !compact) ? L"HH:mm:ss" : L"HH:mm";
    else if (compact) tf = L"h:mm";
    else tf = tb_cfg.clock_seconds ? L"h:mm:ss tt" : L"h:mm tt";
    df = compact ? L"dd/MM" : date_formats[tb_cfg.date_format];

    if (!GetTimeFormatW( LOCALE_USER_DEFAULT, 0, st, tf, tbuf, tlen )) tbuf[0] = 0;
    if (!GetDateFormatW( LOCALE_USER_DEFAULT, 0, st, df, dbuf, dlen )) dbuf[0] = 0;
}

static BOOL clock_two_lines(void)
{
    return tb_cfg.show_date && (tb_is_horizontal() ? tb_cfg.thickness >= ui_scale( 34 ) : TRUE);
}

/* ------------------------------------------------------------------ */
/* geometry                                                             */
/* ------------------------------------------------------------------ */

static void compute_bar_rect(void)
{
    int sw, sh, full, cross, thick, len, off;

    get_screen_size( &sw, &sh );
    full = tb_is_horizontal() ? sw : sh;
    cross = tb_is_horizontal() ? sh : sw;
    thick = min( tb_cfg.thickness, cross / 2 );
    thick = max( thick, 24 );

    len = full * tb_cfg.length_pct / 100;
    len = max( len, min( full, ui_scale( 240 ) ) );
    if (len > full) len = full;

    switch (tb_cfg.placement)
    {
    case TB_ALIGN_START:  off = 0; break;
    case TB_ALIGN_CENTER: off = (full - len) / 2; break;
    default:              off = full - len; break;
    }

    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:    SetRect( &bar_rect, off, 0, off + len, thick ); break;
    case TB_EDGE_LEFT:   SetRect( &bar_rect, 0, off, thick, off + len ); break;
    case TB_EDGE_RIGHT:  SetRect( &bar_rect, sw - thick, off, sw, off + len ); break;
    default:             SetRect( &bar_rect, off, sh - thick, off + len, sh ); break;
    }
}

/* Auto reveal bar: while an application is maximized or full screen the taskbar behaves as if
 * "auto-hide" and "reveal bar" were on (setting tb_cfg.reveal_auto). */
static BOOL fs_active;

static BOOL eff_autohide(void) { return tb_cfg.autohide || fs_active; }
static BOOL eff_reveal(void)   { return tb_cfg.reveal_enabled || fs_active; }

/* area of the screen that is NOT covered by the (non auto-hidden) bar */
static void update_work_area(void)
{
    static RECT last = { -1, -1, -1, -1 };
    RECT wa;
    int sw, sh;

    get_screen_size( &sw, &sh );
    SetRect( &wa, 0, 0, sw, sh );

    if (!eff_autohide())
    {
        switch (tb_cfg.edge)
        {
        case TB_EDGE_TOP:   wa.top = bar_rect.bottom; break;
        case TB_EDGE_LEFT:  wa.left = bar_rect.right; break;
        case TB_EDGE_RIGHT: wa.right = bar_rect.left; break;
        default:            wa.bottom = bar_rect.top; break;
        }
    }

    desired_wa = wa;
    if (EqualRect( &wa, &last )) return;
    last = wa;
    if (!SystemParametersInfoW( SPI_SETWORKAREA, 0, &wa, SPIF_SENDCHANGE ))
        TRACE( "SPI_SETWORKAREA not accepted by this driver\n" );

    /* some drivers accept the call but keep the old work area: read it back, and if it did not take
     * effect enforce_work_area() keeps maximized windows off the taskbar itself */
    {
        RECT got;

        workarea_honored = SystemParametersInfoW( SPI_GETWORKAREA, 0, &got, 0 ) && EqualRect( &got, &wa );
    }
}


static void get_reveal_rect( RECT *r )
{
    int sw, sh, full, len, off, t;

    get_screen_size( &sw, &sh );
    full = tb_is_horizontal() ? sw : sh;

    if (eff_reveal())
    {
        len = full * tb_cfg.reveal_length_pct / 100;
        len = max( len, ui_scale( 16 ) );
        if (len > full) len = full;
        t = tb_cfg.reveal_thickness;
        switch (tb_cfg.reveal_align)
        {
        case TB_ALIGN_START:  off = 0; break;
        case TB_ALIGN_CENTER: off = (full - len) / 2; break;
        default:              off = full - len; break;
        }
    }
    else    /* invisible 1px trigger line along the whole edge */
    {
        len = full;
        off = 0;
        t = 1;
    }

    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:   SetRect( r, off, 0, off + len, t ); break;
    case TB_EDGE_LEFT:  SetRect( r, 0, off, t, off + len ); break;
    case TB_EDGE_RIGHT: SetRect( r, sw - t, off, sw, off + len ); break;
    default:            SetRect( r, off, sh - t, off + len, sh ); break;
    }
}

/* ------------------------------------------------------------------ */
/* pins / icons                                                         */
/* ------------------------------------------------------------------ */

static void reload_pins(void)
{
    BOOL big = icon_sz > ui_scale( 20 );
    int i;

    for (i = 0; i < TB_MAX_PINS; i++)
    {
        struct pin_state *st = &pin_states[i];

        if (i < tb_cfg.pin_count)
        {
            if (st->icon && st->big == big && !lstrcmpiW( st->path, tb_cfg.pins[i] )) continue;
            if (st->icon) DestroyIcon( st->icon );
            st->icon = ui_file_icon( tb_cfg.pins[i], big );
            st->big = big;
            lstrcpynW( st->path, tb_cfg.pins[i], MAX_PATH );
        }
        else if (st->icon)
        {
            DestroyIcon( st->icon );
            memset( st, 0, sizeof(*st) );
        }
    }
}

/* An application's own icon, if Wine lets us draw it: icon handles that belong to another process
 * are refused by GetIconInfo/DrawIconEx, so every candidate is tested before it is used. */
static HICON window_icon( HWND hwnd, BOOL big )
{
    static const int order_big[]   = { ICON_BIG, ICON_SMALL2, ICON_SMALL };
    static const int order_small[] = { ICON_SMALL2, ICON_SMALL, ICON_BIG };
    const int *order = big ? order_big : order_small;
    DWORD_PTR res;
    HICON icon = NULL;
    int i;

    for (i = 0; i < 3 && !icon; i++)
    {
        res = 0;
        if (SendMessageTimeoutW( hwnd, WM_GETICON, order[i], 0, SMTO_ABORTIFHUNG, 100, &res ) && res &&
            ui_icon_usable( (HICON)res ))
            icon = (HICON)res;
    }
    if (!icon)
    {
        icon = (HICON)GetClassLongPtrW( hwnd, big ? GCLP_HICON : GCLP_HICONSM );
        if (!ui_icon_usable( icon )) icon = NULL;
    }
    if (!icon)
    {
        icon = (HICON)GetClassLongPtrW( hwnd, big ? GCLP_HICONSM : GCLP_HICON );
        if (!ui_icon_usable( icon )) icon = NULL;
    }
    return icon;
}

/* icon of a program file: a Start-menu/desktop shortcut that starts it wins (its icon is usually the
 * nicer one), then the file's own icon, then a coloured letter tile. Cached per file. */
struct exe_icon { WCHAR exe[MAX_PATH]; HICON icon; BOOL big; };
static struct exe_icon exe_icons[64];
static int exe_icon_count, exe_icon_next;

static HICON exe_icon( const WCHAR *exe, BOOL big )
{
    WCHAR lnk[MAX_PATH];
    HICON icon;
    int i, slot;

    for (i = 0; i < exe_icon_count; i++)
        if (exe_icons[i].big == big && !lstrcmpiW( exe_icons[i].exe, exe )) return exe_icons[i].icon;

    if (ui_icon_override_get( exe, lnk, ARRAY_SIZE(lnk) )) icon = ui_file_icon( exe, big );   /* user picked an icon */
    else if (ui_shortcut_for_exe( exe, lnk, ARRAY_SIZE(lnk) )) icon = ui_file_icon( lnk, big );
    else icon = ui_file_icon( exe, big );

    if (exe_icon_count < (int)ARRAY_SIZE(exe_icons)) slot = exe_icon_count++;
    else
    {
        slot = exe_icon_next++ % ARRAY_SIZE(exe_icons);      /* replace the oldest entry */
        if (exe_icons[slot].icon) DestroyIcon( exe_icons[slot].icon );
    }
    lstrcpynW( exe_icons[slot].exe, exe, MAX_PATH );
    exe_icons[slot].icon = icon;
    exe_icons[slot].big = big;
    return icon;
}

static void refresh_app_icon( struct app_item *app )
{
    BOOL big = icon_sz > ui_scale( 20 );
    HICON icon = window_icon( app->hwnd, big );

    if (!icon)
    {
        if (!app->exe_tried)
        {
            app->exe_tried = TRUE;
            if (!ui_window_exe_path( app->hwnd, app->exe, ARRAY_SIZE(app->exe) )) app->exe[0] = 0;
        }
        if (app->exe[0]) icon = exe_icon( app->exe, big );
    }
    if (!icon)         /* program file unknown: first letter of the window title on a coloured tile */
    {
        if (!app->owned) app->owned = ui_letter_icon( app->title[0] ? app->title : L"?", 48 );
        icon = app->owned;
    }
    if (icon != app->icon)
    {
        app->icon = icon;
        app->has_color = FALSE;
    }
    app->icon_tick = GetTickCount();
}

static COLORREF app_indicator_color( struct app_item *app )
{
    switch (tb_cfg.indicator_mode)
    {
    case TB_IND_RANDOM:
        return ui_hash_color( (UINT_PTR)app->hwnd );
    case TB_IND_ICON:
        if (!app->has_color && app->icon)
        {
            app->color = ui_icon_color( app->icon );
            app->has_color = TRUE;
        }
        return app->has_color ? app->color : tb_cfg.indicator_color;
    default:
        return tb_cfg.indicator_color;
    }
}

static void ensure_logo( COLORREF fg )
{
    int size = max( 12, icon_sz * 85 / 100 );
    BOOL same_path;

    if (size > UI_ARGB_SIZE_MAX) size = UI_ARGB_SIZE_MAX;
    same_path = !lstrcmpW( logo_path, tb_cfg.start_image );
    if (logo_argb && logo_size == size && same_path && (logo_custom || logo_color == fg)) return;

    free( logo_argb );
    logo_argb = malloc( (size_t)size * size * sizeof(DWORD) );
    logo_size = size;
    logo_color = fg;
    lstrcpynW( logo_path, tb_cfg.start_image, MAX_PATH );
    logo_custom = FALSE;
    if (!logo_argb) return;

    if (tb_cfg.start_image[0]) logo_custom = ui_load_image_argb( tb_cfg.start_image, size, logo_argb );
    if (!logo_custom) ui_default_logo_argb( size, fg, logo_argb );
}

/* ------------------------------------------------------------------ */
/* layout                                                               */
/* ------------------------------------------------------------------ */

static void ensure_buffers(void)
{
    if (cw > 0 && ch > 0) ui_canvas_resize( &bb, cw, ch );
}

static int text_width( HFONT font, const WCHAR *str )
{
    SIZE size = { 0, 0 };
    HGDIOBJ old;

    if (!bb.dc || !str[0]) return 0;
    old = SelectObject( bb.dc, font );
    GetTextExtentPoint32W( bb.dc, str, lstrlenW( str ), &size );
    SelectObject( bb.dc, old );
    return size.cx;
}

static void layout_taskbar(void)
{
    BOOL horiz = tb_is_horizontal();
    int total = horiz ? cw : ch;
    int cross = horiz ? ch : cw;
    int icx = GetSystemMetrics( SM_CXSMICON ) + 4, icy = GetSystemMetrics( SM_CYSMICON ) + 4;
    int n_tray, tray_len = 0, clock_len = 0, desk_len = 0, tail_start, sep_len;
    int start_len, pins_len, avail, begin, pos, fit, count = 0, shown_count, i;
    struct app_item *app;

    if (!tray_wnd || cw <= 0 || ch <= 0) return;
    ensure_buffers();

    icon_sz = cross * 55 / 100;
    icon_sz = max( ui_scale( 16 ), min( ui_scale( 48 ), icon_sz ));
    btn_len = icon_sz + ui_scale( horiz ? 22 : 16 );
    titled = tb_cfg.show_titles && (horiz || cross >= ui_scale( 120 ));

    if ((icon_sz > ui_scale( 20 )) != icons_big)
    {
        icons_big = icon_sz > ui_scale( 20 );
        reload_pins();
        LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry ) app->icon_tick = 0;
    }
    sep_len = tb_cfg.separator ? ui_scale( 10 ) : 0;

    /* ---- tail: tray, clock, show-desktop (anchored to the far end) ---- */
    n_tray = tb_cfg.show_tray ? (int)systray_get_count() : 0;
    if (n_tray)
    {
        if (horiz)
        {
            tray_rows = max( 1, cross / icy );
            tray_cols = (n_tray + tray_rows - 1) / tray_rows;
            tray_len = tray_cols * icx + ui_scale( 6 );
        }
        else
        {
            tray_cols = max( 1, cross / icx );
            tray_rows = (n_tray + tray_cols - 1) / tray_cols;
            tray_len = tray_rows * icy + ui_scale( 6 );
        }
    }
    else tray_rows = tray_cols = 1;

    desk_shown = tb_cfg.show_desktop_btn;
    if (desk_shown) desk_len = ui_scale( 10 );

    clock_shown = tb_cfg.show_clock;
    if (clock_shown)
    {
        if (horiz)
        {
            SYSTEMTIME sample = { 2026, 12, 1, 28, 22, 38, 38, 0 };
            WCHAR t[64], d[64];

            format_clock( &sample, t, ARRAY_SIZE(t), d, ARRAY_SIZE(d) );
            clock_len = text_width( font_ui, t );
            if (clock_two_lines()) clock_len = max( clock_len, text_width( font_ui, d ) );
            clock_len += ui_scale( 22 );
        }
        else clock_len = clock_two_lines() ? ui_scale( 46 ) : ui_scale( 28 );
    }

    tail_start = total - desk_len - clock_len - tray_len;
    if (tail_start < 0) tail_start = 0;

    make_rect( &desk_rc, total - desk_len, desk_len );
    make_rect( &clock_rc, total - desk_len - clock_len, clock_len );
    make_rect( &tray_rc, tail_start, tray_len );

    /* ---- front group: start, pins, separator, running apps ---- */
    start_len = btn_len;
    pins_len = tb_cfg.pin_count * btn_len;
    sep_shown = tb_cfg.pin_count > 0 && sep_len > 0;
    if (!sep_shown) sep_len = 0;

    LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry )
        if (app->visible) count++;

    avail = tail_start - ui_scale( 4 ) - (start_len + pins_len + sep_len);
    if (avail < 0) avail = 0;

    app_len = titled ? ui_scale( 168 ) : btn_len;
    fit = count;
    if (count && count * app_len > avail)
    {
        app_len = avail / count;
        if (app_len < btn_len)
        {
            app_len = btn_len;
            fit = avail / btn_len;
        }
    }
    shown_count = min( count, fit );

    {
        int group = start_len + pins_len + sep_len + shown_count * app_len;

        switch (tb_cfg.item_align)
        {
        case TB_ALIGN_CENTER: begin = (total - group) / 2; break;
        case TB_ALIGN_END:    begin = tail_start - group; break;
        default:              begin = 0; break;
        }
        if (begin + group > tail_start) begin = tail_start - group;
        if (begin < 0) begin = 0;
    }

    pos = begin;
    make_rect( &start_rc, pos, start_len );
    pos += start_len;

    for (i = 0; i < tb_cfg.pin_count; i++)
    {
        make_rect( &pin_states[i].rc, pos, btn_len );
        pos += btn_len;
    }
    if (sep_shown)
    {
        make_rect( &sep_rc, pos, sep_len );
        pos += sep_len;
    }

    count = 0;
    LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry )
    {
        app->shown = FALSE;
        if (!app->visible || count >= fit) continue;
        make_rect( &app->rc, pos, app_len );
        app->shown = TRUE;
        pos += app_len;
        count++;
    }

    /* tray icons are child windows: move them only if their area changed */
    if (n_tray != last_tray_count || !EqualRect( &tray_rc, &last_tray_rc ))
    {
        last_tray_count = n_tray;
        last_tray_rc = tray_rc;
        systray_relayout_icons();
    }
}

/* position of tray icon number `index` in tray-window client coordinates */
BOOL taskbar_icon_pos( int index, POINT *pos, BOOL *visible )
{
    int icx = GetSystemMetrics( SM_CXSMICON ) + 4, icy = GetSystemMetrics( SM_CYSMICON ) + 4;
    int cross = tb_is_horizontal() ? ch : cw;

    *visible = tb_cfg.show_tray;
    if (tb_is_horizontal())
    {
        int col = index / tray_rows, row = index % tray_rows;

        pos->x = tray_rc.right - ui_scale( 6 ) / 2 - icx * (col + 1);
        pos->y = (cross - tray_rows * icy) / 2 + row * icy;
    }
    else
    {
        int row = index / tray_cols, col = index % tray_cols;

        if (is_mirrored()) col = tray_cols - 1 - col;
        pos->x = (cross - tray_cols * icx) / 2 + col * icx;
        pos->y = tray_rc.top + row * icy;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* background (wallpaper snapshot, transparency, liquid glass)          */
/* ------------------------------------------------------------------ */

/* thin strip along the inner (facing the desktop) or outer (screen) edge */
static void edge_strip( RECT *r, BOOL inner, int thick )
{
    SetRect( r, 0, 0, cw, ch );
    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:   if (inner) r->top = ch - thick; else r->bottom = thick; break;
    case TB_EDGE_LEFT:  if (inner) r->left = cw - thick; else r->right = thick; break;
    case TB_EDGE_RIGHT: if (inner) r->right = thick; else r->left = cw - thick; break;
    default:            if (inner) r->bottom = thick; else r->top = ch - thick; break;
    }
}

static void rebuild_bg(void)
{
    RECT all;
    COLORREF base = tb_base_color(), fg = tb_text_color();
    int transp = tb_cfg.transparency, alpha;
    BOOL see_through;

    if (cw <= 0 || ch <= 0) return;
    if (!ui_canvas_resize( &bg, cw, ch )) return;

    SetRect( &all, 0, 0, cw, ch );
    if (tb_cfg.glass && transp < 35) transp = 35;
    alpha = 255 * (100 - transp) / 100;
    see_through = alpha < 255;

    if (see_through)
    {
        /* snapshot of the wallpaper area that lies under the bar */
        FillRect( bg.dc, &all, GetSysColorBrush( COLOR_DESKTOP ) );
        SetViewportOrgEx( bg.dc, -bar_rect.left, -bar_rect.top, NULL );
        PaintDesktop( bg.dc );
        SetViewportOrgEx( bg.dc, 0, 0, NULL );
        GdiFlush();

        if (tb_cfg.glass) ui_box_blur( &bg, tb_cfg.glass_blur );
        ui_fill( &bg, &all, base, alpha );
    }
    else ui_fill( &bg, &all, base, 255 );

    if (tb_cfg.glass)
    {
        RECT strip;
        int band = max( 4, (tb_is_horizontal() ? ch : cw) * 45 / 100 );
        BOOL vertical_grad = tb_is_horizontal();
        BOOL inner_first = (tb_cfg.edge == TB_EDGE_BOTTOM || tb_cfg.edge == TB_EDGE_RIGHT);

        edge_strip( &strip, TRUE, band );
        /* soft light falling from the inner edge */
        if (inner_first) ui_fill_gradient( &bg, &strip, RGB(255,255,255), 70, 0, vertical_grad );
        else             ui_fill_gradient( &bg, &strip, RGB(255,255,255), 0, 70, vertical_grad );

        edge_strip( &strip, TRUE, 1 );              /* specular line */
        ui_fill( &bg, &strip, RGB(255,255,255), 120 );
        edge_strip( &strip, FALSE, 1 );             /* dark rim on the screen edge */
        ui_fill( &bg, &strip, RGB(0,0,0), 60 );
    }
    else
    {
        RECT strip;

        edge_strip( &strip, TRUE, 1 );
        if (tb_cfg.style == TB_STYLE_CLASSIC)
            ui_fill( &bg, &strip, RGB(255,255,255), 230 );
        else
            ui_fill( &bg, &strip, fg, 26 );
    }
    GdiFlush();
    bg_valid = TRUE;
}

/* a tray icon window repaints its own area from the cached background */
void taskbar_erase_child( HWND child, HDC hdc )
{
    RECT rc;
    POINT org = { 0, 0 };

    if (!tray_wnd) return;
    if (!bg_valid) rebuild_bg();
    if (!bg.dc) return;

    GetClientRect( child, &rc );
    MapWindowPoints( child, tray_wnd, &org, 1 );
    BitBlt( hdc, 0, 0, rc.right, rc.bottom, bg.dc, org.x, org.y, SRCCOPY );
}

/* ------------------------------------------------------------------ */
/* painting                                                             */
/* ------------------------------------------------------------------ */

static BOOL hit_is( const struct hit *h, int kind, int index, const struct app_item *app )
{
    if (h->kind != kind) return FALSE;
    if (kind == HIT_PIN) return h->index == index;
    if (kind == HIT_APP) return h->app == app;
    return TRUE;
}

static BOOL same_hit( const struct hit *a, const struct hit *b )
{
    return a->kind == b->kind && a->index == b->index && a->app == b->app;
}

static int state_alpha( int kind, int index, const struct app_item *app, BOOL active )
{
    if (dragging && ((kind == HIT_APP && app == drag_app) || (kind == HIT_PIN && index == drag_pin))) return 70;
    if (pressed.kind != HIT_NONE && hit_is( &pressed, kind, index, app ) && hit_is( &hover, kind, index, app ))
        return 70;
    if (active) return 52;
    if (!dragging && hit_is( &hover, kind, index, app )) return 34;
    return 0;
}

/* where an item is drawn: its slot, or under the cursor while being dragged */
static void get_draw_rect( const RECT *slot, BOOL is_dragged, RECT *out )
{
    int total = tb_is_horizontal() ? cw : ch;
    int len = main_len( slot ), start;

    *out = *slot;
    if (!is_dragged) return;

    start = drag_cursor - drag_grab;
    start = max( 0, min( total - len, start ));
    if (tb_is_horizontal()) { out->left = start; out->right = start + len; }
    else { out->top = start; out->bottom = start + len; }
}

static void draw_indicator( const RECT *rc, BOOL active, COLORREF color )
{
    int t = tb_cfg.indicator_thickness;
    int frac = active ? tb_cfg.indicator_length_pct : max( 10, tb_cfg.indicator_length_pct / 2 );
    RECT r;

    if (tb_is_horizontal())
    {
        int w = rc->right - rc->left, len = max( 2, w * frac / 100 );

        r.left = rc->left + (w - len) / 2;
        r.right = r.left + len;
        if (tb_cfg.edge == TB_EDGE_BOTTOM) { r.bottom = rc->bottom; r.top = r.bottom - t; }
        else { r.top = rc->top; r.bottom = r.top + t; }
    }
    else
    {
        int h = rc->bottom - rc->top, len = max( 2, h * frac / 100 );

        r.top = rc->top + (h - len) / 2;
        r.bottom = r.top + len;
        if (tb_cfg.edge == TB_EDGE_LEFT) { r.left = rc->left; r.right = r.left + t; }
        else { r.right = rc->right; r.left = r.right - t; }
    }
    ui_fill( &bb, &r, color, active ? 255 : 170 );
}

static void draw_content( HDC dc, const RECT *rc, HICON icon, const WCHAR *title, BOOL with_title )
{
    BOOL mirror = is_mirrored();
    int w = rc->right - rc->left, h = rc->bottom - rc->top;
    int pad = ui_scale( 10 );
    int ix, iy = rc->top + (h - icon_sz) / 2;

    if (!with_title) ix = rc->left + (w - icon_sz) / 2;
    else ix = mirror ? rc->right - pad - icon_sz : rc->left + pad;

    if (icon) DrawIconEx( dc, ix, iy, icon, icon_sz, icon_sz, 0, NULL, DI_NORMAL );

    if (with_title)
    {
        RECT tr = *rc;

        if (mirror)
        {
            tr.left = rc->left + ui_scale( 6 );
            tr.right = ix - ui_scale( 8 );
        }
        else
        {
            tr.left = ix + icon_sz + ui_scale( 8 );
            tr.right = rc->right - ui_scale( 6 );
        }
        DrawTextW( dc, title, -1, &tr, (mirror ? DT_RIGHT : DT_LEFT) | DT_VCENTER | DT_SINGLELINE |
                   DT_END_ELLIPSIS | DT_NOPREFIX );
    }
}

static void paint_bar( HDC hdc, const RECT *clip )
{
    static const int sep_width[] = { 0, 1, 2, 4 };
    COLORREF fg = tb_text_color();
    struct app_item *app;
    HGDIOBJ old_font;
    RECT r;
    int i, a;

    ensure_buffers();
    if (!bb.dc) return;
    if (!bg_valid) rebuild_bg();

    if (bg.dc) BitBlt( bb.dc, 0, 0, cw, ch, bg.dc, 0, 0, SRCCOPY );
    else
    {
        HBRUSH brush = CreateSolidBrush( tb_base_color() );
        SetRect( &r, 0, 0, cw, ch );
        FillRect( bb.dc, &r, brush );
        DeleteObject( brush );
    }
    GdiFlush();

    /* ---- pass A: translucent overlays, logo, indicators (direct pixels) ---- */
    a = state_alpha( HIT_START, 0, NULL, start_panel_visible() );
    if (a) ui_fill( &bb, &start_rc, fg, a );
    ensure_logo( fg );
    if (logo_argb)
        ui_blend_argb( &bb, start_rc.left + (start_rc.right - start_rc.left - logo_size) / 2,
                       start_rc.top + (start_rc.bottom - start_rc.top - logo_size) / 2,
                       logo_argb, logo_size, logo_size );

    for (i = 0; i < tb_cfg.pin_count; i++)
    {
        if (dragging && i == drag_pin) continue;
        a = state_alpha( HIT_PIN, i, NULL, FALSE );
        if (a) ui_fill( &bb, &pin_states[i].rc, fg, a );
    }

    if (sep_shown && tb_cfg.separator > 0)
    {
        int w = sep_width[tb_cfg.separator];
        int cross = tb_is_horizontal() ? ch : cw, len = cross * 60 / 100;

        if (tb_is_horizontal())
            SetRect( &r, (sep_rc.left + sep_rc.right - w) / 2, (ch - len) / 2,
                     (sep_rc.left + sep_rc.right - w) / 2 + w, (ch - len) / 2 + len );
        else
            SetRect( &r, (cw - len) / 2, (sep_rc.top + sep_rc.bottom - w) / 2,
                     (cw - len) / 2 + len, (sep_rc.top + sep_rc.bottom - w) / 2 + w );
        ui_fill( &bb, &r, fg, 110 );
    }

    LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry )
    {
        if (!app->shown || app == drag_app) continue;
        a = state_alpha( HIT_APP, 0, app, app->active );
        if (a) ui_fill( &bb, &app->rc, fg, a );
        draw_indicator( &app->rc, app->active, app_indicator_color( app ));
    }

    if (dragging && drag_pin >= 0)
    {
        get_draw_rect( &pin_states[drag_pin].rc, TRUE, &r );
        ui_fill( &bb, &r, fg, 70 );
    }
    if (dragging && drag_app && drag_app->shown)
    {
        get_draw_rect( &drag_app->rc, TRUE, &r );
        ui_fill( &bb, &r, fg, 70 );
        draw_indicator( &r, drag_app->active, app_indicator_color( drag_app ));
    }

    if (clock_shown)
    {
        a = state_alpha( HIT_CLOCK, 0, NULL, cal_wnd && IsWindowVisible( cal_wnd ));
        if (a) ui_fill( &bb, &clock_rc, fg, a );
    }
    if (desk_shown)
    {
        a = state_alpha( HIT_DESK, 0, NULL, FALSE );
        if (a) ui_fill( &bb, &desk_rc, fg, a );
        r = desk_rc;
        if (tb_is_horizontal()) r.right = r.left + 1; else r.bottom = r.top + 1;
        ui_fill( &bb, &r, fg, 90 );
    }
    GdiFlush();

    /* ---- pass B: icons and text (GDI) ---- */
    SetBkMode( bb.dc, TRANSPARENT );
    SetTextColor( bb.dc, fg );
    old_font = SelectObject( bb.dc, font_ui );

    for (i = 0; i < tb_cfg.pin_count; i++)
    {
        get_draw_rect( &pin_states[i].rc, dragging && i == drag_pin, &r );
        draw_content( bb.dc, &r, pin_states[i].icon, NULL, FALSE );
    }

    LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry )
    {
        BOOL with_title;

        if (!app->shown) continue;
        get_draw_rect( &app->rc, dragging && app == drag_app, &r );
        with_title = titled && main_len( &r ) >= icon_sz + ui_scale( 52 );
        draw_content( bb.dc, &r, app->icon, app->title, with_title );
    }

    if (clock_shown)
    {
        SYSTEMTIME st;
        WCHAR t[64], d[64];

        get_clock_time( &st );
        format_clock( &st, t, ARRAY_SIZE(t), d, ARRAY_SIZE(d) );
        if (clock_two_lines())
        {
            RECT r1 = clock_rc, r2 = clock_rc;
            int mid = (clock_rc.top + clock_rc.bottom) / 2;

            r1.bottom = mid + 1;
            r2.top = mid;
            DrawTextW( bb.dc, t, -1, &r1, DT_CENTER | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX );
            SelectObject( bb.dc, font_small );
            DrawTextW( bb.dc, d, -1, &r2, DT_CENTER | DT_TOP | DT_SINGLELINE | DT_NOPREFIX );
        }
        else DrawTextW( bb.dc, t, -1, &clock_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
    }
    SelectObject( bb.dc, old_font );

    BitBlt( hdc, clip->left, clip->top, clip->right - clip->left, clip->bottom - clip->top,
            bb.dc, clip->left, clip->top, SRCCOPY );
}

static void redraw_all(void)
{
    if (!tray_wnd) return;
    InvalidateRect( tray_wnd, NULL, FALSE );
    RedrawWindow( tray_wnd, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE | RDW_UPDATENOW );
}

/* ------------------------------------------------------------------ */
/* auto-hide / reveal bar                                               */
/* ------------------------------------------------------------------ */

static void show_reveal(void)
{
    RECT r;

    if (!eff_reveal() || !reveal_wnd) return;
    get_reveal_rect( &r );
    SetWindowPos( reveal_wnd, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top,
                  SWP_NOACTIVATE | SWP_SHOWWINDOW );
    InvalidateRect( reveal_wnd, NULL, TRUE );
}

static void hide_reveal(void)
{
    if (reveal_wnd) ShowWindow( reveal_wnd, SW_HIDE );
}

static void hide_reveal_if_not_wanted(void)
{
    if (!hidden && reveal_wnd) hide_reveal();
}

static void collapse_taskbar(void)
{
    if (hidden || !tray_wnd) return;
    hidden = TRUE;
    ShowWindow( tray_wnd, SW_HIDE );
    show_reveal();
    update_work_area();
}

static void expand_taskbar(void)
{
    if (!hidden || !tray_wnd) return;
    hidden = FALSE;
    hide_reveal();
    SetWindowPos( tray_wnd, tb_cfg.always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST,
                  bar_rect.left, bar_rect.top, cw, ch, SWP_NOACTIVATE | SWP_SHOWWINDOW );
    expand_tick = last_inside_tick = GetTickCount();
    taskbar_sync();
    redraw_all();
    update_work_area();
}

static void update_autohide_timer(void)
{
    if (!tray_wnd) return;
    if (tb_cfg.autohide || tb_cfg.reveal_auto) SetTimer( tray_wnd, TIMER_POLL, POLL_MS, NULL );
    else KillTimer( tray_wnd, TIMER_POLL );
}

/* Auto-hide + reveal bar: a window's own maximize button should give a real full screen,
 * i.e. cover the area the taskbar would otherwise reserve. */
static BOOL CALLBACK fullscreen_enum( HWND hwnd, LPARAM lp )
{
    RECT wr, mr;
    MONITORINFO mi;
    DWORD pid;
    HMONITOR mon;

    if (!IsWindowVisible( hwnd ) || IsIconic( hwnd ) || !IsZoomed( hwnd ))
    {
        if (GetPropW( hwnd, L"WinShellFS" )) RemovePropW( hwnd, L"WinShellFS" );   /* restored: may be adjusted again later */
        return TRUE;
    }
    if (GetPropW( hwnd, L"WinShellFS" )) return TRUE;           /* done once per maximize: never fight the program over its size */
    if (GetWindow( hwnd, GW_OWNER ) || (GetWindowLongW( hwnd, GWL_EXSTYLE ) & WS_EX_TOOLWINDOW)) return TRUE;
    if (!(GetWindowLongW( hwnd, GWL_STYLE ) & WS_CAPTION)) return TRUE;
    GetWindowThreadProcessId( hwnd, &pid );
    if (pid == GetCurrentProcessId()) return TRUE;

    mon = MonitorFromWindow( hwnd, MONITOR_DEFAULTTONEAREST );
    memset( &mi, 0, sizeof(mi) );
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW( mon, &mi )) return TRUE;
    mr = mi.rcMonitor;
    GetWindowRect( hwnd, &wr );
    SetPropW( hwnd, L"WinShellFS", (HANDLE)1 );
    /* a window that already covers the whole screen (also with its frame outside it) is left alone */
    if (wr.left <= mr.left && wr.top <= mr.top && wr.right >= mr.right && wr.bottom >= mr.bottom) return TRUE;

    SetWindowPos( hwnd, HWND_TOP, mr.left, mr.top, mr.right - mr.left, mr.bottom - mr.top,
                  SWP_NOACTIVATE | SWP_FRAMECHANGED );
    return TRUE;
}

static void fullscreen_maximized_windows(void)
{
    if (eff_autohide() && eff_reveal()) EnumWindows( fullscreen_enum, 0 );
}

/* is the foreground program maximized or covering the whole monitor? */
static BOOL foreground_is_fullscreen( BOOL *unknown )
{
    HWND fg = GetForegroundWindow();
    RECT wr;
    MONITORINFO mi;
    DWORD pid = 0;
    WCHAR cls[32];

    *unknown = FALSE;
    if (!fg) return FALSE;
    GetWindowThreadProcessId( fg, &pid );
    if (pid == GetCurrentProcessId()) { *unknown = TRUE; return FALSE; }    /* taskbar / Start panel */
    if (!IsWindowVisible( fg ) || IsIconic( fg )) return FALSE;
    if (GetClassNameW( fg, cls, ARRAY_SIZE(cls) ) && (!lstrcmpW( cls, L"Progman" ) || !lstrcmpW( cls, L"WorkerW" ) ||
                                                      !lstrcmpW( cls, L"Shell_TrayWnd" ))) return FALSE;
    if (GetWindowLongW( fg, GWL_EXSTYLE ) & WS_EX_TOOLWINDOW) return FALSE;
    if (IsZoomed( fg )) return TRUE;
    memset( &mi, 0, sizeof(mi) );
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW( MonitorFromWindow( fg, MONITOR_DEFAULTTONEAREST ), &mi ) || !GetWindowRect( fg, &wr )) return FALSE;
    return wr.left <= mi.rcMonitor.left && wr.top <= mi.rcMonitor.top &&
           wr.right >= mi.rcMonitor.right && wr.bottom >= mi.rcMonitor.bottom;
}

static void update_fullscreen_state(void)
{
    BOOL unknown, now_fs;

    if (!tb_cfg.reveal_auto)
    {
        if (fs_active) { fs_active = FALSE; if (hidden && !tb_cfg.autohide) expand_taskbar(); }
        return;
    }
    now_fs = foreground_is_fullscreen( &unknown );
    if (unknown || now_fs == fs_active) return;
    fs_active = now_fs;
    if (fs_active)
    {
        if (!hidden && !menu_active && !start_panel_visible()) collapse_taskbar();     /* bar away, reveal bar shown */
        else update_work_area();
    }
    else if (!tb_cfg.autohide)
    {
        if (hidden) expand_taskbar(); else update_work_area();
        hide_reveal_if_not_wanted();
    }
}

static void poll_autohide(void)
{
    POINT pt;
    DWORD now = GetTickCount();

    update_fullscreen_state();
    if (!eff_autohide()) return;
    fullscreen_maximized_windows();
    GetCursorPos( &pt );

    if (hidden)
    {
        RECT trigger;

        get_reveal_rect( &trigger );
        if (PtInRect( &trigger, pt )) expand_taskbar();
        return;
    }

    if (PtInRect( &bar_rect, pt ) || menu_active || start_panel_visible() || dragging || resizing ||
        (cal_wnd && IsWindowVisible( cal_wnd )))
    {
        last_inside_tick = now;
        return;
    }
    if (now - expand_tick < MIN_LINGER_MS) return;
    if (now - last_inside_tick >= (DWORD)tb_cfg.autohide_delay * 1000) collapse_taskbar();
}

static LRESULT CALLBACK reveal_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_ERASEBKGND:
    {
        RECT rc;
        HBRUSH brush = CreateSolidBrush( tb_cfg.reveal_color );

        GetClientRect( hwnd, &rc );
        FillRect( (HDC)wp, &rc, brush );
        DeleteObject( brush );
        return 1;
    }
    case WM_MOUSEMOVE:
        if (hidden) expand_taskbar();
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

/* ------------------------------------------------------------------ */
/* hit testing and actions                                              */
/* ------------------------------------------------------------------ */

static BOOL in_edge_zone( int x, int y )
{
    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:   return y >= ch - EDGE_GRAB;
    case TB_EDGE_LEFT:  return x >= cw - EDGE_GRAB;
    case TB_EDGE_RIGHT: return x < EDGE_GRAB;
    default:            return y < EDGE_GRAB;
    }
}

static void hit_test( int x, int y, struct hit *h )
{
    POINT pt = { x, y };
    struct app_item *app;
    int i;

    memset( h, 0, sizeof(*h) );
    if (in_edge_zone( x, y )) { h->kind = HIT_EDGE; return; }
    if (PtInRect( &start_rc, pt )) { h->kind = HIT_START; return; }
    for (i = 0; i < tb_cfg.pin_count; i++)
        if (PtInRect( &pin_states[i].rc, pt )) { h->kind = HIT_PIN; h->index = i; return; }
    LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry )
        if (app->shown && PtInRect( &app->rc, pt )) { h->kind = HIT_APP; h->app = app; return; }
    if (clock_shown && PtInRect( &clock_rc, pt )) { h->kind = HIT_CLOCK; return; }
    if (desk_shown && PtInRect( &desk_rc, pt )) { h->kind = HIT_DESK; return; }
}

static void forget_app( struct app_item *app )
{
    if (hover.app == app) memset( &hover, 0, sizeof(hover) );
    if (pressed.app == app) memset( &pressed, 0, sizeof(pressed) );
    if (drag_app == app) { drag_app = NULL; dragging = FALSE; }
}

static void click_app( HWND hwnd )
{
    if (IsIconic( hwnd ))
    {
        SendNotifyMessageW( hwnd, WM_SYSCOMMAND, SC_RESTORE, 0 );
        SetForegroundWindow( hwnd );
        return;
    }

    if (IsWindowEnabled( hwnd ))
    {
        if (hwnd == GetForegroundWindow())
        {
            SendNotifyMessageW( hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0 );
            return;
        }
    }
    else  /* look for an enabled window owned by this one */
    {
        HWND owned = GetWindow( GetDesktopWindow(), GW_CHILD );

        while (owned && owned != hwnd)
        {
            if (IsWindowVisible( owned ) && IsWindowEnabled( owned ) && GetWindow( owned, GW_OWNER ) == hwnd)
                break;
            owned = GetWindow( owned, GW_HWNDNEXT );
        }
        hwnd = owned;
    }
    if (hwnd) SetForegroundWindow( hwnd );
}

static void launch_pin( int index )
{
    WCHAR path[MAX_PATH];

    if (index < 0 || index >= tb_cfg.pin_count) return;
    ui_expand_path( tb_cfg.pins[index], path, ARRAY_SIZE(path) );
    ShellExecuteW( NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL );
}

static void toggle_show_desktop(void)
{
    struct app_item *app;
    int i;

    if (desktop_shown)
    {
        BOOL any = FALSE;

        for (i = 0; i < nb_desktop_hidden; i++)
            if (IsWindow( shown_by_desktop_btn[i] ) && IsIconic( shown_by_desktop_btn[i] )) any = TRUE;
        if (any)
            for (i = nb_desktop_hidden - 1; i >= 0; i--)
                if (IsWindow( shown_by_desktop_btn[i] ) && IsIconic( shown_by_desktop_btn[i] ))
                    ShowWindowAsync( shown_by_desktop_btn[i], SW_RESTORE );
        desktop_shown = FALSE;
        nb_desktop_hidden = 0;
        return;
    }

    nb_desktop_hidden = 0;
    LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry )
    {
        if (!app->visible || IsIconic( app->hwnd )) continue;
        if (nb_desktop_hidden >= (int)ARRAY_SIZE(shown_by_desktop_btn)) break;
        shown_by_desktop_btn[nb_desktop_hidden++] = app->hwnd;
        ShowWindowAsync( app->hwnd, SW_MINIMIZE );
    }
    desktop_shown = nb_desktop_hidden > 0;
}

/* ------------------------------------------------------------------ */
/* calendar flyout                                                      */
/* ------------------------------------------------------------------ */

#define CAL_ID_MONTHCAL   100
#define CAL_ID_SETTINGS   101
#define CAL_TIMER         1

static HWND cal_monthcal;

static void position_flyout( HWND flyout )
{
    RECT fr, work;
    int w, h, x, y, sw, sh;

    GetWindowRect( flyout, &fr );
    w = fr.right - fr.left;
    h = fr.bottom - fr.top;
    get_screen_size( &sw, &sh );

    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:   y = bar_rect.bottom + 4; x = clock_rc.right + bar_rect.left - w; break;
    case TB_EDGE_LEFT:  x = bar_rect.right + 4;  y = clock_rc.bottom + bar_rect.top - h; break;
    case TB_EDGE_RIGHT: x = bar_rect.left - w - 4; y = clock_rc.bottom + bar_rect.top - h; break;
    default:            y = bar_rect.top - h - 4; x = clock_rc.right + bar_rect.left - w; break;
    }
    SetRect( &work, 0, 0, sw, sh );
    x = max( 0, min( x, work.right - w ));
    y = max( 0, min( y, work.bottom - h ));
    SetWindowPos( flyout, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE );
}

static LRESULT CALLBACK calendar_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_CREATE:
    {
        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_DATE_CLASSES | ICC_STANDARD_CLASSES };
        COLORREF bgc = ui_blend( tb_base_color(), tb_text_color(), 6 ), fgc = tb_text_color();
        int m = ui_scale( 14 );
        RECT req;
        SYSTEMTIME st;
        int w, h;

        InitCommonControlsEx( &icc );
        cal_monthcal = CreateWindowExW( 0, MONTHCAL_CLASSW, L"", WS_CHILD | WS_VISIBLE | MCS_NOTODAY,
                                        m, ui_scale( 104 ), 100, 100, hwnd, (HMENU)CAL_ID_MONTHCAL,
                                        GetModuleHandleW( NULL ), NULL );
        SetRect( &req, 0, 0, ui_scale( 240 ), ui_scale( 180 ) );
        if (cal_monthcal)
        {
            SendMessageW( cal_monthcal, MCM_SETCOLOR, MCSC_BACKGROUND, bgc );
            SendMessageW( cal_monthcal, MCM_SETCOLOR, MCSC_MONTHBK, bgc );
            SendMessageW( cal_monthcal, MCM_SETCOLOR, MCSC_TEXT, fgc );
            SendMessageW( cal_monthcal, MCM_SETCOLOR, MCSC_TITLEBK, tb_cfg.accent );
            SendMessageW( cal_monthcal, MCM_SETCOLOR, MCSC_TITLETEXT, RGB(255,255,255) );
            SendMessageW( cal_monthcal, MCM_SETCOLOR, MCSC_TRAILINGTEXT, ui_blend( fgc, bgc, 55 ) );
            SendMessageW( cal_monthcal, MCM_GETMINREQRECT, 0, (LPARAM)&req );
            get_clock_time( &st );
            SendMessageW( cal_monthcal, MCM_SETCURSEL, 0, (LPARAM)&st );
        }
        w = max( req.right - req.left, ui_scale( 240 ) );
        h = req.bottom - req.top;
        SetWindowPos( cal_monthcal, NULL, m, ui_scale( 104 ), w, h, SWP_NOZORDER | SWP_NOACTIVATE );
        CreateWindowExW( 0, L"BUTTON", L"Date and time settings...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                         m, ui_scale( 104 ) + h + m, w, ui_scale( 28 ), hwnd, (HMENU)CAL_ID_SETTINGS,
                         GetModuleHandleW( NULL ), NULL );
        SetWindowPos( hwnd, NULL, 0, 0, w + 2 * m + 2, ui_scale( 104 ) + h + m + ui_scale( 28 ) + m + 2,
                      SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE );
        SetTimer( hwnd, CAL_TIMER, 1000, NULL );
        return 0;
    }
    case WM_ERASEBKGND:
    {
        RECT rc;
        HBRUSH brush = CreateSolidBrush( ui_blend( tb_base_color(), tb_text_color(), 6 ) );

        GetClientRect( hwnd, &rc );
        FillRect( (HDC)wp, &rc, brush );
        DeleteObject( brush );
        return 1;
    }
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint( hwnd, &ps );
        SYSTEMTIME st;
        WCHAR t[64], d[96];
        RECT rc;
        HGDIOBJ old;
        int m = ui_scale( 14 );

        get_clock_time( &st );
        GetTimeFormatW( LOCALE_USER_DEFAULT, 0, &st, tb_cfg.clock_24h ? L"HH:mm:ss" : L"h:mm:ss tt", t, ARRAY_SIZE(t) );
        GetDateFormatW( LOCALE_USER_DEFAULT, 0, &st, L"dddd, d MMMM yyyy", d, ARRAY_SIZE(d) );
        GetClientRect( hwnd, &rc );

        SetBkMode( hdc, TRANSPARENT );
        SetTextColor( hdc, tb_text_color() );
        old = SelectObject( hdc, font_big );
        SetRect( &rc, m, ui_scale( 8 ), rc.right - m, ui_scale( 64 ) );
        DrawTextW( hdc, t, -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
        SelectObject( hdc, font_ui );
        SetRect( &rc, m, ui_scale( 64 ), rc.right, ui_scale( 98 ) );
        SetTextColor( hdc, ui_blend( tb_text_color(), tb_base_color(), 25 ) );
        DrawTextW( hdc, d, -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
        SelectObject( hdc, old );
        EndPaint( hwnd, &ps );
        return 0;
    }
    case WM_TIMER:
    {
        RECT top;

        GetClientRect( hwnd, &top );
        top.bottom = ui_scale( 100 );
        InvalidateRect( hwnd, &top, TRUE );
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD( wp ) == CAL_ID_SETTINGS)
        {
            ShowWindow( hwnd, SW_HIDE );
            show_settings_window( NULL, SETTINGS_PAGE_CLOCK );
        }
        return 0;
    case WM_ACTIVATE:
        if (LOWORD( wp ) == WA_INACTIVE) ShowWindow( hwnd, SW_HIDE );
        return 0;
    case WM_CLOSE:
        ShowWindow( hwnd, SW_HIDE );
        return 0;
    case WM_DESTROY:
        KillTimer( hwnd, CAL_TIMER );
        cal_monthcal = NULL;
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

static void toggle_calendar(void)
{
    if (cal_wnd && IsWindowVisible( cal_wnd ))
    {
        ShowWindow( cal_wnd, SW_HIDE );
        invalidate_rect( &clock_rc );
        return;
    }
    if (cal_wnd) DestroyWindow( cal_wnd );    /* rebuilt so colours/format follow the settings */

    cal_wnd = CreateWindowExW( WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"WineTaskbarCalendar", NULL,
                               WS_POPUP | WS_BORDER | WS_CLIPCHILDREN, 0, 0, 300, 400, NULL, NULL,
                               GetModuleHandleW( NULL ), NULL );
    if (!cal_wnd) return;
    position_flyout( cal_wnd );
    ShowWindow( cal_wnd, SW_SHOW );
    SetForegroundWindow( cal_wnd );
    invalidate_rect( &clock_rc );
}

/* ------------------------------------------------------------------ */
/* menus                                                                */
/* ------------------------------------------------------------------ */

static int track_menu( HMENU menu, POINT cursor )
{
    UINT flags = TPM_RIGHTBUTTON | TPM_RETURNCMD;
    int x = cursor.x, y = cursor.y, cmd;

    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:   y = bar_rect.bottom; flags |= TPM_TOPALIGN | TPM_LEFTALIGN; break;
    case TB_EDGE_LEFT:  x = bar_rect.right;  flags |= TPM_TOPALIGN | TPM_LEFTALIGN; break;
    case TB_EDGE_RIGHT: x = bar_rect.left;   flags |= TPM_TOPALIGN | TPM_RIGHTALIGN; break;
    default:            y = bar_rect.top;    flags |= TPM_BOTTOMALIGN | TPM_LEFTALIGN; break;
    }
    menu_active = TRUE;
    cmd = ui_track_menu( menu, flags, x, y, tray_wnd );
    menu_active = FALSE;
    last_inside_tick = GetTickCount();
    return cmd;
}

static void run_simple( const WCHAR *file )
{
    ShellExecuteW( NULL, L"open", file, NULL, NULL, SW_SHOWNORMAL );
}

static void handle_bar_command( int cmd )
{
    switch (cmd)
    {
    case ID_TB_SETTINGS:  show_settings_window( tray_wnd, SETTINGS_PAGE_TASKBAR ); return;
    case ID_TB_CLOCKSET:  show_settings_window( tray_wnd, SETTINGS_PAGE_CLOCK ); return;
    case ID_TB_TASKMGR:   run_simple( L"taskmgr.exe" ); return;
    case ID_START_EXPLORER:
    {
        WCHAR self[MAX_PATH];

        if (GetModuleFileNameW( NULL, self, ARRAY_SIZE(self) )) run_simple( self );
        return;
    }
    case ID_START_CONTROL: run_simple( L"control.exe" ); return;
    case ID_TB_SHOWDESK:  toggle_show_desktop(); return;
    case ID_TB_TITLES:    tb_cfg.show_titles = !tb_cfg.show_titles; break;
    case ID_TB_AUTOHIDE:  tb_cfg.autohide = !tb_cfg.autohide; break;
    case ID_TB_ALWAYSTOP: tb_cfg.always_on_top = !tb_cfg.always_on_top; break;
    case ID_TB_POS_BOTTOM: case ID_TB_POS_TOP: case ID_TB_POS_LEFT: case ID_TB_POS_RIGHT:
        tb_cfg.edge = cmd - ID_TB_POS_BOTTOM;
        break;
    default:
        return;
    }
    tb_settings_apply();
    settings_window_sync();
}

static void show_bar_menu( POINT cursor )
{
    HMENU menu = CreatePopupMenu(), pos = CreatePopupMenu();
    WCHAR label[64];

    AppendMenuW( pos, MF_STRING | (tb_cfg.edge == TB_EDGE_BOTTOM ? MF_CHECKED : 0), ID_TB_POS_BOTTOM, L"Bottom" );
    AppendMenuW( pos, MF_STRING | (tb_cfg.edge == TB_EDGE_TOP ? MF_CHECKED : 0), ID_TB_POS_TOP, L"Top" );
    AppendMenuW( pos, MF_STRING | (tb_cfg.edge == TB_EDGE_LEFT ? MF_CHECKED : 0), ID_TB_POS_LEFT, L"Left" );
    AppendMenuW( pos, MF_STRING | (tb_cfg.edge == TB_EDGE_RIGHT ? MF_CHECKED : 0), ID_TB_POS_RIGHT, L"Right" );

    AppendMenuW( menu, MF_STRING | (tb_cfg.show_titles ? MF_CHECKED : 0), ID_TB_TITLES, L"Show window titles" );
    AppendMenuW( menu, MF_STRING | (tb_cfg.autohide ? MF_CHECKED : 0), ID_TB_AUTOHIDE, L"Auto-hide the taskbar" );
    AppendMenuW( menu, MF_STRING | (tb_cfg.always_on_top ? MF_CHECKED : 0), ID_TB_ALWAYSTOP, L"Always on top" );
    AppendMenuW( menu, MF_POPUP, (UINT_PTR)pos, L"Taskbar position" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_TB_SHOWDESK, desktop_shown ? L"Restore windows" : L"Show the desktop" );
    AppendMenuW( menu, MF_STRING, ID_TB_TASKMGR, L"Task Manager" );
    AppendMenuW( menu, MF_STRING, ID_TB_CLOCKSET, L"Adjust date/time" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    if (!LoadStringW( NULL, IDS_TASKBAR_SETTINGS_MENU, label, ARRAY_SIZE(label) ))
        lstrcpyW( label, L"Taskbar settings..." );
    AppendMenuW( menu, MF_STRING, ID_TB_SETTINGS, label );

    handle_bar_command( track_menu( menu, cursor ));
    DestroyMenu( menu );
}

static void show_start_menu_context( POINT cursor )
{
    HMENU menu = CreatePopupMenu();
    WCHAR label[64];

    AppendMenuW( menu, MF_STRING, ID_START_EXPLORER, L"File Explorer" );
    AppendMenuW( menu, MF_STRING, ID_START_CONTROL, L"Control Panel" );
    AppendMenuW( menu, MF_STRING, ID_TB_TASKMGR, L"Task Manager" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    if (!LoadStringW( NULL, IDS_TASKBAR_SETTINGS_MENU, label, ARRAY_SIZE(label) ))
        lstrcpyW( label, L"Taskbar settings..." );
    AppendMenuW( menu, MF_STRING, ID_TB_SETTINGS, label );
    handle_bar_command( track_menu( menu, cursor ));
    DestroyMenu( menu );
}

/* an icon override changed: forget every cached taskbar icon so it is loaded again */
static void drop_cached_icons(void)
{
    int i;

    for (i = 0; i < exe_icon_count; i++)
        if (exe_icons[i].icon) DestroyIcon( exe_icons[i].icon );
    exe_icon_count = exe_icon_next = 0;
    memset( exe_icons, 0, sizeof(exe_icons) );
    for (i = 0; i < TB_MAX_PINS; i++) pin_states[i].path[0] = 0;   /* reload_pins() sees a change */
}

static void relayout_after_pin_change(void)
{
    reload_pins();
    layout_taskbar();
    redraw_all();
}

static void show_app_menu( struct app_item *app, POINT cursor )
{
    HWND hwnd = app->hwnd;
    HMENU menu = CreatePopupMenu();
    BOOL iconic = IsIconic( hwnd ), zoomed = IsZoomed( hwnd );
    int cmd;

    AppendMenuW( menu, MF_STRING | ((iconic || zoomed) ? 0 : MF_GRAYED), ID_APP_RESTORE, L"Restore" );
    AppendMenuW( menu, MF_STRING | (iconic ? MF_GRAYED : 0), ID_APP_MINIMIZE, L"Minimize" );
    AppendMenuW( menu, MF_STRING | (zoomed ? MF_GRAYED : 0), ID_APP_MAXIMIZE, L"Maximize" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_APP_PIN, L"Pin to taskbar" );
    AppendMenuW( menu, MF_STRING, ID_SHARED_ICON, L"Change icon..." );
    AppendMenuW( menu, MF_STRING, ID_SHARED_ICON_RESET, L"Use the original icon" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_APP_CLOSE, L"Close window" );

    cmd = track_menu( menu, cursor );
    DestroyMenu( menu );

    if (!IsWindow( hwnd )) return;
    switch (cmd)
    {
    case ID_APP_RESTORE:  SendNotifyMessageW( hwnd, WM_SYSCOMMAND, SC_RESTORE, 0 ); break;
    case ID_APP_MINIMIZE: SendNotifyMessageW( hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0 ); break;
    case ID_APP_MAXIMIZE: SendNotifyMessageW( hwnd, WM_SYSCOMMAND, SC_MAXIMIZE, 0 ); break;
    case ID_APP_CLOSE:    SendNotifyMessageW( hwnd, WM_SYSCOMMAND, SC_CLOSE, 0 ); break;
    case ID_SHARED_ICON:
    case ID_SHARED_ICON_RESET:
    {
        WCHAR path[MAX_PATH];

        if (!ui_window_exe_path( hwnd, path, ARRAY_SIZE(path) )) break;
        if (cmd == ID_SHARED_ICON) { if (!ui_choose_icon( tray_wnd, path )) break; }
        else ui_icon_override_set( path, NULL );
        drop_cached_icons();
        relayout_after_pin_change();
        break;
    }
    case ID_APP_PIN:
    {
        WCHAR path[MAX_PATH];

        if (ui_window_exe_path( hwnd, path, ARRAY_SIZE(path) ) && tb_pin_add( path ))
            relayout_after_pin_change();
        break;
    }
    }
}

static void show_pin_menu( int index, POINT cursor )
{
    HMENU menu = CreatePopupMenu();
    int cmd;

    AppendMenuW( menu, MF_STRING, ID_PIN_OPEN, L"Open" );
    AppendMenuW( menu, MF_STRING, ID_PIN_UNPIN, L"Unpin from taskbar" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_SHARED_ICON, L"Change icon..." );
    AppendMenuW( menu, MF_STRING, ID_SHARED_ICON_RESET, L"Use the original icon" );
    AppendMenuW( menu, MF_STRING, ID_SHARED_ADD_APP, L"Add a custom app to the taskbar..." );
    cmd = track_menu( menu, cursor );
    DestroyMenu( menu );

    if (cmd == ID_SHARED_ICON || cmd == ID_SHARED_ICON_RESET)
    {
        WCHAR path[MAX_PATH];

        lstrcpynW( path, tb_cfg.pins[index], MAX_PATH );
        if (cmd == ID_SHARED_ICON) { if (!ui_choose_icon( tray_wnd, path )) return; }
        else ui_icon_override_set( path, NULL );
        drop_cached_icons();
        relayout_after_pin_change();
    }
    else if (cmd == ID_SHARED_ADD_APP)
    {
        WCHAR lnk[MAX_PATH];

        if (ui_fake_app_create( tray_wnd, CSIDL_PROGRAMS, lnk, ARRAY_SIZE(lnk) ) && tb_pin_add( lnk ))
            relayout_after_pin_change();
    }
    else if (cmd == ID_PIN_OPEN) launch_pin( index );
    else if (cmd == ID_PIN_UNPIN)
    {
        tb_pin_remove( index );
        relayout_after_pin_change();
    }
}

/* ------------------------------------------------------------------ */
/* mouse                                                                */
/* ------------------------------------------------------------------ */

static void toggle_start(void)
{
    if (start_panel_visible()) hide_start_panel();
    else do_startmenu( tray_wnd );
    redraw_all();
}

static void on_click( const struct hit *h )
{
    switch (h->kind)
    {
    case HIT_START: toggle_start(); break;
    case HIT_PIN:   launch_pin( h->index ); break;
    case HIT_APP:   click_app( h->app->hwnd ); break;
    case HIT_CLOCK: toggle_calendar(); break;
    case HIT_DESK:  toggle_show_desktop(); break;
    }
}

static BOOL app_is_before( const struct app_item *a, const struct app_item *b )
{
    const struct list *e = &a->entry;

    while ((e = list_next( &apps, e )))
        if (e == &b->entry) return TRUE;
    return FALSE;
}

static void move_pin( int from, int to )
{
    WCHAR tmp[MAX_PATH];
    struct pin_state st = pin_states[from];
    int i;

    lstrcpyW( tmp, tb_cfg.pins[from] );
    if (from < to)
        for (i = from; i < to; i++)
        {
            lstrcpyW( tb_cfg.pins[i], tb_cfg.pins[i + 1] );
            pin_states[i] = pin_states[i + 1];
        }
    else
        for (i = from; i > to; i--)
        {
            lstrcpyW( tb_cfg.pins[i], tb_cfg.pins[i - 1] );
            pin_states[i] = pin_states[i - 1];
        }
    lstrcpyW( tb_cfg.pins[to], tmp );
    pin_states[to] = st;
}

static void update_drag( int x, int y )
{
    int pos = tb_is_horizontal() ? x : y;
    int i;

    drag_cursor = pos;

    if (drag_pin >= 0)
    {
        for (i = 0; i < tb_cfg.pin_count; i++)
        {
            if (i == drag_pin) continue;
            if (pos >= main_start( &pin_states[i].rc ) &&
                pos < main_start( &pin_states[i].rc ) + main_len( &pin_states[i].rc ))
            {
                move_pin( drag_pin, i );
                drag_pin = i;
                layout_taskbar();
                break;
            }
        }
    }
    else if (drag_app)
    {
        struct app_item *target;

        LIST_FOR_EACH_ENTRY( target, &apps, struct app_item, entry )
        {
            if (!target->shown || target == drag_app) continue;
            if (pos < main_start( &target->rc ) || pos >= main_start( &target->rc ) + main_len( &target->rc ))
                continue;
            if (app_is_before( drag_app, target ))
            {
                list_remove( &drag_app->entry );
                list_add_after( &target->entry, &drag_app->entry );
            }
            else
            {
                list_remove( &drag_app->entry );
                list_add_before( &target->entry, &drag_app->entry );
            }
            layout_taskbar();
            break;
        }
    }
    InvalidateRect( tray_wnd, NULL, FALSE );
}

static void begin_drag( int x, int y )
{
    const RECT *rc;

    if (pressed.kind == HIT_APP && pressed.app)
    {
        drag_app = pressed.app;
        drag_pin = -1;
        rc = &drag_app->rc;
    }
    else if (pressed.kind == HIT_PIN)
    {
        drag_pin = pressed.index;
        drag_app = NULL;
        rc = &pin_states[drag_pin].rc;
    }
    else return;

    drag_grab = (tb_is_horizontal() ? press_pt.x : press_pt.y) - main_start( rc );
    dragging = TRUE;
    update_drag( x, y );
}

static void end_drag(void)
{
    BOOL was_pin = drag_pin >= 0;

    dragging = FALSE;
    drag_app = NULL;
    drag_pin = -1;
    if (was_pin) tb_pins_save();
    layout_taskbar();
    InvalidateRect( tray_wnd, NULL, FALSE );
}

static void do_resize(void)
{
    POINT pt;
    int sw, sh, thick, cross;

    GetCursorPos( &pt );
    get_screen_size( &sw, &sh );
    cross = tb_is_horizontal() ? sh : sw;

    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:   thick = pt.y; break;
    case TB_EDGE_LEFT:  thick = pt.x; break;
    case TB_EDGE_RIGHT: thick = sw - pt.x; break;
    default:            thick = sh - pt.y; break;
    }
    thick = max( 24, min( min( 128, cross / 2 ), thick ));
    if (thick == tb_cfg.thickness) return;

    tb_cfg.thickness = thick;
    apply_bar_position();
}

static void on_mouse_move( int x, int y )
{
    struct hit h;

    if (!tracking_leave)
    {
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, tray_wnd, 0 };
        if (TrackMouseEvent( &tme )) tracking_leave = TRUE;
    }

    if (resizing) { do_resize(); return; }

    if (pressed.kind == HIT_APP || pressed.kind == HIT_PIN)
    {
        if (!dragging && (abs( x - press_pt.x ) > DRAG_THRESHOLD || abs( y - press_pt.y ) > DRAG_THRESHOLD))
            begin_drag( x, y );
        if (dragging) { update_drag( x, y ); return; }
    }

    hit_test( x, y, &h );
    if (!same_hit( &h, &hover ))
    {
        hover = h;
        InvalidateRect( tray_wnd, NULL, FALSE );
    }
}

static void on_button_down( int x, int y )
{
    struct hit h;

    hit_test( x, y, &h );
    if (h.kind == HIT_EDGE)
    {
        resizing = TRUE;
        SetCapture( tray_wnd );
        return;
    }
    if (h.kind == HIT_NONE) return;

    pressed = h;
    press_pt.x = x;
    press_pt.y = y;
    SetCapture( tray_wnd );
    InvalidateRect( tray_wnd, NULL, FALSE );
}

static void on_button_up( int x, int y )
{
    struct hit h, was = pressed;
    BOOL was_dragging = dragging, was_resizing = resizing;

    if (!was_resizing && pressed.kind == HIT_NONE) return;

    memset( &pressed, 0, sizeof(pressed) );
    resizing = FALSE;
    if (was_dragging) end_drag();
    ReleaseCapture();

    if (was_resizing)
    {
        tb_settings_save();
        settings_window_sync();
        return;
    }
    if (!was_dragging)
    {
        hit_test( x, y, &h );
        if (same_hit( &h, &was )) on_click( &h );
    }
    InvalidateRect( tray_wnd, NULL, FALSE );
}

static void on_button_right( int x, int y )
{
    struct hit h;
    POINT cursor = { x, y };

    ClientToScreen( tray_wnd, &cursor );
    hit_test( x, y, &h );

    switch (h.kind)
    {
    case HIT_START: show_start_menu_context( cursor ); break;
    case HIT_PIN:   show_pin_menu( h.index, cursor ); break;
    case HIT_APP:
        if (GetKeyState( VK_SHIFT ) < 0)   /* shift = the application's own system menu */
            SendNotifyMessageW( h.app->hwnd, 0x0313 /* WM_POPUPSYSTEMMENU */, 0, MAKELPARAM( cursor.x, cursor.y ));
        else
            show_app_menu( h.app, cursor );
        break;
    default:
        show_bar_menu( cursor );
        break;
    }
}

/* ------------------------------------------------------------------ */
/* window list                                                          */
/* ------------------------------------------------------------------ */

void taskbar_window_created( HWND hwnd )
{
    struct app_item *app;
    DWORD process;

    if (!tray_wnd) return;
    if (!GetWindowThreadProcessId( hwnd, &process ) || process == GetCurrentProcessId()) return;
    LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry )
        if (app->hwnd == hwnd) return;

    if (!(app = calloc( 1, sizeof(*app) ))) return;
    app->hwnd = hwnd;
    list_add_tail( &apps, &app->entry );
}

void taskbar_window_destroyed( HWND hwnd )
{
    struct app_item *app;

    LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry )
    {
        if (app->hwnd != hwnd) continue;
        forget_app( app );
        list_remove( &app->entry );
        if (app->owned) DestroyIcon( app->owned );
        free( app );
        return;
    }
}

void taskbar_sync(void)
{
    struct app_item *app, *next;
    static WCHAR last_clock[160];
    HWND fg;
    BOOL changed = FALSE;
    DWORD now = GetTickCount();

    if (!tray_wnd) return;
    fg = GetAncestor( GetForegroundWindow(), GA_ROOTOWNER );

    LIST_FOR_EACH_ENTRY_SAFE( app, next, &apps, struct app_item, entry )
    {
        BOOL vis, act;

        if (!IsWindow( app->hwnd ))
        {
            forget_app( app );
            list_remove( &app->entry );
            if (app->owned) DestroyIcon( app->owned );
            free( app );
            changed = TRUE;
            continue;
        }

        vis = IsWindowVisible( app->hwnd ) && !GetWindow( app->hwnd, GW_OWNER );
        act = (app->hwnd == fg);
        if (vis != app->visible) { app->visible = vis; changed = TRUE; }
        if (act != app->active) { app->active = act; changed = TRUE; }
        if (!vis) continue;

        {
            WCHAR title[ARRAY_SIZE(app->title)];

            if (!GetWindowTextW( app->hwnd, title, ARRAY_SIZE(title) )) title[0] = 0;
            if (lstrcmpW( title, app->title ))
            {
                lstrcpyW( app->title, title );
                changed = TRUE;
            }
        }
        if (!app->icon || now - app->icon_tick > ICON_REFRESH_MS)
        {
            HICON old = app->icon;

            refresh_app_icon( app );
            if (old != app->icon) changed = TRUE;
        }
    }

    if (changed || (tb_cfg.show_tray ? (int)systray_get_count() : 0) != last_tray_count)
    {
        layout_taskbar();
        InvalidateRect( tray_wnd, NULL, FALSE );
    }

    if (clock_shown && !hidden)
    {
        SYSTEMTIME st;
        WCHAR t[64], d[64], both[160];

        get_clock_time( &st );
        format_clock( &st, t, ARRAY_SIZE(t), d, ARRAY_SIZE(d) );
        wsprintfW( both, L"%s|%s", t, d );
        if (lstrcmpW( both, last_clock ))
        {
            lstrcpyW( last_clock, both );
            invalidate_rect( &clock_rc );
        }
    }
}

/* ------------------------------------------------------------------ */
/* always on top / work area                                            */
/* ------------------------------------------------------------------ */

static BOOL is_our_window( HWND w )
{
    DWORD pid = 0;

    GetWindowThreadProcessId( w, &pid );
    return pid == GetCurrentProcessId();
}

/* True if some other program's visible window is stacked above `wnd`. */
static BOOL covered_by_other( HWND wnd )
{
    HWND w;

    for (w = GetWindow( wnd, GW_HWNDPREV ); w; w = GetWindow( w, GW_HWNDPREV ))
        if (IsWindowVisible( w ) && !is_our_window( w )) return TRUE;
    return FALSE;
}

/* Full-screen programs (games...) raise themselves into the topmost band after the taskbar did.
 * Every 150 ms, if anything of another program ended up above the bar (or the reveal bar), put it
 * back on top without activating or moving it. */
static BOOL foreign_foreground(void)
{
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;

    if (!fg) return FALSE;
    GetWindowThreadProcessId( fg, &pid );
    return pid != GetCurrentProcessId();
}

static void raise_topmost( HWND w )
{
    static DWORD last;
    DWORD now = GetTickCount();

    if (now - last < 120) return;               /* never restack faster than this: the X server and the programs must keep up */
    last = now;
    SetWindowPos( w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING );
}

/* The taskbar (or the reveal bar while it is hidden) is always above every application window: while another
 * program has the focus it is raised on every tick, otherwise only when something covers it. */
static void keep_on_top(void)
{
    BOOL force;

    if (!tray_wnd) return;
    force = foreign_foreground() && !tb_safe_mode;
    if (!hidden && IsWindowVisible( tray_wnd ) && (force || covered_by_other( tray_wnd ))) raise_topmost( tray_wnd );
    if (hidden && reveal_wnd && IsWindowVisible( reveal_wnd ) && (force || covered_by_other( reveal_wnd ))) raise_topmost( reveal_wnd );
    start_panel_keep_on_top();          /* applications always stay behind the Start panel as well */
}

/* react at once when another program takes the foreground (full-screen games raise themselves then) */
static HWINEVENTHOOK fg_hook, fg_hook2;

static volatile LONG fg_pending;

static void CALLBACK fg_event_proc( HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG obj, LONG child, DWORD tid, DWORD time )
{
    if (event != EVENT_SYSTEM_FOREGROUND && obj != OBJID_WINDOW) return;
    if (tray_wnd && !InterlockedExchange( &fg_pending, 1 )) PostMessageW( tray_wnd, WM_FG_CHANGED, 0, 0 );
}

/* When the driver ignores SPI_SETWORKAREA, maximized windows would run underneath the bar. Windows
 * that are maximized *and* have a title bar are trimmed to the work area; borderless full-screen
 * windows (games) are left alone on purpose. */
static void enforce_work_area(void)
{
    struct app_item *app;
    int border = GetSystemMetrics( SM_CXSIZEFRAME ) + 2;

    if (workarea_honored || eff_autohide() || hidden) return;

    LIST_FOR_EACH_ENTRY( app, &apps, struct app_item, entry )
    {
        RECT r, limit, fit;

        if (!app->visible || !IsZoomed( app->hwnd )) continue;
        if ((GetWindowLongW( app->hwnd, GWL_STYLE ) & WS_CAPTION) != WS_CAPTION) continue;
        if (!GetWindowRect( app->hwnd, &r )) continue;

        limit = desired_wa;
        InflateRect( &limit, border, border );
        if (r.left >= limit.left && r.top >= limit.top && r.right <= limit.right && r.bottom <= limit.bottom) continue;
        if (!IntersectRect( &fit, &r, &limit )) continue;
        SetWindowPos( app->hwnd, NULL, fit.left, fit.top, fit.right - fit.left, fit.bottom - fit.top,
                      SWP_NOZORDER | SWP_NOACTIVATE );
    }
}

/* ------------------------------------------------------------------ */
/* positioning                                                          */
/* ------------------------------------------------------------------ */

static void apply_bar_position(void)
{
    RECT rc;

    if (!tray_wnd) return;

    compute_bar_rect();
    cw = bar_rect.right - bar_rect.left;
    ch = bar_rect.bottom - bar_rect.top;
    bg_valid = FALSE;

    SetWindowPos( tray_wnd, tb_cfg.always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST,
                  bar_rect.left, bar_rect.top, cw, ch, SWP_NOACTIVATE | (hidden ? 0 : SWP_SHOWWINDOW) );
    if (GetClientRect( tray_wnd, &rc ))
    {
        cw = rc.right;
        ch = rc.bottom;
    }

    last_tray_count = -1;     /* force the tray icons to be re-positioned */
    layout_taskbar();
    update_work_area();
    if (hidden) show_reveal();
    redraw_all();
}

BOOL taskbar_get_start_rect( RECT *rect )
{
    if (!tray_wnd) return FALSE;
    *rect = start_rc;
    OffsetRect( rect, bar_rect.left, bar_rect.top );
    return TRUE;
}

BOOL taskbar_get_bar_rect( RECT *rect )
{
    if (!tray_wnd) return FALSE;
    *rect = bar_rect;
    return TRUE;
}

BOOL taskbar_is_hidden(void)
{
    return hidden;
}

void taskbar_set_menu_active( BOOL active )
{
    menu_active = active;
    if (!active) last_inside_tick = GetTickCount();
}

/* ------------------------------------------------------------------ */
/* window procedure hook, called from systray.c                         */
/* ------------------------------------------------------------------ */

BOOL taskbar_handle_message( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *result )
{
    *result = 0;

    switch (msg)
    {
    case WM_ERASEBKGND:
        *result = 1;
        return TRUE;

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint( hwnd, &ps );

        paint_bar( hdc, &ps.rcPaint );
        EndPaint( hwnd, &ps );
        return TRUE;
    }

    case WM_SIZE:
        cw = LOWORD( lp );
        ch = HIWORD( lp );
        bg_valid = FALSE;
        return TRUE;

    case WM_TIMER:
        if (wp == TIMER_BOOT) { KillTimer( hwnd, TIMER_BOOT ); tb_boot_ok(); return TRUE; }
        if (wp == TIMER_TOP) { keep_on_top(); enforce_work_area(); return TRUE; }
        if (wp == TIMER_SYNC) { taskbar_sync(); return TRUE; }
        if (wp == TIMER_POLL) { poll_autohide(); return TRUE; }
        return FALSE;

    case WM_MOUSEMOVE:
        on_mouse_move( (short)LOWORD( lp ), (short)HIWORD( lp ));
        return TRUE;

    case WM_MOUSELEAVE:
        tracking_leave = FALSE;
        if (!dragging && !resizing && pressed.kind == HIT_NONE && hover.kind != HIT_NONE)
        {
            memset( &hover, 0, sizeof(hover) );
            InvalidateRect( hwnd, NULL, FALSE );
        }
        return TRUE;

    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        on_button_down( (short)LOWORD( lp ), (short)HIWORD( lp ));
        return TRUE;

    case WM_LBUTTONUP:
        on_button_up( (short)LOWORD( lp ), (short)HIWORD( lp ));
        return TRUE;

    case WM_RBUTTONUP:
        on_button_right( (short)LOWORD( lp ), (short)HIWORD( lp ));
        return TRUE;

    case WM_CAPTURECHANGED:
        if (dragging) end_drag();
        memset( &pressed, 0, sizeof(pressed) );
        resizing = FALSE;
        return TRUE;

    case WM_SETCURSOR:
    {
        POINT pt;
        LPCWSTR cursor = (LPCWSTR)IDC_ARROW;

        GetCursorPos( &pt );
        ScreenToClient( hwnd, &pt );
        if (resizing || in_edge_zone( pt.x, pt.y ))
            cursor = tb_is_horizontal() ? (LPCWSTR)IDC_SIZENS : (LPCWSTR)IDC_SIZEWE;
        SetCursor( LoadCursorW( NULL, cursor ));
        *result = TRUE;
        return TRUE;
    }

    case WM_MOUSEACTIVATE:
        *result = MA_NOACTIVATE;
        return TRUE;

    case WM_MEASUREITEM:
    case WM_DRAWITEM:
        return ui_menu_handle( msg, lp, result );

    case WM_FG_CHANGED:
        InterlockedExchange( &fg_pending, 0 );
        keep_on_top();
        update_fullscreen_state();
        *result = 0;
        return TRUE;

    case WM_SETTINGCHANGE:
        if (wp == SPI_SETWORKAREA) return TRUE;
        bg_valid = FALSE;
        InvalidateRect( hwnd, NULL, FALSE );
        return TRUE;

    case WM_SYSCOLORCHANGE:
        bg_valid = FALSE;
        InvalidateRect( hwnd, NULL, FALSE );
        return TRUE;

    case WM_DISPLAYCHANGE:
        apply_bar_position();
        return TRUE;

    case WM_COMMAND:
        if (LOWORD( wp ) == ID_TASKBAR_SETTINGS_CMD)
        {
            show_settings_window( hwnd, SETTINGS_PAGE_TASKBAR );
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* setup                                                                */
/* ------------------------------------------------------------------ */

void taskbar_init( HWND hwnd )
{
    WNDCLASSEXW wc;
    HINSTANCE inst = GetModuleHandleW( NULL );

    tray_wnd = hwnd;

    memset( &wc, 0, sizeof(wc) );
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = reveal_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
    wc.lpszClassName = L"WineTaskbarRevealBar";
    RegisterClassExW( &wc );

    memset( &wc, 0, sizeof(wc) );
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = calendar_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
    wc.lpszClassName = L"WineTaskbarCalendar";
    RegisterClassExW( &wc );

    font_ui    = ui_create_font( ui_scale( 12 ), FW_NORMAL );
    font_small = ui_create_font( ui_scale( 11 ), FW_NORMAL );
    font_big   = ui_create_font( ui_scale( 34 ), FW_LIGHT );

    reveal_wnd = CreateWindowExW( WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                                  L"WineTaskbarRevealBar", NULL, WS_POPUP, 0, 0, 1, 1, NULL, NULL, inst, NULL );

    tb_boot_begin();
    apply_window_theme();
    SetTimer( hwnd, TIMER_SYNC, SYNC_MS, NULL );
    SetTimer( hwnd, TIMER_BOOT, BOOT_OK_MS, NULL );
    SetTimer( hwnd, TIMER_TOP, TOP_MS, NULL );
    if (!tb_safe_mode && !fg_hook) fg_hook = SetWinEventHook( EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL, fg_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT );
    if (!tb_safe_mode && !fg_hook2) fg_hook2 = SetWinEventHook( EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, NULL, fg_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT );
}

void taskbar_show(void)
{
    if (!tray_wnd) return;

    hidden = FALSE;
    apply_bar_position();
    reload_pins();
    layout_taskbar();
    update_autohide_timer();
    expand_tick = last_inside_tick = GetTickCount();
    taskbar_sync();
    redraw_all();
}

/* called by tb_settings_apply() after any setting changed */
void taskbar_settings_changed(void)
{
    if (!tray_wnd) return;

    bg_valid = FALSE;

    if (!tb_cfg.reveal_auto) fs_active = FALSE;
    if (hidden && !eff_autohide())
    {
        hidden = FALSE;
        hide_reveal();
    }
    apply_bar_position();
    reload_pins();
    layout_taskbar();
    redraw_all();
    update_autohide_timer();
    last_inside_tick = GetTickCount();
}
