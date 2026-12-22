# DepthXR validation report

This report has two parts. The automated tests (section 2) were run on **DepthXR v1.0.3**. The results in commercial games (section 3) were recorded with **releases 1.0.0 to 1.0.2** and have not been repeated since. Release 1.0.3 changes the depth tracker, the aligner, the shaders and the host, and it has not been tried on a headset yet.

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
| **OpenXR runtimes** | `depthxr_mock_openxr.dll` (headless OpenXR 1.0 runtime loaded via `XR_RUNTIME_JSON`) for the automated tests and for the images in section 3. PICO XR Runtime and SteamVR with a PICO Space Pro for viewing |

---

## 2. Automated tests

`ctest --test-dir build --output-on-failure -j 8` runs 18 cases:

- **Core suite (`depthxr_tests.exe`), on the GPU and on the software rasterizer**. Settings and profile files, sharing of textures and fences from D3D11 and D3D12 to the host's D3D11 device, every shader pass on synthetic scenes with known answers (shift, edges, HUD, holes, viewport, bright colours), and the depth aligner on related and unrelated pictures.
- **Host with the mock runtime**. The host shows the exact eye images a test process publishes, and it ends or recovers as intended when the runtime loses the session or the instance, ends the session, refuses frames, fails an image wait or release, offers no fitting swapchain format, has no cylinder layers, or needs another GPU. Further cases cover a headset that refuses, a player who leaves from inside the headset, and a game that starts right after another. Every case that ends a session with a picture also checks that no swapchain is destroyed while the GPU still copies into it.

`depthxr_tests.exe --software-adapter` and the check that a test host refuses a real runtime also run in CI on every push, because they need no GPU.

The whole chain (`DepthXR.addon64` in ReShade, shared textures, `DepthXRHost.exe`, mock runtime) is checked with synthetic D3D11 and D3D12 games. `tests/verify_e2e_stereo.py` measures the images that reach the runtime.

---

## 3. Commercial games (releases 1.0.0 to 1.0.2)

Each game ran through the whole chain with the mock runtime at its end, which recorded the images. `tests/verify_e2e_stereo.py` measured them (disparity span `>= 3.0 px`, mean normalized cross-correlation `NCC > 0.72`, `>= 4` matched patches, luminance `> 5.0`), the 2x2 sheets were checked by eye, and the uninstall was checked afterwards. Viewing on a PICO Space Pro was checked separately and is not part of the numbers.

How to read the table:

- **Add-on CPU time** is what the add-on costs the render thread of the game per frame. It is not the GPU time of the shaders.
- The script of that time looked for shifts of up to 48 px. A span that begins at `-48 px` is a lower bound.

### Summary

| # | Game | Engine and API | Per-eye resolution | Captured depth buffer | Add-on CPU time | Disparity span | Mean stereo NCC | OpenXR layer | Result |
| :-: | :--- | :--- | :---: | :--- | :---: | :---: | :---: | :--- | :---: |
| **1** | **It Takes Two** | Unreal Engine 4 (`D3D11`) | `1920x1080` | `2400x1352` Reversed-Z (`31 draws`) | `0.18 - 0.54 ms` @ `160 FPS` | `58.0 px` (`-48` to `+10 px`) | `0.8061` | `XR_KHR_composition_layer_cylinder` | PASS |
| **2** | **Before Your Eyes** | Unity 3D (`D3D11`) | `3840x2160` (4K) | `3840x2160` Reversed-Z (`61 draws`, `Aligned 1:1`) | `0.21 - 0.35 ms` @ `156 FPS` | `84.0 px` (`-48` to `+36 px`) | `0.9123` | `XR_KHR_composition_layer_cylinder` | PASS |
| **3** | **Terra Nil** | Unity 3D (`D3D12`) | `1920x1080` | `1920x1080` Reversed-Z (`120 draws`, pre-clear copy) | `0.09 - 0.13 ms` @ `163 FPS` | `68.0 px` (`-48` to `+20 px`) | `0.9287` | `XR_KHR_composition_layer_cylinder` | PASS |
| **4** | **Journey** | Custom Engine (`D3D11`) | `1920x1080` | `1920x1080` Standard-Z (adaptive barrel lens `0.894/+0.078 -> 0.943/+0.054`) | `< 0.50 ms` @ `60 FPS` | `83.5 px` (`-37` to `+47 px`) | Checked by eye at 200% | `XrCompositionLayerQuad` | PASS |

---

### Game 1. *It Takes Two* (Unreal Engine 4, DirectX 11, 1080p)

- Lazy binding to `runtime->get_device()` survives UE4's temporary startup probe devices.
- 2D studio splashes (`draws < 4`) stay flat.
- Supersampled `2400x1352` depth maps onto `1920x1080` color with crisp mailbox lettering (`164 Goodwin`) and clean background-biased fill around the foreground post.

![It Takes Two UE4 DX11 stereo verification sheet](validation_assets/It_Takes_Two_UE4_DX11.jpg)

---

### Game 2. *Before Your Eyes* (Unity 3D, DirectX 11, native 4K `3840x2160` per eye)

- Live swapchain resize (`1920x1080 -> 3840x2160`) triggers IPC `generation` increment and OpenXR swapchain reallocation without dropping the session.
- `DepthAligner` locks `Aligned (1:1)` in `167 ms`.
- The game runs at `156 FPS` with the foreground branches cleanly separated from the moon (`84.0 px` span, `NCC = 0.9123`).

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

## 4. Anti-cheat guard, flat menus, and uninstall

- **Anti-cheat guard**. `python tools/depthxr_manager.py install` stops with an error and writes no file when the game or its folder contains a known kernel anti-cheat such as `AntiCheatExpert`.
- **Flat menus**. Startup screens with fewer than 4 draw calls into a depth buffer get no shift.
- **Uninstall**. `depthxr_manager.py uninstall` removes what the manager installed (`dxgi.dll`, `DepthXR.addon64`, and `ReShade.ini` and `DepthXR.json` unless they were there before) together with `ReShade.log` and the manifest, and puts back a proxy DLL it replaced. When the game is still running it says so and keeps the manifest, so it can be repeated.
