// =========================================================================
// libSceSystemService : etat systeme, parametres, evenements
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_sceSystemServiceHideSplashScreen() {
    std::cout << "[HLE - sceSystemServiceHideSplashScreen] Ecran de demarrage masque.\n";
    return 0;
}
static int SYSV_ABI hle_sceSystemServiceGetStatus(void* status) {
    if (!status) return -0x7F5EFFFE;
    std::memset(status, 0, 16);
    return 0;
}
static int SYSV_ABI hle_sceSystemServiceReceiveEvent(void* ev) {
    if (!ev) return -0x7F5EFFFE;
    std::memset(ev, 0, 8192);
    return -0x7F5EFFFB; // SCE_SYSTEM_SERVICE_ERROR_NO_EVENT (0x80A10005)
}
static int SYSV_ABI hle_sceSystemServiceGetDisplaySafeAreaInfo(float* info) {
    if (!info) return -0x7F5EFFFE;
    *info = 1.0f;
    return 0;
}
static int SYSV_ABI hle_sceSystemServiceParamGetInt(int paramId, int32_t* val) {
    if (!val) return -0x7F5EFFFE;
    switch (paramId) {
        case 1:    *val = 1; break;    // LANG: ENGLISH_US
        case 2:    *val = 2; break;    // DATE_FORMAT: DDMMYYYY
        case 3:    *val = 1; break;    // TIME_FORMAT: 24h
        case 4:    *val = 60; break;   // TIME_ZONE (minutes)
        case 5:    *val = 0; break;    // SUMMERTIME
        case 1000: *val = 1; break;    // ENTER_BUTTON_ASSIGN: CROSS (etait a tort sur l'id 2)
        default:   *val = 0; break;
    }
    return 0;
}

static int SYSV_ABI hle_sceSystemServiceGetRenderingMode() {
    return 0; // 1080p standard
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// sceSystemServiceParamGetString(paramId, buf, bufSize) : 1 = SYSTEM_NAME
static int SYSV_ABI hle_sceSystemServiceParamGetString(int paramId, char* buf, size_t size) {
    if (!buf || size == 0) return -0x7F5EFFFE;
    const char* v = (paramId == 1) ? "PS4" : "";
    std::strncpy(buf, v, size - 1);
    buf[size - 1] = '\0';
    return 0;
}

// sceSystemServiceGetHdrToneMapLuminance(SceSystemServiceHdrToneMapLuminance*) : {max, maxFullFrame, min}
static int SYSV_ABI hle_sceSystemServiceGetHdrToneMapLuminance(float* out) {
    if (!out) return -0x7F5EFFFE;
    out[0] = 1000.0f; out[1] = 1000.0f; out[2] = 0.01f;
    return 0;
}

void register_sce_systemservice(SyscallManager& mgr) {
    REG_HLE("sceSystemServiceGetHdrToneMapLuminance", hle_sceSystemServiceGetHdrToneMapLuminance);
    REG_HLE("sceSystemServiceParamGetString", hle_sceSystemServiceParamGetString);
    REG_HLE("sceSystemServiceHideSplashScreen", hle_sceSystemServiceHideSplashScreen);
    REG_HLE("sceSystemServiceGetStatus", hle_sceSystemServiceGetStatus);
    REG_HLE("sceSystemServiceReceiveEvent", hle_sceSystemServiceReceiveEvent);
    REG_HLE("sceSystemServiceGetDisplaySafeAreaInfo", hle_sceSystemServiceGetDisplaySafeAreaInfo);
    REG_HLE("sceSystemServiceParamGetInt", hle_sceSystemServiceParamGetInt);
    REG_HLE("sceSystemServiceLoadExec", hle_sceCommonStubZero);
    REG_HLE("sceSystemServiceReportAbnormalTermination", hle_sceCommonStubZero);
    REG_HLE("sceSystemServiceDisablePersonalEyeToEyeDistanceSetting", hle_sceCommonStubZero);
    REG_HLE("sceSystemServiceEnablePersonalEyeToEyeDistanceSetting", hle_sceCommonStubZero);
    REG_HLE("sceSystemServiceGetStatus", hle_sceSystemServiceGetStatus);
    REG_HLE("sceSystemServiceGetRenderingMode", hle_sceSystemServiceGetRenderingMode);
    REG_HLE("sceSystemServiceReportAbnormalTermination", hle_sceCommonStubZero);
}

} // namespace Kernel
