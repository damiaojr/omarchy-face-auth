#include "core/vision.hpp"
#include "tests/test_common.hpp"

#include <cmath>

using namespace omarchy::face;

int main() {
    {
        // 1. Exact 5-point Umeyama 2D similarity transform accuracy test.
        const auto& ref = sface_reference_landmarks();
        const double angle = 0.27;  // ~15.5 deg
        const double scale = 2.35;
        const double tx = 180.5;
        const double ty = 95.25;
        const double ca = std::cos(angle);
        const double sa = std::sin(angle);

        // Construct src points by applying known forward similarity from ref -> image space.
        std::array<Point2f, 5> src{};
        for (size_t i = 0; i < 5; ++i) {
            src[i].x = static_cast<float>(scale * (ca * ref[i].x - sa * ref[i].y) + tx);
            src[i].y = static_cast<float>(scale * (sa * ref[i].x + ca * ref[i].y) + ty);
        }

        Affine2x3 m = estimate_similarity_2d(src, ref);
        EXPECT_TRUE(m.valid);
        for (size_t i = 0; i < 5; ++i) {
            Point2f mapped = m.apply(src[i]);
            EXPECT_NEAR(mapped.x, ref[i].x, 1e-3);
            EXPECT_NEAR(mapped.y, ref[i].y, 1e-3);
        }

        // Verify bilinear warp preserves a bright dot placed at landmark 2 (nose tip).
        std::vector<uint8_t> img(640 * 480, 20);
        int nx = static_cast<int>(std::lround(src[2].x));
        int ny = static_cast<int>(std::lround(src[2].y));
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                img[static_cast<size_t>(ny + dy) * 640 + static_cast<size_t>(nx + dx)] = 240;
            }
        }
        std::vector<uint8_t> aligned;
        EXPECT_TRUE(warp_affine_bilinear_u8(img, 640, 480, m, aligned, 112, 112));
        int rx = static_cast<int>(std::lround(ref[2].x));
        int ry = static_cast<int>(std::lround(ref[2].y));
        EXPECT_TRUE(aligned[static_cast<size_t>(ry) * 112 + static_cast<size_t>(rx)] > 200);
    }

    {
        // 2. Active-IR anti-spoof gates.
        const uint32_t w = 640;
        const uint32_t h = 480;
        const size_t n = static_cast<size_t>(w) * h;

        FaceBox good_face{200.0f, 120.0f, 140.0f, 160.0f, 0.95f, {}};

        // Valid live IR face: lit=420, dark=60 -> ratio=7.0 >= 1.8, diff=360 >= 30, clip=0%.
        std::vector<uint16_t> lit(n, 420);
        std::vector<uint16_t> dark(n, 60);
        std::vector<uint16_t> diff;
        std::string err;
        EXPECT_TRUE(subtract_lit_dark(lit, dark, diff, err));
        auto r_ok = evaluate_antispoof(lit, dark, diff, w, h, good_face);
        EXPECT_TRUE(r_ok.passed);
        EXPECT_EQ(r_ok.reason, AntiSpoofReason::Pass);

        // Phone/tablet screen spoof: ambient/emitted light stays ~equal in lit & dark frames.
        std::vector<uint16_t> spoof_lit(n, 320);
        std::vector<uint16_t> spoof_dark(n, 300);
        EXPECT_TRUE(subtract_lit_dark(spoof_lit, spoof_dark, diff, err));
        auto r_spoof = evaluate_antispoof(spoof_lit, spoof_dark, diff, w, h, good_face);
        EXPECT_FALSE(r_spoof.passed);
        EXPECT_EQ(r_spoof.reason, AntiSpoofReason::LowActiveIrRatio);

        // Weak IR diff (< 30 DN even if ratio >= 1.8).
        std::vector<uint16_t> weak_lit(n, 20);
        std::vector<uint16_t> weak_dark(n, 4);
        EXPECT_TRUE(subtract_lit_dark(weak_lit, weak_dark, diff, err));
        auto r_weak = evaluate_antispoof(weak_lit, weak_dark, diff, w, h, good_face);
        EXPECT_FALSE(r_weak.passed);
        EXPECT_EQ(r_weak.reason, AntiSpoofReason::LowDiffMean);

        // Specular clipping (>= 25% of face ROI >= 1020 DN).
        std::vector<uint16_t> clip_lit(n, 400);
        for (int y = 120; y < 280; ++y) {
            for (int x = 200; x < 245; ++x) {  // 45/140 = 32% of face width clipped
                clip_lit[static_cast<size_t>(y) * w + static_cast<size_t>(x)] = 1023;
            }
        }
        EXPECT_TRUE(subtract_lit_dark(clip_lit, dark, diff, err));
        auto r_clip = evaluate_antispoof(clip_lit, dark, diff, w, h, good_face);
        EXPECT_FALSE(r_clip.passed);
        EXPECT_EQ(r_clip.reason, AntiSpoofReason::SpecularClipping);

        // Typical Surface Laptop 1 wide-angle seating face (~62.5 x 82.7 px) passes anti-spoof.
        FaceBox sl1_face{280.0f, 180.0f, 62.5f, 82.7f, 0.82f, {}};
        EXPECT_TRUE(subtract_lit_dark(lit, dark, diff, err));
        auto r_sl1 = evaluate_antispoof(lit, dark, diff, w, h, sl1_face);
        EXPECT_TRUE(r_sl1.passed);
        EXPECT_EQ(r_sl1.reason, AntiSpoofReason::Pass);

        // Small face (< 44 px width).
        FaceBox small_face{260.0f, 180.0f, 36.0f, 48.0f, 0.90f, {}};
        auto r_small = evaluate_antispoof(lit, dark, diff, w, h, small_face);
        EXPECT_FALSE(r_small.passed);
        EXPECT_EQ(r_small.reason, AntiSpoofReason::FaceTooSmall);
    }

    {
        // 3. Real ONNX YuNet + SFace loading & inference sanity check.
        VisionEngine engine;
        std::string err;
        std::filesystem::path models_dir = OMARCHY_TEST_MODELS_DIR;
        EXPECT_TRUE(engine.load_models(models_dir, err));
        if (!engine.is_loaded()) {
            std::cerr << "Model load error: " << err << "\n";
            return 1;
        }

        // Blank 640x480 frame should produce 0 detections without errors, and populate max_raw_score.
        std::vector<uint8_t> blank(640 * 480, 0);
        std::vector<FaceBox> faces;
        float max_raw = -1.0f;
        EXPECT_TRUE(engine.detect_faces(blank, 640, 480, faces, err, kDefaultDetectThreshold, &max_raw));
        EXPECT_EQ(faces.size(), 0u);
        EXPECT_TRUE(max_raw >= 0.0f && max_raw < kDefaultDetectThreshold);

        // Two distinct synthetic 112x112 patterns -> unit-norm embeddings with self-sim ~1.0
        // and cross-sim < 0.99.
        std::vector<uint8_t> pat_a(112 * 112, 0);
        std::vector<uint8_t> pat_b(112 * 112, 0);
        for (int y = 0; y < 112; ++y) {
            for (int x = 0; x < 112; ++x) {
                pat_a[static_cast<size_t>(y) * 112 + x] =
                    static_cast<uint8_t>((x * 2 + y) % 256);
                pat_b[static_cast<size_t>(y) * 112 + x] =
                    static_cast<uint8_t>(((x - 56) * (x - 56) + (y - 56) * (y - 56)) % 256);
            }
        }

        Embedding ea1{}, ea2{}, eb{};
        EXPECT_TRUE(engine.extract_embedding_aligned(pat_a, ea1, err));
        EXPECT_TRUE(engine.extract_embedding_aligned(pat_a, ea2, err));
        EXPECT_TRUE(engine.extract_embedding_aligned(pat_b, eb, err));

        double norm_a = 0.0;
        for (float v : ea1) norm_a += static_cast<double>(v) * v;
        EXPECT_NEAR(std::sqrt(norm_a), 1.0, 1e-4);

        EXPECT_NEAR(cosine_similarity(ea1, ea2), 1.0, 1e-5);
        EXPECT_TRUE(cosine_similarity(ea1, eb) < 0.99);

        Embedding avg{};
        EXPECT_TRUE(average_embeddings({ea1, eb}, avg));
        double norm_avg = 0.0;
        for (float v : avg) norm_avg += static_cast<double>(v) * v;
        EXPECT_NEAR(std::sqrt(norm_avg), 1.0, 1e-4);
    }

    return omarchy::face::test::g_failures == 0 ? 0 : 1;
}
