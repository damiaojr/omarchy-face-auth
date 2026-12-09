#include "core/store.hpp"

#include "core/json.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <random>
#include <sstream>

namespace omarchy::face {

bool is_valid_username(std::string_view user) {
    if (user.empty() || user.size() > 32) return false;
    char c0 = user[0];
    if (!((c0 >= 'a' && c0 <= 'z') || c0 == '_')) return false;
    for (size_t i = 1; i < user.size(); ++i) {
        char c = user[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool is_valid_template_id(std::string_view id) {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool is_valid_label(std::string_view label) {
    if (label.empty() || label.size() > 64) return false;
    for (unsigned char c : label) {
        if (c < 0x20u || c == 0x7Fu || c == '/' || c == '\\') return false;
    }
    return true;
}

std::string utc_now_iso8601() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_utc{};
    ::gmtime_r(&tt, &tm_utc);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    return std::string(buf);
}

std::string generate_template_id() {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    std::random_device rd;
    uint32_t rnd = rd();
    char buf[64];
    std::snprintf(buf, sizeof(buf), "tpl_%lld_%08x", static_cast<long long>(ms), rnd);
    return std::string(buf);
}

namespace {

bool ensure_dir_0700(const std::filesystem::path& dir, std::string& error) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        if (!std::filesystem::create_directories(dir, ec) && ec) {
            error = "failed to create directory " + dir.string() + ": " + ec.message();
            return false;
        }
    }
    if (::chmod(dir.c_str(), 0700) != 0) {
        error = "chmod(0700) failed on " + dir.string() + ": " + std::strerror(errno);
        return false;
    }
    return true;
}

bool atomic_write_file_0600(const std::filesystem::path& target,
                            std::string_view contents,
                            std::string& error) {
    auto parent = target.parent_path();
    if (!ensure_dir_0700(parent, error)) {
        return false;
    }

    static std::atomic<uint64_t> counter{0};
    uint64_t seq = ++counter;
    auto tmp_path = parent / (target.filename().string() + ".tmp." +
                              std::to_string(::getpid()) + "." + std::to_string(seq));

    int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = "failed to create temp file " + tmp_path.string() + ": " + std::strerror(errno);
        return false;
    }

    auto cleanup_tmp = [&]() {
        ::close(fd);
        ::unlink(tmp_path.c_str());
    };

    if (::fchmod(fd, 0600) != 0) {
        error = "fchmod(0600) failed: " + std::string(std::strerror(errno));
        cleanup_tmp();
        return false;
    }

    size_t written = 0;
    while (written < contents.size()) {
        ssize_t n = ::write(fd, contents.data() + written, contents.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            error = "write failed: " + std::string(std::strerror(errno));
            cleanup_tmp();
            return false;
        }
        written += static_cast<size_t>(n);
    }

    if (::fsync(fd) != 0) {
        error = "fsync failed: " + std::string(std::strerror(errno));
        cleanup_tmp();
        return false;
    }

    if (::close(fd) != 0) {
        error = "close failed: " + std::string(std::strerror(errno));
        ::unlink(tmp_path.c_str());
        return false;
    }

    if (::rename(tmp_path.c_str(), target.c_str()) != 0) {
        error = "rename failed: " + std::string(std::strerror(errno));
        ::unlink(tmp_path.c_str());
        return false;
    }

    // Best-effort fsync of parent directory for crash durability.
    int dir_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd >= 0) {
        ::fsync(dir_fd);
        ::close(dir_fd);
    }
    return true;
}

bool read_file_contents(const std::filesystem::path& path,
                        std::string& out,
                        bool& exists,
                        std::string& error) {
    int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            exists = false;
            return true;
        }
        error = "failed to open " + path.string() + ": " + std::strerror(errno);
        return false;
    }
    exists = true;
    out.clear();
    char buf[4096];
    while (true) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            error = "read failed on " + path.string() + ": " + std::strerror(errno);
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > 4 * 1024 * 1024) {
            error = "file unexpectedly large: " + path.string();
            ::close(fd);
            return false;
        }
    }
    ::close(fd);
    return true;
}

bool validate_config(const Config& cfg, std::string& error) {
    if (!std::isfinite(cfg.threshold) || cfg.threshold <= 0.0 || cfg.threshold >= 1.0) {
        error = "config threshold must be in (0.0, 1.0)";
        return false;
    }
    if (cfg.verify_timeout_ms < 500 || cfg.verify_timeout_ms > 30000) {
        error = "config verify_timeout_ms must be in [500, 30000]";
        return false;
    }
    if (cfg.cooldown_ms < 0 || cfg.cooldown_ms > 60000) {
        error = "config cooldown_ms must be in [0, 60000]";
        return false;
    }
    if (cfg.initial_exposure < 60 || cfg.initial_exposure > 600) {
        error = "config initial_exposure must be in [60, 600]";
        return false;
    }
    return true;
}

}  // namespace

FaceStore::FaceStore(std::filesystem::path data_dir) : data_dir_(std::move(data_dir)) {}

std::filesystem::path FaceStore::config_path() const {
    return data_dir_ / "config.json";
}

std::filesystem::path FaceStore::user_dir(std::string_view user) const {
    return data_dir_ / std::string(user);
}

std::filesystem::path FaceStore::user_templates_path(std::string_view user) const {
    return user_dir(user) / "templates.json";
}

bool FaceStore::load_config(Config& out, std::string& error) const {
    out = Config{};
    std::string raw;
    bool exists = false;
    if (!read_file_contents(config_path(), raw, exists, error)) {
        return false;
    }
    if (!exists) {
        return true;
    }

    JsonValue doc;
    if (!parse_json(raw, doc, error) || !doc.is_object()) {
        if (error.empty()) error = "config.json root must be a JSON object";
        return false;
    }

    if (const auto* v = doc.find("enabled")) {
        if (!v->is_bool()) {
            error = "config.enabled must be boolean";
            return false;
        }
        out.enabled = v->as_bool();
    }
    if (const auto* v = doc.find("threshold")) {
        if (!v->is_number()) {
            error = "config.threshold must be number";
            return false;
        }
        out.threshold = v->as_double();
    }
    if (const auto* v = doc.find("verify_timeout_ms")) {
        if (!v->is_int()) {
            error = "config.verify_timeout_ms must be integer";
            return false;
        }
        int64_t raw_val = v->as_int();
        if (raw_val < 500 || raw_val > 30000) {
            error = "config verify_timeout_ms must be in [500, 30000]";
            return false;
        }
        out.verify_timeout_ms = static_cast<int>(raw_val);
    }
    if (const auto* v = doc.find("cooldown_ms")) {
        if (!v->is_int()) {
            error = "config.cooldown_ms must be integer";
            return false;
        }
        int64_t raw_val = v->as_int();
        if (raw_val < 0 || raw_val > 60000) {
            error = "config cooldown_ms must be in [0, 60000]";
            return false;
        }
        out.cooldown_ms = static_cast<int>(raw_val);
    }
    if (const auto* v = doc.find("initial_exposure")) {
        if (!v->is_int()) {
            error = "config.initial_exposure must be integer";
            return false;
        }
        int64_t raw_val = v->as_int();
        if (raw_val < 60 || raw_val > 600) {
            error = "config initial_exposure must be in [60, 600]";
            return false;
        }
        out.initial_exposure = static_cast<int>(raw_val);
    }

    return validate_config(out, error);
}

bool FaceStore::save_config(const Config& cfg, std::string& error) const {
    if (!validate_config(cfg, error)) {
        return false;
    }
    JsonValue doc = JsonValue::object();
    doc.set("enabled", cfg.enabled);
    doc.set("threshold", cfg.threshold);
    doc.set("verify_timeout_ms", cfg.verify_timeout_ms);
    doc.set("cooldown_ms", cfg.cooldown_ms);
    doc.set("initial_exposure", cfg.initial_exposure);

    std::string json = serialize_json(doc, true) + "\n";
    return atomic_write_file_0600(config_path(), json, error);
}

bool FaceStore::load_user_templates(std::string_view user,
                                    UserTemplates& out,
                                    std::string& error) const {
    out = UserTemplates{};
    if (!is_valid_username(user)) {
        error = "invalid username";
        return false;
    }

    std::string raw;
    bool exists = false;
    if (!read_file_contents(user_templates_path(user), raw, exists, error)) {
        return false;
    }
    if (!exists) {
        return true;
    }

    JsonValue doc;
    if (!parse_json(raw, doc, error) || !doc.is_object()) {
        if (error.empty()) error = "templates.json root must be a JSON object";
        return false;
    }

    if (const auto* arr = doc.find("templates")) {
        if (!arr->is_array()) {
            error = "templates field must be an array";
            return false;
        }
        for (const auto& item : arr->as_array()) {
            if (!item.is_object()) {
                error = "template entry must be an object";
                return false;
            }
            const auto* id = item.find("id");
            const auto* label = item.find("label");
            const auto* created_at = item.find("created_at");
            const auto* emb = item.find("embedding");
            const auto* quality = item.find("quality");

            if (!id || !id->is_string() || !is_valid_template_id(id->as_string())) {
                error = "invalid template id in store";
                return false;
            }
            if (!label || !label->is_string() || !is_valid_label(label->as_string())) {
                error = "invalid template label in store";
                return false;
            }
            if (!created_at || !created_at->is_string()) {
                error = "invalid template created_at in store";
                return false;
            }
            if (!emb || !emb->is_array() || emb->as_array().size() != kEmbeddingDim) {
                error = "template embedding must have 128 floats";
                return false;
            }
            if (!quality || !quality->is_number()) {
                error = "invalid template quality in store";
                return false;
            }

            FaceTemplate tpl{};
            tpl.id = id->as_string();
            tpl.label = label->as_string();
            tpl.created_at = created_at->as_string();
            tpl.quality = quality->as_double();
            for (size_t i = 0; i < kEmbeddingDim; ++i) {
                const auto& ev = emb->as_array()[i];
                if (!ev.is_number()) {
                    error = "embedding element must be numeric";
                    return false;
                }
                double d = ev.as_double();
                if (!std::isfinite(d)) {
                    error = "non-finite embedding value";
                    return false;
                }
                tpl.embedding[i] = static_cast<float>(d);
            }
            out.templates.push_back(std::move(tpl));
        }
    }

    if (const auto* la = doc.find("last_auth")) {
        if (!la->is_null()) {
            if (!la->is_object()) {
                error = "last_auth must be object or null";
                return false;
            }
            const auto* res = la->find("result");
            const auto* ts = la->find("timestamp");
            const auto* score = la->find("score");
            const auto* lat = la->find("latency_ms");
            if (res && res->is_string() && ts && ts->is_string() &&
                score && score->is_number() && lat && lat->is_int()) {
                LastAuthRecord rec{};
                rec.result = res->as_string();
                rec.timestamp = ts->as_string();
                rec.score = score->as_double();
                rec.latency_ms = lat->as_int();
                out.last_auth = std::move(rec);
            }
        }
    }

    return true;
}

bool FaceStore::save_user_templates(std::string_view user,
                                    const UserTemplates& data,
                                    std::string& error) const {
    if (!is_valid_username(user)) {
        error = "invalid username";
        return false;
    }

    if (!ensure_dir_0700(data_dir_, error)) {
        return false;
    }

    JsonValue arr = JsonValue::array();
    for (const auto& tpl : data.templates) {
        if (!is_valid_template_id(tpl.id)) {
            error = "invalid template id";
            return false;
        }
        if (!is_valid_label(tpl.label)) {
            error = "invalid template label";
            return false;
        }
        JsonValue item = JsonValue::object();
        item.set("id", tpl.id);
        item.set("label", tpl.label);
        item.set("created_at", tpl.created_at);
        JsonValue emb = JsonValue::array();
        for (float f : tpl.embedding) {
            if (!std::isfinite(f)) {
                error = "non-finite embedding value";
                return false;
            }
            emb.push_back(static_cast<double>(f));
        }
        item.set("embedding", std::move(emb));
        item.set("quality", tpl.quality);
        arr.push_back(std::move(item));
    }

    JsonValue doc = JsonValue::object();
    doc.set("templates", std::move(arr));
    if (data.last_auth.has_value()) {
        JsonValue la = JsonValue::object();
        la.set("result", data.last_auth->result);
        la.set("timestamp", data.last_auth->timestamp);
        la.set("score", data.last_auth->score);
        la.set("latency_ms", data.last_auth->latency_ms);
        doc.set("last_auth", std::move(la));
    } else {
        doc.set("last_auth", nullptr);
    }

    std::string json = serialize_json(doc, true) + "\n";
    return atomic_write_file_0600(user_templates_path(user), json, error);
}

bool FaceStore::add_template(std::string_view user, const FaceTemplate& tpl, std::string& error) const {
    if (!is_valid_username(user)) {
        error = "invalid username";
        return false;
    }
    if (!is_valid_template_id(tpl.id)) {
        error = "invalid template id";
        return false;
    }
    if (!is_valid_label(tpl.label)) {
        error = "invalid template label";
        return false;
    }
    UserTemplates data;
    if (!load_user_templates(user, data, error)) return false;
    data.templates.push_back(tpl);
    return save_user_templates(user, data, error);
}

bool FaceStore::delete_template(std::string_view user,
                                std::string_view id,
                                bool& removed,
                                std::string& error) const {
    removed = false;
    if (!is_valid_username(user)) {
        error = "invalid username";
        return false;
    }
    if (!is_valid_template_id(id)) {
        error = "invalid template id";
        return false;
    }
    UserTemplates data;
    if (!load_user_templates(user, data, error)) return false;
    auto old_size = data.templates.size();
    data.templates.erase(
        std::remove_if(data.templates.begin(), data.templates.end(),
                       [&](const FaceTemplate& t) { return t.id == id; }),
        data.templates.end());
    removed = (data.templates.size() != old_size);
    if (!removed) return true;
    return save_user_templates(user, data, error);
}

bool FaceStore::clear_templates(std::string_view user,
                                size_t& removed_count,
                                std::string& error) const {
    removed_count = 0;
    if (!is_valid_username(user)) {
        error = "invalid username";
        return false;
    }
    UserTemplates data;
    if (!load_user_templates(user, data, error)) return false;
    removed_count = data.templates.size();
    data.templates.clear();
    return save_user_templates(user, data, error);
}

bool FaceStore::record_last_auth(std::string_view user,
                                 const LastAuthRecord& rec,
                                 std::string& error) const {
    if (!is_valid_username(user)) {
        error = "invalid username";
        return false;
    }
    UserTemplates data;
    if (!load_user_templates(user, data, error)) return false;
    data.last_auth = rec;
    return save_user_templates(user, data, error);
}

}  // namespace omarchy::face
