// Khronos OpenXR 1.0 Loopback Verification Runtime for DepthXR
// Allows full end-to-end verification of DepthXRHost + PicoSpaceProOpenXRBackend through
// the genuine Khronos openxr_loader without requiring physical HMD hardware attached.
// Set XR_RUNTIME_JSON=<path>/depthxr_mock_openxr.json and optionally DEPTHXR_MOCK_DUMP_DIR=<dir>.
//
// It also rejects what a conformant runtime rejects: extensions it does not list, swapchain
// formats it does not list, frame and swapchain-image calls out of order or with the session
// not running, cylinder layers without the cylinder extension, and xrBeginSession or
// xrEndSession in the wrong session state. OpenXR also forbids destroying a swapchain while the
// GPU still works on its images. That gets a line on stderr.
//
// Environment switches, all off unless set, each reproducing a condition that otherwise needs
// real hardware:
//   DEPTHXR_MOCK_LOSE_SESSION_AFTER=<N>   send XR_SESSION_STATE_LOSS_PENDING after N frames
//   DEPTHXR_MOCK_LOSE_INSTANCE_AFTER=<N>  send XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING after N frames
//   DEPTHXR_MOCK_EXIT_AFTER=<N>           send STOPPING, IDLE then EXITING after N frames
//   DEPTHXR_MOCK_NO_RGBA8=1               list only BGRA swapchain formats
//   DEPTHXR_MOCK_NO_CYLINDER=1            do not list XR_KHR_composition_layer_cylinder
//   DEPTHXR_MOCK_FOREIGN_LUID=1           require an adapter LUID no adapter has, and feature level 12_1
//   DEPTHXR_MOCK_FAIL_WAIT_AFTER=<N>      fail the Nth xrWaitSwapchainImage, leaving its image acquired
//   DEPTHXR_MOCK_FAIL_RELEASE_AFTER=<N>   fail the Nth xrReleaseSwapchainImage, leaving its image acquired
//   DEPTHXR_MOCK_REFUSE_FRAMES=1          fail every xrEndFrame
//   DEPTHXR_MOCK_SLOW_MS=<ms>             take this long to create and to destroy an instance

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr std::chrono::nanoseconds kRefreshPeriod{ 11'111'111 }; // 90 Hz (PICO Space Pro)

struct MockSwapchain {
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    std::vector<ComPtr<ID3D11Texture2D>> images;
    ComPtr<ID3D11Query> last_use;
    uint32_t next_index = 0;
    uint32_t last_released_index = 0;
    bool image_acquired = false;
    bool image_waited = false;
};

struct MockState {
    std::mutex mutex;
    bool instance_created = false;
    bool session_created = false;
    bool session_running = false;
    bool gfx_reqs_queried = false;
    LUID required_luid = {};
    bool sent_ready_event = false;
    bool sent_sync_event = false;
    bool sent_focused_event = false;
    bool cylinder_enabled = false;
    XrSessionState session_state = XR_SESSION_STATE_UNKNOWN;
    bool frame_waited = false;
    bool frame_begun = false;
    std::chrono::steady_clock::time_point last_refresh_tp;

    // Scripted conditions a real headset produces and this runtime cannot, enabled per run
    // through the DEPTHXR_MOCK_* environment variables.
    std::vector<XrSessionState> scripted_states;
    bool scripted_instance_loss = false;
    uint64_t lose_session_after = 0;
    uint64_t lose_instance_after = 0;
    uint64_t exit_after = 0;
    uint64_t fail_wait_after = 0;
    uint64_t fail_release_after = 0;
    uint64_t image_waits = 0;
    uint64_t image_releases = 0;

    ComPtr<ID3D11Device> d3d11_device;
    ComPtr<ID3D11DeviceContext> d3d11_context;

    uint64_t next_handle = 0x1000;
    std::unordered_map<uint64_t, MockSwapchain> swapchains;

    uint64_t frames_ended = 0;
    uint64_t stereo_quad_frames = 0;
    uint64_t stereo_cylinder_frames = 0;
    uint64_t dumped_frames = 0;
    std::chrono::steady_clock::time_point last_dump_tp = std::chrono::steady_clock::now() - std::chrono::seconds(10);

    std::string dump_dir;
    nlohmann::json report_frames = nlohmann::json::array();
};

MockState g_mock;

std::string get_env_str(const char* name) {
    char buf[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableA(name, buf, MAX_PATH);
    return (len > 0 && len < MAX_PATH) ? std::string(buf, len) : std::string();
}

bool env_flag(const char* name) {
    const std::string v = get_env_str(name);
    return !v.empty() && v != "0";
}

uint64_t env_count(const char* name) {
    const std::string v = get_env_str(name);
    return v.empty() ? 0ull : std::strtoull(v.c_str(), nullptr, 10);
}

std::vector<const char*> supported_extensions() {
    std::vector<const char*> exts{ XR_KHR_D3D11_ENABLE_EXTENSION_NAME };
    if (!env_flag("DEPTHXR_MOCK_NO_CYLINDER")) {
        exts.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    }
    return exts;
}

std::vector<int64_t> supported_swapchain_formats() {
    if (env_flag("DEPTHXR_MOCK_NO_RGBA8")) {
        return { static_cast<int64_t>(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB),
                 static_cast<int64_t>(DXGI_FORMAT_B8G8R8A8_UNORM) };
    }
    return { static_cast<int64_t>(DXGI_FORMAT_R8G8B8A8_UNORM),
             static_cast<int64_t>(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) };
}

bool readback_and_save_png(
    ID3D11Device* dev,
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* tex,
    const std::string& path,
    double& out_mean_luma,
    uint32_t& out_w,
    uint32_t& out_h)
{
    if (!dev || !ctx || !tex) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    out_w = td.Width;
    out_h = td.Height;

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.MiscFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    HRESULT hr = dev->CreateTexture2D(&sd, nullptr, &staging);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[MockOpenXR] CreateTexture2D staging failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return false;
    }

    ctx->CopyResource(staging.Get(), tex);
    ctx->Flush();

    D3D11_MAPPED_SUBRESOURCE m{};
    hr = ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[MockOpenXR] Map staging failed: 0x%08lX (DeviceRemovedReason=0x%08lX)\n",
            static_cast<unsigned long>(hr), static_cast<unsigned long>(dev->GetDeviceRemovedReason()));
        return false;
    }

    std::vector<uint8_t> rgba(static_cast<size_t>(td.Width) * td.Height * 4);
    double luma_sum = 0.0;
    for (uint32_t y = 0; y < td.Height; ++y) {
        const uint8_t* row = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
        std::memcpy(&rgba[static_cast<size_t>(y) * td.Width * 4], row, static_cast<size_t>(td.Width) * 4);
        for (uint32_t x = 0; x < td.Width; x += 4) {
            const uint8_t* px = row + x * 4;
            luma_sum += 0.299 * px[0] + 0.587 * px[1] + 0.114 * px[2];
        }
    }
    ctx->Unmap(staging.Get(), 0);
    out_mean_luma = luma_sum / std::max<double>(1.0, static_cast<double>((td.Width / 4) * td.Height));

    return stbi_write_png(path.c_str(), static_cast<int>(td.Width), static_cast<int>(td.Height), 4, rgba.data(), static_cast<int>(td.Width * 4)) != 0;
}

void write_mock_summary() {
    if (g_mock.dump_dir.empty()) return;
    nlohmann::json summary = {
        {"runtime_name", "DepthXR PICO Space Pro OpenXR Loopback Verifier"},
        {"frames_ended", g_mock.frames_ended},
        {"stereo_cylinder_frames", g_mock.stereo_cylinder_frames},
        {"stereo_quad_frames", g_mock.stereo_quad_frames},
        {"dumped_frames", g_mock.dumped_frames},
        {"cylinder_extension_enabled", g_mock.cylinder_enabled},
        {"captured", g_mock.report_frames}
    };
    const auto out_path = (std::filesystem::path(g_mock.dump_dir) / "openxr_loopback_report.json").string();
    std::ofstream ofs(out_path);
    if (ofs.is_open()) {
        ofs << summary.dump(2) << "\n";
    }
}

// ============================================================================
// OpenXR API Implementation
// ============================================================================

XrResult XRAPI_CALL mock_xrEnumerateInstanceExtensionProperties(
    const char*, uint32_t cap, uint32_t* count_out, XrExtensionProperties* props)
{
    const auto exts = supported_extensions();
    const uint32_t num = static_cast<uint32_t>(exts.size());
    if (count_out) *count_out = num;
    if (cap == 0) return XR_SUCCESS;
    if (cap < num) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < num; ++i) {
        props[i].type = XR_TYPE_EXTENSION_PROPERTIES;
        props[i].next = nullptr;
        std::strncpy(props[i].extensionName, exts[i], XR_MAX_EXTENSION_NAME_SIZE - 1);
        props[i].extensionName[XR_MAX_EXTENSION_NAME_SIZE - 1] = '\0';
        props[i].extensionVersion = 1;
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrCreateInstance(const XrInstanceCreateInfo* info, XrInstance* instance) {
    std::this_thread::sleep_for(std::chrono::milliseconds(env_count("DEPTHXR_MOCK_SLOW_MS")));
    std::lock_guard<std::mutex> lock(g_mock.mutex);

    const auto exts = supported_extensions();
    bool cylinder_requested = false;
    if (info && info->enabledExtensionCount > 0) {
        if (!info->enabledExtensionNames) return XR_ERROR_VALIDATION_FAILURE;
        for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
            const char* want = info->enabledExtensionNames[i];
            bool listed = false;
            for (const char* have : exts) {
                if (std::strcmp(want, have) == 0) listed = true;
            }
            if (!listed) {
                std::fprintf(stderr, "[MockOpenXR] xrCreateInstance rejected unlisted extension '%s'\n", want);
                return XR_ERROR_EXTENSION_NOT_PRESENT;
            }
            if (std::strcmp(want, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME) == 0) {
                cylinder_requested = true;
            }
        }
    }

    g_mock.instance_created = true;
    g_mock.cylinder_enabled = cylinder_requested;
    g_mock.gfx_reqs_queried = false;
    g_mock.session_state = XR_SESSION_STATE_UNKNOWN;
    g_mock.frame_waited = false;
    g_mock.frame_begun = false;
    g_mock.scripted_states.clear();
    g_mock.scripted_instance_loss = false;
    g_mock.lose_session_after = env_count("DEPTHXR_MOCK_LOSE_SESSION_AFTER");
    g_mock.lose_instance_after = env_count("DEPTHXR_MOCK_LOSE_INSTANCE_AFTER");
    g_mock.exit_after = env_count("DEPTHXR_MOCK_EXIT_AFTER");
    g_mock.fail_wait_after = env_count("DEPTHXR_MOCK_FAIL_WAIT_AFTER");
    g_mock.fail_release_after = env_count("DEPTHXR_MOCK_FAIL_RELEASE_AFTER");
    g_mock.image_waits = 0;
    g_mock.image_releases = 0;
    g_mock.frames_ended = 0;
    g_mock.stereo_quad_frames = 0;
    g_mock.stereo_cylinder_frames = 0;
    g_mock.dumped_frames = 0;
    g_mock.report_frames = nlohmann::json::array();
    g_mock.dump_dir = get_env_str("DEPTHXR_MOCK_DUMP_DIR");
    if (!g_mock.dump_dir.empty()) {
        std::filesystem::create_directories(g_mock.dump_dir);
    }

    *instance = reinterpret_cast<XrInstance>(static_cast<uintptr_t>(0x1111));
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrDestroyInstance(XrInstance) {
    std::this_thread::sleep_for(std::chrono::milliseconds(env_count("DEPTHXR_MOCK_SLOW_MS")));
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    write_mock_summary();
    g_mock.swapchains.clear();
    g_mock.d3d11_context.Reset();
    g_mock.d3d11_device.Reset();
    g_mock.instance_created = false;
    g_mock.session_created = false;
    g_mock.session_running = false;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrGetInstanceProperties(XrInstance, XrInstanceProperties* props) {
    if (!props) return XR_ERROR_VALIDATION_FAILURE;
    props->runtimeVersion = XR_MAKE_VERSION(1, 0, 0);
    std::strncpy(props->runtimeName, "DepthXR PICO Space Pro OpenXR Loopback", XR_MAX_RUNTIME_NAME_SIZE - 1);
    props->runtimeName[XR_MAX_RUNTIME_NAME_SIZE - 1] = '\0';
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrResultToString(XrInstance, XrResult value, char buffer[XR_MAX_RESULT_STRING_SIZE]) {
    std::snprintf(buffer, XR_MAX_RESULT_STRING_SIZE, "XR_RESULT_%d", static_cast<int>(value));
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrGetSystem(XrInstance, const XrSystemGetInfo* getInfo, XrSystemId* systemId) {
    if (!getInfo || getInfo->formFactor != XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) {
        return XR_ERROR_FORM_FACTOR_UNSUPPORTED;
    }
    *systemId = static_cast<XrSystemId>(0x2222);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrGetSystemProperties(XrInstance, XrSystemId, XrSystemProperties* props) {
    if (!props) return XR_ERROR_VALIDATION_FAILURE;
    props->systemId = static_cast<XrSystemId>(0x2222);
    props->vendorId = 0x2D40; // PICO
    std::strncpy(props->systemName, "PICO Space Pro (Loopback Verification HMD)", XR_MAX_SYSTEM_NAME_SIZE - 1);
    props->graphicsProperties.maxSwapchainImageWidth = 7680;
    props->graphicsProperties.maxSwapchainImageHeight = 4320;
    props->graphicsProperties.maxLayerCount = 16;
    props->trackingProperties.orientationTracking = XR_TRUE;
    props->trackingProperties.positionTracking = XR_TRUE;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrGetD3D11GraphicsRequirementsKHR(
    XrInstance, XrSystemId, XrGraphicsRequirementsD3D11KHR* reqs)
{
    if (!reqs) return XR_ERROR_VALIDATION_FAILURE;
    reqs->minFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    reqs->adapterLuid = { 0, 0 };
    ComPtr<IDXGIFactory1> fac;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        // A game renders on the high-performance GPU, so that is the one a headset hangs off.
        ComPtr<IDXGIAdapter1> adp;
        ComPtr<IDXGIFactory6> fac6;
        if (FAILED(fac.As(&fac6)) ||
            FAILED(fac6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adp)))) {
            fac->EnumAdapters1(0, &adp);
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (adp && SUCCEEDED(adp->GetDesc1(&desc))) {
            reqs->adapterLuid = desc.AdapterLuid;
        }
    }
    if (env_flag("DEPTHXR_MOCK_FOREIGN_LUID")) {
        reqs->adapterLuid = { 0xFEEDFACE, 0x7777 };
        reqs->minFeatureLevel = D3D_FEATURE_LEVEL_12_1;
    }
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    g_mock.gfx_reqs_queried = true;
    g_mock.required_luid = reqs->adapterLuid;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrCreateSession(XrInstance, const XrSessionCreateInfo* info, XrSession* session) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    if (!g_mock.gfx_reqs_queried) return XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING;
    const auto* next = reinterpret_cast<const XrBaseInStructure*>(info ? info->next : nullptr);
    while (next) {
        if (next->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
            const auto* b = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(next);
            g_mock.d3d11_device = b->device;
            if (b->device) {
                b->device->GetImmediateContext(&g_mock.d3d11_context);
            }
            break;
        }
        next = next->next;
    }
    if (!g_mock.d3d11_device) return XR_ERROR_GRAPHICS_DEVICE_INVALID;

    // A real runtime cannot composite from a device on another adapter.
    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC adapter_desc{};
    if (SUCCEEDED(g_mock.d3d11_device.As(&dxgi_device)) &&
        SUCCEEDED(dxgi_device->GetAdapter(&adapter)) &&
        SUCCEEDED(adapter->GetDesc(&adapter_desc)) &&
        (adapter_desc.AdapterLuid.LowPart != g_mock.required_luid.LowPart ||
         adapter_desc.AdapterLuid.HighPart != g_mock.required_luid.HighPart))
    {
        std::fprintf(stderr, "[MockOpenXR] xrCreateSession rejected a device on the wrong adapter\n");
        g_mock.d3d11_context.Reset();
        g_mock.d3d11_device.Reset();
        return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    }

    g_mock.session_created = true;
    g_mock.session_running = false;
    g_mock.session_state = XR_SESSION_STATE_IDLE;
    g_mock.frame_waited = false;
    g_mock.frame_begun = false;
    g_mock.sent_ready_event = false;
    g_mock.sent_sync_event = false;
    g_mock.sent_focused_event = false;
    *session = reinterpret_cast<XrSession>(static_cast<uintptr_t>(0x3333));
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrDestroySession(XrSession) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    write_mock_summary();
    g_mock.swapchains.clear();
    g_mock.session_created = false;
    g_mock.session_running = false;
    g_mock.session_state = XR_SESSION_STATE_UNKNOWN;
    g_mock.scripted_states.clear();
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrPollEvent(XrInstance, XrEventDataBuffer* ev) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    if (!ev) return XR_ERROR_VALIDATION_FAILURE;

    if (g_mock.scripted_instance_loss) {
        g_mock.scripted_instance_loss = false;
        auto* il = reinterpret_cast<XrEventDataInstanceLossPending*>(ev);
        il->type = XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING;
        il->next = nullptr;
        il->lossTime = 0;
        std::fprintf(stderr, "[MockOpenXR] scripted instance loss\n");
        return XR_SUCCESS;
    }
    if (!g_mock.session_created) return XR_EVENT_UNAVAILABLE;

    auto emit_state = [&](XrSessionState st) {
        g_mock.session_state = st;
        auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(ev);
        sc->type = XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED;
        sc->next = nullptr;
        sc->session = reinterpret_cast<XrSession>(static_cast<uintptr_t>(0x3333));
        sc->state = st;
        sc->time = 1000000;
    };

    if (!g_mock.sent_ready_event) {
        g_mock.sent_ready_event = true;
        emit_state(XR_SESSION_STATE_READY);
        return XR_SUCCESS;
    }
    if (g_mock.session_running && !g_mock.sent_sync_event) {
        g_mock.sent_sync_event = true;
        emit_state(XR_SESSION_STATE_SYNCHRONIZED);
        return XR_SUCCESS;
    }
    if (g_mock.session_running && !g_mock.sent_focused_event) {
        g_mock.sent_focused_event = true;
        emit_state(XR_SESSION_STATE_FOCUSED);
        return XR_SUCCESS;
    }
    if (!g_mock.scripted_states.empty()) {
        const XrSessionState st = g_mock.scripted_states.front();
        g_mock.scripted_states.erase(g_mock.scripted_states.begin());
        std::fprintf(stderr, "[MockOpenXR] scripted session state %d\n", static_cast<int>(st));
        emit_state(st);
        return XR_SUCCESS;
    }
    return XR_EVENT_UNAVAILABLE;
}

XrResult XRAPI_CALL mock_xrBeginSession(XrSession, const XrSessionBeginInfo* info) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    if (!info) return XR_ERROR_VALIDATION_FAILURE;
    if (g_mock.session_running) return XR_ERROR_SESSION_RUNNING;
    if (g_mock.session_state != XR_SESSION_STATE_READY) return XR_ERROR_SESSION_NOT_READY;
    g_mock.session_running = true;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrEndSession(XrSession) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    if (!g_mock.session_running) return XR_ERROR_SESSION_NOT_RUNNING;
    if (g_mock.session_state != XR_SESSION_STATE_STOPPING) return XR_ERROR_SESSION_NOT_STOPPING;
    g_mock.session_running = false;
    g_mock.frame_waited = false;
    g_mock.frame_begun = false;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrCreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* space) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    *space = reinterpret_cast<XrSpace>(static_cast<uintptr_t>(g_mock.next_handle++));
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrDestroySpace(XrSpace) {
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrEnumerateSwapchainFormats(XrSession, uint32_t cap, uint32_t* count_out, int64_t* fmts) {
    const auto supported = supported_swapchain_formats();
    const uint32_t num = static_cast<uint32_t>(supported.size());
    if (count_out) *count_out = num;
    if (cap == 0) return XR_SUCCESS;
    if (cap < num) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < num; ++i) {
        fmts[i] = supported[i];
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrEnumerateEnvironmentBlendModes(
    XrInstance, XrSystemId, XrViewConfigurationType, uint32_t cap, uint32_t* count_out, XrEnvironmentBlendMode* modes)
{
    if (count_out) *count_out = 1;
    if (cap == 0) return XR_SUCCESS;
    modes[0] = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrCreateSwapchain(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* sc_out) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    if (!g_mock.d3d11_device || !info) return XR_ERROR_VALIDATION_FAILURE;

    const auto supported = supported_swapchain_formats();
    if (std::find(supported.begin(), supported.end(), info->format) == supported.end()) {
        std::fprintf(stderr, "[MockOpenXR] xrCreateSwapchain rejected unsupported format %lld\n",
            static_cast<long long>(info->format));
        return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    }

    MockSwapchain sc;
    sc.width = info->width;
    sc.height = info->height;
    sc.format = static_cast<DXGI_FORMAT>(info->format);

    for (uint32_t i = 0; i < 2; ++i) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = info->width;
        td.Height = info->height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = sc.format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(g_mock.d3d11_device->CreateTexture2D(&td, nullptr, &tex))) {
            return XR_ERROR_RUNTIME_FAILURE;
        }
        sc.images.push_back(tex);
    }
    const D3D11_QUERY_DESC qd{ D3D11_QUERY_EVENT, 0 };
    if (FAILED(g_mock.d3d11_device->CreateQuery(&qd, &sc.last_use))) {
        return XR_ERROR_RUNTIME_FAILURE;
    }

    const uint64_t h = g_mock.next_handle++;
    g_mock.swapchains[h] = std::move(sc);
    *sc_out = reinterpret_cast<XrSwapchain>(static_cast<uintptr_t>(h));
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrDestroySwapchain(XrSwapchain sc) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    const auto it = g_mock.swapchains.find(reinterpret_cast<uintptr_t>(sc));
    if (it == g_mock.swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    if (g_mock.d3d11_context->GetData(it->second.last_use.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_FALSE) {
        std::fprintf(stderr, "[MockOpenXR] xrDestroySwapchain while the GPU still works on its images\n");
    }
    g_mock.swapchains.erase(it);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrEnumerateSwapchainImages(
    XrSwapchain sc_h, uint32_t cap, uint32_t* count_out, XrSwapchainImageBaseHeader* images)
{
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    auto it = g_mock.swapchains.find(reinterpret_cast<uintptr_t>(sc_h));
    if (it == g_mock.swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    const uint32_t n = static_cast<uint32_t>(it->second.images.size());
    if (count_out) *count_out = n;
    if (cap == 0) return XR_SUCCESS;
    if (cap < n) return XR_ERROR_SIZE_INSUFFICIENT;
    auto* d3d_imgs = reinterpret_cast<XrSwapchainImageD3D11KHR*>(images);
    for (uint32_t i = 0; i < n; ++i) {
        d3d_imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR;
        d3d_imgs[i].next = nullptr;
        d3d_imgs[i].texture = it->second.images[i].Get();
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrAcquireSwapchainImage(XrSwapchain sc_h, const XrSwapchainImageAcquireInfo*, uint32_t* idx) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    auto it = g_mock.swapchains.find(reinterpret_cast<uintptr_t>(sc_h));
    if (it == g_mock.swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    if (it->second.image_acquired) {
        std::fprintf(stderr, "[MockOpenXR] xrAcquireSwapchainImage called twice without a release\n");
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    *idx = it->second.next_index % static_cast<uint32_t>(it->second.images.size());
    it->second.next_index += 1;
    it->second.image_acquired = true;
    it->second.image_waited = false;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrWaitSwapchainImage(XrSwapchain sc_h, const XrSwapchainImageWaitInfo*) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    auto it = g_mock.swapchains.find(reinterpret_cast<uintptr_t>(sc_h));
    if (it == g_mock.swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    if (!it->second.image_acquired) return XR_ERROR_CALL_ORDER_INVALID;
    g_mock.image_waits += 1;
    if (g_mock.fail_wait_after != 0 && g_mock.image_waits == g_mock.fail_wait_after) {
        std::fprintf(stderr, "[MockOpenXR] scripted xrWaitSwapchainImage failure, image stays acquired\n");
        return XR_ERROR_RUNTIME_FAILURE;
    }
    it->second.image_waited = true;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrReleaseSwapchainImage(XrSwapchain sc_h, const XrSwapchainImageReleaseInfo*) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    auto it = g_mock.swapchains.find(reinterpret_cast<uintptr_t>(sc_h));
    if (it == g_mock.swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    if (!it->second.image_acquired || !it->second.image_waited) {
        std::fprintf(stderr, "[MockOpenXR] xrReleaseSwapchainImage without a waited acquire\n");
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    g_mock.d3d11_context->End(it->second.last_use.Get());
    g_mock.image_releases += 1;
    if (g_mock.fail_release_after != 0 && g_mock.image_releases == g_mock.fail_release_after) {
        std::fprintf(stderr, "[MockOpenXR] scripted xrReleaseSwapchainImage failure, image stays acquired\n");
        return XR_ERROR_RUNTIME_FAILURE;
    }
    it->second.last_released_index = (it->second.next_index - 1) % static_cast<uint32_t>(it->second.images.size());
    it->second.image_acquired = false;
    it->second.image_waited = false;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrWaitFrame(XrSession, const XrFrameWaitInfo*, XrFrameState* fs) {
    std::unique_lock<std::mutex> lock(g_mock.mutex);
    if (!fs) return XR_ERROR_VALIDATION_FAILURE;
    if (!g_mock.session_running) return XR_ERROR_SESSION_NOT_RUNNING;
    const auto refresh_tp = std::max(g_mock.last_refresh_tp + kRefreshPeriod, std::chrono::steady_clock::now());
    g_mock.last_refresh_tp = refresh_tp;
    fs->predictedDisplayTime = std::chrono::nanoseconds((refresh_tp + kRefreshPeriod).time_since_epoch()).count();
    fs->predictedDisplayPeriod = kRefreshPeriod.count();
    fs->shouldRender = XR_TRUE;
    g_mock.frame_waited = true;
    lock.unlock();
    std::this_thread::sleep_until(refresh_tp);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrBeginFrame(XrSession, const XrFrameBeginInfo*) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    if (!g_mock.session_running) return XR_ERROR_SESSION_NOT_RUNNING;
    if (!g_mock.frame_waited) {
        std::fprintf(stderr, "[MockOpenXR] xrBeginFrame without a preceding xrWaitFrame\n");
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    g_mock.frame_waited = false;
    g_mock.frame_begun = true;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrLocateViews(
    XrSession, const XrViewLocateInfo*, XrViewState* vs,
    uint32_t cap, uint32_t* count_out, XrView* views)
{
    if (count_out) *count_out = 2;
    if (vs) {
        vs->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT |
                             XR_VIEW_STATE_POSITION_VALID_BIT |
                             XR_VIEW_STATE_ORIENTATION_TRACKED_BIT |
                             XR_VIEW_STATE_POSITION_TRACKED_BIT;
    }
    if (cap < 2) return XR_ERROR_SIZE_INSUFFICIENT;

    // Simulate PICO Space Pro 63.5mm IPD stereo views
    constexpr float kHalfIpd = 0.03175f;
    for (int i = 0; i < 2; ++i) {
        views[i].type = XR_TYPE_VIEW;
        views[i].next = nullptr;
        views[i].pose.orientation = { 0.0f, 0.0f, 0.0f, 1.0f };
        views[i].pose.position = { (i == 0) ? -kHalfIpd : kHalfIpd, 0.0f, 0.0f };
        views[i].fov = { -0.916f, 0.916f, 0.85f, -0.85f }; // ~105 deg hFoV
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrEndFrame(XrSession, const XrFrameEndInfo* fei) {
    std::lock_guard<std::mutex> lock(g_mock.mutex);
    if (!fei) return XR_ERROR_VALIDATION_FAILURE;
    if (!g_mock.session_running) return XR_ERROR_SESSION_NOT_RUNNING;
    if (!g_mock.frame_begun) {
        std::fprintf(stderr, "[MockOpenXR] xrEndFrame without a preceding xrBeginFrame\n");
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    if (fei->layerCount > 0 && !fei->layers) return XR_ERROR_VALIDATION_FAILURE;
    g_mock.frame_begun = false;
    if (env_flag("DEPTHXR_MOCK_REFUSE_FRAMES")) return XR_ERROR_RUNTIME_FAILURE;

    g_mock.frames_ended += 1;
    if (g_mock.lose_session_after != 0 && g_mock.frames_ended == g_mock.lose_session_after) {
        g_mock.scripted_states.push_back(XR_SESSION_STATE_LOSS_PENDING);
    }
    if (g_mock.lose_instance_after != 0 && g_mock.frames_ended == g_mock.lose_instance_after) {
        g_mock.scripted_instance_loss = true;
    }
    if (g_mock.exit_after != 0 && g_mock.frames_ended == g_mock.exit_after) {
        g_mock.scripted_states.push_back(XR_SESSION_STATE_STOPPING);
        g_mock.scripted_states.push_back(XR_SESSION_STATE_IDLE);
        g_mock.scripted_states.push_back(XR_SESSION_STATE_EXITING);
    }

    ID3D11Texture2D* left_tex = nullptr;
    ID3D11Texture2D* right_tex = nullptr;
    std::string layer_kind = "none";
    float layer_width_m = 0.0f;
    float layer_height_m = 0.0f;
    float cylinder_radius_m = 0.0f;
    float cylinder_central_angle = 0.0f;

    for (uint32_t i = 0; i < fei->layerCount; ++i) {
        const auto* base = fei->layers[i];
        if (!base) return XR_ERROR_LAYER_INVALID;

        XrSwapchain sc_h = XR_NULL_HANDLE;
        XrEyeVisibility vis = XR_EYE_VISIBILITY_BOTH;
        if (base->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            if (!g_mock.cylinder_enabled) {
                std::fprintf(stderr, "[MockOpenXR] cylinder layer submitted without the cylinder extension\n");
                return XR_ERROR_LAYER_INVALID;
            }
            const auto* cyl = reinterpret_cast<const XrCompositionLayerCylinderKHR*>(base);
            sc_h = cyl->subImage.swapchain;
            vis = cyl->eyeVisibility;
            layer_kind = "XR_KHR_composition_layer_cylinder";
            cylinder_radius_m = cyl->radius;
            cylinder_central_angle = cyl->centralAngle;
            layer_width_m = cyl->radius * cyl->centralAngle;
            layer_height_m = (cyl->aspectRatio > 0.0f) ? (layer_width_m / cyl->aspectRatio) : 0.0f;
        } else if (base->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            const auto* quad = reinterpret_cast<const XrCompositionLayerQuad*>(base);
            sc_h = quad->subImage.swapchain;
            vis = quad->eyeVisibility;
            layer_kind = "XrCompositionLayerQuad";
            layer_width_m = quad->size.width;
            layer_height_m = quad->size.height;
        } else {
            return XR_ERROR_LAYER_INVALID;
        }

        auto it = g_mock.swapchains.find(reinterpret_cast<uintptr_t>(sc_h));
        if (it == g_mock.swapchains.end()) {
            std::fprintf(stderr, "[MockOpenXR] xrEndFrame got a layer whose swapchain does not exist\n");
            return XR_ERROR_HANDLE_INVALID;
        }
        if (!it->second.images.empty()) {
            ID3D11Texture2D* tex = it->second.images[it->second.last_released_index].Get();
            if (vis == XR_EYE_VISIBILITY_LEFT) left_tex = tex;
            if (vis == XR_EYE_VISIBILITY_RIGHT) right_tex = tex;
        }
    }

    if (left_tex && right_tex) {
        if (layer_kind == "XR_KHR_composition_layer_cylinder") {
            g_mock.stereo_cylinder_frames += 1;
        } else if (layer_kind == "XrCompositionLayerQuad") {
            g_mock.stereo_quad_frames += 1;
        }

        // Snapshots are spaced in time, not in frames, so a long run is sampled across its
        // whole length rather than filling the cap in its first second.
        const auto now_tp = std::chrono::steady_clock::now();
        const double since_dump = std::chrono::duration<double>(now_tp - g_mock.last_dump_tp).count();
        if (!g_mock.dump_dir.empty() &&
            g_mock.frames_ended >= 10 &&
            (g_mock.dumped_frames == 0 || since_dump >= 2.0) &&
            g_mock.dumped_frames < 28)
        {
            g_mock.last_dump_tp = now_tp;
            g_mock.dumped_frames += 1;
            const auto dir = std::filesystem::path(g_mock.dump_dir);
            char fl[128], fr[128];
            std::snprintf(fl, sizeof(fl), "xr_frame_%04llu_left.png", static_cast<unsigned long long>(g_mock.frames_ended));
            std::snprintf(fr, sizeof(fr), "xr_frame_%04llu_right.png", static_cast<unsigned long long>(g_mock.frames_ended));
            double luma_l = 0.0, luma_r = 0.0;
            uint32_t wl = 0, hl = 0, wr = 0, hr = 0;
            const bool ok_l = readback_and_save_png(g_mock.d3d11_device.Get(), g_mock.d3d11_context.Get(), left_tex, (dir / fl).string(), luma_l, wl, hl);
            const bool ok_r = readback_and_save_png(g_mock.d3d11_device.Get(), g_mock.d3d11_context.Get(), right_tex, (dir / fr).string(), luma_r, wr, hr);
            if (ok_l && ok_r) {
                g_mock.report_frames.push_back({
                    {"frame", g_mock.frames_ended},
                    {"layer_type", layer_kind},
                    {"layer_width_m", layer_width_m},
                    {"layer_height_m", layer_height_m},
                    {"cylinder_radius_m", cylinder_radius_m},
                    {"cylinder_central_angle", cylinder_central_angle},
                    {"width", wl},
                    {"height", hl},
                    {"left_png", fl},
                    {"right_png", fr},
                    {"mean_luma_left", luma_l},
                    {"mean_luma_right", luma_r}
                });
                write_mock_summary();
            }
        }
    }

    return XR_SUCCESS;
}

XrResult XRAPI_CALL mock_xrGetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
    if (!name || !fn) return XR_ERROR_VALIDATION_FAILURE;
    *fn = nullptr;

#define MATCH_XR(func) if (std::strcmp(name, #func) == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(&mock_##func); return XR_SUCCESS; }
    MATCH_XR(xrEnumerateInstanceExtensionProperties)
    MATCH_XR(xrCreateInstance)
    MATCH_XR(xrDestroyInstance)
    MATCH_XR(xrGetInstanceProperties)
    MATCH_XR(xrResultToString)
    MATCH_XR(xrGetSystem)
    MATCH_XR(xrGetSystemProperties)
    MATCH_XR(xrGetD3D11GraphicsRequirementsKHR)
    MATCH_XR(xrCreateSession)
    MATCH_XR(xrDestroySession)
    MATCH_XR(xrPollEvent)
    MATCH_XR(xrBeginSession)
    MATCH_XR(xrEndSession)
    MATCH_XR(xrCreateReferenceSpace)
    MATCH_XR(xrDestroySpace)
    MATCH_XR(xrEnumerateEnvironmentBlendModes)
    MATCH_XR(xrEnumerateSwapchainFormats)
    MATCH_XR(xrCreateSwapchain)
    MATCH_XR(xrDestroySwapchain)
    MATCH_XR(xrEnumerateSwapchainImages)
    MATCH_XR(xrAcquireSwapchainImage)
    MATCH_XR(xrWaitSwapchainImage)
    MATCH_XR(xrReleaseSwapchainImage)
    MATCH_XR(xrWaitFrame)
    MATCH_XR(xrBeginFrame)
    MATCH_XR(xrLocateViews)
    MATCH_XR(xrEndFrame)
    MATCH_XR(xrGetInstanceProcAddr)
#undef MATCH_XR

    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

} // namespace

extern "C" __declspec(dllexport)
XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(
    const XrNegotiateLoaderInfo* loaderInfo,
    XrNegotiateRuntimeRequest* runtimeRequest)
{
    if (!loaderInfo || !runtimeRequest) return XR_ERROR_INITIALIZATION_FAILED;
    if (loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        runtimeRequest->structType != XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    runtimeRequest->runtimeInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    runtimeRequest->runtimeApiVersion = XR_MAKE_VERSION(1, 0, 0);
    runtimeRequest->getInstanceProcAddr = &mock_xrGetInstanceProcAddr;
    return XR_SUCCESS;
}
