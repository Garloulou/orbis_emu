// =========================================================================
// libSceMsgDialog / CommonDialog / Ime / dialogues systeme
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

// Etat du dialogue : 0 NONE, 1 INITIALIZED, 2 RUNNING, 3 FINISHED
static std::atomic<int> g_msgdlg_status{0};
static int SYSV_ABI hle_sceMsgDialogInitialize() { g_msgdlg_status = 1; return 0; }
static int SYSV_ABI hle_sceMsgDialogOpen(const void* param) {
    (void)param;
    g_msgdlg_status = 3; // valide immediatement
    return 0;
}
static int SYSV_ABI hle_sceMsgDialogClose() { g_msgdlg_status = 1; return 0; }
static int SYSV_ABI hle_sceMsgDialogTerminate() { g_msgdlg_status = 0; return 0; }
static int SYSV_ABI hle_sceMsgDialogUpdateStatus() {
    return g_msgdlg_status.load();
}

static int SYSV_ABI hle_sceMsgDialogGetResult(void* result) {
    if (result) {
        std::memset(result, 0, 16);
        auto* r = static_cast<int32_t*>(result);
        r[1] = 0; // SCE_COMMON_DIALOG_RESULT_OK
        r[2] = 1; // buttonId = YES/OK
    }
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// Dialogue de sauvegarde : aucun dialogue systeme n'est affiche -> statut NONE, resultat OK
static int SYSV_ABI hle_sceSaveDataDialogGetStatus() { return 0; } // SCE_COMMON_DIALOG_STATUS_NONE
static int SYSV_ABI hle_sceSaveDataDialogGetResult(void* result) {
    if (result) std::memset(result, 0, 16);
    return 0;
}

void register_sce_dialog(SyscallManager& mgr) {
    REG_HLE("sceSaveDataDialogGetStatus", hle_sceSaveDataDialogGetStatus);
    REG_HLE("sceCommonDialogIsUsed", hle_sceCommonStubZero); // aucun dialogue systeme ouvert
    REG_HLE("sceSaveDataDialogGetResult", hle_sceSaveDataDialogGetResult);
    REG_HLE("sceCommonDialogInitialize", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataDialogUpdateStatus", hle_sceCommonStubZero);
    REG_HLE("sceSaveDataDialogProgressBarSetValue", hle_sceCommonStubZero);
    REG_HLE("sceImeKeyboardOpen", hle_sceCommonStubZero);
    REG_HLE("sceMsgDialogInitialize", hle_sceMsgDialogInitialize);
    REG_HLE("sceMsgDialogOpen", hle_sceMsgDialogOpen);
    REG_HLE("sceMsgDialogUpdateStatus", hle_sceMsgDialogUpdateStatus);
    REG_HLE("sceMsgDialogGetStatus", hle_sceMsgDialogUpdateStatus);
    REG_HLE("sceMsgDialogGetResult", hle_sceMsgDialogGetResult);
    REG_HLE("sceMsgDialogClose", hle_sceMsgDialogClose);
    REG_HLE("sceMsgDialogTerminate", hle_sceMsgDialogTerminate);
    REG_HLE("sceImeUpdate", hle_sceCommonStubZero);
    REG_HLE("sceWebBrowserDialogInitialize", hle_sceCommonStubZero);
    REG_HLE("sceWebBrowserDialogTerminate", hle_sceCommonStubZero);
}

} // namespace Kernel
