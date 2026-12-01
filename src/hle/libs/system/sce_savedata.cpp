// =========================================================================
// libSceSaveData / libSceSaveDataDialog / libSceAppContent / libSceDiscMap
//
// Sauvegardes reelles sur disque : <donnees utilisateur>/savedata/<dirName>/
//   - montage sur /savedata0, /savedata1... (table de montage du VFS) ;
//   - parametres (titre, sous-titre, detail, userParam, mtime) dans sce_sys/param.bin ;
//   - icone dans sce_sys/icon0.png ;
//   - sauvegardes de secours dans savedata_backup/<dirName>/ ;
//   - evenements asynchrones (fin de backup / demontage avec backup) ;
//   - memoire de sauvegarde (SaveDataMemory) dans savedata_memory/slot<N>.dat.
// Structures et codes d'erreur : SDK PS4 (identiques a shadPS4).
// =========================================================================

#include "hle/hle_internal.h"

#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>

namespace Kernel {

namespace fs = std::filesystem;

// Codes d'erreur SCE_SAVE_DATA_ERROR_*
static constexpr int SD_ERR_PARAMETER   = static_cast<int>(0x809F0000);
static constexpr int SD_ERR_NOT_MOUNTED = static_cast<int>(0x809F0004);
static constexpr int SD_ERR_EXISTS      = static_cast<int>(0x809F0007);
static constexpr int SD_ERR_NOT_FOUND   = static_cast<int>(0x809F0008);
static constexpr int SD_ERR_MOUNT_FULL  = static_cast<int>(0x809F000F);
static constexpr int SD_ERR_BUSY        = static_cast<int>(0x809F0003);

static constexpr size_t DIRNAME_LEN = 32;
static constexpr size_t PARAM_SIZE = 0x530; // title[128] subTitle[128] detail[1024] userParam u32 pad mtime(8) reserved[32]
static constexpr uint64_t BLOCK_SIZE = 32768;
static constexpr uint64_t DEFAULT_BLOCKS = 100000;

struct SdParam {
    char title[128];
    char subTitle[128];
    char detail[1024];
    uint32_t userParam;
    int32_t pad;
    int64_t mtime;
    uint8_t reserved[32];
};
static_assert(sizeof(SdParam) == PARAM_SIZE, "SceSaveDataParam");

struct SdIcon { void* buf; size_t bufSize; size_t dataSize; uint8_t reserved[32]; };
struct SdMount2 { int32_t userId; int32_t pad; const char* dirName; uint64_t blocks; uint32_t mountMode; uint8_t reserved[32]; int32_t pad2; };
struct SdMount { int32_t userId; int32_t pad; const char* titleId; const char* dirName; const void* fingerprint; uint64_t blocks; uint32_t mountMode; uint8_t reserved[32]; };
struct SdMountResult { char mountPoint[16]; uint64_t requiredBlocks; uint32_t unused; uint32_t mountStatus; uint8_t reserved[28]; int32_t pad; };
struct SdMountInfo { uint64_t blocks; uint64_t freeBlocks; uint8_t reserved[32]; };
struct SdSearchCond { int32_t userId; int32_t pad; const char* titleId; const char* dirName; uint32_t key; uint32_t order; uint8_t reserved[32]; };
struct SdSearchInfo { uint64_t blocks; uint64_t freeBlocks; uint8_t reserved[32]; };
struct SdSearchResult { uint32_t hitNum; int32_t pad; char* dirNames; uint32_t dirNamesNum; uint32_t setNum; SdParam* params; SdSearchInfo* infos; uint8_t reserved[12]; int32_t pad2; };
struct SdDelete { int32_t userId; int32_t pad; const char* titleId; const char* dirName; uint32_t unused; uint8_t reserved[32]; int32_t pad2; };
struct SdBackup { int32_t userId; int32_t pad; const char* titleId; const char* dirName; const void* param; uint8_t reserved[32]; };
struct SdCheckBackup { int32_t userId; int32_t pad; const char* titleId; const char* dirName; SdParam* param; SdIcon* icon; uint8_t reserved[32]; };
struct SdRestoreBackup { int32_t userId; int32_t pad; const char* titleId; const char* dirName; const void* fingerprint; uint32_t unused; uint8_t reserved[32]; int32_t pad2; };
struct SdEvent { uint32_t type; int32_t errorCode; int32_t userId; uint8_t pad[4]; char titleId[16]; char dirName[32]; uint8_t reserved[40]; };
struct SdMemoryData { void* buf; size_t bufSize; int64_t offset; uint8_t reserved[40]; };
struct SdMemorySetup2 { uint32_t option; int32_t userId; size_t memorySize; size_t iconMemorySize; const SdParam* initParam; const SdIcon* initIcon; uint32_t slotId; uint8_t reserved[20]; };
struct SdMemorySetupResult { size_t existedMemorySize; uint8_t reserved[16]; };
struct SdMemoryGet2 { int32_t userId; uint8_t pad[4]; SdMemoryData* data; SdParam* param; SdIcon* icon; uint32_t slotId; uint8_t reserved[28]; };
struct SdMemorySet2 { int32_t userId; int32_t pad; const SdMemoryData* data; const SdParam* param; const SdIcon* icon; uint32_t dataNum; uint32_t slotId; uint8_t reserved[24]; };

static std::mutex g_sd_mtx;
struct MountSlot { bool used = false; std::string dir; std::string host; bool rdonly = false; uint64_t blocks = DEFAULT_BLOCKS; };
static MountSlot g_slots[16];
static std::deque<SdEvent> g_events;

static fs::path sd_root() { return fs::path(vfs_user_base()) / "savedata"; }
static fs::path sd_backup_root() { return fs::path(vfs_user_base()) / "savedata_backup"; }
static std::string dirname_str(const char* d) { return d ? std::string(d, strnlen(d, DIRNAME_LEN)) : std::string(); }
static bool valid_dirname(const std::string& d) {
    if (d.empty() || d.size() > 31 || d == "." || d == "..") return false;
    for (char c : d) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.')) return false;
    return true;
}
static int slot_from_mountpoint(const char* mp) {
    if (!mp) return -1;
    const std::string m(mp, strnlen(mp, 16));
    if (m.rfind("/savedata", 0) != 0) return -1;
    const int n = std::atoi(m.c_str() + 9);
    return (n >= 0 && n < 16 && g_slots[n].used) ? n : -1;
}
static bool read_param(const fs::path& dir, SdParam& p) {
    std::memset(&p, 0, sizeof(p));
    std::ifstream f(dir / "sce_sys" / "param.bin", std::ios::binary);
    if (!f) return false;
    f.read(reinterpret_cast<char*>(&p), sizeof(p));
    return static_cast<size_t>(f.gcount()) == sizeof(p);
}
static void write_param(const fs::path& dir, const SdParam& p) {
    std::error_code ec;
    fs::create_directories(dir / "sce_sys", ec);
    std::ofstream f(dir / "sce_sys" / "param.bin", std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(&p), sizeof(p));
}
static uint64_t dir_blocks_used(const fs::path& dir) {
    std::error_code ec;
    uint64_t bytes = 0;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec))
        if (e.is_regular_file(ec)) bytes += e.file_size(ec);
    return (bytes + BLOCK_SIZE - 1) / BLOCK_SIZE;
}
static void push_event(uint32_t type, int32_t err, int32_t user, const std::string& dir) {
    SdEvent e{};
    e.type = type; e.errorCode = err; e.userId = user;
    std::strncpy(e.dirName, dir.c_str(), sizeof(e.dirName) - 1);
    std::lock_guard<std::mutex> lk(g_sd_mtx);
    g_events.push_back(e);
}

// ---------------------------------------------------------------------------
// Initialisation
// ---------------------------------------------------------------------------
static int SYSV_ABI hle_sceSaveDataInitialize(const void*) {
    std::error_code ec;
    fs::create_directories(sd_root(), ec);
    return 0;
}
static int SYSV_ABI hle_sceSaveDataTerminate() {
    std::lock_guard<std::mutex> lk(g_sd_mtx);
    for (int i = 0; i < 16; ++i) if (g_slots[i].used) { vfs_set_mount("/savedata" + std::to_string(i), ""); g_slots[i] = MountSlot{}; }
    return 0;
}

// ---------------------------------------------------------------------------
// Montage
// ---------------------------------------------------------------------------
static int do_mount(const std::string& dir, uint32_t mode, uint64_t blocks, SdMountResult* res) {
    if (!res || !valid_dirname(dir)) return SD_ERR_PARAMETER;
    const fs::path host = sd_root() / dir;
    std::error_code ec;
    const bool exists = fs::is_directory(host, ec);
    const bool create = (mode & 4) || (mode & 32); // CREATE / CREATE2
    std::memset(res, 0, sizeof(*res));
    if (!exists && !create) return SD_ERR_NOT_FOUND;
    if (exists && (mode & 4) && !(mode & 32) && !(mode & 2) && !(mode & 1)) return SD_ERR_EXISTS;
    std::lock_guard<std::mutex> lk(g_sd_mtx);
    for (int i = 0; i < 16; ++i) if (g_slots[i].used && g_slots[i].dir == dir) return SD_ERR_BUSY;
    int slot = -1;
    for (int i = 0; i < 16; ++i) if (!g_slots[i].used) { slot = i; break; }
    if (slot < 0) return SD_ERR_MOUNT_FULL;
    if (!exists) {
        fs::create_directories(host / "sce_sys", ec);
        SdParam p{};
        p.mtime = static_cast<int64_t>(std::time(nullptr));
        write_param(host, p);
        res->mountStatus = 1; // SCE_SAVE_DATA_MOUNT_STATUS_CREATED
    }
    g_slots[slot] = MountSlot{true, dir, host.string(), (mode & 1) && !(mode & 2), blocks ? blocks : DEFAULT_BLOCKS};
    const std::string mp = "/savedata" + std::to_string(slot);
    vfs_set_mount(mp, host.string());
    std::strncpy(res->mountPoint, mp.c_str(), sizeof(res->mountPoint) - 1);
    res->requiredBlocks = 0;
    return 0;
}
static int SYSV_ABI hle_sceSaveDataMount(const SdMount* m, SdMountResult* res) {
    if (!m) return SD_ERR_PARAMETER;
    int r = do_mount(dirname_str(m->dirName), m->mountMode, m->blocks, res);
    HLE_DBG("SaveData", "Mount('" << dirname_str(m->dirName) << "', mode=0x" << std::hex << m->mountMode << ") -> 0x" << r << std::dec);
    return r;
}
static int SYSV_ABI hle_sceSaveDataMount2(const SdMount2* m, SdMountResult* res) {
    if (!m) return SD_ERR_PARAMETER;
    int r = do_mount(dirname_str(m->dirName), m->mountMode, m->blocks, res);
    HLE_DBG("SaveData", "Mount2('" << dirname_str(m->dirName) << "', mode=0x" << std::hex << m->mountMode << ") -> 0x" << r << std::dec);
    return r;
}
static int do_umount(const char* mp, bool backup) {
    std::string dir;
    int32_t user = 0;
    {
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        const int s = slot_from_mountpoint(mp);
        if (s < 0) return SD_ERR_NOT_MOUNTED;
        dir = g_slots[s].dir;
        // mtime mis a jour au demontage en ecriture
        if (!g_slots[s].rdonly) {
            SdParam p{};
            read_param(g_slots[s].host, p);
            p.mtime = static_cast<int64_t>(std::time(nullptr));
            write_param(g_slots[s].host, p);
        }
        vfs_set_mount("/savedata" + std::to_string(s), "");
        g_slots[s] = MountSlot{};
    }
    if (backup) {
        std::error_code ec;
        const fs::path dst = sd_backup_root() / dir;
        fs::remove_all(dst, ec);
        fs::create_directories(dst.parent_path(), ec);
        fs::copy(sd_root() / dir, dst, fs::copy_options::recursive, ec);
        push_event(1, ec ? SD_ERR_NOT_FOUND : 0, user, dir); // UMOUNT_BACKUP_END
    }
    return 0;
}
static int SYSV_ABI hle_sceSaveDataUmount(const char* mp) { return do_umount(mp, false); }
static int SYSV_ABI hle_sceSaveDataUmountWithBackup(const char* mp) { return do_umount(mp, true); }
static int SYSV_ABI hle_sceSaveDataGetMountInfo(const char* mp, SdMountInfo* info) {
    if (!info) return SD_ERR_PARAMETER;
    std::lock_guard<std::mutex> lk(g_sd_mtx);
    const int s = slot_from_mountpoint(mp);
    if (s < 0) return SD_ERR_NOT_MOUNTED;
    std::memset(info, 0, sizeof(*info));
    info->blocks = g_slots[s].blocks;
    const uint64_t used = dir_blocks_used(g_slots[s].host);
    info->freeBlocks = (info->blocks > used) ? (info->blocks - used) : 0;
    return 0;
}

// ---------------------------------------------------------------------------
// Parametres / icone
// ---------------------------------------------------------------------------
static int SYSV_ABI hle_sceSaveDataGetParam(const char* mp, uint32_t type, void* buf, size_t size, size_t* got) {
    if (!buf) return SD_ERR_PARAMETER;
    fs::path host;
    {
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        const int s = slot_from_mountpoint(mp);
        if (s < 0) return SD_ERR_NOT_MOUNTED;
        host = g_slots[s].host;
    }
    SdParam p{};
    read_param(host, p);
    const void* src = nullptr;
    size_t n = 0;
    switch (type) {
        case 0: src = &p; n = sizeof(p); break;
        case 1: src = p.title; n = std::min<size_t>(sizeof(p.title), std::strlen(p.title) + 1); break;
        case 2: src = p.subTitle; n = std::min<size_t>(sizeof(p.subTitle), std::strlen(p.subTitle) + 1); break;
        case 3: src = p.detail; n = std::min<size_t>(sizeof(p.detail), std::strlen(p.detail) + 1); break;
        case 4: src = &p.userParam; n = 4; break;
        case 5: src = &p.mtime; n = 8; break;
        default: return SD_ERR_PARAMETER;
    }
    n = std::min(n, size);
    std::memcpy(buf, src, n);
    if (got) *got = n;
    return 0;
}
static int SYSV_ABI hle_sceSaveDataSetParam(const char* mp, uint32_t type, const void* buf, size_t size) {
    if (!buf) return SD_ERR_PARAMETER;
    fs::path host;
    {
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        const int s = slot_from_mountpoint(mp);
        if (s < 0) return SD_ERR_NOT_MOUNTED;
        host = g_slots[s].host;
    }
    SdParam p{};
    read_param(host, p);
    auto copy_str = [&](char* dst, size_t cap) { const size_t n = std::min(size, cap - 1); std::memcpy(dst, buf, n); dst[n] = '\0'; };
    switch (type) {
        case 0: std::memcpy(&p, buf, std::min(size, sizeof(p))); break;
        case 1: copy_str(p.title, sizeof(p.title)); break;
        case 2: copy_str(p.subTitle, sizeof(p.subTitle)); break;
        case 3: copy_str(p.detail, sizeof(p.detail)); break;
        case 4: std::memcpy(&p.userParam, buf, std::min<size_t>(size, 4)); break;
        default: return SD_ERR_PARAMETER;
    }
    p.mtime = static_cast<int64_t>(std::time(nullptr));
    write_param(host, p);
    return 0;
}
static int SYSV_ABI hle_sceSaveDataSaveIcon(const char* mp, const SdIcon* icon) {
    if (!icon || !icon->buf) return SD_ERR_PARAMETER;
    fs::path host;
    {
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        const int s = slot_from_mountpoint(mp);
        if (s < 0) return SD_ERR_NOT_MOUNTED;
        host = g_slots[s].host;
    }
    std::error_code ec;
    fs::create_directories(host / "sce_sys", ec);
    std::ofstream f(host / "sce_sys" / "icon0.png", std::ios::binary | std::ios::trunc);
    f.write(static_cast<const char*>(icon->buf), static_cast<std::streamsize>(icon->dataSize ? icon->dataSize : icon->bufSize));
    return 0;
}
static int load_icon_file(const fs::path& file, SdIcon* icon) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return SD_ERR_NOT_FOUND;
    std::vector<char> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    icon->dataSize = d.size();
    if (icon->buf && icon->bufSize) std::memcpy(icon->buf, d.data(), std::min(d.size(), icon->bufSize));
    return 0;
}
static int SYSV_ABI hle_sceSaveDataLoadIcon(const char* mp, SdIcon* icon) {
    if (!icon) return SD_ERR_PARAMETER;
    fs::path host;
    {
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        const int s = slot_from_mountpoint(mp);
        if (s < 0) return SD_ERR_NOT_MOUNTED;
        host = g_slots[s].host;
    }
    return load_icon_file(host / "sce_sys" / "icon0.png", icon);
}

// ---------------------------------------------------------------------------
// Recherche / suppression
// ---------------------------------------------------------------------------
// Motif SDK : '%' = n'importe quelle suite, '_' = un caractere
static bool like_match(const char* p, const char* s) {
    if (!*p) return !*s;
    if (*p == '%') { for (;; ++s) { if (like_match(p + 1, s)) return true; if (!*s) return false; } }
    if (!*s) return false;
    return (*p == '_' || *p == *s) && like_match(p + 1, s + 1);
}
static int SYSV_ABI hle_sceSaveDataDirNameSearch(const SdSearchCond* cond, SdSearchResult* res) {
    if (!cond || !res) return SD_ERR_PARAMETER;
    const std::string pat = cond->dirName ? dirname_str(cond->dirName) : std::string("%");
    struct Hit { std::string name; SdParam p; uint64_t used; };
    std::vector<Hit> hits;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(sd_root(), ec)) {
        if (!e.is_directory(ec)) continue;
        const std::string n = e.path().filename().string();
        if (!like_match(pat.c_str(), n.c_str())) continue;
        Hit h{n, {}, dir_blocks_used(e.path())};
        read_param(e.path(), h.p);
        hits.push_back(std::move(h));
    }
    std::sort(hits.begin(), hits.end(), [&](const Hit& a, const Hit& b) {
        bool lt;
        switch (cond->key) {
            case 1: lt = a.p.userParam < b.p.userParam; break;
            case 2: lt = a.used < b.used; break;
            case 3: lt = a.p.mtime < b.p.mtime; break;
            case 5: lt = a.used > b.used; break;
            default: lt = a.name < b.name; break;
        }
        return cond->order == 1 ? !lt && (a.name != b.name) : lt;
    });
    const uint32_t cap = res->dirNames ? res->dirNamesNum : 0;
    res->hitNum = static_cast<uint32_t>(hits.size());
    res->setNum = std::min<uint32_t>(cap, res->hitNum);
    for (uint32_t i = 0; i < res->setNum; ++i) {
        char* dn = res->dirNames + i * DIRNAME_LEN;
        std::memset(dn, 0, DIRNAME_LEN);
        std::strncpy(dn, hits[i].name.c_str(), DIRNAME_LEN - 1);
        if (res->params) res->params[i] = hits[i].p;
        if (res->infos) {
            std::memset(&res->infos[i], 0, sizeof(SdSearchInfo));
            res->infos[i].blocks = DEFAULT_BLOCKS;
            res->infos[i].freeBlocks = DEFAULT_BLOCKS - std::min<uint64_t>(DEFAULT_BLOCKS, hits[i].used);
        }
    }
    HLE_DBG("SaveData", "DirNameSearch('" << pat << "') -> hits=" << res->hitNum);
    return 0;
}
static int SYSV_ABI hle_sceSaveDataDelete(const SdDelete* del) {
    if (!del) return SD_ERR_PARAMETER;
    const std::string dir = dirname_str(del->dirName);
    if (!valid_dirname(dir)) return SD_ERR_PARAMETER;
    {
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        for (const auto& s : g_slots) if (s.used && s.dir == dir) return SD_ERR_BUSY;
    }
    std::error_code ec;
    if (!fs::exists(sd_root() / dir, ec)) return SD_ERR_NOT_FOUND;
    fs::remove_all(sd_root() / dir, ec);
    return 0;
}

// ---------------------------------------------------------------------------
// Sauvegardes de secours + evenements
// ---------------------------------------------------------------------------
static int SYSV_ABI hle_sceSaveDataBackup(const SdBackup* b) {
    if (!b) return SD_ERR_PARAMETER;
    const std::string dir = dirname_str(b->dirName);
    if (!valid_dirname(dir)) return SD_ERR_PARAMETER;
    std::error_code ec;
    if (!fs::is_directory(sd_root() / dir, ec)) return SD_ERR_NOT_FOUND;
    const fs::path dst = sd_backup_root() / dir;
    fs::remove_all(dst, ec);
    fs::create_directories(dst.parent_path(), ec);
    fs::copy(sd_root() / dir, dst, fs::copy_options::recursive, ec);
    push_event(2, ec ? SD_ERR_NOT_FOUND : 0, b->userId, dir); // BACKUP_END
    return 0;
}
static int SYSV_ABI hle_sceSaveDataCheckBackupData(const SdCheckBackup* c) {
    if (!c) return SD_ERR_PARAMETER;
    const fs::path src = sd_backup_root() / dirname_str(c->dirName);
    std::error_code ec;
    if (!fs::is_directory(src, ec)) return SD_ERR_NOT_FOUND;
    if (c->param) read_param(src, *c->param);
    if (c->icon) load_icon_file(src / "sce_sys" / "icon0.png", c->icon);
    return 0;
}
static int SYSV_ABI hle_sceSaveDataRestoreBackupData(const SdRestoreBackup* r) {
    if (!r) return SD_ERR_PARAMETER;
    const std::string dir = dirname_str(r->dirName);
    const fs::path src = sd_backup_root() / dir;
    std::error_code ec;
    if (!fs::is_directory(src, ec)) return SD_ERR_NOT_FOUND;
    {
        std::lock_guard<std::mutex> lk(g_sd_mtx);
        for (const auto& s : g_slots) if (s.used && s.dir == dir) return SD_ERR_BUSY;
    }
    fs::remove_all(sd_root() / dir, ec);
    fs::copy(src, sd_root() / dir, fs::copy_options::recursive, ec);
    return ec ? SD_ERR_NOT_FOUND : 0;
}
static int SYSV_ABI hle_sceSaveDataGetEventResult(const void* evParam, SdEvent* ev) {
    (void)evParam;
    if (!ev) return SD_ERR_PARAMETER;
    std::lock_guard<std::mutex> lk(g_sd_mtx);
    if (g_events.empty()) return SD_ERR_NOT_FOUND;
    *ev = g_events.front();
    g_events.pop_front();
    return 0;
}
// Les operations sont synchrones : progression toujours terminee
static int SYSV_ABI hle_sceSaveDataGetProgress(float* progress) { if (!progress) return SD_ERR_PARAMETER; *progress = 1.0f; return 0; }
static int SYSV_ABI hle_sceSaveDataClearProgress() { return 0; }

// ---------------------------------------------------------------------------
// Memoire de sauvegarde (SaveDataMemory2)
// ---------------------------------------------------------------------------
static fs::path mem_file(uint32_t slot) { return fs::path(vfs_user_base()) / "savedata_memory" / ("slot" + std::to_string(slot) + ".dat"); }
static size_t g_mem_size[16] = {};
static int SYSV_ABI hle_sceSaveDataSetupSaveDataMemory2(const SdMemorySetup2* s, SdMemorySetupResult* r) {
    if (!s || s->slotId >= 16) return SD_ERR_PARAMETER;
    const fs::path f = mem_file(s->slotId);
    std::error_code ec;
    fs::create_directories(f.parent_path(), ec);
    size_t existed = 0;
    if (fs::exists(f, ec)) existed = static_cast<size_t>(fs::file_size(f, ec));
    if (existed < s->memorySize) {
        std::ofstream o(f, std::ios::binary | std::ios::app);
        std::vector<char> z(s->memorySize - existed, 0);
        o.write(z.data(), static_cast<std::streamsize>(z.size()));
    }
    g_mem_size[s->slotId] = s->memorySize;
    if (s->initParam && !existed) write_param(f.parent_path() / ("slot" + std::to_string(s->slotId)), *s->initParam);
    if (r) { std::memset(r, 0, sizeof(*r)); r->existedMemorySize = existed; }
    return 0;
}
static int SYSV_ABI hle_sceSaveDataSetupSaveDataMemory(int32_t userId, size_t size, const SdParam* param) {
    SdMemorySetup2 s{};
    s.userId = userId; s.memorySize = size; s.initParam = param;
    return hle_sceSaveDataSetupSaveDataMemory2(&s, nullptr);
}
static int SYSV_ABI hle_sceSaveDataGetSaveDataMemory2(SdMemoryGet2* g) {
    if (!g || g->slotId >= 16) return SD_ERR_PARAMETER;
    if (g->data && g->data->buf) {
        std::ifstream f(mem_file(g->slotId), std::ios::binary);
        if (!f) return SD_ERR_NOT_FOUND;
        f.seekg(g->data->offset);
        f.read(static_cast<char*>(g->data->buf), static_cast<std::streamsize>(g->data->bufSize));
    }
    if (g->param) read_param(mem_file(g->slotId).parent_path() / ("slot" + std::to_string(g->slotId)), *g->param);
    if (g->icon) load_icon_file(mem_file(g->slotId).parent_path() / ("slot" + std::to_string(g->slotId)) / "sce_sys" / "icon0.png", g->icon);
    return 0;
}
static int SYSV_ABI hle_sceSaveDataGetSaveDataMemory(int32_t userId, void* buf, size_t size, int64_t offset) {
    SdMemoryData d{buf, size, offset, {}};
    SdMemoryGet2 g{};
    g.userId = userId; g.data = &d;
    return hle_sceSaveDataGetSaveDataMemory2(&g);
}
static int SYSV_ABI hle_sceSaveDataSetSaveDataMemory2(const SdMemorySet2* s) {
    if (!s || s->slotId >= 16) return SD_ERR_PARAMETER;
    const fs::path f = mem_file(s->slotId);
    if (s->data) {
        const uint32_t n = s->dataNum ? s->dataNum : 1;
        std::fstream o(f, std::ios::binary | std::ios::in | std::ios::out);
        if (!o) { std::ofstream c(f, std::ios::binary); c.close(); o.open(f, std::ios::binary | std::ios::in | std::ios::out); }
        for (uint32_t i = 0; i < n; ++i) {
            const SdMemoryData& d = s->data[i];
            if (!d.buf) continue;
            o.seekp(d.offset);
            o.write(static_cast<const char*>(d.buf), static_cast<std::streamsize>(d.bufSize));
        }
    }
    const fs::path meta = f.parent_path() / ("slot" + std::to_string(s->slotId));
    if (s->param) write_param(meta, *s->param);
    if (s->icon && s->icon->buf) {
        std::error_code ec;
        fs::create_directories(meta / "sce_sys", ec);
        std::ofstream o(meta / "sce_sys" / "icon0.png", std::ios::binary | std::ios::trunc);
        o.write(static_cast<const char*>(s->icon->buf), static_cast<std::streamsize>(s->icon->dataSize ? s->icon->dataSize : s->icon->bufSize));
    }
    return 0;
}
static int SYSV_ABI hle_sceSaveDataSetSaveDataMemory(int32_t userId, const void* buf, size_t size, int64_t offset) {
    SdMemoryData d{const_cast<void*>(buf), size, offset, {}};
    SdMemorySet2 s{};
    s.userId = userId; s.data = &d; s.dataNum = 1;
    return hle_sceSaveDataSetSaveDataMemory2(&s);
}
static int SYSV_ABI hle_sceSaveDataSyncSaveDataMemory(const void*) { return 0; } // ecritures deja sur disque

// ---------------------------------------------------------------------------
// Dialogue de sauvegarde : pas d'interface systeme -> se termine aussitot avec OK
// Statuts : 0 NONE, 1 INITIALIZED, 2 RUNNING, 3 FINISHED
// ---------------------------------------------------------------------------
static std::atomic<int> g_sddlg_status{0};
struct SdDialogResult { uint32_t mode; int32_t result; uint32_t buttonId; int32_t pad; char* dirName; SdParam* param; void* userData; uint8_t reserved[32]; };
static int SYSV_ABI hle_sceSaveDataDialogInitialize() { g_sddlg_status = 1; return 0; }
static int SYSV_ABI hle_sceSaveDataDialogOpen(const void* p) { (void)p; g_sddlg_status = 3; return 0; }
static int SYSV_ABI hle_sceSaveDataDialogUpdateStatus() { return g_sddlg_status.load(); }
static int SYSV_ABI hle_sceSaveDataDialogGetStatus() { return g_sddlg_status.load(); }
static int SYSV_ABI hle_sceSaveDataDialogGetResult(SdDialogResult* r) {
    if (!r) return SD_ERR_PARAMETER;
    char* dn = r->dirName; SdParam* pp = r->param; void* ud = r->userData;
    std::memset(r, 0, sizeof(*r));
    r->dirName = dn; r->param = pp; r->userData = ud;
    r->result = 0;   // SCE_COMMON_DIALOG_RESULT_OK
    r->buttonId = 1; // YES / OK
    return 0;
}
static int SYSV_ABI hle_sceSaveDataDialogClose(const void* p) { (void)p; g_sddlg_status = 3; return 0; }
static int SYSV_ABI hle_sceSaveDataDialogTerminate() { g_sddlg_status = 0; return 0; }
static int SYSV_ABI hle_sceSaveDataDialogIsReadyToDisplay() { return 1; }
static int SYSV_ABI hle_sceSaveDataDialogProgressBarInc(int target, uint32_t delta) { (void)target; (void)delta; return 0; }
static int SYSV_ABI hle_sceSaveDataDialogProgressBarSetValue(int target, uint32_t rate) { (void)target; (void)rate; return 0; }

// ---------------------------------------------------------------------------
// AppContent / DiscMap
// ---------------------------------------------------------------------------
static int SYSV_ABI hle_sceAppContentTemporaryDataGetAvailableSpaceKb(const char* mountPoint, size_t* availKb) {
    (void)mountPoint;
    if (availKb) *availKb = 1024ULL * 1024ULL; // 1 Go libre
    return 0;
}
static int SYSV_ABI hle_sceAppContentDownloadDataGetAvailableSpaceKb(const char* mountPoint, size_t* availKb) {
    return hle_sceAppContentTemporaryDataGetAvailableSpaceKb(mountPoint, availKb);
}
static int SYSV_ABI hle_sceAppContentGetAddcontInfoList(uint32_t serviceLabel, void* list, uint32_t listNum, uint32_t* hitNum) {
    (void)serviceLabel; (void)list; (void)listNum;
    if (hitNum) *hitNum = 0; // aucun contenu additionnel installe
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
    std::error_code ec;
    fs::create_directories(vfs_translate_path("/temp0"), ec);
    return 0;
}
// Vide /temp0 (formatage des donnees temporaires)
static int SYSV_ABI hle_sceAppContentTemporaryDataFormat(const char* mountPoint) {
    std::error_code ec;
    const std::string host = vfs_translate_path(mountPoint ? mountPoint : "/temp0");
    for (const auto& e : fs::directory_iterator(host, ec)) fs::remove_all(e.path(), ec);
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

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_savedata(SyscallManager& mgr) {
    REG_HLE("sceSaveDataInitialize", hle_sceSaveDataInitialize);
    REG_HLE("sceSaveDataInitialize2", hle_sceSaveDataInitialize);
    REG_HLE("sceSaveDataInitialize3", hle_sceSaveDataInitialize);
    REG_HLE("sceSaveDataTerminate", hle_sceSaveDataTerminate);
    REG_HLE("sceSaveDataMount", hle_sceSaveDataMount);
    REG_HLE("sceSaveDataMount2", hle_sceSaveDataMount2);
    REG_HLE("sceSaveDataUmount", hle_sceSaveDataUmount);
    REG_HLE("sceSaveDataUmount2", hle_sceSaveDataUmount);
    REG_HLE("sceSaveDataUmountWithBackup", hle_sceSaveDataUmountWithBackup);
    REG_HLE("sceSaveDataGetMountInfo", hle_sceSaveDataGetMountInfo);
    REG_HLE("sceSaveDataGetParam", hle_sceSaveDataGetParam);
    REG_HLE("sceSaveDataSetParam", hle_sceSaveDataSetParam);
    REG_HLE("sceSaveDataSaveIcon", hle_sceSaveDataSaveIcon);
    REG_HLE("sceSaveDataLoadIcon", hle_sceSaveDataLoadIcon);
    REG_HLE("sceSaveDataDirNameSearch", hle_sceSaveDataDirNameSearch);
    REG_HLE("sceSaveDataDelete", hle_sceSaveDataDelete);
    REG_HLE("sceSaveDataBackup", hle_sceSaveDataBackup);
    REG_HLE("sceSaveDataCheckBackupData", hle_sceSaveDataCheckBackupData);
    REG_HLE("sceSaveDataRestoreBackupData", hle_sceSaveDataRestoreBackupData);
    REG_HLE("sceSaveDataGetEventResult", hle_sceSaveDataGetEventResult);
    REG_HLE("sceSaveDataGetProgress", hle_sceSaveDataGetProgress);
    REG_HLE("sceSaveDataClearProgress", hle_sceSaveDataClearProgress);
    REG_HLE("sceSaveDataSetupSaveDataMemory", hle_sceSaveDataSetupSaveDataMemory);
    REG_HLE("sceSaveDataSetupSaveDataMemory2", hle_sceSaveDataSetupSaveDataMemory2);
    REG_HLE("sceSaveDataGetSaveDataMemory", hle_sceSaveDataGetSaveDataMemory);
    REG_HLE("sceSaveDataGetSaveDataMemory2", hle_sceSaveDataGetSaveDataMemory2);
    REG_HLE("sceSaveDataSetSaveDataMemory", hle_sceSaveDataSetSaveDataMemory);
    REG_HLE("sceSaveDataSetSaveDataMemory2", hle_sceSaveDataSetSaveDataMemory2);
    REG_HLE("sceSaveDataSyncSaveDataMemory", hle_sceSaveDataSyncSaveDataMemory);
    REG_HLE("sceSaveDataDialogInitialize", hle_sceSaveDataDialogInitialize);
    REG_HLE("sceSaveDataDialogOpen", hle_sceSaveDataDialogOpen);
    REG_HLE("sceSaveDataDialogUpdateStatus", hle_sceSaveDataDialogUpdateStatus);
    REG_HLE("sceSaveDataDialogGetStatus", hle_sceSaveDataDialogGetStatus);
    REG_HLE("sceSaveDataDialogGetResult", hle_sceSaveDataDialogGetResult);
    REG_HLE("sceSaveDataDialogClose", hle_sceSaveDataDialogClose);
    REG_HLE("sceSaveDataDialogTerminate", hle_sceSaveDataDialogTerminate);
    REG_HLE("sceSaveDataDialogIsReadyToDisplay", hle_sceSaveDataDialogIsReadyToDisplay);
    REG_HLE("sceSaveDataDialogProgressBarInc", hle_sceSaveDataDialogProgressBarInc);
    REG_HLE("sceSaveDataDialogProgressBarSetValue", hle_sceSaveDataDialogProgressBarSetValue);
    REG_HLE("sceAppContentGetAddcontInfoList", hle_sceAppContentGetAddcontInfoList);
    REG_HLE("sceAppContentAppParamGetInt", hle_sceAppContentAppParamGetInt);
    REG_HLE("sceAppContentTemporaryDataMount2", hle_sceAppContentTemporaryDataMount2);
    REG_HLE("sceAppContentTemporaryDataUnmount", hle_sceCommonStubZero);
    REG_HLE("sceAppContentTemporaryDataFormat", hle_sceAppContentTemporaryDataFormat);
    REG_HLE("sceAppContentTemporaryDataGetAvailableSpaceKb", hle_sceAppContentTemporaryDataGetAvailableSpaceKb);
    REG_HLE("sceAppContentDownloadDataGetAvailableSpaceKb", hle_sceAppContentDownloadDataGetAvailableSpaceKb);
    REG_HLE("sceAppContentAddcontMount", hle_sceCommonStubZero);
    REG_HLE("sceAppContentAddcontUnmount", hle_sceCommonStubZero);
    REG_HLE("sceDiscMapIsRequestOnHDD", hle_sceDiscMapIsRequestOnHDD);
    REG_HLE("sceDiscMapGetPackageSize", hle_sceCommonStubZero);
    REG_HLE("sceAppContentInitialize", hle_sceAppContentInitialize);
}

} // namespace Kernel
