#pragma once

#include "headset_profile.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace depthxr {

struct VirtualScreenConfig {
    float distance_m = 2.0f;
    float width_m = 2.80f;
    float height_offset_m = 0.0f;
    float curve_radius_m = 3.2f;
    bool use_curved_screen = false;
    int32_t flip_x_override = -1; // -1 = use host default/auto, 0 = off, 1 = force on
    int32_t flip_y_override = -1; // -1 = use host default/auto, 0 = off, 1 = force on
    bool swap_eyes = false;
};

struct StereoFrameInput {
    ID3D11Texture2D* left_texture = nullptr;
    ID3D11Texture2D* right_texture = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dxgi_format = 0;
    uint64_t frame_index = 0;
    VirtualScreenConfig screen;
};

struct HeadsetTelemetry {
    bool connected = false;
    bool session_active = false;
    float head_offset_m[3] = {0.0f, 0.0f, 0.0f};
    float head_quat[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float measured_ipd_mm = 63.0f;
    float display_refresh_hz = 90.0f;
    float frame_time_ms = 0.0f;
    std::string runtime_name;
    std::string status_message;
};

struct BackendInitConfig {
    std::string application_name = "DepthXR";
    std::string custom_profile_json_path;
    bool prefer_curved_cylinder = false;  // Flat floating Quad default; opt in via --curved-screen
    bool prefer_overlay_window = true;    // Use XR_EXTX_overlay floating window when runtime supports it
    bool prefer_passthrough_blend = true; // Prefer ALPHA_BLEND when runtime supports MR passthrough
    bool enable_srgb_swapchain = true;
    bool enable_pose_feedback = true;
    int32_t flip_x_override = -1; // -1 = auto, 0 = off, 1 = force horizontal flip
    int32_t flip_y_override = -1; // -1 = auto (fixes SteamVR/PICO D3D11 V-flip), 0 = off, 1 = force flip
    bool swap_eyes = false;
    float width_scale_offset_m = 0.0f;    // Live host console size adjustment (+ / -)
    float height_offset_m = 0.0f;         // Live host console height adjustment (W / S)
    std::string dump_dir; // Optional diagnostic frame capture directory
};

// Extensible VR/XR Headset Backend interface.
// Implement this interface to add support for additional headsets or transport protocols
// (e.g., Apple Vision Pro / ALVR, Meta Quest Link, Bigscreen Beyond, Play For Dream, etc.).
// DepthXR ships with PicoSpaceProOpenXRBackend ("pico_space_pro") as its primary headset backend.
class IHeadsetBackend {
public:
    virtual ~IHeadsetBackend() = default;

    // Unique machine identifier (e.g., "pico_space_pro")
    virtual std::string id() const = 0;

    // Human-readable name shown in CLI and in-game ReShade overlay
    virtual std::string display_name() const = 0;

    // Static hardware capabilities and cinema defaults for this headset
    virtual const HeadsetProfile& profile() const = 0;

    // Non-destructive check whether the runtime/transport required by this backend is available
    virtual bool probe_runtime(std::string& out_details) const = 0;

    // Initialize XR session and graphics binding using the host's D3D11 device
    virtual bool initialize(
        ID3D11Device* d3d11_device,
        ID3D11DeviceContext* d3d11_context,
        const BackendInitConfig& cfg,
        std::string& out_error) = 0;

    // Submit a synchronized left/right stereo texture pair to the headset compositor
    virtual bool submit_stereo_frame(
        const StereoFrameInput& frame,
        HeadsetTelemetry& out_telemetry) = 0;

    // Recenter virtual screen pose in front of current head pose
    virtual void recenter() = 0;

    // Cleanly release XR swapchains, session, and instance
    virtual void shutdown() = 0;
};

using BackendFactoryFn = std::function<std::unique_ptr<IHeadsetBackend>()>;

class HeadsetBackendRegistry {
public:
    static HeadsetBackendRegistry& instance() {
        static HeadsetBackendRegistry reg;
        return reg;
    }

    void register_backend(const std::string& id, BackendFactoryFn factory) {
        factories_[id] = std::move(factory);
    }

    bool has_backend(const std::string& id) const {
        return factories_.find(id) != factories_.end();
    }

    std::unique_ptr<IHeadsetBackend> create(const std::string& id) const {
        auto it = factories_.find(id);
        if (it == factories_.end()) return nullptr;
        return it->second();
    }

    std::vector<std::string> list_ids() const {
        std::vector<std::string> out;
        out.reserve(factories_.size());
        for (const auto& kv : factories_) {
            out.push_back(kv.first);
        }
        return out;
    }

private:
    std::map<std::string, BackendFactoryFn> factories_;
};

// Optional external C-ABI plugin contract for out-of-tree headset backend DLLs
constexpr uint32_t kHeadsetPluginApiVersion = 1u;
using RegisterExternalBackendsFn = void(*)(HeadsetBackendRegistry* registry, uint32_t api_version);

} // namespace depthxr
