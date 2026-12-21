#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace depthxr {

struct DepthAlignmentParams {
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    float offset_x = 0.0f;
    float offset_y = 0.0f;
    float lens_k1 = 0.0f;
};

enum class DepthAlignState : uint32_t {
    Calibrating = 0,
    LockedAligned = 1,
    LockedCorrected = 2,
};

struct DepthAlignFrameReport {
    bool valid_scene = false;
    bool locked_now = false;
    bool updated_now = false;
    float identity_score = 0.0f;
    float current_score = 0.0f;
    float best_score = 0.0f;
    float improvement_ratio = 1.0f;
    DepthAlignmentParams frame_best{};
};

class DepthAligner {
public:
    static constexpr uint32_t kGridWidth = 320;
    static constexpr uint32_t kGridHeight = 180;

    void reset() {
        state_ = DepthAlignState::Calibrating;
        locked_params_ = {};
        pending_params_ = {};
        aligned_votes_ = 0;
        misaligned_votes_ = 0;
        pending_update_votes_ = 0;
        last_ratio_ = 1.0f;
        status_text_ = "Calibrating...";
    }

    DepthAlignState state() const noexcept { return state_; }
    bool is_locked() const noexcept { return state_ != DepthAlignState::Calibrating; }
    const DepthAlignmentParams& params() const noexcept { return locked_params_; }
    float last_improvement_ratio() const noexcept { return last_ratio_; }
    const std::string& status_text() const noexcept { return status_text_; }

    bool should_sample(uint64_t frame_index, uint64_t last_dispatch_frame) const noexcept {
        if (last_dispatch_frame == 0) {
            return true;
        }
        uint64_t interval = 24u;
        switch (state_) {
            case DepthAlignState::Calibrating:
                interval = 24u;
                break;
            case DepthAlignState::LockedAligned:
                interval = (misaligned_votes_ > 0) ? 24u : 300u;
                break;
            case DepthAlignState::LockedCorrected:
                interval = (pending_update_votes_ > 0) ? 16u : 30u;
                break;
        }
        return frame_index >= last_dispatch_frame + interval;
    }

    DepthAlignFrameReport analyze_rg8_frame(
        const uint8_t* rg_data,
        uint32_t width,
        uint32_t height,
        uint32_t row_pitch_bytes,
        float output_aspect)
    {
        DepthAlignFrameReport report{};
        if (!rg_data || width < 64 || height < 36 || row_pitch_bytes < width * 2u) {
            return report;
        }

        const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
        std::vector<float> luma(n, 0.0f);
        std::vector<float> depth(n, 0.0f);
        for (uint32_t y = 0; y < height; ++y) {
            const uint8_t* row = rg_data + static_cast<size_t>(y) * row_pitch_bytes;
            float* l_dst = luma.data() + static_cast<size_t>(y) * width;
            float* d_dst = depth.data() + static_cast<size_t>(y) * width;
            for (uint32_t x = 0; x < width; ++x) {
                l_dst[x] = static_cast<float>(row[x * 2u + 0u]) * (1.0f / 255.0f);
                d_dst[x] = static_cast<float>(row[x * 2u + 1u]) * (1.0f / 255.0f);
            }
        }

        return analyze_float_planes(luma.data(), depth.data(), width, height, output_aspect);
    }

    DepthAlignFrameReport analyze_float_planes(
        const float* luma,
        const float* depth,
        uint32_t width,
        uint32_t height,
        float output_aspect)
    {
        DepthAlignFrameReport report{};
        if (!luma || !depth || width < 64 || height < 36) {
            return report;
        }

        const float aspect = std::clamp(output_aspect, 0.5f, 4.0f);
        const float inv_aspect = 1.0f / aspect;
        const float r2_corner = 1.0f + inv_aspect * inv_aspect;
        const float wf = static_cast<float>(width);
        const float hf = static_cast<float>(height);
        const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);

        std::vector<float> eC(n, 0.0f);
        std::vector<float> nxC(n, 0.0f);
        std::vector<float> nyC(n, 0.0f);
        std::vector<float> rawVxD(n, 0.0f);
        std::vector<float> rawVyD(n, 0.0f);
        std::vector<float> vxD(n, 0.0f);
        std::vector<float> vyD(n, 0.0f);

        float depth_edge_sum = 0.0f;
        const uint32_t roi_x0 = std::max<uint32_t>(3u, static_cast<uint32_t>(wf * 0.03f));
        const uint32_t roi_x1 = std::min<uint32_t>(width - 3u, static_cast<uint32_t>(wf * 0.97f));
        const uint32_t roi_y0 = std::max<uint32_t>(3u, static_cast<uint32_t>(hf * 0.03f));
        const uint32_t roi_y1 = std::min<uint32_t>(height - 3u, static_cast<uint32_t>(hf * 0.97f));

        for (uint32_t y = 2; y + 2 < height; ++y) {
            const size_t row = static_cast<size_t>(y) * width;
            const size_t row_u = static_cast<size_t>(y - 1) * width;
            const size_t row_d = static_cast<size_t>(y + 1) * width;
            for (uint32_t x = 2; x + 2 < width; ++x) {
                const float gxc = luma[row + x + 1] - luma[row + x - 1];
                const float gyc = luma[row_d + x] - luma[row_u + x];
                const float magc = std::sqrt(gxc * gxc + gyc * gyc);
                if (magc > 1e-4f) {
                    const float inv_mc = 1.0f / magc;
                    eC[row + x] = std::clamp(magc * 12.0f, 0.0f, 1.0f);
                    nxC[row + x] = gxc * inv_mc;
                    nyC[row + x] = gyc * inv_mc;
                }

                const float gxd = depth[row + x + 1] - depth[row + x - 1];
                const float gyd = depth[row_d + x] - depth[row_u + x];
                const float magd = std::sqrt(gxd * gxd + gyd * gyd);
                if (magd > 1e-4f) {
                    const float ed = std::clamp(magd * 8.0f, 0.0f, 1.0f);
                    const float scale_d = ed / magd;
                    rawVxD[row + x] = gxd * scale_d;
                    rawVyD[row + x] = gyd * scale_d;
                    if (x >= roi_x0 && x < roi_x1 && y >= roi_y0 && y < roi_y1 && ed > 0.08f) {
                        depth_edge_sum += ed;
                    }
                }
            }
        }

        for (uint32_t y = 1; y + 1 < height; ++y) {
            const size_t row = static_cast<size_t>(y) * width;
            const size_t row_u = static_cast<size_t>(y - 1) * width;
            const size_t row_d = static_cast<size_t>(y + 1) * width;
            for (uint32_t x = 1; x + 1 < width; ++x) {
                vxD[row + x] = (rawVxD[row + x] * 4.0f + rawVxD[row + x - 1] + rawVxD[row + x + 1] +
                                rawVxD[row_u + x] + rawVxD[row_d + x]) * 0.125f;
                vyD[row + x] = (rawVyD[row + x] * 4.0f + rawVyD[row + x - 1] + rawVyD[row + x + 1] +
                                rawVyD[row_u + x] + rawVyD[row_d + x]) * 0.125f;
            }
        }

        struct EdgeSample {
            float dx;
            float dy;
            float r2;
            float w;
            float nx;
            float ny;
        };
        std::vector<EdgeSample> samples;
        samples.reserve(n / 6);

        for (uint32_t y = roi_y0; y < roi_y1; ++y) {
            const float v = (static_cast<float>(y) + 0.5f) / hf;
            const float dy = 2.0f * v - 1.0f;
            const float dy_iso = dy * inv_aspect;
            const size_t row = static_cast<size_t>(y) * width;
            for (uint32_t x = roi_x0; x < roi_x1; ++x) {
                const float w = eC[row + x];
                if (w > 0.08f) {
                    const float u = (static_cast<float>(x) + 0.5f) / wf;
                    const float dx = 2.0f * u - 1.0f;
                    samples.push_back({ dx, dy, dx * dx + dy_iso * dy_iso, w, nxC[row + x], nyC[row + x] });
                }
            }
        }

        if (samples.size() < 200 || depth_edge_sum < 15.0f) {
            return report;
        }

        // The search below takes time in proportion to the samples, and it runs on the game's
        // render thread. Samples picked at even steps are enough to find the warp.
        constexpr size_t kMaxSearchSamples = 2048;
        const size_t edge_pixel_count = samples.size();
        if (edge_pixel_count > kMaxSearchSamples) {
            for (size_t i = 0; i < kMaxSearchSamples; ++i) {
                samples[i] = samples[i * edge_pixel_count / kMaxSearchSamples];
            }
            samples.resize(kMaxSearchSamples);
        }
        const float edge_pixels_per_sample = static_cast<float>(edge_pixel_count) / static_cast<float>(samples.size());

        const float max_fx = wf - 1.001f;
        const float max_fy = hf - 1.001f;
        const float* vxD_ptr = vxD.data();
        const float* vyD_ptr = vyD.data();
        const int w_i = static_cast<int>(width);

        struct DepthEdge {
            float x;
            float y;
        };
        auto depth_edge_at = [&](float u, float v) -> DepthEdge {
            const float fx = std::clamp(u * wf - 0.5f, 0.0f, max_fx);
            const float fy = std::clamp(v * hf - 0.5f, 0.0f, max_fy);
            const int x0 = static_cast<int>(fx);
            const int y0 = static_cast<int>(fy);
            const float tx = fx - static_cast<float>(x0);
            const float ty = fy - static_cast<float>(y0);
            const int idx = y0 * w_i + x0;
            const float itx = 1.0f - tx;
            const float ity = 1.0f - ty;
            const float rx0 = vxD_ptr[idx] * itx + vxD_ptr[idx + 1] * tx;
            const float rx1 = vxD_ptr[idx + w_i] * itx + vxD_ptr[idx + w_i + 1] * tx;
            const float ry0 = vyD_ptr[idx] * itx + vyD_ptr[idx + 1] * tx;
            const float ry1 = vyD_ptr[idx + w_i] * itx + vyD_ptr[idx + w_i + 1] * tx;
            return { rx0 * ity + rx1 * ty, ry0 * ity + ry1 * ty };
        };

        auto eval_warp = [&](float sx, float sy, float k1, float ox, float oy) -> float {
            float acc = 0.0f;
            for (const EdgeSample& s : samples) {
                const float kr = k1 * s.r2;
                const DepthEdge d = depth_edge_at(0.5f + 0.5f * s.dx * (sx + kr) + ox,
                                                  0.5f + 0.5f * s.dy * (sy + kr) + oy);
                acc += s.w * std::fabs(s.nx * d.x + s.ny * d.y);
            }
            return acc;
        };

        // The search always finds some warp that scores better than the others, also when the
        // picture is a menu or a video and has nothing to do with the depth. What tells the two
        // apart is how much of the depth edges the colour edges account for. Under the right warp
        // of a real scene that is most of them, in every direction. A chance fit accounts for a few,
        // or for the one long line it happened to catch.
        auto explains_depth_edges = [&](const DepthAlignmentParams& p) -> bool {
            constexpr float kMinExplainedShare = 0.25f;
            constexpr float kMinDirectionShare = 0.10f;

            float explained_x = 0.0f;
            float explained_y = 0.0f;
            for (const EdgeSample& s : samples) {
                const float kr = p.lens_k1 * s.r2;
                const DepthEdge d = depth_edge_at(0.5f + 0.5f * s.dx * (p.scale_x + kr) + p.offset_x,
                                                  0.5f + 0.5f * s.dy * (p.scale_y + kr) + p.offset_y);
                const float match = s.w * std::fabs(s.nx * d.x + s.ny * d.y);
                explained_x += match * s.nx * s.nx;
                explained_y += match * s.ny * s.ny;
            }

            float total_x = 0.0f;
            float total_y = 0.0f;
            for (uint32_t y = roi_y0; y < roi_y1; ++y) {
                const float dy = 2.0f * (static_cast<float>(y) + 0.5f) / hf - 1.0f;
                const float dy_iso = dy * inv_aspect;
                for (uint32_t x = roi_x0; x < roi_x1; ++x) {
                    const float dx = 2.0f * (static_cast<float>(x) + 0.5f) / wf - 1.0f;
                    const float kr = p.lens_k1 * (dx * dx + dy_iso * dy_iso);
                    const DepthEdge d = depth_edge_at(0.5f + 0.5f * dx * (p.scale_x + kr) + p.offset_x,
                                                      0.5f + 0.5f * dy * (p.scale_y + kr) + p.offset_y);
                    const float strength = std::sqrt(d.x * d.x + d.y * d.y);
                    if (strength > 1e-5f) {
                        total_x += d.x * d.x / strength;
                        total_y += d.y * d.y / strength;
                    }
                }
            }

            // With depth edges in one direction only, a warp cannot be told from a shift along them.
            if (std::min(total_x, total_y) < kMinDirectionShare * (total_x + total_y)) {
                return false;
            }
            return explained_x * edge_pixels_per_sample >= kMinExplainedShare * total_x &&
                   explained_y * edge_pixels_per_sample >= kMinExplainedShare * total_y;
        };

        auto preserves_viewport_framing = [](float s, float k1) noexcept -> bool {
            constexpr float kPureScaleMaxK1 = 0.002f;
            constexpr float kMinInvariantR2 = 0.75f;
            constexpr float kMaxInvariantR2 = 1.55f;
            if (std::fabs(k1) <= kPureScaleMaxK1) {
                return true;
            }
            const float invariant_r2 = (1.0f - s) / k1;
            return invariant_r2 >= kMinInvariantR2 && invariant_r2 <= kMaxInvariantR2;
        };

        const float score_id = eval_warp(1.0f, 1.0f, 0.0f, 0.0f, 0.0f);
        const float score_curr = (state_ == DepthAlignState::LockedCorrected)
            ? eval_warp(locked_params_.scale_x, locked_params_.scale_y, locked_params_.lens_k1,
                        locked_params_.offset_x, locked_params_.offset_y)
            : score_id;

        float best_score = score_id;
        DepthAlignmentParams best{};
        if (state_ == DepthAlignState::LockedCorrected && score_curr > best_score) {
            best_score = score_curr;
            best = locked_params_;
        }

        for (int i = -16; i <= 8; ++i) {
            if (i == 0) continue;
            const float s = 1.0f + static_cast<float>(i) * 0.01f;
            const float sc = eval_warp(s, s, 0.0f, 0.0f, 0.0f);
            if (sc > best_score) {
                best_score = sc;
                best = { s, s, 0.0f, 0.0f, 0.0f };
            }
        }

        const float ref_radii[3] = { 0.95f, 1.15f, r2_corner };
        for (int i = -14; i <= 14; ++i) {
            if (i == 0) continue;
            const float k1 = static_cast<float>(i) * 0.01f;
            for (float r2_ref : ref_radii) {
                const float s = std::clamp(1.0f - k1 * r2_ref, 0.84f, 1.12f);
                if (!preserves_viewport_framing(s, k1)) continue;
                const float sc = eval_warp(s, s, k1, 0.0f, 0.0f);
                if (sc > best_score) {
                    best_score = sc;
                    best = { s, s, 0.0f, 0.0f, k1 };
                }
            }
        }

        for (int i = -8; i <= 8; ++i) {
            if (i == 0) continue;
            const float o = static_cast<float>(i) * 0.005f;
            const float sc_x = eval_warp(1.0f, 1.0f, 0.0f, o, 0.0f);
            if (sc_x > best_score) {
                best_score = sc_x;
                best = { 1.0f, 1.0f, o, 0.0f, 0.0f };
            }
            const float sc_y = eval_warp(1.0f, 1.0f, 0.0f, 0.0f, o);
            if (sc_y > best_score) {
                best_score = sc_y;
                best = { 1.0f, 1.0f, 0.0f, o, 0.0f };
            }
        }

        const float steps[3] = { 0.008f, 0.002f, 0.001f };
        for (float step : steps) {
            const float s0 = best.scale_x;
            const float k0 = best.lens_k1;
            const float ox0 = best.offset_x;
            const float oy0 = best.offset_y;
            for (int ds = -2; ds <= 2; ++ds) {
                for (int dk = -2; dk <= 2; ++dk) {
                    if (ds == 0 && dk == 0) continue;
                    const float s = std::clamp(s0 + static_cast<float>(ds) * step, 0.84f, 1.12f);
                    const float k = std::clamp(k0 + static_cast<float>(dk) * step, -0.14f, 0.14f);
                    if (!preserves_viewport_framing(s, k)) continue;
                    const float sc = eval_warp(s, s, k, ox0, oy0);
                    if (sc > best_score) {
                        best_score = sc;
                        best.scale_x = s;
                        best.scale_y = s;
                        best.lens_k1 = k;
                    }
                }
            }
        }

        if (best_score > score_id * 1.25f) {
            float off_best_score = best_score;
            float best_ox = best.offset_x;
            float best_oy = best.offset_y;
            for (int ix = -3; ix <= 3; ++ix) {
                for (int iy = -3; iy <= 3; ++iy) {
                    if (ix == 0 && iy == 0) continue;
                    const float ox = std::clamp(best.offset_x + static_cast<float>(ix) * 0.004f, -0.06f, 0.06f);
                    const float oy = std::clamp(best.offset_y + static_cast<float>(iy) * 0.004f, -0.06f, 0.06f);
                    const float sc = eval_warp(best.scale_x, best.scale_y, best.lens_k1, ox, oy);
                    if (sc > off_best_score) {
                        off_best_score = sc;
                        best_ox = ox;
                        best_oy = oy;
                    }
                }
            }
            if (off_best_score > best_score * 1.05f) {
                best_score = off_best_score;
                best.offset_x = best_ox;
                best.offset_y = best_oy;
            }
        }

        if (std::fabs(best.lens_k1) > 0.001f) {
            const float pure_sc = eval_warp(best.scale_x, best.scale_y, 0.0f, best.offset_x, best.offset_y);
            if (pure_sc >= best_score * 0.985f) {
                best.lens_k1 = 0.0f;
                best_score = pure_sc;
            }
        }

        if (!explains_depth_edges(best)) {
            return report;
        }

        const float ratio = (score_id > 1e-4f) ? (best_score / score_id) : 1.0f;
        const float gain_over_curr = (score_curr > 1e-4f) ? (best_score / score_curr) : 1.0f;
        report.valid_scene = true;
        report.identity_score = score_id;
        report.current_score = score_curr;
        report.best_score = best_score;
        report.improvement_ratio = ratio;
        report.frame_best = best;
        last_ratio_ = ratio;

        switch (state_) {
            case DepthAlignState::Calibrating:
                update_calibrating(best, ratio, report);
                break;
            case DepthAlignState::LockedAligned:
                update_aligned_sentinel(best, ratio, report);
                break;
            case DepthAlignState::LockedCorrected:
                update_tracking_corrected(best, score_id, score_curr, ratio, gain_over_curr, edge_pixel_count, report);
                break;
        }

        return report;
    }

private:
    void update_calibrating(const DepthAlignmentParams& best, float ratio, DepthAlignFrameReport& report) {
        if (ratio < 1.25f) {
            aligned_votes_ += 1;
            misaligned_votes_ = 0;
            if (aligned_votes_ >= 2) {
                state_ = DepthAlignState::LockedAligned;
                locked_params_ = {};
                status_text_ = "Aligned (1:1)";
                report.locked_now = true;
            }
        } else if (ratio >= 1.32f) {
            aligned_votes_ = 0;
            if (misaligned_votes_ == 0) {
                pending_params_ = best;
                misaligned_votes_ = 1;
            } else if (params_consistent(best, pending_params_)) {
                locked_params_ = blend_params(pending_params_, best, 0.5f);
                state_ = DepthAlignState::LockedCorrected;
                misaligned_votes_ = 0;
                pending_update_votes_ = 0;
                format_corrected_status(ratio);
                report.locked_now = true;
            } else {
                pending_params_ = best;
                misaligned_votes_ = 1;
            }
        }
    }

    void update_aligned_sentinel(const DepthAlignmentParams& best, float ratio, DepthAlignFrameReport& report) {
        if (ratio >= 1.32f) {
            if (misaligned_votes_ == 0) {
                pending_params_ = best;
                misaligned_votes_ = 1;
            } else if (params_consistent(best, pending_params_)) {
                locked_params_ = blend_params(pending_params_, best, 0.5f);
                state_ = DepthAlignState::LockedCorrected;
                misaligned_votes_ = 0;
                aligned_votes_ = 0;
                pending_update_votes_ = 0;
                format_corrected_status(ratio);
                report.locked_now = true;
                report.updated_now = true;
            } else {
                pending_params_ = best;
                misaligned_votes_ = 1;
            }
        } else {
            misaligned_votes_ = 0;
        }
    }

    void update_tracking_corrected(
        const DepthAlignmentParams& best,
        float score_id,
        float score_curr,
        float ratio,
        float gain_over_curr,
        size_t sample_count,
        DepthAlignFrameReport& report)
    {
        const bool is_unwarped_now = (sample_count >= 600) && (score_id >= score_curr * 1.15f) && (ratio < 1.12f);
        if (is_unwarped_now) {
            aligned_votes_ += 1;
            pending_update_votes_ = 0;
            if (aligned_votes_ >= 5) {
                state_ = DepthAlignState::LockedAligned;
                locked_params_ = {};
                aligned_votes_ = 0;
                status_text_ = "Aligned (1:1)";
                report.updated_now = true;
            }
            return;
        }
        aligned_votes_ = 0;

        const bool meaningfully_different =
            std::fabs(best.scale_x - locked_params_.scale_x) >= 0.008f ||
            std::fabs(best.lens_k1 - locked_params_.lens_k1) >= 0.008f ||
            std::fabs(best.offset_x - locked_params_.offset_x) >= 0.005f ||
            std::fabs(best.offset_y - locked_params_.offset_y) >= 0.005f;

        if (!meaningfully_different || gain_over_curr < 1.06f || ratio < 1.20f) {
            pending_update_votes_ = 0;
            return;
        }

        if (pending_update_votes_ == 0 || !params_consistent(best, pending_params_)) {
            pending_params_ = best;
            pending_update_votes_ = 1;
        } else {
            const DepthAlignmentParams target = blend_params(pending_params_, best, 0.5f);
            const float alpha = (gain_over_curr >= 1.25f) ? 0.85f : 0.65f;
            locked_params_ = blend_params(locked_params_, target, alpha);
            pending_update_votes_ = 0;
            format_corrected_status(ratio);
            report.updated_now = true;
        }
    }

    static bool params_consistent(const DepthAlignmentParams& a, const DepthAlignmentParams& b) noexcept {
        return std::fabs(a.scale_x - b.scale_x) <= 0.035f &&
               std::fabs(a.scale_y - b.scale_y) <= 0.035f &&
               std::fabs(a.lens_k1 - b.lens_k1) <= 0.035f &&
               std::fabs(a.offset_x - b.offset_x) <= 0.015f &&
               std::fabs(a.offset_y - b.offset_y) <= 0.015f;
    }

    static DepthAlignmentParams blend_params(
        const DepthAlignmentParams& from,
        const DepthAlignmentParams& to,
        float alpha) noexcept
    {
        const float inv = 1.0f - alpha;
        return {
            from.scale_x * inv + to.scale_x * alpha,
            from.scale_y * inv + to.scale_y * alpha,
            from.offset_x * inv + to.offset_x * alpha,
            from.offset_y * inv + to.offset_y * alpha,
            from.lens_k1 * inv + to.lens_k1 * alpha
        };
    }

    void format_corrected_status(float ratio) {
        char buf[160] = {};
        std::snprintf(buf, sizeof(buf),
            "Auto-aligned (scale=%.3f, lens=%+.3f, off=%+.3f,%+.3f | +%.0f%%)",
            locked_params_.scale_x, locked_params_.lens_k1,
            locked_params_.offset_x, locked_params_.offset_y,
            (ratio - 1.0f) * 100.0f);
        status_text_ = buf;
    }

    DepthAlignState state_ = DepthAlignState::Calibrating;
    DepthAlignmentParams locked_params_{};
    DepthAlignmentParams pending_params_{};
    int aligned_votes_ = 0;
    int misaligned_votes_ = 0;
    int pending_update_votes_ = 0;
    float last_ratio_ = 1.0f;
    std::string status_text_ = "Calibrating...";
};

} // namespace depthxr
