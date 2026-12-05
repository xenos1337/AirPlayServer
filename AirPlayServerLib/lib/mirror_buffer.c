//
// Created by Administrator on 2019/1/29/029.
//
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <assert.h>

#include "mirror_buffer.h"
#include "raop_rtp.h"
#include "aes_ctr.h"
#include "ed25519/sha512.h"

struct mirror_buffer_s {
    logger_t *logger;
    /* The video payloads of one stream are one continuous AES-CTR stream:
     * key stream left over from a packet is used for the next one. */
    AES_CTR_CTX aes_ctx;
    /* AES key and IV */
    // requires secondary processing before use
    unsigned char aeskey[RAOP_AESKEY_LEN];
    unsigned char ecdh_secret[32];
};

void
mirror_buffer_init_aes(mirror_buffer_t *mirror_buffer, uint64_t streamConnectionID)
{
    sha512_context ctx;
    unsigned char eaeskey[64] = {0};
    unsigned char hash1[64];
    unsigned char hash2[64];
    char skeyall[64];
    char sivall[64];

    memcpy(eaeskey, mirror_buffer->aeskey, 16);
    sha512_init(&ctx);
    sha512_update(&ctx, eaeskey, 16);
    sha512_update(&ctx, mirror_buffer->ecdh_secret, 32);
    sha512_final(&ctx, eaeskey);

    snprintf(skeyall, sizeof(skeyall), "AirPlayStreamKey%llu", (unsigned long long)streamConnectionID);
    snprintf(sivall, sizeof(sivall), "AirPlayStreamIV%llu", (unsigned long long)streamConnectionID);
    sha512_init(&ctx);
    sha512_update(&ctx, (const unsigned char *)skeyall, strlen(skeyall));
    sha512_update(&ctx, eaeskey, 16);
    sha512_final(&ctx, hash1);

    sha512_init(&ctx);
    sha512_update(&ctx, (const unsigned char *)sivall, strlen(sivall));
    sha512_update(&ctx, eaeskey, 16);
    sha512_final(&ctx, hash2);

    AES_ctr_set_key(&mirror_buffer->aes_ctx, hash1, hash2, AES_MODE_128);
}

mirror_buffer_t *
mirror_buffer_init(logger_t *logger,
        const unsigned char *aeskey,
        const unsigned char *ecdh_secret)
{
    mirror_buffer_t *mirror_buffer;
    assert(aeskey);
    assert(ecdh_secret);
    mirror_buffer = calloc(1, sizeof(mirror_buffer_t));
    if (!mirror_buffer) {
        return NULL;
    }
    memcpy(mirror_buffer->aeskey, aeskey, RAOP_AESKEY_LEN);
    memcpy(mirror_buffer->ecdh_secret, ecdh_secret, 32);
    mirror_buffer->logger = logger;
    /* Until the stream SETUP supplies the connection ID. */
    mirror_buffer_init_aes(mirror_buffer, 0);
    return mirror_buffer;
}

void mirror_buffer_decrypt(mirror_buffer_t *mirror_buffer, const unsigned char* input, unsigned char* output, int inputLen) {
    if (inputLen > 0) {
        AES_ctr_encrypt(&mirror_buffer->aes_ctx, input, output, inputLen);
    }
}

void
mirror_buffer_destroy(mirror_buffer_t *mirror_buffer)
{
    free(mirror_buffer);
}
