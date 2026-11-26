// =========================================================================
// Stubs generiques et petites librairies (Mouse, RemotePlay, SocialScreen)
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

int SYSV_ABI hle_sceCommonStubZero() { return 0; }
int SYSV_ABI hle_sceCommonStubMinusOne() { return -1; }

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
    REG_HLE("sceMouseOpen", hle_sceCommonStubMinusOne);
    REG_HLE("sceMouseClose", hle_sceCommonStubZero);
    REG_HLE("sceMouseRead", hle_sceCommonStubZero);
    REG_HLE("sceRemoteplayInitialize", hle_sceCommonStubZero);
    REG_HLE("sceSocialScreenInitialize", hle_sceCommonStubZero);
    REG_HLE("sceSocialScreenTerminate", hle_sceCommonStubZero);
}

} // namespace Kernel
