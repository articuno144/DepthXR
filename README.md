# DepthXR

Zero-copy GPU stereo 3D conversion and OpenXR streaming bridge for Windows PC games, targeting **PICO Space Pro** with an extensible headset backend API.

[English](README.md) | [简体中文](README.zh-CN.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D6.svg)](#requirements)
[![Graphics: DX11 / DX12](https://img.shields.io/badge/Graphics-DirectX%2011%20%7C%20DirectX%2012-107C10.svg)](#how-it-works)
[![OpenXR: 1.0 / 1.1](https://img.shields.io/badge/OpenXR-1.0%20%2F%201.1-purple.svg)](docs/ARCHITECTURE.md)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-ffdd00?logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/articuno144)

DepthXR converts 2D DirectX 11 and DirectX 12 games into stereoscopic 3D using hardware depth buffers. It delivers full-resolution left and right eye frames directly in VRAM to **PICO Space Pro** (3840x3552 Micro-OLED per eye, 36.5 PPD, 90 Hz) on a virtual floating or curved screen, without re-rendering game geometry twice or copying frames through system RAM.

---

## Stereo 3D captures

On a 2D monitor, view the top Left and Right pair with parallel or cross-eyed viewing, or use red-cyan glasses on the bottom-left anaglyph. The bottom-right quadrant plots measured horizontal disparity.

### 1. Native 4K open-world vista (`3840x2160` per eye, Unity SRP DX11, `96.0 px` span)
![4K open-world stereo 3D capture](docs/validation_assets/Endfield_OpenWorld_4K_Stereo.jpg)

### 2. Native 4K character close-up with hair and fur anti-ghosting (`3840x2160` per eye, `112.0 px` span)
![4K character close-up stereo 3D capture](docs/validation_assets/Endfield_Cutscene_4K_Stereo.jpg)

### 3. *It Takes Two* foreground and background separation (Unreal Engine 4 DX11, `58.0 px` span)
![It Takes Two stereo 3D capture](docs/validation_assets/It_Takes_Two_UE4_DX11.jpg)

### 4. *Journey* continuous dynamic lens alignment (Custom DX11, Standard-Z, `83.5 px` span)
![Journey stereo 3D capture](docs/validation_assets/Journey_DX11_Stereo.jpg)

---

## How it works

```mermaid
flowchart LR
    A["2D PC Game\n(DX11 / DX12)"] --> B["DepthXR.addon64\n(ReShade 6.x Add-on)\nDepth Capture + HLSL DIBR"]
    B -->|"Zero-Copy VRAM\nDXGI NT Handles + Shared Fence"| C["DepthXRHost.exe\n(GPU Adapter LUID Match)"]
    C --> D["IHeadsetBackend\n(PicoSpaceProOpenXRBackend)"]
    D -->|"OpenXR Quad / Cylinder\nLeft & Right Swapchains"| E["PICO Space Pro\n(PICO Connect / SteamVR\nor Virtual Desktop)"]
    D -.->|"Live Head Offset & IPD"| B
```

- **In-game stereo add-on (`DepthXR.addon64`)**. Native C++ ReShade 6.x add-on for 64-bit DirectX 11 and DirectX 12. It discovers hardware depth buffers automatically with 3-tier Reversed-Z / Standard-Z detection, active sub-viewport UV tracking (DRS/FSR), disparity-space adaptive Color-to-Depth lens alignment, copy-before-clear snapshots, 2D menu flatness guards, and near-clip HUD protection. Stereo synthesis runs in `cs_5_0` compute shaders with LDS-cached fused dual-eye warping, 2D isotropic + alpha-matting foreground dilation, fringe decontamination, and multi-layer-aware 2D inpainting (`~1.78 ms` total at native `3840x2160` per eye on an RTX 5090).
- **Zero-copy GPU IPC (`Local\DepthXR_IPC_v1`)**. A 3-slot triple-buffered ring passes DXGI NT shared texture handles and shared GPU fences (`ID3D11Fence` / `ID3D12Fence` with `D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS`) entirely inside VRAM. Non-stalling completed-frame pickup, `HIGH_PRIORITY_CLASS`, and `SetGPUThreadPriority(7)` prevent uncapped games from stalling OpenXR frame submission. Adapter LUID matching binds the host to the game's physical GPU without administrator privileges.
- **OpenXR companion host (`DepthXRHost.exe`)**. Links the Khronos OpenXR SDK (`XR_KHR_D3D11_enable`) and submits independent left and right swapchains via `XrCompositionLayerQuad` (default floating window) or `XR_KHR_composition_layer_cylinder` (`--curved-screen`). `xrLocateViews` feeds head position and IPD back to the game shader for window micro-parallax.
- **Extensible headset backends**. Ships with `PicoSpaceProOpenXRBackend` (`pico_space_pro`). Other headsets plug in through `IHeadsetBackend`, JSON `HeadsetProfile` files, or external C-ABI plugin DLLs (`--plugin <dll>`). See [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md).
- **Installer and anti-cheat guard (`tools/DepthXR.bat`)**. Scans Steam libraries, verifies 64-bit PE binaries, blocks kernel anti-cheat directories by default, records installed files in `.depthxr_manifest.json`, and restores backups on uninstall.

Full pipeline details and shader equations live in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

---

## Quick start

Both viewing modes share the same `DepthXR.addon64` in-game shader.

| Mode | Best for | Strengths | Trade-offs |
| :--- | :--- | :--- | :--- |
| **Mode A (SBS window)** | Virtual Desktop (built-in Half-SBS / Full-SBS toggle), Bigscreen, XREAL / Rokid 3D glasses, Vision Pro | No host process or OpenXR setup. Transparent passthrough window in Virtual Desktop. | Half-SBS halves horizontal resolution. PICO Connect desktop mirror has no built-in 3D SBS toggle (use Mode B). |
| **Mode B (Native 4K OpenXR)** | PICO Space Pro via PICO Connect or SteamVR | Auto-launches `DepthXRHost.exe` minimized with inherited privileges and exits when the game closes. On-demand OpenXR session keeps the headset free while idle. Full independent 4K per eye in VRAM with live head micro-parallax and IPD feedback. | Dark surround on runtimes without `XR_EXTX_overlay`. |

### Requirements

- Windows 10 or 11 (64-bit)
- DirectX 11.4 / DirectX 12 GPU (NVIDIA RTX, AMD RX, or Intel Arc)
- PICO Space Pro via PICO Connect (DisplayPort Beta or Wi-Fi 7) or SteamVR / Virtual Desktop, or any 3D-SBS display in Mode A
- Any 64-bit DirectX 11 or DirectX 12 offline / single-player game without kernel anti-cheat

### Install and run

1. Download **`DepthXR-v*-win64.zip`** from GitHub Releases and extract it, or build from source.
2. Double-click **`DepthXR.bat`** (`tools\DepthXR.bat` in a source checkout).
3. Select a detected Steam game (or click **Browse...** to pick a 64-bit `.exe`) and click **Install DepthXR**.
   The manager extracts the ReShade 6.8.0 Add-on runtime (`dxgi.dll`), copies `DepthXR.addon64`, registers `DepthXRHost.exe`, and installs a matching preset from `presets/`.
4. Launch the game.
   - **Mode A (SBS)**. Press **`F10`** in-game to select `Full-SBS` or `Half-SBS`, then enable 3D Side-by-Side mode in Virtual Desktop, Bigscreen, or your 3D glasses.
   - **Mode B (Native OpenXR)**. Launch the game normally from Steam or its launcher. `DepthXR.addon64` spawns `DepthXRHost.exe` minimized (`--floating-window --auto-exit --minimized`), acquires OpenXR only after the first game frame renders, and exits when the game closes.
   - To jump back into the 3D view after switching to PICO Connect Desktop, press global **`Ctrl + Alt + V`** (or **`F12`** in-game, or **`C`** in the Host window).
   - Default OpenXR output is a flat floating Quad window (`2.80 m` wide at `2.0 m`, eye-level and gaze-yaw anchored) with zero-flip UVs on PICO XR Runtime (`PICO Connect -> Lab -> Runtime -> OpenXR`) and automatic UV correction on SteamVR. Manual standby is available via `tools\Start_Host_Admin.bat`, and stuck SteamVR processes can be cleared with `tools\Reset_VR_Runtime.bat`.

### Controls

In-game hotkeys (`DepthXR.addon64`):

- **`Home`**. Open the ReShade overlay and switch to the **`DepthXR`** tab to tune separation, convergence plane, inpainting, HUD protection, virtual screen geometry (`0.8 - 6.0 m`), flip/swap flags, and depth buffer override, then click **Save Game Preset**.
- **`PageUp` / `PageDown`**. Resize the VR screen (`±0.20 m`, range `0.8 - 6.0 m`).
- **`Ctrl + Up` / `Ctrl + Down`**. Adjust VR screen height (`±0.08 m`).
- **`F9`**. Toggle stereo 3D synthesis.
- **`F10`**. Cycle local desktop preview (`Off` [default 2D] -> `Full-SBS` -> `Half-SBS` -> `Anaglyph` -> `Depth Map` -> `Disocclusion Mask`).
- **`F11`**. Recenter the VR screen to current eye height and gaze yaw.
- **`F12`** (or global **`Ctrl + Alt + V`**). Reconnect OpenXR and return to the 3D view.

Host console keys (`DepthXRHost.exe` window):

- **`+` / `-`** resize (`±0.20 m`), **`W` / `S`** height (`±0.08 m`), **`R`** recenter, **`C`** reconnect VR.
- **`X`** horizontal flip (`FlipX`), **`Y`** vertical flip (`FlipY`), **`E`** swap left and right eyes.

### Uninstall

Select the game in `DepthXR.bat` and click **Uninstall Selected**, or run:

```bat
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
```

All installed files are removed and any backed-up proxy DLL is restored.

---

## CLI reference

### `tools/depthxr_manager.py`

```bat
python tools\depthxr_manager.py scan
python tools\depthxr_manager.py install "C:\Path\To\Game.exe" [--proxy dxgi.dll]
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
python tools\depthxr_manager.py host [--backend pico_space_pro] [--flat-screen]
python tools\depthxr_manager.py gui
```

### `DepthXRHost.exe`

```bat
DepthXRHost.exe --list-backends
DepthXRHost.exe --probe
DepthXRHost.exe --backend pico_space_pro [--floating-window] [--curved-screen] [--auto-exit] [--minimized] [--eager-session] [--width 2.8] [--height-offset 0.0] [--flip-x | --no-flip-x] [--flip-y | --no-flip-y] [--swap-eyes] [--profile profiles\pico_space_pro.json] [--no-pose-feedback]
DepthXRHost.exe --plugin path\to\custom_headset.dll --backend custom_hmd
```

> **SteamVR + PICO Connect driver note**. If you installed SteamVR after PICO Connect and SteamVR reports *"Please plug in your VR headset"*, register PICO Connect's OpenVR driver once and restart SteamVR:
> ```bat
> "C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe" adddriver "C:\Program Files\PICO Connect TMP\openvr_driver"
> ```
> Without SteamVR, `DepthXRHost.exe` also auto-discovers PICO Connect's native OpenXR runtime (`PicoStreamingXRRuntime`).

---

## Verified real-game validation (RTX 5090)

DepthXR was validated end-to-end across **4 commercial PC games** spanning Unreal Engine 4, Unity, and a custom DX11 engine, across DirectX 11 and DirectX 12, at both 1080p and native 4K (`3840x2160` per eye).

| Game | Engine and API | Per-eye resolution | Depth capture | Add-on GPU time | Disparity span | Patch NCC | OpenXR layer | Result |
| :--- | :--- | :---: | :--- | :---: | :---: | :---: | :--- | :---: |
| **It Takes Two** | Unreal Engine 4 (DX11) | `1920x1080` | `2400x1352` Reversed-Z (31 draws) | `0.18 - 0.54 ms` @ 160 FPS | `58.0 px` (`-48` to `+10 px`) | `0.8061` | `XR_KHR_composition_layer_cylinder` | PASS |
| **Before Your Eyes** | Unity 3D (DX11) | `3840x2160` (4K) | `3840x2160` Reversed-Z (61 draws, `Aligned 1:1`) | `0.21 - 0.35 ms` @ 156 FPS | `84.0 px` (`-48` to `+36 px`) | `0.9123` | `XR_KHR_composition_layer_cylinder` | PASS |
| **Terra Nil** | Unity 3D (DX12) | `1920x1080` | `1920x1080` Reversed-Z (pre-clear copy, 120 draws) | `0.09 - 0.13 ms` @ 163 FPS | `68.0 px` (`-48` to `+20 px`) | `0.9287` | `XR_KHR_composition_layer_cylinder` | PASS |
| **Journey** | Custom Engine (DX11) | `1920x1080` | `1920x1080` Standard-Z (adaptive barrel lens `0.894/+0.078 -> 0.943/+0.054`) | `< 0.50 ms` @ 60 FPS | `83.5 px` (`-37` to `+47 px`) | 200% live zoom | `XrCompositionLayerQuad` | PASS |

Methodology, hardware details, and 2x2 verification sheets are documented in [docs/VALIDATION_REPORT.md](docs/VALIDATION_REPORT.md).

---

## Building from source

Prerequisites:

- Windows 10/11 (x64)
- MSVC C++20 (Visual Studio 2022 Build Tools or MSVC 14.44+ with Windows 11 SDK 10.0.26100+)
- CMake 3.20+ and Ninja

All C++ dependencies (`reshade` 6.8.0 headers, Khronos `OpenXR-SDK`, Dear `ImGui` 1.92.5-docking headers, `nlohmann/json`, `stb_image_write`) are vendored under `third_party/`.

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Build outputs in `build/bin/`:

- `DepthXR.addon64`. ReShade 6.x stereo 3D add-on (D3D11 + D3D12).
- `DepthXRHost.exe`. OpenXR companion host statically linked with Khronos OpenXR Loader.
- `depthxr_tests.exe`. 32-assertion unit, real-GPU D3D11/D3D12 interop, HLSL compute, and adaptive alignment test suite.
- `depthxr_mock_openxr.dll` + `depthxr_mock_openxr.json`. Headless Khronos OpenXR 1.0 loopback runtime for end-to-end testing.

---

## Extending to other headsets and roadmap

DepthXR implements **PICO Space Pro** (`pico_space_pro`) out of the box. Adding support for Apple Vision Pro, Meta Quest 3, Bigscreen Beyond, Play For Dream, or custom transports requires implementing `depthxr::IHeadsetBackend` or loading a C-ABI plugin DLL exporting `depthxr_register_backends_v1`. See [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md).

Planned for v1.1+:

- **OpenVR `IVROverlay` backend**. Full independent 4K zero-copy stereo textures rendered as a transparent, controller-draggable window over SteamVR Home and PICO passthrough.
- **Vulkan add-on engine**. Extend `IStereoDibrEngine` beyond D3D11 and D3D12 to native Vulkan games.

---

## Anti-cheat and safety notice

DepthXR loads through ReShade's Add-on API (`dxgi.dll` proxy + `DepthXR.addon64`) to read hardware depth buffers locally. Do not inject DepthXR into online competitive games or games protected by kernel anti-cheat systems (`AntiCheatExpert`, `EasyAntiCheat`, `BattlEye`, `Riot Vanguard`, `FACEIT`).

`depthxr_manager.py` scans game directories for known anti-cheat markers and refuses installation by default. Use DepthXR only with offline, single-player, and local co-op titles.

---

## Repository layout

```text
DepthXR/
├── common/                 # Shared IPC protocol, stereo math, DepthAligner, HeadsetProfile, IHeadsetBackend
├── addon/                  # DepthXR.addon64 (ReShade 6.x D3D11/D3D12 DIBR + HLSL compute + ImGui UI)
├── host/                   # DepthXRHost.exe (Zero-copy GPU consumer + PicoSpaceProOpenXRBackend)
├── tools/                  # Manager GUI/CLI (depthxr_manager.py, DepthXR.bat, release packager)
├── profiles/               # Headset JSON profiles (pico_space_pro.json)
├── presets/                # Bundled per-game stereo presets
├── tests/                  # Unit/GPU interop tests, mock OpenXR loopback runtime, stereo verifier
├── docs/                   # ARCHITECTURE.md, HEADSET_BACKENDS.md, VALIDATION_REPORT.md + assets
└── third_party/            # ReShade 6.8 headers, Khronos OpenXR SDK, ImGui headers, nlohmann/json, stb
```

## Support

If DepthXR is useful to you, you can support ongoing development here.

<a href="https://buymeacoffee.com/articuno144" target="_blank"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy Me A Coffee" height="45"></a>

---

## License

Licensed under the [MIT License](LICENSE). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for third-party attribution notices.
