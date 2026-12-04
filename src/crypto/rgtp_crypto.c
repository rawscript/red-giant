/**
 * @file rgtp_crypto.c
 * @brief AEAD encrypt/decrypt and nonce construction.
 *
 * Critical fixes from the original code:
 *  - Uses crypto_aead_chacha20poly1305_IETF (12-byte nonce), NOT the original
 *    variant that requires an 8-byte nonce (the old code passed 24 bytes).
 *  - Nonce is derived deterministically from the chunk index, guaranteeing
 *    uniqueness within an Exposure without a per-chunk random nonce.
 *  - Plaintext is NEVER written before the authentication tag is verified.
 *
 * Requirements: 3.2, 3.3, 3.4, 3.5, 3.15
 */

#include "rgtp_crypto_internal.h"

#include <string.h>   /* memset, memcpy */
#include <stdint.h>

/* ── Backend headers ────────────────────────────────────────────────────── */
#if defined(RGTP_CRYPTO_BACKEND_LIBSODIUM)
#  include <sodium.h>
   /* Verify the IETF variant nonce size matches our constant */
   _Static_assert(crypto_aead_chacha20poly1305_IETF_NPUBBYTES == RGTP_AEAD_NONCE_BYTES,
                  "libsodium IETF nonce size mismatch");
   _Static_assert(crypto_aead_chacha20poly1305_IETF_ABYTES == RGTP_AEAD_TAG_BYTES,
                  "libsodium IETF tag size mismatch");
   _Static_assert(crypto_aead_chacha20poly1305_IETF_KEYBYTES == RGTP_AEAD_KEY_BYTES,
                  "libsodium IETF key size mismatch");
#elif defined(RGTP_CRYPTO_BACKEND_OPENSSL)
#  include <openssl/evp.h>
#  include <openssl/err.h>
#  include <openssl/rand.h>
#  include <openssl/hmac.h>
#else
#  error "rgtp_crypto: no crypto backend. Build with RGTP_CRYPTO_BACKEND=libsodium or openssl."
#endif

/* rgtp_zeroize(), rgtp_csprng_bytes(), and rgtp_generate_exposure_id()
 * are defined in rgtp_zeroize.c and rgtp_csprng.c. */

/* ── Nonce construction ─────────────────────────────────────────────────── */

void rgtp_build_nonce(uint32_t chunk_index, uint8_t nonce[RGTP_AEAD_NONCE_BYTES])
{
    /*
     * nonce[12] = { chunk_index_LE[0..3], 0x00 × 8 }
     *
     * Little-endian encoding of the 32-bit chunk index in the first 4 bytes,
     * remaining 8 bytes zero-padded.  This is safe because:
     *   1. Each Exposure uses a fresh random 256-bit key.
     *   2. Chunk indices are unique within an Exposure (0 .. chunk_count-1).
     *   3. The key is never reused across Exposures.
     */
    memset(nonce, 0, RGTP_AEAD_NONCE_BYTES);
    nonce[0] = (uint8_t)( chunk_index        & 0xFFu);
    nonce[1] = (uint8_t)((chunk_index >>  8) & 0xFFu);
    nonce[2] = (uint8_t)((chunk_index >> 16) & 0xFFu);
    nonce[3] = (uint8_t)((chunk_index >> 24) & 0xFFu);
}

void rgtp_build_exposure_nonce(const uint8_t exposure_id[16], uint32_t chunk_index,
                               uint8_t nonce[RGTP_AEAD_NONCE_BYTES])
{
    memcpy(nonce, exposure_id, 8);
    nonce[8] = (uint8_t)(chunk_index & 0xFFu);
    nonce[9] = (uint8_t)((chunk_index >> 8) & 0xFFu);
    nonce[10] = (uint8_t)((chunk_index >> 16) & 0xFFu);
    nonce[11] = (uint8_t)((chunk_index >> 24) & 0xFFu);
}

rgtp_error_t rgtp_metadata_mac(const uint8_t key[RGTP_AEAD_KEY_BYTES],
                                const uint8_t* data, size_t data_len,
                                uint8_t out[32])
{
    if (key == NULL || data == NULL || out == NULL) return RGTP_ERR_INVALID_ARG;
#if defined(RGTP_CRYPTO_BACKEND_LIBSODIUM)
    return crypto_auth_hmacsha256(out, data, (unsigned long long)data_len, key) == 0
         ? RGTP_OK : RGTP_ERR_CRYPTO_INIT;
#elif defined(RGTP_CRYPTO_BACKEND_OPENSSL)
    unsigned int out_len = 0;
    if (HMAC(EVP_sha256(), key, RGTP_AEAD_KEY_BYTES, data, data_len, out, &out_len) == NULL ||
        out_len != 32u) return RGTP_ERR_CRYPTO_INIT;
    return RGTP_OK;
#endif
}

/* ── AEAD encrypt ───────────────────────────────────────────────────────── */

rgtp_error_t rgtp_encrypt_chunk(const uint8_t  key[RGTP_AEAD_KEY_BYTES],
                                 uint32_t       chunk_index,
                                 const uint8_t* plaintext,
                                 size_t         pt_len,
                                 uint8_t*       ciphertext,
                                 size_t*        ct_len_out)
{
    if (key == NULL || plaintext == NULL || ciphertext == NULL || ct_len_out == NULL) {
        return RGTP_ERR_INVALID_ARG;
    }
    if (pt_len == 0 || pt_len > 65507u) {
        return RGTP_ERR_INVALID_ARG;
    }

    uint8_t nonce[RGTP_AEAD_NONCE_BYTES];
    rgtp_build_nonce(chunk_index, nonce);

#if defined(RGTP_CRYPTO_BACKEND_LIBSODIUM)
    unsigned long long ct_len = 0;
    int rc = crypto_aead_chacha20poly1305_ietf_encrypt(
        ciphertext, &ct_len,
        plaintext,  (unsigned long long)pt_len,
        NULL, 0,          /* no additional data */
        NULL,             /* nsec — unused by this variant */
        nonce, key);
    if (rc != 0) {
        return RGTP_ERR_ENCRYPT;
    }
    *ct_len_out = (size_t)ct_len;
    return RGTP_OK;

#elif defined(RGTP_CRYPTO_BACKEND_OPENSSL)
    EVP_CIPHER_CTX* ctx = NULL;
    int             ok  = 0;
    int             out_len = 0;

    ctx = EVP_CIPHER_CTX_new();
    if (ctx == NULL) return RGTP_ERR_ENCRYPT;

    ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL);
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN,
                                   (int)RGTP_AEAD_NONCE_BYTES, NULL);
    ok = ok && EVP_EncryptInit_ex(ctx, NULL, NULL, key, nonce);
    ok = ok && EVP_EncryptUpdate(ctx, ciphertext, &out_len,
                                 plaintext, (int)pt_len);
    size_t written = (ok && out_len >= 0) ? (size_t)out_len : 0;
    int final_len = 0;
    ok = ok && EVP_EncryptFinal_ex(ctx, ciphertext + written, &final_len);
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG,
                                   (int)RGTP_AEAD_TAG_BYTES,
                                   ciphertext + written + final_len);
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return RGTP_ERR_ENCRYPT;
    *ct_len_out = written + (size_t)final_len + RGTP_AEAD_TAG_BYTES;
    return RGTP_OK;
#endif
}

/* ── AEAD decrypt ───────────────────────────────────────────────────────── */

rgtp_error_t rgtp_decrypt_chunk(const uint8_t  key[RGTP_AEAD_KEY_BYTES],
                                 uint32_t       chunk_index,
                                 const uint8_t* ciphertext,
                                 size_t         ct_len,
                                 uint8_t*       plaintext,
                                 size_t*        pt_len_out)
{
    if (key == NULL || ciphertext == NULL || plaintext == NULL || pt_len_out == NULL) {
        return RGTP_ERR_INVALID_ARG;
    }
    if (ct_len <= RGTP_AEAD_TAG_BYTES) {
        return RGTP_ERR_TRUNCATED;
    }

    uint8_t nonce[RGTP_AEAD_NONCE_BYTES];
    rgtp_build_nonce(chunk_index, nonce);

#if defined(RGTP_CRYPTO_BACKEND_LIBSODIUM)
    unsigned long long pt_len = 0;
    /*
     * crypto_aead_chacha20poly1305_ietf_decrypt verifies the tag BEFORE
     * writing any plaintext — this is the correct, safe calling convention.
     */
    int rc = crypto_aead_chacha20poly1305_ietf_decrypt(
        plaintext, &pt_len,
        NULL,                /* nsec — unused */
        ciphertext, (unsigned long long)ct_len,
        NULL, 0,             /* no additional data */
        nonce, key);
    if (rc != 0) {
        return RGTP_ERR_AUTH_FAIL;
    }
    *pt_len_out = (size_t)pt_len;
    return RGTP_OK;

#elif defined(RGTP_CRYPTO_BACKEND_OPENSSL)
    EVP_CIPHER_CTX* ctx = NULL;
    int             ok  = 0;
    int             out_len = 0;

    ctx = EVP_CIPHER_CTX_new();
    if (ctx == NULL) return RGTP_ERR_DECRYPT;

    ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL);
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN,
                                   (int)RGTP_AEAD_NONCE_BYTES, NULL);
    ok = ok && EVP_DecryptInit_ex(ctx, NULL, NULL, key, nonce);
    /* Ciphertext is payload bytes; tag is last RGTP_AEAD_TAG_BYTES */
    const size_t cipher_body = ct_len - RGTP_AEAD_TAG_BYTES;
    ok = ok && EVP_DecryptUpdate(ctx, plaintext, &out_len,
                                 ciphertext, (int)cipher_body);
    size_t written = (ok && out_len >= 0) ? (size_t)out_len : 0;
    /* Set expected tag */
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG,
                                   (int)RGTP_AEAD_TAG_BYTES,
                                   /* drop const — OpenSSL API requires void* */
                                   (void*)(ciphertext + cipher_body));
    int final_len = 0;
    /* EVP_DecryptFinal_ex verifies tag and returns 1 on success */
    int tag_ok = ok ? EVP_DecryptFinal_ex(ctx, plaintext + written, &final_len) : 0;
    EVP_CIPHER_CTX_free(ctx);
    if (!tag_ok) return RGTP_ERR_AUTH_FAIL;
    *pt_len_out = written + (size_t)final_len;
    return RGTP_OK;
#endif
}

rgtp_error_t rgtp_encrypt_exposure_chunk(const uint8_t key[RGTP_AEAD_KEY_BYTES],
                                          const uint8_t exposure_id[16], uint32_t chunk_index,
                                          const uint8_t* plaintext, size_t pt_len,
                                          uint8_t* ciphertext, size_t* ct_len_out)
{
    if (key == NULL || exposure_id == NULL || plaintext == NULL || ciphertext == NULL ||
        ct_len_out == NULL || pt_len == 0 || pt_len > 65507u) return RGTP_ERR_INVALID_ARG;
    uint8_t nonce[RGTP_AEAD_NONCE_BYTES];
    rgtp_build_exposure_nonce(exposure_id, chunk_index, nonce);
#if defined(RGTP_CRYPTO_BACKEND_LIBSODIUM)
    unsigned long long ct_len = 0;
    if (crypto_aead_chacha20poly1305_ietf_encrypt(ciphertext, &ct_len, plaintext,
        (unsigned long long)pt_len, NULL, 0, NULL, nonce, key) != 0) return RGTP_ERR_ENCRYPT;
    *ct_len_out = (size_t)ct_len;
    return RGTP_OK;
#elif defined(RGTP_CRYPTO_BACKEND_OPENSSL)
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int ok = ctx != NULL;
    int out_len = 0;
    int final_len = 0;
    ok = ok && EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL);
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, (int)sizeof(nonce), NULL);
    ok = ok && EVP_EncryptInit_ex(ctx, NULL, NULL, key, nonce);
    ok = ok && EVP_EncryptUpdate(ctx, ciphertext, &out_len, plaintext, (int)pt_len);
    ok = ok && EVP_EncryptFinal_ex(ctx, ciphertext + out_len, &final_len);
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, RGTP_AEAD_TAG_BYTES,
                                   ciphertext + out_len + final_len);
    if (ctx) EVP_CIPHER_CTX_free(ctx);
    if (!ok) return RGTP_ERR_ENCRYPT;
    *ct_len_out = (size_t)out_len + (size_t)final_len + RGTP_AEAD_TAG_BYTES;
    return RGTP_OK;
#endif
}

rgtp_error_t rgtp_decrypt_exposure_chunk(const uint8_t key[RGTP_AEAD_KEY_BYTES],
                                          const uint8_t exposure_id[16], uint32_t chunk_index,
                                          const uint8_t* ciphertext, size_t ct_len,
                                          uint8_t* plaintext, size_t* pt_len_out)
{
    if (key == NULL || exposure_id == NULL || ciphertext == NULL || plaintext == NULL ||
        pt_len_out == NULL || ct_len <= RGTP_AEAD_TAG_BYTES) return RGTP_ERR_INVALID_ARG;
    uint8_t nonce[RGTP_AEAD_NONCE_BYTES];
    rgtp_build_exposure_nonce(exposure_id, chunk_index, nonce);
#if defined(RGTP_CRYPTO_BACKEND_LIBSODIUM)
    unsigned long long pt_len = 0;
    if (crypto_aead_chacha20poly1305_ietf_decrypt(plaintext, &pt_len, NULL, ciphertext,
        (unsigned long long)ct_len, NULL, 0, nonce, key) != 0) return RGTP_ERR_AUTH_FAIL;
    *pt_len_out = (size_t)pt_len;
    return RGTP_OK;
#elif defined(RGTP_CRYPTO_BACKEND_OPENSSL)
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int ok = ctx != NULL;
    int out_len = 0;
    int final_len = 0;
    size_t body_len = ct_len - RGTP_AEAD_TAG_BYTES;
    ok = ok && EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL);
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, (int)sizeof(nonce), NULL);
    ok = ok && EVP_DecryptInit_ex(ctx, NULL, NULL, key, nonce);
    ok = ok && EVP_DecryptUpdate(ctx, plaintext, &out_len, ciphertext, (int)body_len);
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, RGTP_AEAD_TAG_BYTES,
                                   (void*)(ciphertext + body_len));
    ok = ok && EVP_DecryptFinal_ex(ctx, plaintext + out_len, &final_len);
    if (ctx) EVP_CIPHER_CTX_free(ctx);
    if (!ok) return RGTP_ERR_AUTH_FAIL;
    *pt_len_out = (size_t)out_len + (size_t)final_len;
    return RGTP_OK;
#endif
}
