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
    StandardZ = 0, // 0 = near, 1 = far
    ReversedZ = 1, // 1 = near, 0 = far (UE4/UE5, modern Unity)
};

struct StereoSettings {
    bool enabled = true;

    // Stereoscopic geometry
    float separation = 1.35f;             // Perceived stereo strength (1.0 ~= comfortable default, max ~4.0)
    float convergence = 0.35f;            // Zero-parallax screen plane in perceptual depth [0..1]
    float max_disparity_pct = 2.0f;       // Comfort clamp: max horizontal eye shift in % of viewport width

    // Depth buffer interpretation & automatic Color-to-Depth UV alignment
    int32_t depth_convention = static_cast<int32_t>(DepthConvention::Auto);
    float depth_near = 0.1f;
    float depth_far = 100.0f;
    bool depth_logarithmic = false;
    bool depth_flip_y = false;
    bool auto_depth_align = true;         // Auto-detects post-FX lens distortion / overscan / DRS sub-viewports
    float depth_scale_x = 1.0f;           // Manual/override depth UV X scale around center (1.0 = 1:1)
    float depth_scale_y = 1.0f;           // Manual/override depth UV Y scale around center (1.0 = 1:1)
    float depth_offset_x = 0.0f;          // Manual/override depth UV X offset [-0.25..+0.25]
    float depth_offset_y = 0.0f;          // Manual/override depth UV Y offset [-0.25..+0.25]
    float depth_lens_k1 = 0.0f;           // Radial barrel/pincushion lens distortion coeff (0.0 = pinhole)

    // Quality & artifact suppression
    int32_t edge_dilation_px = 2;         // 2D + alpha-matting foreground dilation to suppress silhouette halos [0..4]
    float inpaint_strength = 1.0f;        // Fringe-decontaminated 2D epipolar disocclusion fill [0..1]
    float temporal_blend = 0.0f;          // Optional temporal history blend inside disoccluded pixels [0..0.85]
    float depth_edge_threshold = 0.08f;   // Depth jump threshold defining occlusion boundary

    // HUD / 2D UI protection
    bool hud_protection = true;
    float hud_depth_threshold = 0.0025f;  // Raw/near-clip threshold detecting 2D HUD overlays
    float hud_parallax_offset = 0.0f;     // Extra depth push for HUD (0 = screen plane)

    // Micro head-parallax window effect (3DoF translation feedback from headset)
    float micro_parallax_strength = 0.35f;

    // Output & virtual cinema geometry (synced live to headset backend via IPC)
    float output_scale = 1.0f;            // Per-eye output scale relative to game viewport [0.5..1.0]
    float screen_distance_m = 2.0f;       // Virtual screen distance in meters
    float screen_width_m = 2.80f;         // Floating spatial window width in meters [0.8..6.0]
    float screen_height_offset_m = 0.0f;  // Vertical height offset relative to eye level [-1.2..+1.2]
    float screen_curve_radius_m = 3.2f;   // Cylinder radius when curved screen is enabled
    bool use_curved_screen = false;       // Flat Quad default (avoids SteamVR D3D11 Cylinder V-flip/glitch)

    // Live headset orientation overrides (synced over IPC; -1/false = auto/default)
    int32_t xr_flip_x = -1;               // -1 = auto, 0 = off, 1 = force horizontal flip
    int32_t xr_flip_y = -1;               // -1 = auto, 0 = off, 1 = force vertical flip
    bool xr_swap_eyes = false;            // Swap Left/Right eyes if needed

    // Zero-step companion host auto-launch (starts DepthXRHost.exe automatically when game opens)
    bool auto_launch_host = true;
    std::string host_exe_path;            // Optional explicit path; auto-resolved via local dir / registry if empty

    // Optional local monitor diagnostic preview (Off keeps desktop clean 2D)
    int32_t desktop_preview_mode = static_cast<int32_t>(DesktopPreviewMode::Off);
};

// CPU reference implementation mirroring addon/src/shaders/stereo_dibr.hlsl
// Returns normalized perceptual linear depth in [0.0 (near), 1.0 (far)].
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
        // Standard perspective depth linearization: z_ndc = (far*(z_eye - near)) / (z_eye*(far - near))
        const float denom = far_c - z * (far_c - near_c);
        linear_eye = (near_c * far_c) / std::max(denom, 1e-6f);
    }

    const float normalized = (linear_eye - near_c) / std::max(far_c - near_c, 1e-6f);
    return std::clamp(normalized, 0.0f, 1.0f);
}

// Compute signed horizontal disparity in pixels for a given normalized linear depth d in [0, 1].
// Positive disparity corresponds to objects farther than the convergence plane (uncrossed parallax);
// negative disparity corresponds to objects nearer than the convergence plane (crossed / pop-out).
inline float compute_disparity_px(
    float linear_depth_01,
    uint32_t viewport_width,
    float separation,
    float convergence,
    float max_disparity_pct) noexcept
{
    const float d = std::clamp(linear_depth_01, 0.001f, 1.0f);
    const float conv = std::clamp(convergence, 0.05f, 0.95f);

    // Hyperbolic reciprocal mapping matches true perspective camera baseline shift:
    // disp ~ baseline * (1/Z_conv - 1/Z)
    // Using smooth depth shaping so foreground pop-out remains comfortable without clipping.
    const float inv_d = 1.0f / (d + 0.08f);
    const float inv_c = 1.0f / (conv + 0.08f);
    const float raw_parallax = (inv_c - inv_d) * 0.0055f * separation;

    const float max_pct = std::clamp(max_disparity_pct, 0.2f, 8.0f) * 0.01f;
    const float clamped = std::clamp(raw_parallax, -max_pct * 0.60f, max_pct);
    return clamped * static_cast<float>(viewport_width);
}

} // namespace depthxr
