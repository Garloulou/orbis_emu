#pragma once

#include "loader/elf.h"
#include "core/memory.h"
#include <string>
#include <vector>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace Kernel {
class SyscallManager;
}

namespace Loader {

struct LoadedModule {
    int         id = -1;
    std::string name;
    std::string filepath;

    std::vector<uint8_t>    file_buffer;
    std::vector<Elf64_Phdr> phdrs;
    std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>> self_segments;
    std::vector<uint8_t>    dynlib_data;

    bool      is_self           = false;
    bool      is_prx            = false;
    bool      relocated         = false;
    bool      initialized       = false;
    uintptr_t elf_header_offset = 0;
    uintptr_t base_address      = 0;
    // Decalage a ajouter aux adresses virtuelles ELF (p_vaddr, r_offset, st_value, d_ptr...).
    // = base_address - min_vaddr. Vaut base_address pour les PRX / eboot a vaddr 0, mais
    // differe pour les executables ET_SCE_EXEC lies a une adresse absolue (ex: 0x400000).
    uintptr_t load_bias         = 0;
    uintptr_t entry_point       = 0;
    size_t    total_size        = 0;
    uintptr_t proc_param_addr   = 0;
    uintptr_t module_param_addr = 0;

    // Initializers / Finalizers
    uintptr_t init_addr          = 0;
    uintptr_t fini_addr          = 0;
    uintptr_t preinit_array_addr = 0;
    size_t    preinit_array_sz   = 0;
    uintptr_t init_array_addr    = 0;
    size_t    init_array_sz      = 0;
    uintptr_t module_start_addr  = 0;
    uintptr_t module_stop_addr   = 0;

    // TLS info (PT_TLS)
    uint32_t  tls_index      = 0;
    uintptr_t tls_image_addr = 0;
    size_t    tls_filesz     = 0;
    size_t    tls_memsz      = 0;
    size_t    tls_align      = 16;

    // Dynamic linking tables
    uintptr_t rela_addr      = 0;
    size_t    rela_size      = 0;
    size_t    rela_ent       = sizeof(Elf64_Rela);
    uintptr_t jmprel_addr    = 0;
    size_t    jmprel_size    = 0;
    uintptr_t symtab_addr    = 0;
    uintptr_t strtab_addr    = 0;
    size_t    strtab_size    = 0;

    std::vector<std::string>              needed_modules;
    std::unordered_map<uint64_t, uintptr_t> exports; // NID -> vaddr
};

class ElfLoader {
public:
    explicit ElfLoader(Kernel::VirtualMemoryManager& vm);
    ~ElfLoader();

    ElfLoader(const ElfLoader&) = delete;
    ElfLoader& operator=(const ElfLoader&) = delete;

    void set_game_root(const std::string& root) { m_game_root = root; }
    bool load(const std::string& filepath);
    bool apply_relocations(Kernel::SyscallManager& syscalls);
    bool initialize_modules(Kernel::SyscallManager& syscalls, int argc, char** argv, char** envp);

    // Chargement dynamique a l'execution (sceKernelLoadStartModule / sceKernelDlsym)
    int load_prx_runtime(const std::string& name_or_path, Kernel::SyscallManager& syscalls, size_t argc = 0, const void* argv = nullptr);
    uintptr_t dlsym(int module_id, const std::string& symbol_name) const;
    const LoadedModule* get_module(int id) const;
    const LoadedModule* find_module_by_addr(uintptr_t addr) const;
    std::vector<int> get_module_ids() const;

    uintptr_t get_entry_point() const;
    uintptr_t get_base_address() const;
    uintptr_t get_proc_param_address() const;
    size_t    get_total_size() const;
    const Elf64_Phdr* get_phdr_table() const;
    uint16_t  get_phnum() const;
    uint16_t  get_phentsize() const { return sizeof(Elf64_Phdr); }
    void      print_info() const;

private:
    LoadedModule* load_single_file(const std::string& filepath, bool as_prx);
    void discover_and_load_dependencies(LoadedModule& mod, std::unordered_set<std::string>& visited);
    std::string resolve_prx_path(const std::string& needed_name) const;
    bool parse_dynamic_section(LoadedModule& mod);
    void collect_exports(LoadedModule& mod, Kernel::SyscallManager& syscalls);
    bool relocate_module(LoadedModule& mod, Kernel::SyscallManager& syscalls);
    bool process_rela_table(LoadedModule& mod, uintptr_t table_addr, size_t table_size, Kernel::SyscallManager& syscalls, size_t& resolved_count, size_t& unresolved_count);
    void run_module_initializers(LoadedModule& mod, int argc, char** argv, char** envp, size_t mod_argc, const void* mod_argv);

    Kernel::VirtualMemoryManager& m_vm;
    std::string m_game_root;
    std::vector<std::unique_ptr<LoadedModule>> m_modules;
    std::vector<int> m_prx_init_order;
    std::unordered_map<std::string, int> m_modules_by_name;
    std::unordered_map<uint64_t, uint32_t> m_symbol_tls_index; // NID -> tls_index du module exportateur
    uintptr_t m_next_prx_base = 0x10000000ULL;
};

} // namespace Loader
