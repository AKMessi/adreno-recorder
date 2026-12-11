#include "mkv_muxer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

// ============================================================
// EBML encoding helpers
// ============================================================
void AppendUIntBE(std::vector<uint8_t>& buf, uint64_t val, int numBytes) {
    for (int i = numBytes - 1; i >= 0; --i) {
        buf.push_back(static_cast<uint8_t>((val >> (i * 8)) & 0xFF));
    }
}

void AppendElementID(std::vector<uint8_t>& buf, uint32_t id) {
    if (id <= 0xFF) {
        buf.push_back(static_cast<uint8_t>(id));
    } else if (id <= 0xFFFF) {
        buf.push_back(static_cast<uint8_t>((id >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(id & 0xFF));
    } else if (id <= 0xFFFFFF) {
        buf.push_back(static_cast<uint8_t>((id >> 16) & 0xFF));
        buf.push_back(static_cast<uint8_t>((id >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(id & 0xFF));
    } else {
        buf.push_back(static_cast<uint8_t>((id >> 24) & 0xFF));
        buf.push_back(static_cast<uint8_t>((id >> 16) & 0xFF));
        buf.push_back(static_cast<uint8_t>((id >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(id & 0xFF));
    }
}

void AppendVIntSize(std::vector<uint8_t>& buf, uint64_t size) {
    if (size < 0x7F) {
        buf.push_back(static_cast<uint8_t>(0x80 | size));
    } else if (size < 0x3FFF) {
        buf.push_back(static_cast<uint8_t>(0x40 | (size >> 8)));
        buf.push_back(static_cast<uint8_t>(size & 0xFF));
    } else if (size < 0x1FFFFF) {
        buf.push_back(static_cast<uint8_t>(0x20 | (size >> 16)));
        buf.push_back(static_cast<uint8_t>((size >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(size & 0xFF));
    } else if (size < 0x0FFFFFFF) {
        buf.push_back(static_cast<uint8_t>(0x10 | (size >> 24)));
        buf.push_back(static_cast<uint8_t>((size >> 16) & 0xFF));
        buf.push_back(static_cast<uint8_t>((size >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(size & 0xFF));
    } else {
        // 8-byte VINT size
        uint64_t v = (0x01ULL << 56) | (size & 0x00FFFFFFFFFFFFFFULL);
        AppendUIntBE(buf, v, 8);
    }
}

void MakeVInt8(uint64_t size, uint8_t out[8]) {
    uint64_t v = (0x01ULL << 56) | (size & 0x00FFFFFFFFFFFFFFULL);
    for (int i = 7; i >= 0; --i) {
        out[7 - i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
    }
}

constexpr uint8_t kUnknownSize8[8] = {0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

void AppendEbmlUInt(std::vector<uint8_t>& buf, uint32_t id, uint64_t val) {
    AppendElementID(buf, id);
    int n = 1;
    uint64_t t = val;
    while (t > 0xFF) { t >>= 8; ++n; }
    AppendVIntSize(buf, static_cast<uint64_t>(n));
    AppendUIntBE(buf, val, n);
}

void AppendEbmlFloat64(std::vector<uint8_t>& buf, uint32_t id, double val) {
    AppendElementID(buf, id);
    AppendVIntSize(buf, 8);
    uint64_t bits = 0;
    static_assert(sizeof(double) == sizeof(uint64_t));
    std::memcpy(&bits, &val, sizeof(bits));
    AppendUIntBE(buf, bits, 8);
}

void AppendEbmlString(std::vector<uint8_t>& buf, uint32_t id, const std::string& s) {
    AppendElementID(buf, id);
    AppendVIntSize(buf, s.size());
    buf.insert(buf.end(), s.begin(), s.end());
}

void AppendEbmlBinary(std::vector<uint8_t>& buf, uint32_t id, const uint8_t* data, size_t len) {
    AppendElementID(buf, id);
    AppendVIntSize(buf, len);
    buf.insert(buf.end(), data, data + len);
}

void AppendEbmlMaster(std::vector<uint8_t>& buf, uint32_t id, const std::vector<uint8_t>& body) {
    AppendElementID(buf, id);
    AppendVIntSize(buf, body.size());
    buf.insert(buf.end(), body.begin(), body.end());
}

// ============================================================
// Bitstream reader + RBSP emulation prevention removal for HEVC SPS
// ============================================================
std::vector<uint8_t> RemoveEmulationPrevention(const uint8_t* data, size_t len) {
    std::vector<uint8_t> out;
    out.reserve(len);
    int zeros = 0;
    for (size_t i = 0; i < len; ++i) {
        if (zeros == 2 && data[i] == 0x03) {
            zeros = 0;
            continue;
        }
        out.push_back(data[i]);
        if (data[i] == 0x00) ++zeros;
        else zeros = 0;
    }
    return out;
}

class BitReader {
public:
    BitReader(const uint8_t* data, size_t bytes) : data_(data), totalBits_(bytes * 8) {}
    uint32_t ReadBits(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            v <<= 1;
            if (pos_ < totalBits_) {
                uint8_t b = data_[pos_ >> 3];
                v |= (b >> (7 - (pos_ & 7))) & 1u;
                ++pos_;
            }
        }
        return v;
    }
    uint32_t ReadUE() {
        int zeros = 0;
        while (pos_ < totalBits_ && ReadBits(1) == 0) {
            ++zeros;
            if (zeros > 31) return 0;
        }
        if (zeros == 0) return 0;
        return ((1u << zeros) - 1u) + ReadBits(zeros);
    }
    void SkipBits(int n) { pos_ = std::min(totalBits_, pos_ + static_cast<size_t>(n)); }
private:
    const uint8_t* data_;
    size_t totalBits_;
    size_t pos_ = 0;
};

} // namespace

MkvMuxer::~MkvMuxer() {
    if (file_) {
        if (!finalized_) {
            Finalize();
        } else {
            fclose(file_);
            file_ = nullptr;
        }
    }
}

bool MkvMuxer::Open(const std::wstring& path, const MkvVideoConfig& vcfg, const MkvAudioConfig& acfg) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (file_) return false;
    vcfg_ = vcfg;
    acfg_ = acfg;
    headerWritten_ = false;
    finalized_ = false;
    clusterOpen_ = false;
    basePtsMs_ = -1;
    maxPtsMs_ = 0;
    bytesWritten_ = 0;
    clustersSinceFlush_ = 0;
    cues_.clear();
    pendingAudio_.clear();

    if (_wfopen_s(&file_, path.c_str(), L"wb+") != 0 || !file_) {
        file_ = nullptr;
        return false;
    }
    // Use 256KB stdio buffer for smooth high-bitrate sequential writes
    setvbuf(file_, nullptr, _IOFBF, 262144);
    return true;
}

int64_t MkvMuxer::CurrentPos() const {
    return _ftelli64(file_);
}

bool MkvMuxer::WriteBytes(const void* data, size_t size) {
    if (!file_ || size == 0) return true;
    if (fwrite(data, 1, size, file_) != size) return false;
    bytesWritten_ += size;
    return true;
}

bool MkvMuxer::PatchAt(int64_t fileOffset, const void* data, size_t size) {
    if (!file_ || fileOffset < 0) return false;
    int64_t saved = _ftelli64(file_);
    if (_fseeki64(file_, fileOffset, SEEK_SET) != 0) return false;
    bool ok = (fwrite(data, 1, size, file_) == size);
    _fseeki64(file_, saved, SEEK_SET);
    return ok;
}

// ============================================================
// Annex-B NALU Splitting & AVCC / HVCC Construction
// ============================================================
std::vector<std::pair<const uint8_t*, size_t>> MkvMuxer::SplitAnnexBNalus(const uint8_t* data, size_t size) {
    std::vector<std::pair<const uint8_t*, size_t>> nalus;
    auto findStartCode = [&](size_t from, size_t& scLen) -> size_t {
        for (size_t p = from; p + 2 < size; ++p) {
            if (data[p] == 0 && data[p + 1] == 0) {
                if (data[p + 2] == 1) {
                    scLen = 3;
                    return p;
                }
                if (p + 3 < size && data[p + 2] == 0 && data[p + 3] == 1) {
                    scLen = 4;
                    return p;
                }
            }
        }
        scLen = 0;
        return size;
    };

    size_t scLen = 0;
    size_t pos = findStartCode(0, scLen);
    while (pos < size) {
        size_t naluStart = pos + scLen;
        size_t nextScLen = 0;
        size_t nextPos = findStartCode(naluStart, nextScLen);
        size_t naluEnd = nextPos;
        if (naluEnd > naluStart) {
            nalus.emplace_back(data + naluStart, naluEnd - naluStart);
        }
        pos = nextPos;
        scLen = nextScLen;
    }
    return nalus;
}

bool MkvMuxer::BuildAvccFromNalus(const std::vector<std::pair<const uint8_t*, size_t>>& nalus, std::vector<uint8_t>& outAvcc) {
    std::vector<std::pair<const uint8_t*, size_t>> spsList, ppsList;
    for (const auto& [ptr, len] : nalus) {
        if (len < 1) continue;
        uint8_t nt = ptr[0] & 0x1F;
        if (nt == 7) spsList.emplace_back(ptr, len);
        else if (nt == 8) ppsList.emplace_back(ptr, len);
    }
    if (spsList.empty() || ppsList.empty() || spsList[0].second < 4) return false;

    const uint8_t* sps0 = spsList[0].first;
    outAvcc.clear();
    outAvcc.push_back(1);         // configurationVersion
    outAvcc.push_back(sps0[1]);   // AVCProfileIndication
    outAvcc.push_back(sps0[2]);   // profile_compatibility
    outAvcc.push_back(sps0[3]);   // AVCLevelIndication
    outAvcc.push_back(0xFF);      // lengthSizeMinusOne = 3 (4-byte length)
    outAvcc.push_back(static_cast<uint8_t>(0xE0 | (spsList.size() & 0x1F)));
    for (const auto& [p, l] : spsList) {
        outAvcc.push_back(static_cast<uint8_t>((l >> 8) & 0xFF));
        outAvcc.push_back(static_cast<uint8_t>(l & 0xFF));
        outAvcc.insert(outAvcc.end(), p, p + l);
    }
    outAvcc.push_back(static_cast<uint8_t>(ppsList.size() & 0xFF));
    for (const auto& [p, l] : ppsList) {
        outAvcc.push_back(static_cast<uint8_t>((l >> 8) & 0xFF));
        outAvcc.push_back(static_cast<uint8_t>(l & 0xFF));
        outAvcc.insert(outAvcc.end(), p, p + l);
    }
    return true;
}

bool MkvMuxer::BuildHvccFromNalus(const std::vector<std::pair<const uint8_t*, size_t>>& nalus, std::vector<uint8_t>& outHvcc) {
    std::vector<std::pair<const uint8_t*, size_t>> vpsList, spsList, ppsList;
    for (const auto& [ptr, len] : nalus) {
        if (len < 2) continue;
        uint8_t nt = (ptr[0] >> 1) & 0x3F;
        if (nt == 32) vpsList.emplace_back(ptr, len);
        else if (nt == 33) spsList.emplace_back(ptr, len);
        else if (nt == 34) ppsList.emplace_back(ptr, len);
    }
    if (vpsList.empty() || spsList.empty() || ppsList.empty()) return false;

    // Parse general profile_tier_level + chroma_format_idc + bit_depth from SPS RBSP
    uint8_t generalProfileSpace = 0, generalTierFlag = 0, generalProfileIdc = 1;
    uint32_t generalProfileCompatFlags = 0x60000000;
    uint64_t generalConstraintFlags = 0;
    uint8_t generalLevelIdc = 123; // L4.1 default
    uint8_t chromaFormatIdc = 1;   // 4:2:0
    uint8_t bitDepthLumaMinus8 = 0;
    uint8_t bitDepthChromaMinus8 = 0;

    if (spsList[0].second > 2) {
        auto rbsp = RemoveEmulationPrevention(spsList[0].first + 2, spsList[0].second - 2);
        BitReader br(rbsp.data(), rbsp.size());
        br.SkipBits(4); // sps_video_parameter_set_id
        uint32_t maxSubLayersMinus1 = br.ReadBits(3);
        br.SkipBits(1); // sps_temporal_id_nesting_flag

        // profile_tier_level(1, maxSubLayersMinus1)
        generalProfileSpace = static_cast<uint8_t>(br.ReadBits(2));
        generalTierFlag = static_cast<uint8_t>(br.ReadBits(1));
        generalProfileIdc = static_cast<uint8_t>(br.ReadBits(5));
        generalProfileCompatFlags = br.ReadBits(32);
        uint64_t cHi = br.ReadBits(16);
        uint64_t cLo = br.ReadBits(32);
        generalConstraintFlags = (cHi << 32) | cLo;
        generalLevelIdc = static_cast<uint8_t>(br.ReadBits(8));

        std::vector<uint32_t> subProf(maxSubLayersMinus1), subLvl(maxSubLayersMinus1);
        for (uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
            subProf[i] = br.ReadBits(1);
            subLvl[i] = br.ReadBits(1);
        }
        if (maxSubLayersMinus1 > 0) {
            for (uint32_t i = maxSubLayersMinus1; i < 8; ++i) br.SkipBits(2);
        }
        for (uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
            if (subProf[i]) br.SkipBits(88);
            if (subLvl[i]) br.SkipBits(8);
        }

        br.ReadUE(); // sps_seq_parameter_set_id
        chromaFormatIdc = static_cast<uint8_t>(br.ReadUE());
        if (chromaFormatIdc == 3) br.SkipBits(1); // separate_colour_plane_flag
        br.ReadUE(); // pic_width_in_luma_samples
        br.ReadUE(); // pic_height_in_luma_samples
        if (br.ReadBits(1)) { // conformance_window_flag
            br.ReadUE(); br.ReadUE(); br.ReadUE(); br.ReadUE();
        }
        bitDepthLumaMinus8 = static_cast<uint8_t>(br.ReadUE());
        bitDepthChromaMinus8 = static_cast<uint8_t>(br.ReadUE());
    }

    outHvcc.clear();
    outHvcc.push_back(1); // configurationVersion
    outHvcc.push_back(static_cast<uint8_t>((generalProfileSpace << 6) | (generalTierFlag << 5) | (generalProfileIdc & 0x1F)));
    AppendUIntBE(outHvcc, generalProfileCompatFlags, 4);
    AppendUIntBE(outHvcc, generalConstraintFlags, 6);
    outHvcc.push_back(generalLevelIdc);
    outHvcc.push_back(0xF0); outHvcc.push_back(0x00); // min_spatial_segmentation_idc = 0
    outHvcc.push_back(0xFC); // parallelismType = 0
    outHvcc.push_back(static_cast<uint8_t>(0xFC | (chromaFormatIdc & 0x03)));
    outHvcc.push_back(static_cast<uint8_t>(0xF8 | (bitDepthLumaMinus8 & 0x07)));
    outHvcc.push_back(static_cast<uint8_t>(0xF8 | (bitDepthChromaMinus8 & 0x07)));
    outHvcc.push_back(0x00); outHvcc.push_back(0x00); // avgFrameRate = 0 (unspecified)
    outHvcc.push_back(0x0F); // constantFrameRate=0, numTemporalLayers=1, temporalIdNested=1, lengthSizeMinusOne=3 (4 bytes)
    outHvcc.push_back(3);    // numOfArrays (VPS, SPS, PPS)

    auto appendArray = [&](uint8_t naluType, const std::vector<std::pair<const uint8_t*, size_t>>& list) {
        outHvcc.push_back(static_cast<uint8_t>(0x80 | (naluType & 0x3F))); // array_completeness = 1
        outHvcc.push_back(static_cast<uint8_t>((list.size() >> 8) & 0xFF));
        outHvcc.push_back(static_cast<uint8_t>(list.size() & 0xFF));
        for (const auto& [p, l] : list) {
            outHvcc.push_back(static_cast<uint8_t>((l >> 8) & 0xFF));
            outHvcc.push_back(static_cast<uint8_t>(l & 0xFF));
            outHvcc.insert(outHvcc.end(), p, p + l);
        }
    };
    appendArray(32, vpsList);
    appendArray(33, spsList);
    appendArray(34, ppsList);
    return true;
}

std::vector<uint8_t> MkvMuxer::ConvertAnnexBToLengthPrefixed(
    const std::vector<std::pair<const uint8_t*, size_t>>& nalus,
    VideoCodecKind codec,
    bool stripParamSets) {
    std::vector<uint8_t> out;
    size_t est = 0;
    for (const auto& [p, l] : nalus) est += l + 4;
    out.reserve(est);

    for (const auto& [p, l] : nalus) {
        if (l == 0) continue;
        if (stripParamSets) {
            if (codec == VideoCodecKind::H264) {
                uint8_t nt = p[0] & 0x1F;
                if (nt == 7 || nt == 8 || nt == 9) continue; // SPS, PPS, AUD
            } else {
                uint8_t nt = (p[0] >> 1) & 0x3F;
                if (nt == 32 || nt == 33 || nt == 34 || nt == 35) continue; // VPS, SPS, PPS, AUD
            }
        }
        uint32_t len32 = static_cast<uint32_t>(l);
        out.push_back(static_cast<uint8_t>((len32 >> 24) & 0xFF));
        out.push_back(static_cast<uint8_t>((len32 >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((len32 >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(len32 & 0xFF));
        out.insert(out.end(), p, p + l);
    }
    return out;
}

// ============================================================
// Matroska Header Writing (EBML + Segment + SeekHead Void + Info + Tracks)
// ============================================================
bool MkvMuxer::WriteHeaderWithCodecPrivate(const std::vector<uint8_t>& codecPrivate) {
    // 1. EBML Header (0x1A45DFA3)
    std::vector<uint8_t> ebmlBody;
    AppendEbmlUInt(ebmlBody, 0x4286, 1);          // EBMLVersion
    AppendEbmlUInt(ebmlBody, 0x42F7, 1);          // EBMLReadVersion
    AppendEbmlUInt(ebmlBody, 0x42F2, 4);          // EBMLMaxIDLength
    AppendEbmlUInt(ebmlBody, 0x42F3, 8);          // EBMLMaxSizeLength
    AppendEbmlString(ebmlBody, 0x4282, "matroska");
    AppendEbmlUInt(ebmlBody, 0x4287, 4);          // DocTypeVersion
    AppendEbmlUInt(ebmlBody, 0x4285, 2);          // DocTypeReadVersion

    std::vector<uint8_t> ebmlHdr;
    AppendEbmlMaster(ebmlHdr, 0x1A45DFA3, ebmlBody);
    if (!WriteBytes(ebmlHdr.data(), ebmlHdr.size())) return false;

    // 2. Segment (0x18538067) with 8-byte UNKNOWN size (crash-safe!)
    uint8_t segId[4] = {0x18, 0x53, 0x80, 0x67};
    if (!WriteBytes(segId, 4)) return false;
    segmentSizePos_ = CurrentPos();
    if (!WriteBytes(kUnknownSize8, 8)) return false;
    segmentDataStart_ = CurrentPos();

    // 3. Reserve 128 bytes for SeekHead using an EBML Void (0xEC) element
    seekHeadPos_ = CurrentPos();
    {
        std::vector<uint8_t> voidEl;
        voidEl.push_back(0xEC); // Void ID
        // 128 total bytes = 1 byte ID + 2 byte size (0x4000 | 125) + 125 zero bytes
        uint64_t voidDataLen = static_cast<uint64_t>(seekHeadReserveBytes_ - 3);
        voidEl.push_back(static_cast<uint8_t>(0x40 | (voidDataLen >> 8)));
        voidEl.push_back(static_cast<uint8_t>(voidDataLen & 0xFF));
        voidEl.resize(static_cast<size_t>(seekHeadReserveBytes_), 0x00);
        if (!WriteBytes(voidEl.data(), voidEl.size())) return false;
    }

    // 4. Segment Info (0x1549A966)
    infoPos_ = CurrentPos();
    {
        std::vector<uint8_t> infoBody;
        AppendEbmlUInt(infoBody, 0x2AD7B1, 1000000); // TimestampScale = 1 ms
        AppendEbmlString(infoBody, 0x4D80, "AdrenoRecorder");
        AppendEbmlString(infoBody, 0x5741, "AdrenoRecorder ARM64");
        // Duration (0x4489) placeholder — remember relative offset of the 8-byte double
        size_t durRelOffset = infoBody.size() + 3; // 2-byte ID (0x4489) + 1-byte size (0x88)
        AppendEbmlFloat64(infoBody, 0x4489, 0.0);

        std::vector<uint8_t> infoElem;
        AppendElementID(infoElem, 0x1549A966);
        AppendVIntSize(infoElem, infoBody.size());
        size_t hdrLen = infoElem.size();
        infoElem.insert(infoElem.end(), infoBody.begin(), infoBody.end());

        durationValPos_ = infoPos_ + static_cast<int64_t>(hdrLen + durRelOffset);
        if (!WriteBytes(infoElem.data(), infoElem.size())) return false;
    }

    // 5. Tracks (0x1654AE6B)
    tracksPos_ = CurrentPos();
    {
        std::vector<uint8_t> tracksBody;

        // --- Video Track (Track 1) ---
        {
            std::vector<uint8_t> vTrack;
            AppendEbmlUInt(vTrack, 0xD7, 1);    // TrackNumber = 1
            AppendEbmlUInt(vTrack, 0x73C5, 1);  // TrackUID = 1
            AppendEbmlUInt(vTrack, 0x83, 1);    // TrackType = 1 (video)
            AppendEbmlUInt(vTrack, 0x9C, 0);    // FlagLacing = 0
            uint64_t defDurNs = (vcfg_.fpsNum > 0)
                ? (1000000000ULL * vcfg_.fpsDen) / vcfg_.fpsNum
                : 16666667ULL;
            AppendEbmlUInt(vTrack, 0x23E383, defDurNs); // DefaultDuration
            AppendEbmlString(vTrack, 0x86,
                             vcfg_.codec == VideoCodecKind::H264 ? "V_MPEG4/ISO/AVC" : "V_MPEGH/ISO/HEVC");
            if (!codecPrivate.empty()) {
                AppendEbmlBinary(vTrack, 0x63A2, codecPrivate.data(), codecPrivate.size());
            }

            // Video sub-element (0xE0)
            std::vector<uint8_t> videoSub;
            AppendEbmlUInt(videoSub, 0xB0, vcfg_.width);   // PixelWidth
            AppendEbmlUInt(videoSub, 0xBA, vcfg_.height);  // PixelHeight
            AppendEbmlUInt(videoSub, 0x54B0, vcfg_.width); // DisplayWidth
            AppendEbmlUInt(videoSub, 0x54BA, vcfg_.height);// DisplayHeight

            // Explicit BT.709 Colour sub-element (0x55B0) — prevents color washout everywhere!
            std::vector<uint8_t> colourSub;
            AppendEbmlUInt(colourSub, 0x55B1, 1);              // MatrixCoefficients = BT.709
            AppendEbmlUInt(colourSub, 0x55B2, vcfg_.bitDepth); // BitsPerChannel = 8 or 10
            AppendEbmlUInt(colourSub, 0x55B3, 1);              // ChromaSubsamplingHorz = 1 (4:2:0)
            AppendEbmlUInt(colourSub, 0x55B4, 1);              // ChromaSubsamplingVert = 1 (4:2:0)
            AppendEbmlUInt(colourSub, 0x55B9, 1);              // Range = 1 (Broadcast / Studio 16-235)
            AppendEbmlUInt(colourSub, 0x55BA, 1);              // TransferCharacteristics = BT.709
            AppendEbmlUInt(colourSub, 0x55BB, 1);              // Primaries = BT.709
            AppendEbmlMaster(videoSub, 0x55B0, colourSub);

            AppendEbmlMaster(vTrack, 0xE0, videoSub);
            AppendEbmlMaster(tracksBody, 0xAE, vTrack);
        }

        // --- Audio Track (Track 2, optional) ---
        if (acfg_.enabled) {
            std::vector<uint8_t> aTrack;
            AppendEbmlUInt(aTrack, 0xD7, 2);    // TrackNumber = 2
            AppendEbmlUInt(aTrack, 0x73C5, 2);  // TrackUID = 2
            AppendEbmlUInt(aTrack, 0x83, 2);    // TrackType = 2 (audio)
            AppendEbmlUInt(aTrack, 0x9C, 0);    // FlagLacing = 0
            AppendEbmlString(aTrack, 0x86, "A_AAC");
            if (!acfg_.audioSpecificConfig.empty()) {
                AppendEbmlBinary(aTrack, 0x63A2, acfg_.audioSpecificConfig.data(), acfg_.audioSpecificConfig.size());
            } else {
                // Fallback AAC-LC 48kHz stereo AudioSpecificConfig: 0x11 0x90
                uint8_t asc[2] = {0x11, 0x90};
                AppendEbmlBinary(aTrack, 0x63A2, asc, 2);
            }
            std::vector<uint8_t> audioSub;
            AppendEbmlFloat64(audioSub, 0xB5, static_cast<double>(acfg_.sampleRate)); // SamplingFrequency
            AppendEbmlUInt(audioSub, 0x9F, acfg_.channels);                         // Channels
            AppendEbmlUInt(audioSub, 0x6264, 16);                                   // BitDepth
            AppendEbmlMaster(aTrack, 0xE1, audioSub);
            AppendEbmlMaster(tracksBody, 0xAE, aTrack);
        }

        std::vector<uint8_t> tracksElem;
        AppendEbmlMaster(tracksElem, 0x1654AE6B, tracksBody);
        if (!WriteBytes(tracksElem.data(), tracksElem.size())) return false;
    }

    fflush(file_);
    headerWritten_ = true;
    return true;
}

bool MkvMuxer::BeginCluster(int64_t clusterPtsMs) {
    if (clusterOpen_) {
        if (!EndCurrentCluster()) return false;
    }
    if (clusterPtsMs < 0) clusterPtsMs = 0;

    int64_t clusterStart = CurrentPos();
    cues_.push_back({static_cast<uint64_t>(clusterPtsMs),
                     static_cast<uint64_t>(clusterStart - segmentDataStart_)});

    // Cluster ID (0x1F43B675) + 8-byte UNKNOWN size (crash-safe while recording!)
    uint8_t cid[4] = {0x1F, 0x43, 0xB6, 0x75};
    if (!WriteBytes(cid, 4)) return false;
    clusterSizePos_ = CurrentPos();
    if (!WriteBytes(kUnknownSize8, 8)) return false;
    clusterDataStart_ = CurrentPos();
    clusterTimestampMs_ = clusterPtsMs;
    clusterOpen_ = true;

    // Cluster Timestamp (0xE7)
    std::vector<uint8_t> tsEl;
    AppendEbmlUInt(tsEl, 0xE7, static_cast<uint64_t>(clusterTimestampMs_));
    return WriteBytes(tsEl.data(), tsEl.size());
}

bool MkvMuxer::EndCurrentCluster() {
    if (!clusterOpen_) return true;
    int64_t clusterEnd = CurrentPos();
    uint64_t dataSize = static_cast<uint64_t>(clusterEnd - clusterDataStart_);
    uint8_t sizeBytes[8];
    MakeVInt8(dataSize, sizeBytes);
    if (!PatchAt(clusterSizePos_, sizeBytes, 8)) return false;
    clusterOpen_ = false;

    // Periodic flush to OS cache so even a crash/power loss preserves all completed clusters
    ++clustersSinceFlush_;
    if (clustersSinceFlush_ >= 1) {
        fflush(file_);
        clustersSinceFlush_ = 0;
    }
    return true;
}

bool MkvMuxer::WriteSimpleBlock(uint8_t trackNum, int64_t ptsMs, const uint8_t* payload, size_t payloadSize, bool keyframe) {
    if (!clusterOpen_) {
        if (!BeginCluster(ptsMs)) return false;
    }
    int64_t relTs = ptsMs - clusterTimestampMs_;
    if (relTs > 32000 || relTs < -32000) {
        if (!BeginCluster(ptsMs)) return false;
        relTs = ptsMs - clusterTimestampMs_;
    }

    // SimpleBlock (0xA3):
    //   [trackNum VINT (1 byte: 0x80 | trackNum)]
    //   [int16 BE relative timestamp]
    //   [uint8 flags: 0x80 = keyframe]
    //   [frame payload]
    size_t blockSize = 4 + payloadSize;
    std::vector<uint8_t> hdr;
    hdr.reserve(16);
    hdr.push_back(0xA3);
    AppendVIntSize(hdr, blockSize);
    hdr.push_back(static_cast<uint8_t>(0x80 | (trackNum & 0x7F)));
    int16_t rel16 = static_cast<int16_t>(relTs);
    hdr.push_back(static_cast<uint8_t>((rel16 >> 8) & 0xFF));
    hdr.push_back(static_cast<uint8_t>(rel16 & 0xFF));
    hdr.push_back(keyframe ? 0x80 : 0x00);

    if (!WriteBytes(hdr.data(), hdr.size())) return false;
    if (!WriteBytes(payload, payloadSize)) return false;
    if (ptsMs > maxPtsMs_) maxPtsMs_ = ptsMs;
    return true;
}

bool MkvMuxer::WriteVideoFrame(const uint8_t* annexBData, size_t size, int64_t pts100ns, bool isKeyframe) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!file_ || finalized_ || !annexBData || size == 0) return false;
    int64_t ptsMs = static_cast<int64_t>(std::llround(static_cast<double>(pts100ns) / 10000.0));

    auto nalus = SplitAnnexBNalus(annexBData, size);
    if (nalus.empty()) return true;

    // Detect IDR keyframe from NALUs too (in case MFT CleanPoint wasn't set)
    bool hasIdr = isKeyframe;
    for (const auto& [p, l] : nalus) {
        if (vcfg_.codec == VideoCodecKind::H264) {
            if ((p[0] & 0x1F) == 5) hasIdr = true;
        } else {
            uint8_t nt = (p[0] >> 1) & 0x3F;
            if (nt == 19 || nt == 20 || nt == 21) hasIdr = true;
        }
    }

    if (!headerWritten_) {
        std::vector<uint8_t> codecPrivate;
        bool ok = (vcfg_.codec == VideoCodecKind::H264)
            ? BuildAvccFromNalus(nalus, codecPrivate)
            : BuildHvccFromNalus(nalus, codecPrivate);
        if (!ok) {
            // Wait until first keyframe carrying SPS/PPS (or VPS/SPS/PPS)
            return true;
        }
        basePtsMs_ = ptsMs;
        if (!WriteHeaderWithCodecPrivate(codecPrivate)) return false;
        if (!BeginCluster(0)) return false;

        // Flush any buffered initial audio packets aligned to basePtsMs_
        for (const auto& pa : pendingAudio_) {
            int64_t relA = std::max<int64_t>(0, pa.ptsMs - basePtsMs_);
            WriteSimpleBlock(2, relA, pa.data.data(), pa.data.size(), true);
        }
        pendingAudio_.clear();
    }

    int64_t normPts = std::max<int64_t>(0, ptsMs - basePtsMs_);

    // Start a fresh crash-safe cluster on every keyframe (after the first)
    if (hasIdr && clusterOpen_ && (normPts - clusterTimestampMs_) >= 500) {
        if (!BeginCluster(normPts)) return false;
    }

    // Convert Annex-B to 4-byte length-prefixed AVCC/HVCC payload (stripping inline parameter sets)
    auto payload = ConvertAnnexBToLengthPrefixed(nalus, vcfg_.codec, true);
    if (payload.empty()) return true;

    return WriteSimpleBlock(1, normPts, payload.data(), payload.size(), hasIdr);
}

bool MkvMuxer::WriteAudioFrame(const uint8_t* aacData, size_t size, int64_t ptsMs) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!file_ || finalized_ || !acfg_.enabled || !aacData || size == 0) return false;

    if (!headerWritten_) {
        // Buffer briefly until video frame 0 establishes CodecPrivate and basePtsMs_
        if (pendingAudio_.size() < 256) {
            pendingAudio_.push_back({std::vector<uint8_t>(aacData, aacData + size), ptsMs});
        }
        return true;
    }

    int64_t normPts = std::max<int64_t>(0, ptsMs - basePtsMs_);
    return WriteSimpleBlock(2, normPts, aacData, size, true);
}

bool MkvMuxer::Finalize() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!file_) return true;
    if (finalized_) return true;
    finalized_ = true;

    if (headerWritten_) {
        EndCurrentCluster();

        // Write Cues (0x1C53BB6B) for instant seeking
        int64_t cuesPos = CurrentPos();
        if (!cues_.empty()) {
            std::vector<uint8_t> cuesBody;
            for (const auto& c : cues_) {
                std::vector<uint8_t> trackPos;
                AppendEbmlUInt(trackPos, 0xF7, 1);               // CueTrack = 1 (Video)
                AppendEbmlUInt(trackPos, 0xF1, c.clusterRelPos); // CueClusterPosition

                std::vector<uint8_t> cuePoint;
                AppendEbmlUInt(cuePoint, 0xB3, c.timeMs);        // CueTime
                AppendEbmlMaster(cuePoint, 0xB7, trackPos);      // CueTrackPositions
                AppendEbmlMaster(cuesBody, 0xBB, cuePoint);      // CuePoint
            }
            std::vector<uint8_t> cuesElem;
            AppendEbmlMaster(cuesElem, 0x1C53BB6B, cuesBody);
            WriteBytes(cuesElem.data(), cuesElem.size());
        }

        // Patch Duration in Info
        double durMs = static_cast<double>(maxPtsMs_ + 17); // include last frame duration (~16.67ms)
        uint64_t durBits = 0;
        std::memcpy(&durBits, &durMs, sizeof(durBits));
        uint8_t durBE[8];
        for (int i = 7; i >= 0; --i) durBE[7 - i] = static_cast<uint8_t>((durBits >> (i * 8)) & 0xFF);
        PatchAt(durationValPos_, durBE, 8);

        // Build SeekHead (0x114D9B74) pointing to Info, Tracks, and Cues, and patch into reserved Void
        {
            auto makeSeekEntry = [](uint32_t targetId, uint64_t relPos) {
                std::vector<uint8_t> idBytes;
                AppendElementID(idBytes, targetId);
                std::vector<uint8_t> seekBody;
                AppendEbmlBinary(seekBody, 0x53AB, idBytes.data(), idBytes.size()); // SeekID
                AppendEbmlUInt(seekBody, 0x53AC, relPos);                           // SeekPosition
                std::vector<uint8_t> entry;
                AppendEbmlMaster(entry, 0x4DBB, seekBody);
                return entry;
            };
            std::vector<uint8_t> shBody;
            auto s1 = makeSeekEntry(0x1549A966, static_cast<uint64_t>(infoPos_ - segmentDataStart_));
            auto s2 = makeSeekEntry(0x1654AE6B, static_cast<uint64_t>(tracksPos_ - segmentDataStart_));
            auto s3 = makeSeekEntry(0x1C53BB6B, static_cast<uint64_t>(cuesPos - segmentDataStart_));
            shBody.insert(shBody.end(), s1.begin(), s1.end());
            shBody.insert(shBody.end(), s2.begin(), s2.end());
            shBody.insert(shBody.end(), s3.begin(), s3.end());

            std::vector<uint8_t> shElem;
            AppendEbmlMaster(shElem, 0x114D9B74, shBody);

            int64_t remaining = seekHeadReserveBytes_ - static_cast<int64_t>(shElem.size());
            if (remaining >= 2) {
                shElem.push_back(0xEC); // Trailing Void element to fill exact reserved region
                uint64_t vLen = static_cast<uint64_t>(remaining - 2);
                shElem.push_back(static_cast<uint8_t>(0x80 | vLen));
                shElem.resize(static_cast<size_t>(seekHeadReserveBytes_), 0x00);
                PatchAt(seekHeadPos_, shElem.data(), shElem.size());
            }
        }

        // Patch final Segment size
        int64_t segEnd = CurrentPos();
        uint64_t segSize = static_cast<uint64_t>(segEnd - segmentDataStart_);
        uint8_t segSizeBE[8];
        MakeVInt8(segSize, segSizeBE);
        PatchAt(segmentSizePos_, segSizeBE, 8);
    }

    fflush(file_);
    fclose(file_);
    file_ = nullptr;
    return true;
}

uint64_t MkvMuxer::GetBytesWritten() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return bytesWritten_;
}
