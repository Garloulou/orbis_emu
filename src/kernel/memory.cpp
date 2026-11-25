#include "kernel/memory.h"
#include "loader/elf.h"
#include <iostream>
#include <algorithm>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace Kernel {

VirtualMemoryManager::VirtualMemoryManager() = default;
VirtualMemoryManager::~VirtualMemoryManager() = default;

uintptr_t VirtualMemoryManager::align_up(uintptr_t value, uintptr_t alignment) {
    if (alignment <= 1) return value;
    return (value + alignment - 1) & ~(alignment - 1);
}

uintptr_t VirtualMemoryManager::align_down(uintptr_t value, uintptr_t alignment) {
    if (alignment <= 1) return value;
    return value & ~(alignment - 1);
}

int32_t VirtualMemoryManager::to_ps4_prot(MemoryProtection prot) {
    int32_t p = 0;
    uint32_t v = static_cast<uint32_t>(prot);
    if (v & static_cast<uint32_t>(MemoryProtection::Read))    p |= 0x01;
    if (v & static_cast<uint32_t>(MemoryProtection::Write))   p |= 0x02;
    if (v & static_cast<uint32_t>(MemoryProtection::Execute)) p |= 0x04;
    return p;
}

MemoryProtection VirtualMemoryManager::from_ps4_prot(int32_t ps4_prot) {
    MemoryProtection p = MemoryProtection::None;
    if (ps4_prot & 0x01) p = p | MemoryProtection::Read;
    if (ps4_prot & 0x02) p = p | MemoryProtection::Write;
    if (ps4_prot & 0x04) p = p | MemoryProtection::Execute;
    if (ps4_prot & 0x10) p = p | MemoryProtection::Read;                  // GPU Read -> Read
    if (ps4_prot & 0x20) p = p | MemoryProtection::ReadWrite;             // GPU Write -> ReadWrite
    if (p == MemoryProtection::None && ps4_prot != 0) p = MemoryProtection::ReadWrite;
    return p;
}

#ifdef _WIN32
static DWORD translate_protection_win32(MemoryProtection prot) {
    bool r = (static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Read)) != 0;
    bool w = (static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Write)) != 0;
    bool x = (static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Execute)) != 0;

    if (x) {
        if (w) return PAGE_EXECUTE_READWRITE;
        if (r) return PAGE_EXECUTE_READ;
        return PAGE_EXECUTE;
    } else {
        if (w) return PAGE_READWRITE;
        if (r) return PAGE_READONLY;
        return PAGE_NOACCESS;
    }
}
#else
static int translate_protection_posix(MemoryProtection prot) {
    int p = PROT_NONE;
    if ((static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Read)) != 0) p |= PROT_READ;
    if ((static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Write)) != 0) p |= PROT_WRITE;
    if ((static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Execute)) != 0) p |= PROT_EXEC;
    return p;
}
#endif

void* VirtualMemoryManager::allocate(uintptr_t preferred_addr, size_t size, MemoryProtection prot) {
    return allocate_aligned(preferred_addr, size, PAGE_SIZE, prot, false, 0, 0, false, false, "");
}

void* VirtualMemoryManager::allocate_aligned(uintptr_t preferred_addr, size_t size, size_t alignment,
                                             MemoryProtection prot, bool fixed, int64_t direct_offset,
                                             int32_t mem_type, bool is_direct, bool is_flexible, const char* name) {
    if (size == 0) return nullptr;

    size_t align = (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment;
    size_t aligned_size = align_up(size, PAGE_SIZE);

    std::lock_guard<std::mutex> lock(m_mutex);

    void* ptr = nullptr;
    uintptr_t alloc_base = 0;

#ifdef _WIN32
    DWORD win_prot = translate_protection_win32(prot);

    if (preferred_addr != 0) {
        // Check if inside an existing reserved range
        for (const auto& reg : m_regions) {
            if (reg.is_reserved && preferred_addr >= reg.start && (preferred_addr + aligned_size) <= reg.end) {
                ptr = VirtualAlloc(reinterpret_cast<LPVOID>(preferred_addr), aligned_size, MEM_COMMIT, win_prot);
                if (ptr) {
                    alloc_base = reg.alloc_base;
                    break;
                }
            }
        }
        if (!ptr) {
            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(preferred_addr), aligned_size, MEM_RESERVE | MEM_COMMIT, win_prot);
            if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
        }
        if (!ptr && fixed) {
            // Re-protect existing region if already committed there
            MEMORY_BASIC_INFORMATION mbi = {};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(preferred_addr), &mbi, sizeof(mbi)) &&
                mbi.State == MEM_COMMIT && mbi.RegionSize >= aligned_size) {
                DWORD oldp = 0;
                VirtualProtect(reinterpret_cast<LPVOID>(preferred_addr), aligned_size, win_prot, &oldp);
                ptr = reinterpret_cast<void*>(preferred_addr);
                alloc_base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
            } else {
                return nullptr;
            }
        }
    }

    if (!ptr && align > 65536) {
        // Probe aligned addresses for large alignments (e.g. 2MB GPU pages)
        for (int tries = 0; tries < 256 && !ptr; ++tries) {
            uintptr_t candidate = align_up(m_next_aligned_probe, align);
            m_next_aligned_probe = candidate + align_up(aligned_size, align);
            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(candidate), aligned_size, MEM_RESERVE | MEM_COMMIT, win_prot);
            if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
        }
    }

    if (!ptr) {
        if (align > 65536) {
            // Over-allocate and align pointer inside
            void* raw = VirtualAlloc(nullptr, aligned_size + align, MEM_RESERVE | MEM_COMMIT, win_prot);
            if (raw) {
                alloc_base = reinterpret_cast<uintptr_t>(raw);
                ptr = reinterpret_cast<void*>(align_up(alloc_base, align));
            }
        } else {
            ptr = VirtualAlloc(nullptr, aligned_size, MEM_RESERVE | MEM_COMMIT, win_prot);
            if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
        }
    }
#else
    int posix_prot = translate_protection_posix(prot);
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (fixed && preferred_addr != 0) flags |= MAP_FIXED;
    void* target = preferred_addr ? reinterpret_cast<void*>(preferred_addr) : nullptr;
    if (align > PAGE_SIZE && preferred_addr == 0) {
        void* raw = mmap(nullptr, aligned_size + align, posix_prot, flags, -1, 0);
        if (raw != MAP_FAILED) {
            alloc_base = reinterpret_cast<uintptr_t>(raw);
            ptr = reinterpret_cast<void*>(align_up(alloc_base, align));
        }
    } else {
        void* p = mmap(target, aligned_size, posix_prot, flags, -1, 0);
        if (p != MAP_FAILED) {
            ptr = p;
            alloc_base = reinterpret_cast<uintptr_t>(ptr);
        }
    }
#endif

    if (!ptr) return nullptr;

    VirtualRegion reg;
    reg.start        = reinterpret_cast<uintptr_t>(ptr);
    reg.end          = reg.start + aligned_size;
    reg.alloc_base   = alloc_base;
    reg.offset       = direct_offset;
    reg.protection   = to_ps4_prot(prot);
    reg.memory_type  = mem_type;
    reg.is_direct    = is_direct;
    reg.is_flexible  = is_flexible;
    reg.is_reserved  = false;
    reg.is_committed = true;
    reg.name         = name ? name : "";
    m_regions.push_back(std::move(reg));

    if (is_flexible) {
        m_flexible_used += aligned_size;
    }

    return ptr;
}

bool VirtualMemoryManager::reserve_virtual_range(uintptr_t* in_out_addr, size_t size, size_t alignment) {
    if (!in_out_addr || size == 0) return false;
    size_t align = (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment;
    size_t aligned_size = align_up(size, PAGE_SIZE);

    std::lock_guard<std::mutex> lock(m_mutex);
    uintptr_t preferred = *in_out_addr;
    void* ptr = nullptr;
    uintptr_t alloc_base = 0;

#ifdef _WIN32
    if (preferred != 0) {
        ptr = VirtualAlloc(reinterpret_cast<LPVOID>(preferred), aligned_size, MEM_RESERVE, PAGE_NOACCESS);
    }
    if (!ptr && align > 65536) {
        for (int tries = 0; tries < 256 && !ptr; ++tries) {
            uintptr_t candidate = align_up(m_next_aligned_probe, align);
            m_next_aligned_probe = candidate + align_up(aligned_size, align);
            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(candidate), aligned_size, MEM_RESERVE, PAGE_NOACCESS);
        }
    }
    if (!ptr) {
        ptr = VirtualAlloc(nullptr, aligned_size + align, MEM_RESERVE, PAGE_NOACCESS);
        if (ptr) {
            alloc_base = reinterpret_cast<uintptr_t>(ptr);
            ptr = reinterpret_cast<void*>(align_up(alloc_base, align));
        }
    } else {
        alloc_base = reinterpret_cast<uintptr_t>(ptr);
    }
#else
    ptr = mmap(preferred ? reinterpret_cast<void*>(preferred) : nullptr, aligned_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED) ptr = nullptr;
    alloc_base = reinterpret_cast<uintptr_t>(ptr);
#endif

    if (!ptr) return false;

    VirtualRegion reg;
    reg.start        = reinterpret_cast<uintptr_t>(ptr);
    reg.end          = reg.start + aligned_size;
    reg.alloc_base   = alloc_base;
    reg.protection   = 0;
    reg.is_reserved  = true;
    reg.is_committed = false;
    reg.name         = "reserved";
    m_regions.push_back(std::move(reg));

    *in_out_addr = reinterpret_cast<uintptr_t>(ptr);
    return true;
}

bool VirtualMemoryManager::protect(void* addr, size_t size, MemoryProtection prot) {
    if (!addr || size == 0) return false;

    uintptr_t raw_addr = reinterpret_cast<uintptr_t>(addr);
    uintptr_t aligned_addr = align_down(raw_addr, PAGE_SIZE);
    size_t aligned_size = align_up(raw_addr + size - aligned_addr, PAGE_SIZE);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& reg : m_regions) {
            if (!reg.is_reserved && aligned_addr >= reg.start && aligned_addr < reg.end) {
                reg.protection = to_ps4_prot(prot);
            }
        }
    }

#ifdef _WIN32
    DWORD old_prot = 0;
    DWORD win_prot = translate_protection_win32(prot);
    BOOL result = VirtualProtect(reinterpret_cast<LPVOID>(aligned_addr), aligned_size, win_prot, &old_prot);
    return result != 0;
#else
    int posix_prot = translate_protection_posix(prot);
    int result = mprotect(reinterpret_cast<void*>(aligned_addr), aligned_size, posix_prot);
    return result == 0;
#endif
}

bool VirtualMemoryManager::free(void* addr, size_t size) {
    if (!addr) return false;

    uintptr_t raw = reinterpret_cast<uintptr_t>(addr);
    uintptr_t base_to_free = raw;
    bool skip_os_free = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto it = m_regions.begin(); it != m_regions.end(); ++it) {
            if (it->start == raw && !it->is_reserved) {
                base_to_free = it->alloc_base ? it->alloc_base : raw;
                if (it->is_flexible) {
                    size_t sz = it->end - it->start;
                    m_flexible_used = (m_flexible_used > sz) ? (m_flexible_used - sz) : 0;
                }
                // Check if this sub-allocation shares alloc_base with a reserved container
                bool has_reserved_parent = false;
                for (const auto& other : m_regions) {
                    if (other.is_reserved && other.alloc_base == base_to_free) {
                        has_reserved_parent = true;
                        break;
                    }
                }
                if (has_reserved_parent) {
                    skip_os_free = true;
                }
                m_regions.erase(it);
                break;
            }
        }
    }

#ifdef _WIN32
    if (skip_os_free) {
        size_t sz = align_up(size ? size : PAGE_SIZE, PAGE_SIZE);
        VirtualFree(reinterpret_cast<LPVOID>(raw), sz, MEM_DECOMMIT);
        return true;
    }
    BOOL result = VirtualFree(reinterpret_cast<LPVOID>(base_to_free), 0, MEM_RELEASE);
    return result != 0;
#else
    (void)skip_os_free;
    size_t aligned_size = align_up(size, PAGE_SIZE);
    int result = munmap(reinterpret_cast<void*>(base_to_free), aligned_size);
    return result == 0;
#endif
}

void VirtualMemoryManager::set_region_name(uintptr_t addr, size_t size, const char* name) {
    if (!name) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& reg : m_regions) {
        if (!reg.is_reserved && addr < reg.end && (addr + size) > reg.start) {
            reg.name = name;
        }
    }
}

bool VirtualMemoryManager::query_virtual(uintptr_t addr, int flags, SceKernelVirtualQueryInfo* out_info) {
    if (!out_info) return false;
    std::memset(out_info, 0, sizeof(SceKernelVirtualQueryInfo));

    std::lock_guard<std::mutex> lock(m_mutex);
    const VirtualRegion* found = nullptr;

    // flags & 1 == find next region >= addr
    if (flags & 1) {
        uintptr_t best_start = UINTPTR_MAX;
        for (const auto& reg : m_regions) {
            if (addr < reg.end && reg.start < best_start) {
                best_start = reg.start;
                found = &reg;
            }
        }
    } else {
        for (const auto& reg : m_regions) {
            if (addr >= reg.start && addr < reg.end) {
                found = &reg;
                break;
            }
        }
    }

#ifdef _WIN32
    if (!found) {
        // Fallback to OS VirtualQuery for CRT/stack/untracked regions
        MEMORY_BASIC_INFORMATION mbi = {};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
            out_info->start = reinterpret_cast<uint64_t>(mbi.BaseAddress);
            out_info->end   = out_info->start + mbi.RegionSize;
            out_info->protection = 0x03; // RW
            out_info->bitfields  = (1u << 4); // isCommitted
            return true;
        }
        return false;
    }
#else
    if (!found) return false;
#endif

    out_info->start      = found->start;
    out_info->end        = found->end;
    out_info->offset     = found->offset;
    out_info->protection = found->protection;
    out_info->memoryType = found->memory_type;
    uint32_t bf = 0;
    if (found->is_flexible)  bf |= (1u << 0);
    if (found->is_direct)    bf |= (1u << 1);
    if (found->is_committed) bf |= (1u << 4);
    out_info->bitfields = bf;
    if (!found->name.empty()) {
        std::strncpy(out_info->name, found->name.c_str(), sizeof(out_info->name) - 1);
    }
    return true;
}

int VirtualMemoryManager::allocate_direct_memory(uint64_t search_start, uint64_t search_end,
                                                 size_t length, size_t alignment, int32_t type, uint64_t* out_addr) {
    if (length == 0 || !out_addr) return -0x7FFDFFEA; // SCE_KERNEL_ERROR_EINVAL

    size_t align = (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment;
    size_t len_aligned = align_up(length, PAGE_SIZE);
    uint64_t start = align_up(search_start, align);
    uint64_t end = (search_end == 0 || search_end > TOTAL_DIRECT_MEMORY) ? TOTAL_DIRECT_MEMORY : search_end;

    std::lock_guard<std::mutex> lock(m_mutex);
    std::sort(m_direct_blocks.begin(), m_direct_blocks.end(),
              [](const DirectMemoryBlock& a, const DirectMemoryBlock& b) { return a.start < b.start; });

    uint64_t candidate = start;
    for (const auto& blk : m_direct_blocks) {
        if (candidate + len_aligned <= blk.start) {
            break;
        }
        if (candidate < blk.end) {
            candidate = align_up(blk.end, align);
        }
    }

    if (candidate + len_aligned > end) {
        return -0x7FFDFFF4; // SCE_KERNEL_ERROR_ENOMEM
    }

    m_direct_blocks.push_back({candidate, candidate + len_aligned, type});
    *out_addr = candidate;
    return 0;
}

int VirtualMemoryManager::release_direct_memory(uint64_t start, size_t length) {
    std::lock_guard<std::mutex> lock(m_mutex);
    uint64_t end = start + align_up(length, PAGE_SIZE);
    m_direct_blocks.erase(
        std::remove_if(m_direct_blocks.begin(), m_direct_blocks.end(),
                       [start, end](const DirectMemoryBlock& b) {
                           return b.start >= start && b.end <= end;
                       }),
        m_direct_blocks.end());
    return 0;
}

int VirtualMemoryManager::query_direct_memory(uint64_t offset, int flags, SceKernelDirectMemoryQueryInfo* out_info) {
    if (!out_info) return -0x7FFDFFEA;
    std::memset(out_info, 0, sizeof(SceKernelDirectMemoryQueryInfo));

    std::lock_guard<std::mutex> lock(m_mutex);
    std::sort(m_direct_blocks.begin(), m_direct_blocks.end(),
              [](const DirectMemoryBlock& a, const DirectMemoryBlock& b) { return a.start < b.start; });

    for (const auto& blk : m_direct_blocks) {
        if ((flags & 1) ? (offset < blk.end) : (offset >= blk.start && offset < blk.end)) {
            out_info->start      = static_cast<int64_t>(blk.start);
            out_info->end        = static_cast<int64_t>(blk.end);
            out_info->memoryType = blk.memory_type;
            return 0;
        }
    }
    return -0x7FFDFFF3; // SCE_KERNEL_ERROR_EACCES
}

size_t VirtualMemoryManager::get_available_direct_memory(uint64_t search_start, uint64_t search_end, size_t alignment) {
    std::lock_guard<std::mutex> lock(m_mutex);
    uint64_t start = align_up(search_start, (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment);
    uint64_t end = (search_end == 0 || search_end > TOTAL_DIRECT_MEMORY) ? TOTAL_DIRECT_MEMORY : search_end;
    if (end <= start) return 0;

    uint64_t used = 0;
    for (const auto& blk : m_direct_blocks) {
        uint64_t s = std::max(blk.start, start);
        uint64_t e = std::min(blk.end, end);
        if (e > s) used += (e - s);
    }
    uint64_t span = end - start;
    return (span > used) ? static_cast<size_t>(span - used) : 0;
}

} // namespace Kernel
