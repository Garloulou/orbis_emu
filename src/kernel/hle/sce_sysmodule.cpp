// =========================================================================
// libSceSysmodule : chargement des modules systeme
// =========================================================================

#include "kernel/hle/hle_internal.h"
#include <mutex>
#include <unordered_set>

namespace Kernel {

static constexpr int SCE_SYSMODULE_ERROR_INVALID_VALUE = static_cast<int>(0x805A1000);
static constexpr int SCE_SYSMODULE_ERROR_UNLOADED      = static_cast<int>(0x805A1002);

static std::mutex g_sysmodule_mtx;
static std::unordered_set<uint32_t> g_loaded_sysmodules;

static int SYSV_ABI hle_sceSysmoduleLoadModule(uint32_t id) {
    if (id == 0) {
        HLE_ERR("sceSysmoduleLoadModule", "id invalide (0)");
        return SCE_SYSMODULE_ERROR_INVALID_VALUE;
    }
    {
        std::lock_guard<std::mutex> lock(g_sysmodule_mtx);
        g_loaded_sysmodules.insert(id);
    }
    std::cout << "[HLE - sceSysmoduleLoadModule] Module 0x" << std::hex << id << std::dec << "\n";
    return 0;
}
static int SYSV_ABI hle_sceSysmoduleLoadModuleInternalWithArg(uint32_t id, size_t argc, const void* argv, void* opts) {
    (void)argc; (void)argv; (void)opts;
    if (id == 0) {
        HLE_ERR("sceSysmoduleLoadModuleInternalWithArg", "id invalide (0)");
        return SCE_SYSMODULE_ERROR_INVALID_VALUE;
    }
    {
        std::lock_guard<std::mutex> lock(g_sysmodule_mtx);
        g_loaded_sysmodules.insert(id);
    }
    std::cout << "[HLE - sceSysmoduleLoadModuleInternalWithArg] Module 0x" << std::hex << id << std::dec << "\n";
    return 0;
}
static int SYSV_ABI hle_sceSysmoduleIsLoaded(uint32_t id) {
    if (id == 0) {
        return SCE_SYSMODULE_ERROR_INVALID_VALUE;
    }
    std::lock_guard<std::mutex> lock(g_sysmodule_mtx);
    if (g_loaded_sysmodules.count(id)) {
        return 0;
    }
    HLE_DBG("sceSysmoduleIsLoaded", "module 0x" << std::hex << id << std::dec << " non charge");
    return SCE_SYSMODULE_ERROR_UNLOADED;
}
static int SYSV_ABI hle_sceSysmoduleUnloadModule(uint32_t id) {
    if (id == 0) {
        return SCE_SYSMODULE_ERROR_INVALID_VALUE;
    }
    std::lock_guard<std::mutex> lock(g_sysmodule_mtx);
    if (g_loaded_sysmodules.erase(id) == 0) {
        HLE_DBG("sceSysmoduleUnloadModule", "module 0x" << std::hex << id << std::dec << " deja decharge");
        return SCE_SYSMODULE_ERROR_UNLOADED;
    }
    HLE_DBG("sceSysmoduleUnloadModule", "module 0x" << std::hex << id << std::dec << " decharge");
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_sysmodule(SyscallManager& mgr) {
    REG_HLE("sceSysmoduleLoadModule", hle_sceSysmoduleLoadModule);
    REG_HLE("sceSysmoduleLoadModuleInternal", hle_sceSysmoduleLoadModule);
    REG_HLE("sceSysmoduleLoadModuleInternalWithArg", hle_sceSysmoduleLoadModuleInternalWithArg);
    REG_HLE("sceSysmoduleUnloadModule", hle_sceSysmoduleUnloadModule);
    REG_HLE("sceSysmoduleIsLoaded", hle_sceSysmoduleIsLoaded);
}

} // namespace Kernel
