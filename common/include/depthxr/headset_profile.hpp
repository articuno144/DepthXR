#pragma once

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace depthxr {

struct HeadsetCapabilities {
    uint32_t per_eye_width = 3840;
    uint32_t per_eye_height = 3552;
    float horizontal_fov_deg = 105.0f;
    float ppd = 36.5f;
    float preferred_refresh_hz = 90.0f;
    bool supports_cylinder_layer = true;
    bool supports_foveated_streaming = true;
    bool supports_direct_displayport = true;
    bool supports_eye_tracking = true;
    bool supports_passthrough = true;
};

struct VirtualScreenDefaults {
    float distance_m = 2.0f;
    float width_m = 2.80f;
    float curve_radius_m = 3.2f;
    bool use_curved_screen = false;
    float default_ipd_mm = 63.0f;
};

struct HeadsetProfile {
    std::string id;
    std::string display_name;
    std::string vendor;
    std::string transport_hint;
    HeadsetCapabilities caps;
    VirtualScreenDefaults screen;
};

inline HeadsetProfile make_pico_space_pro_profile() {
    HeadsetProfile p;
    p.id = "pico_space_pro";
    p.display_name = "PICO Space Pro";
    p.vendor = "PICO (ByteDance)";
    p.transport_hint = "OpenXR via PICO Connect (DisplayPort Beta / Wi-Fi 7) or Virtual Desktop";
    p.caps.per_eye_width = 3840;
    p.caps.per_eye_height = 3552;
    p.caps.horizontal_fov_deg = 105.0f;
    p.caps.ppd = 36.5f;
    p.caps.preferred_refresh_hz = 90.0f;
    p.caps.supports_cylinder_layer = true;
    p.caps.supports_foveated_streaming = true;
    p.caps.supports_direct_displayport = true;
    p.caps.supports_eye_tracking = true;
    p.caps.supports_passthrough = true;
    p.screen.distance_m = 2.0f;
    p.screen.width_m = 2.80f;
    p.screen.curve_radius_m = 3.2f;
    p.screen.use_curved_screen = false;
    p.screen.default_ipd_mm = 63.0f;
    return p;
}

inline nlohmann::json headset_profile_to_json(const HeadsetProfile& p) {
    return nlohmann::json{
        {"id", p.id},
        {"display_name", p.display_name},
        {"vendor", p.vendor},
        {"transport_hint", p.transport_hint},
        {"capabilities", {
            {"per_eye_width", p.caps.per_eye_width},
            {"per_eye_height", p.caps.per_eye_height},
            {"horizontal_fov_deg", p.caps.horizontal_fov_deg},
            {"ppd", p.caps.ppd},
            {"preferred_refresh_hz", p.caps.preferred_refresh_hz},
            {"supports_cylinder_layer", p.caps.supports_cylinder_layer},
            {"supports_foveated_streaming", p.caps.supports_foveated_streaming},
            {"supports_direct_displayport", p.caps.supports_direct_displayport},
            {"supports_eye_tracking", p.caps.supports_eye_tracking},
            {"supports_passthrough", p.caps.supports_passthrough}
        }},
        {"virtual_screen", {
            {"distance_m", p.screen.distance_m},
            {"width_m", p.screen.width_m},
            {"curve_radius_m", p.screen.curve_radius_m},
            {"use_curved_screen", p.screen.use_curved_screen},
            {"default_ipd_mm", p.screen.default_ipd_mm}
        }}
    };
}

inline bool load_headset_profile_from_json(const std::string& path, HeadsetProfile& out_profile, std::string& out_error) {
    try {
        std::ifstream ifs(path);
        if (!ifs.is_open()) {
            out_error = "Failed to open headset profile file: " + path;
            return false;
        }
        nlohmann::json j;
        ifs >> j;
        HeadsetProfile p = make_pico_space_pro_profile();
        p.id = j.value("id", p.id);
        p.display_name = j.value("display_name", p.display_name);
        p.vendor = j.value("vendor", p.vendor);
        p.transport_hint = j.value("transport_hint", p.transport_hint);
        if (j.contains("capabilities") && j["capabilities"].is_object()) {
            const auto& c = j["capabilities"];
            p.caps.per_eye_width = c.value("per_eye_width", p.caps.per_eye_width);
            p.caps.per_eye_height = c.value("per_eye_height", p.caps.per_eye_height);
            p.caps.horizontal_fov_deg = c.value("horizontal_fov_deg", p.caps.horizontal_fov_deg);
            p.caps.ppd = c.value("ppd", p.caps.ppd);
            p.caps.preferred_refresh_hz = c.value("preferred_refresh_hz", p.caps.preferred_refresh_hz);
            p.caps.supports_cylinder_layer = c.value("supports_cylinder_layer", p.caps.supports_cylinder_layer);
            p.caps.supports_foveated_streaming = c.value("supports_foveated_streaming", p.caps.supports_foveated_streaming);
            p.caps.supports_direct_displayport = c.value("supports_direct_displayport", p.caps.supports_direct_displayport);
            p.caps.supports_eye_tracking = c.value("supports_eye_tracking", p.caps.supports_eye_tracking);
            p.caps.supports_passthrough = c.value("supports_passthrough", p.caps.supports_passthrough);
        }
        if (j.contains("virtual_screen") && j["virtual_screen"].is_object()) {
            const auto& s = j["virtual_screen"];
            p.screen.distance_m = s.value("distance_m", p.screen.distance_m);
            p.screen.width_m = s.value("width_m", p.screen.width_m);
            p.screen.curve_radius_m = s.value("curve_radius_m", p.screen.curve_radius_m);
            p.screen.use_curved_screen = s.value("use_curved_screen", p.screen.use_curved_screen);
            p.screen.default_ipd_mm = s.value("default_ipd_mm", p.screen.default_ipd_mm);
        }
        out_profile = std::move(p);
        return true;
    } catch (const std::exception& e) {
        out_error = std::string("JSON parse error in headset profile: ") + e.what();
        return false;
    }
}

} // namespace depthxr
