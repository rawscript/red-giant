/* Verify that a lost encrypted chunk is reconstructed from parity and is
 * delivered only after the normal AEAD and Merkle admission checks. */
#include "rgtp/rgtp.h"
#include "../helpers/rgtp_test.h"
#include "../../src/transport/rgtp_surface_internal.h"
#include "../../src/core/rgtp_alloc_internal.h"
#include "../../src/crypto/rgtp_crypto_internal.h"
#include "../../src/merkle/rgtp_merkle_internal.h"
#include "../../src/fec/rgtp_fec_internal.h"
#include "../../src/wire/rgtp_wire_internal.h"
#include "../../src/io/rgtp_io_internal.h"

#include <string.h>

#ifdef _WIN32
# include <winsock2.h>
# include <ws2tcpip.h>
#else
# include <arpa/inet.h>
# include <netinet/in.h>
# include <sys/socket.h>
#endif

enum { TEST_K = 4, TEST_N = 6, TEST_CHUNK = 64, TEST_PROOF_DEPTH = 2 };

static void free_proofs(uint8_t** proofs)
{
    if (!proofs) return;
    for (unsigned i = 0; i < TEST_K; i++) rgtp_free(proofs[i]);
    rgtp_free(proofs);
}

static rgtp_error_t send_packet(rgtp_socket_t* tx, uint16_t port, rgtp_packet_t* pkt)
{
    uint8_t wire[2048];
    size_t wire_len = 0;
    rgtp_error_t err = rgtp_serialize_packet(pkt, wire, sizeof(wire), &wire_len);
    if (err != RGTP_OK) return err;
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(0x7f000001u);
    to.sin_port = htons(port);
    return rgtp_socket_sendto(tx, wire, wire_len, 0,
                              (const struct sockaddr*)&to, sizeof(to)) == (ssize_t)wire_len
           ? RGTP_OK : RGTP_ERR_SOCKET;
}

static void test_recover_one_lost_authenticated_chunk(void)
{
    uint8_t plaintext[TEST_K][TEST_CHUNK];
    const uint8_t* leaves[TEST_K];
    size_t leaf_sizes[TEST_K];
    for (unsigned i = 0; i < TEST_K; i++) {
        for (unsigned j = 0; j < TEST_CHUNK; j++) plaintext[i][j] = (uint8_t)(i * 31u + j);
        leaves[i] = plaintext[i];
        leaf_sizes[i] = TEST_CHUNK;
    }

    uint8_t root[32];
    uint8_t** proofs = NULL;
    uint32_t depth = 0;
    RGTP_ASSERT_OK(rgtp_merkle_build(leaves, leaf_sizes, TEST_K, root, &proofs, &depth));
    RGTP_ASSERT(depth == TEST_PROOF_DEPTH, "four leaves must create two proof levels");
    if (!proofs || depth != TEST_PROOF_DEPTH) { free_proofs(proofs); return; }

    rgtp_config_t cfg = rgtp_test_config;
    cfg.chunk_size = TEST_CHUNK;
    cfg.timeout_ms = 100;
    cfg.fec_enabled = true;
    cfg.fec_k = TEST_K;
    cfg.fec_n = TEST_N;
    rgtp_socket_t *tx = NULL, *rx = NULL;
    RGTP_ASSERT_OK(rgtp_socket_create(&cfg, &tx));
    RGTP_ASSERT_OK(rgtp_socket_create(&cfg, &rx));
    if (!tx || !rx) { free_proofs(proofs); rgtp_socket_destroy(tx); rgtp_socket_destroy(rx); return; }

    uint16_t rx_port = 0;
    RGTP_ASSERT_OK(rgtp_socket_get_port(rx, &rx_port));
    rgtp_surface_t* puller = rgtp_surface_alloc_puller(&cfg, TEST_K, TEST_CHUNK,
                                                        TEST_K * TEST_CHUNK);
    RGTP_ASSERT(puller != NULL, "puller allocation must succeed");
    if (!puller) { free_proofs(proofs); rgtp_socket_destroy(tx); rgtp_socket_destroy(rx); return; }
    puller->sock = rx;
    puller->state = RGTP_SURFACE_ACTIVE;
    puller->encryption_enabled = true;
    puller->proof_depth = depth;
    puller->fec_enabled = true;
    puller->fec_k = TEST_K;
    puller->fec_n = TEST_N;
    puller->fec_symbol_size = 2u + TEST_CHUNK + RGTP_AEAD_TAG_BYTES + depth * 32u;
    puller->fec_parity_count = TEST_N - TEST_K;
    puller->fec_parity = rgtp_calloc(puller->fec_parity_count, sizeof(*puller->fec_parity));
    puller->fec_symbols = rgtp_calloc(TEST_K, sizeof(*puller->fec_symbols));
    RGTP_ASSERT(puller->fec_parity && puller->fec_symbols, "FEC buffers must allocate");
    if (!puller->fec_parity || !puller->fec_symbols) {
        rgtp_destroy_surface(puller); free_proofs(proofs); rgtp_socket_destroy(tx); rgtp_socket_destroy(rx); return;
    }
    for (unsigned i = 0; i < 16; i++) puller->exposure_id[i] = (uint8_t)(0xa0u + i);
    memcpy(puller->key, rgtp_test_aead_key, sizeof(puller->key));
    memcpy(puller->merkle_root, root, sizeof(root));

    uint8_t ciphertext[TEST_K][TEST_CHUNK + RGTP_AEAD_TAG_BYTES];
    size_t ciphertext_lens[TEST_K];
    uint8_t records[TEST_K][2 + TEST_CHUNK + RGTP_AEAD_TAG_BYTES + TEST_PROOF_DEPTH * 32];
    memset(records, 0, sizeof(records));
    for (unsigned i = 0; i < TEST_K; i++) {
        RGTP_ASSERT_OK(rgtp_encrypt_exposure_chunk(puller->key, puller->exposure_id, i,
                                                    plaintext[i], TEST_CHUNK, ciphertext[i],
                                                    &ciphertext_lens[i]));
        records[i][0] = (uint8_t)(ciphertext_lens[i] >> 8u);
        records[i][1] = (uint8_t)ciphertext_lens[i];
        memcpy(records[i] + 2, ciphertext[i], ciphertext_lens[i]);
        memcpy(records[i] + 2 + TEST_CHUNK + RGTP_AEAD_TAG_BYTES, proofs[i], depth * 32u);
    }

    uint8_t parity[TEST_N - TEST_K][sizeof(records[0])];
    memset(parity, 0, sizeof(parity));
    for (size_t byte = 0; byte < sizeof(records[0]); byte++) {
        uint8_t data[TEST_K];
        uint8_t out[TEST_N - TEST_K];
        for (unsigned i = 0; i < TEST_K; i++) data[i] = records[i][byte];
        RGTP_ASSERT_OK(rgtp_rs_encode(TEST_K, TEST_N, data, out));
        for (unsigned i = 0; i < TEST_N - TEST_K; i++) parity[i][byte] = out[i];
    }

    uint8_t delivered[TEST_K][TEST_CHUNK];
    uint8_t seen[TEST_K] = {0};
    for (unsigned i = 0; i < TEST_K; i++) {
        if (i == 1) continue; /* the actual loss */
        rgtp_packet_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.type = RGTP_PKT_CHUNK_DATA_WITH_PROOF;
        memcpy(pkt.chunk_with_proof.exposure_id, puller->exposure_id, 16);
        pkt.chunk_with_proof.chunk_index = i;
        pkt.chunk_with_proof.proof_depth = (uint8_t)depth;
        pkt.chunk_with_proof.proof = proofs[i];
        pkt.chunk_with_proof.payload = ciphertext[i];
        pkt.chunk_with_proof.payload_len = (uint16_t)ciphertext_lens[i];
        RGTP_ASSERT_OK(send_packet(tx, rx_port, &pkt));
        size_t got = 0; uint32_t index = UINT32_MAX;
        RGTP_ASSERT_OK(rgtp_pull_next(puller, delivered[i], TEST_CHUNK, &got, &index));
        RGTP_ASSERT(got == TEST_CHUNK && index == i, "direct authenticated chunk must arrive intact");
        if (index < TEST_K) seen[index] = 1;
    }

    for (unsigned p = 0; p < TEST_N - TEST_K; p++) {
        rgtp_packet_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.type = RGTP_PKT_FEC_PARITY;
        memcpy(pkt.fec_parity.exposure_id, puller->exposure_id, 16);
        pkt.fec_parity.block_index = 0;
        pkt.fec_parity.parity_index = (uint8_t)p;
        pkt.fec_parity.fec_k = TEST_K;
        pkt.fec_parity.fec_n = TEST_N;
        pkt.fec_parity.payload = parity[p];
        pkt.fec_parity.payload_len = (uint16_t)sizeof(parity[p]);
        RGTP_ASSERT_OK(send_packet(tx, rx_port, &pkt));
        size_t got = 0; uint32_t index = UINT32_MAX;
        rgtp_error_t err = rgtp_pull_next(puller, delivered[1], TEST_CHUNK, &got, &index);
        if (p == 0) RGTP_ASSERT_ERR(err, RGTP_ERR_TIMEOUT);
        else {
            RGTP_ASSERT_OK(err);
            RGTP_ASSERT(index == 1 && got == TEST_CHUNK, "FEC must return the lost chunk");
            if (index < TEST_K) seen[index] = 1;
        }
    }
    for (unsigned i = 0; i < TEST_K; i++) {
        RGTP_ASSERT(seen[i], "every chunk, including the lost one, must be delivered once");
        RGTP_ASSERT(memcmp(delivered[i], plaintext[i], TEST_CHUNK) == 0,
                    "recovered plaintext must match its authenticated source");
    }
    rgtp_stats_t stats = {0};
    RGTP_ASSERT_OK(rgtp_get_stats(puller, &stats));
    RGTP_ASSERT(stats.fec_recoveries == 1, "exactly one chunk must be FEC recovered");

    rgtp_destroy_surface(puller);
    free_proofs(proofs);
    rgtp_socket_destroy(tx);
    rgtp_socket_destroy(rx);
}

int main(void)
{
    RGTP_ASSERT_OK(rgtp_init());
    RGTP_RUN_TEST(test_recover_one_lost_authenticated_chunk);
    RGTP_PRINT_RESULTS();
    return rgtp_test_failures ? 1 : 0;
}
