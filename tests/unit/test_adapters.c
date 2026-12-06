#include "rgtp/rgtp.h"
#include "../helpers/rgtp_test.h"
#include "../../src/io/rgtp_io_internal.h"

#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define WAIT_MS(ms) Sleep(ms)
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/time.h>
static void wait_ms(long ms)
{
    struct timeval delay = { ms / 1000, (ms % 1000) * 1000L };
    (void)select(0, NULL, NULL, NULL, &delay);
}
#define WAIT_MS(ms) wait_ms(ms)
#endif

static void test_adapter_round_trip(rgtp_adapter_t adapter)
{
    rgtp_config_t tx_cfg = {0}, rx_cfg = {0};
    tx_cfg.adapter = adapter;
    rx_cfg.adapter = adapter;
    memcpy(tx_cfg.ax25_source, "N0CALL", 6);
    memcpy(tx_cfg.ax25_destination, "RGTP  ", 6);
    memcpy(rx_cfg.ax25_source, "N0CALL", 6);
    memcpy(rx_cfg.ax25_destination, "RGTP  ", 6);
    rgtp_socket_t *tx = NULL, *rx = NULL;
    RGTP_ASSERT_OK(rgtp_socket_create(&tx_cfg, &tx));
    RGTP_ASSERT_OK(rgtp_socket_create(&rx_cfg, &rx));
    uint16_t port = 0;
    RGTP_ASSERT_OK(rgtp_socket_get_port(rx, &port));
    RGTP_ASSERT(port != 0, "receiver must expose an ephemeral UDP port");

#ifdef _WIN32
    DWORD receive_timeout = 20;
    setsockopt(rx->fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&receive_timeout,
               sizeof(receive_timeout));
#else
    struct timeval receive_timeout = {0, 20000};
    setsockopt(rx->fd, SOL_SOCKET, SO_RCVTIMEO, &receive_timeout,
               sizeof(receive_timeout));
#endif

    struct sockaddr_in peer;
    memset(&peer, 0, sizeof(peer));
    peer.sin_family = AF_INET;
    peer.sin_addr.s_addr = htonl(0x7f000001u);
    peer.sin_port = htons(port);
    static const uint8_t expected[] = {0x52, 0x47, 0x54, 0x50, 0xc0, 0xdb, 0x00};
    RGTP_ASSERT(rgtp_socket_sendto(tx, expected, sizeof(expected), 0,
                                   (const struct sockaddr*)&peer, sizeof(peer)) == (ssize_t)sizeof(expected),
                "adapter must send a complete datagram");
    uint8_t actual[64] = {0};
    struct sockaddr_storage from;
    socklen_t from_len = sizeof(from);
    ssize_t got = -1;
    for (unsigned i = 0; i < 50 && got < 0; ++i) {
        got = rgtp_socket_recvfrom(rx, actual, sizeof(actual), 0,
                                   (struct sockaddr*)&from, &from_len);
        if (got < 0) WAIT_MS(2);
    }
    RGTP_ASSERT(got == (ssize_t)sizeof(expected), "adapter must restore original payload size");
    RGTP_ASSERT(memcmp(actual, expected, sizeof(expected)) == 0,
                "adapter must restore original payload bytes");
    rgtp_socket_destroy(tx);
    rgtp_socket_destroy(rx);
}

static void test_udp_round_trip(void) { test_adapter_round_trip(RGTP_ADAPTER_UDP); }
static void test_kiss_ax25_round_trip(void) { test_adapter_round_trip(RGTP_ADAPTER_KISS_AX25); }
static void test_ccsds_udp_round_trip(void) { test_adapter_round_trip(RGTP_ADAPTER_CCSDS_UDP); }

int main(void)
{
    RGTP_ASSERT_OK(rgtp_init());
    RGTP_RUN_TEST(test_udp_round_trip);
    RGTP_RUN_TEST(test_kiss_ax25_round_trip);
    RGTP_RUN_TEST(test_ccsds_udp_round_trip);
    RGTP_PRINT_RESULTS();
    return rgtp_test_failures ? 1 : 0;
}
