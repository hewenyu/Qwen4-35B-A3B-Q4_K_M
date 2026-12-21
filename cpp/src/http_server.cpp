#include "qwen4/http_server.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

#include "qwen4/qwen4_protocol.hpp"
#include "qwen4/sha256.hpp"

namespace qwen4 {

namespace {

int64_t now_unix() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string to_lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string trim(std::string_view s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

bool send_all(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, data + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool send_chunk(int fd, std::string_view payload) {
    if (payload.empty()) return true;
    char hdr[32];
    int n = std::snprintf(hdr, sizeof(hdr), "%zx\r\n", payload.size());
    return send_all(fd, hdr, static_cast<size_t>(n)) &&
           send_all(fd, payload.data(), payload.size()) &&
           send_all(fd, "\r\n", 2);
}

bool send_sse_event(int fd, std::string_view event_name, const Json& data) {
    std::string msg = "event: " + std::string(event_name) + "\ndata: " + data.dump() + "\n\n";
    return send_chunk(fd, msg);
}

const char* status_text(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        default: return "OK";
    }
}

void send_json(int fd, int status, const Json& body) {
    std::string serialized = body.dump();
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " " << status_text(status) << "\r\n"
        << "Content-Type: application/json\r\n"
        << "Content-Length: " << serialized.size() << "\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Access-Control-Allow-Headers: Content-Type, Authorization, x-api-key, anthropic-version, anthropic-beta\r\n"
        << "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
        << "Connection: close\r\n\r\n"
        << serialized;
    std::string wire = oss.str();
    send_all(fd, wire.data(), wire.size());
}

void send_raw(int fd, int status, std::string_view content_type, std::string_view body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " " << status_text(status) << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Connection: close\r\n\r\n";
    std::string hdr = oss.str();
    send_all(fd, hdr.data(), hdr.size());
    if (!body.empty()) send_all(fd, body.data(), body.size());
}

void send_anthropic_error(int fd, int status, std::string_view err_type, std::string_view message) {
    Json err = Json::object();
    err["type"] = "error";
    Json inner = Json::object();
    inner["type"] = std::string(err_type);
    inner["message"] = std::string(message);
    err["error"] = std::move(inner);
    send_json(fd, status, err);
}

bool send_sse_headers(int fd, int status = 200, std::string_view content_type = "text/event-stream") {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " " << status_text(status) << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Cache-Control: no-cache\r\n"
        << "X-Accel-Buffering: no\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Transfer-Encoding: chunked\r\n"
        << "Connection: close\r\n\r\n";
    std::string hdr = oss.str();
    return send_all(fd, hdr.data(), hdr.size());
}

std::string decode_chunked_body(std::string_view raw) {
    std::string out;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t rn = raw.find("\r\n", pos);
        if (rn == std::string_view::npos) break;
        std::string size_str(raw.substr(pos, rn - pos));
        auto semi = size_str.find(';');
        if (semi != std::string::npos) size_str.resize(semi);
        size_t chunk_len = std::strtoull(size_str.c_str(), nullptr, 16);
        pos = rn + 2;
        if (chunk_len == 0) break;
        if (pos + chunk_len > raw.size()) break;
        out.append(raw.substr(pos, chunk_len));
        pos += chunk_len + 2;
    }
    return out;
}

}  // namespace

std::string HttpRequest::header(std::string_view key) const {
    auto it = headers.find(to_lower(key));
    return it == headers.end() ? std::string{} : it->second;
}

HttpServer::HttpServer(GatewayServerConfig config,
                       std::shared_ptr<KeyStore> keys,
                       std::shared_ptr<BasaltEngine> engine,
                       std::shared_ptr<PoolRouter> pool)
    : config_(std::move(config)),
      keys_(std::move(keys)),
      engine_(std::move(engine)),
      pool_(std::move(pool)) {}

HttpServer::~HttpServer() {
    stop();
}

bool HttpServer::start(std::string* error) {
    ::signal(SIGPIPE, SIG_IGN);

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        if (error) *error = std::string("socket() failed: ") + std::strerror(errno);
        return false;
    }

    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(config_.port));
    if (config_.host.empty() || config_.host == "0.0.0.0" || config_.host == "*") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else if (::inet_pton(AF_INET, config_.host.c_str(), &addr.sin_addr) != 1) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        if (error) *error = "Invalid bind host: " + config_.host;
        return false;
    }

    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (error) *error = std::string("bind() failed: ") + std::strerror(errno);
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0) {
        bound_port_ = ntohs(addr.sin_port);
    } else {
        bound_port_ = config_.port;
    }

    if (::listen(listen_fd_, 128) != 0) {
        if (error) *error = std::string("listen() failed: ") + std::strerror(errno);
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    started_at_ = now_unix();
    running_.store(true);
    accept_thread_ = std::thread(&HttpServer::accept_loop, this);
    return true;
}

void HttpServer::stop() {
    bool was = running_.exchange(false);
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (was && accept_thread_.joinable()) {
        accept_thread_.join();
    }
}

void HttpServer::accept_loop() {
    while (running_.load()) {
        sockaddr_in client_addr{};
        socklen_t len = sizeof(client_addr);
        int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&client_addr), &len);
        if (cfd < 0) {
            if (!running_.load()) break;
            if (errno == EINTR) continue;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        int one = 1;
        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        std::thread(&HttpServer::handle_client, this, cfd).detach();
    }
}

bool HttpServer::read_http_request(int fd, HttpRequest& req, std::string* error) {
    struct timeval tv{30, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string raw;
    char buf[8192];
    size_t hdr_end = std::string::npos;
    constexpr size_t kMaxRequestBytes = 32 * 1024 * 1024;

    while (hdr_end == std::string::npos) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            if (error) *error = "Connection closed before HTTP headers completed";
            return false;
        }
        raw.append(buf, static_cast<size_t>(n));
        if (raw.size() > 256 * 1024) {
            if (error) *error = "HTTP headers too large";
            return false;
        }
        hdr_end = raw.find("\r\n\r\n");
    }

    std::string header_part = raw.substr(0, hdr_end);
    std::string body_part = raw.substr(hdr_end + 4);

    std::istringstream iss(header_part);
    std::string req_line;
    if (!std::getline(iss, req_line)) return false;
    if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();
    {
        std::istringstream rl(req_line);
        std::string target, version;
        if (!(rl >> req.method >> target >> version)) return false;
        auto q = target.find('?');
        if (q != std::string::npos) {
            req.path = target.substr(0, q);
            req.query = target.substr(q + 1);
        } else {
            req.path = target;
        }
    }

    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        req.headers[to_lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }

    std::string te = to_lower(req.header("transfer-encoding"));
    if (te.find("chunked") != std::string::npos) {
        while (body_part.find("\r\n0\r\n\r\n") == std::string::npos &&
               body_part.rfind("0\r\n\r\n", 0) != 0) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            body_part.append(buf, static_cast<size_t>(n));
            if (body_part.size() > kMaxRequestBytes) {
                if (error) *error = "Request body too large";
                return false;
            }
        }
        req.body = decode_chunked_body(body_part);
        return true;
    }

    size_t content_len = 0;
    if (std::string cl = req.header("content-length"); !cl.empty()) {
        content_len = std::strtoull(cl.c_str(), nullptr, 10);
    }
    if (content_len > kMaxRequestBytes) {
        if (error) *error = "Request body too large";
        return false;
    }
    while (body_part.size() < content_len) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        body_part.append(buf, static_cast<size_t>(n));
    }
    if (body_part.size() > content_len) body_part.resize(content_len);
    req.body = std::move(body_part);
    return true;
}

std::string HttpServer::extract_api_key(const HttpRequest& req) const {
    if (std::string x = req.header("x-api-key"); !x.empty()) return x;
    std::string auth = req.header("authorization");
    if (auth.size() > 7 && to_lower(auth.substr(0, 7)) == "bearer ") {
        return trim(auth.substr(7));
    }
    return {};
}

bool HttpServer::check_admin_auth(const HttpRequest& req) const {
    if (config_.admin_key.empty()) return true;
    std::string provided = extract_api_key(req);
    return !provided.empty() && constant_time_eq(provided, config_.admin_key);
}

void HttpServer::handle_client(int fd) {
    HttpRequest req;
    std::string err;
    if (!read_http_request(fd, req, &err)) {
        ::close(fd);
        return;
    }

    if (req.method == "OPTIONS") {
        std::string resp =
            "HTTP/1.1 204 No Content\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Access-Control-Allow-Headers: Content-Type, Authorization, x-api-key, anthropic-version, anthropic-beta\r\n"
            "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
            "Connection: close\r\n\r\n";
        send_all(fd, resp.data(), resp.size());
        ::close(fd);
        return;
    }

    if (req.path == "/health" && req.method == "GET") {
        handle_health(fd);
    } else if (req.path == "/v1/status" && req.method == "GET") {
        handle_status(fd, req);
    } else if (req.path == "/v1/models" && req.method == "GET") {
        handle_models(fd, req);
    } else if (req.path == "/v1/messages" && req.method == "POST") {
        handle_messages(fd, req);
    } else if (req.path == "/v1/messages/count_tokens" && req.method == "POST") {
        handle_count_tokens(fd, req);
    } else if (req.path.rfind("/v1/admin/keys", 0) == 0) {
        handle_admin_keys(fd, req);
    } else if (req.path.rfind("/v1/admin/backends", 0) == 0) {
        handle_admin_backends(fd, req);
    } else {
        send_anthropic_error(fd, 404, "not_found_error", "Unknown endpoint: " + req.path);
    }
    ::close(fd);
}

void HttpServer::handle_health(int fd) {
    Json res = Json::object();
    if (engine_) {
        auto st = engine_->stats();
        res["status"] = st.ready ? "ok" : "loading";
        res["loaded"] = st.ready;
        res["mode"] = "engine";
        res["model"] = engine_->model_alias();
        res["parallel_slots"] = st.parallel_slots;
    } else if (pool_) {
        auto nodes = pool_->list_backends();
        int healthy = 0;
        for (const auto& n : nodes) if (n.healthy) ++healthy;
        res["status"] = healthy > 0 ? "ok" : "degraded";
        res["loaded"] = healthy > 0;
        res["mode"] = "pool";
        res["healthy_backends"] = healthy;
        res["total_backends"] = static_cast<int64_t>(nodes.size());
    }
    res["runtime"] = "cpp20-zero-python";
    res["uptime_s"] = now_unix() - started_at_;
    send_json(fd, 200, res);
}

void HttpServer::handle_status(int fd, const HttpRequest& req) {
    if (keys_ && keys_->auth_required()) {
        auto auth = keys_->authenticate(extract_api_key(req));
        if (!auth.ok && !check_admin_auth(req)) {
            send_anthropic_error(fd, auth.http_status, "authentication_error", auth.error);
            return;
        }
    }
    Json res = Json::object();
    res["status"] = "ok";
    res["runtime"] = "cpp20-zero-python";
    res["uptime_s"] = now_unix() - started_at_;
    if (engine_) {
        auto st = engine_->stats();
        res["loaded"] = st.ready;
        res["model"] = engine_->model_alias();
        res["preset"] = engine_->preset().name;
        res["max_context"] = st.max_context;
        res["parallel_slots"] = st.parallel_slots;
        res["inflight_requests"] = st.inflight_requests;
        res["total_requests"] = st.total_requests;
        res["total_prompt_tokens"] = st.total_prompt_tokens;
        res["total_reused_tokens"] = st.total_reused_tokens;
        res["total_output_tokens"] = st.total_output_tokens;
        res["last_prefill_tps"] = st.last_prefill_tps;
        res["last_decode_tps"] = st.last_decode_tps;
        res["engine_commit"] = st.engine_commit;
    }
    if (pool_) {
        res["backends"] = pool_->status_json();
    }
    send_json(fd, 200, res);
}

void HttpServer::handle_models(int fd, const HttpRequest& req) {
    if (keys_ && keys_->auth_required()) {
        auto auth = keys_->authenticate(extract_api_key(req));
        if (!auth.ok) {
            send_anthropic_error(fd, auth.http_status, "authentication_error", auth.error);
            return;
        }
    }
    Json model = Json::object();
    model["id"] = config_.model_alias;
    model["type"] = "model";
    model["display_name"] = config_.model_alias;
    model["created_at"] = "2026-12-01T00:00:00Z";
    Json data = Json::array();
    data.push_back(std::move(model));
    Json resp = Json::object();
    resp["data"] = std::move(data);
    resp["has_more"] = false;
    resp["first_id"] = config_.model_alias;
    resp["last_id"] = config_.model_alias;
    send_json(fd, 200, resp);
}

void HttpServer::handle_count_tokens(int fd, const HttpRequest& req) {
    AuthResult auth{true, 200, {}, "open", "open"};
    if (keys_ && keys_->auth_required()) {
        auth = keys_->authenticate(extract_api_key(req));
        if (!auth.ok) {
            send_anthropic_error(fd, auth.http_status, "authentication_error", auth.error);
            return;
        }
    }

    Json body;
    std::string perr;
    if (!try_parse_json(req.body, body, &perr)) {
        send_anthropic_error(fd, 400, "invalid_request_error", "Invalid JSON: " + perr);
        return;
    }

    if (pool_ && !engine_) {
        auto pr = pool_->forward("POST", "/v1/messages/count_tokens", req.body, {}, nullptr, nullptr);
        if (!pr.error.empty()) {
            send_anthropic_error(fd, pr.http_status, "api_error", pr.error);
            return;
        }
        send_raw(fd, pr.http_status, pr.content_type, pr.body);
        return;
    }

    try {
        RenderedPrompt rendered = render_anthropic_to_qwen4(body, config_.default_reasoning_effort);
        int64_t count = engine_->count_tokens(rendered.text);
        Json resp = Json::object();
        resp["input_tokens"] = count;
        send_json(fd, 200, resp);
    } catch (const std::exception& exc) {
        send_anthropic_error(fd, 400, "invalid_request_error", exc.what());
    }
}

void HttpServer::handle_messages(int fd, const HttpRequest& req) {
    AuthResult auth{true, 200, {}, "open", "open"};
    if (keys_ && keys_->auth_required()) {
        auth = keys_->authenticate(extract_api_key(req));
        if (!auth.ok) {
            const char* etype = auth.http_status == 429 ? "rate_limit_error" : "authentication_error";
            send_anthropic_error(fd, auth.http_status, etype, auth.error);
            return;
        }
    }

    Json body;
    std::string perr;
    if (!try_parse_json(req.body, body, &perr) || !body.is_object()) {
        send_anthropic_error(fd, 400, "invalid_request_error", "Invalid JSON request body: " + perr);
        return;
    }
    const bool stream = body.at("stream").as_bool(false);

    // Pool router mode: authenticate & account locally, forward to best Colab L4 tunnel backend
    if (pool_ && !engine_) {
        std::string affinity;
        try {
            RenderedPrompt tmp = render_anthropic_to_qwen4(body, config_.default_reasoning_effort);
            affinity = tmp.session_affinity_key;
        } catch (const std::exception& exc) {
            send_anthropic_error(fd, 400, "invalid_request_error", exc.what());
            return;
        }

        if (stream) {
            bool hdr_written = false;
            auto on_hdr = [&](int status, const std::string& ctype) {
                hdr_written = send_sse_headers(fd, status, ctype);
            };
            auto on_bytes = [&](const char* data, size_t len) -> bool {
                return send_chunk(fd, std::string_view(data, len));
            };
            ProxyResult pr = pool_->forward("POST", "/v1/messages", req.body, affinity, on_bytes, on_hdr);
            if (hdr_written) {
                send_all(fd, "0\r\n\r\n", 5);
            } else {
                send_anthropic_error(fd, pr.http_status, "api_error",
                                     pr.error.empty() ? "Upstream streaming failed" : pr.error);
            }
            if (keys_ && !auth.key_id.empty()) {
                keys_->record_usage(auth.key_id, UsageDelta{pr.input_tokens, pr.cache_read_tokens, pr.output_tokens});
            }
            return;
        }

        ProxyResult pr = pool_->forward("POST", "/v1/messages", req.body, affinity, nullptr, nullptr);
        if (!pr.error.empty()) {
            send_anthropic_error(fd, pr.http_status, "api_error", pr.error);
            return;
        }
        send_raw(fd, pr.http_status, pr.content_type, pr.body);
        if (keys_ && !auth.key_id.empty()) {
            keys_->record_usage(auth.key_id, UsageDelta{pr.input_tokens, pr.cache_read_tokens, pr.output_tokens});
        }
        return;
    }

    // Direct C++ Basalt engine mode
    RenderedPrompt rendered;
    try {
        rendered = render_anthropic_to_qwen4(body, config_.default_reasoning_effort);
    } catch (const std::exception& exc) {
        send_anthropic_error(fd, 400, "invalid_request_error", exc.what());
        return;
    }

    const std::string msg_id = "msg_" + random_hex(12);
    const std::string model_name = body.at("model").as_string_or(config_.model_alias);

    GenerationRequest gen_req;
    gen_req.prompt = rendered.text;
    gen_req.max_new_tokens = rendered.max_tokens;
    gen_req.temperature = rendered.temperature;
    gen_req.top_p = rendered.top_p;
    gen_req.top_k = rendered.top_k;
    gen_req.seed = rendered.seed;
    gen_req.clip_max_new = true;

    Qwen4StreamParser parser(rendered.thinking_enabled, rendered.tools, rendered.stop_sequences);

    if (stream) {
        if (!send_sse_headers(fd)) return;

        bool started = false;
        bool write_ok = true;
        int block_index = -1;
        std::string open_kind;  // "", "thinking", "text"

        auto emit_start = [&](int64_t prompt_toks) {
            if (started) return;
            started = true;
            Json msg = Json::object();
            msg["id"] = msg_id;
            msg["type"] = "message";
            msg["role"] = "assistant";
            msg["model"] = model_name;
            msg["content"] = Json::array();
            msg["stop_reason"] = nullptr;
            msg["stop_sequence"] = nullptr;
            Json usage = Json::object();
            usage["input_tokens"] = prompt_toks;
            usage["output_tokens"] = 0;
            msg["usage"] = std::move(usage);
            Json ev = Json::object();
            ev["type"] = "message_start";
            ev["message"] = std::move(msg);
            write_ok = send_sse_event(fd, "message_start", ev);
        };

        auto close_block = [&]() {
            if (open_kind.empty()) return;
            Json ev = Json::object();
            ev["type"] = "content_block_stop";
            ev["index"] = block_index;
            write_ok = write_ok && send_sse_event(fd, "content_block_stop", ev);
            open_kind.clear();
        };

        auto emit_events = [&](const std::vector<StreamEvent>& events) {
            for (const auto& ev : events) {
                if (!write_ok) break;
                if (!started) emit_start(0);
                if (ev.kind == StreamEvent::Kind::ThinkingDelta) {
                    if (ev.text.empty()) continue;
                    if (open_kind != "thinking") {
                        close_block();
                        ++block_index;
                        open_kind = "thinking";
                        Json cb = Json::object();
                        cb["type"] = "thinking";
                        cb["thinking"] = "";
                        cb["signature"] = "";
                        Json st = Json::object();
                        st["type"] = "content_block_start";
                        st["index"] = block_index;
                        st["content_block"] = std::move(cb);
                        write_ok = write_ok && send_sse_event(fd, "content_block_start", st);
                    }
                    Json d = Json::object();
                    d["type"] = "thinking_delta";
                    d["thinking"] = ev.text;
                    Json dl = Json::object();
                    dl["type"] = "content_block_delta";
                    dl["index"] = block_index;
                    dl["delta"] = std::move(d);
                    write_ok = write_ok && send_sse_event(fd, "content_block_delta", dl);
                } else if (ev.kind == StreamEvent::Kind::TextDelta) {
                    if (ev.text.empty()) continue;
                    if (open_kind != "text") {
                        close_block();
                        ++block_index;
                        open_kind = "text";
                        Json cb = Json::object();
                        cb["type"] = "text";
                        cb["text"] = "";
                        Json st = Json::object();
                        st["type"] = "content_block_start";
                        st["index"] = block_index;
                        st["content_block"] = std::move(cb);
                        write_ok = write_ok && send_sse_event(fd, "content_block_start", st);
                    }
                    Json d = Json::object();
                    d["type"] = "text_delta";
                    d["text"] = ev.text;
                    Json dl = Json::object();
                    dl["type"] = "content_block_delta";
                    dl["index"] = block_index;
                    dl["delta"] = std::move(d);
                    write_ok = write_ok && send_sse_event(fd, "content_block_delta", dl);
                } else if (ev.kind == StreamEvent::Kind::ToolCall) {
                    close_block();
                    ++block_index;
                    Json cb = Json::object();
                    cb["type"] = "tool_use";
                    cb["id"] = ev.tool_id;
                    cb["name"] = ev.tool_name;
                    cb["input"] = Json::object();
                    Json st = Json::object();
                    st["type"] = "content_block_start";
                    st["index"] = block_index;
                    st["content_block"] = std::move(cb);
                    write_ok = write_ok && send_sse_event(fd, "content_block_start", st);

                    Json d = Json::object();
                    d["type"] = "input_json_delta";
                    d["partial_json"] = ev.tool_input.dump();
                    Json dl = Json::object();
                    dl["type"] = "content_block_delta";
                    dl["index"] = block_index;
                    dl["delta"] = std::move(d);
                    write_ok = write_ok && send_sse_event(fd, "content_block_delta", dl);

                    Json stop_ev = Json::object();
                    stop_ev["type"] = "content_block_stop";
                    stop_ev["index"] = block_index;
                    write_ok = write_ok && send_sse_event(fd, "content_block_stop", stop_ev);
                }
            }
        };

        if (!rendered.forced_prefix.empty()) {
            std::vector<StreamEvent> init_events;
            parser.feed(rendered.forced_prefix, init_events);
            emit_events(init_events);
        }

        GenerationResult gres = engine_->generate(
            gen_req,
            [&](std::string_view piece) -> bool {
                std::vector<StreamEvent> evs;
                bool keep_going = parser.feed(piece, evs);
                emit_events(evs);
                return keep_going && write_ok;
            },
            [&](int64_t pt) { emit_start(pt); },
            [&]() {
                Json ping = Json::object();
                ping["type"] = "ping";
                write_ok = write_ok && send_sse_event(fd, "ping", ping);
            });

        if (write_ok) {
            if (!started) emit_start(gres.prompt_tokens);
            std::vector<StreamEvent> tail_evs;
            parser.finish(tail_evs);
            emit_events(tail_evs);
            close_block();

            if (!gres.ok) {
                Json err_ev = Json::object();
                err_ev["type"] = "error";
                Json inner = Json::object();
                inner["type"] = "api_error";
                inner["message"] = gres.error;
                err_ev["error"] = std::move(inner);
                send_sse_event(fd, "error", err_ev);
            } else {
                std::string stop_reason = "end_turn";
                if (parser.stopped_by_sequence()) stop_reason = "stop_sequence";
                else if (parser.saw_tool_call() && gres.finish_reason == "stop") stop_reason = "tool_use";
                else if (gres.finish_reason == "length") stop_reason = "max_tokens";

                int64_t reused = std::min(gres.reused_tokens, gres.prompt_tokens);
                int64_t fresh_in = std::max<int64_t>(0, gres.prompt_tokens - reused);

                Json delta = Json::object();
                delta["stop_reason"] = stop_reason;
                delta["stop_sequence"] = parser.stopped_by_sequence()
                                             ? Json(*parser.matched_stop_sequence())
                                             : Json(nullptr);
                Json usage = Json::object();
                usage["input_tokens"] = fresh_in;
                usage["cache_read_input_tokens"] = reused;
                usage["output_tokens"] = gres.output_tokens;

                Json md = Json::object();
                md["type"] = "message_delta";
                md["delta"] = std::move(delta);
                md["usage"] = std::move(usage);

                Json timings = Json::object();
                timings["prompt_ms"] = gres.prompt_ms;
                timings["predicted_ms"] = gres.decode_ms;
                if (gres.prompt_ms > 0.0 && fresh_in > 0) {
                    timings["prompt_per_second"] = 1000.0 * static_cast<double>(fresh_in) / gres.prompt_ms;
                }
                if (gres.decode_ms > 0.0 && gres.output_tokens > 0) {
                    timings["predicted_per_second"] =
                        1000.0 * static_cast<double>(gres.output_tokens) / gres.decode_ms;
                }
                timings["draft_n_accepted"] = gres.draft_accepted;
                timings["draft_n"] = gres.draft_offered;
                md["timings"] = std::move(timings);

                send_sse_event(fd, "message_delta", md);
                Json ms = Json::object();
                ms["type"] = "message_stop";
                send_sse_event(fd, "message_stop", ms);

                if (keys_ && !auth.key_id.empty()) {
                    keys_->record_usage(auth.key_id, UsageDelta{fresh_in, reused, gres.output_tokens});
                }
            }
            send_all(fd, "0\r\n\r\n", 5);
        }
        return;
    }

    // Non-streaming Anthropic JSON response
    std::vector<StreamEvent> all_events;
    if (!rendered.forced_prefix.empty()) {
        parser.feed(rendered.forced_prefix, all_events);
    }
    GenerationResult gres = engine_->generate(
        gen_req,
        [&](std::string_view piece) -> bool { return parser.feed(piece, all_events); });
    parser.finish(all_events);

    if (!gres.ok) {
        send_anthropic_error(fd, 500, "api_error", gres.error);
        return;
    }

    Json content = Json::array();
    std::string acc_thinking;
    std::string acc_text;
    auto flush_thinking = [&]() {
        if (acc_thinking.empty()) return;
        Json b = Json::object();
        b["type"] = "thinking";
        b["thinking"] = std::move(acc_thinking);
        b["signature"] = "";
        content.push_back(std::move(b));
        acc_thinking.clear();
    };
    auto flush_text = [&]() {
        if (acc_text.empty()) return;
        Json b = Json::object();
        b["type"] = "text";
        b["text"] = std::move(acc_text);
        content.push_back(std::move(b));
        acc_text.clear();
    };
    for (const auto& ev : all_events) {
        if (ev.kind == StreamEvent::Kind::ThinkingDelta) {
            flush_text();
            acc_thinking.append(ev.text);
        } else if (ev.kind == StreamEvent::Kind::TextDelta) {
            flush_thinking();
            acc_text.append(ev.text);
        } else if (ev.kind == StreamEvent::Kind::ToolCall) {
            flush_thinking();
            flush_text();
            Json b = Json::object();
            b["type"] = "tool_use";
            b["id"] = ev.tool_id;
            b["name"] = ev.tool_name;
            b["input"] = ev.tool_input;
            content.push_back(std::move(b));
        }
    }
    flush_thinking();
    flush_text();

    std::string stop_reason = "end_turn";
    if (parser.stopped_by_sequence()) stop_reason = "stop_sequence";
    else if (parser.saw_tool_call() && gres.finish_reason == "stop") stop_reason = "tool_use";
    else if (gres.finish_reason == "length") stop_reason = "max_tokens";

    int64_t reused = std::min(gres.reused_tokens, gres.prompt_tokens);
    int64_t fresh_in = std::max<int64_t>(0, gres.prompt_tokens - reused);

    Json usage = Json::object();
    usage["input_tokens"] = fresh_in;
    usage["cache_read_input_tokens"] = reused;
    usage["output_tokens"] = gres.output_tokens;

    Json timings = Json::object();
    timings["prompt_ms"] = gres.prompt_ms;
    timings["predicted_ms"] = gres.decode_ms;
    if (gres.prompt_ms > 0.0 && fresh_in > 0) {
        timings["prompt_per_second"] = 1000.0 * static_cast<double>(fresh_in) / gres.prompt_ms;
    }
    if (gres.decode_ms > 0.0 && gres.output_tokens > 0) {
        timings["predicted_per_second"] = 1000.0 * static_cast<double>(gres.output_tokens) / gres.decode_ms;
    }
    timings["draft_n_accepted"] = gres.draft_accepted;
    timings["draft_n"] = gres.draft_offered;

    Json resp = Json::object();
    resp["id"] = msg_id;
    resp["type"] = "message";
    resp["role"] = "assistant";
    resp["model"] = model_name;
    resp["content"] = std::move(content);
    resp["stop_reason"] = stop_reason;
    resp["stop_sequence"] = parser.stopped_by_sequence()
                                ? Json(*parser.matched_stop_sequence())
                                : Json(nullptr);
    resp["usage"] = std::move(usage);
    resp["timings"] = std::move(timings);

    if (keys_ && !auth.key_id.empty()) {
        keys_->record_usage(auth.key_id, UsageDelta{fresh_in, reused, gres.output_tokens});
    }
    send_json(fd, 200, resp);
}

void HttpServer::handle_admin_keys(int fd, const HttpRequest& req) {
    if (!check_admin_auth(req)) {
        send_anthropic_error(fd, 401, "authentication_error", "Invalid admin key");
        return;
    }
    if (!keys_) {
        send_anthropic_error(fd, 500, "api_error", "KeyStore not configured");
        return;
    }
    if (req.method == "GET" && req.path == "/v1/admin/keys") {
        Json resp = Json::object();
        resp["keys"] = keys_->to_public_json();
        send_json(fd, 200, resp);
        return;
    }
    if (req.method == "POST" && req.path == "/v1/admin/keys") {
        Json body = Json::object();
        if (!req.body.empty()) {
            std::string perr;
            if (!try_parse_json(req.body, body, &perr)) {
                send_anthropic_error(fd, 400, "invalid_request_error", "Invalid JSON: " + perr);
                return;
            }
        }
        std::string label = body.at("label").as_string_or("issued");
        int64_t max_toks = body.at("max_total_tokens").as_int(0);
        std::string serr;
        auto issued = keys_->issue_key(label, max_toks, &serr);
        Json resp = Json::object();
        resp["id"] = issued.record.id;
        resp["label"] = issued.record.label;
        resp["api_key"] = issued.plaintext_secret;
        resp["max_total_tokens"] = issued.record.max_total_tokens;
        resp["created_at"] = issued.record.created_at;
        send_json(fd, 201, resp);
        return;
    }
    if (req.method == "DELETE" && req.path.size() > std::string("/v1/admin/keys/").size()) {
        std::string kid = req.path.substr(std::string("/v1/admin/keys/").size());
        std::string serr;
        if (!keys_->revoke_key(kid, &serr)) {
            send_anthropic_error(fd, 404, "not_found_error", serr);
            return;
        }
        Json resp = Json::object();
        resp["revoked"] = true;
        resp["id"] = kid;
        send_json(fd, 200, resp);
        return;
    }
    send_anthropic_error(fd, 405, "invalid_request_error", "Unsupported method on /v1/admin/keys");
}

void HttpServer::handle_admin_backends(int fd, const HttpRequest& req) {
    if (!check_admin_auth(req)) {
        send_anthropic_error(fd, 401, "authentication_error", "Invalid admin key");
        return;
    }
    if (!pool_) {
        send_anthropic_error(fd, 400, "invalid_request_error", "Server is not running in pool mode");
        return;
    }
    if (req.method == "GET" && req.path == "/v1/admin/backends") {
        Json resp = Json::object();
        resp["backends"] = pool_->status_json();
        send_json(fd, 200, resp);
        return;
    }
    if (req.method == "POST" && req.path == "/v1/admin/backends") {
        Json body;
        std::string perr;
        if (!try_parse_json(req.body, body, &perr) || !body.is_object()) {
            send_anthropic_error(fd, 400, "invalid_request_error", "Invalid JSON: " + perr);
            return;
        }
        BackendConfig cfg;
        cfg.id = body.at("id").as_string();
        cfg.base_url = body.at("base_url").as_string();
        cfg.api_key = body.at("api_key").as_string();
        cfg.max_inflight = static_cast<int>(body.at("max_inflight").as_int(4));
        cfg.weight = static_cast<int>(body.at("weight").as_int(1));
        if (cfg.id.empty() || cfg.base_url.empty()) {
            send_anthropic_error(fd, 400, "invalid_request_error", "id and base_url are required");
            return;
        }
        pool_->add_backend(cfg);
        Json resp = Json::object();
        resp["added"] = cfg.id;
        resp["backends"] = pool_->status_json();
        send_json(fd, 201, resp);
        return;
    }
    if (req.method == "DELETE" && req.path.size() > std::string("/v1/admin/backends/").size()) {
        std::string bid = req.path.substr(std::string("/v1/admin/backends/").size());
        if (!pool_->remove_backend(bid)) {
            send_anthropic_error(fd, 404, "not_found_error", "Backend not found: " + bid);
            return;
        }
        Json resp = Json::object();
        resp["removed"] = bid;
        send_json(fd, 200, resp);
        return;
    }
    send_anthropic_error(fd, 405, "invalid_request_error", "Unsupported method on /v1/admin/backends");
}

}  // namespace qwen4
