// =========================================================================
// libScePad : manette DualShock 4
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_scePadInit() {
    std::cout << "[HLE - scePadInit] DualShock 4 initialise.\n";
    return 0;
}
static bool g_pad_opened = false;

static int SYSV_ABI hle_scePadOpen(int32_t userId, int32_t type, int32_t index, const void* pParam) {
    (void)userId; (void)type; (void)pParam;
    if (index > 0) {
        return static_cast<int>(0x80920007); // SCE_PAD_ERROR_DEVICE_NOT_CONNECTED
    }
    // Beaucoup de jeux (Unity/Mono) ouvrent la manette plusieurs fois : on renvoie le meme
    // handle au lieu d'une erreur ALREADY_OPENED qui laissait le jeu sans controle.
    if (g_pad_opened) {
        return 0x100;
    }
    g_pad_opened = true;
    std::cout << "[HLE - scePadOpen] Manette ouverte (handle=0x100).\n";
    return 0x100;
}

static int SYSV_ABI hle_scePadClose(int32_t handle) {
    (void)handle;
    g_pad_opened = false;
    return 0;
}

static void write_safe_ps4_pad_data(ScePadData* guest_pData, const ScePadData& host_pad) {
    // Taille stricte sur SDK 0x1000051 : 112 octets (0x70) pour proteger le stack canary
    constexpr size_t SAFE_PAD_DATA_SIZE = 0x70;
    std::memset(guest_pData, 0, SAFE_PAD_DATA_SIZE);

    auto* dst = reinterpret_cast<uint8_t*>(guest_pData);
    const auto* src = reinterpret_cast<const uint8_t*>(&host_pad);

    // Copie buttons (0x00..0x03), leftStick (0x04..0x05), rightStick (0x06..0x07), analogButtons (0x08..0x09)
    std::memcpy(dst, src, 10);

    // Quaternion d'orientation identite (x,y,z,w) @0x0C : un quaternion nul casse les jeux a gyroscope
    const float qw = 1.0f;
    std::memcpy(dst + 0x18, &qw, sizeof(float));
    // Acceleration (x,y,z @0x1C) : gravite sur Y pour un pad immobile.
    // (0x2C ecrivait dans angularVelocity.y : le pad semblait tourner en permanence)
    const float gy = 1.0f;
    std::memcpy(dst + 0x20, &gy, sizeof(float));

    // Remplir touchData (0x34..0x4B) si TOUCH_PAD (0x00100000) est presse
    uint32_t btns = 0;
    std::memcpy(&btns, src, sizeof(uint32_t));
    if (btns & 0x00100000U) {
        dst[0x34] = 1; // touchNum = 1
        uint16_t tx = 960;
        uint16_t ty = 471;
        std::memcpy(dst + 0x3C, &tx, sizeof(uint16_t)); // touch[0].x
        std::memcpy(dst + 0x3E, &ty, sizeof(uint16_t)); // touch[0].y
        dst[0x40] = 1; // touch[0].id = 1
    }

    // Offsets officiels Orbis SDK 1.00 (0x1000051)
    dst[0x4C] = 1; // connected = true (offset exact apres touchData[0x34..0x4B])
    dst[0x68] = 1; // connectedCount = 1

    // Timestamp croissant (~60 Hz)
    static uint64_t pad_timestamp = 1000;
    pad_timestamp += 16666;
    std::memcpy(dst + 0x50, &pad_timestamp, sizeof(uint64_t));
}

// Etat courant de la manette hote (XInput / clavier) + injection ORBIS_AUTO_PAD.
// Commun a scePadReadState et scePadRead (avant, scePadRead ignorait ORBIS_AUTO_PAD).
static void read_host_pad(ScePadData& host_pad) {
    DisplayManager::instance().get_pad_data(&host_pad);

    // ORBIS_AUTO_PAD est parse UNE seule fois (getenv + parsing a chaque lecture de pad
    // etait couteux : plusieurs centaines d'appels par seconde).
    // Format: "start-end:btn,start-end:btn" (ex: "180-190:right,210-220:cross")
    struct AutoPadEntry { uint64_t t0, t1; uint32_t mask; };
    static const std::vector<AutoPadEntry> s_auto_pad = [] {
        std::vector<AutoPadEntry> v;
        const char* auto_env = std::getenv("ORBIS_AUTO_PAD");
        if (!auto_env) return v;
        std::string spec(auto_env);
        size_t pos = 0;
        while (pos < spec.size()) {
            size_t comma = spec.find(',', pos);
            std::string item = (comma == std::string::npos) ? spec.substr(pos) : spec.substr(pos, comma - pos);
            size_t dash = item.find('-');
            size_t colon = item.find(':');
            if (dash != std::string::npos && colon != std::string::npos && dash < colon) {
                AutoPadEntry e{};
                e.t0 = std::strtoull(item.substr(0, dash).c_str(), nullptr, 10);
                e.t1 = std::strtoull(item.substr(dash + 1, colon - dash - 1).c_str(), nullptr, 10);
                std::string btn = item.substr(colon + 1);
                if (btn == "cross") e.mask = 0x00004000U;
                else if (btn == "circle") e.mask = 0x00002000U;
                else if (btn == "square") e.mask = 0x00008000U;
                else if (btn == "triangle") e.mask = 0x00001000U;
                else if (btn == "left") e.mask = 0x00000080U;
                else if (btn == "right") e.mask = 0x00000020U;
                else if (btn == "up") e.mask = 0x00000010U;
                else if (btn == "down") e.mask = 0x00000040U;
                else if (btn == "options") e.mask = 0x00000008U;
                else if (btn == "l1") e.mask = 0x00000400U;
                else if (btn == "r1") e.mask = 0x00000800U;
                else if (btn == "l2") e.mask = 0x00000100U;
                else if (btn == "r2") e.mask = 0x00000200U;
                if (e.mask) v.push_back(e);
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        return v;
    }();
    if (!s_auto_pad.empty()) {
        uint64_t call_idx = active_render_backend().frame_count();
        uint32_t cur = 0;
        std::memcpy(&cur, &host_pad, sizeof(uint32_t));
        for (const auto& e : s_auto_pad) {
            if (call_idx >= e.t0 && call_idx <= e.t1) cur |= e.mask;
        }
        std::memcpy(&host_pad, &cur, sizeof(uint32_t));
    }
}

static int SYSV_ABI hle_scePadReadState(int32_t handle, ScePadData* pData) {
    (void)handle;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) std::cout << "[HLE - scePadReadState] Premier appel (handle=0x" << std::hex << handle << std::dec << ")\n";
    if (!pData) {
        return static_cast<int>(0x80920001); // SCE_PAD_ERROR_INVALID_ARG
    }
    ScePadData host_pad{};
    read_host_pad(host_pad);
    write_safe_ps4_pad_data(pData, host_pad);
    return 0;
}

static int SYSV_ABI hle_scePadRead(int32_t handle, ScePadData* pData, int32_t num) {
    (void)handle;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) std::cout << "[HLE - scePadRead] Premier appel (handle=0x" << std::hex << handle << std::dec << ")\n";
    if (!pData || num <= 0) {
        return 0;
    }
    ScePadData host_pad{};
    read_host_pad(host_pad);
    write_safe_ps4_pad_data(&pData[0], host_pad);
    return 1; // 1 echantillon lu
}
static int SYSV_ABI hle_scePadGetControllerInformation(int32_t handle, void* info) {
    (void)handle;
    if (!info) {
        return static_cast<int>(0x80920001); // SCE_PAD_ERROR_INVALID_ARG
    }

    // Taille officielle ScePadControllerInformation = 28 octets (0x1C)
    std::memset(info, 0, 28);
    auto* bytes = reinterpret_cast<uint8_t*>(info);

    // touchPadInfo (0x00..0x07) : pixelDensity = 44.86f, res = 1920x943
    float density = 44.86f;
    uint16_t res_x = 1920;
    uint16_t res_y = 943;
    std::memcpy(bytes + 0x00, &density, sizeof(float));
    std::memcpy(bytes + 0x04, &res_x, sizeof(uint16_t));
    std::memcpy(bytes + 0x06, &res_y, sizeof(uint16_t));

    // stickInfo (0x08..0x0B) : deadzones par defaut DualShock 4
    bytes[0x08] = 13; // deadZoneLeft
    bytes[0x09] = 13; // deadZoneRight

    // Layout SDK : touchPadInfo (8) | stickInfo (2) | connectionType @0x0A | connectedCount @0x0B |
    // connected @0x0C | (pad) | deviceClass @0x10. Avant, ces champs etaient decales de 2 octets :
    // "connected" lisait 0 -> les jeux (GameMaker / Undertale...) croyaient la manette debranchee.
    bytes[0x0A] = 0; // connectionType = LOCAL
    bytes[0x0B] = 1; // connectedCount
    bytes[0x0C] = 1; // connected = true
    // deviceClass (0x10..0x13) = 0 (STANDARD, deja a 0 via memset)

    return 0;
}

static int SYSV_ABI hle_scePadGetHandle(int32_t userId, int32_t type, int32_t index) {
    (void)userId; (void)type; (void)index;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) std::cout << "[HLE - scePadGetHandle] userId=0x" << std::hex << userId << std::dec << " -> 0x100\n";
    return 0x100; // Meme handle que hle_scePadOpen
}

static int SYSV_ABI hle_scePadOpenExt(int32_t userId, int32_t type, int32_t index, const void* pParam) {
    return hle_scePadOpen(userId, type, index, pParam);
}

static int SYSV_ABI hle_scePadReadExt(int32_t handle, ScePadData* pData, int32_t num, void* pExt) {
    (void)pExt;
    return hle_scePadRead(handle, pData, num);
}

static int SYSV_ABI hle_scePadReadStateExt(int32_t handle, ScePadData* pData, void* pExt) {
    (void)pExt;
    return hle_scePadReadState(handle, pData);
}

static int SYSV_ABI hle_scePadGetUserId(int32_t handle, int32_t* pUserId) {
    (void)handle;
    if (pUserId) *pUserId = 0x10000001;
    return 0;
}

static int SYSV_ABI hle_scePadGetExtControllerInformation(int32_t handle, void* info) {
    (void)handle;
    if (info) {
        std::memset(info, 0, 36);
        auto* bytes = reinterpret_cast<uint8_t*>(info);
        bytes[0x08] = 13;
        bytes[0x09] = 13;
        bytes[0x0A] = 0; // connectionType = LOCAL
        bytes[0x0B] = 1; // connectedCount = 1
        bytes[0x0C] = 1; // connected = true (meme layout que ScePadControllerInformation)
    }
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_pad(SyscallManager& mgr) {
    REG_HLE("scePadInit", hle_scePadInit);
    REG_HLE("scePadOpen", hle_scePadOpen);
    REG_HLE("scePadOpenExt", hle_scePadOpenExt);
    REG_HLE("scePadGetHandle", hle_scePadGetHandle);
    REG_HLE("scePadReadState", hle_scePadReadState);
    REG_HLE("scePadReadStateExt", hle_scePadReadStateExt);
    REG_HLE("scePadRead", hle_scePadRead);
    REG_HLE("scePadReadExt", hle_scePadReadExt);
    REG_HLE("scePadGetUserId", hle_scePadGetUserId);
    REG_HLE("scePadClose", hle_scePadClose);
    REG_HLE("scePadGetControllerInformation", hle_scePadGetControllerInformation);
    REG_HLE("scePadGetExtControllerInformation", hle_scePadGetExtControllerInformation);
    REG_HLE("scePadDeviceClassGetExtendedInformation", hle_sceCommonStubZero);
    REG_HLE("scePadDeviceClassParseData", hle_sceCommonStubZero);
    REG_HLE("scePadResetOrientation", hle_sceCommonStubZero);
    REG_HLE("scePadResetLightBar", hle_sceCommonStubZero);
    REG_HLE("scePadSetAngularVelocityDeadbandState", hle_sceCommonStubZero);
    REG_HLE("scePadSetLightBar", hle_sceCommonStubZero);
    REG_HLE("scePadSetMotionSensorState", hle_sceCommonStubZero);
    REG_HLE("scePadSetTiltCorrectionState", hle_sceCommonStubZero);
    REG_HLE("scePadSetVibration", hle_sceCommonStubZero);
    REG_HLE("scePadSetProcessFocus", hle_sceCommonStubZero);
    REG_HLE("scePadSetProcessPrivilege", hle_sceCommonStubZero);
    REG_HLE("scePadEnableAutoDetect", hle_sceCommonStubZero);
    REG_HLE("scePadDisableAutoDetect", hle_sceCommonStubZero);
    REG_HLE("scePadIsSupportedAudioFunction", hle_sceCommonStubZero);
}

} // namespace Kernel
