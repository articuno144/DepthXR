# DepthXR

**Zero-copy GPU Stereo 3D Conversion & OpenXR Streaming Bridge for PC Games -> PICO Space Pro (and Extensible VR/XR Headsets)**

[English](README.md) | [简体中文](README.zh-CN.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D6.svg)](#requirements)
[![Graphics: DX11 / DX12](https://img.shields.io/badge/Graphics-DirectX%2011%20%7C%20DirectX%2012-107C10.svg)](#architecture)
[![OpenXR: 1.0 / 1.1](https://img.shields.io/badge/OpenXR-1.0%20%2F%201.1-purple.svg)](docs/ARCHITECTURE.md)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-ffdd00?logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/articuno144)

DepthXR turns ordinary 2D DirectX 11 and DirectX 12 PC games into crisp, low-latency **stereoscopic 3D** and delivers full-resolution independent Left & Right eye frames straight to your **PICO Space Pro** (3840x3552 Micro-OLED per eye, 36.5 PPD, 90 Hz) on a virtual floating or curved IMAX-style cinema screen — **without re-rendering the game twice and without CPU frame readback**.

---

## Live Stereo 3D Showcase (Real Game Captures)

> Tip: Put on red-cyan 3D glasses for the bottom-left **Anaglyph**, or cross/relax your eyes on the top **Left / Right** pair to preview the real stereo depth directly on a 2D monitor!

### 1. Native 4K Open-World Vista (`3840x2160` per eye — Unity SRP DX11, `96.0 px` stereo span)
![4K Open-World Stereo 3D Showcase](docs/validation_assets/Endfield_OpenWorld_4K_Stereo.jpg)

### 2. Native 4K Close-Up Characters — Fine Hair & Fur Anti-Ghosting (`3840x2160` per eye, `112.0 px` stereo span)
![4K Close-Up Characters Stereo 3D Showcase](docs/validation_assets/Endfield_Cutscene_4K_Stereo.jpg)

### 3. *It Takes Two* — Deep 3D Foreground/Background Separation (Unreal Engine 4 DX11, `58.0 px` stereo span)
![It Takes Two Stereo 3D Showcase](docs/validation_assets/It_Takes_Two_UE4_DX11.png)

### 4. *Journey* — Continuous Dynamic Lens Auto-Alignment (Custom DX11, Standard-Z, `83.5 px` stereo span)
![Journey Stereo 3D Showcase](docs/validation_assets/Journey_DX11_Stereo.jpg)

---

## Key Highlights

- **Single-Pass GPU Stereo 3D (`DepthXR.addon64`)**:
  - Native C++ ReShade 6.x Add-on supporting both **DirectX 11** and **DirectX 12** (64-bit).
  - Automatic hardware depth-buffer discovery with **3-tier Reversed-Z / Standard-Z auto-detection**, **active sub-viewport UV tracking** (DRS/FSR), **continuous adaptive Color-to-Depth UV alignment** (auto-tracks dynamic FOV radial lens distortion and overscan crops in disparity space while locking 1:1 games with zero false positives), mid-frame **copy-before-clear** depth preservation, **2D menu/splash auto-flatness**, and **near-clip HUD protection**.
  - 4-pass HLSL Compute Shader (`cs_5_0`) pipeline featuring **LDS-cached fused dual-eye continuous-surface epipolar warping** (`[64, 1, 1]` on-chip SRAM tile caching), **2D isotropic + alpha-matting fur/hair/glass foreground dilation**, **background-edge fringe decontamination**, and **multi-layer-aware 2D zero-comb disocclusion inpainting**.
  - Ultra-low GPU overhead: **`~1.78 ms`** total across all 3 stereo passes at full native **4K (`3840x2160` per eye)** on an NVIDIA GeForce RTX 5090.
- **Zero-Copy Triple-Buffered Cross-Process GPU IPC (`Local\DepthXR_IPC_v1`)**:
  - Passes Left & Right eye textures entirely inside VRAM via a **3-slot triple-buffered ring** of **DXGI NT Shared Handles** + **Shared GPU Fences** (`ID3D11Fence` / `ID3D12Fence` with `D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS`).
  - **Non-stalling completed-frame pickup** + **`HIGH_PRIORITY_CLASS`** + **`SetGPUThreadPriority(7)`** prevent uncapped high-FPS games from stalling OpenXR `xrEndFrame` / PICO NVENC — keeping VR locked at full headset refresh rate (`72 / 90 Hz`).
  - Automatic GPU adapter LUID matching for multi-GPU PCs (dGPU + iGPU + virtual displays) — no Administrator privileges required.
- **Native OpenXR Curved Virtual Cinema (`DepthXRHost.exe`)**:
  - Built on the official Khronos OpenXR SDK (`XR_KHR_D3D11_enable`), submitting independent Left & Right swapchains directly via **`XR_KHR_composition_layer_cylinder`** (with automatic `XrCompositionLayerQuad` flat-screen fallback).
  - Live `xrLocateViews` head-pose & IPD feedback back into the game shader for subtle window-like **micro-parallax**.
- **Extensible VR Headset Architecture**:
  - Ships with **`PicoSpaceProOpenXRBackend`** (`pico_space_pro`) as its primary VR headset implementation.
  - Clean `IHeadsetBackend` interface, `HeadsetBackendRegistry`, JSON `HeadsetProfile`, and C-ABI external plugin loader (`--plugin <dll>`) make adding other headsets straightforward ([docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md)).
- **One-Click Manager & Anti-Cheat Safety Guard (`tools/DepthXR.bat`)**:
  - Auto-scans Steam libraries, validates x64 PE binaries, **blocks kernel anti-cheat games by default** (`AntiCheatExpert`, `EasyAntiCheat`, `BattlEye`, `Vanguard`, `FACEIT`, etc.), tracks every installed file in `.depthxr_manifest.json`, and cleanly restores backups on uninstall.

---

## Architecture Overview

```mermaid
flowchart LR
    A["2D PC Game\n(DX11 / DX12)"] --> B["DepthXR.addon64\n(ReShade 6.x Add-on)\nDepth Capture + 4-Pass HLSL DIBR"]
    B -->|"Zero-Copy VRAM\nDXGI NT Handles + Shared Fence"| C["DepthXRHost.exe\n(GPU Adapter LUID Match)"]
    C --> D["IHeadsetBackend\n(PicoSpaceProOpenXRBackend)"]
    D -->|"XR_KHR_composition_layer_cylinder\nLeft & Right Swapchains"| E["PICO Space Pro\n(PICO Connect DP Beta / Wi-Fi 7\nor Virtual Desktop)"]
    D -.->|"Live Head Offset & IPD"| B
```

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the full technical design, shader equations, and synchronization diagrams.

---

## Quick Start (End Users) — Two Streaming Modes

Choose the mode that best fits your setup (both use the exact same `DepthXR.addon64` in-game stereo shader):

| Mode | Best For | Pros | Trade-offs |
| :--- | :--- | :--- | :--- |
| **Mode A — Zero-Friction SBS Floating Window (Virtual Desktop / 3D Glasses / Vision Pro)** | **Virtual Desktop** (has built-in Half-SBS / Full-SBS toolbar button), Bigscreen, XREAL / Rokid 3D glasses, Vision Pro (Moonlight/ALVR) | No companion host needed, no OpenXR/UAC setup, **transparent passthrough floating window in Virtual Desktop**, works across platforms | Half-SBS halves horizontal resolution; **native PICO Connect desktop mirror does NOT include a 3D SBS toggle** (use Mode B for PICO Connect) |
| **Mode B — Native Full-4K Zero-Copy OpenXR (`DepthXRHost.exe`)** | **PICO Space Pro** maximum sharpness & low latency | **Zero-click auto-launch** (just start the game normally — `DepthXR.addon64` spawns `DepthXRHost.exe` minimized with inherited privileges & auto-exits when you quit), **on-demand OpenXR session** (never turns headset black while idle), **full independent 4K per eye** in VRAM, live `xrLocateViews` head micro-parallax & IPD feedback | Dark cinema surround on runtimes without `XR_EXTX_overlay` |

### 1. Requirements
- **OS**: Windows 10 / 11 (64-bit)
- **GPU**: DirectX 11.4 / DirectX 12 capable GPU (NVIDIA RTX / AMD RX / Intel Arc)
- **Headset**: **PICO Space Pro** via **PICO Connect** (DisplayPort Beta / Wi-Fi 7) or **SteamVR / Virtual Desktop** — or any 3D-SBS capable headset/glasses in Mode A
- **Game**: Any 64-bit DirectX 11 or DirectX 12 single-player / non-anti-cheat game

### 2. One-Click Install & Play (Zero Compilation!)
1. Download the latest **`DepthXR-v*-win64.zip`** from **GitHub Releases** and extract it anywhere (or build from source below).
2. Double-click **`DepthXR.bat`** (or `tools\DepthXR.bat` if running from source).
3. Select a detected Steam game (or click **Browse...** to choose any 64-bit `.exe`) and click **Install DepthXR**.
   - DepthXR automatically extracts the official ReShade 6.8.0 Add-on runtime (`dxgi.dll`), installs `DepthXR.addon64`, registers `DepthXRHost.exe`, and applies a matching preset from `presets/`.
4. Pick your viewing mode:
   - **Mode A (SBS Floating Window — Virtual Desktop / 3D Glasses)**: Simply launch the game, press **`F10`** to cycle to `Full-SBS` or `Half-SBS`, and enable 3D Side-by-Side mode in **Virtual Desktop's** desktop toolbar (or your 3D glasses / Bigscreen). *(Note: PICO Connect's built-in 2D Desktop mirror does not provide an SBS 3D toggle — use Mode B below when streaming via PICO Connect.)*
   - **Mode B (Native Full-4K Zero-Copy OpenXR — Zero-Click Auto-Launch!)**: **Just launch the game normally** from Steam or its launcher!
     - `DepthXR.addon64` automatically launches `DepthXRHost.exe` minimized in the background (`--floating-window --auto-exit --minimized`), inheriting the game's exact privilege level (**no `.bat` script and no extra UAC prompt**), and cleanly releases the VR headset and exits the instant you close the game.
     - **No black screen while waiting**: `DepthXRHost.exe` uses an **on-demand OpenXR session** — your headset stays on your normal PICO desktop/passthrough until the game renders its first frame, and drops straight back when the game closes.
     - **Instant Return-to-3D after switching to PICO Connect Desktop**: Press global **`Ctrl + Alt + V`** from anywhere on PICO Connect Desktop (or **`F12`** in-game / **`C`** in the Host window) to immediately jump straight back into the DepthXR 3D cinema view.
     - Defaults to a crisp **flat floating Quad window (`2.80 m` wide at `2.0 m`, eye-level & gaze-yaw auto-anchored)** with native zero-flip UVs on **PICO XR Runtime** (`PICO Connect -> Lab -> Runtime -> OpenXR`) and automatic UV correction on SteamVR. *(Manual standby mode is still available via `tools\Start_Host_Admin.bat`; if SteamVR ever freezes, run `tools\Reset_VR_Runtime.bat`.)*

### 3. In-Game & Host Live Controls
**In-Game Hotkeys (`DepthXR.addon64`)**:
- **`Home`**: Open the ReShade overlay and switch to the **`DepthXR`** tab to tune Stereo Separation, Convergence Plane, Disocclusion Inpainting, HUD Protection, Virtual Screen Width (`0.8 – 6.0 m`), Distance, Height Offset, Horizontal/Vertical Flip, Swap Eyes, and Depth Buffer override — then click **Save Game Preset**.
- **`PageUp` / `PageDown`**: Grow or shrink the VR virtual screen size live (`±0.20 m`, range `0.8 – 6.0 m`).
- **`Ctrl + Up` / `Ctrl + Down`**: Raise or lower the VR screen height live (`±0.08 m`).
- **`F9`**: Toggle Stereo 3D synthesis on/off.
- **`F10`**: Cycle optional local monitor preview (`Off` [default clean 2D desktop] -> `Full-SBS` -> `Half-SBS` -> `Anaglyph` -> `Depth Map` -> `Disocclusion Mask`).
- **`F11`**: Recenter the virtual cinema screen directly in front of your current eye height & gaze direction.
- **`F12`** *(or global **`Ctrl + Alt + V`** from PICO Connect Desktop)*: Reconnect OpenXR & jump straight back into the DepthXR 3D view.

**Host Console Live Keys (`DepthXRHost.exe` window — instant, no restart)**:
- **`+` / `-`**: Resize virtual screen (`±0.20 m`) | **`W` / `S`**: Adjust vertical height (`±0.08 m`) | **`R`**: Recenter to current eye level & gaze | **`C`**: Reconnect VR / Return to 3D
- **`X`**: Toggle Horizontal Flip (`FlipX`) | **`Y`**: Toggle Vertical Flip (`FlipY`) | **`E`**: Swap Left/Right eyes

### 4. Clean Uninstall
Select the game in `DepthXR.bat` and click **Uninstall Selected**, or run:

```bat
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
```

All installed files are removed and any original proxy DLL backup is automatically restored.

---

## CLI Reference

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

> **Tip (SteamVR + PICO Connect Driver Registration)**: If you installed SteamVR *after* PICO Connect and SteamVR reports *"Please plug in your VR headset"*, register PICO Connect's OpenVR driver once via:
> ```bat
> "C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe" adddriver "C:\Program Files\PICO Connect TMP\openvr_driver"
> ```
> Then restart SteamVR. Alternatively, `DepthXRHost.exe` also auto-discovers PICO Connect's native OpenXR runtime (`PicoStreamingXRRuntime`) without SteamVR.

---

## Verified Real-Game Validation (RTX 5090)

DepthXR has been verified end-to-end across **3 distinct commercial PC games** spanning **Unreal Engine 4 & Unity**, **DirectX 11 & DirectX 12**, and **1080p & Full 4K (`3840x2160` per eye)** through the complete live pipeline (`ReShade 6.8.0` -> `DepthXR.addon64` -> Zero-Copy DXGI IPC -> `DepthXRHost.exe` -> Official Khronos OpenXR Loader -> `PicoSpaceProOpenXRBackend` Cylinder Layer):

| Game | Engine & API | Per-Eye Resolution | Depth Capture Mode | Add-on GPU Time | Measured Stereo Disparity Span | Stereo Patch NCC | OpenXR Layer | Status |
| :--- | :--- | :---: | :--- | :---: | :---: | :---: | :--- | :---: |
| **It Takes Two** | Unreal Engine 4 (DX11) | `1920x1080` | `2400x1352` Reversed-Z (31 draws) | `0.18 – 0.54 ms` @ 160 FPS | **`58.0 px`** (`-48` to `+10 px`) | `0.8061` | `XR_KHR_composition_layer_cylinder` | **PASS** |
| **Before Your Eyes** | Unity 3D (DX11) | **`3840x2160` (4K)** | `3840x2160` Reversed-Z (61 draws, `Aligned 1:1`) | `0.21 – 0.35 ms` @ 156 FPS | **`84.0 px`** (`-48` to `+36 px`) | `0.9123` | `XR_KHR_composition_layer_cylinder` | **PASS** |
| **Terra Nil** | Unity 3D (**DX12**) | `1920x1080` | `1920x1080` Reversed-Z (**pre-clear copy**, 120 draws) | `0.09 – 0.13 ms` @ 163 FPS | **`68.0 px`** (`-48` to `+20 px`) | `0.9287` | `XR_KHR_composition_layer_cylinder` | **PASS** |
| **Journey** | Custom Engine (DX11) | `1920x1080` | `1920x1080` **Standard-Z** (**adaptive barrel lens `0.894/+0.078 -> 0.943/+0.054`**) | `< 0.50 ms` @ 60 FPS | **`83.5 px`** (`-37` to `+47 px`) | Verified 200% zoom | `XrCompositionLayerQuad` | **PASS** |

Full verification methodology, hardware details, and 2x2 visual contact sheets (Left Eye | Right Eye / Red-Cyan Anaglyph | Disparity Heatmap) are documented in [docs/VALIDATION_REPORT.md](docs/VALIDATION_REPORT.md).

---

## Building From Source

### Prerequisites
- Windows 10/11 (x64)
- MSVC C++20 (Visual Studio 2022 Build Tools or MSVC 14.44+ with Windows 11 SDK 10.0.26100+)
- CMake 3.20+ and Ninja

All C++ dependencies (`reshade` 6.8.0 headers, Khronos `OpenXR-SDK`, Dear `ImGui` 1.92.5-docking, `nlohmann/json`, `stb_image_write`) are vendored under `third_party/`.

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Build outputs are placed cleanly in `build/bin/`:
- `DepthXR.addon64` — ReShade 6.x Stereo 3D Add-on (D3D11 + D3D12)
- `DepthXRHost.exe` — Standalone OpenXR Companion Host (statically linked with Khronos OpenXR Loader)
- `depthxr_tests.exe` — 32-assertion unit + real-GPU D3D11/D3D12 interop, HLSL compute, and adaptive depth-alignment test suite
- `depthxr_mock_openxr.dll` + `depthxr_mock_openxr.json` — Headless Khronos OpenXR 1.0 loopback runtime for E2E testing

---

## Extending to Other VR/XR Headsets & Roadmap

While DepthXR currently ships with **PICO Space Pro** (`pico_space_pro`) as its dedicated VR headset backend, adding support for Apple Vision Pro, Meta Quest 3, Bigscreen Beyond, Play For Dream, or custom streaming transports only requires implementing `depthxr::IHeadsetBackend` or dropping in a C-ABI plugin DLL exporting `depthxr_register_backends_v1`.

Read the complete developer guide: [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md).

**Roadmap (v1.1+)**:
- **OpenVR `IVROverlay` Backend**: Combine full independent 4K zero-copy stereo textures with a true transparent, controller-draggable floating 3D window on top of SteamVR Home and PICO passthrough.
- **Vulkan Add-on Engine**: Extend `IStereoDibrEngine` beyond D3D11/D3D12 to native Vulkan games.

---

## Anti-Cheat & Safety Notice

DepthXR uses ReShade's Add-on API (`dxgi.dll` proxy + `DepthXR.addon64`) to read hardware depth buffers locally. **Do NOT inject DepthXR into online competitive games or games protected by kernel-level anti-cheat** (such as `AntiCheatExpert`, `EasyAntiCheat`, `BattlEye`, `Riot Vanguard`, `FACEIT`, etc.).

`depthxr_manager.py` automatically scans game directories for known anti-cheat markers and **refuses installation by default** to protect your accounts. DepthXR is designed exclusively for offline, single-player, and local co-op experiences.

---

## Repository Layout

```text
DepthXR/
├── common/                 # Shared IPC protocol, stereo math, HeadsetProfile, IHeadsetBackend API
├── addon/                  # DepthXR.addon64 (ReShade 6.x D3D11/D3D12 DIBR + HLSL compute + ImGui UI)
├── host/                   # DepthXRHost.exe (Zero-copy GPU consumer + PicoSpaceProOpenXRBackend)
├── tools/                  # One-click manager GUI/CLI (depthxr_manager.py, DepthXR.bat)
├── profiles/               # Headset JSON profiles (pico_space_pro.json)
├── presets/                # Bundled per-game stereo presets
├── tests/                  # Unit/GPU interop tests, mock OpenXR loopback runtime, stereo verifier
├── docs/                   # ARCHITECTURE.md, HEADSET_BACKENDS.md, VALIDATION_REPORT.md + assets
└── third_party/            # ReShade 6.8 headers, Khronos OpenXR SDK, ImGui, nlohmann/json, stb
```

## Support DepthXR

If DepthXR brings your favorite PC games to life in stereo 3D on PICO Space Pro (or helps your XR development), consider buying me a coffee!

<a href="https://buymeacoffee.com/articuno144" target="_blank"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy Me A Coffee" height="45"></a>

---

## License

Licensed under the [MIT License](LICENSE). See `LICENSE` for third-party attribution notices.
