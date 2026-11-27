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
    bool std_order = false;    // *_8CH_STD : ordre FL FR FC LFE BL BR SL SR (sinon FL FR FC LFE SL SR BL BR)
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
    p.std_order = (fmt == 6 || fmt == 7);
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

    // Lecture d'un echantillon (float ou s16) normalise en [-1, 1]
    const float* srcf = static_cast<const float*>(ptr);
    const int16_t* srcs = static_cast<const int16_t*>(ptr);
    auto smp = [&](uint32_t i, uint32_t c) -> float {
        return p.is_float ? srcf[i * ch + c] : static_cast<float>(srcs[i * ch + c]) * (1.0f / 32768.0f);
    };
    for (uint32_t i = 0; i < n; ++i) {
        float l, r;
        if (ch == 8) {
            // Downmix 7.1 -> stereo (ITU) : avant, seuls FL/FR etaient gardes -> voix (centre)
            // et ambiances (surround) perdues
            const float fl = smp(i, 0), fr = smp(i, 1), fc = smp(i, 2);
            const float sl = smp(i, p.std_order ? 6 : 4), sr = smp(i, p.std_order ? 7 : 5);
            const float bl = smp(i, p.std_order ? 4 : 6), br = smp(i, p.std_order ? 5 : 7);
            constexpr float k = 0.7071f, norm = 1.0f / (1.0f + 0.7071f * 3.0f);
            l = (fl + k * fc + k * sl + k * bl) * norm * 1.6f;
            r = (fr + k * fc + k * sr + k * br) * norm * 1.6f;
        } else {
            l = smp(i, 0);
            r = (ch >= 2) ? smp(i, 1) : l;
        }
        dst[i * 2 + 0] = static_cast<int16_t>(std::clamp(l * gl, -1.0f, 1.0f) * 32767.0f);
        dst[i * 2 + 1] = static_cast<int16_t>(std::clamp(r * gr, -1.0f, 1.0f) * 32767.0f);
    }

    // ORBIS_LOG_AUDIO : niveau crete par port toutes les ~2 s (diagnostic : son reel ou silence)
    {
        static const bool s_log_audio = std::getenv("ORBIS_LOG_AUDIO") != nullptr;
        if (s_log_audio) {
            static thread_local int s_peak = 0; static thread_local uint32_t s_n = 0;
            for (uint32_t i = 0; i < n * 2; ++i) s_peak = std::max(s_peak, std::abs(static_cast<int>(dst[i])));
            if (++s_n % 200 == 0) { std::cout << "[AUDIO] port " << slot << " crete=" << s_peak << "/32767\n"; s_peak = 0; }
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
// Ajm (decodeur audio materiel : ATRAC9 / MP3 / AAC).
// Pas de decodeur ici : chaque job produit du silence et un "sideband" coherent
// (resultat OK, tout l'entree consommee, toute la sortie produite) au lieu de laisser
// le jeu lire une memoire non initialisee.
// -------------------------------------------------------------------------
struct AjmBuffer { void* addr; uint64_t size; };
struct AjmBatchInfo { void* buffer; uint64_t offset; uint64_t size; void* job_ptr; uint64_t reserved[4]; };

static void* ajm_dummy() { static thread_local uint64_t s_dummy[16]; std::memset(s_dummy, 0, sizeof(s_dummy)); return s_dummy; }

static void ajm_fill_job(const AjmBuffer* outs, uint64_t num_out, uint64_t in_size,
                         void* sideband, uint64_t sideband_size, uint64_t out_total) {
    for (uint64_t i = 0; i < num_out && outs; ++i) {
        if (outs[i].addr && outs[i].size && outs[i].size < (64ULL << 20)) std::memset(outs[i].addr, 0, outs[i].size);
    }
    if (!sideband || sideband_size < 8 || sideband_size > 4096) return;
    std::memset(sideband, 0, sideband_size);
    // AjmSidebandResult { s32 result; s32 internal_result; } puis AjmSidebandStream
    // { s32 input_consumed; s32 output_written; u64 total_decoded_samples; }
    if (sideband_size >= 24) {
        auto* st = reinterpret_cast<int32_t*>(static_cast<uint8_t*>(sideband) + 8);
        st[0] = static_cast<int32_t>(in_size);
        st[1] = static_cast<int32_t>(out_total);
        uint64_t samples = out_total / 4;
        std::memcpy(static_cast<uint8_t*>(sideband) + 16, &samples, 8);
    }
}

static int SYSV_ABI hle_sceAjmBatchJobRunBufferRa(void* batch, uint32_t instance, uint64_t flags,
                                                  void* in, uint64_t in_size, void* out, uint64_t out_size,
                                                  void* sideband, uint64_t sideband_size, void** ret_addr) {
    (void)batch; (void)instance; (void)flags; (void)in;
    AjmBuffer ob{out, out_size};
    ajm_fill_job(&ob, out ? 1 : 0, in_size, sideband, sideband_size, out_size);
    if (ret_addr) *ret_addr = sideband ? sideband : ajm_dummy();
    return 0;
}

[[maybe_unused]] static int SYSV_ABI hle_sceAjmBatchJobRunSplitBufferRa(void* batch, uint32_t instance, uint64_t flags,
                                                       const AjmBuffer* ins, uint64_t num_in,
                                                       const AjmBuffer* outs, uint64_t num_out,
                                                       void* sideband, uint64_t sideband_size, void** ret_addr) {
    (void)batch; (void)instance; (void)flags;
    uint64_t in_total = 0, out_total = 0;
    for (uint64_t i = 0; i < num_in && ins; ++i) in_total += ins[i].size;
    for (uint64_t i = 0; i < num_out && outs; ++i) out_total += outs[i].size;
    ajm_fill_job(outs, num_out, in_total, sideband, sideband_size, out_total);
    if (ret_addr) *ret_addr = sideband ? sideband : ajm_dummy();
    return 0;
}

[[maybe_unused]] static int SYSV_ABI hle_sceAjmBatchJobControlBufferRa(void* batch, uint32_t instance, uint64_t flags,
                                                      void* in, uint64_t in_size, void* sideband,
                                                      uint64_t sideband_size, void** ret_addr) {
    (void)batch; (void)instance; (void)flags; (void)in; (void)in_size;
    if (sideband && sideband_size >= 8 && sideband_size <= 4096) std::memset(sideband, 0, sideband_size);
    if (ret_addr) *ret_addr = sideband ? sideband : ajm_dummy();
    return 0;
}

static int SYSV_ABI hle_sceAjmBatchStart(uint32_t ctx, void* batch, uint32_t priority, void* err, uint32_t* batch_id) {
    (void)ctx; (void)batch; (void)priority;
    static std::atomic<uint32_t> s_batch{1};
    if (err) std::memset(err, 0, 16);
    if (batch_id) *batch_id = s_batch.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

static int SYSV_ABI hle_sceAjmBatchWait(uint32_t ctx, uint32_t batch_id, uint32_t timeout, void* err) {
    (void)ctx; (void)batch_id; (void)timeout;
    if (err) std::memset(err, 0, 16);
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
    REG_HLE("sceAjmBatchStart", hle_sceAjmBatchStart);
    REG_HLE("sceAjmBatchJobRunBufferRa", hle_sceAjmBatchJobRunBufferRa);
    // REG_HLE("sceAjmBatchJobRunSplitBufferRa", ...) : a tester
    REG_HLE("sceAjmBatchWait", hle_sceAjmBatchWait);
    REG_HLE("sceAjmBatchCancel", hle_sceCommonStubZero);
    REG_HLE("sceAjmBatchJobControlBufferRa", hle_sceCommonStubZero); // (zero-fill du sideband : plante P4D)
    REG_HLE("sceAvPlayerInit", hle_sceCommonStubZero);
    REG_HLE("sceAvPlayerClose", hle_sceCommonStubZero);
    REG_HLE("sceAvPlayerIsActive", hle_sceCommonStubZero);
}

} // namespace Kernel
