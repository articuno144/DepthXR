# DepthXR architecture

DepthXR converts 2D DirectX 11 and DirectX 12 PC games into stereoscopic 3D and shows the full-resolution left and right eye frames in a VR/XR headset, starting with **PICO Space Pro**. It does not render the game twice and does not copy frames through system RAM.

The work is split between two processes:

1. **In-game stereo add-on (`DepthXR.addon64`)**. A native C++ ReShade 6.x add-on inside the game's `D3D11` or `D3D12` device.
2. **OpenXR host (`DepthXRHost.exe`)**. A separate process that opens the eye textures through shared NT handles, waits for nothing but its headset, and hands the frames to an `IHeadsetBackend`.

---

## End-to-end pipeline

```mermaid
flowchart LR
    subgraph Game["Game Process (D3D11 / D3D12)"]
        G1["Game Frame Rendering\n(Color + Hardware Depth Buffer)"]
        G2["DepthTracker + DepthAligner\n(Pick Buffer / Copy Before Clear / Lens Fit)"]
        G3["Pass 1: CS_PrepareDepth\n(Linearize + HUD Mask + Edge Dilation + Shift)"]
        G4["Pass 2: CS_StereoSynthesize\n(Find the Source of Each Eye Pixel)"]
        G5["Pass 3: CS_TemporalInpaint\n(Fringe Cleaning + Hole Filling)"]
        G6["Pass 4: CS_DesktopPreview\n(Optional SBS / Anaglyph / Depth / Mask)"]
        G1 --> G2 --> G3 --> G4 --> G5 --> G6
    end

    subgraph IPC["Zero-Copy GPU IPC (Local\\DepthXR_IPC_v1)"]
        I1["Ring of 3 Shared Textures per Eye\n(RGBA8, DXGI NT Handles)"]
        I2["Shared GPU Fence\n(ID3D11Fence / ID3D12Fence)"]
        I3["Settings and Telemetry\n(Screen Geometry, Head Offset, IPD, Status)"]
    end

    subgraph Host["DepthXRHost.exe (Independent Process)"]
        H1["IpcConsumer\n(Same GPU by LUID + Newest Finished Frame)"]
        H2["HeadsetBackendRegistry\n(Built-in Backends + Plugin DLLs)"]
        H3["PicoSpaceProOpenXRBackend\n(OpenXR XR_KHR_D3D11_enable)"]
        H4["Stereo OpenXR Layers\n(Quad or Cylinder)"]
        H1 --> H2 --> H3 --> H4
    end

    G5 -->|"Signal(fence, frame)"| I2
    G5 -->|"VRAM only"| I1
    I1 --> H1
    I2 -->|"Completed value"| H1
    H3 -->|"xrLocateViews: head offset, IPD"| I3
    I3 -->|"Head offset: micro-parallax"| G4
    H4 -->|"PICO Connect / SteamVR\nor Virtual Desktop"| HMD["PICO Space Pro\n(3840x3552 Micro-OLED / eye)"]
```

---

## 1. Finding the depth (`addon/src/depth_tracker.*`, `common/include/depthxr/depth_aligner.hpp`)

Many games clear or overwrite their depth buffer before they draw the interface or run post-processing. Whoever reads depth at `Present()` then gets an empty buffer or one that holds only the HUD. `DepthTracker` handles this the same way on DirectX 11 and DirectX 12.

- **Choice of the buffer**. Every depth buffer gets a score per frame from its size and shape compared with the back buffer and from the draw calls and vertices that went into it. The best one with at least 4 draw calls wins, so logos and menus without 3D geometry stay flat. Multisampled buffers, texture arrays and mip chains are left out, because the engines cannot copy them. The overlay can lock a buffer by hand.
- **Copy before a clear**. The buffer chosen in the previous frame is copied when the game clears it after at least 6 draw calls and 300 vertices. The richest copy of a frame is kept. It is used when the live buffer ends the frame with fewer than half as many draw calls, or fewer than 4. *Terra Nil* (DirectX 12) needs this.
- **Standard-Z or Reversed-Z**. Decided by the value the game clears the buffer to (below 0.5 is Reversed-Z). A buffer that is never cleared takes the answer of the busiest depth buffer with the same shape, and without one the format decides (floating-point depth is Reversed-Z). The overlay can override it.
- **Viewport**. With dynamic resolution or an upscaler the scene fills only a part of the depth texture. The tracker keeps the viewport that received the most vertices, and the shader reads depth only inside it.
- **One device, one swap chain**. Depth buffers belong to the device that made them, so the probe devices of Unreal Engine 4 and the devices of other add-ons do not mix in. When a game has several windows, the add-on follows the largest back buffer. A smaller one takes over after 120 presents without a frame from the current one.

The engines copy the chosen buffer into a typeless texture of their own. They never change how the game creates its resources.

### Depth alignment

Some games bend the finished picture with a lens effect and leave the depth as it was. `CS_DownsampleAlign` writes the brightness of the picture and the disparity of the depth into a `320x180` `R8G8_UNORM` texture that the CPU reads back a few frames later. `DepthAligner` then looks for the scale and the radial lens term under which the colour edges fall on the depth edges, using at most 2048 edge samples.

- A frame counts only when it has enough edges and when the colour edges account for at least a quarter of the depth edges in both directions. A menu, a map or a video over the scene has nothing to do with the depth and changes nothing.
- The search accepts only warps that keep the edge of the picture near the edge of the depth, which is how lens effects are built.
- It samples every 24 frames while it calibrates, every 300 frames once the game turns out to be aligned 1:1, and every 30 frames while it follows a correction. *Journey* changes its lens with the camera and is followed this way.

---

## 2. Compute shader pipeline (`addon/src/shaders/stereo_dibr.hlsl`)

All passes are `cs_5_0`. The settings reach the shader inside the ranges of `depthxr::limits` (`common/include/depthxr/stereo_params.hpp`), which the overlay, the hotkeys and the profile loader all apply.

### Pass 1 (`CS_PrepareDepth`)

- Reads the depth inside the game's viewport, through the lens warp the aligner found, and linearizes it to $d \in [0, 1]$.
- Marks pixels at the near plane as HUD (`hud_protection`, `hud_depth_threshold`). The HUD moves as one piece by `hud_parallax_offset`, which is 0 by default. A positive value puts it behind the screen.
- Widens foreground edges by `edge_dilation_px`, at most 4 pixels. An active lens correction adds one. Up to 9 pixels outside an edge, a pixel whose colour is a blend of foreground and background, as in hair, fur or glass, moves with the foreground too. A HUD pixel never lends its depth to its neighbours.
- Turns depth into a shift in pixels, where $c$ is `convergence`, $W$ the width of the eye image and $m$ is `max_disparity_pct` in pixels:

$$\text{shift}(d) = \text{clamp}\!\left(\left(\frac{1}{c + 0.08} - \frac{1}{d + 0.08}\right) \cdot 0.0055 \cdot \text{separation} \cdot W,\; -0.6\,m,\; +m\right)$$

- Fades the shift to nothing at the left and right edge of the picture, over 3.2 % of the width or 1.6 times the shift, whichever is wider. Neither eye then needs picture from outside the frame, and the picture never folds over itself.

### Pass 2 (`CS_StereoSynthesize`)

- Works on rows of 64 pixels. Each group loads its part of the prepared depth into group memory, as far to either side as the widest shift the settings allow, at most 480 pixels. For each eye a pixel then tries only the columns that the shifts in that part can bring to it.
- The left eye sees a pixel at $x - \text{shift}(d)$, the right eye at $x + \text{shift}(d)$. Both also get a shift from the head position that grows towards the viewer. It stays below half a pixel by default and below 1.4 pixels at full `micro_parallax_strength`.
- Neighbouring pixels on one surface form a segment, and the shader solves for the exact position inside it. Where surfaces overlap, the nearest wins. At a depth cliff only the foreground side is drawn, because the background side still carries blurred foreground colour.
- Colours above 1, which only a floating-point back buffer can hold, are scaled down by their largest channel.
- The alpha channel tells the next pass what a pixel is: a hole (below 0.05), HUD (0.075), or scene from 0.10 for the nearest to 1.00 for the farthest depth.

### Pass 3 (`CS_TemporalInpaint`)

- Cleans background pixels within 14 pixels of a hole when their colour is a blend with the foreground edge (halos, bokeh, bloom). All other scene pixels and the HUD leave this pass as they are.
- Fills a hole from the background beside it. The search goes up to 112 pixels, stops at the first continuous layer behind the foreground, skips blended pixels and averages a patch of 15 samples over several rows, which avoids horizontal streaks.
- `temporal_blend` mixes in the previous frame and is 0 by default.

### Pass 4 (`CS_DesktopPreview`, optional)

The monitor shows the plain game by default. `F10` cycles through a side-by-side picture (each eye in half the width), a red-cyan anaglyph, the depth map with the HUD marked green, and the mask of filled holes. The preview is drawn over the back buffer after the eye textures are finished, so it never changes what the headset shows.

### GPU time

Passes 1 to 3 for both eyes on an RTX 5090, median of 200 frames, measured with D3D11 timestamp queries on synthetic scenes:

| Scene and settings | `2560x1440` per eye | `3840x2160` per eye |
| :--- | :---: | :---: |
| Large objects, default settings | 0.5 ms | 1.2 ms |
| Picture full of thin stems, default settings | 0.9 ms | 2.5 ms |
| Thin stems, `separation` 4 and `max_disparity_pct` 6 | 1.7 ms | 4.9 ms |

Pass 2 takes most of it. Its time grows with the spread of the shifts in a neighbourhood and with the number of holes.

---

## 3. Zero-copy GPU IPC (`common/include/depthxr/ipc_protocol.hpp`)

Two 4K RGBA8 textures are 66 MB per frame, which makes 6 GB/s at 90 FPS. DepthXR keeps them in VRAM and passes only handles and numbers through a small shared memory block.

**Shared block (`Local\DepthXR_IPC_v1`, protocol v3)**. The name is the same for every protocol version, so an add-on and a host from different releases still see each other's version and can report it.

- `AddonToHostBlock` is written by one game at a time. A process claims `producer_pid` with compare-exchange when it publishes its first frame and gives it back when it ends. Another process that loads the add-on writes nothing while that game keeps its heartbeat fresh (2.5 s). The block holds the GPU's `LUID`, the texture and fence handles, `generation`, `first_frame_index`, `latest_frame_index`, the virtual screen settings, and the status shown by the host.
- `HostToAddonBlock` holds the host's heartbeat, `headset_connected`, `head_offset_m`, the measured IPD, the headset frame rate, and the names and status text shown in the overlay. The add-on writes only its two counters, `recenter_seq` and `reconnect_seq`.

**Textures and fence**. Each eye has a ring of 3 `R8G8B8A8_UNORM` textures. Frame N is in slot `N % 3` and is finished once the fence reaches N.

- **D3D11** creates them with `D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE` and a fence with `D3D11_FENCE_FLAG_SHARED`.
- **D3D12** creates them with `D3D12_HEAP_FLAG_SHARED` and `D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS`, and a fence with `D3D12_FENCE_FLAG_SHARED`.
- `generation` is 0 while the add-on replaces the handles, for example after a resize, and gets a new value afterwards. The host copies the handles only when the value is the same before and after.

**Host side (`host/src/ipc_consumer.cpp`)**.

- Creates its D3D11 device on the adapter with the game's `LUID` and duplicates the handles out of the game process. That needs no administrator rights unless the game runs with them.
- Takes the newest frame the fence reports as finished and never waits for the game. Without a fence it shows the frame before the newest.
- Runs at `HIGH_PRIORITY_CLASS` and asks for GPU thread priority 7, so a game that fills the GPU queue does not hold up the copy into the headset's swapchain.
- Waits until the GPU has finished its copies before it lets go of the game's textures or destroys the headset's swapchains (`common/include/depthxr/gpu_sync.hpp`).
- Counts a game as alive while its process exists. A game that stops presenting for a while, for example during loading, keeps its host.

---

## 4. OpenXR host (`host/src/main.cpp`, `host/src/backends/pico_space_pro_openxr.cpp`)

### When the host holds the headset

- The OpenXR session starts with the first frame of a game and ends when the game closes or stops sending frames for 2 seconds (stereo turned off with `F9`, for example). `--eager-session` starts it at once.
- With `--auto-exit`, which the add-on passes, the host exits when the game is gone, or after 25 seconds without any game. Before that it looks for another game that has started in the meantime.
- A lost session or OpenXR instance is started again without being asked. The wait after a failure is 1.5 seconds and doubles up to 30 seconds until a session has shown something.
- When the session ends with `XR_SESSION_STATE_EXITING`, as when the player leaves from inside the headset, the host stays out. It comes back on request (`F12` in the game, `Ctrl+Alt+V`, or `C` in its window) or when another game starts.
- Only one host runs at a time. A second one exits at once. Each start records the path of the host in `HKCU\Software\DepthXR\HostPath`, where the add-on looks when neither `DepthXR.json` nor the game's folder names a host.

### What the backend does

- Creates one swapchain per eye in the size of the game's eye textures and copies each frame into it. Only `R8G8B8A8` swapchain formats qualify, since the copy is a plain `CopyResource`. A runtime that offers none, or that needs another GPU than the game's, gets an error that says so.
- Shows them as `XrCompositionLayerQuad`, `2.80 m` wide at `2.0 m` by default. `--curved-screen` or the checkbox in the overlay asks for `XR_KHR_composition_layer_cylinder`. The screen keeps its width, and a runtime without cylinder layers shows the flat screen.
- Places the screen at the height of your eyes and in the direction you look, once `XR_SESSION_STATE_FOCUSED` comes with a valid pose, and again on a recenter.
- Asks for `XR_EXTX_overlay` and for alpha blending when the runtime offers them. Without either, the area around the screen is dark.
- Flips the picture in both directions on SteamVR, which shows D3D11 layers mirrored and upside down, and leaves it alone on PICO's own runtime. The overlay, the command line and the host window can override this.
- Sends the head offset and the measured IPD back through `HostToAddonBlock`. The shader uses the horizontal and vertical head offset. The IPD is only shown in the overlay.
