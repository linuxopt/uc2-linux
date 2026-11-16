#include "kernel/bignum.h"

#include <vector>

namespace uc2rt::bignum {

namespace {

using Num = std::vector<uint32_t>;

bool is_zero(const Num &a) {
    for (uint32_t v : a)
        if (v) return false;
    return true;
}

// a >= b, same length.
bool geq(const Num &a, const Num &b) {
    for (size_t i = a.size(); i-- > 0;)
        if (a[i] != b[i]) return a[i] > b[i];
    return true;
}

// a -= b (a >= b), same length.
void sub(Num &a, const Num &b) {
    uint64_t borrow = 0;
    for (size_t i = 0; i < a.size(); i++) {
        const uint64_t d = uint64_t(a[i]) - b[i] - borrow;
        a[i] = uint32_t(d);
        borrow = (d >> 32) & 1;
    }
}

// a = 2a + bit mod m, with a < m on entry (a has one spare limb).
void double_mod(Num &a, const Num &m, uint32_t bit) {
    uint32_t carry = bit;
    for (uint32_t &v : a) {
        const uint32_t top = v >> 31;
        v = v << 1 | carry;
        carry = top;
    }
    if (geq(a, m)) sub(a, m);
}

// a = a + b mod m, with a, b < m (one spare limb).
void add_mod(Num &a, const Num &b, const Num &m) {
    uint64_t carry = 0;
    for (size_t i = 0; i < a.size(); i++) {
        const uint64_t s = uint64_t(a[i]) + b[i] + carry;
        a[i] = uint32_t(s);
        carry = s >> 32;
    }
    if (geq(a, m)) sub(a, m);
}

// x mod m, bit by bit (x and m have one spare limb).
Num reduce(const Num &x, const Num &m) {
    Num r(m.size(), 0);
    for (size_t i = x.size() * 32; i-- > 0;) double_mod(r, m, (x[i / 32] >> (i % 32)) & 1);
    return r;
}

// a * b mod m by shift-and-add (a, b < m).
Num mulmod_simple(const Num &a, const Num &b, const Num &m) {
    Num r(m.size(), 0);
    for (size_t i = a.size() * 32; i-- > 0;) {
        double_mod(r, m, 0);
        if ((a[i / 32] >> (i % 32)) & 1) add_mod(r, b, m);
    }
    return r;
}

Num widen(const uint32_t *p, size_t n) {
    Num v(p, p + n);
    v.push_back(0);  // a spare limb for the carries of double_mod / add_mod
    return v;
}

// Montgomery multiplication (CIOS): a * b / R mod m, R = 2^(32n), m odd.
struct Montgomery {
    Num m;  // n limbs
    uint32_t minv;  // -m^-1 mod 2^32

    explicit Montgomery(const Num &mod) : m(mod) {
        uint32_t inv = 1;  // Newton: inv = m0^-1 mod 2^32
        for (int i = 0; i < 5; i++) inv *= 2 - m[0] * inv;
        minv = 0u - inv;
    }

    Num mul(const Num &a, const Num &b) const {
        const size_t n = m.size();
        Num t(n + 2, 0);
        for (size_t i = 0; i < n; i++) {
            uint64_t carry = 0;
            for (size_t j = 0; j < n; j++) {
                const uint64_t s = uint64_t(t[j]) + uint64_t(a[i]) * b[j] + carry;
                t[j] = uint32_t(s);
                carry = s >> 32;
            }
            uint64_t s = uint64_t(t[n]) + carry;
            t[n] = uint32_t(s);
            t[n + 1] = uint32_t(s >> 32);
            const uint32_t u = t[0] * minv;
            carry = (uint64_t(t[0]) + uint64_t(u) * m[0]) >> 32;
            for (size_t j = 1; j < n; j++) {
                s = uint64_t(t[j]) + uint64_t(u) * m[j] + carry;
                t[j - 1] = uint32_t(s);
                carry = s >> 32;
            }
            s = uint64_t(t[n]) + carry;
            t[n - 1] = uint32_t(s);
            t[n] = t[n + 1] + uint32_t(s >> 32);
            t[n + 1] = 0;
        }
        Num r(t.begin(), t.begin() + long(n));
        Num wide(t.begin(), t.begin() + long(n) + 1), mw(m);
        mw.push_back(0);
        if (geq(wide, mw)) {
            sub(wide, mw);
            r.assign(wide.begin(), wide.begin() + long(n));
        }
        return r;
    }
};

void store(uint32_t *out, const Num &v, size_t n) {
    for (size_t i = 0; i < n; i++) out[i] = i < v.size() ? v[i] : 0;
}

}  // namespace

void modexp_simple(uint32_t *out, const uint32_t *base, const uint32_t *exp, const uint32_t *mod, size_t n) {
    const Num m = widen(mod, n), e(exp, exp + n);
    if (is_zero(m)) return store(out, Num(), n);
    const Num b = reduce(widen(base, n), m);
    Num one(n + 1, 0);
    one[0] = 1;
    Num r = reduce(one, m);
    for (size_t i = n * 32; i-- > 0;) {
        r = mulmod_simple(r, r, m);
        if ((e[i / 32] >> (i % 32)) & 1) r = mulmod_simple(r, b, m);
    }
    store(out, r, n);
}

void modexp(uint32_t *out, const uint32_t *base, const uint32_t *exp, const uint32_t *mod, size_t n) {
    if (n == 0) return;
    if (!(mod[0] & 1)) return modexp_simple(out, base, exp, mod, n);  // Montgomery needs an odd modulus
    const Num mw = widen(mod, n), e(exp, exp + n);
    const Num m(mod, mod + n);
    const Montgomery mont(m);
    // R mod m and R^2 mod m by doubling 1.
    Num r1(n + 1, 0);
    r1[0] = 1;
    r1 = reduce(r1, mw);
    for (size_t i = 0; i < 32 * n; i++) double_mod(r1, mw, 0);  // R mod m
    Num r2 = r1;
    for (size_t i = 0; i < 32 * n; i++) double_mod(r2, mw, 0);  // R^2 mod m
    const Num bm = reduce(widen(base, n), mw);
    auto narrow = [n](const Num &v) { return Num(v.begin(), v.begin() + long(n)); };
    const Num bmont = mont.mul(narrow(bm), narrow(r2));
    Num x = narrow(r1);  // 1 in Montgomery form
    for (size_t i = n * 32; i-- > 0;) {
        x = mont.mul(x, x);
        if ((e[i / 32] >> (i % 32)) & 1) x = mont.mul(x, bmont);
    }
    Num one(n, 0);
    one[0] = 1;
    store(out, mont.mul(x, one), n);
}

}  // namespace uc2rt::bignum
