#pragma once

#include <depthxr/headset_backend.hpp>
#include <depthxr/ipc_protocol.hpp>
#include <depthxr/win_sync.hpp>

#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

namespace depthxr {

struct ConsumedGameInfo {
    GraphicsApi api = GraphicsApi::Unknown;
    bool has_valid_depth = false;
    float game_fps = 0.0f;
    float addon_cpu_ms = 0.0f;
    std::string game_exe;
    std::string depth_status;
};

class IpcConsumer {
public:
    IpcConsumer() = default;
    ~IpcConsumer() { shutdown(); }

    bool initialize();
    void shutdown();

    // Returns the newest frame the game's GPU has finished. Never waits for the GPU.
    bool poll_frame(
        StereoFrameInput& out_frame,
        ConsumedGameInfo& out_info,
        bool& out_recenter_requested,
        bool& out_reconnect_requested,
        bool& out_device_changed);

    void publish_host_telemetry(
        const std::string& backend_name,
        const HeadsetTelemetry& telemetry);

    ID3D11Device* d3d11_device() const { return device_.Get(); }
    ID3D11DeviceContext* d3d11_context() const { return context_.Get(); }
    bool ensure_default_device();

    // The process ID of the game that streams, whether or not it is presenting frames, or 0
    // when there is none.
    uint32_t live_producer_pid();

private:
    struct Luid {
        uint32_t low = 0;
        int32_t high = 0;
        bool operator==(const Luid&) const = default;
    };

    struct FailedAttempt {
        uint64_t key = 0;
        uint64_t at_ms = 0;
    };

    bool create_device(IDXGIAdapter* adapter);
    void release_device();
    bool open_shared_resources(const AddonToHostBlock& addon, uint32_t pid, uint32_t generation, bool log_failure);
    void release_shared_resources();
    void report_incompatible_addon(const AddonToHostBlock& addon);

    SharedMemoryMapping<SharedMemoryBlock> shm_;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Device1> device1_;
    Microsoft::WRL::ComPtr<ID3D11Device5> device5_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Luid device_luid_;

    FailedAttempt failed_device_;
    FailedAttempt failed_open_;
    uint32_t reported_protocol_ = 0;

    uint32_t watched_pid_ = 0;
    UniqueHandle watched_process_;

    uint32_t opened_pid_ = 0;
    uint32_t opened_generation_ = 0;
    uint64_t first_frame_ = 0;
    uint32_t eye_width_ = 0;
    uint32_t eye_height_ = 0;
    uint32_t eye_format_ = 0;
    uint32_t last_recenter_seq_ = 0;
    uint32_t last_reconnect_seq_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_left_[kRingSlots];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_right_[kRingSlots];
    Microsoft::WRL::ComPtr<ID3D11Fence> shared_fence_;
};

}
