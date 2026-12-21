#include "qwen4/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <sstream>

namespace qwen4 {

namespace {

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.append("\xEF\xBF\xBD");
    }
}

void dump_impl(const Json& j, std::string& out, int indent, int depth) {
    if (j.is_null()) {
        out.append("null");
    } else if (j.is_bool()) {
        out.append(j.as_bool() ? "true" : "false");
    } else if (j.is_int()) {
        char buf[32];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), j.as_int());
        out.append(buf, static_cast<size_t>(ptr - buf));
    } else if (j.is_double()) {
        double v = j.as_double();
        if (!std::isfinite(v)) {
            out.append("null");
        } else {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", v);
            out.append(buf);
        }
    } else if (j.is_string()) {
        out.push_back('"');
        out.append(json_escape_string(j.as_string()));
        out.push_back('"');
    } else if (j.is_array()) {
        const auto& arr = j.as_array();
        out.push_back('[');
        if (!arr.empty()) {
            for (size_t i = 0; i < arr.size(); ++i) {
                if (i > 0) out.push_back(',');
                if (indent >= 0) {
                    out.push_back('\n');
                    out.append(static_cast<size_t>((depth + 1) * indent), ' ');
                }
                dump_impl(arr[i], out, indent, depth + 1);
            }
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<size_t>(depth * indent), ' ');
            }
        }
        out.push_back(']');
    } else if (j.is_object()) {
        const auto& obj = j.as_object();
        out.push_back('{');
        if (!obj.empty()) {
            size_t i = 0;
            for (const auto& [k, v] : obj) {
                if (i++ > 0) out.push_back(',');
                if (indent >= 0) {
                    out.push_back('\n');
                    out.append(static_cast<size_t>((depth + 1) * indent), ' ');
                }
                out.push_back('"');
                out.append(json_escape_string(k));
                out.push_back('"');
                out.append(indent >= 0 ? ": " : ":");
                dump_impl(v, out, indent, depth + 1);
            }
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<size_t>(depth * indent), ' ');
            }
        }
        out.push_back('}');
    }
}

class Parser {
public:
    explicit Parser(std::string_view src) : src_(src) {}

    Json parse() {
        skip_ws();
        Json v = parse_value(0);
        skip_ws();
        if (pos_ != src_.size()) {
            throw JsonParseError("Unexpected trailing data at offset " + std::to_string(pos_));
        }
        return v;
    }

private:
    void skip_ws() {
        while (pos_ < src_.size()) {
            unsigned char c = static_cast<unsigned char>(src_[pos_]);
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    char peek() const {
        if (pos_ >= src_.size()) {
            throw JsonParseError("Unexpected end of JSON input");
        }
        return src_[pos_];
    }

    char get() {
        char c = peek();
        ++pos_;
        return c;
    }

    uint32_t parse_hex4() {
        if (pos_ + 4 > src_.size()) {
            throw JsonParseError("Truncated \\u escape");
        }
        uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            char c = src_[pos_++];
            val <<= 4;
            if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(c - 'A' + 10);
            else throw JsonParseError("Invalid hex digit in \\u escape");
        }
        return val;
    }

    std::string parse_string() {
        if (get() != '"') {
            throw JsonParseError("Expected '\"'");
        }
        std::string out;
        while (pos_ < src_.size()) {
            char c = src_[pos_++];
            if (c == '"') return out;
            if (c == '\\') {
                if (pos_ >= src_.size()) throw JsonParseError("Truncated escape sequence");
                char e = src_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = parse_hex4();
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (pos_ + 2 <= src_.size() && src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
                                pos_ += 2;
                                uint32_t low = parse_hex4();
                                if (low >= 0xDC00 && low <= 0xDFFF) {
                                    cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                                }
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        throw JsonParseError(std::string("Invalid escape sequence \\") + e);
                }
            } else if (static_cast<unsigned char>(c) < 0x20) {
                throw JsonParseError("Unescaped control character in string");
            } else {
                out.push_back(c);
            }
        }
        throw JsonParseError("Unterminated string literal");
    }

    Json parse_number() {
        size_t start = pos_;
        if (src_[pos_] == '-') ++pos_;
        if (pos_ >= src_.size()) throw JsonParseError("Invalid number");
        if (src_[pos_] == '0') {
            ++pos_;
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        } else {
            throw JsonParseError("Invalid number");
        }
        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                throw JsonParseError("Invalid fraction in number");
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                throw JsonParseError("Invalid exponent in number");
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        std::string_view slice = src_.substr(start, pos_ - start);
        if (!is_float) {
            int64_t iv = 0;
            auto [ptr, ec] = std::from_chars(slice.data(), slice.data() + slice.size(), iv);
            if (ec == std::errc{} && ptr == slice.data() + slice.size()) {
                return Json(iv);
            }
        }
        std::string tmp(slice);
        char* endp = nullptr;
        double dv = std::strtod(tmp.c_str(), &endp);
        if (endp != tmp.c_str() + tmp.size()) {
            throw JsonParseError("Failed to parse floating point number");
        }
        return Json(dv);
    }

    Json parse_value(int depth) {
        if (depth > 256) throw JsonParseError("JSON nesting too deep");
        skip_ws();
        char c = peek();
        if (c == '"') return Json(parse_string());
        if (c == '{') {
            ++pos_;
            Json obj = Json::object();
            skip_ws();
            if (peek() == '}') {
                ++pos_;
                return obj;
            }
            for (;;) {
                skip_ws();
                std::string key = parse_string();
                skip_ws();
                if (get() != ':') throw JsonParseError("Expected ':' in object");
                Json val = parse_value(depth + 1);
                obj[std::move(key)] = std::move(val);
                skip_ws();
                char sep = get();
                if (sep == '}') break;
                if (sep != ',') throw JsonParseError("Expected ',' or '}' in object");
            }
            return obj;
        }
        if (c == '[') {
            ++pos_;
            Json arr = Json::array();
            skip_ws();
            if (peek() == ']') {
                ++pos_;
                return arr;
            }
            for (;;) {
                arr.push_back(parse_value(depth + 1));
                skip_ws();
                char sep = get();
                if (sep == ']') break;
                if (sep != ',') throw JsonParseError("Expected ',' or ']' in array");
            }
            return arr;
        }
        if (c == 't') {
            if (src_.substr(pos_, 4) == "true") {
                pos_ += 4;
                return Json(true);
            }
            throw JsonParseError("Invalid literal");
        }
        if (c == 'f') {
            if (src_.substr(pos_, 5) == "false") {
                pos_ += 5;
                return Json(false);
            }
            throw JsonParseError("Invalid literal");
        }
        if (c == 'n') {
            if (src_.substr(pos_, 4) == "null") {
                pos_ += 4;
                return Json(nullptr);
            }
            throw JsonParseError("Invalid literal");
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return parse_number();
        }
        throw JsonParseError(std::string("Unexpected character '") + c + "' at offset " + std::to_string(pos_));
    }

    std::string_view src_;
    size_t pos_ = 0;
};

}  // namespace

std::string json_escape_string(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out.append(buf);
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

std::string Json::dump(int indent) const {
    std::string out;
    dump_impl(*this, out, indent, 0);
    return out;
}

Json parse_json(std::string_view input) {
    return Parser(input).parse();
}

bool try_parse_json(std::string_view input, Json& out, std::string* error) {
    try {
        out = parse_json(input);
        return true;
    } catch (const std::exception& exc) {
        if (error) *error = exc.what();
        return false;
    }
}

}  // namespace qwen4
