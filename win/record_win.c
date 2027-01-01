// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// Recording a part of the desktop as a video (H.264 and AAC in an MP4 file).
//
// This runs in a process of its own, `--film`, so that the program itself never loads what it needs
// for it: Windows' media library, a graphics device for video, and sound. The displays are read
// through desktop duplication, drawn, turned into video colours and encoded on the graphics card;
// where that has no encoder, Windows' own one does it. See film.blood for the program's side.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include "record_dxbc.inc"

enum { SCREENS = 8, RATE = 48000, RING = RATE * 4 };
enum { SAYS = 0x8007, STARTED = 1, SECOND = 2, DONE = 3, FAILED = 4 };
// What it is told, as messages to its thread.
enum { PAUSE = WM_APP + 1, GO_ON, STOP, DISCARD, PLACE, SIZE_IS };
// Why it didn't work.
enum { NO_MEDIA = 1, NO_DEVICE, NO_ENCODER, NO_SCREEN, NO_FILE, DISK_FULL };

// Those that no library has.
static const GUID k_MPVGOPSize = {STATIC_CODECAPI_AVEncMPVGOPSize}, k_CommonRateControlMode = {STATIC_CODECAPI_AVEncCommonRateControlMode},
    k_CommonQuality = {STATIC_CODECAPI_AVEncCommonQuality}, k_CommonMeanBitRate = {STATIC_CODECAPI_AVEncCommonMeanBitRate},
    k_devices = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}}, k_devices_i = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}},
    k_client = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}}, k_capture = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};

#define LET_GO(x) do { if (x) { IUnknown_Release((IUnknown *)(x)); (x) = NULL; } } while (0)

typedef struct {
    RECT at;
    IDXGIOutput *out;
    IDXGIOutputDuplication *dup;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *view;
    WCHAR name[32];
    float white, peak;
    DXGI_MODE_ROTATION turned;
    ULONGLONG again;
    bool pointer;
    POINT where;
} Screen;

typedef struct { float place[4], from[4], turn[4], tone[4]; } Draw;

typedef struct {
    IAudioClient *client;
    IAudioCaptureClient *take;
    bool loop, on, failed;
    // The place in the recording its next sound belongs to.
    int64_t next;
    ULONGLONG again;
} Source;

static struct {
    HWND host;
    HANDLE parent;
    RECT area;
    int w, h, fps;
    bool sound, mic, pointer, fake;
    WCHAR *path;

    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    Screen screens[SCREENS];
    int n;
    ID3D11Texture2D *canvas, *luma, *chroma, *luma_out, *chroma_out;
    ID3D11RenderTargetView *canvas_to, *luma_to, *chroma_to;
    ID3D11ShaderResourceView *canvas_view;
    ID3D11VertexShader *quad;
    ID3D11PixelShader *ps_screen, *ps_pointer, *ps_luma, *ps_chroma;
    ID3D11SamplerState *smooth_s, *sharp_s;
    ID3D11BlendState *over, *flip;
    ID3D11Buffer *draw;
    // The pointer in two layers: what covers, and what turns the colours under it round.
    ID3D11ShaderResourceView *covers, *flips;
    int pw, ph;

    IMFSinkWriter *writer;
    IMFDXGIDeviceManager *manager;
    IMFVideoSampleAllocatorEx *pool;
    DWORD video, audio;
    bool card, writing;
    CRITICAL_SECTION lock;

    LARGE_INTEGER hz;
    // When the recording's time was 0, moved on by every pause; and where it stands while paused.
    volatile LONG64 zero, held;
    volatile LONG paused, ending;
    Source from[2];
    int32_t *ring;
    int64_t mixed;

    int64_t frames, missed, dropped, changed;
    double worst, spent;
    // How long after the start of the process each step was done, for tests.
    double step[6];
    int format, announced;
} g;

// ---------------------------------------------------------------------------
// Windows' media library, loaded only here
// ---------------------------------------------------------------------------

static HRESULT (WINAPI *mf_startup)(ULONG, DWORD);
static HRESULT (WINAPI *mf_shutdown)(void);
static HRESULT (WINAPI *mf_manager)(UINT *, IMFDXGIDeviceManager **);
static HRESULT (WINAPI *mf_attributes)(IMFAttributes **, UINT32);
static HRESULT (WINAPI *mf_type)(IMFMediaType **);
static HRESULT (WINAPI *mf_sample)(IMFSample **);
static HRESULT (WINAPI *mf_memory)(DWORD, IMFMediaBuffer **);
static HRESULT (WINAPI *mf_pool)(REFIID, void **);
static HRESULT (WINAPI *mf_writer)(LPCWSTR, IMFByteStream *, IMFAttributes *, IMFSinkWriter **);

static bool load_media(void) {
    HMODULE p = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32), r = LoadLibraryExW(L"mfreadwrite.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!p || !r) return false;
    #define GET(from, f, name) if (!((f) = (void *)GetProcAddress(from, name))) return false
    GET(p, mf_startup, "MFStartup");
    GET(p, mf_shutdown, "MFShutdown");
    GET(p, mf_manager, "MFCreateDXGIDeviceManager");
    GET(p, mf_attributes, "MFCreateAttributes");
    GET(p, mf_type, "MFCreateMediaType");
    GET(p, mf_sample, "MFCreateSample");
    GET(p, mf_memory, "MFCreateMemoryBuffer");
    GET(p, mf_pool, "MFCreateVideoSampleAllocatorEx");
    GET(r, mf_writer, "MFCreateSinkWriterFromURL");
    #undef GET
    return SUCCEEDED(mf_startup(MF_VERSION, MFSTARTUP_LITE));
}

// ---------------------------------------------------------------------------
// Time: in the 10 millionths of a second that the media library counts in
// ---------------------------------------------------------------------------

static int64_t ticks(void) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart / g.hz.QuadPart * 10000000 + c.QuadPart % g.hz.QuadPart * 10000000 / g.hz.QuadPart;
}

static int64_t film_time(void) { return g.paused ? g.held : ticks() - g.zero; }

static int64_t born;
static void step(int i) { g.step[i] = (double)(ticks() - born) / 10000; }

static void say(WPARAM what, LPARAM value) { if (g.host) PostMessageW(g.host, SAYS, what, value); }

// ---------------------------------------------------------------------------
// Displays
// ---------------------------------------------------------------------------

// How bright white is on an HDR display, as a multiple of 80 nits.
static float white_of(const WCHAR *name) {
    UINT32 np = 0, nm = 0;
    float white = 1;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm)) return white;
    DISPLAYCONFIG_PATH_INFO *p = calloc(np, sizeof *p);
    DISPLAYCONFIG_MODE_INFO *m = calloc(nm, sizeof *m);
    if (p && m && !QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, p, &nm, m, NULL)) {
        for (UINT32 i = 0; i < np; i++) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME s = {.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof s, p[i].sourceInfo.adapterId, p[i].sourceInfo.id}};
            if (DisplayConfigGetDeviceInfo(&s.header) || wcscmp(s.viewGdiDeviceName, name)) continue;
            DISPLAYCONFIG_SDR_WHITE_LEVEL l = {.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof l, p[i].targetInfo.adapterId, p[i].targetInfo.id}};
            if (!DisplayConfigGetDeviceInfo(&l.header) && l.SDRWhiteLevel > 0) white = (float)l.SDRWhiteLevel / 1000.0f;
            break;
        }
    }
    free(p);
    free(m);
    return white;
}

static void close_screen(Screen *s) {
    LET_GO(s->dup);
    s->again = GetTickCount64() + 60;
}

static bool open_screen(Screen *s) {
    IDXGIOutput5 *five = NULL;
    IDXGIOutput1 *one = NULL;
    DXGI_FORMAT want[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM};
    s->again = GetTickCount64() + 60;
    if (SUCCEEDED(IDXGIOutput_QueryInterface(s->out, &IID_IDXGIOutput5, (void **)&five))) {
        IDXGIOutput5_DuplicateOutput1(five, (IUnknown *)g.dev, 0, 2, want, &s->dup);
        LET_GO(five);
    }
    if (!s->dup && SUCCEEDED(IDXGIOutput_QueryInterface(s->out, &IID_IDXGIOutput1, (void **)&one))) {
        IDXGIOutput1_DuplicateOutput(one, (IUnknown *)g.dev, &s->dup);
        LET_GO(one);
    }
    if (!s->dup) return false;
    // It may have another size, turn or colour depth than before.
    DXGI_OUTDUPL_DESC d;
    DXGI_OUTPUT_DESC o;
    IDXGIOutputDuplication_GetDesc(s->dup, &d);
    s->turned = d.Rotation;
    g.announced = (int)d.ModeDesc.Format;
    if (SUCCEEDED(IDXGIOutput_GetDesc(s->out, &o))) s->at = o.DesktopCoordinates;
    return true;
}

// Makes room for pictures like this one. What a display announces isn't always what it gives.
static bool fit_screen(Screen *s, ID3D11Texture2D *from) {
    D3D11_TEXTURE2D_DESC f, t = {0};
    ID3D11Texture2D_GetDesc(from, &f);
    if (s->tex) ID3D11Texture2D_GetDesc(s->tex, &t);
    if (s->view && t.Width == f.Width && t.Height == f.Height && t.Format == f.Format) return true;
    g.format = (int)f.Format;
    s->white = s->peak = 0;
    if (f.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        IDXGIOutput6 *six = NULL;
        DXGI_OUTPUT_DESC1 more = {0};
        if (SUCCEEDED(IDXGIOutput_QueryInterface(s->out, &IID_IDXGIOutput6, (void **)&six))) {
            IDXGIOutput6_GetDesc1(six, &more);
            LET_GO(six);
        }
        s->white = white_of(s->name);
        // The same for the whole recording, so that nothing flickers.
        s->peak = more.MaxLuminance > 80 * s->white ? more.MaxLuminance / 80 / s->white : 1;
        if (s->peak > 8) s->peak = 8;
    }
    LET_GO(s->tex);
    LET_GO(s->view);
    t = (D3D11_TEXTURE2D_DESC){.Width = f.Width, .Height = f.Height, .MipLevels = 1, .ArraySize = 1, .Format = f.Format, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_SHADER_RESOURCE};
    return SUCCEEDED(ID3D11Device_CreateTexture2D(g.dev, &t, NULL, &s->tex)) && SUCCEEDED(ID3D11Device_CreateShaderResourceView(g.dev, (ID3D11Resource *)s->tex, NULL, &s->view));
}

static ID3D11ShaderResourceView *layer(const uint32_t *px, int w, int h) {
    ID3D11Texture2D *t = NULL;
    ID3D11ShaderResourceView *v = NULL;
    D3D11_TEXTURE2D_DESC d = {.Width = (UINT)w, .Height = (UINT)h, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE};
    D3D11_SUBRESOURCE_DATA in = {px, (UINT)w * 4, 0};
    if (FAILED(ID3D11Device_CreateTexture2D(g.dev, &d, &in, &t))) return NULL;
    ID3D11Device_CreateShaderResourceView(g.dev, (ID3D11Resource *)t, NULL, &v);
    LET_GO(t);
    return v;
}

static void read_pointer(Screen *s, UINT bytes) {
    DXGI_OUTDUPL_POINTER_SHAPE_INFO f;
    UINT got = 0;
    uint8_t *b = malloc(bytes);
    if (!b) return;
    if (FAILED(IDXGIOutputDuplication_GetFramePointerShape(s->dup, bytes, b, &got, &f))) { free(b); return; }
    int w = (int)f.Width, h = (int)(f.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME ? f.Height / 2 : f.Height);
    uint32_t *c = calloc((size_t)w * (size_t)h * 2, 4);
    if (c && w > 0 && h > 0) {
        uint32_t *x = c + (size_t)w * (size_t)h;
        bool any = false;
        for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
            size_t k = (size_t)j * (size_t)w + (size_t)i;
            if (f.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
                int bit = 7 - (i & 7);
                bool keep = b[(size_t)j * f.Pitch + (size_t)(i >> 3)] >> bit & 1, white = b[(size_t)(j + h) * f.Pitch + (size_t)(i >> 3)] >> bit & 1;
                if (!keep) c[k] = white ? 0xFFFFFFFF : 0xFF000000;
                else if (white) { x[k] = 0xFFFFFFFF; any = true; }
            } else {
                uint32_t v = *(uint32_t *)(b + (size_t)j * f.Pitch + (size_t)i * 4), a = v >> 24;
                if (f.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                    if (a == 0) c[k] = v | 0xFF000000;
                    else if (v & 0xFFFFFF) { x[k] = v; any = true; }
                } else c[k] = a << 24 | ((v >> 16 & 255) * a / 255) << 16 | ((v >> 8 & 255) * a / 255) << 8 | (v & 255) * a / 255;
            }
        }
        LET_GO(g.covers);
        LET_GO(g.flips);
        g.covers = layer(c, w, h);
        if (any) g.flips = layer(x, w, h);
        g.pw = w;
        g.ph = h;
    }
    free(c);
    free(b);
}

// Takes over what has changed on a display. True when something has.
static bool read_screen(Screen *s) {
    if (!s->dup && (GetTickCount64() < s->again || !open_screen(s))) return false;
    DXGI_OUTDUPL_FRAME_INFO f;
    IDXGIResource *r = NULL;
    HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(s->dup, 0, &f, &r);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
    // Another resolution, a full-screen game, the sign-in screen: it has to be asked for again.
    if (FAILED(hr)) { close_screen(s); return false; }
    bool news = false;
    // The first one is there although nothing was drawn for it.
    if (f.LastPresentTime.QuadPart || !s->view) {
        ID3D11Texture2D *t = NULL;
        if (SUCCEEDED(IDXGIResource_QueryInterface(r, &IID_ID3D11Texture2D, (void **)&t)) && fit_screen(s, t)) {
            ID3D11DeviceContext_CopyResource(g.ctx, (ID3D11Resource *)s->tex, (ID3D11Resource *)t);
            news = true;
        }
        LET_GO(t);
    }
    if (f.LastMouseUpdateTime.QuadPart) {
        s->pointer = f.PointerPosition.Visible;
        s->where = f.PointerPosition.Position;
        news = true;
    }
    if (f.PointerShapeBufferSize) { read_pointer(s, f.PointerShapeBufferSize); news = true; }
    LET_GO(r);
    if (FAILED(IDXGIOutputDuplication_ReleaseFrame(s->dup))) close_screen(s);
    return news;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static void quad(ID3D11RenderTargetView *to, int w, int h, ID3D11PixelShader *ps, ID3D11ShaderResourceView *what, ID3D11BlendState *mix, const Draw *d) {
    D3D11_VIEWPORT v = {0, 0, (float)w, (float)h, 0, 1};
    ID3D11ShaderResourceView *none = NULL;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(g.ctx, (ID3D11Resource *)g.draw, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    memcpy(m.pData, d, sizeof *d);
    ID3D11DeviceContext_Unmap(g.ctx, (ID3D11Resource *)g.draw, 0);
    ID3D11DeviceContext_PSSetShaderResources(g.ctx, 0, 1, &none);
    ID3D11DeviceContext_OMSetRenderTargets(g.ctx, 1, &to, NULL);
    ID3D11DeviceContext_OMSetBlendState(g.ctx, mix, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_RSSetViewports(g.ctx, 1, &v);
    ID3D11DeviceContext_PSSetShader(g.ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(g.ctx, 0, 1, &what);
    ID3D11DeviceContext_Draw(g.ctx, 4, 0);
}

static Draw place_at(RECT r) {
    float w = (float)(g.area.right - g.area.left), h = (float)(g.area.bottom - g.area.top);
    return (Draw){.place = {(float)(r.left - g.area.left) / w, (float)(r.top - g.area.top) / h, (float)(r.right - g.area.left) / w, (float)(r.bottom - g.area.top) / h}, .from = {0, 0, 1, 1}, .turn = {1, 0, 0, 1}};
}

static void compose(void) {
    static const float black[4] = {0, 0, 0, 1};
    bool scaled = g.w != ((g.area.right - g.area.left) & ~1);
    ID3D11DeviceContext_ClearRenderTargetView(g.ctx, g.canvas_to, black);
    for (int i = 0; i < g.n; i++) {
        Screen *s = &g.screens[i];
        if (!s->view) continue;
        Draw d = place_at(s->at);
        static const float turns[5][4] = {{1, 0, 0, 1}, {1, 0, 0, 1}, {0, 1, -1, 0}, {-1, 0, 0, -1}, {0, -1, 1, 0}};
        if (s->turned <= DXGI_MODE_ROTATION_ROTATE270) memcpy(d.turn, turns[s->turned], sizeof d.turn);
        d.tone[0] = s->white;
        d.tone[1] = s->peak;
        d.tone[3] = scaled;
        quad(g.canvas_to, g.w, g.h, g.ps_screen, s->view, NULL, &d);
    }
    if (!g.pointer) return;
    for (int i = 0; i < g.n; i++) {
        Screen *s = &g.screens[i];
        if (!s->pointer) continue;
        POINT p = {s->at.left + s->where.x, s->at.top + s->where.y};
        Draw d = place_at((RECT){p.x, p.y, p.x + g.pw, p.y + g.ph});
        if (g.covers) quad(g.canvas_to, g.w, g.h, g.ps_pointer, g.covers, g.over, &d);
        if (g.flips) quad(g.canvas_to, g.w, g.h, g.ps_pointer, g.flips, g.flip, &d);
    }
}

static bool make_target(int w, int h, DXGI_FORMAT f, ID3D11Texture2D **t, ID3D11RenderTargetView **to, ID3D11ShaderResourceView **view) {
    D3D11_TEXTURE2D_DESC d = {.Width = (UINT)w, .Height = (UINT)h, .MipLevels = 1, .ArraySize = 1, .Format = f, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_RENDER_TARGET | (view ? D3D11_BIND_SHADER_RESOURCE : 0)};
    if (FAILED(ID3D11Device_CreateTexture2D(g.dev, &d, NULL, t)) || FAILED(ID3D11Device_CreateRenderTargetView(g.dev, (ID3D11Resource *)*t, NULL, to))) return false;
    return !view || SUCCEEDED(ID3D11Device_CreateShaderResourceView(g.dev, (ID3D11Resource *)*t, NULL, view));
}

static bool make_drawing(void) {
    ID3D11Device *d = g.dev;
    if (FAILED(ID3D11Device_CreateVertexShader(d, film_quad_vs, sizeof film_quad_vs, NULL, &g.quad))
        || FAILED(ID3D11Device_CreatePixelShader(d, film_screen_ps, sizeof film_screen_ps, NULL, &g.ps_screen))
        || FAILED(ID3D11Device_CreatePixelShader(d, film_pointer_ps, sizeof film_pointer_ps, NULL, &g.ps_pointer))
        || FAILED(ID3D11Device_CreatePixelShader(d, film_luma_ps, sizeof film_luma_ps, NULL, &g.ps_luma))
        || FAILED(ID3D11Device_CreatePixelShader(d, film_chroma_ps, sizeof film_chroma_ps, NULL, &g.ps_chroma))) return false;
    D3D11_SAMPLER_DESC s = {.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP, .MaxLOD = D3D11_FLOAT32_MAX};
    if (FAILED(ID3D11Device_CreateSamplerState(d, &s, &g.smooth_s))) return false;
    s.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (FAILED(ID3D11Device_CreateSamplerState(d, &s, &g.sharp_s))) return false;
    D3D11_BLEND_DESC b = {.RenderTarget = {{TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 15}}};
    if (FAILED(ID3D11Device_CreateBlendState(d, &b, &g.over))) return false;
    b.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
    b.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_COLOR;
    if (FAILED(ID3D11Device_CreateBlendState(d, &b, &g.flip))) return false;
    D3D11_BUFFER_DESC c = {sizeof(Draw), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    if (FAILED(ID3D11Device_CreateBuffer(d, &c, NULL, &g.draw))) return false;
    if (!make_target(g.w, g.h, DXGI_FORMAT_B8G8R8A8_UNORM, &g.canvas, &g.canvas_to, &g.canvas_view)) return false;
    ID3D11SamplerState *both[] = {g.smooth_s, g.sharp_s};
    ID3D11DeviceContext_IASetPrimitiveTopology(g.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(g.ctx, g.quad, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(g.ctx, 0, 1, &g.draw);
    ID3D11DeviceContext_PSSetConstantBuffers(g.ctx, 0, 1, &g.draw);
    ID3D11DeviceContext_PSSetSamplers(g.ctx, 0, 2, both);
    return true;
}

// ---------------------------------------------------------------------------
// Writing the file
// ---------------------------------------------------------------------------

static void set_size(IMFMediaType *t, const GUID *key, UINT32 a, UINT32 b) { IMFMediaType_SetUINT64(t, key, (UINT64)a << 32 | b); }

static IMFMediaType *video_type(const GUID *what) {
    IMFMediaType *t = NULL;
    if (FAILED(mf_type(&t))) return NULL;
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, what);
    IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    set_size(t, &MF_MT_FRAME_SIZE, (UINT32)g.w, (UINT32)g.h);
    set_size(t, &MF_MT_FRAME_RATE, (UINT32)g.fps, 1);
    set_size(t, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    IMFMediaType_SetUINT32(t, &MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    IMFMediaType_SetUINT32(t, &MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    return t;
}

static IMFMediaType *sound_type(const GUID *what, UINT32 bytes) {
    IMFMediaType *t = NULL;
    if (FAILED(mf_type(&t))) return NULL;
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, what);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bytes);
    if (bytes == RATE * 4) {
        IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        IMFMediaType_SetUINT32(t, &MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    }
    return t;
}

static UINT32 bit_rate(void) {
    double r = (double)g.w * g.h * pow(g.fps / 30.0, 0.7) * 30 * 0.13;
    return (UINT32)(r < 2.5e6 ? 2.5e6 : r > 9e7 ? 9e7 : r);
}

static void close_writer(void) {
    LET_GO(g.writer);
    LET_GO(g.pool);
    LET_GO(g.manager);
    g.writing = false;
}

// `card`: the graphics card encodes. `how`: 0 a steady quality, 1 a rate that varies, 2 as the encoder likes.
static bool open_writer(bool card, int how) {
    IMFAttributes *a = NULL, *e = NULL;
    IMFMediaType *out = NULL, *in = NULL, *sound_out = NULL, *sound_in = NULL;
    bool ok = false;
    UINT token = 0;
    if (FAILED(mf_attributes(&a, 6))) return false;
    IMFAttributes_SetGUID(a, &MF_TRANSCODE_CONTAINERTYPE, &MFTranscodeContainerType_MPEG4);
    // It drops a picture rather than hold up those that follow.
    IMFAttributes_SetUINT32(a, &MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    if (card) {
        IMFAttributes_SetUINT32(a, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        if (FAILED(mf_manager(&token, &g.manager)) || FAILED(IMFDXGIDeviceManager_ResetDevice(g.manager, (IUnknown *)g.dev, token))) goto end;
        IMFAttributes_SetUnknown(a, &MF_SINK_WRITER_D3D_MANAGER, (IUnknown *)g.manager);
    }
    if (FAILED(mf_writer(g.path, NULL, a, &g.writer))) goto end;
    out = video_type(&MFVideoFormat_H264);
    in = video_type(&MFVideoFormat_NV12);
    if (!out || !in) goto end;
    IMFMediaType_SetUINT32(out, &MF_MT_AVG_BITRATE, bit_rate());
    IMFMediaType_SetUINT32(out, &MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    // 4K with 120 pictures a second is more than an encoder expects unless it is told.
    if ((double)g.w * g.h * g.fps > 5.4e8) IMFMediaType_SetUINT32(out, &MF_MT_MPEG2_LEVEL, 62);
    if (FAILED(IMFSinkWriter_AddStream(g.writer, out, &g.video))) goto end;
    if (FAILED(mf_attributes(&e, 6))) goto end;
    IMFAttributes_SetUINT32(e, &k_MPVGOPSize, (UINT32)g.fps * 2);
    if (how == 0) {
        IMFAttributes_SetUINT32(e, &k_CommonRateControlMode, eAVEncCommonRateControlMode_Quality);
        IMFAttributes_SetUINT32(e, &k_CommonQuality, 70);
    } else if (how == 1) {
        IMFAttributes_SetUINT32(e, &k_CommonRateControlMode, eAVEncCommonRateControlMode_UnconstrainedVBR);
        IMFAttributes_SetUINT32(e, &k_CommonMeanBitRate, bit_rate());
    }
    if (FAILED(IMFSinkWriter_SetInputMediaType(g.writer, g.video, in, how == 2 ? NULL : e))) goto end;
    if (g.sound || g.mic) {
        sound_out = sound_type(&MFAudioFormat_AAC, 24000);
        sound_in = sound_type(&MFAudioFormat_PCM, RATE * 4);
        if (!sound_out || !sound_in || FAILED(IMFSinkWriter_AddStream(g.writer, sound_out, &g.audio)) || FAILED(IMFSinkWriter_SetInputMediaType(g.writer, g.audio, sound_in, NULL))) goto end;
    }
    if (card) {
        IMFAttributes *p = NULL;
        if (FAILED(mf_pool(&IID_IMFVideoSampleAllocatorEx, (void **)&g.pool)) || FAILED(IMFVideoSampleAllocatorEx_SetDirectXManager(g.pool, (IUnknown *)g.manager)) || FAILED(mf_attributes(&p, 2))) goto end;
        IMFAttributes_SetUINT32(p, &MF_SA_D3D11_BINDFLAGS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER);
        IMFAttributes_SetUINT32(p, &MF_SA_D3D11_USAGE, D3D11_USAGE_DEFAULT);
        HRESULT hr = IMFVideoSampleAllocatorEx_InitializeSampleAllocatorEx(g.pool, 4, 16, p, in);
        if (FAILED(hr)) {
            IMFAttributes_SetUINT32(p, &MF_SA_D3D11_BINDFLAGS, D3D11_BIND_RENDER_TARGET);
            hr = IMFVideoSampleAllocatorEx_InitializeSampleAllocatorEx(g.pool, 4, 16, p, in);
        }
        LET_GO(p);
        if (FAILED(hr)) goto end;
    } else if (!g.luma) {
        if (!make_target(g.w, g.h, DXGI_FORMAT_R8_UNORM, &g.luma, &g.luma_to, NULL) || !make_target(g.w / 2, g.h / 2, DXGI_FORMAT_R8G8_UNORM, &g.chroma, &g.chroma_to, NULL)) goto end;
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(g.luma, &d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(g.dev, &d, NULL, &g.luma_out))) goto end;
        d.Width /= 2;
        d.Height /= 2;
        d.Format = DXGI_FORMAT_R8G8_UNORM;
        if (FAILED(ID3D11Device_CreateTexture2D(g.dev, &d, NULL, &g.chroma_out))) goto end;
    }
    ok = SUCCEEDED(IMFSinkWriter_BeginWriting(g.writer));
end:
    LET_GO(a); LET_GO(e); LET_GO(out); LET_GO(in); LET_GO(sound_out); LET_GO(sound_in);
    if (!ok) close_writer();
    g.card = card;
    g.writing = ok;
    return ok;
}

static void to_video(ID3D11RenderTargetView *luma, ID3D11RenderTargetView *chroma) {
    Draw d = {.place = {0, 0, 1, 1}, .from = {0, 0, 1, 1}, .turn = {1, 0, 0, 1}, .tone = {0, 0, 1.0f / (float)g.w, 0}};
    quad(luma, g.w, g.h, g.ps_luma, g.canvas_view, NULL, &d);
    quad(chroma, g.w / 2, g.h / 2, g.ps_chroma, g.canvas_view, NULL, &d);
}

static void copy_plane(ID3D11Texture2D *from, uint8_t *to, int rows) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(g.ctx, (ID3D11Resource *)from, 0, D3D11_MAP_READ, 0, &m))) return;
    for (int y = 0; y < rows; y++) memcpy(to + (size_t)y * (size_t)g.w, (uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)g.w);
    ID3D11DeviceContext_Unmap(g.ctx, (ID3D11Resource *)from, 0);
}

// The picture as it is now, for the encoder. False when the file can't be written any more.
static bool write_picture(int64_t at, int64_t lasts) {
    IMFSample *s = NULL;
    IMFMediaBuffer *b = NULL;
    if (g.card) {
        // None is free: the encoder is behind.
        if (FAILED(IMFVideoSampleAllocatorEx_AllocateSample(g.pool, &s))) { g.dropped++; return true; }
        IMFDXGIBuffer *x = NULL;
        ID3D11Texture2D *t = NULL;
        ID3D11RenderTargetView *y = NULL, *c = NULL;
        UINT slice = 0;
        if (SUCCEEDED(IMFSample_GetBufferByIndex(s, 0, &b)) && SUCCEEDED(IMFMediaBuffer_QueryInterface(b, &IID_IMFDXGIBuffer, (void **)&x)) && SUCCEEDED(IMFDXGIBuffer_GetResource(x, &IID_ID3D11Texture2D, (void **)&t))) {
            IMFDXGIBuffer_GetSubresourceIndex(x, &slice);
            D3D11_RENDER_TARGET_VIEW_DESC d = {.Format = DXGI_FORMAT_R8_UNORM, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY, .Texture2DArray = {0, slice, 1}};
            ID3D11Device_CreateRenderTargetView(g.dev, (ID3D11Resource *)t, &d, &y);
            d.Format = DXGI_FORMAT_R8G8_UNORM;
            ID3D11Device_CreateRenderTargetView(g.dev, (ID3D11Resource *)t, &d, &c);
            if (y && c) to_video(y, c);
            DWORD full = 0;
            if (SUCCEEDED(IMFMediaBuffer_GetMaxLength(b, &full))) IMFMediaBuffer_SetCurrentLength(b, full);
        }
        bool drawn = y && c;
        LET_GO(y); LET_GO(c); LET_GO(t); LET_GO(x);
        if (!drawn) { LET_GO(b); LET_GO(s); return false; }
        ID3D11DeviceContext_Flush(g.ctx);
    } else {
        DWORD n = (DWORD)(g.w * g.h * 3 / 2);
        BYTE *p = NULL;
        to_video(g.luma_to, g.chroma_to);
        ID3D11DeviceContext_CopyResource(g.ctx, (ID3D11Resource *)g.luma_out, (ID3D11Resource *)g.luma);
        ID3D11DeviceContext_CopyResource(g.ctx, (ID3D11Resource *)g.chroma_out, (ID3D11Resource *)g.chroma);
        if (FAILED(mf_sample(&s)) || FAILED(mf_memory(n, &b)) || FAILED(IMFMediaBuffer_Lock(b, &p, NULL, NULL))) { LET_GO(b); LET_GO(s); return false; }
        copy_plane(g.luma_out, p, g.h);
        copy_plane(g.chroma_out, p + g.w * g.h, g.h / 2);
        IMFMediaBuffer_Unlock(b);
        IMFMediaBuffer_SetCurrentLength(b, n);
        IMFSample_AddBuffer(s, b);
    }
    IMFSample_SetSampleTime(s, at);
    IMFSample_SetSampleDuration(s, lasts);
    EnterCriticalSection(&g.lock);
    HRESULT hr = IMFSinkWriter_WriteSample(g.writer, g.video, s);
    LeaveCriticalSection(&g.lock);
    LET_GO(b);
    LET_GO(s);
    if (SUCCEEDED(hr)) g.frames++;
    return SUCCEEDED(hr);
}

// ---------------------------------------------------------------------------
// Sound
// ---------------------------------------------------------------------------

static void close_source(Source *s) {
    if (s->client) IAudioClient_Stop(s->client);
    LET_GO(s->take);
    LET_GO(s->client);
    s->again = GetTickCount64() + 1000;
}

static bool open_source(Source *s) {
    IMMDeviceEnumerator *all = NULL;
    IMMDevice *d = NULL;
    WAVEFORMATEX f = {WAVE_FORMAT_PCM, 2, RATE, RATE * 4, 4, 16, 0};
    s->again = GetTickCount64() + 1000;
    if (SUCCEEDED(CoCreateInstance(&k_devices, NULL, CLSCTX_ALL, &k_devices_i, (void **)&all))
        && SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(all, s->loop ? eRender : eCapture, eConsole, &d))
        && SUCCEEDED(IMMDevice_Activate(d, &k_client, CLSCTX_ALL, NULL, (void **)&s->client))) {
        // Windows turns whatever the device has into what the file wants.
        DWORD how = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY | (s->loop ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0);
        if (FAILED(IAudioClient_Initialize(s->client, AUDCLNT_SHAREMODE_SHARED, how, 5000000, 0, &f, NULL)) || FAILED(IAudioClient_GetService(s->client, &k_capture, (void **)&s->take)) || FAILED(IAudioClient_Start(s->client))) close_source(s);
    }
    LET_GO(d);
    LET_GO(all);
    return s->take != NULL;
}

// Adds `n` pairs of samples (NULL: silence) that were heard at `at`.
static void add_sound(Source *s, const int16_t *p, int64_t n, int64_t at) {
    int64_t gap = at - s->next;
    // Its clock runs a little differently: only a real gap counts.
    if (gap > RATE / 50) s->next = at;
    // Or it was heard already, as after a pause.
    int64_t skip = gap < -RATE / 50 ? -gap : 0, to = s->next;
    if (skip >= n) return;
    for (int64_t i = skip; i < n; i++, to++) {
        if (to < g.mixed || to >= g.mixed + RING || !p) continue;
        size_t k = (size_t)(to % RING) * 2;
        g.ring[k] += p[i * 2];
        g.ring[k + 1] += p[i * 2 + 1];
    }
    s->next = to;
}

static void hear(Source *s) {
    if (!s->take && (GetTickCount64() < s->again || !open_source(s))) return;
    for (;;) {
        BYTE *p = NULL;
        UINT32 n = 0;
        DWORD f = 0;
        UINT64 when = 0;
        HRESULT hr = IAudioCaptureClient_GetBuffer(s->take, &p, &n, &f, NULL, &when);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) return;
        // Unplugged, or another one is in use now.
        if (FAILED(hr)) { close_source(s); return; }
        if (n && !g.paused && g.zero) {
            int64_t at = (when && !(f & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) ? (int64_t)when : ticks() - (int64_t)n * 10000000 / RATE) - g.zero;
            add_sound(s, f & AUDCLNT_BUFFERFLAGS_SILENT ? NULL : (int16_t *)p, n, at * RATE / 10000000);
        }
        IAudioCaptureClient_ReleaseBuffer(s->take, n);
    }
}

// For tests: a tone at the beginning of every second.
static void hum(Source *s, int64_t until) {
    while (s->next < until) {
        int16_t p[960];
        for (int i = 0; i < 480; i++) p[i * 2] = p[i * 2 + 1] = (int16_t)((s->next + i) % RATE < RATE / 10 ? 9000 * sin((double)((s->next + i) % RATE) * 6.283185 * 1000 / RATE) : 0);
        add_sound(s, p, 480, s->next);
    }
}

static void mix_until(int64_t end) {
    while (g.mixed < end) {
        DWORD n = (DWORD)(end - g.mixed > 1024 ? 1024 : end - g.mixed);
        IMFSample *s = NULL;
        IMFMediaBuffer *b = NULL;
        BYTE *p = NULL;
        if (SUCCEEDED(mf_sample(&s)) && SUCCEEDED(mf_memory(n * 4, &b)) && SUCCEEDED(IMFMediaBuffer_Lock(b, &p, NULL, NULL))) {
            for (DWORD i = 0; i < n * 2; i++) {
                int32_t *v = &g.ring[(size_t)((g.mixed + i / 2) % RING) * 2 + (i & 1)];
                ((int16_t *)p)[i] = (int16_t)(*v > 32767 ? 32767 : *v < -32768 ? -32768 : *v);
                *v = 0;
            }
            IMFMediaBuffer_Unlock(b);
            IMFMediaBuffer_SetCurrentLength(b, n * 4);
            IMFSample_AddBuffer(s, b);
            IMFSample_SetSampleTime(s, g.mixed * 10000000 / RATE);
            IMFSample_SetSampleDuration(s, (int64_t)n * 10000000 / RATE);
            EnterCriticalSection(&g.lock);
            IMFSinkWriter_WriteSample(g.writer, g.audio, s);
            LeaveCriticalSection(&g.lock);
        }
        LET_GO(b);
        LET_GO(s);
        g.mixed += n;
    }
}

static DWORD WINAPI sound_thread(void *ready) {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    for (int i = 0; i < 2; i++) if (g.from[i].on && !g.fake) g.from[i].failed = !open_source(&g.from[i]);
    SetEvent(ready);
    for (;;) {
        bool last = g.ending;
        int64_t now = g.zero ? film_time() * RATE / 10000000 : 0;
        for (int i = 0; i < 2; i++) if (g.from[i].on) { if (g.fake) hum(&g.from[i], now); else hear(&g.from[i]); }
        // What was heard just now can still be on its way.
        mix_until(last ? now : now - RATE / 5);
        if (last) break;
        Sleep(10);
    }
    for (int i = 0; i < 2; i++) close_source(&g.from[i]);
    CoUninitialize();
    return 0;
}

// ---------------------------------------------------------------------------
// For tests: made-up pictures instead of the displays
// ---------------------------------------------------------------------------

// Colours, a square that goes round, the number of the picture in black and white, and white all
// over the lower half at the beginning of every second.
static void draw_fake(int64_t at) {
    static uint32_t *px;
    Screen *s = &g.screens[0];
    int w = g.area.right - g.area.left, h = g.area.bottom - g.area.top;
    if (!px) {
        px = malloc((size_t)w * (size_t)h * 4);
        D3D11_TEXTURE2D_DESC d = {.Width = (UINT)w, .Height = (UINT)h, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_SHADER_RESOURCE};
        ID3D11Device_CreateTexture2D(g.dev, &d, NULL, &s->tex);
        ID3D11Device_CreateShaderResourceView(g.dev, (ID3D11Resource *)s->tex, NULL, &s->view);
        s->at = g.area;
        g.n = 1;
    }
    static const uint32_t bars[8] = {0xFFFFFFFF, 0xFFFFFF00, 0xFF00FFFF, 0xFF00FF00, 0xFFFF00FF, 0xFFFF0000, 0xFF0000FF, 0xFF808080};
    int64_t n = (at * g.fps + 5000000) / 10000000;
    bool flash = at % 10000000 < 1000000;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        uint32_t c = y < h / 4 ? bars[x * 8 / w] : y < h / 2 ? (n >> (15 - x * 16 / w) & 1 ? 0xFFFFFFFF : 0xFF000000) : flash ? 0xFFFFFFFF : 0xFF202428;
        px[(size_t)y * (size_t)w + (size_t)x] = c;
    }
    int bx = (int)(n * 7 % (w - 60)), by = h * 3 / 4;
    for (int y = by; y < by + 50 && y < h; y++) for (int x = bx; x < bx + 50; x++) px[(size_t)y * (size_t)w + (size_t)x] = 0xFFEB1E2D;
    ID3D11DeviceContext_UpdateSubresource(g.ctx, (ID3D11Resource *)s->tex, 0, NULL, px, (UINT)w * 4, 0);
}

// ---------------------------------------------------------------------------

// Connects to the graphics card that shows most of the area, unless that has happened, and finds its
// displays that have a part of it.
static bool find_screens(void) {
    static LUID known;
    IDXGIFactory1 *f = NULL;
    IDXGIAdapter1 *a = NULL, *best = NULL;
    LONG most = 0;
    for (int i = 0; i < g.n; i++) LET_GO(g.screens[i].out);
    g.n = 0;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f))) return false;
    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
        IDXGIOutput *o = NULL;
        LONG sum = 0;
        for (UINT k = 0; IDXGIAdapter1_EnumOutputs(a, k, &o) == S_OK; k++) {
            DXGI_OUTPUT_DESC d;
            RECT r;
            if (SUCCEEDED(IDXGIOutput_GetDesc(o, &d)) && IntersectRect(&r, &d.DesktopCoordinates, &g.area)) sum += (r.right - r.left) * (r.bottom - r.top);
            LET_GO(o);
        }
        if (sum > most) {
            LET_GO(best);
            best = a;
            most = sum;
        } else LET_GO(a);
    }
    LET_GO(f);
    if (!best && !g.fake) return false;
    DXGI_ADAPTER_DESC1 is = {0};
    if (best) IDXGIAdapter1_GetDesc1(best, &is);
    if (!g.dev || memcmp(&is.AdapterLuid, &known, sizeof known)) {
        D3D_FEATURE_LEVEL level;
        LET_GO(g.ctx);
        LET_GO(g.dev);
        known = is.AdapterLuid;
        HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)best, best ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &g.dev, &level, &g.ctx);
        if (FAILED(hr)) hr = D3D11CreateDevice((IDXGIAdapter *)best, best ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &g.dev, &level, &g.ctx);
        ID3D11Multithread *m = NULL;
        if (SUCCEEDED(hr) && SUCCEEDED(ID3D11DeviceContext_QueryInterface(g.ctx, &IID_ID3D11Multithread, (void **)&m))) {
            ID3D11Multithread_SetMultithreadProtected(m, TRUE);
            LET_GO(m);
        }
        if (FAILED(hr)) { LET_GO(best); return false; }
    }
    IDXGIOutput *o = NULL;
    for (UINT k = 0; best && !g.fake && IDXGIAdapter1_EnumOutputs(best, k, &o) == S_OK; k++) {
        DXGI_OUTPUT_DESC d;
        RECT r;
        if (g.n < SCREENS && SUCCEEDED(IDXGIOutput_GetDesc(o, &d)) && IntersectRect(&r, &d.DesktopCoordinates, &g.area)) {
            Screen *s = &g.screens[g.n++];
            s->out = o;
            s->at = d.DesktopCoordinates;
            memcpy(s->name, d.DeviceName, sizeof s->name);
        } else LET_GO(o);
        o = NULL;
    }
    LET_GO(best);
    return true;
}

static void set_area(int x, int y, int w, int h) {
    // Two pixels share a colour, so both ways it is an even number of them.
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    g.area = (RECT){x, y, x + (w & ~1), y + (h & ~1)};
    g.w = w & ~1;
    g.h = h & ~1;
    // More than this H.264 encoders don't take.
    double fit = fmin(1, g.h > g.w ? fmin(2304.0 / g.w, 4096.0 / g.h) : fmin(4096.0 / g.w, 2304.0 / g.h));
    if (fit < 1) { g.w = (int)(g.w * fit) & ~1; g.h = (int)(g.h * fit) & ~1; }
}

// Gets everything ready while the area is still being chosen: the graphics card's encoder takes
// half a second the first time. False when there is nothing to record after all.
static bool await_area(void) {
    WCHAR *file = g.path, name[1100];
    POINT c = {0};
    MSG m;
    bool sound = g.sound, mic = g.mic;
    GetCursorPos(&c);
    set_area(c.x, c.y, 1280, 720);
    if (find_screens()) {
        swprintf_s(name, 1100, L"%s.tmp", file);
        g.path = name;
        g.sound = g.mic = false;
        open_writer(true, 0);
        close_writer();
        DeleteFileW(name);
        g.path = file;
        g.sound = sound;
        g.mic = mic;
    }
    int x = 0, y = 0;
    for (;;) {
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == PLACE) { x = (int)m.wParam; y = (int)m.lParam; }
            if (m.message == SIZE_IS) {
                set_area(x, y, (int)m.wParam, (int)m.lParam);
                born = ticks();
                return true;
            }
            if (m.message == STOP || m.message == DISCARD || m.message == WM_QUIT) return false;
        }
        if (g.parent && WaitForSingleObject(g.parent, 0) == WAIT_OBJECT_0) return false;
        MsgWaitForMultipleObjects(g.parent ? 1 : 0, &g.parent, FALSE, INFINITE, QS_ALLINPUT);
    }
}

static bool disk_is_full(void) {
    WCHAR dir[1024];
    ULARGE_INTEGER left;
    wcsncpy_s(dir, 1024, g.path, _TRUNCATE);
    WCHAR *end = wcsrchr(dir, L'\\');
    if (end) end[1] = 0;
    return GetDiskFreeSpaceExW(dir, &left, NULL, NULL) && left.QuadPart < 300ull << 20;
}

static int fail(int why) {
    if (g.writer) { close_writer(); }
    if (g.path) DeleteFileW(g.path);
    say(FAILED, why);
    return why;
}

// A width of 0 means that the area comes later, as two messages.
// --film <window> <process> <x> <y> <w> <h> <pictures a second> <sound 0/1> <microphone 0/1> <pointer 0/1> <file>
int bloodwidow_film(void) {
    int n = 0;
    LPWSTR *v = CommandLineToArgvW(GetCommandLineW(), &n);
    MSG m;
    // So that it can be spoken to from now on.
    PeekMessageW(&m, NULL, 0, 0, PM_NOREMOVE);
    if (!v || n < 13) return 1;
    QueryPerformanceFrequency(&g.hz);
    FILETIME made, f[3];
    ULARGE_INTEGER a, b;
    GetProcessTimes(GetCurrentProcess(), &made, &f[0], &f[1], &f[2]);
    GetSystemTimePreciseAsFileTime(&f[0]);
    a.LowPart = made.dwLowDateTime; a.HighPart = made.dwHighDateTime;
    b.LowPart = f[0].dwLowDateTime; b.HighPart = f[0].dwHighDateTime;
    born = ticks() - (int64_t)(b.QuadPart - a.QuadPart);
    step(0);
    g.host = (HWND)(UINT_PTR)_wcstoui64(v[2], NULL, 10);
    g.parent = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)_wtoi(v[3]));
    int x = _wtoi(v[4]), y = _wtoi(v[5]), w = _wtoi(v[6]), h = _wtoi(v[7]);
    g.fps = _wtoi(v[8]);
    g.sound = _wtoi(v[9]);
    g.mic = _wtoi(v[10]);
    g.pointer = _wtoi(v[11]);
    g.path = v[12];
    g.fake = GetEnvironmentVariableW(L"BLOODWIDOW_TRIAL", NULL, 0) && GetEnvironmentVariableW(L"BLOODWIDOW_FAKE_FILM", NULL, 0);
    if (g.fps < 5 || g.fps > 240) g.fps = 60;
    InitializeCriticalSection(&g.lock);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    if (!load_media()) return fail(NO_MEDIA);
    if (w > 0) set_area(x, y, w, h); else if (!await_area()) { mf_shutdown(); return 0; }
    step(1);
    if (!find_screens() || !make_drawing()) return fail(NO_DEVICE);
    step(2);

    // The displays and the sound first: that they are ready takes longest.
    HANDLE ready = CreateEventW(NULL, TRUE, FALSE, NULL), ears = NULL;
    g.from[0] = (Source){.loop = true, .on = g.sound};
    g.from[1] = (Source){.on = g.mic};
    g.ring = calloc(RING * 2, sizeof *g.ring);
    bool any = g.fake;
    for (ULONGLONG until = GetTickCount64() + 2000; !any && GetTickCount64() < until;) {
        for (int i = 0; i < g.n; i++) if (read_screen(&g.screens[i])) any = true;
        if (!any) Sleep(2);
    }
    if (!any) return fail(NO_SCREEN);
    step(3);
    bool slow = g.fake && GetEnvironmentVariableW(L"BLOODWIDOW_NO_CARD", NULL, 0);
    int how = 0;
    bool open = false;
    for (int i = 0; i < 6 && !open; i++) {
        if (slow && i < 3) continue;
        // Not every one can do that many: half as many are better than none.
        if (i == 3 && g.fps > 60) { g.fps = 60; i = slow ? 3 : 0; }
        how = i;
        open = open_writer(i < 3, i % 3);
    }
    if (!open) return fail(GetFileAttributesW(g.path) == INVALID_FILE_ATTRIBUTES ? NO_FILE : NO_ENCODER);
    step(4);
    if (g.sound || g.mic) {
        ears = CreateThread(NULL, 0, sound_thread, ready, 0, NULL);
        WaitForSingleObject(ready, 1500);
    }

    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    int64_t next = 0, said = 0, all = (int64_t)10000000;
    int why = 0;
    bool keep = true, going = true, fresh = true;
    InterlockedExchange64(&g.zero, ticks());
    int64_t took = g.zero - born;
    say(STARTED, (g.card ? 1 : 0) | (g.mic && g.from[1].failed ? 2 : 0) | (g.sound && g.from[0].failed ? 4 : 0));
    while (going) {
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == PAUSE && !g.paused) {
                InterlockedExchange64(&g.held, film_time());
                InterlockedExchange(&g.paused, 1);
            }
            if (m.message == GO_ON && g.paused) {
                InterlockedExchange64(&g.zero, ticks() - g.held);
                InterlockedExchange(&g.paused, 0);
            }
            if (m.message == STOP || m.message == WM_QUIT) going = false;
            if (m.message == DISCARD) keep = going = false;
        }
        if (!going) break;
        // The program is gone: what there is, is kept.
        if (g.parent && WaitForSingleObject(g.parent, 0) == WAIT_OBJECT_0) break;
        if (g.paused) {
            MsgWaitForMultipleObjects(g.parent ? 1 : 0, &g.parent, FALSE, 500, QS_ALLINPUT);
            continue;
        }
        int64_t now = film_time(), due = next * all / g.fps;
        if (now < due) {
            LARGE_INTEGER t = {.QuadPart = now - due};
            SetWaitableTimer(timer, &t, 0, NULL, NULL, FALSE);
            MsgWaitForMultipleObjects(1, &timer, FALSE, 200, QS_ALLINPUT);
            continue;
        }
        if (now - due > all / g.fps) {
            int64_t to = now * g.fps / all;
            g.missed += to - next;
            next = to;
            due = next * all / g.fps;
        }
        bool news = fresh;
        if (g.fake) { draw_fake(due); news = true; }
        else for (int i = 0; i < g.n; i++) if (read_screen(&g.screens[i])) news = true;
        if (news) { compose(); g.changed++; }
        fresh = false;
        if (!write_picture(due, all / g.fps)) { why = NO_FILE; break; }
        next++;
        double ms = (double)(film_time() - now) / 10000;
        g.spent += ms;
        if (ms > g.worst) g.worst = ms;
        if (due / all != said) {
            said = due / all;
            say(SECOND, said);
            if (said % 5 == 0 && disk_is_full()) { why = DISK_FULL; break; }
        }
    }
    int64_t length = film_time();
    if (!g.paused) InterlockedExchange64(&g.held, length);
    InterlockedExchange(&g.paused, 1);
    if (ears) {
        // Silence and sound end where the pictures do.
        Sleep(30);
        InterlockedExchange(&g.ending, 1);
        WaitForSingleObject(ears, 3000);
    }
    int64_t t = ticks();
    HRESULT hr = keep ? IMFSinkWriter_Finalize(g.writer) : E_ABORT;
    if (g.fake || GetEnvironmentVariableW(L"BLOODWIDOW_TRIAL", NULL, 0) || GetEnvironmentVariableW(L"BLOODWIDOW_TRACE", NULL, 0)) {
        WCHAR name[1100];
        FILE *f = NULL;
        swprintf_s(name, 1100, L"%s.txt", g.path);
        if (keep && !_wfopen_s(&f, name, L"w")) {
            fprintf(f, "format %d (announced %d), main %.0f, media %.0f, device %.0f, displays %.0f, writer %.0f ms; ", g.format, g.announced, g.step[0], g.step[1], g.step[2], g.step[3], g.step[4]);
            fprintf(f, "ready %.1f ms, card %d, way %d, %d x %d at %d, frames %lld, changed %lld, missed %lld, dropped %lld, each %.3f ms, worst %.3f ms, finished in %.1f ms, length %.3f s, result %lx\n", (double)took / 10000, g.card, how, g.w, g.h, g.fps,
                    g.frames, g.changed, g.missed, g.dropped, g.frames ? g.spent / (double)g.frames : 0, g.worst, (double)(ticks() - t) / 10000, (double)length / 1e7, (unsigned long)hr);
            fclose(f);
        }
    }
    close_writer();
    if (!keep || (FAILED(hr) && g.frames == 0)) DeleteFileW(g.path);
    if (keep && FAILED(hr)) say(FAILED, why ? why : NO_FILE); else say(DONE, keep ? (LPARAM)(length / 10000) | (why == DISK_FULL ? (LPARAM)1 << 40 : 0) : -1);
    mf_shutdown();
    return 0;
}
