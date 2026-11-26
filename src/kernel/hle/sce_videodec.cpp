// =========================================================================
// libSceVideodec : decodeur video H.264
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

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

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_videodec(SyscallManager& mgr) {
    REG_HLE("sceVideodecQueryResourceInfo", hle_sceVideodecQueryResourceInfo);
    REG_HLE("sceVideodecCreateDecoder", hle_sceVideodecCreateDecoder);
    REG_HLE("sceVideodecDeleteDecoder", hle_sceVideodecDeleteDecoder);
    REG_HLE("sceVideodecDecode", hle_sceVideodecDecode);
    REG_HLE("sceVideodecFlush", hle_sceVideodecFlush);
    REG_HLE("sceVideodecReset", hle_sceVideodecReset);
}

} // namespace Kernel
