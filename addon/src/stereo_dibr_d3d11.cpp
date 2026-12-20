#include "stereo_engine_common.hpp"

#include <d3d11_4.h>
#include <dxgi1_2.h>

#include <chrono>

using Microsoft::WRL::ComPtr;

namespace depthxr {

namespace {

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
        if (device_->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
            return engine_start_failed("Direct3D 11",
                "the game created its device below feature level 11_0, which the compute shaders need.");
        }
        device_->GetImmediateContext(&context_);

        device_.As(&device5_);
        if (context_) {
            context_.As(&context4_);
        }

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

        ComPtr<ID3DBlob> b_prep, b_synth, b_inpaint, b_prev, b_align;
        if (!compile_stereo_cs("D3D11", "CS_PrepareDepth", b_prep) ||
            !compile_stereo_cs("D3D11", "CS_StereoSynthesize", b_synth) ||
            !compile_stereo_cs("D3D11", "CS_TemporalInpaint", b_inpaint) ||
            !compile_stereo_cs("D3D11", "CS_DesktopPreview", b_prev) ||
            !compile_stereo_cs("D3D11", "CS_DownsampleAlign", b_align)) {
            return engine_start_failed("Direct3D 11", "a shader did not compile.");
        }

        if (FAILED(device_->CreateComputeShader(b_prep->GetBufferPointer(), b_prep->GetBufferSize(), nullptr, &cs_prepare_)) ||
            FAILED(device_->CreateComputeShader(b_synth->GetBufferPointer(), b_synth->GetBufferSize(), nullptr, &cs_synth_)) ||
            FAILED(device_->CreateComputeShader(b_inpaint->GetBufferPointer(), b_inpaint->GetBufferSize(), nullptr, &cs_inpaint_)) ||
            FAILED(device_->CreateComputeShader(b_prev->GetBufferPointer(), b_prev->GetBufferSize(), nullptr, &cs_preview_)) ||
            FAILED(device_->CreateComputeShader(b_align->GetBufferPointer(), b_align->GetBufferSize(), nullptr, &cs_align_))) {
            return engine_start_failed("Direct3D 11", "the device rejected a compute shader.");
        }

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

        ComPtr<ID3DBlob> b_vs, b_ps, b_err;
        if (SUCCEEDED(D3DCompile(kFullscreenBlitHlsl, std::strlen(kFullscreenBlitHlsl), "blit.hlsl", nullptr, nullptr, "VS_Full", "vs_5_0", 0, 0, &b_vs, &b_err)) &&
            SUCCEEDED(D3DCompile(kFullscreenBlitHlsl, std::strlen(kFullscreenBlitHlsl), "blit.hlsl", nullptr, nullptr, "PS_Full", "ps_5_0", 0, 0, &b_ps, &b_err))) {
            device_->CreateVertexShader(b_vs->GetBufferPointer(), b_vs->GetBufferSize(), nullptr, &vs_blit_);
            device_->CreatePixelShader(b_ps->GetBufferPointer(), b_ps->GetBufferSize(), nullptr, &ps_blit_);
        }

        D3D11_BUFFER_DESC cb_desc{};
        cb_desc.ByteWidth = sizeof(StereoGpuCB);
        cb_desc.Usage = D3D11_USAGE_DYNAMIC;
        cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&cb_desc, nullptr, &cb_))) {
            return engine_start_failed("Direct3D 11", "the constant buffer could not be created.");
        }

        D3D11_SAMPLER_DESC samp_desc{};
        samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp_desc.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device_->CreateSamplerState(&samp_desc, &linear_sampler_))) {
            return engine_start_failed("Direct3D 11", "the sampler state could not be created.");
        }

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

        if (!ensure_color_and_output_resources(bb_desc.Width, bb_desc.Height, bb_desc.Format, out_w, out_h)) {
            return res;
        }

        if (bb_desc.SampleDesc.Count > 1) {
            ctx->ResolveSubresource(color_copy_.Get(), 0, backbuffer, 0, bb_desc.Format);
        } else {
            ctx->CopyResource(color_copy_.Get(), backbuffer);
        }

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

        const bool has_manual_align = has_manual_depth_alignment(settings);
        const bool use_auto_align = settings.auto_depth_align && !has_manual_align;

        if (use_auto_align && align_copy_pending_ &&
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
                if (rep.locked_now || rep.updated_now) {
                    char amsg[256] = {};
                    std::snprintf(amsg, sizeof(amsg), "[DepthXR] Depth alignment %s: %s",
                        rep.locked_now ? "locked" : "updated", aligner_.status_text().c_str());
                    reshade::log::message(reshade::log::level::info, amsg);
                }
            }
        }

        const DepthAlignmentParams align = resolve_depth_alignment(
            settings, aligner_, use_auto_align, has_manual_align, last_align_status_);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            populate_stereo_gpu_cb(
                *static_cast<StereoGpuCB*>(mapped.pData),
                bb_desc.Width, bb_desc.Height, depth_w, depth_h, out_w, out_h,
                depth, settings, align, head_offset_m, has_valid_depth, has_history_, next_frame);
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

            if (use_auto_align && !align_copy_pending_ &&
                has_valid_depth && depth.draw_calls >= 20 &&
                cs_align_ && align_uav_ && align_staging_ &&
                aligner_.should_sample(next_frame, last_align_dispatch_frame_))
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

        {
            ID3D11ShaderResourceView* srvs[5] = {
                raw_left_srv_.Get(),
                raw_right_srv_.Get(),
                nullptr,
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

        ctx->CSSetShader(saved_cs.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, saved_cb);
        ctx->CSSetSamplers(0, 1, saved_samp);
        ctx->CSSetShaderResources(0, 5, saved_srvs);
        ctx->CSSetUnorderedAccessViews(0, 2, saved_uavs, nullptr);
        for (auto* p : saved_cb) if (p) p->Release();
        for (auto* p : saved_samp) if (p) p->Release();
        for (auto* p : saved_srvs) if (p) p->Release();
        for (auto* p : saved_uavs) if (p) p->Release();

        if (shared_fence_ && context4_) {
            ComPtr<ID3D11DeviceContext4> active_ctx4;
            if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&active_ctx4)))) {
                active_ctx4->Signal(shared_fence_.Get(), next_frame);
            } else {
                context4_->Signal(shared_fence_.Get(), next_frame);
            }
        }
        ctx->Flush();

        frame_counter_ = next_frame;
        has_history_ = true;

        populate_publish_info(
            out_pub, GraphicsApi::D3D11, luid_low_, luid_high_, out_w, out_h,
            shared_left_handles_, shared_right_handles_, fence_handle_, texture_epoch_, first_frame_);

        auto t1 = std::chrono::steady_clock::now();
        res.ok = true;
        res.used_depth = has_valid_depth;
        res.published_frame_index = next_frame;
        res.cpu_ms = std::chrono::duration<float, std::milli>(t1 - t0).count();
        return res;
    }

private:
    // Used when the back buffer cannot take a plain copy of the RGBA8 preview texture (BGRA, 10-bit,
    // multisampled). ReShade puts the game's pipeline state back before it raises reshade_present,
    // so everything that shapes a draw is set explicitly here and restored afterwards.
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

        ComPtr<ID3D11VertexShader> old_vs;
        ComPtr<ID3D11PixelShader> old_ps;
        ComPtr<ID3D11GeometryShader> old_gs;
        ComPtr<ID3D11HullShader> old_hs;
        ComPtr<ID3D11DomainShader> old_ds;
        ComPtr<ID3D11InputLayout> old_il;
        D3D11_PRIMITIVE_TOPOLOGY old_topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ComPtr<ID3D11RenderTargetView> old_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
        ComPtr<ID3D11DepthStencilView> old_dsv;
        ComPtr<ID3D11BlendState> old_blend;
        FLOAT old_blend_factor[4] = {};
        UINT old_sample_mask = 0;
        ComPtr<ID3D11DepthStencilState> old_depth_state;
        UINT old_stencil_ref = 0;
        ComPtr<ID3D11RasterizerState> old_raster;
        ComPtr<ID3D11ShaderResourceView> old_ps_srv;
        ComPtr<ID3D11SamplerState> old_ps_samp;
        D3D11_VIEWPORT old_vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT num_vps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

        ctx->VSGetShader(&old_vs, nullptr, nullptr);
        ctx->PSGetShader(&old_ps, nullptr, nullptr);
        ctx->GSGetShader(&old_gs, nullptr, nullptr);
        ctx->HSGetShader(&old_hs, nullptr, nullptr);
        ctx->DSGetShader(&old_ds, nullptr, nullptr);
        ctx->IAGetInputLayout(&old_il);
        ctx->IAGetPrimitiveTopology(&old_topo);
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtvs[0].GetAddressOf(), &old_dsv);
        ctx->OMGetBlendState(&old_blend, old_blend_factor, &old_sample_mask);
        ctx->OMGetDepthStencilState(&old_depth_state, &old_stencil_ref);
        ctx->RSGetState(&old_raster);
        ctx->PSGetShaderResources(0, 1, &old_ps_srv);
        ctx->PSGetSamplers(0, 1, &old_ps_samp);
        ctx->RSGetViewports(&num_vps, old_vps);

        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>(bb_desc.Width);
        vp.Height = static_cast<float>(bb_desc.Height);
        vp.MaxDepth = 1.0f;

        // Null selects the default state objects: no blending, back-face culling with scissor off,
        // which the clockwise full-screen triangle passes. No depth buffer is bound.
        ID3D11RenderTargetView* rtvs[1] = { rtv.Get() };
        ID3D11ShaderResourceView* srvs[1] = { preview_srv_.Get() };
        ID3D11SamplerState* samps[1] = { linear_sampler_.Get() };
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        ctx->OMSetDepthStencilState(nullptr, 0);
        ctx->RSSetState(nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs_blit_.Get(), nullptr, 0);
        ctx->PSSetShader(ps_blit_.Get(), nullptr, 0);
        ctx->GSSetShader(nullptr, nullptr, 0);
        ctx->HSSetShader(nullptr, nullptr, 0);
        ctx->DSSetShader(nullptr, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, srvs);
        ctx->PSSetSamplers(0, 1, samps);
        ctx->Draw(3, 0);

        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtvs[0].GetAddressOf(), old_dsv.Get());
        ctx->OMSetBlendState(old_blend.Get(), old_blend_factor, old_sample_mask);
        ctx->OMSetDepthStencilState(old_depth_state.Get(), old_stencil_ref);
        ctx->RSSetState(old_raster.Get());
        ctx->RSSetViewports(num_vps, old_vps);
        ctx->IASetInputLayout(old_il.Get());
        ctx->IASetPrimitiveTopology(old_topo);
        ctx->VSSetShader(old_vs.Get(), nullptr, 0);
        ctx->PSSetShader(old_ps.Get(), nullptr, 0);
        ctx->GSSetShader(old_gs.Get(), nullptr, 0);
        ctx->HSSetShader(old_hs.Get(), nullptr, 0);
        ctx->DSSetShader(old_ds.Get(), nullptr, 0);
        ctx->PSSetShaderResources(0, 1, old_ps_srv.GetAddressOf());
        ctx->PSSetSamplers(0, 1, old_ps_samp.GetAddressOf());
    }

    bool ensure_color_and_output_resources(
        uint32_t color_w, uint32_t color_h, DXGI_FORMAT color_fmt,
        uint32_t out_w, uint32_t out_h)
    {
        if (color_copy_ && color_w_ == color_w && color_h_ == color_h &&
            color_fmt_ == color_fmt && out_w_ == out_w && out_h_ == out_h) {
            return true;
        }

        release_sized_resources();

        D3D11_TEXTURE2D_DESC cdesc{};
        cdesc.Width = color_w;
        cdesc.Height = color_h;
        cdesc.MipLevels = 1;
        cdesc.ArraySize = 1;
        cdesc.Format = to_color_copy_dxgi(color_fmt);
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
        texture_epoch_ += 1;
        first_frame_ = frame_counter_ + 1;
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
    uint32_t texture_epoch_ = 0;
    uint64_t first_frame_ = 0;
    bool has_history_ = false;
};

}

std::unique_ptr<IStereoDibrEngine> create_d3d11_stereo_engine() {
    return std::make_unique<StereoDibrD3D11>();
}

}
