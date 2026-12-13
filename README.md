# AdrenoRecorder (Native Windows ARM64 — Auto SR & SGSR v1 Edition)

Lightweight, zero-bloat standalone native ARM64 gameplay & screen recorder built for **Snapdragon X Plus / Elite Windows 11 ARM64 PCs** with the Qualcomm Adreno VPU (developed & tested on Acer Swift 14 AI / X1P-42-100).

## Download
Grab the latest standalone ~470 KB native ARM64 `AdrenoRecorder.exe` + `SHA256SUMS.txt` (built directly on GitHub's `windows-11-arm` runner with static `/MT` CRT and zero external DLLs) from the **[Releases](https://github.com/AKMessi/adreno-recorder/releases)** page.

## Key Engineering Highlights
- **Display-Aware Output Resolutions & 30/60 FPS Presets (Auto SR & Exclusive Fullscreen Safe)**:
  - Queries each monitor's true hardware capabilities via **4 Windows display APIs** (`QueryDisplayConfig` EDID `GET_TARGET_PREFERRED_MODE`, physical active signal timing, `ENUM_REGISTRY_SETTINGS`, and `EnumDisplaySettingsExW` hardware modes, rotation-aware + live `WM_DISPLAYCHANGE` hot-plug refresh) so lowered game modes (e.g., `1600×900` Exclusive Fullscreen or Windows Auto SR) and DPI scaling never mislead resolution detection.
  - Dynamically shows only the presets supported by the selected display (both **60 FPS** and **30 FPS** with exact 2.0-second GOP & automatic ITU-T H.265 Level 4.1 / 5.0 / 5.1 selection):
    - **Always available:** `Native Panel (30/60 FPS)`, `1080p 1920×1080 (30/60 FPS — 16:9 zero bars)`, and `Match Source 1:1 (30/60 FPS)`.
    - **Unlocked automatically on ≥ 1440p displays** (`2560×1440`, `2560×1600`, `2880×1800`, `2880×1920`, `2944×1840`, etc.): **`1440p (2560×1440) — 30 & 60 FPS`**.
    - **Unlocked automatically on ≥ 4K displays** (`3840×2160`, `3840×2400`, etc.): **`4K UHD (3840×2160) — 30 & 60 FPS`** *(4K30 runs locked on all Snapdragon X Plus/Elite SKUs; 4K60 targets higher-clocked Snapdragon X Elite VPU SKUs)*.
  - Auto-probes `IDXGIOutputDuplication` vs `Windows.Graphics.Capture` when logical capture resolution is smaller than physical panel resolution, preferring post-Auto-SR capture whenever Windows exposes it.
- **Zero-Contention Hardware Video Scaling (+ Optional SGSR v1)**:
  - Uses Adreno's dedicated hardware `ID3D11VideoProcessor` (`OPTIMAL_QUALITY`) by default — stays under `13.5 ms` max latency even when a 3D game pins the Adreno X1-45 GPU at 100%, with minimal game FPS impact (`-1.2%`) and `1/255` BT.709 color accuracy.
  - Optional **SGSR v1 Sharp Upscale** checkbox (off by default, precompiled into static DXBC bytecode with zero `d3dcompiler_47.dll`) is available for lightweight/2D games where 3D GPU headroom is abundant.
  - Handles **seamless mid-recording resolution switches** (e.g. `1920×1200 → 1600×900 → 1920×1200`) with 0 dropped frames and 0 MKV/HEVC glitches.
- **Strictly Native ARM64 (`AA64`)**: Compiled with MSVC ARM64 (`/O2 /GL /LTCG /MT`), ~470 KB standalone `.exe` with zero external runtime DLLs, Electron, WebView2, Python, or FFmpeg wrapper.
- **Strictly Qualcomm Hardware VPU (Zero Silent CPU Fallback)**: Explicitly enumerates and binds `QCOM Hardware Encoder - HEVC` (`MF_SA_D3D11_AWARE=1`, `MF_TRANSFORM_ASYNC=1`). Fails with an explicit diagnostic error rather than silently falling back to software CPU encoding.
- **Zero-Copy GPU Pipeline**: `WGC` (3-buffer drained frame pool with immediate flush & DXGI fallback) → dedicated hardware `ID3D11VideoProcessor` (BT.709 RGB Full → NV12 Studio, `1/255` color accuracy) → 8-surface tracked D3D11 NV12 ring buffer → `IMFDXGIDeviceManager` + `MFCreateDXGISurfaceBuffer` straight into the Qualcomm VPU.
- **Gameplay-Grade Smoothness & Low Overhead**: High-resolution hardware waitable timer (`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`), DWM-phase-locked rational 60 FPS QPC pacing, MMCSS `Games` high thread priority, and elevated DXGI GPU scheduling priority (`SetGPUThreadPriority`) so recordings stay locked at 60.00 FPS with sub-1% CPU even under heavy 3D game load.
- **Studio AAC Audio**: WASAPI Loopback → Microsoft AAC-LC (48 kHz stereo, **320 kbps** on Ultra / **256 kbps** on HEVC) synchronized to the shared QPC master clock with automatic silence-gap fill and 0.0 ms A/V drift.
- **Dual Container Output (`.mkv` & `.mp4`, Zero External Libraries)**:
  - **MKV (`.mkv` — Crash-Safe Streaming):** Streams clusters incrementally to disk using unknown-size EBML while open and flushes every completed 2-second keyframe cluster, back-patching `Cues`, `SeekHead`, and `Duration` on clean stop.
  - **MP4 (`.mp4` — Universal Compatibility):** Native ISO/IEC 14496-12/15 muxer with `hvc1`/`avc1` + `colr(nclx BT.709)` + `pasp(1:1)`, exact 90 kHz timestamps, 64-bit `mdat`/`co64` (>4 GB safe), and `mp4a`/`esds` AAC-LC — ready to drop directly into Premiere Pro, DaVinci Resolve, CapCut, QuickTime, Discord, and mobile devices without remuxing.

## Empirically Tuned Quality Presets (Auto-Scaled for 1080p/1440p/4K & 30/60 FPS)
1. **Ultra — Max Smooth Quality**: `QCOM Hardware Encoder - HEVC` Main (auto L4.1/L5.0/L5.1), CQP (`I21/P23` up to `1440p60`, `I22/P24` at `4K30`, Peak VBR `65–90 Mbps` at `4K60`), exact 2-second GOP (`60` @ 30 FPS / `120` @ 60 FPS), BT.709 Studio (`tv/bt709/bt709/bt709`), **AAC-LC 320 kbps**.
2. **HEVC — Compact & Ultra-Smooth**: `QCOM Hardware Encoder - HEVC` Main (auto L4.1/L5.0/L5.1), Peak-Constrained VBR auto-scaled cleanly by resolution & FPS (`14–22 Mbps` @ 1080p30, `24–36 Mbps` @ 1080p60, `22–34 Mbps` @ 1440p30, `36–52 Mbps` @ 1440p60, `36–52 Mbps` @ 4K30, `55–78 Mbps` @ 4K60), BT.709 Studio, **AAC-LC 256 kbps**.

## Controls & Hotkeys
- **Start / Stop Recording**: `Alt + F9` (global hotkey) or the primary button
- **Output Resolution & Frame Rate**: Dynamically populated from EDID/display capabilities (`Native Panel`, `1080p`, gated `1440p`, gated `4K UHD`, and `Match Source` at **30 or 60 FPS**, live hot-plug refresh)
- **Output Format**: `MKV (.mkv — Crash-Safe Streaming)` or `MP4 (.mp4 — Universal Compatibility)` (remembered across launches)
- **Capture Source**: Monitor (shows both active & panel native resolution when lowered) or individual game/application window (+ Refresh)
- **Live Telemetry Card**: Displays active encoder, `Cap W×H → Enc W×H [WGC + HW Scale]` / `[WGC + SGSR v1]` (or `1:1`), live FPS, dropped frames, bitrate, elapsed time, and file size
- **System Audio**: Toggleable WASAPI loopback (remembered across launches)
- **Output Folder**: Remembered automatically (`HKCU\Software\AdrenoRecorder`), with live `< 15 GB` low-disk-space warning

## Build (Native ARM64)
```powershell
cmake -S . -B build -A ARM64
cmake --build build --config Release --target AdrenoRecorder
```
Output binary: `build\Release\AdrenoRecorder.exe`

## License
Released under the [MIT License](LICENSE). Optional SGSR v1 shader code ([`src/shaders/sgsr_v1.hlsl`](src/shaders/sgsr_v1.hlsl)) includes attribution under the BSD 3-Clause License — see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
