#pragma once

#include "headset_profile.hpp"
#include "stereo_params.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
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
    FlipOverride flip_x_override = FlipOverride::Auto;
    FlipOverride flip_y_override = FlipOverride::Auto;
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
    // True only when this submit put the game's own image in front of the eyes.
    bool presented_game_image = false;
    // Set with a failed submit when the headset ended the session and asked the application
    // not to start it again by itself, which is what leaving from inside the headset does.
    bool reconnect_only_on_request = false;
    float head_offset_m[3] = {0.0f, 0.0f, 0.0f};
    float head_quat[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float measured_ipd_mm = 63.0f;
    float display_refresh_hz = 90.0f;
    float frame_time_ms = 0.0f;
    bool effective_flip_x = false;
    bool effective_flip_y = false;
    std::string runtime_name;
    std::string status_message;
};

struct BackendInitConfig {
    std::string application_name = "DepthXR";
    // Set from --profile. The host reads the file once, before it prints the startup banner, so
    // the backend never parses it again on a reconnect.
    std::optional<HeadsetProfile> profile_override;
    bool prefer_curved_cylinder = false;
    bool prefer_overlay_window = true;
    bool prefer_passthrough_blend = true;
    bool enable_pose_feedback = true;
    FlipOverride flip_x_override = FlipOverride::Auto;
    FlipOverride flip_y_override = FlipOverride::Auto;
    bool swap_eyes = false;
    std::string dump_dir;
};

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

// Plugin contract for out-of-tree headset backend DLLs. The entry point is exported with C
// linkage, but it hands over a C++ registry and std::function factories that build objects with
// virtual methods and std::string members, so a plugin has to be built with the same toolchain,
// standard library and runtime flavour as the host. This is not a stable C ABI.
constexpr uint32_t kHeadsetPluginApiVersion = 2u;
using RegisterExternalBackendsFn = void(*)(HeadsetBackendRegistry* registry, uint32_t api_version);

}
