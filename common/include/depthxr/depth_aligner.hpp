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
    float identity_score = 0.0f;
    float best_score = 0.0f;
    float improvement_ratio = 1.0f;
    DepthAlignmentParams frame_best{};
};

// Zero-dependency automatic Color-to-Depth UV alignment calibrator.
// Detects post-processing radial barrel/pincushion lens distortion (e.g. Journey, Outer Wilds,
// Hellblade), overscan guard-band crops, and subtle UV offsets by maximizing normalized edge
// gradient alignment between a tiny downsampled (320x180) luminance buffer and raw linearized
// depth buffer. Uses a strict 2-frame consensus gate (>= +32% edge-match gain over 1:1 Identity)
// so already-aligned games lock permanently to 1:1 Identity with zero false positives and zero
// ongoing runtime cost.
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
        last_ratio_ = 1.0f;
        status_text_ = "Calibrating...";
    }

    DepthAlignState state() const noexcept { return state_; }
    bool is_locked() const noexcept { return state_ != DepthAlignState::Calibrating; }
    const DepthAlignmentParams& params() const noexcept { return locked_params_; }
    float last_improvement_ratio() const noexcept { return last_ratio_; }
    const std::string& status_text() const noexcept { return status_text_; }

    // Analyze one downsampled interleaved RG8 frame (R = color luma [0..255], G = raw linear depth [0..255]).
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
        if (is_locked()) {
            report.valid_scene = true;
            report.frame_best = locked_params_;
            report.improvement_ratio = last_ratio_;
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
        if (is_locked()) {
            report.valid_scene = true;
            report.frame_best = locked_params_;
            report.improvement_ratio = last_ratio_;
            return report;
        }

        const float aspect = std::clamp(output_aspect, 0.5f, 4.0f);
        const float inv_aspect = 1.0f / aspect;
        const float r2_corner = 1.0f + inv_aspect * inv_aspect;
        const float wf = static_cast<float>(width);
        const float hf = static_cast<float>(height);
        const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);

        std::vector<float> eC(n, 0.0f);
        std::vector<float> eD(n, 0.0f);
        std::vector<float> eDs(n, 0.0f);

        for (uint32_t y = 2; y + 2 < height; ++y) {
            const size_t row = static_cast<size_t>(y) * width;
            const size_t row_u = static_cast<size_t>(y - 1) * width;
            const size_t row_d = static_cast<size_t>(y + 1) * width;
            for (uint32_t x = 2; x + 2 < width; ++x) {
                const float gc = std::fabs(luma[row + x + 1] - luma[row + x - 1]) +
                                 std::fabs(luma[row_d + x] - luma[row_u + x]);
                const float gd = std::fabs(depth[row + x + 1] - depth[row + x - 1]) +
                                 std::fabs(depth[row_d + x] - depth[row_u + x]);
                eC[row + x] = std::clamp(gc * 12.0f, 0.0f, 1.0f);
                eD[row + x] = std::clamp(gd * 8.0f, 0.0f, 1.0f);
            }
        }

        // Smooth depth edge map with a 5-tap cross kernel for smooth bilinear capture basin
        float depth_edge_sum = 0.0f;
        const uint32_t roi_x0 = std::max<uint32_t>(3u, static_cast<uint32_t>(wf * 0.04f));
        const uint32_t roi_x1 = std::min<uint32_t>(width - 3u, static_cast<uint32_t>(wf * 0.96f));
        const uint32_t roi_y0 = std::max<uint32_t>(3u, static_cast<uint32_t>(hf * 0.04f));
        const uint32_t roi_y1 = std::min<uint32_t>(height - 3u, static_cast<uint32_t>(hf * 0.96f));

        for (uint32_t y = 1; y + 1 < height; ++y) {
            const size_t row = static_cast<size_t>(y) * width;
            const size_t row_u = static_cast<size_t>(y - 1) * width;
            const size_t row_d = static_cast<size_t>(y + 1) * width;
            for (uint32_t x = 1; x + 1 < width; ++x) {
                const float v = (eD[row + x] * 4.0f + eD[row + x - 1] + eD[row + x + 1] +
                                 eD[row_u + x] + eD[row_d + x]) * 0.125f;
                eDs[row + x] = v;
                if (x >= roi_x0 && x < roi_x1 && y >= roi_y0 && y < roi_y1 && eD[row + x] > 0.08f) {
                    depth_edge_sum += eD[row + x];
                }
            }
        }

        struct EdgeSample {
            float dx;
            float dy;
            float r2;
            float w;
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
                    samples.push_back({ dx, dy, dx * dx + dy_iso * dy_iso, w });
                }
            }
        }

        // Require a genuine 3D scene with rich silhouette edges before voting
        if (samples.size() < 200 || depth_edge_sum < 15.0f) {
            return report;
        }

        const float max_fx = wf - 1.001f;
        const float max_fy = hf - 1.001f;
        const float* eDs_ptr = eDs.data();
        const int w_i = static_cast<int>(width);

        auto eval_warp = [&](float sx, float sy, float k1, float ox, float oy) -> float {
            float acc = 0.0f;
            for (const EdgeSample& s : samples) {
                const float kr = k1 * s.r2;
                const float u = 0.5f + 0.5f * s.dx * (sx + kr) + ox;
                const float v = 0.5f + 0.5f * s.dy * (sy + kr) + oy;
                const float fx = std::clamp(u * wf - 0.5f, 0.0f, max_fx);
                const float fy = std::clamp(v * hf - 0.5f, 0.0f, max_fy);
                const int x0 = static_cast<int>(fx);
                const int y0 = static_cast<int>(fy);
                const float tx = fx - static_cast<float>(x0);
                const float ty = fy - static_cast<float>(y0);
                const int idx = y0 * w_i + x0;
                const float r0 = eDs_ptr[idx] * (1.0f - tx) + eDs_ptr[idx + 1] * tx;
                const float r1 = eDs_ptr[idx + w_i] * (1.0f - tx) + eDs_ptr[idx + w_i + 1] * tx;
                acc += s.w * (r0 * (1.0f - ty) + r1 * ty);
            }
            return acc;
        };

        const float score_id = eval_warp(1.0f, 1.0f, 0.0f, 0.0f, 0.0f);
        float best_score = score_id;
        DepthAlignmentParams best{};

        // Stage 1A: 1D pure uniform overscan scale [0.82 .. 1.08]
        for (int i = -18; i <= 8; ++i) {
            if (i == 0) continue;
            const float s = 1.0f + static_cast<float>(i) * 0.01f;
            const float sc = eval_warp(s, s, 0.0f, 0.0f, 0.0f);
            if (sc > best_score) {
                best_score = sc;
                best = { s, s, 0.0f, 0.0f, 0.0f };
            }
        }

        // Stage 1B: 1D corner-preserving radial barrel/pincushion lens distortion family
        for (int i = -14; i <= 18; ++i) {
            if (i == 0) continue;
            const float k1 = static_cast<float>(i) * 0.01f;
            const float s = 1.0f - k1 * r2_corner;
            const float sc = eval_warp(s, s, k1, 0.0f, 0.0f);
            if (sc > best_score) {
                best_score = sc;
                best = { s, s, 0.0f, 0.0f, k1 };
            }
        }

        // Stage 1C: 1D pure small UV translation offset [-0.04 .. +0.04]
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

        // Stage 2: Local 2D (s, k1) refinement around coarse winner (coarse -> medium -> micro)
        const float steps[3] = { 0.008f, 0.002f, 0.001f };
        for (float step : steps) {
            const float s0 = best.scale_x;
            const float k0 = best.lens_k1;
            const float ox0 = best.offset_x;
            const float oy0 = best.offset_y;
            for (int ds = -2; ds <= 2; ++ds) {
                for (int dk = -2; dk <= 2; ++dk) {
                    if (ds == 0 && dk == 0) continue;
                    const float s = std::clamp(s0 + static_cast<float>(ds) * step, 0.75f, 1.15f);
                    const float k = std::clamp(k0 + static_cast<float>(dk) * step, -0.25f, 0.25f);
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

        // Stage 3: Only accept non-zero (ox, oy) refinement if it yields a meaningful >= +5% gain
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

        // Clean near-zero lens_k1 if pure scale is within 1.5% of best score (prefer simpler model!)
        if (std::fabs(best.lens_k1) > 0.001f) {
            const float pure_sc = eval_warp(best.scale_x, best.scale_y, 0.0f, best.offset_x, best.offset_y);
            if (pure_sc >= best_score * 0.985f) {
                best.lens_k1 = 0.0f;
                best_score = pure_sc;
            }
        }

        const float ratio = (score_id > 1e-4f) ? (best_score / score_id) : 1.0f;
        report.valid_scene = true;
        report.identity_score = score_id;
        report.best_score = best_score;
        report.improvement_ratio = ratio;
        report.frame_best = best;
        last_ratio_ = ratio;

        // Strict consensus & zero-false-positive promotion gate:
        // - Already-aligned scenes yield ratio ~ 1.00 - 1.05 -> lock 1:1 Identity after 2 frames
        // - Truly misaligned scenes (e.g., Journey lens distortion, overscan) yield ratio >= 1.32 ->
        //   confirm across 2 agreeing frames and lock!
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
            } else {
                const bool consistent =
                    std::fabs(best.scale_x - pending_params_.scale_x) <= 0.035f &&
                    std::fabs(best.scale_y - pending_params_.scale_y) <= 0.035f &&
                    std::fabs(best.lens_k1 - pending_params_.lens_k1) <= 0.035f &&
                    std::fabs(best.offset_x - pending_params_.offset_x) <= 0.015f &&
                    std::fabs(best.offset_y - pending_params_.offset_y) <= 0.015f;
                if (consistent) {
                    locked_params_.scale_x  = 0.5f * (pending_params_.scale_x + best.scale_x);
                    locked_params_.scale_y  = 0.5f * (pending_params_.scale_y + best.scale_y);
                    locked_params_.lens_k1  = 0.5f * (pending_params_.lens_k1 + best.lens_k1);
                    locked_params_.offset_x = 0.5f * (pending_params_.offset_x + best.offset_x);
                    locked_params_.offset_y = 0.5f * (pending_params_.offset_y + best.offset_y);
                    state_ = DepthAlignState::LockedCorrected;
                    char buf[160] = {};
                    std::snprintf(buf, sizeof(buf),
                        "Auto-aligned (scale=%.3f, lens=%+.3f, off=%+.3f,%+.3f | +%.0f%%)",
                        locked_params_.scale_x, locked_params_.lens_k1,
                        locked_params_.offset_x, locked_params_.offset_y,
                        (ratio - 1.0f) * 100.0f);
                    status_text_ = buf;
                    report.locked_now = true;
                } else {
                    pending_params_ = best;
                    misaligned_votes_ = 1;
                }
            }
        }

        return report;
    }

private:
    DepthAlignState state_ = DepthAlignState::Calibrating;
    DepthAlignmentParams locked_params_{};
    DepthAlignmentParams pending_params_{};
    int aligned_votes_ = 0;
    int misaligned_votes_ = 0;
    float last_ratio_ = 1.0f;
    std::string status_text_ = "Calibrating...";
};

} // namespace depthxr
