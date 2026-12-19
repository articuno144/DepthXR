#include "depth_tracker.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace depthxr {

using namespace reshade::api;

bool DepthTracker::is_depth_format(format fmt) noexcept {
    switch (fmt) {
        case format::d16_unorm:
        case format::d16_unorm_s8_uint:
        case format::d24_unorm_x8_uint:
        case format::d24_unorm_s8_uint:
        case format::d32_float:
        case format::d32_float_s8_uint:
        case format::r16_typeless:
        case format::r24_g8_typeless:
        case format::r32_typeless:
        case format::r32_g8_typeless:
            return true;
        default:
            return false;
    }
}

bool DepthTracker::is_float_depth_format(format fmt) noexcept {
    switch (fmt) {
        case format::d32_float:
        case format::d32_float_s8_uint:
        case format::r32_typeless:
        case format::r32_g8_typeless:
        case format::r32_float:
        case format::r32_float_x8_uint:
            return true;
        default:
            return false;
    }
}

format DepthTracker::to_typeless_depth_format(format fmt) noexcept {
    switch (fmt) {
        case format::d16_unorm:          return format::r16_typeless;
        case format::d24_unorm_s8_uint:
        case format::d24_unorm_x8_uint:  return format::r24_g8_typeless;
        case format::d32_float:          return format::r32_typeless;
        case format::d32_float_s8_uint:  return format::r32_g8_typeless;
        default:                         return fmt;
    }
}

format DepthTracker::to_srv_depth_format(format fmt) noexcept {
    switch (fmt) {
        case format::d16_unorm:
        case format::r16_typeless:
        case format::r16_unorm:          return format::r16_unorm;
        case format::d24_unorm_s8_uint:
        case format::d24_unorm_x8_uint:
        case format::r24_g8_typeless:
        case format::r24_unorm_x8_uint:  return format::r24_unorm_x8_uint;
        case format::d32_float:
        case format::r32_typeless:
        case format::r32_float:          return format::r32_float;
        case format::d32_float_s8_uint:
        case format::r32_g8_typeless:
        case format::r32_float_x8_uint:  return format::r32_float_x8_uint;
        default:                         return format::r32_float;
    }
}

bool DepthTracker::on_create_resource(
    device* dev,
    resource_desc& desc,
    subresource_data*,
    resource_usage)
{
    if (!dev) return false;
    if (desc.type != resource_type::texture_2d) return false;
    if ((desc.usage & resource_usage::depth_stencil) == resource_usage::undefined) return false;
    if (desc.texture.width < 320 || desc.texture.height < 200) return false;
    if (desc.texture.samples > 1) return false; // Leave MSAA depth formats untouched for safety

    bool modified = false;
    if ((desc.usage & resource_usage::shader_resource) == resource_usage::undefined) {
        desc.usage |= resource_usage::shader_resource;
        modified = true;
    }
    if ((desc.usage & resource_usage::copy_source) == resource_usage::undefined) {
        desc.usage |= resource_usage::copy_source;
        modified = true;
    }

    const format typeless = to_typeless_depth_format(desc.texture.format);
    if (typeless != desc.texture.format) {
        // Only widen concrete depth formats on D3D11/D3D12 where typeless is required for dual DSV+SRV
        const auto api = dev->get_api();
        if (api == device_api::d3d11 || api == device_api::d3d12) {
            desc.texture.format = typeless;
            modified = true;
        }
    }

    return modified;
}

void DepthTracker::on_init_resource(
    device* dev,
    const resource_desc& desc,
    const subresource_data*,
    resource_usage,
    resource res)
{
    if (res.handle == 0) return;
    if (desc.type != resource_type::texture_2d) return;
    if ((desc.usage & resource_usage::depth_stencil) == resource_usage::undefined) return;
    if (desc.texture.width < 320 || desc.texture.height < 200) return;

    std::lock_guard<std::mutex> lock(mutex_);
    auto& entry = resources_[res.handle];
    entry.owner = dev;
    entry.width = desc.texture.width;
    entry.height = desc.texture.height;
    entry.sample_count = desc.texture.samples;
    entry.format = desc.texture.format;
}

void DepthTracker::on_destroy_resource(device*, resource res) {
    if (res.handle == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    resources_.erase(res.handle);
    if (manual_override_.handle == res.handle) {
        manual_override_ = { 0 };
    }
    if (snapshot_source_handle_ == res.handle) {
        snapshot_source_handle_ = 0;
        snapshot_valid_this_frame_ = false;
    }
}

void DepthTracker::on_destroy_device(device* dev) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_owner_ == dev) {
        destroy_snapshot_resource(dev);
    }
    for (auto it = resources_.begin(); it != resources_.end(); ) {
        if (it->second.owner == dev) {
            if (manual_override_.handle == it->first) {
                manual_override_ = { 0 };
            }
            it = resources_.erase(it);
        } else {
            ++it;
        }
    }
    cmd_bound_dsv_.clear();
    cmd_bound_vp_.clear();
}

void DepthTracker::on_bind_render_targets_and_depth_stencil(
    command_list* cmd_list,
    uint32_t,
    const resource_view*,
    resource_view dsv)
{
    if (!cmd_list) return;
    const uint64_t cmd_key = cmd_list->get_native();
    if (dsv.handle == 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        cmd_bound_dsv_.erase(cmd_key);
        return;
    }

    device* dev = cmd_list->get_device();
    if (!dev) return;
    const resource res = dev->get_resource_from_view(dsv);

    std::lock_guard<std::mutex> lock(mutex_);
    if (res.handle != 0 && resources_.find(res.handle) != resources_.end()) {
        cmd_bound_dsv_[cmd_key] = res.handle;
    } else {
        cmd_bound_dsv_.erase(cmd_key);
    }
}

void DepthTracker::on_begin_render_pass(
    command_list* cmd_list,
    uint32_t,
    const render_pass_render_target_desc*,
    const render_pass_depth_stencil_desc* ds)
{
    if (!cmd_list) return;
    resource_view dsv = { 0 };
    if (ds) {
        dsv = ds->view;
    }
    on_bind_render_targets_and_depth_stencil(cmd_list, 0, nullptr, dsv);

    if (ds && ds->view.handle != 0 && ds->depth_load_op == render_pass_load_op::clear) {
        const float clear_val = ds->clear_depth;
        on_clear_depth_stencil_view(cmd_list, ds->view, &clear_val);
    }
}

void DepthTracker::on_bind_viewports(
    command_list* cmd_list,
    uint32_t first,
    uint32_t count,
    const viewport* viewports)
{
    if (!cmd_list || !viewports || count == 0 || first != 0) return;
    const uint64_t cmd_key = cmd_list->get_native();
    const viewport& vp = viewports[0];
    if (vp.width < 64.0f || vp.height < 64.0f) return;

    std::lock_guard<std::mutex> lock(mutex_);
    TrackedViewport tv{};
    tv.x = vp.x;
    tv.y = vp.y;
    tv.w = vp.width;
    tv.h = vp.height;
    tv.valid = true;
    cmd_bound_vp_[cmd_key] = tv;
}

void DepthTracker::on_draw(command_list* cmd_list, uint32_t vertices, uint32_t instances) {
    if (!cmd_list) return;
    const uint64_t cmd_key = cmd_list->get_native();

    std::lock_guard<std::mutex> lock(mutex_);
    auto it_cmd = cmd_bound_dsv_.find(cmd_key);
    if (it_cmd == cmd_bound_dsv_.end()) return;

    auto it_res = resources_.find(it_cmd->second);
    if (it_res == resources_.end()) return;

    const uint64_t draw_verts = static_cast<uint64_t>(vertices) * std::max<uint32_t>(instances, 1u);
    it_res->second.draw_calls += 1;
    it_res->second.vertices += draw_verts;

    auto it_vp = cmd_bound_vp_.find(cmd_key);
    if (it_vp != cmd_bound_vp_.end() && it_vp->second.valid) {
        const auto& vp = it_vp->second;
        // Ignore tiny shadow/HUD/minimap viewports (< 40% of depth texture size)
        if (vp.w >= static_cast<float>(it_res->second.width) * 0.40f &&
            vp.h >= static_cast<float>(it_res->second.height) * 0.40f) {
            it_res->second.last_draw_vp = vp;
            if (!it_res->second.dominant_vp.valid || draw_verts >= it_res->second.dominant_vp_verts) {
                it_res->second.dominant_vp = vp;
                it_res->second.dominant_vp_verts = draw_verts;
            }
        }
    }
}

void DepthTracker::ensure_snapshot_resource(
    device* dev,
    uint32_t width,
    uint32_t height,
    format fmt)
{
    const format target_fmt = to_typeless_depth_format(fmt);
    if (snapshot_res_.handle != 0 &&
        snapshot_owner_ == dev &&
        snapshot_width_ == width &&
        snapshot_height_ == height &&
        snapshot_format_ == target_fmt) {
        return;
    }

    destroy_snapshot_resource(snapshot_owner_ ? snapshot_owner_ : dev);

    resource_desc desc(
        width, height, 1, 1,
        target_fmt, 1,
        memory_heap::default_,
        resource_usage::shader_resource | resource_usage::copy_dest);
    if (dev->create_resource(desc, nullptr, resource_usage::copy_dest, &snapshot_res_)) {
        snapshot_owner_ = dev;
        snapshot_width_ = width;
        snapshot_height_ = height;
        snapshot_format_ = target_fmt;
    }
}

void DepthTracker::destroy_snapshot_resource(device* dev) {
    if (dev && snapshot_res_.handle != 0 && (snapshot_owner_ == nullptr || snapshot_owner_ == dev)) {
        dev->destroy_resource(snapshot_res_);
    }
    snapshot_owner_ = nullptr;
    snapshot_res_ = { 0 };
    snapshot_width_ = 0;
    snapshot_height_ = 0;
    snapshot_format_ = format::unknown;
    snapshot_draw_calls_ = 0;
    snapshot_vertices_ = 0;
    snapshot_source_handle_ = 0;
    snapshot_valid_this_frame_ = false;
}

void DepthTracker::on_clear_depth_stencil_view(
    command_list* cmd_list,
    resource_view dsv,
    const float* depth)
{
    if (!cmd_list || dsv.handle == 0) return;
    device* dev = cmd_list->get_device();
    if (!dev) return;

    const resource res = dev->get_resource_from_view(dsv);
    if (res.handle == 0) return;

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = resources_.find(res.handle);
    if (it == resources_.end()) return;

    TrackedResource& tr = it->second;

    // Copy-before-clear: if a meaningful 3D scene was rendered into this non-MSAA depth buffer
    // and now the engine is clearing it (e.g., before HUD/viewmodel/secondary camera), preserve it!
    if (tr.sample_count == 1 && tr.draw_calls >= 6 && tr.vertices >= 300) {
        if (!snapshot_valid_this_frame_ ||
            tr.draw_calls > snapshot_draw_calls_ ||
            (tr.draw_calls == snapshot_draw_calls_ && tr.vertices > snapshot_vertices_))
        {
            ensure_snapshot_resource(dev, tr.width, tr.height, tr.format);
            if (snapshot_res_.handle != 0) {
                cmd_list->barrier(res, resource_usage::depth_stencil_write, resource_usage::copy_source);
                cmd_list->copy_resource(res, snapshot_res_);
                cmd_list->barrier(res, resource_usage::copy_source, resource_usage::depth_stencil_write);

                snapshot_draw_calls_ = tr.draw_calls;
                snapshot_vertices_ = tr.vertices;
                snapshot_source_handle_ = res.handle;
                snapshot_valid_this_frame_ = true;
                snapshot_vp_ = tr.dominant_vp.valid ? tr.dominant_vp : tr.last_draw_vp;
                snapshot_reversed_z_ = tr.has_clear_depth
                    ? (tr.last_clear_depth < 0.5f)
                    : is_float_depth_format(tr.format);
            }
        }
        tr.pre_clear_draw_calls = std::max(tr.pre_clear_draw_calls, tr.draw_calls);
        tr.pre_clear_vertices = std::max(tr.pre_clear_vertices, tr.vertices);
        if (tr.dominant_vp.valid) {
            tr.pre_clear_vp = tr.dominant_vp;
        }
    }

    tr.clear_count += 1;
    if (depth) {
        tr.last_clear_depth = *depth;
        tr.has_clear_depth = true;
    }
    // Reset current pass draws after clear so post-clear HUD draws don't mask main scene
    tr.draw_calls = 0;
    tr.vertices = 0;
}

SelectedDepthResult DepthTracker::finalize_frame(
    device* dev,
    uint32_t target_width,
    uint32_t target_height)
{
    std::lock_guard<std::mutex> lock(mutex_);

    SelectedDepthResult best{};
    const double target_aspect = (target_height > 0)
        ? static_cast<double>(target_width) / static_cast<double>(target_height)
        : 16.0 / 9.0;

    last_candidates_.clear();
    double best_score = -1.0;

    // Collect device-level sibling clear-depth consensus for engines (like Journey) that clear
    // a secondary/previous depth target via ClearDepthStencilView and clear the main depth via
    // a fullscreen quad draw (so main buffer has has_clear_depth == false).
    bool device_has_clear_hint = false;
    bool device_clear_reversed_z = true;
    for (const auto& kv : resources_) {
        const TrackedResource& tr = kv.second;
        if (dev && tr.owner && tr.owner != dev) continue;
        if (tr.has_clear_depth && tr.width >= target_width / 2 && tr.height >= target_height / 2) {
            device_has_clear_hint = true;
            device_clear_reversed_z = (tr.last_clear_depth < 0.5f);
            break;
        }
    }

    for (auto& kv : resources_) {
        const uint64_t handle = kv.first;
        TrackedResource& tr = kv.second;
        if (dev && tr.owner && tr.owner != dev) {
            continue;
        }

        const uint32_t eff_draws = std::max(tr.draw_calls, tr.pre_clear_draw_calls);
        const uint64_t eff_verts = std::max(tr.vertices, tr.pre_clear_vertices);

        if (eff_draws == 0 && tr.clear_count == 0) {
            continue;
        }

        // Aspect ratio & resolution scoring (strongly prefers exact swapchain match or scaled render res)
        const double aspect = (tr.height > 0)
            ? static_cast<double>(tr.width) / static_cast<double>(tr.height)
            : 1.0;
        const double aspect_diff = std::abs(aspect - target_aspect);

        double score = 0.0;
        if (tr.sample_count > 1) {
            score -= 5000.0; // Prefer resolved / single-sample depth
        }
        if (tr.width == target_width && tr.height == target_height) {
            score += 4000.0;
        } else if (aspect_diff < 0.05 && tr.width >= target_width / 2) {
            score += 2500.0;
        } else if (aspect_diff < 0.15) {
            score += 800.0;
        } else {
            // Square shadow maps (e.g., 2048x2048) get heavily penalized
            score -= 3000.0;
        }

        score += std::min<double>(static_cast<double>(eff_draws) * 18.0, 5000.0);
        score += std::min<double>(std::log2(static_cast<double>(eff_verts) + 1.0) * 120.0, 2500.0);

        // Prefer 32-bit float or 24-bit depth buffers over 16-bit shadow maps
        if (tr.format == format::d32_float || tr.format == format::r32_typeless ||
            tr.format == format::d32_float_s8_uint || tr.format == format::r32_g8_typeless ||
            tr.format == format::d24_unorm_s8_uint || tr.format == format::r24_g8_typeless) {
            score += 500.0;
        }

        const TrackedViewport eff_vp = tr.dominant_vp.valid
            ? tr.dominant_vp
            : (tr.pre_clear_vp.valid ? tr.pre_clear_vp : tr.last_draw_vp);

        DepthCandidateInfo info;
        info.resource = { handle };
        info.width = tr.width;
        info.height = tr.height;
        info.sample_count = tr.sample_count;
        info.format = tr.format;
        info.draw_calls = eff_draws;
        info.vertices = eff_verts;
        info.clear_count = tr.clear_count;
        info.last_clear_depth = tr.last_clear_depth;
        info.has_clear_depth = tr.has_clear_depth;
        info.has_snapshot_copy = (snapshot_valid_this_frame_ && snapshot_source_handle_ == handle);
        info.viewport_x = eff_vp.valid ? eff_vp.x : 0.0f;
        info.viewport_y = eff_vp.valid ? eff_vp.y : 0.0f;
        info.viewport_w = eff_vp.valid ? eff_vp.w : static_cast<float>(tr.width);
        info.viewport_h = eff_vp.valid ? eff_vp.h : static_cast<float>(tr.height);
        info.score = score;
        last_candidates_.push_back(info);

        const bool is_override = (manual_override_.handle != 0 && manual_override_.handle == handle);
        if (is_override || (manual_override_.handle == 0 && score > best_score && tr.sample_count == 1 && eff_draws >= 4)) {
            best_score = is_override ? 1e9 : score;
            const bool use_snapshot =
                snapshot_valid_this_frame_ &&
                snapshot_owner_ == dev &&
                snapshot_source_handle_ == handle &&
                (tr.draw_calls < snapshot_draw_calls_ / 2 || tr.draw_calls < 4);

            const TrackedViewport chosen_vp = (use_snapshot && snapshot_vp_.valid) ? snapshot_vp_ : eff_vp;
            best.resource = use_snapshot ? snapshot_res_ : resource{ handle };
            best.width = tr.width;
            best.height = tr.height;
            best.sample_count = tr.sample_count;
            best.format = use_snapshot ? snapshot_format_ : tr.format;
            best.from_clear_snapshot = use_snapshot;
            best.draw_calls = use_snapshot ? snapshot_draw_calls_ : eff_draws;
            best.viewport_x = chosen_vp.valid ? chosen_vp.x : 0.0f;
            best.viewport_y = chosen_vp.valid ? chosen_vp.y : 0.0f;
            best.viewport_w = chosen_vp.valid ? chosen_vp.w : static_cast<float>(tr.width);
            best.viewport_h = chosen_vp.valid ? chosen_vp.h : static_cast<float>(tr.height);
            best.detected_reversed_z = use_snapshot
                ? snapshot_reversed_z_
                : (tr.has_clear_depth
                    ? (tr.last_clear_depth < 0.5f)
                    : (device_has_clear_hint ? device_clear_reversed_z : is_float_depth_format(tr.format)));
        }

        // Reset per-frame tracking counters
        tr.draw_calls = 0;
        tr.vertices = 0;
        tr.clear_count = 0;
        tr.pre_clear_draw_calls = 0;
        tr.pre_clear_vertices = 0;
        tr.dominant_vp_verts = 0;
        tr.dominant_vp = {};
        tr.pre_clear_vp = {};
        tr.last_draw_vp = {};
    }

    std::sort(last_candidates_.begin(), last_candidates_.end(),
        [](const DepthCandidateInfo& a, const DepthCandidateInfo& b) {
            return a.score > b.score;
        });

    snapshot_valid_this_frame_ = false;
    snapshot_draw_calls_ = 0;
    snapshot_vertices_ = 0;

    if (best.resource.handle != 0) {
        char buf[128] = {};
        std::snprintf(
            buf, sizeof(buf),
            "%ux%u | %u draws | %s%s",
            best.width, best.height, best.draw_calls,
            best.detected_reversed_z ? "Reversed-Z" : "Standard-Z",
            best.from_clear_snapshot ? " (pre-clear copy)" : "");
        best.summary = buf;
    } else {
        best.summary = "No active 3D depth buffer detected";
    }

    return best;
}

std::vector<DepthCandidateInfo> DepthTracker::get_last_frame_candidates() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_candidates_;
}

void DepthTracker::set_manual_override(resource res) {
    std::lock_guard<std::mutex> lock(mutex_);
    manual_override_ = res;
}

resource DepthTracker::get_manual_override() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return manual_override_;
}

} // namespace depthxr
