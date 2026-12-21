#pragma once

// First, so that NOMINMAX is set before any header pulls in Windows.h.
#include <depthxr/win_sync.hpp>

#include "stereo_engine_common.hpp"

#include <d3d11.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include <array>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace depthxr::test {

// One frame as a game hands it to the add-on.
struct ShaderScene {
    uint32_t width = 0;
    uint32_t height = 0;
    // RGBA8 with red in the low byte.
    std::vector<uint32_t> color;
    // Four floats per pixel. When it is set it replaces `color` and the back buffer is a float texture.
    std::vector<float> color_float;
    // Raw depth as the game wrote it. A size of zero means the colour size. No values means no depth.
    uint32_t depth_width = 0;
    uint32_t depth_height = 0;
    std::vector<float> depth;
    // The viewport the game drew depth with, in depth texels as x, y, width, height. Zero means all of it.
    float depth_viewport[4] = {};
    StereoSettings settings;
    DepthAlignmentParams align;
    float head_offset_m[3] = {};
};

// What the passes wrote, row by row.
struct ShaderFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    // CS_PrepareDepth: disparity in pixels, linear depth, HUD mask, edge strength.
    std::vector<std::array<float, 4>> prep;
    // CS_StereoSynthesize. Alpha carries the code that CS_TemporalInpaint reads.
    std::vector<uint32_t> raw_left;
    std::vector<uint32_t> raw_right;
    // CS_TemporalInpaint, the images the headset gets.
    std::vector<uint32_t> left;
    std::vector<uint32_t> right;
};

// Runs the compute passes of stereo_dibr.hlsl on textures a test fills in, with the constant
// buffer, the bindings and the dispatch sizes of the D3D11 engine.
class StereoShaderRig {
public:
    StereoShaderRig() {
        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        // A machine without a GPU, such as a CI runner, still has the software rasterizer.
        for (const D3D_DRIVER_TYPE type : { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP }) {
            if (SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                            &device_, nullptr, &context_))) {
                break;
            }
        }
        if (!device_) {
            std::fprintf(stderr, "  No Direct3D 11 device for the shader tests.\n");
            return;
        }

        D3D11_SAMPLER_DESC samp{};
        samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU = samp.AddressV = samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp.MaxLOD = D3D11_FLOAT32_MAX;

        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(StereoGpuCB);
        cb.Usage = D3D11_USAGE_DEFAULT;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

        ready_ = compile("CS_PrepareDepth", cs_prepare_) &&
                 compile("CS_StereoSynthesize", cs_synth_) &&
                 compile("CS_TemporalInpaint", cs_inpaint_) &&
                 compile("CS_DownsampleAlign", cs_align_) &&
                 SUCCEEDED(device_->CreateSamplerState(&samp, &sampler_)) &&
                 SUCCEEDED(device_->CreateBuffer(&cb, nullptr, &cb_));
    }

    bool ready() const noexcept { return ready_; }

    ShaderFrame render(const ShaderScene& scene) {
        const uint32_t w = scene.width;
        const uint32_t h = scene.height;
        const Inputs in = bind_inputs(scene);

        const Texture prep = make_texture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, 0);
        const Texture raw_left = make_texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0);
        const Texture raw_right = make_texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0);
        const Texture out_left = make_texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0);
        const Texture out_right = make_texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0);

        const uint32_t gx = (w + 7u) / 8u;
        const uint32_t gy = (h + 7u) / 8u;

        run(cs_prepare_.Get(), { in.depth.srv.Get(), in.color.srv.Get() }, { prep.uav.Get() }, gx, gy);
        run(cs_synth_.Get(), { in.color.srv.Get(), prep.srv.Get() },
            { raw_left.uav.Get(), raw_right.uav.Get() }, (w + 63u) / 64u, h);
        // The first frame of the engine has no history either, so t3 and t4 stay empty.
        run(cs_inpaint_.Get(), { raw_left.srv.Get(), raw_right.srv.Get() },
            { out_left.uav.Get(), out_right.uav.Get() }, gx, gy);

        ShaderFrame frame;
        frame.width = w;
        frame.height = h;
        for (const auto& half : read_back<std::array<uint16_t, 4>>(prep.tex.Get())) {
            std::array<float, 4> px{};
            DirectX::PackedVector::XMConvertHalfToFloatStream(px.data(), sizeof(float), half.data(), sizeof(uint16_t), 4);
            frame.prep.push_back(px);
        }
        frame.raw_left = read_back<uint32_t>(raw_left.tex.Get());
        frame.raw_right = read_back<uint32_t>(raw_right.tex.Get());
        frame.left = read_back<uint32_t>(out_left.tex.Get());
        frame.right = read_back<uint32_t>(out_right.tex.Get());
        return frame;
    }

    // Runs CS_DownsampleAlign and returns the grid the depth aligner reads: one luma byte and one
    // depth-code byte per cell, DepthAligner::kGridWidth cells to a row.
    std::vector<std::array<uint8_t, 2>> downsample_for_aligner(const ShaderScene& scene) {
        const Inputs in = bind_inputs(scene);
        const Texture grid = make_texture(DepthAligner::kGridWidth, DepthAligner::kGridHeight, DXGI_FORMAT_R8G8_UNORM, nullptr, 0);
        run(cs_align_.Get(), { in.depth.srv.Get(), in.color.srv.Get() }, { grid.uav.Get() },
            (DepthAligner::kGridWidth + 7u) / 8u, (DepthAligner::kGridHeight + 7u) / 8u);
        return read_back<std::array<uint8_t, 2>>(grid.tex.Get());
    }

private:
    struct Texture {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    };

    struct Inputs {
        Texture color;
        Texture depth;
    };

    bool compile(const char* entry, Microsoft::WRL::ComPtr<ID3D11ComputeShader>& out_cs) {
        Microsoft::WRL::ComPtr<ID3DBlob> blob, errors;
        if (FAILED(compile_stereo_pass(entry, blob, errors))) {
            std::fprintf(stderr, "  HLSL error in %s: %s\n", entry,
                errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no message");
            return false;
        }
        return SUCCEEDED(device_->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &out_cs));
    }

    // A texture with initial data is an input and gets a view to read it. One without is a pass output.
    Texture make_texture(uint32_t w, uint32_t h, DXGI_FORMAT format, const void* init, uint32_t pitch) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (init ? 0u : D3D11_BIND_UNORDERED_ACCESS);
        const D3D11_SUBRESOURCE_DATA data{ init, pitch, 0 };

        Texture t;
        device_->CreateTexture2D(&desc, init ? &data : nullptr, &t.tex);
        device_->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv);
        if (!init) {
            device_->CreateUnorderedAccessView(t.tex.Get(), nullptr, &t.uav);
        }
        return t;
    }

    // Uploads the scene and fills the constant buffer the way the engine does for a frame.
    Inputs bind_inputs(const ShaderScene& scene) {
        const uint32_t w = scene.width;
        const uint32_t h = scene.height;
        const bool has_depth = !scene.depth.empty();
        const uint32_t depth_w = (has_depth && scene.depth_width) ? scene.depth_width : w;
        const uint32_t depth_h = (has_depth && scene.depth_height) ? scene.depth_height : h;

        Inputs in;
        if (scene.color_float.empty()) {
            in.color = make_texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, scene.color.data(), w * 4u);
        } else {
            std::vector<uint16_t> halves(scene.color_float.size());
            DirectX::PackedVector::XMConvertFloatToHalfStream(
                halves.data(), sizeof(uint16_t), scene.color_float.data(), sizeof(float), halves.size());
            in.color = make_texture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, halves.data(), w * 8u);
        }
        if (has_depth) {
            in.depth = make_texture(depth_w, depth_h, DXGI_FORMAT_R32_FLOAT, scene.depth.data(), depth_w * 4u);
        }

        SelectedDepthResult depth_info;
        depth_info.viewport_x = scene.depth_viewport[0];
        depth_info.viewport_y = scene.depth_viewport[1];
        depth_info.viewport_w = scene.depth_viewport[2];
        depth_info.viewport_h = scene.depth_viewport[3];

        StereoGpuCB cb{};
        populate_stereo_gpu_cb(cb, w, h, depth_w, depth_h, w, h, depth_info, scene.settings, scene.align,
                               scene.head_offset_m, has_depth, false);
        context_->UpdateSubresource(cb_.Get(), 0, nullptr, &cb, 0, 0);

        ID3D11Buffer* cbs[1] = { cb_.Get() };
        ID3D11SamplerState* samplers[1] = { sampler_.Get() };
        context_->CSSetConstantBuffers(0, 1, cbs);
        context_->CSSetSamplers(0, 1, samplers);
        return in;
    }

    void run(ID3D11ComputeShader* cs,
             std::initializer_list<ID3D11ShaderResourceView*> srvs,
             std::initializer_list<ID3D11UnorderedAccessView*> uavs,
             uint32_t groups_x, uint32_t groups_y) {
        ID3D11ShaderResourceView* null_srvs[5] = {};
        ID3D11UnorderedAccessView* null_uavs[2] = {};
        context_->CSSetShader(cs, nullptr, 0);
        context_->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.begin());
        context_->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.begin(), nullptr);
        context_->Dispatch(groups_x, groups_y, 1);
        context_->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
        context_->CSSetShaderResources(0, 5, null_srvs);
    }

    template <typename Pixel>
    std::vector<Pixel> read_back(ID3D11Texture2D* tex) {
        D3D11_TEXTURE2D_DESC desc{};
        tex->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
        device_->CreateTexture2D(&desc, nullptr, &staging);
        context_->CopyResource(staging.Get(), tex);

        std::vector<Pixel> out(static_cast<size_t>(desc.Width) * desc.Height);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            for (uint32_t y = 0; y < desc.Height; ++y) {
                std::memcpy(&out[static_cast<size_t>(y) * desc.Width],
                            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                            sizeof(Pixel) * desc.Width);
            }
            context_->Unmap(staging.Get(), 0);
        }
        return out;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_prepare_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_synth_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_inpaint_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_align_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cb_;
    bool ready_ = false;
};

}
