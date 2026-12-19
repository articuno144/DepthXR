#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>

namespace depthxr {

constexpr uint32_t kIpcMagic = 0x52585044u; // 'DPXR'
constexpr uint32_t kIpcProtocolVersion = 2u;
constexpr uint32_t kRingSlots = 3u;
constexpr wchar_t kIpcSharedMemoryName[] = L"Local\\DepthXR_IPC_v1";

enum class GraphicsApi : uint32_t {
    Unknown = 0,
    D3D11 = 1,
    D3D12 = 2,
    Vulkan = 3,
};

struct alignas(64) AddonToHostBlock {
    uint32_t magic;
    uint32_t protocol_version;

    // Incremented whenever textures/fence are recreated (game start, resize, device reset)
    std::atomic<uint32_t> generation;
    std::atomic<uint32_t> producer_pid;
    std::atomic<uint64_t> producer_heartbeat_ms;

    // Graphics adapter & API identity (ensures Host opens on the exact same GPU LUID)
    uint32_t graphics_api;
    uint32_t adapter_luid_low;
    int32_t  adapter_luid_high;
    uint32_t dxgi_format;

    uint32_t eye_width;
    uint32_t eye_height;
    uint32_t slot_count;
    uint32_t _pad0;

    // Raw NT handles owned by producer_pid (duplicated via OpenProcess + DuplicateHandle)
    uint64_t left_tex_handles[kRingSlots];
    uint64_t right_tex_handles[kRingSlots];
    uint64_t fence_handle;

    // Frame publication fence & slot (release-store after GPU Signal(fence, frame_index))
    std::atomic<uint64_t> latest_frame_index;
    std::atomic<uint32_t> latest_slot;
    std::atomic<uint32_t> stereo_active;

    // Virtual cinema screen parameters pushed live from ReShade overlay -> Headset backend
    float screen_distance_m;
    float screen_width_m;
    float screen_curve_radius_m;
    uint32_t use_curved_screen;
    float screen_height_offset_m;
    int32_t xr_flip_x;          // -1 = auto, 0 = off, 1 = on
    int32_t xr_flip_y;          // -1 = auto, 0 = off, 1 = on
    uint32_t xr_swap_eyes;      // 0 = normal, 1 = swap L/R eyes

    // Telemetry & depth status
    uint32_t has_valid_depth;
    uint32_t depth_width;
    uint32_t depth_height;
    uint32_t depth_is_reversed_z;
    uint32_t hud_protected;
    float addon_gpu_ms;
    float game_fps;
    float current_separation;
    float current_convergence;

    char game_exe_name[128];
    char depth_status_text[128];
};

struct alignas(64) HostToAddonBlock {
    std::atomic<uint32_t> host_pid;
    std::atomic<uint64_t> host_heartbeat_ms;
    std::atomic<uint32_t> headset_connected;
    std::atomic<uint32_t> session_active;

    // Head pose relative to virtual screen recenter origin (for micro-parallax window effect)
    float head_offset_m[3];
    float head_quat[4];
    float measured_ipd_mm;

    // Host/XR runtime telemetry
    float xr_fps;
    float xr_frame_time_ms;
    float xr_refresh_hz;
    std::atomic<uint64_t> frames_submitted;
    std::atomic<uint32_t> recenter_seq;
    std::atomic<uint32_t> reconnect_seq;

    char backend_name[64];
    char runtime_name[64];
    char status_message[128];
};

struct alignas(64) SharedMemoryBlock {
    AddonToHostBlock addon;
    HostToAddonBlock host;
};

static_assert(sizeof(SharedMemoryBlock) <= 16384, "SharedMemoryBlock unexpectedly large");

inline void copy_cstr(char* dst, size_t dst_size, const char* src) noexcept {
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t n = std::strlen(src);
    const size_t copy_len = (n < dst_size - 1) ? n : (dst_size - 1);
    std::memcpy(dst, src, copy_len);
    dst[copy_len] = '\0';
}

} // namespace depthxr
