# Extending DepthXR with Custom VR/XR Headset Backends

DepthXR ships with **`PicoSpaceProOpenXRBackend`** (`pico_space_pro`) as its primary VR headset implementation, alongside a headset-free diagnostic sink (`desktop_diagnostic`).

To make supporting other headsets straightforward without touching the ReShade add-on or GPU IPC layer, `DepthXRHost.exe` decouples stereo frame transport behind three clean abstractions in `common/include/depthxr/`:

1. **`HeadsetProfile`** (`headset_profile.hpp`) — hardware specifications (per-eye resolution, FoV, PPD, refresh rate, capability flags) and virtual cinema screen defaults, serializable to/from JSON (`profiles/*.json`).
2. **`IHeadsetBackend`** (`headset_backend.hpp`) — pure virtual interface receiving synchronized `ID3D11Texture2D*` Left/Right eye textures directly in VRAM and returning `HeadsetTelemetry`.
3. **`HeadsetBackendRegistry`** (`headset_backend.hpp`) — runtime registry supporting both **compiled-in backends** and **out-of-tree C-ABI plugin DLLs** (`--plugin path/to/backend.dll`).

---

## Option A: Override Hardware Profile Only (No Code Required)

If your target headset already exposes a standard Windows OpenXR runtime (via SteamVR, Virtual Desktop, ALVR, Meta Quest Link, etc.), you can often reuse the OpenXR compositor pipeline immediately with a custom JSON profile:

```json
{
  "id": "custom_openxr_hmd",
  "display_name": "My OpenXR Headset",
  "vendor": "Vendor Name",
  "transport_hint": "OpenXR via SteamVR / Virtual Desktop",
  "capabilities": {
    "per_eye_width": 2560,
    "per_eye_height": 2560,
    "horizontal_fov_deg": 102.0,
    "ppd": 28.0,
    "preferred_refresh_hz": 90.0,
    "supports_cylinder_layer": true,
    "supports_foveated_streaming": false,
    "supports_direct_displayport": false,
    "supports_eye_tracking": false,
    "supports_passthrough": true
  },
  "virtual_screen": {
    "distance_m": 2.1,
    "width_m": 2.3,
    "curve_radius_m": 3.0,
    "use_curved_screen": true,
    "default_ipd_mm": 64.0
  }
}
```

Launch the host with:

```bat
DepthXRHost.exe --backend pico_space_pro --profile profiles\my_headset.json
```

---

## Option B: Implement `IHeadsetBackend` In-Tree

For headsets that need vendor-specific OpenXR extensions (e.g., eye-tracked foveation, passthrough composition layers, vendor refresh-rate APIs) or custom non-OpenXR transports (e.g., direct NVENC/HEVC streaming to Apple Vision Pro, custom USB/DisplayPort SDKs):

1. Create `host/src/backends/my_headset_backend.hpp` and `.cpp` implementing `depthxr::IHeadsetBackend`.
2. Add the `.cpp` file to `host/CMakeLists.txt`.
3. Register your factory in `register_builtin_backends()` inside `host/src/main.cpp`:

```cpp
reg.register_backend("my_headset", []() {
    return std::make_unique<depthxr::MyHeadsetBackend>();
});
```

### Interface Contract (`common/include/depthxr/headset_backend.hpp`)

```cpp
class IHeadsetBackend {
public:
    virtual ~IHeadsetBackend() = default;

    // Unique CLI identifier, e.g. "pico_space_pro", "vision_pro_alvr", "quest3_link"
    virtual std::string id() const = 0;

    // Human-readable label shown in CLI and ReShade ImGui overlay
    virtual std::string display_name() const = 0;

    // Static hardware capabilities & default virtual cinema screen metrics
    virtual const HeadsetProfile& profile() const = 0;

    // Non-destructive runtime availability check used by --list-backends and --probe
    virtual bool probe_runtime(std::string& out_details) const = 0;

    // Called once on the exact ID3D11Device matching the game's GPU adapter LUID
    virtual bool initialize(
        ID3D11Device* d3d11_device,
        ID3D11DeviceContext* d3d11_context,
        const BackendInitConfig& cfg,
        std::string& out_error) = 0;

    // Called once per game frame AFTER the GPU has already waited on the shared fence.
    // frame.left_texture and frame.right_texture are valid VRAM textures on d3d11_device.
    virtual bool submit_stereo_frame(
        const StereoFrameInput& frame,
        HeadsetTelemetry& out_telemetry) = 0;

    // Re-anchor the virtual cinema screen in front of the current headset pose
    virtual void recenter() = 0;

    // Release swapchains, encoders, sessions, and GPU resources
    virtual void shutdown() = 0;
};
```

### Key Guarantees Provided by `DepthXRHost`
- **Same-GPU Guarantee**: `d3d11_device` passed to `initialize()` is guaranteed to reside on the same physical GPU adapter LUID as the game process. If the game moves to another adapter, the host calls `shutdown()` and `initialize()` again automatically.
- **GPU Synchronization Guarantee**: Before `submit_stereo_frame()` is called, `IpcConsumer` has already queued `ID3D11DeviceContext4::Wait(shared_fence, frame.frame_index)` on `d3d11_context`. You can immediately call `CopyResource`, `CopySubresourceRegion`, or pass `frame.left_texture` / `frame.right_texture` into a D3D11 shader or hardware encoder (NVENC / AMF / QSV) without CPU stalls.
- **Live Cinema Geometry**: `frame.screen` carries real-time updates from the in-game ReShade ImGui sliders (`distance_m`, `width_m`, `curve_radius_m`, `use_curved_screen`).
- **Live Pose Feedback**: Populate `out_telemetry.head_offset_m[3]`, `out_telemetry.head_quat[4]`, and `out_telemetry.measured_ipd_mm` inside `submit_stereo_frame()` to enable window-like micro-parallax in the game add-on automatically.

---

## Option C: Ship an External C-ABI Plugin DLL (Out-of-Tree)

Third-party developers can distribute headset backends as standalone DLLs without recompiling `DepthXRHost.exe`.

Export a single C function named **`depthxr_register_backends_v1`** matching `depthxr::RegisterExternalBackendsFn`:

```cpp
#include <depthxr/headset_backend.hpp>
#include <memory>

class ExampleCustomBackend final : public depthxr::IHeadsetBackend {
public:
    ExampleCustomBackend() {
        profile_ = depthxr::make_pico_space_pro_profile();
        profile_.id = "example_hmd";
        profile_.display_name = "Example HMD";
        profile_.vendor = "Example Corp";
    }

    std::string id() const override { return "example_hmd"; }
    std::string display_name() const override { return "Example HMD (Custom SDK)"; }
    const depthxr::HeadsetProfile& profile() const override { return profile_; }

    bool probe_runtime(std::string& out_details) const override {
        out_details = "Example SDK runtime available";
        return true;
    }

    bool initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* ctx,
        const depthxr::BackendInitConfig& cfg,
        std::string& out_error) override
    {
        device_ = device;
        ctx_ = ctx;
        (void)cfg;
        (void)out_error;
        return device_ != nullptr && ctx_ != nullptr;
    }

    bool submit_stereo_frame(
        const depthxr::StereoFrameInput& frame,
        depthxr::HeadsetTelemetry& out_telemetry) override
    {
        // Consume frame.left_texture & frame.right_texture directly on GPU here
        out_telemetry.connected = true;
        out_telemetry.session_active = true;
        out_telemetry.runtime_name = "Example SDK";
        out_telemetry.status_message = "Streaming";
        (void)frame;
        return true;
    }

    void recenter() override {}
    void shutdown() override { device_ = nullptr; ctx_ = nullptr; }

private:
    depthxr::HeadsetProfile profile_;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
};

extern "C" __declspec(dllexport)
void depthxr_register_backends_v1(
    depthxr::HeadsetBackendRegistry* registry,
    uint32_t api_version)
{
    if (!registry || api_version != depthxr::kHeadsetPluginApiVersion) {
        return;
    }
    registry->register_backend("example_hmd", []() {
        return std::make_unique<ExampleCustomBackend>();
    });
}
```

Load and verify the plugin at runtime:

```bat
DepthXRHost.exe --plugin my_headset_plugin.dll --list-backends
DepthXRHost.exe --plugin my_headset_plugin.dll --backend example_hmd
```

---

## Reference Implementation

See `host/src/backends/pico_space_pro_openxr.hpp` and `host/src/backends/pico_space_pro_openxr.cpp` for a complete production reference implementing:
- Non-destructive OpenXR instance & system probing (`probe_runtime`)
- `XR_KHR_D3D11_enable` adapter LUID validation and graphics binding
- Dynamic swapchain reallocation on game window resize (tested 1080p <-> 4K live)
- `XR_KHR_composition_layer_cylinder` with automatic `XrCompositionLayerQuad` fallback
- `xrLocateViews` IPD & head-offset tracking with live recentering
