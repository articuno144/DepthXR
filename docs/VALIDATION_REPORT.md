# DepthXR End-to-End Validation Report

This report documents the automated GPU tests, live commercial-game end-to-end validations, and safety audits performed for **DepthXR v1.0.0**.

---

## 1. Test Environment

| Component | Specification |
| :--- | :--- |
| **GPU (Primary Render & OpenXR)** | NVIDIA GeForce RTX 5090 (Driver `32.0.16.1088` / 610.88) |
| **Secondary Adapters Present** | AMD Radeon Integrated Graphics + SudoMaker Virtual Display Adapter (verifies strict GPU Adapter LUID matching) |
| **Operating System** | Windows 11 x64 (Build `26200`), non-elevated standard user (`IsAdmin = False`) |
| **Compiler & SDK** | MSVC `14.44.35207` (`cl.exe` 19.44 x64, C++20), Windows 11 SDK `10.0.26100.0`, CMake `4.5.1`, Ninja `1.13.2` |
| **ReShade Runtime** | Official ReShade `6.8.0.2155` Add-on (`RESHADE_API_VERSION 20`, `ImGui 1.92.5-docking`) |
| **OpenXR Loader** | Official Khronos OpenXR SDK `1.1.65` (statically linked into `DepthXRHost.exe`) |
| **OpenXR Verification Runtime** | `depthxr_mock_openxr.dll` (Khronos-compliant OpenXR 1.0 loopback runtime loaded via `XR_RUNTIME_JSON`, validating real `xrEndFrame` Left/Right swapchains & `XR_KHR_composition_layer_cylinder` submission) |

---

## 2. Layer 1 — Core Math, Extensibility & Live GPU Interop Suite (`ctest`)

Executed via `ctest --test-dir build --output-on-failure` (`depthxr_tests.exe`, **19 / 19 assertions passing in ~0.56 s**):

1. **Stereo Geometry & Depth Math**:
   - Standard-Z and Reversed-Z linearization endpoint invariants.
   - Disparity monotonicity (crossed foreground `< 0`, zero-parallax at convergence plane `== 0`, uncrossed background `> 0`) and comfort clamp ceiling.
2. **Headset Profile & Extensible Backend Registry**:
   - Built-in PICO Space Pro profile (`3840x3552` Micro-OLED per eye, `105 deg` hFoV, `36.5 PPD`, `90 Hz`) JSON serialization round-trip.
   - Runtime registration & instantiation of a custom third-party `IHeadsetBackend` through `HeadsetBackendRegistry`.
3. **Real-GPU Zero-Copy Cross-API Interop (RTX 5090)**:
   - **D3D11 -> D3D11.4** shared NT texture handles (`D3D11_RESOURCE_MISC_SHARED_NTHANDLE`) + shared `ID3D11Fence` GPU wait/signal round-trip.
   - **D3D12 -> D3D11.4** cross-API shared heap (`D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS`) + shared `ID3D12Fence` -> `ID3D11Fence` GPU wait/signal pixel-exact readback.
   - Live 3-pass HLSL Compute Shader (`CS_PrepareDepth` -> `CS_StereoSynthesize` -> `CS_TemporalInpaint`) execution on synthetic foreground/background depth scene confirming opposite signed left/right parallax shifts and disocclusion fill.

---

## 3. Layer 2 — Live Commercial Game End-to-End Verification

Every game below was tested through the **complete production pipeline**:
1. One-click deployment via `tools/depthxr_manager.py install` (`dxgi.dll` + `DepthXR.addon64` + preset `DepthXR.json`).
2. Live game execution producing hardware Color + Depth buffers -> `DepthXR.addon64` 4-pass HLSL DIBR -> Zero-Copy DXGI NT Handle + Shared GPU Fence IPC (`Local\DepthXR_IPC_v1`).
3. Live consumption by `DepthXRHost.exe --backend pico_space_pro` -> official Khronos OpenXR loader -> `PicoSpaceProOpenXRBackend` submitting stereo `XR_KHR_composition_layer_cylinder` layers (`XR_EYE_VISIBILITY_LEFT` + `XR_EYE_VISIBILITY_RIGHT`).
4. Quantitative stereo verification via `tests/verify_e2e_stereo.py` (requiring real multi-depth horizontal disparity span `>= 3.0 px`, mean stereo normalized cross-correlation `NCC > 0.72`, `>= 4` matched patches, and non-blank luminance `> 5.0`), followed by visual inspection of 2x2 contact sheets.
5. Clean uninstall via `tools/depthxr_manager.py uninstall`, leaving zero leftover files in Steam directories.

### Summary Matrix

| # | Game | Engine & API | Per-Eye Resolution | Captured Depth Buffer | OpenXR Cylinder Frames | Add-on GPU Time (Steady) | Disparity Span | Mean Stereo NCC | Result |
| :-: | :--- | :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: |
| **1** | **It Takes Two** | Unreal Engine 4 (`D3D11`) | `1920x1080` | `2400x1352` Reversed-Z (`31 draws`) | `1,178` (`500` 3D) | `0.18 – 0.54 ms` @ `160 FPS` | **`58.0 px`** (`-48` to `+10 px`) | `0.8061` | **PASS** |
| **2** | **Before Your Eyes** | Unity 3D (`D3D11`) | **`3840x2160` (4K)** | `3840x2160` Reversed-Z (`61 draws`) | `754` (`299` 3D) | `0.21 – 0.35 ms` @ `156 FPS` | **`84.0 px`** (`-48` to `+36 px`) | `0.9123` | **PASS** |
| **3** | **Terra Nil** | Unity 3D (**`D3D12`**) | `1920x1080` | `1920x1080` Reversed-Z (`120 draws`, **pre-clear copy**) | `2,264` (`1,100+` 3D) | `0.09 – 0.13 ms` @ `163 FPS` | **`68.0 px`** (`-48` to `+20 px`) | `0.9287` | **PASS** |

---

### Game #1: *It Takes Two* (Unreal Engine 4, DirectX 11, 1080p)

- **Key Technical Behaviors Verified**:
  - Multi-device probe resilience (UE4 spawns multiple temporary probe D3D11 devices before the swapchain device; DepthXR lazily binds to `runtime->get_device()`).
  - Automatic 2D studio splash suppression (`draws < 4` kept flat 2D during EA/Hazelight intros).
  - Non-1:1 supersampled depth buffer resampling (`2400x1352` UE4 depth mapped cleanly onto `1920x1080` output).
  - Continuous-surface segment-crossing warp renders razor-sharp mailbox typography (`164 Goodwin`), smooth depth gradient across the lawn and suburban background, and clean background-biased disocclusion fill around the foreground mailbox post.

![It Takes Two UE4 DX11 Stereo Verification Sheet](validation_assets/It_Takes_Two_UE4_DX11.jpg)

---

### Game #2: *Before Your Eyes* (Unity First-Person 3D, DirectX 11, Full 4K `3840x2160` per Eye)

- **Key Technical Behaviors Verified**:
  - Seamless mid-session swapchain resize (`1920x1080 -> 3840x2160` per eye): `DepthXR.addon64` increments `generation`, recreates 4K shared NT textures, and `DepthXRHost.exe` + `PicoSpaceProOpenXRBackend` reallocate OpenXR swapchains cleanly without dropping the session.
  - Full 4K stereo synthesis (`3840x2160` Left + `3840x2160` Right) executes in **`0.21 – 0.35 ms`** on RTX 5090 while maintaining **`156 FPS`**.
  - Thin foreground tree branches occluding the luminous blue moon exhibit clean horizontal stereo separation (`84.0 px` span across 4K width, `NCC = 0.9123`) with zero bright-halo bleeding.

![Before Your Eyes Unity DX11 4K Stereo Verification Sheet](validation_assets/Before_Your_Eyes_Unity_DX11_4K.jpg)

---

### Game #3: *Terra Nil* (Unity Engine, DirectX 12, 1080p — Pre-Clear Copy & Cross-API Interop)

- **Key Technical Behaviors Verified**:
  - Full **DirectX 12 -> DirectX 11.4 zero-copy cross-API GPU interop** using `D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS` shared textures and cross-API shared GPU fence (`ID3D12Fence` -> `ID3D11Fence`).
  - **Mid-Frame Copy-Before-Clear Depth Preservation**: Terra Nil clears its primary `1920x1080` depth buffer before UI passes; `DepthTracker` automatically snapshots the 118–120 draw Reversed-Z scene depth immediately prior to the clear, preserving true 3D depth separation across foreground panels, orbiting satellite, and deep starfield (`68.0 px` disparity span, `NCC = 0.9287`).
  - Ultra-low D3D12 compute overhead: **`0.08 – 0.13 ms`** per frame at **`162+ FPS`**.

![Terra Nil Unity DX12 Stereo Verification Sheet](validation_assets/Terra_Nil_Unity_DX12.jpg)

---

## 4. Layer 3 — Safety, Anti-Cheat Guard & Cleanliness Verification

- **Kernel Anti-Cheat Protection**: Verified running `python tools/depthxr_manager.py install` against a game directory containing `AntiCheatExpert` (`Endfield.exe`). The manager immediately exited with an error and refused DLL injection without modifying a single file.
- **2D Menu Auto-Flatness Verification**: Also tested on *Plague Inc: Evolved* (Unity DX12) startup 2D menu (`draws = 1, verts = 6`); DepthXR correctly suppressed depth warping (`disparity = 0.0 px`), confirming pure 2D screens remain undistorted.
- **Zero-Residue Uninstallation**: Verified after all live game tests that `depthxr_manager.py uninstall` removed `dxgi.dll`, `DepthXR.addon64`, `ReShade.ini`, `DepthXR.json`, `ReShade.log`, and `.depthxr_manifest.json` cleanly from every tested Steam folder.
