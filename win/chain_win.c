// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// A picture buffer kept on the graphics card for the displays, for the "Faster freeze" setting.
// Putting the pictures under the capture tools is then a copy each and one Present: nothing is
// made anew and the layer itself never changes, which is most of what a capture otherwise waits
// for.
//
// One buffer spans all the displays. Two Presents in a row cost a quarter of a millisecond more
// than one (the second waits for the first one's work, whatever their sizes), so one each would
// lose most of the gain on a second display.
//
// Between captures the buffer shows a see-through picture. That is what makes it safe: Windows
// goes on showing the last picture presented until the card has finished the next one, so a
// buffer resting on the last capture would flash it. (Hiding it with a clip and showing it right
// after presenting did so in 11 of 40 tries.) For that the buffer has an alpha channel, and as a
// display's picture comes with one that means nothing, it is made opaque after the copy.
//
// It costs the displays' pictures twice over in graphics memory (64 MB for 3840 x 2160), none
// of it in this program's own. One that has never been used costs nothing but is as slow the
// first two times as having none, so it is used three times when it is made.
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <stdlib.h>

// float4 main(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3.0 : -1.0, i == 1 ? 3.0 : -1.0, 0.0, 1.0); }
static const unsigned char chain_corner[548] = {
    68,88,66,67,63,218,70,253,162,103,204,58,59,79,211,121,97,157,153,12,1,0,0,0,36,2,0,0,5,0,0,0,
    52,0,0,0,128,0,0,0,180,0,0,0,232,0,0,0,168,1,0,0,82,68,69,70,68,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,28,0,0,0,0,4,254,255,0,129,0,0,28,0,0,0,77,105,99,114,111,115,111,102,
    116,32,40,82,41,32,72,76,83,76,32,83,104,97,100,101,114,32,67,111,109,112,105,108,101,114,32,49,48,46,49,0,
    73,83,71,78,44,0,0,0,1,0,0,0,8,0,0,0,32,0,0,0,0,0,0,0,6,0,0,0,1,0,0,0,
    0,0,0,0,1,1,0,0,83,86,95,86,101,114,116,101,120,73,68,0,79,83,71,78,44,0,0,0,1,0,0,0,
    8,0,0,0,32,0,0,0,0,0,0,0,1,0,0,0,3,0,0,0,0,0,0,0,15,0,0,0,83,86,95,80,
    111,115,105,116,105,111,110,0,83,72,68,82,184,0,0,0,64,0,1,0,46,0,0,0,96,0,0,4,18,16,16,0,
    0,0,0,0,6,0,0,0,103,0,0,4,242,32,16,0,0,0,0,0,1,0,0,0,104,0,0,2,1,0,0,0,
    32,0,0,10,50,0,16,0,0,0,0,0,6,16,16,0,0,0,0,0,2,64,0,0,2,0,0,0,1,0,0,0,
    0,0,0,0,0,0,0,0,55,0,0,15,50,32,16,0,0,0,0,0,70,0,16,0,0,0,0,0,2,64,0,0,
    0,0,64,64,0,0,64,64,0,0,0,0,0,0,0,0,2,64,0,0,0,0,128,191,0,0,128,191,0,0,0,0,
    0,0,0,0,54,0,0,8,194,32,16,0,0,0,0,0,2,64,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,128,63,62,0,0,1,83,84,65,84,116,0,0,0,4,0,0,0,1,0,0,0,0,0,0,0,2,0,0,0,
    0,0,0,0,1,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,
    1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,
};
// float4 main() : SV_Target { return float4(0.0, 0.0, 0.0, 1.0); }
static const unsigned char chain_solid[384] = {
    68,88,66,67,184,189,0,44,13,242,254,240,182,59,25,247,151,25,146,223,1,0,0,0,128,1,0,0,5,0,0,0,
    52,0,0,0,128,0,0,0,144,0,0,0,196,0,0,0,4,1,0,0,82,68,69,70,68,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,28,0,0,0,0,4,255,255,0,129,0,0,28,0,0,0,77,105,99,114,111,115,111,102,
    116,32,40,82,41,32,72,76,83,76,32,83,104,97,100,101,114,32,67,111,109,112,105,108,101,114,32,49,48,46,49,0,
    73,83,71,78,8,0,0,0,0,0,0,0,8,0,0,0,79,83,71,78,44,0,0,0,1,0,0,0,8,0,0,0,
    32,0,0,0,0,0,0,0,0,0,0,0,3,0,0,0,0,0,0,0,15,0,0,0,83,86,95,84,97,114,103,101,
    116,0,171,171,83,72,68,82,56,0,0,0,64,0,0,0,14,0,0,0,101,0,0,3,242,32,16,0,0,0,0,0,
    54,0,0,8,242,32,16,0,0,0,0,0,2,64,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,128,63,
    62,0,0,1,83,84,65,84,116,0,0,0,2,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};

typedef struct {
    IDXGISwapChain1 *chain;
    // Buffer 0 is always the one to draw into next; the card turns them round by itself.
    ID3D11Texture2D *back;
    ID3D11RenderTargetView *view;
    ID3D11DeviceContext *context;
    ID3D11VertexShader *corner;
    ID3D11PixelShader *solid;
    ID3D11BlendState *alpha_only;
    ID3D11RasterizerState *both_sides;
    ID3D11Query *done;
    uint32_t w, h;
    // How long the last capture's copies and its Present took, in microseconds (for timing).
    uint32_t took[2];
} Chain;

#define DROP(p, kind) do { if (p) { kind##_Release(p); (p) = NULL; } } while (0)

static uint32_t chain_us(LARGE_INTEGER a, LARGE_INTEGER b) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (uint32_t)((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart);
}

uint32_t bloodwidow_chain_took(uint64_t handle, uint32_t part) {
    Chain *c = (Chain *)(uintptr_t)handle;
    return c && part < 2 ? c->took[part] : 0;
}

void bloodwidow_chain_drop(uint64_t handle) {
    Chain *c = (Chain *)(uintptr_t)handle;
    if (!c) return;
    DROP(c->view, ID3D11RenderTargetView);
    DROP(c->back, ID3D11Texture2D);
    DROP(c->chain, IDXGISwapChain1);
    DROP(c->corner, ID3D11VertexShader);
    DROP(c->solid, ID3D11PixelShader);
    DROP(c->alpha_only, ID3D11BlendState);
    DROP(c->both_sides, ID3D11RasterizerState);
    DROP(c->done, ID3D11Query);
    if (c->context) {
        // Only now does the card give the memory back.
        ID3D11DeviceContext_ClearState(c->context);
        ID3D11DeviceContext_Flush(c->context);
        ID3D11DeviceContext_Release(c->context);
    }
    free(c);
}

// Shows nothing again. It returns once the card has done so, or a capture started right after
// could still show the old picture; nobody waits for this one.
int32_t bloodwidow_chain_blank(uint64_t handle) {
    Chain *c = (Chain *)(uintptr_t)handle;
    if (!c) return E_POINTER;
    const float nothing[4] = {0, 0, 0, 0};
    ID3D11DeviceContext_ClearRenderTargetView(c->context, c->view, nothing);
    ID3D11DeviceContext_End(c->context, (ID3D11Asynchronous *)c->done);
    HRESULT r = IDXGISwapChain1_Present(c->chain, 0, 0);
    if (FAILED(r)) return r;
    BOOL over = FALSE;
    DWORD until = GetTickCount() + 100;
    while ((ID3D11DeviceContext_GetData(c->context, (ID3D11Asynchronous *)c->done, &over, sizeof over, 0) != S_OK || !over) && (int32_t)(until - GetTickCount()) > 0) YieldProcessor();
    return r;
}

// 0 when this card can't have one, or not of this size.
uint64_t bloodwidow_chain_make(uint64_t device_, uint64_t context_, uint32_t w, uint32_t h) {
    ID3D11Device *device = (ID3D11Device *)(uintptr_t)device_;
    ID3D11DeviceContext *context = (ID3D11DeviceContext *)(uintptr_t)context_;
    if (!device || !context || !w || !h || ID3D11Device_GetFeatureLevel(device) < D3D_FEATURE_LEVEL_10_0) return 0;
    Chain *c = calloc(1, sizeof *c);
    if (!c) return 0;
    c->w = w;
    c->h = h;
    c->context = context;
    ID3D11DeviceContext_AddRef(context);
    IDXGIDevice *dxgi = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory2 *factory = NULL;
    HRESULT r = ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi);
    if (SUCCEEDED(r)) r = IDXGIDevice_GetAdapter(dxgi, &adapter);
    if (SUCCEEDED(r)) r = IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2, (void **)&factory);
    if (SUCCEEDED(r)) {
        DXGI_SWAP_CHAIN_DESC1 d = {0};
        d.Width = w;
        d.Height = h;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        r = IDXGIFactory2_CreateSwapChainForComposition(factory, (IUnknown *)device, &d, NULL, &c->chain);
    }
    if (factory) IDXGIFactory2_Release(factory);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi) IDXGIDevice_Release(dxgi);
    if (SUCCEEDED(r)) r = IDXGISwapChain1_GetBuffer(c->chain, 0, &IID_ID3D11Texture2D, (void **)&c->back);
    if (SUCCEEDED(r)) r = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)c->back, NULL, &c->view);
    if (SUCCEEDED(r)) r = ID3D11Device_CreateVertexShader(device, chain_corner, sizeof chain_corner, NULL, &c->corner);
    if (SUCCEEDED(r)) r = ID3D11Device_CreatePixelShader(device, chain_solid, sizeof chain_solid, NULL, &c->solid);
    if (SUCCEEDED(r)) {
        D3D11_BLEND_DESC b = {0};
        b.RenderTarget[0].SrcBlend = b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        b.RenderTarget[0].DestBlend = b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        b.RenderTarget[0].BlendOp = b.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        b.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
        r = ID3D11Device_CreateBlendState(device, &b, &c->alpha_only);
    }
    if (SUCCEEDED(r)) {
        D3D11_RASTERIZER_DESC s = {0};
        s.FillMode = D3D11_FILL_SOLID;
        s.CullMode = D3D11_CULL_NONE;
        s.DepthClipEnable = TRUE;
        r = ID3D11Device_CreateRasterizerState(device, &s, &c->both_sides);
    }
    if (SUCCEEDED(r)) {
        D3D11_QUERY_DESC q = {D3D11_QUERY_EVENT, 0};
        r = ID3D11Device_CreateQuery(device, &q, &c->done);
    }
    // Three times: both buffers have their memory then, and the first, slow uses are over.
    for (int i = 0; i < 3 && SUCCEEDED(r); i++) r = bloodwidow_chain_blank((uint64_t)(uintptr_t)c);
    if (FAILED(r)) {
        bloodwidow_chain_drop((uint64_t)(uintptr_t)c);
        return 0;
    }
    return (uint64_t)(uintptr_t)c;
}

// What a layer takes as its content.
uint64_t bloodwidow_chain_content(uint64_t handle) {
    Chain *c = (Chain *)(uintptr_t)handle;
    return c ? (uint64_t)(uintptr_t)c->chain : 0;
}

// Makes one part of the buffer opaque, whatever alpha it holds: only that channel is written.
static void chain_opaque(Chain *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    ID3D11DeviceContext *x11 = c->context;
    D3D11_VIEWPORT port = {(float)x, (float)y, (float)w, (float)h, 0, 1};
    ID3D11DeviceContext_IASetInputLayout(x11, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(x11, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(x11, c->corner, NULL, 0);
    ID3D11DeviceContext_GSSetShader(x11, NULL, NULL, 0);
    ID3D11DeviceContext_PSSetShader(x11, c->solid, NULL, 0);
    ID3D11DeviceContext_RSSetState(x11, c->both_sides);
    ID3D11DeviceContext_RSSetViewports(x11, 1, &port);
    ID3D11DeviceContext_OMSetBlendState(x11, c->alpha_only, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(x11, NULL, 0);
    ID3D11DeviceContext_OMSetRenderTargets(x11, 1, &c->view, NULL);
    ID3D11DeviceContext_Draw(x11, 3, 0);
    ID3D11DeviceContext_OMSetRenderTargets(x11, 0, NULL, NULL);
}

// Puts one display's picture in at its place: one the card holds, in the ordinary format, that
// fits. Nothing is seen of it before `bloodwidow_chain_show`. Below 0 when it can't be this
// picture, and nothing has changed then.
int32_t bloodwidow_chain_part(uint64_t handle, uint64_t picture, uint32_t x, uint32_t y) {
    Chain *c = (Chain *)(uintptr_t)handle;
    ID3D11Texture2D *from = (ID3D11Texture2D *)(uintptr_t)picture;
    if (!c || !from) return E_POINTER;
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc(from, &d);
    if (d.Format != DXGI_FORMAT_B8G8R8A8_UNORM || d.SampleDesc.Count != 1 || x > c->w || y > c->h || d.Width > c->w - x || d.Height > c->h - y) return E_INVALIDARG;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    ID3D11DeviceContext_CopySubresourceRegion(c->context, (ID3D11Resource *)c->back, 0, x, y, 0, (ID3D11Resource *)from, 0, NULL);
    chain_opaque(c, x, y, d.Width, d.Height);
    QueryPerformanceCounter(&t1);
    c->took[0] += chain_us(t0, t1);
    return S_OK;
}

// Shows what was put in. Below 0 when the buffer is lost.
int32_t bloodwidow_chain_show(uint64_t handle) {
    Chain *c = (Chain *)(uintptr_t)handle;
    if (!c) return E_POINTER;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    HRESULT r = IDXGISwapChain1_Present(c->chain, 0, 0);
    QueryPerformanceCounter(&t1);
    c->took[1] = chain_us(t0, t1);
    return r;
}

// Forgets the last capture's times (for timing).
void bloodwidow_chain_timed(uint64_t handle) {
    Chain *c = (Chain *)(uintptr_t)handle;
    if (c) c->took[0] = c->took[1] = 0;
}

// Runs what putting a picture in runs, on the buffer nobody sees, so that the card has it all at
// hand after a long quiet. The buffer is left see-through.
void bloodwidow_chain_warm(uint64_t handle) {
    Chain *c = (Chain *)(uintptr_t)handle;
    if (!c) return;
    const float nothing[4] = {0, 0, 0, 0};
    chain_opaque(c, 0, 0, 64, 64);
    ID3D11DeviceContext_ClearRenderTargetView(c->context, c->view, nothing);
    ID3D11DeviceContext_Flush(c->context);
}
