#include "stereo_engine.hpp"
#include "stereo_dibr_hlsl.hpp"

#include <depthxr/depth_aligner.hpp>
#include <depthxr/win_sync.hpp>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

using Microsoft::WRL::ComPtr;

namespace depthxr {

namespace {

DXGI_FORMAT to_typeless_depth_dxgi(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_D32_FLOAT:          return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:  return DXGI_FORMAT_R24G8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:          return DXGI_FORMAT_R16_TYPELESS;
        default:                             return fmt;
    }
}

DXGI_FORMAT to_depth_srv_dxgi(DXGI_FORMAT fmt) noexcept {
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

DXGI_FORMAT to_color_srv_dxgi(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return fmt;
    }
}

bool is_rgba8_copy_compatible(DXGI_FORMAT fmt) noexcept {
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
           fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS;
}

bool compile_cs(const char* entry, ComPtr<ID3DBlob>& out_blob) {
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
            std::string msg = std::string("[DepthXR D3D11] HLSL compile error in ") + entry + ": " +
                              static_cast<const char*>(errors->GetBufferPointer());
            reshade::log::message(reshade::log::level::error, msg.c_str());
        }
        return false;
    }
    return true;
}

const char* kFullscreenBlitHlsl = R"(
Texture2D<float4> gBlitTex : register(t0);
SamplerState gBlitSamp : register(s0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VS_Full(uint vid : SV_VertexID) {
    VSOut o;
    o.uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}
float4 PS_Full(VSOut i) : SV_Target {
    return gBlitTex.SampleLevel(gBlitSamp, i.uv, 0);
}
)";

class StereoDibrD3D11 final : public IStereoDibrEngine {
public:
    ~StereoDibrD3D11() override { shutdown(); }

    bool initialize(reshade::api::device* rs_device) override {
        shutdown();
        if (!rs_device || rs_device->get_api() != reshade::api::device_api::d3d11) {
            return false;
        }

        auto* raw_dev = reinterpret_cast<ID3D11Device*>(rs_device->get_native());
        if (!raw_dev) return false;
        device_ = raw_dev;
        device_->GetImmediateContext(&context_);

        // Query D3D11.4 interfaces for zero-copy cross-process GPU fence synchronization
        device_.As(&device5_);
        if (context_) {
            context_.As(&context4_);
        }

        // Query GPU adapter LUID
        ComPtr<IDXGIDevice> dxgi_dev;
        if (SUCCEEDED(device_.As(&dxgi_dev))) {
            ComPtr<IDXGIAdapter> adapter;
            if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter))) {
                DXGI_ADAPTER_DESC desc{};
                if (SUCCEEDED(adapter->GetDesc(&desc))) {
                    luid_low_ = desc.AdapterLuid.LowPart;
                    luid_high_ = desc.AdapterLuid.HighPart;
                }
            }
        }

        // Compile 5 compute shaders (Passes 1-4 + calibration-only CS_DownsampleAlign)
        ComPtr<ID3DBlob> b_prep, b_synth, b_inpaint, b_prev, b_align;
        if (!compile_cs("CS_PrepareDepth", b_prep) ||
            !compile_cs("CS_StereoSynthesize", b_synth) ||
            !compile_cs("CS_TemporalInpaint", b_inpaint) ||
            !compile_cs("CS_DesktopPreview", b_prev) ||
            !compile_cs("CS_DownsampleAlign", b_align)) {
            return false;
        }

        if (FAILED(device_->CreateComputeShader(b_prep->GetBufferPointer(), b_prep->GetBufferSize(), nullptr, &cs_prepare_)) ||
            FAILED(device_->CreateComputeShader(b_synth->GetBufferPointer(), b_synth->GetBufferSize(), nullptr, &cs_synth_)) ||
            FAILED(device_->CreateComputeShader(b_inpaint->GetBufferPointer(), b_inpaint->GetBufferSize(), nullptr, &cs_inpaint_)) ||
            FAILED(device_->CreateComputeShader(b_prev->GetBufferPointer(), b_prev->GetBufferSize(), nullptr, &cs_preview_)) ||
            FAILED(device_->CreateComputeShader(b_align->GetBufferPointer(), b_align->GetBufferSize(), nullptr, &cs_align_))) {
            return false;
        }

        // Small 320x180 RG8 GPU + CPU staging textures used ONLY during initial 2-frame auto-alignment
        {
            D3D11_TEXTURE2D_DESC ad{};
            ad.Width = DepthAligner::kGridWidth;
            ad.Height = DepthAligner::kGridHeight;
            ad.MipLevels = 1;
            ad.ArraySize = 1;
            ad.Format = DXGI_FORMAT_R8G8_UNORM;
            ad.SampleDesc.Count = 1;
            ad.Usage = D3D11_USAGE_DEFAULT;
            ad.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            if (SUCCEEDED(device_->CreateTexture2D(&ad, nullptr, &align_tex_))) {
                device_->CreateUnorderedAccessView(align_tex_.Get(), nullptr, &align_uav_);
            }
            ad.Usage = D3D11_USAGE_STAGING;
            ad.BindFlags = 0;
            ad.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            device_->CreateTexture2D(&ad, nullptr, &align_staging_);
        }
        aligner_.reset();
        align_copy_pending_ = false;
        align_copy_frame_ = 0;
        last_align_dispatch_frame_ = 0;

        // Compile optional fullscreen preview blit shaders (for BGRA / HDR backbuffers)
        ComPtr<ID3DBlob> b_vs, b_ps, b_err;
        if (SUCCEEDED(D3DCompile(kFullscreenBlitHlsl, std::strlen(kFullscreenBlitHlsl), "blit.hlsl", nullptr, nullptr, "VS_Full", "vs_5_0", 0, 0, &b_vs, &b_err)) &&
            SUCCEEDED(D3DCompile(kFullscreenBlitHlsl, std::strlen(kFullscreenBlitHlsl), "blit.hlsl", nullptr, nullptr, "PS_Full", "ps_5_0", 0, 0, &b_ps, &b_err))) {
            device_->CreateVertexShader(b_vs->GetBufferPointer(), b_vs->GetBufferSize(), nullptr, &vs_blit_);
            device_->CreatePixelShader(b_ps->GetBufferPointer(), b_ps->GetBufferSize(), nullptr, &ps_blit_);
        }

        // Constant buffer
        D3D11_BUFFER_DESC cb_desc{};
        cb_desc.ByteWidth = sizeof(StereoGpuCB);
        cb_desc.Usage = D3D11_USAGE_DYNAMIC;
        cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&cb_desc, nullptr, &cb_))) {
            return false;
        }

        // Linear clamp sampler
        D3D11_SAMPLER_DESC samp_desc{};
        samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp_desc.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device_->CreateSamplerState(&samp_desc, &linear_sampler_))) {
            return false;
        }

        // Shared D3D11.4 GPU fence
        if (device5_) {
            if (SUCCEEDED(device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared_fence_)))) {
                HANDLE h_fence = nullptr;
                if (SUCCEEDED(shared_fence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h_fence))) {
                    fence_handle_.reset(h_fence);
                }
            }
        }

        initialized_ = true;
        reshade::log::message(reshade::log::level::info, "[DepthXR] D3D11 Stereo DIBR engine initialized.");
        return true;
    }

    void shutdown() override {
        release_sized_resources();
        fence_handle_.reset();
        shared_fence_.Reset();
        linear_sampler_.Reset();
        cb_.Reset();
        vs_blit_.Reset();
        ps_blit_.Reset();
        align_staging_.Reset();
        align_uav_.Reset();
        align_tex_.Reset();
        cs_align_.Reset();
        cs_preview_.Reset();
        cs_inpaint_.Reset();
        cs_synth_.Reset();
        cs_prepare_.Reset();
        context4_.Reset();
        device5_.Reset();
        context_.Reset();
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
        reshade::api::effect_runtime*,
        reshade::api::command_list* cmd_list,
        reshade::api::resource backbuffer_res,
        const SelectedDepthResult& depth,
        const StereoSettings& settings,
        const float head_offset_m[3],
        bool,
        StereoPublishInfo& out_pub) override
    {
        StereoFrameResult res{};
        if (!initialized_ || backbuffer_res.handle == 0) {
            return res;
        }

        auto t0 = std::chrono::steady_clock::now();

        ID3D11DeviceContext* ctx = context_.Get();
        if (cmd_list && cmd_list->get_native() != 0) {
            ctx = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
        }
        if (!ctx) return res;

        auto* backbuffer = reinterpret_cast<ID3D11Texture2D*>(backbuffer_res.handle);
        D3D11_TEXTURE2D_DESC bb_desc{};
        backbuffer->GetDesc(&bb_desc);
        if (bb_desc.Width < 64 || bb_desc.Height < 64) {
            return res;
        }

        const float scale = std::clamp(settings.output_scale, 0.5f, 1.0f);
        const uint32_t out_w = std::max<uint32_t>(64u, static_cast<uint32_t>(bb_desc.Width * scale) & ~1u);
        const uint32_t out_h = std::max<uint32_t>(64u, static_cast<uint32_t>(bb_desc.Height * scale) & ~1u);

        bool recreated = false;
        if (!ensure_color_and_output_resources(bb_desc.Width, bb_desc.Height, bb_desc.Format, out_w, out_h, recreated)) {
            return res;
        }

        // Copy backbuffer cleanly (handles MSAA swapchains via ResolveSubresource)
        if (bb_desc.SampleDesc.Count > 1) {
            ctx->ResolveSubresource(color_copy_.Get(), 0, backbuffer, 0, to_color_srv_dxgi(bb_desc.Format));
        } else {
            ctx->CopyResource(color_copy_.Get(), backbuffer);
        }

        // Copy depth buffer cleanly when available
        bool has_valid_depth = false;
        uint32_t depth_w = out_w;
        uint32_t depth_h = out_h;
        if (depth.resource.handle != 0) {
            auto* depth_tex = reinterpret_cast<ID3D11Texture2D*>(depth.resource.handle);
            D3D11_TEXTURE2D_DESC d_desc{};
            depth_tex->GetDesc(&d_desc);
            if (d_desc.SampleDesc.Count == 1 && d_desc.Width >= 64 && d_desc.Height >= 64) {
                if (ensure_depth_copy(d_desc.Width, d_desc.Height, d_desc.Format)) {
                    ctx->CopyResource(depth_copy_.Get(), depth_tex);
                    has_valid_depth = true;
                    depth_w = d_desc.Width;
                    depth_h = d_desc.Height;
                }
            }
        }

        // Save D3D11 CS state so we never disturb the game or ReShade
        ComPtr<ID3D11ComputeShader> saved_cs;
        ID3D11Buffer* saved_cb[1] = {};
        ID3D11SamplerState* saved_samp[1] = {};
        ID3D11ShaderResourceView* saved_srvs[5] = {};
        ID3D11UnorderedAccessView* saved_uavs[2] = {};
        ctx->CSGetShader(&saved_cs, nullptr, nullptr);
        ctx->CSGetConstantBuffers(0, 1, saved_cb);
        ctx->CSGetSamplers(0, 1, saved_samp);
        ctx->CSGetShaderResources(0, 5, saved_srvs);
        ctx->CSGetUnorderedAccessViews(0, 2, saved_uavs);

        const uint64_t next_frame = frame_counter_ + 1;
        const uint32_t slot = static_cast<uint32_t>(next_frame % kRingSlots);
        const uint32_t prev_slot = static_cast<uint32_t>((next_frame + kRingSlots - 1) % kRingSlots);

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

        // Consume any completed async auto-alignment readback (non-blocking, zero GPU stall!)
        const bool has_manual_align =
            std::fabs(settings.depth_scale_x - 1.0f) > 0.001f ||
            std::fabs(settings.depth_scale_y - 1.0f) > 0.001f ||
            std::fabs(settings.depth_offset_x) > 0.0005f ||
            std::fabs(settings.depth_offset_y) > 0.0005f ||
            std::fabs(settings.depth_lens_k1) > 0.0005f;
        const bool use_auto_align = settings.auto_depth_align && !has_manual_align;

        if (use_auto_align && !aligner_.is_locked() && align_copy_pending_ &&
            align_staging_ && next_frame >= align_copy_frame_ + 2)
        {
            D3D11_MAPPED_SUBRESOURCE amap{};
            const HRESULT mhr = ctx->Map(align_staging_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &amap);
            if (SUCCEEDED(mhr)) {
                const float aspect = static_cast<float>(out_w) / std::max(static_cast<float>(out_h), 1.0f);
                const DepthAlignFrameReport rep = aligner_.analyze_rg8_frame(
                    static_cast<const uint8_t*>(amap.pData),
                    DepthAligner::kGridWidth, DepthAligner::kGridHeight,
                    amap.RowPitch, aspect);
                ctx->Unmap(align_staging_.Get(), 0);
                align_copy_pending_ = false;
                if (rep.locked_now) {
                    char amsg[256] = {};
                    std::snprintf(amsg, sizeof(amsg), "[DepthXR] Depth alignment locked: %s", aligner_.status_text().c_str());
                    reshade::log::message(reshade::log::level::info, amsg);
                }
            }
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

        // Upload constant buffer
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* cb = static_cast<StereoGpuCB*>(mapped.pData);
            cb->color_size[0] = bb_desc.Width;
            cb->color_size[1] = bb_desc.Height;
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
            // When post-FX lens/overscan warping is active, add +1 px edge dilation (max 4) to cleanly
            // absorb post-process resampling/FXAA rim blur around thin silhouettes.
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
            ctx->Unmap(cb_.Get(), 0);
        }

        ID3D11Buffer* cbs[1] = { cb_.Get() };
        ID3D11SamplerState* samps[1] = { linear_sampler_.Get() };
        ID3D11ShaderResourceView* null_srvs[5] = {};
        ID3D11UnorderedAccessView* null_uavs[2] = {};

        ctx->CSSetConstantBuffers(0, 1, cbs);
        ctx->CSSetSamplers(0, 1, samps);

        const uint32_t gx = (out_w + 7u) / 8u;
        const uint32_t gy = (out_h + 7u) / 8u;

        // Pass 1: CS_PrepareDepth (t0 = raw depth, t1 = source color for alpha-matting fur/hair/glass snap)
        {
            ID3D11ShaderResourceView* srvs[2] = {
                has_valid_depth ? depth_copy_srv_.Get() : nullptr,
                color_copy_srv_.Get()
            };
            ID3D11UnorderedAccessView* uavs[1] = { prep_depth_uav_.Get() };
            ctx->CSSetShader(cs_prepare_.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 2, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(gx, gy, 1);

            // Calibration-only Pass 5: 320x180 downsample for automatic Color-to-Depth UV alignment
            // Dispatches at most once every 24 frames ONLY until 2 frames agree (~0.01 ms GPU, then 0 ms forever!)
            if (use_auto_align && !aligner_.is_locked() && !align_copy_pending_ &&
                has_valid_depth && depth.draw_calls >= 20 &&
                cs_align_ && align_uav_ && align_staging_ &&
                (last_align_dispatch_frame_ == 0 || next_frame >= last_align_dispatch_frame_ + 24))
            {
                ID3D11UnorderedAccessView* auav[1] = { align_uav_.Get() };
                ctx->CSSetShader(cs_align_.Get(), nullptr, 0);
                ctx->CSSetUnorderedAccessViews(0, 1, auav, nullptr);
                ctx->Dispatch((DepthAligner::kGridWidth + 7u) / 8u, (DepthAligner::kGridHeight + 7u) / 8u, 1);
                ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
                ctx->CopyResource(align_staging_.Get(), align_tex_.Get());
                align_copy_pending_ = true;
                align_copy_frame_ = next_frame;
                last_align_dispatch_frame_ = next_frame;
            } else {
                ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
            }
            ctx->CSSetShaderResources(0, 2, null_srvs);
        }

        // Pass 2: CS_StereoSynthesize (LDS-cached [64, 1, 1] scanline tiles)
        {
            ID3D11ShaderResourceView* srvs[2] = { color_copy_srv_.Get(), prep_depth_srv_.Get() };
            ID3D11UnorderedAccessView* uavs[2] = { raw_left_uav_.Get(), raw_right_uav_.Get() };
            ctx->CSSetShader(cs_synth_.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 2, srvs);
            ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            ctx->Dispatch((out_w + 63u) / 64u, out_h, 1);
            ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
            ctx->CSSetShaderResources(0, 2, null_srvs);
        }

        // Pass 3: CS_TemporalInpaint -> writes directly to Shared Left[slot] & Right[slot]
        {
            ID3D11ShaderResourceView* srvs[5] = {
                raw_left_srv_.Get(),
                raw_right_srv_.Get(),
                prep_depth_srv_.Get(),
                shared_left_srv_[prev_slot].Get(),
                shared_right_srv_[prev_slot].Get()
            };
            ID3D11UnorderedAccessView* uavs[2] = {
                shared_left_uav_[slot].Get(),
                shared_right_uav_[slot].Get()
            };
            ctx->CSSetShader(cs_inpaint_.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 5, srvs);
            ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            ctx->Dispatch(gx, gy, 1);
            ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
            ctx->CSSetShaderResources(0, 5, null_srvs);
        }

        // Pass 4 (Optional): Local Desktop Diagnostic Preview
        if (settings.desktop_preview_mode != static_cast<int32_t>(DesktopPreviewMode::Off) && preview_tex_) {
            ID3D11ShaderResourceView* srvs[4] = {
                shared_left_srv_[slot].Get(),
                shared_right_srv_[slot].Get(),
                prep_depth_srv_.Get(),
                raw_left_srv_.Get()
            };
            ID3D11UnorderedAccessView* uavs[1] = { preview_uav_.Get() };
            ctx->CSSetShader(cs_preview_.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 4, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch((bb_desc.Width + 7u) / 8u, (bb_desc.Height + 7u) / 8u, 1);
            ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
            ctx->CSSetShaderResources(0, 4, null_srvs);

            if (is_rgba8_copy_compatible(bb_desc.Format) && bb_desc.SampleDesc.Count == 1) {
                ctx->CopyResource(backbuffer, preview_tex_.Get());
            } else if (vs_blit_ && ps_blit_) {
                blit_preview_to_backbuffer(ctx, backbuffer, bb_desc);
            }
        }

        // Restore D3D11 CS state
        ctx->CSSetShader(saved_cs.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, saved_cb);
        ctx->CSSetSamplers(0, 1, saved_samp);
        ctx->CSSetShaderResources(0, 5, saved_srvs);
        ctx->CSSetUnorderedAccessViews(0, 2, saved_uavs, nullptr);
        for (auto* p : saved_cb) if (p) p->Release();
        for (auto* p : saved_samp) if (p) p->Release();
        for (auto* p : saved_srvs) if (p) p->Release();
        for (auto* p : saved_uavs) if (p) p->Release();

        // Signal cross-process shared GPU fence so DepthXRHost can zero-copy consume immediately!
        if (shared_fence_ && context4_) {
            ComPtr<ID3D11DeviceContext4> active_ctx4;
            if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&active_ctx4)))) {
                active_ctx4->Signal(shared_fence_.Get(), next_frame);
            } else {
                context4_->Signal(shared_fence_.Get(), next_frame);
            }
            ctx->Flush();
        } else {
            ctx->Flush();
        }

        frame_counter_ = next_frame;
        has_history_ = true;

        out_pub.api = GraphicsApi::D3D11;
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
    void blit_preview_to_backbuffer(
        ID3D11DeviceContext* ctx,
        ID3D11Texture2D* backbuffer,
        const D3D11_TEXTURE2D_DESC& bb_desc)
    {
        D3D11_RENDER_TARGET_VIEW_DESC rtv_desc{};
        rtv_desc.Format = to_color_srv_dxgi(bb_desc.Format);
        rtv_desc.ViewDimension = (bb_desc.SampleDesc.Count > 1)
            ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(device_->CreateRenderTargetView(backbuffer, &rtv_desc, &rtv))) {
            return;
        }

        // Save minimal graphics state
        ComPtr<ID3D11VertexShader> old_vs;
        ComPtr<ID3D11PixelShader> old_ps;
        ComPtr<ID3D11InputLayout> old_il;
        D3D11_PRIMITIVE_TOPOLOGY old_topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        ID3D11RenderTargetView* old_rtvs[1] = {};
        ID3D11DepthStencilView* old_dsv = nullptr;
        ID3D11ShaderResourceView* old_ps_srv[1] = {};
        ID3D11SamplerState* old_ps_samp[1] = {};
        D3D11_VIEWPORT old_vp{};
        UINT num_vp = 1;

        ctx->VSGetShader(&old_vs, nullptr, nullptr);
        ctx->PSGetShader(&old_ps, nullptr, nullptr);
        ctx->IAGetInputLayout(&old_il);
        ctx->IAGetPrimitiveTopology(&old_topo);
        ctx->OMGetRenderTargets(1, old_rtvs, &old_dsv);
        ctx->PSGetShaderResources(0, 1, old_ps_srv);
        ctx->PSGetSamplers(0, 1, old_ps_samp);
        ctx->RSGetViewports(&num_vp, &old_vp);

        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>(bb_desc.Width);
        vp.Height = static_cast<float>(bb_desc.Height);
        vp.MaxDepth = 1.0f;

        ID3D11RenderTargetView* rtvs[1] = { rtv.Get() };
        ID3D11ShaderResourceView* srvs[1] = { preview_srv_.Get() };
        ID3D11SamplerState* samps[1] = { linear_sampler_.Get() };
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs_blit_.Get(), nullptr, 0);
        ctx->PSSetShader(ps_blit_.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 1, srvs);
        ctx->PSSetSamplers(0, 1, samps);
        ctx->Draw(3, 0);

        // Restore
        ctx->OMSetRenderTargets(1, old_rtvs, old_dsv);
        ctx->RSSetViewports(num_vp, &old_vp);
        ctx->IASetInputLayout(old_il.Get());
        ctx->IASetPrimitiveTopology(old_topo);
        ctx->VSSetShader(old_vs.Get(), nullptr, 0);
        ctx->PSSetShader(old_ps.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 1, old_ps_srv);
        ctx->PSSetSamplers(0, 1, old_ps_samp);
        if (old_rtvs[0]) old_rtvs[0]->Release();
        if (old_dsv) old_dsv->Release();
        if (old_ps_srv[0]) old_ps_srv[0]->Release();
        if (old_ps_samp[0]) old_ps_samp[0]->Release();
    }

    bool ensure_color_and_output_resources(
        uint32_t color_w, uint32_t color_h, DXGI_FORMAT color_fmt,
        uint32_t out_w, uint32_t out_h, bool& out_recreated)
    {
        if (color_copy_ && color_w_ == color_w && color_h_ == color_h &&
            color_fmt_ == color_fmt && out_w_ == out_w && out_h_ == out_h) {
            return true;
        }

        release_sized_resources();

        // Color copy matching backbuffer format
        D3D11_TEXTURE2D_DESC cdesc{};
        cdesc.Width = color_w;
        cdesc.Height = color_h;
        cdesc.MipLevels = 1;
        cdesc.ArraySize = 1;
        cdesc.Format = color_fmt;
        cdesc.SampleDesc.Count = 1;
        cdesc.Usage = D3D11_USAGE_DEFAULT;
        cdesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&cdesc, nullptr, &color_copy_))) {
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC csrv{};
        csrv.Format = to_color_srv_dxgi(color_fmt);
        csrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        csrv.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(color_copy_.Get(), &csrv, &color_copy_srv_))) {
            return false;
        }

        // Prepared depth/disparity buffer (RGBA16F)
        auto create_rw_tex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, UINT misc_flags,
                                 ComPtr<ID3D11Texture2D>& tex,
                                 ComPtr<ID3D11ShaderResourceView>& srv,
                                 ComPtr<ID3D11UnorderedAccessView>& uav) -> bool {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = w;
            td.Height = h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = fmt;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            td.MiscFlags = misc_flags;
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex))) return false;
            if (FAILED(device_->CreateShaderResourceView(tex.Get(), nullptr, &srv))) return false;
            if (FAILED(device_->CreateUnorderedAccessView(tex.Get(), nullptr, &uav))) return false;
            return true;
        };

        if (!create_rw_tex(out_w, out_h, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, prep_depth_, prep_depth_srv_, prep_depth_uav_) ||
            !create_rw_tex(out_w, out_h, DXGI_FORMAT_R8G8B8A8_UNORM, 0, raw_left_, raw_left_srv_, raw_left_uav_) ||
            !create_rw_tex(out_w, out_h, DXGI_FORMAT_R8G8B8A8_UNORM, 0, raw_right_, raw_right_srv_, raw_right_uav_) ||
            !create_rw_tex(color_w, color_h, DXGI_FORMAT_R8G8B8A8_UNORM, 0, preview_tex_, preview_srv_, preview_uav_)) {
            release_sized_resources();
            return false;
        }

        // Shared Zero-Copy Left & Right Eye Ring Buffers (NT Shared Handles!)
        const UINT shared_flags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            if (!create_rw_tex(out_w, out_h, DXGI_FORMAT_R8G8B8A8_UNORM, shared_flags,
                               shared_left_[i], shared_left_srv_[i], shared_left_uav_[i]) ||
                !create_rw_tex(out_w, out_h, DXGI_FORMAT_R8G8B8A8_UNORM, shared_flags,
                               shared_right_[i], shared_right_srv_[i], shared_right_uav_[i])) {
                release_sized_resources();
                return false;
            }

            ComPtr<IDXGIResource1> res_l, res_r;
            HANDLE hl = nullptr, hr = nullptr;
            if (FAILED(shared_left_[i].As(&res_l)) ||
                FAILED(res_l->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &hl)) ||
                FAILED(shared_right_[i].As(&res_r)) ||
                FAILED(res_r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &hr))) {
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
        out_recreated = true;
        return true;
    }

    bool ensure_depth_copy(uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
        const DXGI_FORMAT typeless = to_typeless_depth_dxgi(fmt);
        if (depth_copy_ && depth_w_ == w && depth_h_ == h && depth_fmt_ == typeless) {
            return true;
        }
        depth_copy_.Reset();
        depth_copy_srv_.Reset();

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = typeless;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &depth_copy_))) {
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = to_depth_srv_dxgi(typeless);
        srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(depth_copy_.Get(), &srv, &depth_copy_srv_))) {
            depth_copy_.Reset();
            return false;
        }
        depth_w_ = w;
        depth_h_ = h;
        depth_fmt_ = typeless;
        return true;
    }

    void release_sized_resources() {
        for (uint32_t i = 0; i < kRingSlots; ++i) {
            shared_left_handles_[i].reset();
            shared_right_handles_[i].reset();
            shared_left_uav_[i].Reset();
            shared_left_srv_[i].Reset();
            shared_left_[i].Reset();
            shared_right_uav_[i].Reset();
            shared_right_srv_[i].Reset();
            shared_right_[i].Reset();
        }
        preview_uav_.Reset();
        preview_srv_.Reset();
        preview_tex_.Reset();
        raw_left_uav_.Reset();
        raw_left_srv_.Reset();
        raw_left_.Reset();
        raw_right_uav_.Reset();
        raw_right_srv_.Reset();
        raw_right_.Reset();
        prep_depth_uav_.Reset();
        prep_depth_srv_.Reset();
        prep_depth_.Reset();
        depth_copy_srv_.Reset();
        depth_copy_.Reset();
        color_copy_srv_.Reset();
        color_copy_.Reset();
        color_w_ = color_h_ = out_w_ = out_h_ = depth_w_ = depth_h_ = 0;
        color_fmt_ = depth_fmt_ = DXGI_FORMAT_UNKNOWN;
        has_history_ = false;
    }

    bool initialized_ = false;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;

    ComPtr<ID3D11ComputeShader> cs_prepare_;
    ComPtr<ID3D11ComputeShader> cs_synth_;
    ComPtr<ID3D11ComputeShader> cs_inpaint_;
    ComPtr<ID3D11ComputeShader> cs_preview_;
    ComPtr<ID3D11ComputeShader> cs_align_;
    ComPtr<ID3D11Texture2D> align_tex_;
    ComPtr<ID3D11UnorderedAccessView> align_uav_;
    ComPtr<ID3D11Texture2D> align_staging_;
    DepthAligner aligner_;
    bool align_copy_pending_ = false;
    uint64_t align_copy_frame_ = 0;
    uint64_t last_align_dispatch_frame_ = 0;
    std::string last_align_status_ = "Calibrating...";
    ComPtr<ID3D11VertexShader> vs_blit_;
    ComPtr<ID3D11PixelShader> ps_blit_;
    ComPtr<ID3D11Buffer> cb_;
    ComPtr<ID3D11SamplerState> linear_sampler_;

    ComPtr<ID3D11Fence> shared_fence_;
    UniqueHandle fence_handle_;

    ComPtr<ID3D11Texture2D> color_copy_;
    ComPtr<ID3D11ShaderResourceView> color_copy_srv_;
    ComPtr<ID3D11Texture2D> depth_copy_;
    ComPtr<ID3D11ShaderResourceView> depth_copy_srv_;

    ComPtr<ID3D11Texture2D> prep_depth_;
    ComPtr<ID3D11ShaderResourceView> prep_depth_srv_;
    ComPtr<ID3D11UnorderedAccessView> prep_depth_uav_;

    ComPtr<ID3D11Texture2D> raw_left_;
    ComPtr<ID3D11ShaderResourceView> raw_left_srv_;
    ComPtr<ID3D11UnorderedAccessView> raw_left_uav_;

    ComPtr<ID3D11Texture2D> raw_right_;
    ComPtr<ID3D11ShaderResourceView> raw_right_srv_;
    ComPtr<ID3D11UnorderedAccessView> raw_right_uav_;

    ComPtr<ID3D11Texture2D> preview_tex_;
    ComPtr<ID3D11ShaderResourceView> preview_srv_;
    ComPtr<ID3D11UnorderedAccessView> preview_uav_;

    ComPtr<ID3D11Texture2D> shared_left_[kRingSlots];
    ComPtr<ID3D11ShaderResourceView> shared_left_srv_[kRingSlots];
    ComPtr<ID3D11UnorderedAccessView> shared_left_uav_[kRingSlots];
    UniqueHandle shared_left_handles_[kRingSlots];

    ComPtr<ID3D11Texture2D> shared_right_[kRingSlots];
    ComPtr<ID3D11ShaderResourceView> shared_right_srv_[kRingSlots];
    ComPtr<ID3D11UnorderedAccessView> shared_right_uav_[kRingSlots];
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
};

} // namespace

std::unique_ptr<IStereoDibrEngine> create_d3d11_stereo_engine() {
    return std::make_unique<StereoDibrD3D11>();
}

} // namespace depthxr
