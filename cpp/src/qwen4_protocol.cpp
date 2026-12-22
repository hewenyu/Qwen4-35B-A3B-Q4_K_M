#include "qwen4/qwen4_protocol.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>

#include "qwen4/sha256.hpp"

namespace qwen4 {

namespace {

constexpr std::string_view kThinkEnd = "</think>";
constexpr std::string_view kCallStart = "<tool_call>";
constexpr std::string_view kCallEnd = "</tool_call>";
constexpr std::string_view kFuncStart = "<function=";
constexpr std::string_view kFuncEnd = "</function>";
constexpr std::string_view kParamStart = "<parameter=";
constexpr std::string_view kParamEnd = "</parameter>";

constexpr size_t kMaxMediaPerRequest = 16;
constexpr size_t kMaxImageBytes = 24 * 1024 * 1024;
constexpr size_t kMaxVideoBytes = 128 * 1024 * 1024;

std::string trim(std::string_view s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::string to_lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

int base64_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

void parse_video_sampling_options(const Json& obj, MediaAttachment& att) {
    if (!obj.is_object()) return;
    if (const Json* f = obj.find("fps"); f && f->is_number()) {
        double v = f->as_double(0.0);
        if (!(v > 0.0 && v <= 60.0)) {
            throw std::invalid_argument("video fps must be in (0, 60]");
        }
        att.fps = v;
    }
    if (const Json* mf = obj.find("max_frames"); mf && mf->is_number()) {
        int64_t v = mf->as_int(0);
        if (v < 4 || v > 768) {
            throw std::invalid_argument("video max_frames must be in [4, 768]");
        }
        att.max_frames = static_cast<int>(v);
    }
    if (const Json* mt = obj.find("max_tokens"); mt && mt->is_number()) {
        int64_t v = mt->as_int(0);
        if (v < 16 || v > 65536) {
            throw std::invalid_argument("video max_tokens must be in [16, 65536]");
        }
        att.max_tokens = static_cast<int>(v);
    }
}

std::string append_media_attachment(MediaAttachment att,
                                    std::string& sentinel_prefix,
                                    std::vector<MediaAttachment>& media) {
    if (att.bytes.empty()) {
        throw std::invalid_argument("Media attachment decoded to zero bytes");
    }
    const size_t limit = (att.kind == MediaKind::Video) ? kMaxVideoBytes : kMaxImageBytes;
    if (att.bytes.size() > limit) {
        throw std::invalid_argument(att.kind == MediaKind::Video
                                        ? "Video attachment exceeds 128 MiB limit"
                                        : "Image attachment exceeds 24 MiB limit");
    }
    if (media.size() >= kMaxMediaPerRequest) {
        throw std::invalid_argument("Too many media attachments in a single request (max 16)");
    }
    if (sentinel_prefix.empty()) {
        sentinel_prefix = "\x1eQWEN4_MEDIA_" + random_hex(8) + "_";
    }
    const size_t idx = media.size();
    media.push_back(std::move(att));
    return sentinel_prefix + std::to_string(idx) + '\x1e';
}

MediaAttachment parse_source_media_block(const Json& block, MediaKind kind) {
    const Json* src = block.find("source");
    if (!src || !src->is_object()) {
        throw std::invalid_argument(kind == MediaKind::Video
                                        ? "Video block requires a source or video_url field"
                                        : "Anthropic image block requires a source object");
    }
    const std::string stype = to_lower(src->at("type").as_string());
    MediaAttachment att;
    att.kind = kind;
    if (stype == "base64") {
        std::string data = src->at("data").as_string();
        if (data.empty()) {
            throw std::invalid_argument("Base64 media source requires non-empty data");
        }
        att.media_type = src->at("media_type").as_string();
        att.bytes = decode_base64(data, kind == MediaKind::Video ? kMaxVideoBytes : kMaxImageBytes);
    } else if (stype == "url") {
        att = parse_data_url_media(src->at("url").as_string(), kind);
    } else {
        throw std::invalid_argument("Unsupported media source type: " + stype);
    }
    if (kind == MediaKind::Video) {
        parse_video_sampling_options(*src, att);
        parse_video_sampling_options(block, att);
    }
    return att;
}

MediaAttachment parse_video_block(const Json& block) {
    MediaAttachment att;
    if (const Json* url_val = block.find("video_url")) {
        if (url_val->is_string()) {
            att = parse_data_url_media(url_val->as_string(), MediaKind::Video);
        } else if (url_val->is_object()) {
            att = parse_data_url_media(url_val->at("url").as_string(), MediaKind::Video);
            parse_video_sampling_options(*url_val, att);
        } else {
            throw std::invalid_argument("video_url must be a data:video/...;base64,... string or object");
        }
        parse_video_sampling_options(block, att);
        return att;
    }
    if (const Json* src = block.find("source"); src && src->is_object()) {
        return parse_source_media_block(block, MediaKind::Video);
    }
    if (const Json* v = block.find("video"); v && v->is_string() && !v->as_string().empty()) {
        att = parse_data_url_media(v->as_string(), MediaKind::Video);
        parse_video_sampling_options(block, att);
        return att;
    }
    for (const char* key : {"video_data", "file_data", "data"}) {
        if (const Json* d = block.find(key); d && d->is_string() && !d->as_string().empty()) {
            const std::string& raw = d->as_string();
            if (raw.size() >= 5 && to_lower(std::string_view(raw).substr(0, 5)) == "data:") {
                att = parse_data_url_media(raw, MediaKind::Video);
            } else {
                att.kind = MediaKind::Video;
                att.media_type = block.at("media_type").as_string_or("video/mp4");
                att.bytes = decode_base64(raw, kMaxVideoBytes);
            }
            parse_video_sampling_options(block, att);
            return att;
        }
    }
    throw std::invalid_argument(
        "Video block requires base64 source or a data:video/...;base64,... video_url");
}

MediaAttachment parse_responses_image_block(const Json& block) {
    if (const Json* url_val = block.find("image_url")) {
        if (url_val->is_string()) {
            return parse_data_url_media(url_val->as_string(), MediaKind::Image);
        }
        if (url_val->is_object()) {
            return parse_data_url_media(url_val->at("url").as_string(), MediaKind::Image);
        }
    }
    if (const Json* src = block.find("source"); src && src->is_object()) {
        return parse_source_media_block(block, MediaKind::Image);
    }
    if (const Json* b64 = block.find("image_base64"); b64 && b64->is_string() && !b64->as_string().empty()) {
        MediaAttachment att;
        att.kind = MediaKind::Image;
        att.media_type = block.at("media_type").as_string();
        att.bytes = decode_base64(b64->as_string(), kMaxImageBytes);
        return att;
    }
    throw std::invalid_argument("Responses image block requires a data:image/...;base64,... image_url");
}

bool is_video_input_file(const Json& item) {
    const Json* fd = item.find("file_data");
    if (!fd || !fd->is_string()) return false;
    const std::string prefix = to_lower(trim(fd->as_string()).substr(0, 11));
    return prefix == "data:video/";
}

std::string extract_text_blocks(const Json& content) {
    if (content.is_string()) return content.as_string();
    if (!content.is_array()) return {};
    std::string out;
    for (const auto& item : content.as_array()) {
        if (!item.is_object()) continue;
        const std::string& type = item.at("type").as_string();
        if (type == "text" || type.empty()) {
            out.append(item.at("text").as_string());
        }
    }
    return out;
}

std::string extract_anthropic_blocks(const Json& content,
                                     std::string& sentinel_prefix,
                                     std::vector<MediaAttachment>& media) {
    if (content.is_string()) return content.as_string();
    if (!content.is_array()) return {};
    std::string out;
    for (const auto& item : content.as_array()) {
        if (!item.is_object()) continue;
        const std::string& type = item.at("type").as_string();
        if (type == "text" || type.empty()) {
            out.append(item.at("text").as_string());
        } else if (type == "image") {
            out.append(append_media_attachment(
                parse_source_media_block(item, MediaKind::Image), sentinel_prefix, media));
        } else if (type == "video" || type == "video_url" || type == "input_video") {
            out.append(append_media_attachment(parse_video_block(item), sentinel_prefix, media));
        }
    }
    return out;
}

std::vector<ToolSchema> parse_anthropic_tools(const Json& req) {
    std::vector<ToolSchema> tools;
    const Json* arr = req.find("tools");
    if (!arr || !arr->is_array()) return tools;
    for (const auto& t : arr->as_array()) {
        if (!t.is_object()) continue;
        std::string name = t.at("name").as_string();
        if (name.empty()) continue;
        ToolSchema ts;
        ts.name = std::move(name);
        ts.description = t.at("description").as_string();
        if (const Json* schema = t.find("input_schema"); schema && schema->is_object()) {
            ts.input_schema = *schema;
            if (const Json* props = schema->find("properties"); props && props->is_object()) {
                for (const auto& [pname, pdef] : props->as_object()) {
                    ToolParamSchema ps;
                    ps.name = pname;
                    if (pdef.is_object()) {
                        ps.type = pdef.at("type").as_string();
                    }
                    ts.params.push_back(std::move(ps));
                }
            }
        } else {
            ts.input_schema = Json::object();
            ts.input_schema["type"] = "object";
            ts.input_schema["properties"] = Json::object();
        }
        tools.push_back(std::move(ts));
    }
    return tools;
}

std::string extract_responses_text(const Json& content) {
    if (content.is_string()) return content.as_string();
    if (!content.is_array()) return {};
    std::string out;
    for (const auto& item : content.as_array()) {
        if (!item.is_object()) continue;
        const std::string& type = item.at("type").as_string();
        if (type == "input_text" || type == "output_text" || type == "text" ||
            type == "summary_text" || type == "reasoning_text" || type.empty()) {
            out.append(item.at("text").as_string());
        }
    }
    return out;
}

std::string extract_responses_blocks(const Json& content,
                                     std::string& sentinel_prefix,
                                     std::vector<MediaAttachment>& media) {
    if (content.is_string()) return content.as_string();
    if (!content.is_array()) return {};
    std::string out;
    for (const auto& item : content.as_array()) {
        if (!item.is_object()) continue;
        const std::string& type = item.at("type").as_string();
        if (type == "input_text" || type == "output_text" || type == "text" ||
            type == "summary_text" || type == "reasoning_text" || type.empty()) {
            out.append(item.at("text").as_string());
        } else if (type == "input_image" || type == "image_url" || type == "image") {
            out.append(append_media_attachment(parse_responses_image_block(item), sentinel_prefix, media));
        } else if (type == "input_video" || type == "video_url" || type == "video" ||
                   (type == "input_file" && is_video_input_file(item))) {
            out.append(append_media_attachment(parse_video_block(item), sentinel_prefix, media));
        }
    }
    return out;
}

void collect_schema_params(const Json& schema, std::vector<ToolParamSchema>& params) {
    if (const Json* props = schema.find("properties"); props && props->is_object()) {
        for (const auto& [pname, pdef] : props->as_object()) {
            ToolParamSchema ps;
            ps.name = pname;
            if (pdef.is_object()) {
                ps.type = pdef.at("type").as_string();
            }
            params.push_back(std::move(ps));
        }
    }
}

std::vector<ToolSchema> parse_responses_tools(const Json& req) {
    std::vector<ToolSchema> tools;
    const Json* arr = req.find("tools");
    if (!arr || !arr->is_array()) return tools;
    for (const auto& t : arr->as_array()) {
        if (!t.is_object()) continue;
        std::string kind = to_lower(t.at("type").as_string());
        if (kind == "custom") {
            std::string name = t.at("name").as_string();
            if (name.empty()) continue;
            ToolSchema ts;
            ts.name = std::move(name);
            ts.is_custom = true;
            ts.description = t.at("description").as_string();
            if (const Json* fmt = t.find("format"); fmt && fmt->is_object()) {
                std::string def = fmt->at("definition").as_string();
                if (!def.empty()) {
                    if (!ts.description.empty()) ts.description.append("\n");
                    ts.description.append(def);
                }
            }
            Json inp_prop = Json::object();
            inp_prop["type"] = "string";
            inp_prop["description"] = "Raw tool input string.";
            Json props = Json::object();
            props["input"] = std::move(inp_prop);
            Json req_arr = Json::array();
            req_arr.push_back("input");
            ts.input_schema = Json::object();
            ts.input_schema["type"] = "object";
            ts.input_schema["properties"] = std::move(props);
            ts.input_schema["required"] = std::move(req_arr);
            ts.params.push_back(ToolParamSchema{"input", "string"});
            tools.push_back(std::move(ts));
            continue;
        }
        if (kind != "function" && !kind.empty()) continue;
        const Json* fn = (t.contains("function") && t.at("function").is_object()) ? &t.at("function") : &t;
        std::string name = fn->at("name").as_string();
        if (name.empty()) continue;
        ToolSchema ts;
        ts.name = std::move(name);
        ts.description = fn->at("description").as_string();
        if (const Json* schema = fn->find("parameters"); schema && schema->is_object()) {
            ts.input_schema = *schema;
            collect_schema_params(*schema, ts.params);
        } else {
            ts.input_schema = Json::object();
            ts.input_schema["type"] = "object";
            ts.input_schema["properties"] = Json::object();
        }
        tools.push_back(std::move(ts));
    }
    return tools;
}

Json to_qwen_tool_json(const ToolSchema& t) {
    Json fn = Json::object();
    fn["name"] = t.name;
    fn["description"] = t.description;
    fn["parameters"] = t.input_schema;
    Json wrap = Json::object();
    wrap["type"] = "function";
    wrap["function"] = std::move(fn);
    return wrap;
}

std::string build_reasoning_instruction(bool enable_thinking, std::string_view effort) {
    if (!enable_thinking) return {};
    if (effort == "xhigh") {
        return "Reasoning effort is set to xhigh. Please think carefully through the task, "
               "validate key assumptions, consider plausible alternatives, and prioritize "
               "correctness, consistency, and clarity in the final answer.";
    }
    if (effort == "low") {
        return "Reasoning effort is set to low. Keep your thinking brief and focused, "
               "moving directly to the conclusion without unnecessary elaboration.";
    }
    return {};
}

void append_system_and_tools(std::string& prompt,
                             const std::vector<ToolSchema>& tools,
                             const std::string& merged_system,
                             const std::string& reasoning_instr) {
    if (!tools.empty()) {
        prompt.append("<|im_start|>system\n");
        if (!reasoning_instr.empty()) {
            prompt.append(reasoning_instr);
            prompt.append("\n\n");
        }
        prompt.append("# Tools\n\nYou have access to the following functions:\n\n<tools>");
        for (const auto& t : tools) {
            prompt.push_back('\n');
            prompt.append(to_qwen_tool_json(t).dump());
        }
        prompt.append(
            "\n</tools>\n\n"
            "If you choose to call a function ONLY reply in the following format with NO suffix:\n\n"
            "<tool_call>\n"
            "<function=example_function_name>\n"
            "<parameter=example_parameter_1>\n"
            "value_1\n"
            "</parameter>\n"
            "<parameter=example_parameter_2>\n"
            "This is the value for the second parameter\n"
            "that can span\n"
            "multiple lines\n"
            "</parameter>\n"
            "</function>\n"
            "</tool_call>\n\n"
            "<IMPORTANT>\n"
            "Reminder:\n"
            "- Function calls MUST follow the specified format: an inner <function=...></function> block must be nested within <tool_call></tool_call> XML tags\n"
            "- Required parameters MUST be specified\n"
            "- You may provide optional reasoning for your function call in natural language BEFORE the function call, but NOT after\n"
            "- If there is no function call available, answer the question like normal with your current knowledge and do not tell the user about function calls\n"
            "</IMPORTANT>");
        if (!merged_system.empty()) {
            prompt.append("\n\n");
            prompt.append(merged_system);
        }
        prompt.append("<|im_end|>\n");
    } else if (!merged_system.empty() || !reasoning_instr.empty()) {
        prompt.append("<|im_start|>system\n");
        if (!reasoning_instr.empty()) {
            prompt.append(reasoning_instr);
            if (!merged_system.empty()) prompt.append("\n\n");
        }
        prompt.append(merged_system);
        prompt.append("<|im_end|>\n");
    }
}

void append_tool_call_xml(std::string& prompt, const std::string& name, const Json& args) {
    prompt.append("<tool_call>\n<function=");
    prompt.append(name);
    prompt.append(">\n");
    if (args.is_object()) {
        for (const auto& [k, v] : args.as_object()) {
            prompt.append("<parameter=");
            prompt.append(k);
            prompt.append(">\n");
            if (v.is_string()) prompt.append(v.as_string());
            else prompt.append(v.dump());
            prompt.append("\n</parameter>\n");
        }
    }
    prompt.append("</function>\n</tool_call>");
}

void append_generation_prefix(std::string& prompt,
                              bool enable_thinking,
                              bool force_any_tool,
                              const std::string& forced_tool_name,
                              RenderedPrompt& out) {
    prompt.append("<|im_start|>assistant\n");
    if (enable_thinking) {
        prompt.append("<think>\n");
    } else {
        prompt.append("<think>\n\n</think>\n\n");
    }
    if (force_any_tool) {
        if (enable_thinking) {
            prompt.append("\n</think>\n\n");
            out.thinking_enabled = false;
        }
        out.forced_prefix = forced_tool_name.empty()
                                ? "<tool_call>\n<function="
                                : "<tool_call>\n<function=" + forced_tool_name + ">\n";
        prompt.append(out.forced_prefix);
    }
}

size_t partial_suffix_len(std::string_view buf, std::string_view marker) {
    const size_t max_k = std::min(buf.size(), marker.size() - 1);
    for (size_t k = max_k; k >= 1; --k) {
        if (buf.substr(buf.size() - k) == marker.substr(0, k)) {
            return k;
        }
    }
    return 0;
}

}  // namespace

std::vector<uint8_t> decode_base64(std::string_view encoded, size_t max_bytes) {
    std::vector<uint8_t> out;
    out.reserve((encoded.size() / 4) * 3);
    uint32_t acc = 0;
    int bits = 0;
    bool seen_pad = false;
    for (unsigned char c : encoded) {
        if (std::isspace(c)) continue;
        if (c == '=') {
            seen_pad = true;
            continue;
        }
        if (seen_pad) {
            throw std::invalid_argument("Malformed base64 data after padding");
        }
        const int v = base64_value(c);
        if (v < 0) {
            throw std::invalid_argument("Invalid base64 character in media data");
        }
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
            if (out.size() > max_bytes) {
                throw std::invalid_argument("Decoded media payload exceeds size limit");
            }
        }
    }
    if (bits == 6 || out.empty()) {
        throw std::invalid_argument("Invalid or empty base64 media payload");
    }
    return out;
}

MediaAttachment parse_data_url_media(std::string_view url, MediaKind expected_kind) {
    const std::string trimmed = trim(url);
    if (trimmed.size() < 5 || to_lower(std::string_view(trimmed).substr(0, 5)) != "data:") {
        throw std::invalid_argument(expected_kind == MediaKind::Video
                                        ? "Only base64 and data:video/... URLs are supported for video inputs"
                                        : "Only base64 and data:image/... URLs are supported for image inputs");
    }
    const size_t comma = trimmed.find(',');
    if (comma == std::string::npos) {
        throw std::invalid_argument("Malformed data URL: missing comma separator");
    }
    const std::string meta = to_lower(std::string_view(trimmed).substr(5, comma - 5));
    const size_t b64_pos = meta.find(";base64");
    if (b64_pos == std::string::npos) {
        throw std::invalid_argument("Media data URL must use ;base64 encoding");
    }
    MediaAttachment att;
    att.kind = expected_kind;
    att.media_type = meta.substr(0, b64_pos);
    const size_t limit = (expected_kind == MediaKind::Video) ? kMaxVideoBytes : kMaxImageBytes;
    att.bytes = decode_base64(std::string_view(trimmed).substr(comma + 1), limit);
    return att;
}

MediaAttachment parse_data_url_image(std::string_view url) {
    return parse_data_url_media(url, MediaKind::Image);
}

std::string strip_media_sentinels(std::string_view text, std::string_view sentinel_prefix) {
    if (sentinel_prefix.empty()) return std::string(text);
    std::string out;
    out.reserve(text.size());
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t hit = text.find(sentinel_prefix, pos);
        if (hit == std::string_view::npos) {
            out.append(text.substr(pos));
            break;
        }
        out.append(text.substr(pos, hit - pos));
        const size_t end = text.find('\x1e', hit + sentinel_prefix.size());
        if (end == std::string_view::npos) break;
        pos = end + 1;
    }
    return out;
}

std::optional<ThinkingMode> parse_thinking_mode(std::string_view raw) {
    std::string s = to_lower(trim(raw));
    if (s.empty() || s == "off" || s == "none" || s == "disabled" || s == "false" || s == "0") {
        return ThinkingMode::Off;
    }
    if (s == "auto") return ThinkingMode::Auto;
    if (s == "on" || s == "enabled" || s == "true" || s == "1") return ThinkingMode::On;
    return std::nullopt;
}

std::string_view to_string(ThinkingMode mode) {
    switch (mode) {
        case ThinkingMode::Off: return "off";
        case ThinkingMode::Auto: return "auto";
        case ThinkingMode::On: return "on";
    }
    return "off";
}

RenderedPrompt render_anthropic_to_qwen4(const Json& req,
                                         std::string_view default_effort,
                                         ThinkingMode thinking_mode) {
    if (!req.is_object()) {
        throw std::invalid_argument("Request body must be a JSON object");
    }
    const Json* messages = req.find("messages");
    if (!messages || !messages->is_array() || messages->as_array().empty()) {
        throw std::invalid_argument("messages must be a non-empty array");
    }

    RenderedPrompt out;
    out.max_tokens = req.at("max_tokens").as_int(4096);
    if (out.max_tokens < 1) {
        throw std::invalid_argument("max_tokens must be >= 1");
    }
    if (const Json* t = req.find("temperature"); t && t->is_number()) {
        out.temperature = t->as_double(0.7);
    }
    if (const Json* tp = req.find("top_p"); tp && tp->is_number()) {
        out.top_p = tp->as_double(0.95);
    }
    if (const Json* tk = req.find("top_k"); tk && tk->is_number()) {
        out.top_k = static_cast<int>(tk->as_int(0));
    }
    if (const Json* ss = req.find("stop_sequences"); ss && ss->is_array()) {
        for (const auto& s : ss->as_array()) {
            if (s.is_string() && !s.as_string().empty()) {
                out.stop_sequences.push_back(s.as_string());
            }
        }
    }

    bool enable_thinking = (thinking_mode == ThinkingMode::On);
    std::string effort = to_lower(default_effort);
    if (thinking_mode == ThinkingMode::Off) {
        enable_thinking = false;
        effort.clear();
    } else {
        if (const Json* thinking = req.find("thinking"); thinking && thinking->is_object()) {
            std::string ttype = to_lower(thinking->at("type").as_string());
            if (ttype == "enabled" || ttype == "adaptive") {
                enable_thinking = true;
                int64_t budget = thinking->at("budget_tokens").as_int(0);
                if (budget > 0) {
                    effort = budget <= 2048 ? "low" : (budget <= 8192 ? "medium" : "xhigh");
                } else if (effort.empty()) {
                    effort = "low";
                }
            } else if (ttype == "disabled") {
                enable_thinking = false;
            }
        } else if (!effort.empty() && effort != "none" && effort != "off") {
            enable_thinking = true;
        }

        if (const Json* oc = req.find("output_config"); oc && oc->is_object()) {
            std::string e = to_lower(oc->at("effort").as_string());
            if (!e.empty()) {
                if (e == "none" || e == "off") {
                    enable_thinking = false;
                } else {
                    enable_thinking = true;
                    effort = e;
                }
            }
        }
        if (effort == "high" || effort == "max") {
            effort = "xhigh";
        } else if (effort.empty()) {
            effort = "low";
        }
    }
    out.thinking_enabled = enable_thinking;

    // Parse tools & tool_choice
    std::vector<ToolSchema> tools = parse_anthropic_tools(req);
    std::string forced_tool_name;
    bool force_any_tool = false;
    if (const Json* tc = req.find("tool_choice"); tc && tc->is_object()) {
        std::string kind = to_lower(tc->at("type").as_string());
        if (kind == "none") {
            tools.clear();
        } else if (kind == "any") {
            if (tools.empty()) throw std::invalid_argument("tool_choice=any requires non-empty tools");
            force_any_tool = true;
            if (tools.size() == 1) forced_tool_name = tools[0].name;
        } else if (kind == "tool") {
            forced_tool_name = tc->at("name").as_string();
            if (forced_tool_name.empty()) throw std::invalid_argument("tool_choice=tool requires name");
            bool found = false;
            for (const auto& t : tools) {
                if (t.name == forced_tool_name) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                throw std::invalid_argument("tool_choice references unknown tool: " + forced_tool_name);
            }
            force_any_tool = true;
        }
    }
    out.tools = tools;

    // Build merged system prompt
    std::string merged_system;
    if (const Json* sys = req.find("system")) {
        merged_system = trim(extract_text_blocks(*sys));
    }

    std::string reasoning_instr;
    if (enable_thinking) {
        if (effort == "xhigh") {
            reasoning_instr =
                "Reasoning effort is set to xhigh. Please think carefully through the task, "
                "validate key assumptions, consider plausible alternatives, and prioritize "
                "correctness, consistency, and clarity in the final answer.";
        } else if (effort == "low") {
            reasoning_instr =
                "Reasoning effort is set to low. Keep your thinking brief and focused, "
                "moving directly to the conclusion without unnecessary elaboration.";
        }
    }

    std::string prompt;
    prompt.reserve(4096);

    if (!tools.empty()) {
        prompt.append("<|im_start|>system\n");
        if (!reasoning_instr.empty()) {
            prompt.append(reasoning_instr);
            prompt.append("\n\n");
        }
        prompt.append("# Tools\n\nYou have access to the following functions:\n\n<tools>");
        for (const auto& t : tools) {
            prompt.push_back('\n');
            prompt.append(to_qwen_tool_json(t).dump());
        }
        prompt.append(
            "\n</tools>\n\n"
            "If you choose to call a function ONLY reply in the following format with NO suffix:\n\n"
            "<tool_call>\n"
            "<function=example_function_name>\n"
            "<parameter=example_parameter_1>\n"
            "value_1\n"
            "</parameter>\n"
            "<parameter=example_parameter_2>\n"
            "This is the value for the second parameter\n"
            "that can span\n"
            "multiple lines\n"
            "</parameter>\n"
            "</function>\n"
            "</tool_call>\n\n"
            "<IMPORTANT>\n"
            "Reminder:\n"
            "- Function calls MUST follow the specified format: an inner <function=...></function> block must be nested within <tool_call></tool_call> XML tags\n"
            "- Required parameters MUST be specified\n"
            "- You may provide optional reasoning for your function call in natural language BEFORE the function call, but NOT after\n"
            "- If there is no function call available, answer the question like normal with your current knowledge and do not tell the user about function calls\n"
            "</IMPORTANT>");
        if (!merged_system.empty()) {
            prompt.append("\n\n");
            prompt.append(merged_system);
        }
        prompt.append("<|im_end|>\n");
    } else if (!merged_system.empty() || !reasoning_instr.empty()) {
        prompt.append("<|im_start|>system\n");
        if (!reasoning_instr.empty()) {
            prompt.append(reasoning_instr);
            if (!merged_system.empty()) prompt.append("\n\n");
        }
        prompt.append(merged_system);
        prompt.append("<|im_end|>\n");
    }

    // Render conversation turns
    std::string affinity_seed = merged_system;
    for (const auto& msg : messages->as_array()) {
        if (!msg.is_object()) continue;
        const std::string role = msg.at("role").as_string();
        const Json& content = msg.at("content");

        if (role == "user") {
            if (content.is_string()) {
                std::string text = trim(content.as_string());
                if (affinity_seed.size() < 512) affinity_seed.append(text.substr(0, 256));
                prompt.append("<|im_start|>user\n");
                prompt.append(text);
                prompt.append("<|im_end|>\n");
            } else if (content.is_array()) {
                std::string user_text;
                std::vector<std::string> tool_responses;
                for (const auto& block : content.as_array()) {
                    if (!block.is_object()) continue;
                    const std::string& btype = block.at("type").as_string();
                    if (btype == "tool_result") {
                        std::string result_text;
                        if (const Json* c = block.find("content")) {
                            result_text = c->is_string()
                                              ? c->as_string()
                                              : extract_anthropic_blocks(*c, out.media_sentinel_prefix, out.media);
                            if (result_text.empty() && !c->is_null()) result_text = c->dump();
                        }
                        if (block.at("is_error").as_bool(false)) {
                            result_text = "Error: " + result_text;
                        }
                        tool_responses.push_back(std::move(result_text));
                    } else if (btype == "text") {
                        user_text.append(block.at("text").as_string());
                    } else if (btype == "image") {
                        user_text.append(append_media_attachment(
                            parse_source_media_block(block, MediaKind::Image),
                            out.media_sentinel_prefix,
                            out.media));
                    } else if (btype == "video" || btype == "video_url" || btype == "input_video") {
                        user_text.append(append_media_attachment(
                            parse_video_block(block), out.media_sentinel_prefix, out.media));
                    }
                }
                if (!tool_responses.empty()) {
                    prompt.append("<|im_start|>user");
                    for (const auto& tr : tool_responses) {
                        prompt.append("\n<tool_response>\n");
                        prompt.append(trim(tr));
                        prompt.append("\n</tool_response>");
                    }
                    if (!trim(user_text).empty()) {
                        prompt.push_back('\n');
                        prompt.append(trim(user_text));
                    }
                    prompt.append("<|im_end|>\n");
                } else {
                    std::string trimmed = trim(user_text);
                    if (affinity_seed.size() < 512) affinity_seed.append(trimmed.substr(0, 256));
                    prompt.append("<|im_start|>user\n");
                    prompt.append(trimmed);
                    prompt.append("<|im_end|>\n");
                }
            }
        } else if (role == "assistant") {
            std::string thinking_text;
            std::string body_text;
            std::vector<Json> tool_uses;
            if (content.is_string()) {
                body_text = content.as_string();
            } else if (content.is_array()) {
                for (const auto& block : content.as_array()) {
                    if (!block.is_object()) continue;
                    const std::string& btype = block.at("type").as_string();
                    if (btype == "thinking") {
                        thinking_text.append(block.at("thinking").as_string());
                    } else if (btype == "text") {
                        body_text.append(block.at("text").as_string());
                    } else if (btype == "tool_use") {
                        tool_uses.push_back(block);
                    }
                }
            }
            prompt.append("<|im_start|>assistant\n<think>\n");
            prompt.append(trim(thinking_text));
            prompt.append("\n</think>\n\n");
            std::string trimmed_body = trim(body_text);
            prompt.append(trimmed_body);
            for (size_t i = 0; i < tool_uses.size(); ++i) {
                const auto& tu = tool_uses[i];
                if (i == 0) {
                    if (!trimmed_body.empty()) prompt.append("\n\n");
                } else {
                    prompt.push_back('\n');
                }
                prompt.append("<tool_call>\n<function=");
                prompt.append(tu.at("name").as_string());
                prompt.append(">\n");
                if (const Json* inp = tu.find("input"); inp && inp->is_object()) {
                    for (const auto& [k, v] : inp->as_object()) {
                        prompt.append("<parameter=");
                        prompt.append(k);
                        prompt.append(">\n");
                        if (v.is_string()) prompt.append(v.as_string());
                        else prompt.append(v.dump());
                        prompt.append("\n</parameter>\n");
                    }
                }
                prompt.append("</function>\n</tool_call>");
            }
            prompt.append("<|im_end|>\n");
        }
    }

    // Generation prefix
    prompt.append("<|im_start|>assistant\n");
    if (enable_thinking) {
        prompt.append("<think>\n");
    } else {
        prompt.append("<think>\n\n</think>\n\n");
    }

    if (force_any_tool) {
        // When tool_choice forces a tool call, close thinking (if open) and inject `<tool_call>\n<function=...`.
        if (enable_thinking) {
            prompt.append("\n</think>\n\n");
            out.thinking_enabled = false;
        }
        out.forced_prefix = forced_tool_name.empty()
                                ? "<tool_call>\n<function="
                                : "<tool_call>\n<function=" + forced_tool_name + ">\n";
        prompt.append(out.forced_prefix);
    }

    out.text = std::move(prompt);
    out.session_affinity_key = sha256_hex(affinity_seed).substr(0, 16);
    return out;
}

RenderedPrompt render_responses_to_qwen4(const Json& req,
                                         std::string_view default_effort,
                                         ThinkingMode thinking_mode) {
    if (!req.is_object()) {
        throw std::invalid_argument("Request body must be a JSON object");
    }
    const Json* input = req.find("input");
    if (!input || input->is_null()) {
        throw std::invalid_argument("input is required");
    }

    RenderedPrompt out;
    int64_t max_toks = req.contains("max_output_tokens") && req.at("max_output_tokens").is_number()
                           ? req.at("max_output_tokens").as_int(4096)
                           : req.at("max_tokens").as_int(4096);
    if (max_toks < 1) {
        throw std::invalid_argument("max_output_tokens must be >= 1");
    }
    out.max_tokens = max_toks;
    if (const Json* t = req.find("temperature"); t && t->is_number()) {
        out.temperature = t->as_double(0.7);
    }
    if (const Json* tp = req.find("top_p"); tp && tp->is_number()) {
        out.top_p = tp->as_double(0.95);
    }
    if (const Json* tk = req.find("top_k"); tk && tk->is_number()) {
        out.top_k = static_cast<int>(tk->as_int(0));
    }
    if (const Json* sd = req.find("seed"); sd && sd->is_number()) {
        out.seed = static_cast<uint64_t>(sd->as_int(0));
    }
    if (const Json* stop = req.find("stop")) {
        if (stop->is_string() && !stop->as_string().empty()) {
            out.stop_sequences.push_back(stop->as_string());
        } else if (stop->is_array()) {
            for (const auto& s : stop->as_array()) {
                if (s.is_string() && !s.as_string().empty()) {
                    out.stop_sequences.push_back(s.as_string());
                }
            }
        }
    }

    bool enable_thinking = (thinking_mode == ThinkingMode::On);
    std::string effort = to_lower(default_effort);
    if (thinking_mode == ThinkingMode::Off) {
        enable_thinking = false;
        effort.clear();
    } else {
        if (const Json* reasoning = req.find("reasoning"); reasoning && reasoning->is_object()) {
            std::string e = to_lower(reasoning->at("effort").as_string());
            if (e == "none" || e == "off") {
                enable_thinking = false;
                effort.clear();
            } else if (!e.empty()) {
                enable_thinking = true;
                effort = (e == "minimal") ? "low" : e;
            } else {
                enable_thinking = true;
                if (effort.empty()) effort = "low";
            }
        } else if (!effort.empty() && effort != "none" && effort != "off") {
            enable_thinking = true;
        }
        if (effort == "high" || effort == "max") {
            effort = "xhigh";
        } else if (enable_thinking && effort.empty()) {
            effort = "low";
        }
    }
    out.thinking_enabled = enable_thinking;

    std::vector<ToolSchema> tools = parse_responses_tools(req);
    std::string forced_tool_name;
    bool force_any_tool = false;
    if (const Json* tc = req.find("tool_choice")) {
        if (tc->is_string()) {
            std::string kind = to_lower(tc->as_string());
            if (kind == "none") {
                tools.clear();
            } else if (kind == "required") {
                if (tools.empty()) throw std::invalid_argument("tool_choice=required needs non-empty tools");
                force_any_tool = true;
                if (tools.size() == 1) forced_tool_name = tools[0].name;
            }
        } else if (tc->is_object()) {
            std::string kind = to_lower(tc->at("type").as_string());
            if (kind == "none") {
                tools.clear();
            } else if (kind == "required") {
                if (tools.empty()) throw std::invalid_argument("tool_choice=required needs non-empty tools");
                force_any_tool = true;
                if (tools.size() == 1) forced_tool_name = tools[0].name;
            } else if (kind == "function" || kind == "custom") {
                forced_tool_name = tc->at("name").as_string();
                if (forced_tool_name.empty()) {
                    throw std::invalid_argument("tool_choice requires tool name");
                }
                bool found = false;
                for (const auto& t : tools) {
                    if (t.name == forced_tool_name) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    throw std::invalid_argument("tool_choice references unknown tool: " + forced_tool_name);
                }
                force_any_tool = true;
            }
        }
    }
    out.tools = tools;

    std::string merged_system;
    if (const Json* instr = req.find("instructions"); instr && instr->is_string()) {
        merged_system = trim(instr->as_string());
    }

    auto append_sys = [&](std::string_view extra) {
        std::string t = trim(extra);
        if (t.empty()) return;
        if (!merged_system.empty()) merged_system.append("\n\n");
        merged_system.append(t);
    };

    if (input->is_array()) {
        for (const auto& item : input->as_array()) {
            if (!item.is_object()) continue;
            std::string type = item.at("type").as_string();
            std::string role = item.at("role").as_string();
            if ((type.empty() || type == "message") && (role == "system" || role == "developer")) {
                append_sys(extract_responses_text(item.at("content")));
            }
        }
    }

    std::string prompt;
    prompt.reserve(4096);
    append_system_and_tools(prompt, tools, merged_system, build_reasoning_instruction(enable_thinking, effort));

    std::string affinity_seed = merged_system;

    struct PendingAssistant {
        bool active = false;
        std::string thinking;
        std::string text;
        std::vector<std::pair<std::string, Json>> calls;
    } pending_asst;
    std::vector<std::string> pending_tool_outputs;

    auto flush_assistant = [&]() {
        if (!pending_asst.active) return;
        prompt.append("<|im_start|>assistant\n<think>\n");
        prompt.append(trim(pending_asst.thinking));
        prompt.append("\n</think>\n\n");
        std::string body = trim(pending_asst.text);
        prompt.append(body);
        for (size_t i = 0; i < pending_asst.calls.size(); ++i) {
            if (i == 0) {
                if (!body.empty()) prompt.append("\n\n");
            } else {
                prompt.push_back('\n');
            }
            append_tool_call_xml(prompt, pending_asst.calls[i].first, pending_asst.calls[i].second);
        }
        prompt.append("<|im_end|>\n");
        pending_asst = PendingAssistant{};
    };

    auto flush_tool_outputs = [&]() {
        if (pending_tool_outputs.empty()) return;
        prompt.append("<|im_start|>user");
        for (const auto& tr : pending_tool_outputs) {
            prompt.append("\n<tool_response>\n");
            prompt.append(trim(tr));
            prompt.append("\n</tool_response>");
        }
        prompt.append("<|im_end|>\n");
        pending_tool_outputs.clear();
    };

    if (input->is_string()) {
        std::string text = trim(input->as_string());
        if (affinity_seed.size() < 512) affinity_seed.append(text.substr(0, 256));
        prompt.append("<|im_start|>user\n");
        prompt.append(text);
        prompt.append("<|im_end|>\n");
    } else if (input->is_array()) {
        for (const auto& item : input->as_array()) {
            if (!item.is_object()) continue;
            std::string type = item.at("type").as_string();
            std::string role = item.at("role").as_string();

            if ((type.empty() || type == "message") && (role == "system" || role == "developer")) {
                continue;
            }
            if ((type.empty() || type == "message") && role == "user") {
                flush_assistant();
                std::string text = trim(extract_responses_blocks(
                    item.at("content"), out.media_sentinel_prefix, out.media));
                if (!pending_tool_outputs.empty()) {
                    prompt.append("<|im_start|>user");
                    for (const auto& tr : pending_tool_outputs) {
                        prompt.append("\n<tool_response>\n");
                        prompt.append(trim(tr));
                        prompt.append("\n</tool_response>");
                    }
                    if (!text.empty()) {
                        prompt.push_back('\n');
                        prompt.append(text);
                    }
                    prompt.append("<|im_end|>\n");
                    pending_tool_outputs.clear();
                } else {
                    if (affinity_seed.size() < 512) affinity_seed.append(text.substr(0, 256));
                    prompt.append("<|im_start|>user\n");
                    prompt.append(text);
                    prompt.append("<|im_end|>\n");
                }
            } else if ((type.empty() || type == "message") && role == "assistant") {
                flush_tool_outputs();
                pending_asst.active = true;
                std::string text = extract_responses_text(item.at("content"));
                if (!text.empty()) {
                    if (!pending_asst.text.empty()) pending_asst.text.push_back('\n');
                    pending_asst.text.append(text);
                }
            } else if (type == "reasoning") {
                flush_tool_outputs();
                pending_asst.active = true;
                std::string rtext;
                if (const Json* sum = item.find("summary")) rtext = extract_responses_text(*sum);
                if (rtext.empty()) {
                    if (const Json* c = item.find("content")) rtext = extract_responses_text(*c);
                }
                if (!rtext.empty()) {
                    if (!pending_asst.thinking.empty()) pending_asst.thinking.push_back('\n');
                    pending_asst.thinking.append(rtext);
                }
            } else if (type == "function_call") {
                flush_tool_outputs();
                pending_asst.active = true;
                std::string name = item.at("name").as_string();
                Json args = Json::object();
                if (const Json* raw_args = item.find("arguments")) {
                    if (raw_args->is_string()) {
                        Json parsed;
                        if (try_parse_json(raw_args->as_string(), parsed, nullptr) && parsed.is_object()) {
                            args = std::move(parsed);
                        } else if (!raw_args->as_string().empty()) {
                            args["input"] = raw_args->as_string();
                        }
                    } else if (raw_args->is_object()) {
                        args = *raw_args;
                    }
                }
                pending_asst.calls.emplace_back(std::move(name), std::move(args));
            } else if (type == "custom_tool_call") {
                flush_tool_outputs();
                pending_asst.active = true;
                std::string name = item.at("name").as_string();
                Json args = Json::object();
                args["input"] = item.at("input").as_string();
                pending_asst.calls.emplace_back(std::move(name), std::move(args));
            } else if (type == "function_call_output" || type == "custom_tool_call_output") {
                flush_assistant();
                std::string result_text;
                if (const Json* out_val = item.find("output")) {
                    if (out_val->is_string()) {
                        result_text = out_val->as_string();
                    } else if (out_val->is_array()) {
                        result_text = extract_responses_blocks(*out_val, out.media_sentinel_prefix, out.media);
                    }
                    if (result_text.empty() && !out_val->is_null()) result_text = out_val->dump();
                }
                pending_tool_outputs.push_back(std::move(result_text));
            }
        }
        flush_assistant();
        flush_tool_outputs();
    } else {
        throw std::invalid_argument("input must be a string or an array");
    }

    append_generation_prefix(prompt, enable_thinking, force_any_tool, forced_tool_name, out);
    out.text = std::move(prompt);
    out.session_affinity_key = sha256_hex(affinity_seed).substr(0, 16);
    return out;
}

Qwen4StreamParser::Qwen4StreamParser(bool starts_in_thinking,
                                     std::vector<ToolSchema> tools,
                                     std::vector<std::string> stop_sequences)
    : in_thinking_(starts_in_thinking),
      tools_(std::move(tools)),
      stop_sequences_(std::move(stop_sequences)) {}

bool Qwen4StreamParser::feed(std::string_view chunk, std::vector<StreamEvent>& out_events) {
    if (matched_stop_.has_value()) return false;
    buffer_.append(chunk);
    process_buffer(false, out_events);
    return !matched_stop_.has_value();
}

void Qwen4StreamParser::finish(std::vector<StreamEvent>& out_events) {
    process_buffer(true, out_events);
}

void Qwen4StreamParser::process_buffer(bool final_flush, std::vector<StreamEvent>& out_events) {
    for (;;) {
        if (matched_stop_.has_value()) return;

        // Check client stop_sequences first (outside tool_call bodies)
        if (!in_tool_call_ && !stop_sequences_.empty()) {
            size_t earliest = std::string::npos;
            std::string matched;
            for (const auto& seq : stop_sequences_) {
                size_t pos = buffer_.find(seq);
                if (pos != std::string::npos && (earliest == std::string::npos || pos < earliest)) {
                    earliest = pos;
                    matched = seq;
                }
            }
            if (earliest != std::string::npos) {
                std::string before = buffer_.substr(0, earliest);
                buffer_.clear();
                if (!before.empty()) {
                    StreamEvent ev;
                    ev.kind = in_thinking_ ? StreamEvent::Kind::ThinkingDelta : StreamEvent::Kind::TextDelta;
                    ev.text = std::move(before);
                    out_events.push_back(std::move(ev));
                }
                matched_stop_ = std::move(matched);
                return;
            }
        }

        if (in_thinking_) {
            size_t end_pos = buffer_.find(kThinkEnd);
            if (end_pos != std::string::npos) {
                std::string piece = buffer_.substr(0, end_pos);
                if (!piece.empty()) {
                    out_events.push_back(StreamEvent{StreamEvent::Kind::ThinkingDelta, std::move(piece), {}, {}, {}});
                }
                size_t consume = end_pos + kThinkEnd.size();
                buffer_.erase(0, consume);
                in_thinking_ = false;
                strip_leading_nl_ = true;
                continue;
            }
            if (final_flush) {
                if (!buffer_.empty()) {
                    out_events.push_back(StreamEvent{StreamEvent::Kind::ThinkingDelta, std::move(buffer_), {}, {}, {}});
                    buffer_.clear();
                }
                return;
            }
            size_t hold = partial_suffix_len(buffer_, kThinkEnd);
            for (const auto& seq : stop_sequences_) {
                hold = std::max(hold, partial_suffix_len(buffer_, seq));
            }
            if (buffer_.size() > hold) {
                size_t emit_len = buffer_.size() - hold;
                out_events.push_back(StreamEvent{StreamEvent::Kind::ThinkingDelta, buffer_.substr(0, emit_len), {}, {}, {}});
                buffer_.erase(0, emit_len);
            }
            return;
        }

        if (in_tool_call_) {
            size_t end_pos = buffer_.find(kCallEnd);
            if (end_pos != std::string::npos) {
                tool_buffer_.append(buffer_.substr(0, end_pos));
                buffer_.erase(0, end_pos + kCallEnd.size());
                // Skip leading whitespace between consecutive tool calls
                size_t ws = 0;
                while (ws < buffer_.size() && (buffer_[ws] == '\n' || buffer_[ws] == '\r' || buffer_[ws] == ' ')) {
                    ++ws;
                }
                if (ws > 0 && (buffer_.compare(ws, kCallStart.size(), kCallStart) == 0 ||
                               (ws == buffer_.size() && !final_flush))) {
                    buffer_.erase(0, ws);
                }
                parse_and_emit_tool_call(tool_buffer_, out_events);
                tool_buffer_.clear();
                in_tool_call_ = false;
                continue;
            }
            if (final_flush) {
                tool_buffer_.append(buffer_);
                buffer_.clear();
                if (!trim(tool_buffer_).empty()) {
                    parse_and_emit_tool_call(tool_buffer_, out_events);
                }
                tool_buffer_.clear();
                in_tool_call_ = false;
                return;
            }
            size_t hold = partial_suffix_len(buffer_, kCallEnd);
            if (buffer_.size() > hold) {
                tool_buffer_.append(buffer_.substr(0, buffer_.size() - hold));
                buffer_.erase(0, buffer_.size() - hold);
            }
            return;
        }

        // Regular text mode (watch for <tool_call> when tools are enabled)
        if (strip_leading_nl_) {
            size_t nl_skip = 0;
            while (nl_skip < buffer_.size() && (buffer_[nl_skip] == '\n' || buffer_[nl_skip] == '\r')) {
                ++nl_skip;
            }
            if (nl_skip > 0) buffer_.erase(0, nl_skip);
            if (!buffer_.empty()) strip_leading_nl_ = false;
            else return;
        }
        if (!tools_.empty()) {
            size_t start_pos = buffer_.find(kCallStart);
            if (start_pos != std::string::npos) {
                std::string before = buffer_.substr(0, start_pos);
                // Strip trailing newlines immediately before <tool_call>
                while (!before.empty() && (before.back() == '\n' || before.back() == '\r')) {
                    before.pop_back();
                }
                if (!before.empty()) {
                    out_events.push_back(StreamEvent{StreamEvent::Kind::TextDelta, std::move(before), {}, {}, {}});
                }
                buffer_.erase(0, start_pos + kCallStart.size());
                in_tool_call_ = true;
                tool_buffer_.clear();
                continue;
            }
        }

        if (final_flush) {
            if (!buffer_.empty()) {
                out_events.push_back(StreamEvent{StreamEvent::Kind::TextDelta, std::move(buffer_), {}, {}, {}});
                buffer_.clear();
            }
            return;
        }

        size_t hold = tools_.empty() ? 0 : partial_suffix_len(buffer_, kCallStart);
        for (const auto& seq : stop_sequences_) {
            hold = std::max(hold, partial_suffix_len(buffer_, seq));
        }
        if (buffer_.size() > hold) {
            size_t emit_len = buffer_.size() - hold;
            out_events.push_back(StreamEvent{StreamEvent::Kind::TextDelta, buffer_.substr(0, emit_len), {}, {}, {}});
            buffer_.erase(0, emit_len);
        }
        return;
    }
}

Json Qwen4StreamParser::coerce_param_value(const std::string& tool_name,
                                           const std::string& param_name,
                                           std::string_view raw_value) const {
    std::string expected_type;
    for (const auto& t : tools_) {
        if (t.name == tool_name) {
            for (const auto& p : t.params) {
                if (p.name == param_name) {
                    expected_type = p.type;
                    break;
                }
            }
            break;
        }
    }

    if (expected_type == "string") {
        return Json(std::string(raw_value));
    }

    std::string trimmed = trim(raw_value);
    if (expected_type == "integer" || expected_type == "number" ||
        expected_type == "boolean" || expected_type == "array" || expected_type == "object") {
        Json parsed;
        if (try_parse_json(trimmed, parsed, nullptr)) {
            return parsed;
        }
    }

    // If schema type is unspecified, try JSON for obvious structured values / literals.
    if (expected_type.empty() && !trimmed.empty()) {
        char c = trimmed[0];
        if (c == '{' || c == '[' || trimmed == "true" || trimmed == "false" || trimmed == "null") {
            Json parsed;
            if (try_parse_json(trimmed, parsed, nullptr)) {
                return parsed;
            }
        }
    }
    return Json(std::string(raw_value));
}

void Qwen4StreamParser::parse_and_emit_tool_call(std::string_view body, std::vector<StreamEvent>& out_events) {
    // Primary Qwen4 XML format: <function=NAME>\n<parameter=K>\nV\n</parameter>\n</function>
    size_t fn_pos = body.find(kFuncStart);
    if (fn_pos != std::string_view::npos) {
        size_t name_start = fn_pos + kFuncStart.size();
        size_t gt = body.find('>', name_start);
        if (gt == std::string_view::npos) return;
        std::string fn_name = trim(body.substr(name_start, gt - name_start));
        size_t pos = gt + 1;
        size_t fn_end = body.rfind(kFuncEnd);
        if (fn_end == std::string_view::npos || fn_end < pos) fn_end = body.size();

        Json input = Json::object();
        while (pos < fn_end) {
            size_t p_open = body.find(kParamStart, pos);
            if (p_open == std::string_view::npos || p_open >= fn_end) break;
            size_t p_name_start = p_open + kParamStart.size();
            size_t p_gt = body.find('>', p_name_start);
            if (p_gt == std::string_view::npos || p_gt >= fn_end) break;
            std::string param_name = trim(body.substr(p_name_start, p_gt - p_name_start));
            size_t val_start = p_gt + 1;
            if (val_start < fn_end && body[val_start] == '\n') ++val_start;
            size_t p_close = body.find(kParamEnd, val_start);
            if (p_close == std::string_view::npos || p_close > fn_end) p_close = fn_end;
            size_t val_end = p_close;
            if (val_end > val_start && body[val_end - 1] == '\n') --val_end;
            std::string_view raw_val = body.substr(val_start, val_end - val_start);
            input[param_name] = coerce_param_value(fn_name, param_name, raw_val);
            pos = p_close + kParamEnd.size();
        }

        saw_tool_call_ = true;
        StreamEvent ev;
        ev.kind = StreamEvent::Kind::ToolCall;
        ev.tool_id = "toolu_" + random_hex(12);
        ev.tool_name = std::move(fn_name);
        ev.tool_input = std::move(input);
        out_events.push_back(std::move(ev));
        return;
    }

    // Fallback JSON format: {"name": "...", "arguments": {...}}
    Json parsed;
    if (try_parse_json(trim(body), parsed, nullptr) && parsed.is_object()) {
        std::string name = parsed.at("name").as_string();
        if (!name.empty()) {
            Json args = parsed.contains("arguments") ? parsed.at("arguments") : Json::object();
            if (args.is_string()) {
                Json arg_obj;
                if (try_parse_json(args.as_string(), arg_obj, nullptr) && arg_obj.is_object()) {
                    args = std::move(arg_obj);
                }
            }
            if (!args.is_object()) args = Json::object();
            saw_tool_call_ = true;
            StreamEvent ev;
            ev.kind = StreamEvent::Kind::ToolCall;
            ev.tool_id = "toolu_" + random_hex(12);
            ev.tool_name = std::move(name);
            ev.tool_input = std::move(args);
            out_events.push_back(std::move(ev));
        }
    }
}

}  // namespace qwen4
