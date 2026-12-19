#include "stereo_engine.hpp"
#include "stereo_dibr_hlsl.hpp"

#include <depthxr/depth_aligner.hpp>
#include <depthxr/win_sync.hpp>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

using Microsoft::WRL::ComPtr;

namespace depthxr {

namespace {

DXGI_FORMAT to_typeless_depth_dxgi12(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_D32_FLOAT:            return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_R24G8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:            return DXGI_FORMAT_R16_TYPELESS;
        default:                               return fmt;
    }
}

DXGI_FORMAT to_depth_srv_dxgi12(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_UNORM:
            return DXGI_FORMAT_R16_UNORM;
        default:
            return DXGI_FORMAT_R32_FLOAT;
    }
}

DXGI_FORMAT to_color_srv_dxgi12(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return fmt;
    }
}

bool is_rgba8_copy_compatible12(DXGI_FORMAT fmt) noexcept {
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
           fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS;
}

D3D12_RESOURCE_BARRIER make_transition(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

D3D12_RESOURCE_BARRIER make_uav_barrier(ID3D12Resource* res) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    return b;
}

bool compile_cs12(const char* entry, ComPtr<ID3DBlob>& out_blob) {
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(
        kStereoDibrHlslSource,
        std::strlen(kStereoDibrHlslSource),
        "stereo_dibr.hlsl",
        nullptr,
        nullptr,
        entry,
        "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &out_blob,
        &errors);
    if (FAILED(hr)) {
        if (errors) {
            std::string msg = std::string("[DepthXR D3D12] HLSL compile error in ") + entry + ": " +
                              static_cast<const char*>(errors->GetBufferPointer());
            reshade::log::message(reshade::log::level::error, msg.c_str());
        }
        return false;
    }
    return true;
}

// Descriptor heap layout (dynamically sized for kRingSlots, contiguous tables per pass):
//   Pass 1 (Prepare):        SRVs [0..1] (depth, color), UAV [2] (prep_depth)
//   Pass 2 (Synth):          SRVs [3..4] (color, prep_depth), UAVs [5..6] (raw_L, raw_R)
//   Pass 3 (Inpaint slot s): base = 7 + s * 7 -> SRVs [base..base+4], UAVs [base+5..base+6]
//   Pass 4 (Preview slot s): base = 7 + kRingSlots * 7 + s * 5 -> SRVs [base..base+3], UAV [base+4]
constexpr UINT kPass3Base = 7u;
constexpr UINT kPass3Stride = 7u;
constexpr UINT kPass4Base = kPass3Base + kRingSlots * kPass3Stride;
constexpr UINT kPass4Stride = 5u;
constexpr UINT kAlignUavSlot = kPass4Base + kRingSlots * kPass4Stride;
constexpr UINT kDescHeapSize = kAlignUavSlot + 2u;

class StereoDibrD3D12 final : public IStereoDibrEngine {
public:
    ~StereoDibrD3D12() override { shutdown(); }

    bool initialize(reshade::api::device* rs_device) override {
        shutdown();
        if (!rs_device || rs_device->get_api() != reshade::api::device_api::d3d12) {
            return false;
        }

        auto* raw_dev = reinterpret_cast<ID3D12Device*>(rs_device->get_native());
        if (!raw_dev) return false;
        device_ = raw_dev;

        const LUID luid = device_->GetAdapterLuid();
        luid_low_ = luid.LowPart;
        luid_high_ = luid.HighPart;

        // Private command allocators + command list (never clobbers game/ReShade command list state!)
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmd_alloc_[i])))) {
                return false;
            }
        }
        if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmd_alloc_[0].Get(), nullptr, IID_PPV_ARGS(&cmd_list_)))) {
            return false;
        }
        cmd_list_->Close();

        // Shader-visible CBV/SRV/UAV descriptor heap
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kDescHeapSize;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&desc_heap_)))) {
            return false;
        }
        desc_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        // Root signature:
        //   Param 0: Root CBV (b0)
        //   Param 1: Descriptor table of 5 SRVs (t0..t4)
        //   Param 2: Descriptor table of 2 UAVs (u0..u1)
        //   Static sampler s0 (linear clamp)
        D3D12_DESCRIPTOR_RANGE srv_range{};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = 5;
        srv_range.BaseShaderRegister = 0;
        srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_DESCRIPTOR_RANGE uav_range{};
        uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav_range.NumDescriptors = 2;
        uav_range.BaseShaderRegister = 0;
        uav_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srv_range;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &uav_range;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.MaxLOD = D3D12_FLOAT32_MAX;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 3;
        rsd.pParameters = params;
        rsd.NumStaticSamplers = 1;
        rsd.pStaticSamplers = &samp;

        ComPtr<ID3DBlob> rs_blob, rs_err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &rs_err)) ||
            FAILED(device_->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&root_sig_)))) {
            return false;
        }

        // Compile 4 compute PSOs
        auto make_pso = [&](const char* entry, ComPtr<ID3D12PipelineState>& out_pso) -> bool {
            ComPtr<ID3DBlob> cs;
            if (!compile_cs12(entry, cs)) return false;
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = root_sig_.Get();
            pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
            return SUCCEEDED(device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&out_pso)));
        };

        if (!make_pso("CS_PrepareDepth", pso_prepare_) ||
            !make_pso("CS_StereoSynthesize", pso_synth_) ||
            !make_pso("CS_TemporalInpaint", pso_inpaint_) ||
            !make_pso("CS_DesktopPreview", pso_preview_) ||
            !make_pso("CS_DownsampleAlign", pso_align_)) {
            return false;
        }

        // Small 320x180 RG8 GPU + readback buffer for calibration-only automatic Color-to-Depth alignment
        if (create_tex2d(DepthAligner::kGridWidth, DepthAligner::kGridHeight, DXGI_FORMAT_R8G8_UNORM,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_HEAP_FLAG_NONE,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, align_tex_))
        {
            const D3D12_RESOURCE_DESC ad = align_tex_->GetDesc();
            UINT64 total_bytes = 0;
            device_->GetCopyableFootprints(&ad, 0, 1, 0, &align_footprint_, nullptr, nullptr, &total_bytes);
            D3D12_HEAP_PROPERTIES rb_hp{};
            rb_hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rb_rd{};
            rb_rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rb_rd.Width = total_bytes;
            rb_rd.Height = 1;
            rb_rd.DepthOrArraySize = 1;
            rb_rd.MipLevels = 1;
            rb_rd.SampleDesc.Count = 1;
            rb_rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            device_->CreateCommittedResource(&rb_hp, D3D12_HEAP_FLAG_NONE, &rb_rd,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&align_readback_));
        }
        aligner_.reset();
        align_copy_pending_ = false;
        align_copy_frame_ = 0;
        last_align_dispatch_frame_ = 0;

        // Persistent upload CB (256-byte aligned per ring slot)
        D3D12_HEAP_PROPERTIES upload_hp{};
        upload_hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC cb_rd{};
        cb_rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        cb_rd.Width = 256ull * kRingSlots;
        cb_rd.Height = 1;
        cb_rd.DepthOrArraySize = 1;
        cb_rd.MipLevels = 1;
        cb_rd.SampleDesc.Count = 1;
        cb_rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device_->CreateCommittedResource(&upload_hp, D3D12_HEAP_FLAG_NONE, &cb_rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cb_upload_)))) {
            return false;
        }
        if (FAILED(cb_upload_->Map(0, nullptr, reinterpret_cast<void**>(&cb_mapped_)))) {
            return false;
        }

        // Cross-process shared D3D12 fence
        if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared_fence_)))) {
            return false;
        }
        HANDLE h_fence = nullptr;
        if (FAILED(device_->CreateSharedHandle(shared_fence_.Get(), nullptr, GENERIC_ALL, nullptr, &h_fence))) {
            return false;
        }
        fence_handle_.reset(h_fence);
        fence_event_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));

        initialized_ = true;
        reshade::log::message(reshade::log::level::info, "[DepthXR] D3D12 Stereo DIBR engine initialized.");
        return true;
    }

    void shutdown() override {
        wait_gpu_idle();
        release_sized_resources();
        if (cb_upload_ && cb_mapped_) {
            cb_upload_->Unmap(0, nullptr);
            cb_mapped_ = nullptr;
        }
        cb_upload_.Reset();
        fence_event_.reset();
        fence_handle_.reset();
        shared_fence_.Reset();
        align_readback_.Reset();
        align_tex_.Reset();
        pso_align_.Reset();
        pso_preview_.Reset();
        pso_inpaint_.Reset();
        pso_synth_.Reset();
        pso_prepare_.Reset();
        root_sig_.Reset();
        desc_heap_.Reset();
        cmd_list_.Reset();
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            cmd_alloc_[i].Reset();
        }
        device_.Reset();
        initialized_ = false;
    }

    std::string get_depth_align_status() const override {
        return last_align_status_;
    }

    void request_recalibrate_depth_align() override {
        aligner_.reset();
        align_copy_pending_ = false;
        last_align_dispatch_frame_ = 0;
        last_align_status_ = "Calibrating...";
    }

    StereoFrameResult process_frame(
        reshade::api::effect_runtime* runtime,
        reshade::api::command_list* rs_cmd_list,
        reshade::api::resource backbuffer_res,
        const SelectedDepthResult& depth,
        const StereoSettings& settings,
        const float head_offset_m[3],
        bool from_present,
        StereoPublishInfo& out_pub) override
    {
        StereoFrameResult res{};
        if (!initialized_ || !runtime || !rs_cmd_list || backbuffer_res.handle == 0) {
            return res;
        }

        auto* rs_queue = runtime->get_command_queue();
        if (!rs_queue || rs_queue->get_native() == 0) return res;
        auto* queue = reinterpret_cast<ID3D12CommandQueue*>(rs_queue->get_native());

        auto t0 = std::chrono::steady_clock::now();

        auto* backbuffer = reinterpret_cast<ID3D12Resource*>(backbuffer_res.handle);
        const D3D12_RESOURCE_DESC bb_desc = backbuffer->GetDesc();
        const uint32_t color_w = static_cast<uint32_t>(bb_desc.Width);
        const uint32_t color_h = bb_desc.Height;
        if (color_w < 64 || color_h < 64) return res;

        const float scale = std::clamp(settings.output_scale, 0.5f, 1.0f);
        const uint32_t out_w = std::max<uint32_t>(64u, static_cast<uint32_t>(color_w * scale) & ~1u);
        const uint32_t out_h = std::max<uint32_t>(64u, static_cast<uint32_t>(color_h * scale) & ~1u);

        bool recreated = false;
        if (!ensure_color_and_output_resources(color_w, color_h, bb_desc.Format, out_w, out_h, recreated)) {
            return res;
        }

        // Wait if this ring slot's command allocator is still executing on GPU
        const uint64_t next_frame = frame_counter_ + 1;
        const uint32_t slot = static_cast<uint32_t>(next_frame % kRingSlots);
        if (slot_fence_val_[slot] > 0 && shared_fence_->GetCompletedValue() < slot_fence_val_[slot]) {
            shared_fence_->SetEventOnCompletion(slot_fence_val_[slot], fence_event_.get());
            WaitForSingleObject(fence_event_.get(), 200);
        }

        // Check depth buffer
        bool has_valid_depth = false;
        uint32_t depth_w = out_w;
        uint32_t depth_h = out_h;
        ID3D12Resource* depth_src = nullptr;
        if (depth.resource.handle != 0) {
            auto* d_res = reinterpret_cast<ID3D12Resource*>(depth.resource.handle);
            const D3D12_RESOURCE_DESC dd = d_res->GetDesc();
            if (dd.SampleDesc.Count == 1 && dd.Width >= 64 && dd.Height >= 64) {
                if (ensure_depth_copy(static_cast<uint32_t>(dd.Width), dd.Height, dd.Format)) {
                    depth_src = d_res;
                    has_valid_depth = true;
                    depth_w = static_cast<uint32_t>(dd.Width);
                    depth_h = dd.Height;
                }
            }
        }

        // Step 1: Record backbuffer + depth copies on ReShade's immediate command list, then flush it
        const auto bb_rs_state = from_present
            ? reshade::api::resource_usage::present
            : reshade::api::resource_usage::render_target;
        const auto bb_d3d_state = from_present
            ? D3D12_RESOURCE_STATE_PRESENT
            : D3D12_RESOURCE_STATE_RENDER_TARGET;
        {
            const reshade::api::resource color_dst_rs = { reinterpret_cast<uint64_t>(color_copy_.Get()) };
            rs_cmd_list->barrier(backbuffer_res, bb_rs_state, reshade::api::resource_usage::copy_source);
            rs_cmd_list->copy_resource(backbuffer_res, color_dst_rs);
            rs_cmd_list->barrier(backbuffer_res, reshade::api::resource_usage::copy_source, bb_rs_state);

            if (has_valid_depth && depth_src) {
                const reshade::api::resource depth_dst_rs = { reinterpret_cast<uint64_t>(depth_copy_.Get()) };
                const auto src_state = depth.from_clear_snapshot
                    ? reshade::api::resource_usage::copy_dest
                    : reshade::api::resource_usage::depth_stencil;
                rs_cmd_list->barrier(depth.resource, src_state, reshade::api::resource_usage::copy_source);
                rs_cmd_list->copy_resource(depth.resource, depth_dst_rs);
                rs_cmd_list->barrier(depth.resource, reshade::api::resource_usage::copy_source, src_state);
            }
            rs_queue->flush_immediate_command_list();
        }

        // Update descriptors if resources were just created/resized
        if (descriptors_dirty_) {
            write_all_descriptors(has_valid_depth);
            descriptors_dirty_ = false;
        }

        // Upload CB for this slot
        bool reversed_z = depth.detected_reversed_z;
        if (settings.depth_convention == static_cast<int32_t>(DepthConvention::StandardZ)) {
            reversed_z = false;
        } else if (settings.depth_convention == static_cast<int32_t>(DepthConvention::ReversedZ)) {
            reversed_z = true;
        }

        // Compute active sub-viewport UV transform (automatic DRS / FSR / ScreenPercentage support)
        float vp_ox = 0.0f, vp_oy = 0.0f, vp_sx = 1.0f, vp_sy = 1.0f;
        if (has_valid_depth && depth.viewport_w >= 64.0f && depth.viewport_h >= 64.0f && depth_w > 0 && depth_h > 0) {
            vp_ox = std::clamp(depth.viewport_x / static_cast<float>(depth_w), 0.0f, 0.5f);
            vp_oy = std::clamp(depth.viewport_y / static_cast<float>(depth_h), 0.0f, 0.5f);
            vp_sx = std::clamp(depth.viewport_w / static_cast<float>(depth_w), 0.25f, 1.0f - vp_ox);
            vp_sy = std::clamp(depth.viewport_h / static_cast<float>(depth_h), 0.25f, 1.0f - vp_oy);
        }

        // Consume completed zero-stall readback for automatic Color-to-Depth alignment
        const bool has_manual_align =
            std::fabs(settings.depth_scale_x - 1.0f) > 0.001f ||
            std::fabs(settings.depth_scale_y - 1.0f) > 0.001f ||
            std::fabs(settings.depth_offset_x) > 0.0005f ||
            std::fabs(settings.depth_offset_y) > 0.0005f ||
            std::fabs(settings.depth_lens_k1) > 0.0005f;
        const bool use_auto_align = settings.auto_depth_align && !has_manual_align;

        if (use_auto_align && !aligner_.is_locked() && align_copy_pending_ &&
            align_readback_ && shared_fence_ && shared_fence_->GetCompletedValue() >= align_copy_frame_)
        {
            void* mapped_rb = nullptr;
            D3D12_RANGE rr{ 0, static_cast<SIZE_T>(align_footprint_.Footprint.RowPitch) * DepthAligner::kGridHeight };
            if (SUCCEEDED(align_readback_->Map(0, &rr, &mapped_rb)) && mapped_rb) {
                const float aspect = static_cast<float>(out_w) / std::max(static_cast<float>(out_h), 1.0f);
                const DepthAlignFrameReport rep = aligner_.analyze_rg8_frame(
                    static_cast<const uint8_t*>(mapped_rb),
                    DepthAligner::kGridWidth, DepthAligner::kGridHeight,
                    align_footprint_.Footprint.RowPitch, aspect);
                D3D12_RANGE wr{ 0, 0 };
                align_readback_->Unmap(0, &wr);
                if (rep.locked_now) {
                    char amsg[256] = {};
                    std::snprintf(amsg, sizeof(amsg), "[DepthXR] Depth alignment locked: %s", aligner_.status_text().c_str());
                    reshade::log::message(reshade::log::level::info, amsg);
                }
            }
            align_copy_pending_ = false;
        }

        float eff_sx = settings.depth_scale_x;
        float eff_sy = settings.depth_scale_y;
        float eff_ox = settings.depth_offset_x;
        float eff_oy = settings.depth_offset_y;
        float eff_k1 = settings.depth_lens_k1;
        if (use_auto_align) {
            const auto& ap = aligner_.params();
            eff_sx = ap.scale_x;
            eff_sy = ap.scale_y;
            eff_ox = ap.offset_x;
            eff_oy = ap.offset_y;
            eff_k1 = ap.lens_k1;
            last_align_status_ = aligner_.status_text();
        } else if (has_manual_align) {
            char mbuf[128] = {};
            std::snprintf(mbuf, sizeof(mbuf), "Manual (scale=%.3f,%.3f lens=%+.3f)", eff_sx, eff_sy, eff_k1);
            last_align_status_ = mbuf;
        } else {
            last_align_status_ = "Manual (1:1)";
        }

        auto* cb = reinterpret_cast<StereoGpuCB*>(cb_mapped_ + 256ull * slot);
        cb->color_size[0] = color_w;
        cb->color_size[1] = color_h;
        cb->depth_size[0] = depth_w;
        cb->depth_size[1] = depth_h;
        cb->out_size[0] = out_w;
        cb->out_size[1] = out_h;
        cb->separation = settings.separation;
        cb->convergence = settings.convergence;
        cb->max_disparity_pct = settings.max_disparity_pct;
        cb->depth_near = settings.depth_near;
        cb->depth_far = settings.depth_far;
        cb->inpaint_strength = settings.inpaint_strength;
        cb->temporal_blend = settings.temporal_blend;
        cb->depth_edge_threshold = settings.depth_edge_threshold;
        cb->hud_depth_threshold = settings.hud_depth_threshold;
        cb->hud_parallax_offset = settings.hud_parallax_offset;
        cb->head_offset_x = head_offset_m ? head_offset_m[0] : 0.0f;
        cb->head_offset_y = head_offset_m ? head_offset_m[1] : 0.0f;
        cb->micro_parallax_strength = settings.micro_parallax_strength;
        const bool lens_warped = (std::fabs(eff_k1) > 0.005f || std::fabs(eff_sx - 1.0f) > 0.015f);
        cb->edge_dilation_px = std::clamp(settings.edge_dilation_px + (lens_warped ? 1 : 0), 0, 4);
        cb->reversed_z = reversed_z ? 1u : 0u;
        cb->log_depth = settings.depth_logarithmic ? 1u : 0u;
        cb->flip_depth_y = settings.depth_flip_y ? 1u : 0u;
        cb->hud_protection = settings.hud_protection ? 1u : 0u;
        cb->has_valid_depth = has_valid_depth ? 1u : 0u;
        cb->has_history = has_history_ ? 1u : 0u;
        cb->preview_mode = static_cast<uint32_t>(settings.desktop_preview_mode);
        cb->frame_index = static_cast<uint32_t>(next_frame);
        cb->depth_vp_origin[0] = vp_ox;
        cb->depth_vp_origin[1] = vp_oy;
        cb->depth_vp_scale[0] = vp_sx;
        cb->depth_vp_scale[1] = vp_sy;
        cb->depth_align_scale[0] = eff_sx;
        cb->depth_align_scale[1] = eff_sy;
        cb->depth_align_offset[0] = eff_ox;
        cb->depth_align_offset[1] = eff_oy;
        cb->depth_lens_k1 = eff_k1;
        cb->_pad_align[0] = cb->_pad_align[1] = cb->_pad_align[2] = 0.0f;

        // Step 2: Execute self-contained compute passes on our private command list
        if (FAILED(cmd_alloc_[slot]->Reset()) ||
            FAILED(cmd_list_->Reset(cmd_alloc_[slot].Get(), nullptr))) {
            return res;
        }

        ID3D12DescriptorHeap* heaps[1] = { desc_heap_.Get() };
        cmd_list_->SetDescriptorHeaps(1, heaps);
        cmd_list_->SetComputeRootSignature(root_sig_.Get());
        cmd_list_->SetComputeRootConstantBufferView(0, cb_upload_->GetGPUVirtualAddress() + 256ull * slot);

        auto gpu_desc = [&](UINT idx) {
            D3D12_GPU_DESCRIPTOR_HANDLE h = desc_heap_->GetGPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<SIZE_T>(idx) * desc_stride_;
            return h;
        };

        const uint32_t gx = (out_w + 7u) / 8u;
        const uint32_t gy = (out_h + 7u) / 8u;
        const uint32_t prev_slot = (slot + kRingSlots - 1) % kRingSlots;

        // Transition inputs to NON_PIXEL_SHADER_RESOURCE and targets to UNORDERED_ACCESS
        {
            D3D12_RESOURCE_BARRIER b[6]{};
            UINT n = 0;
            b[n++] = make_transition(color_copy_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (has_valid_depth && depth_copy_) {
                b[n++] = make_transition(depth_copy_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            b[n++] = make_transition(shared_left_[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            b[n++] = make_transition(shared_right_[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            b[n++] = make_transition(shared_left_[prev_slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            b[n++] = make_transition(shared_right_[prev_slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            cmd_list_->ResourceBarrier(n, b);
        }

        // Pass 1: CS_PrepareDepth
        cmd_list_->SetPipelineState(pso_prepare_.Get());
        cmd_list_->SetComputeRootDescriptorTable(1, gpu_desc(0));
        cmd_list_->SetComputeRootDescriptorTable(2, gpu_desc(2));
        cmd_list_->Dispatch(gx, gy, 1);

        // Calibration-only Pass 5: 320x180 downsample for automatic Color-to-Depth alignment
        if (use_auto_align && !aligner_.is_locked() && !align_copy_pending_ &&
            has_valid_depth && depth.draw_calls >= 20 &&
            pso_align_ && align_tex_ && align_readback_ &&
            (last_align_dispatch_frame_ == 0 || next_frame >= last_align_dispatch_frame_ + 24))
        {
            cmd_list_->SetPipelineState(pso_align_.Get());
            cmd_list_->SetComputeRootDescriptorTable(1, gpu_desc(0));
            cmd_list_->SetComputeRootDescriptorTable(2, gpu_desc(kAlignUavSlot));
            cmd_list_->Dispatch((DepthAligner::kGridWidth + 7u) / 8u, (DepthAligner::kGridHeight + 7u) / 8u, 1);

            D3D12_RESOURCE_BARRIER ab_in = make_transition(align_tex_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cmd_list_->ResourceBarrier(1, &ab_in);

            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = align_tex_.Get();
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src_loc.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = align_readback_.Get();
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst_loc.PlacedFootprint = align_footprint_;
            cmd_list_->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

            D3D12_RESOURCE_BARRIER ab_out = make_transition(align_tex_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cmd_list_->ResourceBarrier(1, &ab_out);

            align_copy_pending_ = true;
            align_copy_frame_ = next_frame;
            last_align_dispatch_frame_ = next_frame;
        }

        {
            D3D12_RESOURCE_BARRIER b = make_transition(prep_depth_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            cmd_list_->ResourceBarrier(1, &b);
        }

        // Pass 2: CS_StereoSynthesize (LDS-cached [64, 1, 1] scanline tiles)
        cmd_list_->SetPipelineState(pso_synth_.Get());
        cmd_list_->SetComputeRootDescriptorTable(1, gpu_desc(3));
        cmd_list_->SetComputeRootDescriptorTable(2, gpu_desc(5));
        cmd_list_->Dispatch((out_w + 63u) / 64u, out_h, 1);

        {
            D3D12_RESOURCE_BARRIER b[2] = {
                make_transition(raw_left_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                make_transition(raw_right_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            };
            cmd_list_->ResourceBarrier(2, b);
        }

        // Pass 3: CS_TemporalInpaint
        const UINT inpaint_srv_base = kPass3Base + slot * kPass3Stride;
        const UINT inpaint_uav_base = inpaint_srv_base + 5u;
        cmd_list_->SetPipelineState(pso_inpaint_.Get());
        cmd_list_->SetComputeRootDescriptorTable(1, gpu_desc(inpaint_srv_base));
        cmd_list_->SetComputeRootDescriptorTable(2, gpu_desc(inpaint_uav_base));
        cmd_list_->Dispatch(gx, gy, 1);

        // Optional Pass 4: Desktop Preview
        const bool do_preview =
            settings.desktop_preview_mode != static_cast<int32_t>(DesktopPreviewMode::Off) &&
            is_rgba8_copy_compatible12(bb_desc.Format) &&
            bb_desc.SampleDesc.Count == 1;
        if (do_preview) {
            D3D12_RESOURCE_BARRIER b[2] = {
                make_transition(shared_left_[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                make_transition(shared_right_[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            };
            cmd_list_->ResourceBarrier(2, b);

            const UINT prev_srv_base = kPass4Base + slot * kPass4Stride;
            const UINT prev_uav_base = prev_srv_base + 4u;
            cmd_list_->SetPipelineState(pso_preview_.Get());
            cmd_list_->SetComputeRootDescriptorTable(1, gpu_desc(prev_srv_base));
            cmd_list_->SetComputeRootDescriptorTable(2, gpu_desc(prev_uav_base));
            cmd_list_->Dispatch((color_w + 7u) / 8u, (color_h + 7u) / 8u, 1);

            D3D12_RESOURCE_BARRIER copy_in[2] = {
                make_transition(preview_tex_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                make_transition(backbuffer, bb_d3d_state, D3D12_RESOURCE_STATE_COPY_DEST),
            };
            cmd_list_->ResourceBarrier(2, copy_in);
            cmd_list_->CopyResource(backbuffer, preview_tex_.Get());
            D3D12_RESOURCE_BARRIER copy_out[2] = {
                make_transition(preview_tex_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                make_transition(backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, bb_d3d_state),
            };
            cmd_list_->ResourceBarrier(2, copy_out);

            // Transition shared outputs back to COMMON for zero-copy cross-process read
            D3D12_RESOURCE_BARRIER to_common[2] = {
                make_transition(shared_left_[slot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
                make_transition(shared_right_[slot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
            };
            cmd_list_->ResourceBarrier(2, to_common);
        } else {
            // Transition shared outputs to COMMON for cross-process / cross-API zero-copy read
            D3D12_RESOURCE_BARRIER to_common[2] = {
                make_transition(shared_left_[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
                make_transition(shared_right_[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
            };
            cmd_list_->ResourceBarrier(2, to_common);
        }

        // Restore internal scratch resources to their persistent resting states
        {
            D3D12_RESOURCE_BARRIER restore[8]{};
            UINT n = 0;
            restore[n++] = make_transition(color_copy_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            if (has_valid_depth && depth_copy_) {
                restore[n++] = make_transition(depth_copy_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            restore[n++] = make_transition(prep_depth_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            restore[n++] = make_transition(raw_left_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            restore[n++] = make_transition(raw_right_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            restore[n++] = make_transition(shared_left_[prev_slot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            restore[n++] = make_transition(shared_right_[prev_slot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            cmd_list_->ResourceBarrier(n, restore);
        }

        if (FAILED(cmd_list_->Close())) {
            return res;
        }

        ID3D12CommandList* lists[1] = { cmd_list_.Get() };
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(shared_fence_.Get(), next_frame);

        slot_fence_val_[slot] = next_frame;
        frame_counter_ = next_frame;
        has_history_ = true;

        out_pub.api = GraphicsApi::D3D12;
        out_pub.adapter_luid_low = luid_low_;
        out_pub.adapter_luid_high = luid_high_;
        out_pub.eye_width = out_w;
        out_pub.eye_height = out_h;
        out_pub.dxgi_format = static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            out_pub.left_handles[i] = reinterpret_cast<uint64_t>(shared_left_handles_[i].get());
            out_pub.right_handles[i] = reinterpret_cast<uint64_t>(shared_right_handles_[i].get());
        }
        out_pub.fence_handle = reinterpret_cast<uint64_t>(fence_handle_.get());
        out_pub.resources_recreated = recreated;

        auto t1 = std::chrono::steady_clock::now();
        res.ok = true;
        res.published_frame_index = next_frame;
        res.published_slot = slot;
        res.gpu_submit_ms = std::chrono::duration<float, std::milli>(t1 - t0).count();
        return res;
    }

private:
    void wait_gpu_idle() {
        if (shared_fence_ && fence_event_ && frame_counter_ > 0) {
            if (shared_fence_->GetCompletedValue() < frame_counter_) {
                shared_fence_->SetEventOnCompletion(frame_counter_, fence_event_.get());
                WaitForSingleObject(fence_event_.get(), 500);
            }
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu_desc(UINT idx) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = desc_heap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(idx) * desc_stride_;
        return h;
    }

    void write_srv(UINT idx, ID3D12Resource* res, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = fmt;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(res, &sd, cpu_desc(idx));
    }

    void write_uav(UINT idx, ID3D12Resource* res, DXGI_FORMAT fmt) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = fmt;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(res, nullptr, &ud, cpu_desc(idx));
    }

    void write_all_descriptors(bool has_valid_depth) {
        const DXGI_FORMAT color_srv_fmt = to_color_srv_dxgi12(color_fmt_);
        const DXGI_FORMAT depth_srv_fmt = has_valid_depth ? to_depth_srv_dxgi12(depth_fmt_) : DXGI_FORMAT_R32_FLOAT;
        ID3D12Resource* depth_r = has_valid_depth ? depth_copy_.Get() : nullptr;

        // Pass 1: [0] depth SRV, [1] color SRV, [2] prep_depth UAV
        write_srv(0, depth_r, depth_srv_fmt);
        write_srv(1, color_copy_.Get(), color_srv_fmt);
        write_uav(2, prep_depth_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

        // Pass 2: [3..4] color, prep_depth SRVs; [5..6] raw_L, raw_R UAVs
        write_srv(3, color_copy_.Get(), color_srv_fmt);
        write_srv(4, prep_depth_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        write_uav(5, raw_left_.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
        write_uav(6, raw_right_.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);

        // Pass 3 (all ring slots)
        for (UINT s = 0; s < kRingSlots; ++s) {
            const UINT prev_s = (s + kRingSlots - 1u) % kRingSlots;
            const UINT base = kPass3Base + s * kPass3Stride;
            write_srv(base + 0u, raw_left_.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            write_srv(base + 1u, raw_right_.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            write_srv(base + 2u, prep_depth_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            write_srv(base + 3u, shared_left_[prev_s].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            write_srv(base + 4u, shared_right_[prev_s].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            write_uav(base + 5u, shared_left_[s].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            write_uav(base + 6u, shared_right_[s].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
        }

        // Pass 4 Preview (all ring slots)
        for (UINT s = 0; s < kRingSlots; ++s) {
            const UINT base = kPass4Base + s * kPass4Stride;
            write_srv(base + 0u, shared_left_[s].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            write_srv(base + 1u, shared_right_[s].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            write_srv(base + 2u, prep_depth_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            write_srv(base + 3u, raw_left_.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            write_uav(base + 4u, preview_tex_.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
        }

        if (align_tex_) {
            write_uav(kAlignUavSlot, align_tex_.Get(), DXGI_FORMAT_R8G8_UNORM);
        }
    }

    bool create_tex2d(
        uint32_t w, uint32_t h, DXGI_FORMAT fmt,
        D3D12_RESOURCE_FLAGS flags, D3D12_HEAP_FLAGS heap_flags,
        D3D12_RESOURCE_STATES init_state, ComPtr<ID3D12Resource>& out_res)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Flags = flags;
        return SUCCEEDED(device_->CreateCommittedResource(&hp, heap_flags, &rd, init_state, nullptr, IID_PPV_ARGS(&out_res)));
    }

    bool ensure_color_and_output_resources(
        uint32_t color_w, uint32_t color_h, DXGI_FORMAT color_fmt,
        uint32_t out_w, uint32_t out_h, bool& out_recreated)
    {
        if (color_copy_ && color_w_ == color_w && color_h_ == color_h &&
            color_fmt_ == color_fmt && out_w_ == out_w && out_h_ == out_h) {
            return true;
        }

        wait_gpu_idle();
        release_sized_resources();

        if (!create_tex2d(color_w, color_h, color_fmt, D3D12_RESOURCE_FLAG_NONE, D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, color_copy_) ||
            !create_tex2d(out_w, out_h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, prep_depth_) ||
            !create_tex2d(out_w, out_h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, raw_left_) ||
            !create_tex2d(out_w, out_h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, raw_right_) ||
            !create_tex2d(color_w, color_h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, preview_tex_)) {
            release_sized_resources();
            return false;
        }

        const auto shared_res_flags =
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
            D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            if (!create_tex2d(out_w, out_h, DXGI_FORMAT_R8G8B8A8_UNORM, shared_res_flags, D3D12_HEAP_FLAG_SHARED, D3D12_RESOURCE_STATE_COMMON, shared_left_[i]) ||
                !create_tex2d(out_w, out_h, DXGI_FORMAT_R8G8B8A8_UNORM, shared_res_flags, D3D12_HEAP_FLAG_SHARED, D3D12_RESOURCE_STATE_COMMON, shared_right_[i])) {
                release_sized_resources();
                return false;
            }
            HANDLE hl = nullptr, hr = nullptr;
            if (FAILED(device_->CreateSharedHandle(shared_left_[i].Get(), nullptr, GENERIC_ALL, nullptr, &hl)) ||
                FAILED(device_->CreateSharedHandle(shared_right_[i].Get(), nullptr, GENERIC_ALL, nullptr, &hr))) {
                if (hl) CloseHandle(hl);
                if (hr) CloseHandle(hr);
                release_sized_resources();
                return false;
            }
            shared_left_handles_[i].reset(hl);
            shared_right_handles_[i].reset(hr);
        }

        color_w_ = color_w;
        color_h_ = color_h;
        color_fmt_ = color_fmt;
        out_w_ = out_w;
        out_h_ = out_h;
        has_history_ = false;
        aligner_.reset();
        align_copy_pending_ = false;
        last_align_dispatch_frame_ = 0;
        descriptors_dirty_ = true;
        out_recreated = true;
        return true;
    }

    bool ensure_depth_copy(uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
        const DXGI_FORMAT typeless = to_typeless_depth_dxgi12(fmt);
        if (depth_copy_ && depth_w_ == w && depth_h_ == h && depth_fmt_ == typeless) {
            return true;
        }
        wait_gpu_idle();
        depth_copy_.Reset();
        if (!create_tex2d(w, h, typeless, D3D12_RESOURCE_FLAG_NONE, D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, depth_copy_)) {
            return false;
        }
        depth_w_ = w;
        depth_h_ = h;
        depth_fmt_ = typeless;
        descriptors_dirty_ = true;
        return true;
    }

    void release_sized_resources() {
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            shared_left_handles_[i].reset();
            shared_right_handles_[i].reset();
            shared_left_[i].Reset();
            shared_right_[i].Reset();
            slot_fence_val_[i] = 0;
        }
        preview_tex_.Reset();
        raw_left_.Reset();
        raw_right_.Reset();
        prep_depth_.Reset();
        depth_copy_.Reset();
        color_copy_.Reset();
        color_w_ = color_h_ = out_w_ = out_h_ = depth_w_ = depth_h_ = 0;
        color_fmt_ = depth_fmt_ = DXGI_FORMAT_UNKNOWN;
        has_history_ = false;
        descriptors_dirty_ = true;
    }

    bool initialized_ = false;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandAllocator> cmd_alloc_[kRingSlots];
    ComPtr<ID3D12GraphicsCommandList> cmd_list_;
    ComPtr<ID3D12DescriptorHeap> desc_heap_;
    UINT desc_stride_ = 0;
    ComPtr<ID3D12RootSignature> root_sig_;
    ComPtr<ID3D12PipelineState> pso_prepare_;
    ComPtr<ID3D12PipelineState> pso_synth_;
    ComPtr<ID3D12PipelineState> pso_inpaint_;
    ComPtr<ID3D12PipelineState> pso_preview_;
    ComPtr<ID3D12PipelineState> pso_align_;
    ComPtr<ID3D12Resource> align_tex_;
    ComPtr<ID3D12Resource> align_readback_;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT align_footprint_{};
    DepthAligner aligner_;
    bool align_copy_pending_ = false;
    uint64_t align_copy_frame_ = 0;
    uint64_t last_align_dispatch_frame_ = 0;
    std::string last_align_status_ = "Calibrating...";
    ComPtr<ID3D12Resource> cb_upload_;
    uint8_t* cb_mapped_ = nullptr;

    ComPtr<ID3D12Fence> shared_fence_;
    UniqueHandle fence_handle_;
    UniqueHandle fence_event_;
    uint64_t slot_fence_val_[kRingSlots] = {};

    ComPtr<ID3D12Resource> color_copy_;
    ComPtr<ID3D12Resource> depth_copy_;
    ComPtr<ID3D12Resource> prep_depth_;
    ComPtr<ID3D12Resource> raw_left_;
    ComPtr<ID3D12Resource> raw_right_;
    ComPtr<ID3D12Resource> preview_tex_;
    ComPtr<ID3D12Resource> shared_left_[kRingSlots];
    ComPtr<ID3D12Resource> shared_right_[kRingSlots];
    UniqueHandle shared_left_handles_[kRingSlots];
    UniqueHandle shared_right_handles_[kRingSlots];

    uint32_t luid_low_ = 0;
    int32_t luid_high_ = 0;
    uint32_t color_w_ = 0, color_h_ = 0;
    uint32_t out_w_ = 0, out_h_ = 0;
    uint32_t depth_w_ = 0, depth_h_ = 0;
    DXGI_FORMAT color_fmt_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT depth_fmt_ = DXGI_FORMAT_UNKNOWN;
    uint64_t frame_counter_ = 0;
    bool has_history_ = false;
    bool descriptors_dirty_ = true;
};

} // namespace

std::unique_ptr<IStereoDibrEngine> create_d3d12_stereo_engine() {
    return std::make_unique<StereoDibrD3D12>();
}

} // namespace depthxr
