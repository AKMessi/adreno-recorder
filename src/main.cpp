#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <wrl/client.h>

#include <mfapi.h>
#include <winrt/base.h>

#include "presets.h"
#include "recorder_engine.h"
#include "screen_capture.h"
#include "win_utils.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

// Dark theme palette
constexpr COLORREF kColBg        = RGB(18, 20, 24);
constexpr COLORREF kColCard      = RGB(26, 30, 38);
constexpr COLORREF kColCardBorder= RGB(45, 52, 66);
constexpr COLORREF kColInputBg   = RGB(32, 37, 47);
constexpr COLORREF kColText      = RGB(234, 240, 248);
constexpr COLORREF kColMuted     = RGB(144, 156, 174);
constexpr COLORREF kColAccent    = RGB(59, 130, 246);
constexpr COLORREF kColAccentHov = RGB(79, 148, 255);
constexpr COLORREF kColRec       = RGB(220, 38, 38);
constexpr COLORREF kColRecHov    = RGB(239, 68, 68);
constexpr COLORREF kColGreen     = RGB(34, 197, 94);
constexpr COLORREF kColWarnBg    = RGB(74, 44, 12);
constexpr COLORREF kColWarnText  = RGB(251, 191, 36);
constexpr COLORREF kColBtnBg     = RGB(42, 48, 60);
constexpr COLORREF kColBtnHov    = RGB(54, 62, 78);

constexpr int kIdPresetCombo   = 1001;
constexpr int kIdSourceCombo   = 1002;
constexpr int kIdRefreshBtn    = 1003;
constexpr int kIdAudioCheck    = 1004;
constexpr int kIdFolderEdit    = 1005;
constexpr int kIdBrowseBtn     = 1006;
constexpr int kIdOpenFolderBtn = 1007;
constexpr int kIdRecordBtn     = 1008;
constexpr int kIdPresetDesc    = 1009;
constexpr int kIdDiskStatus    = 1010;
constexpr int kIdHwBanner      = 1011;
constexpr int kIdResCombo      = 1012;
constexpr int kIdSgsrCheck     = 1013;
constexpr int kIdFormatCombo   = 1014;
constexpr int kIdDisplayCaps   = 1015;

constexpr int kHotkeyToggleRec = 1;
constexpr UINT_PTR kTimerStats = 1;
constexpr UINT_PTR kTimerDisk  = 2;

struct AppState {
    HWND hwnd = nullptr;
    HWND cbPreset = nullptr;
    HWND lblPresetDesc = nullptr;
    HWND cbRes = nullptr;
    HWND lblDisplayCaps = nullptr;
    HWND chkSgsr = nullptr;
    HWND cbSource = nullptr;
    HWND btnRefresh = nullptr;
    HWND chkAudio = nullptr;
    HWND cbFormat = nullptr;
    HWND edtFolder = nullptr;
    HWND btnBrowse = nullptr;
    HWND btnOpenFolder = nullptr;
    HWND lblDisk = nullptr;
    HWND lblHw = nullptr;
    HWND btnRecord = nullptr;

    HFONT fontUi = nullptr;
    HFONT fontBold = nullptr;
    HFONT fontSmall = nullptr;
    HFONT fontMono = nullptr;
    HFONT fontTitle = nullptr;

    HBRUSH brBg = nullptr;
    HBRUSH brCard = nullptr;
    HBRUSH brInput = nullptr;
    HBRUSH brWarn = nullptr;

    UINT dpi = 96;
    int S(int px) const { return MulDiv(px, static_cast<int>(dpi), 96); }

    std::vector<CaptureSource> sources;
    std::vector<OutputPresetOption> outputPresets;
    std::wstring outputFolder;
    bool lowDiskSpace = false;
    double freeDiskGB = 0.0;
    bool hotkeyRegistered = false;

    RecorderEngine engine;
    std::string hwProbeSummary;
    std::string lastUiError;
    RECT statusCardRect{};
};

AppState* g_app = nullptr;

std::wstring GetDefaultOutputFolder() {
    PWSTR videosPath = nullptr;
    std::wstring base;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videosPath)) && videosPath) {
        base = videosPath;
        CoTaskMemFree(videosPath);
    } else {
        wchar_t buf[MAX_PATH] = {};
        GetCurrentDirectoryW(MAX_PATH, buf);
        base = buf;
    }
    if (!base.empty() && base.back() != L'\\') base.push_back(L'\\');
    base += L"AdrenoRecorder";
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    return base;
}

void UpdateDiskWarning(AppState* app) {
    uint64_t freeB = GetFreeDiskBytes(app->outputFolder);
    if (freeB == UINT64_MAX) {
        app->lowDiskSpace = false;
        app->freeDiskGB = 0.0;
        SetWindowTextW(app->lblDisk, L"Free space: unavailable");
    } else {
        app->freeDiskGB = BytesToGB(freeB);
        app->lowDiskSpace = (app->freeDiskGB < 15.0);
        wchar_t buf[160];
        if (app->lowDiskSpace) {
            swprintf_s(buf, L"WARNING: Low disk space (%.1f GB free — < 15 GB recommended!)", app->freeDiskGB);
        } else {
            swprintf_s(buf, L"Free disk space: %.1f GB available", app->freeDiskGB);
        }
        SetWindowTextW(app->lblDisk, buf);
    }
    InvalidateRect(app->lblDisk, nullptr, TRUE);
}

void UpdatePresetDescription(AppState* app) {
    int sel = static_cast<int>(SendMessageW(app->cbPreset, CB_GETCURSEL, 0, 0));
    PresetId pid = (sel == 1) ? PresetId::Hevc : PresetId::Ultra;
    auto cfg = GetPresetConfig(pid);
    SetWindowTextW(app->lblPresetDesc, cfg.shortDesc.c_str());
}

void UpdateResolutionComboLabels(AppState* app, int forceMode = -1, uint32_t forceFps = 0) {
    if (!app->cbRes) return;

    OutputResolutionMode desiredMode = OutputResolutionMode::NativePanel;
    uint32_t desiredFps = 60;
    if (forceMode >= 0) {
        desiredMode = static_cast<OutputResolutionMode>(forceMode);
        desiredFps = (forceFps == 30) ? 30u : 60u;
    } else {
        int curSel = static_cast<int>(SendMessageW(app->cbRes, CB_GETCURSEL, 0, 0));
        if (curSel >= 0 && curSel < static_cast<int>(app->outputPresets.size())) {
            desiredMode = app->outputPresets[curSel].mode;
            desiredFps = app->outputPresets[curSel].fps;
        }
    }

    DisplayCaps caps{};
    uint32_t srcW = 1920, srcH = 1200;
    int srcIdx = static_cast<int>(SendMessageW(app->cbSource, CB_GETCURSEL, 0, 0));
    if (srcIdx >= 0 && srcIdx < static_cast<int>(app->sources.size())) {
        const auto& s = app->sources[srcIdx];
        caps = s.displayCaps;
        if (caps.nativeWidth == 0 && s.nativeWidth > 0) { caps.nativeWidth = s.nativeWidth; caps.nativeHeight = s.nativeHeight; }
        if (s.width > 0 && s.height > 0) { srcW = s.width; srcH = s.height; }
    }

    app->outputPresets = BuildAvailableOutputPresets(caps, srcW, srcH);

    SendMessageW(app->cbRes, CB_RESETCONTENT, 0, 0);
    int selectIdx = -1;
    int fallbackFpsIdx = 0;
    for (int i = 0; i < static_cast<int>(app->outputPresets.size()); ++i) {
        const auto& opt = app->outputPresets[i];
        SendMessageW(app->cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(opt.label.c_str()));
        if (opt.mode == desiredMode && opt.fps == desiredFps) {
            selectIdx = i;
        }
        if (opt.mode == OutputResolutionMode::NativePanel && opt.fps == desiredFps) {
            fallbackFpsIdx = i;
        }
    }
    if (selectIdx < 0) selectIdx = fallbackFpsIdx;
    if (!app->outputPresets.empty()) {
        SendMessageW(app->cbRes, CB_SETCURSEL, selectIdx, 0);
    }
    if (app->lblDisplayCaps) {
        std::wstring summary = FormatDisplayCapsSummary(caps);
        SetWindowTextW(app->lblDisplayCaps, summary.c_str());
    }
}

void PopulateSources(AppState* app, bool preserveSelection) {
    std::wstring prevLabel;
    if (preserveSelection) {
        int cur = static_cast<int>(SendMessageW(app->cbSource, CB_GETCURSEL, 0, 0));
        if (cur >= 0 && cur < static_cast<int>(app->sources.size())) {
            prevLabel = app->sources[cur].label;
        }
    }

    app->sources = EnumerateCaptureSources(app->hwnd);
    SendMessageW(app->cbSource, CB_RESETCONTENT, 0, 0);
    int selectIdx = 0;
    for (int i = 0; i < static_cast<int>(app->sources.size()); ++i) {
        SendMessageW(app->cbSource, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(app->sources[i].label.c_str()));
        if (!prevLabel.empty() && app->sources[i].label == prevLabel) {
            selectIdx = i;
        }
    }
    if (!app->sources.empty()) {
        SendMessageW(app->cbSource, CB_SETCURSEL, selectIdx, 0);
    }
    UpdateResolutionComboLabels(app);
}

void SetControlsEnabled(AppState* app, bool enabled) {
    EnableWindow(app->cbPreset, enabled);
    EnableWindow(app->cbRes, enabled);
    EnableWindow(app->chkSgsr, enabled);
    EnableWindow(app->cbSource, enabled);
    EnableWindow(app->btnRefresh, enabled);
    EnableWindow(app->chkAudio, enabled);
    EnableWindow(app->cbFormat, enabled);
    EnableWindow(app->btnBrowse, enabled);
}

void ToggleRecording(AppState* app) {
    if (app->engine.IsRecording()) {
        app->engine.Stop();
        SetControlsEnabled(app, true);
        SetWindowTextW(app->btnRecord, L"Start Recording  (Alt+F9)");
        UpdateDiskWarning(app);
        InvalidateRect(app->hwnd, &app->statusCardRect, FALSE);
        InvalidateRect(app->btnRecord, nullptr, TRUE);
        return;
    }

    int srcIdx = static_cast<int>(SendMessageW(app->cbSource, CB_GETCURSEL, 0, 0));
    if (srcIdx < 0 || srcIdx >= static_cast<int>(app->sources.size())) {
        MessageBoxW(app->hwnd, L"Please select a monitor or window to capture.", L"AdrenoRecorder", MB_ICONWARNING);
        return;
    }

    // Ensure output folder exists
    std::error_code ec;
    std::filesystem::create_directories(app->outputFolder, ec);
    UpdateDiskWarning(app);

    int presetIdx = static_cast<int>(SendMessageW(app->cbPreset, CB_GETCURSEL, 0, 0));
    int resIdx = static_cast<int>(SendMessageW(app->cbRes, CB_GETCURSEL, 0, 0));
    OutputResolutionMode chosenMode = OutputResolutionMode::NativePanel;
    uint32_t chosenFps = 60;
    if (resIdx >= 0 && resIdx < static_cast<int>(app->outputPresets.size())) {
        chosenMode = app->outputPresets[resIdx].mode;
        chosenFps = app->outputPresets[resIdx].fps;
    }
    int fmtIdx = static_cast<int>(SendMessageW(app->cbFormat, CB_GETCURSEL, 0, 0));

    RecordingRequest req{};
    req.preset = (presetIdx == 1) ? PresetId::Hevc : PresetId::Ultra;
    req.resolutionMode = chosenMode;
    req.targetFps = chosenFps;
    req.containerFormat = (fmtIdx == 1) ? ContainerFormat::Mp4 : ContainerFormat::Mkv;
    req.enableSgsrUpscaler = (SendMessageW(app->chkSgsr, BM_GETCHECK, 0, 0) == BST_CHECKED);
    req.source = app->sources[srcIdx];
    req.captureSystemAudio = (SendMessageW(app->chkAudio, BM_GETCHECK, 0, 0) == BST_CHECKED);
    req.outputFolder = app->outputFolder;

    std::string err;
    app->lastUiError.clear();
    if (!app->engine.Start(req, err)) {
        app->lastUiError = err;
        std::wstring wErr = L"Hardware VPU recording failed to start:\n\n" + Utf8ToWide(err);
        MessageBoxW(app->hwnd, wErr.c_str(), L"AdrenoRecorder — Hardware Encoder Error", MB_ICONERROR);
        InvalidateRect(app->hwnd, &app->statusCardRect, FALSE);
        return;
    }

    SetControlsEnabled(app, false);
    SetWindowTextW(app->btnRecord, L"Stop Recording  (Alt+F9)");
    InvalidateRect(app->hwnd, &app->statusCardRect, FALSE);
    InvalidateRect(app->btnRecord, nullptr, TRUE);
}

void BrowseOutputFolder(AppState* app) {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        return;
    }
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Select Recording Output Folder");

    ComPtr<IShellItem> defFolder;
    if (SUCCEEDED(SHCreateItemFromParsingName(app->outputFolder.c_str(), nullptr, IID_PPV_ARGS(&defFolder)))) {
        dlg->SetFolder(defFolder.Get());
    }

    if (SUCCEEDED(dlg->Show(app->hwnd))) {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                app->outputFolder = path;
                CoTaskMemFree(path);
                SaveRegString(L"OutputFolder", app->outputFolder);
                SetWindowTextW(app->edtFolder, app->outputFolder.c_str());
                UpdateDiskWarning(app);
            }
        }
    }
}

void DrawRoundedRect(HDC hdc, const RECT& rc, int radius, COLORREF fillCol, COLORREF borderCol) {
    HBRUSH br = CreateSolidBrush(fillCol);
    HPEN pen = CreatePen(PS_SOLID, 1, borderCol);
    HGDIOBJ oldBr = SelectObject(hdc, br);
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(hdc, oldBr);
    SelectObject(hdc, oldPen);
    DeleteObject(br);
    DeleteObject(pen);
}

void PaintStatusCard(AppState* app, HDC hdc) {
    const RECT& rc = app->statusCardRect;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    // Double-buffered paint for zero flicker
    HDC memDC = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ oldBmp = SelectObject(memDC, bmp);

    RECT local = {0, 0, w, h};
    HBRUSH bgBr = CreateSolidBrush(kColBg);
    FillRect(memDC, &local, bgBr);
    DeleteObject(bgBr);

    RecordingStats st = app->engine.GetStats();
    COLORREF borderCol = st.isRecording ? RGB(153, 27, 27) : kColCardBorder;
    DrawRoundedRect(memDC, local, app->S(10), kColCard, borderCol);

    SetBkMode(memDC, TRANSPARENT);
    int pad = app->S(14);

    // Top row: Live status dot + Active Hardware VPU MFT name
    int dotSize = app->S(9);
    int dotY = pad + app->S(4);
    HBRUSH dotBr = CreateSolidBrush(st.isRecording ? kColRec : kColGreen);
    HPEN dotPen = CreatePen(PS_SOLID, 1, st.isRecording ? kColRec : kColGreen);
    SelectObject(memDC, dotBr);
    SelectObject(memDC, dotPen);
    Ellipse(memDC, pad, dotY, pad + dotSize, dotY + dotSize);
    DeleteObject(dotBr);
    DeleteObject(dotPen);

    SelectObject(memDC, app->fontBold);
    SetTextColor(memDC, st.isRecording ? RGB(252, 165, 165) : kColText);
    std::wstring headerText;
    if (st.isRecording) {
        std::wstring shortMft = Utf8ToWide(st.activeMftName);
        if (st.activeMftName.find("QCOM") != std::string::npos) {
            shortMft = (st.activeMftName.find("HEVC") != std::string::npos ||
                        st.activeMftName.find("H265") != std::string::npos)
                ? L"QCOM HEVC" : L"QCOM H.264";
        }
        std::wstring methodW = Utf8ToWide(st.captureMethod);
        std::wstring fmtW = (st.containerFormat == ContainerFormat::Mp4) ? L"MP4" : L"MKV";
        std::wstring fpsTag = L"@" + std::to_wstring(st.targetFps > 0 ? st.targetFps : 60u);
        if (st.capWidth > 0 && st.capHeight > 0 && st.encWidth > 0 && st.encHeight > 0 &&
            (st.capWidth != st.encWidth || st.capHeight != st.encHeight)) {
            std::wstring scalerTag = st.upscalerActive ? L" + SGSR v1" : L" + HW Scale";
            headerText = L"REC " + fmtW + L"  •  " + shortMft +
                         L"  •  " + std::to_wstring(st.capWidth) + L"×" + std::to_wstring(st.capHeight) +
                         L"→" + std::to_wstring(st.encWidth) + L"×" + std::to_wstring(st.encHeight) + fpsTag +
                         L"  [" + methodW + scalerTag + L"]";
        } else {
            std::wstring resTag = (st.encWidth > 0 && st.encHeight > 0)
                ? (L"  •  " + std::to_wstring(st.encWidth) + L"×" + std::to_wstring(st.encHeight) + fpsTag + L" (1:1)")
                : L"";
            headerText = L"REC " + fmtW + L"  •  " + shortMft + resTag + L"  [" + methodW + L"]";
        }
    } else if (!app->lastUiError.empty()) {
        SetTextColor(memDC, RGB(248, 113, 113));
        headerText = L"ERROR: " + Utf8ToWide(app->lastUiError);
    } else if (!st.outputPath.empty() && st.encodedFrames > 0) {
        std::filesystem::path p(st.outputPath);
        headerText = L"SAVED  •  " + p.filename().wstring();
    } else {
        headerText = L"READY  •  Qualcomm Adreno VPU Hardware Encoder Active";
    }
    RECT hdrRc = {pad + dotSize + app->S(8), pad, w - pad, pad + app->S(20)};
    DrawTextW(memDC, headerText.c_str(), -1, &hdrRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    // 5-column metric grid: FPS | Dropped | Bitrate | Elapsed | File Size
    int gridTop = pad + app->S(28);
    int colW = (w - pad * 2) / 5;

    auto drawMetric = [&](int colIdx, const wchar_t* label, const std::wstring& val, COLORREF valCol) {
        int x0 = pad + colIdx * colW;
        RECT lRc = {x0, gridTop, x0 + colW - app->S(4), gridTop + app->S(15)};
        RECT vRc = {x0, gridTop + app->S(16), x0 + colW - app->S(4), gridTop + app->S(38)};
        SelectObject(memDC, app->fontSmall);
        SetTextColor(memDC, kColMuted);
        DrawTextW(memDC, label, -1, &lRc, DT_LEFT | DT_SINGLELINE);
        SelectObject(memDC, app->fontMono);
        SetTextColor(memDC, valCol);
        DrawTextW(memDC, val.c_str(), -1, &vRc, DT_LEFT | DT_SINGLELINE);
    };

    wchar_t bFps[32], bDrop[32], bBr[32], bTime[32], bSize[32];
    if (st.isRecording || st.encodedFrames > 0) {
        swprintf_s(bFps, L"%.1f", st.liveFps);
        swprintf_s(bDrop, L"%llu", static_cast<unsigned long long>(st.droppedFrames));
        swprintf_s(bBr, L"%.1f Mbps", st.liveBitrateMbps);
        int totSec = static_cast<int>(st.elapsedSec);
        swprintf_s(bTime, L"%02d:%02d:%02d", totSec / 3600, (totSec % 3600) / 60, totSec % 60);
        double mb = st.fileBytes / (1024.0 * 1024.0);
        if (mb >= 1024.0) swprintf_s(bSize, L"%.2f GB", mb / 1024.0);
        else swprintf_s(bSize, L"%.1f MB", mb);
    } else {
        wcscpy_s(bFps, L"--");
        wcscpy_s(bDrop, L"0");
        wcscpy_s(bBr, L"--");
        wcscpy_s(bTime, L"00:00:00");
        wcscpy_s(bSize, L"0.0 MB");
    }

    drawMetric(0, L"FPS", bFps, st.isRecording ? kColGreen : kColText);
    drawMetric(1, L"DROPPED", bDrop, (st.droppedFrames > 0) ? kColWarnText : kColText);
    drawMetric(2, L"BITRATE", bBr, kColText);
    drawMetric(3, L"ELAPSED", bTime, kColText);
    drawMetric(4, L"FILE SIZE", bSize, kColText);

    BitBlt(hdc, rc.left, rc.top, w, h, memDC, 0, 0, SRCCOPY);
    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
}

void DrawOwnerButton(AppState* app, const DRAWITEMSTRUCT* dis) {
    bool isPrimary = (dis->CtlID == kIdRecordBtn);
    bool isPressed = (dis->itemState & ODS_SELECTED) != 0;
    bool isDisabled = (dis->itemState & ODS_DISABLED) != 0;
    bool isRec = app->engine.IsRecording();

    COLORREF fill = kColBtnBg;
    COLORREF border = kColCardBorder;
    COLORREF textCol = isDisabled ? kColMuted : kColText;

    if (isPrimary) {
        if (isRec) {
            fill = isPressed ? RGB(185, 28, 28) : kColRec;
            border = kColRecHov;
        } else {
            fill = isPressed ? RGB(37, 99, 235) : kColAccent;
            border = kColAccentHov;
        }
        textCol = RGB(255, 255, 255);
    } else if (isPressed) {
        fill = kColBtnHov;
    }

    HBRUSH bgBr = CreateSolidBrush(kColBg);
    FillRect(dis->hDC, &dis->rcItem, bgBr);
    DeleteObject(bgBr);

    DrawRoundedRect(dis->hDC, dis->rcItem, app->S(isPrimary ? 8 : 6), fill, border);

    wchar_t text[128] = {};
    GetWindowTextW(dis->hwndItem, text, 128);
    SetBkMode(dis->hDC, TRANSPARENT);
    SetTextColor(dis->hDC, textCol);
    SelectObject(dis->hDC, isPrimary ? app->fontBold : app->fontUi);
    RECT trc = dis->rcItem;
    DrawTextW(dis->hDC, text, -1, &trc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    AppState* app = g_app;
    switch (msg) {
    case WM_CREATE: {
        app->hwnd = hwnd;
        app->dpi = GetDpiForWindow(hwnd);

        // Enable Windows 11 native dark title bar
        BOOL darkMode = TRUE;
        DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &darkMode, sizeof(darkMode));

        app->brBg = CreateSolidBrush(kColBg);
        app->brCard = CreateSolidBrush(kColCard);
        app->brInput = CreateSolidBrush(kColInputBg);
        app->brWarn = CreateSolidBrush(kColWarnBg);

        auto mkFont = [&](const wchar_t* face, int pt, int weight) {
            return CreateFontW(-MulDiv(pt, static_cast<int>(app->dpi), 72), 0, 0, 0, weight,
                               FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
        };
        app->fontTitle = mkFont(L"Segoe UI", 12, FW_SEMIBOLD);
        app->fontBold  = mkFont(L"Segoe UI", 9, FW_SEMIBOLD);
        app->fontUi    = mkFont(L"Segoe UI", 9, FW_NORMAL);
        app->fontSmall = mkFont(L"Segoe UI", 8, FW_NORMAL);
        app->fontMono  = mkFont(L"Consolas", 11, FW_BOLD);

        int pad = app->S(18);
        int cw = app->S(504); // client content width
        int y = app->S(14);

        auto mkLabel = [&](const wchar_t* text, int x, int ly, int w, int h, HFONT f, int id = 0) {
            HWND lbl = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX,
                                       x, ly, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
            SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
            return lbl;
        };

        // Header hardware badge
        std::wstring hwBanner = L"AdrenoRecorder ARM64  •  " + Utf8ToWide(app->hwProbeSummary);
        app->lblHw = mkLabel(hwBanner.c_str(), pad, y, cw, app->S(20), app->fontSmall, kIdHwBanner);
        y += app->S(26);

        auto asMenu = [](int id) -> HMENU { return reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)); };

        // 1. Preset selector
        mkLabel(L"ENCODING PRESET", pad, y, cw, app->S(16), app->fontSmall);
        y += app->S(18);
        app->cbPreset = CreateWindowExW(0, WC_COMBOBOXW, L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
            pad, y, cw, app->S(120), hwnd, asMenu(kIdPresetCombo), nullptr, nullptr);
        SendMessageW(app->cbPreset, WM_SETFONT, reinterpret_cast<WPARAM>(app->fontUi), TRUE);
        SetWindowTheme(app->cbPreset, L"DarkMode_CFD", nullptr);
        auto pUltra = GetPresetConfig(PresetId::Ultra);
        auto pHevc  = GetPresetConfig(PresetId::Hevc);
        SendMessageW(app->cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pUltra.uiName.c_str()));
        SendMessageW(app->cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pHevc.uiName.c_str()));
        DWORD savedPreset = 0;
        LoadRegDword(L"PresetIndex", savedPreset);
        SendMessageW(app->cbPreset, CB_SETCURSEL, (savedPreset == 1) ? 1 : 0, 0);
        y += app->S(28);

        app->lblPresetDesc = mkLabel(L"", pad, y, cw, app->S(18), app->fontSmall, kIdPresetDesc);
        UpdatePresetDescription(app);
        y += app->S(24);

        // 2. Output Resolution & Frame Rate (dynamically gated by EDID / display hardware support!)
        mkLabel(L"OUTPUT RESOLUTION & FRAME RATE", pad, y, cw, app->S(16), app->fontSmall);
        y += app->S(18);
        app->cbRes = CreateWindowExW(0, WC_COMBOBOXW, L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
            pad, y, cw, app->S(220), hwnd, asMenu(kIdResCombo), nullptr, nullptr);
        SendMessageW(app->cbRes, WM_SETFONT, reinterpret_cast<WPARAM>(app->fontUi), TRUE);
        SetWindowTheme(app->cbRes, L"DarkMode_CFD", nullptr);
        y += app->S(26);

        app->lblDisplayCaps = mkLabel(L"", pad, y, cw, app->S(16), app->fontSmall, kIdDisplayCaps);
        y += app->S(20);

        app->chkSgsr = CreateWindowExW(0, L"BUTTON",
            L"SGSR v1 Sharp Upscale  (Light Games Only — Off = Zero-Lag HW Scaler)",
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
            pad, y, cw, app->S(20), hwnd, asMenu(kIdSgsrCheck), nullptr, nullptr);
        SendMessageW(app->chkSgsr, WM_SETFONT, reinterpret_cast<WPARAM>(app->fontSmall), TRUE);
        SetWindowTheme(app->chkSgsr, L"", L"");
        DWORD savedSgsr = 0;
        LoadRegDword(L"EnableSgsr", savedSgsr);
        SendMessageW(app->chkSgsr, BM_SETCHECK, savedSgsr ? BST_CHECKED : BST_UNCHECKED, 0);
        y += app->S(26);

        // 3. Capture source picker + Refresh
        mkLabel(L"CAPTURE SOURCE (MONITOR OR GAME WINDOW)", pad, y, cw, app->S(16), app->fontSmall);
        y += app->S(18);
        int refreshW = app->S(76);
        app->cbSource = CreateWindowExW(0, WC_COMBOBOXW, L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
            pad, y, cw - refreshW - app->S(8), app->S(240), hwnd, asMenu(kIdSourceCombo), nullptr, nullptr);
        SendMessageW(app->cbSource, WM_SETFONT, reinterpret_cast<WPARAM>(app->fontUi), TRUE);
        SetWindowTheme(app->cbSource, L"DarkMode_CFD", nullptr);

        app->btnRefresh = CreateWindowExW(0, L"BUTTON", L"Refresh",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
            pad + cw - refreshW, y, refreshW, app->S(26), hwnd, asMenu(kIdRefreshBtn), nullptr, nullptr);
        y += app->S(34);

        // 4. System audio checkbox
        app->chkAudio = CreateWindowExW(0, L"BUTTON", L"Record System / Game Audio  (WASAPI Loopback → AAC-LC 48 kHz)",
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
            pad, y, cw, app->S(22), hwnd, asMenu(kIdAudioCheck), nullptr, nullptr);
        SendMessageW(app->chkAudio, WM_SETFONT, reinterpret_cast<WPARAM>(app->fontUi), TRUE);
        SetWindowTheme(app->chkAudio, L"", L"");
        DWORD savedAudio = 1;
        LoadRegDword(L"CaptureAudio", savedAudio);
        SendMessageW(app->chkAudio, BM_SETCHECK, savedAudio ? BST_CHECKED : BST_UNCHECKED, 0);
        y += app->S(30);

        // 5. Output container format selector (MKV crash-safe vs MP4 universal)
        mkLabel(L"OUTPUT FORMAT", pad, y, cw, app->S(16), app->fontSmall);
        y += app->S(18);
        app->cbFormat = CreateWindowExW(0, WC_COMBOBOXW, L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
            pad, y, cw, app->S(100), hwnd, asMenu(kIdFormatCombo), nullptr, nullptr);
        SendMessageW(app->cbFormat, WM_SETFONT, reinterpret_cast<WPARAM>(app->fontUi), TRUE);
        SetWindowTheme(app->cbFormat, L"DarkMode_CFD", nullptr);
        SendMessageW(app->cbFormat, CB_ADDSTRING, 0,
            reinterpret_cast<LPARAM>(L"MKV (.mkv — Crash-Safe Streaming, Power-Cut Resilient)"));
        SendMessageW(app->cbFormat, CB_ADDSTRING, 0,
            reinterpret_cast<LPARAM>(L"MP4 (.mp4 — Universal Compatibility: Editors, Discord, Phones)"));
        DWORD savedFmt = 0;
        LoadRegDword(L"ContainerFormat", savedFmt);
        SendMessageW(app->cbFormat, CB_SETCURSEL, (savedFmt == 1) ? 1 : 0, 0);
        y += app->S(34);

        // 6. Output folder picker + Open button + Free space / <15GB warning
        mkLabel(L"OUTPUT FOLDER", pad, y, cw, app->S(16), app->fontSmall);
        y += app->S(18);
        int browseW = app->S(76);
        int openW = app->S(58);
        int editW = cw - browseW - openW - app->S(12);
        std::wstring savedFolder = LoadRegString(L"OutputFolder");
        app->outputFolder = !savedFolder.empty() ? savedFolder : GetDefaultOutputFolder();
        app->edtFolder = CreateWindowExW(0, L"EDIT", app->outputFolder.c_str(),
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_READONLY | WS_BORDER,
            pad, y, editW, app->S(26), hwnd, asMenu(kIdFolderEdit), nullptr, nullptr);
        SendMessageW(app->edtFolder, WM_SETFONT, reinterpret_cast<WPARAM>(app->fontUi), TRUE);

        app->btnBrowse = CreateWindowExW(0, L"BUTTON", L"Browse...",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
            pad + editW + app->S(6), y, browseW, app->S(26), hwnd, asMenu(kIdBrowseBtn), nullptr, nullptr);
        app->btnOpenFolder = CreateWindowExW(0, L"BUTTON", L"Open",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
            pad + editW + browseW + app->S(12), y, openW, app->S(26), hwnd, asMenu(kIdOpenFolderBtn), nullptr, nullptr);
        y += app->S(30);

        app->lblDisk = mkLabel(L"", pad, y, cw, app->S(20), app->fontSmall, kIdDiskStatus);
        UpdateDiskWarning(app);
        y += app->S(26);

        // 5. Primary Start / Stop Recording button
        app->btnRecord = CreateWindowExW(0, L"BUTTON", L"Start Recording  (Alt+F9)",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
            pad, y, cw, app->S(38), hwnd, asMenu(kIdRecordBtn), nullptr, nullptr);
        y += app->S(48);

        // 6. Live VPU Telemetry Status Card
        app->statusCardRect = {pad, y, pad + cw, y + app->S(88)};
        int totalClientH = app->statusCardRect.bottom + app->S(18);
        int totalClientW = cw + pad * 2;
        RECT adj = {0, 0, totalClientW, totalClientH};
        DWORD st = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
        AdjustWindowRectExForDpi(&adj, st, FALSE, 0, app->dpi);
        SetWindowPos(hwnd, nullptr, 0, 0, adj.right - adj.left, adj.bottom - adj.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

        PopulateSources(app, false);
        DWORD savedResMode = 0;
        DWORD savedFps = 60;
        LoadRegDword(L"ResolutionMode", savedResMode);
        LoadRegDword(L"TargetFps", savedFps);
        UpdateResolutionComboLabels(app, (savedResMode <= 4) ? static_cast<int>(savedResMode) : 0,
                                    (savedFps == 30) ? 30u : 60u);

        // Global Alt+F9 start/stop hotkey
        app->hotkeyRegistered = RegisterHotKey(hwnd, kHotkeyToggleRec, MOD_ALT | MOD_NOREPEAT, VK_F9) != 0;

        SetTimer(hwnd, kTimerStats, 250, nullptr);
        SetTimer(hwnd, kTimerDisk, 5000, nullptr);
        return 0;
    }

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);
        if (id == kIdPresetCombo && code == CBN_SELCHANGE) {
            int sel = static_cast<int>(SendMessageW(app->cbPreset, CB_GETCURSEL, 0, 0));
            SaveRegDword(L"PresetIndex", static_cast<DWORD>(sel == 1 ? 1 : 0));
            UpdatePresetDescription(app);
        } else if (id == kIdResCombo && code == CBN_SELCHANGE) {
            int sel = static_cast<int>(SendMessageW(app->cbRes, CB_GETCURSEL, 0, 0));
            if (sel >= 0 && sel < static_cast<int>(app->outputPresets.size())) {
                SaveRegDword(L"ResolutionMode", static_cast<DWORD>(app->outputPresets[sel].mode));
                SaveRegDword(L"TargetFps", static_cast<DWORD>(app->outputPresets[sel].fps));
            }
        } else if (id == kIdSgsrCheck && code == BN_CLICKED) {
            bool chk = (SendMessageW(app->chkSgsr, BM_GETCHECK, 0, 0) == BST_CHECKED);
            SaveRegDword(L"EnableSgsr", chk ? 1u : 0u);
        } else if (id == kIdSourceCombo && code == CBN_SELCHANGE) {
            UpdateResolutionComboLabels(app);
        } else if (id == kIdAudioCheck && code == BN_CLICKED) {
            bool chk = (SendMessageW(app->chkAudio, BM_GETCHECK, 0, 0) == BST_CHECKED);
            SaveRegDword(L"CaptureAudio", chk ? 1u : 0u);
        } else if (id == kIdFormatCombo && code == CBN_SELCHANGE) {
            int sel = static_cast<int>(SendMessageW(app->cbFormat, CB_GETCURSEL, 0, 0));
            SaveRegDword(L"ContainerFormat", static_cast<DWORD>(sel == 1 ? 1 : 0));
        } else if (id == kIdRefreshBtn && code == BN_CLICKED) {
            PopulateSources(app, true);
        } else if (id == kIdBrowseBtn && code == BN_CLICKED) {
            BrowseOutputFolder(app);
        } else if (id == kIdOpenFolderBtn && code == BN_CLICKED) {
            std::error_code ec;
            std::filesystem::create_directories(app->outputFolder, ec);
            ShellExecuteW(hwnd, L"open", app->outputFolder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (id == kIdRecordBtn && code == BN_CLICKED) {
            ToggleRecording(app);
        }
        return 0;
    }

    case WM_DISPLAYCHANGE:
        if (!app->engine.IsRecording()) {
            PopulateSources(app, true);
        }
        return 0;

    case WM_HOTKEY:
        if (wParam == kHotkeyToggleRec) {
            ToggleRecording(app);
        }
        return 0;

    case WM_TIMER:
        if (wParam == kTimerStats) {
            if (app->engine.IsRecording()) {
                auto st = app->engine.GetStats();
                if (!st.lastError.empty()) {
                    app->lastUiError = st.lastError;
                    ToggleRecording(app);
                } else {
                    InvalidateRect(hwnd, &app->statusCardRect, FALSE);
                }
            }
        } else if (wParam == kTimerDisk) {
            UpdateDiskWarning(app);
        }
        return 0;

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (dis && dis->CtlType == ODT_BUTTON) {
            DrawOwnerButton(app, dis);
            return TRUE;
        }
        break;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND ctrl = reinterpret_cast<HWND>(lParam);
        int cid = GetDlgCtrlID(ctrl);
        if (cid == kIdDiskStatus && app->lowDiskSpace) {
            SetTextColor(hdc, kColWarnText);
            SetBkColor(hdc, kColWarnBg);
            return reinterpret_cast<INT_PTR>(app->brWarn);
        }
        SetBkColor(hdc, kColBg);
        if (cid == kIdHwBanner) {
            SetTextColor(hdc, kColGreen);
        } else if (cid == kIdAudioCheck) {
            SetTextColor(hdc, kColText);
        } else if (cid == kIdSgsrCheck) {
            SetTextColor(hdc, kColMuted);
        } else {
            SetTextColor(hdc, kColMuted);
        }
        return reinterpret_cast<INT_PTR>(app->brBg);
    }

    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, kColText);
        SetBkColor(hdc, kColInputBg);
        return reinterpret_cast<INT_PTR>(app->brInput);
    }

    case WM_CTLCOLORBTN: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, kColText);
        SetBkColor(hdc, kColBg);
        return reinterpret_cast<INT_PTR>(app->brBg);
    }

    case WM_ERASEBKGND: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, app->brBg);
        return 1;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        PaintStatusCard(app, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CLOSE:
        if (app->engine.IsRecording()) {
            app->engine.Stop();
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kTimerStats);
        KillTimer(hwnd, kTimerDisk);
        if (app->hotkeyRegistered) UnregisterHotKey(hwnd, kHotkeyToggleRec);
        if (app->fontTitle) DeleteObject(app->fontTitle);
        if (app->fontBold)  DeleteObject(app->fontBold);
        if (app->fontUi)    DeleteObject(app->fontUi);
        if (app->fontSmall) DeleteObject(app->fontSmall);
        if (app->fontMono)  DeleteObject(app->fontMono);
        if (app->brBg)      DeleteObject(app->brBg);
        if (app->brCard)    DeleteObject(app->brCard);
        if (app->brInput)   DeleteObject(app->brInput);
        if (app->brWarn)    DeleteObject(app->brWarn);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Headless CLI self-test runner for Phase 3 automated verification
int RunCliSelfTest(int argc, LPWSTR* argv) {
    HANDLE hStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hStdOut || hStdOut == INVALID_HANDLE_VALUE) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* fOut = nullptr;
            FILE* fErr = nullptr;
            freopen_s(&fOut, "CONOUT$", "w", stdout);
            freopen_s(&fErr, "CONOUT$", "w", stderr);
        }
    }

    PresetId preset = PresetId::Ultra;
    OutputResolutionMode resMode = OutputResolutionMode::NativePanel;
    uint32_t targetFps = 60;
    ContainerFormat containerFmt = ContainerFormat::Mkv;
    bool enableSgsr = false;
    bool forceRes = false;
    bool dumpCapsOnly = false;
    int seconds = 8;
    bool captureAudio = true;
    int simCapMode = 0;
    std::wstring windowTitleSubstr;
    std::wstring outFile;
    std::wstring logFile;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--test-record" && i + 1 < argc) {
            std::wstring val = argv[++i];
            if (val == L"hevc" || val == L"HEVC") preset = PresetId::Hevc;
            else preset = PresetId::Ultra;
        } else if (arg == L"--dump-display-caps") {
            dumpCapsOnly = true;
        } else if (arg == L"--res" && i + 1 < argc) {
            std::wstring val = argv[++i];
            if (val == L"1080p" || val == L"1080") resMode = OutputResolutionMode::Fixed1080p;
            else if (val == L"1440p" || val == L"1440") resMode = OutputResolutionMode::Fixed1440p;
            else if (val == L"4k" || val == L"4K" || val == L"2160p") resMode = OutputResolutionMode::Fixed4K;
            else if (val == L"match" || val == L"source") resMode = OutputResolutionMode::MatchSource;
            else resMode = OutputResolutionMode::NativePanel;
        } else if (arg == L"--fps" && i + 1 < argc) {
            int f = _wtoi(argv[++i]);
            targetFps = (f <= 30) ? 30u : 60u;
        } else if (arg == L"--force-res") {
            forceRes = true;
        } else if (arg == L"--format" && i + 1 < argc) {
            std::wstring val = argv[++i];
            if (val == L"mp4" || val == L"MP4") containerFmt = ContainerFormat::Mp4;
            else containerFmt = ContainerFormat::Mkv;
        } else if (arg == L"--sgsr" && i + 1 < argc) {
            enableSgsr = (_wtoi(argv[++i]) != 0);
        } else if (arg == L"--sim-cap" && i + 1 < argc) {
            std::wstring val = argv[++i];
            if (val == L"900p" || val == L"1600x900") simCapMode = 1;
            else if (val == L"switch") simCapMode = 2;
        } else if (arg == L"--window-title" && i + 1 < argc) {
            windowTitleSubstr = argv[++i];
        } else if (arg == L"--seconds" && i + 1 < argc) {
            seconds = std::max(2, _wtoi(argv[++i]));
        } else if (arg == L"--out" && i + 1 < argc) {
            outFile = argv[++i];
        } else if (arg == L"--log" && i + 1 < argc) {
            logFile = argv[++i];
        } else if (arg == L"--audio" && i + 1 < argc) {
            captureAudio = (_wtoi(argv[++i]) != 0);
        }
    }
    if (!logFile.empty()) {
        FILE* fLog = nullptr;
        _wfreopen_s(&fLog, logFile.c_str(), L"w", stdout);
    }

    auto sources = EnumerateCaptureSources(nullptr);
    if (sources.empty()) {
        printf("CLI_TEST_FAIL: No monitors found\n");
        fflush(stdout);
        return 2;
    }

    if (dumpCapsOnly) {
        for (const auto& s : sources) {
            if (!s.isMonitor) continue;
            const auto& c = s.displayCaps;
            printf("MONITOR: %s | cur=%ux%u native=%ux%u max=%ux%u @%uHz | 1440p=%d 4K=%d\n",
                   WideToUtf8(s.label).c_str(), c.currentWidth, c.currentHeight,
                   c.nativeWidth, c.nativeHeight, c.maxWidth, c.maxHeight, c.maxRefreshHz,
                   c.supports1440p ? 1 : 0, c.supports4K ? 1 : 0);
            auto opts = BuildAvailableOutputPresets(c, s.width, s.height);
            printf("  AVAILABLE_PRESETS (%zu):", opts.size());
            for (const auto& o : opts) printf(" [%s]", WideToUtf8(o.label).c_str());
            printf("\n");
        }
        // Also self-verify gating logic across 1200p, 1440p, 2880x1800, and 4K profiles
        struct SimProf { const char* name; uint32_t w, h; };
        SimProf profs[] = {{"1200p", 1920, 1200}, {"1440p", 2560, 1440}, {"3K_OLED", 2880, 1800}, {"4K_UHD", 3840, 2160}};
        for (const auto& sp : profs) {
            DisplayCaps dc{};
            dc.currentWidth = dc.nativeWidth = dc.maxWidth = sp.w;
            dc.currentHeight = dc.nativeHeight = dc.maxHeight = sp.h;
            dc.maxRefreshHz = 120;
            dc.supports1440p = (std::max(sp.w, sp.h) >= 2560 && std::min(sp.w, sp.h) >= 1440);
            dc.supports4K    = (std::max(sp.w, sp.h) >= 3840 && std::min(sp.w, sp.h) >= 2160);
            auto opts = BuildAvailableOutputPresets(dc, sp.w, sp.h);
            bool has1440 = false, has4K = false;
            for (const auto& o : opts) {
                if (o.mode == OutputResolutionMode::Fixed1440p) has1440 = true;
                if (o.mode == OutputResolutionMode::Fixed4K) has4K = true;
            }
            printf("GATING_CHECK %-7s (%ux%u): presets=%zu has1440p=%d has4K=%d | summary=\"%s\"\n",
                   sp.name, sp.w, sp.h, opts.size(), has1440 ? 1 : 0, has4K ? 1 : 0,
                   WideToUtf8(FormatDisplayCapsSummary(dc)).c_str());
        }
        fflush(stdout);
        return 0;
    }

    CaptureSource chosenSrc = sources[0]; // Primary monitor by default
    if (!windowTitleSubstr.empty()) {
        auto toLower = [](std::wstring s) {
            for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
            return s;
        };
        std::wstring needle = toLower(windowTitleSubstr);
        bool matched = false;
        for (const auto& s : sources) {
            if (!s.isMonitor && toLower(s.label).find(needle) != std::wstring::npos) {
                chosenSrc = s;
                matched = true;
                break;
            }
        }
        if (!matched) {
            printf("CLI_TEST_FAIL: No window matching \"%s\" found\n",
                   WideToUtf8(windowTitleSubstr).c_str());
            fflush(stdout);
            return 4;
        }
    }

    RecordingRequest req{};
    req.preset = preset;
    req.resolutionMode = resMode;
    req.targetFps = targetFps;
    req.containerFormat = containerFmt;
    req.enableSgsrUpscaler = enableSgsr;
    req.allowUnsupportedResolutionForTest = forceRes;
    req.source = chosenSrc;
    req.source.syntheticTestMode = simCapMode;
    req.captureSystemAudio = captureAudio;
    req.outputFolder = GetDefaultOutputFolder();
    req.explicitOutputFile = outFile;

    auto pCfg = GetPresetConfig(preset);
    const char* resModeStr = (resMode == OutputResolutionMode::Fixed1080p) ? "1080p" :
                             (resMode == OutputResolutionMode::Fixed1440p) ? "1440p" :
                             (resMode == OutputResolutionMode::Fixed4K) ? "4k" :
                             (resMode == OutputResolutionMode::MatchSource) ? "match" : "native";
    const char* fmtStr = (containerFmt == ContainerFormat::Mp4) ? "mp4" : "mkv";
    printf("CLI_TEST_START: preset=%s format=%s res_mode=%s target_fps=%u source=%s src_cur=%ux%u src_native=%ux%u audio=%d duration=%ds\n",
           WideToUtf8(pCfg.uiName).c_str(),
           fmtStr,
           resModeStr,
           targetFps,
           WideToUtf8(req.source.label).c_str(),
           req.source.width, req.source.height,
           req.source.nativeWidth, req.source.nativeHeight,
           captureAudio ? 1 : 0, seconds);
    fflush(stdout);

    RecorderEngine engine;
    std::string err;
    FILETIME c0{}, e0{}, k0{}, u0{};
    GetProcessTimes(GetCurrentProcess(), &c0, &e0, &k0, &u0);
    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    if (!engine.Start(req, err)) {
        printf("CLI_TEST_FAIL: %s\n", err.c_str());
        fflush(stdout);
        return 3;
    }

    bool sawUpscaler = false;
    std::string capResHistory;
    uint32_t lastLoggedW = 0, lastLoggedH = 0;
    for (int s = 0; s < seconds * 2; ++s) {
        Sleep(500);
        auto st = engine.GetStats();
        if (st.upscalerActive) sawUpscaler = true;
        if (st.capWidth > 0 && (st.capWidth != lastLoggedW || st.capHeight != lastLoggedH)) {
            if (!capResHistory.empty()) capResHistory += "->";
            capResHistory += std::to_string(st.capWidth) + "x" + std::to_string(st.capHeight);
            lastLoggedW = st.capWidth;
            lastLoggedH = st.capHeight;
        }
        if (!st.lastError.empty()) {
            printf("CLI_TEST_RUNTIME_ERR: %s\n", st.lastError.c_str());
            fflush(stdout);
            break;
        }
    }

    auto midStats = engine.GetStats();
    engine.Stop();
    auto finalStats = engine.GetStats();

    QueryPerformanceCounter(&t1);
    FILETIME c1{}, e1{}, k1{}, u1{};
    GetProcessTimes(GetCurrentProcess(), &c1, &e1, &k1, &u1);
    auto ftU64 = [](const FILETIME& ft) {
        return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    };
    double wallSec = static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
    double cpuSec = static_cast<double>((ftU64(k1) - ftU64(k0)) + (ftU64(u1) - ftU64(u0))) / 1e7;
    double cpuPct = (wallSec > 0) ? (cpuSec / (wallSec * 8.0) * 100.0) : 0.0;

    printf("CLI_TEST_DONE: mft=\"%s\" cap=%s cap_res=%ux%u cap_hist=\"%s\" enc_res=%ux%u upscale=%d frames=%llu dropped=%llu fps=%.2f mbps=%.2f bytes=%llu cpu=%.2f%% out=\"%s\"\n",
           midStats.activeMftName.c_str(),
           midStats.captureMethod.c_str(),
           midStats.capWidth,
           midStats.capHeight,
           capResHistory.c_str(),
           midStats.encWidth,
           midStats.encHeight,
           sawUpscaler ? 1 : 0,
           static_cast<unsigned long long>(finalStats.encodedFrames),
           static_cast<unsigned long long>(finalStats.droppedFrames),
           midStats.liveFps,
           midStats.liveBitrateMbps,
           static_cast<unsigned long long>(finalStats.fileBytes),
           cpuPct,
           WideToUtf8(finalStats.outputPath).c_str());
    fflush(stdout);
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    MFStartup(MF_VERSION);

    // Check for automated CLI self-test flag
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool isCliTest = false;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--test-record") == 0 || wcscmp(argv[i], L"--dump-display-caps") == 0) {
            isCliTest = true;
            break;
        }
    }
    if (isCliTest) {
        int rc = RunCliSelfTest(argc, argv);
        LocalFree(argv);
        MFShutdown();
        winrt::uninit_apartment();
        return rc;
    }
    LocalFree(argv);

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    AppState app{};
    app.hwProbeSummary = RecorderEngine::ProbeHardwareSummary();
    g_app = &app;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"AdrenoRecorderMainWnd";
    RegisterClassExW(&wc);

    UINT sysDpi = GetDpiForSystem();
    auto sDpi = [&](int px) { return MulDiv(px, static_cast<int>(sysDpi), 96); };
    RECT wr = {0, 0, sDpi(540), sDpi(554)};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    AdjustWindowRectExForDpi(&wr, style, FALSE, 0, sysDpi);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"AdrenoRecorder  —  Snapdragon X Plus VPU",
        style, CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        nullptr, nullptr, hInst, nullptr);

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    MFShutdown();
    winrt::uninit_apartment();
    return static_cast<int>(msg.wParam);
}
