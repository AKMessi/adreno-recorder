#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wrl/client.h>

#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi1_6.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mferror.h>
#include <mftransform.h>
#include <strmif.h>
#include <propvarutil.h>

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <pdh.h>
#include <pdhmsg.h>

// Define CODECAPI GUIDs directly
#include <initguid.h>
#include <codecapi.h>

#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>
#include <iomanip>
#include <sstream>
#include <iostream>

using Microsoft::WRL::ComPtr;

static std::string HrStr(HRESULT hr) {
    char buf[64];
    snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return buf;
}

static std::string GuidToStr(const GUID& g) {
    wchar_t buf[64] = {};
    StringFromGUID2(g, buf, 64);
    std::string s;
    for (wchar_t* p = buf; *p; ++p) s.push_back(static_cast<char>(*p));
    return s;
}

static std::string WideToUtf8(const wchar_t* w) {
    if (!w) return "";
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return "";
    std::string out(len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
    return out;
}

static std::string SubtypeName(const GUID& g) {
    if (g == MFVideoFormat_NV12) return "NV12";
    if (g == MFVideoFormat_P010) return "P010";
    if (g == MFVideoFormat_P016) return "P016";
    if (g == MFVideoFormat_YUY2) return "YUY2";
    if (g == MFVideoFormat_UYVY) return "UYVY";
    if (g == MFVideoFormat_I420) return "I420";
    if (g == MFVideoFormat_IYUV) return "IYUV";
    if (g == MFVideoFormat_YV12) return "YV12";
    if (g == MFVideoFormat_ARGB32) return "ARGB32";
    if (g == MFVideoFormat_RGB32) return "RGB32";
    if (g == MFVideoFormat_RGB24) return "RGB24";
    if (g == MFVideoFormat_H264) return "H264";
    if (g == MFVideoFormat_HEVC) return "HEVC";
    if (g == MFVideoFormat_HEVC_ES) return "HEVC_ES";
    if (g == MFVideoFormat_AV1) return "AV1";
    if (g == MFVideoFormat_VP90) return "VP90";
    if (g == MFAudioFormat_AAC) return "AAC";
    if (g == MFAudioFormat_PCM) return "PCM";
    if (g == MFAudioFormat_Float) return "Float";
    if (g == MFAudioFormat_Opus) return "Opus";
    // Check FourCC pattern: XXXXXXXX-0000-0010-8000-00AA00389B71
    if (g.Data2 == 0x0000 && g.Data3 == 0x0010 &&
        g.Data4[0] == 0x80 && g.Data4[1] == 0x00 &&
        g.Data4[2] == 0x00 && g.Data4[3] == 0xAA &&
        g.Data4[4] == 0x00 && g.Data4[5] == 0x38 &&
        g.Data4[6] == 0x9B && g.Data4[7] == 0x71) {
        char fcc[5] = {
            static_cast<char>(g.Data1 & 0xFF),
            static_cast<char>((g.Data1 >> 8) & 0xFF),
            static_cast<char>((g.Data1 >> 16) & 0xFF),
            static_cast<char>((g.Data1 >> 24) & 0xFF),
            0
        };
        bool printable = true;
        for (int i = 0; i < 4; ++i) if (fcc[i] < 32 || fcc[i] > 126) printable = false;
        if (printable) return std::string("FOURCC(") + fcc + ")";
    }
    return GuidToStr(g);
}

static std::string VariantToStr(const VARIANT& v) {
    std::ostringstream os;
    switch (v.vt) {
        case VT_EMPTY: os << "<EMPTY>"; break;
        case VT_BOOL: os << (v.boolVal ? "TRUE" : "FALSE") << " (VT_BOOL)"; break;
        case VT_UI1: os << static_cast<unsigned>(v.bVal) << " (VT_UI1)"; break;
        case VT_I2: os << v.iVal << " (VT_I2)"; break;
        case VT_UI2: os << v.uiVal << " (VT_UI2)"; break;
        case VT_I4: os << v.lVal << " (VT_I4)"; break;
        case VT_UI4: os << v.ulVal << " (VT_UI4)"; break;
        case VT_INT: os << v.intVal << " (VT_INT)"; break;
        case VT_UINT: os << v.uintVal << " (VT_UINT)"; break;
        case VT_I8: os << v.llVal << " (VT_I8)"; break;
        case VT_UI8: os << v.ullVal << " (VT_UI8)"; break;
        case VT_R4: os << v.fltVal << " (VT_R4)"; break;
        case VT_R8: os << v.dblVal << " (VT_R8)"; break;
        default: os << "vt=" << v.vt; break;
    }
    return os.str();
}

static const char* MachineName(USHORT m) {
    switch (m) {
        case IMAGE_FILE_MACHINE_UNKNOWN: return "UNKNOWN/NATIVE";
        case IMAGE_FILE_MACHINE_I386: return "x86";
        case IMAGE_FILE_MACHINE_AMD64: return "x64";
        case IMAGE_FILE_MACHINE_ARM64: return "ARM64";
        default: return "OTHER";
    }
}

static void PrintRuntimeArch() {
    std::cout << "============================================================\n";
    std::cout << "0. PROCESS & HARDWARE ARCHITECTURE CHECK\n";
    std::cout << "============================================================\n";
#if defined(_M_ARM64)
    std::cout << "Compiled macro: _M_ARM64 = " << _M_ARM64 << "\n";
#elif defined(_M_X64)
    std::cout << "Compiled macro: _M_X64 (WRONG!)\n";
#endif
    USHORT procMachine = 0, nativeMachine = 0;
    if (IsWow64Process2(GetCurrentProcess(), &procMachine, &nativeMachine)) {
        std::cout << "IsWow64Process2: process=" << MachineName(procMachine)
                  << " (0x" << std::hex << procMachine << "), native="
                  << MachineName(nativeMachine) << " (0x" << nativeMachine << ")" << std::dec << "\n";
    }
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    std::cout << "NativeSystemInfo.wProcessorArchitecture = " << si.wProcessorArchitecture
              << " (12=ARM64), dwNumberOfProcessors = " << si.dwNumberOfProcessors << "\n";
}

struct CodecApiParam {
    const char* name;
    const GUID* guid;
};

static const CodecApiParam kCodecApiParams[] = {
    {"AVEncCommonRateControlMode", &CODECAPI_AVEncCommonRateControlMode},
    {"AVEncCommonQuality", &CODECAPI_AVEncCommonQuality},
    {"AVEncCommonQualityVsSpeed", &CODECAPI_AVEncCommonQualityVsSpeed},
    {"AVEncVideoEncodeQP", &CODECAPI_AVEncVideoEncodeQP},
    {"AVEncVideoMinQP", &CODECAPI_AVEncVideoMinQP},
    {"AVEncVideoMaxQP", &CODECAPI_AVEncVideoMaxQP},
    {"AVEncVideoEncodeFrameTypeQP", &CODECAPI_AVEncVideoEncodeFrameTypeQP},
    {"AVEncCommonMeanBitRate", &CODECAPI_AVEncCommonMeanBitRate},
    {"AVEncCommonMaxBitRate", &CODECAPI_AVEncCommonMaxBitRate},
    {"AVEncCommonBufferSize", &CODECAPI_AVEncCommonBufferSize},
    {"AVEncMPVGOPSize", &CODECAPI_AVEncMPVGOPSize},
    {"AVEncMPVDefaultBPictureCount", &CODECAPI_AVEncMPVDefaultBPictureCount},
    {"AVEncH264CABACEnable", &CODECAPI_AVEncH264CABACEnable},
    {"AVEncCommonLowLatency", &CODECAPI_AVEncCommonLowLatency},
    {"AVLowLatencyMode", &CODECAPI_AVLowLatencyMode},
    {"AVEncAdaptiveMode", &CODECAPI_AVEncAdaptiveMode},
    {"AVEncVideoForceKeyFrame", &CODECAPI_AVEncVideoForceKeyFrame},
    {"AVEncVideoContentType", &CODECAPI_AVEncVideoContentType},
    {"AVEncVideoTemporalLayerCount", &CODECAPI_AVEncVideoTemporalLayerCount},
    {"AVEncVideoMaxNumRefFrame", &CODECAPI_AVEncVideoMaxNumRefFrame},
    {"AVEncVideoNumGOPsPerIDR", &CODECAPI_AVEncVideoNumGOPsPerIDR},
    {"AVEncVideoLTRBufferControl", &CODECAPI_AVEncVideoLTRBufferControl},
    {"AVEncVideoGradualIntraRefresh", &CODECAPI_AVEncVideoGradualIntraRefresh},
    {"AVEncVideoROIEnabled", &CODECAPI_AVEncVideoROIEnabled},
    {"AVEncVideoMeanAbsoluteDifference", &CODECAPI_AVEncVideoMeanAbsoluteDifference},
    {"AVEncVideoUsage", &CODECAPI_AVEncVideoUsage},
    {"AVEncVideoOutputColorLighting", &CODECAPI_AVEncVideoOutputColorLighting},
    {"AVEncVideoOutputColorPrimaries", &CODECAPI_AVEncVideoOutputColorPrimaries},
    {"AVEncVideoOutputColorTransferFunction", &CODECAPI_AVEncVideoOutputColorTransferFunction},
    {"AVEncVideoOutputColorTransferMatrix", &CODECAPI_AVEncVideoOutputColorTransferMatrix},
    {"AVEncVideoOutputColorNominalRange", &CODECAPI_AVEncVideoOutputColorNominalRange},
    {"AVEncVideoInputColorPrimaries", &CODECAPI_AVEncVideoInputColorPrimaries},
    {"AVEncVideoInputColorTransferFunction", &CODECAPI_AVEncVideoInputColorTransferFunction},
    {"AVEncVideoInputColorTransferMatrix", &CODECAPI_AVEncVideoInputColorTransferMatrix},
    {"AVEncVideoInputColorNominalRange", &CODECAPI_AVEncVideoInputColorNominalRange},
};

static void ProbeCodecAPI(ICodecAPI* api, const char* stageLabel) {
    std::cout << "  --- ICodecAPI (" << stageLabel << ") ---\n";
    if (!api) {
        std::cout << "  (ICodecAPI not implemented)\n";
        return;
    }

    for (const auto& p : kCodecApiParams) {
        HRESULT hrSup = api->IsSupported(p.guid);
        if (hrSup != S_OK) {
            // Only print core requested ones if unsupported
            if (strstr(p.name, "RateControlMode") || strstr(p.name, "CommonQuality") ||
                strstr(p.name, "QP") || strstr(p.name, "BitRate") ||
                strstr(p.name, "GOPSize") || strstr(p.name, "BPicture") ||
                strstr(p.name, "CABAC") || strstr(p.name, "LowLatency") ||
                strstr(p.name, "MaxNumRefFrame") || strstr(p.name, "Adaptive")) {
                std::cout << "    [NO ] " << std::left << std::setw(38) << p.name
                          << " IsSupported=" << HrStr(hrSup) << "\n";
            }
            continue;
        }
        HRESULT hrMod = api->IsModifiable(p.guid);
        VARIANT vDef{}, vCur{}, vMin{}, vMax{}, vDelta{};
        VariantInit(&vDef); VariantInit(&vCur); VariantInit(&vMin); VariantInit(&vMax); VariantInit(&vDelta);
        HRESULT hrDef = api->GetDefaultValue(p.guid, &vDef);
        HRESULT hrCur = api->GetValue(p.guid, &vCur);
        HRESULT hrRng = api->GetParameterRange(p.guid, &vMin, &vMax, &vDelta);

        std::cout << "    [YES] " << std::left << std::setw(38) << p.name
                  << " mod=" << (hrMod == S_OK ? "Y" : "N");
        if (SUCCEEDED(hrDef)) std::cout << " def=" << VariantToStr(vDef);
        else std::cout << " def=ERR(" << HrStr(hrDef) << ")";
        if (SUCCEEDED(hrCur)) std::cout << " cur=" << VariantToStr(vCur);
        if (SUCCEEDED(hrRng)) {
            std::cout << " range=[" << VariantToStr(vMin) << " .. " << VariantToStr(vMax)
                      << ", step=" << VariantToStr(vDelta) << "]";
        } else {
            // Check GetParameterValues
            VARIANT* vals = nullptr;
            ULONG count = 0;
            if (SUCCEEDED(api->GetParameterValues(p.guid, &vals, &count)) && count > 0) {
                std::cout << " vals={";
                for (ULONG i = 0; i < count; ++i) {
                    if (i) std::cout << ", ";
                    std::cout << VariantToStr(vals[i]);
                    VariantClear(&vals[i]);
                }
                std::cout << "}";
                CoTaskMemFree(vals);
            } else {
                std::cout << " range=ERR(" << HrStr(hrRng) << ")";
            }
        }
        std::cout << "\n";
        VariantClear(&vDef); VariantClear(&vCur); VariantClear(&vMin); VariantClear(&vMax); VariantClear(&vDelta);
    }

    // Explicitly test each RateControlMode enum value
    std::cout << "  --- RateControlMode SetValue probe ---\n";
    const struct { UINT32 val; const char* name; } rcModes[] = {
        {eAVEncCommonRateControlMode_CBR, "CBR (0)"},
        {eAVEncCommonRateControlMode_PeakConstrainedVBR, "PeakConstrainedVBR (1)"},
        {eAVEncCommonRateControlMode_UnconstrainedVBR, "UnconstrainedVBR (2)"},
        {eAVEncCommonRateControlMode_Quality, "Quality (3)"},
        {eAVEncCommonRateControlMode_LowDelayVBR, "LowDelayVBR (4)"},
        {eAVEncCommonRateControlMode_GlobalVBR, "GlobalVBR (5)"},
        {eAVEncCommonRateControlMode_GlobalLowDelayVBR, "GlobalLowDelayVBR (6)"},
    };
    for (const auto& m : rcModes) {
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = m.val;
        HRESULT hrSet = api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
        VARIANT vRead{};
        VariantInit(&vRead);
        HRESULT hrGet = api->GetValue(&CODECAPI_AVEncCommonRateControlMode, &vRead);
        std::cout << "    RC " << std::left << std::setw(26) << m.name
                  << " Set=" << HrStr(hrSet)
                  << " Readback=" << (SUCCEEDED(hrGet) ? VariantToStr(vRead) : HrStr(hrGet)) << "\n";
        VariantClear(&vRead);
    }

    // Test key scalar SetValue probes
    std::cout << "  --- Key Knob SetValue probes ---\n";
    auto testUI4 = [&](const char* label, const GUID& guid, std::initializer_list<UINT32> values) {
        std::cout << "    " << std::left << std::setw(26) << label << ": ";
        for (UINT32 val : values) {
            VARIANT v{}; v.vt = VT_UI4; v.ulVal = val;
            HRESULT hr = api->SetValue(&guid, &v);
            VARIANT r{}; VariantInit(&r);
            HRESULT hrG = api->GetValue(&guid, &r);
            std::cout << val << "->" << (SUCCEEDED(hr) ? "OK" : HrStr(hr));
            if (SUCCEEDED(hr) && SUCCEEDED(hrG)) std::cout << "(got=" << r.ulVal << ")";
            std::cout << "  ";
            VariantClear(&r);
        }
        std::cout << "\n";
    };
    auto testUI8 = [&](const char* label, const GUID& guid, std::initializer_list<UINT64> values) {
        std::cout << "    " << std::left << std::setw(26) << label << ": ";
        for (UINT64 val : values) {
            VARIANT v{}; v.vt = VT_UI8; v.ullVal = val;
            HRESULT hr = api->SetValue(&guid, &v);
            VARIANT r{}; VariantInit(&r);
            HRESULT hrG = api->GetValue(&guid, &r);
            std::cout << val << "->" << (SUCCEEDED(hr) ? "OK" : HrStr(hr));
            if (SUCCEEDED(hr) && SUCCEEDED(hrG)) std::cout << "(got=" << r.ullVal << ")";
            std::cout << "  ";
            VariantClear(&r);
        }
        std::cout << "\n";
    };
    auto testBool = [&](const char* label, const GUID& guid) {
        std::cout << "    " << std::left << std::setw(26) << label << ": ";
        for (bool b : {true, false}) {
            VARIANT v{}; v.vt = VT_BOOL; v.boolVal = b ? VARIANT_TRUE : VARIANT_FALSE;
            HRESULT hr = api->SetValue(&guid, &v);
            VARIANT r{}; VariantInit(&r);
            HRESULT hrG = api->GetValue(&guid, &r);
            std::cout << (b ? "T" : "F") << "->" << (SUCCEEDED(hr) ? "OK" : HrStr(hr));
            if (SUCCEEDED(hr) && SUCCEEDED(hrG)) std::cout << "(got=" << (r.boolVal ? "T" : "F") << ")";
            std::cout << "  ";
            VariantClear(&r);
        }
        std::cout << "\n";
    };

    testUI4("CommonQuality", CODECAPI_AVEncCommonQuality, {50, 75, 85, 95, 100});
    testUI4("QualityVsSpeed", CODECAPI_AVEncCommonQualityVsSpeed, {0, 33, 50, 70, 100});
    testUI8("VideoEncodeQP (UI8)", CODECAPI_AVEncVideoEncodeQP, {16, 20, 24, 28});
    testUI4("VideoEncodeQP (UI4)", CODECAPI_AVEncVideoEncodeQP, {16, 20, 24, 28});
    testUI4("VideoMinQP", CODECAPI_AVEncVideoMinQP, {10, 16, 18});
    testUI4("VideoMaxQP", CODECAPI_AVEncVideoMaxQP, {30, 36, 42, 51});
    // FrameTypeQP packs I (bits 0..15), P (16..31), B (32..47) into UI64
    {
        UINT64 qpPack = (18ULL) | (20ULL << 16) | (22ULL << 32);
        testUI8("FrameTypeQP (18/20/22)", CODECAPI_AVEncVideoEncodeFrameTypeQP, {qpPack});
    }
    testUI4("GOPSize", CODECAPI_AVEncMPVGOPSize, {60, 120, 240});
    testUI4("DefaultBPictureCount", CODECAPI_AVEncMPVDefaultBPictureCount, {0, 1, 2, 3});
    testUI4("MeanBitRate", CODECAPI_AVEncCommonMeanBitRate, {12000000, 25000000, 40000000, 60000000});
    testUI4("MaxBitRate", CODECAPI_AVEncCommonMaxBitRate, {25000000, 50000000, 80000000});
    testBool("H264CABACEnable", CODECAPI_AVEncH264CABACEnable);
    testBool("CommonLowLatency", CODECAPI_AVEncCommonLowLatency);
    testBool("AVLowLatencyMode", CODECAPI_AVLowLatencyMode);
    testUI4("MaxNumRefFrame", CODECAPI_AVEncVideoMaxNumRefFrame, {1, 2, 4});
}

static void ProbeVideoEncoders(ID3D11Device* d3dDev, IMFDXGIDeviceManager* dxgiMgr) {
    std::cout << "\n============================================================\n";
    std::cout << "1. HARDWARE VIDEO ENCODER MFT ENUMERATION\n";
    std::cout << "============================================================\n";

    struct TargetCodec {
        const char* name;
        GUID subtype;
    };
    const TargetCodec codecs[] = {
        {"H.264", MFVideoFormat_H264},
        {"HEVC",  MFVideoFormat_HEVC},
        {"AV1",   MFVideoFormat_AV1},
        {"ALL_HW_ENCODERS", GUID_NULL},
    };

    for (const auto& c : codecs) {
        std::cout << "\n>>> Querying MFT_CATEGORY_VIDEO_ENCODER for [" << c.name << "] <<<\n";
        MFT_REGISTER_TYPE_INFO outInfo = {MFMediaType_Video, c.subtype};
        MFT_REGISTER_TYPE_INFO* pOut = (c.subtype == GUID_NULL) ? nullptr : &outInfo;

        IMFActivate** ppActivate = nullptr;
        UINT32 count = 0;
        UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, pOut, &ppActivate, &count);
        std::cout << "MFTEnumEx(HARDWARE|ASYNCMFT): hr=" << HrStr(hr) << ", count=" << count << "\n";

        if (count == 0) {
            // Also check sync hardware just in case
            hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                           nullptr, pOut, &ppActivate, &count);
            std::cout << "MFTEnumEx(HARDWARE only): hr=" << HrStr(hr) << ", count=" << count << "\n";
        }

        if (c.subtype == GUID_NULL) {
            // Just list summary for ALL_HW_ENCODERS
            for (UINT32 i = 0; i < count; ++i) {
                WCHAR* name = nullptr;
                UINT32 len = 0;
                ppActivate[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len);
                GUID clsid{};
                ppActivate[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid);
                UINT32 mftFlags = MFGetAttributeUINT32(ppActivate[i], MF_TRANSFORM_FLAGS_Attribute, 0);
                std::cout << "  [" << i << "] " << WideToUtf8(name) << "  CLSID=" << GuidToStr(clsid)
                          << "  flags=0x" << std::hex << mftFlags << std::dec << "\n";
                CoTaskMemFree(name);
                ppActivate[i]->Release();
            }
            CoTaskMemFree(ppActivate);
            continue;
        }

        for (UINT32 i = 0; i < count; ++i) {
            ComPtr<IMFActivate> act;
            act.Attach(ppActivate[i]);

            WCHAR* friendlyName = nullptr;
            UINT32 nameLen = 0;
            act->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendlyName, &nameLen);
            GUID clsid{};
            act->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid);
            UINT32 enumFlags = MFGetAttributeUINT32(act.Get(), MF_TRANSFORM_FLAGS_Attribute, 0);

            std::cout << "\n  [" << c.name << " #" << i << "] Name: " << WideToUtf8(friendlyName) << "\n";
            std::cout << "    CLSID: " << GuidToStr(clsid) << "\n";
            std::cout << "    Activate MF_TRANSFORM_FLAGS: 0x" << std::hex << enumFlags << std::dec << "\n";

            // Dump registered input/output types on IMFActivate
            auto dumpRegTypes = [&](const GUID& attrGuid, const char* label) {
                UINT8* blob = nullptr;
                UINT32 blobSize = 0;
                if (SUCCEEDED(act->GetAllocatedBlob(attrGuid, &blob, &blobSize)) && blobSize > 0) {
                    UINT32 n = blobSize / sizeof(MFT_REGISTER_TYPE_INFO);
                    auto* arr = reinterpret_cast<MFT_REGISTER_TYPE_INFO*>(blob);
                    std::cout << "    Activate " << label << " (" << n << "): ";
                    for (UINT32 k = 0; k < n; ++k) {
                        if (k) std::cout << ", ";
                        std::cout << SubtypeName(arr[k].guidSubtype);
                    }
                    std::cout << "\n";
                    CoTaskMemFree(blob);
                }
            };
            dumpRegTypes(MFT_INPUT_TYPES_Attributes, "InputTypes");
            dumpRegTypes(MFT_OUTPUT_TYPES_Attributes, "OutputTypes");

            ComPtr<IMFTransform> mft;
            HRESULT hrAct = act->ActivateObject(IID_PPV_ARGS(&mft));
            std::cout << "    ActivateObject: " << HrStr(hrAct) << "\n";
            CoTaskMemFree(friendlyName);
            if (FAILED(hrAct)) continue;

            ComPtr<IMFAttributes> attrs;
            if (SUCCEEDED(mft->GetAttributes(&attrs))) {
                UINT32 isAsync = MFGetAttributeUINT32(attrs.Get(), MF_TRANSFORM_ASYNC, 0);
                UINT32 d3d11Aware = MFGetAttributeUINT32(attrs.Get(), MF_SA_D3D11_AWARE, 0);
                UINT32 d3dAware = MFGetAttributeUINT32(attrs.Get(), MF_SA_D3D_AWARE, 0);
                UINT32 dynFmt = MFGetAttributeUINT32(attrs.Get(), MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, 0);
                UINT32 encMode = MFGetAttributeUINT32(attrs.Get(), MFT_ENCODER_SUPPORTS_CONFIG_EVENT, 0);
                std::cout << "    MF_TRANSFORM_ASYNC=" << isAsync
                          << "  MF_SA_D3D11_AWARE=" << d3d11Aware
                          << "  MF_SA_D3D_AWARE=" << d3dAware
                          << "  DYNAMIC_FMT=" << dynFmt
                          << "  CONFIG_EVENT=" << encMode << "\n";
                if (isAsync) {
                    HRESULT hrUnlock = attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                    std::cout << "    Set MF_TRANSFORM_ASYNC_UNLOCK=TRUE: " << HrStr(hrUnlock) << "\n";
                }
            }

            // Set D3D11 DXGI device manager
            if (dxgiMgr) {
                HRESULT hrD3D = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                    reinterpret_cast<ULONG_PTR>(dxgiMgr));
                std::cout << "    MFT_MESSAGE_SET_D3D_MANAGER: " << HrStr(hrD3D) << "\n";
            }

            // Test ICodecAPI modifiability BEFORE SetOutputType!
            {
                ComPtr<ICodecAPI> apiPre;
                if (SUCCEEDED(mft.As(&apiPre))) {
                    std::cout << "  --- PRE-SetOutputType ICodecAPI check ---\n";
                    auto checkPre = [&](const char* label, const GUID& g, VARIANT val) {
                        HRESULT hrM = apiPre->IsModifiable(&g);
                        HRESULT hrS = apiPre->SetValue(&g, &val);
                        VARIANT rd{}; VariantInit(&rd);
                        HRESULT hrG = apiPre->GetValue(&g, &rd);
                        std::cout << "    " << std::left << std::setw(26) << label
                                  << " mod=" << (hrM == S_OK ? "Y" : "N")
                                  << " set=" << HrStr(hrS)
                                  << " got=" << (SUCCEEDED(hrG) ? VariantToStr(rd) : HrStr(hrG)) << "\n";
                        VariantClear(&rd);
                    };
                    VARIANT v{};
                    v.vt = VT_UI4; v.ulVal = eAVEncCommonRateControlMode_Quality;
                    checkPre("RC=Quality(3)", CODECAPI_AVEncCommonRateControlMode, v);
                    v.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
                    checkPre("RC=UnconstrainedVBR(2)", CODECAPI_AVEncCommonRateControlMode, v);
                    v.ulVal = eAVEncCommonRateControlMode_PeakConstrainedVBR;
                    checkPre("RC=PeakConstrainedVBR(1)", CODECAPI_AVEncCommonRateControlMode, v);
                    v.ulVal = 100;
                    checkPre("QualityVsSpeed=100", CODECAPI_AVEncCommonQualityVsSpeed, v);
                    v.ulVal = 0;
                    checkPre("QualityVsSpeed=0", CODECAPI_AVEncCommonQualityVsSpeed, v);
                    v.ulVal = 120;
                    checkPre("GOPSize=120", CODECAPI_AVEncMPVGOPSize, v);
                    v.ulVal = 1;
                    checkPre("BFrames=1", CODECAPI_AVEncMPVDefaultBPictureCount, v);
                    v.ulVal = 2;
                    checkPre("BFrames=2", CODECAPI_AVEncMPVDefaultBPictureCount, v);
                    v.ulVal = 14;
                    checkPre("MinQP=14", CODECAPI_AVEncVideoMinQP, v);
                    v.ulVal = 36;
                    checkPre("MaxQP=36", CODECAPI_AVEncVideoMaxQP, v);
                    v.ulVal = 4;
                    checkPre("MaxNumRefFrame=4", CODECAPI_AVEncVideoMaxNumRefFrame, v);
                    v.ulVal = 35000000;
                    checkPre("MeanBitRate=35M", CODECAPI_AVEncCommonMeanBitRate, v);
                    v.ulVal = 60000000;
                    checkPre("MaxBitRate=60M", CODECAPI_AVEncCommonMaxBitRate, v);
                    v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
                    checkPre("CABAC=TRUE", CODECAPI_AVEncH264CABACEnable, v);
                    v.vt = VT_UI8; v.ullVal = 18;
                    checkPre("EncodeQP=18 (UI8)", CODECAPI_AVEncVideoEncodeQP, v);
                }
            }

            // Stream IDs
            DWORD inId = 0, outId = 0;
            HRESULT hrIds = mft->GetStreamIDs(1, &inId, 1, &outId);
            if (hrIds == E_NOTIMPL) { inId = 0; outId = 0; }
            std::cout << "    StreamIDs: in=" << inId << ", out=" << outId << " (hr=" << HrStr(hrIds) << ")\n";

            // Enumerate output available types
            std::cout << "    GetOutputAvailableType: ";
            for (DWORD t = 0; t < 32; ++t) {
                ComPtr<IMFMediaType> mt;
                HRESULT hrT = mft->GetOutputAvailableType(outId, t, &mt);
                if (FAILED(hrT)) break;
                GUID sub{};
                mt->GetGUID(MF_MT_SUBTYPE, &sub);
                if (t) std::cout << ", ";
                std::cout << SubtypeName(sub);
            }
            std::cout << "\n";

            // Test profiles & levels via SetOutputType (1920x1080 @ 60 fps)
            std::cout << "    Profile/Level SetOutputType probes (1920x1080 @ 60fps):\n";
            ComPtr<IMFMediaType> workingOutType;
            if (c.subtype == MFVideoFormat_H264) {
                struct PL { UINT32 prof; UINT32 lvl; const char* name; };
                PL tests[] = {
                    {eAVEncH264VProfile_Base, eAVEncH264VLevel4_2, "Baseline L4.2"},
                    {eAVEncH264VProfile_Main, eAVEncH264VLevel4_2, "Main L4.2"},
                    {eAVEncH264VProfile_High, eAVEncH264VLevel4_2, "High L4.2"},
                    {eAVEncH264VProfile_High, eAVEncH264VLevel5,   "High L5.0"},
                    {eAVEncH264VProfile_High, eAVEncH264VLevel5_1, "High L5.1"},
                    {eAVEncH264VProfile_High10, eAVEncH264VLevel4_2, "High10 L4.2"},
                };
                for (const auto& pl : tests) {
                    ComPtr<IMFMediaType> mt;
                    MFCreateMediaType(&mt);
                    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
                    MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
                    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, 60, 1);
                    mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                    mt->SetUINT32(MF_MT_AVG_BITRATE, 20000000);
                    mt->SetUINT32(MF_MT_MPEG2_PROFILE, pl.prof);
                    mt->SetUINT32(MF_MT_MPEG2_LEVEL, pl.lvl);
                    mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
                    mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                    mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
                    mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                    HRESULT hrO = mft->SetOutputType(outId, mt.Get(), 0);
                    std::cout << "      " << std::left << std::setw(18) << pl.name << ": " << HrStr(hrO) << "\n";
                    if (SUCCEEDED(hrO) && pl.prof == eAVEncH264VProfile_High && pl.lvl == eAVEncH264VLevel4_2) {
                        workingOutType = mt;
                    }
                }
            } else if (c.subtype == MFVideoFormat_HEVC) {
                struct PL { UINT32 prof; UINT32 lvl; const char* name; };
                PL tests[] = {
                    {eAVEncH265VProfile_Main_420_8, eAVEncH265VLevel4_1, "Main(8b) L4.1"},
                    {eAVEncH265VProfile_Main_420_8, eAVEncH265VLevel5,   "Main(8b) L5.0"},
                    {eAVEncH265VProfile_Main_420_8, eAVEncH265VLevel5_1, "Main(8b) L5.1"},
                    {eAVEncH265VProfile_Main_420_10, eAVEncH265VLevel4_1, "Main10(10b) L4.1"},
                    {eAVEncH265VProfile_Main_420_10, eAVEncH265VLevel5,   "Main10(10b) L5.0"},
                };
                for (const auto& pl : tests) {
                    ComPtr<IMFMediaType> mt;
                    MFCreateMediaType(&mt);
                    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_HEVC);
                    MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
                    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, 60, 1);
                    mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                    mt->SetUINT32(MF_MT_AVG_BITRATE, 15000000);
                    mt->SetUINT32(MF_MT_MPEG2_PROFILE, pl.prof);
                    mt->SetUINT32(MF_MT_MPEG2_LEVEL, pl.lvl);
                    mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
                    mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                    mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
                    mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                    HRESULT hrO = mft->SetOutputType(outId, mt.Get(), 0);
                    std::cout << "      " << std::left << std::setw(18) << pl.name << ": " << HrStr(hrO) << "\n";
                    if (SUCCEEDED(hrO) && pl.prof == eAVEncH265VProfile_Main_420_8 && !workingOutType) {
                        workingOutType = mt;
                    }
                }
            } else if (c.subtype == MFVideoFormat_AV1) {
                ComPtr<IMFMediaType> mt;
                MFCreateMediaType(&mt);
                mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_AV1);
                MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
                MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, 60, 1);
                mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                mt->SetUINT32(MF_MT_AVG_BITRATE, 15000000);
                HRESULT hrO = mft->SetOutputType(outId, mt.Get(), 0);
                std::cout << "      AV1 1080p60: " << HrStr(hrO) << "\n";
                if (SUCCEEDED(hrO)) workingOutType = mt;
            }

            if (workingOutType) {
                mft->SetOutputType(outId, workingOutType.Get(), 0);
            }

            // Check ICodecAPI modifiability AFTER SetOutputType, BEFORE SetInputType
            {
                ComPtr<ICodecAPI> apiMid;
                if (SUCCEEDED(mft.As(&apiMid))) {
                    std::cout << "  --- POST-SetOutputType / PRE-SetInputType ICodecAPI check ---\n";
                    auto checkMid = [&](const char* label, const GUID& g, VARIANT val) {
                        HRESULT hrM = apiMid->IsModifiable(&g);
                        HRESULT hrS = apiMid->SetValue(&g, &val);
                        VARIANT rd{}; VariantInit(&rd);
                        HRESULT hrG = apiMid->GetValue(&g, &rd);
                        std::cout << "    " << std::left << std::setw(26) << label
                                  << " mod=" << (hrM == S_OK ? "Y" : "N")
                                  << " set=" << HrStr(hrS)
                                  << " got=" << (SUCCEEDED(hrG) ? VariantToStr(rd) : HrStr(hrG)) << "\n";
                        VariantClear(&rd);
                    };
                    VARIANT v{};
                    v.vt = VT_UI4; v.ulVal = eAVEncCommonRateControlMode_Quality;
                    checkMid("RC=Quality(3)", CODECAPI_AVEncCommonRateControlMode, v);
                    v.ulVal = 100;
                    checkMid("QualityVsSpeed=100", CODECAPI_AVEncCommonQualityVsSpeed, v);
                    v.ulVal = 120;
                    checkMid("GOPSize=120", CODECAPI_AVEncMPVGOPSize, v);
                    v.ulVal = 1;
                    checkMid("BFrames=1", CODECAPI_AVEncMPVDefaultBPictureCount, v);
                    v.ulVal = 14;
                    checkMid("MinQP=14", CODECAPI_AVEncVideoMinQP, v);
                    v.ulVal = 36;
                    checkMid("MaxQP=36", CODECAPI_AVEncVideoMaxQP, v);
                    v.ulVal = 35000000;
                    checkMid("MeanBitRate=35M", CODECAPI_AVEncCommonMeanBitRate, v);
                }
            }

            // Enumerate input available types AFTER setting output type
            std::cout << "    GetInputAvailableType (after SetOutputType): ";
            for (DWORD t = 0; t < 32; ++t) {
                ComPtr<IMFMediaType> mt;
                HRESULT hrT = mft->GetInputAvailableType(inId, t, &mt);
                if (FAILED(hrT)) break;
                GUID sub{};
                mt->GetGUID(MF_MT_SUBTYPE, &sub);
                if (t) std::cout << ", ";
                std::cout << SubtypeName(sub);
            }
            std::cout << "\n";

            // Test setting input types explicitly (NV12, P010, ARGB32)
            std::cout << "    SetInputType explicit tests:\n";
            const GUID inTests[] = {MFVideoFormat_NV12, MFVideoFormat_P010, MFVideoFormat_ARGB32, MFVideoFormat_RGB32};
            ComPtr<IMFMediaType> nv12In;
            for (const GUID& ig : inTests) {
                ComPtr<IMFMediaType> mt;
                MFCreateMediaType(&mt);
                mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                mt->SetGUID(MF_MT_SUBTYPE, ig);
                MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
                MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, 60, 1);
                mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
                mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
                mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                HRESULT hrI = mft->SetInputType(inId, mt.Get(), MFT_SET_TYPE_TEST_ONLY);
                std::cout << "      " << std::left << std::setw(10) << SubtypeName(ig) << " (TEST_ONLY): " << HrStr(hrI) << "\n";
                if (ig == MFVideoFormat_NV12 && SUCCEEDED(hrI)) nv12In = mt;
            }
            if (nv12In) {
                HRESULT hrSetIn = mft->SetInputType(inId, nv12In.Get(), 0);
                std::cout << "      Applied NV12 input type: " << HrStr(hrSetIn) << "\n";
            }

            // Check input stream attributes (e.g. MF_SA_D3D11_BINDFLAGS, min buffers)
            ComPtr<IMFAttributes> inStreamAttrs;
            if (SUCCEEDED(mft->GetInputStreamAttributes(inId, &inStreamAttrs))) {
                UINT32 bindFlags = MFGetAttributeUINT32(inStreamAttrs.Get(), MF_SA_D3D11_BINDFLAGS, 0);
                UINT32 minBuf = MFGetAttributeUINT32(inStreamAttrs.Get(), MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT, 0);
                std::cout << "    InputStreamAttrs: MF_SA_D3D11_BINDFLAGS=0x" << std::hex << bindFlags << std::dec
                          << " minSamples=" << minBuf << "\n";
            }

            // Probe ICodecAPI
            ComPtr<ICodecAPI> codecApi;
            if (SUCCEEDED(mft.As(&codecApi))) {
                ProbeCodecAPI(codecApi.Get(), "after SetOutputType+SetInputType");
            } else {
                std::cout << "    QI(ICodecAPI) failed!\n";
            }

            // Shutdown MFT cleanly if IMFShutdown supported
            ComPtr<IMFShutdown> shut;
            if (SUCCEEDED(mft.As(&shut))) shut->Shutdown();
            act->ShutdownObject();
        }
        CoTaskMemFree(ppActivate);
    }
    (void)d3dDev;
}

static void ProbeD3D11VideoProcessor(ID3D11Device* dev) {
    std::cout << "\n============================================================\n";
    std::cout << "2. D3D11 VIDEO PROCESSOR CAPABILITIES (Adreno X1-45)\n";
    std::cout << "============================================================\n";
    ComPtr<ID3D11VideoDevice> vdev;
    HRESULT hr = dev->QueryInterface(IID_PPV_ARGS(&vdev));
    if (FAILED(hr)) {
        std::cout << "QI ID3D11VideoDevice failed: " << HrStr(hr) << "\n";
        return;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputFrameRate = {60, 1};
    desc.InputWidth = 1920;
    desc.InputHeight = 1200;
    desc.OutputFrameRate = {60, 1};
    desc.OutputWidth = 1920;
    desc.OutputHeight = 1080;
    desc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;

    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    hr = vdev->CreateVideoProcessorEnumerator(&desc, &vpEnum);
    std::cout << "CreateVideoProcessorEnumerator (1920x1200 -> 1920x1080): " << HrStr(hr) << "\n";
    if (FAILED(hr)) return;

    D3D11_VIDEO_PROCESSOR_CAPS caps{};
    vpEnum->GetVideoProcessorCaps(&caps);
    std::cout << "  DeviceCaps=0x" << std::hex << caps.DeviceCaps
              << " FeatureCaps=0x" << caps.FeatureCaps
              << " FilterCaps=0x" << caps.FilterCaps
              << " InputFormatCaps=0x" << caps.InputFormatCaps
              << " RateConversionCapsCount=" << std::dec << caps.RateConversionCapsCount
              << " MaxInputStreams=" << caps.MaxInputStreams << "\n";

    auto checkFmt = [&](DXGI_FORMAT fmt, const char* name) {
        UINT flags = 0;
        HRESULT hrF = vpEnum->CheckVideoProcessorFormat(fmt, &flags);
        std::cout << "  Format " << std::left << std::setw(22) << name
                  << ": hr=" << HrStr(hrF)
                  << " IN=" << ((flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) ? "Y" : "N")
                  << " OUT=" << ((flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) ? "Y" : "N") << "\n";
    };
    checkFmt(DXGI_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM");
    checkFmt(DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM");
    checkFmt(DXGI_FORMAT_NV12, "NV12");
    checkFmt(DXGI_FORMAT_P010, "P010");

    ComPtr<ID3D11VideoProcessorEnumerator1> vpEnum1;
    if (SUCCEEDED(vpEnum.As(&vpEnum1))) {
        auto checkConv = [&](const char* label, DXGI_FORMAT inFmt, DXGI_COLOR_SPACE_TYPE inCS,
                             DXGI_FORMAT outFmt, DXGI_COLOR_SPACE_TYPE outCS) {
            BOOL sup = FALSE;
            HRESULT hrC = vpEnum1->CheckVideoProcessorFormatConversion(inFmt, inCS, outFmt, outCS, &sup);
            std::cout << "  Conv " << std::left << std::setw(42) << label
                      << ": hr=" << HrStr(hrC) << " supported=" << (sup ? "YES" : "NO") << "\n";
        };
        checkConv("BGRA Full709 -> NV12 Studio709",
                  DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
                  DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        checkConv("BGRA Full709 -> NV12 Full709",
                  DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
                  DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709);
        checkConv("BGRA Full709 -> P010 Studio709",
                  DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
                  DXGI_FORMAT_P010, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    } else {
        std::cout << "  ID3D11VideoProcessorEnumerator1 not supported.\n";
    }
}

static void ProbeD3D12VideoEncoder() {
    std::cout << "\n============================================================\n";
    std::cout << "3. D3D12 VIDEO ENCODER CHECK (ID3D12VideoDevice3)\n";
    std::cout << "============================================================\n";
    ComPtr<ID3D12Device> dev12;
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev12));
    std::cout << "D3D12CreateDevice: " << HrStr(hr) << "\n";
    if (FAILED(hr)) return;

    ComPtr<ID3D12VideoDevice3> vdev3;
    hr = dev12.As(&vdev3);
    std::cout << "QI ID3D12VideoDevice3: " << HrStr(hr) << "\n";
    if (FAILED(hr)) return;

    const struct { D3D12_VIDEO_ENCODER_CODEC codec; const char* name; } codecs[] = {
        {D3D12_VIDEO_ENCODER_CODEC_H264, "H264"},
        {D3D12_VIDEO_ENCODER_CODEC_HEVC, "HEVC"},
    };
    for (const auto& c : codecs) {
        D3D12_FEATURE_DATA_VIDEO_ENCODER_CODEC data{};
        data.NodeIndex = 0;
        data.Codec = c.codec;
        HRESULT hrC = vdev3->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_CODEC, &data, sizeof(data));
        std::cout << "  D3D12 Codec " << c.name << ": hr=" << HrStr(hrC)
                  << " IsSupported=" << (data.IsSupported ? "YES" : "NO") << "\n";
        if (!data.IsSupported) continue;

        // Check input formats
        const struct { DXGI_FORMAT fmt; const char* name; } fmts[] = {
            {DXGI_FORMAT_NV12, "NV12"},
            {DXGI_FORMAT_P010, "P010"},
            {DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA"},
        };
        for (const auto& f : fmts) {
            D3D12_FEATURE_DATA_VIDEO_ENCODER_INPUT_FORMAT inf{};
            inf.NodeIndex = 0;
            inf.Codec = c.codec;
            D3D12_VIDEO_ENCODER_PROFILE_H264 h264Prof = D3D12_VIDEO_ENCODER_PROFILE_H264_HIGH;
            D3D12_VIDEO_ENCODER_PROFILE_HEVC hevcProf = D3D12_VIDEO_ENCODER_PROFILE_HEVC_MAIN;
            if (c.codec == D3D12_VIDEO_ENCODER_CODEC_H264) {
                inf.Profile.DataSize = sizeof(h264Prof);
                inf.Profile.pH264Profile = &h264Prof;
            } else {
                inf.Profile.DataSize = sizeof(hevcProf);
                inf.Profile.pHEVCProfile = &hevcProf;
            }
            inf.Format = f.fmt;
            HRESULT hrF = vdev3->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_INPUT_FORMAT, &inf, sizeof(inf));
            std::cout << "    InputFmt " << f.name << ": hr=" << HrStr(hrF)
                      << " sup=" << (inf.IsSupported ? "YES" : "NO") << "\n";
        }

        // Check rate control modes
        const struct { D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE mode; const char* name; } rcs[] = {
            {D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_CQP, "CQP"},
            {D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_CBR, "CBR"},
            {D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_VBR, "VBR"},
            {D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_QVBR, "QVBR"},
            {D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_ABSOLUTE_QP_MAP, "ABS_QP_MAP"},
        };
        for (const auto& rc : rcs) {
            D3D12_FEATURE_DATA_VIDEO_ENCODER_RATE_CONTROL_MODE rcd{};
            rcd.NodeIndex = 0;
            rcd.Codec = c.codec;
            rcd.RateControlMode = rc.mode;
            HRESULT hrR = vdev3->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_RATE_CONTROL_MODE, &rcd, sizeof(rcd));
            std::cout << "    RCMode " << std::left << std::setw(12) << rc.name
                      << ": hr=" << HrStr(hrR) << " sup=" << (rcd.IsSupported ? "YES" : "NO") << "\n";
        }

        // Check codec config support
        D3D12_FEATURE_DATA_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT cfg{};
        cfg.NodeIndex = 0;
        cfg.Codec = c.codec;
        D3D12_VIDEO_ENCODER_PROFILE_H264 h264Prof = D3D12_VIDEO_ENCODER_PROFILE_H264_HIGH;
        D3D12_VIDEO_ENCODER_PROFILE_HEVC hevcProf = D3D12_VIDEO_ENCODER_PROFILE_HEVC_MAIN;
        D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_H264 h264Sup{};
        D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC hevcSup{};
        if (c.codec == D3D12_VIDEO_ENCODER_CODEC_H264) {
            cfg.Profile.DataSize = sizeof(h264Prof);
            cfg.Profile.pH264Profile = &h264Prof;
            cfg.CodecSupportLimits.DataSize = sizeof(h264Sup);
            cfg.CodecSupportLimits.pH264Support = &h264Sup;
        } else {
            cfg.Profile.DataSize = sizeof(hevcProf);
            cfg.Profile.pHEVCProfile = &hevcProf;
            cfg.CodecSupportLimits.DataSize = sizeof(hevcSup);
            cfg.CodecSupportLimits.pHEVCSupport = &hevcSup;
        }
        HRESULT hrCfg = vdev3->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT, &cfg, sizeof(cfg));
        std::cout << "    CodecConfigSupport: hr=" << HrStr(hrCfg) << " IsSupported=" << (cfg.IsSupported ? "YES" : "NO");
        if (SUCCEEDED(hrCfg) && cfg.IsSupported) {
            if (c.codec == D3D12_VIDEO_ENCODER_CODEC_H264) {
                std::cout << " H264Flags=0x" << std::hex << h264Sup.SupportFlags << std::dec;
            } else {
                std::cout << " HEVCFlags=0x" << std::hex << hevcSup.SupportFlags << std::dec;
            }
        }
        std::cout << "\n";
    }
}

static void ProbeAudioAndDisplays() {
    std::cout << "\n============================================================\n";
    std::cout << "4. WASAPI AUDIO & MF AAC ENCODER + PDH GPU COUNTERS\n";
    std::cout << "============================================================\n";

    ComPtr<IMMDeviceEnumerator> enumDev;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumDev)))) {
        ComPtr<IMMDevice> defDev;
        if (SUCCEEDED(enumDev->GetDefaultAudioEndpoint(eRender, eConsole, &defDev))) {
            ComPtr<IPropertyStore> props;
            if (SUCCEEDED(defDev->OpenPropertyStore(STGM_READ, &props))) {
                PROPVARIANT pv; PropVariantInit(&pv);
                if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
                    std::cout << "Default Render Device: " << WideToUtf8(pv.pwszVal) << "\n";
                }
                PropVariantClear(&pv);
            }
            ComPtr<IAudioClient> ac;
            if (SUCCEEDED(defDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac.GetAddressOf())))) {
                WAVEFORMATEX* wf = nullptr;
                if (SUCCEEDED(ac->GetMixFormat(&wf))) {
                    std::cout << "WASAPI MixFormat: tag=0x" << std::hex << wf->wFormatTag << std::dec
                              << " ch=" << wf->nChannels << " sr=" << wf->nSamplesPerSec
                              << " bps=" << wf->wBitsPerSample << "\n";
                    CoTaskMemFree(wf);
                }
            }
        }
    }

    // Check MF AAC encoder
    MFT_REGISTER_TYPE_INFO aacOut = {MFMediaType_Audio, MFAudioFormat_AAC};
    IMFActivate** ppAct = nullptr;
    UINT32 aCount = 0;
    if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_ALL, nullptr, &aacOut, &ppAct, &aCount))) {
        std::cout << "MF AAC Encoders (" << aCount << "):\n";
        for (UINT32 i = 0; i < aCount; ++i) {
            WCHAR* n = nullptr; UINT32 l = 0;
            ppAct[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &n, &l);
            std::cout << "  [" << i << "] " << WideToUtf8(n) << "\n";
            CoTaskMemFree(n);
            ppAct[i]->Release();
        }
        CoTaskMemFree(ppAct);
    }

    // Check PDH GPU Engine instances
    DWORD counterListSize = 0, instanceListSize = 0;
    PdhEnumObjectItemsW(nullptr, nullptr, L"GPU Engine", nullptr, &counterListSize, nullptr, &instanceListSize, PERF_DETAIL_WIZARD, 0);
    if (instanceListSize > 0) {
        std::vector<wchar_t> counters(counterListSize);
        std::vector<wchar_t> instances(instanceListSize);
        if (PdhEnumObjectItemsW(nullptr, nullptr, L"GPU Engine", counters.data(), &counterListSize,
                                instances.data(), &instanceListSize, PERF_DETAIL_WIZARD, 0) == ERROR_SUCCESS) {
            std::cout << "PDH GPU Engine unique engtypes: ";
            std::vector<std::string> seen;
            for (const wchar_t* p = instances.data(); *p; p += wcslen(p) + 1) {
                std::string s = WideToUtf8(p);
                auto pos = s.find("engtype_");
                if (pos != std::string::npos) {
                    std::string et = s.substr(pos);
                    bool found = false;
                    for (auto& x : seen) if (x == et) found = true;
                    if (!found) seen.push_back(et);
                }
            }
            for (size_t i = 0; i < seen.size(); ++i) {
                if (i) std::cout << ", ";
                std::cout << seen[i];
            }
            std::cout << "\n";
        }
    }
}

int main() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        std::cerr << "CoInitializeEx failed: " << HrStr(hr) << "\n";
        return 1;
    }
    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        std::cerr << "MFStartup failed: " << HrStr(hr) << "\n";
        return 1;
    }

    PrintRuntimeArch();

    // Create D3D11 device + DXGI Device Manager on default adapter
    ComPtr<IDXGIFactory6> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    if (factory && SUCCEEDED(factory->EnumAdapters1(0, &adapter))) {
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);
        std::cout << "DXGI Adapter[0]: " << WideToUtf8(ad.Description)
                  << " VendorId=0x" << std::hex << ad.VendorId
                  << " DeviceId=0x" << ad.DeviceId << std::dec
                  << " DedicatedVRAM=" << (ad.DedicatedVideoMemory / (1024 * 1024)) << "MB"
                  << " SharedSysMem=" << (ad.SharedSystemMemory / (1024 * 1024)) << "MB\n";
    }

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL flOut{};
    ComPtr<ID3D11Device> d3dDev;
    ComPtr<ID3D11DeviceContext> d3dCtx;
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                           nullptr, 0, D3D11_SDK_VERSION, &d3dDev, &flOut, &d3dCtx);
    std::cout << "D3D11CreateDevice (BGRA|VIDEO): " << HrStr(hr)
              << " FeatureLevel=0x" << std::hex << flOut << std::dec << "\n";

    ComPtr<ID3D10Multithread> mt;
    if (d3dDev && SUCCEEDED(d3dDev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    UINT resetToken = 0;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    if (d3dDev && SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken, &dxgiMgr))) {
        dxgiMgr->ResetDevice(d3dDev.Get(), resetToken);
    }

    ProbeVideoEncoders(d3dDev.Get(), dxgiMgr.Get());
    if (d3dDev) ProbeD3D11VideoProcessor(d3dDev.Get());
    ProbeD3D12VideoEncoder();
    ProbeAudioAndDisplays();

    MFShutdown();
    CoUninitialize();
    return 0;
}
