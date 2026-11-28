// =========================================================================
// libkernel : event flags (sceKernel*EventFlag)
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static std::mutex g_sync_map_mutex; // protege les tables de ce module

// --- EventFlags ---
struct HostEventFlagObj {
    std::mutex mtx;
    std::condition_variable cv;
    uint64_t bitPattern = 0;
    int waiters = 0;          // threads en attente (sceKernelCancelEventFlag)
    uint64_t cancel_gen = 0;  // incremente a chaque annulation
};
static std::unordered_map<uintptr_t, std::shared_ptr<HostEventFlagObj>> g_ef_map;
static std::atomic<uintptr_t> g_next_ef_id{0x7000};

static int SYSV_ABI hle_sceKernelCreateEventFlag(uintptr_t* ef, const char* name, uint32_t attr, uint64_t initPattern, const void* opt) {
    (void)name; (void)attr; (void)opt;
    if (!ef) return -0x7FFDFFEA;
    auto obj = std::make_shared<HostEventFlagObj>();
    obj->bitPattern = initPattern;
    uintptr_t id = g_next_ef_id.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        g_ef_map[id] = std::move(obj);
    }
    *ef = id;
    return 0;
}

static int SYSV_ABI hle_sceKernelSetEventFlag(uintptr_t ef, uint64_t bitPattern) {
    TRACE_TICK("SetEventFlag");
    std::shared_ptr<HostEventFlagObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_ef_map.find(ef);
        if (it == g_ef_map.end()) return -0x7FFDFFFD;
        obj = it->second;
    }
    {
        std::lock_guard<std::mutex> lk(obj->mtx);
        obj->bitPattern |= bitPattern;
    }
    obj->cv.notify_all();
    return 0;
}

static int SYSV_ABI hle_sceKernelClearEventFlag(uintptr_t ef, uint64_t bitPattern) {
    std::shared_ptr<HostEventFlagObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_ef_map.find(ef);
        if (it == g_ef_map.end()) return -0x7FFDFFFD;
        obj = it->second;
    }
    std::lock_guard<std::mutex> lk(obj->mtx);
    obj->bitPattern &= bitPattern;
    return 0;
}

static int SYSV_ABI hle_sceKernelWaitEventFlag(uintptr_t ef, uint64_t bitPattern, uint32_t waitMode, uint64_t* resultPat, uint32_t* pTimeout) {
    TRACE_WAIT("sceKernelWaitEventFlag", ef);
    RenderSyncScope rss;
    std::shared_ptr<HostEventFlagObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_ef_map.find(ef);
        if (it == g_ef_map.end()) return -0x7FFDFFFD;
        obj = it->second;
    }
    auto matches = [&](uint64_t cur) -> bool {
        // SDK : WAITMODE_AND = 0x01, WAITMODE_OR = 0x02 (0x01 etait traite a tort comme OR,
        // ce qui reveillait les attentes AND des qu'un seul bit etait positionne)
        if (waitMode & 0x02) return (cur & bitPattern) != 0; // SCE_KERNEL_EVF_WAITMODE_OR
        return (cur & bitPattern) == bitPattern;            // SCE_KERNEL_EVF_WAITMODE_AND
    };

    auto deadline = pTimeout
        ? (std::chrono::steady_clock::now() + std::chrono::microseconds(*pTimeout))
        : std::chrono::steady_clock::time_point::max();
    std::unique_lock<std::mutex> lk(obj->mtx);
    const uint64_t my_gen = obj->cancel_gen;
    struct WaiterCount { HostEventFlagObj* o; WaiterCount(HostEventFlagObj* x) : o(x) { ++o->waiters; } ~WaiterCount() { --o->waiters; } } wc(obj.get());
    for (;;) {
        if (obj->cancel_gen != my_gen) { restore_current_tcb_fs(); return static_cast<int>(0x80020055); } // ECANCELED
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (matches(obj->bitPattern)) {
            break;
        }
        bool ok = true;
        {
            ScopedWaitGuard wg([obj]() { obj->cv.notify_all(); });
            if (pTimeout) {
                ok = obj->cv.wait_until(lk, deadline, [&]() { return matches(obj->bitPattern) || has_pending_exception() || obj->cancel_gen != my_gen; });
            } else {
                obj->cv.wait(lk, [&]() { return matches(obj->bitPattern) || has_pending_exception() || obj->cancel_gen != my_gen; });
            }
        }
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (!ok && pTimeout && std::chrono::steady_clock::now() >= deadline) {
            if (resultPat) *resultPat = obj->bitPattern;
            if (std::getenv("ORBIS_TRACE_WAIT")) std::cout << "[WAIT_TRACE] TIMEOUT WaitEventFlag ef=0x" << std::hex << ef << " pat=0x" << bitPattern << " mode=0x" << waitMode << " cur=0x" << obj->bitPattern << std::dec << " t=" << *pTimeout << "us\n";
            *pTimeout = 0;
            restore_current_tcb_fs();
            return -0x7FFDFFC4;
        }
    }
    if (pTimeout) {
        auto now = std::chrono::steady_clock::now();
        int64_t rem = (deadline > now) ? std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count() : 0;
        *pTimeout = static_cast<uint32_t>(std::min<int64_t>(rem, UINT32_MAX));
    }
    if (resultPat) *resultPat = obj->bitPattern;
    if (waitMode & 0x10) obj->bitPattern = 0;                 // CLEAR_ALL
    else if (waitMode & 0x20) obj->bitPattern &= ~bitPattern; // CLEAR_PAT
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceKernelPollEventFlag(uintptr_t ef, uint64_t bitPattern, uint32_t waitMode, uint64_t* resultPat) {
    uint32_t timeout = 0;
    int r = hle_sceKernelWaitEventFlag(ef, bitPattern, waitMode, resultPat, &timeout);
    // Poll ne doit pas renvoyer ETIMEDOUT mais EBUSY (0x80020010) si la condition n'est pas remplie
    return (r == -0x7FFDFFC4) ? -0x7FFDFFF0 : r;
}

// sceKernelCancelEventFlag(ef, setPattern, numWaitThreads*) : reveille toutes les attentes
// avec SCE_KERNEL_ERROR_ECANCELED et fixe le nouveau motif
static int SYSV_ABI hle_sceKernelCancelEventFlag(uintptr_t ef, uint64_t setPattern, int* numWaitThreads) {
    std::shared_ptr<HostEventFlagObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_ef_map.find(ef);
        if (it == g_ef_map.end()) return -0x7FFDFFFD;
        obj = it->second;
    }
    {
        std::lock_guard<std::mutex> lk(obj->mtx);
        if (numWaitThreads) *numWaitThreads = obj->waiters;
        obj->bitPattern = setPattern;
        ++obj->cancel_gen;
    }
    obj->cv.notify_all();
    return 0;
}
static int SYSV_ABI hle_sceKernelDeleteEventFlag(uintptr_t ef) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    if (g_ef_map.erase(ef) == 0) {
        HLE_ERR("EventFlag", "sceKernelDeleteEventFlag handle invalide 0x" << std::hex << ef << std::dec);
        return -0x7FFDFFFD;
    }
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_kernel_eventflag(SyscallManager& mgr) {
    REG_HLE("sceKernelCreateEventFlag", hle_sceKernelCreateEventFlag);
    REG_HLE("sceKernelSetEventFlag", hle_sceKernelSetEventFlag);
    REG_HLE("sceKernelClearEventFlag", hle_sceKernelClearEventFlag);
    REG_HLE("sceKernelWaitEventFlag", hle_sceKernelWaitEventFlag);
    REG_HLE("sceKernelPollEventFlag", hle_sceKernelPollEventFlag);
    REG_HLE("sceKernelDeleteEventFlag", hle_sceKernelDeleteEventFlag);
    REG_HLE("sceKernelCancelEventFlag", hle_sceKernelCancelEventFlag);
}

} // namespace Kernel
