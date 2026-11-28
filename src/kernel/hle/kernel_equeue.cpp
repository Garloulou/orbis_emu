// =========================================================================
// libkernel : files d'evenements (sceKernel*Equeue, user events)
// =========================================================================

#include "kernel/hle/hle_internal.h"
#include <unordered_map>

namespace Kernel {

static std::mutex g_sync_map_mutex; // protege les tables de ce module

// --- Event Queues (Equeue) ---
struct HostEqueueObj {
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<SceKernelEvent> events;
    std::unordered_map<int, bool> user_events; // id -> edge_triggered
    bool is_flip_eq = false;
};
static std::unordered_map<int64_t, std::shared_ptr<HostEqueueObj>> g_eq_map;
static std::atomic<int64_t> g_next_eq_id{0x500};

void SyscallManager::trigger_equeue_event(int32_t eq_handle, uint64_t ident, int16_t filter, int64_t data, void* udata) {
    std::shared_ptr<HostEqueueObj> eq;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_eq_map.find(eq_handle);
        if (it == g_eq_map.end()) return;
        eq = it->second;
    }
    {
        std::lock_guard<std::mutex> lk(eq->mtx);
        SceKernelEvent ev{};
        ev.ident  = ident;
        ev.filter = filter;
        ev.data   = data;
        ev.udata  = udata;
        eq->events.push_back(ev);
    }
    eq->cv.notify_all();
}

static int SYSV_ABI hle_sceKernelCreateEqueue(void* outEq, const char* name) {
    if (!outEq) {
        HLE_ERR("Equeue", "sceKernelCreateEqueue outEq == nullptr");
        return -0x7FFDFFEA;
    }
    int64_t id = g_next_eq_id.fetch_add(1);
    auto obj = std::make_shared<HostEqueueObj>();
    if (name && (std::string(name).find("flip") != std::string::npos || std::string(name).find("EOP") != std::string::npos)) {
        obj->is_flip_eq = true;
    }
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        g_eq_map[id] = std::move(obj);
    }
    *reinterpret_cast<uint64_t*>(outEq) = static_cast<uint64_t>(id);
    std::cout << "[HLE - sceKernelCreateEqueue] File creee (" << (name ? name : "eq") << ") id=0x" << std::hex << id << std::dec << "\n";
    return 0;
}

static int SYSV_ABI hle_sceKernelDeleteEqueue(int eq) {
    std::lock_guard<std::mutex> lock(g_sync_map_mutex);
    if (g_eq_map.erase(eq) == 0) {
        HLE_ERR("Equeue", "sceKernelDeleteEqueue id invalide 0x" << std::hex << eq << std::dec);
        return -0x7FFDFFF7; // EBADF
    }
    return 0;
}

static int SYSV_ABI hle_sceKernelWaitEqueue(int eq, SceKernelEvent* ev, int num, int* out, const uint32_t* timeoutUs) {
    TRACE_WAIT("sceKernelWaitEqueue", eq);
    RenderSyncScope rss;
    std::shared_ptr<HostEqueueObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_eq_map.find(eq);
        if (it != g_eq_map.end()) obj = it->second;
    }
    if (!obj) {
        HLE_ERR("Equeue", "sceKernelWaitEqueue handle invalide 0x" << std::hex << eq << std::dec);
        if (out) *out = 0;
        return -0x7FFDFFF7; // EBADF
    }

    auto deadline = timeoutUs
        ? (std::chrono::steady_clock::now() + std::chrono::microseconds(*timeoutUs))
        : (std::chrono::steady_clock::now() + std::chrono::milliseconds(16));

    auto t_eq0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lk(obj->mtx);
    while (obj->events.empty()) {
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        {
            ScopedWaitGuard wg([obj]() { obj->cv.notify_all(); });
            obj->cv.wait_until(lk, deadline, [&]() { return !obj->events.empty() || has_pending_exception(); });
        }
        if (has_pending_exception()) {
            lk.unlock();
            deliver_pending_exception_on_current_thread();
            lk.lock();
            continue;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
    }

    if (obj->events.empty()) {
        auto dt_eq = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_eq0).count();
        static std::atomic<int> s_eq_to_logs{0};
        if (dt_eq >= 5 && s_eq_to_logs.fetch_add(1) < 15) {
            std::cout << "[EQUEUE_TIMEOUT] eq=0x" << std::hex << eq << std::dec
                      << " dt=" << dt_eq << "ms has_timeout=" << (timeoutUs ? 1 : 0) << "\n";
        }
        if (timeoutUs) {
            if (out) *out = 0;
            restore_current_tcb_fs();
            return -0x7FFDFFC4; // ETIMEDOUT
        }
        if (ev && num > 0) std::memset(ev, 0, sizeof(SceKernelEvent));
        if (out) *out = 1;
        restore_current_tcb_fs();
        return 0;
    }

    int count = std::min<int>(num > 0 ? num : 1, static_cast<int>(obj->events.size()));
    for (int i = 0; i < count; ++i) {
        if (ev) ev[i] = obj->events[i];
    }
    obj->events.erase(obj->events.begin(), obj->events.begin() + count);
    if (out) *out = count;
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceKernelPollEqueue(int eq, SceKernelEvent* ev, int num, int* out) {
    std::shared_ptr<HostEqueueObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_eq_map.find(eq);
        if (it != g_eq_map.end()) obj = it->second;
    }
    if (!obj) { if (out) *out = 0; return -0x7FFDFFDD; } // EAGAIN
    std::lock_guard<std::mutex> lk(obj->mtx);
    if (obj->events.empty()) { if (out) *out = 0; return -0x7FFDFFDD; }
    int count = std::min<int>(num > 0 ? num : 1, static_cast<int>(obj->events.size()));
    for (int i = 0; i < count; ++i) {
        if (ev) ev[i] = obj->events[i];
    }
    obj->events.erase(obj->events.begin(), obj->events.begin() + count);
    if (out) *out = count;
    return 0;
}

static int add_user_event_impl(int eq, int id, bool edge) {
    std::shared_ptr<HostEqueueObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_eq_map.find(eq);
        if (it != g_eq_map.end()) obj = it->second;
    }
    if (!obj) {
        HLE_ERR("sceKernelAddUserEvent", "equeue invalide " << eq);
        return -0x7FFDFFF7; // EBADF
    }
    std::lock_guard<std::mutex> lk(obj->mtx);
    if (obj->user_events.count(id)) {
        HLE_DBG("sceKernelAddUserEvent", "user event " << id << " deja present sur eq=" << eq);
        return -0x7FFDFFEF; // EEXIST
    }
    obj->user_events[id] = edge;
    return 0;
}

static int SYSV_ABI hle_sceKernelAddUserEvent(int eq, int id) {
    return add_user_event_impl(eq, id, false);
}
static int SYSV_ABI hle_sceKernelAddUserEventEdge(int eq, int id) {
    return add_user_event_impl(eq, id, true);
}
static int SYSV_ABI hle_sceKernelDeleteUserEvent(int eq, int id) {
    std::shared_ptr<HostEqueueObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_eq_map.find(eq);
        if (it != g_eq_map.end()) obj = it->second;
    }
    if (!obj) {
        HLE_ERR("sceKernelDeleteUserEvent", "equeue invalide " << eq);
        return -0x7FFDFFF7; // EBADF
    }
    std::lock_guard<std::mutex> lk(obj->mtx);
    if (obj->user_events.erase(id) == 0) {
        HLE_DBG("sceKernelDeleteUserEvent", "user event " << id << " introuvable sur eq=" << eq);
        return -0x7FFDFFFE; // ENOENT
    }
    for (auto it = obj->events.begin(); it != obj->events.end(); ) {
        if (it->ident == static_cast<uint64_t>(id) && it->filter == -0x20) {
            it = obj->events.erase(it);
        } else {
            ++it;
        }
    }
    return 0;
}
static int SYSV_ABI hle_sceKernelTriggerUserEvent(int eq, int id, void* udata) {
    std::shared_ptr<HostEqueueObj> obj;
    {
        std::lock_guard<std::mutex> lock(g_sync_map_mutex);
        auto it = g_eq_map.find(eq);
        if (it != g_eq_map.end()) obj = it->second;
    }
    if (!obj) {
        HLE_ERR("sceKernelTriggerUserEvent", "equeue invalide " << eq);
        return -0x7FFDFFF7; // EBADF
    }
    std::lock_guard<std::mutex> lk(obj->mtx);
    auto u_it = obj->user_events.find(id);
    if (u_it == obj->user_events.end()) {
        HLE_DBG("sceKernelTriggerUserEvent", "user event " << id << " non enregistre sur eq=" << eq);
        return -0x7FFDFFFE; // ENOENT
    }
    if (u_it->second) { // edge-triggered : coalesce si deja en attente
        for (auto& ev : obj->events) {
            if (ev.ident == static_cast<uint64_t>(id) && ev.filter == -0x20) {
                ev.udata = udata;
                obj->cv.notify_all();
                return 0;
            }
        }
    }
    SceKernelEvent ev{};
    ev.ident = static_cast<uint64_t>(id);
    ev.filter = -0x20;
    ev.flags = 0;
    ev.fflags = 0;
    ev.data = 0;
    ev.udata = udata;
    obj->events.push_back(ev);
    obj->cv.notify_all();
    return 0;
}
static void* SYSV_ABI hle_sceKernelGetEventUserData(const SceKernelEvent* ev) { return ev ? ev->udata : nullptr; }
static int64_t SYSV_ABI hle_sceKernelGetEventData(const SceKernelEvent* ev) { return ev ? ev->data : 0; }
static uint32_t SYSV_ABI hle_sceKernelGetEventFflags(const SceKernelEvent* ev) { return ev ? ev->fflags : 0; }
static int32_t SYSV_ABI hle_sceKernelGetEventFilter(const SceKernelEvent* ev) { return ev ? ev->filter : 0; }
static uint64_t SYSV_ABI hle_sceKernelGetEventId(const SceKernelEvent* ev) { return ev ? ev->ident : 0; }

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_kernel_equeue(SyscallManager& mgr) {
    REG_HLE("sceKernelCreateEqueue", hle_sceKernelCreateEqueue);
    REG_HLE("sceKernelDeleteEqueue", hle_sceKernelDeleteEqueue);
    REG_HLE("sceKernelWaitEqueue", hle_sceKernelWaitEqueue);
    REG_HLE("sceKernelPollEqueue", hle_sceKernelPollEqueue);
    REG_HLE("sceKernelAddUserEvent", hle_sceKernelAddUserEvent);
    REG_HLE("sceKernelAddUserEventEdge", hle_sceKernelAddUserEventEdge);
    REG_HLE("sceKernelDeleteUserEvent", hle_sceKernelDeleteUserEvent);
    REG_HLE("sceKernelTriggerUserEvent", hle_sceKernelTriggerUserEvent);
    REG_HLE("sceKernelGetEventUserData", hle_sceKernelGetEventUserData);
    REG_HLE("sceKernelGetEventData", hle_sceKernelGetEventData);
    REG_HLE("sceKernelGetEventFflags", hle_sceKernelGetEventFflags);
    REG_HLE("sceKernelGetEventFilter", hle_sceKernelGetEventFilter);
    REG_HLE("sceKernelGetEventId", hle_sceKernelGetEventId);
}

} // namespace Kernel
