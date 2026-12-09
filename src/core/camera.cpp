#include "core/camera.hpp"

#include <linux/media-bus-format.h>
#include <linux/media.h>
#include <linux/v4l2-controls.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fstream>
#include <unordered_map>

#ifndef V4L2_CID_FLASH_STROBE_OE
#define V4L2_CID_FLASH_STROBE_OE 0x009c090e
#endif

static_assert(V4L2_CID_FLASH_STROBE_OE == omarchy::face::kFlashStrobeOeCid,
              "V4L2_CID_FLASH_STROBE_OE must equal 0x009c090e");

namespace omarchy::face {

const char* camera_status_string(CameraStatus status) {
    switch (status) {
        case CameraStatus::Ok: return "ok";
        case CameraStatus::NotFound: return "camera_not_found";
        case CameraStatus::StrobeUnavailable: return "strobe_unavailable";
        case CameraStatus::Busy: return "camera_busy";
        case CameraStatus::PermissionDenied: return "permission_denied";
        case CameraStatus::Timeout: return "timeout";
        case CameraStatus::Cancelled: return "cancelled";
        case CameraStatus::IoError: return "camera_io_error";
    }
    return "unknown";
}

int compute_next_exposure(int current_exposure, double measured_p95, double clipped_fraction) {
    int cur = std::clamp(current_exposure, kMinExposure, kMaxExposure);
    if (clipped_fraction >= 0.20) {
        // Aggressive step down when highlights are clipping heavily.
        int reduced = static_cast<int>(std::lround(static_cast<double>(cur) * 0.65));
        return std::clamp(reduced, kMinExposure, kMaxExposure);
    }
    if (measured_p95 >= kAeTargetMinP95 && measured_p95 <= kAeTargetMaxP95) {
        return cur;
    }
    double denom = std::max(measured_p95, 25.0);
    double ratio = kAeTargetMidP95 / denom;
    // Limit single-step jump to [0.5x, 2.2x] for stability.
    ratio = std::clamp(ratio, 0.5, 2.2);
    int next = static_cast<int>(std::lround(static_cast<double>(cur) * ratio));
    return std::clamp(next, kMinExposure, kMaxExposure);
}

namespace {

int xioctl(int fd, unsigned long request, void* arg) {
    int r = 0;
    do {
        r = ::ioctl(fd, request, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

std::string errno_str(int err) {
    return std::strerror(err);
}

std::optional<std::string> resolve_devnode_from_sysfs(uint32_t major, uint32_t minor) {
    std::string path = "/sys/dev/char/" + std::to_string(major) + ":" + std::to_string(minor) + "/uevent";
    std::ifstream f(path);
    if (!f.is_open()) return std::nullopt;
    std::string line;
    constexpr std::string_view kPrefix = "DEVNAME=";
    while (std::getline(f, line)) {
        if (line.rfind(kPrefix, 0) == 0) {
            std::string dev = line.substr(kPrefix.size());
            if (!dev.empty()) {
                return "/dev/" + dev;
            }
        }
    }
    return std::nullopt;
}

bool contains_ci(std::string_view hay, std::string_view needle) {
    if (needle.empty() || hay.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            unsigned char a = static_cast<unsigned char>(hay[i + j]);
            unsigned char b = static_cast<unsigned char>(needle[j]);
            if (std::tolower(a) != std::tolower(b)) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

bool query_ctrl_exists(int fd, uint32_t cid) {
    v4l2_queryctrl qctrl{};
    qctrl.id = cid;
    return xioctl(fd, VIDIOC_QUERYCTRL, &qctrl) == 0;
}

bool set_ctrl(int fd, uint32_t cid, int32_t value, int& out_errno) {
    v4l2_control ctrl{};
    ctrl.id = cid;
    ctrl.value = value;
    if (xioctl(fd, VIDIOC_S_CTRL, &ctrl) != 0) {
        out_errno = errno;
        return false;
    }
    out_errno = 0;
    return true;
}

bool set_subdev_format(int fd, uint32_t pad, uint32_t width, uint32_t height, uint32_t code, int& out_errno) {
    v4l2_subdev_format fmt{};
    fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    fmt.pad = pad;
    fmt.format.width = width;
    fmt.format.height = height;
    fmt.format.code = code;
    fmt.format.field = V4L2_FIELD_NONE;
    if (xioctl(fd, VIDIOC_SUBDEV_S_FMT, &fmt) != 0) {
        out_errno = errno;
        return false;
    }
    if (fmt.format.width != width || fmt.format.height != height || fmt.format.code != code) {
        out_errno = EINVAL;
        return false;
    }
    out_errno = 0;
    return true;
}

bool setup_media_link(int media_fd,
                      uint32_t src_entity,
                      uint32_t src_pad,
                      uint32_t sink_entity,
                      uint32_t sink_pad,
                      uint32_t flags,
                      int& out_errno) {
    media_link_desc link{};
    link.source.entity = src_entity;
    link.source.index = static_cast<uint16_t>(src_pad);
    link.source.flags = MEDIA_PAD_FL_SOURCE;
    link.sink.entity = sink_entity;
    link.sink.index = static_cast<uint16_t>(sink_pad);
    link.sink.flags = MEDIA_PAD_FL_SINK;
    link.flags = flags;
    if (xioctl(media_fd, MEDIA_IOC_SETUP_LINK, &link) != 0) {
        out_errno = errno;
        return false;
    }
    out_errno = 0;
    return true;
}

IrCameraProbe probe_media_device(const std::string& media_path) {
    IrCameraProbe res{};
    int fd = ::open(media_path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        if (errno == EACCES || errno == EPERM) {
            res.status = CameraStatus::PermissionDenied;
            res.message = "permission denied opening " + media_path;
        } else {
            res.status = CameraStatus::NotFound;
            res.message = "cannot open " + media_path + ": " + errno_str(errno);
        }
        return res;
    }

    struct FdCloser {
        int fd;
        ~FdCloser() {
            if (fd >= 0) ::close(fd);
        }
    } closer{fd};

    media_v2_topology topo{};
    if (xioctl(fd, MEDIA_IOC_G_TOPOLOGY, &topo) != 0) {
        res.status = CameraStatus::IoError;
        res.message = "MEDIA_IOC_G_TOPOLOGY (size query) failed on " + media_path + ": " + errno_str(errno);
        return res;
    }

    std::vector<media_v2_entity> entities(topo.num_entities);
    std::vector<media_v2_interface> interfaces(topo.num_interfaces);
    std::vector<media_v2_pad> pads(topo.num_pads);
    std::vector<media_v2_link> links(topo.num_links);

    topo.ptr_entities = reinterpret_cast<uintptr_t>(entities.data());
    topo.ptr_interfaces = reinterpret_cast<uintptr_t>(interfaces.data());
    topo.ptr_pads = reinterpret_cast<uintptr_t>(pads.data());
    topo.ptr_links = reinterpret_cast<uintptr_t>(links.data());

    if (xioctl(fd, MEDIA_IOC_G_TOPOLOGY, &topo) != 0) {
        res.status = CameraStatus::IoError;
        res.message = "MEDIA_IOC_G_TOPOLOGY failed on " + media_path + ": " + errno_str(errno);
        return res;
    }

    std::unordered_map<uint32_t, const media_v2_entity*> entity_by_id;
    for (const auto& e : entities) entity_by_id[e.id] = &e;

    std::unordered_map<uint32_t, const media_v2_interface*> intf_by_id;
    for (const auto& i : interfaces) intf_by_id[i.id] = &i;

    std::unordered_map<uint32_t, const media_v2_pad*> pad_by_id;
    for (const auto& p : pads) pad_by_id[p.id] = &p;

    // Map entity_id -> /dev/... path via interface links.
    std::unordered_map<uint32_t, std::string> dev_by_entity;
    for (const auto& l : links) {
        if ((l.flags & MEDIA_LNK_FL_LINK_TYPE) == MEDIA_LNK_FL_INTERFACE_LINK) {
            auto it_intf = intf_by_id.find(l.source_id);
            if (it_intf != intf_by_id.end()) {
                auto dev = resolve_devnode_from_sysfs(it_intf->second->devnode.major,
                                                      it_intf->second->devnode.minor);
                if (dev.has_value()) {
                    dev_by_entity[l.sink_id] = *dev;
                }
            }
        }
    }

    // Find ov7251 -> ipu3-csi2 -> ipu3-cio2 chain.
    for (const auto& e : entities) {
        std::string ename(e.name, ::strnlen(e.name, sizeof(e.name)));
        if (!contains_ci(ename, "ov7251")) continue;

        for (const auto& l1 : links) {
            if ((l1.flags & MEDIA_LNK_FL_LINK_TYPE) != MEDIA_LNK_FL_DATA_LINK) continue;
            auto it_sp1 = pad_by_id.find(l1.source_id);
            auto it_dp1 = pad_by_id.find(l1.sink_id);
            if (it_sp1 == pad_by_id.end() || it_dp1 == pad_by_id.end()) continue;
            if (it_sp1->second->entity_id != e.id) continue;

            auto it_csi2 = entity_by_id.find(it_dp1->second->entity_id);
            if (it_csi2 == entity_by_id.end()) continue;
            std::string csi2_name(it_csi2->second->name,
                                  ::strnlen(it_csi2->second->name, sizeof(it_csi2->second->name)));
            if (!contains_ci(csi2_name, "ipu3-csi2")) continue;

            // Now find ipu3-csi2 -> ipu3-cio2 capture link.
            for (const auto& l2 : links) {
                if ((l2.flags & MEDIA_LNK_FL_LINK_TYPE) != MEDIA_LNK_FL_DATA_LINK) continue;
                auto it_sp2 = pad_by_id.find(l2.source_id);
                auto it_dp2 = pad_by_id.find(l2.sink_id);
                if (it_sp2 == pad_by_id.end() || it_dp2 == pad_by_id.end()) continue;
                if (it_sp2->second->entity_id != it_csi2->second->id) continue;

                auto it_cio2 = entity_by_id.find(it_dp2->second->entity_id);
                if (it_cio2 == entity_by_id.end()) continue;
                std::string cio2_name(it_cio2->second->name,
                                      ::strnlen(it_cio2->second->name, sizeof(it_cio2->second->name)));
                if (!contains_ci(cio2_name, "ipu3-cio2")) continue;

                auto it_sdev = dev_by_entity.find(e.id);
                auto it_cdev = dev_by_entity.find(it_csi2->second->id);
                auto it_vdev = dev_by_entity.find(it_cio2->second->id);
                if (it_sdev == dev_by_entity.end() ||
                    it_cdev == dev_by_entity.end() ||
                    it_vdev == dev_by_entity.end()) {
                    continue;
                }

                res.topology.media_dev = media_path;
                res.topology.sensor_dev = it_sdev->second;
                res.topology.csi2_dev = it_cdev->second;
                res.topology.capture_dev = it_vdev->second;
                res.topology.sensor_name = ename;
                res.topology.csi2_name = csi2_name;
                res.topology.capture_name = cio2_name;
                res.topology.sensor_entity_id = e.id;
                res.topology.sensor_src_pad = it_sp1->second->index;
                res.topology.csi2_entity_id = it_csi2->second->id;
                res.topology.csi2_sink_pad = it_dp1->second->index;
                res.topology.csi2_src_pad = it_sp2->second->index;
                res.topology.capture_entity_id = it_cio2->second->id;
                res.topology.capture_sink_pad = it_dp2->second->index;
                res.topology.link_initially_enabled = (l1.flags & MEDIA_LNK_FL_ENABLED) != 0;

                // Verify V4L2_CID_FLASH_STROBE_OE on ov7251 subdev.
                int sfd = ::open(res.topology.sensor_dev.c_str(), O_RDWR | O_CLOEXEC);
                if (sfd < 0) {
                    if (errno == EACCES || errno == EPERM) {
                        res.status = CameraStatus::PermissionDenied;
                        res.message = "permission denied opening " + res.topology.sensor_dev;
                    } else {
                        res.status = CameraStatus::IoError;
                        res.message = "failed to open " + res.topology.sensor_dev + ": " + errno_str(errno);
                    }
                    return res;
                }
                bool has_strobe = query_ctrl_exists(sfd, kFlashStrobeOeCid);
                ::close(sfd);

                res.topology.strobe_available = has_strobe;
                if (!has_strobe) {
                    res.status = CameraStatus::StrobeUnavailable;
                    res.message = "V4L2_CID_FLASH_STROBE_OE (0x009c090e) not exposed by " +
                                  res.topology.sensor_dev;
                    return res;
                }

                res.status = CameraStatus::Ok;
                res.message = "ok";
                return res;
            }
        }
    }

    res.status = CameraStatus::NotFound;
    res.message = "ov7251/ipu3-csi2/ipu3-cio2 pipeline not found on " + media_path;
    return res;
}

}  // namespace

IrCameraProbe probe_ir_camera() {
    IrCameraProbe last{};
    bool saw_perm_denied = false;
    std::string perm_msg;

    for (int i = 0; i <= 3; ++i) {
        std::string media_path = "/dev/media" + std::to_string(i);
        IrCameraProbe p = probe_media_device(media_path);
        if (p.status == CameraStatus::Ok || p.status == CameraStatus::StrobeUnavailable) {
            return p;
        }
        if (p.status == CameraStatus::PermissionDenied) {
            saw_perm_denied = true;
            perm_msg = p.message;
        }
        last = std::move(p);
    }

    if (saw_perm_denied) {
        last.status = CameraStatus::PermissionDenied;
        last.message = perm_msg;
        return last;
    }

    last.status = CameraStatus::NotFound;
    last.message = "ov7251 IR camera pipeline not found on /dev/media0..3";
    return last;
}

IrCameraSession::~IrCameraSession() {
    close();
}

void IrCameraSession::close() noexcept {
    if (streaming_ && capture_fd_ >= 0) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        xioctl(capture_fd_, VIDIOC_STREAMOFF, &type);
        streaming_ = false;
    }

    for (auto& buf : buffers_) {
        if (buf.addr && buf.addr != MAP_FAILED) {
            ::munmap(buf.addr, buf.length);
        }
    }
    buffers_.clear();

    if (reqbufs_allocated_ && capture_fd_ >= 0) {
        v4l2_requestbuffers req{};
        req.count = 0;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        req.memory = V4L2_MEMORY_MMAP;
        xioctl(capture_fd_, VIDIOC_REQBUFS, &req);
        reqbufs_allocated_ = false;
    }

    if (sensor_configured_ && sensor_fd_ >= 0) {
        int err = 0;
        set_ctrl(sensor_fd_, kFlashStrobeOeCid, 0, err);
        set_ctrl(sensor_fd_, V4L2_CID_EXPOSURE, kRestoreExposure, err);
        set_ctrl(sensor_fd_, V4L2_CID_ANALOGUE_GAIN, kDefaultAnalogueGain, err);
        sensor_configured_ = false;
    }

    if (link_enabled_by_us_ && media_fd_ >= 0) {
        int err = 0;
        setup_media_link(media_fd_,
                         topo_.sensor_entity_id,
                         topo_.sensor_src_pad,
                         topo_.csi2_entity_id,
                         topo_.csi2_sink_pad,
                         0,
                         err);
        link_enabled_by_us_ = false;
    }

    if (flocked_ && capture_fd_ >= 0) {
        ::flock(capture_fd_, LOCK_UN);
        flocked_ = false;
    }

    auto close_fd = [](int& fd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    };
    close_fd(capture_fd_);
    close_fd(csi2_fd_);
    close_fd(sensor_fd_);
    close_fd(media_fd_);

    width_ = kDefaultFrameWidth;
    height_ = kDefaultFrameHeight;
    bytesperline_ = 0;
    has_pending_frame_ = false;
    pending_frame_.clear();
    pending_stats_ = {};
    pending_seq_ = 0;
}

CameraStatus IrCameraSession::open(const CaptureOptions& opts, std::string& error) {
    close();
    stats_ = {};

    IrCameraProbe probe = probe_ir_camera();
    if (probe.status != CameraStatus::Ok) {
        error = probe.message;
        return probe.status;
    }
    topo_ = probe.topology;

    // Open capture device first and acquire non-blocking exclusive flock before mutating any pipeline state.
    capture_fd_ = ::open(topo_.capture_dev.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (capture_fd_ < 0) {
        CameraStatus st = (errno == EBUSY) ? CameraStatus::Busy
                        : (errno == EACCES || errno == EPERM) ? CameraStatus::PermissionDenied
                        : CameraStatus::IoError;
        error = "failed to open capture device " + topo_.capture_dev + ": " + errno_str(errno);
        close();
        return st;
    }

    if (::flock(capture_fd_, LOCK_EX | LOCK_NB) != 0) {
        int err = errno;
        error = "camera capture device busy (" + topo_.capture_dev + "): " + errno_str(err);
        close();
        return (err == EWOULDBLOCK || err == EAGAIN) ? CameraStatus::Busy : CameraStatus::IoError;
    }
    flocked_ = true;

    // Probe contention on capture node before touching media links or sensor controls.
    v4l2_format cap_fmt{};
    cap_fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cap_fmt.fmt.pix_mp.width = width_;
    cap_fmt.fmt.pix_mp.height = height_;
    cap_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_IPU3_Y10;
    cap_fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    cap_fmt.fmt.pix_mp.num_planes = 1;
    if (xioctl(capture_fd_, VIDIOC_S_FMT, &cap_fmt) != 0) {
        int err = errno;
        error = "VIDIOC_S_FMT failed on " + topo_.capture_dev + ": " + errno_str(err);
        close();
        return (err == EBUSY) ? CameraStatus::Busy : CameraStatus::IoError;
    }
    if (cap_fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_IPU3_Y10) {
        error = "capture device did not accept V4L2_PIX_FMT_IPU3_Y10";
        close();
        return CameraStatus::IoError;
    }
    width_ = cap_fmt.fmt.pix_mp.width;
    height_ = cap_fmt.fmt.pix_mp.height;
    bytesperline_ = cap_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    if (bytesperline_ < ip3y_min_bytesperline(width_)) {
        error = "invalid bytesperline returned by driver";
        close();
        return CameraStatus::IoError;
    }

    // Request MMAP buffers early to confirm no other non-flocked V4L2 client owns the queue.
    v4l2_requestbuffers req{};
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(capture_fd_, VIDIOC_REQBUFS, &req) != 0) {
        int err = errno;
        error = "VIDIOC_REQBUFS failed: " + errno_str(err);
        close();
        return (err == EBUSY) ? CameraStatus::Busy : CameraStatus::IoError;
    }
    if (req.count < 2) {
        reqbufs_allocated_ = (req.count > 0);
        error = "driver allocated fewer than 2 capture buffers";
        close();
        return CameraStatus::IoError;
    }
    reqbufs_allocated_ = true;

    // Open media, sensor, and csi2 subdev nodes, checking each individually to preserve errno.
    auto open_node = [&](const std::string& path, int& out_fd, const char* label) -> CameraStatus {
        out_fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (out_fd < 0) {
            int err = errno;
            error = std::string("failed to open ") + label + " (" + path + "): " + errno_str(err);
            close();
            return (err == EACCES || err == EPERM) ? CameraStatus::PermissionDenied : CameraStatus::IoError;
        }
        return CameraStatus::Ok;
    };
    if (CameraStatus st = open_node(topo_.media_dev, media_fd_, "media device"); st != CameraStatus::Ok) {
        return st;
    }
    if (CameraStatus st = open_node(topo_.sensor_dev, sensor_fd_, "sensor subdev"); st != CameraStatus::Ok) {
        return st;
    }
    if (CameraStatus st = open_node(topo_.csi2_dev, csi2_fd_, "csi2 subdev"); st != CameraStatus::Ok) {
        return st;
    }

    int err = 0;
    if (!set_subdev_format(sensor_fd_, topo_.sensor_src_pad, width_, height_, MEDIA_BUS_FMT_Y10_1X10, err)) {
        error = "VIDIOC_SUBDEV_S_FMT failed on sensor: " + errno_str(err);
        close();
        return (err == EBUSY) ? CameraStatus::Busy : CameraStatus::IoError;
    }
    if (!set_subdev_format(csi2_fd_, topo_.csi2_sink_pad, width_, height_, MEDIA_BUS_FMT_Y10_1X10, err) ||
        !set_subdev_format(csi2_fd_, topo_.csi2_src_pad, width_, height_, MEDIA_BUS_FMT_Y10_1X10, err)) {
        error = "VIDIOC_SUBDEV_S_FMT failed on ipu3-csi2: " + errno_str(err);
        close();
        return (err == EBUSY) ? CameraStatus::Busy : CameraStatus::IoError;
    }

    if (!setup_media_link(media_fd_,
                          topo_.sensor_entity_id,
                          topo_.sensor_src_pad,
                          topo_.csi2_entity_id,
                          topo_.csi2_sink_pad,
                          MEDIA_LNK_FL_ENABLED,
                          err)) {
        error = "MEDIA_IOC_SETUP_LINK enable failed: " + errno_str(err);
        close();
        return (err == EBUSY) ? CameraStatus::Busy : CameraStatus::IoError;
    }
    link_enabled_by_us_ = true;

    // Configure initial exposure, gain, and strobe output enable.
    current_exposure_ = std::clamp(opts.initial_exposure, kMinExposure, kMaxExposure);
    analogue_gain_ = opts.analogue_gain;
    ae_steps_remaining_ = std::max(0, opts.max_ae_steps);
    warmup_frames_remaining_ = 2;

    sensor_configured_ = true;
    if (!set_ctrl(sensor_fd_, V4L2_CID_EXPOSURE, current_exposure_, err) ||
        !set_ctrl(sensor_fd_, V4L2_CID_ANALOGUE_GAIN, analogue_gain_, err) ||
        !set_ctrl(sensor_fd_, kFlashStrobeOeCid, 1, err)) {
        error = "failed to configure ov7251 exposure/gain/strobe controls: " + errno_str(err);
        close();
        return CameraStatus::IoError;
    }

    // Mmap and queue buffers.
    buffers_.resize(req.count);
    for (uint32_t i = 0; i < req.count; ++i) {
        v4l2_plane planes[1]{};
        v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = 1;
        buf.m.planes = planes;

        if (xioctl(capture_fd_, VIDIOC_QUERYBUF, &buf) != 0) {
            error = "VIDIOC_QUERYBUF failed: " + errno_str(errno);
            close();
            return CameraStatus::IoError;
        }
        void* ptr = ::mmap(nullptr, planes[0].length, PROT_READ | PROT_WRITE, MAP_SHARED,
                           capture_fd_, static_cast<off_t>(planes[0].m.mem_offset));
        if (ptr == MAP_FAILED) {
            error = "mmap failed: " + errno_str(errno);
            close();
            return CameraStatus::IoError;
        }
        buffers_[i] = MmapBuffer{ptr, planes[0].length};

        if (xioctl(capture_fd_, VIDIOC_QBUF, &buf) != 0) {
            error = "VIDIOC_QBUF failed: " + errno_str(errno);
            close();
            return CameraStatus::IoError;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(capture_fd_, VIDIOC_STREAMON, &type) != 0) {
        int serr = errno;
        error = "VIDIOC_STREAMON failed: " + errno_str(serr);
        close();
        return (serr == EBUSY) ? CameraStatus::Busy : CameraStatus::IoError;
    }
    streaming_ = true;
    return CameraStatus::Ok;
}

bool IrCameraSession::maybe_adjust_exposure(double measured_p95, double clipped_fraction) {
    if (!streaming_ || sensor_fd_ < 0 || ae_steps_remaining_ <= 0) {
        return false;
    }
    int next_exp = compute_next_exposure(current_exposure_, measured_p95, clipped_fraction);
    if (std::abs(next_exp - current_exposure_) < 10) {
        return false;
    }
    int err = 0;
    if (!set_ctrl(sensor_fd_, V4L2_CID_EXPOSURE, next_exp, err)) {
        return false;
    }
    current_exposure_ = next_exp;
    --ae_steps_remaining_;
    // Drain all 4 MMAP ring buffers so stale pre-AE frames are discarded.
    warmup_frames_remaining_ = 4;
    has_pending_frame_ = false;
    return true;
}

CameraStatus IrCameraSession::read_raw_frame(std::chrono::steady_clock::time_point deadline,
                                             const std::function<bool()>& is_cancelled,
                                             std::vector<uint16_t>& frame,
                                             uint64_t& sequence,
                                             std::string& error) {
    while (true) {
        if (is_cancelled && is_cancelled()) {
            error = "capture cancelled";
            return CameraStatus::Cancelled;
        }
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            error = "capture deadline exceeded";
            return CameraStatus::Timeout;
        }

        auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        int poll_ms = static_cast<int>(std::clamp<int64_t>(rem_ms, 1, 40));

        pollfd pfd{};
        pfd.fd = capture_fd_;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, poll_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            error = "poll failed: " + errno_str(errno);
            return CameraStatus::IoError;
        }
        if (pr == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            error = "capture device poll error";
            return CameraStatus::IoError;
        }

        v4l2_plane planes[1]{};
        v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.length = 1;
        buf.m.planes = planes;

        if (xioctl(capture_fd_, VIDIOC_DQBUF, &buf) != 0) {
            if (errno == EAGAIN) continue;
            error = "VIDIOC_DQBUF failed: " + errno_str(errno);
            return CameraStatus::IoError;
        }

        if ((buf.flags & V4L2_BUF_FLAG_ERROR) != 0 || planes[0].bytesused == 0) {
            ++stats_.error_buffers_skipped;
            // Re-queue corrupted or empty buffer and skip frame.
            if (xioctl(capture_fd_, VIDIOC_QBUF, &buf) != 0) {
                error = "VIDIOC_QBUF failed after error buffer: " + errno_str(errno);
                return CameraStatus::IoError;
            }
            continue;
        }

        bool unpacked = false;
        std::string unpack_err;
        if (buf.index < buffers_.size()) {
            size_t avail = std::min<size_t>(planes[0].bytesused, buffers_[buf.index].length);
            unpacked = unpack_ip3y(static_cast<const uint8_t*>(buffers_[buf.index].addr),
                                   avail,
                                   width_,
                                   height_,
                                   bytesperline_,
                                   frame,
                                   unpack_err);
        } else {
            unpack_err = "dequeued buffer index out of range";
        }
        sequence = buf.sequence;

        // Always re-queue the buffer immediately.
        if (xioctl(capture_fd_, VIDIOC_QBUF, &buf) != 0) {
            error = "VIDIOC_QBUF failed: " + errno_str(errno);
            return CameraStatus::IoError;
        }

        if (!unpacked) {
            error = "ip3y unpack failed: " + unpack_err;
            return CameraStatus::IoError;
        }
        ++stats_.frames_read;
        return CameraStatus::Ok;
    }
}

CameraStatus IrCameraSession::next_pair(std::chrono::steady_clock::time_point deadline,
                                        const std::function<bool()>& is_cancelled,
                                        IrFramePair& out_pair,
                                        std::string& error) {
    if (!streaming_) {
        error = "camera session is not open";
        return CameraStatus::IoError;
    }

    constexpr double kMinStrobeMeanDelta = 2.0;
    constexpr double kMinStrobeP95Delta = 15.0;

    while (true) {
        std::vector<uint16_t> curr;
        uint64_t seq = 0;
        CameraStatus st = read_raw_frame(deadline, is_cancelled, curr, seq, error);
        if (st != CameraStatus::Ok) {
            return st;
        }

        if (warmup_frames_remaining_ > 0) {
            --warmup_frames_remaining_;
            continue;
        }

        FrameStats curr_stats = compute_frame_stats(curr, width_, height_);

        if (!has_pending_frame_ || seq != pending_seq_ + 1) {
            if (has_pending_frame_ && seq != pending_seq_ + 1) {
                ++stats_.seq_gaps;
            }
            // Either no prior frame or a frame drop occurred; never pair non-adjacent frames.
            pending_frame_ = std::move(curr);
            pending_stats_ = curr_stats;
            pending_seq_ = seq;
            has_pending_frame_ = true;
            continue;
        }

        double mean_delta = std::abs(curr_stats.mean - pending_stats_.mean);
        double p95_delta = std::abs(curr_stats.p95 - pending_stats_.p95);
        if (mean_delta < kMinStrobeMeanDelta && p95_delta < kMinStrobeP95Delta) {
            ++stats_.low_delta_skips;
            // Strobe pattern hasn't cleanly alternated yet; shift sliding window forward.
            pending_frame_ = std::move(curr);
            pending_stats_ = curr_stats;
            pending_seq_ = seq;
            continue;
        }

        out_pair.width = width_;
        out_pair.height = height_;
        out_pair.exposure = current_exposure_;
        out_pair.sequence = seq;

        bool curr_is_lit = (curr_stats.mean != pending_stats_.mean)
                               ? (curr_stats.mean > pending_stats_.mean)
                               : (curr_stats.p95 > pending_stats_.p95);
        if (curr_is_lit) {
            out_pair.lit = std::move(curr);
            out_pair.dark = std::move(pending_frame_);
            out_pair.lit_stats = curr_stats;
            out_pair.dark_stats = pending_stats_;
        } else {
            out_pair.lit = std::move(pending_frame_);
            out_pair.dark = std::move(curr);
            out_pair.lit_stats = pending_stats_;
            out_pair.dark_stats = curr_stats;
        }
        has_pending_frame_ = false;

        std::string sub_err;
        if (!subtract_lit_dark(out_pair.lit, out_pair.dark, out_pair.diff, sub_err)) {
            error = sub_err;
            return CameraStatus::IoError;
        }
        out_pair.diff_stats = compute_frame_stats(out_pair.diff, width_, height_);
        ++stats_.pairs_emitted;
        return CameraStatus::Ok;
    }
}

}  // namespace omarchy::face
