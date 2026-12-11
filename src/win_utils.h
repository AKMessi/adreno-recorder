#pragma once

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <string>

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

inline std::string HrToHex(HRESULT hr) {
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return buf;
}

inline uint64_t GetFreeDiskBytes(const std::wstring& folderPath) {
    ULARGE_INTEGER freeBytesAvail{};
    if (!GetDiskFreeSpaceExW(folderPath.c_str(), &freeBytesAvail, nullptr, nullptr)) {
        return UINT64_MAX; // Unknown
    }
    return freeBytesAvail.QuadPart;
}

inline double BytesToGB(uint64_t bytes) {
    return static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
}

inline std::wstring MakeRecordingFilePath(const std::wstring& folder, const std::wstring& presetTag,
                                          const wchar_t* ext = L".mkv") {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t fname[128];
    swprintf_s(fname, L"AdrenoRec_%04u-%02u-%02u_%02u-%02u-%02u_%s%s",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
               presetTag.c_str(), (ext && ext[0]) ? ext : L".mkv");
    std::wstring out = folder;
    if (!out.empty() && out.back() != L'\\' && out.back() != L'/') out.push_back(L'\\');
    out += fname;
    return out;
}

inline bool VerifyNativeArm64Process(std::string& outDetail) {
#if !defined(_M_ARM64)
    outDetail = "Binary was NOT compiled for native ARM64!";
    return false;
#else
    USHORT procMachine = 0, nativeMachine = 0;
    if (IsWow64Process2(GetCurrentProcess(), &procMachine, &nativeMachine)) {
        if (procMachine != IMAGE_FILE_MACHINE_UNKNOWN || nativeMachine != IMAGE_FILE_MACHINE_ARM64) {
            char buf[128];
            snprintf(buf, sizeof(buf), "Process running emulated (proc=0x%X, native=0x%X)", procMachine, nativeMachine);
            outDetail = buf;
            return false;
        }
    }
    outDetail = "Native ARM64 (AA64)";
    return true;
#endif
}

// Lightweight HKCU\Software\AdrenoRecorder preference persistence (zero config files cluttering disk)
inline void SaveRegString(const wchar_t* valueName, const std::wstring& val) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\AdrenoRecorder", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, valueName, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()),
                       static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hKey);
    }
}

inline std::wstring LoadRegString(const wchar_t* valueName) {
    HKEY hKey = nullptr;
    std::wstring out;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\AdrenoRecorder", 0, KEY_QUERY_VALUE, &hKey) == ERROR_SUCCESS) {
        DWORD type = 0, cb = 0;
        if (RegQueryValueExW(hKey, valueName, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS && type == REG_SZ && cb >= 2) {
            out.resize(cb / sizeof(wchar_t));
            if (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<BYTE*>(out.data()), &cb) == ERROR_SUCCESS) {
                while (!out.empty() && out.back() == L'\0') out.pop_back();
            } else {
                out.clear();
            }
        }
        RegCloseKey(hKey);
    }
    return out;
}

inline void SaveRegDword(const wchar_t* valueName, DWORD val) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\AdrenoRecorder", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, valueName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(hKey);
    }
}

inline bool LoadRegDword(const wchar_t* valueName, DWORD& outVal) {
    HKEY hKey = nullptr;
    bool ok = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\AdrenoRecorder", 0, KEY_QUERY_VALUE, &hKey) == ERROR_SUCCESS) {
        DWORD type = 0, cb = sizeof(DWORD), val = 0;
        if (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<BYTE*>(&val), &cb) == ERROR_SUCCESS && type == REG_DWORD) {
            outVal = val;
            ok = true;
        }
        RegCloseKey(hKey);
    }
    return ok;
}
