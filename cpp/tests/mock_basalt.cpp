#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
