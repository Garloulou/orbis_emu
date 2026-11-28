#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <mutex>

struct SceKernelVirtualQueryInfo;
struct SceKernelDirectMemoryQueryInfo;

namespace Kernel {

enum class MemoryProtection : uint32_t {
    None             = 0,
    Read             = 1 << 0,
    Write            = 1 << 1,
    Execute          = 1 << 2,
    ReadWrite        = Read | Write,
    ReadExecute      = Read | Execute,
    ReadWriteExecute = Read | Write | Execute
};

inline MemoryProtection operator|(MemoryProtection a, MemoryProtection b) {
    return static_cast<MemoryProtection>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline MemoryProtection operator&(MemoryProtection a, MemoryProtection b) {
    return static_cast<MemoryProtection>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

struct VirtualRegion {
    uintptr_t   start        = 0;
    uintptr_t   end          = 0;
    uintptr_t   alloc_base   = 0;
    int64_t     offset       = 0;
    int32_t     protection   = 0;
    int32_t     memory_type  = 0;
    bool        is_direct    = false;
    bool        is_flexible  = false;
    bool        is_reserved  = false;
    bool        is_committed = true;
    char        name[64]     = {};   // FIX #6 : char fixe au lieu de std::string
};

struct DirectMemoryBlock {
    uint64_t start       = 0;
    uint64_t end         = 0;
    int32_t  memory_type = 0;
};

class VirtualMemoryManager {
public:
    static constexpr size_t PAGE_SIZE = 4096;
    static constexpr uint64_t TOTAL_DIRECT_MEMORY   = 6ULL * 1024 * 1024 * 1024; // 6 Go PS4
    static constexpr uint64_t TOTAL_FLEXIBLE_MEMORY = 512ULL * 1024 * 1024;      // 512 Mo

    VirtualMemoryManager();
    ~VirtualMemoryManager();

    VirtualMemoryManager(const VirtualMemoryManager&) = delete;
    VirtualMemoryManager& operator=(const VirtualMemoryManager&) = delete;

    void* allocate(uintptr_t preferred_addr, size_t size, MemoryProtection prot);
    void* allocate_aligned(uintptr_t preferred_addr, size_t size, size_t alignment, MemoryProtection prot,
                           bool fixed = false, int64_t direct_offset = 0, int32_t mem_type = 0,
                           bool is_direct = false, bool is_flexible = false, const char* name = "");
    bool reserve_virtual_range(uintptr_t* in_out_addr, size_t size, size_t alignment);
    bool protect(void* addr, size_t size, MemoryProtection prot);
    bool free(void* addr, size_t size);

    void set_region_name(uintptr_t addr, size_t size, const char* name);
    bool query_virtual(uintptr_t addr, int flags, SceKernelVirtualQueryInfo* out_info);

    // Inspection / Dumps / Watchpoints
    std::string dump_maps_text() const;
    bool dump_maps_to_file(const std::string& path) const;
    std::vector<VirtualRegion> snapshot_regions() const;
    bool add_watchpoint(uintptr_t addr, size_t size);
    bool is_watchpoint_addr(uintptr_t addr) const;

    // Direct memory management (PS4 Onion / Garlic)
    int allocate_direct_memory(uint64_t search_start, uint64_t search_end, size_t length, size_t alignment, int32_t type, uint64_t* out_addr);
    int release_direct_memory(uint64_t start, size_t length);
    int query_direct_memory(uint64_t offset, int flags, SceKernelDirectMemoryQueryInfo* out_info);
    size_t get_available_direct_memory(uint64_t search_start, uint64_t search_end, size_t alignment,
                                       uint64_t* out_phys_start = nullptr);

    static constexpr bool is_power_of_two(uintptr_t value) {
        return value != 0 && (value & (value - 1)) == 0;
    }
    static uintptr_t align_up(uintptr_t value, uintptr_t alignment = PAGE_SIZE);
    static uintptr_t align_down(uintptr_t value, uintptr_t alignment = PAGE_SIZE);
    static inline uintptr_t align_up_page(uintptr_t value) {
        return (value + PAGE_SIZE - 1) & ~(static_cast<uintptr_t>(PAGE_SIZE) - 1);
    }
    static inline uintptr_t align_down_page(uintptr_t value) {
        return value & ~(static_cast<uintptr_t>(PAGE_SIZE) - 1);
    }
    static int32_t to_ps4_prot(MemoryProtection prot);
    static MemoryProtection from_ps4_prot(int32_t ps4_prot);

private:
    void rebuild_index_if_needed() const;

    mutable std::mutex m_mutex;
    std::vector<VirtualRegion> m_regions;
    std::vector<DirectMemoryBlock> m_direct_blocks;
    uintptr_t m_next_aligned_probe = 0x0000001000000000ULL;
    size_t m_flexible_used = 0;

    // FIX #1 : index trié + map O(1) par adresse de début
    mutable std::vector<size_t> m_region_index_by_start;
    mutable std::unordered_map<uintptr_t, size_t> m_region_by_start;
    mutable bool m_index_dirty = true;

    // FIX #3 : set O(1) des alloc_base réservés
    std::unordered_set<uintptr_t> m_reserved_alloc_bases;
    std::vector<std::pair<uintptr_t, uintptr_t>> m_watchpoints;
};

} // namespace Kernel
