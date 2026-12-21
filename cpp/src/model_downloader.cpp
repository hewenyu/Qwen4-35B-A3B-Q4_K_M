#include "qwen4/model_downloader.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <vector>

#include "qwen4/basalt_pack.hpp"
#include "qwen4/sha256.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#else
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace qwen4 {

namespace {

std::string to_lower_copy(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string trim_copy(std::string_view s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

bool has_control_chars(std::string_view s) {
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f) return true;
    }
    return false;
}

bool is_forbidden_ssrf_host(std::string_view host_raw) {
    std::string h = to_lower_copy(host_raw);
    if (h.empty()) return true;
    if (h.front() == '[' && h.back() == ']') {
        h = h.substr(1, h.size() - 2);
    }
    if (h == "localhost" || h.ends_with(".localhost") || h == "::1" || h == "::" ||
        h.rfind("fe80:", 0) == 0 || h.rfind("fc", 0) == 0 || h.rfind("fd", 0) == 0) {
        return true;
    }
    unsigned a = 0, b = 0, c = 0, d = 0;
    char tail = '\0';
    if (std::sscanf(h.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) == 4 &&
        a <= 255 && b <= 255 && c <= 255 && d <= 255) {
        if (a == 0 || a == 10 || a == 127) return true;
        if (a == 169 && b == 254) return true;
        if (a == 172 && b >= 16 && b <= 31) return true;
        if (a == 192 && b == 168) return true;
        if (a == 100 && b >= 64 && b <= 127) return true;
    }
    return false;
}

bool validate_https_url(std::string_view url, std::string* error) {
    if (url.empty() || has_control_chars(url)) {
        if (error) *error = "Download URL is empty or contains control characters";
        return false;
    }
    constexpr std::string_view kHttps = "https://";
    if (url.rfind(kHttps, 0) != 0) {
        if (error) *error = "Only https:// download URLs are permitted";
        return false;
    }
    std::string_view rest = url.substr(kHttps.size());
    size_t slash = rest.find('/');
    std::string_view authority = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
    if (authority.find('@') != std::string_view::npos) {
        if (error) *error = "Userinfo in download URL is not permitted";
        return false;
    }
    std::string_view host = authority;
    if (!host.empty() && host.front() == '[') {
        size_t close = host.find(']');
        if (close == std::string_view::npos) {
            if (error) *error = "Malformed IPv6 host in download URL";
            return false;
        }
        host = host.substr(0, close + 1);
    } else {
        size_t colon = host.rfind(':');
        if (colon != std::string_view::npos) host = host.substr(0, colon);
    }
    if (is_forbidden_ssrf_host(host)) {
        if (error) *error = "Refusing download from loopback or private network host";
        return false;
    }
    return true;
}

bool validate_dest_path(std::string_view dest_raw, std::string_view allowed_root_raw,
                        std::string* canonical_dest, std::string* error) {
    std::string dest_str = trim_copy(dest_raw);
    if (dest_str.empty() || has_control_chars(dest_str)) {
        if (error) *error = "Destination path is empty or invalid";
        return false;
    }
    std::filesystem::path dest(dest_str);
    for (const auto& part : dest) {
        if (part == "..") {
            if (error) *error = "Destination path must not contain '..'";
            return false;
        }
    }
    if (to_lower_copy(dest.extension().string()) != ".basalt") {
        if (error) *error = "Destination path must end with .basalt";
        return false;
    }

    std::error_code ec;
    std::filesystem::path abs_dest;
    if (!allowed_root_raw.empty()) {
        std::filesystem::path root = std::filesystem::weakly_canonical(std::filesystem::path(allowed_root_raw), ec);
        if (ec || root.empty()) {
            if (error) *error = "Failed to resolve allowed models directory";
            return false;
        }
        if (dest.is_relative()) {
            abs_dest = std::filesystem::weakly_canonical(root / dest, ec);
        } else {
            abs_dest = std::filesystem::weakly_canonical(dest, ec);
        }
        if (ec) {
            if (error) *error = "Failed to canonicalize destination path";
            return false;
        }
        auto root_it = root.begin();
        auto dest_it = abs_dest.begin();
        for (; root_it != root.end(); ++root_it, ++dest_it) {
            if (dest_it == abs_dest.end() || *root_it != *dest_it) {
                if (error) *error = "Destination path escapes allowed models directory";
                return false;
            }
        }
    } else {
        abs_dest = std::filesystem::weakly_canonical(dest, ec);
        if (ec) abs_dest = dest.lexically_normal();
    }

    if (std::filesystem::is_symlink(abs_dest, ec)) {
        if (error) *error = "Destination path must not be a symlink";
        return false;
    }
    if (canonical_dest) *canonical_dest = abs_dest.string();
    return true;
}

bool compute_file_sha256_hex(const std::filesystem::path& p,
                             const std::atomic<bool>& cancel_flag,
                             std::string* out_hex,
                             std::string* error) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        if (error) *error = "Failed to open file for SHA-256 verification: " + p.string();
        return false;
    }
    Sha256 hasher;
    std::vector<char> buf(1024 * 1024);
    while (in) {
        if (cancel_flag.load()) {
            if (error) *error = "Cancelled by user";
            return false;
        }
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        std::streamsize n = in.gcount();
        if (n > 0) hasher.update(reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(n));
    }
    auto digest = hasher.finalize();
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (uint8_t b : digest) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0f]);
    }
    if (out_hex) *out_hex = std::move(hex);
    return true;
}

#ifdef _WIN32

constexpr DWORD kHttpRangeNotSatisfiable = 416;

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

int64_t parse_content_range_total(const std::wstring& header) {
    size_t slash = header.rfind(L'/');
    if (slash == std::wstring::npos || slash + 1 >= header.size()) return -1;
    wchar_t* endp = nullptr;
    long long v = std::wcstoll(header.c_str() + slash + 1, &endp, 10);
    return (endp != header.c_str() + slash + 1 && v > 0) ? static_cast<int64_t>(v) : -1;
}

bool winhttp_download_file(const std::string& url,
                           const std::string& bearer_token,
                           const std::filesystem::path& part_path,
                           int64_t existing_bytes,
                           const std::atomic<bool>& cancel_flag,
                           const std::function<void(int64_t done, int64_t total, double bps)>& on_progress,
                           std::string* error) {
    std::wstring wurl = utf8_to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host_buf[512]{};
    wchar_t path_buf[4096]{};
    uc.lpszHostName = host_buf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host_buf));
    uc.lpszUrlPath = path_buf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path_buf));

    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        if (error) *error = "WinHttpCrackUrl failed for URL: " + url;
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"qwen4-gateway/1.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        if (error) *error = "WinHttpOpen failed";
        return false;
    }
    struct Guard {
        HINTERNET h = nullptr;
        ~Guard() {
            if (h) WinHttpCloseHandle(h);
        }
    } gSession{hSession};

    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
    WinHttpSetTimeouts(hSession, 15000, 15000, 30000, 60000);

    HINTERNET hConnect = WinHttpConnect(hSession, host_buf, uc.nPort, 0);
    if (!hConnect) {
        if (error) *error = "WinHttpConnect failed";
        return false;
    }
    Guard gConnect{hConnect};

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path_buf, nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) {
        if (error) *error = "WinHttpOpenRequest failed";
        return false;
    }
    Guard gReq{hReq};

    std::wstring extra_headers;
    if (existing_bytes > 0) {
        extra_headers += L"Range: bytes=" + std::to_wstring(existing_bytes) + L"-\r\n";
    }
    if (!bearer_token.empty()) {
        extra_headers += L"Authorization: Bearer " + utf8_to_wide(bearer_token) + L"\r\n";
    }
    if (!extra_headers.empty()) {
        WinHttpAddRequestHeaders(hReq, extra_headers.c_str(), static_cast<DWORD>(extra_headers.size()),
                                 WINHTTP_ADDREQ_FLAG_ADD);
    }

    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(hReq, nullptr)) {
        if (error) *error = "WinHTTP request failed (network or TLS error)";
        return false;
    }

    DWORD status_code = 0;
    DWORD sc_size = sizeof(status_code);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sc_size, WINHTTP_NO_HEADER_INDEX);

    if (status_code == kHttpRangeNotSatisfiable && existing_bytes > 0) {
        wchar_t cr_buf[128]{};
        DWORD cr_len = sizeof(cr_buf);
        int64_t expected_total = -1;
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX,
                                cr_buf, &cr_len, WINHTTP_NO_HEADER_INDEX)) {
            expected_total = parse_content_range_total(cr_buf);
        }
        if (expected_total > 0 && expected_total == existing_bytes) {
            on_progress(existing_bytes, existing_bytes, 0.0);
            return true;
        }
        if (error) *error = "Partial file size does not match remote Content-Range; remove .part and retry";
        return false;
    }
    if (status_code != 200 && status_code != 206) {
        if (error) *error = "HTTP download failed with status " + std::to_string(status_code);
        return false;
    }

    bool append = (status_code == 206 && existing_bytes > 0);
    int64_t written = append ? existing_bytes : 0;

    wchar_t cl_buf[64]{};
    DWORD cl_len = sizeof(cl_buf);
    int64_t content_len = 0;
    if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                            cl_buf, &cl_len, WINHTTP_NO_HEADER_INDEX)) {
        content_len = std::wcstoll(cl_buf, nullptr, 10);
    }
    int64_t total_bytes = (content_len > 0) ? (append ? existing_bytes + content_len : content_len) : 0;

    std::ofstream out(part_path, std::ios::binary | (append ? (std::ios::out | std::ios::app)
                                                            : (std::ios::out | std::ios::trunc)));
    if (!out) {
        if (error) *error = "Failed to open destination file: " + part_path.string();
        return false;
    }

    std::vector<char> buf(512 * 1024);
    auto last_t = std::chrono::steady_clock::now();
    int64_t last_b = written;
    double ema_bps = 0.0;
    on_progress(written, total_bytes, 0.0);

    for (;;) {
        if (cancel_flag.load()) {
            if (error) *error = "Cancelled by user";
            return false;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail)) {
            if (error) *error = "WinHttpQueryDataAvailable failed";
            return false;
        }
        if (avail == 0) break;

        DWORD to_read = static_cast<DWORD>(std::min<size_t>(avail, buf.size()));
        DWORD got = 0;
        if (!WinHttpReadData(hReq, buf.data(), to_read, &got)) {
            if (error) *error = "WinHttpReadData failed";
            return false;
        }
        if (got == 0) break;

        out.write(buf.data(), static_cast<std::streamsize>(got));
        if (!out) {
            if (error) *error = "Disk write failed while downloading model";
            return false;
        }
        written += static_cast<int64_t>(got);

        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - last_t).count();
        if (dt >= 0.25) {
            double inst = static_cast<double>(written - last_b) / dt;
            ema_bps = (ema_bps <= 0.0) ? inst : (0.35 * inst + 0.65 * ema_bps);
            last_t = now;
            last_b = written;
            on_progress(written, total_bytes, ema_bps);
        }
    }

    out.flush();
    if (!out) {
        if (error) *error = "Failed flushing downloaded file";
        return false;
    }
    if (total_bytes > 0 && written < total_bytes) {
        if (error) *error = "Download truncated before expected Content-Length";
        return false;
    }
    on_progress(written, total_bytes > 0 ? total_bytes : written, ema_bps);
    return true;
}

#else

int64_t posix_probe_content_length(const std::string& url, const std::string& bearer_token) {
    int pipefd[2];
    if (::pipe(pipefd) != 0) return 0;
    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return 0;
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::close(pipefd[1]);
        std::vector<std::string> args = {
            "curl", "-fsSLI", "--globoff",
            "--proto", "=https", "--proto-redir", "=https",
            "--connect-timeout", "10", "--max-time", "20",
        };
        if (!bearer_token.empty()) {
            args.push_back("-H");
            args.push_back("Authorization: Bearer " + bearer_token);
        }
        args.push_back(url);
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        ::execvp("curl", argv.data());
        ::_exit(127);
    }
    ::close(pipefd[1]);
    std::string out;
    char buf[1024];
    for (;;) {
        ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(pipefd[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);

    int64_t total = 0;
    size_t pos = 0;
    while (pos < out.size()) {
        size_t nl = out.find('\n', pos);
        std::string line = (nl == std::string::npos) ? out.substr(pos) : out.substr(pos, nl - pos);
        if (to_lower_copy(line).rfind("content-length:", 0) == 0) {
            std::string v = trim_copy(line.substr(15));
            int64_t parsed = std::strtoll(v.c_str(), nullptr, 10);
            if (parsed > 0) total = parsed;
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return total;
}

bool posix_curl_download_file(const std::string& url,
                              const std::string& bearer_token,
                              const std::filesystem::path& part_path,
                              int64_t existing_bytes,
                              const std::atomic<bool>& cancel_flag,
                              const std::function<void(int64_t done, int64_t total, double bps)>& on_progress,
                              std::string* error) {
    int64_t total_bytes = posix_probe_content_length(url, bearer_token);
    on_progress(existing_bytes, total_bytes, 0.0);

    pid_t pid = ::fork();
    if (pid < 0) {
        if (error) *error = "fork() failed for curl";
        return false;
    }
    if (pid == 0) {
        std::vector<std::string> args = {
            "curl", "-fL", "--silent", "--show-error", "--globoff",
            "--proto", "=https", "--proto-redir", "=https",
            "--retry", "3", "--connect-timeout", "15",
            "-C", "-", "-o", part_path.string(),
        };
        if (!bearer_token.empty()) {
            args.push_back("-H");
            args.push_back("Authorization: Bearer " + bearer_token);
        }
        args.push_back(url);
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        ::execvp("curl", argv.data());
        ::_exit(127);
    }

    auto last_t = std::chrono::steady_clock::now();
    int64_t last_b = existing_bytes;
    double ema_bps = 0.0;
    int status = 0;

    for (;;) {
        if (cancel_flag.load()) {
            ::kill(pid, SIGTERM);
            ::waitpid(pid, &status, 0);
            if (error) *error = "Cancelled by user";
            return false;
        }
        pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0) {
            if (error) *error = "waitpid() failed for curl";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        std::error_code ec;
        int64_t cur = std::filesystem::is_regular_file(part_path, ec)
                          ? static_cast<int64_t>(std::filesystem::file_size(part_path, ec))
                          : 0;
        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - last_t).count();
        if (dt >= 0.25) {
            double inst = static_cast<double>(std::max<int64_t>(0, cur - last_b)) / dt;
            ema_bps = (ema_bps <= 0.0) ? inst : (0.35 * inst + 0.65 * ema_bps);
            last_t = now;
            last_b = cur;
            on_progress(cur, total_bytes, ema_bps);
        }
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (error) {
            *error = "curl exited with code " + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        }
        return false;
    }

    std::error_code ec;
    int64_t final_size = std::filesystem::is_regular_file(part_path, ec)
                             ? static_cast<int64_t>(std::filesystem::file_size(part_path, ec))
                             : 0;
    on_progress(final_size, total_bytes > 0 ? total_bytes : final_size, ema_bps);
    return true;
}

#endif

}  // namespace

std::optional<DownloadSource> parse_download_source(std::string_view raw) {
    std::string s = to_lower_copy(trim_copy(raw));
    if (s.empty() || s == "modelscope" || s == "ms") return DownloadSource::ModelScope;
    if (s == "hf-mirror") return DownloadSource::HfMirror;
    if (s == "huggingface" || s == "hf") return DownloadSource::HuggingFace;
    if (s == "url" || s == "direct") return DownloadSource::DirectUrl;
    return std::nullopt;
}

std::string_view to_string(DownloadSource source) {
    switch (source) {
        case DownloadSource::ModelScope: return "modelscope";
        case DownloadSource::HfMirror: return "hf-mirror";
        case DownloadSource::HuggingFace: return "huggingface";
        case DownloadSource::DirectUrl: return "url";
    }
    return "modelscope";
}

std::string_view to_string(DownloadState state) {
    switch (state) {
        case DownloadState::Idle: return "idle";
        case DownloadState::Downloading: return "downloading";
        case DownloadState::Verifying: return "verifying";
        case DownloadState::Completed: return "completed";
        case DownloadState::Cancelled: return "cancelled";
        case DownloadState::Error: return "error";
    }
    return "idle";
}

Json DownloadStatus::to_json() const {
    Json j = Json::object();
    j["state"] = std::string(to_string(state));
    j["source"] = source;
    j["url"] = url;
    j["dest_path"] = dest_path;
    j["downloaded_bytes"] = downloaded_bytes;
    j["total_bytes"] = total_bytes;
    j["speed_bps"] = speed_bps;
    j["eta_seconds"] = eta_seconds;
    j["percent"] = percent;
    j["message"] = message;
    j["error"] = error;
    return j;
}

ModelDownloader::~ModelDownloader() {
    cancel();
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lk(mu_);
        to_join = std::move(worker_thread_);
    }
    if (to_join.joinable()) to_join.join();
}

std::string ModelDownloader::resolve_url(const DownloadRequest& req) {
    std::string repo = trim_copy(req.repo);
    std::string file = trim_copy(req.filename);
    if (req.source == DownloadSource::DirectUrl) {
        return trim_copy(req.direct_url);
    }
    if (repo.empty() || file.empty()) {
        return {};
    }
    if (req.source == DownloadSource::ModelScope) {
        return "https://modelscope.cn/models/" + repo + "/resolve/master/" + file;
    }
    if (req.source == DownloadSource::HfMirror) {
        return "https://hf-mirror.com/" + repo + "/resolve/main/" + file;
    }
    return "https://huggingface.co/" + repo + "/resolve/main/" + file;
}

bool ModelDownloader::validate_request(const DownloadRequest& req, std::string* resolved_url,
                                       std::string* canonical_dest, std::string* error) {
    if (has_control_chars(req.bearer_token)) {
        if (error) *error = "Bearer token contains invalid control characters";
        return false;
    }
    std::string url = resolve_url(req);
    if (!validate_https_url(url, error)) {
        return false;
    }
    std::string dest;
    if (!validate_dest_path(req.dest_path, req.allowed_root, &dest, error)) {
        return false;
    }
    if (resolved_url) *resolved_url = std::move(url);
    if (canonical_dest) *canonical_dest = std::move(dest);
    return true;
}

bool ModelDownloader::start(const DownloadRequest& req, std::string* error) {
    std::string url;
    std::string canonical_dest;
    if (!validate_request(req, &url, &canonical_dest, error)) {
        return false;
    }

    std::thread old_thread;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (running_) {
            if (error) *error = "A model download is already in progress";
            return false;
        }
        old_thread = std::move(worker_thread_);
        running_ = true;
        cancel_requested_.store(false);
        status_ = DownloadStatus{};
        status_.state = DownloadState::Downloading;
        status_.source = std::string(to_string(req.source));
        status_.url = url;
        status_.dest_path = canonical_dest;
        status_.message = "Connecting...";
    }
    if (old_thread.joinable()) old_thread.join();

    std::lock_guard<std::mutex> lk(mu_);
    worker_thread_ = std::thread(&ModelDownloader::worker, this, req, std::move(url), std::move(canonical_dest));
    return true;
}

void ModelDownloader::cancel() {
    cancel_requested_.store(true);
}

DownloadStatus ModelDownloader::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    return status_;
}

void ModelDownloader::worker(DownloadRequest req, std::string url, std::string canonical_dest) {
    auto finish_err = [&](DownloadState st, const std::string& msg) {
        std::lock_guard<std::mutex> lk(mu_);
        status_.state = st;
        status_.speed_bps = 0.0;
        status_.eta_seconds = -1.0;
        if (st == DownloadState::Error) {
            status_.error = msg;
            status_.message = "Download failed";
        } else {
            status_.message = msg;
        }
        running_ = false;
    };

    std::filesystem::path dest(canonical_dest);
    std::filesystem::path part = dest;
    part += ".part";

    std::error_code ec;
    if (dest.has_parent_path()) {
        std::filesystem::create_directories(dest.parent_path(), ec);
        if (ec) {
            finish_err(DownloadState::Error, "Failed to create destination directory: " + ec.message());
            return;
        }
    }

    int64_t existing = 0;
    if (std::filesystem::is_regular_file(part, ec)) {
        existing = static_cast<int64_t>(std::filesystem::file_size(part, ec));
    }

    auto on_progress = [&](int64_t done, int64_t total, double bps) {
        std::lock_guard<std::mutex> lk(mu_);
        status_.downloaded_bytes = done;
        status_.total_bytes = total;
        status_.speed_bps = bps;
        if (total > 0) {
            status_.percent = std::min(100.0, 100.0 * static_cast<double>(done) / static_cast<double>(total));
            status_.eta_seconds = (bps > 1.0 && total > done) ? static_cast<double>(total - done) / bps : 0.0;
        } else {
            status_.percent = 0.0;
            status_.eta_seconds = -1.0;
        }
        status_.message = (existing > 0 && done == existing) ? "Resuming..." : "Downloading...";
    };

    std::string err;
    bool ok = false;
#ifdef _WIN32
    ok = winhttp_download_file(url, req.bearer_token, part, existing, cancel_requested_, on_progress, &err);
#else
    ok = posix_curl_download_file(url, req.bearer_token, part, existing, cancel_requested_, on_progress, &err);
#endif

    if (!ok) {
        if (cancel_requested_.load()) {
            finish_err(DownloadState::Cancelled, "Cancelled (partial file kept for resume)");
        } else {
            finish_err(DownloadState::Error, err.empty() ? "Download failed" : err);
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.state = DownloadState::Verifying;
        status_.speed_bps = 0.0;
        status_.eta_seconds = 0.0;
        status_.message = "Verifying BASALTMF v2 header...";
    }

    if (!req.expected_sha256_hex.empty()) {
        std::string actual;
        if (!compute_file_sha256_hex(part, cancel_requested_, &actual, &err)) {
            finish_err(cancel_requested_.load() ? DownloadState::Cancelled : DownloadState::Error, err);
            return;
        }
        if (to_lower_copy(actual) != to_lower_copy(trim_copy(req.expected_sha256_hex))) {
            finish_err(DownloadState::Error, "SHA-256 mismatch: expected " + req.expected_sha256_hex + ", got " + actual);
            return;
        }
    }

    try {
        (void) inspect_basalt_pack(part);
    } catch (const std::exception& exc) {
        finish_err(DownloadState::Error, std::string("BASALTMF v2 verification failed: ") + exc.what());
        return;
    }

    std::filesystem::remove(dest, ec);
    ec.clear();
    std::filesystem::rename(part, dest, ec);
    if (ec) {
        finish_err(DownloadState::Error, "Failed to move completed model into place: " + ec.message());
        return;
    }

    std::lock_guard<std::mutex> lk(mu_);
    status_.state = DownloadState::Completed;
    status_.percent = 100.0;
    status_.speed_bps = 0.0;
    status_.eta_seconds = 0.0;
    status_.message = "Download verified and ready";
    running_ = false;
}

}  // namespace qwen4
