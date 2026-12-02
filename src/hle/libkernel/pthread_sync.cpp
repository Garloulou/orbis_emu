// =========================================================================
// libkernel : mutex, variables de condition et rwlocks (POSIX + scePthread)
// =========================================================================

#include "hle/hle_internal.h"

namespace Kernel {

// =========================================================================
// Multithreaded Synchronization (Mutex, Cond, RwLock, Sema, EventFlag, Equeue)
// =========================================================================

struct HostMutexObj {
    uint8_t guest_header[128]{}; // FreeBSD libthr struct pthread_mutex compat (+0x20 m_flags)
    std::recursive_mutex mtx;
    // Attente interruptible : un thread bloque dans mtx.lock() (code hote) ne pouvait pas etre
    // suspendu par le GC (sceKernelRaiseException) -> ESRCH -> sa pile n'etait pas scannee.
    std::mutex wmtx;
    std::condition_variable wcv;
    std::atomic<int> waiters{0};
    std::atomic<uint32_t> owner_tid{0};
    std::atomic<int> rec_count{0};
    int type{1}; // 1=ERRORCHECK (defaut FreeBSD/PS4), 2=RECURSIVE, 3=NORMAL, 4=ADAPTIVE_NP
};

static std::mutex g_sync_map_mutex;
static std::unordered_map<void*, std::shared_ptr<HostMutexObj>> g_mutex_map;

static std::shared_ptr<HostMutexObj> get_mutex_obj(void* key) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    auto& ptr = g_mutex_map[key];
    if (!ptr) ptr = std::make_shared<HostMutexObj>();
    return ptr;
}

// Verrouillage interruptible : essaie, sinon attend sur wcv en se declarant "en attente HLE"
// (ScopedWaitGuard) et livre les signaux en attente (suspension par le GC Boehm d'IL2CPP).
// deadline par defaut = sans limite. Renvoie false a l'expiration.
static bool mutex_lock_intr(const std::shared_ptr<HostMutexObj>& o,
                            std::chrono::steady_clock::time_point deadline = {}) {
    if (o->mtx.try_lock()) {
        o->owner_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        o->rec_count.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const bool timed = deadline != std::chrono::steady_clock::time_point{};
    o->waiters.fetch_add(1, std::memory_order_acq_rel);
    bool ok = false;
    std::unique_lock<std::mutex> lk(o->wmtx);
    for (;;) {
        if (o->mtx.try_lock()) {
            o->owner_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
            o->rec_count.fetch_add(1, std::memory_order_relaxed);
            ok = true;
            break;
        }
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        const auto now = std::chrono::steady_clock::now();
        if (timed && now >= deadline) break;
        auto until = now + std::chrono::milliseconds(2);
        if (timed && deadline < until) until = deadline;
        ScopedWaitGuard wg([o]() { o->wcv.notify_all(); });
        o->wcv.wait_until(lk, until);
    }
    lk.unlock();
    o->waiters.fetch_sub(1, std::memory_order_acq_rel);
    return ok;
}

static void mutex_unlock_wake(const std::shared_ptr<HostMutexObj>& o) {
    if (o->rec_count.fetch_sub(1, std::memory_order_relaxed) <= 1) {
        o->owner_tid.store(0, std::memory_order_relaxed);
    }
    o->mtx.unlock();
    if (o->waiters.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> g(o->wmtx);
        o->wcv.notify_one();
    }
}

// Verrou pour condition_variable_any : la reprise du mutex au reveil d'une attente sur
// variable de condition est elle aussi interruptible.
struct IntrLock {
    std::shared_ptr<HostMutexObj> o;
    void lock() { mutex_lock_intr(o); }
    void unlock() { mutex_unlock_wake(o); }
};

static int SYSV_ABI hle_pthread_mutexattr_init(void* attr) {
    if (attr) *static_cast<int*>(attr) = 1; // FreeBSD PTHREAD_MUTEX_DEFAULT = ERRORCHECK
    return 0;
}
static int SYSV_ABI hle_pthread_mutexattr_settype(void* attr, int type) {
    if (attr) *static_cast<int*>(attr) = type;
    return 0;
}
static int SYSV_ABI hle_pthread_mutexattr_setprotocol(void* attr, int proto) { (void)attr; (void)proto; return 0; }
static int SYSV_ABI hle_pthread_mutexattr_destroy(void* attr) { (void)attr; return 0; }

static int SYSV_ABI hle_pthread_mutex_init(void* mutex, const void* attr) {
    if (!mutex) return 22;
    auto obj = std::make_shared<HostMutexObj>();
    if (attr) obj->type = *static_cast<const int*>(attr);
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        g_mutex_map[mutex] = obj;
    }
    // Sur Orbis OS, ScePthreadMutex est un pointeur vers struct pthread_mutex (dereference par libc.prx a +0x20)
    void* hdr = obj->guest_header;
    std::memcpy(mutex, &hdr, sizeof(hdr));
    return 0;
}

static int SYSV_ABI hle_scePthreadMutexInit(void* mutex, const void* attr, const char* name) {
    (void)name;
    return hle_pthread_mutex_init(mutex, attr) == 0 ? 0 : -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_mutex_lock(void* mutex) {
    TRACE_WAIT("pthread_mutex_lock", mutex);
    if (!mutex) return 22;
    auto obj = get_mutex_obj(mutex);
    if (obj->type != 2 && obj->owner_tid.load(std::memory_order_relaxed) == GetCurrentThreadId()
        && obj->rec_count.load(std::memory_order_relaxed) > 0) {
        return 11; // EDEADLK (FreeBSD)
    }
    mutex_lock_intr(obj);
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_scePthreadMutexLock(void* mutex) {
    TRACE_WAIT("scePthreadMutexLock", mutex);
    int r = hle_pthread_mutex_lock(mutex);
    if (r == 0) return 0;
    if (r == 11) return -0x7FFDFFF5; // SCE_KERNEL_ERROR_EDEADLK (0x8002000b)
    return -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_mutex_trylock(void* mutex) {
    if (!mutex) return 22;
    auto obj = get_mutex_obj(mutex);
    bool acquired = obj->mtx.try_lock();
    if (acquired) {
        obj->owner_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        obj->rec_count.fetch_add(1, std::memory_order_relaxed);
    }
    restore_current_tcb_fs();
    return acquired ? 0 : 16; // EBUSY
}

static int SYSV_ABI hle_scePthreadMutexTrylock(void* mutex) {
    return (hle_pthread_mutex_trylock(mutex) == 0) ? 0 : -0x7FFDFFF0; // SCE_KERNEL_ERROR_EBUSY
}

// scePthreadMutexTimedlock(mutex, usec) : SCE_KERNEL_ERROR_ETIMEDOUT (0x8002003C) a l'expiration
static int SYSV_ABI hle_scePthreadMutexTimedlock(void* mutex, uint32_t usec) {
    TRACE_WAIT("scePthreadMutexTimedlock", mutex);
    if (!mutex) return -0x7FFDFFEA;
    auto obj = get_mutex_obj(mutex);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(usec);
    const bool acquired = mutex_lock_intr(obj, deadline);
    restore_current_tcb_fs();
    return acquired ? 0 : static_cast<int>(0x8002003C);
}

static int SYSV_ABI hle_pthread_mutex_unlock(void* mutex) {
    if (!mutex) return 22;
    auto obj = get_mutex_obj(mutex);
    mutex_unlock_wake(obj);
    return 0;
}

static int SYSV_ABI hle_scePthreadMutexUnlock(void* mutex) {
    return hle_pthread_mutex_unlock(mutex) == 0 ? 0 : -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_mutex_destroy(void* mutex) {
    if (!mutex) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_mutex_map.erase(mutex);
    return 0;
}

static int SYSV_ABI hle_scePthreadMutexDestroy(void* mutex) {
    return hle_pthread_mutex_destroy(mutex) == 0 ? 0 : -0x7FFDFFEA;
}

// --- Condition Variables ---
struct HostCondObj {
    std::condition_variable_any cv;
    std::atomic<uint64_t> seq{0};
};
static std::unordered_map<void*, std::shared_ptr<HostCondObj>> g_cond_map;

static std::shared_ptr<HostCondObj> get_cond_obj(void* key) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    auto& ptr = g_cond_map[key];
    if (!ptr) ptr = std::make_shared<HostCondObj>();
    return ptr;
}

static int SYSV_ABI hle_pthread_condattr_init(void* attr) { (void)attr; return 0; }
static int SYSV_ABI hle_pthread_condattr_destroy(void* attr) { (void)attr; return 0; }

static int SYSV_ABI hle_pthread_cond_init(void* cond, const void* attr) {
    (void)attr;
    if (!cond) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_cond_map[cond] = std::make_shared<HostCondObj>();
    return 0;
}

static int SYSV_ABI hle_scePthreadCondInit(void* cond, const void* attr, const char* name) {
    (void)name;
    return hle_pthread_cond_init(cond, attr) == 0 ? 0 : -0x7FFDFFEA;
}

static bool jobdbg_cond(const void* c);
static int SYSV_ABI hle_pthread_cond_wait(void* cond, void* mutex) {
    TRACE_WAIT("pthread_cond_wait", cond);
    struct JD { void* c; void* m; ~JD() { if (jobdbg_cond(c)) std::cout << "[JOBDBG] reveil cond=" << c << " tid=" << GetCurrentThreadId() << "\n"; } } jd{cond, mutex};
    if (jobdbg_cond(cond)) std::cout << "[JOBDBG] attente cond=" << cond << " mutex=" << mutex << " tid=" << GetCurrentThreadId() << "\n";
    RenderSyncScope rss;
    if (!cond || !mutex) return 22;
    auto c = get_cond_obj(cond);
    auto m = get_mutex_obj(mutex);
    for (;;) {
        if (has_pending_exception()) {
            mutex_unlock_wake(m);
            deliver_pending_exception_on_current_thread();
            mutex_lock_intr(m);
        }
        uint64_t seq = c->seq.load(std::memory_order_acquire);
        {
            ScopedWaitGuard wg([c]() { c->cv.notify_all(); });
            if (!has_pending_exception()) {
                IntrLock il{m};
                c->cv.wait(il);
            }
        }
        if (has_pending_exception()) {
            mutex_unlock_wake(m);
            deliver_pending_exception_on_current_thread();
            mutex_lock_intr(m);
            if (c->seq.load(std::memory_order_acquire) != seq) break;
            continue;
        }
        break;
    }
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_scePthreadCondWait(void* cond, void* mutex) {
    TRACE_WAIT("scePthreadCondWait", cond);
    return hle_pthread_cond_wait(cond, mutex) == 0 ? 0 : -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_cond_timedwait(void* cond, void* mutex, const void* abstime) {
    TRACE_WAIT("pthread_cond_timedwait", cond);
    RenderSyncScope rss;
    if (!cond || !mutex) return 22;
    if (!abstime) return hle_pthread_cond_wait(cond, mutex);
    auto c = get_cond_obj(cond);
    auto m = get_mutex_obj(mutex);
    const auto* ts = reinterpret_cast<const ps4_timespec_t*>(abstime);
    auto tp = std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds(ts->tv_sec) + std::chrono::nanoseconds(ts->tv_nsec)));
    for (;;) {
        if (has_pending_exception()) {
            mutex_unlock_wake(m);
            deliver_pending_exception_on_current_thread();
            mutex_lock_intr(m);
        }
        uint64_t seq = c->seq.load(std::memory_order_acquire);
        std::cv_status st = std::cv_status::no_timeout;
        {
            ScopedWaitGuard wg([c]() { c->cv.notify_all(); });
            if (!has_pending_exception()) {
                IntrLock il{m};
                st = c->cv.wait_until(il, tp);
            }
        }
        if (has_pending_exception()) {
            mutex_unlock_wake(m);
            deliver_pending_exception_on_current_thread();
            mutex_lock_intr(m);
            if (c->seq.load(std::memory_order_acquire) != seq) {
                restore_current_tcb_fs();
                return 0;
            }
            if (std::chrono::system_clock::now() >= tp) {
                restore_current_tcb_fs();
                return 60;
            }
            continue;
        }
        if (st != std::cv_status::timeout &&
            c->seq.load(std::memory_order_acquire) == seq &&
            std::chrono::system_clock::now() < tp) {
            continue;
        }
        restore_current_tcb_fs();
        return (st == std::cv_status::timeout) ? 60 : 0; // FreeBSD ETIMEDOUT = 60
    }
}

static int SYSV_ABI hle_scePthreadCondTimedwait(void* cond, void* mutex, uint32_t usec) {
    TRACE_WAIT("scePthreadCondTimedwait", cond);
    if (!cond || !mutex) return -0x7FFDFFEA;
    static const bool s_tw = std::getenv("ORBIS_TRACE_WAIT") != nullptr;
    struct TimeoutLog { void* c; uint32_t us; uint64_t ret; bool* to; ~TimeoutLog() { if (*to) std::cout << "[TL] TIMEOUT scePthreadCondTimedwait cond=" << c << " us=" << us << " ret=0x" << std::hex << ret << std::dec << "\n"; } };
    bool timed_out = false;
    TimeoutLog tlog{cond, usec, reinterpret_cast<uint64_t>(__builtin_return_address(0)), &timed_out};
    auto c = get_cond_obj(cond);
    auto m = get_mutex_obj(mutex);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(usec);
    for (;;) {
        if (has_pending_exception()) {
            mutex_unlock_wake(m);
            deliver_pending_exception_on_current_thread();
            mutex_lock_intr(m);
        }
        uint64_t seq = c->seq.load(std::memory_order_acquire);
        std::cv_status st = std::cv_status::no_timeout;
        {
            ScopedWaitGuard wg([c]() { c->cv.notify_all(); });
            if (!has_pending_exception()) {
                IntrLock il{m};
                st = c->cv.wait_until(il, deadline);
            }
        }
        if (has_pending_exception()) {
            mutex_unlock_wake(m);
            deliver_pending_exception_on_current_thread();
            mutex_lock_intr(m);
            if (c->seq.load(std::memory_order_acquire) != seq) {
                restore_current_tcb_fs();
                return 0;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                restore_current_tcb_fs();
                return -0x7FFDFFC4;
            }
            continue;
        }
        if (st != std::cv_status::timeout &&
            c->seq.load(std::memory_order_acquire) == seq &&
            std::chrono::steady_clock::now() < deadline) {
            continue;
        }
        restore_current_tcb_fs();
        if (st == std::cv_status::timeout && s_tw) timed_out = true;
        return (st == std::cv_status::timeout) ? -0x7FFDFFC4 : 0; // SCE_KERNEL_ERROR_ETIMEDOUT = 0x8002003C
    }
}

static bool jobdbg_cond(const void* c) {
    static const bool on = std::getenv("ORBIS_PT_JOBDBG") != nullptr;
    const uint64_t a = reinterpret_cast<uint64_t>(c);
    return on && a >= 0x1000520000ULL && a < 0x1000521000ULL;
}
static int SYSV_ABI hle_pthread_cond_signal(void* cond) {
    if (!cond) return 22;
    if (jobdbg_cond(cond)) std::cout << "[JOBDBG] signal cond=" << cond << " ret=0x" << std::hex << reinterpret_cast<uint64_t>(__builtin_return_address(0)) << std::dec << " tid=" << GetCurrentThreadId() << "\n";
    auto c = get_cond_obj(cond);
    c->seq.fetch_add(1, std::memory_order_release);
    c->cv.notify_one();
    return 0;
}

static int SYSV_ABI hle_pthread_cond_broadcast(void* cond) {
    if (!cond) return 22;
    if (jobdbg_cond(cond)) std::cout << "[JOBDBG] broadcast cond=" << cond << " ret=0x" << std::hex << reinterpret_cast<uint64_t>(__builtin_return_address(0)) << std::dec << " tid=" << GetCurrentThreadId() << "\n";
    auto c = get_cond_obj(cond);
    c->seq.fetch_add(1, std::memory_order_release);
    c->cv.notify_all();
    return 0;
}

static int SYSV_ABI hle_pthread_cond_destroy(void* cond) {
    if (!cond) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_cond_map.erase(cond);
    return 0;
}

// --- RwLocks ---
struct HostRwLockObj {
    std::shared_mutex mtx;
    std::atomic<bool> write_locked{false};
};
static std::unordered_map<void*, std::shared_ptr<HostRwLockObj>> g_rwlock_map;

static std::shared_ptr<HostRwLockObj> get_rwlock_obj(void* key) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    auto& ptr = g_rwlock_map[key];
    if (!ptr) ptr = std::make_shared<HostRwLockObj>();
    return ptr;
}

static int SYSV_ABI hle_pthread_rwlock_init(void* rw, const void* attr) {
    (void)attr;
    if (!rw) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_rwlock_map[rw] = std::make_shared<HostRwLockObj>();
    return 0;
}

static int SYSV_ABI hle_scePthreadRwlockInit(void* rw, const void* attr, const char* name) {
    (void)name;
    return hle_pthread_rwlock_init(rw, attr);
}

// Attente interruptible sur rwlock (cf. mutex_lock_intr) : sondage court, signaux livres.
template <typename TryFn>
static void rwlock_wait_intr(TryFn try_fn) {
    if (try_fn()) return;
    for (;;) {
        if (has_pending_exception()) deliver_pending_exception_on_current_thread();
        if (try_fn()) return;
        ScopedWaitGuard wg([]() {});
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

static int SYSV_ABI hle_pthread_rwlock_rdlock(void* rw) {
    if (!rw) return 22;
    auto obj = get_rwlock_obj(rw);
    rwlock_wait_intr([&]() { return obj->mtx.try_lock_shared(); });
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_pthread_rwlock_tryrdlock(void* rw) {
    if (!rw) return 22;
    bool ok = get_rwlock_obj(rw)->mtx.try_lock_shared();
    restore_current_tcb_fs();
    return ok ? 0 : 16;
}

static int SYSV_ABI hle_pthread_rwlock_wrlock(void* rw) {
    if (!rw) return 22;
    auto obj = get_rwlock_obj(rw);
    rwlock_wait_intr([&]() { return obj->mtx.try_lock(); });
    obj->write_locked = true;
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_pthread_rwlock_trywrlock(void* rw) {
    if (!rw) return 22;
    auto obj = get_rwlock_obj(rw);
    bool ok = obj->mtx.try_lock();
    if (ok) obj->write_locked = true;
    restore_current_tcb_fs();
    return ok ? 0 : 16;
}

static int SYSV_ABI hle_pthread_rwlock_unlock(void* rw) {
    if (!rw) return 22;
    auto obj = get_rwlock_obj(rw);
    if (obj->write_locked.exchange(false)) obj->mtx.unlock();
    else obj->mtx.unlock_shared();
    return 0;
}

static int SYSV_ABI hle_pthread_rwlock_destroy(void* rw) {
    if (!rw) return 22;
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    g_rwlock_map.erase(rw);
    return 0;
}

// =========================================================================
// pthread_barrier / scePthreadBarrier
// =========================================================================
struct BarrierObj {
    std::mutex mtx;
    std::condition_variable cv;
    uint32_t count = 1;
    uint32_t arrived = 0;
    uint64_t generation = 0;
};
static std::unordered_map<void*, std::shared_ptr<BarrierObj>> g_barrier_map;

static int SYSV_ABI hle_pthread_barrierattr_init(void* attr) { if (!attr) return 22; *reinterpret_cast<int32_t*>(attr) = 0; return 0; }
static int SYSV_ABI hle_pthread_barrierattr_destroy(void* attr) { (void)attr; return 0; }

static int SYSV_ABI hle_pthread_barrier_init(void* barrier, const void* attr, uint32_t count) {
    (void)attr;
    if (!barrier || count == 0) return 22;
    auto obj = std::make_shared<BarrierObj>();
    obj->count = count;
    std::lock_guard<std::mutex> lk(g_sync_map_mutex);
    g_barrier_map[barrier] = obj;
    return 0;
}

static int SYSV_ABI hle_scePthreadBarrierInit(void* barrier, const void* attr, uint32_t count, const char* name) {
    (void)name;
    return hle_pthread_barrier_init(barrier, attr, count) == 0 ? 0 : -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_barrier_destroy(void* barrier) {
    if (!barrier) return 22;
    std::lock_guard<std::mutex> lk(g_sync_map_mutex);
    g_barrier_map.erase(barrier);
    return 0;
}

static int SYSV_ABI hle_scePthreadBarrierDestroy(void* barrier) {
    return hle_pthread_barrier_destroy(barrier) == 0 ? 0 : -0x7FFDFFEA;
}

static int SYSV_ABI hle_pthread_barrier_wait(void* barrier) {
    if (!barrier) return 22;
    std::shared_ptr<BarrierObj> obj;
    {
        std::lock_guard<std::mutex> lk(g_sync_map_mutex);
        auto it = g_barrier_map.find(barrier);
        if (it == g_barrier_map.end()) return 22;
        obj = it->second;
    }
    std::unique_lock<std::mutex> ulk(obj->mtx);
    uint64_t gen = obj->generation;
    if (++obj->arrived >= obj->count) {
        obj->arrived = 0;
        ++obj->generation;
        ulk.unlock();
        obj->cv.notify_all();
        restore_current_tcb_fs();
        return -1; // PTHREAD_BARRIER_SERIAL_THREAD
    }
    obj->cv.wait(ulk, [&]() { return obj->generation != gen; });
    restore_current_tcb_fs();
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_kernel_pthread_sync(SyscallManager& mgr) {
    REG_HLE("pthread_mutexattr_init", hle_pthread_mutexattr_init);
    REG_HLE("scePthreadMutexattrInit", hle_pthread_mutexattr_init);
    REG_HLE("pthread_mutexattr_settype", hle_pthread_mutexattr_settype);
    REG_HLE("scePthreadMutexattrSettype", hle_pthread_mutexattr_settype);
    REG_HLE("pthread_mutexattr_setprotocol", hle_pthread_mutexattr_setprotocol);
    REG_HLE("scePthreadMutexattrSetprotocol", hle_pthread_mutexattr_setprotocol);
    REG_HLE("pthread_mutexattr_destroy", hle_pthread_mutexattr_destroy);
    REG_HLE("scePthreadMutexattrDestroy", hle_pthread_mutexattr_destroy);

    REG_HLE("pthread_mutex_init", hle_pthread_mutex_init);
    REG_HLE("scePthreadMutexInit", hle_scePthreadMutexInit);
    REG_HLE("pthread_mutex_lock", hle_pthread_mutex_lock);
    REG_HLE("scePthreadMutexLock", hle_scePthreadMutexLock);
    REG_HLE("pthread_mutex_trylock", hle_pthread_mutex_trylock);
    REG_HLE("scePthreadMutexTrylock", hle_scePthreadMutexTrylock);
    REG_HLE("scePthreadMutexTimedlock", hle_scePthreadMutexTimedlock);
    REG_HLE("pthread_mutex_unlock", hle_pthread_mutex_unlock);
    REG_HLE("scePthreadMutexUnlock", hle_scePthreadMutexUnlock);
    REG_HLE("pthread_mutex_destroy", hle_pthread_mutex_destroy);
    REG_HLE("scePthreadMutexDestroy", hle_scePthreadMutexDestroy);

    REG_HLE("pthread_condattr_init", hle_pthread_condattr_init);
    REG_HLE("scePthreadCondattrInit", hle_pthread_condattr_init);
    REG_HLE("pthread_condattr_destroy", hle_pthread_condattr_destroy);
    REG_HLE("scePthreadCondattrDestroy", hle_pthread_condattr_destroy);
    REG_HLE("pthread_cond_init", hle_pthread_cond_init);
    REG_HLE("scePthreadCondInit", hle_scePthreadCondInit);
    REG_HLE("pthread_cond_wait", hle_pthread_cond_wait);
    REG_HLE("scePthreadCondWait", hle_scePthreadCondWait);
    REG_HLE("pthread_cond_timedwait", hle_pthread_cond_timedwait);
    REG_HLE("scePthreadCondTimedwait", hle_scePthreadCondTimedwait);
    REG_HLE("pthread_cond_signal", hle_pthread_cond_signal);
    REG_HLE("scePthreadCondSignal", hle_pthread_cond_signal);
    REG_HLE("pthread_cond_broadcast", hle_pthread_cond_broadcast);
    REG_HLE("scePthreadCondBroadcast", hle_pthread_cond_broadcast);
    REG_HLE("pthread_cond_destroy", hle_pthread_cond_destroy);
    REG_HLE("scePthreadCondDestroy", hle_pthread_cond_destroy);

    REG_HLE("pthread_rwlock_init", hle_pthread_rwlock_init);
    REG_HLE("scePthreadRwlockInit", hle_scePthreadRwlockInit);
    REG_HLE("pthread_rwlock_rdlock", hle_pthread_rwlock_rdlock);
    REG_HLE("scePthreadRwlockRdlock", hle_pthread_rwlock_rdlock);
    REG_HLE("pthread_rwlock_tryrdlock", hle_pthread_rwlock_tryrdlock);
    REG_HLE("scePthreadRwlockTryrdlock", hle_pthread_rwlock_tryrdlock);
    REG_HLE("pthread_rwlock_wrlock", hle_pthread_rwlock_wrlock);
    REG_HLE("scePthreadRwlockWrlock", hle_pthread_rwlock_wrlock);
    REG_HLE("pthread_rwlock_trywrlock", hle_pthread_rwlock_trywrlock);
    REG_HLE("scePthreadRwlockTrywrlock", hle_pthread_rwlock_trywrlock);
    REG_HLE("pthread_rwlock_unlock", hle_pthread_rwlock_unlock);
    REG_HLE("scePthreadRwlockUnlock", hle_pthread_rwlock_unlock);
    REG_HLE("pthread_rwlock_destroy", hle_pthread_rwlock_destroy);
    REG_HLE("scePthreadRwlockDestroy", hle_pthread_rwlock_destroy);

    REG_HLE("pthread_barrierattr_init", hle_pthread_barrierattr_init);
    REG_HLE("scePthreadBarrierattrInit", hle_pthread_barrierattr_init);
    REG_HLE("pthread_barrierattr_destroy", hle_pthread_barrierattr_destroy);
    REG_HLE("scePthreadBarrierattrDestroy", hle_pthread_barrierattr_destroy);
    REG_HLE("pthread_barrier_init", hle_pthread_barrier_init);
    REG_HLE("scePthreadBarrierInit", hle_scePthreadBarrierInit);
    REG_HLE("pthread_barrier_wait", hle_pthread_barrier_wait);
    REG_HLE("scePthreadBarrierWait", hle_pthread_barrier_wait);
    REG_HLE("pthread_barrier_destroy", hle_pthread_barrier_destroy);
    REG_HLE("scePthreadBarrierDestroy", hle_scePthreadBarrierDestroy);
}

} // namespace Kernel
