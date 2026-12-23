#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "qwen4/basalt_engine.hpp"
#include "qwen4/model_downloader.hpp"
#include "qwen4/qwen4_protocol.hpp"
#include "qwen4/video_guard.hpp"

namespace qwen4 {

struct HttpRequest {
    std::string method;
    std::string path;
    std::string query;
    std::map<std::string, std::string> headers;
    std::string body;

    std::string header(std::string_view key) const;
};

struct GatewayServerConfig {
    std::string host = "0.0.0.0";
    int port = 18080;
    std::string api_key;
    std::string default_reasoning_effort;
    ThinkingMode thinking_mode = ThinkingMode::Off;
    std::string model_alias = "Qwen4-35B-A3B";
    bool enable_webui = false;
    std::string models_dir;
    VideoPolicy video_policy;
};

class HttpServer {
public:
    HttpServer(GatewayServerConfig config, std::shared_ptr<BasaltEngine> engine);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    bool start(std::string* error = nullptr);
    void stop();
    int bound_port() const { return bound_port_; }
    bool running() const { return running_.load(); }

private:
#ifdef _WIN32
    using SocketHandle = uintptr_t;
    static constexpr SocketHandle kInvalidSocket = static_cast<SocketHandle>(~0ull);
#else
    using SocketHandle = int;
    static constexpr SocketHandle kInvalidSocket = -1;
#endif

    void accept_loop();
    void handle_client(SocketHandle client_fd);
    bool read_http_request(SocketHandle fd, HttpRequest& req, std::string* error);

    void handle_webui(SocketHandle fd);
    void handle_ui_state(SocketHandle fd, const HttpRequest& req);
    void handle_engine_start(SocketHandle fd, const HttpRequest& req);
    void handle_engine_stop(SocketHandle fd, const HttpRequest& req);
    void handle_download_start(SocketHandle fd, const HttpRequest& req);
    void handle_download_cancel(SocketHandle fd, const HttpRequest& req);
    void handle_download_status(SocketHandle fd, const HttpRequest& req);

    void handle_health(SocketHandle fd);
    void handle_status(SocketHandle fd, const HttpRequest& req);
    void handle_models(SocketHandle fd, const HttpRequest& req);
    void handle_messages(SocketHandle fd, const HttpRequest& req);
    void handle_responses(SocketHandle fd, const HttpRequest& req);
    void handle_count_tokens(SocketHandle fd, const HttpRequest& req);

    bool check_auth(const HttpRequest& req) const;
    bool check_control_access(SocketHandle fd, const HttpRequest& req, bool write_op) const;

    GatewayServerConfig config_;
    std::string expected_key_hash_;
    std::shared_ptr<BasaltEngine> engine_;
    std::unique_ptr<ModelDownloader> downloader_;
    std::optional<HardwareInfo> hardware_;

    mutable std::mutex engine_ctrl_mu_;
    bool engine_starting_ = false;
    std::string engine_last_error_;
    std::thread engine_start_thread_;

    mutable std::mutex clients_mu_;
    std::condition_variable clients_cv_;
    int active_clients_ = 0;

    SocketHandle listen_fd_ = kInvalidSocket;
    int bound_port_ = 0;
    int64_t started_at_ = 0;
    std::atomic<bool> running_{false};
    std::thread accept_thread_;
};

}  // namespace qwen4
