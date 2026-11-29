#pragma once
// =========================================================================
// En-tete interne commun a tous les modules HLE (src/kernel/hle/*.cpp)
// Chaque fichier implemente une librairie PS4 et expose une fonction
// register_<module>(SyscallManager&) appelee par SyscallManager.
// =========================================================================

#include "core/syscalls.h"
#include "gpu/display.h"
#include "gpu/backends/d3d11_backend.h"
#include "gpu/gnm.h"
#include "video/videodec.h"
#include "loader/elf.h"
#include "loader/loader.h"
#include "loader/nid.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#include <io.h>
#include <intrin.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#endif

// Enregistre une fonction HLE par nom (le NID SHA-1 est calcule automatiquement).
// Utilisable uniquement dans une fonction register_xxx(SyscallManager& mgr).
#define REG_HLE(fn_name, impl) mgr.register_symbol(fn_name, 0, reinterpret_cast<uintptr_t>(&impl))

// Journalisation HLE structuree :
//  - HLE_ERR(...) : toujours affiche sur stderr pour les erreurs/parametres invalides.
//  - HLE_DBG(...) : affiche uniquement si ORBIS_LOG_HLE=1 (diagnostic detaille sans ralentir).
inline bool hle_debug_log_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("ORBIS_LOG_HLE");
        return e && *e && *e != '0';
    }();
    return on;
}
#define HLE_ERR(mod, msg) do { std::cerr << "[HLE-ERR][" << (mod) << "] " << msg << "\n"; } while (0)
#define HLE_DBG(mod, msg) do { if (hle_debug_log_enabled()) std::cout << "[HLE-DBG][" << (mod) << "] " << msg << "\n"; } while (0)

namespace Kernel {

namespace fs = std::filesystem;

// ---- Trace des attentes bloquantes (ORBIS_TRACE_WAIT=1) ----
// Un thread de surveillance liste toutes les 5 s les attentes en cours depuis > 2 s.
uint64_t emu_tsc_now();          // meme base que sceKernelReadTsc (ns depuis le demarrage, 1 GHz)
uint64_t emu_process_time_us();  // meme base que sceKernelGetProcessTime
void adaptive_yield(); // yield qui finit par dormir 1 ms si le thread tourne a vide (kernel_time.cpp)
void wait_trace_begin(const char* what, uint64_t obj, uint64_t ret, const uint64_t* guest_stack = nullptr);
void wait_trace_end();
void wait_trace_tick(const char* what, uint64_t ret, const uint64_t* guest_stack); // sommeils / yields repetes
#define TRACE_TICK(what) wait_trace_tick(what, reinterpret_cast<uint64_t>(__builtin_return_address(0)), \
    reinterpret_cast<const uint64_t*>(static_cast<char*>(__builtin_frame_address(0)) + 16))
struct WaitTraceScope {
    bool on;
    WaitTraceScope(const char* what, uint64_t obj, uint64_t ret, const uint64_t* guest_stack = nullptr);
    ~WaitTraceScope() { if (on) wait_trace_end(); }
};
#define TRACE_WAIT(what, obj) WaitTraceScope _wts(what, (uint64_t)(uintptr_t)(obj), \
    reinterpret_cast<uint64_t>(__builtin_return_address(0)), \
    reinterpret_cast<const uint64_t*>(static_cast<char*>(__builtin_frame_address(0)) + 16))

// --- Types communs -------------------------------------------------------
#pragma pack(push, 1)
struct ps4_timespec_t {
    int64_t tv_sec;
    int64_t tv_nsec;
};
#pragma pack(pop)

// --- Temps (kernel_time.cpp) ---------------------------------------------
extern const std::chrono::steady_clock::time_point g_start_time;
extern std::atomic<uint64_t> g_prof_sleep_us;
extern std::atomic<uint64_t> g_render_sleep_us;
extern std::atomic<uint64_t> g_render_sync_us;
extern std::thread::id g_render_thread_id;

// Sommeil interruptible par sceKernelRaiseException (kernel_time.cpp)
void interruptible_sleep_ns(std::chrono::nanoseconds dur);

// Mesure du temps passe en synchronisation par le thread de rendu
struct RenderSyncScope {
    std::chrono::steady_clock::time_point t0;
    bool active;
    RenderSyncScope() : active(std::this_thread::get_id() == g_render_thread_id) {
        if (active) t0 = std::chrono::steady_clock::now();
    }
    ~RenderSyncScope() {
        if (active) {
            auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
            g_render_sync_us.fetch_add(us, std::memory_order_relaxed);
        }
    }
};

// --- Exceptions / signaux asynchrones (kernel_exception.cpp) -------------
struct HostThreadObj;
bool has_pending_exception();
void deliver_pending_exception_on_current_thread();
void init_signal_trampoline(uint8_t* pool_page, size_t& pool_offset);

// Marque le thread courant comme "en attente HLE" pour qu'un signal puisse le reveiller
struct ScopedWaitGuard {
    explicit ScopedWaitGuard(std::function<void()> wake);
    ~ScopedWaitGuard();
    std::shared_ptr<HostThreadObj> m_obj;
};

// --- Threads (kernel_pthread.cpp) ----------------------------------------
void record_main_thread_info(uintptr_t tcb_addr);

// --- VideoOut (sce_videoout.cpp) -----------------------------------------
extern std::atomic<uint64_t> g_last_flip_arg;
void notify_flip_events(int64_t flipArg);

// --- Stubs generiques (sce_misc.cpp) -------------------------------------
int SYSV_ABI hle_sceCommonStubZero();
int SYSV_ABI hle_sceCommonStubMinusOne();

// --- Enregistrement des modules ------------------------------------------
// libkernel
void register_kernel_tls(SyscallManager& mgr);
void register_kernel_libc(SyscallManager& mgr);
void register_kernel_process(SyscallManager& mgr);
void register_kernel_vfs(SyscallManager& mgr);
void register_kernel_memory(SyscallManager& mgr);
void register_kernel_exception(SyscallManager& mgr);
void register_kernel_pthread(SyscallManager& mgr);
void register_kernel_pthread_sync(SyscallManager& mgr);
void register_kernel_sema(SyscallManager& mgr);
void register_kernel_eventflag(SyscallManager& mgr);
void register_kernel_equeue(SyscallManager& mgr);
void register_kernel_time(SyscallManager& mgr);
// librairies Sce*
void register_sce_sysmodule(SyscallManager& mgr);
void register_sce_systemservice(SyscallManager& mgr);
void register_sce_userservice(SyscallManager& mgr);
void register_sce_rtc(SyscallManager& mgr);
void register_sce_savedata(SyscallManager& mgr);
void register_sce_playgo(SyscallManager& mgr);
void register_sce_videoout(SyscallManager& mgr);
void register_sce_gnmdriver(SyscallManager& mgr);
void register_sce_pad(SyscallManager& mgr);
void register_sce_audio(SyscallManager& mgr);
void register_sce_net(SyscallManager& mgr);
void register_sce_np(SyscallManager& mgr);
void register_sce_dialog(SyscallManager& mgr);
void register_sce_font(SyscallManager& mgr);
void register_sce_fiber(SyscallManager& mgr);
void register_sce_videodec(SyscallManager& mgr);
void register_sce_vr(SyscallManager& mgr);
void register_sce_misc(SyscallManager& mgr);
void register_kernel_libc_ext(SyscallManager& mgr);
void register_sce_system_ext(SyscallManager& mgr);
void register_sce_np_ext(SyscallManager& mgr);
void register_sce_net_ext(SyscallManager& mgr);
void register_sce_media_ext(SyscallManager& mgr);
void register_sce_nptoolkit(SyscallManager& mgr);
void register_sce_stubfix(SyscallManager& mgr);

// --- va_list System V et formatage printf (kernel_libc.cpp) ---------------
struct SysvVaList {
    uint32_t gp_offset;
    uint32_t fp_offset;
    uint8_t* overflow_arg_area;
    uint8_t* reg_save_area;
};
struct SysvRegSave { uint64_t gp[6]; double fp[16]; }; // fp : 8 slots de 16 octets
uint64_t sysv_next_gp(SysvVaList* ap);
double sysv_next_fp(SysvVaList* ap);
// Formate fmt avec les arguments de ap ; renvoie la longueur complete (comme snprintf).
int sysv_format(char* out, size_t n, const char* fmt, SysvVaList* ap);
std::string sysv_format_str(const char* fmt, SysvVaList* ap);

// --- VFS (kernel_vfs.cpp) ---------------------------------------------------
// Chemin PS4 (/app0, /savedata0, /temp0...) -> chemin hote.
std::string vfs_translate_path(const char* ps4_path);
// Dossier hote des donnees utilisateur du jeu (sauvegardes...).
std::string vfs_user_base();
// Associe un prefixe PS4 (ex. "/savedata1") a un dossier hote ; host_dir vide = demontage.
void vfs_set_mount(const std::string& ps4_prefix, const std::string& host_dir);
// Ferme fd s'il s'agit d'un socket (sce_net_ext.cpp) ; false sinon.
bool net_close_if_socket(int fd);

} // namespace Kernel
