#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "qwen4/video_guard.hpp"

namespace qwen4 {

struct HardwareInfo {
    std::string gpu_name;
    int64_t vram_mib = 0;
    int64_t system_ram_mib = 0;
    int gpu_count = 1;
};

struct HardwarePreset {
    std::string name;
    std::string description;
    int64_t max_context = 262144;
    std::string kv_mode = "k8v4";
    int spec_window = 8;
    double prefill_cpu_share = 0.0;
    int64_t vram_reserve_mib = 600;
    int64_t conversation_cache_mib = 2048;
    int64_t conversation_cache_disk_mib = 16384;
    std::string vision_mode = "dynamic";
};

struct EngineLaunchOptions {
    std::string preset_name = "auto";
    std::string basalt_bin = "/opt/basalt/bin/basalt";
    std::vector<std::string> worker_prefix_args;
    std::string model_path = "/models/Qwen4-35B-A3B-Q4_K_M.basalt";
    std::string model_alias = "Qwen4-35B-A3B";
    std::string gpu = "0";
    std::string gpu_mode;
    std::string kv_mode;
    std::optional<int64_t> max_context;
    std::optional<int> spec_window;
    std::optional<double> prefill_cpu_share;
    std::optional<int64_t> vram_reserve_mib;
    std::optional<int64_t> ram_reserve_mib;
    std::optional<int64_t> conversation_cache_mib;
    std::optional<int64_t> conversation_cache_disk_mib;
    std::string conversation_cache_dir = "/data/conversations";
    std::string expert_profile_path = "/data/profiles/qwen4exp-40x256.prof";
    bool save_expert_profile = true;
    std::string vision_mode;
    int parallel_slots = 1;
    std::string default_reasoning_effort;
    std::string thinking_mode = "off";
    VideoPolicy video_policy;
};

const std::vector<HardwarePreset>& preset_registry();
void register_preset(HardwarePreset preset);
std::optional<HardwareInfo> detect_hardware();
HardwarePreset select_preset(std::string_view preset_name, const std::optional<HardwareInfo>& hardware);
EngineLaunchOptions launch_options_from_env();
std::vector<std::string> build_basalt_serve_args(const EngineLaunchOptions& options,
                                                 const HardwarePreset& preset,
                                                 bool include_existing_profile = true);

}  // namespace qwen4
