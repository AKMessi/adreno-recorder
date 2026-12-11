cmake_minimum_required(VERSION 3.24)
project(adreno_recorder LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Enforce native ARM64 build — never allow x64/x86 emulation
if(NOT (CMAKE_GENERATOR_PLATFORM STREQUAL "ARM64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64"))
    message(FATAL_ERROR "This project MUST be built natively for ARM64! Pass -A ARM64.")
endif()

add_compile_definitions(
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    add_compile_options(/W4 /EHsc /permissive- /utf-8)
endif()

# Phase 1: Hardware probe CLI
add_executable(probe_hw
    probe/probe_hw.cpp
)
target_link_libraries(probe_hw PRIVATE
    mfplat
    mfuuid
    mf
    d3d11
    d3d12
    dxgi
    dxguid
    ole32
    oleaut32
    strmiids
    pdh
    propsys
    mmdevapi
    avrt
)

# Phase 1: 1080p60 Hardware Encoder Benchmark CLI
add_executable(bench_enc
    probe/bench_enc.cpp
)
target_link_libraries(bench_enc PRIVATE
    mfplat
    mfuuid
    mf
    d3d11
    d3dcompiler
    dxgi
    dxguid
    ole32
    oleaut32
    strmiids
    pdh
    psapi
    winmm
)

# Phase 1: 1200p60 Native Hardware Encoder Benchmark CLI
add_executable(bench_1200p
    probe/bench_1200p.cpp
)
target_link_libraries(bench_1200p PRIVATE
    mfplat
    mfuuid
    mf
    d3d11
    d3dcompiler
    dxgi
    dxguid
    ole32
    oleaut32
    strmiids
    psapi
    winmm
)

# Phase 3: Fullscreen 1920x1200 D3D11 3D Gameplay Load Simulator (stress test)
add_executable(gpu_game_sim
    probe/gpu_game_sim.cpp
)
target_link_libraries(gpu_game_sim PRIVATE
    d3d11
    d3dcompiler
    dxgi
)

# Auto SR / Exclusive Fullscreen 1600x900 Capture API Probe
add_executable(probe_autosr_capture
    probe/probe_autosr_capture.cpp
)
target_link_libraries(probe_autosr_capture PRIVATE
    windowsapp
    d3d11
    dxgi
    dxguid
    ole32
)

# Adreno X1-45 GPU Upscaler Frame-Time & Sharpness Benchmark (1600x900 -> 1920x1080)
add_executable(bench_upscaler
    probe/bench_upscaler.cpp
)
target_link_libraries(bench_upscaler PRIVATE
    d3d11
    d3dcompiler
    dxgi
    dxguid
    ole32
    winmm
)

# Compile Qualcomm SGSR v1 GPU upscaler shader into precompiled DXBC headers at build time
# (eliminates runtime d3dcompiler_47.dll dependency for a 100% self-contained standalone .exe)
file(GLOB WIN10_SDK_FXC_HINTS
    "C:/Program Files (x86)/Windows Kits/10/bin/10.0.*/arm64"
    "C:/Program Files (x86)/Windows Kits/10/bin/10.0.*/x64"
)
list(SORT WIN10_SDK_FXC_HINTS ORDER DESCENDING)
find_program(FXC_EXE NAMES fxc fxc.exe
    HINTS
        "C:/Program Files (x86)/Windows Kits/10/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/arm64"
        "C:/Program Files (x86)/Windows Kits/10/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64"
        ${WIN10_SDK_FXC_HINTS}
)
if(NOT FXC_EXE)
    message(FATAL_ERROR "Windows SDK fxc.exe not found; required to compile SGSR v1 HLSL shader.")
endif()

set(GEN_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GEN_SHADER_DIR}")
set(SGSR_HLSL "${CMAKE_CURRENT_SOURCE_DIR}/src/shaders/sgsr_v1.hlsl")
set(SGSR_VS_H "${GEN_SHADER_DIR}/sgsr_vs.h")
set(SGSR_PS_H "${GEN_SHADER_DIR}/sgsr_ps.h")

add_custom_command(
    OUTPUT "${SGSR_VS_H}"
    COMMAND "${FXC_EXE}" /nologo /T vs_5_0 /E VSMain /O3 /Vn g_sgsrVSBytecode /Fh "${SGSR_VS_H}" "${SGSR_HLSL}"
    DEPENDS "${SGSR_HLSL}"
    COMMENT "Compiling SGSR v1 Vertex Shader (vs_5_0 -> sgsr_vs.h)"
)
add_custom_command(
    OUTPUT "${SGSR_PS_H}"
    COMMAND "${FXC_EXE}" /nologo /T ps_5_0 /E PSMain /O3 /Vn g_sgsrPSBytecode /Fh "${SGSR_PS_H}" "${SGSR_HLSL}"
    DEPENDS "${SGSR_HLSL}"
    COMMENT "Compiling SGSR v1 Pixel Shader (ps_5_0 -> sgsr_ps.h)"
)

# Phase 2: Standalone Native ARM64 Gameplay & Screen Recorder (.exe)
add_executable(AdrenoRecorder WIN32
    src/main.cpp
    src/presets.cpp
    src/recorder_engine.cpp
    src/screen_capture.cpp
    src/audio_capture.cpp
    src/mkv_muxer.cpp
    src/mp4_muxer.cpp
    src/app.manifest
    "${SGSR_VS_H}"
    "${SGSR_PS_H}"
)
target_include_directories(AdrenoRecorder PRIVATE src "${GEN_SHADER_DIR}")
set_property(TARGET AdrenoRecorder PROPERTY
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)
target_compile_options(AdrenoRecorder PRIVATE
    $<$<CONFIG:Release>:/O2 /Oi /GL /Gy /Gw>
)
target_link_options(AdrenoRecorder PRIVATE
    $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
)
target_link_libraries(AdrenoRecorder PRIVATE
    windowsapp
    mfplat
    mfuuid
    mf
    d3d11
    dxgi
    dxguid
    dwmapi
    uxtheme
    comctl32
    ole32
    oleaut32
    shell32
    shlwapi
    strmiids
    mmdevapi
    avrt
    winmm
    psapi
)
