#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class VideoCodecKind {
    H264,
    HEVC
};

enum class ContainerFormat : uint32_t {
    Mkv = 0, // Matroska (.mkv) — crash-safe streaming clusters
    Mp4 = 1  // ISO BMFF (.mp4) — universal compatibility (editors, phones, Discord, QuickTime)
};

struct MuxVideoConfig {
    VideoCodecKind codec = VideoCodecKind::HEVC;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    uint32_t bitDepth = 8; // 8 for NV12, 10 for P010
};

struct MuxAudioConfig {
    bool enabled = false;
    uint32_t sampleRate = 48000;
    uint32_t channels = 2;
    uint32_t bitrateBps = 320000;
    std::vector<uint8_t> audioSpecificConfig; // 2+ byte AAC AudioSpecificConfig
};

// Backwards-compatible aliases
using MkvVideoConfig = MuxVideoConfig;
using MkvAudioConfig = MuxAudioConfig;

// Common interface for zero-dependency native container muxers (MKV and MP4).
class IMuxer {
public:
    virtual ~IMuxer() = default;

    virtual bool Open(const std::wstring& path, const MuxVideoConfig& vcfg, const MuxAudioConfig& acfg) = 0;

    // Feed Annex-B encoded H.264/HEVC access unit. pts100ns is Media Foundation 100ns presentation timestamp.
    virtual bool WriteVideoFrame(const uint8_t* annexBData, size_t size, int64_t pts100ns, bool isKeyframe) = 0;

    // Feed raw AAC-LC frame (no ADTS header). ptsMs is presentation time in milliseconds.
    virtual bool WriteAudioFrame(const uint8_t* aacData, size_t size, int64_t ptsMs) = 0;

    virtual bool Finalize() = 0;
    virtual uint64_t GetBytesWritten() const = 0;
    virtual bool IsOpen() const = 0;
};
