/*
 * Copyright (C) 2004 Mike Hearn, for CodeWeavers
 * Copyright (C) 2005 Robert Shearman
 * Copyright (C) 2008 Alexandre Julliard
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

#include <assert.h>

#include <windows.h>
#include <ntuser.h>
#include <commctrl.h>
#include <shellapi.h>

#include <wine/debug.h>
#include <wine/list.h>

#include "explorer_private.h"
#include "resource.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <shlobj.h>

WINE_DEFAULT_DEBUG_CHANNEL(systray);

#define TRAY_MINIMIZE_ALL 419
#define TRAY_MINIMIZE_ALL_UNDO 416

struct notify_data_icon
{
    /* data for the icon bitmap */
    UINT width;
    UINT height;
    UINT planes;
    UINT bpp;
};

struct notify_data  /* platform-independent format for NOTIFYICONDATA */
{
    LONG  hWnd;
    UINT  uID;
    UINT  uFlags;
    UINT  uCallbackMessage;
    struct notify_data_icon icon_info; /* systray icon bitmap info */
    WCHAR szTip[128];
    DWORD dwState;
    DWORD dwStateMask;
    WCHAR szInfo[256];
    union {
        UINT uTimeout;
        UINT uVersion;
    } u;
    WCHAR szInfoTitle[64];
    DWORD dwInfoFlags;
    GUID  guidItem;
    struct notify_data_icon balloon_icon_info; /* balloon icon bitmap info */
    BYTE icon_data[];
};

#define ICON_DISPLAY_HIDDEN -1
#define ICON_DISPLAY_DOCKED -2

/* an individual systray icon, unpacked from the NOTIFYICONDATA and always in unicode */
struct icon
{
    struct list    entry;
    HICON          image;    /* the image to render */
    HWND           owner;    /* the HWND passed in to the Shell_NotifyIcon call */
    HWND           window;   /* the adaptor window */
    BOOL           layered;  /* whether we are using a layered window */
    HWND           tooltip;  /* Icon tooltip */
    UINT           state;    /* state flags */
    UINT           id;       /* the unique id given by the app */
    UINT           callback_message;
    int            display;  /* index in display list, or -1 if hidden */
    WCHAR          tiptext[128]; /* Tooltip text. If empty => tooltip disabled */
    WCHAR          info_text[256];  /* info balloon text */
    WCHAR          info_title[64];  /* info balloon title */
    UINT           info_flags;      /* flags for info balloon */
    UINT           info_timeout;    /* timeout for info balloon */
    HICON          info_icon;       /* info balloon icon */
    UINT           version;         /* notify icon api version */
};

static struct list icon_list = LIST_INIT( icon_list );

static HWND tray_window;

static unsigned int nb_displayed;

static BOOL enable_taskbar; /* show full taskbar, with dedicated systray area */
static BOOL show_systray; /* show a standalone systray window */
static BOOL enable_dock; /* allow systray icons to be docked in the host systray */
static BOOL no_tray_items; /* hide the systray and all systray icons */

static int icon_cx, icon_cy;

static struct icon *balloon_icon;
static HWND balloon_window;
static POINT balloon_pos;

/* Action Center (defined in the taskbar part of this file) */
static void ac_record( const WCHAR *title, const WCHAR *text );
static BOOL ac_dnd(void);

#define MIN_DISPLAYED 8
#define ICON_BORDER  2

#define BALLOON_CREATE_TIMER 1
#define BALLOON_SHOW_TIMER   2

#define BALLOON_CREATE_TIMEOUT   2000
#define BALLOON_SHOW_MIN_TIMEOUT 10000
#define BALLOON_SHOW_MAX_TIMEOUT 30000

#define WM_POPUPSYSTEMMENU  0x0313

static LRESULT WINAPI shell_traywnd_proc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam );
static LRESULT WINAPI tray_icon_wndproc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam );

static void show_icon( struct icon *icon );
static void hide_icon( struct icon *icon );
static BOOL delete_icon( struct icon *icon );


static WNDCLASSEXW shell_traywnd_class =
{
    .cbSize = sizeof(WNDCLASSEXW),
    .style = CS_DBLCLKS | CS_HREDRAW,
    .lpfnWndProc = shell_traywnd_proc,
    .hbrBackground = (HBRUSH)COLOR_WINDOW,
    .lpszClassName = L"Shell_TrayWnd",
};
static WNDCLASSEXW tray_icon_class =
{
    .cbSize = sizeof(WNDCLASSEXW),
    .style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS,
    .lpfnWndProc = tray_icon_wndproc,
    .lpszClassName = L"__wine_tray_icon",
};

static void do_hide_systray(void);
static void do_show_systray(void);

/* Retrieves icon record by owner window and ID */
static struct icon *get_icon(HWND owner, UINT id)
{
    struct icon *this;

    /* search for the icon */
    LIST_FOR_EACH_ENTRY( this, &icon_list, struct icon, entry )
        if ((this->id == id) && (this->owner == owner)) return this;

    return NULL;
}

static void init_common_controls(void)
{
    static BOOL initialized = FALSE;

    if (!initialized)
    {
        INITCOMMONCONTROLSEX init_tooltip;

        init_tooltip.dwSize = sizeof(INITCOMMONCONTROLSEX);
        init_tooltip.dwICC = ICC_TAB_CLASSES|ICC_STANDARD_CLASSES;

        InitCommonControlsEx(&init_tooltip);
        initialized = TRUE;
    }
}

/* Creates tooltip window for icon. */
static void create_tooltip(struct icon *icon)
{
    TTTOOLINFOW ti;

    init_common_controls();
    icon->tooltip = CreateWindowExW( WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL, WS_POPUP | TTS_ALWAYSTIP,
                                     CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                     icon->window, NULL, NULL, NULL );

    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(TTTOOLINFOW);
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.hwnd = icon->window;
    ti.uId = (UINT_PTR)icon->window;
    ti.lpszText = icon->tiptext;
    SendMessageW(icon->tooltip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
}

static void set_balloon_position( struct icon *icon )
{
    RECT rect;
    POINT pos;

    GetWindowRect( icon->window, &rect );
    pos.x = (rect.left + rect.right) / 2;
    pos.y = (rect.top + rect.bottom) / 2;
    SendMessageW( balloon_window, TTM_TRACKPOSITION, 0, MAKELONG( pos.x, pos.y ));
}

static void update_systray_balloon_position(void)
{
    RECT rect;
    POINT pos;

    if (!balloon_icon) return;
    GetWindowRect( balloon_icon->window, &rect );
    pos.x = (rect.left + rect.right) / 2;
    pos.y = (rect.top + rect.bottom) / 2;
    if (pos.x == balloon_pos.x && pos.y == balloon_pos.y) return; /* nothing changed */
    balloon_pos = pos;
    SendMessageW( balloon_window, TTM_TRACKPOSITION, 0, MAKELONG( pos.x, pos.y ));
}

static void balloon_create_timer( struct icon *icon )
{
    TTTOOLINFOW ti;

    init_common_controls();
    balloon_window = CreateWindowExW( WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                                      WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX | TTS_BALLOON | TTS_CLOSE,
                                      CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                      icon->window, NULL, NULL, NULL );

    memset( &ti, 0, sizeof(ti) );
    ti.cbSize = sizeof(TTTOOLINFOW);
    ti.hwnd = icon->window;
    ti.uId = (UINT_PTR)icon->window;
    ti.uFlags = TTF_TRACK | TTF_IDISHWND;
    ti.lpszText = icon->info_text;
    SendMessageW( balloon_window, TTM_ADDTOOLW, 0, (LPARAM)&ti );
    if ((icon->info_flags & NIIF_ICONMASK) == NIIF_USER)
    {
        SendMessageW( balloon_window, TTM_SETTITLEW, (WPARAM)icon->info_icon, (LPARAM)icon->info_title );
    }
    else
    {
        UINT info_flags_wparam = icon->info_flags & NIIF_ERROR;

        if (icon->info_flags & NIIF_LARGEICON)
            info_flags_wparam += TTI_ERROR;
        SendMessageW( balloon_window, TTM_SETTITLEW, info_flags_wparam, (LPARAM)icon->info_title );
    }
    balloon_icon = icon;
    balloon_pos.x = balloon_pos.y = MAXLONG;
    update_systray_balloon_position();
    SendMessageW( balloon_window, TTM_TRACKACTIVATE, TRUE, (LPARAM)&ti );
    KillTimer( icon->window, BALLOON_CREATE_TIMER );
    SetTimer( icon->window, BALLOON_SHOW_TIMER, icon->info_timeout, NULL );
}

static BOOL show_balloon( struct icon *icon )
{
    if (!show_systray) return FALSE;  /* systray has been hidden */
    if (icon->display == ICON_DISPLAY_HIDDEN) return FALSE;  /* not displayed */
    if (!icon->info_text[0]) return FALSE;  /* no balloon */
    ac_record( icon->info_title, icon->info_text );   /* keep it in the notification history */
    if (ac_dnd())                                      /* "Do not disturb": no pop-up */
    {
        icon->info_text[0] = 0;
        return FALSE;
    }
    balloon_icon = icon;
    SetTimer( icon->window, BALLOON_CREATE_TIMER, BALLOON_CREATE_TIMEOUT, NULL );
    return TRUE;
}

static void hide_balloon( struct icon *icon )
{
    if (!balloon_icon) return;
    if (balloon_window)
    {
        KillTimer( balloon_icon->window, BALLOON_SHOW_TIMER );
        DestroyWindow( balloon_window );
        balloon_window = 0;
    }
    else KillTimer( balloon_icon->window, BALLOON_CREATE_TIMER );
    balloon_icon = NULL;
}

static void show_next_balloon(void)
{
    struct icon *icon;

    LIST_FOR_EACH_ENTRY( icon, &icon_list, struct icon, entry )
        if (show_balloon( icon )) break;
}

static void update_balloon( struct icon *icon )
{
    if (balloon_icon == icon)
    {
        hide_balloon( icon );
        show_balloon( icon );
    }
    else if (!balloon_icon)
    {
        show_balloon( icon );
    }
}

static void balloon_timer( struct icon *icon )
{
    icon->info_text[0] = 0;  /* clear text now that balloon has been shown */
    hide_balloon( icon );
    show_next_balloon();
}

/* Synchronize tooltip text with tooltip window */
static void update_tooltip_text(struct icon *icon)
{
    TTTOOLINFOW ti;

    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(TTTOOLINFOW);
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.hwnd = icon->window;
    ti.uId = (UINT_PTR)icon->window;
    ti.lpszText = icon->tiptext;

    SendMessageW(icon->tooltip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
}

/* get the position of an icon in the stand-alone tray */
static POINT get_icon_pos( struct icon *icon )
{
    POINT pos;
    BOOL visible;

    if (enable_taskbar)
    {
        taskbar_icon_pos( icon->display, &pos, &visible );
    }
    else
    {
        pos.x = icon_cx * icon->display;
        pos.y = 0;
    }

    return pos;
}

/* get the size of the stand-alone tray window */
static SIZE get_window_size(void)
{
    SIZE size;
    RECT rect;

    rect.left = 0;
    rect.top = 0;
    rect.right = icon_cx * max( nb_displayed, MIN_DISPLAYED );
    rect.bottom = icon_cy;
    AdjustWindowRect( &rect, WS_CAPTION, FALSE );
    size.cx = rect.right - rect.left;
    size.cy = rect.bottom - rect.top;
    return size;
}

/* synchronize tooltip position with tooltip window */
static void update_tooltip_position( struct icon *icon )
{
    TTTOOLINFOW ti;

    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(TTTOOLINFOW);
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.hwnd = icon->window;
    ti.uId = (UINT_PTR)icon->window;
    ti.lpszText = icon->tiptext;
    SendMessageW( icon->tooltip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti );
    if (balloon_icon == icon) set_balloon_position( icon );
}

static void paint_layered_icon( struct icon *icon )
{
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    int width = GetSystemMetrics( SM_CXSMICON );
    int height = GetSystemMetrics( SM_CYSMICON );
    BITMAPINFO *info;
    HBITMAP dib, mask;
    HDC hdc;
    RECT rc;
    SIZE size;
    POINT pos;
    int i, x, y;
    void *color_bits, *mask_bits;
    DWORD *ptr;
    BOOL has_alpha = FALSE;

    GetWindowRect( icon->window, &rc );
    size.cx = rc.right - rc.left;
    size.cy = rc.bottom - rc.top;
    pos.x = (size.cx - width) / 2;
    pos.y = (size.cy - height) / 2;

    if (!(info = calloc( 1, FIELD_OFFSET( BITMAPINFO, bmiColors[2] ) ))) return;
    info->bmiHeader.biSize = sizeof(info->bmiHeader);
    info->bmiHeader.biWidth = size.cx;
    info->bmiHeader.biHeight = size.cy;
    info->bmiHeader.biBitCount = 32;
    info->bmiHeader.biPlanes = 1;
    info->bmiHeader.biCompression = BI_RGB;

    hdc = CreateCompatibleDC( 0 );
    if (!(dib = CreateDIBSection( 0, info, DIB_RGB_COLORS, &color_bits, NULL, 0 ))) goto done;
    SelectObject( hdc, dib );
    DrawIconEx( hdc, pos.x, pos.y, icon->image, width, height, 0, 0, DI_DEFAULTSIZE | DI_NORMAL );

    /* check if the icon was drawn with an alpha channel */
    for (i = 0, ptr = color_bits; i < size.cx * size.cy; i++)
        if ((has_alpha = (ptr[i] & 0xff000000) != 0)) break;

    if (!has_alpha)
    {
        unsigned int width_bytes = (size.cx + 31) / 32 * 4;

        info->bmiHeader.biBitCount = 1;
        info->bmiColors[0].rgbRed = 0;
        info->bmiColors[0].rgbGreen = 0;
        info->bmiColors[0].rgbBlue = 0;
        info->bmiColors[0].rgbReserved = 0;
        info->bmiColors[1].rgbRed = 0xff;
        info->bmiColors[1].rgbGreen = 0xff;
        info->bmiColors[1].rgbBlue = 0xff;
        info->bmiColors[1].rgbReserved = 0;

        if (!(mask = CreateDIBSection( 0, info, DIB_RGB_COLORS, &mask_bits, NULL, 0 ))) goto done;
        memset( mask_bits, 0xff, width_bytes * size.cy );
        SelectObject( hdc, mask );
        DrawIconEx( hdc, pos.x, pos.y, icon->image, width, height, 0, 0, DI_DEFAULTSIZE | DI_MASK );

        for (y = 0, ptr = color_bits; y < size.cy; y++)
            for (x = 0; x < size.cx; x++, ptr++)
                if (!((((BYTE *)mask_bits)[y * width_bytes + x / 8] << (x % 8)) & 0x80))
                    *ptr |= 0xff000000;

        SelectObject( hdc, dib );
        DeleteObject( mask );
    }

    UpdateLayeredWindow( icon->window, 0, NULL, NULL, hdc, NULL, 0, &blend, ULW_ALPHA );
done:
    free( info );
    if (hdc) DeleteDC( hdc );
    if (dib) DeleteObject( dib );
}

static BOOL notify_owner( struct icon *icon, UINT msg, LPARAM lparam )
{
    WPARAM wp = icon->id;
    LPARAM lp = msg;

    if (icon->version >= NOTIFYICON_VERSION_4)
    {
        POINT pt = {.x = (short)LOWORD(lparam), .y = (short)HIWORD(lparam)};
        ClientToScreen( icon->window, &pt );
        wp = MAKEWPARAM( pt.x, pt.y );
        lp = MAKELPARAM( msg, icon->id );
    }

    TRACE( "relaying 0x%x\n", msg );
    if (!SendNotifyMessageW( icon->owner, icon->callback_message, wp, lp ) &&
        (GetLastError() == ERROR_INVALID_WINDOW_HANDLE))
    {
        WARN( "application window was destroyed, removing icon %u\n", icon->id );
        delete_icon( icon );
        return FALSE;
    }
    return TRUE;
}

/* window procedure for the individual tray icon window */
static LRESULT WINAPI tray_icon_wndproc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam )
{
    struct icon *icon = (struct icon *)GetWindowLongPtrW( hwnd, GWLP_USERDATA );

    TRACE( "hwnd %p, msg %#x, wparam %#Ix, lparam %#Ix\n", hwnd, msg, wparam, lparam );

    switch (msg)
    {
    case WM_NCCREATE:
    {
        /* set the icon data for the window from the data passed into CreateWindow */
        const CREATESTRUCTW *info = (const CREATESTRUCTW *)lparam;
        icon = info->lpCreateParams;
        SetWindowLongPtrW( hwnd, GWLP_USERDATA, (LONG_PTR)icon );
        break;
    }

    case WM_CLOSE:
        if (icon->display == ICON_DISPLAY_DOCKED)
        {
            TRACE( "icon %u no longer embedded\n", icon->id );
            hide_icon( icon );
            show_icon( icon );
        }
        return 0;

    case WM_CREATE:
        icon->window = hwnd;
        create_tooltip( icon );
        break;

    case WM_ERASEBKGND:
        if (enable_taskbar)
        {
            taskbar_erase_child( hwnd, (HDC)wparam );
            return 1;
        }
        break;

    case WM_SIZE:
    case WM_MOVE:
        if (icon->layered) paint_layered_icon( icon );
        break;

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        RECT rc;
        HDC hdc;
        int cx, cy;

        if (icon->layered) break;

        cx = GetSystemMetrics( SM_CXSMICON );
        cy = GetSystemMetrics( SM_CYSMICON );
        hdc = BeginPaint( hwnd, &ps );
        GetClientRect( hwnd, &rc );
        TRACE( "painting rect %s\n", wine_dbgstr_rect( &rc ) );
        DrawIconEx( hdc, (rc.left + rc.right - cx) / 2, (rc.top + rc.bottom - cy) / 2,
                    icon->image, cx, cy, 0, 0, DI_DEFAULTSIZE | DI_NORMAL );
        EndPaint( hwnd, &ps );
        return 0;
    }

    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDBLCLK:
    {
        MSG message = {.hwnd = hwnd, .message = msg, .wParam = wparam, .lParam = lparam};
        SendMessageW( icon->tooltip, TTM_RELAYEVENT, 0, (LPARAM)&message );
        if (!notify_owner( icon, msg, lparam )) break;
        if (icon->version > 0)
        {
            if (msg == WM_LBUTTONUP) notify_owner( icon, NIN_SELECT, lparam );
            if (msg == WM_RBUTTONUP) notify_owner( icon, WM_CONTEXTMENU, lparam );
        }
        break;
    }

    case WM_WINDOWPOSCHANGING:
        if (icon->display == ICON_DISPLAY_HIDDEN)
        {
            /* Changing the icon's parent via SetParent would activate it, stealing the focus. */
            WINDOWPOS *wp = (WINDOWPOS*)lparam;
            wp->flags |= SWP_NOACTIVATE;
        }
        break;

    case WM_WINDOWPOSCHANGED:
        update_systray_balloon_position();
        break;

    case WM_TIMER:
        switch (wparam)
        {
        case BALLOON_CREATE_TIMER: balloon_create_timer( icon ); break;
        case BALLOON_SHOW_TIMER: balloon_timer( icon ); break;
        }
        return 0;
    }

    return DefWindowProcW( hwnd, msg, wparam, lparam );
}

/* add an icon to the system tray window */
static void systray_add_icon( struct icon *icon )
{
    POINT pos;

    if (icon->display != ICON_DISPLAY_HIDDEN) return;  /* already added */

    SetWindowLongW( icon->window, GWL_STYLE, GetWindowLongW( icon->window, GWL_STYLE ) | WS_CHILD );
    SetParent( icon->window, tray_window );
    icon->display = nb_displayed++;
    pos = get_icon_pos( icon );
    SetWindowPos( icon->window, 0, pos.x, pos.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW );

    if (nb_displayed == 1 && show_systray) do_show_systray();
    TRACE( "added %u now %d icons\n", icon->id, nb_displayed );
}

/* remove an icon from the stand-alone tray */
static void systray_remove_icon( struct icon *icon )
{
    struct icon *ptr;
    POINT pos;

    if (icon->display == ICON_DISPLAY_HIDDEN) return;  /* already removed */

    assert( nb_displayed );
    LIST_FOR_EACH_ENTRY( ptr, &icon_list, struct icon, entry )
    {
        if (ptr == icon) continue;
        if (ptr->display < icon->display) continue;
        ptr->display--;
        update_tooltip_position( ptr );
        pos = get_icon_pos( ptr );
        SetWindowPos( ptr->window, 0, pos.x, pos.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER );
    }

    if (!--nb_displayed && !enable_taskbar) do_hide_systray();
    TRACE( "removed %u now %d icons\n", icon->id, nb_displayed );

    icon->display = ICON_DISPLAY_HIDDEN;
    SetParent( icon->window, GetDesktopWindow() );
    SetWindowLongW( icon->window, GWL_STYLE, GetWindowLongW( icon->window, GWL_STYLE ) & ~WS_CHILD );
}

/* make an icon visible */
static void show_icon(struct icon *icon)
{
    TRACE( "id=0x%x, hwnd=%p\n", icon->id, icon->owner );

    if (no_tray_items) return;

    if (icon->display != ICON_DISPLAY_HIDDEN) return;  /* already displayed */

    if (enable_dock)
    {
        DWORD old_exstyle = GetWindowLongW( icon->window, GWL_EXSTYLE );

        /* make sure it is layered before calling into the driver */
        SetWindowLongW( icon->window, GWL_EXSTYLE, old_exstyle | WS_EX_LAYERED );
        paint_layered_icon( icon );

        if (!NtUserMessageCall( icon->window, WINE_SYSTRAY_DOCK_INSERT, icon_cx, icon_cy,
                                icon, NtUserSystemTrayCall, FALSE ))
            SetWindowLongW( icon->window, GWL_EXSTYLE, old_exstyle );
        else
        {
            icon->display = ICON_DISPLAY_DOCKED;
            icon->layered = TRUE;
            SendMessageW( icon->window, WM_SIZE, SIZE_RESTORED, MAKELONG( icon_cx, icon_cy ) );
        }
    }
    systray_add_icon( icon );

    update_tooltip_position( icon );
    update_balloon( icon );
}

/* make an icon invisible */
static void hide_icon(struct icon *icon)
{
    TRACE( "id=0x%x, hwnd=%p\n", icon->id, icon->owner );

    if (icon->display == ICON_DISPLAY_HIDDEN) return;  /* already hidden */

    if (enable_dock && NtUserMessageCall( icon->window, WINE_SYSTRAY_DOCK_REMOVE, 0, 0,
                                          NULL, NtUserSystemTrayCall, FALSE ))
    {
        icon->display = ICON_DISPLAY_HIDDEN;
        icon->layered = FALSE;
        SetWindowLongW( icon->window, GWL_EXSTYLE, GetWindowLongW( icon->window, GWL_EXSTYLE ) & ~WS_EX_LAYERED );
    }
    ShowWindow( icon->window, SW_HIDE );
    systray_remove_icon( icon );

    update_balloon( icon );
    update_tooltip_position( icon );
}

/* Modifies an existing icon record */
static BOOL modify_icon( struct icon *icon, NOTIFYICONDATAW *nid )
{
    TRACE( "id=0x%x, hwnd=%p\n", nid->uID, nid->hWnd );

    /* demarshal the request from the NID */
    if (!icon)
    {
        WARN( "Invalid icon ID (0x%x) for HWND %p\n", nid->uID, nid->hWnd );
        return FALSE;
    }

    if (nid->uFlags & NIF_STATE)
    {
        icon->state = (icon->state & ~nid->dwStateMask) | (nid->dwState & nid->dwStateMask);
    }

    if (nid->uFlags & NIF_ICON)
    {
        if (icon->image) DestroyIcon(icon->image);
        icon->image = CopyIcon(nid->hIcon);

        if (icon->display >= 0)
            InvalidateRect( icon->window, NULL, TRUE );
        else if (icon->layered)
            paint_layered_icon( icon );
        else if (enable_dock)
            NtUserMessageCall( icon->window, WINE_SYSTRAY_DOCK_CLEAR, 0, 0,
                               NULL, NtUserSystemTrayCall, FALSE );
    }

    if (nid->uFlags & NIF_MESSAGE)
    {
        icon->callback_message = nid->uCallbackMessage;
    }
    if (nid->uFlags & NIF_TIP)
    {
        lstrcpynW( icon->tiptext, nid->szTip, ARRAY_SIZE( icon->tiptext ));
        update_tooltip_text( icon );
    }
    if (nid->uFlags & NIF_INFO && nid->cbSize >= NOTIFYICONDATAA_V2_SIZE)
    {
        lstrcpynW( icon->info_text, nid->szInfo, ARRAY_SIZE( icon->info_text ));
        lstrcpynW( icon->info_title, nid->szInfoTitle, ARRAY_SIZE( icon->info_title ));
        icon->info_flags = nid->dwInfoFlags;
        icon->info_timeout = max(min(nid->uTimeout, BALLOON_SHOW_MAX_TIMEOUT), BALLOON_SHOW_MIN_TIMEOUT);

        if (icon->info_icon) DestroyIcon( icon->info_icon );
        icon->info_icon = CopyIcon( nid->hBalloonIcon );

        update_balloon( icon );
    }
    if (icon->state & NIS_HIDDEN) hide_icon( icon );
    else show_icon( icon );
    return TRUE;
}

/* Adds a new icon record to the list */
static BOOL add_icon(NOTIFYICONDATAW *nid)
{
    struct icon  *icon;

    TRACE( "id=0x%x, hwnd=%p\n", nid->uID, nid->hWnd );

    if ((icon = get_icon(nid->hWnd, nid->uID)))
    {
        WARN( "duplicate tray icon add, buggy app?\n" );
        return FALSE;
    }

    if (!(icon = calloc( 1, sizeof(*icon) )))
    {
        ERR( "out of memory\n" );
        return FALSE;
    }

    ZeroMemory(icon, sizeof(struct icon));
    icon->id     = nid->uID;
    icon->owner  = nid->hWnd;
    icon->display = ICON_DISPLAY_HIDDEN;

    CreateWindowExW( 0, tray_icon_class.lpszClassName, NULL, WS_CLIPSIBLINGS | WS_POPUP,
                     0, 0, icon_cx, icon_cy, 0, NULL, NULL, icon );
    if (!icon->window) ERR( "Failed to create systray icon window\n" );

    list_add_tail(&icon_list, &icon->entry);

    return modify_icon( icon, nid );
}

/* Deletes tray icon window and icon record */
static BOOL delete_icon( struct icon *icon )
{
    hide_icon( icon );
    list_remove( &icon->entry );
    DestroyWindow( icon->tooltip );
    DestroyWindow( icon->window );
    DestroyIcon( icon->image );
    free( icon );
    return TRUE;
}

/* cleanup icons belonging to a window that has been destroyed */
static void cleanup_systray_window( HWND hwnd )
{
    NOTIFYICONDATAW nid = {.cbSize = sizeof(nid), .hWnd = hwnd};
    struct icon *icon, *next;

    LIST_FOR_EACH_ENTRY_SAFE( icon, next, &icon_list, struct icon, entry )
        if (icon->owner == hwnd) delete_icon( icon );

    NtUserMessageCall( hwnd, WINE_SYSTRAY_CLEANUP_ICONS, 0, 0, NULL, NtUserSystemTrayCall, FALSE );
}

/* the running-application buttons are now owned by taskbar.c */
static void sync_taskbar_buttons(void)
{
    if (enable_taskbar) taskbar_sync();
}

static BOOL handle_incoming(HWND hwndSource, COPYDATASTRUCT *cds)
{
    struct icon *icon = NULL;
    const struct notify_data *data;
    const BYTE *icon_data;
    NOTIFYICONDATAW nid;
    int ret = FALSE;

    if (cds->cbData < sizeof(*data)) return FALSE;
    data = cds->lpData;
    icon_data = data->icon_data;

    nid.cbSize           = sizeof(nid);
    nid.hWnd             = LongToHandle( data->hWnd );
    nid.uID              = data->uID;
    nid.uFlags           = data->uFlags;
    nid.uCallbackMessage = data->uCallbackMessage;
    nid.hIcon            = 0;
    nid.dwState          = data->dwState;
    nid.dwStateMask      = data->dwStateMask;
    nid.uTimeout         = data->u.uTimeout;
    nid.dwInfoFlags      = data->dwInfoFlags;
    nid.guidItem         = data->guidItem;
    lstrcpyW( nid.szTip, data->szTip );
    lstrcpyW( nid.szInfo, data->szInfo );
    lstrcpyW( nid.szInfoTitle, data->szInfoTitle );
    nid.hBalloonIcon     = 0;

    /* FIXME: if statement only needed because we don't support interprocess
     * icon handles */
    if (nid.uFlags & NIF_ICON)
    {
        LONG cbMaskBits;
        LONG cbColourBits;

        cbMaskBits = (data->icon_info.width * data->icon_info.height + 15) / 16 * 2;
        cbColourBits = (data->icon_info.planes * data->icon_info.width * data->icon_info.height * data->icon_info.bpp + 15) / 16 * 2;

        if (cds->cbData < sizeof(*data) + cbMaskBits + cbColourBits)
        {
            ERR( "buffer underflow\n" );
            return FALSE;
        }
        nid.hIcon = CreateIcon(NULL, data->icon_info.width, data->icon_info.height, data->icon_info.planes, data->icon_info.bpp,
                               icon_data, icon_data + cbMaskBits);
        icon_data += cbMaskBits + cbColourBits;
    }

    if ((nid.uFlags & NIF_INFO) && (nid.dwInfoFlags & NIIF_ICONMASK) == NIIF_USER)
    {
        /* Balloon icon */
        LONG cbMaskBits;
        LONG cbColourBits;

        cbMaskBits = (data->balloon_icon_info.width * data->balloon_icon_info.height + 15) / 16 * 2;
        cbColourBits = (data->balloon_icon_info.planes * data->balloon_icon_info.width * data->balloon_icon_info.height * data->balloon_icon_info.bpp + 15) / 16 * 2;

        if (cds->cbData < ((char*)icon_data - (char*)data) + cbMaskBits + cbColourBits)
        {
            ERR( "buffer underflow\n" );
            return FALSE;
        }
        nid.hBalloonIcon = CreateIcon(NULL, data->balloon_icon_info.width, data->balloon_icon_info.height, data->balloon_icon_info.planes, data->balloon_icon_info.bpp,
                                      icon_data, icon_data + cbMaskBits);
    }
    /* try forwarding to the display driver first */
    if (cds->dwData == NIM_ADD || !(icon = get_icon( nid.hWnd, nid.uID )))
    {
        if ((ret = NtUserMessageCall( hwndSource, WINE_SYSTRAY_NOTIFY_ICON, cds->dwData, 0,
                                      &nid, NtUserSystemTrayCall, FALSE )) != -1)
            goto done;
        ret = FALSE;
    }

    switch (cds->dwData)
    {
    case NIM_ADD:
        ret = add_icon(&nid);
        break;
    case NIM_DELETE:
        if (icon) ret = delete_icon( icon );
        break;
    case NIM_MODIFY:
        if (icon) ret = modify_icon( icon, &nid );
        break;
    case NIM_SETVERSION:
        if (icon)
        {
            icon->version = nid.uVersion;
            ret = TRUE;
        }
        break;
    default:
        FIXME( "unhandled tray message: %Id\n", cds->dwData );
        break;
    }

done:
    if (nid.hIcon) DestroyIcon( nid.hIcon );
    if (nid.hBalloonIcon) DestroyIcon( nid.hBalloonIcon );
    sync_taskbar_buttons();
    return ret;
}

/* number of tray icons currently shown in the taskbar tray area */
unsigned int systray_get_count(void)
{
    return nb_displayed;
}

/* the taskbar geometry changed: move every displayed tray icon to its new slot */
void systray_relayout_icons(void)
{
    struct icon *icon;
    POINT pos;

    LIST_FOR_EACH_ENTRY( icon, &icon_list, struct icon, entry )
    {
        if (icon->display < 0 || !icon->window) continue;   /* hidden or docked */
        pos = get_icon_pos( icon );
        SetWindowPos( icon->window, 0, pos.x, pos.y, 0, 0,
                      SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER |
                      (tb_cfg.show_tray ? SWP_SHOWWINDOW : SWP_HIDEWINDOW) );
        update_tooltip_position( icon );
    }
}

static void do_hide_systray(void)
{
    ShowWindow( tray_window, SW_HIDE );
}

static void do_show_systray(void)
{
    SIZE size;

    if (!enable_taskbar)
    {
        size = get_window_size();
        SetWindowPos( tray_window, 0, 0, 0, size.cx, size.cy, SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW );
        return;
    }
    taskbar_show();
}

static LRESULT WINAPI shell_traywnd_proc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam )
{
    LRESULT result;

    /* taskbar mode: painting, mouse, timers and menus are handled in taskbar.c */
    if (enable_taskbar && msg != WM_COPYDATA &&
        taskbar_handle_message( hwnd, msg, wparam, lparam, &result ))
        return result;

    switch (msg)
    {
    case WM_COPYDATA:
        return handle_incoming((HWND)wparam, (COPYDATASTRUCT *)lparam);

    case WM_DISPLAYCHANGE:
        if (!show_systray) do_hide_systray();
        else if (!nb_displayed && !enable_taskbar) do_hide_systray();
        else do_show_systray();
        break;

    case WM_WINDOWPOSCHANGING:
    {
        WINDOWPOS *p = (WINDOWPOS *)lparam;

        if (p->flags & SWP_SHOWWINDOW && (!show_systray || !nb_displayed) && !enable_taskbar)
        {
            TRACE( "WM_WINDOWPOSCHANGING clearing SWP_SHOWWINDOW.\n" );
            p->flags &= ~SWP_SHOWWINDOW;
        }
        break;
    }

    case WM_MOVE:
        update_systray_balloon_position();
        break;

    case WM_CLOSE:
        /* don't destroy the tray window, just hide it */
        ShowWindow( hwnd, SW_HIDE );
        hide_balloon( balloon_icon );
        show_systray = FALSE;
        return 0;

    case WM_COMMAND:
        if (HIWORD(wparam) == BN_CLICKED &&
            (LOWORD(wparam) == TRAY_MINIMIZE_ALL || LOWORD(wparam) == TRAY_MINIMIZE_ALL_UNDO))
            FIXME( "Shell command %u is not supported.\n", LOWORD(wparam) );
        break;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_INITMENUPOPUP:
    case WM_MENUCOMMAND:
        return menu_wndproc(hwnd, msg, wparam, lparam);

    case WM_USER + 0:
        update_systray_balloon_position();
        return 0;

    case WM_USER + 1:
    {
        struct icon *icon;

        LIST_FOR_EACH_ENTRY( icon, &icon_list, struct icon, entry )
        {
            if (!icon->window) continue;
            hide_icon( icon );
            show_icon( icon );
        }

        return 0;
    }

    default:
        return DefWindowProcW( hwnd, msg, wparam, lparam );
    }
    return 0;
}

/* notification posted to the desktop window */
void handle_parent_notify( HWND hwnd, WPARAM wp )
{
    switch (LOWORD(wp))
    {
    case WM_CREATE:
        if (enable_taskbar) taskbar_window_created( hwnd );
        break;
    case WM_DESTROY:
        if (enable_taskbar) taskbar_window_destroyed( hwnd );
        cleanup_systray_window( hwnd );
        break;
    }
    sync_taskbar_buttons();
}

/* this function creates the listener window */
void initialize_systray( BOOL arg_using_root, BOOL arg_enable_shell, BOOL arg_show_systray, BOOL arg_no_tray_items )
{
    shell_traywnd_class.hIcon = LoadIconW( 0, (const WCHAR *)IDI_WINLOGO );
    shell_traywnd_class.hCursor = LoadCursorW( 0, (const WCHAR *)IDC_ARROW );
    tray_icon_class.hIcon = shell_traywnd_class.hIcon;
    tray_icon_class.hCursor = shell_traywnd_class.hCursor;

    icon_cx = GetSystemMetrics( SM_CXSMICON ) + 2*ICON_BORDER;
    icon_cy = GetSystemMetrics( SM_CYSMICON ) + 2*ICON_BORDER;

    if (arg_using_root)
    {
        show_systray = arg_show_systray;
        enable_taskbar = FALSE;
        enable_dock = TRUE;
    }
    else
    {
        show_systray = arg_show_systray && !arg_enable_shell;
        enable_taskbar = arg_enable_shell;
        enable_dock = FALSE;
    }

    no_tray_items = arg_no_tray_items;

    /* register the systray listener window class */
    if (!RegisterClassExW( &shell_traywnd_class ))
    {
        ERR( "Could not register SysTray window class\n" );
        return;
    }
    if (!RegisterClassExW( &tray_icon_class ))
    {
        ERR( "Could not register Wine SysTray window classes\n" );
        return;
    }

    if (enable_taskbar)
    {
        tb_settings_load();

        /* real position and size are set by taskbar_show() */
        tray_window = CreateWindowExW( WS_EX_NOACTIVATE, shell_traywnd_class.lpszClassName, NULL,
                                       WS_POPUP | WS_CLIPCHILDREN, 0, 0, 1, 1, 0, 0, 0, 0 );
    }
    else
    {
        SIZE size = get_window_size();
        tray_window = CreateWindowExW( 0, shell_traywnd_class.lpszClassName, L"", WS_CAPTION | WS_SYSMENU,
                                       CW_USEDEFAULT, CW_USEDEFAULT, size.cx, size.cy, 0, 0, 0, 0 );
        NtUserMessageCall( tray_window, WINE_SYSTRAY_DOCK_INIT, 0, 0, NULL, NtUserSystemTrayCall, FALSE );
    }

    if (!tray_window)
    {
        ERR( "Could not create tray window\n" );
        return;
    }

    if (enable_taskbar)
    {
        taskbar_init( tray_window );
        do_show_systray();
    }
    else do_hide_systray();
}


/* ==========================================================================
 * Merged from taskbar.c (kept in this file so no extra source files are needed)
 * ========================================================================== */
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
 */
#define TIMER_POLL        20
#define TIMER_SYNC        21
#define TIMER_BOOT        22
#define TIMER_TOP         23
#define TOP_MS            60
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

enum { HIT_NONE, HIT_START, HIT_PIN, HIT_APP, HIT_CLOCK, HIT_NOTIF, HIT_DESK, HIT_EDGE, HIT_STATUS };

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

/* notifications / messages button and its flyout */
enum { AC_WIFI, AC_BT, AC_FLIGHT, AC_DND, AC_NIGHT, AC_VPN };
enum { ICO_WIFI, ICO_BT, ICO_FLIGHT, ICO_MOON, ICO_SUN, ICO_SHIELD, ICO_BUBBLE, ICO_SPEAKER, ICO_GEAR, ICO_PENCIL, ICO_BATTERY };
static RECT notif_rc, status_rc;
static BOOL notif_shown, status_shown;
static HWND qs_wnd;
static void sts_paint( HDC dc, COLORREF fg );
static void sts_poll( void );
static void toggle_status_flyout( void );
static int  ac_slider[2] = { 70, 50 };           /* brightness, volume */
static struct ui_canvas behind_cv;       /* what lies under the bar (windows + wallpaper) */
static BOOL behind_valid, behind_in_capture, behind_dirty;
static RECT behind_rc;
static DWORD behind_sig, behind_tick, behind_next_try;
static int  ac_count, ac_unread;
static HWND ac_wnd;
static void ac_draw_icon( HDC dc, int kind, int cx, int cy, COLORREF color, COLORREF behind, int percent );
static void toggle_action_center(void);
static LRESULT CALLBACK ac_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp );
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

/* ---- layout editor (taskbar): drag an element to move it, drag its bottom-right corner to resize ---- */
static BOOL edit_mode, edit_moving, edit_sizing;
static int edit_el = -1;
static POINT edit_last;

static RECT *edit_rect( int el )
{
    switch (el)
    {
    case EL_TB_START: return &start_rc;
    case EL_TB_TRAY:  return &tray_rc;
    case EL_TB_CLOCK: return &clock_rc;
    case EL_TB_NOTIF: return &notif_rc;
    case EL_TB_DESK:  return &desk_rc;
    }
    return NULL;
}

static BOOL edit_el_shown( int el )
{
    switch (el)
    {
    case EL_TB_TRAY:  return tb_cfg.show_tray;
    case EL_TB_CLOCK: return clock_shown;
    case EL_TB_NOTIF: return notif_shown;
    case EL_TB_DESK:  return desk_shown;
    }
    return TRUE;
}

static int edit_pick( int x, int y, BOOL *corner )
{
    int el;

    if (corner) *corner = FALSE;
    for (el = EL_TB_DESK; el >= EL_TB_START; el--)    /* later = drawn on top */
        if (edit_el_shown( el ) && ui_el_hit( edit_rect( el ), x, y, corner )) return el;
    return -1;
}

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
    int sw, sh, full, cross, thick, len, off, gap;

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

    gap = 0;
    if (tb_cfg.bar_float)
    {
        int mg = ui_scale( tb_cfg.bar_margin );

        gap = ui_scale( tb_cfg.bar_gap );
        if (len > full - 2 * mg - ui_scale( 240 )) len = max( ui_scale( 240 ), full - 2 * mg );
        if (len > full) len = full;
        if (off < mg) off = mg;
        if (off + len > full - mg) off = max( 0, full - mg - len );
    }

    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:    SetRect( &bar_rect, off, gap, off + len, gap + thick ); break;
    case TB_EDGE_LEFT:   SetRect( &bar_rect, gap, off, gap + thick, off + len ); break;
    case TB_EDGE_RIGHT:  SetRect( &bar_rect, sw - gap - thick, off, sw - gap, off + len ); break;
    default:             SetRect( &bar_rect, off, sh - gap - thick, off + len, sh - gap ); break;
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
    int n_tray, tray_len = 0, clock_len = 0, desk_len = 0, notif_len = 0, status_len = 0, tail_start, sep_len;
    int start_len, pins_len, avail, begin, pos, fit, count = 0, shown_count, i;
    struct app_item *app;

    if (!tray_wnd || cw <= 0 || ch <= 0) return;
    ensure_buffers();

    icon_sz = cross * 55 / 100;
    icon_sz = max( ui_scale( 16 ), min( ui_scale( 48 ), icon_sz ));
    icon_sz = icon_sz * tb_cfg.icon_scale / 100;
    icon_sz = max( ui_scale( 12 ), min( cross - ui_scale( 4 ), icon_sz ));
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

    notif_shown = tb_cfg.show_notif_btn;
    if (notif_shown) notif_len = horiz ? ui_scale( 38 ) : ui_scale( 30 );

    status_shown = horiz;
    if (status_shown) status_len = ui_scale( 118 );

    tail_start = total - desk_len - notif_len - clock_len - status_len - tray_len;
    if (tail_start < 0) tail_start = 0;

    make_rect( &desk_rc, total - desk_len, desk_len );
    make_rect( &notif_rc, total - desk_len - notif_len, notif_len );
    make_rect( &clock_rc, total - desk_len - notif_len - clock_len, clock_len );
    make_rect( &tray_rc, tail_start, tray_len );
    if (status_shown) make_rect( &status_rc, tail_start + tray_len, status_len ); else SetRectEmpty( &status_rc );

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

    /* layout editor: the user's own offsets / sizes on top of the automatic layout */
    ui_el_apply( EL_TB_START, &start_rc );
    ui_el_apply( EL_TB_TRAY,  &tray_rc );
    if (clock_shown) ui_el_apply( EL_TB_CLOCK, &clock_rc );
    if (notif_shown) ui_el_apply( EL_TB_NOTIF, &notif_rc );
    if (desk_shown)  ui_el_apply( EL_TB_DESK,  &desk_rc );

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

static void draw_bar_picture(void);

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
        if (tb_cfg.show_behind && behind_valid && behind_cv.w == cw && behind_cv.h == ch &&
            EqualRect( &behind_rc, &bar_rect ))
        {
            BitBlt( bg.dc, 0, 0, cw, ch, behind_cv.dc, 0, 0, SRCCOPY );    /* windows + wallpaper under the bar */
        }
        else
        {
            /* snapshot of the wallpaper area that lies under the bar */
            FillRect( bg.dc, &all, GetSysColorBrush( COLOR_DESKTOP ) );
            SetViewportOrgEx( bg.dc, -bar_rect.left, -bar_rect.top, NULL );
            PaintDesktop( bg.dc );
            SetViewportOrgEx( bg.dc, 0, 0, NULL );
        }
        GdiFlush();

        if (tb_cfg.glass) ui_box_blur( &bg, tb_cfg.glass_blur );
        ui_fill( &bg, &all, base, alpha );
    }
    else ui_fill( &bg, &all, base, 255 );

    draw_bar_picture();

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

/* optional taskbar background picture (fill / fit / stretch / tile) blended into the cached background */
static DWORD *barbg_argb;
static WCHAR barbg_path[MAX_PATH];
#define BARBG_SIZE 512

static void draw_bar_picture(void)
{
    int x, y, side, ox, oy, dy = ui_scale( tb_cfg.bar_bg_dy );

    if (!tb_cfg.bar_bg_image[0] || !tb_cfg.bar_bg_alpha) return;
    if (!barbg_argb || lstrcmpW( barbg_path, tb_cfg.bar_bg_image ))
    {
        free( barbg_argb );
        barbg_argb = malloc( (size_t)BARBG_SIZE * BARBG_SIZE * sizeof(DWORD) );
        lstrcpynW( barbg_path, tb_cfg.bar_bg_image, MAX_PATH );
        if (!barbg_argb || !ui_load_image_argb( tb_cfg.bar_bg_image, BARBG_SIZE, barbg_argb ))
        {
            free( barbg_argb );
            barbg_argb = NULL;
            return;
        }
    }
    side = tb_cfg.bar_bg_mode == 1 ? min( cw, ch ) : max( cw, ch );
    if (side < 1) return;
    ox = (cw - side) / 2;
    oy = (ch - side) / 2 + dy;
    for (y = 0; y < ch; y++)
        for (x = 0; x < cw; x++)
        {
            int sx, sy;
            DWORD p, a;

            switch (tb_cfg.bar_bg_mode)
            {
            case 2:  sx = x * BARBG_SIZE / cw; sy = (y - dy) * BARBG_SIZE / ch; break;
            case 3:  sx = (x % ch) * BARBG_SIZE / ch; sy = ((y - dy) % ch + ch) % ch * BARBG_SIZE / ch; break;
            default: sx = (x - ox) * BARBG_SIZE / side; sy = (y - oy) * BARBG_SIZE / side; break;
            }
            if (sx < 0 || sy < 0 || sx >= BARBG_SIZE || sy >= BARBG_SIZE) continue;
            p = barbg_argb[sy * BARBG_SIZE + sx];
            a = (p >> 24) * tb_cfg.bar_bg_alpha / 100;
            p = (p & 0x00ffffff) | (a << 24);
            ui_blend_argb( &bg, x, y, &p, 1, 1 );
        }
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

    if (icon && tb_cfg.icon_shape)
    {
        int pd = max( 2, icon_sz / 6 ), rad = tb_cfg.icon_shape == 1 ? icon_sz + 2 * pd : tb_cfg.icon_shape == 2 ? icon_sz / 3 : 0;
        HBRUSH pb = CreateSolidBrush( ui_blend( tb_base_color(), tb_text_color(), 16 ));
        HBRUSH ob = SelectObject( dc, pb );
        HPEN op = SelectObject( dc, GetStockObject( NULL_PEN ));

        RoundRect( dc, ix - pd, iy - pd, ix + icon_sz + pd + 1, iy + icon_sz + pd + 1, rad, rad );
        SelectObject( dc, op );
        SelectObject( dc, ob );
        DeleteObject( pb );
    }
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
    if (status_shown)
    {
        a = state_alpha( HIT_STATUS, 0, NULL, qs_wnd && IsWindowVisible( qs_wnd ));
        if (a) ui_fill( &bb, &status_rc, fg, a );
    }
    if (notif_shown)
    {
        a = state_alpha( HIT_NOTIF, 0, NULL, ac_wnd && IsWindowVisible( ac_wnd ));
        if (a) ui_fill( &bb, &notif_rc, fg, a );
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
    if (status_shown) sts_paint( bb.dc, fg );
    if (notif_shown)
    {
        int ncx = (notif_rc.left + notif_rc.right) / 2, ncy = (notif_rc.top + notif_rc.bottom) / 2;

        ac_draw_icon( bb.dc, ICO_BUBBLE, ncx, ncy, fg, fg, 0 );
        if (ac_unread)
        {
            WCHAR num[8];
            RECT br;
            HBRUSH nb = CreateSolidBrush( tb_cfg.accent ), onb = SelectObject( bb.dc, nb );
            HPEN np = SelectObject( bb.dc, GetStockObject( NULL_PEN ) );

            SetRect( &br, ncx + ui_scale( 2 ), ncy - ui_scale( 15 ), ncx + ui_scale( 16 ), ncy - ui_scale( 1 ) );
            Ellipse( bb.dc, br.left, br.top, br.right + 1, br.bottom + 1 );
            SelectObject( bb.dc, np );
            SelectObject( bb.dc, onb );
            DeleteObject( nb );
            if (ac_unread > 9) lstrcpyW( num, L"9+" ); else wsprintfW( num, L"%d", ac_unread );
            SelectObject( bb.dc, font_small );
            SetTextColor( bb.dc, RGB(255,255,255) );
            DrawTextW( bb.dc, num, -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
            SetTextColor( bb.dc, fg );
            SelectObject( bb.dc, font_ui );
        }
    }
    SelectObject( bb.dc, old_font );

    if (edit_mode)
    {
        static const WCHAR hint[] = L"Layout editor: drag to move, drag a corner to resize, right-click for options";
        HBRUSH frame = CreateSolidBrush( tb_cfg.accent ), hb = CreateSolidBrush( RGB(255,255,255) );
        int el;

        for (el = EL_TB_START; el <= EL_TB_DESK; el++)
        {
            RECT e = *edit_rect( el ), hnd;
            int hs = ui_scale( 8 );

            if (!edit_el_shown( el ) || IsRectEmpty( &e )) continue;
            FrameRect( bb.dc, &e, frame );
            if (el == edit_el) { InflateRect( &e, -1, -1 ); FrameRect( bb.dc, &e, frame ); }
            SetRect( &hnd, e.right - hs, e.bottom - hs, e.right, e.bottom );
            FillRect( bb.dc, &hnd, hb );
            FrameRect( bb.dc, &hnd, frame );
        }
        DeleteObject( frame );
        DeleteObject( hb );
        if (tb_is_horizontal() && cw > ui_scale( 520 ))
        {
            RECT t;

            SetRect( &t, ui_scale( 4 ), 0, cw, ui_scale( 14 ) );
            SetBkMode( bb.dc, TRANSPARENT );
            SetTextColor( bb.dc, tb_cfg.accent );
            SelectObject( bb.dc, font_small );
            DrawTextW( bb.dc, hint, -1, &t, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX );
        }
    }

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

    if (!IsWindowVisible( hwnd ) || IsIconic( hwnd ) || !IsZoomed( hwnd )) return TRUE;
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
    if (wr.left == mr.left && wr.top == mr.top && wr.right == mr.right && wr.bottom == mr.bottom) return TRUE;

    /* the frame is part of the window rect: push it just past the screen so only the client shows */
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
    if (status_shown && PtInRect( &status_rc, pt )) { h->kind = HIT_STATUS; return; }
    if (clock_shown && PtInRect( &clock_rc, pt )) { h->kind = HIT_CLOCK; return; }
    if (notif_shown && PtInRect( &notif_rc, pt )) { h->kind = HIT_NOTIF; return; }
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

static void position_flyout( HWND flyout, const RECT *anchor )
{
    RECT fr, work;
    int w, h, x, y, sw, sh;

    GetWindowRect( flyout, &fr );
    w = fr.right - fr.left;
    h = fr.bottom - fr.top;
    get_screen_size( &sw, &sh );

    switch (tb_cfg.edge)
    {
    case TB_EDGE_TOP:   y = bar_rect.bottom + 4; x = anchor->right + bar_rect.left - w; break;
    case TB_EDGE_LEFT:  x = bar_rect.right + 4;  y = anchor->bottom + bar_rect.top - h; break;
    case TB_EDGE_RIGHT: x = bar_rect.left - w - 4; y = anchor->bottom + bar_rect.top - h; break;
    default:            y = bar_rect.top - h - 4; x = anchor->right + bar_rect.left - w; break;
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
    position_flyout( cal_wnd, &clock_rc );
    ShowWindow( cal_wnd, SW_SHOW );
    SetForegroundWindow( cal_wnd );
    invalidate_rect( &clock_rc );
}

/* ------------------------------------------------------------------ */
/* Action Center: notification history + quick actions flyout           */
/* ------------------------------------------------------------------ */

#define AC_MAX        30
#define AC_TILES      6
#define AC_REG_KEY    L"Software\\Wine\\Explorer\\Taskbar"


struct ac_notif { WCHAR title[64]; WCHAR text[256]; SYSTEMTIME time; };

static struct ac_notif ac_list[AC_MAX];
static BOOL ac_state[AC_TILES] = { TRUE, TRUE, FALSE, FALSE, FALSE, FALSE };
static BOOL ac_loaded;
static int  ac_drag = -1, ac_hot = -1;

static const WCHAR *const ac_tile_names[AC_TILES] =
    { L"Wi-Fi", L"Bluetooth", L"Flight mode", L"Do not disturb", L"Night light", L"VPN" };

struct ac_layout
{
    RECT clear, empty, card[3], tile[AC_TILES], slider[2], footer, gear, pencil;
    int  ncards, w, h;
};

static void ac_load(void)
{
    HKEY key;
    DWORD v, size = sizeof(v), type;
    int i;

    if (ac_loaded) return;
    ac_loaded = TRUE;
    if (RegOpenKeyExW( HKEY_CURRENT_USER, AC_REG_KEY, 0, KEY_READ, &key )) return;
    if (!RegQueryValueExW( key, L"AcStates", NULL, &type, (BYTE *)&v, &size ) && type == REG_DWORD)
        for (i = 0; i < AC_TILES; i++) ac_state[i] = (v >> i) & 1;
    size = sizeof(v);
    if (!RegQueryValueExW( key, L"AcBrightness", NULL, &type, (BYTE *)&v, &size ) && type == REG_DWORD && v <= 100) ac_slider[0] = v;
    size = sizeof(v);
    if (!RegQueryValueExW( key, L"AcVolume", NULL, &type, (BYTE *)&v, &size ) && type == REG_DWORD && v <= 100) ac_slider[1] = v;
    RegCloseKey( key );
}

static void ac_save(void)
{
    HKEY key;
    DWORD v = 0;
    int i;

    for (i = 0; i < AC_TILES; i++) if (ac_state[i]) v |= 1u << i;
    if (RegCreateKeyExW( HKEY_CURRENT_USER, AC_REG_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL )) return;
    RegSetValueExW( key, L"AcStates", 0, REG_DWORD, (const BYTE *)&v, sizeof(v) );
    v = ac_slider[0];
    RegSetValueExW( key, L"AcBrightness", 0, REG_DWORD, (const BYTE *)&v, sizeof(v) );
    v = ac_slider[1];
    RegSetValueExW( key, L"AcVolume", 0, REG_DWORD, (const BYTE *)&v, sizeof(v) );
    RegCloseKey( key );
}

/* best effort: sets the wave-out volume if winmm can do it in this Wine */
static void ac_apply_volume(void)
{
    LRESULT (WINAPI *set_volume)( HANDLE, DWORD );
    HMODULE mm = LoadLibraryW( L"winmm.dll" );
    DWORD v = (DWORD)ac_slider[1] * 0xffff / 100;

    if (!mm) return;
    set_volume = (void *)GetProcAddress( mm, "waveOutSetVolume" );
    if (set_volume) set_volume( NULL, v | (v << 16) );
    FreeLibrary( mm );
}

static void ac_do_layout( struct ac_layout *L )
{
    int m = ui_scale( 12 ), g = ui_scale( 8 ), w = ui_scale( 364 ), y = m, i;
    int tw = (w - 2 * m - 2 * g) / 3, th = ui_scale( 66 ), sh = ui_scale( 34 );

    memset( L, 0, sizeof(*L) );
    L->w = w;
    SetRect( &L->clear, w - m - ui_scale( 84 ), y, w - m, y + ui_scale( 26 ) );
    y += ui_scale( 32 );
    L->ncards = min( ac_count, 3 );
    if (!L->ncards)
    {
        SetRect( &L->empty, m, y, w - m, y + ui_scale( 36 ) );
        y += ui_scale( 36 ) + g;
    }
    for (i = 0; i < L->ncards; i++)
    {
        SetRect( &L->card[i], m, y, w - m, y + ui_scale( 58 ) );
        y += ui_scale( 58 ) + g;
    }
    y += g;
    for (i = 0; i < AC_TILES; i++)
        SetRect( &L->tile[i], m + (i % 3) * (tw + g), y + (i / 3) * (th + g),
                 m + (i % 3) * (tw + g) + tw, y + (i / 3) * (th + g) + th );
    y += 2 * th + g + ui_scale( 14 );
    for (i = 0; i < 2; i++)
    {
        SetRect( &L->slider[i], m + ui_scale( 40 ), y, w - m - ui_scale( 10 ), y + sh );
        y += sh + g;
    }
    y += g;
    SetRect( &L->footer, 0, y, w, y + ui_scale( 50 ) );
    SetRect( &L->gear, w - m - ui_scale( 36 ), y + ui_scale( 7 ), w - m, y + ui_scale( 43 ) );
    SetRect( &L->pencil, w - m - ui_scale( 80 ), y + ui_scale( 7 ), w - m - ui_scale( 44 ), y + ui_scale( 43 ) );
    L->h = y + ui_scale( 50 );
}

/* simple vector glyphs, centred on (cx, cy), roughly 20 px at 100 % scale */
static void ac_draw_icon( HDC dc, int kind, int cx, int cy, COLORREF color, COLORREF behind, int percent )
{
    int k = ui_scale( 100 );
    HPEN pen = CreatePen( PS_SOLID, max( 1, ui_scale( 2 ) ), color ), old_pen = SelectObject( dc, pen );
    HBRUSH fill = CreateSolidBrush( color ), old_brush = SelectObject( dc, GetStockObject( NULL_BRUSH ) );
    POINT pt[8];
    int i, r;

#define P(v) ((v) * k / 100)
    switch (kind)
    {
    case ICO_WIFI:
        for (r = 5; r <= 13; r += 4)
        {
            int c = cy + P(6), d = P(r) * 7 / 10;
            Arc( dc, cx - P(r) * 11 / 10, c - P(r) * 11 / 10, cx + P(r) * 11 / 10, c + P(r) * 11 / 10,
                 cx + d, c - d, cx - d, c - d );
        }
        SelectObject( dc, fill );
        Ellipse( dc, cx - P(2), cy + P(4), cx + P(2) + 1, cy + P(8) + 1 );
        break;
    case ICO_BT:
    {
        static const int bt[6][2] = { {-5,-4}, {5,4}, {0,8}, {0,-8}, {5,-4}, {-5,4} };
        for (i = 0; i < 6; i++) { pt[i].x = cx + P(bt[i][0]); pt[i].y = cy + P(bt[i][1]); }
        Polyline( dc, pt, 6 );
        break;
    }
    case ICO_FLIGHT:
        MoveToEx( dc, cx, cy - P(9), NULL ); LineTo( dc, cx, cy + P(9) );
        MoveToEx( dc, cx - P(9), cy + P(3), NULL ); LineTo( dc, cx, cy - P(3) ); LineTo( dc, cx + P(9), cy + P(3) );
        MoveToEx( dc, cx - P(4), cy + P(9), NULL ); LineTo( dc, cx, cy + P(6) ); LineTo( dc, cx + P(4), cy + P(9) );
        break;
    case ICO_MOON:
    {
        HBRUSH b2 = CreateSolidBrush( behind );
        HPEN np = CreatePen( PS_NULL, 0, 0 );
        SelectObject( dc, fill ); SelectObject( dc, np );
        Ellipse( dc, cx - P(8), cy - P(8), cx + P(8), cy + P(8) );
        SelectObject( dc, b2 );
        Ellipse( dc, cx - P(2), cy - P(11), cx + P(14), cy + P(5) );
        SelectObject( dc, pen );
        DeleteObject( np ); DeleteObject( b2 );
        break;
    }
    case ICO_SUN:
        Ellipse( dc, cx - P(4), cy - P(4), cx + P(4) + 1, cy + P(4) + 1 );
        for (i = 0; i < 8; i++)
        {
            static const int d[8][2] = { {1,0},{1,1},{0,1},{-1,1},{-1,0},{-1,-1},{0,-1},{1,-1} };
            int dx = d[i][0], dy = d[i][1];
            int a = P(7), b = P(10);
            if (dx && dy) { a = P(5); b = P(7); }
            MoveToEx( dc, cx + dx * a, cy + dy * a, NULL );
            LineTo( dc, cx + dx * b, cy + dy * b );
        }
        break;
    case ICO_SHIELD:
    {
        static const int sh[7][2] = { {0,-9}, {8,-5}, {8,2}, {0,9}, {-8,2}, {-8,-5}, {0,-9} };
        for (i = 0; i < 7; i++) { pt[i].x = cx + P(sh[i][0]); pt[i].y = cy + P(sh[i][1]); }
        Polyline( dc, pt, 7 );
        MoveToEx( dc, cx - P(3), cy, NULL ); LineTo( dc, cx + P(3), cy );
        break;
    }
    case ICO_BUBBLE:
    {
        POINT b[9] = { {-8,-7}, {8,-7}, {8,3}, {1,3}, {-3,8}, {-3,3}, {-8,3}, {-8,-7}, {-8,-7} };
        for (i = 0; i < 8; i++) { b[i].x = cx + P(b[i].x); b[i].y = cy + P(b[i].y); }
        Polyline( dc, b, 8 );
        break;
    }
    case ICO_SPEAKER:
    {
        static const int sp[6][2] = { {-8,-3}, {-4,-3}, {1,-8}, {1,8}, {-4,3}, {-8,3} };
        for (i = 0; i < 6; i++) { pt[i].x = cx + P(sp[i][0]); pt[i].y = cy + P(sp[i][1]); }
        Polygon( dc, pt, 6 );
        Arc( dc, cx - P(2), cy - P(6), cx + P(10), cy + P(6), cx + P(4), cy - P(5), cx + P(4), cy + P(5) );
        break;
    }
    case ICO_GEAR:
        Ellipse( dc, cx - P(5), cy - P(5), cx + P(5) + 1, cy + P(5) + 1 );
        for (i = 0; i < 8; i++)
        {
            static const int d[8][2] = { {1,0},{1,1},{0,1},{-1,1},{-1,0},{-1,-1},{0,-1},{1,-1} };
            int a = d[i][0] && d[i][1] ? 5 : 7, b = d[i][0] && d[i][1] ? 7 : 10;
            MoveToEx( dc, cx + d[i][0] * P(a), cy + d[i][1] * P(a), NULL );
            LineTo( dc, cx + d[i][0] * P(b), cy + d[i][1] * P(b) );
        }
        break;
    case ICO_PENCIL:
    {
        static const int pc[6][2] = { {-7,7}, {-7,3}, {3,-7}, {7,-3}, {-3,7}, {-7,7} };
        for (i = 0; i < 6; i++) { pt[i].x = cx + P(pc[i][0]); pt[i].y = cy + P(pc[i][1]); }
        Polyline( dc, pt, 6 );
        break;
    }
    case ICO_BATTERY:
    {
        RECT body = { cx - P(11), cy - P(6), cx + P(10), cy + P(6) }, in;
        Rectangle( dc, body.left, body.top, body.right, body.bottom );
        Rectangle( dc, body.right, cy - P(3), body.right + P(2), cy + P(3) );
        in = body;
        InflateRect( &in, -P(3), -P(3) );
        in.right = in.left + (in.right - in.left) * max( 0, min( 100, percent ) ) / 100;
        if (in.right > in.left) FillRect( dc, &in, fill );
        break;
    }
    }
#undef P
    SelectObject( dc, old_brush );
    SelectObject( dc, old_pen );
    DeleteObject( pen );
    DeleteObject( fill );
}

static void ac_round( HDC dc, const RECT *rc, COLORREF color, int radius )
{
    HBRUSH b = CreateSolidBrush( color ), ob = SelectObject( dc, b );
    HPEN op = SelectObject( dc, GetStockObject( NULL_PEN ) );

    RoundRect( dc, rc->left, rc->top, rc->right + 1, rc->bottom + 1, radius * 2, radius * 2 );
    SelectObject( dc, op );
    SelectObject( dc, ob );
    DeleteObject( b );
}

static void ac_battery_text( WCHAR *out, int len, int *percent )
{
    SYSTEM_POWER_STATUS ps;

    *percent = 100;
    lstrcpynW( out, L"Plugged in", len );
    if (!GetSystemPowerStatus( &ps ) || ps.BatteryLifePercent > 100) return;
    *percent = ps.BatteryLifePercent;
    wsprintfW( out, L"%d%%", ps.BatteryLifePercent );
}

static void ac_paint( HWND hwnd, HDC hdc )
{
    RECT rc, r;
    struct ac_layout L;
    HDC dc;
    HBITMAP bmp, old_bmp;
    HGDIOBJ old_font;
    COLORREF base = tb_base_color(), fg = tb_text_color(), bgc = ui_blend( base, fg, 6 );
    COLORREF off = ui_blend( bgc, fg, 9 ), on = tb_cfg.accent, sub = ui_blend( fg, bgc, 40 );
    WCHAR t[300];
    int i, pct, k;

    GetClientRect( hwnd, &rc );
    ac_do_layout( &L );
    dc = CreateCompatibleDC( hdc );
    bmp = CreateCompatibleBitmap( hdc, rc.right, rc.bottom );
    old_bmp = SelectObject( dc, bmp );
    {
        HBRUSH b = CreateSolidBrush( bgc );
        FillRect( dc, &rc, b );
        DeleteObject( b );
    }
    SetBkMode( dc, TRANSPARENT );
    old_font = SelectObject( dc, font_ui );

    /* header */
    SetTextColor( dc, fg );
    SetRect( &r, ui_scale( 14 ), L.clear.top, L.clear.left, L.clear.bottom );
    DrawTextW( dc, L"Notifications", -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
    if (ac_count)
    {
        SetTextColor( dc, on );
        DrawTextW( dc, L"Clear all", -1, &L.clear, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
    }

    if (!ac_count)
    {
        SetTextColor( dc, sub );
        DrawTextW( dc, L"No new notifications", -1, &L.empty, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
    }
    for (i = 0; i < L.ncards; i++)
    {
        const struct ac_notif *n = &ac_list[i];
        RECT tr;

        ac_round( dc, &L.card[i], off, ui_scale( 6 ) );
        ac_draw_icon( dc, ICO_BUBBLE, L.card[i].left + ui_scale( 22 ), (L.card[i].top + L.card[i].bottom) / 2, fg, off, 0 );
        GetTimeFormatW( LOCALE_USER_DEFAULT, TIME_NOSECONDS, &n->time, NULL, t, ARRAY_SIZE(t) );
        SetRect( &tr, L.card[i].left + ui_scale( 42 ), L.card[i].top + ui_scale( 6 ), L.card[i].right - ui_scale( 10 ), L.card[i].top + ui_scale( 26 ) );
        SetTextColor( dc, sub );
        SelectObject( dc, font_small );
        DrawTextW( dc, t, -1, &tr, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX );
        SelectObject( dc, font_ui );
        SetTextColor( dc, fg );
        tr.right -= ui_scale( 64 );
        DrawTextW( dc, n->title[0] ? n->title : L"Notification", -1, &tr, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
        SetRect( &tr, L.card[i].left + ui_scale( 42 ), L.card[i].top + ui_scale( 26 ), L.card[i].right - ui_scale( 10 ), L.card[i].bottom - ui_scale( 4 ) );
        SetTextColor( dc, sub );
        SelectObject( dc, font_small );
        DrawTextW( dc, n->text, -1, &tr, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX );
        SelectObject( dc, font_ui );
    }

    /* quick action tiles */
    for (i = 0; i < AC_TILES; i++)
    {
        static const int ico[AC_TILES] = { ICO_WIFI, ICO_BT, ICO_FLIGHT, ICO_MOON, ICO_SUN, ICO_SHIELD };
        COLORREF tile = ac_state[i] ? on : (i == ac_hot ? ui_blend( off, fg, 8 ) : off);
        COLORREF tc = ac_state[i] ? RGB(255,255,255) : fg;

        ac_round( dc, &L.tile[i], tile, ui_scale( 8 ) );
        ac_draw_icon( dc, ico[i], L.tile[i].left + ui_scale( 24 ), L.tile[i].top + ui_scale( 22 ), tc, tile, 0 );
        SetTextColor( dc, tc );
        SetRect( &r, L.tile[i].left + ui_scale( 12 ), L.tile[i].top + ui_scale( 38 ), L.tile[i].right - ui_scale( 6 ), L.tile[i].bottom - ui_scale( 4 ) );
        DrawTextW( dc, ac_tile_names[i], -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
    }

    /* sliders */
    for (i = 0; i < 2; i++)
    {
        int cy = (L.slider[i].top + L.slider[i].bottom) / 2, x;
        RECT track = { L.slider[i].left, cy - ui_scale( 2 ), L.slider[i].right, cy + ui_scale( 2 ) + 1 }, done = track;

        ac_draw_icon( dc, i ? ICO_SPEAKER : ICO_SUN, ui_scale( 26 ), cy, fg, bgc, 0 );
        ac_round( dc, &track, ui_blend( bgc, fg, 18 ), ui_scale( 2 ) );
        x = track.left + (track.right - track.left) * ac_slider[i] / 100;
        done.right = x;
        ac_round( dc, &done, on, ui_scale( 2 ) );
        k = ui_scale( 8 );
        {
            HBRUSH b = CreateSolidBrush( RGB(255,255,255) ), ob = SelectObject( dc, b );
            HPEN pn = CreatePen( PS_SOLID, 1, ui_blend( bgc, fg, 35 ) ), op = SelectObject( dc, pn );
            Ellipse( dc, x - k, cy - k, x + k, cy + k );
            SelectObject( dc, op ); SelectObject( dc, ob );
            DeleteObject( b ); DeleteObject( pn );
        }
    }

    /* footer: battery + edit + settings */
    {
        RECT line = L.footer;
        HBRUSH b = CreateSolidBrush( ui_blend( bgc, fg, 4 ) );

        FillRect( dc, &line, b );
        DeleteObject( b );
    }
    ac_battery_text( t, ARRAY_SIZE(t), &pct );
    ac_draw_icon( dc, ICO_BATTERY, ui_scale( 36 ), (L.footer.top + L.footer.bottom) / 2, fg, bgc, pct );
    SetTextColor( dc, fg );
    SetRect( &r, ui_scale( 60 ), L.footer.top, L.pencil.left, L.footer.bottom );
    DrawTextW( dc, t, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
    ac_draw_icon( dc, ICO_PENCIL, (L.pencil.left + L.pencil.right) / 2, (L.pencil.top + L.pencil.bottom) / 2, fg, bgc, 0 );
    ac_draw_icon( dc, ICO_GEAR, (L.gear.left + L.gear.right) / 2, (L.gear.top + L.gear.bottom) / 2, fg, bgc, 0 );

    /* border */
    {
        HBRUSH b = CreateSolidBrush( ui_blend( bgc, fg, 25 ) );
        FrameRect( dc, &rc, b );
        DeleteObject( b );
    }

    SelectObject( dc, old_font );
    BitBlt( hdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY );
    SelectObject( dc, old_bmp );
    DeleteObject( bmp );
    DeleteDC( dc );
}

static void ac_changed(void)
{
    if (tray_wnd && notif_shown) invalidate_rect( &notif_rc );
    if (ac_wnd && IsWindowVisible( ac_wnd ))
    {
        struct ac_layout L;
        ac_do_layout( &L );
        SetWindowPos( ac_wnd, NULL, 0, 0, L.w, L.h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE );
        InvalidateRect( ac_wnd, NULL, FALSE );
    }
}

/* called when a tray balloon is about to be shown */
static void ac_record( const WCHAR *title, const WCHAR *text )
{
    if (!text || !text[0]) return;
    if (!title) title = L"";
    if (ac_count && !lstrcmpW( ac_list[0].text, text ) && !lstrcmpW( ac_list[0].title, title )) return;
    memmove( &ac_list[1], &ac_list[0], (AC_MAX - 1) * sizeof(ac_list[0]) );
    lstrcpynW( ac_list[0].title, title, ARRAY_SIZE(ac_list[0].title) );
    lstrcpynW( ac_list[0].text, text, ARRAY_SIZE(ac_list[0].text) );
    GetLocalTime( &ac_list[0].time );
    if (ac_count < AC_MAX) ac_count++;
    ac_unread++;
    ac_changed();
}

static BOOL ac_dnd(void)
{
    ac_load();
    return ac_state[AC_DND];
}

static void ac_slider_set( const struct ac_layout *L, int i, int x )
{
    int v = (x - L->slider[i].left) * 100 / max( 1, L->slider[i].right - L->slider[i].left );

    v = max( 0, min( 100, v ));
    if (v == ac_slider[i]) return;
    ac_slider[i] = v;
    InvalidateRect( ac_wnd, &L->slider[i], FALSE );
}

static LRESULT CALLBACK ac_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    struct ac_layout L;
    POINT pt = { (short)LOWORD( lp ), (short)HIWORD( lp ) };
    int i;

    switch (msg)
    {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint( hwnd, &ps );
        ac_paint( hwnd, hdc );
        EndPaint( hwnd, &ps );
        return 0;
    }
    case WM_MOUSEMOVE:
        ac_do_layout( &L );
        if (ac_drag >= 0) { ac_slider_set( &L, ac_drag, pt.x ); return 0; }
        for (i = 0; i < AC_TILES; i++) if (PtInRect( &L.tile[i], pt )) break;
        if (i == AC_TILES) i = -1;
        if (i != ac_hot) { ac_hot = i; InvalidateRect( hwnd, NULL, FALSE ); }
        return 0;
    case WM_LBUTTONDOWN:
        ac_do_layout( &L );
        for (i = 0; i < AC_TILES; i++)
            if (PtInRect( &L.tile[i], pt ))
            {
                ac_state[i] = !ac_state[i];
                if (i == AC_FLIGHT && ac_state[i]) ac_state[AC_WIFI] = ac_state[AC_BT] = FALSE;
                ac_save();
                InvalidateRect( hwnd, NULL, FALSE );
                return 0;
            }
        for (i = 0; i < 2; i++)
        {
            RECT hit = L.slider[i];
            InflateRect( &hit, ui_scale( 10 ), 0 );
            if (PtInRect( &hit, pt )) { ac_drag = i; SetCapture( hwnd ); ac_slider_set( &L, i, pt.x ); return 0; }
        }
        if (ac_count && PtInRect( &L.clear, pt )) { ac_count = 0; ac_changed(); return 0; }
        for (i = 0; i < L.ncards; i++)
            if (PtInRect( &L.card[i], pt ))
            {
                memmove( &ac_list[i], &ac_list[i + 1], (AC_MAX - 1 - i) * sizeof(ac_list[0]) );
                ac_count--;
                ac_changed();
                return 0;
            }
        if (PtInRect( &L.gear, pt ) || PtInRect( &L.pencil, pt ))
        {
            ShowWindow( hwnd, SW_HIDE );
            show_settings_window( NULL, SETTINGS_PAGE_TASKBAR );
        }
        return 0;
    case WM_LBUTTONUP:
        if (ac_drag >= 0)
        {
            if (ac_drag == 1) ac_apply_volume();
            ac_drag = -1;
            ReleaseCapture();
            ac_save();
        }
        return 0;
    case WM_CAPTURECHANGED:
        ac_drag = -1;
        return 0;
    case WM_ACTIVATE:
        if (LOWORD( wp ) == WA_INACTIVE) { ShowWindow( hwnd, SW_HIDE ); if (tray_wnd) invalidate_rect( &notif_rc ); }
        return 0;
    case WM_CLOSE:
        ShowWindow( hwnd, SW_HIDE );
        return 0;
    case WM_DESTROY:
        if (ac_wnd == hwnd) ac_wnd = NULL;
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

/* ------------------------------------------------------------------ */
/* status icons on the bar: Wi-Fi / network, volume, battery            */
/* (read from Android's /sys and /proc through the Z: drive when they   */
/*  are there, otherwise from Windows)                                  */
/* ------------------------------------------------------------------ */
static struct
{
    int battery;              /* -1 = no battery */
    BOOL charging;
    int net;                  /* 0 not connected, 1 connected (wired / mobile), 2 Wi-Fi */
    int bars;                 /* Wi-Fi signal, 0..4 */
    int volume;               /* 0..100 */
    BOOL muted;
} sts = { -1, FALSE, 1, 4, 50, FALSE };
static int qs_drag;

static BOOL sts_read_file( const WCHAR *path, char *buf, int len )
{
    HANDLE f = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
    DWORD n = 0;

    buf[0] = 0;
    if (f == INVALID_HANDLE_VALUE) return FALSE;
    if (!ReadFile( f, buf, len - 1, &n, NULL )) n = 0;
    CloseHandle( f );
    buf[n] = 0;
    return n > 0;
}

static void sts_poll( void )
{
    char b[512];
    SYSTEM_POWER_STATUS ps;
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int bat = -1, net = 0, bars = 0;
    BOOL chg = FALSE, found_sys = FALSE, wifi = FALSE;

    if (sts_read_file( L"Z:\\sys\\class\\power_supply\\battery\\capacity", b, sizeof(b) ) && b[0] >= '0' && b[0] <= '9')
    {
        bat = atoi( b );
        if (sts_read_file( L"Z:\\sys\\class\\power_supply\\battery\\status", b, sizeof(b) ))
            chg = !strncmp( b, "Charging", 8 ) || !strncmp( b, "Full", 4 );
    }
    else if (GetSystemPowerStatus( &ps ) && ps.BatteryLifePercent <= 100)
    {
        bat = ps.BatteryLifePercent;
        chg = (ps.ACLineStatus == 1);
    }
    h = FindFirstFileW( L"Z:\\sys\\class\\net\\*", &fd );
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            WCHAR p[MAX_PATH];

            if (fd.cFileName[0] == '.' || !lstrcmpiW( fd.cFileName, L"lo" )) continue;
            found_sys = TRUE;
            wsprintfW( p, L"Z:\\sys\\class\\net\\%s\\operstate", fd.cFileName );
            if (sts_read_file( p, b, sizeof(b) ) && (!strncmp( b, "up", 2 ) || !strncmp( b, "unknown", 7 )))
            {
                net = 1;
                if (!_wcsnicmp( fd.cFileName, L"wlan", 4 ) || !_wcsnicmp( fd.cFileName, L"wifi", 4 )) { net = 2; wifi = TRUE; }
            }
        } while (FindNextFileW( h, &fd ) && net < 2);
        FindClose( h );
    }
    if (!found_sys) net = 1;                      /* no /sys: assume the host network works */
    if (wifi)
    {
        bars = 4;
        if (sts_read_file( L"Z:\\proc\\net\\wireless", b, sizeof(b) ))
        {
            char *line = strchr( b, '\n' );

            if (line) line = strchr( line + 1, '\n' );       /* skip the two header lines */
            if (line && (line = strchr( line + 1, ':' )))
            {
                char *e;
                double q;

                strtol( line + 1, &e, 10 );                    /* status */
                q = strtod( e, &e );                           /* link quality, 0..70 */
                bars = q <= 0 ? 1 : q >= 55 ? 4 : q >= 40 ? 3 : q >= 25 ? 2 : 1;
            }
        }
    }
    sts.volume = ac_slider[1];
    if (bat != sts.battery || chg != sts.charging || net != sts.net || bars != sts.bars)
    {
        sts.battery = bat; sts.charging = chg; sts.net = net; sts.bars = bars;
        if (tray_wnd) invalidate_rect( &status_rc );
        if (qs_wnd && IsWindowVisible( qs_wnd )) InvalidateRect( qs_wnd, NULL, FALSE );
    }
}

static void sts_draw_wifi( HDC dc, int cx, int cy, COLORREF fg, COLORREF dim )
{
    int i, bw = ui_scale( 3 ), gap = ui_scale( 2 ), h0 = ui_scale( 4 ), step = ui_scale( 3 );
    int x = cx - (4 * bw + 3 * gap) / 2, base = cy + ui_scale( 7 );
    int on = sts.net == 0 ? 0 : (sts.net == 2 ? sts.bars : 4);

    for (i = 0; i < 4; i++)
    {
        RECT r;
        HBRUSH b = CreateSolidBrush( i < on ? fg : dim );

        SetRect( &r, x + i * (bw + gap), base - h0 - i * step, x + i * (bw + gap) + bw, base );
        FillRect( dc, &r, b );
        DeleteObject( b );
    }
    if (!sts.net)
    {
        HPEN p = CreatePen( PS_SOLID, ui_scale( 2 ), RGB(220,70,70) );
        HGDIOBJ op = SelectObject( dc, p );

        MoveToEx( dc, cx - ui_scale( 8 ), cy - ui_scale( 7 ), NULL );
        LineTo( dc, cx + ui_scale( 8 ), cy + ui_scale( 8 ) );
        SelectObject( dc, op );
        DeleteObject( p );
    }
}

static void sts_draw_speaker( HDC dc, int cx, int cy, COLORREF fg, BOOL muted, int vol )
{
    POINT pt[6];
    HBRUSH b = CreateSolidBrush( fg ), ob = SelectObject( dc, b );
    HPEN p = CreatePen( PS_SOLID, max( 1, ui_scale( 1 ) ), fg ), op = SelectObject( dc, p );
    int u = ui_scale( 1 ), x0 = cx - 8 * u;

    pt[0].x = x0;           pt[0].y = cy - 3 * u;
    pt[1].x = x0 + 4 * u;   pt[1].y = cy - 3 * u;
    pt[2].x = x0 + 9 * u;   pt[2].y = cy - 7 * u;
    pt[3].x = x0 + 9 * u;   pt[3].y = cy + 7 * u;
    pt[4].x = x0 + 4 * u;   pt[4].y = cy + 3 * u;
    pt[5].x = x0;           pt[5].y = cy + 3 * u;
    Polygon( dc, pt, 6 );
    SelectObject( dc, ob );
    SelectObject( dc, GetStockObject( NULL_BRUSH ) );
    if (!muted && vol > 0) Arc( dc, x0 + 4 * u, cy - 4 * u, x0 + 14 * u, cy + 4 * u, x0 + 9 * u, cy - 4 * u, x0 + 9 * u, cy + 4 * u );
    if (!muted && vol > 50) Arc( dc, x0 + 3 * u, cy - 8 * u, x0 + 19 * u, cy + 8 * u, x0 + 9 * u, cy - 8 * u, x0 + 9 * u, cy + 8 * u );
    if (muted)
    {
        MoveToEx( dc, x0 + 12 * u, cy - 4 * u, NULL ); LineTo( dc, x0 + 18 * u, cy + 4 * u );
        MoveToEx( dc, x0 + 18 * u, cy - 4 * u, NULL ); LineTo( dc, x0 + 12 * u, cy + 4 * u );
    }
    SelectObject( dc, op );
    DeleteObject( b );
    DeleteObject( p );
}

static void sts_draw_battery( HDC dc, int cx, int cy, COLORREF fg, COLORREF dim, int pct, BOOL chg )
{
    int u = ui_scale( 1 ), w = 20 * u, h = 10 * u;
    RECT body, fill, tip;
    HBRUSH b;
    COLORREF col = pct <= 15 && !chg ? RGB(220,70,70) : fg;

    SetRect( &body, cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2 );
    b = CreateSolidBrush( dim ); FrameRect( dc, &body, b ); DeleteObject( b );
    SetRect( &tip, body.right, cy - 2 * u, body.right + 2 * u, cy + 2 * u );
    b = CreateSolidBrush( dim ); FillRect( dc, &tip, b ); DeleteObject( b );
    fill = body;
    InflateRect( &fill, -2 * u, -2 * u );
    fill.right = fill.left + (fill.right - fill.left) * max( 0, min( 100, pct ) ) / 100;
    if (fill.right > fill.left) { b = CreateSolidBrush( col ); FillRect( dc, &fill, b ); DeleteObject( b ); }
    if (chg)
    {
        POINT bolt[6] = { {2,-5},{-3,1},{0,1},{-2,5},{3,-1},{0,-1} };
        HBRUSH bb2 = CreateSolidBrush( RGB(250,200,40) ), ob = SelectObject( dc, bb2 );
        HPEN np = SelectObject( dc, GetStockObject( NULL_PEN ) );
        int i;

        for (i = 0; i < 6; i++) { bolt[i].x = cx + bolt[i].x * u; bolt[i].y = cy + bolt[i].y * u; }
        Polygon( dc, bolt, 6 );
        SelectObject( dc, np ); SelectObject( dc, ob ); DeleteObject( bb2 );
    }
}

/* the three icons on the bar */
static void sts_paint( HDC dc, COLORREF fg )
{
    COLORREF dim = ui_blend( fg, tb_base_color(), 62 );
    int cy = (status_rc.top + status_rc.bottom) / 2, x = status_rc.left + ui_scale( 4 ), cw1 = ui_scale( 24 );
    WCHAR t[16];
    RECT tr;

    sts_draw_wifi( dc, x + cw1 / 2, cy, fg, dim );
    x += cw1;
    sts_draw_speaker( dc, x + cw1 / 2, cy, fg, sts.muted, sts.volume );
    x += cw1;
    if (sts.battery >= 0)
    {
        sts_draw_battery( dc, x + ui_scale( 13 ), cy, fg, dim, sts.battery, sts.charging );
        wsprintfW( t, L"%d%%", sts.battery );
        SetRect( &tr, x + ui_scale( 26 ), status_rc.top, status_rc.right - ui_scale( 2 ), status_rc.bottom );
        SelectObject( dc, font_small );
        DrawTextW( dc, t, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
        SelectObject( dc, font_ui );
    }
}

static void qs_slider_rect( RECT *r )
{
    SetRect( r, ui_scale( 56 ), ui_scale( 124 ), ui_scale( 300 ), ui_scale( 148 ) );
}

static void qs_set_volume( int x )
{
    RECT r;

    qs_slider_rect( &r );
    ac_slider[1] = max( 0, min( 100, (x - r.left) * 100 / max( 1, r.right - r.left ) ));
    sts.volume = ac_slider[1];
    sts.muted = FALSE;
    ac_apply_volume();
    if (tray_wnd) invalidate_rect( &status_rc );
    InvalidateRect( qs_wnd, NULL, FALSE );
}

static LRESULT CALLBACK qs_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint( hwnd, &ps );
        RECT rc, r, tr;
        HDC mem;
        HBITMAP bmp, ob;
        COLORREF base = tb_base_color(), fg = tb_text_color(), dim = ui_blend( fg, base, 60 ), track = ui_blend( base, fg, 18 );
        WCHAR t[160];
        HGDIOBJ of;
        HBRUSH b;

        GetClientRect( hwnd, &rc );
        mem = CreateCompatibleDC( dc );
        bmp = CreateCompatibleBitmap( dc, rc.right, rc.bottom );
        ob = SelectObject( mem, bmp );
        b = CreateSolidBrush( base ); FillRect( mem, &rc, b ); DeleteObject( b );
        SetBkMode( mem, TRANSPARENT );
        of = SelectObject( mem, font_ui );
        SetTextColor( mem, fg );
        /* network */
        sts_draw_wifi( mem, ui_scale( 30 ), ui_scale( 30 ), fg, dim );
        if (!sts.net) lstrcpyW( t, L"Not connected" );
        else if (sts.net == 2) wsprintfW( t, L"Wi-Fi - connected (%d of 4 bars)", sts.bars );
        else lstrcpyW( t, L"Internet - connected" );
        SetRect( &tr, ui_scale( 56 ), ui_scale( 14 ), rc.right - ui_scale( 12 ), ui_scale( 46 ) );
        DrawTextW( mem, t, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        /* battery */
        sts_draw_battery( mem, ui_scale( 28 ), ui_scale( 78 ), fg, dim, sts.battery < 0 ? 100 : sts.battery, sts.charging );
        if (sts.battery < 0) lstrcpyW( t, L"No battery" );
        else wsprintfW( t, L"Battery %d%%%s", sts.battery, sts.charging ? L" - charging" : L"" );
        SetRect( &tr, ui_scale( 56 ), ui_scale( 62 ), rc.right - ui_scale( 12 ), ui_scale( 94 ) );
        DrawTextW( mem, t, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
        /* volume */
        sts_draw_speaker( mem, ui_scale( 28 ), ui_scale( 136 ), fg, sts.muted, sts.volume );
        qs_slider_rect( &r );
        {
            RECT bar = r, fill;
            int mid = (r.top + r.bottom) / 2;
            COLORREF acc = tb_cfg.accent;

            bar.top = mid - ui_scale( 2 ); bar.bottom = mid + ui_scale( 2 );
            b = CreateSolidBrush( track ); FillRect( mem, &bar, b ); DeleteObject( b );
            fill = bar; fill.right = bar.left + (bar.right - bar.left) * sts.volume / 100;
            b = CreateSolidBrush( sts.muted ? dim : acc ); FillRect( mem, &fill, b ); DeleteObject( b );
            {
                HBRUSH kb = CreateSolidBrush( sts.muted ? dim : acc ), okb = SelectObject( mem, kb );
                HPEN kp = SelectObject( mem, GetStockObject( NULL_PEN ) );
                int kx = fill.right, kr = ui_scale( 7 );

                Ellipse( mem, kx - kr, mid - kr, kx + kr + 1, mid + kr + 1 );
                SelectObject( mem, kp ); SelectObject( mem, okb ); DeleteObject( kb );
            }
            wsprintfW( t, L"%d", sts.muted ? 0 : sts.volume );
            SetRect( &tr, r.right + ui_scale( 4 ), r.top, rc.right, r.bottom );
        }
        SelectObject( mem, of );
        BitBlt( dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY );
        SelectObject( mem, ob ); DeleteObject( bmp ); DeleteDC( mem );
        EndPaint( hwnd, &ps );
        return 0;
    }
    case WM_LBUTTONDOWN:
    {
        RECT r, sp;
        POINT pt = { (short)LOWORD( lp ), (short)HIWORD( lp ) };

        qs_slider_rect( &r );
        SetRect( &sp, 0, r.top - ui_scale( 8 ), r.left, r.bottom + ui_scale( 8 ) );
        if (PtInRect( &sp, pt )) { sts.muted = !sts.muted; if (sts.muted) { int v = ac_slider[1]; ac_slider[1] = 0; ac_apply_volume(); ac_slider[1] = v; } else ac_apply_volume(); InvalidateRect( hwnd, NULL, FALSE ); if (tray_wnd) invalidate_rect( &status_rc ); return 0; }
        InflateRect( &r, ui_scale( 10 ), ui_scale( 8 ) );
        if (PtInRect( &r, pt )) { qs_drag = 1; SetCapture( hwnd ); qs_set_volume( pt.x ); }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (qs_drag) qs_set_volume( (short)LOWORD( lp ) );
        return 0;
    case WM_LBUTTONUP:
        if (qs_drag) { qs_drag = 0; ReleaseCapture(); }
        return 0;
    case WM_MOUSEWHEEL:
        ac_slider[1] = max( 0, min( 100, ac_slider[1] + ((short)HIWORD( wp ) > 0 ? 5 : -5) ));
        sts.volume = ac_slider[1]; sts.muted = FALSE; ac_apply_volume();
        InvalidateRect( hwnd, NULL, FALSE ); if (tray_wnd) invalidate_rect( &status_rc );
        return 0;
    case WM_ACTIVATE:
        if (LOWORD( wp ) == WA_INACTIVE) { ShowWindow( hwnd, SW_HIDE ); if (tray_wnd) invalidate_rect( &status_rc ); }
        return 0;
    case WM_DESTROY:
        if (qs_wnd == hwnd) qs_wnd = NULL;
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

static void toggle_status_flyout(void)
{
    static BOOL reg;

    if (!reg)
    {
        WNDCLASSEXW wc;

        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc); wc.lpfnWndProc = qs_proc; wc.hInstance = GetModuleHandleW( NULL );
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ); wc.lpszClassName = L"WineQuickStatus";
        RegisterClassExW( &wc );
        reg = TRUE;
    }
    if (qs_wnd && IsWindowVisible( qs_wnd )) { ShowWindow( qs_wnd, SW_HIDE ); invalidate_rect( &status_rc ); return; }
    if (qs_wnd) DestroyWindow( qs_wnd );
    sts_poll();
    qs_wnd = CreateWindowExW( WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"WineQuickStatus", NULL, WS_POPUP | WS_BORDER, 0, 0, ui_scale( 316 ), ui_scale( 168 ), NULL, NULL, GetModuleHandleW( NULL ), NULL );
    if (!qs_wnd) return;
    position_flyout( qs_wnd, &status_rc );
    ShowWindow( qs_wnd, SW_SHOW );
    SetForegroundWindow( qs_wnd );
    invalidate_rect( &status_rc );
}

static void toggle_action_center(void)
{
    struct ac_layout L;

    ac_load();
    if (ac_wnd && IsWindowVisible( ac_wnd ))
    {
        ShowWindow( ac_wnd, SW_HIDE );
        invalidate_rect( &notif_rc );
        return;
    }
    if (ac_wnd) DestroyWindow( ac_wnd );        /* rebuilt so colours follow the settings */
    ac_do_layout( &L );
    ac_wnd = CreateWindowExW( WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"WineActionCenter", NULL,
                              WS_POPUP | WS_CLIPCHILDREN, 0, 0, L.w, L.h, NULL, NULL,
                              GetModuleHandleW( NULL ), NULL );
    if (!ac_wnd) return;
    ac_unread = 0;
    position_flyout( ac_wnd, &notif_rc );
    ShowWindow( ac_wnd, SW_SHOW );
    SetForegroundWindow( ac_wnd );
    invalidate_rect( &notif_rc );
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
    case ID_TB_EDITLAYOUT: edit_mode = TRUE; edit_el = -1; InvalidateRect( tray_wnd, NULL, FALSE ); return;
    case ID_SP_EDITLAYOUT: start_panel_edit_layout(); return;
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
    AppendMenuW( menu, MF_STRING, ID_TB_EDITLAYOUT, L"Edit layout (move / resize elements)" );
    AppendMenuW( menu, MF_STRING, ID_SP_EDITLAYOUT, L"Edit Start panel layout" );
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
    AppendMenuW( menu, MF_STRING, ID_TB_EDITLAYOUT, L"Edit taskbar layout" );
    AppendMenuW( menu, MF_STRING, ID_SP_EDITLAYOUT, L"Edit Start panel layout" );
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
    AppendMenuW( menu, MF_STRING | (index == 0 ? MF_GRAYED : 0), ID_PIN_EARLIER, L"Move earlier" );
    AppendMenuW( menu, MF_STRING | (index >= tb_cfg.pin_count - 1 ? MF_GRAYED : 0), ID_PIN_LATER, L"Move later" );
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
    else if (cmd == ID_PIN_EARLIER || cmd == ID_PIN_LATER)
    {
        tb_pin_move( index, cmd == ID_PIN_EARLIER ? -1 : 1 );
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
    case HIT_NOTIF: toggle_action_center(); break;
    case HIT_STATUS: toggle_status_flyout(); break;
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

    if (edit_mode)
    {
        if (edit_moving || edit_sizing)
        {
            ui_el_drag( edit_el, x - edit_last.x, y - edit_last.y, edit_sizing );
            edit_last.x = x; edit_last.y = y;
            layout_taskbar();
            InvalidateRect( tray_wnd, NULL, FALSE );
        }
        return;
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

    if (edit_mode)
    {
        BOOL corner;

        edit_el = edit_pick( x, y, &corner );
        if (edit_el >= 0)
        {
            edit_moving = !corner;
            edit_sizing = corner;
            edit_last.x = x; edit_last.y = y;
            SetCapture( tray_wnd );
        }
        InvalidateRect( tray_wnd, NULL, FALSE );
        return;
    }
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

    if (edit_mode)
    {
        if (edit_moving || edit_sizing)
        {
            edit_moving = edit_sizing = FALSE;
            ReleaseCapture();
            tb_settings_save();
            settings_window_sync();
        }
        return;
    }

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
    if (edit_mode)
    {
        HMENU menu = CreatePopupMenu();
        BOOL corner;
        int el = edit_pick( x, y, &corner ), cmd;

        if (el >= 0)
        {
            AppendMenuW( menu, MF_STRING, ID_TB_EL_RESET, L"Reset this element" );
            if (el != EL_TB_START)
                AppendMenuW( menu, MF_STRING, ID_TB_EL_TOGGLE, L"Hide this element" );
            AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
        }
        AppendMenuW( menu, MF_STRING, ID_TB_EL_RESET_ALL, L"Reset all elements" );
        AppendMenuW( menu, MF_STRING, ID_TB_EDIT_DONE, L"Done editing" );
        cmd = track_menu( menu, cursor );
        DestroyMenu( menu );
        switch (cmd)
        {
        case ID_TB_EL_RESET:     ui_el_reset( el ); break;
        case ID_TB_EL_RESET_ALL: ui_el_reset( -1 ); break;
        case ID_TB_EL_TOGGLE:
            if (el == EL_TB_TRAY) tb_cfg.show_tray = FALSE;
            else if (el == EL_TB_CLOCK) tb_cfg.show_clock = FALSE;
            else if (el == EL_TB_NOTIF) tb_cfg.show_notif_btn = FALSE;
            else if (el == EL_TB_DESK) tb_cfg.show_desktop_btn = FALSE;
            break;
        case ID_TB_EDIT_DONE:    edit_mode = FALSE; break;
        default: return;
        }
        tb_settings_apply();
        settings_window_sync();
        InvalidateRect( tray_wnd, NULL, FALSE );
        return;
    }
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

/* ---- "show windows behind the bar": the picture under the bar is captured from the screen while the bar is
 * hidden for a moment, only after the windows under it changed (opened, moved, closed, re-ordered). ---- */

static BOOL CALLBACK behind_sig_enum( HWND hwnd, LPARAM lp )
{
    DWORD *sig = (DWORD *)lp, pid;
    RECT r, dummy;

    if (hwnd == tray_wnd || !IsWindowVisible( hwnd ) || IsIconic( hwnd )) return TRUE;
    GetWindowThreadProcessId( hwnd, &pid );
    if (pid == GetCurrentProcessId() && (GetWindowLongW( hwnd, GWL_EXSTYLE ) & WS_EX_TOPMOST)) return TRUE;  /* our own bars / flyouts */
    GetWindowRect( hwnd, &r );
    if (!IntersectRect( &dummy, &r, &bar_rect )) return TRUE;
    *sig = *sig * 31 + (DWORD)(UINT_PTR)hwnd;
    *sig = *sig * 31 + r.left + r.top * 7 + r.right * 13 + r.bottom * 17;
    return TRUE;
}

static void capture_behind(void)
{
    HDC scr;
    DWORD end;
    RECT rc = bar_rect;

    if (cw <= 0 || ch <= 0 || !ui_canvas_resize( &behind_cv, cw, ch )) return;
    behind_in_capture = TRUE;
    SetWindowPos( tray_wnd, NULL, 0, 0, 0, 0,
                  SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE );
    end = GetTickCount() + 90;                         /* give the windows below time to repaint */
    do
    {
        MSG m;
        while (PeekMessageW( &m, NULL, WM_PAINT, WM_PAINT, PM_REMOVE )) DispatchMessageW( &m );
        Sleep( 15 );
    } while ((int)(end - GetTickCount()) > 0);
    if ((scr = GetDC( NULL )))
    {
        BitBlt( behind_cv.dc, 0, 0, cw, ch, scr, rc.left, rc.top, SRCCOPY );
        ReleaseDC( NULL, scr );
        GdiFlush();
    }
    SetWindowPos( tray_wnd, NULL, 0, 0, 0, 0,
                  SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE );
    behind_in_capture = FALSE;
    behind_rc = rc;
    behind_valid = !ui_canvas_looks_blank( &behind_cv );   /* a driver that cannot capture: keep the wallpaper */
    bg_valid = FALSE;
    redraw_all();
}

static void behind_poll(void)
{
    DWORD sig = 0, now = GetTickCount();

    if (!tb_cfg.show_behind || (!tb_cfg.glass && tb_cfg.transparency <= 0))
    {
        if (behind_valid) { behind_valid = FALSE; bg_valid = FALSE; }
        return;
    }
    if (behind_in_capture || hidden || menu_active || dragging || resizing) return;
    if (start_panel_visible() || (ac_wnd && IsWindowVisible( ac_wnd )) || (cal_wnd && IsWindowVisible( cal_wnd ))) return;

    EnumWindows( behind_sig_enum, (LPARAM)&sig );
    if (sig != behind_sig || !EqualRect( &behind_rc, &bar_rect ))
    {
        behind_sig = sig;
        behind_tick = now;
        behind_dirty = TRUE;
        return;
    }
    if (now - behind_tick >= 400 &&                                     /* windows settled */
        (behind_dirty || (!behind_valid && (int)(now - behind_next_try) >= 0)))
    {
        behind_dirty = FALSE;
        behind_next_try = now + 10000;                                  /* retry a blank capture only rarely */
        capture_behind();
    }
}

void taskbar_sync(void)
{
    static DWORD last_sts;

    if (!last_sts || GetTickCount() - last_sts > 5000) { last_sts = GetTickCount() | 1; sts_poll(); }
    struct app_item *app, *next;
    static WCHAR last_clock[160];
    HWND fg;
    BOOL changed = FALSE;
    DWORD now = GetTickCount();

    if (!tray_wnd) return;
    behind_poll();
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
static void keep_on_top(void)
{
    if (!tray_wnd) return;
    /* the bar must always be in the topmost band; also re-assert it when a window of ours (File Explorer,
     * settings) or any other program ended up above it, or when the flag was lost */
    if (tb_cfg.always_on_top && !hidden && IsWindowVisible( tray_wnd ) &&
        (!(GetWindowLongW( tray_wnd, GWL_EXSTYLE ) & WS_EX_TOPMOST) || covered_by_other( tray_wnd )))
        SetWindowPos( tray_wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
    if (hidden && reveal_wnd && IsWindowVisible( reveal_wnd ) && covered_by_other( reveal_wnd ))
        SetWindowPos( reveal_wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
    start_panel_keep_on_top();          /* applications always stay behind the Start panel as well */
}

/* react at once when another program takes the foreground (full-screen games raise themselves then) */
static HWINEVENTHOOK fg_hook;

static void CALLBACK fg_event_proc( HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG obj, LONG child, DWORD tid, DWORD time )
{
    if (tray_wnd) PostMessageW( tray_wnd, WM_FG_CHANGED, 0, 0 );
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

    memset( &wc, 0, sizeof(wc) );
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ac_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
    wc.lpszClassName = L"WineActionCenter";
    RegisterClassExW( &wc );

    font_ui    = ui_create_font( ui_scale( 12 ), tb_cfg.text_weight );
    font_small = ui_create_font( ui_scale( 11 ), tb_cfg.text_weight );
    font_big   = ui_create_font( ui_scale( 34 ), FW_LIGHT );

    reveal_wnd = CreateWindowExW( WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                                  L"WineTaskbarRevealBar", NULL, WS_POPUP, 0, 0, 1, 1, NULL, NULL, inst, NULL );

    tb_boot_begin();
    apply_window_theme();
    SetTimer( hwnd, TIMER_SYNC, SYNC_MS, NULL );
    SetTimer( hwnd, TIMER_BOOT, BOOT_OK_MS, NULL );
    SetTimer( hwnd, TIMER_TOP, TOP_MS, NULL );
    if (!fg_hook) fg_hook = SetWinEventHook( EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL, fg_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT );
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
    static int font_weight = 400;

    if (!tray_wnd) return;

    bg_valid = FALSE;

    if (font_weight != tb_cfg.text_weight)
    {
        HFONT of1 = font_ui, of2 = font_small;

        font_weight = tb_cfg.text_weight;
        font_ui = ui_create_font( ui_scale( 12 ), font_weight );
        font_small = ui_create_font( ui_scale( 11 ), font_weight );
        if (of1) DeleteObject( of1 );
        if (of2) DeleteObject( of2 );
    }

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
