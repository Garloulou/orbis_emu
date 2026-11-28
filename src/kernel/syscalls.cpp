// =========================================================================
// SyscallManager : table des symboles HLE, trampolines, resolution des NID
// et stubs pour les appels non resolus.
//
// Les implementations des librairies PS4 sont dans src/kernel/hle/ :
//   kernel_*.cpp  -> libkernel (fichiers, memoire, threads, sync, temps...)
//   sce_*.cpp     -> librairies Sce* (VideoOut, Gnm, Pad, Audio, ...)
// =========================================================================

#include "kernel/hle/hle_internal.h"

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
    std::lock_guard<std::mutex> lock(g_unresolved_mutex);
    if (a0 < g_unresolved_names.size() && !g_unresolved_logged[a0]) {
        g_unresolved_logged[a0] = true;
        std::cout << "[HLE - Appel Non Resolu] " << g_unresolved_names[a0]
                  << " | RSI=0x" << std::hex << a1
                  << " RDX=0x" << a2
                  << " RCX=0x" << a3 << std::dec << "\n";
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

void SyscallManager::register_symbol(const std::string& name, uint64_t nid, uintptr_t host_func_ptr) {
    uintptr_t callable_ptr = create_trampoline(host_func_ptr);
    std::lock_guard<std::mutex> lock(m_sym_mutex);
    m_named_symbols[name] = callable_ptr;

    uint64_t effective_nid = nid;
    if (effective_nid == 0 && name.find('#') == std::string::npos) {
        effective_nid = Loader::compute_ps4_nid(name);
    }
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
