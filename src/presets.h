#pragma once

#include "muxer.h"
#include "screen_capture.h"
#include <cstdint>
#include <string>
#include <vector>

enum class PresetId {
    Ultra = 0,
    Hevc = 1
};

// Values 0..2 preserved for backwards-compatible Registry persistence across releases.
enum class OutputResolutionMode : uint32_t {
    NativePanel = 0, // Monitor's physical panel native resolution (EDID / Registry)
    Fixed1080p  = 1, // Fixed 1920x1080 (16:9 zero black bars)
    MatchSource = 2, // 1:1 match captured source dimensions
    Fixed1440p  = 3, // Fixed 2560x1440 (shown only when display supports >= 1440p)
    Fixed4K     = 4  // Fixed 3840x2160 (shown only when display supports >= 4K UHD)
};

enum class RateControlKind : uint32_t {
    CBR = 0,
    PeakConstrainedVBR = 1,
    UnconstrainedVBR = 2,
    Quality = 3
};

struct OutputPresetOption {
    OutputResolutionMode mode = OutputResolutionMode::NativePanel;
    uint32_t fps = 60;
    std::wstring label;
};

struct EncoderPresetConfig {
    PresetId id = PresetId::Ultra;
    std::wstring uiName;
    std::wstring fileTag;
    std::wstring shortDesc;
    VideoCodecKind codec = VideoCodecKind::HEVC;
    RateControlKind rcMode = RateControlKind::Quality;
    bool useFrameTypeQP = false;
    uint32_t commonQuality = 90;
    uint32_t qpI = 21;
    uint32_t qpP = 23;
    uint32_t qpB = 25;
    uint32_t meanBitrateBps = 40000000;
    uint32_t maxBitrateBps = 60000000;
    uint32_t qualityVsSpeed = 100;
    uint32_t gopSize = 120;
    uint32_t bFrames = 0;
    uint32_t maxRefFrames = 2;
    uint32_t width = 1920;
    uint32_t height = 1200;
    uint32_t fps = 60;
    uint32_t audioKbps = 320;
};

// Returns base empirically tuned quality preset for Snapdragon X Plus / Elite Adreno VPU.
EncoderPresetConfig GetPresetConfig(PresetId id);

// Scales GOP, bitrate caps, and rate-control parameters cleanly for the exact output resolution & FPS
// (1080p30/60, 1200p30/60, 1440p30/60, 4K30/60).
void ApplyResolutionAndFpsTuning(EncoderPresetConfig& cfg, uint32_t width, uint32_t height, uint32_t fps);

// Builds the ordered list of output resolution & FPS presets dynamically gated by display capabilities
// (1440p30/60 shown only when caps.supports1440p; 4K30/60 shown only when caps.supports4K).
std::vector<OutputPresetOption> BuildAvailableOutputPresets(const DisplayCaps& caps, uint32_t srcW, uint32_t srcH);

// Formats a concise one-line display capability summary for the UI.
std::wstring FormatDisplayCapsSummary(const DisplayCaps& caps);
