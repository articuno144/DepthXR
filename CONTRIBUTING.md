# Contributing to DepthXR

Contributions are welcome for bug reports, per-game depth presets, shader improvements, and VR/XR headset backends.

## Areas to contribute

1. **Per-game stereo presets (`presets/*.json`)**.
   Tune `separation`, `convergence`, `depth_mode`, and `hud_depth_threshold` in-game via the ReShade `DepthXR` tab (`Home`), click **Save Game Preset**, and submit the JSON file as `presets/<GameExecutableStem>.json`.
2. **VR/XR headset backends**.
   DepthXR ships with `PicoSpaceProOpenXRBackend` (`pico_space_pro`) on top of `IHeadsetBackend` and `HeadsetBackendRegistry`. Read [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md) to add an in-tree backend or an external C-ABI plugin DLL (`depthxr_register_backends_v1`).
3. **Graphics engine and depth-tracker compatibility**.
   Improvements to D3D11/D3D12 depth heuristics, Vulkan support, MSAA depth resolve, or disocclusion inpainting are welcome.

## Development workflow

### Prerequisites

- Windows 10/11 (x64)
- MSVC C++20 toolchain (Visual Studio 2022 Build Tools or MSVC 14.44+ with Windows 11 SDK 10.0.26100+)
- CMake 3.20+ and Ninja
- Python 3.10+ (`numpy` and `Pillow` for end-to-end stereo verification)

### Building and testing

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Build artifacts under `build/bin/`:

- `DepthXR.addon64`. ReShade 6.x add-on (D3D11 + D3D12).
- `DepthXRHost.exe`. OpenXR zero-copy companion host.
- `depthxr_tests.exe`. Core math, IPC, HLSL compute, adaptive alignment, and live D3D11/D3D12 GPU interop test suite.
- `depthxr_mock_openxr.dll`. Khronos OpenXR 1.0 loopback runtime for headless testing.

### Style and safety rules

- **English-first repository**. Keep C++ code, identifiers, comments, commit messages, and technical docs in English. Update `README.zh-CN.md` whenever user-facing instructions change in `README.md`.
- **Anti-cheat respect**. Do not disable, bypass, or work around anti-cheat systems. Pull requests that weaken anti-cheat guards will be rejected.
- **Verify before submitting**. Run `ctest --test-dir build --output-on-failure` and keep `common/`, `addon/`, and `host/` free of compiler warnings.

## Reporting issues

Include the following in game-compatibility reports:

- Game title, graphics API (`D3D11` or `D3D12`), and resolution
- GPU model and driver version
- Headset and transport (for example, PICO Space Pro via PICO Connect DisplayPort Beta, Wi-Fi 7, or Virtual Desktop)
- Relevant `DepthXR` lines from `ReShade.log` and the output of `DepthXRHost.exe --probe`
