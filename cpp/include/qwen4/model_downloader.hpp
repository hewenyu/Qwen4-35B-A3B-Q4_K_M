#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "qwen4/json.hpp"

namespace qwen4 {

enum class DownloadSource {
    ModelScope,
    HfMirror,
    HuggingFace,
    DirectUrl,
};

enum class DownloadState {
    Idle,
    Downloading,
    Verifying,
    Completed,
    Cancelled,
    Error,
};

std::optional<DownloadSource> parse_download_source(std::string_view raw);
std::string_view to_string(DownloadSource source);
std::string_view to_string(DownloadState state);

struct DownloadRequest {
    DownloadSource source = DownloadSource::ModelScope;
    std::string repo;
    std::string filename;
    std::string direct_url;
    std::string dest_path;
    std::string allowed_root;
    std::string bearer_token;
    std::string expected_sha256_hex;
};

struct DownloadStatus {
    DownloadState state = DownloadState::Idle;
    std::string source;
    std::string url;
    std::string dest_path;
    int64_t downloaded_bytes = 0;
    int64_t total_bytes = 0;
    double speed_bps = 0.0;
    double eta_seconds = -1.0;
    double percent = 0.0;
    std::string message;
    std::string error;

    Json to_json() const;
};

/// Resumable HTTPS model downloader (WinHTTP on Windows, system curl on POSIX).
class ModelDownloader {
public:
    ModelDownloader() = default;
    ~ModelDownloader();

    ModelDownloader(const ModelDownloader&) = delete;
    ModelDownloader& operator=(const ModelDownloader&) = delete;

    static std::string resolve_url(const DownloadRequest& req);
    static bool validate_request(const DownloadRequest& req, std::string* resolved_url,
                                 std::string* canonical_dest, std::string* error);

    bool start(const DownloadRequest& req, std::string* error = nullptr);
    void cancel();
    DownloadStatus status() const;

private:
    void worker(DownloadRequest req, std::string url, std::string canonical_dest);

    mutable std::mutex mu_;
    DownloadStatus status_;
    bool running_ = false;
    std::atomic<bool> cancel_requested_{false};
    std::thread worker_thread_;
};

}  // namespace qwen4
