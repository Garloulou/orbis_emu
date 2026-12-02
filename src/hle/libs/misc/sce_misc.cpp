// =========================================================================
// Stubs generiques et petites librairies (Mouse, RemotePlay, SocialScreen)
// =========================================================================

#include "hle/hle_internal.h"
#include <zlib.h>
#include <unordered_map>

namespace Kernel {

namespace {
struct ZlibJobResult {
    int32_t  status = 0;
    uint32_t out_size = 0;
};
std::mutex g_zlib_mtx;
std::unordered_map<uint64_t, ZlibJobResult> g_zlib_jobs;
std::atomic<uint64_t> g_zlib_next_handle{1};

static int zlib_inflate_with_wbits(const void* src, uint32_t src_sz, void* dst, uint32_t dst_sz,
                                   int wbits, uint32_t& out_written) {
    z_stream zs{};
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<void*>(src));
    zs.avail_in = src_sz;
    zs.next_out = static_cast<Bytef*>(dst);
    zs.avail_out = dst_sz;
    if (inflateInit2(&zs, wbits) != Z_OK) return -1;
    int rc = inflate(&zs, Z_FINISH);
    out_written = static_cast<uint32_t>(zs.total_out);
    inflateEnd(&zs);
    return (rc == Z_STREAM_END || rc == Z_OK) ? 0 : rc;
}
} // namespace

static int SYSV_ABI hle_sceZlibInitialize(const void* pAddr, size_t size, int32_t priority, const void* pParam) {
    (void)pAddr; (void)size; (void)priority; (void)pParam;
    return 0;
}

static int SYSV_ABI hle_sceZlibFinalize() {
    std::lock_guard<std::mutex> lk(g_zlib_mtx);
    g_zlib_jobs.clear();
    return 0;
}

static int SYSV_ABI hle_sceZlibInflate(const void* pSrc, uint32_t uiSrcSize,
                                       void* pDst, uint32_t uiDstSize, uint64_t* pHandle) {
    if (!pSrc || !pDst || !uiSrcSize || !uiDstSize) {
        return static_cast<int>(0x81120001); // SCE_ZLIB_ERROR_INVALID_PARAM
    }
    uint32_t out_sz = 0;
    int rc = zlib_inflate_with_wbits(pSrc, uiSrcSize, pDst, uiDstSize, MAX_WBITS + 32, out_sz);
    if (rc != 0) {
        // Fallback to raw deflate if stream has no zlib/gzip header
        out_sz = 0;
        rc = zlib_inflate_with_wbits(pSrc, uiSrcSize, pDst, uiDstSize, -MAX_WBITS, out_sz);
    }
    const uint64_t h = g_zlib_next_handle.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_zlib_mtx);
        g_zlib_jobs[h] = ZlibJobResult{ (rc == 0) ? 0 : static_cast<int32_t>(0x81120002), out_sz };
    }
    if (pHandle) *pHandle = h;
    return (rc == 0) ? 0 : static_cast<int>(0x81120002);
}

static int SYSV_ABI hle_sceZlibWaitForDone(uint64_t handle, uint32_t* pTimeout) {
    (void)handle; (void)pTimeout;
    return 0;
}

static int SYSV_ABI hle_sceZlibGetResult(uint64_t handle, uint32_t* pDstSize, int32_t* pStatus) {
    ZlibJobResult res{};
    {
        std::lock_guard<std::mutex> lk(g_zlib_mtx);
        auto it = g_zlib_jobs.find(handle);
        if (it != g_zlib_jobs.end()) {
            res = it->second;
            g_zlib_jobs.erase(it);
        }
    }
    if (pDstSize) *pDstSize = res.out_size;
    if (pStatus)  *pStatus  = res.status;
    return 0;
}

int SYSV_ABI hle_sceCommonStubZero() { return 0; }
int SYSV_ABI hle_sceCommonStubMinusOne() { return -1; }

// Certains jeux (ex: JoJo Eyes of Heaven) font une assertion (int 0x42) si sceMouseOpen < 0.
static int SYSV_ABI hle_sceMouseOpen(int32_t userId, int32_t type, int32_t index, const void* pParam) {
    (void)userId; (void)type; (void)index; (void)pParam;
    return 0x180;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_misc(SyscallManager& mgr) {
    // Capture / partage / streaming : fonctionnalites systeme sans effet dans l'emulateur
    for (const char* n : {"sceScreenShotEnable", "sceScreenShotDisable", "sceScreenShotSetOverlayImage",
                          "sceScreenShotSetParam", "sceVideoRecordingSetInfo", "sceVideoRecordingQueryMemSize",
                          "sceSharePlayInitialize", "sceSharePlaySetProhibition", "sceSharePlayTerminate",
                          "sceGameLiveStreamingInitialize", "sceGameLiveStreamingTerminate",
                          "sceGameLiveStreamingEnableLiveStreaming", "sceGameLiveStreamingPermitServerSideRecording",
                          "sceGameLiveStreamingPermitLiveStreaming", "sceGameLiveStreamingSetMaxBitrate"}) {
        REG_HLE(n, hle_sceCommonStubZero);
    }
    REG_HLE("sceMouseInit", hle_sceCommonStubZero);
    REG_HLE("sceMouseOpen", hle_sceMouseOpen);
    REG_HLE("sceMouseClose", hle_sceCommonStubZero);
    REG_HLE("sceMouseRead", hle_sceCommonStubZero);
    REG_HLE("sceRemoteplayInitialize", hle_sceCommonStubZero);
    REG_HLE("sceSocialScreenInitialize", hle_sceCommonStubZero);
    REG_HLE("sceSocialScreenTerminate", hle_sceCommonStubZero);

    // libSceZlib
    REG_HLE("sceZlibInitialize", hle_sceZlibInitialize);
    REG_HLE("sceZlibFinalize", hle_sceZlibFinalize);
    REG_HLE("sceZlibInflate", hle_sceZlibInflate);
    REG_HLE("sceZlibWaitForDone", hle_sceZlibWaitForDone);
    REG_HLE("sceZlibGetResult", hle_sceZlibGetResult);
    mgr.register_symbol("sceZlibInitialize",  Loader::decode_ps4_b64_nid("m1YErdIXCp4"), reinterpret_cast<uintptr_t>(&hle_sceZlibInitialize));
    mgr.register_symbol("sceZlibFinalize",    Loader::decode_ps4_b64_nid("6na+Sa-B83w"), reinterpret_cast<uintptr_t>(&hle_sceZlibFinalize));
    mgr.register_symbol("sceZlibInflate",     Loader::decode_ps4_b64_nid("TLar1HULv1Q"), reinterpret_cast<uintptr_t>(&hle_sceZlibInflate));
    mgr.register_symbol("sceZlibWaitForDone", Loader::decode_ps4_b64_nid("uB8VlDD4e0s"), reinterpret_cast<uintptr_t>(&hle_sceZlibWaitForDone));
    mgr.register_symbol("sceZlibGetResult",   Loader::decode_ps4_b64_nid("2eDcGHC0YaM"), reinterpret_cast<uintptr_t>(&hle_sceZlibGetResult));
}

} // namespace Kernel
