#include "core/lid.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>

namespace omarchy::face {

namespace {

std::string to_lower_trim(std::string s) {
    auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return s;
}

}  // namespace

bool is_lid_closed(const std::filesystem::path& lid_root) {
    std::error_code ec;
    if (!std::filesystem::exists(lid_root, ec) || !std::filesystem::is_directory(lid_root, ec)) {
        return false;
    }

    for (const auto& entry : std::filesystem::directory_iterator(lid_root, ec)) {
        if (ec) break;
        if (!entry.is_directory(ec)) continue;
        auto state_path = entry.path() / "state";
        std::ifstream f(state_path);
        if (!f.is_open()) continue;

        std::string line;
        while (std::getline(f, line)) {
            auto colon = line.find(':');
            std::string val = (colon != std::string::npos) ? line.substr(colon + 1) : line;
            if (to_lower_trim(std::move(val)) == "closed") {
                return true;
            }
        }
    }
    return false;
}

}  // namespace omarchy::face
