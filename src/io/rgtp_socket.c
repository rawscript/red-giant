/**
 * @file rgtp_socket.c
 * @brief RGTP socket creation, binding, and I/O backend selection.
 *
 * Creates a UDP socket (IPv4/IPv6 dual-stack) or an AF_PACKET raw Ethernet
 * socket, selects the appropriate I/O backend (io_uring, IOCP, sendmmsg,
 * or plain sendto/recvfrom), and wraps it in an opaque rgtp_socket_t handle.
 *
 * Requirements: 9.8, 12.3, 12.4, 21.4
 */

#include "rgtp/rgtp.h"
#include "rgtp_io_internal.h"
#include "../core/rgtp_alloc_internal.h"

#include <string.h>
#include <stdlib.h>
#include <errno.h>

#ifdef _WIN32
   /* socket_fd_t, INVALID_SOCKET_FD, CLOSE_SOCKET provided by rgtp_io_internal.h */
#else
#  include <fcntl.h>
#  ifdef RGTP_ENABLE_RAW_ETHERNET
#    include <net/if.h>
#    include <linux/if_packet.h>
#    include <linux/if_ether.h>
#    include <sys/ioctl.h>
#  endif
#endif

/* ── Helpers ────────────────────────────────────────────────────────────── */

static int set_nonblocking(socket_fd_t fd)
{
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket(fd, FIONBIO, &mode) == 0 ? 0 : -1;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
}

static int set_reuseaddr(socket_fd_t fd)
{
    int opt = 1;
#ifdef _WIN32
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
                      (const char*)&opt, sizeof(opt));
#else
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif
}

/* ── UDP socket creation ────────────────────────────────────────────────── */

static rgtp_error_t create_udp_socket(const rgtp_config_t *cfg,
                                       socket_fd_t *out_fd,
                                       uint16_t    *out_port)
{
    /* Windows runners frequently disable IPv6 loopback/dual-stack even when
     * AF_INET6 creation succeeds.  Prefer the universally available IPv4
     * path there; Unix platforms retain IPv6-first dual-stack behavior. */
#ifdef _WIN32
    socket_fd_t fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int         family = AF_INET;
    if (fd == INVALID_SOCKET_FD) {
        fd = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        family = AF_INET6;
    }
#else
    /* Try IPv6 dual-stack first, fall back to IPv4 */
    socket_fd_t fd = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    int         family = AF_INET6;

    if (fd == INVALID_SOCKET_FD) {
        fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        family = AF_INET;
    }
#endif
    if (fd == INVALID_SOCKET_FD) return RGTP_ERR_SOCKET;

    /* Enable dual-stack on IPv6 socket */
    if (family == AF_INET6) {
        int off = 0;
#ifdef _WIN32
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&off, sizeof(off));
#else
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
#endif
    }

    set_reuseaddr(fd);
    /* A pull request can produce a full window in one burst.  Keep enough
     * queueing headroom for a default 64-chunk window on loopback and on
     * hosts whose platform default receive queue is smaller than that burst. */
    int udp_buffer_size = 1024 * 1024;
#ifdef _WIN32
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char*)&udp_buffer_size,
                     sizeof(udp_buffer_size));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (const char*)&udp_buffer_size,
                     sizeof(udp_buffer_size));
#else
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &udp_buffer_size,
                     sizeof(udp_buffer_size));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &udp_buffer_size,
                     sizeof(udp_buffer_size));
#endif
    /* RGTP's current transfer loop is synchronous and applies SO_RCVTIMEO
     * immediately before each receive.  A non-blocking descriptor causes an
     * immediate would-block result that is indistinguishable from a real
     * timeout, so leave UDP sockets blocking until an async backend owns I/O. */

    /* Bind to configured port (0 = auto-assign) */
    uint16_t port = (cfg && cfg->port) ? cfg->port : 0;

    if (family == AF_INET6) {
        struct sockaddr_in6 addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin6_family = AF_INET6;
        addr.sin6_addr   = in6addr_any;
        addr.sin6_port   = htons(port);
        if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
            CLOSE_SOCKET(fd);
            return RGTP_ERR_SOCKET;
        }
        /* Retrieve actual port */
        socklen_t len = sizeof(addr);
        getsockname(fd, (struct sockaddr*)&addr, &len);
        *out_port = ntohs(addr.sin6_port);
    } else {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port        = htons(port);
        if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
            CLOSE_SOCKET(fd);
            return RGTP_ERR_SOCKET;
        }
        socklen_t len = sizeof(addr);
        getsockname(fd, (struct sockaddr*)&addr, &len);
        *out_port = ntohs(addr.sin_port);
    }

    *out_fd = fd;
    return RGTP_OK;
}

/* ── Raw Ethernet socket creation ───────────────────────────────────────── */

#ifdef RGTP_ENABLE_RAW_ETHERNET

static rgtp_error_t create_raweth_socket(const rgtp_config_t *cfg,
                                          socket_fd_t *out_fd)
{
#ifdef _WIN32
    /* Windows requires WinPcap/Npcap — not implemented in this stub */
    (void)cfg; (void)out_fd;
    return RGTP_ERR_NOT_SUPPORTED;
#else
    /* AF_PACKET / SOCK_DGRAM — EtherType 0x88B5 (local/experimental) */
    socket_fd_t fd = socket(AF_PACKET, SOCK_DGRAM, htons(0x88B5));
    if (fd == INVALID_SOCKET_FD) return RGTP_ERR_SOCKET;

    /* Bind to the specified interface */
    const char *iface = (cfg && cfg->eth_iface[0])
                        ? (const char*)cfg->eth_iface : "eth0";

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, iface, IFNAMSIZ - 1);

    if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
        close(fd);
        return RGTP_ERR_SOCKET;
    }

    struct sockaddr_ll sll;
    memset(&sll, 0, sizeof(sll));
    sll.sll_family   = AF_PACKET;
    sll.sll_protocol = htons(0x88B5);
    sll.sll_ifindex  = ifr.ifr_ifindex;

    if (bind(fd, (struct sockaddr*)&sll, sizeof(sll)) != 0) {
        close(fd);
        return RGTP_ERR_SOCKET;
    }

    set_nonblocking(fd);
    *out_fd = fd;
    return RGTP_OK;
#endif
}

#endif /* RGTP_ENABLE_RAW_ETHERNET */

/* ── Backend selection ──────────────────────────────────────────────────── */

static rgtp_io_backend_t select_backend(bool raw_ethernet)
{
    if (raw_ethernet) return RGTP_IO_RAWETH;

#ifdef _WIN32
    /* The synchronous transport loop owns recvfrom().  Do not post IOCP
     * receives until that loop is completion-port driven, otherwise the IOCP
     * queue consumes datagrams before RGTP can parse them. */
    return RGTP_IO_BASIC;
#elif defined(RGTP_ENABLE_IOURING)
    /* io_uring requires kernel 5.1+ — checked at runtime */
    return RGTP_IO_IOURING;
#elif defined(__linux__)
    return RGTP_IO_SENDMMSG;
#else
    return RGTP_IO_BASIC;
#endif
}

/* ── Public API ─────────────────────────────────────────────────────────── */

rgtp_error_t rgtp_socket_create(const rgtp_config_t *cfg,
                                 rgtp_socket_t      **out)
{
    if (!out) return RGTP_ERR_INVALID_ARG;

    /* Validate FEC parameters if provided */
    if (cfg && cfg->fec_enabled) {
        /* FEC parameters must be valid: 1 <= k < n <= 255 */
        uint8_t fec_k = cfg->fec_k ? cfg->fec_k : 223;
        uint8_t fec_n = cfg->fec_n ? cfg->fec_n : 255;
        
        if (fec_k == 0 || fec_n == 0 || fec_k >= fec_n || fec_n > 255) {
            return RGTP_ERR_INVALID_ARG;
        }
        
        /* Chunk size must accommodate FEC data symbols */
        uint32_t chunk_size = cfg->chunk_size ? cfg->chunk_size : 1200;
        if (chunk_size > 65507) {
            return RGTP_ERR_INVALID_ARG;
        }
    }

    struct rgtp_socket_s *sock = rgtp_malloc(sizeof(*sock));
    if (!sock) return RGTP_ERR_NOMEM;
    memset(sock, 0, sizeof(*sock));

    if (cfg) {
        sock->config = *cfg;
    }
    sock->adapter = cfg ? cfg->adapter : RGTP_ADAPTER_UDP;
    if (sock->adapter != RGTP_ADAPTER_UDP &&
        sock->adapter != RGTP_ADAPTER_KISS_AX25 &&
        sock->adapter != RGTP_ADAPTER_CCSDS_UDP) {
        rgtp_free(sock);
        return RGTP_ERR_INVALID_ARG;
    }

    bool raw_eth = cfg && cfg->raw_ethernet;
    sock->is_raw_ethernet = raw_eth;
    sock->backend = select_backend(raw_eth);

    rgtp_error_t err;

#ifdef RGTP_ENABLE_RAW_ETHERNET
    if (raw_eth) {
        err = create_raweth_socket(cfg, &sock->fd);
        if (err != RGTP_OK) {
            rgtp_free(sock);
            return err;
        }
        sock->bound_port = 0;
        *out = sock;
        return RGTP_OK;
    }
#else
    if (raw_eth) {
        rgtp_free(sock);
        return RGTP_ERR_NOT_SUPPORTED;
    }
#endif

    err = create_udp_socket(cfg, &sock->fd, &sock->bound_port);
    if (err != RGTP_OK) {
        rgtp_free(sock);
        return err;
    }

    /* A backend is selected only after its runtime initialisation succeeds.
     * This prevents a socket from advertising IOCP/io_uring while all I/O is
     * still using the basic path. */
#if defined(RGTP_ENABLE_IOURING) && !defined(_WIN32)
    if (sock->backend == RGTP_IO_IOURING && rgtp_iouring_init() != RGTP_OK) {
        sock->backend = RGTP_IO_SENDMMSG;
    }
#endif

    /* Enable GSO on Linux when available */
#if defined(__linux__) && defined(UDP_SEGMENT)
    if (sock->backend == RGTP_IO_SENDMMSG) {
        uint16_t seg = cfg ? (uint16_t)cfg->chunk_size : 1200;
        if (seg == 0) seg = 1200;
        rgtp_socket_enable_gso(sock->fd, seg);
    }
#endif

    *out = sock;
    return RGTP_OK;
}

void rgtp_socket_destroy(rgtp_socket_t *sock)
{
    if (!sock) return;
    if (sock->transport_destroy) {
        sock->transport_destroy(sock);
    }
    if (sock->fd != INVALID_SOCKET_FD) {
        CLOSE_SOCKET(sock->fd);
        sock->fd = INVALID_SOCKET_FD;
    }
#if defined(RGTP_ENABLE_IOURING) && !defined(_WIN32)
    if (sock->backend == RGTP_IO_IOURING) rgtp_iouring_cleanup();
#endif
    rgtp_free(sock);
}

rgtp_error_t rgtp_socket_get_port(const rgtp_socket_t *sock, uint16_t *out_port)
{
    if (!sock || !out_port) return RGTP_ERR_INVALID_ARG;
    *out_port = sock->bound_port;
    return RGTP_OK;
}
