#pragma once
// =========================================================================
// Etat interne des threads PS4 emules (partage entre kernel_pthread.cpp,
// kernel_exception.cpp et kernel_time.cpp)
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

struct HostThreadAttr {
    int detachstate = 0; // 0=JOINABLE, 1=DETACHED
    void* stackaddr = nullptr;
    size_t stacksize = 2 * 1024 * 1024;
    std::string name;
    uint64_t affinity = 0x7F; // coeurs autorises (PS4 : 7 coeurs pour les jeux)
    int32_t prio = 700;       // SCE_KERNEL_PRIO_FIFO_DEFAULT
    int32_t policy = 1;       // SCHED_FIFO
    int32_t inherit = 0;      // PTHREAD_EXPLICIT_SCHED
};

struct HostThreadObj {
    uintptr_t id = 0;
    uintptr_t tcb_addr = 0;
    void* stack_addr = nullptr;
    size_t stack_size = 2 * 1024 * 1024;
#ifdef _WIN32
    HANDLE native_handle = nullptr;
#else
    pthread_t native_pthread{};
    bool has_native_pthread = false;
#endif
    std::mutex mtx;
    std::condition_variable cv;
    bool finished = false;
    bool detached = false;
    void* retval = nullptr;

    // Etat pour livraison asynchrone des signaux / exceptions (sceKernelRaiseException)
    std::mutex wait_mtx;
    std::condition_variable sleep_cv;
    std::function<void()> wake_fn;
    std::atomic<int> pending_sig{0};
    std::atomic<bool> in_hle_wait{false};
    std::atomic<bool> ready{false};
    std::atomic<uint64_t> affinity{0x7F}; // scePthreadSetaffinity / attribut a la creation
    std::atomic<int32_t> prio{700};
    std::atomic<int32_t> policy{1};
    char thread_name[32] = "main";

    ~HostThreadObj() {
#ifdef _WIN32
        if (native_handle) {
            CloseHandle(native_handle);
            native_handle = nullptr;
        }
#endif
    }
};

// Definis dans kernel_pthread.cpp
extern std::mutex g_thread_mutex;
extern std::unordered_map<uintptr_t, std::shared_ptr<HostThreadObj>> g_threads;
extern thread_local std::shared_ptr<HostThreadObj> t_this_thread;

void get_current_thread_stack_bounds(void*& out_low, size_t& out_size);
// Coeur "courant" du thread appelant, deduit de son masque d'affinite (sceKernelGetCurrentCpu)
int current_thread_cpu();

} // namespace Kernel
