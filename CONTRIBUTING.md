# Contributing to DepthXR

Contributions are welcome for bug reports, per-game depth presets, shader improvements, and VR/XR headset backends.

## Areas to contribute

1. **Per-game stereo presets (`presets/*.json`)**.
   Tune the game in the `DepthXR` tab of the ReShade overlay (`Home`) and click **Save Game Preset**. That writes `DepthXR.json` into the game folder. Copy it to `presets/<GameExecutableStem>.json`, remove `host_exe_path` (a path on your machine), and submit it.
2. **VR/XR headset backends**.
   DepthXR ships with `PicoSpaceProOpenXRBackend` (`pico_space_pro`) on top of `IHeadsetBackend` and `HeadsetBackendRegistry`. Read [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md) to add an in-tree backend or a plugin DLL (`depthxr_register_backends_v1`).
3. **Graphics engine and depth-tracker compatibility**.
   Improvements to D3D11/D3D12 depth heuristics, Vulkan support, MSAA depth resolve, or disocclusion inpainting are welcome.

## Development workflow

### Prerequisites

- Windows 10/11 (x64)
- MSVC with C++20 (Visual Studio 2022 Build Tools, tested with MSVC 14.44 and Windows 11 SDK 10.0.26100)
- CMake 3.20+ and Ninja
- Python 3.8+ for the manager, with `numpy` and `Pillow` for `tests/verify_e2e_stereo.py`

### Building and testing

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure -j 8
```

- The tests need a GPU, except those that `ctest --test-dir build -LE gpu` selects. CI runs that selection on every push. `depthxr_tests.exe --software-adapter` runs the whole core suite on the software rasterizer.
- The host cases load `depthxr_mock_openxr.dll` through `XR_RUNTIME_JSON` and pass `--expect-runtime`, so they stop instead of starting on a real headset. An elevated process ignores `XR_RUNTIME_JSON`, so run them from a normal shell.
- Every host case uses names of its own for the shared memory and the host's mutex (`DEPTHXR_INSTANCE`). The cases can run at the same time and beside a running game.
- The mock runtime can be told to fail with `DEPTHXR_MOCK_*` variables, for example `DEPTHXR_MOCK_LOSE_SESSION_AFTER=100`. The list is at the top of `tests/mock_openxr_runtime/mock_openxr_runtime.cpp`.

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
