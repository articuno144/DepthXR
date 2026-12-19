# DepthXR Architecture

DepthXR converts standard 2D DirectX 11 and DirectX 12 PC games into stereoscopic 3D and streams them directly to VR/XR headsets (starting with **PICO Space Pro**) without forcing the game engine to render geometry twice and without copying frames through system RAM or desktop video encoders.

It combines two decoupled stages:
1. **In-Game Stereo Synthesis Add-on (`DepthXR.addon64`)** — a native C++ ReShade 6.x Add-on running inside the game's graphics context (`D3D11` or `D3D12`).
2. **Standalone OpenXR Bridge Host (`DepthXRHost.exe`)** — an independent out-of-process compositor consumer using zero-copy DXGI NT shared handles, cross-process GPU fences, and an extensible `IHeadsetBackend` interface.

---

## End-to-End Pipeline

```mermaid
flowchart LR
    subgraph Game["Game Process (D3D11 / D3D12)"]
        G1["Game Frame Rendering\n(Color + Hardware Depth Buffer)"]
        G2["DepthTracker\n(Auto Reversed-Z / Copy-Before-Clear / >=4 Draws)"]
        G3["Pass 1: CS_PrepareDepth\n(Linearize + Near-Clip HUD Mask + Foreground Dilation)"]
        G4["Pass 2: CS_StereoSynthesize\n(Continuous-Surface Segment-Crossing Epipolar Warp)"]
        G5["Pass 3: CS_TemporalInpaint\n(12-Tap Background-Biased Inpainting + Temporal Blend)"]
        G6["Pass 4: CS_DesktopPreview\n(Optional Off / SBS / Anaglyph / Depth)"]
        G1 --> G2 --> G3 --> G4 --> G5 --> G6
    end

    subgraph IPC["Zero-Copy GPU IPC (Local\\DepthXR_IPC_v1)"]
        I1["Double-Buffered DXGI NT Shared Handles\nLeft/Right Eye RGBA8/BGRA8 Textures"]
        I2["Shared GPU Fence\n(ID3D11Fence / ID3D12Fence)"]
        I3["Telemetry & Live Pose Feedback\n(Head Offset, IPD, Screen Geometry)"]
    end

    subgraph Host["DepthXRHost.exe (Independent Process)"]
        H1["IpcConsumer\n(Adapter LUID Match + DuplicateHandle + GPU Fence Wait)"]
        H2["HeadsetBackendRegistry\n(IHeadsetBackend / C-ABI Plugin Loader)"]
        H3["PicoSpaceProOpenXRBackend\n(OpenXR XR_KHR_D3D11_enable)"]
        H4["Stereo OpenXR Layers\n(XR_KHR_composition_layer_cylinder / Quad Fallback)"]
        H1 --> H2 --> H3 --> H4
    end

    G5 -->|"GPU Signal(fence, frame_idx)"| I2
    G5 -->|"VRAM-only Shared Texture"| I1
    I1 --> H1
    I2 -->|"GPU Wait(fence, frame_idx)"| H1
    H3 -->|"xrLocateViews -> Head Offset + IPD"| I3
    I3 -->|"Micro-Parallax Window Shift"| G4
    H4 -->|"PICO Connect (DP Beta / Wi-Fi 7)\nor Virtual Desktop"| HMD["PICO Space Pro\n(3840x3552 Micro-OLED / eye)"]
```

---

## 1. Depth Buffer Discovery & Preservation (`addon/src/depth_tracker.*`)

Modern game engines routinely clear or overwrite their primary scene depth buffer before UI, post-processing, or transparent passes execute. Naive depth hooks read an empty or HUD-only depth buffer at `Present()`.

`DepthTracker` resolves this across both DirectX 11 and DirectX 12:
- **Resource Upgrade Hook (`create_resource`)**: Adds `resource_usage::shader_resource` to compatible depth-stencil textures and upgrades non-typeless depth formats (`d32_float`, `d24_unorm_s8_uint`, `d32_float_s8_uint`, `d16_unorm`) to their typeless equivalents (`r32_typeless`, `r24_g8_typeless`, `r32_g8_typeless`, `r16_typeless`) so compute shaders can sample the depth plane directly.
- **Copy-Before-Clear Snapshotting (`clear_depth_stencil_view`)**: When a depth buffer that has already accumulated substantial 3D draw calls (`draws`, `vertices`) is about to be cleared mid-frame, DepthXR copies it to a private backup texture *before* the clear executes. On games like **Terra Nil (DirectX 12)**, this recovers the full 120-draw scene depth buffer that would otherwise be erased before `Present()`.
- **Automatic Reversed-Z Detection**: Infers whether the engine uses Standard-Z (`0 = near, 1 = far`) or Reversed-Z (`1 = near, 0 = far`, default in Unreal Engine 4/5 and modern Unity) from the depth clear value (`clear_val < 0.5f` -> Reversed-Z).
- **2D Menu & Splash Protection**: Automatically requires at least `4` geometry draw calls (`eff_draws >= 4`) before activating stereoscopic warping, keeping 2D studio logos, loading screens, and pure 2D menus completely flat and undistorted.
- **Multi-Device Resilience**: Many engines (e.g., Unreal Engine 4) instantiate temporary probe D3D11 devices during startup before creating the swapchain device. `dllmain.cpp` lazily binds the stereo engine to `runtime->get_device()` so resources always belong to the active presentation device.

---

## 2. Multi-Pass HLSL Compute Shader Pipeline (`addon/src/shaders/stereo_dibr.hlsl`)

All stereoscopic synthesis executes in **four `cs_5_0` compute shader passes** on the GPU (`< 0.55 ms` at 1080p and `< 0.35 ms` at 4K on an RTX 5090):

### Pass 1 — `CS_PrepareDepth`
- Reads raw hardware depth, applies optional Y-flip, and linearizes it into normalized perceptual depth $d \in [0, 1]$ matching `depthxr::linearize_depth()` in `common/include/depthxr/stereo_params.hpp`.
- Evaluates the near-clip **HUD mask** (`hud_protection`): pixels at the near-clip boundary (`raw_depth < hud_depth_threshold` in Standard-Z or `raw_depth > 1.0 - hud_depth_threshold` in Reversed-Z) are tagged so crisp 2D UI elements stay locked at the screen plane (`hud_parallax_offset`).
- Performs a horizontal foreground **edge dilation** (`edge_dilation_px`, default `3 px`) so foreground object silhouettes pull slightly ahead of background pixels, eliminating bright background halos along depth discontinuities.

### Pass 2 — `CS_StereoSynthesize` (Continuous-Surface Segment-Crossing Warp)
Simple inverse depth-warping or discrete-step raymarching creates severe stair-stepping and text tearing along sharp edges. DepthXR instead solves the **analytical continuous-surface intersection** along each horizontal epipolar scanline:
- Each source pixel $x_s$ with normalized depth $d(x_s)$ projects to eye-space screen coordinate:
  $$x_{\text{proj}}(x_s) = x_s + s_{\text{eye}} \cdot \text{disparity}(d(x_s)) + \Delta x_{\text{head}}$$
  where $s_{\text{eye}} \in \{-1, +1\}$ for Left/Right eyes and disparity follows reciprocal camera baseline geometry:
  $$\text{disparity}(d) = \text{clamp}\!\left(\left(\frac{1}{d_{\text{conv}} + 0.08} - \frac{1}{d + 0.08}\right) \cdot 0.0055 \cdot \text{separation},\; -\text{max\_pct},\; +\text{max\_pct}\right) \cdot W$$
- Adjacent source texels $(x_s, x_s + 1)$ form continuous surface segments whenever $|d(x_s + 1) - d(x_s)| < \text{depth\_edge\_threshold}$.
- When a segment brackets target pixel $x_t$, the shader solves the exact sub-pixel linear interpolation parameter $t \in [0, 1]$ and samples the source color bilinearly at $x_s + t$, resolving overlapping surfaces via Z-buffering (closest foreground wins).
- Thin 1-pixel structures (tree twigs, wires, serif typography) whose left/right edges both jump in depth are preserved via a dedicated thin-strand point-splat fallback.
- Head-position feedback (`head_offset_m` from `xrLocateViews`) adds a subtle window-like **micro-parallax** shift (`micro_parallax_strength`), enhancing depth perception on PICO Space Pro's 36.5 PPD panels.

### Pass 3 — `CS_TemporalInpaint`
Pixels newly revealed behind foreground silhouettes (disocclusion holes where no continuous surface maps to $x_t$) are filled without foreground bleeding:
- Performs a **12-tap background-biased epipolar search** outward from the disocclusion gap, strongly favoring deeper (background) texels over nearer foreground silhouette colors.
- Blends inpainted pixels with the previous frame's eye history buffer (`temporal_blend`, default `0.35`) guarded by luminance similarity so disoccluded regions stay temporally stable during camera motion without ghosting.

### Pass 4 — `CS_DesktopPreview` (Optional)
By default (`DesktopPreviewMode::Off`), the desktop monitor remains clean untouched 2D while full-resolution independent Left and Right eyes stream to the headset. Users can cycle (`F10`) through Full-SBS, Half-SBS, Red-Cyan Anaglyph, Linearized Depth Map, or Disocclusion Mask for tuning and debugging.

---

## 3. Zero-Copy Cross-Process GPU IPC (`common/include/depthxr/ipc_protocol.hpp`)

Copying two 4K RGBA8 eye textures (64 MB/frame at 90 FPS = 5.7 GB/s) over PCIe to CPU memory would destroy frame pacing. DepthXR keeps frames strictly in VRAM:

- **Shared Memory Control Block**: `Local\DepthXR_IPC_v1` contains two 64-byte cache-line-aligned structs:
  - `AddonToHostBlock`: producer PID, generation counter, GPU adapter `LUID`, `GraphicsApi` (`D3D11` / `D3D12`), resolution, `DXGI_FORMAT`, double-buffered (`kRingSlots = 2`) raw NT handles for Left/Right textures, shared fence NT handle, atomic `latest_frame_index` & `latest_slot`, virtual cinema screen config, and telemetry.
  - `HostToAddonBlock`: host PID, heartbeat, headset connection state, `head_offset_m[3]`, `head_quat[4]`, `measured_ipd_mm`, XR FPS/frame time, and `recenter_seq`.
- **DirectX 11 & DirectX 12 Cross-API Interop**:
  - In **D3D11**, eye textures are allocated with `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED` and synchronized via `ID3D11Device5::CreateFence(..., D3D11_FENCE_FLAG_SHARED)`.
  - In **D3D12**, eye textures are allocated with `D3D12_HEAP_FLAG_SHARED` and **`D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS`** (mandatory for cross-API D3D12 -> D3D11.4 opening without device removal) and synchronized via `ID3D12Device::CreateFence(..., D3D12_FENCE_FLAG_SHARED)`.
- **Host-Side GPU Synchronization (`host/src/ipc_consumer.cpp`)**:
  - Enumerates DXGI adapters via `EnumAdapterByLuid` to create its `ID3D11Device5` on the **exact same physical GPU** as the game (essential on laptops/desktops with an RTX dGPU + integrated GPU + virtual display adapters).
  - Duplicates the NT handles cross-process with `OpenProcess(PROCESS_DUP_HANDLE)` + `DuplicateHandle` — requiring **no Administrator privileges**.
  - Calls `ID3D11Device1::OpenSharedResource1` and `ID3D11Device5::OpenSharedFence`, then issues a pure GPU-side `ID3D11DeviceContext4::Wait(fence, frame_index)` before copying into the OpenXR swapchain. Zero CPU readback ever occurs.

---

## 4. OpenXR Virtual Cinema Compositor (`host/src/backends/pico_space_pro_openxr.cpp`)

Rather than rendering a 3D mesh with a perspective camera (which introduces double-resampling blur), `PicoSpaceProOpenXRBackend` submits Left and Right eye textures as native **OpenXR compositor composition layers**:

- **Curved Cinema Primary Path (`XR_KHR_composition_layer_cylinder`)**: Creates separate Left (`XR_EYE_VISIBILITY_LEFT`) and Right (`XR_EYE_VISIBILITY_RIGHT`) `XrCompositionLayerCylinderKHR` layers positioned in `XR_REFERENCE_SPACE_TYPE_LOCAL`. The OpenXR runtime samples directly from the full-resolution swapchain textures during its single final lens-distortion pass, preserving maximum sharpness on PICO Space Pro's `3840x3552` Micro-OLED panels.
- **Flat Screen Fallback (`XrCompositionLayerQuad`)**: Automatically activates if `--flat-screen` is passed, `use_curved_screen` is toggled off in the in-game ImGui overlay, or the active runtime does not advertise `XR_KHR_composition_layer_cylinder`.
- **Live Recenter & Pose Feedback**: Calls `xrLocateViews` each frame to compute interpupillary distance (`measured_ipd_mm`) and head offset relative to the recentered screen origin, publishing them back to `HostToAddonBlock` for micro-parallax shifting. Pressing `F11` in-game increments `recenter_seq` to re-anchor the cinema screen directly in front of the user.
