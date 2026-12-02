// =========================================================================
// libkernel : systeme de fichiers virtuel (/app0, /savedata0...) et E/S POSIX
// =========================================================================

#include "hle/hle_internal.h"
#include "common/emu_config.h"
#include <optional>
#include <fstream>
#include <iterator>

namespace Kernel {

// =========================================================================
// VFS & Path Translation (/app0, /download0, /temp0, /savedata0, /data)
// =========================================================================

static std::string g_game_root;

// Donnees utilisateur (sauvegardes, /data, /temp0...) : par defaut <jeu>/_emu_vfs, ou
// <user_dir>/<TITLE_ID>/ si "user_dir" est configure (orbis_emu.ini / ORBIS_USER_DIR / launcher).
static std::string g_user_base;

static std::string read_sfo_title_id(const std::string& game_root) {
    std::ifstream f(fs::path(game_root) / "sce_sys" / "param.sfo", std::ios::binary);
    if (!f) return "";
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (b.size() < 20 || b[1] != 'P' || b[2] != 'S' || b[3] != 'F') return "";
    auto u32 = [&](size_t o) { uint32_t v = 0; std::memcpy(&v, &b[o], 4); return v; };
    auto u16 = [&](size_t o) { uint16_t v = 0; std::memcpy(&v, &b[o], 2); return v; };
    const uint32_t kt = u32(8), dt = u32(12), n = u32(16);
    for (uint32_t i = 0; i < n && 20 + i * 16 + 16 <= b.size(); ++i) {
        const size_t e = 20 + i * 16;
        const size_t kp = kt + u16(e), vp = dt + u32(e + 12);
        if (kp >= b.size() || vp >= b.size()) continue;
        if (std::strcmp(reinterpret_cast<const char*>(&b[kp]), "TITLE_ID") == 0) {
            std::string v(reinterpret_cast<const char*>(&b[vp]), std::min<size_t>(u32(e + 4), b.size() - vp));
            while (!v.empty() && v.back() == '\0') v.pop_back();
            return v;
        }
    }
    return "";
}

void SyscallManager::set_game_root(const std::string& path) {
    g_game_root = path;
    std::cout << "[VFS] Racine de l'application PS4 configuree : " << g_game_root << "\n";
    g_user_base.clear();
    const std::string user_dir = EmuConfig::instance().get("user_dir");
    if (!user_dir.empty()) {
        std::string id = read_sfo_title_id(path);
        if (id.empty()) id = fs::path(path).filename().string();
        for (char& ch : id) if (ch == '/' || ch == '\\' || ch == ':') ch = '_';
        g_user_base = (fs::path(user_dir) / id).string();
        std::error_code ec;
        fs::create_directories(g_user_base, ec);
        std::cout << "[VFS] Donnees utilisateur : " << g_user_base << "\n";
    }
}

const std::string& SyscallManager::get_game_root() const {
    return g_game_root;
}

// Points de montage dynamiques (sauvegardes : /savedata0.. -> dossier de la sauvegarde montee)
static std::mutex g_mount_mtx;
static std::unordered_map<std::string, std::string> g_mounts;
void vfs_set_mount(const std::string& ps4_prefix, const std::string& host_dir) {
    std::lock_guard<std::mutex> lk(g_mount_mtx);
    if (host_dir.empty()) g_mounts.erase(ps4_prefix); else g_mounts[ps4_prefix] = host_dir;
}

static std::string translate_ps4_path(const char* path) {
    if (!path) return "";
    std::string p(path);
    {
        std::lock_guard<std::mutex> lk(g_mount_mtx);
        for (const auto& [pre, host] : g_mounts) {
            if (p == pre || (p.size() > pre.size() && p.compare(0, pre.size(), pre) == 0 && p[pre.size()] == '/')) {
                std::string rest = p.substr(pre.size());
                while (!rest.empty() && rest[0] == '/') rest.erase(rest.begin());
                return rest.empty() ? host : (fs::path(host) / rest).string();
            }
        }
    }
    std::string root = g_game_root.empty() ? "." : g_game_root;

    auto map_sub = [&](const std::string& prefix, const std::string& vfs_sub) -> std::string {
        std::string rest = (p.size() > prefix.size()) ? p.substr(prefix.size()) : "";
        while (!rest.empty() && (rest[0] == '/' || rest[0] == '\\')) rest.erase(rest.begin());
        fs::path base = vfs_sub.empty() ? fs::path(root)
                      : (g_user_base.empty() ? (fs::path(root) / "_emu_vfs" / vfs_sub) : (fs::path(g_user_base) / vfs_sub));
        return rest.empty() ? base.string() : (base / rest).string();
    };

    // Bibliotheques systeme de la console : dossier des sysmodules (.sprx dechiffres)
    for (const char* sys : {"/system/common/lib", "/system/priv/lib", "/system_ex/common_ex/lib", "/system_ex/priv_ex/lib"}) {
        const std::string pre(sys);
        if (p == pre || p.rfind(pre + "/", 0) == 0) {
            static const std::string sysdir = [] {
                std::string d = EmuConfig::instance().get("sysmodules_dir");
                if (d.empty() || !fs::is_directory(d)) {
                    const fs::path exe_dir = fs::path(EmuConfig::instance().exe_dir()) / "sys_modules";
                    if (fs::is_directory(exe_dir)) d = exe_dir.string();
                    else if (const char* up = std::getenv("USERPROFILE")) d = (fs::path(up) / "Documents" / "OrbisEmu" / "sys_modules").string();
                }
                return d;
            }();
            const std::string rest = p.size() > pre.size() ? p.substr(pre.size() + 1) : "";
            return rest.empty() ? sysdir : (fs::path(sysdir) / rest).string();
        }
    }
    if (p == "/app0" || p.rfind("/app0/", 0) == 0)         return map_sub("/app0", "");
    if (p == "/archive/mount/point" || p.rfind("/archive/mount/point/", 0) == 0) {
        return map_sub("/archive/mount/point", "");
    }
    if (p == "/download0" || p.rfind("/download0/", 0) == 0) return map_sub("/download0", "download0");
    if (p == "/temp0" || p.rfind("/temp0/", 0) == 0)         return map_sub("/temp0", "temp0");
    if (p == "/savedata0" || p.rfind("/savedata0/", 0) == 0) return map_sub("/savedata0", "savedata0");
    if (p == "/data" || p.rfind("/data/", 0) == 0)           return map_sub("/data", "data");
    if (p == "/user" || p.rfind("/user/", 0) == 0)           return map_sub("/user", "user");
    return p;
}

std::string vfs_translate_path(const char* ps4_path) { return translate_ps4_path(ps4_path); }
std::string vfs_user_base() {
    if (!g_user_base.empty()) return g_user_base;
    return (fs::path(g_game_root.empty() ? "." : g_game_root) / "_emu_vfs").string();
}

// Structure exacte PS4 / FreeBSD struct stat (120 octets)
#pragma pack(push, 1)

struct ps4_stat_t {
    uint32_t       st_dev;
    uint32_t       st_ino;
    uint16_t       st_mode;
    uint16_t       st_nlink;
    uint32_t       st_uid;
    uint32_t       st_gid;
    uint32_t       st_rdev;
    ps4_timespec_t st_atim;
    ps4_timespec_t st_mtim;
    ps4_timespec_t st_ctim;
    int64_t        st_size;     // offset 0x48
    int64_t        st_blocks;   // offset 0x50
    uint32_t       st_blksize;  // offset 0x58
    uint32_t       st_flags;    // offset 0x5c
    uint32_t       st_gen;      // offset 0x60
    int32_t        st_lspare;   // offset 0x64
    ps4_timespec_t st_birthtim; // offset 0x68
};
#pragma pack(pop)
static_assert(sizeof(ps4_stat_t) == 120, "ps4_stat_t must be 120 bytes");

struct VirtualDirHandle {
    std::string path;
    struct Entry {
        std::string name;
        bool is_dir = false;
    };
    std::vector<Entry> entries;
    size_t cursor = 0;
};

enum class VirtualDevType { URandom, Zero, Null };
static std::mutex g_vfs_mutex;
static std::unordered_map<int, VirtualDirHandle> g_dir_fds;
static std::unordered_map<int, VirtualDevType> g_dev_fds;
static int g_next_dir_fd = 10000;
static std::unordered_map<int, std::string> g_fd_paths;
static std::unordered_map<int, int> g_fd_cloexec;
static std::unordered_map<int, int> g_fd_status_flags;

struct iovec_t {
    void*  iov_base;
    size_t iov_len;
};

// =========================================================================
// Real File / Directory / Console VFS Implementation
// =========================================================================

static int SYSV_ABI hle_open(const char* path, int flags, int mode) {
    (void)mode;
    if (!path) {
        t_errno = 14; // EFAULT
        restore_current_tcb_fs();
        return -1;
    }

    if (std::strcmp(path, "/dev/urandom") == 0 || std::strcmp(path, "/dev/random") == 0 ||
        std::strcmp(path, "/dev/zero") == 0 || std::strcmp(path, "/dev/null") == 0) {
        std::lock_guard<std::mutex> lock(g_vfs_mutex);
        int fd = g_next_dir_fd++;
        VirtualDevType dt = (std::strcmp(path, "/dev/zero") == 0) ? VirtualDevType::Zero
                          : (std::strcmp(path, "/dev/null") == 0) ? VirtualDevType::Null
                          : VirtualDevType::URandom;
        g_dev_fds[fd] = dt;
        restore_current_tcb_fs();
        return fd;
    }

    std::string real_path = translate_ps4_path(path);
    std::error_code ec;

    // Gerer ouverture de repertoire (FreeBSD/PS4 autorise open() sur un dossier + getdirentries)
    if (fs::exists(real_path, ec) && fs::is_directory(real_path, ec)) {
        VirtualDirHandle dh;
        dh.path = real_path;
        dh.entries.push_back({".", true});
        dh.entries.push_back({"..", true});
        for (const auto& entry : fs::directory_iterator(real_path, ec)) {
            dh.entries.push_back({entry.path().filename().string(), entry.is_directory(ec)});
        }
        std::lock_guard<std::mutex> lock(g_vfs_mutex);
        int fd = g_next_dir_fd++;
        g_dir_fds[fd] = std::move(dh);
        restore_current_tcb_fs();
        return fd;
    }

    // FreeBSD O_CREAT=0x0200, O_TRUNC=0x0400, O_EXCL=0x0800, O_APPEND=0x0008
    bool want_create = (flags & 0x0200) != 0;
    if (want_create) {
        fs::path p(real_path);
        if (p.has_parent_path()) {
            fs::create_directories(p.parent_path(), ec);
        }
    }

    static const bool s_log_open = std::getenv("ORBIS_LOG_OPEN") != nullptr;
    if (s_log_open ||
        real_path.find("2048_save") != std::string::npos ||
        real_path.find(".prx") != std::string::npos ||
        real_path.find(".wav") != std::string::npos ||
        real_path.find("debug.log") != std::string::npos) {
        std::cout << "[HLE - open] Ouverture : " << path << " -> " << real_path << "\n";
    }

#ifdef _WIN32
    int host_flags = _O_BINARY;
    int access_mode = flags & 3;
    if (access_mode == 0) host_flags |= _O_RDONLY;
    else if (access_mode == 1) host_flags |= _O_WRONLY;
    else host_flags |= _O_RDWR;
    if (flags & 0x0008) host_flags |= _O_APPEND;
    if (flags & 0x0200) host_flags |= _O_CREAT;
    if (flags & 0x0400) host_flags |= _O_TRUNC;
    if (flags & 0x0800) host_flags |= _O_EXCL;
    int fd = _open(real_path.c_str(), host_flags, _S_IREAD | _S_IWRITE);
    if (fd < 0) {
        t_errno = errno ? errno : 2; // ENOENT
    } else {
        std::lock_guard<std::mutex> lock(g_vfs_mutex);
        g_fd_paths[fd] = real_path;
    }
#else
    int host_flags = flags & 3;
    if (flags & 0x0008) host_flags |= O_APPEND;
    if (flags & 0x0200) host_flags |= O_CREAT;
    if (flags & 0x0400) host_flags |= O_TRUNC;
    if (flags & 0x0800) host_flags |= O_EXCL;
    int fd = ::open(real_path.c_str(), host_flags, mode ? mode : 0644);
    if (fd < 0) t_errno = errno ? errno : 2;
    else {
        std::lock_guard<std::mutex> lock(g_vfs_mutex);
        g_fd_paths[fd] = real_path;
    }
#endif
    HLE_DBG("VFS", "open('" << path << "', flags=0x" << std::hex << flags << std::dec << ") -> " << fd << " (" << real_path << ")");
    restore_current_tcb_fs();
    return fd;
}

static int SYSV_ABI hle_sceKernelOpen(const char* path, int flags, int mode) {
    int fd = hle_open(path, flags, mode);
    if (fd < 0) return -0x7FFDFFFE; // SCE_KERNEL_ERROR_ENOENT (0x80020002)
    return fd;
}

struct Ps4IoVec {
    const void* iov_base;
    size_t      iov_len;
};


static int64_t SYSV_ABI hle_write(int fd, const void* buf, size_t count) {
    if (!buf || count == 0) return 0;
    const char* str = reinterpret_cast<const char*>(buf);
    int64_t ret = 0;

    if (fd < 0) {
        t_errno = 9; // EBADF
        restore_current_tcb_fs();
        return -1;
    }
    if (fd >= 0 && fd <= 2) {
        std::cout.write(str, count);
        std::cout.flush();
        ret = static_cast<int64_t>(count);
    } else {
        std::lock_guard<std::mutex> lock(g_vfs_mutex);
        if (g_dev_fds.find(fd) != g_dev_fds.end()) {
            restore_current_tcb_fs();
            return static_cast<int64_t>(count);
        }
#ifdef _WIN32
        const unsigned int chunk = static_cast<unsigned int>(std::min<size_t>(count, 0x7FFFFFFFu));
        int res = _write(fd, buf, chunk);
        if (res >= 0) {
            ret = res;
        } else {
            t_errno = errno ? errno : 9;
            HLE_ERR("VFS", "_write ECHEC fd=" << fd << " count=" << count << " errno=" << t_errno);
            ret = -1;
        }
#else
        int64_t res = ::write(fd, buf, count);
        if (res >= 0) {
            ::fsync(fd);
            ret = res;
        } else {
            ret = -1;
        }
#endif
    }

    restore_current_tcb_fs();
    return ret;
}

static int64_t SYSV_ABI hle_sceKernelWrite(int fd, const void* buf, size_t count) {
    int64_t r = hle_write(fd, buf, count);
    return (r < 0) ? -0x7FFDFFF7 : r;
}
static int64_t SYSV_ABI hle_writev(int fd, const Ps4IoVec* iov, int iovcnt) {
    if (!iov || iovcnt <= 0) return 0;
    int64_t total_written = 0;

    for (int i = 0; i < iovcnt; ++i) {
        if (!iov[i].iov_base || iov[i].iov_len == 0) continue;
        int64_t w = hle_write(fd, iov[i].iov_base, iov[i].iov_len);
        if (w < 0) {
            return (total_written > 0) ? total_written : -1;
        }
        total_written += w;
    }
    return total_written;
}

static int64_t SYSV_ABI hle_read(int fd, void* buf, size_t count) {
    TRACE_WAIT("read", fd);
    TRACE_TICK("read");
    if (!buf || count == 0) return 0;
    std::unique_lock<std::mutex> lock(g_vfs_mutex);
    auto dev_it = g_dev_fds.find(fd);
    if (dev_it != g_dev_fds.end()) {
        if (dev_it->second == VirtualDevType::Null) {
            restore_current_tcb_fs();
            return 0;
        }
        if (dev_it->second == VirtualDevType::Zero) {
            std::memset(buf, 0, count);
            restore_current_tcb_fs();
            return static_cast<int64_t>(count);
        }
        static uint64_t rng_state = static_cast<uint64_t>(
            std::chrono::high_resolution_clock::now().time_since_epoch().count()) ^ 0x9E3779B97F4A7C15ULL;
        uint8_t* dst = reinterpret_cast<uint8_t*>(buf);
        for (size_t i = 0; i < count; ++i) {
            rng_state ^= rng_state >> 12;
            rng_state ^= rng_state << 25;
            rng_state ^= rng_state >> 27;
            dst[i] = static_cast<uint8_t>((rng_state * 0x2545F4914F6CDD1DULL) >> 56);
        }
        restore_current_tcb_fs();
        return static_cast<int64_t>(count);
    }
    if (fd < 0) {
        t_errno = 9; // EBADF
        restore_current_tcb_fs();
        return -1;
    }
#ifdef _WIN32
    int64_t res = -1;
    {
        ScopedWaitGuard wg([]() {});
        const unsigned int chunk = static_cast<unsigned int>(std::min<size_t>(count, 0x7FFFFFFFu));
        res = _read(fd, buf, chunk);
    }
#else
    int64_t res = -1;
    {
        ScopedWaitGuard wg([]() {});
        res = ::read(fd, buf, count);
    }
#endif
    if (res < 0) t_errno = errno ? errno : 9;
    lock.unlock();
    if (has_pending_exception()) deliver_pending_exception_on_current_thread();
    restore_current_tcb_fs();
    return res;
}

static int64_t SYSV_ABI hle_sceKernelRead(int fd, void* buf, size_t count) {
    int64_t r = hle_read(fd, buf, count);
    return (r < 0) ? -0x7FFDFFF7 : r;
}

#ifdef _WIN32
// Handles "overlapped" dedies aux lectures positionnelles (pread), un par fd
static std::mutex g_pos_mutex;
static std::unordered_map<int, HANDLE> g_pos_handles;
static HANDLE positional_handle(int fd) {
    std::lock_guard<std::mutex> lk(g_pos_mutex);
    auto it = g_pos_handles.find(fd);
    if (it != g_pos_handles.end()) return it->second;
    HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    HANDLE ph = nullptr;
    if (h != INVALID_HANDLE_VALUE && h) {
        ph = ReOpenFile(h, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_FLAG_OVERLAPPED);
        if (ph == INVALID_HANDLE_VALUE) ph = nullptr;
    }
    g_pos_handles[fd] = ph; // nullptr = repli sur lseek/read
    return ph;
}
static void close_positional_handle(int fd) {
    std::lock_guard<std::mutex> lk(g_pos_mutex);
    auto it = g_pos_handles.find(fd);
    if (it != g_pos_handles.end()) { if (it->second) CloseHandle(it->second); g_pos_handles.erase(it); }
}
#endif

static int64_t SYSV_ABI hle_pread(int fd, void* buf, size_t count, int64_t offset) {
    TRACE_WAIT("pread", fd);
    TRACE_TICK("pread");
    if (!buf || count == 0) return 0;
    static const bool s_ptrace = std::getenv("ORBIS_TRACE_WAIT") != nullptr;
    const auto s_t0 = std::chrono::steady_clock::now();
    struct PLog { int fd; size_t n; int64_t off; std::chrono::steady_clock::time_point t0; ~PLog() {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (ms >= 100) std::cout << "[TL] PREAD fd=" << fd << " octets=" << n << " off=" << off << " ms=" << ms << "\n"; } };
    std::optional<PLog> plog;
    if (s_ptrace) plog.emplace(PLog{fd, count, offset, s_t0});
#ifdef _WIN32
    // Lecture positionnelle SANS verrou global ni deplacement du curseur : un second handle
    // "overlapped" par fd (ReOpenFile) permet des lectures en parallele. Avant, toutes les
    // lectures passaient par g_vfs_mutex + lseek/read/lseek : avec le streaming de P.T. (Fios,
    // plusieurs threads), une lecture de 2 Ko attendait jusqu'a 500 ms.
    static const bool s_no_pos = std::getenv("ORBIS_NO_POSREAD") != nullptr;
    if (HANDLE ph = s_no_pos ? nullptr : positional_handle(fd)) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(static_cast<uint64_t>(offset) & 0xFFFFFFFFu);
        ov.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(offset) >> 32);
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD got = 0;
        BOOL ok = FALSE;
        {
            ScopedWaitGuard wg([]() {});
            ok = ReadFile(ph, buf, static_cast<DWORD>(std::min<size_t>(count, 0x7FFFF000u)), &got, &ov);
            if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(ph, &ov, &got, TRUE);
        }
        const DWORD err = ok ? 0 : GetLastError();
        if (ov.hEvent) CloseHandle(ov.hEvent);
        if (has_pending_exception()) deliver_pending_exception_on_current_thread();
        restore_current_tcb_fs();
        if (ok || err == ERROR_HANDLE_EOF) return static_cast<int64_t>(got);
        t_errno = 5; // EIO
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    int64_t old_pos = _lseeki64(fd, 0, SEEK_CUR);
    if (old_pos < 0 || _lseeki64(fd, offset, SEEK_SET) < 0) {
        t_errno = errno ? errno : 9;
        restore_current_tcb_fs();
        return -1;
    }
    int64_t res = _read(fd, buf, static_cast<unsigned int>(count));
    _lseeki64(fd, old_pos, SEEK_SET);
#else
    int64_t res = ::pread(fd, buf, count, offset);
#endif
    if (res < 0) t_errno = errno ? errno : 9;
    restore_current_tcb_fs();
    return res;
}

static int64_t SYSV_ABI hle_pwrite(int fd, const void* buf, size_t count, int64_t offset) {
    if (!buf || count == 0) return 0;
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
#ifdef _WIN32
    int64_t old_pos = _lseeki64(fd, 0, SEEK_CUR);
    if (old_pos < 0 || _lseeki64(fd, offset, SEEK_SET) < 0) {
        t_errno = errno ? errno : 9;
        restore_current_tcb_fs();
        return -1;
    }
    int64_t res = _write(fd, buf, static_cast<unsigned int>(count));
    _lseeki64(fd, old_pos, SEEK_SET);
#else
    int64_t res = ::pwrite(fd, buf, count, offset);
#endif
    restore_current_tcb_fs();
    return res;
}

static int64_t SYSV_ABI hle_readv(int fd, const iovec_t* iov, int iovcnt) {
    if (!iov || iovcnt <= 0) return 0;
    int64_t total = 0;
    for (int i = 0; i < iovcnt; ++i) {
        if (iov[i].iov_base && iov[i].iov_len > 0) {
            int64_t n = hle_read(fd, iov[i].iov_base, iov[i].iov_len);
            if (n <= 0) break;
            total += n;
        }
    }
    restore_current_tcb_fs();
    return total;
}

static int SYSV_ABI hle_close(int fd) {
    if (net_close_if_socket(fd)) { restore_current_tcb_fs(); return 0; }
#ifdef _WIN32
    close_positional_handle(fd);
#endif
    if (fd < 0) {
        t_errno = 9; // EBADF
        restore_current_tcb_fs();
        return -1;
    }
    if (fd <= 2) {
        restore_current_tcb_fs();
        return 0;
    }
    int res = 0;
    {
        std::lock_guard<std::mutex> lock(g_vfs_mutex);
        auto dit = g_dir_fds.find(fd);
        if (dit != g_dir_fds.end()) {
            g_dir_fds.erase(dit);
            restore_current_tcb_fs();
            return 0;
        }
        auto dev_it = g_dev_fds.find(fd);
        if (dev_it != g_dev_fds.end()) {
            g_dev_fds.erase(dev_it);
            restore_current_tcb_fs();
            return 0;
        }
        g_fd_paths.erase(fd);
        g_fd_cloexec.erase(fd);
        g_fd_status_flags.erase(fd);
#ifdef _WIN32
        res = _close(fd);
#else
        res = ::close(fd);
#endif
    }
    restore_current_tcb_fs();
    return res;
}

static int64_t SYSV_ABI hle_lseek(int fd, int64_t offset, int whence) {
    if (fd < 0) {
        t_errno = 9;
        restore_current_tcb_fs();
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
#ifdef _WIN32
    int64_t res = _lseeki64(fd, offset, whence);
#else
    int64_t res = ::lseek(fd, offset, whence);
#endif
    if (res < 0) t_errno = errno ? errno : 22;
    restore_current_tcb_fs();
    return res;
}

static int fill_ps4_stat_from_path(const std::string& real_path, ps4_stat_t* psb) {
    std::memset(psb, 0, sizeof(ps4_stat_t));
    std::error_code ec;
    if (!fs::exists(real_path, ec)) {
        t_errno = 2; // ENOENT
        return -1;
    }
    psb->st_dev     = 1;
    psb->st_ino     = static_cast<uint32_t>(std::hash<std::string>{}(real_path) & 0x7FFFFFFF) + 1;
    psb->st_nlink   = 1;
    psb->st_blksize = 4096;
    if (fs::is_directory(real_path, ec)) {
        psb->st_mode = 0040755; // S_IFDIR | 0755
        psb->st_size = 0;
    } else {
        psb->st_mode = 0100644; // S_IFREG | 0644
        psb->st_size = static_cast<int64_t>(fs::file_size(real_path, ec));
        psb->st_blocks = (psb->st_size + 511) / 512;
    }
    return 0;
}

static int SYSV_ABI hle_stat(const char* path, void* sb) {
    if (path && std::getenv("ORBIS_LOG_OPEN")) std::cout << "[HLE - stat] " << path << "\n";
    if (!path || !sb) { t_errno = 14; return -1; }
    std::string real_path = translate_ps4_path(path);
    int res = fill_ps4_stat_from_path(real_path, reinterpret_cast<ps4_stat_t*>(sb));
    restore_current_tcb_fs();
    return res;
}

static int SYSV_ABI hle_sceKernelStat(const char* path, void* sb) {
    int r = hle_stat(path, sb);
    return (r < 0) ? -0x7FFDFFFE : 0;
}

static int SYSV_ABI hle_fstat(int fd, void* sb) {
    if (!sb) { t_errno = 14; return -1; }
    auto* psb = reinterpret_cast<ps4_stat_t*>(sb);
    std::memset(psb, 0, sizeof(ps4_stat_t));

    if (fd >= 0 && fd <= 2) {
        psb->st_mode = 0020666; // S_IFCHR
        psb->st_blksize = 4096;
        restore_current_tcb_fs();
        return 0;
    }

    {
        std::lock_guard<std::mutex> lock(g_vfs_mutex);
        auto dit = g_dir_fds.find(fd);
        if (dit != g_dir_fds.end()) {
            int r = fill_ps4_stat_from_path(dit->second.path, psb);
            restore_current_tcb_fs();
            return r;
        }
        if (g_dev_fds.find(fd) != g_dev_fds.end()) {
            psb->st_mode = 0020666; // S_IFCHR
            psb->st_blksize = 4096;
            restore_current_tcb_fs();
            return 0;
        }
    }

#ifdef _WIN32
    struct _stat64 hsb;
    if (_fstat64(fd, &hsb) == 0) {
        psb->st_dev     = 1;
        psb->st_ino     = static_cast<uint32_t>(fd + 100);
        psb->st_nlink   = 1;
        psb->st_mode    = static_cast<uint16_t>(hsb.st_mode);
        psb->st_size    = hsb.st_size;
        psb->st_blocks  = (hsb.st_size + 511) / 512;
        psb->st_blksize = 4096;
        psb->st_atim.tv_sec = hsb.st_atime;
        psb->st_mtim.tv_sec = hsb.st_mtime;
        psb->st_ctim.tv_sec = hsb.st_ctime;
        restore_current_tcb_fs();
        return 0;
    }
#else
    struct stat hsb;
    if (::fstat(fd, &hsb) == 0) {
        psb->st_dev     = static_cast<uint32_t>(hsb.st_dev);
        psb->st_ino     = static_cast<uint32_t>(hsb.st_ino);
        psb->st_nlink   = static_cast<uint16_t>(hsb.st_nlink);
        psb->st_mode    = static_cast<uint16_t>(hsb.st_mode);
        psb->st_size    = hsb.st_size;
        psb->st_blocks  = hsb.st_blocks;
        psb->st_blksize = 4096;
        restore_current_tcb_fs();
        return 0;
    }
#endif
    t_errno = 9; // EBADF
    restore_current_tcb_fs();
    return -1;
}

static int SYSV_ABI hle_sceKernelFstat(int fd, void* sb) {
    int r = hle_fstat(fd, sb);
    return (r < 0) ? -0x7FFDFFF7 : 0; // EBADF
}

static int SYSV_ABI hle_getdirentries(int fd, char* buf, int nbytes, int64_t* basep) {
    if (!buf || nbytes <= 0) return -1;
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    auto it = g_dir_fds.find(fd);
    if (it == g_dir_fds.end()) {
        t_errno = 9;
        restore_current_tcb_fs();
        return -1;
    }

    auto& dh = it->second;
    int bytes_written = 0;
    while (dh.cursor < dh.entries.size()) {
        const auto& ent = dh.entries[dh.cursor];
        size_t namelen = std::min<size_t>(ent.name.size(), 255);
        uint16_t reclen = static_cast<uint16_t>((8 + namelen + 1 + 3) & ~3);
        if (bytes_written + reclen > nbytes) break;

        uint8_t* dst = reinterpret_cast<uint8_t*>(buf + bytes_written);
        std::memset(dst, 0, reclen);
        uint32_t fileno = static_cast<uint32_t>(dh.cursor + 1);
        std::memcpy(dst + 0, &fileno, 4);
        std::memcpy(dst + 4, &reclen, 2);
        dst[6] = ent.is_dir ? 4 : 8; // DT_DIR=4, DT_REG=8
        dst[7] = static_cast<uint8_t>(namelen);
        std::memcpy(dst + 8, ent.name.data(), namelen);

        bytes_written += reclen;
        dh.cursor++;
    }
    if (basep) *basep = static_cast<int64_t>(dh.cursor);
    restore_current_tcb_fs();
    return bytes_written;
}

static int SYSV_ABI hle_mkdir(const char* path, int mode) {
    (void)mode;
    if (!path) return -1;
    std::error_code ec;
    bool ok = fs::create_directories(translate_ps4_path(path), ec);
    restore_current_tcb_fs();
    return (ok || !ec) ? 0 : -1;
}

static int SYSV_ABI hle_sceKernelMkdir(const char* path, int mode) {
    return hle_mkdir(path, mode);
}

static int SYSV_ABI hle_rmdir(const char* path) {
    if (!path) return -1;
    std::error_code ec;
    fs::remove(translate_ps4_path(path), ec);
    restore_current_tcb_fs();
    return ec ? -1 : 0;
}

static int SYSV_ABI hle_unlink(const char* path) {
    if (!path) return -1;
    std::error_code ec;
    fs::remove(translate_ps4_path(path), ec);
    restore_current_tcb_fs();
    return ec ? -1 : 0;
}

static int SYSV_ABI hle_rename(const char* oldpath, const char* newpath) {
    if (!oldpath || !newpath) return -1;
    std::error_code ec;
    fs::rename(translate_ps4_path(oldpath), translate_ps4_path(newpath), ec);
    restore_current_tcb_fs();
    return ec ? -1 : 0;
}

static int SYSV_ABI hle_ftruncate(int fd, int64_t length) {
#ifdef _WIN32
    int r = _chsize_s(fd, length);
    restore_current_tcb_fs();
    return r == 0 ? 0 : -1;
#else
    int r = ::ftruncate(fd, length);
    restore_current_tcb_fs();
    return r;
#endif
}

static int SYSV_ABI hle_truncate(const char* path, int64_t length) {
    if (!path) return -1;
    std::error_code ec;
    fs::resize_file(translate_ps4_path(path), static_cast<uintmax_t>(length), ec);
    restore_current_tcb_fs();
    return ec ? -1 : 0;
}

static int SYSV_ABI hle_fsync(int fd) {
    (void)fd;
    return 0;
}

static int SYSV_ABI hle_chmod(const char* path, int mode) {
    (void)path; (void)mode;
    return 0;
}

static bool vfs_is_valid_fd_locked(int fd) {
    if (fd >= 0 && fd <= 2) return true;
    return g_fd_paths.count(fd) || g_dir_fds.count(fd) || g_dev_fds.count(fd);
}

static int SYSV_ABI hle_fcntl(int fd, int cmd, int64_t arg) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    if (!vfs_is_valid_fd_locked(fd)) {
        t_errno = 9; // EBADF
        return -1;
    }
    switch (cmd) {
        case 0: // F_DUPFD
        case 17: { // F_DUPFD_CLOEXEC
            int newfd = -1;
            if (g_fd_paths.count(fd)) {
#ifdef _WIN32
                newfd = _dup(fd);
#else
                newfd = ::fcntl(fd, F_DUPFD, static_cast<int>(arg));
#endif
                if (newfd >= 0) g_fd_paths[newfd] = g_fd_paths[fd];
            } else if (g_dir_fds.count(fd)) {
                newfd = g_next_dir_fd++;
                g_dir_fds[newfd] = g_dir_fds[fd];
            } else if (g_dev_fds.count(fd)) {
                newfd = g_next_dir_fd++;
                g_dev_fds[newfd] = g_dev_fds[fd];
            }
            if (newfd < 0) { t_errno = 9; return -1; }
            if (cmd == 17) g_fd_cloexec[newfd] = 1;
            return newfd;
        }
        case 1: // F_GETFD
            return g_fd_cloexec[fd];
        case 2: // F_SETFD
            g_fd_cloexec[fd] = static_cast<int>(arg) & 1;
            return 0;
        case 3: // F_GETFL
            return g_fd_status_flags[fd];
        case 4: // F_SETFL
            g_fd_status_flags[fd] = static_cast<int>(arg);
            return 0;
        default:
            return 0;
    }
}

static int SYSV_ABI hle_ioctl(int fd, unsigned long request, void* arg) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    if (!vfs_is_valid_fd_locked(fd)) {
        t_errno = 9; // EBADF
        return -1;
    }
    if (request == 0x4004667Fu && arg) { // FIONREAD
        int avail = 0;
        if (g_fd_paths.count(fd)) {
#ifdef _WIN32
            int64_t cur = _telli64(fd);
            int64_t len = _filelengthi64(fd);
            if (cur >= 0 && len > cur) {
                avail = static_cast<int>(std::min<int64_t>(len - cur, INT32_MAX));
            }
#endif
        }
        *reinterpret_cast<int*>(arg) = avail;
        return 0;
    }
    if (request == 0x8004667Eu && arg) { // FIONBIO
        int nb = *reinterpret_cast<const int*>(arg);
        if (nb) g_fd_status_flags[fd] |= 0x4; else g_fd_status_flags[fd] &= ~0x4;
        return 0;
    }
    return 0;
}

// poll() : aucun descripteur (socket/pipe) n'est jamais pret -> attendre le timeout puis 0.
// Un timeout negatif (attente infinie) est borne pour ne pas geler le thread appelant.
struct ps4_pollfd { int32_t fd; int16_t events; int16_t revents; };
static int SYSV_ABI hle_poll(ps4_pollfd* fds, uint32_t nfds, int timeout_ms) {
    for (uint32_t i = 0; fds && i < nfds; ++i) fds[i].revents = 0;
    int ms = (timeout_ms < 0) ? 100 : std::min(timeout_ms, 1000);
    if (ms > 0) interruptible_sleep_ns(std::chrono::milliseconds(ms));
    restore_current_tcb_fs();
    return 0;
}

// select() : meme principe que poll(), aucun descripteur n'est jamais pret.
static int SYSV_ABI hle_select(int nfds, void* readfds, void* writefds, void* exceptfds, const int64_t* timeout) {
    (void)nfds;
    // fd_set FreeBSD = 1024 bits : on vide les ensembles (aucun fd pret)
    for (void* set : {readfds, writefds, exceptfds}) if (set) std::memset(set, 0, 128);
    int64_t us = timeout ? (timeout[0] * 1000000LL + timeout[1]) : 100000LL;
    us = std::clamp<int64_t>(us, 0, 1000000LL);
    if (us > 0) interruptible_sleep_ns(std::chrono::microseconds(us));
    restore_current_tcb_fs();
    return 0;
}

// Utilise par les unwinders C++ pour detecter un trampoline de signal : jamais le cas ici.
static int SYSV_ABI hle__is_signal_return(const void* pc) { (void)pc; return 0; }

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// getdents(fd, buf, n) = getdirentries sans position de base
static int SYSV_ABI hle_getdents(int fd, char* buf, int nbytes) {
    int64_t base = 0;
    return hle_getdirentries(fd, buf, nbytes, &base);
}
static int SYSV_ABI hle_sceKernelChmod(const char* path, int mode) {
    return hle_chmod(path, mode) == 0 ? 0 : static_cast<int>(0x80020000u + static_cast<uint32_t>(t_errno ? t_errno : 2));
}
// utimes(path, struct timeval[2]) : timeval FreeBSD = {int64 sec, int64 usec}
struct ps4_timeval { int64_t tv_sec; int64_t tv_usec; };
static int SYSV_ABI hle_utimes(const char* path, const ps4_timeval* tv) {
    if (!path) { t_errno = 14; return -1; }
    const std::string host = translate_ps4_path(path);
    std::error_code ec;
    if (!fs::exists(host, ec)) { t_errno = 2; return -1; }
    const auto mt = tv ? std::chrono::system_clock::time_point(std::chrono::seconds(tv[1].tv_sec) + std::chrono::microseconds(tv[1].tv_usec))
                       : std::chrono::system_clock::now();
    fs::last_write_time(host, fs::file_time_type::clock::now() + std::chrono::duration_cast<fs::file_time_type::duration>(mt - std::chrono::system_clock::now()), ec);
    return ec ? -1 : 0;
}
static int SYSV_ABI hle_sceKernelUtimes(const char* path, const ps4_timeval* tv) {
    return hle_utimes(path, tv) == 0 ? 0 : static_cast<int>(0x80020000u + static_cast<uint32_t>(t_errno ? t_errno : 2));
}
void register_kernel_vfs(SyscallManager& mgr) {
    // VFS I/O (POSIX + sceKernel)
    REG_HLE("open", hle_open);
    REG_HLE("_open", hle_open);
    REG_HLE("sceKernelOpen", hle_sceKernelOpen);
    REG_HLE("read", hle_read);
    REG_HLE("_read", hle_read);
    REG_HLE("sceKernelRead", hle_sceKernelRead);
    REG_HLE("pread", hle_pread);
    REG_HLE("_pread", hle_pread);
    REG_HLE("sceKernelPread", hle_pread);
    REG_HLE("readv", hle_readv);
    REG_HLE("_readv", hle_readv);
    REG_HLE("write", hle_write);
    REG_HLE("_write", hle_write);
    REG_HLE("sceKernelWrite", hle_sceKernelWrite);
    REG_HLE("pwrite", hle_pwrite);
    REG_HLE("_pwrite", hle_pwrite);
    REG_HLE("sceKernelPwrite", hle_pwrite);
    REG_HLE("writev", hle_writev);
    REG_HLE("_writev", hle_writev);
    REG_HLE("close", hle_close);
    REG_HLE("_close", hle_close);
    REG_HLE("sceKernelClose", hle_close);
    REG_HLE("lseek", hle_lseek);
    REG_HLE("_lseek", hle_lseek);
    REG_HLE("sceKernelLseek", hle_lseek);
    REG_HLE("stat", hle_stat);
    REG_HLE("_stat", hle_stat);
    REG_HLE("sceKernelStat", hle_sceKernelStat);
    REG_HLE("fstat", hle_fstat);
    REG_HLE("_fstat", hle_fstat);
    REG_HLE("sceKernelFstat", hle_sceKernelFstat);
    REG_HLE("getdirentries", hle_getdirentries);
    REG_HLE("sceKernelGetdirentries", hle_getdirentries);
    REG_HLE("getdents", hle_getdents);
    REG_HLE("sceKernelGetdents", hle_getdents);
    REG_HLE("mkdir", hle_mkdir);
    REG_HLE("sceKernelMkdir", hle_sceKernelMkdir);
    REG_HLE("rmdir", hle_rmdir);
    REG_HLE("sceKernelRmdir", hle_rmdir);
    REG_HLE("unlink", hle_unlink);
    REG_HLE("sceKernelUnlink", hle_unlink);
    REG_HLE("rename", hle_rename);
    REG_HLE("sceKernelRename", hle_rename);
    REG_HLE("ftruncate", hle_ftruncate);
    REG_HLE("sceKernelFtruncate", hle_ftruncate);
    REG_HLE("truncate", hle_truncate);
    REG_HLE("sceKernelTruncate", hle_truncate);
    REG_HLE("fsync", hle_fsync);
    REG_HLE("sceKernelFsync", hle_fsync);
    REG_HLE("chmod", hle_chmod);
    REG_HLE("sceKernelChmod", hle_sceKernelChmod);
    REG_HLE("utimes", hle_utimes);
    REG_HLE("sceKernelUtimes", hle_sceKernelUtimes);
    REG_HLE("fcntl", hle_fcntl);
    REG_HLE("_fcntl", hle_fcntl);
    REG_HLE("ioctl", hle_ioctl);
    REG_HLE("_ioctl", hle_ioctl);
    REG_HLE("poll", hle_poll);
    REG_HLE("_poll", hle_poll);
    REG_HLE("select", hle_select);
    REG_HLE("_select", hle_select);
    REG_HLE("_is_signal_return", hle__is_signal_return);
}

} // namespace Kernel
