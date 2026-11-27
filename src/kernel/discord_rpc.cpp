#include "kernel/discord_rpc.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Kernel {

namespace {

std::atomic<bool> g_running{false};
std::thread g_thread;

struct GameMeta {
    std::string title;
    std::string title_id;
};

static uint16_t read_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static uint32_t read_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

static GameMeta parse_param_sfo(const std::string& game_root, const std::string& elf_path) {
    GameMeta meta;
    std::string sfo_path = game_root + "/sce_sys/param.sfo";
    std::ifstream f(sfo_path, std::ios::binary | std::ios::ate);
    if (f.is_open()) {
        std::streamsize sz = f.tellg();
        if (sz > 20 && sz < 1024 * 1024) {
            f.seekg(0, std::ios::beg);
            std::vector<uint8_t> buf(static_cast<size_t>(sz));
            if (f.read(reinterpret_cast<char*>(buf.data()), sz)) {
                // Magic "\0PSF"
                if (buf[0] == 0x00 && buf[1] == 'P' && buf[2] == 'S' && buf[3] == 'F') {
                    uint32_t key_table_off = read_u32(&buf[8]);
                    uint32_t data_table_off = read_u32(&buf[12]);
                    uint32_t count = read_u32(&buf[16]);
                    for (uint32_t i = 0; i < count; ++i) {
                        size_t ent = 20 + static_cast<size_t>(i) * 16;
                        if (ent + 16 > buf.size()) break;
                        uint16_t key_off = read_u16(&buf[ent + 0]);
                        uint16_t fmt = read_u16(&buf[ent + 2]);
                        uint32_t len = read_u32(&buf[ent + 4]);
                        uint32_t val_off = read_u32(&buf[ent + 12]);
                        size_t kpos = static_cast<size_t>(key_table_off) + key_off;
                        size_t vpos = static_cast<size_t>(data_table_off) + val_off;
                        if (kpos >= buf.size() || vpos >= buf.size()) continue;
                        const char* key = reinterpret_cast<const char*>(&buf[kpos]);
                        if ((fmt & 0x0F04) == 0x0204 || fmt == 0x0204 || fmt == 0x0004) {
                            size_t max_len = std::min<size_t>(len, buf.size() - vpos);
                            std::string val(reinterpret_cast<const char*>(&buf[vpos]), max_len);
                            while (!val.empty() && val.back() == '\0') val.pop_back();
                            if (std::strcmp(key, "TITLE") == 0) meta.title = val;
                            else if (std::strcmp(key, "TITLE_ID") == 0) meta.title_id = val;
                        }
                    }
                }
            }
        }
    }

    if (meta.title_id.empty()) {
        size_t pos = elf_path.find("CUSA");
        if (pos != std::string::npos && pos + 9 <= elf_path.size()) {
            meta.title_id = elf_path.substr(pos, 9);
        }
    }
    if (meta.title.empty()) {
        meta.title = !meta.title_id.empty() ? ("PS4 Game (" + meta.title_id + ")") : "PS4 Homebrew / ELF";
    }
    return meta;
}

#ifdef _WIN32
static bool write_ipc_frame(HANDLE pipe, uint32_t opcode, const std::string& json) {
    uint32_t hdr[2] = { opcode, static_cast<uint32_t>(json.size()) };
    DWORD written = 0;
    if (!WriteFile(pipe, hdr, sizeof(hdr), &written, nullptr) || written != sizeof(hdr)) return false;
    if (!json.empty()) {
        if (!WriteFile(pipe, json.data(), static_cast<DWORD>(json.size()), &written, nullptr) ||
            written != static_cast<DWORD>(json.size())) {
            return false;
        }
    }
    return true;
}

static bool read_ipc_frame(HANDLE pipe) {
    uint32_t hdr[2] = {};
    DWORD avail = 0;
    for (int i = 0; i < 20 && g_running.load(); ++i) {
        if (PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr) && avail >= sizeof(hdr)) {
            DWORD rd = 0;
            if (!ReadFile(pipe, hdr, sizeof(hdr), &rd, nullptr) || rd != sizeof(hdr)) return false;
            if (hdr[1] > 0 && hdr[1] < 65536) {
                std::vector<char> tmp(hdr[1]);
                ReadFile(pipe, tmp.data(), hdr[1], &rd, nullptr);
            }
            return true;
        }
        Sleep(50);
    }
    return false;
}

static void rpc_worker(GameMeta meta, std::string client_id, int64_t start_ts) {
    DWORD pid = GetCurrentProcessId();
    HANDLE pipe = INVALID_HANDLE_VALUE;

    while (g_running.load()) {
        if (pipe == INVALID_HANDLE_VALUE) {
            for (int i = 0; i < 10 && g_running.load(); ++i) {
                std::string name = "\\\\.\\pipe\\discord-ipc-" + std::to_string(i);
                pipe = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                if (pipe != INVALID_HANDLE_VALUE) break;
            }
            if (pipe == INVALID_HANDLE_VALUE) {
                // Discord pas ouvert : reessaye doucement toutes les 5s sans bloquer l'emulateur
                for (int k = 0; k < 50 && g_running.load(); ++k) Sleep(100);
                continue;
            }

            std::string handshake = "{\"v\":1,\"client_id\":\"" + json_escape(client_id) + "\"}";
            if (!write_ipc_frame(pipe, 0, handshake) || !read_ipc_frame(pipe)) {
                CloseHandle(pipe);
                pipe = INVALID_HANDLE_VALUE;
                continue;
            }

            std::string state = meta.title_id.empty()
                ? "Orbis PS4 Emulator"
                : (meta.title_id + " | Orbis PS4 Emulator");
            std::string activity =
                "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(pid) +
                ",\"activity\":{\"details\":\"" + json_escape(meta.title) +
                "\",\"state\":\"" + json_escape(state) +
                "\",\"timestamps\":{\"start\":" + std::to_string(start_ts) +
                "},\"assets\":{\"large_image\":\"orbis_logo\",\"large_text\":\"Orbis PS4 Emulator\"}}},"
                "\"nonce\":\"" + std::to_string(pid) + "-1\"}";

            if (!write_ipc_frame(pipe, 1, activity)) {
                CloseHandle(pipe);
                pipe = INVALID_HANDLE_VALUE;
                continue;
            }
            read_ipc_frame(pipe);
        }

        for (int k = 0; k < 50 && g_running.load(); ++k) Sleep(100);
    }

    if (pipe != INVALID_HANDLE_VALUE) {
        std::string clear =
            "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(pid) +
            "},\"nonce\":\"" + std::to_string(pid) + "-0\"}";
        write_ipc_frame(pipe, 1, clear);
        CloseHandle(pipe);
    }
}
#endif

} // namespace

void DiscordRichPresence::start(const std::string& game_root, const std::string& elf_path) {
#ifdef _WIN32
    if (const char* no_rpc = std::getenv("ORBIS_NO_DISCORD")) {
        if (no_rpc[0] == '1') return;
    }
    if (g_running.exchange(true)) return;

    GameMeta meta = parse_param_sfo(game_root, elf_path);
    std::string client_id = "1357322668104253560";
    if (const char* env_id = std::getenv("ORBIS_DISCORD_APP_ID")) {
        if (env_id[0] != '\0') client_id = env_id;
    }
    int64_t start_ts = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    std::cout << "[Discord RPC] Actif : " << meta.title
              << (meta.title_id.empty() ? "" : (" [" + meta.title_id + "]")) << "\n";
    g_thread = std::thread(rpc_worker, std::move(meta), std::move(client_id), start_ts);
#else
    (void)game_root; (void)elf_path;
#endif
}

void DiscordRichPresence::stop() {
    if (!g_running.exchange(false)) return;
    if (g_thread.joinable()) g_thread.join();
}

} // namespace Kernel
