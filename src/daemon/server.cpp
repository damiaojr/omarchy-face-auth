#include "daemon/server.hpp"

#include "core/lid.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace omarchy::face {

namespace {

JsonValue make_error(const std::string& status, const std::string& msg) {
    JsonValue resp = JsonValue::object();
    resp.set("ok", false);
    resp.set("status", status);
    resp.set("error", msg);
    return resp;
}

JsonValue last_auth_to_json(const std::optional<LastAuthRecord>& rec) {
    if (!rec.has_value()) return JsonValue(nullptr);
    JsonValue obj = JsonValue::object();
    obj.set("result", rec->result);
    obj.set("timestamp", rec->timestamp);
    obj.set("score", rec->score);
    obj.set("latency_ms", rec->latency_ms);
    return obj;
}

struct ScopedUmask {
    bool active = false;
    mode_t old_mask = 0;

    ScopedUmask(bool enable, mode_t mask) : active(enable) {
        if (active) {
            old_mask = ::umask(mask);
        }
    }
    ~ScopedUmask() {
        if (active) {
            ::umask(old_mask);
        }
    }
};

}  // namespace

FaceDaemonServer::FaceDaemonServer(DaemonOptions opts)
    : opts_(std::move(opts)),
      daemon_euid_(::geteuid()),
      store_(opts_.data_dir) {}

FaceDaemonServer::~FaceDaemonServer() {
    shutdown();
}

bool FaceDaemonServer::start(std::string& error) {
    if (daemon_euid_ == 0 && opts_.user_mode) {
        error = "--user-mode is forbidden when running as root";
        return false;
    }
    if (daemon_euid_ != 0 && !opts_.user_mode) {
        error = "daemon must run as root or with --user-mode when unprivileged";
        return false;
    }
    if (opts_.socket_path.empty() || opts_.socket_path.size() >= sizeof(sockaddr_un::sun_path)) {
        error = "invalid socket path";
        return false;
    }

    // Attempt to load ONNX models; if missing, daemon still starts so STATUS reports cleanly.
    if (!vision_.load_models(opts_.models_dir, models_error_)) {
        // Keep models_error_ for STATUS / VERIFY / ENROLL reporting.
    } else {
        models_error_.clear();
    }

    // In --user-mode, restrict umask to 0077 around socket directory creation & bind
    // so there is zero window where the socket is group/world accessible.
    {
        ScopedUmask umask_guard(opts_.user_mode, 0077);

        std::error_code ec;
        auto sock_parent = std::filesystem::path(opts_.socket_path).parent_path();
        if (!sock_parent.empty()) {
            std::filesystem::create_directories(sock_parent, ec);
            if (ec) {
                error = "failed to create socket directory " + sock_parent.string() + ": " + ec.message();
                return false;
            }
        }

        ::unlink(opts_.socket_path.c_str());

        listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) {
            error = std::string("socket() failed: ") + std::strerror(errno);
            return false;
        }

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, opts_.socket_path.c_str(), sizeof(addr.sun_path) - 1);

        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            error = "bind(" + opts_.socket_path + ") failed: " + std::strerror(errno);
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
    }

    // Root daemon exposes 0666 socket and enforces strict per-command authorization via SO_PEERCRED.
    // User-mode daemon restricts socket to 0600 (owner only).
    mode_t mode = opts_.user_mode ? 0600 : 0666;
    if (::chmod(opts_.socket_path.c_str(), mode) != 0) {
        error = "chmod(" + opts_.socket_path + ") failed: " + std::strerror(errno);
        shutdown();
        return false;
    }

    if (::listen(listen_fd_, 16) != 0) {
        error = std::string("listen() failed: ") + std::strerror(errno);
        shutdown();
        return false;
    }

    stop_requested_.store(false);
    running_.store(true);
    return true;
}

void FaceDaemonServer::request_stop() noexcept {
    stop_requested_.store(true);
}

void FaceDaemonServer::shutdown() noexcept {
    {
        std::lock_guard<std::mutex> lk(queue_mutex_);
        stop_requested_.store(true);
    }
    running_.store(false);
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        ::unlink(opts_.socket_path.c_str());
    }
    queue_cv_.notify_all();
    for (auto& w : workers_) {
        if (w.joinable()) {
            w.join();
        }
    }
    workers_.clear();

    std::lock_guard<std::mutex> lk(queue_mutex_);
    while (!client_queue_.empty()) {
        ::close(client_queue_.front());
        client_queue_.pop_front();
    }
}

void FaceDaemonServer::worker_loop() {
    while (true) {
        int cfd = -1;
        {
            std::unique_lock<std::mutex> lk(queue_mutex_);
            queue_cv_.wait(lk, [this]() {
                return stop_requested_.load() || !client_queue_.empty();
            });
            if (stop_requested_.load()) {
                return;
            }
            cfd = client_queue_.front();
            client_queue_.pop_front();
        }
        if (cfd >= 0) {
            handle_client(cfd);
            ::close(cfd);
        }
    }
}

void FaceDaemonServer::run() {
    workers_.reserve(kWorkerCount);
    for (size_t i = 0; i < kWorkerCount; ++i) {
        workers_.emplace_back([this]() { worker_loop(); });
    }

    const std::string busy_payload =
        serialize_json(make_error("server_busy", "too many concurrent clients")) + "\n";

    while (!stop_requested_.load() && listen_fd_ >= 0) {
        pollfd pfd{};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        if (pfd.revents & POLLIN) {
            while (!stop_requested_.load()) {
                int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
                if (cfd < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    if (errno == EINTR) continue;
                    break;
                }

                timeval snd_tv{};
                snd_tv.tv_sec = 5;
                snd_tv.tv_usec = 0;
                ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

                bool queued = false;
                {
                    std::lock_guard<std::mutex> lk(queue_mutex_);
                    if (client_queue_.size() < kMaxPendingClients) {
                        client_queue_.push_back(cfd);
                        queued = true;
                    }
                }
                if (queued) {
                    queue_cv_.notify_one();
                } else {
                    // Best-effort non-blocking reject so the accept loop can never stall.
                    (void)::send(cfd, busy_payload.data(), busy_payload.size(),
                                 MSG_NOSIGNAL | MSG_DONTWAIT);
                    ::close(cfd);
                }
            }
        }
    }
    shutdown();
}

void FaceDaemonServer::handle_client(int client_fd) {
    ucred cred{};
    socklen_t cred_len = sizeof(cred);
    if (::getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
        cred_len != sizeof(cred) ||
        cred.uid == static_cast<uid_t>(-1)) {
        std::string werr;
        auto resp = make_error("auth_error", "failed to query valid SO_PEERCRED");
        write_all_fd(client_fd, serialize_json(resp) + "\n", werr);
        return;
    }

    std::string line;
    std::string rerr;
    ReadLineStatus rst = read_line_with_limit(client_fd, kMaxRequestBytes, 5000,
                                              line, rerr, &stop_requested_);
    if (rst == ReadLineStatus::Eof || rst == ReadLineStatus::Cancelled) {
        return;
    }
    if (rst == ReadLineStatus::TooLarge) {
        std::string werr;
        auto resp = make_error("request_too_large", "request exceeds 16 KiB limit");
        write_all_fd(client_fd, serialize_json(resp) + "\n", werr);
        return;
    }
    if (rst != ReadLineStatus::Ok) {
        std::string werr;
        auto resp = make_error("read_error", rerr);
        write_all_fd(client_fd, serialize_json(resp) + "\n", werr);
        return;
    }

    JsonValue req;
    std::string perr;
    if (!parse_json(line, req, perr) || !req.is_object()) {
        std::string werr;
        auto resp = make_error("invalid_json", perr.empty() ? "request must be a JSON object" : perr);
        write_all_fd(client_fd, serialize_json(resp) + "\n", werr);
        return;
    }

    JsonValue resp = dispatch_request(client_fd, cred.uid, req);
    std::string werr;
    write_all_fd(client_fd, serialize_json(resp) + "\n", werr);
}

bool FaceDaemonServer::resolve_target_user(uid_t peer_uid,
                                           const JsonValue& req,
                                           bool required,
                                           std::string& out_user,
                                           std::optional<uid_t>& out_uid,
                                           bool& out_explicit,
                                           std::string& error) const {
    out_user.clear();
    out_uid = std::nullopt;
    out_explicit = false;

    if (const auto* u = req.find("user")) {
        if (!u->is_null()) {
            if (!u->is_string()) {
                error = "user field must be a string";
                return false;
            }
            out_explicit = true;
            out_user = u->as_string();
            if (!is_valid_username(out_user)) {
                error = "invalid username format";
                return false;
            }
            out_uid = resolve_username_to_uid(out_user);
            return true;
        }
    }

    auto peer_name = resolve_uid_to_username(peer_uid);
    if (peer_name.has_value() && is_valid_username(*peer_name)) {
        out_user = *peer_name;
        out_uid = peer_uid;
        return true;
    }
    if (required) {
        error = "could not resolve target username";
        return false;
    }
    return true;
}

JsonValue FaceDaemonServer::dispatch_request(int client_fd, uid_t peer_uid, const JsonValue& req) {
    const auto* cmd_val = req.find("cmd");
    if (!cmd_val || !cmd_val->is_string()) {
        return make_error("invalid_request", "missing string 'cmd' field");
    }
    const std::string& cmd = cmd_val->as_string();

    bool needs_user = (cmd == "LIST" || cmd == "VERIFY" || cmd == "DIAGNOSE" ||
                       cmd == "ENROLL" || cmd == "DELETE" || cmd == "CLEAR");
    std::string target_user;
    std::optional<uid_t> target_uid;
    bool user_explicit = false;
    std::string uerr;
    if (needs_user || cmd == "STATUS") {
        if (!resolve_target_user(peer_uid, req, needs_user, target_user, target_uid,
                                 user_explicit, uerr)) {
            return make_error("invalid_user", uerr);
        }
    }

    CommandAuthResult auth = authorize_command(cmd, peer_uid, daemon_euid_, opts_.user_mode,
                                               target_uid, user_explicit);
    if (auth == CommandAuthResult::UnknownCommand) {
        return make_error("unknown_command", "unknown command: " + cmd);
    }
    if (auth == CommandAuthResult::Forbidden) {
        return make_error("forbidden", "permission denied for command " + cmd);
    }

    if (cmd == "PING") return handle_ping();
    if (cmd == "STATUS") return handle_status(target_user);
    if (cmd == "LIST") return handle_list(target_user);
    if (cmd == "VERIFY") return handle_verify(client_fd, target_user);
    if (cmd == "DIAGNOSE") return handle_diagnose(client_fd);
    if (cmd == "ENROLL") return handle_enroll(client_fd, target_user, req);
    if (cmd == "DELETE") return handle_delete(target_user, req);
    if (cmd == "CLEAR") return handle_clear(target_user);
    if (cmd == "SET_ENABLED") return handle_set_enabled(req);

    return make_error("unknown_command", "unknown command: " + cmd);
}

JsonValue FaceDaemonServer::handle_ping() {
    JsonValue resp = JsonValue::object();
    resp.set("ok", true);
    resp.set("status", "ok");
    resp.set("pong", true);
    resp.set("version", "0.2.0");
    return resp;
}

JsonValue FaceDaemonServer::handle_status(const std::string& target_user) {
    Config cfg;
    std::string cerr;
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.load_config(cfg, cerr)) {
            return make_error("store_error", cerr);
        }
    }

    bool lid_closed = is_lid_closed(opts_.lid_root);
    IrCameraProbe probe = opts_.camera_probe_fn ? opts_.camera_probe_fn() : probe_ir_camera();

    JsonValue resp = JsonValue::object();
    resp.set("ok", true);
    resp.set("status", "ok");
    resp.set("enabled", cfg.enabled);
    resp.set("lid_closed", lid_closed);
    resp.set("camera_available", probe.status == CameraStatus::Ok);
    resp.set("camera_status", camera_status_string(probe.status));
    resp.set("camera_message", probe.message);
    resp.set("strobe_available", probe.topology.strobe_available);
    resp.set("models_loaded", vision_.is_loaded());
    if (!vision_.is_loaded() && !models_error_.empty()) {
        resp.set("models_error", models_error_);
    }
    resp.set("threshold", cfg.threshold);
    resp.set("verify_timeout_ms", cfg.verify_timeout_ms);
    resp.set("cooldown_ms", cfg.cooldown_ms);
    resp.set("initial_exposure", cfg.initial_exposure);
    resp.set("user_mode", opts_.user_mode);
    resp.set("daemon_uid", static_cast<int64_t>(daemon_euid_));

    if (!target_user.empty()) {
        UserTemplates ut;
        std::string terr;
        bool loaded = false;
        {
            std::lock_guard<std::mutex> lk(store_mutex_);
            loaded = store_.load_user_templates(target_user, ut, terr);
        }
        if (loaded) {
            resp.set("user", target_user);
            resp.set("enrolled_count", static_cast<int64_t>(ut.templates.size()));
            resp.set("last_auth", last_auth_to_json(ut.last_auth));
        }
    }
    return resp;
}

JsonValue FaceDaemonServer::handle_list(const std::string& user) {
    UserTemplates ut;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.load_user_templates(user, ut, err)) {
            return make_error("store_error", err);
        }
    }

    JsonValue list = JsonValue::array();
    for (const auto& t : ut.templates) {
        JsonValue item = JsonValue::object();
        item.set("id", t.id);
        item.set("label", t.label);
        item.set("created_at", t.created_at);
        item.set("quality", t.quality);
        list.push_back(std::move(item));
    }

    JsonValue resp = JsonValue::object();
    resp.set("ok", true);
    resp.set("status", "ok");
    resp.set("user", user);
    resp.set("count", static_cast<int64_t>(ut.templates.size()));
    resp.set("templates", std::move(list));
    resp.set("last_auth", last_auth_to_json(ut.last_auth));
    return resp;
}

JsonValue FaceDaemonServer::handle_verify(int client_fd, const std::string& user) {
    auto t_start = std::chrono::steady_clock::now();

    Config cfg;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.load_config(cfg, err)) {
            return make_error("store_error", err);
        }
    }
    if (!cfg.enabled) {
        JsonValue r = make_error("disabled", "face authentication is disabled");
        r.set("matched", false);
        return r;
    }
    if (is_lid_closed(opts_.lid_root)) {
        JsonValue r = make_error("lid_closed", "laptop lid is closed");
        r.set("matched", false);
        return r;
    }
    if (!vision_.is_loaded()) {
        JsonValue r = make_error("models_unavailable",
                                 models_error_.empty() ? "ONNX models not loaded" : models_error_);
        r.set("matched", false);
        return r;
    }

    UserTemplates ut;
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.load_user_templates(user, ut, err)) {
            return make_error("store_error", err);
        }
    }
    if (ut.templates.empty()) {
        JsonValue r = make_error("no_templates", "no enrolled face templates for user " + user);
        r.set("matched", false);
        return r;
    }

    // Cooldown check after recent failed verification attempt.
    if (cfg.cooldown_ms > 0) {
        std::lock_guard<std::mutex> lk(cooldown_mutex_);
        auto it = last_failed_verify_.find(user);
        if (it != last_failed_verify_.end()) {
            auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  t_start - it->second)
                                  .count();
            if (elapsed_ms < cfg.cooldown_ms) {
                JsonValue r = make_error("cooldown", "verify cooldown active");
                r.set("matched", false);
                r.set("retry_after_ms", static_cast<int64_t>(cfg.cooldown_ms - elapsed_ms));
                return r;
            }
        }
    }

    std::unique_lock<std::mutex> cam_lock(camera_mutex_, std::try_to_lock);
    if (!cam_lock.owns_lock()) {
        JsonValue r = make_error("camera_busy", "camera is in use by another request");
        r.set("matched", false);
        return r;
    }

    auto is_cancelled = [this, client_fd]() -> bool {
        return stop_requested_.load() || is_peer_disconnected(client_fd);
    };

    CaptureOptions cap_opts{};
    cap_opts.initial_exposure = cfg.initial_exposure;
    cap_opts.analogue_gain = kDefaultAnalogueGain;
    cap_opts.timeout = std::chrono::milliseconds(cfg.verify_timeout_ms);
    cap_opts.is_cancelled = is_cancelled;

    IrCameraSession session;
    std::string cam_err;
    CameraStatus open_st = session.open(cap_opts, cam_err);
    if (open_st != CameraStatus::Ok) {
        JsonValue r = make_error(camera_status_string(open_st), cam_err);
        r.set("matched", false);
        return r;
    }

    const auto deadline = t_start + std::chrono::milliseconds(cfg.verify_timeout_ms);
    int consecutive_matches = 0;
    double peak_score = 0.0;
    float max_face_score = 0.0f;
    std::string last_detect_error;
    std::string matched_id;
    std::string matched_label;
    bool saw_face = false;
    bool saw_antispoof_pass = false;
    AntiSpoofReason last_as_reason = AntiSpoofReason::InvalidRoi;
    std::vector<uint8_t> diff_u8;

    CameraStatus loop_st = CameraStatus::Ok;
    while (true) {
        IrFramePair pair;
        loop_st = session.next_pair(deadline, is_cancelled, pair, cam_err);
        if (loop_st != CameraStatus::Ok) {
            break;
        }

        convert_u10_to_u8_autogain(pair.diff, pair.width, pair.height, diff_u8);

        std::vector<FaceBox> faces;
        std::string derr;
        float pair_max_score = 0.0f;
        if (!vision_.detect_faces(diff_u8, static_cast<int>(pair.width),
                                  static_cast<int>(pair.height), faces, derr,
                                  kDefaultDetectThreshold, &pair_max_score)) {
            last_detect_error = derr;
            consecutive_matches = 0;
            continue;
        }
        if (pair_max_score > max_face_score) max_face_score = pair_max_score;

        if (faces.empty()) {
            session.maybe_adjust_exposure(pair.lit_stats.p95, pair.lit_stats.clipped_fraction);
            consecutive_matches = 0;
            continue;
        }

        saw_face = true;
        const FaceBox* selected_face = nullptr;
        AntiSpoofResult selected_as{};
        AntiSpoofResult top_as{};
        for (size_t i = 0; i < faces.size(); ++i) {
            AntiSpoofResult cand_as = evaluate_antispoof(pair.lit, pair.dark, pair.diff,
                                                         pair.width, pair.height, faces[i]);
            if (i == 0) top_as = cand_as;
            if (cand_as.passed) {
                selected_face = &faces[i];
                selected_as = cand_as;
                break;
            }
        }

        if (!selected_face) {
            session.maybe_adjust_exposure(top_as.lit_p95, top_as.clipped_fraction);
            last_as_reason = top_as.reason;
            consecutive_matches = 0;
            continue;
        }
        session.maybe_adjust_exposure(selected_as.lit_p95, selected_as.clipped_fraction);
        saw_antispoof_pass = true;

        Embedding emb{};
        std::string eerr;
        if (!vision_.extract_embedding(diff_u8, static_cast<int>(pair.width),
                                       static_cast<int>(pair.height), *selected_face, emb, eerr)) {
            consecutive_matches = 0;
            continue;
        }

        double best_score = -1.0;
        const FaceTemplate* best_tpl = nullptr;
        for (const auto& tpl : ut.templates) {
            double sim = cosine_similarity(emb, tpl.embedding);
            if (sim > best_score) {
                best_score = sim;
                best_tpl = &tpl;
            }
        }
        if (best_score > peak_score) {
            peak_score = best_score;
        }

        if (best_tpl && best_score >= cfg.threshold) {
            ++consecutive_matches;
            matched_id = best_tpl->id;
            matched_label = best_tpl->label;
            if (consecutive_matches >= 2) {
                session.close();  // Immediately shut off strobe and link before writing JSON.
                auto latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - t_start)
                                      .count();
                {
                    std::lock_guard<std::mutex> lk(cooldown_mutex_);
                    last_failed_verify_.erase(user);
                }
                {
                    std::lock_guard<std::mutex> lk(store_mutex_);
                    std::string rerr;
                    store_.record_last_auth(user, LastAuthRecord{"matched", utc_now_iso8601(),
                                                                 best_score, latency_ms},
                                            rerr);
                }

                JsonValue resp = JsonValue::object();
                resp.set("ok", true);
                resp.set("matched", true);
                resp.set("status", "matched");
                resp.set("user", user);
                resp.set("template_id", matched_id);
                resp.set("label", matched_label);
                resp.set("score", best_score);
                resp.set("threshold", cfg.threshold);
                resp.set("confirmed_frames", consecutive_matches);
                resp.set("latency_ms", latency_ms);
                return resp;
            }
        } else {
            consecutive_matches = 0;
        }
    }

    const CaptureStats cap_stats = session.stats();
    const int final_exposure = session.current_exposure();
    session.close();
    auto latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t_start)
                          .count();

    if (loop_st == CameraStatus::Cancelled) {
        JsonValue r = make_error("cancelled", "verify cancelled");
        r.set("matched", false);
        r.set("latency_ms", latency_ms);
        r.set("pairs_emitted", static_cast<int64_t>(cap_stats.pairs_emitted));
        r.set("max_face_score", static_cast<double>(max_face_score));
        r.set("last_detect_error", last_detect_error);
        return r;
    }

    std::string final_status = "rejected";
    std::string final_msg = "face did not match enrolled templates";
    if (loop_st != CameraStatus::Timeout) {
        final_status = camera_status_string(loop_st);
        final_msg = cam_err;
    } else if (!saw_face) {
        final_status = "no_face";
        final_msg = "no face detected before timeout";
    } else if (!saw_antispoof_pass) {
        final_status = std::string("antispoof_") + antispoof_reason_string(last_as_reason);
        final_msg = "face failed active-IR anti-spoof check";
    }

    {
        std::lock_guard<std::mutex> lk(cooldown_mutex_);
        last_failed_verify_[user] = std::chrono::steady_clock::now();
    }
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        std::string rerr;
        store_.record_last_auth(user, LastAuthRecord{final_status, utc_now_iso8601(),
                                                     peak_score, latency_ms},
                                rerr);
    }

    JsonValue resp = make_error(final_status, final_msg);
    resp.set("matched", false);
    resp.set("user", user);
    resp.set("score", peak_score);
    resp.set("threshold", cfg.threshold);
    resp.set("latency_ms", latency_ms);
    resp.set("frames_read", static_cast<int64_t>(cap_stats.frames_read));
    resp.set("pairs_emitted", static_cast<int64_t>(cap_stats.pairs_emitted));
    resp.set("final_exposure", final_exposure);
    resp.set("max_face_score", static_cast<double>(max_face_score));
    resp.set("last_detect_error", last_detect_error);
    return resp;
}

JsonValue FaceDaemonServer::handle_diagnose(int client_fd) {
    auto t_start = std::chrono::steady_clock::now();

    Config cfg;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.load_config(cfg, err)) {
            return make_error("store_error", err);
        }
    }
    if (is_lid_closed(opts_.lid_root)) {
        return make_error("lid_closed", "laptop lid is closed");
    }
    if (!vision_.is_loaded()) {
        return make_error("models_unavailable",
                          models_error_.empty() ? "ONNX models not loaded" : models_error_);
    }

    std::unique_lock<std::mutex> cam_lock(camera_mutex_, std::try_to_lock);
    if (!cam_lock.owns_lock()) {
        return make_error("camera_busy", "camera is in use by another request");
    }

    auto is_cancelled = [this, client_fd]() -> bool {
        return stop_requested_.load() || is_peer_disconnected(client_fd);
    };

    CaptureOptions cap_opts{};
    cap_opts.initial_exposure = cfg.initial_exposure;
    cap_opts.analogue_gain = kDefaultAnalogueGain;
    cap_opts.timeout = std::chrono::milliseconds(2000);
    cap_opts.is_cancelled = is_cancelled;

    IrCameraSession session;
    std::string cam_err;
    CameraStatus open_st = session.open(cap_opts, cam_err);
    if (open_st != CameraStatus::Ok) {
        return make_error(camera_status_string(open_st), cam_err);
    }

    const auto deadline = t_start + std::chrono::milliseconds(2000);
    constexpr int kMaxDiagPairs = 6;
    constexpr float kDiagDetectThreshold = 0.30f;

    double last_lit_mean = 0.0;
    double last_dark_mean = 0.0;
    double last_lit_p95 = 0.0;
    double last_diff_mean = 0.0;
    double last_diff_p99 = 0.0;

    float linear_max_score = 0.0f;
    size_t linear_faces = 0;
    float gamma_max_score = 0.0f;
    size_t gamma_faces = 0;

    std::optional<FaceBox> best_face;
    std::optional<AntiSpoofResult> best_antispoof;
    std::string last_detect_error;

    std::vector<uint8_t> linear_u8;
    std::vector<uint8_t> gamma_u8;

    CameraStatus loop_st = CameraStatus::Ok;
    for (int p = 0; p < kMaxDiagPairs; ++p) {
        IrFramePair pair;
        loop_st = session.next_pair(deadline, is_cancelled, pair, cam_err);
        if (loop_st != CameraStatus::Ok) {
            break;
        }

        last_lit_mean = pair.lit_stats.mean;
        last_dark_mean = pair.dark_stats.mean;
        last_lit_p95 = pair.lit_stats.p95;
        last_diff_mean = pair.diff_stats.mean;
        last_diff_p99 = pair.diff_stats.p99;

        convert_u10_to_u8_autogain(pair.diff, pair.width, pair.height, linear_u8);
        convert_u10_to_u8_gamma(pair.diff, pair.width, pair.height, gamma_u8);

        std::vector<FaceBox> lin_boxes;
        std::string derr;
        float lin_score = 0.0f;
        if (!vision_.detect_faces(linear_u8, static_cast<int>(pair.width),
                                  static_cast<int>(pair.height), lin_boxes, derr,
                                  kDiagDetectThreshold, &lin_score)) {
            last_detect_error = derr;
        } else {
            if (lin_score > linear_max_score) linear_max_score = lin_score;
            if (lin_boxes.size() > linear_faces) linear_faces = lin_boxes.size();
        }

        std::vector<FaceBox> gam_boxes;
        float gam_score = 0.0f;
        if (!vision_.detect_faces(gamma_u8, static_cast<int>(pair.width),
                                  static_cast<int>(pair.height), gam_boxes, derr,
                                  kDiagDetectThreshold, &gam_score)) {
            last_detect_error = derr;
        } else {
            if (gam_score > gamma_max_score) gamma_max_score = gam_score;
            if (gam_boxes.size() > gamma_faces) gamma_faces = gam_boxes.size();
        }

        const FaceBox* pair_best = nullptr;
        if (!gam_boxes.empty()) pair_best = &gam_boxes[0];
        if (!lin_boxes.empty() && (!pair_best || lin_boxes[0].score > pair_best->score)) {
            pair_best = &lin_boxes[0];
        }

        if (pair_best) {
            AntiSpoofResult as = evaluate_antispoof(pair.lit, pair.dark, pair.diff,
                                                    pair.width, pair.height, *pair_best);
            session.maybe_adjust_exposure(as.lit_p95, as.clipped_fraction);
            if (!best_face.has_value() || pair_best->score > best_face->score) {
                best_face = *pair_best;
                best_antispoof = as;
            }
        } else {
            session.maybe_adjust_exposure(pair.lit_stats.p95, pair.lit_stats.clipped_fraction);
        }
    }

    const CaptureStats cap_stats = session.stats();
    const int final_exposure = session.current_exposure();
    session.close();

    auto latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t_start)
                          .count();

    JsonValue resp = JsonValue::object();
    resp.set("ok", loop_st != CameraStatus::Cancelled && loop_st != CameraStatus::IoError);
    resp.set("status", loop_st == CameraStatus::Cancelled ? "cancelled"
                     : (loop_st == CameraStatus::IoError ? "camera_io_error" : "ok"));
    if (loop_st == CameraStatus::IoError && !cam_err.empty()) {
        resp.set("error", cam_err);
    }
    resp.set("latency_ms", latency_ms);
    resp.set("frames_read", static_cast<int64_t>(cap_stats.frames_read));
    resp.set("error_buffers_skipped", static_cast<int64_t>(cap_stats.error_buffers_skipped));
    resp.set("seq_gaps", static_cast<int64_t>(cap_stats.seq_gaps));
    resp.set("low_delta_skips", static_cast<int64_t>(cap_stats.low_delta_skips));
    resp.set("pairs_emitted", static_cast<int64_t>(cap_stats.pairs_emitted));
    resp.set("final_exposure", final_exposure);
    resp.set("lit_mean", last_lit_mean);
    resp.set("dark_mean", last_dark_mean);
    resp.set("lit_p95", last_lit_p95);
    resp.set("diff_mean", last_diff_mean);
    resp.set("diff_p99", last_diff_p99);
    resp.set("linear_max_score", static_cast<double>(linear_max_score));
    resp.set("linear_faces", static_cast<int64_t>(linear_faces));
    resp.set("gamma_max_score", static_cast<double>(gamma_max_score));
    resp.set("gamma_faces", static_cast<int64_t>(gamma_faces));

    if (best_face.has_value()) {
        JsonValue bb = JsonValue::object();
        bb.set("x", static_cast<double>(best_face->x));
        bb.set("y", static_cast<double>(best_face->y));
        bb.set("w", static_cast<double>(best_face->w));
        bb.set("h", static_cast<double>(best_face->h));
        bb.set("score", static_cast<double>(best_face->score));
        resp.set("best_bbox", std::move(bb));
    } else {
        resp.set("best_bbox", nullptr);
    }

    if (best_antispoof.has_value()) {
        JsonValue as = JsonValue::object();
        as.set("passed", best_antispoof->passed);
        as.set("reason", antispoof_reason_string(best_antispoof->reason));
        as.set("lit_mean", best_antispoof->lit_mean);
        as.set("dark_mean", best_antispoof->dark_mean);
        as.set("diff_mean", best_antispoof->diff_mean);
        as.set("lit_dark_ratio", best_antispoof->lit_dark_ratio);
        as.set("lit_p95", best_antispoof->lit_p95);
        as.set("clipped_fraction", best_antispoof->clipped_fraction);
        as.set("face_width", static_cast<double>(best_antispoof->face_width));
        resp.set("antispoof", std::move(as));
    } else {
        resp.set("antispoof", nullptr);
    }

    resp.set("last_detect_error", last_detect_error);
    return resp;
}

JsonValue FaceDaemonServer::handle_enroll(int client_fd,
                                          const std::string& user,
                                          const JsonValue& req) {
    auto t_start = std::chrono::steady_clock::now();

    std::string label = "default";
    if (const auto* l = req.find("label")) {
        if (!l->is_null()) {
            if (!l->is_string() || !is_valid_label(l->as_string())) {
                return make_error("invalid_label", "invalid template label");
            }
            label = l->as_string();
        }
    }

    int target_samples = 5;
    if (const auto* s = req.find("samples")) {
        if (!s->is_null()) {
            if (!s->is_int()) {
                return make_error("invalid_samples", "samples must be an integer");
            }
            target_samples = static_cast<int>(std::clamp<int64_t>(s->as_int(), 1, 15));
        }
    }

    Config cfg;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.load_config(cfg, err)) {
            return make_error("store_error", err);
        }
    }
    if (is_lid_closed(opts_.lid_root)) {
        return make_error("lid_closed", "laptop lid is closed");
    }
    if (!vision_.is_loaded()) {
        return make_error("models_unavailable",
                          models_error_.empty() ? "ONNX models not loaded" : models_error_);
    }

    std::unique_lock<std::mutex> cam_lock(camera_mutex_, std::try_to_lock);
    if (!cam_lock.owns_lock()) {
        return make_error("camera_busy", "camera is in use by another request");
    }

    auto is_cancelled = [this, client_fd]() -> bool {
        return stop_requested_.load() || is_peer_disconnected(client_fd);
    };

    CaptureOptions cap_opts{};
    cap_opts.initial_exposure = cfg.initial_exposure;
    cap_opts.analogue_gain = kDefaultAnalogueGain;
    cap_opts.timeout = std::chrono::milliseconds(15000);
    cap_opts.is_cancelled = is_cancelled;

    IrCameraSession session;
    std::string cam_err;
    CameraStatus open_st = session.open(cap_opts, cam_err);
    if (open_st != CameraStatus::Ok) {
        return make_error(camera_status_string(open_st), cam_err);
    }

    const auto deadline = t_start + std::chrono::milliseconds(15000);
    std::vector<Embedding> embeddings;
    embeddings.reserve(static_cast<size_t>(target_samples));
    double quality_sum = 0.0;
    float max_face_score = 0.0f;
    std::string last_detect_error;
    std::vector<uint8_t> diff_u8;
    AntiSpoofReason last_as_reason = AntiSpoofReason::InvalidRoi;
    bool saw_face = false;
    bool saw_antispoof_pass = false;

    CameraStatus loop_st = CameraStatus::Ok;
    while (static_cast<int>(embeddings.size()) < target_samples) {
        IrFramePair pair;
        loop_st = session.next_pair(deadline, is_cancelled, pair, cam_err);
        if (loop_st != CameraStatus::Ok) {
            break;
        }

        convert_u10_to_u8_autogain(pair.diff, pair.width, pair.height, diff_u8);

        std::vector<FaceBox> faces;
        std::string derr;
        float pair_max_score = 0.0f;
        if (!vision_.detect_faces(diff_u8, static_cast<int>(pair.width),
                                  static_cast<int>(pair.height), faces, derr,
                                  kDefaultDetectThreshold, &pair_max_score)) {
            last_detect_error = derr;
            continue;
        }
        if (pair_max_score > max_face_score) max_face_score = pair_max_score;
        if (faces.empty()) {
            session.maybe_adjust_exposure(pair.lit_stats.p95, pair.lit_stats.clipped_fraction);
            continue;
        }

        saw_face = true;
        const FaceBox* selected_face = nullptr;
        AntiSpoofResult selected_as{};
        AntiSpoofResult top_as{};
        for (size_t i = 0; i < faces.size(); ++i) {
            AntiSpoofResult cand_as = evaluate_antispoof(pair.lit, pair.dark, pair.diff,
                                                         pair.width, pair.height, faces[i]);
            if (i == 0) top_as = cand_as;
            if (cand_as.passed) {
                selected_face = &faces[i];
                selected_as = cand_as;
                break;
            }
        }
        if (!selected_face) {
            session.maybe_adjust_exposure(top_as.lit_p95, top_as.clipped_fraction);
            last_as_reason = top_as.reason;
            continue;
        }
        session.maybe_adjust_exposure(selected_as.lit_p95, selected_as.clipped_fraction);
        saw_antispoof_pass = true;

        Embedding emb{};
        std::string eerr;
        if (!vision_.extract_embedding(diff_u8, static_cast<int>(pair.width),
                                       static_cast<int>(pair.height), *selected_face, emb, eerr)) {
            continue;
        }

        // Reject outlier sample if it disagrees sharply with the first captured sample.
        if (!embeddings.empty() && cosine_similarity(embeddings[0], emb) < 0.35) {
            continue;
        }

        embeddings.push_back(emb);
        quality_sum += static_cast<double>(selected_face->score);
    }

    const CaptureStats cap_stats = session.stats();
    const int final_exposure = session.current_exposure();
    session.close();

    if (static_cast<int>(embeddings.size()) < target_samples) {
        auto attach_diag = [&](JsonValue r) {
            r.set("frames_read", static_cast<int64_t>(cap_stats.frames_read));
            r.set("pairs_emitted", static_cast<int64_t>(cap_stats.pairs_emitted));
            r.set("final_exposure", final_exposure);
            r.set("max_face_score", static_cast<double>(max_face_score));
            r.set("last_detect_error", last_detect_error);
            return r;
        };

        if (loop_st == CameraStatus::Cancelled) {
            return attach_diag(make_error("cancelled", "enrollment cancelled"));
        }
        if (loop_st != CameraStatus::Timeout && loop_st != CameraStatus::Ok) {
            return attach_diag(make_error(camera_status_string(loop_st), cam_err));
        }
        if (!saw_face) {
            return attach_diag(make_error("no_face", "no face detected during enrollment"));
        }
        if (!saw_antispoof_pass) {
            return attach_diag(make_error(std::string("antispoof_") + antispoof_reason_string(last_as_reason),
                                          "face failed active-IR anti-spoof check during enrollment"));
        }
        return attach_diag(make_error("insufficient_samples",
                                      "insufficient valid IR face samples captured before timeout"));
    }

    Embedding centroid{};
    if (!average_embeddings(embeddings, centroid)) {
        return make_error("embedding_error", "failed to compute normalized enrollment embedding");
    }

    FaceTemplate tpl{};
    tpl.id = generate_template_id();
    tpl.label = label;
    tpl.created_at = utc_now_iso8601();
    tpl.embedding = centroid;
    tpl.quality = quality_sum / static_cast<double>(embeddings.size());

    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.add_template(user, tpl, err)) {
            return make_error("store_error", err);
        }
    }

    auto latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t_start)
                          .count();

    JsonValue tjson = JsonValue::object();
    tjson.set("id", tpl.id);
    tjson.set("label", tpl.label);
    tjson.set("created_at", tpl.created_at);
    tjson.set("quality", tpl.quality);

    JsonValue resp = JsonValue::object();
    resp.set("ok", true);
    resp.set("status", "enrolled");
    resp.set("user", user);
    resp.set("samples_captured", static_cast<int64_t>(embeddings.size()));
    resp.set("latency_ms", latency_ms);
    resp.set("template", std::move(tjson));
    return resp;
}

JsonValue FaceDaemonServer::handle_delete(const std::string& user, const JsonValue& req) {
    const auto* id = req.find("id");
    if (!id || !id->is_string() || !is_valid_template_id(id->as_string())) {
        return make_error("invalid_id", "missing or invalid template id");
    }
    bool removed = false;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.delete_template(user, id->as_string(), removed, err)) {
            return make_error("store_error", err);
        }
    }
    if (!removed) {
        return make_error("not_found", "template not found: " + id->as_string());
    }

    JsonValue resp = JsonValue::object();
    resp.set("ok", true);
    resp.set("status", "deleted");
    resp.set("user", user);
    resp.set("id", id->as_string());
    resp.set("removed", true);
    return resp;
}

JsonValue FaceDaemonServer::handle_clear(const std::string& user) {
    size_t removed_count = 0;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.clear_templates(user, removed_count, err)) {
            return make_error("store_error", err);
        }
    }

    JsonValue resp = JsonValue::object();
    resp.set("ok", true);
    resp.set("status", "cleared");
    resp.set("user", user);
    resp.set("removed_count", static_cast<int64_t>(removed_count));
    return resp;
}

JsonValue FaceDaemonServer::handle_set_enabled(const JsonValue& req) {
    const auto* en = req.find("enabled");
    if (!en || !en->is_bool()) {
        return make_error("invalid_request", "missing boolean 'enabled' field");
    }

    Config cfg;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(store_mutex_);
        if (!store_.load_config(cfg, err)) {
            return make_error("store_error", err);
        }
        cfg.enabled = en->as_bool();
        if (!store_.save_config(cfg, err)) {
            return make_error("store_error", err);
        }
    }

    JsonValue resp = JsonValue::object();
    resp.set("ok", true);
    resp.set("status", "ok");
    resp.set("enabled", cfg.enabled);
    return resp;
}

}  // namespace omarchy::face
