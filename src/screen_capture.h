#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct CaptureSource {
    bool isMonitor = true;
    HMONITOR hMonitor = nullptr;
    HWND hwnd = nullptr;
    std::wstring deviceName;
    std::wstring label;
    uint32_t width = 0;        // Current active logical/client width
    uint32_t height = 0;       // Current active logical/client height
    uint32_t nativeWidth = 0;  // Physical panel native width (ENUM_REGISTRY_SETTINGS / QueryDisplayConfig)
    uint32_t nativeHeight = 0; // Physical panel native height
    int syntheticTestMode = 0; // CLI self-test only: 0=real WGC/DXGI, 1=1600x900 GPU source, 2=1920x1200->1600x900->1920x1200 switch
};

// Queries the physical panel native resolution for a monitor (unaffected by Exclusive Fullscreen / Auto SR).
bool QueryMonitorNativeResolution(HMONITOR hMon, uint32_t& outW, uint32_t& outH);

// Enumerates all available monitors and capturable top-level windows.
std::vector<CaptureSource> EnumerateCaptureSources(HWND excludeWindow = nullptr);

// Zero-copy, zero-double-copy GPU screen/window capture using a 2-slot BGRA ping-pong.
// Primary: Windows.Graphics.Capture (WGC) using CreateFreeThreaded.
// Fallback (monitors): DXGI Desktop Duplication (IDXGIOutputDuplication).
class ScreenCapture {
public:
    ScreenCapture() = default;
    ~ScreenCapture();

    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;

    // Starts capturing the selected monitor or window onto the provided D3D11 device.
    bool Start(ID3D11Device* device, ID3D11DeviceContext* context,
               const CaptureSource& source, std::string& outError);
    void Stop();

    // Acquires direct read-only access to the latest captured GPU BGRA texture in the 2-slot ping-pong
    // with ZERO extra GPU CopyResource! Pair every successful call with ReleaseAcquiredFrame().
    // outGeneration increments whenever the texture object in outSlot was reallocated (size change).
    bool AcquireLatestFrame(Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTex,
                            int& outSlot, uint32_t& outW, uint32_t& outH, uint64_t& outGeneration);
    void ReleaseAcquiredFrame();

    // Wait up to timeoutMs for the first captured frame to arrive.
    bool WaitForFirstFrame(uint32_t timeoutMs = 1500);

    // QPC timestamp of the latest / first frame arrival (for DWM-phase-aligned 60 FPS pacing).
    int64_t GetFirstFrameQpc() const { return firstFrameQpc_.load(); }
    bool IsUsingWgc() const { return usingWgc_; }
    std::string GetCaptureMethodName() const { return captureMethodName_; }
    bool IsSourceClosed() const { return sourceClosed_.load(); }

private:
    bool StartWgc(ID3D11Device* device, ID3D11DeviceContext* context,
                  const CaptureSource& source, std::string& outError);
    void StopWgcOnly();
    bool StartDxgiFallback(ID3D11Device* device, ID3D11DeviceContext* context,
                           HMONITOR hMonitor, uint32_t minLargerW, uint32_t minLargerH,
                           bool stopWgcFirst, std::string& outError);
    void DxgiLoop();
    void SyntheticTestLoop(int mode);

    void UpdateLatestFrameGpu(ID3D11Texture2D* srcTex, uint32_t contentW, uint32_t contentH);

    struct WgcImpl;
    WgcImpl* wgc_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D11Device> dev_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;

    // 2-slot BGRA GPU ping-pong (zero second copy!)
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        uint32_t w = 0;
        uint32_t h = 0;
        uint64_t gen = 0;
    };
    std::mutex frameMtx_;
    Slot slots_[2];
    int latestSlot_ = -1;
    int readerSlot_ = -1;
    uint64_t nextGen_ = 1;
    int64_t lastCopyQpc_ = 0;
    int64_t minCopyIntervalQpc_ = 0;

    std::atomic<bool> hasFrame_{false};
    std::atomic<bool> sourceClosed_{false};
    std::atomic<int64_t> firstFrameQpc_{0};
    bool usingWgc_ = false;
    std::string captureMethodName_ = "WGC";

    // DXGI Desktop Duplication fallback state
    struct DxgiImpl;
    DxgiImpl* dxgi_ = nullptr;
    std::atomic<bool> dxgiRunning_{false};
    std::thread dxgiThread_;
};
