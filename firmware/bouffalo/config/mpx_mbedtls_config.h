#pragma once
/* Only the cryptographic services used by the upstream local Bundle runtime. */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_PSA_CRYPTO_CLIENT
#define MBEDTLS_PSA_CRYPTO_CONFIG
#define MBEDTLS_PSA_CRYPTO_CONFIG_FILE "mpx_psa_config.h"
#define MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG
#define MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS
