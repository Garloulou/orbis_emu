// =========================================================================
// libSceAudioOut (waveOut) + stubs Audio3d / AudioIn / Ajm / AvPlayer
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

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

static int SYSV_ABI hle_sceAjmInstanceCreate(uint32_t ctx, uint32_t codec, uint64_t flags, uint32_t* pInst) {
    (void)ctx; (void)codec; (void)flags;
    static std::atomic<uint32_t> s_ajm_inst{1};
    if (pInst) *pInst = s_ajm_inst.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_audio(SyscallManager& mgr) {
    REG_HLE("sceAudioOutInit", hle_sceAudioOutInit);
    REG_HLE("sceAudioOutOpen", hle_sceAudioOutOpen);
    REG_HLE("sceAudioOutOpenEx", hle_sceAudioOutOpen);
    REG_HLE("sceAudioOutOutput", hle_sceAudioOutOutput);
    REG_HLE("sceAudioOutOutputs", hle_sceAudioOutOutputs);
    REG_HLE("sceAudioOutClose", hle_sceAudioOutClose);
    REG_HLE("sceAudioOutGetPortState", hle_sceAudioOutGetPortState);
    REG_HLE("sceAudioOutSetVolume", hle_sceAudioOutSetVolume);
    REG_HLE("sceAudioOutSetMixLevel", hle_sceCommonStubZero);
    REG_HLE("sceAudioOutSetMasterVolume", hle_sceCommonStubZero);
    REG_HLE("sceAudioOutChangeAppModuleState", hle_sceCommonStubZero);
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
    REG_HLE("sceAjmInstanceCreate", hle_sceAjmInstanceCreate);
    REG_HLE("sceAjmInstanceDestroy", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchStartBuffer", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchJobRunBufferRa", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchWait", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchCancel", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchJobControlBufferRa", hle_sceCommonStubZero);
    REG_HLE("sceAvPlayerInit", hle_sceCommonStubZero);
    REG_HLE("sceAvPlayerClose", hle_sceCommonStubZero);
    REG_HLE("sceAvPlayerIsActive", hle_sceCommonStubZero);
}

} // namespace Kernel
