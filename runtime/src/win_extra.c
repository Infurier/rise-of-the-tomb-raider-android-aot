/*
 * win_extra.c - the rest of the Win32 surface Unity 2022 + IL2CPP reach outside windowing/graphics:
 * Winsock (no network: every socket call fails cleanly, byte-order helpers work), crypto-grade
 * random numbers, the COM basics, known folders, a small file-backed registry (Unity keeps
 * PlayerPrefs in HKCU\Software\<company>\<product>), and kernel32 queries.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void fill_random(void *p, size_t n)
{
    uint8_t *b = p;
    while (n) {
        ssize_t r = getrandom(b, n, 0);
        if (r <= 0) { for (size_t i = 0; i < n; i++) b[i] = (uint8_t)rand(); return; }
        b += r; n -= (size_t)r;
    }
}

/* ------------------------------------------------------------------ Winsock (loopback-capable POSIX bridge for libcurl wakeup socketpair) */
static __thread int t_wsa_err;
#define WSAENETDOWN 10050
#define SOCKET_ERROR 0xFFFFFFFFull
static int errno_to_wsa(int e)
{
    switch (e) {
    case 0: return 0;
    case EAGAIN: return 10035;          /* WSAEWOULDBLOCK */
    case EINPROGRESS: return 10035;
    case EALREADY: return 10037;
    case EBADF: return 10038;           /* WSAENOTSOCK */
    case EMSGSIZE: return 10040;
    case EPROTONOSUPPORT: return 10043;
    case EOPNOTSUPP: return 10045;
    case EAFNOSUPPORT: return 10047;
    case EADDRINUSE: return 10048;
    case EADDRNOTAVAIL: return 10049;
    case ENETUNREACH: return 10051;
    case ECONNRESET: return 10054;
    case EISCONN: return 10056;
    case ENOTCONN: return 10057;
    case ETIMEDOUT: return 10060;
    case ECONNREFUSED: return 10061;
    case EINVAL: return 10022;
    case EINTR: return 10004;           /* WSAEINTR */
    case EACCES: return 10013;          /* WSAEACCES (e.g. no INTERNET permission) */
    case EPERM: return 10013;
    case EFAULT: return 10014;
    case EMFILE: return 10024;          /* WSAEMFILE */
    case ENFILE: return 10024;
    case EDESTADDRREQ: return 10039;
    case EPROTOTYPE: return 10041;
    case ENOPROTOOPT: return 10042;
    case ESOCKTNOSUPPORT: return 10044;
    case EPFNOSUPPORT: return 10046;
    case ENETDOWN: return 10050;
    case ENETRESET: return 10052;
    case ECONNABORTED: return 10053;
    case EPIPE: return 10053;
    case ENOBUFS: return 10055;         /* WSAENOBUFS */
    case ENOMEM: return 10055;
    case ESHUTDOWN: return 10058;
    case ETOOMANYREFS: return 10059;
    case ELOOP: return 10062;
    case ENAMETOOLONG: return 10063;
    case EHOSTDOWN: return 10064;
    case EHOSTUNREACH: return 10065;
    case ENOTEMPTY: return 10066;
    default: return WSAENETDOWN;
    }
}
static int win_af_to_posix(int af)
{
    if (af == 2) return AF_INET;
    if (af == 23) return AF_INET6;
    if (af == 1) return AF_UNIX;
    return af;
}
static int posix_af_to_win(int af)
{
    if (af == AF_INET) return 2;
    if (af == AF_INET6) return 23;
    return af;
}
static int sockaddr_win_to_posix(const uint8_t *src, int len, struct sockaddr_storage *dst, socklen_t *outlen)
{
    if (!src || len < 2) return -1;
    memset(dst, 0, sizeof *dst);
    uint16_t fam; memcpy(&fam, src, 2);
    if (fam == 2 && len >= (int)sizeof(struct sockaddr_in)) {
        struct sockaddr_in *in = (struct sockaddr_in *)dst;
        memcpy(in, src, sizeof *in);
        in->sin_family = AF_INET;
        *outlen = sizeof *in;
        return 0;
    }
    if (fam == 23 && len >= (int)sizeof(struct sockaddr_in6)) {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)dst;
        memcpy(in6, src, sizeof *in6);
        in6->sin6_family = AF_INET6;
        *outlen = sizeof *in6;
        return 0;
    }
    return -1;
}
static void sockaddr_posix_to_win(const struct sockaddr_storage *src, socklen_t len, uint8_t *dst, uint64_t len_ptr)
{
    if (!dst || !len_ptr) return;
    int cap = (int)rd32(len_ptr);
    int n = (int)len < cap ? (int)len : cap;
    if (n > 0) memcpy(dst, src, (size_t)n);
    if (n >= 2) {
        uint16_t wf = (uint16_t)posix_af_to_win(src->ss_family);
        memcpy(dst, &wf, 2);
    }
    wr32(len_ptr, (uint32_t)len);
}
static int is_loopback_addr(const struct sockaddr_storage *ss)
{
    if (ss->ss_family == AF_INET) {
        uint32_t a = ntohl(((const struct sockaddr_in *)ss)->sin_addr.s_addr);
        return (a >> 24) == 127 || a == 0;
    }
    if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)ss;
        return IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr) || IN6_IS_ADDR_UNSPECIFIED(&in6->sin6_addr);
    }
    return 0;
}
static void WSAStartup_(CPU *c)
{
    uint8_t *d = AP(1);
    if (d) {
        memset(d, 0, 408);
        uint16_t v = 0x0202; memcpy(d, &v, 2); memcpy(d + 2, &v, 2);
        strcpy((char *)d + 16, "WinSock 2.0");      /* x64 WSADATA: szDescription after the shorts/ptr */
    }
    RET(0);
}
static void WSACleanup_(CPU *c) { RET(0); }
static void socket_(CPU *c)
{
    int af = win_af_to_posix(AI(0)), ty = AI(1), proto = AI(2);
    int fd = socket(af, ty | SOCK_CLOEXEC, proto);
    if (fd < 0) {
        int e = errno;
        t_wsa_err = errno_to_wsa(e);
        w64_log("[wsa] socket(af=%d type=%d proto=%d) failed errno=%d -> WSA %d", AI(0), ty, proto, e, t_wsa_err);
        RET(~0ull);
    }
    t_wsa_err = 0;
    RET((uint64_t)(unsigned)fd);
}
static void closesocket_(CPU *c)
{
    int fd = (int)A(0);
    if (fd < 0) { t_wsa_err = 10038; RET(SOCKET_ERROR); }
    if (close(fd) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    RET(0);
}
static void bind_(CPU *c)
{
    struct sockaddr_storage ss; socklen_t sl = 0;
    if (sockaddr_win_to_posix(AP(1), AI(2), &ss, &sl) < 0) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
    if (bind((int)A(0), (struct sockaddr *)&ss, sl) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    RET(0);
}
static void listen_(CPU *c)
{
    if (listen((int)A(0), AI(1)) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    RET(0);
}
static void accept_(CPU *c)
{
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    int fd = accept((int)A(0), A(1) ? (struct sockaddr *)&ss : NULL, A(2) ? &sl : NULL);
    if (fd < 0) { t_wsa_err = errno_to_wsa(errno); RET(~0ull); }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (A(1) && A(2)) sockaddr_posix_to_win(&ss, sl, AP(1), A(2));
    RET((uint64_t)(unsigned)fd);
}
static void connect_(CPU *c)
{
    struct sockaddr_storage ss; socklen_t sl = 0;
    if (sockaddr_win_to_posix(AP(1), AI(2), &ss, &sl) < 0) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
    if (!is_loopback_addr(&ss)) { t_wsa_err = 10061 /* WSAECONNREFUSED */; RET(SOCKET_ERROR); }
    if (connect((int)A(0), (struct sockaddr *)&ss, sl) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    RET(0);
}
static void getsockname_(CPU *c)
{
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    if (getsockname((int)A(0), (struct sockaddr *)&ss, &sl) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    sockaddr_posix_to_win(&ss, sl, AP(1), A(2));
    RET(0);
}
static void getpeername_(CPU *c)
{
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    if (getpeername((int)A(0), (struct sockaddr *)&ss, &sl) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    sockaddr_posix_to_win(&ss, sl, AP(1), A(2));
    RET(0);
}
static int map_sockopt(int wlvl, int wopt, int *plvl, int *popt)
{
    if (wlvl == 0xFFFF) { /* SOL_SOCKET (Windows value) */
        *plvl = SOL_SOCKET;
        switch (wopt) {
        case 0x0001: *popt = SO_DEBUG; return 0;
        case 0x0002: *popt = SO_ACCEPTCONN; return 0;
        case 0x0004: *popt = SO_REUSEADDR; return 0;
        case 0x0008: *popt = SO_KEEPALIVE; return 0;
        case 0x0010: *popt = SO_DONTROUTE; return 0;
        case 0x0020: *popt = SO_BROADCAST; return 0;
        case 0x0080: *popt = SO_LINGER; return 0;
        case 0x0100: *popt = SO_OOBINLINE; return 0;
        case 0x1001: *popt = SO_SNDBUF; return 0;
        case 0x1002: *popt = SO_RCVBUF; return 0;
        case 0x1003: *popt = SO_SNDLOWAT; return 0;
        case 0x1004: *popt = SO_RCVLOWAT; return 0;
        case 0x1007: *popt = SO_ERROR; return 0;
        case 0x1008: *popt = SO_TYPE; return 0;
        default: return -1;
        }
    }
    if (wlvl == IPPROTO_TCP) {
        *plvl = IPPROTO_TCP;
        switch (wopt) {
        case 1: *popt = TCP_NODELAY; return 0;
#ifdef TCP_MAXSEG
        case 4: *popt = TCP_MAXSEG; return 0;
#endif
#ifdef TCP_KEEPCNT
        case 16: *popt = TCP_KEEPCNT; return 0;
#endif
#ifdef TCP_KEEPIDLE
        case 17: *popt = TCP_KEEPIDLE; return 0;
#endif
#ifdef TCP_KEEPINTVL
        case 18: *popt = TCP_KEEPINTVL; return 0;
#endif
        default: return -1;
        }
    }
    if (wlvl == IPPROTO_IP) {
        *plvl = IPPROTO_IP;
        switch (wopt) {
        case 2: *popt = IP_HDRINCL; return 0;
        case 3: *popt = IP_TOS; return 0;
        case 4: *popt = IP_TTL; return 0;
        case 9: *popt = IP_MULTICAST_IF; return 0;
        case 10: *popt = IP_MULTICAST_TTL; return 0;
        case 11: *popt = IP_MULTICAST_LOOP; return 0;
        case 12: *popt = IP_ADD_MEMBERSHIP; return 0;
        case 13: *popt = IP_DROP_MEMBERSHIP; return 0;
#ifdef IP_PKTINFO
        case 19: *popt = IP_PKTINFO; return 0;
#endif
        default: return -1;
        }
    }
    if (wlvl == IPPROTO_IPV6) {
        *plvl = IPPROTO_IPV6;
        switch (wopt) {
        case 4: *popt = IPV6_UNICAST_HOPS; return 0;
        case 9: *popt = IPV6_MULTICAST_IF; return 0;
        case 10: *popt = IPV6_MULTICAST_HOPS; return 0;
        case 11: *popt = IPV6_MULTICAST_LOOP; return 0;
        case 12: *popt = IPV6_ADD_MEMBERSHIP; return 0;
        case 13: *popt = IPV6_DROP_MEMBERSHIP; return 0;
#ifdef IPV6_RECVPKTINFO
        case 19: *popt = IPV6_RECVPKTINFO; return 0;
#endif
        case 27: *popt = IPV6_V6ONLY; return 0;
        default: return -1;
        }
    }
    return -1;
}
/* WSAPROTOCOL_INFOA/W for SO_PROTOCOL_INFOA (0x2004) / SO_PROTOCOL_INFOW (0x2005).
 * libuv's uv__winsock_init() queries this on a fresh AF_INET and AF_INET6 socket and
 * treats any failure as fatal (uv_fatal_error "getsockopt", WSAENOPROTOOPT 10042 when
 * unmapped); it only reads dwServiceFlags1 & XP1_IFS_HANDLES (0x20000). We report
 * non-IFS handles so libuv uses the overlapped WSARecv/WSASend path we implement,
 * not ReadFile/WriteFile on sockets. */
static int fill_protocol_info(int fd, uint8_t *buf, int cap, int wide)
{
    int need = wide ? 628 : 372;
    if (!buf || cap < need) { t_wsa_err = 10014; return -1; }
    memset(buf, 0, (size_t)need);
    int type = SOCK_STREAM; socklen_t tl = sizeof type;
    getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl);
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    int fam = AF_INET;
    if (getsockname(fd, (struct sockaddr *)&ss, &sl) == 0) fam = ss.ss_family;
    int proto = (type == SOCK_DGRAM) ? IPPROTO_UDP : IPPROTO_TCP;
#ifdef SO_PROTOCOL
    int p = 0; socklen_t pl2 = sizeof p;
    if (getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &p, &pl2) == 0 && p) proto = p;
#endif
    uint32_t *u = (uint32_t *)buf;
    u[0] = 0x00000006;              /* dwServiceFlags1: XP1_GUARANTEED_DELIVERY|XP1_GUARANTEED_ORDER, no XP1_IFS_HANDLES */
    u[4] = 1;                       /* dwProviderFlags: PFL_RECOMMENDED_PROTO_ENTRY */
    u[9] = 1;                       /* dwCatalogEntryId */
    u[10] = 1;                      /* ProtocolChain.ChainLen */
    u[11] = 1;                      /* ProtocolChain.ChainEntries[0] */
    u[18] = 2;                      /* iVersion */
    u[19] = (uint32_t)posix_af_to_win(fam); /* iAddressFamily */
    u[20] = (fam == AF_INET6) ? 28 : 16;    /* iMaxSockAddr */
    u[21] = (fam == AF_INET6) ? 28 : 16;    /* iMinSockAddr */
    u[22] = (uint32_t)type;         /* iSocketType */
    u[23] = (uint32_t)proto;        /* iProtocol */
    u[26] = 0;                      /* iNetworkByteOrder: BIGENDIAN */
    u[28] = 0xFFFFFFFFu;            /* dwMessageSize: no limit */
    const char *name = (fam == AF_INET6) ? "MSAFD Tcpip [TCP/IPv6]" : "MSAFD Tcpip [TCP/IPv4]";
    if (type == SOCK_DGRAM) name = (fam == AF_INET6) ? "MSAFD Tcpip [UDP/IPv6]" : "MSAFD Tcpip [UDP/IPv4]";
    if (wide) {
        uint16_t *w = (uint16_t *)(buf + 116);
        for (int i = 0; name[i]; i++) w[i] = (uint8_t)name[i];
    } else {
        strcpy((char *)buf + 116, name);
    }
    return need;
}
static void setsockopt_(CPU *c)
{
    int pl, po;
    if (map_sockopt(AI(1), AI(2), &pl, &po) < 0) RET(0); /* ignore benign Win-only options */
    if (setsockopt((int)A(0), pl, po, AP(3), (socklen_t)AI(4)) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    RET(0);
}
static void getsockopt_(CPU *c)
{
    int fd = (int)A(0), wlvl = AI(1), wopt = AI(2);
    int cap = A(4) ? (int)rd32(A(4)) : 0;
    if (wlvl == 0xFFFF && (wopt == 0x2004 || wopt == 0x2005)) { /* SO_PROTOCOL_INFOA/W */
        int n = fill_protocol_info(fd, AP(3), cap, wopt == 0x2005);
        if (n < 0) RET(SOCKET_ERROR);
        if (A(4)) wr32(A(4), (uint32_t)n);
        RET(0);
    }
    if (wlvl == 0xFFFF && wopt == 0x2003) { /* SO_MAX_MSG_SIZE */
        if (AP(3) && cap >= 4) wr32(A(3), 0xFFFFFFFFu);
        if (A(4)) wr32(A(4), 4);
        RET(0);
    }
    int pl, po;
    if (map_sockopt(wlvl, wopt, &pl, &po) < 0) {
        /* Unknown/Win-only option: report a zero int instead of WSAENOPROTOOPT.
         * libuv treats getsockopt failure during init as fatal, and other callers
         * (curl, EOS) probe options we do not model; zero is the benign answer. */
        w64_log("[wsa] getsockopt(fd=%d level=%d opt=0x%x) unmapped -> 0", fd, wlvl, wopt);
        if (AP(3) && cap >= 4) wr32(A(3), 0);
        if (A(4)) wr32(A(4), 4);
        RET(0);
    }
    socklen_t sl = (socklen_t)cap;
    if (getsockopt(fd, pl, po, AP(3), &sl) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    if (A(4)) wr32(A(4), (uint32_t)sl);
    RET(0);
}
static void ioctlsocket_(CPU *c)
{
    int fd = (int)A(0); uint32_t cmd = AU(1);
    if (cmd == 0x8004667Eu && A(2)) { /* FIONBIO */
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
        uint32_t nb = rd32(A(2));
        if (fcntl(fd, F_SETFL, nb ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
        RET(0);
    }
    RET(0);
}
static void send_(CPU *c)
{
    ssize_t r = send((int)A(0), AP(1), (size_t)AI(2), AI(3) | MSG_NOSIGNAL);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    RET((uint64_t)r);
}
static void recv_(CPU *c)
{
    ssize_t r = recv((int)A(0), AP(1), (size_t)AI(2), AI(3));
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    RET((uint64_t)r);
}
static void sendto_(CPU *c)
{
    struct sockaddr_storage ss; socklen_t sl = 0;
    struct sockaddr *sa = NULL;
    if (A(4) && AI(5) > 0) {
        if (sockaddr_win_to_posix(AP(4), AI(5), &ss, &sl) < 0 || !is_loopback_addr(&ss)) { t_wsa_err = 10061; RET(SOCKET_ERROR); }
        sa = (struct sockaddr *)&ss;
    }
    ssize_t r = sendto((int)A(0), AP(1), (size_t)AI(2), AI(3) | MSG_NOSIGNAL, sa, sl);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    RET((uint64_t)r);
}
static void recvfrom_(CPU *c)
{
    struct sockaddr_storage ss; socklen_t sl = sizeof ss;
    ssize_t r = recvfrom((int)A(0), AP(1), (size_t)AI(2), AI(3), A(4) ? (struct sockaddr *)&ss : NULL, A(5) ? &sl : NULL);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    if (A(4) && A(5)) sockaddr_posix_to_win(&ss, sl, AP(4), A(5));
    RET((uint64_t)r);
}
static void shutdown_(CPU *c)
{
    if (shutdown((int)A(0), AI(1)) < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    RET(0);
}
static int wfd_to_pfd(uint64_t wset, fd_set *pset, int *maxfd)
{
    if (!wset) return 0;
    FD_ZERO(pset);
    uint32_t cnt = rd32(wset);
    if (cnt > 64) cnt = 64;
    for (uint32_t i = 0; i < cnt; i++) {
        int fd = (int)rd64(wset + 8 + i * 8);
        if (fd >= 0 && fd < FD_SETSIZE) { FD_SET(fd, pset); if (fd > *maxfd) *maxfd = fd; }
    }
    return 1;
}
static void pfd_to_wfd(uint64_t wset, const fd_set *pset)
{
    if (!wset) return;
    uint32_t cnt = rd32(wset), out = 0;
    if (cnt > 64) cnt = 64;
    uint64_t kept[64];
    for (uint32_t i = 0; i < cnt; i++) {
        uint64_t s = rd64(wset + 8 + i * 8);
        int fd = (int)s;
        if (fd >= 0 && fd < FD_SETSIZE && FD_ISSET(fd, pset)) kept[out++] = s;
    }
    wr32(wset, out);
    for (uint32_t i = 0; i < out; i++) wr64(wset + 8 + i * 8, kept[i]);
}
static void select_(CPU *c)
{
    fd_set rf, wf, ef; int maxfd = -1;
    int hr = wfd_to_pfd(A(1), &rf, &maxfd);
    int hw = wfd_to_pfd(A(2), &wf, &maxfd);
    int he = wfd_to_pfd(A(3), &ef, &maxfd);
    struct timeval tv, *ptv = NULL;
    if (A(4)) { tv.tv_sec = (int32_t)rd32(A(4)); tv.tv_usec = (int32_t)rd32(A(4) + 4); ptv = &tv; }
    int r = select(maxfd + 1, hr ? &rf : NULL, hw ? &wf : NULL, he ? &ef : NULL, ptv);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    if (hr) pfd_to_wfd(A(1), &rf);
    if (hw) pfd_to_wfd(A(2), &wf);
    if (he) pfd_to_wfd(A(3), &ef);
    RET((uint64_t)r);
}
static void WSAPoll_(CPU *c)
{
    uint64_t arr = A(0); uint32_t n = AU(1); int timeout = AI(2);
    if (!arr || !n) RET(0);
    if (n > 256) n = 256;
    struct pollfd pf[256];
    for (uint32_t i = 0; i < n; i++) {
        pf[i].fd = (int)rd64(arr + i * 16);
        int16_t we = (int16_t)rd16(arr + i * 16 + 8);
        short pe = 0;
        if (we & 0x0300) pe |= POLLIN;
        if (we & 0x0010) pe |= POLLOUT;
        if (we & 0x0400) pe |= POLLPRI;
        pf[i].events = pe;
        pf[i].revents = 0;
    }
    int r = poll(pf, n, timeout);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    for (uint32_t i = 0; i < n; i++) {
        int16_t wr = 0;
        if (pf[i].revents & POLLIN) wr |= 0x0100;
        if (pf[i].revents & POLLOUT) wr |= 0x0010;
        if (pf[i].revents & POLLERR) wr |= 0x0001;
        if (pf[i].revents & POLLHUP) wr |= 0x0002;
        if (pf[i].revents & POLLNVAL) wr |= 0x0004;
        wr16(arr + i * 16 + 10, (uint16_t)wr);
    }
    RET((uint64_t)r);
}

/* ---- overlapped-style Winsock (libuv): synchronous completion is legal Winsock
 * behaviour (return 0/TRUE, signal the overlapped event, post to the IOCP the
 * socket was associated with), and avoids WSA_IO_PENDING completions nobody
 * would ever deliver. ---- */
static void wsa_complete_ov(CPU *c, uint64_t sock, uint32_t bytes, uint64_t ov)
{
    (void)c;
    if (!ov) return;
    wr64(ov, 0);                          /* Internal = STATUS_SUCCESS */
    wr64(ov + 8, bytes);                  /* InternalHigh = bytes transferred */
    uint64_t ev = rd64(ov + 24);          /* hEvent; low bit suppresses signaling */
    if (ev && !(ev & 1)) w64_signal_event(ev);
    w64_iocp_post_for_handle(sock, bytes, ov);
}
static int wsa_bufs_iov(uint64_t bufs, uint32_t count, struct iovec *iov, int cap)
{
    if (!bufs || !count || count > (uint32_t)cap) return -1;
    for (uint32_t i = 0; i < count; i++) {
        iov[i].iov_len = rd32(bufs + 16ull * i);
        iov[i].iov_base = (void *)(uintptr_t)rd64(bufs + 16ull * i + 8);
    }
    return (int)count;
}
static void WSARecv_(CPU *c)
{   /* (s, bufs, count, &bytes, &flags, overlapped, routine) */
    struct iovec iov[64];
    int n = wsa_bufs_iov(A(1), AU(2), iov, 64);
    if (n < 0) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
    uint32_t flags = A(4) ? rd32(A(4)) : 0;
    int pflags = 0;
    if (flags & 0x0001) pflags |= MSG_OOB;
    if (flags & 0x0002) pflags |= MSG_PEEK;
    struct msghdr mh; memset(&mh, 0, sizeof mh);
    mh.msg_iov = iov; mh.msg_iovlen = n;
    ssize_t r = recvmsg((int)A(0), &mh, pflags);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    if (A(3)) wr32(A(3), (uint32_t)r);
    if (A(4)) wr32(A(4), flags & 0x0003);
    wsa_complete_ov(c, A(0), (uint32_t)r, A(5));
    RET(0);
}
static void WSASend_(CPU *c)
{   /* (s, bufs, count, &bytes, flags, overlapped, routine) */
    struct iovec iov[64];
    int n = wsa_bufs_iov(A(1), AU(2), iov, 64);
    if (n < 0) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
    struct msghdr mh; memset(&mh, 0, sizeof mh);
    mh.msg_iov = iov; mh.msg_iovlen = n;
    ssize_t r = sendmsg((int)A(0), &mh, MSG_NOSIGNAL);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    if (A(3)) wr32(A(3), (uint32_t)r);
    wsa_complete_ov(c, A(0), (uint32_t)r, A(5));
    RET(0);
}
static void WSASendTo_(CPU *c)
{   /* (s, bufs, count, &bytes, flags, to, tolen, overlapped, routine) */
    struct iovec iov[64];
    int n = wsa_bufs_iov(A(1), AU(2), iov, 64);
    if (n < 0) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
    struct sockaddr_storage ss; socklen_t sl = 0;
    struct msghdr mh; memset(&mh, 0, sizeof mh);
    mh.msg_iov = iov; mh.msg_iovlen = n;
    if (A(5) && AI(6) > 0) {
        if (sockaddr_win_to_posix(AP(5), AI(6), &ss, &sl) < 0 || !is_loopback_addr(&ss)) { t_wsa_err = 10061; RET(SOCKET_ERROR); }
        mh.msg_name = &ss; mh.msg_namelen = sl;
    }
    ssize_t r = sendmsg((int)A(0), &mh, MSG_NOSIGNAL);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    if (A(3)) wr32(A(3), (uint32_t)r);
    wsa_complete_ov(c, A(0), (uint32_t)r, A(7));
    RET(0);
}
static void WSASendDisconnect_(CPU *c)
{
    shutdown((int)A(0), SHUT_WR);
    RET(0);
}
/* WSAEventSelect association table: fd -> event + FD_* mask. Events are real
 * H_EVENT handles (k32_sync.c); readiness is sampled with poll() in
 * WSAEnumNetworkEvents, which is how libuv drives connect/accept. */
static struct { int fd; uint64_t ev; int32_t mask; } g_wsa_ev[64];
static pthread_mutex_t g_wsa_ev_mu = PTHREAD_MUTEX_INITIALIZER;
static void WSAEventSelect_(CPU *c)
{   /* (s, event, FD_* mask); nonzero mask also makes the socket nonblocking */
    int fd = (int)A(0);
    pthread_mutex_lock(&g_wsa_ev_mu);
    int slot = -1;
    for (int i = 0; i < 64; i++) {
        if (g_wsa_ev[i].fd == fd && g_wsa_ev[i].mask) { slot = i; break; }
        if (slot < 0 && !g_wsa_ev[i].mask) slot = i;
    }
    if (slot >= 0) { g_wsa_ev[slot].fd = fd; g_wsa_ev[slot].ev = A(1); g_wsa_ev[slot].mask = AI(2); }
    pthread_mutex_unlock(&g_wsa_ev_mu);
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, AI(2) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
    RET(0);
}
static void WSAEnumNetworkEvents_(CPU *c)
{   /* (s, event, WSANETWORKEVENTS*) */
    int fd = (int)A(0);
    int32_t mask = 0x3F;
    pthread_mutex_lock(&g_wsa_ev_mu);
    for (int i = 0; i < 64; i++)
        if (g_wsa_ev[i].fd == fd && g_wsa_ev[i].mask) { mask = g_wsa_ev[i].mask; break; }
    pthread_mutex_unlock(&g_wsa_ev_mu);
    struct pollfd pf = { fd, POLLIN | POLLOUT | POLLPRI, 0 };
    poll(&pf, 1, 0);
    int listening = 0; socklen_t ll = sizeof listening;
    getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &ll);
    int32_t ev = 0;
    if (pf.revents & POLLIN) ev |= listening ? 0x08 /* FD_ACCEPT */ : 0x01 /* FD_READ */;
    if (pf.revents & POLLOUT) ev |= 0x02 | 0x10;    /* FD_WRITE | FD_CONNECT */
    if (pf.revents & POLLPRI) ev |= 0x04;           /* FD_OOB */
    if (pf.revents & (POLLHUP | POLLERR | POLLNVAL)) ev |= 0x20;  /* FD_CLOSE */
    ev &= mask;
    if (A(2)) {
        wr32(A(2), (uint32_t)ev);
        for (int i = 0; i < 10; i++) wr32(A(2) + 4 + 4ull * i, 0);  /* iErrorCode[] */
    }
    if (A(1)) {  /* WSAEnumNetworkEvents resets the event */
        uint64_t fn = w64_hostfn_named("KERNEL32.dll", "ResetEvent");
        if (fn) w64_call(c, fn, 1, A(1));
    }
    RET(0);
}
/* ---- mswsock extension functions (synchronous) ---- */
static int wsa_send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t r = send(fd, p, len, MSG_NOSIGNAL);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        p += r; len -= (size_t)r;
    }
    return 0;
}
static void AcceptEx_(CPU *c)
{   /* (listen, accept, outbuf, recvLen, localLen, remoteLen, &bytes, overlapped) -> BOOL */
    struct sockaddr_storage remote; socklen_t rl = sizeof remote;
    int fd = accept((int)A(0), (struct sockaddr *)&remote, &rl);
    if (fd < 0) { t_wsa_err = errno_to_wsa(errno); RET(0); }
    int afd = (int)A(1);
    if (afd >= 0 && afd != fd) { dup2(fd, afd); close(fd); fd = afd; }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    uint32_t recv_len = AU(3), local_len = AU(4), remote_len = AU(5);
    uint32_t got = 0;
    if (A(2) && recv_len) {
        ssize_t r = recv(fd, AP(2), recv_len, 0);
        if (r > 0) got = (uint32_t)r;
    }
    if (A(2) && local_len) {
        struct sockaddr_storage local; socklen_t ll2 = sizeof local;
        memset(AP(2) + recv_len, 0, local_len);
        if (getsockname(fd, (struct sockaddr *)&local, &ll2) == 0) {
            uint64_t lp = A(2) + recv_len;
            uint16_t wf = (uint16_t)posix_af_to_win(local.ss_family);
            socklen_t n = ll2 > local_len ? local_len : ll2;
            memcpy((void *)(uintptr_t)lp, &local, n);
            memcpy((void *)(uintptr_t)lp, &wf, 2);
        }
    }
    if (A(2) && remote_len) {
        uint64_t rp = A(2) + recv_len + local_len;
        memset((void *)(uintptr_t)rp, 0, remote_len);
        uint16_t wf = (uint16_t)posix_af_to_win(remote.ss_family);
        socklen_t n = rl > remote_len ? remote_len : rl;
        memcpy((void *)(uintptr_t)rp, &remote, n);
        memcpy((void *)(uintptr_t)rp, &wf, 2);
    }
    if (A(6)) wr32(A(6), got);
    wsa_complete_ov(c, A(0), got, A(7));
    RET(1);
}
static void GetAcceptExSockaddrs_(CPU *c)
{   /* (buf, recvLen, localLen, remoteLen, &local, &localLenOut, &remote, &remoteLenOut) */
    uint32_t recv_len = AU(1), local_len = AU(2), remote_len = AU(3);
    if (A(4)) wr64(A(4), A(0) + recv_len);
    if (A(5)) wr32(A(5), local_len >= 16 ? 16 : local_len);
    if (A(6)) wr64(A(6), A(0) + recv_len + local_len);
    if (A(7)) wr32(A(7), remote_len >= 16 ? 16 : remote_len);
    RETV();
}
static void ConnectEx_(CPU *c)
{   /* (s, addr, len, sendbuf, sendlen, &sent, overlapped) -> BOOL; socket must be bound */
    struct sockaddr_storage ss; socklen_t sl = 0;
    if (sockaddr_win_to_posix(AP(1), AI(2), &ss, &sl) < 0) { t_wsa_err = 10022; RET(0); }
    if (!is_loopback_addr(&ss)) { t_wsa_err = 10061; RET(0); }
    int fd = (int)A(0);
    struct sockaddr_storage bound; socklen_t bl = sizeof bound;
    if (getsockname(fd, (struct sockaddr *)&bound, &bl) == 0 && bound.ss_family == AF_UNSPEC) {
        struct sockaddr_storage any; memset(&any, 0, sizeof any);
        any.ss_family = ss.ss_family;
        bind(fd, (struct sockaddr *)&any, ss.ss_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
    }
    if (connect(fd, (struct sockaddr *)&ss, sl) < 0) {
        if (errno == EINPROGRESS) {
            struct pollfd pf = { fd, POLLOUT, 0 };
            if (poll(&pf, 1, 5000) <= 0) { t_wsa_err = 10060; RET(0); }
            int err = 0; socklen_t el = sizeof err;
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
            if (err) { t_wsa_err = errno_to_wsa(err); RET(0); }
        } else { t_wsa_err = errno_to_wsa(errno); RET(0); }
    }
    uint32_t sent = 0;
    if (A(3) && AU(4)) {
        if (wsa_send_all(fd, AP(3), AU(4)) < 0) { t_wsa_err = errno_to_wsa(errno); RET(0); }
        sent = AU(4);
    }
    if (A(5)) wr32(A(5), sent);
    wsa_complete_ov(c, A(0), sent, A(6));
    RET(1);
}
static void DisconnectEx_(CPU *c)
{   /* (s, overlapped, flags, reserved) -> BOOL */
    shutdown((int)A(0), SHUT_RDWR);
    wsa_complete_ov(c, A(0), 0, A(1));
    RET(1);
}
static int wsa_send_file_range(CPU *c, int fd, uint64_t file, uint32_t total)
{   /* stream `total` bytes (0 = to EOF) from a guest file handle via ReadFile */
    uint64_t fn = w64_hostfn_named("KERNEL32.dll", "ReadFile");
    if (!fn) return -1;
    uint8_t *buf = malloc(65536);
    if (!buf) return -1;
    uint32_t done = 0;
    int rc = 0;
    for (;;) {
        uint32_t want = 65536;
        if (total && total - done < want) want = total - done;
        if (!want) break;
        uint32_t got = 0;
        uint64_t ok = w64_call(c, fn, 5, file, (uint64_t)(uintptr_t)buf, want,
                               (uint64_t)(uintptr_t)&got, 0);
        if (!ok || !got) break;
        if (wsa_send_all(fd, buf, got) < 0) { rc = -1; break; }
        done += got;
        if (got < want) break;
    }
    free(buf);
    return rc;
}
static void TransmitFile_(CPU *c)
{   /* (s, file, bytesToWrite, bytesPerSend, overlapped, buffers, flags) -> BOOL */
    int fd = (int)A(0);
    uint64_t bufs = A(5);
    if (bufs && rd64(bufs) && rd32(bufs + 8))          /* Head */
        if (wsa_send_all(fd, (void *)(uintptr_t)rd64(bufs), rd32(bufs + 8)) < 0) { t_wsa_err = errno_to_wsa(errno); RET(0); }
    if (A(1) && A(1) != ~0ull)
        if (wsa_send_file_range(c, fd, A(1), AU(2)) < 0) { t_wsa_err = errno_to_wsa(errno); RET(0); }
    if (bufs && rd64(bufs + 16) && rd32(bufs + 24))    /* Tail */
        if (wsa_send_all(fd, (void *)(uintptr_t)rd64(bufs + 16), rd32(bufs + 24)) < 0) { t_wsa_err = errno_to_wsa(errno); RET(0); }
    wsa_complete_ov(c, A(0), 0, A(4));
    RET(1);
}
static void TransmitPackets_(CPU *c)
{   /* (s, elements, count, sendSize, overlapped, flags) -> BOOL */
    int fd = (int)A(0);
    for (uint32_t i = 0; i < AU(2); i++) {
        uint64_t el = A(1) + 32ull * i;
        uint32_t flags = rd32(el), len = rd32(el + 4);
        if (flags & 1) {                                /* TP_ELEMENT_MEMORY */
            if (wsa_send_all(fd, (void *)(uintptr_t)rd64(el + 8), len) < 0) { t_wsa_err = errno_to_wsa(errno); RET(0); }
        } else if (flags & 2) {                         /* TP_ELEMENT_FILE */
            if (wsa_send_file_range(c, fd, rd64(el + 16), len) < 0) { t_wsa_err = errno_to_wsa(errno); RET(0); }
        }
    }
    wsa_complete_ov(c, A(0), 0, A(4));
    RET(1);
}
static void WSARecvMsg_(CPU *c)
{   /* (s, WSAMSG*, &bytes, overlapped, routine) */
    uint64_t msg = A(1);
    if (!msg) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
    struct iovec iov[64];
    int n = wsa_bufs_iov(rd64(msg + 16), rd32(msg + 24), iov, 64);
    if (n < 0) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
    struct sockaddr_storage ss;
    struct msghdr mh; memset(&mh, 0, sizeof mh);
    mh.msg_iov = iov; mh.msg_iovlen = n;
    if (rd64(msg)) { mh.msg_name = &ss; mh.msg_namelen = sizeof ss; }
    ssize_t r = recvmsg((int)A(0), &mh, 0);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    if (rd64(msg)) {
        int cap = (int)rd32(msg + 8);
        int m = (int)mh.msg_namelen < cap ? (int)mh.msg_namelen : cap;
        if (m > 0) memcpy((void *)(uintptr_t)rd64(msg), &ss, (size_t)m);
        if (m >= 2) {
            uint16_t wf = (uint16_t)posix_af_to_win(ss.ss_family);
            memcpy((void *)(uintptr_t)rd64(msg), &wf, 2);
        }
        wr32(msg + 8, mh.msg_namelen);
    }
    if (A(2)) wr32(A(2), (uint32_t)r);
    wsa_complete_ov(c, A(0), (uint32_t)r, A(3));
    RET(0);
}
static void WSASendMsg_(CPU *c)
{   /* (s, WSAMSG*, flags, &bytes, overlapped, routine) */
    uint64_t msg = A(1);
    if (!msg) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
    struct iovec iov[64];
    int n = wsa_bufs_iov(rd64(msg + 16), rd32(msg + 24), iov, 64);
    if (n < 0) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
    struct sockaddr_storage ss; socklen_t sl = 0;
    struct msghdr mh; memset(&mh, 0, sizeof mh);
    mh.msg_iov = iov; mh.msg_iovlen = n;
    if (rd64(msg) && rd32(msg + 8) > 0) {
        if (sockaddr_win_to_posix((const uint8_t *)(uintptr_t)rd64(msg), (int)rd32(msg + 8), &ss, &sl) < 0 ||
            !is_loopback_addr(&ss)) { t_wsa_err = 10061; RET(SOCKET_ERROR); }
        mh.msg_name = &ss; mh.msg_namelen = sl;
    }
    ssize_t r = sendmsg((int)A(0), &mh, MSG_NOSIGNAL);
    if (r < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
    if (A(3)) wr32(A(3), (uint32_t)r);
    wsa_complete_ov(c, A(0), (uint32_t)r, A(4));
    RET(0);
}
static void WSAIoctl_(CPU *c)
{   /* (s, code, in, inLen, out, outLen, &bytes, overlapped, routine) */
    uint32_t code = AU(1);
    if (code == 0xC8000006u) {          /* SIO_GET_EXTENSION_FUNCTION_POINTER */
        static const struct { uint8_t guid[16]; const char *name; w64_fn fn; } ext[] = {
            { { 0xf0,0x7d,0x36,0xb5,0xac,0xcb,0xcf,0x11,0x95,0xca,0x00,0x80,0x5f,0x48,0xa1,0x92 }, "TransmitFile", TransmitFile_ },
            { { 0xf1,0x7d,0x36,0xb5,0xac,0xcb,0xcf,0x11,0x95,0xca,0x00,0x80,0x5f,0x48,0xa1,0x92 }, "AcceptEx", AcceptEx_ },
            { { 0xf2,0x7d,0x36,0xb5,0xac,0xcb,0xcf,0x11,0x95,0xca,0x00,0x80,0x5f,0x48,0xa1,0x92 }, "GetAcceptExSockaddrs", GetAcceptExSockaddrs_ },
            { { 0xb9,0x07,0xa2,0x25,0xf3,0xdd,0x60,0x46,0x8e,0xe9,0x76,0xe5,0x8c,0x74,0x06,0x3e }, "ConnectEx", ConnectEx_ },
            { { 0x11,0x2e,0xda,0x7f,0x30,0x86,0x6f,0x43,0xa0,0x31,0xf5,0x36,0xa6,0xee,0xc1,0x57 }, "DisconnectEx", DisconnectEx_ },
            { { 0xa0,0x9d,0x68,0xd9,0x90,0x1f,0xd3,0x11,0x99,0x71,0x00,0xc0,0x4f,0x68,0xc8,0x76 }, "TransmitPackets", TransmitPackets_ },
            { { 0xc8,0xd7,0x89,0xf6,0x1f,0x6f,0x6b,0x43,0x8a,0x53,0xe5,0x41,0x3e,0x35,0x13,0x22 }, "WSARecvMsg", WSARecvMsg_ },
            { { 0x12,0xe7,0x41,0xa4,0x4f,0x75,0xca,0x43,0x84,0xa7,0x0d,0xfe,0xe4,0x4c,0xf6,0x0d }, "WSASendMsg", WSASendMsg_ },
        };
        if (!A(2) || AU(3) < 16 || !A(4) || AU(5) < 8) { t_wsa_err = 10022; RET(SOCKET_ERROR); }
        for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++) {
            if (!memcmp(AP(2), ext[i].guid, 16)) {
                char nm[64];
                snprintf(nm, sizeof nm, "mswsock.dll!%s", ext[i].name);
                wr64(A(4), w64_hostfn(nm, ext[i].fn));
                if (A(6)) wr32(A(6), 8);
                w64_log("[wsa] WSAIoctl extension %s -> host fn", ext[i].name);
                RET(0);
            }
        }
        w64_log("[wsa] WSAIoctl unknown extension GUID %02x%02x%02x%02x-...",
                ((uint8_t *)AP(2))[3], ((uint8_t *)AP(2))[2], ((uint8_t *)AP(2))[1], ((uint8_t *)AP(2))[0]);
        t_wsa_err = 10022;
        RET(SOCKET_ERROR);
    }
    if (code == 0x8004667Eu && A(2)) {  /* FIONBIO via WSAIoctl */
        int fd = (int)A(0), fl = fcntl(fd, F_GETFL, 0);
        if (fl < 0) { t_wsa_err = errno_to_wsa(errno); RET(SOCKET_ERROR); }
        fcntl(fd, F_SETFL, rd32(A(2)) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
        if (A(6)) wr32(A(6), 0);
        RET(0);
    }
    if (code == 0x98000004u) {          /* SIO_KEEPALIVE_VALS: accept, ignore */
        if (A(6)) wr32(A(6), 0);
        RET(0);
    }
    w64_log("[wsa] WSAIoctl code %#x unsupported", code);
    t_wsa_err = 10045;                  /* WSAEOPNOTSUPP */
    RET(SOCKET_ERROR);
}
static void WSAGetLastError_(CPU *c) { RET((uint32_t)t_wsa_err); }
static void WSASetLastError_(CPU *c) { t_wsa_err = AI(0); RETV(); }
static void htonl_(CPU *c) { RET(__builtin_bswap32(AU(0))); }
static void htons_(CPU *c) { RET(__builtin_bswap16((uint16_t)A(0))); }
static void gethostname_(CPU *c) { if (A(0) && AI(1) > 8) strcpy((char *)AP(0), "android"); RET(0); }
static void getaddrinfo_(CPU *c) { if (A(3)) wr64(A(3), 0); RET(11001); }   /* WSAHOST_NOT_FOUND */
static void freeaddrinfo_(CPU *c) { RETV(); }
static void inet_addr_(CPU *c)
{
    if (!A(0)) RET(0xFFFFFFFFu);
    struct in_addr a;
    RET(inet_aton(AS(0), &a) ? (uint32_t)a.s_addr : 0xFFFFFFFFu);
}
static void WSAFDIsSet_(CPU *c)
{
    uint64_t s = A(0), wset = A(1);
    if (!wset) RET(0);
    uint32_t cnt = rd32(wset);
    if (cnt > 64) cnt = 64;
    for (uint32_t i = 0; i < cnt; i++) if (rd64(wset + 8 + i * 8) == s) RET(1);
    RET(0);
}
static void WSACreateEvent_(CPU *c) { RET(0); }

/* ------------------------------------------------------------------ random numbers */
static void CryptAcquireContextW_(CPU *c) { if (A(0)) wr64(A(0), 0xC0FFEE); RET(1); }
static void CryptReleaseContext_(CPU *c) { RET(1); }
static void CryptGenRandom_(CPU *c) { fill_random(AP(2), AU(1)); RET(1); }
static void RtlGenRandom_(CPU *c) { fill_random(AP(0), AU(1)); RET(1); }          /* SystemFunction036 */
static void BCryptGenRandom_(CPU *c) { fill_random(AP(1), AU(2)); RET(0); }       /* STATUS_SUCCESS */

/* ------------------------------------------------------------------ COM basics */
static void CoInitialize_(CPU *c) { RET(0); }
static void CoUninitialize_(CPU *c) { RETV(); }
static void CoTaskMemAlloc_(CPU *c) { RET((uintptr_t)malloc(A(0) ? A(0) : 1)); }
static void CoTaskMemFree_(CPU *c) { free(AP(0)); RETV(); }
static void CoCreateGuid_(CPU *c)
{
    uint8_t *g = AP(0);
    fill_random(g, 16);
    g[7] = (uint8_t)((g[7] & 0x0F) | 0x40);         /* version 4 (Data3 high nibble, little endian) */
    g[8] = (uint8_t)((g[8] & 0x3F) | 0x80);
    RET(0);
}
static void StringFromGUID2_(CPU *c)
{
    const uint8_t *g = AP(0);
    uint32_t d1; uint16_t d2, d3; memcpy(&d1, g, 4); memcpy(&d2, g + 4, 2); memcpy(&d3, g + 6, 2);
    char s[64];
    snprintf(s, sizeof s, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", d1, d2, d3,
             g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    if (AI(2) < 39) RET(0);
    utf8_to_w16(s, (uint16_t *)AP(1), AI(2));
    RET(39);
}
static void IIDFromString_(CPU *c)
{
    if (!A(0) || !A(1)) RET(0x80070057u); /* E_INVALIDARG */
    char *s = w16_to_utf8(AW(0), -1);
    unsigned d1 = 0, d2 = 0, d3 = 0, b[8] = {0};
    int n = s ? sscanf(s, "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}",
                       &d1, &d2, &d3, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]) : 0;
    free(s);
    if (n != 11) { memset(AP(1), 0, 16); RET(0x800401F3u); /* CO_E_IIDSTRING */ }
    uint8_t *g = AP(1);
    uint32_t v1 = d1; uint16_t v2 = (uint16_t)d2, v3 = (uint16_t)d3;
    memcpy(g, &v1, 4); memcpy(g + 4, &v2, 2); memcpy(g + 6, &v3, 2);
    for (int i = 0; i < 8; i++) g[8 + i] = (uint8_t)b[i];
    RET(0);
}
static void PropVariantClear_(CPU *c) { if (A(0)) memset(AP(0), 0, 24); RET(0); }
static void CoNotImpl_(CPU *c) { RET(0x80004001u); }                               /* E_NOTIMPL */

/* ------------------------------------------------------------------ known folders */
static void SHGetKnownFolderPath_(CPU *c)
{
    const uint8_t *g = AP(0);
    uint32_t d1; memcpy(&d1, g, 4);
    const char *p = "C:\\Users\\Player";
    switch (d1) {
    case 0xA520A1A4: p = "C:\\Users\\Player\\AppData\\LocalLow"; break;       /* LocalAppDataLow */
    case 0xF1B32785: p = "C:\\Users\\Player\\AppData\\Local"; break;          /* LocalAppData */
    case 0x3EB685DB: p = "C:\\Users\\Player\\AppData\\Roaming"; break;        /* RoamingAppData */
    case 0xFDD39AD0: p = "C:\\Users\\Player\\Documents"; break;               /* Documents */
    case 0xB4BFCC3A: p = "C:\\Users\\Player\\Desktop"; break;                 /* Desktop */
    case 0x4C5C32FF: p = "C:\\Users\\Player\\Saved Games"; break;             /* SavedGames */
    case 0x33E28130: p = "C:\\Users\\Player\\Pictures"; break;                /* Pictures */
    case 0x18989B1D: p = "C:\\Users\\Player\\Videos"; break;                  /* Videos */
    case 0x4BD8D571: p = "C:\\Users\\Player\\Music"; break;                   /* Music */
    case 0x374DE290: p = "C:\\Users\\Player\\Downloads"; break;               /* Downloads */
    default: w64_log("[shell] SHGetKnownFolderPath %08X -> profile", d1);
    }
    char hp[1200]; w64_host_path(p, hp, sizeof hp);
    for (char *q = hp + strlen(w64_userdir); *q; q++) if (*q == '/') { *q = 0; mkdir(hp, 0777); *q = '/'; }
    mkdir(hp, 0777);
    int n = utf8_to_w16(p, NULL, 0);
    uint16_t *w = malloc((size_t)n * 2);
    utf8_to_w16(p, w, n);
    wr64(A(3), (uint64_t)(uintptr_t)w);
    RET(0);
}

/* ------------------------------------------------------------------ registry */
/* One flat table "key\value" -> (type, data), saved to <userdir>/registry.dat after every change. */
typedef struct { char *key; char *name; uint32_t type, size; uint8_t *data; } regval_t;
static regval_t *g_reg; static int g_nreg, g_capreg;
static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct { char path[512]; } regkey_t;

static void reg_path(char *out) { snprintf(out, 1100, "%s/registry.dat", w64_userdir); }
static void reg_save(void)
{
    char p[1100]; reg_path(p);
    char t[1110]; snprintf(t, sizeof t, "%s.tmp", p);
    FILE *f = fopen(t, "wb");
    if (!f) return;
    for (int i = 0; i < g_nreg; i++) {
        uint32_t kl = (uint32_t)strlen(g_reg[i].key), nl = (uint32_t)strlen(g_reg[i].name);
        fwrite(&kl, 4, 1, f); fwrite(g_reg[i].key, 1, kl, f);
        fwrite(&nl, 4, 1, f); fwrite(g_reg[i].name, 1, nl, f);
        fwrite(&g_reg[i].type, 4, 1, f); fwrite(&g_reg[i].size, 4, 1, f); fwrite(g_reg[i].data, 1, g_reg[i].size, f);
    }
    fclose(f);
    rename(t, p);
}
static void reg_load(void)
{
    static int done;
    if (done) return;
    done = 1;
    char p[1100]; reg_path(p);
    FILE *f = fopen(p, "rb");
    if (!f) return;
    for (;;) {
        uint32_t kl, nl, ty, sz;
        if (fread(&kl, 4, 1, f) != 1 || kl > 4096) break;
        char *k = calloc(1, kl + 1); if (fread(k, 1, kl, f) != kl) break;
        if (fread(&nl, 4, 1, f) != 1 || nl > 4096) break;
        char *n = calloc(1, nl + 1); if (fread(n, 1, nl, f) != nl) break;
        if (fread(&ty, 4, 1, f) != 1 || fread(&sz, 4, 1, f) != 1 || sz > (64u << 20)) break;
        uint8_t *d = malloc(sz ? sz : 1); if (fread(d, 1, sz, f) != sz) break;
        if (g_nreg == g_capreg) { g_capreg = g_capreg ? g_capreg * 2 : 64; g_reg = realloc(g_reg, sizeof *g_reg * (size_t)g_capreg); }
        g_reg[g_nreg++] = (regval_t){ k, n, ty, sz, d };
    }
    fclose(f);
    w64_log("[reg] %d values from %s", g_nreg, p);
}
static const char *root_name(uint64_t h)
{
    switch ((uint32_t)h) {
    case 0x80000000u: return "HKCR"; case 0x80000001u: return "HKCU"; case 0x80000002u: return "HKLM";
    case 0x80000003u: return "HKU";
    }
    return NULL;
}
/* full path of (hkey, subkey), lower-cased for comparisons */
static int key_path(uint64_t h, const char *sub, char *out)
{
    const char *r = root_name(h);
    if (r) snprintf(out, 512, "%s", r);
    else { regkey_t *k = w64_handle_get(h, H_OTHER); if (!k) return -1; snprintf(out, 512, "%s", k->path); }
    if (sub && *sub) { size_t l = strlen(out); snprintf(out + l, 512 - l, "\\%s", sub); }
    for (char *p = out; *p; p++) *p = (char)tolower((unsigned char)*p);
    size_t l = strlen(out); while (l && out[l - 1] == '\\') out[--l] = 0;
    return 0;
}
static uint64_t key_open(const char *path) { regkey_t *k = calloc(1, sizeof *k); snprintf(k->path, sizeof k->path, "%s", path); return w64_handle_new(H_OTHER, k); }
static int key_exists(const char *path)
{
    if (!strcmp(path, "hkcr") || !strcmp(path, "hkcu") || !strcmp(path, "hklm") || !strcmp(path, "hku")) return 1;
    size_t l = strlen(path);
    for (int i = 0; i < g_nreg; i++) if (!strncmp(g_reg[i].key, path, l) && (!g_reg[i].key[l] || g_reg[i].key[l] == '\\')) return 1;
    return 0;
}
static regval_t *val_find(const char *key, const char *name)
{
    for (int i = 0; i < g_nreg; i++) if (!strcmp(g_reg[i].key, key) && !strcasecmp(g_reg[i].name, name)) return &g_reg[i];
    return NULL;
}
static char *wname(uint64_t p) { return p ? w16_to_utf8((const uint16_t *)(uintptr_t)p, -1) : strdup(""); }

/* Empty keys persist as a sentinel entry (a name no guest value can collide
 * with in practice); it is hidden from value enumeration/counts. Without it
 * RegCreateKeyEx on a valueless key vanished, so a later RegOpenKeyEx (or a
 * restart) reported ERROR_FILE_NOT_FOUND for a key the game had created. */
#define REG_KEY_SENTINEL "\001__key__"
const char *w64_getenv(const char *name); /* k32_misc.c: guest environment */
static int reg_is_sentinel(const regval_t *v) { return !strcmp(v->name, REG_KEY_SENTINEL); }
static void reg_append(const char *key, const char *name, uint32_t type, const void *data, uint32_t size)
{
    if (g_nreg == g_capreg) { g_capreg = g_capreg ? g_capreg * 2 : 64; g_reg = realloc(g_reg, sizeof *g_reg * (size_t)g_capreg); }
    regval_t *v = &g_reg[g_nreg++];
    v->key = strdup(key); v->name = strdup(name); v->type = type; v->size = size;
    v->data = malloc(size ? size : 1);
    if (size && data) memcpy(v->data, data, size);
}
/* Caller holds g_reg_mu and has reg_load()ed. Returns 1 if it added the key. */
static int reg_ensure_key(const char *path)
{
    if (val_find(path, REG_KEY_SENTINEL)) return 0;
    reg_append(path, REG_KEY_SENTINEL, 0 /* REG_NONE */, NULL, 0);
    return 1;
}
/* Immediate subkey names of path (lower-cased, as stored), first-seen order.
 * Derived from every stored key below path, so implicit intermediate keys
 * enumerate too. Returns the count stored (capped at max). */
static int reg_subkeys(const char *path, char (*out)[256], int max)
{
    size_t l = strlen(path);
    int n = 0;
    for (int i = 0; i < g_nreg && n < max; i++) {
        const char *k = g_reg[i].key;
        if (strncmp(k, path, l) || k[l] != '\\') continue;
        const char *rest = k + l + 1, *sep = strchr(rest, '\\');
        size_t cl = sep ? (size_t)(sep - rest) : strlen(rest);
        if (!cl || cl >= 256) continue;
        int dup = 0;
        for (int j = 0; j < n; j++) if (strlen(out[j]) == cl && !strncasecmp(out[j], rest, cl)) { dup = 1; break; }
        if (!dup) { memcpy(out[n], rest, cl); out[n][cl] = 0; n++; }
    }
    return n;
}

/* [gfxreg] capped trace of the game's OWN registry key only. The launcher
 * Low/Balanced/High preset seeds an INI with no proven ROTTR consumer, and
 * the 12 registry names purged in core-only are Shadow carryover, so wiring
 * a preset from them would be guessing. This captures the real names,
 * types and values the game itself queries/writes (boot dump + first query
 * per distinct value + every actual write change), so the next build can
 * wire the preset from evidence. Dozens of boot/menu lines, cap 512, no
 * per-frame work: registry calls do not happen in the frame loop. */
#define GFXREG_PREFIX "hkcu\\software\\crystal dynamics\\rise of the tomb raider"
static int gfxreg_is_game(const char *path)
{
    size_t l = strlen(GFXREG_PREFIX);
    return path && !strncmp(path, GFXREG_PREFIX, l) && (!path[l] || path[l] == '\\');
}
static void gfxreg_log(const char *op, const char *path, const char *name,
                       uint32_t type, uint32_t size, const uint8_t *data, int rc)
{
    static unsigned lines;
    static char *seen[512];
    static int nseen;
    if (!gfxreg_is_game(path) || lines >= 512) return;
    char val[96] = "-";
    if (data && size == 4) {
        uint32_t u; memcpy(&u, data, 4);
        snprintf(val, sizeof val, "dword=%d/%u", (int32_t)u, u);
    } else if (data && size) {
        size_t o = 0;
        o += (size_t)snprintf(val + o, sizeof val - o, "hex=");
        for (uint32_t i = 0; i < size && i < 24 && o + 3 < sizeof val; i++)
            o += (size_t)snprintf(val + o, sizeof val - o, "%02x", data[i]);
    }
    char line[900];
    snprintf(line, sizeof line, "[gfxreg] op=%s key=%s name=%s type=%u size=%u %s rc=%d",
             op, path, name ? name : "", type, size, val, rc);
    if (!strcmp(op, "query")) {           /* first distinct result only */
        for (int i = 0; i < nseen; i++) if (!strcmp(seen[i], line)) return;
        if (nseen < 512) seen[nseen++] = strdup(line);
    }
    lines++;
    w64_log_error("%s", line);
    if (lines == 512) w64_log_error("[gfxreg] cap reached, further lines suppressed");
}
void w64_reg_dump_game(const char *phase)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    int n = 0;
    for (int i = 0; i < g_nreg; i++)
        if (gfxreg_is_game(g_reg[i].key) && !reg_is_sentinel(&g_reg[i])) n++;
    w64_log_error("[gfxreg] snapshot phase=%s values=%d", phase, n);
    for (int i = 0; i < g_nreg; i++)
        if (gfxreg_is_game(g_reg[i].key) && !reg_is_sentinel(&g_reg[i]))
            gfxreg_log(phase, g_reg[i].key, g_reg[i].name, g_reg[i].type,
                       g_reg[i].size, g_reg[i].data, 0);
    pthread_mutex_unlock(&g_reg_mu);
}

static void reg_create(CPU *c, int wide, uint64_t h, uint64_t sub, uint64_t out, uint64_t disp)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char *s = wide ? wname(sub) : strdup(sub ? (const char *)(uintptr_t)sub : "");
    char path[512];
    if (key_path(h, s, path)) { free(s); pthread_mutex_unlock(&g_reg_mu); RET(6); }   /* ERROR_INVALID_HANDLE */
    if (!out) { free(s); pthread_mutex_unlock(&g_reg_mu); RET(87); }                 /* ERROR_INVALID_PARAMETER */
    if (disp) wr32(disp, key_exists(path) ? 2 : 1);                                  /* REG_OPENED_EXISTING_KEY / REG_CREATED_NEW_KEY */
    if (reg_ensure_key(path)) reg_save();
    wr64(out, key_open(path));
    free(s);
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void RegCreateKeyExW_(CPU *c) { reg_create(c, 1, A(0), A(1), w64_arg(c, 7), w64_arg(c, 8)); }
static void RegCreateKeyExA_(CPU *c) { reg_create(c, 0, A(0), A(1), w64_arg(c, 7), w64_arg(c, 8)); }
static void RegCreateKeyW_(CPU *c) { reg_create(c, 1, A(0), A(1), A(2), 0); }
static void RegCreateKeyA_(CPU *c) { reg_create(c, 0, A(0), A(1), A(2), 0); }
static void reg_display_log(CPU *c, const char *what, const char *path, const char *name)
{
    static unsigned n;
    if (n >= 80) return;
    const char *hay[2] = { path, name };
    for (int i = 0; i < 2; i++) {
        if (!hay[i]) continue;
        if (strcasestr(hay[i], "display") || strcasestr(hay[i], "video") ||
            strcasestr(hay[i], "4d36e968") || strcasestr(hay[i], "driverdesc") ||
            strcasestr(hay[i], "hardwareid") || strcasestr(hay[i], "class\\{") ||
            strcasestr(hay[i], "control\\class") || strcasestr(hay[i], "enum\\pci")) {
            n++;
            w64_log("[reg] %s path='%s' name='%s' from %#llx", what, path ? path : "(null)",
                    name ? name : "(null)", (unsigned long long)rd64(c->rsp));
            return;
        }
    }
}
static void reg_open(CPU *c, int wide, uint64_t h, uint64_t sub, uint64_t out)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char *s = wide ? wname(sub) : strdup(sub ? (const char *)(uintptr_t)sub : "");
    char path[512];
    int bad = key_path(h, s, path);
    if (!bad) reg_display_log(c, "RegOpenKey", path, NULL);
    free(s);
    if (bad) { if (out) wr64(out, 0); pthread_mutex_unlock(&g_reg_mu); RET(6); }     /* ERROR_INVALID_HANDLE */
    if (!out) { pthread_mutex_unlock(&g_reg_mu); RET(87); }                          /* ERROR_INVALID_PARAMETER */
    /* HKCU\Software\... opens even when empty (Unity reads PlayerPrefs before it ever wrote one) */
    if (!key_exists(path) && strncmp(path, "hkcu\\software", 13)) { wr64(out, 0); pthread_mutex_unlock(&g_reg_mu); RET(2); }
    wr64(out, key_open(path));
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void RegOpenKeyExW_(CPU *c) { reg_open(c, 1, A(0), A(1), A(4)); }
static void RegOpenKeyExA_(CPU *c) { reg_open(c, 0, A(0), A(1), A(4)); }
static void RegOpenKeyW_(CPU *c) { reg_open(c, 1, A(0), A(1), A(2)); }
static void RegOpenKeyA_(CPU *c) { reg_open(c, 0, A(0), A(1), A(2)); }
static void RegCloseKey_(CPU *c) { if (!root_name(A(0))) w64_handle_close(A(0)); RET(0); }
static void reg_query(CPU *c, int wide)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char path[512];
    if (key_path(A(0), NULL, path)) { pthread_mutex_unlock(&g_reg_mu); RET(6); }
    char *n = wide ? wname(A(1)) : strdup(A(1) ? AS(1) : "");
    reg_display_log(c, "RegQueryValueEx", path, n);
    regval_t *v = val_find(path, n);
    gfxreg_log("query", path, n, v ? v->type : 0, v ? v->size : 0, v ? v->data : NULL, v ? 0 : 2);
    free(n);
    uint64_t ty = A(3), data = w64_arg(c, 4), cb = w64_arg(c, 5);
    if (!v) { pthread_mutex_unlock(&g_reg_mu); RET(2); }                         /* ERROR_FILE_NOT_FOUND */
    if (ty) wr32(ty, v->type);
    uint32_t have = cb ? rd32(cb) : 0;
    if (cb) wr32(cb, v->size);
    if (data && have < v->size) { pthread_mutex_unlock(&g_reg_mu); RET(234); }    /* ERROR_MORE_DATA */
    if (data) memcpy((void *)(uintptr_t)data, v->data, v->size);
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void RegQueryValueExW_(CPU *c) { reg_query(c, 1); }
static void RegQueryValueExA_(CPU *c) { reg_query(c, 0); }
static void reg_set(CPU *c, int wide)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char path[512];
    if (key_path(A(0), NULL, path)) { pthread_mutex_unlock(&g_reg_mu); RET(6); }
    char *n = wide ? wname(A(1)) : strdup(A(1) ? AS(1) : "");
    uint32_t ty = AU(3), sz = (uint32_t)w64_arg(c, 5);
    const uint8_t *d = (const uint8_t *)(uintptr_t)w64_arg(c, 4);
    regval_t *v = val_find(path, n);
    int changed = !v || v->type != ty || v->size != sz
                  || (sz && (!v->data || !d || memcmp(v->data, d, sz)));
    if (changed) gfxreg_log("set", path, n, ty, sz, d, 0);
    if (!v) {
        if (g_nreg == g_capreg) { g_capreg = g_capreg ? g_capreg * 2 : 64; g_reg = realloc(g_reg, sizeof *g_reg * (size_t)g_capreg); }
        v = &g_reg[g_nreg++];
        v->key = strdup(path); v->name = n; v->data = NULL;
    } else free(n);
    free(v->data);
    v->type = ty; v->size = sz; v->data = malloc(sz ? sz : 1);
    if (sz && d) memcpy(v->data, d, sz);
    reg_ensure_key(path);
    if (changed) reg_save();   /* unchanged write: no registry.dat rewrite on FUSE */
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
/* A value the game finds when it has not stored one itself (platform defaults, e.g. graphics
 * settings for phones): set only if missing. key in the stored form (lower case, "hkcu\\..."). */
void w64_reg_default(const char *key, const char *name, uint32_t type, const void *data, uint32_t size)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    if (!val_find(key, name)) {
        if (g_nreg == g_capreg) { g_capreg = g_capreg ? g_capreg * 2 : 64; g_reg = realloc(g_reg, sizeof *g_reg * (size_t)g_capreg); }
        regval_t *v = &g_reg[g_nreg++];
        v->key = strdup(key); v->name = strdup(name); v->type = type; v->size = size;
        v->data = malloc(size ? size : 1); memcpy(v->data, data, size);
        reg_ensure_key(key);
        reg_save();
        w64_log("[reg] default %s = %u bytes", name, size);
    }
    pthread_mutex_unlock(&g_reg_mu);
}
/* W64_REG_SET="name=int,name=int" (debug): overrides DWORD values of the game's key at start */
void w64_reg_force(const char *key, const char *name, uint32_t type, const void *data, uint32_t size)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    regval_t *v = val_find(key, name);
    if (!v) {
        if (g_nreg == g_capreg) { g_capreg = g_capreg ? g_capreg * 2 : 64; g_reg = realloc(g_reg, sizeof *g_reg * (size_t)g_capreg); }
        v = &g_reg[g_nreg++]; v->key = strdup(key); v->name = strdup(name); v->data = NULL;
    }
    free(v->data);
    v->type = type; v->size = size; v->data = malloc(size ? size : 1); memcpy(v->data, data, size);
    reg_ensure_key(key);
    reg_save();
    pthread_mutex_unlock(&g_reg_mu);
    w64_log("[reg] forced %s", name);
}

/* Delete one stored value; returns 1 if it existed. */
int w64_reg_delete(const char *key, const char *name)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    regval_t *v = val_find(key, name);
    if (!v) { pthread_mutex_unlock(&g_reg_mu); return 0; }
    free(v->key); free(v->name); free(v->data);
    *v = g_reg[--g_nreg];
    reg_save();
    pthread_mutex_unlock(&g_reg_mu);
    return 1;
}
static void RegSetValueExW_(CPU *c) { reg_set(c, 1); }
static void RegSetValueExA_(CPU *c) { reg_set(c, 0); }
static void reg_delete_value(CPU *c, int wide)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char path[512];
    if (key_path(A(0), NULL, path)) { pthread_mutex_unlock(&g_reg_mu); RET(6); }
    char *n = wide ? wname(A(1)) : strdup(A(1) ? AS(1) : "");
    regval_t *v = val_find(path, n);
    free(n);
    if (!v) { pthread_mutex_unlock(&g_reg_mu); RET(2); }
    free(v->key); free(v->name); free(v->data);
    *v = g_reg[--g_nreg];
    reg_save();
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void RegDeleteValueW_(CPU *c) { reg_delete_value(c, 1); }
static void RegDeleteValueA_(CPU *c) { reg_delete_value(c, 0); }
/* (hkey, index, name, cchName*, reserved, type*, data, cbData*) */
static void reg_enum_value(CPU *c, int wide)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char path[512];
    if (key_path(A(0), NULL, path)) { pthread_mutex_unlock(&g_reg_mu); RET(6); }
    if (!A(2) || !A(3)) { pthread_mutex_unlock(&g_reg_mu); RET(87); }
    uint32_t want = AU(1), k = 0;
    for (int i = 0; i < g_nreg; i++) {
        if (strcmp(g_reg[i].key, path) || reg_is_sentinel(&g_reg[i])) continue;
        if (k++ != want) continue;
        regval_t *v = &g_reg[i];
        uint32_t cap = rd32(A(3));
        uint32_t need = wide ? (uint32_t)utf8_to_w16(v->name, NULL, 0)
                             : (uint32_t)strlen(v->name) + 1;
        if (need > cap) { wr32(A(3), need); pthread_mutex_unlock(&g_reg_mu); RET(234); }
        if (wide) utf8_to_w16(v->name, (uint16_t *)AP(2), (int)cap);
        else memcpy(AP(2), v->name, need);
        wr32(A(3), need - 1);
        if (w64_arg(c, 5)) wr32(w64_arg(c, 5), v->type);
        uint64_t cb = w64_arg(c, 7), data = w64_arg(c, 6);
        if (cb) { uint32_t have = rd32(cb); wr32(cb, v->size); if (data && have < v->size) { pthread_mutex_unlock(&g_reg_mu); RET(234); } }
        if (data) memcpy((void *)(uintptr_t)data, v->data, v->size);
        pthread_mutex_unlock(&g_reg_mu);
        RET(0);
    }
    pthread_mutex_unlock(&g_reg_mu);
    RET(259);                                                                    /* ERROR_NO_MORE_ITEMS */
}
static void RegEnumValueW_(CPU *c) { reg_enum_value(c, 1); }
static void RegEnumValueA_(CPU *c) { reg_enum_value(c, 0); }
static void reg_delete_tree(CPU *c, int wide, uint64_t h, uint64_t sub)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char *s = wide ? wname(sub) : strdup(sub ? (const char *)(uintptr_t)sub : "");
    char path[512];
    if (key_path(h, s, path)) { free(s); pthread_mutex_unlock(&g_reg_mu); RET(6); }
    free(s);
    size_t l = strlen(path);
    for (int i = 0; i < g_nreg;) {
        if (!strncmp(g_reg[i].key, path, l) && (!g_reg[i].key[l] || g_reg[i].key[l] == '\\')) {
            free(g_reg[i].key); free(g_reg[i].name); free(g_reg[i].data); g_reg[i] = g_reg[--g_nreg];
        } else i++;
    }
    reg_save();
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void SHDeleteKeyW_(CPU *c) { reg_delete_tree(c, 1, A(0), A(1)); }
static void RegDeleteKeyW_(CPU *c) { reg_delete_tree(c, 1, A(0), A(1)); }
static void RegDeleteTreeW_(CPU *c) { reg_delete_tree(c, 1, A(0), A(1)); }
static void RegDeleteKeyA_(CPU *c) { reg_delete_tree(c, 0, A(0), A(1)); }
static void RegDeleteTreeA_(CPU *c) { reg_delete_tree(c, 0, A(0), A(1)); }
static void RegFlushKey_(CPU *c)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char path[512];
    if (key_path(A(0), NULL, path)) { pthread_mutex_unlock(&g_reg_mu); RET(6); }
    reg_save();
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}

/* RegEnumKeyEx(hkey, idx, name, cchName*, reserved, class, cchClass*, lastWrite*)
 * and legacy RegEnumKey(hkey, idx, name, cchName). Subkeys are the immediate
 * children derived from stored paths (see reg_subkeys). */
static void reg_enum_key(CPU *c, int wide, int ex)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char path[512];
    if (key_path(A(0), NULL, path)) { pthread_mutex_unlock(&g_reg_mu); RET(6); }
    if (!A(2) || (ex && !A(3))) { pthread_mutex_unlock(&g_reg_mu); RET(87); }
    static char names[512][256]; /* under g_reg_mu */
    int n = reg_subkeys(path, names, 512);
    if (AU(1) >= (uint32_t)n) { pthread_mutex_unlock(&g_reg_mu); RET(259); }    /* ERROR_NO_MORE_ITEMS */
    const char *name = names[AU(1)];
    uint32_t cap = ex ? rd32(A(3)) : AU(3);
    uint32_t need = wide ? (uint32_t)utf8_to_w16(name, NULL, 0) : (uint32_t)strlen(name) + 1;
    if (need > cap) { if (ex) wr32(A(3), need); pthread_mutex_unlock(&g_reg_mu); RET(234); }
    if (wide) utf8_to_w16(name, (uint16_t *)AP(2), (int)cap);
    else memcpy(AP(2), name, need);
    if (ex) {
        wr32(A(3), need - 1);
        if (A(5) && w64_arg(c, 6)) {                                            /* class: always empty */
            if (!rd32(w64_arg(c, 6))) { wr32(w64_arg(c, 6), 1); pthread_mutex_unlock(&g_reg_mu); RET(234); }
            if (wide) ((uint16_t *)AP(5))[0] = 0; else ((char *)AP(5))[0] = 0;
            wr32(w64_arg(c, 6), 0);
        }
        if (w64_arg(c, 7)) memset((void *)(uintptr_t)w64_arg(c, 7), 0, 8);      /* last-write FILETIME */
    }
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void RegEnumKeyExW_(CPU *c) { reg_enum_key(c, 1, 1); }
static void RegEnumKeyExA_(CPU *c) { reg_enum_key(c, 0, 1); }
static void RegEnumKeyW_(CPU *c) { reg_enum_key(c, 1, 0); }
static void RegEnumKeyA_(CPU *c) { reg_enum_key(c, 0, 0); }

/* RegQueryInfoKey(hkey, class, cchClass*, reserved, cSubKeys*, cchMaxSubKey*,
 * cchMaxClass*, cValues*, cchMaxValueName*, cchMaxValueLen*, cbSecurity*, lastWrite*) */
static void reg_query_info(CPU *c, int wide)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char path[512];
    if (key_path(A(0), NULL, path)) { pthread_mutex_unlock(&g_reg_mu); RET(6); }
    static char names[512][256]; /* under g_reg_mu */
    int nsub = reg_subkeys(path, names, 512);
    uint32_t maxsub = 0, nval = 0, maxname = 0, maxdata = 0;
    for (int i = 0; i < nsub; i++) { uint32_t l = (uint32_t)strlen(names[i]); if (l > maxsub) maxsub = l; }
    for (int i = 0; i < g_nreg; i++) {
        if (strcmp(g_reg[i].key, path) || reg_is_sentinel(&g_reg[i])) continue;
        nval++;
        uint32_t l = (uint32_t)strlen(g_reg[i].name); if (l > maxname) maxname = l;
        if (g_reg[i].size > maxdata) maxdata = g_reg[i].size;
    }
    if (A(1) && A(2)) {
        if (!rd32(A(2))) { wr32(A(2), 1); pthread_mutex_unlock(&g_reg_mu); RET(234); }
        if (wide) ((uint16_t *)AP(1))[0] = 0; else ((char *)AP(1))[0] = 0;
        wr32(A(2), 0);
    }
    if (w64_arg(c, 4)) wr32(w64_arg(c, 4), (uint32_t)nsub);
    if (w64_arg(c, 5)) wr32(w64_arg(c, 5), maxsub);
    if (w64_arg(c, 6)) wr32(w64_arg(c, 6), 0);
    if (w64_arg(c, 7)) wr32(w64_arg(c, 7), nval);
    if (w64_arg(c, 8)) wr32(w64_arg(c, 8), maxname);
    if (w64_arg(c, 9)) wr32(w64_arg(c, 9), maxdata);
    if (w64_arg(c, 10)) wr32(w64_arg(c, 10), 0);
    if (w64_arg(c, 11)) memset((void *)(uintptr_t)w64_arg(c, 11), 0, 8);
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void RegQueryInfoKeyW_(CPU *c) { reg_query_info(c, 1); }
static void RegQueryInfoKeyA_(CPU *c) { reg_query_info(c, 0); }

/* %VAR% expansion against the guest environment (REG_EXPAND_SZ). */
static char *reg_expand_env(const char *in)
{
    size_t cap = strlen(in) + 256, len = 0;
    char *out = malloc(cap);
    for (const char *p = in; *p;) {
        if (*p == '%') {
            const char *e = strchr(p + 1, '%');
            if (e && e > p + 1 && e - p < 128) {
                char nm[128]; memcpy(nm, p + 1, (size_t)(e - p - 1)); nm[e - p - 1] = 0;
                const char *v = w64_getenv(nm);
                if (v) {
                    size_t vl = strlen(v);
                    while (len + vl + 1 > cap) { cap *= 2; out = realloc(out, cap); }
                    memcpy(out + len, v, vl); len += vl;
                    p = e + 1;
                    continue;
                }
            }
        }
        if (len + 2 > cap) { cap *= 2; out = realloc(out, cap); }
        out[len++] = *p++;
    }
    out[len] = 0;
    return out;
}

/* RegGetValue(hkey, subkey, value, flags, type*, data, cbData*) */
static void reg_get_value(CPU *c, int wide)
{
    uint32_t flags = AU(3);
    uint64_t ty = w64_arg(c, 4), data = w64_arg(c, 5), cb = w64_arg(c, 6);
    uint32_t have = cb ? rd32(cb) : 0;
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char *sub = wide ? wname(A(1)) : strdup(A(1) ? AS(1) : "");
    char path[512];
    int bad = key_path(A(0), sub, path);
    free(sub);
    long err = 0;
    if (bad) err = 6;
    else if (!key_exists(path) && strncmp(path, "hkcu\\software", 13)) err = 2;
    regval_t *v = NULL;
    if (!err) {
        char *n = wide ? wname(A(2)) : strdup(A(2) ? AS(2) : "");
        v = val_find(path, n);
        free(n);
        if (!v || reg_is_sentinel(v)) err = 2;                                   /* ERROR_FILE_NOT_FOUND */
    }
    if (err) {
        if ((flags & 0x20000000u) && data && have) memset((void *)(uintptr_t)data, 0, have); /* RRF_ZEROONFAILURE */
        pthread_mutex_unlock(&g_reg_mu);
        RET(err);
    }
    /* REG_EXPAND_SZ expands (and reports REG_SZ) unless RRF_NOEXPAND. */
    int expand = v->type == 2 && !(flags & 0x10000000u);
    uint32_t eff_type = expand ? 1 : v->type;
    uint32_t mask = 0;
    switch (eff_type) {
    case 0: mask = 0x01; break; case 1: mask = 0x02; break; case 2: mask = 0x04; break;
    case 3: mask = 0x08; break; case 4: case 5: mask = 0x10; break;
    case 7: mask = 0x20; break; case 11: mask = 0x40; break;
    }
    if ((flags & 0xFFFFu) && !(flags & mask) && !(expand && (flags & 0x04u))) {
        if ((flags & 0x20000000u) && data && have) memset((void *)(uintptr_t)data, 0, have);
        pthread_mutex_unlock(&g_reg_mu);
        RET(1630);                                                               /* ERROR_UNSUPPORTED_TYPE */
    }
    uint8_t *buf = NULL;
    uint32_t size = v->size;
    if (expand) {
        char *raw = wide ? w16_to_utf8((const uint16_t *)v->data, (int)(v->size / 2))
                         : strndup((const char *)v->data, v->size);
        char *exp = reg_expand_env(raw ? raw : "");
        free(raw);
        if (wide) { size = (uint32_t)utf8_to_w16(exp, NULL, 0) * 2; buf = malloc(size ? size : 2); utf8_to_w16(exp, (uint16_t *)buf, (int)(size / 2)); }
        else { size = (uint32_t)strlen(exp) + 1; buf = (uint8_t *)exp; exp = NULL; }
        free(exp);
    }
    if (ty) wr32(ty, eff_type);
    if (cb) wr32(cb, size);
    if (data && have < size) {
        if ((flags & 0x20000000u) && have) memset((void *)(uintptr_t)data, 0, have);
        free(buf);
        pthread_mutex_unlock(&g_reg_mu);
        RET(234);                                                                /* ERROR_MORE_DATA */
    }
    if (data && size) memcpy((void *)(uintptr_t)data, buf ? buf : v->data, size);
    free(buf);
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void RegGetValueW_(CPU *c) { reg_get_value(c, 1); }
static void RegGetValueA_(CPU *c) { reg_get_value(c, 0); }

/* Legacy RegQueryValue(hkey, subkey, data, cbData*): the default value. */
static void reg_query_legacy(CPU *c, int wide)
{
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char *sub = wide ? wname(A(1)) : strdup(A(1) ? AS(1) : "");
    char path[512];
    int bad = key_path(A(0), sub, path);
    free(sub);
    if (bad) { pthread_mutex_unlock(&g_reg_mu); RET(6); }
    if (!A(3)) { pthread_mutex_unlock(&g_reg_mu); RET(87); }
    regval_t *v = val_find(path, "");
    if (!v) { pthread_mutex_unlock(&g_reg_mu); RET(2); }
    uint32_t have = rd32(A(3));
    wr32(A(3), v->size);
    if (A(2) && have < v->size) { pthread_mutex_unlock(&g_reg_mu); RET(234); }
    if (A(2)) memcpy(AP(2), v->data, v->size);
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void RegQueryValueW_(CPU *c) { reg_query_legacy(c, 1); }
static void RegQueryValueA_(CPU *c) { reg_query_legacy(c, 0); }

/* Legacy RegSetValue(hkey, subkey, REG_SZ, data, cb): the default value. */
static void reg_set_legacy(CPU *c, int wide)
{
    if (AU(2) != 1) RET(87);                                                     /* type must be REG_SZ */
    if (!A(3) && AU(4)) RET(87);
    pthread_mutex_lock(&g_reg_mu); reg_load();
    char *sub = wide ? wname(A(1)) : strdup(A(1) ? AS(1) : "");
    char path[512];
    int bad = key_path(A(0), sub, path);
    free(sub);
    if (bad) { pthread_mutex_unlock(&g_reg_mu); RET(6); }
    regval_t *v = val_find(path, "");
    if (!v) { reg_append(path, "", 1, AP(3), AU(4)); }
    else {
        free(v->data);
        v->type = 1; v->size = AU(4); v->data = malloc(AU(4) ? AU(4) : 1);
        if (AU(4)) memcpy(v->data, AP(3), AU(4));
    }
    reg_ensure_key(path);
    reg_save();
    pthread_mutex_unlock(&g_reg_mu);
    RET(0);
}
static void RegSetValueW_(CPU *c) { reg_set_legacy(c, 1); }
static void RegSetValueA_(CPU *c) { reg_set_legacy(c, 0); }

/* ------------------------------------------------------------------ process token */
/* A normal user: not elevated, medium integrity (S-1-16-8192). */
static uint8_t g_sid_medium[12] = { 1, 1, 0, 0, 0, 0, 0, 16, 0x00, 0x20, 0, 0 };
static uint8_t g_sid_user[28] = { 1, 5, 0, 0, 0, 0, 0, 5, 21, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 0xE9, 3, 0, 0 };
static void OpenProcessToken_(CPU *c) { if (A(2)) wr64(A(2), 0x70C0ull); RET(1); }
/* GetTokenInformation(token, class, buf, len, retlen) */
static void GetTokenInformation_(CPU *c)
{
    uint32_t cls = AU(1), len = AU(3);
    uint64_t buf = A(2), rl = w64_arg(c, 4);
    uint32_t need;
    switch (cls) {
    case 20: need = 4; if (rl) wr32(rl, need); if (len < need || !buf) { w64_set_last_error(122); RET(0); } wr32(buf, 0); RET(1);  /* TokenElevation */
    case 18: need = 4; if (rl) wr32(rl, need); if (len < need || !buf) { w64_set_last_error(122); RET(0); } wr32(buf, 1); RET(1);  /* TokenElevationType: default */
    case 25: case 1:                                       /* TokenIntegrityLevel / TokenUser: SID_AND_ATTRIBUTES */
        need = 16; if (rl) wr32(rl, need); if (len < need || !buf) { w64_set_last_error(122); RET(0); }
        wr64(buf, (uint64_t)(uintptr_t)(cls == 25 ? g_sid_medium : g_sid_user)); wr32(buf + 8, cls == 25 ? 0x20 : 0); RET(1);
    }
    w64_set_last_error(87); RET(0);
}
static void GetSidSubAuthority_(CPU *c) { RET(A(0) + 8 + 4 * (uint64_t)AU(1)); }
static void GetSidSubAuthorityCount_(CPU *c) { RET(A(0) + 1); }

/* ------------------------------------------------------------------ kernel32 queries */
int w64_reported_cpus(void);
static int ncpu(void) { return w64_reported_cpus(); }
/* SYSTEM_LOGICAL_PROCESSOR_INFORMATION: one RelationProcessorCore entry (32 bytes) per core */
static void GetLogicalProcessorInformation_(CPU *c)
{
    int n = ncpu();
    uint32_t need = (uint32_t)n * 32, have = rd32(A(1));
    wr32(A(1), need);
    if (!A(0) || have < need) { w64_set_last_error(122); RET(0); }
    uint8_t *b = AP(0);
    memset(b, 0, need);
    for (int i = 0; i < n; i++) { uint64_t m = 1ull << i; memcpy(b + 32 * i, &m, 8); }   /* Relationship 0 = core */
    RET(1);
}
/* SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX: cores (48 B), package (48 B), group (80 B) */
static void GetLogicalProcessorInformationEx_(CPU *c)
{
    uint32_t rel = AU(0);
    int n = ncpu();
    int want_core = rel == 0 || rel == 0xFFFF, want_pkg = rel == 3 || rel == 0xFFFF, want_grp = rel == 4 || rel == 0xFFFF;
    uint32_t need = (uint32_t)((want_core ? n : 0) + (want_pkg ? 1 : 0)) * 48u + (want_grp ? 80u : 0u), have = rd32(A(2));
    wr32(A(2), need);
    if (!A(1) || have < need) { w64_set_last_error(122); RET(0); }
    uint8_t *b = AP(1);
    memset(b, 0, need);
    uint8_t *p = b;
    for (int i = 0; want_core && i < n; i++, p += 48) {
        uint32_t r = 0, sz = 48; uint16_t gc = 1; uint64_t m = 1ull << i;
        memcpy(p, &r, 4); memcpy(p + 4, &sz, 4); memcpy(p + 8 + 22, &gc, 2); memcpy(p + 8 + 24, &m, 8);
    }
    if (want_pkg) {
        uint32_t r = 3, sz = 48; uint16_t gc = 1; uint64_t m = (n >= 64 ? ~0ull : (1ull << n) - 1);
        memcpy(p, &r, 4); memcpy(p + 4, &sz, 4); memcpy(p + 8 + 22, &gc, 2); memcpy(p + 8 + 24, &m, 8);
        p += 48;
    }
    if (want_grp) {
        uint32_t r = 4, sz = 80; uint16_t g1 = 1; uint8_t nb = (uint8_t)n;
        uint64_t m = (n >= 64 ? ~0ull : (1ull << n) - 1);
        memcpy(p, &r, 4); memcpy(p + 4, &sz, 4);
        memcpy(p + 8, &g1, 2); memcpy(p + 10, &g1, 2);
        p[0x20] = nb; p[0x21] = nb;
        memcpy(p + 0x48, &m, 8);
        p += 80;
    }
    RET(1);
}
static void GetProcessAffinityMask_(CPU *c)
{
    int n = ncpu(); uint64_t m = (1ull << n) - 1;
    if (A(1)) wr64(A(1), m);
    if (A(2)) wr64(A(2), m);
    RET(1);
}
static void GetSystemTimes_(CPU *c) { for (int i = 0; i < 3; i++) if (A(i)) wr64(A(i), 0); RET(1); }
static void GetThreadTimes_(CPU *c) { for (int i = 1; i < 5; i++) if (w64_arg(c, i)) wr64(w64_arg(c, i), 0); RET(1); }
static void GetThreadPriority_(CPU *c) { RET(0); }
static void GetProcessId_(CPU *c) { RET(0x100); }
static void GetVersionExW_(CPU *c)
{
    uint8_t *v = AP(0);
    uint32_t sz = rd32(A(0));
    memset(v + 4, 0, sz > 4 ? sz - 4 : 0);
    uint32_t maj = 10, min = 0, build = 19045, plat = 2;
    memcpy(v + 4, &maj, 4); memcpy(v + 8, &min, 4); memcpy(v + 12, &build, 4); memcpy(v + 16, &plat, 4);
    RET(1);
}
static void GetUserDefaultLocaleName_(CPU *c) { if (AI(1) < 6) RET(0); utf8_to_w16("en-US", (uint16_t *)AP(0), AI(1)); RET(6); }
static void GetThreadLocale_(CPU *c) { RET(0x409); }
static void GetDynamicTimeZoneInformation_(CPU *c) { memset(AP(0), 0, 432); RET(0); }
static void GetLocalTime_(CPU *c)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm; localtime_r(&ts.tv_sec, &tm);
    uint16_t st[8] = { (uint16_t)(tm.tm_year + 1900), (uint16_t)(tm.tm_mon + 1), (uint16_t)tm.tm_wday, (uint16_t)tm.tm_mday,
                       (uint16_t)tm.tm_hour, (uint16_t)tm.tm_min, (uint16_t)tm.tm_sec, (uint16_t)(ts.tv_nsec / 1000000) };
    memcpy(AP(0), st, 16);
    RETV();
}
static void wstr_ret(CPU *c, const char *s, uint64_t buf, uint32_t cap)
{
    int need = utf8_to_w16(s, NULL, 0);
    if (!buf || (uint32_t)need > cap) RET((uint32_t)need);
    utf8_to_w16(s, (uint16_t *)(uintptr_t)buf, (int)cap);
    RET((uint32_t)need - 1);
}
static void GetWindowsDirectoryW_(CPU *c) { wstr_ret(c, "C:\\Windows", A(0), AU(1)); }
static void GetSystemDirectoryW_(CPU *c) { wstr_ret(c, "C:\\Windows\\System32", A(0), AU(1)); }
static void GetSystemDirectoryA_(CPU *c)
{
    const char *s = "C:\\Windows\\System32";
    if (!A(0) || AU(1) <= strlen(s)) RET(strlen(s) + 1);
    strcpy((char *)AP(0), s); RET(strlen(s));
}
static void GetComputerNameW_(CPU *c)
{
    uint32_t cap = rd32(A(1));
    if (cap < 8) { wr32(A(1), 8); w64_set_last_error(111); RET(0); }
    utf8_to_w16("ANDROID", (uint16_t *)AP(0), (int)cap); wr32(A(1), 7); RET(1);
}
static void GetUserNameW_(CPU *c)
{
    uint32_t cap = rd32(A(1));
    if (cap < 7) { wr32(A(1), 7); w64_set_last_error(122); RET(0); }
    utf8_to_w16("Player", (uint16_t *)AP(0), (int)cap); wr32(A(1), 7); RET(1);
}
static void GetUserNameA_(CPU *c)
{
    uint32_t cap = rd32(A(1));
    if (cap < 7) { wr32(A(1), 7); w64_set_last_error(122); RET(0); }
    strcpy((char *)AP(0), "Player"); wr32(A(1), 7); RET(1);
}
static void ExpandEnvironmentStringsW_(CPU *c)
{
    char *s = w16_to_utf8(AW(0), -1);
    int need = utf8_to_w16(s, NULL, 0);
    if (A(1) && (uint32_t)need <= AU(2)) utf8_to_w16(s, (uint16_t *)AP(1), AI(2));
    free(s);
    RET((uint32_t)need);
}
static void GetLongPathNameW_(CPU *c)
{
    size_t n = w16len(AW(0)) + 1;
    if (!A(1) || AU(2) < n) RET(n);
    memmove(AP(1), AP(0), n * 2);
    RET(n - 1);
}
static void GetDiskFreeSpaceExW_(CPU *c)
{
    uint64_t big = 64ull << 30;
    for (int i = 1; i < 4; i++) if (w64_arg(c, i)) wr64(w64_arg(c, i), big);
    RET(1);
}
static void GetDriveTypeW_(CPU *c) { RET(3); }                       /* DRIVE_FIXED */
static void GetErrorMode_(CPU *c) { RET(0); }
static void GetConsoleCP_(CPU *c) { RET(65001); }
static void DebugBreak_(CPU *c) { w64_log("[k32] DebugBreak from %#llx (ignored)", (unsigned long long)rd64(c->rsp)); RETV(); }
static void HeapQueryInformation_(CPU *c) { RET(0); }
static void GetStartupInfoA_(CPU *c) { memset(AP(0), 0, 104); wr32(A(0), 104); RETV(); }
static void GetNumaHighestNodeNumber_(CPU *c) { if (A(0)) wr32(A(0), 0); RET(1); }

static const w64_export_t extra_exports[] = {
    { "WS2_32.dll", "#115", WSAStartup_ }, { "WS2_32.dll", "WSAStartup", WSAStartup_ },
    { "WS2_32.dll", "#116", WSACleanup_ }, { "WS2_32.dll", "WSACleanup", WSACleanup_ },
    { "WS2_32.dll", "#23", socket_ }, { "WS2_32.dll", "socket", socket_ },
    { "WS2_32.dll", "WSASocketW", socket_ }, { "WS2_32.dll", "WSASocketA", socket_ },
    { "WS2_32.dll", "#111", WSAGetLastError_ }, { "WS2_32.dll", "WSAGetLastError", WSAGetLastError_ },
    { "WS2_32.dll", "#112", WSASetLastError_ }, { "WS2_32.dll", "WSASetLastError", WSASetLastError_ },
    { "WS2_32.dll", "#8", htonl_ }, { "WS2_32.dll", "#14", htonl_ }, { "WS2_32.dll", "htonl", htonl_ }, { "WS2_32.dll", "ntohl", htonl_ },
    { "WS2_32.dll", "#9", htons_ }, { "WS2_32.dll", "#15", htons_ }, { "WS2_32.dll", "htons", htons_ }, { "WS2_32.dll", "ntohs", htons_ },
    { "WS2_32.dll", "#3", closesocket_ }, { "WS2_32.dll", "closesocket", closesocket_ },
    { "WS2_32.dll", "#57", gethostname_ }, { "WS2_32.dll", "gethostname", gethostname_ },
    { "WS2_32.dll", "getaddrinfo", getaddrinfo_ }, { "WS2_32.dll", "GetAddrInfoW", getaddrinfo_ },
    { "WS2_32.dll", "freeaddrinfo", freeaddrinfo_ }, { "WS2_32.dll", "FreeAddrInfoW", freeaddrinfo_ },
    { "WS2_32.dll", "#11", inet_addr_ }, { "WS2_32.dll", "inet_addr", inet_addr_ },
    { "WS2_32.dll", "#151", WSAFDIsSet_ }, { "WS2_32.dll", "__WSAFDIsSet", WSAFDIsSet_ },
    { "WS2_32.dll", "#1", accept_ }, { "WS2_32.dll", "accept", accept_ },
    { "WS2_32.dll", "#2", bind_ }, { "WS2_32.dll", "bind", bind_ },
    { "WS2_32.dll", "#4", connect_ }, { "WS2_32.dll", "connect", connect_ },
    { "WS2_32.dll", "#5", getpeername_ }, { "WS2_32.dll", "getpeername", getpeername_ },
    { "WS2_32.dll", "#6", getsockname_ }, { "WS2_32.dll", "getsockname", getsockname_ },
    { "WS2_32.dll", "#7", getsockopt_ }, { "WS2_32.dll", "getsockopt", getsockopt_ },
    { "WS2_32.dll", "#10", ioctlsocket_ }, { "WS2_32.dll", "ioctlsocket", ioctlsocket_ },
    { "WS2_32.dll", "#13", listen_ }, { "WS2_32.dll", "listen", listen_ },
    { "WS2_32.dll", "#16", recv_ }, { "WS2_32.dll", "recv", recv_ },
    { "WS2_32.dll", "#17", recvfrom_ }, { "WS2_32.dll", "recvfrom", recvfrom_ },
    { "WS2_32.dll", "#18", select_ }, { "WS2_32.dll", "select", select_ },
    { "WS2_32.dll", "#19", send_ }, { "WS2_32.dll", "send", send_ },
    { "WS2_32.dll", "#20", sendto_ }, { "WS2_32.dll", "sendto", sendto_ },
    { "WS2_32.dll", "#21", setsockopt_ }, { "WS2_32.dll", "setsockopt", setsockopt_ },
    { "WS2_32.dll", "#22", shutdown_ }, { "WS2_32.dll", "shutdown", shutdown_ },
    { "WS2_32.dll", "WSAIoctl", WSAIoctl_ }, { "WS2_32.dll", "WSAPoll", WSAPoll_ }, { "WS2_32.dll", "WSARecv", WSARecv_ },
    { "WS2_32.dll", "WSASend", WSASend_ }, { "WS2_32.dll", "WSASendTo", WSASendTo_ },
    { "WS2_32.dll", "WSAEventSelect", WSAEventSelect_ },
    { "WS2_32.dll", "WSAEnumNetworkEvents", WSAEnumNetworkEvents_ }, { "WS2_32.dll", "WSASendDisconnect", WSASendDisconnect_ },
    { "mswsock.dll", "AcceptEx", AcceptEx_ }, { "mswsock.dll", "ConnectEx", ConnectEx_ },
    { "mswsock.dll", "DisconnectEx", DisconnectEx_ }, { "mswsock.dll", "GetAcceptExSockaddrs", GetAcceptExSockaddrs_ },
    { "mswsock.dll", "TransmitFile", TransmitFile_ }, { "mswsock.dll", "TransmitPackets", TransmitPackets_ },
    { "ADVAPI32.dll", "CryptAcquireContextW", CryptAcquireContextW_ },
    { "ADVAPI32.dll", "CryptReleaseContext", CryptReleaseContext_ },
    { "ADVAPI32.dll", "CryptGenRandom", CryptGenRandom_ },
    { "ADVAPI32.dll", "SystemFunction036", RtlGenRandom_ },
    { "bcrypt.dll", "BCryptGenRandom", BCryptGenRandom_ },
    { "ole32.dll", "CoInitialize", CoInitialize_ }, { "ole32.dll", "CoUninitialize", CoUninitialize_ },
    { "ole32.dll", "CoTaskMemAlloc", CoTaskMemAlloc_ }, { "ole32.dll", "CoTaskMemFree", CoTaskMemFree_ },
    { "ole32.dll", "CoCreateGuid", CoCreateGuid_ }, { "ole32.dll", "StringFromGUID2", StringFromGUID2_ },
    { "ole32.dll", "IIDFromString", IIDFromString_ },
    { "ole32.dll", "PropVariantClear", PropVariantClear_ },
    { "ole32.dll", "CoCreateFreeThreadedMarshaler", CoNotImpl_ }, { "ole32.dll", "CoGetContextToken", CoNotImpl_ },
    { "ole32.dll", "CoSetProxyBlanket", CoNotImpl_ },
    { "SHELL32.dll", "SHGetKnownFolderPath", SHGetKnownFolderPath_ },
    { "ADVAPI32.dll", "RegCreateKeyExW", RegCreateKeyExW_ }, { "ADVAPI32.dll", "RegCreateKeyExA", RegCreateKeyExA_ },
    { "ADVAPI32.dll", "RegCreateKeyW", RegCreateKeyW_ }, { "ADVAPI32.dll", "RegCreateKeyA", RegCreateKeyA_ },
    { "ADVAPI32.dll", "RegOpenKeyExW", RegOpenKeyExW_ }, { "ADVAPI32.dll", "RegOpenKeyExA", RegOpenKeyExA_ },
    { "ADVAPI32.dll", "RegOpenKeyW", RegOpenKeyW_ }, { "ADVAPI32.dll", "RegOpenKeyA", RegOpenKeyA_ },
    { "ADVAPI32.dll", "RegCloseKey", RegCloseKey_ }, { "ADVAPI32.dll", "RegFlushKey", RegFlushKey_ },
    { "ADVAPI32.dll", "RegQueryValueExW", RegQueryValueExW_ }, { "ADVAPI32.dll", "RegQueryValueExA", RegQueryValueExA_ },
    { "ADVAPI32.dll", "RegQueryValueW", RegQueryValueW_ }, { "ADVAPI32.dll", "RegQueryValueA", RegQueryValueA_ },
    { "ADVAPI32.dll", "RegGetValueW", RegGetValueW_ }, { "ADVAPI32.dll", "RegGetValueA", RegGetValueA_ },
    { "ADVAPI32.dll", "RegSetValueExW", RegSetValueExW_ }, { "ADVAPI32.dll", "RegSetValueExA", RegSetValueExA_ },
    { "ADVAPI32.dll", "RegSetValueW", RegSetValueW_ }, { "ADVAPI32.dll", "RegSetValueA", RegSetValueA_ },
    { "ADVAPI32.dll", "RegDeleteValueW", RegDeleteValueW_ }, { "ADVAPI32.dll", "RegDeleteValueA", RegDeleteValueA_ },
    { "ADVAPI32.dll", "RegEnumValueW", RegEnumValueW_ }, { "ADVAPI32.dll", "RegEnumValueA", RegEnumValueA_ },
    { "ADVAPI32.dll", "RegEnumKeyExW", RegEnumKeyExW_ }, { "ADVAPI32.dll", "RegEnumKeyExA", RegEnumKeyExA_ },
    { "ADVAPI32.dll", "RegEnumKeyW", RegEnumKeyW_ }, { "ADVAPI32.dll", "RegEnumKeyA", RegEnumKeyA_ },
    { "ADVAPI32.dll", "RegQueryInfoKeyW", RegQueryInfoKeyW_ }, { "ADVAPI32.dll", "RegQueryInfoKeyA", RegQueryInfoKeyA_ },
    { "ADVAPI32.dll", "RegDeleteKeyW", RegDeleteKeyW_ }, { "ADVAPI32.dll", "RegDeleteTreeW", RegDeleteTreeW_ },
    { "ADVAPI32.dll", "RegDeleteKeyA", RegDeleteKeyA_ }, { "ADVAPI32.dll", "RegDeleteTreeA", RegDeleteTreeA_ },
    { "SHLWAPI.dll", "SHDeleteKeyW", SHDeleteKeyW_ },
    { "ADVAPI32.dll", "GetUserNameW", GetUserNameW_ },
    { "ADVAPI32.dll", "OpenProcessToken", OpenProcessToken_ },
    { "ADVAPI32.dll", "GetTokenInformation", GetTokenInformation_ },
    { "ADVAPI32.dll", "GetSidSubAuthority", GetSidSubAuthority_ },
    { "ADVAPI32.dll", "GetSidSubAuthorityCount", GetSidSubAuthorityCount_ }, { "ADVAPI32.dll", "GetUserNameA", GetUserNameA_ },
    { "KERNEL32.dll", "GetLogicalProcessorInformation", GetLogicalProcessorInformation_ },
    { "KERNEL32.dll", "GetLogicalProcessorInformationEx", GetLogicalProcessorInformationEx_ },
    { "KERNEL32.dll", "GetProcessAffinityMask", GetProcessAffinityMask_ },
    { "KERNEL32.dll", "GetSystemTimes", GetSystemTimes_ },
    { "KERNEL32.dll", "GetThreadTimes", GetThreadTimes_ },
    { "KERNEL32.dll", "GetThreadPriority", GetThreadPriority_ },
    { "KERNEL32.dll", "GetProcessId", GetProcessId_ },
    { "KERNEL32.dll", "GetVersionExW", GetVersionExW_ },
    { "KERNEL32.dll", "GetUserDefaultLocaleName", GetUserDefaultLocaleName_ },
    { "KERNEL32.dll", "GetThreadLocale", GetThreadLocale_ },
    { "KERNEL32.dll", "GetDynamicTimeZoneInformation", GetDynamicTimeZoneInformation_ },
    { "KERNEL32.dll", "GetLocalTime", GetLocalTime_ },
    { "KERNEL32.dll", "GetWindowsDirectoryW", GetWindowsDirectoryW_ },
    { "KERNEL32.dll", "GetSystemDirectoryW", GetSystemDirectoryW_ },
    { "KERNEL32.dll", "GetSystemDirectoryA", GetSystemDirectoryA_ },
    { "KERNEL32.dll", "GetComputerNameW", GetComputerNameW_ },
    { "KERNEL32.dll", "ExpandEnvironmentStringsW", ExpandEnvironmentStringsW_ },
    { "KERNEL32.dll", "GetLongPathNameW", GetLongPathNameW_ },
    { "KERNEL32.dll", "GetDiskFreeSpaceExW", GetDiskFreeSpaceExW_ },
    { "KERNEL32.dll", "GetDriveTypeW", GetDriveTypeW_ },
    { "KERNEL32.dll", "GetErrorMode", GetErrorMode_ },
    { "KERNEL32.dll", "GetConsoleCP", GetConsoleCP_ },
    { "KERNEL32.dll", "DebugBreak", DebugBreak_ },
    { "KERNEL32.dll", "HeapQueryInformation", HeapQueryInformation_ },
    { "KERNEL32.dll", "GetStartupInfoA", GetStartupInfoA_ },
    { "KERNEL32.dll", "GetNumaHighestNodeNumber", GetNumaHighestNodeNumber_ },
    { 0 }
};
/* registered before w32_stubs.c's placeholders so these win in w64_find */
__attribute__((constructor(102))) static void win_extra_init(void) { w64_register(extra_exports); }
