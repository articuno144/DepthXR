#include "ipc_consumer.hpp"
#include "backends/desktop_preview_backend.hpp"
#include "backends/pico_space_pro_openxr.hpp"

#include <depthxr/headset_backend.hpp>
#include <depthxr/headset_profile.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <conio.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kExitOk = 0;
constexpr int kExitProbeNotReady = 1;
constexpr int kExitUsage = 2;
constexpr int kExitIpcFailed = 3;
constexpr int kExitTimeout = 4;
constexpr int kExitWrongRuntime = 5;

std::atomic<bool> g_running{ true };
std::atomic<bool> g_shutdown_done{ false };

// This handler runs before the CRT's own, which is the one that would raise SIGINT, and returning
// TRUE stops the chain there, so every console event arrives here and none of them as a signal.
// Windows kills the process once this returns, so it waits for the main loop to release the
// headset first.
BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_running.store(false, std::memory_order_release);
        for (int i = 0; i < 400 && !g_shutdown_done.load(std::memory_order_acquire); ++i) {
            Sleep(10);
        }
        return TRUE;
    default:
        return FALSE;
    }
}

// Registering Ctrl+Alt+V on an AltGr layout that types a character with it would swallow that
// character system wide, Word's Paste Special included.
bool ctrl_alt_types_a_character(UINT vk) {
    const HKL layout = GetKeyboardLayout(0);
    BYTE key_state[256] = {};
    key_state[VK_CONTROL] = 0x80;
    key_state[VK_LCONTROL] = 0x80;
    key_state[VK_MENU] = 0x80;
    key_state[VK_RMENU] = 0x80;
    wchar_t produced[8] = {};
    const int n = ToUnicodeEx(vk, MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC, layout),
        key_state, produced, static_cast<int>(std::size(produced)), 0, layout);
    return n != 0;
}

void disable_console_quick_edit() {
    HANDLE h_in = GetStdHandle(STD_INPUT_HANDLE);
    if (h_in && h_in != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(h_in, &mode)) {
            mode &= ~ENABLE_QUICK_EDIT_MODE;
            mode |= ENABLE_EXTENDED_FLAGS;
            SetConsoleMode(h_in, mode);
        }
    }
}

void register_host_exe_path_in_registry() {
    wchar_t exe_path[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe_path, static_cast<DWORD>(std::size(exe_path)));
    if (n == 0 || n >= std::size(exe_path)) return;
    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\DepthXR", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hkey, nullptr) == ERROR_SUCCESS) {
        const DWORD bytes = static_cast<DWORD>((n + 1) * sizeof(wchar_t));
        RegSetValueExW(hkey, L"HostPath", 0, REG_SZ, reinterpret_cast<const BYTE*>(exe_path), bytes);
        RegCloseKey(hkey);
    }
}

void auto_configure_pico_openxr_runtime() {
    if (!depthxr::read_active_openxr_runtime_json().empty()) {
        return;
    }

    const char* candidates[] = {
        "C:\\Program Files\\PICO Streaming Service\\openxr_runtime_pc\\PicoStreamingXRRuntime\\picostreaming-openxr.json",
        "C:\\Program Files\\PICO Connect\\openxr_runtime_pc\\PicoStreamingXRRuntime\\picostreaming-openxr.json",
    };
    for (const char* path : candidates) {
        const DWORD attrs = GetFileAttributesA(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            if (depthxr::host_process_is_elevated()) {
                std::printf("[DepthXRHost] Found the PICO OpenXR runtime at %s, but this host runs elevated and the OpenXR loader ignores XR_RUNTIME_JSON above medium integrity.\n", path);
                std::printf("[DepthXRHost] Run tools\\Switch_OpenXR_to_PICO.bat once to make PICO the system OpenXR runtime, or start the host without administrator rights.\n");
                return;
            }
            SetEnvironmentVariableA("XR_RUNTIME_JSON", path);
            std::printf("[DepthXRHost] Auto-selected PICO OpenXR runtime: %s\n", path);
            return;
        }
    }
}

void register_builtin_backends() {
    auto& reg = depthxr::HeadsetBackendRegistry::instance();
    reg.register_backend("pico_space_pro", []() {
        return std::make_unique<depthxr::PicoSpaceProOpenXRBackend>();
    });
    reg.register_backend("desktop_diagnostic", []() {
        return std::make_unique<depthxr::DesktopPreviewBackend>();
    });
}

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) return std::wstring();
    const int len = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), len);
    return out;
}

void load_external_plugin(const std::string& dll_path) {
    // A bare file name would send LoadLibrary hunting through the system directories and PATH, so
    // the name is resolved against the working directory first and the module is loaded by full
    // path. LOAD_WITH_ALTERED_SEARCH_PATH then resolves the plugin's own dependencies next to it
    // instead of next to the host.
    const std::wstring wide_path = utf8_to_wide(dll_path);
    wchar_t full_path[MAX_PATH] = {};
    const DWORD full_len = GetFullPathNameW(wide_path.c_str(), MAX_PATH, full_path, nullptr);
    if (full_len == 0 || full_len >= MAX_PATH) {
        std::fprintf(stderr, "[DepthXRHost] Cannot resolve the path of backend plugin '%s' (err=%lu)\n",
            dll_path.c_str(), GetLastError());
        return;
    }

    HMODULE mod = LoadLibraryExW(full_path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod) {
        std::fprintf(stderr, "[DepthXRHost] Failed to load external backend plugin: %s (err=%lu)\n",
            dll_path.c_str(), GetLastError());
        return;
    }
    auto fn = reinterpret_cast<depthxr::RegisterExternalBackendsFn>(
        GetProcAddress(mod, "depthxr_register_backends_v1"));
    if (!fn) {
        std::fprintf(stderr, "[DepthXRHost] Plugin %s missing exported symbol depthxr_register_backends_v1\n",
            dll_path.c_str());
        FreeLibrary(mod);
        return;
    }

    auto& registry = depthxr::HeadsetBackendRegistry::instance();
    const size_t before = registry.list_ids().size();
    fn(&registry, depthxr::kHeadsetPluginApiVersion);
    const size_t after = registry.list_ids().size();
    if (after <= before) {
        // The module stays loaded. It may have replaced the factory of an id that was already
        // there, and unloading it would leave that factory pointing into freed code.
        std::fprintf(stderr, "[DepthXRHost] Plugin %s registered no new backend, probably because it wants a plugin API other than v%u.\n",
            dll_path.c_str(), depthxr::kHeadsetPluginApiVersion);
        return;
    }
    std::printf("[DepthXRHost] Loaded external headset plugin: %s (%zu backend(s))\n",
        dll_path.c_str(), after - before);
}

void print_usage() {
    std::printf(
        "DepthXRHost v" DEPTHXR_VERSION " - Zero-Copy Stereo 3D OpenXR Bridge Host\n"
        "Usage: DepthXRHost.exe [options]\n\n"
        "Options:\n"
        "  --backend <id>           Headset backend ID (default: pico_space_pro)\n"
        "  --list-backends          List all registered headset backends and exit\n"
        "  --probe                  Probe runtime availability for selected backend and exit\n"
        "  --profile <json>         Optional custom HeadsetProfile JSON file\n"
        "  --plugin <dll>           Load an external third-party IHeadsetBackend DLL\n"
        "  --flat-screen            Use flat OpenXR Quad Layer (default; safest on SteamVR & PICO)\n"
        "  --curved-screen          Always use the curved OpenXR Cylinder Layer when the runtime has it\n"
        "  --floating-window        Floating spatial 3D window mode (default: flat Quad + overlay/passthrough probe)\n"
        "  --overlay                Alias for --floating-window\n"
        "  --flip-x                 Force horizontal flip (mirror fix) on OpenXR swapchain copy\n"
        "  --no-flip-x              Disable horizontal flip\n"
        "  --flip-y                 Force vertical flip on OpenXR swapchain copy\n"
        "  --no-flip-y              Disable automatic vertical flip\n"
        "  --swap-eyes              Swap Left and Right eyes\n"
        "  --width <m>              Override virtual screen width in meters (0.8..6.0)\n"
        "  --height-offset <m>      Vertical height offset from eye level in meters (-1.5..1.5)\n"
        "  --auto-exit              Automatically release VR and exit when the game closes (used by addon auto-launch)\n"
        "  --minimized              Start console window minimized without stealing focus from the game\n"
        "  --eager-session          Acquire OpenXR immediately on startup instead of on-demand when a game starts\n"
        "  --no-pose-feedback       Disable head micro-parallax pose feedback to the game add-on\n"
        "  --no-register            Leave HKCU\\Software\\DepthXR\\HostPath and the global hotkey alone (for tests)\n"
        "  --expect-runtime <text>  Start only if the OpenXR runtime manifest in use has <text> in its path (for tests)\n"
        "  --dump-dir <dir>         Optional directory for diagnostic frame dumps\n"
        "  --exit-after-frames <N>        Submit N frames to the runtime and exit cleanly (add --eager-session to run without a game)\n"
        "  --exit-after-depth-frames <N>  Submit N game frames with an active 3D depth buffer and exit cleanly\n"
        "  --timeout-sec <S>              Exit with code 4 after S seconds, whatever the host is doing (0 = never)\n"
        "  --help                   Show this help message\n"
        "\n"
        "Exit codes: 0 success, 1 --probe found no runtime, 2 bad command line,\n"
        "            3 shared memory IPC unavailable, 4 --timeout-sec elapsed,\n"
        "            5 --expect-runtime names another runtime.\n"
    );
}

void report_bad_argument(const std::string& arg, const char* why) {
    std::fprintf(stderr, "[DepthXRHost] %s: %s\n", why, arg.c_str());
    std::fflush(stderr);
    print_usage();
}

}

int main(int argc, char** argv) {
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    disable_console_quick_edit();
    auto_configure_pico_openxr_runtime();
    register_builtin_backends();

    std::string backend_id = "pico_space_pro";
    bool list_backends = false;
    bool probe_only = false;
    bool auto_exit = false;
    bool start_minimized = false;
    bool eager_session = false;
    bool no_register = false;
    std::string expected_runtime;
    std::vector<std::string> plugin_paths;
    depthxr::BackendInitConfig init_cfg;
    std::string profile_json_path;
    uint64_t exit_after_frames = 0;
    uint64_t exit_after_depth_frames = 0;
    double timeout_sec = 0.0;
    float cli_width_override = 0.0f;
    float cli_height_offset_m = 0.0f;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const char* value = nullptr;

        auto take_value = [&]() {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                report_bad_argument(arg, "Missing value for option");
                return false;
            }
            value = argv[++i];
            return true;
        };
        auto take_number = [&](float lo, float hi, float& out) {
            if (!take_value()) return false;
            char* end = nullptr;
            const double v = std::strtod(value, &end);
            if (end == value || *end != '\0' || !std::isfinite(v)) {
                report_bad_argument(arg + " " + value, "Invalid value for option");
                return false;
            }
            const double clamped = std::clamp(v, static_cast<double>(lo), static_cast<double>(hi));
            if (clamped != v) {
                std::fprintf(stderr, "[DepthXRHost] %s %s is outside %.2f..%.2f, using %.2f.\n",
                    arg.c_str(), value, lo, hi, clamped);
                std::fflush(stderr);
            }
            out = static_cast<float>(clamped);
            return true;
        };
        auto take_count = [&](uint64_t& out) {
            if (!take_value()) return false;
            const std::string digits = value;
            if (digits.find_first_not_of("0123456789") != std::string::npos) {
                report_bad_argument(arg + " " + value, "Invalid value for option");
                return false;
            }
            out = std::strtoull(digits.c_str(), nullptr, 10);
            return true;
        };

        if (arg == "--help" || arg == "-h") {
            print_usage();
            return kExitOk;
        } else if (arg == "--list-backends") {
            list_backends = true;
        } else if (arg == "--probe") {
            probe_only = true;
        } else if (arg == "--backend") {
            if (!take_value()) return kExitUsage;
            backend_id = value;
        } else if (arg == "--profile") {
            if (!take_value()) return kExitUsage;
            profile_json_path = value;
        } else if (arg == "--plugin") {
            if (!take_value()) return kExitUsage;
            plugin_paths.push_back(value);
        } else if (arg == "--flat-screen") {
            init_cfg.prefer_curved_cylinder = false;
        } else if (arg == "--curved-screen") {
            init_cfg.prefer_curved_cylinder = true;
        } else if (arg == "--floating-window" || arg == "--overlay") {
            init_cfg.prefer_overlay_window = true;
            init_cfg.prefer_passthrough_blend = true;
        } else if (arg == "--flip-x") {
            init_cfg.flip_x_override = depthxr::FlipOverride::On;
        } else if (arg == "--no-flip-x") {
            init_cfg.flip_x_override = depthxr::FlipOverride::Off;
        } else if (arg == "--flip-y") {
            init_cfg.flip_y_override = depthxr::FlipOverride::On;
        } else if (arg == "--no-flip-y") {
            init_cfg.flip_y_override = depthxr::FlipOverride::Off;
        } else if (arg == "--swap-eyes") {
            init_cfg.swap_eyes = true;
        } else if (arg == "--width") {
            if (!take_number(0.8f, 6.0f, cli_width_override)) return kExitUsage;
        } else if (arg == "--height-offset") {
            if (!take_number(-1.5f, 1.5f, cli_height_offset_m)) return kExitUsage;
        } else if (arg == "--auto-exit") {
            auto_exit = true;
        } else if (arg == "--minimized") {
            start_minimized = true;
        } else if (arg == "--eager-session") {
            eager_session = true;
        } else if (arg == "--no-pose-feedback") {
            init_cfg.enable_pose_feedback = false;
        } else if (arg == "--no-register") {
            no_register = true;
        } else if (arg == "--expect-runtime") {
            if (!take_value()) return kExitUsage;
            expected_runtime = value;
        } else if (arg == "--dump-dir") {
            if (!take_value()) return kExitUsage;
            init_cfg.dump_dir = value;
        } else if (arg == "--exit-after-frames") {
            if (!take_count(exit_after_frames)) return kExitUsage;
        } else if (arg == "--exit-after-depth-frames") {
            if (!take_count(exit_after_depth_frames)) return kExitUsage;
        } else if (arg == "--timeout-sec") {
            float secs = 0.0f;
            if (!take_number(0.0f, 86400.0f, secs)) return kExitUsage;
            timeout_sec = secs;
        } else {
            report_bad_argument(arg, "Unknown option");
            return kExitUsage;
        }
    }

    // A test must never reach a real headset, whatever became of its environment.
    if (!expected_runtime.empty()) {
        const std::string active = depthxr::read_active_openxr_runtime_json();
        if (active.find(expected_runtime) == std::string::npos) {
            const bool env_ignored = depthxr::host_process_is_elevated() &&
                GetEnvironmentVariableA("XR_RUNTIME_JSON", nullptr, 0) > 0;
            std::fprintf(stderr, "[DepthXRHost] --expect-runtime %s: the OpenXR runtime in use is %s%s. Not starting.\n",
                expected_runtime.c_str(),
                active.empty() ? "none" : active.c_str(),
                env_ignored ? ", because an elevated process ignores XR_RUNTIME_JSON" : "");
            return kExitWrongRuntime;
        }
    }

    for (const auto& path : plugin_paths) {
        load_external_plugin(path);
    }

    auto& reg = depthxr::HeadsetBackendRegistry::instance();
    if (list_backends) {
        std::printf("Registered DepthXR Headset Backends:\n");
        for (const auto& id : reg.list_ids()) {
            auto b = reg.create(id);
            if (!b) continue;
            std::string probe;
            const bool ok = b->probe_runtime(probe);
            std::printf("  - %-20s | %-30s | %s (%s)\n",
                id.c_str(),
                b->display_name().c_str(),
                ok ? "READY" : "NOT READY",
                probe.c_str());
        }
        return kExitOk;
    }

    auto backend = reg.create(backend_id);
    if (!backend) {
        std::fprintf(stderr, "[DepthXRHost] Unknown backend '%s'. Run --list-backends to see available IDs.\n",
            backend_id.c_str());
        return kExitUsage;
    }

    if (!profile_json_path.empty()) {
        depthxr::HeadsetProfile loaded = backend->profile();
        std::string perr;
        if (!depthxr::load_headset_profile_from_json(profile_json_path, loaded, perr)) {
            std::fprintf(stderr, "[DepthXRHost] Cannot use --profile %s: %s\n",
                profile_json_path.c_str(), perr.c_str());
            return kExitUsage;
        }
        init_cfg.profile_override = loaded;
    }

    if (probe_only) {
        std::string details;
        const bool ok = backend->probe_runtime(details);
        std::printf("[%s] %s: %s\n", backend->display_name().c_str(), ok ? "READY" : "NOT READY", details.c_str());
        return ok ? kExitOk : kExitProbeNotReady;
    }

    // The newest build owns the add-on's auto-launch, even when an older instance still holds
    // the single-instance mutex below and this one exits at that check.
    if (!no_register) {
        register_host_exe_path_in_registry();
    }

    const std::wstring mutex_name = depthxr::instance_object_name(depthxr::kHostSingleInstanceMutexName);
    HANDLE single_instance_mtx = CreateMutexW(nullptr, FALSE, mutex_name.c_str());
    const DWORD mutex_err = GetLastError();
    // An elevated host owns a mutex a normal host may not open, which is still another instance.
    if (!single_instance_mtx && mutex_err == ERROR_ACCESS_DENIED) {
        std::printf("[DepthXRHost] Another DepthXRHost instance is already running, started elevated or by another user. Exiting cleanly.\n");
        return kExitOk;
    }
    if (single_instance_mtx && mutex_err == ERROR_ALREADY_EXISTS) {
        std::printf("[DepthXRHost] Another DepthXRHost instance is already running. Exiting cleanly.\n");
        CloseHandle(single_instance_mtx);
        return kExitOk;
    }
    depthxr::UniqueHandle single_instance_guard(single_instance_mtx);

    if (SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS) == 0) {
        std::fprintf(stderr, "[DepthXRHost] SetPriorityClass(HIGH_PRIORITY_CLASS) failed (err=%lu); frame pacing may stutter.\n",
            GetLastError());
    }

    constexpr int kHotkeyReconnectId = 1;
    bool global_hotkey_ok = false;
    if (!no_register) {
        if (ctrl_alt_types_a_character('V')) {
            std::printf("[DepthXRHost] Ctrl+Alt+V types a character on the active keyboard layout, so the global Return-to-3D hotkey is off. Use [C] here or F12 in the game.\n");
        } else {
            global_hotkey_ok = (RegisterHotKey(nullptr, kHotkeyReconnectId,
                MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'V') != FALSE);
        }
    }

    if (start_minimized) {
        if (HWND cw = GetConsoleWindow()) {
            ShowWindow(cw, SW_SHOWMINNOACTIVE);
        }
    }

    std::printf("=================================================================\n");
    std::printf("  DepthXRHost v" DEPTHXR_VERSION "  |  Backend: %s\n", backend->display_name().c_str());
    const depthxr::HeadsetProfile& banner_profile =
        init_cfg.profile_override.has_value() ? *init_cfg.profile_override : backend->profile();
    std::printf("  Target Profile: %s (%ux%u per eye @ %.0f Hz)\n",
        banner_profile.display_name.c_str(),
        banner_profile.caps.per_eye_width,
        banner_profile.caps.per_eye_height,
        banner_profile.caps.preferred_refresh_hz);
    std::printf("  Mode: %s | %s\n",
        eager_session ? "Eager OpenXR" : "On-Demand (headset stays free until game starts)",
        auto_exit ? "Auto-Exit on game close" : "Persistent Standby");
    std::printf("  Live Keys: [+/-] Resize | [W/S] Height | [R] Recenter | [C] Reconnect 3D | [X/Y/E] Flip/Swap\n");
    if (global_hotkey_ok) {
        std::printf("  Global Return-to-3D Hotkey: [Ctrl+Alt+V] (works from PICO Connect Desktop) | In-Game: [F12]\n");
    }
    std::printf("  Press Ctrl+C to exit.\n");
    std::printf("=================================================================\n");
    std::fflush(stdout);

    depthxr::IpcConsumer consumer;
    if (!consumer.initialize()) {
        std::fprintf(stderr, "[DepthXRHost] Failed to initialize Shared Memory IPC.\n");
        return kExitIpcFailed;
    }

    int exit_code = kExitOk;
    bool backend_initialized = false;
    bool ever_saw_game = false;
    bool logged_live_banner = false;
    // Set when the player left 3D from inside the headset. The host then stays out until it is
    // asked back or another game starts.
    bool waiting_for_return_request = false;
    uint32_t last_game_pid = 0;
    const std::string return_hint = std::string("Left 3D from the headset. Press F12 in the game") +
        (global_hotkey_ok ? " or Ctrl+Alt+V" : "") + " to return.";
    const std::string standby_hint = "Standby - launch any DepthXR game to enter 3D automatically";
    // The one of the two that was published last, empty while a game streams.
    std::string standby_text;
    // Sessions in a row that failed before they showed what there was to show.
    int failed_attempts = 0;
    std::optional<std::chrono::steady_clock::time_point> last_failure_tp;
    uint64_t submitted_xr_frames = 0;
    uint64_t submitted_frames = 0;
    uint64_t submitted_depth_frames = 0;
    uint64_t last_seen_frame_idx = 0;
    auto start_tp = std::chrono::steady_clock::now();
    auto last_log_tp = start_tp;
    auto last_frame_tp = start_tp;

    float live_width_delta_m = 0.0f;
    float live_height_delta_m = 0.0f;
    depthxr::FlipOverride live_flip_x = depthxr::FlipOverride::Auto;
    depthxr::FlipOverride live_flip_y = depthxr::FlipOverride::Auto;
    bool live_swap_eyes_toggle = false;
    bool effective_flip_x = (init_cfg.flip_x_override == depthxr::FlipOverride::On);
    bool effective_flip_y = (init_cfg.flip_y_override == depthxr::FlipOverride::On);

    while (g_running.load(std::memory_order_acquire)) {
        bool local_reconnect_req = false;

        MSG wm{};
        while (PeekMessageW(&wm, nullptr, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {
            if (wm.wParam == static_cast<WPARAM>(kHotkeyReconnectId)) {
                local_reconnect_req = true;
            }
        }

        while (_kbhit()) {
            const int ch = _getch();
            if (ch == 0x00 || ch == 0xE0) {
                // Function, arrow and editing keys arrive as this prefix plus a scan code.
                if (_kbhit()) _getch();
                continue;
            }
            if (ch == '+' || ch == '=') {
                live_width_delta_m = std::clamp(live_width_delta_m + 0.20f, -2.0f, 3.5f);
                std::printf("[DepthXRHost] Live Screen Width offset: %+.2f m\n", live_width_delta_m);
                std::fflush(stdout);
            } else if (ch == '-' || ch == '_') {
                live_width_delta_m = std::clamp(live_width_delta_m - 0.20f, -2.0f, 3.5f);
                std::printf("[DepthXRHost] Live Screen Width offset: %+.2f m\n", live_width_delta_m);
                std::fflush(stdout);
            } else if (ch == 'w' || ch == 'W') {
                live_height_delta_m = std::clamp(live_height_delta_m + 0.08f, -1.2f, 1.2f);
                std::printf("[DepthXRHost] Live Height offset: %+.2f m\n", live_height_delta_m);
                std::fflush(stdout);
            } else if (ch == 's' || ch == 'S') {
                live_height_delta_m = std::clamp(live_height_delta_m - 0.08f, -1.2f, 1.2f);
                std::printf("[DepthXRHost] Live Height offset: %+.2f m\n", live_height_delta_m);
                std::fflush(stdout);
            } else if (ch == 'r' || ch == 'R') {
                if (backend_initialized) {
                    backend->recenter();
                    std::printf("[DepthXRHost] Recenter requested (anchoring to current eye level & gaze).\n");
                    std::fflush(stdout);
                }
            } else if (ch == 'c' || ch == 'C') {
                local_reconnect_req = true;
            } else if (ch == 'x' || ch == 'X') {
                live_flip_x = effective_flip_x ? depthxr::FlipOverride::Off : depthxr::FlipOverride::On;
                std::printf("[DepthXRHost] Live FlipX -> %s\n", live_flip_x == depthxr::FlipOverride::On ? "ON" : "OFF");
                std::fflush(stdout);
            } else if (ch == 'y' || ch == 'Y') {
                live_flip_y = effective_flip_y ? depthxr::FlipOverride::Off : depthxr::FlipOverride::On;
                std::printf("[DepthXRHost] Live FlipY -> %s\n", live_flip_y == depthxr::FlipOverride::On ? "ON" : "OFF");
                std::fflush(stdout);
            } else if (ch == 'e' || ch == 'E') {
                live_swap_eyes_toggle = !live_swap_eyes_toggle;
                std::printf("[DepthXRHost] Live SwapEyes -> %s\n", live_swap_eyes_toggle ? "SWAPPED" : "NORMAL");
                std::fflush(stdout);
            }
        }
        const auto now_tp = std::chrono::steady_clock::now();
        if (timeout_sec > 0.0) {
            const double elapsed = std::chrono::duration<double>(now_tp - start_tp).count();
            if (elapsed >= timeout_sec) {
                std::printf("[DepthXRHost] Timeout %.1fs reached (xr=%llu, game=%llu, depth=%llu).\n",
                    timeout_sec,
                    static_cast<unsigned long long>(submitted_xr_frames),
                    static_cast<unsigned long long>(submitted_frames),
                    static_cast<unsigned long long>(submitted_depth_frames));
                exit_code = kExitTimeout;
                break;
            }
        }

        depthxr::StereoFrameInput frame{};
        depthxr::ConsumedGameInfo game{};
        bool recenter_req = false;
        bool reconnect_req = false;
        bool device_changed = false;
        const bool has_frame = consumer.poll_frame(frame, game, recenter_req, reconnect_req, device_changed);
        if (local_reconnect_req) reconnect_req = true;

        // Instant Return-to-3D / Reconnect VR (F12 in-game, Ctrl+Alt+V global, or Host [C] key):
        // PICO Connect's native OpenXR runtime stops streaming when the user exits to Desktop;
        // tearing down and creating a fresh OpenXR session immediately switches the headset back into 3D!
        if (reconnect_req) {
            std::printf("[DepthXRHost] Reconnect VR requested -> restarting OpenXR session to return to 3D view...\n");
            std::fflush(stdout);
            if (backend_initialized) {
                backend->shutdown();
                backend_initialized = false;
                logged_live_banner = false;
            }
            failed_attempts = 0;
            last_failure_tp.reset();
            waiting_for_return_request = false;
        }
        const uint32_t producer_pid = consumer.live_producer_pid();
        const bool producer_alive = (producer_pid != 0);
        if (producer_alive && producer_pid != last_game_pid) {
            last_game_pid = producer_pid;
            waiting_for_return_request = false;
        }
        if (has_frame) {
            ever_saw_game = true;
            last_frame_tp = now_tp;
            standby_text.clear();
        }

        if (!has_frame && !eager_session) {
            if (backend_initialized) {
                const double idle_sec = std::chrono::duration<double>(now_tp - last_frame_tp).count();
                if (!producer_alive || idle_sec >= 2.0) {
                    backend->shutdown();
                    backend_initialized = false;
                    logged_live_banner = false;
                    std::printf("[DepthXRHost] %s -> released VR headset (back to PICO desktop/passthrough).\n",
                        producer_alive ? "Stereo paused" : "Game closed");
                    std::fflush(stdout);
                    // The runtime can take seconds to let go, and another game may be there by now.
                    continue;
                }
            }

            const std::string& text = (waiting_for_return_request && producer_alive) ? return_hint : standby_hint;
            if (!backend_initialized && standby_text != text) {
                standby_text = text;
                depthxr::HeadsetTelemetry standby_t{};
                standby_t.status_message = text;
                consumer.publish_host_telemetry(backend->display_name(), standby_t);
                std::printf("[DepthXRHost] %s\n", text.c_str());
                std::fflush(stdout);
            }
        }

        if (auto_exit && !has_frame && !producer_alive) {
            const double since_start = std::chrono::duration<double>(now_tp - start_tp).count();
            if (ever_saw_game || since_start >= 25.0) {
                std::printf("[DepthXRHost] Auto-exit: game ended.\n");
                std::fflush(stdout);
                break;
            }
        }

        if (!has_frame && !eager_session && !backend_initialized) {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }

        if (device_changed && backend_initialized) {
            std::printf("[DepthXRHost] GPU adapter changed -> reinitializing backend...\n");
            backend->shutdown();
            backend_initialized = false;
            logged_live_banner = false;
        }

        if (!backend_initialized && !waiting_for_return_request) {
            if (has_frame || (eager_session && consumer.ensure_default_device())) {
                const double retry_gap_sec = std::min(30.0,
                    1.5 * static_cast<double>(1 << std::clamp(failed_attempts - 1, 0, 5)));
                const bool retry_ready = !last_failure_tp.has_value() ||
                    std::chrono::duration<double>(now_tp - *last_failure_tp).count() >= retry_gap_sec;
                if (retry_ready) {
                    if (failed_attempts == 0) {
                        depthxr::HeadsetTelemetry connecting_t{};
                        connecting_t.status_message = "Connecting to " + backend->display_name() + "...";
                        consumer.publish_host_telemetry(backend->display_name(), connecting_t);
                        std::printf("[DepthXRHost] Detected game %s (%ux%u) -> connecting to %s...\n",
                            has_frame ? game.game_exe.c_str() : "(standby)",
                            frame.width, frame.height,
                            backend->display_name().c_str());
                        std::fflush(stdout);
                    }
                    std::string err;
                    if (backend->initialize(consumer.d3d11_device(), consumer.d3d11_context(), init_cfg, err)) {
                        backend_initialized = true;
                        std::printf("[DepthXRHost] Backend '%s' initialized!\n", backend->display_name().c_str());
                        std::fflush(stdout);
                    } else {
                        failed_attempts += 1;
                        last_failure_tp = std::chrono::steady_clock::now();
                        depthxr::HeadsetTelemetry t{};
                        t.connected = false;
                        t.status_message = err;
                        consumer.publish_host_telemetry(backend->display_name(), t);
                        std::printf("[DepthXRHost] Waiting for headset runtime: %s\n", err.c_str());
                        if (failed_attempts >= 3 && err.find("xrCreateInstance") != std::string::npos) {
                            std::printf("[DepthXRHost] Tip: Check PICO Connect is connected. If SteamVR froze, run tools\\Reset_VR_Runtime.bat\n");
                        }
                        std::fflush(stdout);
                    }
                }
            }
        }

        if (backend_initialized) {
            if (recenter_req) {
                backend->recenter();
                std::printf("[DepthXRHost] Recentered virtual cinema screen.\n");
                std::fflush(stdout);
            }

            if (has_frame && !logged_live_banner) {
                logged_live_banner = true;
                std::printf("[DepthXRHost] >>> 3D STREAMING LIVE! <<< Game=%s (%ux%u) | Put on PICO Space Pro!\n",
                    game.game_exe.c_str(), frame.width, frame.height);
                std::fflush(stdout);
            }

            const bool is_new_game_frame = (has_frame && frame.frame_index != last_seen_frame_idx);
            depthxr::StereoFrameInput submit_input = has_frame ? frame : depthxr::StereoFrameInput{};
            if (has_frame) {
                if (cli_width_override > 0.2f) {
                    submit_input.screen.width_m = cli_width_override;
                }
                submit_input.screen.width_m = std::clamp(submit_input.screen.width_m + live_width_delta_m, 0.8f, 6.0f);
                submit_input.screen.height_offset_m = std::clamp(submit_input.screen.height_offset_m + cli_height_offset_m + live_height_delta_m, -1.5f, 1.5f);
                if (live_flip_x != depthxr::FlipOverride::Auto) submit_input.screen.flip_x_override = live_flip_x;
                if (live_flip_y != depthxr::FlipOverride::Auto) submit_input.screen.flip_y_override = live_flip_y;
                if (live_swap_eyes_toggle) submit_input.screen.swap_eyes = !submit_input.screen.swap_eyes;
            }
            depthxr::HeadsetTelemetry telemetry{};
            if (backend->submit_stereo_frame(submit_input, telemetry)) {
                if (telemetry.session_active) {
                    effective_flip_x = telemetry.effective_flip_x;
                    effective_flip_y = telemetry.effective_flip_y;
                    submitted_xr_frames += 1;
                    if (!has_frame || telemetry.presented_game_image) failed_attempts = 0;
                }
                if (is_new_game_frame && telemetry.presented_game_image) {
                    last_seen_frame_idx = frame.frame_index;
                    submitted_frames += 1;
                    if (game.has_valid_depth) {
                        submitted_depth_frames += 1;
                    }
                }
                consumer.publish_host_telemetry(backend->display_name(), telemetry);

                if (std::chrono::duration<double>(now_tp - last_log_tp).count() >= 2.0) {
                    last_log_tp = now_tp;
                    if (has_frame) {
                        std::printf(
                            "[DepthXRHost] Game=%s (%s) | Eye=%ux%u | Depth=%s | Game=%.1f FPS (Addon %.2f ms) | XR=%.2f ms (%s) | Submitted=%llu (Depth=%llu)\n",
                            game.game_exe.c_str(),
                            game.api == depthxr::GraphicsApi::D3D12 ? "D3D12" : "D3D11",
                            frame.width, frame.height,
                            game.has_valid_depth ? game.depth_status.c_str() : "NONE",
                            game.game_fps, game.addon_cpu_ms,
                            telemetry.frame_time_ms,
                            telemetry.session_active ? "XR ACTIVE" : "XR WAIT",
                            static_cast<unsigned long long>(submitted_frames),
                            static_cast<unsigned long long>(submitted_depth_frames));
                    } else {
                        std::printf(
                            "[DepthXRHost] %s | Session=%s | Waiting for game with DepthXR.addon64...\n",
                            telemetry.runtime_name.c_str(),
                            telemetry.session_active ? "RUNNING" : "IDLE/READY");
                    }
                    std::fflush(stdout);
                }

                if ((exit_after_frames > 0 && submitted_xr_frames >= exit_after_frames) ||
                    (exit_after_depth_frames > 0 && submitted_depth_frames >= exit_after_depth_frames)) {
                    std::printf("[DepthXRHost] Reached target frames (xr=%llu, game=%llu, depth=%llu). Exiting cleanly.\n",
                        static_cast<unsigned long long>(submitted_xr_frames),
                        static_cast<unsigned long long>(submitted_frames),
                        static_cast<unsigned long long>(submitted_depth_frames));
                    break;
                }

                if (!telemetry.session_active) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            } else {
                waiting_for_return_request = telemetry.reconnect_only_on_request;
                depthxr::HeadsetTelemetry failed_t{};
                failed_t.status_message = waiting_for_return_request ? return_hint : telemetry.status_message;
                consumer.publish_host_telemetry(backend->display_name(), failed_t);
                if (waiting_for_return_request) {
                    std::printf("[DepthXRHost] %s -> headset released. Waiting for Return-to-3D (F12 in the game%s, or [C] here).\n",
                        telemetry.status_message.c_str(), global_hotkey_ok ? ", Ctrl+Alt+V" : "");
                    std::fflush(stdout);
                } else {
                    failed_attempts += 1;
                    std::fprintf(stderr, "[DepthXRHost] submit_stereo_frame failed (%s) -> resetting backend.\n",
                        telemetry.status_message.c_str());
                    std::fflush(stderr);
                }
                backend->shutdown();
                backend_initialized = false;
                logged_live_banner = false;
                last_failure_tp = std::chrono::steady_clock::now();
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    }

    if (global_hotkey_ok) {
        UnregisterHotKey(nullptr, kHotkeyReconnectId);
    }
    if (backend_initialized) {
        backend->shutdown();
    }
    consumer.shutdown();
    g_shutdown_done.store(true, std::memory_order_release);
    return exit_code;
}
