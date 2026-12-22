#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "qwen4/json.hpp"

namespace qwen4 {

class PackValidationError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct PackSection {
    std::string name;
    uint64_t offset = 0;
    uint64_t size = 0;
    std::string sha256_hex;
};

struct PackInspection {
    std::filesystem::path path;
    uint64_t file_bytes = 0;
    uint32_t version = 0;
    std::string architecture;
    std::string model_name;
    bool has_vision = false;
    bool has_dflash2 = false;
    bool has_tokenizer = false;
    std::map<std::string, PackSection> sections;
    Json meta;
};

PackInspection inspect_basalt_pack(const std::filesystem::path& path);
std::string read_pack_section(const PackInspection& pack, const std::string& section_name);

class TokenDecoder {
public:
    bool load_from_vocab_json(std::string_view vocab_json, std::string_view token_types_json, std::string* error = nullptr);
    bool load_from_pack(const PackInspection& pack, std::string* error = nullptr);

    bool loaded() const { return !raw_tokens_.empty(); }
    size_t vocab_size() const { return raw_tokens_.size(); }
    std::string decode_token_bytes(int32_t token_id) const;
    bool is_control_token(int32_t token_id) const;
    int32_t find_token_id(std::string_view token) const;

    // Incremental UTF-8 decoder so split multi-byte characters are held until complete.
    struct StreamDecoder {
        const TokenDecoder* vocab = nullptr;
        std::string pending_bytes;

        std::string push_token(int32_t token_id);
        std::string flush();
    };

private:
    std::vector<std::string> raw_tokens_;
    std::vector<uint8_t> token_types_;
};

}  // namespace qwen4
