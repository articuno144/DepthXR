#include <depthxr/depth_aligner.hpp>
#include <depthxr/headset_backend.hpp>
#include <depthxr/headset_profile.hpp>
#include <depthxr/ipc_protocol.hpp>
#include <depthxr/stereo_params.hpp>
#include <depthxr/win_sync.hpp>

#include "profile_store.hpp"
#include "stereo_shader_rig.hpp"

#include <d3d11_4.h>
#include <d3d11shader.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <chrono>
#include <cmath>
#include <cstddef>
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

    // The GPU run and the software rasterizer run of this suite may overlap.
    const fs::path dir = fs::temp_directory_path() /
        (L"DepthXR 测试 游戏 тест " + std::to_wstring(GetCurrentProcessId()));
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

    write_text_file(file, "{ \"desktop_preview_mode\": 2 }");
    loaded = StereoSettings{};
    ProfileStore::load(file, loaded);
    EXPECT_TRUE(loaded.desktop_preview_mode == static_cast<int32_t>(depthxr::DesktopPreviewMode::SideBySide),
        "A profile saved with the second side-by-side preview of older versions loads as side-by-side");

    write_text_file(file, "{ \"separation\": 2.0, }");
    loaded = StereoSettings{};
    EXPECT_TRUE(ProfileStore::load(file, loaded).status == ProfileLoad::Status::NotJson && loaded == StereoSettings{},
        "A profile with a syntax error reports NotJson and changes nothing");

    std::error_code leftovers;
    fs::remove_all(dir, leftovers);
}

void test_headset_profile_and_extensibility() {
    auto pico = depthxr::make_pico_space_pro_profile();
    EXPECT_TRUE(pico.id == "pico_space_pro" && pico.caps.per_eye_width == 3840 && pico.caps.per_eye_height == 3552,
        "Built-in PICO Space Pro hardware profile matches 3840x3552 Micro-OLED");

    // Verify JSON serialization round-trip
    const auto j = depthxr::headset_profile_to_json(pico);
    const std::string tmp_json = "test_pico_profile_" + std::to_string(GetCurrentProcessId()) + ".json";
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

    // A profile file states what it overrides, so the rest has to survive from the profile the
    // caller passed in, not from the built-in PICO one.
    depthxr::HeadsetProfile partial;
    partial.id = "desktop_diagnostic";
    partial.display_name = "Desktop Diagnostic Sink";
    partial.caps.preferred_refresh_hz = 72.0f;
    const std::string partial_path = "test_partial_profile_" + std::to_string(GetCurrentProcessId()) + ".json";
    {
        std::ofstream ofs(partial_path);
        ofs << R"({ "capabilities": { "per_eye_width": 1600, "per_eye_height": 1400 } })";
    }
    const bool partial_ok = depthxr::load_headset_profile_from_json(partial_path, partial, err);
    DeleteFileA(partial_path.c_str());
    EXPECT_TRUE(partial_ok &&
        partial.id == "desktop_diagnostic" &&
        partial.display_name == "Desktop Diagnostic Sink" &&
        partial.caps.preferred_refresh_hz == 72.0f &&
        partial.caps.per_eye_width == 1600 &&
        partial.caps.per_eye_height == 1400,
        "A profile file overrides only the fields it names");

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

void test_d3d11_and_d3d12_zero_copy_gpu_interop(D3D_DRIVER_TYPE driver_type) {
    // 1. D3D11 Producer -> D3D11.4 Consumer zero-copy shared texture + shared fence
    ComPtr<ID3D11Device> dev_prod, dev_cons;
    ComPtr<ID3D11DeviceContext> ctx_prod, ctx_cons;
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr1 = D3D11CreateDevice(nullptr, driver_type, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &dev_prod, nullptr, &ctx_prod);
    HRESULT hr2 = D3D11CreateDevice(nullptr, driver_type, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &dev_cons, nullptr, &ctx_cons);
    EXPECT_TRUE(SUCCEEDED(hr1) && SUCCEEDED(hr2), "Create separate D3D11 producer & consumer devices");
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
    ComPtr<IDXGIAdapter> adapter12;
    if (driver_type == D3D_DRIVER_TYPE_WARP) {
        ComPtr<IDXGIFactory4> factory;
        const bool have_warp = SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
                               SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter12)));
        EXPECT_TRUE(have_warp, "The software rasterizer is there for Direct3D 12");
        if (!have_warp) return;
    }
    ComPtr<ID3D12Device> dev12;
    if (SUCCEEDED(D3D12CreateDevice(adapter12.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev12)))) {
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

void test_hlsl_dibr_stereo_compute_pipeline(depthxr::test::StereoShaderRig& rig) {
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

    depthxr::test::ShaderScene scene;
    scene.width = W;
    scene.height = H;
    scene.color = std::move(color_data);
    scene.depth = std::move(depth_data);
    scene.settings.separation = 2.0f;
    scene.settings.max_disparity_pct = 4.0f;
    scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::ReversedZ);

    const depthxr::test::ShaderFrame frame = rig.render(scene);
    const auto& left_px = frame.left;
    const auto& right_px = frame.right;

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

void test_hlsl_furry_bloom_ghosting_elimination(depthxr::test::StereoShaderRig& rig) {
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

    // Match Endfield's exact stereo calibration scaled to 1024px wide (produces ~45 px close-up gap!)
    depthxr::test::ShaderScene scene;
    scene.width = W;
    scene.height = H;
    scene.color = std::move(color_data);
    scene.depth = std::move(depth_data);
    scene.settings.separation = 1.10f;
    scene.settings.convergence = 0.16f;
    scene.settings.max_disparity_pct = 3.0f;
    scene.settings.depth_far = 22.0f;
    scene.settings.hud_depth_threshold = 0.002f;
    scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::ReversedZ);

    const depthxr::test::ShaderFrame frame = rig.render(scene);
    const auto& left_px = frame.left;
    const auto& right_px = frame.right;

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

using depthxr::test::ShaderFrame;
using depthxr::test::ShaderScene;
using depthxr::test::StereoShaderRig;

uint32_t pack_rgb(int r, int g, int b) {
    return 0xFF000000u | (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(r);
}
int red_of(uint32_t px) { return static_cast<int>(px & 0xFFu); }
int green_of(uint32_t px) { return static_cast<int>((px >> 8) & 0xFFu); }
int blue_of(uint32_t px) { return static_cast<int>((px >> 16) & 0xFFu); }

// The raw depth a standard-Z projection with the default planes (near 0.1, far 100) stores for a
// linear depth between 0 at the near plane and 1 at the far plane.
float raw_depth_of(float lin) {
    const float n = 0.1f, f = 100.0f;
    const float eye_z = n + lin * (f - n);
    return (f * (eye_z - n)) / (eye_z * (f - n));
}

// The parallax model the shader implements: the shift grows with the difference of the inverse
// depths of the pixel and of the convergence plane.
float model_disparity_px(float lin, float convergence, float separation, float width) {
    return (1.0f / (convergence + 0.08f) - 1.0f / (lin + 0.08f)) * 0.0055f * separation * width;
}

void test_shader_reads_each_constant_where_the_engine_writes_it() {
    Microsoft::WRL::ComPtr<ID3DBlob> pass, errors;
    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
    if (FAILED(depthxr::compile_stereo_pass("CS_StereoSynthesize", pass, errors)) ||
        FAILED(D3DReflect(pass->GetBufferPointer(), pass->GetBufferSize(), IID_PPV_ARGS(&reflection)))) {
        EXPECT_TRUE(false, "The stereo shader compiles and describes its constants");
        return;
    }
    ID3D11ShaderReflectionConstantBuffer* constants = reflection->GetConstantBufferByName("StereoParamsCB");
    D3D11_SHADER_BUFFER_DESC buffer{};
    constants->GetDesc(&buffer);

    struct Field {
        const char* shader_name;
        size_t offset;
        size_t size;
    };
#define DEPTHXR_CONSTANT(shader_name, member) \
    { shader_name, offsetof(depthxr::StereoGpuCB, member), sizeof(depthxr::StereoGpuCB::member) }
    const Field fields[] = {
        DEPTHXR_CONSTANT("gColorSize", color_size),
        DEPTHXR_CONSTANT("gDepthSize", depth_size),
        DEPTHXR_CONSTANT("gOutSize", out_size),
        DEPTHXR_CONSTANT("gSeparation", separation),
        DEPTHXR_CONSTANT("gConvergence", convergence),
        DEPTHXR_CONSTANT("gMaxDisparityPct", max_disparity_pct),
        DEPTHXR_CONSTANT("gDepthNear", depth_near),
        DEPTHXR_CONSTANT("gDepthFar", depth_far),
        DEPTHXR_CONSTANT("gInpaintStrength", inpaint_strength),
        DEPTHXR_CONSTANT("gTemporalBlend", temporal_blend),
        DEPTHXR_CONSTANT("gDepthEdgeThreshold", depth_edge_threshold),
        DEPTHXR_CONSTANT("gHudDepthThreshold", hud_depth_threshold),
        DEPTHXR_CONSTANT("gHudParallaxOffset", hud_parallax_offset),
        DEPTHXR_CONSTANT("gHeadOffsetX", head_offset_x),
        DEPTHXR_CONSTANT("gHeadOffsetY", head_offset_y),
        DEPTHXR_CONSTANT("gMicroParallaxStrength", micro_parallax_strength),
        DEPTHXR_CONSTANT("gEdgeDilationPx", edge_dilation_px),
        DEPTHXR_CONSTANT("gReversedZ", reversed_z),
        DEPTHXR_CONSTANT("gLogDepth", log_depth),
        DEPTHXR_CONSTANT("gFlipDepthY", flip_depth_y),
        DEPTHXR_CONSTANT("gHudProtection", hud_protection),
        DEPTHXR_CONSTANT("gHasValidDepth", has_valid_depth),
        DEPTHXR_CONSTANT("gHasHistory", has_history),
        DEPTHXR_CONSTANT("gPreviewMode", preview_mode),
        DEPTHXR_CONSTANT("gPadFlags", _pad_flags),
        DEPTHXR_CONSTANT("gDepthVpOrigin", depth_vp_origin),
        DEPTHXR_CONSTANT("gDepthVpScale", depth_vp_scale),
        DEPTHXR_CONSTANT("gDepthAlignScale", depth_align_scale),
        DEPTHXR_CONSTANT("gDepthAlignOffset", depth_align_offset),
        DEPTHXR_CONSTANT("gDepthLensK1", depth_lens_k1),
        DEPTHXR_CONSTANT("gPadAlign", _pad_align),
    };
#undef DEPTHXR_CONSTANT

    int misplaced = 0;
    for (const Field& field : fields) {
        D3D11_SHADER_VARIABLE_DESC variable{};
        const bool declared = SUCCEEDED(constants->GetVariableByName(field.shader_name)->GetDesc(&variable));
        if (!declared || variable.StartOffset != field.offset || variable.Size != field.size) {
            std::printf("  %s: the shader reads %u bytes at %u, the engine writes %zu bytes at %zu\n",
                field.shader_name, variable.Size, variable.StartOffset, field.size, field.offset);
            ++misplaced;
        }
    }
    std::printf("  Shader constants: %u in %u bytes, the engine writes %zu in %zu bytes, %d misplaced\n",
        buffer.Variables, buffer.Size, std::size(fields), sizeof(depthxr::StereoGpuCB), misplaced);
    EXPECT_TRUE(misplaced == 0 && buffer.Variables == std::size(fields) && buffer.Size == sizeof(depthxr::StereoGpuCB),
        "Shader reads each constant at the byte where the engine writes it");
}

void test_shader_depth_and_disparity(StereoShaderRig& rig) {
    constexpr uint32_t W = 256, H = 32;
    // Three vertical bands, in front of, on and behind the default convergence plane of 0.35.
    const float band_lin[3] = { 0.05f, 0.35f, 0.95f };
    const uint32_t band_center_x[3] = { 42, 127, 212 };

    auto make_scene = [&](bool reversed_z) {
        ShaderScene scene;
        scene.width = W;
        scene.height = H;
        scene.color.assign(W * H, pack_rgb(128, 128, 128));
        scene.depth.resize(W * H);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const float raw = raw_depth_of(band_lin[x * 3 / W]);
                scene.depth[y * W + x] = reversed_z ? 1.0f - raw : raw;
            }
        }
        scene.settings.depth_convention = static_cast<int32_t>(
            reversed_z ? depthxr::DepthConvention::ReversedZ : depthxr::DepthConvention::StandardZ);
        scene.settings.separation = 1.0f;
        scene.settings.max_disparity_pct = 6.0f;
        return scene;
    };
    auto band = [&](const ShaderFrame& frame, int i) { return frame.prep[(H / 2) * W + band_center_x[i]]; };

    const ShaderFrame standard = rig.render(make_scene(false));
    const ShaderFrame reversed = rig.render(make_scene(true));
    bool depth_ok = true;
    bool disparity_ok = true;
    for (int i = 0; i < 3; ++i) {
        const float want_px = model_disparity_px(band_lin[i], 0.35f, 1.0f, static_cast<float>(W));
        for (const ShaderFrame* frame : { &standard, &reversed }) {
            depth_ok = depth_ok && std::fabs(band(*frame, i)[1] - band_lin[i]) < 0.01f;
            disparity_ok = disparity_ok && std::fabs(band(*frame, i)[0] - want_px) < 0.05f;
        }
    }
    std::printf("  Shader disparity at depth 0.05 / 0.35 / 0.95: %.3f / %.3f / %.3f px\n",
        band(standard, 0)[0], band(standard, 1)[0], band(standard, 2)[0]);
    EXPECT_TRUE(depth_ok, "Shader linearizes standard-Z and reversed-Z depth to the same linear depth");
    EXPECT_TRUE(disparity_ok && band(standard, 0)[0] < -1.0f && band(standard, 2)[0] > 1.0f,
        "Shader disparity is negative in front of the convergence plane, zero on it and positive behind it");

    // With the strongest separation and the smallest limit both ends sit on the limit. The pop-out
    // side is held to 60 % of it.
    ShaderScene clamped = make_scene(false);
    clamped.settings.separation = 4.0f;
    clamped.settings.max_disparity_pct = 0.5f;
    const ShaderFrame limited = rig.render(clamped);
    const float limit_px = 0.005f * static_cast<float>(W);
    EXPECT_TRUE(std::fabs(band(limited, 0)[0] + 0.6f * limit_px) < 0.01f &&
                std::fabs(band(limited, 2)[0] - limit_px) < 0.01f,
        "Shader holds the disparity to the max disparity setting");
}

// Row `y` of an eye image: the mean x of the pixels whose red channel is above 128, or -1.
double bright_centroid_x(const std::vector<uint32_t>& img, uint32_t width, uint32_t y) {
    double sum = 0.0, count = 0.0;
    for (uint32_t x = 0; x < width; ++x) {
        if (red_of(img[y * width + x]) > 128) {
            sum += x;
            count += 1.0;
        }
    }
    return count > 0.0 ? sum / count : -1.0;
}

void test_shader_wide_disparity_reaches_the_far_field(StereoShaderRig& rig) {
    // A 4096 pixel wide eye at 4 % maximum disparity moves the far field by 126 pixels.
    constexpr uint32_t W = 4096, H = 16;
    ShaderScene scene;
    scene.width = W;
    scene.height = H;
    scene.color.assign(W * H, pack_rgb(32, 32, 32));
    scene.depth.assign(W * H, 1.0f);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 2040; x < 2056; ++x) {
            scene.color[y * W + x] = pack_rgb(255, 255, 255);
        }
    }
    scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::StandardZ);
    scene.settings.separation = 4.0f;
    scene.settings.max_disparity_pct = 4.0f;

    const ShaderFrame frame = rig.render(scene);
    const double want = model_disparity_px(1.0f, 0.35f, 4.0f, static_cast<float>(W));
    const double left = bright_centroid_x(frame.left, W, H / 2);
    const double right = bright_centroid_x(frame.right, W, H / 2);
    std::printf("  Far marker drawn at 2047.5: left eye %.1f, right eye %.1f (model shift %.1f px)\n", left, right, want);
    EXPECT_TRUE(std::fabs(left - (2047.5 - want)) < 1.0 && std::fabs(right - (2047.5 + want)) < 1.0,
        "Shader moves the far field by the full disparity on a 4096 pixel wide eye");
}

// What one eye shows at a column of a row that CS_PrepareDepth wrote. It tries every column as the
// source, so it has none of the shortcuts of CS_StereoSynthesize.
struct SeenAt {
    // The depth of the nearest surface that lands there. Above 1 nothing does, which makes a hole.
    float depth = 10.0f;
    // The column that gives a hole its first colour.
    uint32_t background_x = 0;
};

SeenAt search_whole_row(const std::array<float, 4>* prep, uint32_t width, uint32_t target,
                        float eye_sign, float head_shift_px, float edge_threshold) {
    const float at = static_cast<float>(target);
    auto lands_at = [&](uint32_t x) {
        return static_cast<float>(x) + eye_sign * prep[x][0] + head_shift_px * (1.0f - prep[x][1]) * 0.15f;
    };
    SeenAt seen;
    float best_score = 1e9f;
    for (uint32_t x = 0; x + 1 < width; ++x) {
        const float depth = prep[x][1], next_depth = prep[x + 1][1];
        const float from = lands_at(x), to = lands_at(x + 1);
        const float step = std::fabs(next_depth - depth);
        const float span = to - from;
        if (step < edge_threshold && span > 0.0f && span <= (step < 0.025f ? 3.75f : 2.25f)) {
            if (at >= from - 0.002f && at <= to + 0.002f) {
                const float t = (span > 1e-4f) ? std::clamp((at - from) / span, 0.0f, 1.0f) : 0.5f;
                seen.depth = std::min(seen.depth, depth + t * (next_depth - depth));
            }
        } else if (std::fabs((depth <= next_depth ? from : to) - at) <= 0.55f) {
            seen.depth = std::min({ seen.depth, depth, next_depth });
        }

        const float dx = static_cast<float>(x) - at;
        const float score = std::fabs(dx) + prep[x][3] * 36.0f - depth * 48.0f + (dx * eye_sign < 0.0f ? 64.0f : 0.0f);
        if (prep[x][2] < 0.5f && score < best_score) {
            best_score = score;
            seen.background_x = x;
        }
    }
    return seen;
}

void test_shader_search_finds_what_the_whole_row_holds(StereoShaderRig& rig) {
    constexpr uint32_t W = 2048, H = 4;
    // Each row is a chain of blocks of random width at random depths. Near and far blocks and HUD
    // panels come up more often than the rest. The colour numbers the columns.
    ShaderScene scene;
    scene.width = W;
    scene.height = H;
    uint32_t state = 1;
    auto next = [&state](uint32_t below) {
        state = state * 1664525u + 1013904223u;
        return (state >> 16) % below;
    };
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W;) {
            const uint32_t end = std::min(W, x + 4 + next(120));
            const uint32_t kind = next(8);
            const float raw = (kind == 0) ? 0.0f
                            : raw_depth_of(kind < 3 ? 0.02f : kind < 5 ? 1.0f : 0.05f + 0.01f * static_cast<float>(next(95)));
            for (; x < end; ++x) {
                scene.color.push_back(pack_rgb(static_cast<int>(x & 255u), static_cast<int>(x >> 8), 128));
                scene.depth.push_back(raw);
            }
        }
    }
    scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::StandardZ);
    scene.settings.separation = 4.0f;
    scene.settings.max_disparity_pct = 6.0f;
    scene.settings.micro_parallax_strength = 1.0f;

    int compared = 0, holes = 0, wrong = 0;
    for (const float head_x : { -0.15f, 0.15f }) {
        scene.head_offset_m[0] = head_x;
        const ShaderFrame frame = rig.render(scene);
        for (uint32_t i = 0; i < W * H; ++i) {
            const uint32_t row = i / W * W;
            if (frame.prep[i][2] > 0.5f) continue;
            for (const float eye_sign : { -1.0f, 1.0f }) {
                const SeenAt want = search_whole_row(&frame.prep[row], W, i - row, eye_sign, head_x * 60.0f,
                                                     scene.settings.depth_edge_threshold);
                const uint32_t shown = (eye_sign < 0.0f ? frame.raw_left : frame.raw_right)[i];
                const int alpha = static_cast<int>(shown >> 24);
                const bool hole = want.depth > 1.0f;
                ++compared;
                holes += hole;
                wrong += hole ? (alpha != 0 || (shown ^ scene.color[row + want.background_x]) << 8 != 0)
                              : (std::abs(alpha - static_cast<int>(std::lround((0.10f + 0.90f * want.depth) * 255.0f))) > 1);
            }
        }
    }
    std::printf("  Search against every column of the row: %d pixels, %d of them holes, %d wrong\n", compared, holes, wrong);
    // A GPU may round a surface that lands right on a limit to the other side of it.
    EXPECT_TRUE(wrong <= 3, "Shader finds the surface and the hole colour that a search of the whole row finds");
}

void test_shader_hud_is_left_alone_and_fills_no_hole(StereoShaderRig& rig) {
    constexpr uint32_t W = 512, H = 64;
    constexpr uint32_t kHudX0 = 150, kHudX1 = 214, kObjectX1 = 290, kY0 = 8, kY1 = 56;
    // A far textured wall. In front of it a HUD panel with two-pixel stripes at the near plane, and
    // right beside the panel an object that pops out of the screen.
    ShaderScene scene;
    scene.width = W;
    scene.height = H;
    scene.color.resize(W * H);
    scene.depth.resize(W * H);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            uint32_t color = pack_rgb(40 + static_cast<int>((x * 7 + y * 3) % 32), 60, 200);
            float depth = 1.0f;
            if (y >= kY0 && y < kY1 && x >= kHudX0 && x < kHudX1) {
                color = (((x - kHudX0) / 2) % 2) ? pack_rgb(20, 230, 40) : pack_rgb(250, 250, 250);
                depth = 0.0f;
            } else if (y >= kY0 && y < kY1 && x >= kHudX1 && x < kObjectX1) {
                color = pack_rgb(220, 20, 20);
                depth = raw_depth_of(0.02f);
            }
            scene.color[y * W + x] = color;
            scene.depth[y * W + x] = depth;
        }
    }
    scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::StandardZ);
    scene.settings.separation = 2.0f;
    scene.settings.max_disparity_pct = 4.0f;

    const ShaderFrame frame = rig.render(scene);

    int changed_hud_pixels = 0;
    for (uint32_t y = kY0; y < kY1; ++y) {
        for (uint32_t x = kHudX0; x < kHudX1; ++x) {
            const uint32_t want = scene.color[y * W + x] & 0x00FFFFFFu;
            changed_hud_pixels += ((frame.left[y * W + x] & 0x00FFFFFFu) != want);
            changed_hud_pixels += ((frame.right[y * W + x] & 0x00FFFFFFu) != want);
        }
    }

    // In the left eye the object moves right by 12 pixels and uncovers x in [214, 226).
    int max_hole_green = 0;
    for (uint32_t y = kY0 + 8; y < kY1 - 8; ++y) {
        for (uint32_t x = kHudX1 + 1; x <= kHudX1 + 11; ++x) {
            max_hole_green = std::max(max_hole_green, green_of(frame.left[y * W + x]));
        }
    }
    std::printf("  HUD pixels changed in either eye: %d, brightest green in the hole beside the HUD: %d (HUD 230 to 250, wall 60)\n",
        changed_hud_pixels, max_hole_green);
    EXPECT_TRUE(changed_hud_pixels == 0, "Shader leaves every HUD pixel as the game drew it");
    EXPECT_TRUE(max_hole_green < 100, "Shader does not fill a hole beside the HUD with HUD colours");
}

void test_shader_scene_beside_a_hud_keeps_its_depth(StereoShaderRig& rig) {
    constexpr uint32_t W = 256, H = 64;
    constexpr uint32_t kHudX0 = 120, kHudX1 = 160, kGlowX0 = 112, kY0 = 16, kY1 = 48;
    // A bright HUD panel at the near plane on a far wall. Left of the panel the wall carries a glow
    // in the panel's colour, the way a soft shadow or an outline drawn into the scene looks.
    ShaderScene scene;
    scene.width = W;
    scene.height = H;
    scene.color.assign(W * H, pack_rgb(30, 40, 90));
    scene.depth.assign(W * H, 1.0f);
    for (uint32_t y = kY0; y < kY1; ++y) {
        for (uint32_t x = kGlowX0; x < kHudX0; ++x) {
            scene.color[y * W + x] = pack_rgb(206, 200, 66);
        }
        for (uint32_t x = kHudX0; x < kHudX1; ++x) {
            scene.color[y * W + x] = pack_rgb(250, 240, 60);
            scene.depth[y * W + x] = 0.0f;
        }
    }
    scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::StandardZ);

    const ShaderFrame frame = rig.render(scene);
    int pulled_forward = 0;
    for (uint32_t y = kY0 + 4; y < kY1 - 4; ++y) {
        for (uint32_t x = kHudX0 - 20; x < kHudX1 + 20; ++x) {
            const bool is_hud = (x >= kHudX0 && x < kHudX1);
            pulled_forward += (!is_hud && frame.prep[y * W + x][1] < 0.99f);
        }
    }
    std::printf("  Wall pixels beside a HUD panel that got a depth nearer than the wall: %d\n", pulled_forward);
    EXPECT_TRUE(pulled_forward == 0, "Shader gives the scene beside a HUD its own depth, not the HUD's");
}

void test_shader_hud_parallax_moves_the_hud_as_one_piece(StereoShaderRig& rig) {
    constexpr uint32_t W = 1024, H = 64;
    constexpr uint32_t kHudX0 = 400, kHudX1 = 464, kRow = 32;
    // A HUD panel whose red channel numbers its columns, on a wall at the convergence plane.
    ShaderScene scene;
    scene.width = W;
    scene.height = H;
    scene.color.assign(W * H, pack_rgb(128, 128, 128));
    scene.depth.assign(W * H, raw_depth_of(0.35f));
    for (uint32_t y = 8; y < 56; ++y) {
        for (uint32_t x = kHudX0; x < kHudX1; ++x) {
            const int code = 40 + 3 * static_cast<int>(x - kHudX0);
            scene.color[y * W + x] = pack_rgb(code, 255 - code, 30);
            scene.depth[y * W + x] = 0.0f;
        }
    }
    scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::StandardZ);
    scene.settings.max_disparity_pct = 0.5f;
    scene.settings.hud_parallax_offset = 1.0f;

    const ShaderFrame frame = rig.render(scene);
    const float shift = 0.01f * static_cast<float>(W);

    // A positive offset puts the HUD behind the screen like distant scenery: left in the left eye
    // and right in the right eye. Column c of the panel must show at kHudX0 + c -/+ shift.
    auto worst_error = [&](const std::vector<uint32_t>& eye, float eye_shift) {
        float worst = 0.0f;
        for (uint32_t c = 1; c + 1 < kHudX1 - kHudX0; ++c) {
            const uint32_t x = static_cast<uint32_t>(std::lround(static_cast<float>(kHudX0 + c) + eye_shift));
            const uint32_t px = eye[kRow * W + x];
            const float shown = (blue_of(px) < 60) ? (static_cast<float>(red_of(px)) - 40.0f) / 3.0f : -100.0f;
            const float want = static_cast<float>(x) - eye_shift - static_cast<float>(kHudX0);
            worst = std::max(worst, std::fabs(shown - want));
        }
        return worst;
    };
    const float left_error = worst_error(frame.left, -shift);
    const float right_error = worst_error(frame.right, +shift);
    std::printf("  HUD moved by %.2f px: worst column error left eye %.2f, right eye %.2f\n", shift, left_error, right_error);
    EXPECT_TRUE(left_error < 0.6f && right_error < 0.6f,
        "Shader moves a HUD with a parallax offset as one piece, behind the screen for a positive offset");
}

void test_shader_reads_depth_inside_the_viewport_only(StereoShaderRig& rig) {
    constexpr uint32_t W = 256, H = 128;
    constexpr uint32_t kDepthW = 512, kDepthH = 256, kViewW = 384, kViewH = 192;
    const float far_lin = 1.0f, near_lin = 0.30f;
    const float outside = raw_depth_of(0.02f);

    // The game renders into the top left 384x192 texels of a larger depth texture, as dynamic
    // resolution does. The picture is far in its upper half and nearer in its lower half. The
    // texels outside the viewport hold a much nearer depth that must never be read.
    auto make_scene = [&](bool stored_upside_down) {
        ShaderScene scene;
        scene.width = W;
        scene.height = H;
        scene.color.assign(W * H, pack_rgb(128, 128, 128));
        scene.depth_width = kDepthW;
        scene.depth_height = kDepthH;
        scene.depth.assign(kDepthW * kDepthH, outside);
        for (uint32_t y = 0; y < kViewH; ++y) {
            const bool upper_half = stored_upside_down ? (y >= kViewH / 2) : (y < kViewH / 2);
            for (uint32_t x = 0; x < kViewW; ++x) {
                scene.depth[y * kDepthW + x] = raw_depth_of(upper_half ? far_lin : near_lin);
            }
        }
        scene.depth_viewport[2] = static_cast<float>(kViewW);
        scene.depth_viewport[3] = static_cast<float>(kViewH);
        scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::StandardZ);
        scene.settings.depth_flip_y = stored_upside_down;
        return scene;
    };
    auto wrong_pixels = [&](const ShaderFrame& frame) {
        int wrong = 0;
        for (uint32_t y = 0; y < H; ++y) {
            // The rows at the step between the halves take the nearer depth by design.
            if (y >= H / 2 - 4 && y < H / 2 + 4) continue;
            const float want = (y < H / 2) ? far_lin : near_lin;
            for (uint32_t x = 0; x < W; ++x) {
                wrong += (std::fabs(frame.prep[y * W + x][1] - want) > 0.01f);
            }
        }
        return wrong;
    };

    const int wrong_upright = wrong_pixels(rig.render(make_scene(false)));
    const int wrong_flipped = wrong_pixels(rig.render(make_scene(true)));
    std::printf("  Depth in a 384x192 viewport of a 512x256 texture: %d wrong pixels upright, %d flipped\n",
        wrong_upright, wrong_flipped);
    EXPECT_TRUE(wrong_upright == 0, "Shader never reads depth from outside the game's viewport");
    EXPECT_TRUE(wrong_flipped == 0, "Shader flips depth inside the game's viewport");
}

void test_shader_keeps_the_picture_in_order_at_the_side_edges(StereoShaderRig& rig) {
    constexpr uint32_t W = 1024, H = 16, kRow = 8;
    // A far wall. Red numbers the columns from the left edge, green from the right edge.
    ShaderScene scene;
    scene.width = W;
    scene.height = H;
    scene.color.resize(W * H);
    scene.depth.assign(W * H, 1.0f);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            scene.color[y * W + x] = pack_rgb(static_cast<int>(std::min(x, 255u)), static_cast<int>(std::min(W - 1 - x, 255u)), 128);
        }
    }
    scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::StandardZ);
    scene.settings.separation = 4.0f;
    scene.settings.max_disparity_pct = 6.0f;

    const ShaderFrame frame = rig.render(scene);

    // The far wall moves 31.5 pixels outwards, and the shift fades to nothing at the side edge it
    // moves towards. Walking away from that edge the picture must keep its order and may squeeze up
    // to 16 source columns into one, which is what the default settings do too.
    int worst_jump_left = 0, worst_jump_right = 0, backward_steps = 0;
    for (uint32_t i = 0; i + 1 < 80; ++i) {
        const int step_left = red_of(frame.left[kRow * W + i + 1]) - red_of(frame.left[kRow * W + i]);
        const int step_right = green_of(frame.right[kRow * W + (W - 2 - i)]) - green_of(frame.right[kRow * W + (W - 1 - i)]);
        worst_jump_left = std::max(worst_jump_left, step_left);
        worst_jump_right = std::max(worst_jump_right, step_right);
        backward_steps += (step_left < -1) + (step_right < -1);
    }
    std::printf("  Largest jump between neighbouring columns at the side edges: left eye %d, right eye %d, backward steps %d\n",
        worst_jump_left, worst_jump_right, backward_steps);
    EXPECT_TRUE(worst_jump_left <= 18 && worst_jump_right <= 18 && backward_steps == 0,
        "Shader keeps the picture in order at the side edges at the largest disparity");
}

void test_shader_maps_bright_float_colours_in_order(StereoShaderRig& rig) {
    constexpr uint32_t W = 256, H = 16, kRow = 8;
    // A float back buffer with a grey ramp from 0.5 to 2.0, and no depth.
    ShaderScene scene;
    scene.width = W;
    scene.height = H;
    scene.color_float.resize(W * H * 4);
    auto ramp = [&](uint32_t x) { return 0.5f + 1.5f * static_cast<float>(x) / static_cast<float>(W - 1); };
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            float* px = &scene.color_float[(y * W + x) * 4];
            px[0] = px[1] = px[2] = ramp(x);
            px[3] = 1.0f;
        }
    }

    const ShaderFrame frame = rig.render(scene);
    int darker_steps = 0, wrong_values = 0;
    for (uint32_t x = 0; x < W; ++x) {
        const int shown = red_of(frame.left[kRow * W + x]);
        const int want = static_cast<int>(std::lround(std::min(ramp(x), 1.0f) * 255.0f));
        wrong_values += (std::abs(shown - want) > 1);
        if (x > 0) {
            darker_steps += (shown < red_of(frame.left[kRow * W + x - 1]));
        }
    }
    std::printf("  Grey ramp 0.5 to 2.0 from a float back buffer: %d steps get darker, %d values off\n", darker_steps, wrong_values);
    EXPECT_TRUE(darker_steps == 0 && wrong_values == 0,
        "Shader passes colours up to 1.0 unchanged and never maps a brighter colour darker");
}

// A grey plane with rectangles of random size, place and brightness on it, softened like a
// downsampled picture. The same seed gives the same plane.
std::vector<float> random_rectangles(uint32_t seed, int count, int min_size, int max_size) {
    constexpr int W = static_cast<int>(depthxr::DepthAligner::kGridWidth);
    constexpr int H = static_cast<int>(depthxr::DepthAligner::kGridHeight);
    auto next = [&seed](int below) {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<int>((seed >> 8) % static_cast<uint32_t>(below));
    };
    std::vector<float> sharp(W * H, 0.5f);
    for (int i = 0; i < count; ++i) {
        const int w = min_size + next(max_size - min_size), h = min_size + next(max_size - min_size);
        const int x0 = next(W - 4), y0 = next(H - 4);
        const float value = static_cast<float>(next(256)) / 255.0f;
        for (int y = y0; y < std::min(H, y0 + h); ++y) {
            for (int x = x0; x < std::min(W, x0 + w); ++x) {
                sharp[y * W + x] = value;
            }
        }
    }
    std::vector<float> soft = sharp;
    for (int y = 1; y + 1 < H; ++y) {
        for (int x = 1; x + 1 < W; ++x) {
            soft[y * W + x] = (sharp[y * W + x] * 4.0f + sharp[y * W + x - 1] + sharp[y * W + x + 1] +
                               sharp[(y - 1) * W + x] + sharp[(y + 1) * W + x]) / 8.0f;
        }
    }
    return soft;
}

void test_depth_aligner_ignores_pictures_unrelated_to_the_depth() {
    constexpr uint32_t W = depthxr::DepthAligner::kGridWidth;
    constexpr uint32_t H = depthxr::DepthAligner::kGridHeight;
    const float aspect = static_cast<float>(W) / static_cast<float>(H);

    // What a pause menu, a map or a video over a paused scene looks like to the aligner: the
    // colour edges and the depth edges have nothing to do with each other.
    struct Kind { const char* name; int colour_count, colour_min, colour_max, depth_count; };
    const Kind kinds[] = {
        { "large panels", 14, 8, 90, 14 },
        { "many small boxes", 60, 3, 30, 10 },
    };
    int corrections = 0, runs = 0;
    for (const Kind& kind : kinds) {
        for (uint32_t seed = 1; seed <= 10; ++seed) {
            const auto luma = random_rectangles(seed * 2u, kind.colour_count, kind.colour_min, kind.colour_max);
            const auto depth = random_rectangles(seed * 2u + 1001u, kind.depth_count, 8, 90);
            depthxr::DepthAligner aligner;
            aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
            aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
            corrections += (aligner.state() == depthxr::DepthAlignState::LockedCorrected);
            ++runs;
        }
    }
    std::printf("  DepthAligner [unrelated colour and depth]: %d of %d pictures made it apply a correction\n", corrections, runs);
    EXPECT_TRUE(corrections == 0, "Auto DepthAligner applies no correction when the picture is unrelated to the depth");

    // The same pictures shown while a game is running must not undo what the aligner knows.
    auto related = [&](float scale) {
        std::vector<float> luma(W * H), depth(W * H);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(W);
                const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(H);
                auto world = [](float wu, float wv) {
                    const bool tower = std::fabs(wu - 0.3f) < 0.05f && wv > 0.25f;
                    const bool block = std::fabs(wu - 0.7f) < 0.12f && std::fabs(wv - 0.6f) < 0.15f;
                    const bool ground = wv > 0.8f + 0.05f * std::sin(wu * 9.0f);
                    return (tower || block || ground) ? 1.0f : 0.0f;
                };
                const float object = world(u, v);
                const float seen = world(0.5f + (u - 0.5f) * scale, 0.5f + (v - 0.5f) * scale);
                depth[y * W + x] = 0.1f + 0.7f * object;
                luma[y * W + x] = 0.8f - 0.5f * seen;
            }
        }
        return std::make_pair(std::move(luma), std::move(depth));
    };
    const auto menu_luma = random_rectangles(77u, 60, 3, 30);

    {
        auto [luma, depth] = related(0.92f);
        depthxr::DepthAligner aligner;
        aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        const bool corrected = aligner.state() == depthxr::DepthAlignState::LockedCorrected &&
                               std::fabs(aligner.params().scale_x - 0.92f) < 0.01f;
        for (int i = 0; i < 6; ++i) {
            aligner.analyze_float_planes(menu_luma.data(), depth.data(), W, H, aspect);
        }
        std::printf("  DepthAligner [menu over a corrected game]: scale %.4f after the menu (0.92 before)\n", aligner.params().scale_x);
        EXPECT_TRUE(corrected && aligner.state() == depthxr::DepthAlignState::LockedCorrected &&
                    std::fabs(aligner.params().scale_x - 0.92f) < 0.01f &&
                    std::fabs(aligner.params().lens_k1) < 0.01f &&
                    std::fabs(aligner.params().offset_x) < 0.004f && std::fabs(aligner.params().offset_y) < 0.004f,
            "Auto DepthAligner keeps its correction while a menu covers the game");
    }
    {
        auto [luma, depth] = related(1.0f);
        depthxr::DepthAligner aligner;
        aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
        const bool aligned = aligner.state() == depthxr::DepthAlignState::LockedAligned;
        for (int i = 0; i < 6; ++i) {
            aligner.analyze_float_planes(menu_luma.data(), depth.data(), W, H, aspect);
        }
        EXPECT_TRUE(aligned && aligner.state() == depthxr::DepthAlignState::LockedAligned,
            "Auto DepthAligner stays at 1:1 while a menu covers an aligned game");
    }
}

void test_depth_aligner_takes_no_longer_for_a_detailed_picture() {
    constexpr uint32_t W = depthxr::DepthAligner::kGridWidth;
    constexpr uint32_t H = depthxr::DepthAligner::kGridHeight;
    const float aspect = static_cast<float>(W) / static_cast<float>(H);

    const auto depth = random_rectangles(5u, 10, 8, 90);
    const auto plain = random_rectangles(6u, 5, 20, 90);
    const auto detailed = random_rectangles(7u, 300, 2, 9);

    // The fastest of several runs, so that a busy machine does not decide the result.
    auto fastest_ms = [&](const std::vector<float>& luma) {
        double fastest = 1e9;
        for (int run = 0; run < 7; ++run) {
            depthxr::DepthAligner aligner;
            const auto start = std::chrono::steady_clock::now();
            aligner.analyze_float_planes(luma.data(), depth.data(), W, H, aspect);
            const std::chrono::duration<double, std::milli> taken = std::chrono::steady_clock::now() - start;
            fastest = std::min(fastest, taken.count());
        }
        return fastest;
    };
    const double plain_ms = fastest_ms(plain);
    const double detailed_ms = fastest_ms(detailed);
    std::printf("  DepthAligner [run time]: plain picture %.2f ms, detailed picture %.2f ms\n", plain_ms, detailed_ms);
    EXPECT_TRUE(detailed_ms <= plain_ms * 2.0,
        "Auto DepthAligner takes about as long for a detailed picture as for a plain one");
}

void test_auto_depth_aligner_and_lens_distortion(depthxr::test::StereoShaderRig& rig) {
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

    if (rig.ready()) {
        auto lin_to_std_z = [](float lin) -> float {
            const float n = 0.1f, f = 100.0f;
            const float ez = n + lin * (f - n);
            return (f * (ez - n)) / (ez * (f - n));
        };
        const float z_char = lin_to_std_z(0.010f);
        const float z_sand = lin_to_std_z(0.025f);

        depthxr::test::ShaderScene scene;
        scene.width = W;
        scene.height = H;
        scene.color.assign(W * H, 0xFF80A0C0u);
        scene.depth.assign(W * H, z_sand);
        for (uint32_t y = 60; y < 120; ++y) {
            for (uint32_t x = 130; x < 190; ++x) {
                scene.depth[y * W + x] = z_char;
            }
        }
        scene.settings.depth_convention = static_cast<int32_t>(depthxr::DepthConvention::StandardZ);

        const auto grid = rig.downsample_for_aligner(scene);
        const int g_char = grid[90 * W + 160][1];
        const int g_sand = grid[90 * W + 40][1];
        const int delta = g_char - g_sand;
        std::printf("  CS_DownsampleAlign foreground contrast: char=%d/255 sand=%d/255 delta=%d/255\n",
            g_char, g_sand, delta);
        EXPECT_TRUE(delta >= 20,
            "CS_DownsampleAlign disparity-space encoding preserves >=20/255 contrast for foreground characters");
    }
}

} // namespace

int main(int argc, char** argv) {
    // A machine without a GPU, such as a CI runner, still has the software rasterizer.
    D3D_DRIVER_TYPE driver_type = D3D_DRIVER_TYPE_HARDWARE;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--software-adapter") == 0) {
            driver_type = D3D_DRIVER_TYPE_WARP;
        } else {
            std::fprintf(stderr, "usage: depthxr_tests [--software-adapter]\n");
            return 2;
        }
    }
    std::printf("=== Running DepthXR Core & GPU Interop Test Suite on the %s ===\n",
        driver_type == D3D_DRIVER_TYPE_WARP ? "software rasterizer" : "default GPU");
    test_profile_store();
    test_headset_profile_and_extensibility();
    test_d3d11_and_d3d12_zero_copy_gpu_interop(driver_type);
    test_shader_reads_each_constant_where_the_engine_writes_it();
    depthxr::test::StereoShaderRig rig(driver_type);
    EXPECT_TRUE(rig.ready(), "The stereo compute shaders compile on a Direct3D 11 device");
    if (rig.ready()) {
        test_hlsl_dibr_stereo_compute_pipeline(rig);
        test_hlsl_furry_bloom_ghosting_elimination(rig);
        test_shader_depth_and_disparity(rig);
        test_shader_wide_disparity_reaches_the_far_field(rig);
        test_shader_search_finds_what_the_whole_row_holds(rig);
        test_shader_hud_is_left_alone_and_fills_no_hole(rig);
        test_shader_scene_beside_a_hud_keeps_its_depth(rig);
        test_shader_hud_parallax_moves_the_hud_as_one_piece(rig);
        test_shader_reads_depth_inside_the_viewport_only(rig);
        test_shader_keeps_the_picture_in_order_at_the_side_edges(rig);
        test_shader_maps_bright_float_colours_in_order(rig);
    }
    test_auto_depth_aligner_and_lens_distortion(rig);
    test_depth_aligner_ignores_pictures_unrelated_to_the_depth();
    test_depth_aligner_takes_no_longer_for_a_detailed_picture();

    if (g_failures == 0) {
        std::printf("=== ALL TESTS PASSED! ===\n");
        return 0;
    } else {
        std::fprintf(stderr, "=== %d TEST(S) FAILED ===\n", g_failures);
        return 1;
    }
}
