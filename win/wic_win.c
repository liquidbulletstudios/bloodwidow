// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
/* Picture files that are neither PNG nor JPEG are read by Windows' own codecs (bitmaps, GIF, TIFF,
   icons, and WebP or HEIF where their codecs are installed). Blood's picture library reads all of
   them too, but asking it for "whatever this is" brings every decoder it has into the program:
   a third of a megabyte for formats hardly anybody opens in a screenshot tool. */
#define COBJMACROS
#include <windows.h>
#include <wincodec.h>
#include <stdint.h>
#include <stdlib.h>

static const GUID wic_factory_class = { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
static const GUID wic_factory_iid = { 0xec5ec8a9, 0xc395, 0x4314, { 0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70 } };
static const GUID wic_bgra = { 0x6fddc324, 0x4e03, 0x4bfe, { 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f } };

typedef struct {
    IWICImagingFactory *factory;
    IWICStream *stream;
    IWICBitmapDecoder *decoder;
    IWICBitmapFrameDecode *frame;
    IWICFormatConverter *converter;
    int com;
    uint32_t w, h;
} wic_t;

static void wic_free(wic_t *t) {
    if (t->converter) IWICFormatConverter_Release(t->converter);
    if (t->frame) IWICBitmapFrameDecode_Release(t->frame);
    if (t->decoder) IWICBitmapDecoder_Release(t->decoder);
    if (t->stream) IWICStream_Release(t->stream);
    if (t->factory) IWICImagingFactory_Release(t->factory);
    if (t->com) CoUninitialize();
    free(t);
}

/* Opens the picture in `bytes`, which have to stay where they are until `bloodwidow_wic_take`.
   Gives a handle and the size, or 0 when Windows can't read it. */
uint64_t bloodwidow_wic_open(const uint8_t *bytes, uint64_t n, uint32_t *w, uint32_t *h) {
    *w = 0;
    *h = 0;
    if (!bytes || n == 0 || n > 0x7FFFFFFFull) return 0;
    wic_t *t = calloc(1, sizeof *t);
    if (!t) return 0;
    /* A thread that is set up another way already can use the codecs as it is. */
    t->com = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    UINT cw = 0, ch = 0;
    if (FAILED(CoCreateInstance(&wic_factory_class, NULL, CLSCTX_INPROC_SERVER, &wic_factory_iid, (void **)&t->factory))
        || FAILED(IWICImagingFactory_CreateStream(t->factory, &t->stream))
        || FAILED(IWICStream_InitializeFromMemory(t->stream, (BYTE *)bytes, (DWORD)n))
        || FAILED(IWICImagingFactory_CreateDecoderFromStream(t->factory, (IStream *)t->stream, NULL, WICDecodeMetadataCacheOnDemand, &t->decoder))
        || FAILED(IWICBitmapDecoder_GetFrame(t->decoder, 0, &t->frame))
        || FAILED(IWICImagingFactory_CreateFormatConverter(t->factory, &t->converter))
        || FAILED(IWICFormatConverter_Initialize(t->converter, (IWICBitmapSource *)t->frame, &wic_bgra, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))
        || FAILED(IWICFormatConverter_GetSize(t->converter, &cw, &ch)) || cw == 0 || ch == 0) {
        wic_free(t);
        return 0;
    }
    t->w = cw;
    t->h = ch;
    *w = cw;
    *h = ch;
    return (uint64_t)(uintptr_t)t;
}

/* Writes the pixels as BGRA into `out`, which has room for `n` bytes, and lets go of the picture.
   With no room it only lets go. 1 when the pixels are there. */
uint32_t bloodwidow_wic_take(uint64_t handle, uint8_t *out, uint64_t n) {
    wic_t *t = (wic_t *)(uintptr_t)handle;
    if (!t) return 0;
    uint32_t ok = 0;
    const uint64_t line = (uint64_t)t->w * 4;
    if (out && line <= 0x7FFFFFFFull && n >= line * t->h) {
        /* In bands: one call takes four gigabytes at most. */
        uint32_t rows = (uint32_t)((64ull << 20) / line);
        if (rows == 0) rows = 1;
        ok = 1;
        for (uint32_t y = 0; y < t->h && ok; y += rows) {
            const uint32_t some = t->h - y < rows ? t->h - y : rows;
            const WICRect r = { 0, (INT)y, (INT)t->w, (INT)some };
            if (FAILED(IWICFormatConverter_CopyPixels(t->converter, &r, (UINT)line, (UINT)(line * some), out + line * y))) ok = 0;
        }
    }
    wic_free(t);
    return ok;
}
