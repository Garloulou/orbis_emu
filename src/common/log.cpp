#include "common/log.h"
#include "common/emu_config.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#endif

namespace OrbisLog {

namespace fs = std::filesystem;

namespace {

constexpr size_t kCompCount = static_cast<size_t>(Comp::COUNT);
constexpr size_t kRingSize  = 16384; // Puissance de 2
constexpr size_t kSlotBytes = 512;

struct LogSlot {
    std::atomic<uint64_t> seq{0};
    uint64_t timestamp_us = 0;
    uint64_t flip = 0;
    uint32_t tid = 0;
    char     tname[32]{};
    Comp     comp = Comp::EMU;
    Level    lvl  = Level::INFO;
    uint16_t len  = 0;
    char     msg[kSlotBytes]{};
};

// Ring buffer MPSC lock-free (Vyukov bounded MPSC)
struct RingBuffer {
    std::array<LogSlot, kRingSize> slots;
    std::atomic<uint64_t> head{0};
    uint64_t tail = 0;

    RingBuffer() {
        for (size_t i = 0; i < kRingSize; ++i) {
            slots[i].seq.store(i, std::memory_order_relaxed);
        }
    }

    bool try_push(Comp c, Level lvl, uint64_t ts_us, uint64_t flip,
                  uint32_t tid, const char* tname, const char* msg, size_t len) {
        uint64_t pos = head.load(std::memory_order_relaxed);
        for (;;) {
            LogSlot& s = slots[pos & (kRingSize - 1)];
            uint64_t seq = s.seq.load(std::memory_order_acquire);
            intptr_t diff = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos);
            if (diff == 0) {
                if (head.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                    s.timestamp_us = ts_us;
                    s.flip = flip;
                    s.tid = tid;
                    std::snprintf(s.tname, sizeof(s.tname), "%s", tname ? tname : "?");
                    s.comp = c;
                    s.lvl = lvl;
                    const size_t n = std::min(len, kSlotBytes - 1);
                    if (n > 0) std::memcpy(s.msg, msg, n);
                    s.msg[n] = '\0';
                    s.len = static_cast<uint16_t>(n);
                    s.seq.store(pos + 1, std::memory_order_release);
                    return true;
                }
            } else if (diff < 0) {
                return false; // Plein
            } else {
                pos = head.load(std::memory_order_relaxed);
            }
        }
    }

    bool try_pop(LogSlot& out) {
        LogSlot& s = slots[tail & (kRingSize - 1)];
        uint64_t seq = s.seq.load(std::memory_order_acquire);
        intptr_t diff = static_cast<intptr_t>(seq) - static_cast<intptr_t>(tail + 1);
        if (diff < 0) return false;
        out.timestamp_us = s.timestamp_us;
        out.flip = s.flip;
        out.tid = s.tid;
        std::memcpy(out.tname, s.tname, sizeof(out.tname));
        out.comp = s.comp;
        out.lvl = s.lvl;
        out.len = s.len;
        std::memcpy(out.msg, s.msg, s.len + 1);
        s.seq.store(tail + kRingSize, std::memory_order_release);
        ++tail;
        return true;
    }
};

struct DedupState {
    Comp     comp = Comp::EMU;
    Level    lvl  = Level::WARN;
    std::string msg;
    uint64_t count = 0;
    uint64_t last_ts = 0;
    uint64_t last_flip = 0;
    uint32_t last_tid = 0;
    char     last_tname[32]{};
};

struct FileHandle {
    FILE*    fp = nullptr;
    uint64_t bytes = 0;
    uint32_t rot_idx = 0;
    std::string base_path;
};

struct LoggerState {
    LogConfig cfg;
    std::string session_dir_str;
    RingBuffer ring;

    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<uint64_t> flush_seq{0};
    std::atomic<uint64_t> flushed_seq{0};
    std::thread writer;

    std::mutex io_mtx;
    std::array<FileHandle, kCompCount> comp_files{};
    FileHandle errors_file{};
    FileHandle unimpl_file{};
    FileHandle unresolved_file{};

    std::array<std::deque<std::string>, kCompCount> tails;
    std::mutex tail_mtx;

    DedupState dedup;

    // Niveaux par lib / NID
    std::mutex filter_mtx;
    std::unordered_map<std::string, Level> lib_levels;
    std::unordered_map<uint64_t, Level>    nid_levels;

    // Compteurs dédupliqués
    std::mutex special_mtx;
    struct UnresolvedRec { std::string lib, name, caller_mod; uint64_t nid, caller_off, count; };
    std::unordered_map<uint64_t, UnresolvedRec> unresolved_map;
    struct UnimplRec { std::string category, key, detail; uint64_t count; };
    std::unordered_map<std::string, UnimplRec> unimpl_map;
};

LoggerState& state() {
    static LoggerState s;
    return s;
}

uint64_t now_us() {
    const auto tp = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(tp).count());
}

uint32_t current_tid() {
#ifdef _WIN32
    return static_cast<uint32_t>(GetCurrentThreadId());
#else
    return 0;
#endif
}

std::string sha256_prefix_hex(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "UNKNOWN";
    std::vector<uint8_t> buf(4096);
#ifdef _WIN32
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    uint8_t hash[32]{};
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
    char hex[17]{};
    for (int i = 0; i < 8; ++i) std::snprintf(hex + i * 2, 3, "%02X", hash[i]);
    return std::string(hex);
#else
    return "EBOOT";
#endif
}

void open_handle(FileHandle& h, const std::string& path) {
    h.base_path = path;
    h.bytes = 0;
    h.rot_idx = 0;
    h.fp = std::fopen(path.c_str(), "ab");
}

void write_bytes_safe(FileHandle& h, const char* data, size_t len, uint32_t rotate_mb) {
    if (!h.fp || len == 0) return;
    if (rotate_mb > 0 && (h.bytes + len) > static_cast<uint64_t>(rotate_mb) * 1024ULL * 1024ULL) {
        std::fclose(h.fp);
        h.fp = nullptr;
        ++h.rot_idx;
        std::error_code ec;
        const std::string rot = h.base_path + "." + std::to_string(h.rot_idx);
        fs::rename(h.base_path, rot, ec);
        h.fp = std::fopen(h.base_path.c_str(), "ab");
        h.bytes = 0;
        if (!h.fp) return;
    }
    const size_t w = std::fwrite(data, 1, len, h.fp);
    if (w > 0) h.bytes += w;
}

void format_line(const LogSlot& s, std::string& out) {
    const time_t sec = static_cast<time_t>(s.timestamp_us / 1000000ULL);
    const uint32_t us = static_cast<uint32_t>(s.timestamp_us % 1000000ULL);
    struct tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &sec);
#else
    localtime_r(&sec, &tmv);
#endif
    char hdr[192];
    const int n = std::snprintf(
        hdr, sizeof(hdr),
        "[%02d:%02d:%02d.%06u][F=%llu][TID=%u \"%s\"][%s][%s] ",
        tmv.tm_hour, tmv.tm_min, tmv.tm_sec, us,
        static_cast<unsigned long long>(s.flip),
        s.tid, s.tname, comp_name(s.comp), level_name(s.lvl));
    out.clear();
    if (n > 0) out.append(hdr, static_cast<size_t>(n));
    out.append(s.msg, s.len);
    if (out.empty() || out.back() != '\n') out.push_back('\n');
}

void push_tail(Comp c, const std::string& line) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.tail_mtx);
    auto append_one = [&](Comp target) {
        auto& dq = st.tails[static_cast<size_t>(target)];
        if (dq.size() >= 1000) dq.pop_front();
        dq.push_back(line);
    };
    append_one(c);
    if (c != Comp::EMU) append_one(Comp::EMU);
}

void emit_formatted(Comp c, Level lvl, const std::string& line) {
    auto& st = state();
    push_tail(c, line);

    std::lock_guard<std::mutex> lk(st.io_mtx);
    const uint32_t rot = st.cfg.rotate_mb;
    write_bytes_safe(st.comp_files[static_cast<size_t>(Comp::EMU)], line.data(), line.size(), rot);
    if (c != Comp::EMU) {
        write_bytes_safe(st.comp_files[static_cast<size_t>(c)], line.data(), line.size(), rot);
    }
    if (static_cast<uint8_t>(lvl) >= static_cast<uint8_t>(Level::WARN)) {
        write_bytes_safe(st.errors_file, line.data(), line.size(), rot);
    }
    if (static_cast<uint8_t>(lvl) >= static_cast<uint8_t>(st.cfg.console_level)) {
        FILE* con = (static_cast<uint8_t>(lvl) >= static_cast<uint8_t>(Level::ERR)) ? stderr : stdout;
        std::fwrite(line.data(), 1, line.size(), con);
        std::fflush(con);
    }
}

bool is_dedup_eligible(Comp c, Level lvl) {
    if (lvl != Level::WARN && lvl != Level::ERR) return false;
    return c != Comp::SYSCALLS && c != Comp::HLE && c != Comp::PM4;
}

void flush_dedup(std::string& tmp) {
    auto& d = state().dedup;
    if (d.count > 1) {
        LogSlot s{};
        s.timestamp_us = d.last_ts;
        s.flip = d.last_flip;
        s.tid = d.last_tid;
        std::memcpy(s.tname, d.last_tname, sizeof(s.tname));
        s.comp = d.comp;
        s.lvl = d.lvl;
        const int n = std::snprintf(s.msg, sizeof(s.msg), "%s (repeated %llu times)",
                                    d.msg.c_str(), static_cast<unsigned long long>(d.count - 1));
        s.len = static_cast<uint16_t>(std::max(0, std::min<int>(n, static_cast<int>(sizeof(s.msg) - 1))));
        format_line(s, tmp);
        emit_formatted(d.comp, d.lvl, tmp);
    }
    d.count = 0;
    d.msg.clear();
}

void process_slot(const LogSlot& s, std::string& line_buf) {
    auto& d = state().dedup;
    if (is_dedup_eligible(s.comp, s.lvl)) {
        if (d.count > 0 && d.comp == s.comp && d.lvl == s.lvl &&
            d.msg.size() == s.len && std::memcmp(d.msg.data(), s.msg, s.len) == 0) {
            ++d.count;
            d.last_ts = s.timestamp_us;
            d.last_flip = s.flip;
            d.last_tid = s.tid;
            std::memcpy(d.last_tname, s.tname, sizeof(d.last_tname));
            return;
        }
        flush_dedup(line_buf);
        d.comp = s.comp;
        d.lvl = s.lvl;
        d.msg.assign(s.msg, s.len);
        d.count = 1;
        d.last_ts = s.timestamp_us;
        d.last_flip = s.flip;
        d.last_tid = s.tid;
        std::memcpy(d.last_tname, s.tname, sizeof(d.last_tname));
    } else {
        flush_dedup(line_buf);
    }

    format_line(s, line_buf);
    emit_formatted(s.comp, s.lvl, line_buf);
}

void writer_loop() {
    auto& st = state();
    LogSlot slot{};
    std::string line_buf;
    line_buf.reserve(768);

    while (!st.stop_requested.load(std::memory_order_acquire)) {
        bool any = false;
        while (st.ring.try_pop(slot)) {
            any = true;
            process_slot(slot, line_buf);
        }
        const uint64_t fseq = st.flush_seq.load(std::memory_order_acquire);
        if (st.flushed_seq.load(std::memory_order_relaxed) != fseq) {
            flush_dedup(line_buf);
            {
                std::lock_guard<std::mutex> lk(st.io_mtx);
                for (auto& fh : st.comp_files) if (fh.fp) std::fflush(fh.fp);
                if (st.errors_file.fp) std::fflush(st.errors_file.fp);
                if (st.unimpl_file.fp) std::fflush(st.unimpl_file.fp);
                if (st.unresolved_file.fp) std::fflush(st.unresolved_file.fp);
            }
            st.flushed_seq.store(fseq, std::memory_order_release);
        }
        if (!any) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    // Drain final
    while (st.ring.try_pop(slot)) {
        process_slot(slot, line_buf);
    }
    flush_dedup(line_buf);
    std::lock_guard<std::mutex> lk(st.io_mtx);
    for (auto& fh : st.comp_files) { if (fh.fp) { std::fflush(fh.fp); std::fclose(fh.fp); fh.fp = nullptr; } }
    if (st.errors_file.fp)     { std::fflush(st.errors_file.fp);     std::fclose(st.errors_file.fp);     st.errors_file.fp = nullptr; }
    if (st.unimpl_file.fp)     { std::fflush(st.unimpl_file.fp);     std::fclose(st.unimpl_file.fp);     st.unimpl_file.fp = nullptr; }
    if (st.unresolved_file.fp) { std::fflush(st.unresolved_file.fp); std::fclose(st.unresolved_file.fp); st.unresolved_file.fp = nullptr; }
}

std::string lower_str(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

} // namespace

ThreadLogContext& thread_ctx() {
    static thread_local ThreadLogContext ctx = []() {
        ThreadLogContext c{};
        c.tid = current_tid();
        return c;
    }();
    if (ctx.tid == 0) ctx.tid = current_tid();
    return ctx;
}

void set_thread_name(const char* name) {
    auto& ctx = thread_ctx();
    std::snprintf(ctx.name, sizeof(ctx.name), "%s", (name && *name) ? name : "thread");
}

void set_thread_last_hle(const char* lib, const char* fn) {
    auto& ctx = thread_ctx();
    ctx.last_hle_lib = lib;
    ctx.last_hle_fn  = fn;
}

void set_thread_last_syscall(const char* name) {
    thread_ctx().last_syscall = name;
}

const char* comp_name(Comp c) {
    switch (c) {
#define ORBIS_CASE_NAME(name, tag, file) case Comp::name: return tag;
        ORBIS_LOG_COMPONENTS(ORBIS_CASE_NAME)
#undef ORBIS_CASE_NAME
        default: return "UNKNOWN";
    }
}

const char* comp_filename(Comp c) {
    switch (c) {
#define ORBIS_CASE_FILE(name, tag, file) case Comp::name: return file;
        ORBIS_LOG_COMPONENTS(ORBIS_CASE_FILE)
#undef ORBIS_CASE_FILE
        default: return "emu.log";
    }
}

const char* level_name(Level l) {
    switch (l) {
        case Level::TRACE: return "TRACE";
        case Level::DEBUG: return "DEBUG";
        case Level::INFO:  return "INFO";
        case Level::WARN:  return "WARN";
        case Level::ERR:   return "ERROR";
        case Level::FATAL: return "FATAL";
        case Level::OFF:   return "OFF";
        default: return "INFO";
    }
}

Level parse_level(std::string_view s, Level def) {
    const std::string ls = lower_str(s);
    if (ls == "trace" || ls == "0") return Level::TRACE;
    if (ls == "debug" || ls == "1") return Level::DEBUG;
    if (ls == "info"  || ls == "2") return Level::INFO;
    if (ls == "warn"  || ls == "warning" || ls == "3") return Level::WARN;
    if (ls == "error" || ls == "err" || ls == "4") return Level::ERR;
    if (ls == "fatal" || ls == "5") return Level::FATAL;
    if (ls == "off"   || ls == "none" || ls == "6") return Level::OFF;
    return def;
}

bool parse_comp(std::string_view s, Comp& out) {
    const std::string ls = lower_str(s);
#define ORBIS_CMP_COMP(name, tag, file) if (ls == lower_str(tag)) { out = Comp::name; return true; }
    ORBIS_LOG_COMPONENTS(ORBIS_CMP_COMP)
#undef ORBIS_CMP_COMP
    if (ls == "filesystem") { out = Comp::FS; return true; }
    if (ls == "error" || ls == "errors") { out = Comp::EMU; return true; }
    return false;
}

void set_comp_level(Comp c, Level lvl) {
    g_comp_levels[static_cast<size_t>(c)].store(static_cast<uint8_t>(lvl), std::memory_order_relaxed);
}

void set_lib_level(const std::string& lib_name, Level lvl) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.filter_mtx);
    st.lib_levels[lib_name] = lvl;
}

bool is_lib_enabled(const std::string& lib_name, Level lvl) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.filter_mtx);
    auto it = st.lib_levels.find(lib_name);
    if (it != st.lib_levels.end()) return static_cast<uint8_t>(lvl) >= static_cast<uint8_t>(it->second);
    return should_log(Comp::HLE, lvl);
}

void set_nid_level(uint64_t nid, Level lvl) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.filter_mtx);
    st.nid_levels[nid] = lvl;
}

bool is_nid_enabled(uint64_t nid, Level lvl) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.filter_mtx);
    auto it = st.nid_levels.find(nid);
    if (it != st.nid_levels.end()) return static_cast<uint8_t>(lvl) >= static_cast<uint8_t>(it->second);
    return true;
}

void apply_cli_and_env(int argc, char** argv, LogConfig& cfg) {
    const auto& ini = Kernel::EmuConfig::instance();
    cfg.default_level = parse_level(ini.get("log_level", "info"), Level::INFO);
    cfg.console_level = parse_level(ini.get("log_console_level", "info"), Level::INFO);
    cfg.log_everything = ini.get_bool("log_everything", false);
    cfg.async_write = ini.get_bool("log_async", true);
    if (const std::string r = ini.get("log_rotate_mb", ""); !r.empty()) {
        cfg.rotate_mb = static_cast<uint32_t>(std::strtoul(r.c_str(), nullptr, 10));
    }
    if (const std::string d = ini.get("log_dump_period_flips", ""); !d.empty()) {
        cfg.dump_period_flips = static_cast<uint32_t>(std::strtoul(d.c_str(), nullptr, 10));
    }
    if (const std::string dl = ini.get("log_deadlock_timeout", ""); !dl.empty()) {
        cfg.deadlock_timeout_s = static_cast<uint32_t>(std::strtoul(dl.c_str(), nullptr, 10));
    }

    for (size_t i = 0; i < kCompCount; ++i) {
        const Comp c = static_cast<Comp>(i);
        std::string key = "log_" + lower_str(comp_name(c));
        const std::string val = ini.get(key, "");
        if (!val.empty()) {
            set_comp_level(c, parse_level(val, cfg.default_level));
        } else {
            set_comp_level(c, cfg.default_level);
        }
    }

    // CLI override
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--log-everything") {
            cfg.log_everything = true;
        } else if (arg.rfind("--log-level=", 0) == 0) {
            cfg.default_level = parse_level(arg.substr(12), cfg.default_level);
            for (size_t c = 0; c < kCompCount; ++c) set_comp_level(static_cast<Comp>(c), cfg.default_level);
        } else if (arg.rfind("--log-console=", 0) == 0) {
            cfg.console_level = parse_level(arg.substr(14), cfg.console_level);
        } else if (arg.rfind("--log-comp=", 0) == 0) {
            // format: COMP=LEVEL
            std::string_view rest = arg.substr(11);
            size_t eq = rest.find('=');
            Comp c{};
            if (eq != std::string_view::npos && parse_comp(rest.substr(0, eq), c)) {
                set_comp_level(c, parse_level(rest.substr(eq + 1), cfg.default_level));
            }
        } else if (arg.rfind("--log-flips=", 0) == 0) {
            std::string_view rest = arg.substr(12);
            size_t dash = rest.find('-');
            if (dash != std::string_view::npos) {
                cfg.flip_min = std::strtoull(std::string(rest.substr(0, dash)).c_str(), nullptr, 10);
                cfg.flip_max = std::strtoull(std::string(rest.substr(dash + 1)).c_str(), nullptr, 10);
            }
        } else if (arg.rfind("--log-tid=", 0) == 0) {
            cfg.filter_tid = static_cast<uint32_t>(std::strtoul(arg.substr(10).data(), nullptr, 10));
        } else if (arg.rfind("--dump-period=", 0) == 0) {
            cfg.dump_period_flips = static_cast<uint32_t>(std::strtoul(arg.substr(14).data(), nullptr, 10));
        }
    }

    if (cfg.log_everything) {
        cfg.default_level = Level::TRACE;
        for (size_t c = 0; c < kCompCount; ++c) {
            set_comp_level(static_cast<Comp>(c), Level::TRACE);
        }
        if (cfg.dump_period_flips == 0) cfg.dump_period_flips = 300;
    }

    g_flip_min.store(cfg.flip_min, std::memory_order_relaxed);
    g_flip_max.store(cfg.flip_max, std::memory_order_relaxed);
    g_filter_tid.store(cfg.filter_tid, std::memory_order_relaxed);
}

void init_session(const std::string& title_id, const std::string& eboot_path, const LogConfig& cfg) {
    auto& st = state();
    if (st.running.exchange(true)) return;
    st.cfg = cfg;

    std::string tid = title_id;
    if (tid.empty()) {
        tid = "EBOOT_" + sha256_prefix_hex(eboot_path);
    }

    // Horodatage YYYY-MM-DD_HH-MM-SS
    const time_t now_t = std::time(nullptr);
    struct tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &now_t);
#else
    localtime_r(&now_t, &tmv);
#endif
    char ts_buf[32];
    std::snprintf(ts_buf, sizeof(ts_buf), "%04d-%02d-%02d_%02d-%02d-%02d",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec);

    std::error_code ec;
    fs::path base = fs::path(Kernel::EmuConfig::instance().exe_dir()) / "logs" / tid / ts_buf;
    if (!fs::create_directories(base, ec)) {
        // Si dossier déjà existant à la même seconde, ajouter suffixe
        if (fs::exists(base, ec)) {
            base = fs::path(Kernel::EmuConfig::instance().exe_dir()) / "logs" / tid / (std::string(ts_buf) + "_1");
            fs::create_directories(base, ec);
        }
    }
    fs::create_directories(base / "ram_dumps", ec);
    fs::create_directories(base / "framebuffers", ec);
    fs::create_directories(base / "gpu_dumps", ec);
    fs::create_directories(base / "crash", ec);

    st.session_dir_str = base.string();

    {
        std::lock_guard<std::mutex> lk(st.io_mtx);
        for (size_t i = 0; i < kCompCount; ++i) {
            const Comp c = static_cast<Comp>(i);
            open_handle(st.comp_files[i], (base / comp_filename(c)).string());
        }
        open_handle(st.errors_file,     (base / "errors.log").string());
        open_handle(st.unimpl_file,     (base / "unimplemented.log").string());
        open_handle(st.unresolved_file, (base / "imports_unresolved.log").string());
    }

    st.stop_requested.store(false, std::memory_order_release);
    if (cfg.async_write) {
        st.writer = std::thread(writer_loop);
    }
    g_initialized.store(true, std::memory_order_release);
}

const std::string& session_dir() { return state().session_dir_str; }
const LogConfig& config() { return state().cfg; }

void flush() {
    auto& st = state();
    if (!st.running.load(std::memory_order_acquire)) return;
    if (st.cfg.async_write && st.writer.joinable()) {
        const uint64_t target = st.flush_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
        for (int i = 0; i < 500; ++i) {
            if (st.flushed_seq.load(std::memory_order_acquire) >= target) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    } else {
        std::lock_guard<std::mutex> lk(st.io_mtx);
        for (auto& fh : st.comp_files) if (fh.fp) std::fflush(fh.fp);
        if (st.errors_file.fp) std::fflush(st.errors_file.fp);
        if (st.unimpl_file.fp) std::fflush(st.unimpl_file.fp);
        if (st.unresolved_file.fp) std::fflush(st.unresolved_file.fp);
    }
}

void shutdown() {
    auto& st = state();
    if (!st.running.exchange(false)) return;
    g_initialized.store(false, std::memory_order_release);
    st.stop_requested.store(true, std::memory_order_release);
    if (st.writer.joinable()) {
        st.writer.join();
    } else {
        std::lock_guard<std::mutex> lk(st.io_mtx);
        for (auto& fh : st.comp_files) { if (fh.fp) { std::fflush(fh.fp); std::fclose(fh.fp); fh.fp = nullptr; } }
        if (st.errors_file.fp)     { std::fflush(st.errors_file.fp);     std::fclose(st.errors_file.fp);     st.errors_file.fp = nullptr; }
        if (st.unimpl_file.fp)     { std::fflush(st.unimpl_file.fp);     std::fclose(st.unimpl_file.fp);     st.unimpl_file.fp = nullptr; }
        if (st.unresolved_file.fp) { std::fflush(st.unresolved_file.fp); std::fclose(st.unresolved_file.fp); st.unresolved_file.fp = nullptr; }
    }
}

void write_raw(Comp c, Level lvl, const char* msg, size_t len) {
    if (!msg || len == 0) return;
    const auto& ctx = thread_ctx();
    const uint64_t ts = now_us();
    const uint64_t flip = g_flip_count.load(std::memory_order_relaxed);
    auto& st = state();

    if (!g_initialized.load(std::memory_order_acquire)) {
        FILE* con = (static_cast<uint8_t>(lvl) >= static_cast<uint8_t>(Level::ERR)) ? stderr : stdout;
        std::fprintf(con, "[%s][%s] %.*s\n", comp_name(c), level_name(lvl), static_cast<int>(len), msg);
        return;
    }

    if (st.cfg.async_write) {
        if (!st.ring.try_push(c, lvl, ts, flip, ctx.tid, ctx.name, msg, len)) {
            g_dropped_count.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        LogSlot s{};
        s.timestamp_us = ts;
        s.flip = flip;
        s.tid = ctx.tid;
        std::snprintf(s.tname, sizeof(s.tname), "%s", ctx.name);
        s.comp = c;
        s.lvl = lvl;
        const size_t n = std::min(len, kSlotBytes - 1);
        std::memcpy(s.msg, msg, n);
        s.msg[n] = '\0';
        s.len = static_cast<uint16_t>(n);
        std::string line_buf;
        format_line(s, line_buf);
        emit_formatted(c, lvl, line_buf);
    }
}

void writef(Comp c, Level lvl, const char* fmt, ...) {
    char buf[kSlotBytes];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    const size_t len = std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1);
    write_raw(c, lvl, buf, len);
}

void log_unresolved_import(const char* lib, uint64_t nid, const char* name, const char* caller_mod, uint64_t caller_off) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.special_mtx);
    auto& rec = st.unresolved_map[nid];
    const bool first = (rec.count == 0);
    if (first) {
        rec.lib = lib ? lib : "?";
        rec.name = name ? name : "?";
        rec.caller_mod = caller_mod ? caller_mod : "?";
        rec.nid = nid;
        rec.caller_off = caller_off;
    }
    ++rec.count;
    if (first || (rec.count % 100 == 0)) {
        char line[512];
        const int n = std::snprintf(
            line, sizeof(line),
            "NID=0x%016llX lib=%s name=%s caller=%s+0x%llX count=%llu\n",
            static_cast<unsigned long long>(rec.nid),
            rec.lib.c_str(), rec.name.c_str(),
            rec.caller_mod.c_str(), static_cast<unsigned long long>(rec.caller_off),
            static_cast<unsigned long long>(rec.count));
        if (n > 0) {
            std::lock_guard<std::mutex> iolk(st.io_mtx);
            write_bytes_safe(st.unresolved_file, line, static_cast<size_t>(n), st.cfg.rotate_mb);
        }
    }
}

void log_unimplemented(const char* category, const char* key, const char* detail) {
    auto& st = state();
    const std::string k = std::string(category ? category : "?") + ":" + (key ? key : "?");
    std::lock_guard<std::mutex> lk(st.special_mtx);
    auto& rec = st.unimpl_map[k];
    const bool first = (rec.count == 0);
    if (first) {
        rec.category = category ? category : "?";
        rec.key = key ? key : "?";
        rec.detail = detail ? detail : "";
    }
    ++rec.count;
    if (first || (rec.count % 100 == 0)) {
        char line[512];
        const int n = std::snprintf(
            line, sizeof(line),
            "[%s] %s (%s) count=%llu\n",
            rec.category.c_str(), rec.key.c_str(), rec.detail.c_str(),
            static_cast<unsigned long long>(rec.count));
        if (n > 0) {
            std::lock_guard<std::mutex> iolk(st.io_mtx);
            write_bytes_safe(st.unimpl_file, line, static_cast<size_t>(n), st.cfg.rotate_mb);
        }
    }
}

std::string tail_lines(Comp c, size_t max_lines) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.tail_mtx);
    const auto& dq = st.tails[static_cast<size_t>(c)];
    std::string out;
    const size_t start = (dq.size() > max_lines) ? (dq.size() - max_lines) : 0;
    for (size_t i = start; i < dq.size(); ++i) {
        out.append(dq[i]);
    }
    return out;
}

void write_all_tails_to_dir(const std::string& crash_dir, size_t max_lines) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.tail_mtx);
    for (size_t i = 0; i < kCompCount; ++i) {
        const auto& dq = st.tails[i];
        if (dq.empty()) continue;
        const Comp c = static_cast<Comp>(i);
        const std::string path = (fs::path(crash_dir) / ("tail_" + std::string(comp_filename(c)))).string();
        FILE* fp = std::fopen(path.c_str(), "wb");
        if (!fp) continue;
        const size_t start = (dq.size() > max_lines) ? (dq.size() - max_lines) : 0;
        for (size_t j = start; j < dq.size(); ++j) {
            std::fwrite(dq[j].data(), 1, dq[j].size(), fp);
        }
        std::fclose(fp);
    }
}

} // namespace OrbisLog
