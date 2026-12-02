#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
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

enum class OrbisMemoryType : int32_t {
    WbOnion  = 0,  // SCE_KERNEL_WB_ONION
    WcGarlic = 3,  // SCE_KERNEL_WC_GARLIC
    WbGarlic = 10  // SCE_KERNEL_WB_GARLIC
};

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
    char        name[64]     = {};
};

struct DirectMemoryBlock {
    uint64_t start       = 0;
    uint64_t end         = 0;
    int32_t  memory_type = 0;
};

class VirtualMemoryManager {
public:
    static constexpr size_t    PAGE_SIZE             = 4096;
    static constexpr size_t    PS4_PAGE_SIZE         = 16384;
    static constexpr uint64_t  TOTAL_DIRECT_MEMORY   = 6ULL * 1024 * 1024 * 1024; // 6 Go (limite Windows commit)
    static constexpr uint64_t  TOTAL_FLEXIBLE_MEMORY = 4ULL * 1024 * 1024 * 1024; // 4 Go (extensible)
    static constexpr uintptr_t PS4_USER_ADDR_MIN     = 0x0000000000400000ULL;
    static constexpr uintptr_t PS4_USER_ADDR_MAX     = 0x00007FFFFFFFFFFFULL;
    static constexpr uintptr_t PROBE_RANGE_START     = 0x0000008000000000ULL;
    static constexpr uintptr_t PROBE_RANGE_END       = 0x000000F000000000ULL;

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
    bool unmap_memory(void* addr, size_t size);

    // Liaison Direct / Flexible Memory -> espace virtuel guest
    int map_direct_memory(void** in_out_addr, size_t len, MemoryProtection prot, int32_t flags,
                          uint64_t direct_offset, size_t alignment = PAGE_SIZE, const char* name = "");
    int map_flexible_memory(void** in_out_addr, size_t len, MemoryProtection prot, int32_t flags,
                            const char* name = "");

    void set_region_name(uintptr_t addr, size_t size, const char* name);
    bool query_virtual(uintptr_t addr, int flags, SceKernelVirtualQueryInfo* out_info);

    // Flexible memory accounting
    size_t get_flexible_memory_used() const;
    size_t get_available_flexible_memory() const;
    void set_flexible_memory_limit(size_t limit);

    // Inspection / Dumps / Watchpoints
    std::string dump_maps_text() const;
    bool dump_maps_to_file(const std::string& path) const;
    std::vector<VirtualRegion> snapshot_regions() const;
    bool add_watchpoint(uintptr_t addr, size_t size);
    bool remove_watchpoint(uintptr_t addr, size_t size);
    bool rearm_watchpoint(uintptr_t addr);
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
        if (value > UINTPTR_MAX - (PAGE_SIZE - 1)) return 0;
        return (value + PAGE_SIZE - 1) & ~(static_cast<uintptr_t>(PAGE_SIZE) - 1);
    }
    static inline uintptr_t align_down_page(uintptr_t value) {
        return value & ~(static_cast<uintptr_t>(PAGE_SIZE) - 1);
    }
    static int32_t to_ps4_prot(MemoryProtection prot);
    static MemoryProtection from_ps4_prot(int32_t ps4_prot);
    static bool is_valid_memory_type(int32_t type);
    static const char* memory_type_name(int32_t type);

private:
    void* allocate_aligned_locked(uintptr_t preferred_addr, size_t size, size_t alignment,
                                  MemoryProtection prot, bool fixed, int64_t direct_offset,
                                  int32_t mem_type, bool is_direct, bool is_flexible, const char* name);
    bool free_locked(uintptr_t raw, size_t size);

    void split_regions_at_locked(uintptr_t addr);
    void coalesce_regions_locked();
    void insert_region_locked(VirtualRegion region);
    bool is_range_owned_by_guest_locked(uintptr_t start, uintptr_t end) const;
    bool find_covering_reserved_locked(uintptr_t start, uintptr_t end, uintptr_t* out_alloc_base) const;
    uintptr_t next_untracked_probe_locked(uintptr_t start_hint, size_t size, size_t align, bool* wrapped) const;
    size_t recalculate_flexible_used_locked() const;
    void apply_watchpoints_in_range_locked(uintptr_t start, uintptr_t end);
    void restore_os_protection_in_range_locked(uintptr_t start, uintptr_t end);

    mutable std::mutex m_mutex;
    std::vector<VirtualRegion> m_regions;           // Toujours trié par start et strictement disjoint
    std::vector<DirectMemoryBlock> m_direct_blocks; // Toujours trié par start et strictement disjoint
    uintptr_t m_next_aligned_probe = PROBE_RANGE_START;
    size_t m_flexible_used         = 0;
    size_t m_flexible_limit        = TOTAL_FLEXIBLE_MEMORY;

    std::unordered_set<uintptr_t> m_reserved_alloc_bases;
    std::vector<std::pair<uintptr_t, uintptr_t>> m_watchpoints;
};

} // namespace Kernel
