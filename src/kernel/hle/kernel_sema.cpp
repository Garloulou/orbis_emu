// =========================================================================
// libkernel : semaphores POSIX (sem_*) et sceKernel*Sema
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static std::mutex g_sync_map_mutex; // protege les tables de ce module

// --- Semaphores (POSIX sem_* & PS4 sceKernel*Sema) ---
struct HostSemaObj {
    std::mutex mtx;
    std::condition_variable cv;
    int count = 0;
    int max_count = 0x7FFFFFFF;
};
static std::unordered_map<void*, std::shared_ptr<HostSemaObj>> g_posix_sema_map;
static std::unordered_map<uintptr_t, std::shared_ptr<HostSemaObj>> g_kernel_sema_map;
static std::atomic<uintptr_t> g_next_sema_id{0x6000};

static int SYSV_ABI hle_sem_init(void* sem, int pshared, unsigned int value) {
    (void)pshared;
    if (!sem) return -1;
    auto obj = std::make_shared<HostSemaObj>();
    obj->count = static_cast<int>(value);
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_posix_sema_map[sem] = std::move(obj);
    return 0;
}

static int SYSV_ABI hle_sem_destroy(void* sem) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_posix_sema_map.erase(sem);
    return 0;
}

static std::shared_ptr<HostSemaObj> get_posix_sema(void* sem) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    auto& p = g_posix_sema_map[sem];
    if (!p) p = std::make_shared<HostSemaObj>();
    return p;
}

static int SYSV_ABI hle_sem_wait(void* sem) {
    TRACE_WAIT("sem_wait", sem);
    if (!sem) return -1;
    auto s = get_posix_sema(sem);
    std::unique_lock<std::mutex> lk(s->mtx);
    for (;;) {
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (s->count > 0) {
            s->count--;
            restore_current_tcb_fs();
            return 0;
        }
        {
            ScopedWaitGuard wg([s]() { s->cv.notify_all(); });
            s->cv.wait(lk, [&]() { return s->count > 0 || has_pending_exception(); });
        }
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
        }
    }
}

// sem_timedwait(sem, abstime CLOCK_REALTIME) : -1 + errno ETIMEDOUT (60) a l'expiration
static int SYSV_ABI hle_sem_timedwait(void* sem, const ps4_timespec_t* abstime) {
    TRACE_WAIT("sem_timedwait", sem);
    if (!sem) { t_errno = 22; return -1; }
    if (!abstime) return hle_sem_wait(sem);
    const auto deadline = std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds(abstime->tv_sec) + std::chrono::nanoseconds(abstime->tv_nsec)));
    auto s = get_posix_sema(sem);
    std::unique_lock<std::mutex> lk(s->mtx);
    for (;;) {
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (s->count > 0) {
            s->count--;
            restore_current_tcb_fs();
            return 0;
        }
        if (std::chrono::system_clock::now() >= deadline) {
            t_errno = 60; // ETIMEDOUT FreeBSD
            restore_current_tcb_fs();
            return -1;
        }
        ScopedWaitGuard wg([s]() { s->cv.notify_all(); });
        s->cv.wait_until(lk, deadline, [&]() { return s->count > 0 || has_pending_exception(); });
    }
}

static int SYSV_ABI hle_sem_getvalue(void* sem, int* value) {
    if (!sem || !value) return -1;
    auto s = get_posix_sema(sem);
    std::lock_guard<std::mutex> lk(s->mtx);
    *value = s->count;
    return 0;
}

static int SYSV_ABI hle_sem_trywait(void* sem) {
    if (!sem) return -1;
    auto s = get_posix_sema(sem);
    std::lock_guard<std::mutex> lk(s->mtx);
    if (s->count > 0) {
        s->count--;
        return 0;
    }
    t_errno = 35; // EAGAIN FreeBSD
    return -1;
}

static int SYSV_ABI hle_sem_post(void* sem) {
    if (!sem) return -1;
    auto s = get_posix_sema(sem);
    {
        std::lock_guard<std::mutex> lk(s->mtx);
        s->count++;
    }
    s->cv.notify_one();
    return 0;
}

static int SYSV_ABI hle_sceKernelCreateSema(uintptr_t* outSema, const char* name, uint32_t attr, int initCount, int maxCount, const void* opt) {
    (void)name; (void)attr; (void)opt;
    if (!outSema) return -0x7FFDFFEA;
    auto obj = std::make_shared<HostSemaObj>();
    obj->count = initCount;
    obj->max_count = maxCount > 0 ? maxCount : 0x7FFFFFFF;
    uintptr_t id = g_next_sema_id.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        g_kernel_sema_map[id] = std::move(obj);
    }
    *outSema = id;
    return 0;
}

static int SYSV_ABI hle_sceKernelWaitSema(uintptr_t sem, int needCount, uint32_t* pTimeout) {
    TRACE_WAIT("sceKernelWaitSema", sem);
    RenderSyncScope rss;
    std::shared_ptr<HostSemaObj> s;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_kernel_sema_map.find(sem);
        if (it == g_kernel_sema_map.end()) return -0x7FFDFFFD;
        s = it->second;
    }
    auto deadline = pTimeout
        ? (std::chrono::steady_clock::now() + std::chrono::microseconds(*pTimeout))
        : std::chrono::steady_clock::time_point::max();
    std::unique_lock<std::mutex> lk(s->mtx);
    for (;;) {
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (s->count >= needCount) {
            s->count -= needCount;
            if (pTimeout) *pTimeout = 0;
            restore_current_tcb_fs();
            return 0;
        }
        bool ok = true;
        {
            ScopedWaitGuard wg([s]() { s->cv.notify_all(); });
            if (pTimeout) {
                ok = s->cv.wait_until(lk, deadline, [&]() { return s->count >= needCount || has_pending_exception(); });
            } else {
                s->cv.wait(lk, [&]() { return s->count >= needCount || has_pending_exception(); });
            }
        }
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (!ok && pTimeout && std::chrono::steady_clock::now() >= deadline) {
            *pTimeout = 0;
            restore_current_tcb_fs();
            return -0x7FFDFFC4; // ETIMEDOUT
        }
    }
}

static int SYSV_ABI hle_sceKernelPollSema(uintptr_t sem, int needCount) {
    std::shared_ptr<HostSemaObj> s;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_kernel_sema_map.find(sem);
        if (it == g_kernel_sema_map.end()) return -0x7FFDFFFD;
        s = it->second;
    }
    std::lock_guard<std::mutex> lk(s->mtx);
    if (s->count >= needCount) {
        s->count -= needCount;
        return 0;
    }
    return -0x7FFDFFF0; // EBUSY
}

static int SYSV_ABI hle_sceKernelSignalSema(uintptr_t sem, int signalCount) {
    TRACE_TICK("SignalSema");
    std::shared_ptr<HostSemaObj> s;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_kernel_sema_map.find(sem);
        if (it == g_kernel_sema_map.end()) return -0x7FFDFFFD;
        s = it->second;
    }
    {
        std::lock_guard<std::mutex> lk(s->mtx);
        s->count = std::min(s->max_count, s->count + signalCount);
    }
    s->cv.notify_all();
    return 0;
}

static int SYSV_ABI hle_sceKernelDeleteSema(uintptr_t sem) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_kernel_sema_map.erase(sem);
    return 0;
}

static int SYSV_ABI hle_sceKernelCancelSema(uintptr_t sem, int setCount, int* numWaitThreads) {
    (void)sem; (void)setCount;
    if (numWaitThreads) *numWaitThreads = 0;
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_kernel_sema(SyscallManager& mgr) {
    REG_HLE("sem_init", hle_sem_init);
    REG_HLE("sem_destroy", hle_sem_destroy);
    REG_HLE("sem_wait", hle_sem_wait);
    REG_HLE("sem_timedwait", hle_sem_timedwait);
    REG_HLE("sem_trywait", hle_sem_trywait);
    REG_HLE("sem_post", hle_sem_post);
    REG_HLE("sem_getvalue", hle_sem_getvalue);
    REG_HLE("sceKernelCreateSema", hle_sceKernelCreateSema);
    REG_HLE("sceKernelWaitSema", hle_sceKernelWaitSema);
    REG_HLE("sceKernelPollSema", hle_sceKernelPollSema);
    REG_HLE("sceKernelSignalSema", hle_sceKernelSignalSema);
    REG_HLE("sceKernelDeleteSema", hle_sceKernelDeleteSema);
    REG_HLE("sceKernelCancelSema", hle_sceKernelCancelSema);
}

} // namespace Kernel
