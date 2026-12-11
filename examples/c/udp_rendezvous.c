/* Authenticated IPv4 rendezvous service for rgtp_rendezvous_register().
 * Usage: udp_rendezvous <listen-port> <manifest-key-file> */
#include "rgtp/rgtp.h"
#include "../../src/crypto/rgtp_crypto_internal.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef _WIN32
# include <winsock2.h>
# include <ws2tcpip.h>
# define CLOSE_FD closesocket
typedef SOCKET rv_fd_t;
# define INVALID_RV_FD INVALID_SOCKET
#else
# include <arpa/inet.h>
# include <sys/socket.h>
# include <unistd.h>
# define CLOSE_FD close
typedef int rv_fd_t;
# define INVALID_RV_FD (-1)
#endif

#define RV_REGISTER_LEN 56u
#define RV_RESPONSE_LEN 62u
#define RV_ROOMS 128u
typedef struct { int used; uint8_t room[16]; struct sockaddr_in peer[2]; int have[2]; } room_t;

static int read_key(const char* path, uint8_t key[32])
{
    FILE* f = fopen(path, "rb"); if (!f) return -1;
    size_t n = fread(key, 1, 32, f); int extra = fgetc(f); fclose(f);
    return n == 32 && extra == EOF ? 0 : -1;
}
static room_t* room_for(room_t rooms[RV_ROOMS], const uint8_t id[16])
{
    for (unsigned i = 0; i < RV_ROOMS; i++) if (rooms[i].used && memcmp(rooms[i].room, id, 16) == 0) return &rooms[i];
    for (unsigned i = 0; i < RV_ROOMS; i++) if (!rooms[i].used) { rooms[i].used = 1; memcpy(rooms[i].room, id, 16); return &rooms[i]; }
    return NULL;
}
static void response(uint8_t out[RV_RESPONSE_LEN], const uint8_t room[16], const struct sockaddr_in* peer, const uint8_t key[32])
{
    memset(out, 0, RV_RESPONSE_LEN); memcpy(out, "RGRV", 4); out[4] = 1; out[5] = 2;
    memcpy(out + 8, room, 16); memcpy(out + 24, &peer->sin_port, 2); out[26] = 4;
    memcpy(out + 27, &peer->sin_addr.s_addr, 4); (void)rgtp_metadata_mac(key, out, 30, out + 30);
}
int main(int argc, char** argv)
{
    if (argc != 3) { fprintf(stderr, "Usage: %s <listen-port> <manifest-key-file>\n", argv[0]); return 2; }
    uint8_t key[32]; if (read_key(argv[2], key) != 0 || rgtp_init() != RGTP_OK) return 1;
    rv_fd_t fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); if (fd == INVALID_RV_FD) return 1;
    struct sockaddr_in bind_addr; memset(&bind_addr, 0, sizeof(bind_addr)); bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY); bind_addr.sin_port = htons((uint16_t)strtoul(argv[1], NULL, 10));
    if (bind(fd, (const struct sockaddr*)&bind_addr, sizeof(bind_addr)) != 0) { CLOSE_FD(fd); return 1; }
    room_t rooms[RV_ROOMS]; memset(rooms, 0, sizeof(rooms)); fprintf(stderr, "RGTP rendezvous listening on UDP %s\n", argv[1]);
    for (;;) {
        uint8_t in[RV_REGISTER_LEN], expected[32], out[RV_RESPONSE_LEN]; struct sockaddr_in from; socklen_t from_len = sizeof(from);
        int n = recvfrom(fd, (char*)in, sizeof(in), 0, (struct sockaddr*)&from, &from_len);
        if (n != RV_REGISTER_LEN || memcmp(in, "RGRV", 4) != 0 || in[4] != 1 || in[5] != 1 || (in[6] != 1 && in[6] != 2) ||
            rgtp_metadata_mac(key, in, 24, expected) != RGTP_OK || memcmp(expected, in + 24, 32) != 0) continue;
        room_t* room = room_for(rooms, in + 8); if (!room) continue;
        unsigned own = (unsigned)(in[6] - 1u), other = own ^ 1u; room->peer[own] = from; room->have[own] = 1;
        if (!room->have[other]) continue;
        response(out, room->room, &room->peer[other], key);
        (void)sendto(fd, (const char*)out, sizeof(out), 0, (const struct sockaddr*)&room->peer[own], sizeof(struct sockaddr_in));
        response(out, room->room, &room->peer[own], key);
        (void)sendto(fd, (const char*)out, sizeof(out), 0, (const struct sockaddr*)&room->peer[other], sizeof(struct sockaddr_in));
    }
}
