#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "qwen4/basalt_engine.hpp"
#include "qwen4/basalt_pack.hpp"
#include "qwen4/http_server.hpp"
#include "qwen4/json.hpp"
#include "qwen4/model_downloader.hpp"
#include "qwen4/presets.hpp"
#include "qwen4/qwen4_protocol.hpp"
#include "qwen4/sha256.hpp"
#include "qwen4/video_guard.hpp"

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

std::string gpt2_byte_key(int b) {
    uint32_t next = 256;
    uint32_t cp = 0;
    for (int i = 0; i < 256; ++i) {
        const bool plain = (i >= 33 && i <= 126) || (i >= 161 && i <= 172) || (i >= 174 && i <= 255);
        uint32_t cur = plain ? static_cast<uint32_t>(i) : next++;
        if (i == b) {
            cp = cur;
            break;
        }
    }
    std::string out;
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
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
    vocab["<|vision_start|>"] = 12;
    vocab["<|image_pad|>"] = 13;
    vocab["<|vision_end|>"] = 14;
    vocab["<|im_start|>"] = 15;
    vocab["<|video_pad|>"] = 16;
    for (int b = 0; b < 256; ++b) {
        vocab[gpt2_byte_key(b)] = 17 + b;
    }
    std::string vocab_bytes = vocab.dump();

    qwen4::Json types = qwen4::Json::array();
    for (int i = 0; i < 17 + 256; ++i) {
        const bool is_ctrl = (i == 3 || i == 7 || i == 9 || (i >= 11 && i <= 16));
        types.push_back(is_ctrl ? 3 : 1);
    }
    std::string types_bytes = types.dump();
    std::string merges_bytes;
    std::string dflash_bytes = "DFLASH2_TEST";
    std::string mmproj_bytes = "MMPROJ_TEST";

    struct Sec {
        std::string name;
        std::string data;
    };
    std::vector<Sec> secs = {
        {"meta", meta_bytes},
        {"tokenizer/vocab.json", vocab_bytes},
        {"tokenizer/merges.txt", merges_bytes},
        {"tokenizer/token_type.json", types_bytes},
        {"dflash2/data", dflash_bytes},
        {"vision/mmproj", mmproj_bytes},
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
                   const std::string& api_key = "",
                   const std::string& content_type = "application/json",
                   const std::string& origin = "") {
    HttpResp r;
#ifdef _WIN32
    static struct WsaOnce {
        WsaOnce() {
            WSADATA w{};
            WSAStartup(MAKEWORD(2, 2), &w);
        }
    } wsa;
    SOCKET fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET) return r;
    auto close_it = [&] { ::closesocket(fd); };
#else
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return r;
    auto close_it = [&] { ::close(fd); };
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close_it();
        return r;
    }

    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: 127.0.0.1:" << port << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "anthropic-version: 2023-06-01\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n";
    if (!api_key.empty()) {
        req << "x-api-key: " << api_key << "\r\n";
    }
    if (!origin.empty()) {
        req << "Origin: " << origin << "\r\n";
    }
    req << "\r\n" << body;
    std::string wire = req.str();
#ifdef _WIN32
    ::send(fd, wire.data(), static_cast<int>(wire.size()), 0);
#else
    ::send(fd, wire.data(), wire.size(), 0);
#endif

    std::string raw;
    char buf[4096];
    for (;;) {
#ifdef _WIN32
        int n = ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
#else
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
#endif
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
    close_it();

    auto hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return r;
    std::string hdr = raw.substr(0, hdr_end);
    auto sp1 = hdr.find(' ');
    if (sp1 != std::string::npos) r.status = std::atoi(hdr.c_str() + sp1 + 1);
    r.body = raw.substr(hdr_end + 4);
    return r;
}

std::vector<uint8_t> make_mp4_box(const char tag[4], const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out(8 + payload.size(), 0);
    const uint32_t sz = static_cast<uint32_t>(out.size());
    out[0] = static_cast<uint8_t>((sz >> 24) & 0xFF);
    out[1] = static_cast<uint8_t>((sz >> 16) & 0xFF);
    out[2] = static_cast<uint8_t>((sz >> 8) & 0xFF);
    out[3] = static_cast<uint8_t>(sz & 0xFF);
    std::memcpy(out.data() + 4, tag, 4);
    if (!payload.empty()) std::memcpy(out.data() + 8, payload.data(), payload.size());
    return out;
}

void push_be32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

void push_be16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

std::vector<uint8_t> build_synthetic_mp4(int width, int height, double fps, double duration_s) {
    std::vector<uint8_t> ftyp_body = {'i', 's', 'o', 'm', 0, 0, 2, 0, 'i', 's', 'o', 'm'};
    auto ftyp = make_mp4_box("ftyp", ftyp_body);

    const uint32_t timescale = 60000;
    const uint32_t dur_ticks = static_cast<uint32_t>(duration_s * timescale);
    const uint32_t sample_delta = static_cast<uint32_t>(timescale / fps);
    const uint32_t sample_count = std::max<uint32_t>(1, dur_ticks / std::max<uint32_t>(1, sample_delta));

    std::vector<uint8_t> mvhd_body(24, 0);
    mvhd_body[12] = static_cast<uint8_t>((timescale >> 24) & 0xFF);
    mvhd_body[13] = static_cast<uint8_t>((timescale >> 16) & 0xFF);
    mvhd_body[14] = static_cast<uint8_t>((timescale >> 8) & 0xFF);
    mvhd_body[15] = static_cast<uint8_t>(timescale & 0xFF);
    mvhd_body[16] = static_cast<uint8_t>((dur_ticks >> 24) & 0xFF);
    mvhd_body[17] = static_cast<uint8_t>((dur_ticks >> 16) & 0xFF);
    mvhd_body[18] = static_cast<uint8_t>((dur_ticks >> 8) & 0xFF);
    mvhd_body[19] = static_cast<uint8_t>(dur_ticks & 0xFF);
    auto mvhd = make_mp4_box("mvhd", mvhd_body);

    std::vector<uint8_t> tkhd_body(84, 0);
    const uint32_t w16 = static_cast<uint32_t>(width) << 16;
    const uint32_t h16 = static_cast<uint32_t>(height) << 16;
    tkhd_body[76] = static_cast<uint8_t>((w16 >> 24) & 0xFF);
    tkhd_body[77] = static_cast<uint8_t>((w16 >> 16) & 0xFF);
    tkhd_body[80] = static_cast<uint8_t>((h16 >> 24) & 0xFF);
    tkhd_body[81] = static_cast<uint8_t>((h16 >> 16) & 0xFF);
    auto tkhd = make_mp4_box("tkhd", tkhd_body);

    std::vector<uint8_t> hdlr_body(24, 0);
    std::memcpy(hdlr_body.data() + 8, "vide", 4);
    auto hdlr = make_mp4_box("hdlr", hdlr_body);

    auto mdhd = make_mp4_box("mdhd", mvhd_body);

    std::vector<uint8_t> stsd_body;
    push_be32(stsd_body, 0);
    push_be32(stsd_body, 1);
    std::vector<uint8_t> entry(78, 0);
    const uint32_t entry_sz = static_cast<uint32_t>(entry.size());
    entry[0] = static_cast<uint8_t>((entry_sz >> 24) & 0xFF);
    entry[1] = static_cast<uint8_t>((entry_sz >> 16) & 0xFF);
    entry[2] = static_cast<uint8_t>((entry_sz >> 8) & 0xFF);
    entry[3] = static_cast<uint8_t>(entry_sz & 0xFF);
    std::memcpy(entry.data() + 4, "avc1", 4);
    entry[32] = static_cast<uint8_t>((width >> 8) & 0xFF);
    entry[33] = static_cast<uint8_t>(width & 0xFF);
    entry[34] = static_cast<uint8_t>((height >> 8) & 0xFF);
    entry[35] = static_cast<uint8_t>(height & 0xFF);
    stsd_body.insert(stsd_body.end(), entry.begin(), entry.end());
    auto stsd = make_mp4_box("stsd", stsd_body);

    std::vector<uint8_t> stts_body;
    push_be32(stts_body, 0);
    push_be32(stts_body, 1);
    push_be32(stts_body, sample_count);
    push_be32(stts_body, sample_delta);
    auto stts = make_mp4_box("stts", stts_body);

    std::vector<uint8_t> stbl_body;
    stbl_body.insert(stbl_body.end(), stsd.begin(), stsd.end());
    stbl_body.insert(stbl_body.end(), stts.begin(), stts.end());
    auto stbl = make_mp4_box("stbl", stbl_body);
    auto minf = make_mp4_box("minf", stbl);

    std::vector<uint8_t> mdia_body;
    mdia_body.insert(mdia_body.end(), mdhd.begin(), mdhd.end());
    mdia_body.insert(mdia_body.end(), hdlr.begin(), hdlr.end());
    mdia_body.insert(mdia_body.end(), minf.begin(), minf.end());
    auto mdia = make_mp4_box("mdia", mdia_body);

    std::vector<uint8_t> trak_body;
    trak_body.insert(trak_body.end(), tkhd.begin(), tkhd.end());
    trak_body.insert(trak_body.end(), mdia.begin(), mdia.end());
    auto trak = make_mp4_box("trak", trak_body);

    std::vector<uint8_t> moov_body;
    moov_body.insert(moov_body.end(), mvhd.begin(), mvhd.end());
    moov_body.insert(moov_body.end(), trak.begin(), trak.end());
    auto moov = make_mp4_box("moov", moov_body);

    std::vector<uint8_t> file;
    file.insert(file.end(), ftyp.begin(), ftyp.end());
    file.insert(file.end(), moov.begin(), moov.end());
    return file;
}

std::vector<uint8_t> make_ebml_elem(std::initializer_list<uint8_t> id, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> out(id);
    const size_t n = body.size();
    if (n < 127) {
        out.push_back(static_cast<uint8_t>(0x80 | n));
    } else {
        out.push_back(static_cast<uint8_t>(0x40 | ((n >> 8) & 0x3F)));
        out.push_back(static_cast<uint8_t>(n & 0xFF));
    }
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

std::vector<uint8_t> build_synthetic_webm(int width, int height, double fps) {
    auto ebml = make_ebml_elem({0x1A, 0x45, 0xDF, 0xA3}, {});
    std::vector<uint8_t> w_bytes;
    push_be16(w_bytes, static_cast<uint16_t>(width));
    std::vector<uint8_t> h_bytes;
    push_be16(h_bytes, static_cast<uint16_t>(height));
    auto pw = make_ebml_elem({0xB0}, w_bytes);
    auto ph = make_ebml_elem({0xBA}, h_bytes);
    std::vector<uint8_t> vbody;
    vbody.insert(vbody.end(), pw.begin(), pw.end());
    vbody.insert(vbody.end(), ph.begin(), ph.end());
    auto vid = make_ebml_elem({0xE0}, vbody);

    auto ttype = make_ebml_elem({0x83}, {1});
    const uint32_t ns = static_cast<uint32_t>(1e9 / fps);
    std::vector<uint8_t> dur_bytes;
    push_be32(dur_bytes, ns);
    auto def_dur = make_ebml_elem({0x23, 0xE3, 0x83}, dur_bytes);

    std::vector<uint8_t> tbody;
    tbody.insert(tbody.end(), ttype.begin(), ttype.end());
    tbody.insert(tbody.end(), def_dur.begin(), def_dur.end());
    tbody.insert(tbody.end(), vid.begin(), vid.end());
    auto tentry = make_ebml_elem({0xAE}, tbody);
    auto tracks = make_ebml_elem({0x16, 0x54, 0xAE, 0x6B}, tentry);
    auto seg = make_ebml_elem({0x18, 0x53, 0x80, 0x67}, tracks);

    std::vector<uint8_t> out;
    out.insert(out.end(), ebml.begin(), ebml.end());
    out.insert(out.end(), seg.begin(), seg.end());
    return out;
}

std::string encode_base64(const std::vector<uint8_t>& bytes) {
    static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t a = bytes[i];
        const uint32_t b = (i + 1 < bytes.size()) ? bytes[i + 1] : 0;
        const uint32_t c = (i + 2 < bytes.size()) ? bytes[i + 2] : 0;
        const uint32_t t = (a << 16) | (b << 8) | c;
        out.push_back(kTbl[(t >> 18) & 63]);
        out.push_back(kTbl[(t >> 12) & 63]);
        out.push_back(i + 1 < bytes.size() ? kTbl[(t >> 6) & 63] : '=');
        out.push_back(i + 2 < bytes.size() ? kTbl[t & 63] : '=');
    }
    return out;
}

void test_video_policy_guard() {
    qwen4::VideoPolicy pol;
    std::string err;
    qwen4::VideoProbeResult probe;

    CHECK(qwen4::validate_video_policy(build_synthetic_mp4(1920, 1080, 30.0, 120.0), pol, &probe, &err),
          "1080p30 landscape must pass: " + err);
    CHECK(probe.parsed && probe.width == 1920 && probe.height == 1080 && probe.fps > 29.5 && probe.fps < 30.5,
          "MP4 probe extracted exact 1080p30 metadata");

    CHECK(qwen4::validate_video_policy(build_synthetic_mp4(1080, 1920, 60.0, 300.0), pol, &probe, &err),
          "1080p60 portrait phone video must pass: " + err);

    CHECK(!qwen4::validate_video_policy(build_synthetic_mp4(3840, 2160, 30.0, 30.0), pol, &probe, &err),
          "4K 3840x2160 must be rejected");
    CHECK(err.find("3840x2160") != std::string::npos, "4K rejection mentions resolution");

    CHECK(!qwen4::validate_video_policy(build_synthetic_mp4(2560, 1440, 30.0, 30.0), pol, &probe, &err),
          "1440p 2560x1440 must be rejected");

    CHECK(!qwen4::validate_video_policy(build_synthetic_mp4(1920, 1080, 120.0, 30.0), pol, &probe, &err),
          "1080p120 high-FPS must be rejected");
    CHECK(err.find("120.00 fps") != std::string::npos, "120fps rejection mentions frame rate");

    CHECK(!qwen4::validate_video_policy(build_synthetic_mp4(1280, 720, 240.0, 10.0), pol, &probe, &err),
          "720p240 high-FPS must be rejected");

    CHECK(!qwen4::validate_video_policy(build_synthetic_mp4(1920, 1080, 30.0, 660.0), pol, &probe, &err),
          "11-minute (>600s) video must be rejected");

    CHECK(qwen4::validate_video_policy(build_synthetic_webm(1920, 1080, 60.0), pol, &probe, &err),
          "WebM 1080p60 must pass: " + err);
    CHECK(!qwen4::validate_video_policy(build_synthetic_webm(3840, 2160, 60.0), pol, &probe, &err),
          "WebM 4K must be rejected");
    CHECK(!qwen4::validate_video_policy(build_synthetic_webm(1920, 1080, 120.0), pol, &probe, &err),
          "WebM 120fps must be rejected");

    std::cout << "[PASS] test_video_policy_guard\n";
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

    qwen4::HardwareInfo rtx4060ti{"NVIDIA GeForce RTX 4060 Ti", 16380, 32768, 1};
    auto p4060 = qwen4::select_preset("auto", rtx4060ti);
    CHECK(p4060.name == "rtx4060ti-16g", "auto-select rtx4060ti-16g, got: " + p4060.name);
    CHECK(p4060.kv_mode == "q4_0", "rtx4060ti-16g uses q4_0 KV");

    qwen4::DownloadRequest ms_req;
    ms_req.source = qwen4::DownloadSource::ModelScope;
    ms_req.repo = "owner/Qwen4-35B-A3B-Q4_K_M";
    ms_req.filename = "Qwen4-35B-A3B-Q4_K_M.basalt";
    CHECK(qwen4::parse_download_source("modelscope") == qwen4::DownloadSource::ModelScope, "parse modelscope");
    CHECK(!qwen4::parse_download_source("ftp").has_value(), "reject unknown download source");
    CHECK(qwen4::ModelDownloader::resolve_url(ms_req) ==
              "https://modelscope.cn/models/owner/Qwen4-35B-A3B-Q4_K_M/resolve/master/Qwen4-35B-A3B-Q4_K_M.basalt",
          "ModelScope resolve_url");

    qwen4::DownloadRequest hfm_req = ms_req;
    hfm_req.source = qwen4::DownloadSource::HfMirror;
    CHECK(qwen4::ModelDownloader::resolve_url(hfm_req) ==
              "https://hf-mirror.com/owner/Qwen4-35B-A3B-Q4_K_M/resolve/main/Qwen4-35B-A3B-Q4_K_M.basalt",
          "hf-mirror resolve_url");

    qwen4::DownloadRequest url_req;
    url_req.source = qwen4::DownloadSource::DirectUrl;
    url_req.direct_url = "https://example.com/model.basalt";
    CHECK(qwen4::ModelDownloader::resolve_url(url_req) == "https://example.com/model.basalt",
          "direct URL resolve_url");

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
    bool has_spec0 = false;
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == "--batch" && args[i + 1] == "4") has_batch = true;
        if (args[i] == "--spec" && args[i + 1] == "0") has_spec0 = true;
    }
    CHECK(has_batch, "parallel=4 emits --batch 4 with --kv int8");
    CHECK(has_spec0, "parallel=4 defaults to --spec 0 for DFlash2 packs");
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

    auto rendered = qwen4::render_anthropic_to_qwen4(req, "", qwen4::ThinkingMode::Auto);
    CHECK(rendered.thinking_enabled, "thinking enabled under auto");
    CHECK(rendered.text.find("<tools>") != std::string::npos, "tools block present");
    CHECK(rendered.text.find("<|im_start|>assistant\n<think>\n") != std::string::npos, "assistant think opener");

    CHECK(qwen4::parse_thinking_mode("off") == qwen4::ThinkingMode::Off, "parse off");
    CHECK(qwen4::parse_thinking_mode("auto") == qwen4::ThinkingMode::Auto, "parse auto");
    CHECK(qwen4::parse_thinking_mode("on") == qwen4::ThinkingMode::On, "parse on");
    CHECK(!qwen4::parse_thinking_mode("bogus").has_value(), "reject invalid thinking mode");

    auto adaptive_req = qwen4::parse_json(R"({
        "model": "Qwen4-35B-A3B",
        "max_tokens": 256,
        "thinking": {"type": "adaptive"},
        "messages": [{"role": "user", "content": "Write foo()."}]
    })");
    auto off_rendered = qwen4::render_anthropic_to_qwen4(adaptive_req, "", qwen4::ThinkingMode::Off);
    CHECK(!off_rendered.thinking_enabled, "ThinkingMode::Off overrides adaptive thinking");
    CHECK(off_rendered.text.find("<|im_start|>assistant\n<think>\n\n</think>\n\n") != std::string::npos,
          "ThinkingMode::Off closes empty think block");

    auto auto_adaptive = qwen4::render_anthropic_to_qwen4(adaptive_req, "", qwen4::ThinkingMode::Auto);
    CHECK(auto_adaptive.thinking_enabled, "ThinkingMode::Auto enables adaptive thinking");
    CHECK(auto_adaptive.text.find("Reasoning effort is set to low.") != std::string::npos,
          "ThinkingMode::Auto defaults adaptive without effort to low");

    auto plain_req = qwen4::parse_json(R"({
        "model": "Qwen4-35B-A3B",
        "max_tokens": 256,
        "messages": [{"role": "user", "content": "Hi"}]
    })");
    auto on_rendered = qwen4::render_anthropic_to_qwen4(plain_req, "", qwen4::ThinkingMode::On);
    CHECK(on_rendered.thinking_enabled, "ThinkingMode::On forces thinking on plain request");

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

    auto resp_req = qwen4::parse_json(R"({
        "model": "Qwen4-35B-A3B",
        "instructions": "Be concise.",
        "max_output_tokens": 512,
        "reasoning": {"effort": "high"},
        "tools": [
            {
                "type": "function",
                "name": "exec_command",
                "description": "Run shell",
                "parameters": {"type": "object", "properties": {"cmd": {"type": "string"}}, "required": ["cmd"]}
            },
            {
                "type": "custom",
                "name": "apply_patch",
                "description": "Apply unified patch",
                "format": {"type": "grammar", "syntax": "lark", "definition": "patch grammar"}
            }
        ],
        "input": [
            {"type": "message", "role": "developer", "content": [{"type": "input_text", "text": "Follow style."}]},
            {"type": "message", "role": "user", "content": [{"type": "input_text", "text": "Fix bug."}]},
            {"type": "reasoning", "summary": [{"type": "summary_text", "text": "Inspect file."}]},
            {"type": "function_call", "call_id": "call_1", "name": "exec_command", "arguments": "{\"cmd\":\"ls\"}"},
            {"type": "custom_tool_call", "call_id": "call_2", "name": "apply_patch", "input": "*** Begin Patch\n*** End Patch"},
            {"type": "function_call_output", "call_id": "call_1", "output": "main.cpp"},
            {"type": "custom_tool_call_output", "call_id": "call_2", "output": "Patched"}
        ]
    })");
    auto resp_off = qwen4::render_responses_to_qwen4(resp_req, "", qwen4::ThinkingMode::Off);
    CHECK(!resp_off.thinking_enabled, "Responses ThinkingMode::Off overrides reasoning.effort=high");
    CHECK(resp_off.tools.size() == 2 && !resp_off.tools[0].is_custom && resp_off.tools[1].is_custom,
          "Responses parses both function and custom tools");
    CHECK(resp_off.text.find("Be concise.\n\nFollow style.") != std::string::npos,
          "Responses merges instructions and developer message");
    CHECK(resp_off.text.find("<function=exec_command>\n<parameter=cmd>\nls\n</parameter>") != std::string::npos,
          "Responses renders function_call history");
    CHECK(resp_off.text.find("<function=apply_patch>\n<parameter=input>\n*** Begin Patch") != std::string::npos,
          "Responses renders custom_tool_call history");
    CHECK(resp_off.text.find("<tool_response>\nmain.cpp\n</tool_response>\n<tool_response>\nPatched\n</tool_response>") !=
              std::string::npos,
          "Responses groups consecutive tool outputs into one user turn");

    auto resp_auto = qwen4::render_responses_to_qwen4(resp_req, "", qwen4::ThinkingMode::Auto);
    CHECK(resp_auto.thinking_enabled, "Responses ThinkingMode::Auto honors reasoning.effort=high");
    CHECK(resp_auto.text.find("Reasoning effort is set to xhigh.") != std::string::npos,
          "Responses high effort maps to xhigh");

    std::cout << "[PASS] test_qwen4_protocol_and_stream_parser\n";
}

void test_end_to_end_upstream_anthropic_node() {
    auto tmp_dir = std::filesystem::temp_directory_path() / ("qwen4_e2e_" + qwen4::random_hex(4));
    std::filesystem::create_directories(tmp_dir);
    auto pack_path = tmp_dir / "model.basalt";
    write_synthetic_pack(pack_path, false);

    qwen4::EngineLaunchOptions opts;
    opts.basalt_bin = QWEN4_MOCK_BASALT_PATH;
    opts.worker_prefix_args = {"--basalt-worker"};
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
    CHECK(cfg.thinking_mode == qwen4::ThinkingMode::Off, "GatewayServerConfig defaults to ThinkingMode::Off");

    {
        qwen4::HttpServer off_srv(cfg, eng);
        CHECK(off_srv.start(&err), "default-off server start: " + err);
        const int off_port = off_srv.bound_port();
        auto r_st = http_call(off_port, "GET", "/v1/status", "", "sk-upstream-secret");
        CHECK(r_st.status == 200, "/v1/status 200");
        CHECK(qwen4::parse_json(r_st.body).at("thinking_mode").as_string() == "off",
              "/v1/status reports thinking_mode=off");
        auto r_no_think = http_call(
            off_port, "POST", "/v1/messages",
            R"({"model":"Qwen4-35B-A3B","max_tokens":128,"thinking":{"type":"adaptive"},)"
            R"("messages":[{"role":"user","content":"Hello"}]})",
            "sk-upstream-secret");
        CHECK(r_no_think.status == 200, "thinking_mode=off adaptive request 200");
        auto ntj = qwen4::parse_json(r_no_think.body);
        CHECK(ntj.at("content").size() == 1 && ntj.at("content").as_array()[0].at("type").as_string() == "text",
              "thinking_mode=off emits direct text without thinking block");

        auto r_resp_off = http_call(
            off_port, "POST", "/v1/responses",
            R"({"model":"Qwen4-35B-A3B","max_output_tokens":128,"reasoning":{"effort":"high"},"input":"Hello"})",
            "sk-upstream-secret");
        CHECK(r_resp_off.status == 200, "/v1/responses thinking_mode=off returns 200");
        auto rj = qwen4::parse_json(r_resp_off.body);
        CHECK(rj.at("object").as_string() == "response", "/v1/responses object == response");
        CHECK(rj.at("status").as_string() == "completed", "/v1/responses status == completed");
        CHECK(rj.at("output").size() == 1 && rj.at("output").as_array()[0].at("type").as_string() == "message",
              "/v1/responses thinking_mode=off emits message without reasoning");
        off_srv.stop();
    }

    cfg.thinking_mode = qwen4::ThinkingMode::Auto;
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
    CHECK(r_sse.body.find("signature_delta") != std::string::npos, "SSE has signature_delta for thinking");
    CHECK(r_sse.body.find("cache_creation_input_tokens") != std::string::npos, "SSE has cache_creation_input_tokens");
    CHECK(r_sse.body.find("text_delta") != std::string::npos, "SSE has text_delta");
    CHECK(r_sse.body.find("event: message_stop") != std::string::npos, "SSE has message_stop");

    // Serve mode defaults to enable_webui=false: control/UI routes must return 404.
    CHECK(http_call(port, "GET", "/").status == 404, "serve mode disables GET /");
    CHECK(http_call(port, "GET", "/api/ui/state", "", "sk-upstream-secret").status == 404,
          "serve mode disables /api/ui/state");
    CHECK(http_call(port, "POST", "/api/engine/stop", "{}", "sk-upstream-secret").status == 404,
          "serve mode disables /api/engine/stop");
    CHECK(http_call(port, "POST", "/api/download/start", "{}", "sk-upstream-secret").status == 404,
          "serve mode disables /api/download/start");

    auto r_cnt = http_call(port, "POST", "/v1/messages/count_tokens",
                           R"({"model":"Qwen4-35B-A3B","messages":[{"role":"user","content":"hello world"}]})",
                           "sk-upstream-secret");
    CHECK(r_cnt.status == 200, "count_tokens 200");
    CHECK(qwen4::parse_json(r_cnt.body).at("input_tokens").as_int() > 0, "input_tokens > 0");

    auto r_models = http_call(port, "GET", "/v1/models", "", "sk-upstream-secret");
    CHECK(r_models.status == 200, "/v1/models 200");
    auto mj = qwen4::parse_json(r_models.body);
    CHECK(mj.at("object").as_string() == "list", "/v1/models OpenAI list object");

    auto r_resp_401 = http_call(port, "POST", "/v1/responses",
                                R"({"model":"Qwen4-35B-A3B","input":"hi"})");
    CHECK(r_resp_401.status == 401, "/v1/responses missing API key returns 401");

    auto r_resp_tool = http_call(
        port, "POST", "/v1/responses",
        R"({"model":"Qwen4-35B-A3B","max_output_tokens":128,"reasoning":{"effort":"low"},)"
        R"("tools":[{"type":"function","name":"get_weather","description":"w","parameters":{"type":"object","properties":{"city":{"type":"string"},"days":{"type":"integer"}}}}],)"
        R"("input":"TRIGGER_TOOL"})",
        "sk-upstream-secret");
    CHECK(r_resp_tool.status == 200, "/v1/responses tool call 200");
    auto rtj = qwen4::parse_json(r_resp_tool.body);
    CHECK(rtj.at("status").as_string() == "completed", "/v1/responses tool status completed");
    CHECK(rtj.at("output").size() == 2, "/v1/responses reasoning + function_call items");
    CHECK(rtj.at("output").as_array()[1].at("type").as_string() == "function_call",
          "/v1/responses emits function_call item");
    auto fc_args = qwen4::parse_json(rtj.at("output").as_array()[1].at("arguments").as_string());
    CHECK(fc_args.at("city").as_string() == "Tokyo" && fc_args.at("days").as_int() == 3,
          "/v1/responses function_call arguments JSON valid");

    auto r_resp_sse = http_call(
        port, "POST", "/v1/responses",
        R"({"model":"Qwen4-35B-A3B","max_output_tokens":128,"stream":true,"reasoning":{"effort":"low"},"input":"TRIGGER_THINK"})",
        "sk-upstream-secret");
    CHECK(r_resp_sse.status == 200, "/v1/responses SSE 200");
    CHECK(r_resp_sse.body.find("event: response.created") != std::string::npos, "SSE response.created");
    CHECK(r_resp_sse.body.find("event: response.in_progress") != std::string::npos, "SSE response.in_progress");
    CHECK(r_resp_sse.body.find("event: response.reasoning_summary_text.delta") != std::string::npos,
          "SSE reasoning_summary_text.delta");
    CHECK(r_resp_sse.body.find("event: response.output_text.delta") != std::string::npos,
          "SSE output_text.delta");
    CHECK(r_resp_sse.body.find("event: response.output_item.done") != std::string::npos,
          "SSE output_item.done");
    CHECK(r_resp_sse.body.find("event: response.completed") != std::string::npos,
          "SSE response.completed");

    const std::string kTinyPngB64 =
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=";
    const std::string kTinyMp4B64 = "AAAAIGZ0eXBpc29tAAACAGlzb21pc28yYXZjMW1wNDE=";
    auto r_health = http_call(port, "GET", "/health");
    auto hj = qwen4::parse_json(r_health.body);
    CHECK(r_health.status == 200 && hj.at("vision").as_bool() && hj.at("video").as_bool(),
          "/health reports vision == true and video == true");

    auto r_vis_anth = http_call(
        port, "POST", "/v1/messages",
        std::string(R"({"model":"Qwen4-35B-A3B","max_tokens":64,"messages":[{"role":"user","content":[)") +
            R"({"type":"image","source":{"type":"base64","media_type":"image/png","data":")" + kTinyPngB64 +
            R"("}},{"type":"text","text":"Describe this image."}]}]})",
        "sk-upstream-secret");
    CHECK(r_vis_anth.status == 200, "Anthropic multimodal image returns 200: " + r_vis_anth.body);
    auto vaj = qwen4::parse_json(r_vis_anth.body);
    CHECK(vaj.at("content").size() == 1 && vaj.at("content").as_array()[0].at("text").as_string() == "Hello 世界",
          "Anthropic multimodal image returns decoded response");

    auto r_vis_tool = http_call(
        port, "POST", "/v1/messages",
        std::string(R"({"model":"Qwen4-35B-A3B","max_tokens":64,"messages":[{"role":"user","content":[)") +
            R"({"type":"image","source":{"type":"base64","media_type":"image/png","data":")" + kTinyPngB64 +
            R"("}},{"type":"tool_result","tool_use_id":"toolu_1","content":[)" +
            R"({"type":"text","text":"screenshot"},{"type":"image","source":{"type":"base64","media_type":"image/png","data":")" +
            kTinyPngB64 + R"("}}]}]}]})",
        "sk-upstream-secret");
    CHECK(r_vis_tool.status == 200, "Anthropic multi-image + tool_result returns 200: " + r_vis_tool.body);

    auto r_vis_cnt = http_call(
        port, "POST", "/v1/messages/count_tokens",
        std::string(R"({"model":"Qwen4-35B-A3B","messages":[{"role":"user","content":[)") +
            R"({"type":"image","source":{"type":"base64","media_type":"image/png","data":")" + kTinyPngB64 +
            R"("}},{"type":"text","text":"hi"}]}]})",
        "sk-upstream-secret");
    CHECK(r_vis_cnt.status == 200 && qwen4::parse_json(r_vis_cnt.body).at("input_tokens").as_int() >= 256,
          "count_tokens accounts for attached image");

    auto r_vis_resp = http_call(
        port, "POST", "/v1/responses",
        std::string(R"({"model":"Qwen4-35B-A3B","max_output_tokens":64,"input":[{"role":"user","content":[)") +
            R"({"type":"input_text","text":"What is in this screenshot?"},)" +
            R"({"type":"input_image","image_url":"data:image/png;base64,)" + kTinyPngB64 + R"("}]}]})",
        "sk-upstream-secret");
    CHECK(r_vis_resp.status == 200, "Responses input_image returns 200: " + r_vis_resp.body);
    auto vrj = qwen4::parse_json(r_vis_resp.body);
    CHECK(vrj.at("status").as_string() == "completed" &&
              vrj.at("output").as_array()[0].at("content").as_array()[0].at("text").as_string() == "Hello 世界",
          "Responses input_image returns decoded output");

    auto r_vis_codex_tool = http_call(
        port, "POST", "/v1/responses",
        std::string(R"({"model":"Qwen4-35B-A3B","max_output_tokens":64,"stream":true,"input":[)") +
            R"({"role":"user","content":"inspect ui.png"},)" +
            R"({"type":"function_call","call_id":"call_1","name":"view_image","arguments":"{\"path\":\"ui.png\"}"},)" +
            R"({"type":"function_call_output","call_id":"call_1","output":[)" +
            R"({"type":"input_text","text":"image attached"},)" +
            R"({"type":"input_image","image_url":"data:image/png;base64,)" + kTinyPngB64 + R"("}]}]})",
        "sk-upstream-secret");
    CHECK(r_vis_codex_tool.status == 200, "Responses function_call_output image SSE returns 200");
    CHECK(r_vis_codex_tool.body.find("event: response.completed") != std::string::npos,
          "Responses vision SSE emits response.completed");

    auto r_vis_anth_sse = http_call(
        port, "POST", "/v1/messages",
        std::string(R"({"model":"Qwen4-35B-A3B","max_tokens":64,"stream":true,"messages":[{"role":"user","content":[)") +
            R"({"type":"image","source":{"type":"base64","media_type":"image/png","data":")" + kTinyPngB64 +
            R"("}},{"type":"text","text":"Describe"}]}]})",
        "sk-upstream-secret");
    CHECK(r_vis_anth_sse.status == 200 && r_vis_anth_sse.body.find("event: message_stop") != std::string::npos,
          "Anthropic vision SSE streams cleanly");

    auto r_vis_bad_url = http_call(
        port, "POST", "/v1/responses",
        R"({"model":"Qwen4-35B-A3B","input":[{"role":"user","content":[{"type":"input_image","image_url":"https://example.com/a.png"}]}]})",
        "sk-upstream-secret");
    CHECK(r_vis_bad_url.status == 400, "remote HTTP image URL rejected with 400");

    auto r_vis_bad_b64 = http_call(
        port, "POST", "/v1/messages",
        R"({"model":"Qwen4-35B-A3B","max_tokens":16,"messages":[{"role":"user","content":[{"type":"image","source":{"type":"base64","media_type":"image/png","data":"***not-base64***"}}]}]})",
        "sk-upstream-secret");
    CHECK(r_vis_bad_b64.status == 400, "malformed base64 image rejected with 400");

    auto r_vid_anth = http_call(
        port, "POST", "/v1/messages",
        std::string(R"({"model":"Qwen4-35B-A3B","max_tokens":64,"messages":[{"role":"user","content":[)") +
            R"({"type":"video","source":{"type":"base64","media_type":"video/mp4","data":")" + kTinyMp4B64 +
            R"("},"fps":1.5,"max_frames":16},{"type":"text","text":"Summarize this video."}]}]})",
        "sk-upstream-secret");
    CHECK(r_vid_anth.status == 200, "Anthropic base64 video returns 200: " + r_vid_anth.body);

    auto r_vid_mixed = http_call(
        port, "POST", "/v1/messages",
        std::string(R"({"model":"Qwen4-35B-A3B","max_tokens":64,"messages":[{"role":"user","content":[)") +
            R"({"type":"image","source":{"type":"base64","media_type":"image/png","data":")" + kTinyPngB64 +
            R"("}},{"type":"video_url","video_url":{"url":"data:video/mp4;base64,)" + kTinyMp4B64 +
            R"("},"fps":1.5,"max_frames":16},{"type":"text","text":"Compare image and video."}]}]})",
        "sk-upstream-secret");
    CHECK(r_vid_mixed.status == 200, "Anthropic mixed image+video (with cache hit) returns 200: " + r_vid_mixed.body);

    auto r_vid_resp = http_call(
        port, "POST", "/v1/responses",
        std::string(R"({"model":"Qwen4-35B-A3B","max_output_tokens":64,"input":[{"role":"user","content":[)") +
            R"({"type":"input_video","video_url":"data:video/mp4;base64,)" + kTinyMp4B64 +
            R"(","fps":2.0},{"type":"input_text","text":"What happens in this clip?"}]}]})",
        "sk-upstream-secret");
    CHECK(r_vid_resp.status == 200, "Responses input_video returns 200: " + r_vid_resp.body);

    auto r_vid_resp_file = http_call(
        port, "POST", "/v1/responses",
        std::string(R"({"model":"Qwen4-35B-A3B","max_output_tokens":64,"input":[{"role":"user","content":[)") +
            R"({"type":"input_file","file_data":"data:video/mp4;base64,)" + kTinyMp4B64 +
            R"("},{"type":"input_text","text":"Describe."}]}]})",
        "sk-upstream-secret");
    CHECK(r_vid_resp_file.status == 200, "Responses input_file data:video/mp4 returns 200: " + r_vid_resp_file.body);

    auto r_vid_bad_url = http_call(
        port, "POST", "/v1/responses",
        R"({"model":"Qwen4-35B-A3B","input":[{"role":"user","content":[{"type":"input_video","video_url":"https://www.youtube.com/watch?v=dQw4w9WgXcQ"}]}]})",
        "sk-upstream-secret");
    CHECK(r_vid_bad_url.status == 400, "remote HTTP video URL rejected with 400");

    auto r_vid_bad_fps = http_call(
        port, "POST", "/v1/messages",
        std::string(R"({"model":"Qwen4-35B-A3B","max_tokens":16,"messages":[{"role":"user","content":[)") +
            R"({"type":"video","source":{"type":"base64","media_type":"video/mp4","data":")" + kTinyMp4B64 +
            R"("},"fps":120}]}]})",
        "sk-upstream-secret");
    CHECK(r_vid_bad_fps.status == 400, "out-of-range video fps rejected with 400");

    const std::string mp4_1080p60 = encode_base64(build_synthetic_mp4(1920, 1080, 60.0, 15.0));
    const std::string mp4_4k30 = encode_base64(build_synthetic_mp4(3840, 2160, 30.0, 15.0));
    const std::string mp4_1080p120 = encode_base64(build_synthetic_mp4(1920, 1080, 120.0, 15.0));

    auto r_vid_1080p_ok = http_call(
        port, "POST", "/v1/messages",
        std::string(R"({"model":"Qwen4-35B-A3B","max_tokens":32,"messages":[{"role":"user","content":[)") +
            R"({"type":"video","source":{"type":"base64","media_type":"video/mp4","data":")" + mp4_1080p60 +
            R"("}},{"type":"text","text":"ok"}]}]})",
        "sk-upstream-secret");
    CHECK(r_vid_1080p_ok.status == 200, "HTTP /v1/messages accepts 1080p60 MP4: " + r_vid_1080p_ok.body);

    auto r_vid_4k_reject = http_call(
        port, "POST", "/v1/messages",
        std::string(R"({"model":"Qwen4-35B-A3B","max_tokens":32,"messages":[{"role":"user","content":[)") +
            R"({"type":"video","source":{"type":"base64","media_type":"video/mp4","data":")" + mp4_4k30 +
            R"("}},{"type":"text","text":"4k"}]}]})",
        "sk-upstream-secret");
    CHECK(r_vid_4k_reject.status == 400 && r_vid_4k_reject.body.find("3840x2160") != std::string::npos,
          "HTTP /v1/messages rejects 4K MP4 with 400 before ENCV");

    auto r_vid_120fps_reject = http_call(
        port, "POST", "/v1/responses",
        std::string(R"({"model":"Qwen4-35B-A3B","max_output_tokens":32,"input":[{"role":"user","content":[)") +
            R"({"type":"input_video","video_url":"data:video/mp4;base64,)" + mp4_1080p120 +
            R"("},{"type":"input_text","text":"120fps"}]}]})",
        "sk-upstream-secret");
    CHECK(r_vid_120fps_reject.status == 400 && r_vid_120fps_reject.body.find("120.00 fps") != std::string::npos,
          "HTTP /v1/responses rejects 120fps MP4 with 400 before ENCV");

    auto r_status = http_call(port, "GET", "/v1/status", "", "sk-upstream-secret");
    CHECK(r_status.status == 200, "/v1/status 200");
    auto st_limits = qwen4::parse_json(r_status.body).at("video_limits");
    CHECK(st_limits.at("max_width").as_int() == 1920 && st_limits.at("max_height").as_int() == 1080 &&
              st_limits.at("max_fps").as_double() == 60.0,
          "/v1/status exposes video_limits (1920x1080, 60fps)");

    srv.stop();

    // UI mode: verify auth enforcement, CSRF/Origin/Content-Type gates, path jail, and SSRF blocks.
    qwen4::GatewayServerConfig ui_cfg = cfg;
    ui_cfg.enable_webui = true;
    ui_cfg.models_dir = tmp_dir.string();
    qwen4::HttpServer ui_srv(ui_cfg, eng);
    CHECK(ui_srv.start(&err), "ui server start: " + err);
    const int ui_port = ui_srv.bound_port();

    CHECK(http_call(ui_port, "GET", "/").status == 200, "ui mode GET / returns 200");
    CHECK(http_call(ui_port, "GET", "/api/ui/state").status == 401, "ui mode requires auth on /api/ui/state");
    CHECK(http_call(ui_port, "POST", "/api/engine/stop", "{}").status == 401, "ui mode requires auth on /api/engine/stop");

    auto r_state = http_call(ui_port, "GET", "/api/ui/state", "", "sk-upstream-secret");
    CHECK(r_state.status == 200, "authenticated /api/ui/state returns 200");
    auto stj = qwen4::parse_json(r_state.body);
    CHECK(stj.at("engine_state").as_string() == "ready", "UI state reports engine_state == ready");
    CHECK(stj.at("model_exists").as_bool(), "UI state reports model_exists == true");
    CHECK(stj.find("api_key_hint") == nullptr, "UI state never leaks api_key_hint");
    CHECK(stj.at("download").at("state").as_string() == "idle", "UI state reports downloader idle");

    CHECK(http_call(ui_port, "POST", "/api/download/start",
                    R"({"source":"url","direct_url":"https://example.com/a.basalt","dest_path":"../escape.basalt"})",
                    "sk-upstream-secret").status == 400,
          "download rejects path traversal");
    CHECK(http_call(ui_port, "POST", "/api/download/start",
                    R"({"source":"url","direct_url":"https://example.com/a.bat","dest_path":"evil.bat"})",
                    "sk-upstream-secret").status == 400,
          "download rejects non-.basalt destination");
    CHECK(http_call(ui_port, "POST", "/api/download/start",
                    R"({"source":"url","direct_url":"https://127.0.0.1/a.basalt","dest_path":"a.basalt"})",
                    "sk-upstream-secret").status == 400,
          "download rejects loopback SSRF URL");
    CHECK(http_call(ui_port, "POST", "/api/download/start",
                    R"({"source":"url","direct_url":"https://example.com/a.basalt","dest_path":"a.basalt","token":"x\r\nEvil: 1"})",
                    "sk-upstream-secret").status == 400,
          "download rejects CRLF in token");
    CHECK(http_call(ui_port, "POST", "/api/download/start",
                    R"({"source":"url","direct_url":"https://example.com/a.basalt","dest_path":"a.basalt"})",
                    "sk-upstream-secret", "text/plain").status == 415,
          "control POST rejects non-JSON Content-Type");
    CHECK(http_call(ui_port, "POST", "/api/download/start",
                    R"({"source":"url","direct_url":"https://example.com/a.basalt","dest_path":"a.basalt"})",
                    "sk-upstream-secret", "application/json", "https://evil.example").status == 403,
          "control POST rejects cross-origin Origin header");

    ui_srv.stop();
    eng->stop();
    std::filesystem::remove_all(tmp_dir);
    std::cout << "[PASS] test_end_to_end_upstream_anthropic_node\n";
}

}  // namespace

int main() {
    test_json_and_sha256();
    test_video_policy_guard();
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
