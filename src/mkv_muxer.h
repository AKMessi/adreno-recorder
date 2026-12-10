#pragma once

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

enum class VideoCodecKind {
    H264,
    HEVC
};

struct MkvVideoConfig {
    VideoCodecKind codec = VideoCodecKind::HEVC;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    uint32_t bitDepth = 8; // 8 for NV12, 10 for P010
};

struct MkvAudioConfig {
    bool enabled = false;
    uint32_t sampleRate = 48000;
    uint32_t channels = 2;
    std::vector<uint8_t> audioSpecificConfig; // 2+ byte AAC AudioSpecificConfig
};

// Crash-safe streaming Matroska (.mkv) muxer.
// Streams clusters incrementally to disk using unknown-size EBML while open,
// back-patching each completed cluster and flushing periodically so a sudden
// crash or power cut leaves all recorded video/audio completely playable.
class MkvMuxer {
public:
    MkvMuxer() = default;
    ~MkvMuxer();

    MkvMuxer(const MkvMuxer&) = delete;
    MkvMuxer& operator=(const MkvMuxer&) = delete;

    bool Open(const std::wstring& path, const MkvVideoConfig& vcfg, const MkvAudioConfig& acfg);

    // Feed Annex-B encoded H.264/HEVC access unit. ptsMs is presentation time in milliseconds.
    bool WriteVideoFrame(const uint8_t* annexBData, size_t size, int64_t ptsMs, bool isKeyframe);

    // Feed raw AAC-LC frame (no ADTS header). ptsMs is presentation time in milliseconds.
    bool WriteAudioFrame(const uint8_t* aacData, size_t size, int64_t ptsMs);

    // Clean finalize: closes final cluster, writes Cues, patches SeekHead/Duration/Segment size.
    bool Finalize();

    uint64_t GetBytesWritten() const;
    bool IsOpen() const { return file_ != nullptr; }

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

    // Annex-B parsing & AVCC / HVCC builders
    static std::vector<std::pair<const uint8_t*, size_t>> SplitAnnexBNalus(const uint8_t* data, size_t size);
    static bool BuildAvccFromNalus(const std::vector<std::pair<const uint8_t*, size_t>>& nalus, std::vector<uint8_t>& outAvcc);
    static bool BuildHvccFromNalus(const std::vector<std::pair<const uint8_t*, size_t>>& nalus, std::vector<uint8_t>& outHvcc);
    static std::vector<uint8_t> ConvertAnnexBToLengthPrefixed(
        const std::vector<std::pair<const uint8_t*, size_t>>& nalus,
        VideoCodecKind codec,
        bool stripParamSets);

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
