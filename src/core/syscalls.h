#pragma once

#include "core/memory.h"
#include <string>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <cstdint>

#if defined(__GNUC__) || defined(__clang__)
#define SYSV_ABI __attribute__((sysv_abi))
#else
#define SYSV_ABI
#endif

namespace Loader {
class ElfLoader;
}

namespace Kernel {

extern uintptr_t g_main_tcb_addr;
extern thread_local uintptr_t t_tcb_addr;
extern thread_local int t_errno;

void set_current_fs_base(uintptr_t addr);
uintptr_t get_current_fs_base();
void restore_current_tcb_fs();

// Installe des hooks de debug sur le code invité (runner GameMaker).
void install_guest_debug_hooks();

struct TlsModuleTemplate {
    uint32_t  module_id     = 0;
    uintptr_t image_addr    = 0;
    size_t    filesz        = 0;
    size_t    memsz         = 0;
    size_t    align         = 16;
    intptr_t  static_offset = 0; // offset negatif sous %fs:0 (Variant II)
};

class SyscallManager {
public:
    explicit SyscallManager(VirtualMemoryManager& vm);
    ~SyscallManager();

    SyscallManager(const SyscallManager&) = delete;
    SyscallManager& operator=(const SyscallManager&) = delete;

    // Enregistrement de symboles par nom et NID (Numeric ID)
    void register_symbol(const std::string& name, uint64_t nid, uintptr_t host_func_ptr);
    void register_data_symbol(const std::string& name, uint64_t nid, void* host_data_ptr);
    void register_prx_symbol(const std::string& name, uint64_t nid, uintptr_t prx_vaddr);

    // Resolution d'un symbole par son nom ou son NID
    uintptr_t resolve(const std::string& name, bool* out_resolved = nullptr);
    uintptr_t resolve_nid(uint64_t nid);

    void set_game_root(const std::string& path);
    const std::string& get_game_root() const;
    void set_module_loader(Loader::ElfLoader* loader);
    Loader::ElfLoader* get_module_loader() const { return m_loader; }

    // TLS DTV gestion
    uint32_t register_tls_module(uintptr_t image_addr, size_t filesz, size_t memsz, size_t align);
    static intptr_t get_tls_static_offset(uint32_t mod_id);
    static void* resolve_tls_addr(uint64_t mod_id, uint64_t offset);
    static uintptr_t allocate_thread_tcb(VirtualMemoryManager& vm);
    static void free_thread_tcb(VirtualMemoryManager& vm, uintptr_t tcb_addr);
    static void set_main_thread_stack(void* low, size_t size);

    static SyscallManager* instance() { return s_instance; }
    VirtualMemoryManager& vm() { return m_vm; }

    // Helpers pour le sous-systeme d'evenements (Equeue)
    static void trigger_equeue_event(int32_t eq_handle, uint64_t ident, int16_t filter, int64_t data, void* udata);

    // Unwind call stack guest (RBP chain + stack scan) pour les logs/crash
    static std::string format_guest_callstack(uint64_t rip, uint64_t rbp, uint64_t rsp, int max_frames = 16);

private:
    void register_default_hle();
    void register_sce_libraries();
    uintptr_t create_trampoline(uintptr_t host_func_ptr);
    uintptr_t create_hle_trace_trampoline(const std::string& name, uint64_t nid, uintptr_t host_func_ptr);
    uintptr_t create_unresolved_stub(const std::string& name);

    static SyscallManager* s_instance;

    VirtualMemoryManager& m_vm;
    Loader::ElfLoader*    m_loader = nullptr;

    std::mutex m_sym_mutex;
    std::unordered_map<std::string, uintptr_t> m_named_symbols;
    std::unordered_map<uint64_t, uintptr_t>    m_nid_symbols;
    std::unordered_map<uint64_t, uintptr_t>    m_prx_symbols;

    // Pool de trampolines / stubs (512 Ko)
    static constexpr size_t TRAMPOLINE_POOL_SIZE = 512 * 1024;
    uint8_t* m_trampoline_page   = nullptr;
    size_t   m_trampoline_offset = 0;
};

} // namespace Kernel
