/**
 * @file rgtp_io_internal.h
 * @brief Internal I/O layer declarations.
 */

#ifndef RGTP_IO_INTERNAL_H
#define RGTP_IO_INTERNAL_H

#include "rgtp/rgtp.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
   typedef int socklen_t;
   typedef SOCKET socket_fd_t;
#  define INVALID_SOCKET_FD  INVALID_SOCKET
#  define CLOSE_SOCKET(fd)   closesocket(fd)
#else
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <unistd.h>
   typedef int socket_fd_t;
#  define INVALID_SOCKET_FD  (-1)
#  define CLOSE_SOCKET(fd)   close(fd)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** I/O backend tag. */
typedef enum {
    RGTP_IO_SENDMMSG   = 0,   /**< sendmmsg/recvmmsg (Linux 4.14+) */
    RGTP_IO_IOURING    = 1,   /**< io_uring (Linux 5.1+) */
    RGTP_IO_IOCP       = 2,   /**< IOCP (Windows) */
    RGTP_IO_RAWETH     = 3,   /**< AF_PACKET raw Ethernet */
    RGTP_IO_BASIC      = 4,   /**< sendto/recvfrom fallback */
    RGTP_IO_CCSDS      = 5,   /**< CCSDS Space Packet serial/SpaceWire */
} rgtp_io_backend_t;

/** Canonical internal socket structure. */
struct rgtp_socket_s {
    socket_fd_t       fd;
    rgtp_io_backend_t backend;
    uint16_t          bound_port;
    bool              is_raw_ethernet;
    rgtp_adapter_t    adapter;
    uint16_t          adapter_sequence;
    rgtp_config_t     config;
    void             *transport_ctx;
    void            (*transport_destroy)(struct rgtp_socket_s *sock);
};

/** Message descriptor for batch send/receive. */
typedef struct {
    void*                   buf;          /**< Data buffer */
    size_t                  len;          /**< Buffer size (send) or capacity (recv) */
    size_t                  received_len; /**< Bytes received (filled by recvmmsg) */
    struct sockaddr_storage* addr;        /**< Peer address */
    socklen_t               addr_len;
} rgtp_iovec_t;

/**
 * @brief Send @p count messages in a single syscall (sendmmsg on Linux).
 * @return Number of messages sent, or -1 on error.
 */
int rgtp_sendmmsg_batch(int sockfd, rgtp_iovec_t* msgs, int count);

/**
 * @brief Receive up to @p count messages in a single syscall (recvmmsg on Linux).
 * @return Number of messages received, or -1 on error.
 */
int rgtp_recvmmsg_batch(int sockfd, rgtp_iovec_t* msgs, int count);

/** Enable UDP_SEGMENT (GSO) on @p sockfd with the given segment size. */
void rgtp_socket_enable_gso(int sockfd, uint16_t segment_size);

/* Optional completion backends.  They are initialised when a socket selects
 * the backend and torn down with that socket; callers must not treat a tag as
 * evidence that the platform feature is available. */
#ifdef _WIN32
rgtp_error_t rgtp_iocp_init(SOCKET sock);
#else
rgtp_error_t rgtp_iocp_init(int sock);
#endif
void rgtp_iocp_cleanup(void);
rgtp_error_t rgtp_iouring_init(void);
void rgtp_iouring_cleanup(void);

ssize_t rgtp_socket_sendto(struct rgtp_socket_s* sock, const void* data,
                           size_t length, int flags, const struct sockaddr* to,
                           socklen_t to_len);
ssize_t rgtp_socket_recvfrom(struct rgtp_socket_s* sock, void* data,
                             size_t capacity, int flags, struct sockaddr* from,
                             socklen_t* from_len);

int rgtp_ccsds_send_packet(struct rgtp_socket_s* sock, const void* packet, size_t length);

#ifdef __cplusplus
}
#endif

#endif /* RGTP_IO_INTERNAL_H */
