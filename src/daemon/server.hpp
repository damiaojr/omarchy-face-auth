#pragma once

#include "core/camera.hpp"
#include "core/json.hpp"
#include "core/protocol.hpp"
#include "core/store.hpp"
#include "core/vision.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace omarchy::face {

struct DaemonOptions {
    std::string socket_path = kDefaultSocketPath;
    std::filesystem::path data_dir = kDefaultDataDir;
    std::filesystem::path models_dir = kDefaultModelsDir;
    std::filesystem::path lid_root = "/proc/acpi/button/lid";
    bool user_mode = false;
    // Optional injectable camera probe for unit tests.
    std::function<IrCameraProbe()> camera_probe_fn;
};

class FaceDaemonServer {
public:
    static constexpr size_t kWorkerCount = 4;
    static constexpr size_t kMaxPendingClients = 16;

    explicit FaceDaemonServer(DaemonOptions opts);
    ~FaceDaemonServer();

    FaceDaemonServer(const FaceDaemonServer&) = delete;
    FaceDaemonServer& operator=(const FaceDaemonServer&) = delete;

    // Initializes models, store, and binds AF_UNIX socket.
    bool start(std::string& error);

    // Runs main accept loop with fixed worker pool until request_stop() is called.
    void run();

    // Async-signal-safe stop trigger.
    void request_stop() noexcept;

    // Closes listening socket, wakes & joins worker pool, and unlinks socket file.
    void shutdown() noexcept;

    bool is_running() const noexcept { return running_.load(); }
    const std::string& socket_path() const { return opts_.socket_path; }

private:
    void worker_loop();
    void handle_client(int client_fd);
    JsonValue dispatch_request(int client_fd, uid_t peer_uid, const JsonValue& req);

    JsonValue handle_ping();
    JsonValue handle_status(const std::string& target_user);
    JsonValue handle_list(const std::string& user);
    JsonValue handle_verify(int client_fd, const std::string& user);
    JsonValue handle_diagnose(int client_fd);
    JsonValue handle_enroll(int client_fd, const std::string& user, const JsonValue& req);
    JsonValue handle_delete(const std::string& user, const JsonValue& req);
    JsonValue handle_clear(const std::string& user);
    JsonValue handle_set_enabled(const JsonValue& req);

    bool resolve_target_user(uid_t peer_uid,
                             const JsonValue& req,
                             bool required,
                             std::string& out_user,
                             std::optional<uid_t>& out_uid,
                             bool& out_explicit,
                             std::string& error) const;

    DaemonOptions opts_;
    uid_t daemon_euid_ = 0;
    FaceStore store_;
    VisionEngine vision_;
    std::string models_error_;

    int listen_fd_ = -1;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};

    std::mutex store_mutex_;
    std::mutex camera_mutex_;
    std::mutex cooldown_mutex_;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> last_failed_verify_;

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<int> client_queue_;
    std::vector<std::thread> workers_;
};

}  // namespace omarchy::face
