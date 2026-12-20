#pragma once

#include <reshade.hpp>

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace depthxr {

struct DepthCandidateInfo {
    reshade::api::resource resource = { 0 };
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t sample_count = 1;
    reshade::api::format format = reshade::api::format::unknown;
    uint32_t draw_calls = 0;
    uint64_t vertices = 0;
    uint32_t clear_count = 0;
    float last_clear_depth = 0.0f;
    bool has_clear_depth = false;
    bool has_snapshot_copy = false;
    float viewport_x = 0.0f;
    float viewport_y = 0.0f;
    float viewport_w = 0.0f;
    float viewport_h = 0.0f;
    double score = 0.0;
};

struct SelectedDepthResult {
    reshade::api::resource resource = { 0 };
    uint32_t width = 0;
    uint32_t height = 0;
    reshade::api::format format = reshade::api::format::unknown;
    bool detected_reversed_z = true;
    bool from_clear_snapshot = false;
    uint32_t draw_calls = 0;
    float viewport_x = 0.0f;
    float viewport_y = 0.0f;
    float viewport_w = 0.0f;
    float viewport_h = 0.0f;
    std::string summary;
};

class DepthTracker {
public:
    DepthTracker() = default;
    ~DepthTracker() = default;

    void on_init_resource(
        reshade::api::device* device,
        const reshade::api::resource_desc& desc,
        const reshade::api::subresource_data* initial_data,
        reshade::api::resource_usage initial_state,
        reshade::api::resource resource);

    void on_destroy_resource(
        reshade::api::device* device,
        reshade::api::resource resource);

    void on_destroy_device(reshade::api::device* device);

    // A reset or destroyed command list has nothing bound any more.
    void on_command_list_reset(reshade::api::command_list* cmd_list);

    void on_bind_render_targets_and_depth_stencil(
        reshade::api::command_list* cmd_list,
        uint32_t count,
        const reshade::api::resource_view* rtvs,
        reshade::api::resource_view dsv);

    void on_begin_render_pass(
        reshade::api::command_list* cmd_list,
        uint32_t count,
        const reshade::api::render_pass_render_target_desc* rts,
        const reshade::api::render_pass_depth_stencil_desc* ds);

    void on_draw(reshade::api::command_list* cmd_list, uint32_t vertices, uint32_t instances);

    void on_bind_viewports(
        reshade::api::command_list* cmd_list,
        uint32_t first,
        uint32_t count,
        const reshade::api::viewport* viewports);

    void on_clear_depth_stencil_view(
        reshade::api::command_list* cmd_list,
        reshade::api::resource_view dsv,
        const float* depth);

    SelectedDepthResult select_best_and_reset_frame(
        reshade::api::device* device,
        uint32_t target_width,
        uint32_t target_height);

    std::vector<DepthCandidateInfo> get_last_frame_candidates() const;
    void set_manual_override(reshade::api::resource res);
    reshade::api::resource get_manual_override() const;

    static bool is_float_depth_format(reshade::api::format fmt) noexcept;
    static reshade::api::format to_typeless_depth_format(reshade::api::format fmt) noexcept;

private:
    struct TrackedViewport {
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        bool valid = false;
    };

    struct TrackedResource {
        reshade::api::device* owner = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t sample_count = 1;
        reshade::api::format format = reshade::api::format::unknown;
        uint32_t draw_calls = 0;
        uint64_t vertices = 0;
        uint32_t clear_count = 0;
        float last_clear_depth = 0.0f;
        bool has_clear_depth = false;
        uint32_t pre_clear_draw_calls = 0;
        uint64_t pre_clear_vertices = 0;
        TrackedViewport last_draw_vp{};
        TrackedViewport pre_clear_vp{};
        uint64_t dominant_vp_verts = 0;
        TrackedViewport dominant_vp{};
    };

    struct SnapshotTexture {
        reshade::api::device* owner = nullptr;
        reshade::api::resource resource = { 0 };
        uint32_t width = 0;
        uint32_t height = 0;
        reshade::api::format format = reshade::api::format::unknown;
        uint32_t idle_frames = 0;
    };

    // The copy of the selected depth buffer taken before the game cleared it in this frame.
    struct FrameSnapshot {
        reshade::api::device* owner = nullptr;
        reshade::api::resource texture = { 0 };
        reshade::api::format format = reshade::api::format::unknown;
        uint64_t source_handle = 0;
        uint32_t draw_calls = 0;
        uint64_t vertices = 0;
        TrackedViewport vp{};
        bool reversed_z = true;
    };

    SnapshotTexture* acquire_snapshot_texture(
        reshade::api::device* device,
        uint32_t width,
        uint32_t height,
        reshade::api::format format);

    // Recursive because Direct3D 11 may flush its deletion pool inside any device call made under
    // this lock, which runs on_destroy_resource on the same thread.
    mutable std::recursive_mutex mutex_;
    std::unordered_map<uint64_t, TrackedResource> resources_;
    std::unordered_map<uint64_t, uint64_t> cmd_bound_dsv_;
    std::unordered_map<uint64_t, TrackedViewport> cmd_bound_vp_;

    std::vector<SnapshotTexture> snapshot_pool_;
    FrameSnapshot snapshot_;
    uint64_t snapshot_target_handle_ = 0;

    reshade::api::resource manual_override_ = { 0 };
    std::vector<DepthCandidateInfo> last_candidates_;
};

}
