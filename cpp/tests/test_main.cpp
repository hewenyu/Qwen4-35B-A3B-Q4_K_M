#include <arpa/inet.h>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#include "qwen4/basalt_engine.hpp"
#include "qwen4/basalt_pack.hpp"
#include "qwen4/http_server.hpp"
#include "qwen4/json.hpp"
#include "qwen4/presets.hpp"
#include "qwen4/qwen4_protocol.hpp"
#include "qwen4/sha256.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                        \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "[FAIL] " << __func__ << ":" << __LINE__ << " -> " << (msg) << "\n";  \
            ++g_failures;                                                                       \
            return;                                                                             \
        }                                                                                       \
    } while (0)

void write_u32_le(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
    buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void write_u64_le(std::vector<uint8_t>& buf, size_t off, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        buf[off + static_cast<size_t>(i)] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

void write_synthetic_pack(const std::filesystem::path& path, bool corrupt_sha = false) {
    qwen4::Json meta = qwen4::Json::object();
    meta["name"] = "Qwen4-35B-A3B";
    qwen4::Json kv = qwen4::Json::object();
    kv["general.architecture"] = "qwen4exp";
    meta["gguf_kv"] = std::move(kv);
    std::string meta_bytes = meta.dump();

    const std::string sp = "\xC4\xA0";
    const std::string nl = "\xC4\x8A";
    qwen4::Json vocab = qwen4::Json::object();
    vocab["Think"] = 1;
    vocab["ing"] = 2;
    vocab["</think>"] = 3;
    vocab[nl + nl] = 4;
    vocab["Hello" + sp] = 5;
    vocab["世界"] = 6;
    vocab["<tool_call>"] = 7;
    vocab[nl + "<function=get_weather>" + nl + "<parameter=city>" + nl + "Tokyo" + nl + "</parameter>" +
          nl + "<parameter=days>" + nl + "3" + nl + "</parameter>" + nl + "</function>" + nl] = 8;
    vocab["</tool_call>"] = 9;
    vocab["END"] = 10;
    vocab["<|im_end|>"] = 11;
    std::string vocab_bytes = vocab.dump();

    qwen4::Json types = qwen4::Json::array();
    for (int i = 0; i <= 11; ++i) {
        types.push_back((i == 3 || i == 7 || i == 9 || i == 11) ? 3 : 1);
    }
    std::string types_bytes = types.dump();
    std::string dflash_bytes = "DFLASH2_TEST";

    struct Sec {
        std::string name;
        std::string data;
    };
    std::vector<Sec> secs = {
        {"meta", meta_bytes},
        {"tokenizer/vocab.json", vocab_bytes},
        {"tokenizer/token_type.json", types_bytes},
        {"dflash2/data", dflash_bytes},
    };

    constexpr size_t kHeaderArea = 64 * 1024;
    std::vector<uint8_t> file_buf(kHeaderArea, 0);
    std::memcpy(file_buf.data(), "BASALTMF", 8);
    write_u32_le(file_buf, 8, 2);
    write_u32_le(file_buf, 12, static_cast<uint32_t>(secs.size()));

    size_t cursor = kHeaderArea;
    for (size_t i = 0; i < secs.size(); ++i) {
        const auto& s = secs[i];
        size_t entry_off = 64 + i * 128;
        std::memcpy(file_buf.data() + entry_off, s.name.data(), std::min<size_t>(63, s.name.size()));
        write_u64_le(file_buf, entry_off + 64, cursor);
        write_u64_le(file_buf, entry_off + 72, s.data.size());
        auto hash = qwen4::sha256_bytes(s.data);
        if (corrupt_sha && s.name == "meta") hash[0] ^= 0xFF;
        std::memcpy(file_buf.data() + entry_off + 80, hash.data(), 32);
        file_buf.insert(file_buf.end(), s.data.begin(), s.data.end());
        cursor += s.data.size();
    }

    std::ofstream fh(path, std::ios::binary | std::ios::trunc);
    fh.write(reinterpret_cast<const char*>(file_buf.data()), static_cast<std::streamsize>(file_buf.size()));
}

struct HttpResp {
    int status = 0;
    std::string body;
};

HttpResp http_call(int port,
                   const std::string& method,
                   const std::string& path,
                   const std::string& body = "",
                   const std::string& api_key = "") {
    HttpResp r;
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return r;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return r;
    }

    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: 127.0.0.1:" << port << "\r\n"
        << "Content-Type: application/json\r\n"
        << "anthropic-version: 2023-06-01\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n";
    if (!api_key.empty()) {
        req << "x-api-key: " << api_key << "\r\n";
    }
    req << "\r\n" << body;
    std::string wire = req.str();
    ::send(fd, wire.data(), wire.size(), 0);

    std::string raw;
    char buf[4096];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);

    auto hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return r;
    std::string hdr = raw.substr(0, hdr_end);
    auto sp1 = hdr.find(' ');
    if (sp1 != std::string::npos) r.status = std::atoi(hdr.c_str() + sp1 + 1);
    r.body = raw.substr(hdr_end + 4);
    return r;
}

void test_json_and_sha256() {
    auto j = qwen4::parse_json(R"({"hello":"世界\n\"ok\"","n":42,"f":3.5,"arr":[true,false,null]})");
    CHECK(j.at("hello").as_string() == "世界\n\"ok\"", "UTF-8 & escape decode");
    CHECK(j.at("n").as_int() == 42, "int parse");
    CHECK(j.at("arr").size() == 3, "array size");

    std::string digest = qwen4::sha256_hex("abc");
    CHECK(digest == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 test vector");
    std::cout << "[PASS] test_json_and_sha256\n";
}

void test_basalt_pack_validation_and_decoder() {
    auto tmp_dir = std::filesystem::temp_directory_path() / ("qwen4_test_" + qwen4::random_hex(4));
    std::filesystem::create_directories(tmp_dir);
    auto good_pack = tmp_dir / "good.basalt";
    auto bad_pack = tmp_dir / "bad.basalt";
    write_synthetic_pack(good_pack, false);
    write_synthetic_pack(bad_pack, true);

    auto info = qwen4::inspect_basalt_pack(good_pack);
    CHECK(info.version == 2, "BASALTMF version 2");
    CHECK(info.architecture == "qwen4exp", "qwen4exp arch");
    CHECK(info.has_dflash2 && info.has_tokenizer, "dflash2 + tokenizer flags");

    bool caught = false;
    try {
        qwen4::inspect_basalt_pack(bad_pack);
    } catch (const qwen4::PackValidationError&) {
        caught = true;
    }
    CHECK(caught, "corrupt meta SHA-256 must fail loudly");

    qwen4::TokenDecoder dec;
    std::string err;
    CHECK(dec.load_from_pack(info, &err), "load TokenDecoder from pack: " + err);
    qwen4::TokenDecoder::StreamDecoder sd{&dec, {}};
    std::string out = sd.push_token(5) + sd.push_token(6) + sd.push_token(11);
    CHECK(out == "Hello 世界", "BPE space unspell + Chinese + control skip, got: " + out);

    std::filesystem::remove_all(tmp_dir);
    std::cout << "[PASS] test_basalt_pack_validation_and_decoder\n";
}

void test_presets_and_validation() {
    qwen4::HardwareInfo l4{"NVIDIA L4", 23034, 53000, 1};
    auto p = qwen4::select_preset("auto", l4);
    CHECK(p.name == "l4-24g", "auto-select l4-24g");

    qwen4::EngineLaunchOptions opts;
    opts.parallel_slots = 4;
    opts.kv_mode = "k8v4";
    bool rejected = false;
    try {
        qwen4::build_basalt_serve_args(opts, p, false);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    CHECK(rejected, "parallel > 1 with k8v4 must fail loudly");

    opts.kv_mode = "int8";
    auto args = qwen4::build_basalt_serve_args(opts, p, false);
    bool has_batch = false;
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == "--batch" && args[i + 1] == "4") has_batch = true;
    }
    CHECK(has_batch, "parallel=4 emits --batch 4 with --kv int8");
    std::cout << "[PASS] test_presets_and_validation\n";
}

void test_qwen4_protocol_and_stream_parser() {
    auto req = qwen4::parse_json(R"({
        "model": "Qwen4-35B-A3B",
        "max_tokens": 512,
        "system": "You are a helpful coding assistant.",
        "thinking": {"type": "enabled", "budget_tokens": 4096},
        "tools": [{
            "name": "get_weather",
            "description": "Fetch weather",
            "input_schema": {
                "type": "object",
                "properties": {
                    "city": {"type": "string"},
                    "days": {"type": "integer"}
                },
                "required": ["city"]
            }
        }],
        "messages": [{"role": "user", "content": "Weather in Tokyo?"}]
    })");

    auto rendered = qwen4::render_anthropic_to_qwen4(req);
    CHECK(rendered.thinking_enabled, "thinking enabled");
    CHECK(rendered.text.find("<tools>") != std::string::npos, "tools block present");
    CHECK(rendered.text.find("<|im_start|>assistant\n<think>\n") != std::string::npos, "assistant think opener");

    const std::string sim =
        "Let me check.\n</think>\n\nSure!\n<tool_call>\n<function=get_weather>\n"
        "<parameter=city>\nTokyo\n</parameter>\n<parameter=days>\n3\n</parameter>\n"
        "</function>\n</tool_call>";
    qwen4::Qwen4StreamParser parser(true, rendered.tools, {});
    std::vector<qwen4::StreamEvent> events;
    for (char c : sim) {
        parser.feed(std::string_view(&c, 1), events);
    }
    parser.finish(events);

    std::string thinking, text;
    std::vector<qwen4::StreamEvent> calls;
    for (const auto& ev : events) {
        if (ev.kind == qwen4::StreamEvent::Kind::ThinkingDelta) thinking += ev.text;
        else if (ev.kind == qwen4::StreamEvent::Kind::TextDelta) text += ev.text;
        else if (ev.kind == qwen4::StreamEvent::Kind::ToolCall) calls.push_back(ev);
    }
    CHECK(thinking == "Let me check.\n", "thinking extracted cleanly, got: " + thinking);
    CHECK(text == "Sure!" || text == "Sure!\n", "text extracted cleanly without tag leaks, got: " + text);
    CHECK(calls.size() == 1, "one tool_use emitted");
    CHECK(calls[0].tool_name == "get_weather", "tool name matches");
    CHECK(calls[0].tool_input.at("city").as_string() == "Tokyo", "string param matches");
    CHECK(calls[0].tool_input.at("days").as_int() == 3, "integer param coerced to JSON int");
    std::cout << "[PASS] test_qwen4_protocol_and_stream_parser\n";
}

void test_end_to_end_upstream_anthropic_node() {
    auto tmp_dir = std::filesystem::temp_directory_path() / ("qwen4_e2e_" + qwen4::random_hex(4));
    std::filesystem::create_directories(tmp_dir);
    auto pack_path = tmp_dir / "model.basalt";
    write_synthetic_pack(pack_path, false);

    qwen4::EngineLaunchOptions opts;
    opts.basalt_bin = QWEN4_MOCK_BASALT_PATH;
    opts.model_path = pack_path.string();
    opts.parallel_slots = 2;
    opts.kv_mode = "int8";
    opts.expert_profile_path.clear();
    auto preset = qwen4::select_preset("l4-24g", std::nullopt);
    auto eng = std::make_shared<qwen4::BasaltEngine>(opts, preset);
    std::string err;
    CHECK(eng->start(&err), "engine start: " + err);

    qwen4::GatewayServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.api_key = "sk-upstream-secret";
    qwen4::HttpServer srv(cfg, eng);
    CHECK(srv.start(&err), "server start: " + err);
    const int port = srv.bound_port();

    auto r401 = http_call(port, "POST", "/v1/messages",
                          R"({"model":"Qwen4-35B-A3B","max_tokens":32,"messages":[{"role":"user","content":"hi"}]})");
    CHECK(r401.status == 401, "missing API key must return 401, got " + std::to_string(r401.status));

    auto r_tool = http_call(port, "POST", "/v1/messages",
                            R"({"model":"Qwen4-35B-A3B","max_tokens":128,"thinking":{"type":"enabled","budget_tokens":1024},)"
                            R"("tools":[{"name":"get_weather","description":"w","input_schema":{"type":"object","properties":{"city":{"type":"string"},"days":{"type":"integer"}}}}],)"
                            R"("messages":[{"role":"user","content":"TRIGGER_TOOL"}]})",
                            "sk-upstream-secret");
    CHECK(r_tool.status == 200, "tool request 200");
    auto tj = qwen4::parse_json(r_tool.body);
    CHECK(tj.at("stop_reason").as_string() == "tool_use", "stop_reason == tool_use");
    CHECK(tj.at("content").size() == 2, "thinking + tool_use blocks");
    CHECK(tj.at("content").as_array()[1].at("input").at("days").as_int() == 3, "tool input integer coerced");

    auto r_sse = http_call(port, "POST", "/v1/messages",
                           R"({"model":"Qwen4-35B-A3B","max_tokens":128,"stream":true,"thinking":{"type":"enabled"},)"
                           R"("messages":[{"role":"user","content":"TRIGGER_THINK"}]})",
                           "sk-upstream-secret");
    CHECK(r_sse.status == 200, "SSE streaming 200");
    CHECK(r_sse.body.find("event: message_start") != std::string::npos, "SSE has message_start");
    CHECK(r_sse.body.find("thinking_delta") != std::string::npos, "SSE has thinking_delta");
    CHECK(r_sse.body.find("text_delta") != std::string::npos, "SSE has text_delta");
    CHECK(r_sse.body.find("event: message_stop") != std::string::npos, "SSE has message_stop");

    auto r_cnt = http_call(port, "POST", "/v1/messages/count_tokens",
                           R"({"model":"Qwen4-35B-A3B","messages":[{"role":"user","content":"hello world"}]})",
                           "sk-upstream-secret");
    CHECK(r_cnt.status == 200, "count_tokens 200");
    CHECK(qwen4::parse_json(r_cnt.body).at("input_tokens").as_int() > 0, "input_tokens > 0");

    srv.stop();
    eng->stop();
    std::filesystem::remove_all(tmp_dir);
    std::cout << "[PASS] test_end_to_end_upstream_anthropic_node\n";
}

}  // namespace

int main() {
    test_json_and_sha256();
    test_basalt_pack_validation_and_decoder();
    test_presets_and_validation();
    test_qwen4_protocol_and_stream_parser();
    test_end_to_end_upstream_anthropic_node();
    if (g_failures > 0) {
        std::cerr << g_failures << " test(s) FAILED\n";
        return 1;
    }
    std::cout << "ALL C++20 TESTS PASSED\n";
    return 0;
}
