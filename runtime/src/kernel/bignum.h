// Modular exponentiation on little-endian arrays of 32-bit limbs, for the
// kernel's XcModExp: the network library's Diffie-Hellman key exchange when a
// System Link session is set up.
#pragma once
#include <cstddef>
#include <cstdint>

namespace uc2rt::bignum {

// out = base ^ exp mod mod, every number n limbs (least significant first).
// A zero modulus gives 0. `out` may alias any input.
void modexp(uint32_t *out, const uint32_t *base, const uint32_t *exp, const uint32_t *mod, size_t n);

// The same without Montgomery multiplication (any modulus); tests compare
// the two.
void modexp_simple(uint32_t *out, const uint32_t *base, const uint32_t *exp, const uint32_t *mod, size_t n);

}  // namespace uc2rt::bignum
