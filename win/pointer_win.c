// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// The magnifier on Windows' own pointer.
//
// Windows moves its pointer ahead of everything a program draws: the graphics card lays it over the
// picture at the last moment, where a window's frame is a refresh or two old by then. Whatever is
// to stay exactly at the pointer therefore has to be part of the pointer. So during a capture the
// pointer is Windows' own shape with the magnifier beside it, in one picture, made anew when the
// pointer has moved: its place is always the mouse's, and only what the magnifier shows can be a
// frame behind.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// What one of Windows' own shapes looks like, `size` pixels wide and high as it is on a display of
// that scale: `out` gets B, G, R, A for each pixel. Clear is all zero; a pixel that turns over what
// is under it (the cross is made of those) has A = 0 and the rest 255. Gives the hot spot as
// x | y << 8 and the real width and height as w << 16 | h << 24, or 0 when there is no such shape
// or it doesn't fit.
uint32_t bloodwidow_pointer_look(uint32_t idc, uint32_t size, uint8_t *out, uint32_t room) {
    HCURSOR own = LoadCursorW(NULL, MAKEINTRESOURCEW(idc));
    if (!own) return 0;
    // At another size Windows has its own picture for it, or stretches this one, as it does on
    // the screen.
    HCURSOR c = size != 32 ? (HCURSOR)CopyImage(own, IMAGE_CURSOR, (int)size, (int)size, LR_COPYFROMRESOURCE) : NULL;
    ICONINFO ii;
    if (!GetIconInfo(c ? c : own, &ii)) { if (c) DestroyCursor(c); return 0; }
    BITMAP bm;
    uint32_t got = 0;
    if (GetObjectW(ii.hbmMask, sizeof bm, &bm)) {
        uint32_t w = (uint32_t)bm.bmWidth, h = (uint32_t)(ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2), rows = (uint32_t)bm.bmHeight;
        if (w > 0 && h > 0 && w < 256 && h < 256 && (uint64_t)w * h * 4 <= room) {
            BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), (LONG)w, -(LONG)rows, 1, 32, BI_RGB}};
            uint32_t *mask = malloc((size_t)w * rows * 4), *colour = ii.hbmColor ? malloc((size_t)w * h * 4) : NULL;
            HDC dc = GetDC(NULL);
            bool ok = mask && dc && GetDIBits(dc, ii.hbmMask, 0, rows, mask, &bi, DIB_RGB_COLORS) == (int)rows;
            if (ok && ii.hbmColor) {
                bi.bmiHeader.biHeight = -(LONG)h;
                ok = colour && GetDIBits(dc, ii.hbmColor, 0, h, colour, &bi, DIB_RGB_COLORS) == (int)h;
            }
            if (dc) ReleaseDC(NULL, dc);
            if (ok) {
                bool alpha = false;
                if (colour) for (uint32_t i = 0; i < w * h && !alpha; i++) alpha = (colour[i] >> 24) != 0;
                for (uint32_t i = 0; i < w * h; i++) {
                    bool keep = (mask[i] & 0xffffffu) != 0;                      // the screen stays
                    uint32_t ink = colour ? colour[i] : mask[w * h + i];         // and this is laid or turned over it
                    uint32_t px;
                    if (alpha) px = ink;
                    else if (!keep) px = 0xff000000u | (ink & 0xffffffu);
                    else px = (ink & 0xffffffu) ? 0x00ffffffu : 0u;
                    memcpy(out + (size_t)i * 4, &px, 4);
                }
                uint32_t hx = ii.xHotspot < w ? ii.xHotspot : w - 1, hy = ii.yHotspot < h ? ii.yHotspot : h - 1;
                got = hx | hy << 8 | w << 16 | h << 24;
            }
            free(mask);
            free(colour);
        }
    }
    DeleteObject(ii.hbmMask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (c) DestroyCursor(c);
    return got;
}

// How large the user has made the pointer in Windows' settings: 32 as it comes. A larger one is
// stretched by Windows, the magnifier with it, so then it can't ride on the pointer.
uint32_t bloodwidow_pointer_base(void) {
    DWORD v = 32, n = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Cursors", L"CursorBaseSize", RRF_RT_REG_DWORD, NULL, &v, &n) != ERROR_SUCCESS) return 32;
    return v;
}

static float g_to_light[256];      // a byte as the screen has it -> light, 0 to 1
static uint8_t g_to_byte[4097];    // light, 0 to 4096 -> the byte
static uint8_t g_dark[256], g_bright[256];
static bool g_tables;

static void tables(void) {
    if (g_tables) return;
    for (int i = 0; i < 256; i++) {
        float v = (float)i / 255.0f;
        g_to_light[i] = v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
        // Windows lays the pointer over the screen byte by byte, the UI library its drawings in
        // light. The same share of something dark looks stronger Windows' way and of something
        // bright weaker, so the share is changed until it looks as the library would have it:
        // exact for black over anything (the shadows) and for white over black.
        g_dark[i] = (uint8_t)(255.0f * (1.0f - powf(1.0f - v, 1.0f / 2.2f)) + 0.5f);
        g_bright[i] = (uint8_t)(255.0f * powf(v, 1.0f / 2.2f) + 0.5f);
    }
    for (int i = 0; i <= 4096; i++) {
        float v = (float)i / 4096.0f;
        float s = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
        g_to_byte[i] = (uint8_t)(s * 255.0f + 0.5f);
    }
    g_tables = true;
}

// Makes a pointer of `w` by `h` pixels with its hot spot at `hx`, `hy`.
//
// `px` is what the UI library drew off screen, as it reads it back, `stride` bytes a row: B, G, R
// times their share, in light, and the share as A. It is changed in place into what Windows wants
// (colours as they are, with the share beside them) and stays that way for whoever wants to look.
// The last `fade` rows at the bottom (or the first ones, if `fade_top`) go clear gradually: where the
// picture was cut short to stay within what a graphics card lays over the screen itself.
//
// `shape` is one of Windows' own (see bloodwidow_pointer_look), `sw` by `sh` with its hot spot at
// `sx`, `sy`; it comes over the picture, hot spot on hot spot. `under` has, for each of its pixels,
// what is on the screen there (B, G, R, x): the ones that turn the screen over are worked out from
// it, since a picture with clear parts cannot do that by itself.
//
// Gives the pointer (to be let go with bloodwidow_pointer_drop), or 0.
uint64_t bloodwidow_pointer_ride(uint8_t *px, uint32_t stride, uint32_t w, uint32_t h, uint32_t hx, uint32_t hy, uint32_t fade, uint32_t fade_top,
                                 const uint8_t *shape, uint32_t sw, uint32_t sh, uint32_t sx, uint32_t sy, const uint8_t *under) {
    if (!px || w == 0 || h == 0 || w > 2048 || h > 2048 || stride < w * 4) return 0;
    tables();
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = px + (size_t)y * stride;
        uint32_t edge = fade_top ? y : h - 1 - y;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *p = row + x * 4;
            uint32_t a = p[3];
            if (a == 0) { p[0] = p[1] = p[2] = 0; continue; }
            if (a < 255) {
                if ((p[0] | p[1] | p[2]) == 0) {
                    a = g_dark[a];
                } else {
                    float share = 255.0f / (float)a;
                    uint32_t lum = 0;
                    for (int k = 0; k < 3; k++) {
                        float v = g_to_light[p[k]] * share;
                        p[k] = g_to_byte[v >= 1.0f ? 4096 : (int)(v * 4096.0f + 0.5f)];
                        lum += p[k];
                    }
                    lum /= 3;
                    a = (g_dark[a] * (255 - lum) + g_bright[a] * lum + 127) / 255;
                }
            }
            if (edge < fade) a = a * (edge + 1) / (fade + 1);
            p[3] = (uint8_t)a;
        }
    }
    if (shape && sw > 0 && sh > 0) {
        for (uint32_t y = 0; y < sh; y++) {
            int32_t ty = (int32_t)hy - (int32_t)sy + (int32_t)y;
            if (ty < 0 || ty >= (int32_t)h) continue;
            for (uint32_t x = 0; x < sw; x++) {
                int32_t tx = (int32_t)hx - (int32_t)sx + (int32_t)x;
                if (tx < 0 || tx >= (int32_t)w) continue;
                const uint8_t *s = shape + ((size_t)y * sw + x) * 4;
                uint8_t *p = px + (size_t)ty * stride + (size_t)tx * 4;
                uint32_t a = s[3], pa = p[3];
                if (a == 0 && s[0] == 0) continue;
                if (a == 0) {
                    // Turned over: what is on the screen there, with what the picture lays over it.
                    const uint8_t *u = under + ((size_t)y * sw + x) * 4;
                    for (int k = 0; k < 3; k++) p[k] = (uint8_t)(255 - (p[k] * pa + u[k] * (255 - pa) + 127) / 255);
                    p[3] = 255;
                } else {
                    uint32_t out = a * 255 + pa * (255 - a);
                    if (out == 0) continue;
                    for (int k = 0; k < 3; k++) p[k] = (uint8_t)((s[k] * a * 255 + p[k] * pa * (255 - a) + out / 2) / out);
                    p[3] = (uint8_t)((out + 127) / 255);
                }
            }
        }
    }
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), (LONG)w, -(LONG)h, 1, 32, BI_RGB}};
    void *bits = NULL;
    HBITMAP colour = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!colour || !bits) { if (colour) DeleteObject(colour); return 0; }
    for (uint32_t y = 0; y < h; y++) memcpy((uint8_t *)bits + (size_t)y * w * 4, px + (size_t)y * stride, (size_t)w * 4);
    // Nothing of the screen is kept by way of the mask: the shares say it all.
    size_t mask_row = ((w + 15) / 16) * 2;
    uint8_t *none = calloc(mask_row, h);
    HBITMAP mask = none ? CreateBitmap((int)w, (int)h, 1, 1, none) : NULL;
    free(none);
    HCURSOR c = NULL;
    if (mask) {
        ICONINFO ii = {FALSE, hx, hy, mask, colour};
        c = (HCURSOR)CreateIconIndirect(&ii);
        DeleteObject(mask);
    }
    DeleteObject(colour);
    return (uint64_t)(uintptr_t)c;
}

void bloodwidow_pointer_drop(uint64_t c) {
    if (c) DestroyCursor((HCURSOR)(uintptr_t)c);
}

// For tests: has Windows draw the pointer `c` with its hot spot on `x`, `y` of a picture (B, G, R, x;
// `w` by `h`), as it would on a screen showing that picture. Gives the hot spot as x | y << 16.
uint32_t bloodwidow_pointer_onto(uint64_t c, uint8_t *px, uint32_t w, uint32_t h, int32_t x, int32_t y) {
    ICONINFO ii;
    if (!c || !px || !GetIconInfo((HICON)(uintptr_t)c, &ii)) return 0;
    DeleteObject(ii.hbmMask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), (LONG)w, -(LONG)h, 1, 32, BI_RGB}};
    void *bits = NULL;
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bm = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (dc && bm && bits) {
        memcpy(bits, px, (size_t)w * h * 4);
        HGDIOBJ was = SelectObject(dc, bm);
        DrawIconEx(dc, x - (int32_t)ii.xHotspot, y - (int32_t)ii.yHotspot, (HICON)(uintptr_t)c, 0, 0, 0, NULL, DI_NORMAL);
        GdiFlush();
        memcpy(px, bits, (size_t)w * h * 4);
        SelectObject(dc, was);
    }
    if (bm) DeleteObject(bm);
    if (dc) DeleteDC(dc);
    return ii.xHotspot | ii.yHotspot << 16;
}

// For tests: how many things of Windows' this program holds, drawing ones and others. A pointer
// that is never let go of shows here.
uint32_t bloodwidow_pointer_count(void) {
    return GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) << 16 | (GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS) & 0xffff);
}
