// =========================================================================
// libSceAudioOut (waveOut) + stubs Audio3d / AudioIn / Ajm / AvPlayer
// =========================================================================

#include "hle/hle_internal.h"
#include <unordered_set>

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
    int32_t mix_level = 32768; // sceAudioOutSetMixLevel (0..32768)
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
static std::atomic<int32_t> g_master_volume{32768}; // sceAudioOutSetMasterVolume (0..32768)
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
    p.mix_level = 32768;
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
    std::unique_lock<std::mutex> lk(p.mtx);
    if (!p.active) return -1;
    if (!ptr) return 0;

#ifdef _WIN32
    if (!p.hwo) {
        uint32_t ms = std::max(1U, (p.grain * 1000U) / p.freq);
        {
            ScopedWaitGuard wg([]() {});
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }
        lk.unlock();
        if (has_pending_exception()) deliver_pending_exception_on_current_thread();
        restore_current_tcb_fs();
        return 0;
    }

    int bi = p.next_buf;
    WAVEHDR& hdr = p.hdrs[bi];
    int waited = 0;
    {
        ScopedWaitGuard wg([]() {});
        while ((hdr.dwFlags & WHDR_INQUEUE) && waited < 100 && !has_pending_exception()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ++waited;
        }
    }
    if (hdr.dwFlags & WHDR_PREPARED) {
        waveOutUnprepareHeader(p.hwo, &hdr, sizeof(WAVEHDR));
    }

    int16_t* dst = p.bufs[bi].data();
    const uint32_t n = p.grain;
    const uint32_t ch = p.src_channels;
    const float gmix = (static_cast<float>(p.mix_level) / 32768.0f) * (static_cast<float>(g_master_volume.load()) / 32768.0f);
    const float gl = static_cast<float>(p.vol_l) / 32768.0f * gmix;
    const float gr = static_cast<float>(p.vol_r) / 32768.0f * gmix;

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
    {
        ScopedWaitGuard wg([]() {});
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
#endif
    lk.unlock();
    if (has_pending_exception()) deliver_pending_exception_on_current_thread();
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
                                                  void* in, uint64_t in_size, void* out) {
    (void)batch; (void)instance; (void)flags; (void)in;
    // Note: l'ABI bridge ne transmet que 6 registres (args 7..10 out_size/sideband/ret_addr ne sont
    // pas transmis : ecrire dans ret_addr ecrasait l'adresse de retour / le code de eboot.bin !).
    if (out && in_size > 0 && in_size < (64ULL << 20)) {
        std::memset(out, 0, in_size);
    }
    return 0;
}

static int SYSV_ABI hle_sceAjmBatchJobRunSplitBufferRa(void* batch, uint32_t instance, uint64_t flags,
                                                       const AjmBuffer* ins, uint64_t num_in,
                                                       const AjmBuffer* outs) {
    (void)batch; (void)instance; (void)flags;
    // Note: l'ABI bridge ne transmet que 6 registres (args 7..10 sont sur la pile guest)
    if (outs && num_in > 0 && ins) {
        ajm_fill_job(outs, 1, ins[0].size, nullptr, 0, outs[0].size);
    }
    return 0;
}

static int SYSV_ABI hle_sceAjmBatchJobControlBufferRa(void* batch, uint32_t instance, uint64_t flags,
                                                      void* in, uint64_t in_size, void* sideband) {
    (void)batch; (void)instance; (void)flags; (void)in; (void)in_size;
    // Note: l'ABI bridge ne transmet que 6 registres (arg 7/8 ne sont pas transmis : ecrire dans
    // ret_addr ecrasait l'adresse de retour guest sur la pile / le code de eboot.bin !).
    if (sideband) std::memset(sideband, 0, 8);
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

static int SYSV_ABI hle_sceAudioOutSetMixLevel(int32_t handle, int32_t level) {
    const int slot = handle - 0x300;
    if (slot < 0 || slot >= MAX_AUDIO_PORTS || !g_audio_ports[slot].active) return -0x7FD9FFFD; // INVALID_PORT
    std::lock_guard<std::mutex> lk(g_audio_ports[slot].mtx);
    g_audio_ports[slot].mix_level = std::clamp(level, 0, 32768);
    return 0;
}
static int SYSV_ABI hle_sceAudioOutSetMasterVolume(int32_t volume) { g_master_volume.store(std::clamp(volume, 0, 32768)); return 0; }
static std::atomic<int32_t> g_app_module_state{0};
static int SYSV_ABI hle_sceAudioOutChangeAppModuleState(int32_t state) { g_app_module_state.store(state); return 0; }

// Audio3d : ports et objets identifies (les sorties passent par AudioOut, cf. sce_system_ext)
static std::atomic<uint32_t> g_a3d_next_port{1}, g_a3d_next_obj{1};
static std::atomic<bool> g_a3d_init{false};
static int SYSV_ABI hle_sceAudio3dInitialize(int64_t reserved) { (void)reserved; g_a3d_init = true; return 0; }
static int SYSV_ABI hle_sceAudio3dTerminate() { g_a3d_init = false; return 0; }
static int SYSV_ABI hle_sceAudio3dPortOpen(int32_t userId, const void* params, uint32_t* port) {
    (void)userId; (void)params;
    if (!port) return static_cast<int>(0x80EA0003); // INVALID_PARAMETER
    if (!g_a3d_init) return static_cast<int>(0x80EA0006); // NOT_READY
    *port = g_a3d_next_port.fetch_add(1);
    return 0;
}
static int SYSV_ABI hle_sceAudio3dPortClose(uint32_t port) { (void)port; return 0; }
static int SYSV_ABI hle_sceAudio3dObjectReserve(uint32_t port, uint32_t* obj) {
    (void)port;
    if (!obj) return static_cast<int>(0x80EA0003);
    *obj = g_a3d_next_obj.fetch_add(1);
    return 0;
}
static int SYSV_ABI hle_sceAudio3dObjectSetAttributes(uint32_t port, uint32_t obj, size_t num, const void* attrs) {
    (void)port; (void)obj;
    return (num && !attrs) ? static_cast<int>(0x80EA0003) : 0;
}

// Micro virtuel silencieux : evite les blocages/erreurs des jeux qui ouvrent un port d'entree audio
struct AudioInPort {
    bool     open = false;
    uint32_t len  = 256;
    uint32_t bytes_per_sample = 2;
};
static std::mutex g_audio_in_mutex;
static AudioInPort g_audio_in_ports[4];

static int SYSV_ABI hle_sceAudioInOpen(int32_t userId, uint32_t type, uint32_t index, uint32_t len, uint32_t freq, uint32_t param) {
    (void)userId; (void)index; (void)freq; (void)param;
    std::lock_guard<std::mutex> lock(g_audio_in_mutex);
    for (int i = 0; i < 4; ++i) {
        if (!g_audio_in_ports[i].open) {
            g_audio_in_ports[i].open = true;
            g_audio_in_ports[i].len  = len ? len : 256;
            g_audio_in_ports[i].bytes_per_sample = (type == 1) ? 4u : 2u;
            return i + 1;
        }
    }
    return static_cast<int>(0x80260102); // SCE_AUDIO_IN_ERROR_PORT_FULL
}
static int SYSV_ABI hle_sceAudioInClose(int32_t handle) {
    std::lock_guard<std::mutex> lock(g_audio_in_mutex);
    if (handle >= 1 && handle <= 4 && g_audio_in_ports[handle - 1].open) {
        g_audio_in_ports[handle - 1].open = false;
        return 0;
    }
    return static_cast<int>(0x80260109);
}
static int SYSV_ABI hle_sceAudioInInput(int32_t handle, void* dest) {
    uint32_t bytes = 0;
    {
        std::lock_guard<std::mutex> lock(g_audio_in_mutex);
        if (handle < 1 || handle > 4 || !g_audio_in_ports[handle - 1].open) {
            return static_cast<int>(0x80260109);
        }
        bytes = g_audio_in_ports[handle - 1].len * g_audio_in_ports[handle - 1].bytes_per_sample;
    }
    if (dest && bytes > 0) std::memset(dest, 0, bytes);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return 0;
}

// AJM : contexte, modules (codecs) enregistres, lots
static std::atomic<uint32_t> g_ajm_next_ctx{1};
static std::mutex g_ajm_mtx;
static std::unordered_set<uint32_t> g_ajm_codecs;
static int SYSV_ABI hle_sceAjmInitialize(int64_t reserved, uint32_t* ctx) {
    (void)reserved;
    if (!ctx) return static_cast<int>(0x80930005);
    *ctx = g_ajm_next_ctx.fetch_add(1);
    return 0;
}
static int SYSV_ABI hle_sceAjmFinalize(uint32_t ctx) { (void)ctx; std::lock_guard<std::mutex> lk(g_ajm_mtx); g_ajm_codecs.clear(); return 0; }
static int SYSV_ABI hle_sceAjmModuleRegister(uint32_t ctx, uint32_t codec, int64_t reserved) {
    (void)ctx; (void)reserved;
    std::lock_guard<std::mutex> lk(g_ajm_mtx);
    if (!g_ajm_codecs.insert(codec).second) return static_cast<int>(0x80930010); // ALREADY_REGISTERED
    return 0;
}
static int SYSV_ABI hle_sceAjmModuleUnregister(uint32_t ctx, uint32_t codec) {
    (void)ctx;
    std::lock_guard<std::mutex> lk(g_ajm_mtx);
    return g_ajm_codecs.erase(codec) ? 0 : static_cast<int>(0x80930011); // NOT_REGISTERED
}
static int SYSV_ABI hle_sceAjmInstanceDestroy(uint32_t ctx, uint32_t inst) { (void)ctx; (void)inst; return 0; }
// BatchStartBuffer(ctx, batchBuffer, size, priority, error*, batchId*) : lot pre-construit
static int SYSV_ABI hle_sceAjmBatchStartBuffer(uint32_t ctx, const void* buf, size_t size, int32_t prio, void* err, uint32_t* batch_id) {
    (void)size;
    return hle_sceAjmBatchStart(ctx, const_cast<void*>(buf), static_cast<uint32_t>(prio), err, batch_id);
}
static int SYSV_ABI hle_sceAjmBatchCancel(uint32_t ctx, uint32_t batch_id) { (void)ctx; (void)batch_id; return 0; } // lots deja termines

// -------------------------------------------------------------------------
// libSceNgs2 : synthese/mixage audio base sur racks/voix et allocation guest
// -------------------------------------------------------------------------
struct SceNgs2ContextBufferInfo {
    void*     hostBuffer;
    uint64_t  hostBufferSize;
    uintptr_t userData;
};

using SceNgs2AllocHandler = int32_t (SYSV_ABI *)(SceNgs2ContextBufferInfo* info);
using SceNgs2FreeHandler  = int32_t (SYSV_ABI *)(SceNgs2ContextBufferInfo* info);

struct SceNgs2BufferAllocator {
    SceNgs2AllocHandler allocHandler;
    SceNgs2FreeHandler  freeHandler;
    uintptr_t           userData;
};

struct SceNgs2RenderBufferInfo {
    void*    buffer;
    uint64_t bufferSize;
    uint32_t waveformType;
    uint32_t numChannels;
};

struct Ngs2HandleState {
    SceNgs2ContextBufferInfo buf_info{};
    SceNgs2FreeHandler       free_handler = nullptr;
    bool                     is_rack = false;
};

static std::mutex g_ngs2_mtx;
static std::atomic<uint64_t> g_ngs2_next_handle{0x4E470001ULL};
static std::unordered_map<uint64_t, Ngs2HandleState> g_ngs2_objects;

static int SYSV_ABI hle_sceNgs2SystemQueryBufferSize(const void* opt, SceNgs2ContextBufferInfo* info) {
    (void)opt;
    if (!info) return static_cast<int>(0x804a0202); // SCE_NGS2_ERROR_INVALID_ARG
    info->hostBufferSize = 64u * 1024u;
    return 0;
}

static int SYSV_ABI hle_sceNgs2SystemCreate(const void* opt, const SceNgs2ContextBufferInfo* bufInfo, uint64_t* outSys) {
    (void)opt; (void)bufInfo;
    if (!outSys) return static_cast<int>(0x804a0202);
    uint64_t h = g_ngs2_next_handle.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(g_ngs2_mtx);
        Ngs2HandleState st{};
        if (bufInfo) st.buf_info = *bufInfo;
        g_ngs2_objects[h] = st;
    }
    *outSys = h;
    return 0;
}

static int SYSV_ABI hle_sceNgs2SystemCreateWithAllocator(const void* opt, const SceNgs2BufferAllocator* alloc, uint64_t* outSys) {
    (void)opt;
    if (!outSys) return static_cast<int>(0x804a0202);
    Ngs2HandleState st{};
    if (alloc && alloc->allocHandler) {
        st.buf_info.hostBuffer = nullptr;
        st.buf_info.hostBufferSize = 64u * 1024u;
        st.buf_info.userData = alloc->userData;
        int rc = alloc->allocHandler(&st.buf_info);
        if (rc < 0) return rc;
        st.free_handler = alloc->freeHandler;
    }
    uint64_t h = g_ngs2_next_handle.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(g_ngs2_mtx);
        g_ngs2_objects[h] = st;
    }
    *outSys = h;
    return 0;
}

static int SYSV_ABI hle_sceNgs2SystemDestroy(uint64_t sys, const SceNgs2ContextBufferInfo* freeInfo) {
    (void)freeInfo;
    if (!sys) return 0;
    Ngs2HandleState st{};
    {
        std::lock_guard<std::mutex> lk(g_ngs2_mtx);
        auto it = g_ngs2_objects.find(sys);
        if (it == g_ngs2_objects.end()) return 0;
        st = it->second;
        g_ngs2_objects.erase(it);
    }
    if (st.free_handler && st.buf_info.hostBuffer) {
        st.free_handler(&st.buf_info);
    }
    return 0;
}

static int SYSV_ABI hle_sceNgs2SystemRender(uint64_t sys, SceNgs2RenderBufferInfo* buffers, uint32_t numBuffers) {
    (void)sys;
    if (buffers && numBuffers > 0 && numBuffers <= 64) {
        for (uint32_t i = 0; i < numBuffers; ++i) {
            if (buffers[i].buffer && buffers[i].bufferSize > 0 && buffers[i].bufferSize <= (4u * 1024u * 1024u)) {
                std::memset(buffers[i].buffer, 0, static_cast<size_t>(buffers[i].bufferSize));
            }
        }
    }
    return 0;
}

static int SYSV_ABI hle_sceNgs2RackQueryBufferSize(uint32_t rackId, const void* opt, SceNgs2ContextBufferInfo* info) {
    (void)rackId; (void)opt;
    if (!info) return static_cast<int>(0x804a0202);
    info->hostBufferSize = 64u * 1024u;
    return 0;
}

static int SYSV_ABI hle_sceNgs2RackCreate(uint64_t sys, uint32_t rackId, const void* opt, const SceNgs2ContextBufferInfo* bufInfo, uint64_t* outRack) {
    (void)sys; (void)rackId; (void)opt;
    if (!outRack) return static_cast<int>(0x804a0202);
    uint64_t h = g_ngs2_next_handle.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(g_ngs2_mtx);
        Ngs2HandleState st{};
        st.is_rack = true;
        if (bufInfo) st.buf_info = *bufInfo;
        g_ngs2_objects[h] = st;
    }
    *outRack = h;
    return 0;
}

static int SYSV_ABI hle_sceNgs2RackCreateWithAllocator(uint64_t sys, uint32_t rackId, const void* opt, const SceNgs2BufferAllocator* alloc, uint64_t* outRack) {
    (void)sys; (void)rackId; (void)opt;
    if (!outRack) return static_cast<int>(0x804a0202);
    Ngs2HandleState st{};
    st.is_rack = true;
    if (alloc && alloc->allocHandler) {
        st.buf_info.hostBuffer = nullptr;
        st.buf_info.hostBufferSize = 64u * 1024u;
        st.buf_info.userData = alloc->userData;
        int rc = alloc->allocHandler(&st.buf_info);
        if (rc < 0) return rc;
        st.free_handler = alloc->freeHandler;
    }
    uint64_t h = g_ngs2_next_handle.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(g_ngs2_mtx);
        g_ngs2_objects[h] = st;
    }
    *outRack = h;
    return 0;
}

static int SYSV_ABI hle_sceNgs2RackDestroy(uint64_t rack, const SceNgs2ContextBufferInfo* freeInfo) {
    return hle_sceNgs2SystemDestroy(rack, freeInfo);
}

static int SYSV_ABI hle_sceNgs2RackGetVoiceHandle(uint64_t rack, uint32_t voiceIndex, uint64_t* outVoice) {
    if (!outVoice) return static_cast<int>(0x804a0202);
    *outVoice = (rack << 16) ^ (0x564F0000ULL + voiceIndex);
    return 0;
}

static int SYSV_ABI hle_sceNgs2VoiceControl(uint64_t voice, const void* param) {
    (void)voice; (void)param;
    return 0;
}

static int SYSV_ABI hle_sceNgs2VoiceGetState(uint64_t voice, void* state, size_t stateSize) {
    (void)voice;
    if (state && stateSize > 0) std::memset(state, 0, stateSize);
    return 0;
}

static int SYSV_ABI hle_sceNgs2VoiceGetStateFlags(uint64_t voice, uint32_t* flags) {
    (void)voice;
    if (flags) *flags = 0;
    return 0;
}

static int SYSV_ABI hle_sceNgs2ParseWaveformData(const void* data, size_t size, void* outInfo) {
    (void)data; (void)size;
    if (outInfo) std::memset(outInfo, 0, 64);
    return 0;
}

static int SYSV_ABI hle_sceNgs2Ret0() { return 0; }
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
    REG_HLE("sceAudioOutSetMixLevel", hle_sceAudioOutSetMixLevel);
    REG_HLE("sceAudioOutSetMasterVolume", hle_sceAudioOutSetMasterVolume);
    REG_HLE("sceAudioOutChangeAppModuleState", hle_sceAudioOutChangeAppModuleState);
    REG_HLE("sceAudioOutGetSystemState", hle_sceAudioOutGetSystemState);
    REG_HLE("sceAudioOutGetLastOutputTime", hle_sceAudioOutGetLastOutputTime);
    REG_HLE("sceAudio3dInitialize", hle_sceAudio3dInitialize);
    REG_HLE("sceAudio3dTerminate", hle_sceAudio3dTerminate);
    REG_HLE("sceAudio3dPortOpen", hle_sceAudio3dPortOpen);
    REG_HLE("sceAudio3dPortClose", hle_sceAudio3dPortClose);
    REG_HLE("sceAudio3dObjectReserve", hle_sceAudio3dObjectReserve);
    REG_HLE("sceAudio3dObjectSetAttributes", hle_sceAudio3dObjectSetAttributes);
    REG_HLE("sceAudioInOpen", hle_sceAudioInOpen);
    REG_HLE("sceAudioInClose", hle_sceAudioInClose);
    REG_HLE("sceAudioInInput", hle_sceAudioInInput);
    REG_HLE("sceAjmInitialize", hle_sceAjmInitialize);
    REG_HLE("sceAjmFinalize", hle_sceAjmFinalize);
    REG_HLE("sceAjmModuleRegister", hle_sceAjmModuleRegister);
    REG_HLE("sceAjmModuleUnregister", hle_sceAjmModuleUnregister);
    REG_HLE("sceAjmInstanceCreate", hle_sceAjmInstanceCreate);
    REG_HLE("sceAjmInstanceDestroy", hle_sceAjmInstanceDestroy);
    REG_HLE("sceAjmBatchStartBuffer", hle_sceAjmBatchStartBuffer);
    REG_HLE("sceAjmBatchStart", hle_sceAjmBatchStart);
    REG_HLE("sceAjmBatchJobRunBufferRa", hle_sceAjmBatchJobRunBufferRa);
    REG_HLE("sceAjmBatchJobRunSplitBufferRa", hle_sceAjmBatchJobRunSplitBufferRa);
    REG_HLE("sceAjmBatchWait", hle_sceAjmBatchWait);
    REG_HLE("sceAjmBatchCancel", hle_sceAjmBatchCancel);
    REG_HLE("sceAjmBatchJobControlBufferRa", hle_sceAjmBatchJobControlBufferRa);

    // libSceNgs2
    REG_HLE("sceNgs2SystemQueryBufferSize", hle_sceNgs2SystemQueryBufferSize);
    REG_HLE("sceNgs2SystemCreate", hle_sceNgs2SystemCreate);
    REG_HLE("sceNgs2SystemCreateWithAllocator", hle_sceNgs2SystemCreateWithAllocator);
    REG_HLE("sceNgs2SystemDestroy", hle_sceNgs2SystemDestroy);
    REG_HLE("sceNgs2SystemRender", hle_sceNgs2SystemRender);
    REG_HLE("sceNgs2SystemLock", hle_sceNgs2Ret0);
    REG_HLE("sceNgs2SystemUnlock", hle_sceNgs2Ret0);
    REG_HLE("sceNgs2RackQueryBufferSize", hle_sceNgs2RackQueryBufferSize);
    REG_HLE("sceNgs2RackCreate", hle_sceNgs2RackCreate);
    mgr.register_symbol("sceNgs2RackCreate", Loader::decode_ps4_b64_nid("cLV4aiT9JpA"), reinterpret_cast<uintptr_t>(&hle_sceNgs2RackCreate));
    REG_HLE("sceNgs2RackCreateWithAllocator", hle_sceNgs2RackCreateWithAllocator);
    REG_HLE("sceNgs2RackDestroy", hle_sceNgs2RackDestroy);
    REG_HLE("sceNgs2RackGetVoiceHandle", hle_sceNgs2RackGetVoiceHandle);
    REG_HLE("sceNgs2RackLock", hle_sceNgs2Ret0);
    REG_HLE("sceNgs2RackUnlock", hle_sceNgs2Ret0);
    REG_HLE("sceNgs2VoiceControl", hle_sceNgs2VoiceControl);
    REG_HLE("sceNgs2VoiceGetState", hle_sceNgs2VoiceGetState);
    REG_HLE("sceNgs2VoiceGetStateFlags", hle_sceNgs2VoiceGetStateFlags);
    REG_HLE("sceNgs2ParseWaveformData", hle_sceNgs2ParseWaveformData);
    REG_HLE("sceNgs2ReportRegisterHandler", hle_sceNgs2Ret0);
    REG_HLE("sceNgs2ReportUnregisterHandler", hle_sceNgs2Ret0);
}

} // namespace Kernel
