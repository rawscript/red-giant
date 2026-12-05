#include "rgtp_io_internal.h"
#include "../core/rgtp_alloc_internal.h"

#include <string.h>

#define KISS_FEND 0xC0u
#define KISS_FESC 0xDBu
#define KISS_TFEND 0xDCu
#define KISS_TFESC 0xDDu
#define AX25_HEADER_LEN 16u
#define AX25_FCS_LEN 2u
#define CCSDS_HEADER_LEN 6u

static uint16_t ax25_fcs(const uint8_t* data, size_t len)
{
    uint16_t crc = 0xffffu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc & 1u) ? (uint16_t)((crc >> 1) ^ 0x8408u) : (uint16_t)(crc >> 1);
    }
    return (uint16_t)~crc;
}

static void ax25_address(uint8_t out[7], const char name[7], bool last)
{
    for (size_t i = 0; i < 6; ++i) {
        char c = (name && name[i]) ? name[i] : (i < 4 ? "RGTP"[i] : ' ');
        out[i] = (uint8_t)((uint8_t)c << 1);
    }
    out[6] = (uint8_t)(0x60u | (last ? 1u : 0u));
}

static int kiss_encode(const rgtp_socket_t* sock, const uint8_t* input, size_t input_len,
                       uint8_t* output, size_t output_cap, size_t* output_len)
{
    uint8_t* ax = rgtp_malloc(AX25_HEADER_LEN + input_len + AX25_FCS_LEN);
    if (!ax) return -1;
    ax25_address(ax, sock->config.ax25_destination, false);
    ax25_address(ax + 7, sock->config.ax25_source, true);
    ax[14] = 0x03; ax[15] = 0xF0;
    memcpy(ax + AX25_HEADER_LEN, input, input_len);
    uint16_t fcs = ax25_fcs(ax, AX25_HEADER_LEN + input_len);
    ax[AX25_HEADER_LEN + input_len] = (uint8_t)fcs;
    ax[AX25_HEADER_LEN + input_len + 1] = (uint8_t)(fcs >> 8);

    size_t n = 0;
    if (output_cap < 3) { rgtp_free(ax); return -1; }
    output[n++] = KISS_FEND; output[n++] = 0; /* data-port command */
    for (size_t i = 0; i < AX25_HEADER_LEN + input_len + AX25_FCS_LEN; ++i) {
        uint8_t b = ax[i];
        if (b == KISS_FEND || b == KISS_FESC) {
            if (n + 2 > output_cap) { rgtp_free(ax); return -1; }
            output[n++] = KISS_FESC;
            output[n++] = b == KISS_FEND ? KISS_TFEND : KISS_TFESC;
        } else {
            if (n + 1 > output_cap) { rgtp_free(ax); return -1; }
            output[n++] = b;
        }
    }
    if (n + 1 > output_cap) { rgtp_free(ax); return -1; }
    output[n++] = KISS_FEND;
    rgtp_free(ax);
    *output_len = n;
    return 0;
}

static int kiss_decode(const uint8_t* input, size_t input_len, uint8_t* output,
                       size_t output_cap, size_t* output_len)
{
    if (input_len < 3 || input[0] != KISS_FEND || input[1] != 0 || input[input_len - 1] != KISS_FEND)
        return -1;
    uint8_t* ax = rgtp_malloc(input_len);
    if (!ax) return -1;
    size_t n = 0;
    for (size_t i = 2; i + 1 < input_len; ++i) {
        uint8_t b = input[i];
        if (b == KISS_FESC) {
            if (++i + 1 >= input_len || (input[i] != KISS_TFEND && input[i] != KISS_TFESC)) { rgtp_free(ax); return -1; }
            b = input[i] == KISS_TFEND ? KISS_FEND : KISS_FESC;
        }
        ax[n++] = b;
    }
    if (n < AX25_HEADER_LEN + AX25_FCS_LEN || ax[14] != 0x03 || ax[15] != 0xF0) { rgtp_free(ax); return -1; }
    uint16_t fcs = (uint16_t)ax[n - 2] | ((uint16_t)ax[n - 1] << 8);
    if (fcs != ax25_fcs(ax, n - AX25_FCS_LEN) || n - AX25_HEADER_LEN - AX25_FCS_LEN > output_cap) { rgtp_free(ax); return -1; }
    *output_len = n - AX25_HEADER_LEN - AX25_FCS_LEN;
    memcpy(output, ax + AX25_HEADER_LEN, *output_len);
    rgtp_free(ax);
    return 0;
}

ssize_t rgtp_socket_sendto(rgtp_socket_t* sock, const void* data, size_t length, int flags,
                           const struct sockaddr* to, socklen_t to_len)
{
    if (!sock || !data || length > 65535u) return -1;
    if (sock->adapter == RGTP_ADAPTER_UDP)
        return sendto(sock->fd, (const char*)data, (int)length, flags, to, to_len);
    size_t cap = sock->adapter == RGTP_ADAPTER_KISS_AX25 ? length * 2u + 40u : length + CCSDS_HEADER_LEN;
    uint8_t* frame = rgtp_malloc(cap);
    if (!frame) return -1;
    size_t frame_len = 0;
    if (sock->adapter == RGTP_ADAPTER_KISS_AX25) {
        if (kiss_encode(sock, data, length, frame, cap, &frame_len) != 0) { rgtp_free(frame); return -1; }
    } else if (sock->adapter == RGTP_ADAPTER_CCSDS_UDP) {
        uint16_t apid = sock->config.apid ? sock->config.apid : 0x3e0u;
        if (length == 0 || length > 65536u) { rgtp_free(frame); return -1; }
        frame[0] = (uint8_t)((apid >> 8) & 0x07u); frame[1] = (uint8_t)apid;
        frame[2] = (uint8_t)(0xc0u | ((sock->adapter_sequence >> 8) & 0x3fu));
        frame[3] = (uint8_t)sock->adapter_sequence++;
        uint16_t ccsds_len = (uint16_t)(length - 1u);
        frame[4] = (uint8_t)(ccsds_len >> 8); frame[5] = (uint8_t)ccsds_len;
        memcpy(frame + CCSDS_HEADER_LEN, data, length); frame_len = length + CCSDS_HEADER_LEN;
    } else { rgtp_free(frame); return -1; }
    ssize_t sent = sendto(sock->fd, (const char*)frame, (int)frame_len, flags, to, to_len);
    rgtp_free(frame);
    return sent < 0 ? sent : (ssize_t)length;
}

ssize_t rgtp_socket_recvfrom(rgtp_socket_t* sock, void* data, size_t capacity, int flags,
                             struct sockaddr* from, socklen_t* from_len)
{
    if (!sock || !data) return -1;
    if (sock->adapter == RGTP_ADAPTER_UDP)
        return recvfrom(sock->fd, (char*)data, (int)capacity, flags, from, from_len);
    uint8_t raw[65536];
    ssize_t got = recvfrom(sock->fd, (char*)raw, (int)sizeof(raw), flags, from, from_len);
    if (got <= 0) return got;
    size_t decoded = 0;
    if (sock->adapter == RGTP_ADAPTER_KISS_AX25) {
        if (kiss_decode(raw, (size_t)got, data, capacity, &decoded) != 0) return -1;
    } else if (sock->adapter == RGTP_ADAPTER_CCSDS_UDP) {
        if (got < CCSDS_HEADER_LEN) return -1;
        size_t declared = ((size_t)raw[4] << 8 | raw[5]) + 1u;
        uint16_t apid = (uint16_t)(((raw[0] & 0x07u) << 8) | raw[1]);
        uint16_t expected = sock->config.apid ? sock->config.apid : 0x3e0u;
        if (apid != expected || declared != (size_t)got - CCSDS_HEADER_LEN || declared > capacity) return -1;
        memcpy(data, raw + CCSDS_HEADER_LEN, declared); decoded = declared;
    } else return -1;
    return (ssize_t)decoded;
}
