#pragma once

#include <depthxr/headset_backend.hpp>

#include <d3d11.h>
#include <wrl/client.h>
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace depthxr {

std::string read_active_openxr_runtime_json();
bool host_process_is_elevated();

class PicoSpaceProOpenXRBackend final : public IHeadsetBackend {
public:
    PicoSpaceProOpenXRBackend();
    ~PicoSpaceProOpenXRBackend() override;

    std::string id() const override { return "pico_space_pro"; }
    std::string display_name() const override { return profile_.display_name + " (OpenXR)"; }
    const HeadsetProfile& profile() const override { return profile_; }

    bool probe_runtime(std::string& out_details) const override;

    bool initialize(
        ID3D11Device* d3d11_device,
        ID3D11DeviceContext* d3d11_context,
        const BackendInitConfig& cfg,
        std::string& out_error) override;

    bool submit_stereo_frame(
        const StereoFrameInput& frame,
        HeadsetTelemetry& out_telemetry) override;

    void recenter() override;
    void shutdown() override;

private:
    struct EyeSwapchain {
        XrSwapchain handle = XR_NULL_HANDLE;
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<XrSwapchainImageD3D11KHR> images;
    };

    bool ensure_swapchains(uint32_t width, uint32_t height, uint32_t src_format, std::string& out_error);
    void destroy_swapchains();
    void poll_xr_events();
    void mark_session_lost(std::string reason);
    bool copy_into_swapchain(EyeSwapchain& sc, ID3D11Texture2D* src_tex, bool flip_x, bool flip_y);
    bool ensure_flip_resources(uint32_t width, uint32_t height, DXGI_FORMAT fmt);
    bool flip_warning_ready();
    void destroy_flip_resources();

    HeadsetProfile profile_;
    BackendInitConfig cfg_;

    // The consumer drops its own references when it recreates the device, so the backend holds
    // these for as long as it uses them instead of relying on the runtime to keep them alive.
    Microsoft::WRL::ComPtr<ID3D11Device> d3d11_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d11_context_;

    XrInstance xr_instance_ = XR_NULL_HANDLE;
    XrSystemId xr_system_id_ = XR_NULL_SYSTEM_ID;
    XrSession xr_session_ = XR_NULL_HANDLE;
    XrSpace local_space_ = XR_NULL_HANDLE;

    XrSessionState session_state_ = XR_SESSION_STATE_UNKNOWN;
    bool session_running_ = false;
    bool session_lost_ = false;
    std::string session_lost_reason_;
    std::string swapchain_error_;
    bool flip_shader_failed_ = false;
    std::chrono::steady_clock::time_point last_flip_warn_tp_{};
    bool cylinder_supported_ = false;
    bool overlay_active_ = false;
    XrEnvironmentBlendMode chosen_blend_mode_ = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    int64_t chosen_swapchain_format_ = 0;

    EyeSwapchain left_sc_;
    EyeSwapchain right_sc_;
    uint64_t last_copied_frame_idx_ = 0;
    bool swapchains_populated_ = false;
    bool last_copied_flip_x_ = false;
    bool last_copied_flip_y_ = false;
    bool last_copied_swap_eyes_ = false;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> flip_cs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> flip_cb_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> flip_temp_tex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> flip_temp_uav_;
    uint32_t flip_w_ = 0;
    uint32_t flip_h_ = 0;
    DXGI_FORMAT flip_fmt_ = DXGI_FORMAT_UNKNOWN;

    std::string runtime_name_;
    float recenter_origin_[3] = { 0.0f, 1.35f, 0.0f };
    float recenter_yaw_ = 0.0f;
    bool need_recenter_ = true;
    bool recenter_valid_ = false;
    bool anchored_from_placeholder_ = false;
    bool had_valid_input_ = false;
    uint32_t valid_pose_wait_frames_ = 0;

    std::chrono::steady_clock::time_point last_submit_tp_ = std::chrono::steady_clock::now();
    float smoothed_frame_ms_ = 11.1f;
};

}
