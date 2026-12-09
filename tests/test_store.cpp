#include "core/store.hpp"
#include "tests/test_common.hpp"

#include <sys/stat.h>

using namespace omarchy::face;
using namespace omarchy::face::test;

int main() {
    {
        // Strict username validation & path traversal rejection.
        EXPECT_TRUE(is_valid_username("anansi"));
        EXPECT_TRUE(is_valid_username("_svc-01"));
        EXPECT_TRUE(is_valid_username("a"));
        EXPECT_FALSE(is_valid_username(""));
        EXPECT_FALSE(is_valid_username("../root"));
        EXPECT_FALSE(is_valid_username("a/b"));
        EXPECT_FALSE(is_valid_username("Anansi"));
        EXPECT_FALSE(is_valid_username("0user"));
        EXPECT_FALSE(is_valid_username("user name"));
        EXPECT_FALSE(is_valid_username(std::string(33, 'a')));

        EXPECT_TRUE(is_valid_template_id("tpl_12345_abcd"));
        EXPECT_FALSE(is_valid_template_id(""));
        EXPECT_FALSE(is_valid_template_id("../bad"));
        EXPECT_FALSE(is_valid_template_id("bad id"));

        EXPECT_TRUE(is_valid_label("glasses on"));
        EXPECT_FALSE(is_valid_label(""));
        EXPECT_FALSE(is_valid_label("bad/label"));
        EXPECT_FALSE(is_valid_label("bad\nlabel"));
    }

    {
        ScopedTempDir tmp("store_roundtrip");
        FaceStore store(tmp.path / "data");
        std::string err;

        // Default config loads when file does not yet exist.
        Config cfg;
        EXPECT_TRUE(store.load_config(cfg, err));
        EXPECT_TRUE(cfg.enabled);
        EXPECT_NEAR(cfg.threshold, 0.48, 1e-6);
        EXPECT_EQ(cfg.verify_timeout_ms, 3000);
        EXPECT_EQ(cfg.cooldown_ms, 1500);
        EXPECT_EQ(cfg.initial_exposure, 450);

        // Save modified config & verify permissions (0700 dir, 0600 file).
        cfg.enabled = false;
        cfg.threshold = 0.52;
        EXPECT_TRUE(store.save_config(cfg, err));

        struct stat st_dir{};
        struct stat st_file{};
        EXPECT_EQ(::stat((tmp.path / "data").c_str(), &st_dir), 0);
        EXPECT_EQ(st_dir.st_mode & 0777, 0700u);
        EXPECT_EQ(::stat((tmp.path / "data" / "config.json").c_str(), &st_file), 0);
        EXPECT_EQ(st_file.st_mode & 0777, 0600u);

        Config reloaded;
        EXPECT_TRUE(store.load_config(reloaded, err));
        EXPECT_FALSE(reloaded.enabled);
        EXPECT_NEAR(reloaded.threshold, 0.52, 1e-6);

        // Reject path traversal username.
        UserTemplates ut;
        EXPECT_FALSE(store.load_user_templates("../etc", ut, err));

        // Add, reload, record last_auth, delete, clear round-trip.
        FaceTemplate tpl{};
        tpl.id = "tpl_test_1";
        tpl.label = "front desk";
        tpl.created_at = utc_now_iso8601();
        tpl.quality = 0.94;
        for (size_t i = 0; i < kEmbeddingDim; ++i) {
            tpl.embedding[i] = static_cast<float>(i) / 128.0f;
        }
        l2_normalize(tpl.embedding);

        EXPECT_TRUE(store.add_template("alice", tpl, err));
        EXPECT_TRUE(store.record_last_auth("alice", LastAuthRecord{"matched", utc_now_iso8601(), 0.77, 420}, err));

        struct stat st_user_dir{};
        struct stat st_tpl_file{};
        EXPECT_EQ(::stat((tmp.path / "data" / "alice").c_str(), &st_user_dir), 0);
        EXPECT_EQ(st_user_dir.st_mode & 0777, 0700u);
        EXPECT_EQ(::stat((tmp.path / "data" / "alice" / "templates.json").c_str(), &st_tpl_file), 0);
        EXPECT_EQ(st_tpl_file.st_mode & 0777, 0600u);

        EXPECT_TRUE(store.load_user_templates("alice", ut, err));
        EXPECT_EQ(ut.templates.size(), 1u);
        EXPECT_EQ(ut.templates[0].id, "tpl_test_1");
        EXPECT_EQ(ut.templates[0].label, "front desk");
        EXPECT_NEAR(ut.templates[0].quality, 0.94, 1e-5);
        EXPECT_NEAR(cosine_similarity(ut.templates[0].embedding, tpl.embedding), 1.0, 1e-5);
        EXPECT_TRUE(ut.last_auth.has_value());
        EXPECT_EQ(ut.last_auth->result, "matched");
        EXPECT_EQ(ut.last_auth->latency_ms, 420);

        bool removed = false;
        EXPECT_TRUE(store.delete_template("alice", "nonexistent", removed, err));
        EXPECT_FALSE(removed);
        EXPECT_TRUE(store.delete_template("alice", "tpl_test_1", removed, err));
        EXPECT_TRUE(removed);

        EXPECT_TRUE(store.add_template("alice", tpl, err));
        tpl.id = "tpl_test_2";
        EXPECT_TRUE(store.add_template("alice", tpl, err));
        size_t cleared = 0;
        EXPECT_TRUE(store.clear_templates("alice", cleared, err));
        EXPECT_EQ(cleared, 2u);
        EXPECT_TRUE(store.load_user_templates("alice", ut, err));
        EXPECT_EQ(ut.templates.size(), 0u);
    }

    return omarchy::face::test::g_failures == 0 ? 0 : 1;
}
