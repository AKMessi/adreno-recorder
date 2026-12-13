#include "recorder_engine.h"
#include "win_utils.h"
#include "sgsr_vs.h"
#include "sgsr_ps.h"

#include <windows.h>
#include <wrl/client.h>
#include <avrt.h>
#include <timeapi.h>

#include <d3d11.h>
#include <d3d11_4.h>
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
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <future>
#include <memory>
#include <sstream>

#include <winrt/base.h>

using Microsoft::WRL::ComPtr;

namespace {

// 8-surface zero-copy NV12 ring buffer (~27 MB unified RAM out of 16 GB;
// absorbs transient keyframe/OS spikes without ever starving the hardware VPU)
struct Nv12SurfacePool {
    static constexpr int kPoolSize = 8;
    ComPtr<ID3D11Texture2D> textures[kPoolSize];
    ComPtr<ID3D11VideoProcessorOutputView> views[kPoolSize];
    std::mutex mtx;
    std::condition_variable cv;
    bool inUse[kPoolSize] = {};

    class ReleaseCb : public IMFAsyncCallback {
    public:
        ReleaseCb(Nv12SurfacePool* pool, int idx) : pool_(pool), idx_(idx) {}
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
        Nv12SurfacePool* pool_;
        int idx_;
    };

    bool Init(ID3D11Device* dev, ID3D11VideoDevice* vdev, ID3D11VideoProcessorEnumerator* vpEnum,
              UINT w, UINT h, std::string& err) {
        Reset();
        UINT bindCandidates[] = {
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER,
            D3D11_BIND_RENDER_TARGET
        };
        for (UINT bf : bindCandidates) {
            bool ok = true;
            for (int i = 0; i < kPoolSize; ++i) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = w;
                td.Height = h;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_NV12;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = bf;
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
            if (ok) return true;
            Reset();
        }
        err = "Failed to allocate 5-surface D3D11 NV12 ring buffer for VPU";
        return false;
    }

    bool RecreateOutputViews(ID3D11VideoDevice* vdev, ID3D11VideoProcessorEnumerator* vpEnum) {
        for (int i = 0; i < kPoolSize; ++i) {
            views[i].Reset();
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC vd{};
            vd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipSlice = 0;
            if (FAILED(vdev->CreateVideoProcessorOutputView(textures[i].Get(), vpEnum, &vd, &views[i]))) {
                return false;
            }
        }
        return true;
    }

    void Reset() {
        for (int i = 0; i < kPoolSize; ++i) {
            views[i].Reset();
            textures[i].Reset();
            inUse[i] = false;
        }
    }

    int AcquireSlot(int timeoutMs = 150) {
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
            if (idx >= 0 && idx < kPoolSize) inUse[idx] = false;
        }
        cv.notify_one();
    }
};

class MftEventWaiter : public IMFAsyncCallback {
public:
    MftEventWaiter() { ev_ = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
    ~MftEventWaiter() { if (ev_) CloseHandle(ev_); }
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

    HRESULT WaitEvent(IMFMediaEventGenerator* gen, DWORD timeoutMs, IMFMediaEvent** ppEv) {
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

// Computes aspect-ratio-preserving, 2px-aligned (for NV12 4:2:0) destination rectangle inside dstW x dstH.
RECT ComputeAspectFitRect(uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH) {
    if (srcW == 0 || srcH == 0) return {0, 0, static_cast<LONG>(dstW), static_cast<LONG>(dstH)};
    double srcAspect = static_cast<double>(srcW) / static_cast<double>(srcH);
    double dstAspect = static_cast<double>(dstW) / static_cast<double>(dstH);

    int fitW = static_cast<int>(dstW);
    int fitH = static_cast<int>(dstH);
    if (std::abs(srcAspect - dstAspect) > 0.002) {
        if (srcAspect > dstAspect) {
            fitW = static_cast<int>(dstW);
            fitH = std::max(2, static_cast<int>(std::lround(dstW / srcAspect)) & ~1);
        } else {
            fitH = static_cast<int>(dstH);
            fitW = std::max(2, static_cast<int>(std::lround(dstH * srcAspect)) & ~1);
        }
    }
    int offX = ((static_cast<int>(dstW) - fitW) / 2) & ~1;
    int offY = ((static_cast<int>(dstH) - fitH) / 2) & ~1;
    return {offX, offY, offX + fitW, offY + fitH};
}

} // namespace

struct RecorderSession {
    EncoderPresetConfig preset{};
    RecordingRequest req{};
    std::wstring outputPath;
    std::string activeMftName;

    // D3D11 + VideoProcessor + Qualcomm SGSR v1 Upscaler + DXGI Device Manager
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoContext1> vctx1;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> vp;
    ComPtr<ID3D11VideoProcessorInputView> srcVpInViews[2];
    uint64_t srcVpInGen[2] = {0, 0};
    uint32_t vpSrcW = 0;
    uint32_t vpSrcH = 0;

    // Qualcomm SGSR v1 single-pass edge-directed GPU upscaler (engaged only when fitW > srcW || fitH > srcH)
    struct alignas(16) SgsrConstants {
        float srcW;
        float srcH;
        float invSrcW;
        float invSrcH;
        float sharpness;
        float pad[3];
    };
    static constexpr float kSgsrSharpness = 1.25f;
    ComPtr<ID3D11VertexShader> sgsrVS;
    ComPtr<ID3D11PixelShader> sgsrPS;
    ComPtr<ID3D11SamplerState> sgsrSampler;
    ComPtr<ID3D11RasterizerState> sgsrRS;
    ComPtr<ID3D11Buffer> sgsrCB;
    ComPtr<ID3D11ShaderResourceView> srcSrvs[2];
    uint64_t srcSrvGen[2] = {0, 0};
    ComPtr<ID3D11Texture2D> sgsrOutTex;
    ComPtr<ID3D11RenderTargetView> sgsrOutRtv;
    ComPtr<ID3D11VideoProcessorInputView> sgsrVpInView;
    uint32_t sgsrOutW = 0;
    uint32_t sgsrOutH = 0;
    bool useSgsr = false;

    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    UINT resetToken = 0;

    // Qualcomm Hardware VPU Async MFT
    ComPtr<IMFActivate> mftActivate;
    ComPtr<IMFTransform> mft;
    ComPtr<IMFMediaEventGenerator> evGen;
    bool mftProvidesSamples = true;
    DWORD mftOutBufSize = 1024 * 1024;

    Nv12SurfacePool pool;
    ScreenCapture capture;
    AudioCaptureEncoder audio;
    std::unique_ptr<IMuxer> muxer;

    LARGE_INTEGER qpcFreq{};
    LARGE_INTEGER qpcStart{};

    bool InitSgsrPipeline(std::string& err) {
        if (FAILED(dev->CreateVertexShader(g_sgsrVSBytecode, sizeof(g_sgsrVSBytecode), nullptr, &sgsrVS))) {
            err = "Failed to create SGSR v1 vertex shader";
            return false;
        }
        if (FAILED(dev->CreatePixelShader(g_sgsrPSBytecode, sizeof(g_sgsrPSBytecode), nullptr, &sgsrPS))) {
            err = "Failed to create SGSR v1 pixel shader";
            return false;
        }
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(dev->CreateSamplerState(&sd, &sgsrSampler))) {
            err = "Failed to create SGSR v1 sampler state";
            return false;
        }
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        if (FAILED(dev->CreateRasterizerState(&rd, &sgsrRS))) {
            err = "Failed to create SGSR v1 rasterizer state";
            return false;
        }
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(SgsrConstants);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &sgsrCB))) {
            err = "Failed to create SGSR v1 constant buffer";
            return false;
        }
        return true;
    }

    void RunSgsrUpscale(ID3D11ShaderResourceView* srcSrv) {
        D3D11_VIEWPORT vpRect{};
        vpRect.TopLeftX = 0.0f;
        vpRect.TopLeftY = 0.0f;
        vpRect.Width = static_cast<float>(sgsrOutW);
        vpRect.Height = static_cast<float>(sgsrOutH);
        vpRect.MinDepth = 0.0f;
        vpRect.MaxDepth = 1.0f;

        ctx->RSSetViewports(1, &vpRect);
        ctx->RSSetState(sgsrRS.Get());
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(nullptr, 0);
        ID3D11RenderTargetView* rtv = sgsrOutRtv.Get();
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(sgsrVS.Get(), nullptr, 0);
        ctx->PSSetShader(sgsrPS.Get(), nullptr, 0);
        ID3D11Buffer* cb = sgsrCB.Get();
        ctx->PSSetConstantBuffers(0, 1, &cb);
        ID3D11SamplerState* smp = sgsrSampler.Get();
        ctx->PSSetSamplers(0, 1, &smp);
        ctx->PSSetShaderResources(0, 1, &srcSrv);
        ctx->Draw(3, 0);

        // Immediately unbind SRV and RTV so VideoProcessorBlt reads sgsrOutTex with zero D3D11 hazard
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ID3D11RenderTargetView* nullRtv = nullptr;
        ctx->PSSetShaderResources(0, 1, &nullSrv);
        ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    }

    bool ConfigureVideoProcessor(uint32_t srcW, uint32_t srcH, bool rebuildPoolViews, std::string& err) {
        if (rebuildPoolViews && ctx) {
            ctx->Flush();
        }
        srcVpInViews[0].Reset(); srcVpInGen[0] = 0;
        srcVpInViews[1].Reset(); srcVpInGen[1] = 0;
        srcSrvs[0].Reset(); srcSrvGen[0] = 0;
        srcSrvs[1].Reset(); srcSrvGen[1] = 0;
        sgsrVpInView.Reset();
        vp.Reset();
        vpEnum.Reset();

        RECT dstRect = ComputeAspectFitRect(srcW, srcH, preset.width, preset.height);
        uint32_t fitW = static_cast<uint32_t>(std::max<LONG>(2, dstRect.right - dstRect.left));
        uint32_t fitH = static_cast<uint32_t>(std::max<LONG>(2, dstRect.bottom - dstRect.top));

        // Engage zero-copy SGSR v1 3D shader upscaler ONLY when explicitly opted-in AND upscaling;
        // default uses Adreno's dedicated hardware ID3D11VideoProcessor (zero 3D shader queue contention!)
        useSgsr = (req.enableSgsrUpscaler && sgsrVS && sgsrPS && (fitW > srcW || fitH > srcH));
        uint32_t vpInW = useSgsr ? fitW : srcW;
        uint32_t vpInH = useSgsr ? fitH : srcH;

        if (useSgsr) {
            if (!sgsrOutTex || sgsrOutW != fitW || sgsrOutH != fitH) {
                sgsrOutRtv.Reset();
                sgsrOutTex.Reset();
                D3D11_TEXTURE2D_DESC td{};
                td.Width = fitW;
                td.Height = fitH;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, &sgsrOutTex)) ||
                    FAILED(dev->CreateRenderTargetView(sgsrOutTex.Get(), nullptr, &sgsrOutRtv))) {
                    // Graceful fallback to VideoProcessor scaling if intermediate allocation fails
                    sgsrOutRtv.Reset();
                    sgsrOutTex.Reset();
                    sgsrOutW = 0;
                    sgsrOutH = 0;
                    useSgsr = false;
                    vpInW = srcW;
                    vpInH = srcH;
                } else {
                    sgsrOutW = fitW;
                    sgsrOutH = fitH;
                }
            }
            if (useSgsr && sgsrCB) {
                D3D11_MAPPED_SUBRESOURCE ms{};
                if (SUCCEEDED(ctx->Map(sgsrCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
                    auto* cb = static_cast<SgsrConstants*>(ms.pData);
                    cb->srcW = static_cast<float>(srcW);
                    cb->srcH = static_cast<float>(srcH);
                    cb->invSrcW = 1.0f / static_cast<float>(srcW);
                    cb->invSrcH = 1.0f / static_cast<float>(srcH);
                    cb->sharpness = kSgsrSharpness;
                    cb->pad[0] = cb->pad[1] = cb->pad[2] = 0.0f;
                    ctx->Unmap(sgsrCB.Get(), 0);
                }
            }
        } else {
            // Release intermediate BGRA texture when not upscaling (keeps VRAM minimal for 1:1)
            sgsrOutRtv.Reset();
            sgsrOutTex.Reset();
            sgsrOutW = 0;
            sgsrOutH = 0;
        }

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate = {preset.fps, 1};
        desc.InputWidth = vpInW;
        desc.InputHeight = vpInH;
        desc.OutputFrameRate = {preset.fps, 1};
        desc.OutputWidth = preset.width;
        desc.OutputHeight = preset.height;
        desc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;

        if (FAILED(vdev->CreateVideoProcessorEnumerator(&desc, &vpEnum))) {
            err = "CreateVideoProcessorEnumerator failed for " + std::to_string(vpInW) + "x" + std::to_string(vpInH);
            return false;
        }
        if (FAILED(vdev->CreateVideoProcessor(vpEnum.Get(), 0, &vp))) {
            err = "CreateVideoProcessor failed";
            return false;
        }

        vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);

        // Pure jet-black letterbox/pillarbox fill in YCbCr Studio range (Y=16/255, Cb=128/255, Cr=128/255)
        // Note: Adreno's D3D11 VideoProcessor requires YCbCr=TRUE when output target is NV12.
        D3D11_VIDEO_COLOR bg{};
        bg.YCbCr = {16.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f, 1.0f};
        vctx->VideoProcessorSetOutputBackgroundColor(vp.Get(), TRUE, &bg);

        // Exact RGB Full BT.709 -> NV12 Studio BT.709 conversion (zero color washout!)
        if (vctx1) {
            vctx1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        }

        RECT srcRect = {0, 0, static_cast<LONG>(vpInW), static_cast<LONG>(vpInH)};
        RECT outRect = {0, 0, static_cast<LONG>(preset.width), static_cast<LONG>(preset.height)};
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &srcRect);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dstRect);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &outRect);

        if (useSgsr && sgsrOutTex) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivd.Texture2D.MipSlice = 0;
            if (FAILED(vdev->CreateVideoProcessorInputView(sgsrOutTex.Get(), vpEnum.Get(), &ivd, &sgsrVpInView))) {
                err = "Failed to create VideoProcessorInputView for SGSR v1 output";
                return false;
            }
        }

        if (rebuildPoolViews) {
            if (!pool.RecreateOutputViews(vdev.Get(), vpEnum.Get())) {
                err = "Failed to recreate NV12 VideoProcessorOutputViews after resize";
                return false;
            }
        }
        vpSrcW = srcW;
        vpSrcH = srcH;
        return true;
    }

    ~RecorderSession() {
        capture.Stop();
        audio.Stop();
        if (mft) {
            ComPtr<IMFShutdown> shut;
            if (SUCCEEDED(mft.As(&shut))) shut->Shutdown();
            mft.Reset();
        }
        if (mftActivate) {
            mftActivate->ShutdownObject();
            mftActivate.Reset();
        }
        if (muxer) muxer->Finalize();
        pool.Reset();
    }
};

RecorderEngine::~RecorderEngine() {
    Stop();
}

std::string RecorderEngine::ProbeHardwareSummary() {
    std::string archDetail;
    bool isArm = VerifyNativeArm64Process(archDetail);
    std::ostringstream os;
    os << archDetail << " | HW VPU: ";

    auto findName = [](const GUID& subtype) -> std::string {
        MFT_REGISTER_TYPE_INFO outInfo = {MFMediaType_Video, subtype};
        IMFActivate** ppAct = nullptr;
        UINT32 count = 0;
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                             MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                             nullptr, &outInfo, &ppAct, &count)) || count == 0) {
            return "MISSING";
        }
        std::string found = "NONE";
        for (UINT32 i = 0; i < count; ++i) {
            WCHAR* nm = nullptr; UINT32 len = 0;
            ppAct[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nm, &len);
            if (nm) {
                std::string s = WideToUtf8(nm);
                CoTaskMemFree(nm);
                if (s.find("QCOM") != std::string::npos) {
                    found = s;
                }
            }
            ppAct[i]->Release();
        }
        CoTaskMemFree(ppAct);
        return found;
    };

    if (!isArm) {
        os << "BLOCKED (Non-ARM64 process!)";
    } else {
        std::string h264 = findName(MFVideoFormat_H264);
        std::string hevc = findName(MFVideoFormat_HEVC);
        os << ((h264.find("QCOM") != std::string::npos) ? "H.264 OK" : "H.264 MISSING")
           << ", "
           << ((hevc.find("QCOM") != std::string::npos) ? "HEVC OK" : "HEVC MISSING");
    }
    return os.str();
}

struct SessionStartResult {
    bool ok = false;
    std::string err;
};

bool RecorderEngine::Start(const RecordingRequest& req, std::string& outError) {
    Stop();

    // 1. Enforce native ARM64 execution
    std::string archDetail;
    if (!VerifyNativeArm64Process(archDetail)) {
        outError = "Architecture violation: " + archDetail +
                   ". Qualcomm ARM64 hardware VPU MFTs require a native ARM64 process.";
        return false;
    }

    stopRequested_.store(false);
    std::promise<SessionStartResult> prom;
    auto fut = prom.get_future();
    encodeThread_ = std::thread(&RecorderEngine::SessionThreadMain, this, req, &prom);

    auto res = fut.get();
    if (!res.ok) {
        outError = res.err;
        Stop();
        return false;
    }
    return true;
}

void RecorderEngine::Stop() {
    stopRequested_.store(true);
    if (encodeThread_.joinable()) {
        encodeThread_.join();
    }
    recording_.store(false);
}

RecordingStats RecorderEngine::GetStats() const {
    std::lock_guard<std::mutex> lk(statsMtx_);
    return stats_;
}

void RecorderEngine::SessionThreadMain(RecordingRequest req, void* startPromisePtr) {
    timeBeginPeriod(1);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Games", &taskIdx);
    if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);

    HANDLE hPaceTimer = CreateWaitableTimerExW(nullptr, nullptr,
                                               CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               TIMER_ALL_ACCESS);

    auto* prom = static_cast<std::promise<SessionStartResult>*>(startPromisePtr);
    auto failStart = [&](const std::string& msg, RecorderSession* s) {
        delete s;
        prom->set_value({false, msg});
        if (hPaceTimer) CloseHandle(hPaceTimer);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        winrt::uninit_apartment();
        timeEndPeriod(1);
    };

    std::string outError;
    auto* impl = new RecorderSession();
    impl->req = req;
    impl->preset = GetPresetConfig(req.preset);

    // 2. Create D3D11 device on Qualcomm Adreno GPU with BGRA + VIDEO support
    UINT devFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, devFlags,
                                   nullptr, 0, D3D11_SDK_VERSION, &impl->dev, &fl, &impl->ctx);
    if (FAILED(hr)) {
        return failStart("D3D11CreateDevice(BGRA|VIDEO) failed: " + HrToHex(hr), impl);
    }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(impl->dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    // Elevate GPU scheduling priority so our <0.4ms NV12 blit is never starved behind 95%-loaded 3D games
    {
        ComPtr<IDXGIDevice1> dxgiDev1;
        if (SUCCEEDED(impl->dev.As(&dxgiDev1))) {
            dxgiDev1->SetMaximumFrameLatency(1);
            for (INT prio : {5, 3, 1}) {
                if (SUCCEEDED(dxgiDev1->SetGPUThreadPriority(prio))) break;
            }
        }
    }

    if (FAILED(impl->dev.As(&impl->vdev)) || FAILED(impl->ctx.As(&impl->vctx))) {
        return failStart("D3D11 Video Device / Context interface unavailable on GPU driver", impl);
    }
    impl->ctx.As(&impl->vctx1);

    if (req.enableSgsrUpscaler) {
        std::string sgsrErr;
        if (!impl->InitSgsrPipeline(sgsrErr)) {
            return failStart(sgsrErr, impl);
        }
    }

    hr = MFCreateDXGIDeviceManager(&impl->resetToken, &impl->dxgiMgr);
    if (FAILED(hr) || FAILED(impl->dxgiMgr->ResetDevice(impl->dev.Get(), impl->resetToken))) {
        return failStart("MFCreateDXGIDeviceManager failed: " + HrToHex(hr), impl);
    }

    // 3. Start zero-copy screen/window capture FIRST (auto-probing post-Auto-SR DXGI vs WGC)
    std::string capErr;
    if (!impl->capture.Start(impl->dev.Get(), impl->ctx.Get(), req.source, capErr)) {
        return failStart("Capture startup failed: " + capErr, impl);
    }
    if (!impl->capture.WaitForFirstFrame(2000)) {
        return failStart("Timed out waiting for first GPU frame from selected monitor/window", impl);
    }

    uint32_t initW = 0, initH = 0;
    {
        ComPtr<ID3D11Texture2D> initTex;
        int initSlot = -1;
        uint64_t initGen = 0;
        if (!impl->capture.AcquireLatestFrame(initTex, initSlot, initW, initH, initGen)) {
            return failStart("Failed to acquire initial GPU capture surface", impl);
        }
        impl->capture.ReleaseAcquiredFrame();
    }

    // Resolve target encode dimensions & validate display support for 1440p / 4K
    DisplayCaps caps = req.source.displayCaps;
    if ((caps.nativeWidth == 0 || caps.maxWidth == 0) && req.source.hMonitor) {
        QueryMonitorDisplayCaps(req.source.hMonitor, caps);
    }

    uint32_t targetW = initW;
    uint32_t targetH = initH;
    if (req.resolutionMode == OutputResolutionMode::NativePanel) {
        uint32_t natW = (caps.nativeWidth > 0) ? caps.nativeWidth : req.source.nativeWidth;
        uint32_t natH = (caps.nativeHeight > 0) ? caps.nativeHeight : req.source.nativeHeight;
        if (natW > 0 && natH > 0) {
            targetW = natW;
            targetH = natH;
        }
    } else if (req.resolutionMode == OutputResolutionMode::Fixed1080p) {
        targetW = 1920;
        targetH = 1080;
    } else if (req.resolutionMode == OutputResolutionMode::Fixed1440p) {
        if (!caps.supports1440p && !req.allowUnsupportedResolutionForTest) {
            return failStart("Selected display (" + std::to_string(caps.maxWidth) + "x" +
                             std::to_string(caps.maxHeight) + ") does not support 1440p output.", impl);
        }
        targetW = 2560;
        targetH = 1440;
    } else if (req.resolutionMode == OutputResolutionMode::Fixed4K) {
        if (!caps.supports4K && !req.allowUnsupportedResolutionForTest) {
            return failStart("Selected display (" + std::to_string(caps.maxWidth) + "x" +
                             std::to_string(caps.maxHeight) + ") does not support 4K UHD output.", impl);
        }
        targetW = 3840;
        targetH = 2160;
    } else {
        targetW = initW;
        targetH = initH;
    }

    // Apply empirically scaled GOP, bitrate, and rate-control tuning for exact WxH @ 30/60 FPS
    ApplyResolutionAndFpsTuning(impl->preset, targetW, targetH, req.targetFps);

    // 4. Strictly enumerate and bind Qualcomm Hardware Encoder MFT (NEVER silent CPU fallback!)
    const GUID codecSubtype = (impl->preset.codec == VideoCodecKind::H264)
        ? MFVideoFormat_H264 : MFVideoFormat_HEVC;
    MFT_REGISTER_TYPE_INFO outInfo = {MFMediaType_Video, codecSubtype};
    IMFActivate** ppAct = nullptr;
    UINT32 count = 0;
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                   MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                   nullptr, &outInfo, &ppAct, &count);
    if (FAILED(hr) || count == 0) {
        return failStart("Qualcomm Hardware VPU encoder MFT not found (MFTEnumEx HARDWARE|ASYNCMFT returned 0, hr=" +
                         HrToHex(hr) + "). Refusing CPU software fallback.", impl);
    }

    for (UINT32 i = 0; i < count; ++i) {
        WCHAR* nm = nullptr; UINT32 len = 0;
        ppAct[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nm, &len);
        std::string sName = nm ? WideToUtf8(nm) : "";
        CoTaskMemFree(nm);
        if (!impl->mftActivate && sName.find("QCOM") != std::string::npos) {
            impl->mftActivate = ppAct[i];
            impl->activeMftName = sName;
        }
        ppAct[i]->Release();
    }
    CoTaskMemFree(ppAct);

    if (!impl->mftActivate) {
        return failStart("No 'QCOM Hardware Encoder' MFT matched hardware enumeration. Refusing software fallback.", impl);
    }

    hr = impl->mftActivate->ActivateObject(IID_PPV_ARGS(&impl->mft));
    if (FAILED(hr)) {
        return failStart("Failed to activate " + impl->activeMftName + " (" + HrToHex(hr) + ")", impl);
    }

    // Verify D3D11 zero-copy & async capabilities
    ComPtr<IMFAttributes> mftAttrs;
    if (FAILED(impl->mft->GetAttributes(&mftAttrs)) ||
        MFGetAttributeUINT32(mftAttrs.Get(), MF_SA_D3D11_AWARE, 0) == 0) {
        return failStart(impl->activeMftName + " does not report MF_SA_D3D11_AWARE=1 (zero-copy required)", impl);
    }
    mftAttrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);

    hr = impl->mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                   reinterpret_cast<ULONG_PTR>(impl->dxgiMgr.Get()));
    if (FAILED(hr)) {
        return failStart("MFT_MESSAGE_SET_D3D_MANAGER rejected by " + impl->activeMftName + " (" + HrToHex(hr) + ")", impl);
    }

    // 5. Configure ALL ICodecAPI parameters BEFORE SetOutputType (empirically proven QCOM driver rule!)
    ComPtr<ICodecAPI> api;
    if (FAILED(impl->mft.As(&api))) {
        return failStart("ICodecAPI unavailable on " + impl->activeMftName, impl);
    }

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

    const auto& p = impl->preset;
    setUI4(CODECAPI_AVEncCommonRateControlMode, static_cast<UINT32>(p.rcMode));
    setUI4(CODECAPI_AVEncCommonQualityVsSpeed, p.qualityVsSpeed);
    setUI4(CODECAPI_AVEncMPVGOPSize, p.gopSize);
    setUI4(CODECAPI_AVEncMPVDefaultBPictureCount, p.bFrames);
    setUI4(CODECAPI_AVEncVideoMaxNumRefFrame, p.maxRefFrames);
    setBool(CODECAPI_AVEncCommonLowLatency, false);
    setBool(CODECAPI_AVLowLatencyMode, false);
    if (p.codec == VideoCodecKind::H264) {
        setBool(CODECAPI_AVEncH264CABACEnable, true);
    }

    if (p.rcMode == RateControlKind::Quality) {
        if (p.useFrameTypeQP) {
            UINT64 packed = static_cast<UINT64>(p.qpI) |
                            (static_cast<UINT64>(p.qpP) << 16) |
                            (static_cast<UINT64>(p.qpB) << 32);
            setUI8(CODECAPI_AVEncVideoEncodeFrameTypeQP, packed);
        } else {
            setUI4(CODECAPI_AVEncCommonQuality, p.commonQuality);
        }
    } else {
        setUI4(CODECAPI_AVEncCommonMeanBitRate, p.meanBitrateBps);
        setUI4(CODECAPI_AVEncCommonMaxBitRate, p.maxBitrateBps);
    }

    // 6. SetOutputType (commits pre-configured QCOM ICodecAPI settings + embeds BT.709 VUI!)
    //    Exact ITU-T H.265 Table A.8 level selection:
    //      L4.1: <= 1080p60 (2.23M px, 133.7M px/s)
    //      L5.0: <= 1200p60 / 1440p60 / 4K30 (8.91M px, 267.4M px/s)
    //      L5.1: 4K60 / 2880x1800@60 (8.91M px, 534.8M px/s)
    const uint64_t lumaPixels = static_cast<uint64_t>(p.width) * static_cast<uint64_t>(p.height);
    const uint64_t lumaRate = lumaPixels * static_cast<uint64_t>(p.fps);
    ComPtr<IMFMediaType> outMt;
    MFCreateMediaType(&outMt);
    outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outMt->SetGUID(MF_MT_SUBTYPE, codecSubtype);
    MFSetAttributeSize(outMt.Get(), MF_MT_FRAME_SIZE, p.width, p.height);
    MFSetAttributeRatio(outMt.Get(), MF_MT_FRAME_RATE, p.fps, 1);
    MFSetAttributeRatio(outMt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    outMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    outMt->SetUINT32(MF_MT_AVG_BITRATE, p.meanBitrateBps);
    if (p.codec == VideoCodecKind::H264) {
        outMt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        UINT32 h264Lvl = (lumaPixels <= 2228224ULL && lumaRate <= 133693440ULL) ? eAVEncH264VLevel4_2
                       : (lumaRate <= 267386880ULL) ? eAVEncH264VLevel5_1 : eAVEncH264VLevel5_2;
        outMt->SetUINT32(MF_MT_MPEG2_LEVEL, h264Lvl);
    } else {
        outMt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
        UINT32 hevcLvl = eAVEncH265VLevel5_1;
        if (lumaPixels <= 2228224ULL && lumaRate <= 133693440ULL) {
            hevcLvl = eAVEncH265VLevel4_1;
        } else if (lumaPixels <= 8912896ULL && lumaRate <= 267386880ULL) {
            hevcLvl = eAVEncH265VLevel5;
        }
        outMt->SetUINT32(MF_MT_MPEG2_LEVEL, hevcLvl);
    }
    outMt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    outMt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    outMt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    outMt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = impl->mft->SetOutputType(0, outMt.Get(), 0);
    if (FAILED(hr)) {
        return failStart(impl->activeMftName + " SetOutputType failed: " + HrToHex(hr), impl);
    }

    // 7. SetInputType (NV12 BT.709 Studio at exact native 1:1 dimensions)
    ComPtr<IMFMediaType> inMt;
    MFCreateMediaType(&inMt);
    inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inMt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(inMt.Get(), MF_MT_FRAME_SIZE, p.width, p.height);
    MFSetAttributeRatio(inMt.Get(), MF_MT_FRAME_RATE, p.fps, 1);
    MFSetAttributeRatio(inMt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    inMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    inMt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    inMt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    inMt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    inMt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = impl->mft->SetInputType(0, inMt.Get(), 0);
    if (FAILED(hr)) {
        return failStart(impl->activeMftName + " SetInputType(NV12) failed: " + HrToHex(hr), impl);
    }

    // Re-apply dynamic QP/Quality/MaxBitRate after SetInputType
    if (p.rcMode == RateControlKind::Quality) {
        if (p.useFrameTypeQP) {
            UINT64 packed = static_cast<UINT64>(p.qpI) |
                            (static_cast<UINT64>(p.qpP) << 16) |
                            (static_cast<UINT64>(p.qpB) << 32);
            setUI8(CODECAPI_AVEncVideoEncodeFrameTypeQP, packed);
        } else {
            setUI4(CODECAPI_AVEncCommonQuality, p.commonQuality);
        }
    } else {
        setUI4(CODECAPI_AVEncCommonMeanBitRate, p.meanBitrateBps);
        setUI4(CODECAPI_AVEncCommonMaxBitRate, p.maxBitrateBps);
    }

    if (FAILED(impl->mft.As(&impl->evGen))) {
        return failStart("QI IMFMediaEventGenerator failed on " + impl->activeMftName, impl);
    }

    MFT_OUTPUT_STREAM_INFO osi{};
    if (SUCCEEDED(impl->mft->GetOutputStreamInfo(0, &osi))) {
        impl->mftProvidesSamples = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        impl->mftOutBufSize = std::max<DWORD>(osi.cbSize, 4 * 1024 * 1024);
    }

    // Configure 1:1 D3D11 VideoProcessor (pure BT.709 RGB Full -> NV12 Studio, zero spatial blur) & 6-surface pool
    std::string vpErr;
    if (!impl->ConfigureVideoProcessor(initW, initH, false, vpErr)) {
        return failStart(vpErr, impl);
    }
    if (!impl->pool.Init(impl->dev.Get(), impl->vdev.Get(), impl->vpEnum.Get(),
                         p.width, p.height, vpErr)) {
        return failStart(vpErr, impl);
    }

    // 8. Initialize WASAPI loopback + AAC encoder if enabled (320 kbps Ultra / 256 kbps HEVC)
    MuxAudioConfig audioCfg{};
    if (req.captureSystemAudio) {
        std::string audErr;
        if (impl->audio.Initialize(audErr, p.audioKbps)) {
            audioCfg.enabled = true;
            audioCfg.sampleRate = impl->audio.GetSampleRate();
            audioCfg.channels = impl->audio.GetChannels();
            audioCfg.bitrateBps = p.audioKbps * 1000u;
            audioCfg.audioSpecificConfig = impl->audio.GetAudioSpecificConfig();
        } else {
            audioCfg.enabled = false;
        }
    }

    // 9. Open selected container muxer (.mkv crash-safe streaming or .mp4 universal ISO BMFF)
    const bool isMp4 = (req.containerFormat == ContainerFormat::Mp4);
    if (isMp4) {
        impl->muxer = std::make_unique<Mp4Muxer>();
    } else {
        impl->muxer = std::make_unique<MkvMuxer>();
    }

    std::wstring resTag = std::to_wstring(p.height) + L"p" + std::to_wstring(p.fps) + L"_" + p.fileTag;
    impl->outputPath = !req.explicitOutputFile.empty()
        ? req.explicitOutputFile
        : MakeRecordingFilePath(req.outputFolder, resTag, isMp4 ? L".mp4" : L".mkv");

    MuxVideoConfig vcfg{};
    vcfg.codec = p.codec;
    vcfg.width = p.width;
    vcfg.height = p.height;
    vcfg.fpsNum = p.fps;
    vcfg.fpsDen = 1;
    vcfg.bitDepth = 8;

    if (!impl->muxer->Open(impl->outputPath, vcfg, audioCfg)) {
        return failStart("Failed to create output file: " + WideToUtf8(impl->outputPath), impl);
    }

    // 10. Start shared QPC master clock phase-aligned FORWARD to the next DWM frame arrival (+2ms margin)
    //     so frame 0 starts cleanly at t=0.000ms (zero startup drop) and rides right behind DWM presentation!
    QueryPerformanceFrequency(&impl->qpcFreq);
    QueryPerformanceCounter(&impl->qpcStart);
    {
        int64_t ffQpc = impl->capture.GetFirstFrameQpc();
        int64_t periodQpc = impl->qpcFreq.QuadPart / std::max<uint32_t>(1, p.fps);
        if (ffQpc > 0 && periodQpc > 0 && impl->qpcStart.QuadPart >= ffQpc) {
            int64_t margin2ms = (impl->qpcFreq.QuadPart * 2) / 1000;
            int64_t elapsed = impl->qpcStart.QuadPart - ffQpc;
            int64_t rem = elapsed % periodQpc;
            int64_t targetStart = impl->qpcStart.QuadPart - rem + margin2ms;
            if (targetStart < impl->qpcStart.QuadPart) targetStart += periodQpc;
            int64_t waitQpc = targetStart - impl->qpcStart.QuadPart;
            if (waitQpc > 0 && waitQpc <= periodQpc && hPaceTimer) {
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>((double(waitQpc) / double(impl->qpcFreq.QuadPart)) * 10000000.0);
                SetWaitableTimerEx(hPaceTimer, &due, 0, nullptr, nullptr, nullptr, 0);
                WaitForSingleObject(hPaceTimer, 20);
            }
            QueryPerformanceCounter(&impl->qpcStart);
        }
    }

    impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    if (audioCfg.enabled) {
        impl->audio.Start(impl->qpcStart.QuadPart, impl->qpcFreq.QuadPart,
                          [impl](const uint8_t* data, size_t size, int64_t ptsMs) {
                              if (impl->muxer) impl->muxer->WriteAudioFrame(data, size, ptsMs);
                          });
    }

    recording_.store(true);
    {
        std::lock_guard<std::mutex> lk(statsMtx_);
        stats_ = {};
        stats_.isRecording = true;
        stats_.activeMftName = impl->activeMftName;
        stats_.captureMethod = impl->capture.GetCaptureMethodName();
        stats_.containerFormat = req.containerFormat;
        stats_.capWidth = initW;
        stats_.capHeight = initH;
        stats_.encWidth = p.width;
        stats_.encHeight = p.height;
        stats_.targetFps = p.fps;
        stats_.upscalerActive = impl->useSgsr;
        stats_.outputPath = impl->outputPath;
    }

    // Notify caller that hardware VPU recording is live!
    prom->set_value({true, {}});

    const double fps = static_cast<double>(impl->preset.fps);
    const double framePeriodSec = 1.0 / fps;
    const uint64_t fpsU64 = std::max<uint64_t>(1, impl->preset.fps);

    ComPtr<MftEventWaiter> waiter;
    waiter.Attach(new MftEventWaiter());

    uint64_t nextFrameIdx = 0;
    uint64_t encodedFrames = 0;
    uint64_t droppedFrames = 0;
    bool draining = false;

    // 1-second rolling windows for instantaneous FPS and bitrate UI readout
    struct OutStamp { double tSec; uint32_t bytes; };
    std::deque<OutStamp> rollingOut;

    while (true) {
        ComPtr<IMFMediaEvent> ev;
        HRESULT evHrLoop = waiter->WaitEvent(impl->evGen.Get(), 2000, &ev);
        if (FAILED(evHrLoop)) {
            if (stopRequested_.load() || draining) break;
            std::lock_guard<std::mutex> lk(statsMtx_);
            stats_.lastError = "Hardware encoder event timeout (" + HrToHex(evHrLoop) + ")";
            break;
        }

        MediaEventType met = MEUnknown;
        ev->GetType(&met);

        if (met == METransformNeedInput) {
            if (stopRequested_.load() || impl->capture.IsSourceClosed()) {
                if (!draining) {
                    draining = true;
                    impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                    impl->mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
                }
                continue;
            }

            // Sub-millisecond high-resolution hardware timer pacing (zero CPU spin, <0.3ms jitter)
            double targetSec = static_cast<double>(nextFrameIdx) * framePeriodSec;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            double elapsedSec = static_cast<double>(now.QuadPart - impl->qpcStart.QuadPart) /
                                static_cast<double>(impl->qpcFreq.QuadPart);

            while (elapsedSec < targetSec && !stopRequested_.load()) {
                double remSec = targetSec - elapsedSec;
                if (hPaceTimer && remSec > 0.0004) {
                    // Sleep in <=5ms slices via high-res timer so Stop() remains instantaneous
                    double waitSec = std::min(remSec - 0.00025, 0.005);
                    if (waitSec > 0.0001) {
                        LARGE_INTEGER due{};
                        due.QuadPart = -static_cast<LONGLONG>(waitSec * 10000000.0);
                        SetWaitableTimerEx(hPaceTimer, &due, 0, nullptr, nullptr, nullptr, 0);
                        WaitForSingleObject(hPaceTimer, 10);
                    } else {
                        YieldProcessor();
                    }
                } else if (remSec > 0.002) {
                    Sleep(static_cast<DWORD>(std::min(remSec * 1000.0 - 1.0, 5.0)));
                } else {
                    YieldProcessor();
                }
                QueryPerformanceCounter(&now);
                elapsedSec = static_cast<double>(now.QuadPart - impl->qpcStart.QuadPart) /
                             static_cast<double>(impl->qpcFreq.QuadPart);
            }
            if (stopRequested_.load()) {
                if (!draining) {
                    draining = true;
                    impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                    impl->mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
                }
                continue;
            }

            // If real time jumped past >1.5 frame intervals, advance frame index to stay locked to A/V QPC clock
            if (elapsedSec > targetSec + framePeriodSec * 1.5) {
                uint64_t catchupIdx = static_cast<uint64_t>(std::floor(elapsedSec * fps));
                if (catchupIdx > nextFrameIdx) {
                    droppedFrames += (catchupIdx - nextFrameIdx);
                    nextFrameIdx = catchupIdx;
                }
            }

            // Acquire a free NV12 ring-buffer GPU surface (6 surfaces max).
            // Never drop a consumed METransformNeedInput token without ProcessInput or DRAIN!
            int slot = -1;
            while (slot < 0 && !stopRequested_.load()) {
                slot = impl->pool.AcquireSlot(50);
            }
            if (slot < 0 || stopRequested_.load()) {
                if (slot >= 0) impl->pool.ReleaseSlot(slot);
                if (!draining) {
                    draining = true;
                    impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                    impl->mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
                }
                continue;
            }

            // Zero-copy GPU capture -> (optional SGSR v1 upscale) -> D3D11 VideoProcessor BT.709 NV12!
            ComPtr<ID3D11Texture2D> capTex;
            int capSlot = -1;
            uint32_t curW = 0, curH = 0;
            uint64_t capGen = 0;
            if (impl->capture.AcquireLatestFrame(capTex, capSlot, curW, curH, capGen)) {
                if (curW >= 16 && curH >= 16) {
                    if (curW != impl->vpSrcW || curH != impl->vpSrcH) {
                        std::string resizeErr;
                        if (impl->ConfigureVideoProcessor(curW, curH, true, resizeErr)) {
                            std::lock_guard<std::mutex> lk(statsMtx_);
                            stats_.capWidth = curW;
                            stats_.capHeight = curH;
                            stats_.upscalerActive = impl->useSgsr;
                        }
                    }

                    if (impl->useSgsr && impl->sgsrVpInView) {
                        if (capSlot >= 0 && capSlot < 2 &&
                            (!impl->srcSrvs[capSlot] || impl->srcSrvGen[capSlot] != capGen)) {
                            impl->srcSrvs[capSlot].Reset();
                            if (SUCCEEDED(impl->dev->CreateShaderResourceView(
                                    capTex.Get(), nullptr, &impl->srcSrvs[capSlot]))) {
                                impl->srcSrvGen[capSlot] = capGen;
                            }
                        }
                        if (capSlot >= 0 && capSlot < 2 && impl->srcSrvs[capSlot]) {
                            impl->RunSgsrUpscale(impl->srcSrvs[capSlot].Get());
                            D3D11_VIDEO_PROCESSOR_STREAM stream{};
                            stream.Enable = TRUE;
                            stream.pInputSurface = impl->sgsrVpInView.Get();
                            impl->vctx->VideoProcessorBlt(impl->vp.Get(), impl->pool.views[slot].Get(),
                                                          static_cast<UINT>(nextFrameIdx), 1, &stream);
                            impl->ctx->Flush();
                        }
                    } else {
                        if (capSlot >= 0 && capSlot < 2 &&
                            (!impl->srcVpInViews[capSlot] || impl->srcVpInGen[capSlot] != capGen)) {
                            impl->srcVpInViews[capSlot].Reset();
                            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC newIvd{};
                            newIvd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                            newIvd.Texture2D.MipSlice = 0;
                            if (SUCCEEDED(impl->vdev->CreateVideoProcessorInputView(
                                    capTex.Get(), impl->vpEnum.Get(), &newIvd, &impl->srcVpInViews[capSlot]))) {
                                impl->srcVpInGen[capSlot] = capGen;
                            }
                        }

                        if (capSlot >= 0 && capSlot < 2 && impl->srcVpInViews[capSlot]) {
                            D3D11_VIDEO_PROCESSOR_STREAM stream{};
                            stream.Enable = TRUE;
                            stream.pInputSurface = impl->srcVpInViews[capSlot].Get();
                            impl->vctx->VideoProcessorBlt(impl->vp.Get(), impl->pool.views[slot].Get(),
                                                          static_cast<UINT>(nextFrameIdx), 1, &stream);
                            impl->ctx->Flush();
                        }
                    }
                }
                impl->capture.ReleaseAcquiredFrame();
            }

            // Wrap NV12 D3D11 surface into zero-copy tracked MF sample
            ComPtr<IMFTrackedSample> tracked;
            ComPtr<IMFSample> sample;
            if (SUCCEEDED(MFCreateTrackedSample(&tracked))) {
                tracked.As(&sample);
                auto* cb = new Nv12SurfacePool::ReleaseCb(&impl->pool, slot);
                tracked->SetAllocator(cb, nullptr);
                cb->Release();
            } else {
                MFCreateSample(&sample);
                impl->pool.ReleaseSlot(slot);
            }

            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),
                                                    impl->pool.textures[slot].Get(), 0, FALSE, &buf))) {
                ComPtr<IMF2DBuffer> buf2d;
                if (SUCCEEDED(buf.As(&buf2d))) {
                    DWORD len = 0;
                    if (SUCCEEDED(buf2d->GetContiguousLength(&len))) buf->SetCurrentLength(len);
                }
                sample->AddBuffer(buf.Get());
                LONGLONG pts100ns = static_cast<LONGLONG>((nextFrameIdx * 10000000ULL) / fpsU64);
                LONGLONG nextPts100ns = static_cast<LONGLONG>(((nextFrameIdx + 1) * 10000000ULL) / fpsU64);
                sample->SetSampleTime(pts100ns);
                sample->SetSampleDuration(nextPts100ns - pts100ns);

                hr = impl->mft->ProcessInput(0, sample.Get(), 0);
                if (FAILED(hr)) {
                    ++droppedFrames;
                }
            }

            ++nextFrameIdx;

        } else if (met == METransformHaveOutput) {
            MFT_OUTPUT_DATA_BUFFER odb{};
            odb.dwStreamID = 0;
            ComPtr<IMFSample> allocSample;
            if (!impl->mftProvidesSamples) {
                MFCreateSample(&allocSample);
                ComPtr<IMFMediaBuffer> mb;
                MFCreateMemoryBuffer(impl->mftOutBufSize, &mb);
                allocSample->AddBuffer(mb.Get());
                odb.pSample = allocSample.Get();
            }

            DWORD status = 0;
            hr = impl->mft->ProcessOutput(0, 1, &odb, &status);
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                ComPtr<IMFMediaType> newOut;
                if (SUCCEEDED(impl->mft->GetOutputAvailableType(0, 0, &newOut))) {
                    impl->mft->SetOutputType(0, newOut.Get(), 0);
                }
            } else if (SUCCEEDED(hr) && odb.pSample) {
                ComPtr<IMFSample> outS;
                if (impl->mftProvidesSamples) outS.Attach(odb.pSample);
                else outS = odb.pSample;

                LONGLONG sampleTime100ns = 0;
                outS->GetSampleTime(&sampleTime100ns);
                bool isKey = (MFGetAttributeUINT32(outS.Get(), MFSampleExtension_CleanPoint, 0) != 0);

                ComPtr<IMFMediaBuffer> contig;
                if (SUCCEEDED(outS->ConvertToContiguousBuffer(&contig))) {
                    BYTE* pData = nullptr;
                    DWORD maxLen = 0, curLen = 0;
                    if (SUCCEEDED(contig->Lock(&pData, &maxLen, &curLen)) && curLen > 0) {
                        if (impl->muxer) impl->muxer->WriteVideoFrame(pData, curLen, sampleTime100ns, isKey);
                        contig->Unlock();

                        ++encodedFrames;
                        LARGE_INTEGER now{};
                        QueryPerformanceCounter(&now);
                        double nowSec = static_cast<double>(now.QuadPart - impl->qpcStart.QuadPart) /
                                        static_cast<double>(impl->qpcFreq.QuadPart);
                        rollingOut.push_back({nowSec, curLen});
                        while (!rollingOut.empty() && (nowSec - rollingOut.front().tSec) > 1.0) {
                            rollingOut.pop_front();
                        }

                        // Update live telemetry snapshot
                        double winDur = (rollingOut.size() >= 2)
                            ? std::max(0.25, rollingOut.back().tSec - rollingOut.front().tSec)
                            : std::max(0.25, nowSec);
                        uint64_t winBytes = 0;
                        for (const auto& s : rollingOut) winBytes += s.bytes;

                        std::lock_guard<std::mutex> lk(statsMtx_);
                        stats_.encodedFrames = encodedFrames;
                        stats_.droppedFrames = droppedFrames;
                        stats_.elapsedSec = nowSec;
                        stats_.liveFps = (rollingOut.size() >= 2)
                            ? (static_cast<double>(rollingOut.size() - 1) / winDur)
                            : (nowSec > 0.05 ? encodedFrames / nowSec : 0.0);
                        stats_.liveBitrateMbps = (winBytes * 8.0) / winDur / 1e6;
                        stats_.fileBytes = impl->muxer ? impl->muxer->GetBytesWritten() : 0;
                    }
                }
            }
            if (odb.pEvents) odb.pEvents->Release();

        } else if (met == METransformDrainComplete) {
            break;
        } else if (met == MEError) {
            HRESULT evHr = E_FAIL;
            ev->GetStatus(&evHr);
            std::lock_guard<std::mutex> lk(statsMtx_);
            stats_.lastError = "Hardware MFT MEError (" + HrToHex(evHr) + ")";
            break;
        }
    }

    // Graceful teardown on the exact MTA thread that created all COM/D3D11/MFT objects
    impl->audio.Stop();
    impl->capture.Stop();
    if (impl->muxer) impl->muxer->Finalize();

    {
        std::lock_guard<std::mutex> lk(statsMtx_);
        stats_.isRecording = false;
        stats_.fileBytes = impl->muxer ? impl->muxer->GetBytesWritten() : 0;
    }
    recording_.store(false);

    delete impl;

    if (hPaceTimer) CloseHandle(hPaceTimer);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    winrt::uninit_apartment();
    timeEndPeriod(1);
}
