/* Authenticated provider-neutral rendezvous client.  The companion service
 * protocol is deliberately tiny: registrations contain no plaintext key
 * material and an HMAC covers the room, role, and response endpoint. */
#include "rgtp_surface_internal.h"
#include "../crypto/rgtp_crypto_internal.h"
#include "../io/rgtp_io_internal.h"

#include <string.h>

#ifdef _WIN32
# include <winsock2.h>
# include <ws2tcpip.h>
#else
# include <sys/time.h>
# include <unistd.h>
#endif

#define RV_MAGIC0 'R'
#define RV_MAGIC1 'G'
#define RV_MAGIC2 'R'
#define RV_MAGIC3 'V'
#define RV_VERSION 1u
#define RV_REGISTER 1u
#define RV_RESPONSE 2u
#define RV_REGISTER_LEN 56u
#define RV_RESPONSE_LEN 62u

static void write_u16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint16_t read_u16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }

rgtp_error_t rgtp_rendezvous_register(rgtp_socket_t* sock,
                                        const struct sockaddr_storage* server,
                                        const uint8_t room_id[16], uint8_t role,
                                        const uint8_t key[32], int timeout_ms,
                                        struct sockaddr_storage* out_peer)
{
    if (!sock || !server || !room_id || !key || !out_peer || role == 0) return RGTP_ERR_INVALID_ARG;
    uint8_t request[RV_REGISTER_LEN];
    memset(request, 0, sizeof(request));
    request[0] = RV_MAGIC0; request[1] = RV_MAGIC1; request[2] = RV_MAGIC2; request[3] = RV_MAGIC3;
    request[4] = RV_VERSION; request[5] = RV_REGISTER; request[6] = role;
    memcpy(request + 8, room_id, 16);
    rgtp_error_t err = rgtp_metadata_mac(key, request, 24, request + 24);
    if (err != RGTP_OK) return err;
    socklen_t server_len = server->ss_family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
    if (rgtp_socket_sendto(sock, request, sizeof(request), 0,
                           (const struct sockaddr*)server, server_len) < 0) return RGTP_ERR_SOCKET;
#ifdef _WIN32
    DWORD tv = (DWORD)(timeout_ms > 0 ? timeout_ms : 5000);
    (void)setsockopt(sock->fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
#else
    struct timeval tv;
    int timeout = timeout_ms > 0 ? timeout_ms : 5000;
    tv.tv_sec = timeout / 1000; tv.tv_usec = (timeout % 1000) * 1000;
    (void)setsockopt(sock->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    uint8_t response[RV_RESPONSE_LEN];
    struct sockaddr_storage from;
    socklen_t from_len = sizeof(from);
    ssize_t n = rgtp_socket_recvfrom(sock, response, sizeof(response), 0,
                                     (struct sockaddr*)&from, &from_len);
    if (n <= 0) return RGTP_ERR_TIMEOUT;
    if ((size_t)n != sizeof(response) || memcmp(response, "RGRV", 4) != 0 ||
        response[4] != RV_VERSION || response[5] != RV_RESPONSE ||
        memcmp(response + 8, room_id, 16) != 0) return RGTP_ERR_INVALID_ARG;
    uint8_t expected[32];
    err = rgtp_metadata_mac(key, response, 30, expected);
    if (err != RGTP_OK || memcmp(expected, response + 30, sizeof(expected)) != 0) return RGTP_ERR_AUTH_FAIL;
    uint16_t port = read_u16(response + 24);
    if (response[26] != 4 || port == 0) return RGTP_ERR_INVALID_ARG;
    struct sockaddr_in* peer = (struct sockaddr_in*)out_peer;
    memset(out_peer, 0, sizeof(*out_peer));
    peer->sin_family = AF_INET;
    peer->sin_port = htons(port);
    memcpy(&peer->sin_addr.s_addr, response + 27, 4);
    return RGTP_OK;
}
