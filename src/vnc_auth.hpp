// src/vnc_auth.hpp
//
// RFB "VNC authentication" (security type 2): the server sends a 16-byte
// challenge, the client returns it encrypted with DES using the password as
// the key. Implemented here so the binary needs no crypto library.
//
// DES is long broken and this is a challenge-response over a local socketpair
// to a one-shot password (see RfbTransport); it exists only because QEMU's VNC
// server speaks it.
#pragma once

#include <cstdint>
#include <string>

namespace qmconsole {

// Single-block DES encryption (ECB), exposed so it can be checked against the
// published test vectors.
void des_encrypt_block(const uint8_t key[8], const uint8_t in[8], uint8_t out[8]);

// The 16-byte answer to a VNC-auth challenge. Per the RFB spec the key is the
// first 8 bytes of the password (zero padded) with the bits of every byte
// reversed; the two 8-byte halves of the challenge are encrypted separately.
void vnc_auth_response(const std::string& password, const uint8_t challenge[16],
                       uint8_t response[16]);

}  // namespace qmconsole
