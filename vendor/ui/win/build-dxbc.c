// Turns shaders.hlsl into shaders_dxbc.inc for d3d11_win.c. Only needed after changing the shaders:
//   clang -O2 build-dxbc.c -o build-dxbc.exe -ld3dcompiler && build-dxbc.exe
#define COBJMACROS
#include <windows.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    static const char *names[] = { "quad_vs", "quad_fs", "vibrancy_fs", "tri_vs", "tri_fs", "glyph_vs", "glyph_fs", "glyph_ct_vs", "glyph_ct_fs",
        "stroke_vs", "stroke_fs", "image_vs", "image_fs", "dcomp_vs", "dcomp_fs" };
    FILE *f = fopen("shaders.hlsl", "rb");
    if (!f) return 1;
    static char src[1u << 20];
    size_t n = fread(src, 1u, sizeof(src), f);
    fclose(f);
    FILE *o = fopen("shaders_dxbc.inc", "wb");
    if (!o) return 1;
    fprintf(o, "// Made by build-dxbc.c from shaders.hlsl. Don't edit.\n");
    for (size_t i = 0u; i < sizeof(names) / sizeof(names[0]); i++) {
        size_t len = strlen(names[i]);
        ID3DBlob *code = NULL, *why = NULL;
        HRESULT hr = D3DCompile(src, n, "shaders.hlsl", NULL, NULL, names[i], names[i][len - 2u] == 'v' ? "vs_5_0" : "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u, &code, &why);
        if (why) fprintf(stderr, "%s: %s\n", names[i], (const char *)ID3D10Blob_GetBufferPointer(why));
        if (FAILED(hr)) return 1;
        ID3DBlob *slim = NULL;
        if (SUCCEEDED(D3DStripShader(ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code), D3DCOMPILER_STRIP_REFLECTION_DATA | D3DCOMPILER_STRIP_DEBUG_INFO, &slim))) code = slim;
        const unsigned char *p = ID3D10Blob_GetBufferPointer(code);
        size_t bytes = ID3D10Blob_GetBufferSize(code);
        fprintf(o, "static const unsigned char ui_dxbc_%s[%zu] = {", names[i], bytes);
        for (size_t k = 0u; k < bytes; k++) fprintf(o, "%s%u,", k % 32u ? "" : "\n", p[k]);
        fprintf(o, "\n};\n");
        printf("%s %zu bytes\n", names[i], bytes);
    }
    return fclose(o);
}
