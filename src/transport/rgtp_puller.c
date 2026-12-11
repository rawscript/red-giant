/**
 * @file rgtp_puller.c
 * @brief Puller state machine: rgtp_pull_start() and rgtp_pull_next().
 *
 * rgtp_pull_start():
 *  1. Send Pull_Request with window_size, loss_rate, version range.
 *  2. Receive and validate Manifest.
 *  3. Store merkle_root, chunk_count, chunk_size, FEC params.
 *
 * rgtp_pull_next():
 *  1. Receive chunk packet.
 *  2. Validate packet type BEFORE writing to buffer.
 *  3. Verify AEAD authentication tag.
 *  4. Verify Merkle proof if present.
 *  5. Check anti-replay window.
 *  6. Update receive bitmap and sliding window.
 *  7. Update RTT EWMA.
 *  8. Issue NAK when chunk not arrived within 2x expected interval.
 *  9. Send Rate_Report with RTT and loss_rate.
 * 10. Send Keepalive every 25 seconds.
 *
 * Requirements: 2.10, 3.5, 3.9, 3.10, 6.1, 6.2, 6.3, 6.4, 6.7, 11.7, 11.8, 12.2, 21.6
 */

#include "rgtp_surface_internal.h"
#include "../core/rgtp_alloc_internal.h"
#include "../crypto/rgtp_crypto_internal.h"
#include "../merkle/rgtp_merkle_internal.h"
#include "../fec/rgtp_fec_internal.h"
#include "../wire/rgtp_wire_internal.h"

#include <string.h>
#include <stdatomic.h>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <sys/time.h>
#  include <time.h>
#  include <unistd.h>
#  include <errno.h>
#endif

/* ── Platform time helper ───────────────────────────────────────────────── */
static uint64_t pull_now_us(void)
{
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t / 10u;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}

/* ── Bitmap helpers ─────────────────────────────────────────────────────── */
static inline void bitmap_set_bit(uint8_t* bm, uint32_t idx)
{
    bm[idx / 8u] |= (uint8_t)(1u << (idx % 8u));
}
static inline int bitmap_test_bit(const uint8_t* bm, uint32_t idx)
{
    return (bm[idx / 8u] >> (idx % 8u)) & 1u;
}

static int tag_equal(const uint8_t* left, const uint8_t* right, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) diff |= left[i] ^ right[i];
    return diff == 0;
}

static void* pull_alloc(rgtp_surface_t* surface, size_t size)
{
    if (surface->alloc.alloc) return surface->alloc.alloc(size, surface->alloc.ctx);
    return rgtp_malloc(size);
}

static void* pull_calloc(rgtp_surface_t* surface, size_t count, size_t size)
{
    if (size != 0 && count > SIZE_MAX / size) return NULL;
    void* p = pull_alloc(surface, count * size);
    if (p) memset(p, 0, count * size);
    return p;
}

static void pull_free(rgtp_surface_t* surface, void* ptr)
{
    if (!ptr) return;
    if (surface->alloc.free) surface->alloc.free(ptr, surface->alloc.ctx);
    else rgtp_free(ptr);
}

/* The manifest carries the chunk count but not the Merkle proof depth.  The
 * depth is deterministic: it is log2 of the next power-of-two leaf count. */
static uint32_t proof_depth_for_chunk_count(uint32_t chunk_count)
{
    uint64_t padded_count = 1u;
    uint32_t depth = 0;

    while (padded_count < chunk_count) {
        padded_count <<= 1u;
        depth++;
    }
    return depth;
}

static rgtp_error_t authenticate_pull_request(rgtp_packet_t* request,
                                              const uint8_t key[32],
                                              uint8_t buffer[72], size_t* out_len)
{
    rgtp_error_t err = rgtp_serialize_packet(request, buffer, 72, out_len);
    if (err != RGTP_OK) return err;
    err = rgtp_metadata_mac(key, buffer, 40, request->pull_request.auth_tag);
    if (err != RGTP_OK) return err;
    return rgtp_serialize_packet(request, buffer, 72, out_len);
}

static rgtp_error_t pull_cache_verified_chunk(rgtp_surface_t* surface,
                                              uint32_t index,
                                              const uint8_t* plaintext,
                                              size_t plaintext_len)
{
    if (index >= surface->chunk_count || plaintext == NULL ||
        plaintext_len > surface->chunk_size) return RGTP_ERR_INVALID_ARG;
    if (bitmap_test_bit(surface->recv_bitmap, index)) return RGTP_OK;

    uint8_t* stored = (uint8_t*)pull_alloc(surface, plaintext_len);
    if (!stored) return RGTP_ERR_NOMEM;
    memcpy(stored, plaintext, plaintext_len);
    surface->recv_chunks[index] = stored;
    surface->recv_sizes[index] = plaintext_len;
    bitmap_set_bit(surface->recv_bitmap, index);
    surface->chunks_received++;
    atomic_fetch_add(&surface->bytes_received, plaintext_len);
    while (surface->window_base < surface->chunk_count &&
           bitmap_test_bit(surface->recv_bitmap, surface->window_base)) {
        surface->window_base++;
    }
    return RGTP_OK;
}

static rgtp_error_t pull_deliver_index(rgtp_surface_t* surface, uint32_t index,
                                       void* buffer, size_t buf_size,
                                       size_t* out_received, uint32_t* out_chunk_index)
{
    if (index >= surface->chunk_count || !bitmap_test_bit(surface->recv_bitmap, index) ||
        bitmap_test_bit(surface->delivery_bitmap, index)) return RGTP_ERR_TIMEOUT;
    if (surface->recv_sizes[index] > buf_size) return RGTP_ERR_INVALID_ARG;
    memcpy(buffer, surface->recv_chunks[index], surface->recv_sizes[index]);
    bitmap_set_bit(surface->delivery_bitmap, index);
    *out_received = surface->recv_sizes[index];
    if (out_chunk_index) *out_chunk_index = index;
    return RGTP_OK;
}

static rgtp_error_t pull_deliver_pending(rgtp_surface_t* surface,
                                         void* buffer, size_t buf_size,
                                         size_t* out_received, uint32_t* out_chunk_index)
{
    for (uint32_t i = 0; i < surface->chunk_count; i++) {
        if (bitmap_test_bit(surface->recv_bitmap, i) &&
            !bitmap_test_bit(surface->delivery_bitmap, i)) {
            return pull_deliver_index(surface, i, buffer, buf_size,
                                      out_received, out_chunk_index);
        }
    }
    return RGTP_ERR_TIMEOUT;
}

/* Reconstruct missing encrypted wire records for one RS block.  Recovered
 * records are admitted only after the same AEAD and Merkle checks applied to
 * directly received chunks. */
static rgtp_error_t pull_recover_fec_block(rgtp_surface_t* surface, uint32_t block)
{
    const uint8_t parity_count = (uint8_t)(surface->fec_n - surface->fec_k);
    if (block > UINT32_MAX / surface->fec_k) {
        return RGTP_ERR_INVALID_ARG;
    }
    const uint32_t first = block * surface->fec_k;
    if (first >= surface->chunk_count) return RGTP_ERR_INVALID_ARG;

    uint8_t erasures[RGTP_RS_MAX_N];
    uint8_t missing_positions[RGTP_RS_MAX_T];
    uint8_t missing_count = 0;
    uint8_t erasure_count = 0;
    memset(erasures, 0, sizeof(erasures));

    for (uint8_t pos = 0; pos < surface->fec_k; pos++) {
        const uint32_t index = first + pos;
        if (index < surface->chunk_count && !surface->fec_symbols[index]) {
            if (erasure_count >= parity_count || missing_count >= RGTP_RS_MAX_T) return RGTP_OK;
            erasures[erasure_count++] = pos;
            missing_positions[missing_count++] = pos;
        }
    }
    for (uint8_t pos = 0; pos < parity_count; pos++) {
        const uint32_t slot = block * parity_count + pos;
        if (slot >= surface->fec_parity_count || !surface->fec_parity[slot]) {
            if (erasure_count >= parity_count) return RGTP_OK;
            erasures[erasure_count++] = (uint8_t)(surface->fec_k + pos);
        }
    }
    if (missing_count == 0 || erasure_count > parity_count) return RGTP_OK;

    uint8_t* recovered[RGTP_RS_MAX_T] = {0};
    for (uint8_t i = 0; i < missing_count; i++) {
        recovered[i] = (uint8_t*)pull_calloc(surface, 1, surface->fec_symbol_size);
        if (!recovered[i]) {
            for (uint8_t j = 0; j < i; j++) pull_free(surface, recovered[j]);
            return RGTP_ERR_NOMEM;
        }
    }

    for (uint32_t byte = 0; byte < surface->fec_symbol_size; byte++) {
        uint8_t received[RGTP_RS_MAX_N] = {0};
        uint8_t data[RGTP_RS_MAX_N] = {0};
        for (uint8_t pos = 0; pos < surface->fec_k; pos++) {
            const uint32_t index = first + pos;
            if (index < surface->chunk_count && surface->fec_symbols[index]) {
                received[pos] = surface->fec_symbols[index][byte];
            }
        }
        for (uint8_t pos = 0; pos < parity_count; pos++) {
            received[surface->fec_k + pos] = surface->fec_parity[block * parity_count + pos]
                                                ? surface->fec_parity[block * parity_count + pos][byte] : 0;
        }
        rgtp_error_t err = rgtp_rs_decode(surface->fec_k, surface->fec_n, received,
                                          erasures, erasure_count, data);
        if (err != RGTP_OK) {
            for (uint8_t i = 0; i < missing_count; i++) pull_free(surface, recovered[i]);
            return err;
        }
        for (uint8_t i = 0; i < missing_count; i++) recovered[i][byte] = data[missing_positions[i]];
    }

    const size_t cipher_capacity = (size_t)surface->chunk_size +
                                   (surface->encryption_enabled ? RGTP_AEAD_TAG_BYTES : 0u);
    const size_t proof_offset = 2u + cipher_capacity;
    for (uint8_t i = 0; i < missing_count; i++) {
        const uint32_t index = first + missing_positions[i];
        const uint8_t* symbol = recovered[i];
        const bool was_received = bitmap_test_bit(surface->recv_bitmap, index);
        const size_t ciphertext_len = ((size_t)symbol[0] << 8u) | symbol[1];
        if (ciphertext_len > cipher_capacity ||
            (surface->encryption_enabled && ciphertext_len < RGTP_AEAD_TAG_BYTES)) {
            for (uint8_t j = 0; j < missing_count; j++) pull_free(surface, recovered[j]);
            return RGTP_ERR_FEC_FAIL;
        }
        uint8_t* plaintext = (uint8_t*)pull_alloc(surface, ciphertext_len);
        if (!plaintext) {
            for (uint8_t j = 0; j < missing_count; j++) pull_free(surface, recovered[j]);
            return RGTP_ERR_NOMEM;
        }
        size_t plaintext_len = 0;
        rgtp_error_t err = surface->encryption_enabled
            ? rgtp_decrypt_exposure_chunk(surface->key, surface->exposure_id, index,
                                          symbol + 2u, ciphertext_len, plaintext, &plaintext_len)
            : RGTP_OK;
        if (!surface->encryption_enabled) {
            memcpy(plaintext, symbol + 2u, ciphertext_len);
            plaintext_len = ciphertext_len;
        }
        if (err == RGTP_OK) {
            err = rgtp_merkle_verify(plaintext, plaintext_len, symbol + proof_offset,
                                     surface->proof_depth, index, surface->merkle_root);
        }
        if (err == RGTP_OK) err = pull_cache_verified_chunk(surface, index, plaintext, plaintext_len);
        pull_free(surface, plaintext);
        if (err != RGTP_OK) {
            for (uint8_t j = 0; j < missing_count; j++) pull_free(surface, recovered[j]);
            return err == RGTP_ERR_AUTH_FAIL ? err : RGTP_ERR_FEC_FAIL;
        }
        /* Keep the authenticated reconstructed record.  Subsequent parity
         * packets for this block must see it as present, otherwise they would
         * decode and count the same recovery again. */
        surface->fec_symbols[index] = recovered[i];
        recovered[i] = NULL;
        if (!was_received) atomic_fetch_add(&surface->fec_recoveries, 1u);
    }
    for (uint8_t i = 0; i < missing_count; i++) pull_free(surface, recovered[i]);
    return RGTP_OK;
}

/* ── rgtp_pull_start ────────────────────────────────────────────────────── */

rgtp_error_t rgtp_pull_start(rgtp_socket_t*                sock,
                               const struct sockaddr_storage* server,
                               const uint8_t                  exposure_id[16],
                               const rgtp_config_t*           cfg,
                               rgtp_surface_t**               out_surface)
{
    if (sock == NULL || server == NULL || exposure_id == NULL || out_surface == NULL) {
        return RGTP_ERR_INVALID_ARG;
    }
    if (cfg == NULL || cfg->manifest_auth_key == NULL) return RGTP_ERR_INVALID_ARG;
    *out_surface = NULL;

    int timeout_ms = cfg ? cfg->timeout_ms : 5000;
    if (timeout_ms <= 0) timeout_ms = 5000;

    /* Build and send Pull_Request */
    rgtp_packet_t req;
    memset(&req, 0, sizeof(req));
    req.type = RGTP_PKT_PULL_REQUEST;
    memcpy(req.pull_request.exposure_id, exposure_id, 16);
    req.pull_request.window_size   = cfg->window_size ? cfg->window_size : 64u;
    req.pull_request.start_chunk   = 0;
    req.pull_request.loss_rate_q16 = 0;
    req.pull_request.flags         = RGTP_PULL_FLAG_WANT_PROOF |
                                     (cfg->fec_enabled ? RGTP_PULL_FLAG_FEC_ENABLED : 0u);
    req.pull_request.version_min   = RGTP_PROTOCOL_VERSION;
    req.pull_request.version_max   = RGTP_PROTOCOL_VERSION;

    uint8_t send_buf[72];
    size_t  send_len = 0;
    rgtp_error_t err = authenticate_pull_request(&req, cfg->manifest_auth_key,
                                                 send_buf, &send_len);
    if (err != RGTP_OK) return err;

    socklen_t server_len = (server->ss_family == AF_INET)
                           ? sizeof(struct sockaddr_in)
                           : sizeof(struct sockaddr_in6);

    if (rgtp_socket_sendto(sock, send_buf, send_len, 0,
               (const struct sockaddr*)server, server_len) < 0) {
        return RGTP_ERR_SOCKET;
    }

    /* Wait for Manifest */
#ifdef _WIN32
    DWORD tv_ms = (DWORD)timeout_ms;
    setsockopt(sock->fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv_ms, sizeof(tv_ms));
#else
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(sock->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

    uint8_t recv_buf[256];
    struct sockaddr_storage from_addr;
    socklen_t from_len = sizeof(from_addr);

    ssize_t n = rgtp_socket_recvfrom(sock, recv_buf, sizeof(recv_buf), 0,
                          (struct sockaddr*)&from_addr, &from_len);
    if (n <= 0) return RGTP_ERR_TIMEOUT;

    rgtp_packet_t manifest_pkt;
    err = rgtp_parse_packet(recv_buf, (size_t)n, UINT32_MAX, &manifest_pkt);
    if (err != RGTP_OK) return err;
    if (manifest_pkt.type != RGTP_PKT_MANIFEST) return RGTP_ERR_INVALID_ARG;

    const rgtp_manifest_t* m = &manifest_pkt.manifest;
    if (memcmp(m->exposure_id, exposure_id, 16) != 0) return RGTP_ERR_INVALID_ARG;
    if (m->chunk_count == 0 || m->chunk_size == 0) return RGTP_ERR_INVALID_ARG;
    if (cfg == NULL || cfg->manifest_auth_key == NULL) return RGTP_ERR_INVALID_ARG;
    uint8_t expected_tag[32];
    err = rgtp_metadata_mac(cfg->manifest_auth_key, recv_buf, 72, expected_tag);
    if (err != RGTP_OK || !tag_equal(expected_tag, m->auth_tag, sizeof(expected_tag))) {
        return RGTP_ERR_AUTH_FAIL;
    }
    bool encrypted = (m->flags & RGTP_MANIFEST_FLAG_ENCRYPTED) != 0;
    if (encrypted && (!cfg || cfg->aead_key == NULL ||
                      cfg->encryption_mode == RGTP_ENCRYPTION_DISABLED)) {
        return RGTP_ERR_INVALID_ARG;
    }
    if (!encrypted && cfg && cfg->encryption_mode == RGTP_ENCRYPTION_REQUIRED) {
        return RGTP_ERR_INVALID_ARG;
    }

    /* Allocate puller surface */
    rgtp_surface_t* s = rgtp_surface_alloc_puller(cfg, m->chunk_count,
                                                    m->chunk_size, m->total_size);
    if (!s) return RGTP_ERR_NOMEM;

    s->sock = sock;
    memcpy(s->exposure_id, exposure_id, 16);
    memcpy(s->merkle_root, m->merkle_root, 32);
    s->proof_depth = proof_depth_for_chunk_count(m->chunk_count);
    s->encryption_enabled = encrypted;
    if (encrypted) {
        memcpy(s->key, cfg->aead_key, RGTP_AEAD_KEY_BYTES);
        s->config.aead_key = NULL;
    }
    memcpy(s->manifest_auth_key, cfg->manifest_auth_key, sizeof(s->manifest_auth_key));
    s->config.manifest_auth_key = NULL;
    memcpy(&s->peer, server, sizeof(struct sockaddr_storage));
    /* FEC is negotiated by the pull request.  A server may support FEC while
     * this puller intentionally has it disabled; do not begin requesting or
     * parsing parity packets merely because the Manifest advertises support. */
    if (cfg->fec_enabled && (m->fec_k == 0 || m->fec_n == 0 ||
                             m->fec_k >= m->fec_n)) {
        rgtp_destroy_surface(s);
        return RGTP_ERR_INVALID_ARG;
    }
    s->fec_enabled = cfg->fec_enabled && (m->fec_n > 0 && m->fec_k > 0);
    s->fec_n       = m->fec_n;
    s->fec_k       = m->fec_k;
    if (s->fec_enabled) {
        const uint8_t parity_symbols = (uint8_t)(s->fec_n - s->fec_k);
        const uint32_t blocks = (s->chunk_count + s->fec_k - 1u) / s->fec_k;
        const uint64_t cipher_capacity = (uint64_t)s->chunk_size +
                                         (s->encryption_enabled ? RGTP_AEAD_TAG_BYTES : 0u);
        const uint64_t symbol_size = 2u + cipher_capacity +
                                     (uint64_t)s->proof_depth * 32u;
        if (blocks > UINT32_MAX / parity_symbols || symbol_size > UINT16_MAX) {
            rgtp_destroy_surface(s);
            return RGTP_ERR_INVALID_ARG;
        }
        s->fec_parity_count = blocks * parity_symbols;
        s->fec_symbol_size = (uint32_t)symbol_size;
        s->fec_parity = (uint8_t**)pull_calloc(s, s->fec_parity_count, sizeof(*s->fec_parity));
        if (!s->fec_parity) {
            rgtp_destroy_surface(s);
            return RGTP_ERR_NOMEM;
        }
        s->fec_symbols = (uint8_t**)pull_calloc(s, s->chunk_count, sizeof(*s->fec_symbols));
        if (!s->fec_symbols) {
            rgtp_destroy_surface(s);
            return RGTP_ERR_NOMEM;
        }
    }
    s->state       = RGTP_SURFACE_ACTIVE;

    *out_surface = s;
    return RGTP_OK;
}

/* ── rgtp_pull_next ─────────────────────────────────────────────────────── */

rgtp_error_t rgtp_pull_next(rgtp_surface_t* surface,
                              void*           buffer,
                              size_t          buf_size,
                              size_t*         out_received,
                              uint32_t*       out_chunk_index)
{
    if (surface == NULL || buffer == NULL || out_received == NULL) {
        return RGTP_ERR_INVALID_ARG;
    }
    if (surface->is_exposer || surface->state == RGTP_SURFACE_DESTROYED) {
        return RGTP_ERR_INVALID_ARG;
    }

    *out_received = 0;
    if (out_chunk_index) *out_chunk_index = UINT32_MAX;

    /* A parity packet can recover several chunks at once.  Return queued,
     * already-verified recoveries before waiting for another datagram. */
    rgtp_error_t pending = pull_deliver_pending(surface, buffer, buf_size,
                                                out_received, out_chunk_index);
    if (pending != RGTP_ERR_TIMEOUT) return pending;

    int timeout_ms = surface->config.timeout_ms;
    if (timeout_ms <= 0) timeout_ms = 5000;

#ifdef _WIN32
    DWORD tv_ms = (DWORD)timeout_ms;
    setsockopt(surface->sock->fd, SOL_SOCKET, SO_RCVTIMEO,
               (const char*)&tv_ms, sizeof(tv_ms));
#else
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(surface->sock->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

    uint8_t recv_buf[RGTP_MAX_UDP_PAYLOAD + 4];
    struct sockaddr_storage from_addr;
    socklen_t from_len = sizeof(from_addr);

    uint64_t t_recv_start = pull_now_us();

    ssize_t n = rgtp_socket_recvfrom(surface->sock, recv_buf, sizeof(recv_buf), 0,
                          (struct sockaddr*)&from_addr, &from_len);
    if (n <= 0) {
        /* Send NAK for up to 64 missing chunks so the exposer can retransmit */
        uint32_t missing[64];
        uint16_t missing_cnt = 0;
        for (uint32_t i = surface->window_base;
             i < surface->chunk_count && missing_cnt < 64; i++) {
            if (!bitmap_test_bit(surface->recv_bitmap, i)) {
                missing[missing_cnt++] = i;
            }
        }
        if (missing_cnt > 0) {
            rgtp_packet_t nak;
            memset(&nak, 0, sizeof(nak));
            nak.type = RGTP_PKT_NAK;
            memcpy(nak.nak.exposure_id, surface->exposure_id, 16);
            nak.nak.nak_count = missing_cnt;
            for (uint16_t i = 0; i < missing_cnt; i++) {
                nak.nak.decoded_indices[i] = missing[i];
            }
            nak.nak.chunk_indices = nak.nak.decoded_indices;

            uint8_t nak_buf[24u + 64u * 4u + 32u];
            size_t  nak_len = 0;
            if (rgtp_serialize_packet(&nak, nak_buf, sizeof(nak_buf), &nak_len) == RGTP_OK &&
                rgtp_metadata_mac(surface->manifest_auth_key, nak_buf, nak_len - 32u,
                                  nak.nak.auth_tag) == RGTP_OK &&
                rgtp_serialize_packet(&nak, nak_buf, sizeof(nak_buf), &nak_len) == RGTP_OK) {
                socklen_t peer_len = (surface->peer.ss_family == AF_INET)
                                     ? sizeof(struct sockaddr_in)
                                     : sizeof(struct sockaddr_in6);
                rgtp_socket_sendto(surface->sock, nak_buf, nak_len, 0,
                       (const struct sockaddr*)&surface->peer, peer_len);
                atomic_fetch_add(&surface->nak_sent, 1u);
            }
        }
        return RGTP_ERR_TIMEOUT;
    }

    /* ── Step 1: Parse packet type BEFORE touching buffer ─────────────── */
    rgtp_packet_t pkt;
    rgtp_error_t err = rgtp_parse_packet(recv_buf, (size_t)n,
                                          surface->chunk_count, &pkt);
    if (err != RGTP_OK) {
        atomic_fetch_add(&surface->malformed_packets, 1u);
        return err;
    }

    /* The exposer is stateless and sends a fresh manifest for every pull
     * window.  After the first window, that manifest shares the UDP receive
     * queue with the next chunk burst.  It is control traffic, not a chunk;
     * validate that it still describes this exposure, then let the caller
     * poll again for a data packet. */
    if (pkt.type == RGTP_PKT_MANIFEST) {
        const rgtp_manifest_t* manifest = &pkt.manifest;
        uint8_t expected_tag[32];

        if (memcmp(manifest->exposure_id, surface->exposure_id, 16) != 0 ||
            manifest->total_size != surface->total_size ||
            manifest->chunk_count != surface->chunk_count ||
            manifest->chunk_size != surface->chunk_size ||
            memcmp(manifest->merkle_root, surface->merkle_root,
                   sizeof(surface->merkle_root)) != 0) {
            return RGTP_ERR_INVALID_ARG;
        }
        err = rgtp_metadata_mac(surface->manifest_auth_key, recv_buf, 72,
                                expected_tag);
        if (err != RGTP_OK ||
            !tag_equal(expected_tag, manifest->auth_tag, sizeof(expected_tag))) {
            return RGTP_ERR_AUTH_FAIL;
        }
        return RGTP_ERR_TIMEOUT;
    }

    if (pkt.type == RGTP_PKT_FEC_PARITY) {
        const rgtp_fec_parity_t* parity = &pkt.fec_parity;
        const uint8_t parity_symbols = (uint8_t)(surface->fec_n - surface->fec_k);
        if (!surface->fec_enabled || memcmp(parity->exposure_id, surface->exposure_id, 16) != 0 ||
            parity->fec_n != surface->fec_n || parity->fec_k != surface->fec_k ||
            parity->parity_index >= parity_symbols || parity->payload_len != surface->fec_symbol_size ||
            parity->block_index > UINT32_MAX / parity_symbols) return RGTP_ERR_INVALID_ARG;
        const uint32_t slot = parity->block_index * parity_symbols + parity->parity_index;
        if (slot >= surface->fec_parity_count) return RGTP_ERR_INVALID_ARG;
        if (!surface->fec_parity[slot]) {
            surface->fec_parity[slot] = (uint8_t*)pull_alloc(surface, surface->fec_symbol_size);
            if (!surface->fec_parity[slot]) return RGTP_ERR_NOMEM;
            memcpy(surface->fec_parity[slot], parity->payload, surface->fec_symbol_size);
        }
        err = pull_recover_fec_block(surface, parity->block_index);
        if (err != RGTP_OK) return err;
        return pull_deliver_pending(surface, buffer, buf_size, out_received, out_chunk_index);
    }

    /* Only accept chunk data packets */
    if (pkt.type != RGTP_PKT_CHUNK_DATA &&
        pkt.type != RGTP_PKT_CHUNK_DATA_WITH_PROOF) {
        return RGTP_ERR_INVALID_ARG;
    }

    /* Extract chunk index and encrypted payload */
    uint32_t       chunk_index;
    const uint8_t* ct_payload;
    uint16_t       ct_len;
    const uint8_t* proof      = NULL;
    uint8_t        proof_depth = 0;

    if (pkt.type == RGTP_PKT_CHUNK_DATA) {
        chunk_index = pkt.chunk_data.chunk_index;
        ct_payload  = pkt.chunk_data.payload;
        ct_len      = pkt.chunk_data.payload_len;
    } else {
        chunk_index = pkt.chunk_with_proof.chunk_index;
        ct_payload  = pkt.chunk_with_proof.payload;
        ct_len      = pkt.chunk_with_proof.payload_len;
        proof       = pkt.chunk_with_proof.proof;
        proof_depth = pkt.chunk_with_proof.proof_depth;
    }

    /* Validate Exposure_ID */
    if (memcmp(pkt.chunk_data.exposure_id, surface->exposure_id, 16) != 0) {
        return RGTP_ERR_INVALID_ARG;
    }

    if (surface->encryption_enabled && ct_len < RGTP_AEAD_TAG_BYTES) {
        return RGTP_ERR_TRUNCATED;
    }

    /* Decrypt into a temporary buffer first */
    size_t pt_max = ct_len;   /* plaintext is always <= ciphertext */
    uint8_t* pt_tmp = (uint8_t*)rgtp_malloc(pt_max);
    if (!pt_tmp) return RGTP_ERR_NOMEM;

    size_t pt_len = 0;
    if (surface->encryption_enabled) {
        err = rgtp_decrypt_exposure_chunk(surface->key, surface->exposure_id, chunk_index,
                                 ct_payload, ct_len,
                                 pt_tmp, &pt_len);
        if (err != RGTP_OK) {
            rgtp_free(pt_tmp);
            atomic_fetch_add(&surface->auth_failures, 1u);
            return RGTP_ERR_AUTH_FAIL;
        }
    } else {
        memcpy(pt_tmp, ct_payload, ct_len);
        pt_len = ct_len;
    }

    /* ── Step 4: Merkle proof verification ─────────────────────────────── */
    if (proof != NULL && proof_depth > 0) {
        err = rgtp_merkle_verify(pt_tmp, pt_len,
                                  proof, proof_depth,
                                  chunk_index, surface->merkle_root);
        if (err != RGTP_OK) {
            rgtp_free(pt_tmp);
            return RGTP_ERR_MERKLE_FAIL;
        }
    }

    /* A direct late copy of a chunk reconstructed from FEC is redundant.
     * Do not return it again merely because it was not observed by the
     * packet-level replay window. */
    if (bitmap_test_bit(surface->recv_bitmap, chunk_index)) {
        rgtp_free(pt_tmp);
        return RGTP_ERR_TIMEOUT;
    }

    if (surface->fec_enabled && !surface->fec_symbols[chunk_index] &&
        proof != NULL && proof_depth == surface->proof_depth) {
        uint8_t* symbol = (uint8_t*)pull_calloc(surface, 1, surface->fec_symbol_size);
        if (!symbol) {
            rgtp_free(pt_tmp);
            return RGTP_ERR_NOMEM;
        }
        symbol[0] = (uint8_t)(ct_len >> 8);
        symbol[1] = (uint8_t)ct_len;
        memcpy(symbol + 2, ct_payload, ct_len);
        if (proof_depth == surface->proof_depth && proof != NULL) {
            const size_t proof_offset = 2u + (size_t)surface->chunk_size +
                                        (surface->encryption_enabled ? RGTP_AEAD_TAG_BYTES : 0u);
            memcpy(symbol + proof_offset, proof,
                   (size_t)proof_depth * 32u);
        }
        surface->fec_symbols[chunk_index] = symbol;
    }

    rgtp_replay_result_t replay = rgtp_replay_check_and_set(&surface->replay,
                                                              chunk_index);
    if (replay != RGTP_REPLAY_ACCEPT) {
        rgtp_free(pt_tmp);
        return RGTP_ERR_INVALID_ARG;
    }

    /* ── Step 5: Cache verified plaintext, then return it once ─────────── */
    if (pt_len > buf_size) {
        rgtp_free(pt_tmp);
        return RGTP_ERR_INVALID_ARG;
    }
    err = pull_cache_verified_chunk(surface, chunk_index, pt_tmp, pt_len);
    rgtp_free(pt_tmp);
    if (err != RGTP_OK) return err;
    err = pull_deliver_index(surface, chunk_index, buffer, buf_size,
                             out_received, out_chunk_index);
    if (err != RGTP_OK) return err;

    /* ── Step 6: Update receive state ──────────────────────────────────── */
    uint32_t request_window = surface->config.window_size;
    if (request_window == 0) request_window = 64u;
    if (surface->window_base < surface->chunk_count &&
        surface->window_base > 0 && surface->window_base % request_window == 0) {
        rgtp_packet_t request;
        memset(&request, 0, sizeof(request));
        request.type = RGTP_PKT_PULL_REQUEST;
        memcpy(request.pull_request.exposure_id, surface->exposure_id, 16);
        request.pull_request.window_size = request_window;
        request.pull_request.start_chunk = surface->window_base;
        request.pull_request.flags = RGTP_PULL_FLAG_WANT_PROOF |
                                     (surface->fec_enabled ? RGTP_PULL_FLAG_FEC_ENABLED : 0u);
        request.pull_request.version_min = RGTP_PROTOCOL_VERSION;
        request.pull_request.version_max = RGTP_PROTOCOL_VERSION;
        uint8_t request_buf[72];
        size_t request_len = 0;
        if (authenticate_pull_request(&request, surface->manifest_auth_key, request_buf,
                                      &request_len) == RGTP_OK) {
            socklen_t peer_len = surface->peer.ss_family == AF_INET
                               ? sizeof(struct sockaddr_in)
                               : sizeof(struct sockaddr_in6);
            (void)rgtp_socket_sendto(surface->sock, request_buf,
                         request_len, 0,
                         (const struct sockaddr*)&surface->peer, peer_len);
        }
    }

    /* ── Step 7: Update RTT estimate ────────────────────────────────────── */
    uint64_t rtt_sample = pull_now_us() - t_recv_start;
    if (rtt_sample > 0 && rtt_sample < 10000000u) {
        rgtp_flow_update_rtt(&surface->flow, (uint32_t)rtt_sample);
    }

    /* Record latency sample for stats */
    surface->latency_samples[surface->latency_head % 256u] = (uint32_t)rtt_sample;
    surface->latency_head++;
    if (surface->latency_count < 256u) surface->latency_count++;

    /* ── Step 8: Send Rate_Report periodically ──────────────────────────── */
    if ((surface->chunks_received % 16u) == 0) {
        rgtp_packet_t rr;
        rr.type = RGTP_PKT_RATE_REPORT;
        memcpy(rr.rate_report.exposure_id, surface->exposure_id, 16);
        rr.rate_report.rtt_us        = surface->flow.rtt_us;
        rr.rate_report.loss_rate_q16 = (uint32_t)(surface->flow.loss_rate * 65536.0f);
        rr.rate_report.window_size   = surface->flow.window_size;
        rr.rate_report.reserved      = 0;
        rr.rate_report.timestamp_us  = pull_now_us();

        uint8_t rr_buf[64];
        size_t  rr_len = 0;
        if (rgtp_serialize_packet(&rr, rr_buf, sizeof(rr_buf), &rr_len) == RGTP_OK) {
            socklen_t peer_len = (surface->peer.ss_family == AF_INET)
                                 ? sizeof(struct sockaddr_in)
                                 : sizeof(struct sockaddr_in6);
            rgtp_socket_sendto(surface->sock, rr_buf, rr_len, 0,
                   (const struct sockaddr*)&surface->peer, peer_len);
        }
    }

    return RGTP_OK;
}
