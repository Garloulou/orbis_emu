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
#include <winhttp.h>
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

static const char* lookup_known_ps4_title(const std::string& title_id) {
    struct Entry { const char* id; const char* name; };
    static constexpr Entry kKnown[] = {
        {"CUSA04909", "JoJo's Bizarre Adventure: Eyes of Heaven"},
        {"CUSA04897", "JoJo's Bizarre Adventure: Eyes of Heaven"},
        {"CUSA20472", "Morbid: The Seven Acolytes"},
        {"CUSA07023", "Sonic Mania"},
        {"CUSA12811", "Persona 4: Dancing All Night"},
        {"CUSA12813", "Persona 5: Dancing in Starlight"},
        {"CUSA05262", "Odin Sphere Leifthrasir"},
        {"CUSA19620", "13 Sentinels: Aegis Rim"},
        {"CUSA15036", "Catherine: Full Body"},
        {"CUSA10828", "SEGA Genesis Classics"},
        {"CUSA01127", "P.T."},
    };
    for (const auto& e : kKnown) {
        if (title_id == e.id) return e.name;
    }
    return nullptr;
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
                        if (fmt == 0x0204 || fmt == 0x0004 || fmt == 0x0404) {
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
    if (meta.title.empty() && !meta.title_id.empty()) {
        if (const char* known = lookup_known_ps4_title(meta.title_id)) {
            meta.title = known;
        }
    }
    if (meta.title.empty()) {
        meta.title = !meta.title_id.empty() ? ("PS4 Game (" + meta.title_id + ")") : "PS4 Homebrew / ELF";
    }
    return meta;
}

#ifdef _WIN32
static std::string url_encode(const std::string& s) {
    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out += "%20";
        } else {
            out.push_back('%');
            out.push_back(HEX[(c >> 4) & 0xF]);
            out.push_back(HEX[c & 0xF]);
        }
    }
    return out;
}

// Cherche la jaquette du jeu via l'API publique Steam Store (retourne une URL HTTPS valide pour Discord)
static std::string fetch_cover_url(const std::string& title) {
    if (title.empty() || title.rfind("PS4 ", 0) == 0) return "";
    HINTERNET hSession = WinHttpOpen(L"OrbisEmu/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return "";
    WinHttpSetTimeouts(hSession, 1500, 1500, 1500, 1500);

    HINTERNET hConnect = WinHttpConnect(hSession, L"store.steampowered.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return ""; }

    std::string path = "/api/storesearch/?term=" + url_encode(title) + "&l=english&cc=US";
    std::wstring wpath(path.begin(), path.end());
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", wpath.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    std::string cover_url;
    if (hRequest) {
        if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
            WinHttpReceiveResponse(hRequest, nullptr)) {
            std::string body;
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0 && body.size() < 32768) {
                std::string chunk(avail, '\0');
                DWORD rd = 0;
                if (WinHttpReadData(hRequest, chunk.data(), avail, &rd) && rd > 0) {
                    body.append(chunk.data(), rd);
                } else {
                    break;
                }
            }
            size_t id_pos = body.find("\"id\":");
            if (id_pos != std::string::npos) {
                id_pos += 5;
                while (id_pos < body.size() && body[id_pos] == ' ') ++id_pos;
                size_t id_end = id_pos;
                while (id_end < body.size() && body[id_end] >= '0' && body[id_end] <= '9') ++id_end;
                if (id_end > id_pos) {
                    std::string app_id = body.substr(id_pos, id_end - id_pos);
                    cover_url = "https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/" +
                                app_id + "/header.jpg";
                }
            }
        }
        WinHttpCloseHandle(hRequest);
    }
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return cover_url;
}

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
            return (hdr[0] != 2); // opcode 2 = CLOSE / erreur (ex: Invalid Client ID)
        }
        Sleep(50);
    }
    return false;
}

static void rpc_worker(GameMeta meta, std::string client_id, int64_t start_ts) {
    DWORD pid = GetCurrentProcessId();
    std::string cover_url = fetch_cover_url(meta.title);
    HANDLE pipe = INVALID_HANDLE_VALUE;

    while (g_running.load()) {
        if (pipe == INVALID_HANDLE_VALUE) {
            for (int i = 0; i < 10 && g_running.load(); ++i) {
                std::string name = "\\\\.\\pipe\\discord-ipc-" + std::to_string(i);
                pipe = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                if (pipe != INVALID_HANDLE_VALUE) break;
            }
            if (pipe == INVALID_HANDLE_VALUE) {
                for (int k = 0; k < 50 && g_running.load(); ++k) Sleep(100);
                continue;
            }

            std::string handshake = "{\"v\":1,\"client_id\":\"" + json_escape(client_id) + "\"}";
            if (!write_ipc_frame(pipe, 0, handshake) || !read_ipc_frame(pipe)) {
                CloseHandle(pipe);
                pipe = INVALID_HANDLE_VALUE;
                for (int k = 0; k < 50 && g_running.load(); ++k) Sleep(100);
                continue;
            }

            std::string state = meta.title_id.empty()
                ? "Orbis PS4 Emulator"
                : (meta.title_id + " | Orbis PS4 Emulator");
            std::string large_img = cover_url.empty() ? "orbis_logo" : cover_url;
            std::string activity =
                "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(pid) +
                ",\"activity\":{\"details\":\"" + json_escape(meta.title) +
                "\",\"state\":\"" + json_escape(state) +
                "\",\"timestamps\":{\"start\":" + std::to_string(start_ts) +
                "},\"assets\":{\"large_image\":\"" + json_escape(large_img) +
                "\",\"large_text\":\"" + json_escape(meta.title) + "\"}}},"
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
    std::string client_id = "1139939140494971051";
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
