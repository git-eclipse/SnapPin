#include "snappin/ocr_api.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <string>
#include <vector>

namespace snappin {
namespace {

struct BinaryImage {
    int32_t width = 0;
    int32_t height = 0;
    std::vector<uint8_t> data; // 1 = dark/black module, 0 = light/white module

    uint8_t at(int32_t x, int32_t y) const noexcept {
        if (x < 0 || y < 0 || x >= width || y >= height) {
            return 0;
        }
        return data[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)];
    }
};

struct FinderPattern {
    float x = 0.0f;
    float y = 0.0f;
    float module_size = 0.0f;
    int32_t count = 1;
};

struct Homography {
    double m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};

    PointF Transform(double x, double y) const noexcept {
        const double denom = m[6] * x + m[7] * y + m[8];
        if (std::abs(denom) < 1e-12) {
            return {0.0f, 0.0f};
        }
        return {
            static_cast<float>((m[0] * x + m[1] * y + m[2]) / denom),
            static_cast<float>((m[3] * x + m[4] * y + m[5]) / denom)
        };
    }
};

// Solves A * x = b using Gaussian elimination with partial pivoting (n <= 8).
bool SolveLinearSystem(double A[8][8], double b[8], double x[8], int n) noexcept {
    for (int col = 0; col < n; ++col) {
        int pivot = col;
        double max_val = std::abs(A[col][col]);
        for (int row = col + 1; row < n; ++row) {
            const double val = std::abs(A[row][col]);
            if (val > max_val) {
                max_val = val;
                pivot = row;
            }
        }
        if (max_val < 1e-12) {
            return false;
        }
        if (pivot != col) {
            for (int k = col; k < n; ++k) {
                std::swap(A[col][k], A[pivot][k]);
            }
            std::swap(b[col], b[pivot]);
        }
        const double diag = A[col][col];
        for (int row = col + 1; row < n; ++row) {
            const double factor = A[row][col] / diag;
            b[row] -= factor * b[col];
            for (int k = col; k < n; ++k) {
                A[row][k] -= factor * A[col][k];
            }
        }
    }
    for (int row = n - 1; row >= 0; --row) {
        double sum = b[row];
        for (int k = row + 1; k < n; ++k) {
            sum -= A[row][k] * x[k];
        }
        x[row] = sum / A[row][row];
    }
    return true;
}

bool ComputeHomography(const PointF src[4], const PointF dst[4], Homography& out) noexcept {
    double A[8][8] = {};
    double b[8] = {};
    for (int i = 0; i < 4; ++i) {
        const double sx = src[i].x;
        const double sy = src[i].y;
        const double dx = dst[i].x;
        const double dy = dst[i].y;

        A[2 * i][0] = sx;
        A[2 * i][1] = sy;
        A[2 * i][2] = 1.0;
        A[2 * i][6] = -dx * sx;
        A[2 * i][7] = -dx * sy;
        b[2 * i] = dx;

        A[2 * i + 1][3] = sx;
        A[2 * i + 1][4] = sy;
        A[2 * i + 1][5] = 1.0;
        A[2 * i + 1][6] = -dy * sx;
        A[2 * i + 1][7] = -dy * sy;
        b[2 * i + 1] = dy;
    }

    double sol[8] = {};
    if (!SolveLinearSystem(A, b, sol, 8)) {
        return false;
    }
    for (int i = 0; i < 8; ++i) {
        out.m[i] = sol[i];
    }
    out.m[8] = 1.0;
    return true;
}

std::vector<uint8_t> ToGrayscale(const BgraImage& img) {
    std::vector<uint8_t> gray(static_cast<size_t>(img.width) * static_cast<size_t>(img.height));
    for (int32_t y = 0; y < img.height; ++y) {
        const uint8_t* row = img.ConstRowPtr(y);
        uint8_t* dst = gray.data() + static_cast<size_t>(y) * static_cast<size_t>(img.width);
        for (int32_t x = 0; x < img.width; ++x) {
            const uint32_t b = row[x * 4 + 0];
            const uint32_t g = row[x * 4 + 1];
            const uint32_t r = row[x * 4 + 2];
            const uint32_t a = row[x * 4 + 3];
            // Composite premultiplied BGRA over white background.
            const uint32_t inv_a = 255U - a;
            const uint32_t rb = std::min<uint32_t>(255U, b + inv_a);
            const uint32_t rg = std::min<uint32_t>(255U, g + inv_a);
            const uint32_t rr = std::min<uint32_t>(255U, r + inv_a);
            dst[x] = static_cast<uint8_t>((rr * 77U + rg * 150U + rb * 29U) >> 8);
        }
    }
    return gray;
}

BinaryImage BinarizeOtsu(const std::vector<uint8_t>& gray, int32_t w, int32_t h) {
    BinaryImage out;
    out.width = w;
    out.height = h;
    out.data.assign(gray.size(), 0);

    std::array<uint64_t, 256> hist{};
    for (uint8_t v : gray) {
        ++hist[v];
    }

    const double total = static_cast<double>(gray.size());
    double sum_all = 0.0;
    for (int i = 0; i < 256; ++i) {
        sum_all += static_cast<double>(i) * static_cast<double>(hist[i]);
    }

    double sum_bg = 0.0;
    double weight_bg = 0.0;
    double max_var = -1.0;
    int threshold = 128;

    for (int t = 0; t < 256; ++t) {
        weight_bg += static_cast<double>(hist[t]);
        if (weight_bg == 0.0) continue;
        const double weight_fg = total - weight_bg;
        if (weight_fg == 0.0) break;

        sum_bg += static_cast<double>(t) * static_cast<double>(hist[t]);
        const double mean_bg = sum_bg / weight_bg;
        const double mean_fg = (sum_all - sum_bg) / weight_fg;
        const double diff = mean_bg - mean_fg;
        const double between = weight_bg * weight_fg * diff * diff;
        if (between > max_var) {
            max_var = between;
            threshold = t;
        }
    }

    // Reject completely uniform images early (no contrast).
    uint8_t min_v = 255;
    uint8_t max_v = 0;
    for (uint8_t v : gray) {
        min_v = std::min(min_v, v);
        max_v = std::max(max_v, v);
    }
    if (max_v - min_v < 20) {
        return out;
    }

    for (size_t i = 0; i < gray.size(); ++i) {
        out.data[i] = (gray[i] <= threshold) ? 1 : 0;
    }
    return out;
}

BinaryImage BinarizeAdaptive(const std::vector<uint8_t>& gray, int32_t w, int32_t h) {
    BinaryImage out;
    out.width = w;
    out.height = h;
    out.data.assign(gray.size(), 0);

    const int32_t iw = w + 1;
    std::vector<uint64_t> integral(static_cast<size_t>(iw) * static_cast<size_t>(h + 1), 0);
    for (int32_t y = 0; y < h; ++y) {
        uint64_t row_sum = 0;
        const uint8_t* g_row = gray.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        uint64_t* i_prev = integral.data() + static_cast<size_t>(y) * static_cast<size_t>(iw);
        uint64_t* i_curr = integral.data() + static_cast<size_t>(y + 1) * static_cast<size_t>(iw);
        for (int32_t x = 0; x < w; ++x) {
            row_sum += g_row[x];
            i_curr[x + 1] = i_prev[x + 1] + row_sum;
        }
    }

    const int32_t radius = std::clamp(std::min(w, h) / 16, 8, 48);
    for (int32_t y = 0; y < h; ++y) {
        const int32_t y0 = std::max(0, y - radius);
        const int32_t y1 = std::min(h, y + radius + 1);
        const uint8_t* g_row = gray.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        uint8_t* d_row = out.data.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int32_t x = 0; x < w; ++x) {
            const int32_t x0 = std::max(0, x - radius);
            const int32_t x1 = std::min(w, x + radius + 1);
            const uint64_t sum =
                integral[static_cast<size_t>(y1) * iw + x1] -
                integral[static_cast<size_t>(y0) * iw + x1] -
                integral[static_cast<size_t>(y1) * iw + x0] +
                integral[static_cast<size_t>(y0) * iw + x0];
            const uint64_t area = static_cast<uint64_t>(x1 - x0) * static_cast<uint64_t>(y1 - y0);
            const uint64_t mean = sum / area;
            d_row[x] = (static_cast<uint64_t>(g_row[x]) * 100ULL < mean * 88ULL) ? 1 : 0;
        }
    }
    return out;
}

bool CheckRatio11311(const int counts[5]) noexcept {
    int total = 0;
    for (int i = 0; i < 5; ++i) {
        if (counts[i] <= 0) {
            return false;
        }
        total += counts[i];
    }
    if (total < 7) {
        return false;
    }
    const float module_size = static_cast<float>(total) / 7.0f;
    const float max_var = module_size * 0.65f;
    return std::abs(module_size - counts[0]) < max_var &&
           std::abs(module_size - counts[1]) < max_var &&
           std::abs(3.0f * module_size - counts[2]) < 3.0f * max_var &&
           std::abs(module_size - counts[3]) < max_var &&
           std::abs(module_size - counts[4]) < max_var;
}

float CenterFromEnd(const int counts[5], int end) noexcept {
    return static_cast<float>(end - counts[4] - counts[3]) - static_cast<float>(counts[2]) * 0.5f;
}

float CrossCheckLine(
    const BinaryImage& bin,
    int cx,
    int cy,
    int dx,
    int dy,
    int max_count,
    int expected_total,
    bool& out_ok) noexcept {
    out_ok = false;
    int counts[5] = {};
    int i = 0;

    if (bin.at(cx, cy) != 1) {
        return -1.0f;
    }

    // Walk backward along (-dx, -dy)
    while (i <= max_count && bin.at(cx - i * dx, cy - i * dy) == 1) {
        ++counts[2];
        ++i;
    }
    if (i > max_count) return -1.0f;
    while (i <= max_count && bin.at(cx - i * dx, cy - i * dy) == 0) {
        ++counts[1];
        ++i;
    }
    if (i > max_count || counts[1] == 0) return -1.0f;
    while (i <= max_count && bin.at(cx - i * dx, cy - i * dy) == 1) {
        ++counts[0];
        ++i;
    }
    if (counts[0] == 0) return -1.0f;

    // Walk forward along (+dx, +dy)
    int j = 1;
    while (j <= max_count && bin.at(cx + j * dx, cy + j * dy) == 1) {
        ++counts[2];
        ++j;
    }
    if (j > max_count) return -1.0f;
    while (j <= max_count && bin.at(cx + j * dx, cy + j * dy) == 0) {
        ++counts[3];
        ++j;
    }
    if (j > max_count || counts[3] == 0) return -1.0f;
    while (j <= max_count && bin.at(cx + j * dx, cy + j * dy) == 1) {
        ++counts[4];
        ++j;
    }
    if (counts[4] == 0) return -1.0f;

    const int total = counts[0] + counts[1] + counts[2] + counts[3] + counts[4];
    if (5 * std::abs(total - expected_total) >= 2 * expected_total) {
        return -1.0f;
    }
    if (!CheckRatio11311(counts)) {
        return -1.0f;
    }
    out_ok = true;
    const int end_offset = j;
    const float center_offset = CenterFromEnd(counts, end_offset);
    return center_offset;
}

std::vector<FinderPattern> DetectFinderPatterns(const BinaryImage& bin) {
    std::vector<FinderPattern> patterns;
    const int32_t step = std::clamp(std::min(bin.width, bin.height) / 300, 1, 3);

    for (int32_t y = step; y < bin.height; y += step) {
        int counts[5] = {};
        int state = 0; // 0=B, 1=W, 2=B, 3=W, 4=B
        const uint8_t* row = bin.data.data() + static_cast<size_t>(y) * static_cast<size_t>(bin.width);

        for (int32_t x = 0; x < bin.width; ++x) {
            if (row[x] == 1) {
                if ((state & 1) == 1) {
                    ++state;
                }
                ++counts[state];
            } else {
                if ((state & 1) == 0) {
                    if (state == 4) {
                        if (CheckRatio11311(counts)) {
                            const int total = counts[0] + counts[1] + counts[2] + counts[3] + counts[4];
                            const float cx_f = CenterFromEnd(counts, x);
                            const int cx = std::clamp(static_cast<int>(std::lround(cx_f)), 0, bin.width - 1);

                            bool v_ok = false;
                            const float vy_off = CrossCheckLine(bin, cx, y, 0, 1, counts[2] * 2, total, v_ok);
                            if (v_ok) {
                                const int cy = std::clamp(static_cast<int>(std::lround(y + vy_off)), 0, bin.height - 1);
                                bool h_ok = false;
                                const float hx_off = CrossCheckLine(bin, cx, cy, 1, 0, counts[2] * 2, total, h_ok);
                                if (h_ok) {
                                    const int rcx = std::clamp(static_cast<int>(std::lround(cx + hx_off)), 0, bin.width - 1);
                                    bool d_ok = false;
                                    (void)CrossCheckLine(bin, rcx, cy, 1, 1, counts[2] * 2, total, d_ok);
                                    if (d_ok) {
                                        const float mod = static_cast<float>(total) / 7.0f;
                                        const float fx = static_cast<float>(cx) + hx_off;
                                        const float fy = static_cast<float>(y) + vy_off;
                                        bool merged = false;
                                        for (auto& p : patterns) {
                                            const float dist = std::hypot(p.x - fx, p.y - fy);
                                            const float mod_diff = std::abs(p.module_size - mod);
                                            if (dist < std::max(5.0f, p.module_size * 2.0f) &&
                                                mod_diff < std::max(1.0f, p.module_size * 0.5f)) {
                                                const float w_old = static_cast<float>(p.count);
                                                p.x = (p.x * w_old + fx) / (w_old + 1.0f);
                                                p.y = (p.y * w_old + fy) / (w_old + 1.0f);
                                                p.module_size = (p.module_size * w_old + mod) / (w_old + 1.0f);
                                                ++p.count;
                                                merged = true;
                                                break;
                                            }
                                        }
                                        if (!merged && patterns.size() < 64) {
                                            patterns.push_back({fx, fy, mod, 1});
                                        }
                                    }
                                }
                            }
                            counts[0] = counts[2];
                            counts[1] = counts[3];
                            counts[2] = counts[4];
                            counts[3] = 1;
                            counts[4] = 0;
                            state = 3;
                            continue;
                        } else {
                            counts[0] = counts[2];
                            counts[1] = counts[3];
                            counts[2] = counts[4];
                            counts[3] = 1;
                            counts[4] = 0;
                            state = 3;
                            continue;
                        }
                    } else {
                        ++state;
                        ++counts[state];
                    }
                } else {
                    ++counts[state];
                }
            }
        }
    }

    // Sort strongest detections first.
    std::sort(patterns.begin(), patterns.end(),
              [](const FinderPattern& a, const FinderPattern& b) {
                  return a.count > b.count;
              });
    if (patterns.size() > 16) {
        patterns.resize(16);
    }
    return patterns;
}

bool FindAlignmentPattern(
    const BinaryImage& bin,
    float est_x,
    float est_y,
    float module_size,
    PointF& out) noexcept {
    const int radius = std::clamp(static_cast<int>(std::ceil(module_size * 4.5f)), 4, 48);
    const int min_x = std::max(0, static_cast<int>(est_x) - radius);
    const int max_x = std::min(bin.width - 1, static_cast<int>(est_x) + radius);
    const int min_y = std::max(0, static_cast<int>(est_y) - radius);
    const int max_y = std::min(bin.height - 1, static_cast<int>(est_y) + radius);

    auto check_111 = [module_size](const int c[3]) -> bool {
        const float max_var = std::max(0.75f, module_size * 0.7f);
        return c[0] > 0 && c[1] > 0 && c[2] > 0 &&
               std::abs(c[0] - module_size) < max_var &&
               std::abs(c[1] - module_size) < max_var &&
               std::abs(c[2] - module_size) < max_var;
    };

    float best_dist = std::numeric_limits<float>::max();
    bool found = false;

    for (int y = min_y; y <= max_y; ++y) {
        int c[3] = {};
        int state = 0; // 0=W, 1=B, 2=W? Wait: pattern is W-B-W with center B: search B-W-B
        // Actually alignment pattern is B(outer)-W-B(center)-W-B(outer); center 3 runs are W-B-W!
        const uint8_t* row = bin.data.data() + static_cast<size_t>(y) * static_cast<size_t>(bin.width);
        for (int x = min_x; x <= max_x; ++x) {
            const uint8_t pix = row[x];
            if (pix == 0) {
                if (state == 1) {
                    state = 2;
                } else if (state == 2) {
                    // keep counting
                } else {
                    state = 0;
                }
                ++c[state];
            } else {
                if (state == 0) {
                    if (c[0] > 0) {
                        state = 1;
                        c[1] = 1;
                        c[2] = 0;
                    }
                } else if (state == 1) {
                    ++c[1];
                } else if (state == 2) {
                    if (check_111(c)) {
                        const float cx = static_cast<float>(x - c[2]) - static_cast<float>(c[1]) * 0.5f;
                        const int icx = std::clamp(static_cast<int>(std::lround(cx)), 0, bin.width - 1);
                        // Verify vertical 1:1:1 around (icx, y)
                        int vc[3] = {};
                        if (bin.at(icx, y) == 1) {
                            int i = 0;
                            while (i <= radius && bin.at(icx, y - i) == 1) { ++vc[1]; ++i; }
                            while (i <= radius && bin.at(icx, y - i) == 0) { ++vc[0]; ++i; }
                            int j = 1;
                            while (j <= radius && bin.at(icx, y + j) == 1) { ++vc[1]; ++j; }
                            while (j <= radius && bin.at(icx, y + j) == 0) { ++vc[2]; ++j; }
                            if (check_111(vc)) {
                                const float cy = static_cast<float>(y + j - vc[2]) - static_cast<float>(vc[1]) * 0.5f;
                                const float dist = std::hypot(cx - est_x, cy - est_y);
                                if (dist < best_dist) {
                                    best_dist = dist;
                                    out = {cx, cy};
                                    found = true;
                                }
                            }
                        }
                    }
                    c[0] = c[2];
                    c[1] = 1;
                    c[2] = 0;
                    state = 1;
                }
            }
        }
    }
    return found;
}

// ---------------- QR Tables (Versions 1..10) ----------------

const int* GetAlignmentCenters(int version, int& out_count) noexcept {
    static constexpr int kV2[] = {6, 18};
    static constexpr int kV3[] = {6, 22};
    static constexpr int kV4[] = {6, 26};
    static constexpr int kV5[] = {6, 30};
    static constexpr int kV6[] = {6, 34};
    static constexpr int kV7[] = {6, 22, 38};
    static constexpr int kV8[] = {6, 24, 42};
    static constexpr int kV9[] = {6, 26, 46};
    static constexpr int kV10[] = {6, 28, 50};

    switch (version) {
    case 2: out_count = 2; return kV2;
    case 3: out_count = 2; return kV3;
    case 4: out_count = 2; return kV4;
    case 5: out_count = 2; return kV5;
    case 6: out_count = 2; return kV6;
    case 7: out_count = 3; return kV7;
    case 8: out_count = 3; return kV8;
    case 9: out_count = 3; return kV9;
    case 10: out_count = 3; return kV10;
    default: out_count = 0; return nullptr;
    }
}

struct EcBlockSpec {
    int ec_per_block;
    int g1_blocks;
    int g1_data;
    int g2_blocks;
    int g2_data;
};

// Error correction level indices: 0=L, 1=M, 2=Q, 3=H
bool GetEcSpec(int version, int ec_level, EcBlockSpec& out) noexcept {
    // Table strictly following ISO/IEC 18004 Table 9 for versions 1..10.
    static constexpr EcBlockSpec kTable[10][4] = {
        // v1
        {{7, 1, 19, 0, 0}, {10, 1, 16, 0, 0}, {13, 1, 13, 0, 0}, {17, 1, 9, 0, 0}},
        // v2
        {{10, 1, 34, 0, 0}, {16, 1, 28, 0, 0}, {22, 1, 22, 0, 0}, {28, 1, 16, 0, 0}},
        // v3
        {{15, 1, 55, 0, 0}, {26, 1, 44, 0, 0}, {18, 2, 17, 0, 0}, {22, 2, 13, 0, 0}},
        // v4
        {{20, 1, 80, 0, 0}, {18, 2, 32, 0, 0}, {26, 2, 24, 0, 0}, {16, 4, 9, 0, 0}},
        // v5
        {{26, 1, 108, 0, 0}, {24, 2, 43, 0, 0}, {18, 2, 15, 2, 16}, {22, 2, 11, 2, 12}},
        // v6
        {{18, 2, 68, 0, 0}, {16, 4, 27, 0, 0}, {24, 4, 19, 0, 0}, {28, 4, 15, 0, 0}},
        // v7
        {{20, 2, 78, 0, 0}, {18, 4, 31, 0, 0}, {18, 2, 14, 4, 15}, {26, 4, 13, 1, 14}},
        // v8
        {{24, 2, 97, 0, 0}, {22, 2, 38, 2, 39}, {22, 4, 18, 2, 19}, {26, 4, 14, 2, 15}},
        // v9
        {{30, 2, 116, 0, 0}, {22, 3, 36, 2, 37}, {20, 4, 16, 4, 17}, {24, 4, 12, 4, 13}},
        // v10
        {{18, 2, 68, 2, 69}, {26, 4, 43, 1, 44}, {24, 6, 19, 2, 20}, {28, 6, 15, 2, 16}},
    };

    if (version < 1 || version > 10 || ec_level < 0 || ec_level > 3) {
        return false;
    }
    out = kTable[version - 1][ec_level];
    return true;
}

// ---------------- GF(256) & Reed-Solomon Decoder ----------------

struct Gf256Tables {
    uint8_t exp[512] = {};
    uint8_t log[256] = {};

    Gf256Tables() noexcept {
        int x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[i] = static_cast<uint8_t>(x);
            log[x] = static_cast<uint8_t>(i);
            x <<= 1;
            if (x & 0x100) {
                x ^= 0x11D;
            }
        }
        for (int i = 255; i < 512; ++i) {
            exp[i] = exp[i - 255];
        }
    }

    uint8_t mul(uint8_t a, uint8_t b) const noexcept {
        if (a == 0 || b == 0) return 0;
        return exp[static_cast<int>(log[a]) + static_cast<int>(log[b])];
    }

    uint8_t inv(uint8_t a) const noexcept {
        if (a == 0) return 0;
        return exp[255 - static_cast<int>(log[a])];
    }
};

const Gf256Tables& Gf() noexcept {
    static const Gf256Tables kGf;
    return kGf;
}

// Corrects up to ec_count/2 byte errors in-place inside codeword (data + ec).
bool ReedSolomonCorrect(std::vector<uint8_t>& cw, int ec_count) {
    const auto& gf = Gf();
    const int n = static_cast<int>(cw.size());
    if (ec_count <= 0 || n <= ec_count || n > 255) {
        return false;
    }

    // 1. Compute syndromes S[0..ec_count-1].
    std::vector<uint8_t> synd(static_cast<size_t>(ec_count), 0);
    bool has_error = false;
    for (int i = 0; i < ec_count; ++i) {
        uint8_t val = 0;
        const uint8_t alpha_i = gf.exp[i];
        for (int j = 0; j < n; ++j) {
            val = static_cast<uint8_t>(gf.mul(val, alpha_i) ^ cw[static_cast<size_t>(j)]);
        }
        synd[static_cast<size_t>(i)] = val;
        if (val != 0) has_error = true;
    }
    if (!has_error) {
        return true;
    }

    // 2. Berlekamp-Massey algorithm to find error locator polynomial C(x).
    std::vector<uint8_t> C = {1};
    std::vector<uint8_t> B = {1};
    int L = 0;
    int m = 1;
    uint8_t b = 1;

    for (int i = 0; i < ec_count; ++i) {
        uint8_t d = synd[static_cast<size_t>(i)];
        for (int j = 1; j <= L; ++j) {
            if (j < static_cast<int>(C.size())) {
                d ^= gf.mul(C[static_cast<size_t>(j)], synd[static_cast<size_t>(i - j)]);
            }
        }
        if (d == 0) {
            ++m;
        } else {
            const std::vector<uint8_t> T = C;
            const uint8_t coef = gf.mul(d, gf.inv(b));
            if (C.size() < B.size() + static_cast<size_t>(m)) {
                C.resize(B.size() + static_cast<size_t>(m), 0);
            }
            for (size_t j = 0; j < B.size(); ++j) {
                C[j + static_cast<size_t>(m)] ^= gf.mul(coef, B[j]);
            }
            if (2 * L <= i) {
                L = i + 1 - L;
                B = T;
                b = d;
                m = 1;
            } else {
                ++m;
            }
        }
    }

    if (L == 0 || L > ec_count / 2) {
        return false;
    }

    // 3. Chien search for error locations.
    std::vector<int> err_pos;
    for (int pos = 0; pos < n; ++pos) {
        const uint8_t x_inv = gf.exp[(255 - pos) % 255];
        uint8_t sum = 0;
        uint8_t xp = 1;
        for (size_t j = 0; j < C.size(); ++j) {
            sum ^= gf.mul(C[j], xp);
            xp = gf.mul(xp, x_inv);
        }
        if (sum == 0) {
            err_pos.push_back(n - 1 - pos);
        }
    }
    if (static_cast<int>(err_pos.size()) != L) {
        return false;
    }

    // 4. Error evaluator polynomial Omega(x) = S(x) * C(x) mod x^ec_count.
    std::vector<uint8_t> omega(static_cast<size_t>(ec_count), 0);
    for (int i = 0; i < ec_count; ++i) {
        for (size_t j = 0; j < C.size() && static_cast<int>(j) <= i; ++j) {
            omega[static_cast<size_t>(i)] ^= gf.mul(synd[static_cast<size_t>(i) - j], C[j]);
        }
    }

    // 5. Forney's algorithm to compute error magnitudes.
    for (int idx : err_pos) {
        const int pow_i = n - 1 - idx;
        const uint8_t x_inv = gf.exp[(255 - pow_i) % 255];

        uint8_t num = 0;
        uint8_t xp = 1;
        for (int i = 0; i < ec_count; ++i) {
            num ^= gf.mul(omega[static_cast<size_t>(i)], xp);
            xp = gf.mul(xp, x_inv);
        }

        // Formal derivative C'(x) in GF(2^8) keeps only odd indices.
        uint8_t den = 0;
        uint8_t x2 = gf.mul(x_inv, x_inv);
        xp = 1;
        for (size_t j = 1; j < C.size(); j += 2) {
            den ^= gf.mul(C[j], xp);
            xp = gf.mul(xp, x2);
        }
        if (den == 0) {
            return false;
        }
        cw[static_cast<size_t>(idx)] ^= gf.mul(num, gf.inv(den));
    }

    // Verify all syndromes are now zero.
    for (int i = 0; i < ec_count; ++i) {
        uint8_t val = 0;
        const uint8_t alpha_i = gf.exp[i];
        for (int j = 0; j < n; ++j) {
            val = static_cast<uint8_t>(gf.mul(val, alpha_i) ^ cw[static_cast<size_t>(j)]);
        }
        if (val != 0) {
            return false;
        }
    }
    return true;
}

// ---------------- Format, Masking & Bit Extraction ----------------

int HammingDistance15(uint32_t a, uint32_t b) noexcept {
    uint32_t x = (a ^ b) & 0x7FFFU;
    int dist = 0;
    while (x != 0) {
        dist += static_cast<int>(x & 1U);
        x >>= 1;
    }
    return dist;
}

bool DecodeFormatInfo(const std::vector<uint8_t>& mat, int dim, int& out_ec_level, int& out_mask) noexcept {
    static constexpr uint32_t kFormatTable[32] = {
        0x5412, 0x5125, 0x5E7C, 0x5B4B, 0x45F9, 0x40CE, 0x4F97, 0x4AA0,
        0x77C4, 0x72F3, 0x7DAA, 0x789D, 0x662F, 0x6318, 0x6C41, 0x6976,
        0x1689, 0x13BE, 0x1CE7, 0x19D0, 0x0762, 0x0255, 0x0D0C, 0x083B,
        0x355F, 0x3068, 0x3F31, 0x3A06, 0x24B4, 0x2183, 0x2EDA, 0x2BED,
    };

    auto bit_at = [&](int r, int c) -> uint32_t {
        return mat[static_cast<size_t>(r) * static_cast<size_t>(dim) + static_cast<size_t>(c)] ? 1U : 0U;
    };

    // Copy 1: around top-left finder
    uint32_t f1 = 0;
    for (int i = 0; i <= 5; ++i) f1 = (f1 << 1) | bit_at(8, i);
    f1 = (f1 << 1) | bit_at(8, 7);
    f1 = (f1 << 1) | bit_at(8, 8);
    f1 = (f1 << 1) | bit_at(7, 8);
    for (int i = 5; i >= 0; --i) f1 = (f1 << 1) | bit_at(i, 8);

    // Copy 2: bottom-left vertical + top-right horizontal
    uint32_t f2 = 0;
    for (int i = dim - 1; i >= dim - 7; --i) f2 = (f2 << 1) | bit_at(i, 8);
    for (int i = dim - 8; i < dim; ++i) f2 = (f2 << 1) | bit_at(8, i);

    int best_dist = 4;
    int best_idx = -1;
    for (int i = 0; i < 32; ++i) {
        const int d1 = HammingDistance15(f1, kFormatTable[i]);
        const int d2 = HammingDistance15(f2, kFormatTable[i]);
        const int d = std::min(d1, d2);
        if (d < best_dist) {
            best_dist = d;
            best_idx = i;
        }
    }
    if (best_idx < 0) {
        return false;
    }

    // Format data bits: 2-bit EC indicator (01=L, 00=M, 11=Q, 10=H) + 3-bit mask.
    const int ec_bits = (best_idx >> 3) & 3;
    static constexpr int kEcMap[4] = {1 /*M*/, 0 /*L*/, 3 /*H*/, 2 /*Q*/};
    out_ec_level = kEcMap[ec_bits];
    out_mask = best_idx & 7;
    return true;
}

bool MaskPredicate(int mask, int r, int c) noexcept {
    switch (mask) {
    case 0: return ((r + c) % 2) == 0;
    case 1: return (r % 2) == 0;
    case 2: return (c % 3) == 0;
    case 3: return ((r + c) % 3) == 0;
    case 4: return (((r / 2) + (c / 3)) % 2) == 0;
    case 5: return (((r * c) % 2) + ((r * c) % 3)) == 0;
    case 6: return ((((r * c) % 2) + ((r * c) % 3)) % 2) == 0;
    case 7: return ((((r + c) % 2) + ((r * c) % 3)) % 2) == 0;
    default: return false;
    }
}

std::vector<uint8_t> BuildFunctionMask(int version, int dim) {
    std::vector<uint8_t> func(static_cast<size_t>(dim) * static_cast<size_t>(dim), 0);
    auto mark = [&](int r, int c) {
        if (r >= 0 && c >= 0 && r < dim && c < dim) {
            func[static_cast<size_t>(r) * static_cast<size_t>(dim) + static_cast<size_t>(c)] = 1;
        }
    };

    // Finder patterns + separators + format info
    for (int r = 0; r < 9; ++r) {
        for (int c = 0; c < 9; ++c) mark(r, c);                  // TL
    }
    for (int r = 0; r < 9; ++r) {
        for (int c = dim - 8; c < dim; ++c) mark(r, c);          // TR
    }
    for (int r = dim - 8; r < dim; ++r) {
        for (int c = 0; c < 9; ++c) mark(r, c);                  // BL
    }

    // Timing patterns
    for (int i = 0; i < dim; ++i) {
        mark(6, i);
        mark(i, 6);
    }

    // Dark module
    mark(4 * version + 9, 8);

    // Alignment patterns
    int ac = 0;
    const int* centers = GetAlignmentCenters(version, ac);
    for (int i = 0; i < ac; ++i) {
        for (int j = 0; j < ac; ++j) {
            const int ar = centers[i];
            const int ac_col = centers[j];
            // Skip corners overlapping finders
            if ((ar <= 8 && ac_col <= 8) ||
                (ar <= 8 && ac_col >= dim - 9) ||
                (ar >= dim - 9 && ac_col <= 8)) {
                continue;
            }
            for (int dr = -2; dr <= 2; ++dr) {
                for (int dc = -2; dc <= 2; ++dc) {
                    mark(ar + dr, ac_col + dc);
                }
            }
        }
    }

    // Version info areas (version >= 7)
    if (version >= 7) {
        for (int r = 0; r < 6; ++r) {
            for (int c = dim - 11; c < dim - 8; ++c) {
                mark(r, c);
                mark(c, r);
            }
        }
    }

    return func;
}

class BitReader {
public:
    explicit BitReader(const std::vector<uint8_t>& bytes) : bytes_(bytes) {}

    size_t remaining() const noexcept {
        return bytes_.size() * 8 - bit_pos_;
    }

    bool ReadBits(size_t count, uint32_t& out) noexcept {
        if (count > 32 || bit_pos_ + count > bytes_.size() * 8) {
            return false;
        }
        uint32_t val = 0;
        for (size_t i = 0; i < count; ++i) {
            const size_t byte_idx = bit_pos_ >> 3;
            const int shift = 7 - static_cast<int>(bit_pos_ & 7);
            val = (val << 1) | ((bytes_[byte_idx] >> shift) & 1U);
            ++bit_pos_;
        }
        out = val;
        return true;
    }

private:
    const std::vector<uint8_t>& bytes_;
    size_t bit_pos_ = 0;
};

std::wstring BytesToWideText(const std::string& bytes) {
    if (bytes.empty()) {
        return {};
    }
    const int utf8_len = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (utf8_len > 0) {
        std::wstring out(static_cast<size_t>(utf8_len), L'\0');
        MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()),
            out.data(), utf8_len);
        return out;
    }
    // Fallback to ISO-8859-1 (zero-extended bytes).
    std::wstring out;
    out.reserve(bytes.size());
    for (unsigned char c : bytes) {
        out.push_back(static_cast<wchar_t>(c));
    }
    return out;
}

bool DecodeDataStream(const std::vector<uint8_t>& data, int version, std::wstring& out_text) {
    static constexpr char kAlphanum[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ $%*+-./:";
    BitReader br(data);
    std::string raw_bytes;

    while (br.remaining() >= 4) {
        uint32_t mode = 0;
        if (!br.ReadBits(4, mode)) break;
        if (mode == 0) break; // Terminator

        if (mode == 0b0111) {
            // ECI mode: skip assignment number
            uint32_t first = 0;
            if (!br.ReadBits(8, first)) return false;
            if ((first & 0x80U) == 0) {
                continue;
            } else if ((first & 0xC0U) == 0x80U) {
                uint32_t extra = 0;
                if (!br.ReadBits(8, extra)) return false;
                continue;
            } else if ((first & 0xE0U) == 0xC0U) {
                uint32_t extra = 0;
                if (!br.ReadBits(16, extra)) return false;
                continue;
            }
            return false;
        }

        if (mode == 0b0001) {
            // Numeric
            const size_t cc_bits = (version <= 9) ? 10 : 12;
            uint32_t count = 0;
            if (!br.ReadBits(cc_bits, count)) return false;
            while (count >= 3) {
                uint32_t v = 0;
                if (!br.ReadBits(10, v) || v >= 1000) return false;
                raw_bytes.push_back(static_cast<char>('0' + (v / 100)));
                raw_bytes.push_back(static_cast<char>('0' + ((v / 10) % 10)));
                raw_bytes.push_back(static_cast<char>('0' + (v % 10)));
                count -= 3;
            }
            if (count == 2) {
                uint32_t v = 0;
                if (!br.ReadBits(7, v) || v >= 100) return false;
                raw_bytes.push_back(static_cast<char>('0' + (v / 10)));
                raw_bytes.push_back(static_cast<char>('0' + (v % 10)));
            } else if (count == 1) {
                uint32_t v = 0;
                if (!br.ReadBits(4, v) || v >= 10) return false;
                raw_bytes.push_back(static_cast<char>('0' + v));
            }
        } else if (mode == 0b0010) {
            // Alphanumeric
            const size_t cc_bits = (version <= 9) ? 9 : 11;
            uint32_t count = 0;
            if (!br.ReadBits(cc_bits, count)) return false;
            while (count >= 2) {
                uint32_t v = 0;
                if (!br.ReadBits(11, v) || v >= 45 * 45) return false;
                raw_bytes.push_back(kAlphanum[v / 45]);
                raw_bytes.push_back(kAlphanum[v % 45]);
                count -= 2;
            }
            if (count == 1) {
                uint32_t v = 0;
                if (!br.ReadBits(6, v) || v >= 45) return false;
                raw_bytes.push_back(kAlphanum[v]);
            }
        } else if (mode == 0b0100) {
            // Byte
            const size_t cc_bits = (version <= 9) ? 8 : 16;
            uint32_t count = 0;
            if (!br.ReadBits(cc_bits, count)) return false;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t b = 0;
                if (!br.ReadBits(8, b)) return false;
                raw_bytes.push_back(static_cast<char>(b));
            }
        } else {
            // Unsupported mode (e.g., Kanji / structured append / FNC1)
            return false;
        }
    }

    if (raw_bytes.empty()) {
        return false;
    }
    out_text = BytesToWideText(raw_bytes);
    return !out_text.empty();
}

bool TryDecodeCandidate(
    const BinaryImage& bin,
    const FinderPattern& a,
    const FinderPattern& b,
    const FinderPattern& c,
    QrResult& out) {
    // Module sizes should be broadly consistent across the three finder patterns.
    const float avg_mod = (a.module_size + b.module_size + c.module_size) / 3.0f;
    if (avg_mod < 1.0f) return false;
    const float max_mod_ratio = std::max({a.module_size, b.module_size, c.module_size}) /
                                std::min({a.module_size, b.module_size, c.module_size});
    if (max_mod_ratio > 2.2f) return false;

    // Identify TL as the vertex opposite the longest side (hypotenuse).
    auto dist = [](const FinderPattern& p, const FinderPattern& q) {
        return std::hypot(p.x - q.x, p.y - q.y);
    };
    const float dab = dist(a, b);
    const float dbc = dist(b, c);
    const float dca = dist(c, a);

    FinderPattern tl = a, p1 = b, p2 = c;
    if (dab >= dbc && dab >= dca) {
        tl = c; p1 = a; p2 = b;
    } else if (dca >= dab && dca >= dbc) {
        tl = b; p1 = a; p2 = c;
    }

    // Orient TR and BL via 2D cross product: (TR - TL) x (BL - TL) > 0 in screen coords (y down).
    const float cross = (p1.x - tl.x) * (p2.y - tl.y) - (p1.y - tl.y) * (p2.x - tl.x);
    FinderPattern tr = p1, bl = p2;
    if (cross < 0.0f) {
        std::swap(tr, bl);
    }

    const float side1 = std::hypot(tr.x - tl.x, tr.y - tl.y);
    const float side2 = std::hypot(bl.x - tl.x, bl.y - tl.y);
    if (side1 < 10.0f || side2 < 10.0f) return false;

    // Estimate dimension in modules.
    const float est_dim = ((side1 + side2) * 0.5f) / avg_mod + 7.0f;
    const int version = std::clamp(static_cast<int>(std::lround((est_dim - 17.0f) / 4.0f)), 1, 10);
    const int dim = 17 + 4 * version;

    // Verify finder separation matches estimated version reasonably well.
    const float expected_sep = static_cast<float>(dim - 7) * avg_mod;
    if (std::abs(side1 - expected_sep) > expected_sep * 0.25f ||
        std::abs(side2 - expected_sep) > expected_sep * 0.25f) {
        return false;
    }

    // Build module-to-image homography.
    const float tl_mod = 3.5f;
    const float hi_mod = static_cast<float>(dim) - 3.5f;

    PointF src_pts[4] = {
        {tl_mod, tl_mod},
        {hi_mod, tl_mod},
        {hi_mod, hi_mod},
        {tl_mod, hi_mod}
    };
    PointF dst_pts[4] = {
        {tl.x, tl.y},
        {tr.x, tr.y},
        {tr.x + bl.x - tl.x, tr.y + bl.y - tl.y},
        {bl.x, bl.y}
    };

    if (version >= 2) {
        const float br_mod = static_cast<float>(dim) - 6.5f;
        const float t = (br_mod - tl_mod) / (hi_mod - tl_mod);
        const float est_ax = tl.x + t * (tr.x - tl.x) + t * (bl.x - tl.x);
        const float est_ay = tl.y + t * (tr.y - tl.y) + t * (bl.y - tl.y);
        PointF align_pt{};
        if (FindAlignmentPattern(bin, est_ax, est_ay, avg_mod, align_pt)) {
            src_pts[2] = {br_mod, br_mod};
            dst_pts[2] = align_pt;
        }
    }

    Homography H;
    if (!ComputeHomography(src_pts, dst_pts, H)) {
        return false;
    }

    // Sample module matrix.
    std::vector<uint8_t> mat(static_cast<size_t>(dim) * static_cast<size_t>(dim), 0);
    for (int r = 0; r < dim; ++r) {
        for (int c_idx = 0; c_idx < dim; ++c_idx) {
            const PointF pt = H.Transform(static_cast<double>(c_idx) + 0.5, static_cast<double>(r) + 0.5);
            const int ix = static_cast<int>(std::lround(pt.x));
            const int iy = static_cast<int>(std::lround(pt.y));
            if (ix < 0 || iy < 0 || ix >= bin.width || iy >= bin.height) {
                return false;
            }
            mat[static_cast<size_t>(r) * static_cast<size_t>(dim) + static_cast<size_t>(c_idx)] = bin.at(ix, iy);
        }
    }

    // Decode format info.
    int ec_level = 0;
    int mask = 0;
    if (!DecodeFormatInfo(mat, dim, ec_level, mask)) {
        return false;
    }

    EcBlockSpec spec{};
    if (!GetEcSpec(version, ec_level, spec)) {
        return false;
    }

    const int total_blocks = spec.g1_blocks + spec.g2_blocks;
    const int total_data = spec.g1_blocks * spec.g1_data + spec.g2_blocks * spec.g2_data;
    const int total_ec = total_blocks * spec.ec_per_block;
    const int total_codewords = total_data + total_ec;

    // Extract raw codewords in standard zigzag scan order.
    const std::vector<uint8_t> is_func = BuildFunctionMask(version, dim);
    std::vector<uint8_t> raw_cw(static_cast<size_t>(total_codewords), 0);
    int bit_idx = 0;
    const int max_bits = total_codewords * 8;
    bool going_up = true;

    for (int col = dim - 1; col > 0; col -= 2) {
        if (col == 6) {
            col = 5; // Skip vertical timing pattern column
        }
        for (int step = 0; step < dim; ++step) {
            const int row = going_up ? (dim - 1 - step) : step;
            for (int off = 0; off < 2; ++off) {
                const int c_cur = col - off;
                const size_t pos = static_cast<size_t>(row) * static_cast<size_t>(dim) + static_cast<size_t>(c_cur);
                if (is_func[pos]) {
                    continue;
                }
                if (bit_idx < max_bits) {
                    uint8_t bit = mat[pos];
                    if (MaskPredicate(mask, row, c_cur)) {
                        bit ^= 1U;
                    }
                    if (bit) {
                        raw_cw[static_cast<size_t>(bit_idx >> 3)] |= static_cast<uint8_t>(1U << (7 - (bit_idx & 7)));
                    }
                    ++bit_idx;
                }
            }
        }
        going_up = !going_up;
    }

    if (bit_idx < max_bits) {
        return false;
    }

    // De-interleave data and EC blocks.
    std::vector<std::vector<uint8_t>> blocks(static_cast<size_t>(total_blocks));
    std::vector<int> data_lens(static_cast<size_t>(total_blocks), 0);
    for (int i = 0; i < total_blocks; ++i) {
        data_lens[static_cast<size_t>(i)] = (i < spec.g1_blocks) ? spec.g1_data : spec.g2_data;
        blocks[static_cast<size_t>(i)].reserve(static_cast<size_t>(data_lens[static_cast<size_t>(i)] + spec.ec_per_block));
    }

    size_t cursor = 0;
    const int max_data_len = (spec.g2_blocks > 0) ? spec.g2_data : spec.g1_data;
    for (int k = 0; k < max_data_len; ++k) {
        for (int b_idx = 0; b_idx < total_blocks; ++b_idx) {
            if (k < data_lens[static_cast<size_t>(b_idx)] && cursor < raw_cw.size()) {
                blocks[static_cast<size_t>(b_idx)].push_back(raw_cw[cursor++]);
            }
        }
    }
    for (int k = 0; k < spec.ec_per_block; ++k) {
        for (int b_idx = 0; b_idx < total_blocks; ++b_idx) {
            if (cursor < raw_cw.size()) {
                blocks[static_cast<size_t>(b_idx)].push_back(raw_cw[cursor++]);
            }
        }
    }

    // Reed-Solomon error correction per block.
    std::vector<uint8_t> decoded_data;
    decoded_data.reserve(static_cast<size_t>(total_data));
    for (int b_idx = 0; b_idx < total_blocks; ++b_idx) {
        if (!ReedSolomonCorrect(blocks[static_cast<size_t>(b_idx)], spec.ec_per_block)) {
            return false;
        }
        const int dlen = data_lens[static_cast<size_t>(b_idx)];
        decoded_data.insert(
            decoded_data.end(),
            blocks[static_cast<size_t>(b_idx)].begin(),
            blocks[static_cast<size_t>(b_idx)].begin() + dlen);
    }

    std::wstring text;
    if (!DecodeDataStream(decoded_data, version, text)) {
        return false;
    }

    out.found = true;
    out.text = std::move(text);
    out.format = L"QR_CODE";
    out.corners = {
        H.Transform(0.0, 0.0),
        H.Transform(static_cast<double>(dim), 0.0),
        H.Transform(static_cast<double>(dim), static_cast<double>(dim)),
        H.Transform(0.0, static_cast<double>(dim))
    };
    out.error.clear();
    return true;
}

bool TryDecodeBinary(const BinaryImage& bin, QrResult& out) {
    const auto patterns = DetectFinderPatterns(bin);
    if (patterns.size() < 3) {
        return false;
    }
    const size_t n = std::min<size_t>(patterns.size(), 10);
    for (size_t i = 0; i < n; ++i) {
        for (size_t j = i + 1; j < n; ++j) {
            for (size_t k = j + 1; k < n; ++k) {
                if (TryDecodeCandidate(bin, patterns[i], patterns[j], patterns[k], out)) {
                    return true;
                }
            }
        }
    }
    return false;
}

} // namespace

QrResult QrDecoder::Decode(const BgraImage& image) {
    QrResult res;
    if (image.empty() || image.width < 21 || image.height < 21) {
        res.error = L"图像为空或尺寸过小，无法识别二维码。";
        return res;
    }

    try {
        const auto gray = ToGrayscale(image);

        // Pass 1: fast global Otsu threshold.
        const BinaryImage otsu = BinarizeOtsu(gray, image.width, image.height);
        if (TryDecodeBinary(otsu, res)) {
            return res;
        }

        // Pass 2: local adaptive threshold for uneven lighting.
        const BinaryImage adaptive = BinarizeAdaptive(gray, image.width, image.height);
        if (TryDecodeBinary(adaptive, res)) {
            return res;
        }

        res.found = false;
        res.error = L"未检测到有效二维码。";
    } catch (...) {
        res.found = false;
        res.error = L"二维码解码失败。";
    }
    return res;
}

} // namespace snappin
