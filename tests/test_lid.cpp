#include "core/lid.hpp"
#include "tests/test_common.hpp"

#include <fstream>

using namespace omarchy::face;
using namespace omarchy::face::test;

int main() {
    {
        ScopedTempDir tmp("lid_open");
        auto lid0 = tmp.path / "LID0";
        std::filesystem::create_directories(lid0);
        std::ofstream(lid0 / "state") << "state:      open\n";
        EXPECT_FALSE(is_lid_closed(tmp.path));
    }

    {
        ScopedTempDir tmp("lid_closed");
        auto lid0 = tmp.path / "LID0";
        std::filesystem::create_directories(lid0);
        std::ofstream(lid0 / "state") << "state:      closed\n";
        EXPECT_TRUE(is_lid_closed(tmp.path));
    }

    {
        ScopedTempDir tmp("lid_multi");
        auto lid0 = tmp.path / "LID0";
        auto lid1 = tmp.path / "LID1";
        std::filesystem::create_directories(lid0);
        std::filesystem::create_directories(lid1);
        std::ofstream(lid0 / "state") << "state:      open\n";
        std::ofstream(lid1 / "state") << "state:      CLOSED\n";
        EXPECT_TRUE(is_lid_closed(tmp.path));
    }

    {
        // Missing path should gracefully return false.
        EXPECT_FALSE(is_lid_closed("/nonexistent/omarchy_face_lid_path"));
    }

    return omarchy::face::test::g_failures == 0 ? 0 : 1;
}
