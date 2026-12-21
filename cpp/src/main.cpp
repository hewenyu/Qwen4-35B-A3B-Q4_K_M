#include <atomic>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "qwen4/basalt_engine.hpp"
#include "qwen4/basalt_pack.hpp"
#include "qwen4/http_server.hpp"
#include "qwen4/json.hpp"
#include "qwen4/key_store.hpp"
#include "qwen4/pool_router.hpp"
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
        << "qwen4-gateway (Pure C++20 Anthropic Gateway + Multi-Colab Pool Router + Key Issuer)\n\n"
        << "Usage:\n"
        << "  qwen4-gateway serve [options]         Start C++ Anthropic server driving bin/basalt --serve\n"
        << "    --host <addr>                       Bind host (default 0.0.0.0)\n"
        << "    --port <port>                       Bind port (default BASALT_PORT or 18080)\n"
        << "    --model <path.basalt>               Path to .basalt v2 pack\n"
        << "    --basalt-bin <path>                 Path to C++/CUDA basalt binary\n"
        << "    --preset <name>                     auto|l4-24g|rtx4090-24g|rtx4080-16g|rtx4070-12g|l40s-48g\n"
        << "    --parallel <1..8>                   Concurrent batch slots (requires --kv int8 when >1)\n"
        << "    --kv <k8v4|int8|fp16|q4_0>          KV cache precision\n"
        << "    --keys-file <path.json>             API key ledger JSON (default /data/keys.json)\n"
        << "    --api-key <key>                     Bootstrap API key\n"
        << "    --api-key-file <path>               Read bootstrap API key from file\n"
        << "    --admin-key <key>                   Admin API key for /v1/admin/* endpoints\n\n"
        << "  qwen4-gateway pool [options]          Start Multi-Colab L4 Anthropic Pool Router & Key Issuer\n"
        << "    --host <addr>                       Bind host (default 127.0.0.1)\n"
        << "    --port <port>                       Bind port (default 18080)\n"
        << "    --backend <id=url[@key]>            Repeatable Colab L4 tunnel backend\n"
        << "    --pool-file <path.json>             Persisted pool backends JSON\n"
        << "    --keys-file <path.json>             API key ledger JSON\n"
        << "    --admin-key <key>                   Admin API key\n"
        << "    --probe-interval <sec>              Health check interval (default 15)\n\n"
        << "  qwen4-gateway key <action> [options]  Manage issued API keys\n"
        << "    create --label <name> [--max-tokens <N>] [--keys-file <path>]\n"
        << "    list   [--keys-file <path>]\n"
        << "    revoke --id <key_id> [--keys-file <path>]\n\n"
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

int cmd_key(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: qwen4-gateway key <create|list|revoke> [options]\n";
        return 2;
    }
    std::string action = argv[2];
    std::string keys_file = env_or("QWEN4_KEYS_FILE", "data/colab/keys.json");
    std::string label = "default";
    std::string key_id;
    int64_t max_tokens = 0;

    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::invalid_argument(a + " requires a value");
            return argv[++i];
        };
        if (a == "--keys-file") keys_file = next();
        else if (a == "--label") label = next();
        else if (a == "--id") key_id = next();
        else if (a == "--max-tokens") max_tokens = std::stoll(next());
    }

    qwen4::KeyStore ks(keys_file);
    std::string err;
    if (!ks.load(&err)) {
        std::cerr << "[qwen4-gateway] failed loading keys file: " << err << "\n";
        return 1;
    }

    if (action == "create") {
        auto issued = ks.issue_key(label, max_tokens, &err);
        if (!err.empty()) {
            std::cerr << "[qwen4-gateway] warning saving keys file: " << err << "\n";
        }
        qwen4::Json out = qwen4::Json::object();
        out["id"] = issued.record.id;
        out["label"] = issued.record.label;
        out["api_key"] = issued.plaintext_secret;
        out["max_total_tokens"] = issued.record.max_total_tokens;
        out["keys_file"] = keys_file;
        std::cout << out.dump(2) << "\n";
        return 0;
    }
    if (action == "list" || action == "usage") {
        std::cout << ks.to_public_json().dump(2) << "\n";
        return 0;
    }
    if (action == "revoke") {
        if (key_id.empty()) {
            std::cerr << "Error: --id <key_id> is required for revoke\n";
            return 2;
        }
        if (!ks.revoke_key(key_id, &err)) {
            std::cerr << "[qwen4-gateway] " << err << "\n";
            return 1;
        }
        std::cout << "{\"revoked\":true,\"id\":\"" << key_id << "\"}\n";
        return 0;
    }
    std::cerr << "Unknown key action: " << action << "\n";
    return 2;
}

int cmd_serve(int argc, char** argv) {
    try {
        auto opts = qwen4::launch_options_from_env();
        qwen4::GatewayServerConfig srv_cfg;
        srv_cfg.host = env_or("BASALT_HOST", "0.0.0.0");
        srv_cfg.port = std::stoi(env_or("BASALT_PORT", "18080"));
        srv_cfg.admin_key = env_or("QWEN4_ADMIN_KEY", "");
        srv_cfg.default_reasoning_effort = opts.default_reasoning_effort;
        srv_cfg.model_alias = opts.model_alias;

        std::string keys_file = env_or("QWEN4_KEYS_FILE", "/data/keys.json");
        std::string api_key = env_or("BASALT_API_KEY", "");
        std::string api_key_file = env_or("BASALT_API_KEY_FILE", "");

        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            auto next = [&]() -> std::string {
                if (i + 1 >= argc) throw std::invalid_argument(a + " requires a value");
                return argv[++i];
            };
            if (a == "--host") srv_cfg.host = next();
            else if (a == "--port") srv_cfg.port = std::stoi(next());
            else if (a == "--model") opts.model_path = next();
            else if (a == "--basalt-bin") opts.basalt_bin = next();
            else if (a == "--preset") opts.preset_name = next();
            else if (a == "--parallel") opts.parallel_slots = std::stoi(next());
            else if (a == "--kv") opts.kv_mode = next();
            else if (a == "--max-context") opts.max_context = std::stoll(next());
            else if (a == "--keys-file") keys_file = next();
            else if (a == "--api-key") api_key = next();
            else if (a == "--api-key-file") api_key_file = next();
            else if (a == "--admin-key") srv_cfg.admin_key = next();
        }

        if (!opts.expert_profile_path.empty()) {
            seed_expert_profile(opts.expert_profile_path);
        }

        auto hw = qwen4::detect_hardware();
        auto preset = qwen4::select_preset(opts.preset_name, hw);
        if (hw.has_value()) {
            std::cerr << "[qwen4-gateway] hardware=" << hw->gpu_name << " (" << hw->vram_mib
                      << " MiB VRAM, " << hw->system_ram_mib << " MiB RAM) -> preset=" << preset.name << "\n";
        } else {
            std::cerr << "[qwen4-gateway] hardware=unprobed -> preset=" << preset.name << "\n";
        }

        auto ks = std::make_shared<qwen4::KeyStore>(keys_file);
        std::string err;
        ks->load(&err);
        if (!api_key_file.empty()) {
            std::string file_key = read_first_line(api_key_file);
            if (!file_key.empty()) ks->register_bootstrap_key(file_key, "keyfile");
        }
        if (!api_key.empty()) {
            ks->register_bootstrap_key(api_key, "env");
        }
        if (srv_cfg.admin_key.empty() && !api_key.empty()) {
            srv_cfg.admin_key = api_key;
        }

        auto engine = std::make_shared<qwen4::BasaltEngine>(opts, preset);
        std::cerr << "[qwen4-gateway] starting C++/CUDA basalt engine (" << opts.basalt_bin << ")...\n";
        if (!engine->start(&err)) {
            std::cerr << "[qwen4-gateway] ERROR: failed to start basalt engine: " << err << "\n";
            return 1;
        }
        std::cerr << "[qwen4-gateway] basalt engine READY (ctx=" << engine->stats().max_context
                  << ", parallel=" << opts.parallel_slots << ")\n";

        qwen4::HttpServer server(srv_cfg, ks, engine, nullptr);
        if (!server.start(&err)) {
            std::cerr << "[qwen4-gateway] ERROR: failed to start HTTP server: " << err << "\n";
            engine->stop();
            return 1;
        }

        std::cerr << "[qwen4-gateway] Anthropic C++20 gateway listening on http://" << srv_cfg.host
                  << ":" << server.bound_port() << " (POST /v1/messages, zero Python)\n";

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

int cmd_pool(int argc, char** argv) {
    try {
        qwen4::GatewayServerConfig srv_cfg;
        srv_cfg.host = env_or("QWEN4_POOL_HOST", "127.0.0.1");
        srv_cfg.port = std::stoi(env_or("QWEN4_POOL_PORT", "18080"));
        srv_cfg.admin_key = env_or("QWEN4_ADMIN_KEY", "");
        srv_cfg.model_alias = env_or("BASALT_MODEL_ALIAS", "Qwen4-35B-A3B");

        std::string pool_file = env_or("QWEN4_POOL_FILE", "data/colab/pool.json");
        std::string keys_file = env_or("QWEN4_KEYS_FILE", "data/colab/keys.json");
        int probe_interval = 15;
        std::vector<std::string> cli_backends;

        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            auto next = [&]() -> std::string {
                if (i + 1 >= argc) throw std::invalid_argument(a + " requires a value");
                return argv[++i];
            };
            if (a == "--host") srv_cfg.host = next();
            else if (a == "--port") srv_cfg.port = std::stoi(next());
            else if (a == "--pool-file") pool_file = next();
            else if (a == "--keys-file") keys_file = next();
            else if (a == "--admin-key") srv_cfg.admin_key = next();
            else if (a == "--probe-interval") probe_interval = std::stoi(next());
            else if (a == "--backend") cli_backends.push_back(next());
        }

        auto ks = std::make_shared<qwen4::KeyStore>(keys_file);
        std::string err;
        ks->load(&err);
        if (std::string env_key = env_or("BASALT_API_KEY", ""); !env_key.empty()) {
            ks->register_bootstrap_key(env_key, "env");
            if (srv_cfg.admin_key.empty()) srv_cfg.admin_key = env_key;
        }

        auto pool = std::make_shared<qwen4::PoolRouter>(pool_file);
        pool->load_state(&err);
        for (const auto& spec : cli_backends) {
            auto eq = spec.find('=');
            if (eq == std::string::npos) {
                throw std::invalid_argument("Invalid --backend format (expected id=url[@key]): " + spec);
            }
            qwen4::BackendConfig cfg;
            cfg.id = spec.substr(0, eq);
            std::string rest = spec.substr(eq + 1);
            auto at = rest.rfind('@');
            if (at != std::string::npos && rest.find("://") < at) {
                cfg.base_url = rest.substr(0, at);
                cfg.api_key = rest.substr(at + 1);
            } else {
                cfg.base_url = rest;
            }
            pool->add_backend(std::move(cfg));
        }

        pool->start_health_probes(probe_interval);
        qwen4::HttpServer server(srv_cfg, ks, nullptr, pool);
        if (!server.start(&err)) {
            std::cerr << "[qwen4-gateway] ERROR: failed to start pool router: " << err << "\n";
            pool->stop_health_probes();
            return 1;
        }

        std::cerr << "[qwen4-gateway] Multi-Colab L4 Anthropic Pool Router listening on http://"
                  << srv_cfg.host << ":" << server.bound_port()
                  << " (" << pool->list_backends().size() << " backends registered)\n";

        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
        while (!g_stop_requested.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        server.stop();
        pool->stop_health_probes();
        return 0;
    } catch (const std::exception& exc) {
        std::cerr << "[qwen4-gateway] pool error: " << exc.what() << "\n";
        return 1;
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 2;
    }
    std::string cmd = argv[1];
    if (cmd == "serve") return cmd_serve(argc, argv);
    if (cmd == "pool") return cmd_pool(argc, argv);
    if (cmd == "key") return cmd_key(argc, argv);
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
