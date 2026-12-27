// AES-128-CBC without padding. The firmware uses mbedTLS (aes_cbc_mbedtls.cpp);
// the host parity tests supply their own implementation.
#pragma once

#include <cstddef>
#include <cstdint>

// `length` is a multiple of 16. Returns false on failure.
bool aes128_cbc(bool encrypt, const uint8_t key[16], const uint8_t iv[16], const uint8_t* input,
                uint8_t* output, size_t length);
