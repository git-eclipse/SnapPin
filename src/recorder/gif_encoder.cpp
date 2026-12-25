#include "snappin/recorder_api.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <queue>
#include <unordered_map>
#include <vector>

namespace snappin {

namespace {

struct Rgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
};

struct ColorBox {
    size_t start = 0;
    size_t end = 0;
    uint8_t r_min = 0, r_max = 0;
    uint8_t g_min = 0, g_max = 0;
    uint8_t b_min = 0, b_max = 0;
    int split_axis = 0; // 0=R, 1=G, 2=B
    int max_range = 0;

    void ComputeBounds(const std::vector<Rgb>& samples) {
        r_min = g_min = b_min = 255;
        r_max = g_max = b_max = 0;
        for (size_t i = start; i < end; ++i) {
            const Rgb& c = samples[i];
            if (c.r < r_min) r_min = c.r;
            if (c.r > r_max) r_max = c.r;
            if (c.g < g_min) g_min = c.g;
            if (c.g > g_max) g_max = c.g;
            if (c.b < b_min) b_min = c.b;
            if (c.b > b_max) b_max = c.b;
        }
        const int dr = static_cast<int>(r_max) - static_cast<int>(r_min);
        const int dg = static_cast<int>(g_max) - static_cast<int>(g_min);
        const int db = static_cast<int>(b_max) - static_cast<int>(b_min);
        if (dg >= dr && dg >= db) {
            split_axis = 1;
            max_range = dg;
        } else if (dr >= db) {
            split_axis = 0;
            max_range = dr;
        } else {
            split_axis = 2;
            max_range = db;
        }
    }

    size_t Count() const noexcept { return end - start; }
};

uint32_t PackRgb(const Rgb& c) noexcept {
    return (static_cast<uint32_t>(c.r) << 16) |
           (static_cast<uint32_t>(c.g) << 8) |
           static_cast<uint32_t>(c.b);
}

Rgb UnpackRgb(uint32_t p) noexcept {
    return Rgb{
        static_cast<uint8_t>((p >> 16) & 0xFF),
        static_cast<uint8_t>((p >> 8) & 0xFF),
        static_cast<uint8_t>(p & 0xFF)
    };
}

std::vector<Rgb> BuildPalette(const uint8_t* rgb_pixels, int32_t pixel_count, int32_t& out_color_bits) {
    // Fast check for <= 256 unique colors (common for UI / screen recordings / vector shapes).
    std::unordered_map<uint32_t, uint8_t> exact_map;
    exact_map.reserve(512);
    bool exact_ok = true;
    for (int32_t i = 0; i < pixel_count; ++i) {
        const Rgb c{rgb_pixels[i * 3 + 0], rgb_pixels[i * 3 + 1], rgb_pixels[i * 3 + 2]};
        const uint32_t key = PackRgb(c);
        if (exact_map.find(key) == exact_map.end()) {
            if (exact_map.size() >= 256) {
                exact_ok = false;
                break;
            }
            exact_map.emplace(key, static_cast<uint8_t>(exact_map.size()));
        }
    }

    std::vector<Rgb> palette;
    if (exact_ok && !exact_map.empty()) {
        palette.resize(exact_map.size());
        for (const auto& kv : exact_map) {
            palette[kv.second] = UnpackRgb(kv.first);
        }
    } else {
        // Subsample if the dirty rect is huge so median-cut stays snappy.
        const int32_t max_samples = 65536;
        const int32_t step = std::max(1, pixel_count / max_samples);
        std::vector<Rgb> samples;
        samples.reserve(static_cast<size_t>((pixel_count + step - 1) / step));
        for (int32_t i = 0; i < pixel_count; i += step) {
            samples.push_back(Rgb{rgb_pixels[i * 3 + 0], rgb_pixels[i * 3 + 1], rgb_pixels[i * 3 + 2]});
        }

        auto cmp = [](const ColorBox& a, const ColorBox& b) {
            // Prioritize larger color range weighted by log-like box count.
            const double score_a = static_cast<double>(a.max_range) * std::sqrt(static_cast<double>(a.Count()));
            const double score_b = static_cast<double>(b.max_range) * std::sqrt(static_cast<double>(b.Count()));
            return score_a < score_b;
        };

        std::priority_queue<ColorBox, std::vector<ColorBox>, decltype(cmp)> pq(cmp);
        ColorBox root;
        root.start = 0;
        root.end = samples.size();
        root.ComputeBounds(samples);
        pq.push(root);

        while (pq.size() < 256 && !pq.empty()) {
            ColorBox box = pq.top();
            if (box.max_range == 0 || box.Count() < 2) {
                break;
            }
            pq.pop();

            const size_t mid = box.start + box.Count() / 2;
            const int axis = box.split_axis;
            std::nth_element(
                samples.begin() + static_cast<ptrdiff_t>(box.start),
                samples.begin() + static_cast<ptrdiff_t>(mid),
                samples.begin() + static_cast<ptrdiff_t>(box.end),
                [axis](const Rgb& a, const Rgb& b) {
                    if (axis == 0) return a.r < b.r;
                    if (axis == 1) return a.g < b.g;
                    return a.b < b.b;
                });

            ColorBox left;
            left.start = box.start;
            left.end = mid;
            left.ComputeBounds(samples);

            ColorBox right;
            right.start = mid;
            right.end = box.end;
            right.ComputeBounds(samples);

            pq.push(left);
            pq.push(right);
        }

        palette.reserve(pq.size());
        while (!pq.empty()) {
            const ColorBox box = pq.top();
            pq.pop();
            uint64_t sr = 0, sg = 0, sb = 0;
            const size_t n = box.Count();
            for (size_t i = box.start; i < box.end; ++i) {
                sr += samples[i].r;
                sg += samples[i].g;
                sb += samples[i].b;
            }
            if (n > 0) {
                palette.push_back(Rgb{
                    static_cast<uint8_t>((sr + n / 2) / n),
                    static_cast<uint8_t>((sg + n / 2) / n),
                    static_cast<uint8_t>((sb + n / 2) / n)
                });
            }
        }
    }

    if (palette.empty()) {
        palette.push_back(Rgb{0, 0, 0});
    }

    // Power-of-two palette size >= 2 (GIF spec).
    int32_t bits = 1;
    while ((1 << bits) < static_cast<int32_t>(palette.size()) && bits < 8) {
        ++bits;
    }
    const size_t padded_size = static_cast<size_t>(1) << bits;
    if (palette.size() < padded_size) {
        palette.resize(padded_size, Rgb{0, 0, 0});
    }
    out_color_bits = bits;
    return palette;
}

uint8_t FindNearestColor(const Rgb& c, const std::vector<Rgb>& palette) noexcept {
    uint8_t best_idx = 0;
    uint32_t best_dist = std::numeric_limits<uint32_t>::max();
    const size_t count = palette.size();
    for (size_t i = 0; i < count; ++i) {
        const int32_t dr = static_cast<int32_t>(c.r) - static_cast<int32_t>(palette[i].r);
        const int32_t dg = static_cast<int32_t>(c.g) - static_cast<int32_t>(palette[i].g);
        const int32_t db = static_cast<int32_t>(c.b) - static_cast<int32_t>(palette[i].b);
        // Slightly weight green for perceptual accuracy.
        const uint32_t dist = static_cast<uint32_t>(2 * dr * dr + 4 * dg * dg + 3 * db * db);
        if (dist < best_dist) {
            best_dist = dist;
            best_idx = static_cast<uint8_t>(i);
            if (dist == 0) break;
        }
    }
    return best_idx;
}

void MapPixelsToPalette(
    const uint8_t* rgb_pixels,
    int32_t pixel_count,
    const std::vector<Rgb>& palette,
    std::vector<uint8_t>& out_indices) {
    out_indices.resize(static_cast<size_t>(pixel_count));

    // Exact lookup cache keyed by 24-bit RGB reduces repeated nearest-neighbor searches drastically.
    std::unordered_map<uint32_t, uint8_t> cache;
    cache.reserve(1024);

    for (int32_t i = 0; i < pixel_count; ++i) {
        const Rgb c{rgb_pixels[i * 3 + 0], rgb_pixels[i * 3 + 1], rgb_pixels[i * 3 + 2]};
        const uint32_t key = PackRgb(c);
        auto it = cache.find(key);
        if (it != cache.end()) {
            out_indices[static_cast<size_t>(i)] = it->second;
        } else {
            const uint8_t idx = FindNearestColor(c, palette);
            if (cache.size() < 32768) {
                cache.emplace(key, idx);
            }
            out_indices[static_cast<size_t>(i)] = idx;
        }
    }
}

class GifLzwWriter {
public:
    GifLzwWriter(std::ostream& os, uint8_t min_code_size)
        : os_(os),
          min_code_size_(min_code_size),
          clear_code_(1 << min_code_size),
          eoi_code_((1 << min_code_size) + 1) {
        ResetTable();
    }

    void Encode(const std::vector<uint8_t>& indices) {
        os_.put(static_cast<char>(min_code_size_));
        if (indices.empty()) {
            EmitCode(clear_code_);
            EmitCode(eoi_code_);
            FlushBits();
            os_.put(0);
            return;
        }

        EmitCode(clear_code_);
        int32_t prefix = indices[0];

        for (size_t i = 1; i < indices.size(); ++i) {
            const uint8_t k = indices[i];
            const int32_t key = (prefix << 8) | static_cast<int32_t>(k);
            const int32_t slot = FindSlot(key);
            if (table_keys_[static_cast<size_t>(slot)] == key) {
                prefix = table_vals_[static_cast<size_t>(slot)];
            } else {
                EmitCode(prefix);
                if (next_code_ < 4096) {
                    table_keys_[static_cast<size_t>(slot)] = key;
                    table_vals_[static_cast<size_t>(slot)] = static_cast<int16_t>(next_code_);
                    ++next_code_;
                    // Bump code width only after the decoder will have inserted the boundary entry.
                    if (next_code_ > (1 << code_size_) && code_size_ < 12) {
                        ++code_size_;
                    }
                } else {
                    EmitCode(clear_code_);
                    ResetTable();
                }
                prefix = k;
            }
        }

        EmitCode(prefix);
        EmitCode(eoi_code_);
        FlushBits();
        os_.put(0); // Sub-block terminator.
    }

private:
    static constexpr size_t kTableSize = 16384;
    static constexpr size_t kTableMask = kTableSize - 1;

    void ResetTable() {
        table_keys_.fill(-1);
        next_code_ = eoi_code_ + 1;
        code_size_ = min_code_size_ + 1;
    }

    int32_t FindSlot(int32_t key) const noexcept {
        size_t idx = (static_cast<size_t>(key) * 2654435761u) & kTableMask;
        while (table_keys_[idx] != -1 && table_keys_[idx] != key) {
            idx = (idx + 1) & kTableMask;
        }
        return static_cast<int32_t>(idx);
    }

    void EmitCode(int32_t code) {
        bit_buf_ |= (static_cast<uint32_t>(code) << bit_count_);
        bit_count_ += code_size_;
        while (bit_count_ >= 8) {
            block_[block_len_++] = static_cast<uint8_t>(bit_buf_ & 0xFFu);
            bit_buf_ >>= 8;
            bit_count_ -= 8;
            if (block_len_ == 255) {
                FlushBlock();
            }
        }
    }

    void FlushBits() {
        if (bit_count_ > 0) {
            block_[block_len_++] = static_cast<uint8_t>(bit_buf_ & 0xFFu);
            bit_buf_ = 0;
            bit_count_ = 0;
        }
        FlushBlock();
    }

    void FlushBlock() {
        if (block_len_ > 0) {
            os_.put(static_cast<char>(block_len_));
            os_.write(reinterpret_cast<const char*>(block_.data()), static_cast<std::streamsize>(block_len_));
            block_len_ = 0;
        }
    }

    std::ostream& os_;
    uint8_t min_code_size_ = 8;
    int32_t clear_code_ = 256;
    int32_t eoi_code_ = 257;
    int32_t next_code_ = 258;
    int32_t code_size_ = 9;

    uint32_t bit_buf_ = 0;
    int32_t bit_count_ = 0;
    std::array<uint8_t, 255> block_{};
    size_t block_len_ = 0;

    std::array<int32_t, kTableSize> table_keys_{};
    std::array<int16_t, kTableSize> table_vals_{};
};

void WriteU16Le(std::ostream& os, uint16_t v) {
    const uint8_t b[2]{
        static_cast<uint8_t>(v & 0xFFu),
        static_cast<uint8_t>((v >> 8) & 0xFFu)
    };
    os.write(reinterpret_cast<const char*>(b), 2);
}

void ConvertBgraToRgb24(const BgraImage& src, int32_t dst_w, int32_t dst_h, std::vector<uint8_t>& out_rgb) {
    out_rgb.assign(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 3, 0);
    const int32_t copy_w = std::min(src.width, dst_w);
    const int32_t copy_h = std::min(src.height, dst_h);
    for (int32_t y = 0; y < copy_h; ++y) {
        const uint8_t* row = src.ConstRowPtr(y);
        uint8_t* dst = out_rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(dst_w) * 3;
        for (int32_t x = 0; x < copy_w; ++x) {
            // BgraImage is premultiplied BGRA; compositing onto opaque black yields direct R,G,B.
            dst[x * 3 + 0] = row[x * 4 + 2];
            dst[x * 3 + 1] = row[x * 4 + 1];
            dst[x * 3 + 2] = row[x * 4 + 0];
        }
    }
}

RectI ComputeDirtyRect(
    const std::vector<uint8_t>& prev_rgb,
    const std::vector<uint8_t>& cur_rgb,
    int32_t w,
    int32_t h) noexcept {
    int32_t min_x = w;
    int32_t min_y = h;
    int32_t max_x = -1;
    int32_t max_y = -1;
    const size_t row_bytes = static_cast<size_t>(w) * 3;
    for (int32_t y = 0; y < h; ++y) {
        const uint8_t* p = prev_rgb.data() + static_cast<size_t>(y) * row_bytes;
        const uint8_t* c = cur_rgb.data() + static_cast<size_t>(y) * row_bytes;
        if (std::memcmp(p, c, row_bytes) == 0) {
            continue;
        }
        if (y < min_y) min_y = y;
        if (y > max_y) max_y = y;
        for (int32_t x = 0; x < w; ++x) {
            if (p[x * 3 + 0] != c[x * 3 + 0] ||
                p[x * 3 + 1] != c[x * 3 + 1] ||
                p[x * 3 + 2] != c[x * 3 + 2]) {
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
            }
        }
    }
    if (max_x < min_x || max_y < min_y) {
        return RectI{};
    }
    return RectI{min_x, min_y, max_x + 1, max_y + 1};
}

} // namespace

struct GifEncoder::Impl {
    std::ofstream file;
    int32_t width = 0;
    int32_t height = 0;
    uint16_t loop_count = 0;
    bool open = false;
    uint32_t frame_count = 0;
    uint32_t merged_duplicates = 0;
    uint32_t remainder_ms = 0;

    bool has_pending = false;
    std::vector<uint8_t> pending_rgb;
    RectI pending_dirty;
    uint32_t pending_delay_ms = 0;

    bool FlushPending(std::wstring* err) {
        if (!has_pending) return true;
        const RectI r = pending_dirty;
        const int32_t rw = r.width();
        const int32_t rh = r.height();
        if (rw <= 0 || rh <= 0) {
            has_pending = false;
            return true;
        }

        // Extract dirty subframe RGB buffer.
        std::vector<uint8_t> sub_rgb(static_cast<size_t>(rw) * static_cast<size_t>(rh) * 3);
        const size_t src_row_bytes = static_cast<size_t>(width) * 3;
        const size_t sub_row_bytes = static_cast<size_t>(rw) * 3;
        for (int32_t y = 0; y < rh; ++y) {
            std::memcpy(
                sub_rgb.data() + static_cast<size_t>(y) * sub_row_bytes,
                pending_rgb.data() + static_cast<size_t>(r.top + y) * src_row_bytes + static_cast<size_t>(r.left) * 3,
                sub_row_bytes);
        }

        int32_t color_bits = 8;
        const std::vector<Rgb> palette = BuildPalette(sub_rgb.data(), rw * rh, color_bits);
        std::vector<uint8_t> indices;
        MapPixelsToPalette(sub_rgb.data(), rw * rh, palette, indices);

        // Compute delay in centiseconds with fractional carry to avoid drift at 15/24 fps.
        uint32_t total_ms = pending_delay_ms + remainder_ms;
        uint32_t delay_cs = total_ms / 10u;
        remainder_ms = total_ms % 10u;
        if (delay_cs == 0 && total_ms > 0) {
            delay_cs = 1;
        }

        const uint16_t delay_u16 = static_cast<uint16_t>(std::min<uint32_t>(delay_cs, 65535u));

        // Graphic Control Extension (disposal method 1 = leave in place for dirty-rect stacking).
        const uint8_t gce[4]{
            0x21, 0xF9, 0x04,
            0x04 // Disposal method 1 (bits 2..4 = 001), no user input, no transparency.
        };
        file.write(reinterpret_cast<const char*>(gce), sizeof(gce));
        WriteU16Le(file, delay_u16);
        file.put(0x00); // Transparent color index (unused).
        file.put(0x00); // Block terminator.

        // Image Descriptor.
        file.put(0x2C);
        WriteU16Le(file, static_cast<uint16_t>(r.left));
        WriteU16Le(file, static_cast<uint16_t>(r.top));
        WriteU16Le(file, static_cast<uint16_t>(rw));
        WriteU16Le(file, static_cast<uint16_t>(rh));
        // Local color table flag (bit 7 = 1), size = color_bits - 1 (bits 0..2).
        file.put(static_cast<char>(0x80 | ((color_bits - 1) & 0x07)));

        // Local Color Table.
        for (const Rgb& c : palette) {
            const uint8_t rgb[3]{c.r, c.g, c.b};
            file.write(reinterpret_cast<const char*>(rgb), 3);
        }

        // LZW compressed image data.
        const uint8_t min_code_size = static_cast<uint8_t>(std::max<int32_t>(2, color_bits));
        GifLzwWriter lzw(file, min_code_size);
        lzw.Encode(indices);

        if (!file.good()) {
            if (err) *err = L"Failed writing GIF frame data.";
            return false;
        }

        ++frame_count;
        has_pending = false;
        return true;
    }
};

GifEncoder::GifEncoder() : impl_(std::make_unique<Impl>()) {}

GifEncoder::~GifEncoder() {
    if (impl_ && impl_->open) {
        Close(nullptr);
    }
}

bool GifEncoder::Open(
    const std::wstring& path,
    int32_t width,
    int32_t height,
    uint16_t loop_count,
    std::wstring* err) {
    if (impl_->open) {
        Close(nullptr);
    }
    if (width <= 0 || height <= 0 || width > 65535 || height > 65535) {
        if (err) *err = L"Invalid GIF dimensions.";
        return false;
    }

    impl_->file.open(path, std::ios::binary | std::ios::trunc);
    if (!impl_->file.is_open()) {
        if (err) *err = L"Failed to open GIF output file.";
        return false;
    }

    impl_->width = width;
    impl_->height = height;
    impl_->loop_count = loop_count;
    impl_->frame_count = 0;
    impl_->merged_duplicates = 0;
    impl_->remainder_ms = 0;
    impl_->has_pending = false;
    impl_->pending_rgb.clear();
    impl_->pending_delay_ms = 0;

    // Header: GIF89a.
    impl_->file.write("GIF89a", 6);
    // Logical Screen Descriptor (no Global Color Table; each frame provides its own optimal Local Color Table).
    WriteU16Le(impl_->file, static_cast<uint16_t>(width));
    WriteU16Le(impl_->file, static_cast<uint16_t>(height));
    impl_->file.put(0x70); // Color resolution = 8-bit (7 << 4), no GCT.
    impl_->file.put(0x00); // Background color index.
    impl_->file.put(0x00); // Pixel aspect ratio.

    // NETSCAPE2.0 looping application extension.
    const uint8_t netscape[16]{
        0x21, 0xFF, 0x0B,
        'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0',
        0x03, 0x01
    };
    impl_->file.write(reinterpret_cast<const char*>(netscape), sizeof(netscape));
    WriteU16Le(impl_->file, loop_count);
    impl_->file.put(0x00);

    if (!impl_->file.good()) {
        impl_->file.close();
        if (err) *err = L"Failed writing GIF header.";
        return false;
    }

    impl_->open = true;
    return true;
}

bool GifEncoder::AddFrame(const BgraImage& frame, uint32_t delay_ms, std::wstring* err) {
    if (!impl_->open) {
        if (err) *err = L"GIF encoder is not open.";
        return false;
    }
    if (frame.empty()) {
        if (err) *err = L"Cannot encode empty frame.";
        return false;
    }

    std::vector<uint8_t> cur_rgb;
    ConvertBgraToRgb24(frame, impl_->width, impl_->height, cur_rgb);

    if (!impl_->has_pending) {
        impl_->pending_rgb = std::move(cur_rgb);
        impl_->pending_dirty = RectI{0, 0, impl_->width, impl_->height};
        impl_->pending_delay_ms = delay_ms;
        impl_->has_pending = true;
        return true;
    }

    // Deduplicate identical consecutive frames by merging delay into the pending frame.
    if (std::memcmp(impl_->pending_rgb.data(), cur_rgb.data(), cur_rgb.size()) == 0) {
        impl_->pending_delay_ms += delay_ms;
        ++impl_->merged_duplicates;
        return true;
    }

    const RectI dirty = ComputeDirtyRect(impl_->pending_rgb, cur_rgb, impl_->width, impl_->height);
    if (dirty.empty()) {
        impl_->pending_delay_ms += delay_ms;
        ++impl_->merged_duplicates;
        return true;
    }

    if (!impl_->FlushPending(err)) {
        return false;
    }

    impl_->pending_rgb = std::move(cur_rgb);
    impl_->pending_dirty = dirty;
    impl_->pending_delay_ms = delay_ms;
    impl_->has_pending = true;
    return true;
}

bool GifEncoder::Close(std::wstring* err) {
    if (!impl_->open) {
        return true;
    }
    bool ok = impl_->FlushPending(err);
    impl_->file.put(0x3B); // GIF trailer.
    impl_->file.flush();
    if (!impl_->file.good()) {
        if (err && ok) *err = L"Failed finalizing GIF file.";
        ok = false;
    }
    impl_->file.close();
    impl_->open = false;
    impl_->pending_rgb.clear();
    return ok;
}

bool GifEncoder::IsOpen() const {
    return impl_->open;
}

uint32_t GifEncoder::FrameCount() const {
    return impl_->frame_count + (impl_->has_pending ? 1u : 0u);
}

uint32_t GifEncoder::MergedDuplicateCount() const {
    return impl_->merged_duplicates;
}

} // namespace snappin
