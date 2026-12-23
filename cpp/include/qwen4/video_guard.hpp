#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace qwen4 {

struct VideoPolicy {
    int max_width = 1920;
    int max_height = 1080;
    double max_source_fps = 60.0;
    double max_duration_seconds = 600.0;
};

struct VideoProbeResult {
    bool parsed = false;
    std::string container;
    int width = 0;
    int height = 0;
    double fps = 0.0;
    double duration_seconds = 0.0;
};

VideoProbeResult probe_video_container(const std::vector<uint8_t>& bytes);

bool validate_video_policy(const std::vector<uint8_t>& bytes,
                           const VideoPolicy& policy,
                           VideoProbeResult* probe_out = nullptr,
                           std::string* error = nullptr);

}  // namespace qwen4
