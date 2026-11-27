#include "kernel/emu_config.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Kernel {

namespace fs = std::filesystem;

static std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

static std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

EmuConfig& EmuConfig::instance() {
    static EmuConfig cfg;
    return cfg;
}

EmuConfig::EmuConfig() {
#ifdef _WIN32
    char buf[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, buf, MAX_PATH) > 0) m_exe_dir = fs::path(buf).parent_path().string();
#endif
    if (m_exe_dir.empty()) m_exe_dir = fs::current_path().string();

    for (const fs::path& p : {fs::path(m_exe_dir) / "orbis_emu.ini", fs::current_path() / "orbis_emu.ini"}) {
        std::ifstream f(p);
        if (!f.is_open()) continue;
        m_path = p.string();
        std::string line;
        while (std::getline(f, line)) {
            const std::string t = trim(line);
            if (t.empty() || t[0] == '#' || t[0] == ';' || t[0] == '[') continue;
            const size_t eq = t.find('=');
            if (eq == std::string::npos) continue;
            m_values.emplace_back(lower(trim(t.substr(0, eq))), trim(t.substr(eq + 1)));
        }
        std::cout << "[Config] " << m_path << " (" << m_values.size() << " valeur(s))\n";
        break;
    }
}

std::string EmuConfig::get(const std::string& key, const std::string& def) const {
    std::string env = "ORBIS_";
    for (char c : key) env.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    if (const char* e = std::getenv(env.c_str())) return e;
    const std::string k = lower(key);
    for (auto it = m_values.rbegin(); it != m_values.rend(); ++it) {
        if (it->first == k) return it->second;
    }
    return def;
}

bool EmuConfig::get_bool(const std::string& key, bool def) const {
    const std::string v = lower(get(key, ""));
    if (v.empty()) return def;
    return v == "1" || v == "true" || v == "yes" || v == "oui" || v == "on";
}

std::vector<std::string> EmuConfig::get_list(const std::string& key) const {
    std::vector<std::string> out;
    const std::string v = get(key, "");
    std::string cur;
    for (char c : v + ",") {
        if (c == ',' || c == ';') {
            const std::string t = trim(cur);
            if (!t.empty()) out.push_back(t);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    return out;
}

} // namespace Kernel
