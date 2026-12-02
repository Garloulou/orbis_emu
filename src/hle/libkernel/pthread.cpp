// =========================================================================
// libkernel : threads POSIX / scePthread, attributs et cles TLS
// =========================================================================

#include "hle/hle_internal.h"
#include "common/log.h"
#include <unordered_set>
#include "hle/libkernel/thread_internal.h"

namespace Kernel {

// =========================================================================
// Real Multithreaded Pthreads (POSIX + scePthread)
// =========================================================================

void get_current_thread_stack_bounds(void*& out_low, size_t& out_size) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi{};
    NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    if (VirtualQuery(&mbi, &mbi, sizeof(mbi)) && tib && tib->StackBase > mbi.AllocationBase) {
        out_low  = mbi.AllocationBase;
        out_size = static_cast<size_t>(
            reinterpret_cast<uintptr_t>(tib->StackBase) - reinterpret_cast<uintptr_t>(mbi.AllocationBase)
        );
        return;
    }
#else
    pthread_attr_t pattr;
    if (pthread_getattr_np(pthread_self(), &pattr) == 0) {
        void* addr = nullptr;
        size_t sz = 0;
        if (pthread_attr_getstack(&pattr, &addr, &sz) == 0 && addr && sz > 0) {
            out_low  = addr;
            out_size = sz;
            pthread_attr_destroy(&pattr);
            return;
        }
        pthread_attr_destroy(&pattr);
    }
#endif
    int dummy = 0;
    uintptr_t approx_top = (reinterpret_cast<uintptr_t>(&dummy) + 0x10000ULL) & ~0xFFFULL;
    out_size = 2 * 1024 * 1024;
    out_low  = reinterpret_cast<void*>(approx_top - out_size);
}

std::mutex g_thread_mutex;
std::unordered_map<uintptr_t, std::shared_ptr<HostThreadObj>> g_threads;
static std::unordered_map<const void*, HostThreadAttr> g_thread_attrs;
static std::atomic<uintptr_t> g_next_pthread_id{100};
thread_local std::shared_ptr<HostThreadObj> t_this_thread;

void record_main_thread_info(uintptr_t tcb_addr) {
    auto obj = std::make_shared<HostThreadObj>();
    obj->id = 1;
    obj->tcb_addr = tcb_addr;
    get_current_thread_stack_bounds(obj->stack_addr, obj->stack_size);
#ifdef _WIN32
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                    &obj->native_handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
#else
    obj->native_pthread = pthread_self();
    obj->has_native_pthread = true;
#endif
    obj->ready.store(true, std::memory_order_release);
    t_this_thread = obj;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_threads[1] = obj;
}

void SyscallManager::set_main_thread_stack(void* low, size_t size) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto it = g_threads.find(1);
    if (it != g_threads.end() && it->second && low && size > 0) {
        it->second->stack_addr = low;
        it->second->stack_size = size;
    }
}

struct TlsKeyEntry {
    void (SYSV_ABI *destructor)(void*) = nullptr;
};
static std::mutex g_tls_key_mutex;
static std::unordered_map<uint32_t, TlsKeyEntry> g_tls_key_defs;
static std::atomic<uint32_t> g_next_tls_key{1};
static thread_local std::unordered_map<uint32_t, void*> t_tls_keys;

static void run_tls_destructors() {
    for (int round = 0; round < 4; ++round) {
        std::vector<std::pair<void (SYSV_ABI *)(void*), void*>> to_call;
        {
            std::lock_guard<std::mutex> lock(g_tls_key_mutex);
            for (auto& kv : t_tls_keys) {
                if (!kv.second) continue;
                auto def = g_tls_key_defs.find(kv.first);
                if (def != g_tls_key_defs.end() && def->second.destructor) {
                    to_call.emplace_back(def->second.destructor, kv.second);
                    kv.second = nullptr;
                }
            }
        }
        if (to_call.empty()) break;
        for (auto& item : to_call) {
            item.first(item.second);
        }
    }
    t_tls_keys.clear();
}

static int SYSV_ABI hle_pthread_once(int32_t* once_control, void (SYSV_ABI *init_routine)()) {
    // Etats FreeBSD : 0 = jamais fait, 1 = fait, 2 = en cours.
    // L'ancien code gardait un mutex global pendant init_routine : un init qui appelait
    // pthread_once (autre control) ou attendait un autre thread qui le faisait -> deadlock.
    static std::mutex s_once_mtx;
    static std::condition_variable s_once_cv;
    if (!once_control) return 22;
    {
        std::unique_lock<std::mutex> lk(s_once_mtx);
        s_once_cv.wait(lk, [&]() { return *once_control != 2; });
        if (*once_control == 1) return 0;
        *once_control = 2;
    }
    if (init_routine) {
        init_routine();
        restore_current_tcb_fs();
    }
    {
        std::lock_guard<std::mutex> lk(s_once_mtx);
        *once_control = 1;
    }
    s_once_cv.notify_all();
    return 0;
}

static int SYSV_ABI hle_pthread_key_create(uint32_t* key, void (SYSV_ABI *destructor)(void*)) {
    if (!key) return 22;
    uint32_t k = g_next_tls_key.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(g_tls_key_mutex);
        g_tls_key_defs[k] = {destructor};
    }
    *key = k;
    return 0;
}

static int SYSV_ABI hle_pthread_key_delete(uint32_t key) {
    std::lock_guard<std::mutex> lock(g_tls_key_mutex);
    g_tls_key_defs.erase(key);
    return 0;
}

static void* SYSV_ABI hle_pthread_getspecific(uint32_t key) {
    auto it = t_tls_keys.find(key);
    return (it != t_tls_keys.end()) ? it->second : nullptr;
}

static int SYSV_ABI hle_pthread_setspecific(uint32_t key, const void* value) {
    t_tls_keys[key] = const_cast<void*>(value);
    return 0;
}

static int SYSV_ABI hle_pthread_attr_init(void* attr) {
    if (!attr) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr] = HostThreadAttr{};
    return 0;
}
static int SYSV_ABI hle_pthread_attr_destroy(void* attr) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs.erase(attr);
    return 0;
}
static int SYSV_ABI hle_pthread_attr_setdetachstate(void* attr, int state) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr].detachstate = state;
    return 0;
}
static int SYSV_ABI hle_pthread_attr_getdetachstate(const void* attr, int* state) {
    if (!state) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto it = g_thread_attrs.find(attr);
    *state = (it != g_thread_attrs.end()) ? it->second.detachstate : 0;
    return 0;
}
static int SYSV_ABI hle_pthread_attr_setstacksize(void* attr, size_t size) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr].stacksize = size;
    return 0;
}
static int SYSV_ABI hle_pthread_attr_getstacksize(const void* attr, size_t* size) {
    if (!size) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto it = g_thread_attrs.find(attr);
    *size = (it != g_thread_attrs.end()) ? it->second.stacksize : (2 * 1024 * 1024);
    return 0;
}
static int SYSV_ABI hle_pthread_attr_getstackaddr(const void* attr, void** stackaddr) {
    if (!stackaddr) return 22;
    void* addr = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        auto it = g_thread_attrs.find(attr);
        if (it != g_thread_attrs.end()) addr = it->second.stackaddr;
    }
    if (!addr) {
        size_t sz = 0;
        get_current_thread_stack_bounds(addr, sz);
    }
    *stackaddr = addr;
    return 0;
}
static int SYSV_ABI hle_pthread_attr_getstack(const void* attr, void** stackaddr, size_t* stacksize) {
    void* addr = nullptr;
    size_t sz = 2 * 1024 * 1024;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        auto it = g_thread_attrs.find(attr);
        if (it != g_thread_attrs.end()) {
            addr = it->second.stackaddr;
            sz   = it->second.stacksize;
        }
    }
    if (!addr) {
        get_current_thread_stack_bounds(addr, sz);
    }
    if (stackaddr) *stackaddr = addr;
    if (stacksize) *stacksize = sz;
    return 0;
}
static int SYSV_ABI hle_scePthreadAttrGet(uintptr_t thread, void* attr) {
    if (!attr) return -0x7FFDFFEA;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto& dst = g_thread_attrs[attr];
    auto it = g_threads.find(thread);
    if (it != g_threads.end() && it->second->stack_addr) {
        dst.stackaddr = it->second->stack_addr;
        dst.stacksize = it->second->stack_size;
        dst.detachstate = it->second->detached ? 1 : 0;
    } else if (t_this_thread && t_this_thread->stack_addr) {
        dst.stackaddr = t_this_thread->stack_addr;
        dst.stacksize = t_this_thread->stack_size;
    }
    return 0;
}

// Annulation de threads : non emulee ; on renvoie l'etat precedent "active" (0) / "differee" (0)
static int SYSV_ABI hle_pthread_setcancel(int state, int* old) { (void)state; if (old) *old = 0; return 0; }

// ---- Affinite CPU : memorisee (avant : stubs, GetCurrentCpu renvoyait toujours 0 et les
// ordonnanceurs de taches par coeur des moteurs ne trouvaient jamais leurs files) ----
static int SYSV_ABI hle_scePthreadAttrSetaffinity(void* attr, uint64_t mask) {
    if (!attr) return -0x7FFDFFEA;
    static std::atomic<int> s_log{0};
    if (std::getenv("ORBIS_TRACE_WAIT") && s_log.fetch_add(1) < 40) std::cout << "[HLE - scePthreadAttrSetaffinity] mask=0x" << std::hex << mask << std::dec << "\n";
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr].affinity = mask ? mask : 0x7F;
    return 0;
}
static int SYSV_ABI hle_scePthreadAttrGetaffinity(const void* attr, uint64_t* mask) {
    if (!attr || !mask) return -0x7FFDFFEA;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto it = g_thread_attrs.find(attr);
    *mask = (it != g_thread_attrs.end()) ? it->second.affinity : 0x7F;
    return 0;
}
static std::shared_ptr<HostThreadObj> find_thread_locked(uintptr_t thread_or_ptr);
static std::shared_ptr<HostThreadObj> thread_for_affinity(uintptr_t thread) {
    if (t_this_thread && (thread == 0 || thread == t_this_thread->id ||
                          thread == reinterpret_cast<uintptr_t>(t_this_thread.get()))) return t_this_thread;
    return find_thread_locked(thread);
}
static void apply_host_affinity(const std::shared_ptr<HostThreadObj>& t, uint64_t mask) {
#ifdef _WIN32
    if (!t || !t->native_handle || mask == 0) return;
    DWORD_PTR proc_mask = 0, sys_mask = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask)) {
        DWORD_PTR eff = static_cast<DWORD_PTR>(mask) & proc_mask;
        if (eff != 0) SetThreadAffinityMask(t->native_handle, eff);
    }
#else
    (void)t; (void)mask;
#endif
}

static int SYSV_ABI hle_scePthreadSetaffinity(uintptr_t thread, uint64_t mask) {
    static std::atomic<int> s_log{0};
    if (std::getenv("ORBIS_TRACE_WAIT") && s_log.fetch_add(1) < 40) std::cout << "[HLE - scePthreadSetaffinity] thread=0x" << std::hex << thread << " mask=0x" << mask << std::dec << "\n";
    std::shared_ptr<HostThreadObj> t;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        t = thread_for_affinity(thread);
        if (t) t->affinity.store(mask ? mask : 0x7F);
    }
    if (t && mask && mask != 0x7F) apply_host_affinity(t, mask);
    return 0;
}
static int SYSV_ABI hle_scePthreadGetaffinity(uintptr_t thread, uint64_t* mask) {
    if (!mask) return -0x7FFDFFEA;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto t = thread_for_affinity(thread);
    *mask = t ? t->affinity.load() : 0x7F;
    return 0;
}

int current_thread_cpu() {
    const auto t = t_this_thread;
    const uint64_t mask = t ? t->affinity.load() : 0x1;
    if (!mask) return 0;
    // Un coeur : celui-la. Plusieurs : un coeur stable choisi d'apres l'ID du thread.
    const int bits = __builtin_popcountll(mask);
    int pick = t ? static_cast<int>(t->id % static_cast<uintptr_t>(bits)) : 0;
    for (int c = 0; c < 64; ++c) {
        if (mask & (1ULL << c)) { if (pick-- == 0) return c; }
    }
    return 0;
}

static HostThreadObj g_main_thread_obj;

static std::shared_ptr<HostThreadObj> find_thread_locked(uintptr_t thread_or_ptr) {
    auto it = g_threads.find(thread_or_ptr);
    if (it != g_threads.end()) return it->second;
    for (const auto& kv : g_threads) {
        if (reinterpret_cast<uintptr_t>(kv.second.get()) == thread_or_ptr) {
            return kv.second;
        }
    }
    return nullptr;
}

static uintptr_t SYSV_ABI hle_pthread_self() {
    if (t_this_thread) return reinterpret_cast<uintptr_t>(t_this_thread.get());
    g_main_thread_obj.id = 1;
    return reinterpret_cast<uintptr_t>(&g_main_thread_obj);
}

static int SYSV_ABI hle_pthread_equal(uintptr_t t1, uintptr_t t2) {
    if (t1 == t2) return 1;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto o1 = find_thread_locked(t1);
    auto o2 = find_thread_locked(t2);
    if (o1 && o2) return (o1.get() == o2.get()) ? 1 : 0;
    return 0;
}

static int SYSV_ABI hle_pthread_detach(uintptr_t thread) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto obj = find_thread_locked(thread);
    if (obj) {
        obj->detached = true;
        if (obj->finished) {
            g_threads.erase(obj->id);
        }
    }
    return 0;
}

static int SYSV_ABI hle_pthread_join(uintptr_t thread, void** retval) {
    TRACE_WAIT("pthread_join", thread);
    std::shared_ptr<HostThreadObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        obj = find_thread_locked(thread);
        if (!obj) return 3; // ESRCH
    }
    {
        std::unique_lock<std::mutex> lk(obj->mtx);
        while (!obj->finished) {
            if (has_pending_exception()) {
                lk.unlock();
                deliver_pending_exception_on_current_thread();
                lk.lock();
                continue;
            }
            {
                ScopedWaitGuard wg([obj]() { obj->cv.notify_all(); });
                obj->cv.wait(lk, [&]() { return obj->finished || has_pending_exception(); });
            }
            if (has_pending_exception()) {
                lk.unlock();
                deliver_pending_exception_on_current_thread();
                lk.lock();
            }
        }
        if (retval) *retval = obj->retval;
    }
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    // 'thread' peut etre un id (pthread_create) ou un pointeur (pthread_self) : effacer par id reel
    g_threads.erase(obj->id);
    restore_current_tcb_fs();
    return 0;
}

using CleanupFn = void (SYSV_ABI *)(void*);
struct CleanupEntry { CleanupFn fn; void* arg; };
static thread_local std::vector<CleanupEntry> t_cleanup_stack;

static void run_cleanup_handlers() {
    while (!t_cleanup_stack.empty()) {
        CleanupEntry e = t_cleanup_stack.back();
        t_cleanup_stack.pop_back();
        if (e.fn) e.fn(e.arg);
    }
}

static void SYSV_ABI hle_pthread_exit(void* retval) {
    run_cleanup_handlers();
    run_tls_destructors();
    if (t_this_thread && SyscallManager::instance()) {
        auto obj = t_this_thread;
        if (obj->tcb_addr) {
            SyscallManager::free_thread_tcb(SyscallManager::instance()->vm(), obj->tcb_addr);
            obj->tcb_addr = 0;
        }
        {
            std::lock_guard<std::mutex> lk(obj->mtx);
            obj->retval = retval;
            obj->finished = true;
        }
        obj->cv.notify_all();
        if (obj->detached) {
            std::lock_guard<std::mutex> glk(g_thread_mutex);
            g_threads.erase(obj->id);
        }
#ifdef _WIN32
        ExitThread(0);
#else
        pthread_exit(nullptr);
#endif
    }
}

static int SYSV_ABI hle_scePthreadCreate(uintptr_t* thread, const void* attr, void* (SYSV_ABI *start_routine)(void*), void* arg, const char* name) {
    if (!start_routine || !SyscallManager::instance()) return -0x7FFDFFEA;

    bool is_detached = false;
    uint64_t affinity = 0x7F;
    size_t stack_sz = 4 * 1024 * 1024;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        auto it = attr ? g_thread_attrs.find(attr) : g_thread_attrs.end();
        if (it != g_thread_attrs.end()) {
            is_detached = (it->second.detachstate == 1);
            affinity = it->second.affinity;
            if (it->second.stacksize > 0) {
                stack_sz = std::max<size_t>(it->second.stacksize, 1024 * 1024);
            }
        }
    }

    uintptr_t tid = g_next_pthread_id.fetch_add(1);
    auto obj = std::make_shared<HostThreadObj>();
    obj->id = tid;
    obj->detached = is_detached;
    obj->affinity.store(affinity);

    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        g_threads[tid] = obj;
    }
    if (thread) *thread = tid;

    std::string tname = name ? name : "ps4_thread";
    std::strncpy(obj->thread_name, tname.c_str(), sizeof(obj->thread_name) - 1);
    LOG_INFO(KERNEL, "pthread_create '%s' ID=%llu fn=0x%llX arg=0x%llX",
             tname.c_str(), static_cast<unsigned long long>(tid),
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(start_routine)),
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(arg)));

    auto thread_body = [obj, start_routine, arg]() {
        t_this_thread = obj;
        OrbisLog::set_thread_name(obj->thread_name);
#ifdef _WIN32
        ULONG guarantee = 65536;
        SetThreadStackGuarantee(&guarantee);
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                        &obj->native_handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
#else
        obj->native_pthread = pthread_self();
        obj->has_native_pthread = true;
#endif
        get_current_thread_stack_bounds(obj->stack_addr, obj->stack_size);
        if (SyscallManager::instance()) {
            obj->tcb_addr = SyscallManager::allocate_thread_tcb(SyscallManager::instance()->vm());
        }
        {
            std::lock_guard<std::mutex> wlk(obj->wait_mtx);
            obj->ready.store(true, std::memory_order_release);
        }
        if (uint64_t m = obj->affinity.load(); m && m != 0x7F) {
            apply_host_affinity(obj, m);
        }
        obj->sleep_cv.notify_all();

        void* ret = start_routine(arg);
        LOG_DEBUG(KERNEL, "pthread_exit '%s' ID=%llu ret=0x%llX",
                  obj->thread_name, static_cast<unsigned long long>(obj->id),
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ret)));

        run_cleanup_handlers();
        run_tls_destructors();
        if (obj->tcb_addr && SyscallManager::instance()) {
            SyscallManager::free_thread_tcb(SyscallManager::instance()->vm(), obj->tcb_addr);
            obj->tcb_addr = 0;
        }
        {
            std::lock_guard<std::mutex> lk(obj->mtx);
            obj->retval = ret;
            obj->finished = true;
        }
        obj->cv.notify_all();
        if (obj->detached) {
            std::lock_guard<std::mutex> glk(g_thread_mutex);
            g_threads.erase(obj->id);
        }
    };

#ifdef _WIN32
    using BodyFn = decltype(thread_body);
    auto* heap_fn = new BodyFn(std::move(thread_body));
    HANDLE hThread = CreateThread(
        nullptr, stack_sz,
        [](LPVOID p) -> DWORD {
            std::unique_ptr<BodyFn> fn(static_cast<BodyFn*>(p));
            (*fn)();
            return 0;
        },
        heap_fn, 0, nullptr);
    if (hThread) {
        CloseHandle(hThread);
    } else {
        delete heap_fn;
        return -0x7FFDFFF4;
    }
#else
    std::thread(std::move(thread_body)).detach();
#endif

    {
        std::unique_lock<std::mutex> wlk(obj->wait_mtx);
        obj->sleep_cv.wait(wlk, [&]() { return obj->ready.load(std::memory_order_acquire); });
    }

    return 0;
}

static int SYSV_ABI hle_pthread_create(uintptr_t* thread, const void* attr, void* (SYSV_ABI *start_routine)(void*), void* arg) {
    return (hle_scePthreadCreate(thread, attr, start_routine, arg, "posix_thread") == 0) ? 0 : 11;
}

static int SYSV_ABI hle_scePthreadRename(uintptr_t thread, const char* name) { (void)thread; (void)name; return 0; }
static int SYSV_ABI hle_scePthreadGetthreadid() {
    if (t_tcb_addr) return *reinterpret_cast<int32_t*>(t_tcb_addr + 0x38);
    return 1;
}
static int SYSV_ABI hle_scePthreadYield() { TRACE_TICK("scePthreadYield"); adaptive_yield(); return 0; }
static int SYSV_ABI hle_pthread_cleanup_push(void* routine, void* arg) {
    t_cleanup_stack.push_back({reinterpret_cast<CleanupFn>(routine), arg});
    return 0;
}
static int SYSV_ABI hle_pthread_cleanup_pop(int execute) {
    if (t_cleanup_stack.empty()) return 0;
    CleanupEntry e = t_cleanup_stack.back();
    t_cleanup_stack.pop_back();
    if (execute && e.fn) e.fn(e.arg);
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// pthread_attr_setstack(attr, addr, size) : memorise (les threads hote ont leur propre pile,
// mais scePthreadAttrGet/Getstack renvoient les valeurs fournies par le jeu)
static int SYSV_ABI hle_pthread_attr_setstack(void* attr, void* addr, size_t size) {
    if (!attr || !addr || size < 16384) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto& a = g_thread_attrs[attr];
    a.stackaddr = addr;
    a.stacksize = size;
    return 0;
}
static int SYSV_ABI hle_scePthreadAttrSetstack(void* attr, void* addr, size_t size) {
    return hle_pthread_attr_setstack(attr, addr, size) == 0 ? 0 : -0x7FFDFFEA;
}
// Annulation differee : demande memorisee, executee au prochain point d'annulation
// (pthread_testcancel) du thread cible.
static std::mutex g_cancel_mtx;
static std::unordered_set<uintptr_t> g_cancel_requests;
static int SYSV_ABI hle_pthread_cancel(uintptr_t thread) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto obj = find_thread_locked(thread);
    if (!obj) return 3; // ESRCH
    std::lock_guard<std::mutex> lk(g_cancel_mtx);
    g_cancel_requests.insert(obj->id);
    return 0;
}
static int SYSV_ABI hle_scePthreadCancel(uintptr_t thread) {
    return hle_pthread_cancel(thread) == 0 ? 0 : -0x7FFDFFFD;
}
static void SYSV_ABI hle_pthread_exit(void* retval);
static void SYSV_ABI hle_pthread_testcancel() {
    if (!t_this_thread) return;
    bool cancel = false;
    {
        std::lock_guard<std::mutex> lk(g_cancel_mtx);
        cancel = g_cancel_requests.erase(t_this_thread->id) > 0;
    }
    if (cancel) hle_pthread_exit(reinterpret_cast<void*>(-1)); // PTHREAD_CANCELED
}
// ---- Priorites et ordonnancement : memorises et traduits en priorites Windows ----
// PS4 : 256 (la plus haute) .. 767 (la plus basse), 700 par defaut.
static void apply_host_priority(const std::shared_ptr<HostThreadObj>& t, int32_t prio) {
#ifdef _WIN32
    if (!t || !t->native_handle) return;
    int wp = THREAD_PRIORITY_NORMAL;
    if (prio < 400) wp = THREAD_PRIORITY_ABOVE_NORMAL;
    else if (prio > 730) wp = THREAD_PRIORITY_BELOW_NORMAL;
    SetThreadPriority(t->native_handle, wp);
#else
    (void)t; (void)prio;
#endif
}
static int SYSV_ABI hle_attr_setschedparam(void* attr, const int32_t* param) {
    if (!attr || !param) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr].prio = *param;
    return 0;
}
static int SYSV_ABI hle_attr_getschedparam(const void* attr, int32_t* param) {
    if (!attr || !param) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto it = g_thread_attrs.find(attr);
    *param = (it != g_thread_attrs.end()) ? it->second.prio : 700;
    return 0;
}
static int SYSV_ABI hle_attr_setschedpolicy(void* attr, int32_t policy) {
    if (!attr) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr].policy = policy;
    return 0;
}
static int SYSV_ABI hle_attr_setinheritsched(void* attr, int32_t inherit) {
    if (!attr) return 22;
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    g_thread_attrs[attr].inherit = inherit;
    return 0;
}
static std::shared_ptr<HostThreadObj> thread_lookup(uintptr_t thread) {
    std::lock_guard<std::mutex> lock(g_thread_mutex);
    auto t = find_thread_locked(thread);
    if (!t && t_this_thread && reinterpret_cast<uintptr_t>(t_this_thread.get()) == thread) t = t_this_thread;
    return t;
}
static int SYSV_ABI hle_scePthreadSetprio(uintptr_t thread, int32_t prio) {
    auto t = thread_lookup(thread);
    if (!t) return -0x7FFDFFFD; // ESRCH
    if (prio < 256 || prio > 767) return -0x7FFDFFEA; // EINVAL
    t->prio.store(prio);
    apply_host_priority(t, prio);
    return 0;
}
static int SYSV_ABI hle_scePthreadGetprio(uintptr_t thread, int32_t* prio) {
    auto t = thread_lookup(thread);
    if (!t) return -0x7FFDFFFD;
    if (!prio) return -0x7FFDFFEA;
    *prio = t->prio.load();
    return 0;
}
static int SYSV_ABI hle_pthread_getschedparam(uintptr_t thread, int32_t* policy, int32_t* param) {
    auto t = thread_lookup(thread);
    if (!t) return 3;
    if (policy) *policy = t->policy.load();
    if (param) *param = t->prio.load();
    return 0;
}
static int SYSV_ABI hle_pthread_setschedparam(uintptr_t thread, int32_t policy, const int32_t* param) {
    auto t = thread_lookup(thread);
    if (!t) return 3;
    t->policy.store(policy);
    if (param) { t->prio.store(*param); apply_host_priority(t, *param); }
    return 0;
}
static int SYSV_ABI hle_scePthreadGetschedparam(uintptr_t thread, int32_t* policy, int32_t* param) {
    return hle_pthread_getschedparam(thread, policy, param) == 0 ? 0 : -0x7FFDFFFD;
}
static int SYSV_ABI hle_scePthreadSetschedparam(uintptr_t thread, int32_t policy, const int32_t* param) {
    return hle_pthread_setschedparam(thread, policy, param) == 0 ? 0 : -0x7FFDFFFD;
}
static int SYSV_ABI hle_scePthreadGetname(uintptr_t thread, char* name) {
    auto t = thread_lookup(thread);
    if (!t) return -0x7FFDFFFD;
    if (!name) return -0x7FFDFFEA;
    std::strncpy(name, t->thread_name, 31);
    name[31] = '\0';
    return 0;
}
void register_kernel_pthread(SyscallManager& mgr) {
    // Synchronisation (POSIX + scePthread + Kernel Sema/EventFlag/Equeue)
    REG_HLE("pthread_once", hle_pthread_once);
    REG_HLE("scePthreadOnce", hle_pthread_once);
    REG_HLE("pthread_key_create", hle_pthread_key_create);
    REG_HLE("scePthreadKeyCreate", hle_pthread_key_create);
    REG_HLE("pthread_key_delete", hle_pthread_key_delete);
    REG_HLE("scePthreadKeyDelete", hle_pthread_key_delete);
    REG_HLE("pthread_getspecific", hle_pthread_getspecific);
    REG_HLE("scePthreadGetspecific", hle_pthread_getspecific);
    REG_HLE("pthread_setspecific", hle_pthread_setspecific);
    REG_HLE("scePthreadSetspecific", hle_pthread_setspecific);

    // Threads
    REG_HLE("pthread_attr_init", hle_pthread_attr_init);
    REG_HLE("scePthreadAttrInit", hle_pthread_attr_init);
    REG_HLE("pthread_attr_destroy", hle_pthread_attr_destroy);
    REG_HLE("scePthreadAttrDestroy", hle_pthread_attr_destroy);
    REG_HLE("pthread_attr_setdetachstate", hle_pthread_attr_setdetachstate);
    REG_HLE("scePthreadAttrSetdetachstate", hle_pthread_attr_setdetachstate);
    REG_HLE("pthread_attr_getdetachstate", hle_pthread_attr_getdetachstate);
    REG_HLE("scePthreadAttrGetdetachstate", hle_pthread_attr_getdetachstate);
    REG_HLE("pthread_attr_setstacksize", hle_pthread_attr_setstacksize);
    REG_HLE("scePthreadAttrSetstacksize", hle_pthread_attr_setstacksize);
    REG_HLE("pthread_attr_setstack", hle_pthread_attr_setstack);
    REG_HLE("scePthreadAttrSetstack", hle_scePthreadAttrSetstack);
    REG_HLE("pthread_cancel", hle_pthread_cancel);
    REG_HLE("scePthreadCancel", hle_scePthreadCancel);
    REG_HLE("pthread_testcancel", hle_pthread_testcancel);
    REG_HLE("scePthreadTestcancel", hle_pthread_testcancel);
    REG_HLE("pthread_attr_getstacksize", hle_pthread_attr_getstacksize);
    REG_HLE("scePthreadAttrGetstacksize", hle_pthread_attr_getstacksize);
    REG_HLE("pthread_attr_getstack", hle_pthread_attr_getstack);
    REG_HLE("scePthreadAttrGetstack", hle_pthread_attr_getstack);
    REG_HLE("pthread_attr_getstackaddr", hle_pthread_attr_getstackaddr);
    REG_HLE("scePthreadAttrGetstackaddr", hle_pthread_attr_getstackaddr);
    REG_HLE("pthread_attr_setschedparam", hle_attr_setschedparam);
    REG_HLE("scePthreadAttrSetschedparam", hle_attr_setschedparam);
    REG_HLE("scePthreadAttrGetschedparam", hle_attr_getschedparam);
    REG_HLE("scePthreadAttrSetschedpolicy", hle_attr_setschedpolicy);
    REG_HLE("scePthreadAttrSetinheritsched", hle_attr_setinheritsched);
    REG_HLE("scePthreadAttrSetaffinity", hle_scePthreadAttrSetaffinity);
    REG_HLE("scePthreadAttrGetaffinity", hle_scePthreadAttrGetaffinity);
    REG_HLE("scePthreadAttrGet", hle_scePthreadAttrGet);
    REG_HLE("scePthreadAttrGet_np", hle_scePthreadAttrGet);
    REG_HLE("pthread_attr_get_np", hle_scePthreadAttrGet);

    REG_HLE("pthread_create", hle_pthread_create);
    REG_HLE("scePthreadCreate", hle_scePthreadCreate);
    mgr.register_symbol("Jmi+9w9u0E4", Loader::decode_ps4_b64_nid("Jmi+9w9u0E4"), reinterpret_cast<uintptr_t>(&hle_scePthreadCreate));
    REG_HLE("pthread_exit", hle_pthread_exit);
    REG_HLE("scePthreadExit", hle_pthread_exit);
    REG_HLE("pthread_join", hle_pthread_join);
    REG_HLE("scePthreadJoin", hle_pthread_join);
    REG_HLE("pthread_detach", hle_pthread_detach);
    REG_HLE("scePthreadDetach", hle_pthread_detach);
    REG_HLE("pthread_self", hle_pthread_self);
    REG_HLE("scePthreadSelf", hle_pthread_self);
    REG_HLE("pthread_equal", hle_pthread_equal);
    REG_HLE("scePthreadEqual", hle_pthread_equal);
    REG_HLE("scePthreadRename", hle_scePthreadRename);
    REG_HLE("scePthreadGetname", hle_scePthreadGetname);
    REG_HLE("scePthreadSetaffinity", hle_scePthreadSetaffinity);
    REG_HLE("scePthreadGetaffinity", hle_scePthreadGetaffinity);
    REG_HLE("scePthreadSetprio", hle_scePthreadSetprio);
    REG_HLE("scePthreadGetprio", hle_scePthreadGetprio);
    REG_HLE("scePthreadGetschedparam", hle_scePthreadGetschedparam);
    REG_HLE("scePthreadSetschedparam", hle_scePthreadSetschedparam);
    REG_HLE("pthread_getschedparam", hle_pthread_getschedparam);
    REG_HLE("pthread_setschedparam", hle_pthread_setschedparam);
    REG_HLE("scePthreadGetthreadid", hle_scePthreadGetthreadid);
    REG_HLE("pthread_setcancelstate", hle_pthread_setcancel);
    REG_HLE("pthread_setcanceltype", hle_pthread_setcancel);
    REG_HLE("scePthreadYield", hle_scePthreadYield);
    REG_HLE("pthread_cleanup_push", hle_pthread_cleanup_push);
    REG_HLE("pthread_cleanup_pop", hle_pthread_cleanup_pop);
    REG_HLE("__pthread_cleanup_push_imp", hle_pthread_cleanup_push);
    REG_HLE("__pthread_cleanup_pop_imp", hle_pthread_cleanup_pop);
}

} // namespace Kernel
