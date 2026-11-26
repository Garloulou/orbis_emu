#include "kernel/syscalls.h"
#include "kernel/display.h"
#include "kernel/d3d11_backend.h"
#include "kernel/gnm.h"
#include "kernel/videodec.h"
#include "loader/elf.h"
#include <iostream>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <mutex>
#include <atomic>
#include <thread>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <string>

extern std::atomic<uint64_t> g_veh_fs_restore_count;
#include <unordered_map>
#include <memory>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#endif

namespace Kernel {

// =========================================================================
// VideoOut & Display Sync
// =========================================================================

static uint64_t g_last_flip_arg = 0;
static std::mutex g_video_eq_mutex;
struct VideoEqEntry {
    int32_t eq = 0;
    void*   udata = nullptr;
};
static std::vector<VideoEqEntry> g_flip_eqs;

struct GnmEqEntry {
    int32_t eq = 0;
    uint32_t id = 0;
    void*   udata = nullptr;
};
static std::vector<GnmEqEntry> g_gnm_eqs;
static std::vector<VideoEqEntry> g_vblank_eqs;

static void notify_flip_events(int64_t flipArg) {
    std::vector<VideoEqEntry> entries;
    {
        std::lock_guard<std::mutex> lock(g_video_eq_mutex);
        entries = g_flip_eqs;
    }
    for (const auto& e : entries) {
        SyscallManager::trigger_equeue_event(e.eq, 0, -0x09 /* SCE_VIDEO_OUT_EVENT_FLIP */, flipArg, e.udata);
    }
    // Approximation : chaque flip correspond a un vblank (evite les blocages des jeux
    // qui attendent un evenement VBLANK sur leur equeue).
    std::vector<VideoEqEntry> vb;
    {
        std::lock_guard<std::mutex> lock(g_video_eq_mutex);
        vb = g_vblank_eqs;
    }
    for (const auto& e : vb) {
        SyscallManager::trigger_equeue_event(e.eq, 1, -0x09 /* SCE_VIDEO_OUT_EVENT_VBLANK */, 0, e.udata);
    }
}

static void notify_gnm_eop_events() {
    std::vector<GnmEqEntry> entries;
    {
        std::lock_guard<std::mutex> lock(g_video_eq_mutex);
        entries = g_gnm_eqs;
    }
    for (const auto& e : entries) {
        SyscallManager::trigger_equeue_event(e.eq, e.id, 0x7FFF /* EOP */, 0, e.udata);
    }
}

static int SYSV_ABI hle_sceVideoOutOpen(int32_t userId, int32_t type, int32_t index, const void* param) {
    (void)userId; (void)type; (void)index; (void)param;
    std::cout << "[HLE - sceVideoOutOpen] Sortie video HDMI ouverte (handle=0x200).\n";
    DisplayManager::instance().initialize(1280, 720, "Orbis PS4 Emulator");
    return 0x200;
}

static int SYSV_ABI hle_sceVideoOutClose(int32_t handle) {
    (void)handle;
    return 0;
}

static int SYSV_ABI hle_sceVideoOutRegisterBuffers(int32_t handle, int32_t startIdx, void* const* addresses, int32_t numBuffers, const void* param) {
    (void)handle; (void)startIdx; (void)param;
    std::cout << "[HLE - sceVideoOutRegisterBuffers] " << numBuffers << " tampons de rendu video enregistres.\n";
    DisplayManager::instance().initialize(1280, 720, "Orbis PS4 Emulator");
    DisplayManager::instance().register_buffers(addresses, numBuffers);
    GnmProcessor::instance().set_display_buffers(addresses, numBuffers);
    return 0;
}

static int SYSV_ABI hle_sceVideoOutUnregisterBuffers(int32_t handle, int32_t attrIndex) {
    (void)handle; (void)attrIndex;
    return 0;
}

static int SYSV_ABI hle_sceVideoOutSubmitFlip(int32_t handle, int32_t bufferIndex, uint32_t flipMode, int64_t flipArg) {
    (void)handle; (void)flipMode;
    g_last_flip_arg = static_cast<uint64_t>(flipArg);
    DisplayManager::instance().submit_flip(bufferIndex);
    notify_flip_events(flipArg);
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceVideoOutGetFlipStatus(int32_t handle, SceVideoOutFlipStatus* status) {
    (void)handle;
    if (status) {
        uint64_t fc = DisplayManager::instance().get_frame_count();
        auto now = std::chrono::steady_clock::now().time_since_epoch();
        uint64_t tsc = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
        status->count          = fc;
        status->processTime    = 16666666ULL; // ~16.6ms en nanosecondes (60 FPS)
        status->tsc            = tsc;
        status->flipArg        = static_cast<int64_t>(g_last_flip_arg);
        status->submitTsc      = tsc > 16666666ULL ? tsc - 16666666ULL : 0;
        status->gcQueueNum     = 0;
        status->flipPendingNum = 0;
        status->currentBuffer  = 0;
    }
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceVideoOutGetVblankStatus(int32_t handle, void* status) {
    (void)handle;
    if (status) {
        static const auto s_t0 = std::chrono::steady_clock::now();
        auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - s_t0).count();
        uint64_t vb_count = static_cast<uint64_t>(elapsed_ns / 16666667LL) + 1ULL;
        uint64_t* qw = reinterpret_cast<uint64_t*>(status);
        qw[0] = vb_count;                                      // count (60 Hz)
        qw[1] = static_cast<uint64_t>(elapsed_ns / 1000LL);    // processTime (us)
        qw[2] = static_cast<uint64_t>(elapsed_ns);             // tsc
        qw[3] = 0;                                             // flags + pad
    }
    return 0;
}

static int SYSV_ABI hle_sceVideoOutGetResolutionStatus(int32_t handle, SceVideoOutResolutionStatus* st) {
    (void)handle;
    if (st) {
        st->fullWidth  = 1920;
        st->fullHeight = 1080;
        st->paneWidth  = 1920;
        st->paneHeight = 1080;
    }
    return 0;
}

static int SYSV_ABI hle_sceVideoOutAddFlipEvent(int32_t eq, int32_t handle, void* udata) {
    (void)handle;
    std::lock_guard<std::mutex> lock(g_video_eq_mutex);
    for (auto& e : g_flip_eqs) {
        if (e.eq == eq) { e.udata = udata; return 0; } // pas de doublon
    }
    g_flip_eqs.push_back({eq, udata});
    return 0;
}

static int SYSV_ABI hle_sceVideoOutDeleteFlipEvent(int32_t eq, int32_t handle) {
    (void)handle;
    std::lock_guard<std::mutex> lock(g_video_eq_mutex);
    g_flip_eqs.erase(std::remove_if(g_flip_eqs.begin(), g_flip_eqs.end(),
                     [eq](const VideoEqEntry& e) { return e.eq == eq; }), g_flip_eqs.end());
    return 0;
}

static int SYSV_ABI hle_sceVideoOutAddVblankEvent(int32_t eq, int32_t handle, void* udata) {
    (void)handle;
    std::lock_guard<std::mutex> lock(g_video_eq_mutex);
    for (auto& e : g_vblank_eqs) {
        if (e.eq == eq) { e.udata = udata; return 0; }
    }
    g_vblank_eqs.push_back({eq, udata});
    return 0;
}

static int SYSV_ABI hle_sceVideoOutDeleteVblankEvent(int32_t eq, int32_t handle) {
    (void)handle;
    std::lock_guard<std::mutex> lock(g_video_eq_mutex);
    g_vblank_eqs.erase(std::remove_if(g_vblank_eqs.begin(), g_vblank_eqs.end(),
                       [eq](const VideoEqEntry& e) { return e.eq == eq; }), g_vblank_eqs.end());
    return 0;
}

static int SYSV_ABI hle_sceVideoOutIsFlipPending(int32_t handle) { (void)handle; return 0; }
static int SYSV_ABI hle_sceVideoOutSetBufferAttribute(int32_t h, int32_t s, int32_t t, int32_t a, const void* o) {
    (void)h; (void)s; (void)t; (void)a; (void)o; return 0;
}
static int SYSV_ABI hle_sceVideoOutSetFlipRate(int32_t h, int32_t rate) { (void)h; (void)rate; return 0; }
static int SYSV_ABI hle_sceVideoOutGetDeviceCapabilityInfo_(int32_t handle, void* info, uint32_t busSpecifier) {
    (void)handle; (void)busSpecifier;
    if (info) std::memset(info, 0, 8);
    return 0;
}
static int SYSV_ABI hle_sceVideoOutZero() { return 0; }

// =========================================================================
// libSceGnmDriver (AMD GCN / GNM GPU Command Processor HLE)
// =========================================================================

static uint32_t SYSV_ABI hle_sceGnmAreSubmitsAllowed() {
    return 1; // Autoriser les soumissions GPU
}

static int32_t SYSV_ABI hle_sceGnmSubmitCommandBuffers(uint32_t count, void** dcbGpuAddrs, uint32_t* dcbSizesInBytes,
                                                       void** ccbGpuAddrs, uint32_t* ccbSizesInBytes) {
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
        GnmProcessor::instance().submit_command_buffers(count, dcbGpuAddrs, dcbSizesInBytes, ccbGpuAddrs, ccbSizesInBytes);
    }
    auto t1 = std::chrono::steady_clock::now();
    g_last_flip_arg = static_cast<uint64_t>(flipArg);
    DisplayManager::instance().submit_flip(static_cast<int>(displayBufferIndex));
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

static int32_t SYSV_ABI hle_sceGnmEndWorkload(uint64_t workloadId) {
    (void)workloadId;
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmSubmitDone() {
    notify_gnm_eop_events();
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmFlushGarlic() {
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmAddEqEvent(int32_t eq, uint32_t id, void* udata) {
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
static int32_t SYSV_ABI hle_sceGnmMapComputeQueue(uint32_t* vqueueId, uint32_t pipeId, uint32_t queueId,
                                                  void* ringBaseAddr, uint32_t ringSizeInDW, void* readPtrAddr) {
    (void)pipeId; (void)queueId; (void)ringBaseAddr; (void)ringSizeInDW; (void)readPtrAddr;
    static uint32_t s_vq = 1;
    if (vqueueId) *vqueueId = s_vq++;
    return 0;
}
static int32_t SYSV_ABI hle_sceGnmCreateWorkloadStream(const char* name, uint32_t* workloadStream) {
    (void)name;
    static uint32_t s_ws = 1;
    if (workloadStream) *workloadStream = s_ws++;
    return 0;
}
static int32_t SYSV_ABI hle_sceGnmZero() { return 0; }

// =========================================================================
// SystemService, Sysmodule, UserService, SaveData, AppContent, RTC
// =========================================================================

static int SYSV_ABI hle_sceSysmoduleLoadModule(uint32_t id) {
    std::cout << "[HLE - sceSysmoduleLoadModule] Module 0x" << std::hex << id << std::dec << "\n";
    return 0;
}
static int SYSV_ABI hle_sceSysmoduleLoadModuleInternalWithArg(uint32_t id, size_t argc, const void* argv, void* opts) {
    (void)argc; (void)argv; (void)opts;
    std::cout << "[HLE - sceSysmoduleLoadModuleInternalWithArg] Module 0x" << std::hex << id << std::dec << "\n";
    return 0;
}
static int SYSV_ABI hle_sceSysmoduleIsLoaded(uint32_t id) { (void)id; return 0; }
static int SYSV_ABI hle_sceSysmoduleUnloadModule(uint32_t id) { (void)id; return 0; }

static int SYSV_ABI hle_sceSystemServiceHideSplashScreen() {
    std::cout << "[HLE - sceSystemServiceHideSplashScreen] Ecran de demarrage masque.\n";
    return 0;
}
static int SYSV_ABI hle_sceSystemServiceGetStatus(void* status) {
    if (status) std::memset(status, 0, 16);
    return 0;
}
static int SYSV_ABI hle_sceSystemServiceReceiveEvent(void* ev) {
    if (ev) std::memset(ev, 0, 8192);
    return -0x7F5EFFFB; // SCE_SYSTEM_SERVICE_ERROR_NO_EVENT (0x80A10005)
}
static int SYSV_ABI hle_sceSystemServiceGetDisplaySafeAreaInfo(float* info) {
    if (info) *info = 1.0f;
    return 0;
}
static int SYSV_ABI hle_sceSystemServiceParamGetInt(int paramId, int32_t* val) {
    if (!val) return -0x7F5EFFFE;
    switch (paramId) {
        case 1:    *val = 1; break;    // LANG: ENGLISH_US
        case 2:    *val = 2; break;    // DATE_FORMAT: DDMMYYYY
        case 3:    *val = 1; break;    // TIME_FORMAT: 24h
        case 4:    *val = 60; break;   // TIME_ZONE (minutes)
        case 5:    *val = 0; break;    // SUMMERTIME
        case 1000: *val = 1; break;    // ENTER_BUTTON_ASSIGN: CROSS (etait a tort sur l'id 2)
        default:   *val = 0; break;
    }
    return 0;
}

static int SYSV_ABI hle_sceUserServiceInitialize(void* params) {
    (void)params;
    std::cout << "[HLE - sceUserServiceInitialize] Service utilisateur initialise.\n";
    return 0;
}
static int SYSV_ABI hle_sceUserServiceTerminate() { return 0; }
static int SYSV_ABI hle_sceUserServiceGetInitialUser(int32_t* outUserId) {
    if (outUserId) *outUserId = 0x10000001;
    std::cout << "[HLE - sceUserServiceGetInitialUser] ID utilisateur initial (0x10000001).\n";
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetForegroundUser(int32_t* outUserId) {
    if (!outUserId) return static_cast<int>(0x80960002); // SCE_USER_SERVICE_ERROR_INVALID_ARGUMENT
    *outUserId = 0x10000001;
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetLoginUserIdList(int32_t* userIdList) {
    if (userIdList) {
        userIdList[0] = 0x10000001;
        userIdList[1] = -1;
        userIdList[2] = -1;
        userIdList[3] = -1;
    }
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetUserName(int32_t userId, char* userName, size_t size) {
    (void)userId;
    if (userName && size > 0) {
        std::strncpy(userName, "OrbisPlayer", size - 1);
        userName[size - 1] = '\0';
    }
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetUserColor(int32_t userId, int32_t* color) {
    (void)userId;
    if (color) *color = 0; // Blue
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetEvent(void* ev) {
    static std::atomic<bool> s_sent_login{false};
    if (!s_sent_login.exchange(true)) {
        if (ev) {
            uint32_t* p = reinterpret_cast<uint32_t*>(ev);
            p[0] = 0;          // SCE_USER_SERVICE_EVENT_TYPE_LOGIN
            p[1] = 0x10000001; // Initial user ID
        }
        return 0; // SCE_OK
    }
    if (ev) std::memset(ev, 0, 8);
    return -0x7F69FFF9; // SCE_USER_SERVICE_ERROR_NO_EVENT (0x80960007)
}

static int SYSV_ABI hle_sceRtcGetCurrentTick(uint64_t* tick) {
    if (tick) {
        auto now = std::chrono::system_clock::now().time_since_epoch();
        uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
        *tick = 62135596800000000ULL + us; // PS4 SceRtcTick epoch (0001-01-01)
    }
    return 0;
}

// sceRtcGetCurrentClock / ...LocalTime prennent un SceRtcDateTime* (et non un tick) :
// l'ancien alias vers GetCurrentTick ecrasait la structure avec un uint64.
struct SceRtcDateTime {
    uint16_t year, month, day, hour, minute, second;
    uint32_t microsecond;
};
static void fill_rtc_datetime(SceRtcDateTime* dt, bool local) {
    auto now = std::chrono::system_clock::now();
    auto us_total = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    std::time_t t = static_cast<std::time_t>(us_total / 1000000LL);
    std::tm tmv{};
#ifdef _WIN32
    if (local) localtime_s(&tmv, &t); else gmtime_s(&tmv, &t);
#else
    if (local) localtime_r(&t, &tmv); else gmtime_r(&t, &tmv);
#endif
    dt->year = static_cast<uint16_t>(tmv.tm_year + 1900);
    dt->month = static_cast<uint16_t>(tmv.tm_mon + 1);
    dt->day = static_cast<uint16_t>(tmv.tm_mday);
    dt->hour = static_cast<uint16_t>(tmv.tm_hour);
    dt->minute = static_cast<uint16_t>(tmv.tm_min);
    dt->second = static_cast<uint16_t>(tmv.tm_sec);
    dt->microsecond = static_cast<uint32_t>(us_total % 1000000LL);
}
static int SYSV_ABI hle_sceRtcGetCurrentClock(SceRtcDateTime* dt, int32_t tz) {
    (void)tz;
    if (!dt) return static_cast<int>(0x80B50002); // SCE_RTC_ERROR_INVALID_POINTER
    fill_rtc_datetime(dt, false);
    return 0;
}
static int SYSV_ABI hle_sceRtcGetCurrentClockLocalTime(SceRtcDateTime* dt) {
    if (!dt) return static_cast<int>(0x80B50002);
    fill_rtc_datetime(dt, true);
    return 0;
}

static int SYSV_ABI hle_sceSaveDataSetupSaveDataMemory2(const void* init) {
    (void)init;
    return 0;
}
static int SYSV_ABI hle_sceSaveDataGetSaveDataMemory2(const void* getParam) {
    (void)getParam;
    return 0;
}
static int SYSV_ABI hle_sceSaveDataSetSaveDataMemory2(const void* setParam) {
    (void)setParam;
    return 0;
}

// SceSaveDataMountResult : mountPoint[16] en tete. Sans lui le jeu lisait un chemin non initialise.
static int SYSV_ABI hle_sceSaveDataMount(const void* mount, void* result) {
    (void)mount;
    if (result) {
        std::memset(result, 0, 0x20);
        std::strcpy(static_cast<char*>(result), "/savedata0");
    }
    return 0;
}
static int SYSV_ABI hle_sceAppContentTemporaryDataGetAvailableSpaceKb(const char* mountPoint, size_t* availKb) {
    (void)mountPoint;
    if (availKb) *availKb = 1024ULL * 1024ULL; // 1 Go libre
    return 0;
}

static int SYSV_ABI hle_sceAppContentGetAddcontInfoList(uint32_t serviceLabel, void* list, uint32_t listNum, uint32_t* hitNum) {
    (void)serviceLabel; (void)list; (void)listNum;
    if (hitNum) *hitNum = 0;
    return 0;
}
static int SYSV_ABI hle_sceAppContentAppParamGetInt(int32_t paramId, int32_t* val) {
    // paramId 0 = SKU_FLAG : 3 = FULL (0 faisait croire a une demo/trial invalide)
    if (val) *val = (paramId == 0) ? 3 : 0;
    return 0;
}
static int SYSV_ABI hle_sceAppContentTemporaryDataMount2(int32_t option, char* mountPoint) {
    (void)option;
    if (mountPoint) std::strcpy(mountPoint, "/temp0");
    return 0;
}

static int SYSV_ABI hle_sceDiscMapIsRequestOnHDD(const char* path, uint64_t offset, uint64_t size, int* ret) {
    (void)path; (void)offset; (void)size;
    if (ret) *ret = 1;
    return 0;
}

// =========================================================================
// DualShock 4 (Pad), AudioOut, VR/HMD Stubs & Misc
// =========================================================================

static int SYSV_ABI hle_scePadInit() {
    std::cout << "[HLE - scePadInit] DualShock 4 initialise.\n";
    return 0;
}
static bool g_pad_opened = false;

static int SYSV_ABI hle_scePadOpen(int32_t userId, int32_t type, int32_t index, const void* pParam) {
    (void)userId; (void)type; (void)index; (void)pParam;
    // Beaucoup de jeux (Unity/Mono) ouvrent la manette plusieurs fois : on renvoie le meme
    // handle au lieu d'une erreur ALREADY_OPENED qui laissait le jeu sans controle.
    if (g_pad_opened) {
        return 0x100;
    }
    g_pad_opened = true;
    std::cout << "[HLE - scePadOpen] Manette ouverte (handle=0x100).\n";
    return 0x100;
}

static int SYSV_ABI hle_scePadClose(int32_t handle) {
    (void)handle;
    g_pad_opened = false;
    return 0;
}

static void write_safe_ps4_pad_data(ScePadData* guest_pData, const ScePadData& host_pad) {
    // Taille stricte sur SDK 0x1000051 : 112 octets (0x70) pour proteger le stack canary
    constexpr size_t SAFE_PAD_DATA_SIZE = 0x70;
    std::memset(guest_pData, 0, SAFE_PAD_DATA_SIZE);

    auto* dst = reinterpret_cast<uint8_t*>(guest_pData);
    const auto* src = reinterpret_cast<const uint8_t*>(&host_pad);

    // Copie buttons (0x00..0x03), leftStick (0x04..0x05), rightStick (0x06..0x07), analogButtons (0x08..0x09)
    std::memcpy(dst, src, 10);

    // Quaternion d'orientation identite (x,y,z,w) @0x0C : un quaternion nul casse les jeux a gyroscope
    const float qw = 1.0f;
    std::memcpy(dst + 0x18, &qw, sizeof(float));
    // Acceleration (@0x28) : gravite sur Y pour un pad immobile
    const float gy = 1.0f;
    std::memcpy(dst + 0x2C, &gy, sizeof(float));

    // Remplir touchData (0x34..0x4B) si TOUCH_PAD (0x00100000) est presse
    uint32_t btns = 0;
    std::memcpy(&btns, src, sizeof(uint32_t));
    if (btns & 0x00100000U) {
        dst[0x34] = 1; // touchNum = 1
        uint16_t tx = 960;
        uint16_t ty = 471;
        std::memcpy(dst + 0x3C, &tx, sizeof(uint16_t)); // touch[0].x
        std::memcpy(dst + 0x3E, &ty, sizeof(uint16_t)); // touch[0].y
        dst[0x40] = 1; // touch[0].id = 1
    }

    // Offsets officiels Orbis SDK 1.00 (0x1000051)
    dst[0x4C] = 1; // connected = true (offset exact apres touchData[0x34..0x4B])
    dst[0x68] = 1; // connectedCount = 1

    // Timestamp croissant (~60 Hz)
    static uint64_t pad_timestamp = 1000;
    pad_timestamp += 16666;
    std::memcpy(dst + 0x50, &pad_timestamp, sizeof(uint64_t));
}

static int SYSV_ABI hle_scePadReadState(int32_t handle, ScePadData* pData) {
    (void)handle;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) std::cout << "[HLE - scePadReadState] Premier appel (handle=0x" << std::hex << handle << std::dec << ")\n";
    if (!pData) {
        return static_cast<int>(0x80920001); // SCE_PAD_ERROR_INVALID_ARG
    }
    ScePadData host_pad{};
    DisplayManager::instance().get_pad_data(&host_pad);

    // ORBIS_AUTO_PAD est parse UNE seule fois (getenv + parsing a chaque lecture de pad
    // etait couteux : plusieurs centaines d'appels par seconde).
    // Format: "start-end:btn,start-end:btn" (ex: "180-190:right,210-220:cross")
    struct AutoPadEntry { uint64_t t0, t1; uint32_t mask; };
    static const std::vector<AutoPadEntry> s_auto_pad = [] {
        std::vector<AutoPadEntry> v;
        const char* auto_env = std::getenv("ORBIS_AUTO_PAD");
        if (!auto_env) return v;
        std::string spec(auto_env);
        size_t pos = 0;
        while (pos < spec.size()) {
            size_t comma = spec.find(',', pos);
            std::string item = (comma == std::string::npos) ? spec.substr(pos) : spec.substr(pos, comma - pos);
            size_t dash = item.find('-');
            size_t colon = item.find(':');
            if (dash != std::string::npos && colon != std::string::npos && dash < colon) {
                AutoPadEntry e{};
                e.t0 = std::strtoull(item.substr(0, dash).c_str(), nullptr, 10);
                e.t1 = std::strtoull(item.substr(dash + 1, colon - dash - 1).c_str(), nullptr, 10);
                std::string btn = item.substr(colon + 1);
                if (btn == "cross") e.mask = 0x00004000U;
                else if (btn == "circle") e.mask = 0x00002000U;
                else if (btn == "square") e.mask = 0x00008000U;
                else if (btn == "triangle") e.mask = 0x00001000U;
                else if (btn == "left") e.mask = 0x00000080U;
                else if (btn == "right") e.mask = 0x00000020U;
                else if (btn == "up") e.mask = 0x00000010U;
                else if (btn == "down") e.mask = 0x00000040U;
                else if (btn == "options") e.mask = 0x00000008U;
                else if (btn == "l1") e.mask = 0x00000400U;
                else if (btn == "r1") e.mask = 0x00000800U;
                else if (btn == "l2") e.mask = 0x00000100U;
                else if (btn == "r2") e.mask = 0x00000200U;
                if (e.mask) v.push_back(e);
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        return v;
    }();
    if (!s_auto_pad.empty()) {
        uint64_t call_idx = D3D11Backend::instance().frame_count();
        uint32_t cur = 0;
        std::memcpy(&cur, &host_pad, sizeof(uint32_t));
        for (const auto& e : s_auto_pad) {
            if (call_idx >= e.t0 && call_idx <= e.t1) cur |= e.mask;
        }
        std::memcpy(&host_pad, &cur, sizeof(uint32_t));
    }

    write_safe_ps4_pad_data(pData, host_pad);
    return 0;
}

static int SYSV_ABI hle_scePadRead(int32_t handle, ScePadData* pData, int32_t num) {
    (void)handle;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) std::cout << "[HLE - scePadRead] Premier appel (handle=0x" << std::hex << handle << std::dec << ")\n";
    if (!pData || num <= 0) {
        return 0;
    }
    ScePadData host_pad{};
    DisplayManager::instance().get_pad_data(&host_pad);
    write_safe_ps4_pad_data(&pData[0], host_pad);
    return 1; // 1 echantillon lu
}
static int SYSV_ABI hle_scePadGetControllerInformation(int32_t handle, void* info) {
    (void)handle;
    if (!info) {
        return static_cast<int>(0x80920001); // SCE_PAD_ERROR_INVALID_ARG
    }

    // Taille officielle ScePadControllerInformation = 28 octets (0x1C)
    std::memset(info, 0, 28);
    auto* bytes = reinterpret_cast<uint8_t*>(info);

    // touchPadInfo (0x00..0x07) : pixelDensity = 44.86f, res = 1920x943
    float density = 44.86f;
    uint16_t res_x = 1920;
    uint16_t res_y = 943;
    std::memcpy(bytes + 0x00, &density, sizeof(float));
    std::memcpy(bytes + 0x04, &res_x, sizeof(uint16_t));
    std::memcpy(bytes + 0x06, &res_y, sizeof(uint16_t));

    // stickInfo (0x08..0x0B) : deadzones par defaut DualShock 4
    bytes[0x08] = 13; // deadZoneLeft
    bytes[0x09] = 13; // deadZoneRight

    // connectionType (0x0C) = 0 (LOCAL), connectedCount (0x0D) = 1, connected (0x0E) = 1
    bytes[0x0C] = 0;
    bytes[0x0D] = 1;
    bytes[0x0E] = 1; // true -> debloque PS4_JoystickOpen()
    // deviceClass (0x10..0x13) = 0 (STANDARD, deja a 0 via memset)

    return 0;
}

static int SYSV_ABI hle_scePadGetHandle(int32_t userId, int32_t type, int32_t index) {
    (void)userId; (void)type; (void)index;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) std::cout << "[HLE - scePadGetHandle] userId=0x" << std::hex << userId << std::dec << " -> 0x100\n";
    return 0x100; // Meme handle que hle_scePadOpen
}

static int SYSV_ABI hle_scePadOpenExt(int32_t userId, int32_t type, int32_t index, const void* pParam) {
    (void)userId; (void)type; (void)index; (void)pParam;
    std::cout << "[HLE - scePadOpenExt] Manette etendue ouverte (handle=0x100).\n";
    return 0x100;
}

static int SYSV_ABI hle_scePadGetExtControllerInformation(int32_t handle, void* info) {
    (void)handle;
    if (info) {
        std::memset(info, 0, 36);
        auto* bytes = reinterpret_cast<uint8_t*>(info);
        bytes[0x08] = 13;
        bytes[0x09] = 13;
        bytes[0x0D] = 1; // connectedCount = 1
        bytes[0x0E] = 1; // connected = true
    }
    return 0;
}

// =========================================================================
// libSceAudioOut (Sortie audio PCM / Float via Windows waveOut)
// =========================================================================

struct AudioPort {
    std::mutex mtx;
    bool active = false;
    uint32_t grain = 256;
    uint32_t freq = 48000;
    uint32_t src_channels = 2;
    bool is_float = false;
    int32_t vol_l = 32768;
    int32_t vol_r = 32768;
#ifdef _WIN32
    static constexpr int NUM_BUFS = 6;
    HWAVEOUT hwo = nullptr;
    WAVEHDR hdrs[NUM_BUFS]{};
    std::vector<int16_t> bufs[NUM_BUFS];
    int next_buf = 0;
#endif
};

static constexpr int MAX_AUDIO_PORTS = 8;
static AudioPort g_audio_ports[MAX_AUDIO_PORTS];
static std::mutex g_audio_alloc_mutex;

static int SYSV_ABI hle_sceAudioOutInit() {
    std::cout << "[HLE - sceAudioOutInit] Audio initialise.\n";
#ifdef _WIN32
    timeBeginPeriod(1); // sleep_for(1ms) precis -> moins de sous-alimentation audio / jitter
#endif
    return 0;
}

static int SYSV_ABI hle_sceAudioOutOpen(int32_t userId, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t mode) {
    (void)userId; (void)type; (void)index;
    std::lock_guard<std::mutex> alloc_lk(g_audio_alloc_mutex);
    int slot = -1;
    for (int i = 0; i < MAX_AUDIO_PORTS; ++i) {
        if (!g_audio_ports[i].active) { slot = i; break; }
    }
    if (slot < 0) return -0x7FD9FFFE; // SCE_AUDIO_OUT_ERROR_PORT_FULL

    AudioPort& p = g_audio_ports[slot];
    std::lock_guard<std::mutex> lk(p.mtx);
    uint32_t fmt = mode & 0xFFU;
    // 0 S16_MONO, 1 S16_STEREO, 2 S16_8CH, 3 FLOAT_MONO, 4 FLOAT_STEREO, 5 FLOAT_8CH,
    // 6 S16_8CH_STD, 7 FLOAT_8CH_STD (6 et 7 etaient traites comme du stereo S16 : audio corrompu)
    p.is_float = (fmt >= 3 && fmt <= 5) || fmt == 7;
    p.src_channels = (fmt == 0 || fmt == 3) ? 1U : ((fmt == 2 || fmt == 5 || fmt == 6 || fmt == 7) ? 8U : 2U);
    p.freq = (freq == 0) ? 48000U : freq;
    p.grain = (len == 0) ? 256U : len;
    p.vol_l = 32768;
    p.vol_r = 32768;
    p.active = true;

#ifdef _WIN32
    p.next_buf = 0;
    WAVEFORMATEX wfx{};
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = p.freq;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = 4;
    wfx.nAvgBytesPerSec = p.freq * 4;
    if (waveOutOpen(&p.hwo, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        p.hwo = nullptr;
    }
    for (int b = 0; b < AudioPort::NUM_BUFS; ++b) {
        p.hdrs[b] = WAVEHDR{};
        p.bufs[b].assign(static_cast<size_t>(p.grain) * 2ULL, 0);
    }
#endif

    int handle = 0x300 + slot;
    std::cout << "[HLE - sceAudioOutOpen] Sortie audio (handle=0x" << std::hex << handle << std::dec
              << ", freq=" << p.freq << "Hz, grain=" << p.grain
              << ", ch=" << p.src_channels << (p.is_float ? ", float" : ", s16") << ").\n";
    return handle;
}

static int SYSV_ABI hle_sceAudioOutOutput(int32_t handle, const void* ptr) {
    int slot = handle - 0x300;
    if (slot < 0 || slot >= MAX_AUDIO_PORTS) return -1;
    AudioPort& p = g_audio_ports[slot];
    std::lock_guard<std::mutex> lk(p.mtx);
    if (!p.active) return -1;
    if (!ptr) return 0;

#ifdef _WIN32
    if (!p.hwo) {
        uint32_t ms = std::max(1U, (p.grain * 1000U) / p.freq);
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        restore_current_tcb_fs();
        return 0;
    }

    int bi = p.next_buf;
    WAVEHDR& hdr = p.hdrs[bi];
    int waited = 0;
    while ((hdr.dwFlags & WHDR_INQUEUE) && waited < 100) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ++waited;
    }
    if (hdr.dwFlags & WHDR_PREPARED) {
        waveOutUnprepareHeader(p.hwo, &hdr, sizeof(WAVEHDR));
    }

    int16_t* dst = p.bufs[bi].data();
    const uint32_t n = p.grain;
    const uint32_t ch = p.src_channels;
    const float gl = static_cast<float>(p.vol_l) / 32768.0f;
    const float gr = static_cast<float>(p.vol_r) / 32768.0f;

    if (p.is_float) {
        const float* src = static_cast<const float*>(ptr);
        for (uint32_t i = 0; i < n; ++i) {
            float l = src[i * ch + 0];
            float r = (ch >= 2) ? src[i * ch + 1] : l;
            int32_t il = static_cast<int32_t>(std::clamp(l * gl, -1.0f, 1.0f) * 32767.0f);
            int32_t ir = static_cast<int32_t>(std::clamp(r * gr, -1.0f, 1.0f) * 32767.0f);
            dst[i * 2 + 0] = static_cast<int16_t>(il);
            dst[i * 2 + 1] = static_cast<int16_t>(ir);
        }
    } else {
        const int16_t* src = static_cast<const int16_t*>(ptr);
        for (uint32_t i = 0; i < n; ++i) {
            int32_t l = src[i * ch + 0];
            int32_t r = (ch >= 2) ? src[i * ch + 1] : l;
            l = std::clamp((l * p.vol_l) >> 15, -32768, 32767);
            r = std::clamp((r * p.vol_r) >> 15, -32768, 32767);
            dst[i * 2 + 0] = static_cast<int16_t>(l);
            dst[i * 2 + 1] = static_cast<int16_t>(r);
        }
    }

    hdr = WAVEHDR{};
    hdr.lpData = reinterpret_cast<LPSTR>(dst);
    hdr.dwBufferLength = n * 4U;
    if (waveOutPrepareHeader(p.hwo, &hdr, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
        waveOutWrite(p.hwo, &hdr, sizeof(WAVEHDR));
    }
    p.next_buf = (bi + 1) % AudioPort::NUM_BUFS;
#else
    uint32_t ms = std::max(1U, (p.grain * 1000U) / p.freq);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
#endif
    restore_current_tcb_fs();
    return 0;
}

struct SceAudioOutOutputParam {
    int32_t     handle;
    uint32_t    pad;
    const void* ptr;
};

static int SYSV_ABI hle_sceAudioOutOutputs(const SceAudioOutOutputParam* param, uint32_t num) {
    if (!param) return -1;
    for (uint32_t i = 0; i < num; ++i) {
        hle_sceAudioOutOutput(param[i].handle, param[i].ptr);
    }
    return 0;
}

static int SYSV_ABI hle_sceAudioOutClose(int32_t handle) {
    int slot = handle - 0x300;
    if (slot < 0 || slot >= MAX_AUDIO_PORTS) return -1;
    AudioPort& p = g_audio_ports[slot];
    std::lock_guard<std::mutex> lk(p.mtx);
    if (!p.active) return 0;
#ifdef _WIN32
    if (p.hwo) {
        waveOutReset(p.hwo);
        for (int b = 0; b < AudioPort::NUM_BUFS; ++b) {
            if (p.hdrs[b].dwFlags & WHDR_PREPARED) {
                waveOutUnprepareHeader(p.hwo, &p.hdrs[b], sizeof(WAVEHDR));
            }
        }
        waveOutClose(p.hwo);
        p.hwo = nullptr;
    }
#endif
    p.active = false;
    return 0;
}

static int SYSV_ABI hle_sceAudioOutSetVolume(int32_t handle, int32_t flag, const int32_t* vol) {
    int slot = handle - 0x300;
    if (slot < 0 || slot >= MAX_AUDIO_PORTS || !vol) return -1;
    AudioPort& p = g_audio_ports[slot];
    std::lock_guard<std::mutex> lk(p.mtx);
    if (flag & 1) p.vol_l = vol[0];
    if (flag & 2) p.vol_r = vol[1];
    return 0;
}

static int SYSV_ABI hle_sceAudioOutGetPortState(int32_t handle, uint16_t* state) {
    (void)handle;
    if (state) {
        std::memset(state, 0, 16);
        state[0] = 1; // output = PRIMARY
        state[1] = 2; // channel = 2
    }
    return 0;
}

static int SYSV_ABI hle_sceAudioOutGetSystemState(void* state) {
    if (state) std::memset(state, 0, 16);
    return 0;
}
static int SYSV_ABI hle_sceAudioOutGetLastOutputTime(int32_t handle, uint64_t* outputTime) {
    (void)handle;
    if (outputTime) {
        auto now = std::chrono::steady_clock::now().time_since_epoch();
        *outputTime = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() / 100);
    }
    return 0;
}

static int SYSV_ABI hle_sceCameraIsAttached(int32_t index) { (void)index; return 0; }
static int SYSV_ABI hle_sceHmdErrorNotConnected() { return -0x7F07FFFB; }
static int SYSV_ABI hle_sceCommonStubZero() { return 0; }
static int SYSV_ABI hle_sceCommonStubMinusOne() { return -1; }

static int SYSV_ABI hle_sceNetPoolCreate(const char* name, int size, int flags) {
    (void)name; (void)size; (void)flags; return 1;
}
static int SYSV_ABI hle_sceNetResolverCreate(const char* name, int memid, int flags) {
    (void)name; (void)memid; (void)flags; return 1;
}
static int* SYSV_ABI hle_sceNetErrnoLoc() {
    static thread_local int net_errno = 0;
    return &net_errno;
}
static uint32_t SYSV_ABI hle_sceNetHtonl(uint32_t x) {
    return ((x & 0xFF) << 24) | ((x & 0xFF00) << 8) | ((x & 0xFF0000) >> 8) | ((x >> 24) & 0xFF);
}
static uint16_t SYSV_ABI hle_sceNetHtons(uint16_t x) {
    return static_cast<uint16_t>(((x & 0xFF) << 8) | ((x >> 8) & 0xFF));
}

// =========================================================================
// HLE manquants frequents pour Unity PS4 & Mono (SDK 4.50+)
// =========================================================================

static int SYSV_ABI hle_sceKernelGetCompiledSdkVersion(uint32_t* ver) {
    if (ver) *ver = 0x04508101;
    return 0;
}

struct SceKernelSwVersion {
    uint64_t size;
    char     version_string[0x1C];
    uint32_t version;
};

static int SYSV_ABI hle_sceKernelGetSystemSwVersion(SceKernelSwVersion* info) {
    if (!info) return static_cast<int>(0x8002000E); // EFAULT
    std::memset(info, 0, sizeof(SceKernelSwVersion));
    info->size = sizeof(SceKernelSwVersion);
    std::strncpy(info->version_string, "04.508.101", sizeof(info->version_string) - 1);
    info->version = 0x04508101;
    return 0;
}

static int SYSV_ABI hle_sceKernelAvailableFlexibleMemorySize(size_t* size) {
    if (size) *size = 512ULL * 1024 * 1024; // 512 Mo disponibles
    return 0;
}

static int SYSV_ABI hle_sceKernelConfiguredFlexibleMemorySize(size_t* size) {
    if (size) *size = 512ULL * 1024 * 1024;
    return 0;
}

static uint64_t SYSV_ABI hle_sceKernelGetProcessTimeCounter() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() / 100);
}

static uint64_t SYSV_ABI hle_sceKernelGetProcessTimeCounterFrequency() {
    return 10000000ULL; // 10 MHz (coherent avec division par 100 ns ci-dessus)
}

static uint64_t SYSV_ABI hle_sceKernelGetCpuFrequency() {
    return 1600000000ULL; // 1.6 GHz (CPU Jaguar PS4)
}

static int SYSV_ABI hle_sceKernelUuidCreate(void* uuid_out) {
    if (!uuid_out) return static_cast<int>(0x80020016); // EINVAL
    static uint64_t counter = 0x123456789ABCDEF0ULL;
    counter += 0x10001;
    std::memcpy(uuid_out, &counter, 8);
    std::memcpy(static_cast<uint8_t*>(uuid_out) + 8, &counter, 8);
    return 0;
}



static int SYSV_ABI hle_sceSystemServiceGetRenderingMode() {
    return 0; // 1080p standard
}

static int SYSV_ABI hle_sceAppContentInitialize(const void* initParam, void* bootParam) {
    (void)initParam; // parametre d'entree (const) : ne plus l'ecraser
    if (bootParam) std::memset(bootParam, 0, 16);
    return 0;
}

static int SYSV_ABI hle_sceSaveDataInitialize3(const void* initParam) {
    (void)initParam;
    return 0;
}

static int SYSV_ABI hle_sceNpTrophyCreateContext(int32_t* context, int32_t userId, uint32_t serviceLabel, uint64_t options) {
    (void)userId; (void)serviceLabel; (void)options;
    if (context) *context = 1;
    return 0;
}

static int SYSV_ABI hle_sceNpTrophyCreateHandle(int32_t* handle) {
    if (handle) *handle = 1;
    return 0;
}

static int SYSV_ABI hle_sceNpTrophyGetTrophyUnlockState(int32_t context, int32_t handle, uint32_t* flags, uint32_t* count) {
    (void)context; (void)handle;
    if (flags) std::memset(flags, 0, 16); // SceNpTrophyFlagArray = uint32_t[4]
    if (count) *count = 0;
    return 0;
}

// Etat du dialogue : 0 NONE, 1 INITIALIZED, 2 RUNNING, 3 FINISHED
static std::atomic<int> g_msgdlg_status{0};
static int SYSV_ABI hle_sceMsgDialogInitialize() { g_msgdlg_status = 1; return 0; }
static int SYSV_ABI hle_sceMsgDialogOpen(const void* param) {
    (void)param;
    g_msgdlg_status = 3; // valide immediatement
    return 0;
}
static int SYSV_ABI hle_sceMsgDialogClose() { g_msgdlg_status = 1; return 0; }
static int SYSV_ABI hle_sceMsgDialogTerminate() { g_msgdlg_status = 0; return 0; }
static int SYSV_ABI hle_sceMsgDialogUpdateStatus() {
    return g_msgdlg_status.load();
}

static int SYSV_ABI hle_sceMsgDialogGetResult(void* result) {
    if (result) {
        std::memset(result, 0, 16);
        auto* r = static_cast<int32_t*>(result);
        r[1] = 0; // SCE_COMMON_DIALOG_RESULT_OK
        r[2] = 1; // buttonId = YES/OK
    }
    return 0;
}

static int SYSV_ABI hle_sceNetCtlGetState(int32_t* state) {
    if (state) *state = 0; // SCE_NET_CTL_STATE_DISCONNECTED
    return 0;
}
static uint32_t SYSV_ABI hle_sceNetNtohl(uint32_t x) {
    return ((x & 0xFF) << 24) | ((x & 0xFF00) << 8) | ((x & 0xFF0000) >> 8) | ((x >> 24) & 0xFF);
}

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
};

static std::mutex g_fiber_mutex;
static std::unordered_map<void*, std::unique_ptr<SceFiberState>> g_fibers;
static thread_local SceFiberState* t_current_fiber = nullptr;
static thread_local uint64_t t_fiber_yield_arg = 0;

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
    (void)name; (void)addrContext; (void)optParam;
    if (!fiber || !entry) return -1;

    auto st = std::make_unique<SceFiberState>();
    st->guest_fiber = fiber;
    st->entry = entry;
    st->arg_on_init = argOnInitialize;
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

// =========================================================================
// libSceVideodec (Decodeur video materiel H.264 PS4)
// =========================================================================

static std::mutex g_videodec_mutex;
static std::unordered_map<void*, std::unique_ptr<VideodecInstance>> g_videodecs;

static int SYSV_ABI hle_sceVideodecQueryResourceInfo(const void* queryInfo, void* resourceInfo) {
    const auto* qi = static_cast<const SceVideodecQueryResourceInfo*>(queryInfo);
    auto* ri = static_cast<SceVideodecResourceInfo*>(resourceInfo);
    if (ri) {
        uint32_t w = (qi && qi->maxFrameWidth >= 64 && qi->maxFrameWidth <= 4096) ? qi->maxFrameWidth : 1920U;
        uint32_t h = (qi && qi->maxFrameHeight >= 64 && qi->maxFrameHeight <= 4096) ? qi->maxFrameHeight : 1080U;
        uint64_t fb_sz = static_cast<uint64_t>(w) * h * 2ULL;
        ri->cpuMemorySize        = 8ULL * 1024ULL * 1024ULL;
        ri->cpuMemoryAlignment   = 256ULL;
        ri->gpuMemorySize        = 16ULL * 1024ULL * 1024ULL;
        ri->gpuMemoryAlignment   = 256ULL;
        ri->frameBufferSize      = std::max<uint64_t>(fb_sz, 4ULL * 1024ULL * 1024ULL);
        ri->frameBufferAlignment = 256ULL;
    }
    return 0;
}

static int SYSV_ABI hle_sceVideodecCreateDecoder(const void* configInfo, const void* resource, void* decoder) {
    (void)resource;
    if (!decoder) return -1;
    const auto* cfg = static_cast<const SceVideodecConfigInfo*>(configInfo);
    std::unique_ptr<VideodecInstance> inst(VideodecInstance::create(cfg));
    {
        std::lock_guard<std::mutex> lock(g_videodec_mutex);
        g_videodecs[decoder] = std::move(inst);
    }
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceVideodecDeleteDecoder(void* decoder) {
    {
        std::lock_guard<std::mutex> lock(g_videodec_mutex);
        g_videodecs.erase(decoder);
    }
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceVideodecDecode(void* decoder, const void* inputData, void* frameBuffer, void* pictureInfo) {
    VideodecInstance* inst = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_videodec_mutex);
        auto it = g_videodecs.find(decoder);
        if (it != g_videodecs.end()) inst = it->second.get();
    }
    if (!inst) return -1;
    int32_t res = inst->decode(static_cast<const SceVideodecInputData*>(inputData),
                               static_cast<SceVideodecFrameBuffer*>(frameBuffer),
                               static_cast<SceVideodecPictureInfo*>(pictureInfo));
    restore_current_tcb_fs();
    return res;
}

static int SYSV_ABI hle_sceVideodecFlush(void* decoder) {
    VideodecInstance* inst = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_videodec_mutex);
        auto it = g_videodecs.find(decoder);
        if (it != g_videodecs.end()) inst = it->second.get();
    }
    int32_t res = inst ? inst->flush() : 0;
    restore_current_tcb_fs();
    return res;
}

static int SYSV_ABI hle_sceVideodecReset(void* decoder) {
    VideodecInstance* inst = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_videodec_mutex);
        auto it = g_videodecs.find(decoder);
        if (it != g_videodecs.end()) inst = it->second.get();
    }
    int32_t res = inst ? inst->reset() : 0;
    restore_current_tcb_fs();
    return res;
}
static int SYSV_ABI hle_socket_stub_error() {
    return -1;
}

static int SYSV_ABI hle_sceKernelGetModuleInfoForUnwind(uintptr_t addr, int flags, void* info) {
    (void)addr; (void)flags;
    if (info) std::memset(info, 0, 0x130);
    return static_cast<int>(0x80020002); // ENOENT (pas de table unwind externe)
}
static int SYSV_ABI hle_sceFontMemoryInit(void* mem, void* alloc, void* free_fn, void* realloc_fn, void* calloc_fn, void* user, void** outMem) {
    (void)alloc; (void)free_fn; (void)realloc_fn; (void)calloc_fn; (void)user;
    if (mem) std::memset(mem, 0, 64);
    if (outMem) *outMem = mem ? mem : reinterpret_cast<void*>(0x61000001ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontCreateLibraryWithEdition(void* params, uint64_t a2, uint64_t a3, void** outLib) {
    (void)params; (void)a2; (void)a3;
    if (outLib) *outLib = reinterpret_cast<void*>(0x61000002ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontOpenFontMemory(void* lib, void* addr, size_t size, void* param, void** outFont) {
    (void)lib; (void)addr; (void)size; (void)param;
    if (outFont) *outFont = reinterpret_cast<void*>(0x61000003ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontCreateRendererWithEdition(void* params, uint64_t a2, uint64_t a3, void** outRend) {
    (void)params; (void)a2; (void)a3;
    if (outRend) *outRend = reinterpret_cast<void*>(0x61000004ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontOpenFontInstance(void* font, void* param, void** outInst) {
    (void)font; (void)param;
    if (outInst) *outInst = reinterpret_cast<void*>(0x61000005ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontGetHorizontalLayout(void* font, float* layout) {
    (void)font;
    if (layout) {
        layout[0] = 18.0f; // baseLineY
        layout[1] = 24.0f; // lineHeight
        layout[2] = 0.0f;
    }
    return 0;
}

static int SYSV_ABI hle_sceFontRenderSurfaceInit(void* surf, void* buf, int32_t widthByte, int32_t pixelSize, int32_t w, int32_t h) {
    (void)pixelSize; (void)w;
    if (surf) std::memset(surf, 0, 128);
    if (buf && widthByte > 0 && h > 0 && static_cast<size_t>(widthByte) * h <= 4 * 1024 * 1024) {
        std::memset(buf, 0, static_cast<size_t>(widthByte) * h);
    }
    return 0;
}

static int SYSV_ABI hle_sceFontRenderCharGlyphImage(void* font, uint32_t code, void* surf, void* res, void* metrics) {
    (void)font; (void)code; (void)surf;
    if (res) std::memset(res, 0, 64);
    if (metrics) std::memset(metrics, 0, 64);
    return 0;
}

static int64_t SYSV_ABI hle_sceKernelGetSanitizerReplaceExternal(uint64_t* info) {
    static uint64_t s_dummy_slot0 = 0;
    static uint64_t s_dummy_slot1 = 0;
    if (info && info[0] >= 0x20) {
        uint32_t* flags = reinterpret_cast<uint32_t*>(&info[1]);
        flags[1] = 0; // Sanitizer désactivé
        info[2] = reinterpret_cast<uint64_t>(&s_dummy_slot0);
        info[3] = reinterpret_cast<uint64_t>(&s_dummy_slot1);
    }
    return 0;
}

void SyscallManager::register_sce_libraries() {
    #define REG_HLE(fn_name, impl) register_symbol(fn_name, 0, reinterpret_cast<uintptr_t>(&impl))

    // --- libSceSysmodule ---
    REG_HLE("sceSysmoduleLoadModule", hle_sceSysmoduleLoadModule);
    REG_HLE("sceSysmoduleLoadModuleInternal", hle_sceSysmoduleLoadModule);
    REG_HLE("sceSysmoduleLoadModuleInternalWithArg", hle_sceSysmoduleLoadModuleInternalWithArg);
    REG_HLE("sceSysmoduleUnloadModule", hle_sceSysmoduleUnloadModule);
    REG_HLE("sceSysmoduleIsLoaded", hle_sceSysmoduleIsLoaded);


    

    // --- libSceSystemService ---
    REG_HLE("sceSystemServiceHideSplashScreen", hle_sceSystemServiceHideSplashScreen);
    REG_HLE("sceSystemServiceGetStatus", hle_sceSystemServiceGetStatus);
    REG_HLE("sceSystemServiceReceiveEvent", hle_sceSystemServiceReceiveEvent);
    REG_HLE("sceSystemServiceGetDisplaySafeAreaInfo", hle_sceSystemServiceGetDisplaySafeAreaInfo);
    REG_HLE("sceSystemServiceParamGetInt", hle_sceSystemServiceParamGetInt);
    REG_HLE("sceSystemServiceLoadExec", hle_sceCommonStubZero);
    REG_HLE("sceSystemServiceReportAbnormalTermination", hle_sceCommonStubZero);
    REG_HLE("sceSystemServiceDisablePersonalEyeToEyeDistanceSetting", hle_sceCommonStubZero);

    // --- libSceUserService ---
    REG_HLE("sceUserServiceInitialize", hle_sceUserServiceInitialize);
    REG_HLE("sceUserServiceTerminate", hle_sceUserServiceTerminate);
    REG_HLE("sceUserServiceGetInitialUser", hle_sceUserServiceGetInitialUser);
    REG_HLE("sceUserServiceGetLoginUserIdList", hle_sceUserServiceGetLoginUserIdList);
    REG_HLE("sceUserServiceGetUserName", hle_sceUserServiceGetUserName);
    REG_HLE("sceUserServiceGetUserColor", hle_sceUserServiceGetUserColor);
    REG_HLE("sceUserServiceGetEvent", hle_sceUserServiceGetEvent);
    REG_HLE("sceUserServiceGetForegroundUser", hle_sceUserServiceGetForegroundUser);

    // --- libSceRtc ---
    REG_HLE("sceRtcGetCurrentTick", hle_sceRtcGetCurrentTick);
    REG_HLE("sceRtcGetCurrentClock", hle_sceRtcGetCurrentClock);
    REG_HLE("sceRtcGetCurrentClockLocalTime", hle_sceRtcGetCurrentClockLocalTime);

    // --- libSceSaveData / libSceAppContent / libSceCommonDialog / libSceDiscMap ---
    REG_HLE("sceSaveDataInitialize3", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataTerminate", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataSetupSaveDataMemory2", hle_sceSaveDataSetupSaveDataMemory2);
    REG_HLE("sceSaveDataGetSaveDataMemory2", hle_sceSaveDataGetSaveDataMemory2);
    REG_HLE("sceSaveDataSetSaveDataMemory2", hle_sceSaveDataSetSaveDataMemory2);
    REG_HLE("sceSaveDataSyncSaveDataMemory", hle_sceCommonStubZero);

    REG_HLE("sceAppContentGetAddcontInfoList", hle_sceAppContentGetAddcontInfoList);
    REG_HLE("sceAppContentAppParamGetInt", hle_sceAppContentAppParamGetInt);
    REG_HLE("sceAppContentTemporaryDataMount2", hle_sceAppContentTemporaryDataMount2);
    REG_HLE("sceAppContentTemporaryDataUnmount", hle_sceCommonStubZero);
    REG_HLE("sceAppContentTemporaryDataGetAvailableSpaceKb", hle_sceAppContentTemporaryDataGetAvailableSpaceKb);
    REG_HLE("sceAppContentAddcontMount", hle_sceCommonStubZero);
    REG_HLE("sceAppContentAddcontUnmount", hle_sceCommonStubZero);

    REG_HLE("sceCommonDialogInitialize", hle_sceCommonStubZero);
    REG_HLE("sceDiscMapIsRequestOnHDD", hle_sceDiscMapIsRequestOnHDD);
    REG_HLE("sceDiscMapGetPackageSize", hle_sceCommonStubZero);

    // --- libSceVideoOut ---
    REG_HLE("sceVideoOutOpen", hle_sceVideoOutOpen);
    REG_HLE("sceVideoOutClose", hle_sceVideoOutClose);
    REG_HLE("sceVideoOutRegisterBuffers", hle_sceVideoOutRegisterBuffers);
    REG_HLE("sceVideoOutUnregisterBuffers", hle_sceVideoOutUnregisterBuffers);
    REG_HLE("sceVideoOutSubmitFlip", hle_sceVideoOutSubmitFlip);
    REG_HLE("sceVideoOutGetFlipStatus", hle_sceVideoOutGetFlipStatus);
    REG_HLE("sceVideoOutGetVblankStatus", hle_sceVideoOutGetVblankStatus);
    REG_HLE("sceVideoOutGetResolutionStatus", hle_sceVideoOutGetResolutionStatus);
    REG_HLE("sceVideoOutAddFlipEvent", hle_sceVideoOutAddFlipEvent);
    REG_HLE("sceVideoOutDeleteFlipEvent", hle_sceVideoOutDeleteFlipEvent);
    REG_HLE("sceVideoOutAddVblankEvent", hle_sceVideoOutAddVblankEvent);
    REG_HLE("sceVideoOutDeleteVblankEvent", hle_sceVideoOutDeleteVblankEvent);
    REG_HLE("sceVideoOutIsFlipPending", hle_sceVideoOutIsFlipPending);
    REG_HLE("sceVideoOutSetBufferAttribute", hle_sceVideoOutSetBufferAttribute);
    REG_HLE("sceVideoOutSetFlipRate", hle_sceVideoOutSetFlipRate);
    REG_HLE("sceVideoOutGetDeviceCapabilityInfo_", hle_sceVideoOutGetDeviceCapabilityInfo_);
    REG_HLE("sceVideoOutAdjustColor_", hle_sceVideoOutZero);
    REG_HLE("sceVideoOutColorSettingsSetGamma_", hle_sceVideoOutZero);
    REG_HLE("sceVideoOutConfigureOutputMode_", hle_sceVideoOutZero);
    REG_HLE("sceVideoOutModeSetAny_", hle_sceVideoOutZero);
// --- Unwind / Backtrace (libc.prx) ---
    REG_HLE("sceKernelGetModuleInfoForUnwind", hle_sceKernelGetModuleInfoForUnwind);
    REG_HLE("sceKernelPrintBacktraceWithModuleInfo", hle_sceCommonStubZero);


    // --- SystemService PSVR ---
    REG_HLE("sceSystemServiceEnablePersonalEyeToEyeDistanceSetting", hle_sceCommonStubZero);

    // --- Sockets (evite que le jeu ne ferme fd=0 par erreur) ---
    REG_HLE("socket", hle_socket_stub_error);
    REG_HLE("sceNetSocket", hle_socket_stub_error);
    REG_HLE("sceNetEpollCreate", hle_socket_stub_error);
    // --- libSceGnmDriver ---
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
    REG_HLE("sceGnmMapComputeQueueWithPriority", hle_sceGnmMapComputeQueue);
    REG_HLE("sceGnmCreateWorkloadStream", hle_sceGnmCreateWorkloadStream);
    REG_HLE("sceGnmBeginWorkload", hle_sceGnmBeginWorkload);
    REG_HLE("sceGnmEndWorkload", hle_sceGnmEndWorkload);

    const char* gnm_zero_stubs[] = {
        "sceGnmComputeWaitOnAddress", "sceGnmComputeWaitSemaphore", "sceGnmDebugHardwareStatus",
        "sceGnmDestroyWorkloadStream", "sceGnmDingDong", "sceGnmDingDongForWorkload",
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
        "sceGnmSetWaveLimitMultipliers", "sceGnmSetupMipStatsReport", "sceGnmUnmapComputeQueue",
        "sceGnmUnregisterAllResourcesForOwner", "sceGnmUnregisterOwnerAndResources",
        "sceGnmUnregisterResource", "sceGnmUpdateGsShader", "sceGnmUpdateHsShader"
    };
    for (const char* gfn : gnm_zero_stubs) {
        REG_HLE(gfn, hle_sceGnmZero);
    }

// --- libScePad ---
    REG_HLE("scePadInit", hle_scePadInit);
    REG_HLE("scePadOpen", hle_scePadOpen);
    REG_HLE("scePadOpenExt", hle_scePadOpenExt);
    REG_HLE("scePadGetHandle", hle_scePadGetHandle);
    REG_HLE("scePadReadState", hle_scePadReadState);
    REG_HLE("scePadRead", hle_scePadRead);
    REG_HLE("scePadClose", hle_scePadClose);
    REG_HLE("scePadGetControllerInformation", hle_scePadGetControllerInformation);
    REG_HLE("scePadGetExtControllerInformation", hle_scePadGetExtControllerInformation);
    REG_HLE("scePadDeviceClassGetExtendedInformation", hle_sceCommonStubZero);
    REG_HLE("scePadDeviceClassParseData", hle_sceCommonStubZero);
    REG_HLE("scePadResetOrientation", hle_sceCommonStubZero);
    REG_HLE("scePadResetLightBar", hle_sceCommonStubZero);
    REG_HLE("scePadSetAngularVelocityDeadbandState", hle_sceCommonStubZero);
    REG_HLE("scePadSetLightBar", hle_sceCommonStubZero);
    REG_HLE("scePadSetMotionSensorState", hle_sceCommonStubZero);
    REG_HLE("scePadSetTiltCorrectionState", hle_sceCommonStubZero);
    REG_HLE("scePadSetVibration", hle_sceCommonStubZero);
    REG_HLE("scePadSetProcessFocus", hle_sceCommonStubZero);
    REG_HLE("scePadSetProcessPrivilege", hle_sceCommonStubZero);
    REG_HLE("scePadEnableAutoDetect", hle_sceCommonStubZero);
    REG_HLE("scePadDisableAutoDetect", hle_sceCommonStubZero);
    REG_HLE("scePadIsSupportedAudioFunction", hle_sceCommonStubZero);

    // --- libkernel (Extensions SDK / Horloge / Memoire) ---
    REG_HLE("sceKernelGetCompiledSdkVersion", hle_sceKernelGetCompiledSdkVersion);
    REG_HLE("sceKernelGetSystemSwVersion", hle_sceKernelGetSystemSwVersion);
    REG_HLE("sceKernelGetProsperoSystemSwVersion", hle_sceKernelGetSystemSwVersion);
    REG_HLE("sceKernelAvailableFlexibleMemorySize", hle_sceKernelAvailableFlexibleMemorySize);
    REG_HLE("sceKernelConfiguredFlexibleMemorySize", hle_sceKernelConfiguredFlexibleMemorySize);
    REG_HLE("sceKernelGetProcessTimeCounter", hle_sceKernelGetProcessTimeCounter);
    REG_HLE("sceKernelGetProcessTimeCounterFrequency", hle_sceKernelGetProcessTimeCounterFrequency);
    REG_HLE("sceKernelGetCpuFrequency", hle_sceKernelGetCpuFrequency);
    REG_HLE("sceKernelUuidCreate", hle_sceKernelUuidCreate);
    REG_HLE("sceKernelCheckReachability", hle_sceCommonStubZero);
    REG_HLE("sceKernelSetProcessProperty", hle_sceCommonStubZero);
    REG_HLE("sceKernelGetSanitizerNewReplaceExternal", hle_sceKernelGetSanitizerReplaceExternal);
    REG_HLE("sceKernelGetSanitizerMallocReplaceExternal", hle_sceKernelGetSanitizerReplaceExternal);

    // --- libSceSystemService / AppContent / SaveData / NpTrophy ---
    REG_HLE("sceSystemServiceGetStatus", hle_sceSystemServiceGetStatus);
    REG_HLE("sceSystemServiceGetRenderingMode", hle_sceSystemServiceGetRenderingMode);
    REG_HLE("sceSystemServiceReportAbnormalTermination", hle_sceCommonStubZero);
    REG_HLE("sceAppContentInitialize", hle_sceAppContentInitialize);
    REG_HLE("sceSaveDataInitialize3", hle_sceSaveDataInitialize3);
    REG_HLE("sceSaveDataInitialize", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataMount", hle_sceSaveDataMount);
    REG_HLE("sceSaveDataMount2", hle_sceSaveDataMount);
    REG_HLE("sceSaveDataUmount", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataSetParam", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataGetMountInfo", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataDialogUpdateStatus", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataDialogProgressBarSetValue", hle_sceCommonStubZero);
    REG_HLE("sceImeKeyboardOpen", hle_sceCommonStubZero);
    REG_HLE("sceNpTrophyCreateContext", hle_sceNpTrophyCreateContext);
    REG_HLE("sceNpTrophyDestroyContext", hle_sceCommonStubZero);

    // --- libSceFont ---
    REG_HLE("sceFontMemoryInit", hle_sceFontMemoryInit);
    REG_HLE("sceFontMemoryTerm", hle_sceCommonStubZero);
    REG_HLE("sceFontCreateLibraryWithEdition", hle_sceFontCreateLibraryWithEdition);
    REG_HLE("sceFontCreateLibrary", hle_sceFontCreateLibraryWithEdition);
    REG_HLE("sceFontDestroyLibrary", hle_sceCommonStubZero);
    REG_HLE("sceFontSupportSystemFonts", hle_sceCommonStubZero);
    REG_HLE("sceFontSupportExternalFonts", hle_sceCommonStubZero);
    REG_HLE("sceFontAttachDeviceCacheBuffer", hle_sceCommonStubZero);
    REG_HLE("sceFontOpenFontMemory", hle_sceFontOpenFontMemory);
    REG_HLE("sceFontCreateRendererWithEdition", hle_sceFontCreateRendererWithEdition);
    REG_HLE("sceFontOpenFontInstance", hle_sceFontOpenFontInstance);
    REG_HLE("sceFontCloseFont", hle_sceCommonStubZero);
    REG_HLE("sceFontBindRenderer", hle_sceCommonStubZero);
    REG_HLE("sceFontUnbindRenderer", hle_sceCommonStubZero);
    REG_HLE("sceFontSetResolutionDpi", hle_sceCommonStubZero);
    REG_HLE("sceFontSetScalePixel", hle_sceCommonStubZero);
    REG_HLE("sceFontSetScalePoint", hle_sceCommonStubZero);
    REG_HLE("sceFontSetEffectWeight", hle_sceCommonStubZero);
    REG_HLE("sceFontSetEffectSlant", hle_sceCommonStubZero);
    REG_HLE("sceFontGetHorizontalLayout", hle_sceFontGetHorizontalLayout);
    REG_HLE("sceFontSetupRenderScalePixel", hle_sceCommonStubZero);
    REG_HLE("sceFontSetupRenderEffectWeight", hle_sceCommonStubZero);
    REG_HLE("sceFontSetupRenderEffectSlant", hle_sceCommonStubZero);
    REG_HLE("sceFontRenderSurfaceInit", hle_sceFontRenderSurfaceInit);
    REG_HLE("sceFontRenderSurfaceSetScissor", hle_sceCommonStubZero);
    REG_HLE("sceFontRenderCharGlyphImage", hle_sceFontRenderCharGlyphImage);
    REG_HLE("sceNpTrophyCreateHandle", hle_sceNpTrophyCreateHandle);
    REG_HLE("sceNpTrophyDestroyHandle", hle_sceCommonStubZero);
    REG_HLE("sceNpTrophyRegisterContext", hle_sceCommonStubZero);
    REG_HLE("sceNpTrophyUnlockTrophy", hle_sceCommonStubZero);
    REG_HLE("sceNpTrophyGetTrophyUnlockState", hle_sceNpTrophyGetTrophyUnlockState);
    REG_HLE("sceMsgDialogInitialize", hle_sceMsgDialogInitialize);
    REG_HLE("sceMsgDialogOpen", hle_sceMsgDialogOpen);
    REG_HLE("sceMsgDialogUpdateStatus", hle_sceMsgDialogUpdateStatus);
    REG_HLE("sceMsgDialogGetStatus", hle_sceMsgDialogUpdateStatus);
    REG_HLE("sceMsgDialogGetResult", hle_sceMsgDialogGetResult);
    REG_HLE("sceMsgDialogClose", hle_sceMsgDialogClose);
    REG_HLE("sceMsgDialogTerminate", hle_sceMsgDialogTerminate);
    REG_HLE("sceNpManagerIntInitialize", hle_sceCommonStubZero);
    REG_HLE("sceNpCheckCallback", hle_sceCommonStubZero);

    // --- libSceAudioOut / Audio3d / AudioIn / Ajm / AvPlayer ---
    REG_HLE("sceAudioOutInit", hle_sceAudioOutInit);
    REG_HLE("sceAudioOutOpen", hle_sceAudioOutOpen);
    REG_HLE("sceAudioOutOutput", hle_sceAudioOutOutput);
    REG_HLE("sceAudioOutOutputs", hle_sceAudioOutOutputs);
    REG_HLE("sceAudioOutClose", hle_sceAudioOutClose);
    REG_HLE("sceAudioOutGetPortState", hle_sceAudioOutGetPortState);
    REG_HLE("sceAudioOutSetVolume", hle_sceAudioOutSetVolume);
    REG_HLE("sceAudioOutGetSystemState", hle_sceAudioOutGetSystemState);
    REG_HLE("sceAudioOutGetLastOutputTime", hle_sceAudioOutGetLastOutputTime);
    REG_HLE("sceAudio3dInitialize", hle_sceCommonStubZero);
    REG_HLE("sceAudio3dTerminate", hle_sceCommonStubZero);
    REG_HLE("sceAudio3dPortOpen", hle_sceCommonStubZero);
    REG_HLE("sceAudio3dPortClose", hle_sceCommonStubZero);
    REG_HLE("sceAudio3dObjectReserve", hle_sceCommonStubZero);
    REG_HLE("sceAudio3dObjectSetAttributes", hle_sceCommonStubZero);
    REG_HLE("sceAudioInOpen", hle_sceCommonStubMinusOne);
    REG_HLE("sceAudioInClose", hle_sceCommonStubZero);
    REG_HLE("sceAudioInInput", hle_sceCommonStubZero);
    REG_HLE("sceAjmInitialize", hle_sceCommonStubZero);
    REG_HLE("sceAjmFinalize", hle_sceCommonStubZero);
    REG_HLE("sceAjmModuleRegister", hle_sceCommonStubZero);
    REG_HLE("sceAjmModuleUnregister", hle_sceCommonStubZero);
    REG_HLE("sceAjmInstanceCreate", hle_sceCommonStubZero);
    REG_HLE("sceAjmInstanceDestroy", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchStartBuffer", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchJobRunBufferRa", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchWait", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchCancel", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchJobControlBufferRa", hle_sceCommonStubZero);
    REG_HLE("sceVideodecQueryResourceInfo", hle_sceVideodecQueryResourceInfo);
    REG_HLE("sceVideodecCreateDecoder", hle_sceVideodecCreateDecoder);
    REG_HLE("sceVideodecDeleteDecoder", hle_sceVideodecDeleteDecoder);
    REG_HLE("sceVideodecDecode", hle_sceVideodecDecode);
    REG_HLE("sceVideodecFlush", hle_sceVideodecFlush);
    REG_HLE("sceVideodecReset", hle_sceVideodecReset);
    REG_HLE("sceAvPlayerInit", hle_sceCommonStubZero);
    REG_HLE("sceAvPlayerClose", hle_sceCommonStubZero);
    REG_HLE("sceAvPlayerIsActive", hle_sceCommonStubZero);

    // --- VR / HMD / Camera / Move (retourner non-connecte pour mode TV 2D) ---
    REG_HLE("sceHmdInitialize", hle_sceCommonStubZero);
    REG_HLE("sceHmdInitialize315", hle_sceCommonStubZero);
    REG_HLE("sceHmdTerminate", hle_sceCommonStubZero);
    REG_HLE("sceHmdOpen", hle_sceHmdErrorNotConnected);
    REG_HLE("sceHmdClose", hle_sceCommonStubZero);
    REG_HLE("sceHmdGetDeviceInformation", hle_sceHmdErrorNotConnected);
    REG_HLE("sceHmdGetDeviceInformationByHandle", hle_sceHmdErrorNotConnected);
    REG_HLE("sceHmdSetupDialogInitialize", hle_sceCommonStubZero);
    REG_HLE("sceHmdSetupDialogTerminate", hle_sceCommonStubZero);
    REG_HLE("sceCameraIsAttached", hle_sceCameraIsAttached);
    REG_HLE("sceCameraOpen", hle_sceCommonStubMinusOne);
    REG_HLE("sceMoveInit", hle_sceCommonStubZero);
    REG_HLE("sceMoveOpen", hle_sceCommonStubMinusOne);
    REG_HLE("sceVrTrackerQueryMemory", hle_sceCommonStubZero);

    // --- Reseau / HTTP / SSL / NP / Mouse / IME / Dialogs ---
    REG_HLE("sceNetInit", hle_sceCommonStubZero);
    REG_HLE("sceNetTerm", hle_sceCommonStubZero);
    REG_HLE("sceNetPoolCreate", hle_sceNetPoolCreate);
    REG_HLE("sceNetPoolDestroy", hle_sceCommonStubZero);
    REG_HLE("sceNetResolverCreate", hle_sceNetResolverCreate);
    REG_HLE("sceNetResolverDestroy", hle_sceCommonStubZero);
    REG_HLE("sceNetErrnoLoc", hle_sceNetErrnoLoc);
    REG_HLE("sceNetHtonl", hle_sceNetHtonl);
    REG_HLE("sceNetHtons", hle_sceNetHtons);
    REG_HLE("sceNetNtohs", hle_sceNetHtons);
    REG_HLE("sceNetCtlInit", hle_sceCommonStubZero);
    REG_HLE("sceNetCtlGetState", hle_sceNetCtlGetState);
    REG_HLE("sceNetNtohl", hle_sceNetNtohl);
    REG_HLE("sceNetCtlGetInfo", hle_sceCommonStubMinusOne);
    REG_HLE("sceHttpInit", hle_sceCommonStubZero);
    REG_HLE("sceHttpTerm", hle_sceCommonStubZero);
    REG_HLE("sceSslInit", hle_sceCommonStubZero);
    REG_HLE("sceSslTerm", hle_sceCommonStubZero);
    REG_HLE("sceNpWebApiInitialize", hle_sceCommonStubZero);
    REG_HLE("sceMouseInit", hle_sceCommonStubZero);
    REG_HLE("sceMouseOpen", hle_sceCommonStubMinusOne);
    REG_HLE("sceMouseClose", hle_sceCommonStubZero);
    REG_HLE("sceMouseRead", hle_sceCommonStubZero);
    REG_HLE("sceImeUpdate", hle_sceCommonStubZero);
    REG_HLE("sceRemoteplayInitialize", hle_sceCommonStubZero);
    REG_HLE("sceSocialScreenInitialize", hle_sceCommonStubZero);
    REG_HLE("sceSocialScreenTerminate", hle_sceCommonStubZero);
    REG_HLE("sceWebBrowserDialogInitialize", hle_sceCommonStubZero);
    REG_HLE("sceWebBrowserDialogTerminate", hle_sceCommonStubZero);

    // --- libSceFiber ---
    REG_HLE("sceFiberOptParamInitialize", hle_sceFiberOptParamInitialize);
    REG_HLE("_sceFiberInitializeImpl", hle_sceFiberInitialize);
    REG_HLE("sceFiberInitialize", hle_sceFiberInitialize);
    REG_HLE("sceFiberRun", hle_sceFiberRun);
    REG_HLE("sceFiberSwitch", hle_sceFiberSwitch);
    REG_HLE("sceFiberReturnToThread", hle_sceFiberReturnToThread);
    REG_HLE("sceFiberGetSelf", hle_sceFiberGetSelf);
    REG_HLE("sceFiberFinalize", hle_sceFiberFinalize);
    REG_HLE("sceFiberGetInfo", hle_sceCommonStubZero);
    REG_HLE("sceFiberRename", hle_sceCommonStubZero);
    REG_HLE("sceFiberStartContextSizeCheck", hle_sceCommonStubZero);
    REG_HLE("sceFiberStopContextSizeCheck", hle_sceCommonStubZero);

    #undef REG_HLE
}

} // namespace Kernel
