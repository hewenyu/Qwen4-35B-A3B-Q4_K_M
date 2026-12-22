#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    bool batch_mode = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--batch") == 0) batch_mode = true;
    }

    std::printf("INFO eos_ids=151645,151643\n");
    std::printf("INFO text_prompt=1\n");
    std::printf("INFO commit=mock-cpp-001\n");
    std::printf("READY 262144 stop\n");
    std::fflush(stdout);

    uint64_t next_handle = 1;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "QUIT") break;
        if (line.rfind("PFREE ", 0) == 0) continue;

        if (line.rfind("PROMPT ", 0) == 0) {
            size_t nbytes = std::strtoull(line.c_str() + 7, nullptr, 10);
            std::string payload(nbytes, '\0');
            if (nbytes > 0) std::cin.read(payload.data(), static_cast<std::streamsize>(nbytes));
            size_t toks = std::max<size_t>(1, nbytes / 4);
            std::printf("PROMPT %llu %zu\n", static_cast<unsigned long long>(next_handle++), toks);
            std::fflush(stdout);
            continue;
        }

        if (line.rfind("ENCV ", 0) == 0) {
            std::istringstream iss(line.substr(5));
            std::vector<std::string> words;
            for (std::string w; iss >> w;) words.push_back(std::move(w));
            if (words.size() < 2) {
                std::printf("ENC ERR expected ENCV <video> <output>\n");
                std::fflush(stdout);
                continue;
            }
            std::ifstream in(words[0], std::ios::binary);
            std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (!in || data.empty()) {
                std::printf("ENC ERR cannot read video %s\n", words[0].c_str());
                std::fflush(stdout);
                continue;
            }
            constexpr int32_t kGroups = 2;
            constexpr int32_t kToks = 4;
            constexpr int32_t kNx = 2;
            constexpr int32_t kNy = 2;
            constexpr int32_t kEmbd = 8;
            const int32_t hdr[5] = {0x31455653, kToks, kNx, kNy, kEmbd};
            std::vector<float> rows(static_cast<size_t>(kToks * kEmbd), 0.5f);
            std::ofstream out(words[1], std::ios::binary | std::ios::trunc);
            for (int32_t g = 0; g < kGroups; ++g) {
                out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
                out.write(reinterpret_cast<const char*>(rows.data()),
                          static_cast<std::streamsize>(rows.size() * sizeof(float)));
            }
            if (!out.good()) {
                std::printf("ENC ERR cannot write video emb %s\n", words[1].c_str());
                std::fflush(stdout);
                continue;
            }
            std::printf("ENC OK %d %d %d 2 0.5,1.5\n", kGroups, kNx, kNy);
            std::fflush(stdout);
            continue;
        }

        if (line.rfind("ENC ", 0) == 0) {
            std::istringstream iss(line.substr(4));
            std::vector<std::string> words;
            for (std::string w; iss >> w;) words.push_back(std::move(w));
            if (words.empty() || words.size() % 2 != 0) {
                std::printf("ENC ERR expected pairs of <image> <output>\n");
                std::fflush(stdout);
                continue;
            }
            std::vector<std::string> ok_lines;
            bool ok = true;
            for (size_t i = 0; i < words.size(); i += 2) {
                std::ifstream in(words[i], std::ios::binary);
                std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (!in || data.empty()) {
                    std::printf("ENC ERR cannot read image %s\n", words[i].c_str());
                    std::fflush(stdout);
                    ok = false;
                    break;
                }
                constexpr int32_t kToks = 4;
                constexpr int32_t kNx = 2;
                constexpr int32_t kNy = 2;
                constexpr int32_t kEmbd = 8;
                const int32_t hdr[5] = {0x31455653, kToks, kNx, kNy, kEmbd};
                std::vector<float> rows(static_cast<size_t>(kToks * kEmbd), 0.25f);
                std::ofstream out(words[i + 1], std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
                out.write(reinterpret_cast<const char*>(rows.data()),
                          static_cast<std::streamsize>(rows.size() * sizeof(float)));
                if (!out.good()) {
                    std::printf("ENC ERR cannot write emb %s\n", words[i + 1].c_str());
                    std::fflush(stdout);
                    ok = false;
                    break;
                }
                ok_lines.push_back("ENC OK 4 2 2 1");
            }
            if (ok) {
                for (const auto& ol : ok_lines) std::printf("%s\n", ol.c_str());
                std::fflush(stdout);
            }
            continue;
        }

        if (line.rfind("GENI ", 0) == 0 || line.rfind("BGENI ", 0) == 0) {
            const bool is_batch = line.rfind("BGENI ", 0) == 0;
            std::istringstream iss(line);
            std::vector<std::string> parts;
            for (std::string w; iss >> w;) parts.push_back(std::move(w));
            const int slot = is_batch && parts.size() >= 2 ? std::atoi(parts[1].c_str()) : -1;
            size_t idx = is_batch ? 3 : 2;
            while (idx < parts.size() && parts[idx].find('=') != std::string::npos) ++idx;
            if (idx + 1 >= parts.size()) {
                std::printf("ERR bad GENI request\n");
                std::fflush(stdout);
                continue;
            }
            const std::string& emb_path = parts[idx];
            const std::string& id_csv = parts[idx + 1];

            std::ifstream ef(emb_path, std::ios::binary);
            if (!ef.is_open()) {
                std::printf("ERR cannot open %s\n", emb_path.c_str());
                std::fflush(stdout);
                continue;
            }
            size_t emb_records = 0;
            int64_t expected_pads = 0;
            for (;;) {
                int32_t hdr[5] = {};
                ef.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
                if (ef.gcount() == 0) break;
                if (ef.gcount() != sizeof(hdr) || hdr[0] != 0x31455653 || hdr[1] < 1 || hdr[4] < 1) {
                    std::printf("ERR bad embeddings record\n");
                    std::fflush(stdout);
                    emb_records = 0;
                    break;
                }
                const size_t skip = static_cast<size_t>(hdr[1]) * static_cast<size_t>(hdr[4]) * sizeof(float);
                ef.seekg(static_cast<std::streamoff>(skip), std::ios::cur);
                if (!ef.good()) {
                    std::printf("ERR short embeddings record\n");
                    std::fflush(stdout);
                    emb_records = 0;
                    break;
                }
                ++emb_records;
                expected_pads += hdr[1];
            }
            if (emb_records == 0) continue;

            std::vector<int64_t> ids;
            {
                std::istringstream cis(id_csv);
                for (std::string tok; std::getline(cis, tok, ',');) {
                    if (!tok.empty()) ids.push_back(std::strtoll(tok.c_str(), nullptr, 10));
                }
            }
            int64_t pad_count = 0;
            size_t pad_runs = 0;
            bool in_run = false;
            for (int64_t tid : ids) {
                if (tid == 13 || tid == 16) {
                    ++pad_count;
                    if (!in_run) {
                        ++pad_runs;
                        in_run = true;
                    }
                } else {
                    in_run = false;
                }
            }
            if (pad_runs != emb_records || pad_count != expected_pads) {
                std::printf("ERR pad mismatch: runs=%zu records=%zu pads=%lld expected=%lld\n",
                            pad_runs, emb_records, static_cast<long long>(pad_count),
                            static_cast<long long>(expected_pads));
                std::fflush(stdout);
                continue;
            }

            const int64_t pt = static_cast<int64_t>(ids.size());
            const std::vector<int> out_ids = {5, 6};
            if (is_batch && batch_mode) {
                std::printf("T %d\n", out_ids[0]);
                std::printf("DONE 1 %lld 12.0 5.0 length 0 0 0 10 10 0 0 0.0 %lld 0 1\n",
                            static_cast<long long>(pt), static_cast<long long>(pt));
                std::printf("BADM %d 1\n", slot);
                std::fflush(stdout);
                for (size_t i = 1; i < out_ids.size(); ++i) {
                    std::printf("BT %d %d\n", slot, out_ids[i]);
                }
                std::printf("BDONE %d %zu stop 20.0 4 5 2\n", slot, out_ids.size());
                std::fflush(stdout);
            } else {
                for (int id : out_ids) std::printf("T %d\n", id);
                std::printf("DONE %zu %lld 15.5 22.0 stop 5 6 0 10 10 0 0 0.0 %lld 0 2\n",
                            out_ids.size(), static_cast<long long>(pt), static_cast<long long>(pt));
                std::fflush(stdout);
            }
            continue;
        }

        if (line.rfind("GENT ", 0) == 0 || line.rfind("BGENT ", 0) == 0) {
            bool is_batch = line.rfind("BGENT ", 0) == 0;
            std::istringstream iss(line);
            std::vector<std::string> parts;
            for (std::string w; iss >> w;) parts.push_back(std::move(w));
            int slot = is_batch && parts.size() >= 2 ? std::atoi(parts[1].c_str()) : -1;
            int64_t max_new = std::strtoll(parts[is_batch ? 2 : 1].c_str(), nullptr, 10);
            size_t nbytes = std::strtoull(parts.back().c_str(), nullptr, 10);
            std::string payload(nbytes, '\0');
            if (nbytes > 0) std::cin.read(payload.data(), static_cast<std::streamsize>(nbytes));

            int64_t pt = std::max<int64_t>(8, static_cast<int64_t>(nbytes / 4));
            std::printf("PT %lld %lld\n", static_cast<long long>(pt), static_cast<long long>(max_new));
            std::fflush(stdout);

            // Deterministic token sequences matching the synthetic test vocabulary in test_main.cpp:
            //   1: "Think", 2: "ing", 3: "</think>", 4: "\n\n", 5: "Hello ", 6: "世界",
            //   7: "<tool_call>", 8: "\n<function=get_weather>\n<parameter=city>\nTokyo\n</parameter>\n<parameter=days>\n3\n</parameter>\n</function>\n",
            //   9: "</tool_call>", 10: "END"
            std::vector<int> out_ids;
            if (payload.find("TRIGGER_TOOL") != std::string::npos) {
                out_ids = {1, 2, 3, 4, 7, 8, 9};
            } else if (payload.find("TRIGGER_THINK") != std::string::npos) {
                out_ids = {1, 2, 3, 4, 5, 6};
            } else if (payload.find("TRIGGER_STOP") != std::string::npos) {
                out_ids = {5, 10, 6};
            } else {
                out_ids = {5, 6};
            }

            if (is_batch && batch_mode) {
                std::printf("T %d\n", out_ids[0]);
                std::printf("DONE 1 %lld 12.0 5.0 length 0 0 4 10 10 0 0 0.0 %lld 0 1\n",
                            static_cast<long long>(pt), static_cast<long long>(pt - 4));
                std::printf("BADM %d 1\n", slot);
                std::fflush(stdout);
                for (size_t i = 1; i < out_ids.size(); ++i) {
                    std::printf("BT %d %d\n", slot, out_ids[i]);
                }
                std::printf("BDONE %d %zu stop 20.0 4 5 2\n", slot, out_ids.size());
                std::fflush(stdout);
            } else {
                for (int id : out_ids) {
                    std::printf("T %d\n", id);
                }
                std::printf("DONE %zu %lld 15.5 22.0 stop 5 6 4 10 10 0 0 0.0 %lld 0 2\n",
                            out_ids.size(), static_cast<long long>(pt), static_cast<long long>(pt - 4));
                std::fflush(stdout);
            }
            continue;
        }
    }
    return 0;
}
