#pragma once

#include <depthxr/headset_backend.hpp>

#include <d3d11.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <string>

namespace depthxr {

class DesktopPreviewBackend final : public IHeadsetBackend {
public:
    DesktopPreviewBackend();
    ~DesktopPreviewBackend() override { shutdown(); }

    std::string id() const override { return "desktop_diagnostic"; }
    std::string display_name() const override { return "Desktop Diagnostic Sink (No HMD)"; }
    const HeadsetProfile& profile() const override { return profile_; }

    bool probe_runtime(std::string& out_details) const override {
        out_details = "Always available (D3D11 zero-copy diagnostic verifier)";
        return true;
    }

    bool initialize(
        ID3D11Device* d3d11_device,
        ID3D11DeviceContext* d3d11_context,
        const BackendInitConfig& cfg,
        std::string& out_error) override;

    bool submit_stereo_frame(
        const StereoFrameInput& frame,
        HeadsetTelemetry& out_telemetry) override;

    void recenter() override {}
    void shutdown() override;

private:
    static constexpr uint32_t kMaxDumpPairs = 32;

    bool ensure_staging(uint32_t width, uint32_t height);
    bool dump_png_pair(const StereoFrameInput& frame, uint64_t capture_idx);

    HeadsetProfile profile_;
    BackendInitConfig cfg_;
    // The consumer drops its own references when it recreates the device, so the backend holds
    // these for as long as it uses them.
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_left_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_right_;
    uint32_t staging_w_ = 0;
    uint32_t staging_h_ = 0;
    uint64_t last_frame_index_ = 0;
    uint64_t new_frames_ = 0;
    uint32_t dumps_written_ = 0;
    std::chrono::steady_clock::time_point last_tp_ = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point next_submit_tp_ = std::chrono::steady_clock::now();
};

}
