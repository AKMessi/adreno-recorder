#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wrl/client.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <inspectable.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <atomic>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;
namespace wgdd = winrt::Windows::Graphics::DirectX::Direct3D11;

struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1")) IDirect3DDxgiInterfaceAccess : ::IUnknown {
    virtual HRESULT __stdcall GetInterface(GUID const& id, void** object) = 0;
};

static std::string HrStr(HRESULT hr) {
    char b[32];
    snprintf(b, sizeof(b), "0x%08X", static_cast<unsigned>(hr));
    return b;
}

static void DumpDisplayState(const char* tag, HMONITOR hMon, ID3D11Device* capDev) {
    std::cout << "\n================ " << tag << " ================\n";
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    std::wcout << L"Device: " << mi.szDevice << L"\n";
    std::cout << "  GetMonitorInfoW rcMonitor       : "
              << (mi.rcMonitor.right - mi.rcMonitor.left) << "x"
              << (mi.rcMonitor.bottom - mi.rcMonitor.top) << "\n";

    DEVMODEW dmCur{}, dmReg{};
    dmCur.dmSize = sizeof(dmCur);
    dmReg.dmSize = sizeof(dmReg);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dmCur)) {
        std::cout << "  EnumDisplaySettings(CURRENT)    : "
                  << dmCur.dmPelsWidth << "x" << dmCur.dmPelsHeight
                  << " @" << dmCur.dmDisplayFrequency << "Hz\n";
    }
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &dmReg)) {
        std::cout << "  EnumDisplaySettings(REGISTRY)   : "
                  << dmReg.dmPelsWidth << "x" << dmReg.dmPelsHeight
                  << " @" << dmReg.dmDisplayFrequency << "Hz\n";
    }

    // QueryDisplayConfig: source mode vs target activeSize
    UINT32 numPaths = 0, numModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) == ERROR_SUCCESS) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(), nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < numPaths; ++i) {
                const auto& p = paths[i];
                if (p.sourceInfo.modeInfoIdx < numModes && p.targetInfo.modeInfoIdx < numModes) {
                    const auto& sm = modes[p.sourceInfo.modeInfoIdx].sourceMode;
                    const auto& tm = modes[p.targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo;
                    std::cout << "  QueryDisplayConfig path[" << i << "]      : source="
                              << sm.width << "x" << sm.height
                              << "  targetActive=" << tm.activeSize.cx << "x" << tm.activeSize.cy << "\n";
                }
            }
        }
    }

    // Probe IDXGIOutputDuplication (Desktop Duplication) BEFORE WGC on its own clean D3D11 device
    {
        ComPtr<ID3D11Device> dDev;
        ComPtr<ID3D11DeviceContext> dCtx;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                          nullptr, 0, D3D11_SDK_VERSION, &dDev, nullptr, &dCtx);
        ComPtr<IDXGIDevice> dxgiDev;
        if (dDev) dDev->QueryInterface(IID_PPV_ARGS(&dxgiDev));
        ComPtr<IDXGIAdapter> adapter;
        if (dxgiDev) dxgiDev->GetAdapter(&adapter);
        ComPtr<IDXGIOutput> matchedOut;
        for (UINT i = 0; adapter; ++i) {
            ComPtr<IDXGIOutput> out;
            if (adapter->EnumOutputs(i, &out) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od{};
            if (SUCCEEDED(out->GetDesc(&od)) && od.Monitor == hMon) {
                std::cout << "  IDXGIOutput::GetDesc DesktopCrd : "
                          << (od.DesktopCoordinates.right - od.DesktopCoordinates.left) << "x"
                          << (od.DesktopCoordinates.bottom - od.DesktopCoordinates.top) << "\n";
                matchedOut = out;
                break;
            }
        }
        if (matchedOut) {
            ComPtr<IDXGIOutput1> out1;
            if (SUCCEEDED(matchedOut.As(&out1))) {
                ComPtr<IDXGIOutputDuplication> dupl;
                HRESULT hr = out1->DuplicateOutput(dDev.Get(), &dupl);
                if (SUCCEEDED(hr) && dupl) {
                    DXGI_OUTDUPL_DESC dd{};
                    dupl->GetDesc(&dd);
                    std::cout << "  IDXGIOutputDuplication ModeDesc : "
                              << dd.ModeDesc.Width << "x" << dd.ModeDesc.Height
                              << " fmt=" << dd.ModeDesc.Format << " inSysMem=" << dd.DesktopImageInSystemMemory;
                    DXGI_OUTDUPL_FRAME_INFO fi{};
                    ComPtr<IDXGIResource> res;
                    HRESULT hrA = E_FAIL;
                    for (int tries = 0; tries < 20; ++tries) {
                        hrA = dupl->AcquireNextFrame(50, &fi, &res);
                        if (SUCCEEDED(hrA)) break;
                    }
                    if (SUCCEEDED(hrA) && res) {
                        ComPtr<ID3D11Texture2D> t;
                        if (SUCCEEDED(res.As(&t)) && t) {
                            D3D11_TEXTURE2D_DESC td{}; t->GetDesc(&td);
                            std::cout << " acquiredTex=" << td.Width << "x" << td.Height << " fmt=" << td.Format;
                        }
                        dupl->ReleaseFrame();
                    } else {
                        std::cout << " acquireHr=" << HrStr(hrA);
                    }
                    std::cout << "\n";
                } else {
                    std::cout << "  IDXGIOutputDuplication          : DuplicateOutput FAILED hr=" << HrStr(hr) << "\n";
                }
            }
        }
    }

    // Probe WGC CreateForMonitor
    try {
        ComPtr<IDXGIDevice> dxgiDev;
        capDev->QueryInterface(IID_PPV_ARGS(&dxgiDev));
        ComPtr<IInspectable> insp;
        CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), &insp);
        wgdd::IDirect3DDevice winrtDev{nullptr};
        winrt::copy_from_abi(winrtDev, insp.Get());

        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{nullptr};
        HRESULT hr = interop->CreateForMonitor(hMon, winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(), winrt::put_abi(item));
        if (SUCCEEDED(hr) && item) {
            auto isz = item.Size();
            auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrtDev, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, isz);
            auto sess = pool.CreateCaptureSession(item);
            try { sess.IsBorderRequired(false); } catch (...) {}

            std::atomic<bool> got{false};
            int contentW = 0, contentH = 0;
            UINT texW = 0, texH = 0;
            DXGI_FORMAT texFmt = DXGI_FORMAT_UNKNOWN;
            auto tok = pool.FrameArrived([&](wgc::Direct3D11CaptureFramePool const& sender, auto&&) {
                if (got.load()) return;
                if (auto frame = sender.TryGetNextFrame()) {
                    auto cs = frame.ContentSize();
                    contentW = cs.Width; contentH = cs.Height;
                    auto surf = frame.Surface();
                    if (surf) {
                        auto acc = surf.as<IDirect3DDxgiInterfaceAccess>();
                        ComPtr<ID3D11Texture2D> t;
                        if (SUCCEEDED(acc->GetInterface(IID_PPV_ARGS(&t))) && t) {
                            D3D11_TEXTURE2D_DESC td{}; t->GetDesc(&td);
                            texW = td.Width; texH = td.Height; texFmt = td.Format;
                        }
                    }
                    frame.Close();
                    got.store(true);
                }
            });
            sess.StartCapture();
            for (int w = 0; w < 100 && !got.load(); ++w) Sleep(15);
            pool.FrameArrived(tok);
            sess.Close();
            pool.Close();

            std::cout << "  WGC CreateForMonitor            : itemSize=" << isz.Width << "x" << isz.Height
                      << " gotFrame=" << (got.load() ? "YES" : "NO");
            if (got.load()) {
                std::cout << " contentSize=" << contentW << "x" << contentH
                          << " texDesc=" << texW << "x" << texH << " fmt=" << texFmt;
            }
            std::cout << "\n";
        } else {
            std::cout << "  WGC CreateForMonitor            : FAILED hr=" << HrStr(hr) << "\n";
        }
    } catch (winrt::hresult_error const& e) {
        std::cout << "  WGC CreateForMonitor            : EXCEPTION " << winrt::to_string(e.message()) << "\n";
    }
}

int main(int argc, char** argv) {
    bool runFullscreenGame = (argc > 1 && std::string(argv[1]) == "--fs-game");

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    HMONITOR hMon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    // Separate D3D11 device for capture (just like AdrenoRecorder!)
    ComPtr<ID3D11Device> capDev;
    ComPtr<ID3D11DeviceContext> capCtx;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                      D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                      nullptr, 0, D3D11_SDK_VERSION, &capDev, nullptr, &capCtx);
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(capDev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    if (!runFullscreenGame) {
        // 1. Baseline native 1920x1200
        DumpDisplayState("1. BASELINE DESKTOP (1920x1200)", hMon, capDev.Get());

        // 2. Test CDS_FULLSCREEN 1600x900 mode switch (simulating 900p display mode / Auto SR logical mode)
        DEVMODEW dmCur{};
        dmCur.dmSize = sizeof(dmCur);
        EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dmCur);

        DEVMODEW dm900{};
        dm900.dmSize = sizeof(dm900);
        bool found900 = false;
        for (DWORD i = 0; EnumDisplaySettingsW(mi.szDevice, i, &dm900); ++i) {
            if (dm900.dmPelsWidth == 1600 && dm900.dmPelsHeight == 900 &&
                dm900.dmBitsPerPel == 32 && dm900.dmDisplayFrequency == dmCur.dmDisplayFrequency) {
                found900 = true;
                break;
            }
        }
        if (!found900) {
            for (DWORD i = 0; EnumDisplaySettingsW(mi.szDevice, i, &dm900); ++i) {
                if (dm900.dmPelsWidth == 1600 && dm900.dmPelsHeight == 900 && dm900.dmBitsPerPel == 32) {
                    found900 = true;
                    break;
                }
            }
        }
        std::cout << "\n1600x900 display mode available: " << (found900 ? "YES" : "NO")
                  << " (" << dm900.dmPelsWidth << "x" << dm900.dmPelsHeight
                  << " @" << dm900.dmDisplayFrequency << "Hz fixedOut=" << dm900.dmDisplayFixedOutput << ")\n";
        if (found900) {
            DEVMODEW dmSet{};
            dmSet.dmSize = sizeof(dmSet);
            dmSet.dmPelsWidth = 1600;
            dmSet.dmPelsHeight = 900;
            dmSet.dmBitsPerPel = 32;
            dmSet.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
            LONG r = ChangeDisplaySettingsExW(mi.szDevice, &dmSet, nullptr, CDS_FULLSCREEN, nullptr);
            std::cout << "ChangeDisplaySettingsExW(1600x900, CDS_FULLSCREEN) returned: " << r << "\n";
            if (r == DISP_CHANGE_SUCCESSFUL) {
                Sleep(600);
                DumpDisplayState("2. ACTIVE CDS_FULLSCREEN 1600x900 MODE", hMon, capDev.Get());
                // Always restore original desktop immediately
                ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
                Sleep(600);
            }
        }
    } else {
        // 3. Real D3D11 Exclusive Fullscreen 1600x900 swapchain (triggers Windows Auto SR when Auto SR is enabled for this exe!)
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"AutoSrProbeFsWnd";
        RegisterClassExW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"AutoSR 1600x900 EFS Probe",
                                    WS_POPUP | WS_VISIBLE, 0, 0, 1600, 900, nullptr, nullptr, wc.hInstance, nullptr);
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);

        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 2;
        sd.BufferDesc.Width = 1600;
        sd.BufferDesc.Height = 900;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;

        ComPtr<ID3D11Device> gDev;
        ComPtr<ID3D11DeviceContext> gCtx;
        ComPtr<IDXGISwapChain> sc;
        HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                                   nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &gDev, nullptr, &gCtx);
        std::cout << "Game EFS D3D11CreateDeviceAndSwapChain: " << HrStr(hr) << "\n";
        if (SUCCEEDED(hr)) {
            HRESULT hrFs = sc->SetFullscreenState(TRUE, nullptr);
            std::cout << "SetFullscreenState(TRUE): " << HrStr(hrFs) << "\n";

            // Render a few frames on background thread while probing capture APIs
            std::atomic<bool> runRender{true};
            std::thread renderThr([&]() {
                ComPtr<ID3D11Texture2D> bb;
                sc->GetBuffer(0, IID_PPV_ARGS(&bb));
                ComPtr<ID3D11RenderTargetView> rtv;
                gDev->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
                int f = 0;
                while (runRender.load()) {
                    float col[4] = {0.1f, 0.3f + 0.2f * ((f % 60) / 60.0f), 0.7f, 1.0f};
                    gCtx->ClearRenderTargetView(rtv.Get(), col);
                    sc->Present(1, 0);
                    ++f;
                }
            });
            Sleep(900);
            DumpDisplayState("3. REAL D3D11 EXCLUSIVE FULLSCREEN 1600x900 (AUTO SR ACTIVE)", hMon, capDev.Get());
            runRender.store(false);
            renderThr.join();
            sc->SetFullscreenState(FALSE, nullptr);
        }
        DestroyWindow(hwnd);
        ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
    }

    winrt::uninit_apartment();
    return 0;
}
