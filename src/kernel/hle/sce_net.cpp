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
    // Reseau local "connecte" (IP obtenue) : certains jeux (P.T.) attendent 10 s sinon.
    if (state) *state = 3; // SCE_NET_CTL_STATE_IPOBTAINED
    return 0;
}
// SceNetCtlInfo : union ; adresses IP en chaine de 16 caracteres
static int SYSV_ABI hle_sceNetCtlGetInfo(int code, void* info) {
    if (!info) return -0x7FFE3FFF;
    std::memset(info, 0, 64);
    char* s = static_cast<char*>(info);
    switch (code) {
        case 1: *static_cast<uint32_t*>(info) = 0; break;          // DEVICE : filaire
        case 2: { const uint8_t mac[6] = {0x00, 0x04, 0x1F, 0x12, 0x34, 0x56}; std::memcpy(info, mac, 6); break; }
        case 3: *static_cast<uint32_t*>(info) = 1500; break;       // MTU
        case 4: *static_cast<uint32_t*>(info) = 1; break;          // LINK : connecte
        case 11: std::strcpy(s, "localhost"); break;               // DHCP_HOSTNAME / IP_CONFIG
        case 14: std::strcpy(s, "127.0.0.1"); break;               // IP_ADDRESS
        case 15: std::strcpy(s, "255.0.0.0"); break;               // NETMASK
        case 16: std::strcpy(s, "127.0.0.1"); break;               // DEFAULT_ROUTE
        case 17: case 18: std::strcpy(s, "127.0.0.1"); break;      // DNS
        default: break;
    }
    return 0;
}
static int SYSV_ABI hle_sceNetInetPton(int af, const char* src, void* dst) {
    if (!src || !dst) return 0;
    if (af != 2) return -1;
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (std::sscanf(src, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return 0;
    const uint8_t bytes[4] = {static_cast<uint8_t>(a), static_cast<uint8_t>(b), static_cast<uint8_t>(c), static_cast<uint8_t>(d)};
    std::memcpy(dst, bytes, 4);
    return 1;
}
static uint32_t SYSV_ABI hle_sceNetNtohl(uint32_t x) {
    return ((x & 0xFF) << 24) | ((x & 0xFF00) << 8) | ((x & 0xFF0000) >> 8) | ((x >> 24) & 0xFF);
}

static int SYSV_ABI hle_socket_stub_error() {
    return -1;
}

static int SYSV_ABI hle_sceNetSocket(const char* name, int domain, int type, int protocol) {
    (void)name; (void)domain; (void)type; (void)protocol;
    static std::atomic<int> s_sock{1000};
    return s_sock.fetch_add(1, std::memory_order_relaxed);
}

static int SYSV_ABI hle_sceNetRecvStub(int s, void* buf, size_t len, int flags) {
    (void)s; (void)buf; (void)len; (void)flags;
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
    *hle_sceNetErrnoLoc() = 35; // SCE_NET_EAGAIN
    return -0x7FBEFEDD; // SCE_NET_ERROR_EWOULDBLOCK (0x80410123)
}

static int SYSV_ABI hle_sceNetRecvfromStub(int s, void* buf, size_t len, int flags, void* addr, uint32_t* addrlen) {
    (void)addr; (void)addrlen;
    return hle_sceNetRecvStub(s, buf, len, flags);
}

static int SYSV_ABI hle_sceVoiceQoSInit(void* mem, uint32_t mem_size, uint32_t flags) {
    (void)mem; (void)mem_size; (void)flags;
    return 0;
}

static int SYSV_ABI hle_sceVoiceQoSCreateLocalEndpoint(int32_t* out_id, uint32_t max_bytes, uint32_t flags) {
    (void)max_bytes; (void)flags;
    static int32_t next_ep = 1;
    if (out_id) *out_id = next_ep++;
    return 0;
}

static int SYSV_ABI hle_sceVoiceQoSCreateRemoteEndpoint(int32_t* out_id, uint32_t max_bytes, uint32_t flags) {
    (void)max_bytes; (void)flags;
    static int32_t next_rem = 100;
    if (out_id) *out_id = next_rem++;
    return 0;
}

static int SYSV_ABI hle_sceVoiceQoSReadPacket(int32_t ep_id, void* buf, uint32_t* size) {
    (void)ep_id; (void)buf;
    if (size) *size = 0;
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
static int SYSV_ABI hle_sceHttpInit(int32_t netMemId, int32_t sslCtxId, size_t poolSize) {
    (void)netMemId; (void)sslCtxId; (void)poolSize;
    return 1;
}
static int SYSV_ABI hle_sceSslInit(size_t poolSize) {
    (void)poolSize;
    return 1;
}

void register_sce_net(SyscallManager& mgr) {
    REG_HLE("socket", hle_socket_stub_error);
    REG_HLE("sceNetSocket", hle_sceNetSocket);
    REG_HLE("sceNetSocketClose", hle_sceCommonStubZero);
    REG_HLE("sceNetBind", hle_sceCommonStubZero);
    REG_HLE("sceNetConnect", hle_socket_stub_error);
    REG_HLE("sceNetListen", hle_socket_stub_error);
    REG_HLE("sceNetAccept", hle_socket_stub_error);
    REG_HLE("sceNetSetsockopt", hle_sceCommonStubZero);
    REG_HLE("sceNetGetsockopt", hle_sceCommonStubZero);
    REG_HLE("sceNetSend", hle_socket_stub_error);
    REG_HLE("sceNetSendto", hle_socket_stub_error);
    REG_HLE("sceNetRecv", hle_sceNetRecvStub);
    REG_HLE("sceNetRecvfrom", hle_sceNetRecvfromStub);
    REG_HLE("sceNetEpollCreate", hle_socket_stub_error);
    REG_HLE("sceNetInit", hle_sceCommonStubZero);
    REG_HLE("sceNetTerm", hle_sceCommonStubZero);
    REG_HLE("sceNetPoolCreate", hle_sceNetPoolCreate);
    REG_HLE("sceNetPoolDestroy", hle_sceCommonStubZero);
    REG_HLE("sceNetResolverCreate", hle_sceNetResolverCreate);
    REG_HLE("sceNetResolverDestroy", hle_sceCommonStubZero);
    REG_HLE("sceNetErrnoLoc", hle_sceNetErrnoLoc);
    REG_HLE("sceNetHtonl", hle_sceNetHtonl);
    REG_HLE("sceVoiceQoSInit", hle_sceVoiceQoSInit);
    REG_HLE("sceVoiceQoSCreateLocalEndpoint", hle_sceVoiceQoSCreateLocalEndpoint);
    REG_HLE("sceVoiceQoSCreateRemoteEndpoint", hle_sceVoiceQoSCreateRemoteEndpoint);
    REG_HLE("sceVoiceQoSDeleteRemoteEndpoint", hle_sceCommonStubZero);
    REG_HLE("sceVoiceQoSConnect", hle_sceCommonStubZero);
    REG_HLE("sceVoiceQoSDisconnect", hle_sceCommonStubZero);
    REG_HLE("sceVoiceQoSReadPacket", hle_sceVoiceQoSReadPacket);
    REG_HLE("sceVoiceQoSWritePacket", hle_sceCommonStubZero);
    REG_HLE("sceNetHtons", hle_sceNetHtons);
    REG_HLE("sceNetNtohs", hle_sceNetHtons);
    REG_HLE("sceNetCtlInit", hle_sceCommonStubZero);
    REG_HLE("sceNetCtlGetState", hle_sceNetCtlGetState);
    REG_HLE("sceNetNtohl", hle_sceNetNtohl);
    REG_HLE("sceNetCtlGetInfo", hle_sceNetCtlGetInfo);
    REG_HLE("sceNetInetPton", hle_sceNetInetPton);
    REG_HLE("sceHttpInit", hle_sceHttpInit);
    REG_HLE("sceHttpTerm", hle_sceCommonStubZero);
    REG_HLE("sceSslInit", hle_sceSslInit);
    REG_HLE("sceSslTerm", hle_sceCommonStubZero);
}

} // namespace Kernel
