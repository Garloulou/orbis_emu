// =========================================================================
// libSceSysmodule : chargement des modules systeme
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_sceSysmoduleLoadModule(uint32_t id) {
    std::cout << "[HLE - sceSysmoduleLoadModule] Module 0x" << std::hex << id << std::dec << "\n";
    return 0;
}
static int SYSV_ABI hle_sceSysmoduleLoadModuleInternalWithArg(uint32_t id, size_t argc, const void* argv, void* opts) {
    (void)argc; (void)argv; (void)opts;
    std::cout << "[HLE - sceSysmoduleLoadModuleInternalWithArg] Module 0x" << std::hex << id << std::dec << "\n";
    return 0;
}
static int SYSV_ABI hle_sceSysmoduleIsLoaded(uint32_t id) { (void)id; return 0; }
static int SYSV_ABI hle_sceSysmoduleUnloadModule(uint32_t id) { (void)id; return 0; }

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
