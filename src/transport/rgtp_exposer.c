/**
 * @file rgtp_exposer.c
 * @brief Exposer state machine: rgtp_expose() and rgtp_poll().
 *
 * rgtp_expose():
 *  1. Generate CSPRNG Exposure_ID and 256-bit AEAD key.
 *  2. Pre-encrypt all chunks (nonce derived from chunk index).
 *  3. Build Merkle tree over plaintext chunk hashes.
 *  4. Pre-compute FEC parity chunks if enabled.
 *  5. Return fully-initialised surface (atomic: all-or-nothing).
 *
 * rgtp_poll():
 *  1. Receive pull requests via socket.
 *  2. Validate via parser; check rate limiter.
 *  3. Send Manifest on first request from a new puller.
 *  4. Serve requested chunk from immutable store.
 *  5. Include Merkle proof if requested.
 *
 * Requirements: 3.1, 3.6, 3.7, 3.8, 5.2, 5.3, 5.5, 5.6, 6.1, 7.8, 21.5, 22.1, 22.2
 */

#include "rgtp_surface_internal.h"
#include "../observability/rgtp_metrics_internal.h"
#include "../core/rgtp_alloc_internal.h"
#include "../crypto/rgtp_crypto_internal.h"
#include "../merkle/rgtp_merkle_internal.h"
#include "../wire/rgtp_wire_internal.h"
#include "../fec/rgtp_fec_internal.h"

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
static uint64_t now_us(void)
{
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t / 10u;   /* 100ns → µs */
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}

static void* exposer_alloc(rgtp_surface_t* surface, size_t size)
{
    if (surface->alloc.alloc) return surface->alloc.alloc(size, surface->alloc.ctx);
    return rgtp_malloc(size);
}

/* rgtp_socket_create / rgtp_socket_destroy live in src/io/rgtp_socket.c */

/* ── rgtp_expose ────────────────────────────────────────────────────────── */

rgtp_error_t rgtp_expose(rgtp_socket_t*       sock,
                          const void*          data,
                          size_t               size,
                          const rgtp_config_t* cfg,
                          rgtp_surface_t**     out_surface)
{
    if (sock == NULL || data == NULL || size == 0 || out_surface == NULL) {
        return RGTP_ERR_INVALID_ARG;
    }
    *out_surface = NULL;

    if (cfg && cfg->encryption_mode != RGTP_ENCRYPTION_REQUIRED &&
        cfg->encryption_mode != RGTP_ENCRYPTION_DISABLED) {
        return RGTP_ERR_INVALID_ARG;
    }
    const bool encryption_enabled = !cfg || cfg->encryption_mode == RGTP_ENCRYPTION_REQUIRED;
    if (encryption_enabled && (!cfg || cfg->aead_key == NULL)) {
        return RGTP_ERR_INVALID_ARG;
    }
    if (cfg == NULL || cfg->manifest_auth_key == NULL) {
        return RGTP_ERR_INVALID_ARG;
    }
#ifndef RGTP_ENABLE_SATELLITE
    if (cfg && cfg->satellite_mode) {
        return RGTP_ERR_NOT_SUPPORTED;
    }
#endif

    /* Determine chunk size */
    uint32_t chunk_size = cfg ? cfg->chunk_size : 0u;
    if (chunk_size == 0) {
        chunk_size = RGTP_DEFAULT_CHUNK_SIZE_UDP;
    }
    if (chunk_size > UINT16_MAX - RGTP_AEAD_TAG_BYTES) {
        return RGTP_ERR_INVALID_ARG;
    }

    /* Calculate chunk count with overflow-safe arithmetic */
    uint64_t size64 = (uint64_t)size;
    uint64_t chunk_size64 = (uint64_t)chunk_size;
    uint64_t chunk_count64 = (size64 + chunk_size64 - 1ULL) / chunk_size64;
    
    /* Check for overflow - chunk_count must fit in uint32_t */
    if (chunk_count64 > UINT32_MAX) {
        return RGTP_ERR_INVALID_ARG;
    }
    uint32_t chunk_count = (uint32_t)chunk_count64;
    
    if (chunk_count == 0) return RGTP_ERR_INVALID_ARG;
    if ((size_t)chunk_count > SIZE_MAX / sizeof(uint8_t*) ||
        (size_t)chunk_count > SIZE_MAX / sizeof(size_t)) {
        return RGTP_ERR_INVALID_ARG;
    }

    /* Validate embedded mode constraints (if enabled) */
    rgtp_error_t err = rgtp_embedded_validate_exposure((uint64_t)size, chunk_count);
    if (err != RGTP_OK) {
        return err;
    }

    /* Allocate surface */
    rgtp_surface_t* s = rgtp_surface_alloc_exposer(cfg, chunk_count, chunk_size, size);
    if (!s) return RGTP_ERR_NOMEM;

    s->sock = sock;
    err = RGTP_OK;

    /* Step 1: Generate CSPRNG Exposure_ID */
    err = rgtp_generate_exposure_id(s->exposure_id);
    if (err != RGTP_OK) goto fail;

    s->encryption_enabled = encryption_enabled;
    if (encryption_enabled) {
        memcpy(s->key, cfg->aead_key, RGTP_AEAD_KEY_BYTES);
        s->config.aead_key = NULL;
    }
    memcpy(s->manifest_auth_key, cfg->manifest_auth_key, sizeof(s->manifest_auth_key));
    s->config.manifest_auth_key = NULL;

    /* Step 3: Pre-encrypt all chunks */
    {
        const uint8_t* src = (const uint8_t*)data;
        for (uint32_t i = 0; i < chunk_count; i++) {
            size_t pt_len = chunk_size;
            if ((size_t)i * chunk_size + pt_len > size) {
                pt_len = size - (size_t)i * chunk_size;
            }

            size_t ct_max = pt_len + (encryption_enabled ? RGTP_AEAD_TAG_BYTES : 0u);
            s->chunks[i] = (uint8_t*)exposer_alloc(s, ct_max);
            if (!s->chunks[i]) { err = RGTP_ERR_NOMEM; goto fail; }

            if (encryption_enabled) {
                err = rgtp_encrypt_exposure_chunk(s->key, s->exposure_id, i,
                                         src + (size_t)i * chunk_size, pt_len,
                                         s->chunks[i], &s->chunk_sizes[i]);
                if (err != RGTP_OK) goto fail;
            } else {
                memcpy(s->chunks[i], src + (size_t)i * chunk_size, pt_len);
                s->chunk_sizes[i] = pt_len;
            }
        }
    }

    /* Step 4: Build Merkle tree over plaintext chunks */
    {
        /* Build array of plaintext chunk pointers for Merkle */
        const uint8_t** pt_ptrs  = (const uint8_t**)rgtp_malloc((size_t)chunk_count * sizeof(uint8_t*));
        size_t*         pt_sizes = (size_t*)rgtp_malloc((size_t)chunk_count * sizeof(size_t));
        if (!pt_ptrs || !pt_sizes) {
            rgtp_free((void*)pt_ptrs);
            rgtp_free(pt_sizes);
            err = RGTP_ERR_NOMEM;
            goto fail;
        }

        const uint8_t* src = (const uint8_t*)data;
        for (uint32_t i = 0; i < chunk_count; i++) {
            pt_ptrs[i]  = src + (size_t)i * chunk_size;
            pt_sizes[i] = chunk_size;
            if ((size_t)i * chunk_size + chunk_size > size) {
                pt_sizes[i] = size - (size_t)i * chunk_size;
            }
        }

        uint8_t*** proofs_out = (cfg && (cfg->merkle_proofs || cfg->fec_enabled))
                                 ? &s->merkle_proofs : NULL;
        err = rgtp_merkle_build(pt_ptrs, pt_sizes, chunk_count,
                                s->merkle_root, proofs_out, &s->proof_depth);
        rgtp_free((void*)pt_ptrs);
        rgtp_free(pt_sizes);
        if (err != RGTP_OK) goto fail;
    }

    if (cfg && cfg->fec_enabled) {
        const uint8_t fec_k = cfg->fec_k ? cfg->fec_k : 223u;
        const uint8_t fec_n = cfg->fec_n ? cfg->fec_n : 255u;
        const uint8_t parity_symbols = (uint8_t)(fec_n - fec_k);
        const uint32_t blocks = (chunk_count + fec_k - 1u) / fec_k;
        /* A data symbol carries the encrypted chunk, not the plaintext
         * chunk.  Reserving only chunk_size here corrupts the tail of every
         * full encrypted chunk when its Merkle proof is appended. */
        const uint64_t cipher_capacity = (uint64_t)chunk_size +
                                         (encryption_enabled ? RGTP_AEAD_TAG_BYTES : 0u);
        const uint64_t symbol_size = 2u + cipher_capacity +
                                     (uint64_t)s->proof_depth * RGTP_MERKLE_HASH_BYTES;
        if (blocks > UINT32_MAX / parity_symbols || symbol_size > UINT16_MAX) {
            err = RGTP_ERR_INVALID_ARG;
            goto fail;
        }
        s->fec_symbol_size = (uint32_t)symbol_size;
        s->fec_parity_count = blocks * parity_symbols;
        s->fec_parity = (uint8_t**)exposer_alloc(s, (size_t)s->fec_parity_count * sizeof(*s->fec_parity));
        if (!s->fec_parity) { err = RGTP_ERR_NOMEM; goto fail; }
        memset(s->fec_parity, 0, (size_t)s->fec_parity_count * sizeof(*s->fec_parity));
        for (uint32_t slot = 0; slot < s->fec_parity_count; slot++) {
            s->fec_parity[slot] = (uint8_t*)exposer_alloc(s, s->fec_symbol_size);
            if (!s->fec_parity[slot]) { err = RGTP_ERR_NOMEM; goto fail; }
        }
        for (uint32_t block = 0; block < blocks; block++) {
            for (uint32_t byte = 0; byte < s->fec_symbol_size; byte++) {
                uint8_t symbols[255] = {0};
                uint8_t parity[127] = {0};
                for (uint8_t symbol = 0; symbol < fec_k; symbol++) {
                    const uint32_t index = block * fec_k + symbol;
                    if (index >= chunk_count) continue;
                    if (byte == 0) symbols[symbol] = (uint8_t)(s->chunk_sizes[index] >> 8);
                    else if (byte == 1) symbols[symbol] = (uint8_t)s->chunk_sizes[index];
                    else if (byte < 2u + s->chunk_sizes[index]) symbols[symbol] = s->chunks[index][byte - 2u];
                    else if (byte >= 2u + cipher_capacity && s->merkle_proofs[index]) {
                        symbols[symbol] = s->merkle_proofs[index][byte - 2u - cipher_capacity];
                    }
                }
                err = rgtp_rs_encode(fec_k, fec_n, symbols, parity);
                if (err != RGTP_OK) goto fail;
                for (uint8_t symbol = 0; symbol < parity_symbols; symbol++) {
                    s->fec_parity[block * parity_symbols + symbol][byte] = parity[symbol];
                }
            }
        }
        s->fec_enabled = true;
        s->fec_k = fec_k;
        s->fec_n = fec_n;
    }

    s->state = RGTP_SURFACE_ACTIVE;
    *out_surface = s;
    return RGTP_OK;

fail:
    rgtp_destroy_surface(s);
    return err;
}

/* ── rgtp_poll ──────────────────────────────────────────────────────────── */

rgtp_error_t rgtp_poll(rgtp_surface_t* surface, int timeout_ms)
{
    if (surface == NULL || !surface->is_exposer) {
        return RGTP_ERR_INVALID_ARG;
    }
    if (surface->state == RGTP_SURFACE_DESTROYED) {
        return RGTP_ERR_INVALID_ARG;
    }

    uint8_t recv_buf[RGTP_MAX_UDP_PAYLOAD + 4];
    uint8_t send_buf[RGTP_MAX_UDP_PAYLOAD + 128];

    struct sockaddr_storage peer_addr;
    socklen_t peer_len = sizeof(peer_addr);

    /* Set socket receive timeout */
#ifdef _WIN32
    DWORD tv_ms = (timeout_ms < 0) ? 0 : (DWORD)timeout_ms;
    setsockopt(surface->sock->fd, SOL_SOCKET, SO_RCVTIMEO,
               (const char*)&tv_ms, sizeof(tv_ms));
#else
    struct timeval tv;
    tv.tv_sec  = (timeout_ms < 0) ? 0 : timeout_ms / 1000;
    tv.tv_usec = (timeout_ms < 0) ? 0 : (timeout_ms % 1000) * 1000;
    setsockopt(surface->sock->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

    ssize_t n = rgtp_socket_recvfrom(surface->sock,
                         (char*)recv_buf, sizeof(recv_buf), 0,
                         (struct sockaddr*)&peer_addr, &peer_len);
    if (n <= 0) {
        /* Timeout or transient error — not fatal */
        return RGTP_OK;
    }

    /* Parse the incoming packet */
    rgtp_packet_t pkt;
    rgtp_error_t err = rgtp_parse_packet(recv_buf, (size_t)n,
                                          surface->chunk_count, &pkt);
    if (err != RGTP_OK) {
        atomic_fetch_add(&surface->malformed_packets, 1u);
        return RGTP_OK;   /* discard malformed packet, keep polling */
    }

    if (pkt.type == RGTP_PKT_RATE_REPORT || pkt.type == RGTP_PKT_KEEPALIVE) {
        return RGTP_OK;
    }

    if (pkt.type != RGTP_PKT_PULL_REQUEST && pkt.type != RGTP_PKT_NAK) {
        return RGTP_OK;   /* ignore unexpected packet types on exposer */
    }

    if (pkt.type == RGTP_PKT_PULL_REQUEST) {
        uint8_t expected_tag[32];
        if (rgtp_metadata_mac(surface->manifest_auth_key, recv_buf, 40, expected_tag) != RGTP_OK) {
            atomic_fetch_add(&surface->pull_auth_failures, 1u);
            rgtp_metrics_counter_add(&rgtp_metrics_get()->pull_auth_failures_total, 1u);
            return RGTP_OK;
        }
        uint8_t tag_diff = 0;
        for (size_t i = 0; i < sizeof(expected_tag); i++) {
            tag_diff |= expected_tag[i] ^ pkt.pull_request.auth_tag[i];
        }
        if (tag_diff != 0) {
            atomic_fetch_add(&surface->pull_auth_failures, 1u);
            rgtp_metrics_counter_add(&rgtp_metrics_get()->pull_auth_failures_total, 1u);
            return RGTP_OK;
        }
    }
    if (pkt.type == RGTP_PKT_NAK) {
        uint8_t expected_tag[32];
        if ((size_t)n < sizeof(expected_tag) ||
            rgtp_metadata_mac(surface->manifest_auth_key, recv_buf,
                              (size_t)n - sizeof(expected_tag), expected_tag) != RGTP_OK) {
            atomic_fetch_add(&surface->pull_auth_failures, 1u);
            rgtp_metrics_counter_add(&rgtp_metrics_get()->pull_auth_failures_total, 1u);
            return RGTP_OK;
        }
        uint8_t tag_diff = 0;
        for (size_t i = 0; i < sizeof(expected_tag); i++) {
            tag_diff |= expected_tag[i] ^ pkt.nak.auth_tag[i];
        }
        if (tag_diff != 0) {
            atomic_fetch_add(&surface->pull_auth_failures, 1u);
            rgtp_metrics_counter_add(&rgtp_metrics_get()->pull_auth_failures_total, 1u);
            return RGTP_OK;
        }
    }

    const uint8_t* req_exposure_id = (pkt.type == RGTP_PKT_PULL_REQUEST)
                                     ? pkt.pull_request.exposure_id
                                     : pkt.nak.exposure_id;

    /* Validate Exposure_ID */
    if (memcmp(req_exposure_id, surface->exposure_id, 16) != 0) {
        atomic_fetch_add(&surface->exposure_mismatches, 1u);
        rgtp_metrics_counter_add(&rgtp_metrics_get()->exposure_mismatches_total, 1u);
        return RGTP_OK;
    }

    /* Rate limit check */
    uint32_t source_ip = 0;
    if (peer_addr.ss_family == AF_INET) {
        source_ip = ntohl(((struct sockaddr_in*)&peer_addr)->sin_addr.s_addr);
    }
    err = rgtp_ratelimit_check(&surface->ratelimit, surface->exposure_id,
                                source_ip, now_us());
    if (err == RGTP_ERR_RATE_LIMITED) {
        return RGTP_OK;   /* silently drop — no response */
    }

    /* Record pull pressure */
    rgtp_flow_record_pull(&surface->flow, now_us());

    if (pkt.type == RGTP_PKT_NAK) {
        uint16_t nak_count = pkt.nak.nak_count;
        for (uint16_t i = 0; i < nak_count; i++) {
            uint32_t idx = pkt.nak.chunk_indices[i];
            if (idx >= surface->chunk_count || !surface->chunks[idx]) continue;

            rgtp_packet_t chunk_pkt;
            size_t out_len = 0;
            if (surface->merkle_proofs && surface->merkle_proofs[idx]) {
                chunk_pkt.type = RGTP_PKT_CHUNK_DATA_WITH_PROOF;
                memcpy(chunk_pkt.chunk_with_proof.exposure_id, surface->exposure_id, 16);
                chunk_pkt.chunk_with_proof.chunk_index  = idx;
                chunk_pkt.chunk_with_proof.proof_depth  = (uint8_t)surface->proof_depth;
                chunk_pkt.chunk_with_proof.proof        = surface->merkle_proofs[idx];
                chunk_pkt.chunk_with_proof.payload      = surface->chunks[idx];
                chunk_pkt.chunk_with_proof.payload_len  = (uint16_t)surface->chunk_sizes[idx];
            } else {
                chunk_pkt.type = RGTP_PKT_CHUNK_DATA;
                memcpy(chunk_pkt.chunk_data.exposure_id, surface->exposure_id, 16);
                chunk_pkt.chunk_data.chunk_index = idx;
                chunk_pkt.chunk_data.payload     = surface->chunks[idx];
                chunk_pkt.chunk_data.payload_len = (uint16_t)surface->chunk_sizes[idx];
            }
            if (rgtp_serialize_packet(&chunk_pkt, send_buf, sizeof(send_buf),
                                       &out_len) == RGTP_OK) {
                rgtp_socket_sendto(surface->sock, send_buf, out_len, 0,
                       (const struct sockaddr*)&peer_addr, peer_len);
                atomic_fetch_add(&surface->bytes_sent, out_len);
                atomic_fetch_add(&surface->chunks_sent, 1u);
            }
        }
        return RGTP_OK;
    }

    atomic_fetch_add(&surface->pull_requests_received, 1u);
    rgtp_metrics_counter_add(&rgtp_metrics_get()->pull_requests_received_total, 1u);

    /* Send Manifest first (always — stateless exposer sends it on every pull) */
    {
        rgtp_packet_t manifest_pkt;
        memset(&manifest_pkt, 0, sizeof(manifest_pkt));
        manifest_pkt.type = RGTP_PKT_MANIFEST;
        memcpy(manifest_pkt.manifest.exposure_id, surface->exposure_id, 16);
        manifest_pkt.manifest.total_size  = surface->total_size;
        manifest_pkt.manifest.chunk_count = surface->chunk_count;
        manifest_pkt.manifest.chunk_size  = surface->chunk_size;
        memcpy(manifest_pkt.manifest.merkle_root, surface->merkle_root, 32);
        manifest_pkt.manifest.fec_n = surface->fec_n;
        manifest_pkt.manifest.fec_k = surface->fec_k;
        manifest_pkt.manifest.flags = surface->encryption_enabled ? RGTP_MANIFEST_FLAG_ENCRYPTED : 0;

        size_t manifest_len = 0;
        if (rgtp_serialize_packet(&manifest_pkt, send_buf, sizeof(send_buf),
                                   &manifest_len) == RGTP_OK) {
            if (rgtp_metadata_mac(surface->manifest_auth_key, send_buf, 72,
                                  manifest_pkt.manifest.auth_tag) == RGTP_OK &&
                rgtp_serialize_packet(&manifest_pkt, send_buf, sizeof(send_buf),
                                      &manifest_len) == RGTP_OK) {
                rgtp_socket_sendto(surface->sock, send_buf, manifest_len, 0,
                       (const struct sockaddr*)&peer_addr, peer_len);
                atomic_fetch_add(&surface->manifests_sent, 1u);
                rgtp_metrics_counter_add(&rgtp_metrics_get()->manifests_sent_total, 1u);
            }
        }
    }

    /* Serve chunks from the sliding window */
    uint32_t window_size = pkt.pull_request.window_size;
    if (window_size == 0) window_size = 1u;
    if (window_size > surface->chunk_count) window_size = surface->chunk_count;

    bool want_proof = (pkt.pull_request.flags & RGTP_PULL_FLAG_WANT_PROOF) != 0;

    uint32_t start_chunk = pkt.pull_request.start_chunk;
    if (start_chunk >= surface->chunk_count) return RGTP_OK;
    for (uint32_t w = 0; w < window_size; w++) {
        /* The pull request window_size encodes "I want the next N chunks
         * starting from the first unreceived chunk" — for a stateless exposer
         * we serve chunk indices 0..window_size-1 on the first request.
         * In a real deployment the puller would send specific chunk indices;
         * this simplified version serves sequentially. */
        uint32_t idx = start_chunk + w;
        if (idx < start_chunk) break;
        if (idx >= surface->chunk_count) break;
        if (!surface->chunks[idx]) continue;

        rgtp_packet_t chunk_pkt;
        size_t out_len = 0;

        if (want_proof && surface->merkle_proofs && surface->merkle_proofs[idx]) {
            chunk_pkt.type = RGTP_PKT_CHUNK_DATA_WITH_PROOF;
            memcpy(chunk_pkt.chunk_with_proof.exposure_id, surface->exposure_id, 16);
            chunk_pkt.chunk_with_proof.chunk_index  = idx;
            chunk_pkt.chunk_with_proof.proof_depth  = (uint8_t)surface->proof_depth;
            chunk_pkt.chunk_with_proof.proof        = surface->merkle_proofs[idx];
            chunk_pkt.chunk_with_proof.payload      = surface->chunks[idx];
            chunk_pkt.chunk_with_proof.payload_len  = (uint16_t)surface->chunk_sizes[idx];
        } else {
            chunk_pkt.type = RGTP_PKT_CHUNK_DATA;
            memcpy(chunk_pkt.chunk_data.exposure_id, surface->exposure_id, 16);
            chunk_pkt.chunk_data.chunk_index = idx;
            chunk_pkt.chunk_data.payload     = surface->chunks[idx];
            chunk_pkt.chunk_data.payload_len = (uint16_t)surface->chunk_sizes[idx];
        }

        if (rgtp_serialize_packet(&chunk_pkt, send_buf, sizeof(send_buf),
                                   &out_len) == RGTP_OK) {
            rgtp_socket_sendto(surface->sock, send_buf, out_len, 0,
                   (const struct sockaddr*)&peer_addr, peer_len);
            atomic_fetch_add(&surface->bytes_sent, out_len);
            atomic_fetch_add(&surface->chunks_sent, 1u);
        }
    }

    /* Parity belongs to an RS block, not to every overlapping pull window.
     * Emitting it for each small window multiplies traffic and can overflow
     * receiver queues before the data symbols are consumed.  Deliver the
     * block once when its first data symbol is requested; later windows keep
     * their normal data-only behaviour. */
    if (surface->fec_enabled &&
        (pkt.pull_request.flags & RGTP_PULL_FLAG_FEC_ENABLED) != 0 &&
        start_chunk % surface->fec_k == 0u) {
        const uint8_t parity_symbols = (uint8_t)(surface->fec_n - surface->fec_k);
        const uint32_t first_block = start_chunk / surface->fec_k;
        const uint32_t last_block = first_block;
        for (uint32_t block = first_block; block <= last_block; block++) {
            if (block > UINT32_MAX / parity_symbols) break;
            for (uint8_t parity_index = 0; parity_index < parity_symbols; parity_index++) {
                const uint32_t parity_slot = block * parity_symbols + parity_index;
                if (parity_slot >= surface->fec_parity_count || !surface->fec_parity[parity_slot]) continue;
                rgtp_packet_t parity_pkt;
                memset(&parity_pkt, 0, sizeof(parity_pkt));
                parity_pkt.type = RGTP_PKT_FEC_PARITY;
                memcpy(parity_pkt.fec_parity.exposure_id, surface->exposure_id, 16);
                parity_pkt.fec_parity.block_index = block;
                parity_pkt.fec_parity.parity_index = parity_index;
                parity_pkt.fec_parity.fec_n = surface->fec_n;
                parity_pkt.fec_parity.fec_k = surface->fec_k;
                parity_pkt.fec_parity.payload = surface->fec_parity[parity_slot];
                parity_pkt.fec_parity.payload_len = (uint16_t)surface->fec_symbol_size;
                size_t parity_len = 0;
                if (rgtp_serialize_packet(&parity_pkt, send_buf, sizeof(send_buf), &parity_len) == RGTP_OK) {
                    rgtp_socket_sendto(surface->sock, send_buf, parity_len, 0,
                           (const struct sockaddr*)&peer_addr, peer_len);
                    atomic_fetch_add(&surface->bytes_sent, parity_len);
                }
            }
            if (block == UINT32_MAX) break;
        }
    }

    return RGTP_OK;
}
