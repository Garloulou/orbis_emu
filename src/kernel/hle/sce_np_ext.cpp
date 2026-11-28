// =========================================================================
// Services PSN (NP) : comportement d'une PS4 hors ligne (compte non connecte).
//
//  - creation de contextes / requetes / handles : identifiants valides (> 0) ;
//  - toute operation reseau : SCE_NP_ERROR_SIGNED_OUT (le jeu passe en local) ;
//  - PollAsync : requete terminee, resultat SIGNED_OUT ;
//  - dialogues NP (boutique, amis, profil, Facebook...) : fermes, "annule" ;
//  - filtre de mots : texte renvoye tel quel (pas de serveur de filtrage) ;
//  - trophees : deblocages enregistres sur disque (trophies.bin) et relus.
// =========================================================================

#include "kernel/hle/hle_internal.h"

#include <filesystem>
#include <fstream>

namespace Kernel {

namespace fs = std::filesystem;

static constexpr int NP_ERR_SIGNED_OUT     = static_cast<int>(0x80550006);
static constexpr int NP_ERR_USER_NOT_FOUND = static_cast<int>(0x80550005);
static constexpr int NP_ERR_INVALID_ARG    = static_cast<int>(0x80550003);
static constexpr int NP_UTIL_NOT_MATCH     = static_cast<int>(0x80550609);
static constexpr int TROPHY_ERR_ICON_NOT_FOUND = static_cast<int>(0x80551622);
static constexpr int TROPHY_ERR_INVALID_ID     = static_cast<int>(0x8055160A);

static std::atomic<int32_t> g_np_next_id{0x100};
static int32_t new_id() { return g_np_next_id.fetch_add(1, std::memory_order_relaxed); }

// --- categories generiques ---------------------------------------------------
static int SYSV_ABI np_new_id() { return new_id(); }          // renvoie l'identifiant cree
static int SYSV_ABI np_ok() { return 0; }                      // suppression / abandon / reglage local
static int SYSV_ABI np_signed_out() { return NP_ERR_SIGNED_OUT; }
// PollAsync(reqId, int* result) : termine (0), resultat = hors ligne
static int SYSV_ABI np_poll(int32_t reqId, int32_t* result) {
    (void)reqId;
    if (result) *result = NP_ERR_SIGNED_OUT;
    return 0;
}
// Fonctions dont l'identifiant est renvoye par un pointeur
static int SYSV_ABI hle_sceNpMatching2CreateContext(const void* param, uint16_t* ctxId) {
    (void)param;
    if (!ctxId) return NP_ERR_INVALID_ARG;
    *ctxId = static_cast<uint16_t>(new_id() & 0x7FFF);
    return 0;
}
static int SYSV_ABI hle_sceNpWebApi2CreateRequest(int32_t userCtx, const char* group, const char* path, const char* method, const void* content, int64_t* reqId) {
    (void)userCtx; (void)group; (void)path; (void)method; (void)content;
    if (!reqId) return NP_ERR_INVALID_ARG;
    *reqId = new_id();
    return 0;
}
static int SYSV_ABI hle_sceNpWebApiCreateRequest(int32_t titleUserCtx, const char* group, const char* path, const char* method, const void* content, int64_t* reqId) {
    return hle_sceNpWebApi2CreateRequest(titleUserCtx, group, path, method, content, reqId);
}
// Statistiques memoire : tout a zero
static int SYSV_ABI np_zero_stats(int32_t ctx, void* stats) {
    (void)ctx;
    if (stats) std::memset(stats, 0, 32);
    return 0;
}
static int SYSV_ABI hle_sceNpMatching2GetMemoryInfo(void* info) { if (info) std::memset(info, 0, 24); return 0; }

// --- comparaison / analyse d'identifiants ---------------------------------
// SceNpId : handle { char data[16]; char term; char dummy[3]; } + opt[8] + reserved[8]
static int SYSV_ABI hle_sceNpCmpNpId(const char* a, const char* b) {
    if (!a || !b) return NP_ERR_INVALID_ARG;
    return std::strncmp(a, b, 16) == 0 ? 0 : NP_UTIL_NOT_MATCH;
}
static int SYSV_ABI hle_sceNpWebApiUtilityParseNpId(const char* json, char* npId) {
    if (!json || !npId) return NP_ERR_INVALID_ARG;
    std::memset(npId, 0, 36);
    const char* s = json;
    while (*s == '"' || *s == ' ') ++s;
    size_t n = 0;
    while (s[n] && s[n] != '"' && n < 16) ++n;
    std::memcpy(npId, s, n);
    return 0;
}

// --- comptes : hors ligne --------------------------------------------------
static int SYSV_ABI hle_sceNpGetAccountIdA(int32_t userId, uint64_t* accountId) {
    (void)userId;
    if (accountId) *accountId = 0;
    return NP_ERR_SIGNED_OUT;
}
static int SYSV_ABI hle_sceNpGetUserIdByAccountId(uint64_t accountId, int32_t* userId) {
    (void)accountId;
    if (userId) *userId = -1;
    return NP_ERR_USER_NOT_FOUND;
}

// --- filtre de mots : pas de filtrage hors ligne -------------------------
static int SYSV_ABI hle_sceNpWordFilterCensorComment(int32_t reqId, const char* comment, char* out, void* option) {
    (void)reqId; (void)option;
    if (!comment) return NP_ERR_INVALID_ARG;
    if (out) std::strcpy(out, comment);
    return 0;
}

// --- dialogues NP : fermes, resultat "annule" -----------------------------
template <int Id>
struct NpDialog {
    static inline std::atomic<int> status{0};
    static int SYSV_ABI init() { status = 1; return 0; }
    static int SYSV_ABI open(const void*) { status = 3; return 0; }
    static int SYSV_ABI update() { return status.load(); }
    static int SYSV_ABI close() { status = 3; return 0; }
    static int SYSV_ABI term() { status = 0; return 0; }
    static int SYSV_ABI result(int32_t* r) { if (!r) return NP_ERR_INVALID_ARG; r[0] = 1; r[1] = 0; return 0; } // USER_CANCELED
};

// --- trophees : deblocages persistants -----------------------------------
static std::mutex g_trophy_mtx;
static uint32_t g_trophy_flags[4] = {0, 0, 0, 0};
static bool g_trophy_loaded = false;
static fs::path trophy_file() { return fs::path(vfs_user_base()) / "trophies.bin"; }
static void trophy_load_locked() {
    if (g_trophy_loaded) return;
    g_trophy_loaded = true;
    std::ifstream f(trophy_file(), std::ios::binary);
    if (f) f.read(reinterpret_cast<char*>(g_trophy_flags), sizeof(g_trophy_flags));
}
static int SYSV_ABI hle_sceNpTrophyUnlockTrophy(int32_t ctx, int32_t handle, int32_t trophyId, int32_t* platinumId) {
    (void)ctx; (void)handle;
    if (trophyId < 0 || trophyId >= 128) return TROPHY_ERR_INVALID_ID;
    {
        std::lock_guard<std::mutex> lk(g_trophy_mtx);
        trophy_load_locked();
        g_trophy_flags[trophyId / 32] |= 1u << (trophyId % 32);
        std::error_code ec;
        fs::create_directories(trophy_file().parent_path(), ec);
        std::ofstream f(trophy_file(), std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(g_trophy_flags), sizeof(g_trophy_flags));
    }
    std::cout << "[Trophee] Debloque : #" << trophyId << "\n";
    if (platinumId) *platinumId = -1; // SCE_NP_TROPHY_INVALID_TROPHY_ID : pas de platine debloque
    return 0;
}
static int SYSV_ABI hle_sceNpTrophyGetTrophyUnlockState(int32_t ctx, int32_t handle, uint32_t* flags, uint32_t* count) {
    (void)ctx; (void)handle;
    std::lock_guard<std::mutex> lk(g_trophy_mtx);
    trophy_load_locked();
    if (flags) std::memcpy(flags, g_trophy_flags, sizeof(g_trophy_flags));
    if (count) {
        uint32_t n = 0;
        for (uint32_t w : g_trophy_flags) n += static_cast<uint32_t>(__builtin_popcount(w));
        *count = n;
    }
    return 0;
}
// SceNpTrophyGameDetails / GameData : la definition des trophees (trophy00.trp) est chiffree ;
// on renvoie les compteurs connus (debloques) et des chaines vides.
static int SYSV_ABI hle_sceNpTrophyGetGameInfo(int32_t ctx, int32_t handle, uint8_t* details, uint8_t* data) {
    (void)ctx; (void)handle;
    std::lock_guard<std::mutex> lk(g_trophy_mtx);
    trophy_load_locked();
    uint32_t unlocked = 0;
    for (uint32_t w : g_trophy_flags) unlocked += static_cast<uint32_t>(__builtin_popcount(w));
    if (details) { uint64_t sz; std::memcpy(&sz, details, 8); std::memset(details + 8, 0, sz > 8 && sz < 0x1000 ? sz - 8 : 0x4A0 - 8); }
    if (data) {
        uint64_t sz; std::memcpy(&sz, data, 8);
        std::memset(data + 8, 0, sz > 8 && sz < 0x100 ? sz - 8 : 0x20 - 8);
        std::memcpy(data + 8, &unlocked, 4); // unlockedTrophies
    }
    return 0;
}
static int SYSV_ABI hle_sceNpTrophyGetGroupInfo(int32_t ctx, int32_t handle, int32_t groupId, uint8_t* details, uint8_t* data) {
    (void)groupId;
    return hle_sceNpTrophyGetGameInfo(ctx, handle, details, data);
}
// SceNpTrophyData : { size_t size; int32 trophyId; bool unlocked; uint8 reserved[3]; SceRtcTick timestamp; }
static int SYSV_ABI hle_sceNpTrophyGetTrophyInfo(int32_t ctx, int32_t handle, int32_t trophyId, uint8_t* details, uint8_t* data) {
    (void)ctx; (void)handle;
    if (trophyId < 0 || trophyId >= 128) return TROPHY_ERR_INVALID_ID;
    bool unlocked;
    {
        std::lock_guard<std::mutex> lk(g_trophy_mtx);
        trophy_load_locked();
        unlocked = (g_trophy_flags[trophyId / 32] >> (trophyId % 32)) & 1u;
    }
    if (details) {
        uint64_t sz; std::memcpy(&sz, details, 8);
        std::memset(details + 8, 0, sz > 8 && sz < 0x1000 ? sz - 8 : 0x498 - 8);
        std::memcpy(details + 8, &trophyId, 4);
        const int32_t group = -1;
        std::memcpy(details + 16, &group, 4);
    }
    if (data) {
        uint64_t sz; std::memcpy(&sz, data, 8);
        std::memset(data + 8, 0, sz > 8 && sz < 0x100 ? sz - 8 : 0x18 - 8);
        std::memcpy(data + 8, &trophyId, 4);
        data[12] = unlocked ? 1 : 0;
    }
    return 0;
}
static int SYSV_ABI np_trophy_icon(int32_t ctx, int32_t handle, void* buf, size_t* size) {
    (void)ctx; (void)handle; (void)buf;
    if (size) *size = 0;
    return TROPHY_ERR_ICON_NOT_FOUND;
}
static int SYSV_ABI np_trophy_icon_id(int32_t ctx, int32_t handle, int32_t id, void* buf, size_t* size) {
    (void)id;
    return np_trophy_icon(ctx, handle, buf, size);
}

// =========================================================================
// Enregistrement
// =========================================================================
void register_sce_np_ext(SyscallManager& mgr) {
    // Identifiants crees (valeur de retour)
    for (const char* n : {
             "sceNpAuthCreateRequest", "sceNpCreateRequest", "sceNpLookupCreateRequest", "sceNpLookupCreateTitleCtx",
             "sceNpLookupCreateTitleCtxA", "sceNpScoreCreateNpTitleCtx", "sceNpScoreCreateNpTitleCtxA", "sceNpScoreCreateRequest",
             "sceNpSnsFacebookCreateRequest", "sceNpTssCreateNpTitleCtxA", "sceNpTusCreateNpTitleCtx", "sceNpTusCreateNpTitleCtxA",
             "sceNpTusCreateRequest", "sceNpWebApiCreateHandle", "sceNpWebApiCreatePushEventFilter",
             "sceNpWebApiCreateServicePushEventFilter", "sceNpWebApiCreateExtdPushEventFilter", "sceNpWordFilterCreateTitleCtx",
             "sceNpWordFilterCreateTitleCtxA", "sceNpWordFilterCreateRequest", "sceNpWordFilterCreateAsyncRequest",
             "sceNpInGameMessageInitialize", "sceNpInGameMessageCreateHandle", "sceNpBandwidthTestInitStart",
             "sceNpWebApi2Initialize", "sceNpRegisterStateCallbackForToolkit"})
        REG_HLE(n, np_new_id);
    REG_HLE("sceNpMatching2CreateContext", hle_sceNpMatching2CreateContext);
    REG_HLE("sceNpMatching2CreateContextA", hle_sceNpMatching2CreateContext);
    REG_HLE("sceNpWebApi2CreateRequest", hle_sceNpWebApi2CreateRequest);
    REG_HLE("sceNpWebApiCreateRequest", hle_sceNpWebApiCreateRequest);

    // Suppressions, abandons, enregistrements de rappels, reglages locaux
    for (const char* n : {
             "sceNpAuthAbortRequest", "sceNpAuthDeleteRequest", "sceNpBandwidthTestAbort", "sceNpCheckCallbackForLib",
             "sceNpCommerceHidePsStoreIcon", "sceNpCommerceShowPsStoreIcon", "sceNpInGameMessageDeleteHandle",
             "sceNpInGameMessageTerminate", "sceNpLookupDeleteRequest", "sceNpLookupDeleteTitleCtx",
             "sceNpMatching2AbortContextStart", "sceNpMatching2ContextStop", "sceNpMatching2DestroyContext",
             "sceNpMatching2Initialize", "sceNpMatching2Terminate", "sceNpMatching2RegisterContextCallback",
             "sceNpMatching2RegisterRoomEventCallback", "sceNpMatching2RegisterRoomMessageCallback",
             "sceNpMatching2RegisterSignalingCallback", "sceNpMatching2SetDefaultRequestOptParam",
             "sceNpMatching2SetSignalingOptParam", "sceNpScoreAbortRequest", "sceNpScoreDeleteNpTitleCtx",
             "sceNpScoreDeleteRequest", "sceNpScoreSetPlayerCharacterId", "sceNpSnsFacebookDeleteRequest",
             "sceNpTrophyAbortHandle", "sceNpTrophyCaptureScreenshot", "sceNpTrophyShowTrophyList", "sceNpTusAbortRequest",
             "sceNpTusDeleteNpTitleCtx", "sceNpTusDeleteRequest", "sceNpUnregisterStateCallback",
             "sceNpUnregisterStateCallbackA", "sceNpUnregisterStateCallbackForToolkit", "sceNpWebApi2DeleteRequest",
             "sceNpWebApi2DeleteUserContext", "sceNpWebApi2Terminate", "sceNpWebApiAbortRequest",
             "sceNpWebApiAddHttpRequestHeader", "sceNpWebApiDeleteContext", "sceNpWebApiDeleteExtdPushEventFilter",
             "sceNpWebApiDeleteHandle", "sceNpWebApiDeletePushEventFilter", "sceNpWebApiDeleteRequest",
             "sceNpWebApiDeleteServicePushEventFilter", "sceNpWebApiRegisterExtdPushEventCallbackA",
             "sceNpWebApiRegisterPushEventCallback", "sceNpWebApiRegisterServicePushEventCallback",
             "sceNpWebApiUnregisterExtdPushEventCallback", "sceNpWebApiUnregisterPushEventCallback",
             "sceNpWebApiUnregisterServicePushEventCallback", "sceNpWordFilterAbortRequest",
             "sceNpWordFilterDeleteRequest", "sceNpWordFilterDeleteTitleCtx"})
        REG_HLE(n, np_ok);

    // Operations reseau : compte hors ligne
    for (const char* n : {
             "sceNpAuthGetAuthorizationCode", "sceNpAuthGetAuthorizationCodeA", "sceNpAuthGetAuthorizationCodeV3",
             "sceNpAuthGetIdTokenA", "sceNpBandwidthTestGetStatus", "sceNpBandwidthTestShutdown", "sceNpGetAccountCountry",
             "sceNpGetAccountDateOfBirth", "sceNpGetParentalControlInfoA", "sceNpInGameMessagePrepare",
             "sceNpInGameMessagePrepareA", "sceNpInGameMessageSendData", "sceNpInGameMessageSendDataA", "sceNpLookupNpId",
             "sceNpMatching2ContextStart", "sceNpMatching2CreateJoinRoom", "sceNpMatching2CreateJoinRoomA",
             "sceNpMatching2GetRoomDataExternalList", "sceNpMatching2GetRoomDataInternal",
             "sceNpMatching2GetRoomMemberDataExternalList", "sceNpMatching2GetRoomMemberDataInternal",
             "sceNpMatching2GetRoomMemberIdListLocal", "sceNpMatching2GetRoomPasswordLocal", "sceNpMatching2GetServerId",
             "sceNpMatching2GetSignalingOptParamLocal", "sceNpMatching2GetUserInfoList", "sceNpMatching2GetUserInfoListA",
             "sceNpMatching2GetWorldInfoList", "sceNpMatching2JoinRoom", "sceNpMatching2JoinRoomA",
             "sceNpMatching2KickoutRoomMember", "sceNpMatching2LeaveRoom", "sceNpMatching2SearchRoom",
             "sceNpMatching2SendRoomChatMessage", "sceNpMatching2SendRoomMessage", "sceNpMatching2SetRoomDataExternal",
             "sceNpMatching2SetRoomDataInternal", "sceNpMatching2SetRoomMemberDataInternal", "sceNpMatching2SetUserInfo",
             "sceNpMatching2SignalingGetConnectionInfo", "sceNpMatching2SignalingGetConnectionInfoA",
             "sceNpMatching2SignalingGetConnectionStatus", "sceNpMatching2SignalingGetPingInfo",
             "sceNpScoreGetBoardInfo", "sceNpScoreGetFriendsRanking", "sceNpScoreGetFriendsRankingA",
             "sceNpScoreGetFriendsRankingAsync", "sceNpScoreGetFriendsRankingForCrossSave", "sceNpScoreGetGameData",
             "sceNpScoreGetGameDataByAccountId", "sceNpScoreGetGameDataByAccountIdAsync", "sceNpScoreGetRankingByAccountId",
             "sceNpScoreGetRankingByAccountIdAsync", "sceNpScoreGetRankingByAccountIdForCrossSave",
             "sceNpScoreGetRankingByAccountIdPcId", "sceNpScoreGetRankingByAccountIdPcIdForCrossSave",
             "sceNpScoreGetRankingByNpId", "sceNpScoreGetRankingByNpIdAsync", "sceNpScoreGetRankingByRange",
             "sceNpScoreGetRankingByRangeA", "sceNpScoreGetRankingByRangeAAsync", "sceNpScoreGetRankingByRangeAsync",
             "sceNpScoreGetRankingByRangeForCrossSave", "sceNpScoreRecordGameData", "sceNpScoreRecordGameDataAsync",
             "sceNpScoreRecordScore", "sceNpScoreRecordScoreAsync", "sceNpSnsFacebookGetAccessToken", "sceNpTssGetData",
             "sceNpTusAddAndGetVariableA", "sceNpTusAddAndGetVariableAVUser", "sceNpTusAddAndGetVariableForCrossSave",
             "sceNpTusAddAndGetVariableForCrossSaveVUser", "sceNpTusDeleteMultiSlotDataA", "sceNpTusDeleteMultiSlotDataVUser",
             "sceNpTusGetData", "sceNpTusGetDataA", "sceNpTusGetDataAVUser", "sceNpTusGetDataForCrossSave",
             "sceNpTusGetDataForCrossSaveAsync", "sceNpTusGetDataForCrossSaveVUser", "sceNpTusGetDataVUser",
             "sceNpTusGetFriendsDataStatusA", "sceNpTusGetFriendsDataStatusForCrossSave", "sceNpTusGetFriendsVariableA",
             "sceNpTusGetFriendsVariableForCrossSave", "sceNpTusGetMultiSlotVariable", "sceNpTusGetMultiSlotVariableA",
             "sceNpTusGetMultiSlotVariableAVUser", "sceNpTusGetMultiSlotVariableForCrossSave",
             "sceNpTusGetMultiSlotVariableForCrossSaveVUser", "sceNpTusGetMultiSlotVariableVUser",
             "sceNpTusGetMultiUserDataStatusA", "sceNpTusGetMultiUserDataStatusAVUser",
             "sceNpTusGetMultiUserDataStatusForCrossSave", "sceNpTusGetMultiUserDataStatusForCrossSaveVUser",
             "sceNpTusGetMultiUserVariableA", "sceNpTusGetMultiUserVariableAVUser", "sceNpTusGetMultiUserVariableForCrossSave",
             "sceNpTusGetMultiUserVariableForCrossSaveVUser", "sceNpTusSetData", "sceNpTusSetDataA", "sceNpTusSetDataAAsync",
             "sceNpTusSetDataAVUser", "sceNpTusSetDataVUser", "sceNpTusSetMultiSlotVariable", "sceNpTusSetMultiSlotVariableA",
             "sceNpTusSetMultiSlotVariableVUser", "sceNpTusTryAndSetVariableA", "sceNpTusTryAndSetVariableAVUser",
             "sceNpTusTryAndSetVariableForCrossSave", "sceNpTusTryAndSetVariableForCrossSaveVUser",
             "sceNpWebApi2CreateUserContext", "sceNpWebApi2GetHttpResponseHeaderValue",
             "sceNpWebApi2GetHttpResponseHeaderValueLength", "sceNpWebApi2ReadData", "sceNpWebApi2SendRequest",
             "sceNpWebApiCreateContext", "sceNpWebApiCreateContextA", "sceNpWebApiGetHttpResponseHeaderValue",
             "sceNpWebApiGetHttpResponseHeaderValueLength", "sceNpWebApiGetHttpStatusCode", "sceNpWebApiReadData",
             "sceNpWebApiSendRequest", "sceNpWebApiSendRequest2"})
        REG_HLE(n, np_signed_out);

    for (const char* n : {"sceNpLookupPollAsync", "sceNpScorePollAsync", "sceNpTusPollAsync", "sceNpWordFilterPollAsync"})
        REG_HLE(n, np_poll);
    REG_HLE("sceNpMatching2GetMemoryInfo", hle_sceNpMatching2GetMemoryInfo);
    REG_HLE("sceNpMatching2GetSslMemoryInfo", hle_sceNpMatching2GetMemoryInfo);
    REG_HLE("sceNpWebApiGetMemoryPoolStats", np_zero_stats);
    REG_HLE("sceNpInGameMessageGetMemoryPoolStatistics", np_zero_stats);
    REG_HLE("sceNpCmpNpId", hle_sceNpCmpNpId);
    REG_HLE("sceNpWebApiUtilityParseNpId", hle_sceNpWebApiUtilityParseNpId);
    REG_HLE("sceNpGetAccountIdA", hle_sceNpGetAccountIdA);
    REG_HLE("sceNpGetUserIdByAccountId", hle_sceNpGetUserIdByAccountId);
    REG_HLE("sceNpWordFilterCensorComment", hle_sceNpWordFilterCensorComment);
    REG_HLE("sceNpWordFilterSanitizeComment", hle_sceNpWordFilterCensorComment);

    // Dialogues NP
    using CommerceDlg = NpDialog<1>; using FriendDlg = NpDialog<2>; using ProfileDlg = NpDialog<3>; using FbDlg = NpDialog<4>;
    REG_HLE("sceNpCommerceDialogInitialize", CommerceDlg::init); REG_HLE("sceNpCommerceDialogOpen", CommerceDlg::open);
    REG_HLE("sceNpCommerceDialogUpdateStatus", CommerceDlg::update); REG_HLE("sceNpCommerceDialogClose", CommerceDlg::close);
    REG_HLE("sceNpCommerceDialogTerminate", CommerceDlg::term); REG_HLE("sceNpCommerceDialogGetResult", CommerceDlg::result);
    REG_HLE("sceNpFriendListDialogOpen", FriendDlg::open); REG_HLE("sceNpFriendListDialogGetStatus", FriendDlg::update);
    REG_HLE("sceNpFriendListDialogTerminate", FriendDlg::term); REG_HLE("sceNpFriendListDialogGetResult", FriendDlg::result);
    REG_HLE("sceNpProfileDialogInitialize", ProfileDlg::init); REG_HLE("sceNpProfileDialogOpen", ProfileDlg::open);
    REG_HLE("sceNpProfileDialogOpenA", ProfileDlg::open); REG_HLE("sceNpProfileDialogUpdateStatus", ProfileDlg::update);
    REG_HLE("sceNpProfileDialogGetStatus", ProfileDlg::update); REG_HLE("sceNpProfileDialogTerminate", ProfileDlg::term);
    REG_HLE("sceNpProfileDialogGetResult", ProfileDlg::result);
    REG_HLE("sceNpSnsFacebookDialogInitialize", FbDlg::init); REG_HLE("sceNpSnsFacebookDialogOpen", FbDlg::open);
    REG_HLE("sceNpSnsFacebookDialogUpdateStatus", FbDlg::update); REG_HLE("sceNpSnsFacebookDialogTerminate", FbDlg::term);
    REG_HLE("sceNpSnsFacebookDialogGetResult", FbDlg::result);

    // Trophees
    REG_HLE("sceNpTrophyUnlockTrophy", hle_sceNpTrophyUnlockTrophy);
    REG_HLE("sceNpTrophyGetTrophyUnlockState", hle_sceNpTrophyGetTrophyUnlockState);
    REG_HLE("sceNpTrophyGetGameInfo", hle_sceNpTrophyGetGameInfo);
    REG_HLE("sceNpTrophyGetGroupInfo", hle_sceNpTrophyGetGroupInfo);
    REG_HLE("sceNpTrophyGetTrophyInfo", hle_sceNpTrophyGetTrophyInfo);
    REG_HLE("sceNpTrophyGetGameIcon", np_trophy_icon);
    REG_HLE("sceNpTrophyGetGroupIcon", np_trophy_icon_id);
    REG_HLE("sceNpTrophyGetTrophyIcon", np_trophy_icon_id);
}

} // namespace Kernel
