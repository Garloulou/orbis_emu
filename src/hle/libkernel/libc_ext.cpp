// =========================================================================
// libc etendue (HLE) : stdio, ctype, chaines, caracteres larges, conversions,
// tri, temps, environnement, setjmp/contextes, sysctl, inet_*.
// Utilisee quand le jeu n'embarque pas libc.prx et que la libc du firmware
// n'est pas chargee. Les exports d'une libc chargee restent prioritaires.
//
// Particularites PS4 (FreeBSD amd64) respectees :
//  - wchar_t = 32 bits (16 bits sous Windows) : fonctions wcs* reecrites ;
//  - long = 64 bits ; struct tm avec tm_gmtoff / tm_zone ;
//  - va_list System V (cf. sysv_format) ;
//  - codes errno FreeBSD.
// =========================================================================

#include "hle/hle_internal.h"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <map>
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#include <sys/utime.h>
#endif

namespace Kernel {

namespace fs = std::filesystem;
using wchar32 = uint32_t;

// errno FreeBSD les plus courants
enum : int { P_ENOENT = 2, P_EIO = 5, P_EBADF = 9, P_ENOMEM = 12, P_EACCES = 13, P_EEXIST = 17,
             P_EINVAL = 22, P_ERANGE = 34, P_EAGAIN = 35, P_ENOTSUP = 45, P_EAFNOSUPPORT = 47 };

static int host_errno_to_ps4(int e) {
    switch (e) {
        case ENOENT: return P_ENOENT; case EIO: return P_EIO; case EBADF: return P_EBADF;
        case ENOMEM: return P_ENOMEM; case EACCES: return P_EACCES; case EEXIST: return P_EEXIST;
        case EINVAL: return P_EINVAL; case ERANGE: return P_ERANGE;
        default: return e ? P_EIO : 0;
    }
}

// =========================================================================
// stdio : les FILE* du jeu sont des FILE* hote (opaques pour lui).
// =========================================================================
static FILE* g_stdin_ptr = stdin;
static FILE* g_stdout_ptr = stdout;
static FILE* g_stderr_ptr = stderr;
static int g_isthreaded = 1;
static int g_mb_cur_max = 1; // locale "C" : 1 octet par caractere

static std::string host_mode(const char* mode) {
    std::string m = mode ? mode : "r";
    if (m.find('b') == std::string::npos) m.push_back('b'); // pas de conversion CRLF
    return m;
}

static FILE* SYSV_ABI hle_fopen(const char* path, const char* mode) {
    if (!path) { t_errno = P_EINVAL; return nullptr; }
    const std::string host = vfs_translate_path(path);
    const std::string m = host_mode(mode);
    if (m[0] == 'w' || m[0] == 'a') {
        std::error_code ec;
        fs::create_directories(fs::path(host).parent_path(), ec);
    }
    FILE* f = std::fopen(host.c_str(), m.c_str());
    if (!f) t_errno = host_errno_to_ps4(errno);
    restore_current_tcb_fs();
    return f;
}
static FILE* SYSV_ABI hle_freopen(const char* path, const char* mode, FILE* f) {
    FILE* r = path ? std::freopen(vfs_translate_path(path).c_str(), host_mode(mode).c_str(), f) : f;
    if (!r) t_errno = host_errno_to_ps4(errno);
    return r;
}
static FILE* SYSV_ABI hle_fdopen(int fd, const char* mode) {
#ifdef _WIN32
    FILE* f = _fdopen(fd, host_mode(mode).c_str());
#else
    FILE* f = ::fdopen(fd, host_mode(mode).c_str());
#endif
    if (!f) t_errno = host_errno_to_ps4(errno);
    return f;
}
static int SYSV_ABI hle_fclose(FILE* f) {
    if (!f || f == stdout || f == stderr || f == stdin) return 0;
    return std::fclose(f);
}
static size_t SYSV_ABI hle_fread(void* p, size_t sz, size_t n, FILE* f) { if (!f) return 0; size_t r = std::fread(p, sz, n, f); restore_current_tcb_fs(); return r; }
static size_t SYSV_ABI hle_fwrite(const void* p, size_t sz, size_t n, FILE* f) { if (!f) return 0; size_t r = std::fwrite(p, sz, n, f); if (f == stdout || f == stderr) std::fflush(f); restore_current_tcb_fs(); return r; }
static int SYSV_ABI hle_fputc(int c, FILE* f) { return f ? std::fputc(c, f) : -1; }
static int SYSV_ABI hle_fputs(const char* s, FILE* f) { return (f && s) ? std::fputs(s, f) : -1; }
static int SYSV_ABI hle_fgetc(FILE* f) { return f ? std::fgetc(f) : -1; }
static char* SYSV_ABI hle_fgets(char* s, int n, FILE* f) { return f ? std::fgets(s, n, f) : nullptr; }
static int SYSV_ABI hle_ungetc(int c, FILE* f) { return f ? std::ungetc(c, f) : -1; }
static int SYSV_ABI hle_fflush(FILE* f) { return std::fflush(f); }
static int SYSV_ABI hle_feof(FILE* f) { return f ? std::feof(f) : 1; }
static int SYSV_ABI hle_ferror(FILE* f) { return f ? std::ferror(f) : 1; }
static int SYSV_ABI hle_fileno(FILE* f) {
#ifdef _WIN32
    return f ? _fileno(f) : -1;
#else
    return f ? ::fileno(f) : -1;
#endif
}
// whence : SEEK_SET/CUR/END identiques (0/1/2)
static int SYSV_ABI hle_fseeko(FILE* f, int64_t off, int whence) {
#ifdef _WIN32
    return f ? _fseeki64(f, off, whence) : -1;
#else
    return f ? ::fseeko(f, off, whence) : -1;
#endif
}
static int SYSV_ABI hle_fseek(FILE* f, long long off, int whence) { return hle_fseeko(f, off, whence); }
static int64_t SYSV_ABI hle_ftello(FILE* f) {
#ifdef _WIN32
    return f ? _ftelli64(f) : -1;
#else
    return f ? ::ftello(f) : -1;
#endif
}
// setvbuf : modes FreeBSD _IOFBF=0, _IOLBF=1, _IONBF=2 (Windows : 0, 0x40, 4)
static int SYSV_ABI hle_setvbuf(FILE* f, char* buf, int mode, size_t size) {
    if (!f) return -1;
    const int m = (mode == 2) ? _IONBF : (mode == 1 ? _IOLBF : _IOFBF);
    return std::setvbuf(f, buf, m, size ? size : BUFSIZ);
}
static int SYSV_ABI hle_remove(const char* path) {
    if (!path) return -1;
    std::error_code ec;
    if (!fs::remove(vfs_translate_path(path), ec)) { t_errno = P_ENOENT; return -1; }
    return 0;
}
static int SYSV_ABI hle_creat(const char* path, int mode) {
    (void)mode;
    if (!path) return -1;
#ifdef _WIN32
    int fd = _open(vfs_translate_path(path).c_str(), _O_CREAT | _O_TRUNC | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    int fd = ::creat(vfs_translate_path(path).c_str(), 0644);
#endif
    if (fd < 0) t_errno = host_errno_to_ps4(errno);
    return fd;
}
struct ps4_utimbuf { int64_t actime; int64_t modtime; };
static int SYSV_ABI hle_utime(const char* path, const ps4_utimbuf* t) {
    if (!path) return -1;
#ifdef _WIN32
    __utimbuf64 u{};
    if (t) { u.actime = t->actime; u.modtime = t->modtime; }
    return _utime64(vfs_translate_path(path).c_str(), t ? &u : nullptr) == 0 ? 0 : -1;
#else
    return 0;
#endif
}
static char* SYSV_ABI hle_realpath(const char* path, char* resolved) {
    if (!path) { t_errno = P_EINVAL; return nullptr; }
    // Chemin PS4 normalise (on reste dans l'espace de noms du jeu)
    std::string p = fs::path(path).lexically_normal().generic_string();
    if (p.empty()) p = "/";
    char* out = resolved ? resolved : static_cast<char*>(std::malloc(1024));
    if (!out) return nullptr;
    std::strncpy(out, p.c_str(), 1023);
    out[1023] = '\0';
    return out;
}
static char* SYSV_ABI hle_basename(const char* path) {
    static thread_local char buf[1024];
    if (!path || !*path) { std::strcpy(buf, "."); return buf; }
    std::string p(path);
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    const size_t s = p.find_last_of('/');
    std::string b = (s == std::string::npos) ? p : (p.size() == 1 ? p : p.substr(s + 1));
    std::strncpy(buf, b.c_str(), sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    return buf;
}
static int SYSV_ABI hle_pipe(int fds[2]) {
#ifdef _WIN32
    return _pipe(fds, 65536, _O_BINARY);
#else
    return ::pipe(fds);
#endif
}

// opendir / readdir / closedir : struct dirent FreeBSD
struct ps4_dirent { uint32_t d_fileno; uint16_t d_reclen; uint8_t d_type; uint8_t d_namlen; char d_name[256]; };
struct HleDir { std::vector<std::pair<std::string, bool>> entries; size_t pos = 0; ps4_dirent ent{}; };
static void* SYSV_ABI hle_opendir(const char* path) {
    if (!path) { t_errno = P_EINVAL; return nullptr; }
    std::error_code ec;
    const std::string host = vfs_translate_path(path);
    if (!fs::is_directory(host, ec)) { t_errno = P_ENOENT; return nullptr; }
    auto* d = new HleDir();
    d->entries.push_back({".", true});
    d->entries.push_back({"..", true});
    for (const auto& e : fs::directory_iterator(host, ec)) d->entries.push_back({e.path().filename().string(), e.is_directory(ec)});
    return d;
}
static ps4_dirent* SYSV_ABI hle_readdir(void* dir) {
    auto* d = static_cast<HleDir*>(dir);
    if (!d || d->pos >= d->entries.size()) return nullptr;
    const auto& e = d->entries[d->pos++];
    std::memset(&d->ent, 0, sizeof(d->ent));
    d->ent.d_fileno = static_cast<uint32_t>(d->pos);
    d->ent.d_reclen = sizeof(ps4_dirent);
    d->ent.d_type = e.second ? 4 : 8; // DT_DIR / DT_REG
    std::strncpy(d->ent.d_name, e.first.c_str(), 255);
    d->ent.d_namlen = static_cast<uint8_t>(std::strlen(d->ent.d_name));
    return &d->ent;
}
static int SYSV_ABI hle_closedir(void* dir) { delete static_cast<HleDir*>(dir); return 0; }

// --- printf / scanf vers fichiers -----------------------------------------
static int SYSV_ABI hle_vfprintf(FILE* f, const char* fmt, SysvVaList* ap) {
    if (!f || !ap) return -1;
    const std::string s = sysv_format_str(fmt, ap);
    std::fwrite(s.data(), 1, s.size(), f);
    if (f == stdout || f == stderr) std::fflush(f);
    restore_current_tcb_fs();
    return static_cast<int>(s.size());
}
__attribute__((noinline)) static int SYSV_ABI
hle_fprintf(FILE* f, const char* fmt, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
            double f0, double f1, double f2, double f3, double f4, double f5, double f6, double f7) {
    SysvRegSave rs{};
    rs.gp[0] = reinterpret_cast<uint64_t>(f); rs.gp[1] = reinterpret_cast<uint64_t>(fmt);
    rs.gp[2] = a2; rs.gp[3] = a3; rs.gp[4] = a4; rs.gp[5] = a5;
    const double fv[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    for (int i = 0; i < 8; ++i) rs.fp[i * 2] = fv[i];
    SysvVaList ap{2 * 8, 48, static_cast<uint8_t*>(__builtin_frame_address(0)) + 16, reinterpret_cast<uint8_t*>(&rs)};
    return hle_vfprintf(f, fmt, &ap);
}
static int SYSV_ABI hle_vasprintf(char** out, const char* fmt, SysvVaList* ap) {
    if (!out || !ap) return -1;
    const std::string s = sysv_format_str(fmt, ap);
    char* p = static_cast<char*>(std::malloc(s.size() + 1));
    if (!p) { *out = nullptr; return -1; }
    std::memcpy(p, s.c_str(), s.size() + 1);
    *out = p;
    return static_cast<int>(s.size());
}

// scanf : chaque conversion est lue par sscanf hote ("%n" mesure ce qui est consomme),
// la destination vient de la va_list System V. 'l' = 64 bits sur PS4.
static int sysv_scan(const char* in, const char* fmt, SysvVaList* ap) {
    if (!in || !fmt) return -1;
    const char* s = in;
    int assigned = 0;
    bool any_input = false;
    for (const char* p = fmt; *p; ++p) {
        if (std::isspace(static_cast<unsigned char>(*p))) {
            while (std::isspace(static_cast<unsigned char>(*s))) ++s;
            continue;
        }
        if (*p != '%') {
            if (*s != *p) break;
            ++s;
            continue;
        }
        ++p;
        if (*p == '%') { while (std::isspace(static_cast<unsigned char>(*s))) ++s; if (*s != '%') break; ++s; continue; }
        bool suppress = false;
        if (*p == '*') { suppress = true; ++p; }
        std::string width;
        while (*p >= '0' && *p <= '9') width.push_back(*p++);
        int lng = 0; // 0 int, -1 short, -2 char, 1 long(64), 2 long long, 3 long double
        while (*p && std::strchr("hlLqjzt", *p)) {
            if (*p == 'h') lng = (lng == -1) ? -2 : -1;
            else if (*p == 'L') lng = 3;
            else lng = (lng >= 1) ? 2 : 1;
            ++p;
        }
        if (!*p) break;
        char conv = *p;
        std::string set;
        if (conv == '[') {
            set = "[";
            ++p;
            if (*p == '^') set.push_back(*p++);
            if (*p == ']') set.push_back(*p++);
            while (*p && *p != ']') set.push_back(*p++);
            if (!*p) break;
            set.push_back(']');
        }
        if (conv != 'c' && conv != '[' && conv != 'n') while (std::isspace(static_cast<unsigned char>(*s))) ++s;
        if (conv == 'n') {
            if (!suppress) {
                void* dst = reinterpret_cast<void*>(sysv_next_gp(ap));
                const int64_t v = s - in;
                if (lng >= 1) std::memcpy(dst, &v, 8); else { int32_t iv = static_cast<int32_t>(v); std::memcpy(dst, &iv, 4); }
            }
            continue;
        }
        if (!*s) break;
        int used = 0;
        const std::string w = width;
        bool ok = false;
        if (std::strchr("diouxXp", conv)) {
            const bool sgn = (conv == 'd' || conv == 'i');
            const std::string spec = "%" + w + "ll" + std::string(1, conv == 'p' ? 'x' : conv) + "%n";
            long long sv = 0; unsigned long long uv = 0;
            ok = sgn ? (std::sscanf(s, spec.c_str(), &sv, &used) == 1) : (std::sscanf(s, spec.c_str(), &uv, &used) == 1);
            if (ok && !suppress) {
                void* dst = reinterpret_cast<void*>(sysv_next_gp(ap));
                const uint64_t v = sgn ? static_cast<uint64_t>(sv) : uv;
                const size_t sz = (lng >= 1 || conv == 'p') ? 8 : (lng == -1 ? 2 : (lng == -2 ? 1 : 4));
                std::memcpy(dst, &v, sz);
            }
        } else if (std::strchr("fFeEgGaA", conv)) {
            const std::string spec = "%" + w + "lf%n";
            double d = 0;
            ok = std::sscanf(s, spec.c_str(), &d, &used) == 1;
            if (ok && !suppress) {
                void* dst = reinterpret_cast<void*>(sysv_next_gp(ap));
                if (lng == 3) { long double ld = d; std::memcpy(dst, &ld, sizeof(long double)); }
                else if (lng >= 1) std::memcpy(dst, &d, 8);
                else { float fl = static_cast<float>(d); std::memcpy(dst, &fl, 4); }
            }
        } else if (conv == 's' || conv == '[' || conv == 'c') {
            std::string tmp(4096, '\0');
            const std::string spec = "%" + w + (conv == '[' ? set : std::string(1, conv)) + "%n";
            if (conv == 'c') {
                const int cnt = w.empty() ? 1 : std::atoi(w.c_str());
                ok = static_cast<int>(std::strlen(s)) >= cnt;
                if (ok) { std::memcpy(tmp.data(), s, cnt); used = cnt; }
                if (ok && !suppress) std::memcpy(reinterpret_cast<void*>(sysv_next_gp(ap)), tmp.data(), cnt);
            } else {
                ok = std::sscanf(s, spec.c_str(), tmp.data(), &used) == 1;
                if (ok && !suppress) std::strcpy(reinterpret_cast<char*>(sysv_next_gp(ap)), tmp.c_str());
            }
        } else {
            break;
        }
        if (!ok) break;
        any_input = true;
        s += used;
        if (!suppress) ++assigned;
    }
    return (assigned == 0 && !any_input && !*s) ? -1 : assigned;
}
static int SYSV_ABI hle_vsscanf(const char* in, const char* fmt, SysvVaList* ap) {
    return ap ? sysv_scan(in, fmt, ap) : -1;
}
__attribute__((noinline)) static int SYSV_ABI
hle_sscanf(const char* in, const char* fmt, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    SysvRegSave rs{};
    rs.gp[0] = reinterpret_cast<uint64_t>(in); rs.gp[1] = reinterpret_cast<uint64_t>(fmt);
    rs.gp[2] = a2; rs.gp[3] = a3; rs.gp[4] = a4; rs.gp[5] = a5;
    SysvVaList ap{2 * 8, 176, static_cast<uint8_t*>(__builtin_frame_address(0)) + 16, reinterpret_cast<uint8_t*>(&rs)};
    return sysv_scan(in, fmt, &ap);
}

// =========================================================================
// ctype (locale "C")
// =========================================================================
#define CT(name, fn) static int SYSV_ABI hle_##name(int c) { return (c >= 0 && c < 256) ? (fn(static_cast<unsigned char>(c)) ? 1 : 0) : 0; }
CT(isalnum, std::isalnum) CT(isalpha, std::isalpha) CT(iscntrl, std::iscntrl) CT(isgraph, std::isgraph)
CT(islower, std::islower) CT(isprint, std::isprint) CT(ispunct, std::ispunct) CT(isspace, std::isspace)
CT(isupper, std::isupper) CT(isxdigit, std::isxdigit)
#undef CT
static int SYSV_ABI hle_isblank(int c) { return (c == ' ' || c == '\t') ? 1 : 0; }

// =========================================================================
// Chaines
// =========================================================================
static void* SYSV_ABI hle_memrchr(const void* s, int c, size_t n) {
    const unsigned char* p = static_cast<const unsigned char*>(s);
    while (n--) if (p[n] == static_cast<unsigned char>(c)) return const_cast<unsigned char*>(p + n);
    return nullptr;
}
static size_t SYSV_ABI hle_strcspn(const char* s, const char* r) { return std::strcspn(s, r); }
static size_t SYSV_ABI hle_strspn(const char* s, const char* a) { return std::strspn(s, a); }
static const char* SYSV_ABI hle_strpbrk(const char* s, const char* a) { return std::strpbrk(s, a); }
static size_t SYSV_ABI hle_strlcpy(char* d, const char* s, size_t n) {
    const size_t l = std::strlen(s);
    if (n) { const size_t c = std::min(l, n - 1); std::memcpy(d, s, c); d[c] = '\0'; }
    return l;
}
static size_t SYSV_ABI hle_strlcat(char* d, const char* s, size_t n) {
    size_t dl = 0;
    while (dl < n && d[dl]) ++dl;
    if (dl == n) return n + std::strlen(s);
    return dl + hle_strlcpy(d + dl, s, n - dl);
}
static int SYSV_ABI hle_strncasecmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        const int ca = std::tolower(static_cast<unsigned char>(a[i])), cb = std::tolower(static_cast<unsigned char>(b[i]));
        if (ca != cb || !ca) return ca - cb;
    }
    return 0;
}
static int SYSV_ABI hle_strcoll(const char* a, const char* b) { return std::strcmp(a, b); }
static size_t SYSV_ABI hle_strxfrm(char* d, const char* s, size_t n) { return hle_strlcpy(d, s, n); }

static const char* ps4_strerror_text(int e) {
    switch (e) {
        case 0: return "No error: 0";
        case 1: return "Operation not permitted"; case 2: return "No such file or directory";
        case 3: return "No such process"; case 4: return "Interrupted system call";
        case 5: return "Input/output error"; case 9: return "Bad file descriptor";
        case 11: return "Resource deadlock avoided"; case 12: return "Cannot allocate memory";
        case 13: return "Permission denied"; case 14: return "Bad address";
        case 16: return "Device busy"; case 17: return "File exists";
        case 20: return "Not a directory"; case 21: return "Is a directory";
        case 22: return "Invalid argument"; case 24: return "Too many open files";
        case 28: return "No space left on device"; case 34: return "Result too large";
        case 35: return "Resource temporarily unavailable"; case 60: return "Operation timed out";
        case 78: return "Function not implemented";
        default: return "Unknown error";
    }
}
static const char* SYSV_ABI hle_strerror(int e) { return ps4_strerror_text(e); }
static int SYSV_ABI hle_strerror_r(int e, char* buf, size_t n) {
    if (!buf || !n) return P_ERANGE;
    hle_strlcpy(buf, ps4_strerror_text(e), n);
    return 0;
}

// =========================================================================
// Conversions numeriques
// =========================================================================
static double SYSV_ABI hle_atof(const char* s) { return s ? std::strtod(s, nullptr) : 0.0; }
static float SYSV_ABI hle_strtof(const char* s, char** e) { return std::strtof(s, e); }
static long double SYSV_ABI hle_strtold(const char* s, char** e) { return std::strtold(s, e); }
static long long SYSV_ABI hle_strtoll(const char* s, char** e, int b) { return std::strtoll(s, e, b); }
static unsigned long long SYSV_ABI hle_strtoull(const char* s, char** e, int b) { return std::strtoull(s, e, b); }
static int SYSV_ABI hle___isfinite(double d) { return std::isfinite(d) ? 1 : 0; }
static int SYSV_ABI hle___isfinitef(float f) { return std::isfinite(f) ? 1 : 0; }
static int SYSV_ABI hle___isnan(double d) { return std::isnan(d) ? 1 : 0; }
static int SYSV_ABI hle___isnanf(float f) { return std::isnan(f) ? 1 : 0; }
static void SYSV_ABI hle_sincosf(float x, float* s, float* c) { if (s) *s = std::sin(x); if (c) *c = std::cos(x); }

// rand / srand : generateur de FreeBSD (Park-Miller, RAND_MAX = 0x7fffffff)
static uint64_t g_rand_next = 1;
static std::mutex g_rand_mtx;
static int SYSV_ABI hle_rand() {
    std::lock_guard<std::mutex> lk(g_rand_mtx);
    int64_t x = static_cast<int64_t>(g_rand_next % 0x7ffffffe) + 1;
    const int64_t hi = x / 127773, lo = x % 127773;
    x = 16807 * lo - 2836 * hi;
    if (x < 0) x += 0x7fffffff;
    g_rand_next = static_cast<uint64_t>(x - 1);
    return static_cast<int>(x - 1);
}
static void SYSV_ABI hle_srand(unsigned int seed) { std::lock_guard<std::mutex> lk(g_rand_mtx); g_rand_next = seed; }

// =========================================================================
// Tri / recherche avec le comparateur du jeu (ABI System V)
// =========================================================================
using GuestCmp = int (SYSV_ABI*)(const void*, const void*);
static void SYSV_ABI hle_qsort(void* base, size_t n, size_t sz, GuestCmp cmp) {
    if (!base || n < 2 || !sz || !cmp) return;
    uint8_t* b = static_cast<uint8_t*>(base);
    std::vector<size_t> idx(n);
    for (size_t i = 0; i < n; ++i) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(), [&](size_t x, size_t y) { return cmp(b + x * sz, b + y * sz) < 0; });
    std::vector<uint8_t> tmp(n * sz);
    for (size_t i = 0; i < n; ++i) std::memcpy(tmp.data() + i * sz, b + idx[i] * sz, sz);
    std::memcpy(b, tmp.data(), n * sz);
    restore_current_tcb_fs();
}
static void* SYSV_ABI hle_bsearch(const void* key, const void* base, size_t n, size_t sz, GuestCmp cmp) {
    const uint8_t* b = static_cast<const uint8_t*>(base);
    size_t lo = 0, hi = n;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        const int r = cmp(key, b + mid * sz);
        if (r == 0) { restore_current_tcb_fs(); return const_cast<uint8_t*>(b + mid * sz); }
        if (r < 0) hi = mid; else lo = mid + 1;
    }
    restore_current_tcb_fs();
    return nullptr;
}

// =========================================================================
// Caracteres larges (wchar_t 32 bits) - locale "C"
// =========================================================================
static size_t SYSV_ABI hle_wcslen(const wchar32* s) { size_t n = 0; while (s && s[n]) ++n; return n; }
static int SYSV_ABI hle_wcscmp(const wchar32* a, const wchar32* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return (*a < *b) ? -1 : (*a > *b ? 1 : 0);
}
static int SYSV_ABI hle_wcsncmp(const wchar32* a, const wchar32* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
        if (!a[i]) return 0;
    }
    return 0;
}
static int SYSV_ABI hle_wcscoll(const wchar32* a, const wchar32* b) { return hle_wcscmp(a, b); }
static size_t SYSV_ABI hle_wcsxfrm(wchar32* d, const wchar32* s, size_t n) {
    const size_t l = hle_wcslen(s);
    if (n) { const size_t c = std::min(l, n - 1); std::memcpy(d, s, c * 4); d[c] = 0; }
    return l;
}
static wchar32* SYSV_ABI hle_wcsstr(const wchar32* h, const wchar32* nd) {
    if (!*nd) return const_cast<wchar32*>(h);
    for (; *h; ++h) {
        size_t i = 0;
        while (nd[i] && h[i] == nd[i]) ++i;
        if (!nd[i]) return const_cast<wchar32*>(h);
    }
    return nullptr;
}
static wchar32* SYSV_ABI hle_wmemchr(const wchar32* s, wchar32 c, size_t n) {
    for (size_t i = 0; i < n; ++i) if (s[i] == c) return const_cast<wchar32*>(s + i);
    return nullptr;
}
static int SYSV_ABI hle_wmemcmp(const wchar32* a, const wchar32* b, size_t n) {
    for (size_t i = 0; i < n; ++i) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
// Conversion large -> etroite (ASCII/Latin-1) pour reutiliser les parseurs standard
static std::string narrow(const wchar32* s, size_t max = 4096) {
    std::string r;
    for (size_t i = 0; s && s[i] && i < max; ++i) r.push_back(s[i] < 256 ? static_cast<char>(s[i]) : '?');
    return r;
}
template <typename T, typename F>
static T wparse(const wchar32* s, wchar32** end, F fn) {
    const std::string n = narrow(s);
    char* e = nullptr;
    const T v = fn(n.c_str(), &e);
    if (end) *end = const_cast<wchar32*>(s) + (e - n.c_str());
    return v;
}
static long long SYSV_ABI hle_wcstol(const wchar32* s, wchar32** e, int b) { return wparse<long long>(s, e, [b](const char* p, char** q) { return std::strtoll(p, q, b); }); }
static unsigned long long SYSV_ABI hle_wcstoul(const wchar32* s, wchar32** e, int b) { return wparse<unsigned long long>(s, e, [b](const char* p, char** q) { return std::strtoull(p, q, b); }); }
static double SYSV_ABI hle_wcstod(const wchar32* s, wchar32** e) { return wparse<double>(s, e, [](const char* p, char** q) { return std::strtod(p, q); }); }
static float SYSV_ABI hle_wcstof(const wchar32* s, wchar32** e) { return wparse<float>(s, e, [](const char* p, char** q) { return std::strtof(p, q); }); }
static long double SYSV_ABI hle_wcstold(const wchar32* s, wchar32** e) { return wparse<long double>(s, e, [](const char* p, char** q) { return std::strtold(p, q); }); }

// Multi-octets : locale "C" -> 1 octet = 1 caractere (MB_CUR_MAX = 1)
static int SYSV_ABI hle_mbtowc(wchar32* pwc, const char* s, size_t n) {
    if (!s) return 0;
    if (!n) return -1;
    if (pwc) *pwc = static_cast<unsigned char>(*s);
    return *s ? 1 : 0;
}
static size_t SYSV_ABI hle_mbrtowc(wchar32* pwc, const char* s, size_t n, void* ps) {
    (void)ps;
    if (!s) return 0;
    if (!n) return static_cast<size_t>(-2);
    if (pwc) *pwc = static_cast<unsigned char>(*s);
    return *s ? 1 : 0;
}
static size_t SYSV_ABI hle_mbrlen(const char* s, size_t n, void* ps) { return hle_mbrtowc(nullptr, s, n, ps); }
static size_t SYSV_ABI hle_wcrtomb(char* s, wchar32 wc, void* ps) {
    (void)ps;
    if (!s) return 1;
    if (wc > 0xFF) { t_errno = 86; return static_cast<size_t>(-1); } // EILSEQ
    *s = static_cast<char>(wc);
    return 1;
}
static size_t SYSV_ABI hle_mbsrtowcs(wchar32* dst, const char** src, size_t n, void* ps) {
    (void)ps;
    if (!src || !*src) return 0;
    const char* s = *src;
    size_t i = 0;
    for (; !dst || i < n; ++i) {
        if (dst) dst[i] = static_cast<unsigned char>(s[i]);
        if (!s[i]) { if (dst) *src = nullptr; return i; }
    }
    *src = s + i;
    return i;
}
static size_t SYSV_ABI hle_wcsrtombs(char* dst, const wchar32** src, size_t n, void* ps) {
    (void)ps;
    if (!src || !*src) return 0;
    const wchar32* s = *src;
    size_t i = 0;
    for (; !dst || i < n; ++i) {
        if (s[i] > 0xFF) { t_errno = 86; return static_cast<size_t>(-1); }
        if (dst) dst[i] = static_cast<char>(s[i]);
        if (!s[i]) { if (dst) *src = nullptr; return i; }
    }
    *src = s + i;
    return i;
}
// wctype : classes standard (index >= 1, 0 = inconnue)
static uint64_t SYSV_ABI hle_wctype(const char* name) {
    static const char* k[] = {"alnum", "alpha", "blank", "cntrl", "digit", "graph", "lower", "print", "punct", "space", "upper", "xdigit"};
    for (int i = 0; i < 12; ++i) if (name && std::strcmp(name, k[i]) == 0) return static_cast<uint64_t>(i + 1);
    return 0;
}
__attribute__((noinline)) static int SYSV_ABI
hle_swprintf(wchar32* out, size_t n, const wchar32* fmt, uint64_t a3, uint64_t a4, uint64_t a5,
             double f0, double f1, double f2, double f3, double f4, double f5, double f6, double f7) {
    SysvRegSave rs{};
    rs.gp[0] = reinterpret_cast<uint64_t>(out); rs.gp[1] = n; rs.gp[2] = reinterpret_cast<uint64_t>(fmt);
    rs.gp[3] = a3; rs.gp[4] = a4; rs.gp[5] = a5;
    const double fv[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    for (int i = 0; i < 8; ++i) rs.fp[i * 2] = fv[i];
    SysvVaList ap{3 * 8, 48, static_cast<uint8_t*>(__builtin_frame_address(0)) + 16, reinterpret_cast<uint8_t*>(&rs)};
    const std::string nf = narrow(fmt);
    const std::string s = sysv_format_str(nf.c_str(), &ap);
    if (!out || !n) return -1;
    if (s.size() >= n) { out[0] = 0; return -1; } // swprintf : -1 si tronque
    for (size_t i = 0; i < s.size(); ++i) out[i] = static_cast<unsigned char>(s[i]);
    out[s.size()] = 0;
    return static_cast<int>(s.size());
}

// =========================================================================
// Locale, temps
// =========================================================================
static const char* SYSV_ABI hle_setlocale(int cat, const char* loc) {
    (void)cat;
    static const char c_loc[] = "C";
    if (!loc || !*loc || std::strcmp(loc, "C") == 0 || std::strcmp(loc, "POSIX") == 0) return c_loc;
    return nullptr; // seule la locale C est disponible
}

struct ps4_tm { int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst; int pad; int64_t tm_gmtoff; const char* tm_zone; };
static void tm_to_ps4(const std::tm& h, ps4_tm& p, int64_t gmtoff, const char* zone) {
    p.tm_sec = h.tm_sec; p.tm_min = h.tm_min; p.tm_hour = h.tm_hour; p.tm_mday = h.tm_mday; p.tm_mon = h.tm_mon;
    p.tm_year = h.tm_year; p.tm_wday = h.tm_wday; p.tm_yday = h.tm_yday; p.tm_isdst = h.tm_isdst;
    p.pad = 0; p.tm_gmtoff = gmtoff; p.tm_zone = zone;
}
static std::tm ps4_to_tm(const ps4_tm& p) {
    std::tm h{};
    h.tm_sec = p.tm_sec; h.tm_min = p.tm_min; h.tm_hour = p.tm_hour; h.tm_mday = p.tm_mday; h.tm_mon = p.tm_mon;
    h.tm_year = p.tm_year; h.tm_wday = p.tm_wday; h.tm_yday = p.tm_yday; h.tm_isdst = p.tm_isdst;
    return h;
}
static int64_t SYSV_ABI hle_time(int64_t* t) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (t) *t = now;
    return now;
}
static ps4_tm* SYSV_ABI hle_localtime(const int64_t* t) {
    static thread_local ps4_tm r{};
    if (!t) return nullptr;
    std::tm h{};
    const std::time_t tt = static_cast<std::time_t>(*t);
#ifdef _WIN32
    if (localtime_s(&h, &tt) != 0) return nullptr;
    long tz = 0;
#if defined(__MINGW32__) && !defined(_UCRT)
    tz = _timezone;
#else
    _get_timezone(&tz);
#endif
    const int64_t off = -static_cast<int64_t>(tz) + (h.tm_isdst > 0 ? 3600 : 0);
#else
    if (!localtime_r(&tt, &h)) return nullptr;
    const int64_t off = h.tm_gmtoff;
#endif
    tm_to_ps4(h, r, off, "LCL");
    return &r;
}
static int64_t SYSV_ABI hle_mktime(ps4_tm* p) {
    if (!p) return -1;
    std::tm h = ps4_to_tm(*p);
    const std::time_t t = std::mktime(&h);
    if (t == static_cast<std::time_t>(-1)) return -1;
    int64_t off = p->tm_gmtoff;
    tm_to_ps4(h, *p, off, p->tm_zone ? p->tm_zone : "LCL");
    return static_cast<int64_t>(t);
}
// strftime : implementation propre (les specificateurs non reconnus par le CRT Windows
// declenchent sinon le gestionnaire de parametre invalide)
static size_t SYSV_ABI hle_strftime(char* out, size_t max, const char* fmt, const ps4_tm* p) {
    if (!out || !max || !fmt || !p) return 0;
    static const char* wd[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* wdl[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static const char* mo[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static const char* mol[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
    std::string r;
    char b[64];
    const int wdi = ((p->tm_wday % 7) + 7) % 7, moi = ((p->tm_mon % 12) + 12) % 12;
    for (const char* f = fmt; *f; ++f) {
        if (*f != '%') { r.push_back(*f); continue; }
        ++f;
        while (*f == 'E' || *f == 'O') ++f;
        switch (*f) {
            case 'a': r += wd[wdi]; break;
            case 'A': r += wdl[wdi]; break;
            case 'b': case 'h': r += mo[moi]; break;
            case 'B': r += mol[moi]; break;
            case 'c': std::snprintf(b, sizeof(b), "%s %s %2d %02d:%02d:%02d %d", wd[wdi], mo[moi], p->tm_mday, p->tm_hour, p->tm_min, p->tm_sec, p->tm_year + 1900); r += b; break;
            case 'C': std::snprintf(b, sizeof(b), "%02d", (p->tm_year + 1900) / 100); r += b; break;
            case 'd': std::snprintf(b, sizeof(b), "%02d", p->tm_mday); r += b; break;
            case 'D': std::snprintf(b, sizeof(b), "%02d/%02d/%02d", p->tm_mon + 1, p->tm_mday, (p->tm_year + 1900) % 100); r += b; break;
            case 'e': std::snprintf(b, sizeof(b), "%2d", p->tm_mday); r += b; break;
            case 'F': std::snprintf(b, sizeof(b), "%d-%02d-%02d", p->tm_year + 1900, p->tm_mon + 1, p->tm_mday); r += b; break;
            case 'H': std::snprintf(b, sizeof(b), "%02d", p->tm_hour); r += b; break;
            case 'I': std::snprintf(b, sizeof(b), "%02d", (p->tm_hour % 12) ? (p->tm_hour % 12) : 12); r += b; break;
            case 'j': std::snprintf(b, sizeof(b), "%03d", p->tm_yday + 1); r += b; break;
            case 'k': std::snprintf(b, sizeof(b), "%2d", p->tm_hour); r += b; break;
            case 'l': std::snprintf(b, sizeof(b), "%2d", (p->tm_hour % 12) ? (p->tm_hour % 12) : 12); r += b; break;
            case 'm': std::snprintf(b, sizeof(b), "%02d", p->tm_mon + 1); r += b; break;
            case 'M': std::snprintf(b, sizeof(b), "%02d", p->tm_min); r += b; break;
            case 'n': r += '\n'; break;
            case 'p': r += (p->tm_hour < 12) ? "AM" : "PM"; break;
            case 'R': std::snprintf(b, sizeof(b), "%02d:%02d", p->tm_hour, p->tm_min); r += b; break;
            case 'r': std::snprintf(b, sizeof(b), "%02d:%02d:%02d %s", (p->tm_hour % 12) ? (p->tm_hour % 12) : 12, p->tm_min, p->tm_sec, p->tm_hour < 12 ? "AM" : "PM"); r += b; break;
            case 'S': std::snprintf(b, sizeof(b), "%02d", p->tm_sec); r += b; break;
            case 's': { std::tm h = ps4_to_tm(*p); std::snprintf(b, sizeof(b), "%lld", static_cast<long long>(std::mktime(&h))); r += b; break; }
            case 't': r += '\t'; break;
            case 'T': case 'X': std::snprintf(b, sizeof(b), "%02d:%02d:%02d", p->tm_hour, p->tm_min, p->tm_sec); r += b; break;
            case 'u': std::snprintf(b, sizeof(b), "%d", wdi ? wdi : 7); r += b; break;
            case 'w': std::snprintf(b, sizeof(b), "%d", wdi); r += b; break;
            case 'x': std::snprintf(b, sizeof(b), "%02d/%02d/%02d", p->tm_mon + 1, p->tm_mday, (p->tm_year + 1900) % 100); r += b; break;
            case 'y': std::snprintf(b, sizeof(b), "%02d", (p->tm_year + 1900) % 100); r += b; break;
            case 'Y': std::snprintf(b, sizeof(b), "%d", p->tm_year + 1900); r += b; break;
            case 'U': std::snprintf(b, sizeof(b), "%02d", (p->tm_yday + 7 - wdi) / 7); r += b; break;
            case 'W': std::snprintf(b, sizeof(b), "%02d", (p->tm_yday + 7 - ((wdi + 6) % 7)) / 7); r += b; break;
            case 'z': { const int64_t o = p->tm_gmtoff; std::snprintf(b, sizeof(b), "%c%02d%02d", o < 0 ? '-' : '+', static_cast<int>(std::llabs(o) / 3600), static_cast<int>((std::llabs(o) % 3600) / 60)); r += b; break; }
            case 'Z': r += p->tm_zone ? p->tm_zone : ""; break;
            case '%': r += '%'; break;
            case '\0': --f; break;
            default: r.push_back('%'); r.push_back(*f); break;
        }
    }
    if (r.size() >= max) return 0;
    std::memcpy(out, r.c_str(), r.size() + 1);
    return r.size();
}

// =========================================================================
// Environnement, processus, atexit
// =========================================================================
static std::mutex g_env_mtx;
static std::map<std::string, std::string> g_env;
static const char* SYSV_ABI hle_getenv(const char* name) {
    if (!name) return nullptr;
    std::lock_guard<std::mutex> lk(g_env_mtx);
    auto it = g_env.find(name);
    return (it != g_env.end()) ? it->second.c_str() : nullptr;
}
static int SYSV_ABI hle_setenv(const char* name, const char* value, int overwrite) {
    if (!name || !*name || std::strchr(name, '=')) { t_errno = P_EINVAL; return -1; }
    std::lock_guard<std::mutex> lk(g_env_mtx);
    if (!overwrite && g_env.count(name)) return 0;
    g_env[name] = value ? value : "";
    return 0;
}
static void SYSV_ABI hle__init_env() {}

using GuestAtexit = void (SYSV_ABI*)(void*);
struct AtexitEntry { GuestAtexit fn; void* arg; void* dso; };
static std::mutex g_atexit_mtx;
static std::vector<AtexitEntry> g_atexit;
static int SYSV_ABI hle___cxa_atexit(GuestAtexit fn, void* arg, void* dso) {
    std::lock_guard<std::mutex> lk(g_atexit_mtx);
    g_atexit.push_back({fn, arg, dso});
    return 0;
}
static int SYSV_ABI hle_atexit(void (SYSV_ABI* fn)()) {
    return hle___cxa_atexit(reinterpret_cast<GuestAtexit>(fn), nullptr, nullptr);
}
// __cxa_finalize(dso) : execute (ordre inverse) les destructeurs enregistres pour ce module
static void SYSV_ABI hle___pthread_cxa_finalize(void* dso) {
    std::vector<AtexitEntry> run;
    {
        std::lock_guard<std::mutex> lk(g_atexit_mtx);
        for (auto it = g_atexit.begin(); it != g_atexit.end();) {
            if (!dso || it->dso == dso) { run.push_back(*it); it = g_atexit.erase(it); } else ++it;
        }
    }
    for (auto it = run.rbegin(); it != run.rend(); ++it) if (it->fn) it->fn(it->arg);
    restore_current_tcb_fs();
}
static void SYSV_ABI hle__Exit(int code) { std::fflush(nullptr); std::_Exit(code); }
static std::atomic<int64_t> g_rtld_atexit_count{0};
static void SYSV_ABI hle_rtld_atexit_inc() { g_rtld_atexit_count.fetch_add(1); }
static void SYSV_ABI hle_rtld_atexit_dec() { g_rtld_atexit_count.fetch_sub(1); }
static int SYSV_ABI hle_issetugid() { return 0; }
static uint32_t SYSV_ABI hle_geteuid() { return 0; }
static int SYSV_ABI hle_getsid(int pid) { (void)pid; return 1; }
static int SYSV_ABI hle_gethostname(char* name, size_t len) {
    if (!name || !len) { t_errno = P_EINVAL; return -1; }
    hle_strlcpy(name, "ps4", len);
    return 0;
}
static int SYSV_ABI hle_mlock(const void* a, size_t n) { (void)a; (void)n; return 0; }
static int SYSV_ABI hle_pthread_set_name_np(uintptr_t thr, const char* name) { (void)thr; (void)name; return 0; }
// sigset_t FreeBSD : 4 mots de 32 bits, bit (sig-1)
static int SYSV_ABI hle_sigemptyset(uint32_t* set) { if (!set) return -1; std::memset(set, 0, 16); return 0; }
static int SYSV_ABI hle_sigaddset(uint32_t* set, int sig) {
    if (!set || sig <= 0 || sig > 128) { t_errno = P_EINVAL; return -1; }
    set[(sig - 1) / 32] |= 1u << ((sig - 1) % 32);
    return 0;
}
// Pas de signaux POSIX asynchrones : le masque est memorise par thread
static int SYSV_ABI hle_pthread_sigmask(int how, const uint32_t* set, uint32_t* old) {
    static thread_local uint32_t mask[4] = {0, 0, 0, 0};
    if (old) std::memcpy(old, mask, 16);
    if (set) {
        for (int i = 0; i < 4; ++i) {
            if (how == 1) mask[i] |= set[i];          // SIG_BLOCK
            else if (how == 2) mask[i] &= ~set[i];    // SIG_UNBLOCK
            else if (how == 3) mask[i] = set[i];      // SIG_SETMASK
        }
    }
    return 0;
}

// =========================================================================
// sysctl : valeurs de la PS4 (8 coeurs Jaguar dont 7 disponibles, pages 16 Ko)
// =========================================================================
static int sysctl_put(void* oldp, size_t* oldlenp, const void* v, size_t n) {
    if (oldlenp) {
        if (oldp) {
            if (*oldlenp < n) { *oldlenp = n; t_errno = 12; return -1; } // ENOMEM
            std::memcpy(oldp, v, n);
        }
        *oldlenp = n;
    }
    return 0;
}
static int sysctl_value(const std::string& name, void* oldp, size_t* oldlenp) {
    const int ncpu = 7, page = 16384, ptc = 0;
    const int64_t physmem = 5LL * 1024 * 1024 * 1024;
    if (name == "hw.ncpu") return sysctl_put(oldp, oldlenp, &ncpu, 4);
    if (name == "hw.pagesize") return sysctl_put(oldp, oldlenp, &page, 4);
    if (name == "hw.physmem" || name == "hw.realmem") return sysctl_put(oldp, oldlenp, &physmem, 8);
    if (name == "kern.ostype") return sysctl_put(oldp, oldlenp, "FreeBSD", 8);
    if (name == "kern.osrelease") return sysctl_put(oldp, oldlenp, "9.0-RELEASE", 12);
    if (name == "kern.hostname") return sysctl_put(oldp, oldlenp, "ps4", 4);
    if (name == "hw.machine" || name == "hw.machine_arch") return sysctl_put(oldp, oldlenp, "amd64", 6);
    if (name == "kern.proc.ptc") return sysctl_put(oldp, oldlenp, &ptc, 4);
    t_errno = P_ENOENT;
    return -1;
}
static int SYSV_ABI hle_sysctlbyname(const char* name, void* oldp, size_t* oldlenp, const void* newp, size_t newlen) {
    (void)newp; (void)newlen;
    if (!name) { t_errno = P_EINVAL; return -1; }
    return sysctl_value(name, oldp, oldlenp);
}
// MIB : CTL_KERN=1 (KERN_OSTYPE=1, KERN_OSRELEASE=2, KERN_HOSTNAME=10), CTL_HW=6 (HW_MACHINE=1, HW_NCPU=3, HW_PHYSMEM=5, HW_PAGESIZE=7)
static int SYSV_ABI hle_sysctl(const int* mib, uint32_t namelen, void* oldp, size_t* oldlenp, const void* newp, size_t newlen) {
    (void)newp; (void)newlen;
    if (!mib || namelen < 2) { t_errno = P_EINVAL; return -1; }
    std::string n;
    if (mib[0] == 1) n = (mib[1] == 1) ? "kern.ostype" : (mib[1] == 2) ? "kern.osrelease" : (mib[1] == 10) ? "kern.hostname" : "";
    else if (mib[0] == 6) n = (mib[1] == 1) ? "hw.machine" : (mib[1] == 3) ? "hw.ncpu" : (mib[1] == 5) ? "hw.physmem" : (mib[1] == 7) ? "hw.pagesize" : "";
    if (n.empty()) { t_errno = P_ENOENT; return -1; }
    return sysctl_value(n, oldp, oldlenp);
}

// =========================================================================
// inet_* (AF_INET = 2, AF_INET6 = 28 sous FreeBSD)
// =========================================================================
static int SYSV_ABI hle_inet_pton(int af, const char* src, void* dst) {
    if (!src || !dst) return -1;
    if (af == 2) {
        unsigned a, b, c, d; char tail;
        if (std::sscanf(src, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return 0;
        const uint8_t v[4] = {static_cast<uint8_t>(a), static_cast<uint8_t>(b), static_cast<uint8_t>(c), static_cast<uint8_t>(d)};
        std::memcpy(dst, v, 4);
        return 1;
    }
    if (af == 28) {
        uint16_t w[8] = {};
        std::string s(src);
        const size_t dc = s.find("::");
        auto parse = [](const std::string& part, std::vector<uint16_t>& out) -> bool {
            size_t pos = 0;
            while (pos < part.size()) {
                const size_t c = part.find(':', pos);
                const std::string g = part.substr(pos, c == std::string::npos ? std::string::npos : c - pos);
                if (g.empty() || g.size() > 4) return false;
                out.push_back(static_cast<uint16_t>(std::strtoul(g.c_str(), nullptr, 16)));
                if (c == std::string::npos) break;
                pos = c + 1;
            }
            return true;
        };
        std::vector<uint16_t> head, tail;
        if (dc == std::string::npos) { if (!parse(s, head) || head.size() != 8) return 0; }
        else { if (!parse(s.substr(0, dc), head) || !parse(s.substr(dc + 2), tail) || head.size() + tail.size() > 7) return 0; }
        for (size_t i = 0; i < head.size(); ++i) w[i] = head[i];
        for (size_t i = 0; i < tail.size(); ++i) w[8 - tail.size() + i] = tail[i];
        uint8_t* o = static_cast<uint8_t*>(dst);
        for (int i = 0; i < 8; ++i) { o[i * 2] = static_cast<uint8_t>(w[i] >> 8); o[i * 2 + 1] = static_cast<uint8_t>(w[i]); }
        return 1;
    }
    t_errno = P_EAFNOSUPPORT;
    return -1;
}
static const char* SYSV_ABI hle_inet_ntop(int af, const void* src, char* dst, uint32_t size) {
    if (!src || !dst) return nullptr;
    char b[64];
    const uint8_t* s = static_cast<const uint8_t*>(src);
    if (af == 2) std::snprintf(b, sizeof(b), "%u.%u.%u.%u", s[0], s[1], s[2], s[3]);
    else if (af == 28) {
        std::string r;
        for (int i = 0; i < 8; ++i) { char g[8]; std::snprintf(g, sizeof(g), "%x", (s[i * 2] << 8) | s[i * 2 + 1]); if (i) r += ':'; r += g; }
        std::snprintf(b, sizeof(b), "%s", r.c_str());
    } else { t_errno = P_EAFNOSUPPORT; return nullptr; }
    if (std::strlen(b) + 1 > size) { t_errno = 28; return nullptr; } // ENOSPC
    std::strcpy(dst, b);
    return dst;
}
static int SYSV_ABI hle_inet_aton(const char* cp, uint32_t* addr) {
    uint8_t v[4];
    if (hle_inet_pton(2, cp, v) != 1) return 0;
    if (addr) std::memcpy(addr, v, 4);
    return 1;
}
// getifaddrs : pas d'interface reseau exposee (console hors ligne) -> liste vide
static int SYSV_ABI hle_getifaddrs(void** ifap) { if (ifap) *ifap = nullptr; return 0; }
static void SYSV_ABI hle_freeifaddrs(void* ifa) { (void)ifa; }

// =========================================================================
// setjmp / longjmp et contextes (assembleur, ABI System V)
// jmp_buf : [0]=rip [1]=rbx [2]=rsp [3]=rbp [4..7]=r12..r15 [8]=fpucw/mxcsr
// ucontext PS4 : rdi@0x48 rsi@0x50 rdx@0x58 rcx@0x60 r8@0x68 r9@0x70 rax@0x78 rbx@0x80
//   rbp@0x88 r10@0x90 r11@0x98 r12@0xa0 r13@0xa8 r14@0xb0 r15@0xb8 rip@0xe0 rflags@0xf0
//   rsp@0xf8 ; uc_link@0x360, uc_stack.ss_sp@0x368, ss_size@0x370 (FreeBSD + 0x30)
// =========================================================================
extern "C" __attribute__((naked, sysv_abi)) int orbis_setjmp(void*) {
    __asm__ volatile(
        "movq (%rsp), %rdx\n"
        "movq %rdx, 0(%rdi)\n"
        "movq %rbx, 8(%rdi)\n"
        "leaq 8(%rsp), %rdx\n"
        "movq %rdx, 16(%rdi)\n"
        "movq %rbp, 24(%rdi)\n"
        "movq %r12, 32(%rdi)\n"
        "movq %r13, 40(%rdi)\n"
        "movq %r14, 48(%rdi)\n"
        "movq %r15, 56(%rdi)\n"
        "fnstcw 64(%rdi)\n"
        "stmxcsr 68(%rdi)\n"
        "xorl %eax, %eax\n"
        "ret\n");
}
extern "C" __attribute__((naked, sysv_abi)) void orbis_longjmp(void*, int) {
    __asm__ volatile(
        "movl %esi, %eax\n"
        "testl %eax, %eax\n"
        "jnz 1f\n"
        "incl %eax\n"
        "1:\n"
        "movq 8(%rdi), %rbx\n"
        "movq 16(%rdi), %rsp\n"
        "movq 24(%rdi), %rbp\n"
        "movq 32(%rdi), %r12\n"
        "movq 40(%rdi), %r13\n"
        "movq 48(%rdi), %r14\n"
        "movq 56(%rdi), %r15\n"
        "fldcw 64(%rdi)\n"
        "ldmxcsr 68(%rdi)\n"
        "jmpq *0(%rdi)\n");
}
extern "C" __attribute__((naked, sysv_abi)) int orbis_getcontext(void*) {
    __asm__ volatile(
        "movq %rdi, 0x48(%rdi)\n"
        "movq %rsi, 0x50(%rdi)\n"
        "movq %rdx, 0x58(%rdi)\n"
        "movq %rcx, 0x60(%rdi)\n"
        "movq %r8, 0x68(%rdi)\n"
        "movq %r9, 0x70(%rdi)\n"
        "movq $0, 0x78(%rdi)\n"
        "movq %rbx, 0x80(%rdi)\n"
        "movq %rbp, 0x88(%rdi)\n"
        "movq %r10, 0x90(%rdi)\n"
        "movq %r11, 0x98(%rdi)\n"
        "movq %r12, 0xa0(%rdi)\n"
        "movq %r13, 0xa8(%rdi)\n"
        "movq %r14, 0xb0(%rdi)\n"
        "movq %r15, 0xb8(%rdi)\n"
        "movq (%rsp), %rax\n"
        "movq %rax, 0xe0(%rdi)\n"
        "pushfq\n"
        "popq %rax\n"
        "movq %rax, 0xf0(%rdi)\n"
        "leaq 8(%rsp), %rax\n"
        "movq %rax, 0xf8(%rdi)\n"
        "xorl %eax, %eax\n"
        "ret\n");
}
extern "C" __attribute__((naked, sysv_abi)) int orbis_setcontext(const void*) {
    __asm__ volatile(
        "movq 0xf8(%rdi), %rsp\n"
        "pushq 0xe0(%rdi)\n"
        "pushq 0xf0(%rdi)\n"
        "popfq\n"
        "movq 0x50(%rdi), %rsi\n"
        "movq 0x58(%rdi), %rdx\n"
        "movq 0x60(%rdi), %rcx\n"
        "movq 0x68(%rdi), %r8\n"
        "movq 0x70(%rdi), %r9\n"
        "movq 0x78(%rdi), %rax\n"
        "movq 0x80(%rdi), %rbx\n"
        "movq 0x88(%rdi), %rbp\n"
        "movq 0x90(%rdi), %r10\n"
        "movq 0x98(%rdi), %r11\n"
        "movq 0xa0(%rdi), %r12\n"
        "movq 0xa8(%rdi), %r13\n"
        "movq 0xb0(%rdi), %r14\n"
        "movq 0xb8(%rdi), %r15\n"
        "movq 0x48(%rdi), %rdi\n"
        "ret\n");
}
// Fin d'une fonction lancee par makecontext : reprise de uc_link (rbx), sinon fin du thread
extern "C" __attribute__((sysv_abi)) void orbis_mkctx_return(uint64_t link) {
    if (link) orbis_setcontext(reinterpret_cast<const void*>(link));
#ifdef _WIN32
    ExitThread(0);
#else
    pthread_exit(nullptr);
#endif
}
extern "C" __attribute__((naked, sysv_abi)) void orbis_mkctx_trampoline() {
    __asm__ volatile(
        "movq %rbx, %rdi\n"
        "andq $-16, %rsp\n"
        "call orbis_mkctx_return\n"
        "ud2\n");
}
__attribute__((noinline)) static void SYSV_ABI
hle_makecontext(uint8_t* ucp, void (SYSV_ABI* fn)(), int argc, uint64_t a0, uint64_t a1, uint64_t a2) {
    if (!ucp || !fn) return;
    uint64_t args[6] = {a0, a1, a2, 0, 0, 0};
    const uint64_t* stk = reinterpret_cast<const uint64_t*>(static_cast<uint8_t*>(__builtin_frame_address(0)) + 16);
    for (int i = 3; i < 6 && i < argc; ++i) args[i] = stk[i - 3];
    uint64_t sp = 0, ssz = 0, link = 0;
    std::memcpy(&link, ucp + 0x360, 8);
    std::memcpy(&sp, ucp + 0x368, 8);
    std::memcpy(&ssz, ucp + 0x370, 8);
    uint64_t top = (sp + ssz) & ~15ULL;
    top -= 8;
    const uint64_t tramp = reinterpret_cast<uint64_t>(&orbis_mkctx_trampoline);
    std::memcpy(reinterpret_cast<void*>(top), &tramp, 8);
    static const int off[6] = {0x48, 0x50, 0x58, 0x60, 0x68, 0x70};
    for (int i = 0; i < 6; ++i) std::memcpy(ucp + off[i], &args[i], 8);
    const uint64_t rip = reinterpret_cast<uint64_t>(fn);
    std::memcpy(ucp + 0xe0, &rip, 8);
    std::memcpy(ucp + 0xf8, &top, 8);
    std::memcpy(ucp + 0x80, &link, 8); // rbx -> uc_link pour le trampoline
}

// =========================================================================
// Enregistrement
// =========================================================================
void register_kernel_libc_ext(SyscallManager& mgr) {
    // donnees
    REG_HLE("__stdinp", g_stdin_ptr);
    REG_HLE("__stdoutp", g_stdout_ptr);
    REG_HLE("__stderrp", g_stderr_ptr);
    REG_HLE("__isthreaded", g_isthreaded);
    REG_HLE("__mb_cur_max", g_mb_cur_max);
    // stdio
    REG_HLE("fopen", hle_fopen); REG_HLE("freopen", hle_freopen); REG_HLE("fdopen", hle_fdopen);
    REG_HLE("fclose", hle_fclose); REG_HLE("fread", hle_fread); REG_HLE("fwrite", hle_fwrite);
    REG_HLE("fputc", hle_fputc); REG_HLE("putc", hle_fputc); REG_HLE("fputs", hle_fputs);
    REG_HLE("fgetc", hle_fgetc); REG_HLE("getc", hle_fgetc); REG_HLE("fgets", hle_fgets);
    REG_HLE("ungetc", hle_ungetc); REG_HLE("fflush", hle_fflush); REG_HLE("feof", hle_feof);
    REG_HLE("ferror", hle_ferror); REG_HLE("fileno", hle_fileno); REG_HLE("fseek", hle_fseek);
    REG_HLE("fseeko", hle_fseeko); REG_HLE("ftell", hle_ftello); REG_HLE("ftello", hle_ftello); REG_HLE("setvbuf", hle_setvbuf); REG_HLE("remove", hle_remove);
    REG_HLE("creat", hle_creat); REG_HLE("utime", hle_utime); REG_HLE("realpath", hle_realpath);
    REG_HLE("basename", hle_basename); REG_HLE("pipe", hle_pipe);
    REG_HLE("opendir", hle_opendir); REG_HLE("readdir", hle_readdir); REG_HLE("closedir", hle_closedir);
    REG_HLE("vfprintf", hle_vfprintf); REG_HLE("fprintf", hle_fprintf); REG_HLE("vasprintf", hle_vasprintf);
    REG_HLE("sscanf", hle_sscanf); REG_HLE("vsscanf", hle_vsscanf);
    // ctype
    REG_HLE("isalnum", hle_isalnum); REG_HLE("isalpha", hle_isalpha); REG_HLE("isblank", hle_isblank);
    REG_HLE("iscntrl", hle_iscntrl); REG_HLE("isgraph", hle_isgraph); REG_HLE("islower", hle_islower);
    REG_HLE("isprint", hle_isprint); REG_HLE("ispunct", hle_ispunct); REG_HLE("isspace", hle_isspace);
    REG_HLE("isupper", hle_isupper); REG_HLE("isxdigit", hle_isxdigit);
    // chaines
    REG_HLE("memrchr", hle_memrchr); REG_HLE("strcspn", hle_strcspn); REG_HLE("strspn", hle_strspn);
    REG_HLE("strpbrk", hle_strpbrk); REG_HLE("strlcpy", hle_strlcpy); REG_HLE("strlcat", hle_strlcat);
    REG_HLE("strncasecmp", hle_strncasecmp); REG_HLE("strcoll", hle_strcoll); REG_HLE("strxfrm", hle_strxfrm);
    REG_HLE("strerror", hle_strerror); REG_HLE("strerror_r", hle_strerror_r);
    // conversions
    REG_HLE("atof", hle_atof); REG_HLE("strtof", hle_strtof); REG_HLE("strtold", hle_strtold);
    REG_HLE("strtoll", hle_strtoll); REG_HLE("strtoull", hle_strtoull);
    REG_HLE("__isfinite", hle___isfinite); REG_HLE("__isfinitef", hle___isfinitef);
    REG_HLE("__isnan", hle___isnan); REG_HLE("__isnanf", hle___isnanf); REG_HLE("sincosf", hle_sincosf);
    REG_HLE("rand", hle_rand); REG_HLE("srand", hle_srand);
    REG_HLE("qsort", hle_qsort); REG_HLE("bsearch", hle_bsearch);
    // caracteres larges
    REG_HLE("wcslen", hle_wcslen); REG_HLE("wcscmp", hle_wcscmp); REG_HLE("wcsncmp", hle_wcsncmp);
    REG_HLE("wcscoll", hle_wcscoll); REG_HLE("wcsxfrm", hle_wcsxfrm); REG_HLE("wcsstr", hle_wcsstr);
    REG_HLE("wmemchr", hle_wmemchr); REG_HLE("wmemcmp", hle_wmemcmp);
    REG_HLE("wcstol", hle_wcstol); REG_HLE("wcstoll", hle_wcstol); REG_HLE("wcstoul", hle_wcstoul);
    REG_HLE("wcstoull", hle_wcstoul); REG_HLE("wcstod", hle_wcstod); REG_HLE("wcstof", hle_wcstof);
    REG_HLE("wcstold", hle_wcstold);
    REG_HLE("mbtowc", hle_mbtowc); REG_HLE("mbrtowc", hle_mbrtowc); REG_HLE("mbrlen", hle_mbrlen);
    REG_HLE("wcrtomb", hle_wcrtomb); REG_HLE("mbsrtowcs", hle_mbsrtowcs); REG_HLE("wcsrtombs", hle_wcsrtombs);
    REG_HLE("wctype", hle_wctype); REG_HLE("swprintf", hle_swprintf);
    // locale / temps
    REG_HLE("setlocale", hle_setlocale); REG_HLE("time", hle_time); REG_HLE("localtime", hle_localtime);
    REG_HLE("mktime", hle_mktime); REG_HLE("strftime", hle_strftime);
    // environnement / processus
    REG_HLE("getenv", hle_getenv); REG_HLE("setenv", hle_setenv); REG_HLE("_init_env", hle__init_env);
    REG_HLE("atexit", hle_atexit); REG_HLE("__cxa_atexit", hle___cxa_atexit);
    REG_HLE("__pthread_cxa_finalize", hle___pthread_cxa_finalize); REG_HLE("__cxa_finalize", hle___pthread_cxa_finalize);
    REG_HLE("_Exit", hle__Exit);
    REG_HLE("_sceKernelRtldThreadAtexitIncrement", hle_rtld_atexit_inc);
    REG_HLE("_sceKernelRtldThreadAtexitDecrement", hle_rtld_atexit_dec);
    REG_HLE("issetugid", hle_issetugid); REG_HLE("geteuid", hle_geteuid); REG_HLE("getsid", hle_getsid);
    REG_HLE("gethostname", hle_gethostname); REG_HLE("mlock", hle_mlock);
    REG_HLE("pthread_set_name_np", hle_pthread_set_name_np);
    REG_HLE("sigemptyset", hle_sigemptyset); REG_HLE("sigaddset", hle_sigaddset);
    REG_HLE("pthread_sigmask", hle_pthread_sigmask);
    REG_HLE("sysctl", hle_sysctl); REG_HLE("sysctlbyname", hle_sysctlbyname);
    // reseau (conversions d'adresses)
    REG_HLE("inet_pton", hle_inet_pton); REG_HLE("__inet_pton", hle_inet_pton);
    REG_HLE("inet_ntop", hle_inet_ntop); REG_HLE("__inet_ntop", hle_inet_ntop);
    REG_HLE("__inet_aton", hle_inet_aton); REG_HLE("inet_aton", hle_inet_aton);
    REG_HLE("getifaddrs", hle_getifaddrs); REG_HLE("freeifaddrs", hle_freeifaddrs);
    // sauts non locaux / contextes
    REG_HLE("setjmp", orbis_setjmp); REG_HLE("_setjmp", orbis_setjmp); REG_HLE("sigsetjmp", orbis_setjmp);
    REG_HLE("longjmp", orbis_longjmp); REG_HLE("_longjmp", orbis_longjmp); REG_HLE("siglongjmp", orbis_longjmp);
    REG_HLE("getcontext", orbis_getcontext); REG_HLE("setcontext", orbis_setcontext);
    REG_HLE("__Ux86_64_setcontext", orbis_setcontext); REG_HLE("sigreturn", orbis_setcontext);
    REG_HLE("makecontext", hle_makecontext);
}

} // namespace Kernel
