#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace qwen4 {

class Sha256 {
public:
    Sha256();
    void update(const uint8_t* data, size_t len);
    void update(std::string_view data);
    std::array<uint8_t, 32> finalize();

private:
    void transform(const uint8_t block[64]);

    uint32_t state_[8];
    uint64_t bit_len_ = 0;
    uint8_t buffer_[64];
    size_t buffer_len_ = 0;
};

std::array<uint8_t, 32> sha256_bytes(const uint8_t* data, size_t len);
std::array<uint8_t, 32> sha256_bytes(std::string_view data);
std::string sha256_hex(const uint8_t* data, size_t len);
std::string sha256_hex(std::string_view data);
std::string to_hex(const uint8_t* data, size_t len);

std::string random_hex(size_t num_bytes);
std::string random_urlsafe(size_t num_bytes);
bool constant_time_eq(std::string_view a, std::string_view b);

}  // namespace qwen4
