// Blood Widow's D3D11 renderer for the UI library on Windows. It replaces upstream's d3d12_win.c
// and draws the same scene with the same shaders (shaders.hlsl) and the same processor-side code.
// The reason is memory: the screen capture needs a D3D11 device anyway, and a D3D12 device beside
// it costs 54 MB before it has drawn anything. `ui_gpu_lend_device` lets both use one device.
// - One device for all windows, used by the UI thread only.
// - Instances go through dynamic buffers that start small and grow to what a frame needs.
// - Composition windows draw linear light into an sRGB target, and one more pass writes it into the
//   swap chain with gamma-premultiplied alpha, as upstream does.
// Not carried over: reloading shaders while running.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include "ui_win.h"
#include "../ui_clips.h"

#include <windows.h>
#include <d3d11.h>
#include "room_win.h"
#include <dxgi1_3.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shaders_dxbc.inc"

#define SWAPCHAIN_BUFFERS     2u // With a frame latency of 1, two are enough.
#define SWAPCHAIN_MAX_LATENCY 1u
#define FRAME_LATENCY_WAIT_MS 100u
#define GPU_WAIT_TIMEOUT_MS   5000u
#define MAX_QUADS          4096u
#define MAX_GLYPHS         32768u
#define MAX_CLIPS          16384u
_Static_assert(MAX_CLIPS == UI_CLIP_CAP, "MAX_CLIPS must match ui_clips.h UI_CLIP_CAP");
#define MAX_STROKES        4096u
#define INITIAL_TRIS           256u
#define MAX_TRI_INST_BYTES     (2048uLL * 1024uLL * 1024uLL)
#define INITIAL_IMAGE_INSTS    64u
#define MAX_IMAGE_INST_BYTES   (2048uLL * 1024uLL * 1024uLL)
#define MAX_IMAGE_SHADOW_BYTES (64uLL * 1024uLL * 1024uLL)
#define MAX_IMAGES         256u
#define MAX_IMAGE_DIM      16384u
#define RECOVER_BACKOFF_MIN_US   50000uLL
#define RECOVER_BACKOFF_MAX_US   2000000uLL
#define RECOVER_HEALTHY_PRESENTS 4u
_Static_assert((MAX_GLYPHS % 32u) == 0u, "MAX_GLYPHS must be a multiple of 32 for glyph_ct_bits");

#define COM_RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

#ifndef FE_FONTSMOOTHINGCLEARTYPE
#define FE_FONTSMOOTHINGCLEARTYPE      0x0002u
#endif
#ifndef FE_FONTSMOOTHINGORIENTATIONBGR
#define FE_FONTSMOOTHINGORIENTATIONBGR 0x0000u
#endif
#ifndef FE_FONTSMOOTHINGORIENTATIONRGB
#define FE_FONTSMOOTHINGORIENTATIONRGB 0x0001u
#endif
#ifndef SPI_GETFONTSMOOTHING
#define SPI_GETFONTSMOOTHING            0x004Au
#endif
#ifndef SPI_GETFONTSMOOTHINGTYPE
#define SPI_GETFONTSMOOTHINGTYPE        0x200Au
#endif
#ifndef SPI_GETFONTSMOOTHINGCONTRAST
#define SPI_GETFONTSMOOTHINGCONTRAST    0x200Cu
#endif
#ifndef SPI_GETFONTSMOOTHINGORIENTATION
#define SPI_GETFONTSMOOTHINGORIENTATION 0x2012u
#endif

static uint64_t now_us(void) {
    static volatile LONG64 s_freq = 0;
    LONG64 fq = InterlockedCompareExchange64(&s_freq, 0, 0);
    if (fq <= 0) {
        LARGE_INTEGER freq = { 0 };
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            fq = freq.QuadPart;
            (void)InterlockedCompareExchange64(&s_freq, fq, 0);
        }
    }
    LARGE_INTEGER ctr = { 0 };
    if (fq <= 0 || !QueryPerformanceCounter(&ctr) || ctr.QuadPart <= 0) {
        return (uint64_t)GetTickCount64() * 1000uLL;
    }
    uint64_t ticks = (uint64_t)ctr.QuadPart;
    uint64_t f = (uint64_t)fq;
    return (ticks / f) * 1000000uLL + ((ticks % f) * 1000000uLL) / f;
}

// Process-wide ClearType settings read from SystemParametersInfoW + BLOOD_UI_CLEARTYPE.
typedef struct UiClearTypeCfg {
    bool     os_enabled;
    bool     bgr;
    uint32_t contrast; // 1000..2200 (gamma = contrast * 0.001f; default 1400)
    int      env_mode; // -1 = unset, 0 = force off, 1 = force on (including headless)
} UiClearTypeCfg;

static SRWLOCK        g_ct_lock = SRWLOCK_INIT;
static UiClearTypeCfg g_ct_cfg = { .contrast = 1400u, .env_mode = -1 };

static uint32_t clamp_ct_contrast(uint32_t fsc) {
    if (fsc == 0u) return 1400u;
    if (fsc < 1000u) return 1000u;
    if (fsc > 2200u) return 2200u;
    return fsc;
}

void ui_gpu_refresh_cleartype(void) {
    BOOL fs = FALSE;
    UINT fst = 0u;
    UINT fsc = 1400u;
    UINT fso = FE_FONTSMOOTHINGORIENTATIONRGB;
    bool got_fs = SystemParametersInfoW(SPI_GETFONTSMOOTHING, 0u, &fs, 0u) != FALSE;
    bool got_fst = SystemParametersInfoW(SPI_GETFONTSMOOTHINGTYPE, 0u, &fst, 0u) != FALSE;
    if (!SystemParametersInfoW(SPI_GETFONTSMOOTHINGCONTRAST, 0u, &fsc, 0u)) fsc = 1400u;
    if (!SystemParametersInfoW(SPI_GETFONTSMOOTHINGORIENTATION, 0u, &fso, 0u)) {
        fso = FE_FONTSMOOTHINGORIENTATIONRGB;
    }
    char buf[8];
    DWORD en = GetEnvironmentVariableA("BLOOD_UI_CLEARTYPE", buf, (DWORD)sizeof(buf));
    int env_mode = -1;
    if (en == 1u && buf[0] == '0') env_mode = 0;
    else if (en == 1u && buf[0] == '1') env_mode = 1;

    AcquireSRWLockExclusive(&g_ct_lock);
    g_ct_cfg.os_enabled = got_fs && got_fst && (fs != FALSE) && (fst == FE_FONTSMOOTHINGCLEARTYPE);
    g_ct_cfg.bgr = (fso == FE_FONTSMOOTHINGORIENTATIONBGR);
    g_ct_cfg.contrast = clamp_ct_contrast((uint32_t)fsc);
    g_ct_cfg.env_mode = env_mode;
    ReleaseSRWLockExclusive(&g_ct_lock);
}

static void ct_read_cfg(bool *out_os_en, bool *out_bgr, uint32_t *out_contrast, int *out_env_mode) {
    AcquireSRWLockShared(&g_ct_lock);
    bool os_en = g_ct_cfg.os_enabled;
    bool bgr = g_ct_cfg.bgr;
    uint32_t contrast = g_ct_cfg.contrast;
    int env_mode = g_ct_cfg.env_mode;
    ReleaseSRWLockShared(&g_ct_lock);
    *out_os_en = os_en;
    *out_bgr = bgr;
    *out_contrast = contrast;
    *out_env_mode = env_mode;
}

static bool env_is_one(const char *name) {
    char buf[8];
    DWORD n = GetEnvironmentVariableA(name, buf, (DWORD)sizeof(buf));
    return n == 1u && buf[0] == '1';
}

// -----------------------------------------------------------------------------
// The device and everything that doesn't belong to one window
// -----------------------------------------------------------------------------
enum { UI_PIPE_QUAD = 0, UI_PIPE_VIBRANCY, UI_PIPE_TRI, UI_PIPE_GLYPH, UI_PIPE_GLYPH_CT, UI_PIPE_STROKE, UI_PIPE_IMAGE, UI_PIPE_RESOLVE, UI_PIPE_COUNT };
enum { UI_MIX_NONE = 0, UI_MIX_PREMUL, UI_MIX_VIBRANCY, UI_MIX_CLEARTYPE, UI_MIX_COUNT };

typedef struct UiPipe {
    ID3D11VertexShader *vs;
    ID3D11PixelShader  *ps;
    uint32_t            mix;
} UiPipe;

typedef struct UiWinShared {
    IDXGIFactory2         *factory;
    IDXGIDevice2          *dxgi;
    ID3D11Device          *device;
    ID3D11DeviceContext   *ctx;
    UiPipe                 pipe[UI_PIPE_COUNT];
    ID3D11BlendState      *mix[UI_MIX_COUNT];
    ID3D11RasterizerState *raster;
    ID3D11SamplerState    *sampler[2]; // nearest for glyphs, linear for pictures
    ID3D11Buffer          *frame_cb;
    ID3D11Buffer          *draw_cb;
    HANDLE                 idle_ev;
    bool                   is_warp;
    uint32_t               ref_count;
} UiWinShared;

static UiWinShared  *g_shared[2] = { NULL, NULL }; // [0] graphics card, [1] software
static ID3D11Device *g_lent = NULL;

static void shared_destroy(UiWinShared *s) {
    if (!s) return;
    if (s->ctx) {
        ID3D11DeviceContext_ClearState(s->ctx);
        ID3D11DeviceContext_Flush(s->ctx);
    }
    COM_RELEASE(s->draw_cb);
    COM_RELEASE(s->frame_cb);
    COM_RELEASE(s->sampler[0]);
    COM_RELEASE(s->sampler[1]);
    COM_RELEASE(s->raster);
    for (uint32_t i = 0u; i < UI_MIX_COUNT; i++) COM_RELEASE(s->mix[i]);
    for (uint32_t i = 0u; i < UI_PIPE_COUNT; i++) {
        COM_RELEASE(s->pipe[i].vs);
        COM_RELEASE(s->pipe[i].ps);
    }
    COM_RELEASE(s->factory);
    COM_RELEASE(s->dxgi);
    COM_RELEASE(s->ctx);
    COM_RELEASE(s->device);
    if (s->idle_ev) CloseHandle(s->idle_ev);
    free(s);
}

static bool device_alive(ID3D11Device *d) { return d && ID3D11Device_GetDeviceRemovedReason(d) == S_OK; }

static bool make_mix(ID3D11Device *d, uint32_t kind, ID3D11BlendState **out) {
    D3D11_BLEND_DESC b;
    memset(&b, 0, sizeof(b));
    D3D11_RENDER_TARGET_BLEND_DESC *rt = &b.RenderTarget[0];
    rt->BlendEnable = kind != UI_MIX_NONE;
    rt->SrcBlend = D3D11_BLEND_ONE;
    rt->DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt->SrcBlendAlpha = D3D11_BLEND_ONE;
    rt->DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    if (kind == UI_MIX_CLEARTYPE) {
        // One coverage per colour; what is opaque stays exactly opaque.
        rt->DestBlend = D3D11_BLEND_INV_SRC1_COLOR;
        rt->SrcBlendAlpha = D3D11_BLEND_ZERO;
        rt->DestBlendAlpha = D3D11_BLEND_ONE;
    } else if (kind == UI_MIX_VIBRANCY) {
        rt->SrcBlend = D3D11_BLEND_ZERO;
        rt->SrcBlendAlpha = D3D11_BLEND_ZERO;
    }
    rt->BlendOp = D3D11_BLEND_OP_ADD;
    rt->BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt->RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    return SUCCEEDED(ID3D11Device_CreateBlendState(d, &b, out));
}

static bool make_constants(ID3D11Device *d, ID3D11Buffer **out) {
    D3D11_BUFFER_DESC b = { .ByteWidth = 16u, .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE };
    return SUCCEEDED(ID3D11Device_CreateBuffer(d, &b, NULL, out));
}

// The two programs and the mixing of one kind of drawing.
static bool make_pipe(UiWinShared *s, uint32_t which) {
    static const struct { const void *vs; size_t vn; const void *ps; size_t pn; uint32_t mix; } what[UI_PIPE_COUNT] = {
        [UI_PIPE_QUAD] = { ui_dxbc_quad_vs, sizeof(ui_dxbc_quad_vs), ui_dxbc_quad_fs, sizeof(ui_dxbc_quad_fs), UI_MIX_PREMUL },
        [UI_PIPE_VIBRANCY] = { ui_dxbc_quad_vs, sizeof(ui_dxbc_quad_vs), ui_dxbc_vibrancy_fs, sizeof(ui_dxbc_vibrancy_fs), UI_MIX_VIBRANCY },
        [UI_PIPE_TRI] = { ui_dxbc_tri_vs, sizeof(ui_dxbc_tri_vs), ui_dxbc_tri_fs, sizeof(ui_dxbc_tri_fs), UI_MIX_PREMUL },
        [UI_PIPE_GLYPH] = { ui_dxbc_glyph_vs, sizeof(ui_dxbc_glyph_vs), ui_dxbc_glyph_fs, sizeof(ui_dxbc_glyph_fs), UI_MIX_PREMUL },
        [UI_PIPE_GLYPH_CT] = { ui_dxbc_glyph_ct_vs, sizeof(ui_dxbc_glyph_ct_vs), ui_dxbc_glyph_ct_fs, sizeof(ui_dxbc_glyph_ct_fs), UI_MIX_CLEARTYPE },
        [UI_PIPE_STROKE] = { ui_dxbc_stroke_vs, sizeof(ui_dxbc_stroke_vs), ui_dxbc_stroke_fs, sizeof(ui_dxbc_stroke_fs), UI_MIX_PREMUL },
        [UI_PIPE_IMAGE] = { ui_dxbc_image_vs, sizeof(ui_dxbc_image_vs), ui_dxbc_image_fs, sizeof(ui_dxbc_image_fs), UI_MIX_PREMUL },
        [UI_PIPE_RESOLVE] = { ui_dxbc_dcomp_vs, sizeof(ui_dxbc_dcomp_vs), ui_dxbc_dcomp_fs, sizeof(ui_dxbc_dcomp_fs), UI_MIX_NONE },
    };
    UiPipe *p = &s->pipe[which];
    if (p->vs && p->ps) return true;
    p->mix = what[which].mix;
    if (!s->mix[p->mix] && !make_mix(s->device, p->mix, &s->mix[p->mix])) return false;
    if (!p->vs && FAILED(ID3D11Device_CreateVertexShader(s->device, what[which].vs, what[which].vn, NULL, &p->vs))) return false;
    return SUCCEEDED(ID3D11Device_CreatePixelShader(s->device, what[which].ps, what[which].pn, NULL, &p->ps));
}

static bool shared_fill(UiWinShared *s) {
    ID3D11Device *d = s->device;
    ID3D11Device_GetImmediateContext(d, &s->ctx);
    if (!s->ctx || FAILED(ID3D11Device_QueryInterface(d, &IID_IDXGIDevice2, (void **)&s->dxgi))) return false;
    IDXGIAdapter *card = NULL;
    if (FAILED(IDXGIDevice2_GetAdapter(s->dxgi, &card)) || !card) return false;
    HRESULT hr = IDXGIAdapter_GetParent(card, &IID_IDXGIFactory2, (void **)&s->factory);
    COM_RELEASE(card);
    if (FAILED(hr) || !s->factory) return false;
    s->idle_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!s->idle_ev) return false;

    // Blood Widow: what only an opaque window or a blurred one draws with is made when it is first used.
    if (!make_pipe(s, UI_PIPE_QUAD) || !make_pipe(s, UI_PIPE_TRI) || !make_pipe(s, UI_PIPE_GLYPH) || !make_pipe(s, UI_PIPE_STROKE) || !make_pipe(s, UI_PIPE_IMAGE)) return false;

    D3D11_RASTERIZER_DESC r = { .FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE };
    if (FAILED(ID3D11Device_CreateRasterizerState(d, &r, &s->raster))) return false;
    for (uint32_t i = 0u; i < 2u; i++) {
        D3D11_SAMPLER_DESC p = {
            .Filter = i == 0u ? D3D11_FILTER_MIN_MAG_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR,
            .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
            .ComparisonFunc = D3D11_COMPARISON_NEVER, .MaxLOD = D3D11_FLOAT32_MAX,
        };
        if (FAILED(ID3D11Device_CreateSamplerState(d, &p, &s->sampler[i]))) return false;
    }
    return make_constants(d, &s->frame_cb) && make_constants(d, &s->draw_cb);
}

static UiWinShared *shared_acquire(bool prefer_warp) {
    if (env_is_one("BLOOD_UI_FORCE_WARP")) prefer_warp = true;
    UiWinShared *s = g_shared[prefer_warp ? 1 : 0];
    if (s && device_alive(s->device)) {
        s->ref_count++;
        return s;
    }
    for (int soft = prefer_warp ? 1 : 0; soft < 2; soft++) {
        s = calloc(1u, sizeof(*s));
        if (!s) return NULL;
        s->is_warp = soft == 1;
        if (soft == 0 && device_alive(g_lent)) {
            s->device = g_lent;
            ID3D11Device_AddRef(g_lent);
        } else {
            (void)D3D11CreateDevice(NULL, soft ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, NULL,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0u, D3D11_SDK_VERSION, &s->device, NULL, NULL);
        }
        if (s->device && ID3D11Device_GetFeatureLevel(s->device) >= D3D_FEATURE_LEVEL_11_0 && shared_fill(s)) {
            s->ref_count = 1u;
            // Windows still on a lost device let go of it when they notice; it no longer counts.
            g_shared[prefer_warp ? 1 : 0] = s;
            return s;
        }
        shared_destroy(s);
    }
    return NULL;
}

static void shared_release(UiWinShared *s) {
    if (!s || --s->ref_count != 0u) return;
    for (uint32_t i = 0u; i < 2u; i++) if (g_shared[i] == s) g_shared[i] = NULL;
    shared_destroy(s);
}

void ui_gpu_lend_device(void *d3d11_device) {
    ID3D11Device *d = (ID3D11Device *)d3d11_device;
    if (d) ID3D11Device_AddRef(d);
    COM_RELEASE(g_lent);
    g_lent = d;
}

typedef struct UiGlyphBand {
    uint32_t band;
    uint32_t first;
    uint32_t count;
} UiGlyphBand;

// Metadata for replaying the most recently submitted ring slot into a transient offscreen target
// (live HWND readback/screenshot, or readback after an async shader reload swaps PSOs).
// Compact per-frame quad record for the CPU ClearType opaque-backing containment gate.
typedef struct UiCtQuad {
    float    x0, y0, x1, y1;     // Quad rect (opaque) or clipped outer AABB (kind != 0 occluder)
    float    r[4];               // Corner radii (TL, TR, BR, BL), clamped to min(w, h) * 0.5
    float    cx0, cy0, cx1, cy1; // Clip rect (valid iff has_clip)
    float    cr[4];              // Clip corner radii (unclamped, matching clip_coverage)
    uint32_t q_idx;              // Index in g->quads (draw order)
    bool     opaque;             // true = opaque kind == 0; false = kind != 0 occluder
    bool     has_clip;
} UiCtQuad;

typedef struct UiLastFrame {
    bool        valid;
    bool        theme_light;
    bool        ct_ready;
    uint32_t    ct_params;
    uint32_t    clip_cnt;
    uint32_t    base_max_band;
    uint32_t    ov_max_band;
    uint32_t    base_mask[UI_BAND_MASK_WORDS];
    uint32_t    ov_mask[UI_BAND_MASK_WORDS];
    uint32_t    base_q, ov_q;
    uint32_t    base_t, ov_t;
    uint32_t    base_i, ov_i;
    uint32_t    base_s, ov_s;
    uint32_t    base_g, ov_g;
    uint32_t    base_ig, ov_ig;
    uint32_t    base_s_band_n, ov_s_band_n;
    uint32_t    base_g_band_n, ov_g_band_n;
    uint32_t    base_ig_band_n, ov_ig_band_n;
    UiGlyphBand base_s_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand ov_s_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand base_g_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand ov_g_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand base_ig_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand ov_ig_bands[UI_MAX_DRAW_BAND + 1u];
} UiLastFrame;

// -----------------------------------------------------------------------------
// One window
// -----------------------------------------------------------------------------
typedef struct TexSlot {
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
    uint8_t                  *shadow; // images[] only: to bring it back after a lost device
    size_t                    shadow_bytes;
    uint32_t                  w;
    uint32_t                  h;
    DXGI_FORMAT               format;
} TexSlot;

typedef struct UiRows {
    ID3D11Buffer             *buf;
    ID3D11ShaderResourceView *srv;
    uint32_t                  cap;
} UiRows;

enum { UI_ROWS_QUADS = 0, UI_ROWS_TRIS, UI_ROWS_GLYPHS, UI_ROWS_CLIPS, UI_ROWS_STROKES, UI_ROWS_IMAGES, UI_ROWS_COUNT };

struct UiGpu {
    UiWinShared              *shared;
    UiWinSurface              surf;
    bool                      headless;
    bool                      theme_light;
    uint32_t                  width_pt, height_pt;
    uint32_t                  px_w, px_h;
    float                     scale;
    uint32_t                  frame_ix;
    uint64_t                  device_removed_count;
    uint64_t                  next_recover_us;
    uint64_t                  recover_backoff_us;
    uint32_t                  healthy_presents;
    bool                      device_lost;
    // A hidden window at rest has 1x1 buffers of one colour, which its shell stretches over the
    // whole window; the next frame makes real ones again.
    bool                      resting;
    bool                      unseen; // A swap chain that has no frame yet.

    UiRows                    rows[UI_ROWS_COUNT]; // t0..t5
    ID3D11Texture2D          *atlas_tex;
    ID3D11ShaderResourceView *atlas_srv;
    ID3D11Texture2D          *atlas_ct_tex; // Made for the first ClearType glyph.
    ID3D11ShaderResourceView *atlas_ct_srv;
    TexSlot                   images[MAX_IMAGES];
    uint64_t                  image_shadow_total;
    TexSlot                   externals[UI_MAX_EXTERNAL];

    // The scene in linear light. Composition windows always have one, plain windows only to be read.
    ID3D11Texture2D          *target_tex;
    ID3D11RenderTargetView   *target_rtv;
    ID3D11ShaderResourceView *target_srv;
    bool                      target_fresh;

    IDXGISwapChain2          *swapchain;
    ID3D11RenderTargetView   *back_rtv;
    HANDLE                    frame_waitable;
    bool                      swapchain_waitable;
    bool                      frame_latency_ready;
    uint64_t                  swapchain_gen;

    UiText                   *text;
    QuadInst                 *quads;
    TriInst                  *tris;
    uint32_t                  tris_cap;
    uint64_t                  tri_max_bytes;
    bool                      tri_short_reported;
    GlyphInst                *glyphs;
    ClipRect                 *clips;
    StrokeInst               *strokes;
    ImageInst                *imgs;
    uint32_t                  imgs_cap;
    uint64_t                  image_max_bytes;
    bool                      image_short_reported;
    uint32_t                  icon_run_prefix;
    uint32_t                  glyph_ct_bits[MAX_GLYPHS / 32u];
    UiCtQuad                 *ct_quads;
    uint32_t                  ct_quads_cap;
    UiLastFrame               last_frame;
    bool                      asleep;
    bool                      see_through;   // Blood Widow: an off-screen picture keeps clear what nothing is drawn on
};

static ID3D11DeviceContext *ctx_of(const UiGpu *g) { return g->shared->ctx; }

// Hands over everything asked for and waits until the card has done it.
static bool wait_gpu_idle(UiGpu *g) {
    if (!g || !g->shared || !g->shared->ctx) return false;
    if (FAILED(IDXGIDevice2_EnqueueSetEvent(g->shared->dxgi, g->shared->idle_ev))) return false;
    ID3D11DeviceContext_Flush(g->shared->ctx);
    return WaitForSingleObject(g->shared->idle_ev, GPU_WAIT_TIMEOUT_MS) == WAIT_OBJECT_0 && device_alive(g->shared->device);
}

// The immediate context hands frames over in order, so no picture has to wait for an earlier one.
uint64_t ui_gpu_pending_fence(UiGpu *g, uint64_t token) { (void)g; (void)token; return 0uLL; }

static bool make_texture(
    ID3D11Device *d, uint32_t w, uint32_t h, DXGI_FORMAT format, DXGI_FORMAT view, UINT bind,
    ID3D11Texture2D **tex, ID3D11ShaderResourceView **srv
) {
    D3D11_TEXTURE2D_DESC t = {
        .Width = w, .Height = h, .MipLevels = 1u, .ArraySize = 1u, .Format = format,
        .SampleDesc = { .Count = 1u }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = bind,
    };
    D3D11_SHADER_RESOURCE_VIEW_DESC v = { .Format = view, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MipLevels = 1u } };
    if (FAILED(ID3D11Device_CreateTexture2D(d, &t, NULL, tex))) { *tex = NULL; return false; }
    if (srv && FAILED(ID3D11Device_CreateShaderResourceView(d, (ID3D11Resource *)*tex, &v, srv))) {
        *srv = NULL;
        COM_RELEASE(*tex);
        return false;
    }
    return true;
}

static void put_rows(UiGpu *g, ID3D11Texture2D *tex, const uint8_t *px, uint32_t y0, uint32_t y1, uint32_t pitch) {
    D3D11_BOX b = { .left = 0u, .top = y0, .front = 0u, .right = UI_ATLAS_DIM, .bottom = y1, .back = 1u };
    ID3D11DeviceContext_UpdateSubresource(ctx_of(g), (ID3D11Resource *)tex, 0u, &b, px + (size_t)y0 * pitch, pitch, 0u);
}

// Writes `n` instances where the shaders read them, with a larger buffer first if they don't fit.
static bool put_instances(UiGpu *g, uint32_t which, const void *src, uint32_t n, uint32_t stride) {
    if (n == 0u) return true;
    UiRows *r = &g->rows[which];
    if (n > r->cap) {
        uint32_t cap = r->cap > 0u ? r->cap : 64u;
        while (cap < n) cap = cap > UINT32_MAX / 2u ? n : cap * 2u;
        if ((uint64_t)cap * stride > UINT32_MAX) return false;
        D3D11_BUFFER_DESC b = {
            .ByteWidth = cap * stride, .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_SHADER_RESOURCE,
            .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, .StructureByteStride = stride,
        };
        D3D11_SHADER_RESOURCE_VIEW_DESC v = { .Format = DXGI_FORMAT_UNKNOWN, .ViewDimension = D3D11_SRV_DIMENSION_BUFFER, .Buffer = { .NumElements = cap } };
        ID3D11Buffer *buf = NULL;
        ID3D11ShaderResourceView *srv = NULL;
        if (FAILED(ID3D11Device_CreateBuffer(g->shared->device, &b, NULL, &buf))) return false;
        if (FAILED(ID3D11Device_CreateShaderResourceView(g->shared->device, (ID3D11Resource *)buf, &v, &srv))) {
            COM_RELEASE(buf);
            return false;
        }
        COM_RELEASE(r->srv);
        COM_RELEASE(r->buf);
        *r = (UiRows){ .buf = buf, .srv = srv, .cap = cap };
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(ctx_of(g), (ID3D11Resource *)r->buf, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m))) return false;
    memcpy(m.pData, src, (size_t)n * stride);
    ID3D11DeviceContext_Unmap(ctx_of(g), (ID3D11Resource *)r->buf, 0u);
    return true;
}

static void put_constants(UiGpu *g, ID3D11Buffer *b, const void *v16) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(ctx_of(g), (ID3D11Resource *)b, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m))) return;
    memcpy(m.pData, v16, 16u);
    ID3D11DeviceContext_Unmap(ctx_of(g), (ID3D11Resource *)b, 0u);
}

// -----------------------------------------------------------------------------
// Targets
// -----------------------------------------------------------------------------
static void fill_target_clear_rgba(const UiGpu *g, bool theme_light, float out[4]) {
    if (g->surf.kind == UI_WIN_SURFACE_DCOMP || g->see_through) {
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 0.0f;
    } else if (theme_light) {
        float v = ui_win_srgb_to_lin(236u);
        out[0] = v; out[1] = v; out[2] = v; out[3] = 1.0f;
    } else {
        float d = ui_win_srgb_to_lin(22u);
        out[0] = d; out[1] = d; out[2] = ui_win_srgb_to_lin(24u); out[3] = 1.0f;
    }
}

static void drop_offscreen_target(UiGpu *g) {
    COM_RELEASE(g->target_srv);
    COM_RELEASE(g->target_rtv);
    COM_RELEASE(g->target_tex);
    g->target_fresh = false;
}

static bool ensure_offscreen_target(UiGpu *g, uint32_t pw, uint32_t ph) {
    if (g->target_tex) return true;
    if (pw == 0u || ph == 0u) return false;
    ID3D11Device *d = g->shared->device;
    if (!make_texture(d, pw, ph, DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM,
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, &g->target_tex, &g->target_srv)) return false;
    D3D11_RENDER_TARGET_VIEW_DESC v = { .Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D };
    if (FAILED(ID3D11Device_CreateRenderTargetView(d, (ID3D11Resource *)g->target_tex, &v, &g->target_rtv))) {
        g->target_rtv = NULL;
        drop_offscreen_target(g);
        return false;
    }
    g->target_fresh = false;
    return true;
}

// Nothing may still point at a swap chain's buffers when they change size, not even the context.
static void drop_targets(UiGpu *g) {
    COM_RELEASE(g->back_rtv);
    drop_offscreen_target(g);
    g->last_frame.valid = false;
    if (g->shared && g->shared->ctx) {
        ID3D11DeviceContext_ClearState(g->shared->ctx);
        ID3D11DeviceContext_Flush(g->shared->ctx);
    }
}

static void release_swapchain(UiGpu *g) {
    if (g->frame_waitable) {
        CloseHandle(g->frame_waitable);
        g->frame_waitable = NULL;
    }
    g->swapchain_waitable = false;
    g->frame_latency_ready = false;
    COM_RELEASE(g->swapchain);
}

static HRESULT create_swapchain_with_flags(UiGpu *g, const DXGI_SWAP_CHAIN_DESC1 *scd, IDXGISwapChain1 **out) {
    *out = NULL;
    IUnknown *d = (IUnknown *)g->shared->device;
    if (g->surf.kind == UI_WIN_SURFACE_DCOMP) return IDXGIFactory2_CreateSwapChainForComposition(g->shared->factory, d, scd, NULL, out);
    if (g->surf.kind == UI_WIN_SURFACE_HWND && g->surf.hwnd) {
        return IDXGIFactory2_CreateSwapChainForHwnd(g->shared->factory, d, (HWND)g->surf.hwnd, scd, NULL, NULL, out);
    }
    return E_FAIL;
}

// Waiting for the display happens asleep here instead of inside Present. The limit keeps hidden
// windows, which are never shown, from hanging.
static void wait_frame_latency(UiGpu *g, DWORD timeout_ms) {
    if (!g || !g->frame_waitable || g->frame_latency_ready) return;
    if (WaitForSingleObject(g->frame_waitable, timeout_ms) == WAIT_OBJECT_0) g->frame_latency_ready = true;
}

// Blood Widow: waits until Windows has taken the last frame, for a window that wants to know where
// the pointer is only then.
bool ui_gpu_frame_ready(UiGpu *g, uint32_t ms) {
    if (!g || g->device_lost || !g->frame_waitable) return true;
    wait_frame_latency(g, ms);
    return g->frame_latency_ready;
}

static bool take_back_buffer(UiGpu *g) {
    ID3D11Texture2D *back = NULL;
    if (FAILED(IDXGISwapChain2_GetBuffer(g->swapchain, 0u, &IID_ID3D11Texture2D, (void **)&back)) || !back) return false;
    D3D11_RENDER_TARGET_VIEW_DESC v = {
        .Format = g->surf.kind == UI_WIN_SURFACE_DCOMP ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
        .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
    };
    HRESULT hr = ID3D11Device_CreateRenderTargetView(g->shared->device, (ID3D11Resource *)back, &v, &g->back_rtv);
    COM_RELEASE(back);
    if (FAILED(hr)) g->back_rtv = NULL;
    return SUCCEEDED(hr);
}

static UINT swapchain_flags(const UiGpu *g) {
    return g->swapchain_waitable ? (UINT)DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u;
}

static bool make_swapchain(UiGpu *g, uint32_t pw, uint32_t ph) {
    bool is_dcomp = g->surf.kind == UI_WIN_SURFACE_DCOMP;
    DXGI_SWAP_CHAIN_DESC1 scd = {
        .Width = pw, .Height = ph, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = { .Count = 1u },
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = SWAPCHAIN_BUFFERS,
        .Scaling = DXGI_SCALING_STRETCH, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
        .AlphaMode = is_dcomp ? DXGI_ALPHA_MODE_PREMULTIPLIED : DXGI_ALPHA_MODE_IGNORE,
        .Flags = (UINT)DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT,
    };
    g->swapchain_waitable = true;
    IDXGISwapChain1 *sc = NULL;
    if (FAILED(create_swapchain_with_flags(g, &scd, &sc)) || !sc) {
        scd.Flags = 0u;
        g->swapchain_waitable = false;
        if (FAILED(create_swapchain_with_flags(g, &scd, &sc)) || !sc) return false;
    }
    HRESULT hr = IDXGISwapChain1_QueryInterface(sc, &IID_IDXGISwapChain2, (void **)&g->swapchain);
    COM_RELEASE(sc);
    if (FAILED(hr) || !g->swapchain) { g->swapchain = NULL; return false; }
    g->frame_latency_ready = false;
    if (g->swapchain_waitable && SUCCEEDED(IDXGISwapChain2_SetMaximumFrameLatency(g->swapchain, SWAPCHAIN_MAX_LATENCY))) {
        HANDLE h = IDXGISwapChain2_GetFrameLatencyWaitableObject(g->swapchain);
        if (h && h != INVALID_HANDLE_VALUE) g->frame_waitable = h;
    }
    g->swapchain_gen++;
    g->unseen = true;
    return true;
}

static bool configure_targets(UiGpu *g) {
    uint32_t pw = (uint32_t)lroundf((float)g->width_pt * g->scale);
    uint32_t ph = (uint32_t)lroundf((float)g->height_pt * g->scale);
    if (pw == 0u) pw = 1u;
    if (ph == 0u) ph = 1u;
    if (pw > MAX_IMAGE_DIM) pw = MAX_IMAGE_DIM;
    if (ph > MAX_IMAGE_DIM) ph = MAX_IMAGE_DIM;
    if (!g->shared || !g->shared->device) return false;
    bool is_dcomp = g->surf.kind == UI_WIN_SURFACE_DCOMP;
    bool ready = g->headless ? g->target_tex != NULL : (g->swapchain && g->back_rtv && (!is_dcomp || g->target_tex));
    if (ready && g->px_w == pw && g->px_h == ph) return true;

    drop_targets(g);
    g->px_w = 0u;
    g->px_h = 0u;
    if (g->headless) {
        if (!ensure_offscreen_target(g, pw, ph)) return false;
        g->px_w = pw;
        g->px_h = ph;
        return true;
    }
    // After resting, a swap chain of its own: the window goes on showing the old one until the new
    // one has its first frame (see sync_dcomp_swapchain).
    if (g->resting && is_dcomp) release_swapchain(g);
    if (!g->swapchain) {
        if (!make_swapchain(g, pw, ph)) return false;
    } else if (FAILED(IDXGISwapChain2_ResizeBuffers(g->swapchain, SWAPCHAIN_BUFFERS, pw, ph, DXGI_FORMAT_B8G8R8A8_UNORM, swapchain_flags(g)))) {
        return false;
    }
    if (!take_back_buffer(g)) return false;
    if (is_dcomp && !ensure_offscreen_target(g, pw, ph)) {
        COM_RELEASE(g->back_rtv);
        return false;
    }
    g->px_w = pw;
    g->px_h = ph;
    return true;
}

// -----------------------------------------------------------------------------
// Making, resting and losing it
// -----------------------------------------------------------------------------
static void release_tex_slot(TexSlot *t) {
    COM_RELEASE(t->srv);
    COM_RELEASE(t->tex);
    t->format = DXGI_FORMAT_UNKNOWN;
}

static bool upload_and_bind_slot(UiGpu *g, TexSlot *t, const uint8_t *px, uint32_t w, uint32_t h, uint32_t row, DXGI_FORMAT format) {
    if (!t->tex || t->w != w || t->h != h || t->format != format) {
        ID3D11Texture2D *tex = NULL;
        ID3D11ShaderResourceView *srv = NULL;
        if (!make_texture(g->shared->device, w, h, format, format, D3D11_BIND_SHADER_RESOURCE, &tex, &srv)) return false;
        release_tex_slot(t);
        t->tex = tex;
        t->srv = srv;
        t->w = w;
        t->h = h;
        t->format = format;
    }
    ID3D11DeviceContext_UpdateSubresource(ctx_of(g), (ID3D11Resource *)t->tex, 0u, NULL, px, row, 0u);
    return true;
}

static bool create_gpu_objects(UiGpu *g) {
    ID3D11Device *d = g->shared->device;
    if (!make_texture(d, UI_ATLAS_DIM, UI_ATLAS_DIM, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE, &g->atlas_tex, &g->atlas_srv)) return false;
    ui_text_mark_all_dirty(g->text);
    return configure_targets(g);
}

static void release_gpu_objects(UiGpu *g) {
    drop_targets(g);
    release_swapchain(g);
    g->px_w = 0u;
    g->px_h = 0u;
    for (uint32_t i = 0u; i < UI_ROWS_COUNT; i++) {
        COM_RELEASE(g->rows[i].srv);
        COM_RELEASE(g->rows[i].buf);
        g->rows[i].cap = 0u;
    }
    COM_RELEASE(g->atlas_ct_srv);
    COM_RELEASE(g->atlas_ct_tex);
    COM_RELEASE(g->atlas_srv);
    COM_RELEASE(g->atlas_tex);
    for (uint32_t i = 0u; i < MAX_IMAGES; i++) release_tex_slot(&g->images[i]);
    for (uint32_t i = 0u; i < UI_MAX_EXTERNAL; i++) release_tex_slot(&g->externals[i]);
    if (g->shared && g->shared->ctx) ID3D11DeviceContext_Flush(g->shared->ctx);
}

static bool ensure_ct_atlas_gpu(UiGpu *g) {
    return g->atlas_ct_tex || make_texture(
        g->shared->device, UI_ATLAS_DIM, UI_ATLAS_DIM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM,
        D3D11_BIND_SHADER_RESOURCE, &g->atlas_ct_tex, &g->atlas_ct_srv);
}

UiGpu *ui_gpu_create(const UiWinSurface *surf, uint32_t width_pt, uint32_t height_pt, float scale) {
    UiGpu *g = calloc(1, sizeof(UiGpu));
    if (!g) return NULL;
    if (surf) g->surf = *surf;
    ui_gpu_refresh_cleartype();
    g->headless = (!surf || surf->kind == UI_WIN_SURFACE_HEADLESS);
    g->theme_light = g->surf.theme_light;
    g->width_pt = width_pt > 0u ? width_pt : 1u;
    g->height_pt = height_pt > 0u ? height_pt : 1u;
    g->scale = (isfinite(scale) && scale >= 0.5f) ? scale : 1.0f;
    g->quads  = ui_room(MAX_QUADS * sizeof(QuadInst));
    g->tris   = calloc(INITIAL_TRIS, sizeof(TriInst));
    if (g->tris) g->tris_cap = INITIAL_TRIS;
    g->tri_max_bytes = MAX_TRI_INST_BYTES;
    g->glyphs = ui_room(MAX_GLYPHS * sizeof(GlyphInst));
    g->clips  = ui_room(MAX_CLIPS * sizeof(ClipRect));
    g->imgs   = calloc(INITIAL_IMAGE_INSTS, sizeof(ImageInst));
    if (g->imgs) g->imgs_cap = INITIAL_IMAGE_INSTS;
    g->image_max_bytes = MAX_IMAGE_INST_BYTES;
    g->text   = ui_text_create(g->scale);
    g->shared = shared_acquire(g->surf.prefer_warp);
    if (!g->quads || !g->tris || !g->glyphs || !g->clips || !g->imgs || !g->text || !g->shared || !create_gpu_objects(g)) {
        ui_gpu_destroy(g);
        return NULL;
    }
    return g;
}

void ui_gpu_destroy(UiGpu *g) {
    if (!g) return;
    release_gpu_objects(g);
    shared_release(g->shared);
    for (uint32_t i = 0u; i < MAX_IMAGES; i++) free(g->images[i].shadow);
    if (g->text) ui_text_destroy(g->text);
    free(g->ct_quads);
    ui_room_free(g->strokes);
    free(g->imgs);
    ui_room_free(g->clips);
    ui_room_free(g->glyphs);
    free(g->tris);
    ui_room_free(g->quads);
    free(g);
}

void ui_gpu_set_theme(UiGpu *g, bool light) {
    if (!g) return;
    g->theme_light = light;
    g->surf.theme_light = light;
}

bool ui_gpu_resize(UiGpu *g, uint32_t width_pt, uint32_t height_pt, float scale) {
    if (!g) return false;
    g->width_pt = width_pt > 0u ? width_pt : 1u;
    g->height_pt = height_pt > 0u ? height_pt : 1u;
    if (isfinite(scale) && scale >= 0.5f) {
        g->scale = scale;
        ui_text_set_scale(g->text, scale);
    }
    if (g->device_lost) return false;
    if (g->resting) return true;
    return configure_targets(g);
}

static void note_recover_failed(UiGpu *g) {
    uint64_t next = g->recover_backoff_us == 0uLL ? RECOVER_BACKOFF_MIN_US : g->recover_backoff_us * 2uLL;
    if (next > RECOVER_BACKOFF_MAX_US) next = RECOVER_BACKOFF_MAX_US;
    g->recover_backoff_us = next;
    g->next_recover_us = now_us() + next;
    g->healthy_presents = 0u;
}

bool ui_gpu_recover_device_removed(UiGpu *g) {
    if (!g) return false;
    g->device_removed_count++;
    g->device_lost = true;
    release_gpu_objects(g);
    shared_release(g->shared);
    g->shared = shared_acquire(g->surf.prefer_warp);
    g->resting = false;
    if (!g->shared || !create_gpu_objects(g)) {
        note_recover_failed(g);
        return false;
    }
    for (uint32_t i = 0u; i < MAX_IMAGES; i++) {
        TexSlot *t = &g->images[i];
        if (t->shadow && t->w && t->h && !upload_and_bind_slot(g, t, t->shadow, t->w, t->h, t->w * 4u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
            note_recover_failed(g);
            return false;
        }
    }
    // The pause between tries stays armed until a few frames came through.
    g->device_lost = false;
    g->next_recover_us = 0uLL;
    g->healthy_presents = 0u;
    return true;
}

static bool check_device_ok(UiGpu *g) {
    if (!g) return false;
    if (!g->device_lost && g->shared && device_alive(g->shared->device)) return true;
    if (g->next_recover_us != 0uLL && now_us() < g->next_recover_us) return false;
    return ui_gpu_recover_device_removed(g);
}

// Lets go of everything that is as large as the window. `rgba` is what the window shows until its
// next frame, premultiplied, 0..1. False when there was nothing to let go of.
bool ui_gpu_rest(UiGpu *g, const float rgba[4]) {
    if (!g || g->headless || g->device_lost || !g->swapchain || g->surf.kind != UI_WIN_SURFACE_DCOMP) return false;
    if (!check_device_ok(g)) return false;
    drop_targets(g);
    g->px_w = 0u;
    g->px_h = 0u;
    // A new swap chain: Windows keeps the last picture of a hidden window as long as its old one.
    release_swapchain(g);
    if (!make_swapchain(g, 1u, 1u) || !take_back_buffer(g)) return false;
    ID3D11DeviceContext_ClearRenderTargetView(ctx_of(g), g->back_rtv, rgba);
    bool ok = SUCCEEDED(IDXGISwapChain2_Present(g->swapchain, 0u, 0u));
    g->unseen = !ok;
    COM_RELEASE(g->back_rtv);
    g->frame_latency_ready = false;
    for (uint32_t i = 0u; i < UI_ROWS_COUNT; i++) {
        COM_RELEASE(g->rows[i].srv);
        COM_RELEASE(g->rows[i].buf);
        g->rows[i].cap = 0u;
    }
    (void)wait_gpu_idle(g);
    g->resting = ok;
    return ok;
}

// Gives back the memory of the drawing lists and the letters, for a window that shows nothing for
// now. The next frame takes it again.
void ui_gpu_sleep(UiGpu *g) {
    if (!g || g->asleep) return;
    g->last_frame.valid = false;
    ui_room_rest(g->quads, MAX_QUADS * sizeof(QuadInst));
    ui_room_rest(g->glyphs, MAX_GLYPHS * sizeof(GlyphInst));
    ui_room_rest(g->clips, MAX_CLIPS * sizeof(ClipRect));
    ui_room_rest(g->strokes, MAX_STROKES * sizeof(StrokeInst));
    ui_text_rest(g->text);
    // The driver keeps a copy of each texture in ordinary memory. The letters are drawn anew anyway.
    COM_RELEASE(g->atlas_ct_srv);
    COM_RELEASE(g->atlas_ct_tex);
    COM_RELEASE(g->atlas_srv);
    COM_RELEASE(g->atlas_tex);
    for (uint32_t i = 0u; i < UI_MAX_EXTERNAL; i++) release_tex_slot(&g->externals[i]);
    g->asleep = true;
}

static bool wake(UiGpu *g) {
    if (!g->asleep) return true;
    if (!g->atlas_tex && !make_texture(g->shared->device, UI_ATLAS_DIM, UI_ATLAS_DIM, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE, &g->atlas_tex, &g->atlas_srv)) return false;
    if (!ui_room_wake(g->quads, MAX_QUADS * sizeof(QuadInst)) || !ui_room_wake(g->glyphs, MAX_GLYPHS * sizeof(GlyphInst))
        || !ui_room_wake(g->clips, MAX_CLIPS * sizeof(ClipRect)) || !ui_room_wake(g->strokes, MAX_STROKES * sizeof(StrokeInst))) return false;
    g->asleep = false;
    return true;
}

bool ui_gpu_resting(const UiGpu *g) { return g && g->resting; }

// Blood Widow: what this window draws off screen is a picture with clear parts from now on (the
// magnifier that rides on the pointer), not one on the theme's background.
void ui_gpu_see_through(UiGpu *g) {
    if (!g) return;
    g->see_through = true;
    g->target_fresh = false;
}
bool ui_gpu_unseen(const UiGpu *g) { return g && g->unseen; }

// Waits for the frame that was just handed over: Windows shows it from its next refresh on.
bool ui_gpu_finish(UiGpu *g) { return g && wait_gpu_idle(g); }

typedef struct UiInstSpec {
    uint32_t    initial;
    uint32_t    stride;
    uint64_t    max_bytes;
    const char *label;
} UiInstSpec;

static UiInstSpec tri_inst_spec(const UiGpu *g) {
    return (UiInstSpec){
        .initial = INITIAL_TRIS,
        .stride = (uint32_t)sizeof(TriInst),
        .max_bytes = g->tri_max_bytes,
        .label = "triangles",
    };
}

static UiInstSpec image_inst_spec(const UiGpu *g) {
    return (UiInstSpec){
        .initial = INITIAL_IMAGE_INSTS,
        .stride = (uint32_t)sizeof(ImageInst),
        .max_bytes = g->image_max_bytes,
        .label = "images",
    };
}

static uint32_t next_inst_cap(
    uint32_t cur, uint32_t need, uint32_t initial, uint32_t stride, uint64_t max_bytes
) {
    if (need <= cur || stride == 0u) return cur;
    uint64_t bound = max_bytes < (uint64_t)SIZE_MAX ? max_bytes : (uint64_t)SIZE_MAX;
    uint64_t limit = bound / (uint64_t)stride;
    if (limit > UINT32_MAX) limit = UINT32_MAX;
    if (cur >= limit) return cur;
    uint64_t next = cur > 0u ? (uint64_t)cur : (uint64_t)initial;
    if (next == 0u) return cur;
    while (next < (uint64_t)need && next < limit) next *= 2uLL;
    if (next > limit) next = limit;
    return (uint32_t)next;
}

static void report_inst_short(bool *reported, const char *label, uint32_t cap, uint32_t need) {
    if (*reported) return;
    *reported = true;
    fprintf(
        stderr,
        "ui d3d11: a frame is too large to draw all %s: room for %u of %u\n",
        label, cap, need
    );
}

static void *reserve_inst_scratch(
    void *items, uint32_t *cap, uint32_t need, const UiInstSpec *spec
) {
    uint32_t next = next_inst_cap(*cap, need, spec->initial, spec->stride, spec->max_bytes);
    if (next <= *cap) return items;
    void *grown = calloc((size_t)next, (size_t)spec->stride);
    if (!grown) return items;
    free(items);
    *cap = next;
    return grown;
}

static uint32_t clamp_layer_counts(uint32_t cap, uint32_t *base_n, uint32_t *ov_n) {
    if (*base_n > cap) {
        *base_n = cap;
        *ov_n = 0u;
    } else {
        *ov_n = cap - *base_n;
    }
    return *base_n + *ov_n;
}

static inline bool glyph_ct_get(const uint32_t *bits, uint32_t i) {
    return (bits[i >> 5u] & (1u << (i & 31u))) != 0u;
}

static inline void glyph_ct_clear(uint32_t *bits, uint32_t i) {
    bits[i >> 5u] &= ~(1u << (i & 31u));
}

static const TexSlot *lookup_image_slot(const UiGpu *g, uint32_t raw) {
    if ((raw & UI_IMAGE_EXTERNAL) != 0u) {
        uint32_t es = raw & ~UI_IMAGE_EXTERNAL;
        if (es >= 1u && es <= UI_MAX_EXTERNAL && g->externals[es - 1u].tex) {
            return &g->externals[es - 1u];
        }
        return NULL;
    }
    if (raw >= 1u && raw <= MAX_IMAGES && g->images[raw - 1u].tex) {
        return &g->images[raw - 1u];
    }
    return NULL;
}

// -----------------------------------------------------------------------------
// Drawing: six corners per instance
// -----------------------------------------------------------------------------
static void use_pipe(UiGpu *g, uint32_t which) {
    const UiPipe *p = &g->shared->pipe[which];
    // If one cannot be made, the card is gone; the frame after this one notices.
    (void)make_pipe(g->shared, which);
    ID3D11DeviceContext *c = ctx_of(g);
    ID3D11DeviceContext_VSSetShader(c, p->vs, NULL, 0u);
    ID3D11DeviceContext_PSSetShader(c, p->ps, NULL, 0u);
    ID3D11DeviceContext_OMSetBlendState(c, g->shared->mix[p->mix], NULL, 0xFFFFFFFFu);
}

static void draw_run(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt, uint32_t img_flags, uint32_t pad) {
    uint32_t v[4] = { first, clip_cnt, img_flags, pad };
    put_constants(g, g->shared->draw_cb, v);
    ID3D11DeviceContext_DrawInstanced(ctx_of(g), 6u, count, 0u, 0u);
}

static void draw_quads(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    uint32_t i = first, end = first + count;
    while (i < end) {
        bool is_vib = (g->quads[i].kind == 1u);
        uint32_t j = i + 1u;
        while (j < end && (g->quads[j].kind == 1u) == is_vib) j++;
        use_pipe(g, is_vib ? UI_PIPE_VIBRANCY : UI_PIPE_QUAD);
        draw_run(g, i, j - i, clip_cnt, 0u, 0u);
        i = j;
    }
}

static void draw_simple(UiGpu *g, uint32_t pipe, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    if (count == 0u) return;
    use_pipe(g, pipe);
    draw_run(g, first, count, clip_cnt, 0u, 0u);
}

static void draw_glyphs(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt, bool use_ct, uint32_t ct_params) {
    if (!use_ct) {
        draw_simple(g, UI_PIPE_GLYPH, first, count, clip_cnt);
        return;
    }
    uint32_t i = first, end = first + count;
    while (i < end) {
        bool is_ct = glyph_ct_get(g->glyph_ct_bits, i);
        uint32_t j = i + 1u;
        while (j < end && glyph_ct_get(g->glyph_ct_bits, j) == is_ct) j++;
        use_pipe(g, is_ct ? UI_PIPE_GLYPH_CT : UI_PIPE_GLYPH);
        draw_run(g, i, j - i, clip_cnt, 0u, is_ct ? ct_params : 0u);
        i = j;
    }
}

static void draw_images(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    if (count == 0u) return;
    use_pipe(g, UI_PIPE_IMAGE);
    uint32_t i = first, end = first + count;
    while (i < end) {
        uint32_t raw = g->imgs[i].image;
        uint32_t j = i + 1u;
        while (j < end && g->imgs[j].image == raw) j++;
        const TexSlot *t = lookup_image_slot(g, raw);
        if (t) {
            ID3D11DeviceContext_PSSetShaderResources(ctx_of(g), 7u, 1u, &t->srv);
            draw_run(g, i, j - i, clip_cnt, 0u, 0u);
        }
        i = j;
    }
}

// Whether strokes[0..sn) can upload directly without partitioning: base before overlay, every clip
// slot valid, no overlay stroke cut off past cap, and non-decreasing draw bands within each layer.
static bool strokes_direct_banded(
    const StrokeInst *strokes, uint32_t sn, uint64_t stroke_count, uint32_t cap, uint32_t fb_cn,
    uint32_t *out_base, uint32_t *out_base_max_band, uint32_t base_mask[UI_BAND_MASK_WORDS],
    uint32_t *out_ov_max_band, uint32_t ov_mask[UI_BAND_MASK_WORDS]
) {
    uint32_t bm[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t om[UI_BAND_MASK_WORDS] = { 0 };
    bool seen_ov = false;
    uint32_t base = 0u, base_max = 0u, ov_max = 0u, prev_b = 0u;
    for (uint32_t i = 0u; i < sn; i++) {
        if (!clip_ok(strokes[i].meta[0], fb_cn)) return false;
        uint32_t b = ui_stroke_band(&strokes[i]);
        if ((strokes[i].meta[2] & UI_STROKE_OVERLAY) != 0u) {
            if (!seen_ov) {
                seen_ov = true;
                prev_b = 0u;
            }
            if (b < prev_b) return false;
            prev_b = b;
            if (b > ov_max) ov_max = b;
            ui_band_mask_set(om, b);
        } else if (seen_ov) {
            return false;
        } else {
            if (b < prev_b) return false;
            prev_b = b;
            if (b > base_max) base_max = b;
            ui_band_mask_set(bm, b);
            base++;
        }
    }
    if (seen_ov && stroke_count > cap) return false;
    memcpy(base_mask, bm, sizeof(bm));
    memcpy(ov_mask, om, sizeof(om));
    *out_base = base;
    *out_base_max_band = base_max;
    *out_ov_max_band = ov_max;
    return true;
}

static uint32_t collect_stroke_bands(
    const StrokeInst *s_src, uint32_t first, uint32_t count,
    uint32_t max_band, UiGlyphBand *out_bands
) {
    if (!s_src || count == 0u || max_band == 0u) return 0u;
    uint32_t si = first, se = first + count, bn = 0u;
    while (si < se && bn <= UI_MAX_DRAW_BAND) {
        uint32_t b = ui_stroke_band(&s_src[si]);
        uint32_t s_end = ui_stroke_band_end(s_src, si, se, b);
        out_bands[bn++] = (UiGlyphBand){ .band = b, .first = si, .count = s_end - si };
        si = s_end;
    }
    return bn;
}

static uint32_t shape_layer_glyphs(
    UiText *text,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay, uint32_t max_band, const uint32_t run_mask[UI_BAND_MASK_WORDS],
    GlyphInst *glyphs, uint32_t start,
    ClipRect *clips, uint32_t *clip_count, uint32_t fb_cn,
    UiGlyphBand *out_bands, uint32_t *out_band_n
) {
    *out_band_n = 0u;
    if (max_band == 0u) {
        return ui_text_shape(
            text, runs, run_count, text_bytes, text_len, overlay,
            glyphs, start, MAX_GLYPHS, clips, clip_count, MAX_CLIPS, fb_cn
        );
    }
    uint32_t cur = start;
    uint32_t bn = 0u;
    for (uint32_t b = ui_band_mask_next(run_mask, 0u); b <= max_band; b = ui_band_mask_next(run_mask, b + 1u)) {
        if (cur >= MAX_GLYPHS) break;
        uint32_t n = ui_text_shape_band(
            text, runs, run_count, text_bytes, text_len, overlay, b,
            glyphs, cur, MAX_GLYPHS, clips, clip_count, MAX_CLIPS, fb_cn
        );
        if (n > 0u) {
            out_bands[bn++] = (UiGlyphBand){ .band = b, .first = cur, .count = n };
            cur += n;
        }
    }
    *out_band_n = bn;
    return cur - start;
}

static void draw_layer(
    UiGpu *g,
    uint32_t max_band, const uint32_t mask[UI_BAND_MASK_WORDS],
    uint32_t q_first, uint32_t q_count,
    uint32_t t_first, uint32_t t_count,
    uint32_t i_first, uint32_t i_count,
    uint32_t s_first, uint32_t s_count,
    const UiGlyphBand *s_bands, uint32_t s_band_n,
    uint32_t ig_first, uint32_t ig_count,
    const UiGlyphBand *ig_bands, uint32_t ig_band_n,
    uint32_t g_first, uint32_t g_count,
    const UiGlyphBand *g_bands, uint32_t g_band_n,
    uint32_t clip_cnt, bool use_ct, uint32_t ct_params
) {
    if (max_band == 0u) {
        draw_quads(g, q_first, q_count, clip_cnt);
        draw_simple(g, UI_PIPE_TRI, t_first, t_count, clip_cnt);
        draw_images(g, i_first, i_count, clip_cnt);
        draw_simple(g, UI_PIPE_STROKE, s_first, s_count, clip_cnt);
        draw_simple(g, UI_PIPE_GLYPH, ig_first, ig_count, clip_cnt);
        draw_glyphs(g, g_first, g_count, clip_cnt, use_ct, ct_params);
        return;
    }
    uint32_t qi = q_first, qe = q_first + q_count;
    uint32_t ti = t_first, te = t_first + t_count;
    uint32_t ii = i_first, ie = i_first + i_count;
    uint32_t si = 0u, igi = 0u, gi = 0u;
    for (uint32_t b = ui_band_mask_next(mask, 0u); b <= max_band; b = ui_band_mask_next(mask, b + 1u)) {
        if (qi < qe && ui_draw_band(g->quads[qi].flags) == b) {
            uint32_t q_end = ui_quad_band_end(g->quads, qi, qe, b);
            draw_quads(g, qi, q_end - qi, clip_cnt);
            qi = q_end;
        }
        if (ti < te && ui_tri_band(&g->tris[ti]) == b) {
            uint32_t t_end = ui_tri_band_end(g->tris, ti, te, b);
            draw_simple(g, UI_PIPE_TRI, ti, t_end - ti, clip_cnt);
            ti = t_end;
        }
        if (ii < ie && ui_draw_band(g->imgs[ii].flags) == b) {
            uint32_t i_end = ui_image_band_end(g->imgs, ii, ie, b);
            draw_images(g, ii, i_end - ii, clip_cnt);
            ii = i_end;
        }
        if (si < s_band_n && s_bands[si].band == b) {
            draw_simple(g, UI_PIPE_STROKE, s_bands[si].first, s_bands[si].count, clip_cnt);
            si++;
        }
        if (igi < ig_band_n && ig_bands[igi].band == b) {
            draw_simple(g, UI_PIPE_GLYPH, ig_bands[igi].first, ig_bands[igi].count, clip_cnt);
            igi++;
        }
        if (gi < g_band_n && g_bands[gi].band == b) {
            draw_glyphs(g, g_bands[gi].first, g_bands[gi].count, clip_cnt, use_ct, ct_params);
            gi++;
        }
    }
}

static void encode_scene_pass(UiGpu *g, ID3D11RenderTargetView *rtv, const UiLastFrame *f) {
    ID3D11DeviceContext *c = ctx_of(g);
    UiWinShared *s = g->shared;
    float clear_rgba[4];
    fill_target_clear_rgba(g, f->theme_light, clear_rgba);
    // The target may still be bound for reading from the last frame.
    ID3D11ShaderResourceView *none[1] = { NULL };
    ID3D11DeviceContext_PSSetShaderResources(c, 7u, 1u, none);
    ID3D11DeviceContext_OMSetRenderTargets(c, 1u, &rtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(c, rtv, clear_rgba);

    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)g->px_w, (float)g->px_h, 0.0f, 1.0f };
    ID3D11DeviceContext_RSSetViewports(c, 1u, &vp);
    ID3D11DeviceContext_RSSetState(c, s->raster);
    ID3D11DeviceContext_IASetInputLayout(c, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11Buffer *cbs[2] = { s->frame_cb, s->draw_cb };
    ID3D11DeviceContext_VSSetConstantBuffers(c, 0u, 2u, cbs);
    ID3D11DeviceContext_PSSetConstantBuffers(c, 0u, 2u, cbs);
    ID3D11ShaderResourceView *views[9] = { NULL };
    for (uint32_t i = 0u; i < UI_ROWS_COUNT; i++) views[i] = g->rows[i].srv;
    views[6] = g->atlas_srv;
    views[8] = g->atlas_ct_srv;
    ID3D11DeviceContext_VSSetShaderResources(c, 0u, UI_ROWS_COUNT, views);
    ID3D11DeviceContext_PSSetShaderResources(c, 0u, 9u, views);
    ID3D11DeviceContext_PSSetSamplers(c, 0u, 2u, s->sampler);
    bool use_ct = f->ct_ready && g->atlas_ct_tex != NULL;

    // Base layer, then modal overlay layer: quads -> tris -> images -> strokes -> glyphs per band.
    draw_layer(
        g, f->base_max_band, f->base_mask,
        0u, f->base_q, 0u, f->base_t, 0u, f->base_i,
        0u, f->base_s, f->base_s_bands, f->base_s_band_n,
        f->base_g + f->ov_g, f->base_ig, f->base_ig_bands, f->base_ig_band_n,
        0u, f->base_g, f->base_g_bands, f->base_g_band_n, f->clip_cnt,
        use_ct, f->ct_params
    );
    draw_layer(
        g, f->ov_max_band, f->ov_mask,
        f->base_q, f->ov_q, f->base_t, f->ov_t, f->base_i, f->ov_i,
        f->base_s, f->ov_s, f->ov_s_bands, f->ov_s_band_n,
        f->base_g + f->ov_g + f->base_ig, f->ov_ig, f->ov_ig_bands, f->ov_ig_band_n,
        f->base_g, f->ov_g, f->ov_g_bands, f->ov_g_band_n, f->clip_cnt,
        use_ct, f->ct_params
    );
}

// -----------------------------------------------------------------------------
// CPU opaque-quad containment gate for ClearType dual-source blending
// -----------------------------------------------------------------------------
// 254.5 / 255.0 = 0.99804: guarantees 8-bit UNORM dst.a == 255 so dcomp_fs takes its
// bit-exact p.a >= 1.0 pass-through branch (254/255 = 0.99608 stays grayscale on DComp).
#define UI_CT_OPAQUE_ALPHA  0.9985f
// Ignore hairline/tiny opaque quads (< 4 pt) so dividers do not bloat ct_quads; never skip occluders.
#define UI_CT_MIN_OPAQUE_PT 4.0f
// Hard per-frame UiCtQuad probe budget; once exhausted, remaining glyphs fail closed to grayscale.
#define UI_CT_MAX_PROBES    262144u

static inline void unpack_f16x4_cpu(const blood_f16x4 *v, float out[4]) {
    uint16_t b[4];
    memcpy(b, v, sizeof(b));
    out[0] = ui_f16_bits_to_f32(b[0]);
    out[1] = ui_f16_bits_to_f32(b[1]);
    out[2] = ui_f16_bits_to_f32(b[2]);
    out[3] = ui_f16_bits_to_f32(b[3]);
}

static inline void unpack_f16x2_cpu(const blood_f16x2 *v, float out[2]) {
    uint16_t b[2];
    memcpy(b, v, sizeof(b));
    out[0] = ui_f16_bits_to_f32(b[0]);
    out[1] = ui_f16_bits_to_f32(b[1]);
}

static bool has_any_opaque_quad(const QuadInst *qs, uint32_t qn) {
    for (uint32_t i = 0u; i < qn; i++) {
        const QuadInst *q = &qs[i];
        if (q->kind != 0u) continue;
        if (!(q->rect[2] >= UI_CT_MIN_OPAQUE_PT && q->rect[3] >= UI_CT_MIN_OPAQUE_PT)) continue;
        uint16_t fb[4];
        memcpy(fb, &q->fill, sizeof(fb));
        float fa = ui_f16_bits_to_f32(fb[3]);
        if (isfinite(fa) && fa >= UI_CT_OPAQUE_ALPHA) return true;
    }
    return false;
}

static bool build_ct_quads(UiGpu *g, uint32_t qn, uint32_t fb_cn, bool bg_opaque, uint32_t *out_n) {
    *out_n = 0u;
    uint32_t n = 0u;
    bool seen_occluder = false;
    for (uint32_t i = 0u; i < qn; i++) {
        const QuadInst *q = &g->quads[i];
        float rx = q->rect[0], ry = q->rect[1], rw = q->rect[2], rh = q->rect[3];
        if (!isfinite(rx) || !isfinite(ry) || !isfinite(rw) || !isfinite(rh)) continue;

        bool is_opaque = false;
        if (q->kind == 0u) {
            // On opaque-cleared surfaces, opaque quads before the first kind != 0 occluder are
            // redundant (zero-occluder frames produce cq_n == 0 -> O(1) per glyph).
            if (bg_opaque && !seen_occluder) continue;
            if (!(rw >= UI_CT_MIN_OPAQUE_PT && rh >= UI_CT_MIN_OPAQUE_PT)) continue;
            uint16_t fb[4];
            memcpy(fb, &q->fill, sizeof(fb));
            float fa = ui_f16_bits_to_f32(fb[3]);
            // Translucent kind == 0 quads use ONE/INV_SRC_ALPHA and never lower dst.a == 1.0.
            if (!isfinite(fa) || fa < UI_CT_OPAQUE_ALPHA) continue;
            uint16_t bb[4];
            memcpy(bb, &q->border, sizeof(bb));
            float bw = ui_f16_bits_to_f32(bb[0]);
            if (bw > 0.01f) {
                uint16_t ib[4];
                memcpy(ib, &q->second_ink, sizeof(ib));
                float ia = ui_f16_bits_to_f32(ib[3]);
                if (!isfinite(ia) || ia < 0.0f) continue;
            }
            is_opaque = true;
        } else if (rw < 0.0f || rh < 0.0f) {
            continue;
        }

        bool has_clip = false;
        float cx0 = 0.0f, cy0 = 0.0f, cx1 = 0.0f, cy1 = 0.0f;
        float cr[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        if ((q->flags & UI_FLAG_CLIP_INDEX) != 0u) {
            uint32_t cslot = q->flags >> 16u;
            if (cslot >= fb_cn) continue; // Discarded by quad_fs.
            const ClipRect *c = &g->clips[cslot];
            if (c->rect[0] != 0.0f || c->rect[1] != 0.0f || c->rect[2] != 0.0f || c->rect[3] != 0.0f) {
                if (!isfinite(c->rect[0]) || !isfinite(c->rect[1]) ||
                    !(c->rect[2] > 0.0f && c->rect[3] > 0.0f && c->rect[2] < 1e9f && c->rect[3] < 1e9f)) {
                    continue;
                }
                cx0 = c->rect[0]; cy0 = c->rect[1];
                cx1 = cx0 + c->rect[2]; cy1 = cy0 + c->rect[3];
                for (uint32_t k = 0u; k < 4u; k++) {
                    float rv = c->radii[k];
                    cr[k] = (rv > 0.01f && rv < 1e9f) ? rv : 0.0f;
                }
                has_clip = true;
            }
        } else if (q->clip[0] != 0.0f || q->clip[1] != 0.0f || q->clip[2] != 0.0f || q->clip[3] != 0.0f) {
            // Match shaders.hlsl clipped(): only non-positive/NaN extents discard unconditionally;
            // non-finite origins or >= 1e9 extents still draw, so keep occluders unclipped.
            if (!(q->clip[2] > 0.0f && q->clip[3] > 0.0f)) continue;
            bool finite_box = isfinite(q->clip[0]) && isfinite(q->clip[1])
                           && q->clip[2] < 1e9f && q->clip[3] < 1e9f
                           && isfinite(q->clip[0] + q->clip[2]) && isfinite(q->clip[1] + q->clip[3]);
            if (finite_box) {
                cx0 = q->clip[0]; cy0 = q->clip[1];
                cx1 = cx0 + q->clip[2]; cy1 = cy0 + q->clip[3];
                has_clip = true;
            } else if (is_opaque) {
                continue;
            }
        }

        UiCtQuad rec;
        memset(&rec, 0, sizeof(rec));
        rec.q_idx = i;
        rec.opaque = is_opaque;
        rec.has_clip = has_clip;
        if (is_opaque) {
            float r4[4];
            unpack_f16x4_cpu(&q->radii, r4);
            if (!isfinite(r4[0]) || !isfinite(r4[1]) || !isfinite(r4[2]) || !isfinite(r4[3])) continue;
            float min_half = 0.5f * fminf(rw, rh);
            for (uint32_t k = 0u; k < 4u; k++) {
                float rv = r4[k] > 0.0f ? r4[k] : 0.0f;
                rec.r[k] = rv < min_half ? rv : min_half;
            }
            rec.x0 = rx; rec.y0 = ry; rec.x1 = rx + rw; rec.y1 = ry + rh;
            if (has_clip) {
                rec.cx0 = cx0; rec.cy0 = cy0; rec.cx1 = cx1; rec.cy1 = cy1;
                memcpy(rec.cr, cr, sizeof(cr));
                if (rec.x1 <= cx0 || rec.x0 >= cx1 || rec.y1 <= cy0 || rec.y0 >= cy1) continue;
            }
        } else {
            // Match quad_vs's 1.5 pt AA expansion for kind != 0 quads (vibrancy, glass, glow, gradient, custom).
            float ox0 = rx - 1.5f, oy0 = ry - 1.5f, ox1 = rx + rw + 1.5f, oy1 = ry + rh + 1.5f;
            if (has_clip) {
                ox0 = fmaxf(ox0, cx0); oy0 = fmaxf(oy0, cy0);
                ox1 = fminf(ox1, cx1); oy1 = fminf(oy1, cy1);
            }
            if (!(ox1 > ox0 && oy1 > oy0)) continue;
            rec.x0 = ox0; rec.y0 = oy0; rec.x1 = ox1; rec.y1 = oy1;
        }

        if (n >= g->ct_quads_cap) {
            uint32_t next = g->ct_quads_cap ? (g->ct_quads_cap * 2u) : 64u;
            if (next > MAX_QUADS) next = MAX_QUADS;
            if (next <= n) return false;
            UiCtQuad *buf = realloc(g->ct_quads, (size_t)next * sizeof(UiCtQuad));
            if (!buf) return false;
            g->ct_quads = buf;
            g->ct_quads_cap = next;
        }
        if (!is_opaque) seen_occluder = true;
        g->ct_quads[n++] = rec;
    }
    *out_n = n;
    return true;
}

static inline bool corner_inside_arc(float dx, float dy, float r, float pad) {
    float ir = r - pad;
    if (ir <= 0.0f) return false;
    return dx * dx + dy * dy <= ir * ir;
}

// Exact convexity test: an AABB lies inside the full-coverage (fill_cov == 1) interior of a
// rounded rect (and any p >= 2 squircle, which strictly contains the circular arc) iff all four
// of its corners lie inside the inset AABB and each corner's inset circular arc.
static bool rect_inside_rrect(
    float rx0, float ry0, float rx1, float ry1,
    float bx0, float by0, float bx1, float by1,
    const float r[4], float aa_pad
) {
    float max_r = fmaxf(fmaxf(r[0], r[1]), fmaxf(r[2], r[3]));
    float pad = (max_r > 0.01f) ? aa_pad : 0.0f;
    if (!(rx0 >= bx0 + pad && rx1 <= bx1 - pad && ry0 >= by0 + pad && ry1 <= by1 - pad)) {
        return false;
    }
    if (max_r <= 0.01f) return true;
    if (r[0] > 0.01f && rx0 < bx0 + r[0] && ry0 < by0 + r[0] &&
        !corner_inside_arc(bx0 + r[0] - rx0, by0 + r[0] - ry0, r[0], pad)) return false;
    if (r[1] > 0.01f && rx1 > bx1 - r[1] && ry0 < by0 + r[1] &&
        !corner_inside_arc(rx1 - (bx1 - r[1]), by0 + r[1] - ry0, r[1], pad)) return false;
    if (r[2] > 0.01f && rx1 > bx1 - r[2] && ry1 > by1 - r[2] &&
        !corner_inside_arc(rx1 - (bx1 - r[2]), ry1 - (by1 - r[2]), r[2], pad)) return false;
    if (r[3] > 0.01f && rx0 < bx0 + r[3] && ry1 > by1 - r[3] &&
        !corner_inside_arc(bx0 + r[3] - rx0, ry1 - (by1 - r[3]), r[3], pad)) return false;
    return true;
}

static inline bool ct_quad_contains_rect(
    const UiCtQuad *cq, float rx0, float ry0, float rx1, float ry1, float aa_pad
) {
    return rect_inside_rrect(rx0, ry0, rx1, ry1, cq->x0, cq->y0, cq->x1, cq->y1, cq->r, aa_pad) &&
           (!cq->has_clip || rect_inside_rrect(rx0, ry0, rx1, ry1, cq->cx0, cq->cy0, cq->cx1, cq->cy1, cq->cr, aa_pad));
}

static bool rect_is_opaque_backed(
    const UiCtQuad *cqs, uint32_t cq_end, uint32_t last_occ_k,
    float rx0, float ry0, float rx1, float ry1,
    float aa_pad, bool bg_opaque,
    uint32_t *last_hit_k, uint32_t *probes_left, bool *out_none
) {
    if (out_none) *out_none = false;
    if (cq_end == 0u) {
        if (!bg_opaque && out_none) *out_none = true;
        return bg_opaque;
    }
    // O(1) fast path: when no kind != 0 occluder sits above the last containing opaque quad,
    // every quad in (last_hit_k, cq_end) is opaque kind == 0 and cannot reduce dst.a.
    if (*last_hit_k < cq_end && (last_occ_k == UINT32_MAX || *last_hit_k > last_occ_k)) {
        if (*probes_left == 0u) {
            if (out_none) *out_none = true;
            return false;
        }
        (*probes_left)--;
        if (ct_quad_contains_rect(&cqs[*last_hit_k], rx0, ry0, rx1, ry1, aa_pad)) {
            return true;
        }
    }
    // Scan topmost-to-bottommost: an overlapping kind != 0 quad (vibrancy hole, glass, glow,
    // gradient, or custom shader quad) above the opaque backing forces grayscale; an opaque
    // kind == 0 quad fully containing R guarantees dst.a == 1.0 even over earlier holes.
    bool saw_opaque_overlap = false;
    uint32_t k = cq_end;
    while (k > 0u) {
        if (*probes_left == 0u) {
            if (out_none) *out_none = true;
            return false;
        }
        (*probes_left)--;
        const UiCtQuad *cq = &cqs[--k];
        if (!cq->opaque) {
            // Strict < / > treats an inclusive shared clip boundary conservatively as overlapping.
            if (rx1 < cq->x0 || rx0 > cq->x1 || ry1 < cq->y0 || ry0 > cq->y1) continue;
            if (out_none && !saw_opaque_overlap &&
                rx0 >= cq->x0 && rx1 <= cq->x1 && ry0 >= cq->y0 && ry1 <= cq->y1) {
                *out_none = true;
            }
            return false;
        }
        if (rx1 <= cq->x0 || rx0 >= cq->x1 || ry1 <= cq->y0 || ry0 >= cq->y1) continue;
        if (cq->has_clip && (rx1 <= cq->cx0 || rx0 >= cq->cx1 || ry1 <= cq->cy0 || ry0 >= cq->cy1)) continue;
        saw_opaque_overlap = true;
        if (ct_quad_contains_rect(cq, rx0, ry0, rx1, ry1, aa_pad)) {
            *last_hit_k = k;
            return true;
        }
    }
    if (!bg_opaque && !saw_opaque_overlap && out_none) *out_none = true;
    return bg_opaque;
}

static bool classify_glyph_span_ct(
    UiGpu *g, uint32_t first, uint32_t count,
    const UiCtQuad *cqs, uint32_t cq_end, uint32_t last_occ_k,
    uint32_t clip_cnt, float inv_scale, float aa_pad, bool bg_opaque,
    uint32_t *last_hit_k, uint32_t *probes_left
) {
    bool any = false;
    uint32_t last_slot = UINT32_MAX;
    bool last_slot_ok = false, last_slot_none = false, last_slot_has_rect = false, last_slot_empty = false;
    float lcx0 = 0.0f, lcy0 = 0.0f, lcx1 = 0.0f, lcy1 = 0.0f;
    uint32_t end = first + count;
    for (uint32_t i = first; i < end; i++) {
        if (!glyph_ct_get(g->glyph_ct_bits, i)) continue;
        const GlyphInst *gl = &g->glyphs[i];
        float px = gl->pos[0], py = gl->pos[1];
        // Subpixel-shifted (spring-animated) glyphs stay grayscale to avoid bilinear RGB fringing.
        if (!isfinite(px) || !isfinite(py) || px != floorf(px) || py != floorf(py)) {
            glyph_ct_clear(g->glyph_ct_bits, i);
            continue;
        }
        uint32_t slot = gl->clip_ix & 0xFFFFu;
        bool has_clip = false;
        if (slot < clip_cnt) {
            if (slot != last_slot) {
                last_slot = slot;
                last_slot_ok = false;
                last_slot_none = false;
                last_slot_has_rect = false;
                last_slot_empty = false;
                const ClipRect *cr = &g->clips[slot];
                if (cr->rect[0] != 0.0f || cr->rect[1] != 0.0f || cr->rect[2] != 0.0f || cr->rect[3] != 0.0f) {
                    if (isfinite(cr->rect[0]) && isfinite(cr->rect[1]) &&
                        cr->rect[2] > 0.0f && cr->rect[3] > 0.0f &&
                        cr->rect[2] < 1e9f && cr->rect[3] < 1e9f) {
                        last_slot_has_rect = true;
                        lcx0 = cr->rect[0]; lcy0 = cr->rect[1];
                        lcx1 = lcx0 + cr->rect[2]; lcy1 = lcy0 + cr->rect[3];
                        // Per-run fast path: every glyph in a TextRun shares its clip slot.
                        last_slot_ok = rect_is_opaque_backed(
                            cqs, cq_end, last_occ_k, lcx0, lcy0, lcx1, lcy1,
                            aa_pad, bg_opaque, last_hit_k, probes_left, &last_slot_none
                        );
                    } else {
                        last_slot_empty = true;
                    }
                }
            }
            if (last_slot_empty || last_slot_none) {
                glyph_ct_clear(g->glyph_ct_bits, i);
                continue;
            }
            if (last_slot_ok) {
                any = true;
                continue;
            }
            has_clip = last_slot_has_rect;
        }
        float sz[2];
        unpack_f16x2_cpu(&gl->size, sz);
        if (!(sz[0] > 0.0f && sz[1] > 0.0f)) {
            glyph_ct_clear(g->glyph_ct_bits, i);
            continue;
        }
        float rx0 = px * inv_scale, ry0 = py * inv_scale;
        float rx1 = (px + sz[0]) * inv_scale, ry1 = (py + sz[1]) * inv_scale;
        if (has_clip) {
            rx0 = fmaxf(rx0, lcx0); ry0 = fmaxf(ry0, lcy0);
            rx1 = fminf(rx1, lcx1); ry1 = fminf(ry1, lcy1);
        }
        if (!(rx1 > rx0 && ry1 > ry0) ||
            !rect_is_opaque_backed(
                cqs, cq_end, last_occ_k, rx0, ry0, rx1, ry1,
                aa_pad, bg_opaque, last_hit_k, probes_left, NULL)) {
            glyph_ct_clear(g->glyph_ct_bits, i);
            continue;
        }
        any = true;
    }
    return any;
}

static bool classify_layer_glyphs_ct(
    UiGpu *g, const UiCtQuad *cqs, uint32_t cq_n,
    uint32_t max_band, uint32_t q_first, uint32_t q_count,
    uint32_t g_first, uint32_t g_count,
    const UiGlyphBand *g_bands, uint32_t g_band_n,
    uint32_t clip_cnt, float inv_scale, float aa_pad, bool bg_opaque,
    uint32_t *probes_left
) {
    if (g_count == 0u) return false;
    uint32_t qe = q_first + q_count;
    uint32_t cq_end = 0u;
    uint32_t last_occ_k = UINT32_MAX;
    uint32_t last_hit_k = UINT32_MAX;
    if (max_band == 0u) {
        while (cq_end < cq_n && cqs[cq_end].q_idx < qe) {
            if (!cqs[cq_end].opaque) last_occ_k = cq_end;
            cq_end++;
        }
        return classify_glyph_span_ct(
            g, g_first, g_count, cqs, cq_end, last_occ_k,
            clip_cnt, inv_scale, aa_pad, bg_opaque, &last_hit_k, probes_left
        );
    }
    bool any = false;
    uint32_t qi = q_first;
    for (uint32_t bi = 0u; bi < g_band_n; bi++) {
        uint32_t b = g_bands[bi].band;
        while (qi < qe && ui_draw_band(g->quads[qi].flags) <= b) qi++;
        while (cq_end < cq_n && cqs[cq_end].q_idx < qi) {
            if (!cqs[cq_end].opaque) last_occ_k = cq_end;
            cq_end++;
        }
        if (classify_glyph_span_ct(
                g, g_bands[bi].first, g_bands[bi].count,
                cqs, cq_end, last_occ_k, clip_cnt, inv_scale, aa_pad, bg_opaque,
                &last_hit_k, probes_left)) {
            any = true;
        }
    }
    return any;
}

// Snap a thin (< 2 DIP) filled quad's thickness in physical pixels so 1 DIP dividers stay
// uniform (1 px at 100%/125%, 2 px at 150%/175%/200%) across fractional offsets.
static inline float snap_hairline_thick_px(float wp) {
    return wp < 1.35f ? 1.0f : floorf(wp + 0.5f);
}

// Keep an inline AABB clip from trimming a snapped edge that it already fully contained.
// Callers skip all-zero (unclipped) and zero-area (hidden) clips.
static void widen_clip_axis(float *c_pos, float *c_len, float old0, float old1, float new0, float new1) {
    float c0 = *c_pos;
    float cl = *c_len;
    if (!isfinite(c0) || !isfinite(cl) || !(cl > 0.0f)) return;
    float c1 = c0 + cl;
    if (!isfinite(c1)) return;
    const float eps = 1e-4f;
    bool changed = false;
    if (c0 <= old0 + eps && new0 < c0) { c0 = new0; changed = true; }
    if (c1 >= old1 - eps && new1 > c1) { c1 = new1; changed = true; }
    if (changed) {
        *c_pos = c0;
        *c_len = c1 - c0;
    }
}

// Snap plain, sharp, unbordered, unshadowed < 2 DIP quads along their thin axis before upload.
// Reads raw binary16 bits to avoid compiler-rt __extendhfsf2 libcalls on Windows MSVC.
static void snap_hairline_quads(QuadInst *qs, uint32_t count, float kx, float ky) {
    if (!(kx > 0.0f && ky > 0.0f) || !isfinite(kx) || !isfinite(ky)) return;
    for (uint32_t i = 0u; i < count; i++) {
        QuadInst *q = &qs[i];
        if (q->kind != 0u) continue;
        float rx = q->rect[0], ry = q->rect[1], rw = q->rect[2], rh = q->rect[3];
        if (!isfinite(rx) || !isfinite(ry) || !isfinite(rw) || !isfinite(rh)) continue;
        if (!(rw > 0.0f && rh > 0.0f) || !(rw < 2.0f || rh < 2.0f)) continue;
        uint16_t r[4], b[4], sh[4];
        memcpy(r, &q->radii, sizeof(r));
        if (((r[0] | r[1] | r[2] | r[3]) & 0x7FFFu) != 0u) continue;
        memcpy(b, &q->border, sizeof(b));
        if ((b[0] & 0x7FFFu) != 0u) continue;
        memcpy(sh, &q->shadow, sizeof(sh));
        if ((sh[0] & 0x7FFFu) != 0u && (sh[3] & 0x7FFFu) != 0u) continue;
        bool changed = false;
        if (rw < 2.0f) {
            float wp = rw * kx;
            if (wp >= 0.25f) {
                float nx = floorf(rx * kx + 0.5f) / kx;
                float nw = snap_hairline_thick_px(wp) / kx;
                if (isfinite(nx) && isfinite(nw)) { rx = nx; rw = nw; changed = true; }
            }
        }
        if (rh < 2.0f) {
            float hp = rh * ky;
            if (hp >= 0.25f) {
                float ny = floorf(ry * ky + 0.5f) / ky;
                float nh = snap_hairline_thick_px(hp) / ky;
                if (isfinite(ny) && isfinite(nh)) { ry = ny; rh = nh; changed = true; }
            }
        }
        if (changed) q->rect = (blood_f32x4){ rx, ry, rw, rh };
    }
}

// Snap full-UV 1:1 images onto integer physical pixels so bilinear sampling lands on exact
// texel centers at fractional DPI. Skips reserved flag bits 6..7 (custom image shaders).
static void snap_1to1_images(const UiGpu *g, ImageInst *imgs, uint32_t count, float kx, float ky) {
    if (!(kx > 0.0f && ky > 0.0f) || !isfinite(kx) || !isfinite(ky)) return;
    for (uint32_t i = 0u; i < count; i++) {
        ImageInst *m = &imgs[i];
        if ((m->flags & 0xC0u) != 0u) continue;
        if (m->uv[0] != 0.0f || m->uv[1] != 0.0f || m->uv[2] != 1.0f || m->uv[3] != 1.0f) continue;
        float rx = m->rect[0], ry = m->rect[1], rw = m->rect[2], rh = m->rect[3];
        if (!isfinite(rx) || !isfinite(ry) || !isfinite(rw) || !isfinite(rh)) continue;
        if (!(rw > 0.0f && rh > 0.0f)) continue;
        const TexSlot *ts = lookup_image_slot(g, m->image);
        if (!ts || ts->w == 0u || ts->h == 0u) continue;
        float tw = (float)ts->w, th = (float)ts->h;
        if (!(fabsf(rw * kx - tw) < 0.2f && fabsf(rh * ky - th) < 0.2f)) continue;
        float nx = floorf(rx * kx + 0.5f) / kx;
        float ny = floorf(ry * ky + 0.5f) / ky;
        float nw = tw / kx;
        float nh = th / ky;
        if (!isfinite(nx) || !isfinite(ny) || !isfinite(nw) || !isfinite(nh)) continue;
        if ((m->flags & UI_FLAG_CLIP_INDEX) == 0u && m->clip[2] > 0.0f && m->clip[3] > 0.0f) {
            float cx = m->clip[0], cy = m->clip[1], cw = m->clip[2], ch = m->clip[3];
            widen_clip_axis(&cx, &cw, rx, rx + rw, nx, nx + nw);
            widen_clip_axis(&cy, &ch, ry, ry + rh, ny, ny + nh);
            m->clip = (blood_f32x4){ cx, cy, cw, ch };
        }
        m->rect = (blood_f32x4){ nx, ny, nw, nh };
    }
}

void ui_gpu_set_icon_run_prefix(UiGpu *g, uint32_t count) {
    if (g) g->icon_run_prefix = count;
}

uint64_t ui_gpu_render(
    UiGpu *g,
    const QuadInst *quads, uint32_t quad_count,
    const TriInst *tris, uint32_t tri_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint32_t stroke_count,
    const ImageInst *images, uint32_t image_count,
    const ClipRect *clips, uint32_t clip_count,
    float sidebar_w_pt,
    uint64_t flags
) {
    if (!g) return 0uLL;
    uint32_t ic_prefix = g->icon_run_prefix;
    g->icon_run_prefix = 0u;
    if (ic_prefix > run_count) ic_prefix = run_count;
    if (!check_device_ok(g) || !configure_targets(g) || !wake(g)) return 0uLL;
    g->resting = false;
    bool theme_light = g->theme_light;
    bool use_offscreen = g->headless || ((flags & UI_PRESENT_OFFSCREEN) != 0u);
    if (!use_offscreen) {
        wait_frame_latency(g, FRAME_LATENCY_WAIT_MS);
    }
    UiLastFrame *lf = &g->last_frame;
    lf->valid = false;
    lf->theme_light = theme_light;
    lf->ct_ready = false;
    lf->ct_params = 0u;

    // 1. Partition quads (base then overlay, band-sorted), prepending opaque sidebar backing on
    // opaque/offscreen targets; onscreen DirectComposition stays transparent so DWM Mica shows through.
    uint32_t qn = 0u;
    bool opaque_sidebar = use_offscreen || (g->surf.kind != UI_WIN_SURFACE_DCOMP);
    if (opaque_sidebar && isfinite(sidebar_w_pt) && sidebar_w_pt > 0.0f) {
        QuadInst bg;
        memset(&bg, 0, sizeof(bg));
        bg.rect = (blood_f32x4){ 0.0f, 0.0f, sidebar_w_pt, (float)g->height_pt };
        bg.fill = ui_f16x4(ui_win_srgb_to_lin(24u), ui_win_srgb_to_lin(24u), ui_win_srgb_to_lin(26u), 1.0f);
        g->quads[qn++] = bg;
    }
    // Copy frame clips into slots 0..fb_cn first (text shaping appends after fb_cn).
    uint32_t fb_cn = clips ? (clip_count < MAX_CLIPS ? clip_count : MAX_CLIPS) : 0u;
    if (fb_cn > 0u) memcpy(g->clips, clips, (size_t)fb_cn * sizeof(ClipRect));

    uint32_t base_mask[UI_BAND_MASK_WORDS], ov_mask[UI_BAND_MASK_WORDS];
    uint32_t part_base_m[UI_BAND_MASK_WORDS], part_ov_m[UI_BAND_MASK_WORDS];
    uint32_t part_base_q = 0u, base_q_max = 0u, ov_q = 0u, ov_q_max = 0u;
    uint32_t q_cap = (MAX_QUADS > qn) ? (MAX_QUADS - qn) : 0u;
    ui_partition_quads_banded(quads, quad_count, fb_cn, g->quads + qn, q_cap,
        &part_base_q, &base_q_max, base_mask, &ov_q, &ov_q_max, ov_mask);
    if (qn > 0u) ui_band_mask_set(base_mask, 0u);
    uint32_t base_q = qn + part_base_q;
    qn = base_q + ov_q;

    // 2. Partition images (base then overlay, band-sorted).
    UiInstSpec img_spec = image_inst_spec(g);
    uint32_t img_need = images ? image_count : 0u;
    g->imgs = reserve_inst_scratch(g->imgs, &g->imgs_cap, img_need, &img_spec);
    if (img_need > g->imgs_cap) {
        report_inst_short(&g->image_short_reported, img_spec.label, g->imgs_cap, img_need);
    }
    uint32_t base_i = 0u, base_i_max = 0u, ov_i = 0u, ov_i_max = 0u;
    ui_partition_images_banded(images, img_need, fb_cn, g->imgs, g->imgs_cap,
        &base_i, &base_i_max, part_base_m, &ov_i, &ov_i_max, part_ov_m);
    ui_band_mask_or(base_mask, part_base_m);
    ui_band_mask_or(ov_mask, part_ov_m);
    uint32_t in_n = base_i + ov_i;

    // 3. Partition triangles (base then overlay, band-sorted, dropping out-of-range clip slots).
    UiInstSpec tri_spec = tri_inst_spec(g);
    uint32_t tri_need = tris ? tri_count : 0u;
    g->tris = reserve_inst_scratch(g->tris, &g->tris_cap, tri_need, &tri_spec);
    if (tri_need > g->tris_cap) {
        report_inst_short(&g->tri_short_reported, tri_spec.label, g->tris_cap, tri_need);
    }
    uint32_t base_t = 0u, base_t_max = 0u, ov_t = 0u, ov_t_max = 0u;
    ui_partition_tris_banded(tris, tri_need, fb_cn, g->tris, g->tris_cap,
        &base_t, &base_t_max, part_base_m, &ov_t, &ov_t_max, part_ov_m);
    ui_band_mask_or(base_mask, part_base_m);
    ui_band_mask_or(ov_mask, part_ov_m);
    uint32_t tn = base_t + ov_t;

    // 4. Partition strokes (fast direct path when base-before-overlay, valid clip slots, and
    // non-decreasing bands; otherwise lazy CPU buffer via ui_partition_strokes_banded).
    uint32_t sn = strokes ? (stroke_count < MAX_STROKES ? stroke_count : MAX_STROKES) : 0u;
    uint32_t base_s = 0u, base_s_max = 0u, ov_s = 0u, ov_s_max = 0u;
    bool strokes_sorted = true;
    if (sn > 0u) {
        strokes_sorted = strokes_direct_banded(strokes, sn, stroke_count, MAX_STROKES, fb_cn,
            &base_s, &base_s_max, part_base_m, &ov_s_max, part_ov_m);
        if (strokes_sorted) {
            ov_s = sn - base_s;
            ui_band_mask_or(base_mask, part_base_m);
            ui_band_mask_or(ov_mask, part_ov_m);
        } else {
            if (!g->strokes) g->strokes = ui_room(MAX_STROKES * sizeof(StrokeInst));
            if (g->strokes) {
                ui_partition_strokes_banded(strokes, stroke_count, fb_cn, g->strokes, MAX_STROKES,
                    &base_s, &base_s_max, part_base_m, &ov_s, &ov_s_max, part_ov_m);
                ui_band_mask_or(base_mask, part_base_m);
                ui_band_mask_or(ov_mask, part_ov_m);
                sn = base_s + ov_s;
            } else {
                sn = 0u;
                base_s = 0u;
                ov_s = 0u;
            }
        }
    }

    // 5. Pre-scan text runs to populate per-layer band masks and compute max bands.
    uint32_t base_r_mask[UI_BAND_MASK_WORDS] = { 0 }, ov_r_mask[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t base_r_max = 0u, ov_r_max = 0u;
    if (runs && text_bytes) {
        for (uint32_t i = 0u; i < run_count; i++) {
            const TextRun *tr = &runs[i];
            if (tr->size_milli == 0u || tr->byte_len == 0u || tr->rgba[3] == 0u) continue;
            uint32_t rb = ui_run_band(tr);
            if ((tr->align & UI_RUN_OVERLAY) != 0u) {
                ui_band_mask_set(ov_r_mask, rb);
                if (rb > ov_r_max) ov_r_max = rb;
            } else {
                ui_band_mask_set(base_r_mask, rb);
                if (rb > base_r_max) base_r_max = rb;
            }
        }
        ui_band_mask_or(base_mask, base_r_mask);
        ui_band_mask_or(ov_mask, ov_r_mask);
    }

    uint32_t base_max_band = base_q_max;
    if (base_i_max > base_max_band) base_max_band = base_i_max;
    if (base_t_max > base_max_band) base_max_band = base_t_max;
    if (base_s_max > base_max_band) base_max_band = base_s_max;
    if (base_r_max > base_max_band) base_max_band = base_r_max;

    uint32_t ov_max_band = ov_q_max;
    if (ov_i_max > ov_max_band) ov_max_band = ov_i_max;
    if (ov_t_max > ov_max_band) ov_max_band = ov_t_max;
    if (ov_s_max > ov_max_band) ov_max_band = ov_s_max;
    if (ov_r_max > ov_max_band) ov_max_band = ov_r_max;

    // 6. Shape DirectWrite text runs into base + overlay glyphs (ascending by band when banded).
    const TextRun *caller_runs = runs ? (runs + ic_prefix) : NULL;
    uint32_t caller_rn = run_count - ic_prefix;
    bool ct_os_en = false, ct_bgr = false;
    uint32_t ct_contrast = 1400u;
    int ct_env = -1;
    ct_read_cfg(&ct_os_en, &ct_bgr, &ct_contrast, &ct_env);
    bool ct_allowed = !g->surf.is_overlay && ct_env != 0
                   && (ct_env == 1 || (!g->headless && ct_os_en));
    bool bg_opaque = (g->surf.kind != UI_WIN_SURFACE_DCOMP);
    bool ct_frame = false;
    if (!ct_allowed) {
        ui_text_set_cleartype(g->text, false);
    } else if (caller_runs && caller_rn > 0u && text_bytes && (bg_opaque || has_any_opaque_quad(g->quads, qn))) {
        ui_text_set_cleartype(g->text, true);
        ct_frame = true;
    }
    ui_text_begin_frame(g->text);

    uint32_t cn = fb_cn;
    lf->base_g_band_n = 0u;
    lf->ov_g_band_n = 0u;
    if (ct_frame) ui_text_set_ct_mask(g->text, g->glyph_ct_bits, MAX_GLYPHS);
    uint32_t base_g = shape_layer_glyphs(
        g->text, caller_runs, caller_rn, text_bytes, text_len, false, base_max_band, base_r_mask,
        g->glyphs, 0u, g->clips, &cn, fb_cn, lf->base_g_bands, &lf->base_g_band_n
    );
    uint32_t ov_g = shape_layer_glyphs(
        g->text, caller_runs, caller_rn, text_bytes, text_len, true, ov_max_band, ov_r_mask,
        g->glyphs, base_g, g->clips, &cn, fb_cn, lf->ov_g_bands, &lf->ov_g_band_n
    );
    if (ct_frame) ui_text_set_ct_mask(g->text, NULL, 0u);
    lf->base_ig_band_n = 0u;
    lf->ov_ig_band_n = 0u;
    uint32_t base_ig = 0u, ov_ig = 0u;
    if (ic_prefix > 0u && runs) {
        base_ig = shape_layer_glyphs(
            g->text, runs, ic_prefix, text_bytes, text_len, false, base_max_band, base_r_mask,
            g->glyphs, base_g + ov_g, g->clips, &cn, fb_cn, lf->base_ig_bands, &lf->base_ig_band_n
        );
        ov_ig = shape_layer_glyphs(
            g->text, runs, ic_prefix, text_bytes, text_len, true, ov_max_band, ov_r_mask,
            g->glyphs, base_g + ov_g + base_ig, g->clips, &cn, fb_cn, lf->ov_ig_bands, &lf->ov_ig_band_n
        );
    }
    uint32_t gn = base_g + ov_g + base_ig + ov_ig;
    // 7. Hand over the instances.
    uint64_t t0 = now_us();
    FrameUniforms u = {
        .viewport_pt = { (float)g->width_pt, (float)g->height_pt },
        .scale = g->scale,
        .frame_ix = g->frame_ix++,
    };
    // Snap in cached CPU staging before copying into the shaders' buffers so both the
    // initial draw and any last_frame readback replay consume the snapped instances.
    float kx = (g->width_pt > 0u) ? ((float)g->px_w / (float)g->width_pt) : 0.0f;
    float ky = (g->height_pt > 0u) ? ((float)g->px_h / (float)g->height_pt) : 0.0f;
    _Static_assert(sizeof(FrameUniforms) == 16u, "FrameUniforms must fill FrameCB");
    put_constants(g, g->shared->frame_cb, &u);
    bool put = true;
    if (qn > 0u) {
        snap_hairline_quads(g->quads, qn, kx, ky);
        put = put && put_instances(g, UI_ROWS_QUADS, g->quads, qn, sizeof(QuadInst));
    }
    bool any_ct_glyph = false;
    if (ct_frame && (base_g + ov_g) > 0u) {
        uint32_t cq_n = 0u;
        if (build_ct_quads(g, qn, fb_cn, bg_opaque, &cq_n)) {
            float inv_scale = 1.0f / fmaxf(g->scale, 1e-4f);
            float aa_pad = 1.0f / fmaxf(g->scale, 1.0f);
            uint32_t probes_left = UI_CT_MAX_PROBES;
            bool b_any = classify_layer_glyphs_ct(
                g, g->ct_quads, cq_n, base_max_band, 0u, base_q,
                0u, base_g, lf->base_g_bands, lf->base_g_band_n,
                cn, inv_scale, aa_pad, bg_opaque, &probes_left
            );
            bool o_any = classify_layer_glyphs_ct(
                g, g->ct_quads, cq_n, ov_max_band, base_q, ov_q,
                base_g, ov_g, lf->ov_g_bands, lf->ov_g_band_n,
                cn, inv_scale, aa_pad, bg_opaque, &probes_left
            );
            any_ct_glyph = b_any || o_any;
        }
    }
    if (tn > g->tris_cap) tn = clamp_layer_counts(g->tris_cap, &base_t, &ov_t);
    put = put && put_instances(g, UI_ROWS_TRIS, g->tris, tn, sizeof(TriInst));
    put = put && put_instances(g, UI_ROWS_GLYPHS, g->glyphs, gn, sizeof(GlyphInst));
    put = put && put_instances(g, UI_ROWS_CLIPS, g->clips, cn, sizeof(ClipRect));
    const StrokeInst *s_src = strokes_sorted ? strokes : g->strokes;
    put = put && put_instances(g, UI_ROWS_STROKES, s_src, sn, sizeof(StrokeInst));
    lf->base_s_band_n = collect_stroke_bands(s_src, 0u, base_s, base_max_band, lf->base_s_bands);
    lf->ov_s_band_n = collect_stroke_bands(s_src, base_s, ov_s, ov_max_band, lf->ov_s_bands);
    if (in_n > g->imgs_cap) in_n = clamp_layer_counts(g->imgs_cap, &base_i, &ov_i);
    if (in_n > 0u) snap_1to1_images(g, g->imgs, in_n, kx, ky);
    put = put && put_instances(g, UI_ROWS_IMAGES, g->imgs, in_n, sizeof(ImageInst));
    if (!put) {
        if (!device_alive(g->shared->device)) {
            g->device_lost = true;
            note_recover_failed(g);
        }
        return 0uLL;
    }

    lf->clip_cnt = cn;
    lf->base_max_band = base_max_band;
    lf->ov_max_band = ov_max_band;
    memcpy(lf->base_mask, base_mask, sizeof(base_mask));
    memcpy(lf->ov_mask, ov_mask, sizeof(ov_mask));
    lf->base_q = base_q; lf->ov_q = ov_q;
    lf->base_t = base_t; lf->ov_t = ov_t;
    lf->base_i = base_i; lf->ov_i = ov_i;
    lf->base_s = base_s; lf->ov_s = ov_s;
    lf->base_g = base_g; lf->ov_g = ov_g;
    lf->base_ig = base_ig; lf->ov_ig = ov_ig;

    // 8. Glyphs that are new, then the scene.
    bool is_dcomp = (g->surf.kind == UI_WIN_SURFACE_DCOMP);
    bool render_to_target = use_offscreen || is_dcomp;
    if (render_to_target && !ensure_offscreen_target(g, g->px_w, g->px_h)) return 0uLL;
    if (!use_offscreen && (!g->swapchain || !g->back_rtv)) return 0uLL;

    uint32_t dy0 = 0u, dy1 = 0u;
    if (ui_text_take_dirty(g->text, &dy0, &dy1) && dy1 > dy0) put_rows(g, g->atlas_tex, ui_text_atlas(g->text), dy0, dy1, UI_ATLAS_DIM);
    const uint8_t *ct_rgba = any_ct_glyph ? ui_text_atlas_rgba(g->text) : NULL;
    if (ct_rgba) {
        bool had_ct_tex = (g->atlas_ct_tex != NULL);
        if (ensure_ct_atlas_gpu(g)) {
            uint32_t cy0 = 0u, cy1 = 0u;
            bool need = ui_text_take_dirty_rgba(g->text, &cy0, &cy1) && cy1 > cy0;
            if (!had_ct_tex) {
                cy0 = 0u;
                cy1 = ui_text_used_rows(g->text);
                need = cy1 > 0u;
            }
            if (need) put_rows(g, g->atlas_ct_tex, ct_rgba, cy0, cy1, UI_ATLAS_DIM * 4u);
            lf->ct_ready = true;
        }
    }
    lf->ct_params = (ct_contrast & 0xFFFFu) | (ct_bgr ? 0x10000u : 0u);
    encode_scene_pass(g, render_to_target ? g->target_rtv : g->back_rtv, lf);

    if (!use_offscreen) {
        if (is_dcomp) {
            // Windows wants the colours multiplied with their alpha after the gamma curve.
            ID3D11DeviceContext *c = ctx_of(g);
            ID3D11DeviceContext_OMSetRenderTargets(c, 1u, &g->back_rtv, NULL);
            ID3D11DeviceContext_PSSetShaderResources(c, 7u, 1u, &g->target_srv);
            use_pipe(g, UI_PIPE_RESOLVE);
            ID3D11DeviceContext_Draw(c, 3u, 0u);
        }
        // The first frame waits for no refresh: it has to lie ready when the window changes over.
        HRESULT phr = IDXGISwapChain2_Present(g->swapchain, g->unseen ? 0u : 1u, 0u);
        if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
            g->frame_latency_ready = false;
            g->device_lost = true;
            g->target_fresh = false;
            note_recover_failed(g);
            return 0uLL;
        }
        if (SUCCEEDED(phr)) {
            g->frame_latency_ready = false;
            g->unseen = false;
        }
    } else {
        ID3D11DeviceContext_Flush(ctx_of(g));
    }
    lf->valid = true;
    g->target_fresh = render_to_target;
    if (g->recover_backoff_us != 0uLL && ++g->healthy_presents >= RECOVER_HEALTHY_PRESENTS) {
        g->recover_backoff_us = 0uLL;
        g->next_recover_us = 0uLL;
        g->healthy_presents = 0u;
    }
    uint64_t t1 = now_us();
    return t1 > t0 ? (t1 - t0) : 1uLL;
}

// -----------------------------------------------------------------------------
// Faces, pictures and reading back
// -----------------------------------------------------------------------------
bool ui_gpu_register_face(UiGpu *g, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    return g ? ui_text_register_face(g->text, face, spec, spec_len, weight) : false;
}

// The last frame only knows which pictures it showed, so it can't be drawn again once one changed.
static void invalidate_last_frame_for_image(UiGpu *g, uint32_t img) {
    const UiLastFrame *f = &g->last_frame;
    if (!f->valid) return;
    uint64_t total = (uint64_t)f->base_i + (uint64_t)f->ov_i;
    if (total == 0uLL) return;
    if (!g->imgs || total > g->imgs_cap) { g->last_frame.valid = false; return; }
    for (uint64_t i = 0uLL; i < total; i++) {
        if (g->imgs[i].image == img) { g->last_frame.valid = false; return; }
    }
}

static void drop_shadow(UiGpu *g, TexSlot *t) {
    g->image_shadow_total -= (uint64_t)t->shadow_bytes;
    free(t->shadow);
    t->shadow = NULL;
    t->shadow_bytes = 0u;
}

uint32_t ui_gpu_upload_image(UiGpu *g, uint32_t image, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h) {
    if (!g || !rgba || w == 0u || h == 0u || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) return 0u;
    uint64_t need = (uint64_t)w * (uint64_t)h * 4uLL;
    if (len < need || image > MAX_IMAGES || !check_device_ok(g)) return 0u;
    uint32_t slot = image;
    for (uint32_t i = 0u; slot == 0u && i < MAX_IMAGES; i++) if (!g->images[i].tex) slot = i + 1u;
    if (slot == 0u) return 0u;
    TexSlot *t = &g->images[slot - 1u];
    if (!upload_and_bind_slot(g, t, rgba, w, h, w * 4u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) return 0u;
    invalidate_last_frame_for_image(g, slot);
    if (t->shadow_bytes != (size_t)need) {
        drop_shadow(g, t);
        if (g->image_shadow_total + need <= MAX_IMAGE_SHADOW_BYTES) {
            t->shadow = malloc((size_t)need);
            if (t->shadow) {
                t->shadow_bytes = (size_t)need;
                g->image_shadow_total += need;
            }
        }
    }
    if (t->shadow) memcpy(t->shadow, rgba, (size_t)need);
    return slot;
}

void ui_gpu_release_image(UiGpu *g, uint32_t image) {
    if (!g || image == 0u || image > MAX_IMAGES) return;
    TexSlot *t = &g->images[image - 1u];
    if (t->tex) invalidate_last_frame_for_image(g, image);
    drop_shadow(g, t);
    release_tex_slot(t);
    t->w = 0u;
    t->h = 0u;
}

bool ui_gpu_upload_external_pixels(
    UiGpu *g, uint32_t slot,
    const uint8_t *pixels, uint64_t pixels_len,
    uint32_t w, uint32_t h, uint32_t row_bytes, uint32_t order
) {
    if (!g || slot == 0u || slot > UI_MAX_EXTERNAL || !pixels || w == 0u || h == 0u || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) return false;
    uint32_t rb = row_bytes >= w * 4u ? row_bytes : w * 4u;
    if ((uint64_t)(h - 1u) * rb + (uint64_t)w * 4uLL > pixels_len || !check_device_ok(g)) return false;
    DXGI_FORMAT fmt = (order == PixelOrder_Bgra8) ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (!upload_and_bind_slot(g, &g->externals[slot - 1u], pixels, w, h, rb, fmt)) return false;
    invalidate_last_frame_for_image(g, UI_IMAGE_EXTERNAL | slot);
    return true;
}

bool ui_gpu_clear_external_texture(UiGpu *g, uint32_t slot) {
    if (!g || slot == 0u || slot > UI_MAX_EXTERNAL) return false;
    if (g->externals[slot - 1u].tex) invalidate_last_frame_for_image(g, UI_IMAGE_EXTERNAL | slot);
    release_tex_slot(&g->externals[slot - 1u]);
    return true;
}

uint64_t ui_gpu_read_pixels(UiGpu *g, uint8_t *dst, uint64_t dst_cap) {
    if (!g || g->px_w == 0u || g->px_h == 0u) return 0uLL;
    if (dst == NULL || dst_cap == 0uLL) return ((uint64_t)g->px_w << 32) | (uint64_t)g->px_h;
    uint64_t row = (uint64_t)g->px_w * 4uLL;
    uint64_t total = row * (uint64_t)g->px_h;
    if (dst_cap < total || !check_device_ok(g)) return 0uLL;
    bool only_for_this = !g->headless && g->surf.kind == UI_WIN_SURFACE_HWND;
    if (!g->target_tex || !g->target_fresh) {
        if (!g->last_frame.valid || !ensure_offscreen_target(g, g->px_w, g->px_h)) return 0uLL;
        encode_scene_pass(g, g->target_rtv, &g->last_frame);
        g->target_fresh = true;
    }
    D3D11_TEXTURE2D_DESC t = {
        .Width = g->px_w, .Height = g->px_h, .MipLevels = 1u, .ArraySize = 1u, .Format = DXGI_FORMAT_B8G8R8A8_TYPELESS,
        .SampleDesc = { .Count = 1u }, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ,
    };
    ID3D11Texture2D *copy = NULL;
    uint64_t done = 0uLL;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(g->shared->device, &t, NULL, &copy))) {
        ID3D11DeviceContext_CopyResource(ctx_of(g), (ID3D11Resource *)copy, (ID3D11Resource *)g->target_tex);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ID3D11DeviceContext_Map(ctx_of(g), (ID3D11Resource *)copy, 0u, D3D11_MAP_READ, 0u, &m))) {
            for (uint32_t y = 0u; y < g->px_h; y++) memcpy(dst + (size_t)y * row, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)row);
            ID3D11DeviceContext_Unmap(ctx_of(g), (ID3D11Resource *)copy, 0u);
            done = total;
        }
        COM_RELEASE(copy);
    }
    if (only_for_this) drop_offscreen_target(g);
    return done;
}

static uint32_t crc32_of(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    for (size_t i = 0u; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static bool write_chunk(FILE *fp, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t head[8];
    put_be32(head, len);
    memcpy(head + 4, type, 4u);
    uint32_t crc = crc32_of(crc32_of(0u, head + 4, 4u), data, len);
    uint8_t tail[4];
    put_be32(tail, crc);
    return fwrite(head, 1u, 8u, fp) == 8u && (len == 0u || fwrite(data, 1u, len, fp) == len) && fwrite(tail, 1u, 4u, fp) == 4u;
}

typedef struct {
    uint8_t *out;
    size_t   cap;
    size_t   len;
    uint32_t bits;
    uint32_t nbits;
    bool     full;
} PngBitW;

static void png_bw_put(PngBitW *bw, uint32_t val, uint32_t n) {
    if (bw->full) return;
    bw->bits |= val << bw->nbits;
    bw->nbits += n;
    while (bw->nbits >= 8u) {
        if (bw->len >= bw->cap) { bw->full = true; bw->nbits = 0u; bw->bits = 0u; return; }
        bw->out[bw->len++] = (uint8_t)bw->bits;
        bw->bits >>= 8u;
        bw->nbits -= 8u;
    }
}

static void png_bw_huff(PngBitW *bw, uint32_t code, uint32_t n) {
    uint32_t rev = 0u;
    for (uint32_t i = 0u; i < n; i++) rev = (rev << 1u) | ((code >> i) & 1u);
    png_bw_put(bw, rev, n);
}

static void png_bw_sym(PngBitW *bw, uint32_t sym) {
    if (sym <= 143u)      png_bw_huff(bw, 0x30u + sym, 8u);
    else if (sym <= 255u) png_bw_huff(bw, 0x190u + (sym - 144u), 9u);
    else if (sym <= 279u) png_bw_huff(bw, sym - 256u, 7u);
    else                  png_bw_huff(bw, 0xC0u + (sym - 280u), 8u);
}

static uint32_t adler32_of(const uint8_t *p, size_t n) {
    uint32_t a = 1u, b = 0u;
    size_t i = 0u;
    while (i < n) {
        size_t chunk = n - i;
        if (chunk > 5552u) chunk = 5552u;
        for (size_t k = 0u; k < chunk; k++) { a += p[i + k]; b += a; }
        a %= 65521u;
        b %= 65521u;
        i += chunk;
    }
    return (b << 16u) | a;
}

// Single-block RFC 1950/1951 fixed-Huffman LZ77 deflate; avoids loading WIC (which keeps DLL/COM
// handles open across the first call) and preserves zero extra SDK libs. Returns 0 if cap is hit.
static size_t zlib_deflate_fixed(const uint8_t *src, size_t n, uint8_t *out, size_t cap, uint32_t adler) {
    static const uint16_t lbase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t lext[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dbase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static const uint8_t dext[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    enum { HASH_BITS = 14, HASH_SIZE = 1 << HASH_BITS, HASH_MASK = HASH_SIZE - 1 };
    if (cap < 10u) return 0u;
    uint32_t *ht = calloc((size_t)HASH_SIZE, sizeof(uint32_t));
    if (!ht) return 0u;
    out[0] = 0x78u;
    out[1] = 0x01u;
    PngBitW bw = { .out = out + 2, .cap = cap - 6u };
    png_bw_put(&bw, 3u, 3u); // BFINAL=1, BTYPE=01 (fixed Huffman)
    size_t i = 0u;
    while (i < n && !bw.full) {
        size_t best_len = 0u, best_dist = 0u;
        if (i + 3u <= n) {
            uint32_t h = ((uint32_t)src[i] << 16u) | ((uint32_t)src[i + 1u] << 8u) | src[i + 2u];
            h = (h * 0x1E35A7BDu) >> (32u - HASH_BITS);
            uint32_t prev1 = ht[h & HASH_MASK];
            ht[h & HASH_MASK] = (uint32_t)(i + 1u); // 1-based so 0 marks empty; n <= 0x7FFFFFFF
            if (prev1 > 0u) {
                size_t p = (size_t)(prev1 - 1u);
                size_t dist = i - p;
                if (dist >= 1u && dist <= 32768u &&
                    src[p] == src[i] && src[p + 1u] == src[i + 1u] && src[p + 2u] == src[i + 2u]) {
                    size_t lim = n - i;
                    if (lim > 258u) lim = 258u;
                    size_t ml = 3u;
                    while (ml < lim && src[p + ml] == src[i + ml]) ml++;
                    best_len = ml;
                    best_dist = dist;
                }
            }
        }
        if (best_len >= 3u) {
            uint32_t li = 0u;
            while (li < 28u && best_len >= (size_t)lbase[li + 1u]) li++;
            png_bw_sym(&bw, 257u + li);
            if (lext[li]) png_bw_put(&bw, (uint32_t)(best_len - lbase[li]), lext[li]);
            uint32_t di = 0u;
            while (di < 29u && best_dist >= (size_t)dbase[di + 1u]) di++;
            png_bw_huff(&bw, di, 5u);
            if (dext[di]) png_bw_put(&bw, (uint32_t)(best_dist - dbase[di]), dext[di]);
            i += best_len;
        } else {
            png_bw_sym(&bw, src[i++]);
        }
    }
    free(ht);
    png_bw_sym(&bw, 256u);
    if (bw.nbits > 0u) png_bw_put(&bw, 0u, 8u - bw.nbits);
    if (bw.full) return 0u;
    size_t total = 2u + bw.len;
    put_be32(out + total, adler);
    return total + 4u;
}

static bool write_png_rgba(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!path || !rgba || w == 0u || h == 0u || (size_t)w > (SIZE_MAX - 1u) / 4u) return false;
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (wlen <= 0) return false;
    size_t bpr = (size_t)w * 4u;
    size_t row = bpr + 1u;
    if ((size_t)h > SIZE_MAX / row) return false;
    size_t raw_len = row * (size_t)h;
    if (raw_len > 0x7FFFFFFFu) return false;
    size_t blocks = (raw_len + 65534u) / 65535u;
    size_t z_cap = 2u + raw_len + blocks * 5u + 4u;
    if (z_cap > 0x7FFFFFFFu) return false;
    uint8_t *raw = malloc(raw_len);
    uint8_t *z = malloc(z_cap);
    wchar_t *wpath = malloc((size_t)wlen * sizeof(wchar_t));
    if (!raw || !z || !wpath) { free(raw); free(z); free(wpath); return false; }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, wlen) <= 0) {
        free(raw); free(z); free(wpath);
        return false;
    }
    // PNG Sub filter (1): turns flat UI fills and horizontal gradients into zero runs.
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * row;
        const uint8_t *src = rgba + (size_t)y * bpr;
        dst[0] = 1u;
        for (size_t x = 0u; x < bpr; x++) dst[1u + x] = (uint8_t)(src[x] - (x >= 4u ? src[x - 4u] : 0u));
    }
    uint32_t adler = adler32_of(raw, raw_len);
    size_t o = zlib_deflate_fixed(raw, raw_len, z, z_cap, adler);
    if (o == 0u) {
        z[0] = 0x78u;
        z[1] = 0x01u;
        o = 2u;
        size_t left = raw_len, pos = 0u;
        while (left > 0u) {
            uint16_t n = (uint16_t)(left > 65535u ? 65535u : left);
            z[o++] = left <= 65535u ? 1u : 0u;
            uint16_t nn = (uint16_t)~n;
            z[o++] = (uint8_t)n; z[o++] = (uint8_t)(n >> 8u);
            z[o++] = (uint8_t)nn; z[o++] = (uint8_t)(nn >> 8u);
            memcpy(z + o, raw + pos, n);
            o += n;
            pos += n;
            left -= n;
        }
        put_be32(z + o, adler);
        o += 4u;
    }
    free(raw);
    FILE *fp = NULL;
    (void)_wfopen_s(&fp, wpath, L"wb");
    free(wpath);
    bool ok = fp != NULL;
    if (ok) {
        static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
        uint8_t ihdr[13];
        put_be32(ihdr, w);
        put_be32(ihdr + 4, h);
        ihdr[8] = 8u; ihdr[9] = 6u; ihdr[10] = 0u; ihdr[11] = 0u; ihdr[12] = 0u;
        static const uint8_t srgb_intent[1] = { 0u };
        ok = fwrite(sig, 1u, 8u, fp) == 8u && write_chunk(fp, "IHDR", ihdr, 13u) &&
             write_chunk(fp, "sRGB", srgb_intent, 1u) &&
             write_chunk(fp, "IDAT", z, (uint32_t)o) && write_chunk(fp, "IEND", NULL, 0u);
        ok = fclose(fp) == 0 && ok;
    }
    free(z);
    return ok;
}

static inline uint8_t lin_to_srgb_u8(float c) {
    if (!(c > 0.0f)) return 0u;
    if (c >= 1.0f) return 255u;
    float s = c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
    if (!(s > 0.0f)) return 0u;
    if (s >= 1.0f) return 255u;
    return (uint8_t)roundf(s * 255.0f);
}

bool ui_gpu_save_png(UiGpu *g, const char *path) {
    if (!g || !path || !path[0]) return false;
    uint64_t dims = ui_gpu_read_pixels(g, NULL, 0uLL);
    uint32_t w = (uint32_t)(dims >> 32), h = (uint32_t)(dims & 0xFFFFFFFFuLL);
    if (w == 0u || h == 0u || (size_t)w > SIZE_MAX / 4u) return false;
    size_t bpr = (size_t)w * 4u;
    if ((size_t)h > SIZE_MAX / bpr) return false;
    size_t total = bpr * (size_t)h;
    uint8_t *px = malloc(total);
    if (!px) return false;
    bool ok = ui_gpu_read_pixels(g, px, total) == total;
    if (ok) {
        // The scene has linear-premultiplied texels into B8G8R8A8_UNORM_SRGB (srgb(C_lin * a), a).
        // Unpremultiply in linear space and encode straight-alpha RGBA8 gamma-sRGB for PNG.
        for (size_t i = 0u; i < total; i += 4u) {
            uint8_t bl = px[i + 0u];
            uint8_t gr = px[i + 1u];
            uint8_t r  = px[i + 2u];
            uint8_t al = px[i + 3u];
            if (al == 0u) {
                px[i + 0u] = 0u; px[i + 1u] = 0u; px[i + 2u] = 0u; px[i + 3u] = 0u;
            } else if (al == 255u) {
                px[i + 0u] = r; px[i + 1u] = gr; px[i + 2u] = bl; px[i + 3u] = 255u;
            } else {
                float af = (float)al / 255.0f;
                px[i + 0u] = lin_to_srgb_u8(ui_win_srgb_to_lin(r)  / af);
                px[i + 1u] = lin_to_srgb_u8(ui_win_srgb_to_lin(gr) / af);
                px[i + 2u] = lin_to_srgb_u8(ui_win_srgb_to_lin(bl) / af);
                px[i + 3u] = al;
            }
        }
        ok = write_png_rgba(path, px, w, h);
    }
    free(px);
    return ok;
}

UiText *ui_gpu_text(UiGpu *g) { return g ? g->text : NULL; }
void   *ui_gpu_swapchain(UiGpu *g) { return g ? (void *)g->swapchain : NULL; }
uint64_t ui_gpu_swapchain_gen(const UiGpu *g) { return g ? g->swapchain_gen : 0uLL; }

void *ui_gpu_frame_latency_handle(const UiGpu *g) {
    if (!g || g->device_lost || !g->swapchain_waitable || !g->frame_waitable || g->frame_latency_ready) return NULL;
    return (void *)g->frame_waitable;
}

void ui_gpu_note_frame_latency_ready(UiGpu *g) {
    if (g && !g->device_lost && g->frame_waitable) g->frame_latency_ready = true;
}

bool     ui_gpu_is_warp(const UiGpu *g) { return g && g->shared && g->shared->is_warp; }
uint64_t ui_gpu_device_removed_count(const UiGpu *g) { return g ? g->device_removed_count : 0uLL; }
uint64_t ui_gpu_recover_backoff_us(const UiGpu *g) { return g ? g->recover_backoff_us : 0uLL; }
uint64_t ui_gpu_debug_error_count(const UiGpu *g) { (void)g; return 0uLL; }

// Reloading shaders is left out: it needs a compiler at run time, and this app never does it.
void     ui_gpu_set_shader_ready_cb(UiGpu *g, void (*cb)(void *), void *ctx) { (void)g; (void)cb; (void)ctx; }
bool     ui_gpu_reload_shaders_async(UiGpu *g, const uint8_t *src, uint64_t len) { (void)g; (void)src; (void)len; return false; }
uint64_t ui_gpu_shader_reload_status(UiGpu *g, uint8_t *msg, uint64_t cap) { (void)g; (void)msg; (void)cap; return 0uLL; }
