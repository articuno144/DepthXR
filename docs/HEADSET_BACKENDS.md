# Adding VR/XR headset backends

DepthXR ships with **`PicoSpaceProOpenXRBackend`** (`pico_space_pro`) as its primary VR headset implementation, alongside a headset-free diagnostic backend (`desktop_diagnostic`).

To support other headsets without modifying the ReShade add-on or GPU IPC protocol, `DepthXRHost.exe` separates frame transport behind three abstractions in `common/include/depthxr/`:

1. **`HeadsetProfile`** (`headset_profile.hpp`). Hardware specs (per-eye resolution, FoV, PPD, refresh rate, capability flags) and default virtual screen geometry, serialized to and from JSON (`profiles/*.json`).
2. **`IHeadsetBackend`** (`headset_backend.hpp`). Pure virtual interface receiving synchronized `ID3D11Texture2D*` Left and Right textures in VRAM and returning `HeadsetTelemetry`.
3. **`HeadsetBackendRegistry`** (`headset_backend.hpp`). Runtime factory registry supporting compiled-in backends and external C-ABI plugin DLLs (`--plugin path/to/backend.dll`).

---

## Option A. Override the hardware profile (no code)

If your headset exposes a standard Windows OpenXR runtime (SteamVR, Virtual Desktop, ALVR, or Meta Quest Link), pass a custom JSON profile directly:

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
    "use_curved_screen": false,
    "default_ipd_mm": 64.0
  }
}
```

Launch the host with that profile:

```bat
DepthXRHost.exe --backend pico_space_pro --profile profiles\my_headset.json
```

---

## Option B. Implement `IHeadsetBackend` in-tree

Use an in-tree backend when a headset needs vendor OpenXR extensions (eye-tracked foveation, passthrough layers, refresh-rate control) or a non-OpenXR transport (direct NVENC streaming or a vendor SDK):

1. Create `host/src/backends/my_headset_backend.hpp` and `.cpp` implementing `depthxr::IHeadsetBackend`.
2. Add the `.cpp` file to `host/CMakeLists.txt`.
3. Register the factory in `register_builtin_backends()` in `host/src/main.cpp`:

```cpp
reg.register_backend("my_headset", []() {
    return std::make_unique<depthxr::MyHeadsetBackend>();
});
```

### Interface contract (`common/include/depthxr/headset_backend.hpp`)

```cpp
class IHeadsetBackend {
public:
    virtual ~IHeadsetBackend() = default;

    virtual std::string id() const = 0;
    virtual std::string display_name() const = 0;
    virtual const HeadsetProfile& profile() const = 0;

    // Must be non-destructive (used by --list-backends and --probe).
    virtual bool probe_runtime(std::string& out_details) const = 0;

    virtual bool initialize(
        ID3D11Device* d3d11_device,
        ID3D11DeviceContext* d3d11_context,
        const BackendInitConfig& cfg,
        std::string& out_error) = 0;

    virtual bool submit_stereo_frame(
        const StereoFrameInput& frame,
        HeadsetTelemetry& out_telemetry) = 0;

    virtual void recenter() = 0;
    virtual void shutdown() = 0;
};
```

### Guarantees provided by `DepthXRHost`

- **Same physical GPU**. `d3d11_device` passed to `initialize()` resides on the same GPU adapter LUID as the game process. If the game switches adapters, the host shuts down and re-initializes the backend.
- **GPU fence wait completed**. Before `submit_stereo_frame()` runs, `IpcConsumer` queues `ID3D11DeviceContext4::Wait` on `d3d11_context` (or picks up an already-completed ring slot). Backends can pass `frame.left_texture` and `frame.right_texture` directly into `CopyResource`, compute shaders, or hardware encoders (NVENC, AMF, QSV) without CPU stalls.
- **Live screen updates**. `frame.screen` carries real-time updates from in-game sliders and hotkeys (`distance_m`, `width_m`, `curve_radius_m`, `use_curved_screen`, `height_offset_m`, flip and swap flags).
- **Pose feedback**. Writing `out_telemetry.head_offset_m[3]`, `out_telemetry.head_quat[4]`, and `out_telemetry.measured_ipd_mm` inside `submit_stereo_frame()` feeds live head micro-parallax back to the game add-on.

---

## Option C. Ship an external C-ABI plugin DLL

External backends can ship as standalone DLLs without recompiling `DepthXRHost.exe`. Export one C symbol named **`depthxr_register_backends_v1`** matching `depthxr::RegisterExternalBackendsFn`:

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

Load and test the plugin at runtime:

```bat
DepthXRHost.exe --plugin my_headset_plugin.dll --list-backends
DepthXRHost.exe --plugin my_headset_plugin.dll --backend example_hmd
```

---

## Reference implementation

Read `host/src/backends/pico_space_pro_openxr.hpp` and `host/src/backends/pico_space_pro_openxr.cpp` for a complete backend implementing:

- Non-destructive OpenXR instance and system probing (`probe_runtime`)
- `XR_KHR_D3D11_enable` adapter LUID verification and graphics binding
- Dynamic swapchain reallocation on game resize (`1080p <-> 4K`)
- `XrCompositionLayerQuad` default floating window and opt-in `XR_KHR_composition_layer_cylinder`
- `xrLocateViews` IPD and head-offset tracking with gaze-yaw recentering
