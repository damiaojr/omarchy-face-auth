#include "core/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>

namespace omarchy::face {

const JsonValue* JsonValue::find(std::string_view key) const {
    if (!is_object()) return nullptr;
    for (const auto& kv : std::get<JsonObject>(value_)) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

JsonValue* JsonValue::find(std::string_view key) {
    if (!is_object()) return nullptr;
    for (auto& kv : std::get<JsonObject>(value_)) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

void JsonValue::set(std::string key, JsonValue val) {
    if (!is_object()) {
        value_ = JsonObject{};
    }
    auto& obj = std::get<JsonObject>(value_);
    for (auto& kv : obj) {
        if (kv.first == key) {
            kv.second = std::move(val);
            return;
        }
    }
    obj.emplace_back(std::move(key), std::move(val));
}

void JsonValue::push_back(JsonValue val) {
    if (!is_array()) {
        value_ = JsonArray{};
    }
    std::get<JsonArray>(value_).push_back(std::move(val));
}

namespace {

constexpr int kMaxJsonDepth = 64;

class Parser {
public:
    explicit Parser(std::string_view in) : in_(in) {}

    bool parse(JsonValue& out, std::string& err) {
        skip_ws();
        if (!parse_value(out, 0, err)) return false;
        skip_ws();
        if (pos_ != in_.size()) {
            err = "unexpected trailing characters at byte " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    std::string_view in_;
    size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < in_.size()) {
            char c = in_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool parse_value(JsonValue& out, int depth, std::string& err) {
        if (depth > kMaxJsonDepth) {
            err = "maximum JSON nesting depth exceeded";
            return false;
        }
        skip_ws();
        if (pos_ >= in_.size()) {
            err = "unexpected end of JSON input";
            return false;
        }
        char c = in_[pos_];
        if (c == 'n') return parse_literal("null", JsonValue(nullptr), out, err);
        if (c == 't') return parse_literal("true", JsonValue(true), out, err);
        if (c == 'f') return parse_literal("false", JsonValue(false), out, err);
        if (c == '"') {
            std::string s;
            if (!parse_string(s, err)) return false;
            out = JsonValue(std::move(s));
            return true;
        }
        if (c == '[') return parse_array(out, depth + 1, err);
        if (c == '{') return parse_object(out, depth + 1, err);
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out, err);

        err = std::string("unexpected character '") + c + "' at byte " + std::to_string(pos_);
        return false;
    }

    bool parse_literal(std::string_view lit, JsonValue val, JsonValue& out, std::string& err) {
        if (in_.substr(pos_, lit.size()) != lit) {
            err = "invalid token at byte " + std::to_string(pos_);
            return false;
        }
        pos_ += lit.size();
        out = std::move(val);
        return true;
    }

    bool parse_hex4(uint32_t& code, std::string& err) {
        if (pos_ + 4 > in_.size()) {
            err = "truncated unicode escape";
            return false;
        }
        code = 0;
        for (int i = 0; i < 4; ++i) {
            char c = in_[pos_++];
            code <<= 4;
            if (c >= '0' && c <= '9') {
                code |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                code |= static_cast<uint32_t>(10 + c - 'a');
            } else if (c >= 'A' && c <= 'F') {
                code |= static_cast<uint32_t>(10 + c - 'A');
            } else {
                err = "invalid hex digit in unicode escape";
                return false;
            }
        }
        return true;
    }

    static void append_utf8(std::string& s, uint32_t cp) {
        if (cp <= 0x7Fu) {
            s.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            s.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            s.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            s.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            s.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            s.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            s.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            s.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            s.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            s.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    bool parse_string(std::string& out, std::string& err) {
        if (pos_ >= in_.size() || in_[pos_] != '"') {
            err = "expected '\"'";
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < in_.size()) {
            unsigned char c = static_cast<unsigned char>(in_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20u) {
                err = "unescaped control character in string";
                return false;
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= in_.size()) {
                err = "unterminated escape sequence";
                return false;
            }
            char esc = in_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp, err)) return false;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2 > in_.size() || in_[pos_] != '\\' || in_[pos_ + 1] != 'u') {
                            err = "invalid high surrogate without low surrogate";
                            return false;
                        }
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!parse_hex4(low, err)) return false;
                        if (low < 0xDC00u || low > 0xDFFFu) {
                            err = "invalid low surrogate";
                            return false;
                        }
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        err = "unexpected lone low surrogate";
                        return false;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    err = "invalid escape character";
                    return false;
            }
        }
        err = "unterminated string literal";
        return false;
    }

    bool parse_number(JsonValue& out, std::string& err) {
        size_t start = pos_;
        if (in_[pos_] == '-') ++pos_;
        if (pos_ >= in_.size()) {
            err = "invalid number";
            return false;
        }
        if (in_[pos_] == '0') {
            ++pos_;
        } else if (in_[pos_] >= '1' && in_[pos_] <= '9') {
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
        } else {
            err = "invalid number";
            return false;
        }

        bool is_float = false;
        if (pos_ < in_.size() && in_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= in_.size() || in_[pos_] < '0' || in_[pos_] > '9') {
                err = "invalid fractional number";
                return false;
            }
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
        }
        if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < in_.size() && (in_[pos_] == '+' || in_[pos_] == '-')) ++pos_;
            if (pos_ >= in_.size() || in_[pos_] < '0' || in_[pos_] > '9') {
                err = "invalid exponent in number";
                return false;
            }
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
        }

        std::string_view token = in_.substr(start, pos_ - start);
        if (!is_float) {
            int64_t ival = 0;
            auto res = std::from_chars(token.data(), token.data() + token.size(), ival);
            if (res.ec == std::errc{} && res.ptr == token.data() + token.size()) {
                out = JsonValue(ival);
                return true;
            }
        }

        double dval = 0.0;
        auto dres = std::from_chars(token.data(), token.data() + token.size(), dval);
        if (dres.ec != std::errc{} || dres.ptr != token.data() + token.size() || !std::isfinite(dval)) {
            err = "number out of range";
            return false;
        }
        out = JsonValue(dval);
        return true;
    }

    bool parse_array(JsonValue& out, int depth, std::string& err) {
        ++pos_;  // '['
        JsonArray arr;
        skip_ws();
        if (pos_ < in_.size() && in_[pos_] == ']') {
            ++pos_;
            out = JsonValue(std::move(arr));
            return true;
        }
        while (true) {
            JsonValue elem;
            if (!parse_value(elem, depth, err)) return false;
            arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= in_.size()) {
                err = "unterminated array";
                return false;
            }
            if (in_[pos_] == ']') {
                ++pos_;
                out = JsonValue(std::move(arr));
                return true;
            }
            if (in_[pos_] != ',') {
                err = "expected ',' or ']' in array";
                return false;
            }
            ++pos_;
        }
    }

    bool parse_object(JsonValue& out, int depth, std::string& err) {
        ++pos_;  // '{'
        JsonValue obj = JsonValue::object();
        skip_ws();
        if (pos_ < in_.size() && in_[pos_] == '}') {
            ++pos_;
            out = std::move(obj);
            return true;
        }
        while (true) {
            skip_ws();
            std::string key;
            if (!parse_string(key, err)) return false;
            skip_ws();
            if (pos_ >= in_.size() || in_[pos_] != ':') {
                err = "expected ':' after object key";
                return false;
            }
            ++pos_;
            JsonValue val;
            if (!parse_value(val, depth, err)) return false;
            obj.set(std::move(key), std::move(val));
            skip_ws();
            if (pos_ >= in_.size()) {
                err = "unterminated object";
                return false;
            }
            if (in_[pos_] == '}') {
                ++pos_;
                out = std::move(obj);
                return true;
            }
            if (in_[pos_] != ',') {
                err = "expected ',' or '}' in object";
                return false;
            }
            ++pos_;
        }
    }
};

void write_escaped_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void write_indent(std::string& out, int indent) {
    out.append(static_cast<size_t>(indent), ' ');
}

void serialize_impl(const JsonValue& v, std::string& out, bool pretty, int indent) {
    if (v.is_null()) {
        out += "null";
    } else if (v.is_bool()) {
        out += v.as_bool() ? "true" : "false";
    } else if (v.is_int()) {
        out += std::to_string(v.as_int());
    } else if (v.is_double()) {
        double d = v.as_double();
        if (!std::isfinite(d)) {
            out += "null";
        } else {
            char buf[64];
            auto res = std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::general, 9);
            if (res.ec == std::errc{}) {
                out.append(buf, static_cast<size_t>(res.ptr - buf));
            } else {
                out += "null";
            }
        }
    } else if (v.is_string()) {
        write_escaped_string(out, v.as_string());
    } else if (v.is_array()) {
        const auto& arr = v.as_array();
        if (arr.empty()) {
            out += "[]";
            return;
        }
        out.push_back('[');
        for (size_t i = 0; i < arr.size(); ++i) {
            if (i > 0) out.push_back(',');
            if (pretty) {
                out.push_back('\n');
                write_indent(out, indent + 2);
            }
            serialize_impl(arr[i], out, pretty, indent + 2);
        }
        if (pretty) {
            out.push_back('\n');
            write_indent(out, indent);
        }
        out.push_back(']');
    } else if (v.is_object()) {
        const auto& obj = v.as_object();
        if (obj.empty()) {
            out += "{}";
            return;
        }
        out.push_back('{');
        for (size_t i = 0; i < obj.size(); ++i) {
            if (i > 0) out.push_back(',');
            if (pretty) {
                out.push_back('\n');
                write_indent(out, indent + 2);
            }
            write_escaped_string(out, obj[i].first);
            out += pretty ? ": " : ":";
            serialize_impl(obj[i].second, out, pretty, indent + 2);
        }
        if (pretty) {
            out.push_back('\n');
            write_indent(out, indent);
        }
        out.push_back('}');
    }
}

}  // namespace

bool parse_json(std::string_view input, JsonValue& out, std::string& error) {
    Parser parser(input);
    return parser.parse(out, error);
}

std::string serialize_json(const JsonValue& value, bool pretty) {
    std::string out;
    out.reserve(256);
    serialize_impl(value, out, pretty, 0);
    return out;
}

}  // namespace omarchy::face
