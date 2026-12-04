/**
 * @file rgtp_test.h
 * @brief Lightweight test harness for RGTP unit tests.
 *
 * Provides RGTP_ASSERT, RGTP_ASSERT_OK, RGTP_RUN_TEST, and RGTP_PRINT_RESULTS
 * macros. No external dependencies — pure C17.
 */

#ifndef RGTP_TEST_H
#define RGTP_TEST_H

#include <stdio.h>
#include <stdlib.h>
#include "rgtp/rgtp.h"

#ifdef __cplusplus
extern "C" {
#endif

static int rgtp_test_passed  = 0;
static int rgtp_test_failures = 0;
static const char* rgtp_current_test = "(none)";
static const uint8_t rgtp_test_aead_key[32] = {
    0x41, 0x11, 0x72, 0x83, 0x94, 0x25, 0x36, 0x47,
    0x58, 0x69, 0x7A, 0x8B, 0x9C, 0xAD, 0xBE, 0xCF,
    0xD0, 0xE1, 0xF2, 0x03, 0x14, 0x25, 0x36, 0x47,
    0x58, 0x69, 0x7A, 0x8B, 0x9C, 0xAD, 0xBE, 0xCF
};
static const uint8_t rgtp_test_manifest_auth_key[32] = {
    0xF1, 0xE2, 0xD3, 0xC4, 0xB5, 0xA6, 0x97, 0x88,
    0x79, 0x6A, 0x5B, 0x4C, 0x3D, 0x2E, 0x1F, 0x10,
    0x01, 0x12, 0x23, 0x34, 0x45, 0x56, 0x67, 0x78,
    0x89, 0x9A, 0xAB, 0xBC, 0xCD, 0xDE, 0xEF, 0xF0
};
static const rgtp_config_t rgtp_test_config = {
    .encryption_mode = RGTP_ENCRYPTION_REQUIRED,
    .aead_key = rgtp_test_aead_key,
    .manifest_auth_key = rgtp_test_manifest_auth_key
};

#define RGTP_ASSERT(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "  FAIL [%s]: %s (line %d)\n", \
                rgtp_current_test, (msg), __LINE__); \
        rgtp_test_failures++; \
    } \
} while(0)

#define RGTP_ASSERT_OK(expr) do { \
    rgtp_error_t _err = (expr); \
    if (_err != RGTP_OK) { \
        fprintf(stderr, "  FAIL [%s]: %s returned %s (line %d)\n", \
                rgtp_current_test, #expr, rgtp_strerror(_err), __LINE__); \
        rgtp_test_failures++; \
    } \
} while(0)

#define RGTP_ASSERT_ERR(expr, expected_err) do { \
    rgtp_error_t _err = (expr); \
    if (_err != (expected_err)) { \
        fprintf(stderr, "  FAIL [%s]: %s returned %s, expected %s (line %d)\n", \
                rgtp_current_test, #expr, \
                rgtp_strerror(_err), rgtp_strerror(expected_err), __LINE__); \
        rgtp_test_failures++; \
    } \
} while(0)

#define RGTP_RUN_TEST(fn) do { \
    rgtp_current_test = #fn; \
    int _before = rgtp_test_failures; \
    fn(); \
    if (rgtp_test_failures == _before) { \
        printf("  PASS %s\n", #fn); \
        rgtp_test_passed++; \
    } \
} while(0)

#define RGTP_PRINT_RESULTS() do { \
    printf("\n%d passed, %d failed\n", \
           rgtp_test_passed, rgtp_test_failures); \
} while(0)

#ifdef __cplusplus
}
#endif

#endif /* RGTP_TEST_H */
