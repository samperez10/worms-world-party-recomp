#define _GNU_SOURCE
#include "wwp_runtime.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

// Real POSIX BSD socket Winsock2 bridge for Worms Armageddon Wi-Fi / LAN multiplayer!
// Supports TCP/UDP, LAN UDP discovery broadcasts, Direct TCP/IP (port 17011),
// non-blocking WSAAsyncSelect polled inside tick_timers_and_paint(), and WSAAccept.

#define WWP_MAX_SOCKETS     64
#define WWP_SOCK_BASE       0x4000u
#define WWP_INVALID_SOCKET  0xffffffffu

#define WWP_FD_READ         0x01u
#define WWP_FD_WRITE        0x02u
#define WWP_FD_OOB          0x04u
#define WWP_FD_ACCEPT       0x08u
#define WWP_FD_CONNECT      0x10u
#define WWP_FD_CLOSE        0x20u

typedef struct {
    bool used;
    int fd;
    int type;
    bool nonblock;
    bool listening;
    bool connecting;
    bool connected;
    bool connect_ready_pending;
    bool eof_sent;
    bool write_ready_pending;
    bool read_notified;
    bool accept_notified;
    uint32_t async_hwnd;
    uint32_t async_msg;
    uint32_t async_mask;
} WWPSocket;

typedef struct {
    WWPSocket socks[WWP_MAX_SOCKETS];
    uint32_t wsa_last_error;
    uint32_t ntoa_va;
    uint32_t hostent_va;
} WWPNetState;

static WWPNetState* ensure_net(WWPProcess* p) {
    if (!p->net_state) {
        p->net_state = calloc(1, sizeof(WWPNetState));
    }
    return (WWPNetState*)p->net_state;
}

void wwp_net_destroy(WWPProcess* p) {
    WWPNetState* st = (WWPNetState*)p->net_state;
    if (!st) return;
    for (int i = 0; i < WWP_MAX_SOCKETS; i++) {
        if (st->socks[i].used && st->socks[i].fd >= 0) {
            close(st->socks[i].fd);
        }
    }
    free(st);
    p->net_state = NULL;
}

static uint32_t errno_to_wsa(int e) {
    switch (e) {
        case 0: return 0u;
        case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
        case EINPROGRESS: return 10035u; // WSAEWOULDBLOCK
        case EALREADY:    return 10037u; // WSAEALREADY
        case EBADF:
        case ENOTSOCK:    return 10038u; // WSAENOTSOCK
        case EMSGSIZE:    return 10040u; // WSAEMSGSIZE
        case EPROTONOSUPPORT: return 10043u;
        case EOPNOTSUPP:  return 10045u;
        case EAFNOSUPPORT: return 10047u;
        case EADDRINUSE:  return 10048u; // WSAEADDRINUSE
        case EADDRNOTAVAIL: return 10049u;
        case ENETDOWN:    return 10050u;
        case ENETUNREACH: return 10051u; // WSAENETUNREACH
        case ECONNABORTED: return 10053u;
        case ECONNRESET:  return 10054u; // WSAECONNRESET
        case ENOBUFS:     return 10055u;
        case EISCONN:     return 10056u; // WSAEISCONN
        case ENOTCONN:    return 10057u; // WSAENOTCONN
        case ETIMEDOUT:   return 10060u; // WSAETIMEDOUT
        case ECONNREFUSED: return 10061u; // WSAECONNREFUSED
        case EHOSTUNREACH: return 10065u; // WSAEHOSTUNREACH
        case EINVAL:      return 10022u; // WSAEINVAL
        default:          return 10051u;
    }
}

static WWPSocket* get_sock(WWPNetState* st, uint32_t handle) {
    if (handle < WWP_SOCK_BASE || handle >= WWP_SOCK_BASE + WWP_MAX_SOCKETS) return NULL;
    WWPSocket* s = &st->socks[handle - WWP_SOCK_BASE];
    return (s->used && s->fd >= 0) ? s : NULL;
}

static uint32_t alloc_sock_slot(WWPNetState* st, int fd, int type) {
    for (int i = 0; i < WWP_MAX_SOCKETS; i++) {
        if (!st->socks[i].used) {
            memset(&st->socks[i], 0, sizeof(WWPSocket));
            st->socks[i].used = true;
            st->socks[i].fd = fd;
            st->socks[i].type = type;
            return WWP_SOCK_BASE + (uint32_t)i;
        }
    }
    return WWP_INVALID_SOCKET;
}

static void set_fd_nonblock(int fd, bool nb) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return;
    if (nb) flags |= O_NONBLOCK;
    else flags &= ~O_NONBLOCK;
    (void)fcntl(fd, F_SETFL, flags);
}

static void apply_low_latency_tcp_opts(int fd) {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef TCP_QUICKACK
    (void)setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
#ifdef IPTOS_LOWDELAY
    int tos = IPTOS_LOWDELAY;
    (void)setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
#endif
    int buf_sz = 65536;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
    int idle = 10, intvl = 3, cnt = 4;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
}

static void read_guest_sockaddr_in(const uint8_t* mem, uint32_t va, struct sockaddr_in* out) {
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    if (!va) return;
    memcpy(&out->sin_port, mem + va + 2u, 2);
    memcpy(&out->sin_addr.s_addr, mem + va + 4u, 4);
}

static void write_guest_sockaddr_in(uint8_t* mem, uint32_t va, uint32_t len_va, const struct sockaddr_in* in) {
    if (va) {
        memset(mem + va, 0, 16);
        mem_wr16(mem, va + 0u, 2u); // AF_INET
        memcpy(mem + va + 2u, &in->sin_port, 2);
        memcpy(mem + va + 4u, &in->sin_addr.s_addr, 4);
    }
    if (len_va) {
        mem_wr32(mem, len_va, 16u);
    }
}

static bool net_trace_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char* v = getenv("WWP_NET_TRACE");
        cached = (v && v[0] && strcmp(v, "0") != 0) ? 1 : 0;
    }
    return cached != 0;
}

static uint32_t env_ipv4(const char* var) {
    const char* v = getenv(var);
    if (!v || !v[0]) return 0u;
    struct in_addr ia;
    return (inet_pton(AF_INET, v, &ia) == 1) ? (uint32_t)ia.s_addr : 0u;
}

static uint64_t net_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static uint32_t find_local_wifi_ipv4(void) {
    uint32_t override_ip = env_ipv4("WWP_BIND_IP");
    if (override_ip) return override_ip;
    static uint32_t cached_ip = 0u;
    static uint64_t cached_ms = 0u;
    uint64_t now = net_monotonic_ms();
    if (cached_ip && (now - cached_ms) < 5000ull) return cached_ip;
    struct ifaddrs* ifa = NULL;
    uint32_t fallback = 0u;
    uint32_t best = 0u;
    if (getifaddrs(&ifa) == 0 && ifa) {
        for (struct ifaddrs* it = ifa; it; it = it->ifa_next) {
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
            if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
            uint32_t ip = ((const struct sockaddr_in*)it->ifa_addr)->sin_addr.s_addr;
            if (!ip) continue;
            if (it->ifa_name && (!strncasecmp(it->ifa_name, "wlan", 4) ||
                                 !strncasecmp(it->ifa_name, "ap", 2) ||
                                 !strncasecmp(it->ifa_name, "swlan", 5))) {
                best = ip;
                break;
            }
            if (!fallback) fallback = ip;
        }
        freeifaddrs(ifa);
    }
    uint32_t res = best ? best : (fallback ? fallback : htonl(INADDR_LOOPBACK));
    cached_ip = res;
    cached_ms = now;
    return res;
}

uint32_t wwp_net_get_local_ipv4(void) {
    return find_local_wifi_ipv4();
}

static uint32_t find_wifi_broadcast_ipv4(void) {
    uint32_t override_bc = env_ipv4("WWP_BCAST_IP");
    if (override_bc) return override_bc;
    static uint32_t cached_bc = 0u;
    static uint64_t cached_ms = 0u;
    static bool has_cached = false;
    uint64_t now = net_monotonic_ms();
    if (has_cached && (now - cached_ms) < 5000ull) return cached_bc;
    struct ifaddrs* ifa = NULL;
    uint32_t fallback = 0u;
    uint32_t best = 0u;
    if (getifaddrs(&ifa) == 0 && ifa) {
        for (struct ifaddrs* it = ifa; it; it = it->ifa_next) {
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
            if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
            if (!(it->ifa_flags & IFF_BROADCAST) || !it->ifa_broadaddr) continue;
            if (it->ifa_broadaddr->sa_family != AF_INET) continue;
            uint32_t bcast = ((const struct sockaddr_in*)it->ifa_broadaddr)->sin_addr.s_addr;
            if (!bcast || bcast == htonl(INADDR_BROADCAST)) continue;
            if (it->ifa_name && (!strncasecmp(it->ifa_name, "wlan", 4) ||
                                 !strncasecmp(it->ifa_name, "ap", 2) ||
                                 !strncasecmp(it->ifa_name, "swlan", 5))) {
                best = bcast;
                break;
            }
            if (!fallback) fallback = bcast;
        }
        freeifaddrs(ifa);
    }
    cached_bc = best ? best : fallback;
    cached_ms = now;
    has_cached = true;
    return cached_bc;
}

static uint32_t fill_guest_hostent(WWPProcess* p, WWPNetState* st, const char* name, uint32_t ipv4_net) {
    // Persistent guest hostent block (256 bytes):
    // +0: hostent (16B: h_name, h_aliases, h_addrtype, h_length, h_addr_list)
    // +16: h_aliases[1] = {0}
    // +24: h_addr_list[2] = { &addr, 0 }
    // +36: addr (4B IPv4)
    // +48: h_name string
    if (!st->hostent_va) {
        st->hostent_va = wwp_heap_alloc(p, 256, true);
    }
    if (!st->hostent_va) return 0u;
    uint8_t* mem = p->cpu.mem;
    uint32_t base = st->hostent_va;
    memset(mem + base, 0, 256);
    snprintf((char*)(mem + base + 48u), 200, "%s", (name && name[0]) ? name : "android");
    memcpy(mem + base + 36u, &ipv4_net, 4);
    mem_wr32(mem, base + 24u, base + 36u);
    mem_wr32(mem, base + 28u, 0u);
    mem_wr32(mem, base + 16u, 0u);
    mem_wr32(mem, base + 0u, base + 48u); // h_name
    mem_wr32(mem, base + 4u, base + 16u); // h_aliases
    mem_wr16(mem, base + 8u, 2u);         // AF_INET
    mem_wr16(mem, base + 10u, 4u);        // 4 bytes
    mem_wr32(mem, base + 12u, base + 24u);// h_addr_list
    return base;
}

void wwp_net_poll(WWPProcess* p) {
    WWPNetState* st = (WWPNetState*)p->net_state;
    if (!st) return;

    struct pollfd pfds[WWP_MAX_SOCKETS];
    int slots[WWP_MAX_SOCKETS];
    nfds_t nfds = 0;

    for (int i = 0; i < WWP_MAX_SOCKETS; i++) {
        WWPSocket* s = &st->socks[i];
        if (!s->used || s->fd < 0 || !s->async_hwnd || !s->async_mask) continue;
        uint32_t h = WWP_SOCK_BASE + (uint32_t)i;

        // Deliver deferred FD_CONNECT for non-blocking TCP sockets whose POSIX connect()
        // completed immediately (rc == 0 -> emulated WSAEWOULDBLOCK so w2.exe enters state 2 first).
        if (s->connect_ready_pending) {
            s->connect_ready_pending = false;
            s->connecting = false;
            s->connected = true;
            if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] poll deferred FD_CONNECT h=0x%x hwnd=0x%x\n", (int)getpid(), h, s->async_hwnd);
            if (s->async_mask & WWP_FD_CONNECT) {
                wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WWP_FD_CONNECT);
            }
            if (s->async_mask & WWP_FD_WRITE) {
                s->write_ready_pending = false;
                wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WWP_FD_WRITE);
            }
            continue;
        }

        short ev = 0;
        if (s->connecting) {
            ev |= POLLOUT;
        } else if (s->listening) {
            // Win32 WSAAsyncSelect re-enabling semantics: post FD_ACCEPT once until accept()/WSAAccept().
            if ((s->async_mask & WWP_FD_ACCEPT) && !s->accept_notified) ev |= POLLIN;
        } else if (s->type != SOCK_STREAM || s->connected) {
            // CRITICAL: Never poll an unconnected, non-listening TCP socket! On Linux, poll()
            // immediately returns POLLHUP + ENOTCONN on a freshly bound TCP socket before listen()
            // or connect(), which would fire a bogus FD_CLOSE and cause w2.exe to closesocket() it!
            // Win32 WSAAsyncSelect re-enabling semantics: post FD_READ once until recv()/recvfrom().
            // If read_notified is already set, use POLLRDHUP on TCP so buffered unread bytes do not
            // wake poll() in a livelock, while peer FIN/RST still delivers FD_CLOSE promptly.
            if ((s->async_mask & WWP_FD_READ) && !s->read_notified) {
                ev |= POLLIN;
            } else if (s->type == SOCK_STREAM && (s->async_mask & WWP_FD_CLOSE) && !s->eof_sent) {
#ifdef POLLRDHUP
                ev |= POLLRDHUP;
#endif
            }
            if ((s->async_mask & WWP_FD_WRITE) && s->write_ready_pending) ev |= POLLOUT;
        }
        if (ev) {
            pfds[nfds].fd = s->fd;
            pfds[nfds].events = ev;
            pfds[nfds].revents = 0;
            slots[nfds] = i;
            nfds++;
        }
    }
    if (nfds == 0) return;
    if (poll(pfds, nfds, 0) <= 0) return;

    for (nfds_t k = 0; k < nfds; k++) {
        short rev = pfds[k].revents;
        if (!rev) continue;
        int idx = slots[k];
        WWPSocket* s = &st->socks[idx];
        uint32_t h = WWP_SOCK_BASE + (uint32_t)idx;

        if (s->connecting && (rev & (POLLOUT | POLLERR | POLLHUP))) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &so_err, &slen);
            s->connecting = false;
            s->connected = (so_err == 0);
            if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] poll FD_CONNECT h=0x%x so_err=%d\n", (int)getpid(), h, so_err);
            if (s->async_mask & WWP_FD_CONNECT) {
                uint32_t werr = errno_to_wsa(so_err);
                wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, (werr << 16) | WWP_FD_CONNECT);
            }
            if (s->connected && (s->async_mask & WWP_FD_WRITE)) {
                s->write_ready_pending = false;
                wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WWP_FD_WRITE);
            }
            continue;
        }

        if (s->listening) {
            if ((rev & POLLIN) && (s->async_mask & WWP_FD_ACCEPT) && !s->accept_notified) {
                s->accept_notified = true;
                if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] poll FD_ACCEPT h=0x%x\n", (int)getpid(), h);
                wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WWP_FD_ACCEPT);
            }
            continue;
        }

        if ((rev & POLLOUT) && s->write_ready_pending && (s->async_mask & WWP_FD_WRITE)) {
            s->write_ready_pending = false;
            wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WWP_FD_WRITE);
        }

        short close_ev = POLLHUP | POLLERR;
#ifdef POLLRDHUP
        close_ev |= POLLRDHUP;
#endif
        if (rev & (POLLIN | close_ev)) {
            if (s->type == SOCK_STREAM) {
                char peek_b = 0;
                ssize_t pr = recv(s->fd, &peek_b, 1, MSG_PEEK | MSG_DONTWAIT);
                if (pr > 0) {
                    if ((s->async_mask & WWP_FD_READ) && !s->read_notified) {
                        s->read_notified = true;
                        wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WWP_FD_READ);
                    }
                    // If peer half-closed/reset while unread bytes remain, deliver FD_CLOSE once too.
                    if ((rev & close_ev) && !s->eof_sent && (s->async_mask & WWP_FD_CLOSE)) {
                        s->eof_sent = true;
                        wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WWP_FD_CLOSE);
                    }
                } else if (pr == 0 || (pr < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    if (!s->eof_sent && (s->async_mask & WWP_FD_CLOSE)) {
                        s->eof_sent = true;
                        uint32_t werr = (pr < 0) ? errno_to_wsa(errno) : 0u;
                        wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, (werr << 16) | WWP_FD_CLOSE);
                    }
                }
            } else {
                if ((rev & POLLIN) && (s->async_mask & WWP_FD_READ) && !s->read_notified) {
                    s->read_notified = true;
                    wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, h, WWP_FD_READ);
                }
            }
        }
    }
}

bool wwp_net_has_active_tcp(WWPProcess* p) {
    WWPNetState* st = p ? (WWPNetState*)p->net_state : NULL;
    if (!st) return false;
    for (int i = 0; i < WWP_MAX_SOCKETS; i++) {
        WWPSocket* s = &st->socks[i];
        if (!s->used || s->fd < 0 || s->type != SOCK_STREAM) continue;
        if (s->listening || s->connecting || (s->connected && !s->eof_sent)) return true;
    }
    return false;
}

int wwp_net_get_lan_rtt_ms(WWPProcess* p) {
    WWPNetState* st = p ? (WWPNetState*)p->net_state : NULL;
    if (!st) return -1;
#ifdef TCP_INFO
    int max_rtt_ms = -1;
    for (int i = 0; i < WWP_MAX_SOCKETS; i++) {
        WWPSocket* s = &st->socks[i];
        if (!s->used || s->fd < 0 || s->type != SOCK_STREAM || !s->connected || s->eof_sent) continue;
        struct tcp_info ti;
        socklen_t len = sizeof(ti);
        if (getsockopt(s->fd, IPPROTO_TCP, TCP_INFO, &ti, &len) == 0 && ti.tcpi_rtt > 0u) {
            int ms = (int)((ti.tcpi_rtt + 500u) / 1000u);
            if (ms < 1) ms = 1;
            if (ms > max_rtt_ms) max_rtt_ms = ms;
        }
    }
    return max_rtt_ms;
#else
    return -1;
#endif
}

bool wwp_net_wait_us(WWPProcess* p, int wake_fd, uint32_t timeout_us) {
    struct pollfd pfds[WWP_MAX_SOCKETS + 1];
    nfds_t nfds = 0;

    if (wake_fd >= 0) {
        pfds[nfds].fd = wake_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }

    WWPNetState* st = p ? (WWPNetState*)p->net_state : NULL;
    if (st) {
        for (int i = 0; i < WWP_MAX_SOCKETS; i++) {
            WWPSocket* s = &st->socks[i];
            if (!s->used || s->fd < 0) continue;
            if (s->connect_ready_pending) return true;
            short ev = 0;
            if (s->connecting) {
                ev |= POLLOUT;
            } else if (s->listening) {
                if ((s->async_mask & WWP_FD_ACCEPT) && !s->accept_notified) ev |= POLLIN;
            } else if (s->type == SOCK_STREAM && s->connected && !s->eof_sent) {
                // Always wake on POLLIN for connected TCP sockets even if read_notified is set,
                // because w2.exe's in-match lockstep loop (sub_4a4320) polls recv() directly!
                ev |= POLLIN;
                if ((s->async_mask & WWP_FD_WRITE) && s->write_ready_pending) ev |= POLLOUT;
            } else if (s->type != SOCK_STREAM) {
                if ((s->async_mask & WWP_FD_READ) && !s->read_notified) ev |= POLLIN;
            }
            if (ev) {
                pfds[nfds].fd = s->fd;
                pfds[nfds].events = ev;
                pfds[nfds].revents = 0;
                nfds++;
            }
        }
    }

    if (nfds == 0) {
        if (timeout_us > 0u) usleep(timeout_us);
        return false;
    }

    struct timespec ts;
    ts.tv_sec = (time_t)(timeout_us / 1000000u);
    ts.tv_nsec = (long)((timeout_us % 1000000u) * 1000u);
    int rc = ppoll(pfds, nfds, &ts, NULL);
    return rc > 0;
}

static void trim_ip_str(const char* src, char* dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    size_t len = strlen(src);
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t' || src[len - 1] == '\r' || src[len - 1] == '\n')) len--;
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static const char* wsock_resolve_ordinal(const char* name) {
    if (!name || strncmp(name, "ord_", 4) != 0) return name;
    int ord = atoi(name + 4);
    switch (ord) {
    case 1:   return "accept";
    case 2:   return "bind";
    case 3:   return "closesocket";
    case 4:   return "connect";
    case 5:   return "getpeername";
    case 6:   return "getsockname";
    case 7:   return "getsockopt";
    case 8:   return "htonl";
    case 9:   return "htons";
    case 10:  return "inet_addr";
    case 11:  return "inet_ntoa";
    case 12:  return "ioctlsocket";
    case 13:  return "listen";
    case 14:  return "ntohl";
    case 15:  return "ntohs";
    case 16:  return "recv";
    case 17:  return "recvfrom";
    case 18:  return "select";
    case 19:  return "send";
    case 20:  return "sendto";
    case 21:  return "setsockopt";
    case 22:  return "shutdown";
    case 23:  return "socket";
    case 51:  return "gethostbyaddr";
    case 52:  return "gethostbyname";
    case 57:  return "gethostname";
    case 101: return "WSAAsyncSelect";
    case 111: return "WSAGetLastError";
    case 112: return "WSASetLastError";
    case 115: return "WSAStartup";
    case 116: return "WSACleanup";
    default:  return name;
    }
}

bool wwp_net_call(WWPProcess* p, const char* dll, const char* name) {
    CpuContext* c = &p->cpu;

    if (!strcasecmp(dll, "steam_api.dll")) {
        if (!strcmp(name, "SteamAPI_RestartAppIfNecessary")) { wwp_ret(c, 1, 0); return true; }
        c->eax = 0;
        (void)pop32(c);
        return true;
    }

    if (!strcasecmp(dll, "WSOCK32.dll") || !strcasecmp(dll, "WS2_32.dll")) {
        name = wsock_resolve_ordinal(name);
        WWPNetState* st = ensure_net(p);
        if (net_trace_enabled() && strcmp(name, "htons") && strcmp(name, "htonl") && strcmp(name, "ntohs") && strcmp(name, "ntohl") && strcmp(name, "ioctlsocket")) {
            fprintf(stderr, "[NET pid=%d] CALL %s(a0=0x%x, a1=0x%x, a2=0x%x)\n",
                    (int)getpid(), name, wwp_arg(c, 0), wwp_arg(c, 1), wwp_arg(c, 2));
        }

        if (!strcmp(name, "WSAStartup")) {
            uint32_t lp = wwp_arg(c, 1);
            if (lp) {
                memset(c->mem + lp, 0, 400);
                mem_wr16(c->mem, lp + 0u, 0x0202u);
                mem_wr16(c->mem, lp + 2u, 0x0202u);
                strcpy((char*)(c->mem + lp + 4u), "WinSock 2.0");
                strcpy((char*)(c->mem + lp + 261u), "Running");
            }
            st->wsa_last_error = 0u;
            wwp_ret(c, 2, 0u);
            return true;
        }
        if (!strcmp(name, "WSACleanup")) { wwp_ret(c, 0, 0u); return true; }
        if (!strcmp(name, "WSAGetLastError")) { wwp_ret(c, 0, st->wsa_last_error); return true; }
        if (!strcmp(name, "WSASetLastError")) { st->wsa_last_error = wwp_arg(c, 0); wwp_ret(c, 1, 0u); return true; }

        if (!strcmp(name, "htons") || !strcmp(name, "ntohs")) {
            uint32_t v = wwp_arg(c, 0) & 0xffffu;
            wwp_ret(c, 1, ((v & 0xffu) << 8) | ((v >> 8) & 0xffu));
            return true;
        }
        if (!strcmp(name, "htonl") || !strcmp(name, "ntohl")) {
            uint32_t v = wwp_arg(c, 0);
            wwp_ret(c, 1, ((v & 0xffu) << 24) | ((v & 0xff00u) << 8) | ((v >> 8) & 0xff00u) | ((v >> 24) & 0xffu));
            return true;
        }
        if (!strcmp(name, "inet_addr")) {
            uint32_t s_va = wwp_arg(c, 0);
            char trimmed[128];
            trim_ip_str(s_va ? (const char*)(c->mem + s_va) : "", trimmed, sizeof(trimmed));
            struct in_addr ia;
            if (trimmed[0] && inet_pton(AF_INET, trimmed, &ia) == 1) {
                wwp_ret(c, 1, (uint32_t)ia.s_addr);
            } else {
                wwp_ret(c, 1, 0xffffffffu);
            }
            return true;
        }
        if (!strcmp(name, "inet_ntoa")) {
            struct in_addr ia;
            ia.s_addr = wwp_arg(c, 0);
            if (!st->ntoa_va) st->ntoa_va = wwp_heap_alloc(p, 32, true);
            if (st->ntoa_va) {
                if (!inet_ntop(AF_INET, &ia, (char*)(c->mem + st->ntoa_va), 32)) {
                    strcpy((char*)(c->mem + st->ntoa_va), "0.0.0.0");
                }
            }
            wwp_ret(c, 1, st->ntoa_va);
            return true;
        }
        if (!strcmp(name, "gethostname")) {
            uint32_t buf = wwp_arg(c, 0), len = wwp_arg(c, 1);
            if (buf && len > 0) snprintf((char*)(c->mem + buf), len, "android");
            wwp_ret(c, 2, 0u);
            return true;
        }
        if (!strcmp(name, "gethostbyname")) {
            uint32_t nm_va = wwp_arg(c, 0);
            char nm[192];
            trim_ip_str(nm_va ? (const char*)(c->mem + nm_va) : "", nm, sizeof(nm));
            char hname[128] = {0};
            gethostname(hname, sizeof(hname) - 1);
            if (!nm[0] || !strcasecmp(nm, "android") || !strcasecmp(nm, "localhost") ||
                (hname[0] && !strcasecmp(nm, hname))) {
                uint32_t ip = find_local_wifi_ipv4();
                st->wsa_last_error = 0u;
                wwp_ret(c, 1, fill_guest_hostent(p, st, nm[0] ? nm : "android", ip));
                return true;
            }
            struct in_addr ia;
            if (inet_pton(AF_INET, nm, &ia) == 1) {
                st->wsa_last_error = 0u;
                wwp_ret(c, 1, fill_guest_hostent(p, st, nm, ia.s_addr));
                return true;
            }
            struct addrinfo hints, *res = NULL;
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;
            if (getaddrinfo(nm, NULL, &hints, &res) == 0 && res) {
                uint32_t ip = ((const struct sockaddr_in*)res->ai_addr)->sin_addr.s_addr;
                freeaddrinfo(res);
                st->wsa_last_error = 0u;
                wwp_ret(c, 1, fill_guest_hostent(p, st, nm, ip));
                return true;
            }
            st->wsa_last_error = 11001u; // WSAHOST_NOT_FOUND
            wwp_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "socket")) {
            int af = (int)wwp_arg(c, 0);
            int type = (int)wwp_arg(c, 1);
            int proto = (int)wwp_arg(c, 2);
            int p_af = (af == 2) ? AF_INET : af;
            int p_type = (type == 1) ? SOCK_STREAM : (type == 2 ? SOCK_DGRAM : type);
            int fd = socket(p_af, p_type, proto);
            if (fd < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 3, WWP_INVALID_SOCKET);
                return true;
            }
            int one = 1;
            (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            if (p_type == SOCK_STREAM) {
                apply_low_latency_tcp_opts(fd);
            } else if (p_type == SOCK_DGRAM) {
                (void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
            }
            uint32_t h = alloc_sock_slot(st, fd, p_type);
            if (h == WWP_INVALID_SOCKET) {
                close(fd);
                st->wsa_last_error = 10024u; // WSAEMFILE
            } else {
                st->wsa_last_error = 0u;
            }
            wwp_ret(c, 3, h);
            return true;
        }
        if (!strcmp(name, "closesocket")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            if (s) {
                close(s->fd);
                memset(s, 0, sizeof(*s));
                s->fd = -1;
            }
            st->wsa_last_error = 0u;
            wwp_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "shutdown")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            int how = (int)wwp_arg(c, 1);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 2, 0xffffffffu); return true; }
            int p_how = (how == 0) ? SHUT_RD : (how == 1 ? SHUT_WR : SHUT_RDWR);
            if (shutdown(s->fd, p_how) < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 2, 0xffffffffu);
            } else {
                st->wsa_last_error = 0u;
                wwp_ret(c, 2, 0u);
            }
            return true;
        }
        if (!strcmp(name, "bind")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t addr_va = wwp_arg(c, 1);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 3, 0xffffffffu); return true; }
            struct sockaddr_in sa;
            read_guest_sockaddr_in(c->mem, addr_va, &sa);
            if (sa.sin_addr.s_addr == htonl(INADDR_ANY)) {
                uint32_t override_ip = env_ipv4("WWP_BIND_IP");
                if (override_ip) sa.sin_addr.s_addr = override_ip;
            }
            if (bind(s->fd, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
                if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] bind h=0x%x ip=%s port=%u FAIL err=%d\n", (int)getpid(), wwp_arg(c, 0), inet_ntoa(sa.sin_addr), ntohs(sa.sin_port), errno);
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 3, 0xffffffffu);
            } else {
                if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] bind h=0x%x ip=%s port=%u OK\n", (int)getpid(), wwp_arg(c, 0), inet_ntoa(sa.sin_addr), ntohs(sa.sin_port));
                st->wsa_last_error = 0u;
                wwp_ret(c, 3, 0u);
            }
            return true;
        }
        if (!strcmp(name, "listen")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            int backlog = (int)wwp_arg(c, 1);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 2, 0xffffffffu); return true; }
            if (listen(s->fd, backlog > 0 ? backlog : 8) < 0) {
                if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] listen h=0x%x FAIL err=%d\n", (int)getpid(), wwp_arg(c, 0), errno);
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 2, 0xffffffffu);
            } else {
                if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] listen h=0x%x OK\n", (int)getpid(), wwp_arg(c, 0));
                s->listening = true;
                st->wsa_last_error = 0u;
                wwp_ret(c, 2, 0u);
            }
            return true;
        }
        if (!strcmp(name, "accept")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t addr_va = wwp_arg(c, 1), addrlen_va = wwp_arg(c, 2);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 3, WWP_INVALID_SOCKET); return true; }
            s->accept_notified = false;
            struct sockaddr_in sa;
            socklen_t slen = sizeof(sa);
            int cfd = accept(s->fd, (struct sockaddr*)&sa, &slen);
            if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] WSAAccept h=0x%x -> cfd=%d err=%d\n", (int)getpid(), wwp_arg(c, 0), cfd, cfd < 0 ? errno : 0);
            if (cfd < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 3, WWP_INVALID_SOCKET);
                return true;
            }
            uint32_t nh = alloc_sock_slot(st, cfd, SOCK_STREAM);
            if (nh == WWP_INVALID_SOCKET) {
                close(cfd);
                st->wsa_last_error = 10024u;
                wwp_ret(c, 3, WWP_INVALID_SOCKET);
                return true;
            }
            WWPSocket* ns = get_sock(st, nh);
            if (ns) {
                apply_low_latency_tcp_opts(cfd);
                ns->connected = true;
                ns->nonblock = s->nonblock;
                set_fd_nonblock(cfd, ns->nonblock);
                ns->async_hwnd = s->async_hwnd;
                ns->async_msg = s->async_msg;
                ns->async_mask = s->async_mask;
                ns->write_ready_pending = ((ns->async_mask & WWP_FD_WRITE) != 0u);
            }
            write_guest_sockaddr_in(c->mem, addr_va, addrlen_va, &sa);
            st->wsa_last_error = 0u;
            wwp_ret(c, 3, nh);
            return true;
        }
        if (!strcmp(name, "WSAAccept")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t addr_va = wwp_arg(c, 1), addrlen_va = wwp_arg(c, 2);
            uint32_t cond_va = wwp_arg(c, 3), cb_data = wwp_arg(c, 4);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 5, WWP_INVALID_SOCKET); return true; }
            s->accept_notified = false;
            struct sockaddr_in sa;
            socklen_t slen = sizeof(sa);
            int cfd = accept(s->fd, (struct sockaddr*)&sa, &slen);
            if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] WSAAccept h=0x%x -> cfd=%d err=%d\n", (int)getpid(), wwp_arg(c, 0), cfd, cfd < 0 ? errno : 0);
            if (cfd < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 5, WWP_INVALID_SOCKET);
                return true;
            }
            if (cond_va) {
                // LPCONDITIONPROC(lpCallerId, lpCallerData, lpSQOS, lpGQOS, lpCalleeId, lpCalleeData, g, dwCallbackData)
                uint32_t saved_esp = c->esp;
                push32(c, cb_data);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0u);
                push32(c, 0xdeadf021u);
                recomp_dispatch(c, cond_va);
                uint32_t verdict = c->eax;
                c->esp = saved_esp;
                if (verdict == 1u) { // CF_REJECT
                    close(cfd);
                    st->wsa_last_error = 10061u;
                    wwp_ret(c, 5, WWP_INVALID_SOCKET);
                    return true;
                }
            }
            uint32_t nh = alloc_sock_slot(st, cfd, SOCK_STREAM);
            if (nh == WWP_INVALID_SOCKET) {
                close(cfd);
                st->wsa_last_error = 10024u;
                wwp_ret(c, 5, WWP_INVALID_SOCKET);
                return true;
            }
            WWPSocket* ns = get_sock(st, nh);
            if (ns) {
                apply_low_latency_tcp_opts(cfd);
                ns->connected = true;
                ns->nonblock = s->nonblock;
                set_fd_nonblock(cfd, ns->nonblock);
                ns->async_hwnd = s->async_hwnd;
                ns->async_msg = s->async_msg;
                ns->async_mask = s->async_mask;
                ns->write_ready_pending = ((ns->async_mask & WWP_FD_WRITE) != 0u);
            }
            write_guest_sockaddr_in(c->mem, addr_va, addrlen_va, &sa);
            st->wsa_last_error = 0u;
            wwp_ret(c, 5, nh);
            return true;
        }
        if (!strcmp(name, "connect")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t addr_va = wwp_arg(c, 1);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 3, 0xffffffffu); return true; }
            struct sockaddr_in sa;
            read_guest_sockaddr_in(c->mem, addr_va, &sa);
            s->eof_sent = false;
            s->read_notified = false;
            s->connect_ready_pending = false;
            int rc = connect(s->fd, (struct sockaddr*)&sa, sizeof(sa));
            if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] connect h=0x%x ip=%s port=%u nb=%d rc=%d errno=%d\n", (int)getpid(), wwp_arg(c, 0), inet_ntoa(sa.sin_addr), ntohs(sa.sin_port), (int)s->nonblock, rc, errno);
            if (rc == 0) {
                // w2.exe (0x497e7f & 0x498d51) treats connect()==0 on a non-blocking TCP socket
                // as failure and only sets state=CONNECTING(2) on SOCKET_ERROR + WSAEWOULDBLOCK.
                // Defer FD_CONNECT to wwp_net_poll() so w2.exe cleanly transitions 0 -> 2 -> 3.
                if (s->nonblock && s->type == SOCK_STREAM) {
                    s->connecting = false;
                    s->connected = true;
                    s->connect_ready_pending = true;
                    st->wsa_last_error = 10035u; // WSAEWOULDBLOCK
                    wwp_ret(c, 3, 0xffffffffu);
                } else {
                    s->connecting = false;
                    s->connected = true;
                    if (s->async_hwnd && (s->async_mask & WWP_FD_CONNECT)) {
                        wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, wwp_arg(c, 0), WWP_FD_CONNECT);
                    }
                    if (s->async_hwnd && (s->async_mask & WWP_FD_WRITE)) {
                        wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, wwp_arg(c, 0), WWP_FD_WRITE);
                    }
                    st->wsa_last_error = 0u;
                    wwp_ret(c, 3, 0u);
                }
            } else if (errno == EINPROGRESS || errno == EAGAIN) {
                s->connecting = true;
                s->connected = false;
                st->wsa_last_error = 10035u; // WSAEWOULDBLOCK
                wwp_ret(c, 3, 0xffffffffu);
            } else {
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 3, 0xffffffffu);
            }
            return true;
        }
        if (!strcmp(name, "getsockname") || !strcmp(name, "getpeername")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t addr_va = wwp_arg(c, 1), len_va = wwp_arg(c, 2);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 3, 0xffffffffu); return true; }
            struct sockaddr_in sa;
            socklen_t slen = sizeof(sa);
            int rc = !strcmp(name, "getsockname")
                ? getsockname(s->fd, (struct sockaddr*)&sa, &slen)
                : getpeername(s->fd, (struct sockaddr*)&sa, &slen);
            if (rc < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 3, 0xffffffffu);
            } else {
                write_guest_sockaddr_in(c->mem, addr_va, len_va, &sa);
                st->wsa_last_error = 0u;
                wwp_ret(c, 3, 0u);
            }
            return true;
        }
        if (!strcmp(name, "ioctlsocket")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t cmd = wwp_arg(c, 1), argp_va = wwp_arg(c, 2);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 3, 0xffffffffu); return true; }
            if (cmd == 0x8004667eu) { // FIONBIO
                bool nb = argp_va ? (mem_rd32(c->mem, argp_va) != 0u) : false;
                s->nonblock = nb;
                set_fd_nonblock(s->fd, nb);
                st->wsa_last_error = 0u;
                wwp_ret(c, 3, 0u);
            } else if (cmd == 0x4004667fu) { // FIONREAD
                int avail = 0;
                (void)ioctl(s->fd, FIONREAD, &avail);
                if (argp_va) mem_wr32(c->mem, argp_va, (uint32_t)(avail > 0 ? avail : 0));
                st->wsa_last_error = 0u;
                wwp_ret(c, 3, 0u);
            } else {
                st->wsa_last_error = 0u;
                wwp_ret(c, 3, 0u);
            }
            return true;
        }
        if (!strcmp(name, "getsockopt")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t level = wwp_arg(c, 1), optname = wwp_arg(c, 2), optval_va = wwp_arg(c, 3), optlen_va = wwp_arg(c, 4);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 5, 0xffffffffu); return true; }
            int val = 0;
            socklen_t slen = sizeof(val);
            int rc = 0;
            if (level == 0xffffu) { // SOL_SOCKET
                if (optname == 0x1007u) { // SO_ERROR
                    rc = getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &val, &slen);
                    if (rc == 0) val = (int)errno_to_wsa(val);
                } else if (optname == 0x1008u) { // SO_TYPE
                    val = (s->type == SOCK_DGRAM) ? 2 : 1;
                } else if (optname == 0x0020u) { // SO_BROADCAST
                    rc = getsockopt(s->fd, SOL_SOCKET, SO_BROADCAST, &val, &slen);
                } else if (optname == 0x0004u) { // SO_REUSEADDR
                    rc = getsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &val, &slen);
                }
            }
            if (rc < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 5, 0xffffffffu);
            } else {
                if (optval_va) mem_wr32(c->mem, optval_va, (uint32_t)val);
                if (optlen_va) mem_wr32(c->mem, optlen_va, 4u);
                st->wsa_last_error = 0u;
                wwp_ret(c, 5, 0u);
            }
            return true;
        }
        if (!strcmp(name, "setsockopt")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t level = wwp_arg(c, 1), optname = wwp_arg(c, 2), optval_va = wwp_arg(c, 3), optlen = wwp_arg(c, 4);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 5, 0xffffffffu); return true; }
            int val = (optval_va && optlen >= 4u) ? (int)mem_rd32(c->mem, optval_va)
                    : ((optval_va && optlen >= 1u) ? (int)mem_rd8(c->mem, optval_va) : 1);
            if (level == 0xffffu) { // SOL_SOCKET
                if (optname == 0x0004u) setsockopt(s->fd, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val));
                else if (optname == 0x0020u) setsockopt(s->fd, SOL_SOCKET, SO_BROADCAST, &val, sizeof(val));
                else if (optname == 0x1001u) setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, &val, sizeof(val));
                else if (optname == 0x1002u) setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, &val, sizeof(val));
                else if (optname == 0x0008u) setsockopt(s->fd, SOL_SOCKET, SO_KEEPALIVE, &val, sizeof(val));
            } else if (level == 6u && optname == 1u) { // IPPROTO_TCP + TCP_NODELAY
                setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &val, sizeof(val));
            }
            st->wsa_last_error = 0u;
            wwp_ret(c, 5, 0u);
            return true;
        }
        if (!strcmp(name, "WSAAsyncSelect")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t hwnd = wwp_arg(c, 1), wmsg = wwp_arg(c, 2), lev = wwp_arg(c, 3);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 4, 0xffffffffu); return true; }
            s->async_hwnd = hwnd;
            s->async_msg = wmsg;
            s->async_mask = lev;
            s->read_notified = false;
            s->accept_notified = false;
            if (lev != 0u) {
                s->nonblock = true;
                set_fd_nonblock(s->fd, true);
                if ((lev & WWP_FD_WRITE) && s->connected) s->write_ready_pending = true;
            }
            st->wsa_last_error = 0u;
            wwp_ret(c, 4, 0u);
            return true;
        }
        if (!strcmp(name, "send")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t buf_va = wwp_arg(c, 1), len = wwp_arg(c, 2);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 4, 0xffffffffu); return true; }
            ssize_t r = send(s->fd, c->mem + buf_va, len, MSG_NOSIGNAL);
            if (net_trace_enabled()) fprintf(stderr, "[NET pid=%d] send h=0x%x len=%u -> %zd (err=%d)\n", (int)getpid(), wwp_arg(c, 0), len, r, r < 0 ? errno : 0);
            if (r < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                if (st->wsa_last_error == 10035u) s->write_ready_pending = true;
                wwp_ret(c, 4, 0xffffffffu);
            } else {
                st->wsa_last_error = 0u;
                wwp_ret(c, 4, (uint32_t)r);
            }
            return true;
        }
        if (!strcmp(name, "recv")) {
            uint32_t sock_h = wwp_arg(c, 0);
            WWPSocket* s = get_sock(st, sock_h);
            uint32_t buf_va = wwp_arg(c, 1), len = wwp_arg(c, 2), flags = wwp_arg(c, 3);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 4, 0xffffffffu); return true; }
            int pflags = (flags & 2u) ? MSG_PEEK : 0;
            if (!(pflags & MSG_PEEK)) s->read_notified = false;
            ssize_t r = recv(s->fd, c->mem + buf_va, len, pflags);
            if (net_trace_enabled() && (r > 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK))) fprintf(stderr, "[NET pid=%d] recv h=0x%x len=%u -> %zd (err=%d)\n", (int)getpid(), sock_h, len, r, r < 0 ? errno : 0);
            if (r < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 4, 0xffffffffu);
            } else {
                if (s->type == SOCK_STREAM && r > 0 && !(pflags & MSG_PEEK)) {
#ifdef TCP_QUICKACK
                    int one = 1;
                    (void)setsockopt(s->fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
                    if (s->async_hwnd && (s->async_mask & WWP_FD_READ)) {
                        int avail = 0;
                        if (ioctl(s->fd, FIONREAD, &avail) == 0 && avail > 0) {
                            s->read_notified = true;
                            wwp_post_msg_priority(p, s->async_hwnd, s->async_msg, sock_h, WWP_FD_READ);
                        }
                    }
                }
                st->wsa_last_error = 0u;
                wwp_ret(c, 4, (uint32_t)r);
            }
            return true;
        }
        if (!strcmp(name, "sendto")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t buf_va = wwp_arg(c, 1), len = wwp_arg(c, 2), to_va = wwp_arg(c, 4);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 6, 0xffffffffu); return true; }
            struct sockaddr_in sa;
            read_guest_sockaddr_in(c->mem, to_va, &sa);
            uint32_t env_bc = (s->type == SOCK_DGRAM && sa.sin_addr.s_addr == htonl(INADDR_BROADCAST))
                ? env_ipv4("WWP_BCAST_IP") : 0u;
            ssize_t r = -1;
            if (env_bc) {
                struct sockaddr_in bsa = sa;
                bsa.sin_addr.s_addr = env_bc;
                r = sendto(s->fd, c->mem + buf_va, len, MSG_NOSIGNAL, (struct sockaddr*)&bsa, sizeof(bsa));
            } else {
                r = sendto(s->fd, c->mem + buf_va, len, MSG_NOSIGNAL, (struct sockaddr*)&sa, sizeof(sa));
                // On Android phones with mobile data + Wi-Fi or hotspot active, 255.255.255.255
                // broadcasts can miss the Wi-Fi LAN interface; mirror onto the Wi-Fi subnet broadcast!
                if (s->type == SOCK_DGRAM && sa.sin_addr.s_addr == htonl(INADDR_BROADCAST)) {
                    uint32_t wb = find_wifi_broadcast_ipv4();
                    if (wb) {
                        struct sockaddr_in bsa = sa;
                        bsa.sin_addr.s_addr = wb;
                        ssize_t r2 = sendto(s->fd, c->mem + buf_va, len, MSG_NOSIGNAL, (struct sockaddr*)&bsa, sizeof(bsa));
                        if (r < 0 && r2 >= 0) r = r2;
                    }
                }
            }
            if (r < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                if (st->wsa_last_error == 10035u) s->write_ready_pending = true;
                wwp_ret(c, 6, 0xffffffffu);
            } else {
                st->wsa_last_error = 0u;
                wwp_ret(c, 6, (uint32_t)r);
            }
            return true;
        }
        if (!strcmp(name, "recvfrom")) {
            WWPSocket* s = get_sock(st, wwp_arg(c, 0));
            uint32_t buf_va = wwp_arg(c, 1), len = wwp_arg(c, 2), flags = wwp_arg(c, 3), from_va = wwp_arg(c, 4), fromlen_va = wwp_arg(c, 5);
            if (!s) { st->wsa_last_error = 10038u; wwp_ret(c, 6, 0xffffffffu); return true; }
            int pflags = (flags & 2u) ? MSG_PEEK : 0;
            if (!(pflags & MSG_PEEK)) s->read_notified = false;
            struct sockaddr_in sa;
            socklen_t slen = sizeof(sa);
            ssize_t r = recvfrom(s->fd, c->mem + buf_va, len, pflags, (struct sockaddr*)&sa, &slen);
            if (r < 0) {
                st->wsa_last_error = errno_to_wsa(errno);
                wwp_ret(c, 6, 0xffffffffu);
            } else {
                write_guest_sockaddr_in(c->mem, from_va, fromlen_va, &sa);
                st->wsa_last_error = 0u;
                wwp_ret(c, 6, (uint32_t)r);
            }
            return true;
        }
        return false;
    }

    if (!strcasecmp(dll, "IPHLPAPI.DLL")) {
        if (!strcmp(name, "GetNetworkParams")) {
            uint32_t pfi = wwp_arg(c, 0), plen = wwp_arg(c, 1);
            uint32_t need = 592u;
            if (!plen) { wwp_ret(c, 2, 87u); return true; }
            uint32_t avail = mem_rd32(c->mem, plen);
            mem_wr32(c->mem, plen, need);
            if (!pfi || avail < need) { wwp_ret(c, 2, 111u); return true; } // ERROR_BUFFER_OVERFLOW
            memset(c->mem + pfi, 0, need);
            snprintf((char*)(c->mem + pfi), 128, "wwp-android");
            wwp_ret(c, 2, 0u);
            return true;
        }
        if (!strcmp(name, "GetIpAddrTable")) {
            uint32_t ptbl = wwp_arg(c, 0), plen = wwp_arg(c, 1);
            uint32_t need = 4u + 24u;
            if (!plen) { wwp_ret(c, 3, 87u); return true; }
            uint32_t avail = mem_rd32(c->mem, plen);
            mem_wr32(c->mem, plen, need);
            if (!ptbl || avail < need) { wwp_ret(c, 3, 122u); return true; } // ERROR_INSUFFICIENT_BUFFER
            uint32_t ip = find_local_wifi_ipv4();
            memset(c->mem + ptbl, 0, need);
            mem_wr32(c->mem, ptbl + 0u, 1u);   // dwNumEntries = 1
            mem_wr32(c->mem, ptbl + 4u, ip);   // dwAddr
            mem_wr32(c->mem, ptbl + 8u, 1u);   // dwIndex
            mem_wr32(c->mem, ptbl + 12u, 0x00ffffffu); // dwMask
            mem_wr32(c->mem, ptbl + 16u, 1u);  // dwBCastAddr
            mem_wr32(c->mem, ptbl + 20u, 65535u);
            wwp_ret(c, 3, 0u);
            return true;
        }
        return false;
    }

    if (!strcasecmp(dll, "WININET.dll")) {
        if (!strcmp(name, "InternetOpenA")) { wwp_ret(c, 5, 0); return true; }
        if (!strcmp(name, "InternetConnectA")) { wwp_ret(c, 8, 0); return true; }
        if (!strcmp(name, "HttpOpenRequestA")) { wwp_ret(c, 8, 0); return true; }
        if (!strcmp(name, "HttpSendRequestA")) { wwp_ret(c, 5, 0); return true; }
        if (!strcmp(name, "HttpQueryInfoA")) { wwp_ret(c, 5, 0); return true; }
        if (!strcmp(name, "InternetReadFile")) { wwp_ret(c, 4, 0); return true; }
        if (!strcmp(name, "InternetCloseHandle")) { wwp_ret(c, 1, 1); return true; }
        return false;
    }
    return false;
}
