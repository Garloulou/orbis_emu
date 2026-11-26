// =========================================================================
// libSceNp* : trophees et services PSN (stubs)
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_sceNpTrophyCreateContext(int32_t* context, int32_t userId, uint32_t serviceLabel, uint64_t options) {
    (void)userId; (void)serviceLabel; (void)options;
    if (context) *context = 1;
    return 0;
}

static int SYSV_ABI hle_sceNpTrophyCreateHandle(int32_t* handle) {
    if (handle) *handle = 1;
    return 0;
}

static int SYSV_ABI hle_sceNpTrophyGetTrophyUnlockState(int32_t context, int32_t handle, uint32_t* flags, uint32_t* count) {
    (void)context; (void)handle;
    if (flags) std::memset(flags, 0, 16); // SceNpTrophyFlagArray = uint32_t[4]
    if (count) *count = 0;
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_np(SyscallManager& mgr) {
    REG_HLE("sceNpTrophyCreateContext", hle_sceNpTrophyCreateContext);
    REG_HLE("sceNpTrophyDestroyContext", hle_sceCommonStubZero);
    REG_HLE("sceNpTrophyCreateHandle", hle_sceNpTrophyCreateHandle);
    REG_HLE("sceNpTrophyDestroyHandle", hle_sceCommonStubZero);
    REG_HLE("sceNpTrophyRegisterContext", hle_sceCommonStubZero);
    REG_HLE("sceNpTrophyUnlockTrophy", hle_sceCommonStubZero);
    REG_HLE("sceNpTrophyGetTrophyUnlockState", hle_sceNpTrophyGetTrophyUnlockState);
    REG_HLE("sceNpManagerIntInitialize", hle_sceCommonStubZero);
    REG_HLE("sceNpCheckCallback", hle_sceCommonStubZero);
    REG_HLE("sceNpWebApiInitialize", hle_sceCommonStubZero);
}

} // namespace Kernel
