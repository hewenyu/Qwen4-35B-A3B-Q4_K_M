#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "qwen4/json.hpp"

namespace qwen4 {

struct ApiKeyRecord {
    std::string id;
    std::string label;
    std::string secret_hash;
    std::string prefix;
    bool enabled = true;
    int64_t max_total_tokens = 0;  // 0 = unlimited
    int64_t created_at = 0;
    int64_t last_used_at = 0;
    int64_t requests = 0;
    int64_t input_tokens = 0;
    int64_t cache_read_tokens = 0;
    int64_t output_tokens = 0;
};

struct AuthResult {
    bool ok = false;
    int http_status = 401;
    std::string error;
    std::string key_id;
    std::string label;
};

struct UsageDelta {
    int64_t input_tokens = 0;
    int64_t cache_read_tokens = 0;
    int64_t output_tokens = 0;
};

class KeyStore {
public:
    explicit KeyStore(std::filesystem::path store_path);

    bool load(std::string* error = nullptr);
    bool save(std::string* error = nullptr) const;

    // Ensures a static key (e.g., from BASALT_API_KEY env or keyfile) is accepted without writing plaintext.
    void register_bootstrap_key(std::string_view raw_secret, std::string_view label = "bootstrap");

    // Issues a fresh random API key (`sk-ant-qwen4-...`) and returns the plaintext secret ONCE.
    struct IssuedKey {
        ApiKeyRecord record;
        std::string plaintext_secret;
    };
    IssuedKey issue_key(std::string_view label, int64_t max_total_tokens = 0, std::string* error = nullptr);

    bool revoke_key(std::string_view key_id, std::string* error = nullptr);
    AuthResult authenticate(std::string_view raw_secret) const;
    void record_usage(std::string_view key_id, const UsageDelta& delta);

    bool auth_required() const;
    std::vector<ApiKeyRecord> list_keys() const;
    Json to_public_json() const;

private:
    bool save_locked(std::string* error) const;

    std::filesystem::path store_path_;
    mutable std::mutex mu_;
    std::vector<ApiKeyRecord> keys_;
};

}  // namespace qwen4
