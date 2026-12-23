#include <atomic>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

#ifdef QWEN4_EMBED_ENGINE
#include "generate/run.hpp"
#endif

#include "qwen4/basalt_engine.hpp"
#include "qwen4/basalt_pack.hpp"
#include "qwen4/http_server.hpp"
#include "qwen4/json.hpp"
#include "qwen4/presets.hpp"

namespace {

std::atomic<bool> g_stop_requested{false};

void on_signal(int) {
    g_stop_requested.store(true);
}

std::string env_or(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return (v && *v != '\0') ? std::string(v) : std::string(fallback);
}

std::string read_first_line(const std::filesystem::path& p) {
    std::ifstream fh(p);
    std::string line;
    if (std::getline(fh, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
        }
    }
    return line;
}

void seed_expert_profile(const std::filesystem::path& target,
                         const std::filesystem::path& bundled = "/opt/basalt/data/profiles/qwen4exp-40x256.prof") {
    std::error_code ec;
    if (target.empty() || std::filesystem::is_regular_file(target, ec)) return;
    if (!std::filesystem::is_regular_file(bundled, ec)) return;
    if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path(), ec);
    std::filesystem::copy_file(bundled, target, ec);
    if (!ec) {
        std::cerr << "[qwen4-gateway] seeded calibrated hot-expert profile -> " << target.string() << "\n";
    }
}

void print_usage() {
    std::cout
        << "qwen4-gateway (Pure C++20 Zero-Python Upstream Anthropic Node & WebUI for Basalt-Ada)\n\n"
        << "Usage:\n"
        << "  qwen4-gateway serve [options]         Start C++20 Anthropic server + WebUI driving bin/basalt --serve\n"
        << "  qwen4-gateway ui [options]            Start WebUI control panel (allows downloading model before launch)\n"
        << "    --host <addr>                       Bind host (default 0.0.0.0)\n"
        << "    --port <port>                       Bind port (default BASALT_PORT or 18080)\n"
        << "    --model <path.basalt>               Path to .basalt v2 pack\n"
        << "    --basalt-bin <path>                 Path to C++/CUDA basalt binary\n"
        << "    --preset <name>                     auto|l4-24g|rtx4090-24g|rtx4080-16g|rtx4060ti-16g|rtx4070-12g|l40s-48g\n"
        << "    --parallel <1..8>                   Concurrent batch slots (requires --kv int8 when >1)\n"
        << "    --kv <q4_0|k8v4|int8|fp16>          KV cache precision\n"
        << "    --max-context <tokens>              Max context length\n"
        << "    --api-key <key>                     Single upstream API key\n"
        << "    --api-key-file <path>               Read single upstream API key from 0600 file\n"
        << "    --allow-no-model                    Start WebUI even if model file is not yet downloaded\n"
        << "    --open-browser                      Open WebUI in default browser on startup\n\n"
        << "  qwen4-gateway inspect-pack <path>     Verify BASALTMF v2 header and SHA-256 metadata\n"
        << "  qwen4-gateway render-args [--preset <name>] [--model <path>] [--parallel <N>] [--kv <mode>]\n";
}

int cmd_inspect_pack(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: qwen4-gateway inspect-pack <path.basalt>\n";
        return 2;
    }
    try {
        auto info = qwen4::inspect_basalt_pack(argv[2]);
        qwen4::Json out = qwen4::Json::object();
        out["path"] = info.path.string();
        out["file_bytes"] = static_cast<int64_t>(info.file_bytes);
        out["version"] = static_cast<int64_t>(info.version);
        out["architecture"] = info.architecture;
        out["model_name"] = info.model_name;
        out["has_vision"] = info.has_vision;
        out["has_dflash2"] = info.has_dflash2;
        out["has_tokenizer"] = info.has_tokenizer;
        out["section_count"] = static_cast<int64_t>(info.sections.size());
        std::cout << out.dump(2) << "\n";
        return 0;
    } catch (const std::exception& exc) {
        std::cerr << "[qwen4-gateway] pack validation failed: " << exc.what() << "\n";
        return 1;
    }
}

int cmd_render_args(int argc, char** argv) {
    try {
        auto opts = qwen4::launch_options_from_env();
        bool include_profile = false;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            auto next = [&]() -> std::string {
                if (i + 1 >= argc) throw std::invalid_argument(a + " requires a value");
                return argv[++i];
            };
            if (a == "--preset") opts.preset_name = next();
            else if (a == "--model") opts.model_path = next();
            else if (a == "--parallel") opts.parallel_slots = std::stoi(next());
            else if (a == "--kv") opts.kv_mode = next();
            else if (a == "--include-profile") include_profile = true;
        }
        auto hw = qwen4::detect_hardware();
        auto preset = qwen4::select_preset(opts.preset_name, hw);
        auto args = qwen4::build_basalt_serve_args(opts, preset, include_profile);
        qwen4::Json out = qwen4::Json::object();
        out["preset"] = preset.name;
        out["basalt_bin"] = opts.basalt_bin;
        qwen4::Json arr = qwen4::Json::array();
        for (const auto& x : args) arr.push_back(x);
        out["args"] = std::move(arr);
        std::cout << out.dump(2) << "\n";
        return 0;
    } catch (const std::exception& exc) {
        std::cerr << "[qwen4-gateway] render-args failed: " << exc.what() << "\n";
        return 1;
    }
}

std::filesystem::path current_executable_path(const char* argv0) {
#ifdef _WIN32
    char buf[4096];
    DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (n > 0 && n < sizeof(buf)) {
        return std::filesystem::path(std::string(buf, n));
    }
#elif defined(__linux__)
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return std::filesystem::path(buf);
    }
#endif
    std::error_code ec;
    if (argv0 && *argv0 != '\0') {
        auto p = std::filesystem::weakly_canonical(std::filesystem::path(argv0), ec);
        if (!ec && !p.empty()) return p;
        return std::filesystem::path(argv0);
    }
    return {};
}

std::filesystem::path apply_portable_desktop_defaults(qwen4::EngineLaunchOptions& opts,
                                                      const char* argv0,
                                                      bool ui_mode) {
    std::error_code ec;
    std::filesystem::path exe_path = current_executable_path(argv0);
    std::filesystem::path exe_dir = exe_path.parent_path();
    if (exe_dir.empty()) exe_dir = std::filesystem::current_path(ec);
#ifdef QWEN4_EMBED_ENGINE
    const char* explicit_bin_env = std::getenv("BASALT_BIN");
    if ((!explicit_bin_env || *explicit_bin_env == '\0') && !exe_path.empty()) {
        opts.basalt_bin = exe_path.string();
        opts.worker_prefix_args = {"--basalt-worker"};
    }
#else
    if (!std::filesystem::is_regular_file(opts.basalt_bin, ec)) {
#ifdef _WIN32
        auto local_bin = exe_dir / "basalt.exe";
#else
        auto local_bin = exe_dir / "basalt";
#endif
        if (std::filesystem::is_regular_file(local_bin, ec)) {
            opts.basalt_bin = local_bin.string();
        }
    }
#endif
#ifdef _WIN32
    const bool use_portable_paths = true;
#else
    const bool use_portable_paths = ui_mode;
#endif
    if (use_portable_paths && !std::filesystem::is_regular_file(opts.model_path, ec)) {
        opts.model_path = (exe_dir / "models" / "Qwen4-35B-A3B-Q4_K_M.basalt").string();
    }
    if (use_portable_paths && opts.conversation_cache_dir == "/data/conversations") {
        opts.conversation_cache_dir = (exe_dir / "data" / "conversations").string();
    }
    if (use_portable_paths && opts.expert_profile_path == "/data/profiles/qwen4exp-40x256.prof") {
        opts.expert_profile_path = (exe_dir / "profiles" / "qwen4exp-40x256.prof").string();
    }
    return exe_dir;
}

int cmd_serve(int argc, char** argv, bool ui_mode = false) {
    try {
        auto opts = qwen4::launch_options_from_env();
        qwen4::GatewayServerConfig srv_cfg;
        srv_cfg.host = env_or("BASALT_HOST", ui_mode ? "127.0.0.1" : "0.0.0.0");
        srv_cfg.port = std::stoi(env_or("BASALT_PORT", "18080"));
        srv_cfg.default_reasoning_effort = opts.default_reasoning_effort;
        auto tm = qwen4::parse_thinking_mode(opts.thinking_mode);
        if (!tm.has_value()) {
            throw std::invalid_argument("Invalid BASALT_THINKING_MODE: " + opts.thinking_mode);
        }
        srv_cfg.thinking_mode = *tm;
        srv_cfg.model_alias = opts.model_alias;
        srv_cfg.api_key = env_or("BASALT_API_KEY", "");
        srv_cfg.enable_webui = ui_mode;
        srv_cfg.video_policy = opts.video_policy;

        std::string api_key_file = env_or("BASALT_API_KEY_FILE", "");
        bool allow_no_model = ui_mode;
        bool open_browser = ui_mode;

        std::error_code ec;
        std::filesystem::path exe_dir = apply_portable_desktop_defaults(opts, argv[0], ui_mode);

        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            auto next = [&]() -> std::string {
                if (i + 1 >= argc) throw std::invalid_argument(a + " requires a value");
                return argv[++i];
            };
            if (a == "--host") srv_cfg.host = next();
            else if (a == "--port") srv_cfg.port = std::stoi(next());
            else if (a == "--model") opts.model_path = next();
            else if (a == "--basalt-bin") {
                opts.basalt_bin = next();
                opts.worker_prefix_args.clear();
            }
            else if (a == "--preset") opts.preset_name = next();
            else if (a == "--parallel") opts.parallel_slots = std::stoi(next());
            else if (a == "--kv") opts.kv_mode = next();
            else if (a == "--max-context") opts.max_context = std::stoll(next());
            else if (a == "--api-key") srv_cfg.api_key = next();
            else if (a == "--api-key-file") api_key_file = next();
            else if (a == "--thinking-mode") {
                std::string raw_tm = next();
                auto parsed_tm = qwen4::parse_thinking_mode(raw_tm);
                if (!parsed_tm.has_value()) throw std::invalid_argument("Invalid --thinking-mode: " + raw_tm);
                srv_cfg.thinking_mode = *parsed_tm;
            }
            else if (a == "--video-max-width") {
                opts.video_policy.max_width = std::stoi(next());
                srv_cfg.video_policy.max_width = opts.video_policy.max_width;
            }
            else if (a == "--video-max-height") {
                opts.video_policy.max_height = std::stoi(next());
                srv_cfg.video_policy.max_height = opts.video_policy.max_height;
            }
            else if (a == "--video-max-fps") {
                opts.video_policy.max_source_fps = std::stod(next());
                srv_cfg.video_policy.max_source_fps = opts.video_policy.max_source_fps;
            }
            else if (a == "--video-max-seconds") {
                opts.video_policy.max_duration_seconds = std::stod(next());
                srv_cfg.video_policy.max_duration_seconds = opts.video_policy.max_duration_seconds;
            }
            else if (a == "--allow-no-model") allow_no_model = true;
            else if (a == "--enable-webui") srv_cfg.enable_webui = true;
            else if (a == "--open-browser") open_browser = true;
            else if (a == "--no-browser") open_browser = false;
        }

        if (srv_cfg.models_dir.empty()) {
            std::filesystem::path mp(opts.model_path);
            srv_cfg.models_dir = mp.has_parent_path() ? mp.parent_path().string() : (exe_dir / "models").string();
        }

        if (srv_cfg.api_key.empty() && !api_key_file.empty()) {
            srv_cfg.api_key = read_first_line(api_key_file);
        }

        if (!opts.expert_profile_path.empty()) {
            seed_expert_profile(opts.expert_profile_path);
            seed_expert_profile(opts.expert_profile_path, exe_dir / "profiles" / "qwen4exp-40x256.prof");
        }

        auto hw = qwen4::detect_hardware();
        auto preset = qwen4::select_preset(opts.preset_name, hw);
        if (hw.has_value()) {
            std::cerr << "[qwen4-gateway] hardware=" << hw->gpu_name << " (" << hw->vram_mib
                      << " MiB VRAM, " << hw->system_ram_mib << " MiB RAM) -> preset=" << preset.name << "\n";
        } else {
            std::cerr << "[qwen4-gateway] hardware=unprobed -> preset=" << preset.name << "\n";
        }

        std::string err;
        auto engine = std::make_shared<qwen4::BasaltEngine>(opts, preset);
        bool model_present = std::filesystem::is_regular_file(opts.model_path, ec);
        if (model_present) {
            std::cerr << "[qwen4-gateway] starting C++/CUDA basalt engine (" << opts.basalt_bin << ")...\n";
            if (!engine->start(&err)) {
                if (!allow_no_model) {
                    std::cerr << "[qwen4-gateway] ERROR: failed to start basalt engine: " << err << "\n";
                    return 1;
                }
                std::cerr << "[qwen4-gateway] WARN: engine did not auto-start (" << err
                          << "); WebUI stays available for configuration.\n";
            } else {
                std::cerr << "[qwen4-gateway] basalt engine READY (ctx=" << engine->stats().max_context
                          << ", parallel=" << opts.parallel_slots << ")\n";
            }
        } else if (!allow_no_model) {
            std::cerr << "[qwen4-gateway] ERROR: model file not found: " << opts.model_path
                      << " (use `qwen4-gateway ui` to download from ModelScope via WebUI)\n";
            return 1;
        } else {
            std::cerr << "[qwen4-gateway] model not found yet (" << opts.model_path
                      << "); open WebUI to download from ModelScope and start the engine.\n";
        }

        qwen4::HttpServer server(srv_cfg, engine);
        if (!server.start(&err)) {
            std::cerr << "[qwen4-gateway] ERROR: failed to start HTTP server: " << err << "\n";
            engine->stop();
            return 1;
        }

        std::string ui_host = (srv_cfg.host == "0.0.0.0" || srv_cfg.host == "*") ? "127.0.0.1" : srv_cfg.host;
        std::string ui_url = "http://" + ui_host + ":" + std::to_string(server.bound_port());
        std::cerr << "[qwen4-gateway] Anthropic C++20 upstream + WebUI listening on " << ui_url
                  << " (GET / WebUI, POST /v1/messages, zero Python)\n";
#ifdef _WIN32
        if (open_browser) {
            ShellExecuteA(nullptr, "open", ui_url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
#else
        (void) open_browser;
#endif

        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
        while (!g_stop_requested.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        std::cerr << "[qwen4-gateway] shutting down cleanly...\n";
        server.stop();
        engine->stop();
        return 0;
    } catch (const std::exception& exc) {
        std::cerr << "[qwen4-gateway] fatal error: " << exc.what() << "\n";
        return 1;
    }
}

int cmd_ui(int argc, char** argv) {
    return cmd_serve(argc, argv, true);
}

}  // namespace

int main(int argc, char** argv) {
#ifdef QWEN4_EMBED_ENGINE
    if (argc >= 2 && std::string_view(argv[1]) == "--basalt-worker") {
        std::vector<char*> worker_argv;
        worker_argv.reserve(static_cast<size_t>(argc));
        worker_argv.push_back(argv[0]);
        for (int i = 2; i < argc; ++i) worker_argv.push_back(argv[i]);
        worker_argv.push_back(nullptr);
        return basalt::program::generate::run(static_cast<int>(worker_argv.size() - 1), worker_argv.data());
    }
#endif
    if (argc < 2) {
#ifdef _WIN32
        return cmd_ui(argc, argv);
#else
        print_usage();
        return 2;
#endif
    }
    std::string cmd = argv[1];
    if (cmd == "serve") return cmd_serve(argc, argv, false);
    if (cmd == "ui") return cmd_ui(argc, argv);
    if (cmd == "inspect-pack") return cmd_inspect_pack(argc, argv);
    if (cmd == "render-args") return cmd_render_args(argc, argv);
    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        print_usage();
        return 0;
    }
    std::cerr << "Unknown command: " << cmd << "\n";
    print_usage();
    return 2;
}
