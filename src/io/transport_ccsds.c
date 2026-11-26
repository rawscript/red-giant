/**
 * @file transport_ccsds.c
 * @brief RGTP native CCSDS Space Packet I/O backend (encryption-independent).
 *
 * Maps RGTP packets 1:1 into CCSDS Space Packets (Version-1, APID 0x3E0 by
 * default or cfg->apid).  Large RGTP packets are fragmented across multiple
 * Space Packets using the CCSDS Sequence Flags field and reassembled on recv.
 */

#include "rgtp/rgtp.h"
#include "rgtp_io_internal.h"
#include "../core/rgtp_alloc_internal.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <windows.h>
#else
#  include <unistd.h>
#  include <fcntl.h>
#  include <errno.h>
#endif

/* ── CCSDS Space Packet constants ───────────────────────────────────────── */

#define CCSDS_APID_RGTP       0x3E0u  /* Default 11-bit Application Process ID */
#define CCSDS_VERSION         0u      /* Version-1 Space Packet */
#define CCSDS_TYPE_TLM        0u      /* Telemetry (directionless) */
#define CCSDS_SEC_HDR_FLAG    0u      /* No secondary header */
#define CCSDS_PRIMARY_HDR_LEN 6u

#define CCSDS_SEQ_CONTINUE    0x00u
#define CCSDS_SEQ_FIRST       0x01u
#define CCSDS_SEQ_LAST        0x02u
#define CCSDS_SEQ_STANDALONE  0x03u

#ifndef CCSDS_MAX_FRAME_DATA
#define CCSDS_MAX_FRAME_DATA  1024u
#endif

/* ── Transport state ────────────────────────────────────────────────────── */

typedef struct {
#ifdef _WIN32
    HANDLE   handle;
#else
    int      dev_fd;
#endif
    uint16_t apid;
    uint16_t seq_count;
    uint8_t *reasm_buf;
    size_t   reasm_len;
    size_t   reasm_alloc;
    uint16_t reasm_expected_seq;
    int      reasm_active;
} ccsds_ctx_t;

/* ── Platform device I/O helpers ────────────────────────────────────────── */

static int ccsds_dev_write(ccsds_ctx_t *ctx, const uint8_t *buf, size_t len)
{
    size_t written = 0;
    while (written < len) {
#ifdef _WIN32
        DWORD n = 0;
        if (!WriteFile(ctx->handle, buf + written, (DWORD)(len - written), &n, NULL)) {
            return -1;
        }
        if (n == 0) return -1;
        written += (size_t)n;
#else
        ssize_t n = write(ctx->dev_fd, buf + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        written += (size_t)n;
#endif
    }
    return 0;
}

static int ccsds_dev_read_exact(ccsds_ctx_t *ctx, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
#ifdef _WIN32
        DWORD n = 0;
        if (!ReadFile(ctx->handle, buf + got, (DWORD)(len - got), &n, NULL)) {
            return -1;
        }
        if (n == 0) return (got == 0) ? 1 : -1;
        got += (size_t)n;
#else
        ssize_t n = read(ctx->dev_fd, buf + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return (got == 0) ? 1 : -1;
        got += (size_t)n;
#endif
    }
    return 0;
}

/* ── CCSDS header builders & parsers ────────────────────────────────────── */

static inline void build_ccsds_hdr(uint8_t hdr[CCSDS_PRIMARY_HDR_LEN],
                                   uint16_t apid, uint8_t seq_flags,
                                   uint16_t seq_count, uint16_t data_len)
{
    uint16_t ccsds_len = (data_len > 0) ? (uint16_t)(data_len - 1u) : 0u;

    hdr[0] = (uint8_t)((CCSDS_VERSION << 5) |
                       (CCSDS_TYPE_TLM << 4) |
                       (CCSDS_SEC_HDR_FLAG << 3) |
                       ((apid >> 8) & 0x07u));
    hdr[1] = (uint8_t)(apid & 0xFFu);
    hdr[2] = (uint8_t)((seq_flags << 6) | ((seq_count >> 8) & 0x3Fu));
    hdr[3] = (uint8_t)(seq_count & 0xFFu);
    hdr[4] = (uint8_t)(ccsds_len >> 8);
    hdr[5] = (uint8_t)(ccsds_len & 0xFFu);
}

static inline void parse_ccsds_hdr(const uint8_t hdr[CCSDS_PRIMARY_HDR_LEN],
                                   uint16_t *apid, uint8_t *seq_flags,
                                   uint16_t *seq_count, uint32_t *data_len)
{
    *apid      = (uint16_t)(((hdr[0] & 0x07u) << 8) | hdr[1]);
    *seq_flags = (uint8_t)((hdr[2] >> 6) & 0x03u);
    *seq_count = (uint16_t)(((hdr[2] & 0x3Fu) << 8) | hdr[3]);
    uint16_t ccsds_len = (uint16_t)((hdr[4] << 8) | hdr[5]);
    *data_len  = (uint32_t)ccsds_len + 1u;
}

/* ── Lifecycle ──────────────────────────────────────────────────────────── */

static void ccsds_destroy(rgtp_socket_t *sock)
{
    if (!sock || !sock->transport_ctx) return;
    ccsds_ctx_t *ctx = (ccsds_ctx_t *)sock->transport_ctx;
#ifdef _WIN32
    if (ctx->handle != INVALID_HANDLE_VALUE) {
        CloseHandle(ctx->handle);
        ctx->handle = INVALID_HANDLE_VALUE;
    }
#else
    if (ctx->dev_fd >= 0) {
        close(ctx->dev_fd);
        ctx->dev_fd = -1;
    }
#endif
    rgtp_free(ctx->reasm_buf);
    rgtp_free(ctx);
    sock->transport_ctx = NULL;
}

/* ── Packet send / recv ─────────────────────────────────────────────────── */

int rgtp_ccsds_send_packet(rgtp_socket_t *sock, const void *rgtp_pkt, size_t len)
{
    if (!sock || !sock->transport_ctx || !rgtp_pkt) return -1;
    if (len == 0) return 0;

    ccsds_ctx_t   *ctx       = (ccsds_ctx_t *)sock->transport_ctx;
    const uint8_t *src       = (const uint8_t *)rgtp_pkt;
    size_t         remaining = len;
    uint8_t        seq_flags = (len <= CCSDS_MAX_FRAME_DATA)
                               ? CCSDS_SEQ_STANDALONE
                               : CCSDS_SEQ_FIRST;

    while (remaining > 0) {
        size_t this_chunk = (remaining > CCSDS_MAX_FRAME_DATA)
                            ? CCSDS_MAX_FRAME_DATA : remaining;

        if (remaining <= CCSDS_MAX_FRAME_DATA && len > CCSDS_MAX_FRAME_DATA) {
            seq_flags = CCSDS_SEQ_LAST;
        }

        uint8_t buf[CCSDS_PRIMARY_HDR_LEN + CCSDS_MAX_FRAME_DATA];
        build_ccsds_hdr(buf, ctx->apid, seq_flags,
                        ctx->seq_count, (uint16_t)this_chunk);
        memcpy(buf + CCSDS_PRIMARY_HDR_LEN, src, this_chunk);

        if (ccsds_dev_write(ctx, buf, CCSDS_PRIMARY_HDR_LEN + this_chunk) != 0) {
            return -1;
        }

        ctx->seq_count = (uint16_t)((ctx->seq_count + 1u) & 0x3FFFu);
        remaining -= this_chunk;
        src       += this_chunk;
        seq_flags  = CCSDS_SEQ_CONTINUE;
    }

    return 0;
}

int rgtp_ccsds_recv_packet(rgtp_socket_t *sock, void *rgtp_buf, size_t *len)
{
    if (!sock || !sock->transport_ctx || !rgtp_buf || !len) return -1;
    ccsds_ctx_t *ctx = (ccsds_ctx_t *)sock->transport_ctx;

    uint8_t hdr[CCSDS_PRIMARY_HDR_LEN];
    int rc = ccsds_dev_read_exact(ctx, hdr, CCSDS_PRIMARY_HDR_LEN);
    if (rc != 0) return rc;

    uint16_t apid      = 0;
    uint8_t  seq_flags = 0;
    uint16_t seq_count = 0;
    uint32_t data_len  = 0;
    parse_ccsds_hdr(hdr, &apid, &seq_flags, &seq_count, &data_len);

    if (apid != ctx->apid) {
        uint8_t dummy[CCSDS_MAX_FRAME_DATA];
        while (data_len > 0) {
            size_t skip = (data_len > sizeof(dummy)) ? sizeof(dummy) : data_len;
            if (ccsds_dev_read_exact(ctx, dummy, skip) != 0) return -1;
            data_len -= (uint32_t)skip;
        }
        return 1;
    }

    uint8_t *payload = (uint8_t *)rgtp_malloc(data_len);
    if (!payload) return -1;

    if (ccsds_dev_read_exact(ctx, payload, data_len) != 0) {
        rgtp_free(payload);
        return -1;
    }

    if (seq_flags == CCSDS_SEQ_STANDALONE) {
        if (data_len > *len) {
            rgtp_free(payload);
            return -1;
        }
        memcpy(rgtp_buf, payload, data_len);
        *len = data_len;
        rgtp_free(payload);
        return 0;
    }

    if (!ctx->reasm_active) {
        if (seq_flags != CCSDS_SEQ_FIRST) {
            rgtp_free(payload);
            return -2;
        }
        ctx->reasm_active = 1;
        ctx->reasm_len    = 0;
        size_t needed = (size_t)data_len + 65536u;
        if (ctx->reasm_alloc < needed) {
            uint8_t *tmp = (uint8_t *)rgtp_malloc(needed);
            if (!tmp) {
                rgtp_free(payload);
                return -1;
            }
            rgtp_free(ctx->reasm_buf);
            ctx->reasm_buf   = tmp;
            ctx->reasm_alloc = needed;
        }
    } else if (seq_count != ctx->reasm_expected_seq) {
        ctx->reasm_active = 0;
        ctx->reasm_len    = 0;
        rgtp_free(payload);
        return -2;
    }

    if (ctx->reasm_len + data_len > ctx->reasm_alloc) {
        ctx->reasm_active = 0;
        ctx->reasm_len    = 0;
        rgtp_free(payload);
        return -1;
    }

    memcpy(ctx->reasm_buf + ctx->reasm_len, payload, data_len);
    ctx->reasm_len          += data_len;
    ctx->reasm_expected_seq  = (uint16_t)((seq_count + 1u) & 0x3FFFu);
    rgtp_free(payload);

    if (seq_flags == CCSDS_SEQ_LAST) {
        if (ctx->reasm_len > *len) {
            ctx->reasm_active = 0;
            ctx->reasm_len    = 0;
            return -1;
        }
        memcpy(rgtp_buf, ctx->reasm_buf, ctx->reasm_len);
        *len              = ctx->reasm_len;
        ctx->reasm_active = 0;
        ctx->reasm_len    = 0;
        return 0;
    }

    return 1;
}

/* ── Public API ─────────────────────────────────────────────────────────── */

rgtp_socket_t *rgtp_socket_create_ccsds(const char          *device,
                                        const rgtp_config_t *cfg)
{
    if (!device || !device[0]) return NULL;

    ccsds_ctx_t *ctx = (ccsds_ctx_t *)rgtp_calloc(1, sizeof(ccsds_ctx_t));
    if (!ctx) return NULL;

    ctx->apid = (cfg && cfg->apid) ? (uint16_t)(cfg->apid & 0x07FFu)
                                   : (uint16_t)CCSDS_APID_RGTP;

#ifdef _WIN32
    ctx->handle = CreateFileA(device,
                              GENERIC_READ | GENERIC_WRITE,
                              0,
                              NULL,
                              OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL,
                              NULL);
    if (ctx->handle == INVALID_HANDLE_VALUE) {
        rgtp_free(ctx);
        return NULL;
    }
#else
    ctx->dev_fd = open(device, O_RDWR | O_NOCTTY);
    if (ctx->dev_fd < 0) {
        rgtp_free(ctx);
        return NULL;
    }
#endif

    rgtp_socket_t *sock = (rgtp_socket_t *)rgtp_calloc(1, sizeof(rgtp_socket_t));
    if (!sock) {
#ifdef _WIN32
        CloseHandle(ctx->handle);
#else
        close(ctx->dev_fd);
#endif
        rgtp_free(ctx);
        return NULL;
    }

    sock->fd                = INVALID_SOCKET_FD;
    sock->backend           = RGTP_IO_CCSDS;
    sock->transport_ctx     = ctx;
    sock->transport_destroy = ccsds_destroy;
    if (cfg) sock->config   = *cfg;

    return sock;
}
