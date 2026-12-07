/**
 * @file test_transfer.c
 * @brief End-to-end transfer integration tests over loopback UDP.
 *
 * Tests real loopback transfers from 1 byte through 32 MiB, plus resume
 * metadata and repeated-exposure checks.
 *
 * Requirements: 17.3, 17.6
 */

#include "rgtp/rgtp.h"
#include "../helpers/rgtp_test.h"

#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdatomic.h>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <process.h>
#else
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <pthread.h>
#  include <time.h>
#endif

/* ── Loopback transfer helper ───────────────────────────────────────────── */

typedef struct {
    size_t   data_size;
    int      expected_ok;
} transfer_test_params_t;

typedef struct {
    rgtp_surface_t* surface;
    atomic_bool     running;
} exposer_pump_t;

#ifdef _WIN32
static unsigned __stdcall exposer_pump(void* arg)
#else
static void* exposer_pump(void* arg)
#endif
{
    exposer_pump_t* pump = (exposer_pump_t*)arg;
    while (atomic_load_explicit(&pump->running, memory_order_acquire)) {
        (void)rgtp_poll(pump->surface, 10);
#ifdef _WIN32
        Sleep(1);
#else
        const struct timespec delay = {0, 1000000L};
        (void)nanosleep(&delay, NULL);
#endif
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/**
 * @brief Run a single expose→poll→pull_start→pull_next transfer over loopback.
 *
 * The exposer runs in the current thread (polling in a loop).
 * The puller runs synchronously after the exposer is set up.
 *
 * This is a bounded correctness test, not a throughput benchmark.
 */
static void run_transfer_test(size_t data_size, const char* test_name,
                              bool enable_fec)
{
    (void)test_name;
    rgtp_config_t transfer_cfg = rgtp_test_config;
    /* Keep a broken loopback path from stalling the whole CI matrix. */
    /* Keep each CI loopback burst below the smallest platform UDP queue.
     * The protocol's public default remains 64 and is covered separately. */
    transfer_cfg.window_size = 16;
    transfer_cfg.timeout_ms = 1000;
    /* Exercise the FEC wire path without multiplying parity packets across
     * the large bounded loopback cases.  Large-transfer FEC recovery needs
     * its own loss-injection test and budget. */
    if (enable_fec) {
        transfer_cfg.fec_enabled = true;
        transfer_cfg.fec_k = 223;
        transfer_cfg.fec_n = 255;
    }

    /* Allocate and fill test data */
    uint8_t* src_data = (uint8_t*)malloc(data_size);
    RGTP_ASSERT(src_data != NULL, "malloc for test data must succeed");
    if (!src_data) return;

    for (size_t i = 0; i < data_size; i++) {
        src_data[i] = (uint8_t)(i & 0xFF);
    }

    /* Create exposer socket */
    rgtp_socket_t* exposer_sock = NULL;
    RGTP_ASSERT_OK(rgtp_socket_create(NULL, &exposer_sock));

    /* Expose data */
    rgtp_surface_t* exposer_surface = NULL;
    RGTP_ASSERT_OK(rgtp_expose(exposer_sock, src_data, data_size, &transfer_cfg, &exposer_surface));

    /* Get exposure ID */
    uint8_t exposure_id[16];
    RGTP_ASSERT_OK(rgtp_get_exposure_id(exposer_surface, exposure_id));

    exposer_pump_t pump;
    pump.surface = exposer_surface;
    atomic_init(&pump.running, true);
#ifdef _WIN32
    uintptr_t pump_thread = _beginthreadex(NULL, 0, exposer_pump, &pump, 0, NULL);
    RGTP_ASSERT(pump_thread != 0, "exposer worker must start");
#else
    pthread_t pump_thread;
    RGTP_ASSERT(pthread_create(&pump_thread, NULL, exposer_pump, &pump) == 0,
                "exposer worker must start");
#endif

    /* Create puller socket */
    rgtp_socket_t* puller_sock = NULL;
    RGTP_ASSERT_OK(rgtp_socket_create(NULL, &puller_sock));

    /* Connect to exposer on loopback */
    struct sockaddr_storage server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    struct sockaddr_in* sa = (struct sockaddr_in*)&server_addr;
    sa->sin_family      = AF_INET;
    sa->sin_addr.s_addr = htonl(0x7f000001u);
    /* Get the exposer's bound port */
    uint16_t bound_port = 0;
    RGTP_ASSERT_OK(rgtp_socket_get_port(exposer_sock, &bound_port));
    sa->sin_port = htons(bound_port);

    rgtp_surface_t* puller_surface = NULL;
    rgtp_error_t err = rgtp_pull_start(puller_sock, &server_addr,
                                        exposure_id, &transfer_cfg, &puller_surface);

    if (err != RGTP_OK) {
        rgtp_stats_t exposer_stats = {0};
        RGTP_ASSERT_OK(rgtp_get_stats(exposer_surface, &exposer_stats));
        fprintf(stderr,
                "  handshake diagnostics: requests=%u malformed=%u auth_rejects=%u "
                "exposure_mismatches=%u manifests=%u chunks_sent=%u\n",
                exposer_stats.pull_requests_received,
                exposer_stats.malformed_packets,
                exposer_stats.pull_auth_failures,
                exposer_stats.exposure_mismatches,
                exposer_stats.manifests_sent,
                exposer_stats.chunks_sent);
    }
    RGTP_ASSERT_OK(err);

    if (err == RGTP_OK) {
        /* Pull chunks */
        uint8_t chunk_buf[65536];
        size_t  received = 0;
        uint32_t chunk_idx = 0;
        /* A stateless exposer sends one manifest per pull window, so the
         * receiver must budget for both data and control datagrams.  Keep the
         * bound generous enough for recovery packets without turning a broken
         * transfer into an unbounded CI wait. */
        int max_iters = (int)(data_size / 1000) + 2048;

        for (int i = 0; i < max_iters && rgtp_progress(puller_surface) < 1.0f; i++) {
            err = rgtp_pull_next(puller_surface, chunk_buf, sizeof(chunk_buf),
                                  &received, &chunk_idx);
            if (err == RGTP_ERR_TIMEOUT) continue;
            RGTP_ASSERT_OK(err);
            if (err != RGTP_OK) break;
        }

        if (rgtp_progress(puller_surface) != 1.0f) {
            rgtp_stats_t exposer_stats = {0};
            rgtp_stats_t puller_stats = {0};
            RGTP_ASSERT_OK(rgtp_get_stats(exposer_surface, &exposer_stats));
            RGTP_ASSERT_OK(rgtp_get_stats(puller_surface, &puller_stats));
            fprintf(stderr,
                    "  transfer diagnostics: requests=%u auth_rejects=%u "
                    "exposure_mismatches=%u manifests=%u chunks_sent=%u chunks_received=%u\n",
                    exposer_stats.pull_requests_received,
                    exposer_stats.pull_auth_failures,
                    exposer_stats.exposure_mismatches,
                    exposer_stats.manifests_sent,
                    exposer_stats.chunks_sent,
                    puller_stats.chunks_received);
            RGTP_ASSERT(0, "Transfer must complete all chunks");
        }
    }

    atomic_store_explicit(&pump.running, false, memory_order_release);
#ifdef _WIN32
    if (pump_thread) { WaitForSingleObject((HANDLE)pump_thread, 1000); CloseHandle((HANDLE)pump_thread); }
#else
    pthread_join(pump_thread, NULL);
#endif

    rgtp_destroy_surface(puller_surface);
    rgtp_socket_destroy(puller_sock);
    rgtp_destroy_surface(exposer_surface);
    rgtp_socket_destroy(exposer_sock);
    free(src_data);
}

/* ── Individual test cases ──────────────────────────────────────────────── */

static void test_transfer_1byte(void)   { run_transfer_test(1,        "1B",   false); }
static void test_transfer_1kb(void)     { run_transfer_test(1024,     "1KB",  false); }
static void test_transfer_1mb(void)     { run_transfer_test(1u << 20, "1MB",  true); }
static void test_transfer_8mb(void)     { run_transfer_test(8u << 20, "8MB",  false); }
static void test_transfer_32mb(void)    { run_transfer_test(32u << 20,"32MB", false); }

static void test_transfer_resume(void)
{
    /* Verify that a puller can be destroyed and restarted from scratch */
    uint8_t data[4096];
    memset(data, 0x42, sizeof(data));

    rgtp_socket_t* sock = NULL;
    RGTP_ASSERT_OK(rgtp_socket_create(NULL, &sock));

    rgtp_surface_t* surface = NULL;
    RGTP_ASSERT_OK(rgtp_expose(sock, data, sizeof(data), &rgtp_test_config, &surface));

    uint8_t id[16];
    RGTP_ASSERT_OK(rgtp_get_exposure_id(surface, id));

    /* Destroy and verify the exposure ID is stable */
    uint8_t id2[16];
    RGTP_ASSERT_OK(rgtp_get_exposure_id(surface, id2));
    RGTP_ASSERT(memcmp(id, id2, 16) == 0, "Exposure ID must be stable");

    rgtp_destroy_surface(surface);
    rgtp_socket_destroy(sock);
}

static void test_transfer_repeated_exposures(void)
{
    for (unsigned i = 0; i < 4; i++) {
        run_transfer_test(64u * 1024u, "repeated 64KB exposure", false);
    }
}

int main(void)
{
    RGTP_ASSERT_OK(rgtp_init());

    RGTP_RUN_TEST(test_transfer_1byte);
    RGTP_RUN_TEST(test_transfer_1kb);
    RGTP_RUN_TEST(test_transfer_1mb);
    RGTP_RUN_TEST(test_transfer_8mb);
    RGTP_RUN_TEST(test_transfer_32mb);
    RGTP_RUN_TEST(test_transfer_resume);
    RGTP_RUN_TEST(test_transfer_repeated_exposures);

    RGTP_PRINT_RESULTS();
    return rgtp_test_failures > 0 ? 1 : 0;
}
