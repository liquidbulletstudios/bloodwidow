// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// Reads the text in a picture with the reader that is part of Windows. All of it happens on this PC.
//
// `bloodwidow_ocr` gives one line of output for each line of text it finds: "x y w h", a tab and the
// words, in UTF-8, positions in pixels of the picture. With `each` every word has a line like that of
// its own, and an empty one follows the last word of a line of text. It returns how many bytes there are (0: no
// text), or one of the errors below. It must not be called on the thread that has the windows.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define COBJMACROS
#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.foundation.h>
#include <windows.graphics.imaging.h>
#include <windows.media.ocr.h>
#include <windows.storage.streams.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { FAILED_TO_READ = -1, NO_LANGUAGE = -2, TOO_LARGE = -3 };

typedef __x_ABI_CWindows_CMedia_COcr_CIOcrEngineStatics EngineStatics;
typedef __x_ABI_CWindows_CMedia_COcr_CIOcrEngine Engine;
typedef __x_ABI_CWindows_CMedia_COcr_CIOcrResult Result;
typedef __x_ABI_CWindows_CMedia_COcr_CIOcrLine Line;
typedef __x_ABI_CWindows_CMedia_COcr_CIOcrWord Word;
typedef __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmap Bitmap;
typedef __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmapStatics BitmapStatics;
typedef __x_ABI_CWindows_CStorage_CStreams_CIBuffer Buffer;
typedef __x_ABI_CWindows_CStorage_CStreams_CIBufferFactory BufferFactory;
typedef __FIAsyncOperation_1_Windows__CMedia__COcr__COcrResult Reading;
typedef __FIVectorView_1_Windows__CMedia__COcr__COcrLine Lines;
typedef __FIVectorView_1_Windows__CMedia__COcr__COcrWord Words;

// Written out, as the C headers only declare them.
static const IID ID_ENGINE = {0x5bffa85a, 0x3384, 0x3540, {0x99, 0x40, 0x69, 0x91, 0x20, 0xd4, 0x28, 0xa8}};
static const IID ID_BITMAP = {0xdf0385db, 0x672f, 0x4a9d, {0x80, 0x6e, 0xc2, 0x44, 0x2f, 0x34, 0x3e, 0x86}};
static const IID ID_BUFFER = {0x71af914d, 0xc10f, 0x484b, {0xbc, 0x50, 0x14, 0xbc, 0x62, 0x3b, 0x3a, 0x27}};
static const IID ID_BYTES = {0x905a0fef, 0xbc53, 0x11df, {0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda}};
static const IID ID_ASYNC = {0x00000036, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

// IBufferByteAccess has no C declaration in every SDK.
typedef struct BytesVtbl {
    HRESULT(STDMETHODCALLTYPE *QueryInterface)(void *, REFIID, void **);
    ULONG(STDMETHODCALLTYPE *AddRef)(void *);
    ULONG(STDMETHODCALLTYPE *Release)(void *);
    HRESULT(STDMETHODCALLTYPE *Buffer)(void *, uint8_t **);
} BytesVtbl;
typedef struct Bytes { const BytesVtbl *lpVtbl; } Bytes;

#define DROP(p) do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)

static HRESULT factory(const wchar_t *name, const IID *id, void **out) {
    HSTRING_HEADER head;
    HSTRING s = NULL;
    HRESULT hr = WindowsCreateStringReference(name, (UINT32)wcslen(name), &head, &s);
    return FAILED(hr) ? hr : RoGetActivationFactory(s, id, out);
}

static Engine *open_engine(uint32_t *largest) {
    EngineStatics *statics = NULL;
    Engine *engine = NULL;
    if (FAILED(factory(L"Windows.Media.Ocr.OcrEngine", &ID_ENGINE, (void **)&statics))) return NULL;
    statics->lpVtbl->get_MaxImageDimension(statics, largest);
    statics->lpVtbl->TryCreateFromUserProfileLanguages(statics, &engine);
    DROP(statics);
    return engine;
}

// The picture as Windows' own: BGRA, `w` by `h`.
static Bitmap *to_bitmap(const uint8_t *px, uint32_t w, uint32_t h) {
    BufferFactory *buffers = NULL;
    BitmapStatics *bitmaps = NULL;
    Buffer *buffer = NULL;
    Bytes *bytes = NULL;
    Bitmap *bitmap = NULL;
    uint8_t *to = NULL;
    const uint32_t n = w * h * 4u;
    if (SUCCEEDED(factory(L"Windows.Storage.Streams.Buffer", &ID_BUFFER, (void **)&buffers)) &&
        SUCCEEDED(factory(L"Windows.Graphics.Imaging.SoftwareBitmap", &ID_BITMAP, (void **)&bitmaps)) &&
        SUCCEEDED(buffers->lpVtbl->Create(buffers, n, &buffer)) && SUCCEEDED(buffer->lpVtbl->put_Length(buffer, n)) &&
        SUCCEEDED(buffer->lpVtbl->QueryInterface(buffer, &ID_BYTES, (void **)&bytes)) && SUCCEEDED(bytes->lpVtbl->Buffer(bytes, &to))) {
        memcpy(to, px, n);
        bitmaps->lpVtbl->CreateCopyFromBuffer(bitmaps, buffer, BitmapPixelFormat_Bgra8, (INT32)w, (INT32)h, &bitmap);
    }
    DROP(bytes);
    DROP(buffer);
    DROP(bitmaps);
    DROP(buffers);
    return bitmap;
}

typedef struct Out {
    uint8_t *at;
    size_t   room;
    size_t   n;
} Out;

static void put(Out *o, const char *s, size_t n) {
    if (o->n + n > o->room) return;
    memcpy(o->at + o->n, s, n);
    o->n += n;
}

// A line: where it is, then its words with a space between them.
static void put_text(Out *o, HSTRING text, int x, int y, int w, int h) {
    UINT32 units = 0;
    const wchar_t *s = WindowsGetStringRawBuffer(text, &units);
    const int need = WideCharToMultiByte(CP_UTF8, 0, s, (int)units, NULL, 0, NULL, NULL);
    char head[96];
    const int hn = snprintf(head, sizeof head, "%d %d %d %d\t", x, y, w, h);
    if (need > 0 && hn > 0 && o->n + (size_t)hn + (size_t)need + 1u <= o->room) {
        put(o, head, (size_t)hn);
        WideCharToMultiByte(CP_UTF8, 0, s, (int)units, (char *)o->at + o->n, need, NULL, NULL);
        o->n += (size_t)need;
        put(o, "\n", 1);
    }
}

static void put_line(Out *o, Line *line, uint32_t each) {
    Words *words = NULL;
    HSTRING text = NULL;
    unsigned count = 0;
    float x0 = 1e9f, y0 = 1e9f, x1 = 0.0f, y1 = 0.0f;
    if (FAILED(line->lpVtbl->get_Words(line, &words))) return;
    words->lpVtbl->get_Size(words, &count);
    for (unsigned i = 0; i < count; i++) {
        Word *word = NULL;
        __x_ABI_CWindows_CFoundation_CRect r;
        if (FAILED(words->lpVtbl->GetAt(words, i, &word))) continue;
        if (SUCCEEDED(word->lpVtbl->get_BoundingRect(word, &r))) {
            if (r.X < x0) x0 = r.X;
            if (r.Y < y0) y0 = r.Y;
            if (r.X + r.Width > x1) x1 = r.X + r.Width;
            if (r.Y + r.Height > y1) y1 = r.Y + r.Height;
            if (each && SUCCEEDED(word->lpVtbl->get_Text(word, &text))) {
                // Outwards to whole pixels: nothing of the word may stick out.
                put_text(o, text, (int)r.X, (int)r.Y, (int)(r.X + r.Width + 1.0f) - (int)r.X, (int)(r.Y + r.Height + 1.0f) - (int)r.Y);
                WindowsDeleteString(text);
                text = NULL;
            }
        }
        DROP(word);
    }
    DROP(words);
    if (each) {
        put(o, "\n", 1);
        return;
    }
    if (x1 <= x0 || FAILED(line->lpVtbl->get_Text(line, &text))) return;
    put_text(o, text, (int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0));
    WindowsDeleteString(text);
}

int64_t bloodwidow_ocr(const uint8_t *px, uint32_t w, uint32_t h, uint32_t each, uint8_t *out, uint64_t room) {
    // Harmless when this thread is set up already, whichever way.
    const HRESULT began = RoInitialize(RO_INIT_MULTITHREADED);
    int64_t got = FAILED_TO_READ;
    uint32_t largest = 0;
    Engine *engine = open_engine(&largest);
    Bitmap *bitmap = NULL;
    Reading *reading = NULL;
    IAsyncInfo *info = NULL;
    Result *result = NULL;
    Lines *lines = NULL;
    if (!engine) { got = NO_LANGUAGE; goto done; }
    if (w == 0 || h == 0 || w > largest || h > largest || (uint64_t)w * h > 200000000ull) { got = TOO_LARGE; goto done; }
    bitmap = to_bitmap(px, w, h);
    if (!bitmap || FAILED(engine->lpVtbl->RecognizeAsync(engine, bitmap, &reading)) ||
        FAILED(reading->lpVtbl->QueryInterface(reading, &ID_ASYNC, (void **)&info))) goto done;
    AsyncStatus status = Started;
    for (int i = 0; i < 6000; i++) {
        if (FAILED(info->lpVtbl->get_Status(info, &status)) || status != Started) break;
        Sleep(5);
    }
    if (status == Started) info->lpVtbl->Cancel(info);
    if (status != Completed || FAILED(reading->lpVtbl->GetResults(reading, &result)) || !result) goto done;
    if (FAILED(result->lpVtbl->get_Lines(result, &lines))) goto done;
    Out o = {.at = out, .room = (size_t)room};
    unsigned count = 0;
    lines->lpVtbl->get_Size(lines, &count);
    for (unsigned i = 0; i < count; i++) {
        Line *line = NULL;
        if (FAILED(lines->lpVtbl->GetAt(lines, i, &line))) continue;
        put_line(&o, line, each);
        DROP(line);
    }
    got = (int64_t)o.n;
done:
    DROP(lines);
    DROP(result);
    DROP(info);
    DROP(reading);
    DROP(bitmap);
    DROP(engine);
    if (SUCCEEDED(began)) RoUninitialize();
    return got;
}
