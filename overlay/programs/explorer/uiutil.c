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
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <wine/debug.h>

#include "explorer_private.h"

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

BOOL ui_browse_file( HWND owner, WCHAR *path, int len, const WCHAR *filter )
{
    BOOL (WINAPI *pGetOpenFileNameW)( LPOPENFILENAMEW );
    HMODULE lib;
    OPENFILENAMEW ofn;
    BOOL ok;

    if (!(lib = LoadLibraryW( L"comdlg32.dll" ))) return FALSE;
    pGetOpenFileNameW = (void *)GetProcAddress( lib, "GetOpenFileNameW" );
    if (!pGetOpenFileNameW)
    {
        FreeLibrary( lib );
        return FALSE;
    }

    memset( &ofn, 0, sizeof(ofn) );
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = path;
    ofn.nMaxFile = len;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;

    path[0] = 0;
    ok = pGetOpenFileNameW( &ofn );
    FreeLibrary( lib );
    return ok;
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
            m->itemHeight = ui_scale( 34 );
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
        COLORREF hl = dark ? RGB(70,70,70) : RGB(222,222,222);
        HBRUSH brush;
        RECT rc = di->rcItem;
        int cy = (rc.top + rc.bottom) / 2;
        HGDIOBJ old_font;

        if (di->CtlType != ODT_MENU || !d) return FALSE;
        if (!menu_font) menu_font = ui_create_font( ui_scale( 13 ), FW_NORMAL );

        brush = CreateSolidBrush( hot ? hl : bg );
        FillRect( di->hDC, &rc, brush );
        DeleteObject( brush );

        if (d->sep)
        {
            HPEN pen = CreatePen( PS_SOLID, 1, dark ? RGB(90,90,90) : RGB(210,210,210) );
            HGDIOBJ old = SelectObject( di->hDC, pen );

            MoveToEx( di->hDC, rc.left + ui_scale( 44 ), cy, NULL );
            LineTo( di->hDC, rc.right - ui_scale( 8 ), cy );
            SelectObject( di->hDC, old );
            DeleteObject( pen );
            *result = TRUE;
            return TRUE;
        }

        if (d->disabled) fg = dark ? RGB(130,130,130) : RGB(160,160,160);
        if (d->checked) ui_draw_glyph( di->hDC, GLYPH_CHECK, rc.left + ui_scale( 22 ), cy, ui_scale( 16 ), fg );
        else if (d->glyph != GLYPH_NONE) ui_draw_glyph( di->hDC, d->glyph, rc.left + ui_scale( 22 ), cy, ui_scale( 16 ), fg );

        old_font = SelectObject( di->hDC, menu_font );
        SetBkMode( di->hDC, TRANSPARENT );
        SetTextColor( di->hDC, fg );
        rc.left += ui_scale( 44 );
        rc.right -= ui_scale( d->popup ? 26 : 10 );
        DrawTextW( di->hDC, d->text, -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS );
        SelectObject( di->hDC, old_font );
        if (d->popup) ui_draw_glyph( di->hDC, GLYPH_RIGHT, di->rcItem.right - ui_scale( 14 ), cy, ui_scale( 16 ), fg );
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
BOOL ui_fake_app_create( HWND owner, int csidl, WCHAR *lnk_out, int len )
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
