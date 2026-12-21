#pragma once

#include "stereo_engine.hpp"
#include "stereo_dibr_hlsl.hpp"

#include <depthxr/depth_aligner.hpp>
#include <depthxr/win_sync.hpp>

#include <d3dcompiler.h>
#include <dxgiformat.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace depthxr {

inline DXGI_FORMAT to_typeless_depth_dxgi(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_D32_FLOAT:            return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_R24G8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:            return DXGI_FORMAT_R16_TYPELESS;
        default:                               return fmt;
    }
}

inline DXGI_FORMAT to_depth_srv_dxgi(DXGI_FORMAT fmt) noexcept {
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

// The eye textures are UNORM and carry the game's display-encoded colour as it is. A view with an
// _SRGB format would decode that colour when it is sampled and the headset image would come out
// too dark, so the engine's copy of an _SRGB back buffer is typeless and is read as UNORM.
inline DXGI_FORMAT to_color_copy_dxgi(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:   return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:   return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:   return DXGI_FORMAT_B8G8R8X8_TYPELESS;
        default:                                return fmt;
    }
}

inline DXGI_FORMAT to_color_srv_dxgi(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:   return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:   return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:   return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:                                return fmt;
    }
}

inline bool is_rgba8_copy_compatible(DXGI_FORMAT fmt) noexcept {
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
           fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS;
}

// Logs why an engine cannot start and returns false, so a failing step reads "return engine_start_failed(...)".
inline bool engine_start_failed(const char* api_tag, const char* reason) {
    const std::string msg = std::string("[DepthXR] The ") + api_tag + " stereo engine cannot start: " + reason;
    reshade::log::message(reshade::log::level::error, msg.c_str());
    return false;
}

inline bool compile_stereo_cs(
    const char* api_tag,
    const char* entry,
    Microsoft::WRL::ComPtr<ID3DBlob>& out_blob)
{
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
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
        char hr_text[32] = {};
        std::snprintf(hr_text, sizeof(hr_text), "HRESULT 0x%08lX", static_cast<unsigned long>(hr));
        const std::string msg = std::string("[DepthXR ") + api_tag + "] HLSL compile error in " + entry + ": " +
                                (errors ? static_cast<const char*>(errors->GetBufferPointer()) : hr_text);
        reshade::log::message(reshade::log::level::error, msg.c_str());
        return false;
    }
    return true;
}

// One clockwise triangle that covers the screen and samples t0 with s0. Both engines draw the
// desktop preview onto the back buffer with it.
inline constexpr char kFullscreenBlitHlsl[] = R"(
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

inline bool compile_blit_shader(const char* entry, const char* target, Microsoft::WRL::ComPtr<ID3DBlob>& out_blob) {
    return SUCCEEDED(D3DCompile(
        kFullscreenBlitHlsl, sizeof(kFullscreenBlitHlsl) - 1, "blit.hlsl",
        nullptr, nullptr, entry, target, 0, 0, &out_blob, nullptr));
}

inline bool resolve_reversed_z(const SelectedDepthResult& depth, const StereoSettings& settings) noexcept {
    if (settings.depth_convention == static_cast<int32_t>(DepthConvention::StandardZ)) {
        return false;
    }
    if (settings.depth_convention == static_cast<int32_t>(DepthConvention::ReversedZ)) {
        return true;
    }
    return depth.detected_reversed_z;
}

inline bool has_manual_depth_alignment(const StereoSettings& settings) noexcept {
    return std::fabs(settings.depth_scale_x - 1.0f) > 0.001f ||
           std::fabs(settings.depth_scale_y - 1.0f) > 0.001f ||
           std::fabs(settings.depth_offset_x) > 0.0005f ||
           std::fabs(settings.depth_offset_y) > 0.0005f ||
           std::fabs(settings.depth_lens_k1) > 0.0005f;
}

inline DepthAlignmentParams resolve_depth_alignment(
    const StereoSettings& settings,
    const DepthAligner& aligner,
    bool use_auto_align,
    bool has_manual_align,
    std::string& out_status)
{
    if (use_auto_align) {
        out_status = aligner.status_text();
        return aligner.params();
    }
    DepthAlignmentParams p{};
    p.scale_x = settings.depth_scale_x;
    p.scale_y = settings.depth_scale_y;
    p.offset_x = settings.depth_offset_x;
    p.offset_y = settings.depth_offset_y;
    p.lens_k1 = settings.depth_lens_k1;
    if (has_manual_align) {
        char mbuf[128] = {};
        std::snprintf(mbuf, sizeof(mbuf), "Manual (scale=%.3f,%.3f lens=%+.3f)", p.scale_x, p.scale_y, p.lens_k1);
        out_status = mbuf;
    } else {
        out_status = "Manual (1:1)";
    }
    return p;
}

inline int32_t effective_edge_dilation_px(int32_t base_px, const DepthAlignmentParams& align) noexcept {
    const bool lens_warped = (std::fabs(align.lens_k1) > 0.005f || std::fabs(align.scale_x - 1.0f) > 0.015f);
    return std::clamp(base_px + (lens_warped ? 1 : 0), 0, 4);
}

inline void populate_stereo_gpu_cb(
    StereoGpuCB& cb,
    uint32_t color_w, uint32_t color_h,
    uint32_t depth_w, uint32_t depth_h,
    uint32_t out_w, uint32_t out_h,
    const SelectedDepthResult& depth,
    const StereoSettings& settings,
    const DepthAlignmentParams& align,
    const float head_offset_m[3],
    bool has_valid_depth,
    bool has_history,
    uint64_t next_frame) noexcept
{
    float vp_ox = 0.0f, vp_oy = 0.0f, vp_sx = 1.0f, vp_sy = 1.0f;
    if (has_valid_depth && depth.viewport_w >= 64.0f && depth.viewport_h >= 64.0f && depth_w > 0 && depth_h > 0) {
        vp_ox = std::clamp(depth.viewport_x / static_cast<float>(depth_w), 0.0f, 0.5f);
        vp_oy = std::clamp(depth.viewport_y / static_cast<float>(depth_h), 0.0f, 0.5f);
        vp_sx = std::clamp(depth.viewport_w / static_cast<float>(depth_w), 0.25f, 1.0f - vp_ox);
        vp_sy = std::clamp(depth.viewport_h / static_cast<float>(depth_h), 0.25f, 1.0f - vp_oy);
    }

    cb.color_size[0] = color_w;
    cb.color_size[1] = color_h;
    cb.depth_size[0] = depth_w;
    cb.depth_size[1] = depth_h;
    cb.out_size[0] = out_w;
    cb.out_size[1] = out_h;
    cb.separation = settings.separation;
    cb.convergence = settings.convergence;
    cb.max_disparity_pct = settings.max_disparity_pct;
    cb.depth_near = settings.depth_near;
    cb.depth_far = settings.depth_far;
    cb.inpaint_strength = settings.inpaint_strength;
    cb.temporal_blend = settings.temporal_blend;
    cb.depth_edge_threshold = settings.depth_edge_threshold;
    cb.hud_depth_threshold = settings.hud_depth_threshold;
    cb.hud_parallax_offset = settings.hud_parallax_offset;
    cb.head_offset_x = head_offset_m ? head_offset_m[0] : 0.0f;
    cb.head_offset_y = head_offset_m ? head_offset_m[1] : 0.0f;
    cb.micro_parallax_strength = settings.micro_parallax_strength;
    cb.edge_dilation_px = effective_edge_dilation_px(settings.edge_dilation_px, align);
    cb.reversed_z = resolve_reversed_z(depth, settings) ? 1u : 0u;
    cb.log_depth = settings.depth_logarithmic ? 1u : 0u;
    cb.flip_depth_y = settings.depth_flip_y ? 1u : 0u;
    cb.hud_protection = settings.hud_protection ? 1u : 0u;
    cb.has_valid_depth = has_valid_depth ? 1u : 0u;
    cb.has_history = has_history ? 1u : 0u;
    cb.preview_mode = static_cast<uint32_t>(settings.desktop_preview_mode);
    cb.frame_index = static_cast<uint32_t>(next_frame);
    cb.depth_vp_origin[0] = vp_ox;
    cb.depth_vp_origin[1] = vp_oy;
    cb.depth_vp_scale[0] = vp_sx;
    cb.depth_vp_scale[1] = vp_sy;
    cb.depth_align_scale[0] = align.scale_x;
    cb.depth_align_scale[1] = align.scale_y;
    cb.depth_align_offset[0] = align.offset_x;
    cb.depth_align_offset[1] = align.offset_y;
    cb.depth_lens_k1 = align.lens_k1;
    cb._pad_align[0] = cb._pad_align[1] = cb._pad_align[2] = 0.0f;
}

inline void populate_publish_info(
    StereoPublishInfo& out_pub,
    GraphicsApi api,
    uint32_t luid_low,
    int32_t luid_high,
    uint32_t out_w,
    uint32_t out_h,
    const UniqueHandle (&left_handles)[kRingSlots],
    const UniqueHandle (&right_handles)[kRingSlots],
    const UniqueHandle& fence_handle,
    uint32_t texture_epoch,
    uint64_t first_frame_index) noexcept
{
    out_pub.api = api;
    out_pub.adapter_luid_low = luid_low;
    out_pub.adapter_luid_high = luid_high;
    out_pub.eye_width = out_w;
    out_pub.eye_height = out_h;
    for (uint32_t i = 0; i < kRingSlots; ++i) {
        out_pub.left_handles[i] = reinterpret_cast<uint64_t>(left_handles[i].get());
        out_pub.right_handles[i] = reinterpret_cast<uint64_t>(right_handles[i].get());
    }
    out_pub.fence_handle = reinterpret_cast<uint64_t>(fence_handle.get());
    out_pub.texture_epoch = texture_epoch;
    out_pub.first_frame_index = first_frame_index;
}

}
