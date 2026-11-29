// =========================================================================
// Medias : sceVideodec2 (adaptateur du decodeur H.264 existant), scePngDec
// (WIC) et sceAvPlayer (lecteur reel sur Media Foundation : video NV12,
// audio PCM 16 bits, horloge de presentation, boucle, pause, saut).
// =========================================================================

#ifdef _WIN32
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0601
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0601 // MFCreateMFByteStreamOnStream (Windows 7+)
#endif
#include <winsock2.h>
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <shlwapi.h>
#include <wincodec.h>
#endif
#include "hle/hle_internal.h"
#include "video/videodec.h"

#include <deque>
#include <fstream>
#include <map>

namespace Kernel {

// =========================================================================
// sceVideodec2 -> VideodecInstance
// =========================================================================
struct Vd2ComputeMemoryInfo { uint64_t thisSize; void* cpuGpuMemory; uint64_t cpuGpuMemorySize; };
struct Vd2DecoderConfigInfo {
    uint64_t thisSize; uint32_t resourceType; uint32_t codecType; uint32_t profile; uint32_t maxLevel;
    int32_t maxFrameWidth; int32_t maxFrameHeight; int32_t maxDpbFrameCount; uint32_t decodePipelineDepth;
    void* computeQueue; uint64_t cpuAffinityMask; int32_t cpuThreadPriority; uint8_t optimizeProgressiveVideo;
    uint8_t checkMemoryType; uint8_t reserved0; uint8_t reserved1; void* extraConfigInfo;
};
struct Vd2DecoderMemoryInfo {
    uint64_t thisSize; uint64_t cpuMemorySize; void* pCpuMemory; uint64_t gpuMemorySize; void* pGpuMemory;
    uint64_t cpuGpuMemorySize; void* pCpuGpuMemory; uint64_t maxFrameBufferSize; uint32_t frameBufferAlignment; uint32_t reserved0;
};
struct Vd2InputData { uint64_t thisSize; void* auData; uint64_t auSize; uint64_t ptsData; uint64_t dtsData; uint64_t attachedData; };
struct Vd2FrameBuffer { uint64_t thisSize; void* frameBuffer; uint64_t frameBufferSize; uint8_t isAccepted; uint8_t pad[7]; };
struct Vd2OutputInfo {
    uint64_t thisSize; uint8_t isValid; uint8_t isErrorFrame; uint8_t pictureCount; uint8_t reserved0; uint32_t codecType;
    uint32_t frameWidth; uint32_t framePitch; uint32_t frameHeight; void* frameBuffer; uint64_t frameBufferSize;
    uint32_t frameFormat; uint32_t framePitchInBytes;
};
static_assert(sizeof(Vd2OutputInfo) == 0x38, "Vd2OutputInfo");
static std::mutex g_vd2_mtx;
static std::map<uint64_t, std::unique_ptr<VideodecInstance>> g_vd2;
static std::atomic<uint64_t> g_vd2_next{1};

static int SYSV_ABI v2_query_compute_memory(Vd2ComputeMemoryInfo* info) {
    if (!info) return static_cast<int>(0x811D0102);
    info->cpuGpuMemorySize = 1024 * 1024;
    return 0;
}
static int SYSV_ABI v2_allocate_compute_queue(const void* cfg, const Vd2ComputeMemoryInfo* mem, uint64_t* queue) {
    (void)cfg; (void)mem;
    if (!queue) return static_cast<int>(0x811D0102);
    *queue = g_vd2_next.fetch_add(1);
    return 0;
}
static int SYSV_ABI v2_release_compute_queue(uint64_t queue) { (void)queue; return 0; }
static int SYSV_ABI v2_query_decoder_memory(const Vd2DecoderConfigInfo* cfg, Vd2DecoderMemoryInfo* mi) {
    if (!cfg || !mi) return static_cast<int>(0x811D0102);
    const uint64_t w = (cfg->maxFrameWidth > 0) ? static_cast<uint64_t>(cfg->maxFrameWidth) : 1920;
    const uint64_t h = (cfg->maxFrameHeight > 0) ? static_cast<uint64_t>(cfg->maxFrameHeight) : 1080;
    mi->cpuMemorySize = 8 * 1024 * 1024;
    mi->gpuMemorySize = 16 * 1024 * 1024;
    mi->cpuGpuMemorySize = 1024 * 1024;
    mi->maxFrameBufferSize = ((w + 63) & ~63ULL) * ((h + 63) & ~63ULL) * 3 / 2;
    mi->frameBufferAlignment = 0x100;
    return 0;
}
static int SYSV_ABI v2_create_decoder(const Vd2DecoderConfigInfo* cfg, const Vd2DecoderMemoryInfo* mi, uint64_t* dec) {
    (void)mi;
    if (!cfg || !dec) return static_cast<int>(0x811D0102);
    SceVideodecConfigInfo c{};
    c.thisSize = sizeof(c);
    c.codecType = cfg->codecType;
    c.profile = cfg->profile;
    c.level = cfg->maxLevel;
    c.maxFrameWidth = cfg->maxFrameWidth > 0 ? static_cast<uint32_t>(cfg->maxFrameWidth) : 1920;
    c.maxFrameHeight = cfg->maxFrameHeight > 0 ? static_cast<uint32_t>(cfg->maxFrameHeight) : 1080;
    c.maxDpbFrameCount = static_cast<uint32_t>(cfg->maxDpbFrameCount);
    std::unique_ptr<VideodecInstance> inst(VideodecInstance::create(&c));
    if (!inst) return static_cast<int>(0x811D0103);
    const uint64_t id = g_vd2_next.fetch_add(1);
    std::lock_guard<std::mutex> lk(g_vd2_mtx);
    g_vd2[id] = std::move(inst);
    *dec = id;
    restore_current_tcb_fs();
    return 0;
}
static int SYSV_ABI v2_delete_decoder(uint64_t dec) { std::lock_guard<std::mutex> lk(g_vd2_mtx); g_vd2.erase(dec); return 0; }
static VideodecInstance* vd2_get(uint64_t dec) {
    std::lock_guard<std::mutex> lk(g_vd2_mtx);
    auto it = g_vd2.find(dec);
    return it != g_vd2.end() ? it->second.get() : nullptr;
}
static void fill_vd2_output(const SceVideodecPictureInfo& pi, const Vd2FrameBuffer* fb, Vd2OutputInfo* out) {
    if (!out) return;
    const uint64_t sz = out->thisSize;
    const size_t n = (sz >= 8 && sz < sizeof(*out)) ? static_cast<size_t>(sz) : sizeof(*out);
    std::memset(out, 0, n);
    out->thisSize = sz ? sz : sizeof(*out);
    if (n < sizeof(*out)) return;
    out->isValid = pi.isValid ? 1 : 0;
    out->pictureCount = pi.isValid ? 1 : 0;
    out->codecType = pi.codecType;
    out->frameWidth = pi.frameWidth;
    out->framePitch = pi.framePitch;
    out->frameHeight = pi.frameHeight;
    out->frameBuffer = fb ? fb->frameBuffer : nullptr;
    out->frameBufferSize = fb ? fb->frameBufferSize : 0;
    out->frameFormat = 0; // NV12
    out->framePitchInBytes = pi.framePitch;
}
static int SYSV_ABI v2_decode(uint64_t dec, const Vd2InputData* in, Vd2FrameBuffer* fb, Vd2OutputInfo* out) {
    VideodecInstance* inst = vd2_get(dec);
    if (!inst || !in || !fb) return static_cast<int>(0x811D0101);
    SceVideodecInputData i{sizeof(SceVideodecInputData), in->auData, in->auSize, in->ptsData, in->dtsData, in->attachedData};
    SceVideodecFrameBuffer f{sizeof(SceVideodecFrameBuffer), fb->frameBuffer, fb->frameBufferSize};
    SceVideodecPictureInfo p{};
    p.thisSize = sizeof(p);
    const int r = inst->decode(&i, &f, &p);
    fb->isAccepted = 1;
    fill_vd2_output(p, fb, out);
    restore_current_tcb_fs();
    return r;
}
static int SYSV_ABI v2_flush(uint64_t dec, Vd2FrameBuffer* fb, Vd2OutputInfo* out) {
    VideodecInstance* inst = vd2_get(dec);
    if (!inst) return static_cast<int>(0x811D0101);
    const int r = inst->flush();
    if (out) { SceVideodecPictureInfo p{}; fill_vd2_output(p, fb, out); }
    return r;
}
static int SYSV_ABI v2_reset(uint64_t dec) { VideodecInstance* inst = vd2_get(dec); return inst ? inst->reset() : static_cast<int>(0x811D0101); }

#ifdef _WIN32
// =========================================================================
// scePngDec : en-tete lu directement, decodage par WIC
// =========================================================================
struct PngParseParam { const void* pngMemAddr; uint32_t pngMemSize; uint32_t reserved; };
struct PngImageInfo { uint32_t imageWidth; uint32_t imageHeight; uint16_t colorSpace; uint16_t bitDepth; uint32_t imageFlag; };
struct PngDecodeParam { const void* pngMemAddr; void* imageMemAddr; uint32_t pngMemSize; uint32_t imageMemSize; uint16_t pixelFormat; uint16_t alphaValue; uint32_t imagePitch; };
static constexpr int PNG_ERR_INVALID_ADDR = static_cast<int>(0x80690001);
static constexpr int PNG_ERR_INVALID_DATA = static_cast<int>(0x80690006);
static constexpr int PNG_ERR_DECODE = static_cast<int>(0x80690009);

static int png_parse(const uint8_t* d, uint32_t n, PngImageInfo* info) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (!d || n < 33 || std::memcmp(d, sig, 8) != 0 || std::memcmp(d + 12, "IHDR", 4) != 0) return PNG_ERR_INVALID_DATA;
    auto be32 = [&](size_t o) { return (uint32_t(d[o]) << 24) | (uint32_t(d[o + 1]) << 16) | (uint32_t(d[o + 2]) << 8) | d[o + 3]; };
    if (info) {
        info->imageWidth = be32(16);
        info->imageHeight = be32(20);
        info->bitDepth = d[24];
        // type PNG -> SCE_PNG_DEC_COLOR_SPACE : 0 gris=2, 2 RGB=3, 3 palette=4, 4 gris+alpha=18, 6 RGBA=19
        switch (d[25]) { case 0: info->colorSpace = 2; break; case 2: info->colorSpace = 3; break; case 3: info->colorSpace = 4; break;
                         case 4: info->colorSpace = 18; break; default: info->colorSpace = 19; break; }
        info->imageFlag = d[28] ? 1u : 0u; // Adam7
        // chunk tRNS present ?
        for (uint32_t o = 8; o + 8 <= n;) {
            const uint32_t len = be32(o);
            if (std::memcmp(d + o + 4, "tRNS", 4) == 0) { info->imageFlag |= 2u; break; }
            if (std::memcmp(d + o + 4, "IDAT", 4) == 0) break;
            o += 12 + len;
        }
    }
    return 0;
}
static int SYSV_ABI png_query_memory_size(const void* param) { (void)param; return 0x1000; }
static int SYSV_ABI png_create(const void* param, void* mem, uint32_t size, uint64_t* handle) {
    (void)param; (void)size;
    if (!handle) return PNG_ERR_INVALID_ADDR;
    *handle = reinterpret_cast<uint64_t>(mem ? mem : reinterpret_cast<void*>(1));
    return 0;
}
static int SYSV_ABI png_delete(uint64_t handle) { (void)handle; return 0; }
static int SYSV_ABI png_parse_header(const PngParseParam* p, PngImageInfo* info) {
    if (!p || !p->pngMemAddr) return PNG_ERR_INVALID_ADDR;
    return png_parse(static_cast<const uint8_t*>(p->pngMemAddr), p->pngMemSize, info);
}
static int SYSV_ABI png_decode(uint64_t handle, const PngDecodeParam* p, PngImageInfo* info) {
    (void)handle;
    if (!p || !p->pngMemAddr || !p->imageMemAddr) return PNG_ERR_INVALID_ADDR;
    PngImageInfo hi{};
    const int pr = png_parse(static_cast<const uint8_t*>(p->pngMemAddr), p->pngMemSize, &hi);
    if (pr) return pr;
    if (info) *info = hi;
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    IWICImagingFactory* fac = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decd = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    int ret = PNG_ERR_DECODE;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) &&
        SUCCEEDED(fac->CreateStream(&stream)) &&
        SUCCEEDED(stream->InitializeFromMemory(static_cast<BYTE*>(const_cast<void*>(p->pngMemAddr)), p->pngMemSize)) &&
        SUCCEEDED(fac->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decd)) &&
        SUCCEEDED(decd->GetFrame(0, &frame)) && SUCCEEDED(fac->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, p->pixelFormat == 1 ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat32bppRGBA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        const UINT pitch = p->imagePitch ? p->imagePitch : hi.imageWidth * 4;
        const UINT need = pitch * hi.imageHeight;
        if (need <= p->imageMemSize && SUCCEEDED(conv->CopyPixels(nullptr, pitch, need, static_cast<BYTE*>(p->imageMemAddr)))) {
            // alphaValue : alpha impose quand l'image n'en a pas
            if (hi.colorSpace != 18 && hi.colorSpace != 19 && !(hi.imageFlag & 2u)) {
                for (uint32_t y = 0; y < hi.imageHeight; ++y) {
                    uint8_t* row = static_cast<uint8_t*>(p->imageMemAddr) + y * pitch;
                    for (uint32_t x = 0; x < hi.imageWidth; ++x) row[x * 4 + 3] = static_cast<uint8_t>(p->alphaValue);
                }
            }
            ret = 0;
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (decd) decd->Release();
    if (stream) stream->Release();
    if (fac) fac->Release();
    if (com) CoUninitialize();
    restore_current_tcb_fs();
    return ret;
}

// =========================================================================
// sceAvPlayer sur Media Foundation
// =========================================================================
struct AvMemAllocator {
    void* objectPointer;
    void* (SYSV_ABI* allocate)(void* obj, uint32_t align, uint32_t size);
    void (SYSV_ABI* deallocate)(void* obj, void* mem);
    void* (SYSV_ABI* allocateTexture)(void* obj, uint32_t align, uint32_t size);
    void (SYSV_ABI* deallocateTexture)(void* obj, void* mem);
};
struct AvFileReplacement {
    void* objectPointer;
    int32_t (SYSV_ABI* open)(void* obj, const char* filename);
    int32_t (SYSV_ABI* close)(void* obj);
    int32_t (SYSV_ABI* readOffset)(void* obj, uint8_t* buffer, uint64_t position, uint32_t length);
    uint64_t (SYSV_ABI* size)(void* obj);
};
struct AvEventReplacement { void* objectPointer; void (SYSV_ABI* eventCallback)(void* obj, int32_t eventId, int32_t sourceId, void* eventData); };
struct AvInitData {
    AvMemAllocator memoryReplacement; AvFileReplacement fileReplacement; AvEventReplacement eventReplacement;
    uint32_t debugLevel; uint32_t basePriority; int32_t numOutputVideoFrameBuffers; uint8_t autoStart; uint8_t reserved[3];
    const char* defaultLanguage;
};
struct AvInitDataEx {
    size_t thisSize; AvMemAllocator memoryReplacement; AvFileReplacement fileReplacement; AvEventReplacement eventReplacement;
    const char* defaultLanguage; uint32_t debugLevel; uint32_t audioDecoderPriority; uint32_t audioDecoderAffinity;
    uint32_t videoDecoderPriority; uint32_t videoDecoderAffinity; uint32_t demuxerPriority; uint32_t demuxerAffinity;
    uint32_t controllerPriority; uint32_t controllerAffinity; uint32_t httpStreamingPriority; uint32_t httpStreamingAffinity;
    uint32_t fileStreamingPriority; uint32_t fileStreamingAffinity; int32_t numOutputVideoFrameBuffers; uint8_t autoStart; uint8_t reserved[3];
};
// Infos de trame (SceAvPlayerFrameInfo / FrameInfoEx)
struct AvFrameInfo { uint8_t* pData; uint8_t reserved[4]; uint32_t pad; uint64_t timeStamp; uint8_t details[16]; };
struct AvFrameInfoEx { void* pData; uint8_t reserved[4]; uint32_t pad; uint64_t timeStamp; uint32_t width, height; float aspect; uint8_t lang[4];
                       uint32_t framerate; uint32_t cropLeft, cropRight, cropTop, cropBottom; uint32_t pitch; uint8_t lumaBits, chromaBits, fullRange, res; };
struct AvStreamInfo { uint32_t type; uint32_t reserved; uint8_t details[16]; uint64_t duration; uint64_t startTime; };

enum : int32_t { AV_EV_STOP = 1, AV_EV_READY = 2, AV_EV_PLAY = 3, AV_EV_PAUSE = 4, AV_EV_BUFFERING = 5, AV_EV_WARNING = 0x20 };

struct AvVideoFrame { std::vector<uint8_t> data; uint64_t ts_ms; };
struct AvAudioFrame { std::vector<int16_t> pcm; uint64_t ts_ms; };

struct AvPlayer {
    AvMemAllocator mem{}; AvFileReplacement file{}; AvEventReplacement ev{};
    int32_t num_out_frames = 2; bool auto_start = false;
    std::mutex mtx;
    std::condition_variable cv;
    std::thread worker;
    std::atomic<bool> quit{false}, playing{false}, paused{false}, looping{false}, ended{false}, active{false};
    std::atomic<int64_t> seek_ms{-1};
    std::vector<uint8_t> source_data; // contenu du fichier (remplacement de fichiers du jeu)
    std::string source_path;
    // flux
    bool has_video = false, has_audio = false;
    uint32_t width = 0, height = 0, pitch = 0, fps = 30;
    uint32_t channels = 2, sample_rate = 48000;
    uint64_t duration_ms = 0;
    std::deque<AvVideoFrame> vq;
    std::deque<AvAudioFrame> aq;
    // horloge
    std::chrono::steady_clock::time_point clock_start{};
    uint64_t clock_base_ms = 0, paused_at_ms = 0, last_video_ts = 0;
    // tampons de sortie video (memoire du jeu)
    std::vector<uint8_t*> out_frames; size_t out_idx = 0; uint32_t out_size = 0;
    std::vector<int16_t> audio_out;

    uint64_t now_ms() {
        if (!playing) return clock_base_ms;
        if (paused) return paused_at_ms;
        return clock_base_ms + static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - clock_start).count());
    }
    void event(int32_t id) { if (ev.eventCallback) ev.eventCallback(ev.objectPointer, id, 0, nullptr); }
};
static std::mutex g_av_mtx;
static std::map<uint64_t, std::shared_ptr<AvPlayer>> g_avplayers;
static std::atomic<uint64_t> g_av_next{0x1000};
static std::shared_ptr<AvPlayer> av_get(uint64_t h) {
    std::lock_guard<std::mutex> lk(g_av_mtx);
    auto it = g_avplayers.find(h);
    return it != g_avplayers.end() ? it->second : nullptr;
}
static void mf_startup() {
    static std::once_flag once;
    std::call_once(once, [] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); MFStartup(MF_VERSION, MFSTARTUP_FULL); });
}

// Thread de decodage : lit les echantillons et remplit les files (bornees)
static void av_worker(std::shared_ptr<AvPlayer> p) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMFAttributes* attr = nullptr;
    MFCreateAttributes(&attr, 2);
    attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    IMFSourceReader* rd = nullptr;
    IStream* mem = nullptr;
    IMFByteStream* bs = nullptr;
    HRESULT hr;
    std::wstring temp_file;
    if (!p->source_data.empty()) {
        // Contenu fourni par le jeu (remplacement de fichiers) : fichier temporaire
        wchar_t dir[MAX_PATH] = {}, name[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, dir);
        GetTempFileNameW(dir, L"oav", 0, name);
        temp_file = name;
        HANDLE fh = CreateFileW(name, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD wr = 0;
            WriteFile(fh, p->source_data.data(), static_cast<DWORD>(p->source_data.size()), &wr, nullptr);
            CloseHandle(fh);
        }
        hr = MFCreateSourceReaderFromURL(name, attr, &rd);
    } else {
        const std::wstring w(p->source_path.begin(), p->source_path.end());
        hr = MFCreateSourceReaderFromURL(w.c_str(), attr, &rd);
    }
    attr->Release();
    if (FAILED(hr) || !rd) {
        std::cout << "[AvPlayer] Impossible d'ouvrir la source (0x" << std::hex << static_cast<uint32_t>(hr) << std::dec << ")\n";
        p->event(AV_EV_WARNING);
        p->ended = true;
        p->active = false;
        if (bs) bs->Release();
        if (mem) mem->Release();
        if (!temp_file.empty()) DeleteFileW(temp_file.c_str());
        CoUninitialize();
        return;
    }
    // Formats de sortie : NV12 et PCM 16 bits
    IMFMediaType* vt = nullptr;
    MFCreateMediaType(&vt);
    vt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    p->has_video = SUCCEEDED(rd->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, vt));
    vt->Release();
    IMFMediaType* at = nullptr;
    MFCreateMediaType(&at);
    at->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    at->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    at->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    p->has_audio = SUCCEEDED(rd->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, at));
    at->Release();
    {
        std::lock_guard<std::mutex> lk(p->mtx);
        IMFMediaType* cur = nullptr;
        if (p->has_video && SUCCEEDED(rd->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur))) {
            MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &p->width, &p->height);
            UINT32 num = 0, den = 0;
            if (SUCCEEDED(MFGetAttributeRatio(cur, MF_MT_FRAME_RATE, &num, &den)) && den) p->fps = num / den;
            p->pitch = (p->width + 15) & ~15u;
            cur->Release();
        }
        if (p->has_audio && SUCCEEDED(rd->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur))) {
            p->channels = MFGetAttributeUINT32(cur, MF_MT_AUDIO_NUM_CHANNELS, 2);
            p->sample_rate = MFGetAttributeUINT32(cur, MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            cur->Release();
        }
        PROPVARIANT dur;
        PropVariantInit(&dur);
        if (SUCCEEDED(rd->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &dur)))
            p->duration_ms = dur.uhVal.QuadPart / 10000;
        PropVariantClear(&dur);
    }
    p->event(AV_EV_READY);
    if (p->auto_start) { p->playing = true; p->clock_start = std::chrono::steady_clock::now(); p->event(AV_EV_PLAY); }

    while (!p->quit) {
        const int64_t sk = p->seek_ms.exchange(-1);
        if (sk >= 0) {
            PROPVARIANT pos;
            PropVariantInit(&pos);
            pos.vt = VT_I8;
            pos.hVal.QuadPart = sk * 10000;
            rd->SetCurrentPosition(GUID_NULL, pos);
            std::lock_guard<std::mutex> lk(p->mtx);
            p->vq.clear(); p->aq.clear();
            p->clock_base_ms = static_cast<uint64_t>(sk);
            p->paused_at_ms = static_cast<uint64_t>(sk);
            p->clock_start = std::chrono::steady_clock::now();
            p->ended = false;
        }
        {
            std::unique_lock<std::mutex> lk(p->mtx);
            p->cv.wait_for(lk, std::chrono::milliseconds(5), [&] { return p->quit || p->vq.size() < 8 || p->aq.size() < 32; });
            if (p->quit) break;
            if (p->vq.size() >= 8 && p->aq.size() >= 32) continue;
        }
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* s = nullptr;
        hr = rd->ReadSample(MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &s);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
            if (s) s->Release();
            if (p->looping) { p->seek_ms = 0; continue; }
            p->ended = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (!s) continue;
        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(s->ConvertToContiguousBuffer(&buf))) {
            BYTE* d = nullptr; DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&d, nullptr, &len))) {
                IMFMediaType* cur = nullptr;
                GUID major = GUID_NULL;
                if (SUCCEEDED(rd->GetCurrentMediaType(idx, &cur))) { cur->GetGUID(MF_MT_MAJOR_TYPE, &major); cur->Release(); }
                const uint64_t tms = static_cast<uint64_t>(ts / 10000);
                std::lock_guard<std::mutex> lk(p->mtx);
                if (major == MFMediaType_Video && p->width && p->height) {
                    // NV12 compacte au pas p->pitch (le pas MF peut differer)
                    const uint32_t src_pitch = len / (p->height * 3 / 2) ? len / (p->height * 3 / 2) : p->width;
                    AvVideoFrame f;
                    f.ts_ms = tms;
                    f.data.assign(static_cast<size_t>(p->pitch) * p->height * 3 / 2, 0);
                    for (uint32_t y = 0; y < p->height * 3 / 2; ++y) {
                        const size_t so = static_cast<size_t>(y) * src_pitch;
                        if (so + p->width > len) break;
                        std::memcpy(f.data.data() + static_cast<size_t>(y) * p->pitch, d + so, p->width);
                    }
                    p->vq.push_back(std::move(f));
                } else if (major == MFMediaType_Audio) {
                    AvAudioFrame f;
                    f.ts_ms = tms;
                    f.pcm.assign(reinterpret_cast<int16_t*>(d), reinterpret_cast<int16_t*>(d) + len / 2);
                    p->aq.push_back(std::move(f));
                }
                buf->Unlock();
            }
            buf->Release();
        }
        s->Release();
    }
    rd->Release();
    if (bs) bs->Release();
    if (mem) mem->Release();
    if (!temp_file.empty()) DeleteFileW(temp_file.c_str());
    CoUninitialize();
}

static uint64_t av_create(const AvMemAllocator& m, const AvFileReplacement& f, const AvEventReplacement& e, int32_t nframes, bool autostart) {
    mf_startup();
    auto p = std::make_shared<AvPlayer>();
    p->mem = m; p->file = f; p->ev = e;
    p->num_out_frames = nframes > 0 ? nframes : 2;
    p->auto_start = autostart;
    const uint64_t h = g_av_next.fetch_add(0x10);
    std::lock_guard<std::mutex> lk(g_av_mtx);
    g_avplayers[h] = p;
    return h;
}
static uint64_t SYSV_ABI av_init(const AvInitData* d) {
    if (!d) return 0;
    return av_create(d->memoryReplacement, d->fileReplacement, d->eventReplacement, d->numOutputVideoFrameBuffers, d->autoStart != 0);
}
static int SYSV_ABI av_init_ex(const AvInitDataEx* d, uint64_t* handle) {
    if (!d || !handle) return static_cast<int>(0x806A0001);
    *handle = av_create(d->memoryReplacement, d->fileReplacement, d->eventReplacement, d->numOutputVideoFrameBuffers, d->autoStart != 0);
    return 0;
}
static int SYSV_ABI av_post_init(uint64_t h, const void* data) { (void)data; return av_get(h) ? 0 : static_cast<int>(0x806A0001); }
static int SYSV_ABI av_add_source(uint64_t h, const char* filename) {
    auto p = av_get(h);
    if (!p || !filename) return static_cast<int>(0x806A0001);
    if (p->worker.joinable()) return static_cast<int>(0x806A0004); // une seule source
    // Remplacement de fichiers du jeu : lecture complete en memoire
    if (p->file.open && p->file.readOffset && p->file.size) {
        if (p->file.open(p->file.objectPointer, filename) >= 0) {
            const uint64_t sz = p->file.size(p->file.objectPointer);
            p->source_data.resize(sz);
            uint64_t pos = 0;
            while (pos < sz) {
                const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(sz - pos, 1 << 20));
                const int32_t got = p->file.readOffset(p->file.objectPointer, p->source_data.data() + pos, pos, chunk);
                if (got <= 0) break;
                pos += static_cast<uint64_t>(got);
            }
            p->source_data.resize(pos);
            if (p->file.close) p->file.close(p->file.objectPointer);
        }
        restore_current_tcb_fs();
    }
    if (p->source_data.empty()) p->source_path = vfs_translate_path(filename);
    std::cout << "[AvPlayer] Source : " << filename << "\n";
    p->active = true;
    p->worker = std::thread(av_worker, p);
    return 0;
}
// AddSourceEx(handle, uriType, details{ uri{ name*, length }, reserved, sourceType })
static int SYSV_ABI av_add_source_ex(uint64_t h, int32_t uriType, const void* details) {
    (void)uriType;
    if (!details) return static_cast<int>(0x806A0001);
    const char* name = *static_cast<const char* const*>(details);
    return av_add_source(h, name);
}
static int SYSV_ABI av_stream_count(uint64_t h) {
    auto p = av_get(h);
    if (!p) return static_cast<int>(0x806A0001);
    for (int i = 0; i < 200 && p->active && !p->width && !p->has_audio && !p->ended; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return (p->has_video ? 1 : 0) + (p->has_audio ? 1 : 0);
}
static int SYSV_ABI av_get_stream_info(uint64_t h, uint32_t idx, AvStreamInfo* info) {
    auto p = av_get(h);
    if (!p || !info) return static_cast<int>(0x806A0001);
    std::memset(info, 0, sizeof(*info));
    const bool video = p->has_video && idx == 0;
    info->type = video ? 0 : 1;
    if (video) {
        std::memcpy(info->details, &p->width, 4);
        std::memcpy(info->details + 4, &p->height, 4);
        const float aspect = p->height ? static_cast<float>(p->width) / static_cast<float>(p->height) : 1.0f;
        std::memcpy(info->details + 8, &aspect, 4);
    } else {
        const uint16_t ch = static_cast<uint16_t>(p->channels);
        std::memcpy(info->details, &ch, 2);
        std::memcpy(info->details + 4, &p->sample_rate, 4);
    }
    info->duration = p->duration_ms;
    return 0;
}
static int SYSV_ABI av_enable_stream(uint64_t h, uint32_t idx) { (void)idx; return av_get(h) ? 0 : static_cast<int>(0x806A0001); }
static int SYSV_ABI av_start(uint64_t h) {
    auto p = av_get(h);
    if (!p) return static_cast<int>(0x806A0001);
    p->clock_start = std::chrono::steady_clock::now();
    p->paused = false;
    p->playing = true;
    p->event(AV_EV_PLAY);
    return 0;
}
static int SYSV_ABI av_stop(uint64_t h) {
    auto p = av_get(h);
    if (!p) return static_cast<int>(0x806A0001);
    p->playing = false;
    p->active = false;
    p->event(AV_EV_STOP);
    return 0;
}
static int SYSV_ABI av_pause(uint64_t h) {
    auto p = av_get(h);
    if (!p) return static_cast<int>(0x806A0001);
    p->paused_at_ms = p->now_ms();
    p->paused = true;
    p->event(AV_EV_PAUSE);
    return 0;
}
static int SYSV_ABI av_resume(uint64_t h) {
    auto p = av_get(h);
    if (!p) return static_cast<int>(0x806A0001);
    p->clock_base_ms = p->paused_at_ms;
    p->clock_start = std::chrono::steady_clock::now();
    p->paused = false;
    p->event(AV_EV_PLAY);
    return 0;
}
static int SYSV_ABI av_set_looping(uint64_t h, uint8_t loop) { auto p = av_get(h); if (!p) return static_cast<int>(0x806A0001); p->looping = loop != 0; return 0; }
static int SYSV_ABI av_jump_to_time(uint64_t h, uint64_t ms) { auto p = av_get(h); if (!p) return static_cast<int>(0x806A0001); p->seek_ms = static_cast<int64_t>(ms); return 0; }
static uint64_t SYSV_ABI av_current_time(uint64_t h) { auto p = av_get(h); return p ? p->now_ms() : 0; }
static int SYSV_ABI av_is_active(uint64_t h) {
    auto p = av_get(h);
    if (!p) return 0;
    if (p->ended) {
        std::lock_guard<std::mutex> lk(p->mtx);
        if (p->vq.empty() && p->aq.empty()) {
            if (p->active.exchange(false)) p->event(AV_EV_STOP);
            return 0;
        }
    }
    return p->active ? 1 : 0;
}
static int SYSV_ABI av_ok_handle(uint64_t h) { return av_get(h) ? 0 : static_cast<int>(0x806A0001); }
static int SYSV_ABI av_set_log_callback(void* fn, void* user) { (void)fn; (void)user; return 0; }

// Trame video dont l'horodatage est atteint -> copie dans un tampon de sortie du jeu
static bool av_take_video(const std::shared_ptr<AvPlayer>& p, uint8_t*& out, uint64_t& ts) {
    if (!p->playing) return false;
    std::lock_guard<std::mutex> lk(p->mtx);
    if (p->vq.empty()) return false;
    const uint64_t now = p->now_ms();
    if (p->vq.front().ts_ms > now + 5 && p->last_video_ts) return false;
    AvVideoFrame f = std::move(p->vq.front());
    p->vq.pop_front();
    while (!p->vq.empty() && p->vq.front().ts_ms <= now) { f = std::move(p->vq.front()); p->vq.pop_front(); } // rattrapage
    p->cv.notify_all();
    const uint32_t need = static_cast<uint32_t>(f.data.size());
    if (p->out_frames.empty() || p->out_size < need) {
        p->out_frames.clear();
        for (int i = 0; i < p->num_out_frames; ++i) {
            void* m = p->mem.allocateTexture ? p->mem.allocateTexture(p->mem.objectPointer, 0x100, need) : nullptr;
            if (!m) m = std::malloc(need);
            p->out_frames.push_back(static_cast<uint8_t*>(m));
        }
        p->out_size = need;
        restore_current_tcb_fs();
    }
    out = p->out_frames[p->out_idx++ % p->out_frames.size()];
    std::memcpy(out, f.data.data(), need);
    ts = f.ts_ms;
    p->last_video_ts = ts;
    return true;
}
static int SYSV_ABI av_get_video_data(uint64_t h, AvFrameInfo* info) {
    auto p = av_get(h);
    if (!p || !info) return 0;
    uint8_t* d = nullptr; uint64_t ts = 0;
    if (!av_take_video(p, d, ts)) return 0;
    std::memset(info, 0, sizeof(*info));
    info->pData = d;
    info->timeStamp = ts;
    std::memcpy(info->details, &p->width, 4);
    std::memcpy(info->details + 4, &p->height, 4);
    const float aspect = p->height ? static_cast<float>(p->width) / static_cast<float>(p->height) : 1.0f;
    std::memcpy(info->details + 8, &aspect, 4);
    return 1;
}
static int SYSV_ABI av_get_video_data_ex(uint64_t h, AvFrameInfoEx* info) {
    auto p = av_get(h);
    if (!p || !info) return 0;
    uint8_t* d = nullptr; uint64_t ts = 0;
    if (!av_take_video(p, d, ts)) return 0;
    std::memset(info, 0, sizeof(*info));
    info->pData = d;
    info->timeStamp = ts;
    info->width = p->width;
    info->height = p->height;
    info->aspect = p->height ? static_cast<float>(p->width) / static_cast<float>(p->height) : 1.0f;
    info->framerate = p->fps;
    info->cropRight = p->pitch - p->width;
    info->pitch = p->pitch;
    info->lumaBits = 8; info->chromaBits = 8;
    return 1;
}
static int SYSV_ABI av_get_audio_data(uint64_t h, AvFrameInfo* info) {
    auto p = av_get(h);
    if (!p || !info || !p->playing || p->paused) return 0;
    std::lock_guard<std::mutex> lk(p->mtx);
    if (p->aq.empty()) return 0;
    AvAudioFrame f = std::move(p->aq.front());
    p->aq.pop_front();
    p->cv.notify_all();
    p->audio_out = std::move(f.pcm);
    std::memset(info, 0, sizeof(*info));
    info->pData = reinterpret_cast<uint8_t*>(p->audio_out.data());
    info->timeStamp = f.ts_ms;
    const uint16_t ch = static_cast<uint16_t>(p->channels);
    const uint32_t bytes = static_cast<uint32_t>(p->audio_out.size() * 2);
    std::memcpy(info->details, &ch, 2);
    std::memcpy(info->details + 4, &p->sample_rate, 4);
    std::memcpy(info->details + 8, &bytes, 4);
    return 1;
}
static int SYSV_ABI av_close(uint64_t h) {
    std::shared_ptr<AvPlayer> p;
    {
        std::lock_guard<std::mutex> lk(g_av_mtx);
        auto it = g_avplayers.find(h);
        if (it == g_avplayers.end()) return static_cast<int>(0x806A0001);
        p = it->second;
        g_avplayers.erase(it);
    }
    p->quit = true;
    p->cv.notify_all();
    if (p->worker.joinable()) p->worker.join();
    for (uint8_t* m : p->out_frames) {
        if (p->mem.deallocateTexture) p->mem.deallocateTexture(p->mem.objectPointer, m);
        else std::free(m);
    }
    restore_current_tcb_fs();
    return 0;
}
#endif // _WIN32

// =========================================================================
// Enregistrement
// =========================================================================
void register_sce_media_ext(SyscallManager& mgr) {
    REG_HLE("sceVideodec2QueryComputeMemoryInfo", v2_query_compute_memory);
    REG_HLE("sceVideodec2AllocateComputeQueue", v2_allocate_compute_queue);
    REG_HLE("sceVideodec2ReleaseComputeQueue", v2_release_compute_queue);
    REG_HLE("sceVideodec2QueryDecoderMemoryInfo", v2_query_decoder_memory);
    REG_HLE("sceVideodec2CreateDecoder", v2_create_decoder);
    REG_HLE("sceVideodec2DeleteDecoder", v2_delete_decoder);
    REG_HLE("sceVideodec2Decode", v2_decode);
    REG_HLE("sceVideodec2Flush", v2_flush);
    REG_HLE("sceVideodec2Reset", v2_reset);
#ifdef _WIN32
    REG_HLE("scePngDecQueryMemorySize", png_query_memory_size);
    REG_HLE("scePngDecCreate", png_create);
    REG_HLE("scePngDecDelete", png_delete);
    REG_HLE("scePngDecParseHeader", png_parse_header);
    REG_HLE("scePngDecDecode", png_decode);
    REG_HLE("sceAvPlayerInit", av_init);
    REG_HLE("sceAvPlayerInitEx", av_init_ex);
    REG_HLE("sceAvPlayerPostInit", av_post_init);
    REG_HLE("sceAvPlayerAddSource", av_add_source);
    REG_HLE("sceAvPlayerAddSourceEx", av_add_source_ex);
    REG_HLE("sceAvPlayerStreamCount", av_stream_count);
    REG_HLE("sceAvPlayerGetStreamInfo", av_get_stream_info);
    REG_HLE("sceAvPlayerEnableStream", av_enable_stream);
    REG_HLE("sceAvPlayerDisableStream", av_enable_stream);
    REG_HLE("sceAvPlayerChangeStream", av_enable_stream);
    REG_HLE("sceAvPlayerStart", av_start);
    REG_HLE("sceAvPlayerStop", av_stop);
    REG_HLE("sceAvPlayerPause", av_pause);
    REG_HLE("sceAvPlayerResume", av_resume);
    REG_HLE("sceAvPlayerSetLooping", av_set_looping);
    REG_HLE("sceAvPlayerJumpToTime", av_jump_to_time);
    REG_HLE("sceAvPlayerCurrentTime", av_current_time);
    REG_HLE("sceAvPlayerIsActive", av_is_active);
    REG_HLE("sceAvPlayerSetTrickSpeed", av_ok_handle);
    REG_HLE("sceAvPlayerSetAvSyncMode", av_ok_handle);
    REG_HLE("sceAvPlayerSetLogCallback", av_set_log_callback);
    REG_HLE("sceAvPlayerGetVideoData", av_get_video_data);
    REG_HLE("sceAvPlayerGetVideoDataEx", av_get_video_data_ex);
    REG_HLE("sceAvPlayerGetAudioData", av_get_audio_data);
    REG_HLE("sceAvPlayerClose", av_close);
#endif
}

} // namespace Kernel
