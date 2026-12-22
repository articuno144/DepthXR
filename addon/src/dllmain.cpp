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
#include <cwchar>
#include <filesystem>
#include <iterator>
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
    device* failed_device = nullptr;
    effect_runtime* active_runtime = nullptr;
    uint64_t active_runtime_area = 0;
    uint32_t foreign_presents = 0;
    std::string active_api_name = "Unknown";
    std::string game_exe_name;
    std::filesystem::path game_dir;
    std::filesystem::path profile_path;
    std::string last_depth_summary = "Initializing...";

    uint32_t generation = 0;
    uint32_t announced_texture_epoch = 0;
    uint32_t eye_width = 0;
    uint32_t eye_height = 0;
    uint64_t published_frames = 0;
    uint64_t frames_seen = 0;
    bool processed_in_finish_effects = false;
    bool overlay_open = false;
    bool has_valid_depth = false;
    bool prev_depth_selected = false;
    bool logged_rich_scene_depth = false;
    std::string last_logged_depth_sig;
    bool host_auto_launch_attempted = false;
    bool was_headset_connected = false;
    bool was_streaming = true;
    float addon_cpu_ms = 0.0f;
    float game_fps = 0.0f;
    std::chrono::steady_clock::time_point last_frame_tp = std::chrono::steady_clock::now();
    std::string toast_message;
    std::chrono::steady_clock::time_point toast_expire_tp{};
};

// Never destroyed when the process exits. A static object's destructor would run under the loader
// lock during termination and release the engine's GPU objects after the game's graphics DLLs may
// already be gone. The state is deleted only when ReShade unloads the add-on while the game runs.
AddonGlobalState& g_state = *new AddonGlobalState();

void set_toast(const std::string& msg, float seconds = 3.5f) {
    g_state.toast_message = msg;
    g_state.toast_expire_tp = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(static_cast<int>(seconds * 1000.0f));
}

std::string current_toast() {
    return (std::chrono::steady_clock::now() < g_state.toast_expire_tp) ? g_state.toast_message : std::string();
}

bool file_exists_w(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY));
}

bool host_is_responding() {
    if (!g_state.ipc) return false;
    const auto& host = g_state.ipc.get()->host;
    return speaks_this_protocol(host) &&
           heartbeat_is_fresh(host.host_heartbeat_ms.load(std::memory_order_acquire), now_ms());
}

bool host_process_exists() {
    const std::wstring name = instance_object_name(kHostSingleInstanceMutexName);
    HANDLE h_mtx = OpenMutexW(SYNCHRONIZE, FALSE, name.c_str());
    if (h_mtx != nullptr) {
        CloseHandle(h_mtx);
        return true;
    }
    // An elevated host owns a mutex this process may not open.
    return GetLastError() == ERROR_ACCESS_DENIED;
}

bool is_host_running() {
    return host_is_responding() || host_process_exists();
}

std::wstring resolve_host_exe_path() {
    if (!g_state.settings.host_exe_path.empty()) {
        std::wstring p = utf8_to_wide(g_state.settings.host_exe_path);
        if (file_exists_w(p)) return p;
    }

    const std::filesystem::path local_host = g_state.game_dir / L"DepthXRHost.exe";
    if (file_exists_w(local_host.wstring())) return local_host.wstring();

    // RegGetValueW terminates the string even when the stored value is not, and reports its size
    // in bytes including that terminator.
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\DepthXR", L"HostPath", RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS) {
        return {};
    }
    std::wstring registered(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\DepthXR", L"HostPath", RRF_RT_REG_SZ, nullptr, registered.data(), &bytes) != ERROR_SUCCESS) {
        return {};
    }
    registered.resize(std::wcslen(registered.c_str()));
    return file_exists_w(registered) ? registered : std::wstring();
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
            "Auto-launch skipped: DepthXRHost.exe path not found (set host_exe_path in DepthXR.json or run DepthXRHost.exe once).");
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
            "Auto-launched DepthXRHost.exe (minimized, inherited privileges, auto-exit enabled).");
        set_toast("DepthXR: Connecting to PICO Space Pro 3D...", 4.5f);
        return true;
    }

    char err_msg[192] = {};
    std::snprintf(err_msg, sizeof(err_msg), "Failed to auto-launch DepthXRHost.exe (err=%lu)", GetLastError());
    reshade::log::message(reshade::log::level::warning, err_msg);
    if (manual) {
        set_toast(err_msg, 5.0f);
    }
    return false;
}

void request_reconnect_or_launch_host(const char* toast_text) {
    if (!is_host_running()) {
        g_state.host_auto_launch_attempted = true;
        try_launch_host(true);
    } else if (g_state.ipc) {
        g_state.ipc.get()->host.reconnect_seq.fetch_add(1, std::memory_order_acq_rel);
        set_toast(toast_text, 3.5f);
    }
}

bool owns_producer_slot() noexcept {
    return g_state.ipc &&
           g_state.ipc.get()->addon.producer_pid.load(std::memory_order_acquire) == GetCurrentProcessId();
}

// Another process that loads this add-on (a launcher, a second game) must not disturb the one
// that is streaming, so the slot only changes hands once its owner has gone quiet.
bool claim_producer_slot() noexcept {
    if (!g_state.ipc) return false;
    auto& a = g_state.ipc.get()->addon;
    const uint32_t self = GetCurrentProcessId();
    uint32_t owner = a.producer_pid.load(std::memory_order_acquire);
    if (owner == self) return true;
    if (owner != 0 && heartbeat_is_fresh(a.producer_heartbeat_ms.load(std::memory_order_acquire), now_ms())) {
        return false;
    }
    if (!a.producer_pid.compare_exchange_strong(owner, self, std::memory_order_acq_rel)) {
        return false;
    }
    a.producer_heartbeat_ms.store(now_ms(), std::memory_order_release);
    a.generation.store(0, std::memory_order_release);
    return true;
}

// The shared texture handles die with the engine, so the host has to stop using them first.
void retire_published_frames() noexcept {
    if (!owns_producer_slot()) return;
    auto& a = g_state.ipc.get()->addon;
    a.stereo_active.store(0, std::memory_order_release);
    a.generation.store(0, std::memory_order_release);
}

void release_producer_slot() noexcept {
    if (!owns_producer_slot()) return;
    retire_published_frames();
    auto& a = g_state.ipc.get()->addon;
    a.producer_heartbeat_ms.store(0, std::memory_order_release);
    uint32_t self = GetCurrentProcessId();
    a.producer_pid.compare_exchange_strong(self, 0, std::memory_order_acq_rel);
}

void publish_frame(
    const StereoPublishInfo& pub,
    const StereoFrameResult& res,
    const std::string& depth_status)
{
    auto& a = g_state.ipc.get()->addon;

    const bool announce =
        pub.texture_epoch != g_state.announced_texture_epoch ||
        a.generation.load(std::memory_order_acquire) != g_state.generation;
    if (announce) {
        a.generation.store(0, std::memory_order_release);
        a.magic = kIpcMagic;
        a.protocol_version = kIpcProtocolVersion;
        a.graphics_api = static_cast<uint32_t>(pub.api);
        a.adapter_luid_low = pub.adapter_luid_low;
        a.adapter_luid_high = pub.adapter_luid_high;
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            a.left_tex_handles[i] = pub.left_handles[i];
            a.right_tex_handles[i] = pub.right_handles[i];
        }
        a.fence_handle = pub.fence_handle;
        a.first_frame_index = pub.first_frame_index;
        copy_cstr(a.game_exe_name, sizeof(a.game_exe_name), g_state.game_exe_name.c_str());
        g_state.announced_texture_epoch = pub.texture_epoch;
        if (++g_state.generation == 0) {
            g_state.generation = 1;
        }
    }

    a.screen_distance_m = g_state.settings.screen_distance_m;
    a.screen_width_m = g_state.settings.screen_width_m;
    a.screen_height_offset_m = g_state.settings.screen_height_offset_m;
    a.screen_curve_radius_m = g_state.settings.screen_curve_radius_m;
    a.use_curved_screen = g_state.settings.use_curved_screen ? 1u : 0u;
    a.xr_flip_x = static_cast<int32_t>(g_state.settings.xr_flip_x);
    a.xr_flip_y = static_cast<int32_t>(g_state.settings.xr_flip_y);
    a.xr_swap_eyes = g_state.settings.xr_swap_eyes ? 1u : 0u;

    a.has_valid_depth = g_state.has_valid_depth ? 1u : 0u;
    a.addon_cpu_ms = g_state.addon_cpu_ms;
    a.game_fps = g_state.game_fps;
    copy_cstr(a.depth_status_text, sizeof(a.depth_status_text), depth_status.c_str());

    a.stereo_active.store(1u, std::memory_order_relaxed);
    a.producer_heartbeat_ms.store(now_ms(), std::memory_order_relaxed);
    a.latest_frame_index.store(res.published_frame_index, std::memory_order_release);
    if (announce) {
        a.generation.store(g_state.generation, std::memory_order_release);
    }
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

// The folder that holds ReShade.ini, which is the game's folder unless the user moved it. ReShade
// reports it as UTF-8 of any length, so it is converted and never passed to an ANSI file function.
std::filesystem::path reshade_base_dir() {
    size_t size = 0;
    reshade::get_reshade_base_path(nullptr, &size);
    std::string utf8(size, '\0');
    reshade::get_reshade_base_path(utf8.data(), &size);
    utf8.resize(size);
    return std::filesystem::path(utf8_to_wide(utf8));
}

void load_profile() {
    const std::string shown_path = wide_to_utf8(g_state.profile_path.wstring());
    const ProfileLoad profile = ProfileStore::load(g_state.profile_path, g_state.settings);
    switch (profile.status) {
        case ProfileLoad::Status::Loaded:
            reshade::log::message(reshade::log::level::info,
                ("Loaded per-game stereo profile: " + shown_path).c_str());
            break;
        case ProfileLoad::Status::NotJson:
            reshade::log::message(reshade::log::level::warning,
                (shown_path + " is not a JSON object, so the default settings are used.").c_str());
            break;
        case ProfileLoad::Status::Missing:
            break;
    }
    for (const std::string& key : profile.ignored_keys) {
        reshade::log::message(reshade::log::level::warning,
            ("DepthXR.json: \"" + key + "\" has the wrong value type and keeps its default.").c_str());
    }
}

void init_ipc_and_profile() {
    g_state.game_exe_name = get_current_exe_filename();
    g_state.game_dir = reshade_base_dir();
    g_state.profile_path = g_state.game_dir / L"DepthXR.json";
    load_profile();

    if (g_state.ipc.create_or_open(instance_object_name(kIpcSharedMemoryName).c_str())) {
        reshade::log::message(reshade::log::level::info, "Shared memory IPC ready.");
    } else {
        reshade::log::message(reshade::log::level::error, "Failed to open shared memory IPC!");
    }
}

void on_init_device(device* dev) {
    if (!dev) return;
    const auto api = dev->get_api();
    if (api != device_api::d3d11 && api != device_api::d3d12) {
        std::string msg = std::string("Ignoring non-D3D11/12 device: ") + api_to_string(api);
        reshade::log::message(reshade::log::level::info, msg.c_str());
    }
}

void on_destroy_device(device* dev) {
    if (!dev) return;
    std::lock_guard<std::mutex> lock(g_state.mutex);
    g_state.depth_tracker.on_destroy_device(dev);
    if (dev == g_state.failed_device) {
        g_state.failed_device = nullptr;
    }
    if (dev == g_state.active_device) {
        retire_published_frames();
        if (g_state.engine) {
            g_state.engine->shutdown();
            g_state.engine.reset();
        }
        g_state.active_device = nullptr;
    }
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

// The vertex count of an indirect or mesh shader draw is not known on the CPU, so each one counts
// as a small batch. ReShade reports ExecuteIndirect with a compound command signature as unknown,
// which is how GPU-driven renderers submit their scene.
constexpr uint32_t kAssumedVerticesPerOpaqueDraw = 64u;

bool on_draw_indirect(command_list* cmd_list, indirect_command type, resource, uint64_t, uint32_t draw_count, uint32_t) {
    if (type != indirect_command::dispatch && type != indirect_command::dispatch_rays) {
        g_state.depth_tracker.on_draw(cmd_list, std::max(draw_count, 1u) * kAssumedVerticesPerOpaqueDraw, 1u);
    }
    return false;
}

bool on_dispatch_mesh(command_list* cmd_list, uint32_t, uint32_t, uint32_t) {
    g_state.depth_tracker.on_draw(cmd_list, kAssumedVerticesPerOpaqueDraw, 1u);
    return false;
}

void on_command_list_reset(command_list* cmd_list) {
    g_state.depth_tracker.on_command_list_reset(cmd_list);
}

void on_bind_viewports(command_list* cmd_list, uint32_t first, uint32_t count, const viewport* viewports) {
    g_state.depth_tracker.on_bind_viewports(cmd_list, first, count, viewports);
}

bool on_clear_dsv(command_list* cmd_list, resource_view dsv, const float* depth, const uint8_t*, uint32_t, const rect*) {
    g_state.depth_tracker.on_clear_depth_stencil_view(cmd_list, dsv, depth);
    return false;
}

// ReShade creates one effect runtime per swap chain. The engine follows a single one, taken to be
// the game's 3D view: the largest back buffer on a supported device. A smaller one takes over only
// after the current one has stopped presenting.
constexpr uint32_t kForeignPresentsBeforeTakeover = 120;

bool follow_runtime(effect_runtime* runtime) {
    device* dev = runtime->get_device();
    if (!dev || dev == g_state.failed_device) return false;
    const auto api = dev->get_api();
    if (api != device_api::d3d11 && api != device_api::d3d12) return false;

    uint32_t width = 0, height = 0;
    runtime->get_screenshot_width_and_height(&width, &height);
    const uint64_t area = static_cast<uint64_t>(width) * height;

    if (runtime == g_state.active_runtime) {
        g_state.active_runtime_area = area;
        g_state.foreign_presents = 0;
        return true;
    }
    if (g_state.active_runtime != nullptr &&
        area <= g_state.active_runtime_area &&
        ++g_state.foreign_presents <= kForeignPresentsBeforeTakeover) {
        return false;
    }
    g_state.active_runtime = runtime;
    g_state.active_runtime_area = area;
    g_state.foreign_presents = 0;
    g_state.processed_in_finish_effects = false;
    return true;
}

// A key typed into the ReShade overlay (PageUp in a list, a function key bound to a ReShade action)
// must not also resize the screen or toggle stereo.
void handle_hotkeys(effect_runtime* runtime) {
    if (g_state.overlay_open) return;

    if (runtime->is_key_pressed(VK_F9)) {
        g_state.settings.enabled = !g_state.settings.enabled;
        set_toast(g_state.settings.enabled ? "DepthXR: Stereo 3D Enabled (F9)" : "DepthXR: Stereo 3D Paused (F9)", 3.0f);
    }
    if (runtime->is_key_pressed(VK_F10)) {
        static const char* kPreviewNames[] = { "Off (2D)", "Side-by-Side", "Anaglyph", "Depth Map", "Disocclusion Mask" };
        static_assert(std::size(kPreviewNames) == std::size(kDesktopPreviewChoices));
        const size_t next = (desktop_preview_choice(g_state.settings.desktop_preview_mode) + 1) % std::size(kDesktopPreviewChoices);
        g_state.settings.desktop_preview_mode = static_cast<int32_t>(kDesktopPreviewChoices[next]);
        set_toast(std::string("DepthXR: Desktop Preview -> ") + kPreviewNames[next], 2.5f);
    }
    if (runtime->is_key_pressed(VK_F11) && g_state.ipc) {
        g_state.ipc.get()->host.recenter_seq.fetch_add(1, std::memory_order_acq_rel);
        set_toast("DepthXR: Screen recentered to eye level & gaze (F11)", 3.0f);
    }
    if (runtime->is_key_pressed(VK_F12)) {
        request_reconnect_or_launch_host("DepthXR: Reconnecting PICO Space Pro 3D view (F12)...");
    }
    if (runtime->is_key_pressed(VK_PRIOR)) {
        g_state.settings.screen_width_m = limits::screen_width_m.clamp(g_state.settings.screen_width_m + 0.20f);
        char msg[96] = {};
        std::snprintf(msg, sizeof(msg), "DepthXR: Screen Width %.2f m (PageUp/PageDown)", g_state.settings.screen_width_m);
        set_toast(msg, 2.5f);
    }
    if (runtime->is_key_pressed(VK_NEXT)) {
        g_state.settings.screen_width_m = limits::screen_width_m.clamp(g_state.settings.screen_width_m - 0.20f);
        char msg[96] = {};
        std::snprintf(msg, sizeof(msg), "DepthXR: Screen Width %.2f m (PageUp/PageDown)", g_state.settings.screen_width_m);
        set_toast(msg, 2.5f);
    }
    if (runtime->is_key_down(VK_CONTROL) && runtime->is_key_pressed(VK_UP)) {
        g_state.settings.screen_height_offset_m = limits::screen_height_offset_m.clamp(g_state.settings.screen_height_offset_m + 0.08f);
        char msg[96] = {};
        std::snprintf(msg, sizeof(msg), "DepthXR: Screen Height %+.2f m (Ctrl+Up/Down)", g_state.settings.screen_height_offset_m);
        set_toast(msg, 2.5f);
    }
    if (runtime->is_key_down(VK_CONTROL) && runtime->is_key_pressed(VK_DOWN)) {
        g_state.settings.screen_height_offset_m = limits::screen_height_offset_m.clamp(g_state.settings.screen_height_offset_m - 0.08f);
        char msg[96] = {};
        std::snprintf(msg, sizeof(msg), "DepthXR: Screen Height %+.2f m (Ctrl+Up/Down)", g_state.settings.screen_height_offset_m);
        set_toast(msg, 2.5f);
    }
}

// The caller holds g_state.mutex and has checked that this is the followed runtime.
void run_stereo_frame(effect_runtime* runtime, command_list* cmd_list, bool from_present) {
    device* dev = runtime->get_device();
    if (!g_state.engine || dev != g_state.active_device) {
        if (g_state.engine) {
            retire_published_frames();
            g_state.engine->shutdown();
            g_state.engine.reset();
        }
        g_state.active_device = nullptr;

        const auto api = dev->get_api();
        auto eng = (api == device_api::d3d11)
            ? create_d3d11_stereo_engine()
            : create_d3d12_stereo_engine();
        if (!eng || !eng->initialize(dev)) {
            // Starting the engine compiles every shader, so a device that cannot run it is not
            // tried again on each frame.
            g_state.failed_device = dev;
            g_state.active_runtime = nullptr;
            reshade::log::message(reshade::log::level::error,
                "Stereo 3D stays off for this graphics device. The line above says why.");
            set_toast("DepthXR cannot run on this game's graphics device. ReShade.log has the reason.", 10.0f);
            return;
        }
        g_state.engine = std::move(eng);
        g_state.active_device = dev;
        g_state.active_api_name = api_to_string(api);
        g_state.announced_texture_epoch = 0;
    }

    handle_hotkeys(runtime);

    const auto now_tp = std::chrono::steady_clock::now();
    const float dt_ms = std::chrono::duration<float, std::milli>(now_tp - g_state.last_frame_tp).count();
    g_state.last_frame_tp = now_tp;
    if (dt_ms > 0.1f && dt_ms < 2000.0f) {
        const float inst_fps = 1000.0f / dt_ms;
        g_state.game_fps = (g_state.game_fps < 1.0f) ? inst_fps : (g_state.game_fps * 0.92f + inst_fps * 0.08f);
    }

    const resource backbuffer = runtime->get_current_back_buffer();
    uint32_t bb_w = 0, bb_h = 0;
    runtime->get_screenshot_width_and_height(&bb_w, &bb_h);
    const SelectedDepthResult depth = g_state.depth_tracker.select_best_and_reset_frame(dev, bb_w, bb_h);
    g_state.last_depth_summary = depth.summary;
    const bool depth_selected = (depth.resource.handle != 0);
    // Counted here and not taken from the published frame index, which stands still while stereo is
    // paused or the engine cannot publish and would repeat the periodic report on every frame.
    const uint64_t frame = g_state.frames_seen++;

    char cur_depth_sig[96] = {};
    if (depth_selected) {
        std::snprintf(cur_depth_sig, sizeof(cur_depth_sig), "%ux%u_fmt%u_rz%u_snap%u",
            depth.width, depth.height, static_cast<unsigned>(depth.format),
            depth.detected_reversed_z ? 1u : 0u, depth.from_clear_snapshot ? 1u : 0u);
    }
    const bool depth_became_valid = (depth_selected && !g_state.prev_depth_selected);
    const bool depth_sig_changed = (depth_selected && g_state.last_logged_depth_sig != cur_depth_sig);
    const bool rich_scene_ready = (depth_selected && !g_state.logged_rich_scene_depth && depth.draw_calls >= 50);
    g_state.prev_depth_selected = depth_selected;
    if (depth_became_valid || depth_sig_changed || rich_scene_ready ||
        (!depth_selected && (frame % 300 == 30)) ||
        frame == 60 || frame == 300)
    {
        if (depth_selected) {
            g_state.last_logged_depth_sig = cur_depth_sig;
            if (rich_scene_ready) {
                g_state.logged_rich_scene_depth = true;
            }
        }
        const auto cands = g_state.depth_tracker.get_last_frame_candidates();
        char dbg[320] = {};
        if (cands.empty()) {
            std::snprintf(dbg, sizeof(dbg), "Depth diag (frame %llu): 0 candidates seen (bb=%ux%u) | selected=%s",
                static_cast<unsigned long long>(frame), bb_w, bb_h, depth.summary.c_str());
            reshade::log::message(reshade::log::level::info, dbg);
        } else {
            std::snprintf(dbg, sizeof(dbg), "Depth diag (frame %llu): %zu cands (bb=%ux%u) | selected=%s",
                static_cast<unsigned long long>(frame), cands.size(), bb_w, bb_h, depth.summary.c_str());
            reshade::log::message(reshade::log::level::info, dbg);
            const size_t show_n = std::min<size_t>(cands.size(), 8);
            for (size_t i = 0; i < show_n; ++i) {
                const auto& c = cands[i];
                std::snprintf(dbg, sizeof(dbg),
                    "  cand[%zu]: %ux%u samples=%u fmt=%u draws=%u verts=%llu clears=%u hasClear=%u clearZ=%.3f snap=%u vp=(%.0f,%.0f,%.0f,%.0f) score=%.0f",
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
        if (owns_producer_slot()) {
            auto& a = g_state.ipc.get()->addon;
            a.stereo_active.store(0, std::memory_order_release);
            a.producer_heartbeat_ms.store(now_ms(), std::memory_order_release);
        }
        return;
    }

    float head_offset[3] = { 0.0f, 0.0f, 0.0f };
    bool headset_connected_now = false;
    if (host_is_responding()) {
        const auto& host = g_state.ipc.get()->host;
        if (host.headset_connected.load(std::memory_order_acquire) != 0) {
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

    g_state.has_valid_depth = res.used_depth;
    g_state.eye_width = pub.eye_width;
    g_state.eye_height = pub.eye_height;
    g_state.addon_cpu_ms = (g_state.addon_cpu_ms < 0.001f)
        ? res.cpu_ms : (g_state.addon_cpu_ms * 0.9f + res.cpu_ms * 0.1f);
    g_state.published_frames = res.published_frame_index;

    const bool streaming = claim_producer_slot();
    if (streaming) {
        publish_frame(pub, res, depth.summary);
    }
    if (streaming != g_state.was_streaming) {
        g_state.was_streaming = streaming;
        if (!streaming && g_state.ipc) {
            reshade::log::message(reshade::log::level::warning,
                "Another game is already streaming to the headset, so this one is not shown there.");
            set_toast("DepthXR: another game is already streaming to the headset.", 6.0f);
        }
    }

    // A host that is there but does not answer may be the last game's, on its way out. The one
    // automatic launch waits until it answers or is gone.
    if (streaming &&
        !g_state.host_auto_launch_attempted &&
        g_state.settings.auto_launch_host &&
        g_state.published_frames >= 3 &&
        (host_is_responding() || !host_process_exists()))
    {
        g_state.host_auto_launch_attempted = true;
        try_launch_host(false);
    }
}

void on_reshade_finish_effects(effect_runtime* runtime, command_list* cmd_list, resource_view rtv, resource_view) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    if (runtime != g_state.active_runtime) return;
    // The effects are not always drawn into the back buffer. ReShade renders them into a copy of a
    // multisampled back buffer and writes that back later, and another add-on may run them on a
    // target of its own. The frame is then taken at Present, when the back buffer is complete.
    if (runtime->get_device()->get_resource_from_view(rtv).handle != runtime->get_current_back_buffer().handle) return;
    g_state.processed_in_finish_effects = true;
    run_stereo_frame(runtime, cmd_list, false);
}

void on_reshade_present(effect_runtime* runtime) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    if (!follow_runtime(runtime)) return;
    if (!g_state.processed_in_finish_effects) {
        run_stereo_frame(runtime, nullptr, true);
    }
    g_state.processed_in_finish_effects = false;
}

void on_destroy_effect_runtime(effect_runtime* runtime) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    if (runtime == g_state.active_runtime) {
        g_state.active_runtime = nullptr;
        g_state.processed_in_finish_effects = false;
    }
}

bool on_open_overlay(effect_runtime*, bool open, input_source) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    g_state.overlay_open = open;
    return false;
}

void on_draw_overlay(effect_runtime*) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    AddonUiState ui{};
    ui.settings = &g_state.settings;
    ui.depth_tracker = &g_state.depth_tracker;
    ui.ipc_shm = g_state.ipc.get();
    ui.active_api_name = g_state.active_api_name;
    ui.last_depth_summary = g_state.last_depth_summary;
    ui.depth_align_status = g_state.engine ? g_state.engine->get_depth_align_status() : std::string("Initializing...");
    ui.eye_width = g_state.eye_width;
    ui.eye_height = g_state.eye_height;
    ui.addon_cpu_ms = g_state.addon_cpu_ms;
    ui.unresponsive_host_running = !host_is_responding() && host_process_exists();
    ui.game_fps = g_state.game_fps;
    ui.published_frames = g_state.published_frames;
    ui.has_valid_depth = g_state.has_valid_depth;
    ui.toast_message = current_toast();

    draw_depthxr_overlay(ui);

    if (ui.request_save_profile) {
        const std::string shown_path = wide_to_utf8(g_state.profile_path.wstring());
        if (ProfileStore::save(g_state.profile_path, g_state.settings)) {
            set_toast("Saved preset to " + shown_path, 3.5f);
        } else {
            set_toast("Could not write " + shown_path + ". The game folder may be read-only.", 6.0f);
        }
    }
    if (ui.request_reset_defaults) {
        // The host path is written by the installer and has no control in the overlay, so it stays.
        StereoSettings defaults;
        defaults.host_exe_path = std::move(g_state.settings.host_exe_path);
        g_state.settings = std::move(defaults);
        set_toast("Reset stereo settings to defaults.", 3.5f);
    }
    if (ui.request_recenter && g_state.ipc) {
        g_state.ipc.get()->host.recenter_seq.fetch_add(1, std::memory_order_acq_rel);
        set_toast("DepthXR: Screen recentered to eye level & gaze.", 3.0f);
    }
    if (ui.request_reconnect_vr) {
        request_reconnect_or_launch_host("DepthXR: Reconnecting PICO Space Pro 3D view...");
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
        msg = current_toast();
    }
    if (msg.empty()) return;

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

}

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
            reshade::register_event<reshade::addon_event::init_resource>(on_init_resource);
            reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
            reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_rtv_dsv);
            reshade::register_event<reshade::addon_event::begin_render_pass>(on_begin_render_pass);
            reshade::register_event<reshade::addon_event::draw>(on_draw);
            reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
            reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
            reshade::register_event<reshade::addon_event::dispatch_mesh>(on_dispatch_mesh);
            reshade::register_event<reshade::addon_event::reset_command_list>(on_command_list_reset);
            reshade::register_event<reshade::addon_event::destroy_command_list>(on_command_list_reset);
            reshade::register_event<reshade::addon_event::bind_viewports>(on_bind_viewports);
            reshade::register_event<reshade::addon_event::clear_depth_stencil_view>(on_clear_dsv);
            reshade::register_event<reshade::addon_event::reshade_finish_effects>(on_reshade_finish_effects);
            reshade::register_event<reshade::addon_event::reshade_present>(on_reshade_present);
            reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
            reshade::register_event<reshade::addon_event::reshade_overlay>(on_reshade_hud_overlay);
            reshade::register_event<reshade::addon_event::reshade_open_overlay>(on_open_overlay);
            reshade::register_overlay("DepthXR", on_draw_overlay);
            break;

        case DLL_PROCESS_DETACH:
            // lpvReserved is null only for an explicit FreeLibrary. When the process terminates,
            // other threads and the GPU DLLs may already be gone, so taking locks or releasing COM
            // objects here can deadlock or abort (0xc0000409).
            if (lpvReserved == nullptr) {
                reshade::unregister_overlay("DepthXR", on_draw_overlay);
                reshade::unregister_event<reshade::addon_event::reshade_overlay>(on_reshade_hud_overlay);
                reshade::unregister_event<reshade::addon_event::reshade_open_overlay>(on_open_overlay);
                reshade::unregister_event<reshade::addon_event::init_device>(on_init_device);
                reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
                reshade::unregister_event<reshade::addon_event::init_resource>(on_init_resource);
                reshade::unregister_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
                reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_rtv_dsv);
                reshade::unregister_event<reshade::addon_event::begin_render_pass>(on_begin_render_pass);
                reshade::unregister_event<reshade::addon_event::draw>(on_draw);
                reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
                reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
                reshade::unregister_event<reshade::addon_event::dispatch_mesh>(on_dispatch_mesh);
                reshade::unregister_event<reshade::addon_event::reset_command_list>(on_command_list_reset);
                reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_command_list_reset);
                reshade::unregister_event<reshade::addon_event::bind_viewports>(on_bind_viewports);
                reshade::unregister_event<reshade::addon_event::clear_depth_stencil_view>(on_clear_dsv);
                reshade::unregister_event<reshade::addon_event::reshade_finish_effects>(on_reshade_finish_effects);
                reshade::unregister_event<reshade::addon_event::reshade_present>(on_reshade_present);
                reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
                {
                    std::lock_guard<std::mutex> lock(g_state.mutex);
                    if (g_state.engine) {
                        g_state.engine->shutdown();
                        g_state.engine.reset();
                    }
                    release_producer_slot();
                    g_state.ipc.close();
                }
                reshade::unregister_addon(hModule);
                delete &g_state;
            } else {
                release_producer_slot();
            }
            break;
    }
    return TRUE;
}
