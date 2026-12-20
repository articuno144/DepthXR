#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include "depth_tracker.hpp"
#include "overlay_ui.hpp"
#include "profile_store.hpp"
#include "stereo_engine.hpp"

#include <depthxr/ipc_protocol.hpp>
#include <depthxr/stereo_params.hpp>
#include <depthxr/win_sync.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

extern "C" __declspec(dllexport) const char* NAME = "DepthXR";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Zero-copy GPU Stereo 3D DIBR to OpenXR Bridge (PICO Space Pro + extensible headset backends)";

namespace {

using namespace depthxr;
using namespace reshade::api;

struct AddonGlobalState {
    std::mutex mutex;
    StereoSettings settings;
    DepthTracker depth_tracker;
    std::unique_ptr<IStereoDibrEngine> engine;
    SharedMemoryMapping<SharedMemoryBlock> ipc;

    device* active_device = nullptr;
    device_api active_api = device_api::d3d11;
    std::string active_api_name = "Unknown";
    std::string game_exe_name;
    std::string addon_dir;
    std::string profile_path;
    std::string last_depth_summary = "Initializing...";

    uint32_t generation = 0;
    uint32_t eye_width = 0;
    uint32_t eye_height = 0;
    uint64_t published_frames = 0;
    uint64_t last_processed_frame_tick = 0;
    bool processed_in_finish_effects = false;
    bool has_valid_depth = false;
    bool prev_has_valid_depth = false;
    bool logged_rich_scene_depth = false;
    std::string last_logged_depth_sig;
    bool host_auto_launch_attempted = false;
    bool was_headset_connected = false;
    float addon_gpu_ms = 0.0f;
    float game_fps = 0.0f;
    std::chrono::steady_clock::time_point last_frame_tp = std::chrono::steady_clock::now();
    std::string toast_message;
    std::chrono::steady_clock::time_point toast_expire_tp{};
};

AddonGlobalState g_state;

void set_toast(const std::string& msg, float seconds = 3.5f) {
    g_state.toast_message = msg;
    g_state.toast_expire_tp = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(static_cast<int>(seconds * 1000.0f));
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

bool file_exists_w(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY));
}

bool is_host_running() {
    if (g_state.ipc) {
        const uint64_t hb = g_state.ipc.get()->host.host_heartbeat_ms.load(std::memory_order_acquire);
        const uint64_t now = now_ms();
        if (hb > 0 && now >= hb && (now - hb) < 3000) {
            return true;
        }
    }
    HANDLE h_mtx = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\DepthXR_Host_SingleInstance_v1");
    if (h_mtx != nullptr) {
        CloseHandle(h_mtx);
        return true;
    }
    return false;
}

std::wstring resolve_host_exe_path() {
    // 1. Explicit path configured in DepthXR.json
    if (!g_state.settings.host_exe_path.empty()) {
        std::wstring p = utf8_to_wide(g_state.settings.host_exe_path);
        if (file_exists_w(p)) return p;
    }

    // 2. DepthXRHost.exe sitting right next to DepthXR.addon64 / game dir
    if (!g_state.addon_dir.empty()) {
        std::filesystem::path local_host = std::filesystem::path(utf8_to_wide(g_state.addon_dir)) / L"DepthXRHost.exe";
        if (file_exists_w(local_host.wstring())) return local_host.wstring();
    }

    // 3. Auto-registered path in HKCU\Software\DepthXR\HostPath (written by DepthXRHost & DepthXR Manager)
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\DepthXR", 0, KEY_READ, &hkey) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD size = sizeof(buf);
        DWORD type = 0;
        const bool ok = (RegQueryValueExW(hkey, L"HostPath", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &size) == ERROR_SUCCESS &&
                         (type == REG_SZ || type == REG_EXPAND_SZ) && buf[0] != L'\0');
        RegCloseKey(hkey);
        if (ok && file_exists_w(buf)) {
            return std::wstring(buf);
        }
    }
    return {};
}

bool try_launch_host(bool manual) {
    if (is_host_running()) {
        if (manual) {
            set_toast("DepthXR Host is already running.", 3.0f);
        }
        return true;
    }

    const std::wstring host_exe = resolve_host_exe_path();
    if (host_exe.empty()) {
        reshade::log::message(reshade::log::level::warning,
            "[DepthXR] Auto-launch skipped: DepthXRHost.exe path not found (set host_exe_path in DepthXR.json or run DepthXRHost.exe once).");
        if (manual) {
            set_toast("DepthXRHost.exe not found! Run DepthXRHost once or set host_exe_path.", 5.0f);
        }
        return false;
    }

    std::wstring cmd = L"\"" + host_exe + L"\" --backend pico_space_pro --floating-window --auto-exit --minimized";
    std::wstring work_dir = std::filesystem::path(host_exe).parent_path().wstring();

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWMINNOACTIVE;

    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_NEW_CONSOLE | CREATE_NEW_PROCESS_GROUP;
    const BOOL ok = CreateProcessW(
        host_exe.c_str(),
        cmd.data(),
        nullptr,
        nullptr,
        FALSE,
        flags,
        nullptr,
        work_dir.empty() ? nullptr : work_dir.c_str(),
        &si,
        &pi);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        reshade::log::message(reshade::log::level::info,
            "[DepthXR] Auto-launched DepthXRHost.exe (minimized, inherited privileges, auto-exit enabled).");
        set_toast("DepthXR: Connecting to PICO Space Pro 3D...", 4.5f);
        return true;
    }

    char err_msg[192] = {};
    std::snprintf(err_msg, sizeof(err_msg), "[DepthXR] Failed to auto-launch DepthXRHost.exe (err=%lu)", GetLastError());
    reshade::log::message(reshade::log::level::warning, err_msg);
    if (manual) {
        set_toast(err_msg, 5.0f);
    }
    return false;
}

const char* api_to_string(device_api api) {
    switch (api) {
        case device_api::d3d9:   return "Direct3D 9 (unsupported)";
        case device_api::d3d10:  return "Direct3D 10 (unsupported)";
        case device_api::d3d11:  return "Direct3D 11";
        case device_api::d3d12:  return "Direct3D 12";
        case device_api::opengl: return "OpenGL (unsupported)";
        case device_api::vulkan: return "Vulkan (unsupported)";
        default:                 return "Unknown";
    }
}

void init_ipc_and_profile() {
    g_state.game_exe_name = get_current_exe_filename();

    char base_path[MAX_PATH] = {};
    size_t base_size = sizeof(base_path);
    reshade::get_reshade_base_path(base_path, &base_size);
    std::string game_dir(base_path);
    if (game_dir.empty()) {
        char exe_full[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe_full, MAX_PATH);
        game_dir = std::filesystem::path(exe_full).parent_path().string();
    }

    g_state.addon_dir = game_dir;
    g_state.profile_path = ProfileStore::get_default_profile_path(game_dir);
    if (ProfileStore::load(g_state.profile_path, g_state.settings)) {
        std::string msg = "[DepthXR] Loaded per-game stereo profile: " + g_state.profile_path;
        reshade::log::message(reshade::log::level::info, msg.c_str());
    } else {
        // Also check optional presets/<exe_stem>.json next to addon
        const auto stem = std::filesystem::path(g_state.game_exe_name).stem().string();
        const auto preset_path = (std::filesystem::path(game_dir) / "presets" / (stem + ".json")).string();
        if (ProfileStore::load(preset_path, g_state.settings)) {
            std::string msg = "[DepthXR] Loaded bundled preset: " + preset_path;
            reshade::log::message(reshade::log::level::info, msg.c_str());
        }
    }

    bool created = false;
    if (g_state.ipc.create_or_open(kIpcSharedMemoryName, &created)) {
        auto* shm = g_state.ipc.get();
        shm->addon.magic = kIpcMagic;
        shm->addon.protocol_version = kIpcProtocolVersion;
        shm->addon.producer_pid.store(GetCurrentProcessId(), std::memory_order_release);
        copy_cstr(shm->addon.game_exe_name, sizeof(shm->addon.game_exe_name), g_state.game_exe_name.c_str());
        reshade::log::message(reshade::log::level::info, "[DepthXR] Shared memory IPC ready (Local\\DepthXR_IPC_v1).");
    } else {
        reshade::log::message(reshade::log::level::error, "[DepthXR] Failed to open shared memory IPC!");
    }
}

void on_init_device(device* dev) {
    if (!dev) return;
    const auto api = dev->get_api();
    if (api != device_api::d3d11 && api != device_api::d3d12) {
        std::string msg = std::string("[DepthXR] Ignoring non-D3D11/12 device: ") + api_to_string(api);
        reshade::log::message(reshade::log::level::info, msg.c_str());
    }
    // Engine is initialized lazily on the exact device owning the active SwapChain / effect_runtime!
}

void on_destroy_device(device* dev) {
    if (!dev) return;
    std::lock_guard<std::mutex> lock(g_state.mutex);
    g_state.depth_tracker.on_destroy_device(dev);
    if (dev == g_state.active_device) {
        if (g_state.engine) {
            g_state.engine->shutdown();
            g_state.engine.reset();
        }
        g_state.active_device = nullptr;
        if (g_state.ipc) {
            g_state.ipc.get()->addon.stereo_active.store(0, std::memory_order_release);
        }
    }
}

bool on_create_resource(device* dev, resource_desc& desc, subresource_data* init, resource_usage state) {
    return g_state.depth_tracker.on_create_resource(dev, desc, init, state);
}

void on_init_resource(device* dev, const resource_desc& desc, const subresource_data* init, resource_usage state, resource res) {
    g_state.depth_tracker.on_init_resource(dev, desc, init, state, res);
}

void on_destroy_resource(device* dev, resource res) {
    g_state.depth_tracker.on_destroy_resource(dev, res);
}

void on_bind_rtv_dsv(command_list* cmd_list, uint32_t count, const resource_view* rtvs, resource_view dsv) {
    g_state.depth_tracker.on_bind_render_targets_and_depth_stencil(cmd_list, count, rtvs, dsv);
}

bool on_begin_render_pass(command_list* cmd_list, uint32_t count, const render_pass_render_target_desc* rts, const render_pass_depth_stencil_desc* ds, render_pass_flags) {
    g_state.depth_tracker.on_begin_render_pass(cmd_list, count, rts, ds);
    return false;
}

bool on_draw(command_list* cmd_list, uint32_t vertex_count, uint32_t instance_count, uint32_t, uint32_t) {
    g_state.depth_tracker.on_draw(cmd_list, vertex_count, instance_count);
    return false;
}

bool on_draw_indexed(command_list* cmd_list, uint32_t index_count, uint32_t instance_count, uint32_t, int32_t, uint32_t) {
    g_state.depth_tracker.on_draw(cmd_list, index_count, instance_count);
    return false;
}

bool on_draw_indirect(command_list* cmd_list, indirect_command type, resource, uint64_t, uint32_t draw_count, uint32_t) {
    if (type == indirect_command::draw || type == indirect_command::draw_indexed) {
        g_state.depth_tracker.on_draw(cmd_list, std::max(draw_count, 1u) * 64u, 1u);
    }
    return false;
}

void on_bind_viewports(command_list* cmd_list, uint32_t first, uint32_t count, const viewport* viewports) {
    g_state.depth_tracker.on_bind_viewports(cmd_list, first, count, viewports);
}

bool on_clear_dsv(command_list* cmd_list, resource_view dsv, const float* depth, const uint8_t*, uint32_t, const rect*) {
    g_state.depth_tracker.on_clear_depth_stencil_view(cmd_list, dsv, depth);
    return false;
}

void run_stereo_frame(effect_runtime* runtime, command_list* cmd_list, bool from_present) {
    if (!runtime) return;
    std::lock_guard<std::mutex> lock(g_state.mutex);

    device* dev = runtime->get_device();
    if (!dev) return;
    if (!g_state.engine || dev != g_state.active_device) {
        const auto api = dev->get_api();
        if (api != device_api::d3d11 && api != device_api::d3d12) return;
        if (g_state.engine) {
            g_state.engine->shutdown();
            g_state.engine.reset();
        }
        auto eng = (api == device_api::d3d11)
            ? create_d3d11_stereo_engine()
            : create_d3d12_stereo_engine();
        if (eng && eng->initialize(dev)) {
            g_state.engine = std::move(eng);
            g_state.active_device = dev;
            g_state.active_api = api;
            g_state.active_api_name = api_to_string(api);
            g_state.generation += 1;
        } else {
            return;
        }
    }

    // Handle quick in-game hotkeys
    if (runtime->is_key_pressed(VK_F9)) {
        g_state.settings.enabled = !g_state.settings.enabled;
        set_toast(g_state.settings.enabled ? "DepthXR: Stereo 3D Enabled (F9)" : "DepthXR: Stereo 3D Paused (F9)", 3.0f);
    }
    if (runtime->is_key_pressed(VK_F10)) {
        g_state.settings.desktop_preview_mode = (g_state.settings.desktop_preview_mode + 1) % 6;
        static const char* kPreviewNames[] = { "Off (2D)", "Full-SBS", "Half-SBS", "Anaglyph", "Depth Map", "Inpaint Mask" };
        set_toast(std::string("DepthXR: Desktop Preview -> ") + kPreviewNames[g_state.settings.desktop_preview_mode], 2.5f);
    }
    if (runtime->is_key_pressed(VK_F11) && g_state.ipc) {
        g_state.ipc.get()->host.recenter_seq.fetch_add(1, std::memory_order_acq_rel);
        set_toast("DepthXR: Screen recentered to eye level & gaze (F11)", 3.0f);
    }
    if (runtime->is_key_pressed(VK_F12)) {
        if (!is_host_running()) {
            g_state.host_auto_launch_attempted = true;
            try_launch_host(true);
        } else if (g_state.ipc) {
            g_state.ipc.get()->host.reconnect_seq.fetch_add(1, std::memory_order_acq_rel);
            set_toast("DepthXR: Reconnecting PICO Space Pro 3D view (F12)...", 3.5f);
        }
    }
    if (runtime->is_key_pressed(VK_PRIOR)) { // PageUp: grow screen size live
        g_state.settings.screen_width_m = std::clamp(g_state.settings.screen_width_m + 0.20f, 0.8f, 6.0f);
        char msg[96] = {};
        std::snprintf(msg, sizeof(msg), "DepthXR: Screen Width %.2f m (PageUp/PageDown)", g_state.settings.screen_width_m);
        set_toast(msg, 2.5f);
    }
    if (runtime->is_key_pressed(VK_NEXT)) { // PageDown: shrink screen size live
        g_state.settings.screen_width_m = std::clamp(g_state.settings.screen_width_m - 0.20f, 0.8f, 6.0f);
        char msg[96] = {};
        std::snprintf(msg, sizeof(msg), "DepthXR: Screen Width %.2f m (PageUp/PageDown)", g_state.settings.screen_width_m);
        set_toast(msg, 2.5f);
    }
    if (runtime->is_key_down(VK_CONTROL) && runtime->is_key_pressed(VK_UP)) {
        g_state.settings.screen_height_offset_m = std::clamp(g_state.settings.screen_height_offset_m + 0.08f, -1.2f, 1.2f);
        char msg[96] = {};
        std::snprintf(msg, sizeof(msg), "DepthXR: Screen Height %+.2f m (Ctrl+Up/Down)", g_state.settings.screen_height_offset_m);
        set_toast(msg, 2.5f);
    }
    if (runtime->is_key_down(VK_CONTROL) && runtime->is_key_pressed(VK_DOWN)) {
        g_state.settings.screen_height_offset_m = std::clamp(g_state.settings.screen_height_offset_m - 0.08f, -1.2f, 1.2f);
        char msg[96] = {};
        std::snprintf(msg, sizeof(msg), "DepthXR: Screen Height %+.2f m (Ctrl+Up/Down)", g_state.settings.screen_height_offset_m);
        set_toast(msg, 2.5f);
    }

    // FPS tracking
    const auto now_tp = std::chrono::steady_clock::now();
    const float dt_ms = std::chrono::duration<float, std::milli>(now_tp - g_state.last_frame_tp).count();
    g_state.last_frame_tp = now_tp;
    if (dt_ms > 0.1f && dt_ms < 2000.0f) {
        const float inst_fps = 1000.0f / dt_ms;
        g_state.game_fps = (g_state.game_fps < 1.0f) ? inst_fps : (g_state.game_fps * 0.92f + inst_fps * 0.08f);
    }

    // Read current backbuffer & select best depth buffer for this frame
    const resource backbuffer = runtime->get_current_back_buffer();
    uint32_t bb_w = 0, bb_h = 0;
    runtime->get_screenshot_width_and_height(&bb_w, &bb_h);
    const SelectedDepthResult depth = g_state.depth_tracker.finalize_frame(dev, bb_w, bb_h);
    g_state.last_depth_summary = depth.summary;
    g_state.has_valid_depth = (depth.resource.handle != 0);

    // Diagnostic log on depth state transitions (invalid -> valid, resolution/format/snapshot change)
    // plus periodic fallback when no depth is found yet, so ReShade.log always reveals exact depth candidates.
    char cur_depth_sig[96] = {};
    if (g_state.has_valid_depth) {
        std::snprintf(cur_depth_sig, sizeof(cur_depth_sig), "%ux%u_fmt%u_rz%u_snap%u",
            depth.width, depth.height, static_cast<unsigned>(depth.format),
            depth.detected_reversed_z ? 1u : 0u, depth.from_clear_snapshot ? 1u : 0u);
    }
    const bool depth_became_valid = (g_state.has_valid_depth && !g_state.prev_has_valid_depth);
    const bool depth_sig_changed = (g_state.has_valid_depth && g_state.last_logged_depth_sig != cur_depth_sig);
    const bool rich_scene_ready = (g_state.has_valid_depth && !g_state.logged_rich_scene_depth && depth.draw_calls >= 50);
    g_state.prev_has_valid_depth = g_state.has_valid_depth;
    if (depth_became_valid || depth_sig_changed || rich_scene_ready ||
        (!g_state.has_valid_depth && (g_state.published_frames % 300 == 30)) ||
        g_state.published_frames == 60 || g_state.published_frames == 300)
    {
        if (g_state.has_valid_depth) {
            g_state.last_logged_depth_sig = cur_depth_sig;
            if (rich_scene_ready) {
                g_state.logged_rich_scene_depth = true;
            }
        }
        const auto cands = g_state.depth_tracker.get_last_frame_candidates();
        char dbg[320] = {};
        if (cands.empty()) {
            std::snprintf(dbg, sizeof(dbg), "[DepthXR] Depth diag (frame %llu): 0 candidates seen (bb=%ux%u) | selected=%s",
                static_cast<unsigned long long>(g_state.published_frames), bb_w, bb_h, depth.summary.c_str());
            reshade::log::message(reshade::log::level::info, dbg);
        } else {
            std::snprintf(dbg, sizeof(dbg), "[DepthXR] Depth diag (frame %llu): %zu cands (bb=%ux%u) | selected=%s",
                static_cast<unsigned long long>(g_state.published_frames), cands.size(), bb_w, bb_h, depth.summary.c_str());
            reshade::log::message(reshade::log::level::info, dbg);
            const size_t show_n = std::min<size_t>(cands.size(), 8);
            for (size_t i = 0; i < show_n; ++i) {
                const auto& c = cands[i];
                std::snprintf(dbg, sizeof(dbg),
                    "[DepthXR]   cand[%zu]: %ux%u samples=%u fmt=%u draws=%u verts=%llu clears=%u hasClear=%u clearZ=%.3f snap=%u vp=(%.0f,%.0f,%.0f,%.0f) score=%.0f",
                    i, c.width, c.height, c.sample_count, static_cast<unsigned>(c.format),
                    c.draw_calls, static_cast<unsigned long long>(c.vertices),
                    c.clear_count, c.has_clear_depth ? 1u : 0u, c.last_clear_depth,
                    c.has_snapshot_copy ? 1u : 0u,
                    c.viewport_x, c.viewport_y, c.viewport_w, c.viewport_h, c.score);
                reshade::log::message(reshade::log::level::info, dbg);
            }
        }
    }

    if (!g_state.settings.enabled) {
        if (g_state.ipc) {
            g_state.ipc.get()->addon.stereo_active.store(0, std::memory_order_release);
            g_state.ipc.get()->addon.producer_heartbeat_ms.store(now_ms(), std::memory_order_release);
        }
        return;
    }

    // Read micro-head-parallax pose feedback from Host (if connected)
    float head_offset[3] = { 0.0f, 0.0f, 0.0f };
    bool headset_connected_now = false;
    if (g_state.ipc) {
        const auto& host = g_state.ipc.get()->host;
        const uint64_t hb = host.host_heartbeat_ms.load(std::memory_order_acquire);
        if (hb > 0 && now_ms() - hb < 2000 && host.headset_connected.load(std::memory_order_acquire) != 0) {
            headset_connected_now = true;
            head_offset[0] = host.head_offset_m[0];
            head_offset[1] = host.head_offset_m[1];
            head_offset[2] = host.head_offset_m[2];
        }
    }
    if (headset_connected_now && !g_state.was_headset_connected) {
        set_toast("DepthXR: PICO Space Pro 3D Active  |  PageUp/Dn: Size  |  F11: Recenter  |  Home: Menu", 5.5f);
    }
    g_state.was_headset_connected = headset_connected_now;

    if (!cmd_list) {
        auto* q = runtime->get_command_queue();
        if (q) cmd_list = q->get_immediate_command_list();
    }
    if (!cmd_list) return;

    StereoPublishInfo pub{};
    const StereoFrameResult res = g_state.engine->process_frame(
        runtime, cmd_list, backbuffer, depth, g_state.settings, head_offset, from_present, pub);
    if (!res.ok) return;

    g_state.eye_width = pub.eye_width;
    g_state.eye_height = pub.eye_height;
    g_state.addon_gpu_ms = (g_state.addon_gpu_ms < 0.001f)
        ? res.gpu_submit_ms : (g_state.addon_gpu_ms * 0.9f + res.gpu_submit_ms * 0.1f);
    g_state.published_frames = res.published_frame_index;

    // Publish frame handles & live telemetry to SharedMemory IPC
    if (g_state.ipc) {
        auto& a = g_state.ipc.get()->addon;
        a.magic = kIpcMagic;
        a.protocol_version = kIpcProtocolVersion;
        a.producer_pid.store(GetCurrentProcessId(), std::memory_order_relaxed);
        a.graphics_api = static_cast<uint32_t>(pub.api);
        a.adapter_luid_low = pub.adapter_luid_low;
        a.adapter_luid_high = pub.adapter_luid_high;
        a.dxgi_format = pub.dxgi_format;
        a.eye_width = pub.eye_width;
        a.eye_height = pub.eye_height;
        a.slot_count = kRingSlots;
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            a.left_tex_handles[i] = pub.left_handles[i];
            a.right_tex_handles[i] = pub.right_handles[i];
        }
        a.fence_handle = pub.fence_handle;

        a.screen_distance_m = g_state.settings.screen_distance_m;
        a.screen_width_m = g_state.settings.screen_width_m;
        a.screen_curve_radius_m = g_state.settings.screen_curve_radius_m;
        a.use_curved_screen = g_state.settings.use_curved_screen ? 1u : 0u;
        a.screen_height_offset_m = g_state.settings.screen_height_offset_m;
        a.xr_flip_x = static_cast<int32_t>(g_state.settings.xr_flip_x);
        a.xr_flip_y = static_cast<int32_t>(g_state.settings.xr_flip_y);
        a.xr_swap_eyes = g_state.settings.xr_swap_eyes ? 1u : 0u;

        a.has_valid_depth = g_state.has_valid_depth ? 1u : 0u;
        a.depth_width = depth.width;
        a.depth_height = depth.height;
        a.depth_is_reversed_z = depth.detected_reversed_z ? 1u : 0u;
        a.hud_protected = g_state.settings.hud_protection ? 1u : 0u;
        a.addon_gpu_ms = g_state.addon_gpu_ms;
        a.game_fps = g_state.game_fps;
        a.current_separation = g_state.settings.separation;
        a.current_convergence = g_state.settings.convergence;
        copy_cstr(a.game_exe_name, sizeof(a.game_exe_name), g_state.game_exe_name.c_str());
        copy_cstr(a.depth_status_text, sizeof(a.depth_status_text), depth.summary.c_str());

        if (pub.resources_recreated || a.generation.load(std::memory_order_relaxed) == 0) {
            g_state.generation += 1;
            a.generation.store(g_state.generation, std::memory_order_release);
        }

        a.latest_slot.store(res.published_slot, std::memory_order_relaxed);
        a.stereo_active.store(1u, std::memory_order_relaxed);
        a.producer_heartbeat_ms.store(now_ms(), std::memory_order_relaxed);
        a.latest_frame_index.store(res.published_frame_index, std::memory_order_release);

        // Zero-click auto-launch: once the game publishes its first stereo frames, ensure DepthXRHost.exe is running
        if (!g_state.host_auto_launch_attempted &&
            g_state.settings.auto_launch_host &&
            g_state.published_frames >= 3)
        {
            g_state.host_auto_launch_attempted = true;
            try_launch_host(false);
        }
    }
}

void on_reshade_finish_effects(effect_runtime* runtime, command_list* cmd_list, resource_view, resource_view) {
    g_state.processed_in_finish_effects = true;
    run_stereo_frame(runtime, cmd_list, false);
}

void on_reshade_present(effect_runtime* runtime) {
    if (!g_state.processed_in_finish_effects) {
        run_stereo_frame(runtime, nullptr, true);
    }
    g_state.processed_in_finish_effects = false;
}

void on_draw_overlay(effect_runtime*) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    AddonUiState ui{};
    ui.settings = &g_state.settings;
    ui.depth_tracker = &g_state.depth_tracker;
    ui.ipc_shm = g_state.ipc.get();
    ui.profile_path = g_state.profile_path;
    ui.active_api_name = g_state.active_api_name;
    ui.last_depth_summary = g_state.last_depth_summary;
    ui.depth_align_status = g_state.engine ? g_state.engine->get_depth_align_status() : std::string("Initializing...");
    ui.eye_width = g_state.eye_width;
    ui.eye_height = g_state.eye_height;
    ui.addon_gpu_ms = g_state.addon_gpu_ms;
    ui.game_fps = g_state.game_fps;
    ui.published_frames = g_state.published_frames;
    ui.has_valid_depth = g_state.has_valid_depth;
    ui.toast_message = g_state.toast_message;

    draw_depthxr_overlay(ui);

    if (ui.request_save_profile) {
        if (ProfileStore::save(g_state.profile_path, g_state.settings)) {
            set_toast("Saved preset to " + g_state.profile_path, 3.5f);
        } else {
            set_toast("Failed to save preset!", 4.0f);
        }
    }
    if (ui.request_reset_defaults) {
        g_state.settings = StereoSettings{};
        set_toast("Reset stereo settings to defaults.", 3.5f);
    }
    if (ui.request_recenter && g_state.ipc) {
        g_state.ipc.get()->host.recenter_seq.fetch_add(1, std::memory_order_acq_rel);
        set_toast("DepthXR: Screen recentered to eye level & gaze.", 3.0f);
    }
    if (ui.request_reconnect_vr) {
        if (!is_host_running()) {
            g_state.host_auto_launch_attempted = true;
            try_launch_host(true);
        } else if (g_state.ipc) {
            g_state.ipc.get()->host.reconnect_seq.fetch_add(1, std::memory_order_acq_rel);
            set_toast("DepthXR: Reconnecting PICO Space Pro 3D view...", 3.5f);
        }
    }
    if (ui.request_launch_host) {
        g_state.host_auto_launch_attempted = true;
        try_launch_host(true);
    }
    if (ui.request_recalibrate_align && g_state.engine) {
        g_state.engine->request_recalibrate_depth_align();
        set_toast("DepthXR: Re-calibrating automatic Color-to-Depth alignment...", 3.0f);
    }
}

void on_reshade_hud_overlay(effect_runtime*) {
    std::string msg;
    {
        std::lock_guard<std::mutex> lock(g_state.mutex);
        if (g_state.toast_message.empty() || std::chrono::steady_clock::now() >= g_state.toast_expire_tp) {
            return;
        }
        msg = g_state.toast_message;
    }

    ImGui::SetNextWindowPos(ImVec2(24.0f, 24.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.78f);
    const ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoInputs |
        ImGuiWindowFlags_NoMove;
    if (ImGui::Begin("##DepthXR_HUD_Toast", nullptr, flags)) {
        ImGui::TextColored(ImVec4(0.35f, 0.95f, 0.65f, 1.0f), "%s", msg.c_str());
    }
    ImGui::End();
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID lpvReserved) {
    switch (fdwReason) {
        case DLL_PROCESS_ATTACH:
            DisableThreadLibraryCalls(hModule);
            if (!reshade::register_addon(hModule)) {
                return FALSE;
            }
            init_ipc_and_profile();

            reshade::register_event<reshade::addon_event::init_device>(on_init_device);
            reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
            reshade::register_event<reshade::addon_event::create_resource>(on_create_resource);
            reshade::register_event<reshade::addon_event::init_resource>(on_init_resource);
            reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
            reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_rtv_dsv);
            reshade::register_event<reshade::addon_event::begin_render_pass>(on_begin_render_pass);
            reshade::register_event<reshade::addon_event::draw>(on_draw);
            reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
            reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
            reshade::register_event<reshade::addon_event::bind_viewports>(on_bind_viewports);
            reshade::register_event<reshade::addon_event::clear_depth_stencil_view>(on_clear_dsv);
            reshade::register_event<reshade::addon_event::reshade_finish_effects>(on_reshade_finish_effects);
            reshade::register_event<reshade::addon_event::reshade_present>(on_reshade_present);
            reshade::register_event<reshade::addon_event::reshade_overlay>(on_reshade_hud_overlay);
            reshade::register_overlay("DepthXR", on_draw_overlay);
            break;

        case DLL_PROCESS_DETACH:
            // Only perform full COM/mutex teardown on explicit FreeLibrary (lpvReserved == nullptr).
            // During process termination (lpvReserved != nullptr), other threads and GPU DLLs may
            // already be torn down by the OS loader, so locking mutexes or releasing COM interfaces
            // inside DllMain can deadlock or trigger ucrtbase abort (0xc0000409).
            if (lpvReserved == nullptr) {
                reshade::unregister_overlay("DepthXR", on_draw_overlay);
                reshade::unregister_event<reshade::addon_event::reshade_overlay>(on_reshade_hud_overlay);
                reshade::unregister_event<reshade::addon_event::init_device>(on_init_device);
                reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
                reshade::unregister_event<reshade::addon_event::create_resource>(on_create_resource);
                reshade::unregister_event<reshade::addon_event::init_resource>(on_init_resource);
                reshade::unregister_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
                reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_rtv_dsv);
                reshade::unregister_event<reshade::addon_event::begin_render_pass>(on_begin_render_pass);
                reshade::unregister_event<reshade::addon_event::draw>(on_draw);
                reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
                reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
                reshade::unregister_event<reshade::addon_event::bind_viewports>(on_bind_viewports);
                reshade::unregister_event<reshade::addon_event::clear_depth_stencil_view>(on_clear_dsv);
                reshade::unregister_event<reshade::addon_event::reshade_finish_effects>(on_reshade_finish_effects);
                reshade::unregister_event<reshade::addon_event::reshade_present>(on_reshade_present);
                {
                    std::lock_guard<std::mutex> lock(g_state.mutex);
                    if (g_state.engine) {
                        g_state.engine->shutdown();
                        g_state.engine.reset();
                    }
                    if (g_state.ipc) {
                        auto& a = g_state.ipc.get()->addon;
                        a.stereo_active.store(0, std::memory_order_release);
                        a.producer_heartbeat_ms.store(0, std::memory_order_release);
                        a.producer_pid.store(0, std::memory_order_release);
                        g_state.ipc.close();
                    }
                }
                reshade::unregister_addon(hModule);
            } else if (g_state.ipc) {
                auto& a = g_state.ipc.get()->addon;
                a.stereo_active.store(0, std::memory_order_release);
                a.producer_heartbeat_ms.store(0, std::memory_order_release);
                a.producer_pid.store(0, std::memory_order_release);
            }
            break;
    }
    return TRUE;
}
