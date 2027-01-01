// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// The drawing for recording: the displays into the picture, the pointer over it, and that as
// brightness and colour the way video has it (BT.709). build-record.sh turns this into record_dxbc.inc.
cbuffer Draw : register(b0) {
    float4 place;   // where it goes: left, top, right, bottom, 0 to 1 of the picture
    float4 from;    // what of it: left, top, right, bottom, 0 to 1 of the source
    float4 turn;    // how the source is turned: u = dot(turn.xy, uv), v = dot(turn.zw, uv), about its middle
    float4 tone;    // white and peak of an HDR display; 0 when it isn't one; the pixel size of the picture
};
Texture2D tex : register(t0);
SamplerState smooth_s : register(s0);
SamplerState sharp_s : register(s1);
struct V { float4 at : SV_Position; float2 uv : TEXCOORD0; };

V quad_vs(uint i : SV_VertexID) {
    float2 c = float2(i & 1, i >> 1);
    float2 p = lerp(place.xy, place.zw, c);
    float2 q = lerp(from.xy, from.zw, c) - 0.5;
    V v;
    v.at = float4(p.x * 2 - 1, 1 - p.y * 2, 0, 1);
    v.uv = float2(dot(turn.xy, q), dot(turn.zw, q)) + 0.5;
    return v;
}

float3 encoded(float3 x) { return x <= 0.0031308 ? x * 12.92 : 1.055 * pow(max(x, 1e-6), 1 / 2.4) - 0.055; }

// The same curve as for captures (hdr.blood).
float3 fitted(float3 x, float peak) {
    const float knee = 0.6;
    float3 t = max(x - knee, 0) / (1 - knee);
    float top = (max(peak, 1) - knee) / (1 - knee);
    return x <= knee ? x : min(knee + (1 - knee) * t * (1 + t / (top * top)) / (1 + t), 1);
}

float4 screen_ps(V v) : SV_Target {
    float3 c = tone.w > 0 ? tex.SampleLevel(smooth_s, v.uv, 0).rgb : tex.SampleLevel(sharp_s, v.uv, 0).rgb;
    if (tone.x > 0) c = encoded(fitted(max(c, 0) / tone.x, tone.y));
    return float4(c, 1);
}

// The pointer; its colours already carry its alpha.
float4 pointer_ps(V v) : SV_Target { return tex.SampleLevel(smooth_s, v.uv, 0); }

float luma_ps(V v) : SV_Target {
    float3 c = tex.SampleLevel(sharp_s, v.uv, 0).rgb;
    return (16 + 219 * dot(c, float3(0.2126, 0.7152, 0.0722))) / 255;
}

// One for four pixels, and it sits on the left of them.
float2 chroma_ps(V v) : SV_Target {
    float2 q = v.uv - float2(0.5 * tone.z, 0);
    float3 c = (tex.SampleLevel(smooth_s, q - float2(0.5 * tone.z, 0), 0).rgb + tex.SampleLevel(smooth_s, q + float2(0.5 * tone.z, 0), 0).rgb) * 0.5;
    float y = dot(c, float3(0.2126, 0.7152, 0.0722));
    return (128 + 224 * float2((c.b - y) / 1.8556, (c.r - y) / 1.5748)) / 255;
}
