#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace omarchy::face {

class JsonValue;

using JsonArray = std::vector<JsonValue>;
using JsonObject = std::vector<std::pair<std::string, JsonValue>>;

class JsonValue {
public:
    using Variant = std::variant<
        std::nullptr_t,
        bool,
        int64_t,
        double,
        std::string,
        JsonArray,
        JsonObject>;

    JsonValue() : value_(nullptr) {}
    JsonValue(std::nullptr_t) : value_(nullptr) {}
    JsonValue(bool b) : value_(b) {}
    JsonValue(int v) : value_(static_cast<int64_t>(v)) {}
    JsonValue(int64_t v) : value_(v) {}
    JsonValue(uint32_t v) : value_(static_cast<int64_t>(v)) {}
    JsonValue(double v) : value_(v) {}
    JsonValue(const char* s) : value_(std::string(s)) {}
    JsonValue(std::string s) : value_(std::move(s)) {}
    JsonValue(JsonArray a) : value_(std::move(a)) {}
    JsonValue(JsonObject o) : value_(std::move(o)) {}

    static JsonValue object() { return JsonValue(JsonObject{}); }
    static JsonValue array() { return JsonValue(JsonArray{}); }

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(value_); }
    bool is_bool() const { return std::holds_alternative<bool>(value_); }
    bool is_int() const { return std::holds_alternative<int64_t>(value_); }
    bool is_double() const { return std::holds_alternative<double>(value_); }
    bool is_number() const { return is_int() || is_double(); }
    bool is_string() const { return std::holds_alternative<std::string>(value_); }
    bool is_array() const { return std::holds_alternative<JsonArray>(value_); }
    bool is_object() const { return std::holds_alternative<JsonObject>(value_); }

    bool as_bool() const { return std::get<bool>(value_); }
    int64_t as_int() const {
        if (is_int()) return std::get<int64_t>(value_);
        return static_cast<int64_t>(std::get<double>(value_));
    }
    double as_double() const {
        if (is_double()) return std::get<double>(value_);
        return static_cast<double>(std::get<int64_t>(value_));
    }
    const std::string& as_string() const { return std::get<std::string>(value_); }
    const JsonArray& as_array() const { return std::get<JsonArray>(value_); }
    JsonArray& as_array() { return std::get<JsonArray>(value_); }
    const JsonObject& as_object() const { return std::get<JsonObject>(value_); }
    JsonObject& as_object() { return std::get<JsonObject>(value_); }

    const JsonValue* find(std::string_view key) const;
    JsonValue* find(std::string_view key);
    bool contains(std::string_view key) const { return find(key) != nullptr; }
    void set(std::string key, JsonValue val);
    void push_back(JsonValue val);

private:
    Variant value_;
};

bool parse_json(std::string_view input, JsonValue& out, std::string& error);
std::string serialize_json(const JsonValue& value, bool pretty = false);

}  // namespace omarchy::face
