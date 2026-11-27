// =========================================================================
// Stubs generiques et petites librairies (Mouse, RemotePlay, SocialScreen)
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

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
}

} // namespace Kernel
