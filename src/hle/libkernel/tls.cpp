// =========================================================================
// libkernel : registre FS, TLS statique/dynamique et blocs TCB
// =========================================================================

#include "hle/hle_internal.h"
#include "common/log.h"

namespace Kernel {

uintptr_t g_main_tcb_addr = 0;
thread_local uintptr_t t_tcb_addr = 0;
thread_local int t_errno = 0;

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

uintptr_t SyscallManager::allocate_thread_tcb(VirtualMemoryManager& vm) {
    constexpr size_t TLS_TOTAL = 128 * 1024;
    void* raw = vm.allocate(0, TLS_TOTAL, MemoryProtection::ReadWrite);
    if (!raw) {
        LOG_ERROR(MEMORY, "allocate_thread_tcb: echec allocation TLS_TOTAL=0x%llX",
                  static_cast<unsigned long long>(TLS_TOTAL));
        return 0;
    }

    uintptr_t base_addr = reinterpret_cast<uintptr_t>(raw);
    std::memset(raw, 0, TLS_TOTAL);
    uintptr_t tcb_addr = base_addr + (TLS_TOTAL / 2);

    LOG_DEBUG(MEMORY, "allocate_thread_tcb: base=0x%llX tcb=0x%llX size=0x%llX",
              static_cast<unsigned long long>(base_addr),
              static_cast<unsigned long long>(tcb_addr),
              static_cast<unsigned long long>(TLS_TOTAL));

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
                LOG_DEBUG(MEMORY, "allocate_thread_tcb: TLS statique copie image=0x%llX filesz=0x%llX -> dest=0x%llX",
                          static_cast<unsigned long long>(exe_tls.image_addr),
                          static_cast<unsigned long long>(exe_tls.filesz),
                          static_cast<unsigned long long>(tcb_addr - aligned_sz));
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

    LOG_INFO(MEMORY, "allocate_thread_tcb: tid=%d tcb=0x%llX %%fs:0=0x%llX (FS_BASE installe)",
             tid,
             static_cast<unsigned long long>(tcb_addr),
             static_cast<unsigned long long>(tcb_addr));

    return tcb_addr;
}

void SyscallManager::free_thread_tcb(VirtualMemoryManager& vm, uintptr_t tcb_addr) {
    if (!tcb_addr) return;
    constexpr size_t TLS_TOTAL = 128 * 1024;
    uintptr_t base_addr = tcb_addr - (TLS_TOTAL / 2);
    LOG_DEBUG(MEMORY, "free_thread_tcb: tcb=0x%llX base=0x%llX size=0x%llX",
              static_cast<unsigned long long>(tcb_addr),
              static_cast<unsigned long long>(base_addr),
              static_cast<unsigned long long>(TLS_TOTAL));
    vm.free(reinterpret_cast<void*>(base_addr), TLS_TOTAL);
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_kernel_tls(SyscallManager& mgr) {
    REG_HLE("__tls_get_addr", hle___tls_get_addr);
}

} // namespace Kernel
