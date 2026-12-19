#include "ipc_consumer.hpp"

#include <dxgi1_4.h>

#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace depthxr {

bool IpcConsumer::initialize() {
    bool created = false;
    if (!shm_.create_or_open(kIpcSharedMemoryName, &created)) {
        return false;
    }
    auto& h = shm_.get()->host;
    h.host_pid.store(GetCurrentProcessId(), std::memory_order_release);
    h.host_heartbeat_ms.store(now_ms(), std::memory_order_release);
    h.headset_connected.store(0, std::memory_order_release);
    h.session_active.store(0, std::memory_order_release);
    last_recenter_seq_ = h.recenter_seq.load(std::memory_order_acquire);
    last_reconnect_seq_ = h.reconnect_seq.load(std::memory_order_acquire);
    return true;
}

void IpcConsumer::shutdown() {
    if (shm_) {
        auto& h = shm_.get()->host;
        h.headset_connected.store(0, std::memory_order_release);
        h.session_active.store(0, std::memory_order_release);
        h.host_heartbeat_ms.store(0, std::memory_order_release);
        h.host_pid.store(0, std::memory_order_release);
        shm_.close();
    }
    release_shared_resources();
    context4_.Reset();
    context_.Reset();
    device5_.Reset();
    device1_.Reset();
    device_.Reset();
    has_device_luid_ = false;
}

bool IpcConsumer::ensure_default_device() {
    if (device_) return true;
    return create_device_for_luid(0, 0);
}

bool IpcConsumer::is_producer_alive() const {
    if (!shm_) return false;
    const auto& a = shm_.get()->addon;
    if (a.magic != kIpcMagic || a.protocol_version != kIpcProtocolVersion) return false;

    const uint32_t pid = a.producer_pid.load(std::memory_order_acquire);
    const uint64_t hb = a.producer_heartbeat_ms.load(std::memory_order_acquire);
    if (pid == 0 || hb == 0) return false;

    HANDLE h_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h_proc) {
        DWORD exit_code = 0;
        const bool got = (GetExitCodeProcess(h_proc, &exit_code) != FALSE);
        CloseHandle(h_proc);
        if (got && exit_code != STILL_ACTIVE) {
            return false;
        }
    }

    const uint64_t now = now_ms();
    return (now >= hb && (now - hb) < 8000);
}

bool IpcConsumer::create_device_for_luid(uint32_t luid_low, int32_t luid_high) {
    if (device_ && has_device_luid_ && current_luid_low_ == luid_low && current_luid_high_ == luid_high) {
        return true;
    }

    release_shared_resources();
    context4_.Reset();
    context_.Reset();
    device5_.Reset();
    device1_.Reset();
    device_.Reset();

    ComPtr<IDXGIAdapter> target_adapter;
    if (luid_low != 0 || luid_high != 0) {
        ComPtr<IDXGIFactory4> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            LUID luid{};
            luid.LowPart = luid_low;
            luid.HighPart = luid_high;
            factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&target_adapter));
        }
    }

    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    const D3D_DRIVER_TYPE driver_type = target_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    HRESULT hr = D3D11CreateDevice(
        target_adapter.Get(),
        driver_type,
        nullptr,
        flags,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &device_,
        nullptr,
        &context_);
    if (FAILED(hr)) {
        return false;
    }

    device_.As(&device1_);
    device_.As(&device5_);
    context_.As(&context4_);

    ComPtr<IDXGIDevice> dxgi_dev;
    if (SUCCEEDED(device_.As(&dxgi_dev))) {
        // Request maximum WDDM GPU scheduling priority (like SteamVR / Virtual Desktop) so
        // VR swapchain submission never starves behind a 98%-loaded 4K game GPU queue!
        dxgi_dev->SetGPUThreadPriority(7);

        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter))) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                current_luid_low_ = desc.AdapterLuid.LowPart;
                current_luid_high_ = desc.AdapterLuid.HighPart;
                has_device_luid_ = true;
            }
        }
    }
    return true;
}

void IpcConsumer::release_shared_resources() {
    for (uint32_t i = 0; i < kRingSlots; ++i) {
        shared_left_[i].Reset();
        shared_right_[i].Reset();
    }
    shared_fence_.Reset();
    opened_pid_ = 0;
    opened_generation_ = 0;
    last_consumed_frame_ = 0;
}

bool IpcConsumer::open_shared_resources(const AddonToHostBlock& addon) {
    release_shared_resources();
    if (!device1_) return false;

    const uint32_t pid = addon.producer_pid.load(std::memory_order_acquire);
    const uint32_t gen = addon.generation.load(std::memory_order_acquire);
    if (pid == 0 || gen == 0) return false;

    for (uint32_t i = 0; i < kRingSlots; ++i) {
        UniqueHandle local_l, local_r;
        DWORD err_l = 0, err_r = 0;
        if (!duplicate_handle_from_process(pid, addon.left_tex_handles[i], local_l, &err_l) ||
            !duplicate_handle_from_process(pid, addon.right_tex_handles[i], local_r, &err_r)) {
            std::fprintf(stderr, "[DepthXRHost] DuplicateHandle failed for slot %u (pid=%u, err=%lu/%lu)\n",
                i, pid, err_l, err_r);
            release_shared_resources();
            return false;
        }

        if (FAILED(device1_->OpenSharedResource1(local_l.get(), IID_PPV_ARGS(&shared_left_[i]))) ||
            FAILED(device1_->OpenSharedResource1(local_r.get(), IID_PPV_ARGS(&shared_right_[i])))) {
            std::fprintf(stderr, "[DepthXRHost] OpenSharedResource1 failed for slot %u\n", i);
            release_shared_resources();
            return false;
        }
    }

    if (device5_ && addon.fence_handle != 0) {
        UniqueHandle local_fence;
        if (duplicate_handle_from_process(pid, addon.fence_handle, local_fence)) {
            if (FAILED(device5_->OpenSharedFence(local_fence.get(), IID_PPV_ARGS(&shared_fence_)))) {
                shared_fence_.Reset();
            }
        }
    }

    opened_pid_ = pid;
    opened_generation_ = gen;
    last_consumed_frame_ = 0;
    return true;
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

    if (a.magic != kIpcMagic || a.protocol_version != kIpcProtocolVersion) {
        return false;
    }

    const uint64_t hb = a.producer_heartbeat_ms.load(std::memory_order_acquire);
    const uint64_t now = now_ms();
    const bool alive = (hb > 0 && now >= hb && (now - hb) < 2500);
    if (!alive || a.stereo_active.load(std::memory_order_acquire) == 0) {
        if (opened_pid_ != 0 && !alive) {
            release_shared_resources();
        }
        return false;
    }

    const uint32_t pid = a.producer_pid.load(std::memory_order_acquire);
    const uint32_t gen = a.generation.load(std::memory_order_acquire);
    if (pid == 0 || gen == 0 || a.eye_width == 0 || a.eye_height == 0) {
        return false;
    }

    // Ensure our D3D11 consumer device lives on the exact same GPU LUID as the game!
    if (!device_ || !has_device_luid_ ||
        current_luid_low_ != a.adapter_luid_low ||
        current_luid_high_ != a.adapter_luid_high)
    {
        if (!create_device_for_luid(a.adapter_luid_low, a.adapter_luid_high)) {
            return false;
        }
        out_device_changed = true;
    }

    if (opened_pid_ != pid || opened_generation_ != gen) {
        if (!open_shared_resources(a)) {
            return false;
        }
    }

    const uint64_t latest_frame = a.latest_frame_index.load(std::memory_order_acquire);
    const uint32_t latest_slot = a.latest_slot.load(std::memory_order_acquire) % kRingSlots;
    if (latest_frame == 0 || !shared_left_[latest_slot] || !shared_right_[latest_slot]) {
        return false;
    }

    // Non-stalling triple-buffered frame pickup:
    // When a 4K game runs uncapped at 98% GPU load, its newest submitted frame (latest_frame)
    // may still sit in the game's GPU queue for 9-30 ms. Waiting on it inside xrBeginFrame->xrEndFrame
    // would stall PICO OpenXR & NVENC (WaitCopyFence) and drop VR FPS below 72/90 Hz!
    // If latest_frame is still in-flight on GPU, immediately grab the already-completed (latest_frame - 1)
    // from our 3-slot ring with ZERO fence wait!
    uint64_t target_frame = latest_frame;
    uint32_t target_slot = latest_slot;
    bool need_gpu_wait = true;
    if (shared_fence_) {
        const uint64_t completed = shared_fence_->GetCompletedValue();
        if (completed >= latest_frame) {
            need_gpu_wait = false;
        } else if (kRingSlots >= 3 && latest_frame >= 2 && completed >= (latest_frame - 1)) {
            const uint32_t prev_slot = static_cast<uint32_t>((latest_frame - 1) % kRingSlots);
            if (shared_left_[prev_slot] && shared_right_[prev_slot]) {
                target_frame = latest_frame - 1;
                target_slot = prev_slot;
                need_gpu_wait = false;
            }
        }
    }
    if (need_gpu_wait && shared_fence_ && context4_ && target_frame > last_consumed_frame_) {
        context4_->Wait(shared_fence_.Get(), target_frame);
    }
    last_consumed_frame_ = target_frame;

    out_frame.left_texture = shared_left_[target_slot].Get();
    out_frame.right_texture = shared_right_[target_slot].Get();
    out_frame.width = a.eye_width;
    out_frame.height = a.eye_height;
    out_frame.dxgi_format = a.dxgi_format;
    out_frame.frame_index = target_frame;
    out_frame.screen.distance_m = a.screen_distance_m > 0.2f ? a.screen_distance_m : 2.0f;
    out_frame.screen.width_m = a.screen_width_m > 0.2f ? a.screen_width_m : 2.80f;
    out_frame.screen.height_offset_m = std::clamp(a.screen_height_offset_m, -1.5f, 1.5f);
    out_frame.screen.curve_radius_m = a.screen_curve_radius_m > 0.5f ? a.screen_curve_radius_m : 3.2f;
    out_frame.screen.use_curved_screen = (a.use_curved_screen != 0);
    out_frame.screen.flip_x_override = a.xr_flip_x;
    out_frame.screen.flip_y_override = a.xr_flip_y;
    out_frame.screen.swap_eyes = (a.xr_swap_eyes != 0);

    out_info.active = true;
    out_info.producer_pid = pid;
    out_info.generation = gen;
    out_info.api = static_cast<GraphicsApi>(a.graphics_api);
    out_info.eye_width = a.eye_width;
    out_info.eye_height = a.eye_height;
    out_info.has_valid_depth = (a.has_valid_depth != 0);
    out_info.game_fps = a.game_fps;
    out_info.addon_gpu_ms = a.addon_gpu_ms;
    out_info.game_exe = a.game_exe_name;
    out_info.depth_status = a.depth_status_text;

    return true;
}

void IpcConsumer::publish_host_telemetry(
    const std::string& backend_name,
    const HeadsetTelemetry& telemetry,
    uint64_t total_frames_submitted)
{
    if (!shm_) return;
    auto& h = shm_.get()->host;
    h.host_pid.store(GetCurrentProcessId(), std::memory_order_relaxed);
    h.headset_connected.store(telemetry.connected ? 1u : 0u, std::memory_order_relaxed);
    h.session_active.store(telemetry.session_active ? 1u : 0u, std::memory_order_relaxed);
    for (int i = 0; i < 3; ++i) h.head_offset_m[i] = telemetry.head_offset_m[i];
    for (int i = 0; i < 4; ++i) h.head_quat[i] = telemetry.head_quat[i];
    h.measured_ipd_mm = telemetry.measured_ipd_mm;
    h.xr_fps = (telemetry.frame_time_ms > 0.05f) ? (1000.0f / telemetry.frame_time_ms) : telemetry.display_refresh_hz;
    h.xr_frame_time_ms = telemetry.frame_time_ms;
    h.xr_refresh_hz = telemetry.display_refresh_hz;
    h.frames_submitted.store(total_frames_submitted, std::memory_order_relaxed);
    copy_cstr(h.backend_name, sizeof(h.backend_name), backend_name.c_str());
    copy_cstr(h.runtime_name, sizeof(h.runtime_name), telemetry.runtime_name.c_str());
    copy_cstr(h.status_message, sizeof(h.status_message), telemetry.status_message.c_str());
    h.host_heartbeat_ms.store(now_ms(), std::memory_order_release);
}

} // namespace depthxr
