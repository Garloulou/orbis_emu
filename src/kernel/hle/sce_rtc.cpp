// =========================================================================
// libSceRtc : horloge temps reel
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_sceRtcGetCurrentTick(uint64_t* tick) {
    if (tick) {
        auto now = std::chrono::system_clock::now().time_since_epoch();
        uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
        *tick = 62135596800000000ULL + us; // PS4 SceRtcTick epoch (0001-01-01)
    }
    return 0;
}

// sceRtcGetCurrentClock / ...LocalTime prennent un SceRtcDateTime* (et non un tick) :
// l'ancien alias vers GetCurrentTick ecrasait la structure avec un uint64.
struct SceRtcDateTime {
    uint16_t year, month, day, hour, minute, second;
    uint32_t microsecond;
};
static void fill_rtc_datetime(SceRtcDateTime* dt, bool local) {
    auto now = std::chrono::system_clock::now();
    auto us_total = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    std::time_t t = static_cast<std::time_t>(us_total / 1000000LL);
    std::tm tmv{};
#ifdef _WIN32
    if (local) localtime_s(&tmv, &t); else gmtime_s(&tmv, &t);
#else
    if (local) localtime_r(&t, &tmv); else gmtime_r(&t, &tmv);
#endif
    dt->year = static_cast<uint16_t>(tmv.tm_year + 1900);
    dt->month = static_cast<uint16_t>(tmv.tm_mon + 1);
    dt->day = static_cast<uint16_t>(tmv.tm_mday);
    dt->hour = static_cast<uint16_t>(tmv.tm_hour);
    dt->minute = static_cast<uint16_t>(tmv.tm_min);
    dt->second = static_cast<uint16_t>(tmv.tm_sec);
    dt->microsecond = static_cast<uint32_t>(us_total % 1000000LL);
}
static int SYSV_ABI hle_sceRtcGetCurrentClock(SceRtcDateTime* dt, int32_t tz) {
    (void)tz;
    if (!dt) return static_cast<int>(0x80B50002); // SCE_RTC_ERROR_INVALID_POINTER
    fill_rtc_datetime(dt, false);
    return 0;
}
static int SYSV_ABI hle_sceRtcGetCurrentClockLocalTime(SceRtcDateTime* dt) {
    if (!dt) return static_cast<int>(0x80B50002);
    fill_rtc_datetime(dt, true);
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// 0 = dimanche (algorithme de Sakamoto)
static int SYSV_ABI hle_sceRtcGetDayOfWeek(int year, int month, int day) {
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (month < 1 || month > 12) return static_cast<int>(0x80B50008);
    if (month < 3) year -= 1;
    return (year + year / 4 - year / 100 + year / 400 + t[month - 1] + day) % 7;
}
// FILETIME Win32 = 100 ns depuis 1601 ; SceRtcTick = microsecondes depuis 0001-01-01
static int SYSV_ABI hle_sceRtcGetWin32FileTime(const uint64_t* tick, uint64_t* fileTime) {
    if (!tick || !fileTime) return static_cast<int>(0x80B50002);
    constexpr uint64_t kTicks1601 = 50491123200000000ULL;
    *fileTime = (*tick >= kTicks1601) ? (*tick - kTicks1601) * 10ULL : 0ULL;
    return 0;
}

void register_sce_rtc(SyscallManager& mgr) {
    REG_HLE("sceRtcGetDayOfWeek", hle_sceRtcGetDayOfWeek);
    REG_HLE("sceRtcGetWin32FileTime", hle_sceRtcGetWin32FileTime);
    REG_HLE("sceRtcGetCurrentTick", hle_sceRtcGetCurrentTick);
    REG_HLE("sceRtcGetCurrentClock", hle_sceRtcGetCurrentClock);
    REG_HLE("sceRtcGetCurrentClockLocalTime", hle_sceRtcGetCurrentClockLocalTime);
}

} // namespace Kernel
