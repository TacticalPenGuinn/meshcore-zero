#include "sha256.h"

#include <string.h>

// The firmware lists mbedtls_sha256, but that symbol is disabled for apps.

static uint32_t rotr32(uint32_t value, uint32_t bits) {
    return (value >> bits) | (value << (32 - bits));
}

void sha256_first16(const uint8_t* msg, size_t len, uint8_t out[16]) {
    static const uint32_t round_const[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2,
    };
    uint8_t block[64];
    uint32_t word[64];
    memset(block, 0, sizeof(block));
    if(len > 55) len = 55;
    memcpy(block, msg, len);
    block[len] = 0x80;
    uint64_t bit_len = (uint64_t)len * 8;
    block[60] = (uint8_t)(bit_len >> 24);
    block[61] = (uint8_t)(bit_len >> 16);
    block[62] = (uint8_t)(bit_len >> 8);
    block[63] = (uint8_t)bit_len;

    for(int i = 0; i < 16; i++) {
        word[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
                  ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
    }
    for(int i = 16; i < 64; i++) {
        uint32_t small = rotr32(word[i - 15], 7) ^ rotr32(word[i - 15], 18) ^ (word[i - 15] >> 3);
        uint32_t large = rotr32(word[i - 2], 17) ^ rotr32(word[i - 2], 19) ^ (word[i - 2] >> 10);
        word[i] = word[i - 16] + small + word[i - 7] + large;
    }

    uint32_t a = 0x6a09e667;
    uint32_t b = 0xbb67ae85;
    uint32_t c = 0x3c6ef372;
    uint32_t d = 0xa54ff53a;
    uint32_t e = 0x510e527f;
    uint32_t f = 0x9b05688c;
    uint32_t g = 0x1f83d9ab;
    uint32_t h = 0x5be0cd19;
    for(int i = 0; i < 64; i++) {
        uint32_t upper = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t choose = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + upper + choose + round_const[i] + word[i];
        uint32_t lower = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = lower + majority;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    a += 0x6a09e667;
    b += 0xbb67ae85;
    c += 0x3c6ef372;
    d += 0xa54ff53a;
    uint32_t digest[4] = {a, b, c, d};
    for(int i = 0; i < 4; i++) {
        out[i * 4] = (uint8_t)(digest[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(digest[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(digest[i] >> 8);
        out[i * 4 + 3] = (uint8_t)digest[i];
    }
}
