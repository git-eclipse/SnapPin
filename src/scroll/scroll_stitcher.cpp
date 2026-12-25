#include "snappin/scroll_api.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace snappin {

namespace {

struct LumaImage {
    int32_t width = 0;
    int32_t height = 0;
    std::vector<uint8_t> data; // Row-major 8-bit grayscale over sampled x columns.

    bool empty() const noexcept { return width <= 0 || height <= 0 || data.empty(); }
    const uint8_t* RowPtr(int32_t y) const noexcept {
        return data.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
    }
};

LumaImage ExtractLuma(const BgraImage& img, int32_t x0, int32_t x1, int32_t x_step) {
    LumaImage out;
    if (img.empty() || x1 <= x0 || x_step <= 0) return out;
    out.width = (x1 - x0 + x_step - 1) / x_step;
    out.height = img.height;
    out.data.resize(static_cast<size_t>(out.width) * static_cast<size_t>(out.height));

    for (int32_t y = 0; y < img.height; ++y) {
        const uint8_t* src = img.ConstRowPtr(y);
        uint8_t* dst = out.data.data() + static_cast<size_t>(y) * static_cast<size_t>(out.width);
        int32_t ox = 0;
        for (int32_t x = x0; x < x1; x += x_step, ++ox) {
            const uint8_t b = src[x * 4 + 0];
            const uint8_t g = src[x * 4 + 1];
            const uint8_t r = src[x * 4 + 2];
            dst[ox] = static_cast<uint8_t>((77 * r + 150 * g + 29 * b) >> 8);
        }
    }
    return out;
}

LumaImage CropLumaRows(const LumaImage& src, int32_t y0, int32_t y1) {
    LumaImage out;
    y0 = std::clamp(y0, 0, src.height);
    y1 = std::clamp(y1, y0, src.height);
    if (src.empty() || y1 <= y0) return out;
    out.width = src.width;
    out.height = y1 - y0;
    const size_t row_bytes = static_cast<size_t>(src.width);
    out.data.resize(row_bytes * static_cast<size_t>(out.height));
    std::memcpy(out.data.data(), src.RowPtr(y0), row_bytes * static_cast<size_t>(out.height));
    return out;
}

double RowMad(const LumaImage& a, int32_t ya, const LumaImage& b, int32_t yb) noexcept {
    const uint8_t* pa = a.RowPtr(ya);
    const uint8_t* pb = b.RowPtr(yb);
    double sum = 0.0;
    for (int32_t x = 0; x < a.width; ++x) {
        sum += std::abs(static_cast<int32_t>(pa[x]) - static_cast<int32_t>(pb[x]));
    }
    return a.width > 0 ? sum / static_cast<double>(a.width) : 0.0;
}

double ImageMad(const LumaImage& a, const LumaImage& b) noexcept {
    const int32_t h = std::min(a.height, b.height);
    if (h <= 0 || a.width <= 0) return 0.0;
    double sum = 0.0;
    for (int32_t y = 0; y < h; ++y) {
        sum += RowMad(a, y, b, y);
    }
    return sum / static_cast<double>(h);
}

// Compute zero-mean normalized cross-correlation (NCC) between two equally sized rectangular regions.
// Also outputs mean absolute difference for tie-breaking / flat-area safety.
float ComputeRegionNcc(
    const LumaImage& a, int32_t ay0,
    const LumaImage& b, int32_t by0,
    int32_t rows,
    double& out_mad) noexcept {
    if (rows <= 0 || a.width <= 0 || a.width != b.width) {
        out_mad = 255.0;
        return -1.0f;
    }

    const int32_t w = a.width;
    const int64_t n = static_cast<int64_t>(w) * static_cast<int64_t>(rows);
    double sum_a = 0.0;
    double sum_b = 0.0;
    double sum_aa = 0.0;
    double sum_bb = 0.0;
    double sum_ab = 0.0;
    double sum_abs = 0.0;

    for (int32_t r = 0; r < rows; ++r) {
        const uint8_t* pa = a.RowPtr(ay0 + r);
        const uint8_t* pb = b.RowPtr(by0 + r);
        for (int32_t x = 0; x < w; ++x) {
            const double va = static_cast<double>(pa[x]);
            const double vb = static_cast<double>(pb[x]);
            sum_a += va;
            sum_b += vb;
            sum_aa += va * va;
            sum_bb += vb * vb;
            sum_ab += va * vb;
            sum_abs += std::fabs(va - vb);
        }
    }

    const double dn = static_cast<double>(n);
    out_mad = sum_abs / dn;

    const double mean_a = sum_a / dn;
    const double mean_b = sum_b / dn;
    const double var_a = sum_aa - dn * mean_a * mean_a;
    const double var_b = sum_bb - dn * mean_b * mean_b;
    const double denom = std::sqrt(std::max(0.0, var_a) * std::max(0.0, var_b));
    if (denom < 1e-3 * dn) {
        // Near-constant region: fall back to MAD similarity so solid patches don't produce NaN/false 1.0.
        if (out_mad < 1.5) return 0.999f;
        return 0.0f;
    }
    const double cov = sum_ab - dn * mean_a * mean_b;
    return static_cast<float>(std::clamp(cov / denom, -1.0, 1.0));
}

double ComputeStripVariance(const LumaImage& img, int32_t y0, int32_t rows) noexcept {
    if (rows <= 0 || img.width <= 0) return 0.0;
    const double dn = static_cast<double>(rows) * static_cast<double>(img.width);
    double sum = 0.0;
    double sum_sq = 0.0;
    for (int32_t r = 0; r < rows; ++r) {
        const uint8_t* p = img.RowPtr(y0 + r);
        for (int32_t x = 0; x < img.width; ++x) {
            const double v = static_cast<double>(p[x]);
            sum += v;
            sum_sq += v * v;
        }
    }
    const double mean = sum / dn;
    return std::max(0.0, sum_sq / dn - mean * mean);
}

int32_t FindHighestVarianceStrip(const LumaImage& img, int32_t search_y0, int32_t search_y1, int32_t strip_h) noexcept {
    search_y0 = std::clamp(search_y0, 0, std::max(0, img.height - strip_h));
    search_y1 = std::clamp(search_y1, search_y0, std::max(0, img.height - strip_h));
    int32_t best_y = search_y0;
    double best_var = -1.0;
    const int32_t step = std::max(1, strip_h / 4);
    for (int32_t y = search_y0; y <= search_y1; y += step) {
        const double v = ComputeStripVariance(img, y, strip_h);
        if (v > best_var) {
            best_var = v;
            best_y = y;
        }
    }
    return best_y;
}

void AppendImageRows(BgraImage& dst, const BgraImage& src, int32_t src_y0, int32_t row_count) {
    if (row_count <= 0 || src.empty()) return;
    src_y0 = std::clamp(src_y0, 0, src.height);
    row_count = std::min(row_count, src.height - src_y0);
    if (row_count <= 0) return;

    const int32_t old_h = dst.height;
    const int32_t w = src.width;
    if (dst.empty()) {
        dst.Allocate(w, row_count);
    } else {
        const size_t new_bytes = static_cast<size_t>(dst.stride) * static_cast<size_t>(old_h + row_count);
        dst.pixels.resize(new_bytes);
        dst.height = old_h + row_count;
    }

    const size_t copy_bytes = static_cast<size_t>(w) * 4;
    for (int32_t r = 0; r < row_count; ++r) {
        std::memcpy(dst.RowPtr(old_h + r), src.ConstRowPtr(src_y0 + r), copy_bytes);
    }
}

void CropImageHeight(BgraImage& img, int32_t new_h) {
    if (img.empty()) return;
    new_h = std::clamp(new_h, 0, img.height);
    if (new_h == img.height) return;
    if (new_h == 0) {
        img.ClearAll();
        return;
    }
    img.height = new_h;
    img.pixels.resize(static_cast<size_t>(img.stride) * static_cast<size_t>(new_h));
}

struct ShiftMatch {
    int32_t delta_y = 0;
    float confidence = -1.0f;
    double overlap_mad = 255.0;
};

// Matches two equal-height body frames using strip-based NCC (coarse-to-fine)
// followed by full-overlap NCC verification.
// Returns positive delta_y when scrolling DOWN, negative when scrolling UP.
ShiftMatch MatchBodyShift(const LumaImage& prev_body, const LumaImage& cur_body) {
    ShiftMatch best{};
    const int32_t bh = prev_body.height;
    if (bh < 24 || prev_body.height != cur_body.height || prev_body.width != cur_body.width) {
        return best;
    }

    const int32_t strip_h = std::clamp(bh / 5, 16, 48);
    const int32_t min_overlap = std::max(strip_h, bh / 8);
    const int32_t max_shift = std::max(1, bh - min_overlap);
    // Use step=1 so crisp 1px UI lines and high-frequency textures are never skipped by aliasing.
    const int32_t coarse_step = 1;

    // 1) Downward search (delta_y > 0): upper strip of cur_body matches lower down in prev_body.
    const int32_t top_search_end = std::max(0, bh / 3 - strip_h);
    const int32_t cur_top_y = FindHighestVarianceStrip(cur_body, 0, top_search_end, strip_h);

    struct Candidate {
        int32_t dy = 0;
        float strip_ncc = -1.0f;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(16);

    auto push_candidate = [&](int32_t dy, float ncc) {
        for (auto& c : candidates) {
            if (std::abs(c.dy - dy) <= coarse_step * 2) {
                if (ncc > c.strip_ncc) {
                    c.dy = dy;
                    c.strip_ncc = ncc;
                }
                return;
            }
        }
        candidates.push_back(Candidate{dy, ncc});
    };

    double dummy_mad = 0.0;
    for (int32_t dy = 1; dy <= max_shift; dy += coarse_step) {
        const int32_t prev_y = cur_top_y + dy;
        if (prev_y + strip_h > bh) break;
        const float ncc = ComputeRegionNcc(cur_body, cur_top_y, prev_body, prev_y, strip_h, dummy_mad);
        if (ncc > 0.45f) {
            push_candidate(dy, ncc);
        }
    }

    // 2) Upward search (delta_y < 0): lower strip of cur_body matches higher up in prev_body.
    const int32_t bot_search_start = std::max(0, bh - bh / 3);
    const int32_t cur_bot_y = FindHighestVarianceStrip(cur_body, bot_search_start, bh - strip_h, strip_h);

    for (int32_t dy = -1; dy >= -max_shift; dy -= coarse_step) {
        const int32_t prev_y = cur_bot_y + dy;
        if (prev_y < 0) break;
        const float ncc = ComputeRegionNcc(cur_body, cur_bot_y, prev_body, prev_y, strip_h, dummy_mad);
        if (ncc > 0.45f) {
            push_candidate(dy, ncc);
        }
    }

    // Keep top-K strip candidates and refine at 1px precision using full-overlap NCC.
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return a.strip_ncc > b.strip_ncc;
    });
    if (candidates.size() > 8) {
        candidates.resize(8);
    }

    for (const auto& cand : candidates) {
        const int32_t r_min = std::max(-max_shift, cand.dy - coarse_step - 1);
        const int32_t r_max = std::min(max_shift, cand.dy + coarse_step + 1);
        for (int32_t dy = r_min; dy <= r_max; ++dy) {
            if (dy == 0) continue;
            const int32_t overlap = bh - std::abs(dy);
            if (overlap < min_overlap) continue;

            double mad = 255.0;
            float full_ncc = -1.0f;
            if (dy > 0) {
                full_ncc = ComputeRegionNcc(cur_body, 0, prev_body, dy, overlap, mad);
            } else {
                full_ncc = ComputeRegionNcc(cur_body, -dy, prev_body, 0, overlap, mad);
            }

            const bool better =
                (full_ncc > best.confidence + 0.002f) ||
                (std::fabs(full_ncc - best.confidence) <= 0.002f && mad < best.overlap_mad - 0.1) ||
                (std::fabs(full_ncc - best.confidence) <= 0.002f && std::fabs(mad - best.overlap_mad) <= 0.1 &&
                 std::abs(dy) < std::abs(best.delta_y));
            if (better) {
                best.delta_y = dy;
                best.confidence = full_ncc;
                best.overlap_mad = mad;
            }
        }
    }

    // Guard against weak / spurious matches that exceed the shift range.
    if (best.overlap_mad > 35.0 && best.confidence < 0.85f) {
        best.confidence = std::min(best.confidence, 0.5f);
    }
    return best;
}

// Fallback search matching cur_body against the full stitched body to handle large upward jumps.
bool MatchAgainstFullBody(
    const LumaImage& full_body,
    const LumaImage& cur_body,
    int32_t& out_top_in_body,
    float& out_confidence) {
    const int32_t bh = cur_body.height;
    if (full_body.height <= bh || bh < 24) return false;
    const int32_t strip_h = std::clamp(bh / 4, 16, 64);
    const int32_t cur_strip_y = FindHighestVarianceStrip(cur_body, 0, bh - strip_h, strip_h);
    const int32_t max_top = full_body.height - bh;

    int32_t best_top = -1;
    float best_ncc = -1.0f;
    double best_mad = 255.0;
    double dummy_mad = 0.0;

    for (int32_t top = 0; top <= max_top; ++top) {
        const float ncc = ComputeRegionNcc(cur_body, cur_strip_y, full_body, top + cur_strip_y, strip_h, dummy_mad);
        if (ncc > best_ncc) {
            best_ncc = ncc;
            best_top = top;
        }
    }
    if (best_top < 0 || best_ncc < 0.6f) return false;

    const int32_t r_min = std::max(0, best_top - 3);
    const int32_t r_max = std::min(max_top, best_top + 3);
    best_ncc = -1.0f;
    for (int32_t top = r_min; top <= r_max; ++top) {
        double mad = 255.0;
        const float ncc = ComputeRegionNcc(cur_body, 0, full_body, top, bh, mad);
        if (ncc > best_ncc || (std::fabs(ncc - best_ncc) < 0.002f && mad < best_mad)) {
            best_ncc = ncc;
            best_mad = mad;
            best_top = top;
        }
    }

    if (best_ncc >= 0.75f && best_mad < 18.0) {
        out_top_in_body = best_top;
        out_confidence = best_ncc;
        return true;
    }
    return false;
}

BgraImage DownscaleArea(const BgraImage& src, int32_t dst_w, int32_t dst_h) {
    BgraImage out;
    if (src.empty() || dst_w <= 0 || dst_h <= 0) return out;
    out.Allocate(dst_w, dst_h);

    const double sx = static_cast<double>(src.width) / static_cast<double>(dst_w);
    const double sy = static_cast<double>(src.height) / static_cast<double>(dst_h);

    for (int32_t y = 0; y < dst_h; ++y) {
        const int32_t y0 = std::clamp(static_cast<int32_t>(std::floor(y * sy)), 0, src.height - 1);
        const int32_t y1 = std::clamp(static_cast<int32_t>(std::ceil((y + 1) * sy)), y0 + 1, src.height);
        uint8_t* dst_row = out.RowPtr(y);
        for (int32_t x = 0; x < dst_w; ++x) {
            const int32_t x0 = std::clamp(static_cast<int32_t>(std::floor(x * sx)), 0, src.width - 1);
            const int32_t x1 = std::clamp(static_cast<int32_t>(std::ceil((x + 1) * sx)), x0 + 1, src.width);

            uint64_t sb = 0, sg = 0, sr = 0, sa = 0;
            uint64_t count = 0;
            for (int32_t py = y0; py < y1; ++py) {
                const uint8_t* srow = src.ConstRowPtr(py);
                for (int32_t px = x0; px < x1; ++px) {
                    sb += srow[px * 4 + 0];
                    sg += srow[px * 4 + 1];
                    sr += srow[px * 4 + 2];
                    sa += srow[px * 4 + 3];
                    ++count;
                }
            }
            if (count > 0) {
                dst_row[x * 4 + 0] = static_cast<uint8_t>((sb + count / 2) / count);
                dst_row[x * 4 + 1] = static_cast<uint8_t>((sg + count / 2) / count);
                dst_row[x * 4 + 2] = static_cast<uint8_t>((sr + count / 2) / count);
                dst_row[x * 4 + 3] = static_cast<uint8_t>((sa + count / 2) / count);
            }
        }
    }
    return out;
}

} // namespace

struct ScrollStitcher::Impl {
    ScrollStitchOptions options;
    int32_t width = 0;
    int32_t frame_height = 0;
    int32_t x0 = 0;
    int32_t x1 = 0;
    int32_t x_step = 1;

    bool has_first = false;
    bool bands_detected = false;
    int32_t header_h = 0;
    int32_t footer_h = 0;

    BgraImage first_frame;
    BgraImage prev_frame;
    LumaImage prev_luma;

    BgraImage header_img;
    BgraImage body_img;
    BgraImage footer_img;

    int32_t viewport_top_in_body = 0;
    size_t frame_count = 0;

    void ComputeSamplingRange(int32_t w) {
        const int32_t margin = std::max(0, options.strip_width_margin_px);
        if (w > margin * 2 + 32) {
            x0 = margin;
            x1 = w - margin;
        } else {
            x0 = 0;
            x1 = w;
        }
        const int32_t active_w = x1 - x0;
        x_step = (active_w > 480) ? 2 : 1;
    }

    int32_t DetectStaticTop(const LumaImage& a, const LumaImage& b) const noexcept {
        const int32_t max_h = a.height / 3;
        int32_t h = 0;
        while (h < max_h && RowMad(a, h, b, h) <= 2.5) {
            ++h;
        }
        return std::max(h, std::clamp(options.ignore_top_px, 0, max_h));
    }

    int32_t DetectStaticBottom(const LumaImage& a, const LumaImage& b) const noexcept {
        const int32_t max_f = a.height / 3;
        int32_t f = 0;
        while (f < max_f && RowMad(a, a.height - 1 - f, b, b.height - 1 - f) <= 2.5) {
            ++f;
        }
        return std::max(f, std::clamp(options.ignore_bottom_px, 0, max_f));
    }

    int32_t CurrentTotalHeight() const noexcept {
        if (!has_first) return 0;
        if (!bands_detected) return frame_height;
        return header_img.height + body_img.height + footer_img.height;
    }
};

ScrollStitcher::ScrollStitcher() : impl_(std::make_unique<Impl>()) {}

ScrollStitcher::~ScrollStitcher() = default;

void ScrollStitcher::Reset(const ScrollStitchOptions& options) {
    impl_->options = options;
    impl_->width = 0;
    impl_->frame_height = 0;
    impl_->has_first = false;
    impl_->bands_detected = false;
    impl_->header_h = 0;
    impl_->footer_h = 0;
    impl_->first_frame.ClearAll();
    impl_->prev_frame.ClearAll();
    impl_->prev_luma = {};
    impl_->header_img.ClearAll();
    impl_->body_img.ClearAll();
    impl_->footer_img.ClearAll();
    impl_->viewport_top_in_body = 0;
    impl_->frame_count = 0;
}

ScrollFrameResult ScrollStitcher::AddFrame(const BgraImage& frame) {
    ScrollFrameResult res{};
    if (frame.empty()) return res;

    if (!impl_->has_first) {
        impl_->width = frame.width;
        impl_->frame_height = frame.height;
        impl_->ComputeSamplingRange(frame.width);
        impl_->first_frame = frame.Clone();
        impl_->prev_frame = frame.Clone();
        impl_->prev_luma = ExtractLuma(frame, impl_->x0, impl_->x1, impl_->x_step);
        impl_->has_first = true;
        impl_->bands_detected = false;
        impl_->frame_count = 1;

        res.accepted = true;
        res.is_rollback = false;
        res.delta_y = 0;
        res.confidence = 1.0f;
        res.total_height = frame.height;
        return res;
    }

    if (frame.width != impl_->width || frame.height != impl_->frame_height) {
        res.total_height = impl_->CurrentTotalHeight();
        return res;
    }

    const LumaImage cur_luma = ExtractLuma(frame, impl_->x0, impl_->x1, impl_->x_step);
    const double full_mad = ImageMad(impl_->prev_luma, cur_luma);
    if (full_mad < 1.0) {
        // Frame is effectively identical to previous frame (no scroll occurred).
        res.accepted = false;
        res.delta_y = 0;
        res.confidence = 1.0f;
        res.total_height = impl_->CurrentTotalHeight();
        return res;
    }

    // Detect static sticky header/footer bands on the first moving frame transition.
    if (!impl_->bands_detected) {
        int32_t top_h = impl_->DetectStaticTop(impl_->prev_luma, cur_luma);
        int32_t bot_f = impl_->DetectStaticBottom(impl_->prev_luma, cur_luma);

        // Keep at least 1/3 of the viewport height for scrolling body content.
        const int32_t max_combined = impl_->frame_height - std::max(32, impl_->frame_height / 3);
        if (top_h + bot_f > max_combined) {
            const int32_t overflow = (top_h + bot_f) - max_combined;
            top_h = std::max(0, top_h - overflow / 2);
            bot_f = std::max(0, max_combined - top_h);
        }

        impl_->header_h = top_h;
        impl_->footer_h = bot_f;
        const int32_t body_y0 = top_h;
        const int32_t body_y1 = impl_->frame_height - bot_f;

        if (top_h > 0) {
            impl_->header_img = impl_->first_frame.Crop(RectI{0, 0, impl_->width, top_h});
        }
        impl_->body_img = impl_->first_frame.Crop(RectI{0, body_y0, impl_->width, body_y1});
        if (bot_f > 0) {
            impl_->footer_img = impl_->first_frame.Crop(RectI{0, body_y1, impl_->width, impl_->frame_height});
        }
        impl_->viewport_top_in_body = 0;
        impl_->bands_detected = true;
    } else {
        // Refine header/footer downward if a previously static gap row starts moving on later frames.
        const int32_t cur_static_top = impl_->DetectStaticTop(impl_->prev_luma, cur_luma);
        const int32_t min_top = std::max(0, impl_->options.ignore_top_px);
        if (cur_static_top < impl_->header_h && cur_static_top >= min_top) {
            const int32_t promote = impl_->header_h - cur_static_top;
            BgraImage new_body;
            AppendImageRows(new_body, impl_->header_img, cur_static_top, promote);
            AppendImageRows(new_body, impl_->body_img, 0, impl_->body_img.height);
            impl_->body_img = std::move(new_body);
            CropImageHeight(impl_->header_img, cur_static_top);
            impl_->header_h = cur_static_top;
            impl_->viewport_top_in_body += promote;
        }
    }

    const int32_t body_y0 = impl_->header_h;
    const int32_t body_y1 = impl_->frame_height - impl_->footer_h;
    const int32_t body_h = body_y1 - body_y0;

    const LumaImage prev_body = CropLumaRows(impl_->prev_luma, body_y0, body_y1);
    const LumaImage cur_body = CropLumaRows(cur_luma, body_y0, body_y1);

    const ShiftMatch match = MatchBodyShift(prev_body, cur_body);
    if (match.confidence >= impl_->options.min_confidence && match.delta_y != 0) {
        if (match.delta_y > 0) {
            // Content scrolled DOWN: append new bottom strip of cur_body.
            const int32_t max_body_h = std::max(
                body_h,
                impl_->options.max_total_height - impl_->header_h - impl_->footer_h);
            const int32_t room = std::max(0, max_body_h - impl_->body_img.height);
            const int32_t append_rows = std::min(match.delta_y, room);
            if (append_rows > 0) {
                AppendImageRows(impl_->body_img, frame, body_y1 - append_rows, append_rows);
                impl_->viewport_top_in_body += append_rows;
            }
            if (impl_->footer_h > 0) {
                impl_->footer_img = frame.Crop(RectI{0, body_y1, impl_->width, impl_->frame_height});
            }
            impl_->prev_frame = frame.Clone();
            impl_->prev_luma = cur_luma;
            ++impl_->frame_count;

            res.accepted = true;
            res.is_rollback = false;
            res.delta_y = append_rows;
            res.confidence = match.confidence;
            res.total_height = impl_->CurrentTotalHeight();
            return res;
        }

        // Content scrolled UP (match.delta_y < 0): rollback auto-crop!
        const int32_t new_top = std::max(0, impl_->viewport_top_in_body + match.delta_y);
        if (impl_->options.enable_rollback_crop) {
            const int32_t target_h = std::max(body_h, new_top + body_h);
            if (target_h < impl_->body_img.height) {
                CropImageHeight(impl_->body_img, target_h);
            }
        }
        impl_->viewport_top_in_body = new_top;
        if (impl_->footer_h > 0) {
            impl_->footer_img = frame.Crop(RectI{0, body_y1, impl_->width, impl_->frame_height});
        }
        impl_->prev_frame = frame.Clone();
        impl_->prev_luma = cur_luma;
        ++impl_->frame_count;

        res.accepted = true;
        res.is_rollback = true;
        res.delta_y = match.delta_y;
        res.confidence = match.confidence;
        res.total_height = impl_->CurrentTotalHeight();
        return res;
    }

    // Fallback: user may have jumped far upward past single-frame overlap.
    if (impl_->options.enable_rollback_crop && impl_->body_img.height > body_h) {
        const LumaImage full_body_luma = ExtractLuma(impl_->body_img, impl_->x0, impl_->x1, impl_->x_step);
        int32_t matched_top = 0;
        float matched_conf = 0.0f;
        if (MatchAgainstFullBody(full_body_luma, cur_body, matched_top, matched_conf)) {
            const int32_t delta = matched_top - impl_->viewport_top_in_body;
            if (delta < 0) {
                const int32_t target_h = std::max(body_h, matched_top + body_h);
                CropImageHeight(impl_->body_img, target_h);
                impl_->viewport_top_in_body = matched_top;
                impl_->prev_frame = frame.Clone();
                impl_->prev_luma = cur_luma;
                ++impl_->frame_count;

                res.accepted = true;
                res.is_rollback = true;
                res.delta_y = delta;
                res.confidence = matched_conf;
                res.total_height = impl_->CurrentTotalHeight();
                return res;
            }
        }
    }

    res.accepted = false;
    res.delta_y = match.delta_y;
    res.confidence = match.confidence;
    res.total_height = impl_->CurrentTotalHeight();
    return res;
}

bool ScrollStitcher::GetStitchedImage(BgraImage& out_img) const {
    if (!impl_->has_first) {
        out_img.ClearAll();
        return false;
    }
    if (!impl_->bands_detected) {
        out_img = impl_->first_frame.Clone();
        return true;
    }

    out_img.ClearAll();
    if (!impl_->header_img.empty()) {
        AppendImageRows(out_img, impl_->header_img, 0, impl_->header_img.height);
    }
    if (!impl_->body_img.empty()) {
        AppendImageRows(out_img, impl_->body_img, 0, impl_->body_img.height);
    }
    if (!impl_->footer_img.empty()) {
        AppendImageRows(out_img, impl_->footer_img, 0, impl_->footer_img.height);
    }
    return !out_img.empty();
}

bool ScrollStitcher::GetPreviewThumbnail(int32_t max_width, int32_t max_height, BgraImage& out_thumb) const {
    if (!impl_->has_first || max_width <= 0 || max_height <= 0) {
        out_thumb.ClearAll();
        return false;
    }

    BgraImage full;
    if (!GetStitchedImage(full) || full.empty()) {
        out_thumb.ClearAll();
        return false;
    }

    const double sx = static_cast<double>(max_width) / static_cast<double>(full.width);
    const double sy = static_cast<double>(max_height) / static_cast<double>(full.height);
    const double scale = std::min({1.0, sx, sy});
    const int32_t tw = std::max(1, static_cast<int32_t>(std::lround(full.width * scale)));
    const int32_t th = std::max(1, static_cast<int32_t>(std::lround(full.height * scale)));
    out_thumb = DownscaleArea(full, tw, th);
    return !out_thumb.empty();
}

int32_t ScrollStitcher::TotalWidth() const {
    return impl_->width;
}

int32_t ScrollStitcher::TotalHeight() const {
    return impl_->CurrentTotalHeight();
}

size_t ScrollStitcher::FrameCount() const {
    return impl_->frame_count;
}

} // namespace snappin
