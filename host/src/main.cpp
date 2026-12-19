#include "ipc_consumer.hpp"
#include "backends/desktop_preview_backend.hpp"
#include "backends/pico_space_pro_openxr.hpp"

#include <depthxr/headset_backend.hpp>
#include <depthxr/win_sync.hpp>

#include <atomic>
#include <chrono>
#include <conio.h>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_running{ true };

void signal_handler(int) {
    g_running.store(false, std::memory_order_release);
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
    char env_buf[MAX_PATH] = {};
    if (GetEnvironmentVariableA("XR_RUNTIME_JSON", env_buf, MAX_PATH) > 0) {
        return; // Respect explicit user override
    }
    HKEY hkey = nullptr;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Khronos\\OpenXR\\1", 0, KEY_READ, &hkey) == ERROR_SUCCESS) {
        char val[MAX_PATH] = {};
        DWORD size = sizeof(val);
        DWORD type = 0;
        const bool has_reg = (RegQueryValueExA(hkey, "ActiveRuntime", nullptr, &type, reinterpret_cast<LPBYTE>(val), &size) == ERROR_SUCCESS &&
                              (type == REG_SZ || type == REG_EXPAND_SZ) && val[0] != '\0');
        RegCloseKey(hkey);
        if (has_reg) {
            return; // System OpenXR runtime is already configured
        }
    }

    const char* candidates[] = {
        "C:\\Program Files\\PICO Streaming Service\\openxr_runtime_pc\\PicoStreamingXRRuntime\\picostreaming-openxr.json",
        "C:\\Program Files\\PICO Connect\\openxr_runtime_pc\\PicoStreamingXRRuntime\\picostreaming-openxr.json",
    };
    for (const char* path : candidates) {
        const DWORD attrs = GetFileAttributesA(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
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

bool load_external_plugin(const std::string& dll_path) {
    HMODULE mod = LoadLibraryA(dll_path.c_str());
    if (!mod) {
        std::fprintf(stderr, "[DepthXRHost] Failed to load external backend plugin: %s (err=%lu)\n",
            dll_path.c_str(), GetLastError());
        return false;
    }
    auto fn = reinterpret_cast<depthxr::RegisterExternalBackendsFn>(
        GetProcAddress(mod, "depthxr_register_backends_v1"));
    if (!fn) {
        std::fprintf(stderr, "[DepthXRHost] Plugin %s missing exported symbol depthxr_register_backends_v1\n",
            dll_path.c_str());
        FreeLibrary(mod);
        return false;
    }
    fn(&depthxr::HeadsetBackendRegistry::instance(), depthxr::kHeadsetPluginApiVersion);
    std::printf("[DepthXRHost] Loaded external headset plugin: %s\n", dll_path.c_str());
    return true;
}

void print_usage() {
    std::printf(
        "DepthXRHost v1.0.0 - Zero-Copy Stereo 3D OpenXR Bridge Host\n"
        "Usage: DepthXRHost.exe [options]\n\n"
        "Options:\n"
        "  --backend <id>           Headset backend ID (default: pico_space_pro)\n"
        "  --list-backends          List all registered headset backends and exit\n"
        "  --probe                  Probe runtime availability for selected backend and exit\n"
        "  --profile <json>         Optional custom HeadsetProfile JSON file\n"
        "  --plugin <dll>           Load an external third-party IHeadsetBackend DLL\n"
        "  --flat-screen            Use flat OpenXR Quad Layer (default; safest on SteamVR & PICO)\n"
        "  --curved-screen          Enable curved OpenXR Cylinder Layer (XR_KHR_composition_layer_cylinder)\n"
        "  --floating-window        Floating spatial 3D window mode (default: flat Quad + overlay/passthrough probe)\n"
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
        "  --dump-dir <dir>         Optional directory for diagnostic frame dumps\n"
        "  --exit-after-frames <N>        Submit N frames and exit cleanly (for automated E2E tests)\n"
        "  --exit-after-depth-frames <N>  Submit N frames with active 3D depth buffer and exit cleanly\n"
        "  --timeout-sec <S>              Exit after S seconds if waiting for frames (default: 0 = unlimited)\n"
        "  --help                   Show this help message\n"
    );
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    disable_console_quick_edit();
    register_host_exe_path_in_registry();
    auto_configure_pico_openxr_runtime();
    register_builtin_backends();

    std::string backend_id = "pico_space_pro";
    bool list_backends = false;
    bool probe_only = false;
    bool auto_exit = false;
    bool start_minimized = false;
    bool eager_session = false;
    depthxr::BackendInitConfig init_cfg;
    uint64_t exit_after_frames = 0;
    uint64_t exit_after_depth_frames = 0;
    double timeout_sec = 0.0;
    float cli_width_override = 0.0f;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (arg == "--list-backends") {
            list_backends = true;
        } else if (arg == "--probe") {
            probe_only = true;
        } else if (arg == "--backend" && i + 1 < argc) {
            backend_id = argv[++i];
        } else if (arg == "--profile" && i + 1 < argc) {
            init_cfg.custom_profile_json_path = argv[++i];
        } else if (arg == "--plugin" && i + 1 < argc) {
            load_external_plugin(argv[++i]);
        } else if (arg == "--flat-screen") {
            init_cfg.prefer_curved_cylinder = false;
        } else if (arg == "--curved-screen") {
            init_cfg.prefer_curved_cylinder = true;
        } else if (arg == "--floating-window" || arg == "--overlay") {
            init_cfg.prefer_curved_cylinder = false;
            init_cfg.prefer_overlay_window = true;
            init_cfg.prefer_passthrough_blend = true;
        } else if (arg == "--flip-x") {
            init_cfg.flip_x_override = 1;
        } else if (arg == "--no-flip-x") {
            init_cfg.flip_x_override = 0;
        } else if (arg == "--flip-y") {
            init_cfg.flip_y_override = 1;
        } else if (arg == "--no-flip-y") {
            init_cfg.flip_y_override = 0;
        } else if (arg == "--swap-eyes") {
            init_cfg.swap_eyes = true;
        } else if (arg == "--width" && i + 1 < argc) {
            cli_width_override = static_cast<float>(std::strtod(argv[++i], nullptr));
        } else if (arg == "--height-offset" && i + 1 < argc) {
            init_cfg.height_offset_m = static_cast<float>(std::strtod(argv[++i], nullptr));
        } else if (arg == "--auto-exit") {
            auto_exit = true;
        } else if (arg == "--minimized") {
            start_minimized = true;
        } else if (arg == "--eager-session") {
            eager_session = true;
        } else if (arg == "--no-pose-feedback") {
            init_cfg.enable_pose_feedback = false;
        } else if (arg == "--dump-dir" && i + 1 < argc) {
            init_cfg.dump_dir = argv[++i];
        } else if (arg == "--exit-after-frames" && i + 1 < argc) {
            exit_after_frames = std::strtoull(argv[++i], nullptr, 10);
        } else if (arg == "--exit-after-depth-frames" && i + 1 < argc) {
            exit_after_depth_frames = std::strtoull(argv[++i], nullptr, 10);
        } else if (arg == "--timeout-sec" && i + 1 < argc) {
            timeout_sec = std::strtod(argv[++i], nullptr);
        }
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
        return 0;
    }

    auto backend = reg.create(backend_id);
    if (!backend) {
        std::fprintf(stderr, "[DepthXRHost] Unknown backend '%s'. Run --list-backends to see available IDs.\n",
            backend_id.c_str());
        return 2;
    }

    if (probe_only) {
        std::string details;
        const bool ok = backend->probe_runtime(details);
        std::printf("[%s] %s: %s\n", backend->display_name().c_str(), ok ? "READY" : "NOT READY", details.c_str());
        return ok ? 0 : 1;
    }

    // Single-instance guard so auto-launch and manual launches never fight over OpenXR
    HANDLE single_instance_mtx = CreateMutexW(nullptr, FALSE, L"Local\\DepthXR_Host_SingleInstance_v1");
    if (single_instance_mtx && GetLastError() == ERROR_ALREADY_EXISTS) {
        std::printf("[DepthXRHost] Another DepthXRHost instance is already running. Exiting cleanly.\n");
        CloseHandle(single_instance_mtx);
        return 0;
    }
    depthxr::UniqueHandle single_instance_guard(single_instance_mtx);

    // Elevate host CPU scheduling priority so OpenXR xrWaitFrame/xrEndFrame never misses VR vsync
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    // Register global hotkey Ctrl+Alt+V so the user can jump straight back into DepthXR 3D view
    // from PICO Connect Desktop without even focusing the game or console window!
    constexpr int kHotkeyReconnectId = 1;
    const bool global_hotkey_ok = (RegisterHotKey(nullptr, kHotkeyReconnectId, MOD_CONTROL | MOD_ALT, 'V') != FALSE);

    if (start_minimized) {
        if (HWND cw = GetConsoleWindow()) {
            ShowWindow(cw, SW_SHOWMINNOACTIVE);
        }
    }

    std::printf("=================================================================\n");
    std::printf("  DepthXRHost v1.0.2  |  Backend: %s\n", backend->display_name().c_str());
    std::printf("  Target Profile: %s (%ux%u per eye @ %.0f Hz)\n",
        backend->profile().display_name.c_str(),
        backend->profile().caps.per_eye_width,
        backend->profile().caps.per_eye_height,
        backend->profile().caps.preferred_refresh_hz);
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
        return 3;
    }

    bool backend_initialized = false;
    bool ever_saw_game = false;
    bool logged_live_banner = false;
    bool logged_standby = false;
    int consecutive_init_failures = 0;
    uint64_t submitted_frames = 0;
    uint64_t submitted_depth_frames = 0;
    uint64_t last_seen_frame_idx = 0;
    auto start_tp = std::chrono::steady_clock::now();
    auto last_log_tp = start_tp;
    auto last_retry_tp = start_tp - std::chrono::seconds(10);
    auto last_frame_tp = start_tp;
    auto last_standby_hb_tp = start_tp - std::chrono::seconds(1);

    // Live interactive console overrides (instant next-frame adjustment without restarting)
    float live_width_delta_m = 0.0f;
    float live_height_delta_m = 0.0f;
    int32_t live_flip_x = -1; // -1 = follow addon/CLI
    int32_t live_flip_y = -1;
    bool live_swap_eyes_toggle = false;

    while (g_running.load(std::memory_order_acquire)) {
        bool local_reconnect_req = false;

        // Poll global Return-to-3D hotkey (Ctrl+Alt+V)
        MSG wm{};
        while (PeekMessageW(&wm, nullptr, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {
            if (wm.wParam == static_cast<WPARAM>(kHotkeyReconnectId)) {
                local_reconnect_req = true;
            }
        }

        // Non-blocking console hotkeys when interactive
        while (_kbhit()) {
            const int ch = _getch();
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
                if (live_flip_x < 0) {
                    live_flip_x = (init_cfg.flip_x_override == 0) ? 1 : 0;
                } else {
                    live_flip_x = (live_flip_x == 1) ? 0 : 1;
                }
                std::printf("[DepthXRHost] Live FlipX -> %s\n", live_flip_x ? "ON" : "OFF");
                std::fflush(stdout);
            } else if (ch == 'y' || ch == 'Y') {
                if (live_flip_y < 0) {
                    live_flip_y = (init_cfg.flip_y_override == 0) ? 1 : 0;
                } else {
                    live_flip_y = (live_flip_y == 1) ? 0 : 1;
                }
                std::printf("[DepthXRHost] Live FlipY -> %s\n", live_flip_y ? "ON" : "OFF");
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
                std::printf("[DepthXRHost] Timeout %.1fs reached (submitted %llu frames).\n",
                    timeout_sec, static_cast<unsigned long long>(submitted_frames));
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
            last_retry_tp = now_tp - std::chrono::seconds(10); // reconnect immediately without waiting 1.5s
            consecutive_init_failures = 0;
        }
        const bool producer_alive = has_frame || consumer.is_producer_alive();
        if (has_frame) {
            ever_saw_game = true;
            last_frame_tp = now_tp;
            logged_standby = false;
        }

        // On-demand OpenXR session lifecycle: never hijack headset with a black screen when no game is active!
        if (!has_frame && !eager_session) {
            if (backend_initialized) {
                const double idle_sec = std::chrono::duration<double>(now_tp - last_frame_tp).count();
                if (!producer_alive || idle_sec >= 2.0) {
                    backend->shutdown();
                    backend_initialized = false;
                    logged_live_banner = false;
                    depthxr::HeadsetTelemetry idle_t{};
                    idle_t.connected = false;
                    idle_t.status_message = "Standby - headset free";
                    consumer.publish_host_telemetry(backend->display_name(), idle_t, submitted_frames);
                    std::printf("[DepthXRHost] %s -> released VR headset (back to PICO desktop/passthrough).\n",
                        producer_alive ? "Stereo paused" : "Game closed");
                    std::fflush(stdout);
                    if (auto_exit && !producer_alive) {
                        std::printf("[DepthXRHost] Auto-exiting cleanly.\n");
                        std::fflush(stdout);
                        break;
                    }
                }
            }

            if (!backend_initialized) {
                if (std::chrono::duration<double>(now_tp - last_standby_hb_tp).count() >= 0.25) {
                    last_standby_hb_tp = now_tp;
                    depthxr::HeadsetTelemetry standby_t{};
                    standby_t.connected = false;
                    standby_t.status_message = "Standby - launch any DepthXR game to enter 3D automatically";
                    consumer.publish_host_telemetry(backend->display_name(), standby_t, submitted_frames);
                }
                if (!logged_standby) {
                    logged_standby = true;
                    std::printf("[DepthXRHost] Standby (headset free, no black screen). Waiting for a DepthXR game...\n");
                    std::fflush(stdout);
                }
                if (auto_exit) {
                    const double since_start = std::chrono::duration<double>(now_tp - start_tp).count();
                    if ((ever_saw_game && !producer_alive) || (!ever_saw_game && !producer_alive && since_start >= 25.0)) {
                        std::printf("[DepthXRHost] Auto-exit: game ended.\n");
                        std::fflush(stdout);
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                continue;
            }
        }

        if (device_changed && backend_initialized) {
            std::printf("[DepthXRHost] GPU adapter changed -> reinitializing backend...\n");
            backend->shutdown();
            backend_initialized = false;
            logged_live_banner = false;
        }

        if (!backend_initialized) {
            // Initialize backend once we have a D3D11 device on the exact GPU LUID of the game!
            if (has_frame || (eager_session && consumer.ensure_default_device())) {
                const double since_retry = std::chrono::duration<double>(now_tp - last_retry_tp).count();
                if (since_retry >= 1.5) {
                    last_retry_tp = now_tp;
                    if (consecutive_init_failures == 0) {
                        std::printf("[DepthXRHost] Detected game %s (%ux%u) -> connecting to %s...\n",
                            has_frame ? game.game_exe.c_str() : "(standby)",
                            frame.width, frame.height,
                            backend->display_name().c_str());
                        std::fflush(stdout);
                    }
                    std::string err;
                    if (backend->initialize(consumer.d3d11_device(), consumer.d3d11_context(), init_cfg, err)) {
                        backend_initialized = true;
                        consecutive_init_failures = 0;
                        std::printf("[DepthXRHost] Backend '%s' initialized!\n", backend->display_name().c_str());
                        std::fflush(stdout);
                    } else {
                        consecutive_init_failures += 1;
                        depthxr::HeadsetTelemetry t{};
                        t.connected = false;
                        t.status_message = err;
                        consumer.publish_host_telemetry(backend->display_name(), t, submitted_frames);
                        if (consecutive_init_failures == 1 || std::chrono::duration<double>(now_tp - last_log_tp).count() >= 4.0) {
                            last_log_tp = now_tp;
                            std::printf("[DepthXRHost] Waiting for headset runtime: %s\n", err.c_str());
                            if (consecutive_init_failures >= 3 && err.find("xrCreateInstance") != std::string::npos) {
                                std::printf("[DepthXRHost] Tip: Check PICO Connect is connected. If SteamVR froze, run tools\\Reset_VR_Runtime.bat\n");
                            }
                            std::fflush(stdout);
                        }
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
                submit_input.screen.height_offset_m = std::clamp(submit_input.screen.height_offset_m + live_height_delta_m, -1.5f, 1.5f);
                if (live_flip_x >= 0) submit_input.screen.flip_x_override = live_flip_x;
                if (live_flip_y >= 0) submit_input.screen.flip_y_override = live_flip_y;
                if (live_swap_eyes_toggle) submit_input.screen.swap_eyes = !submit_input.screen.swap_eyes;
            }
            depthxr::HeadsetTelemetry telemetry{};
            if (backend->submit_stereo_frame(submit_input, telemetry)) {
                if (is_new_game_frame && telemetry.session_active) {
                    last_seen_frame_idx = frame.frame_index;
                    submitted_frames += 1;
                    if (game.has_valid_depth) {
                        submitted_depth_frames += 1;
                    }
                }
                consumer.publish_host_telemetry(backend->display_name(), telemetry, submitted_frames);

                if (std::chrono::duration<double>(now_tp - last_log_tp).count() >= 2.0) {
                    last_log_tp = now_tp;
                    if (has_frame) {
                        std::printf(
                            "[DepthXRHost] Game=%s (%s) | Eye=%ux%u | Depth=%s | Game=%.1f FPS (Addon %.2f ms) | XR=%.2f ms (%s) | Submitted=%llu (Depth=%llu)\n",
                            game.game_exe.c_str(),
                            game.api == depthxr::GraphicsApi::D3D12 ? "D3D12" : "D3D11",
                            frame.width, frame.height,
                            game.has_valid_depth ? game.depth_status.c_str() : "NONE",
                            game.game_fps, game.addon_gpu_ms,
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

                if ((exit_after_frames > 0 && submitted_frames >= exit_after_frames) ||
                    (exit_after_depth_frames > 0 && submitted_depth_frames >= exit_after_depth_frames)) {
                    std::printf("[DepthXRHost] Reached target frames (total=%llu, depth=%llu). Exiting cleanly.\n",
                        static_cast<unsigned long long>(submitted_frames),
                        static_cast<unsigned long long>(submitted_depth_frames));
                    break;
                }

                if (!telemetry.session_active) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            } else {
                std::fprintf(stderr, "[DepthXRHost] submit_stereo_frame failed (%s) -> resetting backend.\n",
                    telemetry.status_message.c_str());
                backend->shutdown();
                backend_initialized = false;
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
    return 0;
}
