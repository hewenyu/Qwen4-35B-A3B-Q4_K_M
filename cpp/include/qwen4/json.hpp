#pragma once

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace qwen4 {

class Json {
public:
    using Object = std::map<std::string, Json>;
    using Array = std::vector<Json>;
    using Value = std::variant<std::nullptr_t, bool, int64_t, double, std::string, Array, Object>;

    Json() : value_(nullptr) {}
    Json(std::nullptr_t) : value_(nullptr) {}
    Json(bool v) : value_(v) {}
    Json(int v) : value_(static_cast<int64_t>(v)) {}
    Json(int64_t v) : value_(v) {}
    Json(uint64_t v) : value_(static_cast<int64_t>(v)) {}
    Json(double v) : value_(v) {}
    Json(const char* v) : value_(std::string(v ? v : "")) {}
    Json(std::string v) : value_(std::move(v)) {}
    Json(std::string_view v) : value_(std::string(v)) {}
    Json(Array v) : value_(std::move(v)) {}
    Json(Object v) : value_(std::move(v)) {}

    static Json object() { return Json(Object{}); }
    static Json array() { return Json(Array{}); }

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(value_); }
    bool is_bool() const { return std::holds_alternative<bool>(value_); }
    bool is_int() const { return std::holds_alternative<int64_t>(value_); }
    bool is_double() const { return std::holds_alternative<double>(value_); }
    bool is_number() const { return is_int() || is_double(); }
    bool is_string() const { return std::holds_alternative<std::string>(value_); }
    bool is_array() const { return std::holds_alternative<Array>(value_); }
    bool is_object() const { return std::holds_alternative<Object>(value_); }

    bool as_bool(bool fallback = false) const {
        return is_bool() ? std::get<bool>(value_) : fallback;
    }
    int64_t as_int(int64_t fallback = 0) const {
        if (is_int()) return std::get<int64_t>(value_);
        if (is_double()) return static_cast<int64_t>(std::get<double>(value_));
        return fallback;
    }
    double as_double(double fallback = 0.0) const {
        if (is_double()) return std::get<double>(value_);
        if (is_int()) return static_cast<double>(std::get<int64_t>(value_));
        return fallback;
    }
    const std::string& as_string() const {
        static const std::string kEmpty;
        return is_string() ? std::get<std::string>(value_) : kEmpty;
    }
    std::string as_string_or(std::string_view fallback) const {
        return is_string() ? std::get<std::string>(value_) : std::string(fallback);
    }
    const Array& as_array() const {
        static const Array kEmpty;
        return is_array() ? std::get<Array>(value_) : kEmpty;
    }
    Array& as_array_mut() {
        if (!is_array()) value_ = Array{};
        return std::get<Array>(value_);
    }
    const Object& as_object() const {
        static const Object kEmpty;
        return is_object() ? std::get<Object>(value_) : kEmpty;
    }
    Object& as_object_mut() {
        if (!is_object()) value_ = Object{};
        return std::get<Object>(value_);
    }

    bool contains(const std::string& key) const {
        if (!is_object()) return false;
        return std::get<Object>(value_).contains(key);
    }

    const Json* find(const std::string& key) const {
        if (!is_object()) return nullptr;
        const auto& obj = std::get<Object>(value_);
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }

    Json& operator[](const std::string& key) {
        return as_object_mut()[key];
    }

    const Json& at(const std::string& key) const {
        static const Json kNull;
        const Json* p = find(key);
        return p ? *p : kNull;
    }

    void push_back(Json item) {
        as_array_mut().push_back(std::move(item));
    }

    size_t size() const {
        if (is_array()) return std::get<Array>(value_).size();
        if (is_object()) return std::get<Object>(value_).size();
        if (is_string()) return std::get<std::string>(value_).size();
        return 0;
    }

    bool empty() const { return size() == 0; }

    std::string dump(int indent = -1) const;

private:
    Value value_;
};

class JsonParseError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

Json parse_json(std::string_view input);
bool try_parse_json(std::string_view input, Json& out, std::string* error = nullptr);
std::string json_escape_string(std::string_view s);

}  // namespace qwen4
