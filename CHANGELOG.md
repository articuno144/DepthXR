# Changelog

All notable changes to **DepthXR** are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project uses [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.0.2] - 2026-12-20

### Added and fixed

- **Continuous adaptive Color-to-Depth alignment (`DepthAligner` + `CS_DownsampleAlign`)**.
  - Added 3-tier Standard-Z / Reversed-Z auto-detection and D3D11/D3D12 active sub-viewport UV tracking (`on_bind_viewports`) for DRS and FSR games.
  - Encoded `CS_DownsampleAlign` depth in hyperbolic disparity space (`EncodeNormalizedDisparity`, sharing `kDisparityDepthOffset = 0.08f` with `ComputeDisparityPx`), lifting foreground-vs-terrain contrast in 8-bit `R8G8_UNORM` from `2/255` to `35/255`.
  - Upgraded `DepthAligner` to oriented gradient alignment (`eC * |dot(nC, vD)|`), viewport-preserving optical lens bounds (`preserves_viewport_framing`), and continuous multi-frame tracking (`should_sample`). Games whose post-FX radial lens distortion changes with camera FOV (such as *Journey* shifting from `0.894/+0.078` to `0.943/+0.054`) track without splitting foreground geometry, while 1:1 aligned games (*Before Your Eyes*, *It Takes Two*, *Stray*) lock to `Aligned (1:1)` with zero false positives.
- **Grazing-angle continuous surface span (`CS_StereoSynthesize`)**.
  - Raised the continuous-surface interpolation span cap from `2.25 px` to `3.75 px` when adjacent depth delta is below `0.025`, removing 1-pixel detached slivers along curved silhouettes without bridging real depth discontinuities.
- **Loader-lock safe process detach (`dllmain.cpp`)**.
  - Guarded `DLL_PROCESS_DETACH` cleanup with `if (lpvReserved == nullptr)` so UE4/DX11 titles avoid `ucrtbase.dll` `0xc0000409` failures during process exit.
- **2D isotropic + alpha-matting foreground dilation (`CS_PrepareDepth`)**.
  - Replaced 1D horizontal dilation with a 2D circular/octagonal kernel so horizontal and diagonal silhouettes do not leave 1-2 px TAA fringes at background depth.
  - Bound source color (`t1`) into Pass 1 in both D3D11 and D3D12 engines to detect dense translucent hair, fur, and glass (`>= 62%` foreground opacity with spatial continuity) extending `3-9 px` outside the opaque depth buffer and snap them to foreground depth.
- **Foreground-only cliff splatting (`CS_StereoSynthesize`)**.
  - Stopped point-splatting the background side of depth cliffs (which carries TAA/bloom bleed from foreground silhouettes) and raised the epipolar search cap from `68` to `96 px`.
- **Fringe decontamination and 2D zero-comb inpainting (`CS_TemporalInpaint`)**.
  - Added O(1)-guarded background-edge fringe decontamination (`1..14 px` adjacent to a disocclusion rim; `98%+` of the frame exits untouched) using linear alpha-matting projection against rim and interior foreground colors to remove detached fur halos, DoF bokeh rings, and bloom fringes.
  - Upgraded hole filling to 112-px coarse-to-fine ray marching, dynamic fringe-skipping anchor selection (`+3..15 px`), and a 15-tap distance-adaptive 2D vertical-consensus patch to eliminate horizontal comb striping.
  - Raised default `inpaint_strength` to `1.0` and set default `temporal_blend` to `0.0`, removing the 8% fallback ghost leak.
- **Triple-buffered IPC, WDDM GPU priority, and 4K LDS Pass 2 fusion**.
  - Rewrote `CS_StereoSynthesize` with `[numthreads(64, 1, 1)]` `groupshared` LDS scanline caching (`4 KB` SRAM) and fused single-loop dual-eye search, reducing total 4K 3-pass stereo time to `~1.78 ms` on RTX 5090.
  - Upgraded cross-process GPU IPC to a 3-slot ring (`kRingSlots = 3`, protocol v2) with non-stalling completed-frame pickup (`ID3D11Fence::GetCompletedValue()`), preventing uncapped high-FPS games from stalling OpenXR `xrEndFrame` / PICO NVENC.
  - Raised `DepthXRHost` to `HIGH_PRIORITY_CLASS` + `IDXGIDevice::SetGPUThreadPriority(7)` and flushed the D3D11 swapchain copy before `xrEndFrame`.
- **Multi-layer depth-stop and instant Return-to-3D reconnect**.
  - Stopped Pass 3 disocclusion search at the first continuous occluded layer (`>= 8 px` wide, strictly deeper than foreground) so layered cloth hems do not pull far-background sky color.
  - Added Return-to-3D / Reconnect VR via in-game `F12`, global `Ctrl+Alt+V`, ImGui button, and Host console `C` key.
- **Automated regression tests**.
  - Expanded `depthxr_tests.exe` to **32 assertions** covering dynamic FOV radial lens alignment, sparse scene stability, GPU `CS_DownsampleAlign` disparity contrast, and dual-eye fur/bloom/comb-striping + multi-layer cloth inpainting.

## [1.0.1] - 2026-12-19

### Changed and fixed

- **Warped-depth background-only inpainting and floating stereo window (`stereo_dibr.hlsl`)**.
  - Packed warped eye linear depth into the intermediate alpha channel (`0.0` = hole, `0.10..1.00` = warped depth) so Pass 3 filters out foreground silhouettes when filling disocclusion gaps.
  - Replaced wide-window farthest-pixel seeding with nearest-background-side seeding and added 3.2% left/right border feathering.
- **Host auto-launch and on-demand OpenXR session**.
  - `DepthXR.addon64` spawns `DepthXRHost.exe` minimized (`--floating-window --auto-exit --minimized`) on the first rendered frames, inheriting the game's privilege level and resolving the host path via `DepthXR.json`, local directory, or `HKCU\Software\DepthXR\HostPath`.
  - `DepthXRHost.exe` acquires OpenXR only while a game renders and releases it on exit (`--eager-session` restores immediate session start).
  - Added single-instance mutex (`Local\DepthXR_Host_SingleInstance_v1`), SteamVR `SteamVR_Namespace` pipe deadlock recovery, auto-fading in-game status toast, and `tools/Reset_VR_Runtime.bat`.
- **Eye-level and gaze-yaw auto-anchoring**.
  - `PicoSpaceProOpenXRBackend` waits for `XR_SESSION_STATE_FOCUSED` with `XR_VIEW_STATE_POSITION_VALID_BIT` before anchoring, uses a `1.35 m` seated eye-height fallback, computes horizontal gaze yaw, and re-anchors on focus or game reconnect.
- **GPU `FlipX`, `FlipY`, and `SwapEyes`**.
  - Added D3D11 compute orientation transforms (`--flip-x`/`--no-flip-x`, `--flip-y`/`--no-flip-y`, `--swap-eyes`) controllable live via ImGui or Host console keys (`X`, `Y`, `E`).
- **Virtual screen defaults and live controls**.
  - Switched default OpenXR layer to flat `XrCompositionLayerQuad` (`2.80 m` wide at `2.0 m`, range `0.8 - 6.0 m`, `--curved-screen` opt-in) to avoid SteamVR's D3D11 cylinder layer glitch.
  - Added live resize (`PageUp`/`PageDown`, `+`/`-`) and height (`Ctrl+Up`/`Ctrl+Down`, `W`/`S`) controls.
- **Console QuickEdit guard and native PICO OpenXR discovery**.
  - Disabled Windows Console `ENABLE_QUICK_EDIT_MODE` on startup so clicking the Host window does not pause rendering.
  - Added automatic fallback discovery of `PicoStreamingXRRuntime\picostreaming-openxr.json` when no OpenXR runtime is registered.
- **Dual-device depth isolation**.
  - Tagged tracked depth buffers and pre-clear snapshots by owning `reshade::api::device*` to prevent handle collisions with multi-device add-ons.

## [1.0.0] - 2026-12-10

### Added

- **ReShade 6.x stereo add-on (`DepthXR.addon64`)** supporting 64-bit DirectX 11 and DirectX 12 via ReShade 6.8.0 (`RESHADE_API_VERSION 20`), with automatic Reversed-Z / Standard-Z detection, copy-before-clear depth snapshots, 2D splash flatness guard (`>= 4` draws), near-clip HUD protection, 4-pass HLSL compute pipeline (`stereo_dibr.hlsl`), ReShade ImGui tab, hotkeys (`F9`, `F10`, `F11`), and per-game JSON presets.
- **Zero-copy GPU IPC (`Local\DepthXR_IPC_v1`)** passing DXGI NT shared texture handles and shared GPU fences with strict GPU adapter LUID matching.
- **OpenXR companion host (`DepthXRHost.exe`)** with `IHeadsetBackend`, `HeadsetBackendRegistry`, JSON `HeadsetProfile`, C-ABI plugin loader (`--plugin <dll>`), built-in `PicoSpaceProOpenXRBackend`, and `desktop_diagnostic` sink.
- **One-click manager (`tools/depthxr_manager.py`, `tools/DepthXR.bat`)** with Steam scanner, x64 PE check, kernel anti-cheat blocklist, manifest-tracked install/uninstall, and Tkinter GUI + CLI.
- **Verification suite** with 19-assertion unit and real-GPU D3D11/D3D12 interop tests (`ctest`), headless OpenXR 1.0 loopback runtime (`depthxr_mock_openxr.dll`), and quantitative stereo verifier (`tests/verify_e2e_stereo.py`), verified live across *It Takes Two*, *Before Your Eyes*, and *Terra Nil*.
