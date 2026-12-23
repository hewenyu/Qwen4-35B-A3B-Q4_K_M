#include "qwen4/http_server.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "qwen4/qwen4_protocol.hpp"
#include "qwen4/sha256.hpp"
#include "qwen4/webui.hpp"

namespace qwen4 {

namespace {

#ifdef _WIN32
using SockFd = uintptr_t;
constexpr SockFd kBadSock = static_cast<SockFd>(~0ull);
void close_sock(SockFd fd) {
    if (fd != kBadSock) ::closesocket(static_cast<SOCKET>(fd));
}
void ensure_winsock() {
    static struct WsaInit {
        WsaInit() {
            WSADATA wsa{};
            WSAStartup(MAKEWORD(2, 2), &wsa);
        }
    } init;
}
#else
using SockFd = int;
void close_sock(SockFd fd) {
    if (fd >= 0) ::close(fd);
}
void ensure_winsock() {}
#endif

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

bool send_all(SockFd fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = ::send(static_cast<SOCKET>(fd), data + sent, static_cast<int>(len - sent), 0);
        if (n <= 0) return false;
#else
        ssize_t n = ::send(fd, data + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
#endif
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool send_chunk(SockFd fd, std::string_view payload) {
    if (payload.empty()) return true;
    char hdr[32];
    int n = std::snprintf(hdr, sizeof(hdr), "%zx\r\n", payload.size());
    return send_all(fd, hdr, static_cast<size_t>(n)) &&
           send_all(fd, payload.data(), payload.size()) &&
           send_all(fd, "\r\n", 2);
}

bool send_sse_event(SockFd fd, std::string_view event_name, const Json& data) {
    std::string msg = "event: " + std::string(event_name) + "\ndata: " + data.dump() + "\n\n";
    return send_chunk(fd, msg);
}

const char* status_text(int code) {
    switch (code) {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 415: return "Unsupported Media Type";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "OK";
    }
}

void send_html(SockFd fd, int status, std::string_view body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " " << status_text(status) << "\r\n"
        << "Content-Type: text/html; charset=utf-8\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-cache\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "Connection: close\r\n\r\n";
    std::string hdr = oss.str();
    send_all(fd, hdr.data(), hdr.size());
    send_all(fd, body.data(), body.size());
}

void send_json(SockFd fd, int status, const Json& body, bool allow_cors = true) {
    std::string serialized = body.dump();
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " " << status_text(status) << "\r\n"
        << "Content-Type: application/json\r\n"
        << "Content-Length: " << serialized.size() << "\r\n";
    if (allow_cors) {
        oss << "Access-Control-Allow-Origin: *\r\n"
            << "Access-Control-Allow-Headers: Content-Type, Authorization, x-api-key, anthropic-version, anthropic-beta\r\n"
            << "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n";
    }
    oss << "Connection: close\r\n\r\n" << serialized;
    std::string wire = oss.str();
    send_all(fd, wire.data(), wire.size());
}

void send_anthropic_error(SockFd fd, int status, std::string_view err_type, std::string_view message,
                          bool allow_cors = true) {
    Json err = Json::object();
    err["type"] = "error";
    Json inner = Json::object();
    inner["type"] = std::string(err_type);
    inner["message"] = std::string(message);
    err["error"] = std::move(inner);
    send_json(fd, status, err, allow_cors);
}

void send_openai_error(SockFd fd, int status, std::string_view err_type, std::string_view message) {
    Json err = Json::object();
    Json inner = Json::object();
    inner["type"] = std::string(err_type);
    inner["message"] = std::string(message);
    inner["code"] = std::string(err_type);
    err["error"] = std::move(inner);
    send_json(fd, status, err, true);
}

bool is_custom_tool(const std::vector<ToolSchema>& tools, std::string_view name) {
    for (const auto& t : tools) {
        if (t.name == name) return t.is_custom;
    }
    return false;
}

std::string extract_custom_tool_input(const Json& tool_input) {
    if (tool_input.is_string()) return tool_input.as_string();
    if (tool_input.is_object()) {
        if (const Json* inp = tool_input.find("input"); inp && inp->is_string()) {
            return inp->as_string();
        }
        if (tool_input.as_object().size() == 1) {
            const auto& v = tool_input.as_object().begin()->second;
            if (v.is_string()) return v.as_string();
        }
    }
    return tool_input.dump();
}

Json make_responses_usage(int64_t prompt_tokens, int64_t reused_tokens, int64_t output_tokens) {
    int64_t cached = std::min(reused_tokens, prompt_tokens);
    Json in_det = Json::object();
    in_det["cached_tokens"] = cached;
    Json out_det = Json::object();
    out_det["reasoning_tokens"] = 0;
    Json usage = Json::object();
    usage["input_tokens"] = prompt_tokens;
    usage["input_tokens_details"] = std::move(in_det);
    usage["output_tokens"] = output_tokens;
    usage["output_tokens_details"] = std::move(out_det);
    usage["total_tokens"] = prompt_tokens + output_tokens;
    return usage;
}

Json make_response_envelope(const std::string& resp_id,
                            const std::string& model_name,
                            int64_t created_at,
                            std::string_view status,
                            Json output,
                            Json usage,
                            std::optional<std::string> incomplete_reason = std::nullopt,
                            std::optional<std::string> error_msg = std::nullopt) {
    Json resp = Json::object();
    resp["id"] = resp_id;
    resp["object"] = "response";
    resp["created_at"] = created_at;
    resp["status"] = std::string(status);
    if (error_msg.has_value()) {
        Json e = Json::object();
        e["code"] = "server_error";
        e["message"] = *error_msg;
        resp["error"] = std::move(e);
    } else {
        resp["error"] = nullptr;
    }
    if (incomplete_reason.has_value()) {
        Json inc = Json::object();
        inc["reason"] = *incomplete_reason;
        resp["incomplete_details"] = std::move(inc);
    } else {
        resp["incomplete_details"] = nullptr;
    }
    resp["model"] = model_name;
    resp["output"] = std::move(output);
    resp["usage"] = std::move(usage);
    return resp;
}

std::string origin_authority(std::string_view origin) {
    size_t pos = origin.find("://");
    if (pos == std::string_view::npos) return {};
    std::string_view rest = origin.substr(pos + 3);
    size_t slash = rest.find('/');
    return std::string(slash == std::string_view::npos ? rest : rest.substr(0, slash));
}

bool send_sse_headers(SockFd fd) {
    static constexpr const char kHdr[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "X-Accel-Buffering: no\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: close\r\n\r\n";
    return send_all(fd, kHdr, sizeof(kHdr) - 1);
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

HttpServer::HttpServer(GatewayServerConfig config, std::shared_ptr<BasaltEngine> engine)
    : config_(std::move(config)),
      engine_(std::move(engine)),
      downloader_(std::make_unique<ModelDownloader>()),
      hardware_(detect_hardware()) {
    if (!config_.api_key.empty()) {
        expected_key_hash_ = sha256_hex(config_.api_key);
    }
}

HttpServer::~HttpServer() {
    stop();
}

bool HttpServer::start(std::string* error) {
    ensure_winsock();
#ifndef _WIN32
    ::signal(SIGPIPE, SIG_IGN);
#endif

    listen_fd_ = static_cast<SocketHandle>(::socket(AF_INET, SOCK_STREAM, 0));
    if (listen_fd_ == kInvalidSocket) {
        if (error) *error = "socket() failed";
        return false;
    }

    int opt = 1;
#ifdef _WIN32
    ::setsockopt(static_cast<SOCKET>(listen_fd_), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
#else
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(config_.port));
    if (config_.host.empty() || config_.host == "0.0.0.0" || config_.host == "*") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else if (::inet_pton(AF_INET, config_.host.c_str(), &addr.sin_addr) != 1) {
        close_sock(listen_fd_);
        listen_fd_ = kInvalidSocket;
        if (error) *error = "Invalid bind host: " + config_.host;
        return false;
    }

#ifdef _WIN32
    if (::bind(static_cast<SOCKET>(listen_fd_), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
#else
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
#endif
        if (error) *error = "bind() failed";
        close_sock(listen_fd_);
        listen_fd_ = kInvalidSocket;
        return false;
    }

    socklen_t addr_len = sizeof(addr);
#ifdef _WIN32
    if (::getsockname(static_cast<SOCKET>(listen_fd_), reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0) {
#else
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0) {
#endif
        bound_port_ = ntohs(addr.sin_port);
    } else {
        bound_port_ = config_.port;
    }

#ifdef _WIN32
    if (::listen(static_cast<SOCKET>(listen_fd_), 128) != 0) {
#else
    if (::listen(listen_fd_, 128) != 0) {
#endif
        if (error) *error = "listen() failed";
        close_sock(listen_fd_);
        listen_fd_ = kInvalidSocket;
        return false;
    }

    started_at_ = now_unix();
    running_.store(true);
    accept_thread_ = std::thread(&HttpServer::accept_loop, this);
    return true;
}

void HttpServer::stop() {
    bool was = running_.exchange(false);
    if (listen_fd_ != kInvalidSocket) {
#ifdef _WIN32
        ::shutdown(static_cast<SOCKET>(listen_fd_), SD_BOTH);
#else
        ::shutdown(listen_fd_, SHUT_RDWR);
#endif
        close_sock(listen_fd_);
        listen_fd_ = kInvalidSocket;
    }
    if (was && accept_thread_.joinable()) {
        accept_thread_.join();
    }
    if (downloader_) downloader_->cancel();
    std::thread start_to_join;
    {
        std::lock_guard<std::mutex> lk(engine_ctrl_mu_);
        start_to_join = std::move(engine_start_thread_);
    }
    if (start_to_join.joinable()) {
        start_to_join.join();
    }
    std::unique_lock<std::mutex> clk(clients_mu_);
    clients_cv_.wait(clk, [&] { return active_clients_ == 0; });
}

void HttpServer::accept_loop() {
    while (running_.load()) {
        sockaddr_in client_addr{};
        socklen_t len = sizeof(client_addr);
#ifdef _WIN32
        SocketHandle cfd = static_cast<SocketHandle>(::accept(static_cast<SOCKET>(listen_fd_), reinterpret_cast<sockaddr*>(&client_addr), &len));
#else
        SocketHandle cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&client_addr), &len);
#endif
        if (cfd == kInvalidSocket) {
            if (!running_.load()) break;
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        int one = 1;
#ifdef _WIN32
        ::setsockopt(static_cast<SOCKET>(cfd), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
#else
        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#endif
        {
            std::lock_guard<std::mutex> clk(clients_mu_);
            ++active_clients_;
        }
        std::thread([this, cfd]() {
            handle_client(cfd);
            std::lock_guard<std::mutex> clk(clients_mu_);
            if (--active_clients_ == 0) clients_cv_.notify_all();
        }).detach();
    }
}

bool HttpServer::read_http_request(SocketHandle fd, HttpRequest& req, std::string* error) {
#ifdef _WIN32
    DWORD tv_ms = 30000;
    ::setsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv_ms), sizeof(tv_ms));
#else
    struct timeval tv{30, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

    auto do_recv = [&](char* dst, size_t max_len) -> ptrdiff_t {
#ifdef _WIN32
        return static_cast<ptrdiff_t>(::recv(static_cast<SOCKET>(fd), dst, static_cast<int>(max_len), 0));
#else
        return static_cast<ptrdiff_t>(::recv(fd, dst, max_len, 0));
#endif
    };

    std::string raw;
    char buf[8192];
    size_t hdr_end = std::string::npos;
    constexpr size_t kMaxRequestBytes = 192 * 1024 * 1024;

    while (hdr_end == std::string::npos) {
        ptrdiff_t n = do_recv(buf, sizeof(buf));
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
            ptrdiff_t n = do_recv(buf, sizeof(buf));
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
        ptrdiff_t n = do_recv(buf, sizeof(buf));
        if (n <= 0) break;
        body_part.append(buf, static_cast<size_t>(n));
    }
    if (body_part.size() > content_len) body_part.resize(content_len);
    req.body = std::move(body_part);
    return true;
}

bool HttpServer::check_auth(const HttpRequest& req) const {
    if (expected_key_hash_.empty()) return true;
    std::string provided = req.header("x-api-key");
    if (provided.empty()) {
        std::string auth = req.header("authorization");
        if (auth.size() > 7 && to_lower(auth.substr(0, 7)) == "bearer ") {
            provided = trim(auth.substr(7));
        }
    }
    if (provided.empty()) return false;
    return constant_time_eq(sha256_hex(provided), expected_key_hash_);
}

void HttpServer::handle_client(SocketHandle fd) {
    HttpRequest req;
    std::string err;
    if (!read_http_request(fd, req, &err)) {
        close_sock(fd);
        return;
    }

    if (req.method == "OPTIONS") {
        if (req.path.rfind("/api/", 0) == 0) {
            send_anthropic_error(fd, 403, "forbidden", "Cross-origin requests are not allowed on control routes", false);
            close_sock(fd);
            return;
        }
        static constexpr const char kCors[] =
            "HTTP/1.1 204 No Content\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Access-Control-Allow-Headers: Content-Type, Authorization, x-api-key, anthropic-version, anthropic-beta\r\n"
            "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
            "Connection: close\r\n\r\n";
        send_all(fd, kCors, sizeof(kCors) - 1);
        close_sock(fd);
        return;
    }

    if ((req.path == "/" || req.path == "/ui") && req.method == "GET") {
        if (!config_.enable_webui) {
            send_anthropic_error(fd, 404, "not_found_error", "WebUI is disabled in serve mode; use `qwen4-gateway ui`");
        } else {
            handle_webui(fd);
        }
    } else if (req.path == "/api/ui/state" && req.method == "GET") {
        handle_ui_state(fd, req);
    } else if (req.path == "/api/engine/start" && req.method == "POST") {
        handle_engine_start(fd, req);
    } else if (req.path == "/api/engine/stop" && req.method == "POST") {
        handle_engine_stop(fd, req);
    } else if (req.path == "/api/download/start" && req.method == "POST") {
        handle_download_start(fd, req);
    } else if (req.path == "/api/download/cancel" && req.method == "POST") {
        handle_download_cancel(fd, req);
    } else if (req.path == "/api/download/status" && req.method == "GET") {
        handle_download_status(fd, req);
    } else if (req.path == "/health" && req.method == "GET") {
        handle_health(fd);
    } else if (req.path == "/v1/status" && req.method == "GET") {
        handle_status(fd, req);
    } else if (req.path == "/v1/models" && req.method == "GET") {
        handle_models(fd, req);
    } else if (req.path == "/v1/messages" && req.method == "POST") {
        handle_messages(fd, req);
    } else if (req.path == "/v1/responses" && req.method == "POST") {
        handle_responses(fd, req);
    } else if (req.path == "/v1/messages/count_tokens" && req.method == "POST") {
        handle_count_tokens(fd, req);
    } else {
        send_anthropic_error(fd, 404, "not_found_error", "Unknown endpoint: " + req.path);
    }
    close_sock(fd);
}

bool HttpServer::check_control_access(SocketHandle fd, const HttpRequest& req, bool write_op) const {
    if (!config_.enable_webui) {
        send_anthropic_error(fd, 404, "not_found_error", "Control API is disabled in serve mode", false);
        return false;
    }
    if (!check_auth(req)) {
        send_anthropic_error(fd, 401, "authentication_error", "Invalid or missing API key", false);
        return false;
    }
    if (write_op) {
        std::string ct = req.header("content-type");
        std::transform(ct.begin(), ct.end(), ct.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ct.find("application/json") == std::string::npos) {
            send_anthropic_error(fd, 415, "invalid_request_error",
                                 "Control POST routes require Content-Type: application/json", false);
            return false;
        }
        std::string origin = req.header("origin");
        if (!origin.empty()) {
            std::string host = req.header("host");
            std::string auth = origin_authority(origin);
            if (host.empty() || auth != host) {
                send_anthropic_error(fd, 403, "forbidden", "Cross-origin control request rejected", false);
                return false;
            }
        }
    }
    return true;
}

void HttpServer::handle_webui(SocketHandle fd) {
    send_html(fd, 200, kWebUiHtml);
}

void HttpServer::handle_ui_state(SocketHandle fd, const HttpRequest& req) {
    if (!check_control_access(fd, req, false)) return;

    auto st = engine_->stats();
    auto opts = engine_->options();
    auto preset = engine_->preset();
    std::error_code ec;
    bool model_exists = !opts.model_path.empty() && std::filesystem::is_regular_file(opts.model_path, ec);
    int64_t model_bytes = model_exists ? static_cast<int64_t>(std::filesystem::file_size(opts.model_path, ec)) : 0;

    std::string eng_state = "stopped";
    std::string eng_err;
    {
        std::lock_guard<std::mutex> lk(engine_ctrl_mu_);
        if (st.ready) {
            eng_state = "ready";
        } else if (engine_starting_) {
            eng_state = "starting";
        } else {
            eng_err = engine_last_error_.empty() ? engine_->last_error() : engine_last_error_;
            if (!eng_err.empty()) eng_state = "error";
        }
    }

    Json res = Json::object();
    res["engine_state"] = eng_state;
    res["engine_error"] = eng_err;
    res["model_path"] = opts.model_path;
    res["model_exists"] = model_exists;
    res["model_bytes"] = model_bytes;
    res["model_alias"] = config_.model_alias;
    res["preset"] = preset.name;
    res["preset_config"] = opts.preset_name;
    res["kv_mode"] = opts.kv_mode.empty() ? preset.kv_mode : opts.kv_mode;
    res["parallel_slots"] = opts.parallel_slots;
    res["max_context"] = opts.max_context.value_or(preset.max_context);
    res["thinking_mode"] = std::string(to_string(config_.thinking_mode));
    res["api_key_configured"] = !expected_key_hash_.empty();
    res["total_requests"] = st.total_requests;
    res["inflight_requests"] = st.inflight_requests;
    res["total_prompt_tokens"] = st.total_prompt_tokens;
    res["total_reused_tokens"] = st.total_reused_tokens;
    res["total_output_tokens"] = st.total_output_tokens;
    res["last_prefill_tps"] = st.last_prefill_tps;
    res["last_decode_tps"] = st.last_decode_tps;
    if (hardware_.has_value()) {
        Json hw = Json::object();
        hw["gpu_name"] = hardware_->gpu_name;
        hw["vram_mib"] = hardware_->vram_mib;
        hw["gpu_count"] = hardware_->gpu_count;
        hw["system_ram_mib"] = hardware_->system_ram_mib;
        res["hardware"] = std::move(hw);
    }
    if (downloader_) {
        res["download"] = downloader_->status().to_json();
    }
    send_json(fd, 200, res, false);
}

void HttpServer::handle_engine_start(SocketHandle fd, const HttpRequest& req) {
    if (!check_control_access(fd, req, true)) return;

    Json body = Json::object();
    if (!req.body.empty()) {
        std::string perr;
        if (!try_parse_json(req.body, body, &perr) || !body.is_object()) {
            send_anthropic_error(fd, 400, "invalid_request_error", "Invalid JSON: " + perr, false);
            return;
        }
    }
    auto opts = engine_->options();
    if (const Json* mp = body.find("model_path"); mp && mp->is_string() && !mp->as_string().empty()) {
        opts.model_path = mp->as_string();
    }
    if (const Json* ps = body.find("preset"); ps && ps->is_string() && !ps->as_string().empty()) {
        opts.preset_name = ps->as_string();
    }
    if (const Json* kv = body.find("kv_mode"); kv && kv->is_string() && !kv->as_string().empty()) {
        opts.kv_mode = kv->as_string();
    }
    if (const Json* par = body.find("parallel_slots"); par && par->is_number()) {
        opts.parallel_slots = static_cast<int>(par->as_int(1));
    }
    if (const Json* mc = body.find("max_context"); mc && mc->is_number() && mc->as_int(0) >= 512) {
        opts.max_context = mc->as_int(262144);
    }

    HardwarePreset preset;
    try {
        preset = select_preset(opts.preset_name, hardware_);
        (void) build_basalt_serve_args(opts, preset, false);
    } catch (const std::exception& exc) {
        send_anthropic_error(fd, 400, "invalid_request_error", exc.what(), false);
        return;
    }

    std::thread old_thread;
    {
        std::lock_guard<std::mutex> lk(engine_ctrl_mu_);
        if (engine_starting_) {
            send_anthropic_error(fd, 400, "invalid_request_error", "Engine is already starting", false);
            return;
        }
        old_thread = std::move(engine_start_thread_);
        engine_starting_ = true;
        engine_last_error_.clear();
    }
    if (old_thread.joinable()) {
        old_thread.join();
    }

    {
        std::lock_guard<std::mutex> lk(engine_ctrl_mu_);
        engine_start_thread_ = std::thread([this, opts, preset]() {
            engine_->reconfigure(opts, preset);
            std::string err;
            bool ok = engine_->start(&err);
            std::lock_guard<std::mutex> il(engine_ctrl_mu_);
            if (!ok) {
                engine_last_error_ = err;
            }
            engine_starting_ = false;
        });
    }

    Json res = Json::object();
    res["ok"] = true;
    res["state"] = "starting";
    send_json(fd, 200, res, false);
}

void HttpServer::handle_engine_stop(SocketHandle fd, const HttpRequest& req) {
    if (!check_control_access(fd, req, true)) return;

    std::thread finished_thread;
    {
        std::lock_guard<std::mutex> lk(engine_ctrl_mu_);
        if (!engine_starting_) {
            finished_thread = std::move(engine_start_thread_);
        }
    }
    if (finished_thread.joinable()) {
        finished_thread.join();
    }
    engine_->stop();
    {
        std::lock_guard<std::mutex> lk(engine_ctrl_mu_);
        engine_last_error_.clear();
    }
    Json res = Json::object();
    res["ok"] = true;
    res["state"] = "stopped";
    send_json(fd, 200, res, false);
}

void HttpServer::handle_download_start(SocketHandle fd, const HttpRequest& req) {
    if (!check_control_access(fd, req, true)) return;

    Json body;
    std::string perr;
    if (!try_parse_json(req.body, body, &perr) || !body.is_object()) {
        send_anthropic_error(fd, 400, "invalid_request_error", "Invalid JSON: " + perr, false);
        return;
    }
    auto src_opt = parse_download_source(body.at("source").as_string_or("modelscope"));
    if (!src_opt.has_value()) {
        send_anthropic_error(fd, 400, "invalid_request_error", "Unsupported download source", false);
        return;
    }
    DownloadRequest dreq;
    dreq.source = *src_opt;
    dreq.repo = body.at("repo").as_string();
    dreq.filename = body.at("filename").as_string();
    dreq.direct_url = body.at("direct_url").as_string();
    dreq.dest_path = body.at("dest_path").as_string_or(engine_->options().model_path);
    dreq.allowed_root = config_.models_dir;
    dreq.bearer_token = body.at("token").as_string();
    dreq.expected_sha256_hex = body.at("expected_sha256").as_string();

    std::string err;
    if (!downloader_->start(dreq, &err)) {
        send_anthropic_error(fd, 400, "invalid_request_error", err, false);
        return;
    }
    send_json(fd, 200, downloader_->status().to_json(), false);
}

void HttpServer::handle_download_cancel(SocketHandle fd, const HttpRequest& req) {
    if (!check_control_access(fd, req, true)) return;
    if (downloader_) downloader_->cancel();
    send_json(fd, 200, downloader_->status().to_json(), false);
}

void HttpServer::handle_download_status(SocketHandle fd, const HttpRequest& req) {
    if (!check_control_access(fd, req, false)) return;
    send_json(fd, 200, downloader_->status().to_json(), false);
}

void HttpServer::handle_health(SocketHandle fd) {
    auto st = engine_->stats();
    Json res = Json::object();
    res["status"] = st.ready ? "ok" : "loading";
    res["loaded"] = st.ready;
    res["model"] = engine_->model_alias();
    res["parallel_slots"] = st.parallel_slots;
    res["vision"] = st.vision_enabled;
    res["video"] = st.video_enabled;
    res["runtime"] = "cpp20-zero-python";
    res["uptime_s"] = now_unix() - started_at_;
    send_json(fd, 200, res);
}

void HttpServer::handle_status(SocketHandle fd, const HttpRequest& req) {
    if (!check_auth(req)) {
        send_anthropic_error(fd, 401, "authentication_error", "Invalid or missing API key");
        return;
    }
    auto st = engine_->stats();
    Json res = Json::object();
    res["status"] = "ok";
    res["runtime"] = "cpp20-zero-python";
    res["uptime_s"] = now_unix() - started_at_;
    res["loaded"] = st.ready;
    res["model"] = engine_->model_alias();
    res["preset"] = engine_->preset().name;
    res["max_context"] = st.max_context;
    res["thinking_mode"] = std::string(to_string(config_.thinking_mode));
    res["parallel_slots"] = st.parallel_slots;
    res["vision"] = st.vision_enabled;
    res["video"] = st.video_enabled;
    {
        Json vl = Json::object();
        vl["max_width"] = config_.video_policy.max_width;
        vl["max_height"] = config_.video_policy.max_height;
        vl["max_fps"] = config_.video_policy.max_source_fps;
        vl["max_seconds"] = config_.video_policy.max_duration_seconds;
        res["video_limits"] = std::move(vl);
    }
    res["inflight_requests"] = st.inflight_requests;
    res["total_requests"] = st.total_requests;
    res["total_prompt_tokens"] = st.total_prompt_tokens;
    res["total_reused_tokens"] = st.total_reused_tokens;
    res["total_output_tokens"] = st.total_output_tokens;
    res["last_prefill_tps"] = st.last_prefill_tps;
    res["last_decode_tps"] = st.last_decode_tps;
    res["engine_commit"] = st.engine_commit;
    send_json(fd, 200, res);
}

void HttpServer::handle_models(SocketHandle fd, const HttpRequest& req) {
    if (!check_auth(req)) {
        send_anthropic_error(fd, 401, "authentication_error", "Invalid or missing API key");
        return;
    }
    Json model = Json::object();
    model["id"] = config_.model_alias;
    model["object"] = "model";
    model["type"] = "model";
    model["display_name"] = config_.model_alias;
    model["owned_by"] = "local";
    model["created"] = 1764547200;
    model["created_at"] = "2026-12-01T00:00:00Z";
    Json data = Json::array();
    data.push_back(std::move(model));
    Json resp = Json::object();
    resp["object"] = "list";
    resp["data"] = std::move(data);
    resp["has_more"] = false;
    resp["first_id"] = config_.model_alias;
    resp["last_id"] = config_.model_alias;
    send_json(fd, 200, resp);
}

void HttpServer::handle_count_tokens(SocketHandle fd, const HttpRequest& req) {
    if (!check_auth(req)) {
        send_anthropic_error(fd, 401, "authentication_error", "Invalid or missing API key");
        return;
    }
    Json body;
    std::string perr;
    if (!try_parse_json(req.body, body, &perr)) {
        send_anthropic_error(fd, 400, "invalid_request_error", "Invalid JSON: " + perr);
        return;
    }
    try {
        RenderedPrompt rendered =
            render_anthropic_to_qwen4(body, config_.default_reasoning_effort, config_.thinking_mode);
        Json resp = Json::object();
        const std::string text_only = strip_media_sentinels(rendered.text, rendered.media_sentinel_prefix);
        int64_t media_tok_estimate = 0;
        for (const auto& m : rendered.media) {
            media_tok_estimate += (m.kind == MediaKind::Video) ? 2048 : 256;
        }
        resp["input_tokens"] = engine_->count_tokens(text_only) + media_tok_estimate;
        send_json(fd, 200, resp);
    } catch (const std::exception& exc) {
        send_anthropic_error(fd, 400, "invalid_request_error", exc.what());
    }
}

void HttpServer::handle_messages(SocketHandle fd, const HttpRequest& req) {
    if (!check_auth(req)) {
        send_anthropic_error(fd, 401, "authentication_error", "Invalid or missing API key");
        return;
    }
    Json body;
    std::string perr;
    if (!try_parse_json(req.body, body, &perr) || !body.is_object()) {
        send_anthropic_error(fd, 400, "invalid_request_error", "Invalid JSON request body: " + perr);
        return;
    }
    const bool stream = body.at("stream").as_bool(false);

    RenderedPrompt rendered;
    try {
        rendered = render_anthropic_to_qwen4(body, config_.default_reasoning_effort, config_.thinking_mode);
    } catch (const std::exception& exc) {
        send_anthropic_error(fd, 400, "invalid_request_error", exc.what());
        return;
    }
    for (const auto& m : rendered.media) {
        if (m.kind == MediaKind::Video) {
            std::string verr;
            if (!validate_video_policy(m.bytes, config_.video_policy, nullptr, &verr)) {
                send_anthropic_error(fd, 400, "invalid_request_error", verr);
                return;
            }
        }
    }

    const std::string msg_id = "msg_" + random_hex(12);
    const std::string model_name = body.at("model").as_string_or(config_.model_alias);

    GenerationRequest gen_req;
    gen_req.prompt = rendered.text;
    gen_req.media = std::move(rendered.media);
    gen_req.media_sentinel_prefix = rendered.media_sentinel_prefix;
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
        std::string open_kind;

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
            usage["cache_creation_input_tokens"] = 0;
            usage["cache_read_input_tokens"] = 0;
            usage["output_tokens"] = 0;
            msg["usage"] = std::move(usage);
            Json ev = Json::object();
            ev["type"] = "message_start";
            ev["message"] = std::move(msg);
            write_ok = send_sse_event(fd, "message_start", ev);
        };

        auto close_block = [&]() {
            if (open_kind.empty()) return;
            if (open_kind == "thinking") {
                Json sd = Json::object();
                sd["type"] = "signature_delta";
                sd["signature"] = "qwen4-local-thinking";
                Json sdl = Json::object();
                sdl["type"] = "content_block_delta";
                sdl["index"] = block_index;
                sdl["delta"] = std::move(sd);
                write_ok = write_ok && send_sse_event(fd, "content_block_delta", sdl);
            }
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
                if (!started) {
                    write_ok = write_ok && send_chunk(fd, ": keepalive\n\n");
                } else {
                    Json ping = Json::object();
                    ping["type"] = "ping";
                    write_ok = write_ok && send_sse_event(fd, "ping", ping);
                }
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
                usage["cache_creation_input_tokens"] = 0;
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
            }
            send_all(fd, "0\r\n\r\n", 5);
        }
        return;
    }

    std::vector<StreamEvent> all_events;
    if (!rendered.forced_prefix.empty()) {
        parser.feed(rendered.forced_prefix, all_events);
    }
    GenerationResult gres = engine_->generate(
        gen_req,
        [&](std::string_view piece) -> bool { return parser.feed(piece, all_events); });
    parser.finish(all_events);

    if (!gres.ok) {
        const bool policy_err = gres.error.find("video policy:") != std::string::npos;
        send_anthropic_error(fd, policy_err ? 400 : 500, policy_err ? "invalid_request_error" : "api_error",
                             gres.error);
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
        b["signature"] = "qwen4-local-thinking";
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
    usage["cache_creation_input_tokens"] = 0;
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
    send_json(fd, 200, resp);
}

void HttpServer::handle_responses(SocketHandle fd, const HttpRequest& req) {
    if (!check_auth(req)) {
        send_openai_error(fd, 401, "authentication_error", "Invalid or missing API key");
        return;
    }
    Json body;
    std::string perr;
    if (!try_parse_json(req.body, body, &perr) || !body.is_object()) {
        send_openai_error(fd, 400, "invalid_request_error", "Invalid JSON request body: " + perr);
        return;
    }
    const bool stream = body.at("stream").as_bool(false);

    RenderedPrompt rendered;
    try {
        rendered = render_responses_to_qwen4(body, config_.default_reasoning_effort, config_.thinking_mode);
    } catch (const std::exception& exc) {
        send_openai_error(fd, 400, "invalid_request_error", exc.what());
        return;
    }
    for (const auto& m : rendered.media) {
        if (m.kind == MediaKind::Video) {
            std::string verr;
            if (!validate_video_policy(m.bytes, config_.video_policy, nullptr, &verr)) {
                send_openai_error(fd, 400, "invalid_request_error", verr);
                return;
            }
        }
    }

    const std::string resp_id = "resp_" + random_hex(12);
    const std::string model_name = body.at("model").as_string_or(config_.model_alias);
    const int64_t created_at = now_unix();

    GenerationRequest gen_req;
    gen_req.prompt = rendered.text;
    gen_req.media = std::move(rendered.media);
    gen_req.media_sentinel_prefix = rendered.media_sentinel_prefix;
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
        int64_t seq = 0;
        int output_index = -1;
        std::string open_kind;
        std::string open_item_id;
        std::string open_accum;
        Json completed_output = Json::array();

        auto emit_ev = [&](std::string_view type_name, Json payload) {
            payload["type"] = std::string(type_name);
            payload["sequence_number"] = seq++;
            write_ok = write_ok && send_sse_event(fd, type_name, payload);
        };

        auto emit_start = [&](int64_t prompt_toks) {
            if (started) return;
            started = true;
            Json init_resp = make_response_envelope(resp_id, model_name, created_at, "in_progress",
                                                    Json::array(), make_responses_usage(prompt_toks, 0, 0));
            Json ev1 = Json::object();
            ev1["response"] = init_resp;
            emit_ev("response.created", std::move(ev1));
            Json ev2 = Json::object();
            ev2["response"] = std::move(init_resp);
            emit_ev("response.in_progress", std::move(ev2));
        };

        auto close_open_item = [&]() {
            if (open_kind.empty()) return;
            if (open_kind == "reasoning") {
                Json td = Json::object();
                td["item_id"] = open_item_id;
                td["output_index"] = output_index;
                td["summary_index"] = 0;
                td["text"] = open_accum;
                emit_ev("response.reasoning_summary_text.done", std::move(td));

                Json part = Json::object();
                part["type"] = "summary_text";
                part["text"] = open_accum;
                Json pd = Json::object();
                pd["item_id"] = open_item_id;
                pd["output_index"] = output_index;
                pd["summary_index"] = 0;
                pd["part"] = part;
                emit_ev("response.reasoning_summary_part.done", std::move(pd));

                Json summary = Json::array();
                summary.push_back(std::move(part));
                Json item = Json::object();
                item["id"] = open_item_id;
                item["type"] = "reasoning";
                item["status"] = "completed";
                item["summary"] = std::move(summary);
                completed_output.push_back(item);

                Json id_ev = Json::object();
                id_ev["output_index"] = output_index;
                id_ev["item"] = std::move(item);
                emit_ev("response.output_item.done", std::move(id_ev));
            } else if (open_kind == "message") {
                Json td = Json::object();
                td["item_id"] = open_item_id;
                td["output_index"] = output_index;
                td["content_index"] = 0;
                td["text"] = open_accum;
                emit_ev("response.output_text.done", std::move(td));

                Json part = Json::object();
                part["type"] = "output_text";
                part["text"] = open_accum;
                part["annotations"] = Json::array();
                Json pd = Json::object();
                pd["item_id"] = open_item_id;
                pd["output_index"] = output_index;
                pd["content_index"] = 0;
                pd["part"] = part;
                emit_ev("response.content_part.done", std::move(pd));

                Json content = Json::array();
                content.push_back(std::move(part));
                Json item = Json::object();
                item["id"] = open_item_id;
                item["type"] = "message";
                item["status"] = "completed";
                item["role"] = "assistant";
                item["content"] = std::move(content);
                completed_output.push_back(item);

                Json id_ev = Json::object();
                id_ev["output_index"] = output_index;
                id_ev["item"] = std::move(item);
                emit_ev("response.output_item.done", std::move(id_ev));
            }
            open_kind.clear();
            open_item_id.clear();
            open_accum.clear();
        };

        auto emit_events = [&](const std::vector<StreamEvent>& events) {
            for (const auto& ev : events) {
                if (!write_ok) break;
                if (!started) emit_start(0);
                if (ev.kind == StreamEvent::Kind::ThinkingDelta) {
                    if (ev.text.empty()) continue;
                    if (open_kind != "reasoning") {
                        close_open_item();
                        ++output_index;
                        open_kind = "reasoning";
                        open_item_id = "rs_" + random_hex(12);
                        open_accum.clear();

                        Json item = Json::object();
                        item["id"] = open_item_id;
                        item["type"] = "reasoning";
                        item["status"] = "in_progress";
                        item["summary"] = Json::array();
                        Json add = Json::object();
                        add["output_index"] = output_index;
                        add["item"] = std::move(item);
                        emit_ev("response.output_item.added", std::move(add));

                        Json part = Json::object();
                        part["type"] = "summary_text";
                        part["text"] = "";
                        Json padd = Json::object();
                        padd["item_id"] = open_item_id;
                        padd["output_index"] = output_index;
                        padd["summary_index"] = 0;
                        padd["part"] = std::move(part);
                        emit_ev("response.reasoning_summary_part.added", std::move(padd));
                    }
                    open_accum.append(ev.text);
                    Json dl = Json::object();
                    dl["item_id"] = open_item_id;
                    dl["output_index"] = output_index;
                    dl["summary_index"] = 0;
                    dl["delta"] = ev.text;
                    emit_ev("response.reasoning_summary_text.delta", std::move(dl));
                } else if (ev.kind == StreamEvent::Kind::TextDelta) {
                    if (ev.text.empty()) continue;
                    if (open_kind != "message") {
                        close_open_item();
                        ++output_index;
                        open_kind = "message";
                        open_item_id = "msg_" + random_hex(12);
                        open_accum.clear();

                        Json item = Json::object();
                        item["id"] = open_item_id;
                        item["type"] = "message";
                        item["status"] = "in_progress";
                        item["role"] = "assistant";
                        item["content"] = Json::array();
                        Json add = Json::object();
                        add["output_index"] = output_index;
                        add["item"] = std::move(item);
                        emit_ev("response.output_item.added", std::move(add));

                        Json part = Json::object();
                        part["type"] = "output_text";
                        part["text"] = "";
                        part["annotations"] = Json::array();
                        Json padd = Json::object();
                        padd["item_id"] = open_item_id;
                        padd["output_index"] = output_index;
                        padd["content_index"] = 0;
                        padd["part"] = std::move(part);
                        emit_ev("response.content_part.added", std::move(padd));
                    }
                    open_accum.append(ev.text);
                    Json dl = Json::object();
                    dl["item_id"] = open_item_id;
                    dl["output_index"] = output_index;
                    dl["content_index"] = 0;
                    dl["delta"] = ev.text;
                    emit_ev("response.output_text.delta", std::move(dl));
                } else if (ev.kind == StreamEvent::Kind::ToolCall) {
                    close_open_item();
                    ++output_index;
                    const std::string call_id = "call_" + random_hex(12);
                    if (is_custom_tool(rendered.tools, ev.tool_name)) {
                        const std::string item_id = "ctc_" + random_hex(12);
                        const std::string raw_inp = extract_custom_tool_input(ev.tool_input);

                        Json item = Json::object();
                        item["id"] = item_id;
                        item["type"] = "custom_tool_call";
                        item["status"] = "in_progress";
                        item["call_id"] = call_id;
                        item["name"] = ev.tool_name;
                        item["input"] = "";
                        Json add = Json::object();
                        add["output_index"] = output_index;
                        add["item"] = std::move(item);
                        emit_ev("response.output_item.added", std::move(add));

                        Json dl = Json::object();
                        dl["item_id"] = item_id;
                        dl["output_index"] = output_index;
                        dl["delta"] = raw_inp;
                        emit_ev("response.custom_tool_call_input.delta", std::move(dl));

                        Json dn = Json::object();
                        dn["item_id"] = item_id;
                        dn["output_index"] = output_index;
                        dn["input"] = raw_inp;
                        emit_ev("response.custom_tool_call_input.done", std::move(dn));

                        Json done_item = Json::object();
                        done_item["id"] = item_id;
                        done_item["type"] = "custom_tool_call";
                        done_item["status"] = "completed";
                        done_item["call_id"] = call_id;
                        done_item["name"] = ev.tool_name;
                        done_item["input"] = raw_inp;
                        completed_output.push_back(done_item);

                        Json id_ev = Json::object();
                        id_ev["output_index"] = output_index;
                        id_ev["item"] = std::move(done_item);
                        emit_ev("response.output_item.done", std::move(id_ev));
                    } else {
                        const std::string item_id = "fc_" + random_hex(12);
                        const std::string args_json = ev.tool_input.dump();

                        Json item = Json::object();
                        item["id"] = item_id;
                        item["type"] = "function_call";
                        item["status"] = "in_progress";
                        item["call_id"] = call_id;
                        item["name"] = ev.tool_name;
                        item["arguments"] = "";
                        Json add = Json::object();
                        add["output_index"] = output_index;
                        add["item"] = std::move(item);
                        emit_ev("response.output_item.added", std::move(add));

                        Json dl = Json::object();
                        dl["item_id"] = item_id;
                        dl["output_index"] = output_index;
                        dl["delta"] = args_json;
                        emit_ev("response.function_call_arguments.delta", std::move(dl));

                        Json dn = Json::object();
                        dn["item_id"] = item_id;
                        dn["output_index"] = output_index;
                        dn["name"] = ev.tool_name;
                        dn["arguments"] = args_json;
                        emit_ev("response.function_call_arguments.done", std::move(dn));

                        Json done_item = Json::object();
                        done_item["id"] = item_id;
                        done_item["type"] = "function_call";
                        done_item["status"] = "completed";
                        done_item["call_id"] = call_id;
                        done_item["name"] = ev.tool_name;
                        done_item["arguments"] = args_json;
                        completed_output.push_back(done_item);

                        Json id_ev = Json::object();
                        id_ev["output_index"] = output_index;
                        id_ev["item"] = std::move(done_item);
                        emit_ev("response.output_item.done", std::move(id_ev));
                    }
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
            [&]() { write_ok = write_ok && send_chunk(fd, ": keepalive\n\n"); });

        if (write_ok) {
            if (!started) emit_start(gres.prompt_tokens);
            std::vector<StreamEvent> tail_evs;
            parser.finish(tail_evs);
            emit_events(tail_evs);
            close_open_item();

            Json usage = make_responses_usage(gres.prompt_tokens, gres.reused_tokens, gres.output_tokens);
            if (!gres.ok) {
                Json failed = make_response_envelope(resp_id, model_name, created_at, "failed",
                                                     std::move(completed_output), std::move(usage),
                                                     std::nullopt, gres.error);
                Json fev = Json::object();
                fev["response"] = std::move(failed);
                emit_ev("response.failed", std::move(fev));
            } else if (gres.finish_reason == "length" && !parser.saw_tool_call()) {
                Json inc = make_response_envelope(resp_id, model_name, created_at, "incomplete",
                                                  std::move(completed_output), std::move(usage),
                                                  std::string("max_output_tokens"));
                Json iev = Json::object();
                iev["response"] = std::move(inc);
                emit_ev("response.incomplete", std::move(iev));
            } else {
                Json done = make_response_envelope(resp_id, model_name, created_at, "completed",
                                                   std::move(completed_output), std::move(usage));
                Json cev = Json::object();
                cev["response"] = std::move(done);
                emit_ev("response.completed", std::move(cev));
            }
            send_all(fd, "0\r\n\r\n", 5);
        }
        return;
    }

    std::vector<StreamEvent> all_events;
    if (!rendered.forced_prefix.empty()) {
        parser.feed(rendered.forced_prefix, all_events);
    }
    GenerationResult gres = engine_->generate(
        gen_req,
        [&](std::string_view piece) -> bool { return parser.feed(piece, all_events); });
    parser.finish(all_events);

    if (!gres.ok) {
        const bool policy_err = gres.error.find("video policy:") != std::string::npos;
        send_openai_error(fd, policy_err ? 400 : 500, policy_err ? "invalid_request_error" : "server_error",
                          gres.error);
        return;
    }

    Json output = Json::array();
    std::string acc_thinking;
    std::string acc_text;
    auto flush_thinking = [&]() {
        if (acc_thinking.empty()) return;
        Json part = Json::object();
        part["type"] = "summary_text";
        part["text"] = std::move(acc_thinking);
        Json summary = Json::array();
        summary.push_back(std::move(part));
        Json item = Json::object();
        item["id"] = "rs_" + random_hex(12);
        item["type"] = "reasoning";
        item["status"] = "completed";
        item["summary"] = std::move(summary);
        output.push_back(std::move(item));
        acc_thinking.clear();
    };
    auto flush_text = [&]() {
        if (acc_text.empty()) return;
        Json part = Json::object();
        part["type"] = "output_text";
        part["text"] = std::move(acc_text);
        part["annotations"] = Json::array();
        Json content = Json::array();
        content.push_back(std::move(part));
        Json item = Json::object();
        item["id"] = "msg_" + random_hex(12);
        item["type"] = "message";
        item["status"] = "completed";
        item["role"] = "assistant";
        item["content"] = std::move(content);
        output.push_back(std::move(item));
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
            const std::string call_id = "call_" + random_hex(12);
            if (is_custom_tool(rendered.tools, ev.tool_name)) {
                Json item = Json::object();
                item["id"] = "ctc_" + random_hex(12);
                item["type"] = "custom_tool_call";
                item["status"] = "completed";
                item["call_id"] = call_id;
                item["name"] = ev.tool_name;
                item["input"] = extract_custom_tool_input(ev.tool_input);
                output.push_back(std::move(item));
            } else {
                Json item = Json::object();
                item["id"] = "fc_" + random_hex(12);
                item["type"] = "function_call";
                item["status"] = "completed";
                item["call_id"] = call_id;
                item["name"] = ev.tool_name;
                item["arguments"] = ev.tool_input.dump();
                output.push_back(std::move(item));
            }
        }
    }
    flush_thinking();
    flush_text();

    Json usage = make_responses_usage(gres.prompt_tokens, gres.reused_tokens, gres.output_tokens);
    const bool incomplete = (gres.finish_reason == "length" && !parser.saw_tool_call());
    Json resp = make_response_envelope(
        resp_id, model_name, created_at,
        incomplete ? "incomplete" : "completed",
        std::move(output), std::move(usage),
        incomplete ? std::optional<std::string>("max_output_tokens") : std::nullopt);
    send_json(fd, 200, resp);
}

}  // namespace qwen4
