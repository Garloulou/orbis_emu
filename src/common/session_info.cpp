#include "common/session_info.h"
#include "common/log.h"
#include "common/emu_config.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <dxgi.h>
#include <intrin.h>
#endif

namespace OrbisLog {

namespace {

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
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

std::string get_cpu_brand() {
#ifdef _WIN32
    int regs[4]{};
    char brand[49]{};
    __cpuid(regs, 0x80000000);
    if (static_cast<unsigned>(regs[0]) >= 0x80000004) {
        __cpuid(reinterpret_cast<int*>(brand + 0), 0x80000002);
        __cpuid(reinterpret_cast<int*>(brand + 16), 0x80000003);
        __cpuid(reinterpret_cast<int*>(brand + 32), 0x80000004);
        brand[48] = '\0';
        size_t i = 0;
        while (brand[i] == ' ') ++i;
        return std::string(brand + i);
    }
#endif
    return "x86_64";
}

std::string get_gpu_info(std::string& driver_ver) {
#ifdef _WIN32
    IDXGIFactory* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory))) && factory) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(factory->EnumAdapters(0, &adapter)) && adapter) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                char name[256]{};
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
                LARGE_INTEGER umd{};
                if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
                    char dv[64];
                    std::snprintf(dv, sizeof(dv), "%u.%u.%u.%u",
                                  HIWORD(umd.HighPart), LOWORD(umd.HighPart),
                                  HIWORD(umd.LowPart), LOWORD(umd.LowPart));
                    driver_ver = dv;
                }
                adapter->Release();
                factory->Release();
                return std::string(name);
            }
            adapter->Release();
        }
        factory->Release();
    }
#endif
    return "Unknown GPU";
}

std::string get_git_commit() {
    std::ifstream head(".git/HEAD");
    if (!head.is_open()) return "unknown";
    std::string line;
    std::getline(head, line);
    if (line.rfind("ref: ", 0) == 0) {
        std::string ref_path = ".git/" + line.substr(5);
        std::ifstream rf(ref_path);
        if (rf.is_open()) {
            std::string hash;
            std::getline(rf, hash);
            if (!hash.empty()) return hash.substr(0, 12);
        }
    } else if (!line.empty()) {
        return line.substr(0, 12);
    }
    return "unknown";
}

} // namespace

ParamSfoData parse_param_sfo(const std::string& game_root) {
    ParamSfoData res;
    std::ifstream f(game_root + "/sce_sys/param.sfo", std::ios::binary);
    if (!f.is_open()) return res;

    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (buf.size() < 20) return res;
    if (buf[0] != 0x00 || buf[1] != 'P' || buf[2] != 'S' || buf[3] != 'F') return res;

    uint32_t key_off = 0, val_off = 0, count = 0;
    std::memcpy(&key_off, &buf[8], 4);
    std::memcpy(&val_off, &buf[12], 4);
    std::memcpy(&count, &buf[16], 4);

    for (uint32_t i = 0; i < count; ++i) {
        const size_t idx_off = 20 + static_cast<size_t>(i) * 16;
        if (idx_off + 16 > buf.size()) break;
        uint16_t k_off = 0, fmt = 0;
        uint32_t len = 0, d_off = 0;
        std::memcpy(&k_off, &buf[idx_off + 0], 2);
        std::memcpy(&fmt,   &buf[idx_off + 2], 2);
        std::memcpy(&len,   &buf[idx_off + 4], 4);
        std::memcpy(&d_off, &buf[idx_off + 12], 4);

        const size_t kp = static_cast<size_t>(key_off) + k_off;
        const size_t vp = static_cast<size_t>(val_off) + d_off;
        if (kp >= buf.size() || vp >= buf.size()) continue;

        const char* kstr = reinterpret_cast<const char*>(&buf[kp]);
        size_t kmax = buf.size() - kp;
        size_t klen = strnlen(kstr, kmax);
        std::string key(kstr, klen);

        ParamSfoEntry ent;
        ent.key = key;
        if (fmt == 0x0404 && vp + 4 <= buf.size()) {
            ent.is_int = true;
            std::memcpy(&ent.int_val, &buf[vp], 4);
            if (key == "SYSTEM_VER") {
                char vbuf[16];
                std::snprintf(vbuf, sizeof(vbuf), "0x%08X", ent.int_val);
                res.system_ver = vbuf;
            }
        } else if ((fmt == 0x0204 || fmt == 0x0004) && len > 0) {
            const size_t avail = std::min<size_t>(len, buf.size() - vp);
            const char* vstr = reinterpret_cast<const char*>(&buf[vp]);
            size_t vlen = strnlen(vstr, avail);
            ent.str_val.assign(vstr, vlen);
            if (key == "TITLE_ID") res.title_id = ent.str_val;
            else if (key == "TITLE") res.title = ent.str_val;
            else if (key == "APP_VER") res.app_ver = ent.str_val;
            else if (key == "CONTENT_ID") res.content_id = ent.str_val;
        }
        res.entries.push_back(std::move(ent));
    }
    return res;
}

std::string compute_file_sha256(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "unavailable";
#ifdef _WIN32
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    uint8_t hash[32]{};
    std::vector<uint8_t> buf(65536);
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) == 0) {
            while (f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size())) || f.gcount() > 0) {
                BCryptHashData(hHash, buf.data(), static_cast<ULONG>(f.gcount()), 0);
            }
            BCryptFinishHash(hHash, hash, sizeof(hash), 0);
            BCryptDestroyHash(hHash);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    char hex[65]{};
    for (int i = 0; i < 32; ++i) std::snprintf(hex + i * 2, 3, "%02x", hash[i]);
    return std::string(hex);
#else
    return "unavailable";
#endif
}

void write_session_info_json(const std::string& session_dir,
                             const std::string& eboot_path,
                             const std::string& game_root,
                             const ParamSfoData& sfo,
                             const std::string& eboot_sha256,
                             const std::string& renderer_name,
                             const std::vector<ModuleInfoEntry>& modules) {
    if (session_dir.empty()) return;
    std::ofstream out(session_dir + "/session_info.json", std::ios::out | std::ios::trunc);
    if (!out.is_open()) return;

    std::string gpu_driver = "unknown";
    const std::string gpu_name = get_gpu_info(gpu_driver);
    const std::string cpu_name = get_cpu_brand();
    const std::string git_commit = get_git_commit();

    time_t now_t = std::time(nullptr);
    struct tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &now_t);
#endif
    char dt[32];
    std::snprintf(dt, sizeof(dt), "%04d-%02d-%02d %02d:%02d:%02d",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec);

    const auto& cfg = Kernel::EmuConfig::instance();
    const auto& lcfg = OrbisLog::config();
    const bool pro_mode = cfg.get_bool("pro_mode", false);

    out << "{\n";
    out << "  \"emulator\": \"orbis_emu\",\n";
    out << "  \"git_commit\": \"" << json_escape(git_commit) << "\",\n";
    out << "  \"timestamp\": \"" << dt << "\",\n";
    out << "  \"host_os\": \"Windows x64\",\n";
    out << "  \"host_cpu\": \"" << json_escape(cpu_name) << "\",\n";
    out << "  \"host_gpu\": \"" << json_escape(gpu_name) << "\",\n";
    out << "  \"gpu_driver\": \"" << json_escape(gpu_driver) << "\",\n";
    out << "  \"renderer_backend\": \"" << json_escape(renderer_name) << "\",\n";
    out << "  \"console_mode\": \"" << (pro_mode ? "PS4 Pro" : "PS4 Base") << "\",\n";
    out << "  \"eboot_path\": \"" << json_escape(eboot_path) << "\",\n";
    out << "  \"game_root\": \"" << json_escape(game_root) << "\",\n";
    out << "  \"eboot_sha256\": \"" << json_escape(eboot_sha256) << "\",\n";
    out << "  \"title_id\": \"" << json_escape(sfo.title_id) << "\",\n";
    out << "  \"title\": \"" << json_escape(sfo.title) << "\",\n";
    out << "  \"app_ver\": \"" << json_escape(sfo.app_ver) << "\",\n";
    out << "  \"system_ver\": \"" << json_escape(sfo.system_ver) << "\",\n";
    out << "  \"content_id\": \"" << json_escape(sfo.content_id) << "\",\n";
    out << "  \"logging\": {\n";
    out << "    \"default_level\": \"" << level_name(lcfg.default_level) << "\",\n";
    out << "    \"console_level\": \"" << level_name(lcfg.console_level) << "\",\n";
    out << "    \"log_everything\": " << (lcfg.log_everything ? "true" : "false") << ",\n";
    out << "    \"async_write\": " << (lcfg.async_write ? "true" : "false") << ",\n";
    out << "    \"rotate_mb\": " << lcfg.rotate_mb << ",\n";
    out << "    \"dump_period_flips\": " << lcfg.dump_period_flips << "\n";
    out << "  },\n";
    out << "  \"param_sfo\": {\n";
    for (size_t i = 0; i < sfo.entries.size(); ++i) {
        const auto& e = sfo.entries[i];
        out << "    \"" << json_escape(e.key) << "\": ";
        if (e.is_int) out << e.int_val;
        else out << "\"" << json_escape(e.str_val) << "\"";
        out << (i + 1 < sfo.entries.size() ? ",\n" : "\n");
    }
    out << "  },\n";
    out << "  \"modules\": [\n";
    for (size_t i = 0; i < modules.size(); ++i) {
        const auto& m = modules[i];
        out << "    {\"name\": \"" << json_escape(m.name) << "\", \"base\": \"0x"
            << std::hex << m.base << "\", \"size\": \"0x" << m.size << std::dec
            << "\", \"sha256\": \"" << json_escape(m.sha256) << "\"}"
            << (i + 1 < modules.size() ? ",\n" : "\n");
    }
    out << "  ]\n";
    out << "}\n";
}

} // namespace OrbisLog
