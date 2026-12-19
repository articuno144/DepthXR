# Contributing to DepthXR

Thank you for your interest in contributing to **DepthXR**! We welcome bug reports, per-game depth presets, shader quality improvements, and new VR/XR headset backends.

## Ways to Contribute

1. **Per-Game Stereo Presets (`presets/*.json`)**
   - Tune `separation`, `convergence`, `depth_mode`, and `hud_depth_threshold` in-game via the ReShade `DepthXR` tab (`Home` key), click **Save Per-Game Preset**, and submit the resulting JSON under `presets/<GameExecutableStem>.json`.
2. **New VR/XR Headset Backends**
   - DepthXR ships with `PicoSpaceProOpenXRBackend` (`pico_space_pro`) as its primary VR headset implementation, built on top of the extensible `IHeadsetBackend` interface and `HeadsetBackendRegistry`.
   - See [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md) for a step-by-step guide to adding built-in backends or out-of-tree C-ABI plugin DLLs (`depthxr_register_backends_v1`).
3. **Graphics Engine & Depth-Tracker Compatibility**
   - Improvements to DirectX 11 / DirectX 12 depth-buffer heuristics, Vulkan support, MSAA depth resolve, or disocclusion inpainting quality are always appreciated.

## Development Workflow

### Prerequisites
- Windows 10/11 (x64)
- MSVC C++20 toolchain (Visual Studio 2022 Build Tools or portable MSVC 14.44+ with Windows 11 SDK 10.0.26100+)
- CMake 3.24+ and Ninja
- Python 3.10+ (`numpy` and `Pillow` for automated end-to-end stereo verification)

### Building & Testing

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

This builds:
- `build/bin/DepthXR.addon64` — ReShade 6.x Add-on (D3D11 + D3D12)
- `build/bin/DepthXRHost.exe` — Standalone OpenXR zero-copy host
- `build/bin/depthxr_tests.exe` — Core math, IPC, and live GPU D3D11/D3D12 interop test suite
- `build/bin/depthxr_mock_openxr.dll` — Khronos OpenXR 1.0 loopback runtime for headless CI / E2E validation

### Code Style & Safety Rules
- **English-first codebase**: Keep all C++ code, identifiers, comments, commit messages, and technical docs in English. Update `README.zh-CN.md` when user-facing documentation changes in `README.md`.
- **Anti-Cheat Respect**: Never disable, bypass, or work around anti-cheat systems. Any PR attempting to defeat anti-cheat guards will be rejected.
- **Verify Before Submitting**: Run `ctest --test-dir build --output-on-failure` and ensure zero compiler warnings in `common/`, `addon/`, and `host/`.

## Reporting Issues

When opening an issue for a specific game, please include:
- Game title, graphics API (`D3D11` / `D3D12`), and resolution
- GPU model and driver version
- Headset & transport (e.g., PICO Space Pro via PICO Connect DisplayPort Beta / Wi-Fi 7 / Virtual Desktop)
- Relevant `DepthXR` lines from `ReShade.log` and `DepthXRHost.exe --probe` output
