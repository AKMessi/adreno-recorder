#include "screen_capture.h"

#include <dwmapi.h>
#include <dxgi1_2.h>
#include <psapi.h>

#include <inspectable.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <sstream>

using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;
namespace wgdd = winrt::Windows::Graphics::DirectX::Direct3D11;

// Needed to unwrap ID3D11Texture2D from WinRT IDirect3DSurface
struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1")) IDirect3DDxgiInterfaceAccess : ::IUnknown {
    virtual HRESULT __stdcall GetInterface(GUID const& id, void** object) = 0;
};

// ============================================================
// Multi-API Display Capability & Physical Native Panel Query
// (Unaffected by DPI scaling, Exclusive Fullscreen, or Auto SR)
// ============================================================
bool QueryMonitorDisplayCaps(HMONITOR hMon, DisplayCaps& outCaps) {
    outCaps = {};
    if (!hMon) return false;

    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) return false;

    const uint32_t curW = static_cast<uint32_t>(std::max<LONG>(0, mi.rcMonitor.right - mi.rcMonitor.left));
    const uint32_t curH = static_cast<uint32_t>(std::max<LONG>(0, mi.rcMonitor.bottom - mi.rcMonitor.top));
    outCaps.currentWidth = curW;
    outCaps.currentHeight = curH;

    // 1. Persisted desktop registry mode (unaffected by Exclusive Fullscreen CDS_FULLSCREEN or Auto SR)
    uint32_t regW = 0, regH = 0, regHz = 0;
    DEVMODEW regDm{};
    regDm.dmSize = sizeof(regDm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &regDm) &&
        regDm.dmPelsWidth > 0 && regDm.dmPelsHeight > 0) {
        regW = regDm.dmPelsWidth;
        regH = regDm.dmPelsHeight;
        regHz = regDm.dmDisplayFrequency;
    }

    // 2. Hardware display modes exposed by the display driver for this output
    uint32_t enumMaxW = 0, enumMaxH = 0, maxHz = regHz;
    DEVMODEW modeDm{};
    modeDm.dmSize = sizeof(modeDm);
    for (DWORD modeIdx = 0; EnumDisplaySettingsExW(mi.szDevice, modeIdx, &modeDm, 0); ++modeIdx) {
        if (modeDm.dmPelsWidth >= 640 && modeDm.dmPelsHeight >= 480 &&
            modeDm.dmPelsWidth <= 7680 && modeDm.dmPelsHeight <= 4320) {
            if (static_cast<uint64_t>(modeDm.dmPelsWidth) * modeDm.dmPelsHeight >
                static_cast<uint64_t>(enumMaxW) * enumMaxH) {
                enumMaxW = modeDm.dmPelsWidth;
                enumMaxH = modeDm.dmPelsHeight;
            }
            if (modeDm.dmDisplayFrequency > maxHz && modeDm.dmDisplayFrequency <= 480) {
                maxHz = modeDm.dmDisplayFrequency;
            }
        }
        modeDm.dmSize = sizeof(modeDm);
    }

    // 3. QueryDisplayConfig: EDID TargetPreferredMode + Physical Active Signal Timing (rotation-aware)
    uint32_t edidW = 0, edidH = 0;
    uint32_t qdcW = 0, qdcH = 0;
    UINT32 numPaths = 0, numModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) == ERROR_SUCCESS &&
        numPaths > 0 && numModes > 0) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(),
                               &numModes, modes.data(), nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < numPaths; ++i) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
                srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                srcName.header.size = sizeof(srcName);
                srcName.header.adapterId = paths[i].sourceInfo.adapterId;
                srcName.header.id = paths[i].sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&srcName.header) == ERROR_SUCCESS &&
                    wcscmp(srcName.viewGdiDeviceName, mi.szDevice) == 0) {
                    const auto rot = paths[i].targetInfo.rotation;
                    const bool rotated = (rot == DISPLAYCONFIG_ROTATION_ROTATE90 ||
                                          rot == DISPLAYCONFIG_ROTATION_ROTATE270);

                    // Monitor's EDID preferred native mode (authoritative even if desktop was lowered!)
                    DISPLAYCONFIG_TARGET_PREFERRED_MODE pref{};
                    pref.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
                    pref.header.size = sizeof(pref);
                    pref.header.adapterId = paths[i].targetInfo.adapterId;
                    pref.header.id = paths[i].targetInfo.id;
                    if (DisplayConfigGetDeviceInfo(&pref.header) == ERROR_SUCCESS &&
                        pref.width > 0 && pref.height > 0) {
                        edidW = pref.width;
                        edidH = pref.height;
                        if (rotated) std::swap(edidW, edidH);
                    }

                    // Physical active timing sent to panel
                    UINT32 tIdx = paths[i].targetInfo.modeInfoIdx;
                    if (tIdx < numModes && modes[tIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
                        uint32_t aw = modes[tIdx].targetMode.targetVideoSignalInfo.activeSize.cx;
                        uint32_t ah = modes[tIdx].targetMode.targetVideoSignalInfo.activeSize.cy;
                        if (rotated) std::swap(aw, ah);
                        if (aw > 0 && ah > 0) {
                            qdcW = aw;
                            qdcH = ah;
                        }
                    }
                    break;
                }
            }
        }
    }

    // Physical panel native resolution: prefer EDID preferred mode, then max(QDC active, Registry), else current
    auto pickLarger = [](uint32_t& bw, uint32_t& bh, uint32_t cw, uint32_t ch, uint32_t maxAllowedW, uint32_t maxAllowedH) {
        if (cw > 0 && ch > 0 && cw <= maxAllowedW && ch <= maxAllowedH &&
            static_cast<uint64_t>(cw) * ch > static_cast<uint64_t>(bw) * bh) {
            bw = cw;
            bh = ch;
        }
    };

    uint32_t natW = 0, natH = 0;
    if (edidW > 0 && edidH > 0 && edidW <= 7680 && edidH <= 4320) {
        natW = edidW;
        natH = edidH;
    } else {
        pickLarger(natW, natH, regW, regH, 7680, 4320);
        pickLarger(natW, natH, qdcW, qdcH, 7680, 4320);
        if (natW == 0 || natH == 0) {
            natW = curW;
            natH = curH;
        }
    }

    // Maximum genuine hardware capability across EDID, QDC active, Registry, driver modes, and current
    uint32_t maxW = natW, maxH = natH;
    pickLarger(maxW, maxH, edidW, edidH, 7680, 4320);
    pickLarger(maxW, maxH, qdcW, qdcH, 7680, 4320);
    pickLarger(maxW, maxH, regW, regH, 7680, 4320);
    pickLarger(maxW, maxH, enumMaxW, enumMaxH, 7680, 4320);
    pickLarger(maxW, maxH, curW, curH, 7680, 4320);

    outCaps.nativeWidth = natW;
    outCaps.nativeHeight = natH;
    outCaps.maxWidth = maxW;
    outCaps.maxHeight = maxH;
    outCaps.maxRefreshHz = (maxHz >= 24) ? maxHz : 60u;

    // Orientation-independent 1440p / 4K capability gates (handles 16:9, 16:10, 3:2, ultrawide, portrait)
    const uint32_t maxLong = std::max(maxW, maxH);
    const uint32_t maxShort = std::min(maxW, maxH);
    outCaps.supports1440p = (maxLong >= 2560 && maxShort >= 1440);
    outCaps.supports4K    = (maxLong >= 3840 && maxShort >= 2160);
    return (outCaps.nativeWidth > 0 && outCaps.nativeHeight > 0);
}

bool QueryMonitorNativeResolution(HMONITOR hMon, uint32_t& outW, uint32_t& outH) {
    DisplayCaps caps{};
    if (!QueryMonitorDisplayCaps(hMon, caps)) {
        outW = 0;
        outH = 0;
        return false;
    }
    outW = caps.nativeWidth;
    outH = caps.nativeHeight;
    return true;
}

// ============================================================
// Source Enumeration (Monitors + Capturable Game/App Windows)
// ============================================================
namespace {

struct MonitorEnumCtx {
    std::vector<CaptureSource>* list;
    int index = 0;
};

BOOL CALLBACK MonitorEnumProc(HMONITOR hMon, HDC, LPRECT, LPARAM lParam) {
    auto* ctx = reinterpret_cast<MonitorEnumCtx*>(lParam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        ++ctx->index;
        DisplayCaps caps{};
        QueryMonitorDisplayCaps(hMon, caps);
        uint32_t w = caps.currentWidth;
        uint32_t h = caps.currentHeight;
        uint32_t natW = caps.nativeWidth > 0 ? caps.nativeWidth : w;
        uint32_t natH = caps.nativeHeight > 0 ? caps.nativeHeight : h;
        bool primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        std::wostringstream ws;
        ws << L"[Monitor " << ctx->index << (primary ? L" - Primary" : L"") << L"] "
           << w << L"x" << h;
        if (natW > 0 && natH > 0 && (natW != w || natH != h)) {
            ws << L" (Panel Native: " << natW << L"x" << natH << L")";
        }
        if (caps.maxRefreshHz > 0) {
            ws << L" @" << caps.maxRefreshHz << L"Hz";
        }

        CaptureSource src{};
        src.isMonitor = true;
        src.hMonitor = hMon;
        src.deviceName = mi.szDevice;
        src.label = ws.str();
        src.width = w;
        src.height = h;
        src.nativeWidth = natW;
        src.nativeHeight = natH;
        src.displayCaps = caps;
        ctx->list->push_back(std::move(src));
    }
    return TRUE;
}

struct WindowEnumCtx {
    std::vector<CaptureSource>* list;
    HWND excludeWnd;
    DWORD selfPid;
};

BOOL CALLBACK WindowEnumProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<WindowEnumCtx*>(lParam);
    if (hwnd == ctx->excludeWnd) return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx->selfPid) return TRUE;

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return TRUE;

    // Skip cloaked UWP / virtual desktop windows
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return TRUE;
    }

    int titleLen = GetWindowTextLengthW(hwnd);
    if (titleLen <= 0) return TRUE;
    std::wstring title(titleLen + 1, L'\0');
    GetWindowTextW(hwnd, title.data(), titleLen + 1);
    title.resize(wcslen(title.c_str()));
    if (title.empty()) return TRUE;

    // Skip Shell / Desktop pseudo-windows
    wchar_t clsName[128] = {};
    GetClassNameW(hwnd, clsName, 128);
    if (wcscmp(clsName, L"Progman") == 0 || wcscmp(clsName, L"WorkerW") == 0 ||
        wcscmp(clsName, L"Windows.UI.Core.CoreWindow") == 0) {
        return TRUE;
    }

    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return TRUE;
    uint32_t w = static_cast<uint32_t>(std::max<LONG>(0, rc.right - rc.left));
    uint32_t h = static_cast<uint32_t>(std::max<LONG>(0, rc.bottom - rc.top));
    if (w < 64 || h < 64) return TRUE;

    // Fetch executable basename for clarity
    std::wstring exeBase;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProc) {
        wchar_t pathBuf[MAX_PATH] = {};
        DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &sz)) {
            const wchar_t* slash = wcsrchr(pathBuf, L'\\');
            exeBase = slash ? (slash + 1) : pathBuf;
        }
        CloseHandle(hProc);
    }

    if (title.size() > 54) title = title.substr(0, 51) + L"...";
    std::wostringstream ws;
    ws << L"[Window] " << title;
    if (!exeBase.empty()) ws << L" (" << exeBase << L")";

    DisplayCaps caps{};
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (hMon) {
        QueryMonitorDisplayCaps(hMon, caps);
    }
    uint32_t natW = (caps.nativeWidth > 0) ? caps.nativeWidth : w;
    uint32_t natH = (caps.nativeHeight > 0) ? caps.nativeHeight : h;

    CaptureSource src{};
    src.isMonitor = false;
    src.hMonitor = hMon;
    src.hwnd = hwnd;
    src.label = ws.str();
    src.width = w;
    src.height = h;
    src.nativeWidth = natW;
    src.nativeHeight = natH;
    src.displayCaps = caps;
    ctx->list->push_back(std::move(src));
    return TRUE;
}

} // namespace

std::vector<CaptureSource> EnumerateCaptureSources(HWND excludeWindow) {
    std::vector<CaptureSource> sources;
    MonitorEnumCtx mctx{&sources, 0};
    EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, reinterpret_cast<LPARAM>(&mctx));

    WindowEnumCtx wctx{&sources, excludeWindow, GetCurrentProcessId()};
    EnumWindows(WindowEnumProc, reinterpret_cast<LPARAM>(&wctx));
    return sources;
}

// ============================================================
// ScreenCapture Implementation
// ============================================================
struct ScreenCapture::WgcImpl {
    wgdd::IDirect3DDevice winrtDevice{nullptr};
    wgc::GraphicsCaptureItem item{nullptr};
    wgc::Direct3D11CaptureFramePool framePool{nullptr};
    wgc::GraphicsCaptureSession session{nullptr};
    winrt::Windows::Graphics::SizeInt32 lastSize{0, 0};
    winrt::event_token frameArrivedToken{};
    winrt::event_token closedToken{};
};

struct ScreenCapture::DxgiImpl {
    ComPtr<IDXGIOutput1> out1;
    ComPtr<IDXGIOutputDuplication> dupl;
    uint32_t width = 0;
    uint32_t height = 0;
};

ScreenCapture::~ScreenCapture() {
    Stop();
}

void ScreenCapture::StopWgcOnly() {
    if (wgc_) {
        try {
            if (wgc_->framePool) wgc_->framePool.FrameArrived(wgc_->frameArrivedToken);
            if (wgc_->item) wgc_->item.Closed(wgc_->closedToken);
            if (wgc_->session) wgc_->session.Close();
            if (wgc_->framePool) wgc_->framePool.Close();
        } catch (...) {}
        delete wgc_;
        wgc_ = nullptr;
    }
}

bool ScreenCapture::Start(ID3D11Device* device, ID3D11DeviceContext* context,
                          const CaptureSource& source, std::string& outError) {
    Stop();
    dev_ = device;
    ctx_ = context;
    hasFrame_.store(false);
    sourceClosed_.store(false);
    firstFrameQpc_.store(0);
    usingWgc_ = false;
    captureMethodName_ = "WGC";
    {
        std::lock_guard<std::mutex> lk(frameMtx_);
        for (auto& s : slots_) { s.tex.Reset(); s.w = 0; s.h = 0; s.gen = 0; }
        latestSlot_ = -1;
        readerSlot_ = -1;
    }

    if (source.syntheticTestMode != 0) {
        usingWgc_ = false;
        captureMethodName_ = "GPU-TestSrc";
        dxgiRunning_.store(true);
        dxgiThread_ = std::thread(&ScreenCapture::SyntheticTestLoop, this, source.syntheticTestMode);
        return true;
    }

    std::string wgcErr;
    if (StartWgc(device, context, source, wgcErr)) {
        usingWgc_ = true;
        captureMethodName_ = "WGC";

        // Auto SR / Exclusive Fullscreen probe:
        // If WGC reports a lowered logical resolution (e.g. 1600x900) below the physical panel's
        // native resolution (e.g. 1920x1200), check whether IDXGIOutputDuplication exposes a
        // strictly larger post-Auto-SR surface. If yes, prefer DXGI; otherwise keep WGC + SGSR v1.
        if (source.isMonitor && source.hMonitor && wgc_ &&
            source.nativeWidth > 0 && source.nativeHeight > 0) {
            uint32_t wgcW = static_cast<uint32_t>(std::max<int32_t>(0, wgc_->lastSize.Width));
            uint32_t wgcH = static_cast<uint32_t>(std::max<int32_t>(0, wgc_->lastSize.Height));
            if (wgcW < source.nativeWidth || wgcH < source.nativeHeight) {
                std::string probeErr;
                if (StartDxgiFallback(device, context, source.hMonitor, wgcW, wgcH, true, probeErr)) {
                    usingWgc_ = false;
                    captureMethodName_ = "DXGI-AutoSR";
                }
            }
        }
        return true;
    }

    // Fallback to DXGI Desktop Duplication for monitors if WGC failed
    if (source.isMonitor && source.hMonitor) {
        std::string dxgiErr;
        if (StartDxgiFallback(device, context, source.hMonitor, 0, 0, false, dxgiErr)) {
            usingWgc_ = false;
            captureMethodName_ = "DXGI";
            return true;
        }
        outError = "WGC failed (" + wgcErr + "); DXGI fallback failed (" + dxgiErr + ")";
        return false;
    }

    outError = "Windows.Graphics.Capture failed: " + wgcErr;
    return false;
}

bool ScreenCapture::StartWgc(ID3D11Device* device, ID3D11DeviceContext*,
                             const CaptureSource& source, std::string& outError) {
    try {
        if (!wgc::GraphicsCaptureSession::IsSupported()) {
            outError = "GraphicsCaptureSession::IsSupported() returned false";
            return false;
        }

        ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) {
            outError = "QI IDXGIDevice failed";
            return false;
        }

        ComPtr<IInspectable> insp;
        HRESULT hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), &insp);
        if (FAILED(hr)) {
            outError = "CreateDirect3D11DeviceFromDXGIDevice failed";
            return false;
        }

        auto impl = new WgcImpl();
        winrt::copy_from_abi(impl->winrtDevice, insp.Get());

        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        if (source.isMonitor) {
            hr = interop->CreateForMonitor(source.hMonitor,
                                           winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                                           winrt::put_abi(impl->item));
        } else {
            hr = interop->CreateForWindow(source.hwnd,
                                          winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                                          winrt::put_abi(impl->item));
        }
        if (FAILED(hr) || !impl->item) {
            delete impl;
            outError = "IGraphicsCaptureItemInterop Create failed";
            return false;
        }

        impl->lastSize = impl->item.Size();
        if (impl->lastSize.Width <= 0 || impl->lastSize.Height <= 0) {
            delete impl;
            outError = "Capture target has zero dimensions (window may be minimized or uncapturable)";
            return false;
        }

        impl->framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            impl->winrtDevice,
            wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            3,
            impl->lastSize);

        impl->session = impl->framePool.CreateCaptureSession(impl->item);
        try {
            impl->session.IsCursorCaptureEnabled(true);
        } catch (...) {}
        try {
            impl->session.IsBorderRequired(false);
        } catch (...) {}

        wgc_ = impl;

        impl->closedToken = impl->item.Closed([this](auto&&, auto&&) {
            sourceClosed_.store(true);
        });

        impl->frameArrivedToken = impl->framePool.FrameArrived(
            [this](wgc::Direct3D11CaptureFramePool const& sender, winrt::Windows::Foundation::IInspectable const&) {
                if (!wgc_) return;
                try {
                    // Drain any queued frames and copy ONLY the freshest one (prevents 3-buffer pool stall
                    // and eliminates wasted GPU copies on stale frames during 3D gameplay!)
                    wgc::Direct3D11CaptureFrame frame{nullptr};
                    while (auto next = sender.TryGetNextFrame()) {
                        if (frame) frame.Close();
                        frame = std::move(next);
                    }
                    if (!frame) return;

                    auto contentSize = frame.ContentSize();
                    auto surface = frame.Surface();
                    if (surface && contentSize.Width > 0 && contentSize.Height > 0) {
                        auto access = surface.as<IDirect3DDxgiInterfaceAccess>();
                        ComPtr<ID3D11Texture2D> frameTex;
                        if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&frameTex))) && frameTex) {
                            UpdateLatestFrameGpu(frameTex.Get(),
                                                 static_cast<uint32_t>(contentSize.Width),
                                                 static_cast<uint32_t>(contentSize.Height));
                        }
                    }

                    bool needsRecreate = (contentSize.Width != wgc_->lastSize.Width ||
                                          contentSize.Height != wgc_->lastSize.Height);
                    frame.Close();

                    if (needsRecreate && contentSize.Width > 0 && contentSize.Height > 0) {
                        wgc_->lastSize = contentSize;
                        sender.Recreate(wgc_->winrtDevice,
                                        wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                        3,
                                        contentSize);
                    }
                } catch (...) {}
            });

        impl->session.StartCapture();
        return true;
    } catch (winrt::hresult_error const& e) {
        outError = winrt::to_string(e.message());
        return false;
    } catch (...) {
        outError = "Unexpected exception initializing WGC";
        return false;
    }
}

bool ScreenCapture::StartDxgiFallback(ID3D11Device* device, ID3D11DeviceContext*,
                                      HMONITOR hMonitor, uint32_t minLargerW, uint32_t minLargerH,
                                      bool stopWgcFirst, std::string& outError) {
    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) {
        outError = "QI IDXGIDevice failed";
        return false;
    }
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDev->GetAdapter(&adapter))) {
        outError = "GetAdapter failed";
        return false;
    }

    ComPtr<IDXGIOutput> matchedOut;
    for (UINT i = 0; ; ++i) {
        ComPtr<IDXGIOutput> out;
        if (adapter->EnumOutputs(i, &out) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_OUTPUT_DESC od{};
        if (SUCCEEDED(out->GetDesc(&od)) && od.Monitor == hMonitor) {
            matchedOut = out;
            break;
        }
    }
    if (!matchedOut) {
        outError = "Monitor not found on DXGI adapter";
        return false;
    }

    ComPtr<IDXGIOutput1> out1;
    if (FAILED(matchedOut.As(&out1))) {
        outError = "QI IDXGIOutput1 failed";
        return false;
    }

    auto impl = new DxgiImpl();
    impl->out1 = out1;
    HRESULT hr = out1->DuplicateOutput(device, &impl->dupl);
    if (FAILED(hr)) {
        delete impl;
        outError = "DuplicateOutput failed";
        return false;
    }
    DXGI_OUTDUPL_DESC dd{};
    impl->dupl->GetDesc(&dd);
    impl->width = dd.ModeDesc.Width;
    impl->height = dd.ModeDesc.Height;

    // When probing post-Auto-SR capture, only switch away from WGC if DXGI exposes strictly larger dimensions
    if ((minLargerW > 0 || minLargerH > 0) &&
        !(impl->width > minLargerW || impl->height > minLargerH)) {
        delete impl;
        outError = "DXGI mode is not larger than WGC";
        return false;
    }

    // Tear down WGC & clear any pre-Auto-SR WGC frame cleanly BEFORE launching DXGI loop
    if (stopWgcFirst) {
        StopWgcOnly();
        {
            std::lock_guard<std::mutex> lk(frameMtx_);
            for (auto& s : slots_) { s.tex.Reset(); s.w = 0; s.h = 0; s.gen = 0; }
            latestSlot_ = -1;
            readerSlot_ = -1;
        }
        hasFrame_.store(false);
        firstFrameQpc_.store(0);
    }

    dxgi_ = impl;
    dxgiRunning_.store(true);
    dxgiThread_ = std::thread(&ScreenCapture::DxgiLoop, this);
    return true;
}

void ScreenCapture::DxgiLoop() {
    while (dxgiRunning_.load() && dxgi_) {
        if (!dxgi_->dupl) {
            if (!dxgi_->out1 || !dev_) {
                sourceClosed_.store(true);
                break;
            }
            // Recover seamlessly across Exclusive Fullscreen / Auto SR display mode switches
            bool recovered = false;
            for (int attempt = 0; attempt < 60 && dxgiRunning_.load(); ++attempt) {
                Sleep(50);
                ComPtr<IDXGIOutputDuplication> newDupl;
                if (SUCCEEDED(dxgi_->out1->DuplicateOutput(dev_.Get(), &newDupl)) && newDupl) {
                    DXGI_OUTDUPL_DESC dd{};
                    newDupl->GetDesc(&dd);
                    dxgi_->dupl = newDupl;
                    dxgi_->width = dd.ModeDesc.Width;
                    dxgi_->height = dd.ModeDesc.Height;
                    recovered = true;
                    break;
                }
            }
            if (!recovered) {
                sourceClosed_.store(true);
                break;
            }
            continue;
        }

        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dxgi_->dupl->AcquireNextFrame(16, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (FAILED(hr)) {
            if (hr == DXGI_ERROR_ACCESS_LOST) {
                dxgi_->dupl.Reset();
                continue;
            }
            Sleep(10);
            continue;
        }
        ComPtr<ID3D11Texture2D> tex;
        if (SUCCEEDED(res.As(&tex)) && tex) {
            UpdateLatestFrameGpu(tex.Get(), dxgi_->width, dxgi_->height);
        }
        dxgi_->dupl->ReleaseFrame();
    }
}

void ScreenCapture::SyntheticTestLoop(int mode) {
    // CLI automated verification feeder: generates crisp 60 Hz BGRA GPU textures with HUD text,
    // diagonal fine lines, sweeping motion bars, 4px cyan frame border, and exact BT.709 color patches.
    auto renderToTex = [&](uint32_t w, uint32_t h, uint32_t frameIdx, ComPtr<ID3D11Texture2D>& outTex) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(w);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(h); // top-down BGRA
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HDC memDC = CreateCompatibleDC(nullptr);
        HBITMAP dib = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dib || !bits) {
            if (dib) DeleteObject(dib);
            DeleteDC(memDC);
            return;
        }
        HGDIOBJ oldBmp = SelectObject(memDC, dib);

        // Dark game-like gradient background + diagonal sharpness lines
        uint8_t* p = static_cast<uint8_t*>(bits);
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t* row = p + y * w * 4;
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t r = static_cast<uint8_t>(18 + (x * 48) / w);
                uint8_t g = static_cast<uint8_t>(26 + (y * 54) / h);
                uint8_t b = static_cast<uint8_t>(44 + ((x + y) * 32) / (w + h));
                if (x >= 80 && x < 460 && y >= 220 && y < 480) {
                    r = 18; g = 22; b = 30;
                    if (((x + y) % 24) == 0 || ((x + 1000 - y) % 24) == 0) {
                        r = 235; g = 242; b = 255;
                    }
                }
                row[x * 4 + 0] = b;
                row[x * 4 + 1] = g;
                row[x * 4 + 2] = r;
                row[x * 4 + 3] = 255;
            }
        }

        // Sweeping white vertical bar (smooth 60 FPS motion check)
        int barX = static_cast<int>((frameIdx * 16) % w);
        RECT barRc = {std::max(0, barX - 8), 0, std::min<int>(w, barX + 8), static_cast<int>(h)};
        HBRUSH whiteBr = CreateSolidBrush(RGB(255, 255, 255));
        FillRect(memDC, &barRc, whiteBr);
        DeleteObject(whiteBr);

        // Crisp HUD box + real Windows antialiased text (tests SGSR v1 text sharpness!)
        RECT hudRc = {28, 28, 660, 152};
        HBRUSH hudBg = CreateSolidBrush(RGB(12, 16, 24));
        FillRect(memDC, &hudRc, hudBg);
        DeleteObject(hudBg);
        HBRUSH hudBorder = CreateSolidBrush(RGB(64, 200, 255));
        FrameRect(memDC, &hudRc, hudBorder);
        DeleteObject(hudBorder);

        SetBkMode(memDC, TRANSPARENT);
        HFONT fBig = CreateFontW(-28, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Consolas");
        HFONT fSmall = CreateFontW(-18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HGDIOBJ oldF = SelectObject(memDC, fBig);
        SetTextColor(memDC, RGB(52, 255, 118));
        wchar_t line1[128];
        swprintf_s(line1, L"FPS: 60.0  HP: 100/100  FRAME %04u", frameIdx);
        RECT r1 = {44, 40, 644, 82};
        DrawTextW(memDC, line1, -1, &r1, DT_LEFT | DT_SINGLELINE);

        SelectObject(memDC, fSmall);
        SetTextColor(memDC, RGB(240, 246, 255));
        wchar_t line2[128];
        swprintf_s(line2, L"SRC %ux%u -> SGSR v1 Edge-Directed GPU Upscale  |  AMMO 30/90", w, h);
        RECT r2 = {44, 92, 644, 134};
        DrawTextW(memDC, line2, -1, &r2, DT_LEFT | DT_SINGLELINE);
        SelectObject(memDC, oldF);
        DeleteObject(fBig);
        DeleteObject(fSmall);

        // Exact BT.709 color calibration patches in bottom-right (6 x 72x72)
        const COLORREF cols[6] = {
            RGB(255, 0, 0), RGB(0, 255, 0), RGB(0, 0, 255),
            RGB(255, 255, 255), RGB(128, 128, 128), RGB(0, 0, 0)
        };
        int pBaseX = static_cast<int>(w) - 480;
        int pBaseY = static_cast<int>(h) - 110;
        for (int i = 0; i < 6; ++i) {
            RECT pr = {pBaseX + i * 72, pBaseY, pBaseX + (i + 1) * 72, pBaseY + 72};
            HBRUSH pb = CreateSolidBrush(cols[i]);
            FillRect(memDC, &pr, pb);
            DeleteObject(pb);
        }

        // Crisp 4px bright cyan outer frame border (proves zero cropping & exact letterbox boundaries)
        HBRUSH cyBr = CreateSolidBrush(RGB(26, 217, 255));
        RECT bTop = {0, 0, static_cast<int>(w), 4};
        RECT bBot = {0, static_cast<int>(h) - 4, static_cast<int>(w), static_cast<int>(h)};
        RECT bLft = {0, 0, 4, static_cast<int>(h)};
        RECT bRgt = {static_cast<int>(w) - 4, 0, static_cast<int>(w), static_cast<int>(h)};
        FillRect(memDC, &bTop, cyBr);
        FillRect(memDC, &bBot, cyBr);
        FillRect(memDC, &bLft, cyBr);
        FillRect(memDC, &bRgt, cyBr);
        DeleteObject(cyBr);

        // Ensure opaque alpha = 255 on all pixels (GDI leaves alpha=0 on drawn pixels)
        for (size_t i = 3; i < static_cast<size_t>(w) * h * 4; i += 4) p[i] = 255;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initData{bits, w * 4, 0};
        dev_->CreateTexture2D(&td, &initData, &outTex);

        SelectObject(memDC, oldBmp);
        DeleteObject(dib);
        DeleteDC(memDC);
    };

    LARGE_INTEGER freq{}, t0{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    uint32_t frameIdx = 0;
    while (dxgiRunning_.load()) {
        QueryPerformanceCounter(&now);
        double el = static_cast<double>(now.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);

        uint32_t curW = 1600, curH = 900;
        if (mode == 2) {
            // Live mid-recording switch: 1920x1200 (0..2.5s) -> 1600x900 (2.5..6.0s) -> 1920x1200 (6.0s+)
            if (el < 2.5 || el >= 6.0) { curW = 1920; curH = 1200; }
            else { curW = 1600; curH = 900; }
        }

        ComPtr<ID3D11Texture2D> gpuTex;
        renderToTex(curW, curH, frameIdx, gpuTex);
        if (gpuTex) {
            UpdateLatestFrameGpu(gpuTex.Get(), curW, curH);
        }
        ++frameIdx;
        Sleep(14); // ~60 Hz delivery
    }
}

void ScreenCapture::UpdateLatestFrameGpu(ID3D11Texture2D* srcTex, uint32_t contentW, uint32_t contentH) {
    if (!srcTex || !dev_ || !ctx_ || contentW == 0 || contentH == 0) return;
    D3D11_TEXTURE2D_DESC sdesc{};
    srcTex->GetDesc(&sdesc);
    uint32_t copyW = std::min<uint32_t>(sdesc.Width, contentW);
    uint32_t copyH = std::min<uint32_t>(sdesc.Height, contentH);
    if (copyW == 0 || copyH == 0) return;

    int writeSlot = 0;
    ComPtr<ID3D11Texture2D> dstTex;
    {
        std::lock_guard<std::mutex> lk(frameMtx_);
        // Pick the ping-pong slot NOT currently held by VideoProcessorBlt
        if (readerSlot_ == 0) writeSlot = 1;
        else if (readerSlot_ == 1) writeSlot = 0;
        else writeSlot = (latestSlot_ == 0) ? 1 : 0;

        auto& s = slots_[writeSlot];
        if (!s.tex || s.w != copyW || s.h != copyH) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = copyW;
            td.Height = copyH;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> newTex;
            if (FAILED(dev_->CreateTexture2D(&td, nullptr, &newTex))) return;
            s.tex = newTex;
            s.w = copyW;
            s.h = copyH;
            s.gen = ++nextGen_;
        }
        dstTex = s.tex;
    }

    // Perform GPU-to-GPU copy outside the mutex and flush immediately so WGC's frame.Close()
    // releases the source surface back to DWM with zero command-buffer backlog!
    D3D11_BOX box{};
    box.left = 0; box.top = 0; box.front = 0;
    box.right = copyW; box.bottom = copyH; box.back = 1;
    ctx_->CopySubresourceRegion(dstTex.Get(), 0, 0, 0, 0, srcTex, 0, &box);
    ctx_->Flush();

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    {
        std::lock_guard<std::mutex> lk(frameMtx_);
        latestSlot_ = writeSlot;
    }
    int64_t expected = 0;
    firstFrameQpc_.compare_exchange_strong(expected, now.QuadPart);
    hasFrame_.store(true);
}

bool ScreenCapture::AcquireLatestFrame(ComPtr<ID3D11Texture2D>& outTex,
                                       int& outSlot, uint32_t& outW, uint32_t& outH, uint64_t& outGeneration) {
    if (!hasFrame_.load()) return false;
    std::lock_guard<std::mutex> lk(frameMtx_);
    if (latestSlot_ < 0 || latestSlot_ > 1 || !slots_[latestSlot_].tex) return false;
    readerSlot_ = latestSlot_;
    outSlot = readerSlot_;
    outTex = slots_[readerSlot_].tex;
    outW = slots_[readerSlot_].w;
    outH = slots_[readerSlot_].h;
    outGeneration = slots_[readerSlot_].gen;
    return true;
}

void ScreenCapture::ReleaseAcquiredFrame() {
    std::lock_guard<std::mutex> lk(frameMtx_);
    readerSlot_ = -1;
}

bool ScreenCapture::WaitForFirstFrame(uint32_t timeoutMs) {
    uint32_t waited = 0;
    while (!hasFrame_.load() && waited < timeoutMs) {
        Sleep(5);
        waited += 5;
    }
    return hasFrame_.load();
}

void ScreenCapture::Stop() {
    StopWgcOnly();
    if (dxgiRunning_.exchange(false)) {
        if (dxgiThread_.joinable()) dxgiThread_.join();
    }
    if (dxgi_) {
        delete dxgi_;
        dxgi_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(frameMtx_);
        for (auto& s : slots_) { s.tex.Reset(); s.w = 0; s.h = 0; s.gen = 0; }
        latestSlot_ = -1;
        readerSlot_ = -1;
    }
    hasFrame_.store(false);
    dev_.Reset();
    ctx_.Reset();
}
