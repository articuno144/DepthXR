# DepthXR architecture

DepthXR converts 2D DirectX 11 and DirectX 12 PC games into stereoscopic 3D and streams full-resolution left and right eye frames to VR/XR headsets (starting with **PICO Space Pro**) without rendering game geometry twice or copying frames through system RAM.

It separates work into two processes:

1. **In-game stereo add-on (`DepthXR.addon64`)**. A native C++ ReShade 6.x add-on running inside the game's `D3D11` or `D3D12` graphics context.
2. **OpenXR companion host (`DepthXRHost.exe`)**. An out-of-process compositor consumer using zero-copy DXGI NT shared handles, cross-process GPU fences, and an extensible `IHeadsetBackend` interface.

---

## End-to-end pipeline

```mermaid
flowchart LR
    subgraph Game["Game Process (D3D11 / D3D12)"]
        G1["Game Frame Rendering\n(Color + Hardware Depth Buffer)"]
        G2["DepthTracker + DepthAligner\n(3-Tier Z-Detect / Copy-Before-Clear / Dynamic Lens Fit)"]
        G3["Pass 1: CS_PrepareDepth\n(Linearize + HUD Mask + 2D/Alpha-Matte Dilation)"]
        G4["Pass 2: CS_StereoSynthesize\n(LDS-Cached Fused Dual-Eye Epipolar Warp)"]
        G5["Pass 3: CS_TemporalInpaint\n(Fringe Decontamination + Multi-Layer 2D Inpaint)"]
        G6["Pass 4: CS_DesktopPreview\n(Optional Off / SBS / Anaglyph / Depth)"]
        G1 --> G2 --> G3 --> G4 --> G5 --> G6
    end

    subgraph IPC["Zero-Copy GPU IPC (Local\\DepthXR_IPC_v1)"]
        I1["Triple-Buffered DXGI NT Shared Handles\nLeft/Right Eye RGBA8/BGRA8 Textures"]
        I2["Shared GPU Fence\n(ID3D11Fence / ID3D12Fence)"]
        I3["Telemetry & Live Pose Feedback\n(Head Offset, IPD, Screen Geometry)"]
    end

    subgraph Host["DepthXRHost.exe (Independent Process)"]
        H1["IpcConsumer\n(Adapter LUID Match + Non-Stalling Fence Pickup)"]
        H2["HeadsetBackendRegistry\n(IHeadsetBackend / C-ABI Plugin Loader)"]
        H3["PicoSpaceProOpenXRBackend\n(OpenXR XR_KHR_D3D11_enable)"]
        H4["Stereo OpenXR Layers\n(Quad Floating Window / Optional Cylinder)"]
        H1 --> H2 --> H3 --> H4
    end

    G5 -->|"GPU Signal(fence, frame_idx)"| I2
    G5 -->|"VRAM-only Shared Texture"| I1
    I1 --> H1
    I2 -->|"GPU Wait(fence, frame_idx)"| H1
    H3 -->|"xrLocateViews -> Head Offset + IPD"| I3
    I3 -->|"Micro-Parallax Window Shift"| G4
    H4 -->|"PICO Connect / SteamVR\nor Virtual Desktop"| HMD["PICO Space Pro\n(3840x3552 Micro-OLED / eye)"]
```

---

## 1. Depth buffer discovery and dynamic lens alignment (`addon/src/depth_tracker.*`, `common/include/depthxr/depth_aligner.hpp`)

Game engines often clear or overwrite the primary depth buffer before UI, post-processing, or transparency passes run. Reading depth blindly at `Present()` yields an empty or HUD-only buffer.

`DepthTracker` handles both DirectX 11 and DirectX 12:

- **Typeless resource upgrade (`create_resource`)**. Adds `resource_usage::shader_resource` to depth-stencil textures and promotes non-typeless depth formats (`d32_float`, `d24_unorm_s8_uint`, `d32_float_s8_uint`, `d16_unorm`) to their typeless equivalents (`r32_typeless`, `r24_g8_typeless`, `r32_g8_typeless`, `r16_typeless`) so compute shaders can sample the depth plane directly.
- **Copy-before-clear snapshots (`clear_depth_stencil_view`)**. When a depth buffer with substantial 3D draw calls is cleared mid-frame, DepthXR copies it to a private backup texture before the clear executes. On titles such as *Terra Nil* (DirectX 12), this preserves the 120-draw scene depth buffer.
- **3-tier Reversed-Z / Standard-Z detection**. Infers whether the engine uses Standard-Z (`0 = near, 1 = far`) or Reversed-Z (`1 = near, 0 = far`) from clear values, depth draw semantics, and runtime distribution probes.
- **Active sub-viewport UV tracking (`on_bind_viewports`)**. Tracks dynamic resolution scaling (DRS/FSR) sub-viewports so stereo warping samples the active depth sub-rectangle.
- **Continuous adaptive Color-to-Depth alignment (`DepthAligner` + `CS_DownsampleAlign`)**. Downsamples color luminance and hyperbolic disparity-space depth (`EncodeNormalizedDisparity`, sharing `kDisparityDepthOffset = 0.08f` with `ComputeDisparityPx`) into a compact `128x72` `R8G8_UNORM` readback texture. `DepthAligner` fits radial lens distortion and overscan scale via oriented gradient correlation (`eC * |dot(nC, vD)|`) constrained by viewport-preserving optical framing bounds, tracking dynamic FOV lens changes (such as *Journey*) while locking 1:1 games (`Before Your Eyes`, `It Takes Two`) with zero false positives.
- **2D splash guard and dual-device isolation**. Requires at least `4` geometry draw calls (`eff_draws >= 4`) before warping so 2D logos and menus stay flat. Tags tracked depth resources by `reshade::api::device*` so temporary probe devices (UE4) or co-installed multi-device add-ons never collide.

---

## 2. HLSL compute shader pipeline (`addon/src/shaders/stereo_dibr.hlsl`)

Stereoscopic synthesis runs in `cs_5_0` compute passes on the GPU (`~1.78 ms` total across all stereo passes at native `3840x2160` per eye on an RTX 5090):

### Pass 1 (`CS_PrepareDepth`)

- Reads raw hardware depth using tracked sub-viewport UVs and optional `DepthAligner` radial warp, then linearizes it into normalized depth $d \in [0, 1]$ matching `depthxr::linearize_depth()` in `common/include/depthxr/stereo_params.hpp`.
- Evaluates the near-clip HUD mask (`hud_protection`) so 2D HUD elements stay locked to the screen plane (`hud_parallax_offset`).
- Runs 2D isotropic foreground edge dilation (`edge_dilation_px`, clamped to `0..4`) combined with color-guided alpha-matting snapping (`t1`) so fine hair, fur, and translucent glass move with foreground silhouettes instead of detaching into the background.

### Pass 2 (`CS_StereoSynthesize`)

- Uses `[numthreads(64, 1, 1)]` cooperative `groupshared` LDS scanline caching (`4 KB` SRAM) and a fused single-loop search for both eyes.
- Projects each source pixel $x_s$ with normalized depth $d(x_s)$ to eye-space screen coordinate:

$$x_{\text{proj}}(x_s) = x_s + s_{\text{eye}} \cdot \text{disparity}(d(x_s)) + \Delta x_{\text{head}}$$

where $s_{\text{eye}} \in \{-1, +1\}$ for Left and Right eyes, and disparity follows reciprocal baseline geometry:

$$\text{disparity}(d) = \text{clamp}\!\left(\left(\frac{1}{d_{\text{conv}} + 0.08} - \frac{1}{d + 0.08}\right) \cdot 0.0055 \cdot \text{separation},\; -\text{max\_pct},\; +\text{max\_pct}\right) \cdot W$$

- Forms continuous surface segments across adjacent texels $(x_s, x_s + 1)$ (allowing spans up to `3.75 px` on smooth grazing surfaces where $|d(x_s + 1) - d(x_s)| < 0.025$), solves the exact sub-pixel crossing $t \in [0, 1]$, and resolves overlap by nearest depth.
- Splat-preserves thin foreground silhouettes without splatting contaminated background cliff pixels, and packs warped linear depth into the intermediate eye alpha channel (`0.0` = disocclusion hole, `0.10..1.00` = warped depth).
- Adds horizontal head-offset micro-parallax (`head_offset_m` from `xrLocateViews`).

### Pass 3 (`CS_TemporalInpaint`)

- Runs O(1)-guarded background-edge fringe decontamination (`1..14 px` touching a hole rim; over `98%` of pixels exit early untouched) using linear alpha-matting projection against rim and interior foreground colors to suppress detached fur halos, bokeh, and bloom rings.
- Fills disocclusion holes via 112-px coarse-to-fine epipolar ray marching with multi-layer depth-stop (stopping at the first continuous occluded layer `>= 8 px` wide), fringe-skipping anchor selection, and a 15-tap 2D vertical-consensus patch to avoid horizontal comb striping.

### Pass 4 (`CS_DesktopPreview`, optional)

Leaves the desktop monitor untouched in 2D by default (`DesktopPreviewMode::Off`). Pressing `F10` cycles through Full-SBS, Half-SBS, Red-Cyan Anaglyph, Linearized Depth Map, and Disocclusion Mask.

---

## 3. Zero-copy GPU IPC (`common/include/depthxr/ipc_protocol.hpp`)

Copying two 4K RGBA8 textures (`64 MB/frame` at `90 FPS`, `5.7 GB/s`) across PCIe into system RAM would break frame pacing. DepthXR keeps all stereo frames in VRAM:

- **Shared memory control block (`Local\DepthXR_IPC_v1`, protocol v2)**. Holds two 64-byte aligned blocks:
  - `AddonToHostBlock`. Producer PID, generation counter, GPU adapter `LUID`, graphics API (`D3D11` / `D3D12`), resolution, `DXGI_FORMAT`, 3-slot triple-buffered ring (`kRingSlots = 3`) of DXGI NT handles for Left/Right textures, shared fence NT handle, atomic `latest_frame_index` and `latest_slot`, virtual screen parameters, and telemetry.
  - `HostToAddonBlock`. Host PID, heartbeat, headset connection state, `head_offset_m[3]`, `head_quat[4]`, `measured_ipd_mm`, XR timing, and `recenter_seq`.
- **Cross-API interop**.
  - **D3D11** allocates eye textures with `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED` and synchronizes via `ID3D11Device5::CreateFence(..., D3D11_FENCE_FLAG_SHARED)`.
  - **D3D12** allocates eye textures with `D3D12_HEAP_FLAG_SHARED` and `D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS`, leaves shared outputs in `D3D12_RESOURCE_STATE_COMMON`, and synchronizes via `ID3D12Device::CreateFence(..., D3D12_FENCE_FLAG_SHARED)`.
- **Host consumption (`host/src/ipc_consumer.cpp`)**.
  - Matches the game's physical GPU via `EnumAdapterByLuid` and creates its `ID3D11Device5` on the same adapter.
  - Elevates `DepthXRHost` to `HIGH_PRIORITY_CLASS` and `IDXGIDevice::SetGPUThreadPriority(7)`.
  - Duplicates NT handles via `OpenProcess(PROCESS_DUP_HANDLE)` and `DuplicateHandle` without requiring administrator rights.
  - Checks `ID3D11Fence::GetCompletedValue()` to pick up the newest already-completed slot (`0 ms` fence stall) whenever an uncapped game saturates the GPU queue, then issues `ID3D11DeviceContext4::Wait` on the GPU.

---

## 4. OpenXR compositor host (`host/src/backends/pico_space_pro_openxr.cpp`)

`PicoSpaceProOpenXRBackend` submits independent Left and Right swapchains as native OpenXR composition layers so the OpenXR runtime samples full-resolution eye textures in a single distortion pass:

- **On-demand OpenXR lifecycle**. Acquires the OpenXR session when a game begins submitting frames and releases it when the game exits (`--eager-session` restores immediate session start).
- **Flat floating Quad default (`XrCompositionLayerQuad`)**. Defaults to a `2.80 m` floating screen at `2.0 m`, anchored to real eye height and horizontal gaze yaw once `XR_SESSION_STATE_FOCUSED` reports a valid pose. Avoids SteamVR's D3D11 cylinder layer inversion bug.
- **Optional curved cinema (`XR_KHR_composition_layer_cylinder`)**. Enabled via `--curved-screen` or the in-game ReShade overlay when supported by the runtime.
- **Native orientation handling and pose feedback**. Runs zero-flip UVs on PICO XR Runtime (`PicoStreamingXRRuntime`), applies bit-exact GPU `FlipX`/`FlipY` compute correction where needed on SteamVR, flushes the D3D11 context before `xrEndFrame`, and publishes `xrLocateViews` IPD and head offset back to `HostToAddonBlock`.
