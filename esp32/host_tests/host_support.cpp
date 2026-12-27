// What the firmware gets from the ESP32 platform, for the host build: AES-CBC
// (through the system's OpenSSL) and logging (to stderr).
#include <cstdarg>
#include <cstdio>
#include <string>

#include "aes_cbc.h"
#include "log.h"

extern "C" {
typedef struct evp_cipher_ctx_st EVP_CIPHER_CTX;
typedef struct evp_cipher_st EVP_CIPHER;
typedef struct engine_st ENGINE;
EVP_CIPHER_CTX* EVP_CIPHER_CTX_new(void);
void EVP_CIPHER_CTX_free(EVP_CIPHER_CTX* ctx);
const EVP_CIPHER* EVP_aes_128_cbc(void);
int EVP_CipherInit_ex(EVP_CIPHER_CTX* ctx, const EVP_CIPHER* type, ENGINE* impl, const unsigned char* key,
                      const unsigned char* iv, int enc);
int EVP_CIPHER_CTX_set_padding(EVP_CIPHER_CTX* ctx, int pad);
int EVP_CipherUpdate(EVP_CIPHER_CTX* ctx, unsigned char* out, int* outl, const unsigned char* in, int inl);
int EVP_CipherFinal_ex(EVP_CIPHER_CTX* ctx, unsigned char* out, int* outl);
}

bool aes128_cbc(bool encrypt, const uint8_t key[16], const uint8_t iv[16], const uint8_t* input, uint8_t* output,
                size_t length) {
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  int written = 0, last = 0;
  bool ok = ctx && EVP_CipherInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key, iv, encrypt ? 1 : 0) == 1 &&
            EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 &&
            EVP_CipherUpdate(ctx, output, &written, input, static_cast<int>(length)) == 1 &&
            EVP_CipherFinal_ex(ctx, output + written, &last) == 1 && written + last == static_cast<int>(length);
  EVP_CIPHER_CTX_free(ctx);
  return ok;
}

void logLine(char level, const char* format, ...) {
  va_list args;
  va_start(args, format);
  fprintf(stderr, "%c ", level);
  vfprintf(stderr, format, args);
  fputc('\n', stderr);
  va_end(args);
}

std::string recentLog() { return ""; }
