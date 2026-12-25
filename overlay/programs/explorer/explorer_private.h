/*
 * Explorer private definitions
 *
 * Copyright 2006 Alexandre Julliard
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

#ifndef __WINE_EXPLORER_PRIVATE_H
#define __WINE_EXPLORER_PRIVATE_H

extern void manage_desktop( WCHAR *arg );
extern void initialize_systray( BOOL using_root, BOOL enable_shell, BOOL show_systray, BOOL no_tray_items );
extern void initialize_appbar(void);
extern void handle_parent_notify( HWND hwnd, WPARAM wp );
extern void do_startmenu( HWND owner );
extern LRESULT menu_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
extern void open_file_manager( const WCHAR *path );   /* startmenu.c: new file-manager window */

/* ------------------------------------------------------------------ */
/* settings.c : persistent taskbar / start panel / theme settings       */
/* ------------------------------------------------------------------ */

enum { TB_EDGE_BOTTOM, TB_EDGE_TOP, TB_EDGE_LEFT, TB_EDGE_RIGHT };
enum { TB_STYLE_DARK, TB_STYLE_LIGHT, TB_STYLE_ACCENT, TB_STYLE_CLASSIC };
enum { TB_ALIGN_START, TB_ALIGN_CENTER, TB_ALIGN_END };
enum { TB_IND_ICON, TB_IND_RANDOM, TB_IND_CUSTOM };
enum { TB_CLOCK_INDIA, TB_CLOCK_SYSTEM, TB_CLOCK_UTC, TB_CLOCK_CUSTOM };
enum { TB_WINTHEME_OFF, TB_WINTHEME_LIGHT, TB_WINTHEME_DARK, TB_WINTHEME_ACCENT };

#define TB_MAX_PINS   24
#define TB_MAX_TILES  36
#define TB_MAX_LINKS  16

/* start-panel tile shapes: square level 1..8, vertical / horizontal rectangle level 1..5 */
enum { TILE_SQUARE, TILE_VRECT, TILE_HRECT };
#define TILE_MAX_LEVEL(shape) ((shape) == TILE_SQUARE ? 8 : 5)

struct tb_tile
{
    WCHAR    path[MAX_PATH];
    int      shape;          /* TILE_* */
    int      level;          /* 1..TILE_MAX_LEVEL(shape) */
    BOOL     has_color;      /* FALSE: colour comes from the icon (or random, see sp_random_colors) */
    COLORREF color;
};

/* start panel layouts */
enum { SP_LIST_LEFT, SP_LIST_TOP, SP_TILES_TOP, SP_LIST_RIGHT };
/* app list views */
enum { SP_VIEW_LIST, SP_VIEW_2COL, SP_VIEW_GRID4, SP_VIEW_GRID5, SP_VIEW_TILES, SP_VIEW_GRID2, SP_VIEW_GRID3 };
/* right pane contents */
enum { SP_PANE_TILES, SP_PANE_LINKS, SP_PANE_TILES_LINKS, SP_PANE_LINKS_TILES };
enum { SP_POWER_LEFT, SP_POWER_RIGHT, SP_POWER_TOP, SP_POWER_BOTTOM };
enum { SP_SHAPE_CIRCLE, SP_SHAPE_ROUNDED, SP_SHAPE_SQUARE };

struct tb_settings
{
    /* geometry */
    int      edge;                 /* TB_EDGE_* */
    int      thickness;            /* 24..128: height (top/bottom) or width (left/right) */
    int      length_pct;           /* 30..100: length of the bar along its edge */
    int      placement;            /* TB_ALIGN_*: where a shortened bar sits on its edge */
    int      item_align;           /* TB_ALIGN_*: start button / pins / running apps inside the bar */

    /* behaviour */
    BOOL     always_on_top;        /* above maximized / fullscreen windows */
    BOOL     autohide;
    int      autohide_delay;       /* seconds before hiding again, 0..30 */
    BOOL     reveal_enabled;       /* draw a visible reveal bar while hidden */
    BOOL     reveal_auto;          /* hide the bar + show the reveal bar while an app is maximized / full screen */
    int      reveal_thickness;     /* 1..12 px */
    int      reveal_length_pct;    /* 5..100 */
    int      reveal_align;         /* TB_ALIGN_* */
    COLORREF reveal_color;

    /* elements */
    BOOL     show_titles;          /* icon + title instead of icon only */
    BOOL     show_clock;
    BOOL     show_date;
    BOOL     show_desktop_btn;
    BOOL     show_notif_btn;       /* notifications / quick actions button */
    BOOL     show_tray;
    int      separator;            /* 0 none, 1 thin, 2 medium, 3 bold */

    /* look */
    int      style;                /* TB_STYLE_* */
    BOOL     custom_color;
    COLORREF color;
    int      transparency;         /* 0..90 percent */
    BOOL     glass;                /* "liquid glass" */
    int      glass_blur;           /* 1..12 */
    BOOL     show_behind;          /* transparent bar / Start panel shows the windows behind it, not only the wallpaper */
    COLORREF accent;               /* accent colour (Start highlight, tiles) */
    int      indicator_mode;       /* TB_IND_* */
    COLORREF indicator_color;
    int      indicator_thickness;  /* 1..6 px */
    int      indicator_length_pct; /* 10..100 */
    int      icon_scale;           /* 50..130: taskbar icon size in percent of automatic */
    int      icon_shape;           /* 0 none, 1 circle, 2 rounded, 3 square plate behind taskbar icons */
    int      text_weight;          /* 300..900 taskbar text boldness */
    BOOL     bar_float;            /* floating bar: detached from the screen edge */
    int      bar_margin;           /* floating: space at both ends of the bar, 0..300 px */
    int      bar_gap;              /* floating: gap between the bar and the screen edge, 0..60 px */
    WCHAR    bar_bg_image[MAX_PATH];/* taskbar background picture (empty = none) */
    int      bar_bg_mode;          /* 0 fill, 1 fit, 2 stretch, 3 tile */
    int      bar_bg_alpha;         /* 0..100 */
    int      bar_bg_dy;            /* -200..200 px: vertical offset of the picture */
    int      tile_lv;              /* 1..20 overall Start tile size (10 = normal) */
    int      sp_row_h;             /* 24..72 px: app list / links row height */
    int      sp_list_w;            /* 0 = automatic, else 160..520 px: app list width */
    int      sp_rail_w;            /* 32..96 px: power column button size */
    int      tile_w_adj;           /* 50..200 % Start tile width */
    int      tile_h_adj;           /* 50..200 % Start tile height */

    /* start button */
    WCHAR    start_image[MAX_PATH];/* empty = built-in 9 box logo */

    /* clock */
    int      clock_zone;           /* TB_CLOCK_* */
    int      clock_offset_min;     /* TB_CLOCK_CUSTOM only */
    BOOL     clock_24h;
    BOOL     clock_seconds;
    int      date_format;          /* 0..4 */

    /* start panel */
    BOOL     classic_start;        /* use the old popup menu instead of the panel */

    /* file manager */

    /* start panel layout */
    int      sp_layout;            /* SP_LIST_LEFT .. SP_LIST_RIGHT */
    int      sp_list_mode;         /* SP_VIEW_* */
    int      sp_pane_mode;         /* SP_PANE_* */
    BOOL     sp_list_collapsed;
    BOOL     sp_tiles_collapsed;
    BOOL     sp_random_colors;     /* random tile background colours */
    UINT     sp_seed;              /* seed of the random tile sizes/colours in the app-tiles view */
    int      sp_power_pos;         /* SP_POWER_* */
    BOOL     sp_power_attach;      /* taskbar on the left: panel flush with the screen edge */
    BOOL     sp_show_user;         /* picture + name section */
    BOOL     sp_glass;             /* liquid glass on the Start panel background only */
    int      sp_user_size;         /* 24..128 */
    int      sp_user_shape;        /* SP_SHAPE_* */
    int      sp_user_name_size;    /* 10..28 */
    WCHAR    sp_user_name[64];     /* empty = the Windows user name */
    WCHAR    sp_user_image[MAX_PATH];
    int      sp_transparency;      /* 0..90: how see-through the Start panel background is */
    BOOL     sp_use_color;         /* use sp_color instead of the taskbar colour */
    COLORREF sp_color;
    WCHAR    sp_bg_image[MAX_PATH];/* optional background picture (empty = none) */
    int      sp_bg_alpha;          /* 5..100: strength of the picture */
    int      el_dx[16], el_dy[16], el_dw[16], el_dh[16];   /* layout editor: offset / size change per element (96 dpi px) */
    int      link_count;
    WCHAR    links[TB_MAX_LINKS][MAX_PATH];   /* "@token" entries or paths */

    /* desktop icons / wallpaper */
    int      desk_icon_size;       /* 0 = system size, else 32..128 */
    BOOL     desk_snap;            /* align dropped icons to the grid */
    int      wall_style;           /* 0 fill, 1 fit, 2 stretch, 3 tile, 4 center */
    WCHAR    wallpaper[MAX_PATH];  /* last picture chosen in Settings */

    /* window frames */
    int      window_theme;         /* TB_WINTHEME_* */

    /* lists */
    int      pin_count;
    WCHAR    pins[TB_MAX_PINS][MAX_PATH];
    int      tile_count;
    struct tb_tile tiles[TB_MAX_TILES];
};

extern struct tb_settings tb_cfg;

extern void tb_settings_defaults(void);
extern void tb_settings_load(void);
extern void tb_settings_save(void);
extern void tb_settings_reset(void);
extern void tb_settings_apply(void);        /* save + push into running taskbar / start panel */
extern void tb_pins_save(void);
extern void tb_tiles_save(void);
extern BOOL tb_pin_add( const WCHAR *path );
extern void tb_pin_remove( int index );
extern void tb_pin_move( int index, int delta );
extern BOOL tb_tile_add( const WCHAR *path );
extern BOOL tb_link_add( const WCHAR *path );
extern void tb_link_remove( int index );
extern void tb_links_save(void);
extern void tb_tile_move_to( int from, int to );
extern void tb_tiles_shuffle(void);
extern void tb_tile_remove( int index );
extern void tb_tile_move( int index, int delta );
extern COLORREF tb_base_color(void);        /* effective taskbar colour */
extern COLORREF tb_text_color(void);        /* readable text colour on tb_base_color() */
extern BOOL tb_is_horizontal(void);
extern void apply_window_theme(void);
extern BOOL tb_safe_mode;                   /* last start did not finish: safe settings in use */
extern void tb_boot_begin(void);            /* mark "starting" */
extern void tb_boot_ok(void);               /* mark "started fine" */

/* ------------------------------------------------------------------ */
/* uiutil.c : drawing helpers shared by taskbar / start panel / dialogs */
/* ------------------------------------------------------------------ */

struct ui_canvas
{
    HDC     dc;
    HBITMAP bmp;
    HGDIOBJ old;
    DWORD  *bits;                  /* top-down 32bpp BGRA */
    int     w, h;
};

#define UI_ARGB_SIZE_MAX 512

extern int      ui_dpi(void);
extern int      ui_scale( int value );

/* layout editor: taskbar elements 0..4, Start panel elements 8..12 */
enum { EL_TB_START, EL_TB_TRAY, EL_TB_CLOCK, EL_TB_NOTIF, EL_TB_DESK,
       EL_SP_USER = 8, EL_SP_SEARCH, EL_SP_LIST, EL_SP_TILES, EL_SP_LINKS, EL_COUNT = 16 };
extern void     ui_el_apply( int id, RECT *rc );                         /* apply the saved offset / size to an automatic rect */
extern void     ui_el_drag( int id, int dx_px, int dy_px, BOOL resize ); /* device-pixel change while dragging */
extern void     ui_el_reset( int id );                                   /* id < 0: every element */
extern int      ui_el_hit( const RECT *rc, int x, int y, BOOL *corner ); /* 1 if inside; corner = bottom-right handle */
extern HFONT    ui_create_font( int height_px, int weight );
extern COLORREF ui_blend( COLORREF a, COLORREF b, int pct_b );
extern int      ui_luma( COLORREF c );
extern COLORREF ui_icon_color( HICON icon );
extern COLORREF ui_hash_color( UINT_PTR seed );
extern BOOL     ui_canvas_resize( struct ui_canvas *c, int w, int h );
extern void     ui_canvas_free( struct ui_canvas *c );
extern void     ui_fill( struct ui_canvas *c, const RECT *rc, COLORREF color, int alpha );
extern void     ui_fill_gradient( struct ui_canvas *c, const RECT *rc, COLORREF color, int alpha0, int alpha1, BOOL vertical );
extern void     ui_box_blur( struct ui_canvas *c, int radius );
extern BOOL     ui_canvas_looks_blank( const struct ui_canvas *c );
extern void     ui_blend_argb( struct ui_canvas *c, int x, int y, const DWORD *src, int sw, int sh );
extern HICON    ui_file_icon( const WCHAR *path, BOOL large );
extern BOOL     ui_load_image_argb( const WCHAR *file, int size, DWORD *out );
extern void     ui_default_logo_argb( int size, COLORREF color, DWORD *out );
extern BOOL     ui_choose_color( HWND owner, COLORREF *color );
extern BOOL     ui_browse_file( HWND owner, WCHAR *path, int len, const WCHAR *filter );
extern BOOL     ui_save_file( HWND owner, WCHAR *path, int len, const WCHAR *filter, const WCHAR *defext );
extern void     ui_display_name( const WCHAR *path, WCHAR *out, int len );
extern BOOL     ui_expand_path( const WCHAR *in, WCHAR *out, int len );
extern BOOL     ui_window_exe_path( HWND hwnd, WCHAR *out, int len );

enum { GLYPH_POWER, GLYPH_GEAR, GLYPH_DOC, GLYPH_PICTURE, GLYPH_FOLDER, GLYPH_USER,
       GLYPH_SEARCH, GLYPH_MENU,
       GLYPH_NONE, GLYPH_CLOSE, GLYPH_PIN, GLYPH_REFRESH, GLYPH_MONITOR, GLYPH_BRUSH, GLYPH_APPS,
       GLYPH_CLOCK, GLYPH_TASKBAR, GLYPH_START, GLYPH_SHUFFLE, GLYPH_UP, GLYPH_DOWN, GLYPH_LEFT,
       GLYPH_RIGHT, GLYPH_CHECK, GLYPH_HOME, GLYPH_BACK, GLYPH_INFO, GLYPH_RUN };
extern void ui_draw_glyph( HDC hdc, int kind, int cx, int cy, int size, COLORREF color );

/* icons: always returns a usable icon (a coloured letter tile if the file has none) */
extern UINT     ui_hash_name( const WCHAR *name );
extern HICON    ui_letter_icon( const WCHAR *name, int size );
extern BOOL     ui_icon_usable( HICON icon );
extern BOOL     ui_shortcut_for_exe( const WCHAR *exe, WCHAR *lnk, int len );
extern void     ui_fill_round( struct ui_canvas *c, const RECT *rc, COLORREF color, int alpha, int radius );
extern void     ui_user_name( WCHAR *out, int len );

/* user icon overrides (any picture / .ico / .exe), keyed by file path or an "@name" for built-in glyphs */
extern BOOL     ui_icon_override_get( const WCHAR *key, WCHAR *src, int len );
extern void     ui_icon_override_set( const WCHAR *key, const WCHAR *src );   /* NULL or "" resets */
extern BOOL     ui_choose_icon( HWND owner, const WCHAR *key );
extern BOOL     ui_custom_shortcut_create( HWND owner, int csidl, WCHAR *lnk_out, int len );
extern const WCHAR *ui_glyph_override_key( int kind );
/* fake apps: a shortcut made from any program/picture, created in the given CSIDL folder */
extern BOOL     ui_fake_app_create( HWND owner, int csidl, WCHAR *lnk_out, int len );

/* Windows 10 style (owner-drawn, with icons) context menus */
extern int      ui_track_menu( HMENU menu, UINT flags, int x, int y, HWND owner );
extern BOOL     ui_menu_handle( UINT msg, LPARAM lp, LRESULT *result );   /* call for WM_MEASUREITEM / WM_DRAWITEM */

/* wallpaper */
extern BOOL     ui_set_wallpaper( const WCHAR *path, int style );
extern BOOL     ui_pick_wallpaper( HWND owner );

/* ------------------------------------------------------------------ */
/* taskbar.c <-> systray.c                                              */
/* ------------------------------------------------------------------ */

extern void taskbar_init( HWND hwnd );
extern void taskbar_show(void);
extern void taskbar_sync(void);
extern void taskbar_window_created( HWND hwnd );
extern void taskbar_window_destroyed( HWND hwnd );
extern BOOL taskbar_handle_message( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *result );
extern BOOL taskbar_icon_pos( int index, POINT *pos, BOOL *visible );
extern void taskbar_erase_child( HWND child, HDC hdc );
extern void taskbar_settings_changed(void);
extern BOOL taskbar_get_start_rect( RECT *rect );       /* screen coords */
extern BOOL taskbar_get_bar_rect( RECT *rect );         /* screen coords */
extern BOOL taskbar_is_hidden(void);
extern void taskbar_set_menu_active( BOOL active );
extern void desktop_icons_changed(void);
extern void desktop_reset_positions(void);         /* desktop.c: icon size / grid setting changed */

extern unsigned int systray_get_count(void);
extern void systray_relayout_icons(void);

/* ------------------------------------------------------------------ */
/* startpanel.c / settingswnd.c                                         */
/* ------------------------------------------------------------------ */

extern BOOL show_start_panel( HWND owner );             /* FALSE: use classic menu */
extern void hide_start_panel(void);
extern BOOL start_panel_visible(void);
extern void start_panel_keep_on_top(void);
extern void start_panel_edit_layout(void);
extern void startpanel_settings_changed(void);

#define SETTINGS_PAGE_HOME      (-1)
#define SETTINGS_PAGE_TASKBAR   0
#define SETTINGS_PAGE_PERSONAL  1       /* look, colours, wallpaper, window colours */
#define SETTINGS_PAGE_LOOK      1
#define SETTINGS_PAGE_CLOCK     2
#define SETTINGS_PAGE_START     3
#define SETTINGS_PAGE_WINDOWS   1
#define SETTINGS_PAGE_PINS      4       /* apps: taskbar shortcuts, tiles, links */
#define SETTINGS_PAGE_DESKTOP   5
#define SETTINGS_PAGE_ABOUT     6

extern void show_settings_window( HWND owner, int page );
extern void settings_window_sync(void);          /* refresh the controls after an outside change */

#endif  /* __WINE_EXPLORER_PRIVATE_H */
