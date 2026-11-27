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
// Hors ligne : le compte n'est pas connecte au PSN (le jeu passe en mode local)
static int SYSV_ABI hle_sceNpGetNpId(int32_t userId, void* npId) {
    (void)userId;
    if (npId) std::memset(npId, 0, 36);
    return static_cast<int>(0x80550006); // SCE_NP_ERROR_SIGNED_OUT
}

// SceNpOnlineId fait 20 octets (data[16] + term + dummy[3]) et non 36 : ne pas ecraser le canary pile !
static int SYSV_ABI hle_sceNpGetOnlineId(int32_t userId, void* onlineId) {
    (void)userId;
    if (onlineId) std::memset(onlineId, 0, 20);
    return static_cast<int>(0x80550006); // SCE_NP_ERROR_SIGNED_OUT
}

static int SYSV_ABI hle_sceNpGetState(int32_t userId, int32_t* state) {
    (void)userId;
    if (state) *state = 1; // SCE_NP_STATE_SIGNED_OUT
    return 0;
}

static int SYSV_ABI hle_sceNpCreateAsyncRequest(const void* param) {
    (void)param;
    static std::atomic<int32_t> s_req_id{1};
    return s_req_id.fetch_add(1, std::memory_order_relaxed);
}

static int SYSV_ABI hle_sceNpPollAsync(int32_t reqId, int32_t* result) {
    (void)reqId;
    if (result) *result = static_cast<int32_t>(0x80550006); // SCE_NP_ERROR_SIGNED_OUT
    return 0; // 0 = requete terminee (1 = en cours sur PS4)
}

static int SYSV_ABI hle_sceNpCheckNpAvailability(int32_t reqId, const void* onlineId, const void* option) {
    (void)reqId; (void)onlineId; (void)option;
    return 0;
}

static int SYSV_ABI hle_sceNpCheckNpAvailabilityA(int32_t reqId, int32_t userId) {
    (void)reqId; (void)userId;
    return 0;
}

void register_sce_np(SyscallManager& mgr) {
    REG_HLE("sceNpGetNpId", hle_sceNpGetNpId);
    REG_HLE("sceNpGetState", hle_sceNpGetState);
    REG_HLE("sceNpCreateAsyncRequest", hle_sceNpCreateAsyncRequest);
    REG_HLE("sceNpDeleteRequest", hle_sceCommonStubZero);
    REG_HLE("sceNpAbortRequest", hle_sceCommonStubZero);
    REG_HLE("sceNpPollAsync", hle_sceNpPollAsync);
    REG_HLE("sceNpCheckNpAvailability", hle_sceNpCheckNpAvailability);
    REG_HLE("sceNpCheckNpAvailabilityA", hle_sceNpCheckNpAvailabilityA);
    REG_HLE("sceNpCheckPlus", hle_sceCommonStubZero);
    REG_HLE("sceNpNotifyPlusFeature", hle_sceCommonStubZero);
    REG_HLE("sceNpSetNpTitleId", hle_sceCommonStubZero);
    REG_HLE("sceNpSetContentRestriction", hle_sceCommonStubZero);
    REG_HLE("sceNpRegisterStateCallbackA", hle_sceCommonStubZero);
    REG_HLE("sceNpRegisterStateCallback", hle_sceCommonStubZero);
    REG_HLE("sceNpGetOnlineId", hle_sceNpGetOnlineId);
    REG_HLE("sceNpWebApiTerminate", hle_sceCommonStubZero);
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
