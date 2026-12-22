#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "qwen4/json.hpp"

namespace qwen4 {

struct ToolParamSchema {
    std::string name;
    std::string type;  // "string", "integer", "number", "boolean", "array", "object", ""
};

struct ToolSchema {
    std::string name;
    std::string description;
    Json input_schema;
    std::vector<ToolParamSchema> params;
    bool is_custom = false;
};

enum class MediaKind {
    Image,
    Video,
};

struct MediaAttachment {
    MediaKind kind = MediaKind::Image;
    std::string media_type;
    std::vector<uint8_t> bytes;
    double fps = 0.0;
    int max_frames = 0;
    int max_tokens = 0;
};

using ImageAttachment = MediaAttachment;

struct RenderedPrompt {
    std::string text;
    std::vector<MediaAttachment> media;
    std::string media_sentinel_prefix;
    bool thinking_enabled = false;
    std::string forced_prefix;
    std::vector<ToolSchema> tools;
    std::vector<std::string> stop_sequences;
    int64_t max_tokens = 4096;
    double temperature = 0.7;
    double top_p = 0.95;
    int top_k = 0;
    std::optional<uint64_t> seed;
    std::string session_affinity_key;
};

std::vector<uint8_t> decode_base64(std::string_view encoded, size_t max_bytes = 24 * 1024 * 1024);
MediaAttachment parse_data_url_media(std::string_view url, MediaKind expected_kind);
MediaAttachment parse_data_url_image(std::string_view url);
std::string strip_media_sentinels(std::string_view text, std::string_view sentinel_prefix);

enum class ThinkingMode {
    Off,
    Auto,
    On,
};

std::optional<ThinkingMode> parse_thinking_mode(std::string_view raw);
std::string_view to_string(ThinkingMode mode);

RenderedPrompt render_anthropic_to_qwen4(const Json& req,
                                         std::string_view default_effort = "",
                                         ThinkingMode thinking_mode = ThinkingMode::Auto);

RenderedPrompt render_responses_to_qwen4(const Json& req,
                                         std::string_view default_effort = "",
                                         ThinkingMode thinking_mode = ThinkingMode::Auto);

struct StreamEvent {
    enum class Kind {
        ThinkingDelta,
        TextDelta,
        ToolCall,
    };

    Kind kind = Kind::TextDelta;
    std::string text;
    std::string tool_id;
    std::string tool_name;
    Json tool_input;
};

class Qwen4StreamParser {
public:
    Qwen4StreamParser(bool starts_in_thinking,
                      std::vector<ToolSchema> tools,
                      std::vector<std::string> stop_sequences);

    // Feeds incremental UTF-8 text from the engine. Returns false if a stop_sequence matched.
    bool feed(std::string_view chunk, std::vector<StreamEvent>& out_events);
    void finish(std::vector<StreamEvent>& out_events);

    bool stopped_by_sequence() const { return matched_stop_.has_value(); }
    const std::optional<std::string>& matched_stop_sequence() const { return matched_stop_; }
    bool saw_tool_call() const { return saw_tool_call_; }

private:
    void process_buffer(bool final_flush, std::vector<StreamEvent>& out_events);
    void parse_and_emit_tool_call(std::string_view body, std::vector<StreamEvent>& out_events);
    Json coerce_param_value(const std::string& tool_name,
                            const std::string& param_name,
                            std::string_view raw_value) const;

    bool in_thinking_ = false;
    bool in_tool_call_ = false;
    bool strip_leading_nl_ = false;
    bool saw_tool_call_ = false;
    std::vector<ToolSchema> tools_;
    std::vector<std::string> stop_sequences_;
    std::string buffer_;
    std::string tool_buffer_;
    std::optional<std::string> matched_stop_;
};

}  // namespace qwen4
