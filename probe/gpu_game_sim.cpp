#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wrl/client.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>

using Microsoft::WRL::ComPtr;

static const char* kVS = R"(
struct Out { float4 p : SV_Position; float2 uv : TEXCOORD0; };
Out main(uint vid : SV_VertexID) {
    Out o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.p = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = p;
    return o;
}
)";

// 3D animated scene + crisp pixel-shader 5x7 HUD text/digits + exact BT.709 calibration patches
static const char* kPS = R"(
cbuffer CB : register(b0) { float t; uint frame; uint w; uint h; };

float hash(float2 p) {
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}
float noise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(hash(i), hash(i + float2(1,0)), f.x),
                lerp(hash(i + float2(0,1)), hash(i + float2(1,1)), f.x), f.y);
}
float fbm(float2 p) {
    float v = 0.0, a = 0.5;
    for (int i = 0; i < 5; ++i) { v += a * noise(p); p *= 2.04; a *= 0.5; }
    return v;
}

// 5x7 bitmap glyphs packed as 35-bit masks across two uints (row 0 = top, bit 4..0 = left..right)
bool sampleGlyph(uint code, int gx, int gy) {
    if (gx < 0 || gx >= 5 || gy < 0 || gy >= 7) return false;
    uint rowBits = 0;
    // Digits 0-9, letters F,P,S,H,A,M,O,X,G,R,V,colon,slash,space
    if (code == 0) { uint r[7]={14,17,19,21,25,17,14}; rowBits=r[gy]; }
    else if (code == 1) { uint r[7]={4,12,4,4,4,4,14}; rowBits=r[gy]; }
    else if (code == 2) { uint r[7]={14,17,1,6,8,16,31}; rowBits=r[gy]; }
    else if (code == 3) { uint r[7]={14,17,1,6,1,17,14}; rowBits=r[gy]; }
    else if (code == 4) { uint r[7]={2,6,10,18,31,2,2}; rowBits=r[gy]; }
    else if (code == 5) { uint r[7]={31,16,30,1,1,17,14}; rowBits=r[gy]; }
    else if (code == 6) { uint r[7]={6,8,16,30,17,17,14}; rowBits=r[gy]; }
    else if (code == 7) { uint r[7]={31,1,2,4,8,8,8}; rowBits=r[gy]; }
    else if (code == 8) { uint r[7]={14,17,17,14,17,17,14}; rowBits=r[gy]; }
    else if (code == 9) { uint r[7]={14,17,17,15,1,2,12}; rowBits=r[gy]; }
    else if (code == 10) { uint r[7]={31,16,16,30,16,16,16}; rowBits=r[gy]; } // F
    else if (code == 11) { uint r[7]={30,17,17,30,16,16,16}; rowBits=r[gy]; } // P
    else if (code == 12) { uint r[7]={15,16,16,14,1,1,30}; rowBits=r[gy]; }   // S
    else if (code == 13) { uint r[7]={17,17,17,31,17,17,17}; rowBits=r[gy]; } // H
    else if (code == 14) { uint r[7]={17,17,10,4,10,17,17}; rowBits=r[gy]; }  // X
    else if (code == 15) { uint r[7]={14,17,16,23,17,17,14}; rowBits=r[gy]; } // G
    else if (code == 16) { uint r[7]={30,17,17,30,20,18,17}; rowBits=r[gy]; } // R
    else if (code == 17) { uint r[7]={0,4,4,0,4,4,0}; rowBits=r[gy]; }        // :
    else if (code == 18) { uint r[7]={1,2,2,4,8,8,16}; rowBits=r[gy]; }       // /
    else return false;
    return ((rowBits >> (4 - gx)) & 1) != 0;
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    int px = int(pos.x);
    int py = int(pos.y);

    // 1. Animated 3D tunnel / terrain gameplay background
    float2 p = (uv - 0.5) * float2(float(w) / max(float(h), 1.0), 1.0);
    float ang = atan2(p.y, p.x);
    float rad = max(length(p), 0.02);
    float2 tex = float2(ang * 3.0 + sin(t * 0.7), 1.4 / rad + t * 2.8);
    float n1 = fbm(tex * 2.5);
    float n2 = fbm(tex * 5.2 + float2(t * 0.9, -t * 1.1));
    float3 col = lerp(float3(0.06, 0.14, 0.28), float3(0.85, 0.42, 0.14), n1);
    col = lerp(col, float3(0.18, 0.78, 0.52), smoothstep(0.45, 0.75, n2));
    col *= saturate(rad * 1.4);

    // Subtle 1px diagonal geometry test grid in center-left for sharpness check
    if (px >= 80 && px < 420 && py >= 220 && py < 460) {
        col = float3(0.08, 0.10, 0.14);
        if (((px + py) % 24) == 0 || ((px - py + 1000) % 24) == 0) col = float3(0.92, 0.95, 1.0);
        if (px == 80 || px == 419 || py == 220 || py == 459) col = float3(0.30, 0.65, 1.0);
    }

    // Sweeping motion bars (tests 60 FPS frame pacing smoothness)
    float barX = fmod(t * 720.0, float(w));
    if (abs(pos.x - barX) < 10.0) col = float3(1.0, 1.0, 1.0);
    float barY = fmod(t * 360.0, float(h));
    if (abs(pos.y - barY) < 3.0) col = float3(0.15, 0.95, 1.0);

    // 2. Crisp Top-Left Game HUD Panel (shows exact live resolution e.g. 1600X900 or 1920X1200 + FPS:60)
    if (px >= 24 && px < 520 && py >= 24 && py < 126) {
        col = float3(0.05, 0.06, 0.09);
        if (px == 24 || px == 519 || py == 24 || py == 125) col = float3(0.25, 0.78, 1.0);

        // Row 1 (scale=3): "FPS:60  HP:100/100"
        int scale = 3;
        int rx = px - 42;
        int ry = py - 40;
        if (ry >= 0 && ry < 7 * scale && rx >= 0) {
            int chIdx = rx / (6 * scale);
            int gx = (rx % (6 * scale)) / scale;
            int gy = ry / scale;
            uint row1[16] = {10,11,12,17,6,0, 99, 13,11,17,1,0,0,18,1,0};
            if (chIdx >= 0 && chIdx < 16 && sampleGlyph(row1[chIdx], gx, gy)) {
                col = (chIdx < 6) ? float3(0.20, 1.0, 0.45) : float3(1.0, 0.92, 0.25);
            }
        }
        // Row 2 (scale=3): exact current width x height (e.g. "1600X900  SGSR")
        int ry2 = py - 82;
        if (ry2 >= 0 && ry2 < 7 * scale && rx >= 0) {
            int chIdx = rx / (6 * scale);
            int gx = (rx % (6 * scale)) / scale;
            int gy = ry2 / scale;
            uint dW3 = (w / 1000) % 10, dW2 = (w / 100) % 10, dW1 = (w / 10) % 10, dW0 = w % 10;
            uint dH3 = (h / 1000) % 10, dH2 = (h / 100) % 10, dH1 = (h / 10) % 10, dH0 = h % 10;
            uint row2[16] = {dW3, dW2, dW1, dW0, 14, (h >= 1000 ? dH3 : 99), dH2, dH1, dH0, 99, 12, 15, 12, 16, 99, 99};
            if (chIdx >= 0 && chIdx < 16 && sampleGlyph(row2[chIdx], gx, gy)) {
                col = float3(1.0, 1.0, 1.0);
            }
        }
    }

    // 3. Exact BT.709 Color Accuracy Patches in Bottom-Right (72x72 each, aligned away from borders)
    int patchBaseX = int(w) - 480;
    int patchBaseY = int(h) - 110;
    if (py >= patchBaseY && py < patchBaseY + 72 && px >= patchBaseX && px < patchBaseX + 432) {
        int idx = (px - patchBaseX) / 72;
        if (idx == 0) col = float3(1.0, 0.0, 0.0);         // Pure Red   (255,   0,   0)
        else if (idx == 1) col = float3(0.0, 1.0, 0.0);    // Pure Green (  0, 255,   0)
        else if (idx == 2) col = float3(0.0, 0.0, 1.0);    // Pure Blue  (  0,   0, 255)
        else if (idx == 3) col = float3(1.0, 1.0, 1.0);    // Pure White (255, 255, 255)
        else if (idx == 4) col = float3(128.0/255.0, 128.0/255.0, 128.0/255.0); // Mid Gray
        else if (idx == 5) col = float3(0.0, 0.0, 0.0);    // Pure Black (  0,   0,   0)
    }

    // 4. Crisp 4px bright frame border right at edges (lets verification prove zero cropping / exact letterbox!)
    if (px < 4 || px >= int(w) - 4 || py < 4 || py >= int(h) - 4) {
        col = float3(0.10, 0.85, 1.0);
    }

    return float4(saturate(col), 1.0);
}
)";

int main(int argc, char** argv) {
    int runSec = 10;
    uint32_t winW = 1920;
    uint32_t winH = 1200;
    bool switchMid = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--switch-mid") == 0) {
            switchMid = true;
        } else if (i == 1) {
            runSec = atoi(argv[i]);
        } else if (i == 2) {
            winW = static_cast<uint32_t>(atoi(argv[i]));
        } else if (i == 3) {
            winH = static_cast<uint32_t>(atoi(argv[i]));
        }
    }
    if (runSec < 2) runSec = 2;
    if (winW < 320) winW = 1600;
    if (winH < 240) winH = 900;

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AdrenoGameSimWnd";
    RegisterClassExW(&wc);

    std::wstring title = L"AdrenoTestScene " + std::to_wstring(winW) + L"x" + std::to_wstring(winH);
    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, title.c_str(),
                                WS_POPUP | WS_VISIBLE, 0, 0,
                                static_cast<int>(winW), static_cast<int>(winH),
                                nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetWindowPos(hwnd, HWND_TOP, 0, 0, static_cast<int>(winW), static_cast<int>(winH), SWP_SHOWWINDOW);
    UpdateWindow(hwnd);

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = winW;
    sd.BufferDesc.Height = winH;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain> sc;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                             nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx))) {
        return 1;
    }

    auto makeRtv = [&](ComPtr<ID3D11RenderTargetView>& outRtv) {
        outRtv.Reset();
        ComPtr<ID3D11Texture2D> bb;
        if (SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) {
            dev->CreateRenderTargetView(bb.Get(), nullptr, &outRtv);
        }
    };

    ComPtr<ID3D11RenderTargetView> rtv;
    makeRtv(rtv);

    ComPtr<ID3DBlob> vb, pb, errBlob;
    if (FAILED(D3DCompile(kVS, strlen(kVS), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vb, &errBlob))) {
        if (errBlob) fprintf(stderr, "VS err: %s\n", (char*)errBlob->GetBufferPointer());
        return 2;
    }
    if (FAILED(D3DCompile(kPS, strlen(kPS), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &pb, &errBlob))) {
        if (errBlob) fprintf(stderr, "PS err: %s\n", (char*)errBlob->GetBufferPointer());
        return 3;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps);

    D3D11_BUFFER_DESC bd{16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    dev->CreateBuffer(&bd, nullptr, &cb);

    LARGE_INTEGER freq{}, t0{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    uint32_t curW = winW, curH = winH;
    int switchPhase = 0;

    auto doResize = [&](uint32_t newW, uint32_t newH) {
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        rtv.Reset();
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, static_cast<int>(newW), static_cast<int>(newH), SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (SUCCEEDED(sc->ResizeBuffers(2, newW, newH, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
            curW = newW;
            curH = newH;
            makeRtv(rtv);
            printf("GAME_SIM_RESIZE: %ux%u\n", curW, curH);
            fflush(stdout);
        }
    };

    uint32_t frame = 0;
    double lastSecMark = 0.0;
    uint32_t secFrames = 0;
    while (true) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        QueryPerformanceCounter(&now);
        double el = double(now.QuadPart - t0.QuadPart) / double(freq.QuadPart);
        if (el >= runSec) break;

        // Mid-recording resolution switch test: 1920x1200 -> 1600x900 (at 3.5s) -> 1920x1200 (at 7.5s)
        if (switchMid) {
            if (switchPhase == 0 && el >= 3.5) {
                switchPhase = 1;
                doResize(1600, 900);
            } else if (switchPhase == 1 && el >= 7.5) {
                switchPhase = 2;
                doResize(1920, 1200);
            }
        }

        struct CBData { float t; uint32_t f, w, h; };
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            auto* d = reinterpret_cast<CBData*>(m.pData);
            d->t = static_cast<float>(el); d->f = frame; d->w = curW; d->h = curH;
            ctx->Unmap(cb.Get(), 0);
        }
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(curW), static_cast<float>(curH), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* rtvs[] = {rtv.Get()};
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11Buffer* cbs[] = {cb.Get()};
        ctx->PSSetConstantBuffers(0, 1, cbs);
        ctx->Draw(3, 0);
        // SyncInterval=2 on 120Hz monitor => locked 60 FPS VSync gameplay!
        sc->Present(2, 0);
        ++frame;
        ++secFrames;
        if (el - lastSecMark >= 1.0) {
            printf("GAME_SIM t=%04.1fs res=%ux%u game_fps=%.1f\n", el, curW, curH, secFrames / (el - lastSecMark));
            fflush(stdout);
            lastSecMark = el;
            secFrames = 0;
        }
    }
    DestroyWindow(hwnd);
    return 0;
}
