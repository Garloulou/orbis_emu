#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace OrbisLog {

struct ParamSfoEntry {
    std::string key;
    bool        is_int = false;
    std::string str_val;
    uint32_t    int_val = 0;
};

struct ParamSfoData {
    std::string title_id;
    std::string title;
    std::string app_ver;
    std::string system_ver;
    std::string content_id;
    std::vector<ParamSfoEntry> entries;
};

ParamSfoData parse_param_sfo(const std::string& game_root);
std::string  compute_file_sha256(const std::string& path);

struct ModuleInfoEntry {
    std::string name;
    uint64_t    base = 0;
    uint64_t    size = 0;
    std::string sha256;
};

void write_session_info_json(const std::string& session_dir,
                             const std::string& eboot_path,
                             const std::string& game_root,
                             const ParamSfoData& sfo,
                             const std::string& eboot_sha256,
                             const std::string& renderer_name,
                             const std::vector<ModuleInfoEntry>& modules);

} // namespace OrbisLog
