#pragma once

#include "core/ip3y.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace omarchy::face {

inline constexpr size_t kEmbeddingDim = 128;
inline constexpr int kAlignedFaceSize = 112;
inline constexpr float kDefaultDetectThreshold = 0.45f;
inline constexpr float kDefaultNmsIouThreshold = 0.30f;

inline constexpr float kMinFaceWidthPx = 44.0f;
inline constexpr double kMinLitDarkRatio = 1.8;
inline constexpr double kMinFaceDiffMean = 30.0;
inline constexpr double kMaxFaceClippedFraction = 0.25;

using Embedding = std::array<float, kEmbeddingDim>;

struct Point2f {
    float x = 0.0f;
    float y = 0.0f;
};

struct FaceBox {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float score = 0.0f;
    std::array<Point2f, 5> landmarks{};
};

// 2x3 row-major affine matrix:
//   x' = m[0]*x + m[1]*y + m[2]
//   y' = m[3]*x + m[4]*y + m[5]
struct Affine2x3 {
    std::array<double, 6> m{1.0, 0.0, 0.0, 0.0, 1.0, 0.0};
    bool valid = false;

    Point2f apply(Point2f p) const {
        return {
            static_cast<float>(m[0] * p.x + m[1] * p.y + m[2]),
            static_cast<float>(m[3] * p.x + m[4] * p.y + m[5]),
        };
    }
};

enum class AntiSpoofReason {
    Pass,
    FaceTooSmall,
    LowActiveIrRatio,
    LowDiffMean,
    SpecularClipping,
    InvalidRoi,
};

const char* antispoof_reason_string(AntiSpoofReason reason);

struct AntiSpoofResult {
    bool passed = false;
    AntiSpoofReason reason = AntiSpoofReason::InvalidRoi;
    double lit_mean = 0.0;
    double dark_mean = 0.0;
    double diff_mean = 0.0;
    double lit_dark_ratio = 0.0;
    double lit_p95 = 0.0;
    double clipped_fraction = 0.0;
    float face_width = 0.0f;
};

// Standard 112x112 SFace / ArcFace reference 5-point landmarks.
const std::array<Point2f, 5>& sface_reference_landmarks();

// Closed-form 2D Umeyama orientation-preserving similarity transform (src -> dst).
Affine2x3 estimate_similarity_2d(const std::array<Point2f, 5>& src,
                                 const std::array<Point2f, 5>& dst);

// Warps single-channel 8-bit image with bilinear interpolation using src->dst affine matrix M.
bool warp_affine_bilinear_u8(const std::vector<uint8_t>& src,
                             int src_w,
                             int src_h,
                             const Affine2x3& src_to_dst,
                             std::vector<uint8_t>& dst,
                             int dst_w,
                             int dst_h);

// Evaluates active-IR anti-spoof gates on the detected face ROI.
AntiSpoofResult evaluate_antispoof(const std::vector<uint16_t>& lit,
                                   const std::vector<uint16_t>& dark,
                                   const std::vector<uint16_t>& diff,
                                   uint32_t width,
                                   uint32_t height,
                                   const FaceBox& face);

// L2-normalizes embedding in-place; returns original L2 norm.
float l2_normalize(Embedding& emb);

// Cosine similarity of two embeddings in [-1, 1].
double cosine_similarity(const Embedding& a, const Embedding& b);

// Computes L2-normalized centroid of one or more embeddings.
bool average_embeddings(const std::vector<Embedding>& samples, Embedding& out);

class VisionEngine {
public:
    VisionEngine();
    ~VisionEngine();

    VisionEngine(const VisionEngine&) = delete;
    VisionEngine& operator=(const VisionEngine&) = delete;

    bool load_models(const std::filesystem::path& models_dir, std::string& error);
    bool is_loaded() const;

    // Runs YuNet face detection on an 8-bit grayscale image. Returns detections sorted by score desc.
    // If out_max_raw_score is non-null, writes the highest raw sqrt(cls * obj) score seen across
    // all anchor cells even if below score_threshold.
    bool detect_faces(const std::vector<uint8_t>& gray,
                      int width,
                      int height,
                      std::vector<FaceBox>& faces,
                      std::string& error,
                      float score_threshold = kDefaultDetectThreshold,
                      float* out_max_raw_score = nullptr) const;

    // Aligns face landmarks to 112x112 and runs SFace to produce an L2-normalized 128-D embedding.
    bool extract_embedding(const std::vector<uint8_t>& gray,
                           int width,
                           int height,
                           const FaceBox& face,
                           Embedding& embedding,
                           std::string& error) const;

    // Runs SFace directly on a pre-aligned 112x112 grayscale patch (useful for unit tests).
    bool extract_embedding_aligned(const std::vector<uint8_t>& aligned_112,
                                   Embedding& embedding,
                                   std::string& error) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace omarchy::face
