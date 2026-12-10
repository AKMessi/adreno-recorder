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
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

constexpr UINT kW = 1920;
constexpr UINT kH = 1200;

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

static const char* kSceneVS = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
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
float drawDigit(uint d, int2 localPx, int scale) {
    int2 c = localPx / scale;
    if (c.x < 0 || c.x >= 3 || c.y < 0 || c.y >= 5) return 0.0;
    return ((kDigits3x5[d % 10] >> (14 - (c.y * 3 + c.x))) & 1u) ? 1.0 : 0.0;
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    int2 px = int2(pos.xy);
    // Calibrated BT.709 color patches along bottom [1080..1200]
    if (px.y >= 1080) {
        int band = px.x / 214;
        float3 col = float3(0, 0, 0);
        if (band == 0) col = float3(1, 0, 0);
        else if (band == 1) col = float3(0, 1, 0);
        else if (band == 2) col = float3(0, 0, 1);
        else if (band == 3) col = float3(1, 1, 0);
        else if (band == 4) col = float3(0, 1, 1);
        else if (band == 5) col = float3(1, 0, 1);
        else if (band == 6) col = float3(1, 1, 1);
        else if (band == 7) col = float3(128.0/255.0, 128.0/255.0, 128.0/255.0);
        else col = float3(0, 0, 0);
        return float4(col, 1.0);
    }
    // Smooth dark shadow gradient [960..1080]
    if (px.y >= 960) {
        float g = (float)px.x / 1919.0;
        float v = saturate(g * 0.35 + 0.03 * sin(uv.x * 20.0 + timeSec * 3.0) * cos(uv.y * 40.0));
        return float4(v * 0.85, v * 0.92, v * 1.10, 1.0);
    }
    // High-motion procedural foliage/terrain [0..960]
    float2 worldPos = float2(px) + float2(timeSec * 420.0, timeSec * 170.0);
    float n1 = fbm(worldPos * 0.015);
    float n2 = fbm(worldPos * 0.065 + float2(13.7, -9.2));
    float micro = valueNoise(worldPos * 0.25);
    float3 grass = lerp(float3(0.09, 0.28, 0.08), float3(0.24, 0.56, 0.16), n1);
    float3 rock  = lerp(float3(0.22, 0.20, 0.25), float3(0.55, 0.48, 0.42), n2);
    float3 col = lerp(grass, rock, smoothstep(0.42, 0.62, n1)) * (0.75 + 0.5 * micro);

    for (int i = 0; i < 6; ++i) {
        float fi = (float)i;
        float2 center = float2(
            fmod(200.0 + fi * 310.0 + timeSec * (300.0 + fi * 90.0), 1920.0),
            140.0 + fi * 130.0 + 75.0 * sin(timeSec * (2.5 + fi * 0.6) + fi)
        );
        float2 d = float2(px) - center;
        float dist = length(d);
        if (dist < 44.0) {
            float ring = smoothstep(40.0, 42.0, dist);
            float3 eCol = float3(0.95 - 0.12 * fi, 0.2 + 0.13 * fi, 0.15 + 0.14 * fi);
            float stripe = ((int(d.x + d.y + frameIdx * 2) & 8) != 0) ? 1.0 : 0.35;
            col = lerp(eCol * stripe, float3(1.0, 1.0, 1.0), ring);
        }
    }
    int gx = (px.x + int(timeSec * 240.0)) % 128;
    int gy = (px.y + int(timeSec * 120.0)) % 128;
    if (gx == 0 || gy == 0) col = lerp(col, float3(0.95, 0.95, 0.2), 0.75);

    // Crisp HUD text + 1px resolution bars in top-left [24..420, 24..140]
    if (px.x >= 24 && px.x < 420 && px.y >= 24 && px.y < 140) {
        if (px.x < 26 || px.x >= 418 || px.y < 26 || px.y >= 138) {
            col = float3(0.15, 0.85, 1.0);
        } else {
            col = lerp(col, float3(0.05, 0.06, 0.09), 0.86);
            int2 pBig = px - int2(48, 44);
            float txt = 0.0;
            txt = max(txt, drawDigit((frameIdx / 1000) % 10, pBig, 5));
            txt = max(txt, drawDigit((frameIdx / 100) % 10, pBig - int2(24, 0), 5));
            txt = max(txt, drawDigit((frameIdx / 10) % 10, pBig - int2(48, 0), 5));
            txt = max(txt, drawDigit(frameIdx % 10, pBig - int2(72, 0), 5));
            int2 pSmall = px - int2(48, 92);
            for (int k = 0; k < 10; ++k) {
                txt = max(txt, drawDigit((frameIdx + (uint)k * 3) % 10, pSmall - int2(k * 10, 0), 2));
            }
            if (px.x >= 260 && px.x < 390 && px.y >= 44 && px.y < 118) {
                if (px.y < 80) col = ((px.x & 1) == 0) ? float3(1,1,1) : float3(0,0,0);
                else col = (((px.x / 2) & 1) == 0) ? float3(1.0, 0.25, 0.25) : float3(0.1, 0.1, 0.1);
            }
            if (txt > 0.5) col = float3(0.98, 0.98, 0.98);
        }
    }
    return float4(saturate(col), 1.0);
}
)";

class TimedEventHelper : public IMFAsyncCallback {
public:
    TimedEventHelper() { ev_ = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
    ~TimedEventHelper() { if (ev_) CloseHandle(ev_); }
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IMFAsyncCallback) { *ppv = static_cast<IMFAsyncCallback*>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = --ref_; if (r == 0) delete this; return r; }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult* res) override {
        std::lock_guard<std::mutex> lk(mtx_); lastRes_ = res; SetEvent(ev_); return S_OK;
    }
    HRESULT GetEventWithTimeout(IMFMediaEventGenerator* gen, DWORD timeoutMs, IMFMediaEvent** ppEv) {
        *ppEv = nullptr;
        { std::lock_guard<std::mutex> lk(mtx_); lastRes_.Reset(); ResetEvent(ev_); }
        HRESULT hr = gen->BeginGetEvent(this, nullptr);
        if (FAILED(hr)) return hr;
        if (WaitForSingleObject(ev_, timeoutMs) != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        ComPtr<IMFAsyncResult> res;
        { std::lock_guard<std::mutex> lk(mtx_); res = lastRes_; lastRes_.Reset(); }
        return gen->EndGetEvent(res.Get(), ppEv);
    }
private:
    std::atomic<ULONG> ref_{1};
    HANDLE ev_ = nullptr;
    std::mutex mtx_;
    ComPtr<IMFAsyncResult> lastRes_;
};

struct SurfacePool {
    static constexpr int kPoolSize = 6;
    ComPtr<ID3D11Texture2D> textures[kPoolSize];
    ComPtr<ID3D11VideoProcessorOutputView> views[kPoolSize];
    std::mutex mtx;
    std::condition_variable cv;
    bool inUse[kPoolSize] = {};

    class ReleaseCb : public IMFAsyncCallback {
    public:
        ReleaseCb(SurfacePool* p, int i) : p_(p), i_(i) {}
        STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
            if (riid == IID_IUnknown || riid == IID_IMFAsyncCallback) { *ppv = static_cast<IMFAsyncCallback*>(this); AddRef(); return S_OK; }
            *ppv = nullptr; return E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
        STDMETHODIMP_(ULONG) Release() override { ULONG r = --ref_; if (r == 0) delete this; return r; }
        STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
        STDMETHODIMP Invoke(IMFAsyncResult*) override { p_->ReleaseSlot(i_); return S_OK; }
    private:
        std::atomic<ULONG> ref_{1}; SurfacePool* p_; int i_;
    };

    bool Init(ID3D11Device* dev, ID3D11VideoDevice* vdev, ID3D11VideoProcessorEnumerator* vpEnum) {
        UINT bf = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
        for (int i = 0; i < kPoolSize; ++i) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = kW; td.Height = kH; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = bf;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &textures[i]))) return false;
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC vd{};
            vd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            if (FAILED(vdev->CreateVideoProcessorOutputView(textures[i].Get(), vpEnum, &vd, &views[i]))) return false;
            inUse[i] = false;
        }
        return true;
    }
    int AcquireSlot(int timeoutMs = 500) {
        std::unique_lock<std::mutex> lk(mtx);
        if (!cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() {
            for (int i = 0; i < kPoolSize; ++i) if (!inUse[i]) return true;
            return false;
        })) return -1;
        for (int i = 0; i < kPoolSize; ++i) if (!inUse[i]) { inUse[i] = true; return i; }
        return -1;
    }
    void ReleaseSlot(int idx) { { std::lock_guard<std::mutex> lk(mtx); inUse[idx] = false; } cv.notify_one(); }
};

struct Cfg1200 {
    std::string id;
    bool useFrameQP = false;
    UINT32 quality = 95;
    UINT32 qpI = 16, qpP = 17, qpB = 18;
    UINT32 maxRefs = 2;
    UINT32 level = eAVEncH265VLevel5;
};

static void ProbeAacBitrates() {
    std::cout << "=== MICROSOFT AAC ENCODER BITRATE PROBE ===\n";
    MFT_REGISTER_TYPE_INFO outInfo = {MFMediaType_Audio, MFAudioFormat_AAC};
    IMFActivate** ppAct = nullptr; UINT32 cnt = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_ALL, nullptr, &outInfo, &ppAct, &cnt)) || cnt == 0) {
        std::cout << "No AAC MFT\n"; return;
    }
    ComPtr<IMFTransform> mft;
    ppAct[0]->ActivateObject(IID_PPV_ARGS(&mft));
    for (UINT32 i = 0; i < cnt; ++i) ppAct[i]->Release();
    CoTaskMemFree(ppAct);
    if (!mft) return;

    ComPtr<IMFMediaType> inMt;
    MFCreateMediaType(&inMt);
    inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    inMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    inMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    inMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    inMt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    inMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
    mft->SetInputType(0, inMt.Get(), 0);

    for (UINT32 kbps : {192u, 256u, 320u}) {
        ComPtr<IMFMediaType> outMt;
        MFCreateMediaType(&outMt);
        outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        outMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        outMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        outMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        outMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        outMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (kbps * 1000) / 8);
        outMt->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        outMt->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
        HRESULT hr = mft->SetOutputType(0, outMt.Get(), 0);
        std::cout << "  AAC 48kHz stereo " << kbps << " kbps: " << (SUCCEEDED(hr) ? "SUPPORTED (S_OK)" : HrStr(hr)) << "\n";
    }
}

static UINT64 FtU64(const FILETIME& ft) { return (static_cast<UINT64>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; }

int main() {
    timeBeginPeriod(1);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    ProbeAacBitrates();
    std::cout << "\n=== NATIVE 1920x1200 @ 60 FPS HARDWARE VPU BENCHMARK ===\n";

    std::string outDir = "bench_1200p_out";
    std::filesystem::create_directories(outDir);

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                      D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                      nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    UINT resetToken = 0;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    MFCreateDXGIDeviceManager(&resetToken, &dxgiMgr);
    dxgiMgr->ResetDevice(dev.Get(), resetToken);

    ComPtr<ID3DBlob> vsB, psB;
    D3DCompile(kSceneVS, strlen(kSceneVS), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsB, nullptr);
    D3DCompile(kScenePS, strlen(kScenePS), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &psB, nullptr);
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psB->GetBufferPointer(), psB->GetBufferSize(), nullptr, &ps);

    D3D11_BUFFER_DESC bd{16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    dev->CreateBuffer(&bd, nullptr, &cb);

    D3D11_TEXTURE2D_DESC btd{};
    btd.Width = kW; btd.Height = kH; btd.MipLevels = 1; btd.ArraySize = 1;
    btd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; btd.SampleDesc.Count = 1;
    btd.Usage = D3D11_USAGE_DEFAULT; btd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> bgraTex;
    ComPtr<ID3D11RenderTargetView> bgraRtv;
    dev->CreateTexture2D(&btd, nullptr, &bgraTex);
    dev->CreateRenderTargetView(bgraTex.Get(), nullptr, &bgraRtv);

    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoContext1> vctx1;
    dev.As(&vdev); ctx.As(&vctx); ctx.As(&vctx1);

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpd{};
    vpd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    vpd.InputFrameRate = {60, 1}; vpd.InputWidth = kW; vpd.InputHeight = kH;
    vpd.OutputFrameRate = {60, 1}; vpd.OutputWidth = kW; vpd.OutputHeight = kH;
    vpd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> vp;
    vdev->CreateVideoProcessorEnumerator(&vpd, &vpEnum);
    vdev->CreateVideoProcessor(vpEnum.Get(), 0, &vp);

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> bgraInView;
    vdev->CreateVideoProcessorInputView(bgraTex.Get(), vpEnum.Get(), &ivd, &bgraInView);

    vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
    if (vctx1) {
        vctx1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        vctx1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    }
    RECT fullRc = {0, 0, static_cast<LONG>(kW), static_cast<LONG>(kH)};
    vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &fullRc);
    vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &fullRc);
    vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &fullRc);

    auto renderFrame = [&](UINT32 f, ID3D11VideoProcessorOutputView* outV) {
        struct CB { UINT32 f, w, h; float t; };
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            auto* d = reinterpret_cast<CB*>(m.pData);
            d->f = f; d->w = kW; d->h = kH; d->t = f / 60.0f;
            ctx->Unmap(cb.Get(), 0);
        }
        D3D11_VIEWPORT vp3d = {0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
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
        if (outV) {
            D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = bgraInView.Get();
            vctx->VideoProcessorBlt(vp.Get(), outV, f, 1, &st);
            ctx->Flush();
        }
    };

    std::vector<Cfg1200> cfgs = {
        {"M1_1200p_CQP_I14P16_Ref4", true,   0, 14, 16, 18, 4, eAVEncH265VLevel5},
        {"M2_1200p_Qual100_QP16_Ref2", false, 100, 0, 0, 0, 2, eAVEncH265VLevel5},
        {"M3_1200p_Qual100_QP16_Ref4", false, 100, 0, 0, 0, 4, eAVEncH265VLevel5},
        {"M4_1200p_CQP_I16P18_Ref4", true,   0, 16, 18, 20, 4, eAVEncH265VLevel5},
        {"M5_1200p_Qual95_QP18_Ref4", false,  95, 0, 0, 0, 4, eAVEncH265VLevel5},
        {"M6_1200p_CQP_I21P23_Ref4", true,   0, 21, 23, 25, 4, eAVEncH265VLevel5},
        {"M7_1200p_CQP_I23P25_Ref4", true,   0, 23, 25, 27, 4, eAVEncH265VLevel5},
    };

    std::ofstream csv(outDir + "\\bench_1200p.csv");
    csv << "id,fps,dropped,frames_out,keyframes,mbps,mb_per_min,cpu_pct,ram_mb,refs,qp_i,qp_p,path\n";

    for (const auto& c : cfgs) {
        std::cout << ">> Running " << c.id << " ..." << std::flush;
        MFT_REGISTER_TYPE_INFO oi = {MFMediaType_Video, MFVideoFormat_HEVC};
        IMFActivate** ppAct = nullptr; UINT32 cnt = 0;
        MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                  nullptr, &oi, &ppAct, &cnt);
        ComPtr<IMFActivate> act;
        for (UINT32 i = 0; i < cnt; ++i) {
            WCHAR* nm = nullptr; UINT32 l = 0;
            ppAct[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nm, &l);
            std::string sn = WideToUtf8(nm); CoTaskMemFree(nm);
            if (!act && sn.find("QCOM") != std::string::npos) act = ppAct[i];
            ppAct[i]->Release();
        }
        CoTaskMemFree(ppAct);

        ComPtr<IMFTransform> mft;
        act->ActivateObject(IID_PPV_ARGS(&mft));
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mft->GetAttributes(&attrs))) attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(dxgiMgr.Get()));

        ComPtr<ICodecAPI> api; mft.As(&api);
        auto setUI4 = [&](const GUID& g, UINT32 v) { VARIANT x{}; x.vt = VT_UI4; x.ulVal = v; api->SetValue(&g, &x); };
        auto setUI8 = [&](const GUID& g, UINT64 v) { VARIANT x{}; x.vt = VT_UI8; x.ullVal = v; api->SetValue(&g, &x); };
        auto setBool = [&](const GUID& g, bool v) { VARIANT x{}; x.vt = VT_BOOL; x.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE; api->SetValue(&g, &x); };

        setUI4(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality);
        setUI4(CODECAPI_AVEncCommonQualityVsSpeed, 100);
        setUI4(CODECAPI_AVEncMPVGOPSize, 120);
        setUI4(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
        setUI4(CODECAPI_AVEncVideoMaxNumRefFrame, c.maxRefs);
        setBool(CODECAPI_AVEncCommonLowLatency, false);
        setBool(CODECAPI_AVLowLatencyMode, false);
        if (c.useFrameQP) {
            UINT64 packed = (UINT64)c.qpI | ((UINT64)c.qpP << 16) | ((UINT64)c.qpB << 32);
            setUI8(CODECAPI_AVEncVideoEncodeFrameTypeQP, packed);
        } else {
            setUI4(CODECAPI_AVEncCommonQuality, c.quality);
        }

        ComPtr<IMFMediaType> outMt; MFCreateMediaType(&outMt);
        outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outMt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_HEVC);
        MFSetAttributeSize(outMt.Get(), MF_MT_FRAME_SIZE, kW, kH);
        MFSetAttributeRatio(outMt.Get(), MF_MT_FRAME_RATE, 60, 1);
        MFSetAttributeRatio(outMt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        outMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        outMt->SetUINT32(MF_MT_AVG_BITRATE, 60000000);
        outMt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
        outMt->SetUINT32(MF_MT_MPEG2_LEVEL, c.level);
        outMt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        outMt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        outMt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        outMt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        HRESULT hrO = mft->SetOutputType(0, outMt.Get(), 0);
        if (FAILED(hrO)) { std::cout << " FAILED SetOutputType " << HrStr(hrO) << "\n"; continue; }

        ComPtr<IMFMediaType> inMt; MFCreateMediaType(&inMt);
        inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inMt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(inMt.Get(), MF_MT_FRAME_SIZE, kW, kH);
        MFSetAttributeRatio(inMt.Get(), MF_MT_FRAME_RATE, 60, 1);
        MFSetAttributeRatio(inMt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        inMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        inMt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        inMt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        inMt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        inMt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        HRESULT hrI = mft->SetInputType(0, inMt.Get(), 0);
        if (FAILED(hrI)) { std::cout << " FAILED SetInputType " << HrStr(hrI) << "\n"; continue; }

        // Re-apply dynamic QP/Quality after SetInputType
        if (c.useFrameQP) {
            UINT64 packed = (UINT64)c.qpI | ((UINT64)c.qpP << 16) | ((UINT64)c.qpB << 32);
            setUI8(CODECAPI_AVEncVideoEncodeFrameTypeQP, packed);
        } else {
            setUI4(CODECAPI_AVEncCommonQuality, c.quality);
        }

        VARIANT vRef{}, vQp{}; VariantInit(&vRef); VariantInit(&vQp);
        api->GetValue(&CODECAPI_AVEncVideoMaxNumRefFrame, &vRef);
        api->GetValue(&CODECAPI_AVEncVideoEncodeFrameTypeQP, &vQp);
        UINT32 readRef = vRef.ulVal; UINT64 readQP = vQp.ullVal;
        VariantClear(&vRef); VariantClear(&vQp);

        SurfacePool pool;
        if (!pool.Init(dev.Get(), vdev.Get(), vpEnum.Get())) { std::cout << " Pool init fail\n"; continue; }

        std::string outPath = outDir + "\\" + c.id + ".h265";
        std::ofstream ofs(outPath, std::ios::binary);

        ComPtr<IMFMediaEventGenerator> evGen; mft.As(&evGen);
        MFT_OUTPUT_STREAM_INFO osi{}; mft->GetOutputStreamInfo(0, &osi);
        bool mftProv = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        FILETIME fc0{}, fe0{}, fk0{}, fu0{}, fc1{}, fe1{}, fk1{}, fu1{};
        GetProcessTimes(GetCurrentProcess(), &fc0, &fe0, &fk0, &fu0);

        ComPtr<TimedEventHelper> helper; helper.Attach(new TimedEventHelper());
        const int totalFrames = 600;
        int sent = 0, outF = 0, kfs = 0, drops = 0;
        uint64_t bytes = 0;
        bool draining = false;

        while (true) {
            ComPtr<IMFMediaEvent> ev;
            if (FAILED(helper->GetEventWithTimeout(evGen.Get(), 3000, &ev))) break;
            MediaEventType met = MEUnknown; ev->GetType(&met);
            if (met == METransformNeedInput) {
                if (sent < totalFrames) {
                    double target = sent / 60.0;
                    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
                    double el = double(now.QuadPart - t0.QuadPart) / double(freq.QuadPart);
                    if (el < target) {
                        double wm = (target - el) * 1000.0;
                        if (wm > 1.5) Sleep((DWORD)(wm - 1.0));
                        do { QueryPerformanceCounter(&now); el = double(now.QuadPart - t0.QuadPart) / double(freq.QuadPart); } while (el < target);
                    } else if (el > target + (1.5 / 60.0)) {
                        ++drops;
                    }
                    int slot = pool.AcquireSlot(500);
                    if (slot < 0) break;
                    renderFrame(sent, pool.views[slot].Get());
                    ComPtr<IMFTrackedSample> tr; ComPtr<IMFSample> s;
                    MFCreateTrackedSample(&tr); tr.As(&s);
                    auto* cbObj = new SurfacePool::ReleaseCb(&pool, slot);
                    tr->SetAllocator(cbObj, nullptr); cbObj->Release();
                    ComPtr<IMFMediaBuffer> buf;
                    MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), pool.textures[slot].Get(), 0, FALSE, &buf);
                    ComPtr<IMF2DBuffer> b2; if (SUCCEEDED(buf.As(&b2))) { DWORD l = 0; if (SUCCEEDED(b2->GetContiguousLength(&l))) buf->SetCurrentLength(l); }
                    s->AddBuffer(buf.Get());
                    s->SetSampleTime((LONGLONG)sent * 10000000LL / 60);
                    s->SetSampleDuration(166667);
                    mft->ProcessInput(0, s.Get(), 0);
                    ++sent;
                } else if (!draining) {
                    draining = true;
                    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                    mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
                }
            } else if (met == METransformHaveOutput) {
                MFT_OUTPUT_DATA_BUFFER odb{}; odb.dwStreamID = 0;
                ComPtr<IMFSample> alloc;
                if (!mftProv) { MFCreateSample(&alloc); ComPtr<IMFMediaBuffer> mb; MFCreateMemoryBuffer(std::max<DWORD>(osi.cbSize, 1048576), &mb); alloc->AddBuffer(mb.Get()); odb.pSample = alloc.Get(); }
                DWORD st = 0;
                HRESULT hrP = mft->ProcessOutput(0, 1, &odb, &st);
                if (SUCCEEDED(hrP) && odb.pSample) {
                    ComPtr<IMFSample> os; if (mftProv) os.Attach(odb.pSample); else os = odb.pSample;
                    if (MFGetAttributeUINT32(os.Get(), MFSampleExtension_CleanPoint, 0)) ++kfs;
                    ++outF;
                    ComPtr<IMFMediaBuffer> cg;
                    if (SUCCEEDED(os->ConvertToContiguousBuffer(&cg))) {
                        BYTE* p = nullptr; DWORD ml = 0, cl = 0;
                        if (SUCCEEDED(cg->Lock(&p, &ml, &cl))) { ofs.write((char*)p, cl); bytes += cl; cg->Unlock(); }
                    }
                }
                if (odb.pEvents) odb.pEvents->Release();
            } else if (met == METransformDrainComplete) break;
            else if (met == MEError) break;
        }

        QueryPerformanceCounter(&t1);
        GetProcessTimes(GetCurrentProcess(), &fc1, &fe1, &fk1, &fu1);
        PROCESS_MEMORY_COUNTERS pmc{}; GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
        ofs.close();
        ComPtr<IMFShutdown> sh; if (SUCCEEDED(mft.As(&sh))) sh->Shutdown();
        act->ShutdownObject();

        double wall = double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart);
        double fps = outF / wall;
        double mbps = (bytes * 8.0) / (outF / 60.0) / 1e6;
        double mbm = mbps * 60.0 / 8.0;
        double cpu = ((double(FtU64(fk1) - FtU64(fk0)) + double(FtU64(fu1) - FtU64(fu0))) / 1e7) / (wall * 8.0) * 100.0;
        double ram = pmc.WorkingSetSize / (1024.0 * 1024.0);

        std::cout << " DONE | " << std::fixed << std::setprecision(2)
                  << fps << " fps, drop=" << drops << ", out=" << outF << "/" << sent
                  << ", KF=" << kfs << ", BR=" << mbps << " Mbps (" << mbm << " MB/m)"
                  << ", CPU=" << cpu << "%, RAM=" << ram << "MB"
                  << " [Ref=" << readRef << " QP=" << (readQP & 0xFFFF) << "/" << ((readQP >> 16) & 0xFFFF) << "]\n";

        csv << c.id << "," << fps << "," << drops << "," << outF << "," << kfs << ","
            << mbps << "," << mbm << "," << cpu << "," << ram << "," << readRef << ","
            << (readQP & 0xFFFF) << "," << ((readQP >> 16) & 0xFFFF) << "," << outPath << "\n";
    }

    // Dump 120-frame (2s) deterministic 1920x1200 BGRA reference for exact PSNR/SSIM/color check
    std::cout << "\nGenerating 120-frame 1920x1200 BGRA reference...\n";
    D3D11_TEXTURE2D_DESC stdsc{};
    stdsc.Width = kW; stdsc.Height = kH; stdsc.MipLevels = 1; stdsc.ArraySize = 1;
    stdsc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; stdsc.SampleDesc.Count = 1;
    stdsc.Usage = D3D11_USAGE_STAGING; stdsc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stg; dev->CreateTexture2D(&stdsc, nullptr, &stg);
    std::ofstream rfs(outDir + "\\ref_1200p_120f.bgra", std::ios::binary);
    for (int f = 0; f < 120; ++f) {
        renderFrame(f, nullptr);
        ctx->CopyResource(stg.Get(), bgraTex.Get());
        D3D11_MAPPED_SUBRESOURCE rm{};
        if (SUCCEEDED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &rm))) {
            const uint8_t* src = (const uint8_t*)rm.pData;
            for (UINT y = 0; y < kH; ++y) rfs.write((const char*)(src + y * rm.RowPitch), kW * 4);
            ctx->Unmap(stg.Get(), 0);
        }
    }

    MFShutdown();
    CoUninitialize();
    timeEndPeriod(1);
    return 0;
}
