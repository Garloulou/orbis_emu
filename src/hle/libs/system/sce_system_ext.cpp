// =========================================================================
// Services systeme complementaires : noyau (fuseau, debug, sandbox), services
// systeme / utilisateur, VideoOut (curseur), RTC, Audio3d, AJM, peripheriques
// absents d'un PC (camera, Move, PS VR / VR tracker), Razor / GnmValidate,
// RemotePlay, capture d'ecran, Social Screen et dialogues systeme.
//
// Les peripheriques absents renvoient les codes d'erreur du SDK pour "non
// connecte / poignee invalide", comme une PS4 sans ces accessoires. Les
// dialogues systeme (pas d'interface) se terminent aussitot avec un resultat.
// =========================================================================

#include "hle/hle_internal.h"

#include <cmath>
#include <ctime>

namespace Kernel {

// Appel d'une autre fonction HLE par son nom (ABI System V)
template <typename Fn>
static Fn hle_fn(const char* name) {
    auto* sm = SyscallManager::instance();
    if (!sm) return nullptr;
    bool ok = false;
    const uintptr_t a = sm->resolve(name, &ok);
    return ok ? reinterpret_cast<Fn>(a) : nullptr;
}

// =========================================================================
// Noyau
// =========================================================================
struct SceKernelTimezone { int32_t tz_minuteswest; int32_t tz_dsttime; };
static void host_tz(int32_t& minutes_west, int32_t& dst) {
#ifdef _WIN32
    long tz = 0; int dl = 0;
#if defined(__MINGW32__) && !defined(_UCRT)
    tz = _timezone;
    dl = _daylight;
#else
    _get_timezone(&tz);
    _get_daylight(&dl);
#endif
    minutes_west = static_cast<int32_t>(tz / 60);
    const std::time_t now = std::time(nullptr);
    std::tm lt{};
    localtime_s(&lt, &now);
    dst = (dl && lt.tm_isdst > 0) ? 1 : 0;
#else
    minutes_west = 0; dst = 0;
#endif
}
static int SYSV_ABI hle_sceKernelGettimezone(SceKernelTimezone* tz) {
    if (!tz) return -0x7FFDFFEA;
    host_tz(tz->tz_minuteswest, tz->tz_dsttime);
    return 0;
}
// sceKernelConvertUtcToLocaltime(utc, *local, *tz, *dstsec)
static int SYSV_ABI hle_sceKernelConvertUtcToLocaltime(int64_t utc, int64_t* local, SceKernelTimezone* tz, int32_t* dst_sec) {
    int32_t mw = 0, dst = 0;
    host_tz(mw, dst);
    if (tz) { tz->tz_minuteswest = mw; tz->tz_dsttime = dst; }
    if (dst_sec) *dst_sec = dst ? 3600 : 0;
    if (local) *local = utc - static_cast<int64_t>(mw) * 60 + (dst ? 3600 : 0);
    return 0;
}
// sceKernelConvertLocaltimeToUtc(local, unk, *utc, *tz, *dstsec)
static int SYSV_ABI hle_sceKernelConvertLocaltimeToUtc(int64_t local, int64_t unk, int64_t* utc, SceKernelTimezone* tz, int32_t* dst_sec) {
    (void)unk;
    int32_t mw = 0, dst = 0;
    host_tz(mw, dst);
    if (tz) { tz->tz_minuteswest = mw; tz->tz_dsttime = dst; }
    if (dst_sec) *dst_sec = dst ? 3600 : 0;
    if (utc) *utc = local + static_cast<int64_t>(mw) * 60 - (dst ? 3600 : 0);
    return 0;
}
static int SYSV_ABI hle_sceKernelDebugOutText(int channel, const char* text) {
    (void)channel;
    if (text) { std::cout << "[DebugOut] " << text; if (!*text || text[std::strlen(text) - 1] != '\n') std::cout << "\n"; }
    return 0;
}
static int SYSV_ABI hle_sceKernelIsInSandbox() { return 1; }   // une application est toujours en sandbox
static int SYSV_ABI hle_sceKernelIsProspero() { return 0; }    // PS4 (pas PS5)
static std::atomic<uint32_t> g_gpo{0};
static int SYSV_ABI hle_sceKernelSetGPO(uint32_t v) { g_gpo.store(v); return 0; } // LED de debug des kits
static int SYSV_ABI hle_sceKernelSleep(uint32_t seconds) {
    auto usleep = hle_fn<int (SYSV_ABI*)(uint32_t)>("sceKernelUsleep");
    for (uint32_t s = 0; s < seconds; ++s) { if (usleep) usleep(1000000); else std::this_thread::sleep_for(std::chrono::seconds(1)); }
    return 0;
}
static const char* SYSV_ABI hle_sceKernelGetFsSandboxRandomWord() {
    static const char word[] = "orbisemu00"; // nom du dossier sandbox (/mnt/sandbox/<word>)
    return word;
}

// =========================================================================
// Services systeme / utilisateur
// =========================================================================
static std::atomic<int> g_music_player_disabled{0};
static std::atomic<int> g_suspend_dialog_enabled{1};
static int SYSV_ABI hle_sceSystemServiceDisableMusicPlayer() { g_music_player_disabled = 1; return 0; }
static int SYSV_ABI hle_sceSystemServiceReenableMusicPlayer() { g_music_player_disabled = 0; return 0; }
static int SYSV_ABI hle_sceSystemServiceEnableSuspendConfirmationDialog() { g_suspend_dialog_enabled = 1; return 0; }
static int SYSV_ABI hle_sceSystemServiceDisableSuspendConfirmationDialog() { g_suspend_dialog_enabled = 0; return 0; }
// PowerTick : empeche la mise en veille (ici : celle de l'ordinateur hote)
static int SYSV_ABI hle_sceSystemServicePowerTick() {
#ifdef _WIN32
    SetThreadExecutionState(ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
#endif
    return 0;
}
// Pages de reglages systeme : pas d'interface systeme, retour immediat
static int SYSV_ABI hle_sceSystemServiceShowControllerSettings() { return 0; }
static int SYSV_ABI hle_sceSystemServiceShowDisplaySafeAreaSettings() { return 0; }

using UserEventCb = void (SYSV_ABI*)(const void* event, void* arg);
static std::mutex g_user_cb_mtx;
static UserEventCb g_user_cb = nullptr;
static void* g_user_cb_arg = nullptr;
static int SYSV_ABI hle_sceUserServiceRegisterEventCallback(UserEventCb cb, void* arg) {
    std::lock_guard<std::mutex> lk(g_user_cb_mtx);
    g_user_cb = cb; g_user_cb_arg = arg;
    return 0;
}
static int SYSV_ABI hle_sceUserServiceUnregisterEventCallback() {
    std::lock_guard<std::mutex> lk(g_user_cb_mtx);
    g_user_cb = nullptr; g_user_cb_arg = nullptr;
    return 0;
}

// =========================================================================
// VideoOut : options de configuration et curseur materiel
// =========================================================================
static int SYSV_ABI hle_sceVideoOutConfigureOptionsInitialize_(void* opts, size_t size) {
    if (!opts) return static_cast<int>(0x80290002);
    std::memset(opts, 0, size ? std::min<size_t>(size, 64) : 16);
    return 0;
}
struct VoCursor { bool enabled = false; uint32_t x = 0, y = 0; };
static std::mutex g_cursor_mtx;
static VoCursor g_cursors[2];
static int SYSV_ABI hle_sceVideoOutCursorEnable(int32_t handle, int32_t index, const void* image, uint32_t addrHi) {
    (void)handle; (void)image; (void)addrHi;
    if (index < 0 || index > 1) return static_cast<int>(0x80290002);
    std::lock_guard<std::mutex> lk(g_cursor_mtx);
    g_cursors[index].enabled = true;
    return 0;
}
static int SYSV_ABI hle_sceVideoOutCursorDisable(int32_t handle, int32_t index) {
    (void)handle;
    if (index < 0 || index > 1) return static_cast<int>(0x80290002);
    std::lock_guard<std::mutex> lk(g_cursor_mtx);
    g_cursors[index].enabled = false;
    return 0;
}
static int SYSV_ABI hle_sceVideoOutCursorSetPosition(int32_t handle, int32_t index, uint32_t x, uint32_t y) {
    (void)handle;
    if (index < 0 || index > 1) return static_cast<int>(0x80290002);
    std::lock_guard<std::mutex> lk(g_cursor_mtx);
    g_cursors[index].x = x; g_cursors[index].y = y;
    return 0;
}

// =========================================================================
// RTC : ticks = microsecondes depuis 0001-01-01 00:00:00 UTC
// =========================================================================
struct SceRtcDateTime { uint16_t year, month, day, hour, minute, second; uint32_t microsecond; };
static constexpr uint64_t RTC_UNIX_EPOCH_TICK = 62135596800ULL * 1000000ULL;
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}
static void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
}
static int64_t unix_from_dt(const SceRtcDateTime& t) {
    return days_from_civil(t.year, t.month, t.day) * 86400 + t.hour * 3600 + t.minute * 60 + t.second;
}
static int SYSV_ABI hle_sceRtcGetTick(const SceRtcDateTime* t, uint64_t* tick) {
    if (!t || !tick) return static_cast<int>(0x80B50002);
    if (t->month < 1 || t->month > 12 || t->day < 1 || t->day > 31) return static_cast<int>(0x80B50008);
    *tick = RTC_UNIX_EPOCH_TICK + static_cast<uint64_t>(unix_from_dt(*t) * 1000000LL) + t->microsecond;
    return 0;
}
static int SYSV_ABI hle_sceRtcSetTick(SceRtcDateTime* t, const uint64_t* tick) {
    if (!t || !tick) return static_cast<int>(0x80B50002);
    const int64_t us = static_cast<int64_t>(*tick) - static_cast<int64_t>(RTC_UNIX_EPOCH_TICK);
    int64_t secs = us / 1000000, frac = us % 1000000;
    if (frac < 0) { frac += 1000000; --secs; }
    int64_t days = secs / 86400, rem = secs % 86400;
    if (rem < 0) { rem += 86400; --days; }
    int64_t y; unsigned m, d;
    civil_from_days(days, y, m, d);
    t->year = static_cast<uint16_t>(y); t->month = static_cast<uint16_t>(m); t->day = static_cast<uint16_t>(d);
    t->hour = static_cast<uint16_t>(rem / 3600); t->minute = static_cast<uint16_t>((rem % 3600) / 60);
    t->second = static_cast<uint16_t>(rem % 60); t->microsecond = static_cast<uint32_t>(frac);
    return 0;
}
static int SYSV_ABI hle_sceRtcGetTime_t(const SceRtcDateTime* t, int64_t* out) {
    if (!t || !out) return static_cast<int>(0x80B50002);
    *out = unix_from_dt(*t);
    return 0;
}
static uint32_t SYSV_ABI hle_sceRtcGetTickResolution() { return 1000000; }
static int SYSV_ABI hle_sceRtcGetCurrentNetworkTick(uint64_t* tick) {
    if (!tick) return static_cast<int>(0x80B50002);
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    *tick = RTC_UNIX_EPOCH_TICK + static_cast<uint64_t>(us);
    return 0;
}
static int SYSV_ABI hle_sceRtcConvertUtcToLocalTime(const uint64_t* utc, uint64_t* local) {
    if (!utc || !local) return static_cast<int>(0x80B50002);
    int32_t mw = 0, dst = 0;
    host_tz(mw, dst);
    *local = *utc + static_cast<uint64_t>((-static_cast<int64_t>(mw) * 60 + (dst ? 3600 : 0)) * 1000000LL);
    return 0;
}
static int SYSV_ABI hle_sceRtcTickAddSeconds(uint64_t* out, const uint64_t* in, int64_t add) {
    if (!out || !in) return static_cast<int>(0x80B50002);
    *out = *in + static_cast<uint64_t>(add * 1000000LL);
    return 0;
}
// sceRtcParseDateTime(tick*, "YYYY-MM-DD[T ]hh:mm:ss[.ffffff][Z|+hh:mm]")
static int SYSV_ABI hle_sceRtcParseDateTime(uint64_t* tick, const char* s) {
    if (!tick || !s) return static_cast<int>(0x80B50002);
    int Y = 0, M = 0, D = 0, h = 0, mi = 0, se = 0, n = 0;
    if (std::sscanf(s, "%d-%d-%d%n", &Y, &M, &D, &n) < 3) return static_cast<int>(0x80B50010);
    const char* p = s + n;
    if (*p == 'T' || *p == 't' || *p == ' ') {
        ++p;
        int n2 = 0;
        if (std::sscanf(p, "%d:%d:%d%n", &h, &mi, &se, &n2) >= 2) p += n2;
    }
    uint32_t us = 0;
    if (*p == '.') { ++p; int digits = 0; while (*p >= '0' && *p <= '9') { if (digits < 6) { us = us * 10 + static_cast<uint32_t>(*p - '0'); ++digits; } ++p; } while (digits++ < 6) us *= 10; }
    int64_t off = 0;
    if (*p == '+' || *p == '-') { int oh = 0, om = 0; std::sscanf(p + 1, "%d:%d", &oh, &om); off = (oh * 3600 + om * 60) * (*p == '-' ? -1 : 1); }
    SceRtcDateTime t{static_cast<uint16_t>(Y), static_cast<uint16_t>(M), static_cast<uint16_t>(D), static_cast<uint16_t>(h), static_cast<uint16_t>(mi), static_cast<uint16_t>(se), us};
    uint64_t tk = 0;
    const int r = hle_sceRtcGetTick(&t, &tk);
    if (r) return r;
    *tick = tk - static_cast<uint64_t>(off * 1000000LL);
    return 0;
}

// =========================================================================
// Audio : Audio3d route vers les ports AudioOut, mixage pad, micro absent
// =========================================================================
struct SceAudio3dOpenParameters { size_t szSizeThis; uint32_t uiGranularity; uint32_t eRate; uint32_t uiMaxObjects; uint32_t uiQueueDepth; uint32_t eBufferMode; uint32_t uiNumBeds; };
static int SYSV_ABI hle_sceAudio3dGetDefaultOpenParameters(SceAudio3dOpenParameters* p) {
    if (!p) return static_cast<int>(0x80EA0003);
    p->szSizeThis = sizeof(*p);
    p->uiGranularity = 256;
    p->eRate = 0;          // 48 kHz
    p->uiMaxObjects = 512;
    p->uiQueueDepth = 2;
    p->eBufferMode = 2;    // ADVANCE_AND_PUSH
    p->uiNumBeds = 2;
    return 0;
}
struct A3dPort { uint32_t depth = 2; uint32_t level = 0; };
static std::mutex g_a3d_mtx;
static std::unordered_map<uint32_t, A3dPort> g_a3d_ports;
static int SYSV_ABI hle_sceAudio3dPortPush(uint32_t port, uint32_t blocking) {
    (void)blocking;
    std::lock_guard<std::mutex> lk(g_a3d_mtx);
    auto& p = g_a3d_ports[port];
    if (p.level < p.depth) ++p.level;
    return 0;
}
static int SYSV_ABI hle_sceAudio3dPortAdvance(uint32_t port) {
    std::lock_guard<std::mutex> lk(g_a3d_mtx);
    auto& p = g_a3d_ports[port];
    if (p.level) --p.level;
    return 0;
}
static int SYSV_ABI hle_sceAudio3dPortFlush(uint32_t port) {
    std::lock_guard<std::mutex> lk(g_a3d_mtx);
    g_a3d_ports[port].level = 0;
    return 0;
}
static int SYSV_ABI hle_sceAudio3dPortGetQueueLevel(uint32_t port, uint32_t* level, uint32_t* available) {
    std::lock_guard<std::mutex> lk(g_a3d_mtx);
    auto& p = g_a3d_ports[port];
    if (level) *level = p.level;
    if (available) *available = p.depth - p.level;
    return 0;
}
static int SYSV_ABI hle_sceAudio3dObjectUnreserve(uint32_t port, uint32_t object) { (void)port; (void)object; return 0; }
// Les sorties "AudioOut" d'Audio3d sont de vrais ports AudioOut
static int SYSV_ABI hle_sceAudio3dAudioOutOpen(uint32_t port, int32_t userId, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param) {
    (void)port; (void)freq;
    auto open = hle_fn<int (SYSV_ABI*)(int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t)>("sceAudioOutOpen");
    return open ? open(userId, type, index, len, 48000, param) : static_cast<int>(0x80260005);
}
static int SYSV_ABI hle_sceAudio3dAudioOutClose(uint32_t port, int32_t handle) {
    (void)port;
    auto close = hle_fn<int (SYSV_ABI*)(int32_t)>("sceAudioOutClose");
    return close ? close(handle) : 0;
}
static int SYSV_ABI hle_sceAudio3dAudioOutOutputs(uint32_t port, void* params, uint32_t num) {
    (void)port;
    auto outs = hle_fn<int (SYSV_ABI*)(void*, uint32_t)>("sceAudioOutOutputs");
    return outs ? outs(params, num) : 0;
}
static int SYSV_ABI hle_sceAudioOutSetMixLevelPadSpk(int32_t handle, int32_t level) { (void)handle; (void)level; return 0; }
static int SYSV_ABI hle_sceAudioInGetSilentState(int32_t handle) { (void)handle; return static_cast<int>(0x80260109); } // pas de micro

// AJM : messages d'erreur
static int SYSV_ABI hle_sceAjmStrError(int32_t code, char* buf, size_t size) {
    if (!buf || !size) return static_cast<int>(0x80930005);
    std::snprintf(buf, size, "SCE_AJM_ERROR 0x%08X", static_cast<uint32_t>(code));
    return 0;
}
static int SYSV_ABI hle_sceAjmBatchErrorDump(const void* err, int32_t num) {
    std::cout << "[AJM] BatchErrorDump : " << num << " erreur(s) (" << err << ")\n";
    return 0;
}

// =========================================================================
// Peripheriques absents : camera, Move, PS VR (Hmd), VR tracker
// =========================================================================
static constexpr int CAMERA_ERR_NOT_OPEN = static_cast<int>(0x802E0004);
static int SYSV_ABI hle_camera_not_open() { return CAMERA_ERR_NOT_OPEN; }
static int SYSV_ABI hle_sceCameraIsValidFrameData(int32_t handle, const void* frame) { (void)handle; (void)frame; return 0; } // jamais de trame valide
static constexpr int MOVE_ERR_INVALID_HANDLE = static_cast<int>(0x80EE0004);
static int SYSV_ABI hle_move_invalid_handle() { return MOVE_ERR_INVALID_HANDLE; }
static int SYSV_ABI hle_sceMoveTerm() { return 0; }
static constexpr int HMD_ERR_NOT_CONNECTED = static_cast<int>(0x81110007);
static int SYSV_ABI hle_hmd_not_connected() { return HMD_ERR_NOT_CONNECTED; }
// Reprojection : aucun casque -> configuration acceptee, rien a afficher
static int SYSV_ABI hle_sceHmdReprojectionQueryAlign() { return 0x100; }
static int SYSV_ABI hle_sceHmdReprojectionQueryOnionSize() { return 0x100000; }
static int SYSV_ABI hle_sceHmdReprojectionQueryGarlicSize() { return 0x100000; }
static int SYSV_ABI hle_hmd_reproj_ok() { return 0; }
static constexpr int VRTRACKER_ERR_NOT_CONNECTED = static_cast<int>(0x81120013);
static int SYSV_ABI hle_vrtracker_ok() { return 0; }
static int SYSV_ABI hle_vrtracker_not_connected() { return VRTRACKER_ERR_NOT_CONNECTED; }

// =========================================================================
// Outils GPU : Razor (profileur) absent, GnmValidate desactive
// =========================================================================
static int SYSV_ABI hle_sceRazorIsLoaded() { return 0; }
static int SYSV_ABI hle_razor_not_loaded() { return static_cast<int>(0x80020016); } // EINVAL : Razor non charge
static int SYSV_ABI hle_gnm_validate_ok() { return 0; }
static int SYSV_ABI hle_sceGnmValidateOnSubmitEnabled() { return 0; } // validation non active
static int SYSV_ABI hle_sceGnmValidateGetVersion() { return 0x00010000; }
static int SYSV_ABI hle_sceGnmValidateGetDiagnostics(uint32_t* count, void* diags) { (void)diags; if (count) *count = 0; return 0; }
static int SYSV_ABI hle_sceGnmValidateGetDiagnosticInfo(int32_t id, void* info) { (void)id; (void)info; return static_cast<int>(0x80D11000); }
// Paquets GNM : remplit la zone reservee par un NOP PM4 de la bonne longueur
static int write_pm4_nop(uint32_t* cmd, uint32_t numdw) {
    if (!cmd || numdw < 2) return -1;
    cmd[0] = 0xC0001000u | ((numdw - 2) << 16); // PKT3 NOP, count = numdw - 2
    for (uint32_t i = 1; i < numdw; ++i) cmd[i] = 0;
    return 0;
}
static int SYSV_ABI hle_gnm_cmd_nop(uint32_t* cmd, uint32_t numdw) { return write_pm4_nop(cmd, numdw); }
static int SYSV_ABI hle_sceGnmGetGpuBlockStatus(uint32_t* status) { if (status) *status = 0; return 0; } // tous les blocs inactifs
static uint32_t SYSV_ABI hle_sceGnmGetOffChipTessellationBufferSize() { return 0x100000; }
static int SYSV_ABI hle_sceGnmGetPhysicalCounterFromVirtualized(uint32_t* out, int32_t virt) { if (out) *out = static_cast<uint32_t>(virt); return 0; }
static int SYSV_ABI hle_sceGnmGetResourceShaderGuid(uint32_t* guid, uint32_t handle) { (void)handle; if (guid) std::memset(guid, 0, 16); return static_cast<int>(0x80D11000); }
static int SYSV_ABI hle_sceGnmInsertDingDongMarker() { return 0; }
static int SYSV_ABI hle_sceGnmSetResourceUserData(uint32_t handle, uint64_t data) { (void)handle; (void)data; return 0; }

// =========================================================================
// RemotePlay / capture d'ecran / Social Screen
// =========================================================================
static std::atomic<int> g_remoteplay_prohibited{0};
static int SYSV_ABI hle_sceRemoteplayApprove() { g_remoteplay_prohibited = 0; return 0; }
static int SYSV_ABI hle_sceRemoteplayProhibit() { g_remoteplay_prohibited = 1; return 0; }
static int SYSV_ABI hle_sceRemoteplayProhibitStreaming(int32_t mode) { (void)mode; return 0; }
static int SYSV_ABI hle_sceRemoteplayGetConnectionStatus(int32_t userId, int32_t* status) { (void)userId; if (status) *status = 0; return 0; } // deconnecte
static int SYSV_ABI hle_sceScreenShotSetOverlayImageWithOrigin(const char* path, int32_t x, int32_t y, int32_t origin) { (void)path; (void)x; (void)y; (void)origin; return 0; }
static std::atomic<int> g_social_mode{0};
static int SYSV_ABI hle_sceSocialScreenSetMode(int32_t mode) { g_social_mode = mode; return 0; }
static int SYSV_ABI hle_sceSocialScreenInitializeSeparateModeParameter(void* p) { if (p) std::memset(p, 0, 32); return 0; }
static int SYSV_ABI hle_sceSocialScreenConfigureSeparateMode(const void* p) { (void)p; return 0; }
static int SYSV_ABI hle_sceSocialScreenOpenSeparateMode() { return static_cast<int>(0x80B10006); } // pas d'ecran secondaire
static int SYSV_ABI hle_sceSocialScreenCloseSeparateMode() { return 0; }

// =========================================================================
// Dialogues systeme generiques : 0 NONE, 1 INITIALIZED, 2 RUNNING, 3 FINISHED
// Resultat : OK (0) ou annule par l'utilisateur (1) selon le dialogue.
// =========================================================================
template <int Id, int ResultCode>
struct SysDialog {
    static inline std::atomic<int> status{0};
    static int SYSV_ABI init() { status = 1; return 0; }
    static int SYSV_ABI open(const void*) { status = 3; return 0; }
    static int SYSV_ABI update() { return status.load(); }
    static int SYSV_ABI get_status() { return status.load(); }
    static int SYSV_ABI close() { if (status.load() >= 2) status = 3; return 0; }
    static int SYSV_ABI term() { status = 0; return 0; }
    static int SYSV_ABI result(int32_t* r) {
        if (!r) return static_cast<int>(0x80B80003);
        r[0] = ResultCode;   // champ "result" en tete
        r[1] = 0;
        return 0;
    }
};
using ErrorDlg = SysDialog<1, 0>;
using SigninDlg = SysDialog<2, 1>;          // annule : utilisateur hors ligne
using InvitationDlg = SysDialog<3, 1>;
using PlayerInvDlg = SysDialog<4, 1>;
using GameCustomDlg = SysDialog<5, 1>;
using HmdSetupDlg = SysDialog<6, 1>;        // pas de casque
using PlayGoDlg = SysDialog<7, 0>;
using SocialScreenDlg = SysDialog<8, 1>;
using WebBrowserDlg = SysDialog<9, 0>;
using ImeDlg = SysDialog<10, 0>;            // texte valide tel quel

static int SYSV_ABI hle_sceImeDialogAbort() { ImeDlg::status = 3; return 0; }
// sceImeDialogGetResult : { endstatus } -> OK
static int SYSV_ABI hle_sceImeDialogGetResult(int32_t* r) { if (!r) return static_cast<int>(0x80BC0002); r[0] = 0; return 0; }
// Clavier USB : aucun clavier connecte
static int SYSV_ABI hle_sceImeKeyboardGetResourceId(int32_t userId, uint32_t* ids) {
    (void)userId;
    if (!ids) return static_cast<int>(0x80BC0002);
    std::memset(ids, 0, 4 * 6); // userId + 5 ressources : aucune
    return 0;
}
static int SYSV_ABI hle_sceImeKeyboardGetInfo(uint32_t resourceId, void* info) {
    (void)resourceId;
    if (info) std::memset(info, 0, 16);
    return static_cast<int>(0x80BC0004); // aucun clavier
}
static int SYSV_ABI hle_sceImeKeyboardClose(int32_t userId) { (void)userId; return 0; }
// MsgDialog : barre de progression (pas d'affichage)
static int SYSV_ABI hle_sceMsgDialogProgressBarSetMsg(int32_t target, const char* msg) { (void)target; if (msg) std::cout << "[MsgDialog] " << msg << "\n"; return 0; }
static int SYSV_ABI hle_sceMsgDialogProgressBarSetValue(int32_t target, uint32_t rate) { (void)target; (void)rate; return 0; }

// =========================================================================
// Enregistrement
// =========================================================================
#define REG_DLG(prefix, D) \
    REG_HLE(prefix "Initialize", D::init); REG_HLE(prefix "Open", D::open); \
    REG_HLE(prefix "UpdateStatus", D::update); REG_HLE(prefix "GetStatus", D::get_status); \
    REG_HLE(prefix "Close", D::close); REG_HLE(prefix "Terminate", D::term); REG_HLE(prefix "GetResult", D::result)

void register_sce_system_ext(SyscallManager& mgr) {
    // noyau
    REG_HLE("sceKernelGettimezone", hle_sceKernelGettimezone);
    REG_HLE("sceKernelConvertUtcToLocaltime", hle_sceKernelConvertUtcToLocaltime);
    REG_HLE("sceKernelConvertLocaltimeToUtc", hle_sceKernelConvertLocaltimeToUtc);
    REG_HLE("sceKernelDebugOutText", hle_sceKernelDebugOutText);
    REG_HLE("sceKernelIsInSandbox", hle_sceKernelIsInSandbox);
    REG_HLE("sceKernelIsProspero", hle_sceKernelIsProspero);
    REG_HLE("sceKernelSetGPO", hle_sceKernelSetGPO);
    REG_HLE("sceKernelSleep", hle_sceKernelSleep);
    REG_HLE("sceKernelGetFsSandboxRandomWord", hle_sceKernelGetFsSandboxRandomWord);
    // services
    REG_HLE("sceSystemServiceDisableMusicPlayer", hle_sceSystemServiceDisableMusicPlayer);
    REG_HLE("sceSystemServiceReenableMusicPlayer", hle_sceSystemServiceReenableMusicPlayer);
    REG_HLE("sceSystemServiceEnableSuspendConfirmationDialog", hle_sceSystemServiceEnableSuspendConfirmationDialog);
    REG_HLE("sceSystemServiceDisableSuspendConfirmationDialog", hle_sceSystemServiceDisableSuspendConfirmationDialog);
    REG_HLE("sceSystemServicePowerTick", hle_sceSystemServicePowerTick);
    REG_HLE("sceSystemServiceShowControllerSettings", hle_sceSystemServiceShowControllerSettings);
    REG_HLE("sceSystemServiceShowDisplaySafeAreaSettings", hle_sceSystemServiceShowDisplaySafeAreaSettings);
    REG_HLE("sceUserServiceRegisterEventCallback", hle_sceUserServiceRegisterEventCallback);
    REG_HLE("sceUserServiceUnregisterEventCallback", hle_sceUserServiceUnregisterEventCallback);
    // VideoOut
    REG_HLE("sceVideoOutConfigureOptionsInitialize_", hle_sceVideoOutConfigureOptionsInitialize_);
    REG_HLE("sceVideoOutCursorEnable", hle_sceVideoOutCursorEnable);
    REG_HLE("sceVideoOutCursorDisable", hle_sceVideoOutCursorDisable);
    REG_HLE("sceVideoOutCursorSetPosition", hle_sceVideoOutCursorSetPosition);
    // RTC
    REG_HLE("sceRtcGetTick", hle_sceRtcGetTick);
    REG_HLE("sceRtcSetTick", hle_sceRtcSetTick);
    REG_HLE("sceRtcGetTime_t", hle_sceRtcGetTime_t);
    REG_HLE("sceRtcGetTickResolution", hle_sceRtcGetTickResolution);
    REG_HLE("sceRtcGetCurrentNetworkTick", hle_sceRtcGetCurrentNetworkTick);
    REG_HLE("sceRtcConvertUtcToLocalTime", hle_sceRtcConvertUtcToLocalTime);
    REG_HLE("sceRtcTickAddSeconds", hle_sceRtcTickAddSeconds);
    REG_HLE("sceRtcParseDateTime", hle_sceRtcParseDateTime);
    // Audio
    REG_HLE("sceAudio3dGetDefaultOpenParameters", hle_sceAudio3dGetDefaultOpenParameters);
    REG_HLE("sceAudio3dPortPush", hle_sceAudio3dPortPush);
    REG_HLE("sceAudio3dPortAdvance", hle_sceAudio3dPortAdvance);
    REG_HLE("sceAudio3dPortFlush", hle_sceAudio3dPortFlush);
    REG_HLE("sceAudio3dPortGetQueueLevel", hle_sceAudio3dPortGetQueueLevel);
    REG_HLE("sceAudio3dObjectUnreserve", hle_sceAudio3dObjectUnreserve);
    REG_HLE("sceAudio3dAudioOutOpen", hle_sceAudio3dAudioOutOpen);
    REG_HLE("sceAudio3dAudioOutClose", hle_sceAudio3dAudioOutClose);
    REG_HLE("sceAudio3dAudioOutOutputs", hle_sceAudio3dAudioOutOutputs);
    REG_HLE("sceAudioOutSetMixLevelPadSpk", hle_sceAudioOutSetMixLevelPadSpk);
    REG_HLE("sceAudioInGetSilentState", hle_sceAudioInGetSilentState);
    REG_HLE("sceAjmStrError", hle_sceAjmStrError);
    REG_HLE("sceAjmBatchErrorDump", hle_sceAjmBatchErrorDump);
    // Camera
    for (const char* n : {"sceCameraClose", "sceCameraGetFrameData", "sceCameraSetConfig", "sceCameraSetVideoSync", "sceCameraStart", "sceCameraStop"})
        REG_HLE(n, hle_camera_not_open);
    REG_HLE("sceCameraIsValidFrameData", hle_sceCameraIsValidFrameData);
    // Move
    for (const char* n : {"sceMoveGetDeviceInfo", "sceMoveReadStateRecent", "sceMoveSetLightSphere", "sceMoveSetVibration"})
        REG_HLE(n, hle_move_invalid_handle);
    REG_HLE("sceMoveTerm", hle_sceMoveTerm);
    // PS VR
    REG_HLE("sceHmdGet2DEyeOffset", hle_hmd_not_connected);
    REG_HLE("sceHmdGetFieldOfView", hle_hmd_not_connected);
    REG_HLE("sceHmdReprojectionQueryGarlicBuffAlign", hle_sceHmdReprojectionQueryAlign);
    REG_HLE("sceHmdReprojectionQueryOnionBuffAlign", hle_sceHmdReprojectionQueryAlign);
    REG_HLE("sceHmdReprojectionQueryGarlicBuffSize", hle_sceHmdReprojectionQueryGarlicSize);
    REG_HLE("sceHmdReprojectionQueryOnionBuffSize", hle_sceHmdReprojectionQueryOnionSize);
    for (const char* n : {"sceHmdReprojectionInitialize", "sceHmdReprojectionFinalize", "sceHmdReprojectionClearUserEventStart",
                          "sceHmdReprojectionSetDisplayBuffers", "sceHmdReprojectionSetOutputMinColor", "sceHmdReprojectionSetUserEventEnd",
                          "sceHmdReprojectionSetUserEventStart", "sceHmdReprojectionStart", "sceHmdReprojectionStart2dVr",
                          "sceHmdReprojectionStartMultilayer", "sceHmdReprojectionStartWithOverlay", "sceHmdReprojectionStop",
                          "sceHmdReprojectionUnsetDisplayBuffers"})
        REG_HLE(n, hle_hmd_reproj_ok);
    for (const char* n : {"sceVrTrackerInit", "sceVrTrackerTerm", "sceVrTrackerNotifyEndOfCpuProcess", "sceVrTrackerUnregisterDevice",
                          "sceVrTrackerGpuWait", "sceVrTrackerCpuProcess", "sceVrTrackerGpuWaitAndCpuProcess", "sceVrTrackerUpdateMotionSensorData"})
        REG_HLE(n, hle_vrtracker_ok);
    for (const char* n : {"sceVrTrackerRegisterDevice", "sceVrTrackerGetResult", "sceVrTrackerGetTime", "sceVrTrackerGpuSubmit",
                          "sceVrTrackerRecalibrate", "sceVrTrackerResetOrientationRelative", "sceVrTrackerGetPlayAreaWarningInfo"})
        REG_HLE(n, hle_vrtracker_not_connected);
    // Outils GPU
    REG_HLE("sceRazorIsLoaded", hle_sceRazorIsLoaded);
    for (const char* n : {"sceRazorCaptureCommandBuffersOnlyImmediate", "sceRazorCaptureCommandBuffersOnlySinceLastFlip",
                          "sceRazorCaptureImmediate", "sceRazorCaptureSinceLastFlip"})
        REG_HLE(n, hle_razor_not_loaded);
    for (const char* n : {"sceGnmValidateCommandBuffers", "sceGnmValidateDisableDiagnostics", "sceGnmValidateDisableDiagnostics2",
                          "sceGnmValidateDispatchCommandBuffers", "sceGnmValidateDrawCommandBuffers", "sceGnmValidateResetState",
                          "sceGnmValidationRegisterMemoryCheckCallback"})
        REG_HLE(n, hle_gnm_validate_ok);
    REG_HLE("sceGnmValidateOnSubmitEnabled", hle_sceGnmValidateOnSubmitEnabled);
    REG_HLE("sceGnmValidateGetVersion", hle_sceGnmValidateGetVersion);
    REG_HLE("sceGnmValidateGetDiagnostics", hle_sceGnmValidateGetDiagnostics);
    REG_HLE("sceGnmValidateGetDiagnosticInfo", hle_sceGnmValidateGetDiagnosticInfo);
    for (const char* n : {"sceGnmDispatchIndirectOnMec", "sceGnmDrawIndexIndirectCountMulti", "sceGnmDrawIndexIndirectMulti",
                          "sceGnmDrawIndirectCountMulti", "sceGnmDrawIndirectMulti", "sceGnmSetSpiEnableSqCounters",
                          "sceGnmSetSpiEnableSqCountersForUnitInstance"})
        REG_HLE(n, hle_gnm_cmd_nop);
    REG_HLE("sceGnmGetGpuBlockStatus", hle_sceGnmGetGpuBlockStatus);
    REG_HLE("sceGnmGetOffChipTessellationBufferSize", hle_sceGnmGetOffChipTessellationBufferSize);
    REG_HLE("sceGnmGetPhysicalCounterFromVirtualized", hle_sceGnmGetPhysicalCounterFromVirtualized);
    REG_HLE("sceGnmGetResourceShaderGuid", hle_sceGnmGetResourceShaderGuid);
    REG_HLE("sceGnmInsertDingDongMarker", hle_sceGnmInsertDingDongMarker);
    REG_HLE("sceGnmSetResourceUserData", hle_sceGnmSetResourceUserData);
    // RemotePlay / ScreenShot / Social Screen
    REG_HLE("sceRemoteplayApprove", hle_sceRemoteplayApprove);
    REG_HLE("sceRemoteplayProhibit", hle_sceRemoteplayProhibit);
    REG_HLE("sceRemoteplayProhibitStreaming", hle_sceRemoteplayProhibitStreaming);
    REG_HLE("sceRemoteplayGetConnectionStatus", hle_sceRemoteplayGetConnectionStatus);
    REG_HLE("sceScreenShotSetOverlayImageWithOrigin", hle_sceScreenShotSetOverlayImageWithOrigin);
    REG_HLE("sceSocialScreenSetMode", hle_sceSocialScreenSetMode);
    REG_HLE("sceSocialScreenInitializeSeparateModeParameter", hle_sceSocialScreenInitializeSeparateModeParameter);
    REG_HLE("sceSocialScreenConfigureSeparateMode", hle_sceSocialScreenConfigureSeparateMode);
    REG_HLE("sceSocialScreenOpenSeparateMode", hle_sceSocialScreenOpenSeparateMode);
    REG_HLE("sceSocialScreenCloseSeparateMode", hle_sceSocialScreenCloseSeparateMode);
    // Dialogues
    REG_DLG("sceErrorDialog", ErrorDlg);
    REG_DLG("sceSigninDialog", SigninDlg);
    REG_DLG("sceInvitationDialog", InvitationDlg);
    REG_HLE("sceInvitationDialogOpenA", InvitationDlg::open);
    REG_HLE("sceInvitationDialogGetResultA", InvitationDlg::result);
    REG_DLG("scePlayerInvitationDialog", PlayerInvDlg);
    REG_DLG("sceGameCustomDataDialog", GameCustomDlg);
    REG_HLE("sceGameCustomDataDialogOpenA", GameCustomDlg::open);
    REG_HLE("sceGameCustomDataDialogGetResultA", GameCustomDlg::result);
    REG_DLG("sceHmdSetupDialog", HmdSetupDlg);
    REG_DLG("scePlayGoDialog", PlayGoDlg);
    REG_DLG("sceSocialScreenDialog", SocialScreenDlg);
    REG_DLG("sceWebBrowserDialog", WebBrowserDlg);
    REG_HLE("sceImeDialogInit", ImeDlg::open); // Init ouvre directement le dialogue
    REG_HLE("sceImeDialogGetStatus", ImeDlg::get_status);
    REG_HLE("sceImeDialogTerm", ImeDlg::term);
    REG_HLE("sceImeDialogAbort", hle_sceImeDialogAbort);
    REG_HLE("sceImeDialogGetResult", hle_sceImeDialogGetResult);
    REG_HLE("sceImeKeyboardGetResourceId", hle_sceImeKeyboardGetResourceId);
    REG_HLE("sceImeKeyboardGetInfo", hle_sceImeKeyboardGetInfo);
    REG_HLE("sceImeKeyboardClose", hle_sceImeKeyboardClose);
    REG_HLE("sceMsgDialogProgressBarSetMsg", hle_sceMsgDialogProgressBarSetMsg);
    REG_HLE("sceMsgDialogProgressBarSetValue", hle_sceMsgDialogProgressBarSetValue);
}

} // namespace Kernel
