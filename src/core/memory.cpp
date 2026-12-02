#include "core/memory.h"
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

namespace {
constexpr int SCE_ERR_EINVAL = -0x7FFDFFEA; // 0x80020016
constexpr int SCE_ERR_ENOMEM = -0x7FFDFFF4; // 0x8002000C
constexpr int SCE_ERR_EACCES = -0x7FFDFFF3; // 0x8002000D
constexpr int32_t SCE_MAP_FIXED = 0x10;
} // namespace

#ifdef _WIN32
static DWORD translate_protection_win32(MemoryProtection prot) {
    bool r = (static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Read)) != 0;
    bool w = (static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Write)) != 0;
    bool x = (static_cast<uint32_t>(prot) & static_cast<uint32_t>(MemoryProtection::Execute)) != 0;

    if (x) {
        if (w) return PAGE_EXECUTE_READWRITE;
        if (r) return PAGE_EXECUTE_READ;
        return PAGE_EXECUTE;
    }
    if (w) return PAGE_READWRITE;
    if (r) return PAGE_READONLY;
    return PAGE_NOACCESS;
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

VirtualMemoryManager::VirtualMemoryManager() = default;

VirtualMemoryManager::~VirtualMemoryManager() {
    std::lock_guard<std::mutex> lock(m_mutex);
#ifdef _WIN32
    std::unordered_set<uintptr_t> released_bases;
    released_bases.reserve(m_regions.size() + m_reserved_alloc_bases.size());
    for (const auto& r : m_regions) {
        uintptr_t base = r.alloc_base ? r.alloc_base : r.start;
        if (base != 0 && released_bases.insert(base).second) {
            VirtualFree(reinterpret_cast<LPVOID>(base), 0, MEM_RELEASE);
        }
    }
    for (uintptr_t base : m_reserved_alloc_bases) {
        if (base != 0 && released_bases.insert(base).second) {
            VirtualFree(reinterpret_cast<LPVOID>(base), 0, MEM_RELEASE);
        }
    }
#else
    for (const auto& r : m_regions) {
        if (r.start != 0 && r.end > r.start) {
            munmap(reinterpret_cast<void*>(r.start), r.end - r.start);
        }
    }
    for (uintptr_t base : m_reserved_alloc_bases) {
        (void)base;
    }
#endif
    m_regions.clear();
    m_direct_blocks.clear();
    m_reserved_alloc_bases.clear();
    m_watchpoints.clear();
    m_flexible_used = 0;
    m_next_aligned_probe = PROBE_RANGE_START;
}

uintptr_t VirtualMemoryManager::align_up(uintptr_t value, uintptr_t alignment) {
    if (alignment <= 1) return value;
    if (is_power_of_two(alignment)) {
        if (value > UINTPTR_MAX - (alignment - 1)) return 0;
        return (value + alignment - 1) & ~(alignment - 1);
    }
    uintptr_t rem = value % alignment;
    if (rem == 0) return value;
    uintptr_t add = alignment - rem;
    if (value > UINTPTR_MAX - add) return 0;
    return value + add;
}

uintptr_t VirtualMemoryManager::align_down(uintptr_t value, uintptr_t alignment) {
    if (alignment <= 1) return value;
    if (is_power_of_two(alignment)) {
        return value & ~(alignment - 1);
    }
    return value - (value % alignment);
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

bool VirtualMemoryManager::is_valid_memory_type(int32_t type) {
    return type == static_cast<int32_t>(OrbisMemoryType::WbOnion) ||
           type == static_cast<int32_t>(OrbisMemoryType::WcGarlic) ||
           type == static_cast<int32_t>(OrbisMemoryType::WbGarlic);
}

const char* VirtualMemoryManager::memory_type_name(int32_t type) {
    switch (static_cast<OrbisMemoryType>(type)) {
        case OrbisMemoryType::WbOnion:  return "WB_ONION";
        case OrbisMemoryType::WcGarlic: return "WC_GARLIC";
        case OrbisMemoryType::WbGarlic: return "WB_GARLIC";
        default:                        return "UNKNOWN";
    }
}

void VirtualMemoryManager::split_regions_at_locked(uintptr_t addr) {
    auto it = std::upper_bound(m_regions.begin(), m_regions.end(), addr,
        [](uintptr_t a, const VirtualRegion& r) { return a < r.start; });
    if (it == m_regions.begin()) return;
    --it;
    if (it->start < addr && addr < it->end) {
        VirtualRegion right = *it;
        right.start = addr;
        if (right.is_direct) {
            right.offset += static_cast<int64_t>(addr - it->start);
        }
        it->end = addr;
        m_regions.insert(std::next(it), std::move(right));
    }
}

void VirtualMemoryManager::coalesce_regions_locked() {
    if (m_regions.size() < 2) return;
    size_t write_idx = 0;
    for (size_t i = 1; i < m_regions.size(); ++i) {
        auto& prev = m_regions[write_idx];
        const auto& cur = m_regions[i];
        bool same_direct_offset = !prev.is_direct ||
            (prev.offset + static_cast<int64_t>(prev.end - prev.start) == cur.offset);
        bool can_merge =
            prev.end == cur.start &&
            prev.alloc_base == cur.alloc_base &&
            prev.protection == cur.protection &&
            prev.memory_type == cur.memory_type &&
            prev.is_direct == cur.is_direct &&
            prev.is_flexible == cur.is_flexible &&
            prev.is_reserved == cur.is_reserved &&
            prev.is_committed == cur.is_committed &&
            same_direct_offset &&
            std::strcmp(prev.name, cur.name) == 0;
        if (can_merge) {
            prev.end = cur.end;
        } else {
            ++write_idx;
            if (write_idx != i) m_regions[write_idx] = std::move(m_regions[i]);
        }
    }
    m_regions.resize(write_idx + 1);
}

void VirtualMemoryManager::insert_region_locked(VirtualRegion region) {
    auto it = std::lower_bound(m_regions.begin(), m_regions.end(), region.start,
        [](const VirtualRegion& r, uintptr_t s) { return r.start < s; });
    m_regions.insert(it, std::move(region));
}

bool VirtualMemoryManager::is_range_owned_by_guest_locked(uintptr_t start, uintptr_t end) const {
    if (start >= end) return false;
    auto it = std::upper_bound(m_regions.begin(), m_regions.end(), start,
        [](uintptr_t a, const VirtualRegion& r) { return a < r.start; });
    if (it != m_regions.begin()) --it;

    uintptr_t cursor = start;
    while (it != m_regions.end() && cursor < end) {
        if (it->end <= cursor) {
            ++it;
            continue;
        }
        if (it->start > cursor) return false;
        cursor = std::min(end, it->end);
        ++it;
    }
    return cursor >= end;
}

bool VirtualMemoryManager::find_covering_reserved_locked(uintptr_t start, uintptr_t end,
                                                         uintptr_t* out_alloc_base) const {
    if (start >= end) return false;
    auto it = std::upper_bound(m_regions.begin(), m_regions.end(), start,
        [](uintptr_t a, const VirtualRegion& r) { return a < r.start; });
    if (it != m_regions.begin()) --it;

    uintptr_t cursor = start;
    uintptr_t base = 0;
    while (it != m_regions.end() && cursor < end) {
        if (it->end <= cursor) {
            ++it;
            continue;
        }
        if (it->start > cursor || !it->is_reserved) return false;
        if (base == 0) {
            base = it->alloc_base;
        } else if (it->alloc_base != base) {
            return false;
        }
        cursor = std::min(end, it->end);
        ++it;
    }
    if (cursor < end) return false;
    if (out_alloc_base) *out_alloc_base = base;
    return true;
}

uintptr_t VirtualMemoryManager::next_untracked_probe_locked(uintptr_t start_hint, size_t size,
                                                            size_t align, bool* wrapped) const {
    if (wrapped) *wrapped = false;
    if (size == 0 || size > PROBE_RANGE_END - PROBE_RANGE_START) return 0;

    uintptr_t cursor = (start_hint < PROBE_RANGE_START || start_hint >= PROBE_RANGE_END)
                           ? PROBE_RANGE_START
                           : start_hint;

    for (int pass = 0; pass < 2; ++pass) {
        uintptr_t candidate = align_up(cursor, align);
        if (candidate == 0 || candidate > PROBE_RANGE_END - size) {
            if (pass == 0) {
                cursor = PROBE_RANGE_START;
                if (wrapped) *wrapped = true;
                continue;
            }
            return 0;
        }

        auto it = std::upper_bound(m_regions.begin(), m_regions.end(), candidate,
            [](uintptr_t a, const VirtualRegion& r) { return a < r.start; });
        if (it != m_regions.begin()) --it;

        bool found_gap = true;
        while (it != m_regions.end()) {
            if (it->end <= candidate) {
                ++it;
                continue;
            }
            if (it->start >= candidate + size) {
                break;
            }
            candidate = align_up(it->end, align);
            if (candidate == 0 || candidate > PROBE_RANGE_END - size) {
                found_gap = false;
                break;
            }
            ++it;
        }

        if (found_gap && candidate <= PROBE_RANGE_END - size) {
            return candidate;
        }

        if (pass == 0) {
            cursor = PROBE_RANGE_START;
            if (wrapped) *wrapped = true;
        }
    }
    return 0;
}

size_t VirtualMemoryManager::recalculate_flexible_used_locked() const {
    size_t total = 0;
    for (const auto& r : m_regions) {
        if (r.is_flexible && r.is_committed && !r.is_reserved) {
            total += (r.end - r.start);
        }
    }
    return total;
}

void VirtualMemoryManager::apply_watchpoints_in_range_locked(uintptr_t start, uintptr_t end) {
    if (start >= end || m_watchpoints.empty()) return;

    for (const auto& wp : m_watchpoints) {
        uintptr_t ov_start = std::max(start, wp.first);
        uintptr_t ov_end = std::min(end, wp.second);
        if (ov_start >= ov_end) continue;

#ifdef _WIN32
        uintptr_t cur = ov_start;
        while (cur < ov_end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi))) break;
            uintptr_t seg_end = std::min(ov_end, reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
            if (seg_end <= cur) break;
            if (mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD) == 0) {
                DWORD oldp = 0;
                VirtualProtect(reinterpret_cast<LPVOID>(cur), seg_end - cur, mbi.Protect | PAGE_GUARD, &oldp);
            }
            cur = seg_end;
        }
#else
        bool touched = false;
        auto it = std::upper_bound(m_regions.begin(), m_regions.end(), ov_start,
            [](uintptr_t a, const VirtualRegion& r) { return a < r.start; });
        if (it != m_regions.begin()) --it;
        while (it != m_regions.end() && it->start < ov_end) {
            if (it->is_committed && !it->is_reserved && it->end > ov_start) {
                uintptr_t seg_start = std::max(ov_start, it->start);
                uintptr_t seg_end = std::min(ov_end, it->end);
                if (seg_start < seg_end) {
                    mprotect(reinterpret_cast<void*>(seg_start), seg_end - seg_start, PROT_NONE);
                    touched = true;
                }
            }
            ++it;
        }
        if (!touched) {
            mprotect(reinterpret_cast<void*>(ov_start), ov_end - ov_start, PROT_NONE);
        }
#endif
    }
}

void VirtualMemoryManager::restore_os_protection_in_range_locked(uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    auto it = std::upper_bound(m_regions.begin(), m_regions.end(), start,
        [](uintptr_t a, const VirtualRegion& r) { return a < r.start; });
    if (it != m_regions.begin()) --it;

    bool touched = false;
    while (it != m_regions.end() && it->start < end) {
        if (it->is_committed && !it->is_reserved && it->end > start) {
            uintptr_t seg_start = std::max(start, it->start);
            uintptr_t seg_end = std::min(end, it->end);
            if (seg_start < seg_end) {
                MemoryProtection prot = from_ps4_prot(it->protection);
#ifdef _WIN32
                DWORD oldp = 0;
                VirtualProtect(reinterpret_cast<LPVOID>(seg_start), seg_end - seg_start,
                               translate_protection_win32(prot), &oldp);
#else
                mprotect(reinterpret_cast<void*>(seg_start), seg_end - seg_start,
                         translate_protection_posix(prot));
#endif
                touched = true;
            }
        }
        ++it;
    }
#ifndef _WIN32
    if (!touched) {
        mprotect(reinterpret_cast<void*>(start), end - start, PROT_READ | PROT_WRITE);
    }
#else
    (void)touched;
#endif
}

void* VirtualMemoryManager::allocate(uintptr_t preferred_addr, size_t size, MemoryProtection prot) {
    return allocate_aligned(preferred_addr, size, PAGE_SIZE, prot, false, 0, 0, false, false, "");
}

void* VirtualMemoryManager::allocate_aligned(uintptr_t preferred_addr, size_t size, size_t alignment,
                                             MemoryProtection prot, bool fixed, int64_t direct_offset,
                                             int32_t mem_type, bool is_direct, bool is_flexible, const char* name) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return allocate_aligned_locked(preferred_addr, size, alignment, prot, fixed, direct_offset,
                                   mem_type, is_direct, is_flexible, name);
}

void* VirtualMemoryManager::allocate_aligned_locked(uintptr_t preferred_addr, size_t size, size_t alignment,
                                                    MemoryProtection prot, bool fixed, int64_t direct_offset,
                                                    int32_t mem_type, bool is_direct, bool is_flexible,
                                                    const char* name) {
    if (size == 0) return nullptr;
    if (alignment != 0 && !is_power_of_two(alignment)) return nullptr;

    size_t align = (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment;
    size_t aligned_size = align_up_page(size);
    if (aligned_size == 0) return nullptr;

    if (preferred_addr != 0) {
        if (aligned_size > UINTPTR_MAX - preferred_addr) return nullptr;
        if (fixed && (preferred_addr & (align - 1)) != 0) return nullptr;
        if (preferred_addr + aligned_size > PS4_USER_ADDR_MAX) {
            if (fixed) return nullptr;
            preferred_addr = 0;
        }
    }

    // Calcul de la mémoire flexible éventuellement récupérée si MAP_FIXED écrase une plage flexible existante
    size_t reclaimed_flex = 0;
    if (is_flexible && fixed && preferred_addr != 0) {
        uintptr_t req_end = preferred_addr + aligned_size;
        for (const auto& r : m_regions) {
            if (r.start >= req_end) break;
            if (r.end <= preferred_addr) continue;
            if (r.is_flexible && r.is_committed) {
                reclaimed_flex += std::min(req_end, r.end) - std::max(preferred_addr, r.start);
            }
        }
    }

    if (is_flexible) {
        size_t effective_used = (m_flexible_used > reclaimed_flex) ? (m_flexible_used - reclaimed_flex) : 0;
        if (aligned_size > m_flexible_limit || effective_used > m_flexible_limit - aligned_size) {
            if (effective_used + aligned_size <= 4ULL * 1024 * 1024 * 1024) {
                m_flexible_limit = std::max(m_flexible_limit * 2, effective_used + aligned_size);
                LOG_WARN(MEMORY, "Extension dynamique du budget flexible a 0x%llX pour satisfaire size=0x%llX name=\"%s\"",
                         static_cast<unsigned long long>(m_flexible_limit),
                         static_cast<unsigned long long>(aligned_size),
                         (name && *name) ? name : "");
            } else {
                LOG_INFO(MEMORY, "ECHEC alloc flexible size=0x%llX used=0x%llX limit=0x%llX name=\"%s\"",
                         static_cast<unsigned long long>(aligned_size),
                         static_cast<unsigned long long>(effective_used),
                         static_cast<unsigned long long>(m_flexible_limit),
                         (name && *name) ? name : "");
                return nullptr;
            }
        }
    }

    void* ptr = nullptr;
    uintptr_t alloc_base = 0;
    bool used_reserved = false;
    bool preserve_existing_bases = false;

#ifdef _WIN32
    DWORD win_prot = translate_protection_win32(prot);

    if (preferred_addr != 0 && (preferred_addr & (align - 1)) == 0) {
        uintptr_t req_end = preferred_addr + aligned_size;
        uintptr_t reserved_base = 0;
        if (find_covering_reserved_locked(preferred_addr, req_end, &reserved_base)) {
            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(preferred_addr), aligned_size, MEM_COMMIT, win_prot);
            if (ptr) {
                alloc_base = reserved_base;
                used_reserved = true;
            }
        }
        if (!ptr) {
            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(preferred_addr), aligned_size,
                               MEM_RESERVE | MEM_COMMIT, win_prot);
            if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
        }
        if (!ptr && fixed) {
            // MAP_FIXED sur des régions déjà suivies par le VMM (jamais de mémoire hôte)
            if (is_range_owned_by_guest_locked(preferred_addr, req_end)) {
                bool ok = true;
                auto it = std::upper_bound(m_regions.begin(), m_regions.end(), preferred_addr,
                    [](uintptr_t a, const VirtualRegion& r) { return a < r.start; });
                if (it != m_regions.begin()) --it;

                while (it != m_regions.end() && it->start < req_end) {
                    if (it->end > preferred_addr) {
                        uintptr_t seg_start = std::max(preferred_addr, it->start);
                        uintptr_t seg_end = std::min(req_end, it->end);
                        size_t seg_size = seg_end - seg_start;
                        if (it->is_reserved) {
                            if (!VirtualAlloc(reinterpret_cast<LPVOID>(seg_start), seg_size, MEM_COMMIT, win_prot)) {
                                ok = false;
                                break;
                            }
                        } else {
                            DWORD oldp = 0;
                            if (!VirtualProtect(reinterpret_cast<LPVOID>(seg_start), seg_size, win_prot, &oldp)) {
                                ok = false;
                                break;
                            }
                        }
                    }
                    ++it;
                }
                if (ok) {
                    ptr = reinterpret_cast<void*>(preferred_addr);
                    preserve_existing_bases = true;
                }
            }
            if (!ptr) return nullptr;
        }
    } else if (preferred_addr != 0 && fixed) {
        return nullptr;
    }

    if (!ptr && !fixed && (align > 65536u || is_direct || aligned_size >= 0x10000000ULL)) {
        size_t probe_align = (align > 65536u) ? align : 65536u;
        uintptr_t cursor = m_next_aligned_probe;
        bool wrapped_once = false;

        for (int tries = 0; tries < 256 && !ptr; ++tries) {
            bool wrapped = false;
            uintptr_t candidate = next_untracked_probe_locked(cursor, aligned_size, probe_align, &wrapped);
            if (candidate == 0 || (wrapped && wrapped_once)) break;
            if (wrapped) wrapped_once = true;

            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(candidate), aligned_size,
                               MEM_RESERVE | MEM_COMMIT, win_prot);
            if (ptr) {
                alloc_base = reinterpret_cast<uintptr_t>(ptr);
                uintptr_t next_pos = align_up(candidate + aligned_size, probe_align);
                m_next_aligned_probe = (next_pos == 0 || next_pos >= PROBE_RANGE_END) ? PROBE_RANGE_START : next_pos;
            } else {
                // Saute directement après le bloc hôte (DLL/ASLR/tas) bloquant candidate
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(reinterpret_cast<LPCVOID>(candidate), &mbi, sizeof(mbi)) && mbi.RegionSize > 0) {
                    uintptr_t mbi_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                    cursor = align_up(std::max(mbi_end, candidate + probe_align), probe_align);
                } else {
                    cursor = align_up(candidate + probe_align, probe_align);
                }
                if (cursor == 0 || cursor >= PROBE_RANGE_END) {
                    if (wrapped_once) break;
                    cursor = PROBE_RANGE_START;
                    wrapped_once = true;
                }
            }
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

    // Si VirtualAlloc(nullptr) a échoué (ex: gros bloc comme 0x15800000), sonde le probe range
    if (!ptr && !fixed) {
        size_t probe_align = (align > 65536u) ? align : 65536u;
        uintptr_t cursor = m_next_aligned_probe;
        bool wrapped_once = false;
        for (int tries = 0; tries < 256 && !ptr; ++tries) {
            bool wrapped = false;
            uintptr_t candidate = next_untracked_probe_locked(cursor, aligned_size, probe_align, &wrapped);
            if (candidate == 0 || (wrapped && wrapped_once)) break;
            if (wrapped) wrapped_once = true;

            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(candidate), aligned_size,
                               MEM_RESERVE | MEM_COMMIT, win_prot);
            if (ptr) {
                alloc_base = reinterpret_cast<uintptr_t>(ptr);
                uintptr_t next_pos = align_up(candidate + aligned_size, probe_align);
                m_next_aligned_probe = (next_pos == 0 || next_pos >= PROBE_RANGE_END) ? PROBE_RANGE_START : next_pos;
            } else {
                cursor = align_up(candidate + probe_align, probe_align);
                if (cursor == 0 || cursor >= PROBE_RANGE_END) {
                    if (wrapped_once) break;
                    cursor = PROBE_RANGE_START;
                    wrapped_once = true;
                }
            }
        }
    }
#else
    int posix_prot = translate_protection_posix(prot);
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;

    if (preferred_addr != 0) {
        uintptr_t req_end = preferred_addr + aligned_size;
        uintptr_t reserved_base = 0;
        bool inside_reserved = find_covering_reserved_locked(preferred_addr, req_end, &reserved_base);
        bool owned_by_guest = is_range_owned_by_guest_locked(preferred_addr, req_end);

        int target_flags = flags;
        if (inside_reserved || (fixed && owned_by_guest)) {
            target_flags |= MAP_FIXED;
        } else if (fixed) {
#ifdef MAP_FIXED_NOREPLACE
            target_flags |= MAP_FIXED_NOREPLACE;
#else
            target_flags |= MAP_FIXED;
#endif
        }

        void* p = mmap(reinterpret_cast<void*>(preferred_addr), aligned_size, posix_prot, target_flags, -1, 0);
        if (p != MAP_FAILED) {
            uintptr_t mapped = reinterpret_cast<uintptr_t>(p);
            if ((mapped & (align - 1)) == 0 && (!fixed || mapped == preferred_addr)) {
                ptr = p;
                if (inside_reserved) {
                    alloc_base = reserved_base;
                    used_reserved = true;
                } else if (fixed && owned_by_guest) {
                    preserve_existing_bases = true;
                } else {
                    alloc_base = mapped;
                }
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

    uintptr_t reg_start = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t reg_end = reg_start + aligned_size;

    // Maintien strict de l'invariant disjoint : découpe sur les bornes puis remplacement
    split_regions_at_locked(reg_start);
    split_regions_at_locked(reg_end);

    if (preserve_existing_bases) {
        // Met à jour en place chaque sous-région existante tout en préservant son alloc_base OS
        for (auto& r : m_regions) {
            if (r.start >= reg_end) break;
            if (r.end <= reg_start) continue;
            if (r.is_flexible && r.is_committed) {
                size_t sz = r.end - r.start;
                m_flexible_used = (m_flexible_used > sz) ? (m_flexible_used - sz) : 0;
            }
            if (r.is_reserved && r.alloc_base != 0) {
                m_reserved_alloc_bases.insert(r.alloc_base);
            }
            r.offset       = is_direct ? (direct_offset + static_cast<int64_t>(r.start - reg_start)) : direct_offset;
            r.protection   = to_ps4_prot(prot);
            r.memory_type  = mem_type;
            r.is_direct    = is_direct;
            r.is_flexible  = is_flexible;
            r.is_reserved  = false;
            r.is_committed = true;
            std::memset(r.name, 0, sizeof(r.name));
            if (name) {
                std::strncpy(r.name, name, sizeof(r.name) - 1);
                r.name[sizeof(r.name) - 1] = '\0';
            }
        }
    } else {
        // Retire les anciennes tranches couvertes (ex. tranche réservée désormais commitée)
        auto erase_begin = std::lower_bound(m_regions.begin(), m_regions.end(), reg_start,
            [](const VirtualRegion& r, uintptr_t s) { return r.start < s; });
        auto erase_end = erase_begin;
        while (erase_end != m_regions.end() && erase_end->start < reg_end) {
            if (erase_end->is_flexible && erase_end->is_committed) {
                size_t sz = erase_end->end - erase_end->start;
                m_flexible_used = (m_flexible_used > sz) ? (m_flexible_used - sz) : 0;
            }
            ++erase_end;
        }
        m_regions.erase(erase_begin, erase_end);

        VirtualRegion entry;
        entry.start        = reg_start;
        entry.end          = reg_end;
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
        insert_region_locked(std::move(entry));
    }

    if (is_flexible) {
        m_flexible_used += aligned_size;
    }

    apply_watchpoints_in_range_locked(reg_start, reg_end);
    coalesce_regions_locked();

    LOG_DEBUG(MEMORY, "alloc_aligned ptr=0x%llX size=0x%llX align=0x%llX prot=%s type=%s(%d) direct=%d flex=%d name=\"%s\"",
              static_cast<unsigned long long>(reg_start),
              static_cast<unsigned long long>(aligned_size),
              static_cast<unsigned long long>(align),
              OrbisNames::decode_prot_flags(static_cast<uint32_t>(to_ps4_prot(prot))).c_str(),
              memory_type_name(mem_type), mem_type,
              is_direct ? 1 : 0, is_flexible ? 1 : 0,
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
    if (preferred != 0 && (aligned_size > UINTPTR_MAX - preferred || preferred + aligned_size > PS4_USER_ADDR_MAX)) {
        preferred = 0;
    }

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
    if (!ptr) {
        uintptr_t cursor = m_next_aligned_probe;
        bool wrapped_once = false;
        for (int tries = 0; tries < 256 && !ptr; ++tries) {
            bool wrapped = false;
            uintptr_t candidate = next_untracked_probe_locked(cursor, aligned_size, align, &wrapped);
            if (candidate == 0 || (wrapped && wrapped_once)) break;
            if (wrapped) wrapped_once = true;

            ptr = VirtualAlloc(reinterpret_cast<LPVOID>(candidate), aligned_size, MEM_RESERVE, PAGE_NOACCESS);
            if (ptr) {
                alloc_base = reinterpret_cast<uintptr_t>(ptr);
                uintptr_t next_pos = align_up(candidate + aligned_size, align);
                m_next_aligned_probe = (next_pos == 0 || next_pos >= PROBE_RANGE_END) ? PROBE_RANGE_START : next_pos;
            } else {
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(reinterpret_cast<LPCVOID>(candidate), &mbi, sizeof(mbi)) && mbi.RegionSize > 0) {
                    uintptr_t mbi_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                    cursor = align_up(std::max(mbi_end, candidate + align), align);
                } else {
                    cursor = align_up(candidate + align, align);
                }
                if (cursor == 0 || cursor >= PROBE_RANGE_END) {
                    if (wrapped_once) break;
                    cursor = PROBE_RANGE_START;
                    wrapped_once = true;
                }
            }
        }
    }
    if (!ptr) {
        if (align > 65536u) {
            void* raw = VirtualAlloc(nullptr, aligned_size + align, MEM_RESERVE, PAGE_NOACCESS);
            if (raw) {
                alloc_base = reinterpret_cast<uintptr_t>(raw);
                ptr = reinterpret_cast<void*>(align_up(alloc_base, align));
            }
        } else {
            ptr = VirtualAlloc(nullptr, aligned_size, MEM_RESERVE, PAGE_NOACCESS);
            if (ptr) alloc_base = reinterpret_cast<uintptr_t>(ptr);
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
    entry.name[sizeof(entry.name) - 1] = '\0';

    insert_region_locked(std::move(entry));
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
    if (aligned_size == 0 || aligned_size > UINTPTR_MAX - aligned_addr) return false;
    uintptr_t aligned_end = aligned_addr + aligned_size;

    std::lock_guard<std::mutex> lock(m_mutex);

    split_regions_at_locked(aligned_addr);
    split_regions_at_locked(aligned_end);

    auto first = std::lower_bound(m_regions.begin(), m_regions.end(), aligned_addr,
        [](const VirtualRegion& r, uintptr_t s) { return r.start < s; });

    bool ok = true;
    uintptr_t cursor = aligned_addr;

    for (auto it = first; it != m_regions.end() && it->start < aligned_end; ++it) {
        if (it->start > cursor) {
            // Gap entre cursor et it->start (mémoire non suivie ou hôte)
            size_t gap_size = it->start - cursor;
#ifdef _WIN32
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
                DWORD old_prot = 0;
                if (!VirtualProtect(reinterpret_cast<LPVOID>(cursor), gap_size,
                                    translate_protection_win32(prot), &old_prot)) {
                    ok = false;
                }
            }
#else
            if (mprotect(reinterpret_cast<void*>(cursor), gap_size, translate_protection_posix(prot)) != 0) {
                ok = false;
            }
#endif
        }

        if (it->is_committed && !it->is_reserved) {
            size_t seg_size = it->end - it->start;
#ifdef _WIN32
            DWORD old_prot = 0;
            if (!VirtualProtect(reinterpret_cast<LPVOID>(it->start), seg_size,
                                translate_protection_win32(prot), &old_prot)) {
                ok = false;
            }
#else
            if (mprotect(reinterpret_cast<void*>(it->start), seg_size, translate_protection_posix(prot)) != 0) {
                ok = false;
            }
#endif
            it->protection = to_ps4_prot(prot);
        } else if (it->is_reserved && prot != MemoryProtection::None) {
            // La plage etait simplement reservee (PROT_NONE / MEM_RESERVE) : mprotect() avec droits
            // d'acces doit commettre les pages sous Windows pour eviter les ACCESS_VIOLATION (ex: IL2CPP/GC).
            size_t seg_size = it->end - it->start;
#ifdef _WIN32
            bool committed_ok = VirtualAlloc(reinterpret_cast<LPVOID>(it->start), seg_size,
                                             MEM_COMMIT, translate_protection_win32(prot)) != nullptr;
#else
            bool committed_ok = mprotect(reinterpret_cast<void*>(it->start), seg_size,
                                         translate_protection_posix(prot)) == 0;
#endif
            if (!committed_ok) {
                ok = false;
            } else {
                if (it->is_flexible && !it->is_committed) {
                    m_flexible_used += seg_size;
                }
                it->is_committed = true;
                it->is_reserved  = false;
                it->protection   = to_ps4_prot(prot);
            }
        }

        cursor = it->end;
    }

    if (cursor < aligned_end) {
        // Gap final entre cursor et aligned_end
        size_t gap_size = aligned_end - cursor;
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
            DWORD old_prot = 0;
            if (!VirtualProtect(reinterpret_cast<LPVOID>(cursor), gap_size,
                                translate_protection_win32(prot), &old_prot)) {
                ok = false;
            }
        }
#else
        if (mprotect(reinterpret_cast<void*>(cursor), gap_size, translate_protection_posix(prot)) != 0) {
            ok = false;
        }
#endif
    }

    if (!ok) return false;

    // Réarme les watchpoints qui recouvrent la plage nouvellement protégée
    apply_watchpoints_in_range_locked(aligned_addr, aligned_end);
    coalesce_regions_locked();

    LOG_DEBUG(MEMORY, "protect addr=0x%llX size=0x%llX prot=%s",
              static_cast<unsigned long long>(aligned_addr),
              static_cast<unsigned long long>(aligned_size),
              OrbisNames::decode_prot_flags(static_cast<uint32_t>(to_ps4_prot(prot))).c_str());
    return true;
}

bool VirtualMemoryManager::free(void* addr, size_t size) {
    if (!addr) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    return free_locked(reinterpret_cast<uintptr_t>(addr), size);
}

bool VirtualMemoryManager::unmap_memory(void* addr, size_t size) {
    return free(addr, size);
}

bool VirtualMemoryManager::free_locked(uintptr_t raw, size_t size) {
    uintptr_t free_start = align_down_page(raw);
    uintptr_t free_end = 0;

    if (size == 0) {
        auto it = std::upper_bound(m_regions.begin(), m_regions.end(), free_start,
            [](uintptr_t a, const VirtualRegion& r) { return a < r.start; });
        if (it == m_regions.begin()) return false;
        --it;
        if (free_start < it->start || free_start >= it->end) return false;
        free_end = it->end;
    } else {
        if (size > UINTPTR_MAX - raw) return false;
        free_end = align_up_page(raw + size);
        if (free_end == 0 || free_end <= free_start) return false;
    }

    // Refuse de libérer de la mémoire hôte non suivie par le VMM
    bool has_overlap = false;
    for (const auto& r : m_regions) {
        if (r.start >= free_end) break;
        if (r.end > free_start) {
            has_overlap = true;
            break;
        }
    }
    if (!has_overlap) return false;

    split_regions_at_locked(free_start);
    split_regions_at_locked(free_end);

    // Recense les alloc_base qui ont encore des régions en dehors de [free_start, free_end)
    std::unordered_set<uintptr_t> bases_surviving_outside;
    for (const auto& r : m_regions) {
        if ((r.end <= free_start || r.start >= free_end) && r.alloc_base != 0) {
            bases_surviving_outside.insert(r.alloc_base);
        }
    }

    struct PendingSlice {
        uintptr_t start;
        uintptr_t end;
        uintptr_t alloc_base;
        bool      is_committed;
        bool      decommit_to_reserved;
    };

    std::vector<PendingSlice> slices;
    std::unordered_set<uintptr_t> candidate_release_bases;
    std::vector<VirtualRegion> updated;
    updated.reserve(m_regions.size());

    for (auto& r : m_regions) {
        if (r.end <= free_start || r.start >= free_end) {
            updated.push_back(std::move(r));
            continue;
        }

        if (r.is_flexible && r.is_committed) {
            size_t sz = r.end - r.start;
            m_flexible_used = (m_flexible_used > sz) ? (m_flexible_used - sz) : 0;
        }

        bool inside_living_reservation =
            !r.is_reserved &&
            r.alloc_base != 0 &&
            m_reserved_alloc_bases.count(r.alloc_base) != 0 &&
            bases_surviving_outside.count(r.alloc_base) != 0;

        if (inside_living_reservation) {
            // Décommit uniquement : la plage redevient réservée pour de futurs commits
            slices.push_back({r.start, r.end, r.alloc_base, r.is_committed, true});
            r.offset       = 0;
            r.protection   = 0;
            r.memory_type  = 0;
            r.is_direct    = false;
            r.is_flexible  = false;
            r.is_reserved  = true;
            r.is_committed = false;
            std::memset(r.name, 0, sizeof(r.name));
            std::strncpy(r.name, "reserved", sizeof(r.name) - 1);
            updated.push_back(std::move(r));
        } else {
            slices.push_back({r.start, r.end, r.alloc_base, r.is_committed, false});
            if (r.alloc_base != 0) {
                candidate_release_bases.insert(r.alloc_base);
            }
        }
    }

    m_regions = std::move(updated);
    coalesce_regions_locked();

    // Détermine les alloc_base qui ne sont plus référencés nulle part dans m_regions
    std::unordered_set<uintptr_t> remaining_bases;
    for (const auto& r : m_regions) {
        if (r.alloc_base != 0) remaining_bases.insert(r.alloc_base);
    }

    std::unordered_set<uintptr_t> fully_freed_bases;
    for (uintptr_t b : candidate_release_bases) {
        if (remaining_bases.count(b) == 0) {
            fully_freed_bases.insert(b);
            m_reserved_alloc_bases.erase(b);
        }
    }

    bool ok = true;
#ifdef _WIN32
    for (uintptr_t b : fully_freed_bases) {
        if (VirtualFree(reinterpret_cast<LPVOID>(b), 0, MEM_RELEASE) == 0) {
            ok = false;
        }
    }
    for (const auto& s : slices) {
        if (s.alloc_base != 0 && fully_freed_bases.count(s.alloc_base) != 0) continue;
        if (s.is_committed) {
            if (VirtualFree(reinterpret_cast<LPVOID>(s.start), s.end - s.start, MEM_DECOMMIT) == 0) {
                ok = false;
            }
        }
    }
#else
    for (const auto& s : slices) {
        size_t sz = s.end - s.start;
        if (s.decommit_to_reserved) {
            void* p = mmap(reinterpret_cast<void*>(s.start), sz, PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (p == MAP_FAILED) ok = false;
        } else {
            if (munmap(reinterpret_cast<void*>(s.start), sz) != 0) ok = false;
        }
    }
#endif

    return ok;
}

int VirtualMemoryManager::map_direct_memory(void** in_out_addr, size_t len, MemoryProtection prot, int32_t flags,
                                            uint64_t direct_offset, size_t alignment, const char* name) {
    if (!in_out_addr || len == 0) return SCE_ERR_EINVAL;
    if (alignment != 0 && !is_power_of_two(alignment)) return SCE_ERR_EINVAL;
    if ((direct_offset & (PAGE_SIZE - 1)) != 0) return SCE_ERR_EINVAL;

    size_t aligned_len = align_up_page(len);
    if (aligned_len == 0 || aligned_len > UINT64_MAX - direct_offset) return SCE_ERR_EINVAL;

    uint64_t phys_end = direct_offset + aligned_len;
    bool fixed = (flags & SCE_MAP_FIXED) != 0;

    std::lock_guard<std::mutex> lock(m_mutex);

    // Vérifie que toute la plage physique [direct_offset, phys_end) appartient à m_direct_blocks
    auto it = std::upper_bound(m_direct_blocks.begin(), m_direct_blocks.end(), direct_offset,
        [](uint64_t val, const DirectMemoryBlock& b) { return val < b.start; });
    if (it == m_direct_blocks.begin()) return SCE_ERR_EINVAL;
    --it;
    if (direct_offset < it->start || direct_offset >= it->end) return SCE_ERR_EINVAL;

    int32_t mem_type = it->memory_type;
    uint64_t cursor = direct_offset;
    while (it != m_direct_blocks.end() && cursor < phys_end) {
        if (it->start > cursor) return SCE_ERR_EINVAL;
        cursor = std::max(cursor, std::min(it->end, phys_end));
        ++it;
    }
    if (cursor < phys_end) return SCE_ERR_EINVAL;

    uintptr_t preferred = reinterpret_cast<uintptr_t>(*in_out_addr);
    void* mapped = allocate_aligned_locked(preferred, aligned_len, alignment, prot, fixed,
                                           static_cast<int64_t>(direct_offset), mem_type,
                                           /*is_direct=*/true, /*is_flexible=*/false, name);
    if (!mapped) return SCE_ERR_ENOMEM;

    *in_out_addr = mapped;
    return 0;
}

int VirtualMemoryManager::map_flexible_memory(void** in_out_addr, size_t len, MemoryProtection prot,
                                              int32_t flags, const char* name) {
    if (!in_out_addr || len == 0) return SCE_ERR_EINVAL;

    bool fixed = (flags & SCE_MAP_FIXED) != 0;
    uintptr_t preferred = reinterpret_cast<uintptr_t>(*in_out_addr);

    if (!fixed && preferred != 0) {
        // Sanitize le hint : ignore les adresses hors de l'espace utilisateur PS4,
        // non alignées sur une page ou qui résulteraient en un dépassement.
        size_t aligned_len = align_up_page(len);
        bool hint_valid = aligned_len != 0 &&
                          preferred >= PS4_USER_ADDR_MIN &&
                          preferred <= PS4_USER_ADDR_MAX &&
                          (preferred & (PAGE_SIZE - 1)) == 0 &&
                          preferred <= PS4_USER_ADDR_MAX - (aligned_len - 1);
        if (!hint_valid) {
            LOG_DEBUG(MEMORY, "map_flexible_memory: hint 0x%llX invalide (len=0x%llX) - ignore",
                      static_cast<unsigned long long>(preferred),
                      static_cast<unsigned long long>(len));
            preferred = 0;
        }
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    void* mapped = allocate_aligned_locked(preferred, len, PAGE_SIZE, prot, fixed,
                                           0, static_cast<int32_t>(OrbisMemoryType::WbOnion),
                                           /*is_direct=*/false, /*is_flexible=*/true, name);
    if (!mapped) return SCE_ERR_ENOMEM;

    *in_out_addr = mapped;
    return 0;
}

void VirtualMemoryManager::set_region_name(uintptr_t addr, size_t size, const char* name) {
    if (!name || size == 0 || size > UINTPTR_MAX - addr) return;

    uintptr_t range_start = align_down_page(addr);
    uintptr_t range_end = align_up_page(addr + size);
    if (range_end == 0 || range_end <= range_start) return;

    std::lock_guard<std::mutex> lock(m_mutex);
    split_regions_at_locked(range_start);
    split_regions_at_locked(range_end);

    auto it = std::lower_bound(m_regions.begin(), m_regions.end(), range_start,
        [](const VirtualRegion& r, uintptr_t s) { return r.start < s; });
    while (it != m_regions.end() && it->start < range_end) {
        if (!it->is_reserved && it->is_committed) {
            std::memset(it->name, 0, sizeof(it->name));
            std::strncpy(it->name, name, sizeof(it->name) - 1);
            it->name[sizeof(it->name) - 1] = '\0';
        }
        ++it;
    }
    coalesce_regions_locked();

    LOG_DEBUG(MEMORY, "set_region_name addr=0x%llX size=0x%llX name=\"%s\"",
              static_cast<unsigned long long>(range_start),
              static_cast<unsigned long long>(range_end - range_start), name);
}

bool VirtualMemoryManager::query_virtual(uintptr_t addr, int flags, SceKernelVirtualQueryInfo* out_info) {
    if (!out_info) return false;
    std::memset(out_info, 0, sizeof(SceKernelVirtualQueryInfo));

    std::lock_guard<std::mutex> lock(m_mutex);
    const VirtualRegion* found = nullptr;

    auto it = std::upper_bound(m_regions.begin(), m_regions.end(), addr,
        [](uintptr_t a, const VirtualRegion& r) { return a < r.start; });

    // 1. Vérifie d'abord la région contenant addr (valide pour exact et FIND_NEXT, y compris reservee)
    if (it != m_regions.begin()) {
        auto prev = std::prev(it);
        if (addr >= prev->start && addr < prev->end && (prev->is_committed || prev->is_reserved)) {
            found = &(*prev);
        }
    }

    // 2. Si FIND_NEXT (bit 0) et aucune région suivie ne contient addr, cherche la suivante
    if (!found && (flags & 1)) {
        while (it != m_regions.end() && !it->is_committed && !it->is_reserved) {
            ++it;
        }
        if (it != m_regions.end()) {
            found = &(*it);
        }
    }

#ifdef _WIN32
    if (!found) {
        MEMORY_BASIC_INFORMATION mbi{};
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

size_t VirtualMemoryManager::get_flexible_memory_used() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_flexible_used;
}

size_t VirtualMemoryManager::get_available_flexible_memory() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return (m_flexible_limit > m_flexible_used) ? (m_flexible_limit - m_flexible_used) : 0;
}

void VirtualMemoryManager::set_flexible_memory_limit(size_t limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_flexible_limit = limit;
}

int VirtualMemoryManager::allocate_direct_memory(uint64_t search_start, uint64_t search_end,
                                                 size_t length, size_t alignment, int32_t type, uint64_t* out_addr) {
    if (length == 0 || !out_addr) return SCE_ERR_EINVAL;
    if (alignment != 0 && !is_power_of_two(alignment)) return SCE_ERR_EINVAL;

    size_t align = (alignment < PAGE_SIZE) ? PAGE_SIZE : alignment;
    size_t len_aligned = align_up_page(length);
    if (len_aligned == 0) return SCE_ERR_EINVAL;

    uint64_t end = (search_end == 0 || search_end > TOTAL_DIRECT_MEMORY) ? TOTAL_DIRECT_MEMORY : search_end;
    if (search_start >= end) return SCE_ERR_EINVAL;

    uint64_t start = align_up(search_start, align);
    if (start == 0 && search_start > 0) return SCE_ERR_ENOMEM;

    std::lock_guard<std::mutex> lock(m_mutex);
    uint64_t candidate = start;
    for (const auto& blk : m_direct_blocks) {
        if (blk.start >= end) break;
        if (len_aligned <= blk.start && candidate <= blk.start - len_aligned) break;
        if (candidate < blk.end) {
            candidate = align_up(blk.end, align);
            if (candidate == 0) return SCE_ERR_ENOMEM;
        }
    }

    if (len_aligned > end || candidate > end - len_aligned) return SCE_ERR_ENOMEM;

    auto ins_it = std::lower_bound(m_direct_blocks.begin(), m_direct_blocks.end(), candidate,
        [](const DirectMemoryBlock& b, uint64_t val) { return b.start < val; });
    m_direct_blocks.insert(ins_it, {candidate, candidate + len_aligned, type});

    *out_addr = candidate;
    LOG_DEBUG(MEMORY, "alloc_direct phys=0x%llX size=0x%llX align=0x%llX type=%s(%d)",
              static_cast<unsigned long long>(candidate),
              static_cast<unsigned long long>(len_aligned),
              static_cast<unsigned long long>(align),
              memory_type_name(type), type);
    return 0;
}

int VirtualMemoryManager::release_direct_memory(uint64_t start, size_t length) {
    if (length == 0) return 0;
    if (length > UINT64_MAX - start) return SCE_ERR_EINVAL;

    uint64_t rel_start = align_down_page(start);
    uint64_t rel_end = align_up_page(start + length);
    if (rel_end == 0 || rel_end <= rel_start) return SCE_ERR_EINVAL;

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

    // Démappe les projections virtuelles qui pointaient sur cette plage physique
    std::vector<std::pair<uintptr_t, size_t>> to_unmap;
    for (const auto& r : m_regions) {
        if (!r.is_direct || !r.is_committed || r.offset < 0) continue;
        uint64_t r_phys_start = static_cast<uint64_t>(r.offset);
        uint64_t r_len = r.end - r.start;
        if (r_len > UINT64_MAX - r_phys_start) continue;
        uint64_t r_phys_end = r_phys_start + r_len;

        uint64_t ov_start = std::max(r_phys_start, rel_start);
        uint64_t ov_end = std::min(r_phys_end, rel_end);
        if (ov_start < ov_end) {
            uintptr_t v_start = r.start + static_cast<uintptr_t>(ov_start - r_phys_start);
            size_t v_len = static_cast<size_t>(ov_end - ov_start);
            to_unmap.emplace_back(v_start, v_len);
        }
    }
    for (const auto& slice : to_unmap) {
        free_locked(slice.first, slice.second);
    }

    LOG_DEBUG(MEMORY, "release_direct start=0x%llX size=0x%llX unmapped_slices=%zu",
              static_cast<unsigned long long>(rel_start),
              static_cast<unsigned long long>(rel_end - rel_start),
              to_unmap.size());
    return 0;
}

int VirtualMemoryManager::query_direct_memory(uint64_t offset, int flags, SceKernelDirectMemoryQueryInfo* out_info) {
    if (!out_info) return SCE_ERR_EINVAL;
    std::memset(out_info, 0, sizeof(SceKernelDirectMemoryQueryInfo));

    std::lock_guard<std::mutex> lock(m_mutex);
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
    return SCE_ERR_EACCES;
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
    return m_regions;
}

std::string VirtualMemoryManager::dump_maps_text() const {
    const auto regs = snapshot_regions();
    std::string out;
    out.reserve(regs.size() * 112);
    char line[256];
    for (const auto& r : regs) {
        const std::string pstr = OrbisNames::decode_prot_flags(static_cast<uint32_t>(r.protection));
        std::snprintf(line, sizeof(line),
                      "0x%016llX-0x%016llX  size=0x%08llX  prot=%-12s  type=%-9s(%d)  off=0x%llX  %s%s%s  %s\n",
                      static_cast<unsigned long long>(r.start),
                      static_cast<unsigned long long>(r.end),
                      static_cast<unsigned long long>(r.end - r.start),
                      pstr.c_str(),
                      memory_type_name(r.memory_type),
                      r.memory_type,
                      static_cast<unsigned long long>(r.offset),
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
    if (addr == 0 || size == 0 || size > UINTPTR_MAX - addr) return false;
    const uintptr_t a = align_down_page(addr);
    const size_t sz = align_up_page((addr + size) - a);
    if (sz == 0 || sz > UINTPTR_MAX - a) return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    m_watchpoints.emplace_back(a, a + sz);
    apply_watchpoints_in_range_locked(a, a + sz);

    LOG_INFO(MEMORY, "Watchpoint installe sur 0x%llX-0x%llX",
             static_cast<unsigned long long>(a), static_cast<unsigned long long>(a + sz));
    return true;
}

bool VirtualMemoryManager::remove_watchpoint(uintptr_t addr, size_t size) {
    if (addr == 0 || size == 0 || size > UINTPTR_MAX - addr) return false;
    const uintptr_t a = align_down_page(addr);
    const size_t sz = align_up_page((addr + size) - a);
    if (sz == 0 || sz > UINTPTR_MAX - a) return false;
    const uintptr_t end = a + sz;

    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::pair<uintptr_t, uintptr_t>> remaining;
    remaining.reserve(m_watchpoints.size());
    bool removed = false;

    for (const auto& wp : m_watchpoints) {
        if (wp.second <= a || wp.first >= end) {
            remaining.push_back(wp);
        } else {
            removed = true;
            if (wp.first < a) remaining.emplace_back(wp.first, a);
            if (wp.second > end) remaining.emplace_back(end, wp.second);
        }
    }
    if (!removed) return false;

    m_watchpoints = std::move(remaining);
    restore_os_protection_in_range_locked(a, end);
    apply_watchpoints_in_range_locked(a, end);
    return true;
}

bool VirtualMemoryManager::rearm_watchpoint(uintptr_t addr) {
    if (addr == 0) return false;
    const uintptr_t page = align_down_page(addr);
    std::lock_guard<std::mutex> lock(m_mutex);
    bool covered = false;
    for (const auto& wp : m_watchpoints) {
        if (page >= wp.first && page < wp.second) {
            covered = true;
            break;
        }
    }
    if (!covered) return false;
    apply_watchpoints_in_range_locked(page, page + PAGE_SIZE);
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
