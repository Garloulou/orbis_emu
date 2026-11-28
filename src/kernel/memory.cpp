#include "kernel/memory.h"
#include "common/log.h"
#include "common/names.h"
#include "loader/elf.h"
#include <algorithm>
#include <cstdio>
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
    if (value > UINTPTR_MAX - (alignment - 1)) return 0;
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
    if (ps4_prot & 0x10) p = p | MemoryProtection::Read;
    if (ps4_prot & 0x20) p = p | MemoryProtection::ReadWrite;
    if (p == MemoryProtection::None && ps4_prot != 0) p = MemoryProtection::ReadWrite;
    return p;
}

// FIX #1 : reconstruction de l'index trié (appelée seulement si dirty)
void VirtualMemoryManager::rebuild_index_if_needed() const {
    if (!m_index_dirty) return;
    m_region_index_by_start.clear();
    m_region_index_by_start.reserve(m_regions.size());
    for (size_t i = 0; i < m_regions.size(); ++i) {
        m_region_index_by_start.push_back(i);
    }
    std::sort(m_region_index_by_start.begin(), m_region_index_by_start.end(),
              [this](size_t a, size_t b) { return m_regions[a].start < m_regions[b].start; });
    m_region_by_start.clear();
    m_region_by_start.reserve(m_regions.size());
    for (size_t i = 0; i < m_regions.size(); ++i) {
        m_region_by_start[m_regions[i].start] = i;
    }
    m_index_dirty = false;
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

static int32_t win32_to_ps4_prot(DWORD protect) {
    switch (protect & 0xFF) {
        case PAGE_READONLY:          return 0x01;
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:         return 0x03;
        case PAGE_EXECUTE:           return 0x04;
        case PAGE_EXECUTE_READ:      return 0x05;
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY: return 0x07;
        default:                     return 0x00;
    }
}
#else
static int translate_protection_posix(MemoryProtection prot) {
    int p = PROT_NONE;
    if ((static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Read)) != 0)    p |= PROT_READ;
    if ((static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Write)) != 0)   p |= PROT_WRITE;
    if ((static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Execute)) != 0) p |= PROT_EXEC;
    return p;
}

static void* mmap_aligned_posix(size_t aligned_size, size_t align, int prot, int flags) {
    if (aligned_size > SIZE_MAX - align) return nullptr;
    void* raw = mmap(nullptr, aligned_size + align, prot, flags, -1, 0);
    if (raw == MAP_FAILED) return nullptr;

    uintptr_t raw_addr = reinterpret_cast<uintptr_t>(raw);
    uintptr_t aligned_addr = VirtualMemoryManager::align_up(raw_addr, align);
    if (aligned_addr == 0) {
        munmap(raw, aligned_size + align);
        return nullptr;
    }

    size_t prefix = aligned_addr - raw_addr;
    size_t suffix = (aligned_size + align) - prefix - aligned_size;
    if (prefix > 0) munmap(raw, prefix);
    if (suffix > 0) munmap(reinterpret_cast<void*>(aligned_addr + aligned_size), suffix);

    return reinterpret_cast<void*>(aligned_addr);
}
#endif

void* VirtualMemoryManager::allocate(uintptr_t preferred_addr, size_t size, MemoryProtection prot) {
    return allocate_aligned(preferred_addr, size, PAGE_SIZE, prot, false, 0, 0, false, false, "");
}

void* VirtualMemoryManager::allocate_aligned(uintptr_t preferred_addr, size_t size, size_t alignment,
                                             MemoryProtection prot, bool fixed, int64_t direct_offset,
                                             int32_t mem_type, bool is_direct, bool is_flexible, const char* name) {
    if (size == 0) return nullptr;
    if (alignment != 0 && !is_power_of_two(alignment)) return nullptr;

    size_t align = (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment;
    size_t aligned_size = align_up_page(size);
    if (aligned_size == 0) return nullptr;

    if (preferred_addr != 0) {
        if (aligned_size > UINTPTR_MAX - preferred_addr) return nullptr;
        if (fixed && (preferred_addr & (align - 1)) != 0) return nullptr;
    }

    std::lock_guard<std::mutex> lock(m_mutex);

    if (is_flexible) {
        if (aligned_size > TOTAL_FLEXIBLE_MEMORY || m_flexible_used > TOTAL_FLEXIBLE_MEMORY - aligned_size) {
            return nullptr;
        }
    }

    void* ptr = nullptr;
    uintptr_t alloc_base = 0;
    bool used_reserved = false;

#ifdef _WIN32
    DWORD win_prot = translate_protection_win32(prot);

    if (preferred_addr != 0 && (preferred_addr & (align - 1)) == 0) {
        for (const auto& entry : m_regions) {
            if (entry.is_reserved && preferred_addr >= entry.start &&
                aligned_size <= (entry.end - preferred_addr)) {
                ptr = VirtualAlloc(reinterpret_cast<LPVOID>(preferred_addr), aligned_size, MEM_COMMIT, win_prot);
                if (ptr) {
                    alloc_base = entry.alloc_base;
                    used_reserved = true;
                    break;
                }
            }
        }
        if (!ptr) {
            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(preferred_addr), aligned_size, MEM_RESERVE | MEM_COMMIT, win_prot);
            if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
        }
        if (!ptr && fixed) {
            // MAP_FIXED sur une zone deja commitee : on ne la reprend que si elle appartient
            // a l'invite (region suivie par le VMM). Sinon c'est de la memoire de l'emulateur
            // (tas, DLL, piles...) : la re-proteger/ecraser corromprait l'hote.
            bool owned_by_guest = false;
            for (const auto& entry : m_regions) {
                if (preferred_addr >= entry.start && preferred_addr + aligned_size <= entry.end) {
                    owned_by_guest = true;
                    break;
                }
            }
            MEMORY_BASIC_INFORMATION mbi = {};
            if (owned_by_guest &&
                VirtualQuery(reinterpret_cast<LPCVOID>(preferred_addr), &mbi, sizeof(mbi)) &&
                mbi.State == MEM_COMMIT && mbi.RegionSize >= aligned_size) {
                DWORD oldp = 0;
                if (VirtualProtect(reinterpret_cast<LPVOID>(preferred_addr), aligned_size, win_prot, &oldp)) {
                    ptr = reinterpret_cast<void*>(preferred_addr);
                    alloc_base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
                }
            }
            if (!ptr) return nullptr;
        }
    } else if (preferred_addr != 0 && fixed) {
        return nullptr;
    }

    if (!ptr && (align > 65536u || (is_direct && !fixed))) {
        size_t probe_align = (align > 65536u) ? align : 65536u;
        for (int tries = 0; tries < 256 && !ptr; ++tries) {
            uintptr_t candidate = align_up(m_next_aligned_probe, probe_align);
            if (candidate == 0 || candidate >= 0xF000000000ULL) break;
            m_next_aligned_probe = candidate + align_up(aligned_size, probe_align);
            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(candidate), aligned_size, MEM_RESERVE | MEM_COMMIT, win_prot);
            if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
        }
    }

    if (!ptr && !fixed) {
        if (align > 65536u) {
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

    if (preferred_addr != 0) {
        bool inside_reserved = false;
        for (const auto& entry : m_regions) {
            if (entry.is_reserved && preferred_addr >= entry.start &&
                aligned_size <= (entry.end - preferred_addr)) {
                inside_reserved = true;
                used_reserved = true;
                break;
            }
        }

        int target_flags = flags;
        if (fixed || inside_reserved) target_flags |= MAP_FIXED;

        void* p = mmap(reinterpret_cast<void*>(preferred_addr), aligned_size, posix_prot, target_flags, -1, 0);
        if (p != MAP_FAILED) {
            uintptr_t mapped = reinterpret_cast<uintptr_t>(p);
            if ((mapped & (align - 1)) == 0) {
                ptr = p;
                alloc_base = mapped;
            } else {
                munmap(p, aligned_size);
            }
        }
        if (!ptr && fixed) return nullptr;
    }

    if (!ptr && !fixed) {
        if (align > PAGE_SIZE) {
            ptr = mmap_aligned_posix(aligned_size, align, posix_prot, flags);
            if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
        } else {
            void* p = mmap(nullptr, aligned_size, posix_prot, flags, -1, 0);
            if (p != MAP_FAILED) {
                ptr = p;
                alloc_base = reinterpret_cast<uintptr_t>(ptr);
            }
        }
    }
#endif

    if (!ptr) return nullptr;

    VirtualRegion entry;
    entry.start        = reinterpret_cast<uintptr_t>(ptr);
    entry.end          = entry.start + aligned_size;
    entry.alloc_base   = alloc_base;
    entry.offset       = direct_offset;
    entry.protection   = to_ps4_prot(prot);
    entry.memory_type  = mem_type;
    entry.is_direct    = is_direct;
    entry.is_flexible  = is_flexible;
    entry.is_reserved  = false;
    entry.is_committed = true;
    if (name) {
        std::strncpy(entry.name, name, sizeof(entry.name) - 1);
        entry.name[sizeof(entry.name) - 1] = '\0';
    }
    if (used_reserved && alloc_base != 0) {
        m_reserved_alloc_bases.insert(alloc_base);
    }
    m_regions.push_back(std::move(entry));
    m_index_dirty = true;

    if (is_flexible) {
        m_flexible_used += aligned_size;
    }

    LOG_DEBUG(MEMORY, "alloc_aligned ptr=0x%llX size=0x%llX align=0x%llX prot=%s type=%d direct=%d flex=%d name=\"%s\"",
              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ptr)),
              static_cast<unsigned long long>(aligned_size),
              static_cast<unsigned long long>(align),
              OrbisNames::decode_prot_flags(static_cast<uint32_t>(to_ps4_prot(prot))).c_str(),
              mem_type, is_direct ? 1 : 0, is_flexible ? 1 : 0,
              (name && *name) ? name : "");

    return ptr;
}

bool VirtualMemoryManager::reserve_virtual_range(uintptr_t* in_out_addr, size_t size, size_t alignment) {
    if (!in_out_addr || size == 0) return false;
    if (alignment != 0 && !is_power_of_two(alignment)) return false;

    size_t align = (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment;
    size_t aligned_size = align_up_page(size);
    if (aligned_size == 0) return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    uintptr_t preferred = *in_out_addr;
    void* ptr = nullptr;
    uintptr_t alloc_base = 0;

#ifdef _WIN32
    if (preferred != 0 && (preferred & (align - 1)) == 0) {
        ptr = VirtualAlloc(reinterpret_cast<LPVOID>(preferred), aligned_size, MEM_RESERVE, PAGE_NOACCESS);
        if (ptr) {
            uintptr_t mapped = reinterpret_cast<uintptr_t>(ptr);
            if ((mapped & (align - 1)) != 0) {
                VirtualFree(ptr, 0, MEM_RELEASE);
                ptr = nullptr;
            } else {
                alloc_base = mapped;
            }
        }
    }
    if (!ptr && align > 65536u) {
        for (int tries = 0; tries < 256 && !ptr; ++tries) {
            uintptr_t candidate = align_up(m_next_aligned_probe, align);
            if (candidate == 0) break;
            m_next_aligned_probe = candidate + align_up(aligned_size, align);
            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(candidate), aligned_size, MEM_RESERVE, PAGE_NOACCESS);
            if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
        }
    }
    if (!ptr) {
        void* raw = VirtualAlloc(nullptr, aligned_size + align, MEM_RESERVE, PAGE_NOACCESS);
        if (raw) {
            alloc_base = reinterpret_cast<uintptr_t>(raw);
            ptr = reinterpret_cast<void*>(align_up(alloc_base, align));
        }
    }
#else
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (preferred != 0) {
        void* p = mmap(reinterpret_cast<void*>(preferred), aligned_size, PROT_NONE, flags, -1, 0);
        if (p != MAP_FAILED) {
            uintptr_t mapped = reinterpret_cast<uintptr_t>(p);
            if ((mapped & (align - 1)) == 0) {
                ptr = p;
                alloc_base = mapped;
            } else {
                munmap(p, aligned_size);
            }
        }
    }
    if (!ptr) {
        if (align > PAGE_SIZE) {
            ptr = mmap_aligned_posix(aligned_size, align, PROT_NONE, flags);
        } else {
            void* p = mmap(nullptr, aligned_size, PROT_NONE, flags, -1, 0);
            if (p != MAP_FAILED) ptr = p;
        }
        if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
    }
#endif

    if (!ptr) return false;

    VirtualRegion entry;
    entry.start        = reinterpret_cast<uintptr_t>(ptr);
    entry.end          = entry.start + aligned_size;
    entry.alloc_base   = alloc_base;
    entry.protection   = 0;
    entry.is_reserved  = true;
    entry.is_committed = false;
    std::strncpy(entry.name, "reserved", sizeof(entry.name) - 1);
    m_regions.push_back(std::move(entry));
    m_index_dirty = true;
    if (alloc_base != 0) m_reserved_alloc_bases.insert(alloc_base);

    *in_out_addr = reinterpret_cast<uintptr_t>(ptr);
    LOG_DEBUG(MEMORY, "reserve_virtual ptr=0x%llX size=0x%llX align=0x%llX",
              static_cast<unsigned long long>(*in_out_addr),
              static_cast<unsigned long long>(aligned_size),
              static_cast<unsigned long long>(align));
    return true;
}

bool VirtualMemoryManager::protect(void* addr, size_t size, MemoryProtection prot) {
    if (!addr || size == 0) return false;

    uintptr_t raw_addr = reinterpret_cast<uintptr_t>(addr);
    if (size > UINTPTR_MAX - raw_addr) return false;

    uintptr_t aligned_addr = align_down_page(raw_addr);
    size_t aligned_size = align_up_page(raw_addr + size - aligned_addr);
    if (aligned_size == 0) return false;

#ifdef _WIN32
    DWORD old_prot = 0;
    DWORD win_prot = translate_protection_win32(prot);
    if (!VirtualProtect(reinterpret_cast<LPVOID>(aligned_addr), aligned_size, win_prot, &old_prot)) {
        return false;
    }
#else
    int posix_prot = translate_protection_posix(prot);
    if (mprotect(reinterpret_cast<void*>(aligned_addr), aligned_size, posix_prot) != 0) {
        return false;
    }
#endif

    uintptr_t aligned_end = aligned_addr + aligned_size;
    std::lock_guard<std::mutex> lock(m_mutex);
    // FIX #2 : recherche binaire au lieu de O(n)
    rebuild_index_if_needed();
    auto it = std::upper_bound(m_region_index_by_start.begin(), m_region_index_by_start.end(), aligned_addr,
        [this](uintptr_t a, size_t idx) { return a < m_regions[idx].start; });
    while (it != m_region_index_by_start.end()) {
        auto& entry = m_regions[*it];
        if (entry.start >= aligned_end) break;
        if (!entry.is_reserved) entry.protection = to_ps4_prot(prot);
        ++it;
    }
    LOG_DEBUG(MEMORY, "protect addr=0x%llX size=0x%llX prot=%s",
              static_cast<unsigned long long>(aligned_addr),
              static_cast<unsigned long long>(aligned_size),
              OrbisNames::decode_prot_flags(static_cast<uint32_t>(to_ps4_prot(prot))).c_str());
    return true;
}

bool VirtualMemoryManager::free(void* addr, size_t size) {
    if (!addr) return false;

    uintptr_t raw = reinterpret_cast<uintptr_t>(addr);
    uintptr_t base_to_free = raw;
    size_t region_size = align_up_page(size);
    bool skip_os_free = false;
    bool was_reserved = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        rebuild_index_if_needed();

        // FIX #3 : O(1) lookup via map
        auto map_it = m_region_by_start.find(raw);
        if (map_it == m_region_by_start.end() || map_it->second >= m_regions.size()) {
            // Adresse non allouee par le VMM (tas de l'emulateur, pile, DLL, ou milieu d'une region) :
            // un munmap du jeu ne doit JAMAIS liberer de la memoire hote (VirtualFree MEM_RELEASE
            // detruisait le tas et faisait crasher l'emulateur plus tard).
            bool inside_guest_region = false;
            for (const auto& r : m_regions) {
                if (raw >= r.start && raw < r.end) { inside_guest_region = true; break; }
            }
            // Milieu d'une region invite : comme avant (VirtualFree echouait), on ne libere rien.
            return inside_guest_region;
        }
        {
            size_t idx = map_it->second;
            auto& region = m_regions[idx];
            size_t tracked_size = region.end - region.start;
            size_t effective_size = (size > 0) ? align_up_page(size) : tracked_size;
            if (effective_size == 0 || effective_size > tracked_size) effective_size = tracked_size;

            region_size = effective_size;
            base_to_free = region.alloc_base ? region.alloc_base : raw;
            was_reserved = region.is_reserved;

            if (region.is_flexible) {
                m_flexible_used = (m_flexible_used > effective_size) ? (m_flexible_used - effective_size) : 0;
            }

            if (!was_reserved) {
                // FIX #3 : O(1) via unordered_set
                if (m_reserved_alloc_bases.count(base_to_free)) {
                    skip_os_free = true;
                }
            }

            if (effective_size < tracked_size) {
                // Split : on réduit la région en conservant alloc_base intact pour le MEM_RELEASE final
                m_region_by_start.erase(raw);
                region.start += effective_size;
                m_region_by_start[region.start] = idx;
                skip_os_free = true;
                m_index_dirty = true;
            } else {
                // FIX #3 : swap-and-pop au lieu de erase O(n)
                m_region_by_start.erase(raw);
                size_t last_idx = m_regions.size() - 1;
                if (idx != last_idx) {
                    m_regions[idx] = std::move(m_regions[last_idx]);
                    m_region_by_start[m_regions[idx].start] = idx;
                }
                m_regions.pop_back();
                m_index_dirty = true;
                if (!skip_os_free && base_to_free != 0) {
                    for (const auto& r : m_regions) {
                        if (r.alloc_base == base_to_free) { skip_os_free = true; break; }
                    }
                }
            }
        }
    }

    if (region_size == 0) return false;

#ifdef _WIN32
    if (skip_os_free) {
        return VirtualFree(reinterpret_cast<LPVOID>(raw), region_size, MEM_DECOMMIT) != 0;
    }
    return VirtualFree(reinterpret_cast<LPVOID>(base_to_free), 0, MEM_RELEASE) != 0;
#else
    (void)skip_os_free;
    (void)was_reserved;
    return munmap(reinterpret_cast<void*>(base_to_free), region_size) == 0;
#endif
}

void VirtualMemoryManager::set_region_name(uintptr_t addr, size_t size, const char* name) {
    if (!name || size == 0 || size > UINTPTR_MAX - addr) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    rebuild_index_if_needed();
    auto it = std::upper_bound(m_region_index_by_start.begin(), m_region_index_by_start.end(), addr,
        [this](uintptr_t a, size_t idx) { return a < m_regions[idx].start; });
    if (it != m_region_index_by_start.begin()) --it;
    while (it != m_region_index_by_start.end()) {
        auto& entry = m_regions[*it];
        if (entry.start >= addr + size) break;
        if (!entry.is_reserved) {
            std::strncpy(entry.name, name, sizeof(entry.name) - 1);
            entry.name[sizeof(entry.name) - 1] = '\0';
        }
        ++it;
    }
    LOG_DEBUG(MEMORY, "set_region_name addr=0x%llX size=0x%llX name=\"%s\"",
              static_cast<unsigned long long>(addr), static_cast<unsigned long long>(size), name);
}

bool VirtualMemoryManager::query_virtual(uintptr_t addr, int flags, SceKernelVirtualQueryInfo* out_info) {
    if (!out_info) return false;
    std::memset(out_info, 0, sizeof(SceKernelVirtualQueryInfo));

    std::lock_guard<std::mutex> lock(m_mutex);
    rebuild_index_if_needed();
    const VirtualRegion* found = nullptr;

    // FIX #2 : recherche binaire
    auto it = std::upper_bound(m_region_index_by_start.begin(), m_region_index_by_start.end(), addr,
        [this](uintptr_t a, size_t idx) { return a < m_regions[idx].start; });

    if (flags & 1) {
        // "next" : région suivante
        if (it != m_region_index_by_start.end()) found = &m_regions[*it];
        if (!found && it != m_region_index_by_start.begin()) {
            auto prev = it - 1;
            if (addr < m_regions[*prev].end) found = &m_regions[*prev];
        }
    } else {
        // "exact" : région contenant addr
        if (it != m_region_index_by_start.begin()) {
            auto prev = it - 1;
            if (addr >= m_regions[*prev].start && addr < m_regions[*prev].end) {
                found = &m_regions[*prev];
            }
        }
    }

#ifdef _WIN32
    if (!found) {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
            out_info->start      = reinterpret_cast<uint64_t>(mbi.BaseAddress);
            out_info->end        = out_info->start + mbi.RegionSize;
            out_info->protection = win32_to_ps4_prot(mbi.Protect);
            out_info->bitfields  = (1u << 4);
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
    if (found->name[0] != '\0') {
        std::strncpy(out_info->name, found->name, sizeof(out_info->name) - 1);
        out_info->name[sizeof(out_info->name) - 1] = '\0';
    }
    return true;
}

int VirtualMemoryManager::allocate_direct_memory(uint64_t search_start, uint64_t search_end,
                                                 size_t length, size_t alignment, int32_t type, uint64_t* out_addr) {
    if (length == 0 || !out_addr) return -0x7FFDFFEA;
    if (alignment != 0 && !is_power_of_two(alignment)) return -0x7FFDFFEA;

    size_t align = (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment;
    size_t len_aligned = align_up_page(length);
    if (len_aligned == 0) return -0x7FFDFFEA;

    uint64_t end = (search_end == 0 || search_end > TOTAL_DIRECT_MEMORY) ? TOTAL_DIRECT_MEMORY : search_end;
    if (search_start >= end) return -0x7FFDFFEA;

    uint64_t start = align_up(search_start, align);
    if (start == 0 && search_start > 0) return -0x7FFDFFF4;

    std::lock_guard<std::mutex> lock(m_mutex);
    // FIX #5 : m_direct_blocks est maintenu trié, pas de double tri
    uint64_t candidate = start;
    for (const auto& blk : m_direct_blocks) {
        if (blk.start >= end) break;
        if (len_aligned <= blk.start && candidate <= blk.start - len_aligned) break;
        if (candidate < blk.end) {
            candidate = align_up(blk.end, align);
            if (candidate == 0) return -0x7FFDFFF4;
        }
    }

    if (len_aligned > end || candidate > end - len_aligned) return -0x7FFDFFF4;

    // Insertion triée O(log n) + memmove O(n)
    auto ins_it = std::lower_bound(m_direct_blocks.begin(), m_direct_blocks.end(), candidate,
        [](const DirectMemoryBlock& b, uint64_t val) { return b.start < val; });
    m_direct_blocks.insert(ins_it, {candidate, candidate + len_aligned, type});

    *out_addr = candidate;
    LOG_DEBUG(MEMORY, "alloc_direct phys=0x%llX size=0x%llX align=0x%llX type=%d",
              static_cast<unsigned long long>(candidate),
              static_cast<unsigned long long>(len_aligned),
              static_cast<unsigned long long>(align), type);
    return 0;
}

int VirtualMemoryManager::release_direct_memory(uint64_t start, size_t length) {
    if (length == 0) return 0;
    if (length > UINT64_MAX - start) return -0x7FFDFFEA;

    uint64_t rel_start = align_down_page(start);
    uint64_t rel_end = align_up_page(start + length);
    if (rel_end <= rel_start) return -0x7FFDFFEA;

    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<DirectMemoryBlock> updated;
    updated.reserve(m_direct_blocks.size() + 1);

    for (const auto& b : m_direct_blocks) {
        if (b.end <= rel_start || b.start >= rel_end) {
            updated.push_back(b);
        } else {
            if (b.start < rel_start) updated.push_back({b.start, rel_start, b.memory_type});
            if (b.end > rel_end)     updated.push_back({rel_end, b.end, b.memory_type});
        }
    }

    m_direct_blocks = std::move(updated);
    LOG_DEBUG(MEMORY, "release_direct start=0x%llX size=0x%llX",
              static_cast<unsigned long long>(rel_start),
              static_cast<unsigned long long>(rel_end - rel_start));
    return 0;
}

int VirtualMemoryManager::query_direct_memory(uint64_t offset, int flags, SceKernelDirectMemoryQueryInfo* out_info) {
    if (!out_info) return -0x7FFDFFEA;
    std::memset(out_info, 0, sizeof(SceKernelDirectMemoryQueryInfo));

    std::lock_guard<std::mutex> lock(m_mutex);
    // FIX #7 : recherche binaire
    auto it = std::upper_bound(m_direct_blocks.begin(), m_direct_blocks.end(), offset,
        [](uint64_t val, const DirectMemoryBlock& b) { return val < b.start; });

    if (it != m_direct_blocks.begin()) {
        auto prev = std::prev(it);
        if (offset >= prev->start && offset < prev->end) {
            out_info->start      = static_cast<int64_t>(prev->start);
            out_info->end        = static_cast<int64_t>(prev->end);
            out_info->memoryType = prev->memory_type;
            return 0;
        }
    }
    if ((flags & 1) && it != m_direct_blocks.end()) {
        out_info->start      = static_cast<int64_t>(it->start);
        out_info->end        = static_cast<int64_t>(it->end);
        out_info->memoryType = it->memory_type;
        return 0;
    }
    return -0x7FFDFFF3;
}

size_t VirtualMemoryManager::get_available_direct_memory(uint64_t search_start, uint64_t search_end, size_t alignment,
                                                           uint64_t* out_phys_start) {
    if (out_phys_start) *out_phys_start = 0;
    if (alignment != 0 && !is_power_of_two(alignment)) return 0;

    size_t align = (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment;
    uint64_t end = (search_end == 0 || search_end > TOTAL_DIRECT_MEMORY) ? TOTAL_DIRECT_MEMORY : search_end;
    if (search_start >= end) return 0;

    std::lock_guard<std::mutex> lock(m_mutex);
    uint64_t cursor = search_start;
    uint64_t max_contiguous = 0;
    uint64_t best_start = 0;

    for (const auto& blk : m_direct_blocks) {
        if (blk.end <= cursor) continue;
        if (blk.start >= end) break;

        uint64_t gap_end = std::min(blk.start, end);
        uint64_t aligned_cursor = align_up(cursor, align);
        if ((cursor == 0 || aligned_cursor != 0) && aligned_cursor < gap_end) {
            uint64_t avail = align_down_page(gap_end - aligned_cursor);
            if (avail > max_contiguous) {
                max_contiguous = avail;
                best_start = aligned_cursor;
            }
        }
        cursor = std::max(cursor, blk.end);
        if (cursor >= end) break;
    }

    if (cursor < end) {
        uint64_t aligned_cursor = align_up(cursor, align);
        if ((cursor == 0 || aligned_cursor != 0) && aligned_cursor < end) {
            uint64_t avail = align_down_page(end - aligned_cursor);
            if (avail > max_contiguous) {
                max_contiguous = avail;
                best_start = aligned_cursor;
            }
        }
    }

    if (out_phys_start) *out_phys_start = best_start;
    return static_cast<size_t>(max_contiguous);
}

std::vector<VirtualRegion> VirtualMemoryManager::snapshot_regions() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    rebuild_index_if_needed();
    std::vector<VirtualRegion> out;
    out.reserve(m_regions.size());
    for (size_t idx : m_region_index_by_start) {
        out.push_back(m_regions[idx]);
    }
    return out;
}

std::string VirtualMemoryManager::dump_maps_text() const {
    const auto regs = snapshot_regions();
    std::string out;
    out.reserve(regs.size() * 96);
    char line[256];
    for (const auto& r : regs) {
        const std::string pstr = OrbisNames::decode_prot_flags(static_cast<uint32_t>(r.protection));
        std::snprintf(line, sizeof(line),
                      "0x%016llX-0x%016llX  size=0x%08llX  prot=%-12s  type=%d  %s%s%s  %s\n",
                      static_cast<unsigned long long>(r.start),
                      static_cast<unsigned long long>(r.end),
                      static_cast<unsigned long long>(r.end - r.start),
                      pstr.c_str(),
                      r.memory_type,
                      r.is_direct ? "DIRECT " : "",
                      r.is_flexible ? "FLEX " : "",
                      r.is_reserved ? "RESV " : "",
                      r.name[0] ? r.name : "<unnamed>");
        out += line;
    }
    return out;
}

bool VirtualMemoryManager::dump_maps_to_file(const std::string& path) const {
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    const std::string txt = dump_maps_text();
    std::fwrite(txt.data(), 1, txt.size(), fp);
    std::fclose(fp);
    return true;
}

bool VirtualMemoryManager::add_watchpoint(uintptr_t addr, size_t size) {
    if (addr == 0 || size == 0) return false;
    const uintptr_t a = align_down_page(addr);
    const size_t sz = align_up_page((addr + size) - a);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_watchpoints.emplace_back(a, a + sz);
    }
#ifdef _WIN32
    DWORD oldp = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
        VirtualProtect(reinterpret_cast<void*>(a), sz, mbi.Protect | PAGE_GUARD, &oldp);
    }
#endif
    LOG_INFO(MEMORY, "Watchpoint installe sur 0x%llX-0x%llX",
             static_cast<unsigned long long>(a), static_cast<unsigned long long>(a + sz));
    return true;
}

bool VirtualMemoryManager::is_watchpoint_addr(uintptr_t addr) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& wp : m_watchpoints) {
        if (addr >= wp.first && addr < wp.second) return true;
    }
    return false;
}

} // namespace Kernel
