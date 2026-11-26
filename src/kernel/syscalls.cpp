#include "kernel/syscalls.h"
#include "kernel/display.h"
#include "loader/loader.h"
#include "loader/nid.h"
#include <iostream>
#include <iomanip>
#include <cstring>
#include <cstdio>
#include <chrono>
#include <thread>
#include <cstdlib>
#include <vector>
#include <mutex>
#include <shared_mutex>
#include <condition_variable>
#include <atomic>
#include <functional>
#include <filesystem>
#include <fcntl.h>
#include <sys/stat.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <intrin.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#endif

namespace fs = std::filesystem;

namespace Kernel {

SyscallManager* SyscallManager::s_instance = nullptr;
uintptr_t g_main_tcb_addr = 0;
thread_local uintptr_t t_tcb_addr = 0;
thread_local int t_errno = 0;

static auto g_start_time = std::chrono::steady_clock::now();

void set_current_fs_base(uintptr_t addr) {
#ifdef _WIN32
#if defined(__GNUC__) || defined(__clang__)
    __asm__ volatile ("wrfsbase %0" : : "r"(addr));
#elif defined(_MSC_VER)
    _writefsbase_u64(addr);
#endif
#else
    (void)addr;
#endif
}

uintptr_t get_current_fs_base() {
    uintptr_t addr = 0;
#ifdef _WIN32
#if defined(__GNUC__) || defined(__clang__)
    __asm__ volatile ("rdfsbase %0" : "=r"(addr));
#elif defined(_MSC_VER)
    addr = _readfsbase_u64();
#endif
#endif
    return addr;
}

void restore_current_tcb_fs() {
#ifdef _WIN32
    uintptr_t tcb = t_tcb_addr ? t_tcb_addr : g_main_tcb_addr;
    if (tcb) {
        set_current_fs_base(tcb);
    }
#endif
}

// =========================================================================
// TLS Management (FreeBSD TCB + Dynamic Module DTV via __tls_get_addr)
// =========================================================================

static std::mutex g_tls_mutex;
static std::vector<TlsModuleTemplate> g_tls_modules;
static std::atomic<int32_t> g_next_tid{1};

struct TlsIndex {
    uint64_t ti_module;
    uint64_t ti_offset;
};

struct AlignedTlsBlock {
    uint8_t* raw  = nullptr;
    uint8_t* base = nullptr;
    size_t   size = 0;

    ~AlignedTlsBlock() { std::free(raw); }
    AlignedTlsBlock() = default;
    AlignedTlsBlock(const AlignedTlsBlock&) = delete;
    AlignedTlsBlock& operator=(const AlignedTlsBlock&) = delete;
    AlignedTlsBlock(AlignedTlsBlock&& o) noexcept : raw(o.raw), base(o.base), size(o.size) {
        o.raw = nullptr; o.base = nullptr; o.size = 0;
    }
    AlignedTlsBlock& operator=(AlignedTlsBlock&& o) noexcept {
        if (this != &o) {
            std::free(raw);
            raw = o.raw; base = o.base; size = o.size;
            o.raw = nullptr; o.base = nullptr; o.size = 0;
        }
        return *this;
    }
};

static thread_local std::unordered_map<uint64_t, AlignedTlsBlock> t_thread_tls_blocks;

uint32_t SyscallManager::register_tls_module(uintptr_t image_addr, size_t filesz, size_t memsz, size_t align) {
    std::lock_guard<std::mutex> lock(g_tls_mutex);
    uint32_t mod_id = static_cast<uint32_t>(g_tls_modules.size()) + 1; // 1-based DTPMOD
    TlsModuleTemplate tmpl;
    tmpl.module_id  = mod_id;
    tmpl.image_addr = image_addr;
    tmpl.filesz     = filesz;
    tmpl.memsz      = memsz;
    tmpl.align      = align ? align : 16;
    g_tls_modules.push_back(tmpl);
    return mod_id;
}

void* SyscallManager::resolve_tls_addr(uint64_t mod_id, uint64_t offset) {
    auto it = t_thread_tls_blocks.find(mod_id);
    if (it == t_thread_tls_blocks.end()) {
        TlsModuleTemplate tmpl{};
        {
            std::lock_guard<std::mutex> lock(g_tls_mutex);
            if (mod_id >= 1 && mod_id <= g_tls_modules.size()) {
                tmpl = g_tls_modules[mod_id - 1];
            }
        }
        size_t alloc_sz = std::max<size_t>(tmpl.memsz, 4096);
        size_t align = std::max<size_t>(tmpl.align, 64);
        AlignedTlsBlock blk;
        blk.raw = static_cast<uint8_t*>(std::calloc(1, alloc_sz + align));
        blk.base = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(blk.raw) + align - 1) & ~(align - 1));
        blk.size = alloc_sz;
        if (tmpl.image_addr && tmpl.filesz > 0) {
            std::memcpy(blk.base, reinterpret_cast<const void*>(tmpl.image_addr), std::min(tmpl.filesz, alloc_sz));
        }
        it = t_thread_tls_blocks.emplace(mod_id, std::move(blk)).first;
    }
    return it->second.base + offset;
}

static void* SYSV_ABI hle___tls_get_addr(TlsIndex* ti) {
    if (!ti) return nullptr;
    void* ptr = SyscallManager::resolve_tls_addr(ti->ti_module, ti->ti_offset);
    restore_current_tcb_fs();
    return ptr;
}

static void record_main_thread_info(uintptr_t tcb_addr);

uintptr_t SyscallManager::allocate_thread_tcb(VirtualMemoryManager& vm) {
    constexpr size_t TLS_TOTAL = 128 * 1024;
    void* raw = vm.allocate(0, TLS_TOTAL, MemoryProtection::ReadWrite);
    if (!raw) return 0;

    uintptr_t base_addr = reinterpret_cast<uintptr_t>(raw);
    std::memset(raw, 0, TLS_TOTAL);
    uintptr_t tcb_addr = base_addr + (TLS_TOTAL / 2);

    // Copier l'image PT_TLS statique du binaire principal (Variant II : en dessous de tcb_addr)
    {
        std::lock_guard<std::mutex> lock(g_tls_mutex);
        if (!g_tls_modules.empty() && g_tls_modules[0].memsz > 0) {
            const auto& exe_tls = g_tls_modules[0];
            uintptr_t aligned_sz = VirtualMemoryManager::align_up(exe_tls.memsz, std::max<size_t>(exe_tls.align, 16));
            if (aligned_sz <= (TLS_TOTAL / 2) - 4096 && exe_tls.image_addr && exe_tls.filesz > 0) {
                std::memcpy(reinterpret_cast<void*>(tcb_addr - aligned_sz),
                            reinterpret_cast<const void*>(exe_tls.image_addr),
                            exe_tls.filesz);
            }
        }
    }

    int32_t tid = g_next_tid.fetch_add(1);
    *reinterpret_cast<uintptr_t*>(tcb_addr + 0x00) = tcb_addr; // %fs:0 -> TCB
    *reinterpret_cast<int32_t*>(tcb_addr + 0x38) = tid;
    *reinterpret_cast<int32_t*>(tcb_addr + 0x3C) = tid;

    t_tcb_addr = tcb_addr;
    if (g_main_tcb_addr == 0) {
        g_main_tcb_addr = tcb_addr;
        record_main_thread_info(tcb_addr);
    }
    set_current_fs_base(tcb_addr);
    return tcb_addr;
}

void SyscallManager::free_thread_tcb(VirtualMemoryManager& vm, uintptr_t tcb_addr) {
    if (!tcb_addr) return;
    constexpr size_t TLS_TOTAL = 128 * 1024;
    uintptr_t base_addr = tcb_addr - (TLS_TOTAL / 2);
    vm.free(reinterpret_cast<void*>(base_addr), TLS_TOTAL);
}

// =========================================================================
// VFS & Path Translation (/app0, /download0, /temp0, /savedata0, /data)
// =========================================================================

static std::string g_game_root;

void SyscallManager::set_game_root(const std::string& path) {
    g_game_root = path;
    std::cout << "[VFS] Racine de l'application PS4 configuree : " << g_game_root << "\n";
}

const std::string& SyscallManager::get_game_root() const {
    return g_game_root;
}

void SyscallManager::set_module_loader(Loader::ElfLoader* loader) {
    m_loader = loader;
}

static std::string translate_ps4_path(const char* path) {
    if (!path) return "";
    std::string p(path);
    std::string root = g_game_root.empty() ? "." : g_game_root;

    auto map_sub = [&](const std::string& prefix, const std::string& vfs_sub) -> std::string {
        std::string rest = (p.size() > prefix.size()) ? p.substr(prefix.size()) : "";
        while (!rest.empty() && (rest[0] == '/' || rest[0] == '\\')) rest.erase(rest.begin());
        fs::path base = vfs_sub.empty() ? fs::path(root) : (fs::path(root) / "_emu_vfs" / vfs_sub);
        return rest.empty() ? base.string() : (base / rest).string();
    };

    if (p == "/app0" || p.rfind("/app0/", 0) == 0)         return map_sub("/app0", "");
    if (p == "/download0" || p.rfind("/download0/", 0) == 0) return map_sub("/download0", "download0");
    if (p == "/temp0" || p.rfind("/temp0/", 0) == 0)         return map_sub("/temp0", "temp0");
    if (p == "/savedata0" || p.rfind("/savedata0/", 0) == 0) return map_sub("/savedata0", "savedata0");
    if (p == "/data" || p.rfind("/data/", 0) == 0)           return map_sub("/data", "data");
    if (p == "/user" || p.rfind("/user/", 0) == 0)           return map_sub("/user", "user");
    return p;
}

// Structure exacte PS4 / FreeBSD struct stat (120 octets)
#pragma pack(push, 1)
struct ps4_timespec_t {
    int64_t tv_sec;
    int64_t tv_nsec;
};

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

    if (real_path.find("2048_save") != std::string::npos ||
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

void install_guest_debug_hooks() {}

static int64_t SYSV_ABI hle_write(int fd, const void* buf, size_t count) {
    if (!buf || count == 0) return 0;
    const char* str = reinterpret_cast<const char*>(buf);
    int64_t ret = 0;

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
        int res = _write(fd, buf, static_cast<unsigned int>(count));
        if (res >= 0) {
            _commit(fd); // Force l'ecriture physique sur disque avant std::exit(0)
            ret = res;
        } else {
            std::cerr << "[HLE - write][ERREUR] _write a echoue sur fd=" << fd << "\n";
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
    return hle_write(fd, buf, count);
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
    if (!buf || count == 0) return 0;
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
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
#ifdef _WIN32
    int64_t res = _read(fd, buf, static_cast<unsigned int>(count));
#else
    int64_t res = ::read(fd, buf, count);
#endif
    if (res < 0) t_errno = errno ? errno : 9;
    restore_current_tcb_fs();
    return res;
}

static int64_t SYSV_ABI hle_sceKernelRead(int fd, void* buf, size_t count) {
    return hle_read(fd, buf, count);
}

static int64_t SYSV_ABI hle_pread(int fd, void* buf, size_t count, int64_t offset) {
    if (!buf || count == 0) return 0;
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
#ifdef _WIN32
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

static int SYSV_ABI hle_fcntl(int fd, int cmd, int64_t arg) {
    (void)fd; (void)cmd; (void)arg;
    return 0;
}

static int SYSV_ABI hle_ioctl(int fd, unsigned long request, void* arg) {
    (void)fd; (void)request; (void)arg;
    return 0;
}

// =========================================================================
// Process, RTLD, Exceptions & Dynamic Module Loading
// =========================================================================

static int SYSV_ABI hle_sceKernelLoadStartModule(const char* name, size_t argc, const void* argv, uint32_t flags, void* pOpt, int* pRes) {
    (void)flags; (void)pOpt;
    std::cout << "[HLE - sceKernelLoadStartModule] Chargement du module : " << (name ? name : "inconnu") << "\n";
    if (pRes) *pRes = 0;

    int handle = 0x2001;
    if (name && SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
        int loaded_id = SyscallManager::instance()->get_module_loader()->load_prx_runtime(name, *SyscallManager::instance(), argc, argv);
        if (loaded_id >= 0) {
            handle = loaded_id;
        }
    }
    restore_current_tcb_fs();
    return handle;
}

static int SYSV_ABI hle_sceKernelStopUnloadModule(int handle, size_t argc, const void* argv, uint32_t flags, void* opt, int* res) {
    (void)handle; (void)argc; (void)argv; (void)flags; (void)opt;
    if (res) *res = 0;
    return 0;
}

static int SYSV_ABI hle_sceKernelDlsym(int handle, const char* symbol, void** addrp) {
    if (!symbol || !addrp) return -0x7FFDFFEA;
    *addrp = nullptr;
    if (SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
        uintptr_t addr = SyscallManager::instance()->get_module_loader()->dlsym(handle, symbol);
        if (addr != 0) {
            *addrp = reinterpret_cast<void*>(addr);
            return 0;
        }
    }
    // Fallback HLE par nom
    if (SyscallManager::instance()) {
        bool ok = false;
        uintptr_t addr = SyscallManager::instance()->resolve(symbol, &ok);
        if (ok && addr) {
            *addrp = reinterpret_cast<void*>(addr);
            return 0;
        }
    }
    std::cout << "[HLE - sceKernelDlsym] Symbole introuvable dans module " << handle << " : " << symbol << "\n";
    return -0x7FFDFFFD; // ESRCH
}

static void* SYSV_ABI hle_sceKernelGetProcParam() {
    if (SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
        uintptr_t addr = SyscallManager::instance()->get_module_loader()->get_proc_param_address();
        if (addr) {
            const uint64_t* qw = reinterpret_cast<const uint64_t*>(addr);
            if (qw[0] >= 0x38 && qw[6] == 0) {
                static uint64_t s_heap_size = 0x10000000ULL; // 256 MB
                static uint64_t s_zero = 0;
                static uint64_t s_one  = 1;
                struct DefaultLibcParam {
                    uint64_t size;
                    uint64_t unk08;
                    uint64_t* heap_size;
                    uint64_t* delayed_alloc;
                    uint64_t* extended_alloc;
                    uint64_t* initial_size;
                    uint64_t* max_sys_size;
                    uint64_t  unk38;
                    uint64_t* high_addr_alloc;
                    uint64_t  unk48;
                    uint64_t* init_size;
                };
                static DefaultLibcParam s_libc_param{
                    sizeof(DefaultLibcParam), 0x100000001ULL,
                    &s_heap_size, &s_zero, &s_one, &s_zero, &s_zero, 0, &s_zero, 0, &s_zero
                };
                static uint64_t s_pp_copy[16]{};
                size_t copy_qwords = std::min<size_t>(qw[0] / 8, 16);
                std::memcpy(s_pp_copy, qw, copy_qwords * 8);
                s_pp_copy[6] = reinterpret_cast<uint64_t>(&s_libc_param);
                return s_pp_copy;
            }
            return reinterpret_cast<void*>(addr);
        }
    }
    static SceProcessParam dummy_pp{ sizeof(SceProcessParam), 0x4942524FU, 0, 0x04508000ULL };
    return &dummy_pp;
}

static int SYSV_ABI hle__sceKernelRtldSetApplicationHeapAPI(void** api) {
    (void)api;
    return 0;
}

static int SYSV_ABI hle_sceKernelInternalMemoryGetModuleSegmentInfo(void* info) {
    (void)info;
    return -1;
}

static int SYSV_ABI hle_sceKernelGetModuleList(int* list, size_t numArray, size_t* actualNum) {
    if (!actualNum) return -0x7FFDFFEA;
    if (SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
        auto ids = SyscallManager::instance()->get_module_loader()->get_module_ids();
        *actualNum = ids.size();
        if (list) {
            size_t n = std::min(numArray, ids.size());
            for (size_t i = 0; i < n; ++i) list[i] = ids[i];
        }
        return 0;
    }
    *actualNum = 0;
    return 0;
}

static int SYSV_ABI hle_sceKernelGetModuleInfo(int handle, void* info) {
    (void)handle;
    if (!info) return -0x7FFDFFEA;
    return 0;
}

static int SYSV_ABI hle_sceKernelGetModuleInfoFromAddr(void* addr, int flags, void* info) {
    (void)addr; (void)flags; (void)info;
    return -0x7FFDFFF3;
}

static int SYSV_ABI hle___elf_phdr_match_addr(void* info, void* addr) {
    (void)info; (void)addr;
    return 0;
}

static bool has_pending_exception();
static void deliver_pending_exception_on_current_thread();
static int  invoke_raise_exception(uintptr_t thread_id, int signum);
static void install_exception_handler_impl(int signum, void* handler);
static void remove_exception_handler_impl(int signum);
static void init_signal_trampoline(uint8_t* pool_page, size_t& pool_offset);

struct ScopedWaitGuard {
    explicit ScopedWaitGuard(std::function<void()> wake);
    ~ScopedWaitGuard();
    std::shared_ptr<struct HostThreadObj> m_obj;
};

static int SYSV_ABI hle_sceKernelDebugRaiseException(int error, int id) {
#if defined(_MSC_VER)
    void* ra = _ReturnAddress();
#else
    void* ra = __builtin_return_address(0);
#endif
    std::cerr << "\n[HLE - sceKernelDebugRaiseException] Code=0x" << std::hex << error << " id=0x" << id
              << " RA=" << ra << std::dec << "\n";
    return 0;
}

static int SYSV_ABI hle_sceKernelDebugRaiseExceptionOnReleaseMode(int error, int id) {
#if defined(_MSC_VER)
    void* ra = _ReturnAddress();
#else
    void* ra = __builtin_return_address(0);
#endif
    std::cerr << "\n[HLE - sceKernelDebugRaiseExceptionOnReleaseMode] Code=0x" << std::hex << error << " id=0x" << id
              << " RA=" << ra << std::dec << "\n";
    return 0;
}

static int SYSV_ABI hle_sceKernelInstallExceptionHandler(int signum, void* handler) {
    if (signum <= 0 || signum >= 64) return -0x7FFDFFEA;
    install_exception_handler_impl(signum, handler);
    return 0;
}

static int SYSV_ABI hle_sceKernelRemoveExceptionHandler(int signum) {
    if (signum <= 0 || signum >= 64) return -0x7FFDFFEA;
    remove_exception_handler_impl(signum);
    return 0;
}

static int SYSV_ABI hle_sceKernelRaiseException(uintptr_t thread, int signum) {
    return invoke_raise_exception(thread, signum);
}

static void SYSV_ABI hle_exit(int status) {
    std::cout << "\n[HLE - exit] Le binaire PS4 a demande l'arret du processus. Code de retour : " << status << "\n";
    std::exit(status);
}

static void SYSV_ABI hle___stack_chk_fail() {
#if defined(_MSC_VER)
    void* ret_addr = _ReturnAddress();
#else
    void* ret_addr = __builtin_return_address(0);
#endif
    std::cerr << "\n[HLE - CRASH] __stack_chk_fail declenche depuis RA=" << ret_addr << " !\n";
    std::exit(1);
}

static int* SYSV_ABI hle___error() {
    return &t_errno;
}

static int SYSV_ABI hle_getpid() { return 1000; }
static int SYSV_ABI hle_getpagesize() { return 4096; }
static int64_t SYSV_ABI hle_sysconf(int name) { (void)name; return 4096; }
static int SYSV_ABI hle_sigprocmask(int how, const void* set, void* oset) { (void)how; (void)set; (void)oset; return 0; }
static int SYSV_ABI hle_sigaction(int sig, const void* act, void* oact) { (void)sig; (void)act; (void)oact; return 0; }
static int SYSV_ABI hle_sigfillset(void* set) { if (set) std::memset(set, 0xFF, 16); return 0; }
static void* SYSV_ABI hle_signal(int sig, void* func) { (void)sig; (void)func; return nullptr; }
static int SYSV_ABI hle_raise(int sig) { (void)sig; return 0; }
static int SYSV_ABI hle_getrusage(int who, void* usage) { (void)who; if (usage) std::memset(usage, 0, 144); return 0; }
static int SYSV_ABI hle_sceKernelGetCompiledSdkVersion(int* ver) { if (ver) *ver = 0x04508001; return 0; }
static int SYSV_ABI hle_sceKernelIsNeoMode() { return 0; }
static int SYSV_ABI hle_sceKernelGetCpumode() { return 0; }
static int SYSV_ABI hle_sceKernelIsAddressSanitizerEnabled() { return 0; }
static int SYSV_ABI hle_sceLibcHeapGetTraceInfo(void* info) {
    static uint64_t s_trace_slot0 = 0;
    static uint64_t s_trace_slot1 = 0;
    if (info) {
        uint64_t sz = 0;
        std::memcpy(&sz, info, sizeof(sz));
        // Le caller remplit info[0] = sizeof(struct) (ex: 32 octets = 0x20).
        // +0x10 et +0x18 sont des pointeurs écrits par libc.prx même quand le trace est désactivé.
        if (sz > 16 && sz <= 256) {
            auto* p = static_cast<uint8_t*>(info);
            std::memset(p + 16, 0, static_cast<size_t>(sz - 16));
            if (sz >= 24) {
                uint64_t ptr0 = reinterpret_cast<uint64_t>(&s_trace_slot0);
                std::memcpy(p + 16, &ptr0, sizeof(ptr0));
            }
            if (sz >= 32) {
                uint64_t ptr1 = reinterpret_cast<uint64_t>(&s_trace_slot1);
                std::memcpy(p + 24, &ptr1, sizeof(ptr1));
            }
        }
    }
    return 0;
}

// =========================================================================
// Console & Allocation Fallback (OpenOrbis 2048)
// =========================================================================

static void* SYSV_ABI hle_malloc(size_t size) { return std::malloc(size); }
static void SYSV_ABI hle_free(void* ptr) { std::free(ptr); }
static int SYSV_ABI hle_puts(const char* str) { if (str) std::cout << str << "\n"; return 0; }
static int SYSV_ABI hle_printf(const char* fmt, ...) { if (fmt) { std::cout << fmt; std::cout.flush(); } return 0; }

// =========================================================================
// Virtual Memory, Direct Memory & VirtualQuery
// =========================================================================

static int SYSV_ABI hle_sceKernelAllocateDirectMemory(uint64_t searchStart, uint64_t searchEnd, size_t length, size_t alignment, int type, uint64_t* outAddr) {
    if (!SyscallManager::instance()) return -1;
    int r = SyscallManager::instance()->vm().allocate_direct_memory(searchStart, searchEnd, length, alignment, type, outAddr);
    std::cout << "[HLE - sceKernelAllocateDirectMemory] (" << (length / 1024) << " Ko, type=" << type << ") -> offset 0x"
              << std::hex << (outAddr ? *outAddr : 0) << std::dec << "\n";
    return r;
}

static int SYSV_ABI hle_sceKernelAllocateMainDirectMemory(size_t length, size_t alignment, int type, uint64_t* outAddr) {
    return hle_sceKernelAllocateDirectMemory(0, VirtualMemoryManager::TOTAL_DIRECT_MEMORY, length, alignment, type, outAddr);
}

static int SYSV_ABI hle_sceKernelMapDirectMemory(void** outAddr, size_t size, int protection, int flags, uint64_t directMemOffset, size_t alignment) {
    if (!outAddr || !SyscallManager::instance()) return -0x7FFDFFEA;
    auto& vm = SyscallManager::instance()->vm();
    uintptr_t req = reinterpret_cast<uintptr_t>(*outAddr);
    bool fixed = (flags & 0x10) != 0;
    void* ptr = vm.allocate_aligned(req, size, alignment, VirtualMemoryManager::from_ps4_prot(protection),
                                    fixed, static_cast<int64_t>(directMemOffset), 0, true, false, "DirectMem");
    if (!ptr) return -0x7FFDFFF4; // ENOMEM
    *outAddr = ptr;
    std::cout << "[HLE - sceKernelMapDirectMemory] (" << (size / 1024) << " Ko) -> " << ptr << "\n";
    return 0;
}

static int SYSV_ABI hle_sceKernelMapNamedDirectMemory(void** outAddr, size_t size, int protection, int flags, uint64_t directMemOffset, size_t alignment, const char* name) {
    if (!outAddr || !SyscallManager::instance()) return -0x7FFDFFEA;
    auto& vm = SyscallManager::instance()->vm();
    uintptr_t req = reinterpret_cast<uintptr_t>(*outAddr);
    bool fixed = (flags & 0x10) != 0;
    void* ptr = vm.allocate_aligned(req, size, alignment, VirtualMemoryManager::from_ps4_prot(protection),
                                    fixed, static_cast<int64_t>(directMemOffset), 0, true, false, name ? name : "NamedDirectMem");
    if (!ptr) return -0x7FFDFFF4;
    *outAddr = ptr;
    return 0;
}

static int SYSV_ABI hle_sceKernelMapNamedFlexibleMemory(void** outAddr, size_t size, int protection, int flags, const char* name) {
    if (!outAddr || !SyscallManager::instance()) return -0x7FFDFFEA;
    auto& vm = SyscallManager::instance()->vm();
    uintptr_t req = reinterpret_cast<uintptr_t>(*outAddr);
    bool fixed = (flags & 0x10) != 0;
    void* ptr = vm.allocate_aligned(req, size, VirtualMemoryManager::PAGE_SIZE, VirtualMemoryManager::from_ps4_prot(protection),
                                    fixed, 0, 0, false, true, name ? name : "FlexibleMem");
    if (!ptr) {
        std::cout << "[HLE - sceKernelMapNamedFlexibleMemory] ECHEC alloc size=0x" << std::hex << size
                  << " req=0x" << req << " flags=0x" << flags << std::dec
                  << " name=" << (name ? name : "null") << "\n";
        return -0x7FFDFFF4;
    }
    *outAddr = ptr;
    return 0;
}

static int SYSV_ABI hle_sceKernelMapFlexibleMemory(void** outAddr, size_t size, int protection, int flags) {
    return hle_sceKernelMapNamedFlexibleMemory(outAddr, size, protection, flags, "FlexibleMem");
}

static int SYSV_ABI hle_sceKernelReserveVirtualRange(void** addr, size_t len, int flags, size_t alignment) {
    if (!addr || !SyscallManager::instance()) return -0x7FFDFFEA;
    auto& vm = SyscallManager::instance()->vm();
    uintptr_t req = reinterpret_cast<uintptr_t>(*addr);
    bool fixed = (flags & 0x10) != 0;
    size_t align = std::max<size_t>(alignment, VirtualMemoryManager::PAGE_SIZE);
    void* ptr = vm.allocate_aligned(req, len, align, MemoryProtection::ReadWriteExecute,
                                    fixed, 0, 0, false, true, "ReserveVirtualRange");
    if (!ptr) return -0x7FFDFFF4;
    *addr = ptr;
    return 0;
}

static int SYSV_ABI hle_sceKernelCheckedReleaseDirectMemory(uint64_t start, size_t len) {
    if (!SyscallManager::instance()) return 0;
    return SyscallManager::instance()->vm().release_direct_memory(start, len);
}

static int SYSV_ABI hle_sceKernelReleaseDirectMemory(uint64_t directMemOffset, size_t length) {
    if (!SyscallManager::instance()) return 0;
    return SyscallManager::instance()->vm().release_direct_memory(directMemOffset, length);
}

static int SYSV_ABI hle_sceKernelMunmap(void* addr, size_t length) {
    if (SyscallManager::instance()) SyscallManager::instance()->vm().free(addr, length);
    return 0;
}

static int SYSV_ABI hle_sceKernelMprotect(const void* addr, size_t length, int prot) {
    if (SyscallManager::instance()) {
        SyscallManager::instance()->vm().protect(const_cast<void*>(addr), length, VirtualMemoryManager::from_ps4_prot(prot));
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelMlock(const void* addr, size_t length) { (void)addr; (void)length; return 0; }
static int SYSV_ABI hle_msync(void* addr, size_t length, int flags) { (void)addr; (void)length; (void)flags; return 0; }

static int SYSV_ABI hle_sceKernelSetVirtualRangeName(const void* addr, size_t len, const char* name) {
    if (SyscallManager::instance()) {
        SyscallManager::instance()->vm().set_region_name(reinterpret_cast<uintptr_t>(addr), len, name);
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelVirtualQuery(const void* addr, int flags, SceKernelVirtualQueryInfo* info, size_t infoSize) {
    (void)infoSize;
    if (!info || !SyscallManager::instance()) return -0x7FFDFFEA;
    bool ok = SyscallManager::instance()->vm().query_virtual(reinterpret_cast<uintptr_t>(addr), flags, info);
    return ok ? 0 : -0x7FFDFFF3; // EACCES
}

static int SYSV_ABI hle_sceKernelDirectMemoryQuery(uint64_t offset, int flags, SceKernelDirectMemoryQueryInfo* info, size_t infoSize) {
    (void)infoSize;
    if (!info || !SyscallManager::instance()) return -0x7FFDFFEA;
    return SyscallManager::instance()->vm().query_direct_memory(offset, flags, info);
}

static int SYSV_ABI hle_sceKernelAvailableDirectMemorySize(uint64_t searchStart, uint64_t searchEnd, size_t alignment, uint64_t* physOut, size_t* sizeOut) {
    if (!SyscallManager::instance()) return -0x7FFDFFEA;
    size_t avail = SyscallManager::instance()->vm().get_available_direct_memory(searchStart, searchEnd, alignment);
    if (physOut) *physOut = searchStart;
    if (sizeOut) *sizeOut = avail;
    return 0;
}

static uint64_t SYSV_ABI hle_sceKernelGetDirectMemorySize() {
    return VirtualMemoryManager::TOTAL_DIRECT_MEMORY;
}

static void* SYSV_ABI hle_mmap(void* addr, size_t length, int prot, int flags, int fd, int64_t offset) {
    (void)prot; (void)fd; (void)offset;
    if (length == 0 || !SyscallManager::instance()) return reinterpret_cast<void*>(-1);
    bool fixed = (flags & 0x10) != 0; // MAP_FIXED
    void* ptr = SyscallManager::instance()->vm().allocate_aligned(
        reinterpret_cast<uintptr_t>(addr), length, VirtualMemoryManager::PAGE_SIZE,
        MemoryProtection::ReadWriteExecute, fixed, 0, 0, false, false, "mmap");
    restore_current_tcb_fs();
    return ptr ? ptr : reinterpret_cast<void*>(-1);
}

static int SYSV_ABI hle_munmap(void* addr, size_t length) {
    if (addr && SyscallManager::instance()) {
        SyscallManager::instance()->vm().free(addr, length);
    }
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_mprotect(void* addr, size_t length, int prot) {
    if (SyscallManager::instance()) {
        SyscallManager::instance()->vm().protect(addr, length, VirtualMemoryManager::from_ps4_prot(prot));
    }
    return 0;
}

static int SYSV_ABI hle_madvise(void* addr, size_t len, int advice) { (void)addr; (void)len; (void)advice; return 0; }

// =========================================================================
// Multithreaded Synchronization (Mutex, Cond, RwLock, Sema, EventFlag, Equeue)
// =========================================================================

struct HostMutexObj {
    uint8_t guest_header[128]{}; // FreeBSD libthr struct pthread_mutex compat (+0x20 m_flags)
    std::recursive_mutex mtx;
};

static std::mutex g_sync_map_mutex;
static std::unordered_map<void*, std::shared_ptr<HostMutexObj>> g_mutex_map;

static std::shared_ptr<HostMutexObj> get_mutex_obj(void* key) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    auto& ptr = g_mutex_map[key];
    if (!ptr) ptr = std::make_shared<HostMutexObj>();
    return ptr;
}

static int SYSV_ABI hle_pthread_mutexattr_init(void* attr) { (void)attr; return 0; }
static int SYSV_ABI hle_pthread_mutexattr_settype(void* attr, int type) { (void)attr; (void)type; return 0; }
static int SYSV_ABI hle_pthread_mutexattr_setprotocol(void* attr, int proto) { (void)attr; (void)proto; return 0; }
static int SYSV_ABI hle_pthread_mutexattr_destroy(void* attr) { (void)attr; return 0; }

static int SYSV_ABI hle_pthread_mutex_init(void* mutex, const void* attr) {
    (void)attr;
    if (!mutex) return 22;
    auto obj = std::make_shared<HostMutexObj>();
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        g_mutex_map[mutex] = obj;
    }
    // Sur Orbis OS, ScePthreadMutex est un pointeur vers struct pthread_mutex (dereference par libc.prx a +0x20)
    void* hdr = obj->guest_header;
    std::memcpy(mutex, &hdr, sizeof(hdr));
    return 0;
}

static int SYSV_ABI hle_scePthreadMutexInit(void* mutex, const void* attr, const char* name) {
    (void)name;
    return hle_pthread_mutex_init(mutex, attr) == 0 ? 0 : -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_mutex_lock(void* mutex) {
    if (!mutex) return 22;
    auto obj = get_mutex_obj(mutex);
    obj->mtx.lock();
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_scePthreadMutexLock(void* mutex) {
    return hle_pthread_mutex_lock(mutex) == 0 ? 0 : -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_mutex_trylock(void* mutex) {
    if (!mutex) return 22;
    auto obj = get_mutex_obj(mutex);
    bool acquired = obj->mtx.try_lock();
    restore_current_tcb_fs();
    return acquired ? 0 : 16; // EBUSY
}

static int SYSV_ABI hle_scePthreadMutexTrylock(void* mutex) {
    return (hle_pthread_mutex_trylock(mutex) == 0) ? 0 : -0x7FFDFFF0; // SCE_KERNEL_ERROR_EBUSY
}

static int SYSV_ABI hle_pthread_mutex_unlock(void* mutex) {
    if (!mutex) return 22;
    auto obj = get_mutex_obj(mutex);
    obj->mtx.unlock();
    return 0;
}

static int SYSV_ABI hle_scePthreadMutexUnlock(void* mutex) {
    return hle_pthread_mutex_unlock(mutex) == 0 ? 0 : -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_mutex_destroy(void* mutex) {
    if (!mutex) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_mutex_map.erase(mutex);
    return 0;
}

static int SYSV_ABI hle_scePthreadMutexDestroy(void* mutex) {
    return hle_pthread_mutex_destroy(mutex) == 0 ? 0 : -0x7FFDFFEA;
}

// --- Condition Variables ---
struct HostCondObj {
    std::condition_variable_any cv;
    std::atomic<uint64_t> seq{0};
};
static std::unordered_map<void*, std::shared_ptr<HostCondObj>> g_cond_map;

static std::shared_ptr<HostCondObj> get_cond_obj(void* key) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    auto& ptr = g_cond_map[key];
    if (!ptr) ptr = std::make_shared<HostCondObj>();
    return ptr;
}

static int SYSV_ABI hle_pthread_condattr_init(void* attr) { (void)attr; return 0; }
static int SYSV_ABI hle_pthread_condattr_destroy(void* attr) { (void)attr; return 0; }

static int SYSV_ABI hle_pthread_cond_init(void* cond, const void* attr) {
    (void)attr;
    if (!cond) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_cond_map[cond] = std::make_shared<HostCondObj>();
    return 0;
}

static int SYSV_ABI hle_scePthreadCondInit(void* cond, const void* attr, const char* name) {
    (void)name;
    return hle_pthread_cond_init(cond, attr) == 0 ? 0 : -0x7FFDFFEA;
}

std::atomic<uint64_t> g_render_sync_us{0};
extern std::thread::id g_render_thread_id;

struct RenderSyncScope {
    std::chrono::steady_clock::time_point t0;
    bool active;
    RenderSyncScope() : active(std::this_thread::get_id() == g_render_thread_id) {
        if (active) t0 = std::chrono::steady_clock::now();
    }
    ~RenderSyncScope() {
        if (active) {
            auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
            g_render_sync_us.fetch_add(us, std::memory_order_relaxed);
        }
    }
};

static int SYSV_ABI hle_pthread_cond_wait(void* cond, void* mutex) {
    RenderSyncScope rss;
    if (!cond || !mutex) return 22;
    auto c = get_cond_obj(cond);
    auto m = get_mutex_obj(mutex);
    for (;;) {
        if (has_pending_exception()) {
            m->mtx.unlock();
            deliver_pending_exception_on_current_thread();
            m->mtx.lock();
        }
        uint64_t seq = c->seq.load(std::memory_order_acquire);
        {
            ScopedWaitGuard wg([c]() { c->cv.notify_all(); });
            if (!has_pending_exception()) {
                c->cv.wait(m->mtx);
            }
        }
        if (has_pending_exception()) {
            m->mtx.unlock();
            deliver_pending_exception_on_current_thread();
            m->mtx.lock();
            if (c->seq.load(std::memory_order_acquire) != seq) break;
            continue;
        }
        break;
    }
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_scePthreadCondWait(void* cond, void* mutex) {
    return hle_pthread_cond_wait(cond, mutex) == 0 ? 0 : -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_cond_timedwait(void* cond, void* mutex, const void* abstime) {
    RenderSyncScope rss;
    if (!cond || !mutex) return 22;
    if (!abstime) return hle_pthread_cond_wait(cond, mutex);
    auto c = get_cond_obj(cond);
    auto m = get_mutex_obj(mutex);
    const auto* ts = reinterpret_cast<const ps4_timespec_t*>(abstime);
    auto tp = std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds(ts->tv_sec) + std::chrono::nanoseconds(ts->tv_nsec)));
    for (;;) {
        if (has_pending_exception()) {
            m->mtx.unlock();
            deliver_pending_exception_on_current_thread();
            m->mtx.lock();
        }
        uint64_t seq = c->seq.load(std::memory_order_acquire);
        std::cv_status st = std::cv_status::no_timeout;
        {
            ScopedWaitGuard wg([c]() { c->cv.notify_all(); });
            if (!has_pending_exception()) {
                st = c->cv.wait_until(m->mtx, tp);
            }
        }
        if (has_pending_exception()) {
            m->mtx.unlock();
            deliver_pending_exception_on_current_thread();
            m->mtx.lock();
            if (c->seq.load(std::memory_order_acquire) != seq) {
                restore_current_tcb_fs();
                return 0;
            }
            if (std::chrono::system_clock::now() >= tp) {
                restore_current_tcb_fs();
                return 60;
            }
            continue;
        }
        restore_current_tcb_fs();
        return (st == std::cv_status::timeout) ? 60 : 0; // FreeBSD ETIMEDOUT = 60
    }
}

static int SYSV_ABI hle_scePthreadCondTimedwait(void* cond, void* mutex, uint32_t usec) {
    if (!cond || !mutex) return -0x7FFDFFEA;
    auto c = get_cond_obj(cond);
    auto m = get_mutex_obj(mutex);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(usec);
    for (;;) {
        if (has_pending_exception()) {
            m->mtx.unlock();
            deliver_pending_exception_on_current_thread();
            m->mtx.lock();
        }
        uint64_t seq = c->seq.load(std::memory_order_acquire);
        std::cv_status st = std::cv_status::no_timeout;
        {
            ScopedWaitGuard wg([c]() { c->cv.notify_all(); });
            if (!has_pending_exception()) {
                st = c->cv.wait_until(m->mtx, deadline);
            }
        }
        if (has_pending_exception()) {
            m->mtx.unlock();
            deliver_pending_exception_on_current_thread();
            m->mtx.lock();
            if (c->seq.load(std::memory_order_acquire) != seq) {
                restore_current_tcb_fs();
                return 0;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                restore_current_tcb_fs();
                return -0x7FFDFFC4;
            }
            continue;
        }
        restore_current_tcb_fs();
        return (st == std::cv_status::timeout) ? -0x7FFDFFC4 : 0; // SCE_KERNEL_ERROR_ETIMEDOUT = 0x8002003C
    }
}

static int SYSV_ABI hle_pthread_cond_signal(void* cond) {
    if (!cond) return 22;
    auto c = get_cond_obj(cond);
    c->seq.fetch_add(1, std::memory_order_release);
    c->cv.notify_one();
    return 0;
}

static int SYSV_ABI hle_pthread_cond_broadcast(void* cond) {
    if (!cond) return 22;
    auto c = get_cond_obj(cond);
    c->seq.fetch_add(1, std::memory_order_release);
    c->cv.notify_all();
    return 0;
}

static int SYSV_ABI hle_pthread_cond_destroy(void* cond) {
    if (!cond) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_cond_map.erase(cond);
    return 0;
}

// --- RwLocks ---
struct HostRwLockObj {
    std::shared_mutex mtx;
    std::atomic<bool> write_locked{false};
};
static std::unordered_map<void*, std::shared_ptr<HostRwLockObj>> g_rwlock_map;

static std::shared_ptr<HostRwLockObj> get_rwlock_obj(void* key) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    auto& ptr = g_rwlock_map[key];
    if (!ptr) ptr = std::make_shared<HostRwLockObj>();
    return ptr;
}

static int SYSV_ABI hle_pthread_rwlock_init(void* rw, const void* attr) {
    (void)attr;
    if (!rw) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_rwlock_map[rw] = std::make_shared<HostRwLockObj>();
    return 0;
}

static int SYSV_ABI hle_scePthreadRwlockInit(void* rw, const void* attr, const char* name) {
    (void)name;
    return hle_pthread_rwlock_init(rw, attr);
}

static int SYSV_ABI hle_pthread_rwlock_rdlock(void* rw) {
    if (!rw) return 22;
    get_rwlock_obj(rw)->mtx.lock_shared();
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_pthread_rwlock_tryrdlock(void* rw) {
    if (!rw) return 22;
    bool ok = get_rwlock_obj(rw)->mtx.try_lock_shared();
    restore_current_tcb_fs();
    return ok ? 0 : 16;
}

static int SYSV_ABI hle_pthread_rwlock_wrlock(void* rw) {
    if (!rw) return 22;
    auto obj = get_rwlock_obj(rw);
    obj->mtx.lock();
    obj->write_locked = true;
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_pthread_rwlock_trywrlock(void* rw) {
    if (!rw) return 22;
    auto obj = get_rwlock_obj(rw);
    bool ok = obj->mtx.try_lock();
    if (ok) obj->write_locked = true;
    restore_current_tcb_fs();
    return ok ? 0 : 16;
}

static int SYSV_ABI hle_pthread_rwlock_unlock(void* rw) {
    if (!rw) return 22;
    auto obj = get_rwlock_obj(rw);
    if (obj->write_locked.exchange(false)) obj->mtx.unlock();
    else obj->mtx.unlock_shared();
    return 0;
}

static int SYSV_ABI hle_pthread_rwlock_destroy(void* rw) {
    if (!rw) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_rwlock_map.erase(rw);
    return 0;
}

// --- Semaphores (POSIX sem_* & PS4 sceKernel*Sema) ---
struct HostSemaObj {
    std::mutex mtx;
    std::condition_variable cv;
    int count = 0;
    int max_count = 0x7FFFFFFF;
};
static std::unordered_map<void*, std::shared_ptr<HostSemaObj>> g_posix_sema_map;
static std::unordered_map<uintptr_t, std::shared_ptr<HostSemaObj>> g_kernel_sema_map;
static std::atomic<uintptr_t> g_next_sema_id{0x6000};

static int SYSV_ABI hle_sem_init(void* sem, int pshared, unsigned int value) {
    (void)pshared;
    if (!sem) return -1;
    auto obj = std::make_shared<HostSemaObj>();
    obj->count = static_cast<int>(value);
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_posix_sema_map[sem] = std::move(obj);
    return 0;
}

static int SYSV_ABI hle_sem_destroy(void* sem) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_posix_sema_map.erase(sem);
    return 0;
}

static std::shared_ptr<HostSemaObj> get_posix_sema(void* sem) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    auto& p = g_posix_sema_map[sem];
    if (!p) p = std::make_shared<HostSemaObj>();
    return p;
}

static int SYSV_ABI hle_sem_wait(void* sem) {
    if (!sem) return -1;
    auto s = get_posix_sema(sem);
    std::unique_lock<std::mutex> lk(s->mtx);
    for (;;) {
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (s->count > 0) {
            s->count--;
            restore_current_tcb_fs();
            return 0;
        }
        {
            ScopedWaitGuard wg([s]() { s->cv.notify_all(); });
            s->cv.wait(lk, [&]() { return s->count > 0 || has_pending_exception(); });
        }
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
        }
    }
}

static int SYSV_ABI hle_sem_trywait(void* sem) {
    if (!sem) return -1;
    auto s = get_posix_sema(sem);
    std::lock_guard<std::mutex> lk(s->mtx);
    if (s->count > 0) {
        s->count--;
        return 0;
    }
    t_errno = 35; // EAGAIN FreeBSD
    return -1;
}

static int SYSV_ABI hle_sem_post(void* sem) {
    if (!sem) return -1;
    auto s = get_posix_sema(sem);
    {
        std::lock_guard<std::mutex> lk(s->mtx);
        s->count++;
    }
    s->cv.notify_one();
    return 0;
}

static int SYSV_ABI hle_sceKernelCreateSema(uintptr_t* outSema, const char* name, uint32_t attr, int initCount, int maxCount, const void* opt) {
    (void)name; (void)attr; (void)opt;
    if (!outSema) return -0x7FFDFFEA;
    auto obj = std::make_shared<HostSemaObj>();
    obj->count = initCount;
    obj->max_count = maxCount > 0 ? maxCount : 0x7FFFFFFF;
    uintptr_t id = g_next_sema_id.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        g_kernel_sema_map[id] = std::move(obj);
    }
    *outSema = id;
    return 0;
}

static int SYSV_ABI hle_sceKernelWaitSema(uintptr_t sem, int needCount, uint32_t* pTimeout) {
    RenderSyncScope rss;
    std::shared_ptr<HostSemaObj> s;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_kernel_sema_map.find(sem);
        if (it == g_kernel_sema_map.end()) return -0x7FFDFFFD;
        s = it->second;
    }
    auto deadline = pTimeout
        ? (std::chrono::steady_clock::now() + std::chrono::microseconds(*pTimeout))
        : std::chrono::steady_clock::time_point::max();
    std::unique_lock<std::mutex> lk(s->mtx);
    for (;;) {
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (s->count >= needCount) {
            s->count -= needCount;
            if (pTimeout) *pTimeout = 0;
            restore_current_tcb_fs();
            return 0;
        }
        bool ok = true;
        {
            ScopedWaitGuard wg([s]() { s->cv.notify_all(); });
            if (pTimeout) {
                ok = s->cv.wait_until(lk, deadline, [&]() { return s->count >= needCount || has_pending_exception(); });
            } else {
                s->cv.wait(lk, [&]() { return s->count >= needCount || has_pending_exception(); });
            }
        }
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (!ok && pTimeout && std::chrono::steady_clock::now() >= deadline) {
            *pTimeout = 0;
            restore_current_tcb_fs();
            return -0x7FFDFFC4; // ETIMEDOUT
        }
    }
}

static int SYSV_ABI hle_sceKernelPollSema(uintptr_t sem, int needCount) {
    std::shared_ptr<HostSemaObj> s;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_kernel_sema_map.find(sem);
        if (it == g_kernel_sema_map.end()) return -0x7FFDFFFD;
        s = it->second;
    }
    std::lock_guard<std::mutex> lk(s->mtx);
    if (s->count >= needCount) {
        s->count -= needCount;
        return 0;
    }
    return -0x7FFDFFF0; // EBUSY
}

static int SYSV_ABI hle_sceKernelSignalSema(uintptr_t sem, int signalCount) {
    std::shared_ptr<HostSemaObj> s;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_kernel_sema_map.find(sem);
        if (it == g_kernel_sema_map.end()) return -0x7FFDFFFD;
        s = it->second;
    }
    {
        std::lock_guard<std::mutex> lk(s->mtx);
        s->count = std::min(s->max_count, s->count + signalCount);
    }
    s->cv.notify_all();
    return 0;
}

static int SYSV_ABI hle_sceKernelDeleteSema(uintptr_t sem) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_kernel_sema_map.erase(sem);
    return 0;
}

static int SYSV_ABI hle_sceKernelCancelSema(uintptr_t sem, int setCount, int* numWaitThreads) {
    (void)sem; (void)setCount;
    if (numWaitThreads) *numWaitThreads = 0;
    return 0;
}

// --- EventFlags ---
struct HostEventFlagObj {
    std::mutex mtx;
    std::condition_variable cv;
    uint64_t bitPattern = 0;
};
static std::unordered_map<uintptr_t, std::shared_ptr<HostEventFlagObj>> g_ef_map;
static std::atomic<uintptr_t> g_next_ef_id{0x7000};

static int SYSV_ABI hle_sceKernelCreateEventFlag(uintptr_t* ef, const char* name, uint32_t attr, uint64_t initPattern, const void* opt) {
    (void)name; (void)attr; (void)opt;
    if (!ef) return -0x7FFDFFEA;
    auto obj = std::make_shared<HostEventFlagObj>();
    obj->bitPattern = initPattern;
    uintptr_t id = g_next_ef_id.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        g_ef_map[id] = std::move(obj);
    }
    *ef = id;
    return 0;
}

static int SYSV_ABI hle_sceKernelSetEventFlag(uintptr_t ef, uint64_t bitPattern) {
    std::shared_ptr<HostEventFlagObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_ef_map.find(ef);
        if (it == g_ef_map.end()) return -0x7FFDFFFD;
        obj = it->second;
    }
    {
        std::lock_guard<std::mutex> lk(obj->mtx);
        obj->bitPattern |= bitPattern;
    }
    obj->cv.notify_all();
    return 0;
}

static int SYSV_ABI hle_sceKernelClearEventFlag(uintptr_t ef, uint64_t bitPattern) {
    std::shared_ptr<HostEventFlagObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_ef_map.find(ef);
        if (it == g_ef_map.end()) return -0x7FFDFFFD;
        obj = it->second;
    }
    std::lock_guard<std::mutex> lk(obj->mtx);
    obj->bitPattern &= bitPattern;
    return 0;
}

static int SYSV_ABI hle_sceKernelWaitEventFlag(uintptr_t ef, uint64_t bitPattern, uint32_t waitMode, uint64_t* resultPat, uint32_t* pTimeout) {
    RenderSyncScope rss;
    std::shared_ptr<HostEventFlagObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_ef_map.find(ef);
        if (it == g_ef_map.end()) return -0x7FFDFFFD;
        obj = it->second;
    }
    auto matches = [&](uint64_t cur) -> bool {
        if (waitMode & 0x01) return (cur & bitPattern) != 0; // SCE_KERNEL_EVF_WAITMODE_OR
        return (cur & bitPattern) == bitPattern;            // AND
    };

    auto deadline = pTimeout
        ? (std::chrono::steady_clock::now() + std::chrono::microseconds(*pTimeout))
        : std::chrono::steady_clock::time_point::max();
    std::unique_lock<std::mutex> lk(obj->mtx);
    for (;;) {
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (matches(obj->bitPattern)) {
            break;
        }
        bool ok = true;
        {
            ScopedWaitGuard wg([obj]() { obj->cv.notify_all(); });
            if (pTimeout) {
                ok = obj->cv.wait_until(lk, deadline, [&]() { return matches(obj->bitPattern) || has_pending_exception(); });
            } else {
                obj->cv.wait(lk, [&]() { return matches(obj->bitPattern) || has_pending_exception(); });
            }
        }
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (!ok && pTimeout && std::chrono::steady_clock::now() >= deadline) {
            if (resultPat) *resultPat = obj->bitPattern;
            *pTimeout = 0;
            restore_current_tcb_fs();
            return -0x7FFDFFC4;
        }
    }
    if (pTimeout) *pTimeout = 0;
    if (resultPat) *resultPat = obj->bitPattern;
    if (waitMode & 0x10) obj->bitPattern = 0;                 // CLEAR_ALL
    else if (waitMode & 0x20) obj->bitPattern &= ~bitPattern; // CLEAR_PAT
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceKernelPollEventFlag(uintptr_t ef, uint64_t bitPattern, uint32_t waitMode, uint64_t* resultPat) {
    uint32_t timeout = 0;
    return hle_sceKernelWaitEventFlag(ef, bitPattern, waitMode, resultPat, &timeout);
}

static int SYSV_ABI hle_sceKernelDeleteEventFlag(uintptr_t ef) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_ef_map.erase(ef);
    return 0;
}

// --- Event Queues (Equeue) ---
struct HostEqueueObj {
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<SceKernelEvent> events;
    bool is_flip_eq = false;
};
static std::unordered_map<int64_t, std::shared_ptr<HostEqueueObj>> g_eq_map;
static std::atomic<int64_t> g_next_eq_id{0x500};

void SyscallManager::trigger_equeue_event(int32_t eq_handle, uint64_t ident, int16_t filter, int64_t data, void* udata) {
    std::shared_ptr<HostEqueueObj> eq;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_eq_map.find(eq_handle);
        if (it == g_eq_map.end()) return;
        eq = it->second;
    }
    {
        std::lock_guard<std::mutex> lk(eq->mtx);
        SceKernelEvent ev{};
        ev.ident  = ident;
        ev.filter = filter;
        ev.data   = data;
        ev.udata  = udata;
        eq->events.push_back(ev);
    }
    eq->cv.notify_all();
}

static int SYSV_ABI hle_sceKernelCreateEqueue(void* outEq, const char* name) {
    int64_t id = g_next_eq_id.fetch_add(1);
    auto obj = std::make_shared<HostEqueueObj>();
    if (name && (std::string(name).find("flip") != std::string::npos || std::string(name).find("EOP") != std::string::npos)) {
        obj->is_flip_eq = true;
    }
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        g_eq_map[id] = std::move(obj);
    }
    if (outEq) *reinterpret_cast<uint64_t*>(outEq) = static_cast<uint64_t>(id);
    std::cout << "[HLE - sceKernelCreateEqueue] File creee (" << (name ? name : "eq") << ") id=0x" << std::hex << id << std::dec << "\n";
    return 0;
}

static int SYSV_ABI hle_sceKernelDeleteEqueue(int eq) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_eq_map.erase(eq);
    return 0;
}

static int SYSV_ABI hle_sceKernelWaitEqueue(int eq, SceKernelEvent* ev, int num, int* out, const uint32_t* timeoutUs) {
    RenderSyncScope rss;
    std::shared_ptr<HostEqueueObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_eq_map.find(eq);
        if (it != g_eq_map.end()) obj = it->second;
    }
    if (!obj) {
        if (out) *out = 1;
        return 0;
    }

    auto deadline = timeoutUs
        ? (std::chrono::steady_clock::now() + std::chrono::microseconds(*timeoutUs))
        : (std::chrono::steady_clock::now() + std::chrono::milliseconds(16));

    auto t_eq0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lk(obj->mtx);
    while (obj->events.empty()) {
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        {
            ScopedWaitGuard wg([obj]() { obj->cv.notify_all(); });
            obj->cv.wait_until(lk, deadline, [&]() { return !obj->events.empty() || has_pending_exception(); });
        }
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
    }

    if (obj->events.empty()) {
        auto dt_eq = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_eq0).count();
        static std::atomic<int> s_eq_to_logs{0};
        if (dt_eq >= 5 && s_eq_to_logs.fetch_add(1) < 15) {
            std::cout << "[EQUEUE_TIMEOUT] eq=0x" << std::hex << eq << std::dec
                      << " dt=" << dt_eq << "ms has_timeout=" << (timeoutUs ? 1 : 0) << "\n";
        }
        if (timeoutUs) {
            if (out) *out = 0;
            restore_current_tcb_fs();
            return -0x7FFDFFC4; // ETIMEDOUT
        }
        if (ev && num > 0) std::memset(ev, 0, sizeof(SceKernelEvent));
        if (out) *out = 1;
        restore_current_tcb_fs();
        return 0;
    }

    int count = std::min<int>(num > 0 ? num : 1, static_cast<int>(obj->events.size()));
    for (int i = 0; i < count; ++i) {
        if (ev) ev[i] = obj->events[i];
    }
    obj->events.erase(obj->events.begin(), obj->events.begin() + count);
    if (out) *out = count;
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceKernelPollEqueue(int eq, SceKernelEvent* ev, int num, int* out) {
    std::shared_ptr<HostEqueueObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_eq_map.find(eq);
        if (it != g_eq_map.end()) obj = it->second;
    }
    if (!obj) { if (out) *out = 0; return -0x7FFDFFDD; } // EAGAIN
    std::lock_guard<std::mutex> lk(obj->mtx);
    if (obj->events.empty()) { if (out) *out = 0; return -0x7FFDFFDD; }
    int count = std::min<int>(num > 0 ? num : 1, static_cast<int>(obj->events.size()));
    for (int i = 0; i < count; ++i) {
        if (ev) ev[i] = obj->events[i];
    }
    obj->events.erase(obj->events.begin(), obj->events.begin() + count);
    if (out) *out = count;
    return 0;
}

static int SYSV_ABI hle_sceKernelAddUserEvent(int eq, int id) { (void)eq; (void)id; return 0; }
static int SYSV_ABI hle_sceKernelAddUserEventEdge(int eq, int id) { (void)eq; (void)id; return 0; }
static int SYSV_ABI hle_sceKernelDeleteUserEvent(int eq, int id) { (void)eq; (void)id; return 0; }
static int SYSV_ABI hle_sceKernelTriggerUserEvent(int eq, int id, void* udata) {
    SyscallManager::trigger_equeue_event(eq, static_cast<uint64_t>(id), -0x20, 0, udata);
    return 0;
}
static void* SYSV_ABI hle_sceKernelGetEventUserData(const SceKernelEvent* ev) { return ev ? ev->udata : nullptr; }
static int64_t SYSV_ABI hle_sceKernelGetEventData(const SceKernelEvent* ev) { return ev ? ev->data : 0; }
static uint32_t SYSV_ABI hle_sceKernelGetEventFflags(const SceKernelEvent* ev) { return ev ? ev->fflags : 0; }
static int32_t SYSV_ABI hle_sceKernelGetEventFilter(const SceKernelEvent* ev) { return ev ? ev->filter : 0; }
static uint64_t SYSV_ABI hle_sceKernelGetEventId(const SceKernelEvent* ev) { return ev ? ev->ident : 0; }

// =========================================================================
// Real Multithreaded Pthreads (POSIX + scePthread)
// =========================================================================

static void get_current_thread_stack_bounds(void*& out_low, size_t& out_size) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi{};
    NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    if (VirtualQuery(&mbi, &mbi, sizeof(mbi)) && tib && tib->StackBase > mbi.AllocationBase) {
        out_low  = mbi.AllocationBase;
        out_size = static_cast<size_t>(
            reinterpret_cast<uintptr_t>(tib->StackBase) - reinterpret_cast<uintptr_t>(mbi.AllocationBase)
        );
        return;
    }
#else
    pthread_attr_t pattr;
    if (pthread_getattr_np(pthread_self(), &pattr) == 0) {
        void* addr = nullptr;
        size_t sz = 0;
        if (pthread_attr_getstack(&pattr, &addr, &sz) == 0 && addr && sz > 0) {
            out_low  = addr;
            out_size = sz;
            pthread_attr_destroy(&pattr);
            return;
        }
        pthread_attr_destroy(&pattr);
    }
#endif
    int dummy = 0;
    uintptr_t approx_top = (reinterpret_cast<uintptr_t>(&dummy) + 0x10000ULL) & ~0xFFFULL;
    out_size = 2 * 1024 * 1024;
    out_low  = reinterpret_cast<void*>(approx_top - out_size);
}

struct HostThreadAttr {
    int detachstate = 0; // 0=JOINABLE, 1=DETACHED
    void* stackaddr = nullptr;
    size_t stacksize = 2 * 1024 * 1024;
    std::string name;
};

struct HostThreadObj {
    uintptr_t id = 0;
    uintptr_t tcb_addr = 0;
    void* stack_addr = nullptr;
    size_t stack_size = 2 * 1024 * 1024;
#ifdef _WIN32
    HANDLE native_handle = nullptr;
#else
    pthread_t native_pthread{};
    bool has_native_pthread = false;
#endif
    std::mutex mtx;
    std::condition_variable cv;
    bool finished = false;
    bool detached = false;
    void* retval = nullptr;

    // Etat pour livraison asynchrone des signaux / exceptions (sceKernelRaiseException)
    std::mutex wait_mtx;
    std::condition_variable sleep_cv;
    std::function<void()> wake_fn;
    std::atomic<int> pending_sig{0};
    std::atomic<bool> in_hle_wait{false};
    std::atomic<bool> ready{false};

    ~HostThreadObj() {
#ifdef _WIN32
        if (native_handle) {
            CloseHandle(native_handle);
            native_handle = nullptr;
        }
#endif
    }
};

static std::mutex g_thread_mutex;
static std::unordered_map<uintptr_t, std::shared_ptr<HostThreadObj>> g_threads;
static std::unordered_map<const void*, HostThreadAttr> g_thread_attrs;
static std::atomic<uintptr_t> g_next_pthread_id{100};
static thread_local std::shared_ptr<HostThreadObj> t_this_thread;

using SceExceptionHandler = void (SYSV_ABI *)(int, void*);
static std::mutex g_exc_mutex;
static SceExceptionHandler g_exception_handlers[64] = {nullptr};
static uintptr_t g_signal_trampoline_addr = 0;

struct alignas(16) SceSignalFrame {
    uint8_t  uctx[512];   // +0x000: SceKernelUcontext (0x48..0xb8 GPRs, 0xe0 RIP, 0xf0 RFLAGS, 0xf8 RSP)
    uint64_t xmm[32];     // +0x200: xmm0..xmm15 (16 * 16 octets)
    uint64_t gprs[16];    // +0x300: rax,rcx,rdx,rbx,rsp,rbp,rsi,rdi,r8..r15
    uint64_t rflags;      // +0x380
    uint64_t orig_rip;    // +0x388
    uint64_t handler;     // +0x390
    uint64_t signum;      // +0x398
};

static_assert(offsetof(SceSignalFrame, uctx)   == 0x000, "SceSignalFrame uctx offset");
static_assert(offsetof(SceSignalFrame, xmm)    == 0x200, "SceSignalFrame xmm offset");
static_assert(offsetof(SceSignalFrame, gprs)   == 0x300, "SceSignalFrame gprs offset");
static_assert(offsetof(SceSignalFrame, rflags) == 0x380, "SceSignalFrame rflags offset");

static void populate_uctx_stack_only(uint8_t* uctx, uintptr_t sp, uintptr_t ip) {
    std::memset(uctx, 0, 512);
    *reinterpret_cast<uint64_t*>(uctx + 0xe0) = ip;
    *reinterpret_cast<uint64_t*>(uctx + 0xf8) = sp;
}

static void hle_signal_trampoline_dispatch(SceSignalFrame* frame) {
    restore_current_tcb_fs();
    if (frame && frame->handler) {
        auto fn = reinterpret_cast<SceExceptionHandler>(frame->handler);
        fn(static_cast<int>(frame->signum), frame->uctx);
        restore_current_tcb_fs();
    }
}

static void init_signal_trampoline(uint8_t* pool_page, size_t& pool_offset) {
#ifdef _WIN32
    if (!pool_page || g_signal_trampoline_addr != 0) return;
    constexpr size_t STUB_BYTES = 512;
    if (pool_offset + STUB_BYTES > 256 * 1024) return;

    uint8_t* code = pool_page + pool_offset;
    pool_offset += STUB_BYTES;
    size_t i = 0;

    auto emit8  = [&](uint8_t b) { code[i++] = b; };
    auto emit32 = [&](uint32_t v) { std::memcpy(&code[i], &v, 4); i += 4; };
    auto emit64 = [&](uint64_t v) { std::memcpy(&code[i], &v, 8); i += 8; };

    // Entree: RSP == SceSignalFrame* (aligne 16 octets)
    emit8(0x48); emit8(0x89); emit8(0xE1);             // mov rcx, rsp (arg1 Win64)
    emit8(0x48); emit8(0x83); emit8(0xEC); emit8(0x20); // sub rsp, 32 (shadow space Win64)
    emit8(0x48); emit8(0xB8);
    emit64(reinterpret_cast<uintptr_t>(&hle_signal_trampoline_dispatch));
    emit8(0xFF); emit8(0xD0);                         // call rax
    emit8(0x48); emit8(0x83); emit8(0xC4); emit8(0x20); // add rsp, 32

    // Restaurer xmm0..xmm15 depuis [rsp + 0x200 + reg*16]
    for (int r = 0; r < 16; ++r) {
        if (r >= 8) emit8(0x44);
        emit8(0x0F); emit8(0x10);
        emit8(static_cast<uint8_t>(0x84 | ((r & 7) << 3)));
        emit8(0x24);
        emit32(static_cast<uint32_t>(0x200 + r * 16));
    }

    // Restaurer RFLAGS depuis [rsp + 0x380]
    emit8(0x48); emit8(0x8B); emit8(0x84); emit8(0x24); emit32(0x380); // mov rax, [rsp+0x380]
    emit8(0x50);                                                     // push rax
    emit8(0x9D);                                                     // popfq

    // Restaurer les 15 GPRs sauf RSP (reg != 4)
    for (int r = 0; r < 16; ++r) {
        if (r == 4) continue;
        emit8(static_cast<uint8_t>(0x48 | (r >= 8 ? 0x04 : 0x00)));
        emit8(0x8B);
        emit8(static_cast<uint8_t>(0x84 | ((r & 7) << 3)));
        emit8(0x24);
        emit32(static_cast<uint32_t>(0x300 + r * 8));
    }

    // Restaurer RSP depuis [rsp + 0x320] puis saut indirect vers [orig_rsp - 136]
    emit8(0x48); emit8(0x8B); emit8(0xA4); emit8(0x24); emit32(0x320); // mov rsp, [rsp+0x320]
    emit8(0xFF); emit8(0xA4); emit8(0x24); emit32(static_cast<uint32_t>(-136)); // jmp [rsp-0x88]

    g_signal_trampoline_addr = reinterpret_cast<uintptr_t>(code);
#else
    (void)pool_page; (void)pool_offset;
#endif
}

#ifndef _WIN32
static void posix_signal_bridge(int sig, siginfo_t* info, void* uctx_raw) {
    (void)info;
    restore_current_tcb_fs();
    SceExceptionHandler handler = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_exc_mutex);
        if (sig > 0 && sig < 64) handler = g_exception_handlers[sig];
    }
    if (handler) {
        uint8_t fake_uctx[512];
        populate_uctx_stack_only(fake_uctx, reinterpret_cast<uintptr_t>(&uctx_raw), 0);
        handler(sig, fake_uctx);
        restore_current_tcb_fs();
    }
}
#endif

static void install_exception_handler_impl(int signum, void* handler) {
    {
        std::lock_guard<std::mutex> lock(g_exc_mutex);
        g_exception_handlers[signum] = reinterpret_cast<SceExceptionHandler>(handler);
    }
#ifndef _WIN32
    struct sigaction sa{};
    sa.sa_sigaction = posix_signal_bridge;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(signum, &sa, nullptr);
#endif
}

static void remove_exception_handler_impl(int signum) {
    std::lock_guard<std::mutex> lock(g_exc_mutex);
    g_exception_handlers[signum] = nullptr;
}

static bool has_pending_exception() {
    return t_this_thread && t_this_thread->pending_sig.load(std::memory_order_acquire) != 0;
}

static void deliver_pending_exception_on_current_thread() {
    auto self = t_this_thread;
    if (!self) return;
    int sig = self->pending_sig.exchange(0, std::memory_order_acq_rel);
    if (sig <= 0 || sig >= 64) return;

    SceExceptionHandler handler = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_exc_mutex);
        handler = g_exception_handlers[sig];
    }
    if (handler) {
        uint8_t uctx[512];
        populate_uctx_stack_only(uctx, reinterpret_cast<uintptr_t>(uctx), 0);
        restore_current_tcb_fs();
        handler(sig, uctx);
        restore_current_tcb_fs();
    }
}

ScopedWaitGuard::ScopedWaitGuard(std::function<void()> wake) {
    m_obj = t_this_thread;
    if (m_obj) {
        std::lock_guard<std::mutex> wlk(m_obj->wait_mtx);
        m_obj->wake_fn = std::move(wake);
        m_obj->in_hle_wait.store(true, std::memory_order_release);
    }
}

ScopedWaitGuard::~ScopedWaitGuard() {
    if (m_obj) {
        std::lock_guard<std::mutex> wlk(m_obj->wait_mtx);
        m_obj->in_hle_wait.store(false, std::memory_order_release);
        m_obj->wake_fn = nullptr;
    }
}

static int invoke_raise_exception(uintptr_t thread_id, int signum) {
    if (signum <= 0 || signum >= 64) return -0x7FFDFFEA; // EINVAL

    std::shared_ptr<HostThreadObj> target;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        auto it = g_threads.find(thread_id);
        if (it == g_threads.end() || it->second->finished) {
            return -0x7FFDFFFD; // SCE_KERNEL_ERROR_ESRCH (0x80020003)
        }
        target = it->second;
    }

    SceExceptionHandler handler = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_exc_mutex);
        handler = g_exception_handlers[signum];
    }
    if (!handler) return 0;

    if (t_this_thread && target->id == t_this_thread->id) {
        uint8_t uctx[512];
        populate_uctx_stack_only(uctx, reinterpret_cast<uintptr_t>(uctx), 0);
        handler(signum, uctx);
        restore_current_tcb_fs();
        return 0;
    }

#ifdef _WIN32
    if (!target->ready.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(target->wait_mtx);
        target->sleep_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
            return target->ready.load(std::memory_order_acquire) || target->finished;
        });
    }
    if (target->finished || !target->native_handle) return -0x7FFDFFFD;

    for (int attempt = 0; attempt < 100; ++attempt) {
        if (target->finished) return -0x7FFDFFFD;

        if (target->in_hle_wait.load(std::memory_order_acquire)) {
            target->pending_sig.store(signum, std::memory_order_seq_cst);
            for (int w = 0; w < 50; ++w) {
                if (target->pending_sig.load(std::memory_order_acquire) == 0 || target->finished) {
                    return 0;
                }
                std::function<void()> wake;
                {
                    std::lock_guard<std::mutex> wlk(target->wait_mtx);
                    wake = target->wake_fn;
                }
                if (wake) wake();
                target->sleep_cv.notify_all();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (target->pending_sig.exchange(0, std::memory_order_acq_rel) == 0) {
                return 0;
            }
            continue;
        }

        if (SuspendThread(target->native_handle) == static_cast<DWORD>(-1)) {
            return -0x7FFDFFFD;
        }

        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_ALL;
        BOOL got_ctx = GetThreadContext(target->native_handle, &ctx);
        HMODULE host_mod = nullptr;
        BOOL in_host_module = got_ctx && GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(ctx.Rip), &host_mod);

        if (got_ctx && !in_host_module && g_signal_trampoline_addr != 0 &&
            ctx.Rsp > reinterpret_cast<uintptr_t>(target->stack_addr) + 4096) {
            uint64_t slot_orig_rip = ctx.Rsp - 136;
            uint64_t frame_addr = (slot_orig_rip - sizeof(SceSignalFrame)) & ~15ULL;

            *reinterpret_cast<uint64_t*>(slot_orig_rip) = ctx.Rip;
            auto* frame = reinterpret_cast<SceSignalFrame*>(frame_addr);
            std::memset(frame, 0, sizeof(SceSignalFrame));

            // Layout PS4 SceKernelUcontext: GPRs a +0x48..+0xb8, RIP a +0xe0, RFLAGS a +0xf0, RSP a +0xf8
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x48) = ctx.Rdi;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x50) = ctx.Rsi;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x58) = ctx.Rdx;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x60) = ctx.Rcx;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x68) = ctx.R8;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x70) = ctx.R9;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x78) = ctx.Rax;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x80) = ctx.Rbx;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x88) = ctx.Rbp;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x90) = ctx.R10;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x98) = ctx.R11;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xa0) = ctx.R12;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xa8) = ctx.R13;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xb0) = ctx.R14;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xb8) = ctx.R15;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xe0) = ctx.Rip;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xf0) = ctx.EFlags;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xf8) = ctx.Rsp;

            std::memcpy(&frame->xmm[0], &ctx.Xmm0, 16 * 16);
            frame->gprs[0]  = ctx.Rax; frame->gprs[1]  = ctx.Rcx;
            frame->gprs[2]  = ctx.Rdx; frame->gprs[3]  = ctx.Rbx;
            frame->gprs[4]  = ctx.Rsp; frame->gprs[5]  = ctx.Rbp;
            frame->gprs[6]  = ctx.Rsi; frame->gprs[7]  = ctx.Rdi;
            frame->gprs[8]  = ctx.R8;  frame->gprs[9]  = ctx.R9;
            frame->gprs[10] = ctx.R10; frame->gprs[11] = ctx.R11;
            frame->gprs[12] = ctx.R12; frame->gprs[13] = ctx.R13;
            frame->gprs[14] = ctx.R14; frame->gprs[15] = ctx.R15;
            frame->rflags   = ctx.EFlags;
            frame->orig_rip = ctx.Rip;
            frame->handler  = reinterpret_cast<uint64_t>(handler);
            frame->signum   = static_cast<uint64_t>(signum);

            ctx.Rsp = frame_addr;
            ctx.Rip = g_signal_trampoline_addr;
            SetThreadContext(target->native_handle, &ctx);
            ResumeThread(target->native_handle);
            return 0;
        }

        ResumeThread(target->native_handle);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return -0x7FFDFFFD;
#else
    if (!target->has_native_pthread) return -0x7FFDFFFD;
    return (pthread_kill(target->native_pthread, signum) == 0) ? 0 : -0x7FFDFFFD;
#endif
}

static void record_main_thread_info(uintptr_t tcb_addr) {
    auto obj = std::make_shared<HostThreadObj>();
    obj->id = 1;
    obj->tcb_addr = tcb_addr;
    get_current_thread_stack_bounds(obj->stack_addr, obj->stack_size);
#ifdef _WIN32
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                    &obj->native_handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
#else
    obj->native_pthread = pthread_self();
    obj->has_native_pthread = true;
#endif
    obj->ready.store(true, std::memory_order_release);
    t_this_thread = obj;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_threads[1] = obj;
}

void SyscallManager::set_main_thread_stack(void* low, size_t size) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto it = g_threads.find(1);
    if (it != g_threads.end() && it->second && low && size > 0) {
        it->second->stack_addr = low;
        it->second->stack_size = size;
    }
}

struct TlsKeyEntry {
    void (SYSV_ABI *destructor)(void*) = nullptr;
};
static std::mutex g_tls_key_mutex;
static std::unordered_map<uint32_t, TlsKeyEntry> g_tls_key_defs;
static std::atomic<uint32_t> g_next_tls_key{1};
static thread_local std::unordered_map<uint32_t, void*> t_tls_keys;

static void run_tls_destructors() {
    for (int round = 0; round < 4; ++round) {
        std::vector<std::pair<void (SYSV_ABI *)(void*), void*>> to_call;
        {
            std::lock_guard<std::mutex> lock(g_tls_key_mutex);
            for (auto& kv : t_tls_keys) {
                if (!kv.second) continue;
                auto def = g_tls_key_defs.find(kv.first);
                if (def != g_tls_key_defs.end() && def->second.destructor) {
                    to_call.emplace_back(def->second.destructor, kv.second);
                    kv.second = nullptr;
                }
            }
        }
        if (to_call.empty()) break;
        for (auto& item : to_call) {
            item.first(item.second);
        }
    }
    t_tls_keys.clear();
}

static int SYSV_ABI hle_pthread_once(int32_t* once_control, void (SYSV_ABI *init_routine)()) {
    static std::mutex s_once_mtx;
    if (!once_control) return 22;
    std::lock_guard<std::mutex> lock(s_once_mtx);
    if (*once_control == 0) {
        *once_control = 1;
        if (init_routine) {
            init_routine();
            restore_current_tcb_fs();
        }
    }
    return 0;
}

static int SYSV_ABI hle_pthread_key_create(uint32_t* key, void (SYSV_ABI *destructor)(void*)) {
    if (!key) return 22;
    uint32_t k = g_next_tls_key.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(g_tls_key_mutex);
        g_tls_key_defs[k] = {destructor};
    }
    *key = k;
    return 0;
}

static int SYSV_ABI hle_pthread_key_delete(uint32_t key) {
    std::lock_guard<std::mutex> lock(g_tls_key_mutex);
    g_tls_key_defs.erase(key);
    return 0;
}

static void* SYSV_ABI hle_pthread_getspecific(uint32_t key) {
    auto it = t_tls_keys.find(key);
    return (it != t_tls_keys.end()) ? it->second : nullptr;
}

static int SYSV_ABI hle_pthread_setspecific(uint32_t key, const void* value) {
    t_tls_keys[key] = const_cast<void*>(value);
    return 0;
}

static int SYSV_ABI hle_pthread_attr_init(void* attr) {
    if (!attr) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr] = HostThreadAttr{};
    return 0;
}
static int SYSV_ABI hle_pthread_attr_destroy(void* attr) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs.erase(attr);
    return 0;
}
static int SYSV_ABI hle_pthread_attr_setdetachstate(void* attr, int state) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr].detachstate = state;
    return 0;
}
static int SYSV_ABI hle_pthread_attr_getdetachstate(const void* attr, int* state) {
    if (!state) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto it = g_thread_attrs.find(attr);
    *state = (it != g_thread_attrs.end()) ? it->second.detachstate : 0;
    return 0;
}
static int SYSV_ABI hle_pthread_attr_setstacksize(void* attr, size_t size) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr].stacksize = size;
    return 0;
}
static int SYSV_ABI hle_pthread_attr_getstacksize(const void* attr, size_t* size) {
    if (!size) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto it = g_thread_attrs.find(attr);
    *size = (it != g_thread_attrs.end()) ? it->second.stacksize : (2 * 1024 * 1024);
    return 0;
}
static int SYSV_ABI hle_pthread_attr_getstackaddr(const void* attr, void** stackaddr) {
    if (!stackaddr) return 22;
    void* addr = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        auto it = g_thread_attrs.find(attr);
        if (it != g_thread_attrs.end()) addr = it->second.stackaddr;
    }
    if (!addr) {
        size_t sz = 0;
        get_current_thread_stack_bounds(addr, sz);
    }
    *stackaddr = addr;
    return 0;
}
static int SYSV_ABI hle_pthread_attr_getstack(const void* attr, void** stackaddr, size_t* stacksize) {
    void* addr = nullptr;
    size_t sz = 2 * 1024 * 1024;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        auto it = g_thread_attrs.find(attr);
        if (it != g_thread_attrs.end()) {
            addr = it->second.stackaddr;
            sz   = it->second.stacksize;
        }
    }
    if (!addr) {
        get_current_thread_stack_bounds(addr, sz);
    }
    if (stackaddr) *stackaddr = addr;
    if (stacksize) *stacksize = sz;
    return 0;
}
static int SYSV_ABI hle_scePthreadAttrGet(uintptr_t thread, void* attr) {
    if (!attr) return -0x7FFDFFEA;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto& dst = g_thread_attrs[attr];
    auto it = g_threads.find(thread);
    if (it != g_threads.end() && it->second->stack_addr) {
        dst.stackaddr = it->second->stack_addr;
        dst.stacksize = it->second->stack_size;
        dst.detachstate = it->second->detached ? 1 : 0;
    } else if (t_this_thread && t_this_thread->stack_addr) {
        dst.stackaddr = t_this_thread->stack_addr;
        dst.stacksize = t_this_thread->stack_size;
    }
    return 0;
}
static int SYSV_ABI hle_pthread_attr_stub() { return 0; }

static HostThreadObj g_main_thread_obj;

static std::shared_ptr<HostThreadObj> find_thread_locked(uintptr_t thread_or_ptr) {
    auto it = g_threads.find(thread_or_ptr);
    if (it != g_threads.end()) return it->second;
    for (const auto& kv : g_threads) {
        if (reinterpret_cast<uintptr_t>(kv.second.get()) == thread_or_ptr) {
            return kv.second;
        }
    }
    return nullptr;
}

static uintptr_t SYSV_ABI hle_pthread_self() {
    if (t_this_thread) return reinterpret_cast<uintptr_t>(t_this_thread.get());
    g_main_thread_obj.id = 1;
    return reinterpret_cast<uintptr_t>(&g_main_thread_obj);
}

static int SYSV_ABI hle_pthread_equal(uintptr_t t1, uintptr_t t2) {
    if (t1 == t2) return 1;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto o1 = find_thread_locked(t1);
    auto o2 = find_thread_locked(t2);
    if (o1 && o2) return (o1.get() == o2.get()) ? 1 : 0;
    return 0;
}

static int SYSV_ABI hle_pthread_detach(uintptr_t thread) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto obj = find_thread_locked(thread);
    if (obj) obj->detached = true;
    return 0;
}

static int SYSV_ABI hle_pthread_join(uintptr_t thread, void** retval) {
    std::shared_ptr<HostThreadObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        obj = find_thread_locked(thread);
        if (!obj) return 3; // ESRCH
    }
    {
        std::unique_lock<std::mutex> lk(obj->mtx);
        while (!obj->finished) {
            if (has_pending_exception()) {
                lk.unlock();
                deliver_pending_exception_on_current_thread();
                lk.lock();
                continue;
            }
            {
                ScopedWaitGuard wg([obj]() { obj->cv.notify_all(); });
                obj->cv.wait(lk, [&]() { return obj->finished || has_pending_exception(); });
            }
            if (has_pending_exception()) {
                lk.unlock();
                deliver_pending_exception_on_current_thread();
                lk.lock();
            }
        }
        if (retval) *retval = obj->retval;
    }
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_threads.erase(thread);
    restore_current_tcb_fs();
    return 0;
}

static void SYSV_ABI hle_pthread_exit(void* retval) {
    run_tls_destructors();
    if (t_this_thread && SyscallManager::instance()) {
        auto obj = t_this_thread;
        if (obj->tcb_addr) {
            SyscallManager::free_thread_tcb(SyscallManager::instance()->vm(), obj->tcb_addr);
            obj->tcb_addr = 0;
        }
        {
            std::lock_guard<std::mutex> lk(obj->mtx);
            obj->retval = retval;
            obj->finished = true;
        }
        obj->cv.notify_all();
#ifdef _WIN32
        ExitThread(0);
#else
        pthread_exit(nullptr);
#endif
    }
}

static int SYSV_ABI hle_scePthreadCreate(uintptr_t* thread, const void* attr, void* (SYSV_ABI *start_routine)(void*), void* arg, const char* name) {
    if (!start_routine || !SyscallManager::instance()) return -0x7FFDFFEA;

    bool is_detached = false;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        auto it = attr ? g_thread_attrs.find(attr) : g_thread_attrs.end();
        if (it != g_thread_attrs.end()) {
            is_detached = (it->second.detachstate == 1);
        }
    }

    uintptr_t tid = g_next_pthread_id.fetch_add(1);
    auto obj = std::make_shared<HostThreadObj>();
    obj->id = tid;
    obj->detached = is_detached;

    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        g_threads[tid] = obj;
    }
    if (thread) *thread = tid;

    std::string tname = name ? name : "ps4_thread";
    std::cout << "[HLE - pthread_create] Lancement thread '" << tname << "' (ID=" << tid
              << ", fn=0x" << std::hex << reinterpret_cast<uintptr_t>(start_routine) << std::dec << ").\n";

    auto thread_body = [obj, start_routine, arg]() {
        t_this_thread = obj;
#ifdef _WIN32
        ULONG guarantee = 65536;
        SetThreadStackGuarantee(&guarantee);
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                        &obj->native_handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
#else
        obj->native_pthread = pthread_self();
        obj->has_native_pthread = true;
#endif
        get_current_thread_stack_bounds(obj->stack_addr, obj->stack_size);
        if (SyscallManager::instance()) {
            obj->tcb_addr = SyscallManager::allocate_thread_tcb(SyscallManager::instance()->vm());
        }
        {
            std::lock_guard<std::mutex> wlk(obj->wait_mtx);
            obj->ready.store(true, std::memory_order_release);
        }
        obj->sleep_cv.notify_all();

        void* ret = start_routine(arg);

        run_tls_destructors();
        if (obj->tcb_addr && SyscallManager::instance()) {
            SyscallManager::free_thread_tcb(SyscallManager::instance()->vm(), obj->tcb_addr);
            obj->tcb_addr = 0;
        }
        {
            std::lock_guard<std::mutex> lk(obj->mtx);
            obj->retval = ret;
            obj->finished = true;
        }
        obj->cv.notify_all();
    };

#ifdef _WIN32
    using BodyFn = decltype(thread_body);
    auto* heap_fn = new BodyFn(std::move(thread_body));
    HANDLE hThread = CreateThread(
        nullptr, 4 * 1024 * 1024,
        [](LPVOID p) -> DWORD {
            std::unique_ptr<BodyFn> fn(static_cast<BodyFn*>(p));
            (*fn)();
            return 0;
        },
        heap_fn, 0, nullptr);
    if (hThread) {
        CloseHandle(hThread);
    } else {
        delete heap_fn;
        return -0x7FFDFFF4;
    }
#else
    std::thread(std::move(thread_body)).detach();
#endif

    {
        std::unique_lock<std::mutex> wlk(obj->wait_mtx);
        obj->sleep_cv.wait(wlk, [&]() { return obj->ready.load(std::memory_order_acquire); });
    }

    return 0;
}

static int SYSV_ABI hle_pthread_create(uintptr_t* thread, const void* attr, void* (SYSV_ABI *start_routine)(void*), void* arg) {
    return (hle_scePthreadCreate(thread, attr, start_routine, arg, "posix_thread") == 0) ? 0 : 11;
}

static int SYSV_ABI hle_pthread_cancel(uintptr_t thread) { (void)thread; return 0; }
static int SYSV_ABI hle_scePthreadRename(uintptr_t thread, const char* name) { (void)thread; (void)name; return 0; }
static int SYSV_ABI hle_scePthreadGetthreadid() {
    if (t_tcb_addr) return *reinterpret_cast<int32_t*>(t_tcb_addr + 0x38);
    return 1;
}
static int SYSV_ABI hle_scePthreadYield() { std::this_thread::yield(); return 0; }
static int SYSV_ABI hle_pthread_cleanup_push(void* routine, void* arg) { (void)routine; (void)arg; return 0; }
static int SYSV_ABI hle_pthread_cleanup_pop(int execute) { (void)execute; return 0; }

// =========================================================================
// Time, Timers, TSC & Sleep
// =========================================================================

std::atomic<uint64_t> g_prof_sleep_us{0};
std::atomic<uint64_t> g_render_sleep_us{0};
std::thread::id g_render_thread_id{};

static void interruptible_sleep_ns(std::chrono::nanoseconds dur) {
    if (dur.count() <= 0) return;
    auto t0 = std::chrono::steady_clock::now();
    bool is_render = (std::this_thread::get_id() == g_render_thread_id);
    static std::atomic<int> s_rlog{0};
    if (is_render && s_rlog.fetch_add(1) < 10) {
        std::cout << "[RENDER_SLEEP] ns=" << dur.count() << "\n";
    }
    auto self = t_this_thread;
    if (!self) {
        std::this_thread::sleep_for(dur);
        auto dt = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        g_prof_sleep_us.fetch_add(dt, std::memory_order_relaxed);
        if (is_render) g_render_sleep_us.fetch_add(dt, std::memory_order_relaxed);
        return;
    }
    auto deadline = std::chrono::steady_clock::now() + dur;
    std::unique_lock<std::mutex> lk(self->wait_mtx);
    for (;;) {
        if (self->pending_sig.load(std::memory_order_acquire) != 0) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            if (std::chrono::steady_clock::now() >= deadline) break;
            continue;
        }
        self->in_hle_wait.store(true, std::memory_order_release);
        self->sleep_cv.wait_until(lk, deadline, [&]() {
            return self->pending_sig.load(std::memory_order_acquire) != 0;
        });
        self->in_hle_wait.store(false, std::memory_order_release);
        if (self->pending_sig.load(std::memory_order_acquire) != 0) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            if (std::chrono::steady_clock::now() >= deadline) break;
            continue;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
    }
    auto dt = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    g_prof_sleep_us.fetch_add(dt, std::memory_order_relaxed);
    if (is_render) g_render_sleep_us.fetch_add(dt, std::memory_order_relaxed);
}

static int SYSV_ABI hle_sceKernelUsleep(unsigned int usec) {
    interruptible_sleep_ns(std::chrono::microseconds(usec));
    restore_current_tcb_fs();
    return 0;
}

static unsigned int SYSV_ABI hle_sleep(unsigned int sec) {
    interruptible_sleep_ns(std::chrono::seconds(sec));
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_nanosleep(const void* req, void* rem) {
    (void)rem;
    if (req) {
        const auto* ts = reinterpret_cast<const int64_t*>(req);
        if (ts[0] > 0 || ts[1] > 0) {
            interruptible_sleep_ns(std::chrono::seconds(ts[0]) + std::chrono::nanoseconds(ts[1]));
        }
    }
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sched_yield() { std::this_thread::yield(); return 0; }
static int SYSV_ABI hle_sched_get_priority_max(int policy) { (void)policy; return 767; }
static int SYSV_ABI hle_sched_get_priority_min(int policy) { (void)policy; return 256; }

static uint64_t SYSV_ABI hle_sceKernelGetProcessTime() {
    auto now = std::chrono::steady_clock::now();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now - g_start_time).count());
}

static uint64_t SYSV_ABI hle_sceKernelGetProcessTimeCounter() {
    auto now = std::chrono::steady_clock::now();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - g_start_time).count());
}

static uint64_t SYSV_ABI hle_sceKernelGetProcessTimeCounterFrequency() {
    return 1000000000ULL; // 1 GHz (1 tick = 1 ns)
}

static uint64_t SYSV_ABI hle_sceKernelReadTsc() {
    return hle_sceKernelGetProcessTimeCounter();
}

static uint64_t SYSV_ABI hle_sceKernelGetTscFrequency() {
    return 1000000000ULL;
}

static int SYSV_ABI hle_sceKernelGetCurrentCpu() { return 0; }

static int SYSV_ABI hle_clock_gettime(int clock_id, void* tp) {
    if (tp) {
        auto* ts = reinterpret_cast<ps4_timespec_t*>(tp);
        if (clock_id == 4 || clock_id == 1) { // MONOTONIC
            auto now = std::chrono::steady_clock::now() - g_start_time;
            auto secs = std::chrono::duration_cast<std::chrono::seconds>(now);
            auto nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs);
            ts->tv_sec = secs.count();
            ts->tv_nsec = nsecs.count();
        } else {
            auto now = std::chrono::system_clock::now().time_since_epoch();
            auto secs = std::chrono::duration_cast<std::chrono::seconds>(now);
            auto nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs);
            ts->tv_sec = secs.count();
            ts->tv_nsec = nsecs.count();
        }
    }
    return 0;
}

static int SYSV_ABI hle_clock_getres(int clock_id, void* res) {
    (void)clock_id;
    if (res) {
        auto* ts = reinterpret_cast<ps4_timespec_t*>(res);
        ts->tv_sec = 0;
        ts->tv_nsec = 1000;
    }
    return 0;
}

static int SYSV_ABI hle_gettimeofday(void* tv, void* tz) {
    (void)tz;
    if (tv) {
        auto now = std::chrono::system_clock::now().time_since_epoch();
        auto secs = std::chrono::duration_cast<std::chrono::seconds>(now);
        auto usecs = std::chrono::duration_cast<std::chrono::microseconds>(now - secs);
        auto* t = reinterpret_cast<int64_t*>(tv);
        t[0] = secs.count();
        t[1] = usecs.count();
    }
    return 0;
}

// =========================================================================
// Unresolved Stub Logger Pool
// =========================================================================
static int64_t SYSV_ABI hle_unresolved_stub() {
    return 0;
}

static std::mutex g_unresolved_mutex;
static std::vector<std::string> g_unresolved_names;
static std::vector<bool> g_unresolved_logged;

static int64_t SYSV_ABI hle_unresolved_logger(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    std::lock_guard<std::mutex> lock(g_unresolved_mutex);
    if (a0 < g_unresolved_names.size() && !g_unresolved_logged[a0]) {
        g_unresolved_logged[a0] = true;
        std::cout << "[HLE - Appel Non Resolu] " << g_unresolved_names[a0]
                  << " | RSI=0x" << std::hex << a1
                  << " RDX=0x" << a2
                  << " RCX=0x" << a3 << std::dec << "\n";
    }
    return 0; // SCE_OK
}


uintptr_t SyscallManager::create_unresolved_stub(const std::string& name) {
    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(g_unresolved_mutex);
        id = g_unresolved_names.size();
        g_unresolved_names.push_back(name);
        g_unresolved_logged.push_back(false);
    }

    if (!m_trampoline_page || (m_trampoline_offset + 64) > TRAMPOLINE_POOL_SIZE) {
        return reinterpret_cast<uintptr_t>(&hle_unresolved_stub);
    }

    uint8_t* code = m_trampoline_page + m_trampoline_offset;
    m_trampoline_offset += 64;

    uintptr_t logger_addr = reinterpret_cast<uintptr_t>(&hle_unresolved_logger);

    uint8_t thunk[64];
    std::memset(thunk, 0x90, sizeof(thunk));

    size_t idx = 0;
    thunk[idx++] = 0x57; // push rdi
    thunk[idx++] = 0x56; // push rsi
    thunk[idx++] = 0x52; // push rdx
    thunk[idx++] = 0x51; // push rcx
    thunk[idx++] = 0x41; thunk[idx++] = 0x50; // push r8
    thunk[idx++] = 0x41; thunk[idx++] = 0x51; // push r9
    thunk[idx++] = 0x41; thunk[idx++] = 0x52; // push r10
    thunk[idx++] = 0x41; thunk[idx++] = 0x53; // push r11
    thunk[idx++] = 0x48; thunk[idx++] = 0x83; thunk[idx++] = 0xEC; thunk[idx++] = 0x08; // sub rsp, 8

    // mov rdi, id
    thunk[idx++] = 0x48; thunk[idx++] = 0xBF;
    std::memcpy(&thunk[idx], &id, 8);
    idx += 8;

    // mov rax, logger_addr
    thunk[idx++] = 0x48; thunk[idx++] = 0xB8;
    std::memcpy(&thunk[idx], &logger_addr, 8);
    idx += 8;

    // call rax
    thunk[idx++] = 0xFF; thunk[idx++] = 0xD0;

    // add rsp, 8
    thunk[idx++] = 0x48; thunk[idx++] = 0x83; thunk[idx++] = 0xC4; thunk[idx++] = 0x08;

    // pop r11..rdi
    thunk[idx++] = 0x41; thunk[idx++] = 0x5B;
    thunk[idx++] = 0x41; thunk[idx++] = 0x5A;
    thunk[idx++] = 0x41; thunk[idx++] = 0x59;
    thunk[idx++] = 0x41; thunk[idx++] = 0x58;
    thunk[idx++] = 0x59;
    thunk[idx++] = 0x5A;
    thunk[idx++] = 0x5E;
    thunk[idx++] = 0x5F;

    thunk[idx++] = 0x31; thunk[idx++] = 0xC0; // xor eax, eax
    thunk[idx++] = 0xC3; // ret

    std::memcpy(code, thunk, sizeof(thunk));
    return reinterpret_cast<uintptr_t>(code);
}

// =========================================================================
// SyscallManager Construction, Registration & NID Resolution
// =========================================================================

SyscallManager::SyscallManager(VirtualMemoryManager& vm)
    : m_vm(vm) {
    s_instance = this;
    m_trampoline_page = reinterpret_cast<uint8_t*>(
        m_vm.allocate(0, TRAMPOLINE_POOL_SIZE, MemoryProtection::ReadWriteExecute)
    );
    init_signal_trampoline(m_trampoline_page, m_trampoline_offset);
    register_default_hle();
    register_sce_libraries();
}

SyscallManager::~SyscallManager() {
    if (s_instance == this) s_instance = nullptr;
    if (m_trampoline_page) {
        m_vm.free(m_trampoline_page, TRAMPOLINE_POOL_SIZE);
        m_trampoline_page = nullptr;
    }
}

uintptr_t SyscallManager::create_trampoline(uintptr_t host_func_ptr) {
#if defined(_MSC_VER) && !defined(__clang__)
    if (!m_trampoline_page || (m_trampoline_offset + 64) > TRAMPOLINE_POOL_SIZE) {
        return host_func_ptr;
    }

    uint8_t* code = m_trampoline_page + m_trampoline_offset;
    m_trampoline_offset += 64;

    uint8_t thunk[] = {
        0x48, 0x83, 0xEC, 0x38,                         // sub rsp, 56
        0x4C, 0x89, 0x44, 0x24, 0x20,                   // mov [rsp+32], r8  (arg 5)
        0x4C, 0x89, 0x4C, 0x24, 0x28,                   // mov [rsp+40], r9  (arg 6)
        0x49, 0x89, 0xC9,                               // mov r9, rcx       (arg 4)
        0x49, 0x89, 0xD0,                               // mov r8, rdx       (arg 3)
        0x48, 0x89, 0xF2,                               // mov rdx, rsi      (arg 2)
        0x48, 0x89, 0xF9,                               // mov rcx, rdi      (arg 1)
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,             // mov rax, host_func_ptr
        0xFF, 0xD0,                                     // call rax
        0x48, 0x83, 0xC4, 0x38,                         // add rsp, 56
        0xC3                                            // ret
    };

    std::memcpy(&thunk[26], &host_func_ptr, sizeof(uintptr_t));
    std::memcpy(code, thunk, sizeof(thunk));

    return reinterpret_cast<uintptr_t>(code);
#else
    return host_func_ptr;
#endif
}

void SyscallManager::register_symbol(const std::string& name, uint64_t nid, uintptr_t host_func_ptr) {
    uintptr_t callable_ptr = create_trampoline(host_func_ptr);
    std::lock_guard<std::mutex> lock(m_sym_mutex);
    m_named_symbols[name] = callable_ptr;

    uint64_t effective_nid = nid;
    if (effective_nid == 0 && name.find('#') == std::string::npos) {
        effective_nid = Loader::compute_ps4_nid(name);
    }
    if (effective_nid != 0) {
        m_nid_symbols[effective_nid] = callable_ptr;
    }
}

void SyscallManager::register_data_symbol(const std::string& name, uint64_t nid, void* host_data_ptr) {
    uintptr_t ptr = reinterpret_cast<uintptr_t>(host_data_ptr);
    std::lock_guard<std::mutex> lock(m_sym_mutex);
    m_named_symbols[name] = ptr;

    uint64_t effective_nid = nid;
    if (effective_nid == 0 && name.find('#') == std::string::npos) {
        effective_nid = Loader::compute_ps4_nid(name);
    }
    if (effective_nid != 0) {
        m_nid_symbols[effective_nid] = ptr;
    }
}

void SyscallManager::register_prx_symbol(const std::string& name, uint64_t nid, uintptr_t prx_vaddr) {
    std::lock_guard<std::mutex> lock(m_sym_mutex);
    m_named_symbols[name] = prx_vaddr;
    if (nid != 0) {
        m_prx_symbols[nid] = prx_vaddr;
    }
}


void SyscallManager::register_default_hle() {
    // Objets globaux de donnees (STT_OBJECT)
    static uint64_t g_stack_chk_guard = 0xDEADBEEFCAFEBABEULL;
    static const char* g_progname_str = "eboot.bin";
    static uint64_t g_need_sce_libc   = 1;
    static const char* g_dummy_env[1] = { nullptr };
    static const char** g_environ_ptr = g_dummy_env;

    register_data_symbol("__stack_chk_guard", 0, &g_stack_chk_guard);
    register_data_symbol("__progname", 0, &g_progname_str);
    register_data_symbol("Need_sceLibcInternal", 0, &g_need_sce_libc);
    register_data_symbol("Need_sceLibc", 0, &g_need_sce_libc);
    register_data_symbol("environ", 0, &g_environ_ptr);
    register_data_symbol("__environ", 0, &g_environ_ptr);

    // Macros d'enregistrement automatique avec hachage SHA-1 NID
    #define REG_HLE(fn_name, impl) register_symbol(fn_name, 0, reinterpret_cast<uintptr_t>(&impl))

    // Modules, Processus, Signaux & RTLD
    REG_HLE("sceKernelLoadStartModule", hle_sceKernelLoadStartModule);
    REG_HLE("sceKernelStopUnloadModule", hle_sceKernelStopUnloadModule);
    REG_HLE("sceKernelDlsym", hle_sceKernelDlsym);
    REG_HLE("sceKernelGetModuleList", hle_sceKernelGetModuleList);
    REG_HLE("sceKernelGetModuleInfo", hle_sceKernelGetModuleInfo);
    REG_HLE("sceKernelGetModuleInfoFromAddr", hle_sceKernelGetModuleInfoFromAddr);
    REG_HLE("sceKernelGetProcParam", hle_sceKernelGetProcParam);
    REG_HLE("_sceKernelRtldSetApplicationHeapAPI", hle__sceKernelRtldSetApplicationHeapAPI);
    REG_HLE("sceKernelInternalMemoryGetModuleSegmentInfo", hle_sceKernelInternalMemoryGetModuleSegmentInfo);
    REG_HLE("__elf_phdr_match_addr", hle___elf_phdr_match_addr);
    REG_HLE("sceKernelDebugRaiseException", hle_sceKernelDebugRaiseException);
    REG_HLE("sceKernelDebugRaiseExceptionOnReleaseMode", hle_sceKernelDebugRaiseExceptionOnReleaseMode);
    REG_HLE("sceKernelInstallExceptionHandler", hle_sceKernelInstallExceptionHandler);
    REG_HLE("sceKernelRemoveExceptionHandler", hle_sceKernelRemoveExceptionHandler);
    REG_HLE("sceKernelRaiseException", hle_sceKernelRaiseException);
    REG_HLE("sceKernelExitProcess", hle_exit);
    REG_HLE("sceKernelGetCompiledSdkVersion", hle_sceKernelGetCompiledSdkVersion);
    REG_HLE("sceKernelIsNeoMode", hle_sceKernelIsNeoMode);
    REG_HLE("sceKernelGetCpumode", hle_sceKernelGetCpumode);
    REG_HLE("sceKernelIsAddressSanitizerEnabled", hle_sceKernelIsAddressSanitizerEnabled);
    REG_HLE("sceLibcHeapGetTraceInfo", hle_sceLibcHeapGetTraceInfo);

    REG_HLE("__tls_get_addr", hle___tls_get_addr);
    REG_HLE("__stack_chk_fail", hle___stack_chk_fail);
    REG_HLE("__error", hle___error);
    REG_HLE("exit", hle_exit);
    REG_HLE("_exit", hle_exit);
    REG_HLE("getpid", hle_getpid);
    REG_HLE("getpagesize", hle_getpagesize);
    REG_HLE("sysconf", hle_sysconf);
    REG_HLE("sigprocmask", hle_sigprocmask);
    REG_HLE("_sigprocmask", hle_sigprocmask);
    REG_HLE("sigaction", hle_sigaction);
    REG_HLE("sigfillset", hle_sigfillset);
    REG_HLE("signal", hle_signal);
    REG_HLE("raise", hle_raise);
    REG_HLE("getrusage", hle_getrusage);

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
    REG_HLE("fcntl", hle_fcntl);
    REG_HLE("_fcntl", hle_fcntl);
    REG_HLE("ioctl", hle_ioctl);
    REG_HLE("_ioctl", hle_ioctl);
    REG_HLE("malloc", hle_malloc);
    REG_HLE("free", hle_free);
    REG_HLE("printf", hle_printf);
    REG_HLE("puts", hle_puts);

    // Memoire virtuelle & Direct Memory
    REG_HLE("mmap", hle_mmap);
    REG_HLE("munmap", hle_munmap);
    REG_HLE("sceKernelMunmap", hle_sceKernelMunmap);
    REG_HLE("mprotect", hle_mprotect);
    REG_HLE("sceKernelMprotect", hle_sceKernelMprotect);
    REG_HLE("sceKernelMlock", hle_sceKernelMlock);
    REG_HLE("msync", hle_msync);
    REG_HLE("madvise", hle_madvise);
    REG_HLE("sceKernelAllocateDirectMemory", hle_sceKernelAllocateDirectMemory);
    REG_HLE("sceKernelAllocateMainDirectMemory", hle_sceKernelAllocateMainDirectMemory);
    REG_HLE("sceKernelMapDirectMemory", hle_sceKernelMapDirectMemory);
    REG_HLE("sceKernelMapNamedDirectMemory", hle_sceKernelMapNamedDirectMemory);
    REG_HLE("sceKernelMapNamedFlexibleMemory", hle_sceKernelMapNamedFlexibleMemory);
    REG_HLE("sceKernelMapFlexibleMemory", hle_sceKernelMapFlexibleMemory);
    REG_HLE("sceKernelReserveVirtualRange", hle_sceKernelReserveVirtualRange);
    REG_HLE("sceKernelCheckedReleaseDirectMemory", hle_sceKernelCheckedReleaseDirectMemory);
    REG_HLE("sceKernelReleaseDirectMemory", hle_sceKernelReleaseDirectMemory);
    REG_HLE("sceKernelGetDirectMemorySize", hle_sceKernelGetDirectMemorySize);
    REG_HLE("sceKernelAvailableDirectMemorySize", hle_sceKernelAvailableDirectMemorySize);
    REG_HLE("sceKernelVirtualQuery", hle_sceKernelVirtualQuery);
    REG_HLE("sceKernelDirectMemoryQuery", hle_sceKernelDirectMemoryQuery);
    REG_HLE("sceKernelSetVirtualRangeName", hle_sceKernelSetVirtualRangeName);

    // Synchronisation (POSIX + scePthread + Kernel Sema/EventFlag/Equeue)
    REG_HLE("pthread_once", hle_pthread_once);
    REG_HLE("scePthreadOnce", hle_pthread_once);
    REG_HLE("pthread_key_create", hle_pthread_key_create);
    REG_HLE("scePthreadKeyCreate", hle_pthread_key_create);
    REG_HLE("pthread_key_delete", hle_pthread_key_delete);
    REG_HLE("scePthreadKeyDelete", hle_pthread_key_delete);
    REG_HLE("pthread_getspecific", hle_pthread_getspecific);
    REG_HLE("scePthreadGetspecific", hle_pthread_getspecific);
    REG_HLE("pthread_setspecific", hle_pthread_setspecific);
    REG_HLE("scePthreadSetspecific", hle_pthread_setspecific);

    REG_HLE("pthread_mutexattr_init", hle_pthread_mutexattr_init);
    REG_HLE("scePthreadMutexattrInit", hle_pthread_mutexattr_init);
    REG_HLE("pthread_mutexattr_settype", hle_pthread_mutexattr_settype);
    REG_HLE("scePthreadMutexattrSettype", hle_pthread_mutexattr_settype);
    REG_HLE("pthread_mutexattr_setprotocol", hle_pthread_mutexattr_setprotocol);
    REG_HLE("scePthreadMutexattrSetprotocol", hle_pthread_mutexattr_setprotocol);
    REG_HLE("pthread_mutexattr_destroy", hle_pthread_mutexattr_destroy);
    REG_HLE("scePthreadMutexattrDestroy", hle_pthread_mutexattr_destroy);

    REG_HLE("pthread_mutex_init", hle_pthread_mutex_init);
    REG_HLE("scePthreadMutexInit", hle_scePthreadMutexInit);
    REG_HLE("pthread_mutex_lock", hle_pthread_mutex_lock);
    REG_HLE("scePthreadMutexLock", hle_scePthreadMutexLock);
    REG_HLE("pthread_mutex_trylock", hle_pthread_mutex_trylock);
    REG_HLE("scePthreadMutexTrylock", hle_scePthreadMutexTrylock);
    REG_HLE("pthread_mutex_unlock", hle_pthread_mutex_unlock);
    REG_HLE("scePthreadMutexUnlock", hle_scePthreadMutexUnlock);
    REG_HLE("pthread_mutex_destroy", hle_pthread_mutex_destroy);
    REG_HLE("scePthreadMutexDestroy", hle_scePthreadMutexDestroy);

    REG_HLE("pthread_condattr_init", hle_pthread_condattr_init);
    REG_HLE("scePthreadCondattrInit", hle_pthread_condattr_init);
    REG_HLE("pthread_condattr_destroy", hle_pthread_condattr_destroy);
    REG_HLE("scePthreadCondattrDestroy", hle_pthread_condattr_destroy);
    REG_HLE("pthread_cond_init", hle_pthread_cond_init);
    REG_HLE("scePthreadCondInit", hle_scePthreadCondInit);
    REG_HLE("pthread_cond_wait", hle_pthread_cond_wait);
    REG_HLE("scePthreadCondWait", hle_scePthreadCondWait);
    REG_HLE("pthread_cond_timedwait", hle_pthread_cond_timedwait);
    REG_HLE("scePthreadCondTimedwait", hle_scePthreadCondTimedwait);
    REG_HLE("pthread_cond_signal", hle_pthread_cond_signal);
    REG_HLE("scePthreadCondSignal", hle_pthread_cond_signal);
    REG_HLE("pthread_cond_broadcast", hle_pthread_cond_broadcast);
    REG_HLE("scePthreadCondBroadcast", hle_pthread_cond_broadcast);
    REG_HLE("pthread_cond_destroy", hle_pthread_cond_destroy);
    REG_HLE("scePthreadCondDestroy", hle_pthread_cond_destroy);

    REG_HLE("pthread_rwlock_init", hle_pthread_rwlock_init);
    REG_HLE("scePthreadRwlockInit", hle_scePthreadRwlockInit);
    REG_HLE("pthread_rwlock_rdlock", hle_pthread_rwlock_rdlock);
    REG_HLE("scePthreadRwlockRdlock", hle_pthread_rwlock_rdlock);
    REG_HLE("pthread_rwlock_tryrdlock", hle_pthread_rwlock_tryrdlock);
    REG_HLE("scePthreadRwlockTryrdlock", hle_pthread_rwlock_tryrdlock);
    REG_HLE("pthread_rwlock_wrlock", hle_pthread_rwlock_wrlock);
    REG_HLE("scePthreadRwlockWrlock", hle_pthread_rwlock_wrlock);
    REG_HLE("pthread_rwlock_trywrlock", hle_pthread_rwlock_trywrlock);
    REG_HLE("scePthreadRwlockTrywrlock", hle_pthread_rwlock_trywrlock);
    REG_HLE("pthread_rwlock_unlock", hle_pthread_rwlock_unlock);
    REG_HLE("scePthreadRwlockUnlock", hle_pthread_rwlock_unlock);
    REG_HLE("pthread_rwlock_destroy", hle_pthread_rwlock_destroy);
    REG_HLE("scePthreadRwlockDestroy", hle_pthread_rwlock_destroy);

    REG_HLE("sem_init", hle_sem_init);
    REG_HLE("sem_destroy", hle_sem_destroy);
    REG_HLE("sem_wait", hle_sem_wait);
    REG_HLE("sem_trywait", hle_sem_trywait);
    REG_HLE("sem_post", hle_sem_post);
    REG_HLE("sceKernelCreateSema", hle_sceKernelCreateSema);
    REG_HLE("sceKernelWaitSema", hle_sceKernelWaitSema);
    REG_HLE("sceKernelPollSema", hle_sceKernelPollSema);
    REG_HLE("sceKernelSignalSema", hle_sceKernelSignalSema);
    REG_HLE("sceKernelDeleteSema", hle_sceKernelDeleteSema);
    REG_HLE("sceKernelCancelSema", hle_sceKernelCancelSema);

    REG_HLE("sceKernelCreateEventFlag", hle_sceKernelCreateEventFlag);
    REG_HLE("sceKernelSetEventFlag", hle_sceKernelSetEventFlag);
    REG_HLE("sceKernelClearEventFlag", hle_sceKernelClearEventFlag);
    REG_HLE("sceKernelWaitEventFlag", hle_sceKernelWaitEventFlag);
    REG_HLE("sceKernelPollEventFlag", hle_sceKernelPollEventFlag);
    REG_HLE("sceKernelDeleteEventFlag", hle_sceKernelDeleteEventFlag);

    REG_HLE("sceKernelCreateEqueue", hle_sceKernelCreateEqueue);
    REG_HLE("sceKernelDeleteEqueue", hle_sceKernelDeleteEqueue);
    REG_HLE("sceKernelWaitEqueue", hle_sceKernelWaitEqueue);
    REG_HLE("sceKernelPollEqueue", hle_sceKernelPollEqueue);
    REG_HLE("sceKernelAddUserEvent", hle_sceKernelAddUserEvent);
    REG_HLE("sceKernelAddUserEventEdge", hle_sceKernelAddUserEventEdge);
    REG_HLE("sceKernelDeleteUserEvent", hle_sceKernelDeleteUserEvent);
    REG_HLE("sceKernelTriggerUserEvent", hle_sceKernelTriggerUserEvent);
    REG_HLE("sceKernelGetEventUserData", hle_sceKernelGetEventUserData);
    REG_HLE("sceKernelGetEventData", hle_sceKernelGetEventData);
    REG_HLE("sceKernelGetEventFflags", hle_sceKernelGetEventFflags);
    REG_HLE("sceKernelGetEventFilter", hle_sceKernelGetEventFilter);
    REG_HLE("sceKernelGetEventId", hle_sceKernelGetEventId);

    // Threads
    REG_HLE("pthread_attr_init", hle_pthread_attr_init);
    REG_HLE("scePthreadAttrInit", hle_pthread_attr_init);
    REG_HLE("pthread_attr_destroy", hle_pthread_attr_destroy);
    REG_HLE("scePthreadAttrDestroy", hle_pthread_attr_destroy);
    REG_HLE("pthread_attr_setdetachstate", hle_pthread_attr_setdetachstate);
    REG_HLE("scePthreadAttrSetdetachstate", hle_pthread_attr_setdetachstate);
    REG_HLE("pthread_attr_getdetachstate", hle_pthread_attr_getdetachstate);
    REG_HLE("scePthreadAttrGetdetachstate", hle_pthread_attr_getdetachstate);
    REG_HLE("pthread_attr_setstacksize", hle_pthread_attr_setstacksize);
    REG_HLE("scePthreadAttrSetstacksize", hle_pthread_attr_setstacksize);
    REG_HLE("pthread_attr_getstacksize", hle_pthread_attr_getstacksize);
    REG_HLE("scePthreadAttrGetstacksize", hle_pthread_attr_getstacksize);
    REG_HLE("pthread_attr_getstack", hle_pthread_attr_getstack);
    REG_HLE("scePthreadAttrGetstack", hle_pthread_attr_getstack);
    REG_HLE("pthread_attr_getstackaddr", hle_pthread_attr_getstackaddr);
    REG_HLE("scePthreadAttrGetstackaddr", hle_pthread_attr_getstackaddr);
    REG_HLE("pthread_attr_setschedparam", hle_pthread_attr_stub);
    REG_HLE("scePthreadAttrSetschedparam", hle_pthread_attr_stub);
    REG_HLE("scePthreadAttrGetschedparam", hle_pthread_attr_stub);
    REG_HLE("scePthreadAttrSetschedpolicy", hle_pthread_attr_stub);
    REG_HLE("scePthreadAttrSetinheritsched", hle_pthread_attr_stub);
    REG_HLE("scePthreadAttrSetaffinity", hle_pthread_attr_stub);
    REG_HLE("scePthreadAttrGetaffinity", hle_pthread_attr_stub);
    REG_HLE("scePthreadAttrGet", hle_scePthreadAttrGet);
    REG_HLE("scePthreadAttrGet_np", hle_scePthreadAttrGet);
    REG_HLE("pthread_attr_get_np", hle_scePthreadAttrGet);

    REG_HLE("pthread_create", hle_pthread_create);
    REG_HLE("scePthreadCreate", hle_scePthreadCreate);
    REG_HLE("pthread_exit", hle_pthread_exit);
    REG_HLE("scePthreadExit", hle_pthread_exit);
    REG_HLE("pthread_join", hle_pthread_join);
    REG_HLE("scePthreadJoin", hle_pthread_join);
    REG_HLE("pthread_detach", hle_pthread_detach);
    REG_HLE("scePthreadDetach", hle_pthread_detach);
    REG_HLE("pthread_self", hle_pthread_self);
    REG_HLE("scePthreadSelf", hle_pthread_self);
    REG_HLE("pthread_equal", hle_pthread_equal);
    REG_HLE("scePthreadEqual", hle_pthread_equal);
    REG_HLE("pthread_cancel", hle_pthread_cancel);
    REG_HLE("scePthreadRename", hle_scePthreadRename);
    REG_HLE("scePthreadGetname", hle_pthread_attr_stub);
    REG_HLE("scePthreadSetaffinity", hle_pthread_attr_stub);
    REG_HLE("scePthreadGetaffinity", hle_pthread_attr_stub);
    REG_HLE("scePthreadSetprio", hle_pthread_attr_stub);
    REG_HLE("scePthreadGetprio", hle_pthread_attr_stub);
    REG_HLE("scePthreadGetschedparam", hle_pthread_attr_stub);
    REG_HLE("scePthreadSetschedparam", hle_pthread_attr_stub);
    REG_HLE("pthread_getschedparam", hle_pthread_attr_stub);
    REG_HLE("pthread_setschedparam", hle_pthread_attr_stub);
    REG_HLE("scePthreadGetthreadid", hle_scePthreadGetthreadid);
    REG_HLE("scePthreadYield", hle_scePthreadYield);
    REG_HLE("pthread_cleanup_push", hle_pthread_cleanup_push);
    REG_HLE("pthread_cleanup_pop", hle_pthread_cleanup_pop);
    REG_HLE("__pthread_cleanup_push_imp", hle_pthread_cleanup_push);
    REG_HLE("__pthread_cleanup_pop_imp", hle_pthread_cleanup_pop);

    // Temps & Horloges
    REG_HLE("clock_gettime", hle_clock_gettime);
    REG_HLE("sceKernelClockGettime", hle_clock_gettime);
    REG_HLE("clock_getres", hle_clock_getres);
    REG_HLE("gettimeofday", hle_gettimeofday);
    REG_HLE("sceKernelGettimeofday", hle_gettimeofday);
    REG_HLE("nanosleep", hle_nanosleep);
    REG_HLE("_nanosleep", hle_nanosleep);
    REG_HLE("sceKernelNanosleep", hle_nanosleep);
    REG_HLE("usleep", hle_sceKernelUsleep);
    REG_HLE("sleep", hle_sleep);
    REG_HLE("sceKernelUsleep", hle_sceKernelUsleep);
    REG_HLE("sched_yield", hle_sched_yield);
    REG_HLE("sched_get_priority_max", hle_sched_get_priority_max);
    REG_HLE("sched_get_priority_min", hle_sched_get_priority_min);
    REG_HLE("sceKernelGetProcessTime", hle_sceKernelGetProcessTime);
    REG_HLE("sceKernelGetProcessTimeCounter", hle_sceKernelGetProcessTimeCounter);
    REG_HLE("sceKernelGetProcessTimeCounterFrequency", hle_sceKernelGetProcessTimeCounterFrequency);
    REG_HLE("sceKernelReadTsc", hle_sceKernelReadTsc);
    REG_HLE("sceKernelGetTscFrequency", hle_sceKernelGetTscFrequency);
    REG_HLE("sceKernelGetCurrentCpu", hle_sceKernelGetCurrentCpu);

    #undef REG_HLE
}

uintptr_t SyscallManager::resolve(const std::string& name, bool* out_resolved) {
    if (out_resolved) *out_resolved = true;

    {
        std::lock_guard<std::mutex> lock(m_sym_mutex);

        // 1. Nom exact
        auto it = m_named_symbols.find(name);
        if (it != m_named_symbols.end()) {
            return it->second;
        }

        // 2. Decodage NID Base64 -> PRX exports d'abord, puis HLE NIDs
        uint64_t b64_nid = Loader::decode_ps4_b64_nid(name);
        if (b64_nid != 0) {
            auto pit = m_prx_symbols.find(b64_nid);
            if (pit != m_prx_symbols.end()) {
                return pit->second;
            }
            auto hit = m_nid_symbols.find(b64_nid);
            if (hit != m_nid_symbols.end()) {
                return hit->second;
            }
        }

        // 3. NID hexadecimal explicite
        size_t hex_pos = name.find("0x");
        if (hex_pos != std::string::npos && hex_pos + 2 < name.size()) {
            char* end = nullptr;
            uint64_t parsed_nid = std::strtoull(name.c_str() + hex_pos, &end, 16);
            if (end != name.c_str() + hex_pos) {
                auto hit = m_nid_symbols.find(parsed_nid);
                if (hit != m_nid_symbols.end()) {
                    return hit->second;
                }
            }
        }

        // 4. Hachage SHA-1 d'un nom clair
        if (name.find('#') == std::string::npos) {
            uint64_t computed = Loader::compute_ps4_nid(name);
            auto pit = m_prx_symbols.find(computed);
            if (pit != m_prx_symbols.end()) return pit->second;
            auto hit = m_nid_symbols.find(computed);
            if (hit != m_nid_symbols.end()) return hit->second;
        }
    }

    if (out_resolved) *out_resolved = false;
    return create_unresolved_stub(name);
}

uintptr_t SyscallManager::resolve_nid(uint64_t nid) {
    std::lock_guard<std::mutex> lock(m_sym_mutex);
    auto pit = m_prx_symbols.find(nid);
    if (pit != m_prx_symbols.end()) return pit->second;
    auto it = m_nid_symbols.find(nid);
    if (it != m_nid_symbols.end()) return it->second;
    return 0;
}

} // namespace Kernel
