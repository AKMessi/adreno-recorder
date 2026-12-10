#pragma once

#include "mkv_muxer.h"
#include <cstdint>
#include <string>

enum class PresetId {
    Ultra = 0,
    Hevc = 1
};

enum class OutputResolutionMode : uint32_t {
    NativePanel = 0, // Monitor's physical panel native resolution (ENUM_REGISTRY_SETTINGS, e.g. 1920x1200)
    Fixed1080p  = 1, // Fixed 1920x1080 (ideal 16:9 for 1600x900 / 1280x720 games with zero letterbox bars)
    MatchSource = 2  // 1:1 match captured source dimensions
};

enum class RateControlKind : uint32_t {
    CBR = 0,
    PeakConstrainedVBR = 1,
    UnconstrainedVBR = 2,
    Quality = 3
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
    uint32_t qpI = 18;
    uint32_t qpP = 20;
    uint32_t qpB = 22;
    uint32_t meanBitrateBps = 35000000;
    uint32_t maxBitrateBps = 60000000;
    uint32_t qualityVsSpeed = 100;
    uint32_t gopSize = 120;
    uint32_t bFrames = 0;
    uint32_t maxRefFrames = 2;
    uint32_t width = 1920;   // Default / fallback width (overridden 1:1 by native source resolution)
    uint32_t height = 1200;  // Default / fallback height (overridden 1:1 by native source resolution)
    uint32_t fps = 60;
    uint32_t audioKbps = 320;
};

// Returns the empirically tuned preset configuration for Snapdragon X Plus / Adreno VPU.
// Final constants are locked in from Phase 1 hardware benchmark & PSNR/SSIM audit.
EncoderPresetConfig GetPresetConfig(PresetId id);
