#pragma once

#include "audio_capture.h"
#include "mkv_muxer.h"
#include "mp4_muxer.h"
#include "presets.h"
#include "screen_capture.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

struct RecordingStats {
    bool isRecording = false;
    std::string activeMftName;
    std::string captureMethod; // "WGC", "DXGI", or "DXGI-AutoSR"
    ContainerFormat containerFormat = ContainerFormat::Mkv;
    uint32_t capWidth = 0;
    uint32_t capHeight = 0;
    uint32_t encWidth = 0;
    uint32_t encHeight = 0;
    uint32_t targetFps = 60;
    bool upscalerActive = false; // True when SGSR v1 GPU upscaler is engaged
    double liveFps = 0.0;
    uint64_t encodedFrames = 0;
    uint64_t droppedFrames = 0;
    double liveBitrateMbps = 0.0;
    double elapsedSec = 0.0;
    uint64_t fileBytes = 0;
    std::wstring outputPath;
    std::string lastError;
};

struct RecordingRequest {
    PresetId preset = PresetId::Ultra;
    OutputResolutionMode resolutionMode = OutputResolutionMode::NativePanel;
    uint32_t targetFps = 60; // 30 or 60
    ContainerFormat containerFormat = ContainerFormat::Mkv;
    bool enableSgsrUpscaler = false; // Default OFF: zero-contention HW VideoProcessor avoids 3D shader stalls in AAA games
    bool allowUnsupportedResolutionForTest = false; // CLI test-only override to benchmark 1440p/4K VPU on 1080p/1200p displays
    CaptureSource source{};
    bool captureSystemAudio = true;
    std::wstring outputFolder;
    std::wstring explicitOutputFile; // Optional override for automated tests
};

// Orchestrates zero-copy GPU capture -> D3D11 VideoProcessor (aspect-ratio scale + BGRA->NV12 BT.709)
// -> Qualcomm Hardware VPU Async MFT + WASAPI AAC -> Crash-safe Matroska (.mkv).
class RecorderEngine {
public:
    RecorderEngine() = default;
    ~RecorderEngine();

    RecorderEngine(const RecorderEngine&) = delete;
    RecorderEngine& operator=(const RecorderEngine&) = delete;

    // Starts a recording session strictly on Qualcomm hardware VPU.
    // Fails with an explicit diagnostic error if QCOM HW MFT or D3D11 zero-copy setup fails.
    bool Start(const RecordingRequest& req, std::string& outError);

    // Gracefully drains encoder + audio and finalizes MKV (Cues, Duration, SeekHead).
    void Stop();

    bool IsRecording() const { return recording_.load(); }
    RecordingStats GetStats() const;

    // Quick startup diagnostic to probe available Qualcomm hardware encoders.
    static std::string ProbeHardwareSummary();

private:
    void SessionThreadMain(RecordingRequest req, void* startPromisePtr);

    std::atomic<bool> recording_{false};
    std::atomic<bool> stopRequested_{false};
    std::thread encodeThread_;

    mutable std::mutex statsMtx_;
    RecordingStats stats_{};
};
