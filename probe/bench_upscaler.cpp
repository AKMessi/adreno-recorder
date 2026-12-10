#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wrl/client.h>
#include <timeapi.h>

#include <d3d11.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mferror.h>
#include <mftransform.h>
#include <strmif.h>

#include <initguid.h>
#include <codecapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

constexpr UINT kSrcW = 1600, kSrcH = 900;
constexpr UINT kDstW = 1920, kDstH = 1080;

// ============================================================
// Fullscreen Triangle Vertex Shader
// ============================================================
static const char* kFullVS = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut main(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = p;
    return o;
}
)";

// ============================================================
// Resolution-Independent Game + Fine HUD Text + BT.709 Scene Shader
// Renders the exact same UV-space world at 1600x900 (input) and 1920x1080 (ground truth)!
// ============================================================
static const char* kScenePS = R"(
cbuffer FrameCB : register(b0) { uint frameIdx; uint width; uint height; float timeSec; };

float hash21(float2 p) {
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}
float valueNoise(float2 p) {
    float2 i = floor(p); float2 f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(hash21(i), hash21(i + float2(1, 0)), f.x),
                lerp(hash21(i + float2(0, 1)), hash21(i + float2(1, 1)), f.x), f.y);
}
float fbm(float2 p) {
    float v = 0.0, amp = 0.5;
    for (int i = 0; i < 4; ++i) { v += amp * valueNoise(p); p *= 2.03; amp *= 0.5; }
    return v;
}
static const uint kDigits3x5[10] = {
    0x7B6F, 0x2492, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF
};
float drawDigitUV(uint d, float2 p1080, float2 origin, float scale) {
    float2 c = floor((p1080 - origin) / scale);
    if (c.x < 0.0 || c.x >= 3.0 || c.y < 0.0 || c.y >= 5.0) return 0.0;
    int bit = 14 - (int(c.y) * 3 + int(c.x));
    return ((kDigits3x5[d % 10] >> bit) & 1u) ? 1.0 : 0.0;
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    // Canonical 1920x1080 coordinate space so 1600x900 and 1920x1080 match 100% geometrically!
    float2 p = uv * float2(1920.0, 1080.0);

    // 1. Calibrated BT.709 Color Patches [y >= 960]
    if (p.y >= 960.0) {
        int band = int(p.x / 214.0);
        float3 col = float3(0,0,0);
        if (band == 0) col = float3(1,0,0);
        else if (band == 1) col = float3(0,1,0);
        else if (band == 2) col = float3(0,0,1);
        else if (band == 3) col = float3(1,1,0);
        else if (band == 4) col = float3(0,1,1);
        else if (band == 5) col = float3(1,0,1);
        else if (band == 6) col = float3(1,1,1);
        else if (band == 7) col = float3(128.0/255.0, 128.0/255.0, 128.0/255.0);
        return float4(col, 1.0);
    }

    // 2. Smooth dark shadow gradient [840..960]
    if (p.y >= 840.0) {
        float g = p.x / 1920.0;
        float v = saturate(g * 0.35 + 0.025 * sin(uv.x * 20.0 + timeSec * 2.5) * cos(uv.y * 36.0));
        return float4(v * 0.85, v * 0.92, v * 1.10, 1.0);
    }

    // 3. Detailed high-motion gameplay foliage/terrain + sharp architectural diagonal edges
    float2 worldPos = p + float2(timeSec * 360.0, timeSec * 140.0);
    float n1 = fbm(worldPos * 0.015);
    float n2 = fbm(worldPos * 0.06 + float2(13.7, -9.2));
    float3 grass = lerp(float3(0.09, 0.28, 0.08), float3(0.24, 0.56, 0.16), n1);
    float3 rock  = lerp(float3(0.22, 0.20, 0.25), float3(0.55, 0.48, 0.42), n2);
    float3 col = lerp(grass, rock, smoothstep(0.42, 0.62, n1));

    // Moving high-contrast game objects & thin edges
    for (int i = 0; i < 6; ++i) {
        float fi = (float)i;
        float2 center = float2(
            fmod(200.0 + fi * 310.0 + timeSec * (260.0 + fi * 80.0), 1920.0),
            160.0 + fi * 105.0 + 60.0 * sin(timeSec * (2.2 + fi * 0.5) + fi)
        );
        float dist = length(p - center);
        if (dist < 44.0) {
            float ring = smoothstep(39.0, 41.5, dist);
            float3 eCol = float3(0.95 - 0.12 * fi, 0.2 + 0.13 * fi, 0.15 + 0.14 * fi);
            float stripe = (frac((p.x + p.y) / 14.0) > 0.5) ? 1.0 : 0.35;
            col = lerp(eCol * stripe, float3(1.0, 1.0, 1.0), ring);
        }
    }

    // Crisp diagonal wireframe & reticle (reveals aliasing vs sharpness!)
    float2 cOff = p - float2(960.0, 440.0);
    float ang = timeSec * 1.1;
    float ca = cos(ang), sa = sin(ang);
    float2 rot = float2(cOff.x * ca - cOff.y * sa, cOff.x * sa + cOff.y * ca);
    if ((abs(rot.x) < 1.5 && abs(rot.y) < 220.0) || (abs(rot.y) < 1.5 && abs(rot.x) < 220.0)) {
        col = float3(1.0, 1.0, 0.95);
    }

    // 4. Crisp Game HUD Box with fine text & high-contrast edges [24..460, 24..164]
    if (p.x >= 24.0 && p.x < 460.0 && p.y >= 24.0 && p.y < 164.0) {
        if (p.x < 26.5 || p.x >= 457.5 || p.y < 26.5 || p.y >= 161.5) {
            col = float3(0.15, 0.85, 1.0);
        } else {
            col = lerp(col, float3(0.05, 0.06, 0.09), 0.90);
            float txt = 0.0;
            // Medium HUD numbers (scale=5 -> 15x25 px)
            txt = max(txt, drawDigitUV((frameIdx / 1000) % 10, p, float2(44, 42), 5.0));
            txt = max(txt, drawDigitUV((frameIdx / 100) % 10,  p, float2(68, 42), 5.0));
            txt = max(txt, drawDigitUV((frameIdx / 10) % 10,   p, float2(92, 42), 5.0));
            txt = max(txt, drawDigitUV(frameIdx % 10,          p, float2(116, 42), 5.0));
            // Fine HUD digits (scale=2.5 -> 7.5x12.5 px — exact game HUD font size!)
            for (int k = 0; k < 12; ++k) {
                txt = max(txt, drawDigitUV((frameIdx + (uint)k * 3) % 10, p, float2(44.0 + k * 14.0, 92.0), 2.5));
            }
            // Ultra-fine HUD digits (scale=2 -> 6x10 px)
            for (int k = 0; k < 14; ++k) {
                txt = max(txt, drawDigitUV((k * 7 + frameIdx) % 10, p, float2(44.0 + k * 11.0, 126.0), 2.0));
            }
            // Fine vertical stripes (2px pitch & 3px pitch)
            if (p.x >= 280.0 && p.x < 440.0 && p.y >= 42.0 && p.y < 144.0) {
                if (p.y < 90.0) col = (frac(p.x / 4.0) < 0.5) ? float3(0.95, 0.95, 0.95) : float3(0.05, 0.05, 0.05);
                else col = (frac((p.x + p.y) / 6.0) < 0.5) ? float3(1.0, 0.35, 0.2) : float3(0.08, 0.1, 0.14);
            }
            if (txt > 0.5) col = float3(0.98, 0.98, 0.98);
        }
    }
    return float4(saturate(col), 1.0);
}
)";

// ============================================================
// UPSCALER 1: 9-tap Hardware-Bilinear Catmull-Rom Bicubic (zero extra ringing)
// ============================================================
static const char* kCatmullRomPS = R"(
Texture2D<float4> srcTex : register(t0);
SamplerState linSamp : register(s0);
cbuffer ScaleCB : register(b0) { float2 srcSize; float2 invSrcSize; float sharpness; float3 pad; };

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 samplePos = uv * srcSize;
    float2 tc1 = floor(samplePos - 0.5) + 0.5;
    float2 f = samplePos - tc1;
    float2 f2 = f * f;
    float2 f3 = f2 * f;

    float2 w0 = f2 - 0.5 * (f3 + f);
    float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    float2 w3 = 0.5 * (f3 - f2);
    float2 w2 = 1.0 - w0 - w1 - w3;

    float2 w12 = w1 + w2;
    float2 tc0 = (tc1 - 1.0) * invSrcSize;
    float2 tc3 = (tc1 + 2.0) * invSrcSize;
    float2 tc12 = (tc1 + w2 / w12) * invSrcSize;

    float4 result =
        srcTex.SampleLevel(linSamp, float2(tc0.x,  tc0.y),  0) * (w0.x  * w0.y)  +
        srcTex.SampleLevel(linSamp, float2(tc12.x, tc0.y),  0) * (w12.x * w0.y)  +
        srcTex.SampleLevel(linSamp, float2(tc3.x,  tc0.y),  0) * (w3.x  * w0.y)  +
        srcTex.SampleLevel(linSamp, float2(tc0.x,  tc12.y), 0) * (w0.x  * w12.y) +
        srcTex.SampleLevel(linSamp, float2(tc12.x, tc12.y), 0) * (w12.x * w12.y) +
        srcTex.SampleLevel(linSamp, float2(tc3.x,  tc12.y), 0) * (w3.x  * w12.y) +
        srcTex.SampleLevel(linSamp, float2(tc0.x,  tc3.y),  0) * (w0.x  * w3.y)  +
        srcTex.SampleLevel(linSamp, float2(tc12.x, tc3.y),  0) * (w12.x * w3.y)  +
        srcTex.SampleLevel(linSamp, float2(tc3.x,  tc3.y),  0) * (w3.x  * w3.y);

    return float4(saturate(result.rgb), 1.0);
}
)";

// ============================================================
// UPSCALER 2: Single-Pass Lanczos-2 with 2x2 Anti-Ringing Clamp
// ============================================================
static const char* kLanczos2PS = R"(
Texture2D<float4> srcTex : register(t0);
SamplerState ptSamp : register(s0);
cbuffer ScaleCB : register(b0) { float2 srcSize; float2 invSrcSize; float sharpness; float3 pad; };

float lanczos2(float x) {
    x = abs(x);
    if (x < 1e-4) return 1.0;
    if (x >= 2.0) return 0.0;
    const float pi = 3.14159265;
    float px = pi * x;
    return (sin(px) / px) * (sin(px * 0.5) / (px * 0.5));
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 p = uv * srcSize - 0.5;
    int2 base = int2(floor(p));
    float2 f = p - float2(base);

    float wx[4], wy[4];
    [unroll] for (int i = 0; i < 4; ++i) {
        wx[i] = lanczos2(float(i - 1) - f.x);
        wy[i] = lanczos2(float(i - 1) - f.y);
    }

    int2 maxC = int2(srcSize) - 1;
    float3 sum = 0.0;
    float wSum = 0.0;
    float3 minC = 1e9, maxCol = -1e9;

    [unroll] for (int j = 0; j < 4; ++j) {
        int sy = clamp(base.y + j - 1, 0, maxC.y);
        [unroll] for (int i = 0; i < 4; ++i) {
            int sx = clamp(base.x + i - 1, 0, maxC.x);
            float3 c = srcTex.Load(int3(sx, sy, 0)).rgb;
            float w = wx[i] * wy[j];
            sum += c * w;
            wSum += w;
            if ((i == 1 || i == 2) && (j == 1 || j == 2)) {
                minC = min(minC, c);
                maxCol = max(maxCol, c);
            }
        }
    }
    float3 lanc = sum / max(wSum, 1e-5);
    // Soft anti-ringing: blend 70% clamped to 2x2 neighborhood to eliminate white halos on HUD text
    float3 clamped = clamp(lanc, minC, maxCol);
    float3 outC = lerp(lanc, clamped, 0.70);
    return float4(saturate(outC), 1.0);
}
)";

// ============================================================
// UPSCALER 3: Qualcomm Snapdragon Game Super Resolution (SGSR v1) Single-Pass Edge-Directed Shader
// ============================================================
static const char* kSgsrV1PS = R"(
Texture2D<float4> srcTex : register(t0);
SamplerState linSamp : register(s0);
cbuffer ScaleCB : register(b0) { float2 srcSize; float2 invSrcSize; float sharpness; float3 pad; };

float fastLanczos2(float x) {
    float wA = x - 4.0;
    float wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}

float2 weightY(float dx, float dy, float c, float3 data) {
    float std = data.x;
    float2 dir = data.yz;
    float edgeDis = (dx * dir.y) + (dy * dir.x);
    float x = ((dx * dx) + (dy * dy)) + ((edgeDis * edgeDis) * ((clamp(((c * c) * std), 0.0, 1.0) * 0.7) - 1.0));
    float w = fastLanczos2(x);
    return float2(w, w * c);
}

float2 edgeDirection(float4 left, float4 right) {
    float2 dir;
    float RxLz = (right.x + (-left.z));
    float RwLy = (right.w + (-left.y));
    float2 delta;
    delta.x = (RxLz + RwLy);
    delta.y = (RxLz + (-RwLy));
    float lengthInv = rsqrt((delta.x * delta.x + 3.075740e-05) + (delta.y * delta.y));
    dir.x = (delta.x * lengthInv);
    dir.y = (delta.y * lengthInv);
    return dir;
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    // Base chroma from hardware bilinear
    float4 color = srcTex.SampleLevel(linSamp, uv, 0);

    float2 imgCoord = uv * srcSize + float2(-0.5, 0.5);
    float2 imgCoordPixel = floor(imgCoord);
    float2 coord = imgCoordPixel * invSrcSize;
    float2 pl = imgCoord - imgCoordPixel;

    float4 left = srcTex.GatherGreen(linSamp, coord);
    float edgeVote = abs(left.z - left.y) + abs(color.g - left.y) + abs(color.g - left.z);

    if (edgeVote > (4.0 / 255.0)) {
        coord.x += invSrcSize.x;
        float4 right = srcTex.GatherGreen(linSamp, coord + float2(invSrcSize.x, 0.0));
        float4 upDown;
        upDown.xy = srcTex.GatherGreen(linSamp, coord + float2(0.0, -invSrcSize.y)).wz;
        upDown.zw = srcTex.GatherGreen(linSamp, coord + float2(0.0,  invSrcSize.y)).yx;

        float mean = (left.y + left.z + right.x + right.w) * 0.25;
        left -= mean;
        right -= mean;
        upDown -= mean;
        color.w = color.g - mean;

        float sum = (((((abs(left.x) + abs(left.y)) + abs(left.z)) + abs(left.w)) +
                      (((abs(right.x) + abs(right.y)) + abs(right.z)) + abs(right.w))) +
                      (((abs(upDown.x) + abs(upDown.y)) + abs(upDown.z)) + abs(upDown.w)));
        float sumMean = 1.014185e+01 / max(sum, 1e-5);
        float std = (sumMean * sumMean);
        float3 data = float3(std, edgeDirection(left, right));

        float2 aWY = weightY(pl.x, pl.y + 1.0, upDown.x, data);
        aWY += weightY(pl.x - 1.0, pl.y + 1.0, upDown.y, data);
        aWY += weightY(pl.x - 1.0, pl.y - 2.0, upDown.z, data);
        aWY += weightY(pl.x, pl.y - 2.0, upDown.w, data);
        aWY += weightY(pl.x + 1.0, pl.y - 1.0, left.x, data);
        aWY += weightY(pl.x, pl.y - 1.0, left.y, data);
        aWY += weightY(pl.x, pl.y, left.z, data);
        aWY += weightY(pl.x + 1.0, pl.y, left.w, data);
        aWY += weightY(pl.x - 1.0, pl.y - 1.0, right.x, data);
        aWY += weightY(pl.x - 2.0, pl.y - 1.0, right.y, data);
        aWY += weightY(pl.x - 2.0, pl.y, right.z, data);
        aWY += weightY(pl.x - 1.0, pl.y, right.w, data);

        float finalY = aWY.y / max(aWY.x, 1e-5);
        float maxY = max(max(left.y, left.z), max(right.x, right.w));
        float minY = min(min(left.y, left.z), min(right.x, right.w));
        float deltaY = clamp(sharpness * finalY, minY, maxY) - color.w;

        deltaY = clamp(deltaY, -23.0 / 255.0, 23.0 / 255.0);
        color.rgb = saturate(color.rgb + deltaY);
    }
    return float4(color.rgb, 1.0);
}
)";

// ============================================================
// LIGHTWEIGHT 5-TAP MILD RCAS (AMD FidelityFX Robust Contrast Adaptive Sharpening)
// ============================================================
static const char* kRcasPS = R"(
Texture2D<float4> srcTex : register(t0);
cbuffer ScaleCB : register(b0) { float2 srcSize; float2 invSrcSize; float sharpness; float3 pad; };

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    int2 p = int2(pos.xy);
    int2 maxC = int2(srcSize) - 1;
    float3 e = srcTex.Load(int3(p, 0)).rgb;
    float3 b = srcTex.Load(int3(p.x, max(p.y - 1, 0), 0)).rgb;
    float3 d = srcTex.Load(int3(max(p.x - 1, 0), p.y, 0)).rgb;
    float3 f = srcTex.Load(int3(min(p.x + 1, maxC.x), p.y, 0)).rgb;
    float3 h = srcTex.Load(int3(p.x, min(p.y + 1, maxC.y), 0)).rgb;

    // Luma weights (BT.709 approximate)
    float bL = dot(b, float3(0.2126, 0.7152, 0.0722));
    float dL = dot(d, float3(0.2126, 0.7152, 0.0722));
    float eL = dot(e, float3(0.2126, 0.7152, 0.0722));
    float fL = dot(f, float3(0.2126, 0.7152, 0.0722));
    float hL = dot(h, float3(0.2126, 0.7152, 0.0722));

    float mn4L = min(min(bL, dL), min(fL, hL));
    float mx4L = max(max(bL, dL), max(fL, hL));

    float hitMinL = min(mn4L, eL) / max(4.0 * mx4L, 1e-5);
    float hitMaxL = (1.0 - max(mx4L, eL)) / max(4.0 * mn4L - 4.0, -1e-5);
    float lobeL = max(-hitMinL, hitMaxL);
    float lobe = max(-0.1875, min(lobeL, 0.0)) * sharpness;

    float rcpL = 1.0 / (4.0 * lobe + 1.0);
    float3 outC = (lobe * (b + d + f + h) + e) * rcpL;
    return float4(saturate(outC), 1.0);
}
)";

static ComPtr<ID3D11PixelShader> CompilePS(ID3D11Device* dev, const char* src, const char* name) {
    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3DCompile(src, strlen(src), name, nullptr, nullptr, "main", "ps_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (FAILED(hr)) {
        if (err) std::cerr << "PS compile err (" << name << "): " << (char*)err->GetBufferPointer() << "\n";
        return nullptr;
    }
    ComPtr<ID3D11PixelShader> ps;
    dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &ps);
    return ps;
}

static bool DumpBgraToFile(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const std::string& path) {
    D3D11_TEXTURE2D_DESC td{}; tex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &stg))) return false;
    ctx->CopyResource(stg.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    std::ofstream ofs(path, std::ios::binary);
    const uint8_t* p = static_cast<const uint8_t*>(m.pData);
    for (UINT y = 0; y < td.Height; ++y) ofs.write(reinterpret_cast<const char*>(p + y * m.RowPitch), td.Width * 4);
    ctx->Unmap(stg.Get(), 0);
    return true;
}

static bool DumpNv12ToFile(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const std::string& path) {
    D3D11_TEXTURE2D_DESC td{}; tex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &stg))) return false;
    ctx->CopyResource(stg.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    std::ofstream ofs(path, std::ios::binary);
    const uint8_t* p = static_cast<const uint8_t*>(m.pData);
    for (UINT y = 0; y < td.Height; ++y) ofs.write(reinterpret_cast<const char*>(p + y * m.RowPitch), td.Width);
    const uint8_t* uv = p + td.Height * m.RowPitch;
    for (UINT y = 0; y < td.Height / 2; ++y) ofs.write(reinterpret_cast<const char*>(uv + y * m.RowPitch), td.Width);
    ctx->Unmap(stg.Get(), 0);
    return true;
}

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::string outDir = "bench_upscale_out";
    std::filesystem::create_directories(outDir);

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                      D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                      nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);

    ComPtr<ID3DBlob> vsB;
    D3DCompile(kFullVS, strlen(kFullVS), "vs", nullptr, nullptr, "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsB, nullptr);
    ComPtr<ID3D11VertexShader> vs;
    dev->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &vs);

    auto psScene   = CompilePS(dev.Get(), kScenePS, "scene");
    auto psCatmull = CompilePS(dev.Get(), kCatmullRomPS, "catmull");
    auto psLanczos = CompilePS(dev.Get(), kLanczos2PS, "lanczos2");
    auto psSgsr    = CompilePS(dev.Get(), kSgsrV1PS, "sgsr_v1");
    auto psRcas    = CompilePS(dev.Get(), kRcasPS, "rcas");
    if (!psScene || !psCatmull || !psLanczos || !psSgsr || !psRcas) return 1;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ComPtr<ID3D11SamplerState> linSamp;
    dev->CreateSamplerState(&sd, &linSamp);

    D3D11_BUFFER_DESC cbd{32, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    dev->CreateBuffer(&cbd, nullptr, &cb);

    auto makeTex = [&](UINT w, UINT h, DXGI_FORMAT fmt, UINT bind) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = bind;
        ComPtr<ID3D11Texture2D> t;
        dev->CreateTexture2D(&td, nullptr, &t);
        return t;
    };

    auto srcTex900   = makeTex(kSrcW, kSrcH, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto gtTex1080   = makeTex(kDstW, kDstH, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto midTexA     = makeTex(kDstW, kDstH, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto midTexB     = makeTex(kDstW, kDstH, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto outNv12     = makeTex(kDstW, kDstH, DXGI_FORMAT_NV12, D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER);

    ComPtr<ID3D11RenderTargetView> rtv900, rtvGt, rtvA, rtvB;
    ComPtr<ID3D11ShaderResourceView> srv900, srvA;
    dev->CreateRenderTargetView(srcTex900.Get(), nullptr, &rtv900);
    dev->CreateRenderTargetView(gtTex1080.Get(), nullptr, &rtvGt);
    dev->CreateRenderTargetView(midTexA.Get(), nullptr, &rtvA);
    dev->CreateRenderTargetView(midTexB.Get(), nullptr, &rtvB);
    dev->CreateShaderResourceView(srcTex900.Get(), nullptr, &srv900);
    dev->CreateShaderResourceView(midTexA.Get(), nullptr, &srvA);

    // D3D11 VideoProcessors: (A) Direct 1600x900 -> 1920x1080 NV12, (B) 1:1 1920x1080 -> 1920x1080 NV12
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoContext1> vctx1;
    dev.As(&vdev); ctx.As(&vctx); ctx.As(&vctx1);

    auto makeVp = [&](UINT inW, UINT inH, ComPtr<ID3D11VideoProcessorEnumerator>& e, ComPtr<ID3D11VideoProcessor>& vp) {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC d{};
        d.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        d.InputFrameRate = {60, 1}; d.InputWidth = inW; d.InputHeight = inH;
        d.OutputFrameRate = {60, 1}; d.OutputWidth = kDstW; d.OutputHeight = kDstH;
        d.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
        vdev->CreateVideoProcessorEnumerator(&d, &e);
        vdev->CreateVideoProcessor(e.Get(), 0, &vp);
        vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
        if (vctx1) {
            vctx1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        }
        RECT sr = {0, 0, (LONG)inW, (LONG)inH};
        RECT dr = {0, 0, (LONG)kDstW, (LONG)kDstH};
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &sr);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dr);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &dr);
    };

    ComPtr<ID3D11VideoProcessorEnumerator> vpEnumScale, vpEnum1to1;
    ComPtr<ID3D11VideoProcessor> vpScale, vp1to1;
    makeVp(kSrcW, kSrcH, vpEnumScale, vpScale);
    makeVp(kDstW, kDstH, vpEnum1to1, vp1to1);

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{}; ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{}; ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> inView900, inViewA, inViewB;
    ComPtr<ID3D11VideoProcessorOutputView> outViewScale, outView1to1;
    vdev->CreateVideoProcessorInputView(srcTex900.Get(), vpEnumScale.Get(), &ivd, &inView900);
    vdev->CreateVideoProcessorInputView(midTexA.Get(), vpEnum1to1.Get(), &ivd, &inViewA);
    vdev->CreateVideoProcessorInputView(midTexB.Get(), vpEnum1to1.Get(), &ivd, &inViewB);
    vdev->CreateVideoProcessorOutputView(outNv12.Get(), vpEnumScale.Get(), &ovd, &outViewScale);
    vdev->CreateVideoProcessorOutputView(outNv12.Get(), vpEnum1to1.Get(), &ovd, &outView1to1);

    auto drawScene = [&](ID3D11RenderTargetView* rtv, UINT w, UINT h, UINT32 f) {
        struct CB { UINT32 f, w, h; float t; float p[4]; };
        D3D11_MAPPED_SUBRESOURCE m{};
        ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
        auto* d = static_cast<CB*>(m.pData);
        d->f = f; d->w = w; d->h = h; d->t = f / 60.0f;
        ctx->Unmap(cb.Get(), 0);
        D3D11_VIEWPORT vp3d{0, 0, (float)w, (float)h, 0, 1};
        ctx->RSSetViewports(1, &vp3d);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(psScene.Get(), nullptr, 0);
        ID3D11Buffer* cbs[] = {cb.Get()};
        ctx->PSSetConstantBuffers(0, 1, cbs);
        ctx->Draw(3, 0);
        ID3D11RenderTargetView* nRtv = nullptr; ctx->OMSetRenderTargets(1, &nRtv, nullptr);
    };

    auto runShader = [&](ID3D11PixelShader* ps, ID3D11ShaderResourceView* srv, ID3D11RenderTargetView* rtv,
                         UINT srcW, UINT srcH, UINT dstW, UINT dstH, float sharp) {
        struct SCB { float sw, sh, isw, ish, sharp, p0, p1, p2; };
        D3D11_MAPPED_SUBRESOURCE m{};
        ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
        auto* d = static_cast<SCB*>(m.pData);
        d->sw = (float)srcW; d->sh = (float)srcH; d->isw = 1.0f / srcW; d->ish = 1.0f / srcH; d->sharp = sharp;
        ctx->Unmap(cb.Get(), 0);
        D3D11_VIEWPORT vp3d{0, 0, (float)dstW, (float)dstH, 0, 1};
        ctx->RSSetViewports(1, &vp3d);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ID3D11Buffer* cbs[] = {cb.Get()}; ctx->PSSetConstantBuffers(0, 1, cbs);
        ID3D11ShaderResourceView* srvs[] = {srv}; ctx->PSSetShaderResources(0, 1, srvs);
        ID3D11SamplerState* smps[] = {linSamp.Get()}; ctx->PSSetSamplers(0, 1, smps);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* nSrv = nullptr; ctx->PSSetShaderResources(0, 1, &nSrv);
        ID3D11RenderTargetView* nRtv = nullptr; ctx->OMSetRenderTargets(1, &nRtv, nullptr);
    };

    // Render frame #60 at 1600x900 (source) and 1920x1080 (exact ground truth)
    drawScene(srcTex900.Get() ? rtv900.Get() : nullptr, kSrcW, kSrcH, 60);
    drawScene(rtvGt.Get(), kDstW, kDstH, 60);
    DumpBgraToFile(dev.Get(), ctx.Get(), gtTex1080.Get(), outDir + "\\gt_1080p.bgra");

    // GPU Hardware Timestamp Queries (3-deep ring to avoid pipeline stalls during timing)
    constexpr int kQ = 4;
    ComPtr<ID3D11Query> qDisj[kQ], qT0[kQ], qT1[kQ], qT2[kQ];
    D3D11_QUERY_DESC qdd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC qtd{D3D11_QUERY_TIMESTAMP, 0};
    for (int i = 0; i < kQ; ++i) {
        dev->CreateQuery(&qdd, &qDisj[i]);
        dev->CreateQuery(&qtd, &qT0[i]);
        dev->CreateQuery(&qtd, &qT1[i]);
        dev->CreateQuery(&qtd, &qT2[i]);
    }

    struct Mode { const char* id; int kind; float sharp; };
    Mode modes[] = {
        {"1_VP_OptimalQuality",       0, 0.0f},
        {"2_HLSL_CatmullRom",         1, 0.0f},
        {"3_HLSL_Lanczos2_AntiRing",  2, 0.0f},
        {"4_HLSL_SGSR_v1_Sharp1.0",   3, 1.0f},
        {"5_HLSL_SGSR_v1_Sharp1.5",   3, 1.5f},
        {"6_HLSL_CatmullRom_RCAS25",  4, 0.25f},
        {"7_HLSL_CatmullRom_RCAS45",  4, 0.45f},
    };

    std::cout << "=== ADRENO X1-45 GPU UPSCALER BENCHMARK (1600x900 -> 1920x1080 NV12 BT.709) ===\n";
    std::cout << std::left << std::setw(28) << "Method"
              << " | " << std::setw(11) << "Scale GPUms"
              << " | " << std::setw(11) << "Total GPUms"
              << " | " << std::setw(9) << "P99 Total\n";
    std::cout << std::string(70, '-') << "\n";

    std::ofstream csv(outDir + "\\upscaler_bench.csv");
    csv << "id,scale_ms,total_ms,p99_ms,nv12_path\n";

    for (const auto& m : modes) {
        std::vector<double> scaleMs, totalMs;
        constexpr int kWarm = 30;
        constexpr int kIters = 240;

        for (int it = 0; it < kWarm + kIters; ++it) {
            int qi = it % kQ;
            if (it >= kQ) {
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disj{};
                while (ctx->GetData(qDisj[qi].Get(), &disj, sizeof(disj), 0) == S_FALSE) SwitchToThread();
                UINT64 t0 = 0, t1 = 0, t2 = 0;
                ctx->GetData(qT0[qi].Get(), &t0, sizeof(t0), 0);
                ctx->GetData(qT1[qi].Get(), &t1, sizeof(t1), 0);
                ctx->GetData(qT2[qi].Get(), &t2, sizeof(t2), 0);
                if (!disj.Disjoint && disj.Frequency > 0 && it >= kWarm + kQ) {
                    scaleMs.push_back(double(t1 - t0) * 1000.0 / double(disj.Frequency));
                    totalMs.push_back(double(t2 - t0) * 1000.0 / double(disj.Frequency));
                }
            }

            ctx->Begin(qDisj[qi].Get());
            ctx->End(qT0[qi].Get());

            if (m.kind == 0) {
                ctx->End(qT1[qi].Get());
                D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = inView900.Get();
                vctx->VideoProcessorBlt(vpScale.Get(), outViewScale.Get(), it, 1, &st);
            } else if (m.kind == 1) {
                runShader(psCatmull.Get(), srv900.Get(), rtvA.Get(), kSrcW, kSrcH, kDstW, kDstH, m.sharp);
                ctx->End(qT1[qi].Get());
                D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = inViewA.Get();
                vctx->VideoProcessorBlt(vp1to1.Get(), outView1to1.Get(), it, 1, &st);
            } else if (m.kind == 2) {
                runShader(psLanczos.Get(), srv900.Get(), rtvA.Get(), kSrcW, kSrcH, kDstW, kDstH, m.sharp);
                ctx->End(qT1[qi].Get());
                D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = inViewA.Get();
                vctx->VideoProcessorBlt(vp1to1.Get(), outView1to1.Get(), it, 1, &st);
            } else if (m.kind == 3) {
                runShader(psSgsr.Get(), srv900.Get(), rtvA.Get(), kSrcW, kSrcH, kDstW, kDstH, m.sharp);
                ctx->End(qT1[qi].Get());
                D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = inViewA.Get();
                vctx->VideoProcessorBlt(vp1to1.Get(), outView1to1.Get(), it, 1, &st);
            } else if (m.kind == 4) {
                runShader(psCatmull.Get(), srv900.Get(), rtvA.Get(), kSrcW, kSrcH, kDstW, kDstH, 0.0f);
                runShader(psRcas.Get(), srvA.Get(), rtvB.Get(), kDstW, kDstH, kDstW, kDstH, m.sharp);
                ctx->End(qT1[qi].Get());
                D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = inViewB.Get();
                vctx->VideoProcessorBlt(vp1to1.Get(), outView1to1.Get(), it, 1, &st);
            }

            ctx->End(qT2[qi].Get());
            ctx->End(qDisj[qi].Get());
            ctx->Flush();
        }
        // Drain final queries
        for (int i = 0; i < kQ; ++i) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disj{};
            while (ctx->GetData(qDisj[i].Get(), &disj, sizeof(disj), 0) == S_FALSE) SwitchToThread();
        }

        auto avg = [](const std::vector<double>& v) {
            double s = 0; for (double x : v) s += x; return v.empty() ? 0.0 : s / v.size();
        };
        std::sort(totalMs.begin(), totalMs.end());
        double sAvg = avg(scaleMs);
        double tAvg = avg(totalMs);
        double tP99 = totalMs.empty() ? 0.0 : totalMs[static_cast<size_t>(totalMs.size() * 0.99)];

        std::string nvPath = outDir + "\\" + m.id + ".nv12";
        DumpNv12ToFile(dev.Get(), ctx.Get(), outNv12.Get(), nvPath);

        std::cout << std::left << std::setw(28) << m.id
                  << " | " << std::fixed << std::setprecision(3) << std::setw(11) << sAvg
                  << " | " << std::setw(11) << tAvg
                  << " | " << std::setw(9) << tP99 << "\n";
        csv << m.id << "," << sAvg << "," << tAvg << "," << tP99 << "," << nvPath << "\n";
    }

    CoUninitialize();
    return 0;
}
