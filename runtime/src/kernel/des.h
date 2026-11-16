// DES and triple DES (FIPS 46-3), for the kernel's XcKeyTable /
// XcBlockCrypt / XcBlockCryptCBC: the game's network library encrypts its
// System Link traffic with them.
#pragma once
#include <cstdint>

namespace uc2rt::des {

// One DES key schedule: 16 round keys of 48 bits, one per uint64_t. Its 128
// bytes are exactly the Xbox's DES key table (XC_SERVICE_DES_TABLESIZE);
// triple DES uses three in a row (384 bytes).
struct Schedule {
    uint64_t k[16];
};
static_assert(sizeof(Schedule) == 128);

void key_schedule(const uint8_t key[8], Schedule *s);
// One 8-byte block, encrypting or decrypting.
void crypt(const Schedule &s, const uint8_t in[8], uint8_t out[8], bool encrypt);
// Triple DES, encrypt-decrypt-encrypt with three keys (s[0..2]); decrypting
// runs the inverse.
void crypt3(const Schedule s[3], const uint8_t in[8], uint8_t out[8], bool encrypt);

}  // namespace uc2rt::des
