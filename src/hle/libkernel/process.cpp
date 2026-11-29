// =========================================================================
// libkernel : processus, modules PRX, RTLD, infos systeme et libc minimale
// =========================================================================

#include "hle/hle_internal.h"
#include "gpu/gcn/gcn_vm.h"

namespace Kernel {

void install_guest_debug_hooks() {}

// =========================================================================
// Process, RTLD, Exceptions & Dynamic Module Loading
// =========================================================================

static int SYSV_ABI hle_sceKernelLoadStartModule(const char* name, size_t argc, const void* argv, uint32_t flags, void* pOpt, int* pRes) {
    (void)flags; (void)pOpt;
    std::cout << "[HLE - sceKernelLoadStartModule] Chargement du module : " << (name ? name : "inconnu") << " (args=" << argc << ", argp=" << argv << ")\n";
    if (pRes) *pRes = 0;

    int handle = 0x2001;
    if (name && SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
        int loaded_id = SyscallManager::instance()->get_module_loader()->load_prx_runtime(name, *SyscallManager::instance(), argc, argv);
        if (loaded_id >= 0) {
            handle = loaded_id;
        }
    }
    restore_current_tcb_fs();
    return handle;
}

static int SYSV_ABI hle_sceKernelStopUnloadModule(int handle, size_t argc, const void* argv, uint32_t flags, void* opt, int* res) {
    (void)handle; (void)argc; (void)argv; (void)flags; (void)opt;
    if (res) *res = 0;
    return 0;
}

static int SYSV_ABI hle_sceKernelDlsym(int handle, const char* symbol, void** addrp) {
    if (!symbol || !addrp) return -0x7FFDFFEA;
    *addrp = nullptr;
    if (SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
        uintptr_t addr = SyscallManager::instance()->get_module_loader()->dlsym(handle, symbol);
        if (addr != 0) {
            *addrp = reinterpret_cast<void*>(addr);
            if (std::getenv("ORBIS_LOG_INIT")) {
                std::cout << "[HLE - sceKernelDlsym] " << handle << " : " << symbol << " -> 0x" << std::hex << addr << std::dec << "\n";
            }
            return 0;
        }
    }
    // Fallback HLE par nom
    if (SyscallManager::instance()) {
        bool ok = false;
        uintptr_t addr = SyscallManager::instance()->resolve(symbol, &ok);
        if (ok && addr) {
            *addrp = reinterpret_cast<void*>(addr);
            return 0;
        }
    }
    std::cout << "[HLE - sceKernelDlsym] Symbole introuvable dans module " << handle << " : " << symbol << "\n";
    return -0x7FFDFFFD; // ESRCH
}

static void* SYSV_ABI hle_sceKernelGetProcParam() {
    if (SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
        uintptr_t addr = SyscallManager::instance()->get_module_loader()->get_proc_param_address();
        if (addr) {
            const uint64_t* qw = reinterpret_cast<const uint64_t*>(addr);
            if (qw[0] >= 0x38 && qw[6] == 0) {
                // Chaque valeur pointee est donnee au jeu : une case dediee par champ,
                // espacees et isolees sur leur propre page (avant, un meme s_zero etait
                // partage par 5 champs et pouvait deborder sur les globales voisines).
                alignas(4096) static uint64_t s_values[512] = {};
                uint64_t& s_heap_size   = s_values[0];
                uint64_t& s_delayed     = s_values[64];
                uint64_t& s_extended    = s_values[128];
                uint64_t& s_initial     = s_values[192];
                uint64_t& s_max_sys     = s_values[256];
                uint64_t& s_high_addr   = s_values[320];
                uint64_t& s_init_size   = s_values[384];
                s_heap_size = 0x10000000ULL; // 256 MB
                s_extended  = 1;
                struct DefaultLibcParam {
                    uint64_t size;
                    uint64_t unk08;
                    uint64_t* heap_size;
                    uint64_t* delayed_alloc;
                    uint64_t* extended_alloc;
                    uint64_t* initial_size;
                    uint64_t* max_sys_size;
                    uint64_t  unk38;
                    uint64_t* high_addr_alloc;
                    uint64_t  unk48;
                    uint64_t* init_size;
                };
                static DefaultLibcParam s_libc_param{
                    sizeof(DefaultLibcParam), 0x100000001ULL,
                    &s_heap_size, &s_delayed, &s_extended, &s_initial, &s_max_sys, 0, &s_high_addr, 0, &s_init_size
                };
                alignas(64) static uint64_t s_pp_copy[64]{};
                size_t copy_qwords = std::min<size_t>(qw[0] / 8, 64);
                std::memcpy(s_pp_copy, qw, copy_qwords * 8);
                s_pp_copy[6] = reinterpret_cast<uint64_t>(&s_libc_param);
                return s_pp_copy;
            }
            return reinterpret_cast<void*>(addr);
        }
    }
    static SceProcessParam dummy_pp{ sizeof(SceProcessParam), 0x4942524FU, 0, 0x04508000ULL };
    return &dummy_pp;
}

static int SYSV_ABI hle__sceKernelRtldSetApplicationHeapAPI(void** api) {
    (void)api;
    return 0;
}

static int SYSV_ABI hle_sceKernelInternalMemoryGetModuleSegmentInfo(void* info) {
    (void)info;
    return -1;
}

static int SYSV_ABI hle_sceKernelGetModuleList(int* list, size_t numArray, size_t* actualNum) {
    if (!actualNum) return -0x7FFDFFEA;
    if (SyscallManager::instance() && SyscallManager::instance()->get_module_loader()) {
        auto ids = SyscallManager::instance()->get_module_loader()->get_module_ids();
        *actualNum = ids.size();
        if (list) {
            size_t n = std::min(numArray, ids.size());
            for (size_t i = 0; i < n; ++i) list[i] = ids[i];
        }
        return 0;
    }
    *actualNum = 0;
    return 0;
}

// SceKernelModuleInfo (0x160 octets) : size, name[256], segments[4] {addr, u32 size, s32 prot},
// u32 segment_count, fingerprint[20]. Le GC Boehm (IL2CPP/Mono) s'en sert pour enregistrer les
// segments de donnees (.data/.bss) de chaque module comme racines : l'ancien stub vide ne
// remplissait rien -> aucune variable globale scannee -> objets vivants liberes (Soul Hackers 2 :
// liste libre du GC corrompue, champs NULL aleatoires).
static int fill_module_segments(const Loader::LoadedModule& m, uint8_t* segs, uint32_t* count) {
    uint32_t n = 0;
    for (const auto& ph : m.phdrs) {
        if (n >= 4) break;
        if (ph.p_type != 1 /* PT_LOAD */ && ph.p_type != 0x61000010u /* PT_SCE_RELRO */) continue;
        if (ph.p_memsz == 0) continue;
        const uint64_t addr = m.load_bias + ph.p_vaddr;
        const uint32_t size = static_cast<uint32_t>(ph.p_memsz);
        int32_t prot = 0;
        if (ph.p_flags & 4) prot |= 1; // R
        if (ph.p_flags & 2) prot |= 2; // W
        if (ph.p_flags & 1) prot |= 4; // X
        std::memcpy(segs + n * 16, &addr, 8);
        std::memcpy(segs + n * 16 + 8, &size, 4);
        std::memcpy(segs + n * 16 + 12, &prot, 4);
        ++n;
    }
    *count = n;
    return 0;
}

static int SYSV_ABI hle_sceKernelGetModuleInfo(int handle, void* info) {
    if (!info) return -0x7FFDFFEA;
    auto* sm = SyscallManager::instance();
    auto* ld = sm ? sm->get_module_loader() : nullptr;
    const Loader::LoadedModule* m = ld ? ld->get_module(handle) : nullptr;
    if (std::getenv("ORBIS_LOG_INIT")) std::cout << "[HLE - sceKernelGetModuleInfo] handle=" << handle << " -> " << (m ? m->name : std::string("?")) << "\n";
    if (!m) return static_cast<int>(0x80020002); // ENOENT
    uint8_t* p = static_cast<uint8_t*>(info);
    uint64_t sz = 0;
    std::memcpy(&sz, p, 8);
    if (sz != 0 && sz < 0x14C) return -0x7FFDFFEA;
    std::memset(p + 8, 0, 0x160 - 8);
    std::strncpy(reinterpret_cast<char*>(p + 8), m->name.c_str(), 255);
    uint32_t count = 0;
    fill_module_segments(*m, p + 0x108, &count);
    std::memcpy(p + 0x148, &count, 4);
    return 0;
}

// SceKernelModuleInfoEx (0x1A8 octets) : size, name[256], id, tls_index, tls_init_addr,
// tls_init_size, tls_size, tls_offset, tls_align, init_proc, fini_proc, reserved1, reserved2,
// eh_frame_hdr_addr, eh_frame_addr, eh_frame_hdr_size, eh_frame_size, segments[4],
// segment_count, ref_count.
static int SYSV_ABI hle_sceKernelGetModuleInfoFromAddr(void* addr, int flags, void* info) {
    (void)flags;
    if (!info) return -0x7FFDFFEA;
    auto* sm = SyscallManager::instance();
    auto* ld = sm ? sm->get_module_loader() : nullptr;
    const Loader::LoadedModule* m = ld ? ld->find_module_by_addr(reinterpret_cast<uintptr_t>(addr)) : nullptr;
    if (std::getenv("ORBIS_LOG_INIT")) std::cout << "[HLE - sceKernelGetModuleInfoFromAddr] " << addr << " flags=" << flags << " -> " << (m ? m->name : std::string("?")) << "\n";
    if (!m) return -0x7FFDFFF3; // EACCES
    uint8_t* p = static_cast<uint8_t*>(info);
    std::memset(p, 0, 0x1A8);
    const uint64_t sz = 0x1A8;
    std::memcpy(p, &sz, 8);
    std::strncpy(reinterpret_cast<char*>(p + 8), m->name.c_str(), 255);
    const int32_t id = m->id;
    std::memcpy(p + 0x108, &id, 4);
    const uint64_t init = m->init_addr, fini = m->fini_addr;
    std::memcpy(p + 0x128, &init, 8);
    std::memcpy(p + 0x130, &fini, 8);
    uint32_t count = 0;
    fill_module_segments(*m, p + 0x160, &count);
    std::memcpy(p + 0x1A0, &count, 4);
    const uint32_t refc = 1;
    std::memcpy(p + 0x1A4, &refc, 4);
    return 0;
}

static int SYSV_ABI hle___elf_phdr_match_addr(void* info, void* addr) {
    (void)info; (void)addr;
    return 0;
}


static const char* describe_debug_exception_code(int error) {
    switch (static_cast<uint32_t>(error)) {
        case 0xa0020013u: return "LIBC_HEAP_INIT_FAILURE (mspace_create failed - sceKernelMapNamedFlexibleMemory returned ENOMEM during libc.prx init)";
        case 0x80020001u: return "EPERM";
        case 0x80020016u: return "EINVAL";
        case 0x8002000Cu: return "ENOMEM";
        case 0x80020006u: return "ENOENT";
        case 0x8002000Eu: return "EFAULT";
        default:          return "unknown";
    }
}

static int SYSV_ABI hle_sceKernelDebugRaiseException(int error, int id) {
#if defined(_MSC_VER)
    void* ra = _ReturnAddress();
#else
    void* ra = __builtin_return_address(0);
#endif
    const char* desc = describe_debug_exception_code(error);
    std::cerr << "\n[HLE - sceKernelDebugRaiseException] Code=0x" << std::hex << error
              << " (" << desc << ") id=0x" << id << " RA=" << ra << std::dec << "\n";

    if (SyscallManager::instance()) {
        const auto& vm = SyscallManager::instance()->vm();
        std::cerr << "  Flexible memory: used=0x" << std::hex << vm.get_flexible_memory_used()
                  << " avail=0x" << vm.get_available_flexible_memory() << std::dec << "\n";
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelDebugRaiseExceptionOnReleaseMode(int error, int id) {
#if defined(_MSC_VER)
    void* ra = _ReturnAddress();
#else
    void* ra = __builtin_return_address(0);
#endif
    const char* desc = describe_debug_exception_code(error);
    std::cerr << "\n[HLE - sceKernelDebugRaiseExceptionOnReleaseMode] Code=0x" << std::hex << error
              << " (" << desc << ") id=0x" << id << " RA=" << ra << std::dec << "\n";

    if (SyscallManager::instance()) {
        const auto& vm = SyscallManager::instance()->vm();
        std::cerr << "  Flexible memory: used=0x" << std::hex << vm.get_flexible_memory_used()
                  << " avail=0x" << vm.get_available_flexible_memory() << std::dec << "\n";
    }
    return 0;
}

static void SYSV_ABI hle_exit(int status) {
    std::cout << "\n[HLE - exit] Le binaire PS4 a demande l'arret du processus. Code de retour : " << status << "\n";
    std::exit(status);
}

static void SYSV_ABI hle_abort() {
#if defined(_MSC_VER)
    void* ra = _ReturnAddress();
#else
    void* ra = __builtin_return_address(0);
#endif
    std::cerr << "\n[HLE - abort] Le jeu a appele abort() depuis RA=" << ra << "\n";
    std::exit(134);
}

static void SYSV_ABI hle___stack_chk_fail() {
#if defined(_MSC_VER)
    void* ret_addr = _ReturnAddress();
#else
    void* ret_addr = __builtin_return_address(0);
#endif
    std::cerr << "\n[HLE - CRASH] __stack_chk_fail declenche depuis RA=" << ret_addr << " !\n";
    std::exit(1);
}

static int* SYSV_ABI hle___error() {
    return &t_errno;
}

static int SYSV_ABI hle_getpid() { return 1000; }
static int SYSV_ABI hle_getpagesize() { return 4096; }
static int64_t SYSV_ABI hle_sysconf(int name) { (void)name; return 4096; }
static int SYSV_ABI hle_sigprocmask(int how, const void* set, void* oset) { (void)how; (void)set; (void)oset; return 0; }
static int SYSV_ABI hle_sigaction(int sig, const void* act, void* oact) { (void)sig; (void)act; (void)oact; return 0; }
static int SYSV_ABI hle_sigfillset(void* set) { if (set) std::memset(set, 0xFF, 16); return 0; }
static void* SYSV_ABI hle_signal(int sig, void* func) { (void)sig; (void)func; return nullptr; }
static int SYSV_ABI hle_raise(int sig) { (void)sig; return 0; }
static int SYSV_ABI hle_getrusage(int who, void* usage) { (void)who; if (usage) std::memset(usage, 0, 144); return 0; }
static int SYSV_ABI hle_sceKernelIsNeoMode() { return 0; }
static int SYSV_ABI hle_sceKernelGetCpumode() { return 0; }
static int SYSV_ABI hle_sceKernelIsAddressSanitizerEnabled() { return 0; }
static int SYSV_ABI hle_sceLibcHeapGetTraceInfo(void* info) {
    // libc.prx ecrit des structures entieres (pas un simple qword) a travers ces pointeurs :
    // des slots de 8 octets debordaient sur les globales voisines (ex: g_sync_map_mutex)
    // et faisaient crasher winpthreads selon la disposition du .bss du compilateur.
    alignas(4096) static uint8_t s_trace_slot0[4096] = {};
    alignas(4096) static uint8_t s_trace_slot1[4096] = {};
    if (info) {
        uint64_t sz = 0;
        std::memcpy(&sz, info, sizeof(sz));
        // Le caller remplit info[0] = sizeof(struct) (ex: 32 octets = 0x20).
        // +0x10 et +0x18 sont des pointeurs écrits par libc.prx même quand le trace est désactivé.
        if (sz > 16 && sz <= 256) {
            auto* p = static_cast<uint8_t*>(info);
            std::memset(p + 16, 0, static_cast<size_t>(sz - 16));
            if (sz >= 24) {
                uint64_t ptr0 = reinterpret_cast<uint64_t>(&s_trace_slot0);
                std::memcpy(p + 16, &ptr0, sizeof(ptr0));
            }
            if (sz >= 32) {
                uint64_t ptr1 = reinterpret_cast<uint64_t>(&s_trace_slot1);
                std::memcpy(p + 24, &ptr1, sizeof(ptr1));
            }
        }
    }
    return 0;
}

// =========================================================================
// Console & Allocation Fallback (OpenOrbis 2048)
// =========================================================================

static void* SYSV_ABI hle_malloc(size_t size) { return std::malloc(size); }
static void SYSV_ABI hle_free(void* ptr) { std::free(ptr); }
static int SYSV_ABI hle_puts(const char* str) { if (str) std::cout << str << "\n"; return 0; }
static int SYSV_ABI hle_printf(const char* fmt, ...) { if (fmt) { std::cout << fmt; std::cout.flush(); } return 0; }

// =========================================================================
// HLE manquants frequents pour Unity PS4 & Mono (SDK 4.50+)
// =========================================================================

static int SYSV_ABI hle_sceKernelGetCompiledSdkVersion(uint32_t* ver) {
    if (ver) *ver = 0x04508101;
    return 0;
}

struct SceKernelSwVersion {
    uint64_t size;
    char     version_string[0x1C];
    uint32_t version;
};

static int SYSV_ABI hle_sceKernelGetSystemSwVersion(SceKernelSwVersion* info) {
    if (!info) return static_cast<int>(0x8002000E); // EFAULT
    std::memset(info, 0, sizeof(SceKernelSwVersion));
    info->size = sizeof(SceKernelSwVersion);
    std::strncpy(info->version_string, "04.508.101", sizeof(info->version_string) - 1);
    info->version = 0x04508101;
    return 0;
}

static int SYSV_ABI hle_sceKernelAvailableFlexibleMemorySize(size_t* size) {
    if (!size) return static_cast<int>(0x80020016); // EINVAL
    if (SyscallManager::instance()) {
        *size = SyscallManager::instance()->vm().get_available_flexible_memory();
    } else {
        *size = 512ULL * 1024 * 1024;
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelConfiguredFlexibleMemorySize(size_t* size) {
    if (!size) return static_cast<int>(0x80020016); // EINVAL
    if (SyscallManager::instance()) {
        const auto& vm = SyscallManager::instance()->vm();
        *size = vm.get_flexible_memory_used() + vm.get_available_flexible_memory();
    } else {
        *size = 512ULL * 1024 * 1024;
    }
    return 0;
}

static uint64_t SYSV_ABI hle_sceKernelGetCpuFrequency() {
    return 1600000000ULL; // 1.6 GHz (CPU Jaguar PS4)
}

static int SYSV_ABI hle_sceKernelUuidCreate(void* uuid_out) {
    if (!uuid_out) return static_cast<int>(0x80020016); // EINVAL
    static uint64_t counter = 0x123456789ABCDEF0ULL;
    counter += 0x10001;
    std::memcpy(uuid_out, &counter, 8);
    std::memcpy(static_cast<uint8_t*>(uuid_out) + 8, &counter, 8);
    return 0;
}

// Informations de deroulement de pile (exceptions C++) du module contenant addr.
// struct { u64 size; char name[256]; u64 eh_frame_hdr; u64 eh_frame; u64 eh_frame_size;
//          u64 seg0_addr; u64 seg0_size; } (0x130 octets). La libc s'en sert pour lever les
// exceptions C++ ; IL2CPP (Unity) implemente les exceptions .NET avec : avant, ENOENT ->
// impossible de lever une exception (Soul Hackers 2 plantait dans la libc).
static int fill_unwind_info(uintptr_t addr, void* out) {
    if (!out) return -0x7FFDFFEA;
    auto* sm = SyscallManager::instance();
    auto* ld = sm ? sm->get_module_loader() : nullptr;
    const Loader::LoadedModule* m = ld ? ld->find_module_by_addr(addr) : nullptr;
    if (!m) return static_cast<int>(0x80020002); // ENOENT
    uint8_t* p = static_cast<uint8_t*>(out);
    std::memset(p, 0, 0x130);
    const uint64_t sz = 0x130;
    std::memcpy(p, &sz, 8);
    std::strncpy(reinterpret_cast<char*>(p + 8), m->name.c_str(), 255);
    uint64_t hdr = 0, frame = 0, frame_size = 0, seg0 = m->base_address, seg0_size = m->total_size;
    for (const auto& ph : m->phdrs) {
        if (ph.p_type == 0x6474E550u /* PT_GNU_EH_FRAME */) hdr = m->load_bias + ph.p_vaddr;
    }
    for (const auto& ph : m->phdrs) {
        if (ph.p_type == 1 /* PT_LOAD */ && (ph.p_flags & 1 /* X */)) { seg0 = m->load_bias + ph.p_vaddr; seg0_size = ph.p_memsz; break; }
    }
    if (hdr && gcn_is_valid_ptr(hdr, 8)) {
        const uint8_t* h = reinterpret_cast<const uint8_t*>(hdr);
        if (h[0] == 1 && h[1] == 0x1B) { // version 1, eh_frame_ptr en pcrel|sdata4
            int32_t rel = 0; std::memcpy(&rel, h + 4, 4);
            frame = hdr + 4 + static_cast<int64_t>(rel);
            if (frame < hdr) frame_size = hdr - frame;
            else {
                for (const auto& ph : m->phdrs) {
                    const uint64_t s = m->load_bias + ph.p_vaddr, e = s + ph.p_memsz;
                    if (ph.p_type == 1 && frame >= s && frame < e) frame_size = e - frame;
                }
            }
        }
    }
    std::memcpy(p + 0x108, &hdr, 8);
    std::memcpy(p + 0x110, &frame, 8);
    std::memcpy(p + 0x118, &frame_size, 8);
    std::memcpy(p + 0x120, &seg0, 8);
    std::memcpy(p + 0x128, &seg0_size, 8);
    return 0;
}

static int SYSV_ABI hle_sceKernelGetModuleInfoForUnwind(uintptr_t addr, int flags, void* info) {
    (void)flags;
    return fill_unwind_info(addr, info);
}
static int SYSV_ABI hle_sceSysmoduleGetModuleInfoForUnwind(uintptr_t addr, int flags, void* info) {
    (void)flags;
    return fill_unwind_info(addr, info);
}

static int64_t SYSV_ABI hle_sceKernelGetSanitizerReplaceExternal(uint64_t* info) {
    // Meme piege que sceLibcHeapGetTraceInfo : la libc ecrit a travers ces pointeurs,
    // il faut des zones isolees et non des qwords colles a d'autres globales.
    alignas(4096) static uint8_t s_dummy_slot0[4096] = {};
    alignas(4096) static uint8_t s_dummy_slot1[4096] = {};
    // La libc du firmware (libc.sprx, ex : Soul Hackers 2) passe parfois un pointeur qui n'est PAS
    // une structure prefixee par sa taille (ici : du code du jeu) : n'ecrire que si la taille est
    // plausible, sinon on ecrasait le code (plantage au demarrage).
    if (info && info[0] >= 0x20 && info[0] <= 0x400) {
        uint32_t* flags = reinterpret_cast<uint32_t*>(&info[1]);
        flags[1] = 0; // Sanitizer désactivé
        info[2] = reinterpret_cast<uint64_t>(&s_dummy_slot0);
        info[3] = reinterpret_cast<uint64_t>(&s_dummy_slot1);
    }
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// SceKernelAppInfo (0x38 octets) : appele par les modules systeme du firmware (libSceFont,
// libSceJson... charges en LLE). Valeurs neutres : application standard avec param.sfo.
static int SYSV_ABI hle_sceKernelGetAppInfo(int pid, void* info) {
    (void)pid;
    if (!info) return -0x7FFDFFEA; // EINVAL
    std::memset(info, 0, 0x38);
    const int32_t has_param_sfo = 1;
    std::memcpy(static_cast<uint8_t*>(info) + 0x2C, &has_param_sfo, 4);
    return 0;
}
// Variante non nommee (NID 1yca4VvfcNA) appelee avec la taille de la structure (0x38)
static int SYSV_ABI hle_kernel_app_info_sized(void* info, uint64_t size) {
    if (!info || size == 0 || size > 0x1000) return -0x7FFDFFEA;
    // Signature non confirmee : n'ecrire que si l'adresse est bien une memoire accessible
    if (!gcn_is_valid_ptr(reinterpret_cast<uint64_t>(info), static_cast<size_t>(size))) return 0;
    std::memset(info, 0, static_cast<size_t>(size));
    return 0;
}
// Callbacks de fin de thread enregistres par la libc du firmware (libc.sprx) : acceptes mais
// inutiles ici (destructeurs TLS / atexit des threads non rejoues).
static int SYSV_ABI hle_kernel_set_thread_callback(void* fn) { (void)fn; return 0; }

void register_kernel_process(SyscallManager& mgr) {
    REG_HLE("_sceKernelSetThreadDtors", hle_kernel_set_thread_callback);
    REG_HLE("_sceKernelSetThreadAtexitCount", hle_kernel_set_thread_callback);
    REG_HLE("_sceKernelSetThreadAtexitReport", hle_kernel_set_thread_callback);
    REG_HLE("sceKernelGetAppInfo", hle_sceKernelGetAppInfo);
    mgr.register_symbol("nid_1yca4VvfcNA", Loader::decode_ps4_b64_nid("1yca4VvfcNA"), reinterpret_cast<uintptr_t>(&hle_kernel_app_info_sized));
    // Objets globaux de donnees (STT_OBJECT)
    static uint64_t g_stack_chk_guard = 0xDEADBEEFCAFEBABEULL;
    static const char* g_progname_str = "eboot.bin";
    static uint64_t g_need_sce_libc   = 1;
    static const char* g_dummy_env[1] = { nullptr };
    static const char** g_environ_ptr = g_dummy_env;

    mgr.register_data_symbol("__stack_chk_guard", 0, &g_stack_chk_guard);
    mgr.register_data_symbol("__progname", 0, &g_progname_str);
    mgr.register_data_symbol("Need_sceLibcInternal", 0, &g_need_sce_libc);
    mgr.register_data_symbol("Need_sceLibc", 0, &g_need_sce_libc);
    mgr.register_data_symbol("environ", 0, &g_environ_ptr);
    mgr.register_data_symbol("__environ", 0, &g_environ_ptr);

    // Modules, Processus, Signaux & RTLD
    REG_HLE("sceKernelLoadStartModule", hle_sceKernelLoadStartModule);
    REG_HLE("sceKernelStopUnloadModule", hle_sceKernelStopUnloadModule);
    REG_HLE("sceKernelDlsym", hle_sceKernelDlsym);
    REG_HLE("sceKernelGetModuleList", hle_sceKernelGetModuleList);
    REG_HLE("sceKernelGetModuleInfo", hle_sceKernelGetModuleInfo);
    REG_HLE("sceKernelGetModuleInfoFromAddr", hle_sceKernelGetModuleInfoFromAddr);
    REG_HLE("sceKernelGetProcParam", hle_sceKernelGetProcParam);
    REG_HLE("_sceKernelRtldSetApplicationHeapAPI", hle__sceKernelRtldSetApplicationHeapAPI);
    REG_HLE("sceKernelInternalMemoryGetModuleSegmentInfo", hle_sceKernelInternalMemoryGetModuleSegmentInfo);
    REG_HLE("__elf_phdr_match_addr", hle___elf_phdr_match_addr);
    REG_HLE("sceKernelDebugRaiseException", hle_sceKernelDebugRaiseException);
    REG_HLE("sceKernelDebugRaiseExceptionOnReleaseMode", hle_sceKernelDebugRaiseExceptionOnReleaseMode);
    REG_HLE("sceKernelExitProcess", hle_exit);
    REG_HLE("sceKernelIsNeoMode", hle_sceKernelIsNeoMode);
    REG_HLE("sceKernelGetCpumode", hle_sceKernelGetCpumode);
    REG_HLE("sceKernelIsAddressSanitizerEnabled", hle_sceKernelIsAddressSanitizerEnabled);
    REG_HLE("sceLibcHeapGetTraceInfo", hle_sceLibcHeapGetTraceInfo);
    REG_HLE("__stack_chk_fail", hle___stack_chk_fail);
    REG_HLE("abort", hle_abort);
    REG_HLE("__error", hle___error);
    REG_HLE("exit", hle_exit);
    REG_HLE("_exit", hle_exit);
    REG_HLE("getpid", hle_getpid);
    REG_HLE("getpagesize", hle_getpagesize);
    REG_HLE("sysconf", hle_sysconf);
    REG_HLE("sigprocmask", hle_sigprocmask);
    REG_HLE("_sigprocmask", hle_sigprocmask);
    REG_HLE("sigaction", hle_sigaction);
    REG_HLE("sigfillset", hle_sigfillset);
    REG_HLE("signal", hle_signal);
    REG_HLE("raise", hle_raise);
    REG_HLE("getrusage", hle_getrusage);
    REG_HLE("malloc", hle_malloc);
    REG_HLE("free", hle_free);
    REG_HLE("printf", hle_printf);
    REG_HLE("puts", hle_puts);
    REG_HLE("sceKernelGetModuleInfoForUnwind", hle_sceKernelGetModuleInfoForUnwind);
    REG_HLE("sceSysmoduleGetModuleInfoForUnwind", hle_sceSysmoduleGetModuleInfoForUnwind);
    REG_HLE("sceKernelPrintBacktraceWithModuleInfo", hle_sceCommonStubZero);
    REG_HLE("sceKernelGetCompiledSdkVersion", hle_sceKernelGetCompiledSdkVersion);
    REG_HLE("sceKernelGetSystemSwVersion", hle_sceKernelGetSystemSwVersion);
    REG_HLE("sceKernelGetProsperoSystemSwVersion", hle_sceKernelGetSystemSwVersion);
    REG_HLE("sceKernelAvailableFlexibleMemorySize", hle_sceKernelAvailableFlexibleMemorySize);
    REG_HLE("sceKernelConfiguredFlexibleMemorySize", hle_sceKernelConfiguredFlexibleMemorySize);
    REG_HLE("sceKernelGetCpuFrequency", hle_sceKernelGetCpuFrequency);
    REG_HLE("sceKernelUuidCreate", hle_sceKernelUuidCreate);
    REG_HLE("sceKernelCheckReachability", hle_sceCommonStubZero);
    REG_HLE("sceKernelSetProcessProperty", hle_sceCommonStubZero);
    REG_HLE("sceKernelGetSanitizerNewReplaceExternal", hle_sceKernelGetSanitizerReplaceExternal);
    REG_HLE("sceKernelGetSanitizerMallocReplaceExternal", hle_sceKernelGetSanitizerReplaceExternal);
}

} // namespace Kernel
