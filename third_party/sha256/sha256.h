/*********************************************************************
 * Filename:   sha256.h
 * Author:     Brad Conte (brad AT bradconte.com)
 * Copyright:  This code is released into the public domain.
 * Details:    Defines the API for the corresponding SHA256 implementation.
 *             From https://github.com/B-Con/crypto-algorithms, vendored for
 *             The Darkness Recomp (platform/android).
 *********************************************************************/

#ifndef SHA256_H
#define SHA256_H

/*************************** HEADER FILES ***************************/
#include <stddef.h>
#include <stdint.h>

/****************************** MACROS ******************************/
#define SHA256_BLOCK_SIZE 32 /* SHA256 outputs a 32 byte digest */

/**************************** DATA TYPES ****************************/
typedef uint8_t SHA256_BYTE;  /* 8-bit byte */
typedef uint32_t SHA256_WORD; /* 32-bit word */

typedef struct {
    SHA256_BYTE data[64];
    SHA256_WORD datalen;
    uint64_t bitlen;
    SHA256_WORD state[8];
} SHA256_CTX;

#ifdef __cplusplus
extern "C" {
#endif

/*********************** FUNCTION DECLARATIONS **********************/
void sha256_init(SHA256_CTX *ctx);
void sha256_update(SHA256_CTX *ctx, const SHA256_BYTE data[], size_t len);
void sha256_final(SHA256_CTX *ctx, SHA256_BYTE hash[]);

#ifdef __cplusplus
}
#endif

/* One-shot digest. renderer/engine/world_vertex_prefix.h calls this on
 * non-Apple POSIX hosts in place of CommonCrypto's CC_SHA256. */
static inline void DarkSha256(const unsigned char *data, size_t len, unsigned char out[SHA256_BLOCK_SIZE]) {
    SHA256_CTX ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

#endif /* SHA256_H */
