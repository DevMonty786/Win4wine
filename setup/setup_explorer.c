/*
 * setup_explorer.exe - installs / restores the custom Wine explorer.exe.
 *
 * Standalone Win32 program (built with mingw-w64 by the GitHub workflow, NOT
 * part of the Wine tree). Both explorer builds are embedded as resources, so
 * this one file is the whole installer.
 *
 *   setup_explorer.exe                GUI: Install / Restore / Reset settings
 *   setup_explorer.exe /install       no GUI, installs, exit code 0 = all OK
 *   setup_explorer.exe /restore       no GUI, puts the original files back
 *   setup_explorer.exe /reset         no GUI, resets the taskbar settings
 *
 * Safety rules (this is what keeps Wine from breaking):
 *   - refuses to run outside Wine (replacing the real Windows explorer would
 *     leave a machine without a shell);
 *   - checks that each embedded file is a PE of the right architecture before
 *     it writes anything;
 *   - backs every original up ONCE as explorer.exe.orig and refuses to touch a
 *     file whose backup failed;
 *   - writes explorer.exe.new first, then renames it over the target, so a
 *     running explorer never sees a half-written file;
 *   - verifies the size of what it wrote and logs everything to
 *     setup_explorer.log next to the program.
 *
 * License: LGPL 2.1 or later, like the rest of this project.
 */

#include <windows.h>
#include <commctrl.h>
#include <stdarg.h>
#include <wchar.h>
#include <string.h>

#define IDR_EXPLORER32   101
#define IDR_EXPLORER64   102
#define IDR_DLG32        105      /* Windows 10 style file dialog (comdlg32.dll) 32-bit, optional */
#define IDR_DLG64        106      /* ... 64-bit */
#define IDR_W32U32       107      /* win32u.dll with Windows 10 title bar buttons, 32-bit */
#define IDR_W32U64       108      /* ... 64-bit */
#define IDR_CCTL32       109      /* comctl32.dll (also the side-by-side 6.0 copy in winsxs) */
#define IDR_CCTL64       110
#define IDR_GDIP32       111      /* gdiplus.dll (also the copy in winsxs) */
#define IDR_GDIP64       112
#define IDR_W32SO        113      /* win32u.so, the unix side that must travel with win32u.dll */

#define ID_INSTALL       201
#define ID_RESTORE       202
#define ID_RESET         203
#define ID_CLOSE         204
#define ID_LOG           205
#define ID_INFO          206

#define MAX_TARGETS      48
#define KEY_TASKBAR      L"Software\\Wine\\Explorer\\Taskbar"

struct target
{
    WCHAR path[MAX_PATH];
    int   bits;                 /* 32 or 64: which build belongs here */
    int   fm;                   /* 1: one of the Windows folders (system32, syswow64, windir) */
};

static struct target g_targets[MAX_TARGETS];
static int   g_ntargets;
static HWND  g_wnd, g_log;
static WCHAR g_logfile[MAX_PATH];
static BOOL  g_silent;
static BOOL  g_wow64_prefix;
static void  pump_messages(void);

/* ------------------------------------------------------------------ */
/* logging                                                              */
/* ------------------------------------------------------------------ */

static void say( const WCHAR *fmt, ... )
{
    WCHAR line[1100];
    WCHAR full[1110];
    va_list ap;
    char utf8[3400];
    int n;

    va_start( ap, fmt );
    wvsprintfW( line, fmt, ap );
    va_end( ap );
    lstrcpyW( full, line );
    lstrcatW( full, L"\r\n" );

    if (g_log)
    {
        int len = GetWindowTextLengthW( g_log );

        SendMessageW( g_log, EM_SETSEL, len, len );
        SendMessageW( g_log, EM_REPLACESEL, FALSE, (LPARAM)full );
        pump_messages();
    }
    if (g_logfile[0])
    {
        HANDLE f = CreateFileW( g_logfile, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, NULL );
        if (f != INVALID_HANDLE_VALUE)
        {
            DWORD written;

            n = WideCharToMultiByte( CP_UTF8, 0, full, -1, utf8, sizeof(utf8), NULL, NULL );
            if (n > 1) WriteFile( f, utf8, n - 1, &written, NULL );
            CloseHandle( f );
        }
    }
}

/* ------------------------------------------------------------------ */
/* environment checks                                                   */
/* ------------------------------------------------------------------ */

static BOOL running_on_wine( WCHAR *version, int len )
{
    HMODULE ntdll = GetModuleHandleW( L"ntdll.dll" );
    const char *(__cdecl *get_version)(void) = NULL;
    HKEY key;

    version[0] = 0;
    if (ntdll) get_version = (const char *(__cdecl *)(void))GetProcAddress( ntdll, "wine_get_version" );
    if (get_version)
    {
        MultiByteToWideChar( CP_ACP, 0, get_version(), -1, version, len );
        return TRUE;
    }
    if (!RegOpenKeyExW( HKEY_CURRENT_USER, L"Software\\Wine", 0, KEY_READ, &key ))
    {
        RegCloseKey( key );
        lstrcpynW( version, L"(unknown)", len );
        return TRUE;
    }
    return FALSE;
}

static BOOL dir_exists( const WCHAR *path )
{
    DWORD a = GetFileAttributesW( path );

    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL file_exists( const WCHAR *path )
{
    DWORD a = GetFileAttributesW( path );

    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static DWORD file_size( const WCHAR *path )
{
    WIN32_FILE_ATTRIBUTE_DATA d;

    if (!GetFileAttributesExW( path, GetFileExInfoStandard, &d )) return 0;
    return d.nFileSizeLow;
}

/* a 32-bit setup running inside a 64-bit prefix would otherwise see
 * system32 redirected to syswow64 */
static void disable_fs_redirection(void)
{
    BOOL (WINAPI *disable)( PVOID * );
    PVOID old = NULL;
    HMODULE k32 = GetModuleHandleW( L"kernel32.dll" );

    disable = k32 ? (BOOL (WINAPI *)( PVOID * ))GetProcAddress( k32, "Wow64DisableWow64FsRedirection" ) : NULL;
    if (disable) disable( &old );
}

/* ------------------------------------------------------------------ */
/* embedded builds                                                      */
/* ------------------------------------------------------------------ */

static const BYTE *get_resource( int id, DWORD *size )
{
    HRSRC res = FindResourceW( NULL, MAKEINTRESOURCEW( id ), RT_RCDATA );
    HGLOBAL mem;

    *size = 0;
    if (!res) return NULL;
    if (!(mem = LoadResource( NULL, res ))) return NULL;
    *size = SizeofResource( NULL, res );
    return LockResource( mem );
}

static BOOL check_pe( const BYTE *data, DWORD size, WORD machine )
{
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)data;
    DWORD off;

    if (!data || size < 0x1000 || dos->e_magic != IMAGE_DOS_SIGNATURE) return FALSE;
    off = (DWORD)dos->e_lfanew;
    if (off < sizeof(*dos) || off + 4 + sizeof(IMAGE_FILE_HEADER) > size) return FALSE;
    if (*(const DWORD *)(data + off) != IMAGE_NT_SIGNATURE) return FALSE;
    return ((const IMAGE_FILE_HEADER *)(data + off + 4))->Machine == machine;
}

/* ------------------------------------------------------------------ */
/* finding the files to replace                                         */
/* ------------------------------------------------------------------ */

static int add_target( const WCHAR *path, int bits )
{
    int i;

    for (i = 0; i < g_ntargets; i++)
        if (!lstrcmpiW( g_targets[i].path, path )) return i;
    if (g_ntargets >= MAX_TARGETS) return -1;
    lstrcpynW( g_targets[g_ntargets].path, path, MAX_PATH );
    g_targets[g_ntargets].bits = bits;
    g_targets[g_ntargets].fm = 0;
    return g_ntargets++;
}

static void add_windows_target( const WCHAR *path, int bits )
{
    int i = add_target( path, bits );

    if (i >= 0) g_targets[i].fm = 1;       /* the file manager lives next to these three only */
}

static void classify_and_add( const WCHAR *path )
{
    WCHAR low[MAX_PATH];

    lstrcpynW( low, path, MAX_PATH );
    CharLowerBuffW( low, lstrlenW( low ) );
    if (wcsstr( low, L"x86_64-windows" )) add_target( path, 64 );
    else if (wcsstr( low, L"i386-windows" )) add_target( path, 32 );
    else say( L"[skip] other architecture, no matching build embedded: %s", path );
}

static void scan_dir( const WCHAR *dir, int depth )
{
    WIN32_FIND_DATAW fd;
    WCHAR pattern[MAX_PATH], sub[MAX_PATH];
    HANDLE h;

    if (lstrlenW( dir ) + 3 >= MAX_PATH) return;
    wsprintfW( pattern, L"%s\\*", dir );
    if ((h = FindFirstFileW( pattern, &fd )) == INVALID_HANDLE_VALUE) return;

    do
    {
        if (fd.cFileName[0] == '.' && (!fd.cFileName[1] || (fd.cFileName[1] == '.' && !fd.cFileName[2])))
            continue;
        if (lstrlenW( dir ) + 1 + lstrlenW( fd.cFileName ) >= MAX_PATH) continue;
        wsprintfW( sub, L"%s\\%s", dir, fd.cFileName );

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && depth < 4)
                scan_dir( sub, depth + 1 );
        }
        else if (!lstrcmpiW( fd.cFileName, L"explorer.exe" )) classify_and_add( sub );
    }
    while (FindNextFileW( h, &fd ));
    FindClose( h );
}

static void collect_targets(void)
{
    static const WCHAR *const roots[] =
    {
        L"Z:\\opt\\wine\\lib", L"Z:\\opt\\wine\\lib64", L"Z:\\usr\\lib\\wine",
        L"Z:\\usr\\lib64\\wine", L"Z:\\usr\\lib32\\wine"
    };
    WCHAR windir[MAX_PATH], p[MAX_PATH];
    int sys_bits;
    unsigned int i;

    g_ntargets = 0;
    GetWindowsDirectoryW( windir, MAX_PATH );

    wsprintfW( p, L"%s\\syswow64", windir );
    g_wow64_prefix = dir_exists( p );
    sys_bits = g_wow64_prefix ? 64 : 32;

    wsprintfW( p, L"%s\\explorer.exe", windir );          add_windows_target( p, sys_bits );
    wsprintfW( p, L"%s\\system32\\explorer.exe", windir );
    if (dir_exists( windir )) add_windows_target( p, sys_bits );
    if (g_wow64_prefix)
    {
        wsprintfW( p, L"%s\\syswow64\\explorer.exe", windir );
        add_windows_target( p, 32 );
    }

    for (i = 0; i < sizeof(roots) / sizeof(roots[0]); i++)
        if (dir_exists( roots[i] )) scan_dir( roots[i], 0 );
}

/* ------------------------------------------------------------------ */
/* components, locations and the replace engine                         */
/* ------------------------------------------------------------------ */

struct component
{
    const WCHAR *file;          /* file name inside every location */
    const WCHAR *label;         /* text of the check box */
    int   res32, res64;         /* embedded builds */
    BOOL  selected;
    BOOL  create;               /* may be created where it does not exist yet */
    BOOL  need_sig;             /* must carry Wine's "builtin DLL" mark so it loads like the original */
    const WCHAR *sxs;           /* side-by-side folder name part in C:\windows\winsxs, NULL = no copy there */
    BOOL  unix_lib;             /* an ELF library for the x86_64-unix folder (res64 only) */
};

static struct component g_comp[] =
{
    { L"explorer.exe",   L"Custom explorer: taskbar, Start menu, desktop and the File Explorer window",
      IDR_EXPLORER32, IDR_EXPLORER64, TRUE,  FALSE, FALSE, NULL, FALSE },
    { L"comdlg32.dll",   L"Open / Save dialog with the recent-files drop-down (comdlg32.dll)",
      IDR_DLG32,      IDR_DLG64,      TRUE,  FALSE, TRUE,  NULL, FALSE },
    { L"win32u.dll",     L"Windows 10 title bar buttons: win32u.dll (installed together with win32u.so)",
      IDR_W32U32,     IDR_W32U64,     FALSE, FALSE, TRUE,  NULL, FALSE },
    { L"win32u.so",      L"win32u.so for x86_64-unix (the pair of win32u.dll)",
      0,              IDR_W32SO,      FALSE, FALSE, FALSE, NULL, TRUE },
    { L"comctl32.dll",   L"Common controls 6.0: comctl32.dll, also in winsxs - advanced",
      IDR_CCTL32,     IDR_CCTL64,     FALSE, FALSE, TRUE,  L"microsoft.windows.common-controls_6595b64144ccf1df_6.", FALSE },
    { L"gdiplus.dll",    L"GDI+: gdiplus.dll, also in winsxs - advanced",
      IDR_GDIP32,     IDR_GDIP64,     FALSE, FALSE, TRUE,  L"microsoft.windows.gdiplus_6595b64144ccf1df", FALSE },
    { L"wfm.exe",        L"Use the File Explorer as Winlator's file manager (C:\\windows\\wfm.exe)",
      IDR_EXPLORER32, IDR_EXPLORER64, FALSE, TRUE,  FALSE, NULL, FALSE },
};
#define N_COMP ((int)(sizeof(g_comp) / sizeof(g_comp[0])))

struct location
{
    WCHAR dir[MAX_PATH];
    int   bits;                 /* 32 / 64 */
    int   windows;              /* 1: a folder of the Windows prefix (system32, syswow64, ...) */
    BOOL  selected;
    WCHAR label[MAX_PATH + 24];
};

#define MAX_LOC 16
static struct location g_loc[MAX_LOC];
static int  g_nloc;
static BOOL g_ask_retry = TRUE;

static BOOL files_equal_mem( const WCHAR *path, const BYTE *data, DWORD size )
{
    HANDLE f = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL );
    BYTE *buf;
    DWORD got = 0, total = 0, sz;
    BOOL same = FALSE;

    if (f == INVALID_HANDLE_VALUE) return FALSE;
    sz = GetFileSize( f, NULL );
    if (sz != size || !(buf = HeapAlloc( GetProcessHeap(), 0, size ? size : 1 ))) { CloseHandle( f ); return FALSE; }
    while (total < size && ReadFile( f, buf + total, size - total, &got, NULL ) && got) total += got;
    same = total == size && !memcmp( buf, data, size );
    HeapFree( GetProcessHeap(), 0, buf );
    CloseHandle( f );
    return same;
}

static BOOL files_equal( const WCHAR *a, const WCHAR *b )
{
    HANDLE f = CreateFileW( a, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL );
    BYTE *buf;
    DWORD size, got = 0, total = 0;
    BOOL same = FALSE;

    if (f == INVALID_HANDLE_VALUE) return FALSE;
    size = GetFileSize( f, NULL );
    if (size == INVALID_FILE_SIZE || !(buf = HeapAlloc( GetProcessHeap(), 0, size ? size : 1 ))) { CloseHandle( f ); return FALSE; }
    while (total < size && ReadFile( f, buf + total, size - total, &got, NULL ) && got) total += got;
    CloseHandle( f );
    same = total == size && files_equal_mem( b, buf, size );
    HeapFree( GetProcessHeap(), 0, buf );
    return same;
}

static BOOL write_new_file( const WCHAR *path, const BYTE *data, DWORD size )
{
    HANDLE f;
    DWORD written = 0;
    BOOL ok;

    SetFileAttributesW( path, FILE_ATTRIBUTE_NORMAL );
    f = CreateFileW( path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
    if (f == INVALID_HANDLE_VALUE) return FALSE;
    ok = WriteFile( f, data, size, &written, NULL ) && written == size;
    FlushFileBuffers( f );
    CloseHandle( f );
    return ok && files_equal_mem( path, data, size );
}

/* force: drop the read-only flag, rename over, else move the old file aside, else copy over */
static BOOL force_swap( const WCHAR *target, const WCHAR *staged )
{
    WCHAR aside[MAX_PATH];

    SetFileAttributesW( target, FILE_ATTRIBUTE_NORMAL );
    if (MoveFileExW( staged, target, MOVEFILE_REPLACE_EXISTING )) return TRUE;

    wsprintfW( aside, L"%s.old", target );
    DeleteFileW( aside );
    if (file_exists( target ) && MoveFileExW( target, aside, MOVEFILE_REPLACE_EXISTING ))
    {
        if (MoveFileExW( staged, target, MOVEFILE_REPLACE_EXISTING )) { DeleteFileW( aside ); return TRUE; }
        MoveFileExW( aside, target, MOVEFILE_REPLACE_EXISTING );             /* put the original back */
    }
    if (CopyFileW( staged, target, FALSE )) { DeleteFileW( staged ); return TRUE; }
    return FALSE;
}

/* a build made by Wine's own tools carries this mark in its DOS stub; without it the loader would
 * treat the file as a native Windows DLL instead of a builtin one */
static BOOL has_builtin_sig( const BYTE *data, DWORD size )
{
    static const char sig[] = "Wine builtin DLL";
    DWORD i, lim = size < 0x200 ? size : 0x200;

    for (i = 0; i + sizeof(sig) - 1 <= lim; i++)
        if (!memcmp( data + i, sig, sizeof(sig) - 1 )) return TRUE;
    return FALSE;
}

static BOOL check_elf( const BYTE *data, DWORD size )      /* x86-64 shared object */
{
    return data && size > 0x1000 && !memcmp( data, "\x7f""ELF", 4 ) && data[4] == 2 /* 64-bit */ &&
           data[18] == 0x3E && data[19] == 0;                  /* EM_X86_64 */
}

static void location_label( struct location *l )
{
    wsprintfW( l->label, L"%s  (%d-bit)", l->dir, l->bits );
}

/* the folders of C:\\windows\\winsxs that belong to a component: "<arch>_<assembly name>_<token>_<version>_none_<hash>" */
static int sxs_arch( const WCHAR *name )
{
    if (!_wcsnicmp( name, L"amd64_", 6 )) return 64;
    if (!_wcsnicmp( name, L"x86_", 4 ) || !_wcsnicmp( name, L"wow64_", 6 )) return 32;
    return 0;
}

static BOOL name_has( const WCHAR *name, const WCHAR *part )
{
    WCHAR low[MAX_PATH], p[MAX_PATH];

    lstrcpynW( low, name, MAX_PATH ); CharLowerBuffW( low, lstrlenW( low ) );
    lstrcpynW( p, part, MAX_PATH );   CharLowerBuffW( p, lstrlenW( p ) );
    return wcsstr( low, p ) != NULL;
}

static void add_location( const WCHAR *dir, int bits, int windows )
{
    int i;

    for (i = 0; i < g_nloc; i++)
        if (!lstrcmpiW( g_loc[i].dir, dir ))
        {
            if (windows) g_loc[i].windows = 1;
            return;
        }
    if (g_nloc >= MAX_LOC) return;
    lstrcpynW( g_loc[g_nloc].dir, dir, MAX_PATH );
    g_loc[g_nloc].bits = bits;
    g_loc[g_nloc].windows = windows;
    g_loc[g_nloc].selected = TRUE;
    location_label( &g_loc[g_nloc] );
    g_nloc++;
}

/* system32, syswow64, Z:\opt\wine\lib\wine\i386-windows, ...\x86_64-windows, found from where explorer.exe lives */
static void ensure_locations(void)
{
    int i, n0;

    if (g_nloc) return;
    collect_targets();
    for (i = 0; i < g_ntargets; i++)
    {
        WCHAR dir[MAX_PATH], *slash;

        lstrcpynW( dir, g_targets[i].path, MAX_PATH );
        if ((slash = wcsrchr( dir, '\\' ))) *slash = 0;
        add_location( dir, g_targets[i].bits, g_targets[i].fm );
    }
    for (i = 0, n0 = g_nloc; i < n0; i++)         /* ...\\x86_64-windows  ->  ...\\x86_64-unix (the .so libraries) */
    {
        WCHAR dir[MAX_PATH], *tail;

        lstrcpynW( dir, g_loc[i].dir, MAX_PATH );
        if ((tail = wcsrchr( dir, '\\' )) && !lstrcmpiW( tail + 1, L"x86_64-windows" ) &&
            lstrlenW( dir ) + 4 < MAX_PATH)
        {
            lstrcpyW( tail + 1, L"x86_64-unix" );
            if (dir_exists( dir ) && g_nloc < MAX_LOC)
            {
                lstrcpyW( g_loc[g_nloc].dir, dir );
                g_loc[g_nloc].bits = 64;
                g_loc[g_nloc].windows = 3;               /* unix libraries */
                g_loc[g_nloc].selected = TRUE;
                wsprintfW( g_loc[g_nloc].label, L"%s  (unix libraries)", dir );
                g_nloc++;
            }
        }
    }
    {
        WCHAR wd[MAX_PATH], sxs[MAX_PATH];

        GetWindowsDirectoryW( wd, MAX_PATH );
        wsprintfW( sxs, L"%s\\winsxs", wd );
        if (dir_exists( sxs ) && g_nloc < MAX_LOC)
        {
            lstrcpyW( g_loc[g_nloc].dir, sxs );
            g_loc[g_nloc].bits = 0;
            g_loc[g_nloc].windows = 2;                   /* side-by-side folders: both architectures */
            g_loc[g_nloc].selected = TRUE;
            wsprintfW( g_loc[g_nloc].label, L"%s  (side-by-side copies of comctl32 6.0 and gdiplus)", sxs );
            g_nloc++;
        }
    }
    {
        WCHAR wd[MAX_PATH];                      /* C:\\windows itself: Winlator starts wfm.exe from there */

        if (GetWindowsDirectoryW( wd, MAX_PATH )) add_location( wd, g_wow64_prefix ? 64 : 32, 1 );
    }
}

/* 1: retry, 0: skip this file, -1: stop and undo */
static int ask_retry( const WCHAR *path, const WCHAR *why, int attempt )
{
    WCHAR msg[1100];
    int r;

    say( L"[FAIL] %s - %s", path, why );
    if (g_silent || !g_wnd || !g_ask_retry)
    {
        if (attempt < 2) { Sleep( 400 ); return 1; }       /* a couple of quiet retries */
        return 0;
    }
    wsprintfW( msg, L"Setup could not replace this file:\n\n%s\n\n%s\n\nRetry: try again.\nIgnore: leave this file as it is.\nAbort: stop and put everything back.",
               path, why );
    r = MessageBoxW( g_wnd, msg, L"Custom Explorer Setup", MB_ABORTRETRYIGNORE | MB_ICONWARNING );
    return r == IDRETRY ? 1 : (r == IDIGNORE ? 0 : -1);
}

#define MAX_JOBS 64
struct job
{
    WCHAR path[MAX_PATH], orig[MAX_PATH], staged[MAX_PATH];
    const BYTE *data;
    DWORD size;
    int   bits;
    BOOL  existed, staged_ok, swapped, skipped;
};
static struct job g_jobs[MAX_JOBS];
static int g_njobs;

static void add_job( const WCHAR *path, int bits, const BYTE *data, DWORD size, BOOL create )
{
    struct job *j;
    int i;

    if (g_njobs >= MAX_JOBS) return;
    for (i = 0; i < g_njobs; i++) if (!lstrcmpiW( g_jobs[i].path, path )) return;
    j = &g_jobs[g_njobs];
    memset( j, 0, sizeof(*j) );
    lstrcpynW( j->path, path, MAX_PATH );
    j->existed = file_exists( path );
    if (!j->existed && !create) return;                      /* only replace what is really there */
    wsprintfW( j->orig, L"%s.orig", path );
    wsprintfW( j->staged, L"%s.new", path );
    j->data = data;
    j->size = size;
    j->bits = bits;
    g_njobs++;
}

/* win32u.dll without its win32u.so (or the other way round) crashes Winlator's container: all or nothing */
static void enforce_win32u_pair(void)
{
    int i, dll = 0, so = 0, k = 0;

    for (i = 0; i < g_njobs; i++)
    {
        const WCHAR *name = PathFindFileNameW( g_jobs[i].path );

        if (!lstrcmpiW( name, L"win32u.dll" )) dll++;
        else if (!lstrcmpiW( name, L"win32u.so" )) so++;
    }
    if ((dll != 0) == (so != 0)) return;
    say( L"[STOP] win32u.dll and win32u.so must be installed together (%s is missing here): neither is changed.", dll ? L"win32u.so" : L"win32u.dll" );
    for (i = 0; i < g_njobs; i++)
    {
        const WCHAR *name = PathFindFileNameW( g_jobs[i].path );

        if (!lstrcmpiW( name, L"win32u.dll" ) || !lstrcmpiW( name, L"win32u.so" )) continue;
        g_jobs[k++] = g_jobs[i];
    }
    g_njobs = k;
}

static void plan_jobs(void)
{
    int c, l;

    g_njobs = 0;
    ensure_locations();
    for (c = 0; c < N_COMP; c++)
    {
        DWORD s32 = 0, s64 = 0;
        const BYTE *d32, *d64;
        BOOL ok32, ok64;

        if (!g_comp[c].selected) continue;
        d32 = get_resource( g_comp[c].res32, &s32 );
        d64 = get_resource( g_comp[c].res64, &s64 );
        ok32 = !g_comp[c].unix_lib && check_pe( d32, s32, IMAGE_FILE_MACHINE_I386 );
        ok64 = g_comp[c].unix_lib ? check_elf( d64, s64 ) : check_pe( d64, s64, IMAGE_FILE_MACHINE_AMD64 );
        if (ok32 && g_comp[c].need_sig && !has_builtin_sig( d32, s32 )) { say( L"[STOP] %s (32-bit) is not a Wine builtin build - not used.", g_comp[c].file ); ok32 = FALSE; }
        if (ok64 && g_comp[c].need_sig && !has_builtin_sig( d64, s64 )) { say( L"[STOP] %s (64-bit) is not a Wine builtin build - not used.", g_comp[c].file ); ok64 = FALSE; }
        if (!ok32 && !ok64) { say( L"[skip] this setup does not contain %s.", g_comp[c].file ); continue; }

        for (l = 0; l < g_nloc; l++)
        {
            if (!g_loc[l].selected) continue;
            if (g_loc[l].windows == 3 ? !g_comp[c].unix_lib : g_comp[c].unix_lib) continue;   /* .so only in x86_64-unix */
            if (g_loc[l].windows == 2)                       /* winsxs: look into the matching assembly folders */
            {
                WIN32_FIND_DATAW fd;
                WCHAR pat[MAX_PATH];
                HANDLE h;

                if (!g_comp[c].sxs) continue;
                wsprintfW( pat, L"%s\\*", g_loc[l].dir );
                if ((h = FindFirstFileW( pat, &fd )) == INVALID_HANDLE_VALUE) continue;
                do
                {
                    int bits;
                    WCHAR path[MAX_PATH];

                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !name_has( fd.cFileName, g_comp[c].sxs )) continue;
                    if (!(bits = sxs_arch( fd.cFileName ))) continue;
                    if (bits == 64 ? !ok64 : !ok32) continue;
                    if (lstrlenW( g_loc[l].dir ) + lstrlenW( fd.cFileName ) + lstrlenW( g_comp[c].file ) + 3 >= MAX_PATH) continue;
                    wsprintfW( path, L"%s\\%s\\%s", g_loc[l].dir, fd.cFileName, g_comp[c].file );
                    add_job( path, bits, bits == 64 ? d64 : d32, bits == 64 ? s64 : s32, g_comp[c].create );
                }
                while (FindNextFileW( h, &fd ));
                FindClose( h );
                continue;
            }
            {
                BOOL is64 = g_loc[l].bits == 64;
                WCHAR path[MAX_PATH];

                if (is64 ? !ok64 : !ok32) continue;
                if (g_comp[c].create && g_loc[l].windows != 1) continue;
                wsprintfW( path, L"%s\\%s", g_loc[l].dir, g_comp[c].file );
                add_job( path, g_loc[l].bits, is64 ? d64 : d32, is64 ? s64 : s32, g_comp[c].create );
            }
        }
    }
    enforce_win32u_pair();
}

static void rollback_jobs(void)
{
    int i;

    for (i = g_njobs - 1; i >= 0; i--)
    {
        struct job *j = &g_jobs[i];

        if (j->staged_ok && !j->swapped) DeleteFileW( j->staged );
        if (!j->swapped) continue;
        if (j->existed && file_exists( j->orig ) && force_swap( j->path, (CopyFileW( j->orig, j->staged, FALSE ), j->staged) ))
            say( L"[undo] %s", j->path );
        else if (!j->existed && DeleteFileW( j->path ))
            say( L"[undo] removed %s", j->path );
    }
}

/* 1. back up + stage + verify every file, 2. swap them in one after the other and verify again;
 * a failure can be retried, skipped or undone completely */
static int run_jobs(void)
{
    int i, failed = 0;

    for (i = 0; i < g_njobs; i++)
    {
        struct job *j = &g_jobs[i];
        int attempt = 0, r;

        for (;;)
        {
            WCHAR dir[MAX_PATH], *slash;

            lstrcpynW( dir, j->path, MAX_PATH );
            if ((slash = wcsrchr( dir, '\\' ))) *slash = 0;
            if (!dir_exists( dir )) { j->skipped = TRUE; break; }
            if (j->existed && !file_exists( j->orig ) && !CopyFileW( j->path, j->orig, TRUE ))
                r = ask_retry( j->path, L"The original could not be saved as .orig first, so it is left alone.", attempt++ );
            else if (!write_new_file( j->staged, j->data, j->size ))
                r = ask_retry( j->path, L"The new file could not be written next to it or did not verify.", attempt++ );
            else { j->staged_ok = TRUE; break; }
            DeleteFileW( j->staged );
            if (r == 1) continue;
            if (r < 0) { rollback_jobs(); say( L"Aborted. Nothing was changed." ); return g_njobs; }
            j->skipped = TRUE; failed++;
            break;
        }
    }

    for (i = 0; i < g_njobs; i++)
    {
        struct job *j = &g_jobs[i];
        int attempt = 0;

        if (j->skipped || !j->staged_ok) continue;
        for (;;)
        {
            int r;

            if (force_swap( j->path, j->staged ) && files_equal_mem( j->path, j->data, j->size ))
            {
                j->swapped = TRUE;
                say( L"[ OK ] %s  (%d-bit, %lu bytes, verified)", j->path, j->bits, j->size );
                break;
            }
            r = ask_retry( j->path, L"The file could not be replaced, or what was written is not identical to the new file.", attempt++ );
            if (r == 1) { if (!file_exists( j->staged )) write_new_file( j->staged, j->data, j->size ); continue; }
            DeleteFileW( j->staged );
            if (r < 0) { rollback_jobs(); say( L"Aborted. The files already replaced were put back." ); return g_njobs; }
            failed++;
            break;
        }
    }
    return failed;
}

static int restore_path( const WCHAR *path, BOOL create )
{
    WCHAR orig[MAX_PATH], staged[MAX_PATH];
    int attempt = 0, failed = 0;

    wsprintfW( orig, L"%s.orig", path );
    wsprintfW( staged, L"%s.new", path );
    if (!file_exists( orig ))
    {
        if (create && file_exists( path ))
        {
            if (DeleteFileW( path )) say( L"[ OK ] removed %s", path );
            else say( L"[skip] could not remove %s (in use? restart the container first)", path );
        }
        return 0;
    }
    for (;;)
    {
        int r;

        if (CopyFileW( orig, staged, FALSE ) && force_swap( path, staged ) && files_equal( path, orig ))
        {
            say( L"[ OK ] restored %s  (verified)", path );
            return 0;
        }
        DeleteFileW( staged );
        r = ask_retry( path, L"The original could not be put back.", attempt++ );
        if (r == 1) continue;
        failed++;
        return r < 0 ? -1000 : failed;
    }
}

/* an older Setup may have installed winshellfm.exe (the removed Files app): take it away */
static void remove_old_files_app(void)
{
    int l;

    ensure_locations();
    for (l = 0; l < g_nloc; l++)
    {
        WCHAR path[MAX_PATH], orig[MAX_PATH];

        if (g_loc[l].windows != 1) continue;
        wsprintfW( path, L"%s\\winshellfm.exe", g_loc[l].dir );
        wsprintfW( orig, L"%s.orig", path );
        if (file_exists( path ))
        {
            SetFileAttributesW( path, FILE_ATTRIBUTE_NORMAL );
            if (DeleteFileW( path )) say( L"[ OK ] removed the old Files app: %s", path );
            else say( L"[skip] could not remove %s (in use? restart the container first)", path );
        }
        if (file_exists( orig )) DeleteFileW( orig );
    }
}

static int do_restore_files(void)
{
    int c, l, failed = 0;

    ensure_locations();
    for (c = 0; c < N_COMP; c++)
    {
        if (!g_comp[c].selected) continue;
        for (l = 0; l < g_nloc; l++)
        {
            WCHAR path[MAX_PATH];
            int r;

            if (!g_loc[l].selected) continue;
            if (g_loc[l].windows == 3 ? !g_comp[c].unix_lib : g_comp[c].unix_lib) continue;
            if (g_loc[l].windows == 2)
            {
                WIN32_FIND_DATAW fd;
                HANDLE h;

                if (!g_comp[c].sxs) continue;
                wsprintfW( path, L"%s\\*", g_loc[l].dir );
                if ((h = FindFirstFileW( path, &fd )) == INVALID_HANDLE_VALUE) continue;
                do
                {
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !name_has( fd.cFileName, g_comp[c].sxs )) continue;
                    if (lstrlenW( g_loc[l].dir ) + lstrlenW( fd.cFileName ) + lstrlenW( g_comp[c].file ) + 3 >= MAX_PATH) continue;
                    wsprintfW( path, L"%s\\%s\\%s", g_loc[l].dir, fd.cFileName, g_comp[c].file );
                    r = restore_path( path, FALSE );
                    if (r == -1000) { FindClose( h ); return failed + 1; }
                    failed += r;
                }
                while (FindNextFileW( h, &fd ));
                FindClose( h );
                continue;
            }
            wsprintfW( path, L"%s\\%s", g_loc[l].dir, g_comp[c].file );
            r = restore_path( path, g_comp[c].create );
            if (r == -1000) return failed + 1;
            failed += r;
        }
    }
    return failed;
}

static void set_booting_flag( DWORD value )
{
    HKEY key;

    if (RegCreateKeyExW( HKEY_CURRENT_USER, KEY_TASKBAR, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL )) return;
    RegSetValueExW( key, L"Booting", 0, REG_DWORD, (const BYTE *)&value, sizeof(value) );
    RegCloseKey( key );
}
static BOOL environment_ok(void)
{
    WCHAR ver[64];

    if (!running_on_wine( ver, ARRAYSIZE(ver) ))
    {
        say( L"[STOP] This does not look like Wine. Replacing the real Windows explorer.exe could" );
        say( L"       leave the machine without a desktop, so setup refuses to run here." );
        return FALSE;
    }
    return TRUE;
}

static int do_install(void)
{
    int failed;

    say( L"=== Install custom explorer ===" );
    if (!environment_ok()) return 1;
    ensure_locations();
    plan_jobs();
    if (!g_njobs)
    {
        say( L"[STOP] Nothing to install: no selected file exists in the selected folders." );
        say( L"       Nothing was changed." );
        return 1;
    }
    say( L"Prefix: %s system32. %d file(s) will be replaced.", g_wow64_prefix ? L"64-bit" : L"32-bit", g_njobs );
    say( L"x86_64-unix: the unix libraries (*.so) are never replaced; they must stay identical to your container's build." );
    failed = run_jobs();
    remove_old_files_app();
    if (!failed) set_booting_flag( 0 );
    say( failed ? L"Finished with %d problem(s). See above." : L"Done. Restart the Winlator container now.", failed );
    return failed;
}

static int do_restore(void)
{
    int failed;

    say( L"=== Restore the original files ===" );
    if (!environment_ok()) return 1;
    failed = do_restore_files();
    remove_old_files_app();
    say( failed ? L"Finished with %d problem(s)." : L"Done. Restart the Winlator container now.", failed );
    return failed;
}

static int do_reset(void)
{
    say( L"=== Reset taskbar settings ===" );
    RegDeleteKeyW( HKEY_CURRENT_USER, KEY_TASKBAR L"\\Pinned" );
    RegDeleteKeyW( HKEY_CURRENT_USER, KEY_TASKBAR L"\\Tiles" );
    if (RegDeleteKeyW( HKEY_CURRENT_USER, KEY_TASKBAR ) == ERROR_SUCCESS)
        say( L"[ OK ] settings deleted; defaults are used at the next start." );
    else
        say( L"[skip] no saved settings found." );
    return 0;
}

/* ------------------------------------------------------------------ */
/* setup wizard window (looks like a Windows installer)                 */
/* ------------------------------------------------------------------ */

#define ID_BACK     301
#define ID_NEXT     302
#define ID_CANCEL   303
#define ID_TASK1    311
#define ID_TASK2    312
#define ID_TASK3    313
#define ID_OPT_FM   314
#define ID_OPT_DLG  317
#define ID_OPT_W32U 318
#define ID_ACCEPT   315
#define ID_PROGRESS 316
#define WM_RUN_TASK (WM_APP + 1)

#define WIN_W        620
#define WIN_H        460
#define BTN_BAR_H    52
#define BANNER_W     176
#define HEADER_H     64

enum { PG_WELCOME, PG_INFO, PG_TASK, PG_ITEMS, PG_READY, PG_INSTALL, PG_FINISH, PG_COUNT };
enum { TASK_INSTALL, TASK_RESTORE, TASK_RESET };

#define MAX_PCTL 24
#define ID_ITEM_COMP    400      /* + component index */
#define ID_ITEM_LOC     420      /* + location index */
#define ID_ITEM_RETRY   450
static HWND g_pctl[PG_COUNT][MAX_PCTL];
static int  g_pn[PG_COUNT];
static HWND g_bBack, g_bNext, g_bCancel, g_progress, g_status;
static HWND g_info_text, g_ready_text, g_finish_title, g_finish_text, g_accept, g_welcome_info;
static HWND g_chk_comp[8], g_chk_loc[MAX_LOC], g_chk_retry;
static HFONT g_font, g_font_bold, g_font_title, g_font_big;
static HBRUSH g_white;
static int  g_page, g_task = TASK_INSTALL, g_result = 0, g_running;
static int  g_prog;

static void pump_messages(void)
{
    MSG m;

    if (!g_wnd) return;
    if (g_progress && g_running)
    {
        g_prog = g_prog < 92 ? g_prog + 4 : g_prog;
        SendMessageW( g_progress, PBM_SETPOS, g_prog, 0 );
    }
    while (PeekMessageW( &m, NULL, 0, 0, PM_REMOVE ))
    {
        TranslateMessage( &m );
        DispatchMessageW( &m );
    }
}

static HWND add_ctl( int page, const WCHAR *cls, const WCHAR *text, DWORD style, int x, int y, int w, int h, int id )
{
    HWND c = CreateWindowExW( 0, cls, text, WS_CHILD | style, x, y, w, h, g_wnd, (HMENU)(INT_PTR)id, NULL, NULL );

    SendMessageW( c, WM_SETFONT, (WPARAM)g_font, TRUE );
    if (page >= 0 && g_pn[page] < MAX_PCTL) g_pctl[page][g_pn[page]++] = c;
    return c;
}

static void detect_text( WCHAR *out )
{
    WCHAR ver[64];
    DWORD s32 = 0, s64 = 0;

    get_resource( IDR_EXPLORER32, &s32 );
    get_resource( IDR_EXPLORER64, &s64 );
    if (running_on_wine( ver, ARRAYSIZE(ver) ))
        wsprintfW( out, L"Wine %s was detected.\r\nExplorer: 32-bit %lu KB, 64-bit %lu KB.",
                   ver, s32 / 1024, s64 / 1024 );
    else
        lstrcpyW( out, L"Wine was NOT detected. Setup will refuse to change anything outside Wine." );
}

static void set_buttons( void )
{
    const WCHAR *next = L"Next >";

    if (g_page == PG_READY) next = g_task == TASK_INSTALL ? L"Install" : (g_task == TASK_RESTORE ? L"Restore" : L"Reset");
    if (g_page == PG_FINISH) next = L"Finish";
    SetWindowTextW( g_bNext, next );
    EnableWindow( g_bBack, g_page > PG_WELCOME && g_page < PG_INSTALL );
    EnableWindow( g_bNext, !g_running && !(g_page == PG_INFO && SendMessageW( g_accept, BM_GETCHECK, 0, 0 ) != BST_CHECKED) );
    EnableWindow( g_bCancel, !g_running && g_page != PG_FINISH );
    ShowWindow( g_bCancel, g_page == PG_FINISH ? SW_HIDE : SW_SHOW );
    ShowWindow( g_bBack, g_page == PG_FINISH ? SW_HIDE : SW_SHOW );
}

static void prepare_ready_page( void )
{
    WCHAR t[1800], list[900] = L"";
    int c, l, n = 0;

    ensure_locations();
    for (c = 0; c < N_COMP; c++)
        if (g_comp[c].selected) { lstrcatW( list, L"   \x2022  " ); lstrcatW( list, g_comp[c].file ); lstrcatW( list, L"\r\n" ); }
    for (l = 0; l < g_nloc; l++) if (g_loc[l].selected) n++;

    if (g_task == TASK_INSTALL)
        wsprintfW( t, L"Setup is ready to install.\r\n\r\nFiles:\r\n%s\r\n%d folder(s) selected. The original of every file is saved once as <name>.orig,\r\n"
                      L"each new file is written, read back and compared before it is used. If one cannot be replaced you can\r\n"
                      L"retry, skip it, or undo everything. The unix libraries (x86_64-unix) are never touched.\r\n\r\n"
                      L"Click Install to continue, or Back to change your choices.", list, n );
    else if (g_task == TASK_RESTORE)
        wsprintfW( t, L"Setup will put the original files back (from the .orig copies):\r\n%s\r\n%d folder(s) selected.\r\n\r\n"
                      L"Click Restore to continue, or Back to change your choices.", list, n );
    else
        lstrcpyW( t, L"Setup will delete the saved taskbar, Start panel, pins and tiles settings.\r\n"
                     L"Defaults are used at the next start.\r\n\r\nClick Reset to continue, or Back to change your choices." );
    SetWindowTextW( g_ready_text, t );
}

/* the "Choose what to change" page is made when it is shown, because the folders depend on the prefix */
static void build_items_page( void )
{
    int i, y0 = HEADER_H + 14, y, cw = WIN_W;
    HWND h;

    for (i = 0; i < g_pn[PG_ITEMS]; i++) DestroyWindow( g_pctl[PG_ITEMS][i] );
    g_pn[PG_ITEMS] = 0;
    ensure_locations();

    h = add_ctl( PG_ITEMS, L"STATIC", g_task == TASK_RESTORE ? L"Restore these files:" : L"Install / replace these files:", SS_LEFT | WS_VISIBLE, 24, y0 - 4, 280, 18, 0 );
    SendMessageW( h, WM_SETFONT, (WPARAM)g_font_bold, TRUE );
    for (i = 0; i < N_COMP && i < 8; i++)
    {
        g_chk_comp[i] = add_ctl( PG_ITEMS, L"BUTTON", g_comp[i].label, BS_AUTOCHECKBOX | BS_MULTILINE | WS_TABSTOP | WS_VISIBLE,
                                 24, y0 + 20 + i * 36, 290, 34, ID_ITEM_COMP + i );
        SendMessageW( g_chk_comp[i], BM_SETCHECK, g_comp[i].selected ? BST_CHECKED : BST_UNCHECKED, 0 );
    }
    h = add_ctl( PG_ITEMS, L"STATIC", L"In these folders:", SS_LEFT | WS_VISIBLE, 330, y0 - 4, 260, 18, 0 );
    SendMessageW( h, WM_SETFONT, (WPARAM)g_font_bold, TRUE );
    y = y0 + 20;
    for (i = 0; i < g_nloc && i < MAX_LOC; i++)
    {
        g_chk_loc[i] = add_ctl( PG_ITEMS, L"BUTTON", g_loc[i].label, BS_AUTOCHECKBOX | BS_MULTILINE | WS_TABSTOP | WS_VISIBLE,
                                330, y, 266, 34, ID_ITEM_LOC + i );
        SendMessageW( g_chk_loc[i], BM_SETCHECK, g_loc[i].selected ? BST_CHECKED : BST_UNCHECKED, 0 );
        y += 36;
        if (y > WIN_H - BTN_BAR_H - 100) break;
    }
    h = add_ctl( PG_ITEMS, L"STATIC", L"x86_64-unix (the .so libraries) is not listed on purpose: those files must match "
                                       L"your container's own build, so Setup never replaces them.", SS_LEFT | WS_VISIBLE, 330, y + 2, 266, 54, 0 );
    (void)h;
    g_chk_retry = add_ctl( PG_ITEMS, L"BUTTON", L"Ask me to retry when a file cannot be replaced", BS_AUTOCHECKBOX | WS_TABSTOP | WS_VISIBLE,
                           24, WIN_H - BTN_BAR_H - 34, cw - 48, 22, ID_ITEM_RETRY );
    SendMessageW( g_chk_retry, BM_SETCHECK, g_ask_retry ? BST_CHECKED : BST_UNCHECKED, 0 );
}

static BOOL read_items_page( void )
{
    int i, comps = 0, locs = 0;

    for (i = 0; i < N_COMP && i < 8; i++)
    {
        g_comp[i].selected = SendMessageW( g_chk_comp[i], BM_GETCHECK, 0, 0 ) == BST_CHECKED;
        comps += g_comp[i].selected;
    }
    for (i = 0; i < g_nloc && i < MAX_LOC; i++)
    {
        if (!g_chk_loc[i]) continue;
        g_loc[i].selected = SendMessageW( g_chk_loc[i], BM_GETCHECK, 0, 0 ) == BST_CHECKED;
        locs += g_loc[i].selected;
    }
    if (g_comp[2].selected != g_comp[3].selected)           /* win32u.dll <-> win32u.so travel together */
    {
        g_comp[2].selected = g_comp[3].selected = TRUE;
        SendMessageW( g_chk_comp[2], BM_SETCHECK, BST_CHECKED, 0 );
        SendMessageW( g_chk_comp[3], BM_SETCHECK, BST_CHECKED, 0 );
        comps = 0;
        for (i = 0; i < N_COMP && i < 8; i++) comps += g_comp[i].selected;
    }
    g_ask_retry = SendMessageW( g_chk_retry, BM_GETCHECK, 0, 0 ) == BST_CHECKED;
    if (g_comp[2].selected &&
        MessageBoxW( g_wnd, L"win32u is a core part of Wine. If your container was built from a different Wine source than this "
                            L"build, the container may not start any more.\n\n"
                            L"Setup keeps win32u.dll.orig and win32u.so.orig. If the container does not start, rename those two "
                            L"files back with Winlator's file manager (Z:\\opt\\wine\\lib\\wine\\x86_64-windows and x86_64-unix) "
                            L"or restore them from the .orig copies.\n\nInstall win32u anyway?",
                    L"Custom Explorer Setup", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 ) != IDYES)
    {
        g_comp[2].selected = g_comp[3].selected = FALSE;
        SendMessageW( g_chk_comp[2], BM_SETCHECK, BST_UNCHECKED, 0 );
        SendMessageW( g_chk_comp[3], BM_SETCHECK, BST_UNCHECKED, 0 );
        comps = 0;
        for (i = 0; i < N_COMP && i < 8; i++) comps += g_comp[i].selected;
    }
    if (!comps || !locs)
    {
        MessageBoxW( g_wnd, L"Tick at least one file and one folder.", L"Custom Explorer Setup", MB_OK | MB_ICONINFORMATION );
        return FALSE;
    }
    return TRUE;
}

static void show_page( int page )
{
    int p, i;

    g_page = page;
    for (p = 0; p < PG_COUNT; p++)
        for (i = 0; i < g_pn[p]; i++) ShowWindow( g_pctl[p][i], p == page ? SW_SHOW : SW_HIDE );
    if (page == PG_ITEMS) { build_items_page(); for (i = 0; i < g_pn[PG_ITEMS]; i++) ShowWindow( g_pctl[PG_ITEMS][i], SW_SHOW ); }
    if (page == PG_READY) prepare_ready_page();
    if (page == PG_INSTALL) { g_prog = 0; SendMessageW( g_progress, PBM_SETPOS, 0, 0 ); }
    set_buttons();
    InvalidateRect( g_wnd, NULL, TRUE );
    UpdateWindow( g_wnd );
}

static void run_task(void)
{
    g_running = 1;
    set_buttons();
    SetWindowTextW( g_status, g_task == TASK_INSTALL ? L"Installing the custom explorer..." :
                    (g_task == TASK_RESTORE ? L"Restoring the original explorer..." : L"Resetting settings...") );
    SetWindowTextW( g_log, L"" );
    if (g_task == TASK_INSTALL) g_result = do_install();
    else if (g_task == TASK_RESTORE) g_result = do_restore();
    else g_result = do_reset();
    g_running = 0;
    SendMessageW( g_progress, PBM_SETPOS, 100, 0 );

    if (g_result == 0)
    {
        SetWindowTextW( g_finish_title, g_task == TASK_INSTALL ? L"Setup has finished installing the custom explorer" :
                        (g_task == TASK_RESTORE ? L"The original explorer has been restored" : L"Settings were reset") );
        SetWindowTextW( g_finish_text,
                        g_task == TASK_RESET ? L"The saved settings were removed. Defaults are used at the next start."
                                             : L"Restart the Winlator container (or Wine) now to load the new files.\r\n\r\n"
                                               L"Click Finish to exit Setup." );
    }
    else
    {
        SetWindowTextW( g_finish_title, L"Setup did not complete" );
        SetWindowTextW( g_finish_text, L"One or more steps failed. Nothing is left half written: originals are kept as "
                                       L"explorer.exe.orig.\r\n\r\nThe details are in setup_explorer.log next to this program.\r\n\r\n"
                                       L"Click Finish to exit Setup." );
    }
    show_page( PG_FINISH );
}

static void go_next( void )
{
    switch (g_page)
    {
    case PG_WELCOME: show_page( PG_INFO ); break;
    case PG_INFO:    show_page( PG_TASK ); break;
    case PG_TASK:
        g_task = SendMessageW( g_pctl[PG_TASK][1], BM_GETCHECK, 0, 0 ) == BST_CHECKED ? TASK_RESTORE :
                 SendMessageW( g_pctl[PG_TASK][2], BM_GETCHECK, 0, 0 ) == BST_CHECKED ? TASK_RESET : TASK_INSTALL;
        show_page( g_task == TASK_RESET ? PG_READY : PG_ITEMS );
        break;
    case PG_ITEMS:
        if (read_items_page()) show_page( PG_READY );
        break;
    case PG_READY:
        show_page( PG_INSTALL );
        PostMessageW( g_wnd, WM_RUN_TASK, 0, 0 );
        break;
    case PG_FINISH: DestroyWindow( g_wnd ); break;
    }
}

static void go_back( void )
{
    if (g_page == PG_READY) show_page( g_task == TASK_RESET ? PG_TASK : PG_ITEMS );
    else if (g_page == PG_INFO || g_page == PG_TASK || g_page == PG_ITEMS) show_page( g_page - 1 );
}

static void ask_cancel( void )
{
    if (g_running) return;
    if (g_page == PG_FINISH ||
        MessageBoxW( g_wnd, L"Setup is not complete. If you exit now, nothing will be changed.\n\nExit Setup?",
                     L"Exit Setup", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 ) == IDYES)
        DestroyWindow( g_wnd );
}

static void draw_logo( HDC dc, int x, int y, int s, COLORREF c )
{
    HBRUSH b = CreateSolidBrush( c );
    RECT r;
    int g = s / 14, q = (s - g) / 2;

    SetRect( &r, x, y, x + q, y + q ); FillRect( dc, &r, b );
    SetRect( &r, x + q + g, y, x + s, y + q ); FillRect( dc, &r, b );
    SetRect( &r, x, y + q + g, x + q, y + s ); FillRect( dc, &r, b );
    SetRect( &r, x + q + g, y + q + g, x + s, y + s ); FillRect( dc, &r, b );
    DeleteObject( b );
}

static void paint_wizard( HWND hwnd )
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint( hwnd, &ps );
    RECT cr, r;
    int top_h = WIN_H - BTN_BAR_H;
    HGDIOBJ old;

    GetClientRect( hwnd, &cr );
    SetRect( &r, 0, 0, cr.right, top_h );
    FillRect( dc, &r, g_white );

    /* button bar: face colour with an etched line on top */
    SetRect( &r, 0, top_h, cr.right, cr.bottom );
    FillRect( dc, &r, GetSysColorBrush( COLOR_BTNFACE ) );
    SetRect( &r, 0, top_h, cr.right, top_h + 1 );
    FillRect( dc, &r, GetSysColorBrush( COLOR_BTNSHADOW ) );
    SetRect( &r, 0, top_h + 1, cr.right, top_h + 2 );
    FillRect( dc, &r, GetSysColorBrush( COLOR_BTNHIGHLIGHT ) );

    SetBkMode( dc, TRANSPARENT );
    if (g_page == PG_WELCOME || g_page == PG_FINISH)
    {
        TRIVERTEX v[2] = { { 0, 0, 0x0000, 0x2800, 0x5800, 0 }, { BANNER_W, top_h, 0x0000, 0x7800, 0xD700, 0 } };
        GRADIENT_RECT gr = { 0, 1 };
        RECT t;

        GradientFill( dc, v, 2, &gr, 1, GRADIENT_FILL_RECT_V );
        draw_logo( dc, 36, 40, 96, RGB(255,255,255) );
        old = SelectObject( dc, g_font_big );
        SetTextColor( dc, RGB(255,255,255) );
        SetRect( &t, 14, 160, BANNER_W - 10, 260 );
        DrawTextW( dc, L"Custom\nexplorer", -1, &t, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX );
        SelectObject( dc, g_font );
        SetTextColor( dc, RGB(205,225,245) );
        SetRect( &t, 14, 262, BANNER_W - 10, 330 );
        DrawTextW( dc, L"for Wine and Winlator\nFile Explorer, taskbar,\nStart panel, desktop", -1, &t, DT_LEFT | DT_NOPREFIX );
        SelectObject( dc, old );
    }
    else
    {
        static const WCHAR *const titles[] = { L"", L"Before you continue", L"What do you want to do?", L"Choose what to change", L"Ready to continue",
                                                L"Please wait", L"" };
        static const WCHAR *const subs[] = { L"", L"Read this short summary of what Setup changes.", L"Choose the task.", L"Tick the files and the folders Setup may touch.",
                                              L"Setup has enough information to start.", L"Setup is working. This only takes a moment.", L"" };
        RECT t;

        SetRect( &r, 0, HEADER_H, cr.right, HEADER_H + 1 );
        FillRect( dc, &r, GetSysColorBrush( COLOR_BTNSHADOW ) );
        old = SelectObject( dc, g_font_bold );
        SetTextColor( dc, RGB(0,0,0) );
        SetRect( &t, 20, 12, cr.right - 90, 34 );
        DrawTextW( dc, titles[g_page], -1, &t, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX );
        SelectObject( dc, g_font );
        SetRect( &t, 38, 34, cr.right - 90, 58 );
        DrawTextW( dc, subs[g_page], -1, &t, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX );
        SelectObject( dc, old );
        draw_logo( dc, cr.right - 56, 12, 38, RGB(0,120,215) );
    }
    EndPaint( hwnd, &ps );
}

static const WCHAR info_text[] =
    L"What this setup does:\r\n\r\n"
    L"  \x2022  Replaces Wine's explorer.exe with the custom build: a Windows 10 style taskbar, Start panel, "
    L"desktop and a native File Explorer window (ribbon, navigation pane, details pane).\r\n"
    L"  \x2022  Keeps the original of every file once as explorer.exe.orig, so Restore can bring it back.\r\n"
    L"  \x2022  Only runs inside Wine. It refuses to touch a real Windows installation.\r\n\r\n"
    L"Close programs that use the desktop first. Restart the container afterwards so the new explorer is loaded.";

static void build_wizard( HWND hwnd )
{
    int cw = WIN_W, y0 = HEADER_H + 14, cx = BANNER_W + 22;
    WCHAR det[400];

    g_wnd = hwnd;
    g_white = CreateSolidBrush( RGB(255,255,255) );
    g_font = CreateFontW( -12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI" );
    g_font_bold = CreateFontW( -13, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI" );
    g_font_title = CreateFontW( -20, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI" );
    g_font_big = CreateFontW( -26, 0, 0, 0, FW_LIGHT, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI" );

    /* welcome */
    { HWND h = add_ctl( PG_WELCOME, L"STATIC", L"Welcome to the Custom Explorer Setup Wizard", SS_LEFT, cx, 40, cw - cx - 20, 60, 0 );
      SendMessageW( h, WM_SETFONT, (WPARAM)g_font_title, TRUE ); }
    add_ctl( PG_WELCOME, L"STATIC",
             L"This wizard installs the custom explorer for Wine and Winlator: Windows 10 style taskbar, Start panel and desktop, "
             L"and a native File Explorer with ribbon, navigation pane and details pane.\r\n\r\n"
             L"It is recommended that you close other programs before you continue.\r\n\r\nClick Next to continue.",
             SS_LEFT, cx, 112, cw - cx - 24, 150, 0 );
    detect_text( det );
    g_welcome_info = add_ctl( PG_WELCOME, L"STATIC", det, SS_LEFT, cx, 290, cw - cx - 24, 50, 0 );

    /* information */
    g_info_text = add_ctl( PG_INFO, L"EDIT", info_text, WS_VSCROLL | WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                           24, y0, cw - 48, 224, 0 );
    g_accept = add_ctl( PG_INFO, L"BUTTON", L"I have read this and want to continue", BS_AUTOCHECKBOX | WS_TABSTOP, 24, y0 + 238, cw - 48, 22, ID_ACCEPT );

    /* task */
    add_ctl( PG_TASK, L"BUTTON", L"Install or update the custom explorer (recommended)", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, 30, y0 + 6, cw - 60, 22, ID_TASK1 );
    add_ctl( PG_TASK, L"BUTTON", L"Restore the original files (from the .orig copies)", BS_AUTORADIOBUTTON, 30, y0 + 40, cw - 60, 22, ID_TASK2 );
    add_ctl( PG_TASK, L"BUTTON", L"Reset the saved taskbar / Start panel settings only", BS_AUTORADIOBUTTON, 30, y0 + 74, cw - 60, 22, ID_TASK3 );
    add_ctl( PG_TASK, L"STATIC", L"On the next page you choose which files and which folders (System32, SysWOW64, Wine lib i386-windows / x86_64-windows) to change.", SS_LEFT, 52, y0 + 118, cw - 84, 40, 0 );
    SendMessageW( g_pctl[PG_TASK][0], BM_SETCHECK, BST_CHECKED, 0 );

    /* ready */
    g_ready_text = add_ctl( PG_READY, L"STATIC", L"", SS_LEFT, 30, y0 + 6, cw - 60, 250, 0 );

    /* installing */
    g_status = add_ctl( PG_INSTALL, L"STATIC", L"", SS_LEFT, 24, y0, cw - 48, 20, 0 );
    g_progress = add_ctl( PG_INSTALL, PROGRESS_CLASSW, L"", PBS_SMOOTH, 24, y0 + 26, cw - 48, 18, ID_PROGRESS );
    SendMessageW( g_progress, PBM_SETRANGE, 0, MAKELPARAM( 0, 100 ) );
    g_log = add_ctl( PG_INSTALL, L"EDIT", L"", WS_VSCROLL | WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                     24, y0 + 56, cw - 48, 200, 0 );

    /* finish */
    g_finish_title = add_ctl( PG_FINISH, L"STATIC", L"", SS_LEFT, cx, 40, cw - cx - 20, 70, 0 );
    SendMessageW( g_finish_title, WM_SETFONT, (WPARAM)g_font_title, TRUE );
    g_finish_text = add_ctl( PG_FINISH, L"STATIC", L"", SS_LEFT, cx, 124, cw - cx - 24, 200, 0 );

    /* buttons */
    g_bBack = add_ctl( -1, L"BUTTON", L"< Back", BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, cw - 3 * 92 - 30, WIN_H - 38, 86, 26, ID_BACK );
    g_bNext = add_ctl( -1, L"BUTTON", L"Next >", BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE, cw - 2 * 92 - 22, WIN_H - 38, 86, 26, ID_NEXT );
    g_bCancel = add_ctl( -1, L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE, cw - 92 - 14, WIN_H - 38, 86, 26, ID_CANCEL );
    show_page( PG_WELCOME );
}

static LRESULT CALLBACK setup_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_CREATE:
        build_wizard( hwnd );
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint_wizard( hwnd ); return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
        SetBkMode( (HDC)wp, TRANSPARENT );
        SetBkColor( (HDC)wp, RGB(255,255,255) );
        return (LRESULT)g_white;
    case WM_CTLCOLOREDIT:
        SetBkColor( (HDC)wp, RGB(255,255,255) );
        return (LRESULT)g_white;
    case WM_COMMAND:
        switch (LOWORD( wp ))
        {
        case ID_NEXT: go_next(); break;
        case ID_BACK: go_back(); break;
        case ID_CANCEL: ask_cancel(); break;
        case ID_ACCEPT: set_buttons(); break;
        case IDCANCEL: ask_cancel(); break;
        }
        return 0;
    case WM_RUN_TASK:
        run_task();
        return 0;
    case WM_CLOSE:
        if (g_running) return 0;
        ask_cancel();
        return 0;
    case WM_DESTROY:
        PostQuitMessage( 0 );
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wp, lp );
}

static void init_logfile(void)
{
    WCHAR *slash;

    if (!GetModuleFileNameW( NULL, g_logfile, MAX_PATH )) { g_logfile[0] = 0; return; }
    if ((slash = wcsrchr( g_logfile, '\\' ))) lstrcpyW( slash + 1, L"setup_explorer.log" );
    else g_logfile[0] = 0;
}

int WINAPI wWinMain( HINSTANCE inst, HINSTANCE prev, LPWSTR cmdline, int show )
{
    WNDCLASSEXW wc;
    HWND wnd;
    MSG msg;
    WCHAR low[256];
    RECT rc = { 0, 0, WIN_W, WIN_H };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };

    disable_fs_redirection();
    init_logfile();

    lstrcpynW( low, cmdline ? cmdline : L"", ARRAYSIZE(low) );
    CharLowerBuffW( low, lstrlenW( low ) );
    if (wcsstr( low, L"/nodlg" )) g_comp[1].selected = FALSE;
    if (wcsstr( low, L"/w32u" )) g_comp[2].selected = g_comp[3].selected = TRUE;
    if (wcsstr( low, L"/sxs" )) g_comp[4].selected = g_comp[5].selected = TRUE;
    if (wcsstr( low, L"/wfm" )) g_comp[6].selected = TRUE;
    if (wcsstr( low, L"/noretry" )) g_ask_retry = FALSE;
    if (wcsstr( low, L"/install" ) || wcsstr( low, L"/restore" ) || wcsstr( low, L"/reset" ))
    {
        g_silent = TRUE;
        if (wcsstr( low, L"/install" )) return do_install() ? 1 : 0;
        if (wcsstr( low, L"/restore" )) return do_restore() ? 1 : 0;
        return do_reset();
    }

    InitCommonControlsEx( &icc );
    memset( &wc, 0, sizeof(wc) );
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = setup_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW( NULL, (LPCWSTR)IDC_ARROW );
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"WineExplorerSetup";
    if (!RegisterClassExW( &wc )) return 1;

    AdjustWindowRect( &rc, style, FALSE );
    wnd = CreateWindowExW( WS_EX_DLGMODALFRAME, wc.lpszClassName, L"Custom Explorer Setup", style,
                           (GetSystemMetrics( SM_CXSCREEN ) - (rc.right - rc.left)) / 2 > 0 ? (GetSystemMetrics( SM_CXSCREEN ) - (rc.right - rc.left)) / 2 : CW_USEDEFAULT,
                           (GetSystemMetrics( SM_CYSCREEN ) - (rc.bottom - rc.top)) / 2 > 0 ? (GetSystemMetrics( SM_CYSCREEN ) - (rc.bottom - rc.top)) / 2 : CW_USEDEFAULT,
                           rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, inst, NULL );
    if (!wnd) return 1;
    ShowWindow( wnd, show ? show : SW_SHOWNORMAL );
    UpdateWindow( wnd );

    while (GetMessageW( &msg, NULL, 0, 0 ))
    {
        if (!IsDialogMessageW( wnd, &msg ))
        {
            TranslateMessage( &msg );
            DispatchMessageW( &msg );
        }
    }
    return (int)msg.wParam;
}
