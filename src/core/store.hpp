#pragma once

#include "core/vision.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace omarchy::face {

struct Config {
    bool enabled = true;
    double threshold = 0.48;
    int verify_timeout_ms = 3000;
    int cooldown_ms = 1500;
    int initial_exposure = 450;
};

struct FaceTemplate {
    std::string id;
    std::string label;
    std::string created_at;
    Embedding embedding{};
    double quality = 0.0;
};

struct LastAuthRecord {
    std::string result;
    std::string timestamp;
    double score = 0.0;
    int64_t latency_ms = 0;
};

struct UserTemplates {
    std::vector<FaceTemplate> templates;
    std::optional<LastAuthRecord> last_auth;
};

bool is_valid_username(std::string_view user);
bool is_valid_template_id(std::string_view id);
bool is_valid_label(std::string_view label);

std::string utc_now_iso8601();
std::string generate_template_id();

class FaceStore {
public:
    explicit FaceStore(std::filesystem::path data_dir);

    const std::filesystem::path& data_dir() const { return data_dir_; }

    bool load_config(Config& out, std::string& error) const;
    bool save_config(const Config& cfg, std::string& error) const;

    bool load_user_templates(std::string_view user, UserTemplates& out, std::string& error) const;
    bool save_user_templates(std::string_view user, const UserTemplates& data, std::string& error) const;

    bool add_template(std::string_view user, const FaceTemplate& tpl, std::string& error) const;
    bool delete_template(std::string_view user, std::string_view id, bool& removed, std::string& error) const;
    bool clear_templates(std::string_view user, size_t& removed_count, std::string& error) const;
    bool record_last_auth(std::string_view user, const LastAuthRecord& rec, std::string& error) const;

private:
    std::filesystem::path config_path() const;
    std::filesystem::path user_dir(std::string_view user) const;
    std::filesystem::path user_templates_path(std::string_view user) const;

    std::filesystem::path data_dir_;
};

}  // namespace omarchy::face
