#pragma once

#include <cstdint>
#include <string>

namespace depthxr {

enum class DesktopPreviewMode : int32_t {
    Off = 0,
    SideBySide = 1,
    Anaglyph = 3,
    DepthMap = 4,
    DisocclusionMask = 5,
};

// The previews a user can choose, in the order the F10 key and the overlay list them.
inline constexpr DesktopPreviewMode kDesktopPreviewChoices[] = {
    DesktopPreviewMode::Off,
    DesktopPreviewMode::SideBySide,
    DesktopPreviewMode::Anaglyph,
    DesktopPreviewMode::DepthMap,
    DesktopPreviewMode::DisocclusionMask,
};

// Where `mode` stands in kDesktopPreviewChoices. A value that is no choice counts as Off.
constexpr int desktop_preview_choice(int32_t mode) noexcept {
    int choice = 0;
    for (const DesktopPreviewMode candidate : kDesktopPreviewChoices) {
        if (static_cast<int32_t>(candidate) == mode) return choice;
        ++choice;
    }
    return 0;
}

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

    bool operator==(const StereoSettings&) const = default;
};

struct FloatRange {
    float min;
    float max;
    // A NaN fails both comparisons and becomes the minimum.
    constexpr float clamp(float v) const noexcept { return (v >= min) ? ((v <= max) ? v : max) : min; }
};

struct IntRange {
    int32_t min;
    int32_t max;
    constexpr int32_t clamp(int32_t v) const noexcept { return (v < min) ? min : ((v > max) ? max : v); }
};

// The accepted range of every numeric setting. The overlay sliders, the hotkeys, the profile loader
// and the host all take their bounds from here, so a value the sliders cannot produce never
// reaches the shaders or the headset.
namespace limits {
inline constexpr FloatRange separation{ 0.0f, 4.0f };
inline constexpr FloatRange convergence{ 0.05f, 0.95f };
inline constexpr FloatRange max_disparity_pct{ 0.5f, 6.0f };
inline constexpr IntRange depth_convention{ static_cast<int32_t>(DepthConvention::Auto), static_cast<int32_t>(DepthConvention::ReversedZ) };
inline constexpr FloatRange depth_near{ 0.01f, 5.0f };
inline constexpr FloatRange depth_far{ 10.0f, 1000.0f };
inline constexpr FloatRange depth_scale{ 0.75f, 1.25f };
inline constexpr FloatRange depth_offset{ -0.15f, 0.15f };
inline constexpr FloatRange depth_lens_k1{ -0.25f, 0.25f };
inline constexpr IntRange edge_dilation_px{ 0, 4 };
inline constexpr FloatRange inpaint_strength{ 0.0f, 1.0f };
inline constexpr FloatRange temporal_blend{ 0.0f, 0.85f };
inline constexpr FloatRange depth_edge_threshold{ 0.01f, 0.30f };
inline constexpr FloatRange hud_depth_threshold{ 0.0001f, 0.02f };
inline constexpr FloatRange hud_parallax_offset{ -1.0f, 1.0f };
inline constexpr FloatRange micro_parallax_strength{ 0.0f, 1.0f };
inline constexpr FloatRange output_scale{ 0.5f, 1.0f };
inline constexpr FloatRange screen_distance_m{ 0.8f, 6.0f };
inline constexpr FloatRange screen_width_m{ 0.8f, 6.0f };
inline constexpr FloatRange screen_height_offset_m{ -1.2f, 1.2f };
inline constexpr FloatRange screen_curve_radius_m{ 1.5f, 8.0f };
inline constexpr IntRange desktop_preview_mode{ static_cast<int32_t>(DesktopPreviewMode::Off), static_cast<int32_t>(DesktopPreviewMode::DisocclusionMask) };
}

inline void sanitize(StereoSettings& s) noexcept {
    s.separation = limits::separation.clamp(s.separation);
    s.convergence = limits::convergence.clamp(s.convergence);
    s.max_disparity_pct = limits::max_disparity_pct.clamp(s.max_disparity_pct);
    s.depth_convention = limits::depth_convention.clamp(s.depth_convention);
    s.depth_near = limits::depth_near.clamp(s.depth_near);
    s.depth_far = limits::depth_far.clamp(s.depth_far);
    s.depth_scale_x = limits::depth_scale.clamp(s.depth_scale_x);
    s.depth_scale_y = limits::depth_scale.clamp(s.depth_scale_y);
    s.depth_offset_x = limits::depth_offset.clamp(s.depth_offset_x);
    s.depth_offset_y = limits::depth_offset.clamp(s.depth_offset_y);
    s.depth_lens_k1 = limits::depth_lens_k1.clamp(s.depth_lens_k1);
    s.edge_dilation_px = limits::edge_dilation_px.clamp(s.edge_dilation_px);
    s.inpaint_strength = limits::inpaint_strength.clamp(s.inpaint_strength);
    s.temporal_blend = limits::temporal_blend.clamp(s.temporal_blend);
    s.depth_edge_threshold = limits::depth_edge_threshold.clamp(s.depth_edge_threshold);
    s.hud_depth_threshold = limits::hud_depth_threshold.clamp(s.hud_depth_threshold);
    s.hud_parallax_offset = limits::hud_parallax_offset.clamp(s.hud_parallax_offset);
    s.micro_parallax_strength = limits::micro_parallax_strength.clamp(s.micro_parallax_strength);
    s.output_scale = limits::output_scale.clamp(s.output_scale);
    s.screen_distance_m = limits::screen_distance_m.clamp(s.screen_distance_m);
    s.screen_width_m = limits::screen_width_m.clamp(s.screen_width_m);
    s.screen_height_offset_m = limits::screen_height_offset_m.clamp(s.screen_height_offset_m);
    s.screen_curve_radius_m = limits::screen_curve_radius_m.clamp(s.screen_curve_radius_m);
    s.xr_flip_x = to_flip_override(static_cast<int32_t>(s.xr_flip_x));
    s.xr_flip_y = to_flip_override(static_cast<int32_t>(s.xr_flip_y));
    s.desktop_preview_mode = limits::desktop_preview_mode.clamp(s.desktop_preview_mode);
    // Up to 1.0.2 there was a second side-by-side preview, 2, which drew the same picture as 1.
    if (s.desktop_preview_mode == 2) {
        s.desktop_preview_mode = static_cast<int32_t>(DesktopPreviewMode::SideBySide);
    }
}

}
