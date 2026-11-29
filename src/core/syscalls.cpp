// =========================================================================
// SyscallManager : table des symboles HLE, trampolines, resolution des NID
// et stubs pour les appels non resolus.
//
// Les implementations des librairies PS4 sont dans src/kernel/hle/ :
//   kernel_*.cpp  -> libkernel (fichiers, memoire, threads, sync, temps...)
//   sce_*.cpp     -> librairies Sce* (VideoOut, Gnm, Pad, Audio, ...)
// =========================================================================

#include "hle/hle_internal.h"
#include "common/log.h"
#include "common/names.h"
#include "loader/loader.h"
#include <deque>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Kernel {

SyscallManager* SyscallManager::s_instance = nullptr;

void SyscallManager::set_module_loader(Loader::ElfLoader* loader) {
    m_loader = loader;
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
    const uint64_t caller = reinterpret_cast<uint64_t>(__builtin_return_address(0));
    const char* caller_mod = "unknown";
    uint64_t caller_off = caller;
    if (SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
        if (const auto* m = SyscallManager::instance()->get_module_loader()->find_module_by_addr(caller)) {
            caller_mod = m->name.c_str();
            caller_off = caller - m->base_address;
        }
    }
    std::lock_guard<std::mutex> lock(g_unresolved_mutex);
    if (a0 < g_unresolved_names.size()) {
        const std::string& sym = g_unresolved_names[a0];
        OrbisLog::log_unresolved_import("HLE", 0, sym.c_str(), caller_mod, caller_off);
        OrbisLog::log_unimplemented("HLE_STUB", sym.c_str(), caller_mod);
        if (!g_unresolved_logged[a0]) {
            g_unresolved_logged[a0] = true;
            bool is_critical = (sym.find("Memory") != std::string::npos ||
                                sym.find("Direct") != std::string::npos ||
                                sym.find("Virtual") != std::string::npos ||
                                sym.find("Flexible") != std::string::npos ||
                                sym.find("mprotect") != std::string::npos ||
                                sym.find("mmap") != std::string::npos ||
                                sym.find("munmap") != std::string::npos);
            if (is_critical) {
                LOG_ERROR(IMPORTS, "STUB CRITIQUE MEMOIRE: %s (caller=%s+0x%llX, RSI=0x%llX, RDX=0x%llX, RCX=0x%llX)",
                          sym.c_str(), caller_mod, static_cast<unsigned long long>(caller_off),
                          static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
                          static_cast<unsigned long long>(a3));
            } else {
                LOG_WARN(IMPORTS, "Appel non resolu: %s (caller=%s+0x%llX, RSI=0x%llX, RDX=0x%llX, RCX=0x%llX)",
                         sym.c_str(), caller_mod, static_cast<unsigned long long>(caller_off),
                         static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
                         static_cast<unsigned long long>(a3));
            }
        }
    }
    return 0; // SCE_OK
}


uintptr_t SyscallManager::create_unresolved_stub(const std::string& name) {
    // Verrou tenu pendant toute la creation : resolve() peut etre appele en parallele par
    // plusieurs threads invites (sceKernelDlsym / chargement de PRX a l'execution) et
    // m_trampoline_offset n'etait pas protege.
    static std::unordered_map<std::string, uintptr_t> s_stub_cache;
    std::lock_guard<std::mutex> lock(g_unresolved_mutex);

    // Un seul stub par nom (avant : un nouveau stub de 64 octets a chaque resolution,
    // ce qui pouvait epuiser le pool de 256 Ko sur les gros jeux).
    auto cached = s_stub_cache.find(name);
    if (cached != s_stub_cache.end()) return cached->second;

    uint64_t id = g_unresolved_names.size();
    g_unresolved_names.push_back(name);
    g_unresolved_logged.push_back(false);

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
    s_stub_cache[name] = reinterpret_cast<uintptr_t>(code);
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

struct HleTraceEntry {
    std::string name;
    uint64_t    nid = 0;
};
static std::mutex g_hle_trace_mtx;
static std::deque<HleTraceEntry> g_hle_trace_entries;

static void SYSV_ABI hle_trace_enter(const HleTraceEntry* ent, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t caller_rip) {
    if (!ent) return;
    OrbisLog::set_thread_last_hle("HLE", ent->name.c_str());
    if (OrbisLog::should_log(OrbisLog::Comp::HLE, OrbisLog::Level::TRACE)) {
        const char* cmod = "?";
        uint64_t coff = caller_rip;
        if (SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
            if (const auto* m = SyscallManager::instance()->get_module_loader()->find_module_by_addr(caller_rip)) {
                cmod = m->name.c_str();
                coff = caller_rip - m->base_address;
            }
        }
        LOG_TRACE(HLE, "%s(0x%llX, 0x%llX, 0x%llX) [NID=0x%016llX caller=%s+0x%llX]",
                  ent->name.c_str(),
                  static_cast<unsigned long long>(a0),
                  static_cast<unsigned long long>(a1),
                  static_cast<unsigned long long>(a2),
                  static_cast<unsigned long long>(ent->nid),
                  cmod, static_cast<unsigned long long>(coff));
    }
}

uintptr_t SyscallManager::create_hle_trace_trampoline(const std::string& name, uint64_t nid, uintptr_t host_func_ptr) {
    uintptr_t base_target = create_trampoline(host_func_ptr);
    if (!OrbisLog::should_log(OrbisLog::Comp::HLE, OrbisLog::Level::TRACE) &&
        !OrbisLog::config().log_everything) {
        return base_target;
    }
    std::lock_guard<std::mutex> lk(g_hle_trace_mtx);
    if (!m_trampoline_page || (m_trampoline_offset + 96) > TRAMPOLINE_POOL_SIZE) {
        return base_target;
    }
    g_hle_trace_entries.push_back({name, nid});
    const uintptr_t ent_addr = reinterpret_cast<uintptr_t>(&g_hle_trace_entries.back());
    const uintptr_t hook_addr = reinterpret_cast<uintptr_t>(&hle_trace_enter);

    uint8_t* code = m_trampoline_page + m_trampoline_offset;
    m_trampoline_offset += 96;

    uint8_t thunk[96];
    std::memset(thunk, 0x90, sizeof(thunk));
    size_t i = 0;
    thunk[i++] = 0x57; // push rdi
    thunk[i++] = 0x56; // push rsi
    thunk[i++] = 0x52; // push rdx
    thunk[i++] = 0x51; // push rcx
    thunk[i++] = 0x41; thunk[i++] = 0x50; // push r8
    thunk[i++] = 0x41; thunk[i++] = 0x51; // push r9
    thunk[i++] = 0x41; thunk[i++] = 0x52; // push r10
    thunk[i++] = 0x41; thunk[i++] = 0x53; // push r11
    thunk[i++] = 0x48; thunk[i++] = 0x83; thunk[i++] = 0xEC; thunk[i++] = 0x08; // sub rsp, 8

    // mov rdi, ent_addr
    thunk[i++] = 0x48; thunk[i++] = 0xBF;
    std::memcpy(&thunk[i], &ent_addr, 8); i += 8;
    // mov rsi, [rsp+64] (orig rdi)
    thunk[i++] = 0x48; thunk[i++] = 0x8B; thunk[i++] = 0x74; thunk[i++] = 0x24; thunk[i++] = 0x40;
    // mov rdx, [rsp+56] (orig rsi)
    thunk[i++] = 0x48; thunk[i++] = 0x8B; thunk[i++] = 0x54; thunk[i++] = 0x24; thunk[i++] = 0x38;
    // mov rcx, [rsp+48] (orig rdx)
    thunk[i++] = 0x48; thunk[i++] = 0x8B; thunk[i++] = 0x4C; thunk[i++] = 0x24; thunk[i++] = 0x30;
    // mov r8, [rsp+72] (caller retaddr)
    thunk[i++] = 0x4C; thunk[i++] = 0x8B; thunk[i++] = 0x44; thunk[i++] = 0x24; thunk[i++] = 0x48;
    // mov rax, hook_addr
    thunk[i++] = 0x48; thunk[i++] = 0xB8;
    std::memcpy(&thunk[i], &hook_addr, 8); i += 8;
    // call rax
    thunk[i++] = 0xFF; thunk[i++] = 0xD0;

    thunk[i++] = 0x48; thunk[i++] = 0x83; thunk[i++] = 0xC4; thunk[i++] = 0x08; // add rsp, 8
    thunk[i++] = 0x41; thunk[i++] = 0x5B; // pop r11
    thunk[i++] = 0x41; thunk[i++] = 0x5A; // pop r10
    thunk[i++] = 0x41; thunk[i++] = 0x59; // pop r9
    thunk[i++] = 0x41; thunk[i++] = 0x58; // pop r8
    thunk[i++] = 0x59; // pop rcx
    thunk[i++] = 0x5A; // pop rdx
    thunk[i++] = 0x5E; // pop rsi
    thunk[i++] = 0x5F; // pop rdi
    // mov rax, base_target; jmp rax
    thunk[i++] = 0x48; thunk[i++] = 0xB8;
    std::memcpy(&thunk[i], &base_target, 8); i += 8;
    thunk[i++] = 0xFF; thunk[i++] = 0xE0;

    std::memcpy(code, thunk, sizeof(thunk));
    return reinterpret_cast<uintptr_t>(code);
}

std::string SyscallManager::format_guest_callstack(uint64_t rip, uint64_t rbp, uint64_t rsp, int max_frames) {
    std::string out;
    auto fmt_addr = [&](uint64_t addr, int idx) {
        char line[256];
        const char* mname = "unknown";
        uint64_t moff = addr;
        if (s_instance && s_instance->get_module_loader()) {
            if (const auto* m = s_instance->get_module_loader()->find_module_by_addr(addr)) {
                mname = m->name.c_str();
                moff = addr - m->base_address;
            }
        }
        std::snprintf(line, sizeof(line), "  #%02d 0x%016llX (%s+0x%llX)\n",
                      idx, static_cast<unsigned long long>(addr), mname, static_cast<unsigned long long>(moff));
        out += line;
    };

    fmt_addr(rip, 0);
    int frame = 1;
#ifdef _WIN32
    auto readable_qword = [](uint64_t addr, uint64_t& val) -> bool {
        if (addr < 0x10000 || (addr & 7)) return false;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi))) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
        val = *reinterpret_cast<const uint64_t*>(addr);
        return true;
    };

    // Unwind RBP chain
    uint64_t cur_rbp = rbp;
    while (frame < max_frames && cur_rbp != 0) {
        uint64_t next_rbp = 0, ret_addr = 0;
        if (!readable_qword(cur_rbp, next_rbp) || !readable_qword(cur_rbp + 8, ret_addr)) break;
        if (ret_addr < 0x10000) break;
        fmt_addr(ret_addr, frame++);
        if (next_rbp <= cur_rbp) break;
        cur_rbp = next_rbp;
    }

    // Fallback scan de pile si RBP chain courte
    if (frame <= 2 && rsp >= 0x10000 && s_instance && s_instance->get_module_loader()) {
        for (int i = 0; i < 64 && frame < max_frames; ++i) {
            uint64_t val = 0;
            if (!readable_qword(rsp + static_cast<uint64_t>(i) * 8, val)) break;
            if (s_instance->get_module_loader()->find_module_by_addr(val)) {
                fmt_addr(val, frame++);
            }
        }
    }
#else
    (void)rbp; (void)rsp; (void)max_frames;
#endif
    return out;
}

void SyscallManager::register_symbol(const std::string& name, uint64_t nid, uintptr_t host_func_ptr) {
    uint64_t effective_nid = nid;
    if (effective_nid == 0 && name.find('#') == std::string::npos) {
        effective_nid = Loader::compute_ps4_nid(name);
    }
    if (effective_nid != 0) {
        OrbisNames::register_nid_name(effective_nid, name.c_str());
    }
    uintptr_t callable_ptr = create_hle_trace_trampoline(name, effective_nid, host_func_ptr);
    std::lock_guard<std::mutex> lock(m_sym_mutex);
    m_named_symbols[name] = callable_ptr;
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


// Ordre d'enregistrement : pour un meme nom, le dernier enregistre gagne.
void SyscallManager::register_default_hle() {
    register_kernel_process(*this);
    register_kernel_libc(*this);
    register_kernel_libc_ext(*this);
    register_kernel_tls(*this);
    register_kernel_vfs(*this);
    register_kernel_memory(*this);
    register_kernel_exception(*this);
    register_kernel_pthread(*this);
    register_kernel_pthread_sync(*this);
    register_kernel_sema(*this);
    register_kernel_eventflag(*this);
    register_kernel_equeue(*this);
    register_kernel_time(*this);
}

void SyscallManager::register_sce_libraries() {
    register_sce_sysmodule(*this);
    register_sce_systemservice(*this);
    register_sce_userservice(*this);
    register_sce_rtc(*this);
    register_sce_savedata(*this);
    register_sce_playgo(*this);
    register_sce_videoout(*this);
    register_sce_gnmdriver(*this);
    register_sce_pad(*this);
    register_sce_audio(*this);
    register_sce_net(*this);
    register_sce_np(*this);
    register_sce_dialog(*this);
    register_sce_font(*this);
    register_sce_fiber(*this);
    register_sce_videodec(*this);
    register_sce_vr(*this);
    register_sce_misc(*this);
    register_sce_system_ext(*this);
    register_sce_np_ext(*this);
    register_sce_net_ext(*this);
    register_sce_media_ext(*this);
    register_sce_nptoolkit(*this);
    register_sce_stubfix(*this); // en dernier : remplace les anciens stubs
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
        // Uniquement si le nom COMMENCE par "0x" : un NID base64 (ex: "k0xQ...#L#L")
        // peut contenir "0x" au milieu et etait alors lie a une fonction au hasard.
        size_t hex_pos = (name.rfind("0x", 0) == 0) ? 0 : std::string::npos;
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
