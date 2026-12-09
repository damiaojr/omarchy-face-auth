#pragma once

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <type_traits>

namespace omarchy::face::test {

inline int g_failures = 0;

template <typename T>
void print_test_val(std::ostream& os, const T& v) {
    if constexpr (std::is_enum_v<T>) {
        os << static_cast<std::underlying_type_t<T>>(v);
    } else {
        os << v;
    }
}

#define EXPECT_TRUE(cond)                                                                \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE("     \
                      << #cond << ")\n";                                                 \
            ++omarchy::face::test::g_failures;                                           \
        }                                                                                \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

#define EXPECT_EQ(a, b)                                                                  \
    do {                                                                                 \
        const auto& _va = (a);                                                           \
        const auto& _vb = (b);                                                           \
        if (!(_va == _vb)) {                                                             \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ("       \
                      << #a << ", " << #b << "): got [";                                 \
            omarchy::face::test::print_test_val(std::cerr, _va);                         \
            std::cerr << "] vs [";                                                       \
            omarchy::face::test::print_test_val(std::cerr, _vb);                         \
            std::cerr << "]\n";                                                          \
            ++omarchy::face::test::g_failures;                                           \
        }                                                                                \
    } while (0)

#define EXPECT_NEAR(a, b, tol)                                                           \
    do {                                                                                 \
        double _va = static_cast<double>(a);                                             \
        double _vb = static_cast<double>(b);                                             \
        if (std::fabs(_va - _vb) > static_cast<double>(tol)) {                           \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_NEAR("     \
                      << #a << ", " << #b << ", " << #tol << "): got " << _va            \
                      << " vs " << _vb << "\n";                                          \
            ++omarchy::face::test::g_failures;                                           \
        }                                                                                \
    } while (0)

struct ScopedTempDir {
    std::filesystem::path path;

    explicit ScopedTempDir(const std::string& name) {
        std::filesystem::path base = std::filesystem::current_path() / "test_tmp";
        std::filesystem::create_directories(base);
        path = base / name;
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}  // namespace omarchy::face::test
