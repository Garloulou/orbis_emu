// =========================================================================
// libkernel : memoire virtuelle, direct memory, flexible memory
// =========================================================================

#include "hle/hle_internal.h"
#include <algorithm>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace Kernel {

namespace {
constexpr int SCE_ERR_EINVAL = -0x7FFDFFEA; // 0x80020016
constexpr int SCE_ERR_ENOMEM = -0x7FFDFFF4; // 0x8002000C
constexpr int SCE_ERR_EACCES = -0x7FFDFFF3; // 0x8002000D
constexpr int SCE_MAP_FIXED  = 0x10;
constexpr int SCE_MAP_ANON   = 0x1000;
} // namespace

// =========================================================================
// Virtual Memory, Direct Memory & VirtualQuery
// =========================================================================

static int SYSV_ABI hle_sceKernelAllocateDirectMemory(uint64_t searchStart, uint64_t searchEnd, size_t length, size_t alignment, int type, uint64_t* outAddr) {
    if (!outAddr || length == 0 || !SyscallManager::instance()) {
        HLE_ERR("Memory", "sceKernelAllocateDirectMemory invalide (outAddr=" << outAddr << ", len=0x" << std::hex << length << std::dec << ")");
        return SCE_ERR_EINVAL;
    }
    int r = SyscallManager::instance()->vm().allocate_direct_memory(searchStart, searchEnd, length, alignment, type, outAddr);
    if (r != 0) {
        HLE_ERR("Memory", "sceKernelAllocateDirectMemory ECHEC len=0x" << std::hex << length << " align=0x" << alignment << " type=" << std::dec << type << " r=0x" << std::hex << r << std::dec);
    } else {
        std::cout << "[HLE - sceKernelAllocateDirectMemory] (" << (length / 1024) << " Ko, type=" << type << ") -> offset 0x"
                  << std::hex << *outAddr << std::dec << "\n";
    }
    return r;
}

static int SYSV_ABI hle_sceKernelAllocateMainDirectMemory(size_t length, size_t alignment, int type, uint64_t* outAddr) {
    return hle_sceKernelAllocateDirectMemory(0, VirtualMemoryManager::TOTAL_DIRECT_MEMORY, length, alignment, type, outAddr);
}

static int SYSV_ABI hle_sceKernelMapNamedDirectMemory(void** outAddr, size_t size, int protection, int flags, uint64_t directMemOffset, size_t alignment, const char* name) {
    if (!outAddr || size == 0 || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    auto& vm = SyscallManager::instance()->vm();
    uintptr_t req = reinterpret_cast<uintptr_t>(*outAddr);
    int r = vm.map_direct_memory(outAddr, size, VirtualMemoryManager::from_ps4_prot(protection),
                                 flags, directMemOffset, alignment, name ? name : "NamedDirectMem");
    if (r != 0) {
        HLE_ERR("Memory", "sceKernelMapNamedDirectMemory ECHEC size=0x" << std::hex << size
                << " req=0x" << req << " off=0x" << directMemOffset
                << " flags=0x" << flags << " align=0x" << alignment
                << " r=0x" << r << std::dec << " name=" << (name ? name : "null"));
        return r;
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelMapDirectMemory(void** outAddr, size_t size, int protection, int flags, uint64_t directMemOffset, size_t alignment) {
    int r = hle_sceKernelMapNamedDirectMemory(outAddr, size, protection, flags, directMemOffset, alignment, "DirectMem");
    if (r == 0) {
        std::cout << "[HLE - sceKernelMapDirectMemory] (" << (size / 1024) << " Ko) -> " << *outAddr << "\n";
    }
    return r;
}

// sceKernelMapDirectMemory2(addr, len, memoryType, prot, flags, directMemoryStart, alignment)
static int SYSV_ABI hle_sceKernelMapDirectMemory2(void** outAddr, size_t size, int memType, int prot, int flags, uint64_t dmemStart, size_t align) {
    if (!outAddr || size == 0 || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    auto& vm = SyscallManager::instance()->vm();
    SceKernelDirectMemoryQueryInfo qinfo{};
    if (vm.query_direct_memory(dmemStart, 0, &qinfo) != 0) {
        HLE_ERR("Memory", "sceKernelMapDirectMemory2 offset physique non alloue off=0x" << std::hex << dmemStart << std::dec);
        return SCE_ERR_EINVAL;
    }
    uintptr_t req = reinterpret_cast<uintptr_t>(*outAddr);
    bool fixed = (flags & SCE_MAP_FIXED) != 0;
    int32_t effective_type = VirtualMemoryManager::is_valid_memory_type(memType) ? memType : qinfo.memoryType;
    void* ptr = vm.allocate_aligned(req, size, align, VirtualMemoryManager::from_ps4_prot(prot),
                                    fixed, static_cast<int64_t>(dmemStart), effective_type,
                                    /*is_direct=*/true, /*is_flexible=*/false, "DirectMem2");
    if (!ptr) {
        HLE_ERR("Memory", "sceKernelMapDirectMemory2 ECHEC size=0x" << std::hex << size
                << " req=0x" << req << " off=0x" << dmemStart << " flags=0x" << flags << std::dec);
        return SCE_ERR_ENOMEM;
    }
    *outAddr = ptr;
    return 0;
}

static int SYSV_ABI hle_sceKernelMapNamedFlexibleMemory(void** outAddr, size_t size, int protection, int flags, const char* name) {
    if (!outAddr || size == 0 || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    auto& vm = SyscallManager::instance()->vm();
    uintptr_t req = reinterpret_cast<uintptr_t>(*outAddr);
    int r = vm.map_flexible_memory(outAddr, size, VirtualMemoryManager::from_ps4_prot(protection),
                                   flags, name ? name : "FlexibleMem");
    if (r != 0) {
        std::cout << "[HLE - sceKernelMapNamedFlexibleMemory] ECHEC alloc size=0x" << std::hex << size
                  << " req=0x" << req << " flags=0x" << flags
                  << " used=0x" << vm.get_flexible_memory_used()
                  << " avail=0x" << vm.get_available_flexible_memory()
                  << " r=0x" << r << std::dec
                  << " name=" << (name ? name : "null") << "\n";
        return r;
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelMapFlexibleMemory(void** outAddr, size_t size, int protection, int flags) {
    return hle_sceKernelMapNamedFlexibleMemory(outAddr, size, protection, flags, "FlexibleMem");
}

static int SYSV_ABI hle_sceKernelAvailableFlexibleMemorySize(size_t* sizeOut) {
    if (!sizeOut || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    *sizeOut = SyscallManager::instance()->vm().get_available_flexible_memory();
    return 0;
}

static int SYSV_ABI hle_sceKernelConfiguredFlexibleMemorySize(size_t* sizeOut) {
    if (!sizeOut || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    auto& vm = SyscallManager::instance()->vm();
    *sizeOut = vm.get_flexible_memory_used() + vm.get_available_flexible_memory();
    return 0;
}

static int SYSV_ABI hle_sceKernelReserveVirtualRange(void** addr, size_t len, int flags, size_t alignment) {
    if (!addr || len == 0 || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    auto& vm = SyscallManager::instance()->vm();
    uintptr_t orig_req = reinterpret_cast<uintptr_t>(*addr);
    uintptr_t req = orig_req;
    bool fixed = (flags & SCE_MAP_FIXED) != 0;
    size_t align = std::max<size_t>(alignment, VirtualMemoryManager::PAGE_SIZE);

    if (fixed && orig_req != 0 && (orig_req & (align - 1)) != 0) {
        return SCE_ERR_EINVAL;
    }

    // Vraie reservation virtuelle (MEM_RESERVE / PROT_NONE) : ne consomme ni RAM physique ni budget flexible,
    // et permet ensuite a sceKernelMapNamedFlexibleMemory / sceKernelMapDirectMemory de committer dedans.
    if (!vm.reserve_virtual_range(&req, len, align)) {
        std::cout << "[HLE - sceKernelReserveVirtualRange] ECHEC len=0x" << std::hex << len
                  << " req=0x" << orig_req << " flags=0x" << flags << " align=0x" << align << std::dec << "\n";
        return SCE_ERR_ENOMEM;
    }
    if (fixed && orig_req != 0 && req != orig_req) {
        vm.free(reinterpret_cast<void*>(req), len);
        std::cout << "[HLE - sceKernelReserveVirtualRange] ECHEC MAP_FIXED len=0x" << std::hex << len
                  << " req=0x" << orig_req << " got=0x" << req << std::dec << "\n";
        return SCE_ERR_ENOMEM;
    }

    *addr = reinterpret_cast<void*>(req);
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
    if (!addr || length == 0) return SCE_ERR_EINVAL;
    if (SyscallManager::instance()) {
        if (!SyscallManager::instance()->vm().unmap_memory(addr, length)) {
            HLE_DBG("Memory", "sceKernelMunmap addr=" << addr << " len=0x" << std::hex << length << std::dec << " non suivi par VMM");
        }
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelMprotect(const void* addr, size_t length, int prot) {
    if (!addr || length == 0) return SCE_ERR_EINVAL;
    if (SyscallManager::instance()) {
        if (!SyscallManager::instance()->vm().protect(const_cast<void*>(addr), length, VirtualMemoryManager::from_ps4_prot(prot))) {
            HLE_ERR("Memory", "sceKernelMprotect ECHEC addr=" << addr << " len=0x" << std::hex << length << " prot=0x" << prot << std::dec);
            return SCE_ERR_EACCES;
        }
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelMtypeprotect(const void* addr, size_t len, int memType, int prot) {
    (void)memType;
    return hle_sceKernelMprotect(addr, len, prot);
}

static int SYSV_ABI hle_sceKernelMlock(const void* addr, size_t length) { (void)addr; (void)length; return 0; }
static int SYSV_ABI hle_sceKernelMunlock(const void* addr, size_t len) { (void)addr; (void)len; return 0; }
static int SYSV_ABI hle_msync(void* addr, size_t length, int flags) { (void)addr; (void)length; (void)flags; return 0; }

static int SYSV_ABI hle_sceKernelSetVirtualRangeName(const void* addr, size_t len, const char* name) {
    if (!addr || len == 0 || !name) return SCE_ERR_EINVAL;
    if (SyscallManager::instance()) {
        SyscallManager::instance()->vm().set_region_name(reinterpret_cast<uintptr_t>(addr), len, name);
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelVirtualQuery(const void* addr, int flags, SceKernelVirtualQueryInfo* info, size_t infoSize) {
    if (!info || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    if (infoSize != 0 && infoSize < sizeof(SceKernelVirtualQueryInfo)) return SCE_ERR_EINVAL;
    bool ok = SyscallManager::instance()->vm().query_virtual(reinterpret_cast<uintptr_t>(addr), flags, info);
    return ok ? 0 : SCE_ERR_EACCES;
}

static int SYSV_ABI hle_sceKernelDirectMemoryQuery(uint64_t offset, int flags, SceKernelDirectMemoryQueryInfo* info, size_t infoSize) {
    if (!info || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    if (infoSize != 0 && infoSize < sizeof(SceKernelDirectMemoryQueryInfo)) return SCE_ERR_EINVAL;
    return SyscallManager::instance()->vm().query_direct_memory(offset, flags, info);
}

// int sceKernelGetDirectMemoryType(off_t start, int* memoryType, off_t* regionStart, off_t* regionEnd)
static int SYSV_ABI hle_sceKernelGetDirectMemoryType(uint64_t start, int32_t* memoryType,
                                                     int64_t* regionStart, int64_t* regionEnd) {
    if (!SyscallManager::instance()) return SCE_ERR_EINVAL;
    SceKernelDirectMemoryQueryInfo info{};
    int r = SyscallManager::instance()->vm().query_direct_memory(start, 0, &info);
    if (r != 0) return r; // EACCES : offset hors de toute allocation
    if (memoryType)  *memoryType  = info.memoryType;
    if (regionStart) *regionStart = info.start;
    if (regionEnd)   *regionEnd   = info.end;
    return 0;
}

static int SYSV_ABI hle_sceKernelAvailableDirectMemorySize(uint64_t searchStart, uint64_t searchEnd, size_t alignment, uint64_t* physOut, size_t* sizeOut) {
    if (!SyscallManager::instance()) return SCE_ERR_EINVAL;
    uint64_t best_start = 0;
    size_t avail = SyscallManager::instance()->vm().get_available_direct_memory(searchStart, searchEnd, alignment, &best_start);
    if (avail == 0) {
        if (physOut) *physOut = 0;
        if (sizeOut) *sizeOut = 0;
        return SCE_ERR_ENOMEM;
    }
    if (physOut) *physOut = best_start;
    if (sizeOut) *sizeOut = avail;
    return 0;
}

static uint64_t SYSV_ABI hle_sceKernelGetDirectMemorySize() {
    return VirtualMemoryManager::TOTAL_DIRECT_MEMORY;
}

// Projection d'un fichier : lecture positionnelle (curseur preserve) sous Windows et POSIX.
static void mmap_fill_from_file(void* dst, size_t length, int fd, int64_t offset) {
    if (!dst || length == 0 || fd < 0 || offset < 0) return;
#ifdef _WIN32
    HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    if (h == INVALID_HANDLE_VALUE || !h) return;
    LARGE_INTEGER zero{}, old{};
    if (!SetFilePointerEx(h, zero, &old, FILE_CURRENT)) return;
    LARGE_INTEGER pos{};
    pos.QuadPart = offset;
    if (SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        uint8_t* p = static_cast<uint8_t*>(dst);
        size_t done = 0;
        while (done < length) {
            DWORD got = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(length - done, 64u << 20));
            if (!ReadFile(h, p + done, chunk, &got, nullptr) || got == 0) break;
            done += got;
        }
    }
    SetFilePointerEx(h, old, nullptr, FILE_BEGIN);
#else
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < length) {
        ssize_t got = pread(fd, p + done, length - done, static_cast<off_t>(offset + static_cast<int64_t>(done)));
        if (got <= 0) break;
        done += static_cast<size_t>(got);
    }
#endif
}

static void* SYSV_ABI hle_mmap(void* addr, size_t length, int prot, int flags, int fd, int64_t offset) {
    if (length == 0 || !SyscallManager::instance()) return reinterpret_cast<void*>(-1);
    auto& vm = SyscallManager::instance()->vm();
    bool fixed = (flags & SCE_MAP_FIXED) != 0;
    bool anon  = (flags & SCE_MAP_ANON) != 0;
    bool file_backed = (!anon && fd >= 0);

    MemoryProtection target_prot = VirtualMemoryManager::from_ps4_prot(prot);
    MemoryProtection alloc_prot  = file_backed ? (target_prot | MemoryProtection::Write) : target_prot;

    void* ptr = vm.allocate_aligned(reinterpret_cast<uintptr_t>(addr), length,
                                    VirtualMemoryManager::PAGE_SIZE, alloc_prot, fixed,
                                    0, 0, false, false, file_backed ? "mmap_file" : "mmap");
    if (ptr && file_backed) {
        mmap_fill_from_file(ptr, length, fd, offset);
        if (alloc_prot != target_prot) {
            vm.protect(ptr, length, target_prot);
        }
    }
    if (!ptr) {
        std::cout << "[HLE - mmap] ECHEC len=0x" << std::hex << length
                  << " addr=" << addr << " prot=0x" << prot << " flags=0x" << flags << std::dec << "\n";
    }
    restore_current_tcb_fs();
    return ptr ? ptr : reinterpret_cast<void*>(-1);
}

static int SYSV_ABI hle_sceKernelMmap(void* addr, size_t length, int prot, int flags, int fd, int64_t offset, void** res) {
    if (!res || length == 0) return SCE_ERR_EINVAL;
    void* p = hle_mmap(addr, length, prot, flags, fd, offset);
    if (p == reinterpret_cast<void*>(-1)) return SCE_ERR_ENOMEM;
    *res = p;
    return 0;
}

static int SYSV_ABI hle_munmap(void* addr, size_t length) {
    if (!addr || length == 0) {
        restore_current_tcb_fs();
        return -1;
    }
    if (SyscallManager::instance()) {
        SyscallManager::instance()->vm().free(addr, length);
    }
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_mprotect(void* addr, size_t length, int prot) {
    if (!addr || length == 0 || !SyscallManager::instance()) return -1;
    bool ok = SyscallManager::instance()->vm().protect(addr, length, VirtualMemoryManager::from_ps4_prot(prot));
    return ok ? 0 : -1;
}

static int SYSV_ABI hle_madvise(void* addr, size_t len, int advice) { (void)addr; (void)len; (void)advice; return 0; }

// =========================================================================
// Memory Pool (Reserve / Commit / Decommit / Expand)
// =========================================================================

// sceKernelMemoryPoolExpand(searchStart, searchEnd, len, alignment, *physAddrOut)
static int SYSV_ABI hle_sceKernelMemoryPoolExpand(uint64_t searchStart, uint64_t searchEnd, size_t len, size_t alignment, uint64_t* physAddrOut) {
    if (!SyscallManager::instance()) return SCE_ERR_EINVAL;
    uint64_t phys = 0;
    int r = SyscallManager::instance()->vm().allocate_direct_memory(searchStart, searchEnd, len, alignment, 0, &phys);
    if (r == 0 && physAddrOut) *physAddrOut = phys;
    std::cout << "[HLE - sceKernelMemoryPoolExpand] len=0x" << std::hex << len << " -> phys=0x" << phys << " r=" << std::dec << r << "\n";
    return r;
}

// sceKernelMemoryPoolReserve(addrIn, len, alignment, flags, *addrOut)
static int SYSV_ABI hle_sceKernelMemoryPoolReserve(void* addrIn, size_t len, size_t alignment, int flags, void** addrOut) {
    if (!addrOut || len == 0 || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    auto& vm = SyscallManager::instance()->vm();
    uintptr_t orig_req = reinterpret_cast<uintptr_t>(addrIn);
    uintptr_t req = orig_req;
    bool fixed = (flags & SCE_MAP_FIXED) != 0;

    if (!vm.reserve_virtual_range(&req, len, alignment)) {
        HLE_ERR("Memory", "sceKernelMemoryPoolReserve ECHEC addrIn=" << addrIn << " len=0x" << std::hex << len << " align=0x" << alignment << " flags=0x" << flags << std::dec);
        return SCE_ERR_ENOMEM;
    }
    if (fixed && orig_req != 0 && req != orig_req) {
        vm.free(reinterpret_cast<void*>(req), len);
        return SCE_ERR_ENOMEM;
    }
    *addrOut = reinterpret_cast<void*>(req);
    HLE_DBG("Memory", "sceKernelMemoryPoolReserve addrIn=" << addrIn << " len=0x" << std::hex << len << " -> " << *addrOut << std::dec);
    return 0;
}

// sceKernelMemoryPoolCommit(addr, len, memType, prot, flags)
static int SYSV_ABI hle_sceKernelMemoryPoolCommit(void* addr, size_t len, int memType, int prot, int flags) {
    (void)flags;
    if (!addr || len == 0 || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    auto& vm = SyscallManager::instance()->vm();
    void* p = vm.allocate_aligned(reinterpret_cast<uintptr_t>(addr), len, VirtualMemoryManager::PAGE_SIZE,
                                  VirtualMemoryManager::from_ps4_prot(prot), /*fixed=*/true,
                                  0, memType, /*is_direct=*/false, /*is_flexible=*/false, "MemoryPool");
    if (!p) {
        HLE_ERR("Memory", "sceKernelMemoryPoolCommit ECHEC addr=" << addr << " len=0x" << std::hex << len << std::dec);
        return SCE_ERR_ENOMEM;
    }
    return 0;
}

// sceKernelMemoryPoolDecommit(addr, len, flags)
static int SYSV_ABI hle_sceKernelMemoryPoolDecommit(void* addr, size_t len, int flags) {
    (void)flags;
    if (!addr || len == 0 || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    if (!SyscallManager::instance()->vm().free(addr, len)) {
        HLE_DBG("Memory", "sceKernelMemoryPoolDecommit addr=" << addr << " len=0x" << std::hex << len << std::dec << " non suivi");
    }
    return 0;
}

struct SceKernelBatchMapEntry {
    uint64_t start;
    uint64_t offset;
    uint64_t length;
    uint8_t  protection;
    uint8_t  type;
    uint16_t reserved;
    int32_t  operation;
};
static_assert(sizeof(SceKernelBatchMapEntry) == 32, "SceKernelBatchMapEntry size");

static int SYSV_ABI hle_sceKernelBatchMap2(const SceKernelBatchMapEntry* entries, int32_t numEntries, int32_t* numProcessed, int32_t flags) {
    (void)flags;
    if (numProcessed) *numProcessed = 0;
    if (numEntries < 0 || (numEntries > 0 && !entries) || !SyscallManager::instance()) return SCE_ERR_EINVAL;
    auto& vm = SyscallManager::instance()->vm();
    int32_t done = 0;
    for (int32_t i = 0; i < numEntries; ++i) {
        const auto& e = entries[i];
        if (e.length == 0) { ++done; continue; }
        void* addr = reinterpret_cast<void*>(e.start);
        MemoryProtection prot = VirtualMemoryManager::from_ps4_prot(e.protection);
        int rc = 0;
        switch (e.operation) {
            case 0: // SCE_KERNEL_MAP_OP_MAP_DIRECT
                rc = vm.map_direct_memory(&addr, static_cast<size_t>(e.length), prot, SCE_MAP_FIXED,
                                          e.offset, VirtualMemoryManager::PAGE_SIZE, "BatchDirect");
                break;
            case 1: // SCE_KERNEL_MAP_OP_UNMAP
                vm.unmap_memory(addr, static_cast<size_t>(e.length));
                break;
            case 2: // SCE_KERNEL_MAP_OP_PROTECT
            case 4: // SCE_KERNEL_MAP_OP_TYPE_PROTECT
                if (!vm.protect(addr, static_cast<size_t>(e.length), prot)) rc = SCE_ERR_EACCES;
                break;
            case 3: // SCE_KERNEL_MAP_OP_MAP_FLEXIBLE
                rc = vm.map_flexible_memory(&addr, static_cast<size_t>(e.length), prot, SCE_MAP_FIXED, "BatchFlex");
                break;
            default:
                rc = SCE_ERR_EINVAL;
                break;
        }
        if (rc != 0) {
            if (numProcessed) *numProcessed = done;
            return rc;
        }
        ++done;
    }
    if (numProcessed) *numProcessed = done;
    return 0;
}

static int SYSV_ABI hle_sceKernelBatchMap(const SceKernelBatchMapEntry* entries, int32_t numEntries, int32_t* numProcessed) {
    return hle_sceKernelBatchMap2(entries, numEntries, numProcessed, 0);
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_kernel_memory(SyscallManager& mgr) {
    // Memoire virtuelle & Direct Memory
    REG_HLE("mmap", hle_mmap);
    REG_HLE("sceKernelMmap", hle_sceKernelMmap);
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
    REG_HLE("sceKernelMapDirectMemory2", hle_sceKernelMapDirectMemory2);
    REG_HLE("sceKernelMtypeprotect", hle_sceKernelMtypeprotect);
    REG_HLE("sceKernelMunlock", hle_sceKernelMunlock);
    REG_HLE("munlock", hle_sceKernelMunlock);
    REG_HLE("sceKernelMapNamedDirectMemory", hle_sceKernelMapNamedDirectMemory);
    REG_HLE("sceKernelMapNamedFlexibleMemory", hle_sceKernelMapNamedFlexibleMemory);
    REG_HLE("sceKernelMapFlexibleMemory", hle_sceKernelMapFlexibleMemory);
    REG_HLE("sceKernelAvailableFlexibleMemorySize", hle_sceKernelAvailableFlexibleMemorySize);
    REG_HLE("sceKernelConfiguredFlexibleMemorySize", hle_sceKernelConfiguredFlexibleMemorySize);
    REG_HLE("sceKernelReserveVirtualRange", hle_sceKernelReserveVirtualRange);
    REG_HLE("sceKernelCheckedReleaseDirectMemory", hle_sceKernelCheckedReleaseDirectMemory);
    REG_HLE("sceKernelReleaseDirectMemory", hle_sceKernelReleaseDirectMemory);
    REG_HLE("sceKernelGetDirectMemorySize", hle_sceKernelGetDirectMemorySize);
    REG_HLE("sceKernelAvailableDirectMemorySize", hle_sceKernelAvailableDirectMemorySize);
    REG_HLE("sceKernelVirtualQuery", hle_sceKernelVirtualQuery);
    REG_HLE("sceKernelDirectMemoryQuery", hle_sceKernelDirectMemoryQuery);
    REG_HLE("sceKernelGetDirectMemoryType", hle_sceKernelGetDirectMemoryType);
    REG_HLE("sceKernelSetVirtualRangeName", hle_sceKernelSetVirtualRangeName);
    REG_HLE("sceKernelMemoryPoolExpand", hle_sceKernelMemoryPoolExpand);
    REG_HLE("sceKernelMemoryPoolReserve", hle_sceKernelMemoryPoolReserve);
    REG_HLE("sceKernelMemoryPoolCommit", hle_sceKernelMemoryPoolCommit);
    REG_HLE("sceKernelMemoryPoolDecommit", hle_sceKernelMemoryPoolDecommit);
    REG_HLE("sceKernelBatchMap", hle_sceKernelBatchMap);
    REG_HLE("sceKernelBatchMap2", hle_sceKernelBatchMap2);
}

} // namespace Kernel
