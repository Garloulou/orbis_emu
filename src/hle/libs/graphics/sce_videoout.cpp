// =========================================================================
// libSceVideoOut : sortie video, flips et evenements vblank
// =========================================================================

#include "hle/hle_internal.h"

namespace Kernel {

// =========================================================================
// VideoOut & Display Sync
// =========================================================================

std::atomic<uint64_t> g_last_flip_arg{0};
static std::mutex g_video_eq_mutex;
struct VideoEqEntry {
    int32_t eq = 0;
    void*   udata = nullptr;
};
static std::vector<VideoEqEntry> g_flip_eqs;

static std::vector<VideoEqEntry> g_vblank_eqs;

// Horodatage du dernier flip (base sceKernelReadTsc / GetProcessTime) et nombre de flips
static std::atomic<uint64_t> g_flip_count{0};
static std::atomic<uint64_t> g_last_flip_tsc{0};
static std::atomic<uint64_t> g_last_flip_ptime{0};

void notify_flip_events(int64_t flipArg) {
    g_last_flip_tsc.store(emu_tsc_now());
    g_last_flip_ptime.store(emu_process_time_us());
    g_flip_count.fetch_add(1);
    std::vector<VideoEqEntry> entries;
    {
        std::lock_guard<std::mutex> lock(g_video_eq_mutex);
        entries = g_flip_eqs;
    }
    for (const auto& e : entries) {
        SyscallManager::trigger_equeue_event(e.eq, 0, -0x0D /* SCE_KERNEL_EVFILT_VIDEO_OUT (FLIP) */, flipArg, e.udata);
    }
    // Approximation : chaque flip correspond a un vblank (evite les blocages des jeux
    // qui attendent un evenement VBLANK sur leur equeue).
    std::vector<VideoEqEntry> vb;
    {
        std::lock_guard<std::mutex> lock(g_video_eq_mutex);
        vb = g_vblank_eqs;
    }
    for (const auto& e : vb) {
        SyscallManager::trigger_equeue_event(e.eq, 1, -0x0D /* SCE_KERNEL_EVFILT_VIDEO_OUT (VBLANK) */, 0, e.udata);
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
    (void)startIdx; (void)param;
    if (handle != 0x200) {
        HLE_ERR("VideoOut", "sceVideoOutRegisterBuffers handle invalide 0x" << std::hex << handle << std::dec);
        return static_cast<int>(0x80290001);
    }
    if (!addresses || numBuffers <= 0 || numBuffers > 16) {
        HLE_ERR("VideoOut", "sceVideoOutRegisterBuffers args invalides numBuffers=" << numBuffers);
        return static_cast<int>(0x80290002);
    }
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
    TRACE_TICK("VideoOutSubmitFlip");
    (void)handle; (void)flipMode;
    g_last_flip_arg = static_cast<uint64_t>(flipArg);
    DisplayManager::instance().submit_flip(bufferIndex);
    notify_flip_events(flipArg);
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceVideoOutGetFlipStatus(int32_t handle, SceVideoOutFlipStatus* status) {
    TRACE_TICK("GetFlipStatus");
    (void)handle;
    if (!status) return static_cast<int>(0x80290002);
    // Avant : tsc = horloge systeme (ns depuis le boot du PC) alors que sceKernelReadTsc part du
    // lancement de l'emulateur -> pour le jeu, le dernier flip etait "dans le futur" ; et
    // processTime etait une constante. Les moteurs qui cadencent leur rendu sur l'heure du
    // dernier flip (P.T. / Fox Engine) attendaient alors plusieurs secondes par image.
    const uint64_t tsc = g_last_flip_tsc.load();
    status->count          = g_flip_count.load();
    status->processTime    = g_last_flip_ptime.load();
    status->tsc            = tsc;
    status->flipArg        = static_cast<int64_t>(g_last_flip_arg);
    status->submitTsc      = tsc > 1000000ULL ? tsc - 1000000ULL : 0; // soumis ~1 ms avant
    status->gcQueueNum     = 0;
    status->flipPendingNum = 0;
    status->currentBuffer  = 0;
    restore_current_tcb_fs();
    return 0;
}

static int SYSV_ABI hle_sceVideoOutGetVblankStatus(int32_t handle, void* status) {
    (void)handle;
    if (!status) return static_cast<int>(0x80290002);
    const auto elapsed_ns = static_cast<long long>(emu_tsc_now()); // meme base que sceKernelReadTsc
    uint64_t vb_count = static_cast<uint64_t>(elapsed_ns / 16666667LL) + 1ULL;
    uint64_t* qw = reinterpret_cast<uint64_t*>(status);
    qw[0] = vb_count;                                      // count (60 Hz)
    qw[1] = static_cast<uint64_t>(elapsed_ns / 1000LL);    // processTime (us)
    qw[2] = static_cast<uint64_t>(elapsed_ns);             // tsc
    qw[3] = 0;                                             // flags + pad
    return 0;
}

static int SYSV_ABI hle_sceVideoOutGetResolutionStatus(int32_t handle, SceVideoOutResolutionStatus* st) {
    (void)handle;
    if (!st) return static_cast<int>(0x80290002);
    st->fullWidth  = 1920;
    st->fullHeight = 1080;
    st->paneWidth  = 1920;
    st->paneHeight = 1080;
    return 0;
}

static int SYSV_ABI hle_sceVideoOutAddFlipEvent(int32_t eq, int32_t handle, void* udata) {
    std::cout << "[HLE - sceVideoOutAddFlipEvent] eq=0x" << std::hex << eq << " handle=0x" << handle << " udata=" << udata << std::dec << "\n";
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
    std::cout << "[HLE - sceVideoOutAddVblankEvent] eq=0x" << std::hex << eq << " handle=0x" << handle << " udata=" << udata << std::dec << "\n";
    (void)handle;
    std::lock_guard<std::mutex> lock(g_video_eq_mutex);
    for (auto& e : g_vblank_eqs) {
        if (e.eq == eq) { e.udata = udata; return 0; }
    }
    g_vblank_eqs.push_back({eq, udata});
    static std::once_flag s_vb_once;
    std::call_once(s_vb_once, [] {
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::microseconds(16667));
                std::vector<VideoEqEntry> vb;
                {
                    std::lock_guard<std::mutex> lk(g_video_eq_mutex);
                    vb = g_vblank_eqs;
                }
                for (const auto& e : vb) {
                    SyscallManager::trigger_equeue_event(e.eq, 1, -0x0D /* VBLANK */, 0, e.udata);
                }
            }
        }).detach();
    });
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

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// Attend le prochain vblank (60 Hz) au lieu de renvoyer immediatement
static int SYSV_ABI hle_sceVideoOutWaitVblank(int32_t handle) {
    (void)handle;
    static const auto s_t0 = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const int64_t period_ns = 16666667LL;
    const int64_t el = std::chrono::duration_cast<std::chrono::nanoseconds>(now - s_t0).count();
    const int64_t wait = period_ns - (el % period_ns);
    interruptible_sleep_ns(std::chrono::nanoseconds(wait));
    restore_current_tcb_fs();
    return 0;
}
static int SYSV_ABI hle_sceVideoOutSetWindowModeMargins(int32_t handle, int32_t top, int32_t bottom) {
    (void)handle; (void)top; (void)bottom;
    return 0;
}

// sceVideoOutGetEventData(const SceKernelEvent*, int64_t* data) : champ data (+0x10) de l'evenement
static int SYSV_ABI hle_sceVideoOutGetEventData(const uint8_t* ev, int64_t* data) {
    if (!ev || !data) return static_cast<int>(0x80290002); // INVALID_ADDRESS
    std::memcpy(data, ev + 0x10, sizeof(int64_t));
    return 0;
}

static int SYSV_ABI hle_sceVideoOutGetEventId(const SceKernelEvent* ev) {
    if (!ev) return static_cast<int>(0x80290002); // INVALID_ADDRESS
    return static_cast<int>(ev->ident);
}

void register_sce_videoout(SyscallManager& mgr) {
    REG_HLE("sceVideoOutGetEventId", hle_sceVideoOutGetEventId);
    REG_HLE("sceVideoOutGetEventData", hle_sceVideoOutGetEventData);
    REG_HLE("sceVideoOutWaitVblank", hle_sceVideoOutWaitVblank);
    REG_HLE("sceVideoOutSetWindowModeMargins", hle_sceVideoOutSetWindowModeMargins);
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
}

} // namespace Kernel
