/*
 * Provider-neutral RGTP UDP relay.
 *
 * Each puller is assigned its own upstream UDP socket.  The exposer therefore
 * replies to a unique source port and the relay can safely serve many pullers
 * of the same Exposure_ID without inspecting or decrypting data packets.
 * The first Pull_Request is HMAC-authenticated before a session is allocated.
 *
 * Usage: udp_relay <listen-port> <upstream-host:port> <manifest-key-file>
 */
#ifndef _WIN32
# define _POSIX_C_SOURCE 200809L
#endif

#include "rgtp/rgtp.h"
#include "../../src/wire/rgtp_wire_internal.h"
#include "../../src/crypto/rgtp_crypto_internal.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>

#ifdef _WIN32
# include <winsock2.h>
# include <ws2tcpip.h>
# define CLOSE_FD closesocket
typedef SOCKET relay_fd_t;
# define INVALID_RELAY_FD INVALID_SOCKET
#else
# include <arpa/inet.h>
# include <netdb.h>
# include <sys/select.h>
# include <sys/socket.h>
# include <unistd.h>
# include <time.h>
# define CLOSE_FD close
typedef int relay_fd_t;
# define INVALID_RELAY_FD (-1)
#endif

#define RELAY_MAX_SESSIONS 128u
#define RELAY_IDLE_SECONDS 90u

typedef struct {
    int active;
    relay_fd_t upstream_fd;
    struct sockaddr_storage client;
    socklen_t client_len;
    uint64_t last_seen_s;
} relay_session_t;

static uint64_t now_seconds(void)
{
#ifdef _WIN32
    return (uint64_t)time(NULL);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec;
#endif
}

static int sockaddr_equal(const struct sockaddr_storage* a, socklen_t a_len,
                          const struct sockaddr_storage* b, socklen_t b_len)
{
    if (a_len != b_len || a->ss_family != b->ss_family) return 0;
    if (a->ss_family == AF_INET) {
        const struct sockaddr_in* x = (const struct sockaddr_in*)a;
        const struct sockaddr_in* y = (const struct sockaddr_in*)b;
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    if (a->ss_family == AF_INET6) {
        const struct sockaddr_in6* x = (const struct sockaddr_in6*)a;
        const struct sockaddr_in6* y = (const struct sockaddr_in6*)b;
        return x->sin6_port == y->sin6_port &&
               memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr)) == 0;
    }
    return 0;
}

static int read_key_file(const char* path, uint8_t key[32])
{
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(key, 1, 32, f);
    int extra = fgetc(f);
    fclose(f);
    return n == 32 && extra == EOF ? 0 : -1;
}

static int parse_endpoint(const char* text, struct addrinfo** out)
{
    const char* colon = strrchr(text, ':');
    if (!colon || colon == text || !colon[1]) return -1;
    char host[256];
    size_t host_len = (size_t)(colon - text);
    if (host_len >= sizeof(host)) return -1;
    memcpy(host, text, host_len);
    host[host_len] = '\0';
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    return getaddrinfo(host, colon + 1, &hints, out) == 0 ? 0 : -1;
}

static int authenticate_first_pull(const uint8_t* packet, size_t len, const uint8_t key[32])
{
    rgtp_packet_t parsed;
    uint8_t expected[32];
    if (len != 72 || rgtp_parse_packet(packet, len, UINT32_MAX, &parsed) != RGTP_OK ||
        parsed.type != RGTP_PKT_PULL_REQUEST) return 0;
    return rgtp_metadata_mac(key, packet, 40, expected) == RGTP_OK &&
           memcmp(expected, parsed.pull_request.auth_tag, sizeof(expected)) == 0;
}

static relay_session_t* find_client(relay_session_t sessions[RELAY_MAX_SESSIONS],
                                    const struct sockaddr_storage* client, socklen_t client_len)
{
    for (unsigned i = 0; i < RELAY_MAX_SESSIONS; i++)
        if (sessions[i].active && sockaddr_equal(&sessions[i].client, sessions[i].client_len,
                                                 client, client_len)) return &sessions[i];
    return NULL;
}

static relay_session_t* allocate_session(relay_session_t sessions[RELAY_MAX_SESSIONS],
                                         const struct addrinfo* upstream,
                                         const struct sockaddr_storage* client, socklen_t client_len)
{
    for (unsigned i = 0; i < RELAY_MAX_SESSIONS; i++) {
        if (sessions[i].active) continue;
        relay_fd_t fd = socket(upstream->ai_family, SOCK_DGRAM, IPPROTO_UDP);
        if (fd == INVALID_RELAY_FD) return NULL;
        if (connect(fd, upstream->ai_addr, (socklen_t)upstream->ai_addrlen) != 0) {
            CLOSE_FD(fd);
            return NULL;
        }
        sessions[i].active = 1;
        sessions[i].upstream_fd = fd;
        sessions[i].client = *client;
        sessions[i].client_len = client_len;
        sessions[i].last_seen_s = now_seconds();
        return &sessions[i];
    }
    return NULL;
}

int main(int argc, char** argv)
{
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <listen-port> <upstream-host:port> <manifest-key-file>\n", argv[0]);
        return 2;
    }
    if (rgtp_init() != RGTP_OK) {
        fprintf(stderr, "Could not initialise RGTP cryptography/networking.\n");
        return 1;
    }
    uint8_t key[32];
    if (read_key_file(argv[3], key) != 0) {
        fprintf(stderr, "Relay key file must contain exactly 32 bytes.\n");
        return 2;
    }
    struct addrinfo* upstream = NULL;
    if (parse_endpoint(argv[2], &upstream) != 0) {
        fprintf(stderr, "Invalid upstream endpoint '%s'.\n", argv[2]);
        return 2;
    }
    relay_fd_t listen_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (listen_fd == INVALID_RELAY_FD) { freeaddrinfo(upstream); return 1; }
    struct sockaddr_in listen_addr;
    memset(&listen_addr, 0, sizeof(listen_addr));
    listen_addr.sin_family = AF_INET;
    listen_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    listen_addr.sin_port = htons((uint16_t)strtoul(argv[1], NULL, 10));
    if (bind(listen_fd, (const struct sockaddr*)&listen_addr, sizeof(listen_addr)) != 0) {
        fprintf(stderr, "Could not bind UDP port %s.\n", argv[1]);
        CLOSE_FD(listen_fd); freeaddrinfo(upstream); return 1;
    }
    relay_session_t sessions[RELAY_MAX_SESSIONS];
    memset(sessions, 0, sizeof(sessions));
    fprintf(stderr, "RGTP relay listening on UDP %s; upstream=%s\n", argv[1], argv[2]);

    for (;;) {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(listen_fd, &read_set);
        relay_fd_t max_fd = listen_fd;
        for (unsigned i = 0; i < RELAY_MAX_SESSIONS; i++) if (sessions[i].active) {
            FD_SET(sessions[i].upstream_fd, &read_set);
            if (sessions[i].upstream_fd > max_fd) max_fd = sessions[i].upstream_fd;
        }
        struct timeval timeout = {1, 0};
        int ready = select((int)(max_fd + 1), &read_set, NULL, NULL, &timeout);
        uint64_t now = now_seconds();
        for (unsigned i = 0; i < RELAY_MAX_SESSIONS; i++) if (sessions[i].active &&
            now - sessions[i].last_seen_s > RELAY_IDLE_SECONDS) {
            CLOSE_FD(sessions[i].upstream_fd); memset(&sessions[i], 0, sizeof(sessions[i]));
        }
        if (ready <= 0) continue;
        uint8_t datagram[65536];
        if (FD_ISSET(listen_fd, &read_set)) {
            struct sockaddr_storage client;
            socklen_t client_len = sizeof(client);
            int n = recvfrom(listen_fd, (char*)datagram, sizeof(datagram), 0,
                             (struct sockaddr*)&client, &client_len);
            if (n > 0) {
                relay_session_t* session = find_client(sessions, &client, client_len);
                if (!session) {
                    if (!authenticate_first_pull(datagram, (size_t)n, key)) continue;
                    session = allocate_session(sessions, upstream, &client, client_len);
                    if (!session) continue;
                }
                session->last_seen_s = now;
                (void)send(session->upstream_fd, (const char*)datagram, n, 0);
            }
        }
        for (unsigned i = 0; i < RELAY_MAX_SESSIONS; i++) if (sessions[i].active &&
            FD_ISSET(sessions[i].upstream_fd, &read_set)) {
            int n = recv(sessions[i].upstream_fd, (char*)datagram, sizeof(datagram), 0);
            if (n > 0) {
                sessions[i].last_seen_s = now;
                (void)sendto(listen_fd, (const char*)datagram, n, 0,
                             (const struct sockaddr*)&sessions[i].client, sessions[i].client_len);
            }
        }
    }
}
