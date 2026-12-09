#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace omarchy::face {

inline constexpr uint32_t kDefaultFrameWidth = 640;
inline constexpr uint32_t kDefaultFrameHeight = 480;
inline constexpr uint32_t kIp3yPixelsPerBlock = 25;
inline constexpr uint32_t kIp3yBytesPerBlock = 32;
inline constexpr uint16_t kMaxPixel10Bit = 1023;
inline constexpr uint16_t kClipThreshold10Bit = 1020;

struct Roi {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

struct FrameStats {
    double mean = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    uint16_t max_val = 0;
    double clipped_fraction = 0.0;
    size_t pixel_count = 0;
};

uint32_t ip3y_min_bytesperline(uint32_t width);

// Unpacks V4L2_PIX_FMT_IPU3_Y10 ('ip3y'): 25 10-bit little-endian pixels per 32-byte block
// (6 padding bits at bits 250..255 of each 32-byte block), with arbitrary row stride.
bool unpack_ip3y(const uint8_t* src,
                 size_t src_size,
                 uint32_t width,
                 uint32_t height,
                 uint32_t bytesperline,
                 std::vector<uint16_t>& dst,
                 std::string& error);

// Reference packer for unit tests and synthetic frames (sets padding bits to pad_bits & 0x3F).
bool pack_ip3y(const std::vector<uint16_t>& src,
               uint32_t width,
               uint32_t height,
               uint32_t bytesperline,
               std::vector<uint8_t>& dst,
               uint8_t pad_bits = 0);

// Computes diff[i] = clamp(lit[i] - dark[i], 0, 1023).
bool subtract_lit_dark(const std::vector<uint16_t>& lit,
                       const std::vector<uint16_t>& dark,
                       std::vector<uint16_t>& diff,
                       std::string& error);

// Computes full-frame or ROI stats (clamping ROI to image bounds).
FrameStats compute_frame_stats(const std::vector<uint16_t>& img,
                               uint32_t width,
                               uint32_t height,
                               std::optional<Roi> roi = std::nullopt);

// Linearly scales 10-bit pixels [0..scale_max] to 8-bit [0..255].
void convert_u10_to_u8(const std::vector<uint16_t>& src10,
                       std::vector<uint8_t>& dst8,
                       double scale_max = static_cast<double>(kMaxPixel10Bit));

// Auto-gain 10-bit -> 8-bit conversion using max(p99, min_scale_max) to preserve contrast
// on active-IR diff frames without blowing up dark noise.
void convert_u10_to_u8_autogain(const std::vector<uint16_t>& src10,
                                uint32_t width,
                                uint32_t height,
                                std::vector<uint8_t>& dst8,
                                double min_scale_max = 255.0);

// Auto-gain + sRGB-like gamma (pow(norm, 1/gamma)) 10-bit -> 8-bit conversion
// via a 1024-entry lookup table to lift dark linear-RAW IR midtones for neural detectors.
void convert_u10_to_u8_gamma(const std::vector<uint16_t>& src10,
                             uint32_t width,
                             uint32_t height,
                             std::vector<uint8_t>& dst8,
                             double min_scale_max = 255.0,
                             double gamma = 2.2);

}  // namespace omarchy::face
