#include "audio_capture.h"

#include <windows.h>
#include <wrl/client.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <ksmedia.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <future>

using Microsoft::WRL::ComPtr;

struct AudioCaptureEncoder::Impl {
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> audioClient;
    ComPtr<IAudioCaptureClient> captureClient;
    WAVEFORMATEX* mixFmt = nullptr;
    bool isFloat = true;
    uint32_t srcRate = 48000;
    uint32_t srcChannels = 2;
    uint32_t srcBits = 32;

    ComPtr<IMFTransform> aacMft;
    DWORD aacOutBufSize = 4096;
    bool aacProvidesSamples = false;

    std::vector<int16_t> pcmAccum;
    uint64_t totalPcmFramesEmitted = 0;
    uint64_t aacFramesOut = 0;

    ~Impl() {
        if (mixFmt) {
            CoTaskMemFree(mixFmt);
            mixFmt = nullptr;
        }
    }
};

struct AudioInitResult {
    bool ok = false;
    std::string err;
};

AudioCaptureEncoder::~AudioCaptureEncoder() {
    Stop();
}

bool AudioCaptureEncoder::Initialize(std::string& outError, uint32_t targetKbps) {
    Stop();
    bitrateBytesPerSec_ = (targetKbps * 1000u) / 8u;
    stopRequested_.store(false);
    startSignaled_.store(false);

    std::promise<AudioInitResult> initProm;
    auto initFut = initProm.get_future();

    worker_ = std::thread(&AudioCaptureEncoder::WorkerMain, this, &initProm);
    auto res = initFut.get();
    if (!res.ok) {
        outError = res.err;
        Stop();
        return false;
    }
    return true;
}

bool AudioCaptureEncoder::InitOnWorkerThread(std::string& outError) {
    delete impl_;
    impl_ = new Impl();

    // 1. Open default render endpoint for WASAPI loopback
    ComPtr<IMMDeviceEnumerator> devEnum;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devEnum));
    if (FAILED(hr)) {
        outError = "WASAPI: CoCreateInstance(MMDeviceEnumerator) failed";
        return false;
    }
    hr = devEnum->GetDefaultAudioEndpoint(eRender, eConsole, &impl_->device);
    if (FAILED(hr)) {
        outError = "WASAPI: No default audio render device found";
        return false;
    }
    hr = impl_->device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(impl_->audioClient.GetAddressOf()));
    if (FAILED(hr)) {
        outError = "WASAPI: Activate(IAudioClient) failed";
        return false;
    }
    hr = impl_->audioClient->GetMixFormat(&impl_->mixFmt);
    if (FAILED(hr) || !impl_->mixFmt) {
        outError = "WASAPI: GetMixFormat failed";
        return false;
    }

    impl_->srcRate = impl_->mixFmt->nSamplesPerSec;
    impl_->srcChannels = impl_->mixFmt->nChannels;
    impl_->srcBits = impl_->mixFmt->wBitsPerSample;
    impl_->isFloat = false;
    if (impl_->mixFmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        impl_->isFloat = true;
    } else if (impl_->mixFmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
               impl_->mixFmt->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(impl_->mixFmt);
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
            impl_->isFloat = true;
        }
    }

    REFERENCE_TIME hnsDur = 1000000; // 100 ms buffer
    hr = impl_->audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                        hnsDur, 0, impl_->mixFmt, nullptr);
    if (FAILED(hr)) {
        outError = "WASAPI: AudioClient::Initialize(LOOPBACK) failed";
        return false;
    }
    hr = impl_->audioClient->GetService(IID_PPV_ARGS(&impl_->captureClient));
    if (FAILED(hr)) {
        outError = "WASAPI: GetService(IAudioCaptureClient) failed";
        return false;
    }

    // 2. Instantiate Microsoft AAC Audio Encoder MFT on the SAME MTA thread
    MFT_REGISTER_TYPE_INFO aacOutInfo = {MFMediaType_Audio, MFAudioFormat_AAC};
    IMFActivate** ppAct = nullptr;
    UINT32 count = 0;
    hr = MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                   nullptr, &aacOutInfo, &ppAct, &count);
    if (FAILED(hr) || count == 0) {
        hr = MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_ALL, nullptr, &aacOutInfo, &ppAct, &count);
    }
    if (FAILED(hr) || count == 0) {
        outError = "MF: Microsoft AAC Audio Encoder MFT not found";
        return false;
    }
    hr = ppAct[0]->ActivateObject(IID_PPV_ARGS(&impl_->aacMft));
    for (UINT32 i = 0; i < count; ++i) ppAct[i]->Release();
    CoTaskMemFree(ppAct);
    if (FAILED(hr)) {
        outError = "MF: AAC Encoder ActivateObject failed";
        return false;
    }

    ComPtr<IMFMediaType> inMt;
    MFCreateMediaType(&inMt);
    inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    inMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    inMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, targetSampleRate_);
    inMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, targetChannels_);
    inMt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, targetChannels_ * 2);
    inMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, targetSampleRate_ * targetChannels_ * 2);

    ComPtr<IMFMediaType> outMt;
    MFCreateMediaType(&outMt);
    outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outMt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    outMt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    outMt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, targetSampleRate_);
    outMt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, targetChannels_);
    outMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bitrateBytesPerSec_);
    outMt->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0); // raw AAC frames (no ADTS)
    outMt->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);

    hr = impl_->aacMft->SetInputType(0, inMt.Get(), 0);
    if (FAILED(hr)) {
        outError = "MF: AAC SetInputType failed";
        return false;
    }
    hr = impl_->aacMft->SetOutputType(0, outMt.Get(), 0);
    if (FAILED(hr) && bitrateBytesPerSec_ > 24000) {
        // Safe fallback to 192 kbps if driver rejects 320/256 kbps
        bitrateBytesPerSec_ = 24000;
        outMt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bitrateBytesPerSec_);
        hr = impl_->aacMft->SetOutputType(0, outMt.Get(), 0);
    }
    if (FAILED(hr)) {
        outError = "MF: AAC SetOutputType failed";
        return false;
    }

    asc_.clear();
    ComPtr<IMFMediaType> curOut;
    if (SUCCEEDED(impl_->aacMft->GetOutputCurrentType(0, &curOut))) {
        UINT8* ud = nullptr;
        UINT32 udLen = 0;
        if (SUCCEEDED(curOut->GetAllocatedBlob(MF_MT_USER_DATA, &ud, &udLen)) && ud) {
            if (udLen > 12) {
                asc_.assign(ud + 12, ud + udLen);
            }
            CoTaskMemFree(ud);
        }
    }
    if (asc_.empty()) {
        asc_ = {0x11, 0x90}; // AAC-LC 48kHz stereo
    }

    MFT_OUTPUT_STREAM_INFO osi{};
    if (SUCCEEDED(impl_->aacMft->GetOutputStreamInfo(0, &osi))) {
        impl_->aacOutBufSize = std::max<DWORD>(osi.cbSize, 4096);
        impl_->aacProvidesSamples = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    }
    return true;
}

bool AudioCaptureEncoder::Start(int64_t qpcStart, int64_t qpcFreq, PacketCallback cb) {
    if (!workerAlive_.load()) return false;
    qpcStart_ = qpcStart;
    qpcFreq_ = qpcFreq;
    onPacket_ = std::move(cb);
    startSignaled_.store(true);
    return true;
}

void AudioCaptureEncoder::Stop() {
    stopRequested_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }
    workerAlive_.store(false);
    startSignaled_.store(false);
}

bool AudioCaptureEncoder::FeedPcmToAac(const int16_t* interleavedStereo, size_t numFrames, int64_t pts100ns) {
    if (!impl_ || !impl_->aacMft || numFrames == 0) return true;
    DWORD byteLen = static_cast<DWORD>(numFrames * targetChannels_ * sizeof(int16_t));

    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateMemoryBuffer(byteLen, &buf))) return false;
    BYTE* dst = nullptr;
    if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr))) {
        std::memcpy(dst, interleavedStereo, byteLen);
        buf->Unlock();
        buf->SetCurrentLength(byteLen);
    }
    ComPtr<IMFSample> sample;
    MFCreateSample(&sample);
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts100ns);
    sample->SetSampleDuration(static_cast<LONGLONG>(numFrames) * 10000000LL / targetSampleRate_);

    HRESULT hr = impl_->aacMft->ProcessInput(0, sample.Get(), 0);
    if (FAILED(hr)) return false;

    while (true) {
        MFT_OUTPUT_DATA_BUFFER odb{};
        odb.dwStreamID = 0;
        ComPtr<IMFSample> outS;
        if (!impl_->aacProvidesSamples) {
            MFCreateSample(&outS);
            ComPtr<IMFMediaBuffer> ob;
            MFCreateMemoryBuffer(impl_->aacOutBufSize, &ob);
            outS->AddBuffer(ob.Get());
            odb.pSample = outS.Get();
        }
        DWORD status = 0;
        hr = impl_->aacMft->ProcessOutput(0, 1, &odb, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (odb.pEvents) odb.pEvents->Release();
            break;
        }
        if (SUCCEEDED(hr) && odb.pSample) {
            ComPtr<IMFSample> s;
            if (impl_->aacProvidesSamples) s.Attach(odb.pSample);
            else s = odb.pSample;

            ComPtr<IMFMediaBuffer> contig;
            if (SUCCEEDED(s->ConvertToContiguousBuffer(&contig))) {
                BYTE* p = nullptr;
                DWORD curLen = 0;
                if (SUCCEEDED(contig->Lock(&p, nullptr, &curLen)) && curLen > 0) {
                    int64_t ptsMs = static_cast<int64_t>((impl_->aacFramesOut * 1024ULL * 1000ULL) / targetSampleRate_);
                    if (onPacket_) onPacket_(p, curLen, ptsMs);
                    ++impl_->aacFramesOut;
                    contig->Unlock();
                }
            }
        }
        if (odb.pEvents) odb.pEvents->Release();
        if (FAILED(hr)) break;
    }
    return true;
}

void AudioCaptureEncoder::DrainAac() {
    if (!impl_ || !impl_->aacMft) return;
    if (!impl_->pcmAccum.empty()) {
        size_t remFrames = impl_->pcmAccum.size() / targetChannels_;
        if (remFrames > 0) {
            int64_t pts100ns = static_cast<int64_t>((impl_->totalPcmFramesEmitted * 10000000ULL) / targetSampleRate_);
            FeedPcmToAac(impl_->pcmAccum.data(), remFrames, pts100ns);
            impl_->totalPcmFramesEmitted += remFrames;
            impl_->pcmAccum.clear();
        }
    }
    impl_->aacMft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    impl_->aacMft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);

    while (true) {
        MFT_OUTPUT_DATA_BUFFER odb{};
        odb.dwStreamID = 0;
        ComPtr<IMFSample> outS;
        if (!impl_->aacProvidesSamples) {
            MFCreateSample(&outS);
            ComPtr<IMFMediaBuffer> ob;
            MFCreateMemoryBuffer(impl_->aacOutBufSize, &ob);
            outS->AddBuffer(ob.Get());
            odb.pSample = outS.Get();
        }
        DWORD status = 0;
        HRESULT hr = impl_->aacMft->ProcessOutput(0, 1, &odb, &status);
        if (FAILED(hr)) {
            if (odb.pEvents) odb.pEvents->Release();
            break;
        }
        if (odb.pSample) {
            ComPtr<IMFSample> s;
            if (impl_->aacProvidesSamples) s.Attach(odb.pSample);
            else s = odb.pSample;
            ComPtr<IMFMediaBuffer> contig;
            if (SUCCEEDED(s->ConvertToContiguousBuffer(&contig))) {
                BYTE* p = nullptr;
                DWORD curLen = 0;
                if (SUCCEEDED(contig->Lock(&p, nullptr, &curLen)) && curLen > 0) {
                    int64_t ptsMs = static_cast<int64_t>((impl_->aacFramesOut * 1024ULL * 1000ULL) / targetSampleRate_);
                    if (onPacket_) onPacket_(p, curLen, ptsMs);
                    ++impl_->aacFramesOut;
                    contig->Unlock();
                }
            }
        }
        if (odb.pEvents) odb.pEvents->Release();
    }
}

void AudioCaptureEncoder::WorkerMain(void* initPromisePtr) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    auto* prom = static_cast<std::promise<AudioInitResult>*>(initPromisePtr);
    AudioInitResult initRes{};
    initRes.ok = InitOnWorkerThread(initRes.err);
    if (initRes.ok) workerAlive_.store(true);
    prom->set_value(initRes);

    if (initRes.ok) {
        // Wait until Start() passes master QPC clock or Stop() aborts
        while (!startSignaled_.load() && !stopRequested_.load()) {
            Sleep(2);
        }

        if (!stopRequested_.load() && SUCCEEDED(impl_->audioClient->Start())) {
            impl_->aacMft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            impl_->aacMft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

            auto floatToI16 = [](float x) -> int16_t {
                float c = std::clamp(x, -1.0f, 1.0f);
                return static_cast<int16_t>(std::lrintf(c * 32767.0f));
            };

            std::vector<int16_t> converted;
            constexpr size_t kChunkFrames = 1024;

            while (!stopRequested_.load()) {
                UINT32 packetLen = 0;
                bool gotAnyPacket = false;

                while (SUCCEEDED(impl_->captureClient->GetNextPacketSize(&packetLen)) && packetLen > 0) {
                    BYTE* data = nullptr;
                    UINT32 numFrames = 0;
                    DWORD flags = 0;
                    if (FAILED(impl_->captureClient->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr))) {
                        break;
                    }
                    gotAnyPacket = true;

                    std::vector<int16_t> srcStereo(numFrames * 2, 0);
                    if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
                        uint32_t ch = impl_->srcChannels;
                        if (impl_->isFloat && impl_->srcBits == 32) {
                            const float* f = reinterpret_cast<const float*>(data);
                            for (UINT32 i = 0; i < numFrames; ++i) {
                                float L = f[i * ch];
                                float R = (ch > 1) ? f[i * ch + 1] : L;
                                if (ch >= 6) {
                                    float C = f[i * ch + 2] * 0.707f;
                                    L = std::clamp(L + C, -1.0f, 1.0f);
                                    R = std::clamp(R + C, -1.0f, 1.0f);
                                }
                                srcStereo[i * 2] = floatToI16(L);
                                srcStereo[i * 2 + 1] = floatToI16(R);
                            }
                        } else if (!impl_->isFloat && impl_->srcBits == 16) {
                            const int16_t* s = reinterpret_cast<const int16_t*>(data);
                            for (UINT32 i = 0; i < numFrames; ++i) {
                                srcStereo[i * 2] = s[i * ch];
                                srcStereo[i * 2 + 1] = (ch > 1) ? s[i * ch + 1] : s[i * ch];
                            }
                        }
                    }
                    impl_->captureClient->ReleaseBuffer(numFrames);

                    if (impl_->srcRate == targetSampleRate_) {
                        impl_->pcmAccum.insert(impl_->pcmAccum.end(), srcStereo.begin(), srcStereo.end());
                    } else {
                        uint32_t outFrames = static_cast<uint32_t>(
                            (static_cast<uint64_t>(numFrames) * targetSampleRate_ + impl_->srcRate / 2) / impl_->srcRate);
                        converted.resize(outFrames * 2);
                        double ratio = static_cast<double>(numFrames) / std::max<uint32_t>(1, outFrames);
                        for (uint32_t i = 0; i < outFrames; ++i) {
                            double srcPos = i * ratio;
                            uint32_t idx0 = std::min<uint32_t>(static_cast<uint32_t>(srcPos), numFrames - 1);
                            uint32_t idx1 = std::min<uint32_t>(idx0 + 1, numFrames - 1);
                            double frac = srcPos - idx0;
                            converted[i * 2] = static_cast<int16_t>(
                                srcStereo[idx0 * 2] * (1.0 - frac) + srcStereo[idx1 * 2] * frac);
                            converted[i * 2 + 1] = static_cast<int16_t>(
                                srcStereo[idx0 * 2 + 1] * (1.0 - frac) + srcStereo[idx1 * 2 + 1] * frac);
                        }
                        impl_->pcmAccum.insert(impl_->pcmAccum.end(), converted.begin(), converted.end());
                    }
                }

                // Sync check against master QPC clock (fills silence when desktop is quiet)
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                double elapsedSec = static_cast<double>(now.QuadPart - qpcStart_) / static_cast<double>(qpcFreq_);
                if (elapsedSec > 0.0) {
                    int64_t expectedFrames = static_cast<int64_t>(elapsedSec * targetSampleRate_);
                    int64_t bufferedFrames = static_cast<int64_t>(impl_->pcmAccum.size() / targetChannels_);
                    int64_t producedFrames = static_cast<int64_t>(impl_->totalPcmFramesEmitted) + bufferedFrames;
                    int64_t deficit = expectedFrames - producedFrames;

                    if ((!gotAnyPacket && deficit >= 960) || deficit >= 1920) {
                        size_t padFrames = static_cast<size_t>(std::min<int64_t>(deficit, targetSampleRate_ / 4));
                        impl_->pcmAccum.insert(impl_->pcmAccum.end(), padFrames * targetChannels_, 0);
                    } else if (deficit < -2400 && bufferedFrames > 1024) {
                        size_t trim = static_cast<size_t>(std::min<int64_t>(-deficit / 2, bufferedFrames - 1024));
                        impl_->pcmAccum.resize(impl_->pcmAccum.size() - trim * targetChannels_);
                    }
                }

                while (impl_->pcmAccum.size() >= kChunkFrames * targetChannels_) {
                    int64_t pts100ns = static_cast<int64_t>((impl_->totalPcmFramesEmitted * 10000000ULL) / targetSampleRate_);
                    FeedPcmToAac(impl_->pcmAccum.data(), kChunkFrames, pts100ns);
                    impl_->totalPcmFramesEmitted += kChunkFrames;
                    impl_->pcmAccum.erase(impl_->pcmAccum.begin(),
                                          impl_->pcmAccum.begin() + static_cast<ptrdiff_t>(kChunkFrames * targetChannels_));
                }

                Sleep(8);
            }

            impl_->audioClient->Stop();
            DrainAac();
        }
    }

    delete impl_;
    impl_ = nullptr;
    workerAlive_.store(false);

    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}
