#include <depthxr/depth_aligner.hpp>
#include <depthxr/headset_backend.hpp>
#include <depthxr/headset_profile.hpp>
#include <depthxr/ipc_protocol.hpp>
#include <depthxr/stereo_params.hpp>
#include <depthxr/win_sync.hpp>

#include "profile_store.hpp"
#include "stereo_dibr_hlsl.hpp"

#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond, msg) \
    do { \
        if (!(cond)) { \
            std::fprintf(stderr, "[FAIL] %s (line %d)\n", msg, __LINE__); \
            ++g_failures; \
        } else { \
            std::printf("[PASS] %s\n", msg); \
        } \
    } while (0)

void test_stereo_math() {
    // Standard Z: raw 0 -> near (0), raw 1 -> far (1)
    const float std_near = depthxr::linearize_depth(0.0f, false, false, 0.1f, 100.0f);
    const float std_far  = depthxr::linearize_depth(1.0f, false, false, 0.1f, 100.0f);
    EXPECT_TRUE(std_near < 0.01f && std_far > 0.99f, "Standard-Z depth linearization endpoints");

    // Reversed Z: raw 1 -> near (0), raw 0 -> far (1)
    const float rev_near = depthxr::linearize_depth(1.0f, true, false, 0.1f, 100.0f);
    const float rev_far  = depthxr::linearize_depth(0.0f, true, false, 0.1f, 100.0f);
    EXPECT_TRUE(rev_near < 0.01f && rev_far > 0.99f, "Reversed-Z depth linearization endpoints");

    // Disparity monotonicity: foreground < 0 (crossed), at convergence == 0, background > 0 (uncrossed)
    const float d_fg   = depthxr::compute_disparity_px(0.05f, 1920, 1.5f, 0.35f, 3.5f);
    const float d_conv = depthxr::compute_disparity_px(0.35f, 1920, 1.5f, 0.35f, 3.5f);
    const float d_bg   = depthxr::compute_disparity_px(0.95f, 1920, 1.5f, 0.35f, 3.5f);
    EXPECT_TRUE(d_fg < -1.0f && std::abs(d_conv) < 0.05f && d_bg > 1.0f,
        "Stereo disparity sign & zero-parallax convergence invariant");

    // Comfort clamp
    const float d_extreme = depthxr::compute_disparity_px(0.001f, 2000, 10.0f, 0.9f, 3.0f);
    EXPECT_TRUE(std::abs(d_extreme) <= 2000.0f * 0.03f + 0.1f,
        "Stereo disparity comfort clamp prevents eye strain");
}

void write_text_file(const std::filesystem::path& path, const std::string& text) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
}

void test_profile_store() {
    using depthxr::ProfileLoad;
    using depthxr::ProfileStore;
    using depthxr::StereoSettings;
    namespace fs = std::filesystem;

    StereoSettings defaults;
    depthxr::sanitize(defaults);
    EXPECT_TRUE(defaults == StereoSettings{}, "Default settings lie inside their own limits");

    const fs::path dir = fs::temp_directory_path() / L"DepthXR 测试 游戏 тест";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path file = dir / L"DepthXR.json";

    StereoSettings loaded;
    EXPECT_TRUE(ProfileStore::load(file, loaded).status == ProfileLoad::Status::Missing && loaded == StereoSettings{},
        "A missing profile reports Missing and changes nothing");

    StereoSettings custom;
    custom.enabled = false;
    custom.separation = 2.25f;
    custom.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::ReversedZ);
    custom.edge_dilation_px = 4;
    custom.screen_width_m = 4.4f;
    custom.xr_flip_y = depthxr::FlipOverride::On;
    custom.host_exe_path = "D:\\Games\\DepthXR 游戏\\DepthXRHost.exe";
    custom.desktop_preview_mode = static_cast<int32_t>(depthxr::DesktopPreviewMode::Anaglyph);
    write_text_file(file, "stale content of an earlier save");
    const bool saved = ProfileStore::save(file, custom);
    loaded = StereoSettings{};
    const ProfileLoad round_trip = ProfileStore::load(file, loaded);
    EXPECT_TRUE(saved && round_trip.status == ProfileLoad::Status::Loaded &&
                loaded == custom && round_trip.ignored_keys.empty(),
        "A profile round-trips through a folder with a non-ASCII name and replaces the old file");
    EXPECT_TRUE(!fs::exists(dir / L"DepthXR.json.tmp"), "Saving leaves no temporary file behind");

    EXPECT_TRUE(!ProfileStore::save(dir / L"no such folder" / L"DepthXR.json", custom),
        "Saving into a folder that does not exist reports failure");

    write_text_file(file,
        "\xEF\xBB\xBF{ \"separation\": \"2\", \"enabled\": 1, \"edge_dilation_px\": 2.5, \"host_exe_path\": null,"
        " \"convergence\": 0.5, \"max_disparity_pct\": 1e300, \"desktop_preview_mode\": 99,"
        " \"depth_convention\": -7, \"screen_width_m\": -3 }");
    loaded = StereoSettings{};
    const ProfileLoad mixed = ProfileStore::load(file, loaded);
    StereoSettings expected;
    expected.convergence = 0.5f;
    expected.max_disparity_pct = depthxr::limits::max_disparity_pct.max;
    expected.desktop_preview_mode = depthxr::limits::desktop_preview_mode.max;
    expected.depth_convention = depthxr::limits::depth_convention.min;
    expected.screen_width_m = depthxr::limits::screen_width_m.min;
    EXPECT_TRUE(mixed.status == ProfileLoad::Status::Loaded && loaded == expected,
        "Wrong-typed keys keep their defaults, later keys still load, out-of-range values are clamped");
    EXPECT_TRUE(mixed.ignored_keys == std::vector<std::string>({ "enabled", "separation", "edge_dilation_px", "host_exe_path" }),
        "Every wrong-typed key is reported");

    write_text_file(file, "{ \"separation\": 2.0, }");
    loaded = StereoSettings{};
    EXPECT_TRUE(ProfileStore::load(file, loaded).status == ProfileLoad::Status::NotJson && loaded == StereoSettings{},
        "A profile with a syntax error reports NotJson and changes nothing");

    fs::remove_all(dir);
}

void test_headset_profile_and_extensibility() {
    auto pico = depthxr::make_pico_space_pro_profile();
    EXPECT_TRUE(pico.id == "pico_space_pro" && pico.caps.per_eye_width == 3840 && pico.caps.per_eye_height == 3552,
        "Built-in PICO Space Pro hardware profile matches 3840x3552 Micro-OLED");

    // Verify JSON serialization round-trip
    const auto j = depthxr::headset_profile_to_json(pico);
    const std::string tmp_json = "test_pico_profile.json";
    {
        std::ofstream ofs(tmp_json);
        ofs << j.dump(2);
    }
    depthxr::HeadsetProfile loaded{};
    std::string err;
    const bool ok = depthxr::load_headset_profile_from_json(tmp_json, loaded, err);
    DeleteFileA(tmp_json.c_str());
    EXPECT_TRUE(ok && loaded.id == pico.id && loaded.caps.per_eye_width == 3840,
        "HeadsetProfile JSON round-trip");

    // Verify HeadsetBackendRegistry extensibility with a custom mock third-party HMD backend
    class DummyThirdPartyBackend final : public depthxr::IHeadsetBackend {
    public:
        DummyThirdPartyBackend() { p_.id = "custom_hmd"; p_.display_name = "Custom Future HMD"; }
        std::string id() const override { return p_.id; }
        std::string display_name() const override { return p_.display_name; }
        const depthxr::HeadsetProfile& profile() const override { return p_; }
        bool probe_runtime(std::string& d) const override { d = "ok"; return true; }
        bool initialize(ID3D11Device*, ID3D11DeviceContext*, const depthxr::BackendInitConfig&, std::string&) override { return true; }
        bool submit_stereo_frame(const depthxr::StereoFrameInput&, depthxr::HeadsetTelemetry&) override { return true; }
        void recenter() override {}
        void shutdown() override {}
    private:
        depthxr::HeadsetProfile p_;
    };

    auto& reg = depthxr::HeadsetBackendRegistry::instance();
    reg.register_backend("custom_hmd", []() { return std::make_unique<DummyThirdPartyBackend>(); });
    auto created = reg.create("custom_hmd");
    EXPECT_TRUE(reg.has_backend("custom_hmd") && created && created->display_name() == "Custom Future HMD",
        "Extensible HeadsetBackendRegistry supports registering new VR headsets");
}

void test_d3d11_and_d3d12_zero_copy_gpu_interop() {
    // 1. D3D11 Producer -> D3D11.4 Consumer zero-copy shared texture + shared fence
    ComPtr<ID3D11Device> dev_prod, dev_cons;
    ComPtr<ID3D11DeviceContext> ctx_prod, ctx_cons;
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr1 = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &dev_prod, nullptr, &ctx_prod);
    HRESULT hr2 = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &dev_cons, nullptr, &ctx_cons);
    EXPECT_TRUE(SUCCEEDED(hr1) && SUCCEEDED(hr2), "Create separate D3D11 producer & consumer hardware devices");
    if (FAILED(hr1) || FAILED(hr2)) return;

    ComPtr<ID3D11Device5> prod5, cons5;
    ComPtr<ID3D11Device1> cons1;
    ComPtr<ID3D11DeviceContext4> prod_ctx4, cons_ctx4;
    dev_prod.As(&prod5);
    dev_cons.As(&cons5);
    dev_cons.As(&cons1);
    ctx_prod.As(&prod_ctx4);
    ctx_cons.As(&cons_ctx4);

    // Create shared texture on producer with known pixel pattern
    constexpr uint32_t kW = 64, kH = 64;
    std::vector<uint32_t> pattern(kW * kH, 0xFF4488CCu);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW; td.Height = kH; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    ComPtr<ID3D11Texture2D> prod_tex;
    D3D11_SUBRESOURCE_DATA init_data{ pattern.data(), kW * 4, 0 };
    EXPECT_TRUE(SUCCEEDED(dev_prod->CreateTexture2D(&td, &init_data, &prod_tex)), "Create D3D11 shared NT-handle texture");

    ComPtr<IDXGIResource1> dxgi_res;
    HANDLE h_tex = nullptr;
    prod_tex.As(&dxgi_res);
    EXPECT_TRUE(SUCCEEDED(dxgi_res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &h_tex)), "Export D3D11 NT texture handle");

    ComPtr<ID3D11Fence> prod_fence, cons_fence;
    HANDLE h_fence = nullptr;
    EXPECT_TRUE(SUCCEEDED(prod5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&prod_fence))) &&
                SUCCEEDED(prod_fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h_fence)),
                "Create & export D3D11.4 shared GPU fence");

    prod_ctx4->Signal(prod_fence.Get(), 42);
    ctx_prod->Flush();

    // Consumer opens via DuplicateHandle (same code path as cross-process DepthXRHost!)
    depthxr::UniqueHandle dup_tex, dup_fence;
    EXPECT_TRUE(depthxr::duplicate_handle_from_process(GetCurrentProcessId(), reinterpret_cast<uint64_t>(h_tex), dup_tex) &&
                depthxr::duplicate_handle_from_process(GetCurrentProcessId(), reinterpret_cast<uint64_t>(h_fence), dup_fence),
                "Duplicate shared texture & fence handles via DuplicateHandle");

    ComPtr<ID3D11Texture2D> cons_tex;
    EXPECT_TRUE(SUCCEEDED(cons1->OpenSharedResource1(dup_tex.get(), IID_PPV_ARGS(&cons_tex))) &&
                SUCCEEDED(cons5->OpenSharedFence(dup_fence.get(), IID_PPV_ARGS(&cons_fence))),
                "D3D11.4 consumer opens zero-copy shared texture & fence");

    cons_ctx4->Wait(cons_fence.Get(), 42);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.MiscFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    dev_cons->CreateTexture2D(&sd, nullptr, &staging);
    ctx_cons->CopyResource(staging.Get(), cons_tex.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    uint32_t read_px = 0;
    if (SUCCEEDED(ctx_cons->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        read_px = *static_cast<const uint32_t*>(mapped.pData);
        ctx_cons->Unmap(staging.Get(), 0);
    }
    EXPECT_TRUE(read_px == 0xFF4488CCu, "D3D11->D3D11.4 zero-copy shared texture readback matches exact GPU pixel");
    CloseHandle(h_tex);
    CloseHandle(h_fence);

    // 2. D3D12 Producer -> D3D11.4 Consumer Cross-API Zero-Copy Interop!
    ComPtr<ID3D12Device> dev12;
    if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev12)))) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = kW; rd.Height = kH; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                   D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                   D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        ComPtr<ID3D12Resource> d12_tex;
        ComPtr<ID3D12Fence> d12_fence;
        HANDLE h12_tex = nullptr, h12_fence = nullptr;
        const bool d12_ok =
            SUCCEEDED(dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&d12_tex))) &&
            SUCCEEDED(dev12->CreateSharedHandle(d12_tex.Get(), nullptr, GENERIC_ALL, nullptr, &h12_tex)) &&
            SUCCEEDED(dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d12_fence))) &&
            SUCCEEDED(dev12->CreateSharedHandle(d12_fence.Get(), nullptr, GENERIC_ALL, nullptr, &h12_fence));
        EXPECT_TRUE(d12_ok, "D3D12 creates cross-API shared texture & shared fence");

        if (d12_ok) {
            ComPtr<ID3D11Texture2D> cons12_tex;
            ComPtr<ID3D11Fence> cons12_fence;
            const HRESULT hr_tex = cons1->OpenSharedResource1(h12_tex, IID_PPV_ARGS(&cons12_tex));
            const HRESULT hr_fnc = cons5->OpenSharedFence(h12_fence, IID_PPV_ARGS(&cons12_fence));
            if (FAILED(hr_tex) || FAILED(hr_fnc)) {
                std::fprintf(stderr, "  D3D12->D3D11 HRESULTs: tex=0x%08lX fence=0x%08lX\n",
                    static_cast<unsigned long>(hr_tex), static_cast<unsigned long>(hr_fnc));
            }
            EXPECT_TRUE(SUCCEEDED(hr_tex) && SUCCEEDED(hr_fnc), "D3D11.4 Host opens D3D12 shared texture & fence zero-copy");
            CloseHandle(h12_tex);
            CloseHandle(h12_fence);
        }
    }
}

void test_hlsl_dibr_stereo_compute_pipeline() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        EXPECT_TRUE(false, "Create D3D11 device for HLSL stereo shader test");
        return;
    }

    auto compile_cs = [&](const char* entry, ComPtr<ID3D11ComputeShader>& out_cs) -> bool {
        ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3DCompile(depthxr::kStereoDibrHlslSource, std::strlen(depthxr::kStereoDibrHlslSource),
                              "stereo_dibr.hlsl", nullptr, nullptr, entry, "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err))) {
            if (err) std::fprintf(stderr, "HLSL error (%s): %s\n", entry, static_cast<const char*>(err->GetBufferPointer()));
            return false;
        }
        return SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &out_cs));
    };

    ComPtr<ID3D11ComputeShader> cs_prep, cs_synth, cs_inpaint;
    EXPECT_TRUE(compile_cs("CS_PrepareDepth", cs_prep) &&
                compile_cs("CS_StereoSynthesize", cs_synth) &&
                compile_cs("CS_TemporalInpaint", cs_inpaint),
                "Compile all 3 HLSL DIBR stereo compute shaders");

    // Construct synthetic 3D scene (256x128):
    // - Background wall (blue, Reversed-Z raw=0.05 -> far)
    // - Foreground box in center [104..152, 40..88] (red, Reversed-Z raw=0.85 -> near)
    // - 2D HUD strip at top [0..256, 0..12] (white, Reversed-Z raw=1.0 -> exact near HUD)
    constexpr uint32_t W = 256, H = 128;
    std::vector<uint32_t> color_data(W * H);
    std::vector<float> depth_data(W * H);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            if (y < 12) {
                color_data[y * W + x] = 0xFFFFFFFFu; // White HUD
                depth_data[y * W + x] = 1.0f;        // Reversed-Z HUD plane
            } else if (x >= 104 && x < 152 && y >= 40 && y < 88) {
                color_data[y * W + x] = 0xFF2020F0u; // Red foreground box (RGBA -> R=0xF0)
                depth_data[y * W + x] = 0.85f;       // Near in Reversed-Z
            } else {
                color_data[y * W + x] = 0xFFE06020u; // Blue background (RGBA -> B=0xE0)
                depth_data[y * W + x] = 0.05f;       // Far in Reversed-Z
            }
        }
    }

    auto make_tex = [&](DXGI_FORMAT fmt, UINT bind, const void* init, UINT pitch,
                        ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>* srv, ComPtr<ID3D11UnorderedAccessView>* uav) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA sd{ init, pitch, 0 };
        dev->CreateTexture2D(&td, init ? &sd : nullptr, &tex);
        if (srv) dev->CreateShaderResourceView(tex.Get(), nullptr, srv->GetAddressOf());
        if (uav) dev->CreateUnorderedAccessView(tex.Get(), nullptr, uav->GetAddressOf());
    };

    ComPtr<ID3D11Texture2D> color_t, depth_t, prep_t, raw_l, raw_r, out_l, out_r;
    ComPtr<ID3D11ShaderResourceView> color_srv, depth_srv, prep_srv, raw_l_srv, raw_r_srv, out_l_srv, out_r_srv;
    ComPtr<ID3D11UnorderedAccessView> prep_uav, raw_l_uav, raw_r_uav, out_l_uav, out_r_uav;

    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, color_data.data(), W * 4, color_t, &color_srv, nullptr);
    make_tex(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, depth_data.data(), W * 4, depth_t, &depth_srv, nullptr);
    make_tex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, prep_t, &prep_srv, &prep_uav);
    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, raw_l, &raw_l_srv, &raw_l_uav);
    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, raw_r, &raw_r_srv, &raw_r_uav);
    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, out_l, &out_l_srv, &out_l_uav);
    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, out_r, &out_r_srv, &out_r_uav);

    struct CB {
        uint32_t cs[2]; uint32_t ds[2]; uint32_t os[2];
        float sep, conv, max_pct, near_p, far_p, inp, temp, edge_th, hud_th, hud_off;
        float hx, hy, mps; int32_t dil;
        uint32_t revz, logd, flipy, hudp, valid, hist, prev, fidx;
        float vp_ox, vp_oy, vp_sx, vp_sy;
        float al_sx, al_sy, al_ox, al_oy;
        float lens_k1, pad0, pad1, pad2;
    } cb_data = {
        {W, H}, {W, H}, {W, H},
        2.0f, 0.35f, 4.0f, 0.1f, 100.0f, 0.95f, 0.0f, 0.08f, 0.0025f, 0.0f,
        0.0f, 0.0f, 0.0f, 2,
        1u, 0u, 0u, 1u, 1u, 0u, 0u, 1u,
        0.0f, 0.0f, 1.0f, 1.0f,
        1.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f
    };
    D3D11_BUFFER_DESC cbd{ sizeof(CB), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA cbi{ &cb_data, 0, 0 };
    ComPtr<ID3D11Buffer> cb;
    dev->CreateBuffer(&cbd, &cbi, &cb);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ComPtr<ID3D11SamplerState> samp;
    dev->CreateSamplerState(&sd, &samp);

    ID3D11Buffer* cbs[1] = { cb.Get() };
    ID3D11SamplerState* samps[1] = { samp.Get() };
    ID3D11ShaderResourceView* null_srvs[5] = {};
    ID3D11UnorderedAccessView* null_uavs[2] = {};
    ctx->CSSetConstantBuffers(0, 1, cbs);
    ctx->CSSetSamplers(0, 1, samps);

    // Dispatch all 3 passes
    ID3D11ShaderResourceView* s1[2] = { depth_srv.Get(), color_srv.Get() };
    ID3D11UnorderedAccessView* u1[1] = { prep_uav.Get() };
    ctx->CSSetShader(cs_prep.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 2, s1);
    ctx->CSSetUnorderedAccessViews(0, 1, u1, nullptr);
    ctx->Dispatch(W / 8, H / 8, 1);
    ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    ctx->CSSetShaderResources(0, 2, null_srvs);

    ID3D11ShaderResourceView* s2[2] = { color_srv.Get(), prep_srv.Get() };
    ID3D11UnorderedAccessView* u2[2] = { raw_l_uav.Get(), raw_r_uav.Get() };
    ctx->CSSetShader(cs_synth.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 2, s2);
    ctx->CSSetUnorderedAccessViews(0, 2, u2, nullptr);
    ctx->Dispatch((W + 63u) / 64u, H, 1);
    ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
    ctx->CSSetShaderResources(0, 2, null_srvs);

    ID3D11ShaderResourceView* s3[5] = { raw_l_srv.Get(), raw_r_srv.Get(), prep_srv.Get(), raw_l_srv.Get(), raw_r_srv.Get() };
    ID3D11UnorderedAccessView* u3[2] = { out_l_uav.Get(), out_r_uav.Get() };
    ctx->CSSetShader(cs_inpaint.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 5, s3);
    ctx->CSSetUnorderedAccessViews(0, 2, u3, nullptr);
    ctx->Dispatch(W / 8, H / 8, 1);
    ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);

    // Readback Left & Right eyes and measure horizontal centroid of the Red foreground box!
    auto read_eye = [&](ID3D11Texture2D* tex) {
        D3D11_TEXTURE2D_DESC st_d{};
        tex->GetDesc(&st_d);
        st_d.Usage = D3D11_USAGE_STAGING; st_d.BindFlags = 0; st_d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> st;
        dev->CreateTexture2D(&st_d, nullptr, &st);
        ctx->CopyResource(st.Get(), tex);
        D3D11_MAPPED_SUBRESOURCE m{};
        std::vector<uint32_t> out(W * H);
        if (SUCCEEDED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            for (uint32_t y = 0; y < H; ++y) {
                std::memcpy(&out[y * W], static_cast<const uint8_t*>(m.pData) + y * m.RowPitch, W * 4);
            }
            ctx->Unmap(st.Get(), 0);
        }
        return out;
    };

    const auto left_px = read_eye(out_l.Get());
    const auto right_px = read_eye(out_r.Get());

    auto compute_red_centroid_x = [&](const std::vector<uint32_t>& img) {
        double sum_x = 0.0;
        double count = 0.0;
        for (uint32_t y = 44; y < 84; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const uint32_t p = img[y * W + x];
                const uint8_t r = p & 0xFF;
                const uint8_t b = (p >> 16) & 0xFF;
                if (r > 180 && b < 80) {
                    sum_x += x;
                    count += 1.0;
                }
            }
        }
        return (count > 0.0) ? (sum_x / count) : -1.0;
    };

    const double cx_l = compute_red_centroid_x(left_px);
    const double cx_r = compute_red_centroid_x(right_px);
    std::printf("  Foreground box centroid: Left=%.2f px, Right=%.2f px (parallax delta=%.2f px)\n",
        cx_l, cx_r, cx_l - cx_r);
    // For a near foreground object (crossed disparity < 0):
    // Left eye (eyeSign=-1) shifts RIGHT (+|disp|), Right eye (eyeSign=+1) shifts LEFT (-|disp|), so cx_l > cx_r!
    EXPECT_TRUE(cx_l > 127.5 && cx_r < 127.5 && (cx_l - cx_r) > 4.0,
        "GPU DIBR produces accurate opposite-sign crossed stereo parallax for foreground object");

    // Verify HUD row stays crisp white in both eyes
    const uint32_t hud_l = left_px[4 * W + 128];
    const uint32_t hud_r = right_px[4 * W + 128];
    EXPECT_TRUE((hud_l & 0x00FFFFFFu) == 0x00FFFFFFu && (hud_r & 0x00FFFFFFu) == 0x00FFFFFFu,
        "GPU DIBR HUD protection keeps 2D HUD razor sharp and unshifted");
}

void test_hlsl_furry_bloom_ghosting_elimination() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        EXPECT_TRUE(false, "Create D3D11 device for close-up fur/bloom ghosting stress test");
        return;
    }

    auto compile_cs = [&](const char* entry, ComPtr<ID3D11ComputeShader>& out_cs) -> bool {
        ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3DCompile(depthxr::kStereoDibrHlslSource, std::strlen(depthxr::kStereoDibrHlslSource),
                              "stereo_dibr.hlsl", nullptr, nullptr, entry, "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err))) {
            if (err) std::fprintf(stderr, "HLSL error (%s): %s\n", entry, static_cast<const char*>(err->GetBufferPointer()));
            return false;
        }
        return SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &out_cs));
    };

    ComPtr<ID3D11ComputeShader> cs_prep, cs_synth, cs_inpaint;
    if (!compile_cs("CS_PrepareDepth", cs_prep) ||
        !compile_cs("CS_StereoSynthesize", cs_synth) ||
        !compile_cs("CS_TemporalInpaint", cs_inpaint)) {
        EXPECT_TRUE(false, "Compile shaders for ghosting stress test");
        return;
    }

    // 1024x256 synthetic close-up mimicking Arknights: Endfield panda cutscene:
    //   1. Smooth dark textured diagonal-gear background (luma ~54, Reversed-Z raw=0.02 -> far +24 px)
    //   2. Close-up bright white Panda silhouette x in [240..440], y in [40..216] (luma 216, raw=0.92 -> near -15 px)
    //      Total disocclusion gap in Right Eye ~= 39 px (x ~ 425..464)!
    //   3. Jagged row-varying 3..12 px alpha-blended translucent WHITE FUR TUFTS outside opaque depth
    //      (x in [440..452] has BACKGROUND depth raw=0.02, alpha varying per scanline y from 0.85 down to 0.15!)
    //   4. Bright YELLOW VINE at x in [620..650], y in [50..200] (raw=0.45) with 3-px additive yellow bloom
    //      extending into background depth on both sides!
    //   5. Real sharp GREEN BACKGROUND BEACON at x in [500..514], y in [90..160] (raw=0.02)
    //      — must NOT be erased or blurred by fringe decontamination!
    constexpr uint32_t W = 1024, H = 256;
    std::vector<uint32_t> color_data(W * H);
    std::vector<float> depth_data(W * H);

    auto pack_rgba = [](float r, float g, float b) -> uint32_t {
        const auto cr = static_cast<uint32_t>(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
        const auto cg = static_cast<uint32_t>(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
        const auto cb = static_cast<uint32_t>(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
        return 0xFF000000u | (cb << 16) | (cg << 8) | cr;
    };

    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            // Smooth dark green/grey textured background (luma ~0.21 = 54)
            const float wave = 0.02f * std::sin(static_cast<float>(x) * 0.03f + static_cast<float>(y) * 0.04f);
            float r = 0.20f + wave;
            float g = 0.23f + wave;
            float b = 0.19f + wave;
            float d = 0.02f; // Reversed-Z far background

            // Real sharp bright-green background beacon (x=485..498, sits ~20 px past the panda gap in Right Eye!)
            if (x >= 485 && x < 498 && y >= 96 && y < 160) {
                r = 0.08f; g = 0.92f; b = 0.18f;
            }

            // Close-up bright white Panda opaque mesh
            if (x >= 240 && x < 440 && y >= 40 && y < 216) {
                r = 0.85f; g = 0.85f; b = 0.84f;
                d = 0.92f; // Very close foreground
            }
            // Jagged row-varying translucent WHITE FUR TUFTS outside opaque depth on BOTH LEFT & RIGHT edges!
            else if (x >= 440 && x < 454 && y >= 40 && y < 216) {
                const int fur_len = 4 + static_cast<int>((y * 7u + (y % 3u) * 5u) % 9u); // 4..12 px varying per row!
                const int dist = static_cast<int>(x) - 440;
                if (dist < fur_len) {
                    const float alpha = std::clamp(0.85f * (1.0f - static_cast<float>(dist) / static_cast<float>(fur_len + 1)), 0.15f, 0.85f);
                    r = r * (1.0f - alpha) + 0.85f * alpha;
                    g = g * (1.0f - alpha) + 0.85f * alpha;
                    b = b * (1.0f - alpha) + 0.84f * alpha;
                }
            }
            // Black ear on bright orange background on LEFT side (tests dark-on-bright Left Eye symmetry!)
            if (x >= 110 && x < 240 && y >= 40 && y < 120) {
                r = 0.84f; g = 0.56f; b = 0.24f; // Bright orange mushroom background
                d = 0.02f;
            }
            if (x >= 200 && x < 240 && y >= 50 && y < 110) {
                r = 0.06f; g = 0.06f; b = 0.06f; // Black panda ear foreground
                d = 0.92f;
            } else if (x >= 188 && x < 200 && y >= 50 && y < 110) {
                const int fur_len = 4 + static_cast<int>((y * 5u + (y % 4u) * 3u) % 8u);
                const int dist = 199 - static_cast<int>(x);
                if (dist < fur_len) {
                    const float alpha = std::clamp(0.80f * (1.0f - static_cast<float>(dist) / static_cast<float>(fur_len + 1)), 0.15f, 0.80f);
                    r = r * (1.0f - alpha) + 0.06f * alpha;
                    g = g * (1.0f - alpha) + 0.06f * alpha;
                    b = b * (1.0f - alpha) + 0.06f * alpha;
                }
            }

            // Bright yellow vine + 3-px bloom fringe at background depth
            if (x >= 680 && x < 712 && y >= 50 && y < 206) {
                r = 0.82f; g = 0.78f; b = 0.14f;
                d = 0.45f; // Midground
            } else if (x >= 712 && x < 716 && y >= 50 && y < 206) {
                const float alpha = 0.35f * (1.0f - static_cast<float>(x - 712) / 4.0f);
                r = r * (1.0f - alpha) + 0.82f * alpha;
                g = g * (1.0f - alpha) + 0.78f * alpha;
                b = b * (1.0f - alpha) + 0.14f * alpha;
            }

            // Multi-layer cloth-over-midground test at bottom-right (x in [780..920], y in [40..210]):
            //   - Close dark cloth hem (x=780..820, raw=0.92 -> shifts LEFT in Right Eye)
            //   - Midground warm-brown wooden pillar directly behind cloth (x=820..875, raw=0.25 -> ~55 px wide)
            //   - Bright-blue far sky beyond x=875 (raw=0.01 -> ~70 px past cloth hole)
            //   Previously Pass A over-scanned 112 px past the wooden pillar and teleported bright blue sky
            //   into the cloth-to-pillar hole! Now it must fill strictly with the warm-brown pillar!
            if (x >= 875 && x < 980 && y >= 40 && y < 210) {
                r = 0.20f; g = 0.72f; b = 0.96f; // Bright sky blue far background
                d = 0.01f;
            } else if (x >= 820 && x < 875 && y >= 40 && y < 210) {
                r = 0.56f; g = 0.34f; b = 0.16f; // Midground warm-brown wall/body
                d = 0.25f;
            } else if (x >= 780 && x < 820 && y >= 40 && y < 210) {
                r = 0.12f; g = 0.12f; b = 0.14f; // Close foreground cloth hem
                d = 0.92f;
            }

            color_data[y * W + x] = pack_rgba(r, g, b);
            depth_data[y * W + x] = d;
        }
    }

    auto make_tex = [&](DXGI_FORMAT fmt, UINT bind, const void* init, UINT pitch,
                        ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>* srv, ComPtr<ID3D11UnorderedAccessView>* uav) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA sd{ init, pitch, 0 };
        dev->CreateTexture2D(&td, init ? &sd : nullptr, &tex);
        if (srv) dev->CreateShaderResourceView(tex.Get(), nullptr, srv->GetAddressOf());
        if (uav) dev->CreateUnorderedAccessView(tex.Get(), nullptr, uav->GetAddressOf());
    };

    ComPtr<ID3D11Texture2D> color_t, depth_t, prep_t, raw_l, raw_r, out_l, out_r;
    ComPtr<ID3D11ShaderResourceView> color_srv, depth_srv, prep_srv, raw_l_srv, raw_r_srv, out_l_srv, out_r_srv;
    ComPtr<ID3D11UnorderedAccessView> prep_uav, raw_l_uav, raw_r_uav, out_l_uav, out_r_uav;

    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, color_data.data(), W * 4, color_t, &color_srv, nullptr);
    make_tex(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, depth_data.data(), W * 4, depth_t, &depth_srv, nullptr);
    make_tex(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, prep_t, &prep_srv, &prep_uav);
    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, raw_l, &raw_l_srv, &raw_l_uav);
    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, raw_r, &raw_r_srv, &raw_r_uav);
    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, out_l, &out_l_srv, &out_l_uav);
    make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0, out_r, &out_r_srv, &out_r_uav);

    // Match Endfield's exact stereo calibration scaled to 1024px wide (produces ~45 px close-up gap!)
    struct CB {
        uint32_t cs[2]; uint32_t ds[2]; uint32_t os[2];
        float sep, conv, max_pct, near_p, far_p, inp, temp, edge_th, hud_th, hud_off;
        float hx, hy, mps; int32_t dil;
        uint32_t revz, logd, flipy, hudp, valid, hist, prev, fidx;
        float vp_ox, vp_oy, vp_sx, vp_sy;
        float al_sx, al_sy, al_ox, al_oy;
        float lens_k1, pad0, pad1, pad2;
    } cb_data = {
        {W, H}, {W, H}, {W, H},
        1.10f, 0.16f, 3.0f, 0.1f, 22.0f, 1.0f, 0.0f, 0.08f, 0.002f, 0.0f,
        0.0f, 0.0f, 0.0f, 2,
        1u, 0u, 0u, 1u, 1u, 0u, 0u, 1u,
        0.0f, 0.0f, 1.0f, 1.0f,
        1.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f
    };
    D3D11_BUFFER_DESC cbd{ sizeof(CB), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA cbi{ &cb_data, 0, 0 };
    ComPtr<ID3D11Buffer> cb;
    dev->CreateBuffer(&cbd, &cbi, &cb);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ComPtr<ID3D11SamplerState> samp;
    dev->CreateSamplerState(&sd, &samp);

    ID3D11Buffer* cbs[1] = { cb.Get() };
    ID3D11SamplerState* samps[1] = { samp.Get() };
    ID3D11ShaderResourceView* null_srvs[5] = {};
    ID3D11UnorderedAccessView* null_uavs[2] = {};
    ctx->CSSetConstantBuffers(0, 1, cbs);
    ctx->CSSetSamplers(0, 1, samps);

    ID3D11ShaderResourceView* s1[2] = { depth_srv.Get(), color_srv.Get() };
    ID3D11UnorderedAccessView* u1[1] = { prep_uav.Get() };
    ctx->CSSetShader(cs_prep.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 2, s1);
    ctx->CSSetUnorderedAccessViews(0, 1, u1, nullptr);
    ctx->Dispatch(W / 8, H / 8, 1);
    ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    ctx->CSSetShaderResources(0, 2, null_srvs);

    ID3D11ShaderResourceView* s2[2] = { color_srv.Get(), prep_srv.Get() };
    ID3D11UnorderedAccessView* u2[2] = { raw_l_uav.Get(), raw_r_uav.Get() };
    ctx->CSSetShader(cs_synth.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 2, s2);
    ctx->CSSetUnorderedAccessViews(0, 2, u2, nullptr);
    ctx->Dispatch((W + 63u) / 64u, H, 1);
    ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
    ctx->CSSetShaderResources(0, 2, null_srvs);

    ID3D11ShaderResourceView* s3[5] = { raw_l_srv.Get(), raw_r_srv.Get(), prep_srv.Get(), raw_l_srv.Get(), raw_r_srv.Get() };
    ID3D11UnorderedAccessView* u3[2] = { out_l_uav.Get(), out_r_uav.Get() };
    ctx->CSSetShader(cs_inpaint.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 5, s3);
    ctx->CSSetUnorderedAccessViews(0, 2, u3, nullptr);
    ctx->Dispatch(W / 8, H / 8, 1);
    ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);

    auto read_eye = [&](ID3D11Texture2D* tex) {
        D3D11_TEXTURE2D_DESC st_d{};
        tex->GetDesc(&st_d);
        st_d.Usage = D3D11_USAGE_STAGING; st_d.BindFlags = 0; st_d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> st;
        dev->CreateTexture2D(&st_d, nullptr, &st);
        ctx->CopyResource(st.Get(), tex);
        D3D11_MAPPED_SUBRESOURCE m{};
        std::vector<uint32_t> px(W * H);
        if (SUCCEEDED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            for (uint32_t y = 0; y < H; ++y) {
                std::memcpy(&px[y * W], static_cast<const uint8_t*>(m.pData) + y * m.RowPitch, W * 4);
            }
            ctx->Unmap(st.Get(), 0);
        }
        return px;
    };
    const auto left_px = read_eye(out_l.Get());
    const auto right_px = read_eye(out_r.Get());

    auto pixel_luma = [](uint32_t p) -> float {
        const float r = static_cast<float>(p & 0xFF);
        const float g = static_cast<float>((p >> 8) & 0xFF);
        const float b = static_cast<float>((p >> 16) & 0xFF);
        return 0.299f * r + 0.587f * g + 0.114f * b;
    };

    // Measure Right Eye across panda disocclusion gap + detached-fringe zone!
    // Panda shifts LEFT by ~18 px (right edge ~422..431 with snapped fur); background shifts RIGHT by ~20 px (440 -> 460..474).
    // Check x in [436..482], y in [60..196] (covers the ENTIRE disocclusion gap AND the entire detached fur fringe!).
    float max_gap_luma = 0.0f;
    double comb_diff_sum = 0.0;
    int comb_count = 0;
    for (uint32_t y = 60; y < 196; ++y) {
        for (uint32_t x = 436; x <= 482; ++x) {
            const float cur = pixel_luma(right_px[y * W + x]);
            if (cur > max_gap_luma) max_gap_luma = cur;
            if (y > 60) {
                const float prev = pixel_luma(right_px[(y - 1) * W + x]);
                comb_diff_sum += std::abs(cur - prev);
                ++comb_count;
            }
        }
    }
    const double mean_comb_diff = comb_diff_sum / std::max(comb_count, 1);

    // Measure Left Eye black-ear-on-bright-orange disocclusion gap + detached dark fur fringe!
    // Black ear shifts RIGHT in Left Eye (left edge 200 -> ~214); bright orange bg (luma ~155) shifts LEFT (200 -> ~180).
    // Check x in [164..206], y in [58..102] — detached black fur (luma ~35) must NOT survive on bright orange (luma ~155)!
    float min_left_ear_gap_luma = 255.0f;
    double left_comb_sum = 0.0;
    int left_comb_n = 0;
    for (uint32_t y = 58; y < 102; ++y) {
        for (uint32_t x = 164; x <= 206; ++x) {
            const float cur = pixel_luma(left_px[y * W + x]);
            if (cur < min_left_ear_gap_luma) min_left_ear_gap_luma = cur;
            if (y > 58) {
                left_comb_sum += std::abs(cur - pixel_luma(left_px[(y - 1) * W + x]));
                ++left_comb_n;
            }
        }
    }
    const double mean_left_comb = left_comb_sum / std::max(left_comb_n, 1);

    // Measure yellow vine bloom halo suppression in Right Eye (vine ends ~712, shifted bg at ~732..736)
    float max_yellow_ghost = 0.0f;
    for (uint32_t y = 70; y < 186; ++y) {
        for (uint32_t x = 718; x <= 742; ++x) {
            const uint32_t p = right_px[y * W + x];
            const float r = static_cast<float>(p & 0xFF);
            const float g = static_cast<float>((p >> 8) & 0xFF);
            const float b = static_cast<float>((p >> 16) & 0xFF);
            const float yellowness = 0.5f * (r + g) - b;
            if (yellowness > max_yellow_ghost) max_yellow_ghost = yellowness;
        }
    }

    // Verify real bright-green background beacon (source x=485..498 -> Right Eye ~505..518) is 100% preserved!
    int max_beacon_green = 0;
    for (uint32_t y = 110; y < 146; ++y) {
        for (uint32_t x = 495; x <= 530; ++x) {
            const int g = static_cast<int>((right_px[y * W + x] >> 8) & 0xFF);
            if (g > max_beacon_green) max_beacon_green = g;
        }
    }

    // Multi-layer cloth-over-midground check in Right Eye:
    // Cloth right edge (820) shifts LEFT (~802); midground warm-brown pillar (820) shifts slightly RIGHT (~821).
    // Hole x in [806..819] MUST fill with warm-brown pillar (B ~ 41), NEVER teleported bright-blue sky (B ~ 245)!
    int max_cloth_hole_blue = 0;
    for (uint32_t y = 60; y < 190; ++y) {
        for (uint32_t x = 806; x <= 819; ++x) {
            const int b = static_cast<int>((right_px[y * W + x] >> 16) & 0xFF);
            if (b > max_cloth_hole_blue) max_cloth_hole_blue = b;
        }
    }

    std::printf("  Close-up Fur/Bloom Stress Test:\n"
                "    Right Eye (white fur on dark bg~54):  maxGapAndFringeLuma=%.1f, meanCombDiff=%.2f\n"
                "    Left  Eye (black ear on orange~155):  minGapAndFringeLuma=%.1f, meanCombDiff=%.2f\n"
                "    Yellow Bloom Ghost=%.1f, Real Green Beacon=%d, MultiLayerClothBlueLeak=%d (pillar~41 vs sky~245)\n",
        max_gap_luma, mean_comb_diff, min_left_ear_gap_luma, mean_left_comb, max_yellow_ghost, max_beacon_green, max_cloth_hole_blue);

    EXPECT_TRUE(max_gap_luma < 82.0f,
        "Right Eye: Zero detached white fur outline or bright ghost leak across close-up gap & fringe");
    EXPECT_TRUE(mean_comb_diff < 3.5,
        "Right Eye: Zero horizontal comb/zebra scanline striping across jagged fur gap");
    EXPECT_TRUE(min_left_ear_gap_luma > 125.0f && mean_left_comb < 3.5,
        "Left Eye: Zero detached black ear fur ghosting or comb striping over bright background");
    EXPECT_TRUE(max_yellow_ghost < 32.0f,
        "Detached yellow bloom halo around hard foreground edges is cleanly suppressed");
    EXPECT_TRUE(max_beacon_green > 200,
        "Real unrelated high-contrast background detail is 100% preserved without false-positive erasing");
    EXPECT_TRUE(max_cloth_hole_blue < 80,
        "Multi-layer cloth hem fills strictly from midground surface behind it without teleporting far sky");
}

void test_auto_depth_aligner_and_lens_distortion() {
    constexpr uint32_t W = depthxr::DepthAligner::kGridWidth;
    constexpr uint32_t H = depthxr::DepthAligner::kGridHeight;
    const float aspect = static_cast<float>(W) / static_cast<float>(H);

    // Build a rich synthetic desert + spires + dunes scene in true pre-lens UV space (u, v)
    auto eval_scene = [](float u, float v) -> std::pair<float, float> {
        // Sloping desert horizon + 4 tall thin pillars across left/center/right + curved foreground ridge
        const float dune_y = 0.58f + 0.12f * std::sin(u * 5.2f) + 0.08f * (u - 0.3f);
        bool fg = (v > dune_y);
        // 4 vertical spires/pillars sticking above the dunes across the screen
        const float pillars[4] = { 0.16f, 0.34f, 0.68f, 0.86f };
        for (float px : pillars) {
            if (std::fabs(u - px) < 0.014f && v > (dune_y - 0.22f) && v <= dune_y + 0.02f) {
                fg = true;
            }
        }
        // Floating upper arch near top-left/right so upper half has geometry too
        if (v > 0.18f && v < 0.26f && ((u > 0.15f && u < 0.35f) || (u > 0.65f && u < 0.85f))) {
            fg = true;
        }
        if (fg) {
            return { 0.32f, 0.88f }; // Dark-terracotta foreground, bright near depth
        }
        // Far ridge
        const float far_y = 0.42f + 0.06f * std::cos(u * 7.0f);
        if (v > far_y) {
            return { 0.62f, 0.36f };
        }
        return { 0.90f, 0.04f }; // Bright sky, far depth
    };

    auto make_pair = [&](float gt_scale, float gt_k1) {
        std::vector<float> luma(W * H), depth(W * H);
        for (uint32_t y = 0; y < H; ++y) {
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(H);
            const float dy = 2.0f * v - 1.0f;
            const float dy_iso = dy / aspect;
            for (uint32_t x = 0; x < W; ++x) {
                const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(W);
                const float dx = 2.0f * u - 1.0f;
                const float r2 = dx * dx + dy_iso * dy_iso;
                // Depth sits at unwarped render-target UV (u, v);
                // Color post-FX sampled the render target at (u_src, v_src) = 0.5 + (uv-0.5)*(gt_scale + gt_k1*r2)!
                const float u_src = std::clamp(0.5f + 0.5f * dx * (gt_scale + gt_k1 * r2), 0.0f, 1.0f);
                const float v_src = std::clamp(0.5f + 0.5f * dy * (gt_scale + gt_k1 * r2), 0.0f, 1.0f);
                luma[y * W + x] = eval_scene(u_src, v_src).first;
                depth[y * W + x] = eval_scene(u, v).second;
            }
        }
        return std::make_pair(std::move(luma), std::move(depth));
    };

    // Case 1: Normal 1:1 aligned game (Stray / Endfield / It Takes Two) -> must lock 1:1 Identity!
    {
        auto [luma, depth] = make_pair(1.0f, 0.0f);
        depthxr::DepthAligner aligner;
        const auto r1 = aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        const auto r2 = aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        std::printf("  DepthAligner [1:1 Aligned]: ratio=%.3fx state=%u status='%s'\n",
            r2.improvement_ratio, static_cast<unsigned>(aligner.state()), aligner.status_text().c_str());
        EXPECT_TRUE(r1.valid_scene && r2.locked_now &&
                    aligner.state() == depthxr::DepthAlignState::LockedAligned &&
                    std::fabs(aligner.params().scale_x - 1.0f) < 1e-4f &&
                    std::fabs(aligner.params().lens_k1) < 1e-4f,
            "Auto DepthAligner locks 1:1 Identity on aligned games with zero false positives");
    }

    // Case 2: Journey-style barrel lens distortion (s=0.896, k1=+0.075) -> must auto-detect & lock!
    {
        auto [luma, depth] = make_pair(0.896f, 0.075f);
        depthxr::DepthAligner aligner;
        const auto r1 = aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        const auto r2 = aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        const auto& p = aligner.params();
        std::printf("  DepthAligner [Journey Lens 0.896/+0.075]: detected scale=%.4f k1=%+.4f ratio=%.3fx status='%s'\n",
            p.scale_x, p.lens_k1, r2.improvement_ratio, aligner.status_text().c_str());
        EXPECT_TRUE(r1.valid_scene && r2.locked_now &&
                    aligner.state() == depthxr::DepthAlignState::LockedCorrected &&
                    std::fabs(p.scale_x - 0.896f) < 0.02f &&
                    std::fabs(p.lens_k1 - 0.075f) < 0.02f,
            "Auto DepthAligner accurately recovers post-FX radial barrel lens distortion");
    }

    // Case 3: Pure uniform overscan crop (s=0.92, k1=0.0) -> must auto-detect pure scale cleanly!
    {
        auto [luma, depth] = make_pair(0.92f, 0.0f);
        depthxr::DepthAligner aligner;
        const auto r1 = aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        const auto r2 = aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        const auto& p = aligner.params();
        std::printf("  DepthAligner [Overscan 0.92/0.00]: detected scale=%.4f k1=%+.4f ratio=%.3fx status='%s'\n",
            p.scale_x, p.lens_k1, r2.improvement_ratio, aligner.status_text().c_str());
        EXPECT_TRUE(r1.valid_scene && r2.locked_now &&
                    aligner.state() == depthxr::DepthAlignState::LockedCorrected &&
                    std::fabs(p.scale_x - 0.92f) < 0.02f &&
                    std::fabs(p.lens_k1) < 0.02f,
            "Auto DepthAligner accurately recovers pure uniform overscan scale");
    }

    {
        auto [luma_title, depth_title] = make_pair(0.892f, 0.076f);
        auto [luma_game, depth_game]   = make_pair(0.942f, 0.058f);
        depthxr::DepthAligner aligner;
        aligner.analyze_float_planes(luma_title.data(), depth_title.data(), W, H, aspect);
        aligner.analyze_float_planes(luma_title.data(), depth_title.data(), W, H, aspect);
        EXPECT_TRUE(aligner.state() == depthxr::DepthAlignState::LockedCorrected &&
                    std::fabs(aligner.params().scale_x - 0.892f) < 0.02f,
            "Dynamic lens test initial lock on Title FOV (0.892/+0.076)");

        for (int f = 0; f < 3; ++f) {
            aligner.analyze_float_planes(luma_game.data(), depth_game.data(), W, H, aspect);
        }
        const auto& p = aligner.params();
        std::printf("  DepthAligner [Dynamic FOV 0.892/+0.076 -> 0.942/+0.058]: tracked scale=%.4f k1=%+.4f status='%s'\n",
            p.scale_x, p.lens_k1, aligner.status_text().c_str());
        EXPECT_TRUE(std::fabs(p.scale_x - 0.942f) < 0.015f &&
                    std::fabs(p.lens_k1 - 0.058f) < 0.020f,
            "Auto DepthAligner continuously tracks dynamic camera FOV lens changes after initial lock");
    }

    {
        const float gt_s = 0.922f;
        const float gt_k1 = 0.055f;
        auto eval_sparse = [](float u, float v) -> std::pair<float, float> {
            const float horizon = 0.38f + 0.06f * std::sin(u * 9.0f);
            if (std::fabs(u - 0.36f) < 0.022f && v > 0.52f && v < 0.76f) {
                return { 0.24f, 0.95f };
            }
            if (v > horizon) {
                return { 0.62f, 0.72f };
            }
            return { 0.90f, 0.04f };
        };

        std::vector<float> luma(W * H), depth(W * H);
        for (uint32_t y = 0; y < H; ++y) {
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(H);
            const float dy = 2.0f * v - 1.0f;
            const float dy_iso = dy / aspect;
            for (uint32_t x = 0; x < W; ++x) {
                const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(W);
                const float dx = 2.0f * u - 1.0f;
                const float r2 = dx * dx + dy_iso * dy_iso;
                const float u_src = std::clamp(0.5f + 0.5f * dx * (gt_s + gt_k1 * r2), 0.0f, 1.0f);
                const float v_src = std::clamp(0.5f + 0.5f * dy * (gt_s + gt_k1 * r2), 0.0f, 1.0f);
                float lum = eval_sparse(u_src, v_src).first;
                const bool hud_box =
                    (u > 0.44f && u < 0.56f && v > 0.42f && v < 0.58f) &&
                    (u < 0.45f || u > 0.55f || v < 0.435f || v > 0.565f);
                if (hud_box) {
                    lum = 0.98f;
                }
                luma[y * W + x] = lum;
                depth[y * W + x] = eval_sparse(u, v).second;
            }
        }

        depthxr::DepthAligner aligner;
        aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        const auto& p = aligner.params();
        std::printf("  DepthAligner [Sparse+HUD 0.922/+0.055]: detected scale=%.4f k1=%+.4f status='%s'\n",
            p.scale_x, p.lens_k1, aligner.status_text().c_str());
        EXPECT_TRUE(aligner.state() == depthxr::DepthAlignState::LockedCorrected &&
                    p.lens_k1 > 0.025f &&
                    std::fabs(p.scale_x - gt_s) < 0.025f,
            "Auto DepthAligner resists HUD edge noise and unphysical negative-k1 drift on sparse scenes");
    }

    {
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
            ComPtr<ID3DBlob> blob, err;
            const bool compiled = SUCCEEDED(D3DCompile(
                depthxr::kStereoDibrHlslSource, std::strlen(depthxr::kStereoDibrHlslSource),
                "stereo_dibr.hlsl", nullptr, nullptr, "CS_DownsampleAlign", "cs_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err));
            ComPtr<ID3D11ComputeShader> cs_align;
            if (compiled) dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs_align);

            auto lin_to_std_z = [](float lin) -> float {
                const float n = 0.1f, f = 100.0f;
                const float ez = n + lin * (f - n);
                return (f * (ez - n)) / (ez * (f - n));
            };
            const float z_char = lin_to_std_z(0.010f);
            const float z_sand = lin_to_std_z(0.025f);

            std::vector<uint32_t> col_data(W * H, 0xFF80A0C0u);
            std::vector<float> dep_data(W * H, z_sand);
            for (uint32_t y = 60; y < 120; ++y) {
                for (uint32_t x = 130; x < 190; ++x) {
                    dep_data[y * W + x] = z_char;
                }
            }

            D3D11_TEXTURE2D_DESC cd{ W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
            D3D11_TEXTURE2D_DESC dd{ W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
            D3D11_TEXTURE2D_DESC od{ W, H, 1, 1, DXGI_FORMAT_R8G8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
            D3D11_TEXTURE2D_DESC sd{ W, H, 1, 1, DXGI_FORMAT_R8G8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0 };
            D3D11_SUBRESOURCE_DATA cinit{ col_data.data(), W * 4, 0 };
            D3D11_SUBRESOURCE_DATA dinit{ dep_data.data(), W * 4, 0 };
            ComPtr<ID3D11Texture2D> ctex, dtex, otex, stex;
            ComPtr<ID3D11ShaderResourceView> csrv, dsrv;
            ComPtr<ID3D11UnorderedAccessView> ouav;
            dev->CreateTexture2D(&cd, &cinit, &ctex);
            dev->CreateTexture2D(&dd, &dinit, &dtex);
            dev->CreateTexture2D(&od, nullptr, &otex);
            dev->CreateTexture2D(&sd, nullptr, &stex);
            dev->CreateShaderResourceView(ctex.Get(), nullptr, &csrv);
            dev->CreateShaderResourceView(dtex.Get(), nullptr, &dsrv);
            dev->CreateUnorderedAccessView(otex.Get(), nullptr, &ouav);

            struct CB {
                uint32_t cs[2]; uint32_t ds[2]; uint32_t os[2];
                float sep, conv, max_pct, near_p, far_p, inp, temp, edge_th, hud_th, hud_off;
                float hx, hy, mps; int32_t dil;
                uint32_t revz, logd, flipy, hudp, valid, hist, prev, fidx;
                float vp_ox, vp_oy, vp_sx, vp_sy;
                float al_sx, al_sy, al_ox, al_oy;
                float lens_k1, pad0, pad1, pad2;
            } cb_data = {
                {W, H}, {W, H}, {W, H},
                2.0f, 0.35f, 3.0f, 0.1f, 100.0f, 0.95f, 0.0f, 0.08f, 0.0025f, 0.0f,
                0.0f, 0.0f, 0.0f, 2,
                0u, 0u, 0u, 1u, 1u, 0u, 0u, 1u,
                0.0f, 0.0f, 1.0f, 1.0f,
                1.0f, 1.0f, 0.0f, 0.0f,
                0.0f, 0.0f, 0.0f, 0.0f
            };
            D3D11_BUFFER_DESC cbd{ sizeof(CB), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
            D3D11_SUBRESOURCE_DATA cbinit{ &cb_data, 0, 0 };
            ComPtr<ID3D11Buffer> cb;
            dev->CreateBuffer(&cbd, &cbinit, &cb);
            D3D11_SAMPLER_DESC smpd{};
            smpd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            smpd.AddressU = smpd.AddressV = smpd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            ComPtr<ID3D11SamplerState> samp;
            dev->CreateSamplerState(&smpd, &samp);

            ID3D11Buffer* cbs[1] = { cb.Get() };
            ID3D11SamplerState* samps[1] = { samp.Get() };
            ID3D11ShaderResourceView* srvs[2] = { dsrv.Get(), csrv.Get() };
            ID3D11UnorderedAccessView* uavs[1] = { ouav.Get() };
            ctx->CSSetConstantBuffers(0, 1, cbs);
            ctx->CSSetSamplers(0, 1, samps);
            ctx->CSSetShader(cs_align.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 2, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch((W + 7u) / 8u, (H + 7u) / 8u, 1);
            ctx->CopyResource(stex.Get(), otex.Get());

            D3D11_MAPPED_SUBRESOURCE map{};
            int g_char = 0, g_sand = 0;
            if (SUCCEEDED(ctx->Map(stex.Get(), 0, D3D11_MAP_READ, 0, &map))) {
                const auto* base = static_cast<const uint8_t*>(map.pData);
                g_char = base[90 * map.RowPitch + 160 * 2 + 1];
                g_sand = base[90 * map.RowPitch + 40 * 2 + 1];
                ctx->Unmap(stex.Get(), 0);
            }
            const int delta = g_char - g_sand;
            std::printf("  CS_DownsampleAlign foreground contrast: char=%d/255 sand=%d/255 delta=%d/255\n",
                g_char, g_sand, delta);
            EXPECT_TRUE(delta >= 20,
                "CS_DownsampleAlign disparity-space encoding preserves >=20/255 contrast for foreground characters");
        }
    }
}

} // namespace

int main() {
    std::printf("=== Running DepthXR Core & GPU Interop Test Suite ===\n");
    test_stereo_math();
    test_profile_store();
    test_headset_profile_and_extensibility();
    test_d3d11_and_d3d12_zero_copy_gpu_interop();
    test_hlsl_dibr_stereo_compute_pipeline();
    test_hlsl_furry_bloom_ghosting_elimination();
    test_auto_depth_aligner_and_lens_distortion();

    if (g_failures == 0) {
        std::printf("=== ALL TESTS PASSED! ===\n");
        return 0;
    } else {
        std::fprintf(stderr, "=== %d TEST(S) FAILED ===\n", g_failures);
        return 1;
    }
}
