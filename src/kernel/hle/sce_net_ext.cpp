// =========================================================================
// Reseau reel : sockets (API BSD et sceNet*) sur Winsock, epoll, resolveur DNS,
// rappels NetCtl, HTTP(S) via WinHTTP, analyse d'URI, magasin SSL vide.
//
// Conversions PS4 (FreeBSD) <-> Windows : sockaddr (sin_len + famille sur 8 bits,
// AF_INET6 = 28), options (SO_NBIO, delais en timeval), drapeaux, codes errno.
// Les descripteurs de sockets sont pris dans 768..1023 pour ne pas entrer en
// collision avec les descripteurs de fichiers (close() les reconnait).
// =========================================================================

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#endif
#include "kernel/hle/hle_internal.h"
#include <map>

namespace Kernel {

#ifdef _WIN32
// -------------------------------------------------------------------------
// Erreurs
// -------------------------------------------------------------------------
static int wsa_to_bsd(int e) {
    switch (e) {
        case WSAEWOULDBLOCK: return 35;  case WSAEINPROGRESS: return 36; case WSAEALREADY: return 37;
        case WSAENOTSOCK: return 38;     case WSAEDESTADDRREQ: return 39; case WSAEMSGSIZE: return 40;
        case WSAEPROTOTYPE: return 41;   case WSAENOPROTOOPT: return 42; case WSAEPROTONOSUPPORT: return 43;
        case WSAEOPNOTSUPP: return 45;   case WSAEAFNOSUPPORT: return 47; case WSAEADDRINUSE: return 48;
        case WSAEADDRNOTAVAIL: return 49; case WSAENETDOWN: return 50;   case WSAENETUNREACH: return 51;
        case WSAECONNABORTED: return 53; case WSAECONNRESET: return 54;  case WSAENOBUFS: return 55;
        case WSAEISCONN: return 56;      case WSAENOTCONN: return 57;    case WSAESHUTDOWN: return 58;
        case WSAETIMEDOUT: return 60;    case WSAECONNREFUSED: return 61; case WSAEHOSTDOWN: return 64;
        case WSAEHOSTUNREACH: return 65; case WSAEINVAL: return 22;      case WSAEBADF: return 9;
        case WSAEINTR: return 4;         case WSAEACCES: return 13;      case WSAEFAULT: return 14;
        case WSAEMFILE: return 24;
        default: return 5;
    }
}
static thread_local int t_net_errno = 0;
static int set_err(int bsd) { t_errno = bsd; t_net_errno = bsd; return -1; }
static int sce_net_err(int bsd) { return static_cast<int>(0x80410100u | static_cast<uint32_t>(bsd & 0xFF)); }

static void wsa_init() {
    static std::once_flag once;
    std::call_once(once, [] { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); });
}

// -------------------------------------------------------------------------
// Table des sockets
// -------------------------------------------------------------------------
static constexpr int SOCK_BASE = 768, SOCK_MAX = 256;
struct SockEntry { SOCKET s = INVALID_SOCKET; bool used = false; bool nbio = false; int type = 1; };
static std::mutex g_sock_mtx;
static SockEntry g_socks[SOCK_MAX];

static int sock_alloc(SOCKET s, int type) {
    std::lock_guard<std::mutex> lk(g_sock_mtx);
    for (int i = 0; i < SOCK_MAX; ++i) if (!g_socks[i].used) { g_socks[i] = SockEntry{s, true, false, type}; return SOCK_BASE + i; }
    return -1;
}
static SOCKET sock_get(int fd) {
    if (fd < SOCK_BASE || fd >= SOCK_BASE + SOCK_MAX) return INVALID_SOCKET;
    std::lock_guard<std::mutex> lk(g_sock_mtx);
    const auto& e = g_socks[fd - SOCK_BASE];
    return e.used ? e.s : INVALID_SOCKET;
}
#endif

bool net_close_if_socket(int fd) {
#ifdef _WIN32
    if (fd < SOCK_BASE || fd >= SOCK_BASE + SOCK_MAX) return false;
    SOCKET s;
    {
        std::lock_guard<std::mutex> lk(g_sock_mtx);
        auto& e = g_socks[fd - SOCK_BASE];
        if (!e.used) return false;
        s = e.s;
        e = SockEntry{};
    }
    closesocket(s);
    return true;
#else
    (void)fd;
    return false;
#endif
}

#ifdef _WIN32
// -------------------------------------------------------------------------
// sockaddr FreeBSD <-> Windows
// -------------------------------------------------------------------------
static int guest_to_host_addr(const uint8_t* g, uint32_t glen, sockaddr_storage& h, int& hlen) {
    std::memset(&h, 0, sizeof(h));
    if (!g || glen < 2) return -1;
    const uint8_t fam = g[1];
    if (fam == 2) {
        auto* a = reinterpret_cast<sockaddr_in*>(&h);
        a->sin_family = AF_INET;
        std::memcpy(&a->sin_port, g + 2, 2);
        std::memcpy(&a->sin_addr, g + 4, 4);
        hlen = sizeof(sockaddr_in);
        return 0;
    }
    if (fam == 28 && glen >= 28) {
        auto* a = reinterpret_cast<sockaddr_in6*>(&h);
        a->sin6_family = AF_INET6;
        std::memcpy(&a->sin6_port, g + 2, 2);
        std::memcpy(&a->sin6_flowinfo, g + 4, 4);
        std::memcpy(&a->sin6_addr, g + 8, 16);
        std::memcpy(&a->sin6_scope_id, g + 24, 4);
        hlen = sizeof(sockaddr_in6);
        return 0;
    }
    return -1;
}
static void host_to_guest_addr(const sockaddr_storage& h, uint8_t* g, uint32_t* glen) {
    if (!g || !glen) return;
    uint8_t tmp[28] = {};
    uint32_t n = 0;
    if (h.ss_family == AF_INET) {
        const auto* a = reinterpret_cast<const sockaddr_in*>(&h);
        tmp[0] = 16; tmp[1] = 2;
        std::memcpy(tmp + 2, &a->sin_port, 2);
        std::memcpy(tmp + 4, &a->sin_addr, 4);
        n = 16;
    } else if (h.ss_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(&h);
        tmp[0] = 28; tmp[1] = 28;
        std::memcpy(tmp + 2, &a->sin6_port, 2);
        std::memcpy(tmp + 4, &a->sin6_flowinfo, 4);
        std::memcpy(tmp + 8, &a->sin6_addr, 16);
        std::memcpy(tmp + 24, &a->sin6_scope_id, 4);
        n = 28;
    }
    std::memcpy(g, tmp, std::min(n, *glen));
    *glen = n;
}
static int map_flags(int f) {
    int r = 0;
    if (f & 0x1) r |= MSG_OOB;
    if (f & 0x2) r |= MSG_PEEK;
    if (f & 0x4) r |= MSG_DONTROUTE;
    if (f & 0x40) r |= MSG_WAITALL;
    return r; // MSG_DONTWAIT (0x80) : gere par le mode non bloquant
}
static int map_type(int t) {
    t &= 0xFF;
    if (t == 6) return SOCK_DGRAM;    // SCE_NET_SOCK_DGRAM_P2P
    if (t == 10) return SOCK_STREAM;  // SCE_NET_SOCK_STREAM_P2P
    return t;
}

// -------------------------------------------------------------------------
// Implementations communes (retour BSD : -1 + errno)
// -------------------------------------------------------------------------
static int k_socket(int domain, int type, int proto) {
    wsa_init();
    const int af = (domain == 28) ? AF_INET6 : (domain == 2 ? AF_INET : -1);
    if (af < 0) return set_err(47);
    SOCKET s = ::socket(af, map_type(type), proto);
    if (s == INVALID_SOCKET) return set_err(wsa_to_bsd(WSAGetLastError()));
    const int fd = sock_alloc(s, map_type(type));
    if (fd < 0) { closesocket(s); return set_err(24); }
    return fd;
}
#define GET_SOCK(fd) SOCKET s = sock_get(fd); if (s == INVALID_SOCKET) return set_err(9)
static int k_bind(int fd, const uint8_t* a, uint32_t len) {
    GET_SOCK(fd);
    sockaddr_storage h; int hl = 0;
    if (guest_to_host_addr(a, len, h, hl)) return set_err(22);
    return ::bind(s, reinterpret_cast<sockaddr*>(&h), hl) == 0 ? 0 : set_err(wsa_to_bsd(WSAGetLastError()));
}
static int k_connect(int fd, const uint8_t* a, uint32_t len) {
    GET_SOCK(fd);
    sockaddr_storage h; int hl = 0;
    if (guest_to_host_addr(a, len, h, hl)) return set_err(22);
    return ::connect(s, reinterpret_cast<sockaddr*>(&h), hl) == 0 ? 0 : set_err(wsa_to_bsd(WSAGetLastError()));
}
static int k_listen(int fd, int backlog) {
    GET_SOCK(fd);
    return ::listen(s, backlog) == 0 ? 0 : set_err(wsa_to_bsd(WSAGetLastError()));
}
static int k_accept(int fd, uint8_t* a, uint32_t* len) {
    GET_SOCK(fd);
    sockaddr_storage h{}; int hl = sizeof(h);
    SOCKET c = ::accept(s, reinterpret_cast<sockaddr*>(&h), &hl);
    if (c == INVALID_SOCKET) return set_err(wsa_to_bsd(WSAGetLastError()));
    if (a && len) host_to_guest_addr(h, a, len);
    const int nfd = sock_alloc(c, SOCK_STREAM);
    if (nfd < 0) { closesocket(c); return set_err(24); }
    return nfd;
}
static int64_t k_send(int fd, const void* buf, size_t n, int flags) {
    GET_SOCK(fd);
    const int r = ::send(s, static_cast<const char*>(buf), static_cast<int>(n), map_flags(flags));
    return r >= 0 ? r : set_err(wsa_to_bsd(WSAGetLastError()));
}
static int64_t k_sendto(int fd, const void* buf, size_t n, int flags, const uint8_t* a, uint32_t alen) {
    GET_SOCK(fd);
    if (!a) return k_send(fd, buf, n, flags);
    sockaddr_storage h; int hl = 0;
    if (guest_to_host_addr(a, alen, h, hl)) return set_err(22);
    const int r = ::sendto(s, static_cast<const char*>(buf), static_cast<int>(n), map_flags(flags), reinterpret_cast<sockaddr*>(&h), hl);
    return r >= 0 ? r : set_err(wsa_to_bsd(WSAGetLastError()));
}
static int64_t k_recvfrom(int fd, void* buf, size_t n, int flags, uint8_t* a, uint32_t* alen) {
    GET_SOCK(fd);
    sockaddr_storage h{}; int hl = sizeof(h);
    const int r = ::recvfrom(s, static_cast<char*>(buf), static_cast<int>(n), map_flags(flags), a ? reinterpret_cast<sockaddr*>(&h) : nullptr, a ? &hl : nullptr);
    if (r < 0) return set_err(wsa_to_bsd(WSAGetLastError()));
    if (a && alen) host_to_guest_addr(h, a, alen);
    restore_current_tcb_fs();
    return r;
}
// msghdr FreeBSD : { name, namelen(u32), iov, iovlen(int), control, controllen(u32), flags(int) }
struct ps4_iovec { void* base; size_t len; };
struct ps4_msghdr { void* name; uint32_t namelen; uint32_t pad0; ps4_iovec* iov; int32_t iovlen; uint32_t pad1; void* control; uint32_t controllen; int32_t flags; };
static int64_t k_sendmsg(int fd, const ps4_msghdr* m, int flags) {
    if (!m) return set_err(22);
    std::vector<char> buf;
    for (int i = 0; i < m->iovlen; ++i) buf.insert(buf.end(), static_cast<char*>(m->iov[i].base), static_cast<char*>(m->iov[i].base) + m->iov[i].len);
    return k_sendto(fd, buf.data(), buf.size(), flags, static_cast<const uint8_t*>(m->name), m->namelen);
}
static int64_t k_recvmsg(int fd, ps4_msghdr* m, int flags) {
    if (!m) return set_err(22);
    size_t total = 0;
    for (int i = 0; i < m->iovlen; ++i) total += m->iov[i].len;
    std::vector<char> buf(total ? total : 1);
    uint32_t nl = m->namelen;
    const int64_t r = k_recvfrom(fd, buf.data(), total, flags, static_cast<uint8_t*>(m->name), m->name ? &nl : nullptr);
    if (r < 0) return r;
    m->namelen = nl;
    size_t off = 0;
    for (int i = 0; i < m->iovlen && off < static_cast<size_t>(r); ++i) {
        const size_t c = std::min(m->iov[i].len, static_cast<size_t>(r) - off);
        std::memcpy(m->iov[i].base, buf.data() + off, c);
        off += c;
    }
    m->controllen = 0;
    m->flags = 0;
    return r;
}
static int k_getsockname(int fd, uint8_t* a, uint32_t* len, bool peer) {
    GET_SOCK(fd);
    sockaddr_storage h{}; int hl = sizeof(h);
    const int r = peer ? ::getpeername(s, reinterpret_cast<sockaddr*>(&h), &hl) : ::getsockname(s, reinterpret_cast<sockaddr*>(&h), &hl);
    if (r != 0) return set_err(wsa_to_bsd(WSAGetLastError()));
    host_to_guest_addr(h, a, len);
    return 0;
}
// Options : SOL_SOCKET = 0xffff et la plupart des valeurs sont communes. Particularites :
// SO_NBIO (0x1200, PS4) = mode non bloquant ; SO_SNDTIMEO/SO_RCVTIMEO en timeval (PS4)
// contre millisecondes (Windows) ; sceNet accepte aussi des microsecondes sur 32 bits.
static int k_setsockopt(int fd, int level, int opt, const void* val, uint32_t len) {
    GET_SOCK(fd);
    if (level == 0xffff && opt == 0x1200) {
        u_long nb = (val && len >= 4 && *static_cast<const int32_t*>(val)) ? 1 : 0;
        ioctlsocket(s, FIONBIO, &nb);
        std::lock_guard<std::mutex> lk(g_sock_mtx);
        g_socks[fd - SOCK_BASE].nbio = nb != 0;
        return 0;
    }
    if (level == 0xffff && (opt == 0x1005 || opt == 0x1006) && val) {
        DWORD ms;
        if (len >= 16) { const int64_t* tv = static_cast<const int64_t*>(val); ms = static_cast<DWORD>(tv[0] * 1000 + tv[1] / 1000); }
        else ms = static_cast<DWORD>(*static_cast<const uint32_t*>(val) / 1000);
        return ::setsockopt(s, SOL_SOCKET, opt == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms)) == 0 ? 0 : set_err(wsa_to_bsd(WSAGetLastError()));
    }
    if (level == 0xffff && (opt == 0x0200 || opt == 0x1022 || opt == 0x1023 || opt == 0x1024)) return 0; // SO_REUSEPORT / options PS4 sans equivalent
    return ::setsockopt(s, level, opt, static_cast<const char*>(val), static_cast<int>(len)) == 0 ? 0 : set_err(wsa_to_bsd(WSAGetLastError()));
}
static int k_getsockopt(int fd, int level, int opt, void* val, uint32_t* len) {
    GET_SOCK(fd);
    if (level == 0xffff && opt == 0x1200 && val && len && *len >= 4) {
        std::lock_guard<std::mutex> lk(g_sock_mtx);
        *static_cast<int32_t*>(val) = g_socks[fd - SOCK_BASE].nbio ? 1 : 0;
        *len = 4;
        return 0;
    }
    int l = len ? static_cast<int>(*len) : 0;
    if (::getsockopt(s, level, opt, static_cast<char*>(val), &l) != 0) return set_err(wsa_to_bsd(WSAGetLastError()));
    if (level == 0xffff && opt == 0x1007 && val && l >= 4) *static_cast<int32_t*>(val) = wsa_to_bsd(*static_cast<int32_t*>(val)); // SO_ERROR
    if (len) *len = static_cast<uint32_t>(l);
    return 0;
}
static int k_shutdown(int fd, int how) {
    GET_SOCK(fd);
    return ::shutdown(s, how) == 0 ? 0 : set_err(wsa_to_bsd(WSAGetLastError()));
}
// socketpair : pas d'AF_UNIX fiable sous Windows -> paire TCP sur la boucle locale
static int k_socketpair(int domain, int type, int proto, int sv[2]) {
    (void)domain; (void)proto;
    wsa_init();
    if (!sv) return set_err(14);
    SOCKET l = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    int al = sizeof(a);
    if (l == INVALID_SOCKET || ::bind(l, reinterpret_cast<sockaddr*>(&a), al) || ::listen(l, 1) || ::getsockname(l, reinterpret_cast<sockaddr*>(&a), &al)) {
        if (l != INVALID_SOCKET) closesocket(l);
        return set_err(wsa_to_bsd(WSAGetLastError()));
    }
    SOCKET c = ::socket(AF_INET, SOCK_STREAM, 0);
    if (c == INVALID_SOCKET || ::connect(c, reinterpret_cast<sockaddr*>(&a), al)) { closesocket(l); if (c != INVALID_SOCKET) closesocket(c); return set_err(61); }
    SOCKET s2 = ::accept(l, nullptr, nullptr);
    closesocket(l);
    if (s2 == INVALID_SOCKET) { closesocket(c); return set_err(61); }
    sv[0] = sock_alloc(c, map_type(type));
    sv[1] = sock_alloc(s2, map_type(type));
    return 0;
}

// --- API BSD ---------------------------------------------------------------
static int SYSV_ABI b_socket(int d, int t, int p) { return k_socket(d, t, p); }
static int SYSV_ABI b_bind(int fd, const uint8_t* a, uint32_t l) { return k_bind(fd, a, l); }
static int SYSV_ABI b_connect(int fd, const uint8_t* a, uint32_t l) { return k_connect(fd, a, l); }
static int SYSV_ABI b_listen(int fd, int bl) { return k_listen(fd, bl); }
static int SYSV_ABI b_accept(int fd, uint8_t* a, uint32_t* l) { return k_accept(fd, a, l); }
static int64_t SYSV_ABI b_send(int fd, const void* b, size_t n, int f) { return k_send(fd, b, n, f); }
static int64_t SYSV_ABI b_sendto(int fd, const void* b, size_t n, int f, const uint8_t* a, uint32_t l) { return k_sendto(fd, b, n, f, a, l); }
static int64_t SYSV_ABI b_recv(int fd, void* b, size_t n, int f) { return k_recvfrom(fd, b, n, f, nullptr, nullptr); }
static int64_t SYSV_ABI b_recvfrom(int fd, void* b, size_t n, int f, uint8_t* a, uint32_t* l) { return k_recvfrom(fd, b, n, f, a, l); }
static int64_t SYSV_ABI b_sendmsg(int fd, const ps4_msghdr* m, int f) { return k_sendmsg(fd, m, f); }
static int64_t SYSV_ABI b_recvmsg(int fd, ps4_msghdr* m, int f) { return k_recvmsg(fd, m, f); }
static int SYSV_ABI b_getsockname(int fd, uint8_t* a, uint32_t* l) { return k_getsockname(fd, a, l, false); }
static int SYSV_ABI b_getpeername(int fd, uint8_t* a, uint32_t* l) { return k_getsockname(fd, a, l, true); }
static int SYSV_ABI b_setsockopt(int fd, int lv, int o, const void* v, uint32_t l) { return k_setsockopt(fd, lv, o, v, l); }
static int SYSV_ABI b_getsockopt(int fd, int lv, int o, void* v, uint32_t* l) { return k_getsockopt(fd, lv, o, v, l); }
static int SYSV_ABI b_shutdown(int fd, int how) { return k_shutdown(fd, how); }
static int SYSV_ABI b_socketpair(int d, int t, int p, int* sv) { return k_socketpair(d, t, p, sv); }

// --- API sceNet (code d'erreur SCE_NET_ERROR_* en retour) -------------------
#define SCE_RET(expr) do { const int64_t r_ = (expr); restore_current_tcb_fs(); return r_ < 0 ? sce_net_err(t_net_errno) : static_cast<int>(r_); } while (0)
static int SYSV_ABI n_socket(const char* name, int d, int t, int p) { (void)name; SCE_RET(k_socket(d, t, p)); }
static int SYSV_ABI n_close(int fd) { return net_close_if_socket(fd) ? 0 : sce_net_err(9); }
static int SYSV_ABI n_bind(int fd, const uint8_t* a, uint32_t l) { SCE_RET(k_bind(fd, a, l)); }
static int SYSV_ABI n_connect(int fd, const uint8_t* a, uint32_t l) { SCE_RET(k_connect(fd, a, l)); }
static int SYSV_ABI n_listen(int fd, int bl) { SCE_RET(k_listen(fd, bl)); }
static int SYSV_ABI n_accept(int fd, uint8_t* a, uint32_t* l) { SCE_RET(k_accept(fd, a, l)); }
static int SYSV_ABI n_send(int fd, const void* b, size_t n, int f) { SCE_RET(k_send(fd, b, n, f)); }
static int SYSV_ABI n_sendto(int fd, const void* b, size_t n, int f, const uint8_t* a, uint32_t l) { SCE_RET(k_sendto(fd, b, n, f, a, l)); }
static int SYSV_ABI n_recv(int fd, void* b, size_t n, int f) { SCE_RET(k_recvfrom(fd, b, n, f, nullptr, nullptr)); }
static int SYSV_ABI n_recvfrom(int fd, void* b, size_t n, int f, uint8_t* a, uint32_t* l) { SCE_RET(k_recvfrom(fd, b, n, f, a, l)); }
static int SYSV_ABI n_sendmsg(int fd, const ps4_msghdr* m, int f) { SCE_RET(k_sendmsg(fd, m, f)); }
static int SYSV_ABI n_recvmsg(int fd, ps4_msghdr* m, int f) { SCE_RET(k_recvmsg(fd, m, f)); }
static int SYSV_ABI n_getsockname(int fd, uint8_t* a, uint32_t* l) { SCE_RET(k_getsockname(fd, a, l, false)); }
static int SYSV_ABI n_getpeername(int fd, uint8_t* a, uint32_t* l) { SCE_RET(k_getsockname(fd, a, l, true)); }
static int SYSV_ABI n_setsockopt(int fd, int lv, int o, const void* v, uint32_t l) { SCE_RET(k_setsockopt(fd, lv, o, v, l)); }
static int SYSV_ABI n_getsockopt(int fd, int lv, int o, void* v, uint32_t* l) { SCE_RET(k_getsockopt(fd, lv, o, v, l)); }
static int SYSV_ABI n_shutdown(int fd, int how) { SCE_RET(k_shutdown(fd, how)); }
// SocketAbort : debloque les operations en cours sur le socket
static int SYSV_ABI n_socket_abort(int fd, int flags) { (void)flags; SOCKET s = sock_get(fd); if (s == INVALID_SOCKET) return sce_net_err(9); ::shutdown(s, SD_BOTH); return 0; }
static int SYSV_ABI n_inet_ntop(int af, const void* src, char* dst, uint32_t size) {
    if (!src || !dst) return 0;
    char b[64] = {};
    const uint8_t* s = static_cast<const uint8_t*>(src);
    if (af == 2) std::snprintf(b, sizeof(b), "%u.%u.%u.%u", s[0], s[1], s[2], s[3]);
    else if (af == 28) inet_ntop(AF_INET6, src, b, sizeof(b));
    else return 0;
    if (std::strlen(b) + 1 > size) return 0;
    std::strcpy(dst, b);
    return static_cast<int>(reinterpret_cast<uintptr_t>(dst) & 0x7FFFFFFF) ? 1 : 1;
}
static int SYSV_ABI n_get_memory_pool_stats(int memid, void* stats) { (void)memid; if (stats) std::memset(stats, 0, 24); return 0; }
// SceNetSockInfo (simplifie) : nom, type, adresses locale / distante
static int SYSV_ABI n_get_sock_info(int fd, void* info, int n, int flags) {
    (void)flags;
    if (!info || n <= 0) return sce_net_err(22);
    std::memset(info, 0, 0x60);
    SOCKET s = sock_get(fd);
    if (s == INVALID_SOCKET) return sce_net_err(9);
    std::snprintf(static_cast<char*>(info), 32, "socket%d", fd);
    return 1;
}

// --- Resolveur DNS -----------------------------------------------------------
static int SYSV_ABI n_resolver_ntoa(int rid, const char* host, uint8_t* addr, int timeout, int retry, int flags) {
    (void)rid; (void)timeout; (void)retry; (void)flags;
    wsa_init();
    if (!host || !addr) return sce_net_err(22);
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return sce_net_err(65); // hote introuvable
    std::memcpy(addr, &reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr, 4);
    freeaddrinfo(res);
    restore_current_tcb_fs();
    return 0;
}
static int SYSV_ABI n_resolver_aton(int rid, const uint8_t* addr, char* host, int len, int timeout, int retry, int flags) {
    (void)rid; (void)timeout; (void)retry; (void)flags;
    wsa_init();
    if (!addr || !host || len <= 0) return sce_net_err(22);
    sockaddr_in a{}; a.sin_family = AF_INET; std::memcpy(&a.sin_addr, addr, 4);
    if (getnameinfo(reinterpret_cast<sockaddr*>(&a), sizeof(a), host, static_cast<DWORD>(len), nullptr, 0, 0) != 0) return sce_net_err(65);
    restore_current_tcb_fs();
    return 0;
}

// --- epoll (sceNetEpoll*) : surveillance par WSAPoll --------------------------
// SceNetEpollEvent : { u32 events; u32 reserved; u64 ident; union data (8) }
struct EpEvent { uint32_t events; uint32_t reserved; uint64_t ident; uint64_t data; };
struct Epoll { std::map<int, EpEvent> watch; std::atomic<bool> aborted{false}; };
static std::mutex g_ep_mtx;
static std::map<int, std::shared_ptr<Epoll>> g_epolls;
static std::atomic<int> g_next_ep{1};
static int SYSV_ABI n_epoll_create(const char* name, int flags) {
    (void)name; (void)flags;
    const int id = g_next_ep.fetch_add(1);
    std::lock_guard<std::mutex> lk(g_ep_mtx);
    g_epolls[id] = std::make_shared<Epoll>();
    return id;
}
static std::shared_ptr<Epoll> ep_get(int id) {
    std::lock_guard<std::mutex> lk(g_ep_mtx);
    auto it = g_epolls.find(id);
    return it != g_epolls.end() ? it->second : nullptr;
}
static int SYSV_ABI n_epoll_control(int eid, int op, int fd, const EpEvent* ev) {
    auto ep = ep_get(eid);
    if (!ep) return sce_net_err(9);
    std::lock_guard<std::mutex> lk(g_ep_mtx);
    if (op == 1 || op == 2) { if (!ev) return sce_net_err(22); ep->watch[fd] = *ev; }   // ADD / MOD
    else if (op == 3) ep->watch.erase(fd);                                            // DEL
    else return sce_net_err(22);
    return 0;
}
static int SYSV_ABI n_epoll_wait(int eid, EpEvent* events, int maxevents, int timeout_us) {
    auto ep = ep_get(eid);
    if (!ep || !events || maxevents <= 0) return sce_net_err(22);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us < 0 ? 0 : timeout_us);
    for (;;) {
        std::vector<WSAPOLLFD> pfd;
        std::vector<EpEvent> evs;
        {
            std::lock_guard<std::mutex> lk(g_ep_mtx);
            for (const auto& [fd, e] : ep->watch) {
                SOCKET s = sock_get(fd);
                if (s == INVALID_SOCKET) continue;
                WSAPOLLFD p{};
                p.fd = s;
                p.events = static_cast<SHORT>(((e.events & 1) ? POLLRDNORM : 0) | ((e.events & 2) ? POLLWRNORM : 0));
                pfd.push_back(p);
                evs.push_back(e);
            }
        }
        int n = 0;
        if (!pfd.empty() && WSAPoll(pfd.data(), static_cast<ULONG>(pfd.size()), 10) > 0) {
            for (size_t i = 0; i < pfd.size() && n < maxevents; ++i) {
                uint32_t r = 0;
                if (pfd[i].revents & (POLLRDNORM | POLLRDBAND)) r |= 1;
                if (pfd[i].revents & POLLWRNORM) r |= 2;
                if (pfd[i].revents & POLLERR) r |= 8;
                if (pfd[i].revents & POLLHUP) r |= 0x10;
                if (!r) continue;
                events[n] = evs[i];
                events[n].events = r;
                ++n;
            }
        } else if (pfd.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (n > 0) { restore_current_tcb_fs(); return n; }
        if (ep->aborted.exchange(false)) return sce_net_err(4); // EINTR
        if (timeout_us >= 0 && std::chrono::steady_clock::now() >= deadline) { restore_current_tcb_fs(); return 0; }
        if (has_pending_exception()) deliver_pending_exception_on_current_thread();
    }
}
static int SYSV_ABI n_epoll_destroy(int eid) { std::lock_guard<std::mutex> lk(g_ep_mtx); g_epolls.erase(eid); return 0; }
static int SYSV_ABI n_epoll_abort(int eid, int flags) { (void)flags; auto ep = ep_get(eid); if (!ep) return sce_net_err(9); ep->aborted = true; return 0; }
static int SYSV_ABI n_shutdown_net() { return 0; }

// --- NetCtl : rappels ---------------------------------------------------------
using NetCtlCb = void (SYSV_ABI*)(int eventType, void* arg);
struct CbEntry { NetCtlCb fn; void* arg; };
static std::mutex g_netctl_mtx;
static std::map<int, CbEntry> g_netctl_cbs, g_netctl_cbs_np;
static int netctl_register(std::map<int, CbEntry>& tbl, NetCtlCb fn, void* arg, int* cid) {
    if (!fn || !cid) return static_cast<int>(0x80412102);
    std::lock_guard<std::mutex> lk(g_netctl_mtx);
    int id = 0;
    while (tbl.count(id)) ++id;
    if (id >= 8) return static_cast<int>(0x80412103); // trop de rappels
    tbl[id] = {fn, arg};
    *cid = id;
    return 0;
}
static int SYSV_ABI c_register(NetCtlCb fn, void* arg, int* cid) { return netctl_register(g_netctl_cbs, fn, arg, cid); }
static int SYSV_ABI c_register_np(NetCtlCb fn, void* arg, int* cid) { return netctl_register(g_netctl_cbs_np, fn, arg, cid); }
static int SYSV_ABI c_unregister(int cid) { std::lock_guard<std::mutex> lk(g_netctl_mtx); g_netctl_cbs.erase(cid); return 0; }
static int SYSV_ABI c_unregister_np(int cid) { std::lock_guard<std::mutex> lk(g_netctl_mtx); g_netctl_cbs_np.erase(cid); return 0; }
// L'etat reseau ne change jamais (connecte en local) : aucun evenement a livrer
static int SYSV_ABI c_check() { return 0; }
static int SYSV_ABI c_term() { std::lock_guard<std::mutex> lk(g_netctl_mtx); g_netctl_cbs.clear(); g_netctl_cbs_np.clear(); return 0; }
static int SYSV_ABI c_get_result(int eventType, int* errorCode) { (void)eventType; if (errorCode) *errorCode = 0; return 0; }
// SceNetCtlNatInfo : { u32 size; int32 stunStatus; int32 natType; u32 mappedAddr }
static int SYSV_ABI c_get_nat_info(uint32_t* info) {
    if (!info) return static_cast<int>(0x80412102);
    info[1] = 1; // STUN verifie
    info[2] = 2; // NAT type 2
    info[3] = 0;
    return 0;
}

// =========================================================================
// HTTP(S) via WinHTTP
// =========================================================================
struct HttpTemplate { std::string ua; uint32_t connect_ms = 5000, send_ms = 15000, recv_ms = 15000; };
struct HttpConn { int tmpl; std::string host; bool https; uint16_t port; };
struct HttpReq {
    int conn; std::string method, path; uint64_t content_len = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    int status = 0; std::string resp_headers; std::vector<char> body; size_t read_pos = 0; bool sent = false;
    uint32_t connect_ms = 0, send_ms = 0, recv_ms = 0;
};
static std::mutex g_http_mtx;
static std::map<int, HttpTemplate> g_tmpls;
static std::map<int, HttpConn> g_conns;
static std::map<int, std::shared_ptr<HttpReq>> g_reqs;
static std::atomic<int> g_http_next{1};
static constexpr int HTTP_ERR_INVALID_ID = static_cast<int>(0x80431100);
static constexpr int HTTP_ERR_NETWORK    = static_cast<int>(0x80431063);
static constexpr int HTTP_ERR_BEFORE_SEND = static_cast<int>(0x80431062);

static std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }
static bool split_url(const std::string& url, std::string& host, std::string& path, bool& https, uint16_t& port) {
    const size_t p = url.find("://");
    if (p == std::string::npos) return false;
    const std::string scheme = url.substr(0, p);
    https = (scheme == "https");
    size_t hs = p + 3, pe = url.find('/', hs);
    std::string hostport = url.substr(hs, pe == std::string::npos ? std::string::npos : pe - hs);
    path = pe == std::string::npos ? "/" : url.substr(pe);
    const size_t c = hostport.rfind(':');
    if (c != std::string::npos && hostport.find(']') == std::string::npos) { port = static_cast<uint16_t>(std::atoi(hostport.c_str() + c + 1)); host = hostport.substr(0, c); }
    else { port = https ? 443 : 80; host = hostport; }
    return !host.empty();
}
static const char* method_name(int m) {
    static const char* k[] = {"GET", "POST", "HEAD", "OPTIONS", "PUT", "DELETE", "TRACE", "CONNECT"};
    return (m >= 0 && m < 8) ? k[m] : "GET";
}
static int SYSV_ABI h_create_template(int ctx, const char* ua, int ver, int proxy) {
    (void)ctx; (void)ver; (void)proxy;
    const int id = g_http_next.fetch_add(1);
    std::lock_guard<std::mutex> lk(g_http_mtx);
    g_tmpls[id].ua = ua ? ua : "PS4";
    return id;
}
static int SYSV_ABI h_create_connection(int tmpl, const char* host, const char* scheme, uint16_t port, int keepalive) {
    (void)keepalive;
    if (!host) return HTTP_ERR_INVALID_ID;
    const int id = g_http_next.fetch_add(1);
    std::lock_guard<std::mutex> lk(g_http_mtx);
    if (!g_tmpls.count(tmpl)) return HTTP_ERR_INVALID_ID;
    const bool https = scheme && std::strcmp(scheme, "https") == 0;
    g_conns[id] = {tmpl, host, https, port ? port : static_cast<uint16_t>(https ? 443 : 80)};
    return id;
}
static int SYSV_ABI h_create_connection_url(int tmpl, const char* url, int keepalive) {
    (void)keepalive;
    std::string host, path; bool https = false; uint16_t port = 0;
    if (!url || !split_url(url, host, path, https, port)) return static_cast<int>(0x80433060); // URL invalide
    return h_create_connection(tmpl, host.c_str(), https ? "https" : "http", port, 1);
}
static int new_request(int conn, const std::string& method, const std::string& path, uint64_t len) {
    const int id = g_http_next.fetch_add(1);
    std::lock_guard<std::mutex> lk(g_http_mtx);
    if (!g_conns.count(conn)) return HTTP_ERR_INVALID_ID;
    auto r = std::make_shared<HttpReq>();
    r->conn = conn; r->method = method; r->path = path.empty() ? "/" : path; r->content_len = len;
    const auto& t = g_tmpls[g_conns[conn].tmpl];
    r->connect_ms = t.connect_ms; r->send_ms = t.send_ms; r->recv_ms = t.recv_ms;
    g_reqs[id] = r;
    return id;
}
static int SYSV_ABI h_create_request(int conn, int method, const char* path, uint64_t len) { return new_request(conn, method_name(method), path ? path : "/", len); }
static int SYSV_ABI h_create_request2(int conn, const char* method, const char* path, uint64_t len) { return new_request(conn, method ? method : "GET", path ? path : "/", len); }
static int SYSV_ABI h_create_request_url(int conn, int method, const char* url, uint64_t len) {
    std::string host, path; bool https = false; uint16_t port = 0;
    if (!url || !split_url(url, host, path, https, port)) return static_cast<int>(0x80433060);
    return new_request(conn, method_name(method), path, len);
}
static int SYSV_ABI h_create_request_url2(int conn, const char* method, const char* url, uint64_t len) {
    std::string host, path; bool https = false; uint16_t port = 0;
    if (!url || !split_url(url, host, path, https, port)) return static_cast<int>(0x80433060);
    return new_request(conn, method ? method : "GET", path, len);
}
static std::shared_ptr<HttpReq> req_get(int id) {
    std::lock_guard<std::mutex> lk(g_http_mtx);
    auto it = g_reqs.find(id);
    return it != g_reqs.end() ? it->second : nullptr;
}
static int SYSV_ABI h_add_header(int id, const char* name, const char* value, int mode) {
    auto r = req_get(id);
    if (!r || !name) return HTTP_ERR_INVALID_ID;
    std::lock_guard<std::mutex> lk(g_http_mtx);
    if (mode == 0) r->headers.erase(std::remove_if(r->headers.begin(), r->headers.end(), [&](const auto& h) { return h.first == name; }), r->headers.end());
    r->headers.emplace_back(name, value ? value : "");
    return 0;
}
static int SYSV_ABI h_set_content_length(int id, uint64_t len) { auto r = req_get(id); if (!r) return HTTP_ERR_INVALID_ID; r->content_len = len; return 0; }
// Delais : s'appliquent a un modele, une connexion ou une requete (identifiant unique)
static int set_timeout(int id, uint32_t usec, int which) {
    const uint32_t ms = std::max<uint32_t>(1, usec / 1000);
    std::lock_guard<std::mutex> lk(g_http_mtx);
    auto apply = [&](uint32_t& c, uint32_t& s, uint32_t& r) { (which == 0 ? c : which == 1 ? s : r) = ms; };
    if (auto it = g_reqs.find(id); it != g_reqs.end()) { apply(it->second->connect_ms, it->second->send_ms, it->second->recv_ms); return 0; }
    if (auto it = g_tmpls.find(id); it != g_tmpls.end()) { apply(it->second.connect_ms, it->second.send_ms, it->second.recv_ms); return 0; }
    if (g_conns.count(id)) return 0;
    return HTTP_ERR_INVALID_ID;
}
static int SYSV_ABI h_set_connect_timeout(int id, uint32_t us) { return set_timeout(id, us, 0); }
static int SYSV_ABI h_set_send_timeout(int id, uint32_t us) { return set_timeout(id, us, 1); }
static int SYSV_ABI h_set_recv_timeout(int id, uint32_t us) { return set_timeout(id, us, 2); }
static int SYSV_ABI h_send_request(int id, const void* post, size_t size) {
    auto r = req_get(id);
    if (!r) return HTTP_ERR_INVALID_ID;
    HttpConn c; HttpTemplate t;
    {
        std::lock_guard<std::mutex> lk(g_http_mtx);
        c = g_conns[r->conn];
        t = g_tmpls[c.tmpl];
    }
    HINTERNET ses = WinHttpOpen(widen(t.ua).c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return HTTP_ERR_NETWORK;
    WinHttpSetTimeouts(ses, static_cast<int>(r->connect_ms), static_cast<int>(r->connect_ms), static_cast<int>(r->send_ms), static_cast<int>(r->recv_ms));
    HINTERNET con = WinHttpConnect(ses, widen(c.host).c_str(), c.port, 0);
    HINTERNET rq = con ? WinHttpOpenRequest(con, widen(r->method).c_str(), widen(r->path).c_str(), nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, c.https ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    int ret = HTTP_ERR_NETWORK;
    if (rq) {
        std::wstring hdrs;
        for (const auto& [k, v] : r->headers) hdrs += widen(k) + L": " + widen(v) + L"\r\n";
        if (WinHttpSendRequest(rq, hdrs.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdrs.c_str(), static_cast<DWORD>(-1L),
                               const_cast<void*>(post), static_cast<DWORD>(post ? size : 0), static_cast<DWORD>(post ? size : 0), 0) &&
            WinHttpReceiveResponse(rq, nullptr)) {
            DWORD st = 0, sl = sizeof(st);
            WinHttpQueryHeaders(rq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sl, WINHTTP_NO_HEADER_INDEX);
            DWORD hl = 0;
            WinHttpQueryHeaders(rq, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &hl, WINHTTP_NO_HEADER_INDEX);
            std::wstring wh(hl / sizeof(wchar_t), L'\0');
            if (hl && WinHttpQueryHeaders(rq, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, wh.data(), &hl, WINHTTP_NO_HEADER_INDEX)) {
                std::string h;
                for (wchar_t ch : wh) if (ch) h.push_back(static_cast<char>(ch < 128 ? ch : '?'));
                r->resp_headers = h;
            }
            std::vector<char> body;
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(rq, &avail) || !avail) break;
                const size_t o = body.size();
                body.resize(o + avail);
                DWORD got = 0;
                if (!WinHttpReadData(rq, body.data() + o, avail, &got)) { body.resize(o); break; }
                body.resize(o + got);
            }
            r->status = static_cast<int>(st);
            r->body = std::move(body);
            r->read_pos = 0;
            r->sent = true;
            ret = 0;
        }
        WinHttpCloseHandle(rq);
    }
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    restore_current_tcb_fs();
    return ret;
}
static int SYSV_ABI h_get_status(int id, int* code) {
    auto r = req_get(id);
    if (!r) return HTTP_ERR_INVALID_ID;
    if (!r->sent) return HTTP_ERR_BEFORE_SEND;
    if (code) *code = r->status;
    return 0;
}
static int SYSV_ABI h_get_content_length(int id, int* result, uint64_t* len) {
    auto r = req_get(id);
    if (!r) return HTTP_ERR_INVALID_ID;
    if (!r->sent) return HTTP_ERR_BEFORE_SEND;
    if (result) *result = 0; // longueur connue
    if (len) *len = r->body.size();
    return 0;
}
static int SYSV_ABI h_get_all_headers(int id, char** header, size_t* len) {
    auto r = req_get(id);
    if (!r) return HTTP_ERR_INVALID_ID;
    if (!r->sent) return HTTP_ERR_BEFORE_SEND;
    if (header) *header = r->resp_headers.data();
    if (len) *len = r->resp_headers.size();
    return 0;
}
static int SYSV_ABI h_read_data(int id, void* data, size_t size) {
    auto r = req_get(id);
    if (!r) return HTTP_ERR_INVALID_ID;
    if (!r->sent) return HTTP_ERR_BEFORE_SEND;
    const size_t n = std::min(size, r->body.size() - r->read_pos);
    if (n && data) std::memcpy(data, r->body.data() + r->read_pos, n);
    r->read_pos += n;
    return static_cast<int>(n);
}
static int SYSV_ABI h_delete(int id) {
    std::lock_guard<std::mutex> lk(g_http_mtx);
    g_reqs.erase(id); g_conns.erase(id); g_tmpls.erase(id);
    return 0;
}
static int SYSV_ABI h_ok() { return 0; }
static int SYSV_ABI h_get_memory_pool_stats(int ctx, void* stats) { (void)ctx; if (stats) std::memset(stats, 0, 32); return 0; }
// Mode non bloquant + epoll HTTP : les requetes etant synchrones, elles sont pretes des l'envoi
struct HttpNbEvent { uint32_t events; uint32_t eventDetail; int32_t id; int32_t pad; void* userArg; };
static std::map<int, std::pair<int, void*>> g_http_epoll_reqs; // req -> (handle, arg)
static int SYSV_ABI h_create_epoll(int ctx, uint64_t* eh) { (void)ctx; if (!eh) return HTTP_ERR_INVALID_ID; *eh = static_cast<uint64_t>(g_http_next.fetch_add(1)); return 0; }
static int SYSV_ABI h_set_epoll(int id, uint64_t eh, void* arg) { std::lock_guard<std::mutex> lk(g_http_mtx); g_http_epoll_reqs[id] = {static_cast<int>(eh), arg}; return 0; }
static int SYSV_ABI h_unset_epoll(int id) { std::lock_guard<std::mutex> lk(g_http_mtx); g_http_epoll_reqs.erase(id); return 0; }
static int SYSV_ABI h_wait_request(uint64_t eh, HttpNbEvent* ev, int max, int timeout) {
    (void)timeout;
    if (!ev || max <= 0) return 0;
    int n = 0;
    std::lock_guard<std::mutex> lk(g_http_mtx);
    for (const auto& [id, v] : g_http_epoll_reqs) {
        if (static_cast<uint64_t>(v.first) != eh || n >= max) continue;
        auto it = g_reqs.find(id);
        if (it == g_reqs.end() || !it->second->sent) continue;
        ev[n] = {1, 0, id, 0, v.second};
        ++n;
    }
    return n;
}

// URI : echappement et analyse (SceHttpUriElement)
static int SYSV_ABI h_uri_escape(char* out, size_t* require, size_t prepare, const char* in) {
    if (!in) return static_cast<int>(0x80433061);
    std::string r;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(in); *p; ++p) {
        if (std::isalnum(*p) || std::strchr("-_.~", *p)) r.push_back(static_cast<char>(*p));
        else { char b[4]; std::snprintf(b, sizeof(b), "%%%02X", *p); r += b; }
    }
    if (require) *require = r.size() + 1;
    if (out) { if (prepare < r.size() + 1) return static_cast<int>(0x80433062); std::memcpy(out, r.c_str(), r.size() + 1); }
    return 0;
}
struct UriElement { int32_t opaque; int32_t pad; char* scheme; char* username; char* password; char* hostname; char* path; char* query; char* fragment; uint16_t port; uint8_t reserved[10]; };
static int SYSV_ABI h_uri_parse(UriElement* out, const char* src, void* pool, size_t* require, size_t prepare) {
    if (!src) return static_cast<int>(0x80433061);
    std::string s(src), scheme, user, pass, host, path, query, frag;
    uint16_t port = 0;
    size_t p = s.find("://");
    std::string rest = s;
    if (p != std::string::npos) { scheme = s.substr(0, p); rest = s.substr(p + 3); }
    size_t f = rest.find('#'); if (f != std::string::npos) { frag = rest.substr(f + 1); rest = rest.substr(0, f); }
    size_t q = rest.find('?'); if (q != std::string::npos) { query = rest.substr(q + 1); rest = rest.substr(0, q); }
    size_t sl = rest.find('/');
    std::string auth = (p != std::string::npos) ? rest.substr(0, sl) : "";
    path = (p != std::string::npos) ? (sl == std::string::npos ? "/" : rest.substr(sl)) : rest;
    size_t at = auth.find('@');
    if (at != std::string::npos) { std::string ui = auth.substr(0, at); auth = auth.substr(at + 1); size_t c = ui.find(':'); user = ui.substr(0, c); if (c != std::string::npos) pass = ui.substr(c + 1); }
    size_t c = auth.rfind(':');
    if (c != std::string::npos && auth.find(']') == std::string::npos) { port = static_cast<uint16_t>(std::atoi(auth.c_str() + c + 1)); host = auth.substr(0, c); } else host = auth;
    if (!port) port = (scheme == "https") ? 443 : (scheme == "http" ? 80 : 0);
    const std::string* parts[7] = {&scheme, &user, &pass, &host, &path, &query, &frag};
    size_t need = 0;
    for (auto* x : parts) need += x->size() + 1;
    if (require) *require = need;
    if (!out) return 0;
    if (!pool || prepare < need) return static_cast<int>(0x80433062);
    char* w = static_cast<char*>(pool);
    char** dst[7] = {&out->scheme, &out->username, &out->password, &out->hostname, &out->path, &out->query, &out->fragment};
    for (int i = 0; i < 7; ++i) { std::memcpy(w, parts[i]->c_str(), parts[i]->size() + 1); *dst[i] = w; w += parts[i]->size() + 1; }
    out->opaque = (p == std::string::npos) ? 1 : 0;
    out->port = port;
    return 0;
}

// SSL : magasin de certificats vide (WinHTTP utilise celui de Windows)
struct SslCaCerts { void* certs; uint64_t num; void* pool; };
static int SYSV_ABI s_get_ca_certs(int ctx, SslCaCerts* c) { (void)ctx; if (!c) return static_cast<int>(0x8095F007); c->certs = nullptr; c->num = 0; c->pool = nullptr; return 0; }
static int SYSV_ABI s_free_ca_certs(int ctx, SslCaCerts* c) { (void)ctx; (void)c; return 0; }
static int SYSV_ABI s_no_cert() { return static_cast<int>(0x8095F007); } // certificat invalide
static int SYSV_ABI s_get_memory_pool_stats(int ctx, void* st) { (void)ctx; if (st) std::memset(st, 0, 32); return 0; }
#endif // _WIN32

// =========================================================================
// Enregistrement
// =========================================================================
void register_sce_net_ext(SyscallManager& mgr) {
#ifdef _WIN32
    // BSD
    REG_HLE("socket", b_socket); REG_HLE("bind", b_bind); REG_HLE("connect", b_connect); REG_HLE("listen", b_listen);
    REG_HLE("accept", b_accept); REG_HLE("send", b_send); REG_HLE("sendto", b_sendto); REG_HLE("recv", b_recv);
    REG_HLE("recvfrom", b_recvfrom); REG_HLE("sendmsg", b_sendmsg); REG_HLE("recvmsg", b_recvmsg);
    REG_HLE("getsockname", b_getsockname); REG_HLE("getpeername", b_getpeername);
    REG_HLE("setsockopt", b_setsockopt); REG_HLE("getsockopt", b_getsockopt); REG_HLE("shutdown", b_shutdown);
    REG_HLE("socketpair", b_socketpair);
    // sceNet
    REG_HLE("sceNetSocket", n_socket); REG_HLE("sceNetSocketClose", n_close); REG_HLE("sceNetBind", n_bind);
    REG_HLE("sceNetConnect", n_connect); REG_HLE("sceNetListen", n_listen); REG_HLE("sceNetAccept", n_accept);
    REG_HLE("sceNetSend", n_send); REG_HLE("sceNetSendto", n_sendto); REG_HLE("sceNetRecv", n_recv);
    REG_HLE("sceNetRecvfrom", n_recvfrom); REG_HLE("sceNetSendmsg", n_sendmsg); REG_HLE("sceNetRecvmsg", n_recvmsg);
    REG_HLE("sceNetGetsockname", n_getsockname); REG_HLE("sceNetGetpeername", n_getpeername);
    REG_HLE("sceNetSetsockopt", n_setsockopt); REG_HLE("sceNetGetsockopt", n_getsockopt);
    REG_HLE("sceNetShutdown", n_shutdown); REG_HLE("sceNetSocketAbort", n_socket_abort);
    REG_HLE("sceNetInetNtop", n_inet_ntop); REG_HLE("sceNetGetMemoryPoolStats", n_get_memory_pool_stats);
    REG_HLE("sceNetGetSockInfo", n_get_sock_info);
    REG_HLE("sceNetResolverStartNtoa", n_resolver_ntoa); REG_HLE("sceNetResolverStartAton", n_resolver_aton);
    REG_HLE("sceNetEpollCreate", n_epoll_create); REG_HLE("sceNetEpollControl", n_epoll_control);
    REG_HLE("sceNetEpollWait", n_epoll_wait); REG_HLE("sceNetEpollDestroy", n_epoll_destroy);
    REG_HLE("sceNetEpollAbort", n_epoll_abort);
    (void)n_shutdown_net;
    // NetCtl
    REG_HLE("sceNetCtlRegisterCallback", c_register); REG_HLE("sceNetCtlRegisterCallbackForNpToolkit", c_register_np);
    REG_HLE("sceNetCtlUnregisterCallback", c_unregister); REG_HLE("sceNetCtlUnregisterCallbackForNpToolkit", c_unregister_np);
    REG_HLE("sceNetCtlCheckCallback", c_check); REG_HLE("sceNetCtlCheckCallbackForNpToolkit", c_check);
    REG_HLE("sceNetCtlTerm", c_term); REG_HLE("sceNetCtlGetResult", c_get_result); REG_HLE("sceNetCtlGetNatInfo", c_get_nat_info);
    // HTTP
    REG_HLE("sceHttpCreateTemplate", h_create_template);
    REG_HLE("sceHttpCreateConnection", h_create_connection); REG_HLE("sceHttpCreateConnectionWithURL", h_create_connection_url);
    REG_HLE("sceHttpCreateRequest", h_create_request); REG_HLE("sceHttpCreateRequest2", h_create_request2);
    REG_HLE("sceHttpCreateRequestWithURL", h_create_request_url); REG_HLE("sceHttpCreateRequestWithURL2", h_create_request_url2);
    REG_HLE("sceHttpAddRequestHeader", h_add_header); REG_HLE("sceHttpSetRequestContentLength", h_set_content_length);
    REG_HLE("sceHttpSetConnectTimeOut", h_set_connect_timeout); REG_HLE("sceHttpSetSendTimeOut", h_set_send_timeout);
    REG_HLE("sceHttpSetRecvTimeOut", h_set_recv_timeout);
    REG_HLE("sceHttpSendRequest", h_send_request); REG_HLE("sceHttpGetStatusCode", h_get_status);
    REG_HLE("sceHttpGetResponseContentLength", h_get_content_length); REG_HLE("sceHttpGetAllResponseHeaders", h_get_all_headers);
    REG_HLE("sceHttpReadData", h_read_data);
    for (const char* n : {"sceHttpDeleteRequest", "sceHttpDeleteConnection", "sceHttpDeleteTemplate"}) REG_HLE(n, h_delete);
    for (const char* n : {"sceHttpAbortRequest", "sceHttpCookieFlush", "sceHttpSetAuthEnabled", "sceHttpSetAuthInfoCallback",
                          "sceHttpSetChunkedTransferEnabled", "sceHttpSetNonblock", "sceHttpSetRedirectCallback", "sceHttpDestroyEpoll",
                          "sceHttpsDisableOption", "sceHttpsEnableOption", "sceHttpsLoadCert", "sceHttpsSetSslCallback", "sceHttpsUnloadCert"})
        REG_HLE(n, h_ok);
    REG_HLE("sceHttpGetMemoryPoolStats", h_get_memory_pool_stats);
    REG_HLE("sceHttpCreateEpoll", h_create_epoll); REG_HLE("sceHttpSetEpoll", h_set_epoll);
    REG_HLE("sceHttpUnsetEpoll", h_unset_epoll); REG_HLE("sceHttpWaitRequest", h_wait_request);
    REG_HLE("sceHttpUriEscape", h_uri_escape); REG_HLE("sceHttpUriParse", h_uri_parse);
    // SSL
    REG_HLE("sceSslGetCaCerts", s_get_ca_certs); REG_HLE("sceSslFreeCaCerts", s_free_ca_certs);
    for (const char* n : {"sceSslFreeSslCertName", "sceSslGetIssuerName", "sceSslGetNameEntryCount", "sceSslGetNameEntryInfo",
                          "sceSslGetSerialNumber", "sceSslGetSubjectName"})
        REG_HLE(n, s_no_cert);
    REG_HLE("sceSslGetMemoryPoolStats", s_get_memory_pool_stats);
#else
    (void)mgr;
#endif
}

} // namespace Kernel
