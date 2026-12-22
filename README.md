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

On a 2D monitor, look at the top pair with parallel viewing (left picture for the left eye, since cross-eyed viewing turns near and far around), or use red-cyan glasses on the bottom-left anaglyph. The bottom-right quadrant shows where the two eyes differ.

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

- **In-game stereo add-on (`DepthXR.addon64`)**. A native C++ add-on for ReShade 6.x and 64-bit DirectX 11 and DirectX 12 games. It finds the game's depth buffer, works out whether depth is reversed, follows the viewport of a game with dynamic resolution, and copies the depth before the game clears it. When a lens effect bends the picture but not the depth, the depth aligner corrects for it. Compute shaders (`cs_5_0`) then shift the picture for both eyes in one pass, clean the fringes around foreground edges and fill the gaps from the background. Menus without 3D geometry stay flat, and a HUD drawn at the near plane stays on the screen.
- **Zero-copy GPU IPC**. Each eye has a ring of three textures in VRAM, shared with the host through NT handles and a GPU fence. The host takes the newest frame the GPU has finished and never waits for the game, so a game without a frame limit cannot hold up the headset. The host works on the GPU the game renders on and needs administrator rights only if the game has them.
- **OpenXR host (`DepthXRHost.exe`)**. Shows the two eye images on a virtual screen, either flat (`XrCompositionLayerQuad`, the default) or curved (`XR_KHR_composition_layer_cylinder`). Your head position goes back to the shader in the game, which shifts the picture a little as you move.
- **Headset backends**. Ships with `PicoSpaceProOpenXRBackend` (`pico_space_pro`). Other headsets can be added through `IHeadsetBackend`, in the source tree or as a plugin DLL (`--plugin <dll>`). See [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md).
- **Manager with an anti-cheat guard (`tools/DepthXR.bat`)**. Scans Steam libraries, accepts only 64-bit executables, refuses games with a known kernel anti-cheat by default, records the files it installs in `.depthxr_manifest.json`, and restores backups on uninstall.

The whole pipeline and the shader equations are described in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

---

## Quick start

Both viewing modes use the same `DepthXR.addon64` in the game.

| Mode | Best for | Strengths | Trade-offs |
| :--- | :--- | :--- | :--- |
| **Mode A (SBS window)** | Virtual Desktop (built-in side-by-side toggle), Bigscreen, XREAL / Rokid 3D glasses, Vision Pro | Needs no OpenXR. Transparent passthrough window in Virtual Desktop. | Each eye gets half of the window's width. PICO Connect desktop mirror has no built-in 3D SBS toggle (use Mode B). |
| **Mode B (OpenXR)** | PICO Space Pro via PICO Connect or SteamVR | Starts `DepthXRHost.exe` by itself, minimized, and ends it with the game. The headset stays free until a game renders. Each eye gets the game's full resolution, up to native 4K, with head micro-parallax. | Dark surround on runtimes that offer neither `XR_EXTX_overlay` nor alpha blending. |

### Requirements

- Windows 10 or 11 (64-bit)
- A GPU with DirectX 12 or DirectX 11 feature level 11_0. All tests so far ran on an NVIDIA RTX 5090.
- PICO Space Pro via PICO Connect (DisplayPort Beta or Wi-Fi 7) or SteamVR / Virtual Desktop, or any 3D-SBS display in Mode A
- Python 3.8 or newer with Tkinter for `DepthXR.bat` (the installer from python.org includes Tkinter)
- A 64-bit DirectX 11 or DirectX 12 game for offline / single-player use, without kernel anti-cheat

### Install and run

1. Download **`DepthXR-v*-win64.zip`** from GitHub Releases and extract it, or build from source.
2. Double-click **`DepthXR.bat`** (`tools\DepthXR.bat` in a source checkout).
3. Select a detected Steam game and click **Install DepthXR to Selected / Browse...**. With no game selected the button asks for a 64-bit `.exe`.
   The manager installs ReShade 6.8.0 with add-on support as `dxgi.dll`. It takes the ReShade installer from your Downloads folder or downloads it from reshade.me once. It also copies `DepthXR.addon64`, registers `DepthXRHost.exe`, and adds the matching preset from `presets/`. Settings you saved for that game are kept.
4. Launch the game.
   - **Mode A (SBS)**. Press **`Home`**, open the **`DepthXR`** tab, untick **Auto-Launch DepthXRHost When Game Starts** and click **Save Game Preset**. Otherwise the host takes the headset into an OpenXR session. Then press **`F10`** to switch the monitor to `Side-by-Side` and turn on Half-SBS in Virtual Desktop, Bigscreen, or your 3D glasses.
   - **Mode B (OpenXR)**. Launch the game normally from Steam or its launcher. The add-on starts the host, the host enters the headset once the game renders, and it exits when the game closes.
   - To return to the 3D view after switching to the PICO Connect desktop or leaving 3D from inside the headset, press **`Ctrl + Alt + V`** anywhere, **`F12`** in the game, or **`C`** in the host window.
   - The virtual screen is flat, `2.80 m` wide and `2.0 m` away, at your eye height and in the direction you look. The host corrects the mirrored picture of SteamVR by itself. With PICO's own runtime (`PICO Connect -> Lab -> Runtime -> OpenXR`) no correction is needed.

Helper scripts in `tools\`:

- `Start_Host_Admin.bat` starts a host with administrator rights that waits for games. You rarely need it, because the add-on starts the host with the rights of the game.
- `Switch_OpenXR_to_PICO.bat` makes PICO's runtime the OpenXR runtime of the whole system. It needs administrator rights and ends SteamVR.
- `Reset_VR_Runtime.bat` ends stuck SteamVR processes.

### Update

The add-on in a game and the host belong together. After you update DepthXR, close your games and install it again into each of them with `DepthXR.bat`. Release 1.0.3 changed the protocol between the two, so an add-on from 1.0.2 or older cannot reach a newer host. The host says so in its window.

### Controls

In-game hotkeys. They do nothing while the ReShade overlay is open.

- **`Home`**. Open the ReShade overlay. The **`DepthXR`** tab has the settings for separation, convergence, inpainting, HUD protection, the virtual screen, flipping and the depth buffer. **Save Game Preset** keeps them for this game in `DepthXR.json`.
- **`PageUp` / `PageDown`**. Resize the VR screen (`±0.20 m`, range `0.8 - 6.0 m`).
- **`Ctrl + Up` / `Ctrl + Down`**. Move the VR screen up or down (`±0.08 m`).
- **`F9`**. Turn stereo 3D on or off.
- **`F10`**. Change the picture on the monitor: `Off` (the plain game, the default), `Side-by-Side`, `Anaglyph`, `Depth Map`, `Disocclusion Mask`.
- **`F11`**. Recenter the VR screen to your eye height and the direction you look.
- **`F12`**. Reconnect and return to the 3D view. Starts the host if none is running.

Keys in the `DepthXRHost.exe` window:

- **`+` / `-`** resize (`±0.20 m`), **`W` / `S`** height (`±0.08 m`), **`R`** recenter, **`C`** reconnect VR.
- **`X`** horizontal flip, **`Y`** vertical flip, **`E`** swap left and right eyes.

### Uninstall

Close the game, select it in `DepthXR.bat` and click **Uninstall Selected**, or run:

```bat
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
```

This removes the files the manager added, including the settings saved for that game, and puts back a proxy DLL it replaced. A `DepthXR.json` that was there before the first install stays.

### Known limits

- **MSAA**. The add-on cannot read a multisampled depth buffer, so the picture stays flat. Turn MSAA off in the game. Other kinds of anti-aliasing work.
- **HDR**. Turn HDR off in the game. Colours brighter than white are only scaled down, not tone-mapped.
- **HUD without depth**. HUD elements that a game draws without writing depth follow the scene behind them.
- **One game at a time**. When two games with DepthXR run together, only the first one is shown in the headset.
- 32-bit games, Vulkan and OpenGL are not supported.

---

## CLI reference

### `tools/depthxr_manager.py`

```bat
python tools\depthxr_manager.py scan
python tools\depthxr_manager.py install "C:\Path\To\Game.exe" [--proxy dxgi.dll] [--allow-anticheat]
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
python tools\depthxr_manager.py host [--backend pico_space_pro]
python tools\depthxr_manager.py gui
```

`--allow-anticheat` installs into a game although the scan found an anti-cheat. That can get your account banned.

### `DepthXRHost.exe`

```bat
DepthXRHost.exe --list-backends
DepthXRHost.exe --probe
DepthXRHost.exe [--backend pico_space_pro] [--flat-screen | --curved-screen] [--width 2.8] [--height-offset 0.0] [--flip-x | --no-flip-x] [--flip-y | --no-flip-y] [--swap-eyes] [--no-pose-feedback] [--auto-exit] [--minimized] [--eager-session] [--profile profiles\pico_space_pro.json]
DepthXRHost.exe --plugin path\to\custom_headset.dll --backend custom_hmd
```

`--help` explains every option, including those for tests (`--dump-dir`, `--exit-after-frames`, `--exit-after-depth-frames`, `--timeout-sec`, `--no-register`, `--expect-runtime`). The curved screen can also be turned on in the `DepthXR` tab in the game.

| Exit code | Meaning |
| :-: | :--- |
| `0` | Success |
| `1` | `--probe` found no usable runtime |
| `2` | Bad command line, or a `--profile` file that cannot be read |
| `3` | The shared memory block could not be opened |
| `4` | `--timeout-sec` elapsed |
| `5` | `--expect-runtime` names another OpenXR runtime than the one in use |

> **SteamVR + PICO Connect driver note**. If you installed SteamVR after PICO Connect and SteamVR reports *"Please plug in your VR headset"*, register PICO Connect's OpenVR driver once and restart SteamVR:
> ```bat
> "C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe" adddriver "C:\Program Files\PICO Connect TMP\openvr_driver"
> ```
> When no OpenXR runtime is registered, `DepthXRHost.exe` uses PICO Connect's own runtime (`PicoStreamingXRRuntime`). A host with administrator rights cannot do that. Run `tools\Switch_OpenXR_to_PICO.bat` once in that case.

---

## Results in real games (RTX 5090)

Releases 1.0.0 to 1.0.2 were run in **4 commercial PC games** on Unreal Engine 4, Unity, and a custom DX11 engine, with DirectX 11 and DirectX 12, at 1080p and native 4K (`3840x2160` per eye). Release 1.0.3 has been tested with synthetic DirectX 11 and DirectX 12 games and a mock OpenXR runtime, not yet with these games or on a headset.

| Game | Engine and API | Per-eye resolution | Depth capture | Add-on CPU time | Disparity span | Patch NCC | OpenXR layer | Result |
| :--- | :--- | :---: | :--- | :---: | :---: | :---: | :--- | :---: |
| **It Takes Two** | Unreal Engine 4 (DX11) | `1920x1080` | `2400x1352` Reversed-Z (31 draws) | `0.18 - 0.54 ms` @ 160 FPS | `58.0 px` (`-48` to `+10 px`) | `0.8061` | `XR_KHR_composition_layer_cylinder` | PASS |
| **Before Your Eyes** | Unity 3D (DX11) | `3840x2160` (4K) | `3840x2160` Reversed-Z (61 draws, `Aligned 1:1`) | `0.21 - 0.35 ms` @ 156 FPS | `84.0 px` (`-48` to `+36 px`) | `0.9123` | `XR_KHR_composition_layer_cylinder` | PASS |
| **Terra Nil** | Unity 3D (DX12) | `1920x1080` | `1920x1080` Reversed-Z (pre-clear copy, 120 draws) | `0.09 - 0.13 ms` @ 163 FPS | `68.0 px` (`-48` to `+20 px`) | `0.9287` | `XR_KHR_composition_layer_cylinder` | PASS |
| **Journey** | Custom Engine (DX11) | `1920x1080` | `1920x1080` Standard-Z (adaptive barrel lens `0.894/+0.078 -> 0.943/+0.054`) | `< 0.50 ms` @ 60 FPS | `83.5 px` (`-37` to `+47 px`) | Checked by eye at 200% | `XrCompositionLayerQuad` | PASS |

Add-on CPU time is what the add-on costs the game's render thread per frame, not the GPU time of the shaders. On an RTX 5090 the shaders take 1.2 to 2.5 ms per frame at `3840x2160` per eye and 0.5 to 0.9 ms at `2560x1440`, measured on synthetic scenes with the default settings. The search for the disparity stopped at 48 px, so a span that begins at `-48 px` is a lower bound. The method, the hardware and all verification sheets are in [docs/VALIDATION_REPORT.md](docs/VALIDATION_REPORT.md).

---

## Building from source

Prerequisites:

- Windows 10/11 (x64)
- MSVC with C++20 (Visual Studio 2022 Build Tools, tested with MSVC 14.44 and Windows 11 SDK 10.0.26100)
- CMake 3.20+ and Ninja

All C++ dependencies (`reshade` 6.8.0 headers, Khronos `OpenXR-SDK`, Dear `ImGui` 1.92.5-docking headers, `nlohmann/json`, `stb_image_write`) are vendored under `third_party/`.

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure -j 8
```

The tests use a mock OpenXR runtime and never touch a connected headset. `ctest --test-dir build -LE gpu` runs only those that need neither a GPU nor a headset.

Build outputs in `build/bin/`:

- `DepthXR.addon64`. ReShade 6.x stereo 3D add-on (D3D11 + D3D12).
- `DepthXRHost.exe`. OpenXR host, statically linked with the Khronos OpenXR loader.
- `depthxr_tests.exe`. Tests of the profile code, D3D11/D3D12 sharing, the shaders and the depth aligner. `--software-adapter` runs them without a GPU.
- `depthxr_host_eye_image_test.exe`. Test that plays a game to `DepthXRHost.exe` and checks the pictures that reach the headset runtime.
- `depthxr_mock_openxr.dll` + `depthxr_mock_openxr.json`. Headless OpenXR 1.0 runtime for these tests.

---

## Extending to other headsets and roadmap

DepthXR is built for **PICO Space Pro** (`pico_space_pro`). The same backend speaks standard OpenXR, so another headset with a Windows OpenXR runtime that supports `XR_KHR_D3D11_enable` should work with it, but none has been tested. A headset that needs its own SDK or transport needs a backend of its own that implements `depthxr::IHeadsetBackend`, in the source tree or in a plugin DLL that exports `depthxr_register_backends_v1`. See [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md).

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
