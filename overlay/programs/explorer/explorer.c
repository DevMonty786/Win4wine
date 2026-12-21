/*
 * explorer.exe
 *
 * Copyright 2004 CodeWeavers, Mike Hearn
 * Copyright 2005,2006 CodeWeavers, Aric Stewart
 * Copyright 2011 Jay Yang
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

#define COBJMACROS

#include "wine/debug.h"
#include "explorer_private.h"
#include "resource.h"

#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <initguid.h>
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <olectl.h>
#include <shldisp.h>
#include <commoncontrols.h>
#include <commctrl.h>
#include <commdlg.h>

WINE_DEFAULT_DEBUG_CHANNEL(explorer);

#define EXPLORER_INFO_INDEX 0

#define NAV_TOOLBAR_HEIGHT 34
#define PATHBOX_HEIGHT 24
static int nav_toolbar_height;
static int pathbox_height;

#define DEFAULT_WIDTH 900
#define DEFAULT_HEIGHT 560
static int default_width;
static int default_height;


HINSTANCE explorer_hInstance;

typedef struct parametersTAG {
    BOOL    explorer_mode;
    WCHAR   root[MAX_PATH];
    WCHAR   selection[MAX_PATH];
} parameters_struct;

typedef struct
{
    IExplorerBrowser *browser;
    HWND main_window,path_box;
    INT rebar_height;
    LPITEMIDLIST pidl;
    IImageList *icon_list;
    DWORD advise_cookie;

    IShellWindows *sw;
    LONG sw_cookie;

    /* Windows 10 style additions (all optional: NULL / 0 when creation failed) */
    HWND status;
    int status_height;
    WCHAR last_status[96];
} explorer_info;

enum
{
    BACK_BUTTON,FORWARD_BUTTON,UP_BUTTON,
    REFRESH_BUTTON,NEWFOLDER_BUTTON,VIEWS_BUTTON,
    /* keyboard accelerators (never 0, so they can't be confused with a button) */
    ACCEL_BACK = 200,ACCEL_FORWARD,ACCEL_UP,ACCEL_REFRESH,ACCEL_NEWFOLDER,
    VIEW_MENU_BASE = 300
};

#define STATUS_TIMER_ID 1
#define STATUS_TIMER_MS 350

static void variant_from_pidl(VARIANT *var, const ITEMIDLIST *pidl)
{
    V_VT(var) = VT_ARRAY | VT_UI1;
    V_ARRAY(var) = SafeArrayCreateVector(VT_UI1, 0, ILGetSize(pidl));
    memcpy(V_ARRAY(var)->pvData, pidl, ILGetSize(pidl));
}

typedef struct
{
    IExplorerBrowserEvents IExplorerBrowserEvents_iface;
    explorer_info* info;
    LONG ref;
} IExplorerBrowserEventsImpl;

static IExplorerBrowserEventsImpl *impl_from_IExplorerBrowserEvents(IExplorerBrowserEvents *iface)
{
    return CONTAINING_RECORD(iface, IExplorerBrowserEventsImpl, IExplorerBrowserEvents_iface);
}

static HRESULT WINAPI IExplorerBrowserEventsImpl_fnQueryInterface(IExplorerBrowserEvents *iface, REFIID riid, void **ppvObject)
{
    return E_NOINTERFACE;
}

static ULONG WINAPI IExplorerBrowserEventsImpl_fnAddRef(IExplorerBrowserEvents *iface)
{
    IExplorerBrowserEventsImpl *This = impl_from_IExplorerBrowserEvents(iface);
    return InterlockedIncrement(&This->ref);
}

static ULONG WINAPI IExplorerBrowserEventsImpl_fnRelease(IExplorerBrowserEvents *iface)
{
    IExplorerBrowserEventsImpl *This = impl_from_IExplorerBrowserEvents(iface);
    ULONG ref = InterlockedDecrement(&This->ref);
    if(!ref) free(This);
    return ref;
}

static BOOL create_combobox_item(IShellFolder *folder, LPCITEMIDLIST child_pidl, IImageList *icon_list, COMBOBOXEXITEMW *item)
{
    STRRET strret;
    HRESULT hres;
    PIDLIST_ABSOLUTE parent_pidl, pidl;
    SHFILEINFOW info;
    IImageList *list;

    strret.uType=STRRET_WSTR;
    hres = IShellFolder_GetDisplayNameOf( folder, child_pidl, SHGDN_FORADDRESSBAR, &strret );
    if(SUCCEEDED(hres))
        hres = StrRetToStrW(&strret, child_pidl, &item->pszText);
    if(FAILED(hres))
    {
        WARN( "Could not get name for pidl\n" );
        return FALSE;
    }

    item->mask &= ~CBEIF_IMAGE;
    hres = SHGetIDListFromObject( (IUnknown *)folder, &parent_pidl );
    if (FAILED(hres)) return FALSE;

    pidl = ILCombine( parent_pidl, child_pidl );
    if (pidl)
    {
        list = (IImageList *)SHGetFileInfoW( (WCHAR *)pidl, 0, &info, sizeof(info),
                                             SHGFI_PIDL | SHGFI_SMALLICON | SHGFI_SYSICONINDEX );
        if (list)
        {
            IImageList_Release( list );
            item->iImage = info.iIcon;
            item->mask |= CBEIF_IMAGE;
        }
        ILFree( pidl );
    }
    ILFree( parent_pidl );

    return TRUE;
}

static void update_path_box(explorer_info *info)
{
    COMBOBOXEXITEMW item;
    COMBOBOXEXITEMW main_item;
    IShellFolder *desktop;
    IPersistFolder2 *persist;
    LPITEMIDLIST desktop_pidl;
    IEnumIDList *ids;

    SendMessageW(info->path_box,CB_RESETCONTENT,0,0);
    SHGetDesktopFolder(&desktop);
    IShellFolder_QueryInterface(desktop,&IID_IPersistFolder2,(void**)&persist);
    IPersistFolder2_GetCurFolder(persist,&desktop_pidl);
    IPersistFolder2_Release(persist);
    persist = NULL;
    /*Add Desktop*/
    item.iItem = -1;
    item.mask = CBEIF_TEXT | CBEIF_INDENT | CBEIF_LPARAM;
    item.iIndent = 0;
    create_combobox_item(desktop,desktop_pidl,info->icon_list,&item);
    item.lParam = (LPARAM)desktop_pidl;
    SendMessageW(info->path_box,CBEM_INSERTITEMW,0,(LPARAM)&item);
    if(ILIsEqual(info->pidl,desktop_pidl))
        main_item = item;
    else
        CoTaskMemFree(item.pszText);
    /*Add all direct subfolders of Desktop*/
    if(SUCCEEDED(IShellFolder_EnumObjects(desktop,NULL,SHCONTF_FOLDERS,&ids))
       && ids!=NULL)
    {
        LPITEMIDLIST curr_pidl=NULL;
        HRESULT hres;

        item.iIndent = 1;
        while(1)
        {
            ILFree(curr_pidl);
            curr_pidl=NULL;
            hres = IEnumIDList_Next(ids,1,&curr_pidl,NULL);
            if(FAILED(hres) || hres == S_FALSE)
                break;
            if (!create_combobox_item( desktop, curr_pidl, info->icon_list, &item ))
                WARN( "Could not create a combobox item\n" );
            else
            {
                LPITEMIDLIST full_pidl = ILCombine(desktop_pidl,curr_pidl);
                item.lParam = (LPARAM)full_pidl;
                SendMessageW(info->path_box,CBEM_INSERTITEMW,0,(LPARAM)&item);
                if(ILIsEqual(full_pidl,info->pidl))
                    main_item = item;
                else if(ILIsParent(full_pidl,info->pidl,FALSE))
                {
                    /*add all parents of the pidl passed in*/
                    LPITEMIDLIST next_pidl = ILFindChild(full_pidl,info->pidl);
                    IShellFolder *curr_folder = NULL, *temp;
                    hres = IShellFolder_BindToObject(desktop,curr_pidl,NULL,
                                                     &IID_IShellFolder,
                                                     (void**)&curr_folder);
                    if (FAILED(hres)) WARN( "Could not get an IShellFolder\n" );
                    while(!ILIsEmpty(next_pidl))
                    {
                        LPITEMIDLIST first = ILCloneFirst(next_pidl);
                        CoTaskMemFree(item.pszText);
                        if(!create_combobox_item(curr_folder,first,
                                                 info->icon_list,&item))
                        {
                            WARN( "Could not create a combobox item\n" );
                            break;
                        }
                        ++item.iIndent;
                        full_pidl = ILCombine(full_pidl,first);
                        item.lParam = (LPARAM)full_pidl;
                        SendMessageW(info->path_box,CBEM_INSERTITEMW,0,(LPARAM)&item);
                        temp=NULL;
                        hres = IShellFolder_BindToObject(curr_folder,first,NULL,
                                                         &IID_IShellFolder,
                                                         (void**)&temp);
                        if(FAILED(hres))
                        {
                            WARN( "Could not get an IShellFolder\n" );
                            break;
                        }
                        IShellFolder_Release(curr_folder);
                        curr_folder = temp;

                        ILFree(first);
                        next_pidl = ILGetNext(next_pidl);
                    }
                    memcpy(&main_item,&item,sizeof(item));
                    if(curr_folder)
                        IShellFolder_Release(curr_folder);
                    item.iIndent = 1;
                }
                else
                    CoTaskMemFree(item.pszText);
            }
        }
        ILFree(curr_pidl);
        IEnumIDList_Release(ids);
    }
    else WARN( "Could not enumerate the desktop\n" );
    SendMessageW(info->path_box,CBEM_SETITEMW,0,(LPARAM)&main_item);
    CoTaskMemFree(main_item.pszText);
}

static HRESULT WINAPI IExplorerBrowserEventsImpl_fnOnNavigationComplete(IExplorerBrowserEvents *iface, PCIDLIST_ABSOLUTE pidl)
{
    IExplorerBrowserEventsImpl *This = impl_from_IExplorerBrowserEvents(iface);
    IShellFolder *parent;
    PCUITEMID_CHILD child_pidl;
    HRESULT hres;
    STRRET strret;
    WCHAR *name;

    if (This->info->sw)
    {
        VARIANT var;

        variant_from_pidl(&var, pidl);
        IShellWindows_OnNavigate(This->info->sw, This->info->sw_cookie, &var);
        VariantClear(&var);
    }

    ILFree(This->info->pidl);
    This->info->pidl = ILClone(pidl);
    update_path_box(This->info);

    hres = SHBindToParent(pidl, &IID_IShellFolder, (void **)&parent, &child_pidl);
    if (SUCCEEDED(hres))
    {
        hres = IShellFolder_GetDisplayNameOf(parent, child_pidl, SHGDN_FORADDRESSBAR, &strret);
        if (SUCCEEDED(hres))
            hres = StrRetToStrW(&strret, child_pidl, &name);
        if (SUCCEEDED(hres))
        {
            SetWindowTextW(This->info->main_window, name);
            CoTaskMemFree(name);
        }

        IShellFolder_Release(parent);
    }

    return hres;
}

static HRESULT WINAPI IExplorerBrowserEventsImpl_fnOnNavigationFailed(IExplorerBrowserEvents *iface, PCIDLIST_ABSOLUTE pidl)
{
    return S_OK;
}

static HRESULT WINAPI IExplorerBrowserEventsImpl_fnOnNavigationPending(IExplorerBrowserEvents *iface, PCIDLIST_ABSOLUTE pidl)
{
    return S_OK;
}

static HRESULT WINAPI IExplorerBrowserEventsImpl_fnOnViewCreated(IExplorerBrowserEvents *iface, IShellView *psv)
{
    return S_OK;
}

static IExplorerBrowserEventsVtbl vt_IExplorerBrowserEvents =
{
    IExplorerBrowserEventsImpl_fnQueryInterface,
    IExplorerBrowserEventsImpl_fnAddRef,
    IExplorerBrowserEventsImpl_fnRelease,
    IExplorerBrowserEventsImpl_fnOnNavigationPending,
    IExplorerBrowserEventsImpl_fnOnViewCreated,
    IExplorerBrowserEventsImpl_fnOnNavigationComplete,
    IExplorerBrowserEventsImpl_fnOnNavigationFailed
};

static IExplorerBrowserEvents *make_explorer_events(explorer_info *info)
{
    IExplorerBrowserEventsImpl *ret = malloc( sizeof(IExplorerBrowserEventsImpl) );
    ret->IExplorerBrowserEvents_iface.lpVtbl = &vt_IExplorerBrowserEvents;
    ret->info = info;
    ret->ref = 1;
    SHGetImageList(SHIL_SMALL,&IID_IImageList,(void**)&(ret->info->icon_list));
    SendMessageW(info->path_box,CBEM_SETIMAGELIST,0,(LPARAM)ret->info->icon_list);
    return &ret->IExplorerBrowserEvents_iface;
}

static IShellFolder *get_starting_shell_folder(WCHAR *path)
{
    IShellFolder* desktop,*folder;
    LPITEMIDLIST root_pidl;
    HRESULT hres;

    SHGetDesktopFolder(&desktop);

    if (!path)
        return desktop;

    hres = IShellFolder_ParseDisplayName(desktop, NULL, NULL, path, NULL, &root_pidl, NULL);
    if(FAILED(hres))
    {
        return desktop;
    }
    hres = IShellFolder_BindToObject(desktop,root_pidl,NULL,
                                     &IID_IShellFolder,
                                     (void**)&folder);
    ILFree(root_pidl);
    if(FAILED(hres))
    {
        return desktop;
    }
    IShellFolder_Release(desktop);
    return folder;
}

/* ---- helpers for the Windows 10 style command row / status bar ---- */

static IShellView *get_current_view(explorer_info *info)
{
    IShellView *sv = NULL;

    if (FAILED(IExplorerBrowser_GetCurrentView(info->browser, &IID_IShellView, (void **)&sv))) return NULL;
    return sv;
}

static HWND find_listview(explorer_info *info)
{
    IShellView *sv = get_current_view(info);
    HWND view = NULL, list = NULL;

    if (!sv) return NULL;
    if (SUCCEEDED(IShellView_GetWindow(sv, &view)) && view)
        list = FindWindowExW(view, NULL, L"SysListView32", NULL);
    IShellView_Release(sv);
    return list;
}

static void update_status(explorer_info *info)
{
    WCHAR text[96];
    HWND list;
    int total, sel;

    if (!info->status) return;
    text[0] = 0;
    if ((list = find_listview(info)))
    {
        total = (int)SendMessageW(list, LVM_GETITEMCOUNT, 0, 0);
        sel = (int)SendMessageW(list, LVM_GETSELECTEDCOUNT, 0, 0);
        if (sel > 0)
            wsprintfW(text, L"%d item%s     %d item%s selected", total, total == 1 ? L"" : L"s",
                      sel, sel == 1 ? L"" : L"s");
        else
            wsprintfW(text, L"%d item%s", total, total == 1 ? L"" : L"s");
    }
    if (lstrcmpW(text, info->last_status))
    {
        lstrcpyW(info->last_status, text);
        SendMessageW(info->status, SB_SETTEXTW, 0, (LPARAM)text);
    }
}

static void refresh_view(explorer_info *info)
{
    IShellView *sv = get_current_view(info);

    if (!sv) return;
    IShellView_Refresh(sv);
    IShellView_Release(sv);
}

static void set_view_mode(explorer_info *info, UINT mode)
{
    IShellView *sv = get_current_view(info);
    IFolderView *fv = NULL;

    if (!sv) return;
    if (SUCCEEDED(IShellView_QueryInterface(sv, &IID_IFolderView, (void **)&fv)) && fv)
    {
        IFolderView_SetCurrentViewMode(fv, mode);
        IFolderView_Release(fv);
    }
    IShellView_Release(sv);
}

static void new_folder(explorer_info *info)
{
    WCHAR dir[MAX_PATH], path[MAX_PATH];
    ITEMIDLIST *pidl;
    IShellView *sv;
    int n;

    /* only real file-system folders can hold a new folder */
    if (!info->pidl || !SHGetPathFromIDListW(info->pidl, dir)) return;

    for (n = 1; n < 100; n++)
    {
        if (n == 1) wsprintfW(path, L"%s\\New folder", dir);
        else wsprintfW(path, L"%s\\New folder (%d)", dir, n);
        if (CreateDirectoryW(path, NULL)) break;
        if (GetLastError() != ERROR_ALREADY_EXISTS) return;
    }
    if (n >= 100) return;

    refresh_view(info);
    if ((pidl = ILCreateFromPathW(path)))
    {
        if ((sv = get_current_view(info)))
        {
            IShellView_SelectItem(sv, ILFindLastID(pidl), SVSI_EDIT | SVSI_SELECT | SVSI_ENSUREVISIBLE |
                                  SVSI_FOCUSED | SVSI_DESELECTOTHERS);
            IShellView_Release(sv);
        }
        ILFree(pidl);
    }
}

static void show_view_menu(explorer_info *info, int x, int y)
{
    HMENU menu = CreatePopupMenu();
    int cmd;

    AppendMenuW(menu, MF_STRING, VIEW_MENU_BASE + FVM_ICON,      L"Large icons");
    AppendMenuW(menu, MF_STRING, VIEW_MENU_BASE + FVM_SMALLICON, L"Small icons");
    AppendMenuW(menu, MF_STRING, VIEW_MENU_BASE + FVM_LIST,      L"List");
    AppendMenuW(menu, MF_STRING, VIEW_MENU_BASE + FVM_DETAILS,   L"Details");
    cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, x, y, 0, info->main_window, NULL);
    DestroyMenu(menu);
    if (cmd > VIEW_MENU_BASE) set_view_mode(info, cmd - VIEW_MENU_BASE);
}

static void set_window_icons(HWND hwnd)
{
    SHFILEINFOW sfi;

    memset(&sfi, 0, sizeof(sfi));
    if (SHGetFileInfoW(L"folder", FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof(sfi),
                       SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES))
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)sfi.hIcon);
    memset(&sfi, 0, sizeof(sfi));
    if (SHGetFileInfoW(L"folder", FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof(sfi),
                       SHGFI_ICON | SHGFI_LARGEICON | SHGFI_USEFILEATTRIBUTES))
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)sfi.hIcon);
}

static void make_explorer_window(parameters_struct *params)
{
    RECT rect;
    HWND rebar,nav_toolbar;
    FOLDERSETTINGS fs;
    IExplorerBrowserEvents *events;
    explorer_info *info;
    HRESULT hres;
    WCHAR explorer_title[100];
    WCHAR pathbox_label[50];
    TBADDBITMAP bitmap_info;
    TBBUTTON nav_buttons[8];
    HACCEL accel;
    HWND accel_target;
    HFONT ui_font;
    ACCEL accel_keys[5];
    int hist_offset,view_offset;
    REBARBANDINFOW band_info;
    VARIANT var, empty_var;
    IShellFolder *folder;
    IDispatch *dispatch;
    WCHAR *path = NULL;
    IShellWindows *sw;
    ITEMIDLIST *pidl;
    UINT dpix, dpiy;
    DWORD size;
    LONG hwnd;
    HDC hdc;
    MSG msg;

    CoCreateInstance(&CLSID_ShellWindows, NULL, CLSCTX_LOCAL_SERVER,
            &IID_IShellWindows, (void **)&sw);

    if (params->root[0])
    {
        size = GetFullPathNameW(params->root, 0, NULL, NULL);
        path = malloc( size * sizeof(WCHAR) );
        GetFullPathNameW(params->root, size, path, NULL);
    }

    if (sw && path)
    {
        if (!(pidl = ILCreateFromPathW(path)))
        {
            ERR("Failed to create PIDL for %s.\n", debugstr_w(path));
            IShellWindows_Release(sw);
            free(path);
            return;
        }

        variant_from_pidl(&var, pidl);
        V_VT(&empty_var) = VT_EMPTY;
        hres = IShellWindows_FindWindowSW(sw, &var, &empty_var, SWC_EXPLORER, &hwnd, 0, &dispatch);
        VariantClear(&var);
        ILFree(pidl);
        if (hres == S_OK)
        {
            TRACE("Found window %#lx already browsing path %s.\n", hwnd, debugstr_w(path));
            SetForegroundWindow((HWND)(LONG_PTR)hwnd);
            IShellWindows_Release(sw);
            free(path);
            return;
        }
    }

    memset(nav_buttons,0,sizeof(nav_buttons));

    LoadStringW(explorer_hInstance,IDS_EXPLORER_TITLE,explorer_title, ARRAY_SIZE( explorer_title ));
    LoadStringW(explorer_hInstance,IDS_PATHBOX_LABEL,pathbox_label, ARRAY_SIZE( pathbox_label ));

    hdc = GetDC(0);
    dpix = GetDeviceCaps(hdc, LOGPIXELSX);
    dpiy = GetDeviceCaps(hdc, LOGPIXELSY);
    ReleaseDC(0, hdc);
    nav_toolbar_height = MulDiv(NAV_TOOLBAR_HEIGHT, dpiy, USER_DEFAULT_SCREEN_DPI);
    pathbox_height = MulDiv(PATHBOX_HEIGHT, dpiy, USER_DEFAULT_SCREEN_DPI);
    default_width = MulDiv(DEFAULT_WIDTH, dpix, USER_DEFAULT_SCREEN_DPI);
    default_height = MulDiv(DEFAULT_HEIGHT, dpiy, USER_DEFAULT_SCREEN_DPI);
    if (default_width > GetSystemMetrics(SM_CXSCREEN) * 9 / 10) default_width = GetSystemMetrics(SM_CXSCREEN) * 9 / 10;
    if (default_height > GetSystemMetrics(SM_CYSCREEN) * 85 / 100) default_height = GetSystemMetrics(SM_CYSCREEN) * 85 / 100;
    ui_font = ui_create_font(MulDiv(13, dpiy, USER_DEFAULT_SCREEN_DPI), FW_NORMAL);

    info = calloc( 1, sizeof(explorer_info) );
    if(!info)
    {
        ERR( "Could not allocate an explorer_info struct\n" );
        IShellWindows_Release(sw);
        free(path);
        return;
    }
    hres = CoCreateInstance(&CLSID_ExplorerBrowser,NULL,CLSCTX_INPROC_SERVER,
                            &IID_IExplorerBrowser,(LPVOID*)&info->browser);
    if(FAILED(hres))
    {
        ERR( "Could not obtain an instance of IExplorerBrowser\n" );
        free(info);
        IShellWindows_Release(sw);
        free(path);
        return;
    }
    info->rebar_height=0;
    info->main_window
        = CreateWindowW(L"ExplorerWClass",explorer_title,WS_OVERLAPPEDWINDOW,
                        CW_USEDEFAULT,CW_USEDEFAULT,default_width,
                        default_height,NULL,NULL,explorer_hInstance,NULL);

    if (sw)
    {
        IShellWindows_Register(sw, NULL, (LONG_PTR)info->main_window, SWC_EXPLORER, &info->sw_cookie);
        info->sw = sw;
    }

    fs.ViewMode = FVM_DETAILS;
    fs.fFlags = FWF_AUTOARRANGE;

    SetRect(&rect, 0, 0, default_width, default_height);
    IExplorerBrowser_Initialize(info->browser,info->main_window,&rect,&fs);
    IExplorerBrowser_SetOptions(info->browser,EBO_SHOWFRAMES);
    SetWindowLongPtrW(info->main_window,EXPLORER_INFO_INDEX,(LONG_PTR)info);

    /*setup navbar*/
    rebar = CreateWindowExW(WS_EX_TOOLWINDOW,REBARCLASSNAMEW,NULL,
                            WS_CHILD|WS_VISIBLE|RBS_VARHEIGHT|CCS_TOP|CCS_NODIVIDER,
                            0,0,0,0,info->main_window,NULL,explorer_hInstance,NULL);
    nav_toolbar
        = CreateWindowExW(0,TOOLBARCLASSNAMEW,NULL,
                          WS_CHILD|WS_VISIBLE|TBSTYLE_FLAT|TBSTYLE_LIST,0,0,0,0,rebar,NULL,
                          explorer_hInstance,NULL);
    SendMessageW(nav_toolbar,TB_SETEXTENDEDSTYLE,0,TBSTYLE_EX_MIXEDBUTTONS|TBSTYLE_EX_DRAWDDARROWS);
    if (ui_font) SendMessageW(nav_toolbar,WM_SETFONT,(WPARAM)ui_font,TRUE);

    bitmap_info.hInst = HINST_COMMCTRL;
    bitmap_info.nID = IDB_HIST_LARGE_COLOR;
    hist_offset= SendMessageW(nav_toolbar,TB_ADDBITMAP,0,(LPARAM)&bitmap_info);
    bitmap_info.nID = IDB_VIEW_LARGE_COLOR;
    view_offset= SendMessageW(nav_toolbar,TB_ADDBITMAP,0,(LPARAM)&bitmap_info);

    nav_buttons[0].iBitmap=hist_offset+HIST_BACK;
    nav_buttons[0].idCommand=BACK_BUTTON;
    nav_buttons[0].fsState=TBSTATE_ENABLED;
    nav_buttons[0].fsStyle=BTNS_BUTTON|BTNS_AUTOSIZE|BTNS_SHOWTEXT;
    nav_buttons[0].iString=(INT_PTR)L"Back";
    nav_buttons[1].iBitmap=hist_offset+HIST_FORWARD;
    nav_buttons[1].idCommand=FORWARD_BUTTON;
    nav_buttons[1].fsState=TBSTATE_ENABLED;
    nav_buttons[1].fsStyle=BTNS_BUTTON|BTNS_AUTOSIZE|BTNS_SHOWTEXT;
    nav_buttons[1].iString=(INT_PTR)L"Forward";
    nav_buttons[2].iBitmap=view_offset+VIEW_PARENTFOLDER;
    nav_buttons[2].idCommand=UP_BUTTON;
    nav_buttons[2].fsState=TBSTATE_ENABLED;
    nav_buttons[2].fsStyle=BTNS_BUTTON|BTNS_AUTOSIZE|BTNS_SHOWTEXT;
    nav_buttons[2].iString=(INT_PTR)L"Up";
    nav_buttons[3].iBitmap=8;
    nav_buttons[3].fsStyle=BTNS_SEP;
    nav_buttons[4].iBitmap=I_IMAGENONE;
    nav_buttons[4].idCommand=REFRESH_BUTTON;
    nav_buttons[4].fsState=TBSTATE_ENABLED;
    nav_buttons[4].fsStyle=BTNS_BUTTON|BTNS_AUTOSIZE|BTNS_SHOWTEXT;
    nav_buttons[4].iString=(INT_PTR)L"Refresh";
    nav_buttons[5].iBitmap=view_offset+VIEW_NEWFOLDER;
    nav_buttons[5].idCommand=NEWFOLDER_BUTTON;
    nav_buttons[5].fsState=TBSTATE_ENABLED;
    nav_buttons[5].fsStyle=BTNS_BUTTON|BTNS_AUTOSIZE|BTNS_SHOWTEXT;
    nav_buttons[5].iString=(INT_PTR)L"New folder";
    nav_buttons[6].iBitmap=8;
    nav_buttons[6].fsStyle=BTNS_SEP;
    nav_buttons[7].iBitmap=view_offset+VIEW_LARGEICONS;
    nav_buttons[7].idCommand=VIEWS_BUTTON;
    nav_buttons[7].fsState=TBSTATE_ENABLED;
    nav_buttons[7].fsStyle=BTNS_WHOLEDROPDOWN|BTNS_AUTOSIZE|BTNS_SHOWTEXT;
    nav_buttons[7].iString=(INT_PTR)L"View";
    SendMessageW(nav_toolbar,TB_BUTTONSTRUCTSIZE,sizeof(TBBUTTON),0);
    SendMessageW(nav_toolbar,TB_ADDBUTTONSW,ARRAY_SIZE( nav_buttons ),(LPARAM)nav_buttons);

    band_info.cbSize = sizeof(band_info);
    band_info.fMask = RBBIM_STYLE|RBBIM_CHILD|RBBIM_CHILDSIZE|RBBIM_SIZE;
    band_info.hwndChild = nav_toolbar;
    band_info.fStyle=RBBS_NOGRIPPER;
    band_info.cyChild=nav_toolbar_height;
    band_info.cx=0;
    band_info.cyMinChild=nav_toolbar_height;
    band_info.cxMinChild=0;
    SendMessageW(rebar,RB_INSERTBANDW,-1,(LPARAM)&band_info);
    info->path_box = CreateWindowW(WC_COMBOBOXEXW,L"",
                                   WS_CHILD | WS_VISIBLE | CBS_DROPDOWN,
                                   0,0,default_width,pathbox_height,rebar,NULL,
                                   explorer_hInstance,NULL);
    if (ui_font) SendMessageW(info->path_box,WM_SETFONT,(WPARAM)ui_font,TRUE);
    GetWindowRect(info->path_box, &rect);
    band_info.cyChild = rect.bottom - rect.top;
    band_info.cx=0;
    band_info.cyMinChild = rect.bottom - rect.top;
    band_info.cxMinChild=0;
    band_info.fMask|=RBBIM_TEXT;
    band_info.lpText=pathbox_label;
    band_info.fStyle|=RBBS_BREAK;
    band_info.hwndChild=info->path_box;
    SendMessageW(rebar,RB_INSERTBANDW,-1,(LPARAM)&band_info);

    info->status = CreateWindowExW(0,STATUSCLASSNAMEW,NULL,WS_CHILD|WS_VISIBLE|SBARS_SIZEGRIP|CCS_BOTTOM,
                                   0,0,0,0,info->main_window,NULL,explorer_hInstance,NULL);
    if (info->status)
    {
        if (ui_font) SendMessageW(info->status,WM_SETFONT,(WPARAM)ui_font,TRUE);
        GetWindowRect(info->status,&rect);
        info->status_height = rect.bottom - rect.top;
        SetTimer(info->main_window,STATUS_TIMER_ID,STATUS_TIMER_MS,NULL);
    }
    set_window_icons(info->main_window);

    accel_keys[0].fVirt = FVIRTKEY|FALT;             accel_keys[0].key = VK_LEFT;  accel_keys[0].cmd = ACCEL_BACK;
    accel_keys[1].fVirt = FVIRTKEY|FALT;             accel_keys[1].key = VK_RIGHT; accel_keys[1].cmd = ACCEL_FORWARD;
    accel_keys[2].fVirt = FVIRTKEY|FALT;             accel_keys[2].key = VK_UP;    accel_keys[2].cmd = ACCEL_UP;
    accel_keys[3].fVirt = FVIRTKEY;                  accel_keys[3].key = VK_F5;    accel_keys[3].cmd = ACCEL_REFRESH;
    accel_keys[4].fVirt = FVIRTKEY|FCONTROL|FSHIFT;  accel_keys[4].key = 'N';      accel_keys[4].cmd = ACCEL_NEWFOLDER;
    accel = CreateAcceleratorTableW(accel_keys,ARRAY_SIZE(accel_keys));
    accel_target = info->main_window;

    events = make_explorer_events(info);
    IExplorerBrowser_Advise(info->browser,events,&info->advise_cookie);

    folder = get_starting_shell_folder(path);
    IExplorerBrowser_BrowseToObject(info->browser, (IUnknown *)folder, SBSP_ABSOLUTE);
    IShellFolder_Release(folder);
    free(path);

    ShowWindow(info->main_window,SW_SHOWDEFAULT);
    UpdateWindow(info->main_window);
    IExplorerBrowserEvents_Release(events);

    while (GetMessageW(&msg, NULL, 0, 0))
    {
        if (accel && accel_target && TranslateAcceleratorW(accel_target, accel, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static void update_window_size(explorer_info *info, int height, int width)
{
    RECT new_rect, status_rect;

    if (!info) return;
    if (info->status)
    {
        SendMessageW(info->status, WM_SIZE, 0, 0);       /* the status bar docks itself to the bottom */
        if (GetWindowRect(info->status, &status_rect))
            info->status_height = status_rect.bottom - status_rect.top;
    }
    new_rect.left = 0;
    new_rect.top = info->rebar_height;
    new_rect.right = width;
    new_rect.bottom = max(height - info->status_height, new_rect.top);
    IExplorerBrowser_SetRect(info->browser,NULL,new_rect);
}

static void do_exit(int code)
{
    OleUninitialize();
    ExitProcess(code);
}

static LRESULT explorer_on_end_edit(explorer_info *info,NMCBEENDEDITW *edit_info)
{
    LPITEMIDLIST pidl = NULL;

    TRACE( "iWhy=%x\n", edit_info->iWhy );
    switch(edit_info->iWhy)
    {
    case CBENF_DROPDOWN:
        if(edit_info->iNewSelection!=CB_ERR)
            pidl = (LPITEMIDLIST)SendMessageW(edit_info->hdr.hwndFrom,
                                              CB_GETITEMDATA,
                                              edit_info->iNewSelection,0);
        break;
    case CBENF_RETURN:
        {
            WCHAR path[MAX_PATH];
            HWND edit_ctrl = (HWND)SendMessageW(edit_info->hdr.hwndFrom,
                                                CBEM_GETEDITCONTROL,0,0);
            *((WORD*)path)=MAX_PATH;
            SendMessageW(edit_ctrl,EM_GETLINE,0,(LPARAM)path);
            pidl = ILCreateFromPathW(path);
            break;
        }
    case CBENF_ESCAPE:
        /*make sure the that the path box resets*/
        update_path_box(info);
        return 0;
    default:
        return 0;
    }
    if(pidl)
        IExplorerBrowser_BrowseToIDList(info->browser,pidl,SBSP_ABSOLUTE);
    if(edit_info->iWhy==CBENF_RETURN)
        ILFree(pidl);
    return 0;
}

static LRESULT update_rebar_size(explorer_info* info,NMRBAUTOSIZE *size_info)
{
    RECT new_rect;
    RECT client_rect;
    info->rebar_height = size_info->rcTarget.bottom-size_info->rcTarget.top;
    GetClientRect(info->main_window,&client_rect);
    new_rect.left = 0;
    new_rect.top = info->rebar_height;
    new_rect.right = client_rect.right;
    new_rect.bottom = max(client_rect.bottom - info->status_height, new_rect.top);
    IExplorerBrowser_SetRect(info->browser,NULL,new_rect);
    return 0;
}

static LRESULT explorer_on_notify(explorer_info* info,NMHDR* notification)
{
    TRACE( "code=%i\n", notification->code );
    switch(notification->code)
    {
    case CBEN_BEGINEDIT:
        {
            WCHAR path[MAX_PATH];
            HWND edit_ctrl = (HWND)SendMessageW(notification->hwndFrom,
                                                CBEM_GETEDITCONTROL,0,0);
            SHGetPathFromIDListW(info->pidl,path);
            SetWindowTextW(edit_ctrl,path);
            break;
        }
    case CBEN_ENDEDITA:
        {
            NMCBEENDEDITA *edit_info_a = (NMCBEENDEDITA*)notification;
            NMCBEENDEDITW edit_info_w;
            edit_info_w.hdr = edit_info_a->hdr;
            edit_info_w.fChanged = edit_info_a->fChanged;
            edit_info_w.iNewSelection = edit_info_a->iNewSelection;
            MultiByteToWideChar(CP_ACP,0,edit_info_a->szText,-1,
                                edit_info_w.szText,CBEMAXSTRLEN);
            edit_info_w.iWhy = edit_info_a->iWhy;
            return explorer_on_end_edit(info,&edit_info_w);
        }
    case CBEN_ENDEDITW:
        return explorer_on_end_edit(info,(NMCBEENDEDITW*)notification);
    case CBEN_DELETEITEM:
        {
            NMCOMBOBOXEXW *entry = (NMCOMBOBOXEXW*)notification;
            if(entry->ceItem.lParam)
                ILFree((LPITEMIDLIST)entry->ceItem.lParam);
            break;
        }
    case TBN_DROPDOWN:
        {
            NMTOOLBARW *tb = (NMTOOLBARW*)notification;

            if (tb->iItem == VIEWS_BUTTON)
            {
                RECT button_rect;
                POINT pt;

                SendMessageW(tb->hdr.hwndFrom,TB_GETRECT,VIEWS_BUTTON,(LPARAM)&button_rect);
                pt.x = button_rect.left;
                pt.y = button_rect.bottom;
                ClientToScreen(tb->hdr.hwndFrom,&pt);
                show_view_menu(info,pt.x,pt.y);
            }
            return TBDDRET_DEFAULT;
        }
    case RBN_AUTOSIZE:
        return update_rebar_size(info,(NMRBAUTOSIZE*)notification);
    default:
        break;
    }
    return 0;
}

static BOOL handle_copydata(const explorer_info *info, const COPYDATASTRUCT *cds)
{
    static const unsigned int magic = 0xe32ee32e;
    unsigned int i, flags, count;
    const ITEMIDLIST *child;
    unsigned char *ptr;
    IShellView *sv;
    SVSIF sv_flags;

    TRACE("\n");

    /* For SHOpenFolderAndSelectItems() */
    if (cds->dwData != magic)
        return FALSE;

    ptr = cds->lpData;
    memcpy(&count, ptr, sizeof(count));
    ptr += sizeof(count);
    memcpy(&flags, ptr, sizeof(flags));
    ptr += sizeof(flags);

    sv_flags = flags & OFASI_EDIT ? SVSI_EDIT : SVSI_SELECT;

    IExplorerBrowser_GetCurrentView(info->browser, &IID_IShellView, (void **)&sv);
    for (i = 0; i < count; ++i)
    {
        child = (const ITEMIDLIST *)ptr;
        if (i == 0)
            IShellView_SelectItem(sv, child, sv_flags | SVSI_ENSUREVISIBLE | SVSI_FOCUSED | SVSI_DESELECTOTHERS);
        else
            IShellView_SelectItem(sv, child, sv_flags);
        ptr += ILGetSize(child);
    }
    IShellView_Release(sv);
    return TRUE;
}

static LRESULT CALLBACK explorer_wnd_proc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    explorer_info *info
        = (explorer_info*)GetWindowLongPtrW(hwnd,EXPLORER_INFO_INDEX);
    IExplorerBrowser *browser = NULL;

    TRACE( "(hwnd=%p,uMsg=%u,wParam=%Ix,lParam=%Ix)\n", hwnd, uMsg, wParam, lParam );
    if(info)
        browser = info->browser;
    switch(uMsg)
    {
    case WM_DESTROY:
        KillTimer(hwnd,STATUS_TIMER_ID);
        if(info->sw)
        {
            IShellWindows_Revoke(info->sw, info->sw_cookie);
            IShellWindows_Release(info->sw);
        }

        IExplorerBrowser_Unadvise(browser,info->advise_cookie);
        IExplorerBrowser_Destroy(browser);
        IExplorerBrowser_Release(browser);
        ILFree(info->pidl);
        IImageList_Release(info->icon_list);
        free(info);
        SetWindowLongPtrW(hwnd,EXPLORER_INFO_INDEX,0);
        PostQuitMessage(0);
        break;
    case WM_QUIT:
        do_exit(wParam);
    case WM_NOTIFY:
        return explorer_on_notify(info,(NMHDR*)lParam);
    case WM_COMMAND:
        if(info && (HIWORD(wParam)==BN_CLICKED || (HIWORD(wParam)==1 && !lParam)))
        {
            switch(LOWORD(wParam))
            {
            case BACK_BUTTON:
            case ACCEL_BACK:
                IExplorerBrowser_BrowseToObject(browser,NULL,SBSP_NAVIGATEBACK);
                break;
            case FORWARD_BUTTON:
            case ACCEL_FORWARD:
                IExplorerBrowser_BrowseToObject(browser,NULL,SBSP_NAVIGATEFORWARD);
                break;
            case UP_BUTTON:
            case ACCEL_UP:
                IExplorerBrowser_BrowseToObject(browser,NULL,SBSP_PARENT);
                break;
            case REFRESH_BUTTON:
            case ACCEL_REFRESH:
                refresh_view(info);
                break;
            case NEWFOLDER_BUTTON:
            case ACCEL_NEWFOLDER:
                new_folder(info);
                break;
            }
        }
        break;
    case WM_TIMER:
        if(info && wParam==STATUS_TIMER_ID) update_status(info);
        break;
    case WM_APPCOMMAND:
        switch(GET_APPCOMMAND_LPARAM(lParam))
        {
            case APPCOMMAND_BROWSER_BACKWARD:
                IExplorerBrowser_BrowseToObject(browser,NULL,SBSP_NAVIGATEBACK);
                break;
            case APPCOMMAND_BROWSER_FORWARD:
                IExplorerBrowser_BrowseToObject(browser,NULL,SBSP_NAVIGATEFORWARD);
                break;
        }
        break;
    case WM_SIZE:
        update_window_size(info,HIWORD(lParam),LOWORD(lParam));
        break;
    case WM_COPYDATA:
        return handle_copydata(info, (const COPYDATASTRUCT *)lParam);
    default:
        return DefWindowProcW(hwnd,uMsg,wParam,lParam);
    }
    return 0;
}

static void register_explorer_window_class(void)
{
    WNDCLASSEXW window_class;
    window_class.cbSize = sizeof(WNDCLASSEXW);
    window_class.style = 0;
    window_class.cbClsExtra = 0;
    window_class.cbWndExtra = sizeof(LONG_PTR);
    window_class.lpfnWndProc = explorer_wnd_proc;
    window_class.hInstance = explorer_hInstance;
    window_class.hIcon = NULL;
    window_class.hCursor = NULL;
    window_class.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    window_class.lpszMenuName = NULL;
    window_class.lpszClassName = L"ExplorerWClass";
    window_class.hIconSm = NULL;
    RegisterClassExW(&window_class);
}

static WCHAR *copy_path_string(WCHAR *target, WCHAR *source)
{
    INT i = 0;

    while (iswspace(*source)) source++;

    if (*source == '\"')
    {
        source ++;
        while (*source && *source != '\"') target[i++] = *source++;
        target[i] = 0;
        if (*source) source++;
    }
    else
    {
        while (*source && *source != ',') target[i++] = *source++;
        target[i] = 0;
    }
    PathRemoveBackslashW(target);
    return source;
}


static void copy_path_root(LPWSTR root, LPWSTR path)
{
    LPWSTR p,p2;
    INT i = 0;

    p = path;
    while (*p!=0)
        p++;

    while (*p!='\\' && p > path)
        p--;

    if (p == path)
        return;

    p2 = path;
    while (p2 != p)
    {
        root[i] = *p2;
        i++;
        p2++;
    }
    root[i] = 0;
}

/*
 * Command Line parameters are:
 * [/n]  Opens in single-paned view for each selected items. This is default
 * [/e,] Uses Windows Explorer View
 * [/cd,object] Specifies the root level of the view
 * [/root,object] Specifies the root level of the view
 * [/select,object] parent folder is opened and specified object is selected
 */
static void parse_command_line(LPWSTR commandline,parameters_struct *parameters)
{
    static const WCHAR arg_n[] = L"/n";
    static const WCHAR arg_e[] = L"/e,";
    static const WCHAR arg_cd[] = L"/cd,";
    static const WCHAR arg_root[] = L"/root,";
    static const WCHAR arg_select[] = L"/select,";
    static const WCHAR arg_desktop[] = L"/desktop";
    static const WCHAR arg_desktop_quotes[] = L"\"/desktop";
    const size_t len_n = wcslen(arg_n);
    const size_t len_e = wcslen(arg_e);
    const size_t len_cd = wcslen(arg_cd);
    const size_t len_root = wcslen(arg_root);
    const size_t len_select = wcslen(arg_select);
    const size_t len_desktop = wcslen(arg_desktop);
    const size_t len_desktop_quotes = wcslen(arg_desktop_quotes);

    LPWSTR p = commandline;

    while (*p)
    {
        while (iswspace(*p)) p++;
        if (wcsncmp(p, arg_n, len_n )==0)
        {
            parameters->explorer_mode = FALSE;
            p += len_n;
        }
        else if (wcsncmp(p, arg_e, len_e )==0)
        {
            parameters->explorer_mode = TRUE;
            p += len_e;
        }
        else if (wcsncmp(p, arg_cd, len_cd )==0)
        {
            p += len_cd;
            p = copy_path_string(parameters->root,p);
        }
        else if (wcsncmp(p, arg_root, len_root )==0)
        {
            p += len_root;
            p = copy_path_string(parameters->root,p);
        }
        else if (wcsncmp(p, arg_select, len_select )==0)
        {
            p += len_select;
            p = copy_path_string(parameters->selection,p);
            if (!parameters->root[0])
                copy_path_root(parameters->root,
                               parameters->selection);
        }
        else if (wcsncmp(p, arg_desktop, len_desktop )==0)
        {
            p += len_desktop;
            manage_desktop( p );  /* the rest of the command line is handled by desktop mode */
        }
        /* workaround for Worms Armageddon that hardcodes a /desktop option with quotes */
        else if (wcsncmp(p, arg_desktop_quotes, len_desktop_quotes )==0)
        {
            p += len_desktop_quotes;
            manage_desktop( p );  /* the rest of the command line is handled by desktop mode */
        }
        else
        {
            /* left over command line is generally the path to be opened */
            copy_path_string(parameters->root,p);
            break;
        }
    }
}



/* ================================================================== */
/* Native File Explorer window (Windows 10 look)                        */
/* ================================================================== */
/*
 * Native File Explorer window of the custom Wine explorer.exe (Windows 10 look).
 *
 *  - ribbon with File / Home / Share / View tabs and a command strip (collapsible)
 *  - navigation row: Back / Forward / Up, clickable breadcrumb address bar, search box
 *  - navigation pane (Quick access, This PC, drives and folders)
 *  - file list: details, large icons, small icons, list, tiles; sort, rename, drag-select
 *  - details pane: big icon + properties of the selected item (no content preview)
 *  - copy / cut / paste, delete (Recycle Bin), new folder, shortcuts, properties, open with
 *  - status bar with item / selection counts and view buttons
 *
 * Ideas (settings kept between runs, layout switches, details pane, status bar, view
 * buttons, keyboard shortcuts).
 */

#define S(x) ui_scale( x )

/* ------------------------------------------------------------------ */
/* colours (Windows 10 File Explorer)                                   */
/* ------------------------------------------------------------------ */
/* colours come from the active theme (light / dark + accent), see apply_theme() */
struct fm_theme
{
    COLORREF bg, ribbon, ribbon_ln, accent, hover, press, text, gray, disabled, addr_ln, split, zebra, paper, icon;
    BOOL dark;
};
static struct fm_theme thm;
#define C_WHITE      (thm.bg)
#define C_RIBBON     (thm.ribbon)
#define C_RIBBON_LN  (thm.ribbon_ln)
#define C_ACCENT     (thm.accent)
#define C_HOVER      (thm.hover)
#define C_PRESS      (thm.press)
#define C_TEXT       (thm.text)
#define C_GRAY       (thm.gray)
#define C_DISABLED   (thm.disabled)
#define C_ADDR_LN    (thm.addr_ln)
#define C_SPLIT      (thm.split)

static const COLORREF accent_colors[] = { RGB(25,121,202), RGB(0,150,136), RGB(46,160,67), RGB(219,112,0), RGB(197,48,48), RGB(142,68,173), RGB(96,125,139) };
#define N_ACCENTS ((int)ARRAY_SIZE(accent_colors))
static int theme_accent;

static void apply_theme( BOOL dark, int accent )
{
    COLORREF ac = accent_colors[(accent >= 0 && accent < N_ACCENTS) ? accent : 0];

    thm.dark = dark;
    thm.accent = ac;
    if (dark)
    {
        thm.bg = RGB(32,32,32);       thm.ribbon = RGB(45,45,48);   thm.ribbon_ln = RGB(70,70,74);
        thm.hover = RGB(70,70,76);    thm.press = RGB(95,95,104);   thm.text = RGB(235,235,235);
        thm.gray = RGB(165,165,170);  thm.disabled = RGB(110,110,115); thm.addr_ln = RGB(85,85,90);
        thm.split = RGB(50,50,54);    thm.zebra = RGB(40,40,42);    thm.paper = RGB(60,60,64); thm.icon = RGB(225,225,225);
    }
    else
    {
        thm.bg = RGB(255,255,255);    thm.ribbon = RGB(245,246,247); thm.ribbon_ln = RGB(218,219,220);
        thm.hover = RGB(213,225,242); thm.press = RGB(163,189,227); thm.text = RGB(0,0,0);
        thm.gray = RGB(109,109,109);  thm.disabled = RGB(160,160,160); thm.addr_ln = RGB(217,217,217);
        thm.split = RGB(240,240,240); thm.zebra = RGB(246,248,251); thm.paper = RGB(255,255,255); thm.icon = RGB(70,70,70);
    }
}

/* ------------------------------------------------------------------ */
/* command ids                                                          */
/* ------------------------------------------------------------------ */
enum
{
    IDM_NONE = 0,
    IDM_BACK = 3000, IDM_FORWARD, IDM_UP, IDM_REFRESH,
    IDM_COPY, IDM_CUT, IDM_PASTE, IDM_PASTE_SHORTCUT, IDM_COPY_PATH, IDM_PIN,
    IDM_MOVETO, IDM_COPYTO, IDM_DELETE, IDM_DELETE_PERM, IDM_RENAME,
    IDM_NEWFOLDER, IDM_NEWITEM, IDM_NEW_TEXT, IDM_NEW_SHORTCUT,
    IDM_PROPERTIES, IDM_OPEN, IDM_OPENWITH,
    IDM_SELALL, IDM_SELNONE, IDM_SELINV,
    IDM_DESKTOP_SHORTCUT, IDM_NEWWINDOW, IDM_CMD, IDM_CLOSE, IDM_CLEAR_HISTORY,
    IDM_NAVPANE, IDM_DETAILSPANE, IDM_HIDDEN, IDM_EXTENSIONS, IDM_RIBBON_TOGGLE,
    IDM_VIEW_XLARGE, IDM_VIEW_LARGE, IDM_VIEW_SMALL, IDM_VIEW_LIST, IDM_VIEW_DETAILS, IDM_VIEW_TILES,
    IDM_SORT, IDM_SORT_NAME, IDM_SORT_DATE, IDM_SORT_TYPE, IDM_SORT_SIZE, IDM_SORT_ASC, IDM_SORT_DESC,
    IDM_ZIP, IDM_UNZIP, IDM_UNDO, IDM_AUTOSIZE, IDM_OPTIONS,
    IDM_THEME, IDM_ACCENT, IDM_ZEBRA, IDM_PREVIEW, IDM_LOCKVIEW, IDM_NEWTAB, IDM_BATCH,
    IDM_GS_BACKUP, IDM_GS_RESTORE, IDM_WCB_BACKUP, IDM_WCB_RESTORE, IDM_7ZIP, IDM_WINRAR,
    IDM_WEL_LOCK, IDM_WEL_UNLOCK, IDM_GAMES, IDM_WLB_WIN, IDM_RULES, IDM_FMB_BACKUP, IDM_FMB_RESTORE, IDM_FA_REGISTER, IDM_EXTRACT_TO, IDM_COMPRESS_TO, IDM_ARC_BROWSE,
    IDM_SEARCH_SUB, IDM_SEARCH_EXT, IDM_SEARCH_HIST, IDM_SEARCH_RUN,
    IDM_OW_RECENT0, IDM_OW_RECENT1, IDM_OW_RECENT2, IDM_OW_RECENT3, IDM_OW_RECENT4,
    IDM_NAV_COMPUTER, IDM_NAV_RECYCLE, IDM_NAV_RESET, IDM_ICON_FOLDER, IDM_ICON_TYPE, IDM_ICON_RESET, IDM_FA_ICONS, IDM_CUSTOM_SHORTCUT,
    IDM_REC_RESTORE, IDM_REC_EMPTY, IDM_FOCUS_ADDRESS, IDM_FOCUS_SEARCH, IDM_FILETAB, IDM_QA_BASE = 3200   /* + index */
};

enum { FMV_XLARGE, FMV_LARGE, FMV_SMALL, FMV_LIST, FMV_DETAILS, FMV_TILES };
enum { SORT_NAME, SORT_DATE, SORT_TYPE, SORT_SIZE };

/* own drawn command icons */
enum
{
    I_NONE, I_BACK, I_FWD, I_UP, I_REFRESH, I_COPY, I_CUT, I_PASTE, I_LINK, I_PIN, I_MOVE, I_COPYTO,
    I_DELETE, I_RENAME, I_NEWFOLDER, I_NEWITEM, I_PROPS, I_OPEN, I_SELALL, I_SELNONE, I_SELINV,
    I_DESKTOP, I_WINDOW, I_CMD, I_CLOSE, I_NAVPANE, I_DETPANE, I_HIDDEN, I_EXT, I_VIEW_XL, I_VIEW_L,
    I_VIEW_S, I_VIEW_LIST, I_VIEW_DET, I_VIEW_TILE, I_SORT, I_RIBBON, I_SEARCH, I_FOLDER, I_PC,
    I_STAR, I_DRIVE, I_OPENWITH, I_HISTORY, I_ZIP, I_UNZIP, I_UNDO, I_OPTIONS, I_THEME, I_TAB, I_BACKUP, I_RESTORE, I_LOCK
};

/* ------------------------------------------------------------------ */
/* data                                                                 */
/* ------------------------------------------------------------------ */
struct item
{
    WCHAR     name[MAX_PATH];
    DWORD     attr;
    ULONGLONG size;
    FILETIME  mtime, ctime;
    int       icon;                /* system image list index, -1 = not loaded yet */
    BOOL      is_drive;
    ULONGLONG total, free_bytes;   /* drives */
    WCHAR     label[64];           /* drives: display name; files: type text */
};

struct rbtn
{
    int  id;
    const WCHAR *label;
    int  icon;
    BOOL big, drop, toggle;
};

#define MAX_BTN 12
struct rgroup { const WCHAR *name; struct rbtn btn[MAX_BTN]; int n; };

struct rrect { RECT rc; int id; int group; BOOL big, drop; };

#define MAX_RR 64
#define MAX_HIST 64

static HWND main_wnd, tree_wnd, list_wnd, details_wnd, addr_edit, search_edit;
static HINSTANCE fm_inst;
static HFONT font_ui, font_small, font_bold;
static HIMAGELIST img_small, img_large;

static BOOL tree_just_sel;
static void apply_view( void );
static void style_buttons( HWND parent );
static void fa_ui_init( void );
static int fa_special_folder_icon( const WCHAR *name );
static WCHAR cs_pre_target[MAX_PATH];
static WCHAR cur_path[MAX_PATH];                   /* "" = This PC */
static WCHAR history[MAX_HIST][MAX_PATH];
static int hist_count, hist_pos;

/* tabs */
#define MAX_TABS 12
struct fm_tab { WCHAR path[MAX_PATH]; WCHAR (*hist)[MAX_PATH]; int hcount, hpos; };
static struct fm_tab tabs[MAX_TABS];
static int n_tabs, cur_tabi, hot_tab = -1;
static RECT r_tabbar, tab_item_rc[MAX_TABS], tab_close_rc[MAX_TABS], r_newtab;

static struct item *items;
static int n_items, cap_items;
static int *order;                                  /* visible items, sorted */
static int n_order;
static WCHAR filter_text[128];

/* settings */
static int  view_mode = FMV_DETAILS, sort_col = SORT_NAME, sort_desc;
static BOOL show_nav = TRUE, show_details = TRUE, show_hidden, show_ext = TRUE, ribbon_collapsed;
static int  nav_w = 230, details_w = 270;
static BOOL zebra, show_preview = TRUE;
static int  fm_xfer_policy;            /* 0 ask, 1 replace, 2 keep both, 3 skip  (Options > Transfers) */
static BOOL fm_drag_on;                /* drag and drop of files (off by default) */
static BOOL fm_xfer_confirm;           /* ask before copying / moving */
static BOOL fm_dblclick_up = TRUE;     /* double-click on empty space = up one folder */
static void kind_icon_key( const WCHAR *name, BOOL dir, WCHAR *key, int len );
static int custom_kind_icon( const WCHAR *key );

/* layout */
static int cur_tab = 1;                               /* 0 File, 1 Home, 2 Share, 3 View */
#define N_RTABS 6
static const WCHAR *tab_names[N_RTABS] = { L"File", L"Home", L"Share", L"View", L"Games", L"Style" };
static RECT tab_rc[N_RTABS];
static struct rrect rr[MAX_RR];
static int n_rr;
static int hot_rr = -1, press_rr = -1;
static RECT r_ribbon, r_navrow, r_body, r_status, r_back, r_fwd, r_up, r_addr, r_refresh, r_searchbox, r_collapse;
static RECT r_split_nav, r_split_det;
static RECT r_view_det, r_view_large;
static struct { RECT rc; WCHAR path[MAX_PATH]; } crumbs[24];
static int n_crumbs, hot_crumb = -1;
static BOOL editing_addr, dragging_split;
static int drag_which, drag_x0, drag_w0;
static int hot_nav = -1;                           /* 0 back 1 fwd 2 up 3 refresh */
static BOOL clip_cut_active;
static int sel_count;
static ULONGLONG sel_bytes;
static UINT cf_dropeffect;
static WCHAR status_text[160];

#define ID_TREE   101
#define ID_LIST   102
#define ID_ADDR   103
#define ID_SEARCH 104
#define TIMER_STATUS 1
#define TIMER_RELOAD 2

#define FM_KEY L"Software\\Wine\\Explorer\\FileManager"
#define WM_FM_ADDRDONE (WM_APP + 41)

static void do_command( int id );
static BOOL fa_open_file( HWND owner, const WCHAR *path );
static void fa_extract_to( void );
static BOOL fa_selected( WCHAR *out );
static WCHAR fa_view_dir[MAX_PATH], fa_view_ext[8];      /* Games / Winlator / Rules view: only this extension is listed */
static BOOL fa_view_keep;
static BOOL fa_view_item_open( const WCHAR *name );
static void fa_nav_open( int cmd );
static void nav_icons_apply( void );
static const WCHAR fm_icon_filter[] = L"Pictures, icons and programs\0*.ico;*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.exe;*.dll\0All files\0*.*\0";
static BOOL fm_pick( HWND owner, int mode, const WCHAR *title, const WCHAR *filter, const WCHAR *start, WCHAR *out, int cap );
static void modal_dispatch( HWND wnd, MSG *m );
static void search_ext_menu( void );
static void search_hist_menu( void );
/* Windows 10 flat push button: grey face, blue hover / pressed, accent border on the default button */
static LRESULT CALLBACK flat_subproc( HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref )
{
    switch (m)
    {
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEMOVE:
        if (!GetPropW( h, L"fl_hot" ))
        {
            TRACKMOUSEEVENT te = { sizeof(te), TME_LEAVE, h, 0 };

            SetPropW( h, L"fl_hot", (HANDLE)1 );
            TrackMouseEvent( &te );
            InvalidateRect( h, NULL, FALSE );
        }
        break;
    case WM_MOUSELEAVE:
        RemovePropW( h, L"fl_hot" );
        InvalidateRect( h, NULL, FALSE );
        break;
    case WM_NCDESTROY:
        RemovePropW( h, L"fl_hot" );
        RemoveWindowSubclass( h, flat_subproc, id );
        break;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint( h, &ps );
        RECT rc, fr;
        WCHAR txt[120];
        BOOL dark = (GetRValue( thm.bg ) + GetGValue( thm.bg ) + GetBValue( thm.bg )) < 384;
        BOOL hot = GetPropW( h, L"fl_hot" ) != NULL, dis = !IsWindowEnabled( h );
        LRESULT st = SendMessageW( h, BM_GETSTATE, 0, 0 );
        BOOL down = (st & BST_PUSHED) != 0, def = (GetWindowLongW( h, GWL_STYLE ) & BS_TYPEMASK) == BS_DEFPUSHBUTTON;
        COLORREF face = dark ? RGB(51,51,51) : RGB(225,225,225), edge = dark ? RGB(90,90,90) : RGB(173,173,173);
        HBRUSH b;
        HPEN pn;
        HGDIOBJ ob, op;

        if (hot && !dis) { face = dark ? RGB(66,66,66) : RGB(229,241,251); edge = thm.accent; }
        if (down && !dis) { face = dark ? RGB(40,40,40) : RGB(204,228,247); edge = thm.accent; }
        if (def && !hot && !down && !dis) edge = thm.accent;
        GetClientRect( h, &rc );
        b = CreateSolidBrush( thm.bg ); FillRect( dc, &rc, b ); DeleteObject( b );
        b = CreateSolidBrush( face ); pn = CreatePen( PS_SOLID, def || hot || down ? 2 : 1, edge );
        ob = SelectObject( dc, b ); op = SelectObject( dc, pn );
        fr = rc;
        InflateRect( &fr, -1, -1 );
        Rectangle( dc, fr.left, fr.top, fr.right, fr.bottom );
        SelectObject( dc, ob ); SelectObject( dc, op ); DeleteObject( b ); DeleteObject( pn );
        GetWindowTextW( h, txt, ARRAY_SIZE(txt) );
        SetBkMode( dc, TRANSPARENT );
        SetTextColor( dc, dis ? RGB(140,140,140) : thm.text );
        SelectObject( dc, font_ui );
        if (down) OffsetRect( &rc, 0, 1 );
        DrawTextW( dc, txt, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS );
        if ((st & BST_FOCUS) && !dis) { fr = rc; InflateRect( &fr, -S( 4 ), -S( 4 ) ); DrawFocusRect( dc, &fr ); }
        EndPaint( h, &ps );
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_KEYDOWN: case WM_KEYUP: case WM_SETFOCUS: case WM_KILLFOCUS: case BM_SETSTYLE: case WM_ENABLE:
    {
        LRESULT r = DefSubclassProc( h, m, wp, lp );

        InvalidateRect( h, NULL, FALSE );
        return r;
    }
    }
    return DefSubclassProc( h, m, wp, lp );
}

static BOOL CALLBACK flat_enum( HWND c, LPARAM lp )
{
    WCHAR cls[16];
    LONG st = GetWindowLongW( c, GWL_STYLE ) & BS_TYPEMASK;

    (void)lp;
    if (GetParent( c ) == (HWND)lp && GetClassNameW( c, cls, ARRAY_SIZE(cls) ) && !lstrcmpiW( cls, L"BUTTON" ) &&
        (st == BS_PUSHBUTTON || st == BS_DEFPUSHBUTTON))
        SetWindowSubclass( c, flat_subproc, 9, 0 );
    return TRUE;
}

static void style_buttons( HWND parent ) { EnumChildWindows( parent, flat_enum, (LPARAM)parent ); }

static void make_toggle( HWND btn );
static HICON file_icon_real( const WCHAR *path, BOOL large );
static void lnk_target( const WCHAR *lnk, WCHAR *out, int len );
static BOOL search_sub = TRUE;                   /* search in sub-folders (tick) */
static WCHAR search_ext[24];                     /* only this extension, empty = all types */
static BOOL fa_icons = TRUE;                     /* "FileAngel icons" for files, folders and the navigation pane */
static void fa_gs_folder( WCHAR *out );
static void fa_nav_menu( HTREEITEM h, int x, int y );
static BOOL fa_reg_gets( const WCHAR *sub, const WCHAR *name, WCHAR *out, DWORD cap );
static void fa_reg_sets( const WCHAR *sub, const WCHAR *name, const WCHAR *val );
static void fa_log( const WCHAR *kind, const WCHAR *text );
static void fa_compress_to( void );
static void fa_archive_browse( void );
static void fa_sched_init( void );
static BOOL fa_is_type( const WCHAR *p );
static void navigate( const WCHAR *path, BOOL record );
static void relayout( void );
static int ovr_generation;
static HICON icon_from_source( const WCHAR *src, int size );
static void fm_apply_app_icon( void );
static void update_selection_info( void );
static void rebuild_order( void );
static BOOL selected_is_zip( void );
static BOOL in_search_results;
static int  hit_crumb( int x, int y );
static int  undo_count;
static void undo_rename( const WCHAR *new_path, const WCHAR *old_path );
static void undo_create( const WCHAR *path );
static BOOL recycle_dir( WCHAR *out );
static BOOL cur_in_recycle( void );
static void recycle_restore( void );
static void recycle_empty( void );
static void path_join( WCHAR *out, const WCHAR *dir, const WCHAR *name );
static BOOL transfer_clean( const WCHAR *list, const WCHAR *dest );
static void undo_transfer( BOOL move, const WCHAR *list, const WCHAR *dest );
static BOOL selected_ext_is( const WCHAR *ext );
static BOOL find_archiver( BOOL sevenzip, WCHAR *out );
static void tab_note_path( void );
static void paint_tabbar( HDC dc );
static void props_window( void );
static void do_restore_backup( BOOL container );
static void lock_view_apply( void );
static BOOL rename_set( WCHAR (*from)[MAX_PATH], WCHAR (*to)[MAX_PATH], int n );
static void fill_recent( void );
static void recent_visit( const WCHAR *path );

/* ------------------------------------------------------------------ */
/* small helpers                                                        */
/* ------------------------------------------------------------------ */
static DWORD reg_get( const WCHAR *name, DWORD def )
{
    HKEY k;
    DWORD v = def, type, size = sizeof(v);

    if (RegOpenKeyExW( HKEY_CURRENT_USER, FM_KEY, 0, KEY_READ, &k )) return def;
    if (RegQueryValueExW( k, name, NULL, &type, (BYTE *)&v, &size ) || type != REG_DWORD) v = def;
    RegCloseKey( k );
    return v;
}

static void reg_set( const WCHAR *name, DWORD v )
{
    HKEY k;

    if (RegCreateKeyExW( HKEY_CURRENT_USER, FM_KEY, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL )) return;
    RegSetValueExW( k, name, 0, REG_DWORD, (const BYTE *)&v, sizeof(v) );
    RegCloseKey( k );
}

static void load_prefs( void )
{
    view_mode      = min( (int)reg_get( L"View", FMV_DETAILS ), FMV_TILES );
    sort_col       = min( (int)reg_get( L"SortColumn", SORT_NAME ), SORT_SIZE );
    sort_desc      = reg_get( L"SortDescending", 0 ) != 0;
    show_nav       = reg_get( L"NavPane", 1 ) != 0;
    show_details   = reg_get( L"DetailsPane", 1 ) != 0;
    show_hidden    = reg_get( L"ShowHidden", 0 ) != 0;
    show_ext       = reg_get( L"ShowExtensions", 1 ) != 0;
    ribbon_collapsed = reg_get( L"RibbonCollapsed", 0 ) != 0;
    nav_w          = max( 120, min( 500, (int)reg_get( L"NavWidth", 230 ) ));
    details_w      = max( 160, min( 600, (int)reg_get( L"DetailsWidth", 270 ) ));
    zebra          = reg_get( L"Zebra", 0 ) != 0;
    fm_xfer_policy = min( 3, (int)reg_get( L"XferPolicy", 0 ) );
    fm_xfer_confirm = reg_get( L"XferConfirm", 0 ) != 0;
    fm_drag_on = reg_get( L"DragDrop", 0 ) != 0;
    fm_dblclick_up = reg_get( L"DblClickUp", 1 ) != 0;
    show_preview   = reg_get( L"Preview", 1 ) != 0;
    theme_accent   = (int)reg_get( L"Accent", 0 );
    apply_theme( reg_get( L"DarkTheme", 0 ) != 0, theme_accent );
}

static void save_prefs( void )
{
    reg_set( L"View", view_mode );
    reg_set( L"SortColumn", sort_col );
    reg_set( L"SortDescending", sort_desc );
    reg_set( L"NavPane", show_nav );
    reg_set( L"DetailsPane", show_details );
    reg_set( L"ShowHidden", show_hidden );
    reg_set( L"ShowExtensions", show_ext );
    reg_set( L"RibbonCollapsed", ribbon_collapsed );
    reg_set( L"NavWidth", nav_w );
    reg_set( L"DetailsWidth", details_w );
    reg_set( L"Zebra", zebra );
    reg_set( L"XferPolicy", fm_xfer_policy );
    reg_set( L"XferConfirm", fm_xfer_confirm );
    reg_set( L"DragDrop", fm_drag_on );
    reg_set( L"DblClickUp", fm_dblclick_up );
    reg_set( L"Preview", show_preview );
    reg_set( L"Accent", theme_accent );
    reg_set( L"DarkTheme", thm.dark );
}

/* ------------------------------------------------------------------ */
/* history lists (search words, visited folders) and their drop-downs   */
/* ------------------------------------------------------------------ */
#define FM_MRU_MAX 20

static UINT fm_mru_load( const WCHAR *prefix, WCHAR (*out)[MAX_PATH], UINT max )
{
    HKEY key;
    UINT i, n = 0;

    if (RegOpenKeyExW( HKEY_CURRENT_USER, FM_KEY, 0, KEY_READ, &key )) return 0;
    for (i = 0; i < max; i++)
    {
        WCHAR name[24];
        DWORD type, size = MAX_PATH * sizeof(WCHAR);

        wsprintfW( name, L"%s%u", prefix, i );
        if (RegQueryValueExW( key, name, NULL, &type, (BYTE *)out[n], &size ) || type != REG_SZ || !out[n][0]) continue;
        out[n][MAX_PATH - 1] = 0;
        n++;
    }
    RegCloseKey( key );
    return n;
}

static void fm_mru_add( const WCHAR *prefix, const WCHAR *text, UINT max )
{
    WCHAR (*list)[MAX_PATH];
    UINT n, i, out = 0;
    HKEY key;

    if (!text || !text[0] || lstrlenW( text ) >= MAX_PATH) return;
    list = malloc( (FM_MRU_MAX + 1) * sizeof(*list) );
    if (!list) return;
    n = fm_mru_load( prefix, list, FM_MRU_MAX );
    if (RegCreateKeyExW( HKEY_CURRENT_USER, FM_KEY, 0, NULL, 0, KEY_WRITE, NULL, &key, NULL )) { free( list ); return; }
    {
        WCHAR name[24];

        wsprintfW( name, L"%s%u", prefix, out++ );
        RegSetValueExW( key, name, 0, REG_SZ, (const BYTE *)text, (lstrlenW( text ) + 1) * sizeof(WCHAR) );
    }
    for (i = 0; i < n && out < max; i++)
    {
        WCHAR name[24];

        if (!lstrcmpiW( list[i], text )) continue;
        wsprintfW( name, L"%s%u", prefix, out++ );
        RegSetValueExW( key, name, 0, REG_SZ, (const BYTE *)list[i], (lstrlenW( list[i] ) + 1) * sizeof(WCHAR) );
    }
    for (i = out; i < FM_MRU_MAX; i++)
    {
        WCHAR name[24];

        wsprintfW( name, L"%s%u", prefix, i );
        RegDeleteValueW( key, name );
    }
    RegCloseKey( key );
    free( list );
}

/* IEnumString over a history list; it is read again on every Reset(), so the drop-down is always current */
typedef struct
{
    IEnumString iface;
    LONG ref;
    WCHAR prefix[16];
    WCHAR (*str)[MAX_PATH];
    UINT count, pos;
} FmEnum;

static inline FmEnum *fm_enum_from( IEnumString *i ) { return CONTAINING_RECORD( i, FmEnum, iface ); }

static void fm_enum_reload( FmEnum *e )
{
    free( e->str );
    e->str = malloc( FM_MRU_MAX * sizeof(*e->str) );
    e->count = e->str ? fm_mru_load( e->prefix, e->str, FM_MRU_MAX ) : 0;
    e->pos = 0;
}

static HRESULT WINAPI FmEnum_QueryInterface( IEnumString *iface, REFIID riid, void **ppv )
{
    if (IsEqualIID( riid, &IID_IUnknown ) || IsEqualIID( riid, &IID_IEnumString ))
    {
        *ppv = iface;
        IEnumString_AddRef( iface );
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI FmEnum_AddRef( IEnumString *iface ) { return InterlockedIncrement( &fm_enum_from( iface )->ref ); }

static ULONG WINAPI FmEnum_Release( IEnumString *iface )
{
    FmEnum *e = fm_enum_from( iface );
    ULONG ref = InterlockedDecrement( &e->ref );

    if (!ref) { free( e->str ); free( e ); }
    return ref;
}

static HRESULT WINAPI FmEnum_Next( IEnumString *iface, ULONG celt, LPOLESTR *out, ULONG *fetched )
{
    FmEnum *e = fm_enum_from( iface );
    ULONG n = 0;

    while (n < celt && e->pos < e->count)
    {
        SIZE_T len = (lstrlenW( e->str[e->pos] ) + 1) * sizeof(WCHAR);

        out[n] = CoTaskMemAlloc( len );
        if (!out[n]) break;
        memcpy( out[n], e->str[e->pos], len );
        n++; e->pos++;
    }
    if (fetched) *fetched = n;
    return n == celt ? S_OK : S_FALSE;
}

static HRESULT WINAPI FmEnum_Skip( IEnumString *iface, ULONG celt )
{
    FmEnum *e = fm_enum_from( iface );

    e->pos = min( e->count, e->pos + celt );
    return S_OK;
}

static HRESULT WINAPI FmEnum_Reset( IEnumString *iface ) { fm_enum_reload( fm_enum_from( iface ) ); return S_OK; }
static HRESULT WINAPI FmEnum_Clone( IEnumString *iface, IEnumString **out ) { *out = NULL; return E_NOTIMPL; }

static const IEnumStringVtbl FmEnumVtbl =
{
    FmEnum_QueryInterface, FmEnum_AddRef, FmEnum_Release, FmEnum_Next, FmEnum_Skip, FmEnum_Reset, FmEnum_Clone
};

static const GUID FM_CLSID_AutoComplete = { 0x00BB2763, 0x6A77, 0x11D0, { 0xA5, 0x35, 0x00, 0xC0, 0x4F, 0xD7, 0xD0, 0x62 } };
static const GUID FM_IID_IAutoComplete2 = { 0xEAC04BC0, 0x3791, 0x11D2, { 0xBB, 0x95, 0x00, 0x60, 0x97, 0x7B, 0x46, 0x4C } };
static IAutoComplete2 *ac_search;

/* typing in the search box shows the earlier searches in a drop-down */
static void attach_history_dropdown( HWND edit, const WCHAR *prefix, IAutoComplete2 **keep )
{
    FmEnum *e = calloc( 1, sizeof(*e) );
    IAutoComplete2 *ac = NULL;

    if (!e) return;
    e->iface.lpVtbl = &FmEnumVtbl;
    e->ref = 1;
    lstrcpynW( e->prefix, prefix, ARRAY_SIZE(e->prefix) );
    fm_enum_reload( e );
    if (SUCCEEDED( CoCreateInstance( &FM_CLSID_AutoComplete, NULL, CLSCTX_INPROC_SERVER, &FM_IID_IAutoComplete2, (void **)&ac ) ))
    {
        IAutoComplete2_SetOptions( ac, ACO_AUTOSUGGEST | ACO_UPDOWNKEYDROPSLIST );
        if (FAILED( IAutoComplete2_Init( ac, edit, (IUnknown *)&e->iface, NULL, NULL ) )) { IAutoComplete2_Release( ac ); ac = NULL; }
    }
    IEnumString_Release( &e->iface );
    *keep = ac;
}

static void fmt_size_nice( ULONGLONG b, WCHAR *out )
{
    static const WCHAR *const unit[] = { L"bytes", L"KB", L"MB", L"GB", L"TB" };
    double v = (double)b;
    int u = 0, whole, tenth;

    if (b < 1024) { wsprintfW( out, L"%u bytes", (UINT)b ); return; }
    while (v >= 1024.0 && u < 4) { v /= 1024.0; u++; }
    whole = (int)v;
    tenth = (int)((v - whole) * 10);
    if (v >= 100) wsprintfW( out, L"%d %s", whole, unit[u] );
    else wsprintfW( out, L"%d.%d %s", whole, tenth, unit[u] );
}

static void fmt_time( const FILETIME *ft, WCHAR *out, int len )
{
    FILETIME lt;
    SYSTEMTIME st;
    WCHAR d[40], t[40];

    out[0] = 0;
    if (!ft->dwHighDateTime && !ft->dwLowDateTime) return;
    if (!FileTimeToLocalFileTime( ft, &lt ) || !FileTimeToSystemTime( &lt, &st )) return;
    GetDateFormatW( LOCALE_USER_DEFAULT, DATE_SHORTDATE, &st, NULL, d, ARRAY_SIZE(d) );
    GetTimeFormatW( LOCALE_USER_DEFAULT, TIME_NOSECONDS, &st, NULL, t, ARRAY_SIZE(t) );
    wsprintfW( out, L"%s %s", d, t );
    (void)len;
}

static BOOL is_root_path( const WCHAR *p ) { return p[0] && p[1] == ':' && (!p[2] || (p[2] == '\\' && !p[3])); }

static void path_join( WCHAR *out, const WCHAR *dir, const WCHAR *name )
{
    int n = lstrlenW( dir );

    lstrcpynW( out, dir, MAX_PATH );
    if (n && out[n - 1] != '\\' && n + 1 < MAX_PATH) { out[n++] = '\\'; out[n] = 0; }
    lstrcpynW( out + n, name, MAX_PATH - n );
}

static BOOL is_digit( WCHAR c ) { return c >= '0' && c <= '9'; }

static WCHAR lower( WCHAR c )
{
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c < 128) return c;
    CharLowerBuffW( &c, 1 );
    return c;
}

static int natural_cmp( const WCHAR *a, const WCHAR *b )
{
    while (*a && *b)
    {
        if (is_digit( *a ) && is_digit( *b ))
        {
            const WCHAR *ea = a, *eb = b;
            int la, lb;

            while (*a == '0') a++;
            while (*b == '0') b++;
            ea = a; eb = b;
            while (is_digit( *ea )) ea++;
            while (is_digit( *eb )) eb++;
            la = (int)(ea - a); lb = (int)(eb - b);
            if (la != lb) return la < lb ? -1 : 1;
            for (; a < ea; a++, b++) if (*a != *b) return *a < *b ? -1 : 1;
        }
        else
        {
            WCHAR ca = lower( *a ), cb = lower( *b );

            if (ca != cb) return ca < cb ? -1 : 1;
            a++; b++;
        }
    }
    return *a ? 1 : (*b ? -1 : 0);
}

/* ------------------------------------------------------------------ */
/* own command icons                                                    */
/* ------------------------------------------------------------------ */
static void line( HDC dc, int x1, int y1, int x2, int y2 ) { MoveToEx( dc, x1, y1, NULL ); LineTo( dc, x2, y2 ); }

static void draw_folder_shape( HDC dc, int x, int y, int s, COLORREF fill, COLORREF edge )
{
    HBRUSH b = CreateSolidBrush( fill ), ob;
    HPEN p = CreatePen( PS_SOLID, 1, edge ), op;

    ob = SelectObject( dc, b ); op = SelectObject( dc, p );
    Rectangle( dc, x, y + s / 6, x + s * 2 / 5, y + s / 3 );
    Rectangle( dc, x, y + s / 4, x + s, y + s * 5 / 6 );
    SelectObject( dc, ob ); SelectObject( dc, op );
    DeleteObject( b ); DeleteObject( p );
}

static void arrow_head( HDC dc, int x, int y, int dir, int sz )   /* dir: 0 left 1 right 2 up 3 down */
{
    switch (dir)
    {
    case 0: line( dc, x + sz, y - sz, x, y ); line( dc, x, y, x + sz, y + sz ); break;
    case 1: line( dc, x - sz, y - sz, x, y ); line( dc, x, y, x - sz, y + sz ); break;
    case 2: line( dc, x - sz, y + sz, x, y ); line( dc, x, y, x + sz, y - sz ); break;
    default: line( dc, x - sz, y - sz, x, y ); line( dc, x, y, x + sz, y - sz ); break;
    }
}

static void draw_cmd_icon_raw( HDC dc, int id, int x, int y, int s, BOOL enabled )
{
    COLORREF blue = enabled ? RGB(25,110,190) : C_DISABLED;
    COLORREF dark = enabled ? thm.icon : C_DISABLED;
    COLORREF yellow = enabled ? RGB(255,205,80) : RGB(225,225,225);
    COLORREF red = enabled ? RGB(214,60,50) : C_DISABLED;
    COLORREF green = enabled ? RGB(60,160,70) : C_DISABLED;
    HPEN pen = CreatePen( PS_SOLID, max( 1, s / 14 ), dark ), open;
    HBRUSH white = CreateSolidBrush( thm.paper ), none = GetStockObject( NULL_BRUSH ), ob;
    int m = s / 2, q = s / 4;

    open = SelectObject( dc, pen );
    ob = SelectObject( dc, none );
    switch (id)
    {
    case I_BACK: case I_FWD: case I_UP:
    {
        HPEN p2 = CreatePen( PS_SOLID, max( 2, s / 10 ), dark );

        SelectObject( dc, p2 );
        if (id == I_BACK) { line( dc, x + s - q, y + m, x + q, y + m ); arrow_head( dc, x + q, y + m, 0, q ); }
        else if (id == I_FWD) { line( dc, x + q, y + m, x + s - q, y + m ); arrow_head( dc, x + s - q, y + m, 1, q ); }
        else { line( dc, x + m, y + s - q, x + m, y + q ); arrow_head( dc, x + m, y + q, 2, q ); }
        SelectObject( dc, pen ); DeleteObject( p2 );
        break;
    }
    case I_REFRESH:
    {
        HPEN p2 = CreatePen( PS_SOLID, max( 2, s / 10 ), green );

        SelectObject( dc, p2 );
        Arc( dc, x + q / 2, y + q / 2, x + s - q / 2, y + s - q / 2, x + s - q / 2, y + m, x + m, y + q / 2 );
        line( dc, x + m, y + q / 2 - 1, x + m + q, y + q / 2 + 1 );
        line( dc, x + m, y + q / 2 - 1, x + m + q / 2, y + q + 2 );
        SelectObject( dc, pen ); DeleteObject( p2 );
        break;
    }
    case I_COPY:
        SelectObject( dc, white );
        Rectangle( dc, x + q / 2, y + q / 2, x + s * 2 / 3, y + s * 3 / 4 );
        Rectangle( dc, x + s / 3, y + s / 4 + q / 2, x + s - q / 2, y + s - q / 3 );
        break;
    case I_CUT:
        line( dc, x + q, y + q / 2, x + m + 1, y + s * 2 / 3 );
        line( dc, x + s - q, y + q / 2, x + m - 1, y + s * 2 / 3 );
        Ellipse( dc, x + q / 2, y + s * 2 / 3, x + m - 1, y + s - 1 );
        Ellipse( dc, x + m + 1, y + s * 2 / 3, x + s - q / 2, y + s - 1 );
        break;
    case I_PASTE:
    {
        HBRUSH b = CreateSolidBrush( enabled ? RGB(200,160,90) : RGB(225,225,225) );

        SelectObject( dc, b );
        Rectangle( dc, x + q / 2, y + q / 2, x + s - q / 2, y + s - 1 );
        SelectObject( dc, white );
        Rectangle( dc, x + q, y + q + 2, x + s - q, y + s - q / 2 );
        SelectObject( dc, none ); DeleteObject( b );
        Rectangle( dc, x + m - q / 2, y, x + m + q / 2, y + q );
        break;
    }
    case I_LINK:
        Ellipse( dc, x + 1, y + q, x + m + q / 2, y + s - q );
        Ellipse( dc, x + m - q / 2, y + q, x + s - 1, y + s - q );
        break;
    case I_PIN:
    {
        HBRUSH b = CreateSolidBrush( red );
        SelectObject( dc, b );
        Ellipse( dc, x + q, y + 1, x + s - q, y + m );
        SelectObject( dc, none ); DeleteObject( b );
        line( dc, x + m, y + m, x + m, y + s - 1 );
        break;
    }
    case I_MOVE: case I_COPYTO:
        draw_folder_shape( dc, x, y + q / 2, s * 3 / 4, yellow, dark );
        line( dc, x + q, y + s - q / 2, x + s - 1, y + s - q / 2 );
        arrow_head( dc, x + s - 1, y + s - q / 2, 1, q / 2 + 1 );
        if (id == I_COPYTO) line( dc, x + s - q, y + m - 1, x + s - q, y + m + q / 2 );
        break;
    case I_DELETE:
    {
        HPEN p2 = CreatePen( PS_SOLID, max( 2, s / 8 ), red );
        SelectObject( dc, p2 );
        line( dc, x + q / 2, y + q / 2, x + s - q / 2, y + s - q / 2 );
        line( dc, x + s - q / 2, y + q / 2, x + q / 2, y + s - q / 2 );
        SelectObject( dc, pen ); DeleteObject( p2 );
        break;
    }
    case I_RENAME:
        SelectObject( dc, white );
        Rectangle( dc, x, y + q, x + s - 1, y + s - q );
        line( dc, x + q, y + q + 2, x + q, y + s - q - 2 );
        line( dc, x + q - 2, y + q + 2, x + q + 3, y + q + 2 );
        line( dc, x + q - 2, y + s - q - 2, x + q + 3, y + s - q - 2 );
        break;
    case I_NEWFOLDER:
    {
        HPEN p2 = CreatePen( PS_SOLID, max( 2, s / 8 ), green );
        draw_folder_shape( dc, x, y + q / 2, s * 3 / 4, yellow, dark );
        SelectObject( dc, p2 );
        line( dc, x + s - q, y + 1, x + s - q, y + q + 4 );
        line( dc, x + s - q - 3, y + q / 2 + 1, x + s - q + 3, y + q / 2 + 1 );
        SelectObject( dc, pen ); DeleteObject( p2 );
        break;
    }
    case I_NEWITEM:
        SelectObject( dc, white );
        Rectangle( dc, x + q, y, x + s - q / 2, y + s - 1 );
        line( dc, x + q + 3, y + q, x + s - q - 1, y + q );
        line( dc, x + q + 3, y + m, x + s - q - 1, y + m );
        break;
    case I_PROPS:
    {
        HBRUSH b = CreateSolidBrush( enabled ? RGB(40,140,210) : RGB(225,225,225) );

        SelectObject( dc, white );
        Rectangle( dc, x + q / 2, y, x + s - q / 2, y + s - 1 );
        line( dc, x + q, y + q, x + s - q, y + q );
        line( dc, x + q, y + m, x + s - q, y + m );
        SelectObject( dc, b );
        Ellipse( dc, x + m - q, y + s * 2 / 3 - 1, x + m + q, y + s - 1 );
        SelectObject( dc, none ); DeleteObject( b );
        break;
    }
    case I_OPEN: case I_OPENWITH:
        draw_folder_shape( dc, x, y + q / 2, s * 7 / 8, yellow, dark );
        if (id == I_OPENWITH) arrow_head( dc, x + s - q, y + s - q, 3, q / 2 + 1 );
        break;
    case I_SELALL: case I_SELNONE: case I_SELINV:
    {
        HBRUSH b = CreateSolidBrush( blue );
        HPEN p2 = CreatePen( PS_DOT, 1, blue );

        SelectObject( dc, p2 );
        Rectangle( dc, x + 1, y + 1, x + s - 1, y + s - 1 );
        if (id != I_SELNONE)
        {
            SelectObject( dc, b );
            Rectangle( dc, x + q, y + q, id == I_SELALL ? x + s - q : x + m, y + s - q );
        }
        SelectObject( dc, none ); SelectObject( dc, pen ); DeleteObject( b ); DeleteObject( p2 );
        break;
    }
    case I_DESKTOP:
        Rectangle( dc, x, y + q / 2, x + s, y + s - q );
        line( dc, x + m, y + s - q, x + m, y + s - 2 );
        line( dc, x + q, y + s - 2, x + s - q, y + s - 2 );
        arrow_head( dc, x + m, y + m + q / 2, 1, q / 2 );
        break;
    case I_WINDOW:
        SelectObject( dc, white );
        Rectangle( dc, x, y + q / 2, x + s, y + s - q / 2 );
        line( dc, x, y + q + 2, x + s, y + q + 2 );
        break;
    case I_CMD:
    {
        HBRUSH b = CreateSolidBrush( RGB(30,30,30) );
        SelectObject( dc, b );
        Rectangle( dc, x, y + q / 2, x + s, y + s - q / 2 );
        SelectObject( dc, none ); DeleteObject( b );
        { HPEN p2 = CreatePen( PS_SOLID, 1, RGB(230,230,230) ); SelectObject( dc, p2 );
          arrow_head( dc, x + q + 2, y + m, 1, 3 ); line( dc, x + m, y + s - q - 2, x + s - q, y + s - q - 2 );
          SelectObject( dc, pen ); DeleteObject( p2 ); }
        break;
    }
    case I_CLOSE:
    {
        HPEN p2 = CreatePen( PS_SOLID, max( 2, s / 8 ), red );
        SelectObject( dc, p2 );
        line( dc, x + q, y + q, x + s - q, y + s - q );
        line( dc, x + s - q, y + q, x + q, y + s - q );
        SelectObject( dc, pen ); DeleteObject( p2 );
        break;
    }
    case I_NAVPANE: case I_DETPANE:
    {
        HBRUSH b = CreateSolidBrush( blue );
        Rectangle( dc, x, y + q / 2, x + s, y + s - q / 2 );
        SelectObject( dc, b );
        if (id == I_NAVPANE) Rectangle( dc, x, y + q / 2, x + m - q / 2, y + s - q / 2 );
        else Rectangle( dc, x + m + q / 2, y + q / 2, x + s, y + s - q / 2 );
        SelectObject( dc, none ); DeleteObject( b );
        break;
    }
    case I_HIDDEN:
        Ellipse( dc, x, y + q, x + s, y + s - q );
        { HBRUSH b = CreateSolidBrush( dark ); SelectObject( dc, b ); Ellipse( dc, x + m - q / 2, y + m - q / 2, x + m + q / 2, y + m + q / 2 ); SelectObject( dc, none ); DeleteObject( b ); }
        break;
    case I_EXT:
        SelectObject( dc, white );
        Rectangle( dc, x + 1, y + q / 2, x + s - 1, y + s - q / 2 );
        line( dc, x + q, y + m, x + m - 1, y + m );
        Rectangle( dc, x + m + 1, y + m - 2, x + m + 4, y + m + 2 );
        break;
    case I_VIEW_XL: case I_VIEW_L:
        Rectangle( dc, x, y, x + m - 1, y + m - 1 ); Rectangle( dc, x + m + 1, y, x + s, y + m - 1 );
        Rectangle( dc, x, y + m + 1, x + m - 1, y + s ); Rectangle( dc, x + m + 1, y + m + 1, x + s, y + s );
        break;
    case I_VIEW_S:
    {
        int i, j;
        for (i = 0; i < 3; i++) for (j = 0; j < 3; j++)
            Rectangle( dc, x + i * (s / 3) + 1, y + j * (s / 3) + 1, x + i * (s / 3) + s / 3 - 1, y + j * (s / 3) + s / 3 - 1 );
        break;
    }
    case I_VIEW_LIST:
    {
        int i;
        for (i = 0; i < 3; i++) { Rectangle( dc, x, y + i * (s / 3) + 1, x + 3, y + i * (s / 3) + 4 ); line( dc, x + 5, y + i * (s / 3) + 2, x + s / 2 - 1, y + i * (s / 3) + 2 );
                                   Rectangle( dc, x + m + 1, y + i * (s / 3) + 1, x + m + 4, y + i * (s / 3) + 4 ); line( dc, x + m + 6, y + i * (s / 3) + 2, x + s, y + i * (s / 3) + 2 ); }
        break;
    }
    case I_VIEW_DET:
    {
        int i;
        for (i = 0; i < 4; i++) { Rectangle( dc, x, y + i * (s / 4) + 1, x + 3, y + i * (s / 4) + 3 ); line( dc, x + 5, y + i * (s / 4) + 2, x + s, y + i * (s / 4) + 2 ); }
        break;
    }
    case I_VIEW_TILE:
        Rectangle( dc, x, y + 1, x + 5, y + m - 1 ); line( dc, x + 7, y + 3, x + s, y + 3 ); line( dc, x + 7, y + m - 3, x + s, y + m - 3 );
        Rectangle( dc, x, y + m + 1, x + 5, y + s - 1 ); line( dc, x + 7, y + m + 3, x + s, y + m + 3 ); line( dc, x + 7, y + s - 3, x + s, y + s - 3 );
        break;
    case I_SORT:
        line( dc, x + q, y + 1, x + q, y + s - 2 ); arrow_head( dc, x + q, y + s - 2, 3, q / 2 + 1 );
        line( dc, x + m, y + q, x + s - 1, y + q ); line( dc, x + m, y + m, x + s - q, y + m ); line( dc, x + m, y + s - q, x + s - q * 2, y + s - q );
        break;
    case I_RIBBON:
        arrow_head( dc, x + m, y + m, 2, q );
        break;
    case I_SEARCH:
        Ellipse( dc, x, y, x + m + q / 2, y + m + q / 2 );
        { HPEN p2 = CreatePen( PS_SOLID, max( 2, s / 8 ), dark ); SelectObject( dc, p2 ); line( dc, x + m, y + m, x + s - 1, y + s - 1 ); SelectObject( dc, pen ); DeleteObject( p2 ); }
        break;
    case I_FOLDER:
        draw_folder_shape( dc, x, y, s, yellow, enabled ? RGB(200,150,40) : C_DISABLED );
        break;
    case I_PC:
        Rectangle( dc, x, y + 1, x + s, y + s * 2 / 3 );
        line( dc, x + m, y + s * 2 / 3, x + m, y + s - 3 ); line( dc, x + q, y + s - 2, x + s - q, y + s - 2 );
        break;
    case I_STAR:
    {
        static const int unit[10][2] = { {0,-1000},{224,-309},{951,-309},{363,118},{588,809},{0,382},{-588,809},{-363,118},{-951,-309},{-224,-309} };
        POINT p[10];
        int i;
        HBRUSH b = CreateSolidBrush( RGB(255,196,40) );
        for (i = 0; i < 10; i++)
        {
            p[i].x = x + m + unit[i][0] * (s / 2 - 1) / 1000;
            p[i].y = y + m + unit[i][1] * (s / 2 - 1) / 1000;
        }
        SelectObject( dc, b ); Polygon( dc, p, 10 ); SelectObject( dc, none ); DeleteObject( b );
        break;
    }
    case I_DRIVE:
        SelectObject( dc, white );
        Rectangle( dc, x, y + q, x + s, y + s - q );
        { HBRUSH b = CreateSolidBrush( green ); SelectObject( dc, b ); Rectangle( dc, x + s - q - 2, y + m + 1, x + s - q + 1, y + m + 4 ); SelectObject( dc, none ); DeleteObject( b ); }
        break;
    case I_ZIP: case I_UNZIP:
    {
        int k;

        draw_folder_shape( dc, x, y + q / 2, s * 7 / 8, yellow, dark );
        for (k = 0; k < 4; k++) Rectangle( dc, x + m - 2, y + q + k * (s / 6), x + m + 2, y + q + k * (s / 6) + s / 10 );
        if (id == I_UNZIP) { line( dc, x + s - q, y + m, x + s - q, y + s - 2 ); arrow_head( dc, x + s - q, y + s - 2, 3, q / 2 + 1 ); }
        break;
    }
    case I_UNDO:
    {
        HPEN p2 = CreatePen( PS_SOLID, max( 2, s / 10 ), blue );

        SelectObject( dc, p2 );
        Arc( dc, x + q / 2, y + q / 2, x + s - q / 2, y + s - q / 2, x + m, y + q / 2, x + s - q / 2, y + m );
        line( dc, x + m, y + q / 2 - 1, x + m - q, y + q / 2 + 1 );
        line( dc, x + m, y + q / 2 - 1, x + m - q / 2, y + q + 2 );
        SelectObject( dc, pen ); DeleteObject( p2 );
        break;
    }
    case I_OPTIONS:
    {
        int k;

        Ellipse( dc, x + q, y + q, x + s - q, y + s - q );
        for (k = 0; k < 4; k++)
        {
            static const int dx[4] = { 1, 0, -1, 0 }, dy[4] = { 0, 1, 0, -1 };
            line( dc, x + m + dx[k] * (m - q), y + m + dy[k] * (m - q), x + m + dx[k] * (m - 1), y + m + dy[k] * (m - 1) );
        }
        break;
    }
    case I_THEME:
    {
        HBRUSH b = CreateSolidBrush( enabled ? thm.icon : C_DISABLED );

        Ellipse( dc, x, y, x + s, y + s );
        SelectObject( dc, b );
        Pie( dc, x, y, x + s, y + s, x + m, y, x + m, y + s );
        SelectObject( dc, none ); DeleteObject( b );
        break;
    }
    case I_TAB:
        Rectangle( dc, x, y + q, x + s, y + s - q / 2 );
        Rectangle( dc, x + q / 2, y + q / 2, x + m + q, y + q );
        break;
    case I_BACKUP: case I_RESTORE:
        Rectangle( dc, x, y + q, x + s, y + s - 1 );
        line( dc, x, y + q + q / 2, x + s, y + q + q / 2 );
        if (id == I_BACKUP) { line( dc, x + m, y, x + m, y + s - q ); arrow_head( dc, x + m, y + s - q, 3, q / 2 + 1 ); }
        else { line( dc, x + m, y + s - q, x + m, y ); arrow_head( dc, x + m, y, 2, q / 2 + 1 ); }
        break;
    case I_LOCK:
        Rectangle( dc, x + q / 2, y + m - 1, x + s - q / 2, y + s - 1 );
        Arc( dc, x + q, y, x + s - q, y + s - q, x + s - q, y + m - 1, x + q, y + m - 1 );
        break;
    case I_HISTORY:
        Ellipse( dc, x, y, x + s, y + s );
        line( dc, x + m, y + m, x + m, y + q ); line( dc, x + m, y + m, x + m + q, y + m );
        break;
    default: break;
    }
    SelectObject( dc, open );
    SelectObject( dc, ob );
    DeleteObject( pen );
    DeleteObject( white );
}

/* the ribbon icons are drawn at 4x and reduced: smooth edges and a transparent background */
static void draw_cmd_icon( HDC dc, int id, int x, int y, int s, BOOL enabled )
{
    static struct { int id, s; BOOL en; COLORREF ink, paper; HICON ic; } cache[320];
    static int ncache;
    int i, c = s * 4;

    if (s < 8 || s > 96) { draw_cmd_icon_raw( dc, id, x, y, s, enabled ); return; }
    for (i = 0; i < ncache; i++)
        if (cache[i].id == id && cache[i].s == s && cache[i].en == enabled && cache[i].ink == thm.icon && cache[i].paper == thm.paper) break;
    if (i == ncache)
    {
        BITMAPINFO bi;
        DWORD *big = NULL, *out = NULL;
        HDC mdc = CreateCompatibleDC( NULL );
        HBITMAP b1, b2, old, mask;
        HICON ic = NULL;
        RECT all = { 0, 0, c, c };
        int px, py;

        memset( &bi, 0, sizeof(bi) );
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader); bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        bi.bmiHeader.biWidth = c; bi.bmiHeader.biHeight = -c;
        b1 = CreateDIBSection( mdc, &bi, DIB_RGB_COLORS, (void **)&big, NULL, 0 );
        bi.bmiHeader.biWidth = s; bi.bmiHeader.biHeight = -s;
        b2 = CreateDIBSection( mdc, &bi, DIB_RGB_COLORS, (void **)&out, NULL, 0 );
        if (b1 && b2 && big && out)
        {
            HBRUSH kb = CreateSolidBrush( RGB(255, 0, 255) );

            old = SelectObject( mdc, b1 );
            FillRect( mdc, &all, kb );
            DeleteObject( kb );
            draw_cmd_icon_raw( mdc, id, 0, 0, c, enabled );
            GdiFlush();
            for (py = 0; py < s; py++)
                for (px = 0; px < s; px++)
                {
                    int cnt = 0, r = 0, g = 0, b = 0, xx, yy;

                    for (yy = 0; yy < 4; yy++)
                        for (xx = 0; xx < 4; xx++)
                        {
                            DWORD p = big[(py * 4 + yy) * c + px * 4 + xx] & 0xffffff;

                            if (p == 0xff00ff) continue;
                            cnt++; r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255;
                        }
                    out[py * s + px] = cnt ? (((DWORD)(cnt * 255 / 16) << 24) | ((DWORD)(r / 16) << 16) | ((DWORD)(g / 16) << 8) | (DWORD)(b / 16)) : 0;
                }
            SelectObject( mdc, old );
            mask = CreateBitmap( s, s, 1, 1, NULL );
            { ICONINFO ii; ii.fIcon = TRUE; ii.xHotspot = ii.yHotspot = 0; ii.hbmMask = mask; ii.hbmColor = b2; ic = CreateIconIndirect( &ii ); }
            DeleteObject( mask );
        }
        if (b1) DeleteObject( b1 );
        if (b2) DeleteObject( b2 );
        DeleteDC( mdc );
        if (!ic || ncache >= (int)ARRAY_SIZE(cache)) { if (ic) DestroyIcon( ic ); draw_cmd_icon_raw( dc, id, x, y, s, enabled ); return; }
        cache[i].id = id; cache[i].s = s; cache[i].en = enabled; cache[i].ink = thm.icon; cache[i].paper = thm.paper; cache[i].ic = ic;
        ncache++;
    }
    DrawIconEx( dc, x, y, cache[i].ic, s, s, 0, NULL, DI_NORMAL );
}

/* ------------------------------------------------------------------ */
/* ribbon definition                                                    */
/* ------------------------------------------------------------------ */
static struct rgroup grp_file[] =
{
    { L"Window", {
        { IDM_NEWWINDOW, L"New window", I_WINDOW, TRUE },
        { IDM_NEWTAB, L"New tab", I_TAB, TRUE },
        { IDM_CMD, L"Command prompt", I_CMD, TRUE } }, 3 },
    { L"Quick access", {
        { IDM_PIN, L"Pin to Quick access", I_PIN, TRUE },
        { IDM_DESKTOP_SHORTCUT, L"Desktop shortcut", I_DESKTOP, TRUE },
        { IDM_COPY_PATH, L"Copy path", I_LINK, TRUE } }, 3 },
    { L"History", {
        { IDM_CLEAR_HISTORY, L"Clear history", I_HISTORY, TRUE } }, 1 },
    { L"Options", {
        { IDM_PROPERTIES, L"Properties", I_PROPS, TRUE },
        { IDM_OPTIONS, L"Options", I_OPTIONS, TRUE },
        { IDM_CLOSE, L"Close", I_CLOSE, TRUE } }, 3 },
};

static struct rgroup grp_home[] =
{
    { L"Clipboard", {
        { IDM_PIN, L"Pin to Quick access", I_PIN, TRUE },
        { IDM_COPY, L"Copy", I_COPY, TRUE },
        { IDM_PASTE, L"Paste", I_PASTE, TRUE },
        { IDM_CUT, L"Cut", I_CUT },
        { IDM_COPY_PATH, L"Copy path", I_LINK },
        { IDM_PASTE_SHORTCUT, L"Paste shortcut", I_LINK } }, 6 },
    { L"Organize", {
        { IDM_MOVETO, L"Move to", I_MOVE, TRUE, TRUE },
        { IDM_COPYTO, L"Copy to", I_COPYTO, TRUE, TRUE },
        { IDM_DELETE, L"Delete", I_DELETE, TRUE, TRUE },
        { IDM_RENAME, L"Rename", I_RENAME, TRUE },
        { IDM_BATCH, L"Batch rename", I_RENAME, TRUE } }, 5 },
    { L"New", {
        { IDM_NEWFOLDER, L"New folder", I_NEWFOLDER, TRUE },
        { IDM_NEWITEM, L"New item", I_NEWITEM, FALSE, TRUE },
        { IDM_NEWTAB, L"New tab", I_TAB, FALSE } }, 3 },
    { L"Open", {
        { IDM_PROPERTIES, L"Properties", I_PROPS, TRUE },
        { IDM_OPEN, L"Open", I_OPEN },
        { IDM_OPENWITH, L"Open with", I_OPENWITH },
        { IDM_UNDO, L"Undo", I_UNDO } }, 4 },
    { L"Select", {
        { IDM_SELALL, L"Select all", I_SELALL },
        { IDM_SELNONE, L"Select none", I_SELNONE },
        { IDM_SELINV, L"Invert selection", I_SELINV } }, 3 },
    { L"Search", {
        { IDM_SEARCH_RUN, L"Search", I_SEARCH, TRUE },
        { IDM_SEARCH_SUB, L"Sub-folders", I_FOLDER, FALSE, FALSE, TRUE },
        { IDM_SEARCH_EXT, L"File type", I_SEARCH, FALSE, TRUE },
        { IDM_SEARCH_HIST, L"History", I_HISTORY, FALSE, TRUE } }, 4 },
};

static struct rgroup grp_share[] =
{
    { L"Send", {
        { IDM_NEW_SHORTCUT, L"Create shortcut", I_LINK, TRUE },
        { IDM_DESKTOP_SHORTCUT, L"Desktop shortcut", I_DESKTOP, TRUE },
        { IDM_COPY_PATH, L"Copy path", I_LINK, TRUE } }, 3 },
    { L"Compress", {
        { IDM_ZIP, L"Zip", I_ZIP, TRUE },
        { IDM_UNZIP, L"Extract all", I_UNZIP, TRUE },
        { IDM_EXTRACT_TO, L"Extract to...", I_UNZIP, TRUE },
        { IDM_COMPRESS_TO, L"Compress...", I_ZIP, TRUE },
        { IDM_ARC_BROWSE, L"Browse archive", I_OPEN, TRUE },
        { IDM_7ZIP, L"7-Zip", I_ZIP },
        { IDM_WINRAR, L"WinRAR", I_ZIP } }, 7 },
    { L"Window", {
        { IDM_NEWWINDOW, L"New window", I_WINDOW, TRUE },
        { IDM_CMD, L"Command prompt", I_CMD, TRUE } }, 2 },
};

static struct rgroup grp_view[] =
{
    { L"Panes", {
        { IDM_NAVPANE, L"Navigation pane", I_NAVPANE, TRUE, FALSE, TRUE },
        { IDM_DETAILSPANE, L"Details pane", I_DETPANE, TRUE, FALSE, TRUE },
        { IDM_PREVIEW, L"Preview", I_DETPANE, FALSE, FALSE, TRUE } }, 3 },
    { L"Layout", {
        { IDM_VIEW_LARGE, L"Large icons", I_VIEW_L, FALSE, FALSE, TRUE },
        { IDM_VIEW_SMALL, L"Small icons", I_VIEW_S, FALSE, FALSE, TRUE },
        { IDM_VIEW_LIST, L"List", I_VIEW_LIST, FALSE, FALSE, TRUE },
        { IDM_VIEW_DETAILS, L"Details", I_VIEW_DET, FALSE, FALSE, TRUE },
        { IDM_VIEW_TILES, L"Tiles", I_VIEW_TILE, FALSE, FALSE, TRUE },
        { IDM_VIEW_XLARGE, L"Extra large", I_VIEW_XL, FALSE, FALSE, TRUE },
        { IDM_ZEBRA, L"Striped rows", I_VIEW_DET, FALSE, FALSE, TRUE },
        { IDM_LOCKVIEW, L"Lock view for this folder", I_LOCK } }, 8 },
    { L"Theme", {
        { IDM_THEME, L"Dark mode", I_THEME, TRUE, FALSE, TRUE },
        { IDM_ACCENT, L"Accent colour", I_THEME, TRUE, TRUE } }, 2 },
    { L"Current view", {
        { IDM_SORT, L"Sort by", I_SORT, TRUE, TRUE },
        { IDM_AUTOSIZE, L"Size all columns", I_VIEW_DET } }, 2 },
    { L"Show/hide", {
        { IDM_EXTENSIONS, L"File name extensions", I_EXT, FALSE, FALSE, TRUE },
        { IDM_HIDDEN, L"Hidden items", I_HIDDEN, FALSE, FALSE, TRUE },
        { IDM_RIBBON_TOGGLE, L"Collapse the ribbon", I_RIBBON },
        { IDM_OPTIONS, L"Options", I_OPTIONS } }, 4 },
};

static struct rgroup grp_games[] =
{
    { L"Game saves (.gs)", {
        { IDM_GAMES, L"Games", I_STAR, TRUE },
        { IDM_GS_BACKUP, L"Back up (.gs)", I_BACKUP, TRUE },
        { IDM_GS_RESTORE, L"Restore .gs", I_RESTORE, TRUE } }, 3 },
    { L"Winlator (.wcb)", {
        { IDM_WLB_WIN, L"Containers", I_DRIVE, TRUE },
        { IDM_WCB_BACKUP, L"Back up container", I_BACKUP, TRUE },
        { IDM_WCB_RESTORE, L"Restore .wcb", I_RESTORE, TRUE } }, 3 },
    { L"Lock (.wel)", {
        { IDM_WEL_LOCK, L"Lock with password", I_LOCK, TRUE },
        { IDM_WEL_UNLOCK, L"Unlock .wel", I_LOCK, TRUE } }, 2 },
    { L"Rules (.wr)", {
        { IDM_RULES, L"File rules", I_HISTORY, TRUE } }, 1 },
    { L"Settings (.fmb)", {
        { IDM_FMB_BACKUP, L"Back up settings", I_BACKUP, TRUE },
        { IDM_FMB_RESTORE, L"Restore settings", I_RESTORE, TRUE } }, 2 },
    { L"Undo", {
        { IDM_UNDO, L"Undo last change", I_UNDO, TRUE } }, 1 },
};

static struct rgroup grp_style[] =
{
    { L"Look", {
        { IDM_THEME, L"Dark mode", I_THEME, TRUE, FALSE, TRUE },
        { IDM_ACCENT, L"Accent colour", I_THEME, TRUE, TRUE },
        { IDM_ZEBRA, L"Striped rows", I_VIEW_DET, FALSE, FALSE, TRUE },
        { IDM_EXTENSIONS, L"File name extensions", I_EXT, FALSE, FALSE, TRUE } }, 4 },
    { L"Panes", {
        { IDM_NAVPANE, L"Navigation pane", I_NAVPANE, TRUE, FALSE, TRUE },
        { IDM_DETAILSPANE, L"Details pane", I_DETPANE, TRUE, FALSE, TRUE },
        { IDM_PREVIEW, L"Preview", I_DETPANE, FALSE, FALSE, TRUE },
        { IDM_NAV_RESET, L"Reset pane order", I_REFRESH } }, 4 },
    { L"Icons", {
        { IDM_FA_ICONS, L"FileAngel icons", I_STAR, TRUE, FALSE, TRUE },
        { IDM_ICON_FOLDER, L"Folder icon...", I_FOLDER },
        { IDM_ICON_TYPE, L"Icon of this file type...", I_OPEN },
        { IDM_ICON_RESET, L"Reset icons", I_UNDO } }, 4 },
    { L"Shortcuts", {
        { IDM_NEW_SHORTCUT, L"Create shortcut", I_OPEN },
        { IDM_DESKTOP_SHORTCUT, L"Send to Desktop", I_OPEN },
        { IDM_CUSTOM_SHORTCUT, L"Custom desktop shortcut...", I_STAR, TRUE },
        { IDM_PIN, L"Add to Favorites", I_STAR } }, 4 },
    { L"Window", {
        { IDM_OPTIONS, L"Options", I_OPTIONS } }, 1 },
};

static struct rgroup *tab_groups( int tab, int *count )
{
    switch (tab)
    {
    case 0: *count = ARRAY_SIZE(grp_file);  return grp_file;
    case 1: *count = ARRAY_SIZE(grp_home);  return grp_home;
    case 2: *count = ARRAY_SIZE(grp_share); return grp_share;
    case 3: *count = ARRAY_SIZE(grp_view);  return grp_view;
    case 4: *count = ARRAY_SIZE(grp_games); return grp_games;
    case 5: *count = ARRAY_SIZE(grp_style); return grp_style;
    }
    *count = 0;
    return NULL;
}

static HDC measure_dc;

static int text_w( const WCHAR *t, HFONT f )
{
    SIZE sz;
    HDC dc = measure_dc ? measure_dc : GetDC( main_wnd );
    HGDIOBJ old = SelectObject( dc, f );

    GetTextExtentPoint32W( dc, t, lstrlenW( t ), &sz );
    SelectObject( dc, old );
    if (!measure_dc) ReleaseDC( main_wnd, dc );
    return sz.cx;
}

/* a long caption of a big button is split in two lines at its first space */
static void split_caption( const WCHAR *label, WCHAR *l1, WCHAR *l2 )
{
    const WCHAR *sp = wcschr( label, ' ' );

    l1[0] = l2[0] = 0;
    if (sp && lstrlenW( label ) > 8)
    {
        lstrcpynW( l1, label, (int)(sp - label) + 1 );
        lstrcpyW( l2, sp + 1 );
    }
    else lstrcpyW( l1, label );
}

static int tab_height( void ) { return S(27); }
static int panel_height( void ) { return S(92); }
static int navrow_height( void ) { return S(40); }
static int status_height( void ) { return S(24); }

static void layout_rr( void )
{
    int count, g, i, x = S(6), top, ph, big_h, small_h;
    struct rgroup *grp;

    n_rr = 0;
    if (ribbon_collapsed || !main_wnd) return;
    if (!(grp = tab_groups( cur_tab, &count ))) return;

    measure_dc = GetDC( main_wnd );
    top = tab_height() + S(3);
    ph = panel_height() - S(6);
    big_h = ph - S(18);
    small_h = big_h / 3;

    for (g = 0; g < count; g++)
    {
        int gx0 = x, col_count = 0, col_w = 0, col_x = 0;
        BOOL in_col = FALSE;

        for (i = 0; i < grp[g].n; i++)
        {
            struct rbtn *b = &grp[g].btn[i];

            if (n_rr >= MAX_RR) break;
            if (b->big)
            {
                WCHAR l1[64], l2[64];
                int w;

                if (in_col) { x = col_x + col_w + S(2); in_col = FALSE; col_count = 0; }
                split_caption( b->label, l1, l2 );
                w = max( text_w( l1, font_ui ), text_w( l2, font_ui ) ) + S(14);
                w = max( w, S(50) );
                SetRect( &rr[n_rr].rc, x, top, x + w, top + big_h );
                rr[n_rr].id = b->id; rr[n_rr].group = g; rr[n_rr].big = TRUE; rr[n_rr].drop = b->drop;
                n_rr++;
                x += w + S(2);
            }
            else
            {
                int w = S(26) + text_w( b->label, font_ui ) + S(10) + (b->drop ? S(12) : 0);

                if (!in_col) { in_col = TRUE; col_count = 0; col_x = x; col_w = 0; }
                col_w = max( col_w, w );
                SetRect( &rr[n_rr].rc, col_x, top + col_count * small_h, col_x + w, top + (col_count + 1) * small_h );
                rr[n_rr].id = b->id; rr[n_rr].group = g; rr[n_rr].big = FALSE; rr[n_rr].drop = b->drop;
                n_rr++;
                col_count++;
                if (col_count == 3)
                {
                    int k;
                    for (k = n_rr - 3; k < n_rr; k++) rr[k].rc.right = col_x + col_w;
                    x = col_x + col_w + S(2);
                    in_col = FALSE; col_count = 0;
                }
            }
        }
        if (in_col)
        {
            int k;
            for (k = n_rr - col_count; k < n_rr; k++) rr[k].rc.right = col_x + col_w;
            x = col_x + col_w + S(2);
            in_col = FALSE;
        }
        /* remember the group's horizontal span in the first rect after the last button */
        if (n_rr < MAX_RR)
        {
            SetRect( &rr[n_rr].rc, gx0, 0, x, 0 );
            rr[n_rr].id = -1; rr[n_rr].group = g;
            n_rr++;
        }
        x += S(10);
    }
    ReleaseDC( main_wnd, measure_dc );
    measure_dc = NULL;
}

/* ------------------------------------------------------------------ */
/* state of commands                                                    */
/* ------------------------------------------------------------------ */
static BOOL clipboard_has_files( void )
{
    return IsClipboardFormatAvailable( CF_HDROP );
}

static BOOL cmd_enabled( int id )
{
    BOOL folder = cur_path[0] != 0;

    switch (id)
    {
    case IDM_COPY: case IDM_CUT: case IDM_DELETE: case IDM_MOVETO: case IDM_COPYTO:
        return sel_count > 0 && folder;
    case IDM_RENAME: return sel_count == 1 && folder;
    case IDM_OPEN: case IDM_OPENWITH: return sel_count == 1;
    case IDM_ZIP: return sel_count > 0 && folder && !in_search_results;
    case IDM_COMPRESS_TO: return sel_count > 0 && folder && !in_search_results;
    case IDM_ARC_BROWSE: return sel_count == 1 && folder;
    case IDM_UNZIP: case IDM_EXTRACT_TO: return sel_count == 1 && folder && selected_is_zip();
    case IDM_UNDO: return undo_count > 0;
    case IDM_BATCH: return sel_count > 0 && folder && !in_search_results;
    case IDM_GS_BACKUP: return folder;
    case IDM_WCB_BACKUP: return TRUE;
    case IDM_WEL_LOCK: return sel_count > 0 && folder && !in_search_results;
    case IDM_WEL_UNLOCK: return selected_ext_is( L".wel" );
    case IDM_GS_RESTORE: return selected_ext_is( L".gs" );
    case IDM_WCB_RESTORE: return selected_ext_is( L".wcb" );
    case IDM_7ZIP: return sel_count > 0 && find_archiver( TRUE, NULL );
    case IDM_WINRAR: return sel_count > 0 && find_archiver( FALSE, NULL );
    case IDM_NEWTAB: return TRUE;
    case IDM_PASTE: case IDM_PASTE_SHORTCUT: return folder && clipboard_has_files();
    case IDM_NEWFOLDER: case IDM_NEWITEM: return folder;
    case IDM_NEW_SHORTCUT: case IDM_DESKTOP_SHORTCUT: return sel_count > 0 || folder;
    case IDM_PIN: return folder || sel_count == 1;
    case IDM_UP: return folder;
    case IDM_BACK: return hist_pos > 0;
    case IDM_FORWARD: return hist_pos < hist_count - 1;
    }
    return TRUE;
}

static BOOL cmd_checked( int id )
{
    switch (id)
    {
    case IDM_NAVPANE: return show_nav;
    case IDM_DETAILSPANE: return show_details;
    case IDM_HIDDEN: return show_hidden;
    case IDM_THEME: return thm.dark;
    case IDM_ZEBRA: return zebra;
    case IDM_FA_ICONS: return fa_icons;
    case IDM_SEARCH_SUB: return search_sub;
    case IDM_PREVIEW: return show_preview;
    case IDM_EXTENSIONS: return show_ext;
    case IDM_VIEW_XLARGE: return view_mode == FMV_XLARGE;
    case IDM_VIEW_LARGE: return view_mode == FMV_LARGE;
    case IDM_VIEW_SMALL: return view_mode == FMV_SMALL;
    case IDM_VIEW_LIST: return view_mode == FMV_LIST;
    case IDM_VIEW_DETAILS: return view_mode == FMV_DETAILS;
    case IDM_VIEW_TILES: return view_mode == FMV_TILES;
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* painting                                                             */
/* ------------------------------------------------------------------ */
static void fill( HDC dc, const RECT *rc, COLORREF c )
{
    HBRUSH b = CreateSolidBrush( c );

    FillRect( dc, rc, b );
    DeleteObject( b );
}

static void frame( HDC dc, const RECT *rc, COLORREF c )
{
    HBRUSH b = CreateSolidBrush( c );

    FrameRect( dc, rc, b );
    DeleteObject( b );
}

static void text_out( HDC dc, const WCHAR *t, RECT *rc, UINT fmt, COLORREF c, HFONT f )
{
    HGDIOBJ old = SelectObject( dc, f );

    SetTextColor( dc, c );
    SetBkMode( dc, TRANSPARENT );
    DrawTextW( dc, t, -1, rc, fmt | DT_NOPREFIX );
    SelectObject( dc, old );
}

static const WCHAR *label_of( int id )
{
    int count, g, i;
    struct rgroup *grp;
    int t;

    for (t = 1; t < N_RTABS; t++)
    {
        grp = tab_groups( t, &count );
        for (g = 0; g < count; g++)
            for (i = 0; i < grp[g].n; i++)
                if (grp[g].btn[i].id == id) return grp[g].btn[i].label;
    }
    return L"";
}

static int icon_of( int id )
{
    int count, g, i, t;
    struct rgroup *grp;

    for (t = 1; t < N_RTABS; t++)
    {
        grp = tab_groups( t, &count );
        for (g = 0; g < count; g++)
            for (i = 0; i < grp[g].n; i++)
                if (grp[g].btn[i].id == id) return grp[g].btn[i].icon;
    }
    return I_NONE;
}

static void paint_ribbon( HDC dc )
{
    RECT rc;
    int i, count, th = tab_height();
    struct rgroup *grp = tab_groups( cur_tab, &count );

    fill( dc, &r_ribbon, C_WHITE );

    /* tab row */
    for (i = 0; i < N_RTABS; i++)
    {
        BOOL sel = (i == cur_tab) && !(i == 0);  /* File tab keeps its blue look */
        COLORREF fg = C_TEXT;
        rc = tab_rc[i];
        if (i == 0)
        {
            fill( dc, &rc, hot_rr == 1000 ? RGB(20,100,170) : C_ACCENT );
            fg = C_WHITE;
        }
        else if (sel && !ribbon_collapsed)
        {
            RECT t = rc;
            fill( dc, &t, C_RIBBON );
            { HPEN p = CreatePen( PS_SOLID, 1, C_RIBBON_LN ), o = SelectObject( dc, p );
              line( dc, t.left, t.bottom - 1, t.left, t.top ); line( dc, t.left, t.top, t.right - 1, t.top );
              line( dc, t.right - 1, t.top, t.right - 1, t.bottom );
              SelectObject( dc, o ); DeleteObject( p ); }
        }
        else if (hot_rr == 1000 + i) fill( dc, &rc, C_HOVER );
        text_out( dc, tab_names[i], &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE, fg, font_ui );
    }
    /* collapse chevron on the right */
    r_collapse.left = r_ribbon.right - S(28); r_collapse.right = r_ribbon.right - S(4);
    r_collapse.top = S(2); r_collapse.bottom = th - S(2);
    if (hot_rr == 2000) fill( dc, &r_collapse, C_HOVER );
    draw_cmd_icon( dc, I_RIBBON, r_collapse.left + S(6), r_collapse.top + S(3), S(12), TRUE );

    if (ribbon_collapsed) { SetRect( &rc, 0, th, r_ribbon.right, th + 1 ); fill( dc, &rc, C_RIBBON_LN ); return; }

    /* command strip */
    SetRect( &rc, 0, th, r_ribbon.right, r_ribbon.bottom - 1 );
    fill( dc, &rc, C_RIBBON );
    SetRect( &rc, 0, th - 1, r_ribbon.right, th );
    fill( dc, &rc, C_RIBBON_LN );
    SetRect( &rc, 0, r_ribbon.bottom - 1, r_ribbon.right, r_ribbon.bottom );
    fill( dc, &rc, C_RIBBON_LN );

    if (!grp) return;

    for (i = 0; i < n_rr; i++)
    {
        const struct rrect *r = &rr[i];

        if (r->id == -1)      /* group caption + separator */
        {
            RECT cap;
            HPEN p = CreatePen( PS_SOLID, 1, C_RIBBON_LN ), o;

            SetRect( &cap, r->rc.left, r_ribbon.bottom - S(21), r->rc.right, r_ribbon.bottom - S(3) );
            text_out( dc, grp[r->group].name, &cap, DT_CENTER | DT_VCENTER | DT_SINGLELINE, C_GRAY, font_small );
            o = SelectObject( dc, p );
            line( dc, r->rc.right + S(4), th + S(6), r->rc.right + S(4), r_ribbon.bottom - S(5) );
            SelectObject( dc, o ); DeleteObject( p );
        }
        else
        {
            BOOL en = cmd_enabled( r->id ), chk = cmd_checked( r->id );
            BOOL hot = hot_rr == i, down = press_rr == i && hot;
            const WCHAR *label = label_of( r->id );
            int ic = icon_of( r->id );
            RECT b = r->rc;

            if (down) fill( dc, &b, C_PRESS );
            else if (chk) { fill( dc, &b, C_HOVER ); frame( dc, &b, RGB(150,175,215) ); }
            else if (hot && en) fill( dc, &b, C_HOVER );

            if (r->big)
            {
                WCHAR l1[64], l2[64];
                RECT t;
                int isz = S(32);

                draw_cmd_icon( dc, ic, (b.left + b.right - isz) / 2, b.top + S(5), isz, en );
                split_caption( label, l1, l2 );
                SetRect( &t, b.left, b.top + S(5) + isz + S(2), b.right, b.top + S(5) + isz + S(2) + S(15) );
                text_out( dc, l1, &t, DT_CENTER | DT_SINGLELINE | DT_VCENTER, en ? C_TEXT : C_DISABLED, font_ui );
                OffsetRect( &t, 0, S(14) );
                if (l2[0]) text_out( dc, l2, &t, DT_CENTER | DT_SINGLELINE | DT_VCENTER, en ? C_TEXT : C_DISABLED, font_ui );
                if (r->drop)
                {
                    HPEN p = CreatePen( PS_SOLID, 1, en ? C_TEXT : C_DISABLED ), o = SelectObject( dc, p );
                    int ax = (b.left + b.right) / 2 + (l2[0] ? text_w( l2, font_ui ) / 2 + S(7) : 0);

                    arrow_head( dc, ax, t.top + S(6), 3, S(3) );
                    SelectObject( dc, o ); DeleteObject( p );
                }
            }
            else
            {
                RECT t;
                int isz = S(16);

                draw_cmd_icon( dc, ic, b.left + S(5), (b.top + b.bottom - isz) / 2, isz, en );
                SetRect( &t, b.left + S(26), b.top, b.right - (r->drop ? S(12) : S(2)), b.bottom );
                text_out( dc, label, &t, DT_LEFT | DT_SINGLELINE | DT_VCENTER, en ? C_TEXT : C_DISABLED, font_ui );
                if (r->drop)
                {
                    HPEN p = CreatePen( PS_SOLID, 1, en ? C_TEXT : C_DISABLED ), o = SelectObject( dc, p );
                    arrow_head( dc, b.right - S(9), (b.top + b.bottom) / 2 - S(1), 3, S(3) );
                    SelectObject( dc, o ); DeleteObject( p );
                }
            }
        }
    }
}

static void nav_button( HDC dc, const RECT *rc, int icon, BOOL en, BOOL hot )
{
    if (hot && en) fill( dc, rc, C_HOVER );
    draw_cmd_icon( dc, icon, (rc->left + rc->right) / 2 - S(8), (rc->top + rc->bottom) / 2 - S(8), S(16), en );
}

static void build_crumbs( void )
{
    WCHAR acc[MAX_PATH], tmp[MAX_PATH];
    const WCHAR *p = cur_path;
    int n = 0;

    n_crumbs = 0;
    lstrcpyW( crumbs[0].path, L"" );
    n = 1;
    if (cur_path[0])
    {
        acc[0] = 0;
        while (*p && n < (int)ARRAY_SIZE(crumbs))
        {
            const WCHAR *e = p;
            int len;

            while (*e && *e != '\\') e++;
            len = (int)(e - p);
            if (len)
            {
                lstrcpynW( tmp, p, min( len + 1, MAX_PATH ) );
                if (acc[0]) { lstrcatW( acc, L"\\" ); lstrcatW( acc, tmp ); }
                else lstrcpyW( acc, tmp );
                lstrcpyW( crumbs[n].path, acc );
                if (is_root_path( acc )) lstrcatW( crumbs[n].path, L"\\" );
                n++;
            }
            p = *e ? e + 1 : e;
        }
    }
    n_crumbs = n;
}

static const WCHAR *crumb_label( int i, WCHAR *buf )
{
    const WCHAR *p;

    if (i == 0) return L"This PC";
    p = wcsrchr( crumbs[i].path, '\\' );
    if (is_root_path( crumbs[i].path ))
    {
        lstrcpynW( buf, crumbs[i].path, 3 );
        return buf;
    }
    return p ? p + 1 : crumbs[i].path;
}

static void paint_navrow( HDC dc )
{
    RECT rc;
    int i, x, avail, w[24], total = 0, first = 0;
    WCHAR buf[MAX_PATH];

    fill( dc, &r_navrow, C_WHITE );
    nav_button( dc, &r_back, I_BACK, cmd_enabled( IDM_BACK ), hot_nav == 0 );
    nav_button( dc, &r_fwd, I_FWD, cmd_enabled( IDM_FORWARD ), hot_nav == 1 );
    nav_button( dc, &r_up, I_UP, cmd_enabled( IDM_UP ), hot_nav == 2 );

    /* address box */
    frame( dc, &r_addr, C_ADDR_LN );
    rc = r_addr; InflateRect( &rc, -1, -1 ); fill( dc, &rc, C_WHITE );
    nav_button( dc, &r_refresh, I_REFRESH, TRUE, hot_nav == 3 );
    { RECT ic = { r_addr.left + S(4), r_addr.top, r_addr.left + S(26), r_addr.bottom };
      draw_cmd_icon( dc, cur_path[0] ? I_FOLDER : I_PC, ic.left + S(3), (ic.top + ic.bottom) / 2 - S(8), S(16), TRUE ); }

    if (!editing_addr)
    {
        HGDIOBJ old = SelectObject( dc, font_ui );

        for (i = 0; i < n_crumbs; i++)
        {
            SIZE sz;
            const WCHAR *t = crumb_label( i, buf );

            GetTextExtentPoint32W( dc, t, lstrlenW( t ), &sz );
            w[i] = sz.cx + S(14) + S(14);       /* text + padding + chevron */
            total += w[i];
        }
        avail = (r_addr.right - r_addr.left) - S(26) - S(34);
        while (total > avail && first < n_crumbs - 1) total -= w[first++];

        x = r_addr.left + S(28);
        for (i = 0; i < 24; i++) SetRectEmpty( &crumbs[i].rc );
        for (i = first; i < n_crumbs; i++)
        {
            const WCHAR *t = crumb_label( i, buf );
            RECT tr;

            SetRect( &crumbs[i].rc, x, r_addr.top + 2, x + w[i], r_addr.bottom - 2 );
            if (hot_crumb == i) fill( dc, &crumbs[i].rc, C_HOVER );
            SetRect( &tr, x + S(5), r_addr.top, x + w[i] - S(14), r_addr.bottom );
            text_out( dc, t, &tr, DT_LEFT | DT_SINGLELINE | DT_VCENTER, C_TEXT, font_ui );
            { HPEN p = CreatePen( PS_SOLID, 1, C_GRAY ), o = SelectObject( dc, p );
              arrow_head( dc, x + w[i] - S(6), (r_addr.top + r_addr.bottom) / 2, 1, S(3) );
              SelectObject( dc, o ); DeleteObject( p ); }
            x += w[i];
        }
        SelectObject( dc, old );
    }

    /* search box frame */
    frame( dc, &r_searchbox, C_ADDR_LN );
    draw_cmd_icon( dc, I_SEARCH, r_searchbox.right - S(22), (r_searchbox.top + r_searchbox.bottom) / 2 - S(7), S(14), TRUE );
}

static void paint_status( HDC dc )
{
    RECT rc = r_status, t;

    fill( dc, &rc, C_WHITE );
    t = rc; t.bottom = t.top + 1;
    fill( dc, &t, C_SPLIT );
    t = rc; t.left += S(10); t.right = r_view_det.left - S(8);
    text_out( dc, status_text, &t, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS, C_GRAY, font_ui );

    if (view_mode == FMV_DETAILS) fill( dc, &r_view_det, RGB(205,232,255) );
    else if (hot_rr == 3001) fill( dc, &r_view_det, C_HOVER );
    if (view_mode == FMV_LARGE) fill( dc, &r_view_large, RGB(205,232,255) );
    else if (hot_rr == 3002) fill( dc, &r_view_large, C_HOVER );
    draw_cmd_icon( dc, I_VIEW_DET, r_view_det.left + S(4), r_view_det.top + S(4), S(14), TRUE );
    draw_cmd_icon( dc, I_VIEW_L, r_view_large.left + S(4), r_view_large.top + S(4), S(14), TRUE );
}

static void paint_main( HWND hwnd )
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint( hwnd, &ps ), mem;
    RECT cr;
    HBITMAP bmp, old;

    GetClientRect( hwnd, &cr );
    mem = CreateCompatibleDC( dc );
    bmp = CreateCompatibleBitmap( dc, cr.right, cr.bottom );
    old = SelectObject( mem, bmp );

    fill( mem, &cr, C_WHITE );
    paint_ribbon( mem );
    paint_navrow( mem );
    paint_tabbar( mem );
    if (show_nav) fill( mem, &r_split_nav, C_WHITE );
    paint_status( mem );
    BitBlt( dc, 0, 0, cr.right, cr.bottom, mem, 0, 0, SRCCOPY );

    SelectObject( mem, old );
    DeleteObject( bmp );
    DeleteDC( mem );
    EndPaint( hwnd, &ps );
}

/* ------------------------------------------------------------------ */
/* folder contents                                                      */
/* ------------------------------------------------------------------ */
static BOOL in_search_results;
static WCHAR pending_select[MAX_PATH];

static void free_items( void )
{
    if (list_wnd) SendMessageW( list_wnd, LVM_SETITEMCOUNT, 0, 0 );      /* the list must not ask for freed rows */
    free( items ); free( order );
    items = NULL; order = NULL;
    n_items = cap_items = n_order = 0;
}

static struct item *add_item( void )
{
    struct item *it;

    if (n_items == cap_items)
    {
        int cap = cap_items ? cap_items * 2 : 256;
        struct item *tmp = realloc( items, cap * sizeof(*tmp) );

        if (!tmp) return NULL;
        items = tmp; cap_items = cap;
    }
    it = &items[n_items++];
    memset( it, 0, sizeof(*it) );
    it->icon = -1;
    return it;
}

static void type_text( struct item *it )
{
    const WCHAR *ext;

    if (it->attr & FILE_ATTRIBUTE_DIRECTORY) { lstrcpyW( it->label, L"File folder" ); return; }
    ext = PathFindExtensionW( it->name );
    if (!lstrcmpiW( ext, L".lnk" )) lstrcpyW( it->label, L"Shortcut" );
    else if (ext[0] && lstrlenW( ext ) < 12)
    {
        WCHAR e[16];
        lstrcpyW( e, ext + 1 );
        CharUpperW( e );
        wsprintfW( it->label, L"%s File", e );
    }
    else lstrcpyW( it->label, L"File" );
}

static void load_drives( void )
{
    DWORD mask = GetLogicalDrives();
    UINT old_mode = SetErrorMode( SEM_FAILCRITICALERRORS );
    int i;
    static const struct { int csidl; const WCHAR *name; } pcf[] = {
        { CSIDL_DESKTOPDIRECTORY, L"Desktop" }, { CSIDL_PERSONAL, L"Documents" }, { -1, L"Downloads" },
        { CSIDL_MYMUSIC, L"Music" }, { CSIDL_MYPICTURES, L"Pictures" }, { CSIDL_MYVIDEO, L"Videos" } };

    /* Windows 10 "This PC": the six user folders first, then the drives */
    for (i = 0; i < (int)ARRAY_SIZE(pcf); i++)
    {
        WCHAR fp[MAX_PATH];
        struct item *fi;

        fp[0] = 0;
        if (pcf[i].csidl < 0)
        {
            if (SUCCEEDED( SHGetFolderPathW( NULL, CSIDL_PERSONAL, NULL, 0, fp ) ) && fp[0]) { PathRemoveFileSpecW( fp ); PathAppendW( fp, L"Downloads" ); }
        }
        else SHGetFolderPathW( NULL, pcf[i].csidl, NULL, 0, fp );
        if (!fp[0] || GetFileAttributesW( fp ) == INVALID_FILE_ATTRIBUTES) continue;
        if (!(fi = add_item())) break;
        fi->is_drive = TRUE;
        fi->size = 1;                       /* marks a user folder (not a drive) */
        fi->attr = FILE_ATTRIBUTE_DIRECTORY;
        lstrcpyW( fi->name, fp );
        lstrcpyW( fi->label, pcf[i].name );
        fi->icon = fa_icons ? fa_special_folder_icon( pcf[i].name ) : -1;
    }
    for (i = 0; i < 26; i++)
    {
        WCHAR root[4] = { 'A' + i, ':', '\\', 0 }, vol[64];
        UINT type;
        struct item *it;
        ULARGE_INTEGER avail, total, freeb;

        if (!(mask & (1u << i))) continue;
        if (!(it = add_item())) break;
        type = GetDriveTypeW( root );
        it->is_drive = TRUE;
        it->attr = FILE_ATTRIBUTE_DIRECTORY;
        lstrcpyW( it->name, root );
        vol[0] = 0;
        GetVolumeInformationW( root, vol, ARRAY_SIZE(vol), NULL, NULL, NULL, NULL, 0 );
        if (!vol[0])
            lstrcpyW( vol, type == DRIVE_CDROM ? L"CD Drive" : type == DRIVE_REMOTE ? L"Network Drive" :
                      type == DRIVE_REMOVABLE ? L"Removable Disk" : L"Local Disk" );
        wsprintfW( it->label, L"%s (%c:)", vol, 'A' + i );
        if (GetDiskFreeSpaceExW( root, &avail, &total, &freeb ))
        {
            it->total = total.QuadPart;
            it->free_bytes = freeb.QuadPart;
        }
    }
    SetErrorMode( old_mode );
}

static BOOL name_matches( const WCHAR *name )
{
    return !filter_text[0] || StrStrIW( name, filter_text ) != NULL;
}

static void load_folder( const WCHAR *dir )
{
    WCHAR pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    path_join( pat, dir, L"*" );
    h = FindFirstFileExW( pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 2 /* FIND_FIRST_EX_LARGE_FETCH */ );
    if (h == INVALID_HANDLE_VALUE) h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE) return;
    if (fa_view_ext[0] && !lstrcmpiW( dir, fa_view_dir ))
    {   /* the first two entries of a backup view: create a new backup, and the history */
        const WCHAR *const nm[2] = { lstrcmpW( fa_view_ext, L".wr" ) ? L"+  New backup" : L"+  New rule", L"History" };
        int k;

        for (k = 0; k < 2; k++)
        {
            struct item *vi = add_item();

            if (!vi) break;
            lstrcpynW( vi->name, nm[k], MAX_PATH );
            vi->attr = FILE_ATTRIBUTE_NORMAL;
        }
    }
    do
    {
        struct item *it;

        if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
        if (fa_view_ext[0] && !lstrcmpiW( dir, fa_view_dir ) &&
            ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || lstrcmpiW( PathFindExtensionW( fd.cFileName ), fa_view_ext ))) continue;
        if (!show_hidden && (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
        if (!(it = add_item())) break;
        lstrcpynW( it->name, fd.cFileName, MAX_PATH );
        it->attr = fd.dwFileAttributes;
        it->size = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        it->mtime = fd.ftLastWriteTime;
        it->ctime = fd.ftCreationTime;
        type_text( it );
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
}

/* recursive search (Enter in the search box): results carry their path relative to the folder */
static int search_budget;

static void search_tree( const WCHAR *base, const WCHAR *rel, int depth )
{
    WCHAR dir[MAX_PATH], pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (depth > 8 || search_budget <= 0 || (depth > 0 && !search_sub)) return;
    if (rel[0]) path_join( dir, base, rel ); else lstrcpyW( dir, base );
    path_join( pat, dir, L"*" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        WCHAR sub[MAX_PATH];
        struct item *it;

        if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
        if (!show_hidden && (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
        if (rel[0]) path_join( sub, rel, fd.cFileName ); else lstrcpynW( sub, fd.cFileName, MAX_PATH );
        if ((!filter_text[0] || StrStrIW( fd.cFileName, filter_text )) &&
            (!search_ext[0] || (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !lstrcmpiW( PathFindExtensionW( fd.cFileName ), search_ext ))))
        {
            if (!(it = add_item())) break;
            lstrcpynW( it->name, sub, MAX_PATH );
            it->attr = fd.dwFileAttributes;
            it->size = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            it->mtime = fd.ftLastWriteTime;
            it->ctime = fd.ftCreationTime;
            type_text( it );
            if (--search_budget <= 0) break;
        }
        if (search_sub && (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            search_tree( base, sub, depth + 1 );
    } while (search_budget > 0 && FindNextFileW( h, &fd ));
    FindClose( h );
}

/* 0 = "+ New backup / + New rule", 1 = History (always first in the FileAngel lists), 2 = anything else */
static int fa_head_rank( const struct item *it )
{
    if (!fa_view_ext[0] || lstrcmpiW( cur_path, fa_view_dir )) return 2;
    if (!lstrcmpW( it->name, L"+  New backup" ) || !lstrcmpW( it->name, L"+  New rule" )) return 0;
    if (!lstrcmpW( it->name, L"History" )) return 1;
    return 2;
}

static int compare_items( const void *pa, const void *pb )
{
    const struct item *a = &items[*(const int *)pa], *b = &items[*(const int *)pb];
    int r = 0, ra = fa_head_rank( a ), rb = fa_head_rank( b );

    if (ra != rb) return ra - rb;
    if (a->is_drive && b->is_drive && (a->size == 1) != (b->size == 1)) return b->size == 1 ? 1 : -1;
    if (a->is_drive && b->is_drive && a->size == 1) return (int)(a - b);

    if (!a->is_drive && ((a->attr ^ b->attr) & FILE_ATTRIBUTE_DIRECTORY))
        return (a->attr & FILE_ATTRIBUTE_DIRECTORY) ? -1 : 1;
    switch (sort_col)
    {
    case SORT_DATE: r = CompareFileTime( &a->mtime, &b->mtime ); break;
    case SORT_TYPE: r = lstrcmpiW( a->label, b->label ); break;
    case SORT_SIZE: r = a->size < b->size ? -1 : (a->size > b->size ? 1 : 0); break;
    }
    if (a->is_drive) r = lstrcmpiW( a->name, b->name );
    if (!r) r = natural_cmp( a->name, b->name );
    return sort_desc ? -r : r;
}

static void set_sort_arrow( void )
{
    HWND hdr = (HWND)SendMessageW( list_wnd, LVM_GETHEADER, 0, 0 );
    int i, cnt;

    if (!hdr) return;
    cnt = (int)SendMessageW( hdr, HDM_GETITEMCOUNT, 0, 0 );
    for (i = 0; i < cnt; i++)
    {
        HDITEMW hi;
        int col = cur_path[0] || in_search_results ? i : -1;

        memset( &hi, 0, sizeof(hi) );
        hi.mask = HDI_FORMAT;
        SendMessageW( hdr, HDM_GETITEMW, i, (LPARAM)&hi );
        hi.fmt &= ~(0x0400 | 0x0200);       /* HDF_SORTUP | HDF_SORTDOWN */
        if (col >= 0 && ((col == 0 && sort_col == SORT_NAME) || (col == 1 && sort_col == SORT_DATE) ||
                         (col == 2 && sort_col == SORT_TYPE) || (col == 3 && sort_col == SORT_SIZE)))
            hi.fmt |= sort_desc ? 0x0200 : 0x0400;
        SendMessageW( hdr, HDM_SETITEMW, i, (LPARAM)&hi );
    }
}

static void rebuild_order( void )
{
    int i;

    free( order );
    order = malloc( (n_items ? n_items : 1) * sizeof(int) );
    n_order = 0;
    if (!order) return;
    for (i = 0; i < n_items; i++)
        if (in_search_results || !cur_path[0] || name_matches( items[i].name )) order[n_order++] = i;
    if (n_order > 1) qsort( order, n_order, sizeof(int), compare_items );
    SendMessageW( list_wnd, LVM_SETITEMCOUNT, n_order, 0 );
    if (SendMessageW( list_wnd, LVM_GETVIEW, 0, 0 ) != LV_VIEW_DETAILS)
    {
        /* icon / tile / small-icon views keep the old layout of an owner-data list: arrange again */
        SendMessageW( list_wnd, LVM_ARRANGE, LVA_DEFAULT, 0 );
        if (n_order) SendMessageW( list_wnd, LVM_ENSUREVISIBLE, 0, FALSE );
    }
    InvalidateRect( list_wnd, NULL, TRUE );
    UpdateWindow( list_wnd );
    set_sort_arrow();
    update_selection_info();
}

static void set_columns( void )
{
    static const WCHAR *const folder_cols[] = { L"Name", L"Date modified", L"Type", L"Size" };
    static const WCHAR *const pc_cols[] = { L"Name", L"Type", L"Total size", L"Free space" };
    static const int folder_w[] = { 280, 150, 130, 90 }, pc_w[] = { 260, 120, 110, 110 };
    const WCHAR *const *names = cur_path[0] || in_search_results ? folder_cols : pc_cols;
    const int *widths = cur_path[0] || in_search_results ? folder_w : pc_w;
    int i;

    while (SendMessageW( list_wnd, LVM_DELETECOLUMN, 0, 0 )) ;
    for (i = 0; i < 4; i++)
    {
        LVCOLUMNW col;

        memset( &col, 0, sizeof(col) );
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT | LVCF_SUBITEM;
        col.pszText = (WCHAR *)names[i];
        col.cx = S( widths[i] );
        col.iSubItem = i;
        col.fmt = i == 3 || (i >= 2 && !cur_path[0] && !in_search_results) ? LVCFMT_RIGHT : LVCFMT_LEFT;
        SendMessageW( list_wnd, LVM_INSERTCOLUMNW, i, (LPARAM)&col );
    }
    {
        static int last_pc = -1;
        int pc = !cur_path[0] && !in_search_results;

        if (pc != last_pc) { last_pc = pc; apply_view(); }
    }
}

static void apply_view( void )
{
    DWORD view = LV_VIEW_DETAILS;

    switch (view_mode)
    {
    case FMV_XLARGE: case FMV_LARGE: view = LV_VIEW_ICON; break;
    case FMV_SMALL: view = LV_VIEW_SMALLICON; break;
    case FMV_LIST: view = LV_VIEW_LIST; break;
    case FMV_TILES: view = LV_VIEW_TILE; break;
    }
    if (!cur_path[0] && !in_search_results) view = LV_VIEW_TILE;      /* This PC always looks like Windows 10 */
    SendMessageW( list_wnd, LVM_SETVIEW, view, 0 );
    if (view == LV_VIEW_TILE)
    {
        LVTILEVIEWINFO tv;

        memset( &tv, 0, sizeof(tv) );
        tv.cbSize = sizeof(tv);
        tv.dwMask = LVTVIF_FIXEDSIZE;
        tv.dwFlags = LVTVIF_FIXEDSIZE;
        tv.sizeTile.cx = !cur_path[0] && !in_search_results ? S(300) : S(250); tv.sizeTile.cy = !cur_path[0] && !in_search_results ? S(72) : S(54);
        tv.cLines = 2;
        SendMessageW( list_wnd, LVM_SETTILEVIEWINFO, 0, (LPARAM)&tv );
    }
    if (view_mode == FMV_XLARGE) SendMessageW( list_wnd, LVM_SETICONSPACING, 0, MAKELPARAM( S(120), S(120) ) );
    else if (view_mode == FMV_LARGE) SendMessageW( list_wnd, LVM_SETICONSPACING, 0, MAKELPARAM( S(92), S(84) ) );
    /* owner-data lists keep stale layout when the view type changes: re-announce every row (folders included) */
    {
        int cnt = (int)SendMessageW( list_wnd, LVM_GETITEMCOUNT, 0, 0 );

        SendMessageW( list_wnd, LVM_SETITEMCOUNT, cnt, 0 );
        if (view == LV_VIEW_ICON || view == LV_VIEW_SMALLICON || view == LV_VIEW_TILE)
            SendMessageW( list_wnd, LVM_ARRANGE, LVA_DEFAULT, 0 );
        if (cnt) SendMessageW( list_wnd, LVM_ENSUREVISIBLE, 0, FALSE );
    }
    InvalidateRect( list_wnd, NULL, TRUE );
}

static int sys_icon_index( const WCHAR *path, DWORD attr, BOOL real )
{
    SHFILEINFOW sfi;
    DWORD flags = SHGFI_SYSICONINDEX | SHGFI_SMALLICON;

    memset( &sfi, 0, sizeof(sfi) );
    if (!real) flags |= SHGFI_USEFILEATTRIBUTES;
    if (!SHGetFileInfoW( path, attr, &sfi, sizeof(sfi), flags )) return 0;
    return sfi.iIcon;
}


/* ------------------------------------------------------------------ */
/* FileAngel-style icons (drawn with GDI, anti-aliased by 4x down-sampling) */
/* ------------------------------------------------------------------ */
enum { FAI_COMPUTER, FAI_GAMES, FAI_RECYCLE, FAI_QUICK, FAI_RECENT, FAI_FAV, FAI_PC, FAI_WINLATOR, FAI_RULES,
       FAI_FOLDER, FAI_FILE, FAI_IMAGE, FAI_AUDIO, FAI_VIDEO, FAI_ARCHIVE, FAI_TEXT, FAI_CODE, FAI_EXEC,
       FAI_DRIVE, FAI_USB, FAI_DISC, FAI_NETDRV, FAI_F_DESK, FAI_F_DOCS, FAI_F_DOWN, FAI_F_MUSIC, FAI_F_PICS, FAI_F_VIDEO,
       FAI_NEW_GAME, FAI_NEW_WLB, FAI_NEW_RULE, FAI_HIST_GAME, FAI_HIST_WLB, FAI_HIST_RULE, FAI_COUNT };

static void fa_poly( HDC dc, int c, const int *xy, int n )
{
    POINT pt[16];
    int i;

    for (i = 0; i < n && i < 16; i++) { pt[i].x = xy[2 * i] * c / 32; pt[i].y = xy[2 * i + 1] * c / 32; }
    Polygon( dc, pt, n );
}

static HICON fa_make_icon( int kind, int s )
{
    int c = s * 4, x, y, i;
    BITMAPINFO bi;
    DWORD *big = NULL, *out = NULL;
    HDC dc;
    HBITMAP b1, b2, old, mask;
    HBRUSH hb = NULL, nb;
    HPEN hp = NULL, np;
    ICONINFO ii;
    HICON ic = NULL;
    RECT all = { 0, 0, c, c };
    static const int area_base[3] = { FAI_GAMES, FAI_WINLATOR, FAI_RULES };

#define U(v) ((v) * c / 32)
#define COL(f, l, pw) do { nb = CreateSolidBrush( f ); np = CreatePen( PS_SOLID, (pw) * c / 32 + 1, l ); SelectObject( dc, nb ); SelectObject( dc, np ); \
                           if (hb) DeleteObject( hb ); if (hp) DeleteObject( hp ); hb = nb; hp = np; } while (0)
#define RECTU(a, b, cc, d) Rectangle( dc, U(a), U(b), U(cc), U(d) )

    memset( &bi, 0, sizeof(bi) );
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    bi.bmiHeader.biWidth = c; bi.bmiHeader.biHeight = -c;
    dc = CreateCompatibleDC( NULL );
    b1 = CreateDIBSection( dc, &bi, DIB_RGB_COLORS, (void **)&big, NULL, 0 );
    bi.bmiHeader.biWidth = s; bi.bmiHeader.biHeight = -s;
    b2 = CreateDIBSection( dc, &bi, DIB_RGB_COLORS, (void **)&out, NULL, 0 );
    if (!b1 || !b2 || !big || !out) goto fail;
    old = SelectObject( dc, b1 );
    { HBRUSH kb = CreateSolidBrush( RGB(255, 0, 255) ); FillRect( dc, &all, kb ); DeleteObject( kb ); }

    switch (kind >= FAI_NEW_GAME ? area_base[(kind - FAI_NEW_GAME) % 3] : kind)
    {
    case FAI_DRIVE: case FAI_USB: case FAI_DISC: case FAI_NETDRV:
        if (kind == FAI_DISC)
        {
            COL( RGB(200, 210, 225), RGB(110, 120, 140), 1 ); Ellipse( dc, U(3), U(3), U(29), U(29) );
            COL( RGB(245, 248, 252), RGB(110, 120, 140), 1 ); Ellipse( dc, U(12), U(12), U(20), U(20) );
        }
        else if (kind == FAI_USB)
        {
            COL( RGB(70, 80, 100), RGB(40, 48, 65), 1 ); RoundRect( dc, U(9), U(8), U(23), U(29), U(3), U(3) );
            COL( RGB(200, 205, 215), RGB(110, 115, 125), 1 ); RECTU( 12, 2, 20, 9 );
            COL( RGB(60, 190, 110), RGB(60, 190, 110), 0 ); RECTU( 12, 14, 20, 17 );
        }
        else
        {
            COL( RGB(180, 188, 200), RGB(90, 98, 115), 1 ); RoundRect( dc, U(2), U(9), U(30), U(24), U(4), U(4) );
            COL( RGB(120, 128, 142), RGB(120, 128, 142), 0 ); RECTU( 4, 20, 28, 22 );
            COL( kind == FAI_NETDRV ? RGB(60, 140, 235) : RGB(70, 200, 110), RGB(40, 60, 40), 0 ); Ellipse( dc, U(23), U(14), U(27), U(18) );
            if (kind == FAI_NETDRV) { COL( RGB(60, 140, 235), RGB(60, 140, 235), 1 ); RECTU( 14, 24, 18, 29 ); RECTU( 8, 28, 24, 30 ); }
        }
        break;
    case FAI_F_DESK: case FAI_F_DOCS: case FAI_F_DOWN: case FAI_F_MUSIC: case FAI_F_PICS: case FAI_F_VIDEO:
    {
        COLORREF sym = kind == FAI_F_DESK ? RGB(60, 130, 220) : kind == FAI_F_DOCS ? RGB(255, 255, 255) : kind == FAI_F_DOWN ? RGB(40, 150, 80) :
                       kind == FAI_F_MUSIC ? RGB(215, 80, 60) : kind == FAI_F_PICS ? RGB(60, 170, 90) : RGB(150, 90, 200);

        COL( RGB(224, 160, 40), RGB(190, 125, 20), 1 ); RECTU( 2, 6, 14, 12 );
        COL( RGB(255, 205, 80), RGB(205, 145, 30), 1 ); RECTU( 2, 10, 30, 28 );
        COL( sym, sym, 0 );
        if (kind == FAI_F_DESK) { RECTU( 8, 14, 24, 23 ); }
        else if (kind == FAI_F_DOCS) { RECTU( 11, 13, 21, 25 ); COL( RGB(150, 155, 165), RGB(150, 155, 165), 0 ); RECTU( 13, 16, 19, 17 ); RECTU( 13, 20, 19, 21 ); }
        else if (kind == FAI_F_DOWN) { static const int p[] = { 16,26, 9,18, 14,18, 14,13, 18,13, 18,18, 23,18 }; fa_poly( dc, c, p, 7 ); }
        else if (kind == FAI_F_MUSIC) { RECTU( 17, 13, 19, 23 ); Ellipse( dc, U(11), U(20), U(18), U(26) ); RECTU( 19, 13, 24, 16 ); }
        else if (kind == FAI_F_PICS) { static const int p[] = { 8,24, 14,15, 18,21, 21,17, 25,24 }; fa_poly( dc, c, p, 5 ); }
        else { static const int p[] = { 12,14, 22,19, 12,24 }; fa_poly( dc, c, p, 3 ); }
        break;
    }
    case FAI_FOLDER:
        COL( RGB(224, 160, 40), RGB(190, 125, 20), 1 ); RECTU( 2, 6, 14, 12 );
        COL( RGB(255, 205, 80), RGB(205, 145, 30), 1 ); RECTU( 2, 10, 30, 28 );
        COL( RGB(255, 228, 140), RGB(255, 228, 140), 1 ); RECTU( 4, 12, 28, 14 );
        break;
    case FAI_COMPUTER:
        COL( RGB(40, 110, 200), RGB(25, 60, 120), 1 ); RECTU( 2, 4, 30, 22 );
        COL( RGB(150, 205, 250), RGB(25, 60, 120), 1 ); RECTU( 5, 7, 27, 19 );
        COL( RGB(150, 150, 160), RGB(90, 90, 100), 1 ); RECTU( 13, 22, 19, 26 ); RECTU( 8, 26, 24, 29 );
        break;
    case FAI_PC:
        COL( RGB(70, 85, 115), RGB(35, 45, 70), 1 ); RECTU( 6, 5, 26, 21 );
        COL( RGB(140, 200, 245), RGB(35, 45, 70), 1 ); RECTU( 8, 7, 24, 19 );
        COL( RGB(170, 175, 185), RGB(90, 95, 105), 1 ); { static const int p[] = { 2,23, 30,23, 26,28, 6,28 }; fa_poly( dc, c, p, 4 ); }
        break;
    case FAI_GAMES:
        COL( RGB(115, 80, 205), RGB(70, 45, 135), 1 ); RoundRect( dc, U(2), U(9), U(30), U(26), U(12), U(12) );
        COL( RGB(255, 255, 255), RGB(255, 255, 255), 0 ); RECTU( 7, 16, 15, 18 ); RECTU( 10, 13, 12, 21 );
        COL( RGB(255, 215, 60), RGB(255, 215, 60), 0 ); Ellipse( dc, U(19), U(13), U(24), U(18) );
        COL( RGB(255, 95, 95), RGB(255, 95, 95), 0 ); Ellipse( dc, U(23), U(17), U(28), U(22) );
        break;
    case FAI_RECYCLE:
        COL( RGB(110, 120, 135), RGB(70, 80, 95), 1 ); RECTU( 5, 6, 27, 9 ); RECTU( 12, 3, 20, 6 );
        COL( RGB(135, 185, 215), RGB(70, 110, 140), 1 ); { static const int p[] = { 7,10, 25,10, 23,29, 9,29 }; fa_poly( dc, c, p, 4 ); }
        COL( RGB(235, 245, 255), RGB(235, 245, 255), 1 ); RECTU( 12, 13, 13, 26 ); RECTU( 16, 13, 17, 26 ); RECTU( 20, 13, 21, 26 );
        break;
    case FAI_QUICK:
        COL( RGB(255, 200, 40), RGB(215, 140, 10), 1 );
        { static const int p[] = { 16,3, 20,12, 30,12, 22,19, 25,29, 16,24, 8,29, 10,19, 2,12, 12,12 }; fa_poly( dc, c, p, 10 ); }
        break;
    case FAI_RECENT:
        COL( RGB(255, 255, 255), RGB(40, 110, 200), 3 ); Ellipse( dc, U(3), U(3), U(29), U(29) );
        COL( RGB(40, 110, 200), RGB(40, 110, 200), 2 ); MoveToEx( dc, U(16), U(16), NULL ); LineTo( dc, U(16), U(8) ); MoveToEx( dc, U(16), U(16), NULL ); LineTo( dc, U(22), U(19) );
        break;
    case FAI_FAV:
        COL( RGB(225, 60, 75), RGB(225, 60, 75), 1 ); Ellipse( dc, U(3), U(5), U(17), U(19) ); Ellipse( dc, U(15), U(5), U(29), U(19) );
        { static const int p[] = { 4,14, 28,14, 16,29 }; fa_poly( dc, c, p, 3 ); }
        break;
    case FAI_WINLATOR:
        COL( RGB(120, 225, 215), RGB(30, 110, 110), 1 ); { static const int p[] = { 16,3, 28,9, 16,15, 4,9 }; fa_poly( dc, c, p, 4 ); }
        COL( RGB(40, 170, 165), RGB(30, 110, 110), 1 ); { static const int p[] = { 4,9, 16,15, 16,29, 4,23 }; fa_poly( dc, c, p, 4 ); }
        COL( RGB(20, 120, 125), RGB(30, 110, 110), 1 ); { static const int p[] = { 28,9, 16,15, 16,29, 28,23 }; fa_poly( dc, c, p, 4 ); }
        break;
    case FAI_RULES:
        COL( RGB(255, 255, 255), RGB(110, 115, 125), 1 ); RECTU( 5, 3, 27, 29 );
        COL( RGB(60, 175, 95), RGB(60, 175, 95), 0 ); RECTU( 8, 7, 12, 11 ); RECTU( 8, 14, 12, 18 ); RECTU( 8, 21, 12, 25 );
        COL( RGB(150, 155, 165), RGB(150, 155, 165), 0 ); RECTU( 14, 8, 24, 10 ); RECTU( 14, 15, 24, 17 ); RECTU( 14, 22, 24, 24 );
        break;
    default:                                    /* the file kinds: a page with a coloured band */
    {
        static const int pg[] = { 7,2, 20,2, 26,8, 26,30, 7,30 }, fold[] = { 20,2, 20,8, 26,8 };
        COLORREF band = RGB(160, 165, 175);

        switch (kind)
        {
        case FAI_IMAGE: band = RGB(60, 170, 90); break;
        case FAI_AUDIO: band = RGB(150, 90, 200); break;
        case FAI_VIDEO: band = RGB(215, 70, 70); break;
        case FAI_ARCHIVE: band = RGB(235, 150, 40); break;
        case FAI_TEXT: band = RGB(90, 125, 175); break;
        case FAI_CODE: band = RGB(30, 150, 160); break;
        case FAI_EXEC: band = RGB(50, 90, 205); break;
        }
        COL( RGB(255, 255, 255), RGB(120, 125, 135), 1 ); fa_poly( dc, c, pg, 5 );
        COL( RGB(215, 220, 228), RGB(120, 125, 135), 1 ); fa_poly( dc, c, fold, 3 );
        COL( band, band, 0 ); RECTU( 10, 17, 23, 26 );
        if (kind == FAI_FILE) { COL( RGB(255,255,255), RGB(255,255,255), 0 ); RECTU( 10, 17, 23, 26 ); COL( band, band, 0 ); RECTU( 10, 13, 23, 15 ); RECTU( 10, 18, 23, 20 ); RECTU( 10, 23, 18, 25 ); }
        else { COL( RGB(255, 255, 255), RGB(255, 255, 255), 0 ); RECTU( 13, 20, 20, 23 ); }
        break;
    }
    }
    if (kind >= FAI_NEW_GAME)                   /* "+" (new) or a clock (history) badge in the corner */
    {
        COL( RGB(255, 255, 255), RGB(90, 95, 105), 1 ); Ellipse( dc, U(15), U(15), U(31), U(31) );
        if (kind < FAI_HIST_GAME) { COL( RGB(40, 170, 80), RGB(40, 170, 80), 2 ); RECTU( 22, 18, 24, 28 ); RECTU( 18, 22, 28, 24 ); }
        else { COL( RGB(40, 110, 200), RGB(40, 110, 200), 2 ); MoveToEx( dc, U(23), U(23), NULL ); LineTo( dc, U(23), U(18) ); MoveToEx( dc, U(23), U(23), NULL ); LineTo( dc, U(27), U(25) ); }
    }
    SelectObject( dc, GetStockObject( NULL_BRUSH ) ); SelectObject( dc, GetStockObject( NULL_PEN ) );
    if (hb) DeleteObject( hb );
    if (hp) DeleteObject( hp );
    GdiFlush();
    for (y = 0; y < s; y++)
        for (x = 0; x < s; x++)
        {
            int cnt = 0, r = 0, g = 0, b = 0, xx, yy;

            for (yy = 0; yy < 4; yy++)
                for (xx = 0; xx < 4; xx++)
                {
                    DWORD p = big[(y * 4 + yy) * c + x * 4 + xx] & 0xffffff;

                    if (p == 0xff00ff) continue;
                    cnt++; r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255;
                }
            if (!cnt) { out[y * s + x] = 0; continue; }
            out[y * s + x] = ((DWORD)(cnt * 255 / 16) << 24) | ((DWORD)(r / 16) << 16) | ((DWORD)(g / 16) << 8) | (DWORD)(b / 16);
        }
    SelectObject( dc, old );
    mask = CreateBitmap( s, s, 1, 1, NULL );
    ii.fIcon = TRUE; ii.xHotspot = ii.yHotspot = 0; ii.hbmMask = mask; ii.hbmColor = b2;
    ic = CreateIconIndirect( &ii );
    DeleteObject( mask );
    i = 0; (void)i;
fail:
    if (b1) DeleteObject( b1 );
    if (b2) DeleteObject( b2 );
    DeleteDC( dc );
#undef U
#undef COL
#undef RECTU
    return ic;
}

/* index of a drawn icon in the (shared) small and large image lists; -1 when unavailable */
static int fa_icon_idx( int kind )
{
    static int cache[FAI_COUNT];
    static BOOL have[FAI_COUNT];
    int w = 16, h = 16, w2 = 32, h2 = 32;
    HICON a, b;

    if (kind < 0 || kind >= FAI_COUNT || !img_small) return -1;
    if (have[kind]) return cache[kind];
    have[kind] = TRUE; cache[kind] = -1;
    ImageList_GetIconSize( img_small, &w, &h );
    if (img_large && img_large != img_small) ImageList_GetIconSize( img_large, &w2, &h2 );
    a = fa_make_icon( kind, w );
    if (!a) return -1;
    if (img_large && img_large != img_small)
    {
        int ns = ImageList_GetImageCount( img_small ), nl = ImageList_GetImageCount( img_large );

        b = fa_make_icon( kind, w2 );
        while (ns < nl) { ImageList_AddIcon( img_small, a ); ns++; }          /* keep both lists in step */
        while (nl < ns && b) { ImageList_AddIcon( img_large, b ); nl++; }
        cache[kind] = ImageList_AddIcon( img_small, a );
        if (b) { ImageList_AddIcon( img_large, b ); DestroyIcon( b ); }
    }
    else cache[kind] = ImageList_AddIcon( img_small, a );
    DestroyIcon( a );
    return cache[kind];
}

/* programs (.exe, .msi): their own icon, added once to both image lists */
static int own_icon_index( const WCHAR *path )
{
    static struct { WCHAR *path; int idx; } tab[512];
    UINT slot = ui_hash_name( path ) % 512, tries;
    int w = 16, h = 16, w2 = 32, h2 = 32, idx = -1;
    HICON a, b;

    if (!img_small) return -1;
    for (tries = 0; tries < 512; tries++, slot = (slot + 1) % 512)
    {
        if (!tab[slot].path) break;
        if (!lstrcmpiW( tab[slot].path, path )) return tab[slot].idx;
    }
    if (tries == 512) return -1;
    ImageList_GetIconSize( img_small, &w, &h );
    if (img_large && img_large != img_small) ImageList_GetIconSize( img_large, &w2, &h2 );
    a = file_icon_real( path, FALSE );
    if (a)
    {
        if (img_large && img_large != img_small)
        {
            int ns = ImageList_GetImageCount( img_small ), nl = ImageList_GetImageCount( img_large );

            b = file_icon_real( path, TRUE );
            while (ns < nl) { ImageList_AddIcon( img_small, a ); ns++; }
            while (nl < ns && b) { ImageList_AddIcon( img_large, b ); nl++; }
            idx = ImageList_AddIcon( img_small, a );
            if (b) { ImageList_AddIcon( img_large, b ); DestroyIcon( b ); }
        }
        else idx = ImageList_AddIcon( img_small, a );
        DestroyIcon( a );
    }
    tab[slot].path = _wcsdup( path );
    tab[slot].idx = idx;
    return idx;
}

static BOOL fa_ext_in( const WCHAR *ext, const WCHAR *list )
{
    WCHAR key[24], e[20];

    if (!ext || !ext[0] || lstrlenW( ext ) > 12) return FALSE;
    lstrcpyW( e, ext ); CharLowerW( e );
    wsprintfW( key, L" %s ", e );
    return wcsstr( list, key ) != NULL;
}

static int fa_special_folder_icon( const WCHAR *name )
{
    static const struct { const WCHAR *n; int k; } t[] = { { L"Desktop", FAI_F_DESK }, { L"Documents", FAI_F_DOCS }, { L"Downloads", FAI_F_DOWN },
        { L"Music", FAI_F_MUSIC }, { L"Pictures", FAI_F_PICS }, { L"Videos", FAI_F_VIDEO } };
    int i;

    for (i = 0; i < (int)ARRAY_SIZE(t); i++) if (!lstrcmpiW( name, t[i].n )) return fa_icon_idx( t[i].k );
    return -1;
}

static int fa_drive_icon( const WCHAR *root )
{
    UINT t = GetDriveTypeW( root );

    return fa_icon_idx( t == DRIVE_CDROM ? FAI_DISC : t == DRIVE_REMOVABLE ? FAI_USB : t == DRIVE_REMOTE ? FAI_NETDRV : FAI_DRIVE );
}

static int fa_item_icon( const struct item *it )
{
    const WCHAR *ext;
    int k;

    if (!fa_icons) return -1;
    if (it->attr & FILE_ATTRIBUTE_DIRECTORY) { int sp = fa_special_folder_icon( it->name ); return sp >= 0 ? sp : fa_icon_idx( FAI_FOLDER ); }
    ext = PathFindExtensionW( it->name );
    if (!lstrcmpiW( ext, L".gs" )) return fa_icon_idx( FAI_GAMES );
    if (!lstrcmpiW( ext, L".wcb" )) return fa_icon_idx( FAI_WINLATOR );
    if (!lstrcmpiW( ext, L".wr" )) return fa_icon_idx( FAI_RULES );
    if (fa_ext_in( ext, L" .png .jpg .jpeg .gif .bmp .webp .tga .tif .tiff .svg " )) k = FAI_IMAGE;
    else if (fa_ext_in( ext, L" .mp3 .wav .flac .ogg .m4a .aac .wma .mid " )) k = FAI_AUDIO;
    else if (fa_ext_in( ext, L" .mp4 .mkv .avi .mov .wmv .webm .flv .mpg .mpeg " )) k = FAI_VIDEO;
    else if (fa_ext_in( ext, L" .zip .7z .rar .tar .gz .bz2 .xz .wel .fmb .cab " )) k = FAI_ARCHIVE;
    else if (fa_ext_in( ext, L" .txt .log .md .rtf .doc .docx .pdf .csv .ini .cfg " )) k = FAI_TEXT;
    else if (fa_ext_in( ext, L" .c .h .cpp .py .js .json .xml .html .htm .css .lua .sh .bat .cmd .reg .yml .yaml " )) k = FAI_CODE;
    else if (fa_ext_in( ext, L" .msi .com .jar .apk " )) k = FAI_EXEC;
    else k = FAI_FILE;
    return fa_icon_idx( k );
}

static int item_icon( int idx )
{
    struct item *it = &items[idx];

    if (it->icon < 0)
    {
        WCHAR full[MAX_PATH];
        const WCHAR *ext = PathFindExtensionW( it->name );
        BOOL real = it->is_drive || (!(it->attr & FILE_ATTRIBUTE_DIRECTORY) &&
                    (!lstrcmpiW( ext, L".exe" ) || !lstrcmpiW( ext, L".lnk" ) || !lstrcmpiW( ext, L".ico" ) ||
                     !lstrcmpiW( ext, L".dll" ) || !lstrcmpiW( ext, L".scr" ) || !lstrcmpiW( ext, L".cur" )));

        /* the system icon list is slow on Wine: folders and ordinary files get the icon of their kind once */
        static struct { WCHAR ext[16]; int icon; } kind_cache[160];
        static int n_kind, dir_kind = -1;
        int k;

        if (it->is_drive) lstrcpyW( full, it->name ); else path_join( full, cur_path, it->name );
        if (!it->is_drive && !(it->attr & FILE_ATTRIBUTE_DIRECTORY) && (!lstrcmpiW( ext, L".exe" ) || !lstrcmpiW( ext, L".msi" )))
        {
            int oi = own_icon_index( full );

            if (oi >= 0) { it->icon = oi; return oi; }
        }
        if (it->is_drive && it->size != 1 && fa_icons)
        {
            int di = fa_drive_icon( it->name );

            if (di >= 0) { it->icon = di; return di; }
        }
        if (fa_icons && fa_view_ext[0] && !it->is_drive && !lstrcmpiW( cur_path, fa_view_dir ) &&
            (!lstrcmpW( it->name, L"+  New backup" ) || !lstrcmpW( it->name, L"+  New rule" ) || !lstrcmpW( it->name, L"History" )))
        {
            int area = !lstrcmpW( fa_view_ext, L".gs" ) ? 0 : !lstrcmpW( fa_view_ext, L".wcb" ) ? 1 : 2;
            int vi = fa_icon_idx( (it->name[0] == 'H' ? FAI_HIST_GAME : FAI_NEW_GAME) + area );

            if (vi >= 0) { it->icon = vi; return vi; }
        }
        if (!it->is_drive)       /* icon chosen by the user for this file type / all folders */
        {
            WCHAR ck[40];
            int ci;

            kind_icon_key( it->name, (it->attr & FILE_ATTRIBUTE_DIRECTORY) != 0, ck, ARRAY_SIZE(ck) );
            ci = custom_kind_icon( ck );
            if (ci >= 0) { it->icon = ci; return it->icon; }
            if (!real)
            {
                ci = fa_item_icon( it );
                if (ci >= 0) { it->icon = ci; return it->icon; }
            }
        }
        if (!real && (it->attr & FILE_ATTRIBUTE_DIRECTORY) && dir_kind >= 0) it->icon = dir_kind;
        else if (!real && !(it->attr & FILE_ATTRIBUTE_DIRECTORY) && lstrlenW( ext ) < 16)
        {
            for (k = 0; k < n_kind; k++) if (!lstrcmpiW( kind_cache[k].ext, ext )) break;
            if (k < n_kind) it->icon = kind_cache[k].icon;
            else
            {
                it->icon = sys_icon_index( full, it->attr, FALSE );
                if (n_kind < (int)ARRAY_SIZE(kind_cache)) { lstrcpyW( kind_cache[n_kind].ext, ext ); kind_cache[n_kind++].icon = it->icon; }
            }
        }
        else
        {
            it->icon = sys_icon_index( full, it->attr, real );
            if (!real && (it->attr & FILE_ATTRIBUTE_DIRECTORY)) dir_kind = it->icon;
        }
    }
    return it->icon;
}

/* name shown in the list: the extension is removed when "File name extensions" is off */
static void display_name( const struct item *it, WCHAR *out, int len )
{
    if (it->is_drive) { lstrcpynW( out, it->label, len ); return; }
    lstrcpynW( out, it->name, len );
    if (!show_ext && !(it->attr & FILE_ATTRIBUTE_DIRECTORY))
    {
        WCHAR *e = PathFindExtensionW( out );
        if (e && *e && e != out) *e = 0;
    }
}

static BOOL selected_path( int i, WCHAR *out )
{
    int idx;

    if (i < 0 || i >= n_order) return FALSE;
    idx = order[i];
    if (items[idx].is_drive) lstrcpyW( out, items[idx].name );
    else path_join( out, cur_path, items[idx].name );
    return TRUE;
}

static int next_selected( int from )
{
    return (int)SendMessageW( list_wnd, LVM_GETNEXTITEM, from, LVNI_SELECTED );
}

static void update_selection_info( void )
{
    int i = -1;
    int total_sel = (int)SendMessageW( list_wnd, LVM_GETSELECTEDCOUNT, 0, 0 );

    sel_count = total_sel;
    sel_bytes = 0;
    if (total_sel > 0 && total_sel < 20000)
        while ((i = next_selected( i )) >= 0)
            if (i < n_order && !(items[order[i]].attr & FILE_ATTRIBUTE_DIRECTORY)) sel_bytes += items[order[i]].size;

    if (sel_count > 0)
    {
        WCHAR sz[40];

        if (sel_bytes) { fmt_size_nice( sel_bytes, sz ); wsprintfW( status_text, L"%d item%s selected    %s", sel_count, sel_count == 1 ? L"" : L"s", sz ); }
        else wsprintfW( status_text, L"%d item%s selected", sel_count, sel_count == 1 ? L"" : L"s" );
    }
    else
        wsprintfW( status_text, L"%d item%s%s", n_order, n_order == 1 ? L"" : L"s", in_search_results ? L" found" : L"" );

    if (main_wnd) { InvalidateRect( main_wnd, &r_status, FALSE ); InvalidateRect( main_wnd, &r_ribbon, FALSE ); }
    if (details_wnd) InvalidateRect( details_wnd, NULL, FALSE );
}

static void select_by_name( const WCHAR *name )
{
    int i;

    for (i = 0; i < n_order; i++)
        if (!lstrcmpiW( items[order[i]].name, name ))
        {
            LVITEMW li;

            memset( &li, 0, sizeof(li) );
            li.stateMask = LVIS_SELECTED | LVIS_FOCUSED;
            li.state = LVIS_SELECTED | LVIS_FOCUSED;
            SendMessageW( list_wnd, LVM_SETITEMSTATE, -1, (LPARAM)&(LVITEMW){ .stateMask = LVIS_SELECTED } );
            SendMessageW( list_wnd, LVM_SETITEMSTATE, i, (LPARAM)&li );
            SendMessageW( list_wnd, LVM_ENSUREVISIBLE, i, FALSE );
            return;
        }
}

static void reload_folder( BOOL keep_filter )
{
    WCHAR keep[MAX_PATH];
    int sel = next_selected( -1 );

    keep[0] = 0;
    if (sel >= 0 && sel < n_order) lstrcpyW( keep, items[order[sel]].name );
    free_items();
    in_search_results = FALSE;
    if (!keep_filter) filter_text[0] = 0;
    if (cur_path[0]) load_folder( cur_path ); else load_drives();
    rebuild_order();
    if (keep[0]) select_by_name( keep );
}

static void do_search( void )
{
    if (!cur_path[0] || (!filter_text[0] && !search_ext[0])) return;
    if (filter_text[0]) fm_mru_add( L"Search", filter_text, 15 );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    free_items();
    in_search_results = TRUE;
    search_budget = 4000;
    search_tree( cur_path, L"", 0 );
    set_columns();
    rebuild_order();
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
}

/* ------------------------------------------------------------------ */
/* navigation pane (tree)                                               */
/* ------------------------------------------------------------------ */
struct tnode { WCHAR path[MAX_PATH]; int kind; int sect; };      /* 0 quick access, 1 This PC, 2 folder, 3 pinned folder */

static HTREEITEM tn_quick, tn_pc, tn_recent, tn_fav, tn_comp;
static BOOL tree_syncing;
#define MAX_PINS 16

static struct tnode *new_tnode( const WCHAR *path, int kind )
{
    struct tnode *n = calloc( 1, sizeof(*n) );

    if (n) { lstrcpynW( n->path, path, MAX_PATH ); n->kind = kind; }
    return n;
}

static HTREEITEM tree_add( HTREEITEM parent, const WCHAR *text, const WCHAR *path, int kind, int image, BOOL children )
{
    TVINSERTSTRUCTW is;
    struct tnode *n = new_tnode( path, kind );

    memset( &is, 0, sizeof(is) );
    is.hParent = parent;
    is.hInsertAfter = TVI_LAST;
    is.item.mask = TVIF_TEXT | TVIF_IMAGE | TVIF_SELECTEDIMAGE | TVIF_PARAM | TVIF_CHILDREN;
    is.item.pszText = (WCHAR *)text;
    is.item.iImage = is.item.iSelectedImage = image;
    is.item.lParam = (LPARAM)n;
    is.item.cChildren = children ? 1 : 0;
    return (HTREEITEM)SendMessageW( tree_wnd, TVM_INSERTITEMW, 0, (LPARAM)&is );
}

static struct tnode *tree_node( HTREEITEM h )
{
    TVITEMW ti;

    memset( &ti, 0, sizeof(ti) );
    ti.mask = TVIF_PARAM;
    ti.hItem = h;
    if (!SendMessageW( tree_wnd, TVM_GETITEMW, 0, (LPARAM)&ti )) return NULL;
    return (struct tnode *)ti.lParam;
}

static BOOL pin_get( int i, WCHAR *out )
{
    WCHAR name[16];
    HKEY k;
    DWORD type, size = MAX_PATH * sizeof(WCHAR);
    BOOL ok = FALSE;

    wsprintfW( name, L"Pin%d", i );
    if (RegOpenKeyExW( HKEY_CURRENT_USER, FM_KEY, 0, KEY_READ, &k )) return FALSE;
    if (!RegQueryValueExW( k, name, NULL, &type, (BYTE *)out, &size ) && type == REG_SZ && out[0]) ok = TRUE;
    RegCloseKey( k );
    return ok;
}

static void pin_set( int i, const WCHAR *path )
{
    WCHAR name[16];
    HKEY k;

    wsprintfW( name, L"Pin%d", i );
    if (RegCreateKeyExW( HKEY_CURRENT_USER, FM_KEY, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL )) return;
    if (path && path[0]) RegSetValueExW( k, name, 0, REG_SZ, (const BYTE *)path, (lstrlenW( path ) + 1) * sizeof(WCHAR) );
    else RegDeleteValueW( k, name );
    RegCloseKey( k );
}

static BOOL pin_add_path( const WCHAR *path )
{
    WCHAR tmp[MAX_PATH];
    int i, free_slot = -1;

    for (i = 0; i < MAX_PINS; i++)
    {
        if (pin_get( i, tmp )) { if (!lstrcmpiW( tmp, path )) return TRUE; }
        else if (free_slot < 0) free_slot = i;
    }
    if (free_slot < 0) return FALSE;
    pin_set( free_slot, path );
    return TRUE;
}

static void pin_remove_path( const WCHAR *path )
{
    WCHAR tmp[MAX_PATH];
    int i;

    for (i = 0; i < MAX_PINS; i++)
        if (pin_get( i, tmp ) && !lstrcmpiW( tmp, path )) pin_set( i, NULL );
}

static int folder_icon, pc_icon, star_icon;

static void special_folder( int csidl, WCHAR *out )
{
    out[0] = 0;
    if (FAILED( SHGetFolderPathW( NULL, csidl, NULL, 0, out ) )) out[0] = 0;
    else if (GetFileAttributesW( out ) == INVALID_FILE_ATTRIBUTES) out[0] = 0;
}

static void fill_recent( void )
{
    WCHAR (*list)[MAX_PATH] = malloc( FM_MRU_MAX * sizeof(*list) );
    HTREEITEM child;
    UINT i, n, shown = 0;

    if (!list || !tn_recent) { free( list ); return; }
    while ((child = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)tn_recent )))
    {
        free( tree_node( child ) );
        SendMessageW( tree_wnd, TVM_DELETEITEM, 0, (LPARAM)child );
    }
    n = fm_mru_load( L"Visit", list, 10 );
    for (i = 0; i < n && shown < 8; i++)
    {
        const WCHAR *nm;

        if (GetFileAttributesW( list[i] ) == INVALID_FILE_ATTRIBUTES) continue;
        nm = PathFindFileNameW( list[i] );
        tree_add( tn_recent, nm && nm[0] ? nm : list[i], list[i], 4, sys_icon_index( list[i], FILE_ATTRIBUTE_DIRECTORY, FALSE ), TRUE );
        shown++;
    }
    free( list );
}

static void fill_quick_access( void )
{
    WCHAR p[MAX_PATH];
    int i;
    HTREEITEM child;

    while ((child = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)tn_quick )))
    {
        free( tree_node( child ) );
        SendMessageW( tree_wnd, TVM_DELETEITEM, 0, (LPARAM)child );
    }
    while (tn_fav && (child = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)tn_fav )))
    {
        free( tree_node( child ) );
        SendMessageW( tree_wnd, TVM_DELETEITEM, 0, (LPARAM)child );
    }
    for (i = 0; i < MAX_PINS; i++)
        if (pin_get( i, p ) && GetFileAttributesW( p ) != INVALID_FILE_ATTRIBUTES)
        {
            const WCHAR *nm = PathFindFileNameW( p );
            tree_add( tn_fav ? tn_fav : tn_quick, nm && nm[0] ? nm : p, p, 3, fa_icons && folder_icon >= 0 ? folder_icon : sys_icon_index( p, FILE_ATTRIBUTE_DIRECTORY, FALSE ), TRUE );
        }
    {   /* a section without children has no [+] */
        HTREEITEM roots[2] = { tn_quick, tn_fav };
        int r;

        for (r = 0; r < 2; r++)
        {
            TVITEMW ti;

            if (!roots[r]) continue;
            memset( &ti, 0, sizeof(ti) );
            ti.mask = TVIF_CHILDREN; ti.hItem = roots[r];
            ti.cChildren = SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)roots[r] ) ? 1 : 0;
            SendMessageW( tree_wnd, TVM_SETITEMW, 0, (LPARAM)&ti );
        }
    }
}

/* This PC like Windows 10: the user folders first, with icons that fit their names */
static void fill_pc_folders( void )
{
    static const struct { int csidl; const WCHAR *name; } defs[] = {
        { CSIDL_DESKTOPDIRECTORY, L"Desktop" }, { CSIDL_PERSONAL, L"Documents" }, { -1, L"Downloads" },
        { CSIDL_MYMUSIC, L"Music" }, { CSIDL_MYPICTURES, L"Pictures" }, { CSIDL_MYVIDEO, L"Videos" } };
    int i;

    for (i = 0; i < (int)ARRAY_SIZE(defs); i++)
    {
        WCHAR p[MAX_PATH];
        int ic;

        if (defs[i].csidl < 0)
        {
            WCHAR docs[MAX_PATH];

            special_folder( CSIDL_PERSONAL, docs );
            if (!docs[0]) continue;
            {
                WCHAR up[MAX_PATH];

                lstrcpyW( up, docs );
                PathRemoveFileSpecW( up );
                path_join( p, up, L"Downloads" );
            }
        }
        else special_folder( defs[i].csidl, p );
        if (!p[0] || GetFileAttributesW( p ) == INVALID_FILE_ATTRIBUTES) continue;
        ic = fa_icons ? fa_special_folder_icon( defs[i].name ) : -1;
        tree_add( tn_pc, defs[i].name, p, 2, ic >= 0 ? ic : folder_icon, TRUE );
    }
}

/* "Computer": the installed programs (folders of the program directories) and the Wine programs
 * of the Start menu. The program directories can be changed (right-click Computer). */
static void comp_dirs( WCHAR *out, int len )
{
    if (!fa_reg_gets( NULL, L"ComputerDirs", out, len ) || !out[0]) lstrcpynW( out, L"C:\\Program Files;C:\\Program Files (x86)", len );
}

static void comp_scan_lnk( HTREEITEM parent, const WCHAR *dir, int depth, int *count )
{
    WCHAR pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (depth > 2 || *count > 400) return;
    path_join( pat, dir, L"*" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        WCHAR full[MAX_PATH];

        if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
        path_join( full, dir, fd.cFileName );
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) comp_scan_lnk( parent, full, depth + 1, count );
        else if (!lstrcmpiW( PathFindExtensionW( fd.cFileName ), L".lnk" ))
        {
            WCHAR nm[MAX_PATH];
            int ic = fa_icons ? fa_icon_idx( FAI_EXEC ) : -1;

            lstrcpynW( nm, fd.cFileName, MAX_PATH );
            PathRemoveExtensionW( nm );
            tree_add( parent, nm, full, 6, ic >= 0 ? ic : folder_icon, FALSE );
            (*count)++;
        }
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
}

static void fill_computer( void )
{
    WCHAR dirs[600], *p, *e, prog[MAX_PATH];
    HTREEITEM child, wine;
    int cnt = 0, ic;

    if (!tn_comp) return;
    while ((child = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)tn_comp )))
        SendMessageW( tree_wnd, TVM_DELETEITEM, 0, (LPARAM)child );
    comp_dirs( dirs, ARRAY_SIZE(dirs) );
    for (p = dirs; *p; p = e ? e + 1 : p + lstrlenW( p ))
    {
        WCHAR base[MAX_PATH], pat[MAX_PATH];
        WIN32_FIND_DATAW fd;
        HANDLE h;

        e = wcschr( p, ';' );
        if (e) *e = 0;
        lstrcpynW( base, p, MAX_PATH );
        if (base[0])
        {
            path_join( pat, base, L"*" );
            h = FindFirstFileW( pat, &fd );
            if (h != INVALID_HANDLE_VALUE)
            {
                do
                {
                    WCHAR full[MAX_PATH];

                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." ) || cnt > 300) continue;
                    path_join( full, base, fd.cFileName );
                    ic = fa_icons ? fa_icon_idx( FAI_EXEC ) : -1;
                    tree_add( tn_comp, fd.cFileName, full, 2, ic >= 0 ? ic : folder_icon, TRUE );
                    cnt++;
                } while (FindNextFileW( h, &fd ));
                FindClose( h );
            }
        }
        if (!e) break;
    }
    ic = fa_icons ? fa_icon_idx( FAI_GAMES ) : -1;
    wine = tree_add( tn_comp, L"Wine programs", L"", 0, ic >= 0 ? ic : folder_icon, TRUE );
    cnt = 0;
    if (wine)
    {
        special_folder( CSIDL_COMMON_PROGRAMS, prog );
        if (prog[0]) comp_scan_lnk( wine, prog, 0, &cnt );
        special_folder( CSIDL_PROGRAMS, prog );
        if (prog[0]) comp_scan_lnk( wine, prog, 0, &cnt );
    }
    {
        TVITEMW ti;

        memset( &ti, 0, sizeof(ti) );
        ti.mask = TVIF_CHILDREN; ti.hItem = tn_comp;
        ti.cChildren = SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)tn_comp ) ? 1 : 0;
        SendMessageW( tree_wnd, TVM_SETITEMW, 0, (LPARAM)&ti );
    }
}

static void fill_pc_drives( void )
{
    DWORD mask = GetLogicalDrives();
    int i;
    UINT old_mode = SetErrorMode( SEM_FAILCRITICALERRORS );

    for (i = 0; i < 26; i++)
    {
        WCHAR root[4] = { 'A' + i, ':', '\\', 0 }, label[80], vol[64];

        if (!(mask & (1u << i))) continue;
        vol[0] = 0;
        GetVolumeInformationW( root, vol, ARRAY_SIZE(vol), NULL, NULL, NULL, NULL, 0 );
        if (!vol[0]) lstrcpyW( vol, L"Local Disk" );
        wsprintfW( label, L"%s (%c:)", vol, 'A' + i );
        { int di = fa_icons ? fa_drive_icon( root ) : -1; tree_add( tn_pc, label, root, 2, di >= 0 ? di : sys_icon_index( root, 0, TRUE ), TRUE ); }
    }
    SetErrorMode( old_mode );
}

static void fill_subfolders( HTREEITEM parent )
{
    struct tnode *n = tree_node( parent );
    WCHAR pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int count = 0;
    TVITEMW ti;

    if (!n) return;
    path_join( pat, n->path, L"*" );
    h = FindFirstFileW( pat, &fd );
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            WCHAR full[MAX_PATH];

            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
            if (!show_hidden && (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
            path_join( full, n->path, fd.cFileName );
            tree_add( parent, fd.cFileName, full, 2, folder_icon, TRUE );
            count++;
        } while (FindNextFileW( h, &fd ) && count < 5000);
        FindClose( h );
    }
    memset( &ti, 0, sizeof(ti) );
    ti.mask = TVIF_CHILDREN;
    ti.hItem = parent;
    ti.cChildren = count ? 1 : 0;
    SendMessageW( tree_wnd, TVM_SETITEMW, 0, (LPARAM)&ti );
    SendMessageW( tree_wnd, TVM_SORTCHILDREN, 0, (LPARAM)parent );
}

static BOOL tree_populated( HTREEITEM h )
{
    TVITEMW ti;

    memset( &ti, 0, sizeof(ti) );
    ti.mask = TVIF_STATE;
    ti.hItem = h;
    ti.stateMask = TVIS_EXPANDEDONCE;
    SendMessageW( tree_wnd, TVM_GETITEMW, 0, (LPARAM)&ti );
    return (ti.state & TVIS_EXPANDEDONCE) != 0;
}

static HTREEITEM tree_find_child( HTREEITEM parent, const WCHAR *path )
{
    HTREEITEM c = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)parent );

    while (c)
    {
        struct tnode *n = tree_node( c );
        if (n && !lstrcmpiW( n->path, path )) return c;
        c = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_NEXT, (LPARAM)c );
    }
    return NULL;
}

/* selects (and unfolds the way to) the current folder in the tree */
static void tree_sync( void )
{
    HTREEITEM h;
    WCHAR acc[MAX_PATH];
    const WCHAR *p = cur_path;

    if (!tree_wnd || !show_nav) return;
    tree_syncing = TRUE;
    if (!cur_path[0]) { SendMessageW( tree_wnd, TVM_SELECTITEM, TVGN_CARET, (LPARAM)tn_pc ); goto done; }

    h = tn_pc;
    acc[0] = 0;
    while (*p && h)
    {
        const WCHAR *e = p;
        WCHAR comp[MAX_PATH], want[MAX_PATH];
        int len;

        while (*e && *e != '\\') e++;
        len = (int)(e - p);
        if (len)
        {
            lstrcpynW( comp, p, min( len + 1, MAX_PATH ) );
            if (acc[0]) { lstrcatW( acc, L"\\" ); lstrcatW( acc, comp ); } else lstrcpyW( acc, comp );
            lstrcpyW( want, acc );
            if (is_root_path( want )) lstrcatW( want, L"\\" );
            h = tree_find_child( h, want );
        }
        p = *e ? e + 1 : e;
    }
    if (h) SendMessageW( tree_wnd, TVM_SELECTITEM, TVGN_CARET, (LPARAM)h );
done:
    tree_syncing = FALSE;
}

#define NAV_DEFAULT L"745681293"   /* FileAngel order: Computer, Games, Winlator, Rules, Recycle Bin, Quick access, Recent, Favorites, This PC */
static WCHAR nav_order[16] = NAV_DEFAULT;               /* 1 Quick access, 2 Recent, 3 This PC, 4 Games, 5 Winlator, 6 Rules, 7 Computer, 8 Recycle Bin, 9 Favorites */

static int CALLBACK nav_cmp( LPARAM a, LPARAM b, LPARAM unused )
{
    struct tnode *x = (struct tnode *)a, *y = (struct tnode *)b;
    const WCHAR *px = wcschr( nav_order, (WCHAR)('0' + (x ? x->sect : 0)) ), *py = wcschr( nav_order, (WCHAR)('0' + (y ? y->sect : 0)) );

    (void)unused;
    return (int)((px ? px - nav_order : 99) - (py ? py - nav_order : 99));
}

static void nav_sort( void )
{
    TVSORTCB sc;

    sc.hParent = TVI_ROOT;
    sc.lpfnCompare = nav_cmp;
    sc.lParam = 0;
    SendMessageW( tree_wnd, TVM_SORTCHILDRENCB, 0, (LPARAM)&sc );
}

static void nav_move( int sect, int dir )
{
    WCHAR *p = wcschr( nav_order, (WCHAR)('0' + sect) ), t;
    int len = lstrlenW( nav_order ), pos;

    if (!p) return;
    pos = (int)(p - nav_order);
    if (pos + dir < 0 || pos + dir >= len) return;
    t = nav_order[pos]; nav_order[pos] = nav_order[pos + dir]; nav_order[pos + dir] = t;
    fa_reg_sets( NULL, L"NavOrder", nav_order );
    nav_sort();
}

static void nav_icons_walk( HTREEITEM h )
{
    while (h)
    {
        struct tnode *n = tree_node( h );
        TVITEMW ti;

        if (n && (n->kind == 2 || n->kind == 3) && folder_icon >= 0)
        {
            int ic = folder_icon;

            if (is_root_path( n->path )) ic = fa_icons ? fa_drive_icon( n->path ) : sys_icon_index( n->path, 0, TRUE );
            else if (fa_icons) { int sp = fa_special_folder_icon( PathFindFileNameW( n->path ) ); if (sp >= 0) ic = sp; }
            if (ic < 0) ic = folder_icon;
            memset( &ti, 0, sizeof(ti) );
            ti.mask = TVIF_IMAGE | TVIF_SELECTEDIMAGE; ti.hItem = h; ti.iImage = ti.iSelectedImage = ic;
            SendMessageW( tree_wnd, TVM_SETITEMW, 0, (LPARAM)&ti );
        }
        nav_icons_walk( (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)h ) );
        h = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_NEXT, (LPARAM)h );
    }
}

/* FileAngel icons on / off: sections and folders of the navigation pane change at once */
static void nav_icons_apply( void )
{
    static const int sect_icon[10] = { 0, FAI_QUICK, FAI_RECENT, FAI_PC, FAI_GAMES, FAI_WINLATOR, FAI_RULES, FAI_COMPUTER, FAI_RECYCLE, FAI_FAV };
    HTREEITEM h = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_ROOT, 0 );
    int f = fa_icons ? fa_icon_idx( FAI_FOLDER ) : -1;

    folder_icon = f >= 0 ? f : sys_icon_index( L"C:\\x", FILE_ATTRIBUTE_DIRECTORY, FALSE );
    for (; h; h = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_NEXT, (LPARAM)h ))
    {
        struct tnode *n = tree_node( h );
        TVITEMW ti;
        int ic = -1;

        if (n && n->sect >= 1 && n->sect <= 9 && fa_icons) ic = fa_icon_idx( sect_icon[n->sect] );
        if (ic < 0) ic = n && n->kind == 1 ? pc_icon : star_icon;
        memset( &ti, 0, sizeof(ti) );
        ti.mask = TVIF_IMAGE | TVIF_SELECTEDIMAGE; ti.hItem = h; ti.iImage = ti.iSelectedImage = ic;
        SendMessageW( tree_wnd, TVM_SETITEMW, 0, (LPARAM)&ti );
    }
    nav_icons_walk( (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_ROOT, 0 ) );
    InvalidateRect( tree_wnd, NULL, TRUE );
}

static void init_tree( void )
{
    { WCHAR o[16]; if (fa_reg_gets( NULL, L"NavOrder", o, 16 ) && lstrlenW( o ) == 9) lstrcpyW( nav_order, o ); }
    { WCHAR o[8]; if (fa_reg_gets( NULL, L"FaIcons", o, 8 )) fa_icons = o[0] != '0'; }
    { WCHAR o[8]; if (fa_reg_gets( NULL, L"SearchSub", o, 8 )) search_sub = o[0] != '0'; }
    SHFILEINFOW sfi;
    LPITEMIDLIST pidl;

    folder_icon = sys_icon_index( L"C:\\x", FILE_ATTRIBUTE_DIRECTORY, FALSE );
    pc_icon = folder_icon;
    star_icon = folder_icon;
    if (SUCCEEDED( SHGetSpecialFolderLocation( NULL, CSIDL_DRIVES, &pidl ) ))
    {
        memset( &sfi, 0, sizeof(sfi) );
        if (SHGetFileInfoW( (LPCWSTR)pidl, 0, &sfi, sizeof(sfi), SHGFI_PIDL | SHGFI_SYSICONINDEX | SHGFI_SMALLICON )) pc_icon = sfi.iIcon;
        CoTaskMemFree( pidl );
    }
    if (fa_icons) { int f = fa_icon_idx( FAI_FOLDER ); if (f >= 0) folder_icon = f; }
    {   /* FileAngel's navigation-pane sections, each with its own icon and name */
        static const struct { const WCHAR *text; int id; int icon; int sect; } fa_nav[] = {
            { L"Games", IDM_GAMES, FAI_GAMES, 4 },
            { L"Winlator Backup", IDM_WLB_WIN, FAI_WINLATOR, 5 }, { L"File rules", IDM_RULES, FAI_RULES, 6 },
            { L"Recycle Bin", IDM_NAV_RECYCLE, FAI_RECYCLE, 8 } };
        int k;

        for (k = 0; k < (int)ARRAY_SIZE(fa_nav); k++)
        {
            WCHAR idtxt[16];
            HTREEITEM hi;
            int ic = fa_icons ? fa_icon_idx( fa_nav[k].icon ) : -1;

            wsprintfW( idtxt, L"%d", fa_nav[k].id );
            hi = tree_add( NULL, fa_nav[k].text, idtxt, 5, ic >= 0 ? ic : star_icon, FALSE );
            if (hi && tree_node( hi )) tree_node( hi )->sect = fa_nav[k].sect;
        }
    }
    {
        int ic;

        ic = fa_icons ? fa_icon_idx( FAI_COMPUTER ) : -1;
        tn_comp = tree_add( NULL, L"Computer", L"", 0, ic >= 0 ? ic : pc_icon, TRUE );
        if (tn_comp && tree_node( tn_comp )) tree_node( tn_comp )->sect = 7;
        ic = fa_icons ? fa_icon_idx( FAI_QUICK ) : -1;
        tn_quick = tree_add( NULL, L"Quick access", L"", 0, ic >= 0 ? ic : star_icon, TRUE );
        ic = fa_icons ? fa_icon_idx( FAI_RECENT ) : -1;
        tn_recent = tree_add( NULL, L"Recent", L"", 0, ic >= 0 ? ic : star_icon, TRUE );
        ic = fa_icons ? fa_icon_idx( FAI_FAV ) : -1;
        tn_fav = tree_add( NULL, L"Favorites", L"", 0, ic >= 0 ? ic : star_icon, TRUE );
        ic = fa_icons ? fa_icon_idx( FAI_PC ) : -1;
        tn_pc = tree_add( NULL, L"This PC", L"", 1, ic >= 0 ? ic : pc_icon, TRUE );
        if (tn_quick && tree_node( tn_quick )) tree_node( tn_quick )->sect = 1;
        if (tn_recent && tree_node( tn_recent )) tree_node( tn_recent )->sect = 2;
        if (tn_pc && tree_node( tn_pc )) tree_node( tn_pc )->sect = 3;
        if (tn_fav && tree_node( tn_fav )) tree_node( tn_fav )->sect = 9;
    }
    fill_quick_access();
    fill_recent();
    fill_computer();
    (void)fill_pc_folders;
    fill_pc_drives();
    SendMessageW( tree_wnd, TVM_EXPAND, TVE_EXPAND, (LPARAM)tn_pc );
    nav_sort();
}

/* ------------------------------------------------------------------ */
/* details pane: big icon + properties of the selected item             */
/* ------------------------------------------------------------------ */
static HICON det_icon;
static WCHAR det_icon_key[MAX_PATH];

/* ---- preview: pictures and text (documents and video are not previewed) ---- */
static IPicture *prev_pic;
static WCHAR prev_pic_path[MAX_PATH];
static WCHAR *prev_text;
static WCHAR prev_text_path[MAX_PATH];

static BOOL ext_in( const WCHAR *path, const WCHAR *list )     /* list: " .png .jpg " */
{
    WCHAR e[20], key[24];
    const WCHAR *x = PathFindExtensionW( path );

    if (!x || !x[0] || lstrlenW( x ) > 12) return FALSE;
    lstrcpyW( e, x );
    CharLowerW( e );
    wsprintfW( key, L" %s ", e );
    return wcsstr( list, key ) != NULL;
}

static const WCHAR pic_exts[]  = L" .bmp .jpg .jpeg .gif .png .ico .wmf .emf ";
static const WCHAR text_exts[] = L" .txt .log .ini .cfg .conf .json .xml .md .c .h .cpp .py .js .bat .cmd .csv .yml .yaml .lua .sh .css .html .htm .reg .inf .properties .gs .url ";

static IPicture *preview_picture( const WCHAR *path )
{
    WIN32_FILE_ATTRIBUTE_DATA d;

    if (!lstrcmpiW( prev_pic_path, path )) return prev_pic;           /* cached (NULL when it failed) */
    if (prev_pic) { IPicture_Release( prev_pic ); prev_pic = NULL; }
    lstrcpynW( prev_pic_path, path, MAX_PATH );
    if (!ext_in( path, pic_exts )) return NULL;
    if (!GetFileAttributesExW( path, GetFileExInfoStandard, &d ) || d.nFileSizeHigh || d.nFileSizeLow > 40u * 1024 * 1024) return NULL;
    if (FAILED( OleLoadPicturePath( (LPOLESTR)path, NULL, 0, 0, &IID_IPicture, (void **)&prev_pic ) )) prev_pic = NULL;
    return prev_pic;
}

static void draw_picture( HDC dc, IPicture *pic, const RECT *box )
{
    OLE_XSIZE_HIMETRIC w = 0;
    OLE_YSIZE_HIMETRIC h = 0;
    int pw, ph, bw = box->right - box->left, bh = box->bottom - box->top, dw, dh;

    if (FAILED( IPicture_get_Width( pic, &w ) ) || FAILED( IPicture_get_Height( pic, &h ) ) || w <= 0 || h <= 0) return;
    pw = MulDiv( w, GetDeviceCaps( dc, LOGPIXELSX ), 2540 );
    ph = MulDiv( h, GetDeviceCaps( dc, LOGPIXELSY ), 2540 );
    if (pw <= 0 || ph <= 0 || bw <= 0 || bh <= 0) return;
    if ((long long)pw * bh > (long long)ph * bw) { dw = bw; dh = (int)((long long)ph * bw / pw); }
    else { dh = bh; dw = (int)((long long)pw * bh / ph); }
    if (dw <= 0 || dh <= 0) return;
    IPicture_Render( pic, dc, box->left + (bw - dw) / 2, box->top + (bh - dh) / 2, dw, dh, 0, h, w, -h, NULL );
}

static WCHAR *preview_text( const WCHAR *path )
{
    HANDLE f;
    BYTE raw[8192];
    DWORD got = 0;
    WCHAR *out;
    int n, i;

    if (!lstrcmpiW( prev_text_path, path )) return prev_text;
    free( prev_text );
    prev_text = NULL;
    lstrcpynW( prev_text_path, path, MAX_PATH );
    f = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
    if (f == INVALID_HANDLE_VALUE) return NULL;
    if (!ReadFile( f, raw, sizeof(raw), &got, NULL )) got = 0;
    CloseHandle( f );
    if (!got) return NULL;
    out = calloc( sizeof(raw) + 2, sizeof(WCHAR) );
    if (!out) return NULL;
    if (got >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) { n = (int)((got - 2) / 2); memcpy( out, raw + 2, n * sizeof(WCHAR) ); }
    else if (got >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF)
        n = MultiByteToWideChar( CP_UTF8, 0, (char *)raw + 3, got - 3, out, sizeof(raw) );
    else
    {
        n = MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, (char *)raw, got, out, sizeof(raw) );
        if (n <= 0) n = MultiByteToWideChar( CP_ACP, 0, (char *)raw, got, out, sizeof(raw) );
    }
    if (n < 0) n = 0;
    out[n] = 0;
    for (i = 0; i < n; i++) if (out[i] < 32 && out[i] != '\r' && out[i] != '\n' && out[i] != '\t') out[i] = '.';
    prev_text = out;
    return out;
}

static void details_row( HDC dc, RECT *rc, const WCHAR *label, const WCHAR *value )
{
    RECT t = *rc;
    int h;

    if (!value || !value[0]) return;
    t.bottom = t.top + S(15);
    text_out( dc, label, &t, DT_LEFT | DT_SINGLELINE, C_GRAY, font_small );
    t.top = t.bottom; t.bottom = t.top + S(60);
    { RECT m = t; HGDIOBJ o = SelectObject( dc, font_ui );
      DrawTextW( dc, value, -1, &m, DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX | DT_EDITCONTROL );
      h = min( m.bottom - m.top, S(60) ); SelectObject( dc, o ); }
    t.bottom = t.top + h;
    text_out( dc, value, &t, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS | DT_EDITCONTROL, C_TEXT, font_ui );
    rc->top = t.bottom + S(9);
}

static void paint_details( HWND hwnd )
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint( hwnd, &ps );
    RECT cr, rc, t;
    WCHAR path[MAX_PATH], tmp[160], tmp2[80];
    const struct item *it = NULL;
    int sel = sel_count == 1 ? next_selected( -1 ) : -1;
    BOOL multi = sel_count > 1;

    GetClientRect( hwnd, &cr );
    fill( dc, &cr, C_WHITE );
    { RECT l = cr; l.right = 1; fill( dc, &l, C_SPLIT ); }

    path[0] = 0;
    if (sel >= 0 && sel < n_order) { it = &items[order[sel]]; selected_path( sel, path ); }
    else if (!multi) lstrcpyW( path, cur_path );

    rc = cr; InflateRect( &rc, -S(14), -S(14) );

    if (multi)
    {
        t = rc; t.bottom = t.top + S(60);
        draw_cmd_icon( dc, I_FOLDER, (cr.right - S(48)) / 2, rc.top, S(48), TRUE );
        rc.top += S(66);
        wsprintfW( tmp, L"%d items selected", sel_count );
        t = rc; t.bottom = t.top + S(24);
        text_out( dc, tmp, &t, DT_CENTER | DT_SINGLELINE, C_TEXT, font_bold );
        rc.top = t.bottom + S(12);
        if (sel_bytes) { fmt_size_nice( sel_bytes, tmp2 ); details_row( dc, &rc, L"Total size", tmp2 ); }
        details_row( dc, &rc, L"Location", cur_path[0] ? cur_path : L"This PC" );
    }
    else
    {
        HICON ic = NULL;

        if (path[0])
        {
            if (lstrcmpiW( det_icon_key, path ) || !det_icon)
            {
                if (det_icon) DestroyIcon( det_icon );
                det_icon = ui_file_icon( path, TRUE );
                lstrcpyW( det_icon_key, path );
            }
            ic = det_icon;
        }
        {
            IPicture *pic = (show_preview && it && !it->is_drive && !(it->attr & FILE_ATTRIBUTE_DIRECTORY)) ? preview_picture( path ) : NULL;

            if (pic)
            {
                RECT box = { rc.left, rc.top, rc.right, rc.top + S(170) };

                draw_picture( dc, pic, &box );
                rc.top += S(178);
            }
            else
            {
                if (ic) DrawIconEx( dc, (cr.right - S(64)) / 2, rc.top, ic, S(64), S(64), 0, NULL, DI_NORMAL );
                else draw_cmd_icon( dc, cur_path[0] ? I_FOLDER : I_PC, (cr.right - S(48)) / 2, rc.top + S(8), S(48), TRUE );
                rc.top += S(76);
            }
        }

        if (it) display_name( it, tmp, ARRAY_SIZE(tmp) );
        else if (cur_path[0]) lstrcpynW( tmp, PathFindFileNameW( cur_path ), ARRAY_SIZE(tmp) );
        else lstrcpyW( tmp, L"This PC" );
        if (!tmp[0]) lstrcpyW( tmp, cur_path );
        t = rc; t.bottom = t.top + S(40);
        text_out( dc, tmp, &t, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX, C_TEXT, font_bold );
        rc.top = t.bottom + S(4);
        if (it) text_out( dc, it->label, &(RECT){ rc.left, rc.top, rc.right, rc.top + S(18) }, DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS, C_GRAY, font_ui );
        else text_out( dc, cur_path[0] ? L"File folder" : L"System folder", &(RECT){ rc.left, rc.top, rc.right, rc.top + S(18) }, DT_CENTER | DT_SINGLELINE, C_GRAY, font_ui );
        rc.top += S(30);

        if (it && it->is_drive)
        {
            fmt_size_nice( it->total, tmp ); details_row( dc, &rc, L"Total size", tmp );
            fmt_size_nice( it->free_bytes, tmp ); details_row( dc, &rc, L"Free space", tmp );
            if (it->total)
            {
                RECT bar = { rc.left, rc.top, rc.right, rc.top + S(10) }, used = bar;
                fill( dc, &bar, RGB(230,230,230) );
                used.right = bar.left + (int)((bar.right - bar.left) * (double)(it->total - it->free_bytes) / (double)it->total);
                fill( dc, &used, C_ACCENT );
            }
        }
        else if (it)
        {
            if (!(it->attr & FILE_ATTRIBUTE_DIRECTORY)) { fmt_size_nice( it->size, tmp ); details_row( dc, &rc, L"Size", tmp ); }
            fmt_time( &it->mtime, tmp, ARRAY_SIZE(tmp) ); details_row( dc, &rc, L"Date modified", tmp );
            fmt_time( &it->ctime, tmp, ARRAY_SIZE(tmp) ); details_row( dc, &rc, L"Date created", tmp );
            tmp[0] = 0;
            if (it->attr & FILE_ATTRIBUTE_READONLY) lstrcatW( tmp, L"Read-only  " );
            if (it->attr & FILE_ATTRIBUTE_HIDDEN) lstrcatW( tmp, L"Hidden  " );
            if (it->attr & FILE_ATTRIBUTE_SYSTEM) lstrcatW( tmp, L"System  " );
            if (it->attr & FILE_ATTRIBUTE_ARCHIVE) lstrcatW( tmp, L"Archive" );
            details_row( dc, &rc, L"Attributes", tmp );
            details_row( dc, &rc, L"Location", cur_path );
            if (show_preview && !(it->attr & FILE_ATTRIBUTE_DIRECTORY) && ext_in( path, text_exts ))
            {
                WCHAR *txt = preview_text( path );
                RECT tb = { rc.left, rc.top, rc.right, cr.bottom - S(10) };

                if (txt && tb.bottom - tb.top > S(50))
                {
                    frame( dc, &tb, C_ADDR_LN );
                    InflateRect( &tb, -S(5), -S(4) );
                    text_out( dc, txt, &tb, DT_LEFT | DT_WORDBREAK | DT_EDITCONTROL, C_TEXT, font_small );
                }
            }
        }
        else if (cur_path[0])
        {
            wsprintfW( tmp, L"%d item%s", n_order, n_order == 1 ? L"" : L"s" );
            details_row( dc, &rc, L"Items", tmp );
            details_row( dc, &rc, L"Location", cur_path );
        }
        else
        {
            wsprintfW( tmp, L"%d drive%s", n_order, n_order == 1 ? L"" : L"s" );
            details_row( dc, &rc, L"Contains", tmp );
        }
    }
    EndPaint( hwnd, &ps );
}

static LRESULT CALLBACK details_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_PAINT: paint_details( hwnd ); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_DESTROY: if (det_icon) { DestroyIcon( det_icon ); det_icon = NULL; } break;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

/* ------------------------------------------------------------------ */
/* file operations                                                      */
/* ------------------------------------------------------------------ */
static WCHAR *selected_list( int *count )          /* double-NUL list of full paths */
{
    int i = -1, n = 0, total = 2;
    WCHAR *buf, *p;
    WCHAR path[MAX_PATH];

    while ((i = next_selected( i )) >= 0)
        if (selected_path( i, path )) { total += lstrlenW( path ) + 1; n++; }
    if (count) *count = n;
    if (!n || !(buf = malloc( total * sizeof(WCHAR) ))) return NULL;
    p = buf;
    i = -1;
    while ((i = next_selected( i )) >= 0)
        if (selected_path( i, path )) { lstrcpyW( p, path ); p += lstrlenW( path ) + 1; }
    *p = 0;
    return buf;
}

static void set_clipboard_files( BOOL cut )
{
    int n = 0, len = 0;
    WCHAR *list = selected_list( &n ), *p;
    HGLOBAL g, ge;
    DROPFILES *df;
    DWORD *eff;

    if (!list) return;
    for (p = list; *p; p += lstrlenW( p ) + 1) len += lstrlenW( p ) + 1;
    g = GlobalAlloc( GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + (len + 1) * sizeof(WCHAR) );
    ge = GlobalAlloc( GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD) );
    if (g && ge && OpenClipboard( main_wnd ))
    {
        df = GlobalLock( g );
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        memcpy( (BYTE *)df + sizeof(DROPFILES), list, (len + 1) * sizeof(WCHAR) );
        GlobalUnlock( g );
        eff = GlobalLock( ge );
        *eff = cut ? 2 : 1;                         /* DROPEFFECT_MOVE / DROPEFFECT_COPY */
        GlobalUnlock( ge );
        EmptyClipboard();
        SetClipboardData( CF_HDROP, g );
        if (cf_dropeffect) SetClipboardData( cf_dropeffect, ge ); else GlobalFree( ge );
        CloseClipboard();
        clip_cut_active = cut;
    }
    else { if (g) GlobalFree( g ); if (ge) GlobalFree( ge ); }
    free( list );
    InvalidateRect( main_wnd, &r_ribbon, FALSE );
}

static void report_failure( const WCHAR *what, int code )
{
    WCHAR msg[200];

    wsprintfW( msg, L"%s did not finish (error 0x%X).", what, code );
    MessageBoxW( main_wnd, msg, L"File Explorer", MB_OK | MB_ICONWARNING );
}

static void unique_name( const WCHAR *dir, const WCHAR *base, const WCHAR *ext, WCHAR *out );

/* ------------------------------------------------------------------ */
/* own copy / move engine: progress panel with Cancel, and the         */
/* same-name conflict window (Replace / Keep both / Skip, apply to all)*/
/* ------------------------------------------------------------------ */

struct xfer
{
    BOOL move, cancel;
    int policy, errs, done_items;
    ULONGLONG total, done;
    HWND wnd, bar_cancel;
    ULONGLONG last_chunk;
    WCHAR title[24], item[MAX_PATH];
    DWORD last_paint;
    struct fmjob *job;
    BOOL self_err;
};

static void xf_pump( void )
{
    MSG msg;
    while (PeekMessageW( &msg, NULL, 0, 0, PM_REMOVE ))
    {
        if (msg.message == WM_QUIT) { PostQuitMessage( (int)msg.wParam ); break; }
        TranslateMessage( &msg );
        DispatchMessageW( &msg );
    }
}

/* ---- background jobs: every copy / move / compress / extract / backup / restore runs in its own thread;
 *      a notification panel (bottom right) shows each job with its percentage and a cancel button ---- */
#define WM_FM_JOBDONE (WM_APP + 71)
#define WM_FM_JOBASK  (WM_APP + 72)
#define MAX_JOBS 12

struct fmjob
{
    volatile BOOL used, finished, cancel;
    WCHAR title[64], item[MAX_PATH];
    volatile ULONGLONG total, done;
    DWORD end_tick;
};
static struct fmjob fm_jobs[MAX_JOBS];
static HWND jobs_wnd;
static DWORD ui_tid;

static struct fmjob *job_new( const WCHAR *title )
{
    int i;

    if (!ui_tid) ui_tid = GetCurrentThreadId();
    for (i = 0; i < MAX_JOBS; i++)
        if (!fm_jobs[i].used)
        {
            memset( &fm_jobs[i], 0, sizeof(fm_jobs[i]) );
            lstrcpynW( fm_jobs[i].title, title, ARRAY_SIZE(fm_jobs[i].title) );
            fm_jobs[i].used = TRUE;
            return &fm_jobs[i];
        }
    return NULL;
}

static void job_end( struct fmjob *j )
{
    if (!j) return;
    j->done = j->total;
    j->end_tick = GetTickCount();
    j->finished = TRUE;
}

static void job_panel_layout( void )
{
    RECT mr, wa;
    int i, n = 0, w = S( 360 ), rh = S( 78 ), h;

    if (!jobs_wnd) return;
    for (i = 0; i < MAX_JOBS; i++) if (fm_jobs[i].used) n++;
    if (!n) { ShowWindow( jobs_wnd, SW_HIDE ); return; }
    h = n * rh + S( 8 );
    GetWindowRect( main_wnd, &mr );
    SystemParametersInfoW( SPI_GETWORKAREA, 0, &wa, 0 );
    if (mr.right > wa.right) mr.right = wa.right;
    if (mr.bottom > wa.bottom) mr.bottom = wa.bottom;
    SetWindowPos( jobs_wnd, HWND_TOPMOST, mr.right - w - S( 16 ), mr.bottom - h - S( 40 ), w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW );
    InvalidateRect( jobs_wnd, NULL, FALSE );
}

static void job_round( HDC dc, RECT *r, COLORREF fill, int rad )
{
    HBRUSH b = CreateSolidBrush( fill );
    HPEN p = CreatePen( PS_SOLID, 1, fill );
    HGDIOBJ ob = SelectObject( dc, b ), op = SelectObject( dc, p );

    RoundRect( dc, r->left, r->top, r->right, r->bottom, rad, rad );
    SelectObject( dc, ob ); SelectObject( dc, op );
    DeleteObject( b ); DeleteObject( p );
}

static LRESULT CALLBACK jobs_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint( hwnd, &ps );
        RECT rc, card, bar, fill, tx;
        int i, row = 0, rh = S( 78 );
        BOOL dark = (GetRValue( thm.bg ) + GetGValue( thm.bg ) + GetBValue( thm.bg )) < 384;
        HBRUSH bg = CreateSolidBrush( thm.bg );

        GetClientRect( hwnd, &rc );
        FillRect( dc, &rc, bg ); DeleteObject( bg );
        SetBkMode( dc, TRANSPARENT );
        for (i = 0; i < MAX_JOBS; i++)
        {
            struct fmjob *j = &fm_jobs[i];
            int pct;
            WCHAR t[24];

            if (!j->used) continue;
            pct = j->total ? (int)(j->done * 100 / j->total) : 0;
            if (pct > 100) pct = 100;
            if (j->finished) pct = 100;
            card.left = S( 6 ); card.right = rc.right - S( 6 ); card.top = S( 4 ) + row * rh; card.bottom = card.top + rh - S( 6 );
            job_round( dc, &card, dark ? RGB(48,48,48) : RGB(243,243,243), S( 8 ) );
            SelectObject( dc, font_bold );
            SetTextColor( dc, thm.text );
            SetRect( &tx, card.left + S( 12 ), card.top + S( 8 ), card.right - S( 90 ), card.top + S( 28 ) );
            DrawTextW( dc, j->title, -1, &tx, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
            wsprintfW( t, j->finished ? L"Done" : L"%d %%", pct );
            SetRect( &tx, card.right - S( 90 ), card.top + S( 8 ), card.right - S( 34 ), card.top + S( 28 ) );
            DrawTextW( dc, t, -1, &tx, DT_RIGHT | DT_SINGLELINE );
            SelectObject( dc, font_ui );
            SetTextColor( dc, dark ? RGB(180,180,180) : RGB(100,100,100) );
            SetRect( &tx, card.left + S( 12 ), card.top + S( 28 ), card.right - S( 12 ), card.top + S( 46 ) );
            DrawTextW( dc, j->item, -1, &tx, DT_LEFT | DT_SINGLELINE | DT_PATH_ELLIPSIS | DT_NOPREFIX );
            bar.left = card.left + S( 12 ); bar.right = card.right - S( 12 ); bar.top = card.bottom - S( 14 ); bar.bottom = bar.top + S( 5 );
            job_round( dc, &bar, dark ? RGB(80,80,80) : RGB(215,215,215), S( 5 ) );
            fill = bar; fill.right = bar.left + (bar.right - bar.left) * pct / 100;
            if (fill.right - fill.left > S( 4 )) job_round( dc, &fill, thm.accent, S( 5 ) );
            if (!j->finished)
            {
                SetTextColor( dc, thm.text );
                SetRect( &tx, card.right - S( 30 ), card.top + S( 6 ), card.right - S( 8 ), card.top + S( 28 ) );
                DrawTextW( dc, L"\x2715", -1, &tx, DT_CENTER | DT_SINGLELINE );
            }
            row++;
        }
        EndPaint( hwnd, &ps );
        return 0;
    }
    case WM_LBUTTONUP:
    {
        int i, row = 0, rh = S( 78 );
        POINT pt = { (short)LOWORD( lp ), (short)HIWORD( lp ) };
        RECT rc;

        GetClientRect( hwnd, &rc );
        for (i = 0; i < MAX_JOBS; i++)
        {
            if (!fm_jobs[i].used) continue;
            if (!fm_jobs[i].finished && pt.x > rc.right - S( 40 ) && pt.y >= S( 4 ) + row * rh && pt.y < S( 4 ) + row * rh + S( 32 ))
                fm_jobs[i].cancel = TRUE;
            row++;
        }
        return 0;
    }
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_TIMER:
    {
        int i;
        BOOL any = FALSE;
        DWORD now = GetTickCount();

        for (i = 0; i < MAX_JOBS; i++)
        {
            if (!fm_jobs[i].used) continue;
            if (fm_jobs[i].finished && now - fm_jobs[i].end_tick > 2500) { fm_jobs[i].used = FALSE; any = TRUE; }
        }
        if (any) job_panel_layout(); else InvalidateRect( hwnd, NULL, FALSE );
        return 0;
    }
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

static void job_panel_show( void )
{
    static BOOL reg;

    if (!reg)
    {
        WNDCLASSEXW wc;

        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc); wc.lpfnWndProc = jobs_proc; wc.hInstance = GetModuleHandleW( NULL );
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ); wc.lpszClassName = L"WineFmJobs";
        RegisterClassExW( &wc );
        reg = TRUE;
    }
    fa_ui_init();
    if (!jobs_wnd || !IsWindow( jobs_wnd ))
    {
        jobs_wnd = CreateWindowExW( WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"WineFmJobs", L"", WS_POPUP | WS_BORDER,
                                    0, 0, S( 360 ), S( 90 ), main_wnd, NULL, GetModuleHandleW( NULL ), NULL );
        if (jobs_wnd) SetTimer( jobs_wnd, 1, 150, NULL );
    }
    job_panel_layout();
}

static BOOL job_busy( void )
{
    int i;

    for (i = 0; i < MAX_JOBS; i++) if (fm_jobs[i].used && !fm_jobs[i].finished) return TRUE;
    return FALSE;
}

/* waits for a worker thread; the window keeps working meanwhile, so other jobs can be started */
static void job_wait( HANDLE th, struct fmjob *j )
{
    BOOL quit = FALSE;

    while (WaitForSingleObject( th, 0 ) == WAIT_TIMEOUT)
    {
        if (!quit)
        {
            MSG m;

            MsgWaitForMultipleObjects( 1, &th, FALSE, 40, QS_ALLINPUT );
            while (PeekMessageW( &m, NULL, 0, 0, PM_REMOVE ))
            {
                if (m.message == WM_QUIT) { PostQuitMessage( (int)m.wParam ); quit = TRUE; if (j) j->cancel = TRUE; break; }
                TranslateMessage( &m );
                DispatchMessageW( &m );
            }
        }
        else Sleep( 20 );
    }
}

static void xf_tick( struct xfer *x, const WCHAR *item )
{
    if (item) lstrcpynW( x->item, item, MAX_PATH );
    if (x->job)
    {
        if (item && item[0]) lstrcpynW( x->job->item, item, MAX_PATH );
        x->job->total = x->total;
        x->job->done = x->done;
        if (x->job->cancel) x->cancel = TRUE;
    }
}

static ULONGLONG xf_tree_size( const WCHAR *path )
{
    WIN32_FIND_DATAW fd;
    HANDLE h;
    WCHAR pat[MAX_PATH], sub[MAX_PATH];
    ULONGLONG sum = 0;
    DWORD a = GetFileAttributesW( path );

    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    if (!(a & FILE_ATTRIBUTE_DIRECTORY))
    {
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (GetFileAttributesExW( path, GetFileExInfoStandard, &d )) sum = ((ULONGLONG)d.nFileSizeHigh << 32) | d.nFileSizeLow;
        return sum ? sum : 1;
    }
    path_join( pat, path, L"*" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE) return 1;
    do
    {
        if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
        path_join( sub, path, fd.cFileName );
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        sum += xf_tree_size( sub );
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
    return sum ? sum : 1;
}

static void xf_info( const WCHAR *path, WCHAR *out )
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    FILETIME lt;
    SYSTEMTIME st;
    WCHAR sz[40];

    out[0] = 0;
    if (!GetFileAttributesExW( path, GetFileExInfoStandard, &d )) return;
    fmt_size_nice( ((ULONGLONG)d.nFileSizeHigh << 32) | d.nFileSizeLow, sz );
    FileTimeToLocalFileTime( &d.ftLastWriteTime, &lt );
    FileTimeToSystemTime( &lt, &st );
    wsprintfW( out, L"%s, modified %04d-%02d-%02d %02d:%02d", sz, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute );
}

/* ---- conflict window ---- */
struct xf_ask { const WCHAR *name, *old_info, *new_info; int result; BOOL all; BOOL done; HWND chk; };

static LRESULT CALLBACK xf_ask_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    struct xf_ask *a = (struct xf_ask *)GetWindowLongPtrW( hwnd, GWLP_USERDATA );

    switch (msg)
    {
    case WM_NCCREATE:
        SetWindowLongPtrW( hwnd, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW *)lp)->lpCreateParams );
        break;
    case WM_ERASEBKGND:
    {
        RECT rc; HBRUSH b = CreateSolidBrush( thm.bg );
        GetClientRect( hwnd, &rc ); FillRect( (HDC)wp, &rc, b ); DeleteObject( b );
        return 1;
    }
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint( hwnd, &ps );
        RECT r;
        WCHAR line[MAX_PATH + 80];

        SetBkMode( dc, TRANSPARENT );
        SelectObject( dc, font_bold );
        SetTextColor( dc, thm.accent );
        SetRect( &r, S( 16 ), S( 12 ), S( 520 ), S( 34 ));
        DrawTextW( dc, L"This location already has a file with the same name", -1, &r, DT_LEFT | DT_SINGLELINE );
        SelectObject( dc, font_ui );
        SetTextColor( dc, thm.text );
        SetRect( &r, S( 16 ), S( 42 ), S( 520 ), S( 62 ));
        DrawTextW( dc, a->name, -1, &r, DT_LEFT | DT_SINGLELINE | DT_PATH_ELLIPSIS | DT_NOPREFIX );
        wsprintfW( line, L"Existing:   %s", a->old_info );
        SetRect( &r, S( 16 ), S( 70 ), S( 520 ), S( 90 ));
        DrawTextW( dc, line, -1, &r, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX );
        wsprintfW( line, L"Incoming:  %s", a->new_info );
        SetRect( &r, S( 16 ), S( 92 ), S( 520 ), S( 112 ));
        DrawTextW( dc, line, -1, &r, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX );
        EndPaint( hwnd, &ps );
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
        SetBkColor( (HDC)wp, thm.bg );
        SetTextColor( (HDC)wp, thm.text );
        return (LRESULT)GetStockObject( NULL_BRUSH );
    case WM_COMMAND:
        if (LOWORD( wp ) >= 1 && LOWORD( wp ) <= 4)
        {
            a->result = LOWORD( wp );
            a->all = SendMessageW( a->chk, BM_GETCHECK, 0, 0 ) == BST_CHECKED;
            a->done = TRUE;
        }
        return 0;
    case WM_CLOSE:
        a->result = 4; a->done = TRUE;
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

/* 1 replace, 2 keep both, 3 skip, 4 cancel */
static int xf_ask_conflict( struct xfer *x, const WCHAR *src, const WCHAR *dst, int remaining )
{
    static BOOL reg;
    struct xf_ask a;
    WCHAR oi[100], ni[100];
    HWND w;
    RECT mr;
    int W = S( 540 ), H = S( 200 ), i;
    static const WCHAR *const names[4] = { L"Replace", L"Keep both", L"Skip", L"Cancel" };

    if (!reg)
    {
        WNDCLASSEXW wc;
        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = xf_ask_proc;
        wc.hInstance = GetModuleHandleW( NULL );
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
        wc.lpszClassName = L"WineFmConflict";
        RegisterClassExW( &wc );
        reg = TRUE;
    }
    xf_info( dst, oi ); xf_info( src, ni );
    memset( &a, 0, sizeof(a) );
    a.name = dst; a.old_info = oi; a.new_info = ni;
    GetWindowRect( main_wnd, &mr );
    w = CreateWindowExW( WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, L"WineFmConflict", L"Replace or skip files", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                         (mr.left + mr.right - W) / 2, (mr.top + mr.bottom - H) / 2, W, H, main_wnd, NULL,
                         GetModuleHandleW( NULL ), &a );
    if (!w) return 2;
    for (i = 0; i < 4; i++)
    {
        HWND b = CreateWindowExW( 0, L"BUTTON", names[i], WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                  S( 16 ) + i * S( 126 ), S( 124 ), S( 118 ), S( 30 ), w, (HMENU)(INT_PTR)(i + 1),
                                  GetModuleHandleW( NULL ), NULL );
        SendMessageW( b, WM_SETFONT, (WPARAM)font_ui, TRUE );
    }
    {
        WCHAR t[60];
        wsprintfW( t, L"Apply to all remaining conflicts (%d)", remaining );
        a.chk = CreateWindowExW( 0, L"BUTTON", t, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, S( 16 ), S( 162 ), S( 400 ), S( 22 ),
                                 w, (HMENU)10, GetModuleHandleW( NULL ), NULL );
        SendMessageW( a.chk, WM_SETFONT, (WPARAM)font_ui, TRUE );
        make_toggle( a.chk );
    }
    style_buttons( w );
    ShowWindow( w, SW_SHOW );
    EnableWindow( main_wnd, FALSE );
    if (x->wnd) EnableWindow( x->wnd, FALSE );
    while (!a.done)
    {
        MSG msg;
        if (!GetMessageW( &msg, NULL, 0, 0 )) { PostQuitMessage( (int)msg.wParam ); a.result = 4; break; }
        modal_dispatch( w, &msg );
    }
    if (x->wnd) EnableWindow( x->wnd, TRUE );
    EnableWindow( main_wnd, TRUE );
    DestroyWindow( w );
    if (a.all && a.result != 4) x->policy = a.result;
    return a.result ? a.result : 4;
}

struct xf_askcall { struct xfer *x; const WCHAR *src, *dst; int remaining, result; };
static volatile LONG xf_ask_lock;

/* the conflict window belongs to the UI thread; workers ask it and wait (one question at a time) */
static int xf_ask_marshal( struct xfer *x, const WCHAR *src, const WCHAR *dst, int remaining )
{
    struct xf_askcall c;
    int r;

    if (GetCurrentThreadId() == ui_tid) return xf_ask_conflict( x, src, dst, remaining );
    while (InterlockedCompareExchange( &xf_ask_lock, 1, 0 )) { Sleep( 40 ); if (x->cancel) return 4; }
    if (x->policy) { InterlockedExchange( &xf_ask_lock, 0 ); return x->policy; }
    c.x = x; c.src = src; c.dst = dst; c.remaining = remaining; c.result = 4;
    SendMessageW( main_wnd, WM_FM_JOBASK, 0, (LPARAM)&c );
    r = c.result;
    InterlockedExchange( &xf_ask_lock, 0 );
    return r;
}

static DWORD CALLBACK xf_copy_cb( LARGE_INTEGER total, LARGE_INTEGER xferred, LARGE_INTEGER ssize, LARGE_INTEGER sxfer,
                                  DWORD stream, DWORD reason, HANDLE src, HANDLE dst, LPVOID data )
{
    struct xfer *x = data;
    (void)total; (void)ssize; (void)sxfer; (void)stream; (void)reason; (void)src; (void)dst;
    if ((ULONGLONG)xferred.QuadPart >= x->last_chunk) x->done += xferred.QuadPart - x->last_chunk;
    x->last_chunk = xferred.QuadPart;
    xf_tick( x, NULL );
    return x->cancel ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

static void flash_when_done(void)
{
    if (GetForegroundWindow() != main_wnd) { FlashWindow( main_wnd, TRUE ); MessageBeep( MB_OK ); }
}

static BOOL xf_delete_tree( const WCHAR *path )
{
    WIN32_FIND_DATAW fd;
    HANDLE h;
    WCHAR pat[MAX_PATH], sub[MAX_PATH];
    DWORD a = GetFileAttributesW( path );

    if (a == INVALID_FILE_ATTRIBUTES) return TRUE;
    if (!(a & FILE_ATTRIBUTE_DIRECTORY))
    {
        SetFileAttributesW( path, FILE_ATTRIBUTE_NORMAL );
        return DeleteFileW( path );
    }
    path_join( pat, path, L"*" );
    h = FindFirstFileW( pat, &fd );
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
            path_join( sub, path, fd.cFileName );
            xf_delete_tree( sub );
        } while (FindNextFileW( h, &fd ));
        FindClose( h );
    }
    SetFileAttributesW( path, FILE_ATTRIBUTE_NORMAL );
    return RemoveDirectoryW( path );
}

static BOOL xf_same_volume( const WCHAR *a, const WCHAR *b )
{
    return a[1] == ':' && b[1] == ':' && towupper( a[0] ) == towupper( b[0] );
}

/* copies (or moves) one file or folder src -> dst (dst is the full target path) */
static BOOL xf_one( struct xfer *x, const WCHAR *src, const WCHAR *dst, int remaining )
{
    DWORD sa = GetFileAttributesW( src );
    WCHAR target[MAX_PATH];

    if (x->cancel || sa == INVALID_FILE_ATTRIBUTES) return FALSE;
    lstrcpynW( target, dst, MAX_PATH );
    xf_tick( x, src );

    if (sa & FILE_ATTRIBUTE_DIRECTORY)
    {
        WIN32_FIND_DATAW fd;
        HANDLE h;
        WCHAR pat[MAX_PATH], s2[MAX_PATH], d2[MAX_PATH];
        BOOL ok = TRUE;

        if (!lstrcmpiW( src, dst )) return FALSE;
        if (x->move && xf_same_volume( src, dst ) && GetFileAttributesW( dst ) == INVALID_FILE_ATTRIBUTES &&
            MoveFileExW( src, dst, 0 ))
        {
            x->done += xf_tree_size( dst );
            return TRUE;
        }
        if (GetFileAttributesW( dst ) == INVALID_FILE_ATTRIBUTES && !CreateDirectoryW( dst, NULL )) { x->errs++; return FALSE; }
        path_join( pat, src, L"*" );
        h = FindFirstFileW( pat, &fd );
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (x->cancel) break;
                if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
                path_join( s2, src, fd.cFileName );
                path_join( d2, dst, fd.cFileName );
                if (!xf_one( x, s2, d2, remaining )) ok = FALSE;
            } while (FindNextFileW( h, &fd ));
            FindClose( h );
        }
        if (x->move && ok && !x->cancel) RemoveDirectoryW( src );
        return ok;
    }

    /* file */
    if (GetFileAttributesW( dst ) != INVALID_FILE_ATTRIBUTES)
    {
        int pol = x->policy;
        WCHAR par[MAX_PATH], base[MAX_PATH], uniq[MAX_PATH];
        const WCHAR *ext;

        if (!lstrcmpiW( src, dst )) pol = 2;                 /* same file: always keep both */
        else if (!pol) pol = xf_ask_marshal( x, src, dst, remaining );
        if (pol == 4) { x->cancel = TRUE; return FALSE; }
        if (pol == 3) { x->done += xf_tree_size( src ); return TRUE; }
        if (pol == 2)
        {
            lstrcpynW( par, dst, MAX_PATH );
            PathRemoveFileSpecW( par );
            lstrcpynW( base, PathFindFileNameW( dst ), MAX_PATH );
            ext = PathFindExtensionW( base );
            { WCHAR e[MAX_PATH]; lstrcpyW( e, ext ); *(WCHAR *)ext = 0; unique_name( par, base, e, uniq ); }
            path_join( target, par, uniq );
        }
    }
    if (x->move && xf_same_volume( src, target ) && MoveFileExW( src, target, MOVEFILE_REPLACE_EXISTING ))
    {
        x->done += xf_tree_size( target );
        return TRUE;
    }
    SetFileAttributesW( target, FILE_ATTRIBUTE_NORMAL );
    x->last_chunk = 0;
    if (!CopyFileExW( src, target, xf_copy_cb, x, &x->cancel, 0 ))
    {
        if (!x->cancel) x->errs++;
        return FALSE;
    }
    if (x->move) { SetFileAttributesW( src, FILE_ATTRIBUTE_NORMAL ); DeleteFileW( src ); }
    return TRUE;
}

/* list: double-NUL separated sources.  The work runs in its own thread (several transfers can run at once). */
struct xjob
{
    struct xfer x;
    struct fmjob *job;
    WCHAR *list;
    WCHAR dest[MAX_PATH];
    BOOL move, clean, clear_clip, ok;
    HANDLE th;
};

static DWORD WINAPI xf_worker( LPVOID arg )
{
    struct xjob *xj = arg;
    struct xfer *x = &xj->x;
    const WCHAR *p;
    int n = 0, left;
    BOOL ok = TRUE;

    for (p = xj->list; *p; p += lstrlenW( p ) + 1) { n++; x->total += xf_tree_size( p ); }
    if (!x->total) x->total = 1;
    xf_tick( x, L"" );
    left = n;
    for (p = xj->list; *p && !x->cancel; p += lstrlenW( p ) + 1, left--)
    {
        WCHAR dst[MAX_PATH], par[MAX_PATH];

        if (xj->job->cancel) { x->cancel = TRUE; break; }
        lstrcpynW( par, p, MAX_PATH );
        PathRemoveFileSpecW( par );
        path_join( dst, xj->dest, PathFindFileNameW( p ));
        if (!lstrcmpiW( par, xj->dest ))                 /* same folder */
        {
            if (xj->move) continue;                        /* moving onto itself: nothing to do */
            {   /* copy in place: "name (2).ext" */
                WCHAR base[MAX_PATH], e[MAX_PATH], uniq[MAX_PATH];
                lstrcpynW( base, PathFindFileNameW( p ), MAX_PATH );
                lstrcpyW( e, PathFindExtensionW( base ));
                if (!(GetFileAttributesW( p ) & FILE_ATTRIBUTE_DIRECTORY)) *PathFindExtensionW( base ) = 0; else e[0] = 0;
                unique_name( xj->dest, base, e, uniq );
                path_join( dst, xj->dest, uniq );
            }
        }
        else if (GetFileAttributesW( p ) & FILE_ATTRIBUTE_DIRECTORY)
        {
            /* a folder copied into itself would never finish */
            size_t l = lstrlenW( p );
            if (!StrCmpNIW( xj->dest, p, (int)l ) && (xj->dest[l] == '\\' || !xj->dest[l])) { x->self_err = TRUE; ok = FALSE; continue; }
        }
        if (!xf_one( x, p, dst, left )) ok = FALSE;
    }
    x->done = x->total;
    xf_tick( x, L"" );
    xj->ok = ok && !x->cancel && !x->errs;
    job_end( xj->job );
    PostMessageW( main_wnd, WM_FM_JOBDONE, 0, (LPARAM)xj );
    return 0;
}

/* runs on the UI thread when a transfer thread has finished */
static void xf_finished( struct xjob *xj )
{
    WaitForSingleObject( xj->th, INFINITE );
    CloseHandle( xj->th );
    if (xj->x.self_err) MessageBoxW( main_wnd, L"A folder cannot be copied or moved into itself.", L"File Explorer", MB_OK | MB_ICONWARNING );
    if (xj->x.errs)
    {
        WCHAR m[120];
        wsprintfW( m, L"%d item(s) could not be %s (in use or no access).", xj->x.errs, xj->move ? L"moved" : L"copied" );
        MessageBoxW( main_wnd, m, L"File Explorer", MB_OK | MB_ICONWARNING );
    }
    flash_when_done();
    if (xj->ok)
    {
        if (xj->clean) undo_transfer( xj->move, xj->list, xj->dest );
        if (xj->move && xj->clear_clip)
        {
            if (OpenClipboard( main_wnd )) { EmptyClipboard(); CloseClipboard(); }
            clip_cut_active = FALSE;
        }
    }
    free( xj->list );
    free( xj );
    reload_folder( TRUE );
}

/* flags: 1 = register an undo entry, 2 = empty the clipboard after a move (paste) */
static BOOL fm_transfer( BOOL move, const WCHAR *list, const WCHAR *dest_dir, int flags )
{
    struct xjob *xj;
    const WCHAR *p;
    size_t len = 0;
    int n = 0;
    WCHAR title[64];

    for (p = list; *p; p += lstrlenW( p ) + 1) { n++; len += lstrlenW( p ) + 1; }
    if (!n) return FALSE;
    if (fm_xfer_confirm)
    {
        WCHAR msg[MAX_PATH + 100];
        wsprintfW( msg, L"%s %d item(s) to\n%s ?", move ? L"Move" : L"Copy", n, dest_dir );
        if (MessageBoxW( main_wnd, msg, move ? L"Move" : L"Copy", MB_YESNO | MB_ICONQUESTION ) != IDYES) return FALSE;
    }
    if (!(xj = calloc( 1, sizeof(*xj) ))) return FALSE;
    if (!(xj->list = malloc( (len + 2) * sizeof(WCHAR) ))) { free( xj ); return FALSE; }
    memcpy( xj->list, list, (len + 1) * sizeof(WCHAR) );
    xj->list[len] = 0;
    lstrcpynW( xj->dest, dest_dir, MAX_PATH );
    xj->move = move; xj->clean = (flags & 1) != 0; xj->clear_clip = (flags & 2) != 0;
    xj->x.move = move;
    xj->x.policy = fm_xfer_policy;
    wsprintfW( title, L"%s %d item%s to %s", move ? L"Moving" : L"Copying", n, n == 1 ? L"" : L"s", PathFindFileNameW( dest_dir )[0] ? PathFindFileNameW( dest_dir ) : dest_dir );
    xj->job = job_new( title );
    if (!xj->job) { MessageBoxW( main_wnd, L"Too many operations are running. Wait for one to finish.", L"File Explorer", MB_OK | MB_ICONINFORMATION ); free( xj->list ); free( xj ); return FALSE; }
    xj->x.job = xj->job;
    job_panel_show();
    xj->th = CreateThread( NULL, 0, xf_worker, xj, 0, NULL );
    if (!xj->th)
    {
        job_end( xj->job );
        free( xj->list ); free( xj );
        return FALSE;
    }
    return TRUE;
}

static BOOL shell_op( UINT func, const WCHAR *from, const WCHAR *to, FILEOP_FLAGS flags, const WCHAR *what )
{
    SHFILEOPSTRUCTW op;
    int rc;

    memset( &op, 0, sizeof(op) );
    op.hwnd = main_wnd;
    op.wFunc = func;
    op.pFrom = from;
    op.pTo = to;
    op.fFlags = flags;
    rc = SHFileOperationW( &op );
    if (rc && !op.fAnyOperationsAborted) { report_failure( what, rc ); return FALSE; }
    return !rc && !op.fAnyOperationsAborted;
}

static void do_paste( void )
{
    HANDLE h;
    BOOL move = FALSE;
    WCHAR *from = NULL, to[MAX_PATH + 2];
    int len = 0;

    if (!cur_path[0] || !OpenClipboard( main_wnd )) return;
    if (cf_dropeffect && (h = GetClipboardData( cf_dropeffect )))
    {
        DWORD *eff = GlobalLock( h );
        if (eff) { move = (*eff & 2) != 0 && !(*eff & 1); GlobalUnlock( h ); }
    }
    if ((h = GetClipboardData( CF_HDROP )))
    {
        UINT n = DragQueryFileW( h, 0xFFFFFFFF, NULL, 0 ), i;
        WCHAR f[MAX_PATH];

        from = malloc( (n * (MAX_PATH + 1) + 2) * sizeof(WCHAR) );
        if (from)
        {
            WCHAR *p = from;
            for (i = 0; i < n; i++)
            {
                DragQueryFileW( h, i, f, MAX_PATH );
                lstrcpyW( p, f ); p += lstrlenW( f ) + 1; len++;
            }
            *p = 0;
        }
    }
    CloseClipboard();
    if (!from || !len) { free( from ); return; }

    memset( to, 0, sizeof(to) );
    lstrcpynW( to, cur_path, MAX_PATH );
    {
        BOOL clean = transfer_clean( from, cur_path );

        fm_transfer( move, from, cur_path, (clean ? 1 : 0) | (move ? 2 : 0) );
    }
    free( from );
}

static void do_delete( BOOL permanent )
{
    WCHAR *list = selected_list( NULL );

    if (!list) return;
    if (!shell_op( FO_DELETE, list, NULL, permanent ? 0 : FOF_ALLOWUNDO, L"Deleting" ) && !permanent)
    {
        /* Recycle Bin not usable for this location: offer permanent deletion */
        if (GetKeyState( VK_ESCAPE ) >= 0 &&
            MessageBoxW( main_wnd, L"These items cannot be moved to the Recycle Bin. Delete them permanently?",
                         L"Delete", MB_YESNO | MB_ICONQUESTION ) == IDYES)
            shell_op( FO_DELETE, list, NULL, 0, L"Deleting" );
    }
    free( list );
    reload_folder( TRUE );
}

static void unique_name( const WCHAR *dir, const WCHAR *base, const WCHAR *ext, WCHAR *out )
{
    int i;
    WCHAR cand[MAX_PATH], full[MAX_PATH];

    for (i = 1; i < 1000; i++)
    {
        if (i == 1) wsprintfW( cand, L"%s%s", base, ext ); else wsprintfW( cand, L"%s (%d)%s", base, i, ext );
        path_join( full, dir, cand );
        if (GetFileAttributesW( full ) == INVALID_FILE_ATTRIBUTES) break;
    }
    lstrcpyW( out, cand );
}

static void start_rename_of( const WCHAR *name )
{
    int i;

    for (i = 0; i < n_order; i++)
        if (!lstrcmpiW( items[order[i]].name, name ))
        {
            select_by_name( name );
            SetFocus( list_wnd );
            SendMessageW( list_wnd, LVM_EDITLABELW, i, 0 );
            return;
        }
}

static void fm_new_folder( void )
{
    WCHAR name[MAX_PATH], full[MAX_PATH];

    if (!cur_path[0]) return;
    unique_name( cur_path, L"New folder", L"", name );
    path_join( full, cur_path, name );
    if (!CreateDirectoryW( full, NULL )) { report_failure( L"Creating the folder", GetLastError() ); return; }
    undo_create( full );
    reload_folder( FALSE );
    start_rename_of( name );
}

static void new_text_file( void )
{
    WCHAR name[MAX_PATH], full[MAX_PATH];
    HANDLE h;

    if (!cur_path[0]) return;
    unique_name( cur_path, L"New Text Document", L".txt", name );
    path_join( full, cur_path, name );
    h = CreateFileW( full, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL );
    if (h == INVALID_HANDLE_VALUE) { report_failure( L"Creating the file", GetLastError() ); return; }
    CloseHandle( h );
    undo_create( full );
    reload_folder( FALSE );
    start_rename_of( name );
}

static BOOL make_link( const WCHAR *target, const WCHAR *lnk )
{
    IShellLinkW *link = NULL;
    IPersistFile *pf = NULL;
    HRESULT hr;
    BOOL ok = FALSE;
    WCHAR dir[MAX_PATH];

    hr = CoCreateInstance( &CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link );
    if (FAILED( hr )) return FALSE;
    IShellLinkW_SetPath( link, target );
    lstrcpyW( dir, target );
    PathRemoveFileSpecW( dir );
    if (dir[0]) IShellLinkW_SetWorkingDirectory( link, dir );
    if (SUCCEEDED( IShellLinkW_QueryInterface( link, &IID_IPersistFile, (void **)&pf ) ))
    {
        ok = SUCCEEDED( IPersistFile_Save( pf, lnk, TRUE ) );
        IPersistFile_Release( pf );
    }
    IShellLinkW_Release( link );
    return ok;
}

/* shortcut(s) to the selected items (or to the open folder) in `dest_dir` */
static void create_shortcuts( const WCHAR *dest_dir )
{
    int i = -1, made = 0;
    WCHAR path[MAX_PATH], base[MAX_PATH], name[MAX_PATH], lnk[MAX_PATH];

    while ((i = next_selected( i )) >= 0)
        if (selected_path( i, path ))
        {
            lstrcpyW( base, items[order[i]].is_drive ? items[order[i]].label : items[order[i]].name );
            PathRemoveExtensionW( base );
            wsprintfW( name, L"%s - Shortcut", base );
            unique_name( dest_dir, name, L".lnk", base );
            path_join( lnk, dest_dir, base );
            if (make_link( path, lnk )) made++;
        }
    if (!made && cur_path[0])
    {
        lstrcpyW( base, PathFindFileNameW( cur_path ) );
        wsprintfW( name, L"%s - Shortcut", base[0] ? base : L"Folder" );
        unique_name( dest_dir, name, L".lnk", base );
        path_join( lnk, dest_dir, base );
        if (make_link( cur_path, lnk )) made++;
    }
    if (!made) report_failure( L"Creating the shortcut", GetLastError() );
}

static void paste_shortcut( void )
{
    HANDLE h;
    WCHAR f[MAX_PATH], base[MAX_PATH], name[MAX_PATH], lnk[MAX_PATH];

    if (!cur_path[0] || !OpenClipboard( main_wnd )) return;
    if ((h = GetClipboardData( CF_HDROP )))
    {
        UINT n = DragQueryFileW( h, 0xFFFFFFFF, NULL, 0 ), i;

        for (i = 0; i < n; i++)
        {
            DragQueryFileW( h, i, f, MAX_PATH );
            lstrcpyW( base, PathFindFileNameW( f ) );
            PathRemoveExtensionW( base );
            wsprintfW( name, L"%s - Shortcut", base );
            unique_name( cur_path, name, L".lnk", base );
            path_join( lnk, cur_path, base );
            make_link( f, lnk );
        }
    }
    CloseClipboard();
    reload_folder( TRUE );
}

static void new_shortcut_dialog( void )
{
    static const WCHAR filter[] = L"All files (*.*)\0*.*\0\0";
    WCHAR target[MAX_PATH], base[MAX_PATH], name[MAX_PATH], lnk[MAX_PATH];

    if (!cur_path[0]) return;
    if (!ui_browse_file( main_wnd, target, ARRAY_SIZE(target), filter )) return;
    lstrcpyW( base, PathFindFileNameW( target ) );
    PathRemoveExtensionW( base );
    wsprintfW( name, L"%s - Shortcut", base );
    unique_name( cur_path, name, L".lnk", base );
    path_join( lnk, cur_path, base );
    if (!make_link( target, lnk )) report_failure( L"Creating the shortcut", GetLastError() );
    reload_folder( TRUE );
}

static void copy_text( const WCHAR *text )
{
    HGLOBAL g = GlobalAlloc( GMEM_MOVEABLE, (lstrlenW( text ) + 1) * sizeof(WCHAR) );

    if (!g) return;
    lstrcpyW( GlobalLock( g ), text );
    GlobalUnlock( g );
    if (OpenClipboard( main_wnd )) { EmptyClipboard(); SetClipboardData( CF_UNICODETEXT, g ); CloseClipboard(); }
    else GlobalFree( g );
}

static void copy_path( void )
{
    int i = next_selected( -1 );
    WCHAR path[MAX_PATH + 2];

    if (i >= 0 && selected_path( i, path + 1 ))
    {
        path[0] = '"';
        lstrcatW( path, L"\"" );
        copy_text( path );
    }
    else if (cur_path[0]) copy_text( cur_path );
}

static void show_properties( void )
{
    props_window();
}

static void open_item( int i )
{
    WCHAR path[MAX_PATH];
    int idx;

    if (i < 0 || i >= n_order || !selected_path( i, path )) return;
    idx = order[i];
    if (fa_view_item_open( items[idx].name )) return;
    if (items[idx].attr & FILE_ATTRIBUTE_DIRECTORY)
    {
        filter_text[0] = 0;
        SetWindowTextW( search_edit, L"" );
        navigate( path, TRUE );
    }
    else if (fa_is_type( path ) && fa_open_file( main_wnd, path )) { }
    else
    {
        WCHAR dir[MAX_PATH];

        lstrcpyW( dir, path );
        PathRemoveFileSpecW( dir );
        if ((INT_PTR)ShellExecuteW( main_wnd, NULL, path, NULL, dir, SW_SHOWNORMAL ) <= 32)
            MessageBoxW( main_wnd, L"Windows cannot open this file.", L"File Explorer", MB_OK | MB_ICONINFORMATION );
    }
}

static void open_with( void );

static void spawn_self( const WCHAR *args )
{
    WCHAR exe[MAX_PATH], cmd[2 * MAX_PATH + 16];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    GetModuleFileNameW( NULL, exe, ARRAY_SIZE(exe) );
    wsprintfW( cmd, L"\"%s\" %s", exe, args );
    memset( &si, 0, sizeof(si) );
    si.cb = sizeof(si);
    if (CreateProcessW( exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi ))
    { CloseHandle( pi.hThread ); CloseHandle( pi.hProcess ); }
}

static void open_command_prompt( void )
{
    WCHAR dir[MAX_PATH];

    lstrcpyW( dir, cur_path[0] ? cur_path : L"C:\\" );
    ShellExecuteW( main_wnd, L"open", L"cmd.exe", NULL, dir, SW_SHOWNORMAL );
}

static void transfer_to( BOOL move, const WCHAR *dest )
{
    WCHAR *list = selected_list( NULL ), to[MAX_PATH + 2];

    if (!list) return;
    memset( to, 0, sizeof(to) );
    lstrcpynW( to, dest, MAX_PATH );
    {
        BOOL clean = transfer_clean( list, dest );

        fm_transfer( move, list, dest, clean ? 1 : 0 );
    }
    free( list );
}

static void transfer_menu( BOOL move, int x, int y )
{
    HMENU menu = CreatePopupMenu();
    WCHAR p[MAX_PATH];
    HTREEITEM c = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)tn_quick );
    int idx = 0, cmd;
    static WCHAR dests[24][MAX_PATH];

    while (c && idx < 20)
    {
        struct tnode *n = tree_node( c );
        TVITEMW ti;
        WCHAR txt[64];

        memset( &ti, 0, sizeof(ti) );
        ti.mask = TVIF_TEXT; ti.hItem = c; ti.pszText = txt; ti.cchTextMax = ARRAY_SIZE(txt);
        SendMessageW( tree_wnd, TVM_GETITEMW, 0, (LPARAM)&ti );
        if (n && n->path[0] && lstrcmpiW( n->path, cur_path ))
        {
            lstrcpyW( dests[idx], n->path );
            AppendMenuW( menu, MF_STRING, IDM_QA_BASE + idx, txt );
            idx++;
        }
        c = (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_NEXT, (LPARAM)c );
    }
    if (idx) AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
    AppendMenuW( menu, MF_STRING, IDM_QA_BASE + 99, L"Choose location..." );
    cmd = ui_track_menu( menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, x, y, main_wnd );
    DestroyMenu( menu );
    if (cmd >= IDM_QA_BASE && cmd < IDM_QA_BASE + idx) transfer_to( move, dests[cmd - IDM_QA_BASE] );
    else if (cmd == IDM_QA_BASE + 99)
    {
        if (fm_pick( main_wnd, 2, move ? L"Move the selected items to:" : L"Copy the selected items to:", NULL, NULL, p, MAX_PATH )) transfer_to( move, p );
    }
}

/* ------------------------------------------------------------------ */
/* navigation                                                           */
/* ------------------------------------------------------------------ */
static void update_title( void )
{
    WCHAR t[MAX_PATH + 32];
    const WCHAR *n = cur_path[0] ? PathFindFileNameW( cur_path ) : L"This PC";

    if (cur_path[0] && is_root_path( cur_path )) n = cur_path;
    if (!n || !n[0]) n = cur_path;
    wsprintfW( t, L"%s", n );
    SetWindowTextW( main_wnd, t );
}

static void set_addr_text( void )
{
    build_crumbs();
    if (editing_addr) SetWindowTextW( addr_edit, cur_path );
    InvalidateRect( main_wnd, &r_navrow, FALSE );
}

/* "Lock view for this folder": the layout and sorting are remembered for that folder only */
#define FM_VIEWS_KEY FM_KEY L"\\Views"

static BOOL lock_view_get( const WCHAR *path, DWORD *packed )
{
    HKEY k;
    DWORD type, size = sizeof(*packed);
    BOOL ok = FALSE;

    if (!path[0] || RegOpenKeyExW( HKEY_CURRENT_USER, FM_VIEWS_KEY, 0, KEY_READ, &k )) return FALSE;
    if (!RegQueryValueExW( k, path, NULL, &type, (BYTE *)packed, &size ) && type == REG_DWORD) ok = TRUE;
    RegCloseKey( k );
    return ok;
}

static void lock_view_apply( void )
{
    DWORD v;

    if (!lock_view_get( cur_path, &v )) return;
    view_mode = min( (int)(v & 0xff), FMV_TILES );
    sort_col = min( (int)((v >> 8) & 0xff), SORT_SIZE );
    sort_desc = ((v >> 16) & 1) != 0;
    apply_view();
}

static void lock_view_toggle( void )
{
    HKEY k;
    DWORD v = (DWORD)view_mode | ((DWORD)sort_col << 8) | ((DWORD)(sort_desc ? 1 : 0) << 16), old;

    if (!cur_path[0]) return;
    if (RegCreateKeyExW( HKEY_CURRENT_USER, FM_VIEWS_KEY, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL )) return;
    if (lock_view_get( cur_path, &old )) { RegDeleteValueW( k, cur_path ); wsprintfW( status_text, L"The view of this folder is unlocked" ); }
    else { RegSetValueExW( k, cur_path, 0, REG_DWORD, (const BYTE *)&v, sizeof(v) ); wsprintfW( status_text, L"This view is locked for this folder" ); }
    RegCloseKey( k );
    InvalidateRect( main_wnd, &r_status, FALSE );
}

static void navigate( const WCHAR *path, BOOL record )
{
    WCHAR norm[MAX_PATH];
    BOOL to_pc = !path || !path[0];

    if (!to_pc)
    {
        DWORD attr;

        lstrcpynW( norm, path, MAX_PATH );
        if (lstrlenW( norm ) == 2 && norm[1] == ':') lstrcatW( norm, L"\\" );
        if (lstrlenW( norm ) > 3) PathRemoveBackslashW( norm );
        attr = GetFileAttributesW( norm );
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
        {
            WCHAR msg[MAX_PATH + 80];
            wsprintfW( msg, L"Windows can't find '%s'. Check the spelling and try again.", norm );
            MessageBoxW( main_wnd, msg, L"File Explorer", MB_OK | MB_ICONWARNING );
            return;
        }
    }
    else norm[0] = 0;

    if (record)
    {
        if (hist_count && !lstrcmpiW( history[hist_pos], norm )) { /* same place */ }
        else
        {
            if (hist_pos < hist_count - 1) hist_count = hist_pos + 1;
            if (hist_count == MAX_HIST) { memmove( history[0], history[1], (MAX_HIST - 1) * sizeof(history[0]) ); hist_count--; }
            lstrcpyW( history[hist_count], norm );
            hist_pos = hist_count++;
        }
    }
    if (!fa_view_keep) fa_view_ext[0] = 0;
    free_items();
    in_search_results = FALSE;
    filter_text[0] = 0;
    SetWindowTextW( search_edit, L"" );
    lstrcpyW( cur_path, norm );
    lock_view_apply();
    set_columns();
    if (cur_path[0]) load_folder( cur_path ); else load_drives();
    rebuild_order();
    SendMessageW( list_wnd, LVM_SETITEMSTATE, -1, (LPARAM)&(LVITEMW){ .stateMask = LVIS_SELECTED } );
    if (pending_select[0]) { select_by_name( pending_select ); pending_select[0] = 0; }
    else SendMessageW( list_wnd, LVM_ENSUREVISIBLE, 0, FALSE );
    update_title();
    set_addr_text();
    tree_sync();
    tab_note_path();
    recent_visit( cur_path );
    SendMessageW( search_edit, 0x1501 /* EM_SETCUEBANNER */, FALSE,
                  (LPARAM)(cur_path[0] ? L"Search this folder" : L"Search This PC") );
    InvalidateRect( main_wnd, NULL, FALSE );
}

static void go_back( void )    { if (hist_pos > 0) { hist_pos--; navigate( history[hist_pos], FALSE ); } }
static void go_forward( void ) { if (hist_pos < hist_count - 1) { hist_pos++; navigate( history[hist_pos], FALSE ); } }

static void go_up( void )
{
    WCHAR p[MAX_PATH];

    if (!cur_path[0]) return;
    if (is_root_path( cur_path )) { lstrcpyW( pending_select, cur_path ); navigate( L"", TRUE ); return; }
    lstrcpyW( p, cur_path );
    lstrcpyW( pending_select, PathFindFileNameW( cur_path ) );
    PathRemoveFileSpecW( p );
    if (lstrlenW( p ) == 2 && p[1] == ':') lstrcatW( p, L"\\" );
    navigate( p, TRUE );
}

/* ------------------------------------------------------------------ */
/* menus and commands                                                   */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* ZIP: compress (stored) and extract (stored + deflate), no libraries  */
/* ------------------------------------------------------------------ */
static DWORD crc_table[256];
static BOOL  crc_ready;

static DWORD crc32_update( DWORD crc, const BYTE *p, size_t n )
{
    if (!crc_ready)
    {
        DWORD i, k, c;

        for (i = 0; i < 256; i++)
        {
            c = i;
            for (k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_table[i] = c;
        }
        crc_ready = TRUE;
    }
    crc = ~crc;
    while (n--) crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

struct zip_entry { char *name; DWORD crc, size, csize, offset; WORD time, date, method; BOOL dir; };
struct zip_w { HANDLE h; struct zip_entry *e; int n, cap; DWORD pos; BOOL ok; };

static const char *zip_manifest_name, *zip_manifest_text;     /* an extra first entry (game save / container backups) */
static BOOL zip_level = TRUE;                                 /* deflate the entries (FALSE = store)  */
static WCHAR zip_skip[40];                                    /* paths containing this text are left out */
static const WCHAR *zip_rel_list[24];                      /* entry names for the items of the next zip_create() list */
static int zip_rel_n;
static WCHAR zip_only_prefix[300];                         /* zip_extract(): only this top-level entry */
static BOOL zip_x_skipdos;                                 /* zip_extract(): leave out .wine\dos* */
static BOOL zip_add_memory( struct zip_w *z, const char *name, const void *data, DWORD len );
static struct fmjob *zj;                                      /* the job that is running inside zip_create_raw / zip_extract_raw */

static BOOL zw_write( struct zip_w *z, const void *p, DWORD n )
{
    DWORD w = 0;

    if (!z->ok) return FALSE;
    if (n && (!WriteFile( z->h, p, n, &w, NULL ) || w != n)) { z->ok = FALSE; return FALSE; }
    z->pos += n;
    return TRUE;
}

static void put16( BYTE *p, WORD v ) { p[0] = (BYTE)v; p[1] = (BYTE)(v >> 8); }
static void put32( BYTE *p, DWORD v ) { put16( p, (WORD)v ); put16( p + 2, (WORD)(v >> 16) ); }


/* ---- deflate (fixed Huffman + LZ77 with hash chains), used by the zip writer ---- */
static const WORD dl_lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const BYTE dl_lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const WORD dl_dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const BYTE dl_dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
struct dl_w { BYTE *o; size_t n; DWORD acc; int nb; };

static void dl_bits( struct dl_w *w, DWORD v, int n )
{
    w->acc |= v << w->nb;
    w->nb += n;
    while (w->nb >= 8) { w->o[w->n++] = (BYTE)w->acc; w->acc >>= 8; w->nb -= 8; }
}

static void dl_code( struct dl_w *w, DWORD code, int len )
{
    DWORD r = 0;
    int i;

    for (i = 0; i < len; i++) if (code & (1u << i)) r |= 1u << (len - 1 - i);
    dl_bits( w, r, len );
}

static void dl_sym( struct dl_w *w, int v )
{
    if (v < 144) dl_code( w, 0x30 + v, 8 );
    else if (v < 256) dl_code( w, 0x190 + v - 144, 9 );
    else if (v < 280) dl_code( w, v - 256, 7 );
    else dl_code( w, 0xC0 + v - 280, 8 );
}

static DWORD dl_hash( const BYTE *p ) { return (((DWORD)p[0] << 10) ^ ((DWORD)p[1] << 5) ^ p[2]) & 0xFFFF; }

/* returns a malloc'd raw deflate stream (or NULL) */
static BYTE *deflate_mem( const BYTE *in, size_t n, size_t *outn )
{
    struct dl_w w;
    int *head = malloc( 65536 * sizeof(int) ), *prev = malloc( 32768 * sizeof(int) );
    size_t i = 0;

    w.o = malloc( n + n / 4 + 1024 );
    w.n = 0; w.acc = 0; w.nb = 0;
    if (!head || !prev || !w.o) { free( head ); free( prev ); free( w.o ); return NULL; }
    memset( head, 0xFF, 65536 * sizeof(int) );
    dl_bits( &w, 1, 1 );
    dl_bits( &w, 1, 2 );
    while (i < n)
    {
        size_t bl = 0, bd = 0;

        if (i + 3 <= n)
        {
            DWORD h = dl_hash( in + i );
            int cand = head[h], chain = 0;
            size_t maxl = min( (size_t)258, n - i );

            while (cand >= 0 && i - cand < 32768 && chain++ < 32)
            {
                size_t l = 0;

                while (l < maxl && in[cand + l] == in[i + l]) l++;
                if (l > bl) { bl = l; bd = i - cand; if (l == maxl) break; }
                cand = prev[cand & 32767];
            }
            prev[i & 32767] = head[h];
            head[h] = (int)i;
        }
        if (bl >= 3)
        {
            int li = 28, di = 29;
            size_t k;

            while (dl_lbase[li] > bl) li--;
            dl_sym( &w, 257 + li );
            if (dl_lext[li]) dl_bits( &w, (DWORD)(bl - dl_lbase[li]), dl_lext[li] );
            while (dl_dbase[di] > bd) di--;
            dl_code( &w, di, 5 );
            if (dl_dext[di]) dl_bits( &w, (DWORD)(bd - dl_dbase[di]), dl_dext[di] );
            for (k = 1; k < bl; k++)
            {
                size_t p = i + k;

                if (p + 3 <= n) { DWORD h = dl_hash( in + p ); prev[p & 32767] = head[h]; head[h] = (int)p; }
            }
            i += bl;
        }
        else { dl_sym( &w, in[i] ); i++; }
    }
    dl_sym( &w, 256 );
    if (w.nb) dl_bits( &w, 0, 8 - w.nb );
    free( head ); free( prev );
    *outn = w.n;
    return w.o;
}

static void zip_add_path( struct zip_w *z, const WCHAR *full, const WCHAR *rel, int depth )
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    struct zip_entry *e;
    char name[MAX_PATH * 3];
    BYTE hdr[30];
    int nlen, i;
    BOOL dir;
    WCHAR relw[MAX_PATH + 2];
    BYTE *cdata = NULL;

    if (!z->ok || depth > 24 || z->n >= 60000) return;
    if (zip_skip[0] && StrStrIW( full, zip_skip )) return;
    if (!GetFileAttributesExW( full, GetFileExInfoStandard, &d )) return;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return;
    dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!dir && d.nFileSizeHigh) return;                      /* no ZIP64 */
    if (zj)
    {
        if (zj->cancel) { z->ok = FALSE; return; }
        if (!dir) { lstrcpynW( zj->item, full, MAX_PATH ); zj->done += d.nFileSizeLow ? d.nFileSizeLow : 1; }
    }

    lstrcpynW( relw, rel, MAX_PATH );
    for (i = 0; relw[i]; i++) if (relw[i] == '\\') relw[i] = '/';
    if (dir) lstrcatW( relw, L"/" );
    nlen = WideCharToMultiByte( CP_UTF8, 0, relw, -1, name, sizeof(name), NULL, NULL ) - 1;
    if (nlen <= 0) return;

    if (z->n == z->cap)
    {
        struct zip_entry *tmp = realloc( z->e, (z->cap ? z->cap * 2 : 64) * sizeof(*tmp) );

        if (!tmp) { z->ok = FALSE; return; }
        z->e = tmp; z->cap = z->cap ? z->cap * 2 : 64;
    }
    e = &z->e[z->n];
    memset( e, 0, sizeof(*e) );
    e->name = _strdup( name );
    e->dir = dir;
    e->offset = z->pos;
    e->size = dir ? 0 : d.nFileSizeLow;
    e->csize = e->size;
    { FILETIME lt; FileTimeToLocalFileTime( &d.ftLastWriteTime, &lt ); FileTimeToDosDateTime( &lt, &e->date, &e->time ); }

    if (!dir)                                                   /* first pass: the CRC */
    {
        HANDLE f = CreateFileW( full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
        BYTE *buf = malloc( 65536 );
        DWORD got;

        if (f == INVALID_HANDLE_VALUE || !buf) { if (f != INVALID_HANDLE_VALUE) CloseHandle( f ); free( buf ); free( e->name ); return; }
        while (ReadFile( f, buf, 65536, &got, NULL ) && got) e->crc = crc32_update( e->crc, buf, got );
        CloseHandle( f );
        free( buf );
        if (e->size > 0 && e->size <= (64u << 20) && zip_level)       /* small and medium files are deflated in memory */
        {
            HANDLE f2 = CreateFileW( full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
            BYTE *raw = f2 != INVALID_HANDLE_VALUE ? malloc( e->size ) : NULL;
            DWORD g2 = 0;

            if (raw && ReadFile( f2, raw, e->size, &g2, NULL ) && g2 == e->size)
            {
                size_t cl = 0;

                cdata = deflate_mem( raw, e->size, &cl );
                if (cdata && cl < e->size) { e->method = 8; e->csize = (DWORD)cl; }
                else { free( cdata ); cdata = NULL; }
            }
            free( raw );
            if (f2 != INVALID_HANDLE_VALUE) CloseHandle( f2 );
        }
    }
    z->n++;

    memset( hdr, 0, sizeof(hdr) );
    put32( hdr, 0x04034b50 ); put16( hdr + 4, 20 ); put16( hdr + 6, 0x0800 ); put16( hdr + 8, e->method );
    put16( hdr + 10, e->time ); put16( hdr + 12, e->date );
    put32( hdr + 14, e->crc ); put32( hdr + 18, e->csize ); put32( hdr + 22, e->size );
    put16( hdr + 26, (WORD)strlen( e->name ) );
    zw_write( z, hdr, sizeof(hdr) );
    zw_write( z, e->name, (DWORD)strlen( e->name ) );

    if (cdata) { zw_write( z, cdata, e->csize ); free( cdata ); return; }
    if (!dir)                                                   /* second pass: the bytes */
    {
        HANDLE f = CreateFileW( full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
        BYTE *buf = malloc( 65536 );
        DWORD got, left = e->size;

        if (f == INVALID_HANDLE_VALUE || !buf) { z->ok = FALSE; if (f != INVALID_HANDLE_VALUE) CloseHandle( f ); free( buf ); return; }
        while (left && ReadFile( f, buf, left < 65536 ? left : 65536, &got, NULL ) && got)
        {
            if (!zw_write( z, buf, got )) break;
            left -= got;
        }
        if (left) z->ok = FALSE;                                /* the file changed while it was being read */
        CloseHandle( f );
        free( buf );
        return;
    }
    {
        WIN32_FIND_DATAW fd;
        WCHAR pat[MAX_PATH];
        HANDLE h;

        path_join( pat, full, L"*" );
        if ((h = FindFirstFileW( pat, &fd )) == INVALID_HANDLE_VALUE) return;
        do
        {
            WCHAR sub_full[MAX_PATH], sub_rel[MAX_PATH];

            if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
            if (lstrlenW( full ) + lstrlenW( fd.cFileName ) + 2 >= MAX_PATH || lstrlenW( rel ) + lstrlenW( fd.cFileName ) + 2 >= MAX_PATH) continue;
            path_join( sub_full, full, fd.cFileName );
            path_join( sub_rel, rel, fd.cFileName );
            zip_add_path( z, sub_full, sub_rel, depth + 1 );
        } while (z->ok && FindNextFileW( h, &fd ));
        FindClose( h );
    }
}

static BOOL zip_create_raw( const WCHAR *zip_path, const WCHAR *list )
{
    struct zip_w z;
    const WCHAR *p;
    BYTE rec[46], end[22];
    DWORD cd_start, cd_size;
    int i;

    memset( &z, 0, sizeof(z) );
    z.ok = TRUE;
    z.h = CreateFileW( zip_path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL );
    if (z.h == INVALID_HANDLE_VALUE) return FALSE;

    if (zip_manifest_name && zip_manifest_text) zip_add_memory( &z, zip_manifest_name, zip_manifest_text, (DWORD)strlen( zip_manifest_text ) );
    for (p = list, i = 0; *p; p += lstrlenW( p ) + 1, i++)
        zip_add_path( &z, p, (i < zip_rel_n && zip_rel_list[i]) ? zip_rel_list[i] : PathFindFileNameW( p ), 0 );

    cd_start = z.pos;
    for (i = 0; i < z.n && z.ok; i++)
    {
        struct zip_entry *e = &z.e[i];

        memset( rec, 0, sizeof(rec) );
        put32( rec, 0x02014b50 ); put16( rec + 4, 20 ); put16( rec + 6, 20 ); put16( rec + 8, 0x0800 ); put16( rec + 10, e->method );
        put16( rec + 12, e->time ); put16( rec + 14, e->date );
        put32( rec + 16, e->crc ); put32( rec + 20, e->csize ); put32( rec + 24, e->size );
        put16( rec + 28, (WORD)strlen( e->name ) );
        put32( rec + 38, e->dir ? 0x10 : 0 );
        put32( rec + 42, e->offset );
        zw_write( &z, rec, sizeof(rec) );
        zw_write( &z, e->name, (DWORD)strlen( e->name ) );
    }
    cd_size = z.pos - cd_start;
    memset( end, 0, sizeof(end) );
    put32( end, 0x06054b50 ); put16( end + 8, (WORD)z.n ); put16( end + 10, (WORD)z.n );
    put32( end + 12, cd_size ); put32( end + 16, cd_start );
    zw_write( &z, end, sizeof(end) );

    FlushFileBuffers( z.h );
    CloseHandle( z.h );
    for (i = 0; i < z.n; i++) free( z.e[i].name );
    free( z.e );
    if (!z.ok || !z.n) { DeleteFileW( zip_path ); return FALSE; }
    return TRUE;
}

/* ---- inflate (RFC 1951), the small table-less form ---- */
#define PF_MAXBITS 15
struct pf { const BYTE *in; size_t inlen, incnt; BYTE *out; size_t outlen, outcnt; int bitbuf, bitcnt, err; };
struct pf_huff { short count[PF_MAXBITS + 1]; short symbol[288]; };

static int pf_bits( struct pf *s, int need )
{
    long val = s->bitbuf;

    while (s->bitcnt < need)
    {
        if (s->incnt == s->inlen) { s->err = 1; return 0; }
        val |= (long)s->in[s->incnt++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = (int)(val >> need);
    s->bitcnt -= need;
    return (int)(val & ((1L << need) - 1));
}

static int pf_decode( struct pf *s, const struct pf_huff *h )
{
    int len, code = 0, first = 0, count, index = 0;

    for (len = 1; len <= PF_MAXBITS; len++)
    {
        code |= pf_bits( s, 1 );
        if (s->err) return -10;
        count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count; first += count; first <<= 1; code <<= 1;
    }
    return -10;
}

static int pf_construct( struct pf_huff *h, const short *length, int n )
{
    int symbol, len, left;
    short offs[PF_MAXBITS + 1];

    for (len = 0; len <= PF_MAXBITS; len++) h->count[len] = 0;
    for (symbol = 0; symbol < n; symbol++) h->count[length[symbol]]++;
    if (h->count[0] == n) return 0;
    left = 1;
    for (len = 1; len <= PF_MAXBITS; len++) { left <<= 1; left -= h->count[len]; if (left < 0) return left; }
    offs[1] = 0;
    for (len = 1; len < PF_MAXBITS; len++) offs[len + 1] = offs[len] + h->count[len];
    for (symbol = 0; symbol < n; symbol++) if (length[symbol]) h->symbol[offs[length[symbol]]++] = symbol;
    return left;
}

static int pf_codes( struct pf *s, const struct pf_huff *lc, const struct pf_huff *dc )
{
    static const short lens[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
    static const short lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
    static const short dists[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
    static const short dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
    int symbol, len, dist;

    do
    {
        symbol = pf_decode( s, lc );
        if (symbol < 0) return symbol;
        if (symbol < 256)
        {
            if (s->outcnt == s->outlen) return 1;
            s->out[s->outcnt++] = (BYTE)symbol;
        }
        else if (symbol > 256)
        {
            symbol -= 257;
            if (symbol >= 29) return -10;
            len = lens[symbol] + pf_bits( s, lext[symbol] );
            symbol = pf_decode( s, dc );
            if (symbol < 0 || symbol >= 30) return -10;
            dist = dists[symbol] + pf_bits( s, dext[symbol] );
            if (s->err) return -10;
            if ((size_t)dist > s->outcnt) return -11;
            if (s->outcnt + len > s->outlen) return 1;
            while (len--) { s->out[s->outcnt] = s->out[s->outcnt - dist]; s->outcnt++; }
        }
    } while (symbol != 256);
    return 0;
}

static int pf_block( struct pf *s, int type )
{
    struct pf_huff lc, dc;
    short lengths[320];
    int symbol, nlen, ndist, ncode, index, err;

    if (type == 1)
    {
        for (symbol = 0; symbol < 144; symbol++) lengths[symbol] = 8;
        for (; symbol < 256; symbol++) lengths[symbol] = 9;
        for (; symbol < 280; symbol++) lengths[symbol] = 7;
        for (; symbol < 288; symbol++) lengths[symbol] = 8;
        pf_construct( &lc, lengths, 288 );
        for (symbol = 0; symbol < 30; symbol++) lengths[symbol] = 5;
        pf_construct( &dc, lengths, 30 );
    }
    else
    {
        static const short order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };

        nlen = pf_bits( s, 5 ) + 257; ndist = pf_bits( s, 5 ) + 1; ncode = pf_bits( s, 4 ) + 4;
        if (s->err || nlen > 286 || ndist > 30) return -3;
        for (index = 0; index < ncode; index++) lengths[order[index]] = (short)pf_bits( s, 3 );
        for (; index < 19; index++) lengths[order[index]] = 0;
        if (pf_construct( &lc, lengths, 19 ) != 0) return -4;
        index = 0;
        while (index < nlen + ndist)
        {
            int len = 0, rep;

            symbol = pf_decode( s, &lc );
            if (symbol < 0) return symbol;
            if (symbol < 16) lengths[index++] = (short)symbol;
            else
            {
                if (symbol == 16) { if (!index) return -5; len = lengths[index - 1]; rep = 3 + pf_bits( s, 2 ); }
                else if (symbol == 17) rep = 3 + pf_bits( s, 3 );
                else rep = 11 + pf_bits( s, 7 );
                if (index + rep > nlen + ndist) return -6;
                while (rep--) lengths[index++] = (short)len;
            }
        }
        if (lengths[256] == 0) return -9;
        err = pf_construct( &lc, lengths, nlen );
        if (err && (err < 0 || nlen - lc.count[0] != 1)) return -7;
        err = pf_construct( &dc, lengths + nlen, ndist );
        if (err && (err < 0 || ndist - dc.count[0] != 1)) return -8;
    }
    return pf_codes( s, &lc, &dc );
}

/* 0 = ok */
static int inflate_mem( const BYTE *in, size_t inlen, BYTE *out, size_t outlen )
{
    struct pf s;
    int last, type, err = 0;

    memset( &s, 0, sizeof(s) );
    s.in = in; s.inlen = inlen; s.out = out; s.outlen = outlen;
    do
    {
        last = pf_bits( &s, 1 );
        type = pf_bits( &s, 2 );
        if (s.err) return -1;
        if (type == 0)
        {
            unsigned len;

            s.bitbuf = 0; s.bitcnt = 0;
            if (s.incnt + 4 > s.inlen) return -1;
            len = s.in[s.incnt] | (s.in[s.incnt + 1] << 8);
            if (s.in[s.incnt + 2] != (BYTE)(~len & 0xff) || s.in[s.incnt + 3] != (BYTE)((~len >> 8) & 0xff)) return -2;
            s.incnt += 4;
            if (s.incnt + len > s.inlen || s.outcnt + len > s.outlen) return -1;
            memcpy( s.out + s.outcnt, s.in + s.incnt, len );
            s.incnt += len; s.outcnt += len;
        }
        else if (type == 1 || type == 2) err = pf_block( &s, type );
        else return -1;
        if (err) return err;
    } while (!last);
    return s.outcnt == outlen ? 0 : -1;
}

static void make_dirs( const WCHAR *path )          /* create every folder of a file path */
{
    WCHAR tmp[MAX_PATH];
    WCHAR *p;

    lstrcpynW( tmp, path, MAX_PATH );
    for (p = tmp + 3; *p; p++)
        if (*p == '\\') { *p = 0; CreateDirectoryW( tmp, NULL ); *p = '\\'; }
}

static DWORD rd16( const BYTE *p ) { return p[0] | (p[1] << 8); }
static DWORD rd32( const BYTE *p ) { return rd16( p ) | (rd16( p + 2 ) << 16); }

/* extracts every entry; returns the number of files written, -1 when the archive cannot be read */
static int zip_extract_raw( const WCHAR *zip_path, const WCHAR *dest, int strip )
{
    HANDLE f = CreateFileW( zip_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
    BYTE tail[66000], *cd = NULL;
    DWORD fsize, tail_len, got, i, cd_size = 0, cd_off = 0, entries = 0, pos = 0;
    int eocd = -1, files = 0;

    if (f == INVALID_HANDLE_VALUE) return -1;
    fsize = GetFileSize( f, NULL );
    if (fsize == INVALID_FILE_SIZE || fsize < 22) { CloseHandle( f ); return -1; }
    tail_len = fsize < sizeof(tail) ? fsize : (DWORD)sizeof(tail);
    SetFilePointer( f, (LONG)(fsize - tail_len), NULL, FILE_BEGIN );
    if (!ReadFile( f, tail, tail_len, &got, NULL ) || got != tail_len) { CloseHandle( f ); return -1; }
    for (i = tail_len - 22 + 1; i-- > 0; )
        if (rd32( tail + i ) == 0x06054b50) { eocd = (int)i; break; }
    if (eocd < 0) { CloseHandle( f ); return -1; }
    entries = rd16( tail + eocd + 10 ); cd_size = rd32( tail + eocd + 12 ); cd_off = rd32( tail + eocd + 16 );
    if (cd_off > fsize || cd_size > fsize - cd_off || cd_size < 46 * (entries ? 1 : 0) || cd_size > 64u * 1024 * 1024) { CloseHandle( f ); return -1; }
    if (!(cd = malloc( cd_size ? cd_size : 1 ))) { CloseHandle( f ); return -1; }
    SetFilePointer( f, (LONG)cd_off, NULL, FILE_BEGIN );
    if (!ReadFile( f, cd, cd_size, &got, NULL ) || got != cd_size) { free( cd ); CloseHandle( f ); return -1; }

    for (i = 0; i < entries; i++)
    {
        const BYTE *r = cd + pos;
        WORD flags, method;
        DWORD csize, usize, lho, crc, nlen, xlen, clen, k;
        char nameu[MAX_PATH * 3];
        WCHAR rel[MAX_PATH], out[MAX_PATH];
        BOOL isdir, bad = FALSE;
        BYTE lh[30];
        BYTE *cbuf = NULL, *ubuf = NULL;
        HANDLE o;

        if (pos + 46 > cd_size || rd32( r ) != 0x02014b50) break;
        flags = (WORD)rd16( r + 8 ); method = (WORD)rd16( r + 10 ); crc = rd32( r + 16 );
        csize = rd32( r + 20 ); usize = rd32( r + 24 ); nlen = rd16( r + 28 ); xlen = rd16( r + 30 ); clen = rd16( r + 32 );
        lho = rd32( r + 42 );
        if (pos + 46 + nlen + xlen + clen > cd_size || nlen == 0 || nlen >= sizeof(nameu)) break;
        memcpy( nameu, r + 46, nlen ); nameu[nlen] = 0;
        pos += 46 + nlen + xlen + clen;

        if (!MultiByteToWideChar( (flags & 0x0800) ? CP_UTF8 : CP_OEMCP, 0, nameu, -1, rel, MAX_PATH )) continue;
        for (k = 0; rel[k]; k++) if (rel[k] == '/') rel[k] = '\\';
        isdir = k && rel[k - 1] == '\\';
        if (isdir) rel[k - 1] = 0;
        if (strip)                                                  /* drop the first folder of the path */
        {
            WCHAR *sl = wcschr( rel, '\\' );

            if (!sl || !sl[1]) continue;
            memmove( rel, sl + 1, (lstrlenW( sl + 1 ) + 1) * sizeof(WCHAR) );
        }
        /* never leave the target folder: no drive letters, no "..", no leading backslash */
        if (rel[0] == '\\' || wcschr( rel, ':' ) || wcsstr( rel, L".." )) bad = TRUE;
        if (!lstrcmpiW( rel, L"_gamesave.txt" ) || !lstrcmpiW( rel, L"_container.txt" ) || !lstrcmpiW( rel, L"_winlator_backup.txt" ) || !lstrcmpiW( rel, L"_fmbackup.txt" )) continue;
        if (zip_only_prefix[0])
        {
            size_t pl = lstrlenW( zip_only_prefix );

            if (_wcsnicmp( rel, zip_only_prefix, pl ) || (rel[pl] && rel[pl] != '\\')) continue;
            if (zip_x_skipdos && StrStrIW( rel, L".wine\\dos" )) continue;
        }
        if (bad || lstrlenW( dest ) + lstrlenW( rel ) + 2 >= MAX_PATH) continue;
        path_join( out, dest, rel );

        if (zj)
        {
            if (zj->cancel) break;
            lstrcpynW( zj->item, rel, MAX_PATH );
            zj->done += csize ? csize : 1;
        }
        if (isdir) { make_dirs( out ); CreateDirectoryW( out, NULL ); continue; }
        if ((flags & 1) || (method != 0 && method != 8) || usize > 512u * 1024 * 1024) continue;   /* encrypted / unsupported */

        SetFilePointer( f, (LONG)lho, NULL, FILE_BEGIN );
        if (!ReadFile( f, lh, 30, &got, NULL ) || got != 30 || rd32( lh ) != 0x04034b50) continue;
        SetFilePointer( f, (LONG)(lho + 30 + rd16( lh + 26 ) + rd16( lh + 28 )), NULL, FILE_BEGIN );
        make_dirs( out );
        o = CreateFileW( out, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
        if (o == INVALID_HANDLE_VALUE) continue;

        if (method == 0)
        {
            BYTE *buf = malloc( 65536 );
            DWORD left = csize, w;

            while (buf && left && ReadFile( f, buf, left < 65536 ? left : 65536, &got, NULL ) && got)
            {
                if (!WriteFile( o, buf, got, &w, NULL ) || w != got) break;
                left -= got;
            }
            free( buf );
            CloseHandle( o );
            if (left) { DeleteFileW( out ); continue; }
            files++;
            continue;
        }
        cbuf = malloc( csize ? csize : 1 );
        ubuf = malloc( usize ? usize : 1 );
        if (cbuf && ubuf && ReadFile( f, cbuf, csize, &got, NULL ) && got == csize &&
            inflate_mem( cbuf, csize, ubuf, usize ) == 0 && crc32_update( 0, ubuf, usize ) == crc)
        {
            DWORD w = 0;

            if (usize == 0 || (WriteFile( o, ubuf, usize, &w, NULL ) && w == usize)) { CloseHandle( o ); files++; free( cbuf ); free( ubuf ); continue; }
        }
        CloseHandle( o );
        DeleteFileW( out );
        free( cbuf ); free( ubuf );
    }
    free( cd );
    CloseHandle( f );
    return files;
}

/* ---- archive jobs: run in a worker thread (shown in the notification panel); one archive at a time touches the
 *      zip settings above, other jobs (copy / move) keep running next to it ---- */
struct zjob_arg
{
    BOOL create, ok;
    int n, strip, reln;
    WCHAR zip[MAX_PATH], dest[MAX_PATH], skip[40], only[300];
    WCHAR *list;
    const char *man_name, *man_text;
    BOOL level, skipdos;
    const WCHAR *rel[24];
    struct fmjob *job;
};
static CRITICAL_SECTION zip_cs;
static BOOL zip_cs_ready;

static DWORD WINAPI zip_worker( LPVOID arg )
{
    struct zjob_arg *a = arg;
    int i;

    lstrcpynW( a->job->item, L"Waiting for the other archive job...", MAX_PATH );
    EnterCriticalSection( &zip_cs );
    zip_manifest_name = a->man_name; zip_manifest_text = a->man_text; zip_level = a->level;
    lstrcpyW( zip_skip, a->skip ); lstrcpyW( zip_only_prefix, a->only ); zip_x_skipdos = a->skipdos;
    zip_rel_n = a->reln;
    for (i = 0; i < 24; i++) zip_rel_list[i] = a->rel[i];
    zj = a->job;
    a->job->item[0] = 0;
    if (a->create)
    {
        const WCHAR *p;

        for (p = a->list; *p; p += lstrlenW( p ) + 1) a->job->total += xf_tree_size( p );
        a->ok = zip_create_raw( a->zip, a->list );
    }
    else
    {
        WIN32_FILE_ATTRIBUTE_DATA d;

        if (GetFileAttributesExW( a->zip, GetFileExInfoStandard, &d )) a->job->total = d.nFileSizeLow ? d.nFileSizeLow : 1;
        a->n = zip_extract_raw( a->zip, a->dest, a->strip );
    }
    zj = NULL;
    LeaveCriticalSection( &zip_cs );
    job_end( a->job );
    return 0;
}

static void zip_job_title( BOOL create, const WCHAR *zip, WCHAR *out, int len )
{
    const WCHAR *ext = PathFindExtensionW( zip );
    BOOL bk = !lstrcmpiW( ext, L".gs" ) || !lstrcmpiW( ext, L".wcb" ) || !lstrcmpiW( ext, L".wr" ) || !lstrcmpiW( ext, L".fmb" ) || !lstrcmpiW( ext, L".eb" );

    wsprintfW( out, L"%s %s", create ? (bk ? L"Backing up to" : L"Compressing to") : (bk ? L"Restoring" : L"Extracting"), PathFindFileNameW( zip ) );
    (void)len;
}

static BOOL zip_job_run( struct zjob_arg *a )
{
    WCHAR title[96];
    HANDLE th;
    int i;

    if (!zip_cs_ready) { InitializeCriticalSection( &zip_cs ); zip_cs_ready = TRUE; }
    a->man_name = zip_manifest_name; a->man_text = zip_manifest_text; a->level = zip_level;
    lstrcpynW( a->skip, zip_skip, ARRAY_SIZE(a->skip) ); lstrcpynW( a->only, zip_only_prefix, ARRAY_SIZE(a->only) );
    a->skipdos = zip_x_skipdos; a->reln = zip_rel_n;
    for (i = 0; i < 24; i++) a->rel[i] = zip_rel_list[i];
    zip_job_title( a->create, a->zip, title, ARRAY_SIZE(title) );
    a->job = job_new( title );
    if (a->job)
    {
        job_panel_show();
        th = CreateThread( NULL, 0, zip_worker, a, 0, NULL );
        if (th)
        {
            job_wait( th, a->job );
            CloseHandle( th );
            return TRUE;
        }
        job_end( a->job );
    }
    /* no free job slot: do it right here */
    if (a->create) a->ok = zip_create_raw( a->zip, a->list ); else a->n = zip_extract_raw( a->zip, a->dest, a->strip );
    return TRUE;
}

static BOOL zip_create( const WCHAR *zip_path, const WCHAR *list )
{
    struct zjob_arg *a = calloc( 1, sizeof(*a) );
    const WCHAR *p;
    size_t len = 0;
    BOOL ok;

    if (!a) return zip_create_raw( zip_path, list );
    for (p = list; *p; p += lstrlenW( p ) + 1) len += lstrlenW( p ) + 1;
    if (!(a->list = malloc( (len + 2) * sizeof(WCHAR) ))) { free( a ); return zip_create_raw( zip_path, list ); }
    memcpy( a->list, list, (len + 1) * sizeof(WCHAR) );
    a->list[len] = 0;
    a->create = TRUE;
    lstrcpynW( a->zip, zip_path, MAX_PATH );
    zip_job_run( a );
    ok = a->ok;
    free( a->list ); free( a );
    return ok;
}

static int zip_extract( const WCHAR *zip_path, const WCHAR *dest, int strip )
{
    struct zjob_arg *a = calloc( 1, sizeof(*a) );
    int n;

    if (!a) return zip_extract_raw( zip_path, dest, strip );
    lstrcpynW( a->zip, zip_path, MAX_PATH ); lstrcpynW( a->dest, dest, MAX_PATH );
    a->strip = strip;
    zip_job_run( a );
    n = a->n;
    free( a );
    return n;
}

static BOOL selected_is_zip( void )
{
    int i = next_selected( -1 );
    WCHAR path[MAX_PATH];

    if (i < 0 || i >= n_order || !selected_path( i, path )) return FALSE;
    if (items[order[i]].attr & FILE_ATTRIBUTE_DIRECTORY) return FALSE;
    return !lstrcmpiW( PathFindExtensionW( path ), L".zip" );
}

static void do_zip( void )
{
    WCHAR *list = selected_list( NULL ), base[MAX_PATH], name[MAX_PATH], full[MAX_PATH];
    int n = 0, i = next_selected( -1 );

    if (!list || !cur_path[0]) { free( list ); return; }
    for (const WCHAR *p = list; *p; p += lstrlenW( p ) + 1) n++;
    if (n == 1 && i >= 0)
    {
        lstrcpyW( base, items[order[i]].name );
        if (!(items[order[i]].attr & FILE_ATTRIBUTE_DIRECTORY)) PathRemoveExtensionW( base );
    }
    else lstrcpyW( base, PathFindFileNameW( cur_path ) );
    if (!base[0]) lstrcpyW( base, L"Archive" );
    unique_name( cur_path, base, L".zip", name );
    path_join( full, cur_path, name );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    if (zip_create( full, list ))
    {
        undo_create( full );
        reload_folder( FALSE );
        select_by_name( name );
    }
    else report_failure( L"Compressing", GetLastError() );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
    free( list );
}

static void do_unzip( void )
{
    WCHAR zip[MAX_PATH], base[MAX_PATH], name[MAX_PATH], dest[MAX_PATH];
    int i = next_selected( -1 ), n;

    if (i < 0 || !selected_path( i, zip )) return;
    lstrcpyW( base, PathFindFileNameW( zip ) );
    PathRemoveExtensionW( base );
    unique_name( cur_path, base, L"", name );
    path_join( dest, cur_path, name );
    if (!CreateDirectoryW( dest, NULL )) { report_failure( L"Creating the folder", GetLastError() ); return; }
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    n = zip_extract( zip, dest, 0 );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
    if (n < 0)
    {
        RemoveDirectoryW( dest );
        MessageBoxW( main_wnd, L"This ZIP file cannot be read.", L"Extract", MB_OK | MB_ICONWARNING );
        return;
    }
    undo_create( dest );
    reload_folder( FALSE );
    select_by_name( name );
    wsprintfW( status_text, L"%d file%s extracted", n, n == 1 ? L"" : L"s" );
    InvalidateRect( main_wnd, &r_status, FALSE );
}

/* ------------------------------------------------------------------ */
/* Undo (Ctrl+Z): rename, new item, move / copy                         */
/* ------------------------------------------------------------------ */
enum { UNDO_RENAME = 1, UNDO_CREATE, UNDO_MOVE, UNDO_COPY, UNDO_BATCH, UNDO_RESTORE };
struct undo_rec { int kind; WCHAR a[MAX_PATH], b[MAX_PATH]; WCHAR *list; };
#define MAX_UNDO 16
static struct undo_rec undo_stack[MAX_UNDO];

static struct undo_rec *undo_new( int kind )
{
    if (undo_count == MAX_UNDO)
    {
        free( undo_stack[0].list );
        memmove( undo_stack, undo_stack + 1, (MAX_UNDO - 1) * sizeof(undo_stack[0]) );
        undo_count--;
    }
    memset( &undo_stack[undo_count], 0, sizeof(undo_stack[0]) );
    undo_stack[undo_count].kind = kind;
    return &undo_stack[undo_count++];
}

static void undo_rename( const WCHAR *new_path, const WCHAR *old_path )
{
    struct undo_rec *u = undo_new( UNDO_RENAME );
    lstrcpynW( u->a, new_path, MAX_PATH ); lstrcpynW( u->b, old_path, MAX_PATH );
}

static void undo_create( const WCHAR *path )
{
    struct undo_rec *u = undo_new( UNDO_CREATE );
    lstrcpynW( u->a, path, MAX_PATH );
}

/* the undo only knows the result when no name had to be changed: every <dest>\<name> must be new */
static BOOL transfer_clean( const WCHAR *list, const WCHAR *dest )
{
    const WCHAR *p;
    WCHAR d[MAX_PATH];

    for (p = list; *p; p += lstrlenW( p ) + 1)
    {
        path_join( d, dest, PathFindFileNameW( p ) );
        if (GetFileAttributesW( d ) != INVALID_FILE_ATTRIBUTES) return FALSE;
    }
    return TRUE;
}

static void undo_transfer( BOOL move, const WCHAR *list, const WCHAR *dest )
{
    struct undo_rec *u;
    WCHAR d[MAX_PATH], src_dir[MAX_PATH];
    size_t total = 2, off = 0;
    const WCHAR *p;

    if (!*list) return;
    for (p = list; *p; p += lstrlenW( p ) + 1) total += lstrlenW( dest ) + lstrlenW( PathFindFileNameW( p ) ) + 2;
    u = undo_new( move ? UNDO_MOVE : UNDO_COPY );
    if (!(u->list = calloc( total, sizeof(WCHAR) ))) { undo_count--; return; }
    for (p = list; *p; p += lstrlenW( p ) + 1)
    {
        path_join( d, dest, PathFindFileNameW( p ) );
        lstrcpyW( u->list + off, d );
        off += lstrlenW( d ) + 1;
    }
    lstrcpyW( src_dir, list );
    PathRemoveFileSpecW( src_dir );
    lstrcpynW( u->b, src_dir, MAX_PATH );
}

static void do_undo( void )
{
    struct undo_rec u;

    if (undo_count <= 0) return;
    u = undo_stack[--undo_count];
    switch (u.kind)
    {
    case UNDO_RENAME:
        if (!MoveFileW( u.a, u.b )) report_failure( L"Undo", GetLastError() );
        break;
    case UNDO_CREATE:
    {
        WCHAR from[MAX_PATH + 2];

        memset( from, 0, sizeof(from) );
        lstrcpynW( from, u.a, MAX_PATH );
        shell_op( FO_DELETE, from, NULL, FOF_ALLOWUNDO, L"Undo" );
        break;
    }
    case UNDO_MOVE:
    {
        WCHAR to[MAX_PATH + 2];

        memset( to, 0, sizeof(to) );
        lstrcpynW( to, u.b, MAX_PATH );
        shell_op( FO_MOVE, u.list, to, FOF_ALLOWUNDO, L"Undo" );
        break;
    }
    case UNDO_COPY:
        shell_op( FO_DELETE, u.list, NULL, FOF_ALLOWUNDO, L"Undo" );
        break;
    case UNDO_BATCH:
    {
        int n = 0, k = 0;
        const WCHAR *p;
        WCHAR (*now)[MAX_PATH], (*before)[MAX_PATH];

        for (p = u.list; *p; p += lstrlenW( p ) + 1) n++;
        n /= 2;
        now = calloc( n ? n : 1, sizeof(*now) ); before = calloc( n ? n : 1, sizeof(*before) );
        if (now && before)
        {
            for (p = u.list; *p && k < n; k++)
            {
                lstrcpynW( now[k], p, MAX_PATH ); p += lstrlenW( p ) + 1;
                lstrcpynW( before[k], p, MAX_PATH ); p += lstrlenW( p ) + 1;
            }
            if (!rename_set( now, before, n )) report_failure( L"Undo", GetLastError() );
        }
        free( now ); free( before );
        break;
    }
    case UNDO_RESTORE:
    {
        WCHAR from[MAX_PATH + 2];

        memset( from, 0, sizeof(from) );
        lstrcpynW( from, u.a, MAX_PATH );
        shell_op( FO_DELETE, from, NULL, FOF_ALLOWUNDO, L"Undo" );
        if (!MoveFileW( u.b, u.a )) report_failure( L"Undo", GetLastError() );
        break;
    }
    }
    free( u.list );
    reload_folder( TRUE );
}

/* ------------------------------------------------------------------ */
/* drag and drop of the selected items onto a folder (move; Ctrl = copy) */
/* ------------------------------------------------------------------ */
static BOOL dnd_active, dnd_valid;
static WCHAR dnd_target[MAX_PATH];

static void dnd_clear_hilite( void )
{
    SendMessageW( tree_wnd, TVM_SELECTITEM, TVGN_DROPHILITE, 0 );
}


/* ---- real drag-out: when the pointer leaves the window the drag becomes an
        OLE drag (CF_HDROP) so Chrome, WhatsApp, other folders... can take it ---- */
static HRESULT WINAPI ds_qi( IDropSource *This, REFIID riid, void **obj )
{
    if (IsEqualIID( riid, &IID_IUnknown ) || IsEqualIID( riid, &IID_IDropSource )) { *obj = This; return S_OK; }
    *obj = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI ds_addref( IDropSource *This ) { return 2; }
static ULONG WINAPI ds_release( IDropSource *This ) { return 1; }
static HRESULT WINAPI ds_query( IDropSource *This, BOOL esc, DWORD keys )
{
    if (esc) return DRAGDROP_S_CANCEL;
    if (!(keys & MK_LBUTTON)) return DRAGDROP_S_DROP;
    return S_OK;
}
static HRESULT WINAPI ds_feedback( IDropSource *This, DWORD effect ) { return DRAGDROP_S_USEDEFAULTCURSORS; }
static const IDropSourceVtbl ds_vtbl = { ds_qi, ds_addref, ds_release, ds_query, ds_feedback };

static void dnd_ole_start( void )
{
    WCHAR *list = selected_list( NULL ), *p;
    LPITEMIDLIST parent = NULL, abs[256];
    LPCITEMIDLIST child[256];
    IDataObject *dobj = NULL;
    IDropSource src;
    DWORD eff = 0;
    UINT n = 0, i;

    dnd_active = FALSE; dnd_valid = FALSE;
    ReleaseCapture();
    dnd_clear_hilite();
    if (!list) return;
    src.lpVtbl = &ds_vtbl;
    OleInitialize( NULL );
    for (p = list; *p && n < 256; p += lstrlenW( p ) + 1)
    {
        if (FAILED( SHParseDisplayName( p, NULL, &abs[n], 0, NULL ) )) continue;
        child[n] = ILFindLastID( abs[n] );
        if (!parent)
        {
            parent = ILClone( abs[n] );
            ILRemoveLastID( parent );
        }
        n++;
    }
    if (n && parent)
    {
        IShellFolder *desk = NULL, *sf = NULL;

        if (SUCCEEDED( SHGetDesktopFolder( &desk ) ))
        {
            if (SUCCEEDED( IShellFolder_BindToObject( desk, parent, NULL, &IID_IShellFolder, (void **)&sf ) ))
            {
                if (FAILED( IShellFolder_GetUIObjectOf( sf, main_wnd, n, child, &IID_IDataObject, NULL, (void **)&dobj ) )) dobj = NULL;
                IShellFolder_Release( sf );
            }
            IShellFolder_Release( desk );
        }
    }
    if (dobj)
    {
        DoDragDrop( dobj, &src, DROPEFFECT_COPY | DROPEFFECT_MOVE, &eff );
        IDataObject_Release( dobj );
    }
    for (i = 0; i < n; i++) ILFree( abs[i] );
    if (parent) ILFree( parent );
    free( list );
    reload_folder( TRUE );
}

static void dnd_update( POINT screen )
{
    HWND under = WindowFromPoint( screen );
    POINT cl = screen;

    dnd_valid = FALSE;
    dnd_target[0] = 0;
    if (under == tree_wnd)
    {
        TVHITTESTINFO hi;

        ScreenToClient( tree_wnd, &cl );
        hi.pt = cl;
        if (SendMessageW( tree_wnd, TVM_HITTEST, 0, (LPARAM)&hi ) && hi.hItem)
        {
            struct tnode *n = tree_node( hi.hItem );

            if (n && n->kind >= 2 && n->kind < 5 && n->path[0]) { lstrcpyW( dnd_target, n->path ); dnd_valid = TRUE; }
            SendMessageW( tree_wnd, TVM_SELECTITEM, TVGN_DROPHILITE, dnd_valid ? (LPARAM)hi.hItem : 0 );
            if (dnd_valid) goto done;
        }
    }
    else if (under == list_wnd)
    {
        LVHITTESTINFO hi;

        ScreenToClient( list_wnd, &cl );
        hi.pt = cl;
        SendMessageW( list_wnd, LVM_HITTEST, 0, (LPARAM)&hi );
        if (hi.iItem >= 0 && hi.iItem < n_order && (items[order[hi.iItem]].attr & FILE_ATTRIBUTE_DIRECTORY) &&
            !((UINT)SendMessageW( list_wnd, LVM_GETITEMSTATE, hi.iItem, LVIS_SELECTED ) & LVIS_SELECTED))
        {
            selected_path( hi.iItem, dnd_target );
            dnd_valid = TRUE;
        }
    }
    else if (under == main_wnd)
    {
        int c;

        ScreenToClient( main_wnd, &cl );
        c = hit_crumb( cl.x, cl.y );
        if (c > 0 && crumbs[c].path[0]) { lstrcpyW( dnd_target, crumbs[c].path ); dnd_valid = TRUE; }
    }
    dnd_clear_hilite();
done:
    if (dnd_valid && !lstrcmpiW( dnd_target, cur_path )) dnd_valid = FALSE;
}

static void dnd_finish( BOOL drop )
{
    BOOL copy = GetKeyState( VK_CONTROL ) < 0;

    if (!dnd_active) return;
    if (!copy && GetKeyState( VK_SHIFT ) >= 0 && dnd_target[0] && towupper( dnd_target[0] ) != towupper( cur_path[0] )) copy = TRUE;   /* other drive: copy */
    dnd_active = FALSE;
    ReleaseCapture();
    dnd_clear_hilite();
    if (drop && dnd_valid && dnd_target[0]) transfer_to( !copy, dnd_target );
    dnd_valid = FALSE;
}

/* ------------------------------------------------------------------ */
/* tabs                                                                  */
/* ------------------------------------------------------------------ */
static void layout_tabs( void )
{
    int i, x = r_tabbar.left + S(4), per;

    per = n_tabs ? (r_tabbar.right - r_tabbar.left - S(44)) / n_tabs : S(180);
    per = max( S(90), min( S(190), per ) );
    for (i = 0; i < n_tabs; i++)
    {
        SetRect( &tab_item_rc[i], x, r_tabbar.top + S(3), x + per, r_tabbar.bottom );
        SetRect( &tab_close_rc[i], x + per - S(22), r_tabbar.top + S(8), x + per - S(6), r_tabbar.top + S(24) );
        x += per + 1;
    }
    SetRect( &r_newtab, x + S(2), r_tabbar.top + S(5), x + S(26), r_tabbar.bottom - S(3) );
}

static void tab_title( int i, WCHAR *out, int len )
{
    const WCHAR *path = i == cur_tabi ? cur_path : tabs[i].path;
    const WCHAR *nm;

    if (!path[0]) { lstrcpynW( out, L"This PC", len ); return; }
    nm = PathFindFileNameW( path );
    lstrcpynW( out, (nm && nm[0] && !is_root_path( path )) ? nm : path, len );
}

static void paint_tabbar( HDC dc )
{
    RECT ln = r_tabbar;
    int i;

    fill( dc, &r_tabbar, C_RIBBON );
    ln.top = ln.bottom - 1;
    fill( dc, &ln, C_RIBBON_LN );
    for (i = 0; i < n_tabs; i++)
    {
        RECT t = tab_item_rc[i], tr;
        WCHAR title[64];
        BOOL sel = i == cur_tabi;

        if (sel)
        {
            RECT top = t;

            fill( dc, &t, C_WHITE );
            top.bottom = top.top + 2;
            fill( dc, &top, C_ACCENT );
        }
        else if (hot_tab == i) fill( dc, &t, C_HOVER );
        tab_title( i, title, ARRAY_SIZE(title) );
        tr = t; tr.left += S(10); tr.right -= (n_tabs > 1 ? S(26) : S(8));
        text_out( dc, title, &tr, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS, sel ? C_TEXT : C_GRAY, font_ui );
        if (n_tabs > 1 && (sel || hot_tab == i))
            draw_cmd_icon( dc, I_CLOSE, tab_close_rc[i].left + S(3), tab_close_rc[i].top + S(3), S(10), TRUE );
    }
    if (n_tabs < MAX_TABS)
    {
        HPEN p = CreatePen( PS_SOLID, 2, C_GRAY ), o = SelectObject( dc, p );
        int cx = (r_newtab.left + r_newtab.right) / 2, cy = (r_newtab.top + r_newtab.bottom) / 2, k = S(5);

        if (hot_tab == 1000) fill( dc, &r_newtab, C_HOVER );
        line( dc, cx - k, cy, cx + k + 1, cy );
        line( dc, cx, cy - k, cx, cy + k + 1 );
        SelectObject( dc, o ); DeleteObject( p );
    }
}

static void tab_store( void )
{
    struct fm_tab *t;

    if (!n_tabs || cur_tabi >= n_tabs) return;
    t = &tabs[cur_tabi];
    lstrcpyW( t->path, cur_path );
    if (!t->hist) t->hist = malloc( MAX_HIST * sizeof(*t->hist) );
    if (t->hist)
    {
        memcpy( t->hist, history, hist_count * sizeof(history[0]) );
        t->hcount = hist_count;
        t->hpos = hist_pos;
    }
}

static void tab_load( int i )
{
    struct fm_tab *t = &tabs[i];

    cur_tabi = i;
    if (t->hist && t->hcount > 0)
    {
        memcpy( history, t->hist, t->hcount * sizeof(history[0]) );
        hist_count = t->hcount;
        hist_pos = min( t->hpos, hist_count - 1 );
    }
    else { hist_count = 0; hist_pos = 0; }
    navigate( t->path, hist_count == 0 );
    layout_tabs();
    InvalidateRect( main_wnd, &r_tabbar, FALSE );
}

static void tab_note_path( void )
{
    if (n_tabs && cur_tabi < n_tabs) lstrcpyW( tabs[cur_tabi].path, cur_path );
    InvalidateRect( main_wnd, &r_tabbar, FALSE );
}

static void tab_new( const WCHAR *path )
{
    int idx;

    if (n_tabs >= MAX_TABS) return;
    if (n_tabs) tab_store();
    idx = n_tabs++;
    memset( &tabs[idx], 0, sizeof(tabs[idx]) );
    lstrcpynW( tabs[idx].path, path ? path : L"", MAX_PATH );
    tab_load( idx );
}

static void tab_switch( int i )
{
    if (i < 0 || i >= n_tabs || i == cur_tabi) return;
    tab_store();
    tab_load( i );
}

static void tab_close( int i )
{
    if (n_tabs <= 1 || i < 0 || i >= n_tabs) return;
    free( tabs[i].hist );
    memmove( &tabs[i], &tabs[i + 1], (n_tabs - i - 1) * sizeof(tabs[0]) );
    n_tabs--;
    memset( &tabs[n_tabs], 0, sizeof(tabs[0]) );
    if (i < cur_tabi) cur_tabi--;
    else if (i == cur_tabi) { cur_tabi = min( i, n_tabs - 1 ); tab_load( cur_tabi ); }
    layout_tabs();
    InvalidateRect( main_wnd, &r_tabbar, FALSE );
}

static int hit_tab( int x, int y, BOOL *close )
{
    POINT pt = { x, y };
    int i;

    *close = FALSE;
    if (!PtInRect( &r_tabbar, pt )) return -1;
    if (n_tabs < MAX_TABS && PtInRect( &r_newtab, pt )) return 1000;
    for (i = 0; i < n_tabs; i++)
        if (PtInRect( &tab_item_rc[i], pt ))
        {
            *close = n_tabs > 1 && PtInRect( &tab_close_rc[i], pt );
            return i;
        }
    return -1;
}

static void reg_set_str( const WCHAR *name, const WCHAR *v )
{
    HKEY k;

    if (RegCreateKeyExW( HKEY_CURRENT_USER, FM_KEY, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL )) return;
    RegSetValueExW( k, name, 0, REG_SZ, (const BYTE *)v, (lstrlenW( v ) + 1) * sizeof(WCHAR) );
    RegCloseKey( k );
}

static BOOL reg_get_str( const WCHAR *name, WCHAR *out, DWORD len )
{
    HKEY k;
    DWORD type, size = len * sizeof(WCHAR);
    BOOL ok = FALSE;

    if (RegOpenKeyExW( HKEY_CURRENT_USER, FM_KEY, 0, KEY_READ, &k )) return FALSE;
    if (!RegQueryValueExW( k, name, NULL, &type, (BYTE *)out, &size ) && type == REG_SZ) { out[len - 1] = 0; ok = TRUE; }
    RegCloseKey( k );
    return ok;
}

/* the open tabs are remembered and come back at the next start */
static void save_session( void )
{
    int i;

    if (!n_tabs) return;
    tab_store();
    reg_set( L"TabCount", n_tabs );
    reg_set( L"TabActive", cur_tabi );
    for (i = 0; i < n_tabs; i++)
    {
        WCHAR name[16];

        wsprintfW( name, L"Tab%d", i );
        reg_set_str( name, tabs[i].path[0] ? tabs[i].path : L"|PC" );
    }
}

static int restore_session( void )
{
    int n = (int)reg_get( L"TabCount", 0 ), i, active = (int)reg_get( L"TabActive", 0 );

    if (n < 1 || n > MAX_TABS) return 0;
    for (i = 0; i < n; i++)
    {
        WCHAR name[16], path[MAX_PATH];

        wsprintfW( name, L"Tab%d", i );
        if (!reg_get_str( name, path, MAX_PATH )) continue;
        if (!lstrcmpW( path, L"|PC" )) path[0] = 0;
        else if (GetFileAttributesW( path ) == INVALID_FILE_ATTRIBUTES) continue;
        memset( &tabs[n_tabs], 0, sizeof(tabs[0]) );
        lstrcpyW( tabs[n_tabs].path, path );
        if (i == active) cur_tabi = n_tabs;
        n_tabs++;
    }
    if (!n_tabs) return 0;
    if (cur_tabi >= n_tabs) cur_tabi = 0;
    tab_load( cur_tabi );
    return n_tabs;
}

static void recent_visit( const WCHAR *path )
{
    WCHAR first[MAX_PATH];
    WCHAR (*list)[MAX_PATH];

    if (!path[0] || is_root_path( path )) return;
    list = malloc( sizeof(*list) );
    first[0] = 0;
    if (list) { if (fm_mru_load( L"Visit", list, 1 )) lstrcpyW( first, list[0] ); free( list ); }
    if (!lstrcmpiW( first, path )) return;
    fm_mru_add( L"Visit", path, 12 );
    fill_recent();
}

/* ------------------------------------------------------------------ */
/* small helpers: selected extension, archivers                          */
/* ------------------------------------------------------------------ */
static BOOL selected_ext_is( const WCHAR *ext )
{
    int i = next_selected( -1 );
    WCHAR path[MAX_PATH];

    if (i < 0 || sel_count != 1 || i >= n_order || !selected_path( i, path )) return FALSE;
    if (items[order[i]].attr & FILE_ATTRIBUTE_DIRECTORY) return FALSE;
    return !lstrcmpiW( PathFindExtensionW( path ), ext );
}

static BOOL find_archiver( BOOL sevenzip, WCHAR *out )
{
    static WCHAR found[2][MAX_PATH];
    static int state[2];                       /* 0 unknown, 1 found, 2 missing */
    static const WCHAR *const z7[] = { L"Z:\\opt\\apps\\7-Zip\\7zFM.exe", L"C:\\Program Files\\7-Zip\\7zFM.exe", L"C:\\Program Files (x86)\\7-Zip\\7zFM.exe", NULL };
    static const WCHAR *const rar[] = { L"C:\\Program Files\\WinRAR\\WinRAR.exe", L"C:\\Program Files (x86)\\WinRAR\\WinRAR.exe", L"Z:\\opt\\apps\\WinRAR\\WinRAR.exe", NULL };
    int k = sevenzip ? 0 : 1, i;
    const WCHAR *const *cand = sevenzip ? z7 : rar;

    if (!state[k])
    {
        state[k] = 2;
        for (i = 0; cand[i]; i++)
            if (GetFileAttributesW( cand[i] ) != INVALID_FILE_ATTRIBUTES) { lstrcpyW( found[k], cand[i] ); state[k] = 1; break; }
    }
    if (state[k] == 1 && out) lstrcpyW( out, found[k] );
    return state[k] == 1;
}

static void open_with_archiver( BOOL sevenzip )
{
    WCHAR exe[MAX_PATH], path[MAX_PATH + 4], args[MAX_PATH + 4];
    int i = next_selected( -1 );

    if (!find_archiver( sevenzip, exe ) || i < 0 || !selected_path( i, path )) return;
    wsprintfW( args, L"\"%s\"", path );
    ShellExecuteW( main_wnd, L"open", exe, args, cur_path, SW_SHOWNORMAL );
}

/* ------------------------------------------------------------------ */
/* modal helper for the small windows below                               */
/* ------------------------------------------------------------------ */
/* Tab / Enter / Esc go through the dialog manager, everything else (letters, Backspace, arrows,
 * Delete...) is delivered straight to the control, so text boxes always get what is typed */
static void modal_dispatch( HWND wnd, MSG *m )
{
    if (m->message == WM_KEYDOWN || m->message == WM_SYSKEYDOWN)
    {
        BOOL multi = FALSE;

        if (m->wParam == VK_RETURN) multi = (GetWindowLongW( m->hwnd, GWL_STYLE ) & ES_MULTILINE) && GetWindowLongW( m->hwnd, GWL_STYLE ) & WS_CHILD &&
                                            (SendMessageW( m->hwnd, WM_GETDLGCODE, 0, 0 ) & DLGC_HASSETSEL);
        if ((m->wParam == VK_TAB || m->wParam == VK_RETURN || m->wParam == VK_ESCAPE) && !multi && IsDialogMessageW( wnd, m )) return;
    }
    TranslateMessage( m );
    DispatchMessageW( m );
}

/* SetForegroundWindow alone can be refused; borrowing the foreground thread's input state makes
 * the window really active, which is what lets its text boxes receive the keyboard */
static void fm_force_fg( HWND hwnd )
{
    DWORD me = GetCurrentThreadId(), other = GetWindowThreadProcessId( GetForegroundWindow(), NULL );
    BOOL attached = other && other != me && AttachThreadInput( me, other, TRUE );

    SetForegroundWindow( hwnd );
    BringWindowToTop( hwnd );
    SetActiveWindow( hwnd );
    if (attached) AttachThreadInput( me, other, FALSE );
}

static void run_modal( HWND wnd, HWND owner, const BOOL *done )
{
    MSG m;
    HWND first;

    style_buttons( wnd );
    EnableWindow( owner, FALSE );
    ShowWindow( wnd, SW_SHOW );
    fm_force_fg( wnd );
    first = GetNextDlgTabItem( wnd, NULL, FALSE );
    if (first && !IsChild( wnd, GetFocus() )) SetFocus( first );
    while (!*done && GetMessageW( &m, NULL, 0, 0 ) > 0)
        modal_dispatch( wnd, &m );
    EnableWindow( owner, TRUE );
    SetForegroundWindow( owner );
}

/* two-phase rename of a set of files (so names may swap); everything is undone when one step fails */
static BOOL rename_set( WCHAR (*from)[MAX_PATH], WCHAR (*to)[MAX_PATH], int n )
{
    WCHAR (*tmp)[MAX_PATH] = malloc( (n ? n : 1) * sizeof(*tmp) );
    int i, done1 = 0, done2 = 0;
    BOOL ok = TRUE;

    if (!tmp) return FALSE;
    for (i = 0; i < n && ok; i++)
    {
        wsprintfW( tmp[i], L"%s.fa%d.tmp", from[i], i );
        if (!MoveFileW( from[i], tmp[i] )) ok = FALSE; else done1++;
    }
    for (i = 0; i < n && ok; i++)
        if (!MoveFileW( tmp[i], to[i] )) ok = FALSE; else done2++;
    if (!ok)
    {
        for (i = done2 - 1; i >= 0; i--) MoveFileW( to[i], tmp[i] );
        for (i = done1 - 1; i >= 0; i--) MoveFileW( tmp[i], from[i] );
    }
    free( tmp );
    return ok;
}

/* ------------------------------------------------------------------ */
/* batch rename                                                          */
/* ------------------------------------------------------------------ */
#define BR_PATTERN 601
#define BR_FIND    602
#define BR_REPL    603
#define BR_START   604
#define BR_DIGITS  605
#define BR_CASE    606
#define BR_LIST    607
#define BR_INFO    608

static struct
{
    HWND wnd, pattern, find, repl, start, digits, casebox, list, info, ok;
    WCHAR (*old)[MAX_PATH], (*neu)[MAX_PATH];
    BOOL *dir;
    int n;
    BOOL done, accepted;
} br;

static void br_compute_name( int idx, WCHAR *out )
{
    WCHAR pat[MAX_PATH], find[MAX_PATH], rep[MAX_PATH], numtxt[24], base[MAX_PATH], ext[MAX_PATH], tmp[2 * MAX_PATH];
    const WCHAR *name = PathFindFileNameW( br.old[idx] ), *dot;
    int start, digits, mode, i, len = 0;
    SYSTEMTIME st;
    BOOL has_ext_token = FALSE;
    WCHAR *p;

    GetWindowTextW( br.pattern, pat, MAX_PATH );
    GetWindowTextW( br.find, find, MAX_PATH );
    GetWindowTextW( br.repl, rep, MAX_PATH );
    GetWindowTextW( br.start, numtxt, ARRAY_SIZE(numtxt) );
    start = max( 0, StrToIntW( numtxt ) );
    GetWindowTextW( br.digits, numtxt, ARRAY_SIZE(numtxt) );
    digits = max( 1, min( 8, StrToIntW( numtxt ) ) );
    mode = (int)SendMessageW( br.casebox, CB_GETCURSEL, 0, 0 );
    GetLocalTime( &st );

    lstrcpynW( base, name, MAX_PATH );
    ext[0] = 0;
    if (!br.dir[idx] && (dot = wcsrchr( base, '.' )) && dot != base) { lstrcpynW( ext, dot + 1, MAX_PATH ); *(WCHAR *)dot = 0; }

    tmp[0] = 0;
    for (i = 0; pat[i] && len < MAX_PATH - 8; i++)
    {
        if (pat[i] == '[' && pat[i + 1] && pat[i + 2] == ']')
        {
            WCHAR t = pat[i + 1];

            if (t == 'N' || t == 'n') { lstrcatW( tmp, base ); i += 2; }
            else if (t == 'E' || t == 'e') { lstrcatW( tmp, ext ); has_ext_token = TRUE; i += 2; }
            else if (t == 'C' || t == 'c')
            {
                WCHAR fmt[12];

                wsprintfW( fmt, L"%%0%dd", digits );
                wsprintfW( numtxt, fmt, start + idx );
                lstrcatW( tmp, numtxt );
                i += 2;
            }
            else if (t == 'D' || t == 'd') { wsprintfW( numtxt, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay ); lstrcatW( tmp, numtxt ); i += 2; }
            else { len = lstrlenW( tmp ); tmp[len] = pat[i]; tmp[len + 1] = 0; }
        }
        else { len = lstrlenW( tmp ); tmp[len] = pat[i]; tmp[len + 1] = 0; }
        len = lstrlenW( tmp );
    }
    if (!has_ext_token && ext[0] && !br.dir[idx]) { lstrcatW( tmp, L"." ); lstrcatW( tmp, ext ); }

    if (find[0])                                         /* find and replace (not case sensitive) */
    {
        WCHAR res[2 * MAX_PATH];
        const WCHAR *src = tmp, *hit;
        int flen = lstrlenW( find );

        res[0] = 0;
        while ((hit = StrStrIW( src, find )) && lstrlenW( res ) + lstrlenW( rep ) + (hit - src) < MAX_PATH)
        {
            int pre = (int)(hit - src), cur = lstrlenW( res );

            memcpy( res + cur, src, pre * sizeof(WCHAR) );
            res[cur + pre] = 0;
            lstrcatW( res, rep );
            src = hit + flen;
        }
        lstrcatW( res, src );
        lstrcpynW( tmp, res, MAX_PATH );
    }
    if (mode == 1) CharLowerW( tmp );
    else if (mode == 2) CharUpperW( tmp );
    else if (mode == 3)
    {
        BOOL up = TRUE;

        CharLowerW( tmp );
        for (p = tmp; *p; p++) { if (up && *p != ' ') { CharUpperBuffW( p, 1 ); up = FALSE; } if (*p == ' ' || *p == '_' || *p == '-' || *p == '.') up = TRUE; }
    }
    for (p = tmp; *p; p++) if (wcschr( L"\\/:*?\"<>|", *p )) *p = '_';
    StrTrimW( tmp, L" " );
    lstrcpynW( out, tmp[0] ? tmp : name, MAX_PATH );
}

static void br_refresh( void )
{
    int i, bad = 0;
    WCHAR msg[120];

    SendMessageW( br.list, LVM_DELETEALLITEMS, 0, 0 );
    for (i = 0; i < br.n; i++)
    {
        LVITEMW li;
        WCHAR full[MAX_PATH];
        int k;

        br_compute_name( i, br.neu[i] );
        memset( &li, 0, sizeof(li) );
        li.mask = LVIF_TEXT;
        li.iItem = i;
        li.pszText = (WCHAR *)PathFindFileNameW( br.old[i] );
        SendMessageW( br.list, LVM_INSERTITEMW, 0, (LPARAM)&li );
        li.iSubItem = 1; li.mask = LVIF_TEXT; li.pszText = br.neu[i];
        SendMessageW( br.list, LVM_SETITEMW, 0, (LPARAM)&li );
        for (k = 0; k < i; k++) if (!lstrcmpiW( br.neu[k], br.neu[i] )) { bad++; break; }
        lstrcpyW( full, br.old[i] );
        PathRemoveFileSpecW( full );
        path_join( full, full, br.neu[i] );
        if (lstrcmpiW( full, br.old[i] ) && GetFileAttributesW( full ) != INVALID_FILE_ATTRIBUTES)
        {
            BOOL in_set = FALSE;

            for (k = 0; k < br.n; k++) if (!lstrcmpiW( br.old[k], full )) in_set = TRUE;
            if (!in_set) bad++;
        }
    }
    if (bad) wsprintfW( msg, L"%d name(s) already exist or repeat - change the pattern.", bad );
    else wsprintfW( msg, L"%d item(s) will be renamed.", br.n );
    SetWindowTextW( br.info, msg );
    EnableWindow( br.ok, !bad );
}

static LRESULT CALLBACK batch_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_CREATE:
    {
        static const struct { const WCHAR *label; int id; const WCHAR *def; int x, y, w; } f[] = {
            { L"Name pattern  ( [N] name   [E] extension   [C] counter   [D] date )", BR_PATTERN, L"[N]", 14, 12, 520 },
            { L"Find", BR_FIND, L"", 14, 62, 250 }, { L"Replace with", BR_REPL, L"", 284, 62, 250 },
            { L"Counter starts at", BR_START, L"1", 14, 112, 120 }, { L"Digits", BR_DIGITS, L"2", 154, 112, 70 } };
        HWND h;
        int i;
        LVCOLUMNW col;

        br.wnd = hwnd;
        for (i = 0; i < 5; i++)
        {
            h = CreateWindowExW( 0, L"STATIC", f[i].label, WS_CHILD | WS_VISIBLE, f[i].x, f[i].y, f[i].w, 16, hwnd, NULL, NULL, NULL );
            SendMessageW( h, WM_SETFONT, (WPARAM)font_ui, TRUE );
            h = CreateWindowExW( WS_EX_CLIENTEDGE, L"EDIT", f[i].def, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, f[i].x, f[i].y + 17, f[i].w, 22, hwnd, (HMENU)(INT_PTR)f[i].id, NULL, NULL );
            SendMessageW( h, WM_SETFONT, (WPARAM)font_ui, TRUE );
            if (i == 0) br.pattern = h; else if (i == 1) br.find = h; else if (i == 2) br.repl = h; else if (i == 3) br.start = h; else br.digits = h;
        }
        h = CreateWindowExW( 0, L"STATIC", L"Letters", WS_CHILD | WS_VISIBLE, 244, 112, 80, 16, hwnd, NULL, NULL, NULL );
        SendMessageW( h, WM_SETFONT, (WPARAM)font_ui, TRUE );
        br.casebox = CreateWindowExW( 0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST, 244, 129, 200, 120, hwnd, (HMENU)BR_CASE, NULL, NULL );
        SendMessageW( br.casebox, WM_SETFONT, (WPARAM)font_ui, TRUE );
        SendMessageW( br.casebox, CB_ADDSTRING, 0, (LPARAM)L"Keep as they are" );
        SendMessageW( br.casebox, CB_ADDSTRING, 0, (LPARAM)L"all lower case" );
        SendMessageW( br.casebox, CB_ADDSTRING, 0, (LPARAM)L"ALL UPPER CASE" );
        SendMessageW( br.casebox, CB_ADDSTRING, 0, (LPARAM)L"Each Word Capitalised" );
        SendMessageW( br.casebox, CB_SETCURSEL, 0, 0 );
        br.list = CreateWindowExW( WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_NOSORTHEADER, 14, 164, 520, 190, hwnd, (HMENU)BR_LIST, NULL, NULL );
        SendMessageW( br.list, WM_SETFONT, (WPARAM)font_ui, TRUE );
        memset( &col, 0, sizeof(col) );
        col.mask = LVCF_TEXT | LVCF_WIDTH;
        col.pszText = (WCHAR *)L"Now"; col.cx = 250; SendMessageW( br.list, LVM_INSERTCOLUMNW, 0, (LPARAM)&col );
        col.pszText = (WCHAR *)L"After renaming"; col.cx = 250; SendMessageW( br.list, LVM_INSERTCOLUMNW, 1, (LPARAM)&col );
        br.info = CreateWindowExW( 0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 14, 362, 360, 18, hwnd, (HMENU)BR_INFO, NULL, NULL );
        SendMessageW( br.info, WM_SETFONT, (WPARAM)font_ui, TRUE );
        br.ok = CreateWindowExW( 0, L"BUTTON", L"Rename", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 364, 366, 80, 26, hwnd, (HMENU)IDOK, NULL, NULL );
        SendMessageW( br.ok, WM_SETFONT, (WPARAM)font_ui, TRUE );
        h = CreateWindowExW( 0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 454, 366, 80, 26, hwnd, (HMENU)IDCANCEL, NULL, NULL );
        SendMessageW( h, WM_SETFONT, (WPARAM)font_ui, TRUE );
        br_refresh();
        return 0;
    }
    case WM_COMMAND:
        if ((HIWORD( wp ) == EN_CHANGE || HIWORD( wp ) == CBN_SELCHANGE) && br.list) br_refresh();
        else if (LOWORD( wp ) == IDOK && IsWindowEnabled( br.ok )) { br.accepted = TRUE; DestroyWindow( hwnd ); }
        else if (LOWORD( wp ) == IDCANCEL) DestroyWindow( hwnd );
        return 0;
    case WM_CLOSE: DestroyWindow( hwnd ); return 0;
    case WM_DESTROY: br.done = TRUE; return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

static void do_batch_rename( void )
{
    WNDCLASSEXW wc;
    int i = -1, k = 0, n = (int)SendMessageW( list_wnd, LVM_GETSELECTEDCOUNT, 0, 0 );
    WCHAR (*pairs)[MAX_PATH];
    RECT r = { 0, 0, 548, 402 };
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;

    if (n < 1 || !cur_path[0] || in_search_results) return;
    memset( &br, 0, sizeof(br) );
    br.old = calloc( n, sizeof(*br.old) );
    br.neu = calloc( n, sizeof(*br.neu) );
    br.dir = calloc( n, sizeof(BOOL) );
    if (!br.old || !br.neu || !br.dir) goto out;
    while ((i = next_selected( i )) >= 0 && k < n)
        if (selected_path( i, br.old[k] )) { br.dir[k] = (items[order[i]].attr & FILE_ATTRIBUTE_DIRECTORY) != 0; k++; }
    br.n = k;
    if (!br.n) goto out;

    memset( &wc, 0, sizeof(wc) );
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = batch_proc;
    wc.hInstance = fm_inst;
    wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"ExplorerFMBatch";
    RegisterClassExW( &wc );
    AdjustWindowRect( &r, style, FALSE );
    if (!CreateWindowExW( WS_EX_DLGMODALFRAME, L"ExplorerFMBatch", L"Batch rename", style, CW_USEDEFAULT, CW_USEDEFAULT,
                          r.right - r.left, r.bottom - r.top, main_wnd, NULL, fm_inst, NULL )) goto out;
    run_modal( br.wnd ? br.wnd : main_wnd, main_wnd, &br.done );

    if (br.accepted)
    {
        int changed = 0;
        WCHAR (*from)[MAX_PATH] = calloc( br.n, sizeof(*from) ), (*to)[MAX_PATH] = calloc( br.n, sizeof(*to) );

        for (i = 0; from && to && i < br.n; i++)
        {
            WCHAR dir[MAX_PATH], full[MAX_PATH];

            lstrcpyW( dir, br.old[i] );
            PathRemoveFileSpecW( dir );
            path_join( full, dir, br.neu[i] );
            if (!lstrcmpW( full, br.old[i] )) continue;
            lstrcpyW( from[changed], br.old[i] );
            lstrcpyW( to[changed], full );
            changed++;
        }
        if (changed && from && to)
        {
            if (rename_set( from, to, changed ))
            {
                struct undo_rec *u = undo_new( UNDO_BATCH );
                size_t total = 2;

                for (i = 0; i < changed; i++) total += lstrlenW( from[i] ) + lstrlenW( to[i] ) + 2;
                if ((u->list = calloc( total, sizeof(WCHAR) )))
                {
                    size_t off = 0;

                    for (i = 0; i < changed; i++)        /* pairs: (now, before) */
                    {
                        lstrcpyW( u->list + off, to[i] );   off += lstrlenW( to[i] ) + 1;
                        lstrcpyW( u->list + off, from[i] ); off += lstrlenW( from[i] ) + 1;
                    }
                }
                else undo_count--;
            }
            else report_failure( L"Renaming", GetLastError() );
        }
        free( from ); free( to );
        reload_folder( TRUE );
    }
out:
    free( br.old ); free( br.neu ); free( br.dir );
    (void)pairs;
    memset( &br, 0, sizeof(br) );
}

/* ------------------------------------------------------------------ */
/* Properties window with a pie chart of the drive                      */
/* ------------------------------------------------------------------ */
#define PR_ATTR_RO  701
#define PR_ATTR_HID 702
#define PR_SHELL    703
#define WM_PR_SIZE  (WM_APP + 61)

static struct
{
    HWND wnd, c_ro, c_hid, ok;
    WCHAR (*paths)[MAX_PATH];
    BOOL *dirs;
    int n;
    volatile ULONGLONG size, files, folders;
    volatile LONG cancel, calc_done;
    HANDLE thread;
    BOOL done;
    ULONGLONG total, freeb;
    int attr_ro0, attr_hid0;
} pr;

static void pr_walk( const WCHAR *dir, int depth )
{
    WIN32_FIND_DATAW fd;
    WCHAR pat[MAX_PATH];
    HANDLE h;
    DWORD last = GetTickCount();

    if (pr.cancel || depth > 40) return;
    path_join( pat, dir, L"*" );
    if ((h = FindFirstFileW( pat, &fd )) == INVALID_HANDLE_VALUE) return;
    do
    {
        WCHAR full[MAX_PATH];

        if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
        if (lstrlenW( dir ) + lstrlenW( fd.cFileName ) + 2 >= MAX_PATH) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            pr.folders++;
            path_join( full, dir, fd.cFileName );
            pr_walk( full, depth + 1 );
        }
        else { pr.files++; pr.size += ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow; }
        if (GetTickCount() - last > 200) { last = GetTickCount(); PostMessageW( pr.wnd, WM_PR_SIZE, 0, 0 ); }
    } while (!pr.cancel && FindNextFileW( h, &fd ));
    FindClose( h );
}

static DWORD WINAPI pr_thread( LPVOID arg )
{
    int i;

    for (i = 0; i < pr.n && !pr.cancel; i++)
    {
        if (pr.dirs[i]) { pr.folders++; pr_walk( pr.paths[i], 0 ); }
        else
        {
            WIN32_FILE_ATTRIBUTE_DATA d;

            if (GetFileAttributesExW( pr.paths[i], GetFileExInfoStandard, &d ))
            { pr.files++; pr.size += ((ULONGLONG)d.nFileSizeHigh << 32) | d.nFileSizeLow; }
        }
    }
    InterlockedExchange( &pr.calc_done, 1 );
    PostMessageW( pr.wnd, WM_PR_SIZE, 1, 0 );
    return 0;
}

static double fm_sin( double x )          /* no maths library in explorer: series for the pie chart */
{
    double term, sum;
    int k;

    while (x > 3.14159265358979) x -= 6.28318530717958;
    while (x < -3.14159265358979) x += 6.28318530717958;
    term = sum = x;
    for (k = 1; k < 10; k++) { term *= -x * x / ((2 * k) * (2 * k + 1)); sum += term; }
    return sum;
}

static void pie_slice( HDC dc, int cx, int cy, int r, double a0, double a1, COLORREF col )
{
    POINT pts[100];
    int n = 0, steps = (int)((a1 - a0) * 12) + 2;
    HBRUSH b = CreateSolidBrush( col ), ob;
    HPEN p = CreatePen( PS_SOLID, 1, thm.paper ), op;
    int i;

    if (a1 - a0 < 0.001) { DeleteObject( b ); DeleteObject( p ); return; }
    if (steps > 90) steps = 90;
    pts[n].x = cx; pts[n++].y = cy;
    for (i = 0; i <= steps; i++)
    {
        double a = a0 + (a1 - a0) * i / steps;                  /* angle measured from 12 o'clock, clockwise */

        pts[n].x = cx + (int)(r * fm_sin( a ) + (r * fm_sin( a ) >= 0 ? 0.5 : -0.5));
        pts[n].y = cy - (int)(r * fm_sin( a + 1.5707963 ) + (r * fm_sin( a + 1.5707963 ) >= 0 ? 0.5 : -0.5));
        n++;
    }
    ob = SelectObject( dc, b ); op = SelectObject( dc, p );
    Polygon( dc, pts, n );
    SelectObject( dc, ob ); SelectObject( dc, op );
    DeleteObject( b ); DeleteObject( p );
}

static void pr_paint( HWND hwnd )
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint( hwnd, &ps );
    RECT cr, rc, t;
    WCHAR tmp[MAX_PATH + 40], big[40];
    int y = 14, i;
    FILETIME ct, at, mt;
    HICON ic = ui_file_icon( pr.paths[0], TRUE );
    HANDLE f;

    GetClientRect( hwnd, &cr );
    fill( dc, &cr, thm.ribbon );
    SetRect( &rc, 0, 0, cr.right, 66 );
    fill( dc, &rc, C_WHITE );
    if (ic) { DrawIconEx( dc, 16, 10, ic, 48, 48, 0, NULL, DI_NORMAL ); DestroyIcon( ic ); }
    if (pr.n == 1) lstrcpynW( tmp, PathFindFileNameW( pr.paths[0] )[0] ? PathFindFileNameW( pr.paths[0] ) : pr.paths[0], MAX_PATH );
    else wsprintfW( tmp, L"%d items", pr.n );
    SetRect( &t, 76, 16, cr.right - 10, 40 );
    text_out( dc, tmp, &t, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS, C_TEXT, font_bold );

    y = 80;
#define PR_ROW(label, value) do { RECT l = { 16, y, 120, y + 18 }, v = { 124, y, cr.right - 190, y + 18 }; \
        text_out( dc, label, &l, DT_LEFT | DT_SINGLELINE, C_GRAY, font_ui ); \
        text_out( dc, value, &v, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS, C_TEXT, font_ui ); y += 22; } while (0)
    if (pr.n == 1)
    {
        const WCHAR *ext = PathFindExtensionW( pr.paths[0] );

        if (pr.dirs[0]) lstrcpyW( tmp, is_root_path( pr.paths[0] ) ? L"Local Disk" : L"File folder" );
        else wsprintfW( tmp, L"%s file", ext[0] ? ext + 1 : L"" );
        PR_ROW( L"Type:", tmp );
        lstrcpyW( tmp, pr.paths[0] ); PathRemoveFileSpecW( tmp );
        PR_ROW( L"Location:", tmp[0] ? tmp : pr.paths[0] );
    }
    else
    {
        lstrcpyW( tmp, pr.paths[0] ); PathRemoveFileSpecW( tmp );
        PR_ROW( L"Location:", tmp );
    }
    fmt_size_nice( pr.size, big );
    {
        WCHAR digits[28];
        int dn = 0, k;
        ULONGLONG v = pr.size;

        do { digits[dn++] = (WCHAR)('0' + (int)(v % 10)); v /= 10; } while (v && dn < 26);
        for (k = 0; k < dn / 2; k++) { WCHAR c = digits[k]; digits[k] = digits[dn - 1 - k]; digits[dn - 1 - k] = c; }
        digits[dn] = 0;
        wsprintfW( tmp, L"%s  (%s bytes)%s", big, digits, pr.calc_done ? L"" : L"  ..." );
    }
    PR_ROW( L"Size:", tmp );
    wsprintfW( tmp, L"%u files, %u folders", (UINT)pr.files, (UINT)pr.folders );
    PR_ROW( L"Contains:", tmp );
    if (pr.n == 1)
    {
        f = CreateFileW( pr.paths[0], FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL );
        if (f != INVALID_HANDLE_VALUE)
        {
            if (GetFileTime( f, &ct, &at, &mt ))
            {
                fmt_time( &ct, tmp, ARRAY_SIZE(tmp) ); PR_ROW( L"Created:", tmp );
                fmt_time( &mt, tmp, ARRAY_SIZE(tmp) ); PR_ROW( L"Modified:", tmp );
                fmt_time( &at, tmp, ARRAY_SIZE(tmp) ); PR_ROW( L"Accessed:", tmp );
            }
            CloseHandle( f );
        }
    }
    y += 6;
    SetRect( &t, 16, y, 120, y + 18 );
    text_out( dc, L"Attributes:", &t, DT_LEFT | DT_SINGLELINE, C_GRAY, font_ui );
#undef PR_ROW
    (void)i;

    /* the pie chart of the drive: this item / other files / free */
    if (pr.total)
    {
        int cx = cr.right - 100, cy = 150, r = 58;
        ULONGLONG used = pr.total - pr.freeb, mine = min( pr.size, used ), other = used - mine;
        double a_mine = 6.2831853 * (double)mine / (double)pr.total, a_other = 6.2831853 * (double)other / (double)pr.total;
        RECT lg;
        WCHAR s1[40], s2[80];

        pie_slice( dc, cx, cy, r, 0, a_mine, C_ACCENT );
        pie_slice( dc, cx, cy, r, a_mine, a_mine + a_other, RGB(150,150,155) );
        pie_slice( dc, cx, cy, r, a_mine + a_other, 6.2831853, thm.dark ? RGB(70,70,76) : RGB(225,228,235) );
        fmt_size_nice( pr.freeb, s1 );
        wsprintfW( s2, L"Free: %s", s1 );
        SetRect( &lg, cr.right - 190, cy + r + 10, cr.right - 10, cy + r + 28 );
        text_out( dc, s2, &lg, DT_CENTER | DT_SINGLELINE, C_TEXT, font_ui );
        fmt_size_nice( pr.total, s1 );
        wsprintfW( s2, L"Capacity: %s", s1 );
        OffsetRect( &lg, 0, 20 );
        text_out( dc, s2, &lg, DT_CENTER | DT_SINGLELINE, C_GRAY, font_ui );
    }
    EndPaint( hwnd, &ps );
}

static LRESULT CALLBACK props_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_CREATE:
    {
        HWND h;
        int i, ro = 0, hid = 0;

        pr.wnd = hwnd;
        for (i = 0; i < pr.n; i++)
        {
            DWORD a = GetFileAttributesW( pr.paths[i] );

            if (a == INVALID_FILE_ATTRIBUTES) continue;
            ro += (a & FILE_ATTRIBUTE_READONLY) != 0;
            hid += (a & FILE_ATTRIBUTE_HIDDEN) != 0;
        }
        pr.c_ro = CreateWindowExW( 0, L"BUTTON", L"Read-only", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTO3STATE, 124, 0, 110, 20, hwnd, (HMENU)PR_ATTR_RO, NULL, NULL );
        pr.c_hid = CreateWindowExW( 0, L"BUTTON", L"Hidden", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTO3STATE, 240, 0, 100, 20, hwnd, (HMENU)PR_ATTR_HID, NULL, NULL );
        SendMessageW( pr.c_ro, WM_SETFONT, (WPARAM)font_ui, TRUE );
        SendMessageW( pr.c_hid, WM_SETFONT, (WPARAM)font_ui, TRUE );
        SendMessageW( pr.c_ro, BM_SETCHECK, ro == pr.n ? BST_CHECKED : (ro ? BST_INDETERMINATE : BST_UNCHECKED), 0 );
        SendMessageW( pr.c_hid, BM_SETCHECK, hid == pr.n ? BST_CHECKED : (hid ? BST_INDETERMINATE : BST_UNCHECKED), 0 );
        pr.attr_ro0 = (int)SendMessageW( pr.c_ro, BM_GETCHECK, 0, 0 );
        pr.attr_hid0 = (int)SendMessageW( pr.c_hid, BM_GETCHECK, 0, 0 );
        pr.ok = CreateWindowExW( 0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 80, 26, hwnd, (HMENU)IDOK, NULL, NULL );
        SendMessageW( pr.ok, WM_SETFONT, (WPARAM)font_ui, TRUE );
        h = CreateWindowExW( 0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 80, 26, hwnd, (HMENU)IDCANCEL, NULL, NULL );
        SendMessageW( h, WM_SETFONT, (WPARAM)font_ui, TRUE );
        h = CreateWindowExW( 0, L"BUTTON", L"Windows properties...", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 150, 26, hwnd, (HMENU)PR_SHELL, NULL, NULL );
        SendMessageW( h, WM_SETFONT, (WPARAM)font_ui, TRUE );
        pr.thread = CreateThread( NULL, 0, pr_thread, NULL, 0, NULL );
        return 0;
    }
    case WM_SIZE:
    {
        RECT cr;
        HWND shell = GetDlgItem( hwnd, PR_SHELL ), cancel = GetDlgItem( hwnd, IDCANCEL );

        GetClientRect( hwnd, &cr );
        SetWindowPos( pr.c_ro, NULL, 124, cr.bottom - 120, 110, 20, SWP_NOZORDER );
        SetWindowPos( pr.c_hid, NULL, 240, cr.bottom - 120, 100, 20, SWP_NOZORDER );
        SetWindowPos( shell, NULL, 14, cr.bottom - 40, 150, 26, SWP_NOZORDER );
        SetWindowPos( pr.ok, NULL, cr.right - 180, cr.bottom - 40, 80, 26, SWP_NOZORDER );
        SetWindowPos( cancel, NULL, cr.right - 94, cr.bottom - 40, 80, 26, SWP_NOZORDER );
        return 0;
    }
    case WM_PAINT: pr_paint( hwnd ); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PR_SIZE: InvalidateRect( hwnd, NULL, FALSE ); return 0;
    case WM_COMMAND:
        if (LOWORD( wp ) == IDOK)
        {
            int ro = (int)SendMessageW( pr.c_ro, BM_GETCHECK, 0, 0 ), hid = (int)SendMessageW( pr.c_hid, BM_GETCHECK, 0, 0 ), i;

            for (i = 0; i < pr.n; i++)
            {
                DWORD a = GetFileAttributesW( pr.paths[i] ), na;

                if (a == INVALID_FILE_ATTRIBUTES) continue;
                na = a;
                if (ro != pr.attr_ro0 && ro != BST_INDETERMINATE) na = ro == BST_CHECKED ? na | FILE_ATTRIBUTE_READONLY : na & ~FILE_ATTRIBUTE_READONLY;
                if (hid != pr.attr_hid0 && hid != BST_INDETERMINATE) na = hid == BST_CHECKED ? na | FILE_ATTRIBUTE_HIDDEN : na & ~FILE_ATTRIBUTE_HIDDEN;
                if (na != a) SetFileAttributesW( pr.paths[i], na );
            }
            DestroyWindow( hwnd );
            reload_folder( TRUE );
        }
        else if (LOWORD( wp ) == IDCANCEL) DestroyWindow( hwnd );
        else if (LOWORD( wp ) == PR_SHELL)
        {
            SHELLEXECUTEINFOW sei;

            memset( &sei, 0, sizeof(sei) );
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_NOASYNC;
            sei.hwnd = hwnd;
            sei.lpVerb = L"properties";
            sei.lpFile = pr.paths[0];
            sei.nShow = SW_SHOWNORMAL;
            ShellExecuteExW( &sei );
        }
        return 0;
    case WM_CLOSE: DestroyWindow( hwnd ); return 0;
    case WM_DESTROY:
        InterlockedExchange( &pr.cancel, 1 );
        if (pr.thread) { WaitForSingleObject( pr.thread, 1500 ); CloseHandle( pr.thread ); pr.thread = NULL; }
        pr.done = TRUE;
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

static void props_window( void )
{
    WNDCLASSEXW wc;
    int i = -1, k = 0, n = (int)SendMessageW( list_wnd, LVM_GETSELECTEDCOUNT, 0, 0 );
    RECT r = { 0, 0, 480, 360 };
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    WCHAR drive[4];
    ULARGE_INTEGER avail, total, freeb;

    memset( &pr, 0, sizeof(pr) );
    if (n < 1) n = 1;
    pr.paths = calloc( n, sizeof(*pr.paths) );
    pr.dirs = calloc( n, sizeof(BOOL) );
    if (!pr.paths || !pr.dirs) goto out;
    while ((i = next_selected( i )) >= 0 && k < n)
        if (selected_path( i, pr.paths[k] )) { pr.dirs[k] = (items[order[i]].attr & FILE_ATTRIBUTE_DIRECTORY) != 0; k++; }
    if (!k)
    {
        if (!cur_path[0]) goto out;
        lstrcpyW( pr.paths[0], cur_path );
        pr.dirs[0] = TRUE;
        k = 1;
    }
    pr.n = k;
    lstrcpynW( drive, pr.paths[0], 4 );
    if (drive[1] == ':' && (drive[2] = '\\', drive[3] = 0, GetDiskFreeSpaceExW( drive, &avail, &total, &freeb )))
    { pr.total = total.QuadPart; pr.freeb = freeb.QuadPart; }

    memset( &wc, 0, sizeof(wc) );
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = props_proc;
    wc.hInstance = fm_inst;
    wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
    wc.lpszClassName = L"ExplorerFMProps";
    RegisterClassExW( &wc );
    AdjustWindowRect( &r, style, FALSE );
    if (!CreateWindowExW( WS_EX_DLGMODALFRAME, L"ExplorerFMProps", L"Properties", style, CW_USEDEFAULT, CW_USEDEFAULT,
                          r.right - r.left, r.bottom - r.top, main_wnd, NULL, fm_inst, NULL )) goto out;
    run_modal( pr.wnd, main_wnd, &pr.done );
out:
    free( pr.paths ); free( pr.dirs );
    memset( &pr, 0, sizeof(pr) );
}

/* ------------------------------------------------------------------ */
/* game saves (.gs) and Winlator container backups (.wcb)                */
/* ------------------------------------------------------------------ */
static BOOL dir_exists_w( const WCHAR *p )
{
    DWORD a = GetFileAttributesW( p );

    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL zip_add_memory( struct zip_w *z, const char *name, const void *data, DWORD len )
{
    struct zip_entry *e;
    BYTE hdr[30];
    SYSTEMTIME st;
    FILETIME ft;

    if (z->n == z->cap)
    {
        struct zip_entry *tmp = realloc( z->e, (z->cap ? z->cap * 2 : 64) * sizeof(*tmp) );

        if (!tmp) { z->ok = FALSE; return FALSE; }
        z->e = tmp; z->cap = z->cap ? z->cap * 2 : 64;
    }
    e = &z->e[z->n++];
    memset( e, 0, sizeof(*e) );
    e->name = _strdup( name );
    e->offset = z->pos;
    e->size = len;
    e->csize = len;
    e->crc = crc32_update( 0, (const BYTE *)data, len );
    GetLocalTime( &st );
    SystemTimeToFileTime( &st, &ft );
    FileTimeToDosDateTime( &ft, &e->date, &e->time );
    memset( hdr, 0, sizeof(hdr) );
    put32( hdr, 0x04034b50 ); put16( hdr + 4, 20 ); put16( hdr + 6, 0x0800 ); put16( hdr + 8, 0 );
    put16( hdr + 10, e->time ); put16( hdr + 12, e->date );
    put32( hdr + 14, e->crc ); put32( hdr + 18, len ); put32( hdr + 22, len );
    put16( hdr + 26, (WORD)strlen( e->name ) );
    zw_write( z, hdr, sizeof(hdr) );
    zw_write( z, e->name, (DWORD)strlen( e->name ) );
    zw_write( z, data, len );
    return z->ok;
}

/* reads one stored entry (the manifest) of a ZIP into a NUL-terminated buffer */
static char *zip_read_stored( const WCHAR *zip_path, const char *want )
{
    HANDLE f = CreateFileW( zip_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
    BYTE tail[66000], *cd = NULL;
    DWORD fsize, tail_len, got, i, cd_size, cd_off, entries, pos = 0;
    int eocd = -1;
    char *result = NULL;

    if (f == INVALID_HANDLE_VALUE) return NULL;
    fsize = GetFileSize( f, NULL );
    if (fsize == INVALID_FILE_SIZE || fsize < 22) { CloseHandle( f ); return NULL; }
    tail_len = fsize < sizeof(tail) ? fsize : (DWORD)sizeof(tail);
    SetFilePointer( f, (LONG)(fsize - tail_len), NULL, FILE_BEGIN );
    if (!ReadFile( f, tail, tail_len, &got, NULL ) || got != tail_len) { CloseHandle( f ); return NULL; }
    for (i = tail_len - 22 + 1; i-- > 0; ) if (rd32( tail + i ) == 0x06054b50) { eocd = (int)i; break; }
    if (eocd < 0) { CloseHandle( f ); return NULL; }
    entries = rd16( tail + eocd + 10 ); cd_size = rd32( tail + eocd + 12 ); cd_off = rd32( tail + eocd + 16 );
    if (cd_off > fsize || cd_size > fsize - cd_off || cd_size > 64u * 1024 * 1024 || !(cd = malloc( cd_size ? cd_size : 1 ))) { CloseHandle( f ); return NULL; }
    SetFilePointer( f, (LONG)cd_off, NULL, FILE_BEGIN );
    if (!ReadFile( f, cd, cd_size, &got, NULL ) || got != cd_size) { free( cd ); CloseHandle( f ); return NULL; }
    for (i = 0; i < entries && !result; i++)
    {
        const BYTE *r = cd + pos;
        DWORD nlen, xlen, clen, csize, lho, usize;
        WORD method;

        if (pos + 46 > cd_size || rd32( r ) != 0x02014b50) break;
        method = (WORD)rd16( r + 10 ); csize = rd32( r + 20 ); usize = rd32( r + 24 );
        nlen = rd16( r + 28 ); xlen = rd16( r + 30 ); clen = rd16( r + 32 ); lho = rd32( r + 42 );
        if (pos + 46 + nlen + xlen + clen > cd_size) break;
        if ((method == 0 || method == 8) && nlen == strlen( want ) && !memcmp( r + 46, want, nlen ) && csize < (4u << 20) && usize < (8u << 20))
        {
            BYTE lh[30];

            SetFilePointer( f, (LONG)lho, NULL, FILE_BEGIN );
            if (ReadFile( f, lh, 30, &got, NULL ) && got == 30 && rd32( lh ) == 0x04034b50)
            {
                SetFilePointer( f, (LONG)(lho + 30 + rd16( lh + 26 ) + rd16( lh + 28 )), NULL, FILE_BEGIN );
                if (method == 0)
                {
                    if ((result = calloc( csize + 1, 1 )) && (!ReadFile( f, result, csize, &got, NULL ) || got != csize)) { free( result ); result = NULL; }
                }
                else
                {
                    BYTE *cb = malloc( csize ? csize : 1 );
                    char *ub = calloc( usize + 2, 1 );

                    if (cb && ub && ReadFile( f, cb, csize, &got, NULL ) && got == csize && inflate_mem( cb, csize, (BYTE *)ub, usize ) == 0) result = ub;
                    else free( ub );
                    free( cb );
                }
            }
        }
        pos += 46 + nlen + xlen + clen;
    }
    free( cd );
    CloseHandle( f );
    return result;
}

/* "key=value" line of the manifest, as UTF-16 */
static BOOL manifest_value( const char *text, const char *key, WCHAR *out, int len )
{
    char pat[40], *hit, *end;
    char line[3 * MAX_PATH];
    size_t n;

    wsprintfA( pat, "%s=", key );
    for (hit = (char *)text; (hit = strstr( hit, pat )); hit++)
        if (hit == text || hit[-1] == '\n') break;
    if (!hit) return FALSE;
    hit += strlen( pat );
    end = hit;
    while (*end && *end != '\r' && *end != '\n') end++;
    n = min( (size_t)(end - hit), sizeof(line) - 1 );
    memcpy( line, hit, n ); line[n] = 0;
    return MultiByteToWideChar( CP_UTF8, 0, line, -1, out, len ) > 0;
}

static BOOL backups_dir( const WCHAR *sub, WCHAR *out )
{
    WCHAR docs[MAX_PATH];

    if (FAILED( SHGetFolderPathW( NULL, CSIDL_PERSONAL, NULL, 0, docs ) )) return FALSE;
    path_join( out, docs, sub );
    CreateDirectoryW( out, NULL );
    return dir_exists_w( out );
}

static void now_stamp( WCHAR *out )
{
    SYSTEMTIME st;

    GetLocalTime( &st );
    wsprintfW( out, L"%04d-%02d-%02d %02d.%02d.%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond );
}

static void do_backup( BOOL container )
{
    WCHAR src[MAX_PATH], dest_dir[MAX_PATH], stamp[40], file[MAX_PATH], full[MAX_PATH], list[MAX_PATH + 2];
    char man[2 * MAX_PATH * 3 + 200], path8[MAX_PATH * 3], name8[MAX_PATH * 3], stamp8[48];
    int i = next_selected( -1 );

    src[0] = 0;
    if (i >= 0 && selected_path( i, src ) && !(items[order[i]].attr & FILE_ATTRIBUTE_DIRECTORY)) src[0] = 0;
    if (!src[0])
    {
        if (container)
        {
            if (!fm_pick( main_wnd, 2, L"Choose the Winlator container folder to back up (for example Z:\\home\\xuser-1)", NULL, L"Z:\\home", src, MAX_PATH )) return;
        }
        else lstrcpyW( src, cur_path );
    }
    if (!src[0] || is_root_path( src ) || !dir_exists_w( src )) { MessageBoxW( main_wnd, L"Select the folder to back up first.", L"Back up", MB_OK | MB_ICONINFORMATION ); return; }
    if (!backups_dir( container ? L"Winlator Backups" : L"Game Backups", dest_dir )) { report_failure( L"Creating the backup folder", GetLastError() ); return; }

    now_stamp( stamp );
    wsprintfW( file, L"%s - %s%s", PathFindFileNameW( src ), stamp, container ? L".wcb" : L".gs" );
    path_join( full, dest_dir, file );
    memset( list, 0, sizeof(list) );
    lstrcpynW( list, src, MAX_PATH );

    WideCharToMultiByte( CP_UTF8, 0, src, -1, path8, sizeof(path8), NULL, NULL );
    WideCharToMultiByte( CP_UTF8, 0, PathFindFileNameW( src ), -1, name8, sizeof(name8), NULL, NULL );
    WideCharToMultiByte( CP_UTF8, 0, stamp, -1, stamp8, sizeof(stamp8), NULL, NULL );
    wsprintfA( man, "%s\r\nname=%s\r\npath=%s\r\ndate=%s\r\n", container ? "WINLATOR-CONTAINER 1" : "GAMESAVE 1", name8, path8, stamp8 );
    zip_manifest_name = container ? "_container.txt" : "_gamesave.txt";
    zip_manifest_text = man;
    lstrcpyW( zip_skip, container ? L"\\dosdevices" : L"" );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    if (zip_create( full, list ))
    {
        wsprintfW( status_text, L"Backup saved: %s", full );
        InvalidateRect( main_wnd, &r_status, FALSE );
        MessageBoxW( main_wnd, full, container ? L"Container backup saved" : L"Game save backup saved", MB_OK | MB_ICONINFORMATION );
    }
    else report_failure( L"The backup", GetLastError() );
    zip_manifest_name = zip_manifest_text = NULL;
    zip_skip[0] = 0;
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
}

/* restore: the existing folder is moved aside (never deleted), then the backup is unpacked */
static void do_restore_backup( BOOL container )
{
    WCHAR zip[MAX_PATH], target[MAX_PATH], parent[MAX_PATH], aside[MAX_PATH], old_place[MAX_PATH], name[96], date[64], stamp[40], msg[2 * MAX_PATH + 300];
    char *man;
    int i = next_selected( -1 ), n;
    BOOL moved = FALSE;

    if (i < 0 || !selected_path( i, zip )) return;
    man = zip_read_stored( zip, container ? "_container.txt" : "_gamesave.txt" );
    if (!man) { MessageBoxW( main_wnd, L"This file is not a backup made by this File Explorer.", L"Restore", MB_OK | MB_ICONWARNING ); return; }
    name[0] = date[0] = 0;
    manifest_value( man, "name", name, ARRAY_SIZE(name) );
    manifest_value( man, "date", date, ARRAY_SIZE(date) );
    if (container)
    {
        target[0] = 0;
        if (!fm_pick( main_wnd, 2, L"Choose the container folder to restore into (close the container first)", NULL, L"Z:\\home", target, MAX_PATH )) { free( man ); return; }
        if (!target[0]) { free( man ); return; }
    }
    else if (!manifest_value( man, "path", target, MAX_PATH ) || !target[0]) { free( man ); return; }
    free( man );

    wsprintfW( msg, L"Restore \"%s\" (backup of %s)?\n\n%s\n\nThe existing data is not deleted: it is moved to a folder next to it, so you can undo this.",
               name, date, target );
    if (MessageBoxW( main_wnd, msg, L"Restore", MB_YESNO | MB_ICONQUESTION ) != IDYES) return;

    now_stamp( stamp );
    lstrcpyW( parent, target );
    if (container)
    {
        WCHAR wine[MAX_PATH];

        path_join( wine, target, L".wine" );
        wsprintfW( aside, L"%s.before-restore %s", wine, stamp );
        lstrcpyW( old_place, wine );
        if (dir_exists_w( wine ))
        {
            if (!MoveFileW( wine, aside )) { report_failure( L"Moving the old .wine folder aside", GetLastError() ); return; }
            moved = TRUE;
        }
    }
    else
    {
        PathRemoveFileSpecW( parent );
        wsprintfW( aside, L"%s.before-restore %s", target, stamp );
        lstrcpyW( old_place, target );
        if (dir_exists_w( target ))
        {
            if (!MoveFileW( target, aside )) { report_failure( L"Moving the old folder aside", GetLastError() ); return; }
            moved = TRUE;
        }
    }
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    n = zip_extract( zip, container ? target : parent, container ? 1 : 0 );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
    if (n < 0)
    {
        if (moved) MoveFileW( aside, old_place );    /* put the old data back */
        MessageBoxW( main_wnd, L"The backup could not be unpacked.", L"Restore", MB_OK | MB_ICONWARNING );
        return;
    }
    if (moved)
    {
        struct undo_rec *u = undo_new( UNDO_RESTORE );

        if (container) { path_join( u->a, target, L".wine" ); lstrcpynW( u->b, aside, MAX_PATH ); }
        else { lstrcpynW( u->a, target, MAX_PATH ); lstrcpynW( u->b, aside, MAX_PATH ); }
    }
    wsprintfW( status_text, L"%d file%s restored", n, n == 1 ? L"" : L"s" );
    InvalidateRect( main_wnd, &r_status, FALSE );
    reload_folder( TRUE );
}

/* ================================================================== */
/* FileAngel-compatible features, written natively for this explorer:    */
/*   .wel  password lock (AES-256-CTR + HMAC-SHA256, PBKDF2-SHA256)       */
/*   .gs   game saves  (Games window, Back up / Restore)                  */
/*   .wcb  Winlator container backups (Winlator window)                   */
/*   .wr   file & folder rules (Rules window, run / undo)                 */
/*   .fmb  File Explorer settings backup                                  */
/* The file formats are the ones FileAngel 1.3 writes, so files made by   */
/* either program open in the other.                                      */
/* ================================================================== */

/* ---------- small helpers ---------- */
static HWND fa_top;                                        /* window that owns the next dialog */

static HWND fa_owner( void ) { return fa_top ? fa_top : main_wnd; }

static BOOL fa_exists( const WCHAR *p ) { return GetFileAttributesW( p ) != INVALID_FILE_ATTRIBUTES; }

static void fa_parent( const WCHAR *path, WCHAR *out )
{
    lstrcpynW( out, path, MAX_PATH );
    PathRemoveFileSpecW( out );
}

static void fa_say( const WCHAR *text, UINT icon )
{
    lstrcpynW( status_text, text, ARRAY_SIZE(status_text) );
    if (main_wnd) InvalidateRect( main_wnd, &r_status, FALSE );
    MessageBoxW( fa_owner(), text, L"File Explorer", MB_OK | icon );
}

static BOOL fa_ask( const WCHAR *text, const WCHAR *title )
{
    return MessageBoxW( fa_owner(), text, title, MB_YESNO | MB_ICONQUESTION ) == IDYES;
}

/* ------------------------------------------------------------------ */
/* on / off toggle switches in place of the plain check boxes           */
/* ------------------------------------------------------------------ */
static LRESULT CALLBACK toggle_subproc( HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref )
{
    switch (m)
    {
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEMOVE:
        if (!GetPropW( h, L"tg_hot" ))
        {
            TRACKMOUSEEVENT te = { sizeof(te), TME_LEAVE, h, 0 };

            SetPropW( h, L"tg_hot", (HANDLE)1 );
            TrackMouseEvent( &te );
            InvalidateRect( h, NULL, FALSE );
        }
        break;
    case WM_MOUSELEAVE:
        RemovePropW( h, L"tg_hot" );
        InvalidateRect( h, NULL, FALSE );
        break;
    case WM_NCDESTROY:
        RemovePropW( h, L"tg_hot" );
        RemoveWindowSubclass( h, toggle_subproc, id );
        break;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint( h, &ps );
        RECT rc, tr;
        WCHAR txt[200];
        BOOL on = SendMessageW( h, BM_GETCHECK, 0, 0 ) == BST_CHECKED, hot = GetPropW( h, L"tg_hot" ) != NULL, dis = !IsWindowEnabled( h );
        int pw = S( 36 ), ph = S( 18 ), kn = ph - S( 6 ), py, kx;
        HBRUSH b, ob;
        HPEN np, op;
        COLORREF track = on ? (dis ? RGB(150,170,190) : thm.accent) : (hot ? RGB(130,130,138) : RGB(150,150,158));

        GetClientRect( h, &rc );
        b = CreateSolidBrush( thm.bg );
        FillRect( dc, &rc, b );
        DeleteObject( b );
        py = (rc.bottom - ph) / 2;
        b = CreateSolidBrush( track ); np = CreatePen( PS_SOLID, 1, track );
        ob = SelectObject( dc, b ); op = SelectObject( dc, np );
        RoundRect( dc, rc.left + 1, py, rc.left + 1 + pw, py + ph, ph, ph );
        SelectObject( dc, ob ); SelectObject( dc, op ); DeleteObject( b ); DeleteObject( np );
        kx = on ? rc.left + 1 + pw - kn - S( 3 ) : rc.left + 1 + S( 3 );
        b = CreateSolidBrush( RGB(255,255,255) ); np = CreatePen( PS_SOLID, 1, RGB(255,255,255) );
        ob = SelectObject( dc, b ); op = SelectObject( dc, np );
        Ellipse( dc, kx, py + S( 3 ), kx + kn, py + S( 3 ) + kn );
        SelectObject( dc, ob ); SelectObject( dc, op ); DeleteObject( b ); DeleteObject( np );
        GetWindowTextW( h, txt, ARRAY_SIZE(txt) );
        tr = rc; tr.left += pw + S( 12 );
        SetBkMode( dc, TRANSPARENT );
        SetTextColor( dc, dis ? RGB(140,140,140) : thm.text );
        SelectObject( dc, font_ui );
        DrawTextW( dc, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS );
        if (GetFocus() == h) { RECT fr = rc; InflateRect( &fr, -1, -1 ); DrawFocusRect( dc, &fr ); }
        EndPaint( h, &ps );
        return 0;
    }
    case BM_SETCHECK: case WM_LBUTTONUP: case WM_KEYUP: case WM_SETFOCUS: case WM_KILLFOCUS: case BM_CLICK:
    {
        LRESULT r = DefSubclassProc( h, m, wp, lp );

        InvalidateRect( h, NULL, FALSE );
        return r;
    }
    }
    return DefSubclassProc( h, m, wp, lp );
}

static void make_toggle( HWND btn )
{
    if (btn) SetWindowSubclass( btn, toggle_subproc, 7, 0 );
}

static void fa_ui_init( void )
{
    static BOOL done;
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES | ICC_LISTVIEW_CLASSES };

    if (done) return;
    done = TRUE;
    InitCommonControlsEx( &icc );
    CoInitialize( NULL );
    if (!fm_inst) fm_inst = GetModuleHandleW( NULL );
    if (!thm.bg && !thm.text) load_prefs();
    if (thm.bg == thm.text) { thm.bg = RGB(255,255,255); thm.text = RGB(0,0,0); }
    if (!font_ui)
    {
        NONCLIENTMETRICSW ncm;

        memset( &ncm, 0, sizeof(ncm) );
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW( SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0 )) font_ui = CreateFontIndirectW( &ncm.lfMessageFont );
        if (!font_ui) font_ui = GetStockObject( DEFAULT_GUI_FONT );
    }
    if (!font_bold) font_bold = font_ui;
}

/* registry strings under the file manager key */
static BOOL fa_reg_gets( const WCHAR *sub, const WCHAR *name, WCHAR *out, DWORD cap )
{
    WCHAR key[160];
    HKEY k;
    DWORD type, size = cap * sizeof(WCHAR);
    BOOL ok = FALSE;

    if (sub && sub[0]) wsprintfW( key, L"%s\\%s", FM_KEY, sub ); else lstrcpyW( key, FM_KEY );
    out[0] = 0;
    if (RegOpenKeyExW( HKEY_CURRENT_USER, key, 0, KEY_READ, &k )) return FALSE;
    if (!RegQueryValueExW( k, name, NULL, &type, (BYTE *)out, &size ) && type == REG_SZ) { out[cap - 1] = 0; ok = TRUE; }
    RegCloseKey( k );
    return ok;
}

static void fa_reg_sets( const WCHAR *sub, const WCHAR *name, const WCHAR *val )
{
    WCHAR key[160];
    HKEY k;

    if (sub && sub[0]) wsprintfW( key, L"%s\\%s", FM_KEY, sub ); else lstrcpyW( key, FM_KEY );
    if (RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL )) return;
    if (val) RegSetValueExW( k, name, 0, REG_SZ, (const BYTE *)val, (lstrlenW( val ) + 1) * sizeof(WCHAR) );
    else RegDeleteValueW( k, name );
    RegCloseKey( k );
}

/* folder that holds .gs / .wcb / .wr files (FileAngel default: D:\Games\Backups) */
static void fa_gs_folder( WCHAR *out )
{
    WCHAR d[MAX_PATH];

    if (!fa_reg_gets( NULL, L"GsDir", d, MAX_PATH ) || !d[0]) lstrcpyW( d, L"D:\\Monty\\Backups" );
    { int l = lstrlenW( d ); while (l > 3 && (d[l - 1] == '\\' || d[l - 1] == '/')) d[--l] = 0; }
    if (!dir_exists_w( d )) SHCreateDirectoryExW( NULL, d, NULL );
    if (!dir_exists_w( d ))
    {
        WCHAR docs[MAX_PATH];

        if (FAILED( SHGetFolderPathW( NULL, CSIDL_PERSONAL, NULL, 0, docs ) )) lstrcpyW( docs, L"C:\\" );
        path_join( d, docs, L"Monty\\Backups" );
        SHCreateDirectoryExW( NULL, d, NULL );
    }
    lstrcpyW( out, d );
}

static void fa_cfg_dir( WCHAR *out )
{
    WCHAR app[MAX_PATH];

    if (FAILED( SHGetFolderPathW( NULL, CSIDL_APPDATA, NULL, 0, app ) )) lstrcpyW( app, L"C:\\" );
    path_join( out, app, L"WineFileExplorer" );
    SHCreateDirectoryExW( NULL, out, NULL );
}

/* whole text file (UTF-16 with BOM, UTF-16 without, or UTF-8) -> malloc'd UTF-16 */
static WCHAR *fa_read_text( const WCHAR *path )
{
    HANDLE h = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
    DWORD sz, got = 0;
    BYTE *b;
    WCHAR *w;

    if (h == INVALID_HANDLE_VALUE) return NULL;
    sz = GetFileSize( h, NULL );
    if (sz == INVALID_FILE_SIZE || sz < 2 || sz > 32u * 1024 * 1024) { CloseHandle( h ); return NULL; }
    b = malloc( sz + 4 );
    if (!b) { CloseHandle( h ); return NULL; }
    if (!ReadFile( h, b, sz, &got, NULL )) got = 0;
    CloseHandle( h );
    b[got] = b[got + 1] = b[got + 2] = b[got + 3] = 0;
    if (got >= 2 && b[0] == 0xFF && b[1] == 0xFE)
    {
        w = malloc( got + 4 );
        if (w) memcpy( w, b + 2, got - 2 ), w[(got - 2) / 2] = 0;
    }
    else
    {
        int n = MultiByteToWideChar( CP_UTF8, 0, (char *)b, -1, NULL, 0 );

        w = malloc( (n + 2) * sizeof(WCHAR) );
        if (w) MultiByteToWideChar( CP_UTF8, 0, (char *)b, -1, w, n + 1 );
    }
    free( b );
    return w;
}

static BOOL fa_write_text( const WCHAR *path, const WCHAR *text )
{
    HANDLE h = CreateFileW( path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
    DWORD w;
    WCHAR bom = 0xFEFF;
    BOOL ok;

    if (h == INVALID_HANDLE_VALUE) return FALSE;
    ok = WriteFile( h, &bom, 2, &w, NULL ) && WriteFile( h, text, lstrlenW( text ) * 2, &w, NULL );
    CloseHandle( h );
    return ok;
}

/* growing text buffer */
struct fa_sb { WCHAR *s; int n, cap; };

static void fa_sb_add( struct fa_sb *b, const WCHAR *t )
{
    int l = lstrlenW( t );

    if (b->n + l + 1 > b->cap)
    {
        int nc = (b->n + l + 1) * 2 + 256;
        WCHAR *ns = realloc( b->s, nc * sizeof(WCHAR) );

        if (!ns) return;
        b->s = ns; b->cap = nc;
    }
    memcpy( b->s + b->n, t, l * sizeof(WCHAR) );
    b->n += l;
    b->s[b->n] = 0;
}

/* ------------------------------------------------------------------ */
/* a small themed form window: text rows, passwords, checks, lists,       */
/* browse buttons and up to three buttons                                 */
/* ------------------------------------------------------------------ */
enum { FFK_NOTE, FFK_HEAD, FFK_EDIT, FFK_PASS, FFK_CHECK, FFK_COMBO, FFK_BROWSE, FFK_MEMO, FFK_IMAGE };

struct fa_field
{
    int kind;
    const WCHAR *label;
    WCHAR *buf; int cap;                  /* edit text */
    int *val;                             /* check state / combo index */
    const WCHAR *const *items; int nitems;
    HWND hw;
    IPicture *pic; int ht;                /* FFK_IMAGE: picture (buf = file) and its height */
    int file;                             /* FFK_BROWSE: 0 folder, 1 file, 2 ask */
    int link1, link2;                     /* FFK_IMAGE preview card: field (+1) holding the icon file / the name */
    const WCHAR *ptext;                   /* preview card: fixed name */
};

struct fa_form
{
    const WCHAR *title;
    struct fa_field *f; int n;
    const WCHAR *btn[3]; int nbtn;
    int width;
    int result;                           /* 0 = cancelled, else 1..3 */
    BOOL done;
    HBRUSH br;
    BOOL (*check)( struct fa_form *, int btn );
};

static void fa_form_collect( struct fa_form *f )
{
    int i;

    for (i = 0; i < f->n; i++)
    {
        struct fa_field *fl = &f->f[i];

        if (!fl->hw) continue;
        if ((fl->kind == FFK_EDIT || fl->kind == FFK_PASS || fl->kind == FFK_BROWSE || fl->kind == FFK_MEMO) && fl->buf) GetWindowTextW( fl->hw, fl->buf, fl->cap );
        else if (fl->kind == FFK_CHECK && fl->val) *fl->val = (SendMessageW( fl->hw, BM_GETCHECK, 0, 0 ) == BST_CHECKED);
        else if (fl->kind == FFK_COMBO && fl->val) *fl->val = (int)SendMessageW( fl->hw, CB_GETCURSEL, 0, 0 );
    }
}

static LRESULT CALLBACK fa_form_proc( HWND h, UINT m, WPARAM wp, LPARAM lp )
{
    struct fa_form *f = (struct fa_form *)GetWindowLongPtrW( h, GWLP_USERDATA );

    switch (m)
    {
    case WM_CREATE:
    {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        int i, y, mg = S( 16 ), W = ((struct fa_form *)cs->lpCreateParams)->width, bw = S( 120 ), x;
        RECT r;
        DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;

        f = (struct fa_form *)cs->lpCreateParams;
        SetWindowLongPtrW( h, GWLP_USERDATA, (LONG_PTR)f );
        y = mg;
        for (i = 0; i < f->n; i++)
        {
            struct fa_field *fl = &f->f[i];
            HWND c;

            switch (fl->kind)
            {
            case FFK_NOTE:
            {
                int lines = 1, cnt = 0;
                const WCHAR *p;

                for (p = fl->label; *p; p++) { if (*p == '\n') { lines++; cnt = 0; } else if (++cnt > 62) { lines++; cnt = 0; } }
                c = CreateWindowExW( 0, L"STATIC", fl->label, WS_CHILD | WS_VISIBLE, mg, y, W - 2 * mg, S( 17 ) * lines, h, NULL, fm_inst, NULL );
                SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
                y += S( 17 ) * lines + S( 8 );
                break;
            }
            case FFK_HEAD:
                c = CreateWindowExW( 0, L"STATIC", fl->label, WS_CHILD | WS_VISIBLE, mg, y, W - 2 * mg, S( 20 ), h, NULL, fm_inst, NULL );
                SendMessageW( c, WM_SETFONT, (WPARAM)font_bold, TRUE );
                y += S( 24 );
                break;
            case FFK_EDIT: case FFK_PASS: case FFK_BROWSE:
                c = CreateWindowExW( 0, L"STATIC", fl->label, WS_CHILD | WS_VISIBLE, mg, y, W - 2 * mg, S( 17 ), h, NULL, fm_inst, NULL );
                SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
                y += S( 18 );
                fl->hw = CreateWindowExW( 0, L"EDIT", fl->buf ? fl->buf : L"", WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL |
                                          (fl->kind == FFK_PASS ? ES_PASSWORD : 0), mg, y, W - 2 * mg - (fl->kind == FFK_BROWSE ? S( 38 ) : 0), S( 24 ),
                                          h, (HMENU)(INT_PTR)(200 + i), fm_inst, NULL );
                SendMessageW( fl->hw, WM_SETFONT, (WPARAM)font_ui, TRUE );
                SendMessageW( fl->hw, EM_LIMITTEXT, fl->cap > 1 ? fl->cap - 1 : 32000, 0 );
                if (fl->kind == FFK_BROWSE)
                {
                    c = CreateWindowExW( 0, L"BUTTON", L"...", WS_CHILD | WS_VISIBLE | WS_TABSTOP, W - mg - S( 32 ), y, S( 32 ), S( 24 ), h, (HMENU)(INT_PTR)(400 + i), fm_inst, NULL );
                    SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
                }
                y += S( 24 ) + S( 8 );
                break;
            case FFK_MEMO:
                c = CreateWindowExW( 0, L"STATIC", fl->label, WS_CHILD | WS_VISIBLE, mg, y, W - 2 * mg, S( 17 ), h, NULL, fm_inst, NULL );
                SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
                y += S( 18 );
                fl->hw = CreateWindowExW( 0, L"EDIT", fl->buf ? fl->buf : L"", WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
                                          mg, y, W - 2 * mg, S( 70 ), h, (HMENU)(INT_PTR)(200 + i), fm_inst, NULL );
                SendMessageW( fl->hw, WM_SETFONT, (WPARAM)font_ui, TRUE );
                SendMessageW( fl->hw, EM_LIMITTEXT, fl->cap > 1 ? fl->cap - 1 : 32000, 0 );
                y += S( 70 ) + S( 8 );
                break;
            case FFK_IMAGE:
            {
                int ht = fl->ht ? fl->ht : S( 120 );

                fl->pic = NULL;
                if (fl->buf && fl->buf[0] && OleLoadPicturePath( (LPOLESTR)fl->buf, NULL, 0, 0, &IID_IPicture, (void **)&fl->pic ) != S_OK) fl->pic = NULL;
                fl->hw = CreateWindowExW( 0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_OWNERDRAW, mg, y, W - 2 * mg, ht, h, (HMENU)(INT_PTR)(600 + i), fm_inst, NULL );
                y += ht + S( 8 );
                break;
            }
            case FFK_CHECK:
                fl->hw = CreateWindowExW( 0, L"BUTTON", fl->label, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, mg, y, W - 2 * mg, S( 24 ), h, (HMENU)(INT_PTR)(200 + i), fm_inst, NULL );
                make_toggle( fl->hw );
                SendMessageW( fl->hw, WM_SETFONT, (WPARAM)font_ui, TRUE );
                if (fl->val && *fl->val) SendMessageW( fl->hw, BM_SETCHECK, BST_CHECKED, 0 );
                y += S( 25 );
                break;
            case FFK_COMBO:
            {
                int k;

                c = CreateWindowExW( 0, L"STATIC", fl->label, WS_CHILD | WS_VISIBLE, mg, y, W - 2 * mg, S( 17 ), h, NULL, fm_inst, NULL );
                SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
                y += S( 18 );
                fl->hw = CreateWindowExW( 0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, mg, y, W - 2 * mg, S( 200 ), h, (HMENU)(INT_PTR)(200 + i), fm_inst, NULL );
                SendMessageW( fl->hw, WM_SETFONT, (WPARAM)font_ui, TRUE );
                for (k = 0; k < fl->nitems; k++) SendMessageW( fl->hw, CB_ADDSTRING, 0, (LPARAM)fl->items[k] );
                SendMessageW( fl->hw, CB_SETCURSEL, fl->val ? *fl->val : 0, 0 );
                y += S( 24 ) + S( 8 );
                break;
            }
            }
        }
        y += S( 6 );
        x = W - mg - f->nbtn * (bw + S( 8 )) + S( 8 );
        for (i = 0; i < f->nbtn; i++)
        {
            HWND c = CreateWindowExW( 0, L"BUTTON", f->btn[i], WS_CHILD | WS_VISIBLE | WS_TABSTOP | (i == 0 ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                                      x + i * (bw + S( 8 )), y, bw, S( 28 ), h, (HMENU)(INT_PTR)(11 + i), fm_inst, NULL );
            SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        }
        y += S( 28 ) + mg;
        SetRect( &r, 0, 0, W, y );
        AdjustWindowRectEx( &r, style, FALSE, WS_EX_TOOLWINDOW );
        SetWindowPos( h, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER );
        return 0;
    }
    case WM_ERASEBKGND:
    {
        RECT r;
        HBRUSH b = CreateSolidBrush( thm.bg );

        GetClientRect( h, &r );
        FillRect( (HDC)wp, &r, b );
        DeleteObject( b );
        return 1;
    }
    case WM_DRAWITEM:
    {
        DRAWITEMSTRUCT *di = (DRAWITEMSTRUCT *)lp;
        int k = (int)di->CtlID - 600;

        if (f && k >= 0 && k < f->n && f->f[k].kind == FFK_IMAGE && (f->f[k].link1 || f->f[k].link2 || f->f[k].ptext))
        {   /* preview card: icon on the left, name on the right */
            HBRUSH b = CreateSolidBrush( thm.bg );
            WCHAR path[MAX_PATH], name[200];
            RECT tr = di->rcItem;
            int isz = di->rcItem.bottom - di->rcItem.top - S( 8 );
            HICON ic = NULL;
            IPicture *pp = NULL;

            FillRect( di->hDC, &di->rcItem, b );
            DeleteObject( b );
            path[0] = name[0] = 0;
            if (f->f[k].link1 && f->f[f->f[k].link1 - 1].hw) GetWindowTextW( f->f[f->f[k].link1 - 1].hw, path, MAX_PATH );
            else if (f->f[k].buf) lstrcpynW( path, f->f[k].buf, MAX_PATH );
            if (f->f[k].link2 && f->f[f->f[k].link2 - 1].hw) GetWindowTextW( f->f[f->f[k].link2 - 1].hw, name, ARRAY_SIZE(name) );
            else if (f->f[k].ptext) lstrcpynW( name, f->f[k].ptext, ARRAY_SIZE(name) );
            if (isz > 64) isz = 64;
            if (path[0] && GetFileAttributesW( path ) != INVALID_FILE_ATTRIBUTES && !(GetFileAttributesW( path ) & FILE_ATTRIBUTE_DIRECTORY))
            {
                if (fa_ext_in( PathFindExtensionW( path ), L" .png .jpg .jpeg .bmp .gif " ))
                {
                    if (OleLoadPicturePath( path, NULL, 0, 0, &IID_IPicture, (void **)&pp ) != S_OK) pp = NULL;
                }
                else ic = file_icon_real( path, TRUE );
            }
            if (pp)
            {
                RECT pr = { di->rcItem.left + S( 4 ), di->rcItem.top + S( 4 ), di->rcItem.left + S( 4 ) + isz, di->rcItem.top + S( 4 ) + isz };

                draw_picture( di->hDC, pp, &pr );
                IPicture_Release( pp );
            }
            else if (ic) { DrawIconEx( di->hDC, di->rcItem.left + S( 4 ), di->rcItem.top + S( 4 ), ic, isz, isz, 0, NULL, DI_NORMAL ); DestroyIcon( ic ); }
            else
            {
                HBRUSH ob = CreateSolidBrush( thm.hover );
                RECT pr = { di->rcItem.left + S( 4 ), di->rcItem.top + S( 4 ), di->rcItem.left + S( 4 ) + isz, di->rcItem.top + S( 4 ) + isz };

                FillRect( di->hDC, &pr, ob );
                DeleteObject( ob );
            }
            tr.left += isz + S( 16 );
            SetBkMode( di->hDC, TRANSPARENT );
            SetTextColor( di->hDC, thm.text );
            SelectObject( di->hDC, font_bold );
            DrawTextW( di->hDC, name[0] ? name : L"(name)", -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS );
            return TRUE;
        }
        if (f && k >= 0 && k < f->n && f->f[k].kind == FFK_IMAGE)
        {
            HBRUSH b = CreateSolidBrush( thm.bg );

            FillRect( di->hDC, &di->rcItem, b );
            DeleteObject( b );
            if (f->f[k].pic) draw_picture( di->hDC, f->f[k].pic, &di->rcItem );
            return TRUE;
        }
        break;
    }
    case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN: case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX:
        if (f && f->br)
        {
            SetTextColor( (HDC)wp, thm.text );
            SetBkColor( (HDC)wp, thm.bg );
            return (LRESULT)f->br;
        }
        break;
    case WM_COMMAND:
    {
        int id = LOWORD( wp );

        if (!f) break;
        if (id >= 200 && id < 200 + f->n && HIWORD( wp ) == EN_CHANGE)
        {
            int j;

            for (j = 0; j < f->n; j++)
                if (f->f[j].kind == FFK_IMAGE && f->f[j].hw && (f->f[j].link1 == id - 199 || f->f[j].link2 == id - 199)) InvalidateRect( f->f[j].hw, NULL, FALSE );
            return 0;
        }
        if (id >= 400 && id < 400 + f->n && HIWORD( wp ) == BN_CLICKED)
        {
            struct fa_field *fl = &f->f[id - 400];
            WCHAR p[MAX_PATH];
            int mode = fl->file;

            GetWindowTextW( fl->hw, p, MAX_PATH );
            if (mode == 0)                       /* a folder field: the folders and files are listed, "Open folder" picks */
            {
                if (fm_pick( h, 2, fl->label, NULL, p, p, MAX_PATH )) SetWindowTextW( fl->hw, p );
            }
            else                                 /* a file, or a file or folder: "Open file" and "Open folder" buttons */
            {
                BOOL pic = StrStrIW( fl->label, L"icon" ) || StrStrIW( fl->label, L"picture" ) || StrStrIW( fl->label, L"image" ) || StrStrIW( fl->label, L"photo" );

                if (fm_pick( h, mode == 2 || !pic ? 3 : 0, fl->label, pic ? fm_icon_filter : L"All files\0*.*\0", p, p, MAX_PATH )) SetWindowTextW( fl->hw, p );
            }
            return 0;
        }
        if (id == IDCANCEL) { f->result = 0; f->done = TRUE; DestroyWindow( h ); return 0; }
        if (id == IDOK) id = 11;
        if (id >= 11 && id <= 13)
        {
            fa_form_collect( f );
            if (f->check && !f->check( f, id - 10 )) return 0;
            f->result = id - 10;
            f->done = TRUE;
            DestroyWindow( h );
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (f) { f->result = 0; f->done = TRUE; }
        DestroyWindow( h );
        return 0;    case WM_DESTROY:
        if (f)
        {
            int k;

            for (k = 0; k < f->n; k++) if (f->f[k].kind == FFK_IMAGE && f->f[k].pic) { IPicture_Release( f->f[k].pic ); f->f[k].pic = NULL; }
        }
        PostThreadMessageW( GetCurrentThreadId(), WM_NULL, 0, 0 );
        break;
    }
    return DefWindowProcW( h, m, wp, lp );
}

static void fa_center( HWND wnd, HWND owner )
{
    RECT r, o;

    GetWindowRect( wnd, &r );
    if (owner && IsWindow( owner )) GetWindowRect( owner, &o ); else SystemParametersInfoW( SPI_GETWORKAREA, 0, &o, 0 );
    SetWindowPos( wnd, HWND_TOP, (o.left + o.right - (r.right - r.left)) / 2, (o.top + o.bottom - (r.bottom - r.top)) / 2, 0, 0, SWP_NOSIZE );
}

/* shows the form; returns the button number (1..3) or 0 when cancelled */
static int fa_form_run( HWND owner, struct fa_form *f )
{
    static BOOL reg;
    HWND w;

    fa_ui_init();
    if (!reg)
    {
        WNDCLASSEXW wc;

        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = fa_form_proc;
        wc.hInstance = fm_inst;
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
        wc.lpszClassName = L"WineFaForm";
        RegisterClassExW( &wc );
        reg = TRUE;
    }
    if (!f->width) f->width = S( 540 );
    f->done = FALSE; f->result = 0;
    f->br = CreateSolidBrush( thm.bg );
    w = CreateWindowExW( WS_EX_TOOLWINDOW, L"WineFaForm", f->title, WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, f->width, S( 200 ), owner, NULL, fm_inst, f );
    if (!w) { DeleteObject( f->br ); return 0; }
    fa_center( w, owner );
    { HWND old = fa_top; fa_top = w; run_modal( w, owner, &f->done ); fa_top = old; }
    DeleteObject( f->br );
    f->br = NULL;
    return f->result;
}

/* ------------------------------------------------------------------ */
/* a list window with a column of buttons (Games / Winlator / Rules)       */
/* ------------------------------------------------------------------ */
struct fa_lw
{
    const WCHAR *title, *note;
    const WCHAR *btn[10]; int nbtn;
    void (*fill)( HWND lb );
    void (*act)( HWND wnd, int btn, int sel );     /* btn = index in btn[]; sel = list index or -1 */
    BOOL done;
    HWND wnd, lb;
    HBRUSH br;
};

static LRESULT CALLBACK fa_lw_proc( HWND h, UINT m, WPARAM wp, LPARAM lp )
{
    struct fa_lw *l = (struct fa_lw *)GetWindowLongPtrW( h, GWLP_USERDATA );

    switch (m)
    {
    case WM_CREATE:
    {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        int i, mg = S( 14 ), lw = S( 330 ), bw = S( 200 ), y = mg;
        HWND c;

        l = (struct fa_lw *)cs->lpCreateParams;
        SetWindowLongPtrW( h, GWLP_USERDATA, (LONG_PTR)l );
        l->wnd = h;
        if (l->note)
        {
            c = CreateWindowExW( 0, L"STATIC", l->note, WS_CHILD | WS_VISIBLE, mg, y, lw + bw + S( 10 ), S( 36 ), h, NULL, fm_inst, NULL );
            SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
            y += S( 40 );
        }
        l->lb = CreateWindowExW( WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                 mg, y, lw, S( 340 ), h, (HMENU)(INT_PTR)100, fm_inst, NULL );
        SendMessageW( l->lb, WM_SETFONT, (WPARAM)font_ui, TRUE );
        for (i = 0; i < l->nbtn; i++)
        {
            c = CreateWindowExW( 0, L"BUTTON", l->btn[i], WS_CHILD | WS_VISIBLE | WS_TABSTOP | (i == 0 ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                                 mg + lw + S( 10 ), y + i * S( 32 ), bw, S( 28 ), h, (HMENU)(INT_PTR)(110 + i), fm_inst, NULL );
            SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        }
        c = CreateWindowExW( 0, L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE | WS_TABSTOP, mg + lw + S( 10 ), y + S( 340 ) - S( 28 ), bw, S( 28 ), h, (HMENU)IDCANCEL, fm_inst, NULL );
        SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        if (l->fill) l->fill( l->lb );
        SendMessageW( l->lb, LB_SETCURSEL, 0, 0 );
        {
            RECT r;

            SetRect( &r, 0, 0, mg * 2 + lw + bw + S( 10 ), y + S( 340 ) + mg );
            AdjustWindowRectEx( &r, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_TOOLWINDOW );
            SetWindowPos( h, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER );
        }
        return 0;
    }
    case WM_ERASEBKGND:
    {
        RECT r;
        HBRUSH b = CreateSolidBrush( thm.bg );

        GetClientRect( h, &r );
        FillRect( (HDC)wp, &r, b );
        DeleteObject( b );
        return 1;
    }
    case WM_CTLCOLORSTATIC: case WM_CTLCOLORLISTBOX: case WM_CTLCOLORBTN:
        if (l && l->br)
        {
            SetTextColor( (HDC)wp, thm.text );
            SetBkColor( (HDC)wp, thm.bg );
            return (LRESULT)l->br;
        }
        break;
    case WM_COMMAND:
    {
        int id = LOWORD( wp );

        if (!l) break;
        if (id == 100 && HIWORD( wp ) == LBN_DBLCLK) { l->act( h, 0, (int)SendMessageW( l->lb, LB_GETCURSEL, 0, 0 ) ); return 0; }
        if (id >= 110 && id < 110 + l->nbtn)
        {
            int sel = (int)SendMessageW( l->lb, LB_GETCURSEL, 0, 0 );

            l->act( h, id - 110, sel );
            SendMessageW( l->lb, LB_RESETCONTENT, 0, 0 );
            if (l->fill) l->fill( l->lb );
            SendMessageW( l->lb, LB_SETCURSEL, sel >= 0 ? sel : 0, 0 );
            return 0;
        }
        if (id == IDOK) { l->act( h, 0, (int)SendMessageW( l->lb, LB_GETCURSEL, 0, 0 ) ); return 0; }
        if (id == IDCANCEL) { l->done = TRUE; DestroyWindow( h ); return 0; }
        break;
    }
    case WM_CLOSE:
        if (l) l->done = TRUE;
        DestroyWindow( h );
        return 0;    case WM_DESTROY:
        PostThreadMessageW( GetCurrentThreadId(), WM_NULL, 0, 0 );
        break;
    }
    return DefWindowProcW( h, m, wp, lp );
}

static void fa_lw_run( HWND owner, struct fa_lw *l )
{
    static BOOL reg;
    HWND w;

    fa_ui_init();
    if (!reg)
    {
        WNDCLASSEXW wc;

        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = fa_lw_proc;
        wc.hInstance = fm_inst;
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
        wc.lpszClassName = L"WineFaList";
        RegisterClassExW( &wc );
        reg = TRUE;
    }
    l->done = FALSE;
    l->br = CreateSolidBrush( thm.bg );
    w = CreateWindowExW( WS_EX_TOOLWINDOW, L"WineFaList", l->title, WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, S( 640 ), S( 480 ), owner, NULL, fm_inst, l );
    if (!w) { DeleteObject( l->br ); return; }
    fa_center( w, owner );
    { HWND old = fa_top; fa_top = w; run_modal( w, owner, &l->done ); fa_top = old; }
    DeleteObject( l->br );
    l->br = NULL;
}

/* ------------------------------------------------------------------ */
/* zip helpers used by the formats below                                   */
/* ------------------------------------------------------------------ */

/* manifest text of a zip (stored or deflated), as UTF-16 text in a malloc'd buffer */
static WCHAR *fa_zip_text( const WCHAR *zip, const char *entry )
{
    char *u = zip_read_stored( zip, entry );
    WCHAR *w;
    int n;

    if (!u) return NULL;
    n = MultiByteToWideChar( CP_UTF8, 0, u, -1, NULL, 0 );
    w = malloc( (n + 2) * sizeof(WCHAR) );
    if (w) MultiByteToWideChar( CP_UTF8, 0, u, -1, w, n + 1 );
    free( u );
    return w;
}

/* next line of a text (in place); returns NULL at the end */
static WCHAR *fa_next_line( WCHAR **pos )
{
    WCHAR *s = *pos, *nl;
    int l;

    if (!s || !*s) return NULL;
    nl = wcschr( s, '\n' );
    if (nl) { *nl = 0; *pos = nl + 1; } else *pos = s + lstrlenW( s );
    l = lstrlenW( s );
    if (l && s[l - 1] == '\r') s[l - 1] = 0;
    return s;
}

static void fa_text_to_utf8( const WCHAR *w, char **out )
{
    int n = WideCharToMultiByte( CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL );

    *out = malloc( n + 2 );
    if (*out) WideCharToMultiByte( CP_UTF8, 0, w, -1, *out, n + 1, NULL, NULL );
}

/* a note typed by the user is stored on one line with \n escapes (as FileAngel does) */
static void fa_note_escape( const WCHAR *in, WCHAR *out, int cap )
{
    int k = 0;

    for (; *in && k < cap - 2; in++)
    {
        if (*in == '\r') continue;
        if (*in == '\n') { out[k++] = '\\'; out[k++] = 'n'; }
        else out[k++] = *in;
    }
    out[k] = 0;
}

static void fa_note_unescape( WCHAR *s )
{
    WCHAR *r = s, *w = s;

    for (; *r; r++)
    {
        if (r[0] == '\\' && r[1] == 'n') { *w++ = '\n'; r++; }
        else *w++ = *r;
    }
    *w = 0;
}

static void fa_stamp( WCHAR *o )
{
    SYSTEMTIME st;

    GetLocalTime( &st );
    wsprintfW( o, L"%04d%02d%02d_%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute );
}

static void fa_clean_name( WCHAR *n )
{
    WCHAR *c;
    int l;

    for (c = n; *c; c++) if (wcschr( L"\\/:*?\"<>|", *c )) *c = '_';
    l = lstrlenW( n );
    while (l && (n[l - 1] == ' ' || n[l - 1] == '.')) n[--l] = 0;
    if (!n[0]) lstrcpyW( n, L"backup" );
}

/* the file ends up in the Recycle Bin (or is gone if there is none) */
static BOOL fa_trash( const WCHAR *path )
{
    WCHAR buf[MAX_PATH + 2];
    SHFILEOPSTRUCTW op;

    memset( buf, 0, sizeof(buf) );
    lstrcpynW( buf, path, MAX_PATH );
    memset( &op, 0, sizeof(op) );
    op.wFunc = FO_DELETE;
    op.pFrom = buf;
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    return SHFileOperationW( &op ) == 0;
}

static void fa_delete_tree( const WCHAR *path )
{
    WCHAR buf[MAX_PATH + 2];
    SHFILEOPSTRUCTW op;

    memset( buf, 0, sizeof(buf) );
    lstrcpynW( buf, path, MAX_PATH );
    memset( &op, 0, sizeof(op) );
    op.wFunc = FO_DELETE;
    op.pFrom = buf;
    op.fFlags = FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    SHFileOperationW( &op );
}

typedef unsigned short WL;   /* UTF-16 unit */
typedef struct { unsigned h[8]; unsigned long long len; unsigned char buf[64]; int n; } WSha;
static const unsigned WSK[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
static unsigned wrr(unsigned x, int n) { return (x >> n) | (x << (32 - n)); }
static void wsha_block(WSha *c, const unsigned char *p) {
    unsigned w[64], a, b, cc, d, e, f, g, h, t1, t2; int i;
    for (i = 0; i < 16; i++) w[i] = ((unsigned)p[4 * i] << 24) | ((unsigned)p[4 * i + 1] << 16) | ((unsigned)p[4 * i + 2] << 8) | p[4 * i + 3];
    for (i = 16; i < 64; i++) { unsigned s0 = wrr(w[i - 15], 7) ^ wrr(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = wrr(w[i - 2], 17) ^ wrr(w[i - 2], 19) ^ (w[i - 2] >> 10); w[i] = w[i - 16] + s0 + w[i - 7] + s1; }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (i = 0; i < 64; i++) { t1 = h + (wrr(e, 6) ^ wrr(e, 11) ^ wrr(e, 25)) + ((e & f) ^ (~e & g)) + WSK[i] + w[i]; t2 = (wrr(a, 2) ^ wrr(a, 13) ^ wrr(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc)); h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2; }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}
static void wsha_init(WSha *c) { static const unsigned iv[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 }; memcpy(c->h, iv, sizeof iv); c->len = 0; c->n = 0; }
static void wsha_add(WSha *c, const void *data, size_t n) {
    const unsigned char *p = (const unsigned char *)data; c->len += n;
    while (n) { size_t k = 64 - (size_t)c->n; if (k > n) k = n; memcpy(c->buf + c->n, p, k); c->n += (int)k; p += k; n -= k; if (c->n == 64) { wsha_block(c, c->buf); c->n = 0; } }
}
static void wsha_end(WSha *c, unsigned char out[32]) {
    unsigned long long bits = c->len * 8; unsigned char pad = 0x80; wsha_add(c, &pad, 1); pad = 0; while (c->n != 56) wsha_add(c, &pad, 1);
    unsigned char lb[8]; for (int i = 0; i < 8; i++) lb[i] = (unsigned char)(bits >> (56 - 8 * i)); wsha_add(c, lb, 8);
    for (int i = 0; i < 8; i++) { out[4 * i] = (unsigned char)(c->h[i] >> 24); out[4 * i + 1] = (unsigned char)(c->h[i] >> 16); out[4 * i + 2] = (unsigned char)(c->h[i] >> 8); out[4 * i + 3] = (unsigned char)c->h[i]; }
}
typedef struct { WSha in, out; } WHmac;
static void whmac_init(WHmac *h, const unsigned char *key, size_t kl) {
    unsigned char k[64], ip[64], op[64]; memset(k, 0, 64); if (kl > 64) { WSha t; wsha_init(&t); wsha_add(&t, key, kl); wsha_end(&t, k); } else memcpy(k, key, kl);
    for (int i = 0; i < 64; i++) { ip[i] = k[i] ^ 0x36; op[i] = k[i] ^ 0x5c; } wsha_init(&h->in); wsha_add(&h->in, ip, 64); wsha_init(&h->out); wsha_add(&h->out, op, 64);
}
static void whmac_add(WHmac *h, const void *d, size_t n) { wsha_add(&h->in, d, n); }
static void whmac_end(WHmac *h, unsigned char out[32]) { unsigned char t[32]; wsha_end(&h->in, t); wsha_add(&h->out, t, 32); wsha_end(&h->out, out); }
static void whmac_once(const unsigned char *key, size_t kl, const void *d, size_t n, unsigned char out[32]) { WHmac h; whmac_init(&h, key, kl); whmac_add(&h, d, n); whmac_end(&h, out); }
static void wpbkdf2(const unsigned char *pw, size_t pl, const unsigned char *salt, size_t sl, unsigned iter, unsigned char out[32]) {
    WHmac base; whmac_init(&base, pw, pl); unsigned char u[32], t[32], one[4] = { 0, 0, 0, 1 }; WHmac h = base; whmac_add(&h, salt, sl); whmac_add(&h, one, 4); whmac_end(&h, u); memcpy(t, u, 32);
    for (unsigned i = 1; i < iter; i++) { h = base; whmac_add(&h, u, 32); whmac_end(&h, u); for (int k = 0; k < 32; k++) t[k] ^= u[k]; }
    memcpy(out, t, 32);
}
static unsigned char WSB[256]; static int wsb_ok;
static unsigned char wxt(unsigned char x) { return (unsigned char)((x << 1) ^ ((x & 0x80) ? 0x1B : 0)); }
static void waes_tab(void) {
    if (wsb_ok) return; unsigned char p = 1, q = 1;
    do { p = (unsigned char)(p ^ (p << 1) ^ ((p & 0x80) ? 0x1B : 0)); q ^= (unsigned char)(q << 1); q ^= (unsigned char)(q << 2); q ^= (unsigned char)(q << 4); if (q & 0x80) q ^= 0x09;
         unsigned char x = (unsigned char)(q ^ ((q << 1) | (q >> 7)) ^ ((q << 2) | (q >> 6)) ^ ((q << 3) | (q >> 5)) ^ ((q << 4) | (q >> 4))); WSB[p] = (unsigned char)(x ^ 0x63); } while (p != 1);
    WSB[0] = 0x63; wsb_ok = 1;
}
typedef struct { unsigned char rk[240]; } WAes;
static void waes_key(WAes *a, const unsigned char key[32]) {
    waes_tab(); memcpy(a->rk, key, 32); unsigned char rcon = 1;
    for (int i = 8; i < 60; i++) { unsigned char t[4]; memcpy(t, a->rk + 4 * (i - 1), 4);
        if (i % 8 == 0) { unsigned char s = t[0]; t[0] = (unsigned char)(WSB[t[1]] ^ rcon); t[1] = WSB[t[2]]; t[2] = WSB[t[3]]; t[3] = WSB[s]; rcon = wxt(rcon); }
        else if (i % 8 == 4) { for (int k = 0; k < 4; k++) t[k] = WSB[t[k]]; }
        for (int k = 0; k < 4; k++) a->rk[4 * i + k] = (unsigned char)(a->rk[4 * (i - 8) + k] ^ t[k]); }
}
static void waes_enc(const WAes *a, const unsigned char in[16], unsigned char out[16]) {
    unsigned char s[16], t[16]; int r, i, c; for (i = 0; i < 16; i++) s[i] = (unsigned char)(in[i] ^ a->rk[i]);
    for (r = 1; r <= 14; r++) {
        for (i = 0; i < 16; i++) s[i] = WSB[s[i]];
        for (c = 0; c < 4; c++) for (i = 0; i < 4; i++) t[4 * c + i] = s[4 * ((c + i) & 3) + i];
        if (r < 14) for (c = 0; c < 4; c++) { unsigned char *q = t + 4 * c, a0 = q[0], a1 = q[1], a2 = q[2], a3 = q[3], x = (unsigned char)(a0 ^ a1 ^ a2 ^ a3); q[0] = (unsigned char)(a0 ^ x ^ wxt((unsigned char)(a0 ^ a1))); q[1] = (unsigned char)(a1 ^ x ^ wxt((unsigned char)(a1 ^ a2))); q[2] = (unsigned char)(a2 ^ x ^ wxt((unsigned char)(a2 ^ a3))); q[3] = (unsigned char)(a3 ^ x ^ wxt((unsigned char)(a3 ^ a0))); }
        for (i = 0; i < 16; i++) s[i] = (unsigned char)(t[i] ^ a->rk[16 * r + i]);
    }
    memcpy(out, s, 16);
}
typedef struct { WAes a; unsigned char ctr[16], ks[16]; int p; } WCtr;
static void wctr_init(WCtr *c, const unsigned char key[32], const unsigned char nonce[16]) { waes_key(&c->a, key); memcpy(c->ctr, nonce, 16); c->p = 16; }
static void wctr_crypt(WCtr *c, unsigned char *d, size_t n) {
    for (size_t i = 0; i < n; i++) { if (c->p == 16) { waes_enc(&c->a, c->ctr, c->ks); for (int k = 15; k >= 0; k--) if (++c->ctr[k]) break; c->p = 0; } d[i] ^= c->ks[c->p++]; }
}
/* ---- container ---- */
#define WEL_MAGIC "FAWEL001"
#define WEL_ITER 100000u
typedef struct { int (*wr)(void *, const void *, size_t); void *cx; } WelSink;
typedef struct { size_t (*rd)(void *, void *, size_t); void *cx; } WelSrc;
static size_t wl_len(const WL *s) { size_t n = 0; while (s && s[n]) n++; return n; }
static void wel_keys(const unsigned char K[32], unsigned char kenc[32], unsigned char kmac[32]) { whmac_once(K, 32, "enc", 3, kenc); whmac_once(K, 32, "mac", 3, kmac); }
static void wel_pad(const WL *secret, const unsigned char salt[16], unsigned iter, unsigned char pad[32]) {   /* the wrapping pad made from a password / the answers */
    unsigned char dk[32]; wpbkdf2((const unsigned char *)secret, wl_len(secret) * 2, salt, 16, iter, dk); whmac_once(dk, 32, "wrap", 4, pad);
}
typedef struct { WCtr c; WHmac mac; WelSink sk; } WelEnc;
/* rnd: 128 random bytes (K 32, salt_pw 16, salt_ans 16, nonce 16, spare wrap for "no questions" 32, spare 16) */
static int wel_enc_begin(WelEnc *e, WelSink sk, const WL *pw, const WL *ans, int nq, const WL *const *qs, const unsigned char rnd[128]) {
    unsigned char hb[1100]; int n = 0, i; const unsigned char *K = rnd, *sp = rnd + 32, *sa = rnd + 48, *nonce = rnd + 64; unsigned char pad[32], kenc[32], kmac[32];
    memcpy(hb + n, WEL_MAGIC, 8); n += 8; hb[n++] = (unsigned char)WEL_ITER; hb[n++] = (unsigned char)(WEL_ITER >> 8); hb[n++] = (unsigned char)(WEL_ITER >> 16); hb[n++] = (unsigned char)(WEL_ITER >> 24);
    memcpy(hb + n, sp, 16); n += 16; memcpy(hb + n, sa, 16); n += 16; memcpy(hb + n, nonce, 16); n += 16;
    wel_pad(pw, sp, WEL_ITER, pad); for (i = 0; i < 32; i++) hb[n + i] = (unsigned char)(K[i] ^ pad[i]); n += 32;
    if (nq > 0 && ans && ans[0]) { wel_pad(ans, sa, WEL_ITER, pad); for (i = 0; i < 32; i++) hb[n + i] = (unsigned char)(K[i] ^ pad[i]); } else { nq = 0; memcpy(hb + n, rnd + 80, 32); } n += 32;
    whmac_once(K, 32, "verify", 6, hb + n); n += 32;
    hb[n++] = (unsigned char)nq; for (i = 0; i < nq; i++) { size_t l = wl_len(qs[i]); if (l > 120) l = 120; hb[n++] = (unsigned char)l; hb[n++] = (unsigned char)(l >> 8); memcpy(hb + n, qs[i], l * 2); n += (int)(l * 2); }
    wel_keys(K, kenc, kmac); wctr_init(&e->c, kenc, nonce); whmac_init(&e->mac, kmac, 32); whmac_add(&e->mac, hb, (size_t)n); e->sk = sk; return sk.wr(sk.cx, hb, (size_t)n);
}
static int wel_enc_put(WelEnc *e, const unsigned char *p, size_t n) {
    unsigned char b[4096]; while (n) { size_t k = n > sizeof b ? sizeof b : n; memcpy(b, p, k); wctr_crypt(&e->c, b, k); whmac_add(&e->mac, b, k); if (!e->sk.wr(e->sk.cx, b, k)) return 0; p += k; n -= k; } return 1;
}
static int wel_enc_end(WelEnc *e) { unsigned char t[32]; whmac_end(&e->mac, t); return e->sk.wr(e->sk.cx, t, 32); }
typedef struct { WL q[3][121]; int nq; unsigned iter; unsigned char salt_pw[16], salt_ans[16], nonce[16], wrap_pw[32], wrap_ans[32], verify[32], hdr[1100]; int hlen; } WelHdr;
static int wel_rd_all(WelSrc *s, unsigned char *p, size_t n) { return s->rd(s->cx, p, n) == n; }
static int wel_read_header(WelSrc *s, WelHdr *h) {
    unsigned char *b = h->hdr; int n = 0; memset(h->q, 0, sizeof h->q);
    if (!wel_rd_all(s, b, 157)) return 0; n = 157; if (memcmp(b, WEL_MAGIC, 8)) return 0;
    h->iter = (unsigned)b[8] | ((unsigned)b[9] << 8) | ((unsigned)b[10] << 16) | ((unsigned)b[11] << 24); if (h->iter < 1000 || h->iter > 5000000) return 0;
    memcpy(h->salt_pw, b + 12, 16); memcpy(h->salt_ans, b + 28, 16); memcpy(h->nonce, b + 44, 16); memcpy(h->wrap_pw, b + 60, 32); memcpy(h->wrap_ans, b + 92, 32); memcpy(h->verify, b + 124, 32); h->nq = b[156]; if (h->nq > 3) return 0;
    for (int i = 0; i < h->nq; i++) { if (!wel_rd_all(s, b + n, 2)) return 0; unsigned l = (unsigned)b[n] | ((unsigned)b[n + 1] << 8); n += 2; if (l > 120 || n + (int)l * 2 > (int)sizeof h->hdr) return 0; if (l && !wel_rd_all(s, b + n, l * 2)) return 0; memcpy(h->q[i], b + n, l * 2); h->q[i][l] = 0; n += (int)l * 2; }
    h->hlen = n; return 1;
}
static int wel_ct_eq(const unsigned char *a, const unsigned char *b, int n) { unsigned char d = 0; for (int i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]); return d == 0; }
static int wel_unwrap(const WelHdr *h, const WL *secret, int by_answers, unsigned char K[32]) {
    unsigned char pad[32], chk[32]; wel_pad(secret, by_answers ? h->salt_ans : h->salt_pw, h->iter, pad); const unsigned char *w = by_answers ? h->wrap_ans : h->wrap_pw;
    for (int i = 0; i < 32; i++) K[i] = (unsigned char)(w[i] ^ pad[i]); whmac_once(K, 32, "verify", 6, chk); return wel_ct_eq(chk, h->verify, 32);
}
typedef struct { WCtr c; WHmac mac; WelSrc s; unsigned long long left; } WelDec;
static void wel_dec_begin(WelDec *d, WelSrc s, const WelHdr *h, const unsigned char K[32], unsigned long long total) {
    unsigned char kenc[32], kmac[32]; wel_keys(K, kenc, kmac); wctr_init(&d->c, kenc, h->nonce); whmac_init(&d->mac, kmac, 32); whmac_add(&d->mac, h->hdr, (size_t)h->hlen); d->s = s; d->left = total > (unsigned long long)h->hlen + 32 ? total - h->hlen - 32 : 0;
}
static int wel_dec_get(WelDec *d, unsigned char *out, size_t n) {
    if ((unsigned long long)n > d->left) return 0; size_t got = 0; while (got < n) { size_t k = n - got > 4096 ? 4096 : n - got; if (d->s.rd(d->s.cx, out + got, k) != k) return 0; whmac_add(&d->mac, out + got, k); wctr_crypt(&d->c, out + got, k); got += k; } d->left -= n; return 1;
}
static int wel_dec_end(WelDec *d) { unsigned char t[32], tag[32]; if (d->left) return 0; if (d->s.rd(d->s.cx, tag, 32) != 32) return 0; whmac_end(&d->mac, t); return wel_ct_eq(t, tag, 32); }


/* ---- .wel glue: files, folders, dialogs ---- */
static void wel_random( unsigned char *p, int n )
{
    typedef BOOLEAN (WINAPI *RGR)( PVOID, ULONG );
    HMODULE a = LoadLibraryW( L"advapi32.dll" );
    RGR f = a ? (RGR)GetProcAddress( a, "SystemFunction036" ) : NULL;
    int ok = f && f( p, (ULONG)n );

    if (!ok)
    {
        LARGE_INTEGER q;
        unsigned x;
        int i;

        QueryPerformanceCounter( &q );
        x = (unsigned)q.LowPart ^ GetTickCount() ^ ((unsigned)GetCurrentProcessId() << 7);
        for (i = 0; i < n; i++) { x = x * 1664525u + 1013904223u; x ^= (unsigned)GetTickCount() >> (i & 7); p[i] = (unsigned char)(x >> 17); }
    }
}

typedef struct { HANDLE h; } WFh;
static int wel_w( void *cx, const void *p, size_t n )
{
    const unsigned char *q = p;
    DWORD w;

    while (n)
    {
        DWORD k = n > (1u << 20) ? (1u << 20) : (DWORD)n;

        if (!WriteFile( ((WFh *)cx)->h, q, k, &w, NULL ) || w != k) return 0;
        q += k; n -= k;
    }
    return 1;
}
static size_t wel_r( void *cx, void *p, size_t n )
{
    DWORD g = 0;

    if (!ReadFile( ((WFh *)cx)->h, p, (DWORD)n, &g, NULL )) return 0;
    return g;
}
static int wel_put( WelEnc *e, const void *p, size_t n ) { return wel_enc_put( e, p, n ); }

static int wel_hdr_entry( WelEnc *e, int type, const WCHAR *rel, unsigned long long size )
{
    unsigned char b[3];
    size_t l = (size_t)lstrlenW( rel );

    if (l == 0 || l > 400) return 0;
    b[0] = (unsigned char)type; b[1] = (unsigned char)l; b[2] = (unsigned char)(l >> 8);
    if (!wel_put( e, b, 3 ) || !wel_put( e, rel, l * 2 )) return 0;
    if (type == 1)
    {
        unsigned char sb[8];
        int i;

        for (i = 0; i < 8; i++) sb[i] = (unsigned char)(size >> (8 * i));
        return wel_put( e, sb, 8 );
    }
    return 1;
}

static int wel_pack_file( WelEnc *e, const WCHAR *full, const WCHAR *rel )
{
    HANDLE h = CreateFileW( full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL );
    LARGE_INTEGER sz;
    unsigned char *buf;
    unsigned long long left;
    int ok;

    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!GetFileSizeEx( h, &sz )) { CloseHandle( h ); return 0; }
    ok = wel_hdr_entry( e, 1, rel, (unsigned long long)sz.QuadPart );
    buf = malloc( 65536 );
    if (!buf) ok = 0;
    left = (unsigned long long)sz.QuadPart;
    while (ok && left)
    {
        DWORD k = left > 65536 ? 65536 : (DWORD)left, g = 0;

        if (!ReadFile( h, buf, k, &g, NULL ) || g != k) { ok = 0; break; }
        if (!wel_put( e, buf, g )) { ok = 0; break; }
        left -= g;
    }
    free( buf );
    CloseHandle( h );
    return ok;
}

static int wel_pack_tree( WelEnc *e, const WCHAR *dir, const WCHAR *rel, int depth )
{
    WCHAR pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int ok = 1;

    if (depth > 40) return 1;
    path_join( pat, dir, L"*" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE) return 1;
    do
    {
        WCHAR full[MAX_PATH], rl[460];

        if (!wcscmp( fd.cFileName, L"." ) || !wcscmp( fd.cFileName, L".." )) continue;
        path_join( full, dir, fd.cFileName );
        wsprintfW( rl, L"%s\\%s", rel, fd.cFileName );
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            if (!wel_hdr_entry( e, 2, rl, 0 ) || !wel_pack_tree( e, full, rl, depth + 1 )) { ok = 0; break; }
        }
        else if (!wel_pack_file( e, full, rl )) { ok = 0; break; }
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
    return ok;
}

static int wel_lock_one( const WCHAR *src, const WCHAR *pw, const WCHAR *ans, int nq, const WL *const *qs )
{
    WCHAR out[MAX_PATH], nm[MAX_PATH], par[MAX_PATH];
    HANDLE hf;
    unsigned char rnd[128];
    WFh fh;
    WelSink sk;
    WelEnc e;
    int ok;

    fa_parent( src, par );
    unique_name( par, PathFindFileNameW( src ), L".wel", nm );
    path_join( out, par, nm );
    hf = CreateFileW( out, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL );
    if (hf == INVALID_HANDLE_VALUE) return 0;
    wel_random( rnd, 128 );
    fh.h = hf; sk.wr = wel_w; sk.cx = &fh;
    ok = wel_enc_begin( &e, sk, (const WL *)pw, (const WL *)ans, nq, qs, rnd );
    if (ok)
    {
        if (dir_exists_w( src )) ok = wel_hdr_entry( &e, 2, PathFindFileNameW( src ), 0 ) && wel_pack_tree( &e, src, PathFindFileNameW( src ), 0 );
        else ok = wel_pack_file( &e, src, PathFindFileNameW( src ) );
    }
    if (ok) { unsigned char z = 0; ok = wel_put( &e, &z, 1 ) && wel_enc_end( &e ); }
    CloseHandle( hf );
    if (!ok) DeleteFileW( out );
    memset( rnd, 0, sizeof(rnd) );
    return ok;
}

static int wel_safe_rel( const WCHAR *r )
{
    const WCHAR *p;

    if (!r[0] || r[0] == '\\' || r[0] == '/' || wcschr( r, ':' ) || wcspbrk( r, L"*?\"<>|" )) return 0;
    for (p = r; *p;)
    {
        const WCHAR *e = p;
        int l;

        while (*e && *e != '\\' && *e != '/') e++;
        l = (int)(e - p);
        if (l == 0 || (l == 1 && p[0] == '.') || (l == 2 && p[0] == '.' && p[1] == '.')) return 0;
        p = *e ? e + 1 : e;
    }
    return 1;
}

/* 1 ok, 0 damaged, -1 data written but the integrity check failed */
static int wel_extract( const WCHAR *file, const WelHdr *h, const unsigned char K[32], const WCHAR *destdir, int *okc, int *skipped )
{
    HANDLE hf = CreateFileW( file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL );
    LARGE_INTEGER tot, pos;
    WFh fh;
    WelSrc sr;
    WelDec d;
    WCHAR top_from[260], top_to[260];
    unsigned char *buf;
    int ok = 1, r;

    if (hf == INVALID_HANDLE_VALUE) return 0;
    if (!GetFileSizeEx( hf, &tot )) { CloseHandle( hf ); return 0; }
    pos.QuadPart = h->hlen;
    SetFilePointerEx( hf, pos, NULL, FILE_BEGIN );
    fh.h = hf; sr.rd = wel_r; sr.cx = &fh;
    wel_dec_begin( &d, sr, h, K, (unsigned long long)tot.QuadPart );
    top_from[0] = top_to[0] = 0;
    buf = malloc( 65536 );
    if (!buf) { CloseHandle( hf ); return 0; }
    for (;;)
    {
        unsigned char tb, lb[2];
        unsigned len;
        WCHAR rel[420], rel2[700], full[MAX_PATH];
        unsigned long long size = 0, left;
        int safe;
        HANDLE ho = INVALID_HANDLE_VALUE;

        if (!wel_dec_get( &d, &tb, 1 )) { ok = 0; break; }
        if (tb == 0) break;
        if ((tb != 1 && tb != 2) || !wel_dec_get( &d, lb, 2 )) { ok = 0; break; }
        len = lb[0] | ((unsigned)lb[1] << 8);
        if (len == 0 || len > 400) { ok = 0; break; }
        if (!wel_dec_get( &d, (unsigned char *)rel, len * 2 )) { ok = 0; break; }
        rel[len] = 0;
        if (tb == 1)
        {
            unsigned char sb[8];
            int i;

            if (!wel_dec_get( &d, sb, 8 )) { ok = 0; break; }
            for (i = 7; i >= 0; i--) size = (size << 8) | sb[i];
        }
        safe = wel_safe_rel( rel );
        rel2[0] = 0; full[0] = 0;
        if (safe)
        {
            const WCHAR *sl = wcschr( rel, '\\' );
            int tl;
            WCHAR comp[260];

            if (!sl) sl = wcschr( rel, '/' );
            tl = sl ? (int)(sl - rel) : lstrlenW( rel );
            if (tl >= 260) safe = 0;
            else
            {
                memcpy( comp, rel, tl * sizeof(WCHAR) );
                comp[tl] = 0;
                if (!top_from[0])
                {
                    WCHAR t[MAX_PATH];

                    lstrcpyW( top_from, comp );
                    path_join( t, destdir, comp );
                    if (fa_exists( t ))
                    {
                        WCHAR base[MAX_PATH], *ext, cand[MAX_PATH];

                        lstrcpynW( base, comp, MAX_PATH );
                        ext = PathFindExtensionW( base );
                        { WCHAR e2[64]; lstrcpynW( e2, ext, 64 ); *ext = 0; unique_name( destdir, base, e2, cand ); }
                        lstrcpyW( top_to, cand );
                    }
                    else lstrcpyW( top_to, comp );
                }
                if (!wcscmp( comp, top_from ))
                {
                    wsprintfW( rel2, L"%s%s", top_to, sl ? sl : L"" );
                    path_join( full, destdir, rel2 );
                }
                else safe = 0;
            }
        }
        if (tb == 2) { if (safe) SHCreateDirectoryExW( NULL, full, NULL ); continue; }
        if (safe)
        {
            WCHAR par[MAX_PATH];

            fa_parent( full, par );
            SHCreateDirectoryExW( NULL, par, NULL );
            ho = CreateFileW( full, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
        }
        left = size;
        while (left)
        {
            size_t k = left > 65536 ? 65536 : (size_t)left;

            if (!wel_dec_get( &d, buf, k )) { ok = 0; break; }
            if (ho != INVALID_HANDLE_VALUE) { DWORD w; WriteFile( ho, buf, (DWORD)k, &w, NULL ); }
            left -= k;
        }
        if (ho != INVALID_HANDLE_VALUE) CloseHandle( ho );
        if (!ok) break;
        if (safe) (*okc)++; else (*skipped)++;
    }
    r = ok ? (wel_dec_end( &d ) ? 1 : -1) : 0;
    free( buf );
    CloseHandle( hf );
    return r;
}

/* case and outer spaces do not matter in security answers */
static void wel_norm_answer( WCHAR *o, int cap, const WCHAR *a )
{
    WCHAR *s;
    int l;

    lstrcpynW( o, a, cap );
    l = lstrlenW( o );
    while (l && o[l - 1] == ' ') o[--l] = 0;
    s = o;
    while (*s == ' ') s++;
    if (s != o) memmove( o, s, (lstrlenW( s ) + 1) * sizeof(WCHAR) );
    CharLowerBuffW( o, lstrlenW( o ) );
}

/* ---- lock dialog ---- */
static struct { WCHAR pw[100], pw2[100], q[2][121], a[2][100]; int del; } g_wl;

static BOOL wel_lock_check( struct fa_form *f, int btn )
{
    int i, used = 0;

    if (btn != 1) return TRUE;
    if (lstrlenW( g_wl.pw ) < 4) { MessageBoxW( fa_top, L"The password needs at least 4 characters.", L"Lock", MB_OK | MB_ICONWARNING ); return FALSE; }
    if (wcscmp( g_wl.pw, g_wl.pw2 )) { MessageBoxW( fa_top, L"The two passwords are different.", L"Lock", MB_OK | MB_ICONWARNING ); return FALSE; }
    for (i = 0; i < 2; i++)
    {
        int hq = g_wl.q[i][0] != 0, ha = g_wl.a[i][0] != 0;

        if (hq != ha) { MessageBoxW( fa_top, L"Each security question needs an answer (or clear both).", L"Lock", MB_OK | MB_ICONWARNING ); return FALSE; }
        if (hq && ha) used++;
    }
    if (!used && MessageBoxW( fa_top, L"No security question is set.\n\nIf you forget the password, the locked data can NEVER be opened again.\n\nLock anyway?",
                              L"Lock", MB_YESNO | MB_ICONWARNING ) != IDYES) return FALSE;
    return TRUE;
}

static void wel_lock_cmd( void )
{
    WCHAR (*list)[MAX_PATH];
    int n = 0, i, cap = max( 1, sel_count ), res;
    WCHAR head[300];
    struct fa_field fl[9];
    struct fa_form f;

    if (!cur_path[0]) { fa_say( L"Open a folder and select the files or folders to lock.", MB_ICONINFORMATION ); return; }
    list = malloc( cap * sizeof(*list) );
    if (!list) return;
    for (i = next_selected( -1 ); i >= 0 && n < cap; i = next_selected( i ))
    {
        WCHAR p[MAX_PATH];

        if (selected_path( i, p ) && lstrcmpiW( PathFindExtensionW( p ), L".wel" )) lstrcpyW( list[n++], p );
    }
    if (!n) { free( list ); fa_say( L"Select the files or folders to lock first.", MB_ICONINFORMATION ); return; }

    memset( &g_wl, 0, sizeof(g_wl) );
    g_wl.del = 1;
    lstrcpyW( g_wl.q[0], L"What was the name of your first pet?" );
    lstrcpyW( g_wl.q[1], L"In which city were you born?" );
    wsprintfW( head, L"%d item(s) will be encrypted (AES-256) into .wel files. Without the password - or the answers to the security questions - nobody can open them.", n );
    memset( fl, 0, sizeof(fl) );
    fl[0].kind = FFK_NOTE; fl[0].label = head;
    fl[1].kind = FFK_PASS; fl[1].label = L"Password (at least 4 characters)"; fl[1].buf = g_wl.pw; fl[1].cap = 100;
    fl[2].kind = FFK_PASS; fl[2].label = L"Repeat the password"; fl[2].buf = g_wl.pw2; fl[2].cap = 100;
    fl[3].kind = FFK_EDIT; fl[3].label = L"Security question 1 (optional - opens the file if you forget the password)"; fl[3].buf = g_wl.q[0]; fl[3].cap = 121;
    fl[4].kind = FFK_PASS; fl[4].label = L"Answer 1"; fl[4].buf = g_wl.a[0]; fl[4].cap = 100;
    fl[5].kind = FFK_EDIT; fl[5].label = L"Security question 2"; fl[5].buf = g_wl.q[1]; fl[5].cap = 121;
    fl[6].kind = FFK_PASS; fl[6].label = L"Answer 2 (upper / lower case does not matter)"; fl[6].buf = g_wl.a[1]; fl[6].cap = 100;
    fl[7].kind = FFK_CHECK; fl[7].label = L"Move the original to the Recycle Bin after locking"; fl[7].val = &g_wl.del;
    memset( &f, 0, sizeof(f) );
    f.title = L"Lock with a password (.wel)"; f.f = fl; f.n = 8; f.btn[0] = L"Lock"; f.btn[1] = L"Cancel"; f.nbtn = 2; f.check = wel_lock_check;
    res = fa_form_run( main_wnd, &f );
    if (res == 1)
    {
        WCHAR ans[260], msg[160];
        const WL *qs[2];
        int nq = 0, ok = 0, fail = 0;

        ans[0] = 0;
        for (i = 0; i < 2; i++)
            if (g_wl.q[i][0] && g_wl.a[i][0])
            {
                WCHAR na[110];

                wel_norm_answer( na, 110, g_wl.a[i] );
                if (nq) { WCHAR sep[2] = { 0x1F, 0 }; lstrcatW( ans, sep ); }
                lstrcatW( ans, na );
                qs[nq++] = (const WL *)g_wl.q[i];
            }
        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
        for (i = 0; i < n; i++)
        {
            if (wel_lock_one( list[i], g_wl.pw, ans, nq, qs )) { ok++; if (g_wl.del) fa_trash( list[i] ); } else fail++;
        }
        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
        if (fail) wsprintfW( msg, L"Locked %d item(s), %d failed.", ok, fail );
        else wsprintfW( msg, L"Locked %d item(s). Open the .wel file to unlock it.", ok );
        fa_say( msg, MB_ICONINFORMATION );
        reload_folder( TRUE );
    }
    memset( &g_wl, 0, sizeof(g_wl) );
    free( list );
}

/* ---- unlock ---- */
static struct { WCHAR pw[100], a[3][100]; } g_wu;

static void wel_unlock_file( const WCHAR *file, BOOL refresh )
{
    WelHdr *h = malloc( sizeof(*h) );
    HANDLE hf;
    BOOL ok = FALSE, forgot = FALSE;

    if (!h) return;
    hf = CreateFileW( file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL );
    if (hf != INVALID_HANDLE_VALUE)
    {
        WFh fh;
        WelSrc sr;

        fh.h = hf; sr.rd = wel_r; sr.cx = &fh;
        ok = wel_read_header( &sr, h );
        CloseHandle( hf );
    }
    if (!ok) { free( h ); fa_say( L"This is not a valid .wel file.", MB_ICONWARNING ); return; }
    memset( &g_wu, 0, sizeof(g_wu) );
    for (;;)
    {
        struct fa_field fl[6];
        struct fa_form f;
        WCHAR head[MAX_PATH + 40];
        unsigned char K[32];
        BOOL good = FALSE;
        int i, res, n = 0;

        memset( fl, 0, sizeof(fl) );
        memset( &f, 0, sizeof(f) );
        wsprintfW( head, L"File: %s", PathFindFileNameW( file ) );
        fl[n].kind = FFK_HEAD; fl[n++].label = head;
        if (!forgot)
        {
            fl[n].kind = FFK_NOTE; fl[n++].label = L"Type the password. Press \"Forgot password\" to use your security questions instead.";
            fl[n].kind = FFK_PASS; fl[n].label = L"Password"; fl[n].buf = g_wu.pw; fl[n++].cap = 100;
        }
        else if (h->nq == 0)
        {
            fl[n].kind = FFK_NOTE; fl[n++].label = L"This file was locked without security questions - only the password opens it.";
        }
        else
        {
            fl[n].kind = FFK_NOTE; fl[n++].label = L"Answer your security questions (case does not matter).";
            for (i = 0; i < h->nq && n < 6; i++) { fl[n].kind = FFK_PASS; fl[n].label = (const WCHAR *)h->q[i]; fl[n].buf = g_wu.a[i]; fl[n++].cap = 100; }
        }
        f.title = L"Unlock (.wel)"; f.f = fl; f.n = n;
        f.btn[0] = L"Unlock"; f.btn[1] = forgot ? L"Use the password" : L"Forgot password"; f.btn[2] = L"Cancel"; f.nbtn = 3;
        res = fa_form_run( fa_owner(), &f );
        if (res == 0 || res == 3) break;
        if (res == 2) { forgot = !forgot; continue; }
        if (!forgot) good = wel_unwrap( h, (const WL *)g_wu.pw, 0, K );
        else if (h->nq > 0)
        {
            WCHAR ans[360];

            ans[0] = 0;
            for (i = 0; i < h->nq; i++)
            {
                WCHAR na[110];

                wel_norm_answer( na, 110, g_wu.a[i] );
                if (i) { WCHAR sep[2] = { 0x1F, 0 }; lstrcatW( ans, sep ); }
                lstrcatW( ans, na );
            }
            good = wel_unwrap( h, (const WL *)ans, 1, K );
        }
        if (!good) { MessageBoxW( fa_owner(), forgot ? L"The answers are not right." : L"Wrong password.", L"Unlock", MB_OK | MB_ICONWARNING ); continue; }
        {
            WCHAR dest[MAX_PATH], msg[200];
            int okc = 0, sk = 0, r;

            fa_parent( file, dest );
            SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
            r = wel_extract( file, h, K, dest, &okc, &sk );
            SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
            memset( K, 0, sizeof(K) );
            if (r == 1) wsprintfW( msg, L"Unlocked %d file(s) next to the .wel file.", okc );
            else if (r == -1) wsprintfW( msg, L"Unlocked %d file(s), but the integrity check failed - the .wel file may be damaged.", okc );
            else lstrcpyW( msg, L"The .wel file is damaged and could not be unlocked completely." );
            fa_say( msg, r == 1 ? MB_ICONINFORMATION : MB_ICONWARNING );
            if (refresh && main_wnd) reload_folder( TRUE );
        }
        break;
    }
    memset( &g_wu, 0, sizeof(g_wu) );
    free( h );
}

static void wel_unlock_cmd( void )
{
    int i;
    BOOL any = FALSE;

    for (i = next_selected( -1 ); i >= 0; i = next_selected( i ))
    {
        WCHAR p[MAX_PATH];

        if (selected_path( i, p ) && !lstrcmpiW( PathFindExtensionW( p ), L".wel" )) { wel_unlock_file( p, TRUE ); any = TRUE; }
    }
    if (!any) fa_say( L"Select a .wel file to unlock.", MB_ICONINFORMATION );
}


/* ------------------------------------------------------------------ */
/* shared: pick a file (or folder) with the shell browser               */
/* ------------------------------------------------------------------ */
static BOOL fa_browse( HWND owner, const WCHAR *title, WCHAR *out, BOOL files )
{
    return fm_pick( owner, files ? 3 : 2, title, files ? L"All files\0*.*\0" : NULL, NULL, out, MAX_PATH );
}

static BOOL fa_has_ext( const WCHAR *path, const WCHAR *ext ) { return !lstrcmpiW( PathFindExtensionW( path ), ext ); }

/* ------------------------------------------------------------------ */
/* games and .gs files                                                      */
/*   .gs = zip: _gamesave.txt (FilesGameSave=1, name, icon, note, one      */
/*   "path=<original>|p<i>_<name>" line per save location), the saves as   */
/*   p<i>_<name> entries, and an optional icon.<ext>                       */
/* ------------------------------------------------------------------ */
#define FA_MAXGAMES 48
#define FA_MAXP 16

struct fa_game { WCHAR name[128], icon[MAX_PATH], gs[MAX_PATH], p[FA_MAXP][MAX_PATH]; int np; };

static void fa_game_clean( struct fa_game *g )
{
    WCHAR *c;

    for (c = g->name; *c; c++) if (*c == '|') *c = ' ';
}

/* "p0_Name": letters, digits and . _ - only */
static void fa_gs_entname( int i, const WCHAR *path, WCHAR *out )
{
    const WCHAR *b = PathFindFileNameW( path ), *c;
    WCHAR t[80];
    int n = 0;

    for (c = b; *c && n < 60; c++) t[n++] = (WCHAR)((*c < 128 && (iswalnum( *c ) || *c == '.' || *c == '-' || *c == '_')) ? *c : '_');
    t[n] = 0;
    wsprintfW( out, L"p%d_%s", i, n ? t : L"root" );
}

/* ---- notes (text + up to three pictures) and the icon of a game / backup ---- */
#define FA_NIMG 3
struct fa_notes { WCHAR text[700]; WCHAR img[FA_NIMG][MAX_PATH]; };
static WCHAR fa_nent[FA_NIMG][24];

static BOOL fa_is_pic( const WCHAR *path ) { return fa_ext_in( PathFindExtensionW( path ), L" .png .jpg .jpeg .bmp .gif .ico " ); }

static BOOL fa_small_file( const WCHAR *path, DWORD max )
{
    WIN32_FILE_ATTRIBUTE_DATA ad;

    return GetFileAttributesExW( path, GetFileExInfoStandard, &ad ) && !ad.nFileSizeHigh && ad.nFileSizeLow <= max &&
           !(ad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

/* manifest lines + zip entries for the notes */
static void fa_notes_pack( const struct fa_notes *nt, struct fa_sb *sb, WCHAR **lp )
{
    static WCHAR esc[1500];
    int i;

    if (!nt) return;
    if (nt->text[0])
    {
        fa_note_escape( nt->text, esc, ARRAY_SIZE(esc) );
        fa_sb_add( sb, L"note=" ); fa_sb_add( sb, esc ); fa_sb_add( sb, L"\n" );
    }
    for (i = 0; i < FA_NIMG; i++)
    {
        WCHAR l[60];

        if (!nt->img[i][0] || !fa_is_pic( nt->img[i] ) || !fa_small_file( nt->img[i], 8u << 20 )) continue;
        wsprintfW( fa_nent[i], L"noteimg%d%s", i, PathFindExtensionW( nt->img[i] ) );
        wsprintfW( l, L"noteimg=%s\n", fa_nent[i] );
        fa_sb_add( sb, l );
        lstrcpyW( *lp, nt->img[i] ); *lp += lstrlenW( *lp ) + 1;
        zip_rel_list[zip_rel_n++] = fa_nent[i];
    }
}

/* icon=<source path>; a picture / .ico icon is also stored inside the file */
static void fa_pack_icon( const WCHAR *icon, struct fa_sb *sb, WCHAR **lp, WCHAR *ent )
{
    WCHAR l[MAX_PATH + 40];

    if (!icon || !icon[0]) return;
    wsprintfW( l, L"icon=%s\n", icon );
    fa_sb_add( sb, l );
    if (fa_is_pic( icon ) && fa_small_file( icon, 4u << 20 ))
    {
        wsprintfW( ent, L"icon%s", PathFindExtensionW( icon ) );
        wsprintfW( l, L"iconfile=%s\n", ent );
        fa_sb_add( sb, l );
        lstrcpyW( *lp, icon ); *lp += lstrlenW( *lp ) + 1;
        zip_rel_list[zip_rel_n++] = ent;
    }
}

/* the notes fields of the add / backup forms: text and three pictures */
static void fa_notes_fields( struct fa_field *fl, int *n, struct fa_notes *nt )
{
    static const WCHAR *const lab[FA_NIMG] = { L"Picture 1 for the notes (optional)", L"Picture 2 (optional)", L"Picture 3 (optional)" };
    int i;

    fl[*n].kind = FFK_MEMO; fl[*n].label = L"Notes (optional - shown when you restore)"; fl[*n].buf = nt->text; fl[*n].cap = ARRAY_SIZE(nt->text); (*n)++;
    for (i = 0; i < FA_NIMG; i++) { fl[*n].kind = FFK_BROWSE; fl[*n].file = 1; fl[*n].label = lab[i]; fl[*n].buf = nt->img[i]; fl[*n].cap = MAX_PATH; (*n)++; }
}

/* unpacks the note pictures of an opened file to a temporary folder */
static void fa_notes_extract( const WCHAR *file, WCHAR (*ent)[100], int n, WCHAR *tmpdir, WCHAR (*out)[MAX_PATH] )
{
    int i;

    GetTempPathW( MAX_PATH, tmpdir );
    { WCHAR d[40]; wsprintfW( d, L"fa_note_%u", (unsigned)GetTickCount() ); lstrcatW( tmpdir, d ); }
    for (i = 0; i < n; i++)
    {
        lstrcpynW( zip_only_prefix, ent[i], ARRAY_SIZE(zip_only_prefix) );
        zip_extract( file, tmpdir, 0 );
        zip_only_prefix[0] = 0;
        path_join( out[i], tmpdir, ent[i] );
    }
}

/* writes a .gs; 1 = ok. Every save location is optional. */
static int fa_gs_write( const struct fa_game *g, const WCHAR *out, const struct fa_notes *nt )
{
    struct fa_sb sb = { 0 };
    WCHAR *list = calloc( (FA_MAXP + 6) * MAX_PATH + 4, sizeof(WCHAR) ), *lp;
    static WCHAR ents[FA_MAXP + 2][100], icent[24];
    WCHAR tmp[MAX_PATH], l[2 * MAX_PATH + 160];
    char *u8 = NULL;
    int i, n = 0, ok;

    if (!list) return 0;
    lp = list;
    zip_rel_n = 0;
    wsprintfW( l, L"FilesGameSave=1\nname=%s\n", g->name );
    fa_sb_add( &sb, l );
    fa_pack_icon( g->icon, &sb, &lp, icent );
    fa_notes_pack( nt, &sb, &lp );
    for (i = 0; i < g->np; i++)
    {
        if (!g->p[i][0] || !fa_exists( g->p[i] )) continue;
        fa_gs_entname( i, g->p[i], ents[n] );
        wsprintfW( l, L"path=%s|%s\n", g->p[i], ents[n] );
        fa_sb_add( &sb, l );
        lstrcpyW( lp, g->p[i] ); lp += lstrlenW( lp ) + 1;
        zip_rel_list[zip_rel_n++] = ents[n++];
    }
    if (!sb.s) { free( list ); zip_rel_n = 0; return 0; }
    fa_text_to_utf8( sb.s, &u8 );
    free( sb.s );
    if (!u8) { free( list ); zip_rel_n = 0; return 0; }
    { WCHAR par[MAX_PATH]; fa_parent( out, par ); if (par[0] && !dir_exists_w( par )) SHCreateDirectoryExW( NULL, par, NULL ); }
    wsprintfW( tmp, L"%s.tmp", out );
    DeleteFileW( tmp );
    zip_manifest_name = "_gamesave.txt";
    zip_manifest_text = u8;
    ok = zip_create( tmp, list );
    zip_manifest_name = zip_manifest_text = NULL;
    zip_rel_n = 0;
    free( u8 );
    free( list );
    if (ok) ok = MoveFileExW( tmp, out, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED ) != 0;
    if (!ok) DeleteFileW( tmp );
    return ok;
}

/* ---- add game: icon, name, save path, where the .gs goes, notes ---- */
static BOOL fa_game_check( struct fa_form *f, int btn )
{
    if (btn == 1 && !f->f[2].buf[0]) { MessageBoxW( fa_top, L"Type a name for the game.", L"Add game", MB_OK | MB_ICONWARNING ); return FALSE; }
    return TRUE;
}

static BOOL fa_game_add( HWND owner, const WCHAR *presrc )
{
    struct fa_field fl[14];
    struct fa_form f;
    struct fa_notes *nt = calloc( 1, sizeof(*nt) );
    struct fa_game *g = calloc( 1, sizeof(*g) );
    WCHAR icon[MAX_PATH], name[128], save[MAX_PATH], dir[MAX_PATH], nm[128], out[MAX_PATH], fn[200], st[32], msg[MAX_PATH + 80];
    int n = 0, res;
    BOOL ok = FALSE;

    if (!nt || !g) { free( nt ); free( g ); return FALSE; }
    icon[0] = 0; name[0] = 0; save[0] = 0;
    if (presrc && presrc[0]) { lstrcpynW( save, presrc, MAX_PATH ); lstrcpynW( name, PathFindFileNameW( presrc ), 128 ); }
    fa_gs_folder( dir );
    memset( fl, 0, sizeof(fl) );
    fl[n].kind = FFK_IMAGE; fl[n].ht = S( 64 ); fl[n].link1 = 2; fl[n].link2 = 3; n++;       /* live preview: icon + name */
    fl[n].kind = FFK_BROWSE; fl[n].file = 1; fl[n].label = L"1. Game icon (optional): .exe, .ico or a picture"; fl[n].buf = icon; fl[n++].cap = MAX_PATH;
    fl[n].kind = FFK_EDIT; fl[n].label = L"2. Game name"; fl[n].buf = name; fl[n++].cap = 128;
    fl[n].kind = FFK_BROWSE; fl[n].file = 2; fl[n].label = L"3. Game save / progress file or folder (optional)"; fl[n].buf = save; fl[n++].cap = MAX_PATH;
    fl[n].kind = FFK_BROWSE; fl[n].label = L"4. Save the .gs file in this folder"; fl[n].buf = dir; fl[n++].cap = MAX_PATH;
    fa_notes_fields( fl, &n, nt );
    memset( &f, 0, sizeof(f) );
    f.title = L"Add game"; f.f = fl; f.n = n; f.btn[0] = L"OK"; f.btn[1] = L"Cancel"; f.nbtn = 2; f.width = S( 580 ); f.check = fa_game_check;
    res = fa_form_run( owner, &f );
    if (res == 1)
    {
        lstrcpyW( g->name, name ); lstrcpyW( g->icon, icon );
        if (save[0]) { lstrcpyW( g->p[0], save ); g->np = 1; }
        fa_game_clean( g );
        if (!dir[0]) fa_gs_folder( dir );
        lstrcpyW( nm, g->name ); fa_clean_name( nm );
        if (!nm[0]) lstrcpyW( nm, L"game" );
        wsprintfW( fn, L"%s.gs", nm );
        path_join( out, dir, fn );
        if (fa_exists( out )) { fa_stamp( st ); wsprintfW( fn, L"%s_%s.gs", nm, st ); path_join( out, dir, fn ); }
        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
        ok = fa_gs_write( g, out, nt ) != 0;
        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
        if (ok)
        {
            wsprintfW( msg, L".gs saved:\n%s", out );
            fa_log( L"games", msg );
            fa_say( msg, MB_ICONINFORMATION );
        }
        else fa_say( L"The .gs file could not be created (is the save path missing or the folder not writable?).", MB_ICONWARNING );
        if (main_wnd) reload_folder( TRUE );
    }
    free( nt ); free( g );
    return ok;
}

struct fa_gsman { WCHAR iconfile[100], name[128], icon[MAX_PATH], note[700], orig[FA_MAXP][MAX_PATH], ent[FA_MAXP][100], nimg[FA_NIMG][100]; int np, nn; };

static BOOL fa_gs_manifest( const WCHAR *file, struct fa_gsman *m, BOOL *legacy )
{
    WCHAR *t = fa_zip_text( file, "_gamesave.txt" ), *pos, *ln;
    BOOL ok = FALSE;

    memset( m, 0, sizeof(*m) );
    *legacy = FALSE;
    if (!t) return FALSE;
    if (wcsstr( t, L"FilesGameSave=1" ))
    {
        ok = TRUE;
        pos = t;
        while ((ln = fa_next_line( &pos )))
        {
            if (!wcsncmp( ln, L"name=", 5 )) lstrcpynW( m->name, ln + 5, ARRAY_SIZE(m->name) );
            else if (!wcsncmp( ln, L"icon=", 5 )) lstrcpynW( m->icon, ln + 5, MAX_PATH );
            else if (!wcsncmp( ln, L"iconfile=", 9 ) && wel_safe_rel( ln + 9 )) lstrcpynW( m->iconfile, ln + 9, 100 );
            else if (!wcsncmp( ln, L"note=", 5 )) { lstrcpynW( m->note, ln + 5, ARRAY_SIZE(m->note) ); fa_note_unescape( m->note ); }
            else if (!wcsncmp( ln, L"noteimg=", 8 ) && m->nn < FA_NIMG && wel_safe_rel( ln + 8 )) lstrcpynW( m->nimg[m->nn++], ln + 8, 100 );
            else if (!wcsncmp( ln, L"path=", 5 ) && m->np < FA_MAXP)
            {
                WCHAR *bar = wcsrchr( ln + 5, '|' );

                if (bar) { *bar = 0; lstrcpynW( m->orig[m->np], ln + 5, MAX_PATH ); lstrcpynW( m->ent[m->np], bar + 1, 100 ); m->np++; }
            }
        }
    }
    else if (!wcsncmp( t, L"GAMESAVE", 8 )) *legacy = TRUE;
    free( t );
    return ok;
}

/* every location is unpacked next to its target first, then the old data is replaced (force) */
static void fa_gs_restore( HWND owner, const WCHAR *file, const struct fa_gsman *m )
{
    int k, good = 0, bad = 0;
    WCHAR msg[200];

    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    for (k = 0; k < m->np; k++)
    {
        WCHAR parent[MAX_PATH], stage[MAX_PATH], src[MAX_PATH];

        fa_parent( m->orig[k], parent );
        if (!parent[0] || lstrlenW( parent ) > MAX_PATH - 60) { bad++; continue; }
        SHCreateDirectoryExW( NULL, parent, NULL );
        wsprintfW( stage, L"%s\\.fa_restore_%u", parent, (unsigned)(GetTickCount() + k) );
        lstrcpynW( zip_only_prefix, m->ent[k], ARRAY_SIZE(zip_only_prefix) );
        zip_extract( file, stage, 0 );
        zip_only_prefix[0] = 0;
        path_join( src, stage, m->ent[k] );
        if (!fa_exists( src )) { bad++; fa_delete_tree( stage ); continue; }
        if (fa_exists( m->orig[k] )) fa_delete_tree( m->orig[k] );
        if (MoveFileW( src, m->orig[k] )) good++; else bad++;
        fa_delete_tree( stage );
    }
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
    if (!m->np) wsprintfW( msg, L"This .gs file holds no saves to restore." );
    else if (bad) wsprintfW( msg, L"Restored %d save location(s), %d failed.", good, bad );
    else wsprintfW( msg, L"Restored %d save location(s).", good );
    fa_log( L"games", msg );
    fa_say( msg, bad ? MB_ICONWARNING : MB_ICONINFORMATION );
    if (main_wnd) reload_folder( TRUE );
    (void)owner;
}

/* opening a .gs: the notes are shown, then Backup New Save / Restore Save / Cancel */
static BOOL fa_gs_open( HWND owner, const WCHAR *file )
{
    struct fa_gsman *m = malloc( sizeof(*m) );
    BOOL legacy;

    if (!m) return FALSE;
    if (!fa_gs_manifest( file, m, &legacy ))
    {
        free( m );
        if (legacy && main_wnd) { do_restore_backup( FALSE ); return TRUE; }
        fa_say( L"This is not a game save (.gs) file.", MB_ICONWARNING );
        return TRUE;
    }
    {
        struct fa_sb sb = { 0 };
        struct fa_field fl[8];
        struct fa_form f;
        WCHAR head[200], tmpdir[MAX_PATH], (*imgs)[MAX_PATH] = calloc( FA_NIMG + 1, sizeof(*imgs) ), ents[FA_NIMG + 1][100];
        int k, n = 0, res, ne = 0, ioff = 0;

        tmpdir[0] = 0;
        if (m->iconfile[0]) { lstrcpyW( ents[ne++], m->iconfile ); ioff = 1; }
        for (k = 0; k < m->nn; k++) lstrcpyW( ents[ne++], m->nimg[k] );
        if (ne && imgs) fa_notes_extract( file, ents, ne, tmpdir, imgs );
        wsprintfW( head, L"Game: %s", m->name[0] ? m->name : PathFindFileNameW( file ) );
        if (m->np) fa_sb_add( &sb, L"Saves in this file:\n" ); else fa_sb_add( &sb, L"This file holds no saves (notes only).\n" );
        for (k = 0; k < m->np; k++) { fa_sb_add( &sb, L"  " ); fa_sb_add( &sb, m->orig[k] ); fa_sb_add( &sb, L"\n" ); }
        if (m->note[0]) { fa_sb_add( &sb, L"\nNotes:\n" ); fa_sb_add( &sb, m->note ); }
        memset( fl, 0, sizeof(fl) );
        fl[n].kind = FFK_IMAGE; fl[n].buf = ioff && imgs ? imgs[0] : (m->icon[0] ? m->icon : NULL); fl[n].ptext = m->name[0] ? m->name : PathFindFileNameW( file ); fl[n].ht = S( 64 ); fl[n].cap = MAX_PATH; n++;
        fl[n].kind = FFK_NOTE; fl[n++].label = sb.s ? sb.s : L"";
        for (k = 0; k < m->nn && imgs; k++) { fl[n].kind = FFK_IMAGE; fl[n].buf = imgs[k + ioff]; fl[n].cap = MAX_PATH; fl[n].ht = S( 130 ); n++; }
        memset( &f, 0, sizeof(f) );
        f.title = L"Game save (.gs)"; f.f = fl; f.n = n; f.btn[0] = L"Backup New Save"; f.btn[1] = L"Restore Save"; f.btn[2] = L"Cancel"; f.nbtn = 3; f.width = S( 640 );
        res = fa_form_run( owner, &f );
        if (tmpdir[0]) fa_delete_tree( tmpdir );
        free( imgs );
        free( sb.s );
        if (res == 2)
        {
            if (MessageBoxW( owner, L"The saved game files will replace the current game save / progress files (they are overwritten).\n\nContinue?",
                             L"Restore Save", MB_OKCANCEL | MB_ICONWARNING ) == IDOK)
                fa_gs_restore( owner, file, m );
        }
        else if (res == 1)
        {
            int which = MessageBoxW( owner, L"Create a NEW .gs file for this save, or overwrite the OLD (opened) one?\n\nYes = New .gs file\nNo = Old (the opened .gs is replaced)\nCancel = do nothing",
                                     L"Backup New Save", MB_YESNOCANCEL | MB_ICONQUESTION );
            struct fa_game *g = calloc( 1, sizeof(*g) );
            struct fa_notes *nt = calloc( 1, sizeof(*nt) );

            if (g && nt && which != IDCANCEL)
            {
                struct fa_field nf[6];
                struct fa_form f2;
                int nn = 0;
                WCHAR out[MAX_PATH], dir[MAX_PATH], st[32], nm[128], fn[200];

                lstrcpyW( g->name, m->name ); lstrcpyW( g->icon, m->icon );
                for (k = 0; k < m->np; k++) lstrcpyW( g->p[g->np++], m->orig[k] );
                lstrcpyW( nt->text, m->note );
                memset( nf, 0, sizeof(nf) );
                fa_notes_fields( nf, &nn, nt );
                memset( &f2, 0, sizeof(f2) );
                f2.title = L"Backup new save - notes"; f2.f = nf; f2.n = nn; f2.btn[0] = L"Back up"; f2.btn[1] = L"Cancel"; f2.nbtn = 2; f2.width = S( 580 );
                if (fa_form_run( owner, &f2 ) == 1)
                {
                    if (which == IDNO) lstrcpyW( out, file );
                    else
                    {
                        fa_parent( file, dir );
                        fa_stamp( st );
                        lstrcpyW( nm, g->name[0] ? g->name : L"game" );
                        fa_clean_name( nm );
                        wsprintfW( fn, L"%s_%s.gs", nm, st );
                        path_join( out, dir, fn );
                    }
                    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
                    if (fa_gs_write( g, out, nt ))
                    {
                        WCHAR msg[MAX_PATH + 40];

                        wsprintfW( msg, which == IDNO ? L"The opened .gs was updated:\n%s" : L"New .gs saved:\n%s", out );
                        fa_log( L"games", msg );
                        fa_say( msg, MB_ICONINFORMATION );
                    }
                    else fa_say( L"The backup failed (a save location is missing).", MB_ICONWARNING );
                    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
                    if (main_wnd) reload_folder( TRUE );
                }
            }
            free( g ); free( nt );
        }
    }
    free( m );
    return TRUE;
}

/* ---- Games window: the .gs files of the backups folder ---- */
static WCHAR (*fa_gs_files)[MAX_PATH];
static int fa_ngsf;

static void fa_games_fill( HWND lb )
{
    WCHAR dir[MAX_PATH], pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (!fa_gs_files) fa_gs_files = calloc( 300, sizeof(*fa_gs_files) );
    fa_ngsf = 0;
    fa_gs_folder( dir );
    path_join( pat, dir, L"*.gs" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE || !fa_gs_files) return;
    do
    {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fa_ngsf >= 300) continue;
        path_join( fa_gs_files[fa_ngsf++], dir, fd.cFileName );
        SendMessageW( lb, LB_ADDSTRING, 0, (LPARAM)fd.cFileName );
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
}

static void fa_games_act( HWND wnd, int btn, int sel )
{
    WCHAR p[MAX_PATH];

    switch (btn)
    {
    case 0:
        if (sel >= 0 && sel < fa_ngsf) fa_gs_open( wnd, fa_gs_files[sel] );
        else MessageBoxW( wnd, L"Select a .gs file first.", L"Games", MB_OK | MB_ICONINFORMATION );
        break;
    case 1: fa_game_add( wnd, NULL ); break;
    case 2: if (fa_browse( wnd, L"Choose a .gs file", p, TRUE ) && fa_has_ext( p, L".gs" )) fa_gs_open( wnd, p ); break;
    case 3: fa_gs_folder( p ); ShellExecuteW( wnd, L"open", p, NULL, NULL, SW_SHOWNORMAL ); break;
    case 4: if (fa_browse( wnd, L"Folder for .gs, .wcb and .wr files", p, FALSE )) fa_reg_sets( NULL, L"GsDir", p ); break;
    }
}

static void fa_games_window( HWND owner )
{
    struct fa_lw l;

    memset( &l, 0, sizeof(l) );
    l.title = L"Games - game saves (.gs)";
    l.note = L"Add a game (icon, name, save folder, notes) to create its .gs file. Open a .gs file to restore the save or back up a new one.";
    l.btn[0] = L"Open selected .gs"; l.btn[1] = L"Add game..."; l.btn[2] = L"Open a .gs file...";
    l.btn[3] = L"Open backups folder"; l.btn[4] = L"Set backups folder..."; l.nbtn = 5;
    l.fill = fa_games_fill; l.act = fa_games_act;
    fa_lw_run( owner, &l );
}


/* ------------------------------------------------------------------ */
/* Winlator container backups (.wcb)                                        */
/*   zip: _winlator_backup.txt (FilesWinlatorBackup=1, name, version,      */
/*   date, note, container=N, folder=xuser-N) + one folder per container   */
/* ------------------------------------------------------------------ */
struct fa_cont { int num, cont; WCHAR name[96], dir[MAX_PATH]; };
static struct fa_cont fa_conts[40];
static int fa_nconts;

static int fa_xnum( const WCHAR *nm )
{
    const WCHAR *c;

    if (wcsncmp( nm, L"xuser-", 6 ) || !nm[6]) return 0;
    for (c = nm + 6; *c; c++) if (*c < '0' || *c > '9') return 0;
    return StrToIntW( nm + 6 );
}

static int fa_cont_cmp( const void *a, const void *b )
{
    const struct fa_cont *x = a, *y = b;

    if (!!x->num != !!y->num) return x->num ? -1 : 1;
    if (x->num != y->num) return x->num - y->num;
    if (x->cont != y->cont) return y->cont - x->cont;
    return lstrcmpiW( x->name, y->name );
}

/* every folder of Z:\home (xuser-N first) */
static void fa_cont_scan( void )
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW( L"Z:\\home\\*", &fd );

    fa_nconts = 0;
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        struct fa_cont *c;
        WCHAR w[MAX_PATH];

        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp( fd.cFileName, L"." ) || !wcscmp( fd.cFileName, L".." )) continue;
        if (fa_nconts >= 40) break;
        c = &fa_conts[fa_nconts++];
        memset( c, 0, sizeof(*c) );
        lstrcpynW( c->name, fd.cFileName, 96 );
        c->num = fa_xnum( fd.cFileName );
        path_join( c->dir, L"Z:\\home", fd.cFileName );
        path_join( w, c->dir, L".wine" );
        c->cont = dir_exists_w( w );
        if (!c->cont) fa_nconts--;            /* no .wine: not a container that can be backed up (or the running one) */
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
    qsort( fa_conts, fa_nconts, sizeof(fa_conts[0]), fa_cont_cmp );
}

static void fa_cont_label( const struct fa_cont *c, WCHAR *o )
{
    if (c->num) wsprintfW( o, L"Container %d  (xuser-%d)", c->num, c->num );
    else wsprintfW( o, L"Folder  %s", c->name );
}

static void fa_wcb_backup( HWND owner )
{
    struct fa_field fl[34];
    struct fa_form f;
    struct fa_notes *nt = calloc( 1, sizeof(*nt) );
    WCHAR name[96], ver[48], icon[MAX_PATH], sdir[MAX_PATH], labels[12][120], head[300];
    int sel[12], all = 0, i, n = 0, res, nsel = 0, pv;

    if (!nt) return;
    fa_cont_scan();
    if (!fa_nconts)
    {
        MessageBoxW( owner, L"No container was found. Only folders that contain Z:\\home\\xuser-N\\.wine are listed (a folder without .wine is the container that is running now).",
                     L"Winlator backup", MB_OK | MB_ICONINFORMATION );
        free( nt );
        return;
    }
    lstrcpyW( name, L"Winlator_Backup" ); ver[0] = icon[0] = 0;
    fa_gs_folder( sdir );
    memset( sel, 0, sizeof(sel) );
    memset( fl, 0, sizeof(fl) );
    lstrcpyW( head, L"Containers (Z:\\home\\xuser-N, N = container number) that contain a .wine folder. Everything is backed up with its hidden folders; .wine\\dosdevices (dos*) is never included." );
    fl[n].kind = FFK_NOTE; fl[n++].label = head;
    pv = n;
    fl[n].kind = FFK_IMAGE; fl[n].ht = S( 64 ); n++;                                     /* live preview: icon + name */
    fl[n].kind = FFK_CHECK; fl[n].label = L"Select all available containers"; fl[n].val = &all; n++;
    for (i = 0; i < fa_nconts && i < 12; i++)
    {
        fa_cont_label( &fa_conts[i], labels[i] );
        fl[n].kind = FFK_CHECK; fl[n].label = labels[i]; fl[n].val = &sel[i]; n++;
    }
    fl[pv].link2 = n + 1;
    fl[n].kind = FFK_EDIT; fl[n].label = L"2. .wcb name"; fl[n].buf = name; fl[n++].cap = 96;
    fl[pv].link1 = n + 1;
    fl[n].kind = FFK_BROWSE; fl[n].file = 1; fl[n].label = L"3. Icon (optional): .exe, .ico or a picture"; fl[n].buf = icon; fl[n++].cap = MAX_PATH;
    fl[n].kind = FFK_BROWSE; fl[n].label = L"4. Save the .wcb file in this folder"; fl[n].buf = sdir; fl[n++].cap = MAX_PATH;
    fl[n].kind = FFK_EDIT; fl[n].label = L"5. Winlator version (text and number, e.g. Winlator 10.1)"; fl[n].buf = ver; fl[n++].cap = 48;
    fa_notes_fields( fl, &n, nt );
    memset( &f, 0, sizeof(f) );
    f.title = L"Winlator container backup (.wcb)"; f.f = fl; f.n = n; f.btn[0] = L"Back up"; f.btn[1] = L"Cancel"; f.nbtn = 2; f.width = S( 600 );
    res = fa_form_run( owner, &f );
    if (res != 1) { free( nt ); return; }
    for (i = 0; i < fa_nconts && i < 12; i++) { if (all) sel[i] = 1; nsel += sel[i]; }
    if (!nsel) { MessageBoxW( owner, L"Tick at least one container.", L"Winlator backup", MB_OK | MB_ICONINFORMATION ); free( nt ); return; }
    if (MessageBoxW( owner, L"You can't back up the current running container.\n\nNote: if you want to back up the current running container, create another new container.\n\nContinue?",
                     L"Attention", MB_YESNO | MB_ICONWARNING ) != IDYES) { free( nt ); return; }
    if (MessageBoxW( owner, L"Are you sure your selected container is not the current running container?", L"Attention", MB_YESNO | MB_ICONWARNING ) != IDYES) { free( nt ); return; }
    {
        struct fa_sb sb = { 0 };
        WCHAR *list = calloc( 18 * MAX_PATH + 4, sizeof(WCHAR) ), *lp, l[400], st[32], fn[200], out[MAX_PATH], tmp[MAX_PATH], date[40], clean[96];
        static WCHAR icent[24];
        char *u8 = NULL;
        SYSTEMTIME s;
        BOOL ok;

        if (!list) { free( nt ); return; }
        lp = list;
        zip_rel_n = 0;
        GetLocalTime( &s );
        wsprintfW( date, L"%04d-%02d-%02d %02d:%02d", s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute );
        wsprintfW( l, L"FilesWinlatorBackup=1\nname=%s\nversion=%s\ndate=%s\n", name, ver, date );
        fa_sb_add( &sb, l );
        for (i = 0; i < fa_nconts && i < 12; i++)
        {
            if (!sel[i]) continue;
            if (fa_conts[i].num) { wsprintfW( l, L"container=%d\n", fa_conts[i].num ); fa_sb_add( &sb, l ); }
            wsprintfW( l, L"folder=%s\n", fa_conts[i].name );
            fa_sb_add( &sb, l );
            lstrcpyW( lp, fa_conts[i].dir ); lp += lstrlenW( lp ) + 1;
            zip_rel_list[zip_rel_n++] = fa_conts[i].name;
        }
        fa_pack_icon( icon, &sb, &lp, icent );
        fa_notes_pack( nt, &sb, &lp );
        fa_text_to_utf8( sb.s ? sb.s : L"", &u8 );
        free( sb.s );
        if (!sdir[0]) fa_gs_folder( sdir );
        if (!dir_exists_w( sdir )) SHCreateDirectoryExW( NULL, sdir, NULL );
        fa_stamp( st );
        lstrcpyW( clean, name );
        fa_clean_name( clean );
        if (!clean[0]) lstrcpyW( clean, L"Winlator_Backup" );
        wsprintfW( fn, L"%s_%s.wcb", clean, st );
        path_join( out, sdir, fn );
        wsprintfW( tmp, L"%s.tmp", out );
        DeleteFileW( tmp );
        zip_manifest_name = "_winlator_backup.txt";
        zip_manifest_text = u8;
        lstrcpyW( zip_skip, L"\\.wine\\dos" );
        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
        ok = u8 && zip_create( tmp, list );
        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
        zip_manifest_name = zip_manifest_text = NULL;
        zip_skip[0] = 0;
        zip_rel_n = 0;
        free( u8 );
        free( list );
        if (ok) ok = MoveFileExW( tmp, out, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED ) != 0;
        if (!ok) DeleteFileW( tmp );
        if (ok) { wsprintfW( l, L"Backup saved:\n%s", out ); fa_log( L"winlator", l ); fa_say( l, MB_ICONINFORMATION ); }
        else fa_say( L"The container backup failed.", MB_ICONWARNING );
        if (main_wnd) reload_folder( TRUE );
    }
    free( nt );
}

static BOOL fa_wcb_open( HWND owner, const WCHAR *file )
{
    WCHAR *t = fa_zip_text( file, "_winlator_backup.txt"), *pos, *ln;
    WCHAR name[96], ver[48], date[40], note[700], folders[40][96], nimg[FA_NIMG][100], iconfile[100], icsrc[MAX_PATH];
    int nf = 0, i, nc = 0, cn[40], nn = 0;

    name[0] = ver[0] = date[0] = note[0] = iconfile[0] = icsrc[0] = 0;
    if (!t || !wcsstr( t, L"FilesWinlatorBackup=1" ))
    {
        char *old = zip_read_stored( file, "_container.txt" );

        free( t );
        if (old) { free( old ); if (main_wnd) { do_restore_backup( TRUE ); return TRUE; } }
        fa_say( L"This is not a Winlator container backup (.wcb).", MB_ICONWARNING );
        return TRUE;
    }
    pos = t;
    while ((ln = fa_next_line( &pos )))
    {
        if (!wcsncmp( ln, L"name=", 5 )) lstrcpynW( name, ln + 5, 96 );
        else if (!wcsncmp( ln, L"version=", 8 )) lstrcpynW( ver, ln + 8, 48 );
        else if (!wcsncmp( ln, L"date=", 5 )) lstrcpynW( date, ln + 5, 40 );
        else if (!wcsncmp( ln, L"note=", 5 )) { lstrcpynW( note, ln + 5, 700 ); fa_note_unescape( note ); }
        else if (!wcsncmp( ln, L"noteimg=", 8 ) && nn < FA_NIMG && wel_safe_rel( ln + 8 )) lstrcpynW( nimg[nn++], ln + 8, 100 );
        else if (!wcsncmp( ln, L"iconfile=", 9 ) && wel_safe_rel( ln + 9 )) lstrcpynW( iconfile, ln + 9, 100 );
        else if (!wcsncmp( ln, L"icon=", 5 )) lstrcpynW( icsrc, ln + 5, MAX_PATH );
        else if (!wcsncmp( ln, L"container=", 10 ) && nc < 40) cn[nc++] = StrToIntW( ln + 10 );
        else if (!wcsncmp( ln, L"folder=", 7 ) && nf < 40) lstrcpynW( folders[nf++], ln + 7, 96 );
    }
    free( t );
    if (!nf) for (i = 0; i < nc; i++) wsprintfW( folders[nf++], L"xuser-%d", cn[i] );
    {
        struct fa_sb sb = { 0 };
        struct fa_field fl[8];
        struct fa_form f;
        WCHAR head[200], l[200], tmpdir[MAX_PATH], (*imgs)[MAX_PATH] = calloc( FA_NIMG + 1, sizeof(*imgs) ), ents[FA_NIMG + 1][100];
        int res, n = 0, ne = 0, ioff = 0;

        tmpdir[0] = 0;
        if (iconfile[0]) { lstrcpyW( ents[ne++], iconfile ); ioff = 1; }
        for (i = 0; i < nn; i++) lstrcpyW( ents[ne++], nimg[i] );
        if (ne && imgs) fa_notes_extract( file, ents, ne, tmpdir, imgs );
        wsprintfW( head, L"%s%s%s", name[0] ? name : PathFindFileNameW( file ), ver[0] ? L"   -   " : L"", ver );
        if (date[0]) { wsprintfW( l, L"Date: %s\n", date ); fa_sb_add( &sb, l ); }
        fa_sb_add( &sb, L"Containers / folders in this backup:\n" );
        for (i = 0; i < nf; i++) { fa_sb_add( &sb, L"  " ); fa_sb_add( &sb, folders[i] ); fa_sb_add( &sb, L"\n" ); }
        if (note[0]) { fa_sb_add( &sb, L"\nNotes:\n" ); fa_sb_add( &sb, note ); fa_sb_add( &sb, L"\n" ); }
        fa_sb_add( &sb, L"\nCreate the container before restore, and close it first. Files of the same name are replaced." );
        memset( fl, 0, sizeof(fl) );
        fl[n].kind = FFK_IMAGE; fl[n].buf = ioff && imgs ? imgs[0] : (icsrc[0] ? icsrc : NULL); fl[n].ptext = head; fl[n].ht = S( 64 ); fl[n].cap = MAX_PATH; n++;
        fl[n].kind = FFK_NOTE; fl[n++].label = sb.s;
        for (i = 0; i < nn && imgs; i++) { fl[n].kind = FFK_IMAGE; fl[n].buf = imgs[i + ioff]; fl[n].cap = MAX_PATH; fl[n].ht = S( 130 ); n++; }
        memset( &f, 0, sizeof(f) );
        f.title = L"Winlator container backup (.wcb)"; f.f = fl; f.n = n; f.btn[0] = L"Restore"; f.btn[1] = L"Cancel"; f.nbtn = 2; f.width = S( 620 );
        res = fa_form_run( owner, &f );
        if (tmpdir[0]) fa_delete_tree( tmpdir );
        free( imgs );
        free( sb.s );
        if (res != 1) return TRUE;
    }
    {
        int good = 0, missing = 0;
        WCHAR msg[300];

        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
        for (i = 0; i < nf; i++)
        {
            WCHAR target[MAX_PATH];

            if (!wel_safe_rel( folders[i] )) continue;
            path_join( target, L"Z:\\home", folders[i] );
            if (!dir_exists_w( target )) { missing++; continue; }
            lstrcpynW( zip_only_prefix, folders[i], ARRAY_SIZE(zip_only_prefix) );
            zip_x_skipdos = TRUE;
            if (zip_extract( file, L"Z:\\home", 0 ) >= 0) good++;
            zip_only_prefix[0] = 0;
            zip_x_skipdos = FALSE;
        }
        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
        if (missing) wsprintfW( msg, L"Restored %d container(s). %d container folder(s) do not exist in Z:\\home yet - create the container first, then restore again.", good, missing );
        else wsprintfW( msg, L"Restored %d container(s).", good );
        fa_log( L"winlator", msg );
        fa_say( msg, missing ? MB_ICONWARNING : MB_ICONINFORMATION );
    }
    return TRUE;
}

/* ---- Winlator window ---- */
static WCHAR (*fa_wcb_files)[MAX_PATH];
static int fa_nwcb;

static void fa_wlb_fill( HWND lb )
{
    WCHAR dir[MAX_PATH], pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (!fa_wcb_files) fa_wcb_files = calloc( 300, sizeof(*fa_wcb_files) );
    fa_nwcb = 0;
    fa_gs_folder( dir );
    path_join( pat, dir, L"*.wcb" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE || !fa_wcb_files) return;
    do
    {
        WCHAR t[300];
        ULONGLONG sz = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;

        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fa_nwcb >= 300) continue;
        path_join( fa_wcb_files[fa_nwcb++], dir, fd.cFileName );
        wsprintfW( t, L"%s   (%u MB)", fd.cFileName, (unsigned)(sz >> 20) );
        SendMessageW( lb, LB_ADDSTRING, 0, (LPARAM)t );
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
}

static void fa_wlb_act( HWND wnd, int btn, int sel )
{
    WCHAR p[MAX_PATH];

    switch (btn)
    {
    case 0:
        if (sel >= 0 && sel < fa_nwcb) fa_wcb_open( wnd, fa_wcb_files[sel] );
        else MessageBoxW( wnd, L"Select a backup first.", L"Winlator", MB_OK | MB_ICONINFORMATION );
        break;
    case 1: fa_wcb_backup( wnd ); break;
    case 2: if (fa_browse( wnd, L"Choose a .wcb file", p, TRUE ) && fa_has_ext( p, L".wcb" )) fa_wcb_open( wnd, p ); break;
    case 3: fa_gs_folder( p ); ShellExecuteW( wnd, L"open", p, NULL, NULL, SW_SHOWNORMAL ); break;
    case 4: if (fa_browse( wnd, L"Folder for .gs, .wcb and .wr files", p, FALSE )) fa_reg_sets( NULL, L"GsDir", p ); break;
    }
}

static void fa_wlb_window( HWND owner )
{
    struct fa_lw l;

    memset( &l, 0, sizeof(l) );
    l.title = L"Winlator - container backups (.wcb)";
    l.note = L"Back up the containers of Z:\\home into a .wcb file and restore them later. Create the container before you restore.";
    l.btn[0] = L"Restore selected backup"; l.btn[1] = L"Back up containers..."; l.btn[2] = L"Restore from a file...";
    l.btn[3] = L"Open backups folder"; l.btn[4] = L"Set backups folder..."; l.nbtn = 5;
    l.fill = fa_wlb_fill; l.act = fa_wlb_act;
    fa_lw_run( owner, &l );
}

/* ------------------------------------------------------------------ */
/* file & folder rules (.wr): one file per rule, FileAngel format           */
/* ------------------------------------------------------------------ */
struct fa_rule
{
    WCHAR name[80], src[600], dst[MAX_PATH], exts[160], pat[120], excl[120], file[MAX_PATH], note[400], icon[MAX_PATH];
    int enabled, action, rec, minkb, maxkb, mind, maxd, sched, every, todh, todm;     /* action: 0 move, 1 copy, 2 delete */
};

#define FA_MAXRULES 48
static struct fa_rule *fa_rules;
static int fa_nrules;

static void fa_rule_clean( WCHAR *s ) { for (; *s; s++) if (*s == '\t' || *s == '\r' || *s == '\n') *s = ' '; }

static BOOL fa_rule_parse( WCHAR *ln, struct fa_rule *r )
{
    WCHAR *fld[24], *q = ln;
    int nf = 0, l = lstrlenW( ln );

    if (l && ln[l - 1] == 0x0D) ln[l - 1] = 0;
    while (nf < 24)
    {
        WCHAR *tb;

        fld[nf++] = q;
        tb = wcschr( q, '\t' );
        if (!tb) break;
        *tb = 0;
        q = tb + 1;
    }
    if (nf < 13) return FALSE;
    memset( r, 0, sizeof(*r) );
    r->every = 60; r->todh = 9;
    lstrcpynW( r->name, fld[0], 80 ); lstrcpynW( r->src, fld[1], 600 ); lstrcpynW( r->dst, fld[2], MAX_PATH );
    lstrcpynW( r->exts, fld[3], 160 ); lstrcpynW( r->pat, fld[4], 120 ); lstrcpynW( r->excl, fld[5], 120 );
    r->enabled = StrToIntW( fld[6] ); r->action = StrToIntW( fld[7] ); r->rec = StrToIntW( fld[8] );
    r->minkb = StrToIntW( fld[9] ); r->maxkb = StrToIntW( fld[10] ); r->mind = StrToIntW( fld[11] ); r->maxd = StrToIntW( fld[12] );
    if (nf >= 18) { r->sched = StrToIntW( fld[13] ); r->every = StrToIntW( fld[14] ); r->todh = StrToIntW( fld[15] ); r->todm = StrToIntW( fld[16] ); }
    if (nf >= 20) lstrcpynW( r->note, fld[19], 400 );
    if (nf >= 21)
    {
        int il = lstrlenW( fld[20] );

        while (il && (fld[20][il - 1] == 0x0D || fld[20][il - 1] == 0x0A)) fld[20][--il] = 0;
        lstrcpynW( r->icon, fld[20], MAX_PATH );
    }
    if (r->action < 0 || r->action > 2) r->action = 0;
    if (r->minkb < 0) r->minkb = 0;
    if (r->maxkb < 0) r->maxkb = 0;
    if (r->mind < 0) r->mind = 0;
    if (r->maxd < 0) r->maxd = 0;
    if (r->sched < 0 || r->sched > 3) r->sched = 0;
    if (r->every < 1) r->every = 60;
    return TRUE;
}

static BOOL fa_rule_load_file( const WCHAR *path, struct fa_rule *r )
{
    WCHAR *t = fa_read_text( path ), *pos, *ln;
    BOOL ok = FALSE;

    if (!t) return FALSE;
    pos = t;
    while (!ok && (ln = fa_next_line( &pos )))
        if (wcschr( ln, '\t' ) && fa_rule_parse( ln, r )) { lstrcpynW( r->file, path, MAX_PATH ); ok = TRUE; }
    free( t );
    return ok;
}

static void fa_rules_load( void )
{
    WCHAR dir[MAX_PATH], pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (!fa_rules) fa_rules = calloc( FA_MAXRULES, sizeof(*fa_rules) );
    fa_nrules = 0;
    if (!fa_rules) return;
    fa_gs_folder( dir );
    path_join( pat, dir, L"*.wr" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        WCHAR full[MAX_PATH];

        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fa_nrules >= FA_MAXRULES) continue;
        path_join( full, dir, fd.cFileName );
        if (fa_rule_load_file( full, &fa_rules[fa_nrules] )) fa_nrules++;
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
}

static BOOL fa_rule_save( struct fa_rule *r )
{
    struct fa_sb b = { 0 };
    WCHAR nums[200];
    BOOL ok;

    if (!r->file[0])
    {
        WCHAR dir[MAX_PATH], nm[100];
        int k;

        fa_gs_folder( dir );
        lstrcpynW( nm, r->name, 100 );
        fa_clean_name( nm );
        for (k = 1; k < 1000; k++)
        {
            WCHAR fn[140], full[MAX_PATH];

            if (k == 1) wsprintfW( fn, L"%s.wr", nm ); else wsprintfW( fn, L"%s (%d).wr", nm, k );
            path_join( full, dir, fn );
            if (!fa_exists( full )) { lstrcpyW( r->file, full ); break; }
        }
    }
    if (!r->file[0]) return FALSE;
    fa_rule_clean( r->name ); fa_rule_clean( r->src ); fa_rule_clean( r->dst ); fa_rule_clean( r->exts );
    fa_rule_clean( r->pat ); fa_rule_clean( r->excl ); fa_rule_clean( r->note ); fa_rule_clean( r->icon );
    wsprintfW( nums, L"%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%u\t%u\t", r->enabled, r->action, r->rec, r->minkb, r->maxkb, r->mind, r->maxd,
               r->sched, r->every, r->todh, r->todm, 0u, 0u );
    fa_sb_add( &b, L"WSFM-RULE 1\n" );
    fa_sb_add( &b, r->name ); fa_sb_add( &b, L"\t" ); fa_sb_add( &b, r->src ); fa_sb_add( &b, L"\t" ); fa_sb_add( &b, r->dst ); fa_sb_add( &b, L"\t" );
    fa_sb_add( &b, r->exts ); fa_sb_add( &b, L"\t" ); fa_sb_add( &b, r->pat ); fa_sb_add( &b, L"\t" ); fa_sb_add( &b, r->excl ); fa_sb_add( &b, L"\t" );
    fa_sb_add( &b, nums ); fa_sb_add( &b, r->note ); fa_sb_add( &b, L"\t" ); fa_sb_add( &b, r->icon ); fa_sb_add( &b, L"\n" );
    ok = fa_write_text( r->file, b.s ? b.s : L"" );
    free( b.s );
    return ok;
}

/* ---- the plan: every file a rule would touch ---- */
struct fa_plan { WCHAR *src, *dst; ULONGLONG size; int action; };
static struct fa_plan *fa_plans;
static int fa_nplans, fa_plans_cap, fa_plans_trunc;

static void fa_plan_clear( void )
{
    int i;

    for (i = 0; i < fa_nplans; i++) { free( fa_plans[i].src ); free( fa_plans[i].dst ); }
    free( fa_plans );
    fa_plans = NULL; fa_nplans = fa_plans_cap = fa_plans_trunc = 0;
}

static void fa_plan_add( const WCHAR *src, const WCHAR *dst, ULONGLONG sz, int action )
{
    if (fa_nplans == fa_plans_cap)
    {
        int nc = fa_plans_cap ? fa_plans_cap * 2 : 256;
        struct fa_plan *np = realloc( fa_plans, nc * sizeof(*np) );

        if (!np) return;
        fa_plans = np; fa_plans_cap = nc;
    }
    fa_plans[fa_nplans].src = _wcsdup( src );
    fa_plans[fa_nplans].dst = _wcsdup( dst );
    fa_plans[fa_nplans].size = sz;
    fa_plans[fa_nplans].action = action;
    fa_nplans++;
}

static BOOL fa_ext_ok( const WCHAR *name, const WCHAR *list )
{
    const WCHAR *e;
    WCHAR buf[160], *c;

    if (!list[0]) return TRUE;
    e = PathFindExtensionW( name );
    if (!*e) return FALSE;
    e++;
    lstrcpynW( buf, list, 160 );
    c = buf;
    while (*c)
    {
        WCHAR *s0, sv;

        while (*c == ';' || *c == ',' || *c == ' ' || *c == '.') c++;
        s0 = c;
        while (*c && *c != ';' && *c != ',' && *c != ' ') c++;
        sv = *c; *c = 0;
        if (*s0 && !lstrcmpiW( s0, e )) return TRUE;
        if (!sv) break;
        c++;
    }
    return FALSE;
}

static void fa_rule_walk( const struct fa_rule *r, const WCHAR *root, const WCHAR *dir, int depth, FILETIME now )
{
    WCHAR pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int dl = lstrlenW( r->dst );

    path_join( pat, dir, L"*" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        WCHAR full[MAX_PATH], dst[MAX_PATH];
        ULONGLONG sz, nw, wt, age;

        if (!wcscmp( fd.cFileName, L"." ) || !wcscmp( fd.cFileName, L".." )) continue;
        if (fa_nplans >= 5000) { fa_plans_trunc = 1; break; }
        if (lstrlenW( dir ) + 1 + lstrlenW( fd.cFileName ) >= MAX_PATH - 8) continue;
        path_join( full, dir, fd.cFileName );
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (r->rec && depth < 12 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            {
                if (r->action != 2 && dl && !lstrcmpiW( full, r->dst )) continue;
                fa_rule_walk( r, root, full, depth + 1, now );
            }
            continue;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) continue;
        if (!fa_ext_ok( fd.cFileName, r->exts )) continue;
        if (r->pat[0] && !PathMatchSpecW( fd.cFileName, r->pat )) continue;
        if (r->excl[0] && PathMatchSpecW( fd.cFileName, r->excl )) continue;
        sz = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        if (r->minkb > 0 && sz < (ULONGLONG)r->minkb * 1024) continue;
        if (r->maxkb > 0 && sz > (ULONGLONG)r->maxkb * 1024) continue;
        nw = ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime;
        wt = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        age = nw > wt ? (nw - wt) / 864000000000ULL : 0;
        if (r->mind > 0 && age < (ULONGLONG)r->mind) continue;
        if (r->maxd > 0 && age > (ULONGLONG)r->maxd) continue;
        dst[0] = 0;
        if (r->action != 2)
        {
            WCHAR dd[MAX_PATH];

            lstrcpyW( dd, r->dst );
            if (r->rec && lstrcmpiW( dir, root ))
            {
                const WCHAR *rel = dir + lstrlenW( root );

                while (*rel == '\\') rel++;
                if (*rel) path_join( dd, r->dst, rel );
            }
            if (!lstrcmpiW( dir, dd )) continue;
            if (lstrlenW( dd ) + 1 + lstrlenW( fd.cFileName ) >= MAX_PATH - 12) continue;
            path_join( dst, dd, fd.cFileName );
        }
        fa_plan_add( full, dst, sz, r->action );
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
}

static BOOL fa_rule_collect( const struct fa_rule *r )
{
    FILETIME now;
    WCHAR sp[600], *c;

    if (!r->src[0] || (r->action != 2 && !r->dst[0])) return FALSE;
    GetSystemTimeAsFileTime( &now );
    lstrcpynW( sp, r->src, 600 );
    c = sp;
    while (*c)
    {
        WCHAR *e = wcschr( c, ';' ), *s0;
        int l;

        if (e) *e = 0;
        s0 = c;
        while (*s0 == ' ') s0++;
        l = lstrlenW( s0 );
        while (l > 3 && (s0[l - 1] == ' ' || s0[l - 1] == '\\')) s0[--l] = 0;
        if (*s0 && dir_exists_w( s0 )) fa_rule_walk( r, s0, s0, 0, now );
        if (!e) break;
        c = e + 1;
    }
    return TRUE;
}

static void fa_log_path( WCHAR *out ) { WCHAR d[MAX_PATH]; fa_cfg_dir( d ); path_join( out, d, L"file_rules_last.txt" ); }

/* previews the plan, asks, runs it, and keeps an undo log of moves and copies */
static BOOL fa_silent;                       /* scheduled run: no questions, status line only */

static void fa_plan_exec( HWND owner, const WCHAR *title )
{
    WCHAR msg[300];
    int i, ok = 0, fail = 0, nmove = 0, ncopy = 0, ndel = 0;
    struct fa_sb log = { 0 };

    if (!fa_nplans) { if (!fa_silent) MessageBoxW( owner, L"No file matches the rule(s).", title, MB_OK | MB_ICONINFORMATION ); return; }
    for (i = 0; i < fa_nplans; i++) { if (fa_plans[i].action == 0) nmove++; else if (fa_plans[i].action == 1) ncopy++; else ndel++; }
    wsprintfW( msg, L"%d file(s) match:\n  %d to move, %d to copy, %d to delete (Recycle Bin)%s\n\nRun now?", fa_nplans, nmove, ncopy, ndel,
               fa_plans_trunc ? L"\n\n(Only the first 5000 files are included in one run.)" : L"" );
    if (!fa_silent && MessageBoxW( owner, msg, title, MB_YESNO | MB_ICONQUESTION ) != IDYES) return;
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    for (i = 0; i < fa_nplans; i++)
    {
        struct fa_plan *p = &fa_plans[i];
        BOOL good;

        if (p->action == 2) good = fa_trash( p->src );
        else
        {
            WCHAR dir[MAX_PATH], dst[MAX_PATH];

            lstrcpyW( dst, p->dst );
            fa_parent( dst, dir );
            SHCreateDirectoryExW( NULL, dir, NULL );
            if (fa_exists( dst ))   /* "name (2).ext" when the target name is taken */
            {
                WCHAR base[MAX_PATH], ext[64], cand[MAX_PATH], d2[MAX_PATH];

                lstrcpynW( base, PathFindFileNameW( dst ), MAX_PATH );
                lstrcpynW( ext, PathFindExtensionW( base ), 64 );
                *PathFindExtensionW( base ) = 0;
                fa_parent( dst, d2 );
                unique_name( d2, base, ext, cand );
                path_join( dst, d2, cand );
            }
            good = p->action == 1 ? CopyFileW( p->src, dst, TRUE ) : MoveFileExW( p->src, dst, MOVEFILE_COPY_ALLOWED );
            if (good)
            {
                WCHAR k[8];

                wsprintfW( k, L"%d\t", p->action );
                fa_sb_add( &log, k ); fa_sb_add( &log, p->src ); fa_sb_add( &log, L"\t" ); fa_sb_add( &log, dst ); fa_sb_add( &log, L"\n" );
            }
        }
        if (good) ok++; else fail++;
    }
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
    if (log.s) { WCHAR lp[MAX_PATH]; fa_log_path( lp ); fa_write_text( lp, log.s ); }
    free( log.s );
    if (fail) wsprintfW( msg, L"File rules: %d done, %d failed.", ok, fail );
    else wsprintfW( msg, L"File rules: %d file(s) done. \"Undo last run\" puts moved and copied files back.", ok );
    { WCHAR lg[340]; wsprintfW( lg, L"%s: %s", title, msg ); fa_log( L"rules", lg ); }
    if (fa_silent)
    {
        WCHAR st[200];

        wsprintfW( st, L"Scheduled rule \"%s\": %d done, %d failed", title, ok, fail );
        lstrcpynW( status_text, st, ARRAY_SIZE(status_text) );
        if (main_wnd) { InvalidateRect( main_wnd, &r_status, FALSE ); reload_folder( TRUE ); }
        return;
    }
    fa_say( msg, fail ? MB_ICONWARNING : MB_ICONINFORMATION );
    if (main_wnd) reload_folder( TRUE );
}

static void fa_rules_undo( HWND owner )
{
    WCHAR lp[MAX_PATH], *t, *pos, *ln, msg[160];
    int ok = 0, fail = 0, n = 0, i;
    WCHAR **lines;

    fa_log_path( lp );
    t = fa_read_text( lp );
    if (!t) { MessageBoxW( owner, L"There is no file-rules run to undo.", L"File rules", MB_OK | MB_ICONINFORMATION ); return; }
    lines = calloc( 5200, sizeof(*lines) );
    pos = t;
    while (lines && (ln = fa_next_line( &pos )) && n < 5200) lines[n++] = ln;
    for (i = n - 1; i >= 0; i--)    /* newest first */
    {
        WCHAR *a = wcschr( lines[i], '\t' ), *b;

        if (!a) { fail++; continue; }
        *a++ = 0;
        b = wcschr( a, '\t' );
        if (!b) { fail++; continue; }
        *b++ = 0;
        if (lines[i][0] == '0') { if (MoveFileExW( b, a, MOVEFILE_COPY_ALLOWED )) ok++; else fail++; }
        else if (DeleteFileW( b )) ok++;
        else fail++;
    }
    free( lines );
    free( t );
    DeleteFileW( lp );
    wsprintfW( msg, L"Undone: %d, failed: %d.", ok, fail );
    fa_log( L"rules", msg );
    fa_say( msg, fail ? MB_ICONWARNING : MB_ICONINFORMATION );
    if (main_wnd) reload_folder( TRUE );
}

static BOOL fa_rule_edit( HWND owner, struct fa_rule *r, BOOL isnew )
{
    static const WCHAR *const acts[3] = { L"Move the files", L"Copy the files", L"Delete the files (Recycle Bin)" };
    struct fa_field fl[8];
    struct fa_form f;
    struct fa_rule *w = malloc( sizeof(*w) );
    WCHAR minkb[16], maxkb[16], mind[16], maxd[16];
    int res, act, en, rec;
    BOOL ok = FALSE;

    if (!w) return FALSE;
    *w = *r;
    if (isnew) { w->enabled = 1; w->rec = 0; w->action = 0; lstrcpyW( w->name, L"New rule" ); }
    act = w->action; en = w->enabled; rec = w->rec;
    memset( fl, 0, sizeof(fl) );
    fl[0].kind = FFK_EDIT; fl[0].label = L"Rule name"; fl[0].buf = w->name; fl[0].cap = 80;
    fl[1].kind = FFK_BROWSE; fl[1].label = L"Source folder(s) - separate several with ;"; fl[1].buf = w->src; fl[1].cap = 600;
    fl[2].kind = FFK_BROWSE; fl[2].label = L"Destination folder (not used when deleting)"; fl[2].buf = w->dst; fl[2].cap = MAX_PATH;
    fl[3].kind = FFK_EDIT; fl[3].label = L"Extensions (for example: jpg;png;gif - empty = all)"; fl[3].buf = w->exts; fl[3].cap = 160;
    fl[4].kind = FFK_EDIT; fl[4].label = L"Name pattern (for example: report*.pdf - empty = all)"; fl[4].buf = w->pat; fl[4].cap = 120;
    fl[5].kind = FFK_EDIT; fl[5].label = L"Leave out names matching"; fl[5].buf = w->excl; fl[5].cap = 120;
    fl[6].kind = FFK_COMBO; fl[6].label = L"Action"; fl[6].items = acts; fl[6].nitems = 3; fl[6].val = &act;
    memset( &f, 0, sizeof(f) );
    f.title = isnew ? L"New file rule (.wr) - what to look for" : L"Edit file rule (.wr) - what to look for"; f.f = fl; f.n = 7;
    f.btn[0] = L"Next"; f.btn[1] = L"Cancel"; f.nbtn = 2; f.width = S( 600 );
    res = fa_form_run( owner, &f );
    if (res == 1)
    {
        wsprintfW( minkb, L"%d", w->minkb ); wsprintfW( maxkb, L"%d", w->maxkb ); wsprintfW( mind, L"%d", w->mind ); wsprintfW( maxd, L"%d", w->maxd );
        memset( fl, 0, sizeof(fl) );
        fl[0].kind = FFK_CHECK; fl[0].label = L"Rule is on"; fl[0].val = &en;
        fl[1].kind = FFK_CHECK; fl[1].label = L"Include sub-folders (the folder layout is kept in the destination)"; fl[1].val = &rec;
        fl[2].kind = FFK_EDIT; fl[2].label = L"Only files larger than ... KB (0 = no limit)"; fl[2].buf = minkb; fl[2].cap = 16;
        fl[3].kind = FFK_EDIT; fl[3].label = L"Only files smaller than ... KB (0 = no limit)"; fl[3].buf = maxkb; fl[3].cap = 16;
        fl[4].kind = FFK_EDIT; fl[4].label = L"Only files older than ... days (0 = no limit)"; fl[4].buf = mind; fl[4].cap = 16;
        fl[5].kind = FFK_EDIT; fl[5].label = L"Only files newer than ... days (0 = no limit)"; fl[5].buf = maxd; fl[5].cap = 16;
        fl[6].kind = FFK_EDIT; fl[6].label = L"Note (optional)"; fl[6].buf = w->note; fl[6].cap = 400;
        memset( &f, 0, sizeof(f) );
        f.title = L"File rule (.wr) - limits"; f.f = fl; f.n = 7; f.btn[0] = L"Next"; f.btn[1] = L"Cancel"; f.nbtn = 2; f.width = S( 560 );
        res = fa_form_run( owner, &f );
        if (res == 1)
        {
            static const WCHAR *const scheds[4] = { L"Only when I run it", L"Every N minutes", L"When File Explorer starts", L"Every day at a time" };
            WCHAR ev[16], hh[16], mm[16];
            int sch = w->sched;

            wsprintfW( ev, L"%d", w->every ); wsprintfW( hh, L"%d", w->todh ); wsprintfW( mm, L"%d", w->todm );
            memset( fl, 0, sizeof(fl) );
            fl[0].kind = FFK_NOTE; fl[0].label = L"Scheduled rules run by themselves (without asking) while File Explorer is open. Every run can be undone.";
            fl[1].kind = FFK_COMBO; fl[1].label = L"Run"; fl[1].items = scheds; fl[1].nitems = 4; fl[1].val = &sch;
            fl[2].kind = FFK_EDIT; fl[2].label = L"Every ... minutes"; fl[2].buf = ev; fl[2].cap = 16;
            fl[3].kind = FFK_EDIT; fl[3].label = L"Daily at hour (0-23)"; fl[3].buf = hh; fl[3].cap = 16;
            fl[4].kind = FFK_EDIT; fl[4].label = L"Daily at minute (0-59)"; fl[4].buf = mm; fl[4].cap = 16;
            memset( &f, 0, sizeof(f) );
            f.title = L"File rule (.wr) - schedule"; f.f = fl; f.n = 5; f.btn[0] = L"Save"; f.btn[1] = L"Cancel"; f.nbtn = 2;
            if (fa_form_run( owner, &f ) != 1) res = 0;
            else
            {
                w->sched = max( 0, min( 3, sch ) ); w->every = max( 1, StrToIntW( ev ) );
                w->todh = max( 0, min( 23, StrToIntW( hh ) ) ); w->todm = max( 0, min( 59, StrToIntW( mm ) ) );
            }
        }
        if (res == 1)
        {
            w->action = max( 0, min( 2, act ) ); w->enabled = en; w->rec = rec;
            w->minkb = StrToIntW( minkb ); w->maxkb = StrToIntW( maxkb ); w->mind = StrToIntW( mind ); w->maxd = StrToIntW( maxd );
            if (!w->name[0]) lstrcpyW( w->name, L"Rule" );
            *r = *w;
            ok = TRUE;
        }
    }
    free( w );
    return ok;
}

static void fa_rules_fill( HWND lb )
{
    int i;

    fa_rules_load();
    for (i = 0; i < fa_nrules; i++)
    {
        WCHAR t[400];

        wsprintfW( t, L"%s%s   -   %s", fa_rules[i].enabled ? L"" : L"[off]  ", fa_rules[i].name,
                   fa_rules[i].action == 0 ? L"move" : fa_rules[i].action == 1 ? L"copy" : L"delete" );
        SendMessageW( lb, LB_ADDSTRING, 0, (LPARAM)t );
    }
}

static void fa_rules_act( HWND wnd, int btn, int sel )
{
    int i;
    WCHAR p[MAX_PATH];

    switch (btn)
    {
    case 0:
        if (sel < 0 || sel >= fa_nrules) { MessageBoxW( wnd, L"Select a rule first.", L"File rules", MB_OK | MB_ICONINFORMATION ); break; }
        fa_plan_clear();
        if (!fa_rule_collect( &fa_rules[sel] )) MessageBoxW( wnd, L"The rule is incomplete (source or destination is missing).", L"File rules", MB_OK | MB_ICONWARNING );
        else fa_plan_exec( wnd, fa_rules[sel].name );
        fa_plan_clear();
        break;
    case 1:
        fa_plan_clear();
        for (i = 0; i < fa_nrules; i++) if (fa_rules[i].enabled) fa_rule_collect( &fa_rules[i] );
        fa_plan_exec( wnd, L"Run all rules" );
        fa_plan_clear();
        break;
    case 2:
        if (fa_nrules < FA_MAXRULES)
        {
            struct fa_rule *r = calloc( 1, sizeof(*r) );

            if (r && fa_rule_edit( wnd, r, TRUE )) fa_rule_save( r );
            free( r );
        }
        break;
    case 3:
        if (sel >= 0 && sel < fa_nrules)
        {
            struct fa_rule *r = malloc( sizeof(*r) );

            if (r) { *r = fa_rules[sel]; if (fa_rule_edit( wnd, r, FALSE )) fa_rule_save( r ); free( r ); }
        }
        break;
    case 4:
        if (sel >= 0 && sel < fa_nrules && fa_ask( L"Delete this rule (.wr file)?", L"File rules" )) fa_trash( fa_rules[sel].file );
        break;
    case 5: fa_rules_undo( wnd ); break;
    case 6: fa_gs_folder( p ); ShellExecuteW( wnd, L"open", p, NULL, NULL, SW_SHOWNORMAL ); break;
    }
}

static void fa_rules_window( HWND owner )
{
    struct fa_lw l;

    memset( &l, 0, sizeof(l) );
    l.title = L"File & folder rules (.wr)";
    l.note = L"A rule moves, copies or deletes files that match its filters. Each rule is one .wr file in the backups folder. Every run is previewed first and can be undone.";
    l.btn[0] = L"Run selected rule"; l.btn[1] = L"Run all rules that are on"; l.btn[2] = L"New rule...";
    l.btn[3] = L"Edit rule..."; l.btn[4] = L"Delete rule"; l.btn[5] = L"Undo last run"; l.btn[6] = L"Open rules folder"; l.nbtn = 7;
    l.fill = fa_rules_fill; l.act = fa_rules_act;
    fa_lw_run( owner, &l );
}

/* opening a .wr: Run / Edit */
static BOOL fa_rule_open( HWND owner, const WCHAR *file )
{
    struct fa_rule *r = calloc( 1, sizeof(*r) );
    struct fa_field fl[2];
    struct fa_form f;
    WCHAR head[200];
    int res;

    if (!r) return FALSE;
    if (!fa_rule_load_file( file, r )) { free( r ); fa_say( L"This is not a valid file rule (.wr).", MB_ICONWARNING ); return TRUE; }
    wsprintfW( head, L"Rule: %s", r->name );
    memset( fl, 0, sizeof(fl) );
    fl[0].kind = FFK_HEAD; fl[0].label = head;
    fl[1].kind = FFK_NOTE; fl[1].label = r->note[0] ? r->note : L"Run the rule now, or edit it.";
    memset( &f, 0, sizeof(f) );
    f.title = L"File rule (.wr)"; f.f = fl; f.n = 2; f.btn[0] = L"Run"; f.btn[1] = L"Edit"; f.btn[2] = L"Cancel"; f.nbtn = 3;
    res = fa_form_run( owner, &f );
    if (res == 1)
    {
        fa_plan_clear();
        if (fa_rule_collect( r )) fa_plan_exec( owner, r->name ); else fa_say( L"The rule is incomplete.", MB_ICONWARNING );
        fa_plan_clear();
    }
    else if (res == 2 && fa_rule_edit( owner, r, FALSE )) fa_rule_save( r );
    free( r );
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* .fmb: backup of this File Explorer's settings                           */
/* ------------------------------------------------------------------ */
static void fa_reg_dump( const WCHAR *rel, struct fa_sb *sb, int depth )
{
    WCHAR key[300], line[1200];
    HKEY k;
    DWORD i;

    if (rel[0]) wsprintfW( key, L"%s\\%s", FM_KEY, rel ); else lstrcpyW( key, FM_KEY );
    if (RegOpenKeyExW( HKEY_CURRENT_USER, key, 0, KEY_READ, &k )) return;
    wsprintfW( line, L"K\t%s\n", rel );
    fa_sb_add( sb, line );
    for (i = 0;; i++)
    {
        WCHAR name[260];
        BYTE data[2200];
        DWORD nl = ARRAY_SIZE(name), dl = sizeof(data) - 4, type;

        if (RegEnumValueW( k, i, name, &nl, NULL, &type, data, &dl )) break;
        if (type == REG_DWORD && dl == 4) wsprintfW( line, L"V\t%s\tD\t%u\n", name, *(DWORD *)data );
        else if (type == REG_SZ)
        {
            WCHAR *s = (WCHAR *)data;

            s[dl / 2] = 0;
            fa_rule_clean( s );
            wsprintfW( line, L"V\t%s\tS\t%s\n", name, s );
        }
        else continue;
        fa_sb_add( sb, line );
    }
    if (depth < 3)
        for (i = 0;; i++)
        {
            WCHAR sub[120], rr[240];
            DWORD sl = ARRAY_SIZE(sub);

            if (RegEnumKeyExW( k, i, sub, &sl, NULL, NULL, NULL, NULL )) break;
            if (rel[0]) wsprintfW( rr, L"%s\\%s", rel, sub ); else lstrcpyW( rr, sub );
            fa_reg_dump( rr, sb, depth + 1 );
        }
    RegCloseKey( k );
}

static void fa_fmb_backup( HWND owner )
{
    struct fa_sb sb = { 0 };
    WCHAR dir[MAX_PATH], st[32], fn[100], out[MAX_PATH], tmp[MAX_PATH], msg[MAX_PATH + 60];
    char *u8 = NULL;
    BOOL ok;

    fa_sb_add( &sb, L"FilesAppBackup=1\nsource=WineFileExplorer\n" );
    fa_reg_dump( L"", &sb, 0 );
    fa_text_to_utf8( sb.s, &u8 );
    free( sb.s );
    if (!u8) return;
    fa_gs_folder( dir );
    fa_stamp( st );
    wsprintfW( fn, L"FileExplorer_settings_%s.fmb", st );
    path_join( out, dir, fn );
    wsprintfW( tmp, L"%s.tmp", out );
    DeleteFileW( tmp );
    zip_manifest_name = "_fmbackup.txt";
    zip_manifest_text = u8;
    zip_rel_n = 0;
    ok = zip_create( tmp, L"\0" );
    zip_manifest_name = zip_manifest_text = NULL;
    free( u8 );
    if (ok) ok = MoveFileExW( tmp, out, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED ) != 0;
    if (!ok) DeleteFileW( tmp );
    if (ok) { wsprintfW( msg, L"Settings backup saved:\n%s", out ); fa_say( msg, MB_ICONINFORMATION ); }
    else MessageBoxW( owner, L"The settings backup failed.", L"File Explorer", MB_OK | MB_ICONWARNING );
}

static BOOL fa_fmb_open( HWND owner, const WCHAR *file )
{
    WCHAR *t = fa_zip_text( file, "_fmbackup.txt" ), *pos, *ln, rel[240];
    int nv = 0;

    if (!t || !wcsstr( t, L"FilesAppBackup=1" ))
    {
        free( t );
        fa_say( L"This .fmb file has no File Explorer settings (it may be a FileAngel app backup).", MB_ICONWARNING );
        return TRUE;
    }
    if (MessageBoxW( owner, L"Restore the File Explorer settings from this backup?\n\nCurrent settings are replaced. Reopen File Explorer afterwards.", L"Restore settings", MB_YESNO | MB_ICONQUESTION ) != IDYES)
    {
        free( t );
        return TRUE;
    }
    rel[0] = 0;
    pos = t;
    while ((ln = fa_next_line( &pos )))
    {
        if (ln[0] == 'K' && ln[1] == '\t') lstrcpynW( rel, ln + 2, 240 );
        else if (ln[0] == 'V' && ln[1] == '\t')
        {
            WCHAR *name = ln + 2, *ty = wcschr( name, '\t' ), *val;

            if (!ty) continue;
            *ty++ = 0;
            val = wcschr( ty, '\t' );
            if (!val) continue;
            *val++ = 0;
            if (*ty == 'D') { WCHAR key[300]; HKEY k; DWORD v = (DWORD)StrToIntW( val ); if (rel[0]) wsprintfW( key, L"%s\\%s", FM_KEY, rel ); else lstrcpyW( key, FM_KEY );
                               if (!RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL )) { RegSetValueExW( k, name, 0, REG_DWORD, (BYTE *)&v, 4 ); RegCloseKey( k ); nv++; } }
            else if (*ty == 'S') { fa_reg_sets( rel, name, val ); nv++; }
        }
    }
    free( t );
    { WCHAR msg[100]; wsprintfW( msg, L"Restored %d setting(s). Reopen File Explorer to see them.", nv ); fa_say( msg, MB_ICONINFORMATION ); }
    return TRUE;
}

static void fa_fmb_restore( HWND owner )
{
    WCHAR p[MAX_PATH];

    if (fa_browse( owner, L"Choose a .fmb settings backup", p, TRUE ) && fa_has_ext( p, L".fmb" )) fa_fmb_open( owner, p );
}

/* ------------------------------------------------------------------ */
/* file types: .gs .wcb .wr .wel .fmb open here                            */
/* ------------------------------------------------------------------ */
static const WCHAR *const fa_exts[5] = { L".gs", L".wcb", L".wr", L".wel", L".fmb" };
static const WCHAR *const fa_ext_names[5] = { L"Game save", L"Winlator container backup", L"File rule", L"Locked file", L"File Explorer settings backup" };

static BOOL fa_is_type( const WCHAR *p )
{
    const WCHAR *e = PathFindExtensionW( p );
    int i;

    for (i = 0; i < 5; i++) if (!lstrcmpiW( e, fa_exts[i] )) return TRUE;
    return FALSE;
}

static void fa_register_types( BOOL say )
{
    WCHAR exe[MAX_PATH], cmd[MAX_PATH + 20];
    int i;

    GetModuleFileNameW( NULL, exe, MAX_PATH );
    wsprintfW( cmd, L"\"%s\" /fa \"%%1\"", exe );
    for (i = 0; i < 5; i++)
    {
        WCHAR key[100], prog[60], icon[MAX_PATH + 8];
        HKEY k;

        wsprintfW( prog, L"WineFmFile%s", fa_exts[i] );
        wsprintfW( key, L"Software\\Classes\\%s", fa_exts[i] );
        if (!RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL ))
        {
            RegSetValueExW( k, NULL, 0, REG_SZ, (BYTE *)prog, (lstrlenW( prog ) + 1) * sizeof(WCHAR) );
            RegCloseKey( k );
        }
        wsprintfW( key, L"Software\\Classes\\%s", prog );
        if (!RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL ))
        {
            RegSetValueExW( k, NULL, 0, REG_SZ, (BYTE *)fa_ext_names[i], (lstrlenW( fa_ext_names[i] ) + 1) * sizeof(WCHAR) );
            RegCloseKey( k );
        }
        wsprintfW( key, L"Software\\Classes\\%s\\shell\\open\\command", prog );
        if (!RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL ))
        {
            RegSetValueExW( k, NULL, 0, REG_SZ, (BYTE *)cmd, (lstrlenW( cmd ) + 1) * sizeof(WCHAR) );
            RegCloseKey( k );
        }
        wsprintfW( key, L"Software\\Classes\\%s\\DefaultIcon", prog );
        wsprintfW( icon, L"%s,0", exe );
        if (!RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL ))
        {
            RegSetValueExW( k, NULL, 0, REG_SZ, (BYTE *)icon, (lstrlenW( icon ) + 1) * sizeof(WCHAR) );
            RegCloseKey( k );
        }
    }
    reg_set( L"FaTypes", 1 );
    SHChangeNotify( SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL );
    if (say) fa_say( L".gs, .wcb, .wr, .wel and .fmb files now open with this File Explorer.", MB_ICONINFORMATION );
}


/* Extract window: destination folder (browse), optional sub-folder named after the archive */
static void fa_extract_to( void )
{
    WCHAR zip[MAX_PATH], dest[MAX_PATH], name[MAX_PATH], full[MAX_PATH], msg[200];
    struct fa_field fl[3];
    struct fa_form f;
    int sub = 1, n;

    if (!fa_selected( zip ) || !fa_has_ext( zip, L".zip" )) { fa_say( L"Select a .zip file first.", MB_ICONINFORMATION ); return; }
    fa_parent( zip, dest );
    memset( fl, 0, sizeof(fl) );
    fl[0].kind = FFK_HEAD; fl[0].label = PathFindFileNameW( zip );
    fl[1].kind = FFK_BROWSE; fl[1].label = L"Extract to folder"; fl[1].buf = dest; fl[1].cap = MAX_PATH;
    fl[2].kind = FFK_CHECK; fl[2].label = L"Put the files in a new folder named after the archive"; fl[2].val = &sub;
    memset( &f, 0, sizeof(f) );
    f.title = L"Extract"; f.f = fl; f.n = 3; f.btn[0] = L"Extract"; f.btn[1] = L"Cancel"; f.nbtn = 2;
    if (fa_form_run( main_wnd, &f ) != 1 || !dest[0]) return;
    if (sub)
    {
        lstrcpynW( name, PathFindFileNameW( zip ), MAX_PATH );
        *PathFindExtensionW( name ) = 0;
        { WCHAR cand[MAX_PATH]; unique_name( dest, name, L"", cand ); path_join( full, dest, cand ); }
    }
    else lstrcpyW( full, dest );
    SHCreateDirectoryExW( NULL, full, NULL );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    n = zip_extract( zip, full, 0 );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
    if (n < 0) fa_say( L"The archive could not be read.", MB_ICONWARNING );
    else { wsprintfW( msg, L"%d file(s) extracted.", n ); fa_say( msg, MB_ICONINFORMATION ); reload_folder( TRUE ); }
}


/* ------------------------------------------------------------------ */
/* scheduled rules: checked once a minute while File Explorer is open      */
/* ------------------------------------------------------------------ */
static void fa_sched_check( BOOL onstart )
{
    int i;
    FILETIME ft;
    ULONGLONG nowmin;
    SYSTEMTIME lt;
    int today;

    if (fa_top || fa_silent) return;                      /* a File Explorer window is busy */
    GetSystemTimeAsFileTime( &ft );
    nowmin = (((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 600000000ULL;
    GetLocalTime( &lt );
    today = lt.wYear * 10000 + lt.wMonth * 100 + lt.wDay;
    fa_rules_load();
    for (i = 0; i < fa_nrules; i++)
    {
        struct fa_rule *r = &fa_rules[i];
        WCHAR key[140], val[32];
        int last = 0;
        BOOL due = FALSE;

        if (!r->enabled || r->sched <= 0) continue;
        wsprintfW( key, L"Last_%s", PathFindFileNameW( r->file ) );
        if (fa_reg_gets( L"RuleRuns", key, val, 32 )) last = StrToIntW( val );
        if (r->sched == 2) due = onstart;
        else if (r->sched == 1)
        {
            if (!last) { wsprintfW( val, L"%d", (int)nowmin ); fa_reg_sets( L"RuleRuns", key, val ); }
            else due = nowmin >= (ULONGLONG)last + (ULONGLONG)r->every;
        }
        else if (r->sched == 3)
            due = last != today && (lt.wHour > r->todh || (lt.wHour == r->todh && lt.wMinute >= r->todm));
        if (!due) continue;
        wsprintfW( val, L"%d", r->sched == 3 ? today : (int)nowmin );
        fa_reg_sets( L"RuleRuns", key, val );
        fa_plan_clear();
        if (fa_rule_collect( r ))
        {
            fa_silent = TRUE;
            fa_plan_exec( NULL, r->name );
            fa_silent = FALSE;
        }
        fa_plan_clear();
    }
}

static VOID CALLBACK fa_sched_cb( HWND h, UINT m, UINT_PTR id, DWORD t ) { (void)h; (void)m; (void)id; (void)t; fa_sched_check( FALSE ); }

static VOID CALLBACK fa_sched_start_cb( HWND h, UINT m, UINT_PTR id, DWORD t )
{
    (void)m; (void)t;
    KillTimer( h, id );
    fa_sched_check( TRUE );
}

static void fa_sched_init( void )
{
    SetTimer( NULL, 0, 4000, fa_sched_start_cb );
    SetTimer( NULL, 0, 60000, fa_sched_cb );
}

/* ------------------------------------------------------------------ */
/* Compress window                                                          */
/* ------------------------------------------------------------------ */
static void fa_compress_to( void )
{
    static const WCHAR *const fmts[2] = { L"Zip - compressed (deflate)", L"Zip - stored (no compression, fastest)" };
    WCHAR *list = calloc( max( 1, sel_count ) * MAX_PATH + 4, sizeof(WCHAR) ), *lp;
    WCHAR name[MAX_PATH], dest[MAX_PATH], cand[MAX_PATH], out[MAX_PATH], msg[MAX_PATH + 60];
    WCHAR (*paths)[MAX_PATH];
    struct fa_field fl[4];
    struct fa_form f;
    int i, n = 0, fmt = 0, del = 0;
    BOOL ok;

    paths = calloc( max( 1, sel_count ), sizeof(*paths) );
    if (!list || !paths || !cur_path[0]) { free( list ); free( paths ); return; }
    lp = list;
    for (i = next_selected( -1 ); i >= 0 && n < sel_count; i = next_selected( i ))
    {
        WCHAR p[MAX_PATH];

        if (!selected_path( i, p )) continue;
        lstrcpyW( paths[n++], p );
        lstrcpyW( lp, p ); lp += lstrlenW( lp ) + 1;
    }
    if (!n) { free( list ); free( paths ); fa_say( L"Select the files or folders to compress first.", MB_ICONINFORMATION ); return; }
    lstrcpynW( name, n == 1 ? PathFindFileNameW( paths[0] ) : PathFindFileNameW( cur_path ), MAX_PATH );
    if (n == 1 && !dir_exists_w( paths[0] )) *PathFindExtensionW( name ) = 0;
    if (!name[0]) lstrcpyW( name, L"Archive" );
    lstrcpyW( dest, cur_path );
    memset( fl, 0, sizeof(fl) );
    fl[0].kind = FFK_EDIT; fl[0].label = L"Archive name"; fl[0].buf = name; fl[0].cap = MAX_PATH;
    fl[1].kind = FFK_BROWSE; fl[1].label = L"Save in folder"; fl[1].buf = dest; fl[1].cap = MAX_PATH;
    fl[2].kind = FFK_COMBO; fl[2].label = L"Format"; fl[2].items = fmts; fl[2].nitems = 2; fl[2].val = &fmt;
    fl[3].kind = FFK_CHECK; fl[3].label = L"Move the original files to the Recycle Bin afterwards"; fl[3].val = &del;
    memset( &f, 0, sizeof(f) );
    f.title = L"Compress"; f.f = fl; f.n = 4; f.btn[0] = L"Compress"; f.btn[1] = L"Cancel"; f.nbtn = 2;
    if (fa_form_run( main_wnd, &f ) != 1 || !name[0] || !dest[0]) { free( list ); free( paths ); return; }
    fa_clean_name( name );
    SHCreateDirectoryExW( NULL, dest, NULL );
    unique_name( dest, name, L".zip", cand );
    path_join( out, dest, cand );
    zip_level = (fmt == 0);
    zip_rel_n = 0;
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    ok = zip_create( out, list );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
    zip_level = TRUE;
    if (ok)
    {
        if (del) for (i = 0; i < n; i++) fa_trash( paths[i] );
        wsprintfW( msg, L"Created:\n%s", out );
        fa_say( msg, MB_ICONINFORMATION );
        reload_folder( TRUE );
    }
    else fa_say( L"The archive could not be created.", MB_ICONWARNING );
    free( list );
    free( paths );
}

/* ------------------------------------------------------------------ */
/* Archive browser: look inside a zip (.zip .gs .wcb .fmb .jar) like a      */
/* folder, open files, extract a selection or everything                   */
/* ------------------------------------------------------------------ */
struct fa_ze { WCHAR name[MAX_PATH]; BOOL dir; DWORD usize, csize; };
struct fa_zv { WCHAR label[320], path[MAX_PATH]; BOOL dir; };

static struct fa_ze *fa_ze_all;
static int fa_ze_n;
static struct fa_zv *fa_zv_list;
static int fa_zv_n;
static WCHAR fa_ze_zip[MAX_PATH], fa_ze_cur[MAX_PATH];

static BOOL fa_ze_load( const WCHAR *zip )
{
    HANDLE f = CreateFileW( zip, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
    BYTE *tail = malloc( 66000 ), *cd = NULL;
    DWORD fsize, tl, got, i, cd_size, cd_off, entries, pos = 0;
    int eocd = -1;

    free( fa_ze_all ); fa_ze_all = NULL; fa_ze_n = 0;
    if (f == INVALID_HANDLE_VALUE || !tail) { if (f != INVALID_HANDLE_VALUE) CloseHandle( f ); free( tail ); return FALSE; }
    fsize = GetFileSize( f, NULL );
    if (fsize == INVALID_FILE_SIZE || fsize < 22) goto fail;
    tl = fsize < 66000 ? fsize : 66000;
    SetFilePointer( f, (LONG)(fsize - tl), NULL, FILE_BEGIN );
    if (!ReadFile( f, tail, tl, &got, NULL ) || got != tl) goto fail;
    for (i = tl - 22 + 1; i-- > 0; ) if (rd32( tail + i ) == 0x06054b50) { eocd = (int)i; break; }
    if (eocd < 0) goto fail;
    entries = rd16( tail + eocd + 10 ); cd_size = rd32( tail + eocd + 12 ); cd_off = rd32( tail + eocd + 16 );
    if (cd_off > fsize || cd_size > fsize - cd_off || cd_size > 64u * 1024 * 1024 || !(cd = malloc( cd_size ? cd_size : 1 ))) goto fail;
    SetFilePointer( f, (LONG)cd_off, NULL, FILE_BEGIN );
    if (!ReadFile( f, cd, cd_size, &got, NULL ) || got != cd_size) goto fail;
    if (entries > 30000) entries = 30000;
    fa_ze_all = calloc( entries ? entries : 1, sizeof(*fa_ze_all) );
    if (!fa_ze_all) goto fail;
    for (i = 0; i < entries; i++)
    {
        const BYTE *r = cd + pos;
        DWORD nlen, xlen, clen;
        char nm[MAX_PATH * 3];
        WORD flags;
        struct fa_ze *e;
        int k, l;

        if (pos + 46 > cd_size || rd32( r ) != 0x02014b50) break;
        flags = (WORD)rd16( r + 8 );
        nlen = rd16( r + 28 ); xlen = rd16( r + 30 ); clen = rd16( r + 32 );
        if (pos + 46 + nlen + xlen + clen > cd_size || nlen == 0 || nlen >= sizeof(nm)) break;
        memcpy( nm, r + 46, nlen ); nm[nlen] = 0;
        e = &fa_ze_all[fa_ze_n];
        if (MultiByteToWideChar( (flags & 0x0800) ? CP_UTF8 : CP_OEMCP, 0, nm, -1, e->name, MAX_PATH ))
        {
            for (k = 0; e->name[k]; k++) if (e->name[k] == '/') e->name[k] = '\\';
            l = lstrlenW( e->name );
            if (l && e->name[l - 1] == '\\') { e->name[l - 1] = 0; e->dir = TRUE; }
            e->csize = rd32( r + 20 ); e->usize = rd32( r + 24 );
            if (e->name[0]) fa_ze_n++;
        }
        pos += 46 + nlen + xlen + clen;
    }
    free( cd ); free( tail ); CloseHandle( f );
    return TRUE;
fail:
    free( cd ); free( tail ); CloseHandle( f );
    return FALSE;
}

static void fa_zv_build( void )
{
    int i, k, cl = lstrlenW( fa_ze_cur );

    free( fa_zv_list );
    fa_zv_list = calloc( fa_ze_n + 1, sizeof(*fa_zv_list) );
    fa_zv_n = 0;
    if (!fa_zv_list) return;
    for (i = 0; i < fa_ze_n; i++)
    {
        const WCHAR *rest = fa_ze_all[i].name, *sl;
        WCHAR comp[MAX_PATH];
        BOOL isdir = fa_ze_all[i].dir, dup = FALSE;
        struct fa_zv *v;

        if (cl)
        {
            if (_wcsnicmp( rest, fa_ze_cur, cl ) || rest[cl] != '\\') continue;
            rest += cl + 1;
        }
        if (!*rest) continue;
        sl = wcschr( rest, '\\' );
        if (sl) { lstrcpynW( comp, rest, (int)(sl - rest) + 1 ); isdir = TRUE; }
        else lstrcpynW( comp, rest, MAX_PATH );
        for (k = 0; k < fa_zv_n; k++) if (!lstrcmpiW( fa_zv_list[k].label + (fa_zv_list[k].dir ? 6 : 0), comp ) && fa_zv_list[k].dir == isdir) { dup = TRUE; break; }
        if (dup) continue;
        v = &fa_zv_list[fa_zv_n++];
        v->dir = isdir;
        if (isdir) wsprintfW( v->label, L"[dir] %s", comp );
        else wsprintfW( v->label, L"%s   (%u KB, packed %u KB)", comp, (unsigned)((fa_ze_all[i].usize + 1023) >> 10), (unsigned)((fa_ze_all[i].csize + 1023) >> 10) );
        if (cl) wsprintfW( v->path, L"%s\\%s", fa_ze_cur, comp ); else lstrcpyW( v->path, comp );
    }
}

static void fa_zb_fill( HWND lb )
{
    int i;

    fa_zv_build();
    for (i = 0; i < fa_zv_n; i++) SendMessageW( lb, LB_ADDSTRING, 0, (LPARAM)fa_zv_list[i].label );
}

static void fa_zb_title( HWND wnd )
{
    WCHAR t[MAX_PATH * 2];

    wsprintfW( t, L"%s - \\%s", PathFindFileNameW( fa_ze_zip ), fa_ze_cur );
    SetWindowTextW( wnd, t );
}

static void fa_zb_act( HWND wnd, int btn, int sel )
{
    WCHAR dest[MAX_PATH], msg[100];
    int n;

    switch (btn)
    {
    case 0:
        if (sel < 0 || sel >= fa_zv_n) break;
        if (fa_zv_list[sel].dir) { lstrcpyW( fa_ze_cur, fa_zv_list[sel].path ); fa_zb_title( wnd ); }
        else
        {
            WCHAR tmp[MAX_PATH], full[MAX_PATH];

            GetTempPathW( MAX_PATH, tmp );
            lstrcatW( tmp, L"FaArchive" );
            fa_delete_tree( tmp );
            lstrcpynW( zip_only_prefix, fa_zv_list[sel].path, ARRAY_SIZE(zip_only_prefix) );
            n = zip_extract( fa_ze_zip, tmp, 0 );
            zip_only_prefix[0] = 0;
            path_join( full, tmp, fa_zv_list[sel].path );
            if (n > 0 && fa_exists( full )) ShellExecuteW( wnd, L"open", full, NULL, tmp, SW_SHOWNORMAL );
            else MessageBoxW( wnd, L"This file could not be extracted.", L"Archive", MB_OK | MB_ICONWARNING );
        }
        break;
    case 1:
    {
        WCHAR *sl = wcsrchr( fa_ze_cur, '\\' );

        if (sl) *sl = 0; else fa_ze_cur[0] = 0;
        fa_zb_title( wnd );
        break;
    }
    case 2: case 3:
        if (btn == 2 && (sel < 0 || sel >= fa_zv_n)) { MessageBoxW( wnd, L"Select a file or folder first.", L"Archive", MB_OK | MB_ICONINFORMATION ); break; }
        fa_parent( fa_ze_zip, dest );
        if (!fa_browse( wnd, btn == 2 ? L"Extract the selection to folder" : L"Extract everything to folder", dest, FALSE )) break;
        if (btn == 2) lstrcpynW( zip_only_prefix, fa_zv_list[sel].path, ARRAY_SIZE(zip_only_prefix) );
        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
        n = zip_extract( fa_ze_zip, dest, 0 );
        SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
        zip_only_prefix[0] = 0;
        if (n < 0) wsprintfW( msg, L"The archive could not be read." ); else wsprintfW( msg, L"%d file(s) extracted.", n );
        MessageBoxW( wnd, msg, L"Archive", MB_OK | MB_ICONINFORMATION );
        if (main_wnd) reload_folder( TRUE );
        break;
    }
}

static void fa_archive_browse( void )
{
    struct fa_lw l;
    WCHAR p[MAX_PATH];

    if (!fa_selected( p ) || dir_exists_w( p ) || !(fa_has_ext( p, L".zip" ) || fa_has_ext( p, L".gs" ) || fa_has_ext( p, L".wcb" ) ||
                                                     fa_has_ext( p, L".fmb" ) || fa_has_ext( p, L".jar" )))
    { fa_say( L"Select a .zip archive first.", MB_ICONINFORMATION ); return; }
    lstrcpyW( fa_ze_zip, p );
    fa_ze_cur[0] = 0;
    if (!fa_ze_load( p )) { fa_say( L"The archive could not be read.", MB_ICONWARNING ); return; }
    memset( &l, 0, sizeof(l) );
    l.title = PathFindFileNameW( p );
    l.note = L"Double-click a folder to go in, or a file to open it. Select an item and use Extract selected.";
    l.btn[0] = L"Open"; l.btn[1] = L"Up one folder"; l.btn[2] = L"Extract selected..."; l.btn[3] = L"Extract all..."; l.nbtn = 4;
    l.fill = fa_zb_fill; l.act = fa_zb_act;
    fa_lw_run( main_wnd, &l );
    free( fa_ze_all ); fa_ze_all = NULL; fa_ze_n = 0;
    free( fa_zv_list ); fa_zv_list = NULL; fa_zv_n = 0;
}


/* ------------------------------------------------------------------ */
/* history / logs: <backups folder>\logs\games.txt, winlator.txt, rules.txt  */
/* ------------------------------------------------------------------ */
static void fa_log_file( const WCHAR *kind, WCHAR *out )
{
    WCHAR dir[MAX_PATH], logs[MAX_PATH], fn[40];

    fa_gs_folder( dir );
    path_join( logs, dir, L"logs" );
    SHCreateDirectoryExW( NULL, logs, NULL );
    wsprintfW( fn, L"%s.txt", kind );
    path_join( out, logs, fn );
}

static void fa_log( const WCHAR *kind, const WCHAR *text )
{
    WCHAR path[MAX_PATH], line[900], *c;
    char u8[2800];
    SYSTEMTIME st;
    HANDLE h;
    DWORD w;
    int n;

    fa_log_file( kind, path );
    GetLocalTime( &st );
    wsprintfW( line, L"%04d-%02d-%02d %02d:%02d:%02d   %s\r\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, text );
    for (c = line; c[0] && c[1]; c++) if (*c == '\n' && c[-1] != '\r') *c = ' ';
    for (c = line; *c; c++) if (*c == '\n' && c[1] && c[1] != 0) *c = ' ';
    n = WideCharToMultiByte( CP_UTF8, 0, line, -1, u8, sizeof(u8), NULL, NULL );
    if (n <= 1) return;
    h = CreateFileW( path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
    if (h == INVALID_HANDLE_VALUE) return;
    WriteFile( h, u8, n - 1, &w, NULL );
    CloseHandle( h );
}

static WCHAR fa_hist_kind[16], fa_hist_title[64];
static WCHAR (*fa_hist_lines)[400];
static int fa_hist_n;

static void fa_hist_fill( HWND lb )
{
    WCHAR path[MAX_PATH], *t, *pos, *ln;
    int i;

    free( fa_hist_lines );
    fa_hist_lines = calloc( 1000, sizeof(*fa_hist_lines) );
    fa_hist_n = 0;
    fa_log_file( fa_hist_kind, path );
    t = fa_read_text( path );
    if (t && fa_hist_lines)
    {
        pos = t;
        while ((ln = fa_next_line( &pos )) && fa_hist_n < 1000) { if (*ln) lstrcpynW( fa_hist_lines[fa_hist_n++], ln, 400 ); }
    }
    free( t );
    for (i = fa_hist_n - 1; i >= 0; i--) SendMessageW( lb, LB_ADDSTRING, 0, (LPARAM)fa_hist_lines[i] );   /* newest first */
    if (!fa_hist_n) SendMessageW( lb, LB_ADDSTRING, 0, (LPARAM)L"(no history yet)" );
}

static void fa_hist_act( HWND wnd, int btn, int sel )
{
    WCHAR p[MAX_PATH];

    (void)sel;
    if (btn == 0) { fa_log_file( fa_hist_kind, p ); PathRemoveFileSpecW( p ); ShellExecuteW( wnd, L"open", p, NULL, NULL, SW_SHOWNORMAL ); }
    else if (btn == 1 && fa_ask( L"Clear this history?", L"History" )) { fa_log_file( fa_hist_kind, p ); DeleteFileW( p ); }
}

static void fa_history_window( HWND owner, const WCHAR *kind, const WCHAR *title )
{
    struct fa_lw l;

    lstrcpynW( fa_hist_kind, kind, 16 );
    memset( &l, 0, sizeof(l) );
    l.title = title;
    l.note = L"Everything done from this section is logged here (newest first).";
    l.btn[0] = L"Open logs folder"; l.btn[1] = L"Clear history"; l.nbtn = 2;
    l.fill = fa_hist_fill; l.act = fa_hist_act;
    fa_lw_run( owner, &l );
    free( fa_hist_lines ); fa_hist_lines = NULL; fa_hist_n = 0;
}

/* ------------------------------------------------------------------ */
/* navigation pane: Games / Winlator Backup / File rules open the backups  */
/* folder in the file list (only that type), with "+ New backup" and       */
/* "History" as the first entries                                          */
/* ------------------------------------------------------------------ */
static void fa_nav_open( int cmd )
{
    WCHAR dir[MAX_PATH];

    if (cmd == IDM_NAV_COMPUTER) { navigate( L"", TRUE ); return; }
    if (cmd == IDM_NAV_RECYCLE)
    {
        WCHAR rd[MAX_PATH];

        if (recycle_dir( rd )) { filter_text[0] = 0; SetWindowTextW( search_edit, L"" ); navigate( rd, TRUE ); }
        else MessageBoxW( main_wnd, L"The Recycle Bin folder could not be found or created.", L"Recycle Bin", MB_OK | MB_ICONINFORMATION );
        return;
    }

    fa_gs_folder( dir );
    lstrcpyW( fa_view_dir, dir );
    { int l = lstrlenW( fa_view_dir ); while (l > 3 && fa_view_dir[l - 1] == '\\') fa_view_dir[--l] = 0; }
    lstrcpyW( fa_view_ext, cmd == IDM_GAMES ? L".gs" : cmd == IDM_WLB_WIN ? L".wcb" : L".wr" );
    fa_view_keep = TRUE;
    navigate( fa_view_dir, TRUE );
    fa_view_keep = FALSE;
}

static BOOL fa_view_item_open( const WCHAR *name )
{
    if (!fa_view_ext[0] || lstrcmpiW( cur_path, fa_view_dir )) return FALSE;
    if (!lstrcmpW( name, L"+  New backup" ) || !lstrcmpW( name, L"+  New rule" ))
    {
        if (!lstrcmpW( fa_view_ext, L".gs" )) fa_game_add( main_wnd, NULL );
        else if (!lstrcmpW( fa_view_ext, L".wcb" )) fa_wcb_backup( main_wnd );
        else
        {
            struct fa_rule *r = calloc( 1, sizeof(*r) );

            if (r && fa_rule_edit( main_wnd, r, TRUE )) fa_rule_save( r );
            free( r );
        }
        reload_folder( TRUE );
        return TRUE;
    }
    if (!lstrcmpW( name, L"History" ))
    {
        if (!lstrcmpW( fa_view_ext, L".gs" )) fa_history_window( main_wnd, L"games", L"Games - history" );
        else if (!lstrcmpW( fa_view_ext, L".wcb" )) fa_history_window( main_wnd, L"winlator", L"Winlator Backup - history" );
        else fa_history_window( main_wnd, L"rules", L"File rules - history" );
        return TRUE;
    }
    return FALSE;
}

/* right-click on a navigation section: move it, open it */
static void fa_nav_menu( HTREEITEM h, int x, int y )
{
    struct tnode *n = tree_node( h );
    HMENU m = CreatePopupMenu();
    int cmd;

    if (!n || !m) return;
    AppendMenuW( m, MF_STRING, 1, L"Move up" );
    AppendMenuW( m, MF_STRING, 2, L"Move down" );
    AppendMenuW( m, MF_STRING, 3, L"Reset order" );
    if (n->sect == 7)
    {
        AppendMenuW( m, MF_SEPARATOR, 0, NULL );
        AppendMenuW( m, MF_STRING, 10, L"Add a program folder..." );
        AppendMenuW( m, MF_STRING, 11, L"Use the default program folders" );
        AppendMenuW( m, MF_STRING, 12, L"Refresh the program list" );
    }
    cmd = TrackPopupMenu( m, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, 0, main_wnd, NULL );
    DestroyMenu( m );
    if (cmd == 10)
    {
        WCHAR add[MAX_PATH], cur[600];

        if (fa_browse( main_wnd, L"Folder that holds installed programs", add, FALSE ) && add[0])
        {
            comp_dirs( cur, ARRAY_SIZE(cur) );
            if (lstrlenW( cur ) + lstrlenW( add ) + 2 < 600) { lstrcatW( cur, L";" ); lstrcatW( cur, add ); fa_reg_sets( NULL, L"ComputerDirs", cur ); }
            fill_computer();
        }
    }
    else if (cmd == 11) { fa_reg_sets( NULL, L"ComputerDirs", L"C:\\Program Files;C:\\Program Files (x86)" ); fill_computer(); }
    else if (cmd == 12) fill_computer();
    else if (cmd == 1) nav_move( n->sect, -1 );
    else if (cmd == 2) nav_move( n->sect, 1 );
    else if (cmd == 3) { lstrcpyW( nav_order, NAV_DEFAULT ); fa_reg_sets( NULL, L"NavOrder", nav_order ); nav_sort(); }
}

/* ------------------------------------------------------------------ */
/* Open with: every installed / Wine application with its icon          */
/* ------------------------------------------------------------------ */
struct ow_app { WCHAR name[80], exe[MAX_PATH]; int img; };
struct ow
{
    WCHAR file[MAX_PATH], ext[24];
    struct ow_app *app; int n, cap;
    int *vis, nvis;
    int pick;
    BOOL always, done, ok;
    HWND wnd, lv, filt, chk;
    HIMAGELIST il;
    HBRUSH br;
};

static void ow_add( struct ow *o, const WCHAR *name, const WCHAR *exe )
{
    int i;
    WCHAR clean[MAX_PATH];

    if (!exe || !exe[0]) return;
    lstrcpynW( clean, exe, MAX_PATH );
    PathUnquoteSpacesW( clean );
    if (lstrcmpiW( PathFindExtensionW( clean ), L".exe" ) || GetFileAttributesW( clean ) == INVALID_FILE_ATTRIBUTES) return;
    for (i = 0; i < o->n; i++) if (!lstrcmpiW( o->app[i].exe, clean )) return;
    if (o->n >= o->cap) return;
    lstrcpynW( o->app[o->n].exe, clean, MAX_PATH );
    lstrcpynW( o->app[o->n].name, name && name[0] ? name : PathFindFileNameW( clean ), 80 );
    o->app[o->n].img = -1;
    o->n++;
}

static void ow_scan_lnk( struct ow *o, const WCHAR *dir, int depth )
{
    WCHAR pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (depth > 3) return;
    path_join( pat, dir, L"*" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        WCHAR full[MAX_PATH];

        if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
        path_join( full, dir, fd.cFileName );
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ow_scan_lnk( o, full, depth + 1 );
        else if (!lstrcmpiW( PathFindExtensionW( fd.cFileName ), L".lnk" ))
        {
            WCHAR tg[MAX_PATH], nm[MAX_PATH];

            lnk_target( full, tg, ARRAY_SIZE(tg) );
            lstrcpynW( nm, fd.cFileName, MAX_PATH );
            PathRemoveExtensionW( nm );
            if (StrStrIW( nm, L"uninstall" )) continue;
            ow_add( o, nm, tg );
        }
    } while (FindNextFileW( h, &fd ));
    FindClose( h );
}

static void ow_scan_regs( struct ow *o )
{
    HKEY roots[2] = { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER }, k;
    int r;

    for (r = 0; r < 2; r++)
    {
        DWORD i;
        WCHAR sub[260];

        if (RegOpenKeyExW( roots[r], L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths", 0, KEY_READ, &k )) continue;
        for (i = 0; RegEnumKeyW( k, i, sub, ARRAY_SIZE(sub) ) == ERROR_SUCCESS; i++)
        {
            HKEY sk;
            WCHAR val[MAX_PATH], ex[MAX_PATH], nm[80];
            DWORD type, size = sizeof(val);

            if (lstrcmpiW( PathFindExtensionW( sub ), L".exe" ) || RegOpenKeyExW( k, sub, 0, KEY_READ, &sk )) continue;
            val[0] = 0;
            if (!RegQueryValueExW( sk, NULL, NULL, &type, (BYTE *)val, &size ) && (type == REG_SZ || type == REG_EXPAND_SZ) && val[0])
            {
                val[MAX_PATH - 1] = 0;
                ExpandEnvironmentStringsW( val, ex, ARRAY_SIZE(ex) );
                lstrcpynW( nm, sub, 80 );
                PathRemoveExtensionW( nm );
                ow_add( o, nm, ex );
            }
            RegCloseKey( sk );
        }
        RegCloseKey( k );
    }
}

static void ow_scan_dirs( struct ow *o )
{
    WCHAR dirs[600], *p, *e;
    WCHAR win[MAX_PATH], pth[MAX_PATH];
    int k;
    static const WCHAR *const wine_apps[] = { L"notepad.exe", L"wordpad.exe", L"write.exe", L"regedit.exe", L"explorer.exe", L"winebrowser.exe", L"cmd.exe", L"mspaint.exe" };

    comp_dirs( dirs, ARRAY_SIZE(dirs) );
    for (p = dirs; *p; p = e ? e + 1 : p + lstrlenW( p ))
    {
        WCHAR pat[MAX_PATH];
        WIN32_FIND_DATAW fd;
        HANDLE h;

        e = wcschr( p, ';' );
        if (e) *e = 0;
        if (p[0])
        {
            path_join( pat, p, L"*" );
            h = FindFirstFileW( pat, &fd );
            if (h != INVALID_HANDLE_VALUE)
            {
                do
                {
                    WCHAR sub[MAX_PATH], pat2[MAX_PATH];
                    WIN32_FIND_DATAW f2;
                    HANDLE h2;
                    int cnt = 0;

                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
                    path_join( sub, p, fd.cFileName );
                    path_join( pat2, sub, L"*.exe" );
                    h2 = FindFirstFileW( pat2, &f2 );
                    if (h2 == INVALID_HANDLE_VALUE) continue;
                    do
                    {
                        WCHAR ex[MAX_PATH], nm[80];

                        if (StrCmpNIW( f2.cFileName, L"unins", 5 ) == 0 || StrStrIW( f2.cFileName, L"setup" ) || StrStrIW( f2.cFileName, L"crash" ) || cnt >= 3) continue;
                        path_join( ex, sub, f2.cFileName );
                        lstrcpynW( nm, f2.cFileName, 80 );
                        PathRemoveExtensionW( nm );
                        ow_add( o, nm, ex );
                        cnt++;
                    } while (FindNextFileW( h2, &f2 ));
                    FindClose( h2 );
                } while (FindNextFileW( h, &fd ));
                FindClose( h );
            }
        }
        if (!e) break;
    }
    GetWindowsDirectoryW( win, ARRAY_SIZE(win) );
    for (k = 0; k < (int)ARRAY_SIZE(wine_apps); k++)
    {
        WCHAR nm[80];

        lstrcpynW( nm, wine_apps[k], 80 );
        PathRemoveExtensionW( nm );
        path_join( pth, win, wine_apps[k] ); ow_add( o, nm, pth );
        path_join( pth, win, L"system32" ); path_join( pth, pth, wine_apps[k] ); ow_add( o, nm, pth );
    }
}

static int ow_cmp( const void *a, const void *b ) { return lstrcmpiW( ((const struct ow_app *)a)->name, ((const struct ow_app *)b)->name ); }

static void ow_fill( struct ow *o )
{
    WCHAR f[80];
    int i;
    LVITEMW li;

    GetWindowTextW( o->filt, f, ARRAY_SIZE(f) );
    SendMessageW( o->lv, LVM_DELETEALLITEMS, 0, 0 );
    o->nvis = 0;
    for (i = 0; i < o->n; i++)
    {
        if (f[0] && !StrStrIW( o->app[i].name, f ) && !StrStrIW( o->app[i].exe, f )) continue;
        o->vis[o->nvis] = i;
        memset( &li, 0, sizeof(li) );
        li.mask = LVIF_TEXT | LVIF_IMAGE | LVIF_PARAM; li.iItem = o->nvis; li.pszText = o->app[i].name; li.iImage = I_IMAGECALLBACK; li.lParam = i;
        SendMessageW( o->lv, LVM_INSERTITEMW, 0, (LPARAM)&li );
        li.mask = LVIF_TEXT; li.iSubItem = 1; li.pszText = o->app[i].exe;
        SendMessageW( o->lv, LVM_SETITEMW, 0, (LPARAM)&li );
        o->nvis++;
    }
    if (o->nvis) { LVITEMW _li; memset( &_li, 0, sizeof(_li) ); _li.state = LVIS_SELECTED | LVIS_FOCUSED; _li.stateMask = LVIS_SELECTED | LVIS_FOCUSED; SendMessageW( o->lv, LVM_SETITEMSTATE, (WPARAM)(0), (LPARAM)&_li ); }
}

static void ow_use_selected( struct ow *o )
{
    int sel = (int)SendMessageW( o->lv, LVM_GETNEXTITEM, -1, LVNI_SELECTED );

    if (sel < 0 || sel >= o->nvis) { MessageBoxW( o->wnd, L"Choose an application first.", L"Open with", MB_OK | MB_ICONINFORMATION ); return; }
    o->pick = o->vis[sel];
    o->always = SendMessageW( o->chk, BM_GETCHECK, 0, 0 ) == BST_CHECKED;
    o->ok = TRUE; o->done = TRUE;
    DestroyWindow( o->wnd );
}

static LRESULT CALLBACK ow_proc( HWND h, UINT m, WPARAM wp, LPARAM lp )
{
    struct ow *o = (struct ow *)GetWindowLongPtrW( h, GWLP_USERDATA );

    switch (m)
    {
    case WM_CREATE:
    {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        int mg = S( 16 ), W = S( 540 ), y = mg;
        WCHAR t[MAX_PATH + 60];
        HWND c;
        LVCOLUMNW col;

        o = (struct ow *)cs->lpCreateParams;
        SetWindowLongPtrW( h, GWLP_USERDATA, (LONG_PTR)o );
        o->wnd = h;
        wsprintfW( t, L"How do you want to open \"%s\"?", PathFindFileNameW( o->file ) );
        c = CreateWindowExW( 0, L"STATIC", t, WS_CHILD | WS_VISIBLE | SS_ENDELLIPSIS, mg, y, W - 2 * mg, S( 22 ), h, NULL, fm_inst, NULL );
        SendMessageW( c, WM_SETFONT, (WPARAM)font_bold, TRUE );
        y += S( 28 );
        o->filt = CreateWindowExW( 0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, mg, y, W - 2 * mg, S( 26 ), h, (HMENU)(INT_PTR)300, fm_inst, NULL );
        SendMessageW( o->filt, WM_SETFONT, (WPARAM)font_ui, TRUE );
        SendMessageW( o->filt, 0x1501 /* EM_SETCUEBANNER */, TRUE, (LPARAM)L"Type to filter the applications" );
        y += S( 34 );
        o->lv = CreateWindowExW( WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOCOLUMNHEADER,
                                 mg, y, W - 2 * mg, S( 290 ), h, (HMENU)(INT_PTR)301, fm_inst, NULL );
        SendMessageW( o->lv, WM_SETFONT, (WPARAM)font_ui, TRUE );
        SendMessageW( o->lv, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER );
        SendMessageW( o->lv, LVM_SETBKCOLOR, 0, (LPARAM)thm.bg ); SendMessageW( o->lv, LVM_SETTEXTBKCOLOR, 0, (LPARAM)thm.bg ); SendMessageW( o->lv, LVM_SETTEXTCOLOR, 0, (LPARAM)thm.text );
        o->il = ImageList_Create( S( 24 ), S( 24 ), ILC_COLOR32 | ILC_MASK, 32, 32 );
        SendMessageW( o->lv, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)o->il );
        memset( &col, 0, sizeof(col) );
        col.mask = LVCF_WIDTH; col.cx = S( 200 );
        SendMessageW( o->lv, LVM_INSERTCOLUMNW, 0, (LPARAM)&col );
        col.cx = S( 290 );
        SendMessageW( o->lv, LVM_INSERTCOLUMNW, 1, (LPARAM)&col );
        y += S( 298 );
        wsprintfW( t, L"Always use this app to open %s files", o->ext[0] ? o->ext : L"these" );
        o->chk = CreateWindowExW( 0, L"BUTTON", t, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, mg, y, W - 2 * mg, S( 24 ), h, (HMENU)(INT_PTR)302, fm_inst, NULL );
        make_toggle( o->chk );
        SendMessageW( o->chk, WM_SETFONT, (WPARAM)font_ui, TRUE );
        y += S( 34 );
        c = CreateWindowExW( 0, L"BUTTON", L"Open", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, W - mg - S( 280 ), y, S( 86 ), S( 30 ), h, (HMENU)IDOK, fm_inst, NULL );
        SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        c = CreateWindowExW( 0, L"BUTTON", L"Browse...", WS_CHILD | WS_VISIBLE | WS_TABSTOP, W - mg - S( 188 ), y, S( 92 ), S( 30 ), h, (HMENU)(INT_PTR)303, fm_inst, NULL );
        SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        c = CreateWindowExW( 0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP, W - mg - S( 92 ), y, S( 92 ), S( 30 ), h, (HMENU)IDCANCEL, fm_inst, NULL );
        SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        {
            RECT r;

            SetRect( &r, 0, 0, W, y + S( 30 ) + mg );
            AdjustWindowRectEx( &r, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_TOOLWINDOW );
            SetWindowPos( h, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER );
        }
        ow_fill( o );
        return 0;
    }
    case WM_ERASEBKGND:
    {
        RECT r;
        HBRUSH b = CreateSolidBrush( thm.bg );

        GetClientRect( h, &r );
        FillRect( (HDC)wp, &r, b );
        DeleteObject( b );
        return 1;
    }
    case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN: case WM_CTLCOLOREDIT:
        if (o && o->br)
        {
            SetTextColor( (HDC)wp, thm.text );
            SetBkColor( (HDC)wp, thm.bg );
            return (LRESULT)o->br;
        }
        break;
    case WM_NOTIFY:
    {
        NMHDR *nh = (NMHDR *)lp;

        if (!o || nh->idFrom != 301) break;
        if (nh->code == LVN_GETDISPINFOW)
        {
            NMLVDISPINFOW *di = (NMLVDISPINFOW *)lp;
            int ai = di->item.iItem >= 0 && di->item.iItem < o->nvis ? o->vis[di->item.iItem] : -1;

            if ((di->item.mask & LVIF_IMAGE) && ai >= 0 && ai < o->n)
            {
                if (o->app[ai].img < 0)
                {
                    HICON ic = file_icon_real( o->app[ai].exe, FALSE );

                    o->app[ai].img = ic ? ImageList_AddIcon( o->il, ic ) : 0;
                    if (ic) DestroyIcon( ic );
                }
                di->item.iImage = o->app[ai].img;
            }
            return 0;
        }
        if (nh->code == NM_DBLCLK) { ow_use_selected( o ); return 0; }
        break;
    }
    case WM_COMMAND:
    {
        int id = LOWORD( wp );

        if (!o) break;
        if (id == 300 && HIWORD( wp ) == EN_CHANGE) { ow_fill( o ); return 0; }
        if (id == IDOK) { ow_use_selected( o ); return 0; }
        if (id == 303)
        {
            WCHAR p[MAX_PATH];

            p[0] = 0;
            if (fm_pick( h, 0, L"Choose another application", L"Programs (*.exe)\0*.exe\0Shortcuts (*.lnk)\0*.lnk\0All files\0*.*\0", NULL, p, MAX_PATH ))
            {
                WCHAR tg[MAX_PATH];

                lstrcpyW( tg, p );
                if (!lstrcmpiW( PathFindExtensionW( p ), L".lnk" )) lnk_target( p, tg, ARRAY_SIZE(tg) );
                if (o->n < o->cap && tg[0] && GetFileAttributesW( tg ) != INVALID_FILE_ATTRIBUTES)
                {
                    int k;

                    lstrcpynW( o->app[o->n].exe, tg, MAX_PATH );
                    lstrcpynW( o->app[o->n].name, PathFindFileNameW( tg ), 80 );
                    o->app[o->n].img = -1;
                    for (k = 0; k < o->n; k++) if (!lstrcmpiW( o->app[k].exe, tg )) break;
                    if (k == o->n) o->n++;
                    SetWindowTextW( o->filt, L"" );
                    ow_fill( o );
                    for (k = 0; k < o->nvis; k++) if (!lstrcmpiW( o->app[o->vis[k]].exe, tg )) { { LVITEMW _li; memset( &_li, 0, sizeof(_li) ); _li.state = LVIS_SELECTED | LVIS_FOCUSED; _li.stateMask = LVIS_SELECTED | LVIS_FOCUSED; SendMessageW( o->lv, LVM_SETITEMSTATE, (WPARAM)(k), (LPARAM)&_li ); } SendMessageW( o->lv, LVM_ENSUREVISIBLE, k, FALSE ); break; }
                    ow_use_selected( o );
                }
            }
            return 0;
        }
        if (id == IDCANCEL) { o->done = TRUE; DestroyWindow( h ); return 0; }
        break;
    }
    case WM_CLOSE:
        if (o) o->done = TRUE;
        DestroyWindow( h );
        return 0;
    case WM_DESTROY:
        PostThreadMessageW( GetCurrentThreadId(), WM_NULL, 0, 0 );
        break;
    }
    return DefWindowProcW( h, m, wp, lp );
}

/* runs the program with the file; "always" also makes it the default for that file type */
static void ow_launch( const WCHAR *exe, const WCHAR *file, BOOL always )
{
    WCHAR args[MAX_PATH + 4], ext[24], dir[MAX_PATH];

    wsprintfW( args, L"\"%s\"", file );
    lstrcpynW( dir, file, MAX_PATH );
    PathRemoveFileSpecW( dir );
    ShellExecuteW( main_wnd, L"open", exe, args, dir, SW_SHOWNORMAL );
    lstrcpynW( ext, PathFindExtensionW( file ), ARRAY_SIZE(ext) );
    if (ext[0] && lstrlenW( ext ) <= 9)
    {
        WCHAR pf[16];

        wsprintfW( pf, L"OW%s", ext + 1 );
        fm_mru_add( pf, exe, 5 );
        if (always)
        {
            HKEY k;
            WCHAR progid[40], key[120], cmd[2 * MAX_PATH];

            wsprintfW( progid, L"FMOpen%s", ext + 1 );
            wsprintfW( key, L"Software\\Classes\\%s", ext );
            if (!RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL ))
            {
                RegSetValueExW( k, NULL, 0, REG_SZ, (const BYTE *)progid, (lstrlenW( progid ) + 1) * sizeof(WCHAR) );
                RegCloseKey( k );
            }
            wsprintfW( key, L"Software\\Classes\\%s\\shell\\open\\command", progid );
            wsprintfW( cmd, L"\"%s\" \"%%1\"", exe );
            if (!RegCreateKeyExW( HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL ))
            {
                RegSetValueExW( k, NULL, 0, REG_SZ, (const BYTE *)cmd, (lstrlenW( cmd ) + 1) * sizeof(WCHAR) );
                RegCloseKey( k );
            }
            SHChangeNotify( SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL );
        }
    }
}

/* Open with > Choose another application */
static void open_with( void )
{
    static BOOL reg;
    struct ow *o;
    WCHAR path[MAX_PATH];
    int i = next_selected( -1 ), k;
    HWND w;

    if (i < 0 || !selected_path( i, path )) return;
    if (GetFileAttributesW( path ) & FILE_ATTRIBUTE_DIRECTORY) return;
    o = calloc( 1, sizeof(*o) );
    if (!o) return;
    o->cap = 700;
    o->app = calloc( o->cap, sizeof(*o->app) );
    o->vis = calloc( o->cap, sizeof(int) );
    if (!o->app || !o->vis) { free( o->app ); free( o->vis ); free( o ); return; }
    fa_ui_init();
    lstrcpyW( o->file, path );
    lstrcpynW( o->ext, PathFindExtensionW( path ), ARRAY_SIZE(o->ext) );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    ow_scan_regs( o );
    {
        WCHAR d[MAX_PATH];

        special_folder( CSIDL_COMMON_PROGRAMS, d ); if (d[0]) ow_scan_lnk( o, d, 0 );
        special_folder( CSIDL_PROGRAMS, d ); if (d[0]) ow_scan_lnk( o, d, 0 );
    }
    ow_scan_dirs( o );
    qsort( o->app, o->n, sizeof(*o->app), ow_cmp );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
    if (!reg)
    {
        WNDCLASSEXW wc;

        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc); wc.lpfnWndProc = ow_proc; wc.hInstance = fm_inst;
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ); wc.lpszClassName = L"WineOpenWith";
        RegisterClassExW( &wc );
        reg = TRUE;
    }
    o->br = CreateSolidBrush( thm.bg );
    w = CreateWindowExW( WS_EX_TOOLWINDOW, L"WineOpenWith", L"Open with", WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, S( 560 ), S( 480 ), main_wnd, NULL, fm_inst, o );
    if (w)
    {
        fa_center( w, main_wnd );
        run_modal( w, main_wnd, &o->done );
        if (o->ok && o->pick >= 0 && o->pick < o->n) ow_launch( o->app[o->pick].exe, path, o->always );
    }
    DeleteObject( o->br );
    if (o->il) ImageList_Destroy( o->il );
    (void)k;
    free( o->app ); free( o->vis ); free( o );
}

/* ------------------------------------------------------------------ */
/* own open / save / browse-folder dialog (replaces the system common dialogs) */
/* ------------------------------------------------------------------ */
#define PK_OPEN   0
#define PK_SAVE   1
#define PK_FOLDER 2
#define PK_ANY    3
#define PK_MULTI  0x100

static BOOL pk_isdir( const WCHAR *p ) { DWORD a = GetFileAttributesW( p ); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }

struct pk_item { WCHAR *name; DWORD attr; ULONGLONG size; FILETIME ft; int img; };

struct pk
{
    HWND wnd, lv, addr, name, cmb;
    HIMAGELIST il;
    HBRUSH br;
    WCHAR cur[MAX_PATH];
    int mode, multi;
    const WCHAR *filter;           /* OPENFILENAME style: desc\0pattern\0...\0\0 */
    WCHAR pat[260];
    struct pk_item *it;
    int n, cap_n;
    WCHAR *out;
    int cap;
    BOOL ok, done;
};

static void pk_free_items( struct pk *p )
{
    int i;

    for (i = 0; i < p->n; i++) free( p->it[i].name );
    p->n = 0;
}

static int pk_cmp( const void *a, const void *b )
{
    const struct pk_item *x = a, *y = b;
    int dx = (x->attr & FILE_ATTRIBUTE_DIRECTORY) != 0, dy = (y->attr & FILE_ATTRIBUTE_DIRECTORY) != 0;

    if (dx != dy) return dy - dx;
    return lstrcmpiW( x->name, y->name );
}

static void pk_add( struct pk *p, const WCHAR *name, DWORD attr, ULONGLONG size, FILETIME ft )
{
    if (p->n >= p->cap_n)
    {
        struct pk_item *t = realloc( p->it, (p->cap_n ? p->cap_n * 2 : 256) * sizeof(*t) );

        if (!t) return;
        p->it = t; p->cap_n = p->cap_n ? p->cap_n * 2 : 256;
    }
    p->it[p->n].name = malloc( (lstrlenW( name ) + 1) * sizeof(WCHAR) );
    if (!p->it[p->n].name) return;
    lstrcpyW( p->it[p->n].name, name );
    p->it[p->n].attr = attr; p->it[p->n].size = size; p->it[p->n].ft = ft; p->it[p->n].img = -1;
    p->n++;
}

static void pk_fill( struct pk *p )
{
    WCHAR q[MAX_PATH + 4];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    FILETIME z = {0, 0};

    pk_free_items( p );
    if (!p->cur[0])
    {
        WCHAR dr[260], *d;

        if (GetLogicalDriveStringsW( ARRAY_SIZE(dr), dr ))
            for (d = dr; *d; d += lstrlenW( d ) + 1) pk_add( p, d, FILE_ATTRIBUTE_DIRECTORY, 0, z );
    }
    else
    {
        lstrcpyW( q, p->cur );
        PathAddBackslashW( q );
        lstrcatW( q, L"*" );
        if ((h = FindFirstFileW( q, &fd )) != INVALID_HANDLE_VALUE)
        {
            do
            {
                BOOL dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

                if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
                if (!dir && p->pat[0] && !PathMatchSpecW( fd.cFileName, p->pat )) continue;
                pk_add( p, fd.cFileName, fd.dwFileAttributes, ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, fd.ftLastWriteTime );
            } while (FindNextFileW( h, &fd ));
            FindClose( h );
        }
        qsort( p->it, p->n, sizeof(*p->it), pk_cmp );
    }
    SendMessageW( p->lv, LVM_SETITEMCOUNT, p->n, LVSICF_NOINVALIDATEALL );
    InvalidateRect( p->lv, NULL, TRUE );
    SetWindowTextW( p->addr, p->cur[0] ? p->cur : L"This PC" );
}

static void pk_set_pattern( struct pk *p )
{
    int i = p->cmb ? (int)SendMessageW( p->cmb, CB_GETCURSEL, 0, 0 ) : 0, k;
    const WCHAR *s = p->filter;

    p->pat[0] = 0;
    if (!s || p->mode == PK_FOLDER) return;
    for (k = 0; *s; k++)
    {
        const WCHAR *pt = s + lstrlenW( s ) + 1;

        if (k == i) { lstrcpynW( p->pat, pt, ARRAY_SIZE(p->pat) ); if (!lstrcmpW( p->pat, L"*.*" )) p->pat[0] = 0; return; }
        s = pt + lstrlenW( pt ) + 1;
    }
}

static void pk_go( struct pk *p, const WCHAR *path )
{
    WCHAR t[MAX_PATH];

    if (path[0] && !pk_isdir( path )) return;
    lstrcpynW( t, path, MAX_PATH );
    if (lstrlenW( t ) == 2 && t[1] == ':') PathAddBackslashW( t );
    if (lstrlenW( t ) > 3) PathRemoveBackslashW( t );
    lstrcpyW( p->cur, t );
    SetWindowTextW( p->name, L"" );
    pk_fill( p );
}

static void pk_up( struct pk *p )
{
    WCHAR t[MAX_PATH];

    if (!p->cur[0]) return;
    if (lstrlenW( p->cur ) <= 3) { p->cur[0] = 0; pk_fill( p ); return; }
    lstrcpyW( t, p->cur );
    PathRemoveFileSpecW( t );
    pk_go( p, t );
}

static void pk_full( struct pk *p, const WCHAR *name, WCHAR *out )
{
    if (name[1] == ':' || name[0] == '\\') lstrcpynW( out, name, MAX_PATH );
    else { lstrcpynW( out, p->cur, MAX_PATH ); PathAddBackslashW( out ); lstrcatW( out, name ); }
}

/* appends one result; returns FALSE when the output is full */
static void pk_emit( struct pk *p, const WCHAR *path )
{
    int l = lstrlenW( p->out );

    if (l && l + 1 < p->cap) { p->out[l++] = '|'; p->out[l] = 0; }
    if (l + lstrlenW( path ) + 1 < p->cap) lstrcatW( p->out, path );
}

static void pk_accept( struct pk *p )
{
    WCHAR nm[MAX_PATH], full[MAX_PATH];
    int i = -1;
    BOOL any = FALSE;

    p->out[0] = 0;
    GetWindowTextW( p->name, nm, ARRAY_SIZE(nm) );
    if (GetFocus() == p->addr)
    {
        GetWindowTextW( p->addr, full, ARRAY_SIZE(full) );
        if (!lstrcmpiW( full, L"This PC" )) { p->cur[0] = 0; pk_fill( p ); return; }
        if (pk_isdir( full )) { pk_go( p, full ); return; }
        if (p->mode == PK_OPEN && GetFileAttributesW( full ) != INVALID_FILE_ATTRIBUTES) { pk_emit( p, full ); p->ok = p->done = TRUE; return; }
        MessageBoxW( p->wnd, L"That location was not found.", L"Open", MB_OK | MB_ICONINFORMATION );
        return;
    }
    if (p->mode == PK_SAVE)
    {
        if (!nm[0] || !p->cur[0]) return;
        pk_full( p, nm, full );
        if (pk_isdir( full )) { pk_go( p, full ); return; }
        if (GetFileAttributesW( full ) != INVALID_FILE_ATTRIBUTES &&
            MessageBoxW( p->wnd, L"This file already exists. Do you want to replace it?", L"Save", MB_YESNO | MB_ICONQUESTION ) != IDYES) return;
        pk_emit( p, full ); p->ok = p->done = TRUE;
        return;
    }
    /* open file / folder: the selected rows first */
    while ((i = (int)SendMessageW( p->lv, LVM_GETNEXTITEM, i, LVNI_SELECTED )) >= 0 && i < p->n)
    {
        BOOL dir = (p->it[i].attr & FILE_ATTRIBUTE_DIRECTORY) != 0;

        if (!p->cur[0]) lstrcpynW( full, p->it[i].name, MAX_PATH ); else pk_full( p, p->it[i].name, full );
        if (p->mode == PK_FOLDER ? dir : (p->mode == PK_ANY ? TRUE : !dir)) { pk_emit( p, full ); any = TRUE; if (!p->multi) break; }
        else if (dir && !any && SendMessageW( p->lv, LVM_GETSELECTEDCOUNT, 0, 0 ) == 1) { pk_go( p, full ); return; }
    }
    if (!any && nm[0])
    {
        pk_full( p, nm, full );
        if (GetFileAttributesW( full ) == INVALID_FILE_ATTRIBUTES) { MessageBoxW( p->wnd, L"That file or folder was not found.", L"Open", MB_OK | MB_ICONINFORMATION ); return; }
        if (pk_isdir( full ) && p->mode == PK_OPEN) { pk_go( p, full ); return; }
        pk_emit( p, full ); any = TRUE;
    }
    if (!any && p->mode == PK_FOLDER && p->cur[0]) { pk_emit( p, p->cur ); any = TRUE; }
    if (any) p->ok = p->done = TRUE;
}

static LRESULT CALLBACK pk_proc( HWND h, UINT m, WPARAM wp, LPARAM lp )
{
    struct pk *p = (struct pk *)GetWindowLongPtrW( h, GWLP_USERDATA );

    switch (m)
    {
    case WM_CREATE:
    {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        int mg = S( 14 ), W = S( 660 ), y = mg, i;
        HWND c;
        LVCOLUMNW col;
        SHFILEINFOW sfi;
        const WCHAR *okt;

        p = (struct pk *)cs->lpCreateParams;
        SetWindowLongPtrW( h, GWLP_USERDATA, (LONG_PTR)p );
        p->wnd = h;
        c = CreateWindowExW( 0, L"BUTTON", L"\x2191", WS_CHILD | WS_VISIBLE | WS_TABSTOP, mg, y, S( 36 ), S( 28 ), h, (HMENU)(INT_PTR)310, fm_inst, NULL );
        SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        c = CreateWindowExW( 0, L"BUTTON", L"This PC", WS_CHILD | WS_VISIBLE | WS_TABSTOP, mg + S( 42 ), y, S( 80 ), S( 28 ), h, (HMENU)(INT_PTR)314, fm_inst, NULL );
        SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        p->addr = CreateWindowExW( 0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, mg + S( 130 ), y, W - 2 * mg - S( 130 ), S( 28 ), h, (HMENU)(INT_PTR)311, fm_inst, NULL );
        SendMessageW( p->addr, WM_SETFONT, (WPARAM)font_ui, TRUE );
        SendMessageW( p->addr, EM_SETLIMITTEXT, MAX_PATH - 1, 0 );
        y += S( 36 );
        p->lv = CreateWindowExW( WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS | (p->multi ? 0 : LVS_SINGLESEL),
                                 mg, y, W - 2 * mg, S( 330 ), h, (HMENU)(INT_PTR)301, fm_inst, NULL );
        SendMessageW( p->lv, WM_SETFONT, (WPARAM)font_ui, TRUE );
        SendMessageW( p->lv, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER );
        SendMessageW( p->lv, LVM_SETBKCOLOR, 0, (LPARAM)thm.bg ); SendMessageW( p->lv, LVM_SETTEXTBKCOLOR, 0, (LPARAM)thm.bg ); SendMessageW( p->lv, LVM_SETTEXTCOLOR, 0, (LPARAM)thm.text );
        memset( &sfi, 0, sizeof(sfi) );
        p->il = (HIMAGELIST)SHGetFileInfoW( L"C:\\", 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_SMALLICON );
        if (p->il) SendMessageW( p->lv, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)p->il );
        memset( &col, 0, sizeof(col) );
        col.mask = LVCF_WIDTH | LVCF_TEXT; col.cx = S( 330 ); col.pszText = (WCHAR *)L"Name";
        SendMessageW( p->lv, LVM_INSERTCOLUMNW, 0, (LPARAM)&col );
        col.cx = S( 170 ); col.pszText = (WCHAR *)L"Date modified";
        SendMessageW( p->lv, LVM_INSERTCOLUMNW, 1, (LPARAM)&col );
        col.cx = S( 100 ); col.pszText = (WCHAR *)L"Size";
        SendMessageW( p->lv, LVM_INSERTCOLUMNW, 2, (LPARAM)&col );
        y += S( 338 );
        c = CreateWindowExW( 0, L"STATIC", p->mode == PK_FOLDER ? L"Folder:" : L"Name:", WS_CHILD | WS_VISIBLE, mg, y + S( 4 ), S( 84 ), S( 22 ), h, NULL, fm_inst, NULL );
        SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        p->name = CreateWindowExW( 0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, mg + S( 90 ), y, W - 2 * mg - S( 90 ), S( 28 ), h, (HMENU)(INT_PTR)312, fm_inst, NULL );
        SendMessageW( p->name, WM_SETFONT, (WPARAM)font_ui, TRUE );
        SendMessageW( p->name, EM_SETLIMITTEXT, MAX_PATH - 1, 0 );
        y += S( 36 );
        p->cmb = NULL;
        if (p->filter && p->mode != PK_FOLDER)
        {
            const WCHAR *s = p->filter;

            c = CreateWindowExW( 0, L"STATIC", L"File type:", WS_CHILD | WS_VISIBLE, mg, y + S( 4 ), S( 84 ), S( 22 ), h, NULL, fm_inst, NULL );
            SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
            p->cmb = CreateWindowExW( 0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, mg + S( 90 ), y, S( 300 ), S( 200 ), h, (HMENU)(INT_PTR)313, fm_inst, NULL );
            SendMessageW( p->cmb, WM_SETFONT, (WPARAM)font_ui, TRUE );
            while (*s) { SendMessageW( p->cmb, CB_ADDSTRING, 0, (LPARAM)s ); s += lstrlenW( s ) + 1; s += lstrlenW( s ) + 1; }
            SendMessageW( p->cmb, CB_SETCURSEL, 0, 0 );
        }
        {
            BOOL two = (p->mode == PK_OPEN);
            int bx = W - mg - S( 96 );

            c = CreateWindowExW( 0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP, bx, y, S( 96 ), S( 30 ), h, (HMENU)IDCANCEL, fm_inst, NULL );
            SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
            if (two)
            {
                bx -= S( 128 );
                c = CreateWindowExW( 0, L"BUTTON", L"Open folder", WS_CHILD | WS_VISIBLE | WS_TABSTOP, bx, y, S( 120 ), S( 30 ), h, (HMENU)(INT_PTR)315, fm_inst, NULL );
                SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
            }
            okt = p->mode == PK_SAVE ? L"Save" : p->mode == PK_FOLDER ? L"Open folder" : L"Open file";
            bx -= two ? S( 128 ) : S( 118 );
            c = CreateWindowExW( 0, L"BUTTON", okt, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, bx, y, two ? S( 120 ) : S( 110 ), S( 30 ), h, (HMENU)IDOK, fm_inst, NULL );
            SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE );
        }
        {
            RECT r;

            SetRect( &r, 0, 0, W, y + S( 30 ) + mg );
            AdjustWindowRectEx( &r, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_TOOLWINDOW );
            SetWindowPos( h, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER );
        }
        (void)i;
        pk_set_pattern( p );
        pk_fill( p );
        return 0;
    }
    case WM_ERASEBKGND:
    {
        RECT r;
        HBRUSH b = CreateSolidBrush( thm.bg );

        GetClientRect( h, &r );
        FillRect( (HDC)wp, &r, b );
        DeleteObject( b );
        return 1;
    }
    case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN: case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX:
        if (p && p->br)
        {
            SetTextColor( (HDC)wp, thm.text );
            SetBkColor( (HDC)wp, thm.bg );
            return (LRESULT)p->br;
        }
        break;
    case WM_NOTIFY:
    {
        NMHDR *nh = (NMHDR *)lp;

        if (!p || nh->idFrom != 301) break;
        if (nh->code == LVN_GETDISPINFOW)
        {
            NMLVDISPINFOW *di = (NMLVDISPINFOW *)lp;
            int i = di->item.iItem;

            if (i < 0 || i >= p->n) return 0;
            if (di->item.mask & LVIF_IMAGE)
            {
                if (p->it[i].img < 0)
                {
                    SHFILEINFOW sfi;
                    WCHAR full[MAX_PATH];

                    if (!p->cur[0]) lstrcpyW( full, p->it[i].name ); else pk_full( p, p->it[i].name, full );
                    memset( &sfi, 0, sizeof(sfi) );
                    if (p->it[i].attr & FILE_ATTRIBUTE_DIRECTORY)
                        SHGetFileInfoW( full, FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_SMALLICON | (p->cur[0] ? SHGFI_USEFILEATTRIBUTES : 0) );
                    else
                        SHGetFileInfoW( full, FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_SMALLICON | ((lstrcmpiW( PathFindExtensionW( full ), L".exe" ) && lstrcmpiW( PathFindExtensionW( full ), L".lnk" )) ? SHGFI_USEFILEATTRIBUTES : 0) );
                    p->it[i].img = sfi.iIcon;
                }
                di->item.iImage = p->it[i].img;
            }
            if (di->item.mask & LVIF_TEXT)
            {
                if (di->item.iSubItem == 0) lstrcpynW( di->item.pszText, p->it[i].name, di->item.cchTextMax );
                else if (di->item.iSubItem == 1 && p->cur[0] && (p->it[i].ft.dwLowDateTime || p->it[i].ft.dwHighDateTime))
                {
                    FILETIME lf;
                    SYSTEMTIME st;

                    FileTimeToLocalFileTime( &p->it[i].ft, &lf );
                    FileTimeToSystemTime( &lf, &st );
                    wsprintfW( di->item.pszText, L"%02d/%02d/%04d %02d:%02d", st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute );
                }
                else if (di->item.iSubItem == 2 && !(p->it[i].attr & FILE_ATTRIBUTE_DIRECTORY))
                    wsprintfW( di->item.pszText, L"%u KB", (unsigned)((p->it[i].size + 1023) >> 10) );
                else di->item.pszText[0] = 0;
            }
            return 0;
        }
        if (nh->code == LVN_ITEMCHANGED)
        {
            NMLISTVIEW *nl = (NMLISTVIEW *)lp;

            if ((nl->uNewState & LVIS_SELECTED) && !p->multi && nl->iItem >= 0 && nl->iItem < p->n && p->mode != PK_FOLDER &&
                !(p->it[nl->iItem].attr & FILE_ATTRIBUTE_DIRECTORY))
                SetWindowTextW( p->name, p->it[nl->iItem].name );
            else if ((nl->uNewState & LVIS_SELECTED) && !p->multi && nl->iItem >= 0 && nl->iItem < p->n && p->mode == PK_FOLDER)
                SetWindowTextW( p->name, p->it[nl->iItem].name );
            return 0;
        }
        if (nh->code == NM_DBLCLK)
        {
            int i = ((NMITEMACTIVATE *)lp)->iItem;
            WCHAR full[MAX_PATH];

            if (i < 0 || i >= p->n) return 0;
            if (!p->cur[0]) lstrcpyW( full, p->it[i].name ); else pk_full( p, p->it[i].name, full );
            if (p->it[i].attr & FILE_ATTRIBUTE_DIRECTORY) pk_go( p, full );
            else if (p->mode == PK_OPEN) { pk_emit( p, full ); p->ok = p->done = TRUE; }
            else if (p->mode == PK_SAVE) { SetWindowTextW( p->name, p->it[i].name ); pk_accept( p ); }
            return 0;
        }
        break;
    }
    case WM_COMMAND:
    {
        int id = LOWORD( wp );

        if (!p) break;
        if (id == IDOK) { pk_accept( p ); return 0; }
        if (id == IDCANCEL) { p->done = TRUE; return 0; }
        if (id == 310) { pk_up( p ); return 0; }
        if (id == 315)       /* Open folder: the selected folder(s), or the folder that is open */
        {
            int sv = p->mode;

            p->mode = PK_FOLDER;
            pk_accept( p );
            if (!p->ok) p->mode = sv;
            return 0;
        }
        if (id == 314) { p->cur[0] = 0; pk_fill( p ); return 0; }
        if (id == 313 && HIWORD( wp ) == CBN_SELCHANGE) { pk_set_pattern( p ); pk_fill( p ); return 0; }
        break;
    }
    case WM_CLOSE:
        if (p) p->done = TRUE;
        return 0;
    }
    return DefWindowProcW( h, m, wp, lp );
}

/* mode: PK_OPEN / PK_SAVE / PK_FOLDER (| PK_MULTI); filter: OPENFILENAME style or NULL;
 * the result goes into out (several results are joined with '|') */
static BOOL fm_pick( HWND owner, int mode, const WCHAR *title, const WCHAR *filter, const WCHAR *start, WCHAR *out, int cap )
{
    static BOOL reg;
    struct pk *p = calloc( 1, sizeof(*p) );
    HWND w;
    BOOL ok = FALSE;

    if (!p) return FALSE;
    fa_ui_init();
    if (!reg)
    {
        WNDCLASSEXW wc;

        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc); wc.lpfnWndProc = pk_proc; wc.hInstance = fm_inst;
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ); wc.lpszClassName = L"WineFmPicker";
        RegisterClassExW( &wc );
        reg = TRUE;
    }
    p->mode = (mode & 0xff) == PK_ANY ? PK_OPEN : (mode & 0xff); p->multi = (mode & PK_MULTI) != 0;
    p->filter = filter; p->out = out; p->cap = cap;
    if (start && start[0]) lstrcpynW( p->cur, start, MAX_PATH );
    out[0] = 0;
    if (p->cur[0] && !pk_isdir( p->cur ))
    {
        PathRemoveFileSpecW( p->cur );
        if (!pk_isdir( p->cur )) p->cur[0] = 0;
    }
    if (!p->cur[0]) lstrcpynW( p->cur, cur_path[0] && pk_isdir( cur_path ) ? cur_path : L"", MAX_PATH );
    p->br = CreateSolidBrush( thm.bg );
    w = CreateWindowExW( WS_EX_TOOLWINDOW, L"WineFmPicker", title ? title : L"Open", WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, S( 680 ), S( 520 ), owner ? owner : main_wnd, NULL, fm_inst, p );
    if (w)
    {
        fa_center( w, owner ? owner : main_wnd );
        run_modal( w, owner ? owner : main_wnd, &p->done );
        ok = p->ok;
        DestroyWindow( w );
    }
    DeleteObject( p->br );
    pk_free_items( p );
    free( p->it );
    free( p );
    return ok;
}

/* the cascade of the context menu: the applications used before for this file type */
static WCHAR ow_recent[5][MAX_PATH];
static int ow_recent_n;

static HMENU open_with_menu( const WCHAR *path )
{
    HMENU m = CreatePopupMenu();
    WCHAR pf[16];
    int i;

    ow_recent_n = 0;
    if (PathFindExtensionW( path )[0] && lstrlenW( PathFindExtensionW( path ) ) <= 9)
    {
        wsprintfW( pf, L"OW%s", PathFindExtensionW( path ) + 1 );
        ow_recent_n = (int)fm_mru_load( pf, ow_recent, 5 );
    }
    for (i = 0; i < ow_recent_n; i++)
    {
        WCHAR nm[MAX_PATH];

        lstrcpyW( nm, PathFindFileNameW( ow_recent[i] ) );
        PathRemoveExtensionW( nm );
        AppendMenuW( m, MF_STRING, IDM_OW_RECENT0 + i, nm );
    }
    if (i) AppendMenuW( m, MF_SEPARATOR, 0, NULL );
    AppendMenuW( m, MF_STRING, IDM_OPENWITH, L"Choose another application..." );
    return m;
}

static void open_with_recent( int i )
{
    WCHAR path[MAX_PATH];
    int sel = next_selected( -1 );

    if (i >= 0 && i < ow_recent_n && sel >= 0 && selected_path( sel, path )) ow_launch( ow_recent[i], path, FALSE );
}

/* returns TRUE when the file was handled here */
static BOOL fa_open_file( HWND owner, const WCHAR *path )
{
    const WCHAR *e = PathFindExtensionW( path );
    HWND old = fa_top;
    BOOL r = TRUE;

    fa_ui_init();
    if (owner) fa_top = owner;
    if (!lstrcmpiW( e, L".gs" )) fa_gs_open( owner, path );
    else if (!lstrcmpiW( e, L".wcb" )) fa_wcb_open( owner, path );
    else if (!lstrcmpiW( e, L".wr" )) fa_rule_open( owner, path );
    else if (!lstrcmpiW( e, L".wel" )) wel_unlock_file( path, TRUE );
    else if (!lstrcmpiW( e, L".fmb" )) fa_fmb_open( owner, path );
    else r = FALSE;
    fa_top = old;
    return r;
}

/* explorer.exe /fa "file": a window of its own (no file manager window) */
static BOOL fa_standalone( HINSTANCE inst, const WCHAR *path )
{
    fm_inst = inst;
    if (!path[0] || !fa_is_type( path ) || !fa_exists( path )) return FALSE;
    fa_open_file( NULL, path );
    return TRUE;
}

/* the toolbar commands that use the selected item */
static BOOL fa_selected( WCHAR *out )
{
    int i = next_selected( -1 );

    return i >= 0 && selected_path( i, out );
}

/* "Back up (.gs)": the selected item, or this folder, becomes a game entry and is backed up */
static void fa_backup_selected_gs( void )
{
    WCHAR src[MAX_PATH];

    if (!fa_selected( src ) || is_root_path( src )) lstrcpyW( src, cur_path );
    if (src[0] && (is_root_path( src ) || !fa_exists( src ))) src[0] = 0;
    fa_game_add( main_wnd, src );
}

/* the lists, the tree and the edit boxes follow the theme as well */
static HBRUSH edit_brush;

static void apply_theme_controls( void )
{
    if (edit_brush) DeleteObject( edit_brush );
    edit_brush = CreateSolidBrush( thm.bg );
    if (tree_wnd)
    {
        SendMessageW( tree_wnd, TVM_SETBKCOLOR, 0, thm.bg );
        SendMessageW( tree_wnd, TVM_SETTEXTCOLOR, 0, thm.text );
    }
    if (list_wnd)
    {
        SendMessageW( list_wnd, LVM_SETBKCOLOR, 0, thm.bg );
        SendMessageW( list_wnd, LVM_SETTEXTBKCOLOR, 0, thm.bg );
        SendMessageW( list_wnd, LVM_SETTEXTCOLOR, 0, thm.text );
    }
    if (main_wnd) InvalidateRect( main_wnd, NULL, TRUE );
    if (details_wnd) InvalidateRect( details_wnd, NULL, TRUE );
    if (tree_wnd) InvalidateRect( tree_wnd, NULL, TRUE );
    if (list_wnd) InvalidateRect( list_wnd, NULL, TRUE );
}

static void apply_sort( int col, int desc )
{
    if (col >= 0) sort_col = col;
    if (desc >= 0) sort_desc = desc;
    save_prefs();
    rebuild_order();
}

static void set_view( int mode )
{
    view_mode = mode;
    save_prefs();
    apply_view();
    InvalidateRect( main_wnd, NULL, FALSE );
}

static int popup_at( HMENU menu, int x, int y )
{
    int cmd = ui_track_menu( menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, x, y, main_wnd );

    DestroyMenu( menu );
    return cmd;
}

/* Ctrl + mouse wheel: bigger / smaller icons */
static void zoom_step( int dir )
{
    static const int order_v[] = { FMV_LIST, FMV_DETAILS, FMV_SMALL, FMV_TILES, FMV_LARGE, FMV_XLARGE };
    int i, n = (int)ARRAY_SIZE(order_v);

    for (i = 0; i < n; i++) if (order_v[i] == view_mode) break;
    if (i == n) i = 1;
    i = max( 0, min( n - 1, i + dir ) );
    if (order_v[i] != view_mode) set_view( order_v[i] );
}

/* right-click on Back / Forward: the list of places to jump to */
static void history_menu( BOOL back, int sx, int sy )
{
    HMENU m = CreatePopupMenu();
    int i, count = 0, ids[12], cmd;

    if (back) for (i = hist_pos - 1; i >= 0 && count < 12; i--) ids[count++] = i;
    else for (i = hist_pos + 1; i < hist_count && count < 12; i++) ids[count++] = i;
    if (!count) { DestroyMenu( m ); return; }
    for (i = 0; i < count; i++)
    {
        const WCHAR *p = history[ids[i]];
        const WCHAR *nm = !p[0] ? L"This PC" : (is_root_path( p ) ? p : PathFindFileNameW( p ));

        AppendMenuW( m, MF_STRING, 1 + i, nm );
    }
    cmd = popup_at( m, sx, sy );
    if (cmd >= 1 && cmd <= count)
    {
        hist_pos = ids[cmd - 1];
        navigate( history[hist_pos], FALSE );
    }
}

static void show_sort_menu( int x, int y )
{
    HMENU m = CreatePopupMenu();

    AppendMenuW( m, MF_STRING | (sort_col == SORT_NAME ? MF_CHECKED : 0), IDM_SORT_NAME, L"Name" );
    AppendMenuW( m, MF_STRING | (sort_col == SORT_DATE ? MF_CHECKED : 0), IDM_SORT_DATE, L"Date modified" );
    AppendMenuW( m, MF_STRING | (sort_col == SORT_TYPE ? MF_CHECKED : 0), IDM_SORT_TYPE, L"Type" );
    AppendMenuW( m, MF_STRING | (sort_col == SORT_SIZE ? MF_CHECKED : 0), IDM_SORT_SIZE, L"Size" );
    AppendMenuW( m, MF_SEPARATOR, 0, NULL );
    AppendMenuW( m, MF_STRING | (!sort_desc ? MF_CHECKED : 0), IDM_SORT_ASC, L"Ascending" );
    AppendMenuW( m, MF_STRING | (sort_desc ? MF_CHECKED : 0), IDM_SORT_DESC, L"Descending" );
    do_command( popup_at( m, x, y ) );
}

static void show_new_menu( int x, int y )
{
    HMENU m = CreatePopupMenu();

    AppendMenuW( m, MF_STRING, IDM_NEWFOLDER, L"Folder" );
    AppendMenuW( m, MF_STRING, IDM_NEW_SHORTCUT + 1000, L"Shortcut..." );
    AppendMenuW( m, MF_STRING, IDM_NEW_TEXT, L"Text document" );
    do_command( popup_at( m, x, y ) );
}

static void show_delete_menu( int x, int y )
{
    HMENU m = CreatePopupMenu();

    AppendMenuW( m, MF_STRING, IDM_DELETE, L"Recycle" );
    AppendMenuW( m, MF_STRING, IDM_DELETE_PERM, L"Permanently delete" );
    do_command( popup_at( m, x, y ) );
}

static void show_file_menu( int x, int y )
{
    HMENU m = CreatePopupMenu();

    AppendMenuW( m, MF_STRING, IDM_NEWWINDOW, L"Open new window" );
    AppendMenuW( m, MF_STRING, IDM_CMD, L"Open command prompt" );
    AppendMenuW( m, MF_SEPARATOR, 0, NULL );
    AppendMenuW( m, MF_STRING, IDM_PIN, L"Pin this folder to Quick access" );
    AppendMenuW( m, MF_STRING, IDM_CLEAR_HISTORY, L"Clear Open / Save dialog history" );
    AppendMenuW( m, MF_STRING, IDM_OPTIONS, L"Options..." );
    AppendMenuW( m, MF_SEPARATOR, 0, NULL );
    AppendMenuW( m, MF_STRING, IDM_CLOSE, L"Close" );
    do_command( popup_at( m, x, y ) );
}

/* ------------------------------------------------------------------ */
/* Recycle Bin: the trash folder of the Wine host (XDG Trash/files), shown as a normal folder in this window */
/* ------------------------------------------------------------------ */
static void rec_unix_to_win( const char *u, WCHAR *out, int len )
{
    int i = 0;

    lstrcpyW( out, L"Z:" );
    i = 2;
    while (*u && i < len - 1) { out[i++] = *u == '/' ? '\\' : (WCHAR)(unsigned char)*u; u++; }
    out[i] = 0;
}

static BOOL recycle_dir( WCHAR *out )
{
    WCHAR env[MAX_PATH], cand[MAX_PATH];
    char u[MAX_PATH];
    int k;

    for (k = 0; k < 4; k++)
    {
        cand[0] = 0;
        if (k == 0 && GetEnvironmentVariableW( L"XDG_DATA_HOME", env, ARRAY_SIZE(env) ))
        { WideCharToMultiByte( CP_UTF8, 0, env, -1, u, sizeof(u), NULL, NULL ); rec_unix_to_win( u, cand, MAX_PATH ); }
        else if (k == 1 && GetEnvironmentVariableW( L"HOME", env, ARRAY_SIZE(env) ))
        { WideCharToMultiByte( CP_UTF8, 0, env, -1, u, sizeof(u), NULL, NULL ); rec_unix_to_win( u, cand, MAX_PATH ); lstrcatW( cand, L"\\.local\\share" ); }
        else if (k == 2) lstrcpyW( cand, L"Z:\\root\\.local\\share" );
        else if (k == 3) lstrcpyW( cand, L"Z:\\home\\xuser\\.local\\share" );
        if (!cand[0]) continue;
        lstrcatW( cand, L"\\Trash\\files" );
        if (dir_exists_w( cand )) { lstrcpyW( out, cand ); return TRUE; }
    }
    /* nothing deleted yet: create the folder in the first usable place */
    for (k = 1; k < 4; k++)
    {
        cand[0] = 0;
        if (k == 1 && GetEnvironmentVariableW( L"HOME", env, ARRAY_SIZE(env) ))
        { WideCharToMultiByte( CP_UTF8, 0, env, -1, u, sizeof(u), NULL, NULL ); rec_unix_to_win( u, cand, MAX_PATH ); lstrcatW( cand, L"\\.local\\share" ); }
        else if (k == 2) lstrcpyW( cand, L"Z:\\root\\.local\\share" );
        else if (k == 3) lstrcpyW( cand, L"Z:\\home\\xuser\\.local\\share" );
        if (!cand[0]) continue;
        lstrcatW( cand, L"\\Trash\\files\\x" );
        make_dirs( cand );
        cand[lstrlenW( cand ) - 2] = 0;
        if (dir_exists_w( cand )) { lstrcpyW( out, cand ); return TRUE; }
    }
    return FALSE;
}

static BOOL cur_in_recycle( void )
{
    WCHAR r[MAX_PATH];

    return cur_path[0] && recycle_dir( r ) && !lstrcmpiW( r, cur_path );
}

/* where a trashed item came from: Trash/info/<name>.trashinfo has "Path=/original/place" (percent-encoded) */
static BOOL recycle_origin( const WCHAR *trash_files_dir, const WCHAR *name, WCHAR *out )
{
    WCHAR info[MAX_PATH];
    char buf[2048], *p, dec[MAX_PATH];
    HANDLE f;
    DWORD n = 0;
    int i = 0;

    lstrcpynW( info, trash_files_dir, MAX_PATH );
    PathRemoveFileSpecW( info );                         /* ...\Trash */
    PathAppendW( info, L"info" );
    PathAppendW( info, name );
    lstrcatW( info, L".trashinfo" );
    f = CreateFileW( info, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL );
    if (f == INVALID_HANDLE_VALUE) return FALSE;
    if (!ReadFile( f, buf, sizeof(buf) - 1, &n, NULL )) n = 0;
    CloseHandle( f );
    buf[n] = 0;
    if (!(p = strstr( buf, "Path=" ))) return FALSE;
    p += 5;
    while (*p && *p != '\r' && *p != '\n' && i < (int)sizeof(dec) - 1)
    {
        if (*p == '%' && p[1] && p[2]) { char h2[3] = { p[1], p[2], 0 }; dec[i++] = (char)strtol( h2, NULL, 16 ); p += 3; }
        else dec[i++] = *p++;
    }
    dec[i] = 0;
    {
        WCHAR w[MAX_PATH];

        MultiByteToWideChar( CP_UTF8, 0, dec, -1, w, MAX_PATH );
        if (w[0] == '/') rec_unix_to_win( dec, out, MAX_PATH ); else lstrcpynW( out, w, MAX_PATH );
    }
    return TRUE;
}

static void recycle_restore( void )
{
    int i = -1, done = 0;
    WCHAR src[MAX_PATH], dst[MAX_PATH], info[MAX_PATH];

    while ((i = next_selected( i )) >= 0)
    {
        if (!selected_path( i, src )) continue;
        if (!recycle_origin( cur_path, PathFindFileNameW( src ), dst )) continue;
        make_dirs( dst );
        if (GetFileAttributesW( dst ) != INVALID_FILE_ATTRIBUTES)
        {
            WCHAR dir[MAX_PATH], base[MAX_PATH], ext[MAX_PATH], uniq[MAX_PATH];

            lstrcpynW( dir, dst, MAX_PATH ); PathRemoveFileSpecW( dir );
            lstrcpynW( base, PathFindFileNameW( dst ), MAX_PATH ); lstrcpyW( ext, PathFindExtensionW( base ) ); *PathFindExtensionW( base ) = 0;
            unique_name( dir, base, ext, uniq );
            path_join( dst, dir, uniq );
        }
        if (MoveFileW( src, dst ))
        {
            done++;
            lstrcpynW( info, cur_path, MAX_PATH );
            PathRemoveFileSpecW( info ); PathAppendW( info, L"info" ); PathAppendW( info, PathFindFileNameW( src ) ); lstrcatW( info, L".trashinfo" );
            DeleteFileW( info );
        }
    }
    if (!done) MessageBoxW( main_wnd, L"Select the items to restore first (their original place must be known).", L"Recycle Bin", MB_OK | MB_ICONINFORMATION );
    reload_folder( TRUE );
}

static void recycle_empty( void )
{
    WCHAR f[MAX_PATH + 2], inf[MAX_PATH + 2];

    if (MessageBoxW( main_wnd, L"Permanently delete everything in the Recycle Bin?", L"Recycle Bin", MB_YESNO | MB_ICONWARNING ) != IDYES) return;
    memset( f, 0, sizeof(f) ); memset( inf, 0, sizeof(inf) );
    lstrcpynW( f, cur_path, MAX_PATH );
    PathAppendW( f, L"*" );
    lstrcpynW( inf, cur_path, MAX_PATH ); PathRemoveFileSpecW( inf ); PathAppendW( inf, L"info\\*" );
    {
        SHFILEOPSTRUCTW op;

        memset( &op, 0, sizeof(op) );
        op.wFunc = FO_DELETE; op.pFrom = f; op.fFlags = FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
        SHFileOperationW( &op );
        op.pFrom = inf;
        SHFileOperationW( &op );
    }
    reload_folder( TRUE );
}

static void context_menu( BOOL on_item, int x, int y )
{
    HMENU m = CreatePopupMenu(), view = CreatePopupMenu(), sort = CreatePopupMenu(), nw = CreatePopupMenu();
    BOOL folder = cur_path[0] != 0;

    if (on_item)
    {
        if (cur_in_recycle())
        {
            AppendMenuW( m, MF_STRING, IDM_REC_RESTORE, L"Restore" );
            AppendMenuW( m, MF_STRING, IDM_REC_EMPTY, L"Empty Recycle Bin" );
            AppendMenuW( m, MF_SEPARATOR, 0, NULL );
        }
        AppendMenuW( m, MF_STRING | (sel_count == 1 ? 0 : MF_GRAYED), IDM_OPEN, L"Open" );
        {
            WCHAR owp[MAX_PATH];
            int owi = next_selected( -1 );

            if (sel_count == 1 && owi >= 0 && selected_path( owi, owp ) && !(GetFileAttributesW( owp ) & FILE_ATTRIBUTE_DIRECTORY))
                AppendMenuW( m, MF_POPUP, (UINT_PTR)open_with_menu( owp ), L"Open with" );
            else AppendMenuW( m, MF_STRING | MF_GRAYED, IDM_OPENWITH, L"Open with" );
        }
        AppendMenuW( m, MF_SEPARATOR, 0, NULL );
        AppendMenuW( m, MF_STRING | (folder ? 0 : MF_GRAYED), IDM_CUT, L"Cut" );
        AppendMenuW( m, MF_STRING | (folder ? 0 : MF_GRAYED), IDM_COPY, L"Copy" );
        AppendMenuW( m, MF_STRING, IDM_COPY_PATH, L"Copy as path" );
        AppendMenuW( m, MF_SEPARATOR, 0, NULL );
        AppendMenuW( m, MF_STRING, IDM_NEW_SHORTCUT, L"Create shortcut" );
        AppendMenuW( m, MF_STRING, IDM_DESKTOP_SHORTCUT, L"Send to Desktop (shortcut)" );
        AppendMenuW( m, MF_STRING, IDM_PIN, L"Pin to Quick access" );
        AppendMenuW( m, MF_STRING, IDM_ZIP, L"Compress to ZIP file" );
        if (selected_is_zip()) AppendMenuW( m, MF_STRING, IDM_UNZIP, L"Extract all..." );
        AppendMenuW( m, MF_SEPARATOR, 0, NULL );
        AppendMenuW( m, MF_STRING | (folder ? 0 : MF_GRAYED), IDM_DELETE, L"Delete" );
        AppendMenuW( m, MF_STRING | (sel_count == 1 && folder ? 0 : MF_GRAYED), IDM_RENAME, L"Rename" );
        AppendMenuW( m, MF_SEPARATOR, 0, NULL );
        AppendMenuW( m, MF_STRING, IDM_PROPERTIES, L"Properties" );
    }
    else
    {
        AppendMenuW( view, MF_STRING | (view_mode == FMV_XLARGE ? MF_CHECKED : 0), IDM_VIEW_XLARGE, L"Extra large icons" );
        AppendMenuW( view, MF_STRING | (view_mode == FMV_LARGE ? MF_CHECKED : 0), IDM_VIEW_LARGE, L"Large icons" );
        AppendMenuW( view, MF_STRING | (view_mode == FMV_SMALL ? MF_CHECKED : 0), IDM_VIEW_SMALL, L"Small icons" );
        AppendMenuW( view, MF_STRING | (view_mode == FMV_LIST ? MF_CHECKED : 0), IDM_VIEW_LIST, L"List" );
        AppendMenuW( view, MF_STRING | (view_mode == FMV_DETAILS ? MF_CHECKED : 0), IDM_VIEW_DETAILS, L"Details" );
        AppendMenuW( view, MF_STRING | (view_mode == FMV_TILES ? MF_CHECKED : 0), IDM_VIEW_TILES, L"Tiles" );
        AppendMenuW( sort, MF_STRING | (sort_col == SORT_NAME ? MF_CHECKED : 0), IDM_SORT_NAME, L"Name" );
        AppendMenuW( sort, MF_STRING | (sort_col == SORT_DATE ? MF_CHECKED : 0), IDM_SORT_DATE, L"Date modified" );
        AppendMenuW( sort, MF_STRING | (sort_col == SORT_TYPE ? MF_CHECKED : 0), IDM_SORT_TYPE, L"Type" );
        AppendMenuW( sort, MF_STRING | (sort_col == SORT_SIZE ? MF_CHECKED : 0), IDM_SORT_SIZE, L"Size" );
        AppendMenuW( sort, MF_SEPARATOR, 0, NULL );
        AppendMenuW( sort, MF_STRING | (!sort_desc ? MF_CHECKED : 0), IDM_SORT_ASC, L"Ascending" );
        AppendMenuW( sort, MF_STRING | (sort_desc ? MF_CHECKED : 0), IDM_SORT_DESC, L"Descending" );
        AppendMenuW( nw, MF_STRING, IDM_NEWFOLDER, L"Folder" );
        AppendMenuW( nw, MF_STRING, IDM_NEW_SHORTCUT + 1000, L"Shortcut..." );
        AppendMenuW( nw, MF_STRING, IDM_NEW_TEXT, L"Text document" );
        AppendMenuW( m, MF_POPUP, (UINT_PTR)view, L"View" );
        AppendMenuW( m, MF_POPUP, (UINT_PTR)sort, L"Sort by" );
        AppendMenuW( m, MF_STRING, IDM_REFRESH, L"Refresh" );
        AppendMenuW( m, MF_SEPARATOR, 0, NULL );
        if (cur_in_recycle()) AppendMenuW( m, MF_STRING, IDM_REC_EMPTY, L"Empty Recycle Bin" );
        AppendMenuW( m, MF_STRING | (folder && clipboard_has_files() ? 0 : MF_GRAYED), IDM_PASTE, L"Paste" );
        AppendMenuW( m, MF_STRING | (folder && clipboard_has_files() ? 0 : MF_GRAYED), IDM_PASTE_SHORTCUT, L"Paste shortcut" );
        AppendMenuW( m, MF_SEPARATOR, 0, NULL );
        AppendMenuW( m, MF_POPUP | (folder ? 0 : MF_GRAYED), (UINT_PTR)nw, L"New" );
        AppendMenuW( m, MF_STRING, IDM_CMD, L"Open command prompt here" );
        AppendMenuW( m, MF_SEPARATOR, 0, NULL );
        AppendMenuW( m, MF_STRING, IDM_PROPERTIES, L"Properties" );
    }
    do_command( popup_at( m, x, y ) );
}

/* ------------------------------------------------------------------ */
/* custom icons for a file type / all folders (Options > Icons)         */
/* ------------------------------------------------------------------ */
static void kind_icon_key( const WCHAR *name, BOOL dir, WCHAR *key, int len )
{
    if (dir) lstrcpynW( key, L"@folder", len );
    else
    {
        const WCHAR *e = PathFindExtensionW( name );
        wsprintfW( key, L"@ext:%.20s", e );
    }
}

static int custom_kind_icon( const WCHAR *key )
{
    static struct { WCHAR key[32]; int idx; int gen; } cache[48];
    static int n;
    WCHAR src[MAX_PATH];
    int i, w = 16, h = 16, w2 = 32, h2 = 32, idx = -1;
    HICON a, b;

    for (i = 0; i < n; i++)
        if (!lstrcmpiW( cache[i].key, key ) && cache[i].gen == ovr_generation) return cache[i].idx;
    if (ui_icon_override_get( key, src, ARRAY_SIZE(src) ) && img_small)
    {
        ImageList_GetIconSize( img_small, &w, &h );
        if (img_large) ImageList_GetIconSize( img_large, &w2, &h2 );
        a = icon_from_source( src, w );
        b = img_large && img_large != img_small ? icon_from_source( src, w2 ) : NULL;
        if (a)
        {
            idx = ImageList_AddIcon( img_small, a );
            if (b) ImageList_AddIcon( img_large, b );
            DestroyIcon( a );
        }
        if (b) DestroyIcon( b );
    }
    for (i = 0; i < n; i++) if (!lstrcmpiW( cache[i].key, key )) break;
    if (i == n && n < (int)ARRAY_SIZE(cache)) n++;
    if (i < (int)ARRAY_SIZE(cache)) { lstrcpynW( cache[i].key, key, 32 ); cache[i].idx = idx; cache[i].gen = ovr_generation; }
    return idx;
}

/* ------------------------------------------------------------------ */
/* File Explorer options window (separate from the taskbar settings)    */
/* ------------------------------------------------------------------ */
enum { OPT_CHECK, OPT_COMBO, OPT_BUTTON };
enum { OPT_GENERAL, OPT_VIEW, OPT_TRANSFER, OPT_ICONS, OPT_TOOLS, OPT_ABOUT, OPT_PAGES };

struct opt_def { int page, kind; const WCHAR *label; int id; };

#define OPT_ID_DBLUP    9001
#define OPT_ID_CONFIRM  9002
#define OPT_ID_DRAG     9003
#define OPT_ID_POLICY   9003
#define OPT_ID_ACCENT   9004
#define OPT_ID_VIEWMODE 9005
#define OPT_ID_SORT     9006
#define OPT_ID_EXTICON  9010
#define OPT_ID_EXTRESET 9011
#define OPT_ID_DIRICON  9012
#define OPT_ID_DIRRESET 9013
#define OPT_ID_ITEMICON 9014
#define OPT_ID_APPICON  9015
#define OPT_ID_APPRESET 9016

static const struct opt_def opt_defs[] =
{
    { OPT_GENERAL, OPT_CHECK,  L"Dark theme",                              IDM_THEME },
    { OPT_GENERAL, OPT_COMBO,  L"Accent colour",                           OPT_ID_ACCENT },
    { OPT_GENERAL, OPT_CHECK,  L"Show hidden files and folders",           IDM_HIDDEN },
    { OPT_GENERAL, OPT_CHECK,  L"Show file name extensions",               IDM_EXTENSIONS },
    { OPT_GENERAL, OPT_CHECK,  L"Alternate row colours in lists",          IDM_ZEBRA },
    { OPT_GENERAL, OPT_CHECK,  L"Double-click empty space to go up one folder", OPT_ID_DBLUP },
    { OPT_VIEW,    OPT_CHECK,  L"Navigation pane",                         IDM_NAVPANE },
    { OPT_VIEW,    OPT_CHECK,  L"Details pane",                            IDM_DETAILSPANE },
    { OPT_VIEW,    OPT_CHECK,  L"Preview in the details pane",             IDM_PREVIEW },
    { OPT_VIEW,    OPT_CHECK,  L"Collapse the ribbon",                     IDM_RIBBON_TOGGLE },
    { OPT_VIEW,    OPT_COMBO,  L"View",                                    OPT_ID_VIEWMODE },
    { OPT_VIEW,    OPT_COMBO,  L"Sort by",                                 OPT_ID_SORT },
    { OPT_TRANSFER,OPT_CHECK,  L"Ask before copying or moving files",      OPT_ID_CONFIRM },
    { OPT_TRANSFER,OPT_CHECK,  L"Drag and drop files to copy / move (off by default)", OPT_ID_DRAG },
    { OPT_TRANSFER,OPT_COMBO,  L"When a file with the same name exists",   OPT_ID_POLICY },
    { OPT_ICONS,   OPT_BUTTON, L"Icon for this file type...",              OPT_ID_EXTICON },
    { OPT_ICONS,   OPT_BUTTON, L"Remove the icon of this file type",       OPT_ID_EXTRESET },
    { OPT_ICONS,   OPT_BUTTON, L"Icon for all folders...",                 OPT_ID_DIRICON },
    { OPT_ICONS,   OPT_BUTTON, L"Remove the all-folders icon",             OPT_ID_DIRRESET },
    { OPT_ICONS,   OPT_BUTTON, L"Icon for the selected item...",           OPT_ID_ITEMICON },
    { OPT_ICONS,   OPT_BUTTON, L"Icon of the File Explorer window (picture or .exe)...", OPT_ID_APPICON },
    { OPT_ICONS,   OPT_BUTTON, L"Use the default File Explorer icon",      OPT_ID_APPRESET },
    { OPT_TOOLS,   OPT_BUTTON, L"Open 7-Zip",                              IDM_7ZIP },
    { OPT_TOOLS,   OPT_BUTTON, L"Open WinRAR",                             IDM_WINRAR },
    { OPT_TOOLS,   OPT_BUTTON, L"Back up a game save...",                  IDM_GS_BACKUP },
    { OPT_TOOLS,   OPT_BUTTON, L"Restore a game save...",                  IDM_GS_RESTORE },
    { OPT_TOOLS,   OPT_BUTTON, L"Back up a Winlator container...",         IDM_WCB_BACKUP },
    { OPT_TOOLS,   OPT_BUTTON, L"Restore a Winlator container...",         IDM_WCB_RESTORE },
    { OPT_TOOLS,   OPT_BUTTON, L"Games window (.gs)...",                    IDM_GAMES },
    { OPT_TOOLS,   OPT_BUTTON, L"Winlator containers window (.wcb)...",     IDM_WLB_WIN },
    { OPT_TOOLS,   OPT_BUTTON, L"File rules (.wr)...",             IDM_RULES },
    { OPT_TOOLS,   OPT_BUTTON, L"Lock selected items (.wel)...",            IDM_WEL_LOCK },
    { OPT_TOOLS,   OPT_BUTTON, L"Back up File Explorer settings (.fmb)...", IDM_FMB_BACKUP },
    { OPT_TOOLS,   OPT_BUTTON, L"Restore File Explorer settings (.fmb)...", IDM_FMB_RESTORE },
    { OPT_TOOLS,   OPT_BUTTON, L"Open .gs .wcb .wr .wel .fmb files with this program", IDM_FA_REGISTER },
};

static HWND opt_wnd, opt_pages, opt_ctl[48];
static int opt_ctl_def[48], opt_n_ctl, opt_page;
static HBRUSH opt_brush;

static BOOL opt_checked( int id )
{
    switch (id)
    {
    case OPT_ID_DBLUP: return fm_dblclick_up;
    case OPT_ID_CONFIRM: return fm_xfer_confirm;
    case OPT_ID_DRAG: return fm_drag_on;
    }
    return cmd_checked( id );
}

static void opt_selected_item( WCHAR *name, BOOL *dir )
{
    int n = 0;
    WCHAR *list = selected_list( &n );

    name[0] = 0; *dir = FALSE;
    if (list)
    {
        lstrcpynW( name, list, MAX_PATH );
        *dir = (GetFileAttributesW( name ) & FILE_ATTRIBUTE_DIRECTORY) != 0;
        free( list );
    }
}

static void opt_build_page( int page )
{
    int i, y = S( 14 ), k;
    RECT rc;

    for (i = 0; i < opt_n_ctl; i++) DestroyWindow( opt_ctl[i] );
    opt_n_ctl = 0;
    GetClientRect( opt_wnd, &rc );
    opt_page = page;
    for (i = 0; i < (int)ARRAY_SIZE(opt_defs) && opt_n_ctl < 46; i++)
    {
        const struct opt_def *d = &opt_defs[i];
        HWND c = NULL;
        int x = S( 190 ), w = rc.right - x - S( 20 );

        if (d->page != page) continue;
        if (d->kind == OPT_CHECK)
        {
            c = CreateWindowExW( 0, L"BUTTON", d->label, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, x, y, w, S( 24 ),
                                 opt_wnd, (HMENU)(INT_PTR)(100 + i), GetModuleHandleW( NULL ), NULL );
            make_toggle( c );
            SendMessageW( c, BM_SETCHECK, opt_checked( d->id ) ? BST_CHECKED : BST_UNCHECKED, 0 );
            y += S( 32 );
        }
        else if (d->kind == OPT_BUTTON)
        {
            c = CreateWindowExW( 0, L"BUTTON", d->label, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, x, y, min( w, S( 320 )), S( 30 ),
                                 opt_wnd, (HMENU)(INT_PTR)(100 + i), GetModuleHandleW( NULL ), NULL );
            y += S( 38 );
        }
        else
        {
            HWND lab = CreateWindowExW( 0, L"STATIC", d->label, WS_CHILD | WS_VISIBLE, x, y, w, S( 20 ), opt_wnd, NULL,
                                        GetModuleHandleW( NULL ), NULL );
            SendMessageW( lab, WM_SETFONT, (WPARAM)font_ui, TRUE );
            opt_ctl[opt_n_ctl] = lab; opt_ctl_def[opt_n_ctl++] = -1;
            c = CreateWindowExW( 0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST, x, y + S( 22 ),
                                 min( w, S( 280 )), S( 200 ), opt_wnd, (HMENU)(INT_PTR)(100 + i), GetModuleHandleW( NULL ), NULL );
            if (d->id == OPT_ID_ACCENT)
            {
                static const WCHAR *const nm[] = { L"Blue", L"Teal", L"Green", L"Orange", L"Red", L"Purple", L"Slate" };
                for (k = 0; k < N_ACCENTS && k < 7; k++) SendMessageW( c, CB_ADDSTRING, 0, (LPARAM)nm[k] );
                SendMessageW( c, CB_SETCURSEL, theme_accent, 0 );
            }
            else if (d->id == OPT_ID_VIEWMODE)
            {
                static const WCHAR *const nm[] = { L"Extra large icons", L"Large icons", L"Small icons", L"List", L"Details", L"Tiles" };
                for (k = 0; k < 6; k++) SendMessageW( c, CB_ADDSTRING, 0, (LPARAM)nm[k] );
                SendMessageW( c, CB_SETCURSEL, view_mode, 0 );
            }
            else if (d->id == OPT_ID_SORT)
            {
                static const WCHAR *const nm[] = { L"Name", L"Date modified", L"Type", L"Size" };
                for (k = 0; k < 4; k++) SendMessageW( c, CB_ADDSTRING, 0, (LPARAM)nm[k] );
                SendMessageW( c, CB_SETCURSEL, sort_col, 0 );
            }
            else if (d->id == OPT_ID_POLICY)
            {
                static const WCHAR *const nm[] = { L"Ask me (Replace / Keep both / Skip)", L"Always replace", L"Always keep both", L"Always skip" };
                for (k = 0; k < 4; k++) SendMessageW( c, CB_ADDSTRING, 0, (LPARAM)nm[k] );
                SendMessageW( c, CB_SETCURSEL, fm_xfer_policy, 0 );
            }
            y += S( 56 );
        }
        if (c) { SendMessageW( c, WM_SETFONT, (WPARAM)font_ui, TRUE ); opt_ctl[opt_n_ctl] = c; opt_ctl_def[opt_n_ctl++] = i; }
    }
    if (page == OPT_ABOUT)
    {
        HWND t = CreateWindowExW( 0, L"STATIC",
            L"File Explorer for Winlator / Wine\r\n\r\nSettings are kept per user in the registry (HKCU\\Software\\Wine\\Explorer).\r\n"
            L"Use the Settings window of the taskbar for the desktop, taskbar and Start panel.",
            WS_CHILD | WS_VISIBLE, S( 190 ), y, rc.right - S( 210 ), S( 120 ), opt_wnd, NULL, GetModuleHandleW( NULL ), NULL );
        SendMessageW( t, WM_SETFONT, (WPARAM)font_ui, TRUE );
        opt_ctl[opt_n_ctl] = t; opt_ctl_def[opt_n_ctl++] = -1;
    }
    style_buttons( opt_wnd );
}

static void opt_icon_action( int id )
{
    WCHAR name[MAX_PATH], key[40];
    BOOL dir;

    if (id == OPT_ID_DIRICON || id == OPT_ID_DIRRESET)
    {
        if (id == OPT_ID_DIRICON) ui_choose_icon( opt_wnd, L"@folder" ); else ui_icon_override_set( L"@folder", NULL );
    }
    else
    {
        opt_selected_item( name, &dir );
        if (!name[0]) { MessageBoxW( opt_wnd, L"Select a file or folder in the File Explorer window first.", L"Icons", MB_OK | MB_ICONINFORMATION ); return; }
        if (id == OPT_ID_ITEMICON) ui_choose_icon( opt_wnd, name );
        else
        {
            if (dir) { MessageBoxW( opt_wnd, L"Select a file first.", L"Icons", MB_OK | MB_ICONINFORMATION ); return; }
            kind_icon_key( name, FALSE, key, ARRAY_SIZE(key) );
            if (id == OPT_ID_EXTICON) ui_choose_icon( opt_wnd, key ); else ui_icon_override_set( key, NULL );
        }
    }
    reload_folder( TRUE );
}

static void opt_command( int idx, int code )
{
    const struct opt_def *d = &opt_defs[idx];
    int i, sel;
    HWND c = NULL;

    for (i = 0; i < opt_n_ctl; i++) if (opt_ctl_def[i] == idx) c = opt_ctl[i];
    if (d->kind == OPT_CHECK)
    {
        if (d->id == OPT_ID_DBLUP) { fm_dblclick_up = !fm_dblclick_up; save_prefs(); }
        else if (d->id == OPT_ID_CONFIRM) { fm_xfer_confirm = !fm_xfer_confirm; save_prefs(); }
        else if (d->id == OPT_ID_DRAG) { fm_drag_on = !fm_drag_on; save_prefs(); }
        else do_command( d->id );
        if (c) SendMessageW( c, BM_SETCHECK, opt_checked( d->id ) ? BST_CHECKED : BST_UNCHECKED, 0 );
    }
    else if (d->kind == OPT_BUTTON)
    {
        if (d->id >= OPT_ID_EXTICON && d->id <= OPT_ID_ITEMICON) opt_icon_action( d->id );
        else if (d->id == OPT_ID_APPICON) { if (ui_choose_icon( opt_wnd, L"@fmapp" )) fm_apply_app_icon(); }
        else if (d->id == OPT_ID_APPRESET) { ui_icon_override_set( L"@fmapp", NULL ); fm_apply_app_icon(); }
        else do_command( d->id );
    }
    else if (code == CBN_SELCHANGE && c)
    {
        sel = (int)SendMessageW( c, CB_GETCURSEL, 0, 0 );
        if (sel < 0) return;
        if (d->id == OPT_ID_ACCENT) { theme_accent = sel; apply_theme( thm.dark, theme_accent ); apply_theme_controls(); save_prefs(); }
        else if (d->id == OPT_ID_VIEWMODE) set_view( sel );
        else if (d->id == OPT_ID_SORT) apply_sort( sel, 0 );
        else if (d->id == OPT_ID_POLICY) { fm_xfer_policy = sel; save_prefs(); }
    }
}

static LRESULT CALLBACK opt_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_ERASEBKGND:
    {
        RECT rc;
        HBRUSH b = CreateSolidBrush( thm.bg );
        GetClientRect( hwnd, &rc ); FillRect( (HDC)wp, &rc, b ); DeleteObject( b );
        return 1;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORLISTBOX:
        SetBkColor( (HDC)wp, thm.bg );
        SetTextColor( (HDC)wp, thm.text );
        if (opt_brush) DeleteObject( opt_brush );
        opt_brush = CreateSolidBrush( thm.bg );
        return (LRESULT)opt_brush;
    case WM_COMMAND:
        if ((HWND)lp == opt_pages)
        {
            if (HIWORD( wp ) == LBN_SELCHANGE)
            {
                int p = (int)SendMessageW( opt_pages, LB_GETCURSEL, 0, 0 );
                if (p >= 0 && p != opt_page) opt_build_page( p );
            }
            return 0;
        }
        if (LOWORD( wp ) >= 100 && LOWORD( wp ) < 100 + (int)ARRAY_SIZE(opt_defs))
            opt_command( LOWORD( wp ) - 100, HIWORD( wp ));
        return 0;
    case WM_CLOSE:
        DestroyWindow( hwnd );
        return 0;
    case WM_DESTROY:
        opt_wnd = NULL; opt_pages = NULL; opt_n_ctl = 0;
        if (opt_brush) { DeleteObject( opt_brush ); opt_brush = NULL; }
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

static void show_fm_options( int page )
{
    static BOOL reg;
    static const WCHAR *const names[OPT_PAGES] = { L"General", L"View", L"Transfers", L"Icons", L"Archives && Backup", L"About" };
    int i, W = S( 680 ), H = S( 460 );
    RECT mr;

    if (opt_wnd) { ShowWindow( opt_wnd, SW_SHOW ); SetForegroundWindow( opt_wnd ); return; }
    if (!reg)
    {
        WNDCLASSEXW wc;
        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = opt_proc;
        wc.hInstance = GetModuleHandleW( NULL );
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
        wc.lpszClassName = L"WineFmOptions";
        RegisterClassExW( &wc );
        reg = TRUE;
    }
    GetWindowRect( main_wnd, &mr );
    opt_wnd = CreateWindowExW( WS_EX_TOOLWINDOW, L"WineFmOptions", L"File Explorer options",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, (mr.left + mr.right - W) / 2, (mr.top + mr.bottom - H) / 2,
                               W, H, main_wnd, NULL, GetModuleHandleW( NULL ), NULL );
    if (!opt_wnd) return;
    opt_pages = CreateWindowExW( WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, S( 12 ), S( 12 ),
                                 S( 160 ), H - S( 70 ), opt_wnd, NULL, GetModuleHandleW( NULL ), NULL );
    SendMessageW( opt_pages, WM_SETFONT, (WPARAM)font_ui, TRUE );
    for (i = 0; i < OPT_PAGES; i++) SendMessageW( opt_pages, LB_ADDSTRING, 0, (LPARAM)names[i] );
    page = max( 0, min( OPT_PAGES - 1, page ));
    SendMessageW( opt_pages, LB_SETCURSEL, page, 0 );
    opt_build_page( page );
}

static void do_command( int id )
{
    WCHAR path[MAX_PATH];
    int i;
    RECT rc;

    switch (id)
    {
    case IDM_BACK: go_back(); break;
    case IDM_FORWARD: go_forward(); break;
    case IDM_UP: go_up(); break;
    case IDM_REFRESH: reload_folder( TRUE ); break;
    case IDM_COPY: set_clipboard_files( FALSE ); break;
    case IDM_CUT: set_clipboard_files( TRUE ); break;
    case IDM_PASTE: do_paste(); break;
    case IDM_PASTE_SHORTCUT: paste_shortcut(); break;
    case IDM_COPY_PATH: copy_path(); break;
    case IDM_PIN:
        i = next_selected( -1 );
        if (i >= 0 && selected_path( i, path ) && (items[order[i]].attr & FILE_ATTRIBUTE_DIRECTORY)) pin_add_path( path );
        else if (cur_path[0]) pin_add_path( cur_path );
        fill_quick_access();
        break;
    case IDM_MOVETO: case IDM_COPYTO:
        rc = (RECT){ 0 };
        for (i = 0; i < n_rr; i++) if (rr[i].id == id) rc = rr[i].rc;
        { POINT pt = { rc.left, rc.bottom }; ClientToScreen( main_wnd, &pt ); transfer_menu( id == IDM_MOVETO, pt.x, pt.y ); }
        break;
    case IDM_DELETE: do_delete( FALSE ); break;
    case IDM_DELETE_PERM: do_delete( TRUE ); break;
    case IDM_RENAME:
        i = next_selected( -1 );
        if (i >= 0 && cur_path[0]) { SetFocus( list_wnd ); SendMessageW( list_wnd, LVM_EDITLABELW, i, 0 ); }
        break;
    case IDM_NEWTAB: tab_new( cur_path ); save_session(); break;
    case IDM_BATCH: do_batch_rename(); break;
    case IDM_GS_BACKUP: fa_backup_selected_gs(); break;
    case IDM_WCB_BACKUP: fa_wcb_backup( main_wnd ); break;
    case IDM_GS_RESTORE: if (fa_selected( path )) fa_gs_open( main_wnd, path ); break;
    case IDM_WCB_RESTORE: if (fa_selected( path )) fa_wcb_open( main_wnd, path ); break;
    case IDM_WEL_LOCK: wel_lock_cmd(); break;
    case IDM_WEL_UNLOCK: wel_unlock_cmd(); break;
    case IDM_GAMES: fa_games_window( main_wnd ); break;
    case IDM_WLB_WIN: fa_wlb_window( main_wnd ); break;
    case IDM_RULES: fa_rules_window( main_wnd ); break;
    case IDM_FMB_BACKUP: fa_fmb_backup( main_wnd ); break;
    case IDM_FMB_RESTORE: fa_fmb_restore( main_wnd ); break;
    case IDM_SEARCH_RUN:
        GetWindowTextW( search_edit, filter_text, ARRAY_SIZE(filter_text) );
        do_search();
        break;
    case IDM_SEARCH_SUB:
        search_sub = !search_sub;
        fa_reg_sets( NULL, L"SearchSub", search_sub ? L"1" : L"0" );
        if (in_search_results) do_search();
        break;
    case IDM_SEARCH_EXT: search_ext_menu(); break;
    case IDM_SEARCH_HIST: search_hist_menu(); break;
    case IDM_REC_RESTORE: recycle_restore(); break;
    case IDM_REC_EMPTY: recycle_empty(); break;
    case IDM_FA_ICONS:
        fa_icons = !fa_icons;
        fa_reg_sets( NULL, L"FaIcons", fa_icons ? L"1" : L"0" );
        nav_icons_apply();
        reload_folder( TRUE );
        break;
    case IDM_NAV_RESET:
        lstrcpyW( nav_order, NAV_DEFAULT ); fa_reg_sets( NULL, L"NavOrder", nav_order ); nav_sort();
        break;
    case IDM_ICON_FOLDER:
        if (ui_choose_icon( main_wnd, L"@folder" )) reload_folder( TRUE );
        break;
    case IDM_ICON_TYPE:
    {
        WCHAR sp[MAX_PATH], key[40];

        if (!fa_selected( sp ) || (GetFileAttributesW( sp ) & FILE_ATTRIBUTE_DIRECTORY)) { fa_say( L"Select a file first - its file type gets the new icon.", MB_ICONINFORMATION ); break; }
        kind_icon_key( PathFindFileNameW( sp ), FALSE, key, ARRAY_SIZE(key) );
        if (ui_choose_icon( main_wnd, key )) reload_folder( TRUE );
        break;
    }
    case IDM_ICON_RESET:
    {
        WCHAR sp[MAX_PATH], key[40];

        ui_icon_override_set( L"@folder", NULL );
        if (fa_selected( sp ) && !(GetFileAttributesW( sp ) & FILE_ATTRIBUTE_DIRECTORY))
        {
            kind_icon_key( PathFindFileNameW( sp ), FALSE, key, ARRAY_SIZE(key) );
            ui_icon_override_set( key, NULL );
        }
        reload_folder( TRUE );
        break;
    }
    case IDM_CUSTOM_SHORTCUT: ui_custom_shortcut_create( main_wnd, CSIDL_DESKTOPDIRECTORY, NULL, 0 ); break;
    case IDM_FA_REGISTER: fa_register_types( TRUE ); break;
    case IDM_EXTRACT_TO: fa_extract_to(); break;
    case IDM_COMPRESS_TO: fa_compress_to(); break;
    case IDM_ARC_BROWSE: fa_archive_browse(); break;
    case IDM_7ZIP: open_with_archiver( TRUE ); break;
    case IDM_WINRAR: open_with_archiver( FALSE ); break;
    case IDM_LOCKVIEW: lock_view_toggle(); break;
    case IDM_ZEBRA: zebra = !zebra; save_prefs(); InvalidateRect( list_wnd, NULL, TRUE ); break;
    case IDM_PREVIEW: show_preview = !show_preview; save_prefs(); InvalidateRect( details_wnd, NULL, FALSE ); break;
    case IDM_THEME: apply_theme( !thm.dark, theme_accent ); apply_theme_controls(); save_prefs(); break;
    case IDM_ACCENT:
        {
            static const WCHAR *const names[] = { L"Blue", L"Teal", L"Green", L"Orange", L"Red", L"Purple", L"Slate" };
            HMENU am = CreatePopupMenu();
            POINT pt;
            int k, pick;

            GetCursorPos( &pt );
            for (k = 0; k < N_ACCENTS; k++) AppendMenuW( am, MF_STRING | (k == theme_accent ? MF_CHECKED : 0), 1 + k, names[k] );
            pick = popup_at( am, pt.x, pt.y );
            if (pick >= 1 && pick <= N_ACCENTS) { theme_accent = pick - 1; apply_theme( thm.dark, theme_accent ); apply_theme_controls(); save_prefs(); }
        }
        break;
    case IDM_ZIP: do_zip(); break;
    case IDM_UNZIP: do_unzip(); break;
    case IDM_UNDO: do_undo(); break;
    case IDM_AUTOSIZE:
        { int c; for (c = 0; c < 4; c++) SendMessageW( list_wnd, LVM_SETCOLUMNWIDTH, c, LVSCW_AUTOSIZE ); }
        break;
    case IDM_OPTIONS: show_fm_options( OPT_GENERAL ); break;
    case IDM_CLEAR_HISTORY:
        {
            HKEY k;
            int c;

            if (!RegOpenKeyExW( HKEY_CURRENT_USER, L"Software\\Wine\\FileDialog", 0, KEY_WRITE, &k ))
            {
                for (c = 0; c < 20; c++)
                {
                    WCHAR nm[24];

                    wsprintfW( nm, L"Recent%d", c ); RegDeleteValueW( k, nm );
                    wsprintfW( nm, L"Search%d", c ); RegDeleteValueW( k, nm );
                }
                RegCloseKey( k );
            }
        }
        break;
    case IDM_NEWFOLDER: fm_new_folder(); break;
    case IDM_NEW_TEXT: new_text_file(); break;
    case IDM_NEW_SHORTCUT + 1000: new_shortcut_dialog(); break;
    case IDM_PROPERTIES: show_properties(); break;
    case IDM_OPEN: open_item( next_selected( -1 ) ); break;
    case IDM_OPENWITH: open_with(); break;
    case IDM_OW_RECENT0: case IDM_OW_RECENT1: case IDM_OW_RECENT2: case IDM_OW_RECENT3: case IDM_OW_RECENT4: open_with_recent( id - IDM_OW_RECENT0 ); break;
    case IDM_SELALL:
        SetFocus( list_wnd );
        SendMessageW( list_wnd, LVM_SETITEMSTATE, -1, (LPARAM)&(LVITEMW){ .stateMask = LVIS_SELECTED, .state = LVIS_SELECTED } );
        break;
    case IDM_SELNONE:
        SendMessageW( list_wnd, LVM_SETITEMSTATE, -1, (LPARAM)&(LVITEMW){ .stateMask = LVIS_SELECTED } );
        break;
    case IDM_SELINV:
        for (i = 0; i < n_order; i++)
        {
            UINT st = (UINT)SendMessageW( list_wnd, LVM_GETITEMSTATE, i, LVIS_SELECTED );
            SendMessageW( list_wnd, LVM_SETITEMSTATE, i, (LPARAM)&(LVITEMW){ .stateMask = LVIS_SELECTED, .state = st & LVIS_SELECTED ? 0 : LVIS_SELECTED } );
        }
        break;
    case IDM_NEW_SHORTCUT: create_shortcuts( cur_path[0] ? cur_path : L"C:\\" ); reload_folder( TRUE ); break;
    case IDM_DESKTOP_SHORTCUT:
    {
        int si = next_selected( -1 );

        cs_pre_target[0] = 0;
        if (si >= 0) selected_path( si, cs_pre_target ); else lstrcpynW( cs_pre_target, cur_path, MAX_PATH );
        ui_custom_shortcut_create( main_wnd, CSIDL_DESKTOPDIRECTORY, NULL, 0 );
        cs_pre_target[0] = 0;
        break;
    }
    case IDM_NEWWINDOW:
        if (cur_path[0]) { WCHAR a[MAX_PATH + 16]; wsprintfW( a, L"/n,/root,\"%s\"", cur_path ); spawn_self( a ); }
        else spawn_self( L"/n,/root,::{20D04FE0-3AEA-1069-A2D8-08002B30309D}" );
        break;
    case IDM_CMD: open_command_prompt(); break;
    case IDM_CLOSE: PostMessageW( main_wnd, WM_CLOSE, 0, 0 ); break;
    case IDM_NAVPANE: show_nav = !show_nav; save_prefs(); relayout(); if (show_nav) tree_sync(); break;
    case IDM_DETAILSPANE: show_details = !show_details; save_prefs(); relayout(); break;
    case IDM_HIDDEN: show_hidden = !show_hidden; save_prefs(); fill_quick_access(); reload_folder( TRUE ); break;
    case IDM_EXTENSIONS: show_ext = !show_ext; save_prefs(); InvalidateRect( list_wnd, NULL, TRUE ); break;
    case IDM_RIBBON_TOGGLE: ribbon_collapsed = !ribbon_collapsed; save_prefs(); relayout(); break;
    case IDM_VIEW_XLARGE: set_view( FMV_XLARGE ); break;
    case IDM_VIEW_LARGE: set_view( FMV_LARGE ); break;
    case IDM_VIEW_SMALL: set_view( FMV_SMALL ); break;
    case IDM_VIEW_LIST: set_view( FMV_LIST ); break;
    case IDM_VIEW_DETAILS: set_view( FMV_DETAILS ); break;
    case IDM_VIEW_TILES: set_view( FMV_TILES ); break;
    case IDM_SORT_NAME: apply_sort( SORT_NAME, -1 ); break;
    case IDM_SORT_DATE: apply_sort( SORT_DATE, -1 ); break;
    case IDM_SORT_TYPE: apply_sort( SORT_TYPE, -1 ); break;
    case IDM_SORT_SIZE: apply_sort( SORT_SIZE, -1 ); break;
    case IDM_SORT_ASC: apply_sort( -1, 0 ); break;
    case IDM_SORT_DESC: apply_sort( -1, 1 ); break;
    case IDM_FOCUS_ADDRESS: case IDM_FOCUS_SEARCH:
        if (id == IDM_FOCUS_SEARCH) SetFocus( search_edit );
        else
        {
            editing_addr = TRUE;
            SetWindowTextW( addr_edit, cur_path[0] ? cur_path : L"" );
            ShowWindow( addr_edit, SW_SHOW );
            SetFocus( addr_edit );
            SendMessageW( addr_edit, EM_SETSEL, 0, -1 );
            InvalidateRect( main_wnd, &r_navrow, FALSE );
        }
        break;
    }
    if (main_wnd) InvalidateRect( main_wnd, &r_ribbon, FALSE );
}

/* the keyboard shortcuts that work anywhere in the window */
static BOOL handle_key( UINT vk )
{
    BOOL ctrl = GetKeyState( VK_CONTROL ) < 0, shift = GetKeyState( VK_SHIFT ) < 0, alt = GetKeyState( VK_MENU ) < 0;

    if (dnd_active && vk == VK_ESCAPE) { dnd_finish( FALSE ); return TRUE; }
    if (alt && vk == VK_LEFT) { go_back(); return TRUE; }
    if (alt && vk == VK_RIGHT) { go_forward(); return TRUE; }
    if (alt && vk == VK_UP) { go_up(); return TRUE; }
    if (alt && vk == VK_RETURN) { show_properties(); return TRUE; }
    if (vk == VK_F5) { do_command( IDM_REFRESH ); return TRUE; }
    if (vk == VK_F4 || (ctrl && vk == 'L')) { do_command( IDM_FOCUS_ADDRESS ); return TRUE; }
    if (ctrl && (vk == 'E' || vk == 'F')) { do_command( IDM_FOCUS_SEARCH ); return TRUE; }
    if (ctrl && shift && vk == 'N') { do_command( IDM_NEWFOLDER ); return TRUE; }
    if (ctrl && vk == 'N') { do_command( IDM_NEWWINDOW ); return TRUE; }
    if (ctrl && vk == 'W') { if (n_tabs > 1) tab_close( cur_tabi ); else do_command( IDM_CLOSE ); return TRUE; }
    if (ctrl && vk == 'T') { tab_new( cur_path ); save_session(); return TRUE; }
    if (ctrl && vk == VK_TAB && n_tabs > 1)
    {
        tab_switch( (cur_tabi + (shift ? n_tabs - 1 : 1)) % n_tabs );
        save_session();
        return TRUE;
    }
    if (ctrl && vk == VK_F1) { do_command( IDM_RIBBON_TOGGLE ); return TRUE; }
    if (alt && shift && vk == 'P') { do_command( IDM_DETAILSPANE ); return TRUE; }
    if (alt && vk == 'P') { do_command( IDM_DETAILSPANE ); return TRUE; }
    return FALSE;
}

/* keys that belong to the file list */
static BOOL handle_list_key( UINT vk )
{
    BOOL ctrl = GetKeyState( VK_CONTROL ) < 0, shift = GetKeyState( VK_SHIFT ) < 0;

    if (ctrl && vk == 'Z') { do_command( IDM_UNDO ); return TRUE; }
    if (ctrl && vk == 'C') { do_command( IDM_COPY ); return TRUE; }
    if (ctrl && vk == 'X') { do_command( IDM_CUT ); return TRUE; }
    if (ctrl && vk == 'V') { do_command( IDM_PASTE ); return TRUE; }
    if (ctrl && vk == 'A') { do_command( IDM_SELALL ); return TRUE; }
    if (vk == VK_DELETE && cmd_enabled( IDM_DELETE )) { do_command( shift ? IDM_DELETE_PERM : IDM_DELETE ); return TRUE; }
    if (vk == VK_F2) { do_command( IDM_RENAME ); return TRUE; }
    if (vk == VK_RETURN && !ctrl) { do_command( IDM_OPEN ); return TRUE; }
    if (vk == VK_BACK) { go_up(); return TRUE; }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* layout                                                               */
/* ------------------------------------------------------------------ */
static void relayout( void )
{
    RECT cr;
    int w, h, ribbon_h, navh = navrow_height(), sh = status_height(), x, i, tw;
    int list_l, list_r, body_t, body_b;

    if (!main_wnd) return;
    GetClientRect( main_wnd, &cr );
    w = cr.right; h = cr.bottom;

    /* tabs */
    x = S(2);
    for (i = 0; i < N_RTABS; i++)
    {
        tw = text_w( tab_names[i], font_ui ) + S(i == 0 ? 30 : 26);
        SetRect( &tab_rc[i], x, 0, x + tw, tab_height() );
        x += tw;
    }
    ribbon_h = tab_height() + (ribbon_collapsed ? 1 : panel_height());
    SetRect( &r_ribbon, 0, 0, w, ribbon_h );
    SetRect( &r_navrow, 0, ribbon_h, w, ribbon_h + navh );
    SetRect( &r_status, 0, h - sh, w, h );
    SetRect( &r_tabbar, 0, r_navrow.bottom, w, r_navrow.bottom + S(30) );
    layout_tabs();
    body_t = r_tabbar.bottom;
    body_b = r_status.top;
    SetRect( &r_body, 0, body_t, w, body_b );

    /* navigation row */
    {
        int by = r_navrow.top + (navh - S(28)) / 2, sw = min( S(230), w / 3 );

        SetRect( &r_back, S(8), by, S(8) + S(28), by + S(28) );
        SetRect( &r_fwd, r_back.right, by, r_back.right + S(28), by + S(28) );
        SetRect( &r_up, r_fwd.right + S(2), by, r_fwd.right + S(2) + S(28), by + S(28) );
        SetRect( &r_searchbox, w - S(10) - sw, by, w - S(10), by + S(28) );
        SetRect( &r_addr, r_up.right + S(8), by, r_searchbox.left - S(10), by + S(28) );
        SetRect( &r_refresh, r_addr.right - S(30), by + 1, r_addr.right - 1, by + S(28) - 1 );
    }
    MoveWindow( addr_edit, r_addr.left + S(28), r_addr.top + S(5), r_addr.right - r_addr.left - S(62), S(18), TRUE );
    if (!editing_addr) ShowWindow( addr_edit, SW_HIDE );
    MoveWindow( search_edit, r_searchbox.left + S(8), r_searchbox.top + S(6), r_searchbox.right - r_searchbox.left - S(34), S(17), TRUE );

    /* status view buttons */
    SetRect( &r_view_large, w - S(26), r_status.top + S(3), w - S(4), r_status.bottom - S(3) );
    SetRect( &r_view_det, r_view_large.left - S(26), r_status.top + S(3), r_view_large.left - S(4), r_status.bottom - S(3) );

    /* body: nav | list | details */
    list_l = 0; list_r = w;
    SetRectEmpty( &r_split_nav ); SetRectEmpty( &r_split_det );
    if (show_nav)
    {
        MoveWindow( tree_wnd, 0, body_t, nav_w, body_b - body_t, TRUE );
        ShowWindow( tree_wnd, SW_SHOW );
        SetRect( &r_split_nav, nav_w, body_t, nav_w + S(4), body_b );
        list_l = nav_w + S(4);
    }
    else ShowWindow( tree_wnd, SW_HIDE );
    if (show_details)
    {
        int dw = min( details_w, max( S(160), w / 2 ) );

        MoveWindow( details_wnd, w - dw, body_t, dw, body_b - body_t, TRUE );
        ShowWindow( details_wnd, SW_SHOW );
        SetRect( &r_split_det, w - dw - S(4), body_t, w - dw, body_b );
        list_r = w - dw - S(4);
    }
    else ShowWindow( details_wnd, SW_HIDE );
    MoveWindow( list_wnd, list_l, body_t, max( 10, list_r - list_l ), body_b - body_t, TRUE );

    layout_rr();
    InvalidateRect( main_wnd, NULL, FALSE );
}

/* ------------------------------------------------------------------ */
/* hit testing and mouse                                                */
/* ------------------------------------------------------------------ */
static int hit_ribbon( int x, int y )
{
    POINT pt = { x, y };
    int i;

    for (i = 0; i < N_RTABS; i++) if (PtInRect( &tab_rc[i], pt )) return 1000 + i;
    if (PtInRect( &r_collapse, pt )) return 2000;
    for (i = 0; i < n_rr; i++) if (rr[i].id > 0 && PtInRect( &rr[i].rc, pt )) return i;
    if (PtInRect( &r_view_det, pt )) return 3001;
    if (PtInRect( &r_view_large, pt )) return 3002;
    return -1;
}

static int hit_nav( int x, int y )
{
    POINT pt = { x, y };

    if (PtInRect( &r_back, pt )) return 0;
    if (PtInRect( &r_fwd, pt )) return 1;
    if (PtInRect( &r_up, pt )) return 2;
    if (PtInRect( &r_refresh, pt )) return 3;
    return -1;
}

static int hit_crumb( int x, int y )
{
    POINT pt = { x, y };
    int i;

    if (editing_addr) return -1;
    for (i = 0; i < n_crumbs; i++) if (PtInRect( &crumbs[i].rc, pt )) return i;
    return -1;
}

static void stop_addr_edit( BOOL accept )
{
    WCHAR text[MAX_PATH], exp[MAX_PATH];

    if (!editing_addr) return;
    editing_addr = FALSE;
    if (accept)
    {
        GetWindowTextW( addr_edit, text, ARRAY_SIZE(text) );
        ExpandEnvironmentStringsW( text, exp, ARRAY_SIZE(exp) );
        PathUnquoteSpacesW( exp );
        StrTrimW( exp, L" " );
        ShowWindow( addr_edit, SW_HIDE );
        if (!exp[0] || !lstrcmpiW( exp, L"This PC" )) navigate( L"", TRUE );
        else if (GetFileAttributesW( exp ) != INVALID_FILE_ATTRIBUTES && !(GetFileAttributesW( exp ) & FILE_ATTRIBUTE_DIRECTORY))
        {
            WCHAR dir[MAX_PATH];
            lstrcpyW( dir, exp ); PathRemoveFileSpecW( dir );
            ShellExecuteW( main_wnd, NULL, exp, NULL, dir, SW_SHOWNORMAL );
        }
        else navigate( exp, TRUE );
    }
    else ShowWindow( addr_edit, SW_HIDE );
    SetFocus( list_wnd );
    InvalidateRect( main_wnd, &r_navrow, FALSE );
}

static LRESULT CALLBACK addr_subproc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref )
{
    if (msg == WM_KEYDOWN && wp == VK_RETURN) { stop_addr_edit( TRUE ); return 0; }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) { stop_addr_edit( FALSE ); return 0; }
    if (msg == WM_CHAR && (wp == VK_RETURN || wp == VK_ESCAPE)) return 0;
    if (msg == WM_KILLFOCUS) { PostMessageW( main_wnd, WM_FM_ADDRDONE, 0, 0 ); }
    return DefSubclassProc( hwnd, msg, wp, lp );
}

/* ---- search box: earlier searches that match what is typed, shown under the box like Windows Explorer ---- */
static HWND sug_wnd;
static WCHAR sug_items[15][MAX_PATH];
static int sug_n, sug_sel = -1, sug_hot = -1;

static void sug_hide( void )
{
    if (sug_wnd) ShowWindow( sug_wnd, SW_HIDE );
    sug_sel = sug_hot = -1;
}

static void sug_apply( int i )
{
    if (i < 0 || i >= sug_n) return;
    lstrcpynW( filter_text, sug_items[i], ARRAY_SIZE(filter_text) );
    SetWindowTextW( search_edit, filter_text );
    SendMessageW( search_edit, EM_SETSEL, lstrlenW( filter_text ), lstrlenW( filter_text ) );
    sug_hide();
    do_search();
}

static LRESULT CALLBACK sug_proc( HWND h, UINT m, WPARAM wp, LPARAM lp )
{
    int rh = S( 26 );

    switch (m)
    {
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint( h, &ps );
        RECT rc, r;
        int i;
        HBRUSH b = CreateSolidBrush( thm.bg );

        GetClientRect( h, &rc );
        FillRect( dc, &rc, b ); DeleteObject( b );
        SetBkMode( dc, TRANSPARENT );
        SelectObject( dc, font_ui );
        for (i = 0; i < sug_n; i++)
        {
            SetRect( &r, 0, i * rh, rc.right, (i + 1) * rh );
            if (i == sug_sel || i == sug_hot)
            {
                HBRUSH hb = CreateSolidBrush( ui_blend( thm.accent, thm.bg, i == sug_sel ? 78 : 88 ) );
                FillRect( dc, &r, hb ); DeleteObject( hb );
            }
            SetTextColor( dc, thm.text );
            r.left += S( 10 ); r.right -= S( 8 );
            DrawTextW( dc, sug_items[i], -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
        }
        EndPaint( h, &ps );
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        int i = (short)HIWORD( lp ) / rh;

        if (i != sug_hot) { sug_hot = i < sug_n ? i : -1; InvalidateRect( h, NULL, FALSE ); }
        return 0;
    }
    case WM_LBUTTONUP:
        sug_apply( (short)HIWORD( lp ) / rh );
        return 0;
    }
    return DefWindowProcW( h, m, wp, lp );
}

/* what_all: show every earlier search (empty box + arrow down) */
static void sug_update( BOOL what_all )
{
    static WCHAR hist[15][MAX_PATH];
    static BOOL reg;
    WCHAR typed[MAX_PATH];
    UINT n, i;
    RECT er;
    int rh = S( 26 ), w;

    GetWindowTextW( search_edit, typed, ARRAY_SIZE(typed) );
    if (!typed[0] && !what_all) { sug_hide(); return; }
    n = fm_mru_load( L"Search", hist, 15 );
    sug_n = 0;
    for (i = 0; i < n && sug_n < 15; i++)
    {
        if (!hist[i][0] || !lstrcmpiW( hist[i], typed )) continue;
        if (typed[0] && !StrStrIW( hist[i], typed )) continue;
        lstrcpyW( sug_items[sug_n++], hist[i] );
    }
    if (!sug_n) { sug_hide(); return; }
    if (!reg)
    {
        WNDCLASSEXW wc;

        memset( &wc, 0, sizeof(wc) );
        wc.cbSize = sizeof(wc); wc.lpfnWndProc = sug_proc; wc.hInstance = fm_inst;
        wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ); wc.lpszClassName = L"WineFmSuggest";
        RegisterClassExW( &wc );
        reg = TRUE;
    }
    if (!sug_wnd || !IsWindow( sug_wnd ))
        sug_wnd = CreateWindowExW( WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, L"WineFmSuggest", L"", WS_POPUP | WS_BORDER,
                                   0, 0, 10, 10, main_wnd, NULL, fm_inst, NULL );
    if (!sug_wnd) return;
    GetWindowRect( search_edit, &er );
    w = max( er.right - er.left + S( 40 ), S( 260 ) );
    sug_sel = sug_hot = -1;
    SetWindowPos( sug_wnd, HWND_TOPMOST, er.right - w, er.bottom + S( 4 ), w, sug_n * rh + 2, SWP_NOACTIVATE | SWP_SHOWWINDOW );
    InvalidateRect( sug_wnd, NULL, FALSE );
}

static LRESULT CALLBACK search_subproc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref )
{
    BOOL shown = sug_wnd && IsWindowVisible( sug_wnd );

    if (msg == WM_KEYDOWN && (wp == VK_DOWN || wp == VK_UP))
    {
        if (!shown) { sug_update( TRUE ); return 0; }
        sug_sel = wp == VK_DOWN ? (sug_sel + 1) % sug_n : (sug_sel <= 0 ? sug_n - 1 : sug_sel - 1);
        InvalidateRect( sug_wnd, NULL, FALSE );
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == VK_RETURN)
    {
        if (shown && sug_sel >= 0) { sug_apply( sug_sel ); return 0; }
        sug_hide();
        do_search();
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE)
    {
        if (shown) { sug_hide(); return 0; }
        SetWindowTextW( hwnd, L"" );
        if (in_search_results) reload_folder( FALSE );
        SetFocus( list_wnd );
        return 0;
    }
    if (msg == WM_CHAR && (wp == VK_RETURN || wp == VK_ESCAPE)) return 0;
    if (msg == WM_KILLFOCUS) sug_hide();
    if (msg == WM_CHAR || msg == WM_PASTE || msg == WM_CUT || (msg == WM_KEYDOWN && (wp == VK_BACK || wp == VK_DELETE)))
    {
        LRESULT r = DefSubclassProc( hwnd, msg, wp, lp );

        PostMessageW( hwnd, WM_APP + 90, 0, 0 );          /* update after the text has changed */
        return r;
    }
    if (msg == WM_APP + 90) { sug_update( FALSE ); return 0; }
    return DefSubclassProc( hwnd, msg, wp, lp );
}

static void tree_context( HTREEITEM h, int x, int y )
{
    struct tnode *n = tree_node( h );
    HMENU m;
    int cmd;

    if (n && n->sect) { fa_nav_menu( h, x, y ); return; }
    if (!n || n->kind < 2 || n->kind >= 5) return;
    m = CreatePopupMenu();
    AppendMenuW( m, MF_STRING, IDM_OPEN, L"Open" );
    AppendMenuW( m, MF_STRING, IDM_NEWWINDOW, L"Open in new window" );
    if (n->kind == 3) AppendMenuW( m, MF_STRING, IDM_NEW_SHORTCUT + 2000, L"Unpin from Quick access" );
    else AppendMenuW( m, MF_STRING, IDM_PIN, L"Pin to Quick access" );
    cmd = popup_at( m, x, y );
    if (cmd == IDM_OPEN) navigate( n->path, TRUE );
    else if (cmd == IDM_NEWWINDOW) { WCHAR a[MAX_PATH + 16]; wsprintfW( a, L"/n,/root,\"%s\"", n->path ); spawn_self( a ); }
    else if (cmd == IDM_PIN) { pin_add_path( n->path ); fill_quick_access(); }
    else if (cmd == IDM_NEW_SHORTCUT + 2000) { pin_remove_path( n->path ); fill_quick_access(); }
}

/* the extensions found in this folder (and below when sub-folders are on) to filter the search by */
static WCHAR scan_exts[48][24];
static int n_scan_exts, scan_budget;

static void scan_ext_dir( const WCHAR *dir, int depth )
{
    WCHAR pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (depth > 4 || scan_budget <= 0) return;
    path_join( pat, dir, L"*" );
    h = FindFirstFileW( pat, &fd );
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        if (!lstrcmpW( fd.cFileName, L"." ) || !lstrcmpW( fd.cFileName, L".." )) continue;
        scan_budget--;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (search_sub && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            {
                WCHAR sub[MAX_PATH];

                path_join( sub, dir, fd.cFileName );
                scan_ext_dir( sub, depth + 1 );
            }
        }
        else
        {
            const WCHAR *e = PathFindExtensionW( fd.cFileName );
            int k;

            if (e && e[0] && lstrlenW( e ) < 24 && n_scan_exts < 48)
            {
                for (k = 0; k < n_scan_exts; k++) if (!lstrcmpiW( scan_exts[k], e )) break;
                if (k == n_scan_exts) lstrcpyW( scan_exts[n_scan_exts++], e );
            }
        }
    } while (scan_budget > 0 && FindNextFileW( h, &fd ));
    FindClose( h );
}

static void search_ext_menu( void )
{
    HMENU m = CreatePopupMenu();
    POINT pt;
    int i, cmd;

    if (!cur_path[0]) { DestroyMenu( m ); return; }
    n_scan_exts = 0; scan_budget = 6000;
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_WAIT ) );
    scan_ext_dir( cur_path, 0 );
    SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_ARROW ) );
    AppendMenuW( m, MF_STRING | (search_ext[0] ? 0 : MF_CHECKED), 5000, L"All file types" );
    for (i = 0; i < n_scan_exts; i++)
        AppendMenuW( m, MF_STRING | (!lstrcmpiW( search_ext, scan_exts[i] ) ? MF_CHECKED : 0), 5001 + i, scan_exts[i] );
    GetCursorPos( &pt );
    cmd = popup_at( m, pt.x, pt.y );
    if (cmd == 5000) search_ext[0] = 0;
    else if (cmd > 5000 && cmd <= 5000 + n_scan_exts) lstrcpyW( search_ext, scan_exts[cmd - 5001] );
    else return;
    GetWindowTextW( search_edit, filter_text, ARRAY_SIZE(filter_text) );
    if (filter_text[0] || search_ext[0]) do_search();
    else if (in_search_results) reload_folder( FALSE );
}

static void search_hist_menu( void )
{
    static WCHAR hist[15][MAX_PATH];
    HMENU m = CreatePopupMenu();
    POINT pt;
    UINT n = fm_mru_load( L"Search", hist, 15 ), i;
    int cmd;

    for (i = 0; i < n; i++) AppendMenuW( m, MF_STRING, 6001 + i, hist[i] );
    if (!n) AppendMenuW( m, MF_STRING | MF_GRAYED, 6000, L"(no searches yet)" );
    GetCursorPos( &pt );
    cmd = popup_at( m, pt.x, pt.y );
    if (cmd > 6000 && cmd <= 6000 + (int)n)
    {
        lstrcpynW( filter_text, hist[cmd - 6001], ARRAY_SIZE(filter_text) );
        SetWindowTextW( search_edit, filter_text );
        do_search();
    }
}

static void list_item_text( NMLVDISPINFOW *di )
{
    int row = di->item.iItem, idx;
    struct item *it;
    static WCHAR buf[MAX_PATH];
    static UINT tile_cols[2] = { 1, 2 };

    if (row < 0 || row >= n_order) return;
    idx = order[row];
    it = &items[idx];

    if (di->item.mask & LVIF_IMAGE) di->item.iImage = item_icon( idx );
    if (di->item.mask & LVIF_COLUMNS)
    {
        static UINT pc_cols1[1] = { 2 };

        if (!cur_path[0] && !in_search_results) { di->item.cColumns = 1; di->item.puColumns = pc_cols1; }
        else { di->item.cColumns = 2; di->item.puColumns = tile_cols; }
    }
    if (di->item.mask & LVIF_TEXT)
    {
        buf[0] = 0;
        if (cur_path[0] || in_search_results)
        {
            switch (di->item.iSubItem)
            {
            case 0: display_name( it, buf, ARRAY_SIZE(buf) ); break;
            case 1: fmt_time( &it->mtime, buf, ARRAY_SIZE(buf) ); break;
            case 2: lstrcpyW( buf, it->label ); break;
            case 3: if (!(it->attr & FILE_ATTRIBUTE_DIRECTORY)) { ULONGLONG kb = (it->size + 1023) / 1024; wsprintfW( buf, L"%u KB", (UINT)kb ); if (kb >= 10 * 1024 * 1024) wsprintfW( buf, L"%u GB", (UINT)(kb >> 20) ); } break;
            }
            if (view_mode == FMV_TILES && di->item.iSubItem == 2) {}
        }
        else
        {
            switch (di->item.iSubItem)
            {
            case 0: lstrcpyW( buf, it->label ); break;
            case 1: lstrcpyW( buf, it->size == 1 ? L"System folder" : L"Drive" ); break;
            case 2:
                if (SendMessageW( list_wnd, LVM_GETVIEW, 0, 0 ) == LV_VIEW_TILE)
                {
                    if (it->total)
                    {
                        WCHAR a[40], b[40];

                        fmt_size_nice( it->free_bytes, a ); fmt_size_nice( it->total, b );
                        wsprintfW( buf, L"%s free of %s", a, b );
                    }
                }
                else if (it->total) fmt_size_nice( it->total, buf );
                break;
            case 3: if (it->total) fmt_size_nice( it->free_bytes, buf ); break;
            }
        }
        di->item.pszText = buf;
    }
}

static void list_end_edit( NMLVDISPINFOW *di, LRESULT *res )
{
    WCHAR oldp[MAX_PATH], newname[MAX_PATH], newp[MAX_PATH];
    int row = di->item.iItem, idx;

    *res = FALSE;
    if (!di->item.pszText || row < 0 || row >= n_order || !cur_path[0]) return;
    idx = order[row];
    lstrcpynW( newname, di->item.pszText, MAX_PATH );
    StrTrimW( newname, L" " );
    if (!newname[0] || wcspbrk( newname, L"\\/:*?\"<>|" ))
    {
        MessageBoxW( main_wnd, L"A file name can't contain any of the following characters:\n\\ / : * ? \" < > |", L"Rename", MB_OK | MB_ICONWARNING );
        return;
    }
    /* extension hidden: keep the real one */
    if (!show_ext && !(items[idx].attr & FILE_ATTRIBUTE_DIRECTORY))
    {
        const WCHAR *ext = PathFindExtensionW( items[idx].name );
        if (ext && *ext && lstrlenW( newname ) + lstrlenW( ext ) < MAX_PATH) lstrcatW( newname, ext );
    }
    if (!lstrcmpW( newname, items[idx].name )) return;
    path_join( oldp, cur_path, items[idx].name );
    path_join( newp, cur_path, newname );
    if (!MoveFileW( oldp, newp ))
    {
        report_failure( L"Renaming", GetLastError() );
        return;
    }
    undo_rename( newp, oldp );
    lstrcpynW( items[idx].name, newname, MAX_PATH );
    items[idx].icon = -1;
    type_text( &items[idx] );
    lstrcpyW( pending_select, newname );
    PostMessageW( main_wnd, WM_TIMER, TIMER_RELOAD, 0 );
}

static LRESULT on_notify( NMHDR *nh )
{
    if (nh->hwndFrom == list_wnd)
    {
        switch (nh->code)
        {
        case LVN_GETDISPINFOW: list_item_text( (NMLVDISPINFOW *)nh ); return 0;
        case LVN_ITEMCHANGED:
        {
            NMLISTVIEW *nm = (NMLISTVIEW *)nh;
            if (nm->uChanged & LVIF_STATE) update_selection_info();
            return 0;
        }
        case NM_CLICK:
        {
            NMITEMACTIVATE *ia = (NMITEMACTIVATE *)nh;

            /* "+ New backup / + New rule" and "History" at the top of the backup lists open with one click */
            if (ia->iItem >= 0 && ia->iItem < n_order && fa_view_ext[0] && !in_search_results && !lstrcmpiW( cur_path, fa_view_dir ) &&
                fa_head_rank( &items[order[ia->iItem]] ) < 2)
                open_item( ia->iItem );
            return 0;
        }
        case NM_DBLCLK:
        {
            NMITEMACTIVATE *ia = (NMITEMACTIVATE *)nh;
            if (ia->iItem >= 0 && fa_head_rank( &items[order[ia->iItem]] ) < 2 && fa_view_ext[0] && !lstrcmpiW( cur_path, fa_view_dir )) return 0;
            if (ia->iItem >= 0) open_item( ia->iItem );
            else if (cur_path[0] && fm_dblclick_up) go_up();
            return 0;
        }
        case LVN_COLUMNCLICK:
        {
            NMLISTVIEW *nm = (NMLISTVIEW *)nh;
            static const int map[4] = { SORT_NAME, SORT_DATE, SORT_TYPE, SORT_SIZE };
            int col = (cur_path[0] || in_search_results) ? map[nm->iSubItem & 3] : SORT_NAME;
            if (col == sort_col) apply_sort( -1, !sort_desc ); else apply_sort( col, 0 );
            return 0;
        }
        case NM_CUSTOMDRAW:
        {
            NMLVCUSTOMDRAW *cd = (NMLVCUSTOMDRAW *)nh;

            if (!cur_path[0] && !in_search_results)
            {
                /* This PC: every tile is painted here (icon, name, free-space bar, text) like Windows 10 */
                if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
                if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT)
                {
                    int row = (int)cd->nmcd.dwItemSpec, iw = 32, ih = 32, tx, ty;
                    HDC dc = cd->nmcd.hdc;
                    RECT rc, bar, fill, tr;
                    struct item *di;
                    WCHAR name[260], sub[100];
                    LVITEMW lv;
                    UINT stt;
                    POINT mp;
                    BOOL sel, hot;

                    if (row < 0 || row >= n_order) return CDRF_DODEFAULT;
                    di = &items[order[row]];
                    rc.left = LVIR_BOUNDS;
                    SendMessageW( list_wnd, LVM_GETITEMRECT, row, (LPARAM)&rc );
                    stt = (UINT)SendMessageW( list_wnd, LVM_GETITEMSTATE, row, LVIS_SELECTED | LVIS_FOCUSED );
                    sel = (stt & LVIS_SELECTED) != 0;
                    mp.x = mp.y = 0;
                    hot = FALSE;
                    name[0] = sub[0] = 0;
                    memset( &lv, 0, sizeof(lv) );
                    lv.iSubItem = 0; lv.pszText = name; lv.cchTextMax = ARRAY_SIZE(name);
                    SendMessageW( list_wnd, LVM_GETITEMTEXTW, row, (LPARAM)&lv );
                    lv.iSubItem = 2; lv.pszText = sub; lv.cchTextMax = ARRAY_SIZE(sub);
                    SendMessageW( list_wnd, LVM_GETITEMTEXTW, row, (LPARAM)&lv );
                    InflateRect( &rc, -S( 2 ), -S( 2 ) );
                    if (sel || hot)
                    {
                        COLORREF f = sel ? ui_blend( thm.accent, thm.bg, 78 ) : ui_blend( thm.accent, thm.bg, 90 );
                        HBRUSH fb = CreateSolidBrush( f ), eb = CreateSolidBrush( sel ? thm.accent : ui_blend( thm.accent, thm.bg, 55 ) );

                        FillRect( dc, &rc, fb );
                        FrameRect( dc, &rc, eb );
                        DeleteObject( fb ); DeleteObject( eb );
                    }
                    else { HBRUSH bb = CreateSolidBrush( thm.bg ); FillRect( dc, &rc, bb ); DeleteObject( bb ); }
                    if (img_large) ImageList_GetIconSize( img_large, &iw, &ih );
                    tx = rc.left + S( 8 ) + iw + S( 10 );
                    if (img_large && cd->nmcd.dwItemSpec < (DWORD_PTR)n_order)
                    {
                        int ii = item_icon( order[row] );

                        if (ii >= 0) ImageList_Draw( img_large, ii, dc, rc.left + S( 8 ), rc.top + (rc.bottom - rc.top - ih) / 2, ILD_TRANSPARENT );
                    }
                    SetBkMode( dc, TRANSPARENT );
                    SelectObject( dc, font_ui );
                    SetTextColor( dc, thm.text );
                    if (di->total)
                    {
                        BOOL dark = (GetRValue( thm.bg ) + GetGValue( thm.bg ) + GetBValue( thm.bg )) < 384;
                        ULONGLONG used = di->total - di->free_bytes;
                        HBRUSH tr_b = CreateSolidBrush( dark ? RGB(70,70,70) : RGB(218,218,218) );
                        HBRUSH fb = CreateSolidBrush( used * 100 / di->total >= 90 ? RGB(218,38,38) : RGB(38,160,218) );

                        ty = rc.top + S( 8 );
                        SetRect( &tr, tx, ty, rc.right - S( 8 ), ty + S( 18 ) );
                        DrawTextW( dc, name, -1, &tr, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
                        bar.left = tx; bar.right = rc.right - S( 10 ); bar.top = ty + S( 21 ); bar.bottom = bar.top + S( 12 );
                        if (bar.right > bar.left + S( 10 ))
                        {
                            fill = bar;
                            fill.right = bar.left + (int)((ULONGLONG)(bar.right - bar.left) * used / di->total);
                            FillRect( dc, &bar, tr_b );
                            FillRect( dc, &fill, fb );
                        }
                        SetTextColor( dc, thm.gray );
                        SetRect( &tr, tx, bar.bottom + S( 3 ), rc.right - S( 8 ), bar.bottom + S( 21 ) );
                        DrawTextW( dc, sub, -1, &tr, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
                        DeleteObject( tr_b ); DeleteObject( fb );
                    }
                    else
                    {
                        SetRect( &tr, tx, rc.top, rc.right - S( 8 ), rc.bottom );
                        DrawTextW( dc, name, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX );
                    }
                    return CDRF_SKIPDEFAULT;
                }
                return CDRF_DODEFAULT;
            }
            if (!zebra) return CDRF_DODEFAULT;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT)
            {
                if (cd->nmcd.dwItemSpec & 1) cd->clrTextBk = thm.zebra;
                return CDRF_NEWFONT;
            }
            return CDRF_DODEFAULT;
        }
        case LVN_ODFINDITEMW:
        {
            NMLVFINDITEMW *fi = (NMLVFINDITEMW *)nh;
            int k, n = n_order, start = fi->iStart;

            if (!(fi->lvfi.flags & LVFI_STRING) || !fi->lvfi.psz || n <= 0) return -1;
            for (k = 0; k < n; k++)
            {
                int row = (start + 1 + k) % n;
                WCHAR nm[MAX_PATH];

                display_name( &items[order[row]], nm, ARRAY_SIZE(nm) );
                if (!StrCmpNIW( nm, fi->lvfi.psz, lstrlenW( fi->lvfi.psz ) )) return row;
            }
            return -1;
        }
        case LVN_BEGINDRAG:
        {
            NMLISTVIEW *nl = (NMLISTVIEW *)nh;

            if (!fm_drag_on) return 0;
            /* like other file managers: dragging an unselected item selects it first */
            if (nl->iItem >= 0 && !(SendMessageW( list_wnd, LVM_GETITEMSTATE, (WPARAM)nl->iItem, LVIS_SELECTED ) & LVIS_SELECTED))
            {
                { LVITEMW _li; memset( &_li, 0, sizeof(_li) ); _li.state = 0; _li.stateMask = LVIS_SELECTED; SendMessageW( list_wnd, LVM_SETITEMSTATE, (WPARAM)(-1), (LPARAM)&_li ); }
                { LVITEMW _li; memset( &_li, 0, sizeof(_li) ); _li.state = LVIS_SELECTED | LVIS_FOCUSED; _li.stateMask = LVIS_SELECTED | LVIS_FOCUSED; SendMessageW( list_wnd, LVM_SETITEMSTATE, (WPARAM)(nl->iItem), (LPARAM)&_li ); }
                update_selection_info();
            }
            if (cur_path[0] && !in_search_results && sel_count > 0 && !dnd_active)
            {
                dnd_active = TRUE; dnd_valid = FALSE; dnd_target[0] = 0;
                SetCapture( main_wnd );
            }
            return 0;
        }
        case LVN_KEYDOWN:
            if (handle_list_key( ((NMLVKEYDOWN *)nh)->wVKey )) return 1;
            return 0;
        case LVN_BEGINLABELEDITW:
            return !cur_path[0] || in_search_results;
        case LVN_ENDLABELEDITW:
        {
            LRESULT res = FALSE;
            list_end_edit( (NMLVDISPINFOW *)nh, &res );
            return res;
        }
        case NM_RCLICK:
        {
            POINT pt;
            LVHITTESTINFO hi;

            GetCursorPos( &pt );
            hi.pt = pt;
            ScreenToClient( list_wnd, &hi.pt );
            SendMessageW( list_wnd, LVM_HITTEST, 0, (LPARAM)&hi );
            if (hi.iItem >= 0)
            {
                if (!((UINT)SendMessageW( list_wnd, LVM_GETITEMSTATE, hi.iItem, LVIS_SELECTED ) & LVIS_SELECTED))
                {
                    SendMessageW( list_wnd, LVM_SETITEMSTATE, -1, (LPARAM)&(LVITEMW){ .stateMask = LVIS_SELECTED } );
                    SendMessageW( list_wnd, LVM_SETITEMSTATE, hi.iItem, (LPARAM)&(LVITEMW){ .stateMask = LVIS_SELECTED | LVIS_FOCUSED, .state = LVIS_SELECTED | LVIS_FOCUSED } );
                }
                update_selection_info();
                context_menu( TRUE, pt.x, pt.y );
            }
            else
            {
                SendMessageW( list_wnd, LVM_SETITEMSTATE, -1, (LPARAM)&(LVITEMW){ .stateMask = LVIS_SELECTED } );
                context_menu( FALSE, pt.x, pt.y );
            }
            return 0;
        }
        }
    }
    else if (nh->hwndFrom == tree_wnd)
    {
        switch (nh->code)
        {
        case TVN_ITEMEXPANDINGW:
        {
            NMTREEVIEWW *nm = (NMTREEVIEWW *)nh;
            if (nm->action == TVE_EXPAND && !tree_populated( nm->itemNew.hItem ))
            {
                struct tnode *n = tree_node( nm->itemNew.hItem );
                if (n && n->kind >= 2) fill_subfolders( nm->itemNew.hItem );
            }
            return FALSE;
        }
        case TVN_SELCHANGEDW:
        {
            NMTREEVIEWW *nm = (NMTREEVIEWW *)nh;
            struct tnode *n = tree_node( nm->itemNew.hItem );
            if (!tree_syncing && n)
            {
                if (n->kind == 1) navigate( L"", TRUE );
                else if (n->kind == 5) { int cmd = StrToIntW( n->path ); if (cmd) fa_nav_open( cmd ); }
                else if (n->kind == 6)       /* a Wine program: its folder opens in the list, double-click runs it */
                {
                    WCHAR tg[MAX_PATH];

                    lnk_target( n->path, tg, ARRAY_SIZE(tg) );
                    if (tg[0] && GetFileAttributesW( tg ) != INVALID_FILE_ATTRIBUTES) { PathRemoveFileSpecW( tg ); if (tg[0]) navigate( tg, TRUE ); }
                }
                else if (n->kind >= 2) navigate( n->path, TRUE );
            }
            return 0;
        }
        case NM_CLICK:
        {
            POINT pt;
            TVHITTESTINFO hi;

            GetCursorPos( &pt );
            hi.pt = pt;
            ScreenToClient( tree_wnd, &hi.pt );
            if (SendMessageW( tree_wnd, TVM_HITTEST, 0, (LPARAM)&hi ) && hi.hItem && (hi.flags & (TVHT_ONITEMLABEL | TVHT_ONITEMICON)) &&
                hi.hItem == (HTREEITEM)SendMessageW( tree_wnd, TVM_GETNEXTITEM, TVGN_CARET, 0 ))
            {
                struct tnode *cn = tree_node( hi.hItem );

                /* clicking the folder / drive that is already selected opens its top directory again */
                if (cn && (cn->kind == 2 || cn->kind == 3) && lstrcmpiW( cn->path, cur_path )) navigate( cn->path, TRUE );
                else if (cn && cn->kind == 1 && cur_path[0]) navigate( L"", TRUE );
            }
            return 0;
        }
        case NM_DBLCLK:
        {
            POINT pt;
            TVHITTESTINFO hi;

            GetCursorPos( &pt );
            hi.pt = pt;
            ScreenToClient( tree_wnd, &hi.pt );
            if (SendMessageW( tree_wnd, TVM_HITTEST, 0, (LPARAM)&hi ) && hi.hItem)
            {
                struct tnode *dn = tree_node( hi.hItem );

                if (dn && dn->kind == 6) { ShellExecuteW( main_wnd, L"open", dn->path, NULL, NULL, SW_SHOWNORMAL ); return TRUE; }
                SendMessageW( tree_wnd, TVM_SELECTITEM, TVGN_CARET, (LPARAM)hi.hItem );
                SendMessageW( tree_wnd, TVM_EXPAND, TVE_TOGGLE, (LPARAM)hi.hItem );
            }
            return TRUE;   /* we handled it; suppress the default toggle so it does not flip twice */
        }
        case TVN_DELETEITEMW:
            free( (void *)((NMTREEVIEWW *)nh)->itemOld.lParam );
            return 0;
        case NM_RCLICK:
        {
            POINT pt;
            TVHITTESTINFO hi;

            GetCursorPos( &pt );
            hi.pt = pt;
            ScreenToClient( tree_wnd, &hi.pt );
            if (SendMessageW( tree_wnd, TVM_HITTEST, 0, (LPARAM)&hi ) && hi.hItem) tree_context( hi.hItem, pt.x, pt.y );
            return 0;
        }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* main window                                                          */
/* ------------------------------------------------------------------ */
static WCHAR stamp_path[MAX_PATH];
static FILETIME stamp_ft;
static BOOL tracking;

static void check_folder_changed( void )
{
    WIN32_FILE_ATTRIBUTE_DATA d;

    if (!cur_path[0] || in_search_results || editing_addr) return;
    if (SendMessageW( list_wnd, LVM_GETEDITCONTROL, 0, 0 )) return;      /* a rename is in progress */
    if (!GetFileAttributesExW( cur_path, GetFileExInfoStandard, &d )) return;
    if (!lstrcmpiW( stamp_path, cur_path ))
    {
        if (CompareFileTime( &stamp_ft, &d.ftLastWriteTime ))
        {
            stamp_ft = d.ftLastWriteTime;
            reload_folder( TRUE );
        }
    }
    else { lstrcpyW( stamp_path, cur_path ); stamp_ft = d.ftLastWriteTime; }
}

static void create_children( HWND hwnd )
{
    SHFILEINFOW sfi;
    DWORD_PTR r;

    font_ui = ui_create_font( S(13), FW_NORMAL );
    font_small = ui_create_font( S(12), FW_NORMAL );
    font_bold = ui_create_font( S(14), FW_SEMIBOLD );

    memset( &sfi, 0, sizeof(sfi) );
    r = SHGetFileInfoW( L"C:\\", FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES );
    img_small = (HIMAGELIST)r;
    memset( &sfi, 0, sizeof(sfi) );
    r = SHGetFileInfoW( L"C:\\", FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_LARGEICON | SHGFI_USEFILEATTRIBUTES );
    img_large = (HIMAGELIST)r;
    if (!img_large) img_large = img_small;      /* never leave icon views without an image list */

    tree_wnd = CreateWindowExW( 0, WC_TREEVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASBUTTONS | TVS_SHOWSELALWAYS |
                                TVS_FULLROWSELECT | TVS_NOHSCROLL | TVS_INFOTIP, 0, 0, 10, 10, hwnd, (HMENU)ID_TREE, fm_inst, NULL );
    list_wnd = CreateWindowExW( 0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA |
                                LVS_SHAREIMAGELISTS | LVS_EDITLABELS | LVS_SHOWSELALWAYS | LVS_ALIGNTOP, 0, 0, 10, 10,
                                hwnd, (HMENU)ID_LIST, fm_inst, NULL );
    details_wnd = CreateWindowExW( 0, L"ExplorerFMDetails", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, NULL, fm_inst, NULL );
    addr_edit = CreateWindowExW( 0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd, (HMENU)ID_ADDR, fm_inst, NULL );
    search_edit = CreateWindowExW( 0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd, (HMENU)ID_SEARCH, fm_inst, NULL );

    SendMessageW( tree_wnd, WM_SETFONT, (WPARAM)font_ui, TRUE );
    SendMessageW( list_wnd, WM_SETFONT, (WPARAM)font_ui, TRUE );
    SendMessageW( addr_edit, WM_SETFONT, (WPARAM)font_ui, TRUE );
    SendMessageW( search_edit, WM_SETFONT, (WPARAM)font_ui, TRUE );
    SendMessageW( tree_wnd, TVM_SETIMAGELIST, TVSIL_NORMAL, (LPARAM)img_small );
    SendMessageW( tree_wnd, TVM_SETITEMHEIGHT, S(22), 0 );
    SendMessageW( tree_wnd, TVM_SETINDENT, S(14), 0 );
    SendMessageW( list_wnd, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)img_small );
    SendMessageW( list_wnd, LVM_SETIMAGELIST, LVSIL_NORMAL, (LPARAM)img_large );
    SendMessageW( list_wnd, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                  LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP | LVS_EX_HEADERDRAGDROP );
    SetWindowSubclass( addr_edit, addr_subproc, 1, 0 );
    SetWindowSubclass( search_edit, search_subproc, 1, 0 );
    SHAutoComplete( addr_edit, SHACF_FILESYS_DIRS | SHACF_USETAB );          /* folder names while typing a path */

    init_tree();
    set_columns();
    apply_view();
    apply_theme_controls();
    SetTimer( hwnd, TIMER_STATUS, 2000, NULL );
}

static void save_window_rect( HWND hwnd )
{
    WINDOWPLACEMENT wp;

    memset( &wp, 0, sizeof(wp) );
    wp.length = sizeof(wp);
    if (!GetWindowPlacement( hwnd, &wp )) return;
    reg_set( L"WinLeft", wp.rcNormalPosition.left );
    reg_set( L"WinTop", wp.rcNormalPosition.top );
    reg_set( L"WinWidth", wp.rcNormalPosition.right - wp.rcNormalPosition.left );
    reg_set( L"WinHeight", wp.rcNormalPosition.bottom - wp.rcNormalPosition.top );
    reg_set( L"WinMaximized", wp.showCmd == SW_SHOWMAXIMIZED );
}

static void run_ribbon_button( int i, int y_click )
{
    const struct rrect *r = &rr[i];
    POINT pt = { r->rc.left, r->rc.bottom };

    if (r->id <= 0 || !cmd_enabled( r->id )) return;
    ClientToScreen( main_wnd, &pt );
    switch (r->id)
    {
    case IDM_NEWITEM: show_new_menu( pt.x, pt.y ); return;
    case IDM_SORT: show_sort_menu( pt.x, pt.y ); return;
    case IDM_DELETE:
        if (r->drop && y_click > r->rc.top + (r->rc.bottom - r->rc.top) * 65 / 100) { show_delete_menu( pt.x, pt.y ); return; }
        break;
    }
    do_command( r->id );
}

static void set_hot( int rrh, int nav, int crumb )
{
    if (rrh != hot_rr || nav != hot_nav || crumb != hot_crumb)
    {
        hot_rr = rrh; hot_nav = nav; hot_crumb = crumb;
        InvalidateRect( main_wnd, NULL, FALSE );
    }
}

static LRESULT CALLBACK main_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    LRESULT res;

    if (msg == WM_MEASUREITEM || msg == WM_DRAWITEM)
        if (ui_menu_handle( msg, lp, &res )) return res;

    switch (msg)
    {
    case WM_FM_JOBDONE:
        xf_finished( (struct xjob *)lp );
        return 0;
    case WM_FM_JOBASK:
    {
        struct xf_askcall *c = (struct xf_askcall *)lp;

        c->result = xf_ask_conflict( c->x, c->src, c->dst, c->remaining );
        return 0;
    }
    case WM_CREATE:
        main_wnd = hwnd;
        create_children( hwnd );
        return 0;

    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) relayout();
        return 0;

    case WM_GETMINMAXINFO:
        ((MINMAXINFO *)lp)->ptMinTrackSize.x = S(640);
        ((MINMAXINFO *)lp)->ptMinTrackSize.y = S(400);
        return 0;

    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint_main( hwnd ); return 0;

    case WM_SETFOCUS: SetFocus( list_wnd ); return 0;

    case WM_COMMAND:
        if (LOWORD( wp ) == ID_SEARCH && HIWORD( wp ) == EN_CHANGE)
        {
            GetWindowTextW( search_edit, filter_text, ARRAY_SIZE(filter_text) );
            if (!in_search_results) SetTimer( hwnd, TIMER_RELOAD, 120, NULL );
            else if (!filter_text[0]) reload_folder( FALSE );
        }
        return 0;

    case WM_NOTIFY: return on_notify( (NMHDR *)lp );

    case WM_FM_ADDRDONE:
        if (editing_addr && GetFocus() != addr_edit) stop_addr_edit( FALSE );
        return 0;

    case WM_TIMER:
        if (wp == TIMER_RELOAD)
        {
            KillTimer( hwnd, TIMER_RELOAD );
            if (pending_select[0]) { WCHAR n[MAX_PATH]; lstrcpyW( n, pending_select ); pending_select[0] = 0; reload_folder( TRUE ); select_by_name( n ); }
            else if (!in_search_results) rebuild_order();
        }
        else if (wp == TIMER_STATUS) check_folder_changed();
        return 0;

    case WM_MOUSEMOVE:
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp );

        if (!tracking)
        {
            TRACKMOUSEEVENT te = { sizeof(te), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent( &te );
            tracking = TRUE;
        }
        if (dnd_active)
        {
            POINT sp = { x, y };

            ClientToScreen( hwnd, &sp );
            {
                HWND under = WindowFromPoint( sp );

                if (!under || GetAncestor( under, GA_ROOT ) != main_wnd) { dnd_ole_start(); return 0; }
            }
            dnd_update( sp );
            SetCursor( LoadCursorW( NULL, (LPCWSTR)(dnd_valid ? IDC_HAND : IDC_NO) ) );
            return 0;
        }
        if (dragging_split)
        {
            int dx = x - drag_x0;

            if (drag_which == 1) nav_w = max( S(120), min( S(500), drag_w0 + dx ) );
            else details_w = max( S(160), min( S(600), drag_w0 - dx ) );
            relayout();
            return 0;
        }
        set_hot( hit_ribbon( x, y ), hit_nav( x, y ), hit_crumb( x, y ) );
        {
            BOOL cl;
            int ht = hit_tab( x, y, &cl );

            if (ht != hot_tab) { hot_tab = ht; InvalidateRect( hwnd, &r_tabbar, FALSE ); }
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        tracking = FALSE;
        if (hot_tab != -1) { hot_tab = -1; InvalidateRect( hwnd, &r_tabbar, FALSE ); }
        set_hot( -1, -1, -1 );
        return 0;

    case WM_CAPTURECHANGED:
        if (dnd_active && (HWND)lp != hwnd) { dnd_active = FALSE; dnd_valid = FALSE; dnd_clear_hilite(); }
        return 0;

    case WM_SETCURSOR:
    {
        POINT pt;

        if (dnd_active) { SetCursor( LoadCursorW( NULL, (LPCWSTR)(dnd_valid ? IDC_HAND : IDC_NO) ) ); return TRUE; }

        GetCursorPos( &pt );
        ScreenToClient( hwnd, &pt );
        if ((LOWORD( lp ) == HTCLIENT) && (PtInRect( &r_split_nav, pt ) || PtInRect( &r_split_det, pt )))
        {
            SetCursor( LoadCursorW( NULL, (LPCWSTR)IDC_SIZEWE ) );
            return TRUE;
        }
        break;
    }

    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp ), h;
        POINT pt = { x, y };

        if (editing_addr && !PtInRect( &r_addr, pt )) stop_addr_edit( FALSE );
        if (PtInRect( &r_split_nav, pt ) || PtInRect( &r_split_det, pt ))
        {
            dragging_split = TRUE;
            drag_which = PtInRect( &r_split_nav, pt ) ? 1 : 2;
            drag_x0 = x;
            drag_w0 = drag_which == 1 ? nav_w : details_w;
            SetCapture( hwnd );
            return 0;
        }
        h = hit_ribbon( x, y );
        if (h >= 1000 && h < 1000 + N_RTABS)
        {
            {
                if (msg == WM_LBUTTONDBLCLK) ribbon_collapsed = !ribbon_collapsed;
                else if (ribbon_collapsed) ribbon_collapsed = FALSE;
                cur_tab = h - 1000;
                save_prefs();
                relayout();
            }
            return 0;
        }
        if (h == 2000) { do_command( IDM_RIBBON_TOGGLE ); return 0; }
        if (h == 3001) { set_view( FMV_DETAILS ); return 0; }
        if (h == 3002) { set_view( FMV_LARGE ); return 0; }
        if (h >= 0 && h < MAX_RR) { press_rr = h; SetCapture( hwnd ); InvalidateRect( hwnd, NULL, FALSE ); return 0; }
        {
            BOOL cl;
            int ht = hit_tab( x, y, &cl );

            if (ht == 1000) { tab_new( cur_path ); save_session(); return 0; }
            if (ht >= 0) { if (cl) tab_close( ht ); else tab_switch( ht ); save_session(); return 0; }
        }
        if (hit_nav( x, y ) >= 0) { press_rr = 5000 + hit_nav( x, y ); SetCapture( hwnd ); return 0; }
        if ((h = hit_crumb( x, y )) >= 0) { navigate( crumbs[h].path, TRUE ); return 0; }
        if (PtInRect( &r_addr, pt )) { do_command( IDM_FOCUS_ADDRESS ); return 0; }
        return 0;
    }

    case WM_LBUTTONUP:
    {
        int x = (short)LOWORD( lp ), y = (short)HIWORD( lp );

        if (dnd_active) { dnd_finish( TRUE ); return 0; }
        if (dragging_split) { dragging_split = FALSE; ReleaseCapture(); save_prefs(); return 0; }
        if (press_rr >= 0)
        {
            int p = press_rr;

            press_rr = -1;
            ReleaseCapture();
            if (p >= 5000)
            {
                if (hit_nav( x, y ) == p - 5000)
                    switch (p - 5000)
                    {
                    case 0: go_back(); break;
                    case 1: go_forward(); break;
                    case 2: go_up(); break;
                    case 3: reload_folder( TRUE ); break;
                    }
            }
            else if (hit_ribbon( x, y ) == p) run_ribbon_button( p, y );
            InvalidateRect( hwnd, NULL, FALSE );
        }
        return 0;
    }

    case WM_MBUTTONDOWN:
    {
        BOOL cl;
        int ht = hit_tab( (short)LOWORD( lp ), (short)HIWORD( lp ), &cl );

        if (ht >= 0 && ht < 1000) { tab_close( ht ); save_session(); }
        return 0;
    }

    case WM_RBUTTONUP:
    {
        POINT pt = { (short)LOWORD( lp ), (short)HIWORD( lp ) }, sp = pt;

        ClientToScreen( hwnd, &sp );
        if (PtInRect( &r_back, pt )) history_menu( TRUE, sp.x, sp.y );
        else if (PtInRect( &r_fwd, pt )) history_menu( FALSE, sp.x, sp.y );
        return 0;
    }

    case WM_CTLCOLOREDIT:
        if ((HWND)lp == addr_edit || (HWND)lp == search_edit)
        {
            if (!edit_brush) edit_brush = CreateSolidBrush( thm.bg );
            SetTextColor( (HDC)wp, thm.text );
            SetBkColor( (HDC)wp, thm.bg );
            return (LRESULT)edit_brush;
        }
        break;

    case WM_MOUSEWHEEL:
        SendMessageW( list_wnd, msg, wp, lp );
        return 0;

    case WM_CLOSE:
        save_prefs();
        save_session();
        save_window_rect( hwnd );
        DestroyWindow( hwnd );
        return 0;

    case WM_DESTROY:
        if (ac_search) { IAutoComplete2_Enable( ac_search, FALSE ); IAutoComplete2_Release( ac_search ); ac_search = NULL; }
        KillTimer( hwnd, TIMER_STATUS );
        free_items();
        PostQuitMessage( 0 );
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

static BOOL pretranslate( MSG *m )
{
    WCHAR cls[16];

    if (m->message == WM_MOUSEWHEEL && m->hwnd == list_wnd && GetKeyState( VK_CONTROL ) < 0)
    {
        zoom_step( (short)HIWORD( m->wParam ) > 0 ? 1 : -1 );
        return TRUE;
    }
    if (m->message != WM_KEYDOWN && m->message != WM_SYSKEYDOWN) return FALSE;
    if (m->hwnd != main_wnd && !IsChild( main_wnd, m->hwnd )) return FALSE;
    if (GetClassNameW( m->hwnd, cls, ARRAY_SIZE(cls) ) && !lstrcmpiW( cls, L"Edit" ) && m->hwnd != addr_edit && m->hwnd != search_edit)
        return FALSE;                                    /* a file name is being edited */
    return handle_key( (UINT)m->wParam );
}

/* returns FALSE when the window could not be created (the caller falls back to another window) */
/* writes what was running into %TEMP%\\explorer_crash.log when the file explorer crashes */
static LONG WINAPI fm_crash_filter( EXCEPTION_POINTERS *ep )
{
    WCHAR path[MAX_PATH];
    char line[256];
    HANDLE f;
    DWORD n;
    void *stack[40];
    USHORT i, cnt;

    GetTempPathW( MAX_PATH, path );
    lstrcatW( path, L"explorer_crash.log" );
    f = CreateFileW( path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL );
    if (f != INVALID_HANDLE_VALUE)
    {
        SYSTEMTIME st;
        HMODULE mod = NULL;
        WCHAR mn[MAX_PATH];

        GetLocalTime( &st );
        n = wsprintfA( line, "---- %04d-%02d-%02d %02d:%02d:%02d  code %08lx at %p  cur_path:\r\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                       ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress );
        WriteFile( f, line, n, &n, NULL );
        WideCharToMultiByte( CP_UTF8, 0, cur_path, -1, line, sizeof(line), NULL, NULL );
        WriteFile( f, line, lstrlenA( line ), &n, NULL );
        WriteFile( f, "\r\n", 2, &n, NULL );
        cnt = CaptureStackBackTrace( 0, ARRAY_SIZE(stack), stack, NULL );
        for (i = 0; i < cnt; i++)
        {
            mn[0] = 0;
            mod = NULL;
            GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)stack[i], &mod );
            if (mod) GetModuleFileNameW( mod, mn, ARRAY_SIZE(mn) );
            WideCharToMultiByte( CP_UTF8, 0, PathFindFileNameW( mn ), -1, line + 64, 128, NULL, NULL );
            n = wsprintfA( line, "  #%u %p  (%s + 0x%lx)\r\n", i, stack[i], line + 64, (unsigned long)((char *)stack[i] - (char *)mod) );
            WriteFile( f, line, n, &n, NULL );
        }
        CloseHandle( f );
    }
    MessageBoxW( NULL, L"File Explorer crashed. A report was saved to explorer_crash.log in the temp folder (please send it).", L"File Explorer", MB_OK | MB_ICONERROR );
    return EXCEPTION_EXECUTE_HANDLER;
}

/* the window icon: the one chosen in Options > Icons, else a drawn folder icon */
static void fm_apply_app_icon( void )
{
    WCHAR src[MAX_PATH];
    HICON ico_l = NULL, ico_s = NULL;

    if (ui_icon_override_get( L"@fmapp", src, ARRAY_SIZE(src) ))
    {
        ico_l = icon_from_source( src, 32 );
        ico_s = icon_from_source( src, 16 );
    }
    if (!ico_l) ico_l = fa_make_icon( FAI_FOLDER, 32 );
    if (!ico_s) ico_s = fa_make_icon( FAI_FOLDER, 16 );
    if (ico_l) SendMessageW( main_wnd, WM_SETICON, ICON_BIG, (LPARAM)ico_l );
    if (ico_s) SendMessageW( main_wnd, WM_SETICON, ICON_SMALL, (LPARAM)ico_s );
}

static BOOL fm_native_run( HINSTANCE inst, const WCHAR *root, const WCHAR *select )
{
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_TREEVIEW_CLASSES | ICC_BAR_CLASSES |
                                 ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    WNDCLASSEXW wc;
    MSG msg;
    int w, h, x, y;
    RECT wa;
    WCHAR start[MAX_PATH];
    SHFILEINFOW sfi;
    DWORD maxed;

    fm_inst = inst;
    SetUnhandledExceptionFilter( fm_crash_filter );
    InitCommonControlsEx( &icc );
    CoInitialize( NULL );
    cf_dropeffect = RegisterClipboardFormatW( L"Preferred DropEffect" );
    load_prefs();
    if (reg_get( L"FaTypes", 0 ) != 1) fa_register_types( FALSE );
    fa_sched_init();

    memset( &wc, 0, sizeof(wc) );
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = main_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
    wc.lpszClassName = L"ExplorerFMWindow";
    if (!RegisterClassExW( &wc ) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return FALSE;
    wc.style = 0;
    wc.lpfnWndProc = details_proc;
    wc.lpszClassName = L"ExplorerFMDetails";
    if (!RegisterClassExW( &wc ) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return FALSE;

    SystemParametersInfoW( SPI_GETWORKAREA, 0, &wa, 0 );
    w = min( (int)reg_get( L"WinWidth", S(1000) ), wa.right - wa.left );
    h = min( (int)reg_get( L"WinHeight", S(620) ), wa.bottom - wa.top );
    w = max( w, S(640) ); h = max( h, S(400) );
    x = (int)reg_get( L"WinLeft", CW_USEDEFAULT );
    y = (int)reg_get( L"WinTop", CW_USEDEFAULT );
    if (x != CW_USEDEFAULT && (x + 100 > wa.right || y + 50 > wa.bottom || x + w < wa.left + 100 || y < wa.top - 10)) x = y = CW_USEDEFAULT;
    maxed = reg_get( L"WinMaximized", 0 );

    main_wnd = CreateWindowExW( WS_EX_APPWINDOW, L"ExplorerFMWindow", L"File Explorer", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                x, y, w, h, NULL, NULL, inst, NULL );
    if (!main_wnd) return FALSE;

    fm_apply_app_icon();

    /* where to start */
    start[0] = 0;
    pending_select[0] = 0;
    if (select && select[0] && select[0] != ':' && GetFileAttributesW( select ) != INVALID_FILE_ATTRIBUTES)
    {
        lstrcpyW( start, select );
        lstrcpyW( pending_select, PathFindFileNameW( select ) );
        PathRemoveFileSpecW( start );
    }
    else if (root && root[0] && root[0] != ':')
        lstrcpyW( start, root );
    if (start[0] && GetFileAttributesW( start ) == INVALID_FILE_ATTRIBUTES) { start[0] = 0; pending_select[0] = 0; }

    ShowWindow( main_wnd, maxed ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL );
    relayout();
    if (!start[0] && !(select && select[0]) && !(root && root[0]) && restore_session() > 0) { /* the tabs of the last time */ }
    else tab_new( start );
    UpdateWindow( main_wnd );
    fm_force_fg( main_wnd );
    SetFocus( list_wnd );

    while (GetMessageW( &msg, NULL, 0, 0 ) > 0)
    {
        if (pretranslate( &msg )) continue;
        TranslateMessage( &msg );
        DispatchMessageW( &msg );
    }
    return TRUE;
}

int WINAPI wWinMain(HINSTANCE hinstance,
                    HINSTANCE previnstance,
                    LPWSTR cmdline,
                    int cmdshow)
{

    parameters_struct   parameters;
    HRESULT hres;
    INITCOMMONCONTROLSEX init_info;

    memset(&parameters,0,sizeof(parameters));
    explorer_hInstance = hinstance;
    if (cmdline && !wcsncmp( cmdline, L"/fa", 3 ) && (cmdline[3] == ' ' || !cmdline[3]))
    {
        WCHAR fa_path[MAX_PATH], *q = cmdline + 3;
        int n = 0;

        while (*q == ' ') q++;
        if (*q == '"') q++;
        while (*q && *q != '"' && n < MAX_PATH - 1) fa_path[n++] = *q++;
        fa_path[n] = 0;
        if (fa_standalone( hinstance, fa_path )) ExitProcess( EXIT_SUCCESS );
    }
    parse_command_line(cmdline,&parameters);
    hres = OleInitialize(NULL);
    if(FAILED(hres))
    {
        ERR( "Could not initialize COM\n" );
        ExitProcess(EXIT_FAILURE);
    }
    if(parameters.root[0] && !PathIsDirectoryW(parameters.root))
        if(ShellExecuteW(NULL,NULL,parameters.root,NULL,NULL,SW_SHOWDEFAULT) > (HINSTANCE)32)
            ExitProcess(EXIT_SUCCESS);
    /* native File Explorer window: ribbon, navigation pane, details pane (built into explorer.c);
     * if it cannot be created, Wine's own explorer window below is used as before */
    if(fm_native_run(hinstance, parameters.root, parameters.selection))
        ExitProcess(EXIT_SUCCESS);
    init_info.dwSize = sizeof(INITCOMMONCONTROLSEX);
    init_info.dwICC = ICC_USEREX_CLASSES | ICC_BAR_CLASSES | ICC_COOL_CLASSES;
    if(!InitCommonControlsEx(&init_info))
    {
        ERR( "Could not initialize Comctl\n" );
        ExitProcess(EXIT_FAILURE);
    }
    register_explorer_window_class();
    make_explorer_window(&parameters);
    return 0;
}


/* ==========================================================================
 * Merged from uiutil.c (kept in this file so no extra source files are needed)
 * ========================================================================== */
/*
 * Drawing / icon / dialog helpers shared by the taskbar, the start panel and
 * the settings window.
 *
 * Design notes:
 *  - All blending is done by hand on 32bpp DIB sections, so nothing here needs
 *    msimg32 (AlphaBlend) or layered windows, which are not reliable on every
 *    Wine display driver.
 *  - GDI+ and comdlg32 are loaded dynamically (LoadLibrary/GetProcAddress) so
 *    explorer.exe does not gain new hard import dependencies; if either DLL is
 *    missing the caller simply falls back (default logo / no colour dialog).
 *
 */
#define COBJMACROS




#ifndef PROCESS_QUERY_LIMITED_INFORMATION
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000
#endif

/* defined in desktop.c */
extern IShellLinkW *load_shelllink( const WCHAR *path );
extern HICON extract_icon( IShellLinkW *link, BOOL large_icon );

/* ------------------------------------------------------------------ */
/* DPI / fonts                                                          */
/* ------------------------------------------------------------------ */

int ui_dpi(void)
{
    static int dpi;

    if (!dpi)
    {
        HDC hdc = GetDC( 0 );
        dpi = hdc ? GetDeviceCaps( hdc, LOGPIXELSY ) : 96;
        if (hdc) ReleaseDC( 0, hdc );
        if (dpi < 48) dpi = 96;
    }
    return dpi;
}

int ui_scale( int value )
{
    return MulDiv( value, ui_dpi(), 96 );
}

void ui_el_apply( int id, RECT *rc )
{
    int min_len = ui_scale( 14 );

    if (id < 0 || id >= EL_COUNT || IsRectEmpty( rc )) return;
    OffsetRect( rc, ui_scale( tb_cfg.el_dx[id] ), ui_scale( tb_cfg.el_dy[id] ));
    rc->right  += ui_scale( tb_cfg.el_dw[id] );
    rc->bottom += ui_scale( tb_cfg.el_dh[id] );
    if (rc->right  < rc->left + min_len) rc->right  = rc->left + min_len;
    if (rc->bottom < rc->top  + min_len) rc->bottom = rc->top  + min_len;
}

void ui_el_drag( int id, int dx_px, int dy_px, BOOL resize )
{
    int unit = max( 1, ui_scale( 100 ));
    int dx = MulDiv( dx_px, 100, unit ), dy = MulDiv( dy_px, 100, unit );

    if (id < 0 || id >= EL_COUNT) return;
    if (resize) { tb_cfg.el_dw[id] += dx; tb_cfg.el_dh[id] += dy; }
    else        { tb_cfg.el_dx[id] += dx; tb_cfg.el_dy[id] += dy; }
}

void ui_el_reset( int id )
{
    int i;

    for (i = 0; i < EL_COUNT; i++)
        if (id < 0 || i == id) tb_cfg.el_dx[i] = tb_cfg.el_dy[i] = tb_cfg.el_dw[i] = tb_cfg.el_dh[i] = 0;
}

int ui_el_hit( const RECT *rc, int x, int y, BOOL *corner )
{
    int h = ui_scale( 12 );

    if (corner) *corner = FALSE;
    if (IsRectEmpty( rc ) || x < rc->left || x >= rc->right || y < rc->top || y >= rc->bottom) return 0;
    if (corner && x >= rc->right - h && y >= rc->bottom - h) *corner = TRUE;
    return 1;
}

HFONT ui_create_font( int height_px, int weight )
{
    LOGFONTW lf;
    HFONT font;
    HDC hdc;
    HGDIOBJ old;
    WCHAR face[LF_FACESIZE];

    memset( &lf, 0, sizeof(lf) );
    lf.lfHeight = -height_px;
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = ANTIALIASED_QUALITY;
    lstrcpyW( lf.lfFaceName, L"Segoe UI" );
    font = CreateFontIndirectW( &lf );

    /* If Segoe UI is not installed Wine silently substitutes something; make
     * sure we end up with a sensible face rather than a random one */
    if ((hdc = GetDC( 0 )))
    {
        face[0] = 0;
        old = SelectObject( hdc, font );
        GetTextFaceW( hdc, ARRAY_SIZE(face), face );
        SelectObject( hdc, old );
        ReleaseDC( 0, hdc );

        if (lstrcmpiW( face, L"Segoe UI" ))
        {
            NONCLIENTMETRICSW ncm;

            memset( &ncm, 0, sizeof(ncm) );
            ncm.cbSize = sizeof(ncm);
            if (SystemParametersInfoW( SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0 ))
            {
                lf = ncm.lfMessageFont;
                lf.lfHeight = -height_px;
                lf.lfWeight = weight;
                lf.lfQuality = ANTIALIASED_QUALITY;
                DeleteObject( font );
                font = CreateFontIndirectW( &lf );
            }
        }
    }
    return font;
}

/* ------------------------------------------------------------------ */
/* colours                                                              */
/* ------------------------------------------------------------------ */

COLORREF ui_blend( COLORREF a, COLORREF b, int pct_b )
{
    int r, g, bl;

    if (pct_b < 0) pct_b = 0;
    if (pct_b > 100) pct_b = 100;
    r  = (GetRValue(a) * (100 - pct_b) + GetRValue(b) * pct_b) / 100;
    g  = (GetGValue(a) * (100 - pct_b) + GetGValue(b) * pct_b) / 100;
    bl = (GetBValue(a) * (100 - pct_b) + GetBValue(b) * pct_b) / 100;
    return RGB( r, g, bl );
}

int ui_luma( COLORREF c )
{
    return (299 * GetRValue(c) + 587 * GetGValue(c) + 114 * GetBValue(c)) / 1000;
}

/* stable, pleasant "random" colour derived from a seed (e.g. a window handle) */
COLORREF ui_hash_color( UINT_PTR seed )
{
    UINT32 h = (UINT32)seed;
    int hue, sector, f, v = 235, s = 158, p, q, t;

    h ^= h >> 16; h *= 0x7feb352dU;
    h ^= h >> 15; h *= 0x846ca68bU;
    h ^= h >> 16;

    hue = h % 360;
    sector = hue / 60;
    f = (hue % 60) * 255 / 60;
    p = v * (255 - s) / 255;
    q = v * (255 - s * f / 255) / 255;
    t = v * (255 - s * (255 - f) / 255) / 255;

    switch (sector)
    {
    case 0:  return RGB( v, t, p );
    case 1:  return RGB( q, v, p );
    case 2:  return RGB( p, v, t );
    case 3:  return RGB( p, q, v );
    case 4:  return RGB( t, p, v );
    default: return RGB( v, p, q );
    }
}

/* ------------------------------------------------------------------ */
/* canvas                                                               */
/* ------------------------------------------------------------------ */

BOOL ui_canvas_resize( struct ui_canvas *c, int w, int h )
{
    BITMAPINFO bi;
    HDC screen;

    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (c->dc && c->bmp && c->w == w && c->h == h) return TRUE;

    ui_canvas_free( c );

    screen = GetDC( 0 );
    c->dc = CreateCompatibleDC( screen );

    memset( &bi, 0, sizeof(bi) );
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;       /* top-down */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    c->bmp = CreateDIBSection( screen, &bi, DIB_RGB_COLORS, (void **)&c->bits, NULL, 0 );
    ReleaseDC( 0, screen );

    if (!c->dc || !c->bmp || !c->bits)
    {
        ui_canvas_free( c );
        return FALSE;
    }
    c->old = SelectObject( c->dc, c->bmp );
    c->w = w;
    c->h = h;
    return TRUE;
}

void ui_canvas_free( struct ui_canvas *c )
{
    if (c->dc && c->old) SelectObject( c->dc, c->old );
    if (c->bmp) DeleteObject( c->bmp );
    if (c->dc) DeleteDC( c->dc );
    memset( c, 0, sizeof(*c) );
}

static inline DWORD pack_rgb( COLORREF c )
{
    return 0xff000000 | (GetRValue(c) << 16) | (GetGValue(c) << 8) | GetBValue(c);
}

static BOOL clip_rect( const struct ui_canvas *c, const RECT *in, RECT *out )
{
    out->left   = max( in->left, 0 );
    out->top    = max( in->top, 0 );
    out->right  = min( in->right, c->w );
    out->bottom = min( in->bottom, c->h );
    return out->left < out->right && out->top < out->bottom;
}

void ui_fill( struct ui_canvas *c, const RECT *rc, COLORREF color, int alpha )
{
    RECT r;
    int x, y, cr = GetRValue(color), cg = GetGValue(color), cb = GetBValue(color);

    if (!c->bits || !clip_rect( c, rc, &r )) return;
    if (alpha > 255) alpha = 255;
    if (alpha <= 0) return;

    for (y = r.top; y < r.bottom; y++)
    {
        DWORD *p = c->bits + (size_t)y * c->w + r.left;

        if (alpha >= 255)
        {
            DWORD v = pack_rgb( color );
            for (x = r.left; x < r.right; x++) *p++ = v;
        }
        else for (x = r.left; x < r.right; x++, p++)
        {
            DWORD d = *p;
            int dr = (d >> 16) & 0xff, dg = (d >> 8) & 0xff, db = d & 0xff;
            dr = (dr * (255 - alpha) + cr * alpha) / 255;
            dg = (dg * (255 - alpha) + cg * alpha) / 255;
            db = (db * (255 - alpha) + cb * alpha) / 255;
            *p = 0xff000000 | (dr << 16) | (dg << 8) | db;
        }
    }
}

/* fills with a colour whose alpha ramps from alpha0 to alpha1 across the rect */
void ui_fill_gradient( struct ui_canvas *c, const RECT *rc, COLORREF color, int alpha0, int alpha1, BOOL vertical )
{
    int span = vertical ? (rc->bottom - rc->top) : (rc->right - rc->left);
    int i;
    RECT line;

    if (span <= 0) return;
    for (i = 0; i < span; i++)
    {
        int a = alpha0 + (alpha1 - alpha0) * i / (span > 1 ? span - 1 : 1);

        line = *rc;
        if (vertical) { line.top = rc->top + i; line.bottom = line.top + 1; }
        else { line.left = rc->left + i; line.right = line.left + 1; }
        ui_fill( c, &line, color, a );
    }
}

static void blur_pass( const DWORD *src, DWORD *dst, int w, int h, int r, BOOL horizontal )
{
    int len = horizontal ? w : h;
    int lines = horizontal ? h : w;
    int step = horizontal ? 1 : w;
    int line_step = horizontal ? w : 1;
    int win = 2 * r + 1;
    int line, i;

    for (line = 0; line < lines; line++)
    {
        const DWORD *s = src + (size_t)line * line_step;
        DWORD *d = dst + (size_t)line * line_step;
        int sr = 0, sg = 0, sb = 0;

        for (i = -r; i <= r; i++)
        {
            int idx = i < 0 ? 0 : (i >= len ? len - 1 : i);
            DWORD p = s[idx * step];
            sr += (p >> 16) & 0xff; sg += (p >> 8) & 0xff; sb += p & 0xff;
        }
        for (i = 0; i < len; i++)
        {
            int add = i + r + 1, sub = i - r;
            DWORD pa, ps;

            d[i * step] = 0xff000000 | ((sr / win) << 16) | ((sg / win) << 8) | (sb / win);

            if (add >= len) add = len - 1;
            if (sub < 0) sub = 0;
            pa = s[add * step];
            ps = s[sub * step];
            sr += ((pa >> 16) & 0xff) - ((ps >> 16) & 0xff);
            sg += ((pa >> 8) & 0xff) - ((ps >> 8) & 0xff);
            sb += (pa & 0xff) - (ps & 0xff);
        }
    }
}

/* two iterations of a separable box blur ~ a cheap gaussian */
/* TRUE if a screen capture returned nothing useful (all sampled pixels black / identical to the first) */
BOOL ui_canvas_looks_blank( const struct ui_canvas *c )
{
    int ix, iy;
    DWORD first;

    if (!c || !c->bits || c->w <= 0 || c->h <= 0) return TRUE;
    first = c->bits[0] & 0x00ffffff;
    for (iy = 0; iy < 6; iy++)
        for (ix = 0; ix < 6; ix++)
        {
            DWORD px = c->bits[(size_t)(c->h - 1) * iy / 5 * c->w + (c->w - 1) * ix / 5] & 0x00ffffff;
            if (px != first) return FALSE;
        }
    return first == 0;
}

void ui_box_blur( struct ui_canvas *c, int radius )
{
    DWORD *tmp;

    if (!c->bits || radius < 1) return;
    if (radius > 24) radius = 24;
    if (!(tmp = malloc( (size_t)c->w * c->h * sizeof(DWORD) ))) return;

    blur_pass( c->bits, tmp, c->w, c->h, radius, TRUE );
    blur_pass( tmp, c->bits, c->w, c->h, radius, FALSE );
    blur_pass( c->bits, tmp, c->w, c->h, radius, TRUE );
    blur_pass( tmp, c->bits, c->w, c->h, radius, FALSE );
    free( tmp );
}

/* alpha-blend a straight (non pre-multiplied) ARGB image onto the canvas */
void ui_blend_argb( struct ui_canvas *c, int x, int y, const DWORD *src, int sw, int sh )
{
    int sx, sy;

    if (!c->bits || !src) return;
    for (sy = 0; sy < sh; sy++)
    {
        int dy = y + sy;
        if (dy < 0 || dy >= c->h) continue;
        for (sx = 0; sx < sw; sx++)
        {
            int dx = x + sx;
            DWORD s = src[sy * sw + sx], d;
            int a = s >> 24;
            int dr, dg, db;

            if (dx < 0 || dx >= c->w || !a) continue;
            d = c->bits[(size_t)dy * c->w + dx];
            dr = (((d >> 16) & 0xff) * (255 - a) + ((s >> 16) & 0xff) * a) / 255;
            dg = (((d >> 8) & 0xff) * (255 - a) + ((s >> 8) & 0xff) * a) / 255;
            db = ((d & 0xff) * (255 - a) + (s & 0xff) * a) / 255;
            c->bits[(size_t)dy * c->w + dx] = 0xff000000 | (dr << 16) | (dg << 8) | db;
        }
    }
}

/* ------------------------------------------------------------------ */
/* icons -> straight ARGB                                               */
/* ------------------------------------------------------------------ */

/* Renders an icon on black and on white and recovers per-pixel alpha from the
 * difference. Works for both mask-based and 32bpp-alpha icons. */
static BOOL hicon_to_argb( HICON icon, int size, DWORD *out )
{
    struct ui_canvas black, white;
    int i, count = size * size;
    BOOL ok = FALSE;

    memset( &black, 0, sizeof(black) );
    memset( &white, 0, sizeof(white) );

    if (!ui_canvas_resize( &black, size, size ) || !ui_canvas_resize( &white, size, size )) goto done;

    memset( black.bits, 0, (size_t)count * sizeof(DWORD) );
    for (i = 0; i < count; i++) white.bits[i] = 0x00ffffff;
    GdiFlush();

    DrawIconEx( black.dc, 0, 0, icon, size, size, 0, NULL, DI_NORMAL );
    DrawIconEx( white.dc, 0, 0, icon, size, size, 0, NULL, DI_NORMAL );
    GdiFlush();

    for (i = 0; i < count; i++)
    {
        DWORD b = black.bits[i], w = white.bits[i];
        int a = 255 - (int)(((w >> 8) & 0xff) - ((b >> 8) & 0xff));
        int r, g, bl;

        if (a < 0) a = 0;
        if (a > 255) a = 255;
        if (!a) { out[i] = 0; continue; }

        r  = min( 255, (int)((b >> 16) & 0xff) * 255 / a );
        g  = min( 255, (int)((b >> 8) & 0xff) * 255 / a );
        bl = min( 255, (int)(b & 0xff) * 255 / a );
        out[i] = ((DWORD)a << 24) | (r << 16) | (g << 8) | bl;
    }
    ok = TRUE;

done:
    ui_canvas_free( &black );
    ui_canvas_free( &white );
    return ok;
}

COLORREF ui_icon_color( HICON icon )
{
    enum { N = 24 };
    DWORD pixels[N * N];
    unsigned long long sr = 0, sg = 0, sb = 0, sw = 0;
    int i;
    COLORREF result;

    if (!icon || !hicon_to_argb( icon, N, pixels )) return RGB(0,120,215);

    for (i = 0; i < N * N; i++)
    {
        DWORD p = pixels[i];
        int a = p >> 24, r = (p >> 16) & 0xff, g = (p >> 8) & 0xff, b = p & 0xff;
        int mx, mn, weight;

        if (a < 48) continue;
        mx = max( r, max( g, b ) );
        mn = min( r, min( g, b ) );
        weight = a * (8 + (mx - mn));        /* favour saturated pixels */
        sr += (unsigned long long)r * weight;
        sg += (unsigned long long)g * weight;
        sb += (unsigned long long)b * weight;
        sw += weight;
    }
    if (!sw) return RGB(0,120,215);

    result = RGB( (int)(sr / sw), (int)(sg / sw), (int)(sb / sw) );
    if (ui_luma( result ) < 90) result = ui_blend( result, RGB(255,255,255), 40 );
    return result;
}

/* ------------------------------------------------------------------ */
/* file icons                                                           */
/* ------------------------------------------------------------------ */

static const WCHAR *find_ext( const WCHAR *path )
{
    const WCHAR *dot = NULL, *p;

    for (p = path; *p; p++)
    {
        if (*p == '\\' || *p == '/') dot = NULL;
        else if (*p == '.') dot = p;
    }
    return dot ? dot : p;
}

BOOL ui_expand_path( const WCHAR *in, WCHAR *out, int len )
{
    DWORD n = ExpandEnvironmentStringsW( in, out, len );

    if (!n || n > (DWORD)len)
    {
        lstrcpynW( out, in, len );
        return FALSE;
    }
    return TRUE;
}

/* the target of a .lnk file, or an empty string */
static void lnk_target( const WCHAR *lnk, WCHAR *out, int len )
{
    HRESULT init = CoInitialize( NULL );
    IShellLinkW *link = load_shelllink( lnk );

    out[0] = 0;
    if (link)
    {
        WCHAR raw[MAX_PATH];

        raw[0] = 0;
        if (SUCCEEDED( IShellLinkW_GetPath( link, raw, ARRAY_SIZE(raw), NULL, 0 ) ) && raw[0])
            ExpandEnvironmentStringsW( raw, out, len );
        IShellLinkW_Release( link );
    }
    if (SUCCEEDED( init )) CoUninitialize();
}

static HICON shell_icon( const WCHAR *path, DWORD attr, BOOL large )
{
    SHFILEINFOW sfi;

    memset( &sfi, 0, sizeof(sfi) );
    if (SHGetFileInfoW( path, attr, &sfi, sizeof(sfi),
                        SHGFI_ICON | (large ? SHGFI_LARGEICON : SHGFI_SMALLICON) | (attr ? SHGFI_USEFILEATTRIBUTES : 0) ))
        return sfi.hIcon;
    return NULL;
}

/* returns an icon the caller must DestroyIcon(); never NULL.
 * Programs and shortcuts without any icon get a coloured letter tile. */
static HICON file_icon_real( const WCHAR *path, BOOL large )
{
    WCHAR full[MAX_PATH], name[96];
    const WCHAR *ext;
    HICON icon = NULL;
    BOOL is_lnk, is_exe;

    ui_expand_path( path, full, ARRAY_SIZE(full) );
    ext = find_ext( full );
    is_lnk = !lstrcmpiW( ext, L".lnk" );
    is_exe = !lstrcmpiW( ext, L".exe" );

    if (is_lnk)
    {
        HRESULT init = CoInitialize( NULL );
        IShellLinkW *link = load_shelllink( full );

        if (link)
        {
            icon = extract_icon( link, large );
            IShellLinkW_Release( link );
        }
        if (SUCCEEDED( init )) CoUninitialize();

        if (!icon)       /* a shortcut to a folder or document keeps the shell's icon */
        {
            WCHAR target[MAX_PATH];
            DWORD attr;

            lnk_target( full, target, ARRAY_SIZE(target) );
            attr = target[0] ? GetFileAttributesW( target ) : INVALID_FILE_ATTRIBUTES;
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
                icon = shell_icon( target, FILE_ATTRIBUTE_DIRECTORY, large );
            else if (attr != INVALID_FILE_ATTRIBUTES && lstrcmpiW( find_ext( target ), L".exe" ))
                icon = shell_icon( target, 0, large );
        }
    }
    else if (is_exe || !lstrcmpiW( ext, L".ico" ) || !lstrcmpiW( ext, L".dll" ) || !lstrcmpiW( ext, L".icl" ))
    {
        if (!is_exe || ExtractIconExW( full, -1, NULL, NULL, 0 ) > 0)
            ExtractIconExW( full, 0, large ? &icon : NULL, large ? NULL : &icon, 1 );
    }
    else icon = shell_icon( full, 0, large );

    if (!icon && (is_lnk || is_exe))
    {
        ui_display_name( full, name, ARRAY_SIZE(name) );
        icon = ui_letter_icon( name, large ? 48 : 24 );
    }
    if (!icon) icon = shell_icon( full, 0, large );
    if (!icon) icon = CopyIcon( LoadIconW( NULL, (const WCHAR *)IDI_APPLICATION ) );
    return icon;
}

/* ------------------------------------------------------------------ */
/* letter tiles                                                         */
/* ------------------------------------------------------------------ */

UINT ui_hash_name( const WCHAR *name )
{
    UINT h = 2166136261u;

    for (; name && *name; name++)
    {
        WCHAR c = *name;

        if (c >= 'A' && c <= 'Z') c += 32;
        h = (h ^ c) * 16777619u;
    }
    return h;
}

static int isqrt( int v )
{
    int r = 0;

    if (v <= 0) return 0;
    while ((r + 1) * (r + 1) <= v) r++;
    return r;
}

void ui_fill_round( struct ui_canvas *c, const RECT *rc, COLORREF color, int alpha, int radius )
{
    int w = rc->right - rc->left, h = rc->bottom - rc->top, y;

    if (w <= 0 || h <= 0) return;
    if (radius * 2 > h) radius = h / 2;
    if (radius * 2 > w) radius = w / 2;

    for (y = 0; y < h; y++)
    {
        int inset = 0, dy = 0;
        RECT line;

        if (y < radius) dy = radius - y;
        else if (y >= h - radius) dy = y - (h - radius) + 1;
        if (dy > 0)
        {
            int d2 = 2 * dy - 1;

            inset = radius - isqrt( (4 * radius * radius - d2 * d2) / 4 );
        }
        line.left = rc->left + inset;
        line.right = rc->right - inset;
        line.top = rc->top + y;
        line.bottom = line.top + 1;
        ui_fill( c, &line, color, alpha );
    }
}

/* A rounded square in a stable "random" colour (derived from the name) with the first
 * letter of the name: used wherever a program has no icon of its own. */
HICON ui_letter_icon( const WCHAR *name, int size )
{
    struct ui_canvas cv;
    RECT box, text;
    ICONINFO ii;
    WCHAR letter[2] = { '?', 0 };
    COLORREF color;
    HFONT font, old_font;
    HBITMAP mask;
    BYTE *mask_bits;
    int i, x, y, row_bytes;
    HICON icon = NULL;
    BYTE *inside;

    if (size < 8) size = 8;
    if (size > 128) size = 128;
    for (i = 0; name && name[i]; i++)
    {
        WCHAR ch = name[i];

        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch > 127)
        {
            letter[0] = (ch >= 'a' && ch <= 'z') ? ch - 32 : ch;
            break;
        }
    }
    color = ui_blend( ui_hash_color( ui_hash_name( name ? name : L"" ) ), RGB(0,0,0), 30 );

    memset( &cv, 0, sizeof(cv) );
    if (!ui_canvas_resize( &cv, size, size )) return NULL;
    memset( cv.bits, 0, (size_t)size * size * sizeof(DWORD) );
    SetRect( &box, 0, 0, size, size );
    ui_fill_round( &cv, &box, color, 255, size / 5 );
    GdiFlush();

    inside = malloc( (size_t)size * size );
    if (!inside) { ui_canvas_free( &cv ); return NULL; }
    for (i = 0; i < size * size; i++) inside[i] = (cv.bits[i] >> 24) != 0;

    font = CreateFontW( -(size * 56 / 100), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI" );
    old_font = SelectObject( cv.dc, font );
    SetBkMode( cv.dc, TRANSPARENT );
    SetTextColor( cv.dc, RGB(255,255,255) );
    text = box;
    DrawTextW( cv.dc, letter, 1, &text, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
    SelectObject( cv.dc, old_font );
    DeleteObject( font );
    GdiFlush();

    /* GDI leaves the alpha byte alone/zero on text pixels: rebuild it from the shape */
    row_bytes = ((size + 15) / 16) * 2;
    mask_bits = calloc( 1, (size_t)row_bytes * size );
    if (mask_bits)
    {
        for (y = 0; y < size; y++)
            for (x = 0; x < size; x++)
            {
                if (inside[y * size + x]) cv.bits[y * size + x] |= 0xff000000;
                else
                {
                    cv.bits[y * size + x] = 0;
                    mask_bits[y * row_bytes + x / 8] |= 0x80 >> (x % 8);      /* 1 = transparent */
                }
            }
        mask = CreateBitmap( size, size, 1, 1, mask_bits );
        SelectObject( cv.dc, cv.old );          /* the colour bitmap must not be selected into a DC */
        cv.old = NULL;
        memset( &ii, 0, sizeof(ii) );
        ii.fIcon = TRUE;
        ii.hbmMask = mask;
        ii.hbmColor = cv.bmp;
        icon = CreateIconIndirect( &ii );
        if (mask) DeleteObject( mask );
        free( mask_bits );
    }
    free( inside );
    ui_canvas_free( &cv );
    return icon;
}

/* An icon handle that belongs to another process cannot be drawn by Wine (GetIconInfo fails).
 * The taskbar uses this to decide between the window's own icon and the program file's icon. */
BOOL ui_icon_usable( HICON icon )
{
    ICONINFO ii;

    if (!icon || !GetIconInfo( icon, &ii )) return FALSE;
    if (ii.hbmMask) DeleteObject( ii.hbmMask );
    if (ii.hbmColor) DeleteObject( ii.hbmColor );
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* shortcut (.lnk) that starts a given program                          */
/* ------------------------------------------------------------------ */

struct lnk_entry { WCHAR target[MAX_PATH]; WCHAR lnk[MAX_PATH]; };
static struct lnk_entry *lnk_cache;
static int lnk_count, lnk_cap;
static BOOL lnk_scanned;

static void lnk_scan_dir( const WCHAR *dir, int depth )
{
    WIN32_FIND_DATAW fd;
    WCHAR pattern[MAX_PATH];
    HANDLE h;

    if (lstrlenW( dir ) + 3 >= MAX_PATH) return;
    wsprintfW( pattern, L"%s\\*", dir );
    if ((h = FindFirstFileW( pattern, &fd )) == INVALID_HANDLE_VALUE) return;
    do
    {
        WCHAR full[MAX_PATH];
        const WCHAR *ext;

        if (fd.cFileName[0] == '.' && (!fd.cFileName[1] || (fd.cFileName[1] == '.' && !fd.cFileName[2]))) continue;
        if (lstrlenW( dir ) + 1 + lstrlenW( fd.cFileName ) >= MAX_PATH) continue;
        wsprintfW( full, L"%s\\%s", dir, fd.cFileName );
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (depth < 3) lnk_scan_dir( full, depth + 1 );
            continue;
        }
        ext = find_ext( full );
        if (lstrcmpiW( ext, L".lnk" )) continue;
        if (lnk_count == lnk_cap)
        {
            struct lnk_entry *tmp = realloc( lnk_cache, (lnk_cap ? lnk_cap * 2 : 64) * sizeof(*tmp) );

            if (!tmp) break;
            lnk_cache = tmp;
            lnk_cap = lnk_cap ? lnk_cap * 2 : 64;
        }
        lnk_target( full, lnk_cache[lnk_count].target, MAX_PATH );
        if (!lnk_cache[lnk_count].target[0]) continue;
        lstrcpynW( lnk_cache[lnk_count].lnk, full, MAX_PATH );
        lnk_count++;
    }
    while (FindNextFileW( h, &fd ));
    FindClose( h );
}

BOOL ui_shortcut_for_exe( const WCHAR *exe, WCHAR *lnk, int len )
{
    int i;

    if (!lnk_scanned)
    {
        static const int folders[] = { CSIDL_PROGRAMS, CSIDL_COMMON_PROGRAMS, CSIDL_DESKTOPDIRECTORY, CSIDL_COMMON_DESKTOPDIRECTORY };
        WCHAR dir[MAX_PATH];
        unsigned int f;

        lnk_scanned = TRUE;
        for (f = 0; f < ARRAY_SIZE(folders); f++)
            if (SUCCEEDED( SHGetFolderPathW( NULL, folders[f], NULL, 0, dir ) )) lnk_scan_dir( dir, 0 );
    }
    for (i = 0; i < lnk_count; i++)
        if (!lstrcmpiW( lnk_cache[i].target, exe ))
        {
            lstrcpynW( lnk, lnk_cache[i].lnk, len );
            return TRUE;
        }
    return FALSE;
}

void ui_user_name( WCHAR *out, int len )
{
    DWORD n = len;

    if (!GetUserNameW( out, &n ) || !out[0]) lstrcpynW( out, L"User", len );
}

void ui_display_name( const WCHAR *path, WCHAR *out, int len )
{
    static const struct { const WCHAR *file; const WCHAR *name; } known[] =
    {
        { L"explorer", L"File Explorer" }, { L"control", L"Control Panel" },
        { L"notepad", L"Notepad" },        { L"cmd", L"Command Prompt" },
        { L"regedit", L"Registry Editor" },{ L"winecfg", L"Wine Configuration" },
        { L"taskmgr", L"Task Manager" },   { L"wordpad", L"WordPad" },
    };
    const WCHAR *base = path, *p, *ext;
    WCHAR tmp[MAX_PATH];
    int n;
    unsigned int i;

    for (p = path; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
    ext = find_ext( base );
    n = (int)(ext - base);
    if (n >= (int)ARRAY_SIZE(tmp)) n = ARRAY_SIZE(tmp) - 1;
    memcpy( tmp, base, n * sizeof(WCHAR) );
    tmp[n] = 0;

    if (!lstrcmpiW( ext, L".exe" ))
    {
        for (i = 0; i < ARRAY_SIZE(known); i++)
            if (!lstrcmpiW( tmp, known[i].file ))
            {
                lstrcpynW( out, known[i].name, len );
                return;
            }
    }
    if (tmp[0] >= 'a' && tmp[0] <= 'z' && !lstrcmpiW( ext, L".exe" )) tmp[0] -= 32;
    lstrcpynW( out, tmp, len );
}

BOOL ui_window_exe_path( HWND hwnd, WCHAR *out, int len )
{
    DWORD pid = 0, size = len;
    HANDLE process;
    BOOL ret;

    if (!GetWindowThreadProcessId( hwnd, &pid ) || !pid) return FALSE;
    if (!(process = OpenProcess( PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid ))) return FALSE;
    ret = QueryFullProcessImageNameW( process, 0, out, &size );
    CloseHandle( process );
    return ret;
}

/* ------------------------------------------------------------------ */
/* start-button logo                                                    */
/* ------------------------------------------------------------------ */

void ui_default_logo_argb( int size, COLORREF color, DWORD *out )
{
    int gap = max( 1, size / 10 );
    int cell = (size - 2 * gap) / 3;
    int total = 3 * cell + 2 * gap;
    int off = (size - total) / 2;
    int cx, cy, x, y;
    DWORD v = pack_rgb( color );

    memset( out, 0, (size_t)size * size * sizeof(DWORD) );
    for (cy = 0; cy < 3; cy++)
        for (cx = 0; cx < 3; cx++)
            for (y = 0; y < cell; y++)
                for (x = 0; x < cell; x++)
                {
                    int px = off + cx * (cell + gap) + x;
                    int py = off + cy * (cell + gap) + y;
                    if (px < size && py < size) out[py * size + px] = v;
                }
}

typedef struct { UINT32 version; void *debug_cb; BOOL no_thread; BOOL no_codecs; } gdip_startup_input;
typedef struct { INT x, y, w, h; } gdip_rect;
typedef struct { UINT width, height; INT stride; INT format; void *scan0; UINT_PTR reserved; } gdip_bitmap_data;

static BOOL load_via_gdiplus( const WCHAR *file, int size, DWORD *out )
{
    int (WINAPI *pStartup)( ULONG_PTR *, const gdip_startup_input *, void * );
    void (WINAPI *pShutdown)( ULONG_PTR );
    int (WINAPI *pFromFile)( const WCHAR *, void ** );
    int (WINAPI *pThumbnail)( void *, UINT, UINT, void **, void *, void * );
    int (WINAPI *pLock)( void *, const gdip_rect *, UINT, INT, gdip_bitmap_data * );
    int (WINAPI *pUnlock)( void *, gdip_bitmap_data * );
    int (WINAPI *pDispose)( void * );
    gdip_startup_input input;
    gdip_bitmap_data data;
    gdip_rect rect;
    ULONG_PTR token = 0;
    void *bitmap = NULL, *thumb = NULL;
    HMODULE gp;
    BOOL ok = FALSE;
    int y;

    if (!(gp = LoadLibraryW( L"gdiplus.dll" ))) return FALSE;

    pStartup   = (void *)GetProcAddress( gp, "GdiplusStartup" );
    pShutdown  = (void *)GetProcAddress( gp, "GdiplusShutdown" );
    pFromFile  = (void *)GetProcAddress( gp, "GdipCreateBitmapFromFile" );
    pThumbnail = (void *)GetProcAddress( gp, "GdipGetImageThumbnail" );
    pLock      = (void *)GetProcAddress( gp, "GdipBitmapLockBits" );
    pUnlock    = (void *)GetProcAddress( gp, "GdipBitmapUnlockBits" );
    pDispose   = (void *)GetProcAddress( gp, "GdipDisposeImage" );
    if (!pStartup || !pShutdown || !pFromFile || !pThumbnail || !pLock || !pUnlock || !pDispose) goto done;

    memset( &input, 0, sizeof(input) );
    input.version = 1;
    if (pStartup( &token, &input, NULL )) goto done;

    if (!pFromFile( file, &bitmap ) && !pThumbnail( bitmap, size, size, &thumb, NULL, NULL ))
    {
        rect.x = rect.y = 0;
        rect.w = rect.h = size;
        memset( &data, 0, sizeof(data) );
        /* ImageLockModeRead = 1, PixelFormat32bppARGB = 0x0026200A */
        if (!pLock( thumb, &rect, 1, 0x0026200A, &data ))
        {
            for (y = 0; y < size; y++)
                memcpy( out + (size_t)y * size, (BYTE *)data.scan0 + (ptrdiff_t)y * data.stride,
                        size * sizeof(DWORD) );
            pUnlock( thumb, &data );
            ok = TRUE;
        }
    }
    if (thumb) pDispose( thumb );
    if (bitmap) pDispose( bitmap );
    pShutdown( token );

done:
    FreeLibrary( gp );
    return ok;
}

/* Loads .ico / .bmp natively and anything else (png, jpg, gif...) through
 * GDI+. `out` must hold size*size DWORDs. */
BOOL ui_load_image_argb( const WCHAR *file, int size, DWORD *out )
{
    const WCHAR *ext;
    HICON src_icon;

    if (!file || !file[0] || size < 4 || size > UI_ARGB_SIZE_MAX) return FALSE;
    if (GetFileAttributesW( file ) == INVALID_FILE_ATTRIBUTES) return FALSE;

    ext = find_ext( file );

    /* programs and libraries: use their own icon as the picture */
    if (!lstrcmpiW( ext, L".exe" ) || !lstrcmpiW( ext, L".dll" ) || !lstrcmpiW( ext, L".icl" ))
    {
        BOOL ok = FALSE;

        src_icon = NULL;
        ExtractIconExW( file, 0, &src_icon, NULL, 1 );
        if (src_icon) { ok = hicon_to_argb( src_icon, size, out ); DestroyIcon( src_icon ); }
        return ok;
    }

    if (!lstrcmpiW( ext, L".ico" ))
    {
        HICON icon = LoadImageW( NULL, file, IMAGE_ICON, size, size, LR_LOADFROMFILE );
        BOOL ok;

        if (!icon) return FALSE;
        ok = hicon_to_argb( icon, size, out );
        DestroyIcon( icon );
        return ok;
    }

    if (!lstrcmpiW( ext, L".bmp" ))
    {
        HBITMAP bmp = LoadImageW( NULL, file, IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE | LR_CREATEDIBSECTION );
        BITMAP info;
        HDC src_dc;
        HGDIOBJ old;
        struct ui_canvas canvas;
        BOOL ok = FALSE;
        int i;

        if (!bmp) return FALSE;
        memset( &canvas, 0, sizeof(canvas) );
        if (GetObjectW( bmp, sizeof(info), &info ) && ui_canvas_resize( &canvas, size, size ) &&
            (src_dc = CreateCompatibleDC( canvas.dc )))
        {
            old = SelectObject( src_dc, bmp );
            SetStretchBltMode( canvas.dc, HALFTONE );
            SetBrushOrgEx( canvas.dc, 0, 0, NULL );
            StretchBlt( canvas.dc, 0, 0, size, size, src_dc, 0, 0, info.bmWidth, info.bmHeight, SRCCOPY );
            SelectObject( src_dc, old );
            DeleteDC( src_dc );
            GdiFlush();
            for (i = 0; i < size * size; i++) out[i] = 0xff000000 | (canvas.bits[i] & 0x00ffffff);
            ok = TRUE;
        }
        ui_canvas_free( &canvas );
        DeleteObject( bmp );
        return ok;
    }

    return load_via_gdiplus( file, size, out );
}

/* ------------------------------------------------------------------ */
/* common dialogs (loaded on demand)                                    */
/* ------------------------------------------------------------------ */

BOOL ui_choose_color( HWND owner, COLORREF *color )
{
    static COLORREF custom[16];
    BOOL (WINAPI *pChooseColorW)( LPCHOOSECOLORW );
    HMODULE lib;
    CHOOSECOLORW cc;
    BOOL ok;

    if (!(lib = LoadLibraryW( L"comdlg32.dll" ))) return FALSE;
    pChooseColorW = (void *)GetProcAddress( lib, "ChooseColorW" );
    if (!pChooseColorW)
    {
        FreeLibrary( lib );
        return FALSE;
    }

    memset( &cc, 0, sizeof(cc) );
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = owner;
    cc.rgbResult = *color;
    cc.lpCustColors = custom;
    cc.Flags = CC_FULLOPEN | CC_RGBINIT;

    ok = pChooseColorW( &cc );
    if (ok) *color = cc.rgbResult;
    FreeLibrary( lib );
    return ok;
}

BOOL ui_save_file( HWND owner, WCHAR *path, int len, const WCHAR *filter, const WCHAR *defext )
{
    WCHAR init[MAX_PATH];

    lstrcpynW( init, path, MAX_PATH );
    if (!fm_pick( owner, 1, L"Save as", filter, init, path, len )) return FALSE;
    if (defext && defext[0] && !PathFindExtensionW( path )[0] && lstrlenW( path ) + lstrlenW( defext ) + 2 < len)
    {
        lstrcatW( path, L"." );
        lstrcatW( path, defext );
    }
    return TRUE;
}

BOOL ui_browse_file( HWND owner, WCHAR *path, int len, const WCHAR *filter )
{
    return fm_pick( owner, 0, L"Open", filter, NULL, path, len );
}

/* ------------------------------------------------------------------ */
/* vector glyphs used by the start panel's power bar                    */
/* ------------------------------------------------------------------ */

static void draw_glyph_builtin( HDC hdc, int kind, int cx, int cy, int size, COLORREF color )
{
    static const int dir[8][2] = { {1000,0},{707,707},{0,1000},{-707,707},{-1000,0},{-707,-707},{0,-1000},{707,-707} };
    int pw = max( 1, size / 12 );
    HPEN pen = CreatePen( PS_SOLID, pw, color );
    HGDIOBJ old_pen = SelectObject( hdc, pen );
    HGDIOBJ old_brush = SelectObject( hdc, GetStockObject( NULL_BRUSH ) );
    int h = size / 2;
    int i;

    switch (kind)
    {
    case GLYPH_POWER:
    {
        int r = size * 38 / 100;
        Arc( hdc, cx - r, cy - r + pw, cx + r, cy + r + pw,
             cx - r * 6 / 10, cy + pw - r * 8 / 10, cx + r * 6 / 10, cy + pw - r * 8 / 10 );
        MoveToEx( hdc, cx, cy - r - pw, NULL );
        LineTo( hdc, cx, cy );
        break;
    }
    case GLYPH_GEAR:
    {
        int r_out = size * 30 / 100, r_in = size * 12 / 100, r_t0 = size * 28 / 100, r_t1 = size * 44 / 100;

        Ellipse( hdc, cx - r_out, cy - r_out, cx + r_out, cy + r_out );
        Ellipse( hdc, cx - r_in, cy - r_in, cx + r_in, cy + r_in );
        for (i = 0; i < 8; i++)
        {
            MoveToEx( hdc, cx + dir[i][0] * r_t0 / 1000, cy + dir[i][1] * r_t0 / 1000, NULL );
            LineTo( hdc, cx + dir[i][0] * r_t1 / 1000, cy + dir[i][1] * r_t1 / 1000 );
        }
        break;
    }
    case GLYPH_DOC:
    {
        int w = size * 55 / 100, hh = size * 72 / 100, fold = size / 5;
        int x0 = cx - w / 2, y0 = cy - hh / 2, x1 = cx + w / 2, y1 = cy + hh / 2;
        POINT pts[6] = { {x0,y0}, {x1-fold,y0}, {x1,y0+fold}, {x1,y1}, {x0,y1}, {x0,y0} };

        Polyline( hdc, pts, 6 );
        MoveToEx( hdc, x1 - fold, y0, NULL ); LineTo( hdc, x1 - fold, y0 + fold ); LineTo( hdc, x1, y0 + fold );
        for (i = 1; i <= 3; i++)
        {
            int y = y0 + fold + i * (hh - fold) / 4;
            MoveToEx( hdc, x0 + pw * 2, y, NULL ); LineTo( hdc, x1 - pw * 2, y );
        }
        break;
    }
    case GLYPH_PICTURE:
    {
        int w = size * 76 / 100, hh = size * 58 / 100;
        int x0 = cx - w / 2, y0 = cy - hh / 2, x1 = cx + w / 2, y1 = cy + hh / 2;
        POINT mt[4] = { {x0+pw,y1-pw}, {x0+w*3/10,y0+hh*45/100}, {x0+w*55/100,y1-hh*30/100}, {x0+w*70/100,y0+hh*60/100} };

        Rectangle( hdc, x0, y0, x1, y1 );
        Polyline( hdc, mt, 4 );
        LineTo( hdc, x1 - pw, y1 - pw );
        Ellipse( hdc, x0 + w * 62 / 100, y0 + hh * 14 / 100, x0 + w * 82 / 100, y0 + hh * 34 / 100 );
        break;
    }
    case GLYPH_FOLDER:
    {
        int w = size * 78 / 100, hh = size * 56 / 100;
        int x0 = cx - w / 2, y0 = cy - hh / 2, x1 = cx + w / 2, y1 = cy + hh / 2;
        POINT pts[8] = { {x0,y1}, {x0,y0}, {x0+w*38/100,y0}, {x0+w*48/100,y0+hh/5},
                         {x1,y0+hh/5}, {x1,y1}, {x0,y1}, {x0,y1} };

        Polyline( hdc, pts, 7 );
        break;
    }
    case GLYPH_USER:
    {
        int r = size * 17 / 100;
        Ellipse( hdc, cx - r, cy - h * 62 / 100 - r + r, cx + r, cy - h * 62 / 100 + r + r );
        Arc( hdc, cx - size * 30 / 100, cy + size / 50, cx + size * 30 / 100, cy + size * 62 / 100,
             cx + size * 30 / 100, cy + size * 32 / 100, cx - size * 30 / 100, cy + size * 32 / 100 );
        break;
    }
    case GLYPH_SEARCH:
    {
        int r = size * 24 / 100;
        Ellipse( hdc, cx - r - size / 12, cy - r - size / 12, cx + r - size / 12, cy + r - size / 12 );
        MoveToEx( hdc, cx + r * 6 / 10 - size / 12 + pw, cy + r * 6 / 10 - size / 12 + pw, NULL );
        LineTo( hdc, cx + size * 36 / 100, cy + size * 36 / 100 );
        break;
    }
    case GLYPH_MENU:
        for (i = -1; i <= 1; i++)
        {
            MoveToEx( hdc, cx - h * 6 / 10, cy + i * size / 5, NULL );
            LineTo( hdc, cx + h * 6 / 10, cy + i * size / 5 );
        }
        break;

    case GLYPH_CLOSE:
    {
        int d = size * 28 / 100;
        MoveToEx( hdc, cx - d, cy - d, NULL ); LineTo( hdc, cx + d + 1, cy + d + 1 );
        MoveToEx( hdc, cx + d, cy - d, NULL ); LineTo( hdc, cx - d - 1, cy + d + 1 );
        break;
    }
    case GLYPH_PIN:
    {
        int r = size * 17 / 100;
        Ellipse( hdc, cx - r, cy - size * 30 / 100, cx + r, cy - size * 30 / 100 + 2 * r );
        MoveToEx( hdc, cx, cy - size * 30 / 100 + 2 * r, NULL ); LineTo( hdc, cx, cy + size * 38 / 100 );
        MoveToEx( hdc, cx - r - r / 2, cy - size * 30 / 100 + 2 * r, NULL ); LineTo( hdc, cx + r + r / 2, cy - size * 30 / 100 + 2 * r );
        break;
    }
    case GLYPH_REFRESH:
    {
        int r = size * 30 / 100;
        Arc( hdc, cx - r, cy - r, cx + r, cy + r, cx + r, cy - r / 3, cx + r * 7 / 10, cy - r * 7 / 10 );
        MoveToEx( hdc, cx + r, cy - r / 3, NULL ); LineTo( hdc, cx + r + r / 3, cy - r * 7 / 10 );
        MoveToEx( hdc, cx + r, cy - r / 3, NULL ); LineTo( hdc, cx + r * 6 / 10, cy - r * 6 / 10 );
        break;
    }
    case GLYPH_MONITOR:
    {
        int w = size * 80 / 100, hh = size * 52 / 100;
        Rectangle( hdc, cx - w / 2, cy - hh / 2 - size / 10, cx + w / 2, cy + hh / 2 - size / 10 );
        MoveToEx( hdc, cx, cy + hh / 2 - size / 10, NULL ); LineTo( hdc, cx, cy + hh / 2 + size / 10 );
        MoveToEx( hdc, cx - w / 5, cy + hh / 2 + size / 10, NULL ); LineTo( hdc, cx + w / 5 + 1, cy + hh / 2 + size / 10 );
        break;
    }
    case GLYPH_BRUSH:      /* palette */
    {
        int r = size * 38 / 100;
        Ellipse( hdc, cx - r, cy - r, cx + r, cy + r );
        for (i = 0; i < 3; i++)
        {
            int px = cx + (i - 1) * r * 5 / 10, py = cy - r * 2 / 10 - (i == 1 ? r * 2 / 10 : 0), d = max( 1, size / 14 );
            Ellipse( hdc, px - d, py - d, px + d + 1, py + d + 1 );
        }
        break;
    }
    case GLYPH_APPS:
    {
        int q = size * 26 / 100, g = max( 2, size / 10 );
        int x0 = cx - q - g / 2, y0 = cy - q - g / 2;
        Rectangle( hdc, x0, y0, x0 + q, y0 + q );             Rectangle( hdc, x0 + q + g, y0, x0 + 2 * q + g, y0 + q );
        Rectangle( hdc, x0, y0 + q + g, x0 + q, y0 + 2 * q + g ); Rectangle( hdc, x0 + q + g, y0 + q + g, x0 + 2 * q + g, y0 + 2 * q + g );
        break;
    }
    case GLYPH_CLOCK:
    {
        int r = size * 38 / 100;
        Ellipse( hdc, cx - r, cy - r, cx + r, cy + r );
        MoveToEx( hdc, cx, cy - r * 6 / 10, NULL ); LineTo( hdc, cx, cy ); LineTo( hdc, cx + r * 5 / 10, cy + r * 2 / 10 );
        break;
    }
    case GLYPH_TASKBAR:
    {
        int w = size * 82 / 100, hh = size * 56 / 100;
        Rectangle( hdc, cx - w / 2, cy - hh / 2, cx + w / 2, cy + hh / 2 );
        MoveToEx( hdc, cx - w / 2, cy + hh / 2 - hh / 4, NULL ); LineTo( hdc, cx + w / 2, cy + hh / 2 - hh / 4 );
        Rectangle( hdc, cx - w / 2 + pw * 2, cy + hh / 2 - hh / 4 + pw, cx - w / 2 + pw * 2 + max( 2, size / 9 ), cy + hh / 2 - pw );
        break;
    }
    case GLYPH_START:
    {
        int q = size * 28 / 100, g = max( 1, size / 14 );
        int x0 = cx - q - g / 2, y0 = cy - q - g / 2;
        Rectangle( hdc, x0, y0, x0 + q, y0 + q );             Rectangle( hdc, x0 + q + g, y0, x0 + 2 * q + g, y0 + q );
        Rectangle( hdc, x0, y0 + q + g, x0 + q, y0 + 2 * q + g ); Rectangle( hdc, x0 + q + g, y0 + q + g, x0 + 2 * q + g, y0 + 2 * q + g );
        break;
    }
    case GLYPH_SHUFFLE:
    {
        int d = size * 30 / 100, a = size / 8;
        MoveToEx( hdc, cx - d, cy + d / 2, NULL ); LineTo( hdc, cx - d / 3, cy + d / 2 ); LineTo( hdc, cx + d / 3, cy - d / 2 ); LineTo( hdc, cx + d, cy - d / 2 );
        MoveToEx( hdc, cx + d - a, cy - d / 2 - a, NULL ); LineTo( hdc, cx + d, cy - d / 2 ); LineTo( hdc, cx + d - a, cy - d / 2 + a );
        MoveToEx( hdc, cx - d, cy - d / 2, NULL ); LineTo( hdc, cx - d / 3, cy - d / 2 ); LineTo( hdc, cx + d / 3, cy + d / 2 ); LineTo( hdc, cx + d, cy + d / 2 );
        MoveToEx( hdc, cx + d - a, cy + d / 2 - a, NULL ); LineTo( hdc, cx + d, cy + d / 2 ); LineTo( hdc, cx + d - a, cy + d / 2 + a );
        break;
    }
    case GLYPH_UP:
    case GLYPH_DOWN:
    {
        int d = size * 22 / 100, dir_y = kind == GLYPH_UP ? -1 : 1;
        MoveToEx( hdc, cx - d, cy - dir_y * d / 2, NULL ); LineTo( hdc, cx, cy + dir_y * d / 2 ); LineTo( hdc, cx + d + 1, cy - dir_y * d / 2 - dir_y );
        break;
    }
    case GLYPH_LEFT:
    case GLYPH_RIGHT:
    {
        int d = size * 22 / 100, dir_x = kind == GLYPH_LEFT ? -1 : 1;
        MoveToEx( hdc, cx - dir_x * d / 2, cy - d, NULL ); LineTo( hdc, cx + dir_x * d / 2, cy ); LineTo( hdc, cx - dir_x * d / 2 - dir_x, cy + d + 1 );
        break;
    }
    case GLYPH_CHECK:
    {
        int d = size * 24 / 100;
        MoveToEx( hdc, cx - d, cy, NULL ); LineTo( hdc, cx - d / 3, cy + d * 7 / 10 ); LineTo( hdc, cx + d + 1, cy - d * 6 / 10 );
        break;
    }
    case GLYPH_HOME:
    {
        int w = size * 56 / 100, hh = size * 34 / 100;
        MoveToEx( hdc, cx - w / 2 - pw, cy - hh / 4, NULL ); LineTo( hdc, cx, cy - hh * 9 / 10 ); LineTo( hdc, cx + w / 2 + pw + 1, cy - hh / 4 );
        MoveToEx( hdc, cx - w / 2, cy - hh / 5, NULL ); LineTo( hdc, cx - w / 2, cy + hh * 8 / 10 ); LineTo( hdc, cx + w / 2 + 1, cy + hh * 8 / 10 ); LineTo( hdc, cx + w / 2 + 1, cy - hh / 5 );
        break;
    }
    case GLYPH_BACK:
    {
        int d = size * 30 / 100;
        MoveToEx( hdc, cx + d, cy, NULL ); LineTo( hdc, cx - d, cy );
        MoveToEx( hdc, cx - d + d / 2, cy - d / 2, NULL ); LineTo( hdc, cx - d, cy ); LineTo( hdc, cx - d + d / 2, cy + d / 2 + 1 );
        break;
    }
    case GLYPH_INFO:
    {
        int r = size * 38 / 100;
        Ellipse( hdc, cx - r, cy - r, cx + r, cy + r );
        MoveToEx( hdc, cx, cy - r / 8, NULL ); LineTo( hdc, cx, cy + r * 5 / 10 );
        MoveToEx( hdc, cx, cy - r * 5 / 10, NULL ); LineTo( hdc, cx, cy - r * 4 / 10 );
        break;
    }
    case GLYPH_RUN:
    {
        POINT tri[4] = { {cx - size / 5, cy - size * 28 / 100}, {cx + size * 30 / 100, cy}, {cx - size / 5, cy + size * 28 / 100}, {cx - size / 5, cy - size * 28 / 100} };
        Polyline( hdc, tri, 4 );
        break;
    }
    default:
        break;
    }

    SelectObject( hdc, old_brush );
    SelectObject( hdc, old_pen );
    DeleteObject( pen );
}

/* ------------------------------------------------------------------ */
/* Windows 10 style context menus                                       */
/* ------------------------------------------------------------------ */

struct menu_data
{
    WCHAR text[96];
    int   glyph;
    BOOL  sep, checked, disabled, popup;
};

static struct menu_data *menu_pool[256];
static int menu_pool_n;
static HFONT menu_font;

static int menu_glyph_for_id( UINT id )
{
    switch (id)
    {
    case 2001: case 2007: case 2209: return GLYPH_GEAR;       /* taskbar settings, adjust date/time, settings */
    case 2002: case 2004: case 2005: return GLYPH_TASKBAR;
    case 2003: return GLYPH_APPS;
    case 2006: return GLYPH_MONITOR;                          /* task manager */
    case 2020: case 2200: return GLYPH_FOLDER;                /* file explorer, open */
    case 2021: return GLYPH_GEAR;                             /* control panel */
    case 2100: return GLYPH_UP;  case 2101: return GLYPH_DOWN; case 2102: return GLYPH_MONITOR;
    case 2103: return GLYPH_CLOSE;
    case 2104: case 2201: case 2202: case 2110: return GLYPH_PIN;
    case 2111: case 2203: return GLYPH_CLOSE;
    case 2208: return GLYPH_POWER;
    case 2300: return GLYPH_SHUFFLE;
    case 2400: return GLYPH_FOLDER;
    case 2401: case 2433: return GLYPH_PICTURE;
    case 2402: case 2431: case 2432: return GLYPH_REFRESH;
    case 2430: return GLYPH_APPS;
    case 2434: return GLYPH_BRUSH;
    case 2435: return GLYPH_TASKBAR;
    default: return GLYPH_NONE;
    }
}

static void style_menu( HMENU menu )
{
    int i, n = GetMenuItemCount( menu );

    for (i = 0; i < n; i++)
    {
        MENUITEMINFOW mii;
        WCHAR buf[96];
        struct menu_data *d;

        memset( &mii, 0, sizeof(mii) );
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_ID | MIIM_STATE | MIIM_SUBMENU | MIIM_FTYPE | MIIM_STRING;
        buf[0] = 0;
        mii.dwTypeData = buf;
        mii.cch = ARRAY_SIZE(buf);
        if (!GetMenuItemInfoW( menu, i, TRUE, &mii )) continue;
        if (mii.fType & MFT_OWNERDRAW) continue;
        if (menu_pool_n >= (int)ARRAY_SIZE(menu_pool) || !(d = calloc( 1, sizeof(*d) ))) continue;
        menu_pool[menu_pool_n++] = d;

        d->sep = (mii.fType & MFT_SEPARATOR) != 0;
        d->checked = (mii.fState & MFS_CHECKED) != 0;
        d->disabled = (mii.fState & (MFS_GRAYED | MFS_DISABLED)) != 0;
        d->popup = mii.hSubMenu != NULL;
        d->glyph = menu_glyph_for_id( mii.wID );
        if (!d->sep) lstrcpynW( d->text, buf, ARRAY_SIZE(d->text) );

        mii.fMask = MIIM_FTYPE | MIIM_DATA;
        mii.fType = (d->sep ? MFT_SEPARATOR : 0) | MFT_OWNERDRAW;
        mii.dwItemData = (ULONG_PTR)d;
        SetMenuItemInfoW( menu, i, TRUE, &mii );
        if (mii.hSubMenu) style_menu( mii.hSubMenu );
    }
}

static void free_menu_pool(void)
{
    while (menu_pool_n > 0) free( menu_pool[--menu_pool_n] );
}

/* shows a popup menu in the Windows 10 look; the owner window must pass WM_MEASUREITEM and
 * WM_DRAWITEM to ui_menu_handle(). Returns the chosen command (use TPM_RETURNCMD). */
int ui_track_menu( HMENU menu, UINT flags, int x, int y, HWND owner )
{
    int cmd;

    style_menu( menu );
    cmd = TrackPopupMenu( menu, flags | TPM_RETURNCMD, x, y, 0, owner, NULL );
    free_menu_pool();
    return cmd;
}

static BOOL menu_is_dark(void)
{
    return ui_luma( tb_base_color() ) <= 150;
}

BOOL ui_menu_handle( UINT msg, LPARAM lp, LRESULT *result )
{
    if (msg == WM_MEASUREITEM)
    {
        MEASUREITEMSTRUCT *m = (MEASUREITEMSTRUCT *)lp;
        const struct menu_data *d = (const struct menu_data *)m->itemData;
        HDC hdc;
        SIZE size = { 0, 0 };

        if (m->CtlType != ODT_MENU || !d) return FALSE;
        if (!menu_font) menu_font = ui_create_font( ui_scale( 13 ), FW_NORMAL );
        if (d->sep)
        {
            m->itemWidth = ui_scale( 120 );
            m->itemHeight = ui_scale( 9 );
        }
        else
        {
            if ((hdc = GetDC( NULL )))
            {
                HGDIOBJ old = SelectObject( hdc, menu_font );
                GetTextExtentPoint32W( hdc, d->text, lstrlenW( d->text ), &size );
                SelectObject( hdc, old );
                ReleaseDC( NULL, hdc );
            }
            m->itemWidth = ui_scale( 48 ) + size.cx + ui_scale( d->popup ? 28 : 18 );
            if (wcschr( d->text, '\t' )) m->itemWidth += ui_scale( 24 );     /* gap before the shortcut text */
            m->itemHeight = ui_scale( 31 );
        }
        *result = TRUE;
        return TRUE;
    }
    if (msg == WM_DRAWITEM)
    {
        DRAWITEMSTRUCT *di = (DRAWITEMSTRUCT *)lp;
        const struct menu_data *d = (const struct menu_data *)di->itemData;
        BOOL dark = menu_is_dark(), hot = (di->itemState & ODS_SELECTED) && !(di->itemState & ODS_GRAYED);
        COLORREF bg = dark ? RGB(43,43,43) : RGB(255,255,255);
        COLORREF fg = dark ? RGB(255,255,255) : RGB(0,0,0);
        COLORREF hl = ui_blend( thm.accent ? thm.accent : RGB(0,120,215), bg, dark ? 62 : 82 );
        int w = di->rcItem.right - di->rcItem.left, h = di->rcItem.bottom - di->rcItem.top;
        RECT rc = { 0, 0, w, h }, tr;
        int cy = h / 2;
        HGDIOBJ old_font;
        HDC dc;
        HBITMAP bmp, old_bmp;
        HBRUSH brush;
        const WCHAR *tab;

        if (di->CtlType != ODT_MENU || !d || w <= 0 || h <= 0) return FALSE;
        if (!menu_font) menu_font = ui_create_font( ui_scale( 13 ), FW_NORMAL );

        /* everything is drawn off-screen first and copied in one go: no flicker while the highlight moves */
        dc = CreateCompatibleDC( di->hDC );
        bmp = CreateCompatibleBitmap( di->hDC, w, h );
        old_bmp = SelectObject( dc, bmp );

        brush = CreateSolidBrush( bg );
        FillRect( dc, &rc, brush );
        DeleteObject( brush );

        if (d->sep)
        {
            HPEN pen = CreatePen( PS_SOLID, 1, dark ? RGB(80,80,80) : RGB(218,218,218) );
            HGDIOBJ old = SelectObject( dc, pen );

            MoveToEx( dc, ui_scale( 12 ), cy, NULL );
            LineTo( dc, w - ui_scale( 12 ), cy );
            SelectObject( dc, old );
            DeleteObject( pen );
            BitBlt( di->hDC, di->rcItem.left, di->rcItem.top, w, h, dc, 0, 0, SRCCOPY );
            SelectObject( dc, old_bmp );
            DeleteObject( bmp );
            DeleteDC( dc );
            *result = TRUE;
            return TRUE;
        }

        if (hot)                                           /* rounded highlight, inset from the edges */
        {
            HBRUSH hb = CreateSolidBrush( hl ), ob;
            HPEN op = SelectObject( dc, GetStockObject( NULL_PEN ) );

            ob = SelectObject( dc, hb );
            RoundRect( dc, ui_scale( 2 ), 0, w - ui_scale( 2 ) + 1, h + 1, ui_scale( 3 ), ui_scale( 3 ) );
            SelectObject( dc, ob );
            SelectObject( dc, op );
            DeleteObject( hb );
        }

        if (d->disabled) fg = dark ? RGB(130,130,130) : RGB(160,160,160);
        if (d->checked) ui_draw_glyph( dc, GLYPH_CHECK, ui_scale( 22 ), cy, ui_scale( 16 ), fg );
        else if (d->glyph != GLYPH_NONE) ui_draw_glyph( dc, d->glyph, ui_scale( 22 ), cy, ui_scale( 16 ), fg );

        old_font = SelectObject( dc, menu_font );
        SetBkMode( dc, TRANSPARENT );
        SetTextColor( dc, fg );
        tr = rc;
        tr.left += ui_scale( 44 );
        tr.right -= ui_scale( d->popup ? 26 : 12 );
        tab = wcschr( d->text, '\t' );
        if (tab)                                           /* "Text<TAB>Ctrl+X": shortcut is right-aligned and dimmed */
        {
            RECT sr = tr;

            SetTextColor( dc, d->disabled ? fg : ui_blend( fg, bg, 40 ) );
            DrawTextW( dc, tab + 1, -1, &sr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX );
            SetTextColor( dc, fg );
            DrawTextW( dc, d->text, (int)(tab - d->text), &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        }
        else DrawTextW( dc, d->text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        SelectObject( dc, old_font );
        if (d->popup) ui_draw_glyph( dc, GLYPH_RIGHT, w - ui_scale( 14 ), cy, ui_scale( 16 ), fg );

        BitBlt( di->hDC, di->rcItem.left, di->rcItem.top, w, h, dc, 0, 0, SRCCOPY );
        SelectObject( dc, old_bmp );
        DeleteObject( bmp );
        DeleteDC( dc );
        *result = TRUE;
        return TRUE;
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* wallpaper                                                            */
/* ------------------------------------------------------------------ */

/* GDI+ load keeping the aspect ratio, at most maxw x maxh; *out is malloc()ed straight ARGB */
static BOOL gdip_load_fit( const WCHAR *file, int maxw, int maxh, int *ow, int *oh, DWORD **out )
{
    int (WINAPI *pStartup)( ULONG_PTR *, const gdip_startup_input *, void * );
    void (WINAPI *pShutdown)( ULONG_PTR );
    int (WINAPI *pFromFile)( const WCHAR *, void ** );
    int (WINAPI *pWidth)( void *, UINT * );
    int (WINAPI *pHeight)( void *, UINT * );
    int (WINAPI *pThumbnail)( void *, UINT, UINT, void **, void *, void * );
    int (WINAPI *pLock)( void *, const gdip_rect *, UINT, INT, gdip_bitmap_data * );
    int (WINAPI *pUnlock)( void *, gdip_bitmap_data * );
    int (WINAPI *pDispose)( void * );
    gdip_startup_input input;
    gdip_bitmap_data data;
    gdip_rect rect;
    ULONG_PTR token = 0;
    void *bitmap = NULL, *thumb = NULL;
    UINT iw = 0, ih = 0;
    int tw, th, y;
    HMODULE gp;
    BOOL ok = FALSE;

    if (!(gp = LoadLibraryW( L"gdiplus.dll" ))) return FALSE;
    pStartup   = (void *)GetProcAddress( gp, "GdiplusStartup" );
    pShutdown  = (void *)GetProcAddress( gp, "GdiplusShutdown" );
    pFromFile  = (void *)GetProcAddress( gp, "GdipCreateBitmapFromFile" );
    pWidth     = (void *)GetProcAddress( gp, "GdipGetImageWidth" );
    pHeight    = (void *)GetProcAddress( gp, "GdipGetImageHeight" );
    pThumbnail = (void *)GetProcAddress( gp, "GdipGetImageThumbnail" );
    pLock      = (void *)GetProcAddress( gp, "GdipBitmapLockBits" );
    pUnlock    = (void *)GetProcAddress( gp, "GdipBitmapUnlockBits" );
    pDispose   = (void *)GetProcAddress( gp, "GdipDisposeImage" );
    if (!pStartup || !pShutdown || !pFromFile || !pWidth || !pHeight || !pThumbnail || !pLock || !pUnlock || !pDispose) goto done;

    memset( &input, 0, sizeof(input) );
    input.version = 1;
    if (pStartup( &token, &input, NULL )) goto done;

    if (!pFromFile( file, &bitmap ) && !pWidth( bitmap, &iw ) && !pHeight( bitmap, &ih ) && iw && ih)
    {
        tw = iw; th = ih;
        if (tw > maxw) { th = th * maxw / tw; tw = maxw; }
        if (th > maxh) { tw = tw * maxh / th; th = maxh; }
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
        if (!pThumbnail( bitmap, tw, th, &thumb, NULL, NULL ))
        {
            rect.x = rect.y = 0; rect.w = tw; rect.h = th;
            memset( &data, 0, sizeof(data) );
            if (!pLock( thumb, &rect, 1, 0x0026200A, &data ) && (*out = malloc( (size_t)tw * th * sizeof(DWORD) )))
            {
                for (y = 0; y < th; y++)
                    memcpy( *out + (size_t)y * tw, (BYTE *)data.scan0 + (ptrdiff_t)y * data.stride, tw * sizeof(DWORD) );
                pUnlock( thumb, &data );
                *ow = tw; *oh = th;
                ok = TRUE;
            }
        }
    }
    if (thumb) pDispose( thumb );
    if (bitmap) pDispose( bitmap );
    pShutdown( token );
done:
    FreeLibrary( gp );
    return ok;
}

static BOOL write_bmp24( const WCHAR *path, const DWORD *argb, int w, int h )
{
    BITMAPFILEHEADER fh;
    BITMAPINFOHEADER ih;
    int row = (w * 3 + 3) & ~3, x, y;
    BYTE *line;
    HANDLE f;
    DWORD written;
    BOOL ok = TRUE;

    if (!(line = malloc( row ))) return FALSE;
    f = CreateFileW( path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
    if (f == INVALID_HANDLE_VALUE) { free( line ); return FALSE; }

    memset( &fh, 0, sizeof(fh) );
    memset( &ih, 0, sizeof(ih) );
    fh.bfType = 0x4d42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + row * h;
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = h;                 /* bottom-up */
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = row * h;
    ok = WriteFile( f, &fh, sizeof(fh), &written, NULL ) && WriteFile( f, &ih, sizeof(ih), &written, NULL );
    for (y = h - 1; ok && y >= 0; y--)
    {
        memset( line, 0, row );
        for (x = 0; x < w; x++)
        {
            DWORD p = argb[(size_t)y * w + x];
            int a = p >> 24;

            line[x * 3 + 0] = (BYTE)(((p & 0xff) * a) / 255);              /* composited over black */
            line[x * 3 + 1] = (BYTE)((((p >> 8) & 0xff) * a) / 255);
            line[x * 3 + 2] = (BYTE)((((p >> 16) & 0xff) * a) / 255);
        }
        ok = WriteFile( f, line, row, &written, NULL ) && written == (DWORD)row;
    }
    CloseHandle( f );
    free( line );
    return ok;
}

/* style: 0 fill, 1 fit, 2 stretch, 3 tile, 4 center (same meaning as Windows 10) */
BOOL ui_set_wallpaper( const WCHAR *path, int style )
{
    static const WCHAR *const wps[] = { L"10", L"6", L"2", L"0", L"0" };
    WCHAR bmp[MAX_PATH], dir[MAX_PATH];
    const WCHAR *use = path;
    HKEY key;

    if (style < 0 || style > 4) style = 0;
    if (!RegCreateKeyExW( HKEY_CURRENT_USER, L"Control Panel\\Desktop", 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL ))
    {
        RegSetValueExW( key, L"WallpaperStyle", 0, REG_SZ, (const BYTE *)wps[style], (lstrlenW( wps[style] ) + 1) * sizeof(WCHAR) );
        RegSetValueExW( key, L"TileWallpaper", 0, REG_SZ, (const BYTE *)(style == 3 ? L"1" : L"0"), 2 * sizeof(WCHAR) );
        RegCloseKey( key );
    }

    if (path && path[0] && lstrcmpiW( find_ext( path ), L".bmp" ))     /* Wine loads bitmaps only: convert */
    {
        DWORD *argb = NULL;
        int w = 0, h = 0;
        BOOL ok;

        if (!gdip_load_fit( path, GetSystemMetrics( SM_CXSCREEN ), GetSystemMetrics( SM_CYSCREEN ), &w, &h, &argb )) return FALSE;
        if (FAILED( SHGetFolderPathW( NULL, CSIDL_APPDATA | CSIDL_FLAG_CREATE, NULL, 0, dir ) )) { free( argb ); return FALSE; }
        wsprintfW( bmp, L"%s\\explorer_wallpaper.bmp", dir );
        ok = write_bmp24( bmp, argb, w, h );
        free( argb );
        if (!ok) return FALSE;
        use = bmp;
    }
    return SystemParametersInfoW( SPI_SETDESKWALLPAPER, 0, (PVOID)use, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE );
}

BOOL ui_pick_wallpaper( HWND owner )
{
    static const WCHAR filter[] = L"Pictures (*.bmp;*.png;*.jpg;*.jpeg;*.gif)\0*.bmp;*.png;*.jpg;*.jpeg;*.gif\0All files (*.*)\0*.*\0\0";
    WCHAR path[MAX_PATH];

    if (!ui_browse_file( owner, path, ARRAY_SIZE(path), filter )) return FALSE;
    if (!ui_set_wallpaper( path, tb_cfg.wall_style )) return FALSE;
    lstrcpynW( tb_cfg.wallpaper, path, MAX_PATH );
    tb_settings_save();
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* user icon overrides + fake apps                                      */
/* ------------------------------------------------------------------ */

#define OVR_KEY L"Software\\Wine\\Explorer\\IconOverrides"

static int ovr_generation = 1;

static void ovr_key_name( const WCHAR *key, WCHAR *out, int len )
{
    WCHAR full[MAX_PATH];

    if (key[0] == '@') lstrcpynW( full, key, ARRAY_SIZE(full) );
    else ui_expand_path( key, full, ARRAY_SIZE(full) );
    lstrcpynW( out, full, len );
    CharLowerW( out );
}

BOOL ui_icon_override_get( const WCHAR *key, WCHAR *src, int len )
{
    WCHAR name[MAX_PATH];
    HKEY hkey;
    DWORD type, size = len * sizeof(WCHAR);
    BOOL ok = FALSE;

    if (!key || !key[0]) return FALSE;
    ovr_key_name( key, name, ARRAY_SIZE(name) );
    if (RegOpenKeyExW( HKEY_CURRENT_USER, OVR_KEY, 0, KEY_READ, &hkey )) return FALSE;
    if (!RegQueryValueExW( hkey, name, NULL, &type, (BYTE *)src, &size ) && type == REG_SZ && src[0])
    {
        src[len - 1] = 0;
        ok = GetFileAttributesW( src ) != INVALID_FILE_ATTRIBUTES;
    }
    RegCloseKey( hkey );
    return ok;
}

void ui_icon_override_set( const WCHAR *key, const WCHAR *src )
{
    WCHAR name[MAX_PATH];
    HKEY hkey;

    if (!key || !key[0]) return;
    ovr_key_name( key, name, ARRAY_SIZE(name) );
    if (RegCreateKeyExW( HKEY_CURRENT_USER, OVR_KEY, 0, NULL, 0, KEY_WRITE, NULL, &hkey, NULL )) return;
    if (src && src[0]) RegSetValueExW( hkey, name, 0, REG_SZ, (const BYTE *)src, (lstrlenW( src ) + 1) * sizeof(WCHAR) );
    else RegDeleteValueW( hkey, name );
    RegCloseKey( hkey );
    ovr_generation++;
}

static HICON argb_to_icon( const DWORD *px, int size )
{
    struct ui_canvas cv;
    ICONINFO ii;
    HBITMAP mask;
    HICON icon = NULL;

    memset( &cv, 0, sizeof(cv) );
    if (!ui_canvas_resize( &cv, size, size )) return NULL;
    memcpy( cv.bits, px, (size_t)size * size * sizeof(DWORD) );
    mask = CreateBitmap( size, size, 1, 1, NULL );
    SelectObject( cv.dc, cv.old );
    cv.old = NULL;
    memset( &ii, 0, sizeof(ii) );
    ii.fIcon = TRUE;
    ii.hbmMask = mask;
    ii.hbmColor = cv.bmp;
    icon = CreateIconIndirect( &ii );
    if (mask) DeleteObject( mask );
    ui_canvas_free( &cv );
    return icon;
}

/* any picture / .ico / .exe / .dll as an icon of the given size */
static HICON icon_from_source( const WCHAR *src, int size )
{
    DWORD *px = calloc( (size_t)size * size, sizeof(DWORD) );
    HICON icon = NULL;

    if (!px) return NULL;
    if (ui_load_image_argb( src, size, px )) icon = argb_to_icon( px, size );
    free( px );
    return icon;
}

HICON ui_file_icon( const WCHAR *path, BOOL large )
{
    WCHAR src[MAX_PATH];

    if (path && ui_icon_override_get( path, src, ARRAY_SIZE(src) ))
    {
        HICON icon = icon_from_source( src, large ? 48 : 24 );

        if (icon) return icon;
    }
    return file_icon_real( path, large );
}

/* built-in glyphs (power, documents, pictures, settings, user, menu, search...) can be replaced too */
static const WCHAR *glyph_key( int kind )
{
    switch (kind)
    {
    case GLYPH_POWER:   return L"@power";
    case GLYPH_GEAR:    return L"@settings";
    case GLYPH_DOC:     return L"@documents";
    case GLYPH_PICTURE: return L"@pictures";
    case GLYPH_USER:    return L"@user";
    case GLYPH_MENU:    return L"@menu";
    case GLYPH_SEARCH:  return L"@search";
    case GLYPH_FOLDER:  return L"@folder";
    case GLYPH_APPS:    return L"@apps";
    default:            return NULL;
    }
}

const WCHAR *ui_glyph_override_key( int kind ) { return glyph_key( kind ); }

void ui_draw_glyph( HDC hdc, int kind, int cx, int cy, int size, COLORREF color )
{
    static HICON cache[GLYPH_RUN + 1];
    static int cache_gen[GLYPH_RUN + 1];
    const WCHAR *key = (kind >= 0 && kind <= GLYPH_RUN) ? glyph_key( kind ) : NULL;

    if (key)
    {
        if (cache_gen[kind] != ovr_generation)
        {
            WCHAR src[MAX_PATH];

            if (cache[kind]) { DestroyIcon( cache[kind] ); cache[kind] = NULL; }
            if (ui_icon_override_get( key, src, ARRAY_SIZE(src) )) cache[kind] = icon_from_source( src, 64 );
            cache_gen[kind] = ovr_generation;
        }
        if (cache[kind])
        {
            DrawIconEx( hdc, cx - size / 2, cy - size / 2, cache[kind], size, size, 0, NULL, DI_NORMAL );
            return;
        }
    }
    draw_glyph_builtin( hdc, kind, cx, cy, size, color );
}

static const WCHAR icon_filter[] =
    L"Pictures, icons and programs\0*.ico;*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.exe;*.dll\0All files (*.*)\0*.*\0\0";

/* asks for a picture / icon / exe and stores it as the icon of `key` (a path or an "@name") */
BOOL ui_choose_icon( HWND owner, const WCHAR *key )
{
    WCHAR path[MAX_PATH];

    if (!ui_browse_file( owner, path, ARRAY_SIZE(path), icon_filter )) return FALSE;
    ui_icon_override_set( key, path );
    return TRUE;
}

/* Fake application: a Start-menu / desktop shortcut made from any program or picture. The chosen
 * file is what it launches; optionally another picture or exe supplies its icon. */
static BOOL fake_app_old( HWND owner, int csidl, WCHAR *lnk_out, int len )
{
    static const WCHAR target_filter[] = L"Programs and pictures\0*.exe;*.lnk;*.bat;*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.ico\0All files (*.*)\0*.*\0\0";
    WCHAR target[MAX_PATH], dir[MAX_PATH], lnk[MAX_PATH], name[96], icon_src[MAX_PATH];
    const WCHAR *ext;
    IShellLinkW *link = NULL;
    IPersistFile *pf = NULL;
    HRESULT init, hr;
    BOOL ok = FALSE, custom_icon = FALSE;
    int i;

    if (!ui_browse_file( owner, target, ARRAY_SIZE(target), target_filter )) return FALSE;
    if (FAILED( SHGetFolderPathW( NULL, csidl, NULL, 0, dir ) )) return FALSE;
    if (csidl == CSIDL_PROGRAMS)
    {
        lstrcatW( dir, L"\\Custom Apps" );
        CreateDirectoryW( dir, NULL );
    }

    ui_display_name( target, name, ARRAY_SIZE(name) );
    for (i = 0; name[i]; i++) if (wcschr( L"\\/:*?\"<>|", name[i] )) name[i] = '_';
    if (!name[0]) lstrcpyW( name, L"App" );
    wsprintfW( lnk, L"%s\\%s.lnk", dir, name );

    icon_src[0] = 0;
    if (MessageBoxW( owner, L"Use a different picture, icon or program for this app's icon?", L"New app",
                     MB_YESNO | MB_ICONQUESTION ) == IDYES)
        custom_icon = ui_browse_file( owner, icon_src, ARRAY_SIZE(icon_src), icon_filter );

    init = CoInitialize( NULL );
    hr = CoCreateInstance( &CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link );
    if (SUCCEEDED( hr ))
    {
        IShellLinkW_SetPath( link, target );
        ext = wcsrchr( target, '.' );
        if (ext && !lstrcmpiW( ext, L".exe" ) && !custom_icon) IShellLinkW_SetIconLocation( link, target, 0 );
        hr = IShellLinkW_QueryInterface( link, &IID_IPersistFile, (void **)&pf );
        if (SUCCEEDED( hr ))
        {
            ok = SUCCEEDED( IPersistFile_Save( pf, lnk, TRUE ) );
            IPersistFile_Release( pf );
        }
        IShellLinkW_Release( link );
    }
    if (SUCCEEDED( init )) CoUninitialize();
    if (!ok) return FALSE;

    if (custom_icon) ui_icon_override_set( lnk, icon_src );
    else
    {
        ext = wcsrchr( target, '.' );
        if (ext && wcsstr( L".png.jpg.jpeg.bmp.gif.ico", ext )) ui_icon_override_set( lnk, target );
    }
    if (lnk_out) lstrcpynW( lnk_out, lnk, len );
    return TRUE;
}

/* FileAngel-style launcher shortcut: own name, own icon and an optional file / folder to open.
 * Without a target the shortcut opens this file manager. */
static WCHAR cs_name[128], cs_target[MAX_PATH], cs_icon[MAX_PATH];

BOOL ui_custom_shortcut_create( HWND owner, int csidl, WCHAR *lnk_out, int len )
{
    struct fa_field fl[5];
    struct fa_form f;
    WCHAR dir[MAX_PATH], lnk[MAX_PATH], exe[MAX_PATH], args[MAX_PATH + 16];
    IShellLinkW *link = NULL;
    IPersistFile *pf = NULL;
    HRESULT init, hr;
    BOOL ok = FALSE;
    int i, res;

    cs_name[0] = cs_target[0] = cs_icon[0] = 0;
    if (cs_pre_target[0])
    {
        lstrcpynW( cs_target, cs_pre_target, MAX_PATH );
        ui_display_name( cs_target, cs_name, ARRAY_SIZE(cs_name) );
    }
    memset( fl, 0, sizeof(fl) );
    fl[0].kind = FFK_NOTE; fl[0].label = L"Name, icon and the file or folder it opens. The target is optional - empty opens the file manager.";
    fl[1].kind = FFK_EDIT; fl[1].label = L"Name"; fl[1].buf = cs_name; fl[1].cap = 100;
    fl[2].kind = FFK_BROWSE; fl[2].label = L"Opens this file or folder (optional, you can type a folder path)"; fl[2].buf = cs_target; fl[2].cap = MAX_PATH;
    fl[3].kind = FFK_BROWSE; fl[3].label = L"Icon: picture, .ico or program (optional)"; fl[3].buf = cs_icon; fl[3].cap = MAX_PATH;
    memset( &f, 0, sizeof(f) );
    f.title = L"New shortcut"; f.f = fl; f.n = 4; f.btn[0] = L"Create"; f.btn[1] = L"Cancel"; f.nbtn = 2;
    res = fa_form_run( owner, &f );
    if (res != 1) return FALSE;
    if (!cs_name[0])
    {
        if (cs_target[0]) ui_display_name( cs_target, cs_name, ARRAY_SIZE(cs_name) );
        else lstrcpyW( cs_name, L"File manager" );
    }
    for (i = 0; cs_name[i]; i++) if (wcschr( L"\\/:*?\"<>|", cs_name[i] )) cs_name[i] = '_';
    if (FAILED( SHGetFolderPathW( NULL, csidl, NULL, 0, dir ) )) return FALSE;
    wsprintfW( lnk, L"%s\\%s.lnk", dir, cs_name );

    init = CoInitialize( NULL );
    hr = CoCreateInstance( &CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link );
    if (SUCCEEDED( hr ))
    {
        DWORD a = cs_target[0] ? GetFileAttributesW( cs_target ) : INVALID_FILE_ATTRIBUTES;

        if (cs_target[0] && a != INVALID_FILE_ATTRIBUTES)
            IShellLinkW_SetPath( link, cs_target );
        else
        {
            GetModuleFileNameW( NULL, exe, ARRAY_SIZE(exe) );
            IShellLinkW_SetPath( link, exe );
            if (cs_target[0]) wsprintfW( args, L"/n,/root,\"%s\"", cs_target ); else lstrcpyW( args, L"/n" );
            IShellLinkW_SetArguments( link, args );
        }
        hr = IShellLinkW_QueryInterface( link, &IID_IPersistFile, (void **)&pf );
        if (SUCCEEDED( hr ))
        {
            ok = SUCCEEDED( IPersistFile_Save( pf, lnk, TRUE ) );
            IPersistFile_Release( pf );
        }
        IShellLinkW_Release( link );
    }
    if (SUCCEEDED( init )) CoUninitialize();
    if (!ok) return FALSE;
    if (cs_icon[0]) ui_icon_override_set( lnk, cs_icon );
    if (lnk_out) lstrcpynW( lnk_out, lnk, len );
    return TRUE;
}

BOOL ui_fake_app_create( HWND owner, int csidl, WCHAR *lnk_out, int len )
{
    (void)fake_app_old;
    return ui_custom_shortcut_create( owner, csidl, lnk_out, len );
}
