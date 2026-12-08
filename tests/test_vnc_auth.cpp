// tests/test_vnc_auth.cpp
//
// DES and the VNC-auth response, against published vectors and values
// produced independently with OpenSSL / python-cryptography.
#include <cstdio>
#include <cstring>
#include <string>

#include "vnc_auth.hpp"

using namespace qmconsole;

static int failures = 0;

static std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

static void unhex(const char* h, uint8_t* out, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned v = 0;
        std::sscanf(h + 2 * i, "%2x", &v);
        out[i] = static_cast<uint8_t>(v);
    }
}

static void expect(bool ok, const char* what, const std::string& got = "") {
    if (ok) {
        std::printf("  ok   %s\n", what);
    } else {
        std::printf("  FAIL %s %s\n", what, got.c_str());
        failures = 1;
    }
}

int main() {
    std::printf("== DES ==\n");
    {
        uint8_t key[8], in[8], out[8];
        unhex("133457799bbcdff1", key, 8);
        unhex("0123456789abcdef", in, 8);
        des_encrypt_block(key, in, out);
        expect(hex(out, 8) == "85e813540f0ab405", "FIPS example vector", hex(out, 8));

        unhex("0123456789abcdef", key, 8);
        unhex("4e6f772069732074", in, 8);  // "Now is t"
        des_encrypt_block(key, in, out);
        expect(hex(out, 8) == "3fa40e8a984d4815", "NBS 'Now is t' vector", hex(out, 8));

        std::memset(key, 0, 8);
        std::memset(in, 0, 8);
        des_encrypt_block(key, in, out);
        expect(hex(out, 8) == "8ca64de9c1b123a7", "all-zero key and block", hex(out, 8));
    }

    std::printf("== VNC auth response ==\n");
    {
        uint8_t ch[16], resp[16];
        for (int i = 0; i < 16; ++i) ch[i] = static_cast<uint8_t>(i);
        vnc_auth_response("Zq3fK9wB", ch, resp);
        expect(hex(resp, 16) == "693b03e2f997f54a72fbaae95fcc48e9",
               "8-char password (bit-reversed key)", hex(resp, 16));

        for (int i = 0; i < 16; ++i) ch[i] = (i % 4 == 0) ? 0xde : (i % 4 == 1) ? 0xad
                                                          : (i % 4 == 2) ? 0xbe : 0xef;
        vnc_auth_response("abc", ch, resp);
        expect(hex(resp, 16) == "f3e2522122da8982f3e2522122da8982",
               "short password is zero padded", hex(resp, 16));

        uint8_t a[16], b[16];
        vnc_auth_response("Zq3fK9wB", ch, a);
        vnc_auth_response("Zq3fK9wBextra", ch, b);
        expect(std::memcmp(a, b, 16) == 0, "only the first 8 password bytes count");
    }

    std::printf("\n%s\n", failures ? "FAIL" : "PASS");
    return failures;
}
