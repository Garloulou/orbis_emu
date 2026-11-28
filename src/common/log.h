#pragma once

#include <atomic>
#include <cstdint>
#include <cstdarg>
#include <string>
#include <string_view>

namespace OrbisLog {

// X-macro des composants : (EnumName, Tag, Filename)
#define ORBIS_LOG_COMPONENTS(X) \
    X(EMU,      "EMU",      "emu.log") \
    X(LOADER,   "LOADER",   "loader.log") \
    X(MODULES,  "MODULES",  "modules.log") \
    X(IMPORTS,  "IMPORTS",  "imports_unresolved.log") \
    X(SYSCALLS, "SYSCALLS", "syscalls.log") \
    X(HLE,      "HLE",      "hle.log") \
    X(KERNEL,   "KERNEL",   "kernel.log") \
    X(MEMORY,   "MEMORY",   "memory.log") \
    X(CPU,      "CPU",      "cpu.log") \
    X(GPU,      "GPU",      "gpu.log") \
    X(PM4,      "PM4",      "pm4.log") \
    X(SHADERS,  "SHADERS",  "shaders.log") \
    X(VIDEOOUT, "VIDEOOUT", "videoout.log") \
    X(AUDIO,    "AUDIO",    "audio.log") \
    X(INPUT,    "INPUT",    "input.log") \
    X(FS,       "FS",       "filesystem.log") \
    X(SAVEDATA, "SAVEDATA", "savedata.log") \
    X(TROPHY,   "TROPHY",   "trophy.log") \
    X(NETWORK,  "NETWORK",  "network.log") \
    X(SYSTEM,   "SYSTEM",   "system.log") \
    X(PERF,     "PERF",     "perf.log") \
    X(CRASH,    "CRASH",    "crash.log")

enum class Comp : uint8_t {
#define ORBIS_ENUM_ELEM(name, tag, file) name,
    ORBIS_LOG_COMPONENTS(ORBIS_ENUM_ELEM)
#undef ORBIS_ENUM_ELEM
    COUNT
};

// LVL_ERROR au lieu de ERROR pour eviter la collision avec wingdi.h (#define ERROR 0)
enum class Level : uint8_t {
    TRACE = 0,
    DEBUG = 1,
    INFO  = 2,
    WARN  = 3,
    ERR   = 4,
    FATAL = 5,
    OFF   = 6
};

struct LogConfig {
    Level       default_level = Level::INFO;
    Level       console_level = Level::INFO;
    bool        log_everything = false;
    bool        async_write = true;
    uint32_t    rotate_mb = 64;          // 0 = pas de rotation
    uint64_t    flip_min = 0;            // 0 = desactive
    uint64_t    flip_max = 0;            // 0 = illimite
    uint32_t    filter_tid = 0;          // 0 = tous
    uint64_t    filter_addr_min = 0;     // 0 = tous
    uint64_t    filter_addr_max = 0;
    std::string filter_module;           // vide = tous
    uint32_t    dump_period_flips = 0;   // 0 = desactive
    uint32_t    deadlock_timeout_s = 5;
};

// Etat atomique global rapide pour court-circuiter avant tout formatage
inline std::atomic<uint8_t>  g_comp_levels[static_cast<size_t>(Comp::COUNT)];
inline std::atomic<uint64_t> g_flip_count{0};
inline std::atomic<uint64_t> g_flip_min{0};
inline std::atomic<uint64_t> g_flip_max{0};
inline std::atomic<uint32_t> g_filter_tid{0};
inline std::atomic<bool>     g_initialized{false};
inline std::atomic<uint64_t> g_dropped_count{0};

// Contexte thread-local par thread guest
struct ThreadLogContext {
    uint32_t    tid = 0;
    char        name[32] = "main";
    const char* last_syscall = nullptr;
    const char* last_hle_lib = nullptr;
    const char* last_hle_fn  = nullptr;
    const char* last_module  = nullptr;
    uint64_t    last_guest_rip = 0;
};
ThreadLogContext& thread_ctx();
void set_thread_name(const char* name);
void set_thread_last_hle(const char* lib, const char* fn);
void set_thread_last_syscall(const char* name);

inline void set_flip_count(uint64_t f) {
    g_flip_count.store(f, std::memory_order_relaxed);
}
inline uint64_t flip_count() {
    return g_flip_count.load(std::memory_order_relaxed);
}

inline bool should_log(Comp c, Level lvl) {
    const uint8_t min_lvl = g_comp_levels[static_cast<size_t>(c)].load(std::memory_order_relaxed);
    if (static_cast<uint8_t>(lvl) < min_lvl) return false;
    if (lvl <= Level::DEBUG) {
        const uint64_t fmin = g_flip_min.load(std::memory_order_relaxed);
        const uint64_t fmax = g_flip_max.load(std::memory_order_relaxed);
        if (fmin > 0 || fmax > 0) {
            const uint64_t f = g_flip_count.load(std::memory_order_relaxed);
            if (f < fmin || (fmax > 0 && f > fmax)) return false;
        }
        const uint32_t ftid = g_filter_tid.load(std::memory_order_relaxed);
        if (ftid != 0 && thread_ctx().tid != ftid) return false;
    }
    return true;
}

const char* comp_name(Comp c);
const char* comp_filename(Comp c);
const char* level_name(Level l);
Level       parse_level(std::string_view s, Level def = Level::INFO);
bool        parse_comp(std::string_view s, Comp& out);

// Initialisation / Configuration / Cycle de vie
void init_session(const std::string& title_id, const std::string& eboot_path, const LogConfig& cfg);
void apply_cli_and_env(int argc, char** argv, LogConfig& cfg);
void set_comp_level(Comp c, Level lvl);
void set_lib_level(const std::string& lib_name, Level lvl);
bool is_lib_enabled(const std::string& lib_name, Level lvl);
void set_nid_level(uint64_t nid, Level lvl);
bool is_nid_enabled(uint64_t nid, Level lvl);

const std::string& session_dir();
const LogConfig&   config();
void flush();
void shutdown();

// Ecriture formatée dans le ring buffer MPSC
void writef(Comp c, Level lvl, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;
void write_raw(Comp c, Level lvl, const char* msg, size_t len);

// Journaux spéciaux dédupliqués
void log_unresolved_import(const char* lib, uint64_t nid, const char* name, const char* caller_mod, uint64_t caller_off);
void log_unimplemented(const char* category, const char* key, const char* detail);

// Récupère les N dernières lignes d'un composant (ou EMU) pour les crash reports
std::string tail_lines(Comp c, size_t max_lines = 1000);
void write_all_tails_to_dir(const std::string& crash_dir, size_t max_lines = 1000);

} // namespace OrbisLog

// Macros publiques : court-circuit atomique AVANT évaluation des arguments
#if defined(ORBIS_STRIP_TRACE_LOGS) && ORBIS_STRIP_TRACE_LOGS
#define LOG_TRACE(comp, fmt, ...) ((void)0)
#define LOG_DEBUG(comp, fmt, ...) ((void)0)
#else
#define LOG_TRACE(comp, fmt, ...) do { \
    if (::OrbisLog::should_log(::OrbisLog::Comp::comp, ::OrbisLog::Level::TRACE)) \
        ::OrbisLog::writef(::OrbisLog::Comp::comp, ::OrbisLog::Level::TRACE, fmt, ##__VA_ARGS__); \
} while (0)
#define LOG_DEBUG(comp, fmt, ...) do { \
    if (::OrbisLog::should_log(::OrbisLog::Comp::comp, ::OrbisLog::Level::DEBUG)) \
        ::OrbisLog::writef(::OrbisLog::Comp::comp, ::OrbisLog::Level::DEBUG, fmt, ##__VA_ARGS__); \
} while (0)
#endif

#define LOG_INFO(comp, fmt, ...) do { \
    if (::OrbisLog::should_log(::OrbisLog::Comp::comp, ::OrbisLog::Level::INFO)) \
        ::OrbisLog::writef(::OrbisLog::Comp::comp, ::OrbisLog::Level::INFO, fmt, ##__VA_ARGS__); \
} while (0)

#define LOG_WARN(comp, fmt, ...) do { \
    if (::OrbisLog::should_log(::OrbisLog::Comp::comp, ::OrbisLog::Level::WARN)) \
        ::OrbisLog::writef(::OrbisLog::Comp::comp, ::OrbisLog::Level::WARN, fmt, ##__VA_ARGS__); \
} while (0)

#define LOG_ERROR(comp, fmt, ...) do { \
    if (::OrbisLog::should_log(::OrbisLog::Comp::comp, ::OrbisLog::Level::ERR)) \
        ::OrbisLog::writef(::OrbisLog::Comp::comp, ::OrbisLog::Level::ERR, fmt, ##__VA_ARGS__); \
} while (0)

#define LOG_FATAL(comp, fmt, ...) do { \
    if (::OrbisLog::should_log(::OrbisLog::Comp::comp, ::OrbisLog::Level::FATAL)) \
        ::OrbisLog::writef(::OrbisLog::Comp::comp, ::OrbisLog::Level::FATAL, fmt, ##__VA_ARGS__); \
    ::OrbisLog::flush(); \
} while (0)
