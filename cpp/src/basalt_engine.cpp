#include "qwen4/basalt_engine.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "qwen4/sha256.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace basalt::program::tokenizer {
void pretok_qwen35(const char* text, size_t size, std::vector<size_t>& ends);
}

namespace qwen4 {

namespace {

#ifdef _WIN32
void close_handle_if_valid(void*& h) {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(h));
        h = nullptr;
    }
}

std::string quote_win_arg(const std::string& arg) {
    if (arg.empty()) return "\"\"";
    bool need_quotes = arg.find_first_of(" \t\n\v\"") != std::string::npos;
    if (!need_quotes) return arg;
    std::string out = "\"";
    for (size_t i = 0; i < arg.size(); ++i) {
        size_t bs = 0;
        while (i < arg.size() && arg[i] == '\\') {
            ++bs;
            ++i;
        }
        if (i == arg.size()) {
            out.append(bs * 2, '\\');
            break;
        } else if (arg[i] == '"') {
            out.append(bs * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(bs, '\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back('"');
    return out;
}
#else
void close_if_valid(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}
#endif

std::vector<std::string> split_ws(std::string_view line) {
    std::vector<std::string> out;
    std::istringstream iss{std::string(line)};
    for (std::string tok; iss >> tok;) out.push_back(std::move(tok));
    return out;
}

bool path_safe_for_vision_ipc(const std::filesystem::path& p) {
    const std::string s = p.string();
    return !s.empty() && s.find(' ') == std::string::npos && s.find('=') == std::string::npos &&
           s.find('\t') == std::string::npos && s.find('\n') == std::string::npos;
}

std::filesystem::path make_safe_vision_temp_dir(const EngineLaunchOptions& opts, std::string* error) {
    std::vector<std::filesystem::path> bases;
    std::error_code ec;
    auto sys_tmp = std::filesystem::temp_directory_path(ec);
    if (!ec && !sys_tmp.empty()) bases.push_back(sys_tmp);
    if (!opts.conversation_cache_dir.empty()) bases.emplace_back(opts.conversation_cache_dir);
    if (!opts.model_path.empty()) {
        auto parent = std::filesystem::path(opts.model_path).parent_path();
        if (!parent.empty()) bases.push_back(parent);
    }
#ifdef _WIN32
    bases.emplace_back("C:\\ProgramData\\qwen4_tmp");
    bases.emplace_back("C:\\qwen4_tmp");
#else
    bases.emplace_back("/tmp");
#endif
    const std::string leaf = "qwen4_vis_" + random_hex(8);
    for (const auto& base : bases) {
        std::filesystem::path candidate = base / leaf;
        if (!path_safe_for_vision_ipc(candidate)) continue;
        std::filesystem::create_directories(candidate, ec);
        if (!ec) return candidate;
        ec.clear();
    }
    if (error) *error = "Unable to create a space-free temporary directory for vision encoding";
    return {};
}

bool write_binary_file(const std::filesystem::path& path, const std::vector<uint8_t>& bytes, std::string* error) {
    std::ofstream fh(path, std::ios::binary | std::ios::trunc);
    if (!fh.is_open()) {
        if (error) *error = "Failed to open temp file for writing: " + path.string();
        return false;
    }
    fh.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!fh.good()) {
        if (error) *error = "Failed writing temp media bytes: " + path.string();
        return false;
    }
    return true;
}

bool read_binary_file(const std::filesystem::path& path, std::vector<uint8_t>& out, size_t max_bytes) {
    std::error_code ec;
    auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz == 0 || sz > max_bytes) return false;
    std::ifstream fh(path, std::ios::binary);
    if (!fh.is_open()) return false;
    out.resize(static_cast<size_t>(sz));
    fh.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz));
    return fh.gcount() == static_cast<std::streamsize>(sz);
}

std::string video_extension(std::string_view media_type) {
    if (media_type.find("webm") != std::string_view::npos) return ".webm";
    if (media_type.find("matroska") != std::string_view::npos || media_type.find("mkv") != std::string_view::npos) {
        return ".mkv";
    }
    if (media_type.find("quicktime") != std::string_view::npos || media_type.find("mov") != std::string_view::npos) {
        return ".mov";
    }
    return ".mp4";
}

std::string media_cache_key(const MediaAttachment& att) {
    char hdr[96];
    std::snprintf(hdr, sizeof(hdr), "%d|%.4f|%d|%d|",
                  att.kind == MediaKind::Video ? 1 : 0, att.fps, att.max_frames, att.max_tokens);
    std::string payload(hdr);
    payload.append(reinterpret_cast<const char*>(att.bytes.data()), att.bytes.size());
    return sha256_hex(payload);
}

bool parse_csv_doubles(std::string_view csv, std::vector<double>& out) {
    out.clear();
    size_t pos = 0;
    while (pos <= csv.size()) {
        size_t comma = csv.find(',', pos);
        std::string part(comma == std::string_view::npos ? csv.substr(pos) : csv.substr(pos, comma - pos));
        if (part.empty()) return false;
        char* endp = nullptr;
        double v = std::strtod(part.c_str(), &endp);
        if (endp == part.c_str() || *endp != '\0') return false;
        out.push_back(v);
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return !out.empty();
}

bool concat_binary_files(const std::vector<std::filesystem::path>& inputs,
                         const std::filesystem::path& output,
                         std::string* error) {
    std::ofstream out(output, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        if (error) *error = "Failed to open combined embedding file: " + output.string();
        return false;
    }
    char buf[65536];
    for (const auto& in_path : inputs) {
        std::ifstream in(in_path, std::ios::binary);
        if (!in.is_open()) {
            if (error) *error = "Failed to open image embedding file: " + in_path.string();
            return false;
        }
        while (in.good()) {
            in.read(buf, sizeof(buf));
            std::streamsize got = in.gcount();
            if (got > 0) out.write(buf, got);
        }
        if (!out.good()) {
            if (error) *error = "Failed writing combined embedding file";
            return false;
        }
    }
    return true;
}

struct TempDirGuard {
    std::filesystem::path dir;
    ~TempDirGuard() {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
};

}  // namespace

BasaltEngine::BasaltEngine(EngineLaunchOptions options, HardwarePreset preset)
    : options_(std::move(options)), preset_(std::move(preset)) {}

BasaltEngine::~BasaltEngine() {
    stop();
}

void BasaltEngine::reconfigure(EngineLaunchOptions options, HardwarePreset preset) {
    stop();
    clear_media_cache();
    std::lock_guard<std::mutex> lk(state_mu_);
    options_ = std::move(options);
    preset_ = std::move(preset);
    start_error_.clear();
}

EngineLaunchOptions BasaltEngine::options() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return options_;
}

std::string BasaltEngine::last_error() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return start_error_;
}

std::string BasaltEngine::model_alias() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return options_.model_alias;
}

HardwarePreset BasaltEngine::preset() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return preset_;
}

bool BasaltEngine::start(std::string* error) {
    EngineLaunchOptions opts_snap;
    clear_media_cache();
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        opts_snap = options_;
        supports_text_prompt_ = false;
        pack_has_vision_ = false;
        local_tokenizer_ready_ = false;
        vision_start_id_ = -1;
        image_pad_id_ = -1;
        video_pad_id_ = -1;
        vision_end_id_ = -1;
        engine_commit_.clear();
        eos_ids_.clear();
        max_context_ = 0;
        start_error_.clear();
    }

    try {
        PackInspection pack = inspect_basalt_pack(opts_snap.model_path);
        bool tok_ok = false;
        int32_t vis_start = -1;
        int32_t img_pad = -1;
        int32_t vid_pad = -1;
        int32_t vis_end = -1;
        {
            std::lock_guard<std::mutex> tlk(tok_mu_);
            std::string derr;
            if (!decoder_.load_from_pack(pack, &derr)) {
                if (error) *error = "Failed to load tokenizer from pack: " + derr;
                return false;
            }
            vis_start = decoder_.find_token_id("<|vision_start|>");
            img_pad = decoder_.find_token_id("<|image_pad|>");
            vid_pad = decoder_.find_token_id("<|video_pad|>");
            vis_end = decoder_.find_token_id("<|vision_end|>");
            if (pack.sections.contains("tokenizer/vocab.json") &&
                pack.sections.contains("tokenizer/merges.txt") &&
                pack.sections.contains("tokenizer/token_type.json")) {
                std::string vj = read_pack_section(pack, "tokenizer/vocab.json");
                std::string mj = read_pack_section(pack, "tokenizer/merges.txt");
                std::string tj = read_pack_section(pack, "tokenizer/token_type.json");
                std::string terr;
                local_tokenizer_.set_pretokenize(basalt::program::tokenizer::pretok_qwen35);
                if (local_tokenizer_.load(vj, mj, tj, terr)) {
                    tok_ok = true;
                } else {
                    std::fprintf(stderr, "[qwen4-gateway] note: local BPE encoder skipped (%s)\n", terr.c_str());
                }
            }
        }
        std::lock_guard<std::mutex> lk(state_mu_);
        pack_has_vision_ = pack.has_vision;
        local_tokenizer_ready_ = tok_ok;
        vision_start_id_ = vis_start;
        image_pad_id_ = img_pad;
        video_pad_id_ = vid_pad;
        vision_end_id_ = vis_end;
    } catch (const std::exception& exc) {
        if (error) *error = exc.what();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(slot_pool_mu_);
        batch_slots_.clear();
        if (opts_snap.parallel_slots > 1) {
            for (int i = 0; i < opts_snap.parallel_slots; ++i) {
                auto s = std::make_shared<PendingSlot>();
                s->slot_id = i;
                batch_slots_.push_back(std::move(s));
            }
        }
    }

    if (!spawn_child(error)) {
        return false;
    }

    std::unique_lock<std::mutex> lk(state_mu_);
    bool ok = ready_cv_.wait_for(lk, std::chrono::seconds(900), [&] {
        return ready_ || !alive_ || stopping_;
    });
    if (!ok) {
        lk.unlock();
        stop();
        if (error) *error = "Timed out waiting for basalt --serve READY line";
        return false;
    }
    if (!ready_) {
        std::string reason = start_error_.empty() ? "basalt --serve exited before READY" : start_error_;
        lk.unlock();
        stop();
        if (error) *error = reason;
        return false;
    }
    return true;
}

bool BasaltEngine::spawn_child(std::string* error) {
    std::vector<std::string> cli_args;
    try {
        cli_args = build_basalt_serve_args(options_, preset_, true);
    } catch (const std::exception& exc) {
        if (error) *error = exc.what();
        return false;
    }

#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE in_read = nullptr, in_write = nullptr;
    HANDLE out_read = nullptr, out_write = nullptr;
    if (!CreatePipe(&in_read, &in_write, &sa, 0) || !CreatePipe(&out_read, &out_write, &sa, 0)) {
        if (in_read) CloseHandle(in_read);
        if (in_write) CloseHandle(in_write);
        if (out_read) CloseHandle(out_read);
        if (out_write) CloseHandle(out_write);
        if (error) *error = "CreatePipe() failed";
        return false;
    }
    SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);

    std::string cmdline = quote_win_arg(options_.basalt_bin);
    for (const auto& a : options_.worker_prefix_args) {
        cmdline.push_back(' ');
        cmdline.append(quote_win_arg(a));
    }
    for (const auto& a : cli_args) {
        cmdline.push_back(' ');
        cmdline.append(quote_win_arg(a));
    }

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_read;
    si.hStdOutput = out_write;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

    PROCESS_INFORMATION pi{};
    std::vector<char> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back('\0');
    BOOL ok = CreateProcessA(nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                             nullptr, nullptr, &si, &pi);
    CloseHandle(in_read);
    CloseHandle(out_write);
    if (!ok) {
        DWORD code = GetLastError();
        CloseHandle(in_write);
        CloseHandle(out_read);
        if (error) *error = "CreateProcessA(" + options_.basalt_bin + ") failed (Win32 error " + std::to_string(code) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        child_proc_ = pi.hProcess;
        stdin_handle_ = in_write;
        stdout_handle_ = out_read;
        stopping_ = false;
        ready_ = false;
        alive_ = true;
        start_error_.clear();
    }
#else
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0) {
        close_if_valid(in_pipe[0]);
        close_if_valid(in_pipe[1]);
        close_if_valid(out_pipe[0]);
        close_if_valid(out_pipe[1]);
        if (error) *error = std::string("pipe() failed: ") + std::strerror(errno);
        return false;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        close_if_valid(in_pipe[0]);
        close_if_valid(in_pipe[1]);
        close_if_valid(out_pipe[0]);
        close_if_valid(out_pipe[1]);
        if (error) *error = std::string("fork() failed: ") + std::strerror(errno);
        return false;
    }

    if (pid == 0) {
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);

        std::vector<char*> argv;
        argv.reserve(options_.worker_prefix_args.size() + cli_args.size() + 2);
        argv.push_back(const_cast<char*>(options_.basalt_bin.c_str()));
        for (auto& a : options_.worker_prefix_args) argv.push_back(const_cast<char*>(a.c_str()));
        for (auto& a : cli_args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);

        ::execvp(options_.basalt_bin.c_str(), argv.data());
        std::fprintf(stderr, "[qwen4-gateway] execvp(%s) failed: %s\n",
                     options_.basalt_bin.c_str(), std::strerror(errno));
        ::_exit(127);
    }

    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        child_pid_ = static_cast<int>(pid);
        stdin_fd_ = in_pipe[1];
        stdout_fd_ = out_pipe[0];
        stopping_ = false;
        ready_ = false;
        alive_ = true;
        start_error_.clear();
    }
#endif

    reader_thread_ = std::thread(&BasaltEngine::reader_loop, this);
    return true;
}

void BasaltEngine::stop() {
#ifdef _WIN32
    void* proc_to_wait = nullptr;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (stopping_ && child_proc_ == nullptr && !reader_thread_.joinable()) return;
        stopping_ = true;
        proc_to_wait = child_proc_;
    }

    if (stdin_handle_ != nullptr) {
        write_line("QUIT\n");
        std::lock_guard<std::mutex> wlk(write_mu_);
        close_handle_if_valid(stdin_handle_);
    }

    if (proc_to_wait != nullptr) {
        DWORD w = WaitForSingleObject(static_cast<HANDLE>(proc_to_wait), 2000);
        if (w == WAIT_TIMEOUT) {
            TerminateProcess(static_cast<HANDLE>(proc_to_wait), 1);
            WaitForSingleObject(static_cast<HANDLE>(proc_to_wait), 2000);
        }
    }

    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }

    {
        std::lock_guard<std::mutex> lk(state_mu_);
        close_handle_if_valid(stdout_handle_);
        close_handle_if_valid(child_proc_);
        alive_ = false;
        ready_ = false;
        ready_cv_.notify_all();
    }
    slot_pool_cv_.notify_all();
#else
    int pid_to_wait = -1;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (stopping_ && child_pid_ < 0 && !reader_thread_.joinable()) return;
        stopping_ = true;
        pid_to_wait = child_pid_;
    }

    if (stdin_fd_ >= 0) {
        write_line("QUIT\n");
        std::lock_guard<std::mutex> wlk(write_mu_);
        close_if_valid(stdin_fd_);
    }

    if (pid_to_wait > 0) {
        bool exited = false;
        for (int i = 0; i < 40; ++i) {
            int status = 0;
            pid_t r = ::waitpid(pid_to_wait, &status, WNOHANG);
            if (r == pid_to_wait || r < 0) {
                exited = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (!exited) {
            ::kill(pid_to_wait, SIGTERM);
            for (int i = 0; i < 20; ++i) {
                int status = 0;
                if (::waitpid(pid_to_wait, &status, WNOHANG) != 0) {
                    exited = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        if (!exited) {
            ::kill(pid_to_wait, SIGKILL);
            int status = 0;
            ::waitpid(pid_to_wait, &status, 0);
        }
    }

    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }

    {
        std::lock_guard<std::mutex> lk(state_mu_);
        close_if_valid(stdout_fd_);
        child_pid_ = -1;
        alive_ = false;
        ready_ = false;
        ready_cv_.notify_all();
    }
    slot_pool_cv_.notify_all();
#endif
}

bool BasaltEngine::write_all(const void* data, size_t len) {
    const char* p = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        DWORD written = 0;
        if (stdin_handle_ == nullptr ||
            !WriteFile(static_cast<HANDLE>(stdin_handle_), p + sent, static_cast<DWORD>(len - sent), &written, nullptr) ||
            written == 0) {
            return false;
        }
        sent += static_cast<size_t>(written);
#else
        ssize_t n = ::write(stdin_fd_, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
#endif
    }
    return true;
}

bool BasaltEngine::write_line(std::string_view line) {
    std::lock_guard<std::mutex> lk(write_mu_);
#ifdef _WIN32
    if (stdin_handle_ == nullptr) return false;
#else
    if (stdin_fd_ < 0) return false;
#endif
    return write_all(line.data(), line.size());
}

void BasaltEngine::fail_all_pending(const std::string& reason) {
    std::shared_ptr<PendingSlot> solo;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        solo = active_solo_;
        active_solo_.reset();
    }
    if (solo) {
        std::lock_guard<std::mutex> slk(solo->mu);
        solo->result.ok = false;
        solo->result.error = reason;
        solo->result.finish_reason = "error";
        solo->done = true;
        solo->cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> plk(slot_pool_mu_);
        for (auto& s : batch_slots_) {
            if (!s) continue;
            std::lock_guard<std::mutex> slk(s->mu);
            if (s->active && !s->done) {
                s->result.ok = false;
                s->result.error = reason;
                s->result.finish_reason = "error";
                s->done = true;
                s->cv.notify_all();
            }
        }
    }
    {
        std::lock_guard<std::mutex> rlk(prompt_rpc_mu_);
        if (prompt_rpc_waiting_) {
            prompt_rpc_error_ = reason;
            prompt_rpc_tokens_ = -1;
            prompt_rpc_ready_ = true;
            prompt_rpc_cv_.notify_all();
        }
    }
    {
        std::lock_guard<std::mutex> elk(enc_rpc_mu_);
        if (enc_rpc_waiting_) {
            enc_rpc_error_ = reason;
            enc_rpc_done_ = true;
            enc_rpc_cv_.notify_all();
        }
    }
}

void BasaltEngine::reader_loop() {
    std::string buf;
    char chunk[8192];
    for (;;) {
#ifdef _WIN32
        DWORD got = 0;
        if (stdout_handle_ == nullptr ||
            !ReadFile(static_cast<HANDLE>(stdout_handle_), chunk, static_cast<DWORD>(sizeof(chunk)), &got, nullptr) ||
            got == 0) {
            break;
        }
        buf.append(chunk, static_cast<size_t>(got));
#else
        ssize_t n = ::read(stdout_fd_, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        buf.append(chunk, static_cast<size_t>(n));
#endif
        for (;;) {
            size_t nl = buf.find('\n');
            if (nl == std::string::npos) break;
            std::string line = buf.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            buf.erase(0, nl + 1);
            handle_stdout_line(line);
        }
    }

    {
        std::lock_guard<std::mutex> lk(state_mu_);
        alive_ = false;
        ready_ = false;
        if (start_error_.empty()) start_error_ = "basalt engine stdout closed unexpectedly";
        ready_cv_.notify_all();
    }
    fail_all_pending("basalt engine process terminated");
}

void BasaltEngine::handle_stdout_line(const std::string& line) {
    if (line.empty()) return;

    if (line.rfind("INFO ", 0) == 0) {
        auto parts = split_ws(line);
        std::lock_guard<std::mutex> lk(state_mu_);
        for (size_t i = 1; i < parts.size(); ++i) {
            auto eq = parts[i].find('=');
            if (eq == std::string::npos) continue;
            std::string k = parts[i].substr(0, eq);
            std::string v = parts[i].substr(eq + 1);
            if (k == "text_prompt") {
                supports_text_prompt_ = (v == "1");
            } else if (k == "commit") {
                engine_commit_ = v;
            } else if (k == "eos_ids") {
                eos_ids_.clear();
                std::istringstream iss(v);
                std::string tok;
                while (std::getline(iss, tok, ',')) {
                    if (!tok.empty()) eos_ids_.push_back(std::strtoll(tok.c_str(), nullptr, 10));
                }
            }
        }
        return;
    }

    if (line.rfind("READY", 0) == 0) {
        auto parts = split_ws(line);
        std::lock_guard<std::mutex> lk(state_mu_);
        if (parts.size() >= 2) {
            max_context_ = std::strtoll(parts[1].c_str(), nullptr, 10);
        }
        ready_ = true;
        ready_cv_.notify_all();
        return;
    }

    if (line.rfind("ENC OK ", 0) == 0) {
        auto parts = split_ws(line);
        std::lock_guard<std::mutex> lk(enc_rpc_mu_);
        if (enc_rpc_waiting_ && !enc_rpc_done_) {
            EncodedMediaMeta meta;
            bool ok = false;
            if (enc_rpc_is_video_) {
                if (parts.size() >= 7) {
                    const int64_t groups = std::strtoll(parts[2].c_str(), nullptr, 10);
                    const int64_t nx = std::strtoll(parts[3].c_str(), nullptr, 10);
                    const int64_t ny = std::strtoll(parts[4].c_str(), nullptr, 10);
                    meta.is_video = true;
                    meta.groups = groups;
                    meta.tokens_per_group = nx * ny;
                    if (groups >= 1 && nx >= 1 && ny >= 1 && parse_csv_doubles(parts[6], meta.times) &&
                        meta.times.size() == static_cast<size_t>(groups)) {
                        ok = true;
                    }
                }
            } else if (parts.size() >= 3) {
                const int64_t n_toks = std::strtoll(parts[2].c_str(), nullptr, 10);
                if (n_toks >= 1) {
                    meta.is_video = false;
                    meta.groups = 1;
                    meta.tokens_per_group = n_toks;
                    ok = true;
                }
            }
            if (!ok) {
                enc_rpc_error_ = "Invalid ENC OK response: " + line;
                enc_rpc_done_ = true;
            } else {
                enc_rpc_metas_.push_back(std::move(meta));
                if (enc_rpc_metas_.size() >= enc_rpc_expected_) {
                    enc_rpc_done_ = true;
                }
            }
            if (enc_rpc_done_) enc_rpc_cv_.notify_all();
        }
        return;
    }

    if (line.rfind("ENC ERR", 0) == 0) {
        std::string msg = line.size() > 8 ? line.substr(8) : line;
        std::lock_guard<std::mutex> lk(enc_rpc_mu_);
        if (enc_rpc_waiting_ && !enc_rpc_done_) {
            enc_rpc_error_ = msg;
            enc_rpc_done_ = true;
            enc_rpc_cv_.notify_all();
        }
        return;
    }

    if (line.rfind("PROMPT ", 0) == 0) {
        auto parts = split_ws(line);
        std::lock_guard<std::mutex> lk(prompt_rpc_mu_);
        if (parts.size() >= 3 && parts[1] == "ERR") {
            prompt_rpc_error_ = line.substr(11);
            prompt_rpc_tokens_ = -1;
        } else if (parts.size() >= 3) {
            prompt_rpc_handle_ = std::strtoull(parts[1].c_str(), nullptr, 10);
            prompt_rpc_tokens_ = std::strtoll(parts[2].c_str(), nullptr, 10);
            prompt_rpc_error_.clear();
        }
        prompt_rpc_ready_ = true;
        prompt_rpc_cv_.notify_all();
        return;
    }

    if (line.rfind("PT ", 0) == 0) {
        auto parts = split_ws(line);
        if (parts.size() >= 2) {
            int64_t pt = std::strtoll(parts[1].c_str(), nullptr, 10);
            std::shared_ptr<PendingSlot> solo;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                solo = active_solo_;
            }
            if (solo) {
                std::lock_guard<std::mutex> slk(solo->mu);
                solo->prompt_tokens = pt;
                solo->has_prompt_count = true;
                solo->cv.notify_all();
            }
        }
        return;
    }

    if (line.rfind("T ", 0) == 0) {
        int32_t tid = static_cast<int32_t>(std::strtol(line.c_str() + 2, nullptr, 10));
        std::shared_ptr<PendingSlot> solo;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            solo = active_solo_;
        }
        if (solo) {
            std::lock_guard<std::mutex> slk(solo->mu);
            solo->tokens.push_back(tid);
            solo->cv.notify_all();
        }
        return;
    }

    if (line.rfind("DONE ", 0) == 0) {
        // DONE <generated> <prompt> <prompt_ms> <decode_ms> <finish> <draft_acc> <draft_off> <reused> ...
        auto parts = split_ws(line);
        std::shared_ptr<PendingSlot> solo;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            solo = active_solo_;
            if (solo && solo->slot_id < 0) {
                active_solo_.reset();
            }
        }
        if (solo) {
            std::lock_guard<std::mutex> slk(solo->mu);
            if (parts.size() >= 9) {
                solo->result.output_tokens = std::strtoll(parts[1].c_str(), nullptr, 10);
                solo->result.prompt_tokens = std::strtoll(parts[2].c_str(), nullptr, 10);
                solo->result.prompt_ms = std::strtod(parts[3].c_str(), nullptr);
                solo->result.decode_ms = std::strtod(parts[4].c_str(), nullptr);
                solo->result.finish_reason = parts[5];
                solo->result.draft_accepted = std::strtoll(parts[6].c_str(), nullptr, 10);
                solo->result.draft_offered = std::strtoll(parts[7].c_str(), nullptr, 10);
                solo->result.reused_tokens = std::strtoll(parts[8].c_str(), nullptr, 10);
                if (parts.size() >= 17) {
                    solo->result.windows = std::strtoll(parts[16].c_str(), nullptr, 10);
                }
            }
            if (!solo->has_prompt_count && solo->result.prompt_tokens > 0) {
                solo->prompt_tokens = solo->result.prompt_tokens;
                solo->has_prompt_count = true;
            }
            if (solo->slot_id < 0) {
                solo->result.ok = true;
                solo->done = true;
            }
            solo->cv.notify_all();
        }
        return;
    }

    if (line.rfind("BADM ", 0) == 0) {
        auto parts = split_ws(line);
        if (parts.size() >= 3) {
            int slot_idx = std::atoi(parts[1].c_str());
            int cont = std::atoi(parts[2].c_str());
            std::shared_ptr<PendingSlot> solo;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                solo = active_solo_;
                active_solo_.reset();
            }
            if (solo && solo->slot_id == slot_idx) {
                std::lock_guard<std::mutex> slk(solo->mu);
                if (cont == 0) {
                    solo->result.ok = true;
                    solo->done = true;
                }
                solo->cv.notify_all();
            }
        }
        return;
    }

    if (line.rfind("BT ", 0) == 0) {
        auto parts = split_ws(line);
        if (parts.size() >= 3) {
            int slot_idx = std::atoi(parts[1].c_str());
            int32_t tid = static_cast<int32_t>(std::strtol(parts[2].c_str(), nullptr, 10));
            std::shared_ptr<PendingSlot> s;
            {
                std::lock_guard<std::mutex> plk(slot_pool_mu_);
                if (slot_idx >= 0 && static_cast<size_t>(slot_idx) < batch_slots_.size()) {
                    s = batch_slots_[static_cast<size_t>(slot_idx)];
                }
            }
            if (s) {
                std::lock_guard<std::mutex> slk(s->mu);
                s->tokens.push_back(tid);
                s->cv.notify_all();
            }
        }
        return;
    }

    if (line.rfind("BDONE ", 0) == 0) {
        // BDONE <slot> <n> <finish> <ms> [<draft_acc> <draft_off> [<windows>]]
        auto parts = split_ws(line);
        if (parts.size() >= 5) {
            int slot_idx = std::atoi(parts[1].c_str());
            std::shared_ptr<PendingSlot> s;
            {
                std::lock_guard<std::mutex> plk(slot_pool_mu_);
                if (slot_idx >= 0 && static_cast<size_t>(slot_idx) < batch_slots_.size()) {
                    s = batch_slots_[static_cast<size_t>(slot_idx)];
                }
            }
            if (s) {
                std::lock_guard<std::mutex> slk(s->mu);
                s->result.output_tokens = std::strtoll(parts[2].c_str(), nullptr, 10);
                s->result.finish_reason = parts[3];
                s->result.decode_ms = std::strtod(parts[4].c_str(), nullptr);
                if (parts.size() >= 7) {
                    s->result.draft_accepted = std::strtoll(parts[5].c_str(), nullptr, 10);
                    s->result.draft_offered = std::strtoll(parts[6].c_str(), nullptr, 10);
                }
                if (parts.size() >= 8) {
                    s->result.windows = std::strtoll(parts[7].c_str(), nullptr, 10);
                }
                s->result.ok = true;
                s->done = true;
                s->cv.notify_all();
            }
        }
        return;
    }

    if (line.rfind("ERR", 0) == 0) {
        std::string msg = line.size() > 4 ? line.substr(4) : line;
        std::shared_ptr<PendingSlot> solo;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            if (!ready_) {
                start_error_ = msg;
                ready_cv_.notify_all();
            }
            solo = active_solo_;
            active_solo_.reset();
        }
        if (solo) {
            std::lock_guard<std::mutex> slk(solo->mu);
            solo->result.ok = false;
            solo->result.error = msg;
            solo->result.finish_reason = "error";
            solo->done = true;
            solo->cv.notify_all();
        }
        return;
    }
}

bool BasaltEngine::lookup_media_cache(const std::string& key,
                                      const std::filesystem::path& emb_path,
                                      EncodedMediaMeta& out_meta) {
    std::vector<uint8_t> bytes;
    {
        std::lock_guard<std::mutex> lk(media_cache_mu_);
        auto it = media_cache_.find(key);
        if (it == media_cache_.end()) return false;
        out_meta = it->second.meta;
        bytes = it->second.emb_bytes;
    }
    return write_binary_file(emb_path, bytes, nullptr);
}

void BasaltEngine::store_media_cache(const std::string& key,
                                     const std::filesystem::path& emb_path,
                                     const EncodedMediaMeta& meta) {
    constexpr size_t kMaxSingleCacheBytes = 160 * 1024 * 1024;
    constexpr size_t kMaxTotalCacheBytes = 256 * 1024 * 1024;
    std::vector<uint8_t> bytes;
    if (!read_binary_file(emb_path, bytes, kMaxSingleCacheBytes)) return;
    std::lock_guard<std::mutex> lk(media_cache_mu_);
    if (media_cache_.contains(key)) return;
    while (!media_cache_order_.empty() && media_cache_bytes_ + bytes.size() > kMaxTotalCacheBytes) {
        const std::string& oldest = media_cache_order_.front();
        auto it = media_cache_.find(oldest);
        if (it != media_cache_.end()) {
            media_cache_bytes_ -= it->second.emb_bytes.size();
            media_cache_.erase(it);
        }
        media_cache_order_.pop_front();
    }
    media_cache_bytes_ += bytes.size();
    media_cache_.emplace(key, MediaCacheEntry{meta, std::move(bytes)});
    media_cache_order_.push_back(key);
}

void BasaltEngine::clear_media_cache() {
    std::lock_guard<std::mutex> lk(media_cache_mu_);
    media_cache_.clear();
    media_cache_order_.clear();
    media_cache_bytes_ = 0;
}

bool BasaltEngine::encode_images_rpc(const std::vector<std::filesystem::path>& img_paths,
                                     const std::vector<std::filesystem::path>& emb_paths,
                                     std::vector<EncodedMediaMeta>& out_metas,
                                     std::string* error) {
    if (img_paths.empty() || img_paths.size() != emb_paths.size()) {
        if (error) *error = "Invalid image/embedding path list for ENC";
        return false;
    }

    std::ostringstream cmd;
    cmd << "ENC";
    for (size_t i = 0; i < img_paths.size(); ++i) {
        cmd << ' ' << img_paths[i].string() << ' ' << emb_paths[i].string();
    }
    cmd << '\n';
    const std::string wire = cmd.str();

    std::unique_lock<std::mutex> elk(enc_rpc_mu_);
    enc_rpc_cv_.wait(elk, [&] { return !enc_rpc_waiting_; });
    enc_rpc_waiting_ = true;
    enc_rpc_is_video_ = false;
    enc_rpc_expected_ = img_paths.size();
    enc_rpc_done_ = false;
    enc_rpc_metas_.clear();
    enc_rpc_error_.clear();

    if (!write_line(wire)) {
        enc_rpc_waiting_ = false;
        enc_rpc_cv_.notify_one();
        if (error) *error = "Failed writing ENC command to basalt engine pipe";
        return false;
    }

    bool woke = enc_rpc_cv_.wait_for(elk, std::chrono::seconds(180), [&] { return enc_rpc_done_; });
    std::string err = enc_rpc_error_;
    out_metas = std::move(enc_rpc_metas_);
    enc_rpc_waiting_ = false;
    enc_rpc_cv_.notify_one();
    elk.unlock();

    if (!woke) {
        if (error) *error = "Timed out waiting for basalt vision encoder (ENC)";
        return false;
    }
    if (!err.empty() || out_metas.size() != img_paths.size()) {
        if (error) *error = err.empty() ? "Vision encoder returned incomplete token counts" : err;
        return false;
    }
    return true;
}

bool BasaltEngine::encode_video_rpc(const std::filesystem::path& video_path,
                                    const std::filesystem::path& emb_path,
                                    const MediaAttachment& spec,
                                    EncodedMediaMeta& out_meta,
                                    std::string* error) {
    const VideoPolicy vp = options().video_policy;
    std::ostringstream cmd;
    cmd << "ENCV " << video_path.string() << ' ' << emb_path.string();
    if (spec.fps > 0.0) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.4f", spec.fps);
        cmd << " fps=" << buf;
    }
    if (spec.max_frames > 0) cmd << " max_frames=" << spec.max_frames;
    if (spec.max_tokens > 0) cmd << " max_tokens=" << spec.max_tokens;
    if (vp.max_width > 0) cmd << " max_width=" << vp.max_width;
    if (vp.max_height > 0) cmd << " max_height=" << vp.max_height;
    if (vp.max_source_fps > 0.0) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.2f", vp.max_source_fps);
        cmd << " max_source_fps=" << buf;
    }
    if (vp.max_duration_seconds > 0.0) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.2f", vp.max_duration_seconds);
        cmd << " max_seconds=" << buf;
    }
    cmd << '\n';
    const std::string wire = cmd.str();

    std::unique_lock<std::mutex> elk(enc_rpc_mu_);
    enc_rpc_cv_.wait(elk, [&] { return !enc_rpc_waiting_; });
    enc_rpc_waiting_ = true;
    enc_rpc_is_video_ = true;
    enc_rpc_expected_ = 1;
    enc_rpc_done_ = false;
    enc_rpc_metas_.clear();
    enc_rpc_error_.clear();

    if (!write_line(wire)) {
        enc_rpc_waiting_ = false;
        enc_rpc_cv_.notify_one();
        if (error) *error = "Failed writing ENCV command to basalt engine pipe";
        return false;
    }

    bool woke = enc_rpc_cv_.wait_for(elk, std::chrono::seconds(300), [&] { return enc_rpc_done_; });
    std::string err = enc_rpc_error_;
    std::vector<EncodedMediaMeta> metas = std::move(enc_rpc_metas_);
    enc_rpc_waiting_ = false;
    enc_rpc_cv_.notify_one();
    elk.unlock();

    if (!woke) {
        if (error) *error = "Timed out waiting for basalt video encoder (ENCV)";
        return false;
    }
    if (!err.empty() || metas.size() != 1) {
        if (error) *error = err.empty() ? "Video encoder returned incomplete metadata" : err;
        return false;
    }
    out_meta = std::move(metas[0]);
    return true;
}

GenerationResult BasaltEngine::generate(
    const GenerationRequest& req,
    const std::function<bool(std::string_view)>& on_token_text,
    const std::function<void(int64_t prompt_tokens)>& on_prompt_counted,
    const std::function<void()>& on_heartbeat) {
    GenerationResult err_res;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (!ready_ || !alive_) {
            err_res.error = "Basalt engine is not ready";
            return err_res;
        }
    }

    ++total_requests_;
    ++inflight_requests_;
    struct InflightGuard {
        std::atomic<int64_t>& counter;
        ~InflightGuard() { --counter; }
    } ig{inflight_requests_};

    std::shared_ptr<PendingSlot> slot;
    std::unique_lock<std::mutex> solo_lock;

    const bool use_batch = options().parallel_slots > 1;
    if (use_batch) {
        std::unique_lock<std::mutex> plk(slot_pool_mu_);
        slot_pool_cv_.wait(plk, [&] {
            {
                std::lock_guard<std::mutex> slk(state_mu_);
                if (!alive_ || stopping_) return true;
            }
            for (const auto& s : batch_slots_) {
                if (!s->active) return true;
            }
            return false;
        });
        {
            std::lock_guard<std::mutex> slk(state_mu_);
            if (!alive_ || stopping_) {
                err_res.error = "Basalt engine stopped while waiting for batch slot";
                return err_res;
            }
        }
        for (const auto& s : batch_slots_) {
            if (!s->active) {
                s->active = true;
                s->done = false;
                s->cancelled.store(false);
                s->tokens.clear();
                s->has_prompt_count = false;
                s->prompt_tokens = 0;
                s->result = GenerationResult{};
                slot = s;
                break;
            }
        }
        if (!slot) {
            err_res.error = "No batch slot available";
            return err_res;
        }
    } else {
        solo_lock = std::unique_lock<std::mutex>(solo_mu_);
        slot = std::make_shared<PendingSlot>();
        slot->slot_id = -1;
        slot->active = true;
    }

    auto release_batch_slot = [&] {
        if (use_batch && slot) {
            std::lock_guard<std::mutex> plk(slot_pool_mu_);
            slot->active = false;
            slot_pool_cv_.notify_one();
        }
    };

    bool use_text_ipc = false;
    bool has_vision_pack = false;
    bool local_tok_ready = false;
    int32_t vis_start_id = -1;
    int32_t img_pad_id = -1;
    int32_t vid_pad_id = -1;
    int32_t vis_end_id = -1;
    int64_t ctx_limit = 0;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        use_text_ipc = supports_text_prompt_;
        has_vision_pack = pack_has_vision_;
        local_tok_ready = local_tokenizer_ready_;
        vis_start_id = vision_start_id_;
        img_pad_id = image_pad_id_;
        vid_pad_id = video_pad_id_;
        vis_end_id = vision_end_id_;
        ctx_limit = max_context_;
    }

    TempDirGuard vis_tmp_guard;
    std::string wire_cmd;
    std::string wire_payload;
    int64_t local_prompt_tokens = -1;

    if (!req.media.empty()) {
        if (!has_vision_pack || img_pad_id < 0) {
            release_batch_slot();
            err_res.error = "Model pack does not support vision (missing vision/mmproj or <|image_pad|> token)";
            return err_res;
        }
        if (!local_tok_ready) {
            release_batch_slot();
            err_res.error = "Multimodal requests require pack tokenizer/merges.txt for local BPE tokenization";
            return err_res;
        }
        if (req.media_sentinel_prefix.empty()) {
            release_batch_slot();
            err_res.error = "Multimodal request is missing media sentinel prefix";
            return err_res;
        }

        std::vector<std::string_view> text_chunks;
        std::vector<size_t> media_order;
        size_t pos = 0;
        while (pos <= req.prompt.size()) {
            size_t hit = req.prompt.find(req.media_sentinel_prefix, pos);
            if (hit == std::string::npos) {
                text_chunks.emplace_back(std::string_view(req.prompt).substr(pos));
                break;
            }
            text_chunks.emplace_back(std::string_view(req.prompt).substr(pos, hit - pos));
            size_t idx_start = hit + req.media_sentinel_prefix.size();
            size_t idx_end = req.prompt.find('\x1e', idx_start);
            if (idx_end == std::string::npos) {
                release_batch_slot();
                err_res.error = "Malformed media placeholder in rendered prompt";
                return err_res;
            }
            size_t media_idx = std::strtoull(req.prompt.substr(idx_start, idx_end - idx_start).c_str(), nullptr, 10);
            if (media_idx >= req.media.size()) {
                release_batch_slot();
                err_res.error = "Media placeholder index out of range";
                return err_res;
            }
            media_order.push_back(media_idx);
            pos = idx_end + 1;
        }
        if (media_order.empty()) {
            release_batch_slot();
            err_res.error = "No media placeholders found for attached media";
            return err_res;
        }

        for (size_t idx : media_order) {
            if (req.media[idx].kind == MediaKind::Video && vid_pad_id < 0) {
                release_batch_slot();
                err_res.error = "Model pack does not support video (missing <|video_pad|> token)";
                return err_res;
            }
        }

        std::string tmp_err;
        vis_tmp_guard.dir = make_safe_vision_temp_dir(options(), &tmp_err);
        if (vis_tmp_guard.dir.empty()) {
            release_batch_slot();
            err_res.error = tmp_err;
            return err_res;
        }

        std::vector<std::filesystem::path> emb_paths(media_order.size());
        std::vector<EncodedMediaMeta> media_metas(media_order.size());
        std::vector<std::string> cache_keys(media_order.size());

        std::vector<size_t> uncached_img_slots;
        std::vector<std::filesystem::path> uncached_img_paths;
        std::vector<std::filesystem::path> uncached_img_embs;
        std::vector<size_t> uncached_vid_slots;

        for (size_t k = 0; k < media_order.size(); ++k) {
            const auto& att = req.media[media_order[k]];
            emb_paths[k] = vis_tmp_guard.dir / ("emb_" + std::to_string(k) + ".bin");
            cache_keys[k] = media_cache_key(att);
            if (lookup_media_cache(cache_keys[k], emb_paths[k], media_metas[k])) {
                continue;
            }
            if (att.kind == MediaKind::Image) {
                auto ip = vis_tmp_guard.dir / ("img_" + std::to_string(k) + ".bin");
                if (!write_binary_file(ip, att.bytes, &tmp_err)) {
                    release_batch_slot();
                    err_res.error = tmp_err;
                    return err_res;
                }
                uncached_img_slots.push_back(k);
                uncached_img_paths.push_back(std::move(ip));
                uncached_img_embs.push_back(emb_paths[k]);
            } else {
                uncached_vid_slots.push_back(k);
            }
        }

        if (!uncached_img_slots.empty()) {
            std::vector<EncodedMediaMeta> img_metas;
            std::string enc_err;
            const bool enc_ok = encode_images_rpc(uncached_img_paths, uncached_img_embs, img_metas, &enc_err);
            for (const auto& ip : uncached_img_paths) {
                std::error_code ec;
                std::filesystem::remove(ip, ec);
            }
            if (!enc_ok) {
                release_batch_slot();
                err_res.error = "Vision encoding failed: " + enc_err;
                return err_res;
            }
            for (size_t j = 0; j < uncached_img_slots.size(); ++j) {
                const size_t k = uncached_img_slots[j];
                media_metas[k] = std::move(img_metas[j]);
                store_media_cache(cache_keys[k], emb_paths[k], media_metas[k]);
            }
        }

        for (size_t k : uncached_vid_slots) {
            const auto& att = req.media[media_order[k]];
            auto vp = vis_tmp_guard.dir / ("vid_" + std::to_string(k) + video_extension(att.media_type));
            if (!write_binary_file(vp, att.bytes, &tmp_err)) {
                release_batch_slot();
                err_res.error = tmp_err;
                return err_res;
            }
            std::string enc_err;
            const bool enc_ok = encode_video_rpc(vp, emb_paths[k], att, media_metas[k], &enc_err);
            std::error_code ec;
            std::filesystem::remove(vp, ec);
            if (!enc_ok) {
                release_batch_slot();
                err_res.error = "Video encoding failed: " + enc_err;
                return err_res;
            }
            store_media_cache(cache_keys[k], emb_paths[k], media_metas[k]);
        }

        std::filesystem::path combined_emb = emb_paths[0];
        if (emb_paths.size() > 1) {
            combined_emb = vis_tmp_guard.dir / "combined.emb";
            if (!concat_binary_files(emb_paths, combined_emb, &tmp_err)) {
                release_batch_slot();
                err_res.error = tmp_err;
                return err_res;
            }
            for (const auto& ep : emb_paths) {
                std::error_code ec;
                std::filesystem::remove(ep, ec);
            }
        }

        std::vector<int32_t> tids;
        std::string terr;
        {
            std::lock_guard<std::mutex> tlk(tok_mu_);
            for (size_t c = 0; c < text_chunks.size(); ++c) {
                if (!text_chunks[c].empty()) {
                    std::vector<int32_t> part;
                    if (!local_tokenizer_.encode(text_chunks[c], true, {}, part, terr)) {
                        release_batch_slot();
                        err_res.error = "Local BPE tokenization failed: " + terr;
                        return err_res;
                    }
                    tids.insert(tids.end(), part.begin(), part.end());
                }
                if (c < media_metas.size()) {
                    const auto& meta = media_metas[c];
                    if (!meta.is_video) {
                        if (vis_start_id >= 0) tids.push_back(vis_start_id);
                        tids.insert(tids.end(), static_cast<size_t>(meta.tokens_per_group), img_pad_id);
                        if (vis_end_id >= 0) tids.push_back(vis_end_id);
                    } else {
                        for (int64_t g = 0; g < meta.groups; ++g) {
                            char tbuf[32];
                            const double tsec =
                                static_cast<size_t>(g) < meta.times.size() ? meta.times[static_cast<size_t>(g)] : 0.0;
                            std::snprintf(tbuf, sizeof(tbuf), "<%.1f seconds>", tsec);
                            std::vector<int32_t> ts_ids;
                            if (!local_tokenizer_.encode(tbuf, false, {}, ts_ids, terr)) {
                                release_batch_slot();
                                err_res.error = "Local BPE timestamp tokenization failed: " + terr;
                                return err_res;
                            }
                            tids.insert(tids.end(), ts_ids.begin(), ts_ids.end());
                            if (vis_start_id >= 0) tids.push_back(vis_start_id);
                            tids.insert(tids.end(), static_cast<size_t>(meta.tokens_per_group), vid_pad_id);
                            if (vis_end_id >= 0) tids.push_back(vis_end_id);
                        }
                    }
                }
            }
        }
        if (tids.empty()) {
            release_batch_slot();
            err_res.error = "Multimodal prompt tokenized to zero tokens";
            return err_res;
        }

        local_prompt_tokens = static_cast<int64_t>(tids.size());
        int64_t effective_max_new = req.max_new_tokens;
        if (ctx_limit > 0) {
            const int64_t room = ctx_limit - 8 - local_prompt_tokens;
            if (room < 1) {
                release_batch_slot();
                err_res.error = "Prompt (" + std::to_string(local_prompt_tokens) +
                                " tokens including media) exceeds context (" + std::to_string(ctx_limit) + ")";
                return err_res;
            }
            if (req.clip_max_new) {
                effective_max_new = std::min<int64_t>(effective_max_new, room);
            }
        }

        std::ostringstream hdr;
        if (use_batch) {
            hdr << "BGENI " << slot->slot_id << " " << effective_max_new;
        } else {
            hdr << "GENI " << effective_max_new;
        }
        char num[64];
        if (req.temperature > 0.0) {
            std::snprintf(num, sizeof(num), "%.4f", req.temperature);
            hdr << " temperature=" << num;
        }
        if (req.top_p > 0.0 && req.top_p < 1.0) {
            std::snprintf(num, sizeof(num), "%.4f", req.top_p);
            hdr << " top_p=" << num;
        }
        if (req.top_k > 0) hdr << " top_k=" << req.top_k;
        if (req.seed.has_value()) hdr << " seed=" << *req.seed;
        hdr << " " << combined_emb.string() << " ";
        for (size_t i = 0; i < tids.size(); ++i) {
            if (i > 0) hdr << ',';
            hdr << tids[i];
        }
        hdr << "\n";
        wire_cmd = hdr.str();
        if (on_prompt_counted) {
            on_prompt_counted(local_prompt_tokens);
        }
    } else if (use_text_ipc) {
        std::ostringstream hdr;
        if (use_batch) {
            hdr << "BGENT " << slot->slot_id << " " << req.max_new_tokens;
        } else {
            hdr << "GENT " << req.max_new_tokens;
        }
        char num[64];
        if (req.temperature > 0.0) {
            std::snprintf(num, sizeof(num), "%.4f", req.temperature);
            hdr << " temperature=" << num;
        }
        if (req.top_p > 0.0 && req.top_p < 1.0) {
            std::snprintf(num, sizeof(num), "%.4f", req.top_p);
            hdr << " top_p=" << num;
        }
        if (req.top_k > 0) hdr << " top_k=" << req.top_k;
        if (req.seed.has_value()) hdr << " seed=" << *req.seed;
        if (req.clip_max_new) hdr << " clip=1";
        hdr << " " << req.prompt.size() << "\n";
        wire_cmd = hdr.str();
        wire_payload = req.prompt;
    } else {
        std::vector<int32_t> tids;
        std::string terr;
        {
            std::lock_guard<std::mutex> tlk(tok_mu_);
            if (!local_tokenizer_.loaded()) {
                release_batch_slot();
                err_res.error = "Engine lacks text_prompt=1 and pack has no merges.txt for local BPE encoding";
                return err_res;
            }
            if (!local_tokenizer_.encode(req.prompt, true, {}, tids, terr) || tids.empty()) {
                release_batch_slot();
                err_res.error = "Local BPE tokenization failed: " + terr;
                return err_res;
            }
        }
        local_prompt_tokens = static_cast<int64_t>(tids.size());
        int64_t effective_max_new = req.max_new_tokens;
        if (req.clip_max_new && max_context_ > 0 && local_prompt_tokens < max_context_) {
            effective_max_new = std::min<int64_t>(effective_max_new, max_context_ - local_prompt_tokens);
        }
        std::ostringstream hdr;
        if (use_batch) {
            hdr << "BGEN " << slot->slot_id << " " << effective_max_new;
        } else {
            hdr << "GEN " << effective_max_new;
        }
        char num[64];
        if (req.temperature > 0.0) {
            std::snprintf(num, sizeof(num), "%.4f", req.temperature);
            hdr << " temperature=" << num;
        }
        if (req.top_p > 0.0 && req.top_p < 1.0) {
            std::snprintf(num, sizeof(num), "%.4f", req.top_p);
            hdr << " top_p=" << num;
        }
        if (req.top_k > 0) hdr << " top_k=" << req.top_k;
        if (req.seed.has_value()) hdr << " seed=" << *req.seed;
        hdr << " ";
        for (size_t i = 0; i < tids.size(); ++i) {
            if (i > 0) hdr << ',';
            hdr << tids[i];
        }
        hdr << "\n";
        wire_cmd = hdr.str();
        if (on_prompt_counted) {
            on_prompt_counted(local_prompt_tokens);
        }
    }

    {
        std::unique_lock<std::mutex> admit_lk;
        if (use_batch) admit_lk = std::unique_lock<std::mutex>(solo_mu_);
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            active_solo_ = slot;
        }
        {
            std::lock_guard<std::mutex> wlk(write_mu_);
#ifdef _WIN32
            const bool pipe_closed = (stdin_handle_ == nullptr);
#else
            const bool pipe_closed = (stdin_fd_ < 0);
#endif
            if (pipe_closed || !write_all(wire_cmd.data(), wire_cmd.size()) ||
                (!wire_payload.empty() && !write_all(wire_payload.data(), wire_payload.size()))) {
                {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    if (active_solo_ == slot) active_solo_.reset();
                }
                release_batch_slot();
                err_res.error = "Failed writing prompt to basalt engine pipe";
                return err_res;
            }
        }
        if (use_batch) {
            // Wait until admission completes (`active_solo_` cleared by BADM or ERR)
            std::unique_lock<std::mutex> slk(slot->mu);
            slot->cv.wait(slk, [&] {
                std::lock_guard<std::mutex> lk(state_mu_);
                return active_solo_ != slot || slot->done;
            });
        }
    }

    TokenDecoder::StreamDecoder utf8_dec{&decoder_, {}};
    bool prompt_notified = false;
    bool stop_sent = false;
    size_t consumed_idx = 0;

    for (;;) {
        std::vector<int32_t> batch;
        bool is_done = false;
        int64_t pt_val = -1;
        {
            std::unique_lock<std::mutex> slk(slot->mu);
            bool woke = slot->cv.wait_for(slk, std::chrono::seconds(5), [&] {
                return consumed_idx < slot->tokens.size() ||
                       (!prompt_notified && slot->has_prompt_count) ||
                       slot->done;
            });
            if (!woke && on_heartbeat) {
                slk.unlock();
                on_heartbeat();
                continue;
            }
            if (!prompt_notified && slot->has_prompt_count) {
                pt_val = slot->prompt_tokens;
                prompt_notified = true;
            }
            if (consumed_idx < slot->tokens.size()) {
                batch.assign(slot->tokens.begin() + static_cast<std::ptrdiff_t>(consumed_idx), slot->tokens.end());
                consumed_idx = slot->tokens.size();
            }
            is_done = slot->done;
        }

        if (pt_val >= 0 && on_prompt_counted) {
            on_prompt_counted(pt_val);
        }

        for (int32_t tid : batch) {
            std::string piece = utf8_dec.push_token(tid);
            if (!piece.empty() && on_token_text && !stop_sent) {
                if (!on_token_text(piece)) {
                    stop_sent = true;
                    slot->cancelled.store(true);
                    if (use_batch) {
                        write_line("BSTOP " + std::to_string(slot->slot_id) + "\n");
                    } else {
                        write_line("STOP\n");
                    }
                }
            }
        }

        if (is_done) break;
    }

    std::string tail = utf8_dec.flush();
    if (!tail.empty() && on_token_text && !stop_sent) {
        on_token_text(tail);
    }

    GenerationResult final_res;
    {
        std::lock_guard<std::mutex> slk(slot->mu);
        final_res = slot->result;
    }
    release_batch_slot();

    if (final_res.ok) {
        total_prompt_tokens_ += final_res.prompt_tokens;
        total_reused_tokens_ += final_res.reused_tokens;
        total_output_tokens_ += final_res.output_tokens;
        int64_t fresh = std::max<int64_t>(0, final_res.prompt_tokens - final_res.reused_tokens);
        std::lock_guard<std::mutex> lk(state_mu_);
        if (final_res.prompt_ms > 0.0 && fresh > 0) {
            last_prefill_tps_ = 1000.0 * static_cast<double>(fresh) / final_res.prompt_ms;
        }
        if (final_res.decode_ms > 0.0 && final_res.output_tokens > 0) {
            last_decode_tps_ = 1000.0 * static_cast<double>(final_res.output_tokens) / final_res.decode_ms;
        }
    }
    return final_res;
}

int64_t BasaltEngine::count_tokens(std::string_view prompt, std::string* error) {
    bool can_rpc = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        can_rpc = ready_ && alive_ && supports_text_prompt_;
    }
    if (!can_rpc) {
        std::lock_guard<std::mutex> tlk(tok_mu_);
        if (local_tokenizer_.loaded()) {
            std::vector<int32_t> tids;
            std::string terr;
            if (local_tokenizer_.encode(prompt, true, {}, tids, terr)) {
                return static_cast<int64_t>(tids.size());
            }
        }
        return std::max<int64_t>(1, static_cast<int64_t>(prompt.size() / 4));
    }

    std::unique_lock<std::mutex> rlk(prompt_rpc_mu_);
    prompt_rpc_cv_.wait(rlk, [&] { return !prompt_rpc_waiting_; });
    prompt_rpc_waiting_ = true;
    prompt_rpc_ready_ = false;
    prompt_rpc_handle_ = 0;
    prompt_rpc_tokens_ = -1;
    prompt_rpc_error_.clear();

    std::string header = "PROMPT " + std::to_string(prompt.size()) + "\n";
    {
        std::lock_guard<std::mutex> wlk(write_mu_);
#ifdef _WIN32
        const bool pipe_closed = (stdin_handle_ == nullptr);
#else
        const bool pipe_closed = (stdin_fd_ < 0);
#endif
        if (pipe_closed || !write_all(header.data(), header.size()) ||
            !write_all(prompt.data(), prompt.size())) {
            prompt_rpc_waiting_ = false;
            prompt_rpc_cv_.notify_one();
            if (error) *error = "Failed writing PROMPT command";
            return std::max<int64_t>(1, static_cast<int64_t>(prompt.size() / 4));
        }
    }

    bool woke = prompt_rpc_cv_.wait_for(rlk, std::chrono::seconds(30), [&] { return prompt_rpc_ready_; });
    uint64_t handle = prompt_rpc_handle_;
    int64_t count = prompt_rpc_tokens_;
    std::string err = prompt_rpc_error_;
    prompt_rpc_waiting_ = false;
    prompt_rpc_cv_.notify_one();
    rlk.unlock();

    if (woke && handle > 0) {
        write_line("PFREE " + std::to_string(handle) + "\n");
    }
    if (!woke || count < 0) {
        if (error && !err.empty()) *error = err;
        return std::max<int64_t>(1, static_cast<int64_t>(prompt.size() / 4));
    }
    return count;
}

EngineStats BasaltEngine::stats() const {
    EngineStats s;
    std::lock_guard<std::mutex> lk(state_mu_);
    s.alive = alive_;
    s.ready = ready_;
    s.max_context = max_context_;
    s.total_requests = total_requests_.load();
    s.inflight_requests = inflight_requests_.load();
    s.total_prompt_tokens = total_prompt_tokens_.load();
    s.total_reused_tokens = total_reused_tokens_.load();
    s.total_output_tokens = total_output_tokens_.load();
    s.last_prefill_tps = last_prefill_tps_;
    s.last_decode_tps = last_decode_tps_;
    s.engine_commit = engine_commit_;
    s.parallel_slots = options_.parallel_slots;
    s.vision_enabled = pack_has_vision_ && image_pad_id_ >= 0 && local_tokenizer_ready_;
    s.video_enabled = pack_has_vision_ && video_pad_id_ >= 0 && local_tokenizer_ready_;
    return s;
}

}  // namespace qwen4
