#ifdef ARDUINO

#include <mbedtls/aes.h>

#include <cstring>

#include "aes_cbc.h"

bool aes128_cbc(bool encrypt, const uint8_t key[16], const uint8_t iv[16], const uint8_t* input,
                uint8_t* output, size_t length) {
  mbedtls_aes_context ctx;
  mbedtls_aes_init(&ctx);
  uint8_t chain[16];
  memcpy(chain, iv, 16);  // mbedTLS overwrites the IV as it goes
  int rc = encrypt ? mbedtls_aes_setkey_enc(&ctx, key, 128) : mbedtls_aes_setkey_dec(&ctx, key, 128);
  if (rc == 0) {
    rc = mbedtls_aes_crypt_cbc(&ctx, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, length, chain,
                               input, output);
  }
  mbedtls_aes_free(&ctx);
  return rc == 0;
}

#endif  // ARDUINO
