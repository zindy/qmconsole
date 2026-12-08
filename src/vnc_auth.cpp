// src/vnc_auth.cpp
#include "vnc_auth.hpp"

#include <cstring>

namespace qmconsole {

namespace {

// All tables are straight from FIPS 46-3; bit numbers are 1-based, MSB first.
const uint8_t IP[64] = {58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4,
                        62, 54, 46, 38, 30, 22, 14, 6, 64, 56, 48, 40, 32, 24, 16, 8,
                        57, 49, 41, 33, 25, 17, 9,  1, 59, 51, 43, 35, 27, 19, 11, 3,
                        61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7};

const uint8_t FP[64] = {40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31,
                        38, 6, 46, 14, 54, 22, 62, 30, 37, 5, 45, 13, 53, 21, 61, 29,
                        36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27,
                        34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9,  49, 17, 57, 25};

const uint8_t E[48] = {32, 1,  2,  3,  4,  5,  4,  5,  6,  7,  8,  9,  8,  9,  10, 11,
                       12, 13, 12, 13, 14, 15, 16, 17, 16, 17, 18, 19, 20, 21, 20, 21,
                       22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32, 1};

const uint8_t P[32] = {16, 7, 20, 21, 29, 12, 28, 17, 1,  15, 23, 26, 5,  18, 31, 10,
                       2,  8, 24, 14, 32, 27, 3,  9,  19, 13, 30, 6,  22, 11, 4,  25};

const uint8_t PC1[56] = {57, 49, 41, 33, 25, 17, 9,  1,  58, 50, 42, 34, 26, 18,
                         10, 2,  59, 51, 43, 35, 27, 19, 11, 3,  60, 52, 44, 36,
                         63, 55, 47, 39, 31, 23, 15, 7,  62, 54, 46, 38, 30, 22,
                         14, 6,  61, 53, 45, 37, 29, 21, 13, 5,  28, 20, 12, 4};

const uint8_t PC2[48] = {14, 17, 11, 24, 1,  5,  3,  28, 15, 6,  21, 10, 23, 19, 12, 4,
                         26, 8,  16, 7,  27, 20, 13, 2,  41, 52, 31, 37, 47, 55, 30, 40,
                         51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};

const uint8_t SHIFTS[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};

const uint8_t SBOX[8][64] = {
    {14, 4,  13, 1, 2,  15, 11, 8,  3,  10, 6,  12, 5,  9,  0, 7,
     0,  15, 7,  4, 14, 2,  13, 1,  10, 6,  12, 11, 9,  5,  3, 8,
     4,  1,  14, 8, 13, 6,  2,  11, 15, 12, 9,  7,  3,  10, 5, 0,
     15, 12, 8,  2, 4,  9,  1,  7,  5,  11, 3,  14, 10, 0,  6, 13},
    {15, 1,  8,  14, 6,  11, 3,  4,  9,  7, 2,  13, 12, 0, 5,  10,
     3,  13, 4,  7,  15, 2,  8,  14, 12, 0, 1,  10, 6,  9, 11, 5,
     0,  14, 7,  11, 10, 4,  13, 1,  5,  8, 12, 6,  9,  3, 2,  15,
     13, 8,  10, 1,  3,  15, 4,  2,  11, 6, 7,  12, 0,  5, 14, 9},
    {10, 0,  9,  14, 6, 3,  15, 5,  1,  13, 12, 7,  11, 4,  2,  8,
     13, 7,  0,  9,  3, 4,  6,  10, 2,  8,  5,  14, 12, 11, 15, 1,
     13, 6,  4,  9,  8, 15, 3,  0,  11, 1,  2,  12, 5,  10, 14, 7,
     1,  10, 13, 0,  6, 9,  8,  7,  4,  15, 14, 3,  11, 5,  2,  12},
    {7,  13, 14, 3, 0,  6,  9,  10, 1,  2, 8, 5,  11, 12, 4,  15,
     13, 8,  11, 5, 6,  15, 0,  3,  4,  7, 2, 12, 1,  10, 14, 9,
     10, 6,  9,  0, 12, 11, 7,  13, 15, 1, 3, 14, 5,  2,  8,  4,
     3,  15, 0,  6, 10, 1,  13, 8,  9,  4, 5, 11, 12, 7,  2,  14},
    {2,  12, 4,  1,  7,  10, 11, 6,  8,  5,  3,  15, 13, 0, 14, 9,
     14, 11, 2,  12, 4,  7,  13, 1,  5,  0,  15, 10, 3,  9, 8,  6,
     4,  2,  1,  11, 10, 13, 7,  8,  15, 9,  12, 5,  6,  3, 0,  14,
     11, 8,  12, 7,  1,  14, 2,  13, 6,  15, 0,  9,  10, 4, 5,  3},
    {12, 1,  10, 15, 9, 2,  6,  8,  0,  13, 3,  4,  14, 7,  5,  11,
     10, 15, 4,  2,  7, 12, 9,  5,  6,  1,  13, 14, 0,  11, 3,  8,
     9,  14, 15, 5,  2, 8,  12, 3,  7,  0,  4,  10, 1,  13, 11, 6,
     4,  3,  2,  12, 9, 5,  15, 10, 11, 14, 1,  7,  6,  0,  8,  13},
    {4,  11, 2,  14, 15, 0, 8,  13, 3,  12, 9, 7,  5,  10, 6, 1,
     13, 0,  11, 7,  4,  9, 1,  10, 14, 3,  5, 12, 2,  15, 8, 6,
     1,  4,  11, 13, 12, 3, 7,  14, 10, 15, 6, 8,  0,  5,  9, 2,
     6,  11, 13, 8,  1,  4, 10, 7,  9,  5,  0, 15, 14, 2,  3, 12},
    {13, 2,  8,  4, 6,  15, 11, 1,  10, 9,  3,  14, 5,  0,  12, 7,
     1,  15, 13, 8, 10, 3,  7,  4,  12, 5,  6,  11, 0,  14, 9,  2,
     7,  11, 4,  1, 9,  12, 14, 2,  0,  6,  10, 13, 15, 3,  5,  8,
     2,  1,  14, 7, 4,  10, 8,  13, 15, 12, 9,  0,  3,  5,  6,  11}};

// Bit i (1-based, MSB first) of a byte string.
inline int bit_of(const uint8_t* b, int i) { return (b[(i - 1) / 8] >> (7 - (i - 1) % 8)) & 1; }

}  // namespace

void des_encrypt_block(const uint8_t key[8], const uint8_t in[8], uint8_t out[8]) {
    // Key schedule: PC-1, then 16 rounds of rotating the two 28-bit halves.
    uint8_t c[28], d[28];
    for (int i = 0; i < 28; ++i) {
        c[i] = static_cast<uint8_t>(bit_of(key, PC1[i]));
        d[i] = static_cast<uint8_t>(bit_of(key, PC1[28 + i]));
    }
    uint8_t subkey[16][48];
    for (int round = 0; round < 16; ++round) {
        for (int s = 0; s < SHIFTS[round]; ++s) {
            const uint8_t c0 = c[0], d0 = d[0];
            for (int i = 0; i < 27; ++i) {
                c[i] = c[i + 1];
                d[i] = d[i + 1];
            }
            c[27] = c0;
            d[27] = d0;
        }
        uint8_t cd[56];
        std::memcpy(cd, c, 28);
        std::memcpy(cd + 28, d, 28);
        for (int i = 0; i < 48; ++i) subkey[round][i] = cd[PC2[i] - 1];
    }

    // Initial permutation, then 16 Feistel rounds on the 32-bit halves.
    uint8_t l[32], r[32];
    for (int i = 0; i < 32; ++i) {
        l[i] = static_cast<uint8_t>(bit_of(in, IP[i]));
        r[i] = static_cast<uint8_t>(bit_of(in, IP[32 + i]));
    }
    for (int round = 0; round < 16; ++round) {
        uint8_t x[48];
        for (int i = 0; i < 48; ++i) x[i] = static_cast<uint8_t>(r[E[i] - 1] ^ subkey[round][i]);

        uint8_t sout[32];
        for (int box = 0; box < 8; ++box) {
            const uint8_t* b = x + box * 6;
            const int row = (b[0] << 1) | b[5];
            const int col = (b[1] << 3) | (b[2] << 2) | (b[3] << 1) | b[4];
            const uint8_t v = SBOX[box][row * 16 + col];
            for (int k = 0; k < 4; ++k) sout[box * 4 + k] = (v >> (3 - k)) & 1;
        }

        uint8_t nr[32];
        for (int i = 0; i < 32; ++i) nr[i] = static_cast<uint8_t>(l[i] ^ sout[P[i] - 1]);
        std::memcpy(l, r, 32);
        std::memcpy(r, nr, 32);
    }

    // Final permutation of R||L (the halves are swapped after the last round).
    uint8_t pre[64];
    std::memcpy(pre, r, 32);
    std::memcpy(pre + 32, l, 32);
    std::memset(out, 0, 8);
    for (int i = 0; i < 64; ++i) {
        if (pre[FP[i] - 1]) out[i / 8] = static_cast<uint8_t>(out[i / 8] | (0x80 >> (i % 8)));
    }
}

void vnc_auth_response(const std::string& password, const uint8_t challenge[16],
                       uint8_t response[16]) {
    uint8_t key[8] = {0};
    for (size_t i = 0; i < 8 && i < password.size(); ++i) {
        // VNC quirk: each key byte is used bit-reversed.
        uint8_t b = static_cast<uint8_t>(password[i]);
        uint8_t rev = 0;
        for (int k = 0; k < 8; ++k) rev = static_cast<uint8_t>((rev << 1) | ((b >> k) & 1));
        key[i] = rev;
    }
    des_encrypt_block(key, challenge, response);
    des_encrypt_block(key, challenge + 8, response + 8);
}

}  // namespace qmconsole
