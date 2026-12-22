#include "qwen4/basalt_pack.hpp"

#include <cstring>
#include <fstream>
#include <limits>

#include "qwen4/sha256.hpp"

namespace qwen4 {

namespace {

constexpr char kMagic[8] = {'B', 'A', 'S', 'A', 'L', 'T', 'M', 'F'};
constexpr uint32_t kExpectedVersion = 2;
constexpr size_t kHeaderSize = 64;
constexpr size_t kEntrySize = 128;
constexpr size_t kHeaderAreaBytes = 64 * 1024;
constexpr size_t kMaxSections = (kHeaderAreaBytes - kHeaderSize) / kEntrySize;

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64_le(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    return v;
}

struct ByteAlphabet {
    int16_t from_cp[324];
    ByteAlphabet() {
        for (auto& v : from_cp) v = -1;
        uint32_t next = 256;
        for (int b = 0; b < 256; ++b) {
            const bool plain = (b >= 33 && b <= 126) || (b >= 161 && b <= 172) || (b >= 174 && b <= 255);
            from_cp[plain ? static_cast<uint32_t>(b) : next++] = static_cast<int16_t>(b);
        }
    }
};

uint32_t next_utf8_cp(std::string_view s, size_t& i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        ++i;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
        uint32_t cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
        i += 2;
        return cp;
    }
    if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
        uint32_t cp = ((c & 0x0Fu) << 12) |
                      ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                      (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
        i += 3;
        return cp;
    }
    if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
        uint32_t cp = ((c & 0x07u) << 18) |
                      ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                      ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                      (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
        i += 4;
        return cp;
    }
    ++i;
    return 0xFFFDu;
}

void put_utf8_cp(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string unspell_gpt2_token(std::string_view key) {
    static const ByteAlphabet alpha;
    std::string out;
    out.reserve(key.size());
    for (size_t i = 0; i < key.size();) {
        uint32_t cp = next_utf8_cp(key, i);
        if (cp < 324 && alpha.from_cp[cp] >= 0) {
            out.push_back(static_cast<char>(alpha.from_cp[cp]));
        } else {
            put_utf8_cp(out, cp);
        }
    }
    return out;
}

size_t utf8_valid_prefix_len(std::string_view s) {
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t need = 0;
        if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        else {
            // Invalid leading byte; emit up to here + skip bad byte
            ++i;
            continue;
        }
        if (i + need > n) {
            // Incomplete multi-byte sequence at end of buffer; hold for next token.
            return i;
        }
        bool ok = true;
        for (size_t k = 1; k < need; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) {
                ok = false;
                break;
            }
        }
        i += ok ? need : 1;
    }
    return i;
}

}  // namespace

PackInspection inspect_basalt_pack(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) {
        throw PackValidationError("Pack file does not exist: " + path.string());
    }
    const uint64_t file_size = std::filesystem::file_size(path);
    if (file_size < kHeaderSize) {
        throw PackValidationError("Pack file truncated (< 64 bytes): " + path.string());
    }

    std::ifstream fh(path, std::ios::binary);
    if (!fh.is_open()) {
        throw PackValidationError("Unable to open pack file: " + path.string());
    }

    uint8_t header[kHeaderSize];
    fh.read(reinterpret_cast<char*>(header), kHeaderSize);
    if (fh.gcount() != static_cast<std::streamsize>(kHeaderSize)) {
        throw PackValidationError("Short read on BASALTMF header: " + path.string());
    }
    if (std::memcmp(header, kMagic, 8) != 0) {
        throw PackValidationError("Invalid BASALTMF magic in " + path.string());
    }
    const uint32_t version = read_u32_le(header + 8);
    if (version != kExpectedVersion) {
        throw PackValidationError("Unsupported BASALTMF version " + std::to_string(version) + " (expected 2)");
    }
    const uint32_t count = read_u32_le(header + 12);
    if (count == 0 || count > kMaxSections) {
        throw PackValidationError("Invalid BASALTMF section count: " + std::to_string(count));
    }

    const uint64_t table_end = kHeaderSize + static_cast<uint64_t>(count) * kEntrySize;
    if (file_size < table_end) {
        throw PackValidationError("Pack file truncated inside section table");
    }

    PackInspection info;
    info.path = path;
    info.file_bytes = file_size;
    info.version = version;

    std::vector<uint8_t> table(static_cast<size_t>(count) * kEntrySize);
    fh.read(reinterpret_cast<char*>(table.data()), static_cast<std::streamsize>(table.size()));
    if (static_cast<size_t>(fh.gcount()) != table.size()) {
        throw PackValidationError("Short read on BASALTMF section table");
    }

    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* entry = table.data() + static_cast<size_t>(i) * kEntrySize;
        size_t name_len = 0;
        while (name_len < 64 && entry[name_len] != 0) ++name_len;
        std::string name(reinterpret_cast<const char*>(entry), name_len);
        if (name.empty()) {
            throw PackValidationError("Empty section name at index " + std::to_string(i));
        }
        uint64_t offset = read_u64_le(entry + 64);
        uint64_t size = read_u64_le(entry + 72);
        if (offset > file_size || size > file_size - offset) {
            throw PackValidationError("Section '" + name + "' exceeds file size (" +
                                      std::to_string(offset) + " + " + std::to_string(size) +
                                      " > " + std::to_string(file_size) + ")");
        }
        std::string hash_hex = to_hex(entry + 80, 32);
        info.sections[name] = PackSection{name, offset, size, std::move(hash_hex)};
    }

    if (!info.sections.contains("meta")) {
        throw PackValidationError("Pack missing required 'meta' section");
    }
    const auto& meta_sec = info.sections.at("meta");
    if (meta_sec.size > 64 * 1024 * 1024) {
        throw PackValidationError("Pack 'meta' section unexpectedly large");
    }

    std::string meta_raw = read_pack_section(info, "meta");
    std::string actual_sha = sha256_hex(meta_raw);
    if (actual_sha != meta_sec.sha256_hex) {
        throw PackValidationError("Pack 'meta' SHA-256 mismatch: expected " + meta_sec.sha256_hex +
                                  ", got " + actual_sha);
    }

    try {
        info.meta = parse_json(meta_raw);
    } catch (const std::exception& exc) {
        throw PackValidationError(std::string("Pack 'meta' is invalid JSON: ") + exc.what());
    }

    if (const Json* kv = info.meta.find("gguf_kv")) {
        if (const Json* arch = kv->find("general.architecture"); arch && arch->is_string()) {
            info.architecture = arch->as_string();
        }
    }
    if (info.architecture.empty()) {
        if (const Json* arch = info.meta.find("architecture"); arch && arch->is_string()) {
            info.architecture = arch->as_string();
        }
    }
    info.model_name = info.meta.at("name").as_string_or("Qwen4-35B-A3B");
    info.has_vision = info.sections.contains("vision/mmproj");
    info.has_dflash2 = info.sections.contains("dflash2/data");
    info.has_tokenizer = info.sections.contains("tokenizer/vocab.json");
    return info;
}

std::string read_pack_section(const PackInspection& pack, const std::string& section_name) {
    auto it = pack.sections.find(section_name);
    if (it == pack.sections.end()) {
        throw PackValidationError("Section not found in pack: " + section_name);
    }
    const auto& sec = it->second;
    std::ifstream fh(pack.path, std::ios::binary);
    if (!fh.is_open()) {
        throw PackValidationError("Unable to open pack file: " + pack.path.string());
    }
    fh.seekg(static_cast<std::streamoff>(sec.offset), std::ios::beg);
    std::string data(static_cast<size_t>(sec.size), '\0');
    fh.read(data.data(), static_cast<std::streamsize>(sec.size));
    if (static_cast<uint64_t>(fh.gcount()) != sec.size) {
        throw PackValidationError("Short read on section '" + section_name + "'");
    }
    return data;
}

bool TokenDecoder::load_from_vocab_json(std::string_view vocab_json,
                                        std::string_view token_types_json,
                                        std::string* error) {
    Json vocab;
    if (!try_parse_json(vocab_json, vocab, error) || !vocab.is_object()) {
        if (error && error->empty()) *error = "vocab.json is not a JSON object";
        return false;
    }

    int64_t max_id = -1;
    for (const auto& [k, v] : vocab.as_object()) {
        (void)k;
        if (v.is_int() && v.as_int() > max_id) {
            max_id = v.as_int();
        }
    }
    if (max_id < 0 || max_id > 4000000) {
        if (error) *error = "vocab.json has invalid token ID range";
        return false;
    }

    raw_tokens_.assign(static_cast<size_t>(max_id + 1), std::string());
    token_types_.assign(static_cast<size_t>(max_id + 1), 1);

    if (!token_types_json.empty()) {
        Json types;
        if (try_parse_json(token_types_json, types, nullptr) && types.is_array()) {
            const auto& arr = types.as_array();
            for (size_t i = 0; i < arr.size() && i < token_types_.size(); ++i) {
                token_types_[i] = static_cast<uint8_t>(arr[i].as_int(1));
            }
        }
    }

    for (const auto& [tok_str, id_val] : vocab.as_object()) {
        int64_t id = id_val.as_int(-1);
        if (id < 0 || static_cast<size_t>(id) >= raw_tokens_.size()) continue;
        // Control tokens (type == 3) keep their literal UTF-8 text verbatim.
        if (token_types_[static_cast<size_t>(id)] == 3) {
            raw_tokens_[static_cast<size_t>(id)] = tok_str;
        } else {
            raw_tokens_[static_cast<size_t>(id)] = unspell_gpt2_token(tok_str);
        }
    }
    return true;
}

bool TokenDecoder::load_from_pack(const PackInspection& pack, std::string* error) {
    if (!pack.sections.contains("tokenizer/vocab.json")) {
        if (error) *error = "Pack does not contain tokenizer/vocab.json";
        return false;
    }
    try {
        std::string vocab = read_pack_section(pack, "tokenizer/vocab.json");
        std::string types;
        if (pack.sections.contains("tokenizer/token_type.json")) {
            types = read_pack_section(pack, "tokenizer/token_type.json");
        }
        return load_from_vocab_json(vocab, types, error);
    } catch (const std::exception& exc) {
        if (error) *error = exc.what();
        return false;
    }
}

std::string TokenDecoder::decode_token_bytes(int32_t token_id) const {
    if (token_id < 0 || static_cast<size_t>(token_id) >= raw_tokens_.size()) {
        return {};
    }
    return raw_tokens_[static_cast<size_t>(token_id)];
}

bool TokenDecoder::is_control_token(int32_t token_id) const {
    if (token_id < 0 || static_cast<size_t>(token_id) >= token_types_.size()) {
        return false;
    }
    return token_types_[static_cast<size_t>(token_id)] == 3;
}

int32_t TokenDecoder::find_token_id(std::string_view token) const {
    for (size_t i = 0; i < raw_tokens_.size(); ++i) {
        if (raw_tokens_[i] == token) {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

std::string TokenDecoder::StreamDecoder::push_token(int32_t token_id) {
    if (!vocab) return {};
    if (vocab->is_control_token(token_id)) {
        // Control tokens (e.g. <|im_end|>, <|endoftext|>) are stop markers, not user text,
        // except <think> / </think> / <tool_call> / </tool_call> which carry semantic structure.
        std::string tok = vocab->decode_token_bytes(token_id);
        if (tok == "<think>" || tok == "</think>" || tok == "<tool_call>" || tok == "</tool_call>") {
            pending_bytes.append(tok);
        } else {
            return {};
        }
    } else {
        pending_bytes.append(vocab->decode_token_bytes(token_id));
    }
    size_t valid = utf8_valid_prefix_len(pending_bytes);
    if (valid == 0) return {};
    std::string out = pending_bytes.substr(0, valid);
    pending_bytes.erase(0, valid);
    return out;
}

std::string TokenDecoder::StreamDecoder::flush() {
    std::string out = std::move(pending_bytes);
    pending_bytes.clear();
    return out;
}

}  // namespace qwen4
