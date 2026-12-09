#include "core/protocol.hpp"

#include <poll.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <vector>

namespace omarchy::face {

CommandAuthResult authorize_command(std::string_view cmd,
                                    uid_t peer_uid,
                                    uid_t daemon_euid,
                                    bool user_mode,
                                    std::optional<uid_t> target_uid,
                                    bool user_explicit) {
    bool is_ping = (cmd == "PING");
    bool is_read_or_verify = (cmd == "STATUS" || cmd == "LIST" || cmd == "VERIFY" || cmd == "DIAGNOSE");
    bool is_mutating = (cmd == "ENROLL" || cmd == "DELETE" || cmd == "CLEAR" || cmd == "SET_ENABLED");

    if (!is_ping && !is_read_or_verify && !is_mutating) {
        return CommandAuthResult::UnknownCommand;
    }

    if (daemon_euid == 0) {
        // Root daemon mode (user_mode must be false).
        if (user_mode) {
            return CommandAuthResult::Forbidden;
        }
        if (is_ping) {
            return CommandAuthResult::Allowed;
        }
        if (is_mutating) {
            return (peer_uid == 0) ? CommandAuthResult::Allowed : CommandAuthResult::Forbidden;
        }
        // STATUS / LIST / VERIFY
        if (peer_uid == 0) {
            return CommandAuthResult::Allowed;
        }
        if (user_explicit && !target_uid.has_value()) {
            return CommandAuthResult::Forbidden;
        }
        if (cmd == "STATUS" && !user_explicit && !target_uid.has_value()) {
            return CommandAuthResult::Allowed;
        }
        if (target_uid.has_value() && peer_uid == *target_uid) {
            return CommandAuthResult::Allowed;
        }
        return CommandAuthResult::Forbidden;
    }

    // Non-root daemon requires --user-mode and strictly permits only daemon_euid itself.
    if (!user_mode || peer_uid != daemon_euid) {
        return CommandAuthResult::Forbidden;
    }
    if (user_explicit && (!target_uid.has_value() || *target_uid != daemon_euid)) {
        return CommandAuthResult::Forbidden;
    }
    if (target_uid.has_value() && *target_uid != daemon_euid) {
        return CommandAuthResult::Forbidden;
    }
    return CommandAuthResult::Allowed;
}

std::optional<std::string> resolve_uid_to_username(uid_t uid) {
    long bufsize = ::sysconf(_SC_GETPW_R_SIZE_MAX);
    if (bufsize <= 0 || bufsize > 65536) bufsize = 4096;
    std::vector<char> buf(static_cast<size_t>(bufsize));
    passwd pwd{};
    passwd* result = nullptr;
    int rc = ::getpwuid_r(uid, &pwd, buf.data(), buf.size(), &result);
    if (rc != 0 || result == nullptr || pwd.pw_name == nullptr) {
        return std::nullopt;
    }
    return std::string(pwd.pw_name);
}

std::optional<uid_t> resolve_username_to_uid(std::string_view username) {
    if (username.empty() || username.size() > 64) return std::nullopt;
    std::string name(username);
    long bufsize = ::sysconf(_SC_GETPW_R_SIZE_MAX);
    if (bufsize <= 0 || bufsize > 65536) bufsize = 4096;
    std::vector<char> buf(static_cast<size_t>(bufsize));
    passwd pwd{};
    passwd* result = nullptr;
    int rc = ::getpwnam_r(name.c_str(), &pwd, buf.data(), buf.size(), &result);
    if (rc != 0 || result == nullptr) {
        return std::nullopt;
    }
    return pwd.pw_uid;
}

ReadLineStatus read_line_with_limit(int fd,
                                    size_t max_bytes,
                                    int timeout_ms,
                                    std::string& line,
                                    std::string& error,
                                    const std::atomic<bool>* stop_flag) {
    line.clear();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    while (true) {
        if (stop_flag && stop_flag->load()) {
            error = "read cancelled due to server shutdown";
            return ReadLineStatus::Cancelled;
        }
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            error = "read timeout";
            return ReadLineStatus::Timeout;
        }
        auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        int poll_ms = static_cast<int>(std::clamp<int64_t>(rem_ms, 1, 100));

        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, poll_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            error = std::string("poll error: ") + std::strerror(errno);
            return ReadLineStatus::IoError;
        }
        if (pr == 0) {
            continue;
        }

        char ch = 0;
        ssize_t n = ::recv(fd, &ch, 1, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            error = std::string("recv error: ") + std::strerror(errno);
            return ReadLineStatus::IoError;
        }
        if (n == 0) {
            if (!line.empty()) return ReadLineStatus::Ok;
            return ReadLineStatus::Eof;
        }
        if (ch == '\n') {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            return ReadLineStatus::Ok;
        }
        if (line.size() >= max_bytes) {
            error = "request exceeds maximum size limit";
            return ReadLineStatus::TooLarge;
        }
        line.push_back(ch);
    }
}

bool write_all_fd(int fd, std::string_view data, std::string& error) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            error = std::string("send error: ") + std::strerror(errno);
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool is_peer_disconnected(int fd) {
    if (fd < 0) return true;
    pollfd pfd{};
    pfd.fd = fd;
#ifdef POLLRDHUP
    pfd.events = POLLIN | POLLRDHUP | POLLHUP | POLLERR;
#else
    pfd.events = POLLIN | POLLHUP | POLLERR;
#endif
    int pr = ::poll(&pfd, 1, 0);
    if (pr <= 0) return false;
#ifdef POLLRDHUP
    if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL | POLLRDHUP)) {
        return true;
    }
#else
    if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
        return true;
    }
#endif
    if (pfd.revents & POLLIN) {
        char peek = 0;
        ssize_t n = ::recv(fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
        if (n == 0) return true;
    }
    return false;
}

bool send_unix_json_request(const std::string& socket_path,
                            const JsonValue& request,
                            JsonValue& response,
                            std::string& error,
                            int response_timeout_ms) {
    if (socket_path.size() >= sizeof(sockaddr_un::sun_path)) {
        error = "socket path too long";
        return false;
    }

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = std::string("socket() failed: ") + std::strerror(errno);
        return false;
    }

    struct FdCloser {
        int fd;
        ~FdCloser() {
            if (fd >= 0) ::close(fd);
        }
    } closer{fd};

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        error = "failed to connect to " + socket_path + ": " + std::strerror(errno);
        return false;
    }

    std::string payload = serialize_json(request, false) + "\n";
    if (!write_all_fd(fd, payload, error)) {
        return false;
    }

    std::string resp_line;
    ReadLineStatus rst = read_line_with_limit(fd, 256 * 1024, response_timeout_ms, resp_line, error);
    if (rst != ReadLineStatus::Ok) {
        if (error.empty()) error = "daemon closed connection without response";
        return false;
    }

    if (!parse_json(resp_line, response, error) || !response.is_object()) {
        if (error.empty()) error = "invalid JSON response from daemon";
        return false;
    }
    return true;
}

}  // namespace omarchy::face
