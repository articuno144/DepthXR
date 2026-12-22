#include "ipc_consumer.hpp"

#include <depthxr/gpu_sync.hpp>

#include <dxgi1_4.h>

#include <algorithm>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace depthxr {

namespace {

constexpr uint64_t kRetryIntervalMs = 500;

bool too_soon_to_retry(uint64_t failed_key, uint64_t failed_at_ms, uint64_t key, uint64_t now) noexcept {
    return failed_at_ms != 0 && failed_key == key && (now - failed_at_ms) < kRetryIntervalMs;
}

}

bool IpcConsumer::initialize() {
    if (!shm_.create_or_open(instance_object_name(kIpcSharedMemoryName).c_str())) {
        return false;
    }
    auto& h = shm_.get()->host;
    h.magic = kIpcMagic;
    h.protocol_version = kIpcProtocolVersion;
    h.headset_connected.store(0, std::memory_order_release);
    h.host_heartbeat_ms.store(now_ms(), std::memory_order_release);
    last_recenter_seq_ = h.recenter_seq.load(std::memory_order_acquire);
    last_reconnect_seq_ = h.reconnect_seq.load(std::memory_order_acquire);
    return true;
}

void IpcConsumer::shutdown() {
    if (shm_) {
        auto& h = shm_.get()->host;
        h.headset_connected.store(0, std::memory_order_release);
        h.host_heartbeat_ms.store(0, std::memory_order_release);
        shm_.close();
    }
    watched_process_.reset();
    watched_pid_ = 0;
    release_device();
}

bool IpcConsumer::ensure_default_device() {
    return device_ || create_device(nullptr);
}

uint32_t IpcConsumer::live_producer_pid() {
    if (!shm_) return 0;
    const auto& a = shm_.get()->addon;
    if (!speaks_this_protocol(a)) return 0;

    const uint32_t pid = a.producer_pid.load(std::memory_order_acquire);
    if (pid != watched_pid_) {
        watched_pid_ = pid;
        watched_process_.reset(pid != 0 ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr);
    }
    if (pid == 0) return 0;
    // Without a handle the process is gone, or it runs elevated and cannot be opened from here.
    // Its heartbeat tells the two apart.
    const bool alive = watched_process_
        ? WaitForSingleObject(watched_process_.get(), 0) == WAIT_TIMEOUT
        : heartbeat_is_fresh(a.producer_heartbeat_ms.load(std::memory_order_acquire), now_ms());
    return alive ? pid : 0;
}

bool IpcConsumer::create_device(IDXGIAdapter* adapter) {
    release_device();

    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(
            adapter,
            adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &device,
            nullptr,
            &context))) {
        return false;
    }

    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> device_adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(device.As(&dxgi_device)) ||
        FAILED(dxgi_device->GetAdapter(&device_adapter)) ||
        FAILED(device_adapter->GetDesc(&desc))) {
        return false;
    }

    // Keeps the copy into the headset swapchain from queueing behind a game that saturates the GPU.
    dxgi_device->SetGPUThreadPriority(7);

    device_ = device;
    context_ = context;
    device_.As(&device1_);
    device_.As(&device5_);
    device_luid_ = { desc.AdapterLuid.LowPart, desc.AdapterLuid.HighPart };
    return true;
}

void IpcConsumer::release_device() {
    release_shared_resources();
    context_.Reset();
    device5_.Reset();
    device1_.Reset();
    device_.Reset();
    device_luid_ = {};
}

void IpcConsumer::release_shared_resources() {
    if (shared_left_[0]) finish_gpu_work(context_.Get());
    for (uint32_t i = 0; i < kRingSlots; ++i) {
        shared_left_[i].Reset();
        shared_right_[i].Reset();
    }
    shared_fence_.Reset();
    opened_pid_ = 0;
    opened_generation_ = 0;
    first_frame_ = 0;
}

bool IpcConsumer::open_shared_resources(
    const AddonToHostBlock& addon, uint32_t pid, uint32_t generation, bool log_failure)
{
    if (!device1_) return false;

    uint64_t left_handles[kRingSlots];
    uint64_t right_handles[kRingSlots];
    for (uint32_t i = 0; i < kRingSlots; ++i) {
        left_handles[i] = addon.left_tex_handles[i];
        right_handles[i] = addon.right_tex_handles[i];
    }
    const uint64_t fence_handle = addon.fence_handle;
    const uint64_t first_frame = addon.first_frame_index;
    if (addon.generation.load(std::memory_order_acquire) != generation ||
        addon.producer_pid.load(std::memory_order_acquire) != pid) {
        return false;
    }

    ComPtr<ID3D11Texture2D> left[kRingSlots];
    ComPtr<ID3D11Texture2D> right[kRingSlots];
    for (uint32_t i = 0; i < kRingSlots; ++i) {
        UniqueHandle local_l, local_r;
        DWORD err = 0;
        if (!duplicate_handle_from_process(pid, left_handles[i], local_l, &err) ||
            !duplicate_handle_from_process(pid, right_handles[i], local_r, &err)) {
            if (log_failure) {
                std::fprintf(stderr,
                    "[DepthXRHost] Cannot reach the game's shared textures (pid %u, DuplicateHandle error %lu).%s\n",
                    pid, err,
                    err == ERROR_ACCESS_DENIED
                        ? " If the game runs as administrator, start DepthXRHost as administrator too."
                        : "");
            }
            return false;
        }

        HRESULT hr = device1_->OpenSharedResource1(local_l.get(), IID_PPV_ARGS(&left[i]));
        if (SUCCEEDED(hr)) {
            hr = device1_->OpenSharedResource1(local_r.get(), IID_PPV_ARGS(&right[i]));
        }
        if (FAILED(hr)) {
            if (log_failure) {
                std::fprintf(stderr, "[DepthXRHost] OpenSharedResource1 failed for ring slot %u (0x%08lX).\n",
                    i, static_cast<unsigned long>(hr));
            }
            return false;
        }
    }

    ComPtr<ID3D11Fence> fence;
    if (device5_ && fence_handle != 0) {
        UniqueHandle local_fence;
        if (duplicate_handle_from_process(pid, fence_handle, local_fence)) {
            device5_->OpenSharedFence(local_fence.get(), IID_PPV_ARGS(&fence));
        }
    }
    if (!fence) {
        std::fprintf(stderr,
            "[DepthXRHost] No shared GPU fence with this game. Frames are shown one behind and may tear.\n");
    }

    D3D11_TEXTURE2D_DESC desc{};
    left[0]->GetDesc(&desc);

    release_shared_resources();
    for (uint32_t i = 0; i < kRingSlots; ++i) {
        shared_left_[i] = left[i];
        shared_right_[i] = right[i];
    }
    shared_fence_ = fence;
    opened_pid_ = pid;
    opened_generation_ = generation;
    first_frame_ = first_frame;
    eye_width_ = desc.Width;
    eye_height_ = desc.Height;
    eye_format_ = static_cast<uint32_t>(desc.Format);
    return true;
}

void IpcConsumer::report_incompatible_addon(const AddonToHostBlock& addon) {
    if (addon.magic != kIpcMagic || addon.protocol_version == reported_protocol_) {
        return;
    }
    reported_protocol_ = addon.protocol_version;
    std::fprintf(stderr,
        "[DepthXRHost] The DepthXR add-on in the running game speaks IPC protocol %u, this host speaks %u. "
        "They come from different releases. Install the add-on of this release into that game again.\n",
        addon.protocol_version, kIpcProtocolVersion);
}

bool IpcConsumer::poll_frame(
    StereoFrameInput& out_frame,
    ConsumedGameInfo& out_info,
    bool& out_recenter_requested,
    bool& out_reconnect_requested,
    bool& out_device_changed)
{
    out_recenter_requested = false;
    out_reconnect_requested = false;
    out_device_changed = false;
    out_info = {};

    if (!shm_) return false;
    auto& a = shm_.get()->addon;
    auto& h = shm_.get()->host;

    // The add-on takes a host for broken once this goes stale, so it is kept fresh on every
    // pass of the host's loop, whatever the host is waiting for.
    h.host_heartbeat_ms.store(now_ms(), std::memory_order_release);

    const uint32_t cur_rec = h.recenter_seq.load(std::memory_order_acquire);
    if (cur_rec != last_recenter_seq_) {
        last_recenter_seq_ = cur_rec;
        out_recenter_requested = true;
    }
    const uint32_t cur_reconn = h.reconnect_seq.load(std::memory_order_acquire);
    if (cur_reconn != last_reconnect_seq_) {
        last_reconnect_seq_ = cur_reconn;
        out_reconnect_requested = true;
    }

    if (!speaks_this_protocol(a)) {
        report_incompatible_addon(a);
        return false;
    }

    const uint64_t now = now_ms();
    if (!heartbeat_is_fresh(a.producer_heartbeat_ms.load(std::memory_order_acquire), now)) {
        release_shared_resources();
        return false;
    }
    if (a.stereo_active.load(std::memory_order_acquire) == 0) {
        return false;
    }

    const uint32_t pid = a.producer_pid.load(std::memory_order_acquire);
    const uint32_t generation = a.generation.load(std::memory_order_acquire);
    if (pid == 0 || generation == 0) {
        return false;
    }

    if (device_) {
        const HRESULT removed = device_->GetDeviceRemovedReason();
        if (FAILED(removed)) {
            std::fprintf(stderr, "[DepthXRHost] The GPU device was removed (0x%08lX). Creating a new one.\n",
                static_cast<unsigned long>(removed));
            release_device();
        }
    }

    const Luid wanted{ a.adapter_luid_low, a.adapter_luid_high };
    if (!device_ || !(device_luid_ == wanted)) {
        const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(wanted.high)) << 32) | wanted.low;
        if (too_soon_to_retry(failed_device_.key, failed_device_.at_ms, key, now)) {
            return false;
        }
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            factory->EnumAdapterByLuid(LUID{ wanted.low, wanted.high }, IID_PPV_ARGS(&adapter));
        }
        if (!adapter || !create_device(adapter.Get())) {
            if (failed_device_.at_ms == 0 || failed_device_.key != key) {
                std::fprintf(stderr,
                    "[DepthXRHost] Cannot create a D3D11 device on the game's GPU (adapter LUID %08lX:%08lX)%s\n",
                    static_cast<unsigned long>(wanted.high), static_cast<unsigned long>(wanted.low),
                    adapter ? "." : ": this process does not see that adapter.");
            }
            failed_device_ = { key, now };
            return false;
        }
        failed_device_ = {};
        out_device_changed = true;
    }

    if (opened_pid_ != pid || opened_generation_ != generation) {
        const uint64_t key = (static_cast<uint64_t>(pid) << 32) | generation;
        if (too_soon_to_retry(failed_open_.key, failed_open_.at_ms, key, now)) {
            return false;
        }
        const bool first_failure = (failed_open_.at_ms == 0 || failed_open_.key != key);
        if (!open_shared_resources(a, pid, generation, first_failure)) {
            release_shared_resources();
            failed_open_ = { key, now };
            return false;
        }
        failed_open_ = {};
    }

    const uint64_t latest = a.latest_frame_index.load(std::memory_order_acquire);
    uint64_t target = latest;
    if (shared_fence_) {
        target = std::min(latest, shared_fence_->GetCompletedValue());
    } else if (latest > first_frame_) {
        target = latest - 1;
    }
    if (target == 0 || target < first_frame_) {
        return false;
    }

    const uint32_t slot = static_cast<uint32_t>(target % kRingSlots);
    out_frame.left_texture = shared_left_[slot].Get();
    out_frame.right_texture = shared_right_[slot].Get();
    out_frame.width = eye_width_;
    out_frame.height = eye_height_;
    out_frame.dxgi_format = eye_format_;
    out_frame.frame_index = target;
    out_frame.screen.distance_m = limits::screen_distance_m.clamp(a.screen_distance_m);
    out_frame.screen.width_m = limits::screen_width_m.clamp(a.screen_width_m);
    out_frame.screen.height_offset_m = limits::screen_height_offset_m.clamp(a.screen_height_offset_m);
    out_frame.screen.curve_radius_m = limits::screen_curve_radius_m.clamp(a.screen_curve_radius_m);
    out_frame.screen.use_curved_screen = (a.use_curved_screen != 0);
    out_frame.screen.flip_x_override = to_flip_override(a.xr_flip_x);
    out_frame.screen.flip_y_override = to_flip_override(a.xr_flip_y);
    out_frame.screen.swap_eyes = (a.xr_swap_eyes != 0);

    out_info.api = static_cast<GraphicsApi>(a.graphics_api);
    out_info.has_valid_depth = (a.has_valid_depth != 0);
    out_info.game_fps = a.game_fps;
    out_info.addon_cpu_ms = a.addon_cpu_ms;
    out_info.game_exe = read_cstr(a.game_exe_name);
    out_info.depth_status = read_cstr(a.depth_status_text);

    return true;
}

void IpcConsumer::publish_host_telemetry(
    const std::string& backend_name,
    const HeadsetTelemetry& telemetry)
{
    if (!shm_) return;
    auto& h = shm_.get()->host;
    h.headset_connected.store(telemetry.connected ? 1u : 0u, std::memory_order_relaxed);
    for (int i = 0; i < 3; ++i) h.head_offset_m[i] = telemetry.head_offset_m[i];
    h.measured_ipd_mm = telemetry.measured_ipd_mm;
    h.xr_fps = (telemetry.frame_time_ms > 0.05f) ? (1000.0f / telemetry.frame_time_ms) : telemetry.display_refresh_hz;
    h.xr_frame_time_ms = telemetry.frame_time_ms;
    copy_cstr(h.backend_name, sizeof(h.backend_name), backend_name.c_str());
    copy_cstr(h.runtime_name, sizeof(h.runtime_name), telemetry.runtime_name.c_str());
    copy_cstr(h.status_message, sizeof(h.status_message), telemetry.status_message.c_str());
    h.host_heartbeat_ms.store(now_ms(), std::memory_order_release);
}

}
