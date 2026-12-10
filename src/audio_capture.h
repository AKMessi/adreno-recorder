#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

// WASAPI system audio loopback capture + Media Foundation AAC-LC (192 kbps) encoder.
// Synchronized to the shared master QPC clock with automatic silence-gap fill so
// quiet moments never stall or desync the audio track.
class AudioCaptureEncoder {
public:
    using PacketCallback = std::function<void(const uint8_t* data, size_t size, int64_t ptsMs)>;

    AudioCaptureEncoder() = default;
    ~AudioCaptureEncoder();

    AudioCaptureEncoder(const AudioCaptureEncoder&) = delete;
    AudioCaptureEncoder& operator=(const AudioCaptureEncoder&) = delete;

    // Initialize WASAPI loopback + MF AAC encoder on its dedicated MTA thread and obtain AudioSpecificConfig.
    bool Initialize(std::string& outError, uint32_t targetKbps = 320);

    uint32_t GetSampleRate() const { return targetSampleRate_; }
    uint32_t GetChannels() const { return targetChannels_; }
    const std::vector<uint8_t>& GetAudioSpecificConfig() const { return asc_; }

    // Start capturing and encoding aligned to master qpcStart / qpcFreq.
    bool Start(int64_t qpcStart, int64_t qpcFreq, PacketCallback cb);
    void Stop();

private:
    void WorkerMain(void* initPromisePtr);
    bool InitOnWorkerThread(std::string& outError);
    bool FeedPcmToAac(const int16_t* interleavedStereo, size_t numFrames, int64_t pts100ns);
    void DrainAac();

    uint32_t targetSampleRate_ = 48000;
    uint32_t targetChannels_ = 2;
    uint32_t bitrateBytesPerSec_ = 24000; // 192 kbps AAC-LC
    std::vector<uint8_t> asc_;

    struct Impl;
    Impl* impl_ = nullptr;

    std::atomic<bool> workerAlive_{false};
    std::atomic<bool> startSignaled_{false};
    std::atomic<bool> stopRequested_{false};
    std::thread worker_;
    int64_t qpcStart_ = 0;
    int64_t qpcFreq_ = 1;
    PacketCallback onPacket_;
};
