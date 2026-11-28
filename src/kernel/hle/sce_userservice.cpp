// =========================================================================
// libSceUserService : utilisateurs connectes
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_sceUserServiceInitialize(void* params) {
    (void)params;
    std::cout << "[HLE - sceUserServiceInitialize] Service utilisateur initialise.\n";
    return 0;
}
static int SYSV_ABI hle_sceUserServiceTerminate() { return 0; }
static int SYSV_ABI hle_sceUserServiceGetInitialUser(int32_t* outUserId) {
    if (!outUserId) {
        HLE_ERR("UserService", "sceUserServiceGetInitialUser outUserId == nullptr");
        return static_cast<int>(0x80960002);
    }
    *outUserId = 0x10000001;
    std::cout << "[HLE - sceUserServiceGetInitialUser] ID utilisateur initial (0x10000001).\n";
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetForegroundUser(int32_t* outUserId) {
    if (!outUserId) return static_cast<int>(0x80960002); // SCE_USER_SERVICE_ERROR_INVALID_ARGUMENT
    *outUserId = 0x10000001;
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetLoginUserIdList(int32_t* userIdList) {
    if (!userIdList) return static_cast<int>(0x80960002);
    userIdList[0] = 0x10000001;
    userIdList[1] = -1;
    userIdList[2] = -1;
    userIdList[3] = -1;
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetUserName(int32_t userId, char* userName, size_t size) {
    (void)userId;
    if (!userName || size == 0) return static_cast<int>(0x80960002);
    std::strncpy(userName, "OrbisPlayer", size - 1);
    userName[size - 1] = '\0';
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetUserColor(int32_t userId, int32_t* color) {
    (void)userId;
    if (!color) return static_cast<int>(0x80960002);
    *color = 0; // Blue
    return 0;
}
static int SYSV_ABI hle_sceUserServiceGetEvent(void* ev) {
    if (!ev) return static_cast<int>(0x80960002);
    static std::atomic<bool> s_sent_login{false};
    if (!s_sent_login.exchange(true)) {
        uint32_t* p = reinterpret_cast<uint32_t*>(ev);
        p[0] = 0;          // SCE_USER_SERVICE_EVENT_TYPE_LOGIN
        p[1] = 0x10000001; // Initial user ID
        return 0; // SCE_OK
    }
    std::memset(ev, 0, 8);
    return -0x7F69FFF9; // SCE_USER_SERVICE_ERROR_NO_EVENT (0x80960007)
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
static int SYSV_ABI hle_sceUserServiceInitialize2(int32_t threadPriority, uint64_t cpuAffinityMask) {
    (void)threadPriority; (void)cpuAffinityMask;
    return 0;
}

void register_sce_userservice(SyscallManager& mgr) {
    REG_HLE("sceUserServiceInitialize2", hle_sceUserServiceInitialize2);
    REG_HLE("sceUserServiceInitialize", hle_sceUserServiceInitialize);
    REG_HLE("sceUserServiceTerminate", hle_sceUserServiceTerminate);
    REG_HLE("sceUserServiceGetInitialUser", hle_sceUserServiceGetInitialUser);
    REG_HLE("sceUserServiceGetLoginUserIdList", hle_sceUserServiceGetLoginUserIdList);
    REG_HLE("sceUserServiceGetUserName", hle_sceUserServiceGetUserName);
    REG_HLE("sceUserServiceGetUserColor", hle_sceUserServiceGetUserColor);
    REG_HLE("sceUserServiceGetEvent", hle_sceUserServiceGetEvent);
    REG_HLE("sceUserServiceGetForegroundUser", hle_sceUserServiceGetForegroundUser);
}

} // namespace Kernel
