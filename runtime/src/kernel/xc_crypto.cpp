// The kernel's crypto exports (Task 7).
//
// SHA-1, HMAC-SHA1 and RC4 are implemented exactly: XAPI uses them for save
// signatures (XCalculateSignature) and content hashes. The SHA context is our
// own layout inside the caller's 116-byte XBOX SHA context; the RC4 key
// struct is the Xbox's {UCHAR perm[256]; UCHAR index1, index2}.
//
// DES/3DES (XcKeyTable, XcBlockCryptCBC), RSA (XcModExp,
// XcVerifyPKCS1Signature) are only used by the Xbox Live and secure-network
// libraries, which v1 does not support (networking reports no link). Reaching
// one ends the run with a report naming it (ruling R16).
#include <cstdio>
#include <cstring>

#include "kernel/dispatch.h"
#include "kernel/objects.h"

using namespace uc2rt;

namespace {

// SHA-1 context inside guest memory: h[5], count (bytes, u64), buffer[64].
constexpr uint32_t H = 0, COUNT = 20, BUFFER = 28;

uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

void sha1_block(uint32_t h[5], const uint8_t *p) {
  uint32_t w[80];
  for (int i = 0; i < 16; i++) w[i] = uint32_t(p[4 * i]) << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
  for (int i = 0; i < 80; i++) {
    uint32_t f, k;
    if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
    else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
    else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
    else f = b ^ c ^ d, k = 0xCA62C1D6;
    const uint32_t t = rol(a, 5) + f + e + k + w[i];
    e = d;
    d = c;
    c = rol(b, 30);
    b = a;
    a = t;
  }
  h[0] += a;
  h[1] += b;
  h[2] += c;
  h[3] += d;
  h[4] += e;
}

struct Sha1 {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  uint64_t count = 0;
  uint8_t buf[64] = {};
  void update(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
      buf[count % 64] = p[i];
      if (++count % 64 == 0) sha1_block(h, buf);
    }
  }
  void final(uint8_t out[20]) {
    const uint64_t bits = count * 8;
    const uint8_t pad = 0x80, zero = 0;
    update(&pad, 1);
    while (count % 64 != 56) update(&zero, 1);
    for (int i = 7; i >= 0; i--) {
      const uint8_t b = uint8_t(bits >> (8 * i));
      update(&b, 1);
    }
    for (int i = 0; i < 5; i++)
      for (int j = 0; j < 4; j++) out[4 * i + j] = uint8_t(h[i] >> (24 - 8 * j));
  }
};

Sha1 load(uint32_t ctx) {
  Sha1 s;
  std::memcpy(s.h, uc2_mem + ctx + H, 20);
  std::memcpy(&s.count, uc2_mem + ctx + COUNT, 8);
  std::memcpy(s.buf, uc2_mem + ctx + BUFFER, 64);
  return s;
}
void store(uint32_t ctx, const Sha1 &s) {
  std::memcpy(uc2_mem + ctx + H, s.h, 20);
  std::memcpy(uc2_mem + ctx + COUNT, &s.count, 8);
  std::memcpy(uc2_mem + ctx + BUFFER, s.buf, 64);
}

[[noreturn]] void network_crypto(const char *name) {
  char buf[160];
  std::snprintf(buf, sizeof buf, "%s is used only by Xbox Live / secure networking, which is not supported", name);
  fatal(70, buf);
}

}  // namespace

namespace uc2rt::kernel {
// HMAC-SHA1 over in1 || in2 (host pointers).
void hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *in1, size_t n1, const uint8_t *in2, size_t n2,
               uint8_t out[20]) {
  uint8_t k[64] = {};
  if (klen > 64) {
    Sha1 s;
    s.update(key, klen);
    s.final(k);
  } else {
    std::memcpy(k, key, klen);
  }
  uint8_t ipad[64], opad[64];
  for (int i = 0; i < 64; i++) {
    ipad[i] = k[i] ^ 0x36;
    opad[i] = k[i] ^ 0x5C;
  }
  uint8_t inner[20];
  Sha1 a;
  a.update(ipad, 64);
  if (n1) a.update(in1, n1);
  if (n2) a.update(in2, n2);
  a.final(inner);
  Sha1 b;
  b.update(opad, 64);
  b.update(inner, 20);
  b.final(out);
}
}  // namespace uc2rt::kernel

// XcSHAInit(PUCHAR pbSHAContext)
UC2_KERNEL(XcSHAInit) {
  store(a[0], Sha1{});
  return 0;
}

// XcSHAUpdate(PUCHAR pbSHAContext, PUCHAR pbInput, ULONG dwInputLength)
UC2_KERNEL(XcSHAUpdate) {
  Sha1 s = load(a[0]);
  s.update(uc2_mem + a[1], a[2]);
  store(a[0], s);
  return 0;
}

// XcSHAFinal(PUCHAR pbSHAContext, PUCHAR pbDigest)
UC2_KERNEL(XcSHAFinal) {
  Sha1 s = load(a[0]);
  uint8_t d[20];
  s.final(d);
  std::memcpy(uc2_mem + a[1], d, 20);
  return 0;
}

// XcHMAC(PUCHAR pbKey, ULONG dwKeyLength, PUCHAR pbInput, ULONG dwInputLength, PUCHAR pbInput2,
//   ULONG dwInputLength2, PUCHAR pbDigest)
UC2_KERNEL(XcHMAC) {
  uint8_t d[20];
  kernel::hmac_sha1(uc2_mem + a[0], a[1], a[2] ? uc2_mem + a[2] : nullptr, a[2] ? a[3] : 0,
                    a[4] ? uc2_mem + a[4] : nullptr, a[4] ? a[5] : 0, d);
  std::memcpy(uc2_mem + a[6], d, 20);
  return 0;
}

// XcRC4Key(PUCHAR pbKeyStruct, ULONG dwKeyLength, PUCHAR pbKey)
UC2_KERNEL(XcRC4Key) {
  uint8_t *s = uc2_mem + a[0];
  const uint8_t *key = uc2_mem + a[2];
  const uint32_t n = a[1];
  for (int i = 0; i < 256; i++) s[i] = uint8_t(i);
  uint8_t j = 0;
  for (int i = 0; i < 256; i++) {
    j = uint8_t(j + s[i] + (n ? key[i % n] : 0));
    std::swap(s[i], s[j]);
  }
  s[256] = 0;
  s[257] = 0;
  return 0;
}

// XcRC4Crypt(PUCHAR pbKeyStruct, ULONG dwInputLength, PUCHAR pbInput): in place.
UC2_KERNEL(XcRC4Crypt) {
  uint8_t *s = uc2_mem + a[0];
  uint8_t *p = uc2_mem + a[2];
  uint8_t i = s[256], j = s[257];
  for (uint32_t k = 0; k < a[1]; k++) {
    i = uint8_t(i + 1);
    j = uint8_t(j + s[i]);
    std::swap(s[i], s[j]);
    p[k] ^= s[uint8_t(s[i] + s[j])];
  }
  s[256] = i;
  s[257] = j;
  return 0;
}

// XcDESKeyParity(PUCHAR pbKey, ULONG dwKeyLength): odd parity in each byte's low bit.
UC2_KERNEL(XcDESKeyParity) {
  for (uint32_t i = 0; i < a[1]; i++) {
    uint8_t b = uc2_mem[a[0] + i] & 0xFE;
    const int ones = __builtin_popcount(b);
    uc2_mem[a[0] + i] = uint8_t(b | ((ones & 1) ? 0 : 1));
  }
  return 0;
}

UC2_KERNEL(XcKeyTable) { network_crypto("XcKeyTable (DES/3DES)"); }
UC2_KERNEL(XcBlockCryptCBC) { network_crypto("XcBlockCryptCBC (DES/3DES)"); }
UC2_KERNEL(XcModExp) { network_crypto("XcModExp (RSA)"); }
UC2_KERNEL(XcVerifyPKCS1Signature) { network_crypto("XcVerifyPKCS1Signature (RSA)"); }
