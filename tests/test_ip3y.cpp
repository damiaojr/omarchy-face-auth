#include "core/camera.hpp"
#include "core/ip3y.hpp"
#include "tests/test_common.hpp"

#include <numeric>

using namespace omarchy::face;

int main() {
    {
        // Single 25-pixel / 32-byte block with non-zero padding bits (0x3F).
        const uint32_t w = 25;
        const uint32_t h = 1;
        const uint32_t stride = 32;
        EXPECT_EQ(ip3y_min_bytesperline(w), 32u);

        std::vector<uint16_t> orig(w);
        for (uint32_t i = 0; i < w; ++i) {
            orig[i] = static_cast<uint16_t>((i * 41 + 17) & 0x3FFu);
        }

        std::vector<uint8_t> packed;
        EXPECT_TRUE(pack_ip3y(orig, w, h, stride, packed, 0x3Fu));
        EXPECT_EQ(packed.size(), 32u);

        std::vector<uint16_t> unpacked;
        std::string err;
        EXPECT_TRUE(unpack_ip3y(packed.data(), packed.size(), w, h, stride, unpacked, err));
        EXPECT_EQ(unpacked.size(), orig.size());
        for (uint32_t i = 0; i < w; ++i) {
            EXPECT_EQ(unpacked[i], orig[i]);
        }
    }

    {
        // Full 640x480 frame with extra row stride padding (896 bytes/line vs 832 min).
        const uint32_t w = 640;
        const uint32_t h = 480;
        EXPECT_EQ(ip3y_min_bytesperline(w), 832u);  // ceil(640/25)=26 blocks * 32 = 832
        const uint32_t stride = 896;

        std::vector<uint16_t> orig(static_cast<size_t>(w) * h);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                orig[static_cast<size_t>(y) * w + x] =
                    static_cast<uint16_t>((x * 7 + y * 13) & 0x3FFu);
            }
        }

        std::vector<uint8_t> packed;
        EXPECT_TRUE(pack_ip3y(orig, w, h, stride, packed, 0x2Au));
        // Fill stride padding tail with 0xFF to ensure unpacker ignores stride padding.
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t b = 832; b < stride; ++b) {
                packed[static_cast<size_t>(y) * stride + b] = 0xFFu;
            }
        }

        std::vector<uint16_t> unpacked;
        std::string err;
        EXPECT_TRUE(unpack_ip3y(packed.data(), packed.size(), w, h, stride, unpacked, err));
        EXPECT_EQ(unpacked.size(), orig.size());
        for (size_t i = 0; i < orig.size(); ++i) {
            if (unpacked[i] != orig[i]) {
                EXPECT_EQ(unpacked[i], orig[i]);
                break;
            }
        }
    }

    {
        // Error handling on undersized stride or truncated buffer.
        std::vector<uint8_t> tiny(100, 0);
        std::vector<uint16_t> dst;
        std::string err;
        EXPECT_FALSE(unpack_ip3y(tiny.data(), tiny.size(), 640, 480, 800, dst, err));
        EXPECT_FALSE(unpack_ip3y(tiny.data(), tiny.size(), 640, 480, 832, dst, err));
    }

    {
        // lit - dark subtraction and clamping.
        std::vector<uint16_t> lit = {500, 100, 1023, 0, 2000};
        std::vector<uint16_t> dark = {120, 250, 0, 0, 10};
        std::vector<uint16_t> diff;
        std::string err;
        EXPECT_TRUE(subtract_lit_dark(lit, dark, diff, err));
        EXPECT_EQ(diff[0], 380u);
        EXPECT_EQ(diff[1], 0u);
        EXPECT_EQ(diff[2], 1023u);
        EXPECT_EQ(diff[3], 0u);
        EXPECT_EQ(diff[4], 1023u);
    }

    {
        // Full-frame and ROI stats (mean, p95, max, clipped >= 1020).
        const uint32_t w = 20;
        const uint32_t h = 10;
        std::vector<uint16_t> img(w * h, 100);
        // Set ROI [2..12) x [2..7) (50 pixels): 40 at 200, 5 at 600, 5 at 1022.
        int k = 0;
        for (int y = 2; y < 7; ++y) {
            for (int x = 2; x < 12; ++x) {
                uint16_t val = 200;
                if (k >= 45) val = 1022;
                else if (k >= 40) val = 600;
                img[static_cast<size_t>(y) * w + static_cast<size_t>(x)] = val;
                ++k;
            }
        }

        FrameStats st = compute_frame_stats(img, w, h, Roi{2, 2, 10, 5});
        EXPECT_EQ(st.pixel_count, 50u);
        EXPECT_NEAR(st.mean, (40 * 200.0 + 5 * 600.0 + 5 * 1022.0) / 50.0, 1e-6);
        EXPECT_EQ(st.max_val, 1022u);
        EXPECT_NEAR(st.clipped_fraction, 5.0 / 50.0, 1e-6);
        EXPECT_NEAR(st.p95, 1022.0, 1e-6);  // 48th of 50 pixels is in the top 5 (1022)

        // 8-bit linear conversion check.
        std::vector<uint8_t> u8;
        convert_u10_to_u8({0, 512, 1023}, u8);
        EXPECT_EQ(u8[0], 0u);
        EXPECT_EQ(u8[1], 128u);
        EXPECT_EQ(u8[2], 255u);

        // 8-bit gamma tone-mapping check (LUT-based pow(norm, 1/2.2)).
        std::vector<uint16_t> ramp(100, 100);
        ramp[0] = 0;
        ramp[1] = 100;   // 25% of 400 -> linear ~64, gamma 2.2 -> ~136
        ramp[2] = 200;   // 50% of 400 -> linear ~128, gamma 2.2 -> ~186
        ramp[98] = 400;  // 99th & 100th pixels at 400 -> p99 = 400 -> 255
        ramp[99] = 400;
        std::vector<uint8_t> g8;
        convert_u10_to_u8_gamma(ramp, 10, 10, g8, 255.0, 2.2);
        EXPECT_EQ(g8.size(), ramp.size());
        EXPECT_EQ(g8[0], 0u);
        EXPECT_EQ(g8[99], 255u);
        EXPECT_TRUE(g8[1] >= 133u && g8[1] <= 139u);
        EXPECT_TRUE(g8[2] >= 183u && g8[2] <= 189u);
        EXPECT_TRUE(g8[1] < g8[2] && g8[2] < g8[99]);
    }

    {
        // Auto-exposure controller checks.
        // In-target [450..700] stays steady.
        EXPECT_EQ(compute_next_exposure(220, 580.0, 0.0), 220);
        // Underexposed increases within [60..600].
        int brighter = compute_next_exposure(220, 200.0, 0.0);
        EXPECT_TRUE(brighter > 220 && brighter <= 600);
        // Overexposed decreases within [60..600].
        int darker = compute_next_exposure(220, 950.0, 0.05);
        EXPECT_TRUE(darker < 220 && darker >= 60);
        // Heavy clipping steps down aggressively.
        int unclip = compute_next_exposure(300, 1023.0, 0.30);
        EXPECT_TRUE(unclip <= 210 && unclip >= 60);
    }

    return omarchy::face::test::g_failures == 0 ? 0 : 1;
}
