#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "snappin/scroll_api.h"

using snappin::BgraImage;
using snappin::ScrollFrameResult;
using snappin::ScrollStitcher;
using snappin::ScrollStitchOptions;

namespace {

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            return false;                                                          \
        }                                                                          \
    } while (0)

uint32_t Hash32(uint32_t x) noexcept {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

// Builds a synthetic document canvas with unique non-repeating body rows.
BgraImage MakeSyntheticBody(int32_t w, int32_t body_h) {
    BgraImage img;
    img.Allocate(w, body_h);
    for (int32_t y = 0; y < body_h; ++y) {
        uint8_t* row = img.RowPtr(y);
        const bool is_text_line = ((y % 28) >= 6 && (y % 28) <= 18);
        const uint32_t row_seed = Hash32(static_cast<uint32_t>(y) * 9781u + 12345u);
        const int32_t bar_len = 90 + static_cast<int32_t>(row_seed % static_cast<uint32_t>(w - 140));
        for (int32_t x = 0; x < w; ++x) {
            uint8_t b = 248, g = 249, r = 250;
            // Subtle unique background wave per row.
            const uint32_t h = Hash32(static_cast<uint32_t>(y * 131 + x * 17));
            b = static_cast<uint8_t>(220 + (h & 31));
            g = static_cast<uint8_t>(215 + ((h >> 5) & 31));
            r = static_cast<uint8_t>(210 + ((h >> 10) & 31));

            // Unique simulated text / card blocks.
            if (is_text_line && x >= 24 && x < 24 + bar_len && ((x + static_cast<int32_t>(row_seed)) % 13) > 2) {
                r = static_cast<uint8_t>(20 + ((row_seed >> 0) & 127));
                g = static_cast<uint8_t>(20 + ((row_seed >> 7) & 127));
                b = static_cast<uint8_t>(20 + ((row_seed >> 14) & 127));
            }
            // Unique color badge on left gutter for each band.
            if (x >= 6 && x < 18 && (y % 28) >= 4 && (y % 28) <= 22) {
                r = static_cast<uint8_t>((y * 7 + 40) & 255);
                g = static_cast<uint8_t>((y * 13 + 90) & 255);
                b = static_cast<uint8_t>((y * 19 + 150) & 255);
            }
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }
    return img;
}

BgraImage ComposeViewportFrame(
    const BgraImage& body,
    int32_t header_h,
    int32_t footer_h,
    int32_t vp_body_h,
    int32_t body_offset_y) {
    const int32_t w = body.width;
    const int32_t total_h = header_h + vp_body_h + footer_h;
    BgraImage frame;
    frame.Allocate(w, total_h);

    // Fixed sticky header.
    for (int32_t y = 0; y < header_h; ++y) {
        uint8_t* row = frame.RowPtr(y);
        for (int32_t x = 0; x < w; ++x) {
            row[x * 4 + 0] = 55;
            row[x * 4 + 1] = 41;
            row[x * 4 + 2] = 30;
            row[x * 4 + 3] = 255;
            if (y >= 16 && y <= 30 && x >= 20 && x <= 180) {
                row[x * 4 + 0] = 248;
                row[x * 4 + 1] = 248;
                row[x * 4 + 2] = 248;
            }
        }
    }

    // Scrolling body slice.
    const size_t copy_bytes = static_cast<size_t>(w) * 4;
    for (int32_t y = 0; y < vp_body_h; ++y) {
        std::memcpy(frame.RowPtr(header_h + y), body.ConstRowPtr(body_offset_y + y), copy_bytes);
    }

    // Fixed sticky footer.
    for (int32_t y = 0; y < footer_h; ++y) {
        uint8_t* row = frame.RowPtr(header_h + vp_body_h + y);
        for (int32_t x = 0; x < w; ++x) {
            row[x * 4 + 0] = 68;
            row[x * 4 + 1] = 50;
            row[x * 4 + 2] = 40;
            row[x * 4 + 3] = 255;
            if (y >= 12 && y <= 24 && x >= w - 120 && x <= w - 20) {
                row[x * 4 + 0] = 200;
                row[x * 4 + 1] = 210;
                row[x * 4 + 2] = 240;
            }
        }
    }

    return frame;
}

double ComputeBodyMse(
    const BgraImage& stitched,
    const BgraImage& ground_truth_body,
    int32_t header_h,
    int32_t footer_h,
    int32_t expected_body_h) {
    const int32_t cmp_h = std::min({expected_body_h, stitched.height - header_h - footer_h, ground_truth_body.height});
    if (cmp_h <= 0) return 1e9;
    const int32_t w = std::min(stitched.width, ground_truth_body.width);
    double sum_sq = 0.0;
    uint64_t count = 0;
    for (int32_t y = 0; y < cmp_h; ++y) {
        const uint8_t* a = stitched.ConstRowPtr(header_h + y);
        const uint8_t* b = ground_truth_body.ConstRowPtr(y);
        for (int32_t x = 0; x < w; ++x) {
            for (int c = 0; c < 3; ++c) {
                const double d = static_cast<double>(a[x * 4 + c]) - static_cast<double>(b[x * 4 + c]);
                sum_sq += d * d;
                ++count;
            }
        }
    }
    return count > 0 ? sum_sq / static_cast<double>(count) : 1e9;
}

bool TestScrollStitcherWithRollback() {
    constexpr int32_t kWidth = 400;
    constexpr int32_t kHeaderH = 48;
    constexpr int32_t kFooterH = 40;
    constexpr int32_t kVpBodyH = 312;
    constexpr int32_t kFullBodyH = 1200;

    const BgraImage body = MakeSyntheticBody(kWidth, kFullBodyH);

    ScrollStitchOptions opts;
    opts.ignore_top_px = 0;    // Auto-detect sticky header!
    opts.ignore_bottom_px = 0; // Auto-detect sticky footer!
    opts.strip_width_margin_px = 16;
    opts.min_confidence = 0.72f;
    opts.enable_rollback_crop = true;

    ScrollStitcher stitcher;
    stitcher.Reset(opts);

    // 5 overlapping downward frames.
    const std::vector<int32_t> down_offsets{0, 140, 280, 420, 560};
    for (size_t i = 0; i < down_offsets.size(); ++i) {
        BgraImage frame = ComposeViewportFrame(body, kHeaderH, kFooterH, kVpBodyH, down_offsets[i]);
        const ScrollFrameResult r = stitcher.AddFrame(frame);
        CHECK(r.accepted, "Downward scroll frame should be accepted");
        CHECK(!r.is_rollback, "Downward scroll frame must not be marked rollback");
        if (i > 0) {
            const int32_t expected_dy = down_offsets[i] - down_offsets[i - 1];
            CHECK(std::abs(r.delta_y - expected_dy) <= 1, "Downward delta_y mismatch");
        }
    }

    const int32_t expected_down_body_h = down_offsets.back() + kVpBodyH; // 872
    const int32_t expected_down_total_h = kHeaderH + expected_down_body_h + kFooterH; // 960
    BgraImage stitched_down;
    CHECK(stitcher.GetStitchedImage(stitched_down), "GetStitchedImage failed after downward scroll");
    CHECK(std::abs(stitched_down.height - expected_down_total_h) <= 2, "Downward stitched height error > 2px");
    const double down_mse = ComputeBodyMse(stitched_down, body, kHeaderH, kFooterH, expected_down_body_h);
    CHECK(down_mse < 5.0, "Downward body MSE must be < 5.0");

    // 1 scroll-up rollback frame (scrolling back up from 560 to 380 -> dy = -180).
    constexpr int32_t kRollbackOffset = 380;
    BgraImage rollback_frame = ComposeViewportFrame(body, kHeaderH, kFooterH, kVpBodyH, kRollbackOffset);
    const ScrollFrameResult rr = stitcher.AddFrame(rollback_frame);
    CHECK(rr.accepted, "Rollback frame should be accepted");
    CHECK(rr.is_rollback, "Scroll-up frame must be flagged as rollback");
    CHECK(std::abs(rr.delta_y - (kRollbackOffset - down_offsets.back())) <= 1, "Rollback delta_y mismatch");

    const int32_t expected_rb_body_h = kRollbackOffset + kVpBodyH; // 692
    const int32_t expected_rb_total_h = kHeaderH + expected_rb_body_h + kFooterH; // 780
    BgraImage stitched_rb;
    CHECK(stitcher.GetStitchedImage(stitched_rb), "GetStitchedImage failed after rollback");
    CHECK(std::abs(stitched_rb.height - expected_rb_total_h) <= 2, "Rollback stitched height error > 2px");
    const double rb_mse = ComputeBodyMse(stitched_rb, body, kHeaderH, kFooterH, expected_rb_body_h);
    CHECK(rb_mse < 5.0, "Rollback body MSE must be < 5.0");

    // Verify preview thumbnail generation.
    BgraImage thumb;
    CHECK(stitcher.GetPreviewThumbnail(160, 200, thumb), "GetPreviewThumbnail failed");
    CHECK(thumb.width > 0 && thumb.width <= 160 && thumb.height > 0 && thumb.height <= 200,
          "Preview thumbnail dimensions out of bounds");

    std::printf("SCROLL OK: down_h=%d (exp %d, mse=%.4f), rollback_h=%d (exp %d, mse=%.4f), thumb=%dx%d\n",
                stitched_down.height, expected_down_total_h, down_mse,
                stitched_rb.height, expected_rb_total_h, rb_mse,
                thumb.width, thumb.height);
    return true;
}

} // namespace

int main() {
    if (!TestScrollStitcherWithRollback()) return 1;
    std::printf("PASS\n");
    return 0;
}
