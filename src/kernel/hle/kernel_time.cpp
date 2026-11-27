// =========================================================================
// libkernel : horloges, TSC, sommeil
// =========================================================================

#include "kernel/hle/hle_internal.h"
#include "kernel/hle/thread_internal.h"

namespace Kernel {

const std::chrono::steady_clock::time_point g_start_time = std::chrono::steady_clock::now();
std::atomic<uint64_t> g_render_sync_us{0};

// =========================================================================
// Time, Timers, TSC & Sleep
// =========================================================================

std::atomic<uint64_t> g_prof_sleep_us{0};
std::atomic<uint64_t> g_render_sleep_us{0};
std::thread::id g_render_thread_id{};

// yield "adaptatif" : sur PS4 chaque thread de travail a son coeur et peut tourner a vide
// (boucle yield) sans gener personne. Sur PC, 5 threads qui tournent a vide saturent le CPU
// et affament le thread qui a le vrai travail (P.T. : une image toutes les 4 s). Apres 200
// yields consecutifs (sans pause > 2 ms entre eux), on dort 1 ms au lieu de tourner.
// Bases de temps communes (sceKernelReadTsc a 1 GHz / sceKernelGetProcessTime en us) :
// utilisees aussi par VideoOut pour horodater les flips dans la MEME base.
uint64_t emu_tsc_now() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_start_time).count());
}
uint64_t emu_process_time_us() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_start_time).count());
}

void adaptive_yield() {
    // Note : une version qui dormait 1 ms apres 200 yields ralentissait Pinball (Unity) x4
    // sans aider P.T. -> simple yield.
    std::this_thread::yield();
}

void interruptible_sleep_ns(std::chrono::nanoseconds dur) {
    if (dur.count() <= 0) { adaptive_yield(); return; } // usleep(0) = ceder le CPU
    auto t0 = std::chrono::steady_clock::now();
    bool is_render = (std::this_thread::get_id() == g_render_thread_id);
    static std::atomic<int> s_rlog{0};
    if (is_render && s_rlog.fetch_add(1) < 10) {
        std::cout << "[RENDER_SLEEP] ns=" << dur.count() << "\n";
    }
    auto self = t_this_thread;
    // Sommeils courts (< 1 ms) : Windows ne sait pas dormir moins d'1 ms (souvent 15,6 ms).
    // Les spinlocks des moteurs (ex: Fox Engine de P.T. : usleep(1) en boucle) devenaient
    // des secondes d'attente -> on cede le CPU jusqu'a l'echeance au lieu de dormir.
    if (dur < std::chrono::milliseconds(1)) {
        const auto deadline = t0 + dur;
        do {
            if (self && self->pending_sig.load(std::memory_order_acquire) != 0) {
                deliver_pending_exception_on_current_thread();
            }
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < deadline);
        return;
    }
    if (!self) {
        std::this_thread::sleep_for(dur);
        auto dt = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        g_prof_sleep_us.fetch_add(dt, std::memory_order_relaxed);
        if (is_render) g_render_sleep_us.fetch_add(dt, std::memory_order_relaxed);
        return;
    }
    auto deadline = std::chrono::steady_clock::now() + dur;
    std::unique_lock<std::mutex> lk(self->wait_mtx);
    for (;;) {
        if (self->pending_sig.load(std::memory_order_acquire) != 0) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            if (std::chrono::steady_clock::now() >= deadline) break;
            continue;
        }
        self->in_hle_wait.store(true, std::memory_order_release);
        self->sleep_cv.wait_until(lk, deadline, [&]() {
            return self->pending_sig.load(std::memory_order_acquire) != 0;
        });
        self->in_hle_wait.store(false, std::memory_order_release);
        if (self->pending_sig.load(std::memory_order_acquire) != 0) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            if (std::chrono::steady_clock::now() >= deadline) break;
            continue;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
    }
    auto dt = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    g_prof_sleep_us.fetch_add(dt, std::memory_order_relaxed);
    if (is_render) g_render_sleep_us.fetch_add(dt, std::memory_order_relaxed);
}

static int SYSV_ABI hle_sceKernelUsleep(unsigned int usec) {
    TRACE_TICK("sceKernelUsleep");
    interruptible_sleep_ns(std::chrono::microseconds(usec));
    restore_current_tcb_fs();
    return 0;
}

static unsigned int SYSV_ABI hle_sleep(unsigned int sec) {
    interruptible_sleep_ns(std::chrono::seconds(sec));
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_nanosleep(const void* req, void* rem) {
    TRACE_TICK("nanosleep");
    (void)rem;
    if (req) {
        const auto* ts = reinterpret_cast<const int64_t*>(req);
        if (ts[0] > 0 || ts[1] > 0) {
            interruptible_sleep_ns(std::chrono::seconds(ts[0]) + std::chrono::nanoseconds(ts[1]));
        }
    }
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sched_yield() { TRACE_TICK("sched_yield"); adaptive_yield(); return 0; }
static int SYSV_ABI hle_sched_get_priority_max(int policy) { (void)policy; return 767; }
static int SYSV_ABI hle_sched_get_priority_min(int policy) { (void)policy; return 256; }

static uint64_t SYSV_ABI hle_sceKernelGetProcessTime() {
    auto now = std::chrono::steady_clock::now();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now - g_start_time).count());
}

// TSC emule a 1 GHz (1 tick = 1 ns), coherent avec sceKernelGetTscFrequency
static uint64_t SYSV_ABI hle_sceKernelReadTsc() {
    auto now = std::chrono::steady_clock::now();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - g_start_time).count());
}

static uint64_t SYSV_ABI hle_sceKernelGetTscFrequency() {
    return 1000000000ULL;
}

static int SYSV_ABI hle_sceKernelGetCurrentCpu() { return current_thread_cpu(); }

static int SYSV_ABI hle_clock_gettime(int clock_id, void* tp) {
    if (tp) {
        auto* ts = reinterpret_cast<ps4_timespec_t*>(tp);
        if (clock_id == 4 || clock_id == 1) { // MONOTONIC
            auto now = std::chrono::steady_clock::now() - g_start_time;
            auto secs = std::chrono::duration_cast<std::chrono::seconds>(now);
            auto nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs);
            ts->tv_sec = secs.count();
            ts->tv_nsec = nsecs.count();
        } else {
            auto now = std::chrono::system_clock::now().time_since_epoch();
            auto secs = std::chrono::duration_cast<std::chrono::seconds>(now);
            auto nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs);
            ts->tv_sec = secs.count();
            ts->tv_nsec = nsecs.count();
        }
    }
    return 0;
}

static int SYSV_ABI hle_clock_getres(int clock_id, void* res) {
    (void)clock_id;
    if (res) {
        auto* ts = reinterpret_cast<ps4_timespec_t*>(res);
        ts->tv_sec = 0;
        ts->tv_nsec = 1000;
    }
    return 0;
}

static int SYSV_ABI hle_gettimeofday(void* tv, void* tz) {
    (void)tz;
    if (tv) {
        auto now = std::chrono::system_clock::now().time_since_epoch();
        auto secs = std::chrono::duration_cast<std::chrono::seconds>(now);
        auto usecs = std::chrono::duration_cast<std::chrono::microseconds>(now - secs);
        auto* t = reinterpret_cast<int64_t*>(tv);
        t[0] = secs.count();
        t[1] = usecs.count();
    }
    return 0;
}

static uint64_t SYSV_ABI hle_sceKernelGetProcessTimeCounter() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() / 100);
}

static uint64_t SYSV_ABI hle_sceKernelGetProcessTimeCounterFrequency() {
    return 10000000ULL; // 10 MHz (coherent avec division par 100 ns ci-dessus)
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_kernel_time(SyscallManager& mgr) {
    // Temps & Horloges
    REG_HLE("clock_gettime", hle_clock_gettime);
    REG_HLE("sceKernelClockGettime", hle_clock_gettime);
    REG_HLE("clock_getres", hle_clock_getres);
    REG_HLE("gettimeofday", hle_gettimeofday);
    REG_HLE("sceKernelGettimeofday", hle_gettimeofday);
    REG_HLE("nanosleep", hle_nanosleep);
    REG_HLE("_nanosleep", hle_nanosleep);
    REG_HLE("sceKernelNanosleep", hle_nanosleep);
    REG_HLE("usleep", hle_sceKernelUsleep);
    REG_HLE("sleep", hle_sleep);
    REG_HLE("sceKernelUsleep", hle_sceKernelUsleep);
    REG_HLE("sched_yield", hle_sched_yield);
    REG_HLE("sched_get_priority_max", hle_sched_get_priority_max);
    REG_HLE("sched_get_priority_min", hle_sched_get_priority_min);
    REG_HLE("sceKernelGetProcessTime", hle_sceKernelGetProcessTime);
    REG_HLE("sceKernelReadTsc", hle_sceKernelReadTsc);
    REG_HLE("sceKernelGetTscFrequency", hle_sceKernelGetTscFrequency);
    REG_HLE("sceKernelGetCurrentCpu", hle_sceKernelGetCurrentCpu);
    REG_HLE("sceKernelGetProcessTimeCounter", hle_sceKernelGetProcessTimeCounter);
    REG_HLE("sceKernelGetProcessTimeCounterFrequency", hle_sceKernelGetProcessTimeCounterFrequency);
}

} // namespace Kernel
