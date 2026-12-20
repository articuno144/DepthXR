#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>

namespace depthxr {

constexpr uint32_t make_fourcc(char a, char b, char c, char d) noexcept {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

constexpr uint32_t kIpcMagic = make_fourcc('D', 'P', 'X', 'R');
constexpr uint32_t kIpcProtocolVersion = 3u;
constexpr uint32_t kRingSlots = 3u;
constexpr uint64_t kHeartbeatTimeoutMs = 2500u;

// The name stays the same across protocol versions. An add-on and a host from different
// releases then still map the same block, see each other's protocol_version and can say so.
constexpr wchar_t kHostSingleInstanceMutexName[] = L"Local\\DepthXR_Host_SingleInstance_v1";
constexpr wchar_t kIpcSharedMemoryName[] = L"Local\\DepthXR_IPC_v1";

enum class GraphicsApi : uint32_t {
    Unknown = 0,
    D3D11 = 1,
    D3D12 = 2,
};

// Written by the game process that owns producer_pid, read by the host.
struct alignas(64) AddonToHostBlock {
    // Every protocol version keeps these two fields first.
    uint32_t magic;
    uint32_t protocol_version;

    // The process that publishes frames, or 0. A producer claims it with compare-exchange
    // and nobody else writes to this block while that process keeps its heartbeat fresh.
    std::atomic<uint32_t> producer_pid;

    // Non-zero while the handles below are valid. The producer stores 0 before it rewrites
    // them and a new value afterwards. A reader that sees the same non-zero value before and
    // after copying the handles has a consistent set.
    std::atomic<uint32_t> generation;

    std::atomic<uint64_t> producer_heartbeat_ms;
    std::atomic<uint32_t> stereo_active;

    uint32_t graphics_api;
    uint32_t adapter_luid_low;
    int32_t  adapter_luid_high;

    // NT handles that are valid inside producer_pid. The host duplicates them.
    uint64_t left_tex_handles[kRingSlots];
    uint64_t right_tex_handles[kRingSlots];
    uint64_t fence_handle;

    // The first frame that was rendered into the textures of this generation.
    uint64_t first_frame_index;

    // Frame N is in ring slot N % kRingSlots and is complete once the fence reaches N.
    std::atomic<uint64_t> latest_frame_index;

    float screen_distance_m;
    float screen_width_m;
    float screen_height_offset_m;
    float screen_curve_radius_m;
    uint32_t use_curved_screen;
    int32_t xr_flip_x;
    int32_t xr_flip_y;
    uint32_t xr_swap_eyes;

    uint32_t has_valid_depth;
    float addon_cpu_ms;
    float game_fps;

    char game_exe_name[128];
    char depth_status_text[128];
};

// Written by the host, read by the add-on. The two *_seq counters are the exception:
// the add-on increments them to ask for a recenter or a reconnect.
struct alignas(64) HostToAddonBlock {
    uint32_t magic;
    uint32_t protocol_version;

    std::atomic<uint64_t> host_heartbeat_ms;
    std::atomic<uint32_t> headset_connected;
    std::atomic<uint32_t> recenter_seq;
    std::atomic<uint32_t> reconnect_seq;

    float head_offset_m[3];
    float measured_ipd_mm;
    float xr_fps;
    float xr_frame_time_ms;

    char backend_name[64];
    char runtime_name[64];
    char status_message[128];
};

struct alignas(64) SharedMemoryBlock {
    AddonToHostBlock addon;
    HostToAddonBlock host;
};

static_assert(std::is_standard_layout_v<SharedMemoryBlock>);
static_assert(std::atomic<uint32_t>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free);
static_assert(offsetof(AddonToHostBlock, magic) == 0 && offsetof(AddonToHostBlock, protocol_version) == 4);
// A mapping created by one release has to be mappable by another, so the block stays within
// the one page that every release so far has used.
static_assert(sizeof(SharedMemoryBlock) <= 4096);

template <typename Block>
bool speaks_this_protocol(const Block& block) noexcept {
    return block.magic == kIpcMagic && block.protocol_version == kIpcProtocolVersion;
}

constexpr bool heartbeat_is_fresh(uint64_t heartbeat_ms, uint64_t now_ms) noexcept {
    if (heartbeat_ms == 0) return false;
    const uint64_t age = (now_ms >= heartbeat_ms) ? (now_ms - heartbeat_ms) : (heartbeat_ms - now_ms);
    return age < kHeartbeatTimeoutMs;
}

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

// The other process owns the buffer, so its terminator is not taken on trust.
template <size_t N>
std::string read_cstr(const char (&buf)[N]) {
    return std::string(buf, strnlen(buf, N));
}

}
