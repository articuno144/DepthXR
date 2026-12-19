#pragma once

#include "depth_tracker.hpp"

#include <depthxr/ipc_protocol.hpp>
#include <depthxr/stereo_params.hpp>

#include <reshade.hpp>

#include <cstdint>
#include <memory>

namespace depthxr {

struct StereoGpuCB {
    uint32_t color_size[2];
    uint32_t depth_size[2];
    uint32_t out_size[2];
    float separation;
    float convergence;

    float max_disparity_pct;
    float depth_near;
    float depth_far;
    float inpaint_strength;

    float temporal_blend;
    float depth_edge_threshold;
    float hud_depth_threshold;
    float hud_parallax_offset;

    float head_offset_x;
    float head_offset_y;
    float micro_parallax_strength;
    int32_t edge_dilation_px;

    uint32_t reversed_z;
    uint32_t log_depth;
    uint32_t flip_depth_y;
    uint32_t hud_protection;

    uint32_t has_valid_depth;
    uint32_t has_history;
    uint32_t preview_mode;
    uint32_t frame_index;

    // Active D3D11/D3D12 sub-viewport rect inside the depth texture (DRS / FSR / ScreenPercentage)
    float depth_vp_origin[2];
    float depth_vp_scale[2];

    // Color-to-Depth UV alignment (auto-calibrated or manual overscan scale / offset / radial lens)
    float depth_align_scale[2];
    float depth_align_offset[2];

    float depth_lens_k1;
    float _pad_align[3];
};
static_assert(sizeof(StereoGpuCB) % 16 == 0, "Constant buffer must be 16-byte aligned");

struct StereoPublishInfo {
    uint64_t left_handles[kRingSlots] = {};
    uint64_t right_handles[kRingSlots] = {};
    uint64_t fence_handle = 0;
    uint32_t eye_width = 0;
    uint32_t eye_height = 0;
    uint32_t dxgi_format = 0;
    uint32_t adapter_luid_low = 0;
    int32_t  adapter_luid_high = 0;
    GraphicsApi api = GraphicsApi::Unknown;
    bool resources_recreated = false;
};

struct StereoFrameResult {
    uint64_t published_frame_index = 0;
    uint32_t published_slot = 0;
    float gpu_submit_ms = 0.0f;
    bool ok = false;
};

class IStereoDibrEngine {
public:
    virtual ~IStereoDibrEngine() = default;

    virtual bool initialize(reshade::api::device* device) = 0;
    virtual void shutdown() = 0;

    virtual StereoFrameResult process_frame(
        reshade::api::effect_runtime* runtime,
        reshade::api::command_list* cmd_list,
        reshade::api::resource backbuffer,
        const SelectedDepthResult& depth,
        const StereoSettings& settings,
        const float head_offset_m[3],
        bool from_present,
        StereoPublishInfo& out_pub) = 0;

    virtual std::string get_depth_align_status() const { return "Aligned (1:1)"; }
    virtual void request_recalibrate_depth_align() {}
};

std::unique_ptr<IStereoDibrEngine> create_d3d11_stereo_engine();
std::unique_ptr<IStereoDibrEngine> create_d3d12_stereo_engine();

} // namespace depthxr
