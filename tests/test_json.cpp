#include "core/json.hpp"
#include "tests/test_common.hpp"

#include <clocale>

using namespace omarchy::face;

int main() {
    {
        JsonValue obj = JsonValue::object();
        obj.set("bool_t", true);
        obj.set("bool_f", false);
        obj.set("null_v", nullptr);
        obj.set("int_v", -42);
        obj.set("dbl_v", 0.48);
        obj.set("str_v", "hello \"world\"\nline2\\slash");
        JsonValue arr = JsonValue::array();
        arr.push_back(1);
        arr.push_back(2.5);
        arr.push_back("three");
        obj.set("arr", std::move(arr));

        std::string s = serialize_json(obj, false);
        JsonValue parsed;
        std::string err;
        EXPECT_TRUE(parse_json(s, parsed, err));
        EXPECT_TRUE(parsed.is_object());
        EXPECT_TRUE(parsed.find("bool_t")->as_bool());
        EXPECT_FALSE(parsed.find("bool_f")->as_bool());
        EXPECT_TRUE(parsed.find("null_v")->is_null());
        EXPECT_EQ(parsed.find("int_v")->as_int(), -42);
        EXPECT_NEAR(parsed.find("dbl_v")->as_double(), 0.48, 1e-6);
        EXPECT_EQ(parsed.find("str_v")->as_string(), "hello \"world\"\nline2\\slash");
        EXPECT_EQ(parsed.find("arr")->as_array().size(), 3u);
    }

    {
        // Unicode escape & surrogate pair.
        JsonValue v;
        std::string err;
        EXPECT_TRUE(parse_json("\"caf\\u00e9 \\uD83D\\uDE00\"", v, err));
        EXPECT_TRUE(v.is_string());
        EXPECT_EQ(v.as_string(), "caf\xC3\xA9 \xF0\x9F\x98\x80");
    }

    {
        // Reject malformed JSON and trailing tokens.
        JsonValue v;
        std::string err;
        EXPECT_FALSE(parse_json("{invalid}", v, err));
        EXPECT_FALSE(parse_json("{\"a\":1} trailing", v, err));
        EXPECT_FALSE(parse_json("", v, err));
        EXPECT_FALSE(parse_json("[1, 2,]", v, err));
    }

    {
        // Reject excessive nesting.
        std::string deep(100, '[');
        deep.append(100, ']');
        JsonValue v;
        std::string err;
        EXPECT_FALSE(parse_json(deep, v, err));
    }

    {
        // Locale-independent float parsing & serialization (from_chars / to_chars).
        const char* locales[] = {"pt_BR.UTF-8", "pt_BR.utf8", "de_DE.UTF-8", "fr_FR.UTF-8", ""};
        for (const char* loc : locales) {
            if (std::setlocale(LC_NUMERIC, loc) != nullptr) {
                JsonValue obj = JsonValue::object();
                obj.set("threshold", 0.48);
                obj.set("neg_sci", -1.2345e-3);
                std::string s = serialize_json(obj, false);
                EXPECT_TRUE(s.find("0.48") != std::string::npos);
                EXPECT_TRUE(s.find("0,48") == std::string::npos);

                JsonValue parsed;
                std::string err;
                EXPECT_TRUE(parse_json(s, parsed, err));
                EXPECT_NEAR(parsed.find("threshold")->as_double(), 0.48, 1e-6);
                EXPECT_NEAR(parsed.find("neg_sci")->as_double(), -1.2345e-3, 1e-9);
                break;
            }
        }
        std::setlocale(LC_NUMERIC, "C");
    }

    return omarchy::face::test::g_failures == 0 ? 0 : 1;
}
