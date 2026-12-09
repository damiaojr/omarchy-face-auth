#pragma once

#include "core/ip3y.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace omarchy::face {

inline constexpr uint32_t kFlashStrobeOeCid = 0x009c090eu;
inline constexpr int kDefaultInitialExposure = 450;
inline constexpr int kRestoreExposure = 504;
inline constexpr int kDefaultAnalogueGain = 16;
inline constexpr int kMinExposure = 60;
inline constexpr int kMaxExposure = 600;
inline constexpr double kAeTargetMinP95 = 450.0;
inline constexpr double kAeTargetMaxP95 = 700.0;
inline constexpr double kAeTargetMidP95 = 575.0;

enum class CameraStatus {
    Ok,
    NotFound,
    StrobeUnavailable,
    Busy,
    PermissionDenied,
    Timeout,
    Cancelled,
    IoError,
};

const char* camera_status_string(CameraStatus status);

struct IrCameraTopology {
    std::string media_dev;
    std::string sensor_dev;
    std::string csi2_dev;
    std::string capture_dev;

    std::string sensor_name;
    std::string csi2_name;
    std::string capture_name;

    uint32_t sensor_entity_id = 0;
    uint32_t sensor_src_pad = 0;
    uint32_t csi2_entity_id = 0;
    uint32_t csi2_sink_pad = 0;
    uint32_t csi2_src_pad = 0;
    uint32_t capture_entity_id = 0;
    uint32_t capture_sink_pad = 0;

    bool link_initially_enabled = false;
    bool strobe_available = false;
};

struct IrCameraProbe {
    CameraStatus status = CameraStatus::NotFound;
    std::string message;
    IrCameraTopology topology;
};

struct IrFramePair {
    uint32_t width = kDefaultFrameWidth;
    uint32_t height = kDefaultFrameHeight;
    std::vector<uint16_t> lit;
    std::vector<uint16_t> dark;
    std::vector<uint16_t> diff;
    FrameStats lit_stats;
    FrameStats dark_stats;
    FrameStats diff_stats;
    int exposure = kDefaultInitialExposure;
    uint64_t sequence = 0;
};

struct CaptureStats {
    uint64_t frames_read = 0;
    uint64_t error_buffers_skipped = 0;
    uint64_t seq_gaps = 0;
    uint64_t low_delta_skips = 0;
    uint64_t pairs_emitted = 0;
};

struct CaptureOptions {
    int initial_exposure = kDefaultInitialExposure;
    int analogue_gain = kDefaultAnalogueGain;
    int max_ae_steps = 3;
    std::chrono::milliseconds timeout{3000};
    std::function<bool()> is_cancelled;
};

// Pure auto-exposure controller step: computes next exposure in [60, 600]
// targeting lit p95 in [450, 700] DN and preventing 1023 highlight clipping.
int compute_next_exposure(int current_exposure, double measured_p95, double clipped_fraction);

// Discovers ov7251 -> ipu3-csi2 -> ipu3-cio2 across /dev/media0..3 without modifying state.
IrCameraProbe probe_ir_camera();

// RAII active-IR camera capture session.
// Always stops streaming, disables flash strobe (0), restores exposure=504 & gain=16,
// and disables the ov7251 -> ipu3-csi2 link on destruction, error, or cancellation.
class IrCameraSession {
public:
    IrCameraSession() = default;
    ~IrCameraSession();

    IrCameraSession(const IrCameraSession&) = delete;
    IrCameraSession& operator=(const IrCameraSession&) = delete;
    IrCameraSession(IrCameraSession&&) = delete;
    IrCameraSession& operator=(IrCameraSession&&) = delete;

    CameraStatus open(const CaptureOptions& opts, std::string& error);
    void close() noexcept;

    // Captures the next alternating (lit, dark) pair until deadline or cancellation.
    // If optional ROI stats feedback is provided via update_exposure(), AE adjusts cleanly.
    CameraStatus next_pair(std::chrono::steady_clock::time_point deadline,
                           const std::function<bool()>& is_cancelled,
                           IrFramePair& out_pair,
                           std::string& error);

    // Optional feedback from face ROI stats to steer auto-exposure toward 450..700 DN.
    bool maybe_adjust_exposure(double measured_p95, double clipped_fraction);

    int current_exposure() const { return current_exposure_; }
    const IrCameraTopology& topology() const { return topo_; }
    const CaptureStats& stats() const { return stats_; }

private:
    struct MmapBuffer {
        void* addr = nullptr;
        size_t length = 0;
    };

    CameraStatus read_raw_frame(std::chrono::steady_clock::time_point deadline,
                                const std::function<bool()>& is_cancelled,
                                std::vector<uint16_t>& frame,
                                uint64_t& sequence,
                                std::string& error);

    IrCameraTopology topo_{};
    int media_fd_ = -1;
    int sensor_fd_ = -1;
    int csi2_fd_ = -1;
    int capture_fd_ = -1;
    bool flocked_ = false;
    bool reqbufs_allocated_ = false;
    bool link_enabled_by_us_ = false;
    bool sensor_configured_ = false;
    bool streaming_ = false;

    uint32_t width_ = kDefaultFrameWidth;
    uint32_t height_ = kDefaultFrameHeight;
    uint32_t bytesperline_ = 0;
    std::vector<MmapBuffer> buffers_;

    int current_exposure_ = kDefaultInitialExposure;
    int analogue_gain_ = kDefaultAnalogueGain;
    int ae_steps_remaining_ = 3;
    int warmup_frames_remaining_ = 2;

    bool has_pending_frame_ = false;
    std::vector<uint16_t> pending_frame_;
    FrameStats pending_stats_{};
    uint64_t pending_seq_ = 0;
    CaptureStats stats_{};
};

}  // namespace omarchy::face
