# Adding VR/XR headset backends

DepthXR ships with **`PicoSpaceProOpenXRBackend`** (`pico_space_pro`) for headsets and with a diagnostic backend that needs no headset (`desktop_diagnostic`, which writes frame pairs as PNG files into `--dump-dir`).

A new headset needs no change in the ReShade add-on or in the GPU IPC. `DepthXRHost.exe` hides the headset behind three types in `common/include/depthxr/`:

1. **`IHeadsetBackend`** (`headset_backend.hpp`). The interface that receives the left and right eye image as `ID3D11Texture2D*` and returns `HeadsetTelemetry`.
2. **`HeadsetBackendRegistry`** (`headset_backend.hpp`). Creates backends by name, both the built-in ones and those of plugin DLLs (`--plugin path\to\backend.dll`).
3. **`HeadsetProfile`** (`headset_profile.hpp`). A description of the headset (name, resolution, refresh rate, capabilities), read from JSON.

---

## Option A. Use the OpenXR backend as it is

`pico_space_pro` uses standard OpenXR. A headset with a Windows OpenXR runtime that supports `XR_KHR_D3D11_enable` (SteamVR, Virtual Desktop, ALVR, or Meta Quest Link, for example) should work with it without any change. Only PICO's runtime and SteamVR have been tried so far, both with a PICO Space Pro.

A JSON profile gives the headset its own name:

```json
{
  "display_name": "My OpenXR Headset",
  "capabilities": {
    "per_eye_width": 2560,
    "per_eye_height": 2560,
    "preferred_refresh_hz": 90.0
  }
}
```

```bat
DepthXRHost.exe --backend pico_space_pro --profile profiles\my_headset.json
```

The host shows these four values in its banner and status. Fields that are missing keep the values of the built-in profile. The other fields of `HeadsetProfile` describe the headset for a backend that wants to know, and the built-in backends do not read them. The size, distance and curve of the screen come from the settings of the game. A profile that cannot be read ends the host with exit code 2.

---

## Option B. Implement `IHeadsetBackend` in-tree

A headset needs a backend of its own for vendor OpenXR extensions (eye-tracked foveation, passthrough layers, refresh-rate control) or for a transport other than OpenXR (direct NVENC streaming or a vendor SDK):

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

    // Must remain non-destructive; invoked by --list-backends and --probe.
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

### What the host gives a backend

- **The game's GPU**. The device passed to `initialize()` is on the adapter the game renders on. When that changes, the host shuts the backend down and initializes it again. Keep your own reference (`ComPtr`) to the device for as long as you use it.
- **Finished frames**. The GPU of the game has finished the two textures, so they can go straight into `CopyResource`, a compute shader or a hardware encoder. The format is always `DXGI_FORMAT_R8G8B8A8_UNORM` with display-encoded colour. The textures belong to a ring, so copy them during the call and do not keep them.
- **Calls without a picture**. For up to 2 seconds after a game stops sending frames, and with `--eager-session`, `submit_stereo_frame()` gets null textures and zero size. Keep the frame loop of the headset running then and show nothing.
- **Screen settings**. `frame.screen` carries the current distance, width, height offset, curve radius, curved or flat, flips and swapped eyes, already limited to their ranges.
- **`BackendInitConfig`**. Holds what the command line asked for. `profile_override` is the profile from `--profile`, already read. Respect `enable_pose_feedback`, because the host does not filter the head offset itself.

### What a backend has to report

- **Pacing**. While a session is active nothing else slows the host's loop, so `submit_stereo_frame()` has to wait for the headset's next frame, the way `xrWaitFrame` does.
- **`presented_game_image`**. Set it when this call put the game's picture in front of the eyes. The host counts frames by it and tells a working session from a failing one. A backend that never sets it waits longer and longer after every reconnect.
- **`connected`, `session_active`, `runtime_name`, `status_message`**. Shown in the overlay in the game.
- **Failure**. Return `false` when the session is lost. The host then calls `shutdown()` and tries `initialize()` again after 1.5 seconds, later up to 30 seconds. Set `reconnect_only_on_request` as well when the player ended the session on the headset, and the host waits until the player asks for 3D again.
- **Pose**. `head_offset_m` (metres, relative to the last recenter) drives the micro-parallax in the game. The shader uses the horizontal and the vertical part. `measured_ipd_mm` is only shown in the overlay.

---

## Option C. Ship a plugin DLL

A backend can also live in a DLL of its own, so `DepthXRHost.exe` does not have to be rebuilt. The DLL exports one function, **`depthxr_register_backends_v1`**, that matches `depthxr::RegisterExternalBackendsFn`.

Only that function has C linkage. The registry, the factory and the backend it hands over are C++ objects with virtual methods and standard library members. **Build the plugin with the same MSVC toolset, the same runtime library (`/MD`) and the same Release or Debug configuration as the host.** This is not a stable C ABI. `kHeadsetPluginApiVersion` (2 at present) goes up when one of the types changes, and a plugin has to be built again then.

Put `common/include` and `third_party` on the include path and compile with `/std:c++20`:

```cpp
#include <depthxr/headset_backend.hpp>

#include <chrono>
#include <memory>
#include <thread>

class ExampleCustomBackend final : public depthxr::IHeadsetBackend {
public:
    ExampleCustomBackend() {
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
        ID3D11DeviceContext* context,
        const depthxr::BackendInitConfig&,
        std::string& out_error) override
    {
        if (!device || !context) {
            out_error = "No D3D11 device";
            return false;
        }
        // Take references to the device and the context here and connect to the headset.
        return true;
    }

    bool submit_stereo_frame(
        const depthxr::StereoFrameInput& frame,
        depthxr::HeadsetTelemetry& out_telemetry) override
    {
        // Wait for the headset's next frame here instead.
        std::this_thread::sleep_for(std::chrono::milliseconds(11));

        const bool has_picture = frame.left_texture && frame.right_texture;
        if (has_picture) {
            // Copy both textures to the headset.
        }

        out_telemetry.connected = true;
        out_telemetry.session_active = true;
        out_telemetry.presented_game_image = has_picture;
        out_telemetry.runtime_name = "Example SDK";
        out_telemetry.status_message = "Streaming";
        return true;
    }

    void recenter() override {}
    void shutdown() override {}

private:
    depthxr::HeadsetProfile profile_;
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

The host loads the DLL by its full path and says so when it registers no new backend.

---

## Reference implementation

`host/src/backends/pico_space_pro_openxr.cpp` is a complete backend. It shows how to:

- look for a runtime without starting a session (`probe_runtime`)
- check the GPU and feature level the runtime requires before the session is created (`XR_KHR_D3D11_enable`)
- create the swapchains again when the game changes its resolution
- wait for the GPU before the swapchains are destroyed, as OpenXR requires (`finish_gpu_work` in `gpu_sync.hpp`)
- submit `XrCompositionLayerQuad` and `XR_KHR_composition_layer_cylinder` layers for each eye
- take the head offset, the IPD and the direction for a recenter from `xrLocateViews`
- tell a lost session from one the player ended
