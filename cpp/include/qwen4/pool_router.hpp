#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "qwen4/json.hpp"

namespace qwen4 {

struct BackendConfig {
    std::string id;
    std::string base_url;  // e.g. https://xxxx.trycloudflare.com or http://127.0.0.1:18081
    std::string api_key;
    int max_inflight = 4;
    int weight = 1;
};

struct BackendSnapshot {
    BackendConfig config;
    bool healthy = true;
    int64_t inflight = 0;
    int64_t total_requests = 0;
    int64_t failed_requests = 0;
    int64_t total_output_tokens = 0;
    double avg_latency_ms = 0.0;
    int64_t last_check_ts = 0;
    std::string last_error;
};

struct ProxyResult {
    int http_status = 502;
    std::string content_type = "application/json";
    std::string body;
    std::string backend_id;
    int64_t input_tokens = 0;
    int64_t cache_read_tokens = 0;
    int64_t output_tokens = 0;
    std::string error;
};

class PoolRouter {
public:
    explicit PoolRouter(std::filesystem::path state_path = {});
    ~PoolRouter();

    PoolRouter(const PoolRouter&) = delete;
    PoolRouter& operator=(const PoolRouter&) = delete;

    bool load_state(std::string* error = nullptr);
    bool save_state(std::string* error = nullptr) const;

    void add_backend(BackendConfig cfg);
    bool remove_backend(std::string_view id);
    std::vector<BackendSnapshot> list_backends() const;
    Json status_json() const;

    void start_health_probes(int interval_seconds = 15);
    void stop_health_probes();
    void probe_all_now();

    // Forward an Anthropic HTTP request with sticky prefix affinity + least-inflight routing + failover.
    // For streaming requests (`stream_callback != nullptr`), raw response bytes are forwarded immediately.
    ProxyResult forward(
        std::string_view method,
        std::string_view path,
        std::string_view request_body,
        std::string_view affinity_key,
        const std::function<bool(const char* data, size_t len)>& stream_callback,
        const std::function<void(int status, const std::string& content_type)>& on_headers = nullptr);

private:
    struct NodeState {
        BackendConfig config;
        std::atomic<bool> healthy{true};
        std::atomic<int64_t> inflight{0};
        std::atomic<int64_t> total_requests{0};
        std::atomic<int64_t> failed_requests{0};
        std::atomic<int64_t> total_output_tokens{0};
        std::atomic<int64_t> last_check_ts{0};
        std::mutex err_mu;
        double ewma_latency_ms = 0.0;
        std::string last_error;
    };

    std::vector<std::shared_ptr<NodeState>> select_candidates(std::string_view affinity_key) const;
    bool probe_node(const std::shared_ptr<NodeState>& node);

    std::filesystem::path state_path_;
    mutable std::mutex mu_;
    std::vector<std::shared_ptr<NodeState>> nodes_;
    mutable std::atomic<uint64_t> rr_cursor_{0};

    std::atomic<bool> probe_stop_{false};
    std::thread probe_thread_;
};

}  // namespace qwen4
