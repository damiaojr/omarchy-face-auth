#include "core/vision.hpp"

#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace omarchy::face {

const char* antispoof_reason_string(AntiSpoofReason reason) {
    switch (reason) {
        case AntiSpoofReason::Pass: return "pass";
        case AntiSpoofReason::FaceTooSmall: return "face_too_small";
        case AntiSpoofReason::LowActiveIrRatio: return "low_active_ir_ratio";
        case AntiSpoofReason::LowDiffMean: return "low_diff_mean";
        case AntiSpoofReason::SpecularClipping: return "specular_clipping";
        case AntiSpoofReason::InvalidRoi: return "invalid_roi";
    }
    return "unknown";
}

const std::array<Point2f, 5>& sface_reference_landmarks() {
    static const std::array<Point2f, 5> kRef = {{
        {38.2946f, 51.6963f},
        {73.5318f, 51.5014f},
        {56.0252f, 71.7366f},
        {41.5493f, 92.3655f},
        {70.7299f, 92.2041f},
    }};
    return kRef;
}

Affine2x3 estimate_similarity_2d(const std::array<Point2f, 5>& src,
                                 const std::array<Point2f, 5>& dst) {
    Affine2x3 out{};
    double ms_x = 0.0, ms_y = 0.0;
    double md_x = 0.0, md_y = 0.0;
    constexpr double kN = 5.0;

    for (size_t i = 0; i < 5; ++i) {
        ms_x += src[i].x;
        ms_y += src[i].y;
        md_x += dst[i].x;
        md_y += dst[i].y;
    }
    ms_x /= kN;
    ms_y /= kN;
    md_x /= kN;
    md_y /= kN;

    double var_s = 0.0;
    double a = 0.0;
    double b = 0.0;
    for (size_t i = 0; i < 5; ++i) {
        double sx = src[i].x - ms_x;
        double sy = src[i].y - ms_y;
        double dx = dst[i].x - md_x;
        double dy = dst[i].y - md_y;
        var_s += sx * sx + sy * sy;
        a += sx * dx + sy * dy;
        b += sx * dy - sy * dx;
    }
    var_s /= kN;
    a /= kN;
    b /= kN;

    if (var_s < 1e-12) {
        return out;
    }

    double m00 = a / var_s;
    double m10 = b / var_s;
    double det = m00 * m00 + m10 * m10;
    if (det < 1e-12 || !std::isfinite(det)) {
        return out;
    }

    double tx = md_x - (m00 * ms_x - m10 * ms_y);
    double ty = md_y - (m10 * ms_x + m00 * ms_y);

    out.m = {m00, -m10, tx, m10, m00, ty};
    out.valid = true;
    return out;
}

bool warp_affine_bilinear_u8(const std::vector<uint8_t>& src,
                             int src_w,
                             int src_h,
                             const Affine2x3& src_to_dst,
                             std::vector<uint8_t>& dst,
                             int dst_w,
                             int dst_h) {
    if (!src_to_dst.valid || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return false;
    }
    if (src.size() != static_cast<size_t>(src_w) * static_cast<size_t>(src_h)) {
        return false;
    }

    // Invert 2x3 matrix [a b tx; c d ty].
    const double a = src_to_dst.m[0];
    const double b = src_to_dst.m[1];
    const double tx = src_to_dst.m[2];
    const double c = src_to_dst.m[3];
    const double d = src_to_dst.m[4];
    const double ty = src_to_dst.m[5];

    const double det = a * d - b * c;
    if (std::abs(det) < 1e-12) {
        return false;
    }
    const double inv_det = 1.0 / det;
    const double ia = d * inv_det;
    const double ib = -b * inv_det;
    const double ic = -c * inv_det;
    const double id = a * inv_det;
    const double itx = -(ia * tx + ib * ty);
    const double ity = -(ic * tx + id * ty);

    dst.assign(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h), 0);

    for (int y = 0; y < dst_h; ++y) {
        uint8_t* row_out = dst.data() + static_cast<size_t>(y) * static_cast<size_t>(dst_w);
        for (int x = 0; x < dst_w; ++x) {
            double sx = ia * x + ib * y + itx;
            double sy = ic * x + id * y + ity;

            int x0 = static_cast<int>(std::floor(sx));
            int y0 = static_cast<int>(std::floor(sy));
            int x1 = x0 + 1;
            int y1 = y0 + 1;

            if (x1 < 0 || y1 < 0 || x0 >= src_w || y0 >= src_h) {
                row_out[x] = 0;
                continue;
            }

            double fx = sx - x0;
            double fy = sy - y0;

            auto sample = [&](int px, int py) -> double {
                if (px < 0 || py < 0 || px >= src_w || py >= src_h) return 0.0;
                return static_cast<double>(src[static_cast<size_t>(py) * static_cast<size_t>(src_w) +
                                               static_cast<size_t>(px)]);
            };

            double v00 = sample(x0, y0);
            double v10 = sample(x1, y0);
            double v01 = sample(x0, y1);
            double v11 = sample(x1, y1);

            double top = v00 * (1.0 - fx) + v10 * fx;
            double bot = v01 * (1.0 - fx) + v11 * fx;
            double val = top * (1.0 - fy) + bot * fy;
            long rounded = std::lround(val);
            row_out[x] = static_cast<uint8_t>(std::clamp(rounded, 0L, 255L));
        }
    }
    return true;
}

AntiSpoofResult evaluate_antispoof(const std::vector<uint16_t>& lit,
                                   const std::vector<uint16_t>& dark,
                                   const std::vector<uint16_t>& diff,
                                   uint32_t width,
                                   uint32_t height,
                                   const FaceBox& face) {
    AntiSpoofResult res{};
    res.face_width = face.w;

    Roi roi{
        static_cast<int>(std::floor(face.x)),
        static_cast<int>(std::floor(face.y)),
        static_cast<int>(std::ceil(face.w)),
        static_cast<int>(std::ceil(face.h)),
    };

    FrameStats lit_st = compute_frame_stats(lit, width, height, roi);
    FrameStats dark_st = compute_frame_stats(dark, width, height, roi);
    FrameStats diff_st = compute_frame_stats(diff, width, height, roi);

    if (lit_st.pixel_count == 0 || dark_st.pixel_count == 0 || diff_st.pixel_count == 0) {
        res.passed = false;
        res.reason = AntiSpoofReason::InvalidRoi;
        return res;
    }

    res.lit_mean = lit_st.mean;
    res.dark_mean = dark_st.mean;
    res.diff_mean = diff_st.mean;
    res.lit_dark_ratio = lit_st.mean / std::max(dark_st.mean, 1.0);
    res.lit_p95 = lit_st.p95;
    res.clipped_fraction = lit_st.clipped_fraction;

    if (face.w < kMinFaceWidthPx) {
        res.passed = false;
        res.reason = AntiSpoofReason::FaceTooSmall;
        return res;
    }
    if (res.lit_dark_ratio < kMinLitDarkRatio) {
        res.passed = false;
        res.reason = AntiSpoofReason::LowActiveIrRatio;
        return res;
    }
    if (res.diff_mean < kMinFaceDiffMean) {
        res.passed = false;
        res.reason = AntiSpoofReason::LowDiffMean;
        return res;
    }
    if (res.clipped_fraction >= kMaxFaceClippedFraction) {
        res.passed = false;
        res.reason = AntiSpoofReason::SpecularClipping;
        return res;
    }

    res.passed = true;
    res.reason = AntiSpoofReason::Pass;
    return res;
}

float l2_normalize(Embedding& emb) {
    double sum_sq = 0.0;
    for (float v : emb) {
        sum_sq += static_cast<double>(v) * static_cast<double>(v);
    }
    float norm = static_cast<float>(std::sqrt(sum_sq));
    if (norm > 1e-12f) {
        float inv = 1.0f / norm;
        for (float& v : emb) {
            v *= inv;
        }
    }
    return norm;
}

double cosine_similarity(const Embedding& a, const Embedding& b) {
    double dot = 0.0;
    double na = 0.0;
    double nb = 0.0;
    for (size_t i = 0; i < kEmbeddingDim; ++i) {
        dot += static_cast<double>(a[i]) * static_cast<double>(b[i]);
        na += static_cast<double>(a[i]) * static_cast<double>(a[i]);
        nb += static_cast<double>(b[i]) * static_cast<double>(b[i]);
    }
    double denom = std::sqrt(na * nb);
    if (denom < 1e-12) return 0.0;
    return std::clamp(dot / denom, -1.0, 1.0);
}

bool average_embeddings(const std::vector<Embedding>& samples, Embedding& out) {
    if (samples.empty()) return false;
    std::array<double, kEmbeddingDim> acc{};
    for (const auto& s : samples) {
        for (size_t i = 0; i < kEmbeddingDim; ++i) {
            acc[i] += static_cast<double>(s[i]);
        }
    }
    for (size_t i = 0; i < kEmbeddingDim; ++i) {
        out[i] = static_cast<float>(acc[i] / static_cast<double>(samples.size()));
    }
    return l2_normalize(out) > 1e-6f;
}

namespace {

float box_iou(const FaceBox& a, const FaceBox& b) {
    float x1 = std::max(a.x, b.x);
    float y1 = std::max(a.y, b.y);
    float x2 = std::min(a.x + a.w, b.x + b.w);
    float y2 = std::min(a.y + a.h, b.y + b.h);
    float iw = std::max(0.0f, x2 - x1);
    float ih = std::max(0.0f, y2 - y1);
    float inter = iw * ih;
    float union_area = a.w * a.h + b.w * b.h - inter;
    return (union_area > 1e-6f) ? (inter / union_area) : 0.0f;
}

std::vector<FaceBox> apply_nms(std::vector<FaceBox> boxes, float iou_thresh) {
    std::sort(boxes.begin(), boxes.end(),
              [](const FaceBox& a, const FaceBox& b) { return a.score > b.score; });
    std::vector<FaceBox> kept;
    std::vector<bool> suppressed(boxes.size(), false);
    for (size_t i = 0; i < boxes.size(); ++i) {
        if (suppressed[i]) continue;
        kept.push_back(boxes[i]);
        for (size_t j = i + 1; j < boxes.size(); ++j) {
            if (!suppressed[j] && box_iou(boxes[i], boxes[j]) > iou_thresh) {
                suppressed[j] = true;
            }
        }
    }
    return kept;
}

void resize_letterbox_to_nchw3(const std::vector<uint8_t>& gray,
                               int src_w,
                               int src_h,
                               int dst_w,
                               int dst_h,
                               std::vector<float>& nchw_out,
                               float& out_scale) {
    out_scale = std::min(static_cast<float>(dst_w) / static_cast<float>(src_w),
                         static_cast<float>(dst_h) / static_cast<float>(src_h));
    int rw = std::min(dst_w, std::max(1, static_cast<int>(std::lround(src_w * out_scale))));
    int rh = std::min(dst_h, std::max(1, static_cast<int>(std::lround(src_h * out_scale))));

    size_t plane = static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h);
    nchw_out.assign(3 * plane, 0.0f);
    float* c0 = nchw_out.data();
    float* c1 = c0 + plane;
    float* c2 = c1 + plane;

    if (rw == src_w && rh == src_h) {
        // Exact 1:1 copy (e.g., 640x480 into top of 640x640 tensor — zero interpolation distortion).
        for (int y = 0; y < src_h; ++y) {
            const uint8_t* src_row = gray.data() + static_cast<size_t>(y) * static_cast<size_t>(src_w);
            size_t dst_off = static_cast<size_t>(y) * static_cast<size_t>(dst_w);
            for (int x = 0; x < src_w; ++x) {
                float v = static_cast<float>(src_row[x]);
                c0[dst_off + x] = v;
                c1[dst_off + x] = v;
                c2[dst_off + x] = v;
            }
        }
        return;
    }

    // Bilinear resize into top-left [0..rw) x [0..rh).
    float scale_x = static_cast<float>(src_w) / static_cast<float>(rw);
    float scale_y = static_cast<float>(src_h) / static_cast<float>(rh);
    for (int y = 0; y < rh; ++y) {
        float sy = (static_cast<float>(y) + 0.5f) * scale_y - 0.5f;
        int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, src_h - 1);
        int y1 = std::min(y0 + 1, src_h - 1);
        float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);
        size_t dst_off = static_cast<size_t>(y) * static_cast<size_t>(dst_w);

        for (int x = 0; x < rw; ++x) {
            float sx = (static_cast<float>(x) + 0.5f) * scale_x - 0.5f;
            int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, src_w - 1);
            int x1 = std::min(x0 + 1, src_w - 1);
            float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);

            float v00 = static_cast<float>(gray[static_cast<size_t>(y0) * src_w + x0]);
            float v10 = static_cast<float>(gray[static_cast<size_t>(y0) * src_w + x1]);
            float v01 = static_cast<float>(gray[static_cast<size_t>(y1) * src_w + x0]);
            float v11 = static_cast<float>(gray[static_cast<size_t>(y1) * src_w + x1]);

            float val = (v00 * (1.0f - fx) + v10 * fx) * (1.0f - fy) +
                        (v01 * (1.0f - fx) + v11 * fx) * fy;
            c0[dst_off + x] = val;
            c1[dst_off + x] = val;
            c2[dst_off + x] = val;
        }
    }
}

}  // namespace

struct VisionEngine::Impl {
    Ort::Env env{ORT_LOGGING_LEVEL_ERROR, "omarchy-face-auth"};
    std::unique_ptr<Ort::Session> yunet;
    std::unique_ptr<Ort::Session> sface;
    int yunet_in_h = 640;
    int yunet_in_w = 640;
    bool loaded = false;
};

VisionEngine::VisionEngine() : impl_(std::make_unique<Impl>()) {}
VisionEngine::~VisionEngine() = default;

bool VisionEngine::is_loaded() const {
    return impl_ && impl_->loaded;
}

bool VisionEngine::load_models(const std::filesystem::path& models_dir, std::string& error) {
    auto yunet_path = models_dir / "face_detection_yunet_2023mar.onnx";
    auto sface_path = models_dir / "face_recognition_sface_2021dec.onnx";

    std::error_code ec;
    if (!std::filesystem::is_regular_file(yunet_path, ec)) {
        error = "YuNet model not found: " + yunet_path.string();
        return false;
    }
    if (!std::filesystem::is_regular_file(sface_path, ec)) {
        error = "SFace model not found: " + sface_path.string();
        return false;
    }

    try {
        Ort::SessionOptions opts;
        opts.SetIntraOpNumThreads(2);
        opts.SetInterOpNumThreads(1);
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

        auto y_sess = std::make_unique<Ort::Session>(impl_->env, yunet_path.c_str(), opts);
        auto s_sess = std::make_unique<Ort::Session>(impl_->env, sface_path.c_str(), opts);

        // Inspect YuNet input dimensions (face_detection_yunet_2023mar.onnx uses [1, 3, 640, 640]).
        auto y_type = y_sess->GetInputTypeInfo(0);
        auto y_shape = y_type.GetTensorTypeAndShapeInfo().GetShape();
        if (y_shape.size() != 4 || y_shape[1] != 3) {
            error = "unexpected YuNet input tensor shape";
            return false;
        }
        impl_->yunet_in_h = (y_shape[2] > 0) ? static_cast<int>(y_shape[2]) : 640;
        impl_->yunet_in_w = (y_shape[3] > 0) ? static_cast<int>(y_shape[3]) : 640;

        // Verify SFace input/output dimensions ([1, 3, 112, 112] -> [1, 128]).
        auto s_in_type = s_sess->GetInputTypeInfo(0);
        auto s_in_shape = s_in_type.GetTensorTypeAndShapeInfo().GetShape();
        auto s_out_type = s_sess->GetOutputTypeInfo(0);
        auto s_out_shape = s_out_type.GetTensorTypeAndShapeInfo().GetShape();
        if (s_in_shape.size() != 4 || s_in_shape[1] != 3 ||
            s_in_shape[2] != kAlignedFaceSize || s_in_shape[3] != kAlignedFaceSize) {
            error = "unexpected SFace input tensor shape";
            return false;
        }
        if (s_out_shape.size() != 2 || s_out_shape[1] != static_cast<int64_t>(kEmbeddingDim)) {
            error = "unexpected SFace output tensor shape";
            return false;
        }

        impl_->yunet = std::move(y_sess);
        impl_->sface = std::move(s_sess);
        impl_->loaded = true;
        return true;
    } catch (const Ort::Exception& ex) {
        error = std::string("ONNX Runtime load error: ") + ex.what();
        impl_->loaded = false;
        return false;
    }
}

bool VisionEngine::detect_faces(const std::vector<uint8_t>& gray,
                                int width,
                                int height,
                                std::vector<FaceBox>& faces,
                                std::string& error,
                                float score_threshold,
                                float* out_max_raw_score) const {
    faces.clear();
    if (out_max_raw_score) *out_max_raw_score = 0.0f;
    if (!is_loaded()) {
        error = "vision models not loaded";
        return false;
    }
    if (width <= 0 || height <= 0 ||
        gray.size() != static_cast<size_t>(width) * static_cast<size_t>(height)) {
        error = "invalid grayscale input buffer";
        return false;
    }

    try {
        const int in_w = impl_->yunet_in_w;
        const int in_h = impl_->yunet_in_h;
        std::vector<float> input_tensor_data;
        float scale = 1.0f;
        resize_letterbox_to_nchw3(gray, width, height, in_w, in_h, input_tensor_data, scale);

        std::array<int64_t, 4> in_shape = {1, 3, in_h, in_w};
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value in_tensor = Ort::Value::CreateTensor<float>(
            mem, input_tensor_data.data(), input_tensor_data.size(),
            in_shape.data(), in_shape.size());

        static constexpr const char* kInputNames[] = {"input"};
        static constexpr const char* kOutputNames[] = {
            "cls_8", "cls_16", "cls_32",
            "obj_8", "obj_16", "obj_32",
            "bbox_8", "bbox_16", "bbox_32",
            "kps_8", "kps_16", "kps_32",
        };

        auto outputs = impl_->yunet->Run(Ort::RunOptions{nullptr},
                                         kInputNames, &in_tensor, 1,
                                         kOutputNames, 12);

        static constexpr std::array<int, 3> kStrides = {8, 16, 32};
        std::vector<FaceBox> candidates;
        const float inv_scale = 1.0f / scale;
        float max_raw_score = 0.0f;

        for (size_t s_idx = 0; s_idx < kStrides.size(); ++s_idx) {
            const int stride = kStrides[s_idx];
            const int cols = in_w / stride;
            const int rows = in_h / stride;
            const size_t expected_cells = static_cast<size_t>(rows) * static_cast<size_t>(cols);

            const float* cls = outputs[s_idx].GetTensorData<float>();
            const float* obj = outputs[3 + s_idx].GetTensorData<float>();
            const float* bbox = outputs[6 + s_idx].GetTensorData<float>();
            const float* kps = outputs[9 + s_idx].GetTensorData<float>();

            auto cls_count = outputs[s_idx].GetTensorTypeAndShapeInfo().GetElementCount();
            auto obj_count = outputs[3 + s_idx].GetTensorTypeAndShapeInfo().GetElementCount();
            auto bbox_count = outputs[6 + s_idx].GetTensorTypeAndShapeInfo().GetElementCount();
            auto kps_count = outputs[9 + s_idx].GetTensorTypeAndShapeInfo().GetElementCount();
            if (cls_count < expected_cells || obj_count < expected_cells ||
                bbox_count < expected_cells * 4 || kps_count < expected_cells * 10) {
                error = "YuNet output size mismatch";
                return false;
            }

            for (int r = 0; r < rows; ++r) {
                for (int c = 0; c < cols; ++c) {
                    size_t idx = static_cast<size_t>(r) * static_cast<size_t>(cols) +
                                 static_cast<size_t>(c);
                    float cs = std::clamp(cls[idx], 0.0f, 1.0f);
                    float os = std::clamp(obj[idx], 0.0f, 1.0f);
                    float score = std::sqrt(cs * os);
                    if (score > max_raw_score) max_raw_score = score;
                    if (score < score_threshold) continue;

                    float cx = (static_cast<float>(c) + bbox[idx * 4 + 0]) * static_cast<float>(stride);
                    float cy = (static_cast<float>(r) + bbox[idx * 4 + 1]) * static_cast<float>(stride);
                    float bw = std::exp(bbox[idx * 4 + 2]) * static_cast<float>(stride);
                    float bh = std::exp(bbox[idx * 4 + 3]) * static_cast<float>(stride);

                    float x1 = (cx - bw * 0.5f) * inv_scale;
                    float y1 = (cy - bh * 0.5f) * inv_scale;
                    float x2 = (cx + bw * 0.5f) * inv_scale;
                    float y2 = (cy + bh * 0.5f) * inv_scale;

                    x1 = std::clamp(x1, 0.0f, static_cast<float>(width));
                    y1 = std::clamp(y1, 0.0f, static_cast<float>(height));
                    x2 = std::clamp(x2, 0.0f, static_cast<float>(width));
                    y2 = std::clamp(y2, 0.0f, static_cast<float>(height));
                    if (x2 <= x1 || y2 <= y1) continue;

                    FaceBox fb{};
                    fb.x = x1;
                    fb.y = y1;
                    fb.w = x2 - x1;
                    fb.h = y2 - y1;
                    fb.score = score;

                    for (size_t k = 0; k < 5; ++k) {
                        float lx = (static_cast<float>(c) + kps[idx * 10 + 2 * k + 0]) *
                                   static_cast<float>(stride) * inv_scale;
                        float ly = (static_cast<float>(r) + kps[idx * 10 + 2 * k + 1]) *
                                   static_cast<float>(stride) * inv_scale;
                        fb.landmarks[k] = {
                            std::clamp(lx, 0.0f, static_cast<float>(width)),
                            std::clamp(ly, 0.0f, static_cast<float>(height)),
                        };
                    }
                    candidates.push_back(fb);
                }
            }
        }

        if (out_max_raw_score) *out_max_raw_score = max_raw_score;
        faces = apply_nms(std::move(candidates), kDefaultNmsIouThreshold);
        return true;
    } catch (const Ort::Exception& ex) {
        error = std::string("YuNet inference error: ") + ex.what();
        return false;
    }
}

bool VisionEngine::extract_embedding_aligned(const std::vector<uint8_t>& aligned_112,
                                             Embedding& embedding,
                                             std::string& error) const {
    if (!is_loaded()) {
        error = "vision models not loaded";
        return false;
    }
    constexpr size_t kPlane = static_cast<size_t>(kAlignedFaceSize) * static_cast<size_t>(kAlignedFaceSize);
    if (aligned_112.size() != kPlane) {
        error = "aligned face image must be 112x112";
        return false;
    }

    try {
        // SFace ONNX graph internally normalizes input via (x - 127.5) * 0.0078125,
        // so pass float32 pixel intensities directly in [0.0, 255.0].
        std::vector<float> input_data(3 * kPlane);
        float* c0 = input_data.data();
        float* c1 = c0 + kPlane;
        float* c2 = c1 + kPlane;
        for (size_t i = 0; i < kPlane; ++i) {
            float v = static_cast<float>(aligned_112[i]);
            c0[i] = v;
            c1[i] = v;
            c2[i] = v;
        }

        std::array<int64_t, 4> in_shape = {1, 3, kAlignedFaceSize, kAlignedFaceSize};
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value in_tensor = Ort::Value::CreateTensor<float>(
            mem, input_data.data(), input_data.size(),
            in_shape.data(), in_shape.size());

        static constexpr const char* kInputNames[] = {"data"};
        static constexpr const char* kOutputNames[] = {"fc1"};

        auto outputs = impl_->sface->Run(Ort::RunOptions{nullptr},
                                         kInputNames, &in_tensor, 1,
                                         kOutputNames, 1);

        const float* out_ptr = outputs[0].GetTensorData<float>();
        auto out_count = outputs[0].GetTensorTypeAndShapeInfo().GetElementCount();
        if (out_count != kEmbeddingDim) {
            error = "SFace output dimension mismatch";
            return false;
        }

        std::memcpy(embedding.data(), out_ptr, kEmbeddingDim * sizeof(float));
        float norm = l2_normalize(embedding);
        if (norm <= 1e-6f || !std::isfinite(norm)) {
            error = "degenerate SFace embedding";
            return false;
        }
        return true;
    } catch (const Ort::Exception& ex) {
        error = std::string("SFace inference error: ") + ex.what();
        return false;
    }
}

bool VisionEngine::extract_embedding(const std::vector<uint8_t>& gray,
                                     int width,
                                     int height,
                                     const FaceBox& face,
                                     Embedding& embedding,
                                     std::string& error) const {
    Affine2x3 m = estimate_similarity_2d(face.landmarks, sface_reference_landmarks());
    if (!m.valid) {
        error = "failed to estimate similarity alignment transform";
        return false;
    }
    std::vector<uint8_t> aligned;
    if (!warp_affine_bilinear_u8(gray, width, height, m, aligned, kAlignedFaceSize, kAlignedFaceSize)) {
        error = "failed to warp aligned face crop";
        return false;
    }
    return extract_embedding_aligned(aligned, embedding, error);
}

}  // namespace omarchy::face
