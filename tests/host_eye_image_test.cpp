// End-to-end check that DepthXRHost shows the eye images an add-on publishes.
//
// This program plays the add-on's part. It creates the shared eye textures and the shared fence
// the way the D3D11 stereo engine does, fills the two eyes with different solid colours, fills
// the IPC block the way the add-on does when it publishes a frame, and starts DepthXRHost.exe
// against the mock OpenXR runtime. It passes when the host exits 0 after reaching its depth
// frame target and the mock's loopback report shows stereo quad layers whose left and right
// images carry those two colours.
//
// With --headset-refused the mock turns the session down. The host can then only wait, and the
// run passes when the host waited until its --timeout-sec and its status text gives the reason.
//
// With --headset-left the mock ends the session the way a headset does when the player leaves
// 3D from inside it. The run passes when the host stays out until this program asks it back,
// the way the add-on does on F12, and then shows frames again.
//
// With --next-game the game closes and another one starts while the host, which runs with
// --auto-exit, still lets go of the headset. The run passes when the host shows that game too
// and exits by itself once it has closed as well.
//
// In every mode the host's heartbeat must never go stale while the host runs, because the
// add-on takes a silent host for a broken one and tells the player to close it.
//
// usage: depthxr_host_eye_image_test <DepthXRHost.exe> <depthxr_mock_openxr.json> <dump dir>
//                                    [--headset-refused | --headset-left | --next-game]

#include <depthxr/ipc_protocol.hpp>
#include <depthxr/stereo_params.hpp>
#include <depthxr/win_sync.hpp>

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace depthxr;

namespace {

constexpr uint32_t kEyeWidth = 640;
constexpr uint32_t kEyeHeight = 360;
constexpr uint8_t kLeftRgba[4] = { 255, 0, 0, 255 };
constexpr uint8_t kRightRgba[4] = { 0, 255, 0, 255 };
constexpr double kLeftLuma = 0.299 * 255.0;
constexpr double kRightLuma = 0.587 * 255.0;
constexpr double kLumaTolerance = 2.0;
constexpr uint64_t kDepthFrameTarget = 60;
// Covers the host's wait before its second reconnect, which is longer than kHeartbeatTimeoutMs.
constexpr uint32_t kRefusedRunSeconds = 6;
// DepthXRHost's exit code for --timeout-sec.
constexpr DWORD kHostExitTimeout = 4;
// The mock ends the session after the first number of frames, so the host reaches the second
// one only in a second session.
constexpr uint64_t kFramesBeforeLeaving = 60;
constexpr uint64_t kFramesToReach = 90;
// Twice the time after which a host that does not stay out connects again.
constexpr auto kStayOutTime = std::chrono::seconds(3);
// The next game starts this long after the last one closed, well within the time the mock takes
// to end a session.
constexpr auto kTimeBetweenGames = std::chrono::milliseconds(200);
constexpr char kSlowRuntimeMs[] = "500";

enum class Mode { ShowsImages, HeadsetRefused, HeadsetLeft, NextGame };
enum class Handover { FirstGameRuns, FirstGameClosed, NextGameStarted, HostConnects, NextGameClosed };

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    if (!ok) g_failures += 1;
}

ComPtr<IDXGIAdapter1> pick_adapter() {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return nullptr;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIFactory6> factory6;
    if (FAILED(factory.As(&factory6)) ||
        FAILED(factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)))) {
        factory->EnumAdapters1(0, &adapter);
    }
    return adapter;
}

bool create_shared_eye(ID3D11Device* device, const uint8_t rgba[4],
                       ComPtr<ID3D11Texture2D>& out_tex, UniqueHandle& out_handle) {
    std::vector<uint8_t> pixels(static_cast<size_t>(kEyeWidth) * kEyeHeight * 4);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i + 0] = rgba[0];
        pixels[i + 1] = rgba[1];
        pixels[i + 2] = rgba[2];
        pixels[i + 3] = rgba[3];
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kEyeWidth;
    td.Height = kEyeHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = pixels.data();
    init.SysMemPitch = kEyeWidth * 4;
    if (FAILED(device->CreateTexture2D(&td, &init, &out_tex))) return false;

    ComPtr<IDXGIResource1> resource;
    HANDLE shared = nullptr;
    if (FAILED(out_tex.As(&resource)) ||
        FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &shared))) {
        return false;
    }
    out_handle.reset(shared);
    return true;
}

std::wstring build_command_line(const std::string& host_exe, Mode mode) {
    std::wstring cmd = L"\"" + utf8_to_wide(host_exe) + L"\"";
    cmd += L" --backend pico_space_pro --floating-window --no-register --expect-runtime depthxr_mock_openxr";
    switch (mode) {
    case Mode::ShowsImages:
        cmd += L" --exit-after-depth-frames " + std::to_wstring(kDepthFrameTarget) + L" --timeout-sec 25";
        break;
    case Mode::HeadsetRefused:
        cmd += L" --timeout-sec " + std::to_wstring(kRefusedRunSeconds);
        break;
    case Mode::HeadsetLeft:
        cmd += L" --exit-after-frames " + std::to_wstring(kFramesToReach) + L" --timeout-sec 25";
        break;
    case Mode::NextGame:
        cmd += L" --auto-exit --timeout-sec 25";
        break;
    }
    return cmd;
}

void check_loopback_report(const std::filesystem::path& dump_dir) {
    const auto report_path = dump_dir / "openxr_loopback_report.json";
    std::ifstream report_file(report_path);
    if (!report_file.is_open()) {
        std::fprintf(stderr, "[FAIL] The mock wrote no loopback report at %s\n", report_path.string().c_str());
        g_failures += 1;
        return;
    }
    nlohmann::json report;
    report_file >> report;

    const auto captured = report.value("captured", nlohmann::json::array());
    check(!captured.empty(), "The mock runtime captured at least one submitted stereo frame");
    check(report.value("stereo_quad_frames", 0ull) > 0ull,
        "The host submitted stereo quad layers, one per eye");

    bool geometry_ok = !captured.empty();
    bool colours_ok = !captured.empty();
    for (const auto& entry : captured) {
        geometry_ok = geometry_ok &&
            entry.value("layer_type", std::string()) == "XrCompositionLayerQuad" &&
            entry.value("width", 0u) == kEyeWidth &&
            entry.value("height", 0u) == kEyeHeight;
        colours_ok = colours_ok &&
            std::fabs(entry.value("mean_luma_left", 0.0) - kLeftLuma) < kLumaTolerance &&
            std::fabs(entry.value("mean_luma_right", 0.0) - kRightLuma) < kLumaTolerance;
    }
    check(geometry_ok, "Every captured layer is a quad of the published eye size");
    check(colours_ok, "Every captured layer carries the published left and right eye image");

    if (!captured.empty()) {
        const auto& first = captured.front();
        std::printf("First capture: %s %ux%u luma left %.1f (want %.1f) right %.1f (want %.1f)\n",
            first.value("layer_type", std::string()).c_str(),
            first.value("width", 0u), first.value("height", 0u),
            first.value("mean_luma_left", 0.0), kLeftLuma,
            first.value("mean_luma_right", 0.0), kRightLuma);
    }
}

}

int main(int argc, char** argv) {
    Mode mode = Mode::ShowsImages;
    bool args_ok = (argc == 4 || argc == 5);
    if (argc == 5) {
        const std::string flag = argv[4];
        if (flag == "--headset-refused") {
            mode = Mode::HeadsetRefused;
        } else if (flag == "--headset-left") {
            mode = Mode::HeadsetLeft;
        } else if (flag == "--next-game") {
            mode = Mode::NextGame;
        } else {
            args_ok = false;
        }
    }
    if (!args_ok) {
        std::fprintf(stderr,
            "usage: %s <DepthXRHost.exe> <depthxr_mock_openxr.json> <dump dir> "
            "[--headset-refused | --headset-left | --next-game]\n",
            argv[0]);
        return 2;
    }
    const std::string host_exe = argv[1];
    const std::string manifest = argv[2];
    const std::filesystem::path dump_dir = argv[3];

    // A host that is already running would take the frames published below for a game and put
    // them on its headset, and a running game would write to the same block.
    SetEnvironmentVariableW(L"DEPTHXR_INSTANCE",
        (L"eye_image_test_" + std::to_wstring(GetCurrentProcessId())).c_str());

    std::error_code ec;
    std::filesystem::remove_all(dump_dir, ec);
    std::filesystem::create_directories(dump_dir, ec);

    ComPtr<IDXGIAdapter1> adapter = pick_adapter();
    if (!adapter) {
        std::fprintf(stderr, "[FAIL] No DXGI adapter\n");
        return 1;
    }
    DXGI_ADAPTER_DESC1 adapter_desc{};
    adapter->GetDesc1(&adapter_desc);

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &device, nullptr, &context))) {
        std::fprintf(stderr, "[FAIL] Cannot create a D3D11 device on the game's adapter\n");
        return 1;
    }

    ComPtr<ID3D11Device5> device5;
    ComPtr<ID3D11DeviceContext4> context4;
    ComPtr<ID3D11Fence> fence;
    UniqueHandle fence_handle;
    if (SUCCEEDED(device.As(&device5)) && SUCCEEDED(context.As(&context4)) &&
        SUCCEEDED(device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)))) {
        HANDLE raw = nullptr;
        if (SUCCEEDED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &raw))) {
            fence_handle.reset(raw);
        }
    }
    if (!fence_handle) {
        std::fprintf(stderr, "[FAIL] Cannot create the shared GPU fence the add-on publishes\n");
        return 1;
    }

    ComPtr<ID3D11Texture2D> left[kRingSlots];
    ComPtr<ID3D11Texture2D> right[kRingSlots];
    UniqueHandle left_handles[kRingSlots];
    UniqueHandle right_handles[kRingSlots];
    for (uint32_t i = 0; i < kRingSlots; ++i) {
        if (!create_shared_eye(device.Get(), kLeftRgba, left[i], left_handles[i]) ||
            !create_shared_eye(device.Get(), kRightRgba, right[i], right_handles[i])) {
            std::fprintf(stderr, "[FAIL] Cannot create the shared eye textures\n");
            return 1;
        }
    }

    SharedMemoryMapping<SharedMemoryBlock> shm;
    if (!shm.create_or_open(instance_object_name(kIpcSharedMemoryName).c_str())) {
        std::fprintf(stderr, "[FAIL] Cannot map the DepthXR IPC block\n");
        return 1;
    }
    auto& a = shm.get()->addon;

    a.producer_pid.store(GetCurrentProcessId(), std::memory_order_release);
    a.magic = kIpcMagic;
    a.protocol_version = kIpcProtocolVersion;
    a.graphics_api = static_cast<uint32_t>(GraphicsApi::D3D11);
    a.adapter_luid_low = adapter_desc.AdapterLuid.LowPart;
    a.adapter_luid_high = adapter_desc.AdapterLuid.HighPart;
    for (uint32_t i = 0; i < kRingSlots; ++i) {
        a.left_tex_handles[i] = reinterpret_cast<uint64_t>(left_handles[i].get());
        a.right_tex_handles[i] = reinterpret_cast<uint64_t>(right_handles[i].get());
    }
    a.fence_handle = reinterpret_cast<uint64_t>(fence_handle.get());
    a.first_frame_index = 1;
    a.screen_distance_m = 2.0f;
    a.screen_width_m = 2.8f;
    a.screen_height_offset_m = 0.0f;
    a.screen_curve_radius_m = 3.2f;
    a.use_curved_screen = 0;
    a.xr_flip_x = static_cast<int32_t>(FlipOverride::Auto);
    a.xr_flip_y = static_cast<int32_t>(FlipOverride::Auto);
    a.xr_swap_eyes = 0;
    a.has_valid_depth = 1;
    a.addon_cpu_ms = 1.0f;
    a.game_fps = 120.0f;
    copy_cstr(a.game_exe_name, sizeof(a.game_exe_name), "depthxr_host_eye_image_test.exe");
    copy_cstr(a.depth_status_text, sizeof(a.depth_status_text), "Synthetic solid-colour eyes");

    context4->Signal(fence.Get(), 1);
    context->Flush();
    a.stereo_active.store(1u, std::memory_order_relaxed);
    a.producer_heartbeat_ms.store(now_ms(), std::memory_order_relaxed);
    a.latest_frame_index.store(1, std::memory_order_release);
    a.generation.store(1u, std::memory_order_release);

    SetEnvironmentVariableA("XR_RUNTIME_JSON", manifest.c_str());
    SetEnvironmentVariableA("DEPTHXR_MOCK_DUMP_DIR", dump_dir.string().c_str());
    if (mode == Mode::HeadsetRefused) {
        SetEnvironmentVariableA("DEPTHXR_MOCK_FOREIGN_LUID", "1");
    } else if (mode == Mode::HeadsetLeft) {
        SetEnvironmentVariableA("DEPTHXR_MOCK_EXIT_AFTER", std::to_string(kFramesBeforeLeaving).c_str());
    } else if (mode == Mode::NextGame) {
        SetEnvironmentVariableA("DEPTHXR_MOCK_SLOW_MS", kSlowRuntimeMs);
    }

    auto& h = shm.get()->host;
    bool host_beat_seen = false;
    uint64_t longest_host_silence_ms = 0;
    std::optional<std::chrono::steady_clock::time_point> left_at;
    bool asked_back = false;
    bool came_back_unasked = false;
    Handover handover = Handover::FirstGameRuns;
    std::chrono::steady_clock::time_point game_closed_at;
    bool game_running = true;
    const auto set_game_running = [&](bool running) {
        game_running = running;
        a.generation.store(running ? 2u : 0u, std::memory_order_release);
        a.stereo_active.store(running ? 1u : 0u, std::memory_order_release);
        a.producer_heartbeat_ms.store(running ? now_ms() : 0u, std::memory_order_release);
        a.producer_pid.store(running ? GetCurrentProcessId() : 0u, std::memory_order_release);
    };

    std::wstring cmd = build_command_line(host_exe, mode);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
        0, nullptr, nullptr, &si, &pi);
    if (!started) {
        std::fprintf(stderr, "[FAIL] Cannot start %s (err=%lu)\n", host_exe.c_str(), GetLastError());
        return 1;
    }
    UniqueHandle child_thread(pi.hThread);
    UniqueHandle child(pi.hProcess);

    uint64_t frame = 1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    while (WaitForSingleObject(child.get(), 0) == WAIT_TIMEOUT) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(stderr, "[FAIL] The host did not exit within 90 s\n");
            TerminateProcess(child.get(), 1);
            g_failures += 1;
            break;
        }
        if (game_running) {
            frame += 1;
            context4->Signal(fence.Get(), frame);
            context->Flush();
            a.producer_heartbeat_ms.store(now_ms(), std::memory_order_relaxed);
            a.latest_frame_index.store(frame, std::memory_order_release);
        }

        const uint64_t beat = h.host_heartbeat_ms.load(std::memory_order_acquire);
        if (beat != 0) {
            host_beat_seen = true;
            const uint64_t now = now_ms();
            longest_host_silence_ms = std::max(longest_host_silence_ms, now > beat ? now - beat : 0);
        }

        if (mode == Mode::HeadsetLeft && !asked_back) {
            const auto now_tp = std::chrono::steady_clock::now();
            if (!left_at.has_value()) {
                if (read_cstr(h.status_message).rfind("Left 3D from the headset", 0) == 0) {
                    left_at = now_tp;
                }
            } else if (h.headset_connected.load(std::memory_order_acquire) != 0) {
                came_back_unasked = true;
            } else if (now_tp - *left_at >= kStayOutTime) {
                h.reconnect_seq.fetch_add(1, std::memory_order_acq_rel);
                asked_back = true;
            }
        }

        if (mode == Mode::NextGame) {
            const bool connected = h.headset_connected.load(std::memory_order_acquire) != 0;
            const auto now_tp = std::chrono::steady_clock::now();
            switch (handover) {
            case Handover::FirstGameRuns:
                if (connected) {
                    set_game_running(false);
                    game_closed_at = now_tp;
                    handover = Handover::FirstGameClosed;
                }
                break;
            case Handover::FirstGameClosed:
                if (now_tp - game_closed_at >= kTimeBetweenGames) {
                    set_game_running(true);
                    handover = Handover::NextGameStarted;
                }
                break;
            case Handover::NextGameStarted:
                if (!connected) handover = Handover::HostConnects;
                break;
            case Handover::HostConnects:
                if (connected) {
                    set_game_running(false);
                    handover = Handover::NextGameClosed;
                }
                break;
            case Handover::NextGameClosed:
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    WaitForSingleObject(child.get(), 5000);

    DWORD host_exit = 0xFFFFFFFF;
    GetExitCodeProcess(child.get(), &host_exit);
    std::printf("Host exit code %lu after publishing %llu frames, longest heartbeat silence %llu ms\n",
        host_exit, static_cast<unsigned long long>(frame),
        static_cast<unsigned long long>(longest_host_silence_ms));
    check(host_beat_seen && longest_host_silence_ms < kHeartbeatTimeoutMs,
        "The host's heartbeat never went stale while the host ran");
    switch (mode) {
    case Mode::ShowsImages:
        check(host_exit == 0, "The host reached its depth frame target and exited cleanly");
        break;
    case Mode::HeadsetRefused: {
        const std::string status = read_cstr(h.status_message);
        std::printf("Host status text: %s\n", status.c_str());
        check(host_exit == kHostExitTimeout, "The host waited for the headset until its --timeout-sec");
        check(status.find("requires GPU") != std::string::npos,
            "The host's status text says why the headset shows nothing");
        break;
    }
    case Mode::HeadsetLeft:
        check(left_at.has_value(), "The host released the headset when the player left from inside it");
        check(!came_back_unasked, "The host stayed out until it was asked back");
        check(asked_back && host_exit == 0, "The host came back when asked and reached its frame target");
        break;
    case Mode::NextGame:
        check(handover == Handover::NextGameClosed, "The host showed the game that followed right after the first");
        check(host_exit == 0, "The host exited by itself once no game was left");
        break;
    }

    if (mode == Mode::ShowsImages) {
        check_loopback_report(dump_dir);
    }

    if (g_failures == 0) {
        std::printf("=== HOST EYE IMAGE TEST PASSED ===\n");
        return 0;
    }
    std::fprintf(stderr, "=== %d HOST EYE IMAGE CHECK(S) FAILED ===\n", g_failures);
    return 1;
}
