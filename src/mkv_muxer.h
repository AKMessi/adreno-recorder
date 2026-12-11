#pragma once

#include "muxer.h"

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

// Crash-safe streaming Matroska (.mkv) muxer.
// Streams clusters incrementally to disk using unknown-size EBML while open,
// back-patching each completed cluster and flushing periodically so a sudden
// crash or power cut leaves all recorded video/audio completely playable.
class MkvMuxer final : public IMuxer {
public:
    MkvMuxer() = default;
    ~MkvMuxer() override;

    MkvMuxer(const MkvMuxer&) = delete;
    MkvMuxer& operator=(const MkvMuxer&) = delete;

    bool Open(const std::wstring& path, const MuxVideoConfig& vcfg, const MuxAudioConfig& acfg) override;

    // Feed Annex-B encoded H.264/HEVC access unit. pts100ns is presentation time in 100ns ticks.
    bool WriteVideoFrame(const uint8_t* annexBData, size_t size, int64_t pts100ns, bool isKeyframe) override;

    // Feed raw AAC-LC frame (no ADTS header). ptsMs is presentation time in milliseconds.
    bool WriteAudioFrame(const uint8_t* aacData, size_t size, int64_t ptsMs) override;

    // Clean finalize: closes final cluster, writes Cues, patches SeekHead/Duration/Segment size.
    bool Finalize() override;

    uint64_t GetBytesWritten() const override;
    bool IsOpen() const override { return file_ != nullptr; }

    // Shared Annex-B parsing & AVCC / HVCC builders (used by both MkvMuxer and Mp4Muxer)
    static std::vector<std::pair<const uint8_t*, size_t>> SplitAnnexBNalus(const uint8_t* data, size_t size);
    static bool BuildAvccFromNalus(const std::vector<std::pair<const uint8_t*, size_t>>& nalus, std::vector<uint8_t>& outAvcc);
    static bool BuildHvccFromNalus(const std::vector<std::pair<const uint8_t*, size_t>>& nalus, std::vector<uint8_t>& outHvcc);
    static std::vector<uint8_t> ConvertAnnexBToLengthPrefixed(
        const std::vector<std::pair<const uint8_t*, size_t>>& nalus,
        VideoCodecKind codec,
        bool stripParamSets);

private:
    struct PendingAudio {
        std::vector<uint8_t> data;
        int64_t ptsMs = 0;
    };
    struct CueEntry {
        uint64_t timeMs = 0;
        uint64_t clusterRelPos = 0; // relative to segment data start
    };

    bool WriteHeaderWithCodecPrivate(const std::vector<uint8_t>& codecPrivate);
    bool BeginCluster(int64_t clusterPtsMs);
    bool EndCurrentCluster();
    bool WriteSimpleBlock(uint8_t trackNum, int64_t ptsMs, const uint8_t* payload, size_t payloadSize, bool keyframe);
    bool WriteBytes(const void* data, size_t size);
    bool PatchAt(int64_t fileOffset, const void* data, size_t size);
    int64_t CurrentPos() const;

    FILE* file_ = nullptr;
    MkvVideoConfig vcfg_{};
    MkvAudioConfig acfg_{};

    bool headerWritten_ = false;
    bool finalized_ = false;
    int64_t segmentSizePos_ = -1;
    int64_t segmentDataStart_ = -1;
    int64_t seekHeadPos_ = -1;
    int64_t seekHeadReserveBytes_ = 128;
    int64_t infoPos_ = -1;
    int64_t durationValPos_ = -1;
    int64_t tracksPos_ = -1;

    bool clusterOpen_ = false;
    int64_t clusterSizePos_ = -1;
    int64_t clusterDataStart_ = -1;
    int64_t clusterTimestampMs_ = 0;
    int64_t maxPtsMs_ = 0;
    int64_t basePtsMs_ = -1;

    uint64_t bytesWritten_ = 0;
    uint32_t clustersSinceFlush_ = 0;
    std::vector<CueEntry> cues_;
    std::vector<PendingAudio> pendingAudio_;
    mutable std::mutex mtx_;
};
