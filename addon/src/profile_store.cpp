#include "profile_store.hpp"

#include <nlohmann/json.hpp>

#include <cfloat>
#include <climits>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

namespace depthxr {

ProfileLoad ProfileStore::load(const std::filesystem::path& path, StereoSettings& s) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return { ProfileLoad::Status::Missing, {} };
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (content.starts_with("\xEF\xBB\xBF")) {
        content.erase(0, 3);
    }

    const nlohmann::json j = nlohmann::json::parse(content, nullptr, false);
    if (!j.is_object()) return { ProfileLoad::Status::NotJson, {} };

    std::vector<std::string> ignored_keys;

    const auto read_bool = [&](const char* key, bool& out) {
        const auto it = j.find(key);
        if (it == j.end()) return;
        if (it->is_boolean()) out = it->get<bool>();
        else ignored_keys.emplace_back(key);
    };
    const auto read_float = [&](const char* key, float& out) {
        const auto it = j.find(key);
        if (it == j.end()) return;
        if (it->is_number()) out = static_cast<float>(std::clamp(it->get<double>(), -double{FLT_MAX}, double{FLT_MAX}));
        else ignored_keys.emplace_back(key);
    };
    const auto read_int = [&](const char* key, int32_t& out) {
        const auto it = j.find(key);
        if (it == j.end()) return;
        if (it->is_number_integer()) out = static_cast<int32_t>(std::clamp<int64_t>(it->get<int64_t>(), INT32_MIN, INT32_MAX));
        else ignored_keys.emplace_back(key);
    };
    const auto read_flip = [&](const char* key, FlipOverride& out) {
        int32_t raw = static_cast<int32_t>(out);
        read_int(key, raw);
        out = to_flip_override(raw);
    };
    const auto read_string = [&](const char* key, std::string& out) {
        const auto it = j.find(key);
        if (it == j.end()) return;
        if (it->is_string()) out = it->get<std::string>();
        else ignored_keys.emplace_back(key);
    };

    read_bool("enabled", s.enabled);
    read_float("separation", s.separation);
    read_float("convergence", s.convergence);
    read_float("max_disparity_pct", s.max_disparity_pct);
    read_int("depth_convention", s.depth_convention);
    read_float("depth_near", s.depth_near);
    read_float("depth_far", s.depth_far);
    read_bool("depth_logarithmic", s.depth_logarithmic);
    read_bool("depth_flip_y", s.depth_flip_y);
    read_bool("auto_depth_align", s.auto_depth_align);
    read_float("depth_scale_x", s.depth_scale_x);
    read_float("depth_scale_y", s.depth_scale_y);
    read_float("depth_offset_x", s.depth_offset_x);
    read_float("depth_offset_y", s.depth_offset_y);
    read_float("depth_lens_k1", s.depth_lens_k1);
    read_int("edge_dilation_px", s.edge_dilation_px);
    read_float("inpaint_strength", s.inpaint_strength);
    read_float("temporal_blend", s.temporal_blend);
    read_float("depth_edge_threshold", s.depth_edge_threshold);
    read_bool("hud_protection", s.hud_protection);
    read_float("hud_depth_threshold", s.hud_depth_threshold);
    read_float("hud_parallax_offset", s.hud_parallax_offset);
    read_float("micro_parallax_strength", s.micro_parallax_strength);
    read_float("output_scale", s.output_scale);
    read_float("screen_distance_m", s.screen_distance_m);
    read_float("screen_width_m", s.screen_width_m);
    read_float("screen_height_offset_m", s.screen_height_offset_m);
    read_float("screen_curve_radius_m", s.screen_curve_radius_m);
    read_bool("use_curved_screen", s.use_curved_screen);
    read_flip("xr_flip_x", s.xr_flip_x);
    read_flip("xr_flip_y", s.xr_flip_y);
    read_bool("xr_swap_eyes", s.xr_swap_eyes);
    read_bool("auto_launch_host", s.auto_launch_host);
    read_string("host_exe_path", s.host_exe_path);
    read_int("desktop_preview_mode", s.desktop_preview_mode);

    sanitize(s);
    return { ProfileLoad::Status::Loaded, std::move(ignored_keys) };
}

bool ProfileStore::save(const std::filesystem::path& path, const StereoSettings& s) {
    const nlohmann::json j = {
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
    // host_exe_path is whatever bytes the profile held, so invalid UTF-8 is replaced, not thrown.
    const std::string text = j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";

    std::filesystem::path tmp = path;
    tmp += L".tmp";
    std::error_code ec;
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        ofs.flush();
        if (!ofs) {
            ofs.close();
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

}
