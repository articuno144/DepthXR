#pragma once

#include "depth_tracker.hpp"

#include <depthxr/ipc_protocol.hpp>
#include <depthxr/stereo_params.hpp>

#include <string>

namespace depthxr {

struct AddonUiState {
    StereoSettings* settings = nullptr;
    DepthTracker* depth_tracker = nullptr;
    const SharedMemoryBlock* ipc_shm = nullptr;

    std::string profile_path;
    std::string active_api_name;
    std::string last_depth_summary;
    std::string depth_align_status;
    uint32_t eye_width = 0;
    uint32_t eye_height = 0;
    float addon_gpu_ms = 0.0f;
    float game_fps = 0.0f;
    uint64_t published_frames = 0;
    bool has_valid_depth = false;
    bool request_save_profile = false;
    bool request_reset_defaults = false;
    bool request_recenter = false;
    bool request_reconnect_vr = false;
    bool request_launch_host = false;
    bool request_recalibrate_align = false;
    std::string toast_message;
};

void draw_depthxr_overlay(AddonUiState& state);

} // namespace depthxr
