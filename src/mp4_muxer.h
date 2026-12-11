#pragma once

#include "muxer.h"

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

// Zero-dependency ISO/IEC 14496-12 + 14496-15 MP4 (.mp4) muxer.
// Uses 64-bit mdat largesize + co64 chunk offsets (>4 GB safe), hvc1/avc1 sample entries
// with BT.709 Studio colr(nclx) + pasp(1:1), exact 90 kHz video timestamps, and AAC-LC mp4a/esds.
class Mp4Muxer final : public IMuxer {
public:
    Mp4Muxer() = default;
    ~Mp4Muxer() override;

    Mp4Muxer(const Mp4Muxer&) = delete;
    Mp4Muxer& operator=(const Mp4Muxer&) = delete;

    bool Open(const std::wstring& path, const MuxVideoConfig& vcfg, const MuxAudioConfig& acfg) override;
    bool WriteVideoFrame(const uint8_t* annexBData, size_t size, int64_t pts100ns, bool isKeyframe) override;
    bool WriteAudioFrame(const uint8_t* aacData, size_t size, int64_t ptsMs) override;
    bool Finalize() override;
    uint64_t GetBytesWritten() const override;
    bool IsOpen() const override { return file_ != nullptr; }

private:
    struct VideoSample {
        uint64_t offset = 0;
        uint32_t size = 0;
        int64_t pts90k = 0;
        bool isKey = false;
    };
    struct AudioSample {
        uint64_t offset = 0;
        uint32_t size = 0;
    };
    struct PendingAudio {
        std::vector<uint8_t> data;
        int64_t ptsMs = 0;
    };

    bool WriteBytes(const void* data, size_t size);
    bool PatchAt(int64_t fileOffset, const void* data, size_t size);
    int64_t CurrentPos() const;

    bool WriteVideoPayload(const std::vector<uint8_t>& payload, int64_t pts90k, bool isKey);
    bool WriteAudioPayload(const uint8_t* data, size_t size, int64_t ptsMs);
    std::vector<uint8_t> BuildMoovBox() const;

    FILE* file_ = nullptr;
    MuxVideoConfig vcfg_{};
    MuxAudioConfig acfg_{};

    bool finalized_ = false;
    bool videoInitialized_ = false;
    int64_t mdatBoxPos_ = -1;
    uint64_t mdatPayloadBytes_ = 0;

    int64_t baseVideoPts100ns_ = -1;
    int64_t baseVideoPtsMs_ = 0;
    int64_t firstAudioRelMs_ = -1;

    std::vector<uint8_t> videoCodecConfig_; // avcC or hvcC payload
    std::vector<VideoSample> videoSamples_;
    std::vector<AudioSample> audioSamples_;
    std::vector<PendingAudio> pendingAudio_;

    uint64_t bytesWritten_ = 0;
    mutable std::mutex mtx_;
};
