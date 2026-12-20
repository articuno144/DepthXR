#include "desktop_preview_backend.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace depthxr {

DesktopPreviewBackend::DesktopPreviewBackend() {
    profile_ = make_pico_space_pro_profile();
    profile_.id = "desktop_diagnostic";
    profile_.display_name = "Desktop Diagnostic Sink";
    profile_.vendor = "DepthXR";
    profile_.transport_hint = "Local D3D11 zero-copy verification & PNG capture";
}

bool DesktopPreviewBackend::initialize(
    ID3D11Device* d3d11_device,
    ID3D11DeviceContext* d3d11_context,
    const BackendInitConfig& cfg,
    std::string& out_error)
{
    shutdown();
    if (!d3d11_device || !d3d11_context) {
        out_error = "Null D3D11 device";
        return false;
    }
    device_ = d3d11_device;
    context_ = d3d11_context;
    cfg_ = cfg;
    if (!cfg_.dump_dir.empty()) {
        std::filesystem::create_directories(cfg_.dump_dir);
    }
    return true;
}

bool DesktopPreviewBackend::ensure_staging(uint32_t width, uint32_t height) {
    if (staging_left_ && staging_right_ && staging_w_ == width && staging_h_ == height) {
        return true;
    }
    staging_left_.Reset();
    staging_right_.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging_left_)) ||
        FAILED(device_->CreateTexture2D(&td, nullptr, &staging_right_))) {
        return false;
    }
    staging_w_ = width;
    staging_h_ = height;
    return true;
}

bool DesktopPreviewBackend::dump_png_pair(const StereoFrameInput& frame, uint64_t capture_idx) {
    if (!ensure_staging(frame.width, frame.height)) return false;

    context_->CopyResource(staging_left_.Get(), frame.left_texture);
    context_->CopyResource(staging_right_.Get(), frame.right_texture);
    context_->Flush();

    D3D11_MAPPED_SUBRESOURCE ml{}, mr{};
    if (FAILED(context_->Map(staging_left_.Get(), 0, D3D11_MAP_READ, 0, &ml))) return false;
    if (FAILED(context_->Map(staging_right_.Get(), 0, D3D11_MAP_READ, 0, &mr))) {
        context_->Unmap(staging_left_.Get(), 0);
        return false;
    }

    const uint32_t w = frame.width;
    const uint32_t h = frame.height;
    std::vector<uint8_t> left_rgba(static_cast<size_t>(w) * h * 4);
    std::vector<uint8_t> right_rgba(static_cast<size_t>(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(&left_rgba[static_cast<size_t>(y) * w * 4],
                    static_cast<const uint8_t*>(ml.pData) + static_cast<size_t>(y) * ml.RowPitch,
                    static_cast<size_t>(w) * 4);
        std::memcpy(&right_rgba[static_cast<size_t>(y) * w * 4],
                    static_cast<const uint8_t*>(mr.pData) + static_cast<size_t>(y) * mr.RowPitch,
                    static_cast<size_t>(w) * 4);
    }
    context_->Unmap(staging_right_.Get(), 0);
    context_->Unmap(staging_left_.Get(), 0);

    const std::filesystem::path dir(cfg_.dump_dir);
    char fname_l[128], fname_r[128];
    std::snprintf(fname_l, sizeof(fname_l), "frame_%04llu_left.png", static_cast<unsigned long long>(capture_idx));
    std::snprintf(fname_r, sizeof(fname_r), "frame_%04llu_right.png", static_cast<unsigned long long>(capture_idx));
    stbi_write_png((dir / fname_l).string().c_str(), static_cast<int>(w), static_cast<int>(h), 4, left_rgba.data(), static_cast<int>(w * 4));
    stbi_write_png((dir / fname_r).string().c_str(), static_cast<int>(w), static_cast<int>(h), 4, right_rgba.data(), static_cast<int>(w * 4));
    return true;
}

bool DesktopPreviewBackend::submit_stereo_frame(
    const StereoFrameInput& frame,
    HeadsetTelemetry& out_telemetry)
{
    submitted_count_ += 1;
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::chrono::duration<float, std::milli>(now - last_tp_).count();
    last_tp_ = now;

    if (!cfg_.dump_dir.empty() &&
        frame.left_texture && frame.right_texture && frame.width > 0 && frame.height > 0 &&
        (submitted_count_ == 1 || submitted_count_ % 30 == 0)) {
        dump_png_pair(frame, submitted_count_);
    }

    out_telemetry = {};
    out_telemetry.connected = true;
    out_telemetry.session_active = true;
    out_telemetry.display_refresh_hz = 90.0f;
    out_telemetry.frame_time_ms = dt;
    out_telemetry.runtime_name = "DepthXR Diagnostic Sink";
    out_telemetry.status_message = "Receiving zero-copy stereo frames (diagnostic mode)";
    return true;
}

void DesktopPreviewBackend::shutdown() {
    staging_left_.Reset();
    staging_right_.Reset();
    staging_w_ = staging_h_ = 0;
    device_ = nullptr;
    context_ = nullptr;
}

}
