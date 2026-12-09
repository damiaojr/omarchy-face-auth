#pragma once

#include <filesystem>

namespace omarchy::face {

// Reads /proc/acpi/button/lid/*/state (or injected directory for unit tests).
// Returns true if any lid entry reports "closed". Returns false if no lid exists or all are open.
bool is_lid_closed(const std::filesystem::path& lid_root = "/proc/acpi/button/lid");

}  // namespace omarchy::face
