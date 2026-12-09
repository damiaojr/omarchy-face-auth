#pragma once

#include "core/json.hpp"

#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace omarchy::face {

inline constexpr const char* kDefaultSocketPath = "/run/omarchy-face/faced.sock";
inline constexpr const char* kDefaultDataDir = "/var/lib/omarchy-face";
inline constexpr const char* kDefaultModelsDir = "/usr/share/omarchy-face/models";
inline constexpr size_t kMaxRequestBytes = 16384;  // 16 KiB

enum class CommandAuthResult {
    Allowed,
    Forbidden,
    UnknownCommand,
};

// Pure authorization decision function for SO_PEERCRED enforcement.
// When user_explicit is true and target_uid is std::nullopt (unknown username),
// non-root peers are rejected (Forbidden) for all commands including STATUS to
// prevent user enumeration and --user-mode boundary bypasses.
CommandAuthResult authorize_command(std::string_view cmd,
                                    uid_t peer_uid,
                                    uid_t daemon_euid,
                                    bool user_mode,
                                    std::optional<uid_t> target_uid,
                                    bool user_explicit = false);

std::optional<std::string> resolve_uid_to_username(uid_t uid);
std::optional<uid_t> resolve_username_to_uid(std::string_view username);

enum class ReadLineStatus {
    Ok,
    Eof,
    TooLarge,
    Timeout,
    Cancelled,
    IoError,
};

// Reads a newline-delimited line up to max_bytes within timeout_ms.
// Polls in <= 100 ms slices and aborts promptly with Cancelled if stop_flag becomes true.
ReadLineStatus read_line_with_limit(int fd,
                                    size_t max_bytes,
                                    int timeout_ms,
                                    std::string& line,
                                    std::string& error,
                                    const std::atomic<bool>* stop_flag = nullptr);

bool write_all_fd(int fd, std::string_view data, std::string& error);

// Checks non-blockingly if a connected stream socket peer has closed/hung up.
// Protocol note: clients MUST keep the socket open (do not half-close via SHUT_WR)
// until they have received the daemon's response, because peer EOF / POLLRDHUP is
// treated as an explicit client cancellation during active IR capture.
bool is_peer_disconnected(int fd);

// Client helper: connects to AF_UNIX socket, sends newline-delimited JSON request,
// keeps socket open while waiting for the newline-delimited JSON response, then closes.
bool send_unix_json_request(const std::string& socket_path,
                            const JsonValue& request,
                            JsonValue& response,
                            std::string& error,
                            int response_timeout_ms = 20000);

}  // namespace omarchy::face
