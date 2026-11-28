// =========================================================================
// libSceFiber : fibres cooperatives (Windows Fibers)
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

// =========================================================================
// libSceFiber (Fibres cooperatives PS4 sur Windows Fibers)
// =========================================================================

using SceFiberEntryFn = void (SYSV_ABI *)(uint64_t argOnInitialize, uint64_t argOnRunTo);

struct SceFiberState {
    void*            guest_fiber = nullptr;
    SceFiberEntryFn  entry = nullptr;
    uint64_t         arg_on_init = 0;
    uint64_t         arg_on_run = 0;
    void*            win_fiber = nullptr;
    void*            caller_win_fiber = nullptr;
    SceFiberState*   caller_fiber = nullptr;
    bool             finished = false;
    char             name[32] = {};
    void*            addr_context = nullptr;
    size_t           size_context = 0;
};

static std::mutex g_fiber_mutex;
static std::unordered_map<void*, std::unique_ptr<SceFiberState>> g_fibers;
static thread_local SceFiberState* t_current_fiber = nullptr;
static thread_local uint64_t t_fiber_yield_arg = 0;
static bool g_fiber_size_check = false;

#ifdef _WIN32
static VOID WINAPI win_fiber_trampoline(LPVOID lpParameter) {
    SceFiberState* st = static_cast<SceFiberState*>(lpParameter);
    t_current_fiber = st;
    restore_current_tcb_fs();
    if (st->entry) {
        st->entry(st->arg_on_init, st->arg_on_run);
    }
    st->finished = true;
    t_fiber_yield_arg = 0;
    void* back = st->caller_win_fiber;
    if (back) {
        SwitchToFiber(back);
    }
}
#endif

static int SYSV_ABI hle_sceFiberOptParamInitialize(void* optParam) {
    if (optParam) std::memset(optParam, 0, 64);
    return 0;
}

static int SYSV_ABI hle_sceFiberInitialize(void* fiber, const char* name, SceFiberEntryFn entry,
                                           uint64_t argOnInitialize, void* addrContext, size_t sizeContext,
                                           const void* optParam) {
    (void)optParam;
    if (!fiber || !entry) return -1;

    auto st = std::make_unique<SceFiberState>();
    st->guest_fiber = fiber;
    st->entry = entry;
    st->arg_on_init = argOnInitialize;
    if (name) std::strncpy(st->name, name, sizeof(st->name) - 1);
    st->addr_context = addrContext;
    st->size_context = sizeContext;
#ifdef _WIN32
    // Les contextes invites sont souvent petits : la pile Windows reste >= 512 Ko (code HLE/VEH inclus)
    SIZE_T stack_sz = std::max<SIZE_T>(static_cast<SIZE_T>(sizeContext), 512 * 1024);
    st->win_fiber = CreateFiber(stack_sz, win_fiber_trampoline, st.get());
    if (!st->win_fiber) return -1;
#else
    (void)sizeContext;
#endif
    std::lock_guard<std::mutex> lock(g_fiber_mutex);
    auto old = g_fibers.find(fiber);
    if (old != g_fibers.end()) { // reinitialisation : ne pas fuiter l'ancienne fibre Windows
#ifdef _WIN32
        if (old->second->win_fiber && old->second->win_fiber != GetCurrentFiber())
            DeleteFiber(old->second->win_fiber);
#endif
        g_fibers.erase(old);
    }
    g_fibers[fiber] = std::move(st);
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceFiberRun(void* fiber, uint64_t argOnRunTo, uint64_t* argOnReturn) {
    SceFiberState* st = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_fiber_mutex);
        auto it = g_fibers.find(fiber);
        if (it == g_fibers.end()) return -1;
        st = it->second.get();
    }
    if (st->finished) return 0;

#ifdef _WIN32
    if (!IsThreadAFiber()) {
        ConvertThreadToFiber(nullptr);
    }
    void* caller_win = GetCurrentFiber();
    SceFiberState* prev = t_current_fiber;
    st->caller_win_fiber = caller_win;
    st->caller_fiber = prev;
    st->arg_on_run = argOnRunTo;
    t_fiber_yield_arg = argOnRunTo;
    t_current_fiber = st;

    SwitchToFiber(st->win_fiber);

    t_current_fiber = prev;
    restore_current_tcb_fs();
    if (argOnReturn) *argOnReturn = t_fiber_yield_arg;
#else
    (void)argOnRunTo; (void)argOnReturn;
#endif
    return 0;
}

// Switch : la fibre courante se suspend et la cible prend sa place ; quand la cible
// fait ReturnToThread, on revient au thread d'origine (et non a la fibre qui a switche).
static int SYSV_ABI hle_sceFiberSwitch(void* fiber, uint64_t argOnRunTo, uint64_t* argOnReturn) {
    SceFiberState* cur = t_current_fiber;
    if (!cur) return hle_sceFiberRun(fiber, argOnRunTo, argOnReturn);
#ifdef _WIN32
    SceFiberState* st = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_fiber_mutex);
        auto it = g_fibers.find(fiber);
        if (it == g_fibers.end()) return -1;
        st = it->second.get();
    }
    if (st->finished || st == cur) return -1;
    st->caller_win_fiber = cur->caller_win_fiber;
    st->caller_fiber = cur->caller_fiber;
    st->arg_on_run = argOnRunTo;
    t_fiber_yield_arg = argOnRunTo;
    t_current_fiber = st;
    SwitchToFiber(st->win_fiber);
    // Reprise de 'cur' par un Run/Switch ulterieur
    t_current_fiber = cur;
    restore_current_tcb_fs();
    if (argOnReturn) *argOnReturn = t_fiber_yield_arg;
    return 0;
#else
    (void)argOnRunTo; (void)argOnReturn;
    return 0;
#endif
}

static int SYSV_ABI hle_sceFiberReturnToThread(uint64_t argOnReturn, uint64_t* argOnRun) {
    SceFiberState* cur = t_current_fiber;
    if (!cur || !cur->caller_win_fiber) return -1;

#ifdef _WIN32
    t_fiber_yield_arg = argOnReturn;
    void* back = cur->caller_win_fiber;
    SwitchToFiber(back);

    t_current_fiber = cur;
    restore_current_tcb_fs();
    if (argOnRun) *argOnRun = t_fiber_yield_arg;
#else
    (void)argOnReturn; (void)argOnRun;
#endif
    return 0;
}

static int SYSV_ABI hle_sceFiberGetSelf(void** fiber) {
    if (fiber) {
        *fiber = t_current_fiber ? t_current_fiber->guest_fiber : nullptr;
    }
    return 0;
}

static int SYSV_ABI hle_sceFiberFinalize(void* fiber) {
    std::unique_ptr<SceFiberState> removed;
    {
        std::lock_guard<std::mutex> lock(g_fiber_mutex);
        auto it = g_fibers.find(fiber);
        if (it == g_fibers.end()) return 0;
        removed = std::move(it->second);
        g_fibers.erase(it);
    }
#ifdef _WIN32
    if (removed && removed->win_fiber && removed->win_fiber != GetCurrentFiber()) {
        DeleteFiber(removed->win_fiber);
    }
#endif
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// SceFiberInfo : { u64 size; entry; argOnInitialize; addrContext; sizeContext; char name[32]; u64 sizeContextMargin }
static int SYSV_ABI hle_sceFiberGetInfo(void* fiber, uint8_t* info) {
    if (!fiber || !info) return static_cast<int>(0x80590001);
    std::lock_guard<std::mutex> lock(g_fiber_mutex);
    auto it = g_fibers.find(fiber);
    if (it == g_fibers.end()) return static_cast<int>(0x80590004); // SCE_FIBER_ERROR_INVALID
    const auto& st = *it->second;
    uint64_t sz; std::memcpy(&sz, info, 8);
    std::memset(info + 8, 0, (sz > 8 && sz <= 0x58) ? sz - 8 : 0x58 - 8);
    const uint64_t entry = reinterpret_cast<uint64_t>(st.entry), ctx = reinterpret_cast<uint64_t>(st.addr_context), csz = st.size_context;
    std::memcpy(info + 0x08, &entry, 8);
    std::memcpy(info + 0x10, &st.arg_on_init, 8);
    std::memcpy(info + 0x18, &ctx, 8);
    std::memcpy(info + 0x20, &csz, 8);
    std::memcpy(info + 0x28, st.name, 32);
    const uint64_t margin = g_fiber_size_check ? csz / 2 : static_cast<uint64_t>(-1); // inconnu si la mesure est desactivee
    std::memcpy(info + 0x48, &margin, 8);
    return 0;
}
static int SYSV_ABI hle_sceFiberRename(void* fiber, const char* name) {
    if (!fiber || !name) return static_cast<int>(0x80590001);
    std::lock_guard<std::mutex> lock(g_fiber_mutex);
    auto it = g_fibers.find(fiber);
    if (it == g_fibers.end()) return static_cast<int>(0x80590004);
    std::memset(it->second->name, 0, sizeof(it->second->name));
    std::strncpy(it->second->name, name, sizeof(it->second->name) - 1);
    return 0;
}
static int SYSV_ABI hle_sceFiberStartContextSizeCheck(uint32_t flags) { (void)flags; if (g_fiber_size_check) return static_cast<int>(0x80590005); g_fiber_size_check = true; return 0; }
static int SYSV_ABI hle_sceFiberStopContextSizeCheck() { if (!g_fiber_size_check) return static_cast<int>(0x80590005); g_fiber_size_check = false; return 0; }
void register_sce_fiber(SyscallManager& mgr) {
    REG_HLE("sceFiberOptParamInitialize", hle_sceFiberOptParamInitialize);
    REG_HLE("_sceFiberInitializeImpl", hle_sceFiberInitialize);
    REG_HLE("sceFiberInitialize", hle_sceFiberInitialize);
    REG_HLE("sceFiberRun", hle_sceFiberRun);
    REG_HLE("sceFiberSwitch", hle_sceFiberSwitch);
    REG_HLE("sceFiberReturnToThread", hle_sceFiberReturnToThread);
    REG_HLE("sceFiberGetSelf", hle_sceFiberGetSelf);
    REG_HLE("sceFiberFinalize", hle_sceFiberFinalize);
    REG_HLE("sceFiberGetInfo", hle_sceFiberGetInfo);
    REG_HLE("sceFiberRename", hle_sceFiberRename);
    REG_HLE("sceFiberStartContextSizeCheck", hle_sceFiberStartContextSizeCheck);
    REG_HLE("sceFiberStopContextSizeCheck", hle_sceFiberStopContextSizeCheck);
}

} // namespace Kernel
