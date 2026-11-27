// =========================================================================
// libkernel : memoire virtuelle, direct memory, flexible memory
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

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

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_kernel_memory(SyscallManager& mgr) {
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
    REG_HLE("sceKernelGetDirectMemoryType", hle_sceKernelGetDirectMemoryType);
    REG_HLE("sceKernelSetVirtualRangeName", hle_sceKernelSetVirtualRangeName);
}

} // namespace Kernel
