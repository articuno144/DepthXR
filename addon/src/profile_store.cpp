#include "profile_store.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>

namespace depthxr {

std::string ProfileStore::get_default_profile_path(const std::string& game_dir) {
    std::filesystem::path p(game_dir);
    return (p / "DepthXR.json").string();
}

bool ProfileStore::load(const std::string& path, StereoSettings& s) {
    try {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) return false;
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (content.size() >= 3 &&
            static_cast<unsigned char>(content[0]) == 0xEF &&
            static_cast<unsigned char>(content[1]) == 0xBB &&
            static_cast<unsigned char>(content[2]) == 0xBF) {
            content.erase(0, 3);
        }
        nlohmann::json j = nlohmann::json::parse(content);

        s.enabled                 = j.value("enabled", s.enabled);
        s.separation              = j.value("separation", s.separation);
        s.convergence             = j.value("convergence", s.convergence);
        s.max_disparity_pct       = j.value("max_disparity_pct", s.max_disparity_pct);
        s.depth_convention        = j.value("depth_convention", s.depth_convention);
        s.depth_near              = j.value("depth_near", s.depth_near);
        s.depth_far               = j.value("depth_far", s.depth_far);
        s.depth_logarithmic       = j.value("depth_logarithmic", s.depth_logarithmic);
        s.depth_flip_y            = j.value("depth_flip_y", s.depth_flip_y);
        s.auto_depth_align        = j.value("auto_depth_align", s.auto_depth_align);
        s.depth_scale_x           = j.value("depth_scale_x", s.depth_scale_x);
        s.depth_scale_y           = j.value("depth_scale_y", s.depth_scale_y);
        s.depth_offset_x          = j.value("depth_offset_x", s.depth_offset_x);
        s.depth_offset_y          = j.value("depth_offset_y", s.depth_offset_y);
        s.depth_lens_k1           = j.value("depth_lens_k1", s.depth_lens_k1);
        s.edge_dilation_px        = j.value("edge_dilation_px", s.edge_dilation_px);
        s.inpaint_strength        = j.value("inpaint_strength", s.inpaint_strength);
        s.temporal_blend          = j.value("temporal_blend", s.temporal_blend);
        s.depth_edge_threshold    = j.value("depth_edge_threshold", s.depth_edge_threshold);
        s.hud_protection          = j.value("hud_protection", s.hud_protection);
        s.hud_depth_threshold     = j.value("hud_depth_threshold", s.hud_depth_threshold);
        s.hud_parallax_offset     = j.value("hud_parallax_offset", s.hud_parallax_offset);
        s.micro_parallax_strength = j.value("micro_parallax_strength", s.micro_parallax_strength);
        s.output_scale            = j.value("output_scale", s.output_scale);
        s.screen_distance_m       = j.value("screen_distance_m", s.screen_distance_m);
        s.screen_width_m          = j.value("screen_width_m", s.screen_width_m);
        s.screen_height_offset_m  = j.value("screen_height_offset_m", s.screen_height_offset_m);
        s.screen_curve_radius_m   = j.value("screen_curve_radius_m", s.screen_curve_radius_m);
        s.use_curved_screen       = j.value("use_curved_screen", s.use_curved_screen);
        s.xr_flip_x               = to_flip_override(j.value("xr_flip_x", static_cast<int32_t>(s.xr_flip_x)));
        s.xr_flip_y               = to_flip_override(j.value("xr_flip_y", static_cast<int32_t>(s.xr_flip_y)));
        s.xr_swap_eyes            = j.value("xr_swap_eyes", s.xr_swap_eyes);
        s.auto_launch_host        = j.value("auto_launch_host", s.auto_launch_host);
        s.host_exe_path           = j.value("host_exe_path", s.host_exe_path);
        s.desktop_preview_mode    = j.value("desktop_preview_mode", s.desktop_preview_mode);
        return true;
    } catch (...) {
        return false;
    }
}

bool ProfileStore::save(const std::string& path, const StereoSettings& s) {
    try {
        nlohmann::json j = {
            {"enabled", s.enabled},
            {"separation", s.separation},
            {"convergence", s.convergence},
            {"max_disparity_pct", s.max_disparity_pct},
            {"depth_convention", s.depth_convention},
            {"depth_near", s.depth_near},
            {"depth_far", s.depth_far},
            {"depth_logarithmic", s.depth_logarithmic},
            {"depth_flip_y", s.depth_flip_y},
            {"auto_depth_align", s.auto_depth_align},
            {"depth_scale_x", s.depth_scale_x},
            {"depth_scale_y", s.depth_scale_y},
            {"depth_offset_x", s.depth_offset_x},
            {"depth_offset_y", s.depth_offset_y},
            {"depth_lens_k1", s.depth_lens_k1},
            {"edge_dilation_px", s.edge_dilation_px},
            {"inpaint_strength", s.inpaint_strength},
            {"temporal_blend", s.temporal_blend},
            {"depth_edge_threshold", s.depth_edge_threshold},
            {"hud_protection", s.hud_protection},
            {"hud_depth_threshold", s.hud_depth_threshold},
            {"hud_parallax_offset", s.hud_parallax_offset},
            {"micro_parallax_strength", s.micro_parallax_strength},
            {"output_scale", s.output_scale},
            {"screen_distance_m", s.screen_distance_m},
            {"screen_width_m", s.screen_width_m},
            {"screen_height_offset_m", s.screen_height_offset_m},
            {"screen_curve_radius_m", s.screen_curve_radius_m},
            {"use_curved_screen", s.use_curved_screen},
            {"xr_flip_x", static_cast<int32_t>(s.xr_flip_x)},
            {"xr_flip_y", static_cast<int32_t>(s.xr_flip_y)},
            {"xr_swap_eyes", s.xr_swap_eyes},
            {"auto_launch_host", s.auto_launch_host},
            {"host_exe_path", s.host_exe_path},
            {"desktop_preview_mode", s.desktop_preview_mode},
        };
        std::ofstream ofs(path);
        if (!ofs.is_open()) return false;
        ofs << j.dump(2) << "\n";
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace depthxr
