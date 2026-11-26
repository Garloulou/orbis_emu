// =========================================================================
// libSceNet / NetCtl / Http / Ssl (stubs hors-ligne)
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_sceNetPoolCreate(const char* name, int size, int flags) {
    (void)name; (void)size; (void)flags; return 1;
}
static int SYSV_ABI hle_sceNetResolverCreate(const char* name, int memid, int flags) {
    (void)name; (void)memid; (void)flags; return 1;
}
static int* SYSV_ABI hle_sceNetErrnoLoc() {
    static thread_local int net_errno = 0;
    return &net_errno;
}
static uint32_t SYSV_ABI hle_sceNetHtonl(uint32_t x) {
    return ((x & 0xFF) << 24) | ((x & 0xFF00) << 8) | ((x & 0xFF0000) >> 8) | ((x >> 24) & 0xFF);
}
static uint16_t SYSV_ABI hle_sceNetHtons(uint16_t x) {
    return static_cast<uint16_t>(((x & 0xFF) << 8) | ((x >> 8) & 0xFF));
}

static int SYSV_ABI hle_sceNetCtlGetState(int32_t* state) {
    if (state) *state = 0; // SCE_NET_CTL_STATE_DISCONNECTED
    return 0;
}
static uint32_t SYSV_ABI hle_sceNetNtohl(uint32_t x) {
    return ((x & 0xFF) << 24) | ((x & 0xFF00) << 8) | ((x & 0xFF0000) >> 8) | ((x >> 24) & 0xFF);
}

static int SYSV_ABI hle_socket_stub_error() {
    return -1;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_net(SyscallManager& mgr) {
    REG_HLE("socket", hle_socket_stub_error);
    REG_HLE("sceNetSocket", hle_socket_stub_error);
    REG_HLE("sceNetEpollCreate", hle_socket_stub_error);
    REG_HLE("sceNetInit", hle_sceCommonStubZero);
    REG_HLE("sceNetTerm", hle_sceCommonStubZero);
    REG_HLE("sceNetPoolCreate", hle_sceNetPoolCreate);
    REG_HLE("sceNetPoolDestroy", hle_sceCommonStubZero);
    REG_HLE("sceNetResolverCreate", hle_sceNetResolverCreate);
    REG_HLE("sceNetResolverDestroy", hle_sceCommonStubZero);
    REG_HLE("sceNetErrnoLoc", hle_sceNetErrnoLoc);
    REG_HLE("sceNetHtonl", hle_sceNetHtonl);
    REG_HLE("sceNetHtons", hle_sceNetHtons);
    REG_HLE("sceNetNtohs", hle_sceNetHtons);
    REG_HLE("sceNetCtlInit", hle_sceCommonStubZero);
    REG_HLE("sceNetCtlGetState", hle_sceNetCtlGetState);
    REG_HLE("sceNetNtohl", hle_sceNetNtohl);
    REG_HLE("sceNetCtlGetInfo", hle_sceCommonStubMinusOne);
    REG_HLE("sceHttpInit", hle_sceCommonStubZero);
    REG_HLE("sceHttpTerm", hle_sceCommonStubZero);
    REG_HLE("sceSslInit", hle_sceCommonStubZero);
    REG_HLE("sceSslTerm", hle_sceCommonStubZero);
}

} // namespace Kernel
