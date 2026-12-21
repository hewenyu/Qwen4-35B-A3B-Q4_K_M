#include "qwen4/key_store.hpp"

#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#include "qwen4/sha256.hpp"

namespace qwen4 {

namespace {

int64_t now_unix() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace

KeyStore::KeyStore(std::filesystem::path store_path) : store_path_(std::move(store_path)) {}

bool KeyStore::load(std::string* error) {
    std::lock_guard<std::mutex> lk(mu_);
    if (store_path_.empty() || !std::filesystem::exists(store_path_)) {
        return true;
    }
    std::ifstream fh(store_path_);
    if (!fh.is_open()) {
        if (error) *error = "Cannot open key store: " + store_path_.string();
        return false;
    }
    std::ostringstream ss;
    ss << fh.rdbuf();
    Json root;
    if (!try_parse_json(ss.str(), root, error) || !root.is_object()) {
        return false;
    }
    keys_.clear();
    if (const Json* arr = root.find("keys"); arr && arr->is_array()) {
        for (const auto& item : arr->as_array()) {
            if (!item.is_object()) continue;
            ApiKeyRecord rec;
            rec.id = item.at("id").as_string();
            rec.label = item.at("label").as_string();
            rec.secret_hash = item.at("secret_hash").as_string();
            rec.prefix = item.at("prefix").as_string();
            rec.enabled = item.at("enabled").as_bool(true);
            rec.max_total_tokens = item.at("max_total_tokens").as_int(0);
            rec.created_at = item.at("created_at").as_int(0);
            rec.last_used_at = item.at("last_used_at").as_int(0);
            rec.requests = item.at("requests").as_int(0);
            rec.input_tokens = item.at("input_tokens").as_int(0);
            rec.cache_read_tokens = item.at("cache_read_tokens").as_int(0);
            rec.output_tokens = item.at("output_tokens").as_int(0);
            if (!rec.id.empty() && !rec.secret_hash.empty()) {
                keys_.push_back(std::move(rec));
            }
        }
    }
    return true;
}

bool KeyStore::save_locked(std::string* error) const {
    if (store_path_.empty()) return true;
    std::error_code ec;
    if (store_path_.has_parent_path()) {
        std::filesystem::create_directories(store_path_.parent_path(), ec);
    }

    Json root = Json::object();
    root["version"] = 1;
    Json arr = Json::array();
    for (const auto& r : keys_) {
        Json item = Json::object();
        item["id"] = r.id;
        item["label"] = r.label;
        item["secret_hash"] = r.secret_hash;
        item["prefix"] = r.prefix;
        item["enabled"] = r.enabled;
        item["max_total_tokens"] = r.max_total_tokens;
        item["created_at"] = r.created_at;
        item["last_used_at"] = r.last_used_at;
        item["requests"] = r.requests;
        item["input_tokens"] = r.input_tokens;
        item["cache_read_tokens"] = r.cache_read_tokens;
        item["output_tokens"] = r.output_tokens;
        arr.push_back(std::move(item));
    }
    root["keys"] = std::move(arr);
    std::string serialized = root.dump(2) + "\n";

    std::filesystem::path tmp = store_path_;
    tmp += ".tmp." + random_hex(4);
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        if (error) *error = "Failed to open temp key store: " + tmp.string();
        return false;
    }
    size_t written = 0;
    while (written < serialized.size()) {
        ssize_t n = ::write(fd, serialized.data() + written, serialized.size() - written);
        if (n <= 0) {
            ::close(fd);
            std::filesystem::remove(tmp, ec);
            if (error) *error = "Failed writing key store";
            return false;
        }
        written += static_cast<size_t>(n);
    }
    ::fsync(fd);
    ::close(fd);
    ::chmod(tmp.c_str(), 0600);
    std::filesystem::rename(tmp, store_path_, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        if (error) *error = "Failed replacing key store: " + ec.message();
        return false;
    }
    return true;
}

bool KeyStore::save(std::string* error) const {
    std::lock_guard<std::mutex> lk(mu_);
    return save_locked(error);
}

void KeyStore::register_bootstrap_key(std::string_view raw_secret, std::string_view label) {
    if (raw_secret.empty()) return;
    std::string digest = sha256_hex(raw_secret);
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& r : keys_) {
        if (constant_time_eq(r.secret_hash, digest)) return;
    }
    ApiKeyRecord rec;
    rec.id = "key_bootstrap_" + digest.substr(0, 8);
    rec.label = std::string(label);
    rec.secret_hash = std::move(digest);
    rec.prefix = std::string(raw_secret.substr(0, std::min<size_t>(14, raw_secret.size()))) + "...";
    rec.enabled = true;
    rec.created_at = now_unix();
    keys_.push_back(std::move(rec));
}

KeyStore::IssuedKey KeyStore::issue_key(std::string_view label, int64_t max_total_tokens, std::string* error) {
    std::string secret = "sk-ant-qwen4-" + random_urlsafe(24);
    ApiKeyRecord rec;
    rec.id = "key_" + random_hex(8);
    rec.label = label.empty() ? "default" : std::string(label);
    rec.secret_hash = sha256_hex(secret);
    rec.prefix = secret.substr(0, 18) + "...";
    rec.enabled = true;
    rec.max_total_tokens = max_total_tokens > 0 ? max_total_tokens : 0;
    rec.created_at = now_unix();

    std::lock_guard<std::mutex> lk(mu_);
    keys_.push_back(rec);
    save_locked(error);
    return IssuedKey{std::move(rec), std::move(secret)};
}

bool KeyStore::revoke_key(std::string_view key_id, std::string* error) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& r : keys_) {
        if (r.id == key_id) {
            r.enabled = false;
            save_locked(error);
            return true;
        }
    }
    if (error) *error = "Key ID not found: " + std::string(key_id);
    return false;
}

bool KeyStore::auth_required() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !keys_.empty();
}

AuthResult KeyStore::authenticate(std::string_view raw_secret) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (keys_.empty()) {
        return AuthResult{true, 200, {}, "open", "unauthenticated"};
    }
    if (raw_secret.empty()) {
        return AuthResult{false, 401, "Missing API key (provide x-api-key or Authorization: Bearer)", {}, {}};
    }
    std::string digest = sha256_hex(raw_secret);
    for (const auto& r : keys_) {
        if (constant_time_eq(r.secret_hash, digest)) {
            if (!r.enabled) {
                return AuthResult{false, 403, "API key has been revoked", r.id, r.label};
            }
            int64_t used = r.input_tokens + r.output_tokens;
            if (r.max_total_tokens > 0 && used >= r.max_total_tokens) {
                return AuthResult{false, 429, "API key token budget exhausted", r.id, r.label};
            }
            return AuthResult{true, 200, {}, r.id, r.label};
        }
    }
    return AuthResult{false, 401, "Invalid API key", {}, {}};
}

void KeyStore::record_usage(std::string_view key_id, const UsageDelta& delta) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& r : keys_) {
        if (r.id == key_id) {
            r.requests += 1;
            r.input_tokens += delta.input_tokens;
            r.cache_read_tokens += delta.cache_read_tokens;
            r.output_tokens += delta.output_tokens;
            r.last_used_at = now_unix();
            save_locked(nullptr);
            return;
        }
    }
}

std::vector<ApiKeyRecord> KeyStore::list_keys() const {
    std::lock_guard<std::mutex> lk(mu_);
    return keys_;
}

Json KeyStore::to_public_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    Json arr = Json::array();
    for (const auto& r : keys_) {
        Json item = Json::object();
        item["id"] = r.id;
        item["label"] = r.label;
        item["prefix"] = r.prefix;
        item["enabled"] = r.enabled;
        item["max_total_tokens"] = r.max_total_tokens;
        item["created_at"] = r.created_at;
        item["last_used_at"] = r.last_used_at;
        item["requests"] = r.requests;
        item["input_tokens"] = r.input_tokens;
        item["cache_read_tokens"] = r.cache_read_tokens;
        item["output_tokens"] = r.output_tokens;
        item["total_tokens"] = r.input_tokens + r.output_tokens;
        arr.push_back(std::move(item));
    }
    return arr;
}

}  // namespace qwen4
