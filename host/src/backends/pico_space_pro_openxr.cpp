#include "pico_space_pro_openxr.hpp"

#include <depthxr/ipc_protocol.hpp>

#include <d3dcompiler.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

namespace depthxr {

namespace {

constexpr const char* kFlipYCsSource = R"HLSL(
cbuffer FlipCB : register(b0) {
    uint2 gSize;
    uint  gFlipX;
    uint  gFlipY;
};
Texture2D<float4> gSrc : register(t0);
RWTexture2D<float4> gDst : register(u0);

[numthreads(16, 16, 1)]
void CS_FlipY(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gSize.x || tid.y >= gSize.y) return;
    uint sx = (gFlipX != 0u) ? (gSize.x - 1u - tid.x) : tid.x;
    uint sy = (gFlipY != 0u) ? (gSize.y - 1u - tid.y) : tid.y;
    gDst[tid.xy] = gSrc.Load(int3(sx, sy, 0));
}
)HLSL";

struct FlipCBData {
    uint32_t width;
    uint32_t height;
    uint32_t flip_x;
    uint32_t flip_y;
};

std::string xr_result_str(XrInstance inst, XrResult r) {
    char buf[XR_MAX_RESULT_STRING_SIZE] = {};
    if (inst != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(inst, r, buf))) {
        return std::string(buf);
    }
    char num[64] = {};
    std::snprintf(num, sizeof(num), "XrResult(%d)", static_cast<int>(r));
    return num;
}

// CopyResource only accepts a destination in the source's typeless family, so the swapchain
// format has to come from the same family as the eye textures the add-on publishes.
DXGI_FORMAT typeless_family(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    default:
        return format;
    }
}

std::string adapter_name_for_luid(const LUID& luid) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        for (UINT i = 0;; ++i) {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc))) continue;
            if (desc.AdapterLuid.LowPart == luid.LowPart && desc.AdapterLuid.HighPart == luid.HighPart) {
                char name[160] = {};
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
                return name;
            }
        }
    }
    char fallback[64] = {};
    std::snprintf(fallback, sizeof(fallback), "no installed GPU with LUID %08lX%08lX",
        static_cast<unsigned long>(luid.HighPart), static_cast<unsigned long>(luid.LowPart));
    return fallback;
}

bool device_adapter_luid(ID3D11Device* device, LUID& out_luid) {
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device)))) return false;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_device->GetAdapter(&adapter))) return false;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(adapter->GetDesc(&desc))) return false;
    out_luid = desc.AdapterLuid;
    return true;
}

std::string feature_level_str(D3D_FEATURE_LEVEL level) {
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "%u.%u",
        static_cast<unsigned>(level) >> 12, (static_cast<unsigned>(level) >> 8) & 0xFu);
    return buf;
}

std::vector<DWORD> find_pids_by_name(const wchar_t* target_exe) {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, target_exe) == 0) {
                pids.push_back(pe.th32ProcessID);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

// Probes SteamVR's SteamVR_Namespace pipe before xrCreateInstance so a deadlocked vrserver
// never hangs xrCreateInstance forever. When healthy, returns in < 1 ms without touching SteamVR.
bool recover_hung_steamvr_if_needed(std::string& out_error) {
    // A pipe that does not exist yet is not a deadlock, so a missing pipe only counts once it
    // has stayed missing across several probes over this long.
    static std::chrono::steady_clock::time_point s_first_missing_tp{};
    static int s_missing_probes = 0;
    const auto forget_missing_pipe = [] {
        s_first_missing_tp = {};
        s_missing_probes = 0;
    };

    const std::string rt = read_active_openxr_runtime_json();
    if (rt.find("mock_openxr") != std::string::npos) return true;
    const bool is_steamvr =
        (rt.find("SteamVR") != std::string::npos) ||
        (rt.find("steamvr") != std::string::npos) ||
        (rt.find("steamxr") != std::string::npos);
    if (!is_steamvr) {
        forget_missing_pipe();
        return true;
    }

    const auto vr_pids = find_pids_by_name(L"vrserver.exe");
    if (vr_pids.empty()) {
        forget_missing_pipe();
        return true;
    }

    // Healthy vrserver responds to SteamVR_Namespace in < 4 ms; > 1.2 s proves a deadlock!
    if (WaitNamedPipeA("\\\\.\\pipe\\SteamVR_Namespace", 1200) != FALSE) {
        forget_missing_pipe();
        return true;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND) {
        const auto probe_tp = std::chrono::steady_clock::now();
        if (s_first_missing_tp == std::chrono::steady_clock::time_point{}) {
            s_first_missing_tp = probe_tp;
        }
        s_missing_probes += 1;
        const double missing_sec = std::chrono::duration<double>(probe_tp - s_first_missing_tp).count();
        if (s_missing_probes < 2 || missing_sec < 10.0) {
            out_error = "SteamVR is starting: vrserver.exe is running but its pipe is not up yet.";
            return false;
        }
    } else if (err != ERROR_SEM_TIMEOUT) {
        forget_missing_pipe();
        return true;
    }

    static auto s_last_reset_tp = std::chrono::steady_clock::now() - std::chrono::seconds(60);
    const auto now_tp = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now_tp - s_last_reset_tp).count() < 15.0) {
        out_error = "SteamVR vrserver is still unresponsive after reset (pipe err=" + std::to_string(err) + ").";
        return false;
    }
    s_last_reset_tp = now_tp;

    std::printf("[PicoSpaceProOpenXR] Detected hung SteamVR (SteamVR_Namespace err=%lu) -> auto-recovering...\n", err);
    std::fflush(stdout);

    const wchar_t* steamvr_procs[] = { L"vrmonitor.exe", L"vrdashboard.exe", L"vrcompositor.exe", L"vrserver.exe" };
    bool access_denied = false;
    for (const wchar_t* pname : steamvr_procs) {
        for (DWORD pid : find_pids_by_name(pname)) {
            HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
            if (hp) {
                TerminateProcess(hp, 0);
                CloseHandle(hp);
            } else if (GetLastError() == ERROR_ACCESS_DENIED) {
                access_denied = true;
            }
        }
    }

    if (access_denied && !find_pids_by_name(L"vrserver.exe").empty()) {
        out_error = "Hung elevated SteamVR detected (Access Denied). Run tools\\Reset_VR_Runtime.bat once.";
        return false;
    }

    for (int i = 0; i < 20; ++i) {
        if (find_pids_by_name(L"vrserver.exe").empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    forget_missing_pipe();
    std::printf("[PicoSpaceProOpenXR] Cleared hung SteamVR -> starting fresh OpenXR connection...\n");
    std::fflush(stdout);
    return true;
}

}

bool host_process_is_elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elevation{};
    DWORD size = sizeof(elevation);
    const bool ok = GetTokenInformation(token, TokenElevation, &elevation, size, &size) != FALSE;
    CloseHandle(token);
    return ok && elevation.TokenIsElevated != 0;
}

std::string read_active_openxr_runtime_json() {
    // The OpenXR loader ignores XR_RUNTIME_JSON above medium integrity, so an elevated host has
    // to reason about the system runtime that will really be loaded.
    if (!host_process_is_elevated()) {
        char env_buf[MAX_PATH] = {};
        const DWORD env_len = GetEnvironmentVariableA("XR_RUNTIME_JSON", env_buf, MAX_PATH);
        if (env_len > 0 && env_len < MAX_PATH) {
            return std::string("XR_RUNTIME_JSON=") + env_buf;
        }
    }

    char val[MAX_PATH] = {};
    DWORD size = sizeof(val);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Khronos\\OpenXR\\1", "ActiveRuntime",
            RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, val, &size) == ERROR_SUCCESS &&
        val[0] != '\0')
    {
        return std::string("ActiveRuntime=") + val;
    }
    return "";
}

PicoSpaceProOpenXRBackend::PicoSpaceProOpenXRBackend()
    : profile_(make_pico_space_pro_profile()) {}

PicoSpaceProOpenXRBackend::~PicoSpaceProOpenXRBackend() {
    shutdown();
}

bool PicoSpaceProOpenXRBackend::probe_runtime(std::string& out_details) const {
    const std::string runtime_cfg = read_active_openxr_runtime_json();
    uint32_t ext_count = 0;
    const XrResult r = xrEnumerateInstanceExtensionProperties(nullptr, 0, &ext_count, nullptr);
    if (XR_FAILED(r)) {
        if (runtime_cfg.empty()) {
            out_details = "No active OpenXR runtime registered. Install/launch PICO Connect (or SteamVR/Virtual Desktop) so OpenXR is active.";
        } else {
            out_details = "OpenXR runtime configured (" + runtime_cfg + ") but failed to enumerate extensions (" + xr_result_str(XR_NULL_HANDLE, r) + ").";
        }
        return false;
    }

    std::vector<XrExtensionProperties> exts(ext_count, { XR_TYPE_EXTENSION_PROPERTIES });
    const XrResult fill_r = xrEnumerateInstanceExtensionProperties(nullptr, ext_count, &ext_count, exts.data());
    if (XR_FAILED(fill_r)) {
        out_details = "OpenXR runtime configured (" + runtime_cfg + ") but failed to list its extensions (" +
            xr_result_str(XR_NULL_HANDLE, fill_r) + ").";
        return false;
    }

    bool has_d3d11 = false;
    bool has_cyl = false;
    bool has_overlay = false;
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, XR_KHR_D3D11_ENABLE_EXTENSION_NAME) == 0) has_d3d11 = true;
        if (std::strcmp(e.extensionName, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME) == 0) has_cyl = true;
        if (std::strcmp(e.extensionName, XR_EXTX_OVERLAY_EXTENSION_NAME) == 0) has_overlay = true;
    }

    if (!has_d3d11) {
        out_details = "OpenXR runtime detected (" + runtime_cfg + ") but lacks required XR_KHR_D3D11_enable extension.";
        return false;
    }

    out_details = "OpenXR ready (" + (runtime_cfg.empty() ? std::string("system runtime") : runtime_cfg) +
                  ") | D3D11=yes | CurvedCylinder=" + (has_cyl ? "yes" : "fallback-quad") +
                  " | FloatingOverlay=" + (has_overlay ? "yes" : "no");
    return true;
}

bool PicoSpaceProOpenXRBackend::initialize(
    ID3D11Device* d3d11_device,
    ID3D11DeviceContext* d3d11_context,
    const BackendInitConfig& cfg,
    std::string& out_error)
{
    shutdown();
    cfg_ = cfg;
    d3d11_device_ = d3d11_device;
    d3d11_context_ = d3d11_context;

    if (!d3d11_device_ || !d3d11_context_) {
        out_error = "Null D3D11 device/context passed to PicoSpaceProOpenXRBackend.";
        return false;
    }

    if (!cfg.custom_profile_json_path.empty()) {
        std::string perr;
        if (!load_headset_profile_from_json(cfg.custom_profile_json_path, profile_, perr)) {
            std::fprintf(stderr, "[PicoSpaceProOpenXR] Profile load warning: %s (using built-in PICO Space Pro profile)\n", perr.c_str());
        }
    }

    uint32_t ext_count = 0;
    XrResult r = xrEnumerateInstanceExtensionProperties(nullptr, 0, &ext_count, nullptr);
    if (XR_FAILED(r)) {
        out_error = "OpenXR runtime unavailable (" + xr_result_str(XR_NULL_HANDLE, r) + "). Connect PICO Space Pro via PICO Connect or Virtual Desktop.";
        return false;
    }
    std::vector<XrExtensionProperties> avail_exts(ext_count, { XR_TYPE_EXTENSION_PROPERTIES });
    r = xrEnumerateInstanceExtensionProperties(nullptr, ext_count, &ext_count, avail_exts.data());
    if (XR_FAILED(r)) {
        out_error = "Cannot list the OpenXR runtime's extensions (" + xr_result_str(XR_NULL_HANDLE, r) + ").";
        return false;
    }

    bool has_d3d11 = false;
    cylinder_supported_ = false;
    bool has_overlay = false;
    overlay_active_ = false;
    for (const auto& e : avail_exts) {
        if (std::strcmp(e.extensionName, XR_KHR_D3D11_ENABLE_EXTENSION_NAME) == 0) has_d3d11 = true;
        if (std::strcmp(e.extensionName, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME) == 0) cylinder_supported_ = true;
        if (std::strcmp(e.extensionName, XR_EXTX_OVERLAY_EXTENSION_NAME) == 0) has_overlay = true;
    }
    if (!has_d3d11) {
        out_error = "Active OpenXR runtime does not support XR_KHR_D3D11_enable.";
        return false;
    }

    std::vector<const char*> enabled_exts;
    enabled_exts.push_back(XR_KHR_D3D11_ENABLE_EXTENSION_NAME);
    if (cylinder_supported_) {
        enabled_exts.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    }
    if (has_overlay && cfg_.prefer_overlay_window) {
        enabled_exts.push_back(XR_EXTX_OVERLAY_EXTENSION_NAME);
        overlay_active_ = true;
    }

    if (!recover_hung_steamvr_if_needed(out_error)) {
        return false;
    }

    XrInstanceCreateInfo ici{ XR_TYPE_INSTANCE_CREATE_INFO };
    copy_cstr(ici.applicationInfo.applicationName, sizeof(ici.applicationInfo.applicationName), cfg.application_name.c_str());
    ici.applicationInfo.applicationVersion = 1;
    copy_cstr(ici.applicationInfo.engineName, sizeof(ici.applicationInfo.engineName), "DepthXR");
    ici.applicationInfo.engineVersion = 1;
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
    ici.enabledExtensionNames = enabled_exts.data();

    r = xrCreateInstance(&ici, &xr_instance_);
    if (XR_FAILED(r)) {
        out_error = "xrCreateInstance failed: " + xr_result_str(XR_NULL_HANDLE, r);
        return false;
    }

    XrInstanceProperties inst_props{ XR_TYPE_INSTANCE_PROPERTIES };
    if (XR_SUCCEEDED(xrGetInstanceProperties(xr_instance_, &inst_props))) {
        runtime_name_ = inst_props.runtimeName;
    } else {
        runtime_name_ = "OpenXR Runtime";
    }

    XrSystemGetInfo sgi{ XR_TYPE_SYSTEM_GET_INFO };
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    r = xrGetSystem(xr_instance_, &sgi, &xr_system_id_);
    if (XR_FAILED(r)) {
        out_error = "xrGetSystem(HMD) failed: " + xr_result_str(xr_instance_, r) + " (is PICO Space Pro connected?)";
        shutdown();
        return false;
    }

    // 4. Mandatory XR_KHR_D3D11_enable graphics requirements call
    PFN_xrGetD3D11GraphicsRequirementsKHR pfn_get_reqs = nullptr;
    r = xrGetInstanceProcAddr(xr_instance_, "xrGetD3D11GraphicsRequirementsKHR", reinterpret_cast<PFN_xrVoidFunction*>(&pfn_get_reqs));
    if (XR_FAILED(r) || !pfn_get_reqs) {
        out_error = "Failed to resolve xrGetD3D11GraphicsRequirementsKHR.";
        shutdown();
        return false;
    }
    XrGraphicsRequirementsD3D11KHR gfx_reqs{ XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR };
    r = pfn_get_reqs(xr_instance_, xr_system_id_, &gfx_reqs);
    if (XR_FAILED(r)) {
        out_error = "xrGetD3D11GraphicsRequirementsKHR failed: " + xr_result_str(xr_instance_, r);
        shutdown();
        return false;
    }

    // The game's shared eye textures live on the game's adapter, so the device cannot move to
    // the runtime's. Say which two GPUs disagree instead of retrying an opaque xrCreateSession.
    LUID device_luid{};
    const bool have_device_luid = device_adapter_luid(d3d11_device_.Get(), device_luid);
    if (have_device_luid &&
        (gfx_reqs.adapterLuid.LowPart != 0 || gfx_reqs.adapterLuid.HighPart != 0) &&
        (device_luid.LowPart != gfx_reqs.adapterLuid.LowPart ||
         device_luid.HighPart != gfx_reqs.adapterLuid.HighPart))
    {
        out_error = "Headset runtime requires GPU '" + adapter_name_for_luid(gfx_reqs.adapterLuid) +
            "' but the game renders on '" + adapter_name_for_luid(device_luid) +
            "'. Run the game on the GPU the headset is connected to.";
        shutdown();
        return false;
    }
    if (d3d11_device_->GetFeatureLevel() < gfx_reqs.minFeatureLevel) {
        out_error = "Headset runtime requires D3D feature level " + feature_level_str(gfx_reqs.minFeatureLevel) +
            " but the game's device on '" +
            (have_device_luid ? adapter_name_for_luid(device_luid) : std::string("its GPU")) +
            "' is feature level " + feature_level_str(d3d11_device_->GetFeatureLevel()) + ".";
        shutdown();
        return false;
    }

    XrGraphicsBindingD3D11KHR binding{ XR_TYPE_GRAPHICS_BINDING_D3D11_KHR };
    binding.device = d3d11_device_.Get();

    XrSessionCreateInfoOverlayEXTX overlay_ci{ XR_TYPE_SESSION_CREATE_INFO_OVERLAY_EXTX };
    overlay_ci.next = &binding;
    overlay_ci.createFlags = 0;
    overlay_ci.sessionLayersPlacement = 1;

    XrSessionCreateInfo sci{ XR_TYPE_SESSION_CREATE_INFO };
    sci.next = overlay_active_ ? static_cast<const void*>(&overlay_ci) : static_cast<const void*>(&binding);
    sci.systemId = xr_system_id_;
    r = xrCreateSession(xr_instance_, &sci, &xr_session_);
    if (XR_FAILED(r) && overlay_active_) {
        overlay_active_ = false;
        sci.next = &binding;
        r = xrCreateSession(xr_instance_, &sci, &xr_session_);
    }
    if (XR_FAILED(r)) {
        out_error = "xrCreateSession failed: " + xr_result_str(xr_instance_, r);
        shutdown();
        return false;
    }

    chosen_blend_mode_ = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    uint32_t blend_count = 0;
    if (XR_SUCCEEDED(xrEnumerateEnvironmentBlendModes(
            xr_instance_, xr_system_id_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &blend_count, nullptr)) &&
        blend_count > 0)
    {
        std::vector<XrEnvironmentBlendMode> blends(blend_count);
        if (XR_SUCCEEDED(xrEnumerateEnvironmentBlendModes(
                xr_instance_, xr_system_id_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, blend_count, &blend_count, blends.data())))
        {
            chosen_blend_mode_ = blends[0];
            if (cfg_.prefer_passthrough_blend) {
                for (auto b : blends) {
                    if (b == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) {
                        chosen_blend_mode_ = b;
                        break;
                    }
                }
            } else {
                for (auto b : blends) {
                    if (b == XR_ENVIRONMENT_BLEND_MODE_OPAQUE) {
                        chosen_blend_mode_ = b;
                        break;
                    }
                }
            }
        }
    }

    uint32_t fmt_count = 0;
    r = xrEnumerateSwapchainFormats(xr_session_, 0, &fmt_count, nullptr);
    std::vector<int64_t> fmts(fmt_count);
    if (XR_SUCCEEDED(r) && fmt_count > 0) {
        r = xrEnumerateSwapchainFormats(xr_session_, fmt_count, &fmt_count, fmts.data());
    }
    if (XR_FAILED(r)) {
        out_error = "xrEnumerateSwapchainFormats failed: " + xr_result_str(xr_instance_, r);
        shutdown();
        return false;
    }
    // The add-on always publishes R8G8B8A8_UNORM eye textures, and they reach the swapchain
    // through a plain CopyResource, so only that family can receive them.
    const int64_t preferred[] = {
        static_cast<int64_t>(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB),
        static_cast<int64_t>(DXGI_FORMAT_R8G8B8A8_UNORM)
    };
    chosen_swapchain_format_ = 0;
    for (int64_t pref : preferred) {
        if (std::find(fmts.begin(), fmts.end(), pref) != fmts.end()) {
            chosen_swapchain_format_ = pref;
            break;
        }
    }
    if (chosen_swapchain_format_ == 0) {
        std::string offered;
        for (int64_t f : fmts) {
            if (!offered.empty()) offered += ", ";
            offered += std::to_string(f);
        }
        out_error = "Active OpenXR runtime offers no R8G8B8A8 swapchain format (offered DXGI formats: " +
            (offered.empty() ? std::string("none") : offered) +
            "), so the stereo eye textures cannot be copied into it.";
        shutdown();
        return false;
    }

    XrReferenceSpaceCreateInfo rsci{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rsci.poseInReferenceSpace = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f } };
    r = xrCreateReferenceSpace(xr_session_, &rsci, &local_space_);
    if (XR_FAILED(r)) {
        out_error = "xrCreateReferenceSpace(LOCAL) failed: " + xr_result_str(xr_instance_, r);
        shutdown();
        return false;
    }

    session_state_ = XR_SESSION_STATE_IDLE;
    session_running_ = false;
    session_lost_ = false;
    session_lost_reason_.clear();
    recenter_origin_[0] = 0.0f;
    recenter_origin_[1] = 1.35f;
    recenter_origin_[2] = 0.0f;
    recenter_yaw_ = 0.0f;
    need_recenter_ = true;
    recenter_valid_ = false;
    anchored_from_placeholder_ = false;
    had_valid_input_ = false;
    valid_pose_wait_frames_ = 0;
    poll_xr_events();
    if (session_lost_) {
        out_error = session_lost_reason_;
        shutdown();
        return false;
    }

    const bool is_steamvr_rt = (runtime_name_.find("SteamVR") != std::string::npos);
    // Real-hardware verified on PICO Space Pro:
    // - Native PICO XR Runtime (PICO Connect Lab -> OpenXR) uses standard top-left D3D11 UVs (no flip needed).
    // - SteamVR OpenXR D3D11 Quad/Cylinder layers invert X/Y UVs (live toggleable via X / Y or ImGui).
    const bool auto_flip_x = resolve_flip_override(cfg_.flip_x_override, FlipOverride::Auto, is_steamvr_rt);
    const bool auto_flip_y = resolve_flip_override(cfg_.flip_y_override, FlipOverride::Auto, is_steamvr_rt);

    const char* blend_str =
        (chosen_blend_mode_ == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) ? "ALPHA_BLEND" :
        (chosen_blend_mode_ == XR_ENVIRONMENT_BLEND_MODE_ADDITIVE) ? "ADDITIVE" : "OPAQUE";

    const char* mode_str =
        !cylinder_supported_ ? "flat-floating-quad (runtime has no cylinder layer)" :
        cfg_.prefer_curved_cylinder ? "curved-cylinder" : "flat quad, curved on request";

    std::printf("[PicoSpaceProOpenXR] Connected to runtime '%s' | Mode=%s | Overlay=%s | Blend=%s | FlipX=%s | FlipY=%s | SwapEyes=%s | SwapchainFmt=%lld\n",
        runtime_name_.c_str(),
        mode_str,
        overlay_active_ ? "ON" : "off",
        blend_str,
        auto_flip_x ? "ON" : "off",
        auto_flip_y ? "ON" : "off",
        cfg_.swap_eyes ? "ON" : "off",
        static_cast<long long>(chosen_swapchain_format_));
    return true;
}

void PicoSpaceProOpenXRBackend::mark_session_lost(std::string reason) {
    if (session_lost_) return;
    session_lost_ = true;
    session_lost_reason_ = std::move(reason);
    session_running_ = false;
    std::fprintf(stderr, "[PicoSpaceProOpenXR] %s -> releasing the headset.\n", session_lost_reason_.c_str());
    std::fflush(stderr);
}

void PicoSpaceProOpenXRBackend::poll_xr_events() {
    if (xr_instance_ == XR_NULL_HANDLE) return;

    for (;;) {
        XrEventDataBuffer ev{ XR_TYPE_EVENT_DATA_BUFFER };
        const XrResult r = xrPollEvent(xr_instance_, &ev);
        if (r == XR_EVENT_UNAVAILABLE) {
            return;
        }
        if (XR_FAILED(r)) {
            mark_session_lost("xrPollEvent failed: " + xr_result_str(xr_instance_, r));
            return;
        }

        if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            mark_session_lost("OpenXR instance loss pending");
            return;
        }
        if (ev.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            continue;
        }

        const auto* sc = reinterpret_cast<const XrEventDataSessionStateChanged*>(&ev);
        session_state_ = sc->state;
        std::printf("[PicoSpaceProOpenXR] Session state -> %d\n", static_cast<int>(session_state_));
        std::fflush(stdout);

        if (session_state_ == XR_SESSION_STATE_READY && !session_running_) {
            XrSessionBeginInfo sbi{ XR_TYPE_SESSION_BEGIN_INFO };
            sbi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            const XrResult begin_r = xrBeginSession(xr_session_, &sbi);
            if (XR_SUCCEEDED(begin_r)) {
                session_running_ = true;
                need_recenter_ = true;
                valid_pose_wait_frames_ = 0;
                std::printf("[PicoSpaceProOpenXR] xrBeginSession succeeded (streaming active).\n");
                std::fflush(stdout);
            } else {
                std::fprintf(stderr, "[PicoSpaceProOpenXR] xrBeginSession failed: %s\n",
                    xr_result_str(xr_instance_, begin_r).c_str());
                std::fflush(stderr);
            }
        } else if (session_state_ == XR_SESSION_STATE_FOCUSED) {
            need_recenter_ = true;
            valid_pose_wait_frames_ = 0;
        } else if (session_state_ == XR_SESSION_STATE_STOPPING) {
            if (session_running_) {
                const XrResult end_r = xrEndSession(xr_session_);
                if (XR_FAILED(end_r)) {
                    std::fprintf(stderr, "[PicoSpaceProOpenXR] xrEndSession failed: %s\n",
                        xr_result_str(xr_instance_, end_r).c_str());
                    std::fflush(stderr);
                }
                session_running_ = false;
            }
        } else if (session_state_ == XR_SESSION_STATE_LOSS_PENDING) {
            mark_session_lost("OpenXR session loss pending");
            return;
        } else if (session_state_ == XR_SESSION_STATE_EXITING) {
            mark_session_lost("OpenXR runtime ended the session (EXITING)");
            return;
        }
    }
}

bool PicoSpaceProOpenXRBackend::ensure_swapchains(uint32_t width, uint32_t height, uint32_t src_format, std::string& out_error) {
    if (src_format != 0 &&
        typeless_family(static_cast<DXGI_FORMAT>(src_format)) !=
        typeless_family(static_cast<DXGI_FORMAT>(chosen_swapchain_format_)))
    {
        out_error = "Game eye textures are DXGI format " + std::to_string(src_format) +
            " but the OpenXR swapchain is " + std::to_string(chosen_swapchain_format_) +
            ", which cannot receive a copy of them.";
        return false;
    }

    if (left_sc_.handle != XR_NULL_HANDLE && right_sc_.handle != XR_NULL_HANDLE &&
        left_sc_.width == width && left_sc_.height == height) {
        return true;
    }

    destroy_swapchains();

    auto create_eye_sc = [&](EyeSwapchain& sc) -> bool {
        XrSwapchainCreateInfo sci{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
        sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        sci.format = chosen_swapchain_format_;
        sci.sampleCount = 1;
        sci.width = width;
        sci.height = height;
        sci.faceCount = 1;
        sci.arraySize = 1;
        sci.mipCount = 1;

        XrResult r = xrCreateSwapchain(xr_session_, &sci, &sc.handle);
        if (XR_FAILED(r)) {
            out_error = "xrCreateSwapchain failed: " + xr_result_str(xr_instance_, r);
            return false;
        }
        uint32_t img_count = 0;
        r = xrEnumerateSwapchainImages(sc.handle, 0, &img_count, nullptr);
        if (XR_FAILED(r) || img_count == 0) {
            out_error = "xrEnumerateSwapchainImages (count) failed: " + xr_result_str(xr_instance_, r);
            return false;
        }
        sc.images.assign(img_count, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
        r = xrEnumerateSwapchainImages(
            sc.handle,
            img_count,
            &img_count,
            reinterpret_cast<XrSwapchainImageBaseHeader*>(sc.images.data()));
        if (XR_FAILED(r) || img_count == 0) {
            out_error = "xrEnumerateSwapchainImages failed: " + xr_result_str(xr_instance_, r);
            return false;
        }
        sc.width = width;
        sc.height = height;
        return true;
    };

    if (!create_eye_sc(left_sc_) || !create_eye_sc(right_sc_)) {
        destroy_swapchains();
        return false;
    }
    return true;
}

void PicoSpaceProOpenXRBackend::destroy_swapchains() {
    // Destroy results are dropped on purpose: the handles go away either way and the caller has
    // nothing left to do about a failure here.
    if (left_sc_.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(left_sc_.handle);
        left_sc_.handle = XR_NULL_HANDLE;
    }
    if (right_sc_.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(right_sc_.handle);
        right_sc_.handle = XR_NULL_HANDLE;
    }
    left_sc_.images.clear();
    right_sc_.images.clear();
    left_sc_.width = left_sc_.height = 0;
    right_sc_.width = right_sc_.height = 0;
    last_copied_frame_idx_ = 0;
    swapchains_populated_ = false;
}

bool PicoSpaceProOpenXRBackend::flip_warning_ready() {
    // These two warnings sit on the per-eye copy path, so without a gate they print twice a frame.
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - last_flip_warn_tp_).count() < 5.0) return false;
    last_flip_warn_tp_ = now;
    return true;
}

bool PicoSpaceProOpenXRBackend::ensure_flip_resources(uint32_t width, uint32_t height, DXGI_FORMAT fmt) {
    if (!d3d11_device_) return false;
    if (flip_shader_failed_) return false;
    if (!flip_cs_) {
        Microsoft::WRL::ComPtr<ID3DBlob> blob, err;
        HRESULT hr = D3DCompile(
            kFlipYCsSource, std::strlen(kFlipYCsSource),
            "depthxr_flip_y.hlsl", nullptr, nullptr,
            "CS_FlipY", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            &blob, &err);
        if (FAILED(hr) || !blob) {
            // The shader source is a constant in this file, so a compile failure is permanent.
            flip_shader_failed_ = true;
            std::fprintf(stderr, "[PicoSpaceProOpenXR] Flip shader failed to compile (hr=0x%08lX): %s\n",
                static_cast<unsigned long>(hr),
                err ? static_cast<const char*>(err->GetBufferPointer()) : "no compiler output");
            std::fflush(stderr);
            return false;
        }
        hr = d3d11_device_->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &flip_cs_);
        if (FAILED(hr)) {
            flip_shader_failed_ = true;
            std::fprintf(stderr, "[PicoSpaceProOpenXR] CreateComputeShader for the flip shader failed (hr=0x%08lX).\n",
                static_cast<unsigned long>(hr));
            std::fflush(stderr);
            return false;
        }
    }
    if (!flip_cb_) {
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(FlipCBData);
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(d3d11_device_->CreateBuffer(&cbd, nullptr, &flip_cb_))) return false;
    }

    // Use non-sRGB UAV-compatible format matching src_tex
    DXGI_FORMAT uav_fmt = fmt;
    if (uav_fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) uav_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (uav_fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) uav_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (uav_fmt == DXGI_FORMAT_UNKNOWN) uav_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;

    if (flip_temp_tex_ && flip_temp_uav_ && flip_w_ == width && flip_h_ == height && flip_fmt_ == uav_fmt) {
        return true;
    }

    flip_temp_uav_.Reset();
    flip_temp_tex_.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = uav_fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(d3d11_device_->CreateTexture2D(&td, nullptr, &flip_temp_tex_))) return false;

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = uav_fmt;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(d3d11_device_->CreateUnorderedAccessView(flip_temp_tex_.Get(), &uavd, &flip_temp_uav_))) {
        flip_temp_tex_.Reset();
        return false;
    }
    flip_w_ = width;
    flip_h_ = height;
    flip_fmt_ = uav_fmt;
    return true;
}

void PicoSpaceProOpenXRBackend::destroy_flip_resources() {
    flip_temp_uav_.Reset();
    flip_temp_tex_.Reset();
    flip_cb_.Reset();
    flip_cs_.Reset();
    flip_w_ = flip_h_ = 0;
    flip_fmt_ = DXGI_FORMAT_UNKNOWN;
}

bool PicoSpaceProOpenXRBackend::copy_into_swapchain(EyeSwapchain& sc, ID3D11Texture2D* src_tex, bool flip_x, bool flip_y) {
    if (!src_tex || sc.handle == XR_NULL_HANDLE) return false;

    uint32_t img_idx = 0;
    XrSwapchainImageAcquireInfo ai{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    if (XR_FAILED(xrAcquireSwapchainImage(sc.handle, &ai, &img_idx))) return false;

    XrSwapchainImageWaitInfo wi{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrWaitSwapchainImage(sc.handle, &wi))) {
        // Best-effort release so the image does not stay acquired; there is no recovery if it
        // fails as well.
        XrSwapchainImageReleaseInfo ri{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        xrReleaseSwapchainImage(sc.handle, &ri);
        return false;
    }

    ID3D11Texture2D* dst_tex = sc.images[img_idx].texture;
    if (dst_tex) {
        bool flipped = false;
        if (flip_x || flip_y) {
            D3D11_TEXTURE2D_DESC src_desc{};
            src_tex->GetDesc(&src_desc);
            if ((src_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
                ensure_flip_resources(src_desc.Width, src_desc.Height, src_desc.Format))
            {
                D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
                srvd.Format = flip_fmt_;
                srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srvd.Texture2D.MipLevels = 1;
                Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> src_srv;
                if (SUCCEEDED(d3d11_device_->CreateShaderResourceView(src_tex, &srvd, &src_srv))) {
                    FlipCBData cb{ src_desc.Width, src_desc.Height, flip_x ? 1u : 0u, flip_y ? 1u : 0u };
                    d3d11_context_->UpdateSubresource(flip_cb_.Get(), 0, nullptr, &cb, 0, 0);

                    ID3D11Buffer* cbs[1] = { flip_cb_.Get() };
                    ID3D11ShaderResourceView* srvs[1] = { src_srv.Get() };
                    ID3D11UnorderedAccessView* uavs[1] = { flip_temp_uav_.Get() };
                    d3d11_context_->CSSetShader(flip_cs_.Get(), nullptr, 0);
                    d3d11_context_->CSSetConstantBuffers(0, 1, cbs);
                    d3d11_context_->CSSetShaderResources(0, 1, srvs);
                    d3d11_context_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                    d3d11_context_->Dispatch((src_desc.Width + 15u) / 16u, (src_desc.Height + 15u) / 16u, 1u);

                    ID3D11ShaderResourceView* null_srv[1] = { nullptr };
                    ID3D11UnorderedAccessView* null_uav[1] = { nullptr };
                    d3d11_context_->CSSetShaderResources(0, 1, null_srv);
                    d3d11_context_->CSSetUnorderedAccessViews(0, 1, null_uav, nullptr);
                    d3d11_context_->CSSetShader(nullptr, nullptr, 0);

                    d3d11_context_->CopyResource(dst_tex, flip_temp_tex_.Get());
                    flipped = true;
                } else if (flip_warning_ready()) {
                    std::fprintf(stderr, "[PicoSpaceProOpenXR] WARNING: CreateShaderResourceView failed for Flip (fmt=%u)\n",
                        static_cast<unsigned>(flip_fmt_));
                }
            } else if (flip_warning_ready()) {
                std::fprintf(stderr, "[PicoSpaceProOpenXR] WARNING: Flip skipped (bind=0x%X, size=%ux%u, fmt=%u)\n",
                    src_desc.BindFlags, src_desc.Width, src_desc.Height, static_cast<unsigned>(src_desc.Format));
            }
        }
        if (!flipped) {
            d3d11_context_->CopyResource(dst_tex, src_tex);
        }
    }

    XrSwapchainImageReleaseInfo ri{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    return XR_SUCCEEDED(xrReleaseSwapchainImage(sc.handle, &ri));
}

bool PicoSpaceProOpenXRBackend::submit_stereo_frame(
    const StereoFrameInput& frame,
    HeadsetTelemetry& out_telemetry)
{
    out_telemetry = {};
    out_telemetry.runtime_name = runtime_name_;
    out_telemetry.display_refresh_hz = profile_.caps.preferred_refresh_hz;

    if (xr_session_ == XR_NULL_HANDLE) {
        out_telemetry.status_message = "OpenXR session not initialized";
        return false;
    }

    poll_xr_events();
    if (session_lost_) {
        out_telemetry.connected = false;
        out_telemetry.session_active = false;
        out_telemetry.status_message = session_lost_reason_;
        return false;
    }
    out_telemetry.connected = (xr_session_ != XR_NULL_HANDLE);
    out_telemetry.session_active = session_running_;

    if (!session_running_) {
        out_telemetry.status_message = "Waiting for PICO Space Pro OpenXR session to become READY...";
        return true;
    }

    const bool has_valid_input = (frame.left_texture != nullptr && frame.right_texture != nullptr && frame.width > 0 && frame.height > 0);
    if (has_valid_input && !had_valid_input_) {
        need_recenter_ = true;
        valid_pose_wait_frames_ = 0;
    }
    had_valid_input_ = has_valid_input;

    bool swapchains_ready = true;
    if (has_valid_input) {
        std::string sc_err;
        if (!ensure_swapchains(frame.width, frame.height, frame.dxgi_format, sc_err)) {
            // A runtime that rejects this size or format will reject it again, so dropping the
            // session here would only flip the headset in and out. The session stays up and the
            // frame is skipped.
            swapchains_ready = false;
            if (sc_err != swapchain_error_) {
                swapchain_error_ = sc_err;
                std::fprintf(stderr, "[PicoSpaceProOpenXR] %s\n", sc_err.c_str());
                std::fflush(stderr);
            }
        } else {
            swapchain_error_.clear();
        }
    }
    const bool render_eyes = has_valid_input && swapchains_ready;

    XrFrameWaitInfo fwi{ XR_TYPE_FRAME_WAIT_INFO };
    XrFrameState fs{ XR_TYPE_FRAME_STATE };
    if (XR_FAILED(xrWaitFrame(xr_session_, &fwi, &fs))) {
        out_telemetry.status_message = "xrWaitFrame failed";
        return false;
    }

    XrFrameBeginInfo fbi{ XR_TYPE_FRAME_BEGIN_INFO };
    if (XR_FAILED(xrBeginFrame(xr_session_, &fbi))) {
        out_telemetry.status_message = "xrBeginFrame failed";
        return false;
    }

    if (fs.predictedDisplayTime > 0) {
        XrViewLocateInfo vli{ XR_TYPE_VIEW_LOCATE_INFO };
        vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        vli.displayTime = fs.predictedDisplayTime;
        vli.space = local_space_;

        XrViewState vs{ XR_TYPE_VIEW_STATE };
        XrView views[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
        uint32_t view_count = 0;
        if (XR_SUCCEEDED(xrLocateViews(xr_session_, &vli, &vs, 2, &view_count, views)) && view_count == 2) {
            const bool pos_valid = (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) != 0;
            const bool ori_valid = (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) != 0;

            const auto& pl = views[0].pose.position;
            const auto& pr = views[1].pose.position;
            const float dx = pr.x - pl.x;
            const float dy = pr.y - pl.y;
            const float dz = pr.z - pl.z;
            const float ipd_m = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (ipd_m > 0.04f && ipd_m < 0.09f) {
                out_telemetry.measured_ipd_mm = ipd_m * 1000.0f;
            }

            const float cx = 0.5f * (pl.x + pr.x);
            const float cy = 0.5f * (pl.y + pr.y);
            const float cz = 0.5f * (pl.z + pr.z);
            const auto& q = views[0].pose.orientation;
            const bool is_identity_ori = (std::fabs(q.x) < 1e-4f && std::fabs(q.y) < 1e-4f && std::fabs(q.z) < 1e-4f);
            const bool is_placeholder_pose = (std::fabs(cx) < 1e-4f && std::fabs(cz) < 1e-4f && is_identity_ori);

            // If we provisionally anchored on a startup placeholder pose (e.g. PICO's (0,-0.87,0) before
            // the first real 6DoF packet arrives), automatically re-anchor the instant real tracking arrives!
            if (anchored_from_placeholder_ && pos_valid && !is_placeholder_pose) {
                need_recenter_ = true;
                valid_pose_wait_frames_ = 0;
            }

            if (need_recenter_ && pos_valid) {
                const bool focused = (session_state_ == XR_SESSION_STATE_FOCUSED);
                if (focused) {
                    valid_pose_wait_frames_ += 1;
                }
                // Wait for real non-placeholder 6DoF pose in FOCUSED state (fallback after 90 frames for mock loopback)
                if (focused && (!is_placeholder_pose || valid_pose_wait_frames_ > 90)) {
                    recenter_origin_[0] = cx;
                    recenter_origin_[1] = cy;
                    recenter_origin_[2] = cz;
                    if (ori_valid) {
                        const float fx = -2.0f * (q.x * q.z + q.w * q.y);
                        const float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
                        const float flen = std::sqrt(fx * fx + fz * fz);
                        if (flen > 0.05f) {
                            recenter_yaw_ = std::atan2(-fx, -fz);
                        }
                    }
                    need_recenter_ = false;
                    recenter_valid_ = true;
                    anchored_from_placeholder_ = is_placeholder_pose;
                    valid_pose_wait_frames_ = 0;
                    const float yaw_deg = recenter_yaw_ * 57.2957795f;
                    std::printf("[PicoSpaceProOpenXR] Anchored screen at eye-level pos=(%.2f, %.2f, %.2f)m yaw=%.1f deg%s\n",
                        cx, cy, cz, yaw_deg, is_placeholder_pose ? " (provisional, waiting for 6DoF)" : "");
                    std::fflush(stdout);
                }
            }

            if (cfg_.enable_pose_feedback && recenter_valid_) {
                const float ox = cx - recenter_origin_[0];
                const float oy = cy - recenter_origin_[1];
                const float oz = cz - recenter_origin_[2];
                const float cyaw = std::cos(recenter_yaw_);
                const float syaw = std::sin(recenter_yaw_);
                out_telemetry.head_offset_m[0] = ox * cyaw - oz * syaw;
                out_telemetry.head_offset_m[1] = oy;
                out_telemetry.head_offset_m[2] = ox * syaw + oz * cyaw;
                out_telemetry.head_quat[0] = views[0].pose.orientation.x;
                out_telemetry.head_quat[1] = views[0].pose.orientation.y;
                out_telemetry.head_quat[2] = views[0].pose.orientation.z;
                out_telemetry.head_quat[3] = views[0].pose.orientation.w;
            }
        }
    }

    std::vector<const XrCompositionLayerBaseHeader*> layers;
    XrCompositionLayerQuad quad_l{ XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerQuad quad_r{ XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerCylinderKHR cyl_l{ XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };
    XrCompositionLayerCylinderKHR cyl_r{ XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };

    const bool use_cyl = cylinder_supported_ &&
        (cfg_.prefer_curved_cylinder || frame.screen.use_curved_screen);
    const bool is_steamvr_rt = (runtime_name_.find("SteamVR") != std::string::npos);
    const bool flip_x = resolve_flip_override(frame.screen.flip_x_override, cfg_.flip_x_override, is_steamvr_rt);
    const bool flip_y = resolve_flip_override(frame.screen.flip_y_override, cfg_.flip_y_override, is_steamvr_rt);
    const bool swap_eyes = (frame.screen.swap_eyes != cfg_.swap_eyes);
    out_telemetry.effective_flip_x = flip_x;
    out_telemetry.effective_flip_y = flip_y;

    if (fs.shouldRender && render_eyes) {
        ID3D11Texture2D* src_left = swap_eyes ? frame.right_texture : frame.left_texture;
        ID3D11Texture2D* src_right = swap_eyes ? frame.left_texture : frame.right_texture;

        bool ready_to_present = swapchains_populated_;
        if (!swapchains_populated_ ||
            frame.frame_index != last_copied_frame_idx_ ||
            flip_x != last_copied_flip_x_ ||
            flip_y != last_copied_flip_y_ ||
            swap_eyes != last_copied_swap_eyes_)
        {
            if (copy_into_swapchain(left_sc_, src_left, flip_x, flip_y) &&
                copy_into_swapchain(right_sc_, src_right, flip_x, flip_y))
            {
                // Flush GPU copy immediately before xrEndFrame so PICO Streaming NVENC has zero batching wait
                d3d11_context_->Flush();
                last_copied_frame_idx_ = frame.frame_index;
                last_copied_flip_x_ = flip_x;
                last_copied_flip_y_ = flip_y;
                last_copied_swap_eyes_ = swap_eyes;
                swapchains_populated_ = true;
                ready_to_present = true;
            }
        }
        if (ready_to_present)
        {
            const float aspect = static_cast<float>(frame.width) / std::max<float>(static_cast<float>(frame.height), 1.0f);
            const float screen_w = std::clamp(frame.screen.width_m, 0.8f, 6.0f);
            const float screen_h = screen_w / std::max(aspect, 0.25f);
            const float dist = std::clamp(frame.screen.distance_m, 0.8f, 8.0f);
            const float height_off = std::clamp(frame.screen.height_offset_m, -1.5f, 1.5f);
            const XrRect2Di full_rect{ { 0, 0 }, { static_cast<int32_t>(frame.width), static_cast<int32_t>(frame.height) } };

            const float fwd_x = -std::sin(recenter_yaw_);
            const float fwd_z = -std::cos(recenter_yaw_);
            const XrQuaternionf q_yaw{ 0.0f, std::sin(recenter_yaw_ * 0.5f), 0.0f, std::cos(recenter_yaw_ * 0.5f) };

            if (use_cyl) {
                // radius * centralAngle is the physical screen width, so the radius is what
                // gets clamped. Clamping the angle instead would resize the screen.
                const float min_radius = std::max(1.2f, screen_w / 2.2f);
                const float max_radius = std::max(min_radius, std::min(12.0f, screen_w / 0.25f));
                const float radius = std::clamp(frame.screen.curve_radius_m, min_radius, max_radius);
                const float central_angle = screen_w / radius;
                const XrPosef cyl_pose{
                    q_yaw,
                    { recenter_origin_[0] + fwd_x * (dist - radius),
                      recenter_origin_[1] + height_off,
                      recenter_origin_[2] + fwd_z * (dist - radius) }
                };

                cyl_l.layerFlags = 0;
                cyl_l.space = local_space_;
                cyl_l.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
                cyl_l.subImage = { left_sc_.handle, full_rect, 0 };
                cyl_l.pose = cyl_pose;
                cyl_l.radius = radius;
                cyl_l.centralAngle = central_angle;
                cyl_l.aspectRatio = aspect;

                cyl_r = cyl_l;
                cyl_r.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;
                cyl_r.subImage = { right_sc_.handle, full_rect, 0 };

                layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cyl_l));
                layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cyl_r));
            } else {
                const XrPosef quad_pose{
                    q_yaw,
                    { recenter_origin_[0] + fwd_x * dist,
                      recenter_origin_[1] + height_off,
                      recenter_origin_[2] + fwd_z * dist }
                };

                quad_l.layerFlags = 0;
                quad_l.space = local_space_;
                quad_l.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
                quad_l.subImage = { left_sc_.handle, full_rect, 0 };
                quad_l.pose = quad_pose;
                quad_l.size = { screen_w, screen_h };

                quad_r = quad_l;
                quad_r.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;
                quad_r.subImage = { right_sc_.handle, full_rect, 0 };

                layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_l));
                layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_r));
            }
        }
    }

    XrFrameEndInfo fei{ XR_TYPE_FRAME_END_INFO };
    fei.displayTime = fs.predictedDisplayTime;
    fei.environmentBlendMode = chosen_blend_mode_;
    fei.layerCount = static_cast<uint32_t>(layers.size());
    fei.layers = layers.empty() ? nullptr : layers.data();

    const XrResult end_r = xrEndFrame(xr_session_, &fei);
    if (XR_FAILED(end_r)) {
        out_telemetry.status_message = "xrEndFrame failed: " + xr_result_str(xr_instance_, end_r);
        return false;
    }

    const auto now_tp = std::chrono::steady_clock::now();
    const float dt = std::chrono::duration<float, std::milli>(now_tp - last_submit_tp_).count();
    last_submit_tp_ = now_tp;
    if (dt > 0.1f && dt < 500.0f) {
        smoothed_frame_ms_ = smoothed_frame_ms_ * 0.9f + dt * 0.1f;
    }
    out_telemetry.frame_time_ms = smoothed_frame_ms_;
    if (fs.predictedDisplayPeriod > 0) {
        out_telemetry.display_refresh_hz = 1e9f / static_cast<float>(fs.predictedDisplayPeriod);
    }
    if (!swapchains_ready) {
        out_telemetry.status_message = swapchain_error_;
    } else {
        out_telemetry.status_message = use_cyl
            ? "Streaming Stereo Cylinder Layer to PICO Space Pro"
            : "Streaming Stereo Quad Layer to PICO Space Pro";
    }
    return true;
}

void PicoSpaceProOpenXRBackend::recenter() {
    need_recenter_ = true;
    valid_pose_wait_frames_ = 0;
}

void PicoSpaceProOpenXRBackend::shutdown() {
    destroy_flip_resources();
    destroy_swapchains();
    if (local_space_ != XR_NULL_HANDLE) {
        xrDestroySpace(local_space_);
        local_space_ = XR_NULL_HANDLE;
    }
    if (xr_session_ != XR_NULL_HANDLE) {
        if (session_running_) {
            xrEndSession(xr_session_);
            session_running_ = false;
        }
        xrDestroySession(xr_session_);
        xr_session_ = XR_NULL_HANDLE;
    }
    if (xr_instance_ != XR_NULL_HANDLE) {
        xrDestroyInstance(xr_instance_);
        xr_instance_ = XR_NULL_HANDLE;
    }
    session_state_ = XR_SESSION_STATE_UNKNOWN;
    session_lost_ = false;
    session_lost_reason_.clear();
    xr_system_id_ = XR_NULL_SYSTEM_ID;
    d3d11_device_ = nullptr;
    d3d11_context_ = nullptr;
}

}
