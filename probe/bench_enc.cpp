#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wrl/client.h>
#include <timeapi.h>
#include <psapi.h>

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
#include <pdh.h>
#include <pdhmsg.h>

#include <initguid.h>
#include <codecapi.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

static std::string HrStr(HRESULT hr) {
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return buf;
}

static std::string WideToUtf8(const wchar_t* w) {
    if (!w) return "";
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return "";
    std::string out(len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
    return out;
}

// ============================================================
// Deterministic High-Motion + Fine-Text + Gradient + BT.709 Color Patch Shader
// ============================================================
static const char* kSceneVS = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VSOut main(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = p;
    return o;
}
)";

static const char* kScenePS = R"(
cbuffer FrameCB : register(b0) {
    uint frameIdx;
    uint width;
    uint height;
    float timeSec;
};

float hash21(float2 p) {
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}

float valueNoise(float2 p) {
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + float2(1, 0));
    float c = hash21(i + float2(0, 1));
    float d = hash21(i + float2(1, 1));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float fbm(float2 p) {
    float v = 0.0;
    float amp = 0.5;
    for (int i = 0; i < 4; ++i) {
        v += amp * valueNoise(p);
        p *= 2.03;
        amp *= 0.5;
    }
    return v;
}

// 5x7 crisp bitmap digits 0..9 packed into uint (35 bits across 2 uints -> use 3x5 packed in 15 bits)
static const uint kDigits3x5[10] = {
    0x7B6F, // 0: 111 101 101 101 111
    0x2492, // 1: 010 010 010 010 010
    0x73E7, // 2: 111 001 111 100 111
    0x73CF, // 3: 111 001 111 001 111
    0x5BC9, // 4: 101 101 111 001 001
    0x79CF, // 5: 111 100 111 001 111
    0x79EF, // 6: 111 100 111 101 111
    0x7249, // 7: 111 001 010 010 010
    0x7BEF, // 8: 111 101 111 101 111
    0x7BCF  // 9: 111 101 111 001 111
};

float drawDigit(uint d, int2 localPx, int scale) {
    int2 c = localPx / scale;
    if (c.x < 0 || c.x >= 3 || c.y < 0 || c.y >= 5) return 0.0;
    int bit = 14 - (c.y * 3 + c.x);
    return ((kDigits3x5[d % 10] >> bit) & 1u) ? 1.0 : 0.0;
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    int2 px = int2(pos.xy);
    float2 res = float2(width, height);

    // 1. Bottom calibrated BT.709 color patches (y in [960..1080])
    if (px.y >= 960) {
        int band = px.x / 214; // 9 patches across 1920
        float3 col = float3(0, 0, 0);
        if (band == 0) col = float3(1.0, 0.0, 0.0);       // Pure Red
        else if (band == 1) col = float3(0.0, 1.0, 0.0);  // Pure Green
        else if (band == 2) col = float3(0.0, 0.0, 1.0);  // Pure Blue
        else if (band == 3) col = float3(1.0, 1.0, 0.0);  // Yellow
        else if (band == 4) col = float3(0.0, 1.0, 1.0);  // Cyan
        else if (band == 5) col = float3(1.0, 0.0, 1.0);  // Magenta
        else if (band == 6) col = float3(1.0, 1.0, 1.0);  // White
        else if (band == 7) col = float3(128.0/255.0, 128.0/255.0, 128.0/255.0); // Mid Gray
        else col = float3(0.0, 0.0, 0.0);                 // Pure Black
        return float4(col, 1.0);
    }

    // 2. Smooth dark-to-mid gradient bar (y in [840..960]) to stress banding/macroblocking
    if (px.y >= 840) {
        float g = (float)px.x / 1919.0;
        float darkGrad = g * 0.35; // Dark shadow gradient 0..35% (hardest for encoders!)
        // Subtle slow-moving wave inside dark gradient
        float wave = 0.03 * sin(uv.x * 20.0 + timeSec * 3.0) * cos(uv.y * 40.0);
        float v = saturate(darkGrad + wave);
        float3 col = float3(v * 0.85, v * 0.92, v * 1.10);
        return float4(col, 1.0);
    }

    // 3. Main high-motion gameplay simulation area (y in [0..840]):
    // Fast panning detailed terrain/foliage texture + fine high-contrast structures + moving objects
    float2 scroll = float2(timeSec * 420.0, timeSec * 170.0);
    float2 worldPos = float2(px) + scroll;

    // Multi-frequency organic foliage / terrain detail
    float n1 = fbm(worldPos * 0.015);
    float n2 = fbm(worldPos * 0.065 + float2(13.7, -9.2));
    float micro = valueNoise(worldPos * 0.25);

    // Rich colorful game-like palette
    float3 grass = lerp(float3(0.09, 0.28, 0.08), float3(0.24, 0.56, 0.16), n1);
    float3 rock  = lerp(float3(0.22, 0.20, 0.25), float3(0.55, 0.48, 0.42), n2);
    float3 col   = lerp(grass, rock, smoothstep(0.42, 0.62, n1));
    col *= (0.75 + 0.5 * micro);

    // Moving high-contrast geometric "game entities" & particles
    for (int i = 0; i < 6; ++i) {
        float fi = (float)i;
        float2 center = float2(
            fmod(200.0 + fi * 310.0 + timeSec * (300.0 + fi * 90.0), 1920.0),
            120.0 + fi * 115.0 + 70.0 * sin(timeSec * (2.5 + fi * 0.6) + fi)
        );
        float2 d = float2(px) - center;
        float dist = length(d);
        if (dist < 42.0) {
            float ring = smoothstep(38.0, 40.0, dist);
            float3 eCol = float3(0.95 - 0.12 * fi, 0.2 + 0.13 * fi, 0.15 + 0.14 * fi);
            // Crisp diagonal stripes inside entity
            float stripe = ((int(d.x + d.y + frameIdx * 2) & 8) != 0) ? 1.0 : 0.35;
            col = lerp(eCol * stripe, float3(1.0, 1.0, 1.0), ring);
        }
    }

    // Fine 1px/2px moving grid lines (tests ringing & sharpness)
    int gx = (px.x + int(timeSec * 240.0)) % 128;
    int gy = (px.y + int(timeSec * 120.0)) % 128;
    if (gx == 0 || gy == 0) {
        col = lerp(col, float3(0.95, 0.95, 0.2), 0.75);
    }

    // Rotating crisp wireframe reticle in center
    float2 cOff = float2(px) - float2(960.0, 420.0);
    float ang = timeSec * 1.8;
    float ca = cos(ang), sa = sin(ang);
    float2 rot = float2(cOff.x * ca - cOff.y * sa, cOff.x * sa + cOff.y * ca);
    if ((abs(rot.x) < 1.2 && abs(rot.y) < 180.0) || (abs(rot.y) < 1.2 && abs(rot.x) < 180.0)) {
        col = float3(1.0, 1.0, 1.0);
    }

    // 4. Static crisp HUD box in top-left (tests fine UI text readability & chroma bleed)
    if (px.x >= 24 && px.x < 420 && px.y >= 24 && px.y < 140) {
        // Dark translucent HUD panel with 2px bright cyan border
        if (px.x < 26 || px.x >= 418 || px.y < 26 || px.y >= 138) {
            col = float3(0.15, 0.85, 1.0);
        } else {
            col = lerp(col, float3(0.05, 0.06, 0.09), 0.86);
            // Draw 4-digit frame counter at scale=4 (12x20 px per digit) and fine scale=2 (6x10 px)
            uint d0 = (frameIdx / 1000) % 10;
            uint d1 = (frameIdx / 100) % 10;
            uint d2 = (frameIdx / 10) % 10;
            uint d3 = frameIdx % 10;
            int2 pBig = px - int2(48, 44);
            float txt = 0.0;
            txt = max(txt, drawDigit(d0, pBig - int2(0, 0), 5));
            txt = max(txt, drawDigit(d1, pBig - int2(24, 0), 5));
            txt = max(txt, drawDigit(d2, pBig - int2(48, 0), 5));
            txt = max(txt, drawDigit(d3, pBig - int2(72, 0), 5));

            // Fine small 10px tall HUD numbers (tests fine text sharpness!)
            int2 pSmall = px - int2(48, 92);
            for (int k = 0; k < 10; ++k) {
                uint dig = (frameIdx + (uint)k * 3) % 10;
                txt = max(txt, drawDigit(dig, pSmall - int2(k * 10, 0), 2));
            }
            // Ultra-fine 1px alternating white/black vertical bars for sharpness test
            if (px.x >= 260 && px.x < 390 && px.y >= 44 && px.y < 118) {
                if (px.y < 80) {
                    col = ((px.x & 1) == 0) ? float3(1, 1, 1) : float3(0, 0, 0);
                } else {
                    col = (((px.x / 2) & 1) == 0) ? float3(1.0, 0.25, 0.25) : float3(0.1, 0.1, 0.1);
                }
            }
            if (txt > 0.5) col = float3(0.98, 0.98, 0.98);
        }
    }

    return float4(saturate(col), 1.0);
}
)";

// ============================================================
// PDH GPU Engine Sampler (3D, VideoProcessing, VideoEncode)
// ============================================================
class PdhGpuMonitor {
public:
    bool Init() {
        Close();
        if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) return false;
        PdhAddEnglishCounterW(query_, L"\\GPU Engine(*)\\Utilization Percentage", 0, &cAll_);
        PdhCollectQueryData(query_);
        return true;
    }
    void Close() {
        if (query_) {
            PdhCloseQuery(query_);
            query_ = nullptr;
            cAll_ = nullptr;
        }
    }
    ~PdhGpuMonitor() { Close(); }

    struct Sample { double gpu3d = 0, vp = 0, enc = 0; };

    Sample Collect() {
        Sample s{};
        if (!query_ || !cAll_) return s;
        if (PdhCollectQueryData(query_) != ERROR_SUCCESS) return s;
        DWORD bufSize = 0, itemCount = 0;
        PDH_STATUS st = PdhGetFormattedCounterArrayW(cAll_, PDH_FMT_DOUBLE, &bufSize, &itemCount, nullptr);
        if (st != PDH_MORE_DATA || bufSize == 0) return s;
        std::vector<uint8_t> buf(bufSize);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buf.data());
        if (PdhGetFormattedCounterArrayW(cAll_, PDH_FMT_DOUBLE, &bufSize, &itemCount, items) != ERROR_SUCCESS) return s;
        for (DWORD i = 0; i < itemCount; ++i) {
            if (items[i].FmtValue.CStatus != ERROR_SUCCESS && items[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) continue;
            double v = items[i].FmtValue.doubleValue;
            if (v <= 0.0 || !items[i].szName) continue;
            if (wcsstr(items[i].szName, L"engtype_3D")) s.gpu3d += v;
            else if (wcsstr(items[i].szName, L"engtype_VideoProcessing")) s.vp += v;
            else if (wcsstr(items[i].szName, L"engtype_VideoEncode")) s.enc += v;
            else if (wcsstr(items[i].szName, L"engtype_VideoCodec")) s.enc += v;
        }
        return s;
    }

private:
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER cAll_ = nullptr;
};

// Async event waiter with timeout so driver quirks never deadlock
class TimedEventHelper : public IMFAsyncCallback {
public:
    TimedEventHelper() { ev_ = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
    ~TimedEventHelper() { if (ev_) CloseHandle(ev_); }
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IMFAsyncCallback) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult* res) override {
        std::lock_guard<std::mutex> lk(mtx_);
        lastRes_ = res;
        SetEvent(ev_);
        return S_OK;
    }

    HRESULT GetEventWithTimeout(IMFMediaEventGenerator* gen, DWORD timeoutMs, IMFMediaEvent** ppEv) {
        *ppEv = nullptr;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            lastRes_.Reset();
            ResetEvent(ev_);
        }
        HRESULT hr = gen->BeginGetEvent(this, nullptr);
        if (FAILED(hr)) return hr;
        DWORD w = WaitForSingleObject(ev_, timeoutMs);
        if (w != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        ComPtr<IMFAsyncResult> res;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            res = lastRes_;
            lastRes_.Reset();
        }
        return gen->EndGetEvent(res.Get(), ppEv);
    }

private:
    std::atomic<ULONG> ref_{1};
    HANDLE ev_ = nullptr;
    std::mutex mtx_;
    ComPtr<IMFAsyncResult> lastRes_;
};

// ============================================================
// Tracked Surface Pool (6 GPU textures, zero CPU copy!)
// ============================================================
struct SurfacePool {
    static constexpr int kPoolSize = 6;
    ComPtr<ID3D11Texture2D> textures[kPoolSize];
    ComPtr<ID3D11VideoProcessorOutputView> views[kPoolSize];
    std::mutex mtx;
    std::condition_variable cv;
    bool inUse[kPoolSize] = {};

    class ReleaseCallback : public IMFAsyncCallback {
    public:
        ReleaseCallback(SurfacePool* p, int idx) : pool_(p), idx_(idx) {}
        STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
            if (riid == IID_IUnknown || riid == IID_IMFAsyncCallback) {
                *ppv = static_cast<IMFAsyncCallback*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
        STDMETHODIMP_(ULONG) Release() override {
            ULONG r = --ref_;
            if (r == 0) delete this;
            return r;
        }
        STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
        STDMETHODIMP Invoke(IMFAsyncResult*) override {
            pool_->ReleaseSlot(idx_);
            return S_OK;
        }
    private:
        std::atomic<ULONG> ref_{1};
        SurfacePool* pool_;
        int idx_;
    };

    bool Init(ID3D11Device* dev, ID3D11VideoDevice* vdev, ID3D11VideoProcessorEnumerator* vpEnum,
              UINT w, UINT h, DXGI_FORMAT fmt, UINT& chosenBindFlags) {
        UINT candidates[] = {
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER,
            D3D11_BIND_RENDER_TARGET
        };
        for (UINT bf : candidates) {
            bool ok = true;
            for (int i = 0; i < kPoolSize; ++i) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = w;
                td.Height = h;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = fmt;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = bf;
                td.MiscFlags = 0;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, &textures[i]))) {
                    ok = false; break;
                }
                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC vd{};
                vd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                vd.Texture2D.MipSlice = 0;
                if (FAILED(vdev->CreateVideoProcessorOutputView(textures[i].Get(), vpEnum, &vd, &views[i]))) {
                    ok = false; break;
                }
                inUse[i] = false;
            }
            if (ok) {
                chosenBindFlags = bf;
                return true;
            }
            for (int i = 0; i < kPoolSize; ++i) { textures[i].Reset(); views[i].Reset(); }
        }
        return false;
    }

    int AcquireSlot(int timeoutMs = 200) {
        std::unique_lock<std::mutex> lk(mtx);
        auto pred = [&]() {
            for (int i = 0; i < kPoolSize; ++i) if (!inUse[i]) return true;
            return false;
        };
        if (!cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), pred)) return -1;
        for (int i = 0; i < kPoolSize; ++i) {
            if (!inUse[i]) {
                inUse[i] = true;
                return i;
            }
        }
        return -1;
    }

    void ReleaseSlot(int idx) {
        {
            std::lock_guard<std::mutex> lk(mtx);
            inUse[idx] = false;
        }
        cv.notify_one();
    }
};

// ============================================================
// Benchmark Config & Result
// ============================================================
struct BenchConfig {
    std::string id;
    GUID codec;          // MFVideoFormat_H264 or MFVideoFormat_HEVC
    bool tenBit = false; // P010 + Main10 if true
    UINT32 rcMode = eAVEncCommonRateControlMode_Quality;
    bool useFrameTypeQP = false;
    UINT32 quality = 85;
    UINT32 qpI = 18, qpP = 20, qpB = 22;
    UINT32 meanBitrate = 25000000;
    UINT32 maxBitrate = 50000000;
    UINT32 minQP = 0;
    UINT32 maxQP = 51;
    UINT32 qvs = 100;
    UINT32 gop = 120;
    UINT32 bFrames = 0;
    UINT32 maxRefs = 2;
};

struct BenchResult {
    std::string id;
    bool ok = false;
    std::string err;
    std::string mftName;
    UINT32 readRC = 99, readQVS = 99, readGOP = 0, readB = 99, readMinQP = 0, readMaxQP = 0;
    UINT64 readFrameQP = 0;
    UINT32 readMeanBR = 0, readMaxBR = 0;
    int framesIn = 0;
    int framesOut = 0;
    int keyframes = 0;
    int dropped = 0;
    double elapsedSec = 0;
    double achievedFps = 0;
    double avgBitrateMbps = 0;
    double mbPerMin = 0;
    double cpuPct = 0;
    double gpu3dPct = 0;
    double gpuVpPct = 0;
    double gpuEncPct = 0;
    double ramMB = 0;
    std::string outPath;
};

static UINT64 FileTimeToU64(const FILETIME& ft) {
    return (static_cast<UINT64>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

// ============================================================
// GPU Scene Renderer
// ============================================================
struct GpuScene {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Texture2D> bgraTex;
    ComPtr<ID3D11RenderTargetView> bgraRtv;
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoContext1> vctx1;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> vp;
    ComPtr<ID3D11VideoProcessorInputView> bgraVpInView;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    UINT resetToken = 0;

    bool Init() {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        D3D_FEATURE_LEVEL fl{};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                     nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx))) {
            return false;
        }
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

        if (FAILED(MFCreateDXGIDeviceManager(&resetToken, &dxgiMgr))) return false;
        if (FAILED(dxgiMgr->ResetDevice(dev.Get(), resetToken))) return false;

        ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
        if (FAILED(D3DCompile(kSceneVS, strlen(kSceneVS), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &errBlob))) {
            if (errBlob) std::cerr << "VS err: " << (char*)errBlob->GetBufferPointer() << "\n";
            return false;
        }
        if (FAILED(D3DCompile(kScenePS, strlen(kScenePS), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, &errBlob))) {
            if (errBlob) std::cerr << "PS err: " << (char*)errBlob->GetBufferPointer() << "\n";
            return false;
        }
        if (FAILED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs))) return false;
        if (FAILED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps))) return false;

        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &cb))) return false;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = 1920; td.Height = 1080; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &bgraTex))) return false;
        if (FAILED(dev->CreateRenderTargetView(bgraTex.Get(), nullptr, &bgraRtv))) return false;

        if (FAILED(dev.As(&vdev))) return false;
        if (FAILED(ctx.As(&vctx))) return false;
        ctx.As(&vctx1);

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc{};
        vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        vpDesc.InputFrameRate = {60, 1};
        vpDesc.InputWidth = 1920; vpDesc.InputHeight = 1080;
        vpDesc.OutputFrameRate = {60, 1};
        vpDesc.OutputWidth = 1920; vpDesc.OutputHeight = 1080;
        vpDesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
        if (FAILED(vdev->CreateVideoProcessorEnumerator(&vpDesc, &vpEnum))) return false;
        if (FAILED(vdev->CreateVideoProcessor(vpEnum.Get(), 0, &vp))) return false;

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        if (FAILED(vdev->CreateVideoProcessorInputView(bgraTex.Get(), vpEnum.Get(), &ivd, &bgraVpInView))) return false;

        // Configure exact BT.709 RGB Full -> YCbCr Studio conversion, no auto-processing
        vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
        if (vctx1) {
            vctx1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        }
        RECT rc = {0, 0, 1920, 1080};
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &rc);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &rc);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &rc);
        return true;
    }

    void RenderAndConvert(UINT32 frameIdx, ID3D11VideoProcessorOutputView* outView) {
        struct CBData { UINT32 f, w, h; float t; };
        D3D11_MAPPED_SUBRESOURCE map{};
        if (SUCCEEDED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
            auto* d = reinterpret_cast<CBData*>(map.pData);
            d->f = frameIdx; d->w = 1920; d->h = 1080; d->t = frameIdx / 60.0f;
            ctx->Unmap(cb.Get(), 0);
        }

        D3D11_VIEWPORT vp3d = {0, 0, 1920, 1080, 0, 1};
        ctx->RSSetViewports(1, &vp3d);
        ID3D11RenderTargetView* rtvs[] = {bgraRtv.Get()};
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11Buffer* cbs[] = {cb.Get()};
        ctx->PSSetConstantBuffers(0, 1, cbs);
        ctx->Draw(3, 0);

        ID3D11RenderTargetView* nullRtv[] = {nullptr};
        ctx->OMSetRenderTargets(1, nullRtv, nullptr);

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = bgraVpInView.Get();
        vctx->VideoProcessorBlt(vp.Get(), outView, frameIdx, 1, &stream);
        ctx->Flush();
    }

    bool DumpReferenceRaw(const std::string& path, int numFrames) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 1920; td.Height = 1080; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging))) return false;

        std::ofstream ofs(path, std::ios::binary);
        if (!ofs) return false;
        for (int f = 0; f < numFrames; ++f) {
            struct CBData { UINT32 f, w, h; float t; };
            D3D11_MAPPED_SUBRESOURCE map{};
            if (SUCCEEDED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
                auto* d = reinterpret_cast<CBData*>(map.pData);
                d->f = f; d->w = 1920; d->h = 1080; d->t = f / 60.0f;
                ctx->Unmap(cb.Get(), 0);
            }
            D3D11_VIEWPORT vp3d = {0, 0, 1920, 1080, 0, 1};
            ctx->RSSetViewports(1, &vp3d);
            ID3D11RenderTargetView* rtvs[] = {bgraRtv.Get()};
            ctx->OMSetRenderTargets(1, rtvs, nullptr);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->IASetInputLayout(nullptr);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ctx->PSSetShader(ps.Get(), nullptr, 0);
            ID3D11Buffer* cbs[] = {cb.Get()};
            ctx->PSSetConstantBuffers(0, 1, cbs);
            ctx->Draw(3, 0);
            ID3D11RenderTargetView* nullRtv[] = {nullptr};
            ctx->OMSetRenderTargets(1, nullRtv, nullptr);

            ctx->CopyResource(staging.Get(), bgraTex.Get());
            D3D11_MAPPED_SUBRESOURCE rmap{};
            if (SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &rmap))) {
                const uint8_t* src = reinterpret_cast<const uint8_t*>(rmap.pData);
                for (int y = 0; y < 1080; ++y) {
                    ofs.write(reinterpret_cast<const char*>(src + y * rmap.RowPitch), 1920 * 4);
                }
                ctx->Unmap(staging.Get(), 0);
            }
        }
        return true;
    }
};

static BenchResult RunBenchmark(GpuScene& scene, PdhGpuMonitor& pdh, const BenchConfig& cfg,
                                const std::string& outDir, int totalFrames = 600) {
    (void)pdh;
    BenchResult res{};
    res.id = cfg.id;
    std::string ext = (cfg.codec == MFVideoFormat_H264) ? ".h264" : ".h265";
    res.outPath = outDir + "\\" + cfg.id + ext;

    // 1. Strictly enumerate QCOM hardware encoder MFT
    MFT_REGISTER_TYPE_INFO outInfo = {MFMediaType_Video, cfg.codec};
    IMFActivate** ppAct = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                           MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                           nullptr, &outInfo, &ppAct, &count);
    if (FAILED(hr) || count == 0) {
        res.err = "No HW MFT found: " + HrStr(hr);
        return res;
    }

    ComPtr<IMFActivate> chosenAct;
    for (UINT32 i = 0; i < count; ++i) {
        WCHAR* nm = nullptr; UINT32 len = 0;
        ppAct[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nm, &len);
        std::string sName = WideToUtf8(nm);
        CoTaskMemFree(nm);
        if (!chosenAct && sName.find("QCOM") != std::string::npos) {
            chosenAct = ppAct[i];
            res.mftName = sName;
        }
        ppAct[i]->Release();
    }
    CoTaskMemFree(ppAct);
    if (!chosenAct) {
        res.err = "No QCOM Hardware Encoder MFT matched!";
        return res;
    }

    ComPtr<IMFTransform> mft;
    hr = chosenAct->ActivateObject(IID_PPV_ARGS(&mft));
    if (FAILED(hr)) { res.err = "ActivateObject failed: " + HrStr(hr); return res; }

    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(mft->GetAttributes(&attrs))) {
        attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    }
    hr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(scene.dxgiMgr.Get()));
    if (FAILED(hr)) { res.err = "SET_D3D_MANAGER failed: " + HrStr(hr); return res; }

    // 2. Apply ALL ICodecAPI parameters BEFORE SetOutputType (CRITICAL QCOM DRIVER RULE!)
    ComPtr<ICodecAPI> api;
    if (FAILED(mft.As(&api))) { res.err = "QI ICodecAPI failed"; return res; }

    auto setUI4 = [&](const GUID& g, UINT32 val) {
        VARIANT v{}; v.vt = VT_UI4; v.ulVal = val;
        api->SetValue(&g, &v);
    };
    auto setUI8 = [&](const GUID& g, UINT64 val) {
        VARIANT v{}; v.vt = VT_UI8; v.ullVal = val;
        api->SetValue(&g, &v);
    };
    auto setBool = [&](const GUID& g, bool val) {
        VARIANT v{}; v.vt = VT_BOOL; v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
        api->SetValue(&g, &v);
    };

    setUI4(CODECAPI_AVEncCommonRateControlMode, cfg.rcMode);
    setUI4(CODECAPI_AVEncCommonQualityVsSpeed, cfg.qvs);
    setUI4(CODECAPI_AVEncMPVGOPSize, cfg.gop);
    setUI4(CODECAPI_AVEncMPVDefaultBPictureCount, cfg.bFrames);
    setUI4(CODECAPI_AVEncVideoMaxNumRefFrame, cfg.maxRefs);
    setBool(CODECAPI_AVEncCommonLowLatency, false);
    setBool(CODECAPI_AVLowLatencyMode, false);
    if (cfg.codec == MFVideoFormat_H264) {
        setBool(CODECAPI_AVEncH264CABACEnable, true);
    }

    if (cfg.rcMode == eAVEncCommonRateControlMode_Quality) {
        if (cfg.useFrameTypeQP) {
            UINT64 packed = static_cast<UINT64>(cfg.qpI) |
                            (static_cast<UINT64>(cfg.qpP) << 16) |
                            (static_cast<UINT64>(cfg.qpB) << 32);
            setUI8(CODECAPI_AVEncVideoEncodeFrameTypeQP, packed);
        } else {
            setUI4(CODECAPI_AVEncCommonQuality, cfg.quality);
        }
    } else {
        setUI4(CODECAPI_AVEncCommonMeanBitRate, cfg.meanBitrate);
        setUI4(CODECAPI_AVEncCommonMaxBitRate, cfg.maxBitrate);
        if (cfg.minQP > 0) setUI4(CODECAPI_AVEncVideoMinQP, cfg.minQP);
        if (cfg.maxQP < 51) setUI4(CODECAPI_AVEncVideoMaxQP, cfg.maxQP);
    }

    // 3. SetOutputType (commits PRE-SetOutputType ICodecAPI settings on QCOM!)
    ComPtr<IMFMediaType> outMt;
    MFCreateMediaType(&outMt);
    outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outMt->SetGUID(MF_MT_SUBTYPE, cfg.codec);
    MFSetAttributeSize(outMt.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
    MFSetAttributeRatio(outMt.Get(), MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(outMt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    outMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    outMt->SetUINT32(MF_MT_AVG_BITRATE, cfg.meanBitrate);
    if (cfg.codec == MFVideoFormat_H264) {
        outMt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        outMt->SetUINT32(MF_MT_MPEG2_LEVEL, eAVEncH264VLevel4_2);
    } else {
        outMt->SetUINT32(MF_MT_MPEG2_PROFILE, cfg.tenBit ? eAVEncH265VProfile_Main_420_10 : eAVEncH265VProfile_Main_420_8);
        outMt->SetUINT32(MF_MT_MPEG2_LEVEL, eAVEncH265VLevel4_1);
    }
    outMt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    outMt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    outMt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    outMt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = mft->SetOutputType(0, outMt.Get(), 0);
    if (FAILED(hr)) { res.err = "SetOutputType failed: " + HrStr(hr); return res; }

    // 4. SetInputType (NV12 or P010)
    ComPtr<IMFMediaType> inMt;
    MFCreateMediaType(&inMt);
    inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inMt->SetGUID(MF_MT_SUBTYPE, cfg.tenBit ? MFVideoFormat_P010 : MFVideoFormat_NV12);
    MFSetAttributeSize(inMt.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
    MFSetAttributeRatio(inMt.Get(), MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(inMt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    inMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    inMt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    inMt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    inMt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    inMt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = mft->SetInputType(0, inMt.Get(), 0);
    if (FAILED(hr)) { res.err = "SetInputType failed: " + HrStr(hr); return res; }

    // Re-apply dynamic QP/Quality after SetInputType if Quality mode (just in case SetOutputType reset QP!)
    if (cfg.rcMode == eAVEncCommonRateControlMode_Quality) {
        if (cfg.useFrameTypeQP) {
            UINT64 packed = static_cast<UINT64>(cfg.qpI) |
                            (static_cast<UINT64>(cfg.qpP) << 16) |
                            (static_cast<UINT64>(cfg.qpB) << 32);
            setUI8(CODECAPI_AVEncVideoEncodeFrameTypeQP, packed);
        } else {
            setUI4(CODECAPI_AVEncCommonQuality, cfg.quality);
        }
    } else {
        setUI4(CODECAPI_AVEncCommonMaxBitRate, cfg.maxBitrate);
    }

    // Read back committed values
    auto getUI4 = [&](const GUID& g) -> UINT32 {
        VARIANT v{}; VariantInit(&v);
        UINT32 r = 0xFFFFFFFF;
        if (SUCCEEDED(api->GetValue(&g, &v))) r = v.ulVal;
        VariantClear(&v);
        return r;
    };
    auto getUI8 = [&](const GUID& g) -> UINT64 {
        VARIANT v{}; VariantInit(&v);
        UINT64 r = 0;
        if (SUCCEEDED(api->GetValue(&g, &v))) r = v.ullVal;
        VariantClear(&v);
        return r;
    };
    res.readRC = getUI4(CODECAPI_AVEncCommonRateControlMode);
    res.readQVS = getUI4(CODECAPI_AVEncCommonQualityVsSpeed);
    res.readGOP = getUI4(CODECAPI_AVEncMPVGOPSize);
    res.readB = getUI4(CODECAPI_AVEncMPVDefaultBPictureCount);
    res.readMinQP = getUI4(CODECAPI_AVEncVideoMinQP);
    res.readMaxQP = getUI4(CODECAPI_AVEncVideoMaxQP);
    res.readFrameQP = getUI8(CODECAPI_AVEncVideoEncodeFrameTypeQP);
    res.readMeanBR = getUI4(CODECAPI_AVEncCommonMeanBitRate);
    res.readMaxBR = getUI4(CODECAPI_AVEncCommonMaxBitRate);

    // 5. Init 6-surface GPU ring buffer
    SurfacePool pool;
    UINT chosenBF = 0;
    if (!pool.Init(scene.dev.Get(), scene.vdev.Get(), scene.vpEnum.Get(),
                   1920, 1080, cfg.tenBit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12, chosenBF)) {
        res.err = "SurfacePool init failed";
        return res;
    }

    // Output file
    std::ofstream ofs(res.outPath, std::ios::binary);
    if (!ofs) { res.err = "Cannot open output file"; return res; }

    ComPtr<IMFMediaEventGenerator> evGen;
    if (FAILED(mft.As(&evGen))) { res.err = "QI IMFMediaEventGenerator failed"; return res; }

    MFT_OUTPUT_STREAM_INFO outStreamInfo{};
    mft->GetOutputStreamInfo(0, &outStreamInfo);
    bool mftProvidesSamples = (outStreamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    // Background GPU/RAM sampler during the run (opens fresh PDH query after encode starts!)
    std::atomic<bool> running{true};
    std::vector<PdhGpuMonitor::Sample> gpuSamples;
    double peakRamMB = 0.0;
    std::thread monThread([&]() {
        PdhGpuMonitor localPdh;
        Sleep(800); // let MFT create its VideoEncode engine instance first!
        if (!running.load()) return;
        localPdh.Init();
        while (running.load()) {
            Sleep(500);
            if (!running.load()) break;
            gpuSamples.push_back(localPdh.Collect());
            PROCESS_MEMORY_COUNTERS pmc{};
            if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
                double mb = pmc.WorkingSetSize / (1024.0 * 1024.0);
                if (mb > peakRamMB) peakRamMB = mb;
            }
        }
    });

    LARGE_INTEGER qpcFreq{}, qpcStart{};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    FILETIME ftCreate0{}, ftExit0{}, ftKern0{}, ftUser0{};
    GetProcessTimes(GetCurrentProcess(), &ftCreate0, &ftExit0, &ftKern0, &ftUser0);

    const double frameIntervalSec = 1.0 / 60.0;
    const LONGLONG frameDur100ns = 166667; // 10,000,000 / 60
    uint64_t totalBytes = 0;
    int sentFrames = 0;
    int outFrames = 0;
    int keyframes = 0;
    int lateFrames = 0;
    bool draining = false;

    ComPtr<TimedEventHelper> evHelper;
    evHelper.Attach(new TimedEventHelper());

    while (true) {
        ComPtr<IMFMediaEvent> ev;
        hr = evHelper->GetEventWithTimeout(evGen.Get(), 3000, &ev);
        if (FAILED(hr)) {
            res.err = "GetEvent failed/timeout (" + HrStr(hr) + ") at in=" + std::to_string(sentFrames)
                      + " out=" + std::to_string(outFrames) + " drain=" + (draining ? "1" : "0");
            break;
        }
        MediaEventType met = MEUnknown;
        ev->GetType(&met);

        if (met == METransformNeedInput) {
            if (sentFrames < totalFrames) {
                // Pace to real-time 60 FPS using QPC
                double targetSec = sentFrames * frameIntervalSec;
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                double elapsed = double(now.QuadPart - qpcStart.QuadPart) / double(qpcFreq.QuadPart);
                if (elapsed < targetSec) {
                    double waitMs = (targetSec - elapsed) * 1000.0;
                    if (waitMs > 1.5) Sleep(static_cast<DWORD>(waitMs - 1.0));
                    do {
                        QueryPerformanceCounter(&now);
                        elapsed = double(now.QuadPart - qpcStart.QuadPart) / double(qpcFreq.QuadPart);
                    } while (elapsed < targetSec);
                } else if (elapsed > targetSec + frameIntervalSec * 1.5) {
                    ++lateFrames;
                }

                int slot = pool.AcquireSlot(500);
                if (slot < 0) {
                    res.err = "Surface pool starvation (all 6 textures busy >500ms)";
                    break;
                }

                scene.RenderAndConvert(static_cast<UINT32>(sentFrames), pool.views[slot].Get());

                ComPtr<IMFTrackedSample> tracked;
                hr = MFCreateTrackedSample(&tracked);
                ComPtr<IMFSample> sample;
                if (SUCCEEDED(hr)) {
                    tracked.As(&sample);
                    auto* cbObj = new SurfacePool::ReleaseCallback(&pool, slot);
                    tracked->SetAllocator(cbObj, nullptr);
                    cbObj->Release();
                } else {
                    MFCreateSample(&sample);
                    pool.ReleaseSlot(slot);
                }

                ComPtr<IMFMediaBuffer> buf;
                hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), pool.textures[slot].Get(), 0, FALSE, &buf);
                if (FAILED(hr)) { res.err = "MFCreateDXGISurfaceBuffer failed: " + HrStr(hr); break; }
                ComPtr<IMF2DBuffer> buf2d;
                if (SUCCEEDED(buf.As(&buf2d))) {
                    DWORD len = 0;
                    if (SUCCEEDED(buf2d->GetContiguousLength(&len))) buf->SetCurrentLength(len);
                }
                sample->AddBuffer(buf.Get());
                sample->SetSampleTime(static_cast<LONGLONG>(sentFrames) * frameDur100ns);
                sample->SetSampleDuration(frameDur100ns);

                hr = mft->ProcessInput(0, sample.Get(), 0);
                if (FAILED(hr)) { res.err = "ProcessInput failed: " + HrStr(hr); break; }
                ++sentFrames;
            } else if (!draining) {
                draining = true;
                mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
            }
        } else if (met == METransformHaveOutput) {
            MFT_OUTPUT_DATA_BUFFER odb{};
            odb.dwStreamID = 0;
            ComPtr<IMFSample> allocSample;
            if (!mftProvidesSamples) {
                MFCreateSample(&allocSample);
                ComPtr<IMFMediaBuffer> mb;
                MFCreateMemoryBuffer(std::max<DWORD>(outStreamInfo.cbSize, 1024 * 1024), &mb);
                allocSample->AddBuffer(mb.Get());
                odb.pSample = allocSample.Get();
            }
            DWORD status = 0;
            hr = mft->ProcessOutput(0, 1, &odb, &status);
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                ComPtr<IMFMediaType> newOut;
                if (SUCCEEDED(mft->GetOutputAvailableType(0, 0, &newOut))) {
                    mft->SetOutputType(0, newOut.Get(), 0);
                }
            } else if (SUCCEEDED(hr) && odb.pSample) {
                ComPtr<IMFSample> outS;
                if (mftProvidesSamples) outS.Attach(odb.pSample);
                else outS = odb.pSample;

                UINT32 isKey = MFGetAttributeUINT32(outS.Get(), MFSampleExtension_CleanPoint, 0);
                if (isKey) ++keyframes;
                ++outFrames;

                ComPtr<IMFMediaBuffer> contig;
                if (SUCCEEDED(outS->ConvertToContiguousBuffer(&contig))) {
                    BYTE* pData = nullptr;
                    DWORD maxLen = 0, curLen = 0;
                    if (SUCCEEDED(contig->Lock(&pData, &maxLen, &curLen))) {
                        ofs.write(reinterpret_cast<const char*>(pData), curLen);
                        totalBytes += curLen;
                        contig->Unlock();
                    }
                }
            }
            if (odb.pEvents) odb.pEvents->Release();
        } else if (met == METransformDrainComplete) {
            break;
        } else if (met == MEError) {
            HRESULT evHr = E_FAIL;
            ev->GetStatus(&evHr);
            res.err = "MFT MEError: " + HrStr(evHr);
            break;
        }
    }

    LARGE_INTEGER qpcEnd{};
    QueryPerformanceCounter(&qpcEnd);
    FILETIME ftCreate1{}, ftExit1{}, ftKern1{}, ftUser1{};
    GetProcessTimes(GetCurrentProcess(), &ftCreate1, &ftExit1, &ftKern1, &ftUser1);

    running.store(false);
    monThread.join();
    ofs.close();

    ComPtr<IMFShutdown> shut;
    if (SUCCEEDED(mft.As(&shut))) shut->Shutdown();
    chosenAct->ShutdownObject();

    double wallSec = double(qpcEnd.QuadPart - qpcStart.QuadPart) / double(qpcFreq.QuadPart);
    double procCpuSec = (double(FileTimeToU64(ftKern1) - FileTimeToU64(ftKern0)) +
                         double(FileTimeToU64(ftUser1) - FileTimeToU64(ftUser0))) / 1e7;

    res.framesIn = sentFrames;
    res.framesOut = outFrames;
    res.keyframes = keyframes;
    res.dropped = lateFrames;
    res.elapsedSec = wallSec;
    res.achievedFps = (wallSec > 0) ? (outFrames / wallSec) : 0.0;
    double clipDurSec = outFrames / 60.0;
    res.avgBitrateMbps = (clipDurSec > 0) ? ((totalBytes * 8.0) / clipDurSec / 1e6) : 0.0;
    res.mbPerMin = (res.avgBitrateMbps * 60.0) / 8.0;
    res.cpuPct = (wallSec > 0) ? (procCpuSec / (wallSec * 8.0) * 100.0) : 0.0; // % of 8-core Oryon CPU
    res.ramMB = peakRamMB;

    if (!gpuSamples.empty()) {
        double s3 = 0, sv = 0, se = 0;
        for (const auto& gs : gpuSamples) { s3 += gs.gpu3d; sv += gs.vp; se += gs.enc; }
        res.gpu3dPct = s3 / gpuSamples.size();
        res.gpuVpPct = sv / gpuSamples.size();
        res.gpuEncPct = se / gpuSamples.size();
    }

    res.ok = res.err.empty() && outFrames >= totalFrames - 2;
    return res;
}

int main(int argc, char** argv) {
    bool diagMode = (argc > 1 && std::string(argv[1]) == "--diag");
    bool extraMode = (argc > 1 && std::string(argv[1]) == "--extra");
    bool skipRef = (argc > 1 && std::string(argv[1]) == "--no-ref");

    timeBeginPeriod(1);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    std::string outDir = "bench_out";
    std::filesystem::create_directories(outDir);

    GpuScene scene;
    if (!scene.Init()) {
        std::cerr << "GpuScene init failed!\n";
        return 1;
    }
    PdhGpuMonitor pdh;
    pdh.Init();

    int numFrames = diagMode ? 120 : 600; // 2s for quick diag, 10s for full benchmark
    std::vector<BenchConfig> configs;
    if (extraMode) {
        configs = {
            {"X1_HEVC_Qual95_QP18",      MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,            false, 95, 0,0,0, 50000000, 90000000, 0, 51, 100, 120, 0, 2},
            {"X2_HEVC_Qual100_QP16",     MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,            false, 100,0,0,0, 60000000,100000000, 0, 51, 100, 120, 0, 2},
            {"X3_H264_Qual100_QP16",     MFVideoFormat_H264, false, eAVEncCommonRateControlMode_Quality,            false, 100,0,0,0, 60000000,100000000, 0, 51, 100, 120, 0, 2},
            {"X4_HEVC_CQP26_I24P26",     MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,            true,   0, 24,26,28, 25000000, 50000000, 0, 51, 100, 120, 0, 2},
            {"X5_HEVC_PVBR18M_32M",      MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_PeakConstrainedVBR, false,  0, 0,0,0, 18000000, 32000000, 0, 51, 100, 120, 0, 2},
        };
    } else if (diagMode) {
        configs = {
            {"D1_H264_PVBR_B0_NoQP",      MFVideoFormat_H264, false, eAVEncCommonRateControlMode_PeakConstrainedVBR, false, 0, 0,0,0, 35000000, 60000000, 0, 51, 100, 120, 0, 2},
            {"D2_H264_PVBR_B1_NoQP",      MFVideoFormat_H264, false, eAVEncCommonRateControlMode_PeakConstrainedVBR, false, 0, 0,0,0, 35000000, 60000000, 0, 51, 100, 120, 1, 2},
            {"D3_H264_PVBR_B0_MinMaxQP",  MFVideoFormat_H264, false, eAVEncCommonRateControlMode_PeakConstrainedVBR, false, 0, 0,0,0, 35000000, 60000000, 14, 32, 100, 120, 0, 2},
            {"D4_H264_UVBR_B0",           MFVideoFormat_H264, false, eAVEncCommonRateControlMode_UnconstrainedVBR,   false, 0, 0,0,0, 35000000, 60000000, 0, 51, 100, 120, 0, 2},
            {"D5_H264_UVBR_B1",           MFVideoFormat_H264, false, eAVEncCommonRateControlMode_UnconstrainedVBR,   false, 0, 0,0,0, 35000000, 60000000, 0, 51, 100, 120, 1, 2},
            {"D6_HEVC_Qual85_B0",         MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,            false, 85, 0,0,0, 30000000, 60000000, 0, 51, 100, 120, 0, 2},
            {"D7_HEVC_PVBR_B0",           MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_PeakConstrainedVBR, false, 0, 0,0,0, 16000000, 30000000, 0, 51, 100, 120, 0, 2},
            {"D8_HEVC_UVBR_B0",           MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_UnconstrainedVBR,   false, 0, 0,0,0, 16000000, 30000000, 0, 51, 100, 120, 0, 2},
            {"D9_HEVC_UVBR_B1",           MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_UnconstrainedVBR,   false, 0, 0,0,0, 16000000, 30000000, 0, 51, 100, 120, 1, 2},
            {"D10_HEVC10_Qual85_B0",      MFVideoFormat_HEVC, true,  eAVEncCommonRateControlMode_Quality,            false, 85, 0,0,0, 30000000, 60000000, 0, 51, 100, 120, 0, 2},
        };
    } else {
        configs = {
            // --- GROUP A: ULTRA candidates (H.264 vs HEVC at maximum sustainable fidelity) ---
            {"U1_H264_Qual90_QVS100",    MFVideoFormat_H264, false, eAVEncCommonRateControlMode_Quality,          false, 90, 0,0,0, 40000000, 80000000, 0, 51, 100, 120, 0, 2},
            {"U2_H264_CQP18_QVS100",     MFVideoFormat_H264, false, eAVEncCommonRateControlMode_Quality,          true,   0, 17,19,21, 40000000, 80000000, 0, 51, 100, 120, 0, 2},
            {"U3_H264_UVBR35M_QVS100",   MFVideoFormat_H264, false, eAVEncCommonRateControlMode_UnconstrainedVBR, false,  0, 0,0,0, 35000000, 60000000, 0, 51, 100, 120, 0, 2},
            {"U4_HEVC_Qual90_QVS100",    MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,          false, 90, 0,0,0, 40000000, 80000000, 0, 51, 100, 120, 0, 2},
            {"U5_HEVC_Qual85_QVS100",    MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,          false, 85, 0,0,0, 40000000, 80000000, 0, 51, 100, 120, 0, 2},
            {"U6_HEVC_CQP19_QVS100",     MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,          true,   0, 18,20,22, 40000000, 80000000, 0, 51, 100, 120, 0, 2},
            {"U7_HEVC_PVBR32M_QVS100",   MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_PeakConstrainedVBR, false, 0, 0,0,0, 32000000, 55000000, 0, 51, 100, 120, 0, 2},

            // --- GROUP B: HEVC compact/sharp candidates (smaller file size, sharp motion) ---
            {"E1_HEVC_Qual78_QVS100",    MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,          false, 78, 0,0,0, 25000000, 50000000, 0, 51, 100, 120, 0, 2},
            {"E2_HEVC_CQP23_QVS100",     MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,          true,   0, 21,23,25, 25000000, 50000000, 0, 51, 100, 120, 0, 2},
            {"E3_HEVC_CQP25_QVS100",     MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_Quality,          true,   0, 23,25,27, 25000000, 50000000, 0, 51, 100, 120, 0, 2},
            {"E4_HEVC_PVBR16M_QVS100",   MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_PeakConstrainedVBR, false, 0, 0,0,0, 16000000, 28000000, 0, 51, 100, 120, 0, 2},
            {"E5_HEVC_PVBR16M_QVS33",    MFVideoFormat_HEVC, false, eAVEncCommonRateControlMode_PeakConstrainedVBR, false, 0, 0,0,0, 16000000, 28000000, 0, 51,  33, 120, 0, 2},
        };
    }

    std::cout << "Running " << configs.size() << " x " << (numFrames / 60) << "-second (" << numFrames << "-frame) 1080p60 hardware VPU benchmarks...\n\n";
    std::vector<BenchResult> results;
    for (const auto& cfg : configs) {
        std::cout << ">> Running " << cfg.id << " ..." << std::flush;
        auto r = RunBenchmark(scene, pdh, cfg, outDir, numFrames);
        results.push_back(r);
        if (r.ok) {
            std::cout << " DONE | " << std::fixed << std::setprecision(2)
                      << r.achievedFps << " fps, drop=" << r.dropped
                      << ", out=" << r.framesOut << "/" << r.framesIn
                      << ", KF=" << r.keyframes
                      << ", BR=" << r.avgBitrateMbps << " Mbps (" << r.mbPerMin << " MB/m)"
                      << ", CPU=" << r.cpuPct << "%, 3D=" << r.gpu3dPct << "%, VP=" << r.gpuVpPct << "%, VPU=" << r.gpuEncPct << "%"
                      << ", RAM=" << r.ramMB << "MB"
                      << " [RC=" << r.readRC << " QVS=" << r.readQVS << " GOP=" << r.readGOP << " B=" << r.readB
                      << " QP=" << (r.readFrameQP & 0xFFFF) << "/" << ((r.readFrameQP >> 16) & 0xFFFF) << "/" << ((r.readFrameQP >> 32) & 0xFFFF)
                      << "]\n";
        } else {
            std::cout << " FAILED: " << r.err << " [RC=" << r.readRC << " QVS=" << r.readQVS << " B=" << r.readB << "]\n";
        }
    }

    // Write CSV summary
    if (!diagMode) {
        std::ofstream csv(outDir + (extraMode ? "\\bench_extra.csv" : "\\bench_results.csv"));
        csv << "id,ok,mft,rc,qvs,gop,bframes,qp_i,qp_p,qp_b,frames_out,keyframes,dropped,fps,mbps,mb_per_min,cpu_pct,gpu3d_pct,gpu_vp_pct,vpu_enc_pct,ram_mb,path\n";
        for (const auto& r : results) {
            csv << r.id << "," << (r.ok ? 1 : 0) << ",\"" << r.mftName << "\","
                << r.readRC << "," << r.readQVS << "," << r.readGOP << "," << r.readB << ","
                << (r.readFrameQP & 0xFFFF) << "," << ((r.readFrameQP >> 16) & 0xFFFF) << "," << ((r.readFrameQP >> 32) & 0xFFFF) << ","
                << r.framesOut << "," << r.keyframes << "," << r.dropped << ","
                << std::fixed << std::setprecision(2) << r.achievedFps << ","
                << r.avgBitrateMbps << "," << r.mbPerMin << ","
                << r.cpuPct << "," << r.gpu3dPct << "," << r.gpuVpPct << "," << r.gpuEncPct << ","
                << r.ramMB << "," << r.outPath << "\n";
        }
    }

    if (!diagMode && !extraMode && !skipRef) {
        // Dump 180-frame (3 sec) deterministic BGRA reference for PSNR/SSIM & color verification
        std::cout << "\nGenerating 180-frame deterministic BGRA reference for PSNR/SSIM & color-accuracy audit...\n";
        scene.DumpReferenceRaw(outDir + "\\ref_180f.bgra", 180);
    }
    std::cout << "Done! All outputs in " << outDir << "\n";

    MFShutdown();
    CoUninitialize();
    timeEndPeriod(1);
    return 0;
}
