/*
 * Explorer desktop support
 *
 * Copyright 2006 Alexandre Julliard
 * Copyright 2013 Hans Leidekker for CodeWeavers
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

#include <stdio.h>

#define COBJMACROS
#define OEMRESOURCE
#include <windows.h>
#include <winternl.h>
#include <rpc.h>
#include <shlobj.h>
#include <shellapi.h>
#include <ntuser.h>
#include "exdisp.h"

#include "wine/debug.h"
#include "explorer_private.h"
#include "resource.h"
#include <stdlib.h>
#include <wchar.h>
#include "resource.h"
#include <string.h>
#include <commctrl.h>

WINE_DEFAULT_DEBUG_CHANNEL(explorer);

#define BORDER_SIZE  4
#define PADDING_SIZE 4
#define TITLE_CHARS  14
#define DESKTOP_CLASS_ATOM ((LPCWSTR)MAKEINTATOM(32769))
#define DESKTOP_ALL_ACCESS 0x01ff

static const WCHAR default_driver[] = L"mac,x11,wayland";

static BOOL using_root = TRUE;
static BOOL nogui = FALSE;

struct launcher
{
    WCHAR *path;
    HICON  icon;
    WCHAR *title;
    int    x, y;               /* top-left of the icon cell, desktop coordinates */
    BOOL   placed;             /* moved by the user: x, y are saved */
    int    size;               /* icon size in pixels, 0 = the default size */
    WCHAR  image[MAX_PATH];    /* picture chosen by the user instead of the shortcut's icon */
    DWORD *argb;               /* that picture at argb_size x argb_size */
    int    argb_size;
    BOOL   sel;                /* part of the current selection */
    int    ox, oy;             /* position when a drag / rubber-band started */
};

static WCHAR *desktop_folder;
static WCHAR *desktop_folder_public;

static int icon_cx, icon_cy, icon_offset_cx, icon_offset_cy;
static int title_cx, title_cy, title_offset_cx, title_offset_cy;
static int desktop_width, launcher_size, launchers_per_row;

static struct launcher **launchers;
static unsigned int nb_launchers, nb_allocated;

static REFIID tid_ids[] =
{
    &IID_IShellWindows,
    &IID_IWebBrowser2
};

typedef enum
{
    IShellWindows_tid,
    IWebBrowser2_tid,
    LAST_tid
} tid_t;

static ITypeLib *typelib;
static ITypeInfo *typeinfos[LAST_tid];

static HRESULT load_typelib(void)
{
    HRESULT hres;
    ITypeLib *tl;

    hres = LoadRegTypeLib(&LIBID_SHDocVw, 1, 0, LOCALE_SYSTEM_DEFAULT, &tl);
    if (FAILED(hres))
    {
        ERR("LoadRegTypeLib failed: %08lx\n", hres);
        return hres;
    }

    if (InterlockedCompareExchangePointer((void**)&typelib, tl, NULL))
        ITypeLib_Release(tl);
    return hres;
}

static HRESULT get_typeinfo(tid_t tid, ITypeInfo **typeinfo)
{
    HRESULT hres;

    if (!typelib) {
        hres = load_typelib();
        if (!typelib)
            return hres;
    }

    if (!typeinfos[tid]) {
        ITypeInfo *ti;

        hres = ITypeLib_GetTypeInfoOfGuid(typelib, tid_ids[tid], &ti);
        if (FAILED(hres)) {
            ERR("GetTypeInfoOfGuid(%s) failed: %08lx\n", debugstr_guid(tid_ids[tid]), hres);
            return hres;
        }

        if (InterlockedCompareExchangePointer((void**)(typeinfos+tid), ti, NULL))
            ITypeInfo_Release(ti);
    }

    *typeinfo = typeinfos[tid];
    ITypeInfo_AddRef(*typeinfo);
    return S_OK;
}

static BOOL array_reserve(void **elements, unsigned int *capacity, unsigned int count, unsigned int size)
{
    unsigned int new_capacity, max_capacity;
    void *new_elements;

    if (count <= *capacity)
        return TRUE;

    max_capacity = ~(SIZE_T)0 / size;
    if (count > max_capacity)
        return FALSE;

    new_capacity = max(4, *capacity);
    while (new_capacity < count && new_capacity <= max_capacity / 2)
        new_capacity *= 2;
    if (new_capacity < count)
        new_capacity = max_capacity;

    if (!(new_elements = realloc(*elements, new_capacity * size)))
        return FALSE;

    *elements = new_elements;
    *capacity = new_capacity;

    return TRUE;
}

static LONG cookie_counter;

struct window
{
    LONG cookie, hwnd;
    int class;
    ITEMIDLIST *pidl;
};

struct shellwindows
{
    IShellWindows IShellWindows_iface;
    CRITICAL_SECTION cs;

    unsigned int count, max;
    struct window *windows;
};

/* This is not limited to desktop itself, every file browser window that
   explorer creates supports that. Desktop instance is special in some
   aspects, for example navigation is not possible, you can't show/hide it,
   or bring up a menu. CLSID_ShellBrowserWindow class could be used to
   create instances like that, and they should be registered with
   IShellWindows as well. */
struct shellbrowserwindow
{
    IWebBrowser2 IWebBrowser2_iface;
    IServiceProvider IServiceProvider_iface;
    IShellBrowser IShellBrowser_iface;
    IShellView *view;
};

static struct shellwindows shellwindows;
static struct shellbrowserwindow desktopshellbrowserwindow;

static inline struct shellwindows *impl_from_IShellWindows(IShellWindows *iface)
{
    return CONTAINING_RECORD(iface, struct shellwindows, IShellWindows_iface);
}

static inline struct shellbrowserwindow *impl_from_IWebBrowser2(IWebBrowser2 *iface)
{
    return CONTAINING_RECORD(iface, struct shellbrowserwindow, IWebBrowser2_iface);
}

static inline struct shellbrowserwindow *impl_from_IServiceProvider(IServiceProvider *iface)
{
    return CONTAINING_RECORD(iface, struct shellbrowserwindow, IServiceProvider_iface);
}

static inline struct shellbrowserwindow *impl_from_IShellBrowser(IShellBrowser *iface)
{
    return CONTAINING_RECORD(iface, struct shellbrowserwindow, IShellBrowser_iface);
}

static void shellwindows_init(void);
static void desktopshellbrowserwindow_init(void);

#define ICON_PREFS_KEY L"Software\\Wine\\Explorer\\DesktopIcons"
#define ID_DI_OPEN        2400
#define ID_DI_CHANGE      2401
#define ID_DI_RESET       2402
#define ID_DI_SIZE_BASE   2410     /* + index into icon_sizes[] (last = default) */
#define ID_DT_SIZE_BASE   2420
#define ID_DT_SNAP        2430
#define ID_DT_RESETPOS    2431
#define ID_DT_REFRESH     2432
#define ID_DT_NEWAPP      2436
#define ID_DT_SELECTALL   2437
#define ID_DT_SORT_NAME   2438
#define ID_DT_SORT_TYPE   2439
#define ID_DT_SORT_DATE   2440
#define ID_DT_SHOWICONS   2441
#define ID_DT_BACKUP      2442
#define ID_DT_RESTORE     2443
#define ID_DT_NEWCUSTOM   2450
#define ID_DI_DELETE      2403
#define ID_DI_PROPS       2404
#define ID_DI_LOCATION    2405
#define ID_DT_WALLPAPER   2433
#define ID_DT_PERSONALIZE 2434
#define ID_DT_TASKBAR     2435

static const int icon_sizes[] = { 32, 48, 64, 96, 128 };
static const WCHAR *const icon_size_names[] = { L"Small (32)", L"Medium (48)", L"Large (64)", L"Extra large (96)", L"Huge (128)" };

static int desk_default_size;                 /* 0 = system icon size */
static BOOL desk_snap = TRUE;
static struct launcher *selected_launcher, *drag_launcher;
static BOOL dragging_launcher;
static POINT drag_start, drag_grab;
static BOOL banding, band_add;                /* rubber-band (drag-box) selection */
static POINT band_start, band_cur;
static BOOL desk_show_icons = TRUE;
static void eb_ui_backup( HWND owner );
static void eb_ui_restore( HWND owner );
static void forget_pictures(void);
static void relayout_launchers(void);
static struct ui_canvas desk_canvas;

static int launcher_isize( const struct launcher *l )
{
    return l->size > 0 ? l->size : icon_cx;
}

static void get_launcher_rects( const struct launcher *l, RECT *icon, RECT *title )
{
    int isz = launcher_isize( l );
    int cell = max( launcher_size, isz + 2 * BORDER_SIZE );

    icon->left   = l->x + (cell - isz) / 2;
    icon->right  = icon->left + isz;
    icon->top    = l->y + BORDER_SIZE;
    icon->bottom = icon->top + isz;
    title->left   = l->x + (cell - title_cx) / 2;
    title->right  = title->left + title_cx;
    title->top    = icon->bottom + PADDING_SIZE;
    title->bottom = title->top + title_cy;
}

static void get_launcher_bounds( const struct launcher *l, RECT *bounds )
{
    RECT icon, title;

    get_launcher_rects( l, &icon, &title );
    UnionRect( bounds, &icon, &title );
    InflateRect( bounds, 4, 4 );
}

static struct launcher *launcher_from_point( int x, int y )
{
    int i;

    if (!desk_show_icons) return NULL;
    for (i = (int)nb_launchers - 1; i >= 0; i--)          /* the one drawn last is on top */
    {
        RECT icon, title;

        get_launcher_rects( launchers[i], &icon, &title );
        if ((x >= icon.left && x <= icon.right && y >= icon.top && y <= icon.bottom) ||
            (x >= title.left && x <= title.right && y >= title.top && y <= title.bottom))
            return launchers[i];
    }
    return NULL;
}

/* ---- per-icon preferences: HKCU\Software\Wine\Explorer\DesktopIcons, value = lower-case title,
 *      data = "x|y|size|placed|image" ---- */

static void launcher_pref_name( const struct launcher *l, WCHAR *out, int len )
{
    lstrcpynW( out, l->title, len );
    CharLowerBuffW( out, lstrlenW( out ) );
}

static void load_launcher_prefs( struct launcher *l )
{
    HKEY key;
    WCHAR name[128], buf[MAX_PATH + 64], *p;
    DWORD type, size = sizeof(buf) - sizeof(WCHAR);

    if (RegOpenKeyExW( HKEY_CURRENT_USER, ICON_PREFS_KEY, 0, KEY_READ, &key )) return;
    launcher_pref_name( l, name, ARRAY_SIZE(name) );
    if (!RegQueryValueExW( key, name, NULL, &type, (BYTE *)buf, &size ) && type == REG_SZ)
    {
        buf[size / sizeof(WCHAR)] = 0;
        p = buf;
        l->x = wcstol( p, &p, 10 );       if (*p == '|') p++;
        l->y = wcstol( p, &p, 10 );       if (*p == '|') p++;
        l->size = wcstol( p, &p, 10 );    if (*p == '|') p++;
        l->placed = wcstol( p, &p, 10 ) != 0;  if (*p == '|') p++;
        lstrcpynW( l->image, p, MAX_PATH );
        if (l->size != 0 && (l->size < 16 || l->size > 256)) l->size = 0;
        if (l->x < 0 || l->y < 0) l->placed = FALSE;
    }
    RegCloseKey( key );
}

static void save_launcher_prefs( const struct launcher *l )
{
    HKEY key;
    WCHAR name[128], buf[MAX_PATH + 64];

    if (RegCreateKeyExW( HKEY_CURRENT_USER, ICON_PREFS_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL )) return;
    launcher_pref_name( l, name, ARRAY_SIZE(name) );
    wsprintfW( buf, L"%d|%d|%d|%d|%s", l->x, l->y, l->size, l->placed ? 1 : 0, l->image );
    RegSetValueExW( key, name, 0, REG_SZ, (const BYTE *)buf, (lstrlenW( buf ) + 1) * sizeof(WCHAR) );
    RegCloseKey( key );
}

/* ---- automatic placement of the icons the user has not moved ---- */

static BOOL grid_cell_taken( int col, int row )
{
    unsigned int i;

    for (i = 0; i < nb_launchers; i++)
        if (launchers[i]->placed &&
            (launchers[i]->x + launcher_size / 2) / launcher_size == col &&
            (launchers[i]->y + launcher_size / 2) / launcher_size == row)
            return TRUE;
    return FALSE;
}

static void relayout_launchers(void)
{
    unsigned int i, slot = 0;

    if (!launchers_per_row) return;
    for (i = 0; i < nb_launchers; i++)
    {
        if (launchers[i]->placed) continue;
        while (grid_cell_taken( slot % launchers_per_row, slot / launchers_per_row )) slot++;
        launchers[i]->x = (slot % launchers_per_row) * launcher_size;
        launchers[i]->y = (slot / launchers_per_row) * launcher_size;
        slot++;
    }
}

/* ---- drawing ---- */

static void blend_on_dc( HDC hdc, const RECT *rc, int mode, COLORREF color, int alpha, const DWORD *argb, int asize )
{
    int w = rc->right - rc->left, h = rc->bottom - rc->top;
    RECT all;

    if (w <= 0 || h <= 0 || !ui_canvas_resize( &desk_canvas, w, h )) return;
    BitBlt( desk_canvas.dc, 0, 0, w, h, hdc, rc->left, rc->top, SRCCOPY );
    GdiFlush();
    SetRect( &all, 0, 0, w, h );
    if (mode == 0)                       /* translucent selection box with a thin border */
    {
        RECT edge;

        ui_fill( &desk_canvas, &all, color, alpha );
        edge = all; edge.bottom = 1; ui_fill( &desk_canvas, &edge, color, 170 );
        edge = all; edge.top = h - 1; ui_fill( &desk_canvas, &edge, color, 170 );
        edge = all; edge.right = 1;  ui_fill( &desk_canvas, &edge, color, 170 );
        edge = all; edge.left = w - 1; ui_fill( &desk_canvas, &edge, color, 170 );
    }
    else ui_blend_argb( &desk_canvas, 0, 0, argb, asize, asize );
    GdiFlush();
    BitBlt( hdc, rc->left, rc->top, w, h, desk_canvas.dc, 0, 0, SRCCOPY );
}

static const DWORD *launcher_picture( struct launcher *l )
{
    int isz = launcher_isize( l );

    if (!l->image[0]) return NULL;
    if (l->argb && l->argb_size == isz) return l->argb;
    free( l->argb );
    l->argb = malloc( (size_t)isz * isz * sizeof(DWORD) );
    l->argb_size = isz;
    if (!l->argb || !ui_load_image_argb( l->image, isz, l->argb ))
    {
        free( l->argb );
        l->argb = NULL;
        l->image[0] = 0;                  /* unreadable picture: fall back to the shortcut icon */
    }
    return l->argb;
}

static void draw_launchers( HDC hdc, RECT update_rect )
{
    COLORREF color = SetTextColor( hdc, RGB(255,255,255) ); /* FIXME: depends on background color */
    int mode = SetBkMode( hdc, TRANSPARENT );
    unsigned int i;
    LOGFONTW lf;
    HFONT font;

    SystemParametersInfoW( SPI_GETICONTITLELOGFONT, sizeof(lf), &lf, 0 );
    font = SelectObject( hdc, CreateFontIndirectW( &lf ) );

    for (i = 0; desk_show_icons && i < nb_launchers; i++)
    {
        struct launcher *l = launchers[i];
        RECT dummy, icon, title, bounds;
        const DWORD *pic;

        get_launcher_rects( l, &icon, &title );
        get_launcher_bounds( l, &bounds );
        if (!IntersectRect( &dummy, &bounds, &update_rect )) continue;

        if (l->sel) blend_on_dc( hdc, &bounds, 0, RGB(0,120,215), l == selected_launcher ? 95 : 80, NULL, 0 );

        if ((pic = launcher_picture( l ))) blend_on_dc( hdc, &icon, 1, 0, 0, pic, l->argb_size );
        else DrawIconEx( hdc, icon.left, icon.top, l->icon, launcher_isize( l ), launcher_isize( l ), 0, 0, DI_NORMAL );

        /* soft shadow so the white title stays readable on light wallpapers */
        SetTextColor( hdc, RGB(0,0,0) );
        OffsetRect( &title, 1, 1 );
        DrawTextW( hdc, l->title, -1, &title, DT_CENTER|DT_WORDBREAK|DT_EDITCONTROL|DT_END_ELLIPSIS );
        OffsetRect( &title, -1, -1 );
        SetTextColor( hdc, RGB(255,255,255) );
        DrawTextW( hdc, l->title, -1, &title, DT_CENTER|DT_WORDBREAK|DT_EDITCONTROL|DT_END_ELLIPSIS );
    }

    font = SelectObject( hdc, font );
    DeleteObject( font );
    SetTextColor( hdc, color );
    SetBkMode( hdc, mode );
}

static WCHAR *append_path( const WCHAR *path, const WCHAR *filename, int len_filename )
{
    int len_path = lstrlenW( path );
    WCHAR *ret;

    if (len_filename == -1) len_filename = lstrlenW( filename );
    if (!(ret = malloc( (len_path + len_filename + 2) * sizeof(WCHAR) ))) return NULL;
    memcpy( ret, path, len_path * sizeof(WCHAR) );
    ret[len_path] = '\\';
    memcpy( ret + len_path + 1, filename, len_filename * sizeof(WCHAR) );
    ret[len_path + 1 + len_filename] = 0;
    return ret;
}

IShellLinkW *load_shelllink( const WCHAR *path )
{
    HRESULT hr;
    IShellLinkW *link;
    IPersistFile *file;

    hr = CoCreateInstance( &CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW,
                           (void **)&link );
    if (FAILED( hr )) return NULL;

    hr = IShellLinkW_QueryInterface( link, &IID_IPersistFile, (void **)&file );
    if (FAILED( hr ))
    {
        IShellLinkW_Release( link );
        return NULL;
    }
    hr = IPersistFile_Load( file, path, 0 );
    IPersistFile_Release( file );
    if (FAILED( hr ))
    {
        IShellLinkW_Release( link );
        return NULL;
    }
    return link;
}

HICON extract_icon( IShellLinkW *link, BOOL large_icon )
{
    WCHAR tmp_path[MAX_PATH], icon_path[MAX_PATH], target_path[MAX_PATH];
    HICON icon = NULL;
    int index;

    tmp_path[0] = 0;
    IShellLinkW_GetIconLocation( link, tmp_path, MAX_PATH, &index );
    ExpandEnvironmentStringsW( tmp_path, icon_path, MAX_PATH );

    if (icon_path[0]) ExtractIconExW( icon_path, index, large_icon ? &icon : NULL, !large_icon ? &icon : NULL, 1 );
    if (!icon)
    {
        tmp_path[0] = 0;
        IShellLinkW_GetPath( link, tmp_path, MAX_PATH, NULL, SLGP_RAWPATH );
        ExpandEnvironmentStringsW( tmp_path, target_path, MAX_PATH );
        ExtractIconExW( target_path, index, large_icon ? &icon : NULL, !large_icon ? &icon : NULL, 1 );
    }
    return icon;
}

static WCHAR *build_title( const WCHAR *filename, int len )
{
    const WCHAR *p;
    WCHAR *ret;

    if (len == -1) len = lstrlenW( filename );
    for (p = filename + len - 1; p >= filename; p--)
    {
        if (*p == '.')
        {
            len = p - filename;
            break;
        }
    }
    if (!(ret = malloc( (len + 1) * sizeof(WCHAR) ))) return NULL;
    memcpy( ret, filename, len * sizeof(WCHAR) );
    ret[len] = 0;
    return ret;
}

static BOOL add_launcher( const WCHAR *folder, const WCHAR *filename, int len_filename )
{
    struct launcher *launcher;
    IShellLinkW *link;

    if (nb_launchers == nb_allocated)
    {
        unsigned int count = nb_allocated * 2;
        struct launcher **tmp = realloc( launchers, count * sizeof(*tmp) );
        if (!tmp) return FALSE;
        launchers = tmp;
        nb_allocated = count;
    }

    if (!(launcher = calloc( 1, sizeof(*launcher) ))) return FALSE;
    if (!(launcher->path = append_path( folder, filename, len_filename ))) goto error;
    if (!(link = load_shelllink( launcher->path ))) goto error;

    launcher->icon = extract_icon( link, TRUE );
    {
        WCHAR ovr[MAX_PATH];

        if (ui_icon_override_get( launcher->path, ovr, ARRAY_SIZE(ovr) ))     /* icon chosen by the user */
        {
            HICON custom = ui_file_icon( launcher->path, TRUE );

            if (custom) { if (launcher->icon) DestroyIcon( launcher->icon ); launcher->icon = custom; }
        }
    }
    launcher->title = build_title( filename, len_filename );
    IShellLinkW_Release( link );
    /* a program without an icon gets the first letter of its name on a coloured tile */
    if (!launcher->icon && launcher->title) launcher->icon = ui_letter_icon( launcher->title, 48 );
    if (launcher->icon && launcher->title)
    {
        load_launcher_prefs( launcher );
        launchers[nb_launchers++] = launcher;
        relayout_launchers();
        return TRUE;
    }
    free( launcher->title );
    DestroyIcon( launcher->icon );

error:
    free( launcher->path );
    free( launcher );
    return FALSE;
}

static void free_launcher( struct launcher *launcher )
{
    if (launcher == selected_launcher) selected_launcher = NULL;
    launcher->sel = FALSE;
    if (launcher == drag_launcher) drag_launcher = NULL;
    free( launcher->argb );
    DestroyIcon( launcher->icon );
    free( launcher->path );
    free( launcher->title );
    free( launcher );
}

static BOOL remove_launcher( const WCHAR *folder, const WCHAR *filename, int len_filename )
{
    UINT i;
    WCHAR *path;
    BOOL ret = FALSE;

    if (!(path = append_path( folder, filename, len_filename ))) return FALSE;
    for (i = 0; i < nb_launchers; i++)
    {
        if (!wcsicmp( launchers[i]->path, path ))
        {
            free_launcher( launchers[i] );
            if (--nb_launchers)
                memmove( &launchers[i], &launchers[i + 1], sizeof(launchers[i]) * (nb_launchers - i) );
            relayout_launchers();
            ret = TRUE;
            break;
        }
    }
    free( path );
    return ret;
}

static BOOL get_icon_text_metrics( HWND hwnd, TEXTMETRICW *tm )
{
    BOOL ret;
    HDC hdc;
    LOGFONTW lf;
    HFONT hfont;

    hdc = GetDC( hwnd );
    SystemParametersInfoW( SPI_GETICONTITLELOGFONT, sizeof(lf), &lf, 0 );
    hfont = SelectObject( hdc, CreateFontIndirectW( &lf ) );
    ret = GetTextMetricsW( hdc, tm );
    hfont = SelectObject( hdc, hfont );
    DeleteObject( hfont );
    ReleaseDC( hwnd, hdc );
    return ret;
}

static BOOL process_changes( const WCHAR *folder, char *buf )
{
    FILE_NOTIFY_INFORMATION *info = (FILE_NOTIFY_INFORMATION *)buf;
    BOOL ret = FALSE;

    for (;;)
    {
        switch (info->Action)
        {
        case FILE_ACTION_ADDED:
        case FILE_ACTION_RENAMED_NEW_NAME:
            if (add_launcher( folder, info->FileName, info->FileNameLength / sizeof(WCHAR) ))
                ret = TRUE;
            break;

        case FILE_ACTION_REMOVED:
        case FILE_ACTION_RENAMED_OLD_NAME:
            if (remove_launcher( folder, info->FileName, info->FileNameLength / sizeof(WCHAR) ))
                ret = TRUE;
            break;

        default:
            WARN( "unexpected action %lu\n", info->Action );
            break;
        }
        if (!info->NextEntryOffset) break;
        info = (FILE_NOTIFY_INFORMATION *)((char *)info + info->NextEntryOffset);
    }
    return ret;
}

static DWORD CALLBACK watch_desktop_folders( LPVOID param )
{
    HWND hwnd = param;
    HRESULT init = CoInitialize( NULL );
    HANDLE dir0, dir1, events[2];
    OVERLAPPED ovl0, ovl1;
    char *buf0 = NULL, *buf1 = NULL;
    DWORD count, size = 4096, error = ERROR_OUTOFMEMORY;
    BOOL ret, redraw;

    dir0 = CreateFileW( desktop_folder, FILE_LIST_DIRECTORY|SYNCHRONIZE, FILE_SHARE_READ|FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OVERLAPPED, NULL );
    if (dir0 == INVALID_HANDLE_VALUE) return GetLastError();
    dir1 = CreateFileW( desktop_folder_public, FILE_LIST_DIRECTORY|SYNCHRONIZE, FILE_SHARE_READ|FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OVERLAPPED, NULL );
    if (dir1 == INVALID_HANDLE_VALUE)
    {
        CloseHandle( dir0 );
        return GetLastError();
    }
    if (!(ovl0.hEvent = events[0] = CreateEventW( NULL, FALSE, FALSE, NULL ))) goto error;
    if (!(ovl1.hEvent = events[1] = CreateEventW( NULL, FALSE, FALSE, NULL ))) goto error;
    if (!(buf0 = malloc( size ))) goto error;
    if (!(buf1 = malloc( size ))) goto error;

    for (;;)
    {
        ret = ReadDirectoryChangesW( dir0, buf0, size, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME, NULL, &ovl0, NULL );
        if (!ret)
        {
            error = GetLastError();
            goto error;
        }
        ret = ReadDirectoryChangesW( dir1, buf1, size, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME, NULL, &ovl1, NULL );
        if (!ret)
        {
            error = GetLastError();
            goto error;
        }

        redraw = FALSE;
        switch ((error = WaitForMultipleObjects( 2, events, FALSE, INFINITE )))
        {
        case WAIT_OBJECT_0:
            if (!GetOverlappedResult( dir0, &ovl0, &count, FALSE ) || !count) break;
            if (process_changes( desktop_folder, buf0 )) redraw = TRUE;
            break;

        case WAIT_OBJECT_0 + 1:
            if (!GetOverlappedResult( dir1, &ovl1, &count, FALSE ) || !count) break;
            if (process_changes( desktop_folder_public, buf1 )) redraw = TRUE;
            break;

        default:
            goto error;
        }
        if (redraw) InvalidateRect( hwnd, NULL, TRUE );
    }

error:
    CloseHandle( dir0 );
    CloseHandle( dir1 );
    CloseHandle( events[0] );
    CloseHandle( events[1] );
    free( buf0 );
    free( buf1 );
    if (SUCCEEDED( init )) CoUninitialize();
    return error;
}

static void add_folder( const WCHAR *folder )
{
    static const WCHAR lnkW[] = L"\\*.lnk";
    int len = lstrlenW( folder ) + lstrlenW( lnkW );
    WIN32_FIND_DATAW data;
    HANDLE handle;
    WCHAR *glob;

    if (!(glob = malloc( (len + 1) * sizeof(WCHAR) ))) return;
    lstrcpyW( glob, folder );
    lstrcatW( glob, lnkW );

    if ((handle = FindFirstFileW( glob, &data )) != INVALID_HANDLE_VALUE)
    {
        do { add_launcher( folder, data.cFileName, -1 ); } while (FindNextFileW( handle, &data ));
        FindClose( handle );
    }
    free( glob );
}


static DWORD read_desktop_dword( const WCHAR *name, DWORD def )
{
    HKEY key;
    DWORD type, size = sizeof(def), value = def;

    if (!RegOpenKeyExW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Taskbar", 0, KEY_READ, &key ))
    {
        if (RegQueryValueExW( key, name, NULL, &type, (BYTE *)&value, &size ) || type != REG_DWORD) value = def;
        RegCloseKey( key );
    }
    return value;
}

/* icon / title / cell geometry for the current default icon size */
static void compute_launcher_metrics( HWND hwnd )
{
    TEXTMETRICW tm;
    int icon_size;

    if (!(get_icon_text_metrics( hwnd, &tm ))) return;

    icon_cx = desk_default_size > 0 ? desk_default_size : GetSystemMetrics( SM_CXICON );
    icon_cy = icon_cx;
    icon_size = max( icon_cx, icon_cy );
    title_cy = tm.tmHeight * 2;
    title_cx = max( tm.tmAveCharWidth * TITLE_CHARS, icon_size + PADDING_SIZE + title_cy );
    launcher_size = BORDER_SIZE + title_cx + BORDER_SIZE;
    icon_offset_cx = (launcher_size - icon_cx) / 2;
    icon_offset_cy = BORDER_SIZE + (icon_size - icon_cy) / 2;
    title_offset_cx = BORDER_SIZE;
    title_offset_cy = BORDER_SIZE + icon_size + PADDING_SIZE;
    desktop_width = GetSystemMetrics( SM_CXSCREEN );
    launchers_per_row = desktop_width / launcher_size;
    if (!launchers_per_row) launchers_per_row = 1;
}

static void initialize_launchers( HWND hwnd )
{
    HRESULT hr, init;

    desk_default_size = read_desktop_dword( L"DeskIconSize", 0 );
    if (desk_default_size != 0 && (desk_default_size < 16 || desk_default_size > 256)) desk_default_size = 0;
    desk_snap = read_desktop_dword( L"DeskSnap", 1 ) != 0;
    desk_show_icons = read_desktop_dword( L"DeskShowIcons", 1 ) != 0;
    compute_launcher_metrics( hwnd );
    if (!launcher_size) return;

    hr = SHGetKnownFolderPath( &FOLDERID_Desktop, KF_FLAG_CREATE, NULL, &desktop_folder );
    if (FAILED( hr ))
    {
        ERR( "Could not get user desktop folder\n" );
        return;
    }
    hr = SHGetKnownFolderPath( &FOLDERID_PublicDesktop, KF_FLAG_CREATE, NULL, &desktop_folder_public );
    if (FAILED( hr ))
    {
        ERR( "Could not get public desktop folder\n" );
        CoTaskMemFree( desktop_folder );
        return;
    }
    if ((launchers = malloc( 2 * sizeof(launchers[0]) )))
    {
        nb_allocated = 2;

        init = CoInitialize( NULL );
        add_folder( desktop_folder );
        add_folder( desktop_folder_public );
        if (SUCCEEDED( init )) CoUninitialize();

        CreateThread( NULL, 0, watch_desktop_folders, hwnd, 0, NULL );
    }
}

static void wait_named_mutex( const WCHAR *name )
{
    HANDLE mutex;

    mutex = CreateMutexW( NULL, TRUE, name );
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        TRACE( "waiting for mutex %s\n", debugstr_w( name ));
        WaitForSingleObject( mutex, INFINITE );
    }
}

/**************************************************************************
 *		wait_clipboard_mutex
 *
 * Make sure that there's only one clipboard thread per window station.
 */
static BOOL wait_clipboard_mutex(void)
{
    static const WCHAR prefix[] = L"__wine_clipboard_";
    WCHAR buffer[MAX_PATH + ARRAY_SIZE( prefix )];

    memcpy( buffer, prefix, sizeof(prefix) );
    if (!GetUserObjectInformationW( GetProcessWindowStation(), UOI_NAME,
                                    buffer + ARRAY_SIZE( prefix ) - 1,
                                    sizeof(buffer) - sizeof(prefix), NULL ))
    {
        ERR( "failed to get winstation name\n" );
        return FALSE;
    }
    wait_named_mutex( buffer );
    return TRUE;
}


/**************************************************************************
 *		clipboard_wndproc
 *
 * Window procedure for the clipboard manager.
 */
static LRESULT CALLBACK clipboard_wndproc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_NCCREATE:
    case WM_CLIPBOARDUPDATE:
    case WM_RENDERFORMAT:
    case WM_TIMER:
    case WM_DESTROYCLIPBOARD:
    case WM_USER:
        return NtUserMessageCall( hwnd, msg, wp, lp, 0, NtUserClipboardWindowProc, FALSE );
    }

    return DefWindowProcW( hwnd, msg, wp, lp );
}


/**************************************************************************
 *		clipboard_thread
 *
 * Thread running inside the desktop process to manage the clipboard
 */
static DWORD WINAPI clipboard_thread( void *arg )
{
    static const WCHAR clipboard_classname[] = L"__wine_clipboard_manager";
    WNDCLASSW class;
    ATOM atom;
    MSG msg;

    if (!wait_clipboard_mutex()) return 0;

    memset( &class, 0, sizeof(class) );
    class.lpfnWndProc   = clipboard_wndproc;
    class.lpszClassName = clipboard_classname;

    if (!(atom = RegisterClassW( &class )) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        ERR( "could not register clipboard window class err %lu\n", GetLastError() );
        return 0;
    }
    if (!CreateWindowW( clipboard_classname, NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, 0, 0, NULL ))
    {
        TRACE( "failed to create clipboard window err %lu\n", GetLastError() );
        UnregisterClassW( MAKEINTRESOURCEW(atom), NULL );
        return 0;
    }

    while (GetMessageW( &msg, 0, 0, 0 )) DispatchMessageW( &msg );
    return 0;
}

static HANDLE fullscreen_process;

static LRESULT WINAPI display_settings_restorer_wndproc( HWND hwnd, UINT message, WPARAM wp, LPARAM lp )
{
    TRACE( "got msg %04x wp %Ix lp %Ix\n", message, wp, lp );

    switch(message)
    {
    case WM_USER + 0:
        TRACE( "fullscreen process id %Iu.\n", lp );

        if (fullscreen_process)
        {
            CloseHandle( fullscreen_process );
            fullscreen_process = NULL;
        }

        if (lp)
            fullscreen_process = OpenProcess( SYNCHRONIZE, FALSE, lp );

        return 0;
    }

    return DefWindowProcW( hwnd, message, wp, lp );
}

static DWORD WINAPI display_settings_restorer_thread( void *param )
{
    static const WCHAR *display_settings_restorer_classname = L"__wine_display_settings_restorer";
    DWORD wait_result;
    WNDCLASSW class;
    MSG msg;

    SetThreadDescription( GetCurrentThread(), L"wine_explorer_display_settings_restorer" );

    wait_named_mutex( L"__wine_display_settings_restorer_mutex" );

    memset( &class, 0, sizeof(class) );
    class.lpfnWndProc   = display_settings_restorer_wndproc;
    class.lpszClassName = display_settings_restorer_classname;

    if (!RegisterClassW( &class ) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        ERR( "could not register display settings restorer window class err %lu\n", GetLastError() );
        return 0;
    }
    if (!CreateWindowW( display_settings_restorer_classname, NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, 0, 0, NULL ))
    {
        WARN( "failed to create display settings restorer window err %lu\n", GetLastError() );
        UnregisterClassW( display_settings_restorer_classname, NULL );
        return 0;
    }

    for (;;)
    {
        if (PeekMessageW( &msg, NULL, 0, 0, PM_REMOVE ))
        {
            if (msg.message == WM_QUIT)
                break;
            DispatchMessageW( &msg );
            continue;
        }

        wait_result = MsgWaitForMultipleObjects( fullscreen_process ? 1 : 0, &fullscreen_process,
                                                 FALSE, INFINITE, QS_ALLINPUT );
        if (wait_result == WAIT_FAILED)
            break;
        if (!fullscreen_process || wait_result != WAIT_OBJECT_0)
            continue;

        TRACE( "restoring display settings on process exit\n" );

        ChangeDisplaySettingsExW( NULL, NULL, NULL, 0, NULL );

        CloseHandle( fullscreen_process );
        fullscreen_process = NULL;
    }

    return 0;
}

static WNDPROC desktop_orig_wndproc;
static HWND desktop_hwnd;

static void write_desktop_dword( const WCHAR *name, DWORD value )
{
    HKEY key;

    if (RegCreateKeyExW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Taskbar", 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL )) return;
    RegSetValueExW( key, name, 0, REG_DWORD, (const BYTE *)&value, sizeof(value) );
    RegCloseKey( key );
}

static void invalidate_launcher( HWND hwnd, const struct launcher *l )
{
    RECT r;

    if (!l) return;
    get_launcher_bounds( l, &r );
    InvalidateRect( hwnd, &r, TRUE );
}

/* select only l (or nothing if l is NULL) */
static void select_launcher( HWND hwnd, struct launcher *l )
{
    unsigned int i;

    for (i = 0; i < nb_launchers; i++)
        if (launchers[i]->sel && launchers[i] != l)
        {
            launchers[i]->sel = FALSE;
            invalidate_launcher( hwnd, launchers[i] );
        }
    if (l && !l->sel)
    {
        l->sel = TRUE;
        invalidate_launcher( hwnd, l );
    }
    selected_launcher = l;
}

static int count_selected(void)
{
    unsigned int i;
    int n = 0;

    for (i = 0; i < nb_launchers; i++) if (launchers[i]->sel) n++;
    return n;
}

static void select_all_launchers( HWND hwnd )
{
    unsigned int i;

    for (i = 0; i < nb_launchers; i++)
        if (!launchers[i]->sel) { launchers[i]->sel = TRUE; invalidate_launcher( hwnd, launchers[i] ); }
}

static void open_selected( void )
{
    unsigned int i;

    for (i = 0; i < nb_launchers; i++)
        if (launchers[i]->sel) ShellExecuteW( NULL, L"open", launchers[i]->path, NULL, NULL, SW_SHOWNORMAL );
}

/* delete the selected shortcuts (to the recycle bin when Wine has one); the folder watcher removes the icons */
static void delete_selected( HWND hwnd )
{
    unsigned int i;
    size_t total = 1, pos = 0;
    WCHAR *list;
    SHFILEOPSTRUCTW op;

    for (i = 0; i < nb_launchers; i++)
        if (launchers[i]->sel) total += lstrlenW( launchers[i]->path ) + 1;
    if (total == 1 || !(list = calloc( total + 1, sizeof(WCHAR) ))) return;
    for (i = 0; i < nb_launchers; i++)
        if (launchers[i]->sel)
        {
            lstrcpyW( list + pos, launchers[i]->path );
            pos += lstrlenW( launchers[i]->path ) + 1;
        }
    memset( &op, 0, sizeof(op) );
    op.hwnd = hwnd;
    op.wFunc = FO_DELETE;
    op.pFrom = list;
    op.fFlags = FOF_ALLOWUNDO;
    SHFileOperationW( &op );
    free( list );
    selected_launcher = NULL;
}

static int sort_mode;                         /* 1 name, 2 type, 3 date modified */

static const WCHAR *path_ext( const WCHAR *path )
{
    const WCHAR *dot = wcsrchr( path, '.' );
    return dot ? dot : L"";
}

static int compare_launchers( const void *pa, const void *pb )
{
    const struct launcher *a = *(struct launcher * const *)pa, *b = *(struct launcher * const *)pb;
    int r = 0;

    if (sort_mode == 3)
    {
        WIN32_FILE_ATTRIBUTE_DATA da = {0}, db = {0};

        GetFileAttributesExW( a->path, GetFileExInfoStandard, &da );
        GetFileAttributesExW( b->path, GetFileExInfoStandard, &db );
        r = CompareFileTime( &db.ftLastWriteTime, &da.ftLastWriteTime );      /* newest first */
    }
    if (!r && sort_mode == 2) r = lstrcmpiW( path_ext( a->path ), path_ext( b->path ));
    if (!r) r = lstrcmpiW( a->title, b->title );
    return r;
}

static void sort_launchers( HWND hwnd, int mode )
{
    unsigned int i;

    if (nb_launchers < 2) return;
    sort_mode = mode;
    qsort( launchers, nb_launchers, sizeof(*launchers), compare_launchers );
    for (i = 0; i < nb_launchers; i++)
    {
        launchers[i]->placed = FALSE;
        save_launcher_prefs( launchers[i] );
    }
    relayout_launchers();
    InvalidateRect( hwnd, NULL, TRUE );
}

static void get_band_rect( RECT *r )
{
    r->left = min( band_start.x, band_cur.x );
    r->right = max( band_start.x, band_cur.x ) + 1;
    r->top = min( band_start.y, band_cur.y );
    r->bottom = max( band_start.y, band_cur.y ) + 1;
}

/* update which icons the drag box touches */
static void update_band_selection( HWND hwnd )
{
    RECT band, bounds, dummy;
    unsigned int i;

    get_band_rect( &band );
    for (i = 0; i < nb_launchers; i++)
    {
        BOOL now;

        get_launcher_bounds( launchers[i], &bounds );
        InflateRect( &bounds, -4, -4 );               /* the box must really touch the icon or its title */
        now = IntersectRect( &dummy, &band, &bounds ) || (band_add && launchers[i]->ox);
        if (now != launchers[i]->sel)
        {
            launchers[i]->sel = now;
            invalidate_launcher( hwnd, launchers[i] );
        }
    }
}

static void forget_pictures(void)
{
    unsigned int i;

    for (i = 0; i < nb_launchers; i++)
    {
        free( launchers[i]->argb );
        launchers[i]->argb = NULL;
        launchers[i]->argb_size = 0;
    }
}

static void refresh_desktop_icons( HWND hwnd, BOOL metrics )
{
    if (metrics) compute_launcher_metrics( hwnd );
    forget_pictures();
    relayout_launchers();
    InvalidateRect( hwnd, NULL, TRUE );
}

/* called by the settings window when "desktop icon size" / "align to grid" changed */
void desktop_icons_changed(void)
{
    if (!desktop_hwnd || !launcher_size) return;
    desk_default_size = tb_cfg.desk_icon_size;
    if (desk_default_size != 0 && (desk_default_size < 16 || desk_default_size > 256)) desk_default_size = 0;
    desk_snap = tb_cfg.desk_snap;
    refresh_desktop_icons( desktop_hwnd, TRUE );
}

/* "Reset icon positions" from the settings window */
void desktop_reset_positions(void)
{
    unsigned int i;

    if (!desktop_hwnd) return;
    for (i = 0; i < nb_launchers; i++)
    {
        launchers[i]->placed = FALSE;
        save_launcher_prefs( launchers[i] );
    }
    relayout_launchers();
    InvalidateRect( desktop_hwnd, NULL, TRUE );
}

static void snap_launcher( struct launcher *l )
{
    int col = (l->x + launcher_size / 2) / launcher_size, row = (l->y + launcher_size / 2) / launcher_size;

    l->x = col * launcher_size;
    l->y = row * launcher_size;
}

static void show_icon_menu( HWND hwnd, struct launcher *l, int x, int y )
{
    HMENU menu = CreatePopupMenu(), size = CreatePopupMenu();
    int i, cmd;
    BOOL many = count_selected() > 1;

    for (i = 0; i < (int)ARRAY_SIZE(icon_sizes); i++)
        AppendMenuW( size, MF_STRING | (l->size == icon_sizes[i] ? MF_CHECKED : 0), ID_DI_SIZE_BASE + i, icon_size_names[i] );
    AppendMenuW( size, MF_STRING | (l->size == 0 ? MF_CHECKED : 0), ID_DI_SIZE_BASE + ARRAY_SIZE(icon_sizes), L"Default size" );

    AppendMenuW( menu, MF_STRING, ID_DI_OPEN, many ? L"Open all selected" : L"Open" );
    if (!many) AppendMenuW( menu, MF_STRING, ID_DI_LOCATION, L"Open file location" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    if (!many)
    {
        AppendMenuW( menu, MF_STRING, ID_DI_CHANGE, L"Change icon picture..." );
        AppendMenuW( menu, MF_STRING | (l->image[0] ? 0 : MF_GRAYED), ID_DI_RESET, L"Use the original icon" );
        AppendMenuW( menu, MF_POPUP, (UINT_PTR)size, L"Icon size" );
        AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    }
    AppendMenuW( menu, MF_STRING, ID_DI_DELETE, many ? L"Delete selected" : L"Delete" );
    if (!many) AppendMenuW( menu, MF_STRING, ID_DI_PROPS, L"Properties" );

    cmd = ui_track_menu( menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, x, y, hwnd );
    DestroyMenu( menu );

    if (cmd == ID_DI_OPEN) open_selected();
    else if (cmd == ID_DI_DELETE) delete_selected( hwnd );
    else if (cmd == ID_DI_LOCATION)
    {
        WCHAR args[MAX_PATH + 16];
        wsprintfW( args, L"/select,\"%s\"", l->path );
        ShellExecuteW( NULL, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL );
    }
    else if (cmd == ID_DI_PROPS)
    {
        SHELLEXECUTEINFOW sei = { sizeof(sei) };
        sei.fMask = SEE_MASK_INVOKEIDLIST;
        sei.hwnd = hwnd;
        sei.lpVerb = L"properties";
        sei.lpFile = l->path;
        sei.nShow = SW_SHOWNORMAL;
        ShellExecuteExW( &sei );
    }
    else if (cmd == ID_DI_CHANGE)
    {
        static const WCHAR filter[] = L"Pictures, icons and programs\0*.ico;*.bmp;*.png;*.jpg;*.jpeg;*.gif;*.exe;*.dll\0All files (*.*)\0*.*\0\0";
        WCHAR path[MAX_PATH];

        if (ui_browse_file( hwnd, path, ARRAY_SIZE(path), filter ))
        {
            lstrcpynW( l->image, path, MAX_PATH );
            free( l->argb );
            l->argb = NULL;
            save_launcher_prefs( l );
            invalidate_launcher( hwnd, l );
        }
    }
    else if (cmd == ID_DI_RESET)
    {
        l->image[0] = 0;
        free( l->argb );
        l->argb = NULL;
        save_launcher_prefs( l );
        invalidate_launcher( hwnd, l );
    }
    else if (cmd >= ID_DI_SIZE_BASE && cmd <= ID_DI_SIZE_BASE + (int)ARRAY_SIZE(icon_sizes))
    {
        i = cmd - ID_DI_SIZE_BASE;
        invalidate_launcher( hwnd, l );
        l->size = i < (int)ARRAY_SIZE(icon_sizes) ? icon_sizes[i] : 0;
        free( l->argb );
        l->argb = NULL;
        save_launcher_prefs( l );
        invalidate_launcher( hwnd, l );
    }
}

static void show_desktop_menu( HWND hwnd, int x, int y )
{
    HMENU menu = CreatePopupMenu(), view = CreatePopupMenu(), sort = CreatePopupMenu();
    int i, cmd;

    AppendMenuW( sort, MF_STRING, ID_DT_SORT_NAME, L"Name" );
    AppendMenuW( sort, MF_STRING, ID_DT_SORT_TYPE, L"Item type" );
    AppendMenuW( sort, MF_STRING, ID_DT_SORT_DATE, L"Date modified" );

    for (i = 0; i < (int)ARRAY_SIZE(icon_sizes); i++)
        AppendMenuW( view, MF_STRING | (desk_default_size == icon_sizes[i] ? MF_CHECKED : 0), ID_DT_SIZE_BASE + i, icon_size_names[i] );
    AppendMenuW( view, MF_STRING | (desk_default_size == 0 ? MF_CHECKED : 0), ID_DT_SIZE_BASE + ARRAY_SIZE(icon_sizes), L"System default" );

    AppendMenuW( menu, MF_POPUP, (UINT_PTR)view, L"View (icon size)" );
    AppendMenuW( menu, MF_POPUP, (UINT_PTR)sort, L"Sort by" );
    AppendMenuW( menu, MF_STRING | (desk_show_icons ? MF_CHECKED : 0), ID_DT_SHOWICONS, L"Show desktop icons" );
    AppendMenuW( menu, MF_STRING, ID_DT_SELECTALL, L"Select all\tCtrl+A" );
    AppendMenuW( menu, MF_STRING | (desk_snap ? MF_CHECKED : 0), ID_DT_SNAP, L"Align icons to grid" );
    AppendMenuW( menu, MF_STRING, ID_DT_RESETPOS, L"Reset icon positions" );
    AppendMenuW( menu, MF_STRING, ID_DT_NEWCUSTOM, L"New shortcut (name, icon, file or folder)..." );
    AppendMenuW( menu, MF_STRING, ID_DT_REFRESH, L"Refresh" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_DT_WALLPAPER, L"Change wallpaper..." );
    AppendMenuW( menu, MF_STRING, ID_DT_PERSONALIZE, L"Personalize" );
    AppendMenuW( menu, MF_STRING, ID_DT_TASKBAR, L"Taskbar settings" );
    AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, ID_DT_BACKUP, L"Back up all settings (.eb)..." );
    AppendMenuW( menu, MF_STRING, ID_DT_RESTORE, L"Restore settings from a backup (.eb)..." );

    cmd = ui_track_menu( menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, x, y, hwnd );
    DestroyMenu( menu );

    if (cmd >= ID_DT_SIZE_BASE && cmd <= ID_DT_SIZE_BASE + (int)ARRAY_SIZE(icon_sizes))
    {
        i = cmd - ID_DT_SIZE_BASE;
        desk_default_size = i < (int)ARRAY_SIZE(icon_sizes) ? icon_sizes[i] : 0;
        tb_cfg.desk_icon_size = desk_default_size;
        write_desktop_dword( L"DeskIconSize", desk_default_size );
        refresh_desktop_icons( hwnd, TRUE );
        return;
    }
    switch (cmd)
    {
    case ID_DT_SORT_NAME: sort_launchers( hwnd, 1 ); break;
    case ID_DT_SORT_TYPE: sort_launchers( hwnd, 2 ); break;
    case ID_DT_SORT_DATE: sort_launchers( hwnd, 3 ); break;
    case ID_DT_SELECTALL: select_all_launchers( hwnd ); break;
    case ID_DT_SHOWICONS:
        desk_show_icons = !desk_show_icons;
        write_desktop_dword( L"DeskShowIcons", desk_show_icons );
        InvalidateRect( hwnd, NULL, TRUE );
        break;
    case ID_DT_SNAP:
        desk_snap = !desk_snap;
        tb_cfg.desk_snap = desk_snap;
        write_desktop_dword( L"DeskSnap", desk_snap );
        break;
    case ID_DT_RESETPOS:
        for (i = 0; i < (int)nb_launchers; i++)
        {
            launchers[i]->placed = FALSE;
            save_launcher_prefs( launchers[i] );
        }
        relayout_launchers();
        InvalidateRect( hwnd, NULL, TRUE );
        break;
    case ID_DT_NEWAPP:
        if (ui_custom_shortcut_create( hwnd, CSIDL_DESKTOPDIRECTORY, NULL, 0 )) refresh_desktop_icons( hwnd, FALSE );
        break;
    case ID_DT_NEWCUSTOM:
        if (ui_custom_shortcut_create( hwnd, CSIDL_DESKTOPDIRECTORY, NULL, 0 )) refresh_desktop_icons( hwnd, FALSE );
        break;
    case ID_DT_REFRESH:
        refresh_desktop_icons( hwnd, FALSE );
        break;
    case ID_DT_WALLPAPER:
        if (ui_pick_wallpaper( hwnd )) InvalidateRect( hwnd, NULL, TRUE );
        break;
    case ID_DT_PERSONALIZE:
        show_settings_window( hwnd, SETTINGS_PAGE_PERSONAL );
        break;
    case ID_DT_TASKBAR:
        show_settings_window( hwnd, SETTINGS_PAGE_TASKBAR );
        break;
    case ID_DT_BACKUP:  eb_ui_backup( hwnd ); break;
    case ID_DT_RESTORE: eb_ui_restore( hwnd ); break;
    }
}

/* window procedure for the desktop window */
static LRESULT WINAPI desktop_wnd_proc( HWND hwnd, UINT message, WPARAM wp, LPARAM lp )
{
    TRACE( "got msg %04x wp %Ix lp %Ix\n", message, wp, lp );

    desktop_hwnd = hwnd;
    switch(message)
    {
    case WM_SYSCOMMAND:
        switch(wp & 0xfff0)
        {
        case SC_CLOSE:
            ExitWindows( 0, 0 );
            return 0;
        }
        break;

    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;

    case WM_SETCURSOR:
        return (LRESULT)SetCursor( LoadCursorA( 0, (LPSTR)IDC_ARROW ) );

    case WM_NCHITTEST:
        return HTCLIENT;

    case WM_ERASEBKGND:
        return TRUE;                          /* WM_PAINT draws wallpaper + icons in one off-screen pass (no flicker) */

    case WM_SETTINGCHANGE:
        if (wp == SPI_SETDESKWALLPAPER)
        {
            SystemParametersInfoW( SPI_SETDESKWALLPAPER, 0, NULL, FALSE );
            InvalidateRect( hwnd, NULL, TRUE );          /* show the new wallpaper right away */
        }
        return 0;

    case WM_PARENTNOTIFY:
        handle_parent_notify( (HWND)lp, wp );
        return 0;

    case WM_LBUTTONDBLCLK:
        if (!using_root && !nogui)
        {
            const struct launcher *launcher = launcher_from_point( (short)LOWORD(lp), (short)HIWORD(lp) );
            if (launcher) ShellExecuteW( NULL, L"open", launcher->path, NULL, NULL, 0 );
        }
        return 0;

    case WM_LBUTTONDOWN:
        if (!using_root && !nogui)
        {
            int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
            struct launcher *l = launcher_from_point( x, y );
            BOOL ctrl = GetKeyState( VK_CONTROL ) & 0x8000, shift = GetKeyState( VK_SHIFT ) & 0x8000;
            unsigned int i;

            SetFocus( hwnd );
            if (l && ctrl)                                 /* Ctrl+click toggles one icon */
            {
                l->sel = !l->sel;
                selected_launcher = l;
                invalidate_launcher( hwnd, l );
                return 0;
            }
            if (l)
            {
                if (!l->sel) select_launcher( hwnd, l );   /* keep a multi-selection so it can be dragged */
                else selected_launcher = l;
                drag_launcher = l;
                dragging_launcher = FALSE;
                drag_start.x = x;  drag_start.y = y;
                drag_grab.x = x - l->x;  drag_grab.y = y - l->y;
                for (i = 0; i < nb_launchers; i++) { launchers[i]->ox = launchers[i]->x; launchers[i]->oy = launchers[i]->y; }
                SetCapture( hwnd );
            }
            else                                           /* empty space: start a drag box */
            {
                band_add = ctrl || shift;
                if (!band_add) select_launcher( hwnd, NULL );
                for (i = 0; i < nb_launchers; i++) launchers[i]->ox = launchers[i]->sel;   /* selection before the box */
                banding = TRUE;
                band_start.x = band_cur.x = x;
                band_start.y = band_cur.y = y;
                SetCapture( hwnd );
            }
        }
        return 0;

    case WM_MOUSEMOVE:
        if (banding)
        {
            RECT before, after;

            get_band_rect( &before );
            band_cur.x = (short)LOWORD(lp);
            band_cur.y = (short)HIWORD(lp);
            get_band_rect( &after );
            update_band_selection( hwnd );
            UnionRect( &before, &before, &after );
            InflateRect( &before, 2, 2 );
            InvalidateRect( hwnd, &before, TRUE );
            return 0;
        }
        if (drag_launcher)
        {
            int x = (short)LOWORD(lp), y = (short)HIWORD(lp);

            if (!dragging_launcher && (abs( x - drag_start.x ) > 4 || abs( y - drag_start.y ) > 4)) dragging_launcher = TRUE;
            if (dragging_launcher)
            {
                int dx = x - drag_start.x, dy = y - drag_start.y;
                int maxx = max( 0, desktop_width - launcher_size ), maxy = max( 0, GetSystemMetrics( SM_CYSCREEN ) - launcher_size );
                unsigned int i;

                for (i = 0; i < nb_launchers; i++)         /* the whole selection moves together */
                {
                    struct launcher *m = launchers[i];

                    if (!m->sel) continue;
                    invalidate_launcher( hwnd, m );
                    m->x = max( 0, min( maxx, m->ox + dx ));
                    m->y = max( 0, min( maxy, m->oy + dy ));
                    invalidate_launcher( hwnd, m );
                }
                UpdateWindow( hwnd );
            }
            return 0;
        }
        break;

    case WM_LBUTTONUP:
        if (banding)
        {
            RECT r;

            get_band_rect( &r );
            banding = FALSE;
            ReleaseCapture();
            InflateRect( &r, 2, 2 );
            InvalidateRect( hwnd, &r, TRUE );
            return 0;
        }
        if (drag_launcher)
        {
            struct launcher *l = drag_launcher;
            BOOL moved = dragging_launcher;
            unsigned int i;

            drag_launcher = NULL;
            dragging_launcher = FALSE;
            ReleaseCapture();
            if (moved)
            {
                for (i = 0; i < nb_launchers; i++)
                {
                    if (!launchers[i]->sel) continue;
                    if (desk_snap) snap_launcher( launchers[i] );
                    launchers[i]->placed = TRUE;
                    save_launcher_prefs( launchers[i] );
                }
                relayout_launchers();
                InvalidateRect( hwnd, NULL, TRUE );
            }
            else if (!(GetKeyState( VK_CONTROL ) & 0x8000)) select_launcher( hwnd, l );   /* plain click: just this one */
            return 0;
        }
        break;

    case WM_CAPTURECHANGED:
        drag_launcher = NULL;
        dragging_launcher = FALSE;
        if (banding) { banding = FALSE; InvalidateRect( hwnd, NULL, TRUE ); }
        break;

    case WM_KEYDOWN:
        if (!using_root && !nogui)
        {
            BOOL ctrl = GetKeyState( VK_CONTROL ) & 0x8000;

            if (ctrl && wp == 'A') { select_all_launchers( hwnd ); return 0; }
            if (wp == VK_DELETE) { delete_selected( hwnd ); return 0; }
            if (wp == VK_RETURN) { open_selected(); return 0; }
            if (wp == VK_F5) { refresh_desktop_icons( hwnd, FALSE ); return 0; }
            if (wp == VK_ESCAPE) { select_launcher( hwnd, NULL ); return 0; }
        }
        break;

    case WM_RBUTTONUP:
        if (!using_root && !nogui)
        {
            POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
            struct launcher *l = launcher_from_point( pt.x, pt.y );

            SetFocus( hwnd );
            if (!l || !l->sel) select_launcher( hwnd, l );       /* right-click inside a selection keeps it */
            ClientToScreen( hwnd, &pt );
            if (l) show_icon_menu( hwnd, l, pt.x, pt.y );
            else show_desktop_menu( hwnd, pt.x, pt.y );
            return 0;
        }
        break;

    case WM_MOUSEWHEEL:                        /* Ctrl + wheel resizes all icons, like Windows */
        if (!using_root && !nogui && (LOWORD(wp) & MK_CONTROL))
        {
            int cur = desk_default_size > 0 ? desk_default_size : icon_cx;
            int next = max( 32, min( 128, cur + ((short)HIWORD(wp) > 0 ? 8 : -8) ));

            if (next != desk_default_size)
            {
                desk_default_size = next;
                tb_cfg.desk_icon_size = next;
                write_desktop_dword( L"DeskIconSize", next );
                refresh_desktop_icons( hwnd, TRUE );
            }
            return 0;
        }
        break;

    case WM_MEASUREITEM:
    case WM_DRAWITEM:
        {
            LRESULT res;

            if (ui_menu_handle( message, lp, &res )) return res;
        }
        break;

    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            BeginPaint( hwnd, &ps );
            if (using_root || nogui) PaintDesktop( ps.hdc );
            else
            {
                int w = ps.rcPaint.right - ps.rcPaint.left, h = ps.rcPaint.bottom - ps.rcPaint.top;
                HDC mem = w > 0 && h > 0 ? CreateCompatibleDC( ps.hdc ) : NULL;
                HBITMAP bmp = mem ? CreateCompatibleBitmap( ps.hdc, w, h ) : NULL;
                HDC dc = ps.hdc;
                HGDIOBJ old_bmp = NULL;

                if (mem && bmp)                    /* draw off-screen, copy once */
                {
                    old_bmp = SelectObject( mem, bmp );
                    SetViewportOrgEx( mem, -ps.rcPaint.left, -ps.rcPaint.top, NULL );
                    dc = mem;
                }
                PaintDesktop( dc );
                draw_launchers( dc, ps.rcPaint );
                if (banding)
                {
                    RECT r, dummy;

                    get_band_rect( &r );
                    if (IntersectRect( &dummy, &r, &ps.rcPaint )) blend_on_dc( dc, &r, 0, RGB(0,120,215), 70, NULL, 0 );
                }
                if (dc == mem)
                {
                    SetViewportOrgEx( mem, 0, 0, NULL );
                    BitBlt( ps.hdc, ps.rcPaint.left, ps.rcPaint.top, w, h, mem, 0, 0, SRCCOPY );
                    SelectObject( mem, old_bmp );
                }
                if (bmp) DeleteObject( bmp );
                if (mem) DeleteDC( mem );
            }
            EndPaint( hwnd, &ps );
        }
        return 0;
    }

    return desktop_orig_wndproc( hwnd, message, wp, lp );
}

/* parse the desktop size specification */
static BOOL parse_size( const WCHAR *size, unsigned int *width, unsigned int *height )
{
    WCHAR *end;

    *width = wcstoul( size, &end, 10 );
    if (end == size) return FALSE;
    if (*end != 'x') return FALSE;
    size = end + 1;
    *height = wcstoul( size, &end, 10 );
    return !*end;
}

/* retrieve the desktop name to use if not specified on the command line */
static const WCHAR *get_default_desktop_name(void)
{
    static WCHAR buffer[MAX_PATH];
    DWORD size = sizeof(buffer);
    HDESK desk = GetThreadDesktop( GetCurrentThreadId() );
    WCHAR *ret = NULL;
    HKEY hkey;

    if (desk && GetUserObjectInformationW( desk, UOI_NAME, buffer, ARRAY_SIZE( buffer ), NULL ))
    {
        if (wcsicmp( buffer, L"Default" )) return buffer;
    }

    /* @@ Wine registry key: HKCU\Software\Wine\Explorer */
    if (!RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer", &hkey ))
    {
        if (!RegQueryValueExW( hkey, L"Desktop", 0, NULL, (LPBYTE)buffer, &size ) && *buffer) ret = buffer;
        RegCloseKey( hkey );
    }
    return ret;
}

/* retrieve the default desktop size from the registry */
static BOOL get_default_desktop_size( const WCHAR *name, unsigned int *width, unsigned int *height )
{
    HKEY hkey;
    WCHAR buffer[64];
    DWORD size = sizeof(buffer);
    BOOL found = FALSE;

    *width = 800;
    *height = 600;

    /* @@ Wine registry key: HKCU\Software\Wine\Explorer\Desktops */
    if (!RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Desktops", &hkey ))
    {
        if (!RegQueryValueExW( hkey, name, 0, NULL, (LPBYTE)buffer, &size ))
        {
            found = TRUE;
            if (!parse_size( buffer, width, height )) *width = *height = 0;
        }
        RegCloseKey( hkey );
    }
    return found;
}

static BOOL get_default_enable_shell( const WCHAR *name )
{
    HKEY hkey;
    BOOL found = FALSE;
    BOOL result;
    DWORD size = sizeof(result);

    /* For the magic desktop name "shell" return TRUE */
    if (!lstrcmpiW( name, L"shell" )) return TRUE;    

    /* @@ Wine registry key: HKCU\Software\Wine\Explorer\Desktops */
    if (!RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Desktops", &hkey ))
    {
        if (!RegGetValueW( hkey, name, L"EnableShell", RRF_RT_REG_DWORD, NULL, &result, &size ))
            found = TRUE;
        RegCloseKey( hkey );
    }

    /* Default off */
    if (!found) result = (lstrcmpiW( name, L"shell" ) == 0);
    return result;
}

static BOOL get_default_enable_launchers(void)
{
    BOOL result;
    DWORD size = sizeof(result);

    if (!RegGetValueW( HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                       L"NoDesktop", RRF_RT_REG_DWORD, NULL, &result, &size ))
        return !result;

    if (!RegGetValueW( HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                       L"NoDesktop", RRF_RT_REG_DWORD, NULL, &result, &size ))
        return !result;

    return TRUE;
}

static BOOL get_default_show_systray( const WCHAR *name )
{
    HKEY hkey;
    BOOL found = FALSE;
    BOOL result;
    DWORD size = sizeof(result);

    /* @@ Wine registry key: HKCU\Software\Wine\Explorer\Desktops */
    if (name && !RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Desktops", &hkey ))
    {
        if (!RegGetValueW( hkey, name, L"ShowSystray", RRF_RT_REG_DWORD, NULL, &result, &size ))
            found = TRUE;
        RegCloseKey( hkey );
    }

    /* Try again with a global Explorer setting */
    /* @@ Wine registry key: HKCU\Software\Wine\Explorer */
    if (!found && !RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer", &hkey ))
    {
        if (!RegGetValueW( hkey, NULL, L"ShowSystray", RRF_RT_REG_DWORD, NULL, &result, &size ))
            found = TRUE;
        RegCloseKey( hkey );
    }

    /* Default on */
    if (!found) result = TRUE;
    return result;
}

static BOOL get_no_tray_items_display(void)
{
    BOOL result;
    DWORD size = sizeof(result);

    if (!RegGetValueW( HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                       L"NoTrayItemsDisplay", RRF_RT_REG_DWORD, NULL, &result, &size ))
        return result;

    if (!RegGetValueW( HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                       L"NoTrayItemsDisplay", RRF_RT_REG_DWORD, NULL, &result, &size ))
        return result;

    return FALSE;
}

static void load_graphics_driver( const WCHAR *driver, GUID *guid )
{
    static const WCHAR device_keyW[] = L"System\\CurrentControlSet\\Control\\Video\\{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}\\0000";

    WCHAR buffer[MAX_PATH], libname[32], *name, *next;
    WCHAR key[ARRAY_SIZE( device_keyW ) + 39];
    BOOL null_driver = FALSE;
    HMODULE module = 0;
    HKEY hkey;
    char error[80];

    if (!driver)
    {
        lstrcpyW( buffer, default_driver );

        /* @@ Wine registry key: HKCU\Software\Wine\Drivers */
        if (!RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Drivers", &hkey ))
        {
            DWORD count = sizeof(buffer);
            RegQueryValueExW( hkey, L"Graphics", 0, NULL, (LPBYTE)buffer, &count );
            RegCloseKey( hkey );
        }
    }
    else lstrcpynW( buffer, driver, ARRAY_SIZE( buffer ));

    name = buffer;
    while (name)
    {
        next = wcschr( name, ',' );
        if (next) *next++ = 0;

        if (!wcscmp( name, L"null" ))
        {
            memset( guid, 0, sizeof(*guid) );
            TRACE( "display %s using null driver\n", debugstr_guid(guid) );
            wcscpy( libname, L"null" );
            null_driver = TRUE;
            break;
        }

        swprintf( libname, ARRAY_SIZE( libname ), L"wine%s.drv", name );
        if ((module = LoadLibraryW( libname )) != 0) break;
        switch (GetLastError())
        {
        case ERROR_MOD_NOT_FOUND:
            strcpy( error, "The graphics driver is missing. Check your build!" );
            break;
        case ERROR_DLL_INIT_FAILED:
            strcpy( error, "Make sure that your display server is running and that its variables are set." );
            break;
        default:
            sprintf( error, "Unknown error (%lu).", GetLastError() );
            break;
        }
        name = next;
    }

    TRACE( "display %s driver %s\n", debugstr_guid(guid), debugstr_w(libname) );

    swprintf( key, ARRAY_SIZE(key), device_keyW, guid->Data1, guid->Data2, guid->Data3,
              guid->Data4[0], guid->Data4[1], guid->Data4[2], guid->Data4[3],
              guid->Data4[4], guid->Data4[5], guid->Data4[6], guid->Data4[7] );

    if (!RegCreateKeyExW( HKEY_LOCAL_MACHINE, key, 0, NULL,
                          REG_OPTION_VOLATILE, KEY_SET_VALUE, NULL, &hkey, NULL  ))
    {
        if (module || null_driver)
            RegSetValueExW( hkey, L"GraphicsDriver", 0, REG_SZ,
                            (BYTE *)libname, (lstrlenW(libname) + 1) * sizeof(WCHAR) );
        else
            RegSetValueExA( hkey, "DriverError", 0, REG_SZ, (BYTE *)error, strlen(error) + 1 );
        RegCloseKey( hkey );
    }
}

static const char *debugstr_devmodew( const DEVMODEW *devmode )
{
    char position[32] = {0};

    if (devmode->dmFields & DM_POSITION)
    {
        snprintf( position, sizeof(position), " at (%d,%d)",
                 (int)devmode->dmPosition.x, (int)devmode->dmPosition.y );
    }

    return wine_dbg_sprintf( "%ux%u %ubits %uHz rotated %u degrees%s",
                             (unsigned int)devmode->dmPelsWidth,
                             (unsigned int)devmode->dmPelsHeight,
                             (unsigned int)devmode->dmBitsPerPel,
                             (unsigned int)devmode->dmDisplayFrequency,
                             (unsigned int)devmode->dmDisplayOrientation * 90,
                             position );
}

static void initialize_display_settings( unsigned int width, unsigned int height )
{
    DISPLAY_DEVICEW device = {.cb = sizeof(DISPLAY_DEVICEW)};
    DWORD i = 0, flags = CDS_GLOBAL | CDS_UPDATEREGISTRY;
    HANDLE thread;

    /* Store current display mode in the registry */
    while (EnumDisplayDevicesW( NULL, i++, &device, 0 ))
    {
        DEVMODEW devmode = {.dmSize = sizeof(DEVMODEW)};

        if (!EnumDisplaySettingsExW( device.DeviceName, ENUM_CURRENT_SETTINGS, &devmode, 0))
        {
            ERR( "Failed to query current display settings for %s.\n", debugstr_w( device.DeviceName ) );
            continue;
        }

        TRACE( "Device %s current display mode %s.\n", debugstr_w( device.DeviceName ), debugstr_devmodew( &devmode ) );

        if (ChangeDisplaySettingsExW( device.DeviceName, &devmode, 0, flags | CDS_NORESET, 0 ))
            ERR( "Failed to initialize registry display settings for %s.\n", debugstr_w( device.DeviceName ) );
    }

    if (!using_root)
    {
        DEVMODEW devmode =
        {
            .dmSize = sizeof(DEVMODEW),
            .dmFields = DM_PELSWIDTH | DM_PELSHEIGHT,
            .dmPelsWidth = width,
            .dmPelsHeight = height,
        };

        /* in virtual desktop mode, set the primary display settings to match desktop size */
        if (ChangeDisplaySettingsExW( NULL, &devmode, 0, flags, NULL ))
            ERR( "Failed to set primary display settings.\n" );
    }

    thread = CreateThread( NULL, 0, display_settings_restorer_thread, NULL, 0, NULL );
    if (thread) CloseHandle( thread );
}

static void set_desktop_window_title( HWND hwnd, const WCHAR *name )
{
    static const WCHAR desktop_name_separatorW[] = L" - ";
    WCHAR desktop_titleW[64];
    WCHAR *window_titleW = NULL;
    int window_title_len;

    LoadStringW( NULL, IDS_DESKTOP_TITLE, desktop_titleW, ARRAY_SIZE(desktop_titleW) );

    if (!name[0] || !wcscmp( name, L"Default" ))
    {
        SetWindowTextW( hwnd, desktop_titleW );
        return;
    }

    window_title_len = (wcslen(name) + wcslen(desktop_titleW)) * sizeof(WCHAR)
                     + sizeof(desktop_name_separatorW);
    window_titleW = malloc( window_title_len );
    if (!window_titleW)
    {
        SetWindowTextW( hwnd, desktop_titleW );
        return;
    }

    lstrcpyW( window_titleW, name );
    lstrcatW( window_titleW, desktop_name_separatorW );
    lstrcatW( window_titleW, desktop_titleW );

    SetWindowTextW( hwnd, window_titleW );
    free( window_titleW );
}

static inline BOOL is_whitespace(WCHAR c)
{
    return c == ' ' || c == '\t';
}

/* Set the shell window if appropriate for the current desktop. We should set
   the shell window on the "Default" desktop on a visible window station, but
   not for other desktops. */
static void set_shell_window( HWND hwnd )
{
    HWINSTA winsta;
    USEROBJECTFLAGS flags;
    HDESK desk;
    WCHAR desk_name[MAX_PATH];

    if (!(winsta = GetProcessWindowStation()) ||
        !GetUserObjectInformationW( winsta, UOI_FLAGS, &flags, sizeof(flags), NULL ) ||
        !(flags.dwFlags & WSF_VISIBLE))
    {
        return;
    }

    if (!(desk = GetThreadDesktop( GetCurrentThreadId() )) ||
        !GetUserObjectInformationW( desk, UOI_NAME, desk_name, ARRAY_SIZE( desk_name ), NULL ) ||
        wcscmp( desk_name, L"Default" ))
    {
        return;
    }

    SetShellWindow( hwnd );
}

/* main desktop management function */
void manage_desktop( WCHAR *arg )
{
    HDESK desktop = 0;
    GUID guid;
    MSG msg;
    HWND hwnd;
    unsigned int width, height;
    WCHAR *cmdline = NULL, *driver = NULL;
    WCHAR *p = arg;
    const WCHAR *name = NULL;
    BOOL enable_shell, enable_launchers, show_systray, no_tray_items;
    void (WINAPI *pShellDDEInit)( BOOL ) = NULL;
    HMODULE shell32;
    HANDLE thread;
    DWORD id;
    NTSTATUS status;

    /* get the rest of the command line (if any) */
    while (*p && !is_whitespace(*p)) p++;
    if (*p)
    {
        *p++ = 0;
        while (*p && is_whitespace(*p)) p++;
        if (*p) cmdline = p;
    }

    /* parse the desktop option */
    /* the option is of the form /desktop=name[,widthxheight[,driver]] */
    if ((arg[0] == '=' || arg[0] == ',') && arg[1] && arg[1] != ',')
    {
        arg++;
        name = arg;
        if ((p = wcschr( arg, ',' )))
        {
            *p++ = 0;
            if ((driver = wcschr( p, ',' ))) *driver++ = 0;
        }
        if (!p || !parse_size( p, &width, &height ))
            get_default_desktop_size( name, &width, &height );
    }
    else if ((name = get_default_desktop_name()))
    {
        if (!get_default_desktop_size( name, &width, &height )) width = height = 0;
    }

    if (name)
    {
        nogui = !wcsicmp( name, L"nogui" );
        enable_shell = nogui || get_default_enable_shell( name );
    }
    else enable_shell = FALSE;

    enable_launchers = !nogui && get_default_enable_launchers();
    show_systray = !nogui && get_default_show_systray( name );
    no_tray_items = get_no_tray_items_display();

    UuidCreate( &guid );
    TRACE( "display guid %s\n", debugstr_guid(&guid) );
    load_graphics_driver( driver, &guid );

    if (name && width && height)
    {
        DEVMODEW devmode = {.dmPelsWidth = width, .dmPelsHeight = height};
        /* magic: desktop "root" means use the root window */
        if ((using_root = !wcsicmp( name, L"root" ))) desktop = CreateDesktopW( name, NULL, NULL, DF_WINE_ROOT_DESKTOP, DESKTOP_ALL_ACCESS, NULL );
        else desktop = CreateDesktopW( name, NULL, &devmode, DF_WINE_VIRTUAL_DESKTOP, DESKTOP_ALL_ACCESS, NULL );
        if (!desktop)
        {
            ERR( "failed to create desktop %s error %ld\n", debugstr_w(name), GetLastError() );
            ExitProcess( 1 );
        }
        SetThreadDesktop( desktop );
    }

    /* the desktop process should always have an admin token */
    status = NtSetInformationProcess( GetCurrentProcess(), ProcessWineGrantAdminToken, NULL, 0 );
    if (status) WARN( "couldn't set admin token for desktop, error %08lx\n", status );

    /* create the desktop window */
    hwnd = CreateWindowExW( 0, DESKTOP_CLASS_ATOM, NULL,
                            WS_POPUP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, 0, 0, 0, 0, 0, 0, &guid );

    if (hwnd)
    {
        /* create the HWND_MESSAGE parent */
        CreateWindowExW( 0, L"Message", NULL, WS_POPUP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                         0, 0, 100, 100, 0, 0, 0, NULL );

        desktop_orig_wndproc = (WNDPROC)SetWindowLongPtrW( hwnd, GWLP_WNDPROC,
            (LONG_PTR)desktop_wnd_proc );

        if (name) set_desktop_window_title( hwnd, name );
        SetWindowPos( hwnd, 0, GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                      GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
                      SWP_SHOWWINDOW );
        thread = CreateThread( NULL, 0, clipboard_thread, NULL, 0, &id );
        if (thread) CloseHandle( thread );
        SystemParametersInfoW( SPI_SETDESKWALLPAPER, 0, NULL, FALSE );
        ClipCursor( NULL );
        initialize_display_settings( width, height );
        initialize_appbar();

        initialize_systray( using_root, enable_shell, show_systray, no_tray_items );
        if (!using_root && enable_launchers) initialize_launchers( hwnd );

        if ((shell32 = LoadLibraryW( L"shell32.dll" )) &&
            (pShellDDEInit = (void *)GetProcAddress( shell32, (LPCSTR)188)))
        {
            pShellDDEInit( TRUE );
        }
    }

    /* if we have a command line, execute it */
    if (cmdline)
    {
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;

        memset( &si, 0, sizeof(si) );
        si.cb = sizeof(si);
        TRACE( "starting %s\n", debugstr_w(cmdline) );
        if (CreateProcessW( NULL, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi ))
        {
            CloseHandle( pi.hThread );
            CloseHandle( pi.hProcess );
        }
    }

    desktopshellbrowserwindow_init();
    shellwindows_init();

    /* Ideally we would set the window of an IShellView here, but we never
       actually create one, so the desktop window itself will have to do. */
    set_shell_window( hwnd );

    /* run the desktop message loop */
    if (hwnd)
    {
        TRACE( "desktop message loop starting on hwnd %p\n", hwnd );
        while (GetMessageW( &msg, 0, 0, 0 )) DispatchMessageW( &msg );
        TRACE( "desktop message loop exiting for hwnd %p\n", hwnd );
    }

    if (pShellDDEInit) pShellDDEInit( FALSE );

    ExitProcess( 0 );
}

/* IShellWindows implementation */
static HRESULT WINAPI shellwindows_QueryInterface(IShellWindows *iface, REFIID riid, void **ppvObject)
{
    struct shellwindows *This = impl_from_IShellWindows(iface);

    TRACE("%s %p\n", debugstr_guid(riid), ppvObject);

    if (IsEqualGUID(riid, &IID_IShellWindows) ||
        IsEqualGUID(riid, &IID_IDispatch) ||
        IsEqualGUID(riid, &IID_IUnknown))
    {
        *ppvObject = &This->IShellWindows_iface;
    }
    else
    {
        WARN("Unsupported interface %s\n", debugstr_guid(riid));
        *ppvObject = NULL;
    }

    if (*ppvObject)
    {
        IUnknown_AddRef((IUnknown*)*ppvObject);
        return S_OK;
    }

    return E_NOINTERFACE;
}

static ULONG WINAPI shellwindows_AddRef(IShellWindows *iface)
{
    return 2;
}

static ULONG WINAPI shellwindows_Release(IShellWindows *iface)
{
    return 1;
}

static HRESULT WINAPI shellwindows_GetTypeInfoCount(IShellWindows *iface, UINT *pctinfo)
{
    TRACE("%p\n", pctinfo);
    *pctinfo = 1;
    return S_OK;
}

static HRESULT WINAPI shellwindows_GetTypeInfo(IShellWindows *iface,
        UINT iTInfo, LCID lcid, ITypeInfo **ppTInfo)
{
    TRACE("%d %ld %p\n", iTInfo, lcid, ppTInfo);
    return get_typeinfo(IShellWindows_tid, ppTInfo);
}

static HRESULT WINAPI shellwindows_GetIDsOfNames(IShellWindows *iface,
        REFIID riid, LPOLESTR *rgszNames, UINT cNames, LCID lcid,
        DISPID *rgDispId)
{
    ITypeInfo *typeinfo;
    HRESULT hr;

    TRACE("%s %p %d %ld %p\n", debugstr_guid(riid), rgszNames, cNames,
          lcid, rgDispId);

    if (!rgszNames || cNames == 0 || !rgDispId)
        return E_INVALIDARG;

    hr = get_typeinfo(IShellWindows_tid, &typeinfo);
    if (SUCCEEDED(hr))
    {
        hr = ITypeInfo_GetIDsOfNames(typeinfo, rgszNames, cNames, rgDispId);
        ITypeInfo_Release(typeinfo);
    }

    return hr;
}

static HRESULT WINAPI shellwindows_Invoke(IShellWindows *iface,
        DISPID dispIdMember, REFIID riid, LCID lcid, WORD wFlags,
        DISPPARAMS *pDispParams, VARIANT *pVarResult,
        EXCEPINFO *pExcepInfo, UINT *puArgErr)
{
    ITypeInfo *typeinfo;
    HRESULT hr;

    TRACE("%ld %s %ld %08x %p %p %p %p\n", dispIdMember, debugstr_guid(riid),
            lcid, wFlags, pDispParams, pVarResult, pExcepInfo, puArgErr);

    hr = get_typeinfo(IShellWindows_tid, &typeinfo);
    if (SUCCEEDED(hr))
    {
        hr = ITypeInfo_Invoke(typeinfo, iface, dispIdMember, wFlags,
                pDispParams, pVarResult, pExcepInfo, puArgErr);
        ITypeInfo_Release(typeinfo);
    }

    return hr;
}

static HRESULT WINAPI shellwindows_get_Count(IShellWindows *iface, LONG *count)
{
    FIXME("%p\n", count);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_Item(IShellWindows *iface, VARIANT index,
    IDispatch **folder)
{
    FIXME("%s %p\n", debugstr_variant(&index), folder);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows__NewEnum(IShellWindows *iface, IUnknown **ppunk)
{
    FIXME("%p\n", ppunk);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_Register(IShellWindows *iface,
        IDispatch *disp, LONG hwnd, int class, LONG *cookie)
{
    struct shellwindows *sw = impl_from_IShellWindows(iface);
    struct window *window;

    TRACE("iface %p, disp %p, hwnd %#lx, class %u, cookie %p.\n", iface, disp, hwnd, class, cookie);

    if (!hwnd)
        return E_POINTER;

    if (disp)
        FIXME("Ignoring IDispatch %p.\n", disp);

    EnterCriticalSection(&sw->cs);

    if (!array_reserve((void **)&sw->windows, &sw->max, sw->count + 1, sizeof(*sw->windows)))
    {
        LeaveCriticalSection(&sw->cs);
        return E_OUTOFMEMORY;
    }

    window = &sw->windows[sw->count++];
    window->hwnd = hwnd;
    window->class = class;
    *cookie = window->cookie = ++cookie_counter;
    window->pidl = NULL;

    LeaveCriticalSection(&sw->cs);
    return S_OK;
}

static HRESULT WINAPI shellwindows_RegisterPending(IShellWindows *iface,
    LONG threadid, VARIANT *loc, VARIANT *root, int class, LONG *cookie)
{
    FIXME("0x%lx %s %s 0x%x %p\n", threadid, debugstr_variant(loc), debugstr_variant(root),
            class, cookie);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_Revoke(IShellWindows *iface, LONG cookie)
{
    struct shellwindows *sw = impl_from_IShellWindows(iface);
    unsigned int i;

    TRACE("iface %p, cookie %lu.\n", iface, cookie);

    EnterCriticalSection(&sw->cs);

    for (i = 0; i < sw->count; ++i)
    {
        if (sw->windows[i].cookie == cookie)
        {
            --sw->count;
            memmove(&sw->windows[i], &sw->windows[i + 1], (sw->count - i) * sizeof(*sw->windows));
            LeaveCriticalSection(&sw->cs);
            return S_OK;
        }
    }

    LeaveCriticalSection(&sw->cs);
    return S_FALSE;
}

static HRESULT WINAPI shellwindows_OnNavigate(IShellWindows *iface, LONG cookie, VARIANT *location)
{
    struct shellwindows *sw = impl_from_IShellWindows(iface);
    unsigned int i;

    TRACE("iface %p, cookie %lu, location %s.\n", iface, cookie, debugstr_variant(location));

    if (V_VT(location) != (VT_ARRAY | VT_UI1))
    {
        FIXME("Unexpected variant type %s.\n", debugstr_vt(V_VT(location)));
        return E_NOTIMPL;
    }

    EnterCriticalSection(&sw->cs);

    for (i = 0; i < sw->count; ++i)
    {
        if (sw->windows[i].cookie == cookie)
        {
            size_t len = V_ARRAY(location)->rgsabound[0].cElements;
            if (!(sw->windows[i].pidl = realloc(sw->windows[i].pidl, len)))
            {
                LeaveCriticalSection(&sw->cs);
                return E_OUTOFMEMORY;
            }
            memcpy(sw->windows[i].pidl, V_ARRAY(location)->pvData, len);

            LeaveCriticalSection(&sw->cs);
            return S_OK;
        }
    }

    LeaveCriticalSection(&sw->cs);
    return E_INVALIDARG;
}

static HRESULT WINAPI shellwindows_OnActivated(IShellWindows *iface, LONG cookie, VARIANT_BOOL active)
{
    FIXME("0x%lx 0x%x\n", cookie, active);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_FindWindowSW(IShellWindows *iface, VARIANT *location,
        VARIANT *root, int class, LONG *hwnd, int options, IDispatch **disp)
{
    struct shellwindows *sw = impl_from_IShellWindows(iface);
    unsigned int i;

    TRACE("iface %p, location %p, root %p, class %#x, hwnd %p, options %#x, disp %p.\n",
            iface, location, root, class, hwnd, options, disp);

    if (class == SWC_DESKTOP)
    {
        *hwnd = (LONG)(LONG_PTR)GetDesktopWindow();
        if (options & SWFO_NEEDDISPATCH)
        {
            *disp = (IDispatch *)&desktopshellbrowserwindow.IWebBrowser2_iface;
            IDispatch_AddRef(*disp);
        }
        return S_OK;
    }

    if (options)
        FIXME("Ignoring options %#x.\n", options);

    if (V_VT(location) != (VT_ARRAY | VT_UI1))
    {
        FIXME("Unexpected variant type %s.\n", debugstr_vt(V_VT(location)));
        return E_NOTIMPL;
    }

    EnterCriticalSection(&sw->cs);

    for (i = 0; i < sw->count; ++i)
    {
        if (sw->windows[i].class == class && ILIsEqual(V_ARRAY(location)->pvData, sw->windows[i].pidl))
        {
            *hwnd = sw->windows[i].hwnd;
            LeaveCriticalSection(&sw->cs);
            return S_OK;
        }
    }

    LeaveCriticalSection(&sw->cs);
    return S_FALSE;
}

static HRESULT WINAPI shellwindows_OnCreated(IShellWindows *iface, LONG cookie, IUnknown *punk)
{
    FIXME("0x%lx %p\n", cookie, punk);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_ProcessAttachDetach(IShellWindows *iface, VARIANT_BOOL attach)
{
    FIXME("0x%x\n", attach);
    return E_NOTIMPL;
}

static const IShellWindowsVtbl shellwindowsvtbl =
{
    shellwindows_QueryInterface,
    shellwindows_AddRef,
    shellwindows_Release,
    shellwindows_GetTypeInfoCount,
    shellwindows_GetTypeInfo,
    shellwindows_GetIDsOfNames,
    shellwindows_Invoke,
    shellwindows_get_Count,
    shellwindows_Item,
    shellwindows__NewEnum,
    shellwindows_Register,
    shellwindows_RegisterPending,
    shellwindows_Revoke,
    shellwindows_OnNavigate,
    shellwindows_OnActivated,
    shellwindows_FindWindowSW,
    shellwindows_OnCreated,
    shellwindows_ProcessAttachDetach
};

struct shellwindows_classfactory
{
    IClassFactory IClassFactory_iface;
    DWORD classreg;
};

static inline struct shellwindows_classfactory *impl_from_IClassFactory(IClassFactory *iface)
{
    return CONTAINING_RECORD(iface, struct shellwindows_classfactory, IClassFactory_iface);
}

static HRESULT WINAPI swclassfactory_QueryInterface(IClassFactory *iface, REFIID riid, void **ppvObject)
{
    struct shellwindows_classfactory *This = impl_from_IClassFactory(iface);

    TRACE("%s %p\n", debugstr_guid(riid), ppvObject);

    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IClassFactory))
    {
        *ppvObject = &This->IClassFactory_iface;
    }
    else
    {
        WARN("Unsupported interface %s\n", debugstr_guid(riid));
        *ppvObject = NULL;
    }

    if (*ppvObject)
    {
        IUnknown_AddRef((IUnknown*)*ppvObject);
        return S_OK;
    }

    return E_NOINTERFACE;
}

static ULONG WINAPI swclassfactory_AddRef(IClassFactory *iface)
{
    return 2;
}

static ULONG WINAPI swclassfactory_Release(IClassFactory *iface)
{
    return 1;
}

static HRESULT WINAPI swclassfactory_CreateInstance(IClassFactory *iface,
    IUnknown *pUnkOuter, REFIID riid, void **ppvObject)
{
    TRACE("%p %s %p\n", pUnkOuter, debugstr_guid(riid), ppvObject);
    return IShellWindows_QueryInterface(&shellwindows.IShellWindows_iface, riid, ppvObject);
}

static HRESULT WINAPI swclassfactory_LockServer(IClassFactory *iface, BOOL lock)
{
    TRACE("%u\n", lock);
    return E_NOTIMPL;
}

static const IClassFactoryVtbl swclassfactoryvtbl =
{
    swclassfactory_QueryInterface,
    swclassfactory_AddRef,
    swclassfactory_Release,
    swclassfactory_CreateInstance,
    swclassfactory_LockServer
};

static struct shellwindows_classfactory shellwindows_classfactory = { { &swclassfactoryvtbl } };

static HRESULT WINAPI webbrowser_QueryInterface(IWebBrowser2 *iface, REFIID riid, void **ppv)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);

    *ppv = NULL;

    if (IsEqualGUID(&IID_IWebBrowser2, riid) ||
        IsEqualGUID(&IID_IWebBrowserApp, riid) ||
        IsEqualGUID(&IID_IWebBrowser, riid) ||
        IsEqualGUID(&IID_IDispatch, riid) ||
        IsEqualGUID(&IID_IUnknown, riid))
    {
        *ppv = &This->IWebBrowser2_iface;
    }
    else if (IsEqualGUID(&IID_IServiceProvider, riid))
    {
        *ppv = &This->IServiceProvider_iface;
    }

    if (*ppv)
    {
        IUnknown_AddRef((IUnknown*)*ppv);
        return S_OK;
    }

    FIXME("(%p)->(%s %p) interface not supported\n", This, debugstr_guid(riid), ppv);
    return E_NOINTERFACE;
}

static ULONG WINAPI webbrowser_AddRef(IWebBrowser2 *iface)
{
    return 2;
}

static ULONG WINAPI webbrowser_Release(IWebBrowser2 *iface)
{
    return 1;
}

/* IDispatch methods */
static HRESULT WINAPI webbrowser_GetTypeInfoCount(IWebBrowser2 *iface, UINT *pctinfo)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    TRACE("(%p)->(%p)\n", This, pctinfo);
    *pctinfo = 1;
    return S_OK;
}

static HRESULT WINAPI webbrowser_GetTypeInfo(IWebBrowser2 *iface, UINT iTInfo, LCID lcid,
                                     LPTYPEINFO *ppTInfo)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    TRACE("(%p)->(%d %ld %p)\n", This, iTInfo, lcid, ppTInfo);
    return get_typeinfo(IWebBrowser2_tid, ppTInfo);
}

static HRESULT WINAPI webbrowser_GetIDsOfNames(IWebBrowser2 *iface, REFIID riid,
                                       LPOLESTR *rgszNames, UINT cNames,
                                       LCID lcid, DISPID *rgDispId)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    ITypeInfo *typeinfo;
    HRESULT hr;

    TRACE("(%p)->(%s %p %d %ld %p)\n", This, debugstr_guid(riid), rgszNames, cNames,
          lcid, rgDispId);

    if(!rgszNames || cNames == 0 || !rgDispId)
        return E_INVALIDARG;

    hr = get_typeinfo(IWebBrowser2_tid, &typeinfo);
    if (SUCCEEDED(hr))
    {
        hr = ITypeInfo_GetIDsOfNames(typeinfo, rgszNames, cNames, rgDispId);
        ITypeInfo_Release(typeinfo);
    }

    return hr;
}

static HRESULT WINAPI webbrowser_Invoke(IWebBrowser2 *iface, DISPID dispIdMember,
                                REFIID riid, LCID lcid, WORD wFlags,
                                DISPPARAMS *pDispParams, VARIANT *pVarResult,
                                EXCEPINFO *pExcepInfo, UINT *puArgErr)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    ITypeInfo *typeinfo;
    HRESULT hr;

    TRACE("(%p)->(%ld %s %ld %08x %p %p %p %p)\n", This, dispIdMember, debugstr_guid(riid),
            lcid, wFlags, pDispParams, pVarResult, pExcepInfo, puArgErr);

    hr = get_typeinfo(IWebBrowser2_tid, &typeinfo);
    if (SUCCEEDED(hr))
    {
        hr = ITypeInfo_Invoke(typeinfo, &This->IWebBrowser2_iface, dispIdMember, wFlags,
                pDispParams, pVarResult, pExcepInfo, puArgErr);
        ITypeInfo_Release(typeinfo);
    }

    return hr;
}

/* IWebBrowser methods */
static HRESULT WINAPI webbrowser_GoBack(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_GoForward(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_GoHome(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_GoSearch(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Navigate(IWebBrowser2 *iface, BSTR szUrl,
                                  VARIANT *Flags, VARIANT *TargetFrameName,
                                  VARIANT *PostData, VARIANT *Headers)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s %s %s %s): stub\n", This, debugstr_w(szUrl), debugstr_variant(Flags),
          debugstr_variant(TargetFrameName), debugstr_variant(PostData),
          debugstr_variant(Headers));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Refresh(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Refresh2(IWebBrowser2 *iface, VARIANT *Level)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s): stub\n", This, debugstr_variant(Level));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Stop(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Application(IWebBrowser2 *iface, IDispatch **ppDisp)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);

    TRACE("(%p)->(%p)\n", This, ppDisp);

    *ppDisp = (IDispatch*)iface;
    IDispatch_AddRef(*ppDisp);

    return S_OK;
}

static HRESULT WINAPI webbrowser_get_Parent(IWebBrowser2 *iface, IDispatch **ppDisp)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, ppDisp);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Container(IWebBrowser2 *iface, IDispatch **ppDisp)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, ppDisp);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Document(IWebBrowser2 *iface, IDispatch **ppDisp)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, ppDisp);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_TopLevelContainer(IWebBrowser2 *iface, VARIANT_BOOL *pBool)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pBool);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Type(IWebBrowser2 *iface, BSTR *Type)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Type);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Left(IWebBrowser2 *iface, LONG *pl)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pl);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Left(IWebBrowser2 *iface, LONG Left)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%ld)\n", This, Left);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Top(IWebBrowser2 *iface, LONG *pl)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pl);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Top(IWebBrowser2 *iface, LONG Top)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%ld)\n", This, Top);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Width(IWebBrowser2 *iface, LONG *pl)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pl);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Width(IWebBrowser2 *iface, LONG Width)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%ld)\n", This, Width);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Height(IWebBrowser2 *iface, LONG *pl)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pl);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Height(IWebBrowser2 *iface, LONG Height)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%ld)\n", This, Height);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_LocationName(IWebBrowser2 *iface, BSTR *LocationName)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, LocationName);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_LocationURL(IWebBrowser2 *iface, BSTR *LocationURL)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, LocationURL);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Busy(IWebBrowser2 *iface, VARIANT_BOOL *pBool)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pBool);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Quit(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_ClientToWindow(IWebBrowser2 *iface, int *pcx, int *pcy)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p %p)\n", This, pcx, pcy);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_PutProperty(IWebBrowser2 *iface, BSTR szProperty, VARIANT vtValue)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s)\n", This, debugstr_w(szProperty), debugstr_variant(&vtValue));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_GetProperty(IWebBrowser2 *iface, BSTR szProperty, VARIANT *pvtValue)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s)\n", This, debugstr_w(szProperty), debugstr_variant(pvtValue));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Name(IWebBrowser2 *iface, BSTR *Name)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Name);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_HWND(IWebBrowser2 *iface, SHANDLE_PTR *pHWND)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pHWND);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_FullName(IWebBrowser2 *iface, BSTR *FullName)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, FullName);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Path(IWebBrowser2 *iface, BSTR *Path)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Path);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Visible(IWebBrowser2 *iface, VARIANT_BOOL *pBool)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pBool);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Visible(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_StatusBar(IWebBrowser2 *iface, VARIANT_BOOL *pBool)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pBool);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_StatusBar(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_StatusText(IWebBrowser2 *iface, BSTR *StatusText)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, StatusText);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_StatusText(IWebBrowser2 *iface, BSTR StatusText)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s)\n", This, debugstr_w(StatusText));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_ToolBar(IWebBrowser2 *iface, int *Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_ToolBar(IWebBrowser2 *iface, int Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_MenuBar(IWebBrowser2 *iface, VARIANT_BOOL *Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_MenuBar(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_FullScreen(IWebBrowser2 *iface, VARIANT_BOOL *pbFullScreen)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbFullScreen);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_FullScreen(IWebBrowser2 *iface, VARIANT_BOOL bFullScreen)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bFullScreen);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Navigate2(IWebBrowser2 *iface, VARIANT *URL, VARIANT *Flags,
        VARIANT *TargetFrameName, VARIANT *PostData, VARIANT *Headers)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s %s %s %s)\n", This, debugstr_variant(URL), debugstr_variant(Flags),
          debugstr_variant(TargetFrameName), debugstr_variant(PostData), debugstr_variant(Headers));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_QueryStatusWB(IWebBrowser2 *iface, OLECMDID cmdID, OLECMDF *pcmdf)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%d %p)\n", This, cmdID, pcmdf);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_ExecWB(IWebBrowser2 *iface, OLECMDID cmdID,
        OLECMDEXECOPT cmdexecopt, VARIANT *pvaIn, VARIANT *pvaOut)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%d %d %s %p)\n", This, cmdID, cmdexecopt, debugstr_variant(pvaIn), pvaOut);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_ShowBrowserBar(IWebBrowser2 *iface, VARIANT *pvaClsid,
        VARIANT *pvarShow, VARIANT *pvarSize)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s %s)\n", This, debugstr_variant(pvaClsid), debugstr_variant(pvarShow),
          debugstr_variant(pvarSize));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_ReadyState(IWebBrowser2 *iface, READYSTATE *lpReadyState)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, lpReadyState);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Offline(IWebBrowser2 *iface, VARIANT_BOOL *pbOffline)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbOffline);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Offline(IWebBrowser2 *iface, VARIANT_BOOL bOffline)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bOffline);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Silent(IWebBrowser2 *iface, VARIANT_BOOL *pbSilent)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbSilent);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Silent(IWebBrowser2 *iface, VARIANT_BOOL bSilent)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bSilent);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_RegisterAsBrowser(IWebBrowser2 *iface,
        VARIANT_BOOL *pbRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_RegisterAsBrowser(IWebBrowser2 *iface,
        VARIANT_BOOL bRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_RegisterAsDropTarget(IWebBrowser2 *iface,
        VARIANT_BOOL *pbRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_RegisterAsDropTarget(IWebBrowser2 *iface,
        VARIANT_BOOL bRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_TheaterMode(IWebBrowser2 *iface, VARIANT_BOOL *pbRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_TheaterMode(IWebBrowser2 *iface, VARIANT_BOOL bRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    TRACE("(%p)->(%x)\n", This, bRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_AddressBar(IWebBrowser2 *iface, VARIANT_BOOL *Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_AddressBar(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Resizable(IWebBrowser2 *iface, VARIANT_BOOL *Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Resizable(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static const IWebBrowser2Vtbl webbrowser2vtbl =
{
    webbrowser_QueryInterface,
    webbrowser_AddRef,
    webbrowser_Release,
    webbrowser_GetTypeInfoCount,
    webbrowser_GetTypeInfo,
    webbrowser_GetIDsOfNames,
    webbrowser_Invoke,
    webbrowser_GoBack,
    webbrowser_GoForward,
    webbrowser_GoHome,
    webbrowser_GoSearch,
    webbrowser_Navigate,
    webbrowser_Refresh,
    webbrowser_Refresh2,
    webbrowser_Stop,
    webbrowser_get_Application,
    webbrowser_get_Parent,
    webbrowser_get_Container,
    webbrowser_get_Document,
    webbrowser_get_TopLevelContainer,
    webbrowser_get_Type,
    webbrowser_get_Left,
    webbrowser_put_Left,
    webbrowser_get_Top,
    webbrowser_put_Top,
    webbrowser_get_Width,
    webbrowser_put_Width,
    webbrowser_get_Height,
    webbrowser_put_Height,
    webbrowser_get_LocationName,
    webbrowser_get_LocationURL,
    webbrowser_get_Busy,
    webbrowser_Quit,
    webbrowser_ClientToWindow,
    webbrowser_PutProperty,
    webbrowser_GetProperty,
    webbrowser_get_Name,
    webbrowser_get_HWND,
    webbrowser_get_FullName,
    webbrowser_get_Path,
    webbrowser_get_Visible,
    webbrowser_put_Visible,
    webbrowser_get_StatusBar,
    webbrowser_put_StatusBar,
    webbrowser_get_StatusText,
    webbrowser_put_StatusText,
    webbrowser_get_ToolBar,
    webbrowser_put_ToolBar,
    webbrowser_get_MenuBar,
    webbrowser_put_MenuBar,
    webbrowser_get_FullScreen,
    webbrowser_put_FullScreen,
    webbrowser_Navigate2,
    webbrowser_QueryStatusWB,
    webbrowser_ExecWB,
    webbrowser_ShowBrowserBar,
    webbrowser_get_ReadyState,
    webbrowser_get_Offline,
    webbrowser_put_Offline,
    webbrowser_get_Silent,
    webbrowser_put_Silent,
    webbrowser_get_RegisterAsBrowser,
    webbrowser_put_RegisterAsBrowser,
    webbrowser_get_RegisterAsDropTarget,
    webbrowser_put_RegisterAsDropTarget,
    webbrowser_get_TheaterMode,
    webbrowser_put_TheaterMode,
    webbrowser_get_AddressBar,
    webbrowser_put_AddressBar,
    webbrowser_get_Resizable,
    webbrowser_put_Resizable
};

static HRESULT WINAPI serviceprovider_QueryInterface(IServiceProvider *iface, REFIID riid, void **ppv)
{
    struct shellbrowserwindow *This = impl_from_IServiceProvider(iface);
    return IWebBrowser2_QueryInterface(&This->IWebBrowser2_iface, riid, ppv);
}

static ULONG WINAPI serviceprovider_AddRef(IServiceProvider *iface)
{
    struct shellbrowserwindow *This = impl_from_IServiceProvider(iface);
    return IWebBrowser2_AddRef(&This->IWebBrowser2_iface);
}

static ULONG WINAPI serviceprovider_Release(IServiceProvider *iface)
{
    struct shellbrowserwindow *This = impl_from_IServiceProvider(iface);
    return IWebBrowser2_Release(&This->IWebBrowser2_iface);
}

static HRESULT WINAPI serviceprovider_QueryService(IServiceProvider *iface, REFGUID service,
    REFIID riid, void **ppv)
{
    struct shellbrowserwindow *This = impl_from_IServiceProvider(iface);

    TRACE("%s %s %p\n", debugstr_guid(service), debugstr_guid(riid), ppv);

    if (IsEqualGUID(service, &SID_STopLevelBrowser))
        return IShellBrowser_QueryInterface(&This->IShellBrowser_iface, riid, ppv);

    WARN("unknown service id %s\n", debugstr_guid(service));
    return E_NOTIMPL;
}

static const IServiceProviderVtbl serviceprovidervtbl =
{
    serviceprovider_QueryInterface,
    serviceprovider_AddRef,
    serviceprovider_Release,
    serviceprovider_QueryService
};

/* IShellBrowser */
static HRESULT WINAPI shellbrowser_QueryInterface(IShellBrowser *iface, REFIID riid, void **ppv)
{
    TRACE("%s %p\n", debugstr_guid(riid), ppv);

    *ppv = NULL;

    if (IsEqualGUID(&IID_IShellBrowser, riid) ||
        IsEqualGUID(&IID_IOleWindow, riid) ||
        IsEqualGUID(&IID_IUnknown, riid))
    {
        *ppv = iface;
    }

    if (*ppv)
    {
        IUnknown_AddRef((IUnknown*)*ppv);
        return S_OK;
    }

    return E_NOINTERFACE;
}

static ULONG WINAPI shellbrowser_AddRef(IShellBrowser *iface)
{
    struct shellbrowserwindow *This = impl_from_IShellBrowser(iface);
    return IWebBrowser2_AddRef(&This->IWebBrowser2_iface);
}

static ULONG WINAPI shellbrowser_Release(IShellBrowser *iface)
{
    struct shellbrowserwindow *This = impl_from_IShellBrowser(iface);
    return IWebBrowser2_Release(&This->IWebBrowser2_iface);
}

static HRESULT WINAPI shellbrowser_GetWindow(IShellBrowser *iface, HWND *phwnd)
{
    FIXME("%p\n", phwnd);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_ContextSensitiveHelp(IShellBrowser *iface, BOOL mode)
{
    FIXME("%d\n", mode);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_InsertMenusSB(IShellBrowser *iface, HMENU hmenuShared,
    OLEMENUGROUPWIDTHS *menuwidths)
{
    FIXME("%p %p\n", hmenuShared, menuwidths);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_SetMenuSB(IShellBrowser *iface, HMENU hmenuShared,
    HOLEMENU holemenuReserved, HWND hwndActiveObject)
{
    FIXME("%p %p %p\n", hmenuShared, holemenuReserved, hwndActiveObject);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_RemoveMenusSB(IShellBrowser *iface, HMENU hmenuShared)
{
    FIXME("%p\n", hmenuShared);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_SetStatusTextSB(IShellBrowser *iface, LPCOLESTR text)
{
    FIXME("%s\n", debugstr_w(text));
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_EnableModelessSB(IShellBrowser *iface, BOOL enable)
{
    FIXME("%d\n", enable);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_TranslateAcceleratorSB(IShellBrowser *iface, MSG *pmsg, WORD wID)
{
    FIXME("%p 0x%x\n", pmsg, wID);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_BrowseObject(IShellBrowser *iface, LPCITEMIDLIST pidl, UINT flags)
{
    FIXME("%p %x\n", pidl, flags);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_GetViewStateStream(IShellBrowser *iface, DWORD mode, IStream **stream)
{
    FIXME("0x%lx %p\n", mode, stream);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_GetControlWindow(IShellBrowser *iface, UINT id, HWND *phwnd)
{
    FIXME("%d %p\n", id, phwnd);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_SendControlMsg(IShellBrowser *iface, UINT id, UINT uMsg,
    WPARAM wParam, LPARAM lParam, LRESULT *pret)
{
    FIXME("%d %d %Ix %Ix %p\n", id, uMsg, wParam, lParam, pret);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_QueryActiveShellView(IShellBrowser *iface, IShellView **view)
{
    TRACE("%p\n", view);

    *view = desktopshellbrowserwindow.view;
    IShellView_AddRef(*view);
    return S_OK;
}

static HRESULT WINAPI shellbrowser_OnViewWindowActive(IShellBrowser *iface, IShellView *view)
{
    FIXME("%p\n", view);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_SetToolbarItems(IShellBrowser *iface, LPTBBUTTONSB buttons,
    UINT count, UINT flags)
{
    FIXME("%p %d 0x%x\n", buttons, count, flags);
    return E_NOTIMPL;
}

static const IShellBrowserVtbl shellbrowservtbl = {
    shellbrowser_QueryInterface,
    shellbrowser_AddRef,
    shellbrowser_Release,
    shellbrowser_GetWindow,
    shellbrowser_ContextSensitiveHelp,
    shellbrowser_InsertMenusSB,
    shellbrowser_SetMenuSB,
    shellbrowser_RemoveMenusSB,
    shellbrowser_SetStatusTextSB,
    shellbrowser_EnableModelessSB,
    shellbrowser_TranslateAcceleratorSB,
    shellbrowser_BrowseObject,
    shellbrowser_GetViewStateStream,
    shellbrowser_GetControlWindow,
    shellbrowser_SendControlMsg,
    shellbrowser_QueryActiveShellView,
    shellbrowser_OnViewWindowActive,
    shellbrowser_SetToolbarItems
};

static void desktopshellbrowserwindow_init(void)
{
    IShellFolder *folder;

    desktopshellbrowserwindow.IWebBrowser2_iface.lpVtbl = &webbrowser2vtbl;
    desktopshellbrowserwindow.IServiceProvider_iface.lpVtbl = &serviceprovidervtbl;
    desktopshellbrowserwindow.IShellBrowser_iface.lpVtbl = &shellbrowservtbl;

    if (FAILED(SHGetDesktopFolder(&folder)))
        return;

    IShellFolder_CreateViewObject(folder, NULL, &IID_IShellView, (void**)&desktopshellbrowserwindow.view);
}

static void shellwindows_init(void)
{
    HRESULT hr;

    CoInitialize(NULL);

    shellwindows.IShellWindows_iface.lpVtbl = &shellwindowsvtbl;
    InitializeCriticalSectionEx(&shellwindows.cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO);
    shellwindows.cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": shellwindows.cs");

    hr = CoRegisterClassObject(&CLSID_ShellWindows,
        (IUnknown*)&shellwindows_classfactory.IClassFactory_iface,
        CLSCTX_LOCAL_SERVER,
        REGCLS_MULTIPLEUSE,
        &shellwindows_classfactory.classreg);

    if (FAILED(hr))
        WARN("Failed to register ShellWindows object: %08lx\n", hr);
}


/* ==========================================================================
 * Merged from settings.c (kept in this file so no extra source files are needed)
 * ========================================================================== */
/*
 * Persistent settings for the taskbar, start panel and window theme.
 *
 * Everything lives under HKCU\Software\Wine\Explorer\Taskbar, next to the
 * desktop settings that desktop.c already keeps under Software\Wine\Explorer.
 *
 */
#define KEY_TASKBAR  L"Software\\Wine\\Explorer\\Taskbar"
#define KEY_PINNED   L"Software\\Wine\\Explorer\\Taskbar\\Pinned"
#define KEY_TILES    L"Software\\Wine\\Explorer\\Taskbar\\Tiles"
#define KEY_LINKS    L"Software\\Wine\\Explorer\\Taskbar\\Links"

#define WIN10_ACCENT RGB(0,120,215)

struct tb_settings tb_cfg;

static BOOL pins_initialized;
static BOOL tiles_initialized;
static BOOL links_initialized;

/* set when the previous explorer start never reached "everything is up" */
BOOL tb_safe_mode;

/* ------------------------------------------------------------------ */
/* helpers                                                              */
/* ------------------------------------------------------------------ */

static int clamp_int( int value, int lo, int hi )
{
    return value < lo ? lo : (value > hi ? hi : value);
}

static BOOL read_dword( HKEY key, const WCHAR *name, DWORD *value )
{
    DWORD type, size = sizeof(*value);

    if (RegQueryValueExW( key, name, NULL, &type, (BYTE *)value, &size )) return FALSE;
    return type == REG_DWORD;
}

static void read_int( HKEY key, const WCHAR *name, int *dest, int lo, int hi )
{
    DWORD v;
    if (read_dword( key, name, &v )) *dest = clamp_int( (int)v, lo, hi );
}

static void read_bool( HKEY key, const WCHAR *name, BOOL *dest )
{
    DWORD v;
    if (read_dword( key, name, &v )) *dest = (v != 0);
}

static void read_color( HKEY key, const WCHAR *name, COLORREF *dest )
{
    DWORD v;
    if (read_dword( key, name, &v )) *dest = (COLORREF)(v & 0x00ffffff);
}

static void write_dword( HKEY key, const WCHAR *name, DWORD value )
{
    RegSetValueExW( key, name, 0, REG_DWORD, (const BYTE *)&value, sizeof(value) );
}

static void write_string( HKEY key, const WCHAR *name, const WCHAR *str )
{
    RegSetValueExW( key, name, 0, REG_SZ, (const BYTE *)str, (lstrlenW( str ) + 1) * sizeof(WCHAR) );
}

BOOL tb_is_horizontal(void)
{
    return tb_cfg.edge == TB_EDGE_BOTTOM || tb_cfg.edge == TB_EDGE_TOP;
}

/* ------------------------------------------------------------------ */
/* defaults                                                             */
/* ------------------------------------------------------------------ */

static void default_pins(void)
{
    WCHAR self[MAX_PATH];

    tb_cfg.pin_count = 0;
    if (GetModuleFileNameW( NULL, self, ARRAY_SIZE(self) ))
    {
        lstrcpynW( tb_cfg.pins[0], self, MAX_PATH );
        tb_cfg.pin_count = 1;
    }
}

static BOOL add_default_tile( const WCHAR *path, int shape, int level )
{
    WCHAR full[MAX_PATH];
    struct tb_tile *t;

    if (tb_cfg.tile_count >= TB_MAX_TILES) return FALSE;
    if (!ExpandEnvironmentStringsW( path, full, ARRAY_SIZE(full) )) return FALSE;
    if (GetFileAttributesW( full ) == INVALID_FILE_ATTRIBUTES) return FALSE;

    t = &tb_cfg.tiles[tb_cfg.tile_count++];
    memset( t, 0, sizeof(*t) );
    lstrcpynW( t->path, full, MAX_PATH );
    t->shape = shape;
    t->level = level;
    return TRUE;
}

static void default_tiles(void)
{
    WCHAR self[MAX_PATH];

    tb_cfg.tile_count = 0;
    if (GetModuleFileNameW( NULL, self, ARRAY_SIZE(self) ))
    {
        memset( &tb_cfg.tiles[0], 0, sizeof(tb_cfg.tiles[0]) );
        lstrcpynW( tb_cfg.tiles[0].path, self, MAX_PATH );
        tb_cfg.tiles[0].shape = TILE_HRECT;
        tb_cfg.tiles[0].level = 3;
        tb_cfg.tile_count = 1;
    }
    add_default_tile( L"%SystemRoot%\\system32\\control.exe",  TILE_SQUARE, 4 );
    add_default_tile( L"%SystemRoot%\\system32\\notepad.exe",  TILE_SQUARE, 4 );
    add_default_tile( L"%SystemRoot%\\system32\\cmd.exe",      TILE_SQUARE, 4 );
    add_default_tile( L"%SystemRoot%\\system32\\regedit.exe",  TILE_SQUARE, 4 );
    add_default_tile( L"%SystemRoot%\\system32\\winecfg.exe",  TILE_SQUARE, 4 );
    add_default_tile( L"%SystemRoot%\\system32\\taskmgr.exe",  TILE_SQUARE, 4 );
}

static void default_links(void)
{
    static const WCHAR *const names[] = { L"@computer", L"@documents", L"@pictures", L"@downloads", L"@desktop",
                                          L"@control", L"@settings" };
    unsigned int i;

    tb_cfg.link_count = 0;
    for (i = 0; i < ARRAY_SIZE(names); i++) lstrcpyW( tb_cfg.links[tb_cfg.link_count++], names[i] );
}

void tb_settings_defaults(void)
{
    memset( &tb_cfg, 0, sizeof(tb_cfg) );

    tb_cfg.edge                 = TB_EDGE_BOTTOM;
    tb_cfg.thickness            = 40;
    tb_cfg.length_pct           = 100;
    tb_cfg.placement            = TB_ALIGN_CENTER;
    tb_cfg.item_align           = TB_ALIGN_START;

    tb_cfg.always_on_top        = TRUE;
    tb_cfg.autohide             = FALSE;
    tb_cfg.autohide_delay       = 2;
    tb_cfg.reveal_enabled       = FALSE;
    tb_cfg.reveal_auto          = TRUE;
    tb_cfg.reveal_thickness     = 3;
    tb_cfg.reveal_length_pct    = 30;
    tb_cfg.reveal_align         = TB_ALIGN_CENTER;
    tb_cfg.reveal_color         = WIN10_ACCENT;

    tb_cfg.show_titles          = TRUE;
    tb_cfg.show_clock           = TRUE;
    tb_cfg.show_date            = TRUE;
    tb_cfg.show_desktop_btn     = TRUE;
    tb_cfg.show_notif_btn       = TRUE;
    tb_cfg.show_tray            = TRUE;
    tb_cfg.separator            = 1;

    tb_cfg.style                = TB_STYLE_DARK;
    tb_cfg.custom_color         = FALSE;
    tb_cfg.color                = RGB(32,32,32);
    tb_cfg.transparency         = 0;
    tb_cfg.glass                = FALSE;
    tb_cfg.glass_blur           = 6;
    tb_cfg.show_behind          = FALSE;
    tb_cfg.accent               = WIN10_ACCENT;
    tb_cfg.indicator_mode       = TB_IND_CUSTOM;
    tb_cfg.indicator_color      = WIN10_ACCENT;
    tb_cfg.indicator_thickness  = 3;
    tb_cfg.indicator_length_pct = 100;
    tb_cfg.icon_scale           = 100;
    tb_cfg.icon_shape           = 0;
    tb_cfg.text_weight          = 400;
    tb_cfg.bar_float            = FALSE;
    tb_cfg.bar_margin           = 40;
    tb_cfg.bar_gap              = 8;
    tb_cfg.tile_w_adj           = 100;
    tb_cfg.tile_lv              = 10;
    tb_cfg.sp_row_h             = 40;
    tb_cfg.sp_list_w            = 0;
    tb_cfg.sp_rail_w            = 48;
    tb_cfg.bar_bg_mode          = 0;
    tb_cfg.bar_bg_alpha         = 70;
    tb_cfg.bar_bg_dy            = 0;
    tb_cfg.tile_h_adj           = 100;

    tb_cfg.start_image[0]       = 0;

    tb_cfg.clock_zone           = TB_CLOCK_INDIA;
    tb_cfg.clock_offset_min     = 330;
    tb_cfg.clock_24h            = FALSE;
    tb_cfg.clock_seconds        = FALSE;
    tb_cfg.date_format          = 0;

    tb_cfg.classic_start        = FALSE;

    tb_cfg.sp_layout            = SP_LIST_LEFT;
    tb_cfg.sp_list_mode         = SP_VIEW_LIST;
    tb_cfg.sp_pane_mode         = SP_PANE_TILES;
    tb_cfg.sp_list_collapsed    = FALSE;
    tb_cfg.sp_tiles_collapsed   = FALSE;
    tb_cfg.sp_random_colors     = FALSE;
    tb_cfg.sp_seed              = 1;
    tb_cfg.sp_power_pos         = SP_POWER_LEFT;
    tb_cfg.sp_power_attach      = FALSE;
    tb_cfg.sp_show_user         = TRUE;
    tb_cfg.sp_glass             = TRUE;
    tb_cfg.sp_transparency      = 40;
    tb_cfg.sp_use_color         = FALSE;
    tb_cfg.sp_color             = RGB(32,32,40);
    tb_cfg.sp_bg_image[0]       = 0;
    tb_cfg.sp_bg_alpha          = 60;
    tb_cfg.sp_user_size         = 48;
    tb_cfg.sp_user_shape        = SP_SHAPE_CIRCLE;
    tb_cfg.sp_user_name_size    = 14;
    tb_cfg.sp_user_name[0]      = 0;
    tb_cfg.sp_user_image[0]     = 0;

    tb_cfg.desk_icon_size       = 0;
    tb_cfg.desk_snap            = TRUE;
    tb_cfg.wall_style           = 0;
    tb_cfg.wallpaper[0]         = 0;
    tb_cfg.window_theme         = TB_WINTHEME_OFF;

    default_pins();
    default_tiles();
    default_links();
}

/* ------------------------------------------------------------------ */
/* load                                                                 */
/* ------------------------------------------------------------------ */

/* reads "0","1",... REG_SZ values from a key; returns the number found */
static int read_string_list( HKEY key, WCHAR (*out)[MAX_PATH], int max )
{
    int i, count = 0;
    WCHAR name[16];
    DWORD size, type;

    for (i = 0; i < max; i++)
    {
        wsprintfW( name, L"%d", i );
        size = sizeof(out[count]);
        if (RegQueryValueExW( key, name, NULL, &type, (BYTE *)out[count], &size )) continue;
        if (type != REG_SZ || !out[count][0]) continue;
        out[count][MAX_PATH - 1] = 0;
        count++;
    }
    return count;
}

/* The risky options (anything that draws through new code paths or changes
 * system-wide colours) are switched off, so a bad combination can never lock
 * you in a crash loop. The bar position and the pins are kept. */
static void apply_safe_mode(void)
{
    WARN( "previous explorer start did not finish: using safe settings\n" );
    tb_safe_mode = TRUE;
    tb_cfg.glass          = FALSE;
    tb_cfg.sp_glass       = FALSE;
    tb_cfg.show_behind    = FALSE;
    tb_cfg.transparency   = 0;
    tb_cfg.window_theme   = TB_WINTHEME_OFF;
    tb_cfg.classic_start  = TRUE;
    tb_cfg.start_image[0] = 0;
    tb_cfg.autohide       = FALSE;
    tb_cfg.length_pct     = 100;
    tb_cfg.thickness      = 40;
    tb_cfg.edge           = TB_EDGE_BOTTOM;
    tb_settings_save();
}

void tb_settings_load(void)
{
    HKEY key;
    DWORD size, type;
    BOOL crashed = FALSE;

    tb_settings_defaults();
    pins_initialized = tiles_initialized = links_initialized = FALSE;

    if (RegOpenKeyExW( HKEY_CURRENT_USER, KEY_TASKBAR, 0, KEY_READ, &key )) return;

    read_int( key, L"Edge",               &tb_cfg.edge, 0, 3 );
    read_int( key, L"Thickness",          &tb_cfg.thickness, 24, 128 );
    read_int( key, L"LengthPercent",      &tb_cfg.length_pct, 30, 100 );
    read_int( key, L"Placement",          &tb_cfg.placement, 0, 2 );
    read_int( key, L"ItemAlign",          &tb_cfg.item_align, 0, 2 );

    read_bool( key, L"AlwaysOnTop",       &tb_cfg.always_on_top );
    read_bool( key, L"AutoHide",          &tb_cfg.autohide );
    read_int( key, L"AutoHideDelay",      &tb_cfg.autohide_delay, 0, 30 );
    read_bool( key, L"RevealEnabled",     &tb_cfg.reveal_enabled );
    read_bool( key, L"RevealAuto",        &tb_cfg.reveal_auto );
    read_int( key, L"RevealThickness",    &tb_cfg.reveal_thickness, 1, 12 );
    read_int( key, L"RevealLengthPercent",&tb_cfg.reveal_length_pct, 5, 100 );
    read_int( key, L"RevealAlign",        &tb_cfg.reveal_align, 0, 2 );
    read_color( key, L"RevealColor",      &tb_cfg.reveal_color );

    read_bool( key, L"ShowTitles",        &tb_cfg.show_titles );
    read_bool( key, L"ShowClock",         &tb_cfg.show_clock );
    read_bool( key, L"ShowDate",          &tb_cfg.show_date );
    read_bool( key, L"ShowDesktopButton", &tb_cfg.show_desktop_btn );
    read_bool( key, L"ShowActionCenter",  &tb_cfg.show_notif_btn );
    read_bool( key, L"ShowTray",          &tb_cfg.show_tray );
    read_int( key, L"Separator",          &tb_cfg.separator, 0, 3 );

    read_int( key, L"Style",              &tb_cfg.style, 0, 3 );
    read_bool( key, L"CustomColorOn",     &tb_cfg.custom_color );
    read_color( key, L"Color",            &tb_cfg.color );
    read_int( key, L"Transparency",       &tb_cfg.transparency, 0, 90 );
    read_bool( key, L"Glass",             &tb_cfg.glass );
    read_int( key, L"GlassBlur",          &tb_cfg.glass_blur, 1, 12 );
    read_bool( key, L"ShowBehind",        &tb_cfg.show_behind );
    read_color( key, L"Accent",           &tb_cfg.accent );
    read_int( key, L"IndicatorMode",      &tb_cfg.indicator_mode, 0, 2 );
    read_color( key, L"IndicatorColor",   &tb_cfg.indicator_color );
    read_int( key, L"IndicatorThickness", &tb_cfg.indicator_thickness, 1, 60 );
    read_int( key, L"IconScale",          &tb_cfg.icon_scale, 50, 130 );
    read_int( key, L"IconShape",          &tb_cfg.icon_shape, 0, 3 );
    read_int( key, L"TextWeight",         &tb_cfg.text_weight, 300, 900 );
    { int f = tb_cfg.bar_float; read_int( key, L"BarFloat", &f, 0, 1 ); tb_cfg.bar_float = f != 0; }
    read_int( key, L"BarMargin",          &tb_cfg.bar_margin, 0, 300 );
    read_int( key, L"BarGap",             &tb_cfg.bar_gap, 0, 60 );
    read_int( key, L"TileWidthAdj",       &tb_cfg.tile_w_adj, 50, 200 );
    read_int( key, L"TileLevel",          &tb_cfg.tile_lv, 1, 20 );
    read_int( key, L"SpRowHeight",        &tb_cfg.sp_row_h, 24, 72 );
    read_int( key, L"SpListWidth",        &tb_cfg.sp_list_w, 0, 520 );
    read_int( key, L"SpRailWidth",        &tb_cfg.sp_rail_w, 32, 96 );
    read_int( key, L"BarBgMode",          &tb_cfg.bar_bg_mode, 0, 3 );
    read_int( key, L"BarBgAlpha",         &tb_cfg.bar_bg_alpha, 0, 100 );
    read_int( key, L"BarBgDy",            &tb_cfg.bar_bg_dy, -200, 200 );
    {
        DWORD type, size = sizeof(tb_cfg.bar_bg_image) - sizeof(WCHAR);

        if (!RegQueryValueExW( key, L"BarBgImage", NULL, &type, (BYTE *)tb_cfg.bar_bg_image, &size ) && type == REG_SZ)
            tb_cfg.bar_bg_image[size / sizeof(WCHAR)] = 0;
        else tb_cfg.bar_bg_image[0] = 0;
    }
    read_int( key, L"TileHeightAdj",      &tb_cfg.tile_h_adj, 50, 200 );
    read_int( key, L"IndicatorLength",    &tb_cfg.indicator_length_pct, 10, 100 );

    size = sizeof(tb_cfg.start_image) - sizeof(WCHAR);
    if (!RegQueryValueExW( key, L"StartImage", NULL, &type, (BYTE *)tb_cfg.start_image, &size ) &&
        type == REG_SZ)
        tb_cfg.start_image[size / sizeof(WCHAR)] = 0;
    else
        tb_cfg.start_image[0] = 0;

    read_int( key, L"ClockZone",          &tb_cfg.clock_zone, 0, 3 );
    read_int( key, L"ClockOffsetMinutes", &tb_cfg.clock_offset_min, -720, 840 );
    read_bool( key, L"Clock24h",          &tb_cfg.clock_24h );
    read_bool( key, L"ClockSeconds",      &tb_cfg.clock_seconds );
    read_int( key, L"DateFormat",         &tb_cfg.date_format, 0, 4 );

    read_bool( key, L"ClassicStart",      &tb_cfg.classic_start );
    read_int( key, L"SpLayout",           &tb_cfg.sp_layout, 0, 3 );
    read_int( key, L"SpListMode",         &tb_cfg.sp_list_mode, 0, 6 );
    read_int( key, L"SpPaneMode",         &tb_cfg.sp_pane_mode, 0, 3 );
    read_bool( key, L"SpListCollapsed",   &tb_cfg.sp_list_collapsed );
    read_bool( key, L"SpTilesCollapsed",  &tb_cfg.sp_tiles_collapsed );
    read_bool( key, L"SpRandomColors",    &tb_cfg.sp_random_colors );
    { DWORD seed; if (read_dword( key, L"SpSeed", &seed )) tb_cfg.sp_seed = seed; }
    read_int( key, L"SpPowerPos",         &tb_cfg.sp_power_pos, 0, 3 );
    read_bool( key, L"SpPowerAttach",     &tb_cfg.sp_power_attach );
    read_bool( key, L"SpShowUser",        &tb_cfg.sp_show_user );
    read_bool( key, L"SpGlass",           &tb_cfg.sp_glass );
    read_int( key, L"SpTransparency",     &tb_cfg.sp_transparency, 0, 90 );
    {
        int i;
        WCHAR nm[24];

        for (i = 0; i < EL_COUNT; i++)
        {
            wsprintfW( nm, L"El%dDx", i ); read_int( key, nm, &tb_cfg.el_dx[i], -2000, 2000 );
            wsprintfW( nm, L"El%dDy", i ); read_int( key, nm, &tb_cfg.el_dy[i], -2000, 2000 );
            wsprintfW( nm, L"El%dDw", i ); read_int( key, nm, &tb_cfg.el_dw[i], -2000, 2000 );
            wsprintfW( nm, L"El%dDh", i ); read_int( key, nm, &tb_cfg.el_dh[i], -2000, 2000 );
        }
    }
    read_bool( key, L"SpUseColor",        &tb_cfg.sp_use_color );
    read_color( key, L"SpColor",          &tb_cfg.sp_color );
    read_int( key, L"SpBgAlpha",          &tb_cfg.sp_bg_alpha, 5, 100 );
    {
        DWORD type, size = sizeof(tb_cfg.sp_bg_image) - sizeof(WCHAR);

        if (!RegQueryValueExW( key, L"SpBgImage", NULL, &type, (BYTE *)tb_cfg.sp_bg_image, &size ) && type == REG_SZ)
            tb_cfg.sp_bg_image[size / sizeof(WCHAR)] = 0;
        else tb_cfg.sp_bg_image[0] = 0;
    }
    read_int( key, L"SpUserSize",         &tb_cfg.sp_user_size, 24, 128 );
    read_int( key, L"SpUserShape",        &tb_cfg.sp_user_shape, 0, 2 );
    read_int( key, L"SpUserNameSize",     &tb_cfg.sp_user_name_size, 10, 28 );
    read_int( key, L"DeskIconSize",       &tb_cfg.desk_icon_size, 0, 128 );
    read_bool( key, L"DeskSnap",          &tb_cfg.desk_snap );
    read_int( key, L"WallpaperStyle",     &tb_cfg.wall_style, 0, 4 );
    size = sizeof(tb_cfg.sp_user_name) - sizeof(WCHAR);
    if (!RegQueryValueExW( key, L"SpUserName", NULL, &type, (BYTE *)tb_cfg.sp_user_name, &size ) && type == REG_SZ)
        tb_cfg.sp_user_name[size / sizeof(WCHAR)] = 0;
    else tb_cfg.sp_user_name[0] = 0;
    size = sizeof(tb_cfg.sp_user_image) - sizeof(WCHAR);
    if (!RegQueryValueExW( key, L"SpUserImage", NULL, &type, (BYTE *)tb_cfg.sp_user_image, &size ) && type == REG_SZ)
        tb_cfg.sp_user_image[size / sizeof(WCHAR)] = 0;
    else tb_cfg.sp_user_image[0] = 0;
    size = sizeof(tb_cfg.wallpaper) - sizeof(WCHAR);
    if (!RegQueryValueExW( key, L"WallpaperPath", NULL, &type, (BYTE *)tb_cfg.wallpaper, &size ) && type == REG_SZ)
        tb_cfg.wallpaper[size / sizeof(WCHAR)] = 0;
    else tb_cfg.wallpaper[0] = 0;
    read_int( key, L"WindowTheme",        &tb_cfg.window_theme, 0, 3 );

    {
        DWORD v;
        if (read_dword( key, L"PinsInitialized", &v ) && v) pins_initialized = TRUE;
        if (read_dword( key, L"TilesInitialized", &v ) && v) tiles_initialized = TRUE;
        if (read_dword( key, L"LinksInitialized", &v ) && v) links_initialized = TRUE;
        if (read_dword( key, L"Booting", &v ) && v) crashed = TRUE;
    }
    RegCloseKey( key );

    if (pins_initialized)
    {
        tb_cfg.pin_count = 0;
        if (!RegOpenKeyExW( HKEY_CURRENT_USER, KEY_PINNED, 0, KEY_READ, &key ))
        {
            tb_cfg.pin_count = read_string_list( key, tb_cfg.pins, TB_MAX_PINS );
            RegCloseKey( key );
        }
    }

    if (tiles_initialized)
    {
        WCHAR (*tmp)[MAX_PATH + 16] = malloc( sizeof(WCHAR) * (MAX_PATH + 16) * TB_MAX_TILES );
        tb_cfg.tile_count = 0;
        if (tmp && !RegOpenKeyExW( HKEY_CURRENT_USER, KEY_TILES, 0, KEY_READ, &key ))
        {
            int i, n = 0;
            WCHAR name[16];

            for (i = 0; i < TB_MAX_TILES; i++)
            {
                DWORD sz = sizeof(tmp[0]), ty;

                wsprintfW( name, L"%d", i );
                if (RegQueryValueExW( key, name, NULL, &ty, (BYTE *)tmp[n], &sz ) || ty != REG_SZ) continue;
                tmp[n][MAX_PATH + 15] = 0;
                n++;
            }
            for (i = 0; i < n; i++)
            {
                struct tb_tile *t = &tb_cfg.tiles[tb_cfg.tile_count];
                const WCHAR *v = tmp[i], *second, *third;

                memset( t, 0, sizeof(*t) );
                if (v[0] >= '0' && v[0] <= '9' && v[1] == '|')           /* old format: "<0|1>|<path>" */
                {
                    t->shape = v[0] == '1' ? TILE_HRECT : TILE_SQUARE;
                    t->level = v[0] == '1' ? 3 : 4;
                    lstrcpynW( t->path, v + 2, MAX_PATH );
                }
                else                                                     /* "<shape><level>|<colour or ->|<path>" */
                {
                    if (!(second = wcschr( v, '|' )) || !(third = wcschr( second + 1, '|' ))) continue;
                    t->shape = v[0] - '0';
                    t->level = v[1] - '0';
                    if (second[1] != '-')
                    {
                        t->has_color = TRUE;
                        t->color = (COLORREF)wcstoul( second + 1, NULL, 16 ) & 0x00ffffff;
                    }
                    lstrcpynW( t->path, third + 1, MAX_PATH );
                }
                if (t->shape < 0 || t->shape > TILE_HRECT) t->shape = TILE_SQUARE;
                t->level = clamp_int( t->level, 1, TILE_MAX_LEVEL( t->shape ));
                if (!t->path[0]) continue;
                tb_cfg.tile_count++;
            }
            RegCloseKey( key );
        }
        free( tmp );
    }

    if (links_initialized)
    {
        tb_cfg.link_count = 0;
        if (!RegOpenKeyExW( HKEY_CURRENT_USER, KEY_LINKS, 0, KEY_READ, &key ))
        {
            tb_cfg.link_count = read_string_list( key, tb_cfg.links, TB_MAX_LINKS );
            RegCloseKey( key );
        }
    }

    if (crashed) apply_safe_mode();
}

/* ------------------------------------------------------------------ */
/* save                                                                 */
/* ------------------------------------------------------------------ */

void tb_settings_save(void)
{
    HKEY key;

    if (RegCreateKeyExW( HKEY_CURRENT_USER, KEY_TASKBAR, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL ))
    {
        ERR( "failed to open/create the taskbar settings key\n" );
        return;
    }

    write_dword( key, L"Edge",               tb_cfg.edge );
    write_dword( key, L"Thickness",          tb_cfg.thickness );
    write_dword( key, L"LengthPercent",      tb_cfg.length_pct );
    write_dword( key, L"Placement",          tb_cfg.placement );
    write_dword( key, L"ItemAlign",          tb_cfg.item_align );

    write_dword( key, L"AlwaysOnTop",        tb_cfg.always_on_top );
    write_dword( key, L"AutoHide",           tb_cfg.autohide );
    write_dword( key, L"AutoHideDelay",      tb_cfg.autohide_delay );
    write_dword( key, L"RevealEnabled",      tb_cfg.reveal_enabled );
    write_dword( key, L"RevealAuto",         tb_cfg.reveal_auto );
    write_dword( key, L"RevealThickness",    tb_cfg.reveal_thickness );
    write_dword( key, L"RevealLengthPercent",tb_cfg.reveal_length_pct );
    write_dword( key, L"RevealAlign",        tb_cfg.reveal_align );
    write_dword( key, L"RevealColor",        tb_cfg.reveal_color );

    write_dword( key, L"ShowTitles",         tb_cfg.show_titles );
    write_dword( key, L"ShowClock",          tb_cfg.show_clock );
    write_dword( key, L"ShowDate",           tb_cfg.show_date );
    write_dword( key, L"ShowDesktopButton",  tb_cfg.show_desktop_btn );
    write_dword( key, L"ShowActionCenter",   tb_cfg.show_notif_btn );
    write_dword( key, L"ShowTray",           tb_cfg.show_tray );
    write_dword( key, L"Separator",          tb_cfg.separator );

    write_dword( key, L"Style",              tb_cfg.style );
    write_dword( key, L"CustomColorOn",      tb_cfg.custom_color );
    write_dword( key, L"Color",              tb_cfg.color );
    write_dword( key, L"Transparency",       tb_cfg.transparency );
    write_dword( key, L"Glass",              tb_cfg.glass );
    write_dword( key, L"GlassBlur",          tb_cfg.glass_blur );
    write_dword( key, L"ShowBehind",         tb_cfg.show_behind );
    write_dword( key, L"Accent",             tb_cfg.accent );
    write_dword( key, L"IndicatorMode",      tb_cfg.indicator_mode );
    write_dword( key, L"IndicatorColor",     tb_cfg.indicator_color );
    write_dword( key, L"IndicatorThickness", tb_cfg.indicator_thickness );
    write_dword( key, L"IndicatorLength",    tb_cfg.indicator_length_pct );
    write_dword( key, L"IconScale",          tb_cfg.icon_scale );
    write_dword( key, L"IconShape",          tb_cfg.icon_shape );
    write_dword( key, L"TextWeight",         tb_cfg.text_weight );
    write_dword( key, L"BarFloat",           tb_cfg.bar_float );
    write_dword( key, L"BarMargin",          tb_cfg.bar_margin );
    write_dword( key, L"BarGap",             tb_cfg.bar_gap );
    write_dword( key, L"TileWidthAdj",       tb_cfg.tile_w_adj );
    write_dword( key, L"TileLevel",          tb_cfg.tile_lv );
    write_dword( key, L"SpRowHeight",        tb_cfg.sp_row_h );
    write_dword( key, L"SpListWidth",        tb_cfg.sp_list_w );
    write_dword( key, L"SpRailWidth",        tb_cfg.sp_rail_w );
    write_dword( key, L"BarBgMode",          tb_cfg.bar_bg_mode );
    write_dword( key, L"BarBgAlpha",         tb_cfg.bar_bg_alpha );
    write_dword( key, L"BarBgDy",            tb_cfg.bar_bg_dy );
    write_string( key, L"BarBgImage",        tb_cfg.bar_bg_image );
    write_dword( key, L"TileHeightAdj",      tb_cfg.tile_h_adj );

    write_string( key, L"StartImage",        tb_cfg.start_image );

    write_dword( key, L"ClockZone",          tb_cfg.clock_zone );
    write_dword( key, L"ClockOffsetMinutes", (DWORD)tb_cfg.clock_offset_min );
    write_dword( key, L"Clock24h",           tb_cfg.clock_24h );
    write_dword( key, L"ClockSeconds",       tb_cfg.clock_seconds );
    write_dword( key, L"DateFormat",         tb_cfg.date_format );

    write_dword( key, L"ClassicStart",       tb_cfg.classic_start );
    write_dword( key, L"SpLayout",           tb_cfg.sp_layout );
    write_dword( key, L"SpListMode",         tb_cfg.sp_list_mode );
    write_dword( key, L"SpPaneMode",         tb_cfg.sp_pane_mode );
    write_dword( key, L"SpListCollapsed",    tb_cfg.sp_list_collapsed );
    write_dword( key, L"SpTilesCollapsed",   tb_cfg.sp_tiles_collapsed );
    write_dword( key, L"SpRandomColors",     tb_cfg.sp_random_colors );
    write_dword( key, L"SpSeed",             tb_cfg.sp_seed );
    write_dword( key, L"SpPowerPos",         tb_cfg.sp_power_pos );
    write_dword( key, L"SpPowerAttach",      tb_cfg.sp_power_attach );
    write_dword( key, L"SpShowUser",         tb_cfg.sp_show_user );
    write_dword( key, L"SpGlass",            tb_cfg.sp_glass );
    write_dword( key, L"SpTransparency",     tb_cfg.sp_transparency );
    {
        int i;
        WCHAR nm[24];

        for (i = 0; i < EL_COUNT; i++)
        {
            wsprintfW( nm, L"El%dDx", i ); write_dword( key, nm, tb_cfg.el_dx[i] );
            wsprintfW( nm, L"El%dDy", i ); write_dword( key, nm, tb_cfg.el_dy[i] );
            wsprintfW( nm, L"El%dDw", i ); write_dword( key, nm, tb_cfg.el_dw[i] );
            wsprintfW( nm, L"El%dDh", i ); write_dword( key, nm, tb_cfg.el_dh[i] );
        }
    }
    write_dword( key, L"SpUseColor",         tb_cfg.sp_use_color );
    write_dword( key, L"SpColor",            tb_cfg.sp_color );
    write_dword( key, L"SpBgAlpha",          tb_cfg.sp_bg_alpha );
    write_string( key, L"SpBgImage",         tb_cfg.sp_bg_image );
    write_dword( key, L"SpUserSize",         tb_cfg.sp_user_size );
    write_dword( key, L"SpUserShape",        tb_cfg.sp_user_shape );
    write_dword( key, L"SpUserNameSize",     tb_cfg.sp_user_name_size );
    write_string( key, L"SpUserName",        tb_cfg.sp_user_name );
    write_string( key, L"SpUserImage",       tb_cfg.sp_user_image );
    write_dword( key, L"DeskIconSize",       tb_cfg.desk_icon_size );
    write_dword( key, L"DeskSnap",           tb_cfg.desk_snap );
    write_dword( key, L"WallpaperStyle",     tb_cfg.wall_style );
    write_string( key, L"WallpaperPath",     tb_cfg.wallpaper );
    write_dword( key, L"LinksInitialized",   links_initialized );
    write_dword( key, L"WindowTheme",        tb_cfg.window_theme );

    write_dword( key, L"PinsInitialized",    pins_initialized );
    write_dword( key, L"TilesInitialized",   tiles_initialized );

    RegCloseKey( key );
}

void tb_pins_save(void)
{
    HKEY key;
    WCHAR name[16];
    int i;

    pins_initialized = TRUE;
    RegDeleteKeyW( HKEY_CURRENT_USER, KEY_PINNED );
    if (!RegCreateKeyExW( HKEY_CURRENT_USER, KEY_PINNED, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL ))
    {
        for (i = 0; i < tb_cfg.pin_count; i++)
        {
            wsprintfW( name, L"%d", i );
            write_string( key, name, tb_cfg.pins[i] );
        }
        RegCloseKey( key );
    }
    tb_settings_save();   /* persists PinsInitialized */
}

void tb_tiles_save(void)
{
    HKEY key;
    WCHAR name[16];
    WCHAR *value;
    int i;

    tiles_initialized = TRUE;
    RegDeleteKeyW( HKEY_CURRENT_USER, KEY_TILES );
    if (!(value = malloc( (MAX_PATH + 24) * sizeof(WCHAR) ))) return;

    if (!RegCreateKeyExW( HKEY_CURRENT_USER, KEY_TILES, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL ))
    {
        for (i = 0; i < tb_cfg.tile_count; i++)
        {
            const struct tb_tile *t = &tb_cfg.tiles[i];

            wsprintfW( name, L"%d", i );
            if (t->has_color) wsprintfW( value, L"%d%d|%06X|", t->shape, t->level, (unsigned int)t->color );
            else wsprintfW( value, L"%d%d|-|", t->shape, t->level );
            lstrcpynW( value + lstrlenW( value ), t->path, MAX_PATH );
            write_string( key, name, value );
        }
        RegCloseKey( key );
    }
    free( value );
    tb_settings_save();
}

void tb_links_save(void)
{
    HKEY key;
    WCHAR name[16];
    int i;

    links_initialized = TRUE;
    RegDeleteKeyW( HKEY_CURRENT_USER, KEY_LINKS );
    if (!RegCreateKeyExW( HKEY_CURRENT_USER, KEY_LINKS, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL ))
    {
        for (i = 0; i < tb_cfg.link_count; i++)
        {
            wsprintfW( name, L"%d", i );
            write_string( key, name, tb_cfg.links[i] );
        }
        RegCloseKey( key );
    }
    tb_settings_save();
}

/* "Booting" stays 1 in the registry until the taskbar has been up for a few
 * seconds; if explorer dies before that, the next start uses safe settings. */
static void set_boot_flag( DWORD value )
{
    HKEY key;

    if (RegCreateKeyExW( HKEY_CURRENT_USER, KEY_TASKBAR, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL )) return;
    write_dword( key, L"Booting", value );
    RegCloseKey( key );
}

void tb_boot_begin(void) { set_boot_flag( 1 ); }
void tb_boot_ok(void)    { set_boot_flag( 0 ); }

void tb_settings_reset(void)
{
    tb_settings_defaults();
    pins_initialized = tiles_initialized = links_initialized = FALSE;
    tb_settings_save();
    tb_pins_save();
    tb_tiles_save();
    tb_links_save();
}

/* ------------------------------------------------------------------ */
/* backup / restore of all settings in one .eb file                     */
/* ------------------------------------------------------------------ */
/*
 * File layout (little endian): DWORD magic "EKB1", DWORD version, then records until EB_END:
 *   EB_KEY   wstr key                                       (key below HKEY_CURRENT_USER)
 *   EB_VALUE wstr key, wstr name, DWORD type, DWORD size, bytes
 *   EB_FILE  wstr path, DWORD size, bytes                   (picture / icon / desktop shortcut)
 * wstr = DWORD length in characters + UTF-16 characters (no terminator).
 * Saved: everything under Software\Wine\Explorer (taskbar, Start panel, tiles, pins, links, desktop icon
 * positions and pictures, custom icons, file manager), the wallpaper and colour settings of Control Panel,
 * the shortcuts on the desktop and every picture / icon file those settings point to.
 */

#define EB_MAGIC   0x31424b45
#define EB_MAXFILE (32u * 1024 * 1024)

enum { EB_END, EB_VALUE, EB_KEY, EB_FILE };

static const WCHAR *const eb_roots[] =
{
    L"Software\\Wine\\Explorer",
    L"Control Panel\\Desktop",
    L"Control Panel\\Colors",
};

struct eb_out
{
    HANDLE h;
    BOOL   ok;
    WCHAR **files;
    int    nfiles, cap;
};

static void eb_write( struct eb_out *o, const void *p, DWORD n )
{
    DWORD w;

    if (!o->ok || !n) return;
    if (!WriteFile( o->h, p, n, &w, NULL ) || w != n) o->ok = FALSE;
}

static void eb_w32( struct eb_out *o, DWORD v ) { eb_write( o, &v, sizeof(v) ); }

static void eb_wstr( struct eb_out *o, const WCHAR *s )
{
    DWORD n = lstrlenW( s );

    eb_w32( o, n );
    eb_write( o, s, n * sizeof(WCHAR) );
}

static BOOL eb_is_picture( const WCHAR *path )
{
    static const WCHAR *const ext[] = { L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".ico", L".dib" };
    const WCHAR *dot = wcsrchr( path, '.' );
    int i;

    if (!dot) return FALSE;
    for (i = 0; i < (int)ARRAY_SIZE(ext); i++) if (!lstrcmpiW( dot, ext[i] )) return TRUE;
    return FALSE;
}

static BOOL eb_is_abs_path( const WCHAR *p )
{
    return p[0] && p[1] == ':' && (p[2] == '\\' || p[2] == '/') && !wcsstr( p, L".." );
}

/* a registry string that names an existing picture (or ends with "|<picture>") is saved with the backup */
static void eb_note_file( struct eb_out *o, const WCHAR *value )
{
    const WCHAR *p = wcsrchr( value, '|' );
    WIN32_FILE_ATTRIBUTE_DATA fad;
    int i;

    p = p ? p + 1 : value;
    if (!eb_is_abs_path( p ) || !eb_is_picture( p )) return;
    if (!GetFileAttributesExW( p, GetFileExInfoStandard, &fad ) || (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return;
    if (fad.nFileSizeHigh || fad.nFileSizeLow > EB_MAXFILE) return;
    for (i = 0; i < o->nfiles; i++) if (!lstrcmpiW( o->files[i], p )) return;
    if (o->nfiles == o->cap)
    {
        int cap = o->cap ? o->cap * 2 : 32;
        WCHAR **tmp = realloc( o->files, cap * sizeof(*tmp) );
        if (!tmp) return;
        o->files = tmp;
        o->cap = cap;
    }
    if ((o->files[o->nfiles] = wcsdup( p ))) o->nfiles++;
}

static void eb_export_key( struct eb_out *o, const WCHAR *path, int depth )
{
    HKEY key;
    DWORD i, nsub, maxsub, nval, maxname, maxdata;
    WCHAR *name, *sub;
    BYTE *data;

    if (depth > 12 || RegOpenKeyExW( HKEY_CURRENT_USER, path, 0, KEY_READ, &key )) return;
    eb_w32( o, EB_KEY );
    eb_wstr( o, path );
    if (RegQueryInfoKeyW( key, NULL, NULL, NULL, &nsub, &maxsub, NULL, &nval, &maxname, &maxdata, NULL, NULL ))
    {
        RegCloseKey( key );
        return;
    }
    name = malloc( (maxname + 1) * sizeof(WCHAR) );
    data = malloc( maxdata + 2 * sizeof(WCHAR) );
    for (i = 0; name && data && i < nval; i++)
    {
        DWORD nl = maxname + 1, dl = maxdata, type;

        if (RegEnumValueW( key, i, name, &nl, NULL, &type, data, &dl )) continue;
        if (!lstrcmpiW( name, L"Booting" )) continue;            /* crash-guard flag: never restored */
        eb_w32( o, EB_VALUE );
        eb_wstr( o, path );
        eb_wstr( o, name );
        eb_w32( o, type );
        eb_w32( o, dl );
        eb_write( o, data, dl );
        if (type == REG_SZ || type == REG_EXPAND_SZ)
        {
            memset( data + dl, 0, 2 * sizeof(WCHAR) );
            eb_note_file( o, (const WCHAR *)data );
        }
    }
    free( name );
    free( data );

    sub = malloc( (maxsub + 1) * sizeof(WCHAR) );
    for (i = 0; sub && i < nsub; i++)
    {
        DWORD l = maxsub + 1;
        WCHAR *child;

        if (RegEnumKeyExW( key, i, sub, &l, NULL, NULL, NULL, NULL )) continue;
        if (!(child = malloc( (lstrlenW( path ) + l + 2) * sizeof(WCHAR) ))) continue;
        wsprintfW( child, L"%s\\%s", path, sub );
        eb_export_key( o, child, depth + 1 );
        free( child );
    }
    free( sub );
    RegCloseKey( key );
}

static void eb_write_file( struct eb_out *o, const WCHAR *stored_name, const WCHAR *real_path )
{
    HANDLE f = CreateFileW( real_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
    DWORD size, got = 0;
    BYTE *buf;

    if (f == INVALID_HANDLE_VALUE) return;
    size = GetFileSize( f, NULL );
    if (size == INVALID_FILE_SIZE || size > EB_MAXFILE || !(buf = malloc( size ? size : 1 ))) { CloseHandle( f ); return; }
    if (size && (!ReadFile( f, buf, size, &got, NULL ) || got != size)) { free( buf ); CloseHandle( f ); return; }
    CloseHandle( f );
    eb_w32( o, EB_FILE );
    eb_wstr( o, stored_name );
    eb_w32( o, size );
    eb_write( o, buf, size );
    free( buf );
}

static BOOL eb_backup( const WCHAR *file )
{
    struct eb_out o;
    int i;

    memset( &o, 0, sizeof(o) );
    o.h = CreateFileW( file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
    if (o.h == INVALID_HANDLE_VALUE) return FALSE;
    o.ok = TRUE;

    tb_settings_save();                                   /* make sure the registry holds the current state */
    tb_pins_save();
    tb_tiles_save();
    tb_links_save();

    eb_w32( &o, EB_MAGIC );
    eb_w32( &o, 1 );
    for (i = 0; i < (int)ARRAY_SIZE(eb_roots); i++) eb_export_key( &o, eb_roots[i], 0 );

    if (desktop_folder)                                   /* the shortcuts on the desktop */
    {
        WIN32_FIND_DATAW fd;
        WCHAR pattern[MAX_PATH], real[MAX_PATH], stored[MAX_PATH];
        HANDLE h;

        wsprintfW( pattern, L"%s\\*", desktop_folder );
        if ((h = FindFirstFileW( pattern, &fd )) != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                if (lstrlenW( desktop_folder ) + lstrlenW( fd.cFileName ) + 2 >= MAX_PATH) continue;
                wsprintfW( real, L"%s\\%s", desktop_folder, fd.cFileName );
                wsprintfW( stored, L"%%DESKTOP%%\\%s", fd.cFileName );
                eb_write_file( &o, stored, real );
            } while (FindNextFileW( h, &fd ));
            FindClose( h );
        }
    }
    for (i = 0; i < o.nfiles; i++)                        /* pictures and icons the settings use */
    {
        eb_write_file( &o, o.files[i], o.files[i] );
        free( o.files[i] );
    }
    free( o.files );
    eb_w32( &o, EB_END );
    CloseHandle( o.h );
    if (!o.ok) DeleteFileW( file );
    return o.ok;
}

struct eb_in { const BYTE *p; size_t n, pos; BOOL bad; };

static DWORD eb_r32( struct eb_in *r )
{
    DWORD v = 0;

    if (r->bad || r->n - r->pos < 4) { r->bad = TRUE; return 0; }
    memcpy( &v, r->p + r->pos, 4 );
    r->pos += 4;
    return v;
}

static const BYTE *eb_rbytes( struct eb_in *r, DWORD n )
{
    const BYTE *p;

    if (r->bad || r->n - r->pos < n) { r->bad = TRUE; return NULL; }
    p = r->p + r->pos;
    r->pos += n;
    return p;
}

static WCHAR *eb_rstr( struct eb_in *r )
{
    DWORD n = eb_r32( r );
    const BYTE *b;
    WCHAR *s;

    if (n > 32768 || !(b = eb_rbytes( r, n * sizeof(WCHAR) )) || !(s = malloc( (n + 1) * sizeof(WCHAR) ))) { r->bad = TRUE; return NULL; }
    memcpy( s, b, n * sizeof(WCHAR) );
    s[n] = 0;
    return s;
}

static BOOL eb_key_allowed( const WCHAR *key )
{
    int i, len;

    if (wcsstr( key, L".." )) return FALSE;
    for (i = 0; i < (int)ARRAY_SIZE(eb_roots); i++)
    {
        len = lstrlenW( eb_roots[i] );
        if (!_wcsnicmp( key, eb_roots[i], len ) && (!key[len] || key[len] == '\\')) return TRUE;
    }
    return FALSE;
}

static void eb_make_dirs( WCHAR *path )
{
    WCHAR *p;

    for (p = path + 3; *p; p++)
        if (*p == '\\' || *p == '/')
        {
            WCHAR c = *p;
            *p = 0;
            CreateDirectoryW( path, NULL );
            *p = c;
        }
}

static BOOL eb_store_file( const WCHAR *stored, const BYTE *data, DWORD size )
{
    WCHAR real[MAX_PATH];
    HANDLE f;
    DWORD w;
    BOOL ok;

    if (!wcsncmp( stored, L"%DESKTOP%\\", 10 ))
    {
        if (!desktop_folder || wcspbrk( stored + 10, L"\\/:" ) || !stored[10]) return FALSE;
        if (lstrlenW( desktop_folder ) + lstrlenW( stored + 10 ) + 2 >= MAX_PATH) return FALSE;
        wsprintfW( real, L"%s\\%s", desktop_folder, stored + 10 );
    }
    else
    {
        if (!eb_is_abs_path( stored ) || !eb_is_picture( stored ) || lstrlenW( stored ) >= MAX_PATH) return FALSE;
        lstrcpyW( real, stored );
    }
    eb_make_dirs( real );
    f = CreateFileW( real, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
    if (f == INVALID_HANDLE_VALUE) return FALSE;
    ok = !size || (WriteFile( f, data, size, &w, NULL ) && w == size);
    CloseHandle( f );
    return ok;
}

/* walks the file; with apply == FALSE it only checks that it is well formed and counts the records */
static BOOL eb_walk( const BYTE *buf, size_t len, BOOL apply, int *n_values, int *n_files )
{
    struct eb_in r = { buf, len, 0, FALSE };

    *n_values = *n_files = 0;
    if (eb_r32( &r ) != EB_MAGIC || eb_r32( &r ) != 1) return FALSE;
    for (;;)
    {
        DWORD kind = eb_r32( &r );

        if (r.bad) return FALSE;
        if (kind == EB_END) return TRUE;
        if (kind == EB_KEY)
        {
            WCHAR *key = eb_rstr( &r );
            HKEY hk;

            if (!key) return FALSE;
            if (!eb_key_allowed( key )) { free( key ); return FALSE; }
            if (apply && !RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &hk, NULL )) RegCloseKey( hk );
            free( key );
        }
        else if (kind == EB_VALUE)
        {
            WCHAR *key = eb_rstr( &r ), *name = eb_rstr( &r );
            DWORD type = eb_r32( &r ), size = eb_r32( &r );
            const BYTE *data = eb_rbytes( &r, size );
            HKEY hk;

            if (!key || !name || !data && size || !eb_key_allowed( key )) { free( key ); free( name ); return FALSE; }
            if (apply && !RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &hk, NULL ))
            {
                RegSetValueExW( hk, name, 0, type, data, size );
                RegCloseKey( hk );
            }
            (*n_values)++;
            free( key );
            free( name );
        }
        else if (kind == EB_FILE)
        {
            WCHAR *path = eb_rstr( &r );
            DWORD size = eb_r32( &r );
            const BYTE *data = eb_rbytes( &r, size );

            if (!path || (!data && size)) { free( path ); return FALSE; }
            if (apply) eb_store_file( path, data, size );
            (*n_files)++;
            free( path );
        }
        else return FALSE;
    }
}

/* returns 0 = failed to read, -1 = not a valid backup, 1 = restored */
static int eb_restore( const WCHAR *file, int *n_values, int *n_files )
{
    HANDLE f = CreateFileW( file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL );
    DWORD size, got;
    BYTE *buf;
    int i, ret = 1;

    if (f == INVALID_HANDLE_VALUE) return 0;
    size = GetFileSize( f, NULL );
    if (size == INVALID_FILE_SIZE || size < 8 || size > 256u * 1024 * 1024 || !(buf = malloc( size ))) { CloseHandle( f ); return 0; }
    if (!ReadFile( f, buf, size, &got, NULL ) || got != size) { free( buf ); CloseHandle( f ); return 0; }
    CloseHandle( f );

    if (!eb_walk( buf, size, FALSE, n_values, n_files )) { free( buf ); return -1; }   /* check first, change nothing if bad */

    RegDeleteTreeW( HKEY_CURRENT_USER, eb_roots[0] );     /* exact copy: settings that were not in the backup disappear */
    if (!eb_walk( buf, size, TRUE, n_values, n_files )) ret = -1;
    free( buf );

    tb_settings_load();                                   /* take the restored values into the running explorer */
    tb_settings_apply();
    SystemParametersInfoW( SPI_SETDESKWALLPAPER, 0, NULL, SPIF_SENDCHANGE );
    for (i = 0; i < (int)nb_launchers; i++) load_launcher_prefs( launchers[i] );
    if (desktop_hwnd) { relayout_launchers(); forget_pictures(); InvalidateRect( desktop_hwnd, NULL, TRUE ); }
    return ret;
}

static void eb_ui_backup( HWND owner )
{
    static const WCHAR filter[] = L"Explorer backup (*.eb)\0*.eb\0All files (*.*)\0*.*\0\0";
    WCHAR path[MAX_PATH] = L"ExplorerBackup.eb";

    if (!ui_save_file( owner, path, ARRAY_SIZE(path), filter, L"eb" )) return;
    if (eb_backup( path ))
        MessageBoxW( owner, L"Everything was saved: taskbar, Start panel, desktop, shortcuts, icons and wallpaper.", L"Backup", MB_OK | MB_ICONINFORMATION );
    else
        MessageBoxW( owner, L"The backup could not be written. Check the folder and the free space.", L"Backup", MB_OK | MB_ICONERROR );
}

static void eb_ui_restore( HWND owner )
{
    static const WCHAR filter[] = L"Explorer backup (*.eb)\0*.eb\0All files (*.*)\0*.*\0\0";
    WCHAR path[MAX_PATH], msg[256];
    int nv, nf, r;

    if (!ui_browse_file( owner, path, ARRAY_SIZE(path), filter )) return;
    if (MessageBoxW( owner, L"Restore this backup? Your current taskbar, Start panel, desktop and appearance settings will be replaced.",
                     L"Restore", MB_YESNO | MB_ICONQUESTION ) != IDYES) return;
    r = eb_restore( path, &nv, &nf );
    if (r == 1)
    {
        wsprintfW( msg, L"Restored %d settings and %d files. If anything still looks old, restart the container.", nv, nf );
        MessageBoxW( owner, msg, L"Restore", MB_OK | MB_ICONINFORMATION );
    }
    else if (r == -1)
        MessageBoxW( owner, L"This is not a valid backup file (or it is damaged). Nothing was changed.", L"Restore", MB_OK | MB_ICONERROR );
    else
        MessageBoxW( owner, L"The file could not be read.", L"Restore", MB_OK | MB_ICONERROR );
}

/* ------------------------------------------------------------------ */
/* list editing                                                         */
/* ------------------------------------------------------------------ */

BOOL tb_pin_add( const WCHAR *path )
{
    int i;

    if (!path || !path[0] || tb_cfg.pin_count >= TB_MAX_PINS) return FALSE;
    for (i = 0; i < tb_cfg.pin_count; i++)
        if (!lstrcmpiW( tb_cfg.pins[i], path )) return FALSE;   /* already pinned */

    lstrcpynW( tb_cfg.pins[tb_cfg.pin_count++], path, MAX_PATH );
    tb_pins_save();
    return TRUE;
}

void tb_pin_remove( int index )
{
    if (index < 0 || index >= tb_cfg.pin_count) return;
    memmove( tb_cfg.pins[index], tb_cfg.pins[index + 1],
             (tb_cfg.pin_count - index - 1) * sizeof(tb_cfg.pins[0]) );
    tb_cfg.pin_count--;
    tb_pins_save();
}

void tb_pin_move( int index, int delta )
{
    WCHAR tmp[MAX_PATH];
    int to = index + delta;

    if (index < 0 || index >= tb_cfg.pin_count || to < 0 || to >= tb_cfg.pin_count) return;
    lstrcpyW( tmp, tb_cfg.pins[index] );
    lstrcpyW( tb_cfg.pins[index], tb_cfg.pins[to] );
    lstrcpyW( tb_cfg.pins[to], tmp );
    tb_pins_save();
}

BOOL tb_tile_add( const WCHAR *path )
{
    int i;

    if (!path || !path[0] || tb_cfg.tile_count >= TB_MAX_TILES) return FALSE;
    for (i = 0; i < tb_cfg.tile_count; i++)
        if (!lstrcmpiW( tb_cfg.tiles[i].path, path )) return FALSE;

    memset( &tb_cfg.tiles[tb_cfg.tile_count], 0, sizeof(tb_cfg.tiles[0]) );
    lstrcpynW( tb_cfg.tiles[tb_cfg.tile_count].path, path, MAX_PATH );
    tb_cfg.tiles[tb_cfg.tile_count].shape = TILE_SQUARE;
    tb_cfg.tiles[tb_cfg.tile_count].level = 4;
    tb_cfg.tile_count++;
    tb_tiles_save();
    return TRUE;
}

void tb_tile_remove( int index )
{
    if (index < 0 || index >= tb_cfg.tile_count) return;
    memmove( &tb_cfg.tiles[index], &tb_cfg.tiles[index + 1],
             (tb_cfg.tile_count - index - 1) * sizeof(tb_cfg.tiles[0]) );
    tb_cfg.tile_count--;
    tb_tiles_save();
}

void tb_tile_move( int index, int delta )
{
    struct tb_tile tmp;
    int target = index + delta;

    if (index < 0 || index >= tb_cfg.tile_count) return;
    if (target < 0 || target >= tb_cfg.tile_count) return;
    tmp = tb_cfg.tiles[index];
    tb_cfg.tiles[index] = tb_cfg.tiles[target];
    tb_cfg.tiles[target] = tmp;
    tb_tiles_save();
}

void tb_tile_move_to( int from, int to )
{
    struct tb_tile tmp;
    int i;

    if (from < 0 || from >= tb_cfg.tile_count || to < 0 || to >= tb_cfg.tile_count || from == to) return;
    tmp = tb_cfg.tiles[from];
    if (from < to) for (i = from; i < to; i++) tb_cfg.tiles[i] = tb_cfg.tiles[i + 1];
    else           for (i = from; i > to; i--) tb_cfg.tiles[i] = tb_cfg.tiles[i - 1];
    tb_cfg.tiles[to] = tmp;
    tb_tiles_save();
}

static UINT shuffle_state;
static UINT shuffle_next(void)
{
    shuffle_state = shuffle_state * 1664525u + 1013904223u;
    return shuffle_state >> 8;
}

/* random size, position (order) and background colour of every pinned tile */
void tb_tiles_shuffle(void)
{
    int i, j;
    struct tb_tile tmp;
    static const int shape_pick[] = { TILE_SQUARE, TILE_SQUARE, TILE_SQUARE, TILE_VRECT, TILE_HRECT, TILE_HRECT };

    shuffle_state = GetTickCount() ^ 0x9e3779b9u ^ (UINT)tb_cfg.sp_seed;
    for (i = tb_cfg.tile_count - 1; i > 0; i--)            /* Fisher-Yates */
    {
        j = shuffle_next() % (i + 1);
        tmp = tb_cfg.tiles[i]; tb_cfg.tiles[i] = tb_cfg.tiles[j]; tb_cfg.tiles[j] = tmp;
    }
    for (i = 0; i < tb_cfg.tile_count; i++)
    {
        struct tb_tile *t = &tb_cfg.tiles[i];

        t->shape = shape_pick[shuffle_next() % ARRAY_SIZE(shape_pick)];
        t->level = t->shape == TILE_SQUARE ? 2 + shuffle_next() % 5 : 2 + shuffle_next() % 3;   /* sensible range */
        t->has_color = TRUE;
        t->color = ui_hash_color( shuffle_next() ^ (UINT)i * 7919u );
    }
    tb_cfg.sp_seed = shuffle_next();
    tb_tiles_save();
}

BOOL tb_link_add( const WCHAR *path )
{
    int i;

    if (!path || !path[0] || tb_cfg.link_count >= TB_MAX_LINKS) return FALSE;
    for (i = 0; i < tb_cfg.link_count; i++)
        if (!lstrcmpiW( tb_cfg.links[i], path )) return FALSE;
    lstrcpynW( tb_cfg.links[tb_cfg.link_count++], path, MAX_PATH );
    tb_links_save();
    return TRUE;
}

void tb_link_remove( int index )
{
    if (index < 0 || index >= tb_cfg.link_count) return;
    memmove( tb_cfg.links[index], tb_cfg.links[index + 1], (tb_cfg.link_count - index - 1) * sizeof(tb_cfg.links[0]) );
    tb_cfg.link_count--;
    tb_links_save();
}

/* ------------------------------------------------------------------ */
/* colours                                                              */
/* ------------------------------------------------------------------ */

COLORREF tb_base_color(void)
{
    if (tb_cfg.custom_color) return tb_cfg.color;

    switch (tb_cfg.style)
    {
    case TB_STYLE_LIGHT:   return RGB(238,238,238);
    case TB_STYLE_ACCENT:  return tb_cfg.accent;
    case TB_STYLE_CLASSIC: return GetSysColor( COLOR_3DFACE );
    default:               return RGB(32,32,32);
    }
}

COLORREF tb_text_color(void)
{
    return ui_luma( tb_base_color() ) > 150 ? RGB(24,24,24) : RGB(255,255,255);
}

/* ------------------------------------------------------------------ */
/* window frame colours ("Windows 10 style" title bars)                 */
/* ------------------------------------------------------------------ */

static const int theme_elements[] =
{
    COLOR_ACTIVECAPTION, COLOR_INACTIVECAPTION, COLOR_CAPTIONTEXT, COLOR_INACTIVECAPTIONTEXT,
    COLOR_GRADIENTACTIVECAPTION, COLOR_GRADIENTINACTIVECAPTION,
    COLOR_ACTIVEBORDER, COLOR_INACTIVEBORDER, COLOR_WINDOWFRAME, COLOR_3DFACE
};

static COLORREF saved_colors[ARRAY_SIZE(theme_elements)];
static BOOL     saved_valid;
static BOOL     theme_applied;
static int      last_theme = -1;
static COLORREF last_accent;

void apply_window_theme(void)
{
    COLORREF colors[ARRAY_SIZE(theme_elements)];
    COLORREF cap, cap_text, inactive, inactive_text, border;
    unsigned int i;

    /* settings apply is called on every slider tick: only touch the system
     * colours (which broadcasts to every window) when the theme really changed */
    if (tb_cfg.window_theme == last_theme &&
        (tb_cfg.window_theme != TB_WINTHEME_ACCENT || tb_cfg.accent == last_accent))
        return;
    last_theme = tb_cfg.window_theme;
    last_accent = tb_cfg.accent;

    if (!saved_valid)
    {
        for (i = 0; i < ARRAY_SIZE(theme_elements); i++)
            saved_colors[i] = GetSysColor( theme_elements[i] );
        saved_valid = TRUE;
    }

    if (tb_cfg.window_theme == TB_WINTHEME_OFF)
    {
        if (theme_applied)
        {
            SetSysColors( ARRAY_SIZE(theme_elements), theme_elements, saved_colors );
            theme_applied = FALSE;
        }
        return;
    }

    switch (tb_cfg.window_theme)
    {
    case TB_WINTHEME_DARK:
        cap = RGB(32,32,32);   cap_text = RGB(255,255,255);
        inactive = RGB(43,43,43); inactive_text = RGB(150,150,150);
        border = RGB(60,60,60);
        break;
    case TB_WINTHEME_ACCENT:
        cap = tb_cfg.accent;   cap_text = ui_luma( cap ) > 160 ? RGB(0,0,0) : RGB(255,255,255);
        inactive = RGB(255,255,255); inactive_text = RGB(120,120,120);
        border = tb_cfg.accent;
        break;
    default: /* light */
        cap = RGB(255,255,255); cap_text = RGB(0,0,0);
        inactive = RGB(255,255,255); inactive_text = RGB(150,150,150);
        border = RGB(120,120,120);
        break;
    }

    colors[0] = cap;       colors[1] = inactive;
    colors[2] = cap_text;  colors[3] = inactive_text;
    colors[4] = cap;       colors[5] = inactive;      /* no gradient */
    colors[6] = border;    colors[7] = RGB(170,170,170);
    colors[8] = border;
    colors[9] = RGB(240,240,240);

    SystemParametersInfoW( SPI_SETGRADIENTCAPTIONS, 0, (PVOID)(INT_PTR)FALSE, 0 );
    SetSysColors( ARRAY_SIZE(theme_elements), theme_elements, colors );
    theme_applied = TRUE;
}

/* ------------------------------------------------------------------ */
/* apply                                                                */
/* ------------------------------------------------------------------ */

void tb_settings_apply(void)
{
    tb_settings_save();
    apply_window_theme();
    taskbar_settings_changed();
    startpanel_settings_changed();
    desktop_icons_changed();
}


/* ==========================================================================
 * Merged from settingswnd.c (kept in this file so no extra source files are needed)
 * ========================================================================== */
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
    ACT_NONE, ACT_WALLPAPER, ACT_START_IMAGE, ACT_START_DEFAULT, ACT_USER_IMAGE, ACT_USER_IMAGE_CLEAR, ACT_SP_BG_IMAGE, ACT_SP_BG_CLEAR, ACT_BAR_BG_IMAGE, ACT_BAR_BG_CLEAR,
    ACT_SHUFFLE, ACT_PIN_ADD, ACT_PIN_REMOVE, ACT_TILE_ADD, ACT_TILE_REMOVE, ACT_LINK_ADD_BUILTIN,
    ACT_LINK_ADD_FILE, ACT_LINK_REMOVE, ACT_RESET, ACT_DESK_SIZE, ACT_DESK_RESETPOS,
    ACT_APP_LIST, ACT_APP_TILE, ACT_APP_PIN, ACT_APP_DESK, ACT_ICON_POWER, ACT_ICON_DOCS, ACT_ICON_PICS,
    ACT_ICON_SETTINGS, ACT_ICON_USER, ACT_ICON_MENU, ACT_ICON_RESET_ALL, ACT_BACKUP, ACT_RESTORE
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
static const WCHAR *const icon_shape_names[]  = { L"None", L"Circle", L"Rounded square", L"Square" };
static const WCHAR *const ind_names[]    = { L"From the app icon", L"Random per app", L"Custom colour" };
static const WCHAR *const zone_names[]   = { L"India (IST, UTC+5:30)", L"System local time", L"UTC", L"Custom offset" };
static const WCHAR *const date_names[]   = { L"28-12-2026  (dd-MM-yyyy)", L"28/12/2026  (dd/MM/yyyy)", L"12/28/2026  (MM/dd/yyyy)",
                                             L"2026-12-28  (yyyy-MM-dd)", L"Mon, 28 Dec 2026" };
static const WCHAR *const theme_names[]  = { L"System default", L"Windows 10 light", L"Windows 10 dark", L"Accent colour" };
static const WCHAR *const barbg_names[]  = { L"Fill", L"Fit", L"Stretch", L"Tile" };
static const WCHAR *const wall_names[]   = { L"Fill", L"Fit", L"Stretch", L"Tile", L"Center" };
static const WCHAR *const layout_names[] = { L"App list left, tiles right", L"App list on top, tiles below", L"Tiles on top, app list below", L"App list right, tiles left" };
static const WCHAR *const view_names[]   = { L"List", L"Two columns", L"Grid of 4 icons", L"Grid of 5 icons", L"Tiles (random size and colour)", L"Grid of 2 icons", L"Grid of 3 icons" };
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
    toggle( L"Show the notifications and quick actions button", &tb_cfg.show_notif_btn );
    toggle( L"Show the 'show desktop' button", &tb_cfg.show_desktop_btn );
    toggle( L"Show system tray icons", &tb_cfg.show_tray );
    combo( L"Line between pinned shortcuts and running apps", &tb_cfg.separator, sep_names, 4 );

    heading( L"Taskbar background picture" );
    button( L"Choose a background picture...", ACT_BAR_BG_IMAGE, GLYPH_PICTURE );
    button( L"Remove the background picture", ACT_BAR_BG_CLEAR, GLYPH_CLOSE );
    combo( L"Picture fit", &tb_cfg.bar_bg_mode, barbg_names, 4 );
    slider( L"Picture visibility", &tb_cfg.bar_bg_alpha, 0, 100, L" %" );
    slider( L"Picture position up / down", &tb_cfg.bar_bg_dy, -200, 200, L" px" );

    heading( L"Floating bar" );
    toggle( L"Floating bar (detached from the screen edge)", &tb_cfg.bar_float );
    w = slider( L"Space at both ends", &tb_cfg.bar_margin, 0, 300, L" px" );              depends( w, &tb_cfg.bar_float, TRUE );
    w = slider( L"Gap from the screen edge", &tb_cfg.bar_gap, 0, 60, L" px" );             depends( w, &tb_cfg.bar_float, TRUE );

    heading( L"Icons and text" );
    slider( L"Taskbar icon size", &tb_cfg.icon_scale, 50, 130, L" %" );
    combo( L"Shape behind taskbar icons", &tb_cfg.icon_shape, icon_shape_names, 4 );
    slider( L"Taskbar text boldness (400 normal, 700 bold)", &tb_cfg.text_weight, 300, 900, L"" );

    heading( L"Line under running apps" );
    combo( L"Line colour", &tb_cfg.indicator_mode, ind_names, 3 );
    w = colorw( L"Custom line colour", &tb_cfg.indicator_color );                           depends( w, &tb_cfg.indicator_mode, TB_IND_CUSTOM );
    slider( L"Line thickness (very thick highlights the whole button)", &tb_cfg.indicator_thickness, 1, 60, L" px" );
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
    toggle( L"Show open windows through the transparent taskbar / Start panel (not only the wallpaper)", &tb_cfg.show_behind );
    note( L"Experimental: the picture behind the bar is refreshed when windows move or open under it (the bar flickers for a moment). Off = wallpaper only." );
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
    combo( L"All apps view", &tb_cfg.sp_list_mode, view_names, 7 );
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
    heading( L"Sizes" );
    slider( L"App list row height", &tb_cfg.sp_row_h, 24, 72, L" px" );
    slider( L"App list width (0 = automatic)", &tb_cfg.sp_list_w, 0, 520, L" px" );
    slider( L"Power column button size", &tb_cfg.sp_rail_w, 32, 96, L" px" );
    heading( L"Tile size" );
    slider( L"Overall tile size (1-20, 10 = normal)", &tb_cfg.tile_lv, 1, 20, L"" );
    slider( L"Tile width", &tb_cfg.tile_w_adj, 50, 200, L" %" );
    slider( L"Tile height", &tb_cfg.tile_h_adj, 50, 200, L" %" );
    heading( L"Start panel background" );
    slider( L"Transparency", &tb_cfg.sp_transparency, 0, 90, L" %" );
    toggle( L"Use my own background colour", &tb_cfg.sp_use_color );
    { struct widget *cw = colorw( L"Background colour", &tb_cfg.sp_color ); depends( cw, &tb_cfg.sp_use_color, TRUE ); }
    button( L"Choose a background picture (optional)...", ACT_SP_BG_IMAGE, GLYPH_PICTURE );
    button( L"Remove the background picture", ACT_SP_BG_CLEAR, GLYPH_CLOSE );
    slider( L"Picture strength", &tb_cfg.sp_bg_alpha, 5, 100, L" %" );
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
    heading( L"Backup and restore" );
    note( L"One .eb file keeps the taskbar, Start panel, tiles, desktop shortcuts and icon positions, custom icons, wallpaper and colours." );
    button( L"Back up all settings to a .eb file...", ACT_BACKUP, GLYPH_PICTURE );
    button( L"Restore all settings from a .eb file...", ACT_RESTORE, GLYPH_REFRESH );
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
    case ACT_SP_BG_IMAGE:
        if (ui_browse_file( win, path, ARRAY_SIZE(path), img_filter ))
        {
            lstrcpynW( tb_cfg.sp_bg_image, path, MAX_PATH );
            tb_settings_apply();
        }
        break;
    case ACT_BAR_BG_IMAGE:
        if (ui_browse_file( win, path, ARRAY_SIZE(path), img_filter ))
        {
            lstrcpynW( tb_cfg.bar_bg_image, path, MAX_PATH );
            tb_settings_apply();
        }
        break;
    case ACT_BAR_BG_CLEAR:
        tb_cfg.bar_bg_image[0] = 0;
        tb_settings_apply();
        break;
    case ACT_SP_BG_CLEAR:
        tb_cfg.sp_bg_image[0] = 0;
        tb_settings_apply();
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
    case ACT_BACKUP:
        eb_ui_backup( win );
        break;
    case ACT_RESTORE:
        eb_ui_restore( win );
        rebuild_current();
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
