// =========================================================================
// libkernel : memoire virtuelle, direct memory, flexible memory
// =========================================================================

#include "kernel/hle/hle_internal.h"
#ifdef _WIN32
#include <io.h>
#endif

namespace Kernel {

// =========================================================================
// Virtual Memory, Direct Memory & VirtualQuery
// =========================================================================

static int SYSV_ABI hle_sceKernelAllocateDirectMemory(uint64_t searchStart, uint64_t searchEnd, size_t length, size_t alignment, int type, uint64_t* outAddr) {
    if (!outAddr || length == 0 || !SyscallManager::instance()) {
        HLE_ERR("Memory", "sceKernelAllocateDirectMemory invalide (outAddr=" << outAddr << ", len=0x" << std::hex << length << std::dec << ")");
        return -0x7FFDFFEA;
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
    // Une reservation ne consomme pas de memoire flexible sur PS4 : la compter dans le budget de
    // 512 Mo epuisait celui-ci (Unity reserve des dizaines de blocs de 16 Mo -> "cannot allocate
    // system memory!" dans Soul Hackers 2).
    void* ptr = vm.allocate_aligned(req, len, align, MemoryProtection::ReadWriteExecute,
                                    fixed, 0, 0, false, false, "ReserveVirtualRange");
    if (!ptr) {
        std::cout << "[HLE - sceKernelReserveVirtualRange] ECHEC len=0x" << std::hex << len << " req=0x" << req << " flags=0x" << flags << " align=0x" << alignment << std::dec << "\n";
        return -0x7FFDFFF4;
    }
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
    if (!addr || length == 0) return -0x7FFDFFEA;
    if (SyscallManager::instance()) {
        if (!SyscallManager::instance()->vm().free(addr, length)) {
            HLE_DBG("Memory", "sceKernelMunmap addr=" << addr << " len=0x" << std::hex << length << std::dec << " non suivi par VMM");
        }
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelMprotect(const void* addr, size_t length, int prot) {
    if (!addr || length == 0) return -0x7FFDFFEA;
    if (SyscallManager::instance()) {
        if (!SyscallManager::instance()->vm().protect(const_cast<void*>(addr), length, VirtualMemoryManager::from_ps4_prot(prot))) {
            HLE_ERR("Memory", "sceKernelMprotect ECHEC addr=" << addr << " len=0x" << std::hex << length << " prot=0x" << prot << std::dec);
            return -0x7FFDFFF3; // EACCES
        }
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
    if (!info || !SyscallManager::instance()) return -0x7FFDFFEA;
    if (infoSize != 0 && infoSize < sizeof(SceKernelVirtualQueryInfo)) return -0x7FFDFFEA;
    bool ok = SyscallManager::instance()->vm().query_virtual(reinterpret_cast<uintptr_t>(addr), flags, info);
    return ok ? 0 : -0x7FFDFFF3; // EACCES
}

static int SYSV_ABI hle_sceKernelDirectMemoryQuery(uint64_t offset, int flags, SceKernelDirectMemoryQueryInfo* info, size_t infoSize) {
    if (!info || !SyscallManager::instance()) return -0x7FFDFFEA;
    if (infoSize != 0 && infoSize < sizeof(SceKernelDirectMemoryQueryInfo)) return -0x7FFDFFEA;
    return SyscallManager::instance()->vm().query_direct_memory(offset, flags, info);
}

// int sceKernelGetDirectMemoryType(off_t start, int* memoryType, off_t* regionStart, off_t* regionEnd)
static int SYSV_ABI hle_sceKernelGetDirectMemoryType(uint64_t start, int32_t* memoryType,
                                                     int64_t* regionStart, int64_t* regionEnd) {
    if (!SyscallManager::instance()) return -0x7FFDFFEA;
    SceKernelDirectMemoryQueryInfo info{};
    int r = SyscallManager::instance()->vm().query_direct_memory(start, 0, &info);
    if (r != 0) return r; // EACCES : offset hors de toute allocation
    if (memoryType)  *memoryType  = info.memoryType;
    if (regionStart) *regionStart = info.start;
    if (regionEnd)   *regionEnd   = info.end;
    return 0;
}

static int SYSV_ABI hle_sceKernelAvailableDirectMemorySize(uint64_t searchStart, uint64_t searchEnd, size_t alignment, uint64_t* physOut, size_t* sizeOut) {
    if (!SyscallManager::instance()) return -0x7FFDFFEA;
    uint64_t best_start = 0;
    size_t avail = SyscallManager::instance()->vm().get_available_direct_memory(searchStart, searchEnd, alignment, &best_start);
    if (avail == 0) {
        if (physOut) *physOut = 0;
        if (sizeOut) *sizeOut = 0;
        return -0x7FFDFFF4; // SCE_KERNEL_ERROR_ENOMEM
    }
    if (physOut) *physOut = best_start;
    if (sizeOut) *sizeOut = avail;
    return 0;
}

static uint64_t SYSV_ABI hle_sceKernelGetDirectMemorySize() {
    return VirtualMemoryManager::TOTAL_DIRECT_MEMORY;
}

// Projection d'un fichier : copie de son contenu (lecture positionnelle, curseur preserve).
// Avant, mmap ignorait fd -> memoire vide. IL2CPP (Unity, ex : Soul Hackers 2) projette ainsi
// global-metadata.dat : metadonnees vides -> "mscorlib.dll" introuvable -> plantage.
static void mmap_fill_from_file(void* dst, size_t length, int fd, int64_t offset) {
#ifdef _WIN32
    HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    if (h == INVALID_HANDLE_VALUE || !h) return;
    LARGE_INTEGER zero{}, old{};
    if (!SetFilePointerEx(h, zero, &old, FILE_CURRENT)) return;
    LARGE_INTEGER pos{}; pos.QuadPart = offset;
    if (SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        uint8_t* p = static_cast<uint8_t*>(dst);
        size_t done = 0;
        while (done < length) {
            DWORD got = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(length - done, 64u << 20));
            if (!ReadFile(h, p + done, chunk, &got, nullptr) || got == 0) break; // fin de fichier : le reste reste a zero
            done += got;
        }
    }
    SetFilePointerEx(h, old, nullptr, FILE_BEGIN);
#else
    (void)dst; (void)length; (void)fd; (void)offset;
#endif
}

static void* SYSV_ABI hle_mmap(void* addr, size_t length, int prot, int flags, int fd, int64_t offset) {
    (void)prot;
    if (length == 0 || !SyscallManager::instance()) return reinterpret_cast<void*>(-1);
    bool fixed = (flags & 0x10) != 0; // MAP_FIXED
    void* ptr = SyscallManager::instance()->vm().allocate_aligned(
        reinterpret_cast<uintptr_t>(addr), length, VirtualMemoryManager::PAGE_SIZE,
        MemoryProtection::ReadWriteExecute, fixed, 0, 0, false, false, "mmap");
    const bool anon = (flags & 0x1000) != 0; // MAP_ANON (FreeBSD)
    if (ptr && !anon && fd >= 0) mmap_fill_from_file(ptr, length, fd, offset);
    if (!ptr) std::cout << "[HLE - mmap] ECHEC len=0x" << std::hex << length << " addr=" << addr << " flags=0x" << flags << std::dec << "\n";
    restore_current_tcb_fs();
    return ptr ? ptr : reinterpret_cast<void*>(-1);
}

static int SYSV_ABI hle_sceKernelMmap(void* addr, size_t length, int prot, int flags, int fd, int64_t offset, void** res) {
    void* p = hle_mmap(addr, length, prot, flags, fd, offset);
    if (p == reinterpret_cast<void*>(-1)) return -0x7FFDFFF4; // ENOMEM
    if (res) *res = p;
    return 0;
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

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// sceKernelMapDirectMemory2(addr, len, memoryType, prot, flags, directMemoryStart, alignment)
static int SYSV_ABI hle_sceKernelMapDirectMemory2(void** outAddr, size_t size, int memType, int prot, int flags, uint64_t dmemStart, size_t align) {
    (void)memType;
    return hle_sceKernelMapDirectMemory(outAddr, size, prot, flags, dmemStart, align);
}
// sceKernelMtypeprotect(addr, len, memoryType, prot) : seule la protection a un effet ici
static int SYSV_ABI hle_sceKernelMtypeprotect(const void* addr, size_t len, int memType, int prot) {
    (void)memType;
    return hle_sceKernelMprotect(addr, len, prot);
}
static int SYSV_ABI hle_sceKernelMunlock(const void* addr, size_t len) { (void)addr; (void)len; return 0; } // pas de swap

// sceKernelMemoryPoolExpand(searchStart, searchEnd, len, alignment, *physAddrOut)
static int SYSV_ABI hle_sceKernelMemoryPoolExpand(uint64_t searchStart, uint64_t searchEnd, size_t len, size_t alignment, uint64_t* physAddrOut) {
    if (!SyscallManager::instance()) return -0x7FFDFFEA;
    uint64_t phys = 0;
    int r = SyscallManager::instance()->vm().allocate_direct_memory(searchStart, searchEnd, len, alignment, 0, &phys);
    if (r == 0 && physAddrOut) *physAddrOut = phys;
    std::cout << "[HLE - sceKernelMemoryPoolExpand] len=0x" << std::hex << len << " -> phys=0x" << phys << " r=" << std::dec << r << "\n";
    return r;
}

// sceKernelMemoryPoolReserve(addrIn, len, alignment, flags, *addrOut)
static int SYSV_ABI hle_sceKernelMemoryPoolReserve(void* addrIn, size_t len, size_t alignment, int flags, void** addrOut) {
    if (!addrOut || len == 0 || !SyscallManager::instance()) return -0x7FFDFFEA;
    uintptr_t req = reinterpret_cast<uintptr_t>(addrIn);
    if (!SyscallManager::instance()->vm().reserve_virtual_range(&req, len, alignment)) {
        HLE_ERR("Memory", "sceKernelMemoryPoolReserve ECHEC addrIn=" << addrIn << " len=0x" << std::hex << len << " align=0x" << alignment << " flags=0x" << flags << std::dec);
        return -0x7FFDFFF4; // ENOMEM
    }
    *addrOut = reinterpret_cast<void*>(req);
    HLE_DBG("Memory", "sceKernelMemoryPoolReserve addrIn=" << addrIn << " len=0x" << std::hex << len << " -> " << *addrOut << std::dec);
    return 0;
}

// sceKernelMemoryPoolCommit(addr, len, memType, prot, flags)
static int SYSV_ABI hle_sceKernelMemoryPoolCommit(void* addr, size_t len, int memType, int prot, int flags) {
    (void)memType; (void)flags;
    if (!addr || len == 0) return -0x7FFDFFEA;
#ifdef _WIN32
    DWORD win_prot = PAGE_NOACCESS;
    if (prot & 4)      win_prot = (prot & 2) ? PAGE_EXECUTE_READWRITE : ((prot & 1) ? PAGE_EXECUTE_READ : PAGE_EXECUTE);
    else if (prot & 2) win_prot = PAGE_READWRITE;
    else if (prot & 1) win_prot = PAGE_READONLY;
    void* p = VirtualAlloc(addr, len, MEM_COMMIT, win_prot);
    if (!p) {
        HLE_ERR("Memory", "sceKernelMemoryPoolCommit ECHEC addr=" << addr << " len=0x" << std::hex << len << " err=" << std::dec << GetLastError());
        return -0x7FFDFFF4; // ENOMEM
    }
#else
    if (SyscallManager::instance()) {
        if (!SyscallManager::instance()->vm().protect(addr, len, VirtualMemoryManager::from_ps4_prot(prot))) return -0x7FFDFFF4;
    }
#endif
    return 0;
}

// sceKernelMemoryPoolDecommit(addr, len, flags)
static int SYSV_ABI hle_sceKernelMemoryPoolDecommit(void* addr, size_t len, int flags) {
    (void)flags;
    if (!addr || len == 0) return -0x7FFDFFEA;
#ifdef _WIN32
    if (!VirtualFree(addr, len, MEM_DECOMMIT)) {
        HLE_DBG("Memory", "sceKernelMemoryPoolDecommit addr=" << addr << " len=0x" << std::hex << len << " err=" << std::dec << GetLastError());
    }
#endif
    return 0;
}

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
}

} // namespace Kernel
