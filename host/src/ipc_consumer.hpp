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
    bool active = false;
    uint32_t producer_pid = 0;
    uint32_t generation = 0;
    GraphicsApi api = GraphicsApi::Unknown;
    uint32_t eye_width = 0;
    uint32_t eye_height = 0;
    bool has_valid_depth = false;
    float game_fps = 0.0f;
    float addon_gpu_ms = 0.0f;
    std::string game_exe;
    std::string depth_status;
};

class IpcConsumer {
public:
    IpcConsumer() = default;
    ~IpcConsumer() { shutdown(); }

    bool initialize();
    void shutdown();

    // Ensures our D3D11.4 consumer device matches the producer's GPU adapter LUID
    // and opens zero-copy shared textures + shared GPU fence whenever generation changes.
    bool poll_frame(
        StereoFrameInput& out_frame,
        ConsumedGameInfo& out_info,
        bool& out_recenter_requested,
        bool& out_reconnect_requested,
        bool& out_device_changed);

    void publish_host_telemetry(
        const std::string& backend_name,
        const HeadsetTelemetry& telemetry,
        uint64_t total_frames_submitted);

    ID3D11Device* d3d11_device() const { return device_.Get(); }
    ID3D11DeviceContext* d3d11_context() const { return context_.Get(); }
    bool ensure_default_device();
    bool is_producer_alive() const;

private:
    bool create_device_for_luid(uint32_t luid_low, int32_t luid_high);
    bool open_shared_resources(const AddonToHostBlock& addon);
    void release_shared_resources();

    SharedMemoryMapping<SharedMemoryBlock> shm_;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Device1> device1_;
    Microsoft::WRL::ComPtr<ID3D11Device5> device5_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4_;

    uint32_t current_luid_low_ = 0;
    int32_t current_luid_high_ = 0;
    bool has_device_luid_ = false;

    uint32_t opened_pid_ = 0;
    uint32_t opened_generation_ = 0;
    uint64_t last_consumed_frame_ = 0;
    uint32_t last_recenter_seq_ = 0;
    uint32_t last_reconnect_seq_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_left_[kRingSlots];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_right_[kRingSlots];
    Microsoft::WRL::ComPtr<ID3D11Fence> shared_fence_;
};

} // namespace depthxr
