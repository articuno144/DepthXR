#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace depthxr {

enum class DesktopPreviewMode : int32_t {
    Off = 0,
    FullSBS = 1,
    HalfSBS = 2,
    Anaglyph = 3,
    DepthMap = 4,
    DisocclusionMask = 5,
};

enum class DepthConvention : int32_t {
    Auto = -1,
    StandardZ = 0,
    ReversedZ = 1,
};

enum class FlipOverride : int32_t {
    Auto = -1,
    Off = 0,
    On = 1,
};

constexpr FlipOverride to_flip_override(int32_t raw) noexcept {
    if (raw == 0) return FlipOverride::Off;
    if (raw == 1) return FlipOverride::On;
    return FlipOverride::Auto;
}

constexpr bool resolve_flip_override(
    FlipOverride primary,
    FlipOverride fallback,
    bool runtime_default) noexcept
{
    const FlipOverride effective = (primary != FlipOverride::Auto) ? primary : fallback;
    if (effective == FlipOverride::On) return true;
    if (effective == FlipOverride::Off) return false;
    return runtime_default;
}

struct StereoSettings {
    bool enabled = true;

    float separation = 1.35f;
    float convergence = 0.35f;
    float max_disparity_pct = 2.0f;

    int32_t depth_convention = static_cast<int32_t>(DepthConvention::Auto);
    float depth_near = 0.1f;
    float depth_far = 100.0f;
    bool depth_logarithmic = false;
    bool depth_flip_y = false;
    bool auto_depth_align = true;
    float depth_scale_x = 1.0f;
    float depth_scale_y = 1.0f;
    float depth_offset_x = 0.0f;
    float depth_offset_y = 0.0f;
    float depth_lens_k1 = 0.0f;

    int32_t edge_dilation_px = 2;
    float inpaint_strength = 1.0f;
    float temporal_blend = 0.0f;
    float depth_edge_threshold = 0.08f;

    bool hud_protection = true;
    float hud_depth_threshold = 0.0025f;
    float hud_parallax_offset = 0.0f;

    float micro_parallax_strength = 0.35f;

    float output_scale = 1.0f;
    float screen_distance_m = 2.0f;
    float screen_width_m = 2.80f;
    float screen_height_offset_m = 0.0f;
    float screen_curve_radius_m = 3.2f;
    bool use_curved_screen = false; // SteamVR D3D11 cylinder layers suffer V-flip/per-eye glitch

    FlipOverride xr_flip_x = FlipOverride::Auto;
    FlipOverride xr_flip_y = FlipOverride::Auto;
    bool xr_swap_eyes = false;

    bool auto_launch_host = true;
    std::string host_exe_path;

    int32_t desktop_preview_mode = static_cast<int32_t>(DesktopPreviewMode::Off);
};

inline float linearize_depth(
    float raw_depth,
    bool reversed_z,
    bool logarithmic,
    float z_near,
    float z_far) noexcept
{
    float z = std::clamp(raw_depth, 0.0f, 1.0f);
    if (reversed_z) {
        z = 1.0f - z;
    }

    const float near_c = std::max(z_near, 1e-4f);
    const float far_c = std::max(z_far, near_c + 1e-3f);

    float linear_eye = 0.0f;
    if (logarithmic) {
        const float c = 1.0f;
        const float denom = std::log2(c * far_c + 1.0f);
        linear_eye = (std::exp2(z * denom) - 1.0f) / c;
    } else {
        const float denom = far_c - z * (far_c - near_c);
        linear_eye = (near_c * far_c) / std::max(denom, 1e-6f);
    }

    const float normalized = (linear_eye - near_c) / std::max(far_c - near_c, 1e-6f);
    return std::clamp(normalized, 0.0f, 1.0f);
}

inline float compute_disparity_px(
    float linear_depth_01,
    uint32_t viewport_width,
    float separation,
    float convergence,
    float max_disparity_pct) noexcept
{
    const float d = std::clamp(linear_depth_01, 0.001f, 1.0f);
    const float conv = std::clamp(convergence, 0.05f, 0.95f);

    const float inv_d = 1.0f / (d + 0.08f);
    const float inv_c = 1.0f / (conv + 0.08f);
    const float raw_parallax = (inv_c - inv_d) * 0.0055f * separation;

    const float max_pct = std::clamp(max_disparity_pct, 0.2f, 8.0f) * 0.01f;
    const float clamped = std::clamp(raw_parallax, -max_pct * 0.60f, max_pct);
    return clamped * static_cast<float>(viewport_width);
}

}
