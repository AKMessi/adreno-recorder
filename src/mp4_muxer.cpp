#include "mp4_muxer.h"
#include "mkv_muxer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

void PutU8(std::vector<uint8_t>& b, uint8_t v) {
    b.push_back(v);
}

void PutU16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}

void PutU24(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}

void PutU32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}

void PutU64(std::vector<uint8_t>& b, uint64_t v) {
    PutU32(b, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
    PutU32(b, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
}

void PutI64(std::vector<uint8_t>& b, int64_t v) {
    PutU64(b, static_cast<uint64_t>(v));
}

void Put4CC(std::vector<uint8_t>& b, const char cc[4]) {
    b.push_back(static_cast<uint8_t>(cc[0]));
    b.push_back(static_cast<uint8_t>(cc[1]));
    b.push_back(static_cast<uint8_t>(cc[2]));
    b.push_back(static_cast<uint8_t>(cc[3]));
}

void PutZeros(std::vector<uint8_t>& b, size_t n) {
    b.insert(b.end(), n, 0);
}

void PutIdentityMatrix(std::vector<uint8_t>& b) {
    PutU32(b, 0x00010000); PutU32(b, 0); PutU32(b, 0);
    PutU32(b, 0); PutU32(b, 0x00010000); PutU32(b, 0);
    PutU32(b, 0); PutU32(b, 0); PutU32(b, 0x40000000);
}

std::vector<uint8_t> MakeBox(const char type[4], const std::vector<uint8_t>& body) {
    std::vector<uint8_t> out;
    out.reserve(8 + body.size());
    PutU32(out, static_cast<uint32_t>(8 + body.size()));
    Put4CC(out, type);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

std::vector<uint8_t> MakeFullBox(const char type[4], uint8_t version, uint32_t flags, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> out;
    out.reserve(12 + body.size());
    PutU32(out, static_cast<uint32_t>(12 + body.size()));
    Put4CC(out, type);
    PutU8(out, version);
    PutU24(out, flags);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

void AppendBox(std::vector<uint8_t>& dst, const std::vector<uint8_t>& box) {
    dst.insert(dst.end(), box.begin(), box.end());
}

void PutDescrTagAndLen(std::vector<uint8_t>& b, uint8_t tag, size_t len) {
    PutU8(b, tag);
    // ISO 14496-1 expandable base-128 length (1 byte when <128, up to 4 bytes otherwise)
    if (len < 0x80) {
        PutU8(b, static_cast<uint8_t>(len));
    } else {
        uint8_t tmp[4];
        int n = 0;
        size_t v = len;
        do {
            tmp[n++] = static_cast<uint8_t>(v & 0x7F);
            v >>= 7;
        } while (v > 0 && n < 4);
        for (int i = n - 1; i >= 0; --i) {
            PutU8(b, static_cast<uint8_t>(tmp[i] | (i > 0 ? 0x80 : 0x00)));
        }
    }
}

std::vector<uint8_t> BuildDinfBox() {
    std::vector<uint8_t> urlBox = MakeFullBox("url ", 0, 1, {}); // self-contained flag
    std::vector<uint8_t> drefBody;
    PutU32(drefBody, 1); // entry_count = 1
    AppendBox(drefBody, urlBox);
    return MakeBox("dinf", MakeFullBox("dref", 0, 0, drefBody));
}

std::vector<uint8_t> BuildHdlrBox(const char handler[4], const char* name) {
    std::vector<uint8_t> body;
    PutU32(body, 0); // pre_defined
    Put4CC(body, handler);
    PutZeros(body, 12); // reserved[3]
    size_t nlen = std::strlen(name) + 1;
    body.insert(body.end(), reinterpret_cast<const uint8_t*>(name),
                reinterpret_cast<const uint8_t*>(name) + nlen);
    return MakeFullBox("hdlr", 0, 0, body);
}

std::vector<uint8_t> BuildStscSingleChunkBox() {
    // 1-to-1 sample-to-chunk mapping paired with co64 (simple, universal, >4GB safe)
    std::vector<uint8_t> body;
    PutU32(body, 1); // entry_count = 1
    PutU32(body, 1); // first_chunk = 1
    PutU32(body, 1); // samples_per_chunk = 1
    PutU32(body, 1); // sample_description_index = 1
    return MakeFullBox("stsc", 0, 0, body);
}

constexpr uint32_t kMovieTimescale = 1000;  // 1 ms movie ticks
constexpr uint32_t kVideoTimescale = 90000; // Exact 1500 ticks/frame at 60 FPS!

} // namespace

Mp4Muxer::~Mp4Muxer() {
    if (file_) {
        if (!finalized_) {
            Finalize();
        } else {
            fclose(file_);
            file_ = nullptr;
        }
    }
}

bool Mp4Muxer::Open(const std::wstring& path, const MuxVideoConfig& vcfg, const MuxAudioConfig& acfg) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (file_) return false;

    vcfg_ = vcfg;
    acfg_ = acfg;
    finalized_ = false;
    videoInitialized_ = false;
    mdatBoxPos_ = -1;
    mdatPayloadBytes_ = 0;
    baseVideoPts100ns_ = -1;
    baseVideoPtsMs_ = 0;
    firstAudioRelMs_ = -1;
    videoCodecConfig_.clear();
    videoSamples_.clear();
    audioSamples_.clear();
    pendingAudio_.clear();
    bytesWritten_ = 0;

    if (_wfopen_s(&file_, path.c_str(), L"wb+") != 0 || !file_) {
        file_ = nullptr;
        return false;
    }
    setvbuf(file_, nullptr, _IOFBF, 262144);

    // 1. Write ftyp box immediately
    std::vector<uint8_t> ftypBody;
    Put4CC(ftypBody, "isom");
    PutU32(ftypBody, 0x00000200);
    Put4CC(ftypBody, "isom");
    Put4CC(ftypBody, "iso2");
    Put4CC(ftypBody, (vcfg_.codec == VideoCodecKind::HEVC) ? "hvc1" : "avc1");
    Put4CC(ftypBody, "mp41");
    auto ftyp = MakeBox("ftyp", ftypBody);
    if (!WriteBytes(ftyp.data(), ftyp.size())) {
        fclose(file_);
        file_ = nullptr;
        return false;
    }

    // 2. Open 64-bit largesize mdat header (16 bytes; patched cleanly on Finalize())
    mdatBoxPos_ = CurrentPos();
    std::vector<uint8_t> mdatHdr;
    PutU32(mdatHdr, 1); // size == 1 signals 64-bit largesize
    Put4CC(mdatHdr, "mdat");
    PutU64(mdatHdr, 16);
    if (!WriteBytes(mdatHdr.data(), mdatHdr.size())) {
        fclose(file_);
        file_ = nullptr;
        return false;
    }

    return true;
}

int64_t Mp4Muxer::CurrentPos() const {
    return _ftelli64(file_);
}

bool Mp4Muxer::WriteBytes(const void* data, size_t size) {
    if (!file_ || size == 0) return true;
    if (fwrite(data, 1, size, file_) != size) return false;
    bytesWritten_ += size;
    return true;
}

bool Mp4Muxer::PatchAt(int64_t fileOffset, const void* data, size_t size) {
    if (!file_ || fileOffset < 0) return false;
    int64_t saved = _ftelli64(file_);
    if (_fseeki64(file_, fileOffset, SEEK_SET) != 0) return false;
    bool ok = (fwrite(data, 1, size, file_) == size);
    _fseeki64(file_, saved, SEEK_SET);
    return ok;
}

bool Mp4Muxer::WriteVideoPayload(const std::vector<uint8_t>& payload, int64_t pts90k, bool isKey) {
    if (payload.empty()) return true;
    uint64_t off = static_cast<uint64_t>(CurrentPos());
    if (!WriteBytes(payload.data(), payload.size())) return false;
    mdatPayloadBytes_ += payload.size();
    videoSamples_.push_back({off, static_cast<uint32_t>(payload.size()), pts90k, isKey});
    return true;
}

bool Mp4Muxer::WriteAudioPayload(const uint8_t* data, size_t size, int64_t ptsMs) {
    if (!data || size == 0) return true;
    if (firstAudioRelMs_ < 0) {
        if (ptsMs < baseVideoPtsMs_ - 21) {
            return true; // Drop pre-roll audio prior to video frame 0
        }
        firstAudioRelMs_ = std::max<int64_t>(0, ptsMs - baseVideoPtsMs_);
    }
    uint64_t off = static_cast<uint64_t>(CurrentPos());
    if (!WriteBytes(data, size)) return false;
    mdatPayloadBytes_ += size;
    audioSamples_.push_back({off, static_cast<uint32_t>(size)});
    return true;
}

bool Mp4Muxer::WriteVideoFrame(const uint8_t* annexBData, size_t size, int64_t pts100ns, bool isKeyframe) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!file_ || finalized_ || !annexBData || size == 0) return false;

    auto nalus = MkvMuxer::SplitAnnexBNalus(annexBData, size);
    if (nalus.empty()) return true;

    bool hasIdr = isKeyframe;
    for (const auto& [p, l] : nalus) {
        if (vcfg_.codec == VideoCodecKind::H264) {
            if ((p[0] & 0x1F) == 5) hasIdr = true;
        } else {
            uint8_t nt = (p[0] >> 1) & 0x3F;
            if (nt == 19 || nt == 20 || nt == 21) hasIdr = true;
        }
    }

    if (!videoInitialized_) {
        std::vector<uint8_t> cfg;
        bool ok = (vcfg_.codec == VideoCodecKind::H264)
            ? MkvMuxer::BuildAvccFromNalus(nalus, cfg)
            : MkvMuxer::BuildHvccFromNalus(nalus, cfg);
        if (!ok) {
            // Wait until first keyframe carrying VPS/SPS/PPS (or SPS/PPS)
            return true;
        }
        videoCodecConfig_ = std::move(cfg);
        baseVideoPts100ns_ = pts100ns;
        baseVideoPtsMs_ = static_cast<int64_t>(std::llround(static_cast<double>(pts100ns) / 10000.0));
        videoInitialized_ = true;

        // Flush any buffered initial audio packets aligned to baseVideoPtsMs_
        for (const auto& pa : pendingAudio_) {
            WriteAudioPayload(pa.data.data(), pa.data.size(), pa.ptsMs);
        }
        pendingAudio_.clear();
    }

    // Exact 90 kHz timestamp (60 FPS -> exact 1500 ticks/frame, zero rounding drift!)
    int64_t rel100ns = std::max<int64_t>(0, pts100ns - baseVideoPts100ns_);
    int64_t pts90k = (rel100ns * static_cast<int64_t>(kVideoTimescale) + 5000000LL) / 10000000LL;
    if (!videoSamples_.empty() && pts90k <= videoSamples_.back().pts90k) {
        pts90k = videoSamples_.back().pts90k + 1;
    }

    // Strip inline VPS/SPS/PPS/AUD since parameter sets live in hvcC/avcC (required by hvc1/avc1!)
    auto payload = MkvMuxer::ConvertAnnexBToLengthPrefixed(nalus, vcfg_.codec, true);
    return WriteVideoPayload(payload, pts90k, hasIdr);
}

bool Mp4Muxer::WriteAudioFrame(const uint8_t* aacData, size_t size, int64_t ptsMs) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!file_ || finalized_ || !acfg_.enabled || !aacData || size == 0) return false;

    if (!videoInitialized_) {
        if (pendingAudio_.size() < 256) {
            pendingAudio_.push_back({std::vector<uint8_t>(aacData, aacData + size), ptsMs});
        }
        return true;
    }
    return WriteAudioPayload(aacData, size, ptsMs);
}

std::vector<uint8_t> Mp4Muxer::BuildMoovBox() const {
    const uint32_t nominalVidDelta = static_cast<uint32_t>(
        (static_cast<uint64_t>(kVideoTimescale) * std::max<uint32_t>(1, vcfg_.fpsDen)) /
        std::max<uint32_t>(1, vcfg_.fpsNum));

    // Compute exact video duration in 90 kHz ticks & movie ms
    uint64_t vidDur90k = 0;
    std::vector<uint32_t> vidDeltas;
    vidDeltas.reserve(videoSamples_.size());
    for (size_t i = 0; i < videoSamples_.size(); ++i) {
        uint32_t d = nominalVidDelta;
        if (i + 1 < videoSamples_.size()) {
            int64_t diff = videoSamples_[i + 1].pts90k - videoSamples_[i].pts90k;
            d = (diff > 0) ? static_cast<uint32_t>(diff) : 1u;
        }
        vidDeltas.push_back(d);
        vidDur90k += d;
    }
    uint64_t vidDurMs = (vidDur90k * kMovieTimescale + (kVideoTimescale / 2)) / kVideoTimescale;

    const bool hasAudio = acfg_.enabled && !audioSamples_.empty() && acfg_.sampleRate > 0;
    const uint32_t aacFrameSamples = 1024;
    uint64_t audDurSamples = hasAudio ? (static_cast<uint64_t>(audioSamples_.size()) * aacFrameSamples) : 0;
    uint64_t audOffsetMs = (hasAudio && firstAudioRelMs_ > 10) ? static_cast<uint64_t>(firstAudioRelMs_) : 0;
    uint64_t audMediaMs = hasAudio
        ? ((audDurSamples * kMovieTimescale + (acfg_.sampleRate / 2)) / acfg_.sampleRate)
        : 0;
    uint64_t audTrackDurMs = audOffsetMs + audMediaMs;

    uint64_t movieDurMs = std::max(vidDurMs, audTrackDurMs);

    // --- 1. mvhd (version 1) ---
    std::vector<uint8_t> mvhdBody;
    PutU64(mvhdBody, 0); // creation_time
    PutU64(mvhdBody, 0); // modification_time
    PutU32(mvhdBody, kMovieTimescale);
    PutU64(mvhdBody, movieDurMs);
    PutU32(mvhdBody, 0x00010000); // rate = 1.0
    PutU16(mvhdBody, 0x0100);     // volume = 1.0
    PutZeros(mvhdBody, 10);       // reserved
    PutIdentityMatrix(mvhdBody);
    PutZeros(mvhdBody, 24);       // pre_defined[6]
    PutU32(mvhdBody, hasAudio ? 3u : 2u); // next_track_ID
    auto mvhdBox = MakeFullBox("mvhd", 1, 0, mvhdBody);

    // --- 2. Video trak (Track ID 1) ---
    std::vector<uint8_t> vidTrakBody;
    {
        // tkhd (version 1, flags = enabled | in_movie)
        std::vector<uint8_t> tkhdBody;
        PutU64(tkhdBody, 0);
        PutU64(tkhdBody, 0);
        PutU32(tkhdBody, 1); // track_ID = 1
        PutU32(tkhdBody, 0); // reserved
        PutU64(tkhdBody, vidDurMs);
        PutZeros(tkhdBody, 8);
        PutU16(tkhdBody, 0); // layer
        PutU16(tkhdBody, 0); // alternate_group
        PutU16(tkhdBody, 0); // volume (0 for video)
        PutU16(tkhdBody, 0); // reserved
        PutIdentityMatrix(tkhdBody);
        PutU32(tkhdBody, vcfg_.width << 16);
        PutU32(tkhdBody, vcfg_.height << 16);
        AppendBox(vidTrakBody, MakeFullBox("tkhd", 1, 0x000003, tkhdBody));

        // mdhd (version 1, 90 kHz)
        std::vector<uint8_t> mdhdBody;
        PutU64(mdhdBody, 0);
        PutU64(mdhdBody, 0);
        PutU32(mdhdBody, kVideoTimescale);
        PutU64(mdhdBody, vidDur90k);
        PutU16(mdhdBody, 0x55C4); // "und"
        PutU16(mdhdBody, 0);

        // stsd -> hvc1 or avc1
        std::vector<uint8_t> visEntry;
        PutZeros(visEntry, 6);
        PutU16(visEntry, 1); // data_reference_index
        PutZeros(visEntry, 16);
        PutU16(visEntry, static_cast<uint16_t>(vcfg_.width));
        PutU16(visEntry, static_cast<uint16_t>(vcfg_.height));
        PutU32(visEntry, 0x00480000); // 72 dpi
        PutU32(visEntry, 0x00480000); // 72 dpi
        PutU32(visEntry, 0);
        PutU16(visEntry, 1); // frame_count
        {
            const char* cname = "AdrenoRecorder";
            size_t clen = std::strlen(cname);
            PutU8(visEntry, static_cast<uint8_t>(clen));
            visEntry.insert(visEntry.end(), reinterpret_cast<const uint8_t*>(cname),
                            reinterpret_cast<const uint8_t*>(cname) + clen);
            PutZeros(visEntry, 31 - clen);
        }
        PutU16(visEntry, 0x0018); // depth = 24
        PutU16(visEntry, 0xFFFF); // pre_defined = -1

        // hvcC or avcC config box
        AppendBox(visEntry, MakeBox((vcfg_.codec == VideoCodecKind::HEVC) ? "hvcC" : "avcC", videoCodecConfig_));

        // colr box: BT.709 Studio (nclx: primaries=1, transfer=1, matrix=1, full_range=0)
        {
            std::vector<uint8_t> colrBody;
            Put4CC(colrBody, "nclx");
            PutU16(colrBody, 1); // BT.709 primaries
            PutU16(colrBody, 1); // BT.709 transfer
            PutU16(colrBody, 1); // BT.709 matrix
            PutU8(colrBody, 0x00); // limited/studio range (16-235)
            AppendBox(visEntry, MakeBox("colr", colrBody));
        }

        // pasp box: 1:1 square pixels
        {
            std::vector<uint8_t> paspBody;
            PutU32(paspBody, 1);
            PutU32(paspBody, 1);
            AppendBox(visEntry, MakeBox("pasp", paspBody));
        }

        std::vector<uint8_t> stsdBody;
        PutU32(stsdBody, 1); // entry_count = 1
        AppendBox(stsdBody, MakeBox((vcfg_.codec == VideoCodecKind::HEVC) ? "hvc1" : "avc1", visEntry));

        // stts (run-length encoded deltas)
        std::vector<std::pair<uint32_t, uint32_t>> sttsRuns;
        for (uint32_t d : vidDeltas) {
            if (!sttsRuns.empty() && sttsRuns.back().second == d) {
                ++sttsRuns.back().first;
            } else {
                sttsRuns.emplace_back(1u, d);
            }
        }
        std::vector<uint8_t> sttsBody;
        PutU32(sttsBody, static_cast<uint32_t>(sttsRuns.size()));
        for (const auto& [cnt, delta] : sttsRuns) {
            PutU32(sttsBody, cnt);
            PutU32(sttsBody, delta);
        }

        // stss (1-based sync sample / IDR keyframe indices)
        std::vector<uint32_t> keyIndices;
        for (size_t i = 0; i < videoSamples_.size(); ++i) {
            if (videoSamples_[i].isKey) {
                keyIndices.push_back(static_cast<uint32_t>(i + 1));
            }
        }
        std::vector<uint8_t> stssBody;
        PutU32(stssBody, static_cast<uint32_t>(keyIndices.size()));
        for (uint32_t k : keyIndices) PutU32(stssBody, k);

        // stsz
        std::vector<uint8_t> stszBody;
        PutU32(stszBody, 0); // variable sample sizes
        PutU32(stszBody, static_cast<uint32_t>(videoSamples_.size()));
        for (const auto& s : videoSamples_) PutU32(stszBody, s.size);

        // co64 (64-bit offsets for >4 GB recording support)
        std::vector<uint8_t> co64Body;
        PutU32(co64Body, static_cast<uint32_t>(videoSamples_.size()));
        for (const auto& s : videoSamples_) PutU64(co64Body, s.offset);

        std::vector<uint8_t> stblBody;
        AppendBox(stblBody, MakeFullBox("stsd", 0, 0, stsdBody));
        AppendBox(stblBody, MakeFullBox("stts", 0, 0, sttsBody));
        if (!keyIndices.empty()) {
            AppendBox(stblBody, MakeFullBox("stss", 0, 0, stssBody));
        }
        AppendBox(stblBody, BuildStscSingleChunkBox());
        AppendBox(stblBody, MakeFullBox("stsz", 0, 0, stszBody));
        AppendBox(stblBody, MakeFullBox("co64", 0, 0, co64Body));

        std::vector<uint8_t> vmhdBody;
        PutZeros(vmhdBody, 8);

        std::vector<uint8_t> minfBody;
        AppendBox(minfBody, MakeFullBox("vmhd", 0, 1, vmhdBody));
        AppendBox(minfBody, BuildDinfBox());
        AppendBox(minfBody, MakeBox("stbl", stblBody));

        std::vector<uint8_t> mdiaBody;
        AppendBox(mdiaBody, MakeFullBox("mdhd", 1, 0, mdhdBody));
        AppendBox(mdiaBody, BuildHdlrBox("vide", "VideoHandler"));
        AppendBox(mdiaBody, MakeBox("minf", minfBody));
        AppendBox(vidTrakBody, MakeBox("mdia", mdiaBody));
    }
    auto vidTrakBox = MakeBox("trak", vidTrakBody);

    // --- 3. Audio trak (Track ID 2, optional) ---
    std::vector<uint8_t> audTrakBox;
    if (hasAudio) {
        std::vector<uint8_t> audTrakBody;

        // tkhd (version 1)
        std::vector<uint8_t> tkhdBody;
        PutU64(tkhdBody, 0);
        PutU64(tkhdBody, 0);
        PutU32(tkhdBody, 2); // track_ID = 2
        PutU32(tkhdBody, 0);
        PutU64(tkhdBody, audTrackDurMs);
        PutZeros(tkhdBody, 8);
        PutU16(tkhdBody, 0);
        PutU16(tkhdBody, 1);      // alternate_group = 1
        PutU16(tkhdBody, 0x0100); // volume = 1.0
        PutU16(tkhdBody, 0);
        PutIdentityMatrix(tkhdBody);
        PutU32(tkhdBody, 0); // width = 0
        PutU32(tkhdBody, 0); // height = 0
        AppendBox(audTrakBody, MakeFullBox("tkhd", 1, 0x000003, tkhdBody));

        // Optional edts -> elst if audio started >10ms after video frame 0 (locks exact A/V sync)
        if (audOffsetMs > 0) {
            std::vector<uint8_t> elstBody;
            PutU32(elstBody, 2); // 2 entries
            // Entry 1: empty delay before audio begins
            PutU64(elstBody, audOffsetMs);
            PutI64(elstBody, -1);
            PutU16(elstBody, 1); PutU16(elstBody, 0);
            // Entry 2: active audio media from t=0
            PutU64(elstBody, audMediaMs);
            PutI64(elstBody, 0);
            PutU16(elstBody, 1); PutU16(elstBody, 0);
            AppendBox(audTrakBody, MakeBox("edts", MakeFullBox("elst", 1, 0, elstBody)));
        }

        // mdhd (version 1, timescale = sampleRate e.g. 48000)
        std::vector<uint8_t> mdhdBody;
        PutU64(mdhdBody, 0);
        PutU64(mdhdBody, 0);
        PutU32(mdhdBody, acfg_.sampleRate);
        PutU64(mdhdBody, audDurSamples);
        PutU16(mdhdBody, 0x55C4); // "und"
        PutU16(mdhdBody, 0);

        // stsd -> mp4a + esds
        std::vector<uint8_t> asc = acfg_.audioSpecificConfig;
        if (asc.empty()) {
            asc = {0x11, 0x90}; // AAC-LC 48kHz stereo fallback
        }
        uint32_t brBps = (acfg_.bitrateBps > 0) ? acfg_.bitrateBps : 320000u;

        std::vector<uint8_t> decSpec;
        PutDescrTagAndLen(decSpec, 0x05, asc.size());
        decSpec.insert(decSpec.end(), asc.begin(), asc.end());

        std::vector<uint8_t> decCfgPayload;
        PutU8(decCfgPayload, 0x40); // MPEG-4 Audio (AAC)
        PutU8(decCfgPayload, 0x15); // streamType=5 (audio) << 2 | 1
        PutU24(decCfgPayload, 0x001800); // bufferSizeDB
        PutU32(decCfgPayload, brBps);    // maxBitrate
        PutU32(decCfgPayload, brBps);    // avgBitrate
        decCfgPayload.insert(decCfgPayload.end(), decSpec.begin(), decSpec.end());

        std::vector<uint8_t> decCfg;
        PutDescrTagAndLen(decCfg, 0x04, decCfgPayload.size());
        decCfg.insert(decCfg.end(), decCfgPayload.begin(), decCfgPayload.end());

        std::vector<uint8_t> slCfg;
        PutDescrTagAndLen(slCfg, 0x06, 1);
        PutU8(slCfg, 0x02); // predefined = MP4

        std::vector<uint8_t> esPayload;
        PutU16(esPayload, 2); // ES_ID = 2
        PutU8(esPayload, 0);  // flags
        esPayload.insert(esPayload.end(), decCfg.begin(), decCfg.end());
        esPayload.insert(esPayload.end(), slCfg.begin(), slCfg.end());

        std::vector<uint8_t> esdsBody;
        PutDescrTagAndLen(esdsBody, 0x03, esPayload.size());
        esdsBody.insert(esdsBody.end(), esPayload.begin(), esPayload.end());

        std::vector<uint8_t> mp4aBody;
        PutZeros(mp4aBody, 6);
        PutU16(mp4aBody, 1); // data_reference_index
        PutZeros(mp4aBody, 8);
        PutU16(mp4aBody, static_cast<uint16_t>(acfg_.channels));
        PutU16(mp4aBody, 16); // samplesize = 16-bit
        PutU16(mp4aBody, 0);
        PutU16(mp4aBody, 0);
        PutU32(mp4aBody, acfg_.sampleRate << 16);
        AppendBox(mp4aBody, MakeFullBox("esds", 0, 0, esdsBody));

        std::vector<uint8_t> stsdBody;
        PutU32(stsdBody, 1);
        AppendBox(stsdBody, MakeBox("mp4a", mp4aBody));

        // stts: every AAC-LC frame is exactly 1024 samples
        std::vector<uint8_t> sttsBody;
        PutU32(sttsBody, 1);
        PutU32(sttsBody, static_cast<uint32_t>(audioSamples_.size()));
        PutU32(sttsBody, aacFrameSamples);

        // stsz
        std::vector<uint8_t> stszBody;
        PutU32(stszBody, 0);
        PutU32(stszBody, static_cast<uint32_t>(audioSamples_.size()));
        for (const auto& s : audioSamples_) PutU32(stszBody, s.size);

        // co64
        std::vector<uint8_t> co64Body;
        PutU32(co64Body, static_cast<uint32_t>(audioSamples_.size()));
        for (const auto& s : audioSamples_) PutU64(co64Body, s.offset);

        std::vector<uint8_t> stblBody;
        AppendBox(stblBody, MakeFullBox("stsd", 0, 0, stsdBody));
        AppendBox(stblBody, MakeFullBox("stts", 0, 0, sttsBody));
        AppendBox(stblBody, BuildStscSingleChunkBox());
        AppendBox(stblBody, MakeFullBox("stsz", 0, 0, stszBody));
        AppendBox(stblBody, MakeFullBox("co64", 0, 0, co64Body));

        std::vector<uint8_t> smhdBody;
        PutZeros(smhdBody, 4);

        std::vector<uint8_t> minfBody;
        AppendBox(minfBody, MakeFullBox("smhd", 0, 0, smhdBody));
        AppendBox(minfBody, BuildDinfBox());
        AppendBox(minfBody, MakeBox("stbl", stblBody));

        std::vector<uint8_t> mdiaBody;
        AppendBox(mdiaBody, MakeFullBox("mdhd", 1, 0, mdhdBody));
        AppendBox(mdiaBody, BuildHdlrBox("soun", "SoundHandler"));
        AppendBox(mdiaBody, MakeBox("minf", minfBody));
        AppendBox(audTrakBody, MakeBox("mdia", mdiaBody));

        audTrakBox = MakeBox("trak", audTrakBody);
    }

    std::vector<uint8_t> moovBody;
    AppendBox(moovBody, mvhdBox);
    AppendBox(moovBody, vidTrakBox);
    if (!audTrakBox.empty()) {
        AppendBox(moovBody, audTrakBox);
    }
    return MakeBox("moov", moovBody);
}

bool Mp4Muxer::Finalize() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!file_) return true;
    if (finalized_) return true;
    finalized_ = true;

    if (videoInitialized_ && !videoSamples_.empty()) {
        // Patch 64-bit mdat largesize (at mdatBoxPos_ + 8)
        uint64_t totalMdatSize = 16ULL + mdatPayloadBytes_;
        uint8_t sizeBE[8];
        for (int i = 7; i >= 0; --i) {
            sizeBE[7 - i] = static_cast<uint8_t>((totalMdatSize >> (i * 8)) & 0xFF);
        }
        PatchAt(mdatBoxPos_ + 8, sizeBE, 8);

        // Append complete ISO BMFF moov atom
        auto moov = BuildMoovBox();
        WriteBytes(moov.data(), moov.size());
    }

    fflush(file_);
    fclose(file_);
    file_ = nullptr;
    return true;
}

uint64_t Mp4Muxer::GetBytesWritten() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return bytesWritten_;
}
