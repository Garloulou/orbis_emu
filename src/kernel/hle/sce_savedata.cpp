// =========================================================================
// libSceSaveData / libSceAppContent / libSceDiscMap
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_sceSaveDataSetupSaveDataMemory2(const void* init) {
    (void)init;
    return 0;
}
static int SYSV_ABI hle_sceSaveDataGetSaveDataMemory2(const void* getParam) {
    (void)getParam;
    return 0;
}
static int SYSV_ABI hle_sceSaveDataSetSaveDataMemory2(const void* setParam) {
    (void)setParam;
    return 0;
}

// SceSaveDataMountResult : mountPoint[16] en tete. Sans lui le jeu lisait un chemin non initialise.
static int SYSV_ABI hle_sceSaveDataMount(const void* mount, void* result) {
    (void)mount;
    if (result) {
        std::memset(result, 0, 0x20);
        std::strcpy(static_cast<char*>(result), "/savedata0");
    }
    return 0;
}
static int SYSV_ABI hle_sceAppContentTemporaryDataGetAvailableSpaceKb(const char* mountPoint, size_t* availKb) {
    (void)mountPoint;
    if (availKb) *availKb = 1024ULL * 1024ULL; // 1 Go libre
    return 0;
}

static int SYSV_ABI hle_sceAppContentGetAddcontInfoList(uint32_t serviceLabel, void* list, uint32_t listNum, uint32_t* hitNum) {
    (void)serviceLabel; (void)list; (void)listNum;
    if (hitNum) *hitNum = 0;
    return 0;
}
static int SYSV_ABI hle_sceAppContentAppParamGetInt(int32_t paramId, int32_t* val) {
    // paramId 0 = SKU_FLAG : 3 = FULL (0 faisait croire a une demo/trial invalide)
    if (val) *val = (paramId == 0) ? 3 : 0;
    return 0;
}
static int SYSV_ABI hle_sceAppContentTemporaryDataMount2(int32_t option, char* mountPoint) {
    (void)option;
    if (mountPoint) std::strcpy(mountPoint, "/temp0");
    return 0;
}

static int SYSV_ABI hle_sceDiscMapIsRequestOnHDD(const char* path, uint64_t offset, uint64_t size, int* ret) {
    (void)path; (void)offset; (void)size;
    if (ret) *ret = 1;
    return 0;
}

static int SYSV_ABI hle_sceAppContentInitialize(const void* initParam, void* bootParam) {
    (void)initParam; // parametre d'entree (const) : ne plus l'ecraser
    if (bootParam) std::memset(bootParam, 0, 16);
    return 0;
}

static int SYSV_ABI hle_sceSaveDataInitialize3(const void* initParam) {
    (void)initParam;
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_savedata(SyscallManager& mgr) {
    REG_HLE("sceSaveDataSaveIcon", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataInitialize3", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataTerminate", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataSetupSaveDataMemory2", hle_sceSaveDataSetupSaveDataMemory2);
    REG_HLE("sceSaveDataGetSaveDataMemory2", hle_sceSaveDataGetSaveDataMemory2);
    REG_HLE("sceSaveDataSetSaveDataMemory2", hle_sceSaveDataSetSaveDataMemory2);
    REG_HLE("sceSaveDataSyncSaveDataMemory", hle_sceCommonStubZero);
    REG_HLE("sceAppContentGetAddcontInfoList", hle_sceAppContentGetAddcontInfoList);
    REG_HLE("sceAppContentAppParamGetInt", hle_sceAppContentAppParamGetInt);
    REG_HLE("sceAppContentTemporaryDataMount2", hle_sceAppContentTemporaryDataMount2);
    REG_HLE("sceAppContentTemporaryDataUnmount", hle_sceCommonStubZero);
    REG_HLE("sceAppContentTemporaryDataGetAvailableSpaceKb", hle_sceAppContentTemporaryDataGetAvailableSpaceKb);
    REG_HLE("sceAppContentAddcontMount", hle_sceCommonStubZero);
    REG_HLE("sceAppContentAddcontUnmount", hle_sceCommonStubZero);
    REG_HLE("sceDiscMapIsRequestOnHDD", hle_sceDiscMapIsRequestOnHDD);
    REG_HLE("sceDiscMapGetPackageSize", hle_sceCommonStubZero);
    REG_HLE("sceAppContentInitialize", hle_sceAppContentInitialize);
    REG_HLE("sceSaveDataInitialize3", hle_sceSaveDataInitialize3);
    REG_HLE("sceSaveDataInitialize", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataMount", hle_sceSaveDataMount);
    REG_HLE("sceSaveDataMount2", hle_sceSaveDataMount);
    REG_HLE("sceSaveDataUmount", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataSetParam", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataGetMountInfo", hle_sceCommonStubZero);
}

} // namespace Kernel
