# DepthXR end-to-end validation report

This report records the automated GPU test suite, live commercial-game validations, and safety checks for **DepthXR v1.0.2**.

---

## 1. Test environment

| Component | Specification |
| :--- | :--- |
| **Primary GPU** | NVIDIA GeForce RTX 5090 (Driver `32.0.16.1088` / 610.88) |
| **Secondary adapters present** | AMD Radeon Integrated Graphics + SudoMaker Virtual Display Adapter (exercises strict GPU adapter LUID matching) |
| **Operating system** | Windows 11 x64 (Build `26200`), standard non-elevated user (`IsAdmin = False`) |
| **Compiler and SDK** | MSVC `14.44.35207` (`cl.exe` 19.44 x64, C++20), Windows 11 SDK `10.0.26100.0`, CMake `4.5.1`, Ninja `1.13.2` |
| **ReShade runtime** | ReShade `6.8.0.2155` Add-on (`RESHADE_API_VERSION 20`, `ImGui 1.92.5-docking`) |
| **OpenXR loader** | Khronos OpenXR SDK `1.1.65` (statically linked into `DepthXRHost.exe`) |
| **Verification runtimes** | Live PICO Space Pro (PICO XR Runtime and SteamVR OpenXR) plus `depthxr_mock_openxr.dll` (headless Khronos OpenXR 1.0 loopback runtime loaded via `XR_RUNTIME_JSON`) |

---

## 2. Layer 1. Automated unit and real-GPU test suite (`ctest`)

Run via `ctest --test-dir build --output-on-failure` (`depthxr_tests.exe`, **32 / 32 assertions passing in ~3.8 s**):

1. **Stereo geometry and depth math**. Standard-Z and Reversed-Z linearization endpoints, disparity monotonicity (crossed foreground `< 0`, convergence plane `== 0`, uncrossed background `> 0`), and comfort clamp bounds.
2. **Headset profile and backend registry**. PICO Space Pro profile (`3840x3552` Micro-OLED per eye, `105 deg` hFoV, `36.5 PPD`, `90 Hz`) JSON round-trip and dynamic third-party `IHeadsetBackend` registration.
3. **Adaptive Color-to-Depth alignment (`DepthAligner` + GPU `CS_DownsampleAlign`)**.
   - Dynamic FOV radial barrel lens tracking (`0.892/+0.076` shifting to `0.942/+0.058`) converges within sub-pixel accuracy without locking onto stale title-screen parameters.
   - Sparse high-contrast desert plus HUD scenes remain locked without drifting onto wrong warp scales.
   - Live GPU `CS_DownsampleAlign` hyperbolic disparity encoding confirms ~17x contrast improvement (`2/255 -> 35/255`) for near foreground silhouettes over terrain.
4. **Real-GPU zero-copy cross-API interop (RTX 5090)**.
   - **D3D11 -> D3D11.4** shared NT texture handles (`D3D11_RESOURCE_MISC_SHARED_NTHANDLE`) and shared `ID3D11Fence` GPU wait/signal round-trip.
   - **D3D12 -> D3D11.4** shared heap (`D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS`) and cross-API shared fence (`ID3D12Fence` -> `ID3D11Fence`) pixel-exact verification.
   - Live 3-pass HLSL compute pipeline (`CS_PrepareDepth` -> `CS_StereoSynthesize` -> `CS_TemporalInpaint`) verifying opposite signed parallax, fur/bloom fringe decontamination, zero horizontal comb striping, and multi-layer cloth depth-stop.

---

## 3. Layer 2. Live commercial-game validation

Each game below ran through the full production pipeline (`DepthXR.addon64` -> Zero-Copy DXGI IPC -> `DepthXRHost.exe` -> Khronos OpenXR Loader -> `PicoSpaceProOpenXRBackend`), verified quantitatively via `tests/verify_e2e_stereo.py` (horizontal disparity span `>= 3.0 px`, mean stereo normalized cross-correlation `NCC > 0.72`, `>= 4` matched patches, non-blank luminance `> 5.0`) and 2x2 visual contact-sheet inspection, followed by clean uninstall verification.

### Summary matrix

| # | Game | Engine and API | Per-eye resolution | Captured depth buffer | Add-on GPU time | Disparity span | Mean stereo NCC | OpenXR layer | Result |
| :-: | :--- | :--- | :---: | :--- | :---: | :---: | :---: | :--- | :---: |
| **1** | **It Takes Two** | Unreal Engine 4 (`D3D11`) | `1920x1080` | `2400x1352` Reversed-Z (`31 draws`) | `0.18 - 0.54 ms` @ `160 FPS` | `58.0 px` (`-48` to `+10 px`) | `0.8061` | `XR_KHR_composition_layer_cylinder` | PASS |
| **2** | **Before Your Eyes** | Unity 3D (`D3D11`) | `3840x2160` (4K) | `3840x2160` Reversed-Z (`61 draws`, `Aligned 1:1`) | `0.21 - 0.35 ms` @ `156 FPS` | `84.0 px` (`-48` to `+36 px`) | `0.9123` | `XR_KHR_composition_layer_cylinder` | PASS |
| **3** | **Terra Nil** | Unity 3D (`D3D12`) | `1920x1080` | `1920x1080` Reversed-Z (`120 draws`, pre-clear copy) | `0.09 - 0.13 ms` @ `163 FPS` | `68.0 px` (`-48` to `+20 px`) | `0.9287` | `XR_KHR_composition_layer_cylinder` | PASS |
| **4** | **Journey** | Custom Engine (`D3D11`) | `1920x1080` | `1920x1080` Standard-Z (adaptive barrel lens `0.894/+0.078 -> 0.943/+0.054`) | `< 0.50 ms` @ `60 FPS` | `83.5 px` (`-37` to `+47 px`) | 200% live zoom | `XrCompositionLayerQuad` | PASS |

---

### Game 1. *It Takes Two* (Unreal Engine 4, DirectX 11, 1080p)

- Lazy binding to `runtime->get_device()` survives UE4's temporary startup probe devices.
- 2D studio splashes (`draws < 4`) stay flat.
- Supersampled `2400x1352` depth maps onto `1920x1080` color with crisp mailbox lettering (`164 Goodwin`) and clean background-biased fill around the foreground post.

![It Takes Two UE4 DX11 stereo verification sheet](validation_assets/It_Takes_Two_UE4_DX11.jpg)

---

### Game 2. *Before Your Eyes* (Unity 3D, DirectX 11, native 4K `3840x2160` per eye)

- Live swapchain resize (`1920x1080 -> 3840x2160`) triggers IPC `generation` increment and OpenXR swapchain reallocation without dropping the session.
- `DepthAligner` locks `Aligned (1:1)` in `167 ms` with zero false-positive lens distortion.
- Full 4K synthesis runs in `0.21 - 0.35 ms` on RTX 5090 at `156 FPS`, keeping foreground branches cleanly separated from the moon (`84.0 px` span, `NCC = 0.9123`).

![Before Your Eyes Unity DX11 4K stereo verification sheet](validation_assets/Before_Your_Eyes_Unity_DX11_4K.jpg)

---

### Game 3. *Terra Nil* (Unity 3D, DirectX 12, 1080p)

- Exercises full DirectX 12 -> DirectX 11.4 zero-copy cross-API interop (`D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS` + `ID3D12Fence` -> `ID3D11Fence`).
- Copy-before-clear snapshots the 118-120 draw Reversed-Z scene depth before the UI clear, preserving depth separation across foreground panels, satellite, and starfield (`68.0 px` span, `NCC = 0.9287`, `0.09 - 0.13 ms` @ `163 FPS`).

![Terra Nil Unity DX12 stereo verification sheet](validation_assets/Terra_Nil_Unity_DX12.jpg)

---

### Game 4. *Journey* (Custom DX11 engine, Standard-Z, 1080p)

- *Journey* applies a post-process radial barrel lens warp whose parameters change with camera FOV between the title screen (`0.894/+0.078`) and standing gameplay facing the tombstones (`0.943/+0.054`).
- Continuous disparity-space `DepthAligner` tracks the shift automatically without game-specific rules, cutting protagonist head alignment error from `-15.1 px` to `+0.7 px` and tombstone alignment error from `-21.7 px` to `+0.2 px`, confirmed clean at 200% zoom across camera angles (`83.5 px` span).

![Journey DX11 stereo verification sheet](validation_assets/Journey_DX11_Stereo.jpg)

---

## 4. Layer 3. Anti-cheat guard, 2D flatness, and clean uninstall

- **Kernel anti-cheat blocklist**. Running `python tools/depthxr_manager.py install` against a directory containing `AntiCheatExpert` exits immediately with an error and writes zero files.
- **2D menu flatness**. Startup menus with `draws < 4` keep `disparity = 0.0 px` so 2D screens stay undistorted.
- **Clean uninstall**. `depthxr_manager.py uninstall` removes `dxgi.dll`, `DepthXR.addon64`, `ReShade.ini`, `DepthXR.json`, `ReShade.log`, and `.depthxr_manifest.json` from tested game directories and restores backed-up proxy DLLs.
