#include "core/ip3y.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace omarchy::face {

uint32_t ip3y_min_bytesperline(uint32_t width) {
    if (width == 0) return 0;
    uint32_t blocks = (width + kIp3yPixelsPerBlock - 1) / kIp3yPixelsPerBlock;
    return blocks * kIp3yBytesPerBlock;
}

bool unpack_ip3y(const uint8_t* src,
                 size_t src_size,
                 uint32_t width,
                 uint32_t height,
                 uint32_t bytesperline,
                 std::vector<uint16_t>& dst,
                 std::string& error) {
    if (!src) {
        error = "null source buffer";
        return false;
    }
    if (width == 0 || height == 0) {
        error = "invalid image dimensions";
        return false;
    }
    uint32_t min_stride = ip3y_min_bytesperline(width);
    if (bytesperline < min_stride) {
        error = "bytesperline (" + std::to_string(bytesperline) +
                ") smaller than minimum ip3y stride (" + std::to_string(min_stride) + ")";
        return false;
    }
    size_t required = static_cast<size_t>(bytesperline) * static_cast<size_t>(height);
    if (src_size < required) {
        error = "source buffer too small: got " + std::to_string(src_size) +
                ", need " + std::to_string(required);
        return false;
    }

    dst.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
    const uint32_t blocks_per_row = (width + kIp3yPixelsPerBlock - 1) / kIp3yPixelsPerBlock;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* row_src = src + static_cast<size_t>(y) * bytesperline;
        uint16_t* row_dst = dst.data() + static_cast<size_t>(y) * width;

        for (uint32_t b = 0; b < blocks_per_row; ++b) {
            const uint8_t* blk = row_src + static_cast<size_t>(b) * kIp3yBytesPerBlock;
            uint32_t x_base = b * kIp3yPixelsPerBlock;
            uint32_t count = std::min<uint32_t>(kIp3yPixelsPerBlock, width - x_base);

            for (uint32_t p = 0; p < count; ++p) {
                uint32_t bit_pos = p * 10u;
                uint32_t byte_idx = bit_pos >> 3u;
                uint32_t bit_shift = bit_pos & 7u;
                uint16_t word = static_cast<uint16_t>(blk[byte_idx]) |
                                static_cast<uint16_t>(static_cast<uint16_t>(blk[byte_idx + 1]) << 8u);
                row_dst[x_base + p] = static_cast<uint16_t>((word >> bit_shift) & 0x3FFu);
            }
        }
    }

    return true;
}

bool pack_ip3y(const std::vector<uint16_t>& src,
               uint32_t width,
               uint32_t height,
               uint32_t bytesperline,
               std::vector<uint8_t>& dst,
               uint8_t pad_bits) {
    if (width == 0 || height == 0) return false;
    if (src.size() != static_cast<size_t>(width) * static_cast<size_t>(height)) return false;
    uint32_t min_stride = ip3y_min_bytesperline(width);
    if (bytesperline < min_stride) return false;

    dst.assign(static_cast<size_t>(bytesperline) * static_cast<size_t>(height), 0);
    const uint32_t blocks_per_row = (width + kIp3yPixelsPerBlock - 1) / kIp3yPixelsPerBlock;

    for (uint32_t y = 0; y < height; ++y) {
        const uint16_t* row_src = src.data() + static_cast<size_t>(y) * width;
        uint8_t* row_dst = dst.data() + static_cast<size_t>(y) * bytesperline;

        for (uint32_t b = 0; b < blocks_per_row; ++b) {
            uint8_t* blk = row_dst + static_cast<size_t>(b) * kIp3yBytesPerBlock;
            uint32_t x_base = b * kIp3yPixelsPerBlock;
            uint32_t count = std::min<uint32_t>(kIp3yPixelsPerBlock, width - x_base);

            for (uint32_t p = 0; p < count; ++p) {
                uint16_t val = static_cast<uint16_t>(row_src[x_base + p] & 0x3FFu);
                uint32_t bit_pos = p * 10u;
                uint32_t byte_idx = bit_pos >> 3u;
                uint32_t bit_shift = bit_pos & 7u;
                uint16_t shifted = static_cast<uint16_t>(val << bit_shift);
                blk[byte_idx] = static_cast<uint8_t>(blk[byte_idx] | (shifted & 0xFFu));
                blk[byte_idx + 1] = static_cast<uint8_t>(blk[byte_idx + 1] | ((shifted >> 8u) & 0xFFu));
            }
            // Write padding bits into bits 250..255 (upper 6 bits of byte 31).
            blk[31] = static_cast<uint8_t>((blk[31] & 0x03u) | ((pad_bits & 0x3Fu) << 2u));
        }
    }
    return true;
}

bool subtract_lit_dark(const std::vector<uint16_t>& lit,
                       const std::vector<uint16_t>& dark,
                       std::vector<uint16_t>& diff,
                       std::string& error) {
    if (lit.size() != dark.size()) {
        error = "lit and dark frame sizes differ";
        return false;
    }
    diff.resize(lit.size());
    for (size_t i = 0; i < lit.size(); ++i) {
        if (lit[i] > dark[i]) {
            uint16_t delta = static_cast<uint16_t>(lit[i] - dark[i]);
            diff[i] = std::min<uint16_t>(delta, kMaxPixel10Bit);
        } else {
            diff[i] = 0;
        }
    }
    return true;
}

FrameStats compute_frame_stats(const std::vector<uint16_t>& img,
                               uint32_t width,
                               uint32_t height,
                               std::optional<Roi> roi) {
    FrameStats stats{};
    if (width == 0 || height == 0 || img.size() < static_cast<size_t>(width) * height) {
        return stats;
    }

    int x0 = 0;
    int y0 = 0;
    int x1 = static_cast<int>(width);
    int y1 = static_cast<int>(height);
    if (roi.has_value()) {
        x0 = std::clamp(roi->x, 0, static_cast<int>(width));
        y0 = std::clamp(roi->y, 0, static_cast<int>(height));
        x1 = std::clamp(roi->x + roi->w, 0, static_cast<int>(width));
        y1 = std::clamp(roi->y + roi->h, 0, static_cast<int>(height));
    }
    if (x1 <= x0 || y1 <= y0) {
        return stats;
    }

    std::array<size_t, kMaxPixel10Bit + 1> hist{};
    uint64_t sum = 0;
    size_t clipped = 0;
    uint16_t max_v = 0;
    size_t count = 0;

    for (int y = y0; y < y1; ++y) {
        const uint16_t* row = img.data() + static_cast<size_t>(y) * width;
        for (int x = x0; x < x1; ++x) {
            uint16_t v = std::min<uint16_t>(row[x], kMaxPixel10Bit);
            hist[v]++;
            sum += v;
            if (v > max_v) max_v = v;
            if (v >= kClipThreshold10Bit) ++clipped;
            ++count;
        }
    }

    stats.pixel_count = count;
    stats.mean = static_cast<double>(sum) / static_cast<double>(count);
    stats.max_val = max_v;
    stats.clipped_fraction = static_cast<double>(clipped) / static_cast<double>(count);

    auto percentile = [&](double p) -> double {
        size_t target = static_cast<size_t>(std::ceil(p * static_cast<double>(count)));
        if (target == 0) target = 1;
        size_t accum = 0;
        for (size_t v = 0; v <= kMaxPixel10Bit; ++v) {
            accum += hist[v];
            if (accum >= target) {
                return static_cast<double>(v);
            }
        }
        return static_cast<double>(kMaxPixel10Bit);
    };

    stats.p95 = percentile(0.95);
    stats.p99 = percentile(0.99);
    return stats;
}

void convert_u10_to_u8(const std::vector<uint16_t>& src10,
                       std::vector<uint8_t>& dst8,
                       double scale_max) {
    dst8.resize(src10.size());
    double denom = (scale_max > 1e-6) ? scale_max : static_cast<double>(kMaxPixel10Bit);
    double factor = 255.0 / denom;
    for (size_t i = 0; i < src10.size(); ++i) {
        long val = std::lround(static_cast<double>(src10[i]) * factor);
        dst8[i] = static_cast<uint8_t>(std::clamp(val, 0L, 255L));
    }
}

void convert_u10_to_u8_autogain(const std::vector<uint16_t>& src10,
                                uint32_t width,
                                uint32_t height,
                                std::vector<uint8_t>& dst8,
                                double min_scale_max) {
    FrameStats st = compute_frame_stats(src10, width, height);
    double scale_max = std::clamp(std::max(st.p99, min_scale_max),
                                  min_scale_max,
                                  static_cast<double>(kMaxPixel10Bit));
    convert_u10_to_u8(src10, dst8, scale_max);
}

void convert_u10_to_u8_gamma(const std::vector<uint16_t>& src10,
                             uint32_t width,
                             uint32_t height,
                             std::vector<uint8_t>& dst8,
                             double min_scale_max,
                             double gamma) {
    FrameStats st = compute_frame_stats(src10, width, height);
    double scale_max = std::clamp(std::max(st.p99, min_scale_max),
                                  min_scale_max,
                                  static_cast<double>(kMaxPixel10Bit));
    double inv_gamma = (gamma > 1e-6) ? (1.0 / gamma) : 1.0;

    std::array<uint8_t, kMaxPixel10Bit + 1> lut{};
    for (uint32_t v = 0; v <= kMaxPixel10Bit; ++v) {
        double norm = std::clamp(static_cast<double>(v) / scale_max, 0.0, 1.0);
        long out = std::lround(std::pow(norm, inv_gamma) * 255.0);
        lut[v] = static_cast<uint8_t>(std::clamp(out, 0L, 255L));
    }

    dst8.resize(src10.size());
    for (size_t i = 0; i < src10.size(); ++i) {
        uint16_t v = std::min<uint16_t>(src10[i], kMaxPixel10Bit);
        dst8[i] = lut[v];
    }
}

}  // namespace omarchy::face
