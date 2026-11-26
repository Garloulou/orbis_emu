// =========================================================================
// libSceHmd / Camera / Move / VrTracker (non connectes)
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_sceCameraIsAttached(int32_t index) { (void)index; return 0; }
static int SYSV_ABI hle_sceHmdErrorNotConnected() { return -0x7F07FFFB; }

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_vr(SyscallManager& mgr) {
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
}

} // namespace Kernel
