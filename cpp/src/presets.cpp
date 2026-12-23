#include "qwen4/presets.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace qwen4 {

namespace {

std::vector<HardwarePreset>& mutable_registry() {
    static std::vector<HardwarePreset> reg = {
        HardwarePreset{
            "l4-24g",
            "NVIDIA L4 24GB (Colab / Cloud Ada sm_89, 100% VRAM experts, 256K q4_0, DFlash2)",
            262144, "q4_0", 8, 0.0, 600, 2048, 16384, "dynamic"
        },
        HardwarePreset{
            "rtx4090-24g",
            "NVIDIA RTX 4090 24GB (100% VRAM experts, 256K k8v4, DFlash2)",
            262144, "k8v4", 8, 0.0, 768, 2048, 16384, "dynamic"
        },
        HardwarePreset{
            "rtx4080-16g",
            "NVIDIA RTX 4080 16GB (~64% VRAM experts + pinned RAM, 256K k8v4, DFlash2)",
            262144, "k8v4", 8, 0.0, 600, 2048, 16384, "dynamic"
        },
        HardwarePreset{
            "rtx4060ti-16g",
            "NVIDIA RTX 4060 Ti 16GB (~66% VRAM experts + pinned RAM, 256K q4_0, DFlash2)",
            262144, "q4_0", 8, 0.0, 512, 2048, 16384, "dynamic"
        },
        HardwarePreset{
            "rtx4070-12g",
            "NVIDIA RTX 4070 12GB (128K k8v4 + pinned RAM experts)",
            131072, "k8v4", 8, 0.0, 600, 1024, 8192, "dynamic"
        },
        HardwarePreset{
            "l40s-48g",
            "NVIDIA L40S 48GB (100% VRAM experts, 256K int8, high concurrency)",
            262144, "int8", 8, 0.0, 1024, 4096, 32768, "dynamic"
        },
    };
    return reg;
}

std::string to_lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string env_str(const char* name, std::string_view fallback = "") {
    const char* v = std::getenv(name);
    if (!v || *v == '\0') return std::string(fallback);
    return std::string(v);
}

std::optional<int64_t> env_opt_i64(const char* name, int64_t min_val) {
    std::string s = env_str(name);
    if (s.empty()) return std::nullopt;
    char* endp = nullptr;
    long long v = std::strtoll(s.c_str(), &endp, 10);
    if (endp == s.c_str() || *endp != '\0' || v < min_val) {
        throw std::invalid_argument(std::string("Invalid integer for ") + name + ": " + s);
    }
    return static_cast<int64_t>(v);
}

std::optional<double> env_opt_double(const char* name, double lo, double hi) {
    std::string s = env_str(name);
    if (s.empty()) return std::nullopt;
    char* endp = nullptr;
    double v = std::strtod(s.c_str(), &endp);
    if (endp == s.c_str() || *endp != '\0' || v < lo || v > hi) {
        throw std::invalid_argument(std::string("Invalid float for ") + name + ": " + s);
    }
    return v;
}

bool env_bool(const char* name, bool fallback) {
    std::string s = to_lower(env_str(name));
    if (s.empty()) return fallback;
    if (s == "1" || s == "true" || s == "yes" || s == "on") return true;
    if (s == "0" || s == "false" || s == "no" || s == "off") return false;
    throw std::invalid_argument(std::string("Invalid boolean for ") + name + ": " + s);
}

int64_t read_system_ram_mib() {
#ifdef _WIN32
    MEMORYSTATUSEX st{};
    st.dwLength = sizeof(st);
    if (GlobalMemoryStatusEx(&st)) {
        return static_cast<int64_t>(st.ullTotalPhys / (1024ull * 1024ull));
    }
    return 0;
#else
    std::ifstream meminfo("/proc/meminfo");
    std::string line;
    while (std::getline(meminfo, line)) {
        if (line.rfind("MemTotal:", 0) == 0) {
            std::istringstream iss(line.substr(9));
            int64_t kb = 0;
            if (iss >> kb) return kb / 1024;
        }
    }
    return 0;
#endif
}

}  // namespace

const std::vector<HardwarePreset>& preset_registry() {
    return mutable_registry();
}

void register_preset(HardwarePreset preset) {
    auto& reg = mutable_registry();
    for (auto& existing : reg) {
        if (existing.name == preset.name) {
            existing = std::move(preset);
            return;
        }
    }
    reg.push_back(std::move(preset));
}

std::optional<HardwareInfo> detect_hardware() {
#ifdef _WIN32
    FILE* pipe = _popen("nvidia-smi --query-gpu=name,memory.total --format=csv,noheader,nounits 2>NUL", "r");
#else
    FILE* pipe = popen("nvidia-smi --query-gpu=name,memory.total --format=csv,noheader,nounits 2>/dev/null", "r");
#endif
    if (!pipe) return std::nullopt;
    std::string output;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
        output.append(buf);
    }
#ifdef _WIN32
    int rc = _pclose(pipe);
#else
    int rc = pclose(pipe);
#endif
    if (rc != 0 || output.empty()) return std::nullopt;

    std::istringstream iss(output);
    std::string line;
    HardwareInfo hw;
    hw.gpu_count = 0;
    while (std::getline(iss, line)) {
        auto comma = line.find(',');
        if (comma == std::string::npos) continue;
        if (hw.gpu_count == 0) {
            hw.gpu_name = line.substr(0, comma);
            while (!hw.gpu_name.empty() && std::isspace(static_cast<unsigned char>(hw.gpu_name.back()))) {
                hw.gpu_name.pop_back();
            }
            hw.vram_mib = std::strtoll(line.c_str() + comma + 1, nullptr, 10);
        }
        ++hw.gpu_count;
    }
    if (hw.gpu_count == 0) return std::nullopt;
    hw.system_ram_mib = read_system_ram_mib();
    return hw;
}

HardwarePreset select_preset(std::string_view preset_name, const std::optional<HardwareInfo>& hardware) {
    const std::string key = to_lower(preset_name);
    const auto& reg = preset_registry();
    auto find_named = [&](std::string_view n) -> HardwarePreset {
        for (const auto& p : reg) {
            if (p.name == n) return p;
        }
        throw std::invalid_argument("Unknown hardware preset: " + std::string(n));
    };

    if (!key.empty() && key != "auto") {
        return find_named(key);
    }
    if (!hardware.has_value()) {
        return find_named("l4-24g");
    }

    const std::string gpu = to_lower(hardware->gpu_name);
    if (gpu.find("l40") != std::string::npos || hardware->vram_mib >= 40000) {
        return find_named("l40s-48g");
    }
    if (gpu.find("4090") != std::string::npos) {
        return find_named("rtx4090-24g");
    }
    if (gpu.find("l4") != std::string::npos || hardware->vram_mib >= 22000) {
        return find_named("l4-24g");
    }
    if (gpu.find("4060") != std::string::npos && hardware->vram_mib >= 14500) {
        return find_named("rtx4060ti-16g");
    }
    if (hardware->vram_mib >= 14500) {
        return find_named("rtx4080-16g");
    }
    return find_named("rtx4070-12g");
}

EngineLaunchOptions launch_options_from_env() {
    EngineLaunchOptions opts;
    opts.preset_name = env_str("BASALT_PRESET", "auto");
    opts.basalt_bin = env_str("BASALT_BIN", "/opt/basalt/bin/basalt");
    opts.model_path = env_str("BASALT_MODEL_PATH", "/models/Qwen4-35B-A3B-Q4_K_M.basalt");
    opts.model_alias = env_str("BASALT_MODEL_ALIAS", "Qwen4-35B-A3B");
    opts.gpu = env_str("BASALT_GPU", "0");
    opts.gpu_mode = env_str("BASALT_GPU_MODE", "");
    opts.kv_mode = env_str("BASALT_KV", "");
    opts.max_context = env_opt_i64("BASALT_MAX_CONTEXT", 512);
    if (auto spec = env_opt_i64("BASALT_SPEC", 0)) opts.spec_window = static_cast<int>(*spec);
    opts.prefill_cpu_share = env_opt_double("BASALT_PREFILL_CPU_SHARE", 0.0, 1.0);
    opts.vram_reserve_mib = env_opt_i64("BASALT_VRAM_RESERVE_MIB", 128);
    opts.ram_reserve_mib = env_opt_i64("BASALT_RAM_RESERVE_MIB", 0);
    opts.conversation_cache_mib = env_opt_i64("BASALT_CONVERSATION_CACHE_MIB", 0);
    opts.conversation_cache_disk_mib = env_opt_i64("BASALT_CONVERSATION_CACHE_DISK_MIB", 0);
    opts.conversation_cache_dir = env_str("BASALT_CONVERSATION_CACHE_DIR", "/data/conversations");
    opts.expert_profile_path = env_str("BASALT_EXPERT_PROFILE", "/data/profiles/qwen4exp-40x256.prof");
    if (to_lower(opts.expert_profile_path) == "off" || to_lower(opts.expert_profile_path) == "none") {
        opts.expert_profile_path.clear();
    }
    opts.save_expert_profile = env_bool("BASALT_EXPERT_PROFILE_SAVE", true);
    opts.vision_mode = env_str("BASALT_VISION", "");
    if (auto par = env_opt_i64("BASALT_PARALLEL", 1)) {
        if (*par > 8) throw std::invalid_argument("BASALT_PARALLEL must be 1..8 for qwen4exp");
        opts.parallel_slots = static_cast<int>(*par);
    }
    opts.default_reasoning_effort = env_str("BASALT_REASONING_EFFORT", "");
    opts.thinking_mode = env_str("BASALT_THINKING_MODE", "off");
    if (auto vw = env_opt_i64("BASALT_VIDEO_MAX_WIDTH", 64)) opts.video_policy.max_width = static_cast<int>(*vw);
    if (auto vh = env_opt_i64("BASALT_VIDEO_MAX_HEIGHT", 64)) opts.video_policy.max_height = static_cast<int>(*vh);
    if (auto vfps = env_opt_double("BASALT_VIDEO_MAX_FPS", 1.0, 240.0)) opts.video_policy.max_source_fps = *vfps;
    if (auto vsec = env_opt_double("BASALT_VIDEO_MAX_SECONDS", 1.0, 600.0)) opts.video_policy.max_duration_seconds = *vsec;
    return opts;
}

std::vector<std::string> build_basalt_serve_args(const EngineLaunchOptions& options,
                                                 const HardwarePreset& preset,
                                                 bool include_existing_profile) {
    std::string kv = to_lower(options.kv_mode.empty() ? preset.kv_mode : options.kv_mode);
    if (kv != "fp16" && kv != "int8" && kv != "q4_0" && kv != "k8v4") {
        throw std::invalid_argument("Invalid kv mode: " + kv);
    }
    if (options.parallel_slots < 1 || options.parallel_slots > 8) {
        throw std::invalid_argument("parallel_slots must be 1..8");
    }
    if (options.parallel_slots > 1 && kv != "int8") {
        throw std::invalid_argument("qwen4exp requires --kv int8 when parallel_slots > 1 (got kv=" + kv + ")");
    }

    const int64_t max_ctx = options.max_context.value_or(preset.max_context);
    const int spec = options.spec_window.value_or(options.parallel_slots > 1 ? 0 : preset.spec_window);
    const double prefill_cpu = options.prefill_cpu_share.value_or(preset.prefill_cpu_share);
    const int64_t vram_res = options.vram_reserve_mib.value_or(preset.vram_reserve_mib);
    const int64_t conv_ram = options.conversation_cache_mib.value_or(preset.conversation_cache_mib);
    const int64_t conv_disk = options.conversation_cache_disk_mib.value_or(preset.conversation_cache_disk_mib);
    const std::string vision = to_lower(options.vision_mode.empty() ? preset.vision_mode : options.vision_mode);

    std::vector<std::string> args = {
        "--serve",
        "--model", options.model_path,
        "--gpu", options.gpu,
        "--max-context", std::to_string(max_ctx),
        "--kv", kv,
        "--spec", std::to_string(spec),
        "--vram-reserve-mib", std::to_string(vram_res),
    };

    char cpu_buf[32];
    std::snprintf(cpu_buf, sizeof(cpu_buf), "%.2f", prefill_cpu);
    args.push_back("--prefill-cpu-share");
    args.push_back(cpu_buf);

    if (!options.gpu_mode.empty()) {
        args.push_back("--gpu-mode");
        args.push_back(options.gpu_mode);
    }
    if (options.ram_reserve_mib.has_value()) {
        args.push_back("--ram-reserve-mib");
        args.push_back(std::to_string(*options.ram_reserve_mib));
    }
    if (conv_ram > 0) {
        args.push_back("--conversation-cache-mib");
        args.push_back(std::to_string(conv_ram));
    }
    if (conv_disk > 0) {
        args.push_back("--conversation-cache-disk-mib");
        args.push_back(std::to_string(conv_disk));
        if (!options.conversation_cache_dir.empty()) {
            args.push_back("--conversation-cache-dir");
            args.push_back(options.conversation_cache_dir);
        }
    }
    if (!options.expert_profile_path.empty()) {
        if (include_existing_profile && std::filesystem::is_regular_file(options.expert_profile_path)) {
            args.push_back("--expert-profile");
            args.push_back(options.expert_profile_path);
        }
        if (options.save_expert_profile) {
            args.push_back("--expert-profile-save");
            args.push_back(options.expert_profile_path);
        }
    }
    if (options.parallel_slots > 1) {
        args.push_back("--batch");
        args.push_back(std::to_string(options.parallel_slots));
    }
    if (vision == "dynamic") {
        args.push_back("--vision");
    }
    return args;
}

}  // namespace qwen4
