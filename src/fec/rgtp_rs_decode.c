/**
 * @file rgtp_rs_decode.c
 * @brief Reed-Solomon erasure decoder matching rgtp_rs_encode's systematic code.
 *
 * The encoder (rgtp_rs_encode.c) computes:
 *   R(x) = (x^t * D(x)) mod g(x),  where g(x) = prod_{r=0}^{t-1} (x - alpha^r)
 * and outputs systematic codeword:
 *   data[0..k-1]    -> coefficients of x^(t + 0) .. x^(t + k - 1)
 *   parity[0..t-1]  -> coefficients of x^0       .. x^(t - 1)
 *
 * Therefore every codeword satisfies C(alpha^r) = 0 for r = 0 .. t-1.
 * Given e <= t erasures at known positions, we compute the e syndromes S_0..S_{e-1}
 * over the non-erased positions and solve the e x e Vandermonde system
 *   sum_{c=0}^{e-1} x_c * (alpha^r)^{deg(e_c)} = S_r
 * via Gaussian elimination over GF(2^8).
 *
 * Requirements: 4.4
 */

#include "rgtp_fec_internal.h"

#include <string.h>   /* memset, memcpy */

/* ── Gaussian elimination over GF(2^8) ─────────────────────────────────── */

static rgtp_error_t gauss_elim(uint8_t dim, uint8_t mat[RGTP_RS_MAX_N][RGTP_RS_MAX_N + 1])
{
    for (uint8_t col = 0; col < dim; col++) {
        uint8_t pivot_row = dim;
        for (uint8_t row = col; row < dim; row++) {
            if (mat[row][col] != 0) { pivot_row = row; break; }
        }
        if (pivot_row == dim) {
            return RGTP_ERR_FEC_FAIL;
        }

        if (pivot_row != col) {
            for (uint8_t j = 0; j <= dim; j++) {
                uint8_t tmp = mat[col][j];
                mat[col][j] = mat[pivot_row][j];
                mat[pivot_row][j] = tmp;
            }
        }

        uint8_t inv_pivot = gf_inv(mat[col][col]);
        for (uint8_t j = col; j <= dim; j++) {
            mat[col][j] = gf_mul(mat[col][j], inv_pivot);
        }

        for (uint8_t row = 0; row < dim; row++) {
            if (row == col || mat[row][col] == 0) continue;
            uint8_t factor = mat[row][col];
            for (uint8_t j = col; j <= dim; j++) {
                mat[row][j] ^= gf_mul(factor, mat[col][j]);
            }
        }
    }
    return RGTP_OK;
}

/* Map codeword array index p in [0, n) to polynomial degree in C(x). */
static inline int pos_to_deg(uint8_t p, uint8_t k, uint8_t t)
{
    return (p < k) ? ((int)t + (int)p) : ((int)p - (int)k);
}

/* ── Decoder ────────────────────────────────────────────────────────────── */

rgtp_error_t rgtp_rs_decode(uint8_t        k,
                             uint8_t        n,
                             const uint8_t* received,
                             const uint8_t* erasure_pos,
                             uint8_t        erasure_count,
                             uint8_t*       data_out)
{
    if (received == NULL || data_out == NULL) {
        return RGTP_ERR_INVALID_ARG;
    }
    if (k == 0 || n == 0 || k >= n || n > RGTP_RS_MAX_N) {
        return RGTP_ERR_INVALID_ARG;
    }

    uint8_t t = (uint8_t)(n - k);
    if (erasure_count != 0 && erasure_pos == NULL) {
        return RGTP_ERR_INVALID_ARG;
    }
    if (erasure_count > t) {
        return RGTP_ERR_FEC_FAIL;
    }

    /* Deduplicate erased positions within [0, n). */
    uint8_t erased[RGTP_RS_MAX_N];
    memset(erased, 0, n);
    uint8_t erased_list[RGTP_RS_MAX_T];
    uint8_t num_erased = 0;

    if (erasure_pos != NULL) {
        for (uint8_t i = 0; i < erasure_count; i++) {
            uint8_t p = erasure_pos[i];
            if (p >= n) return RGTP_ERR_INVALID_ARG;
            if (erased[p]) return RGTP_ERR_INVALID_ARG;
            erased[p] = 1;
            if (num_erased >= t) return RGTP_ERR_FEC_FAIL;
            erased_list[num_erased++] = p;
        }
    }

    /* Start with received data symbols. */
    memcpy(data_out, received, k);
    if (num_erased == 0) {
        return RGTP_OK;
    }

    /* Compute syndromes S_r = sum_{p not erased} received[p] * (alpha^r)^{deg(p)}
     * and build the num_erased x num_erased system for the erased unknowns. */
    uint8_t mat[RGTP_RS_MAX_N][RGTP_RS_MAX_N + 1];
    memset(mat, 0, sizeof(mat));

    for (uint8_t r = 0; r < num_erased; r++) {
        uint8_t syndrome = 0;
        for (uint8_t p = 0; p < n; p++) {
            if (erased[p] || received[p] == 0) continue;
            int exp = ((int)r * pos_to_deg(p, k, t)) % 255;
            syndrome ^= gf_mul(received[p], gf_pow(2, (uint8_t)exp));
        }
        for (uint8_t c = 0; c < num_erased; c++) {
            int exp = ((int)r * pos_to_deg(erased_list[c], k, t)) % 255;
            mat[r][c] = gf_pow(2, (uint8_t)exp);
        }
        mat[r][num_erased] = syndrome;
    }

    rgtp_error_t err = gauss_elim(num_erased, mat);
    if (err != RGTP_OK) return err;

    /* Write recovered data symbols back into data_out. */
    for (uint8_t c = 0; c < num_erased; c++) {
        uint8_t p = erased_list[c];
        if (p < k) {
            data_out[p] = mat[c][num_erased];
        }
    }
    return RGTP_OK;
}
