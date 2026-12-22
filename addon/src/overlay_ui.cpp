#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include "overlay_ui.hpp"

#include <depthxr/win_sync.hpp>

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <string>

namespace depthxr {

namespace {

// Ctrl+Click lets the user type any number into a slider, so every slider clamps to its range.
bool slider(const char* label, float& value, FloatRange range, const char* format) {
    return ImGui::SliderFloat(label, &value, range.min, range.max, format, ImGuiSliderFlags_AlwaysClamp);
}

}

void draw_depthxr_overlay(AddonUiState& state) {
    if (!state.settings) return;
    StereoSettings& s = *state.settings;

    ImGui::TextUnformatted("DepthXR v" DEPTHXR_VERSION "  |  Zero-Copy Stereo 3D -> OpenXR Bridge");
    ImGui::Separator();

    bool host_alive = false;
    bool headset_connected = false;
    std::string backend_name = "Waiting for DepthXRHost.exe...";
    std::string runtime_name = "-";
    std::string host_status = "Launch DepthXRHost.exe to stream stereo frames to PICO Space Pro.";
    float xr_fps = 0.0f;
    float xr_ms = 0.0f;
    float ipd_mm = 63.0f;
    float head_x = 0.0f, head_y = 0.0f, head_z = 0.0f;

    if (state.ipc_shm) {
        const auto& host = state.ipc_shm->host;
        host_alive = speaks_this_protocol(host) &&
                     heartbeat_is_fresh(host.host_heartbeat_ms.load(std::memory_order_acquire), now_ms());
        if (host_alive) {
            headset_connected = host.headset_connected.load(std::memory_order_acquire) != 0;
            backend_name = read_cstr(host.backend_name);
            runtime_name = read_cstr(host.runtime_name);
            host_status = read_cstr(host.status_message);
            xr_fps = host.xr_fps;
            xr_ms = host.xr_frame_time_ms;
            ipd_mm = host.measured_ipd_mm;
            head_x = host.head_offset_m[0];
            head_y = host.head_offset_m[1];
            head_z = host.head_offset_m[2];
        }
    }

    if (host_alive && headset_connected) {
        ImGui::TextColored(ImVec4(0.25f, 0.95f, 0.45f, 1.0f), "[CONNECTED] %s (%s)", backend_name.c_str(), runtime_name.c_str());
        ImGui::Text("XR: %.1f FPS (%.2f ms) | IPD: %.1f mm | Head Offset: (%.3f, %.3f, %.3f) m",
            xr_fps, xr_ms, ipd_mm, head_x, head_y, head_z);
    } else if (host_alive) {
        ImGui::TextColored(ImVec4(1.0f, 0.80f, 0.25f, 1.0f), "[HOST RUNNING - WAITING FOR HEADSET] %s", host_status.c_str());
    } else if (state.unresponsive_host_running) {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f),
            "[HOST NOT ANSWERING] A DepthXRHost.exe is running but does not answer.");
        ImGui::TextWrapped("It may be waiting for the headset runtime to start. If this is still here after a minute, "
                           "the host is stuck or comes from another DepthXR release. "
                           "Close it, then press F12 to start the one that belongs to this add-on.");
    } else {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "[HOST OFFLINE] %s", host_status.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Launch Host Now")) {
            state.request_launch_host = true;
        }
    }

    ImGui::Text("Game API: %s | Stereo Eye: %ux%u | Add-on CPU: %.2f ms | Game: %.1f FPS | Published: %llu",
        state.active_api_name.c_str(),
        state.eye_width, state.eye_height,
        state.addon_cpu_ms, state.game_fps,
        static_cast<unsigned long long>(state.published_frames));

    if (state.has_valid_depth) {
        ImGui::TextColored(ImVec4(0.45f, 0.90f, 1.0f, 1.0f), "Depth Buffer: %s  |  Align: %s",
            state.last_depth_summary.c_str(), state.depth_align_status.c_str());
    } else {
        ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.25f, 1.0f), "Depth Buffer: %s", state.last_depth_summary.c_str());
    }

    ImGui::Separator();

    ImGui::Checkbox("Enable Stereo 3D Synthesis (F9)", &s.enabled);
    ImGui::SameLine();
    if (ImGui::Button("Recenter Screen (F11)")) {
        state.request_recenter = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Return to 3D / Reconnect VR (F12)")) {
        state.request_reconnect_vr = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Save Game Preset")) {
        state.request_save_profile = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset Defaults")) {
        state.request_reset_defaults = true;
    }

    if (!state.toast_message.empty()) {
        ImGui::TextColored(ImVec4(0.4f, 0.95f, 0.6f, 1.0f), "%s", state.toast_message.c_str());
    }

    if (ImGui::CollapsingHeader("1. Stereo Depth & Comfort", ImGuiTreeNodeFlags_DefaultOpen)) {
        slider("Stereo Separation", s.separation, limits::separation, "%.2f");
        slider("Convergence Plane", s.convergence, limits::convergence, "%.2f");
        slider("Max Disparity Clamp (%)", s.max_disparity_pct, limits::max_disparity_pct, "%.2f%%");
        slider("Micro Head-Parallax Strength", s.micro_parallax_strength, limits::micro_parallax_strength, "%.2f");
        slider("Per-Eye Resolution Scale", s.output_scale, limits::output_scale, "%.2f");
    }

    if (ImGui::CollapsingHeader("2. Disocclusion Inpainting & HUD Protection", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::SliderInt("Anti-Halo Edge Dilation (px)", &s.edge_dilation_px, limits::edge_dilation_px.min, limits::edge_dilation_px.max, "%d", ImGuiSliderFlags_AlwaysClamp);
        slider("Background Inpaint Strength", s.inpaint_strength, limits::inpaint_strength, "%.2f");
        slider("Temporal History Fill", s.temporal_blend, limits::temporal_blend, "%.2f");
        slider("Depth Edge Threshold", s.depth_edge_threshold, limits::depth_edge_threshold, "%.3f");
        ImGui::Separator();
        ImGui::Checkbox("HUD / 2D UI Protection (Keep UI flat & crisp)", &s.hud_protection);
        if (s.hud_protection) {
            slider("HUD Near-Clip Threshold", s.hud_depth_threshold, limits::hud_depth_threshold, "%.4f");
            slider("HUD Parallax Offset (%, + is behind the screen)", s.hud_parallax_offset, limits::hud_parallax_offset, "%.2f%%");
        }
    }

    if (ImGui::CollapsingHeader("3. PICO Space Pro Virtual Screen (PageUp/Down: Resize | Ctrl+Up/Down: Height | F11: Recenter)", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Checkbox("Use Curved Cylinder Screen (XR_KHR_composition_layer_cylinder)", &s.use_curved_screen);
        slider("Screen Width (m)", s.screen_width_m, limits::screen_width_m, "%.2f m");
        slider("Screen Distance (m)", s.screen_distance_m, limits::screen_distance_m, "%.2f m");
        slider("Height Offset from Eyes (m)", s.screen_height_offset_m, limits::screen_height_offset_m, "%+.2f m");
        if (s.use_curved_screen) {
            slider("Curve Radius (m)", s.screen_curve_radius_m, limits::screen_curve_radius_m, "%.2f m");
        }
        ImGui::Separator();
        const char* flip_items[] = { "Auto (Runtime Default)", "Force Off", "Force On" };
        int fx_idx = std::clamp(static_cast<int>(s.xr_flip_x) + 1, 0, 2);
        if (ImGui::Combo("Horizontal Flip (Mirror Fix)", &fx_idx, flip_items, 3)) {
            s.xr_flip_x = to_flip_override(fx_idx - 1);
        }
        int fy_idx = std::clamp(static_cast<int>(s.xr_flip_y) + 1, 0, 2);
        if (ImGui::Combo("Vertical Flip (Upside-Down Fix)", &fy_idx, flip_items, 3)) {
            s.xr_flip_y = to_flip_override(fy_idx - 1);
        }
        ImGui::Checkbox("Swap Left / Right Eyes", &s.xr_swap_eyes);
        ImGui::Checkbox("Auto-Launch DepthXRHost When Game Starts (Zero-Click)", &s.auto_launch_host);
    }

    if (ImGui::CollapsingHeader("4. Depth Buffer Calibration & Override")) {
        const char* conv_items[] = { "Auto (from Clear Depth)", "Standard-Z (0=near, 1=far)", "Reversed-Z (1=near, 0=far)" };
        int conv_idx = s.depth_convention + 1;
        if (ImGui::Combo("Depth Z Convention", &conv_idx, conv_items, 3)) {
            s.depth_convention = conv_idx - 1;
        }
        slider("Near Plane", s.depth_near, limits::depth_near, "%.3f");
        slider("Far Plane", s.depth_far, limits::depth_far, "%.1f");
        ImGui::Checkbox("Logarithmic Depth", &s.depth_logarithmic);
        ImGui::SameLine();
        ImGui::Checkbox("Flip Depth Vertically", &s.depth_flip_y);
        ImGui::Separator();
        ImGui::Checkbox("Auto-Align Depth (Lens / Overscan / DRS)", &s.auto_depth_align);
        ImGui::SameLine();
        if (ImGui::SmallButton("Re-Calibrate Now")) {
            s.depth_scale_x = 1.0f;
            s.depth_scale_y = 1.0f;
            s.depth_offset_x = 0.0f;
            s.depth_offset_y = 0.0f;
            s.depth_lens_k1 = 0.0f;
            s.auto_depth_align = true;
            state.request_recalibrate_align = true;
        }
        ImGui::Text("Alignment Status: %s", state.depth_align_status.c_str());
        slider("Manual Depth UV Scale X", s.depth_scale_x, limits::depth_scale, "%.4f");
        slider("Manual Depth UV Scale Y", s.depth_scale_y, limits::depth_scale, "%.4f");
        slider("Manual Depth Radial Lens K1", s.depth_lens_k1, limits::depth_lens_k1, "%+.4f");
        slider("Manual Depth UV Offset X", s.depth_offset_x, limits::depth_offset, "%+.4f");
        slider("Manual Depth UV Offset Y", s.depth_offset_y, limits::depth_offset, "%+.4f");

        if (state.depth_tracker) {
            const auto candidates = state.depth_tracker->get_last_frame_candidates();
            const auto current_override = state.depth_tracker->get_manual_override();

            if (ImGui::Button("Auto Select Depth Buffer")) {
                state.depth_tracker->set_manual_override({ 0 });
            }
            ImGui::Text("Detected Depth Candidates (%zu):", candidates.size());
            for (size_t i = 0; i < candidates.size() && i < 8; ++i) {
                const auto& c = candidates[i];
                const bool multisampled = c.sample_count > 1;
                char samples[40] = {};
                if (multisampled) {
                    std::snprintf(samples, sizeof(samples), " | %ux MSAA, not usable", c.sample_count);
                }
                char label[224] = {};
                std::snprintf(
                    label, sizeof(label),
                    "%s0x%llX | %ux%u%s | draws=%u | clear=%s(%.1f) | score=%.0f",
                    (current_override.handle == c.resource.handle) ? "[LOCKED] " : "",
                    static_cast<unsigned long long>(c.resource.handle),
                    c.width, c.height, samples, c.draw_calls,
                    c.has_clear_depth ? "yes" : "no", c.last_clear_depth,
                    c.score);
                // The engine reads depth with a plain copy, which cannot resolve a multisampled buffer.
                const ImGuiSelectableFlags flags = multisampled ? ImGuiSelectableFlags_Disabled : ImGuiSelectableFlags_None;
                if (ImGui::Selectable(label, current_override.handle == c.resource.handle, flags)) {
                    state.depth_tracker->set_manual_override(c.resource);
                }
            }
        }
    }

    if (ImGui::CollapsingHeader("5. Desktop Monitor Diagnostic Preview (F10)")) {
        static const char* const preview_items[] = {
            "Off (Keep Monitor 2D - Recommended for VR)",
            "Side-by-Side (each eye in half the window width)",
            "Red-Cyan Anaglyph",
            "Linearized Depth Map (+ Green HUD Mask)",
            "Disocclusion Inpaint Mask (Red = Filled)"
        };
        static_assert(std::size(preview_items) == std::size(kDesktopPreviewChoices));
        int choice = desktop_preview_choice(s.desktop_preview_mode);
        if (ImGui::Combo("Desktop Preview", &choice, preview_items, static_cast<int>(std::size(preview_items)))) {
            s.desktop_preview_mode = static_cast<int32_t>(kDesktopPreviewChoices[choice]);
        }
        ImGui::TextWrapped("Note: Zero-copy Left/Right eye textures are ALWAYS streamed to DepthXRHost even when Desktop Preview is Off.");
    }
}

}
