#include "presets.h"

#include <algorithm>
#include <sstream>

EncoderPresetConfig GetPresetConfig(PresetId id) {
    EncoderPresetConfig cfg{};
    cfg.width = 1920;
    cfg.height = 1200;
    cfg.fps = 60;
    cfg.qualityVsSpeed = 100;
    cfg.gopSize = 120;      // Exact 2.0-second keyframe interval (auto-adjusted by ApplyResolutionAndFpsTuning)
    cfg.bFrames = 0;        // QCOM HEVC locks B=0 (zero reorder delay, minimal VRAM)
    cfg.maxRefFrames = 2;   // Empirically identical quality to Ref=4 at lower VRAM and 0 dropped frames

    if (id == PresetId::Ultra) {
        // Empirically tuned on real high-complexity 3D gameplay on Adreno VPU:
        // QCOM Hardware HEVC Main (auto L4.1/L5.0/L5.1), CQP I=21 / P=23 up to 1440p60 & 4K30
        // (Peak-Constrained VBR 65-90 Mbps at 4K60 to prevent CABAC overload), BT.709, AAC-LC 320 kbps.
        cfg.id = PresetId::Ultra;
        cfg.uiName = L"Ultra — Max Smooth Quality";
        cfg.fileTag = L"Ultra";
        cfg.shortDesc = L"QCOM HEVC Main • CQP I21/P23 (auto-scaled for 1440p/4K) • BT.709 • AAC 320 kbps";
        cfg.codec = VideoCodecKind::HEVC;
        cfg.rcMode = RateControlKind::Quality;
        cfg.useFrameTypeQP = true;
        cfg.qpI = 21;
        cfg.qpP = 23;
        cfg.qpB = 25;
        cfg.meanBitrateBps = 40000000;
        cfg.maxBitrateBps = 60000000;
        cfg.audioKbps = 320;
    } else {
        // Empirically tuned compact & ultra-smooth Peak-Constrained VBR preset:
        // QCOM Hardware HEVC Main (auto L4.1/L5.0/L5.1), bitrate auto-scaled cleanly for 30/60 FPS
        // and 1080p/1440p/4K for zero player stutter & compact files, BT.709, AAC-LC 256 kbps.
        cfg.id = PresetId::Hevc;
        cfg.uiName = L"HEVC — Compact & Ultra-Smooth";
        cfg.fileTag = L"HEVC";
        cfg.shortDesc = L"QCOM HEVC Main • Peak VBR (auto-scaled for 1080p/1440p/4K & 30/60 FPS) • AAC 256 kbps";
        cfg.codec = VideoCodecKind::HEVC;
        cfg.rcMode = RateControlKind::PeakConstrainedVBR;
        cfg.useFrameTypeQP = false;
        cfg.meanBitrateBps = 24000000;
        cfg.maxBitrateBps = 36000000;
        cfg.audioKbps = 256;
    }
    return cfg;
}

void ApplyResolutionAndFpsTuning(EncoderPresetConfig& cfg, uint32_t width, uint32_t height, uint32_t fps) {
    cfg.width = std::clamp(width & ~1u, 16u, 3840u);
    cfg.height = std::clamp(height & ~1u, 16u, 2160u);
    cfg.fps = (fps <= 30) ? 30u : 60u;
    cfg.gopSize = cfg.fps * 2; // Exact 2.0-second keyframe interval (60 @ 30fps, 120 @ 60fps)

    const uint64_t pixels = static_cast<uint64_t>(cfg.width) * static_cast<uint64_t>(cfg.height);
    const bool is4K = (pixels >= 6000000ULL);                       // >= ~3840x1600 / 3840x2160
    const bool is1440p = (!is4K && pixels >= 3200000ULL);           // >= 2560x1440 / 2560x1600 / 2880x1800
    const bool is30 = (cfg.fps <= 30);

    if (cfg.id == PresetId::Ultra) {
        if (is4K) {
            if (is30) {
                // 4K 30 FPS Ultra: empirically 38.7 FPS VPU headroom on X1P-42-100 at CQP I22/P24
                cfg.rcMode = RateControlKind::Quality;
                cfg.useFrameTypeQP = true;
                cfg.qpI = 22;
                cfg.qpP = 24;
                cfg.qpB = 26;
                cfg.meanBitrateBps = 55000000;
                cfg.maxBitrateBps = 80000000;
                cfg.maxRefFrames = 1;
            } else {
                // 4K 60 FPS Ultra: Peak-Constrained VBR prevents 200+ Mbps CABAC saturation on noisy 4K games
                cfg.rcMode = RateControlKind::PeakConstrainedVBR;
                cfg.useFrameTypeQP = false;
                cfg.meanBitrateBps = 65000000;
                cfg.maxBitrateBps = 90000000;
                cfg.maxRefFrames = 1;
            }
        } else if (is1440p) {
            // 1440p 30/60 FPS Ultra: empirically 58.8 FPS (@30) & 85.7 FPS (@60) headroom at CQP I21/P23
            cfg.rcMode = RateControlKind::Quality;
            cfg.useFrameTypeQP = true;
            cfg.qpI = 21;
            cfg.qpP = 23;
            cfg.qpB = 25;
            cfg.meanBitrateBps = is30 ? 34000000u : 52000000u;
            cfg.maxBitrateBps  = is30 ? 52000000u : 76000000u;
            cfg.maxRefFrames = 2;
        } else {
            // 1080p / 1200p 30/60 FPS Ultra: empirically 91-97 FPS VPU headroom at CQP I21/P23
            cfg.rcMode = RateControlKind::Quality;
            cfg.useFrameTypeQP = true;
            cfg.qpI = 21;
            cfg.qpP = 23;
            cfg.qpB = 25;
            cfg.meanBitrateBps = is30 ? 24000000u : 40000000u;
            cfg.maxBitrateBps  = is30 ? 36000000u : 60000000u;
            cfg.maxRefFrames = 2;
        }
    } else {
        // Compact & Ultra-Smooth (Peak-Constrained VBR scaled by resolution & FPS)
        cfg.rcMode = RateControlKind::PeakConstrainedVBR;
        cfg.useFrameTypeQP = false;
        if (is4K) {
            cfg.meanBitrateBps = is30 ? 36000000u : 55000000u;
            cfg.maxBitrateBps  = is30 ? 52000000u : 78000000u;
            cfg.maxRefFrames = 1;
        } else if (is1440p) {
            cfg.meanBitrateBps = is30 ? 22000000u : 36000000u;
            cfg.maxBitrateBps  = is30 ? 34000000u : 52000000u;
            cfg.maxRefFrames = 2;
        } else {
            cfg.meanBitrateBps = is30 ? 14000000u : 24000000u;
            cfg.maxBitrateBps  = is30 ? 22000000u : 36000000u;
            cfg.maxRefFrames = 2;
        }
    }
}

std::vector<OutputPresetOption> BuildAvailableOutputPresets(const DisplayCaps& caps, uint32_t srcW, uint32_t srcH) {
    uint32_t natW = (caps.nativeWidth > 0) ? caps.nativeWidth : (srcW > 0 ? srcW : 1920u);
    uint32_t natH = (caps.nativeHeight > 0) ? caps.nativeHeight : (srcH > 0 ? srcH : 1080u);
    uint32_t curW = (srcW > 0) ? srcW : natW;
    uint32_t curH = (srcH > 0) ? srcH : natH;

    std::vector<OutputPresetOption> opts;
    opts.reserve(10);

    // 1. Native Panel (60 / 30 FPS) — always available
    std::wstring natDim = std::to_wstring(natW) + L"×" + std::to_wstring(natH);
    opts.push_back({OutputResolutionMode::NativePanel, 60, L"Native Panel (" + natDim + L") — 60 FPS"});
    opts.push_back({OutputResolutionMode::NativePanel, 30, L"Native Panel (" + natDim + L") — 30 FPS"});

    // 2. 1080p (60 / 30 FPS) — always available (16:9 standard, zero black bars for 16:9 games)
    opts.push_back({OutputResolutionMode::Fixed1080p, 60, L"1080p (1920×1080) — 60 FPS  [16:9]"});
    opts.push_back({OutputResolutionMode::Fixed1080p, 30, L"1080p (1920×1080) — 30 FPS  [16:9]"});

    // 3. 1440p (60 / 30 FPS) — ONLY shown if the selected display supports >= 1440p
    if (caps.supports1440p) {
        opts.push_back({OutputResolutionMode::Fixed1440p, 60, L"1440p (2560×1440) — 60 FPS  [QHD]"});
        opts.push_back({OutputResolutionMode::Fixed1440p, 30, L"1440p (2560×1440) — 30 FPS  [QHD]"});
    }

    // 4. 4K UHD (60 / 30 FPS) — ONLY shown if the selected display supports >= 4K
    if (caps.supports4K) {
        opts.push_back({OutputResolutionMode::Fixed4K, 60, L"4K UHD (3840×2160) — 60 FPS  [UHD]"});
        opts.push_back({OutputResolutionMode::Fixed4K, 30, L"4K UHD (3840×2160) — 30 FPS  [UHD]"});
    }

    // 5. Match Source 1:1 (60 / 30 FPS) — always available
    std::wstring srcDim = std::to_wstring(curW) + L"×" + std::to_wstring(curH);
    opts.push_back({OutputResolutionMode::MatchSource, 60, L"Match Source (1:1 — " + srcDim + L") — 60 FPS"});
    opts.push_back({OutputResolutionMode::MatchSource, 30, L"Match Source (1:1 — " + srcDim + L") — 30 FPS"});

    return opts;
}

std::wstring FormatDisplayCapsSummary(const DisplayCaps& caps) {
    uint32_t maxW = caps.maxWidth > 0 ? caps.maxWidth : caps.nativeWidth;
    uint32_t maxH = caps.maxHeight > 0 ? caps.maxHeight : caps.nativeHeight;
    if (maxW == 0 || maxH == 0) {
        return L"Display capabilities: detecting...";
    }
    std::wostringstream ws;
    ws << L"Display: " << maxW << L"×" << maxH << L" @" << caps.maxRefreshHz << L"Hz (EDID)  •  ";
    if (caps.supports4K) {
        ws << L"Unlocked: 1080p, 1440p & 4K (30/60 FPS)";
    } else if (caps.supports1440p) {
        ws << L"Unlocked: 1080p & 1440p (30/60 FPS)  •  4K hidden";
    } else {
        ws << L"Unlocked: Native & 1080p (30/60 FPS)  •  1440p & 4K hidden";
    }
    return ws.str();
}
