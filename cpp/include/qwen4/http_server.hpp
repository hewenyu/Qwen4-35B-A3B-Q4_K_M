#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "qwen4/basalt_engine.hpp"
#include "qwen4/key_store.hpp"
#include "qwen4/pool_router.hpp"

namespace qwen4 {

struct HttpRequest {
    std::string method;
    std::string path;
    std::string query;
    std::map<std::string, std::string> headers;  // lowercased header names
    std::string body;

    std::string header(std::string_view key) const;
};

struct GatewayServerConfig {
    std::string host = "0.0.0.0";
    int port = 18080;
    std::string admin_key;
    std::string default_reasoning_effort;
    std::string model_alias = "Qwen4-35B-A3B";
};

class HttpServer {
public:
    HttpServer(GatewayServerConfig config,
               std::shared_ptr<KeyStore> keys,
               std::shared_ptr<BasaltEngine> engine,
               std::shared_ptr<PoolRouter> pool);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    bool start(std::string* error = nullptr);
    void stop();
    int bound_port() const { return bound_port_; }
    bool running() const { return running_.load(); }

private:
    void accept_loop();
    void handle_client(int client_fd);
    bool read_http_request(int fd, HttpRequest& req, std::string* error);

    void handle_health(int fd);
    void handle_status(int fd, const HttpRequest& req);
    void handle_models(int fd, const HttpRequest& req);
    void handle_messages(int fd, const HttpRequest& req);
    void handle_count_tokens(int fd, const HttpRequest& req);
    void handle_admin_keys(int fd, const HttpRequest& req);
    void handle_admin_backends(int fd, const HttpRequest& req);

    std::string extract_api_key(const HttpRequest& req) const;
    bool check_admin_auth(const HttpRequest& req) const;

    GatewayServerConfig config_;
    std::shared_ptr<KeyStore> keys_;
    std::shared_ptr<BasaltEngine> engine_;
    std::shared_ptr<PoolRouter> pool_;

    int listen_fd_ = -1;
    int bound_port_ = 0;
    int64_t started_at_ = 0;
    std::atomic<bool> running_{false};
    std::thread accept_thread_;
};

}  // namespace qwen4
