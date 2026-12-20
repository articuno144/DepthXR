# Changelog

All notable changes to **DepthXR** will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.0.2] - 2026-12-20

### Added & Fixed (Universal Dynamic Depth Alignment, Stability & Ghosting Elimination)
- **Continuous Adaptive Color-to-Depth Alignment (`DepthAligner` + `CS_DownsampleAlign`)**:
  - Added 3-tier Standard-Z / Reversed-Z auto-detection and D3D11/D3D12 active sub-viewport UV tracking (`on_bind_viewports`) for DRS/FSR games.
  - Encoded `CS_DownsampleAlign` depth in hyperbolic disparity space (`EncodeNormalizedDisparity`, sharing `kDisparityDepthOffset = 0.08f` with `ComputeDisparityPx`), lifting foreground-vs-terrain contrast in 8-bit `R8G8_UNORM` by ~17x (`2/255 -> 35/255`).
  - Upgraded `DepthAligner` to oriented gradient alignment (`eC * |dot(nC, vD)|`), viewport-preserving optical lens bounds (`preserves_viewport_framing`), and continuous multi-frame adaptive tracking (`should_sample`), so games whose radial post-FX lens distortion shifts with camera FOV (e.g. *Journey* transitioning from `0.894/+0.078` on the title screen to `0.943/+0.054` in gameplay) track smoothly without splitting foreground characters while 1:1 aligned games (*Before Your Eyes*, *It Takes Two*, *Stray*) lock cleanly to `Aligned (1:1)` with zero false positives.
- **Grazing-Angle Continuous Surface Span Fix (`CS_StereoSynthesize`)**:
  - Raised the continuous-surface interpolation span cap from `2.25 px` to `3.75 px` when adjacent depth delta is small (`< 0.025`), preventing 1-pixel detached silhouette slivers along curved foreground edges without stretching real depth discontinuities.
- **Loader-Lock Safe Process Detach (`dllmain.cpp`)**:
  - Guarded `DLL_PROCESS_DETACH` cleanup with `if (lpvReserved == nullptr)` so UE4/DX11 titles no longer hit `ucrtbase.dll` `0xc0000409` during OS process teardown.
- **Color-Guided Alpha-Matting Fur / Hair / Glass Snapping + 2D Isotropic Dilation (`CS_PrepareDepth`)**:
  - Upgraded Pass 1 foreground dilation from 1D horizontal-only to a **2D circular/octagonal kernel** (`dx, dy`) so horizontal and diagonal silhouettes (curved caps, shoulders, foliage) no longer leave 1–2 px TAA fringes at background depth.
  - Bound source game color (`t1`) into Pass 1 across both **D3D11** and **D3D12** engines to detect dense translucent fur, hair, and glass (`>= 62%` foreground opacity with midpoint spatial continuity) extending `3–9 px` outside the opaque hardware depth buffer, snapping them to foreground depth so they move with the character instead of detaching into the background.
- **Foreground-Only Cliff Point-Splatting (`CS_StereoSynthesize`)**:
  - Stopped point-splatting the background side of depth-discontinuity cliffs (which carries TAA/bloom color bleed from the foreground object), and widened the epipolar search cap from `68` to `96 px` while penalizing high-edge pixels in the fallback seed.
- **Alpha-Matting Fringe Decontamination & 2D Zero-Comb Epipolar Inpainting (`CS_TemporalInpaint`)**:
  - Added fast O(1)-guarded **Background-Edge Fringe Decontamination** (`1..14 px` touching a disocclusion hole rim; `98%+` of the frame early-outs untouched at native 4K sharpness) using linear alpha-matting projection (`c = alpha * fg + (1 - alpha) * bg`) against both rim and interior foreground colors to cleanly erase detached wispy fur outlines, foreground DoF bokeh halos, and post-process bloom rings while preserving unrelated sharp background details.
  - Upgraded hole filling to **112-px coarse-to-fine ray marching**, dynamic **fringe-skipping anchor selection** (`+3..15 px` automatically skips detached fur/bloom without manual tuning), and a **15-tap distance-adaptive 2D vertical-consensus + color-outlier-rejected patch** — completely eliminating single-scanline horizontal comb/zebra striping.
  - Eliminated the 8% fallback ghost leak (`inpaint_strength` default raised to `1.0`, `temporal_blend` default `0.0`), and added a dual-eye GPU fur/bloom/comb-striping + multi-layer cloth regression test to `ctest`.
- **Zero-Stutter Triple-Buffered IPC, High WDDM GPU Priority & 4K LDS Pass 2 Fusion**:
  - Rewrote `CS_StereoSynthesize` (`Pass 2`) with `[numthreads(64, 1, 1)]` cooperative **`groupshared` LDS scanline caching** (`4 KB` on-chip SRAM) and **fused single-loop Left+Right eye search**, cutting global depth reads by ~60× and slashing 4K stereo synthesis GPU time by >50% (`~1.78 ms` total for all 3 passes at native `3840×2160` even under 98% GPU load).
  - Upgraded cross-process GPU IPC to a **3-slot triple-buffered ring (`kRingSlots = 3`, protocol v2)** with **non-stalling completed-frame pickup** (`ID3D11Fence::GetCompletedValue()`): when an uncapped 120 FPS game saturates the GPU queue, `DepthXRHost` immediately submits the already-completed preceding slot (`0 ms` fence wait) instead of stalling OpenXR `xrEndFrame` / PICO NVENC `WaitCopyFence` for 10–30 ms.
  - Elevated `DepthXRHost` to `HIGH_PRIORITY_CLASS` + `IDXGIDevice::SetGPUThreadPriority(7)` and flushed the D3D11 swapchain copy immediately before `xrEndFrame` so VR stays locked at full headset refresh rate (`72 / 90 Hz`).
- **Multi-Layer Cloth/Close-Object Depth-Stop & Instant Return-to-3D Reconnect**:
  - Updated Pass 3 (`Pass A`) to stop at the first continuous occluded layer (`>= 8 px` wide, strictly deeper than `fgAlpha`) instead of over-scanning 112 px past a midground leg/wall into distant sky, eliminating far-background bleed on flowing cloth hems and layered close objects.
  - Added 1-click / 1-key **Return to 3D / Reconnect VR** via in-game **`F12`**, global Windows hotkey **`Ctrl+Alt+V`** (works straight from PICO Connect Desktop without focusing the game), ReShade ImGui button, and Host console **`C`** key — cleanly recreating the OpenXR session after PICO Connect stops streaming on VR-to-Desktop switch.

## [1.0.1] - 2026-12-19

### Changed & Fixed (Real PICO Space Pro Hardware Validation)
- **Warped-Depth Background-Only Inpainting & Floating Stereo Window (`stereo_dibr.hlsl`)**:
  - Packed warped eye linear depth directly into the intermediate eye alpha channel (`0.0` = hole, `0.10..1.00` = warped depth) so Pass 3 (`CS_TemporalInpaint`) strictly filters out foreground silhouettes when filling disocclusion gaps — eliminating faint foreground double-edges around characters, hair, and fine foliage with zero extra VRAM.
  - Replaced wide-window farthest-pixel seeding with nearest-background-side seeding and added 3.2% Floating Stereo Window left/right border feathering to keep edge HUD icons clean and unclipped.
- **Zero-Click Companion Host Auto-Launch & On-Demand OpenXR Session**:
  - `DepthXR.addon64` now automatically launches `DepthXRHost.exe` minimized (`--floating-window --auto-exit --minimized`) on the first rendered frames if no host is running, inheriting the game's exact privilege level (no extra `.bat` click or UAC prompt) and auto-resolving via `DepthXR.json`, local directory, or `HKCU\Software\DepthXR\HostPath`.
  - `DepthXRHost.exe` now acquires OpenXR **on-demand** only when a game is actively rendering and releases it cleanly the instant the game exits — eliminating the confusing pitch-black VR screen before game launch and after game exit (use `--eager-session` for legacy behavior).
  - Added single-instance mutex (`Local\DepthXR_Host_SingleInstance_v1`), automatic **SteamVR `SteamVR_Namespace` deadlock detection & self-healing** (probes pipe in `< 1 ms` when healthy; auto-resets hung `vrserver` before `xrCreateInstance` can freeze), live auto-fading in-game HUD status toast (`reshade_overlay`), fast non-destructive `Start_Host_Admin.bat`, and separate `tools/Reset_VR_Runtime.bat` recovery helper.
- **Eye-Level & Gaze-Yaw Auto-Anchoring**: `PicoSpaceProOpenXRBackend` now waits for `XR_SESSION_STATE_FOCUSED` with a valid non-zero tracked head pose (`XR_VIEW_STATE_POSITION_VALID_BIT`) before anchoring, initializes seated eye-height fallback (`1.35 m`), computes the user's horizontal gaze yaw (`recenter_yaw_`), rotates the Quad/Cylinder to face directly back at the viewer, and automatically re-anchors whenever the headset enters `FOCUSED` or a game connects — eliminating floor-level screen placement.
- **Bit-Exact GPU `FlipX` + `FlipY` & `SwapEyes`**: Upgraded the D3D11 compute orientation shader to support independent horizontal (`FlipX`) and vertical (`FlipY`) zero-gamma-shift flips plus left/right eye swap (`--flip-x`/`--no-flip-x`, `--flip-y`/`--no-flip-y`, `--swap-eyes`), controllable live via ImGui or instant console hotkeys (`X` / `Y` / `E`).
- **Larger Default Virtual Screen & Live Resizing / Height Controls**: Raised default flat floating Quad width from `1.65 m` to **`2.80 m`** at `2.0 m` (`0.8 – 6.0 m` range) and added live zero-restart resizing & vertical height adjustment via in-game hotkeys (`PageUp`/`PageDown` resize, `Ctrl+Up`/`Ctrl+Down` height, `F11` recenter), ReShade ImGui sliders, and Host console keys (`+`/`-`, `W`/`S`, `R`).
- **Console QuickEdit Freeze Guard**: Disabled Windows Console `ENABLE_QUICK_EDIT_MODE` on startup so clicking the Host window never silently pauses the OpenXR render loop.
- **Flat Floating Spatial Window Default**: Switched default OpenXR composition layer from curved Cylinder to flat `XrCompositionLayerQuad` to eliminate SteamVR's D3D11 `XR_KHR_composition_layer_cylinder` per-eye glitch (`--curved-screen` remains available as opt-in).
- **Native PICO OpenXR Auto-Discovery**: `DepthXRHost.exe` now auto-detects `C:\Program Files\PICO Streaming Service\openxr_runtime_pc\PicoStreamingXRRuntime\picostreaming-openxr.json` when no system OpenXR runtime is registered in the Windows registry.
- **Continuous 90 Hz OpenXR Frame Pumping & Overlay/Passthrough Negotiation**: Host continuously pumps `xrPollEvent` / `xrWaitFrame` / `xrEndFrame` so real runtimes transition cleanly to `XR_SESSION_STATE_FOCUSED`, avoids redundant `CopyResource` between game frames, and automatically probes `XR_EXTX_overlay` + `XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND`.
- **Dual-Device Depth Isolation**: `DepthTracker` now tags tracked depth buffers and pre-clear snapshots by owning `reshade::api::device*`, preventing cross-device handle confusion in games running alongside multi-device add-ons (e.g., RenoDX / DLSS neural rendering).
- **Dual-Mode End-User Docs & Admin Helper**: Added `tools/Start_Host_Admin.bat` for elevated games and updated `README.md` / `README.zh-CN.md` with clear guidance for Mode A (zero-friction SBS floating passthrough window) vs Mode B (native full-4K zero-copy OpenXR) plus SteamVR `vrpathreg` troubleshooting.

## [1.0.0] - 2026-12-10

### Added
- **ReShade 6.x Native Stereo Add-on (`DepthXR.addon64`)**:
  - Supports **DirectX 11** and **DirectX 12** 64-bit games via ReShade 6.8.0 Add-on API (`RESHADE_API_VERSION 20`).
  - Automatic hardware depth-buffer discovery with Reversed-Z / Standard-Z detection, mid-frame **copy-before-clear** depth preservation, 2D splash/menu auto-flatness guard (`>= 4` draws), and near-clip HUD protection.
  - 4-pass HLSL Compute Shader (`cs_5_0`) pipeline (`stereo_dibr.hlsl`):
    1. `CS_PrepareDepth` — depth linearization, near-clip HUD mask, and foreground anti-halo edge dilation.
    2. `CS_StereoSynthesize` — exact continuous-surface segment-crossing analytical epipolar warp with Z-buffering, thin-strand splatting, and live head-pose micro-parallax.
    3. `CS_TemporalInpaint` — 12-tap background-biased epipolar disocclusion fill with luminance-guarded temporal history blending.
    4. `CS_DesktopPreview` — optional Off / Full-SBS / Half-SBS / Red-Cyan Anaglyph / Linearized Depth / Disocclusion Mask preview on the desktop monitor.
  - Live ReShade ImGui control tab (`DepthXR`) with hotkeys (`F9` toggle, `F10` preview mode, `F11` recenter screen) and per-game JSON preset persistence.
- **Zero-Copy GPU IPC Protocol (`Local\DepthXR_IPC_v1`)**:
  - Cache-line-aligned double-buffered shared memory ring passing DXGI NT shared texture handles (`ID3D11Texture2D` / `ID3D12Resource` with `D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS`) and shared GPU fences (`ID3D11Fence` / `ID3D12Fence`).
  - Strict GPU adapter LUID matching for multi-GPU PCs (dGPU + iGPU + virtual display adapters).
- **Standalone OpenXR Companion Host (`DepthXRHost.exe`)**:
  - Extensible **`IHeadsetBackend`** interface, **`HeadsetBackendRegistry`**, JSON **`HeadsetProfile`**, and C-ABI external plugin loader (`--plugin <dll>` / `depthxr_register_backends_v1`).
  - Built-in **PICO Space Pro** backend (`pico_space_pro`, `PicoSpaceProOpenXRBackend`) built on the official Khronos OpenXR SDK with `XR_KHR_D3D11_enable`, **`XR_KHR_composition_layer_cylinder`** curved virtual cinema screen, automatic `XrCompositionLayerQuad` flat fallback, and live `xrLocateViews` head-pose + IPD feedback.
  - Built-in diagnostic sink (`desktop_diagnostic`) for headset-free testing.
- **One-Click Manager & Anti-Cheat Guard (`tools/depthxr_manager.py`, `tools/DepthXR.bat`)**:
  - Automatic Steam library scanner, x64 PE validation, kernel anti-cheat safety blocklist (`AntiCheatExpert`, `EasyAntiCheat`, `BattlEye`, `Vanguard`, `FACEIT`, `nProtect`, etc.), clean manifest-tracked install/uninstall with automatic backup restoration, and Tkinter GUI + CLI.
- **Automated Verification & Live Real-Game Validation**:
  - 19-assertion unit & real-GPU D3D11/D3D12 zero-copy interop test suite (`ctest`).
  - Khronos OpenXR 1.0 loopback runtime (`depthxr_mock_openxr.dll`) + quantitative stereo disparity analyzer (`tests/verify_e2e_stereo.py`).
  - Live end-to-end verification across 3+ commercial PC games spanning Unreal Engine 4 (DX11), Unity 4K (DX11), and Unity (DX12).
