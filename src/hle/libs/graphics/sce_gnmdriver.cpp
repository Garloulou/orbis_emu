// =========================================================================
// libSceGnmDriver : soumission des command buffers GPU (GCN)
// =========================================================================

#include "hle/hle_internal.h"

namespace Kernel {

static std::mutex g_video_eq_mutex;
struct GnmEqEntry {
    int32_t eq = 0;
    uint32_t id = 0;
    void*   udata = nullptr;
};
static std::vector<GnmEqEntry> g_gnm_eqs;

static void notify_gnm_eop_events() {
    std::vector<GnmEqEntry> entries;
    {
        std::lock_guard<std::mutex> lock(g_video_eq_mutex);
        entries = g_gnm_eqs;
    }
    for (const auto& e : entries) {
        SyscallManager::trigger_equeue_event(e.eq, e.id, -0x0E /* GraphicsCore */, 0, e.udata);
    }
}

// =========================================================================
// libSceGnmDriver (AMD GCN / GNM GPU Command Processor HLE)
// =========================================================================

static uint32_t SYSV_ABI hle_sceGnmAreSubmitsAllowed() {
    return 1; // Autoriser les soumissions GPU
}

static int32_t SYSV_ABI hle_sceGnmSubmitCommandBuffers(uint32_t count, void** dcbGpuAddrs, uint32_t* dcbSizesInBytes,
                                                       void** ccbGpuAddrs, uint32_t* ccbSizesInBytes) {
    TRACE_TICK("SubmitCommandBuffers");
    static std::atomic<uint64_t> s_submits{0};
    uint64_t n = ++s_submits;
    if (n <= 3 || (n % 600 == 0)) {
        std::cout << "[HLE - sceGnmSubmitCommandBuffers] Submit #" << n << " (count=" << count << ")\n";
    }
    if (count > 0 && dcbGpuAddrs && dcbSizesInBytes) {
        GnmProcessor::instance().submit_command_buffers(count, dcbGpuAddrs, dcbSizesInBytes, ccbGpuAddrs, ccbSizesInBytes);
    }
    notify_gnm_eop_events();
    restore_current_tcb_fs();
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmSubmitAndFlipCommandBuffers(uint32_t count, void** dcbGpuAddrs, uint32_t* dcbSizesInBytes,
                                                              void** ccbGpuAddrs, uint32_t* ccbSizesInBytes,
                                                              int32_t videoOutHandle, uint32_t displayBufferIndex,
                                                              uint32_t flipMode, int64_t flipArg) {
    TRACE_TICK("SubmitAndFlip");
    (void)videoOutHandle; (void)flipMode;
    static std::atomic<uint64_t> s_flips{0};
    extern std::thread::id g_render_thread_id;
    extern std::atomic<uint64_t> g_render_sleep_us;
    uint64_t n = ++s_flips;
    g_render_thread_id = std::this_thread::get_id();
    static std::atomic<uint64_t> s_sum_gnm_us{0};
    static std::atomic<uint64_t> s_sum_disp_us{0};
    auto t0 = std::chrono::steady_clock::now();
    if (count > 0 && dcbGpuAddrs && dcbSizesInBytes) { // garde contre un submit vide/invalide
        ScopedWaitGuard wg([]() {});
        GnmProcessor::instance().submit_command_buffers(count, dcbGpuAddrs, dcbSizesInBytes, ccbGpuAddrs, ccbSizesInBytes);
    }
    auto t1 = std::chrono::steady_clock::now();
    g_last_flip_arg = static_cast<uint64_t>(flipArg);
    {
        ScopedWaitGuard wg([]() {});
        DisplayManager::instance().submit_flip(static_cast<int>(displayBufferIndex));
    }
    if (has_pending_exception()) {
        deliver_pending_exception_on_current_thread();
    }
    auto t2 = std::chrono::steady_clock::now();
    s_sum_gnm_us.fetch_add(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count(), std::memory_order_relaxed);
    s_sum_disp_us.fetch_add(std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count(), std::memory_order_relaxed);
    if (n <= 3 || (n % 60 == 0)) {
        extern std::atomic<uint64_t> g_prof_sleep_us;
        extern std::atomic<uint64_t> g_render_sync_us;
        static auto s_prev_flip = t0;
        auto dt_total = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - s_prev_flip).count();
        auto sum_gnm  = s_sum_gnm_us.exchange(0, std::memory_order_relaxed) / 1000;
        auto sum_disp = s_sum_disp_us.exchange(0, std::memory_order_relaxed) / 1000;
        auto sum_slp  = g_prof_sleep_us.exchange(0, std::memory_order_relaxed) / 1000;
        auto sum_rslp = g_render_sleep_us.exchange(0, std::memory_order_relaxed) / 1000;
        auto sum_rsync = g_render_sync_us.exchange(0, std::memory_order_relaxed) / 1000;
        s_prev_flip = t2;
        std::cout << "[HLE - sceGnmSubmitAndFlipCommandBuffers] Flip #" << n << " (buf=" << displayBufferIndex
                  << ", sum_gnm=" << sum_gnm << "ms, sum_disp=" << sum_disp
                  << "ms, r_sync=" << sum_rsync << "ms, r_sleep=" << sum_rslp
                  << "ms, all_sleep=" << sum_slp << "ms, total_60f=" << dt_total << "ms)\n";
    }
    notify_gnm_eop_events();
    notify_flip_events(flipArg);
    restore_current_tcb_fs();
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmSubmitCommandBuffersForWorkload(uint64_t workloadId, uint32_t count, void** dcbGpuAddrs,
                                                                  uint32_t* dcbSizesInBytes, void** ccbGpuAddrs,
                                                                  uint32_t* ccbSizesInBytes) {
    (void)workloadId;
    return hle_sceGnmSubmitCommandBuffers(count, dcbGpuAddrs, dcbSizesInBytes, ccbGpuAddrs, ccbSizesInBytes);
}

static int32_t SYSV_ABI hle_sceGnmSubmitAndFlipCommandBuffersForWorkload(uint64_t workloadId, uint32_t count, void** dcbGpuAddrs,
                                                                         uint32_t* dcbSizesInBytes, void** ccbGpuAddrs,
                                                                         uint32_t* ccbSizesInBytes, int32_t videoOutHandle,
                                                                         uint32_t displayBufferIndex, uint32_t flipMode,
                                                                         int64_t flipArg) {
    (void)workloadId;
    return hle_sceGnmSubmitAndFlipCommandBuffers(count, dcbGpuAddrs, dcbSizesInBytes, ccbGpuAddrs, ccbSizesInBytes,
                                                 videoOutHandle, displayBufferIndex, flipMode, flipArg);
}

static int32_t SYSV_ABI hle_sceGnmBeginWorkload(uint32_t workloadStream, uint64_t* outWorkloadId) {
    (void)workloadStream;
    static std::atomic<uint64_t> s_wl{1};
    if (outWorkloadId) *outWorkloadId = s_wl.fetch_add(1);
    return 0;
}

static uint64_t SYSV_ABI hle_sceGnmGetGpuCoreClockFrequency() { return 800000000ULL; } // 800 MHz (PS4 de base)

static int32_t SYSV_ABI hle_sceGnmEndWorkload(uint64_t workloadId) {
    (void)workloadId;
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmSubmitDone() {
    TRACE_TICK("SubmitDone");
    notify_gnm_eop_events();
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmFlushGarlic() {
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmAddEqEvent(int32_t eq, uint32_t id, void* udata) {
    std::cout << "[HLE - sceGnmAddEqEvent] eq=0x" << std::hex << eq << " id=0x" << id << " udata=" << udata << std::dec << "\n";
    std::lock_guard<std::mutex> lock(g_video_eq_mutex);
    for (auto& e : g_gnm_eqs) {
        if (e.eq == eq && e.id == id) { e.udata = udata; return 0; }
    }
    g_gnm_eqs.push_back({eq, id, udata});
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmDeleteEqEvent(int32_t eq, uint32_t id) {
    std::lock_guard<std::mutex> lock(g_video_eq_mutex);
    g_gnm_eqs.erase(std::remove_if(g_gnm_eqs.begin(), g_gnm_eqs.end(),
                    [eq, id](const GnmEqEntry& e) { return e.eq == eq && e.id == id; }), g_gnm_eqs.end());
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmRegisterOwner(uint32_t* ownerHandle, const char* name) {
    (void)name;
    static uint32_t s_owner = 1;
    if (ownerHandle) *ownerHandle = s_owner++;
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmRegisterResource(uint64_t* resourceHandle, uint32_t ownerHandle,
                                                   const void* baseAddr, size_t sizeInBytes, const char* name,
                                                   int32_t resourceType, uint64_t userData) {
    (void)ownerHandle; (void)baseAddr; (void)sizeInBytes; (void)name; (void)resourceType; (void)userData;
    static uint64_t s_res = 1;
    if (resourceHandle) *resourceHandle = s_res++;
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmQueryResourceRegistrationUserMemoryRequirements(size_t* sizeInBytes) {
    if (sizeInBytes) *sizeInBytes = 64 * 1024;
    return 0;
}

static void* SYSV_ABI hle_sceGnmGetTheTessellationFactorRingBufferBaseAddress() {
    // Le ring buffer de tessellation fait 0x40800 octets cote SDK (0x10000 debordait).
    // Initialisation thread-safe (static locale) et alignement 64 Ko.
    static std::vector<uint8_t> s_tess_mem(0x80000 + 0x10000, 0);
    uintptr_t p = (reinterpret_cast<uintptr_t>(s_tess_mem.data()) + 0xFFFFu) & ~static_cast<uintptr_t>(0xFFFFu);
    return reinterpret_cast<void*>(p);
}

static uint32_t SYSV_ABI hle_sceGnmGetNumTcaUnits() { return 1; }
static int32_t SYSV_ABI hle_sceGnmDriverCaptureInProgress() { return 0; }
static int32_t SYSV_ABI hle_sceGnmDriverTraceInProgress() { return 0; }
static int32_t SYSV_ABI hle_sceGnmIsUserPaEnabled() { return 0; }
static uint32_t SYSV_ABI hle_sceGnmLogicalCuIndexToPhysicalCuIndex(uint32_t cu) { return cu; }
static uint32_t SYSV_ABI hle_sceGnmLogicalCuMaskToPhysicalCuMask(uint32_t mask) { return mask; }
// Files compute asynchrones (ACE). Signature SDK :
//   int sceGnmMapComputeQueue(uint32_t globalPipeId, uint32_t queueId, void* ringBaseAddr,
//                             uint32_t ringSizeInDW, void* readPtrAddr)  -> renvoie l'id de file.
// (L'ancienne version prenait un uint32_t* en 1er argument et ecrivait a l'adresse 0x1 : crash JoJo.)
struct ComputeRing {
    uint32_t* base = nullptr;
    uint32_t  size_dw = 0;
    uint32_t* read_ptr = nullptr;
    uint32_t  last_dw = 0;
};
static std::mutex g_compute_ring_mutex;
static std::unordered_map<uint32_t, ComputeRing> g_compute_rings;
static std::atomic<uint32_t> g_next_vqueue{1};

static int32_t SYSV_ABI hle_sceGnmMapComputeQueue(uint32_t globalPipeId, uint32_t queueId, void* ringBaseAddr,
                                                  uint32_t ringSizeInDW, void* readPtrAddr) {
    (void)globalPipeId; (void)queueId;
    const uint32_t id = g_next_vqueue.fetch_add(1);
    std::lock_guard<std::mutex> lk(g_compute_ring_mutex);
    ComputeRing r;
    r.base = static_cast<uint32_t*>(ringBaseAddr);
    r.size_dw = ringSizeInDW;
    r.read_ptr = static_cast<uint32_t*>(readPtrAddr);
    g_compute_rings[id] = r;
    return static_cast<int32_t>(id);
}

static int32_t SYSV_ABI hle_sceGnmMapComputeQueueWithPriority(uint32_t globalPipeId, uint32_t queueId, void* ringBaseAddr,
                                                              uint32_t ringSizeInDW, void* readPtrAddr, uint32_t priority) {
    (void)priority;
    return hle_sceGnmMapComputeQueue(globalPipeId, queueId, ringBaseAddr, ringSizeInDW, readPtrAddr);
}

// sceGnmDingDong(vqueueId, nextStartOffsetInDw) : le jeu a ecrit des paquets PM4 dans l'anneau
// jusqu'a nextStartOffsetInDw -> on les execute (dispatchs compute), puis on avance le read pointer.
static int32_t SYSV_ABI hle_sceGnmDingDong(uint32_t vqueueId, uint32_t nextStartOffsetInDw) {
    ComputeRing r;
    {
        std::lock_guard<std::mutex> lk(g_compute_ring_mutex);
        auto it = g_compute_rings.find(vqueueId);
        if (it == g_compute_rings.end() || !it->second.base || it->second.size_dw == 0) return 0;
        r = it->second;
        it->second.last_dw = nextStartOffsetInDw % it->second.size_dw;
    }
    const uint32_t next = nextStartOffsetInDw % r.size_dw;
    auto run = [&](uint32_t from, uint32_t to) {
        if (to <= from) return;
        void* addr = r.base + from;
        uint32_t bytes = (to - from) * 4U;
        GnmProcessor::instance().submit_command_buffers(1, &addr, &bytes, nullptr, nullptr);
    };
    if (next >= r.last_dw) run(r.last_dw, next);
    else { run(r.last_dw, r.size_dw); run(0, next); } // l'anneau a reboucle
    if (r.read_ptr) *r.read_ptr = next;
    restore_current_tcb_fs();
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmDingDongForWorkload(uint32_t vqueueId, uint32_t nextStartOffsetInDw, uint64_t workloadId) {
    (void)workloadId;
    return hle_sceGnmDingDong(vqueueId, nextStartOffsetInDw);
}

static int32_t SYSV_ABI hle_sceGnmUnmapComputeQueue(uint32_t vqueueId) {
    std::lock_guard<std::mutex> lk(g_compute_ring_mutex);
    g_compute_rings.erase(vqueueId);
    return 0;
}
static int32_t SYSV_ABI hle_sceGnmCreateWorkloadStream(const char* name, uint32_t* workloadStream) {
    (void)name;
    static uint32_t s_ws = 1;
    if (workloadStream) *workloadStream = s_ws++;
    return 0;
}
static int32_t SYSV_ABI hle_sceGnmZero() { return 0; }

// sceGnmSetCsShader = SetCsShaderWithModifier sans modificateur
static int32_t SYSV_ABI hle_sceGnmSetCsShader(uint32_t* cmdBuffer, uint32_t numDwords, const CsStageRegisters* csRegs) {
    return hle_sceGnmSetCsShaderWithModifier(cmdBuffer, numDwords, csRegs, 0);
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_gnmdriver(SyscallManager& mgr) {
    REG_HLE("sceGnmAreSubmitsAllowed", hle_sceGnmAreSubmitsAllowed);
    REG_HLE("sceGnmDrawInitDefaultHardwareState", hle_sceGnmDrawInitDefaultHardwareState);
    REG_HLE("sceGnmDrawInitDefaultHardwareState175", hle_sceGnmDrawInitDefaultHardwareState);
    REG_HLE("sceGnmDrawInitDefaultHardwareState200", hle_sceGnmDrawInitDefaultHardwareState);
    REG_HLE("sceGnmDrawInitDefaultHardwareState350", hle_sceGnmDrawInitDefaultHardwareState);
    REG_HLE("sceGnmDrawInitToDefaultContextState400", hle_sceGnmDrawInitDefaultHardwareState);
    REG_HLE("sceGnmDispatchInitDefaultHardwareState", hle_sceGnmDispatchInitDefaultHardwareState);
    REG_HLE("sceGnmSetVsShader", hle_sceGnmSetVsShader);
    REG_HLE("sceGnmUpdateVsShader", hle_sceGnmUpdateVsShader);
    REG_HLE("sceGnmSetPsShader350", hle_sceGnmSetPsShader350);
    REG_HLE("sceGnmUpdatePsShader350", hle_sceGnmUpdatePsShader350);
    // Variantes SDK < 3.50 : meme PsStageRegisters, meme encodage PM4
    REG_HLE("sceGnmSetPsShader", hle_sceGnmSetPsShader350);
    REG_HLE("sceGnmUpdatePsShader", hle_sceGnmUpdatePsShader350);
    REG_HLE("sceGnmSetCsShader", hle_sceGnmSetCsShader);
    REG_HLE("sceGnmSetCsShaderWithModifier", hle_sceGnmSetCsShaderWithModifier);
    REG_HLE("sceGnmSetEmbeddedVsShader", hle_sceGnmSetEmbeddedVsShader);
    REG_HLE("sceGnmSetEmbeddedPsShader", hle_sceGnmSetEmbeddedPsShader);
    REG_HLE("sceGnmDrawIndex", hle_sceGnmDrawIndex);
    REG_HLE("sceGnmDrawIndexAuto", hle_sceGnmDrawIndexAuto);
    REG_HLE("sceGnmDrawIndexOffset", hle_sceGnmDrawIndexOffset);
    REG_HLE("sceGnmDrawIndexIndirect", hle_sceGnmDrawIndexIndirect);
    REG_HLE("sceGnmDrawIndexMultiInstanced", hle_sceGnmDrawIndexMultiInstanced);
    REG_HLE("sceGnmDrawIndirect", hle_sceGnmDrawIndirect);
    REG_HLE("sceGnmDrawOpaqueAuto", hle_sceGnmDrawOpaqueAuto);
    REG_HLE("sceGnmDispatchDirect", hle_sceGnmDispatchDirect);
    REG_HLE("sceGnmDispatchIndirect", hle_sceGnmDispatchIndirect);
    REG_HLE("sceGnmSetVgtControl", hle_sceGnmSetVgtControl);
    REG_HLE("sceGnmResetVgtControl", hle_sceGnmResetVgtControl);
    REG_HLE("sceGnmInsertPopMarker", hle_sceGnmInsertMarkerNop);
    REG_HLE("sceGnmInsertPushColorMarker", hle_sceGnmInsertMarkerNop);
    REG_HLE("sceGnmInsertPushMarker", hle_sceGnmInsertMarkerNop);
    REG_HLE("sceGnmInsertSetColorMarker", hle_sceGnmInsertMarkerNop);
    REG_HLE("sceGnmInsertSetMarker", hle_sceGnmInsertMarkerNop);
    REG_HLE("sceGnmInsertThreadTraceMarker", hle_sceGnmInsertMarkerNop);
    REG_HLE("sceGnmInsertWaitFlipDone", hle_sceGnmInsertWaitFlipDone);
    REG_HLE("sceGnmRequestFlipAndSubmitDone", hle_sceGnmRequestFlipAndSubmitDone);
    REG_HLE("sceGnmRequestFlipAndSubmitDoneForWorkload", hle_sceGnmRequestFlipAndSubmitDone);
    REG_HLE("sceGnmSubmitCommandBuffers", hle_sceGnmSubmitCommandBuffers);
    REG_HLE("sceGnmSubmitAndFlipCommandBuffers", hle_sceGnmSubmitAndFlipCommandBuffers);
    REG_HLE("sceGnmSubmitCommandBuffersForWorkload", hle_sceGnmSubmitCommandBuffersForWorkload);
    REG_HLE("sceGnmSubmitAndFlipCommandBuffersForWorkload", hle_sceGnmSubmitAndFlipCommandBuffersForWorkload);
    REG_HLE("sceGnmSubmitDone", hle_sceGnmSubmitDone);
    REG_HLE("sceGnmFlushGarlic", hle_sceGnmFlushGarlic);
    REG_HLE("sceGnmAddEqEvent", hle_sceGnmAddEqEvent);
    REG_HLE("sceGnmDeleteEqEvent", hle_sceGnmDeleteEqEvent);
    REG_HLE("sceGnmRegisterOwner", hle_sceGnmRegisterOwner);
    REG_HLE("sceGnmRegisterResource", hle_sceGnmRegisterResource);
    REG_HLE("sceGnmQueryResourceRegistrationUserMemoryRequirements", hle_sceGnmQueryResourceRegistrationUserMemoryRequirements);
    REG_HLE("sceGnmGetTheTessellationFactorRingBufferBaseAddress", hle_sceGnmGetTheTessellationFactorRingBufferBaseAddress);
    REG_HLE("sceGnmGetNumTcaUnits", hle_sceGnmGetNumTcaUnits);
    REG_HLE("sceGnmDriverCaptureInProgress", hle_sceGnmDriverCaptureInProgress);
    REG_HLE("sceGnmDriverTraceInProgress", hle_sceGnmDriverTraceInProgress);
    REG_HLE("sceGnmIsUserPaEnabled", hle_sceGnmIsUserPaEnabled);
    REG_HLE("sceGnmLogicalCuIndexToPhysicalCuIndex", hle_sceGnmLogicalCuIndexToPhysicalCuIndex);
    REG_HLE("sceGnmLogicalCuMaskToPhysicalCuMask", hle_sceGnmLogicalCuMaskToPhysicalCuMask);
    REG_HLE("sceGnmMapComputeQueue", hle_sceGnmMapComputeQueue);
    REG_HLE("sceGnmMapComputeQueueWithPriority", hle_sceGnmMapComputeQueueWithPriority);
    REG_HLE("sceGnmUnmapComputeQueue", hle_sceGnmUnmapComputeQueue);
    REG_HLE("sceGnmDingDong", hle_sceGnmDingDong);
    REG_HLE("sceGnmDingDongForWorkload", hle_sceGnmDingDongForWorkload);
    REG_HLE("sceGnmCreateWorkloadStream", hle_sceGnmCreateWorkloadStream);
    REG_HLE("sceGnmBeginWorkload", hle_sceGnmBeginWorkload);
    REG_HLE("sceGnmEndWorkload", hle_sceGnmEndWorkload);
    REG_HLE("sceGnmGetGpuCoreClockFrequency", hle_sceGnmGetGpuCoreClockFrequency);

    const char* gnm_zero_stubs[] = {
        "sceGnmComputeWaitOnAddress", "sceGnmComputeWaitSemaphore", "sceGnmDebugHardwareStatus",
        "sceGnmDestroyWorkloadStream",
        "sceGnmDisableMipStatsReport", "sceGnmDriverTriggerCapture", "sceGnmFindResourcesPublic",
        "sceGnmGetEqEventType", "sceGnmGetEqTimeStamp", "sceGnmGetGpuInfoStatus",
        "sceGnmGetLastWaitedAddress", "sceGnmGetOwnerName", "sceGnmGetProtectionFaultTimeStamp",
        "sceGnmGetResourceBaseAddressAndSizeInBytes", "sceGnmGetResourceName",
        "sceGnmGetResourceType", "sceGnmGetResourceUserData", "sceGnmGetShaderProgramBaseAddress",
        "sceGnmGetShaderStatus", "sceGnmLogicalTcaUnitToPhysical",
        "sceGnmRegisterGdsResource", "sceGnmRequestMipStatsReportAndReset",
        "sceGnmSetEsShader", "sceGnmSetGsRingSizes",
        "sceGnmSetGsShader", "sceGnmSetHsShader", "sceGnmSetLsShader",
        "sceGnmSetResourceRegistrationUserMemory",
        "sceGnmSetWaveLimitMultipliers", "sceGnmSetupMipStatsReport",
        "sceGnmUnregisterAllResourcesForOwner", "sceGnmUnregisterOwnerAndResources",
        "sceGnmUnregisterResource", "sceGnmUpdateGsShader", "sceGnmUpdateHsShader"
    };
    for (const char* gfn : gnm_zero_stubs) {
        REG_HLE(gfn, hle_sceGnmZero);
    }

    extern void register_sce_gnmx(SyscallManager& mgr);
    register_sce_gnmx(mgr);
}

} // namespace Kernel
