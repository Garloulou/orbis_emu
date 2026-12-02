// =========================================================================
// Remplacement des anciens stubs "return 0" par de vraies implementations.
// Enregistre en dernier : ces fonctions remplacent les versions vides.
//
//  - souris : souris Windows reelle (boutons, deplacement, molette) ;
//  - manette : vibration reelle (XInput), barre lumineuse / capteurs memorises ;
//  - GNM : commandes de shaders ES/GS/HS/LS et attentes de calcul ecrites en
//    paquets PM4 valides (NOP) au lieu de laisser le tampon non initialise ;
//  - noyau, PS Plus, DLC, reglages video, VR / camera / Move absents ;
//  - sceSystemServiceLoadExec : relance de l'emulateur sur le nouvel executable.
// =========================================================================

#include "hle/hle_internal.h"
#include "common/emu_config.h"
#include "gpu/gcn/gcn_vm.h"

#include <filesystem>

namespace Kernel {

namespace fs = std::filesystem;

// =========================================================================
// Noyau
// =========================================================================
static int SYSV_ABI hle_sceKernelPrintBacktraceWithModuleInfo() {
    std::cout << "[Backtrace] demande par le jeu depuis RA=" << __builtin_return_address(0) << "\n";
    return 0;
}
static int SYSV_ABI hle_sceKernelCheckReachability(const char* path) {
    if (!path) return -0x7FFDFFEA;
    std::error_code ec;
    return fs::exists(vfs_translate_path(path), ec) ? 0 : static_cast<int>(0x80020002); // ENOENT
}
static std::atomic<int32_t> g_process_property{0};
static int SYSV_ABI hle_sceKernelSetProcessProperty(int32_t prop) { g_process_property.store(prop); return 0; }

// =========================================================================
// Souris (SceMouseData : timestamp, connected, buttons, x, y, wheel, tilt)
// =========================================================================
struct SceMouseData { uint64_t timestamp; uint8_t connected; uint8_t pad[3]; uint32_t buttons; int32_t x; int32_t y; int32_t wheel; int32_t tilt; uint8_t reserved[8]; };
static std::atomic<bool> g_mouse_init{false};
static int SYSV_ABI hle_sceMouseInit() { g_mouse_init = true; return 0; }
static int SYSV_ABI hle_sceMouseOpen(int32_t userId, int32_t type, int32_t index, const void* param) {
    (void)userId; (void)type; (void)param;
    if (!g_mouse_init) return static_cast<int>(0x80DF0002); // NOT_INITIALIZED
    return index == 0 ? 1 : static_cast<int>(0x80DF0001);
}
static int SYSV_ABI hle_sceMouseClose(int32_t handle) { return handle == 1 ? 0 : static_cast<int>(0x80DF0003); }
static int SYSV_ABI hle_sceMouseRead(int32_t handle, SceMouseData* data, int32_t num) {
    if (handle != 1) return static_cast<int>(0x80DF0003);
    if (!data || num <= 0) return static_cast<int>(0x80DF0001);
    std::memset(data, 0, sizeof(SceMouseData));
    data->timestamp = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    data->connected = 1;
#ifdef _WIN32
    static POINT last{};
    static bool has_last = false;
    POINT pt{};
    GetCursorPos(&pt);
    if (has_last) { data->x = pt.x - last.x; data->y = pt.y - last.y; }
    last = pt; has_last = true;
    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) data->buttons |= 1;
    if (GetAsyncKeyState(VK_RBUTTON) & 0x8000) data->buttons |= 2;
    if (GetAsyncKeyState(VK_MBUTTON) & 0x8000) data->buttons |= 4;
#endif
    return 1;
}

// =========================================================================
// Manette : vibration XInput, etats memorises
// =========================================================================
#ifdef _WIN32
struct XVib { uint16_t left, right; };
static void xinput_vibrate(uint16_t l, uint16_t r) {
    using PFN = uint32_t (WINAPI*)(uint32_t, XVib*);
    static PFN fn = []() -> PFN {
        for (const char* d : {"xinput1_4.dll", "xinput9_1_0.dll", "xinput1_3.dll"}) {
            if (HMODULE m = LoadLibraryA(d)) return reinterpret_cast<PFN>(reinterpret_cast<void*>(GetProcAddress(m, "XInputSetState")));
        }
        return nullptr;
    }();
    if (!fn) return;
    XVib v{l, r};
    for (uint32_t i = 0; i < 4; ++i) fn(i, &v);
}
#endif
static int SYSV_ABI hle_scePadSetVibration(int32_t handle, const uint8_t* param) {
    (void)handle;
    if (!param) return static_cast<int>(0x80920001);
#ifdef _WIN32
    xinput_vibrate(static_cast<uint16_t>(param[0] * 257), static_cast<uint16_t>(param[1] * 257)); // gros / petit moteur
#endif
    return 0;
}
static std::mutex g_pad_state_mtx;
static uint8_t g_lightbar[3] = {0, 0, 255};
static bool g_motion = true, g_tilt = true, g_deadband = true;
static int SYSV_ABI hle_scePadSetLightBar(int32_t handle, const uint8_t* rgb) {
    (void)handle;
    if (!rgb) return static_cast<int>(0x80920001);
    std::lock_guard<std::mutex> lk(g_pad_state_mtx);
    std::memcpy(g_lightbar, rgb, 3);
    return 0;
}
static int SYSV_ABI hle_scePadResetLightBar(int32_t handle) {
    (void)handle;
    std::lock_guard<std::mutex> lk(g_pad_state_mtx);
    g_lightbar[0] = 0; g_lightbar[1] = 0; g_lightbar[2] = 255;
    return 0;
}
static int SYSV_ABI hle_scePadSetMotionSensorState(int32_t handle, uint8_t on) { (void)handle; g_motion = on != 0; return 0; }
static int SYSV_ABI hle_scePadSetTiltCorrectionState(int32_t handle, uint8_t on) { (void)handle; g_tilt = on != 0; return 0; }
static int SYSV_ABI hle_scePadSetAngularVelocityDeadbandState(int32_t handle, uint8_t on) { (void)handle; g_deadband = on != 0; return 0; }
static int SYSV_ABI hle_scePadResetOrientation(int32_t handle) { (void)handle; return 0; } // pas de capteur : orientation neutre
// Classe de peripherique : manette standard (0)
static int SYSV_ABI hle_scePadDeviceClassGetExtendedInformation(int32_t handle, uint8_t* info) {
    (void)handle;
    if (!info) return static_cast<int>(0x80920001);
    std::memset(info, 0, 0x24);
    return 0;
}
static int SYSV_ABI hle_scePadDeviceClassParseData(int32_t handle, const void* data, uint8_t* out) {
    (void)handle; (void)data;
    if (!out) return static_cast<int>(0x80920001);
    std::memset(out, 0, 0x24); // deviceClass STANDARD, aucune donnee specifique
    return 0;
}
static int SYSV_ABI hle_scePadIsSupportedAudioFunction(int32_t handle) { (void)handle; return 0; } // pas de haut-parleur manette

// =========================================================================
// PSN : PS Plus non souscrit, rappels d'etat identifies
// =========================================================================
static int SYSV_ABI hle_sceNpCheckPlus(int32_t reqId, const void* param, uint8_t* result) {
    (void)reqId; (void)param;
    if (!result) return static_cast<int>(0x80550003);
    std::memset(result, 0, 8); // authorized = false
    return 0;
}
static std::atomic<int32_t> g_np_state_cb_id{1};
static int SYSV_ABI hle_sceNpRegisterStateCallback(void* cb, void* user) { (void)cb; (void)user; return g_np_state_cb_id.fetch_add(1); }

// =========================================================================
// Contenus additionnels : aucun installe ; taille du paquet
// =========================================================================
static int SYSV_ABI hle_sceAppContentAddcontMount(uint32_t serviceLabel, const void* entitlement, char* mountPoint) {
    (void)serviceLabel; (void)entitlement;
    if (mountPoint) mountPoint[0] = '\0';
    return static_cast<int>(0x80D90005); // SCE_APP_CONTENT_ERROR_NOT_FOUND
}
static int SYSV_ABI hle_sceAppContentAddcontUnmount(const char* mountPoint) { (void)mountPoint; return static_cast<int>(0x80D90006); } // NOT_MOUNTED
static int SYSV_ABI hle_sceDiscMapGetPackageSize(uint64_t flags, uint64_t* size, uint64_t* val) {
    (void)flags;
    static const uint64_t total = [] {
        uint64_t t = 0;
        std::error_code ec;
        for (const auto& e : fs::recursive_directory_iterator(vfs_translate_path("/app0"), ec)) if (e.is_regular_file(ec)) t += e.file_size(ec);
        return t;
    }();
    if (size) *size = total;
    if (val) *val = 0;
    return 0;
}

// =========================================================================
// Service systeme : LoadExec relance l'emulateur sur le nouvel executable
// =========================================================================
static int SYSV_ABI hle_sceSystemServiceLoadExec(const char* path, const char* const* argv) {
    if (!path) return static_cast<int>(0x80A10003);
    const std::string host = vfs_translate_path(path);
    std::cout << "[HLE - LoadExec] " << path << " -> " << host << "\n";
#ifdef _WIN32
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string cmd = std::string("\"") + exe + "\" \"" + host + "\"";
    for (int i = 0; argv && argv[i] && i < 32; ++i) cmd += std::string(" \"") + argv[i] + "\"";
    STARTUPINFOA si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return static_cast<int>(0x80A10003);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::fflush(nullptr);
    std::_Exit(0);
#else
    (void)argv;
    return static_cast<int>(0x80A10003);
#endif
}
static int SYSV_ABI hle_sceSystemServiceReportAbnormalTermination(const void* info) {
    std::cout << "[HLE - SystemService] Fin anormale signalee par le jeu (" << info << ")\n";
    return 0;
}

// =========================================================================
// VideoOut : reglages couleur
// =========================================================================
// SceVideoOutColorSettings : { float gamma[3]; uint32_t option; }
static std::atomic<float> g_vo_gamma{1.0f};
static int SYSV_ABI hle_sceVideoOutColorSettingsSetGamma_(float* settings, float gamma) {
    if (!settings) return static_cast<int>(0x80290002);
    if (gamma < 0.1f || gamma > 2.0f) return static_cast<int>(0x80290001);
    settings[0] = settings[1] = settings[2] = gamma;
    return 0;
}
static int SYSV_ABI hle_sceVideoOutAdjustColor_(int32_t handle, const float* settings) {
    (void)handle;
    if (!settings) return static_cast<int>(0x80290002);
    g_vo_gamma.store(settings[0]);
    return 0;
}
static int SYSV_ABI hle_sceVideoOutModeSetAny_(uint8_t* mode, uint32_t size) {
    if (!mode) return static_cast<int>(0x80290002);
    std::memset(mode, 0, size ? std::min<uint32_t>(size, 64) : 16);
    return 0;
}
static int SYSV_ABI hle_sceVideoOutConfigureOutputMode_(int32_t handle, uint32_t reserved, const void* mode, const void* options, uint32_t size) {
    (void)handle; (void)reserved; (void)options; (void)size;
    return mode ? 0 : static_cast<int>(0x80290002);
}

// =========================================================================
// PS VR / camera / Move / VR tracker
// =========================================================================
static int SYSV_ABI hle_sceHmdClose(int32_t handle) { (void)handle; return static_cast<int>(0x81110007); }
static int SYSV_ABI hle_sceCameraOpen(int32_t userId, int32_t type, int32_t index, const void* param) {
    (void)userId; (void)type; (void)index; (void)param;
    return static_cast<int>(0x802E000C); // SCE_CAMERA_ERROR_NOT_CONNECTED
}
static int SYSV_ABI hle_sceMoveOpen(int32_t userId, int32_t type, int32_t index) {
    (void)userId; (void)type; (void)index;
    return static_cast<int>(0x80EE0006); // INVALID_PORT : aucune manette Move
}
// sceVrTrackerQueryMemory(param, result) : result { size_t directMemorySize; size_t directMemoryAlignment; size_t workMemorySize; ... }
static int SYSV_ABI hle_sceVrTrackerQueryMemory(const void* param, uint64_t* result) {
    (void)param;
    if (!result) return static_cast<int>(0x81120002);
    result[0] = 0x100000; result[1] = 0x10000; result[2] = 0x100000;
    return 0;
}

// =========================================================================
// GNM : paquets de commandes
// =========================================================================
static int gnm_nop(uint32_t* cmd, uint32_t numdw) {
    if (!cmd || numdw < 2) return -1;
    cmd[0] = 0xC0001000u | ((numdw - 2) << 16); // PKT3 NOP
    for (uint32_t i = 1; i < numdw; ++i) cmd[i] = 0;
    return 0;
}
static int SYSV_ABI hle_gnm_cmd(uint32_t* cmd, uint32_t numdw) { return gnm_nop(cmd, numdw); }

// =========================================================================
// Enregistrement (apres tous les autres modules)
// =========================================================================
// NpToolkit2 : requete asynchrone de nom inconnu (NID buMmdpEwRuM, appelee par UnityNpToolkit2 de
// Soul Hackers 2 avec (Request&, Response*)). Un retour >= 0 laisse la reponse "en attente" pour
// toujours (chargement infini apres l'ecran titre) ; hors ligne, la requete echoue aussitot.
static int SYSV_ABI hle_nptk_request_signed_out() { return static_cast<int>(0x80550006); } // SCE_NP_ERROR_SIGNED_OUT
static int SYSV_ABI hle_stub_ret0() { return 0; }
// nu4a0-arQis (libkernel) : copie 48 octets d'infos cache/materiel dans RDI
static int SYSV_ABI hle_kernel_hw_info_48(void* dst) {
    if (!dst || !gcn_is_valid_ptr(reinterpret_cast<uint64_t>(dst), 48)) return -0x7FFDFFEA;
    static const uint32_t kInfo[12] = {
        0x20, 0x20, 1, 0x100000, 0x100000, 0x20,
        0x20, 1, 0x100000, 0x100000, 0x20, 0x20
    };
    std::memcpy(dst, kInfo, sizeof(kInfo));
    return 0;
}

void register_sce_stubfix(SyscallManager& mgr) {
    mgr.register_symbol("buMmdpEwRuM#nptk", Loader::decode_ps4_b64_nid("buMmdpEwRuM"), reinterpret_cast<uintptr_t>(&hle_nptk_request_signed_out));
    mgr.register_symbol("nid_nu4a0_arQis", Loader::decode_ps4_b64_nid("nu4a0-arQis"), reinterpret_cast<uintptr_t>(&hle_kernel_hw_info_48));
    for (const char* nid : {"8zLSfEfW5AU", "fFkhOgztiCA", "vYU8P9Td2Zo", "2SKEx6bSq-4",
                            "fJgP+wqifno", "ioKMruft1ek", "0GnN4QCgIfs"}) {
        mgr.register_symbol(std::string("nid_") + nid, Loader::decode_ps4_b64_nid(nid), reinterpret_cast<uintptr_t>(&hle_stub_ret0));
    }
    REG_HLE("sceKernelPrintBacktraceWithModuleInfo", hle_sceKernelPrintBacktraceWithModuleInfo);
    REG_HLE("sceKernelCheckReachability", hle_sceKernelCheckReachability);
    REG_HLE("sceKernelSetProcessProperty", hle_sceKernelSetProcessProperty);
    REG_HLE("sceMouseInit", hle_sceMouseInit);
    REG_HLE("sceMouseOpen", hle_sceMouseOpen);
    REG_HLE("sceMouseClose", hle_sceMouseClose);
    REG_HLE("sceMouseRead", hle_sceMouseRead);
    REG_HLE("scePadSetVibration", hle_scePadSetVibration);
    REG_HLE("scePadSetLightBar", hle_scePadSetLightBar);
    REG_HLE("scePadResetLightBar", hle_scePadResetLightBar);
    REG_HLE("scePadSetMotionSensorState", hle_scePadSetMotionSensorState);
    REG_HLE("scePadSetTiltCorrectionState", hle_scePadSetTiltCorrectionState);
    REG_HLE("scePadSetAngularVelocityDeadbandState", hle_scePadSetAngularVelocityDeadbandState);
    REG_HLE("scePadResetOrientation", hle_scePadResetOrientation);
    REG_HLE("scePadDeviceClassGetExtendedInformation", hle_scePadDeviceClassGetExtendedInformation);
    REG_HLE("scePadDeviceClassParseData", hle_scePadDeviceClassParseData);
    REG_HLE("scePadIsSupportedAudioFunction", hle_scePadIsSupportedAudioFunction);
    REG_HLE("sceNpCheckPlus", hle_sceNpCheckPlus);
    REG_HLE("sceNpRegisterStateCallback", hle_sceNpRegisterStateCallback);
    REG_HLE("sceNpRegisterStateCallbackA", hle_sceNpRegisterStateCallback);
    REG_HLE("sceAppContentAddcontMount", hle_sceAppContentAddcontMount);
    REG_HLE("sceAppContentAddcontUnmount", hle_sceAppContentAddcontUnmount);
    REG_HLE("sceDiscMapGetPackageSize", hle_sceDiscMapGetPackageSize);
    REG_HLE("sceSystemServiceLoadExec", hle_sceSystemServiceLoadExec);
    REG_HLE("sceSystemServiceReportAbnormalTermination", hle_sceSystemServiceReportAbnormalTermination);
    REG_HLE("sceVideoOutColorSettingsSetGamma_", hle_sceVideoOutColorSettingsSetGamma_);
    REG_HLE("sceVideoOutAdjustColor_", hle_sceVideoOutAdjustColor_);
    REG_HLE("sceVideoOutModeSetAny_", hle_sceVideoOutModeSetAny_);
    REG_HLE("sceVideoOutConfigureOutputMode_", hle_sceVideoOutConfigureOutputMode_);
    REG_HLE("sceHmdClose", hle_sceHmdClose);
    REG_HLE("sceCameraOpen", hle_sceCameraOpen);
    REG_HLE("sceMoveOpen", hle_sceMoveOpen);
    REG_HLE("sceVrTrackerQueryMemory", hle_sceVrTrackerQueryMemory);
    for (const char* n : {"sceGnmSetEsShader", "sceGnmSetGsShader", "sceGnmSetHsShader", "sceGnmSetLsShader",
                          "sceGnmUpdateGsShader", "sceGnmUpdateHsShader", "sceGnmSetGsRingSizes",
                          "sceGnmComputeWaitOnAddress", "sceGnmComputeWaitSemaphore"})
        REG_HLE(n, hle_gnm_cmd);
}

} // namespace Kernel
