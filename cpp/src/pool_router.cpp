#include "qwen4/pool_router.hpp"

#include <algorithm>
#include <chrono>
#include <curl/curl.h>
#include <fstream>
#include <sstream>

namespace qwen4 {

namespace {

int64_t now_unix() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

uint64_t fnv1a_64(std::string_view s) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

std::string trim_slash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

struct CurlInitGuard {
    CurlInitGuard() { curl_global_init(CURL_GLOBAL_DEFAULT); }
    ~CurlInitGuard() { curl_global_cleanup(); }
};

void ensure_curl_init() {
    static CurlInitGuard guard;
    (void)guard;
}

struct StreamCtx {
    CURL* curl = nullptr;
    const std::function<bool(const char*, size_t)>* stream_cb = nullptr;
    const std::function<void(int, const std::string&)>* header_cb = nullptr;
    bool headers_sent = false;
    bool bytes_emitted = false;
    bool aborted = false;
    int http_status = 0;
    std::string content_type = "application/json";
    std::string collected_body;
    std::string sse_line_buf;
    int64_t input_tokens = 0;
    int64_t cache_read_tokens = 0;
    int64_t output_tokens = 0;

    void parse_usage_from_json(const Json& j) {
        if (!j.is_object()) return;
        const Json* u = j.find("usage");
        if (!u && j.contains("message") && j.at("message").is_object()) {
            u = j.at("message").find("usage");
        }
        if (u && u->is_object()) {
            if (u->contains("input_tokens")) input_tokens = u->at("input_tokens").as_int(input_tokens);
            if (u->contains("cache_read_input_tokens")) {
                cache_read_tokens = u->at("cache_read_input_tokens").as_int(cache_read_tokens);
            }
            if (u->contains("output_tokens")) output_tokens = u->at("output_tokens").as_int(output_tokens);
        }
    }

    void inspect_sse(const char* ptr, size_t n) {
        sse_line_buf.append(ptr, n);
        for (;;) {
            size_t nl = sse_line_buf.find('\n');
            if (nl == std::string::npos) break;
            std::string line = sse_line_buf.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            sse_line_buf.erase(0, nl + 1);
            if (line.rfind("data: ", 0) == 0) {
                Json ev;
                if (try_parse_json(line.substr(6), ev, nullptr)) {
                    parse_usage_from_json(ev);
                }
            }
        }
    }
};

size_t curl_header_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    size_t n = size * nmemb;
    auto* ctx = static_cast<StreamCtx*>(userdata);
    std::string line(ptr, n);
    auto colon = line.find(':');
    if (colon != std::string::npos) {
        std::string key = line.substr(0, colon);
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (key == "content-type") {
            std::string val = line.substr(colon + 1);
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
            while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ')) val.pop_back();
            ctx->content_type = std::move(val);
        }
    }
    return n;
}

size_t curl_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    size_t n = size * nmemb;
    auto* ctx = static_cast<StreamCtx*>(userdata);
    if (!ctx->headers_sent) {
        long code = 200;
        curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &code);
        ctx->http_status = static_cast<int>(code);
        // Do not stream transient 502/503/504 immediately so PoolRouter can fail over cleanly.
        if (ctx->stream_cb && (ctx->http_status == 502 || ctx->http_status == 503 || ctx->http_status == 504)) {
            ctx->collected_body.append(ptr, n);
            return n;
        }
        ctx->headers_sent = true;
        if (ctx->header_cb) {
            (*ctx->header_cb)(ctx->http_status, ctx->content_type);
        }
    }
    if (ctx->stream_cb) {
        ctx->bytes_emitted = true;
        ctx->inspect_sse(ptr, n);
        if (!(*ctx->stream_cb)(ptr, n)) {
            ctx->aborted = true;
            return 0;
        }
    } else {
        ctx->collected_body.append(ptr, n);
    }
    return n;
}

size_t curl_discard_cb(char*, size_t size, size_t nmemb, void*) {
    return size * nmemb;
}

}  // namespace

PoolRouter::PoolRouter(std::filesystem::path state_path) : state_path_(std::move(state_path)) {
    ensure_curl_init();
}

PoolRouter::~PoolRouter() {
    stop_health_probes();
}

bool PoolRouter::load_state(std::string* error) {
    if (state_path_.empty() || !std::filesystem::exists(state_path_)) return true;
    std::ifstream fh(state_path_);
    if (!fh.is_open()) {
        if (error) *error = "Cannot open pool state: " + state_path_.string();
        return false;
    }
    std::ostringstream ss;
    ss << fh.rdbuf();
    Json root;
    if (!try_parse_json(ss.str(), root, error) || !root.is_object()) return false;
    std::lock_guard<std::mutex> lk(mu_);
    nodes_.clear();
    if (const Json* arr = root.find("backends"); arr && arr->is_array()) {
        for (const auto& item : arr->as_array()) {
            if (!item.is_object()) continue;
            BackendConfig cfg;
            cfg.id = item.at("id").as_string();
            cfg.base_url = trim_slash(item.at("base_url").as_string());
            cfg.api_key = item.at("api_key").as_string();
            cfg.max_inflight = static_cast<int>(item.at("max_inflight").as_int(4));
            cfg.weight = static_cast<int>(item.at("weight").as_int(1));
            if (!cfg.id.empty() && !cfg.base_url.empty()) {
                auto node = std::make_shared<NodeState>();
                node->config = std::move(cfg);
                nodes_.push_back(std::move(node));
            }
        }
    }
    return true;
}

bool PoolRouter::save_state(std::string* error) const {
    if (state_path_.empty()) return true;
    std::error_code ec;
    if (state_path_.has_parent_path()) {
        std::filesystem::create_directories(state_path_.parent_path(), ec);
    }
    Json root = Json::object();
    root["version"] = 1;
    Json arr = Json::array();
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& n : nodes_) {
            Json item = Json::object();
            item["id"] = n->config.id;
            item["base_url"] = n->config.base_url;
            item["api_key"] = n->config.api_key;
            item["max_inflight"] = n->config.max_inflight;
            item["weight"] = n->config.weight;
            arr.push_back(std::move(item));
        }
    }
    root["backends"] = std::move(arr);
    std::ofstream fh(state_path_, std::ios::trunc);
    if (!fh.is_open()) {
        if (error) *error = "Cannot write pool state: " + state_path_.string();
        return false;
    }
    fh << root.dump(2) << "\n";
    return true;
}

void PoolRouter::add_backend(BackendConfig cfg) {
    cfg.base_url = trim_slash(std::move(cfg.base_url));
    if (cfg.max_inflight < 1) cfg.max_inflight = 4;
    if (cfg.weight < 1) cfg.weight = 1;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& n : nodes_) {
            if (n->config.id == cfg.id) {
                n->config = std::move(cfg);
                n->healthy.store(true);
                save_state(nullptr);
                return;
            }
        }
        auto node = std::make_shared<NodeState>();
        node->config = std::move(cfg);
        nodes_.push_back(std::move(node));
    }
    save_state(nullptr);
}

bool PoolRouter::remove_backend(std::string_view id) {
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = std::remove_if(nodes_.begin(), nodes_.end(),
                                 [&](const auto& n) { return n->config.id == id; });
        if (it != nodes_.end()) {
            nodes_.erase(it, nodes_.end());
            removed = true;
        }
    }
    if (removed) save_state(nullptr);
    return removed;
}

std::vector<BackendSnapshot> PoolRouter::list_backends() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<BackendSnapshot> out;
    out.reserve(nodes_.size());
    for (const auto& n : nodes_) {
        BackendSnapshot snap;
        snap.config = n->config;
        snap.healthy = n->healthy.load();
        snap.inflight = n->inflight.load();
        snap.total_requests = n->total_requests.load();
        snap.failed_requests = n->failed_requests.load();
        snap.total_output_tokens = n->total_output_tokens.load();
        snap.last_check_ts = n->last_check_ts.load();
        std::lock_guard<std::mutex> elk(n->err_mu);
        snap.avg_latency_ms = n->ewma_latency_ms;
        snap.last_error = n->last_error;
        out.push_back(std::move(snap));
    }
    return out;
}

Json PoolRouter::status_json() const {
    Json arr = Json::array();
    for (const auto& s : list_backends()) {
        Json b = Json::object();
        b["id"] = s.config.id;
        b["base_url"] = s.config.base_url;
        b["healthy"] = s.healthy;
        b["inflight"] = s.inflight;
        b["max_inflight"] = s.config.max_inflight;
        b["total_requests"] = s.total_requests;
        b["failed_requests"] = s.failed_requests;
        b["total_output_tokens"] = s.total_output_tokens;
        b["avg_latency_ms"] = s.avg_latency_ms;
        b["last_check_ts"] = s.last_check_ts;
        if (!s.last_error.empty()) b["last_error"] = s.last_error;
        arr.push_back(std::move(b));
    }
    return arr;
}

bool PoolRouter::probe_node(const std::shared_ptr<NodeState>& node) {
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    std::string url = node->config.base_url + "/health";
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOPROXY, "127.0.0.1,localhost");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_discard_cb);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);

    bool ok = (rc == CURLE_OK && code >= 200 && code < 400);
    node->healthy.store(ok);
    node->last_check_ts.store(now_unix());
    if (!ok) {
        std::lock_guard<std::mutex> elk(node->err_mu);
        node->last_error = (rc != CURLE_OK) ? curl_easy_strerror(rc) : ("HTTP " + std::to_string(code));
    }
    return ok;
}

void PoolRouter::probe_all_now() {
    std::vector<std::shared_ptr<NodeState>> copy;
    {
        std::lock_guard<std::mutex> lk(mu_);
        copy = nodes_;
    }
    for (const auto& n : copy) probe_node(n);
}

void PoolRouter::start_health_probes(int interval_seconds) {
    stop_health_probes();
    probe_stop_.store(false);
    int secs = std::max(3, interval_seconds);
    probe_thread_ = std::thread([this, secs] {
        while (!probe_stop_.load()) {
            probe_all_now();
            for (int i = 0; i < secs * 5 && !probe_stop_.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }
    });
}

void PoolRouter::stop_health_probes() {
    probe_stop_.store(true);
    if (probe_thread_.joinable()) probe_thread_.join();
}

std::vector<std::shared_ptr<PoolRouter::NodeState>> PoolRouter::select_candidates(
    std::string_view affinity_key) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::shared_ptr<NodeState>> healthy_nodes;
    std::vector<std::shared_ptr<NodeState>> fallback_nodes;
    for (const auto& n : nodes_) {
        if (n->healthy.load()) healthy_nodes.push_back(n);
        else fallback_nodes.push_back(n);
    }

    // Prefer least-inflight load score, with sticky KV-cache affinity boost when the preferred node has capacity.
    std::shared_ptr<NodeState> sticky;
    if (!affinity_key.empty() && !healthy_nodes.empty()) {
        size_t idx = static_cast<size_t>(fnv1a_64(affinity_key) % healthy_nodes.size());
        if (healthy_nodes[idx]->inflight.load() < healthy_nodes[idx]->config.max_inflight) {
            sticky = healthy_nodes[idx];
        }
    }

    uint64_t rr = rr_cursor_.fetch_add(1);
    std::stable_sort(healthy_nodes.begin(), healthy_nodes.end(), [&](const auto& a, const auto& b) {
        double load_a = static_cast<double>(a->inflight.load()) / static_cast<double>(std::max(1, a->config.weight));
        double load_b = static_cast<double>(b->inflight.load()) / static_cast<double>(std::max(1, b->config.weight));
        if (load_a != load_b) return load_a < load_b;
        return ((fnv1a_64(a->config.id) + rr) % 997) < ((fnv1a_64(b->config.id) + rr) % 997);
    });

    std::vector<std::shared_ptr<NodeState>> ordered;
    ordered.reserve(nodes_.size());
    if (sticky) ordered.push_back(sticky);
    for (const auto& n : healthy_nodes) {
        if (n != sticky) ordered.push_back(n);
    }
    for (const auto& n : fallback_nodes) ordered.push_back(n);
    return ordered;
}

ProxyResult PoolRouter::forward(
    std::string_view method,
    std::string_view path,
    std::string_view request_body,
    std::string_view affinity_key,
    const std::function<bool(const char* data, size_t len)>& stream_callback,
    const std::function<void(int status, const std::string& content_type)>& on_headers) {
    ProxyResult res;
    auto candidates = select_candidates(affinity_key);
    if (candidates.empty()) {
        res.http_status = 503;
        res.error = "No Colab L4 backend nodes registered in pool";
        return res;
    }

    std::string last_err;
    for (const auto& node : candidates) {
        CURL* curl = curl_easy_init();
        if (!curl) {
            res.http_status = 500;
            res.error = "curl_easy_init failed";
            return res;
        }

        StreamCtx ctx;
        ctx.curl = curl;
        ctx.stream_cb = stream_callback ? &stream_callback : nullptr;
        ctx.header_cb = on_headers ? &on_headers : nullptr;

        std::string url = node->config.base_url + std::string(path);
        struct curl_slist* hdrs = nullptr;
        hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
        hdrs = curl_slist_append(hdrs, "anthropic-version: 2023-06-01");
        if (!node->config.api_key.empty()) {
            std::string h1 = "x-api-key: " + node->config.api_key;
            std::string h2 = "Authorization: Bearer " + node->config.api_key;
            hdrs = curl_slist_append(hdrs, h1.c_str());
            hdrs = curl_slist_append(hdrs, h2.c_str());
        }

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "127.0.0.1,localhost");
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 300L);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header_cb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
        if (method == "POST") {
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request_body.size()));
        }

        node->inflight.fetch_add(1);
        node->total_requests.fetch_add(1);
        auto t0 = std::chrono::steady_clock::now();
        CURLcode rc = curl_easy_perform(curl);
        double elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        node->inflight.fetch_sub(1);

        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);

        const bool transient_failure = (rc != CURLE_OK && !ctx.aborted) ||
                                       code == 502 || code == 503 || code == 504;
        if (transient_failure && !ctx.bytes_emitted) {
            node->failed_requests.fetch_add(1);
            node->healthy.store(false);
            last_err = (rc != CURLE_OK) ? curl_easy_strerror(rc) : ("upstream HTTP " + std::to_string(code));
            std::lock_guard<std::mutex> elk(node->err_mu);
            node->last_error = last_err;
            continue;  // Fail over to next healthy Colab backend
        }

        if (!stream_callback && !ctx.collected_body.empty()) {
            Json parsed;
            if (try_parse_json(ctx.collected_body, parsed, nullptr)) {
                ctx.parse_usage_from_json(parsed);
            }
        }

        node->healthy.store(true);
        node->total_output_tokens.fetch_add(ctx.output_tokens);
        {
            std::lock_guard<std::mutex> elk(node->err_mu);
            node->ewma_latency_ms = (node->ewma_latency_ms <= 0.0)
                                        ? elapsed_ms
                                        : (0.8 * node->ewma_latency_ms + 0.2 * elapsed_ms);
            node->last_error.clear();
        }

        res.http_status = code > 0 ? static_cast<int>(code) : 200;
        res.content_type = ctx.content_type;
        res.body = std::move(ctx.collected_body);
        res.backend_id = node->config.id;
        res.input_tokens = ctx.input_tokens;
        res.cache_read_tokens = ctx.cache_read_tokens;
        res.output_tokens = ctx.output_tokens;
        return res;
    }

    res.http_status = 502;
    res.error = "All Colab pool backends failed: " + last_err;
    return res;
}

}  // namespace qwen4
