#!/usr/bin/env python3
import base64
import hashlib
import re
import sys
from collections import defaultdict
from pathlib import Path

NID_SUFFIX = bytes.fromhex("518d64a635ded8c1e6b039b1c3e55230")

CANDIDATES = [
    # --- libkernel (Modules, Memoire, Temps, Sync, Processus) ---
    "sceKernelGetModuleList", "sceKernelGetModuleInfo", "sceKernelGetModuleInfoFromAddr",
    "sceKernelGetModuleInfoInternal", "sceKernelGetModuleInfoForUnwind",
    "sceKernelLoadStartModule", "sceKernelStopUnloadModule", "sceKernelDlsym",
    "sceKernelGetCompiledSdkVersion", "sceKernelGetSystemSwVersion",
    "sceKernelGetProsperoSystemSwVersion", "sceKernelIsNeoMode",
    "sceKernelGetProcessType", "sceKernelGetAppInfo", "sceKernelSetAppInfo",
    "sceKernelGetProcessTime", "sceKernelGetProcessTimeCounter",
    "sceKernelGetProcessTimeCounterFrequency", "sceKernelReadTsc",
    "sceKernelGetTscFrequency", "sceKernelGetCpuFrequency",
    "sceKernelGetCurrentCpu", "sceKernelGetCpumode",
    "sceKernelAvailableFlexibleMemorySize", "sceKernelConfiguredFlexibleMemorySize",
    "sceKernelAvailableDirectMemorySize", "sceKernelCheckedReleaseDirectMemory",
    "sceKernelReleaseDirectMemory", "sceKernelAllocateDirectMemory",
    "sceKernelMapDirectMemory", "sceKernelMapNamedDirectMemory",
    "sceKernelMapFlexibleMemory", "sceKernelReleaseFlexibleMemory",
    "sceKernelVirtualQuery", "sceKernelQueryMemoryProtection",
    "sceKernelMprotect", "sceKernelMsync", "sceKernelMlock", "sceKernelMunlock",
    "sceKernelMemoryPoolExpand", "sceKernelMemoryPoolCommit",
    "sceKernelMemoryPoolDecommit", "sceKernelMemoryPoolGetBlockStats",
    "sceKernelGetPageTableStats", "sceKernelUuidCreate",
    "sceKernelCheckReachability", "sceKernelSetProcessProperty",
    "sceKernelGetFsSandboxRandomWord", "sceKernelGetGPI", "sceKernelSetGPI",
    "sceKernelDebugOutText", "sceKernelPrintBacktraceWithModuleInfo",
    "sceKernelIsAddressSanitizerEnabled", "sceKernelGetSanitizerMallocReplaceExternal",
    "sceKernelGetSanitizerNewReplaceExternal", "sceKernelGetPrtAperture",
    "sceKernelSetPrtAperture", "sceKernelCreateEqueue", "sceKernelDeleteEqueue",
    "sceKernelWaitEqueue", "sceKernelAddUserEvent", "sceKernelTriggerUserEvent",
    "sceKernelCreateSema", "sceKernelDeleteSema", "sceKernelSignalSema",
    "sceKernelWaitSema", "sceKernelPollSema", "sceKernelCancelSema",
    "sceKernelCreateEventFlag", "sceKernelDeleteEventFlag",
    "sceKernelSetEventFlag", "sceKernelClearEventFlag",
    "sceKernelWaitEventFlag", "sceKernelPollEventFlag",
    "sceKernelOpenEventFlag", "sceKernelCloseEventFlag",
    "sceKernelSleep", "sceKernelUsleep", "sceKernelNanosleep",
    "sceKernelClockGettime", "sceKernelClockGetres", "sceKernelGettimeofday",
    "sceKernelOpen", "sceKernelClose", "sceKernelRead", "sceKernelWrite",
    "sceKernelLseek", "sceKernelStat", "sceKernelFstat", "sceKernelMkdir",
    "sceKernelRmdir", "sceKernelUnlink", "sceKernelRename", "sceKernelChmod",
    "sceKernelGetdents", "sceKernelGetdirentries", "sceKernelFtruncate",
    "sceKernelTruncate", "sceKernelUtimes", "sceKernelFutimes",
    "scePthreadCreate", "scePthreadExit", "scePthreadJoin", "scePthreadDetach",
    "scePthreadSelf", "scePthreadEqual", "scePthreadYield", "scePthreadOnce",
    "scePthreadRename", "scePthreadGetname",
    "scePthreadAttrInit", "scePthreadAttrDestroy", "scePthreadAttrSetstacksize",
    "scePthreadAttrGetstacksize", "scePthreadAttrSetstackaddr",
    "scePthreadAttrSetschedparam", "scePthreadAttrGetschedparam",
    "scePthreadAttrSetschedpolicy", "scePthreadAttrSetinheritsched",
    "scePthreadAttrSetdetachstate", "scePthreadAttrGetaffinity",
    "scePthreadAttrSetaffinity", "scePthreadSetaffinity", "scePthreadGetaffinity",
    "scePthreadSetprio", "scePthreadGetprio",
    "scePthreadMutexInit", "scePthreadMutexDestroy", "scePthreadMutexLock",
    "scePthreadMutexTrylock", "scePthreadMutexTimedlock", "scePthreadMutexUnlock",
    "scePthreadMutexattrInit", "scePthreadMutexattrDestroy", "scePthreadMutexattrSettype",
    "scePthreadCondInit", "scePthreadCondDestroy", "scePthreadCondWait",
    "scePthreadCondTimedwait", "scePthreadCondSignal", "scePthreadCondBroadcast",
    "scePthreadCondattrInit", "scePthreadCondattrDestroy",
    "scePthreadRwlockInit", "scePthreadRwlockDestroy", "scePthreadRwlockRdlock",
    "scePthreadRwlockWrlock", "scePthreadRwlockUnlock",
    "scePthreadKeyCreate", "scePthreadKeyDelete", "scePthreadSetspecific",
    "scePthreadGetspecific",

    # --- libc / POSIX / C++ ABI / Mono ---
    "__cxa_atexit", "__cxa_finalize", "__cxa_guard_acquire",
    "__cxa_guard_release", "__cxa_guard_abort", "__cxa_pure_virtual",
    "__cxa_throw", "__cxa_begin_catch", "__cxa_end_catch",
    "_Assert", "_Stdout", "_Stderr", "_Stdin", "_Locale", "_Getpctype",
    "_Tolower", "_Toupper", "_Locksyslock", "_Unlocksyslock",
    "malloc", "free", "calloc", "realloc", "posix_memalign", "aligned_alloc",
    "malloc_usable_size", "malloc_stats", "malloc_stats_fast",
    "memcpy", "memset", "memmove", "memcmp", "memchr",
    "strlen", "strcpy", "strncpy", "strcat", "strncat", "strcmp", "strncmp",
    "strchr", "strrchr", "strstr", "strdup", "strndup", "strerror", "strerror_r",
    "printf", "fprintf", "sprintf", "snprintf", "vprintf", "vfprintf", "vsnprintf",
    "sscanf", "vsscanf", "fopen", "fclose", "fread", "fwrite", "fseek", "ftell",
    "fflush", "fgets", "fputs", "fgetc", "fputc", "feof", "ferror", "clearerr",
    "fileno", "fdopen", "freopen", "setvbuf", "remove", "rename",
    "qsort", "bsearch", "abort", "exit", "_Exit", "atexit", "getenv", "setenv",
    "time", "clock", "gmtime", "gmtime_r", "localtime", "localtime_r", "mktime",
    "strftime", "difftime", "clock_gettime", "gettimeofday", "nanosleep", "usleep",
    "sleep", "sysconf", "sysctl", "sysctlbyname", "getrlimit", "setrlimit",
    "getrusage", "getpid", "getppid", "getuid", "geteuid", "isatty",
    "mmap", "munmap", "mprotect", "msync", "mlock", "munlock",
    "dladdr", "dlopen", "dlsym", "dlclose", "dlerror",
    "backtrace", "backtrace_symbols", "backtrace_symbols_fd",
    "sigaction", "sigaltstack", "sigprocmask", "pthread_sigmask",
    "sigemptyset", "sigfillset", "sigaddset", "sigdelset", "sigismember",
    "sigsuspend", "sigwait", "kill", "raise", "alarm",
    "pthread_create", "pthread_join", "pthread_detach", "pthread_self",
    "pthread_equal", "pthread_exit", "pthread_yield", "pthread_once",
    "pthread_attr_init", "pthread_attr_destroy", "pthread_attr_setstacksize",
    "pthread_attr_getstacksize", "pthread_attr_getstack",
    "pthread_mutex_init", "pthread_mutex_destroy", "pthread_mutex_lock",
    "pthread_mutex_trylock", "pthread_mutex_unlock",
    "pthread_mutexattr_init", "pthread_mutexattr_destroy", "pthread_mutexattr_settype",
    "pthread_cond_init", "pthread_cond_destroy", "pthread_cond_wait",
    "pthread_cond_timedwait", "pthread_cond_signal", "pthread_cond_broadcast",
    "pthread_key_create", "pthread_key_delete", "pthread_setspecific", "pthread_getspecific",
    "sem_init", "sem_destroy", "sem_wait", "sem_trywait", "sem_timedwait", "sem_post",
    "sched_yield", "sched_get_priority_min", "sched_get_priority_max",
    "socket", "connect", "bind", "listen", "accept", "send", "sendto", "sendmsg",
    "recv", "recvfrom", "recvmsg", "setsockopt", "getsockopt", "getsockname",
    "getpeername", "shutdown", "select", "poll", "fcntl", "ioctl",
    "getaddrinfo", "freeaddrinfo", "gai_strerror", "gethostbyname", "inet_ntop", "inet_pton",
    "opendir", "readdir", "readdir_r", "closedir", "rewinddir",
    "stat", "fstat", "lstat", "access", "mkdir", "rmdir", "unlink", "getcwd", "chdir",

    # --- libSceSystemService / Sysmodule / UserService ---
    "sceSystemServiceGetStatus", "sceSystemServiceGetRenderingMode",
    "sceSystemServiceGetDisplaySafeAreaInfo", "sceSystemServiceParamGetInt",
    "sceSystemServiceParamGetString", "sceSystemServiceHideSplashScreen",
    "sceSystemServiceReportAbnormalTermination", "sceSystemServiceLoadExec",
    "sceSystemServiceReceiveEvent", "sceSystemServiceGetVersionNumber",
    "sceSystemServiceIsScreenSaverOn", "sceSystemServiceSetControllerFocusPermission",
    "sceSystemServicePowerTick", "sceSystemServiceDisablePersonalEyeToEyeDistanceSetting",
    "sceSystemServiceEnablePersonalEyeToEyeDistanceSetting",
    "sceSystemServiceGetParentSocket", "sceSystemServiceLaunchWebBrowser",
    "sceSysmoduleLoadModule", "sceSysmoduleUnloadModule", "sceSysmoduleIsLoaded",
    "sceSysmoduleLoadModuleInternal", "sceSysmoduleLoadModuleInternalWithArg",
    "sceSysmoduleUnloadModuleInternal", "sceSysmodulePreloadModuleForLibkernel",
    "sceUserServiceInitialize", "sceUserServiceInitialize2", "sceUserServiceTerminate",
    "sceUserServiceGetInitialUser", "sceUserServiceGetLoginUserIdList",
    "sceUserServiceGetUserName", "sceUserServiceGetUserColor",
    "sceUserServiceGetEvent", "sceUserServiceGetForegroundUser",

    # --- libSceGnmDriver / libSceVideoOut ---
    "sceGnmSubmitCommandBuffers", "sceGnmSubmitAndFlipCommandBuffers",
    "sceGnmSubmitCommandBuffersForWorkload", "sceGnmSubmitAndFlipCommandBuffersForWorkload",
    "sceGnmSubmitDone", "sceGnmAreSubmitsAllowed", "sceGnmFlushGarlic",
    "sceGnmInsertWaitFlipDone", "sceGnmSetGsRingSizes", "sceGnmSetupMipStatsReport",
    "sceGnmValidateDrawCommandBuffers", "sceGnmValidateDispatchCommandBuffers",
    "sceGnmMapComputeQueue", "sceGnmUnmapComputeQueue", "sceGnmDingDong",
    "sceGnmAddEqEvent", "sceGnmDeleteEqEvent", "sceGnmRegisterOwner",
    "sceGnmRegisterResource", "sceGnmUnregisterOwnerAndResources",
    "sceGnmSetVgtControl", "sceGnmResetVgtControl", "sceGnmGetGpuInfo",
    "sceGnmGetTheTessellationFactorRingBufferBaseAddress",
    "sceGnmInsertPopMarker", "sceGnmInsertPushMarker", "sceGnmInsertSetMarker",
    "sceGnmDrawIndex", "sceGnmDrawIndexAuto", "sceGnmDispatch",
    "sceRazorCpuPushMarker", "sceRazorCpuPopMarker", "sceRazorCpuSync",
    "sceVideoOutOpen", "sceVideoOutClose", "sceVideoOutRegisterBuffers",
    "sceVideoOutUnregisterBuffers", "sceVideoOutSubmitFlip",
    "sceVideoOutSetFlipRate", "sceVideoOutGetFlipStatus",
    "sceVideoOutGetVblankStatus", "sceVideoOutSetWindowModeMargins",
    "sceVideoOutConfigureOutputMode", "sceVideoOutGetResolutionStatus",
    "sceVideoOutAddFlipEvent", "sceVideoOutAddVblankEvent",
    "sceVideoOutDeleteFlipEvent", "sceVideoOutDeleteVblankEvent",
    "sceVideoOutIsFlipPending", "sceVideoOutSetBufferAttribute",
    "sceVideoOutCursorEnable", "sceVideoOutCursorSetPosition",

    # --- libScePad / Mouse / Keyboard / AudioOut ---
    "scePadInit", "scePadOpen", "scePadClose", "scePadRead", "scePadReadState",
    "scePadGetControllerInformation", "scePadSetVibration", "scePadSetLightBar",
    "scePadResetLightBar", "scePadSetMotionSensorState", "scePadSetTiltCorrectionState",
    "scePadSetAngularVelocityDeadbandState", "scePadResetOrientation",
    "scePadDeviceClassParseData", "scePadDeviceClassGetExtendedInformation",
    "sceMouseInit", "sceMouseOpen", "sceMouseClose", "sceMouseRead",
    "sceKeyboardInit", "sceKeyboardOpen", "sceKeyboardClose", "sceKeyboardRead",
    "sceAudioOutInit", "sceAudioOutOpen", "sceAudioOutClose",
    "sceAudioOutOutput", "sceAudioOutOutputs", "sceAudioOutSetVolume",
    "sceAudioOutGetPortState", "sceAudioOutMasteringInit", "sceAudioOutMasteringTerm",

    # --- libSceFios2 / SaveData / AppContent / NP / Dialogs / Net / Rtc ---
    "sceFiosInitialize", "sceFiosTerminate", "sceFiosUpdateParameters",
    "sceFiosIsInitialized", "sceFiosGetSuspendCount",
    "sceFiosIOFilterAdd", "sceFiosIOFilterRemove",
    "sceFiosIOFilterPsarcDearchiver", "sceFiosArchiveGetMountBufferSize",
    "sceFiosArchiveMountSync", "sceFiosArchiveUnmountSync",
    "sceFiosFHOpenSync", "sceFiosFHCloseSync", "sceFiosFHReadSync",
    "sceFiosFHWriteSync", "sceFiosFHSeek", "sceFiosFHTell", "sceFiosFHGetSize",
    "sceFiosFileExistsSync", "sceFiosFileGetSizeSync", "sceFiosResolveSync",
    "sceAppContentInitialize", "sceAppContentGetAddcontInfoList",
    "sceAppContentAppParamGetInt", "sceAppContentTemporaryDataMount2",
    "sceSaveDataInitialize", "sceSaveDataInitialize3", "sceSaveDataTerminate",
    "sceSaveDataMount", "sceSaveDataMount2", "sceSaveDataUmount",
    "sceSaveDataDirNameSearch", "sceSaveDataGetProgress", "sceSaveDataDelete",
    "sceSaveDataSetupSaveDataMemory", "sceSaveDataGetSaveDataMemory",
    "sceSaveDataSetSaveDataMemory", "sceSaveDataSyncSaveDataMemory",
    "sceNpManagerIntInitialize", "sceNpGetState", "sceNpRegisterStateCallback",
    "sceNpCheckCallback", "sceNpGetOnlineId", "sceNpGetNpId",
    "sceNpTrophyCreateContext", "sceNpTrophyCreateHandle",
    "sceNpTrophyRegisterContext", "sceNpTrophyUnlockTrophy",
    "sceNpTrophyGetTrophyUnlockState", "sceNpTrophyGetGameInfo",
    "sceNpScoreCreateTitleCtx", "sceNpScoreCreateRequest",
    "sceCommonDialogInitialize", "sceMsgDialogInitialize", "sceMsgDialogOpen",
    "sceMsgDialogUpdateStatus", "sceMsgDialogGetResult", "sceMsgDialogTerminate",
    "sceErrorDialogInitialize", "sceErrorDialogOpen", "sceErrorDialogUpdateStatus",
    "sceErrorDialogTerminate", "sceImeDialogInit", "sceImeDialogGetStatus",
    "sceImeDialogGetResult", "sceImeDialogTerm",
    "sceNetInit", "sceNetTerm", "sceNetPoolCreate", "sceNetPoolDestroy",
    "sceNetSocket", "sceNetSocketClose", "sceNetConnect", "sceNetBind",
    "sceNetListen", "sceNetAccept", "sceNetSend", "sceNetRecv",
    "sceNetSetsockopt", "sceNetGetsockopt", "sceNetEpollCreate",
    "sceNetEpollControl", "sceNetEpollWait", "sceNetEpollDestroy",
    "sceNetCtlInit", "sceNetCtlTerm", "sceNetCtlGetState", "sceNetCtlGetInfo",
    "sceHttpInit", "sceHttpTerm", "sceSslInit", "sceSslTerm",
    "sceRtcGetCurrentClock", "sceRtcGetCurrentClockUtc", "sceRtcGetCurrentTick",
    "sceRtcGetTickResolution", "sceRtcConvertUtcToLocalTime",
    "scePlayGoInitialize", "scePlayGoOpen", "scePlayGoGetLocus", "scePlayGoClose",
]


def compute_nid(name: str) -> str:
    digest = hashlib.sha1(name.encode("utf-8") + NID_SUFFIX).digest()
    # Endianness PS4 : les 8 premiers octets du SHA-1 sont lus en uint64 little-endian
    return base64.b64encode(digest[7::-1]).decode("ascii").rstrip("=").replace("/", "-")


def main() -> None:
    if len(sys.argv) < 2:
        print("Usage: python decode_nids.py <chemin_vers_eboot.bin.log>")
        sys.exit(1)

    lookup = {compute_nid(sym): sym for sym in CANDIDATES}
    log_text = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")

    # 1. Stubs effectivement appeles a l'execution
    called = sorted(set(re.findall(
        r"\[HLE - Appel Non Resolu\]\s+([A-Za-z0-9+\-]{11})#", log_text
    )))
    if called:
        print("=== STUBS APPELES PENDANT L'EXECUTION ===")
        for nid in called:
            print(f"  {nid}  ->  {lookup.get(nid, 'INCONNU')}")
        print()

    # 2. Stubs listes par module lors des relocations
    by_mod: dict[str, set[str]] = defaultdict(set)
    for mod, nid in re.findall(
        r"\[Stub\]\s+(\S+)\s+->\s+([A-Za-z0-9+\-]{11})#", log_text
    ):
        by_mod[mod].add(nid)

    if by_mod:
        for mod, nids in by_mod.items():
            resolved = [(n, lookup[n]) for n in sorted(nids) if n in lookup]
            unknown = [n for n in sorted(nids) if n not in lookup]
            print(f"=== {mod} ({len(resolved)} decodes / {len(nids)} total) ===")
            for nid, name in resolved:
                print(f"  {nid}  ->  {name}")
            if unknown:
                print(f"  Non decodes ({len(unknown)}) : {', '.join(unknown)}")
            print()
    else:
        # Mode liste brute si on passe un fichier texte de NIDs
        all_nids = sorted(set(re.findall(r"([A-Za-z0-9+\-]{11})", log_text)))
        for nid in all_nids:
            if nid in lookup:
                print(f"  {nid}  ->  {lookup[nid]}")


if __name__ == "__main__":
    main()