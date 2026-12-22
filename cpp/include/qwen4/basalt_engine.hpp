#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "basalt/program/tokenizer.hpp"
#include "qwen4/basalt_pack.hpp"
#include "qwen4/json.hpp"
#include "qwen4/presets.hpp"
#include "qwen4/qwen4_protocol.hpp"

namespace qwen4 {

struct GenerationRequest {
    std::string prompt;
    std::vector<ImageAttachment> images;
    std::string image_sentinel_prefix;
    int64_t max_new_tokens = 1024;
    double temperature = 0.0;
    double top_p = 1.0;
    int top_k = 0;
    std::optional<uint64_t> seed;
    bool clip_max_new = true;
};

struct GenerationResult {
    bool ok = false;
    std::string error;
    std::string finish_reason = "stop";  // "stop", "length", "cancel", "error"
    int64_t prompt_tokens = 0;
    int64_t reused_tokens = 0;
    int64_t output_tokens = 0;
    double prompt_ms = 0.0;
    double decode_ms = 0.0;
    int64_t draft_accepted = 0;
    int64_t draft_offered = 0;
    int64_t windows = 0;
};

struct EngineStats {
    bool alive = false;
    bool ready = false;
    int64_t max_context = 0;
    int64_t total_requests = 0;
    int64_t inflight_requests = 0;
    int64_t total_prompt_tokens = 0;
    int64_t total_reused_tokens = 0;
    int64_t total_output_tokens = 0;
    double last_prefill_tps = 0.0;
    double last_decode_tps = 0.0;
    std::string engine_commit;
    int parallel_slots = 1;
    bool vision_enabled = false;
};

class BasaltEngine {
public:
    BasaltEngine(EngineLaunchOptions options, HardwarePreset preset);
    ~BasaltEngine();

    BasaltEngine(const BasaltEngine&) = delete;
    BasaltEngine& operator=(const BasaltEngine&) = delete;

    bool start(std::string* error = nullptr);
    void stop();
    void reconfigure(EngineLaunchOptions options, HardwarePreset preset);
    EngineLaunchOptions options() const;
    std::string last_error() const;

    // Runs a single text generation via GENT (solo mode) or BGENT (multi-slot batch mode).
    // `on_token_text` receives decoded UTF-8 chunks; returning false cancels the generation.
    // `on_prompt_counted` is called as soon as the engine reports exact prompt tokens (`PT`).
    GenerationResult generate(
        const GenerationRequest& req,
        const std::function<bool(std::string_view)>& on_token_text,
        const std::function<void(int64_t prompt_tokens)>& on_prompt_counted = nullptr,
        const std::function<void()>& on_heartbeat = nullptr);

    // Exact token count using `PROMPT <nbytes>` + `PFREE <handle>` (falls back to estimate if unsupported).
    int64_t count_tokens(std::string_view prompt, std::string* error = nullptr);

    EngineStats stats() const;
    std::string model_alias() const;
    HardwarePreset preset() const;

private:
    struct PendingSlot {
        int slot_id = -1;
        bool active = false;
        bool done = false;
        std::atomic<bool> cancelled{false};
        std::mutex mu;
        std::condition_variable cv;
        std::vector<int32_t> tokens;
        bool has_prompt_count = false;
        int64_t prompt_tokens = 0;
        GenerationResult result;
    };

    bool spawn_child(std::string* error);
    void reader_loop();
    bool write_all(const void* data, size_t len);
    bool write_line(std::string_view line);
    void handle_stdout_line(const std::string& line);
    void fail_all_pending(const std::string& reason);
    bool encode_images_rpc(const std::vector<std::filesystem::path>& img_paths,
                           const std::vector<std::filesystem::path>& emb_paths,
                           std::vector<int64_t>& out_token_counts,
                           std::string* error);

    EngineLaunchOptions options_;
    HardwarePreset preset_;
    TokenDecoder decoder_;
    mutable std::mutex tok_mu_;
    basalt::program::Tokenizer local_tokenizer_;

    mutable std::mutex state_mu_;
    std::condition_variable ready_cv_;
#ifdef _WIN32
    void* child_proc_ = nullptr;
    void* stdin_handle_ = nullptr;
    void* stdout_handle_ = nullptr;
#else
    int child_pid_ = -1;
    int stdin_fd_ = -1;
    int stdout_fd_ = -1;
#endif
    std::thread reader_thread_;
    bool stopping_ = false;
    bool ready_ = false;
    bool alive_ = false;
    bool supports_text_prompt_ = false;
    bool pack_has_vision_ = false;
    bool local_tokenizer_ready_ = false;
    int32_t vision_start_id_ = -1;
    int32_t image_pad_id_ = -1;
    int32_t vision_end_id_ = -1;
    std::string start_error_;
    int64_t max_context_ = 0;
    std::string engine_commit_;
    std::vector<int64_t> eos_ids_;

    std::mutex write_mu_;
    std::mutex solo_mu_;

    // Solo active request pointer (protected by state_mu_)
    std::shared_ptr<PendingSlot> active_solo_;

    // Multi-slot batch pool when parallel_slots > 1
    std::mutex slot_pool_mu_;
    std::condition_variable slot_pool_cv_;
    std::vector<std::shared_ptr<PendingSlot>> batch_slots_;

    // PROMPT count RPC synchronization
    std::mutex prompt_rpc_mu_;
    std::condition_variable prompt_rpc_cv_;
    bool prompt_rpc_waiting_ = false;
    bool prompt_rpc_ready_ = false;
    uint64_t prompt_rpc_handle_ = 0;
    int64_t prompt_rpc_tokens_ = -1;
    std::string prompt_rpc_error_;

    std::mutex enc_rpc_mu_;
    std::condition_variable enc_rpc_cv_;
    bool enc_rpc_waiting_ = false;
    size_t enc_rpc_expected_ = 0;
    bool enc_rpc_done_ = false;
    std::vector<int64_t> enc_rpc_tokens_;
    std::string enc_rpc_error_;

    // Cumulative metrics
    std::atomic<int64_t> total_requests_{0};
    std::atomic<int64_t> inflight_requests_{0};
    std::atomic<int64_t> total_prompt_tokens_{0};
    std::atomic<int64_t> total_reused_tokens_{0};
    std::atomic<int64_t> total_output_tokens_{0};
    double last_prefill_tps_ = 0.0;
    double last_decode_tps_ = 0.0;
};

}  // namespace qwen4
