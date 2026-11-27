// =========================================================================
// libc de secours : fonctions memoire / chaines pour les jeux et patchs qui
// n'embarquent pas libc.prx (patch A0101 seul, homebrews OpenOrbis...).
// Les exports d'un libc.prx charge restent prioritaires lors de la resolution.
// Avant, ces imports tombaient sur un stub "return 0" : strlen() == 0,
// memcpy() ne copiait rien -> sauts a des adresses invalides et tas corrompu.
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static void* SYSV_ABI hle_memcpy(void* d, const void* s, size_t n) { return std::memcpy(d, s, n); }
static void* SYSV_ABI hle_memmove(void* d, const void* s, size_t n) { return std::memmove(d, s, n); }
static void* SYSV_ABI hle_memset(void* d, int c, size_t n) { return std::memset(d, c, n); }
static int SYSV_ABI hle_memcmp(const void* a, const void* b, size_t n) { return std::memcmp(a, b, n); }
static const void* SYSV_ABI hle_memchr(const void* s, int c, size_t n) { return std::memchr(s, c, n); }
static size_t SYSV_ABI hle_strlen(const char* s) { return s ? std::strlen(s) : 0; }
static size_t SYSV_ABI hle_strnlen(const char* s, size_t n) { size_t i = 0; while (s && i < n && s[i]) ++i; return i; }
static int SYSV_ABI hle_strcmp(const char* a, const char* b) { return std::strcmp(a, b); }
static int SYSV_ABI hle_strncmp(const char* a, const char* b, size_t n) { return std::strncmp(a, b, n); }
static char* SYSV_ABI hle_strcpy(char* d, const char* s) { return std::strcpy(d, s); }
static char* SYSV_ABI hle_strncpy(char* d, const char* s, size_t n) { return std::strncpy(d, s, n); }
static char* SYSV_ABI hle_strcat(char* d, const char* s) { return std::strcat(d, s); }
static char* SYSV_ABI hle_strncat(char* d, const char* s, size_t n) { return std::strncat(d, s, n); }
static const char* SYSV_ABI hle_strchr(const char* s, int c) { return std::strchr(s, c); }
static const char* SYSV_ABI hle_strrchr(const char* s, int c) { return std::strrchr(s, c); }
static const char* SYSV_ABI hle_strstr(const char* h, const char* n) { return std::strstr(h, n); }
static char* SYSV_ABI hle_strdup(const char* s) {
    if (!s) return nullptr;
    const size_t n = std::strlen(s) + 1;
    char* p = static_cast<char*>(std::malloc(n));
    if (p) std::memcpy(p, s, n);
    return p;
}
static int SYSV_ABI hle_toupper(int c) { return std::toupper(c); }
static int SYSV_ABI hle_tolower(int c) { return std::tolower(c); }
static int SYSV_ABI hle_atoi(const char* s) { return s ? std::atoi(s) : 0; }
static long SYSV_ABI hle_strtol(const char* s, char** e, int b) { return std::strtol(s, e, b); }
static unsigned long SYSV_ABI hle_strtoul(const char* s, char** e, int b) { return std::strtoul(s, e, b); }
static double SYSV_ABI hle_strtod(const char* s, char** e) { return std::strtod(s, e); }

static void* SYSV_ABI hle_calloc(size_t n, size_t sz) { return std::calloc(n, sz); }
static void* SYSV_ABI hle_realloc(void* p, size_t sz) { return std::realloc(p, sz); }
// Allocations alignees : _aligned_malloc doit etre libere par _aligned_free. Comme le jeu les libere
// avec free(), on sur-alloue et on garde le pointeur d'origine juste avant le bloc aligne... ce qui
// casserait free(). On prefere donc un malloc simple quand l'alignement <= 16 (garanti par malloc x64).
static int SYSV_ABI hle_posix_memalign(void** out, size_t align, size_t size) {
    if (!out) return 22;
    if (align <= 16) { *out = std::malloc(size ? size : 1); return *out ? 0 : 12; }
#ifdef _WIN32
    *out = _aligned_malloc(size ? size : 1, align); // limite : ne doit pas etre libere par free()
#else
    if (::posix_memalign(out, align, size)) *out = nullptr;
#endif
    return *out ? 0 : 12;
}

// -------------------------------------------------------------------------
// printf : le va_list du jeu suit l'ABI System V (struct {gp_offset, fp_offset,
// overflow_arg_area, reg_save_area}), incompatible avec celui de Windows. On lit
// donc les arguments a la main, puis chaque conversion est formatee par snprintf hote.
// -------------------------------------------------------------------------
struct SysvVaList {
    uint32_t gp_offset;
    uint32_t fp_offset;
    uint8_t* overflow_arg_area;
    uint8_t* reg_save_area;
};

static uint64_t sysv_next_gp(SysvVaList* ap) {
    uint64_t v;
    if (ap->gp_offset < 48) { std::memcpy(&v, ap->reg_save_area + ap->gp_offset, 8); ap->gp_offset += 8; }
    else { std::memcpy(&v, ap->overflow_arg_area, 8); ap->overflow_arg_area += 8; }
    return v;
}
static double sysv_next_fp(SysvVaList* ap) {
    double v;
    if (ap->fp_offset < 176) { std::memcpy(&v, ap->reg_save_area + ap->fp_offset, 8); ap->fp_offset += 16; }
    else { std::memcpy(&v, ap->overflow_arg_area, 8); ap->overflow_arg_area += 8; }
    return v;
}

static int sysv_format(char* out, size_t n, const char* fmt, SysvVaList* ap) {
    std::string res;
    if (!fmt) fmt = "";
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') { res.push_back(*p); continue; }
        if (p[1] == '%') { res.push_back('%'); ++p; continue; }
        std::string spec = "%";
        ++p;
        while (*p && std::strchr("-+ #0", *p)) spec.push_back(*p++);
        if (*p == '*') { spec += std::to_string(static_cast<int>(sysv_next_gp(ap))); ++p; }
        while (*p >= '0' && *p <= '9') spec.push_back(*p++);
        if (*p == '.') {
            spec.push_back(*p++);
            if (*p == '*') { spec += std::to_string(static_cast<int>(sysv_next_gp(ap))); ++p; }
            while (*p >= '0' && *p <= '9') spec.push_back(*p++);
        }
        int lng = 0; // 0=int, 1=long/longlong/size_t (64 bits)
        while (*p && std::strchr("hlLqjzt", *p)) { if (*p != 'h') lng = 1; ++p; }
        if (!*p) break;
        const char conv = *p;
        char buf[512];
        if (std::strchr("diouxXc", conv)) {
            uint64_t v = sysv_next_gp(ap);
            spec += "ll";
            spec.push_back(conv == 'c' ? 'c' : conv);
            if (conv == 'c') { spec.erase(spec.size() - 3, 2); std::snprintf(buf, sizeof(buf), spec.c_str(), static_cast<int>(v)); }
            else if (conv == 'd' || conv == 'i') {
                long long sv = lng ? static_cast<long long>(v) : static_cast<long long>(static_cast<int32_t>(v));
                std::snprintf(buf, sizeof(buf), spec.c_str(), sv);
            } else {
                unsigned long long uv = lng ? v : static_cast<uint32_t>(v);
                std::snprintf(buf, sizeof(buf), spec.c_str(), uv);
            }
            res += buf;
        } else if (std::strchr("fFeEgGaA", conv)) {
            spec.push_back(conv);
            std::snprintf(buf, sizeof(buf), spec.c_str(), sysv_next_fp(ap));
            res += buf;
        } else if (conv == 's') {
            const char* sv = reinterpret_cast<const char*>(sysv_next_gp(ap));
            spec.push_back('s');
            std::string tmp(4096, '\0');
            int w = std::snprintf(tmp.data(), tmp.size(), spec.c_str(), sv ? sv : "(null)");
            if (w > 0) res.append(tmp.data(), std::min<size_t>(static_cast<size_t>(w), tmp.size() - 1));
        } else if (conv == 'p') {
            std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(sysv_next_gp(ap)));
            res += buf;
        } else if (conv == 'n') {
            (void)sysv_next_gp(ap);
        } else {
            res.push_back('%'); res.push_back(conv);
        }
    }
    if (out && n > 0) {
        const size_t c = std::min(res.size(), n - 1);
        std::memcpy(out, res.data(), c);
        out[c] = '\0';
    }
    return static_cast<int>(res.size());
}

static int SYSV_ABI hle_vsnprintf(char* out, size_t n, const char* fmt, SysvVaList* ap) {
    return ap ? sysv_format(out, n, fmt, ap) : 0;
}
static int SYSV_ABI hle_vsprintf(char* out, const char* fmt, SysvVaList* ap) {
    return ap ? sysv_format(out, 1 << 20, fmt, ap) : 0;
}
// snprintf / sprintf variadiques, SANS les builtins varargs System V propres a GCC
// (__builtin_sysv_va_start n'existe pas sous Clang) : la fonction est declaree avec
// tous les registres d'arguments System V (6 entiers + xmm0-7), et la va_list est
// reconstruite a la main. Les arguments suivants sont sur la pile de l'appelant,
// juste apres l'adresse de retour (frame + 16).
struct SysvRegSave { uint64_t gp[6]; double fp[16]; }; // fp : 8 slots de 16 octets

__attribute__((noinline)) static int SYSV_ABI
hle_snprintf(char* out, size_t n, const char* fmt, uint64_t a3, uint64_t a4, uint64_t a5,
             double f0, double f1, double f2, double f3, double f4, double f5, double f6, double f7) {
    SysvRegSave rs{};
    rs.gp[0] = reinterpret_cast<uint64_t>(out); rs.gp[1] = n; rs.gp[2] = reinterpret_cast<uint64_t>(fmt);
    rs.gp[3] = a3; rs.gp[4] = a4; rs.gp[5] = a5;
    const double fv[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    for (int i = 0; i < 8; ++i) rs.fp[i * 2] = fv[i];
    SysvVaList ap{3 * 8, 48, static_cast<uint8_t*>(__builtin_frame_address(0)) + 16, reinterpret_cast<uint8_t*>(&rs)};
    return sysv_format(out, n, fmt, &ap);
}
__attribute__((noinline)) static int SYSV_ABI
hle_sprintf(char* out, const char* fmt, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
            double f0, double f1, double f2, double f3, double f4, double f5, double f6, double f7) {
    SysvRegSave rs{};
    rs.gp[0] = reinterpret_cast<uint64_t>(out); rs.gp[1] = reinterpret_cast<uint64_t>(fmt);
    rs.gp[2] = a2; rs.gp[3] = a3; rs.gp[4] = a4; rs.gp[5] = a5;
    const double fv[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    for (int i = 0; i < 8; ++i) rs.fp[i * 2] = fv[i];
    SysvVaList ap{2 * 8, 48, static_cast<uint8_t*>(__builtin_frame_address(0)) + 16, reinterpret_cast<uint8_t*>(&rs)};
    return sysv_format(out, 1 << 20, fmt, &ap);
}

void register_kernel_libc(SyscallManager& mgr) {
    REG_HLE("vsnprintf", hle_vsnprintf);
    REG_HLE("vsprintf", hle_vsprintf);
    REG_HLE("snprintf", hle_snprintf);
    REG_HLE("sprintf", hle_sprintf);
    REG_HLE("memcpy", hle_memcpy);
    REG_HLE("memmove", hle_memmove);
    REG_HLE("memset", hle_memset);
    REG_HLE("memcmp", hle_memcmp);
    REG_HLE("memchr", hle_memchr);
    REG_HLE("strlen", hle_strlen);
    REG_HLE("strnlen", hle_strnlen);
    REG_HLE("strcmp", hle_strcmp);
    REG_HLE("strncmp", hle_strncmp);
    REG_HLE("strcpy", hle_strcpy);
    REG_HLE("strncpy", hle_strncpy);
    REG_HLE("strcat", hle_strcat);
    REG_HLE("strncat", hle_strncat);
    REG_HLE("strchr", hle_strchr);
    REG_HLE("strrchr", hle_strrchr);
    REG_HLE("strstr", hle_strstr);
    REG_HLE("strdup", hle_strdup);
    REG_HLE("toupper", hle_toupper);
    REG_HLE("tolower", hle_tolower);
    REG_HLE("atoi", hle_atoi);
    REG_HLE("strtol", hle_strtol);
    REG_HLE("strtoul", hle_strtoul);
    REG_HLE("strtod", hle_strtod);
    REG_HLE("calloc", hle_calloc);
    REG_HLE("realloc", hle_realloc);
    REG_HLE("posix_memalign", hle_posix_memalign);
}

} // namespace Kernel
