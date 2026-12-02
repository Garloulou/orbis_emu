#include "loader/loader.h"
#include "loader/nid.h"
#include "common/log.h"
#include "common/names.h"
#include "core/syscalls.h"
#include "common/emu_config.h"
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <iostream>
#include <iomanip>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <unordered_set>
#include <cctype>

namespace fs = std::filesystem;

namespace Loader {

static std::string canonical_mod_key(const std::string& name) {
    std::string base = name;
    size_t slash = base.find_last_of("\\/");
    if (slash != std::string::npos) {
        base = base.substr(slash + 1);
    }
    std::string low = base;
    for (char& c : low) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (low.size() > 5 && low.substr(low.size() - 5) == ".sprx") {
        low.resize(low.size() - 5);
    } else if (low.size() > 4 && low.substr(low.size() - 4) == ".prx") {
        low.resize(low.size() - 4);
    }
    if (low.size() > 4 && low.substr(low.size() - 4) == "-prx") {
        low.resize(low.size() - 4);
    } else if (low.size() > 7 && low.substr(low.size() - 7) == "-module") {
        low.resize(low.size() - 7);
    }
    if (low == "libscefreetypefull" || low == "libscefreetype") {
        low = "libscefreetypeot";
    }
    return low;
}

// -------------------------------------------------------------------------
// Modules systeme PS4 (optionnel) : .sprx DECHIFFRES du firmware, places dans un
// dossier (par defaut <exe>/sys_modules). Active par "sysmodules = 1" dans
// orbis_emu.ini ou ORBIS_SYSMODULES=1. Les modules charges remplacent le HLE
// (les exports PRX sont prioritaires a la resolution des symboles).
// Les librairies qui parlent au materiel / au noyau restent toujours en HLE.
// -------------------------------------------------------------------------
struct SysModuleIndex {
    bool enabled = false;
    std::string dir;
    std::unordered_map<std::string, std::string> files; // cle canonique -> chemin
    std::unordered_set<std::string> deny;
    bool all_mode = false;                  // sysmodules_mode = all : tout sauf la liste noire
    std::unordered_set<std::string> allow;  // mode "recommended" : seulement ces modules
};

// Toujours en HLE : noyau, GPU, video, audio materiel, entrees, reseau, services systeme
static const char* const kAlwaysHleModules[] = {
    "libkernel", "libkernel_sys", "libkernel_web", "libkernel_exe", "libscegnmdriver",
    "libscegnmdriver_padebug", "libscevideoout", "libsceaudioout", "libscepad", "libsceuserservice",
    "libscesystemservice", "libscesysmodule", "libsceajm", "libscevideodec", "libscevideodec2",
    "libsceavplayer", "libscenet", "libscenetctl", "libscehttp", "libscessl", "libscenpmanager",
    "libscenpcommon", "libscenpwebapi", "libscenptoolkit2", "libscenpcppwebapi",
    "libscesavedata", "libscesavedatadialog", "libscecommondialog",
    "libscemsgdialog", "libsceerrordialog", "libsceplaygo", "libscelibcinternal",
    "libscevrtracker", "libscecamera", "libscemove", "libsceaudioin"};

static bool is_always_hle_module(const std::string& key) {
    for (const char* d : kAlwaysHleModules) {
        if (key == d) return true;
    }
    return false;
}

static const SysModuleIndex& sysmodule_index() {
    static SysModuleIndex idx = [] {
        SysModuleIndex s;
        auto& cfg = Kernel::EmuConfig::instance();
        s.enabled = cfg.get_bool("sysmodules", false);
        s.dir = cfg.get("sysmodules_dir", (fs::path(cfg.exe_dir()) / "sys_modules").string());
        if (!s.enabled) return s;
        for (const char* d : kAlwaysHleModules) s.deny.insert(d);
        // Mode par defaut "recommended" : uniquement des librairies autonomes (calcul pur), qui ne
        // dialoguent pas avec les services systeme de la PS4 (IPC / ulobjmgr / mbus / regmgr...).
        // Teste sur le firmware 11.00 : charger tout le reste fait planter des jeux (ex : P4D).
        s.all_mode = cfg.get("sysmodules_mode", "recommended") == "all";
        static const char* kRecommended[] = {
            "libscengs2", "libsceult", "libscejson", "libscejson2", "libscecescs", "libscefont",
            "libscefontft", "libscefreetypeot", "libscefreetype", "libscefreetypeol", "libscefreetypeoptbm",
            "libscejpegdec", "libscejpegenc", "libscepngdec", "libscepngenc", "libscesha1", "libscemd5",
            "libscexml", "libscezlib",
            // Codecs, parseurs d'images et polices : calcul pur, sans service systeme
            "libsceaudiodeccpu", "libsceaudiodeccpuddp", "libsceaudiodeccpudtshdlbr",
            "libsceaudiodeccpuhevag", "libsceaudiodeccpum4aac", "libsceat9enc", "libscem4aacenc",
            "libsceopusceltdec", "libsceopusceltenc", "libsceopusdec", "libsceopussilkenc",
            "libscefontgs", "libscefreetypehinter", "libscefreetypeoptol", "libscefreetypesubfunc",
            "libscejpegparser", "libscepngparser", "libscegifparser", "libsceimageutil",
            "libscesrcutl", "libscerandom",
            // Fournis par le jeu dans sce_module en general ; sinon (ex : Soul Hackers 2, Unity/IL2CPP)
            // le jeu compte sur ceux du firmware. La version du jeu reste prioritaire (cherchee avant).
            "libc", "libscefios2"};
        for (const char* a : kRecommended) s.allow.insert(a);
        for (const auto& d : cfg.get_list("sysmodules_deny")) { s.deny.insert(canonical_mod_key(d)); s.allow.erase(canonical_mod_key(d)); }
        for (const auto& a : cfg.get_list("sysmodules_allow")) { s.deny.erase(canonical_mod_key(a)); s.allow.insert(canonical_mod_key(a)); }
        // sysmodules_only : liste exacte (tests / depannage)
        const auto only = cfg.get_list("sysmodules_only");
        if (!only.empty()) { s.allow.clear(); s.all_mode = false; for (const auto& a : only) s.allow.insert(canonical_mod_key(a)); }        std::error_code ec;
        if (!fs::is_directory(s.dir, ec)) {
            std::cout << "[SysModules] Active, mais dossier introuvable : " << s.dir << "\n";
            return s;
        }
        for (const auto& e : fs::directory_iterator(s.dir, ec)) {
            if (!e.is_regular_file(ec)) continue;
            const std::string name = e.path().filename().string();
            std::string low = name;
            for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (low.size() < 5 || (low.substr(low.size() - 5) != ".sprx" && low.substr(low.size() - 4) != ".prx")) continue;
            s.files[canonical_mod_key(name)] = e.path().string();
        }
        std::cout << "[SysModules] " << s.files.size() << " module(s) disponible(s) dans " << s.dir << "\n";
        return s;
    }();
    return idx;
}

ElfLoader::ElfLoader(Kernel::VirtualMemoryManager& vm)
    : m_vm(vm) {}

ElfLoader::~ElfLoader() = default;

uintptr_t ElfLoader::get_entry_point() const {
    return m_modules.empty() ? 0 : m_modules[0]->entry_point;
}

uintptr_t ElfLoader::get_base_address() const {
    return m_modules.empty() ? 0 : m_modules[0]->base_address;
}

uintptr_t ElfLoader::get_proc_param_address() const {
    return m_modules.empty() ? 0 : m_modules[0]->proc_param_addr;
}

size_t ElfLoader::get_total_size() const {
    return m_modules.empty() ? 0 : m_modules[0]->total_size;
}

const Elf64_Phdr* ElfLoader::get_phdr_table() const {
    return (m_modules.empty() || m_modules[0]->phdrs.empty()) ? nullptr : m_modules[0]->phdrs.data();
}

uint16_t ElfLoader::get_phnum() const {
    return m_modules.empty() ? 0 : static_cast<uint16_t>(m_modules[0]->phdrs.size());
}

const LoadedModule* ElfLoader::get_module(int id) const {
    if (id < 0 || static_cast<size_t>(id) >= m_modules.size()) return nullptr;
    return m_modules[id].get();
}

const LoadedModule* ElfLoader::find_module_by_addr(uintptr_t addr) const {
    for (const auto& m : m_modules) {
        if (addr >= m->base_address && addr < (m->base_address + m->total_size)) {
            return m.get();
        }
    }
    return nullptr;
}

std::vector<int> ElfLoader::get_module_ids() const {
    std::vector<int> ids;
    ids.reserve(m_modules.size());
    for (const auto& m : m_modules) {
        ids.push_back(m->id);
    }
    return ids;
}

void ElfLoader::print_info() const {
    if (m_modules.empty()) return;
    const auto& main_mod = *m_modules[0];
    std::cout << "[ELF Loader] Informations binaire PS4 :\n";
    std::cout << "  - Format detecte : " << (main_mod.is_self ? "PS4 SELF (Signed ELF / eboot.bin)" : "ELF64 Standard") << "\n";
    std::cout << "  - Base virtuelle : 0x" << std::hex << main_mod.base_address << std::dec << "\n";
    std::cout << "  - Point d'entree : 0x" << std::hex << main_mod.entry_point << std::dec << "\n";
    std::cout << "  - Taille totale  : " << (main_mod.total_size / 1024) << " Ko\n";
    if (m_modules.size() > 1) {
        std::cout << "  - Modules PRX    : " << (m_modules.size() - 1) << " charges\n";
    }
}

std::string ElfLoader::resolve_prx_path(const std::string& needed_name) const {
    if (m_game_root.empty() || needed_name.empty()) return "";

    std::string rel = needed_name;
    if (rel.rfind("/app0/", 0) == 0) {
        rel = rel.substr(6);
        fs::path direct = fs::path(m_game_root) / rel;
        if (fs::exists(direct) && fs::is_regular_file(direct)) return direct.string();
    }

    std::string fname = needed_name;
    size_t slash = fname.find_last_of("\\/");
    if (slash != std::string::npos) {
        fname = fname.substr(slash + 1);
    }

    if (is_always_hle_module(canonical_mod_key(fname))) {
        return "";
    }

    std::vector<std::string> candidates = { fname };
    if (fname.size() <= 4 || fname.substr(fname.size() - 4) != ".prx") {
        candidates.push_back(fname + ".prx");
    }

    std::vector<fs::path> search_dirs = {
        fs::path(m_game_root) / "sce_module",
        fs::path(m_game_root) / "Media" / "Modules",
        fs::path(m_game_root)
    };

    std::error_code ec;
    for (const auto& dir : search_dirs) {
        for (const auto& cand : candidates) {
            fs::path p = dir / cand;
            if (fs::exists(p, ec) && fs::is_regular_file(p, ec)) {
                return p.string();
            }
        }
    }

    // Modules systeme du firmware (optionnel)
    const auto& sm = sysmodule_index();
    if (sm.enabled) {
        const std::string key = canonical_mod_key(fname);
        auto it = sm.files.find(key);
        if (it != sm.files.end()) {
            if (sm.deny.count(key) || (!sm.all_mode && !sm.allow.count(key))) {
                std::cout << "[SysModules] " << fname << " ignore (reste en HLE)\n";
            } else {
                std::cout << "[SysModules] Chargement LLE : " << it->second << "\n";
                return it->second;
            }
        }
    }
    return "";
}

LoadedModule* ElfLoader::load_single_file(const std::string& filepath, bool as_prx) {
    std::ifstream file(filepath, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        std::cerr << "[ELF Loader] Erreur : Impossible d'ouvrir le fichier : " << filepath << "\n";
        return nullptr;
    }

    std::streamsize file_size = file.tellg();
    file.seekg(0, std::ios::beg);

    if (file_size < static_cast<std::streamsize>(sizeof(Elf64_Ehdr))) {
        std::cerr << "[ELF Loader] Erreur : Fichier trop petit : " << filepath << "\n";
        return nullptr;
    }

    auto mod = std::make_unique<LoadedModule>();
    mod->id       = static_cast<int>(m_modules.size());
    mod->filepath = filepath;
    mod->name     = fs::path(filepath).filename().string();
    mod->is_prx   = as_prx;
    mod->file_buffer.resize(static_cast<size_t>(file_size));

    if (!file.read(reinterpret_cast<char*>(mod->file_buffer.data()), file_size)) {
        std::cerr << "[ELF Loader] Erreur : Echec de lecture du fichier : " << filepath << "\n";
        return nullptr;
    }

    uint32_t first_magic = *reinterpret_cast<const uint32_t*>(mod->file_buffer.data());
    if (first_magic == SELF_MAGIC) {
        mod->is_self = true;
        if (!as_prx) {
            std::cout << "[ELF Loader] Format Sony PS4 SELF (Signed ELF / eboot.bin) detecte.\n";
        }
        if (mod->file_buffer.size() < sizeof(SelfHeader)) return nullptr;

        const auto* self_hdr = reinterpret_cast<const SelfHeader*>(mod->file_buffer.data());
        size_t entries_offset = sizeof(SelfHeader);
        size_t entries_size = self_hdr->num_entries * sizeof(SelfEntry);
        if (mod->file_buffer.size() < entries_offset + entries_size) return nullptr;

        const auto* self_entries = reinterpret_cast<const SelfEntry*>(mod->file_buffer.data() + entries_offset);
        for (uint16_t i = 0; i < self_hdr->num_entries; ++i) {
            uint64_t props = self_entries[i].props;
            uint32_t phdr_idx = static_cast<uint32_t>((props >> 20) & 0xFFF);
            if ((props & 0x800) != 0 || (props & 0x2000) != 0) {
                mod->self_segments[phdr_idx] = { self_entries[i].offset, self_entries[i].file_size };
            }
        }
        mod->elf_header_offset = entries_offset + entries_size;
    } else {
        mod->is_self = false;
        mod->elf_header_offset = 0;
    }

    if (mod->file_buffer.size() < mod->elf_header_offset + sizeof(Elf64_Ehdr)) return nullptr;
    const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(mod->file_buffer.data() + mod->elf_header_offset);

    if (ehdr->e_ident[EI_MAG0] != ELFMAG0 || ehdr->e_ident[EI_MAG1] != ELFMAG1 ||
        ehdr->e_ident[EI_MAG2] != ELFMAG2 || ehdr->e_ident[EI_MAG3] != ELFMAG3) {
        std::cerr << "[ELF Loader] Erreur : Magic ELF invalide dans " << mod->name << ".\n";
        return nullptr;
    }

    if (ehdr->e_ident[EI_CLASS] != ELFCLASS64 || ehdr->e_ident[EI_DATA] != ELFDATA2LSB || ehdr->e_machine != EM_X86_64) {
        std::cerr << "[ELF Loader] Erreur : Format ELF64/x86-64 invalide dans " << mod->name << ".\n";
        return nullptr;
    }

    bool is_relocatable = (ehdr->e_type == ET_DYN || ehdr->e_type == ET_SCE_EXEC ||
                           ehdr->e_type == ET_SCE_RELEXEC || ehdr->e_type == ET_SCE_DYNEXEC);
    if (ehdr->e_type == ET_SCE_RELEXEC || ehdr->e_type == ET_DYN) {
        mod->is_prx = as_prx || (mod->id > 0);
    }

    if (!mod->is_prx) {
        std::cout << "[ELF Loader] En-tete ELF64 valide detecte pour PS4 / Orbis OS (Type: 0x"
                  << std::hex << ehdr->e_type << std::dec << ").\n";
    }

    const auto* phdr_table = reinterpret_cast<const Elf64_Phdr*>(
        mod->file_buffer.data() + mod->elf_header_offset + ehdr->e_phoff
    );
    mod->phdrs.assign(phdr_table, phdr_table + ehdr->e_phnum);

    uintptr_t min_vaddr = UINT64_MAX;
    uintptr_t max_vaddr = 0;
    bool has_load_segment = false;

    for (const auto& phdr : mod->phdrs) {
        if (phdr.p_type == PT_LOAD || phdr.p_type == PT_SCE_RELRO) {
            has_load_segment = true;
            min_vaddr = std::min(min_vaddr, static_cast<uintptr_t>(phdr.p_vaddr));
            max_vaddr = std::max(max_vaddr, static_cast<uintptr_t>(phdr.p_vaddr + phdr.p_memsz));
        }
    }

    if (!has_load_segment) {
        std::cerr << "[ELF Loader] Erreur : Aucun segment PT_LOAD dans " << mod->name << ".\n";
        return nullptr;
    }

    min_vaddr = Kernel::VirtualMemoryManager::align_down(min_vaddr);
    max_vaddr = Kernel::VirtualMemoryManager::align_up(max_vaddr);
    mod->total_size = max_vaddr - min_vaddr;

    uintptr_t preferred_base = min_vaddr;
    if (mod->is_prx) {
        preferred_base = m_next_prx_base;
    } else if (is_relocatable) {
        preferred_base = 0x0000000000400000ULL;
    }

    void* allocated_memory = m_vm.allocate(preferred_base, mod->total_size, Kernel::MemoryProtection::ReadWriteExecute);
    if (!allocated_memory) {
        std::cerr << "[ELF Loader] Erreur : Echec d'allocation memoire virtuelle pour " << mod->name << ".\n";
        return nullptr;
    }

    mod->base_address = reinterpret_cast<uintptr_t>(allocated_memory);
    mod->load_bias = is_relocatable ? (mod->base_address - min_vaddr) : 0;
    m_vm.set_region_name(mod->base_address, mod->total_size, mod->name.c_str());

    if (mod->is_prx) {
        m_next_prx_base = Kernel::VirtualMemoryManager::align_up(mod->base_address + mod->total_size + 0x100000ULL, 0x100000ULL);
    }

    std::cout << "[ELF Loader] Module [" << mod->id << "] " << mod->name << " alloue a 0x"
              << std::hex << mod->base_address << " (" << std::dec << (mod->total_size / 1024) << " Ko)\n";

    // Chargement des segments en memoire virtuelle
    for (Elf64_Half i = 0; i < ehdr->e_phnum; ++i) {
        const auto& phdr = mod->phdrs[i];

        if (phdr.p_type == PT_LOAD || phdr.p_type == PT_SCE_RELRO) {
            uintptr_t dest_addr = is_relocatable ? (mod->load_bias + phdr.p_vaddr) : phdr.p_vaddr;
            uint64_t src_offset = phdr.p_offset;
            uint64_t src_filesz = phdr.p_filesz;

            if (mod->is_self) {
                auto it = mod->self_segments.find(i);
                if (it != mod->self_segments.end()) {
                    src_offset = it->second.first;
                    src_filesz = it->second.second;
                }
            }

            if (src_filesz > 0 && src_offset + src_filesz <= mod->file_buffer.size()) {
                std::memcpy(reinterpret_cast<void*>(dest_addr), mod->file_buffer.data() + src_offset, src_filesz);
            }
            if (phdr.p_memsz > src_filesz) {
                std::memset(reinterpret_cast<void*>(dest_addr + src_filesz), 0, phdr.p_memsz - src_filesz);
            }
            LOG_DEBUG(LOADER, "%s seg[%u] type=0x%X vaddr=0x%llX filesz=0x%llX memsz=0x%llX flags=0x%X",
                      mod->name.c_str(), i, phdr.p_type, static_cast<unsigned long long>(dest_addr),
                      static_cast<unsigned long long>(src_filesz), static_cast<unsigned long long>(phdr.p_memsz),
                      phdr.p_flags);
        } else if (phdr.p_type == PT_SCE_DYNLIBDATA) {
            uint64_t src_offset = phdr.p_offset;
            uint64_t src_filesz = phdr.p_filesz;

            if (mod->is_self) {
                auto it = mod->self_segments.find(i);
                if (it != mod->self_segments.end()) {
                    src_offset = it->second.first;
                    src_filesz = it->second.second;
                }
            }

            if (src_filesz > 0 && src_offset + src_filesz <= mod->file_buffer.size()) {
                mod->dynlib_data.assign(
                    mod->file_buffer.data() + src_offset,
                    mod->file_buffer.data() + src_offset + src_filesz
                );
            }
            LOG_DEBUG(LOADER, "%s dynlibdata off=0x%llX size=0x%llX",
                      mod->name.c_str(), static_cast<unsigned long long>(src_offset),
                      static_cast<unsigned long long>(src_filesz));
        } else if (phdr.p_type == PT_TLS) {
            mod->tls_image_addr = is_relocatable ? (mod->load_bias + phdr.p_vaddr) : phdr.p_vaddr;
            mod->tls_filesz     = phdr.p_filesz;
            mod->tls_memsz      = phdr.p_memsz;
            mod->tls_align      = phdr.p_align ? phdr.p_align : 16;
            LOG_DEBUG(LOADER, "%s PT_TLS img=0x%llX filesz=0x%llX memsz=0x%llX align=%llu",
                      mod->name.c_str(), static_cast<unsigned long long>(mod->tls_image_addr),
                      static_cast<unsigned long long>(mod->tls_filesz),
                      static_cast<unsigned long long>(mod->tls_memsz),
                      static_cast<unsigned long long>(mod->tls_align));
        } else if (phdr.p_type == PT_SCE_PROCPARAM) {
            mod->proc_param_addr = is_relocatable ? (mod->load_bias + phdr.p_vaddr) : phdr.p_vaddr;
            const auto* proc_param = reinterpret_cast<const SceProcessParam*>(mod->proc_param_addr);
            if (proc_param->size >= sizeof(SceProcessParam)) {
                std::cout << "[ELF Loader] Segment PT_SCE_PROCPARAM detecte. SDK Version: 0x"
                          << std::hex << proc_param->sdk_version << std::dec << "\n";
            }
        } else if (phdr.p_type == PT_SCE_MODULE_PARAM) {
            mod->module_param_addr = is_relocatable ? (mod->load_bias + phdr.p_vaddr) : phdr.p_vaddr;
        }
    }

    mod->entry_point = is_relocatable ? (mod->load_bias + ehdr->e_entry) : ehdr->e_entry;
    parse_dynamic_section(*mod);

    std::string key = canonical_mod_key(mod->name);
    m_modules_by_name[key] = mod->id;

    LoadedModule* raw_ptr = mod.get();
    m_modules.push_back(std::move(mod));
    return raw_ptr;
}

void ElfLoader::discover_and_load_dependencies(LoadedModule& mod, std::unordered_set<std::string>& visited) {
    for (const auto& dep : mod.needed_modules) {
        std::string key = canonical_mod_key(dep);
        if (key.empty() || visited.count(key)) continue;
        visited.insert(key);

        if (m_modules_by_name.count(key)) {
            continue;
        }

        std::string prx_path = resolve_prx_path(dep);
        if (prx_path.empty()) continue;

        LoadedModule* child = load_single_file(prx_path, true);
        if (child) {
            int child_id = child->id;
            discover_and_load_dependencies(*child, visited);
            m_prx_init_order.push_back(child_id);
        }
    }
}

bool ElfLoader::load(const std::string& filepath) {
    if (m_game_root.empty()) {
        size_t last_slash = filepath.find_last_of("\\/");
        m_game_root = (last_slash != std::string::npos) ? filepath.substr(0, last_slash) : ".";
    }

    LoadedModule* main_mod = load_single_file(filepath, false);
    if (!main_mod) return false;

    std::unordered_set<std::string> visited;
    visited.insert(canonical_mod_key(main_mod->name));
    discover_and_load_dependencies(*main_mod, visited);

    // S'assurer que libc est initialise en tout premier parmi les PRX (malgre les dependances circulaires libc <-> libSceFios2)
    auto it_libc = std::find_if(m_prx_init_order.begin(), m_prx_init_order.end(), [&](int id) {
        return canonical_mod_key(m_modules[id]->name) == "libc";
    });
    if (it_libc != m_prx_init_order.end() && it_libc != m_prx_init_order.begin()) {
        int libc_id = *it_libc;
        m_prx_init_order.erase(it_libc);
        m_prx_init_order.insert(m_prx_init_order.begin(), libc_id);
    }

    return true;
}

bool ElfLoader::parse_dynamic_section(LoadedModule& mod) {
    const Elf64_Phdr* dynamic_phdr = nullptr;
    const Elf64_Phdr* dynlib_phdr = nullptr;

    for (const auto& ph : mod.phdrs) {
        if (ph.p_type == PT_DYNAMIC) dynamic_phdr = &ph;
        else if (ph.p_type == PT_SCE_DYNLIBDATA) dynlib_phdr = &ph;
    }

    if (!dynamic_phdr) return false;

    const Elf64_Dyn* dyn_entries = nullptr;
    size_t count = dynamic_phdr->p_filesz / sizeof(Elf64_Dyn);

    if (dynlib_phdr && !mod.dynlib_data.empty() &&
        dynamic_phdr->p_offset >= dynlib_phdr->p_offset &&
        (dynamic_phdr->p_offset + dynamic_phdr->p_filesz) <= (dynlib_phdr->p_offset + dynlib_phdr->p_filesz)) {
        size_t offset_in_dynlib = dynamic_phdr->p_offset - dynlib_phdr->p_offset;
        dyn_entries = reinterpret_cast<const Elf64_Dyn*>(mod.dynlib_data.data() + offset_in_dynlib);
    } else {
        dyn_entries = reinterpret_cast<const Elf64_Dyn*>(mod.load_bias + dynamic_phdr->p_vaddr);
    }

    if (!dyn_entries) return false;

    auto resolve_dl_ptr = [&](uint64_t val) -> uintptr_t {
        if (!mod.dynlib_data.empty() && val < mod.dynlib_data.size()) {
            return reinterpret_cast<uintptr_t>(mod.dynlib_data.data() + val);
        }
        return mod.load_bias + val;
    };

    // Passe 1 : adresses des tables
    for (size_t i = 0; i < count; ++i) {
        const auto& dyn = dyn_entries[i];
        if (dyn.d_tag == DT_NULL) break;

        switch (dyn.d_tag) {
            case DT_RELA:            mod.rela_addr = mod.load_bias + dyn.d_un.d_ptr; break;
            case DT_RELASZ:          mod.rela_size = dyn.d_un.d_val; break;
            case DT_RELAENT:         mod.rela_ent = dyn.d_un.d_val; break;
            case DT_SCE_RELA:        mod.rela_addr = resolve_dl_ptr(dyn.d_un.d_ptr); break;
            case DT_SCE_RELASZ:      mod.rela_size = dyn.d_un.d_val; break;
            case DT_SCE_RELAENT:     mod.rela_ent = dyn.d_un.d_val; break;

            case DT_JMPREL:          mod.jmprel_addr = mod.load_bias + dyn.d_un.d_ptr; break;
            case DT_PLTRELSZ:        mod.jmprel_size = dyn.d_un.d_val; break;
            case DT_SCE_JMPREL:      mod.jmprel_addr = resolve_dl_ptr(dyn.d_un.d_ptr); break;
            case DT_SCE_PLTRELSZ:    mod.jmprel_size = dyn.d_un.d_val; break;

            case DT_SYMTAB:          mod.symtab_addr = mod.load_bias + dyn.d_un.d_ptr; break;
            case DT_SCE_SYMTAB:      mod.symtab_addr = resolve_dl_ptr(dyn.d_un.d_ptr); break;

            case DT_STRTAB:          mod.strtab_addr = mod.load_bias + dyn.d_un.d_ptr; break;
            case DT_SCE_STRTAB:      mod.strtab_addr = resolve_dl_ptr(dyn.d_un.d_ptr); break;

            case DT_STRSZ:
            case DT_SCE_STRSZ:       mod.strtab_size = dyn.d_un.d_val; break;

            // DT_INIT = 0 est valide sur PS4 : la fonction est au debut du module (ex : Il2CppUserAssemblies.prx
            // de Soul Hackers 2). Avant, un DT_INIT nul etait ignore -> IL2CPP jamais initialise.
            case DT_INIT:            mod.init_addr = mod.load_bias + dyn.d_un.d_ptr; break;
            case DT_FINI:            if (dyn.d_un.d_ptr) mod.fini_addr = mod.load_bias + dyn.d_un.d_ptr; break;
            case DT_INIT_ARRAY:      if (dyn.d_un.d_ptr) mod.init_array_addr = mod.load_bias + dyn.d_un.d_ptr; break;
            case DT_INIT_ARRAYSZ:    mod.init_array_sz = dyn.d_un.d_val; break;
            case DT_PREINIT_ARRAY:   if (dyn.d_un.d_ptr) mod.preinit_array_addr = mod.load_bias + dyn.d_un.d_ptr; break;
            case DT_PREINIT_ARRAYSZ: mod.preinit_array_sz = dyn.d_un.d_val; break;
            default: break;
        }
    }

    // Passe 2 : dependances (DT_NEEDED / DT_SCE_NEEDED_MODULE)
    const char* strtab = reinterpret_cast<const char*>(mod.strtab_addr);
    if (strtab) {
        for (size_t i = 0; i < count; ++i) {
            const auto& dyn = dyn_entries[i];
            if (dyn.d_tag == DT_NULL) break;

            if (dyn.d_tag == DT_NEEDED) {
                uint64_t off = dyn.d_un.d_val;
                if (mod.strtab_size == 0 || off < mod.strtab_size) {
                    mod.needed_modules.emplace_back(strtab + off);
                }
            } else if (dyn.d_tag == DT_SCE_NEEDED_MODULE) {
                uint32_t off = static_cast<uint32_t>(dyn.d_un.d_val & 0xFFFFFFFFULL);
                if (mod.strtab_size == 0 || off < mod.strtab_size) {
                    mod.needed_modules.emplace_back(strtab + off);
                }
            }
        }
    }

    return true;
}

void ElfLoader::collect_exports(LoadedModule& mod, Kernel::SyscallManager& syscalls) {
    if (!mod.symtab_addr || !mod.strtab_addr) return;

    // Calculer la taille de symtab via la table dynlib si possible
    size_t sym_count = 0;
    const Elf64_Phdr* dynamic_phdr = nullptr;
    const Elf64_Phdr* dynlib_phdr = nullptr;
    for (const auto& ph : mod.phdrs) {
        if (ph.p_type == PT_DYNAMIC) dynamic_phdr = &ph;
        else if (ph.p_type == PT_SCE_DYNLIBDATA) dynlib_phdr = &ph;
    }

    if (dynamic_phdr) {
        const Elf64_Dyn* dyn_entries = nullptr;
        size_t count = dynamic_phdr->p_filesz / sizeof(Elf64_Dyn);
        if (dynlib_phdr && !mod.dynlib_data.empty() &&
            dynamic_phdr->p_offset >= dynlib_phdr->p_offset &&
            (dynamic_phdr->p_offset + dynamic_phdr->p_filesz) <= (dynlib_phdr->p_offset + dynlib_phdr->p_filesz)) {
            dyn_entries = reinterpret_cast<const Elf64_Dyn*>(mod.dynlib_data.data() + (dynamic_phdr->p_offset - dynlib_phdr->p_offset));
        } else {
            dyn_entries = reinterpret_cast<const Elf64_Dyn*>(mod.load_bias + dynamic_phdr->p_vaddr);
        }
        if (dyn_entries) {
            for (size_t i = 0; i < count; ++i) {
                if (dyn_entries[i].d_tag == DT_NULL) break;
                if (dyn_entries[i].d_tag == DT_SCE_SYMTABSZ) {
                    sym_count = dyn_entries[i].d_un.d_val / sizeof(Elf64_Sym);
                    break;
                }
            }
        }
    }

    if (sym_count == 0) return;

    static const uint64_t NID_MODULE_START = compute_ps4_nid("module_start");
    static const uint64_t NID_MODULE_STOP  = compute_ps4_nid("module_stop");

    const auto* symtab = reinterpret_cast<const Elf64_Sym*>(mod.symtab_addr);
    const char* strtab = reinterpret_cast<const char*>(mod.strtab_addr);

    for (size_t i = 0; i < sym_count; ++i) {
        const auto& sym = symtab[i];
        if (sym.st_shndx == 0 || sym.st_name == 0) continue;

        const char* sym_name = strtab + sym.st_name;
        uintptr_t vaddr = mod.load_bias + sym.st_value;
        uint64_t nid = decode_ps4_b64_nid(sym_name);
        if (nid == 0) nid = compute_ps4_nid(sym_name);

        mod.exports[nid] = vaddr;

        if (nid == NID_MODULE_START) {
            mod.module_start_addr = vaddr;
        } else if (nid == NID_MODULE_STOP) {
            mod.module_stop_addr = vaddr;
        } else {
            if (mod.tls_index) {
                m_symbol_tls_index[nid] = mod.tls_index;
            }
            syscalls.register_prx_symbol(sym_name, nid, vaddr);
        }
    }
}

bool ElfLoader::process_rela_table(LoadedModule& mod, uintptr_t table_addr, size_t table_size,
                                     Kernel::SyscallManager& syscalls, size_t& resolved_count, size_t& unresolved_count) {
    if (!table_addr || table_size == 0) return true;

    const auto* rela_entries = reinterpret_cast<const Elf64_Rela*>(table_addr);
    size_t count = table_size / sizeof(Elf64_Rela);

    const auto* symtab = reinterpret_cast<const Elf64_Sym*>(mod.symtab_addr);
    const char* strtab = reinterpret_cast<const char*>(mod.strtab_addr);

    for (size_t i = 0; i < count; ++i) {
        const auto& rela = rela_entries[i];
        Elf64_Word type = ELF64_R_TYPE(rela.r_info);
        Elf64_Word sym_idx = ELF64_R_SYM(rela.r_info);

        uintptr_t target_patch_addr = mod.load_bias + rela.r_offset;

        switch (type) {
            case R_X86_64_NONE:
                break;

            case R_X86_64_RELATIVE: {
                uint64_t val = mod.load_bias + rela.r_addend;
                *reinterpret_cast<uint64_t*>(target_patch_addr) = val;
                break;
            }

            case R_X86_64_GLOB_DAT:
            case R_X86_64_JUMP_SLOT: {
                if (symtab && sym_idx > 0) {
                    const auto& sym = symtab[sym_idx];
                    if (sym.st_shndx != 0) {
                        const uintptr_t val = mod.load_bias + sym.st_value;
                        *reinterpret_cast<uint64_t*>(target_patch_addr) = val;
                        LOG_TRACE(LOADER, "%s rela[%llu] GLOB/JMP internal sym=%s -> 0x%llX",
                                  mod.name.c_str(), static_cast<unsigned long long>(i), strtab ? (strtab + sym.st_name) : "?",
                                  static_cast<unsigned long long>(val));
                        resolved_count++;
                    } else if (strtab) {
                        const char* sym_name = strtab + sym.st_name;
                        const bool is_weak = (ELF64_ST_BIND(sym.st_info) == STB_WEAK);
                        bool is_resolved = false;
                        uintptr_t resolved_addr = syscalls.resolve(sym_name, &is_resolved);
                        if (!is_resolved && is_weak) {
                            *reinterpret_cast<uint64_t*>(target_patch_addr) = 0;
                            resolved_count++;
                        } else {
                            *reinterpret_cast<uint64_t*>(target_patch_addr) = resolved_addr;
                            if (is_resolved) {
                                LOG_TRACE(MODULES, "%s import %s -> 0x%llX",
                                          mod.name.c_str(), sym_name, static_cast<unsigned long long>(resolved_addr));
                                resolved_count++;
                            } else {
                                OrbisLog::log_unresolved_import(mod.name.c_str(), 0, sym_name, mod.name.c_str(), rela.r_offset);
                                LOG_WARN(IMPORTS, "Stub import %s -> %s (r_offset=0x%llX)",
                                         mod.name.c_str(), sym_name, static_cast<unsigned long long>(rela.r_offset));
                                unresolved_count++;
                            }
                        }
                    }
                }
                break;
            }

            case R_X86_64_64: {
                if (symtab && sym_idx > 0) {
                    const auto& sym = symtab[sym_idx];
                    if (sym.st_shndx != 0) {
                        uint64_t val = mod.load_bias + sym.st_value + rela.r_addend;
                        *reinterpret_cast<uint64_t*>(target_patch_addr) = val;
                        resolved_count++;
                    } else if (strtab) {
                        const char* sym_name = strtab + sym.st_name;
                        const bool is_weak = (ELF64_ST_BIND(sym.st_info) == STB_WEAK);
                        bool is_resolved = false;
                        uintptr_t resolved_addr = syscalls.resolve(sym_name, &is_resolved);
                        if (!is_resolved && is_weak) {
                            *reinterpret_cast<uint64_t*>(target_patch_addr) = 0;
                            resolved_count++;
                        } else {
                            // Ne pas ajouter r_addend sur un trampoline de stub non resolu (sinon saut hors du stub)
                            uint64_t val = is_resolved ? (resolved_addr + rela.r_addend) : resolved_addr;
                            *reinterpret_cast<uint64_t*>(target_patch_addr) = val;
                            if (is_resolved) {
                                LOG_TRACE(MODULES, "%s import64 %s -> 0x%llX",
                                          mod.name.c_str(), sym_name, static_cast<unsigned long long>(val));
                                resolved_count++;
                            } else {
                                OrbisLog::log_unresolved_import(mod.name.c_str(), 0, sym_name, mod.name.c_str(), rela.r_offset);
                                LOG_WARN(IMPORTS, "Stub import64 %s -> %s (r_offset=0x%llX)",
                                         mod.name.c_str(), sym_name, static_cast<unsigned long long>(rela.r_offset));
                                unresolved_count++;
                            }
                        }
                    }
                }
                break;
            }

            case R_X86_64_PC32: {
                if (symtab && sym_idx > 0) {
                    const auto& sym = symtab[sym_idx];
                    uintptr_t sym_addr = 0;
                    if (sym.st_shndx != 0) {
                        sym_addr = mod.load_bias + sym.st_value;
                    } else if (strtab) {
                        bool is_resolved = false;
                        uintptr_t addr = syscalls.resolve(strtab + sym.st_name, &is_resolved);
                        sym_addr = (!is_resolved && ELF64_ST_BIND(sym.st_info) == STB_WEAK) ? 0 : addr;
                    }
                    int64_t val = static_cast<int64_t>(sym_addr) + rela.r_addend - static_cast<int64_t>(target_patch_addr);
                    *reinterpret_cast<int32_t*>(target_patch_addr) = static_cast<int32_t>(val);
                }
                break;
            }

            case R_X86_64_DTPMOD64: {
                uint32_t tls_id = mod.tls_index ? mod.tls_index : 1;
                if (symtab && sym_idx > 0 && symtab[sym_idx].st_shndx == 0 && strtab) {
                    const char* sym_name = strtab + symtab[sym_idx].st_name;
                    uint64_t nid = decode_ps4_b64_nid(sym_name);
                    if (nid == 0) nid = compute_ps4_nid(sym_name);
                    auto it_tls = m_symbol_tls_index.find(nid);
                    if (it_tls != m_symbol_tls_index.end() && it_tls->second != 0) {
                        tls_id = it_tls->second;
                    }
                }
                *reinterpret_cast<uint64_t*>(target_patch_addr) = tls_id;
                break;
            }

            case R_X86_64_DTPOFF64: {
                uint64_t sym_val = (symtab && sym_idx > 0) ? symtab[sym_idx].st_value : 0;
                *reinterpret_cast<int64_t*>(target_patch_addr) = static_cast<int64_t>(sym_val) + rela.r_addend;
                break;
            }

            case R_X86_64_TPOFF64: {
                uint64_t sym_val = (symtab && sym_idx > 0) ? symtab[sym_idx].st_value : 0;
                uint32_t tls_id = mod.tls_index ? mod.tls_index : 1;
                if (symtab && sym_idx > 0 && symtab[sym_idx].st_shndx == 0 && strtab) {
                    const char* sym_name = strtab + symtab[sym_idx].st_name;
                    uint64_t nid = decode_ps4_b64_nid(sym_name);
                    if (nid == 0) nid = compute_ps4_nid(sym_name);
                    auto it_tls = m_symbol_tls_index.find(nid);
                    if (it_tls != m_symbol_tls_index.end() && it_tls->second != 0) {
                        tls_id = it_tls->second;
                    }
                }
                intptr_t base_off = Kernel::SyscallManager::get_tls_static_offset(tls_id);
                if (base_off == 0 && mod.tls_memsz > 0) {
                    uintptr_t aligned_sz = Kernel::VirtualMemoryManager::align_up(mod.tls_memsz, std::max<size_t>(mod.tls_align, 16));
                    base_off = -static_cast<intptr_t>(aligned_sz);
                }
                *reinterpret_cast<int64_t*>(target_patch_addr) = static_cast<int64_t>(base_off) + static_cast<int64_t>(sym_val) + rela.r_addend;
                break;
            }

            default:
                std::cout << "  [Reloc] Type non gere: " << type << " dans " << mod.name << "\n";
                break;
        }
    }

    return true;
}

bool ElfLoader::relocate_module(LoadedModule& mod, Kernel::SyscallManager& syscalls) {
    if (mod.relocated) return true;

    if (mod.tls_index == 0) {
        mod.tls_index = syscalls.register_tls_module(mod.tls_image_addr, mod.tls_filesz, mod.tls_memsz, mod.tls_align);
    }

    size_t resolved_count = 0;
    size_t unresolved_count = 0;

    if (mod.rela_addr && mod.rela_size) {
        process_rela_table(mod, mod.rela_addr, mod.rela_size, syscalls, resolved_count, unresolved_count);
    }
    if (mod.jmprel_addr && mod.jmprel_size) {
        process_rela_table(mod, mod.jmprel_addr, mod.jmprel_size, syscalls, resolved_count, unresolved_count);
    }

    mod.relocated = true;
    std::cout << "[ELF Loader] " << mod.name << " : " << resolved_count << " symboles lies"
              << (unresolved_count > 0 ? (" (" + std::to_string(unresolved_count) + " stubs)") : "") << ".\n";
    return true;
}

bool ElfLoader::apply_relocations(Kernel::SyscallManager& syscalls) {
    std::cout << "[ELF Loader] Application des relocations (" << m_modules.size() << " module(s))...\n";
    syscalls.set_module_loader(this);

    // 1. Enregistrer les tables TLS et les exports de tous les modules PRX
    for (auto& m : m_modules) {
        if (m->tls_index == 0) {
            m->tls_index = syscalls.register_tls_module(m->tls_image_addr, m->tls_filesz, m->tls_memsz, m->tls_align);
        }
        collect_exports(*m, syscalls);
    }

    // 2. Reloger tous les PRXs puis eboot.bin
    for (int id : m_prx_init_order) {
        relocate_module(*m_modules[id], syscalls);
    }
    for (auto& m : m_modules) {
        relocate_module(*m, syscalls);
    }

    std::cout << "[ELF Loader] Relocations dynamiques appliquees avec succes.\n";
    return true;
}

void ElfLoader::run_module_initializers(LoadedModule& mod, int argc, char** argv, char** envp, size_t mod_argc, const void* mod_argv) {
    if (mod.initialized) return;
    mod.initialized = true;

    using InitFn = void (SYSV_ABI *)(int, char**, char**);
    using ModStartFn = int (SYSV_ABI *)(size_t, const void*);

    // Log systématique (plus seulement sous ORBIS_LOG_INIT) pour libc.prx et les modules critiques
    bool is_critical = (mod.name.find("libc") != std::string::npos ||
                        mod.name.find("SceLibc") != std::string::npos ||
                        mod.name.find("libkernel") != std::string::npos);
    bool do_log = is_critical || std::getenv("ORBIS_LOG_INIT");
    if (do_log) {
        std::cout << "[ELF Loader] run_module_initializers: " << mod.name
                  << " base=0x" << std::hex << mod.base_address
                  << " init=+0x" << (mod.init_addr ? mod.init_addr - mod.base_address : 0)
                  << " module_start=+0x" << (mod.module_start_addr ? mod.module_start_addr - mod.base_address : 0)
                  << " entry=+0x" << (mod.entry_point ? mod.entry_point - mod.base_address : 0)
                  << " initarr=" << (mod.init_array_sz / 8)
                  << std::dec << "\n";
    }

    // ELF/OrbisOS : DT_PREINIT_ARRAY ne doit pas s'executer sur les PRX (sinon double init de libc.prx)
    if (!mod.is_prx && mod.preinit_array_addr && mod.preinit_array_sz >= sizeof(uintptr_t)) {
        size_t cnt = mod.preinit_array_sz / sizeof(uintptr_t);
        auto* arr = reinterpret_cast<uintptr_t*>(mod.preinit_array_addr);
        for (size_t i = 0; i < cnt; ++i) {
            if (arr[i] && arr[i] != ~0ULL) {
                reinterpret_cast<InitFn>(arr[i])(argc, argv, envp);
                Kernel::restore_current_tcb_fs();
            }
        }
    }

    if (mod.init_addr) {
        // Convention PS4 des PRX : init(size_t args, const void* argp, int (*func)(size_t, const void*)) ;
        // elle execute les constructeurs puis appelle func(args, argp) si func != NULL. Lui passer envp
        // (convention ELF classique) la faisait sauter sur la pile.
        // Avec func == NULL, l'init saute elle-meme sur le module_start interne du module avec
        // (args, argp) : il faut donc lui transmettre les vrais arguments de sceKernelLoadStartModule
        // (les plugins Unity, ex. UnityNpToolkit2, lisent *argp). Si module_start est exporte,
        // on le passe en func et on ne le rappelle pas ensuite.
        if (mod.is_prx && mod.init_addr == mod.base_address) {
            using PrxInitFn = int (SYSV_ABI *)(size_t, const void*, void*);
            const uintptr_t start = mod.module_start_addr;
            mod.module_start_addr = 0;
            // Le noyau PS4 copie argp sur la pile du module et passe toujours un pointeur valide,
            // meme pour args == 0 : certains module_start (UnityNpToolkit de Realm Rollers) lisent
            // *argp sans verifier la taille.
            alignas(16) static const uint8_t s_empty_args[256] = {};
            const void* argp = mod_argv ? mod_argv : s_empty_args;
            if (do_log) {
                std::cout << "[ELF Loader] " << mod.name
                          << " -> PRX init(args=" << mod_argc << " argp=" << argp
                          << " module_start=0x" << std::hex << start << std::dec << ")\n";
            }
            int rc = reinterpret_cast<PrxInitFn>(mod.init_addr)(mod_argc, argp, reinterpret_cast<void*>(start));
            if (rc != 0 && rc != 1) {
                std::cout << "[ELF Loader] " << mod.name << " init/module_start -> 0x" << std::hex << rc << std::dec << "\n";
            } else if (do_log) {
                std::cout << "[ELF Loader] " << mod.name << " init/module_start -> OK (rc=0x"
                          << std::hex << rc << std::dec << ")\n";
            }
        } else {
            reinterpret_cast<InitFn>(mod.init_addr)(argc, argv, envp);
        }
        Kernel::restore_current_tcb_fs();
    }

    if (mod.init_array_addr && mod.init_array_sz >= sizeof(uintptr_t)) {
        size_t cnt = mod.init_array_sz / sizeof(uintptr_t);
        auto* arr = reinterpret_cast<uintptr_t*>(mod.init_array_addr);
        for (size_t i = 0; i < cnt; ++i) {
            if (arr[i] && arr[i] != ~0ULL) {
                reinterpret_cast<InitFn>(arr[i])(argc, argv, envp);
                Kernel::restore_current_tcb_fs();
            }
        }
    }

    if (mod.module_start_addr) {
        if (do_log) {
            std::cout << "[ELF Loader] " << mod.name
                      << " -> module_start(args=" << mod_argc << " argp=" << mod_argv << ")\n";
        }
        int rc = reinterpret_cast<ModStartFn>(mod.module_start_addr)(mod_argc, mod_argv);
        Kernel::restore_current_tcb_fs();
        if (rc != 0) {
            std::cout << "[ELF Loader] " << mod.name << " module_start() -> 0x" << std::hex << rc << std::dec << "\n";
        } else if (do_log) {
            std::cout << "[ELF Loader] " << mod.name << " module_start() -> OK\n";
        }
    }

    if (do_log) {
        std::cout << "[ELF Loader] " << mod.name << " : initialisation terminee\n";
    }
}

bool ElfLoader::initialize_modules(Kernel::SyscallManager& syscalls, int argc, char** argv, char** envp) {
    (void)syscalls;
    for (int id : m_prx_init_order) {
        auto& mod = *m_modules[id];
        if (mod.module_start_addr == 0 && mod.entry_point != 0 && mod.entry_point != mod.base_address) {
            mod.module_start_addr = mod.entry_point;
        }
        std::cout << "[ELF Loader] Initialisation PRX : " << mod.name << "...\n";
        run_module_initializers(mod, argc, argv, envp, 0, nullptr);
    }
    // Ne pas appeler DT_INIT de eboot.bin ici : son _start le fait deja
    if (!m_modules.empty()) {
        m_modules[0]->initialized = true;
    }
    return true;
}

int ElfLoader::load_prx_runtime(const std::string& name_or_path, Kernel::SyscallManager& syscalls, size_t argc, const void* argv) {
    std::string key = canonical_mod_key(name_or_path);
    auto it = m_modules_by_name.find(key);
    if (it != m_modules_by_name.end()) {
        LoadedModule* existing = m_modules[it->second].get();
        if (!existing->initialized) {
            run_module_initializers(*existing, 0, nullptr, nullptr, argc, argv);
        }
        return existing->id;
    }

    std::string resolved = resolve_prx_path(name_or_path);
    if (resolved.empty()) {
        std::cout << "[ELF Loader] Module PRX introuvable localement (stub handle) : " << name_or_path << "\n";
        return -1;
    }

    size_t prev_count = m_modules.size();
    LoadedModule* mod = load_single_file(resolved, true);
    if (!mod) return -1;

    std::unordered_set<std::string> visited;
    visited.insert(key);
    for (const auto& kv : m_modules_by_name) visited.insert(kv.first);

    size_t prev_init_sz = m_prx_init_order.size();
    discover_and_load_dependencies(*mod, visited);
    m_prx_init_order.push_back(mod->id);

    for (size_t i = prev_count; i < m_modules.size(); ++i) {
        if (m_modules[i]->tls_index == 0) {
            m_modules[i]->tls_index = syscalls.register_tls_module(
                m_modules[i]->tls_image_addr, m_modules[i]->tls_filesz,
                m_modules[i]->tls_memsz, m_modules[i]->tls_align
            );
        }
        collect_exports(*m_modules[i], syscalls);
    }

    for (size_t i = prev_init_sz; i < m_prx_init_order.size(); ++i) {
        int id = m_prx_init_order[i];
        relocate_module(*m_modules[id], syscalls);
    }
    for (size_t i = prev_init_sz; i < m_prx_init_order.size(); ++i) {
        int id = m_prx_init_order[i];
        run_module_initializers(*m_modules[id], 0, nullptr, nullptr, argc, argv);
    }

    return mod->id;
}

uintptr_t ElfLoader::dlsym(int module_id, const std::string& symbol_name) const {
    const LoadedModule* mod = get_module(module_id);
    if (!mod) return 0;

    uint64_t nid = compute_ps4_nid(symbol_name);
    auto it = mod->exports.find(nid);
    if (it != mod->exports.end()) return it->second;

    uint64_t b64 = decode_ps4_b64_nid(symbol_name);
    if (b64 != 0) {
        auto it2 = mod->exports.find(b64);
        if (it2 != mod->exports.end()) return it2->second;
    }

    return 0;
}

} // namespace Loader
