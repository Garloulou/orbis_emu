// =========================================================================
// libScePlayGo : installation progressive (PlayGo).
// Le jeu est entierement present sur le disque : chaque chunk est declare
// "local rapide" et il n'y a jamais rien a telecharger.
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static constexpr int32_t PLAYGO_HANDLE = 1;
static constexpr int8_t  PLAYGO_LOCUS_LOCAL_FAST = 3;
static constexpr int32_t PLAYGO_ERROR_BAD_HANDLE = static_cast<int32_t>(0x80B20009);
static constexpr int32_t PLAYGO_ERROR_BAD_POINTER = static_cast<int32_t>(0x80B2000C);

static std::atomic<bool> g_playgo_open{false};

static int32_t SYSV_ABI hle_scePlayGoInitialize(const void* initParam) {
    (void)initParam;
    std::cout << "[HLE - scePlayGoInitialize] PlayGo initialise (jeu entierement installe).\n";
    return 0;
}

static int32_t SYSV_ABI hle_scePlayGoTerminate() { g_playgo_open = false; return 0; }

static int32_t SYSV_ABI hle_scePlayGoOpen(int32_t* outHandle, const void* param) {
    (void)param;
    if (!outHandle) return PLAYGO_ERROR_BAD_POINTER;
    *outHandle = PLAYGO_HANDLE;
    g_playgo_open = true;
    return 0;
}

static int32_t SYSV_ABI hle_scePlayGoClose(int32_t handle) {
    if (handle != PLAYGO_HANDLE) return PLAYGO_ERROR_BAD_HANDLE;
    g_playgo_open = false;
    return 0;
}

// int scePlayGoGetLocus(handle, const ScePlayGoChunkId* chunkIds, uint32_t numberOfEntries, ScePlayGoLocus* outLoci)
static int32_t SYSV_ABI hle_scePlayGoGetLocus(int32_t handle, const uint16_t* chunkIds, uint32_t num, int8_t* outLoci) {
    if (handle != PLAYGO_HANDLE) return PLAYGO_ERROR_BAD_HANDLE;
    if (!chunkIds || !outLoci) return PLAYGO_ERROR_BAD_POINTER;
    for (uint32_t i = 0; i < num; ++i) outLoci[i] = PLAYGO_LOCUS_LOCAL_FAST;
    return 0;
}

// int scePlayGoGetProgress(handle, const ScePlayGoChunkId*, uint32_t, ScePlayGoProgress* {uint64 progressSize, totalSize})
static int32_t SYSV_ABI hle_scePlayGoGetProgress(int32_t handle, const uint16_t* chunkIds, uint32_t num, uint64_t* outProgress) {
    (void)chunkIds; (void)num;
    if (handle != PLAYGO_HANDLE) return PLAYGO_ERROR_BAD_HANDLE;
    if (!outProgress) return PLAYGO_ERROR_BAD_POINTER;
    outProgress[0] = 1; // progressSize == totalSize : 100 %
    outProgress[1] = 1;
    return 0;
}

// int scePlayGoGetEta(handle, const ScePlayGoChunkId*, uint32_t, ScePlayGoEta* outEta)
static int32_t SYSV_ABI hle_scePlayGoGetEta(int32_t handle, const uint16_t* chunkIds, uint32_t num, int64_t* outEta) {
    (void)chunkIds; (void)num;
    if (handle != PLAYGO_HANDLE) return PLAYGO_ERROR_BAD_HANDLE;
    if (!outEta) return PLAYGO_ERROR_BAD_POINTER;
    *outEta = 0;
    return 0;
}

// int scePlayGoGetToDoList(handle, ScePlayGoToDo* outTodoList, uint32_t numberOfEntries, uint32_t* outEntries)
static int32_t SYSV_ABI hle_scePlayGoGetToDoList(int32_t handle, void* todo, uint32_t num, uint32_t* outEntries) {
    (void)todo; (void)num;
    if (handle != PLAYGO_HANDLE) return PLAYGO_ERROR_BAD_HANDLE;
    if (!outEntries) return PLAYGO_ERROR_BAD_POINTER;
    *outEntries = 0; // rien a installer
    return 0;
}

// int scePlayGoGetChunkId(handle, ScePlayGoChunkId* outChunkIdList, uint32_t numberOfEntries, uint32_t* outEntries)
static int32_t SYSV_ABI hle_scePlayGoGetChunkId(int32_t handle, uint16_t* outIds, uint32_t num, uint32_t* outEntries) {
    if (handle != PLAYGO_HANDLE) return PLAYGO_ERROR_BAD_HANDLE;
    if (!outEntries) return PLAYGO_ERROR_BAD_POINTER;
    // Un seul chunk (0) qui contient tout le jeu
    if (outIds && num > 0) {
        outIds[0] = 0;
        *outEntries = 1;
    } else {
        *outEntries = 1;
    }
    return 0;
}

// int scePlayGoGetLanguageMask(handle, ScePlayGoLanguageMask* outLanguageMask)
static int32_t SYSV_ABI hle_scePlayGoGetLanguageMask(int32_t handle, uint64_t* outMask) {
    if (handle != PLAYGO_HANDLE) return PLAYGO_ERROR_BAD_HANDLE;
    if (!outMask) return PLAYGO_ERROR_BAD_POINTER;
    *outMask = ~0ULL; // toutes les langues installees
    return 0;
}

// int scePlayGoGetInstallSpeed(handle, ScePlayGoInstallSpeed* outSpeed)
static int32_t SYSV_ABI hle_scePlayGoGetInstallSpeed(int32_t handle, int32_t* outSpeed) {
    if (handle != PLAYGO_HANDLE) return PLAYGO_ERROR_BAD_HANDLE;
    if (!outSpeed) return PLAYGO_ERROR_BAD_POINTER;
    *outSpeed = 2; // SCE_PLAYGO_INSTALL_SPEED_TRICKLE
    return 0;
}

static int32_t SYSV_ABI hle_scePlayGoOk() { return 0; }

void register_sce_playgo(SyscallManager& mgr) {
    REG_HLE("scePlayGoInitialize", hle_scePlayGoInitialize);
    REG_HLE("scePlayGoTerminate", hle_scePlayGoTerminate);
    REG_HLE("scePlayGoOpen", hle_scePlayGoOpen);
    REG_HLE("scePlayGoClose", hle_scePlayGoClose);
    REG_HLE("scePlayGoGetLocus", hle_scePlayGoGetLocus);
    REG_HLE("scePlayGoGetProgress", hle_scePlayGoGetProgress);
    REG_HLE("scePlayGoGetEta", hle_scePlayGoGetEta);
    REG_HLE("scePlayGoGetToDoList", hle_scePlayGoGetToDoList);
    REG_HLE("scePlayGoGetChunkId", hle_scePlayGoGetChunkId);
    REG_HLE("scePlayGoGetLanguageMask", hle_scePlayGoGetLanguageMask);
    REG_HLE("scePlayGoGetInstallSpeed", hle_scePlayGoGetInstallSpeed);
    REG_HLE("scePlayGoSetInstallSpeed", hle_scePlayGoOk);
    REG_HLE("scePlayGoSetLanguageMask", hle_scePlayGoOk);
    REG_HLE("scePlayGoSetToDoList", hle_scePlayGoOk);
    REG_HLE("scePlayGoPrefetch", hle_scePlayGoOk);
}

} // namespace Kernel
