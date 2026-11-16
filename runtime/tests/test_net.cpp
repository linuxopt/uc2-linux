// Online play: the relay's wire format and addressing (net/relay.cpp) and the
// network card's rings (hw/nic.cpp) in guest memory.
#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <vector>

#include <uc2rt/guest.h>

#include "hw/nic.h"
#include "mem/guest_memory.h"
#include "net/relay.h"

using namespace uc2rt;

TEST_CASE("the launcher's session settings") {
    std::string err;
    const auto s = net::parse_settings("62.3.24.62:39200", "00112233445566ff", "10.0.0.7", &err);
    REQUIRE(s.enabled);
    CHECK(s.host == "62.3.24.62");
    CHECK(s.port == 39200);
    CHECK(s.token[0] == 0x00);
    CHECK(s.token[7] == 0xFF);
    CHECK(s.vaddr == 0x0A000007u);
    CHECK(net::parse_settings("[::1]:5", "00112233445566ff", "10.0.0.7").host == "::1");

    CHECK_FALSE(net::parse_settings("", "", "").enabled);  // offline, no error
    CHECK_FALSE(net::parse_settings("host", "00112233445566ff", "10.0.0.7", &err).enabled);
    CHECK(err.find("host:port") != std::string::npos);
    CHECK_FALSE(net::parse_settings("h:1", "0011", "10.0.0.7").enabled);
    CHECK_FALSE(net::parse_settings("h:1", "00112233445566zz", "10.0.0.7").enabled);
    CHECK_FALSE(net::parse_settings("h:1", "00112233445566ff", "nope").enabled);
    CHECK_FALSE(net::parse_settings("h:1", "00112233445566ff", "255.255.255.255").enabled);
}

TEST_CASE("a MAC names the lobby member a frame is for") {
    const auto mac = net::mac_for_vaddr(0x0A010203u);
    CHECK(mac == (std::array<uint8_t, 6>{0x00, 0x50, 0xF2, 0x01, 0x02, 0x03}));
    CHECK(net::vaddr_for_mac(mac.data(), 0x0A000001u) == 0x0A010203u);
    const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const uint8_t mcast[6] = {0x01, 0x00, 0x5E, 0x00, 0x00, 0x01};
    const uint8_t other[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    CHECK(net::vaddr_for_mac(bcast, 0x0A000001u) == net::BROADCAST);
    CHECK(net::vaddr_for_mac(mcast, 0x0A000001u) == net::BROADCAST);
    CHECK(net::vaddr_for_mac(other, 0x0A000001u) == 0);
}

TEST_CASE("relay packets match server/PROTOCOL.md") {
    const std::array<uint8_t, 8> token{1, 2, 3, 4, 5, 6, 7, 8};
    const uint8_t frame[3] = {0xAA, 0xBB, 0xCC};
    const auto up = net::encode_up(token, 0x0A000002u, frame, 3);
    REQUIRE(up.size() == 24 + 3);
    CHECK(std::memcmp(up.data(), "UC2R", 4) == 0);
    CHECK(up[4] == 1);
    CHECK(up[5] == 0);
    CHECK(std::memcmp(up.data() + 8, token.data(), 8) == 0);
    CHECK(up[16] == 0x0A);
    CHECK(up[19] == 0x02);
    CHECK(up[20] == 0);  // ports 0: whole frames
    CHECK(up[24] == 0xAA);
    CHECK(net::encode_up(token, 0, nullptr, 0, true)[5] == 1);  // keep-alive

    // The server's DOWN layout: magic, version, flags, reserved, source,
    // destination, source port, destination port (20 bytes), then the frame.
    std::vector<uint8_t> down = {'U', 'C', '2', 'R', 1, 0, 0, 0, 10, 0, 0, 3, 0xFF, 0xFF, 0xFF, 0xFF,
                                 0, 0, 0, 0, 0x11, 0x22};
    uint32_t src, dst;
    const uint8_t *f;
    size_t flen;
    REQUIRE(net::decode_down(down.data(), down.size(), &src, &dst, &f, &flen));
    CHECK(src == 0x0A000003u);
    CHECK(dst == net::BROADCAST);
    CHECK(flen == 2);
    CHECK(f[1] == 0x22);
    down[0] = 'X';
    CHECK_FALSE(net::decode_down(down.data(), down.size(), &src, &dst, &f, &flen));
    CHECK_FALSE(net::decode_down(down.data(), 10, &src, &dst, &f, &flen));
}

namespace {

constexpr uint32_t NIC = hw::nic::BASE;
constexpr uint32_t TX_RING = 0x100000, RX_RING = 0x101000;  // physical
constexpr uint32_t TX_BUF = 0x102000, RX_BUF = 0x110000;
constexpr uint32_t TX_N = 4, RX_N = 4;

std::vector<std::vector<uint8_t>> g_sent;
void capture(const uint8_t *f, size_t n) { g_sent.emplace_back(f, f + n); }

uint32_t &pm32(uint32_t pa) { return M32(mem::KERNEL_WINDOW + pa); }
uint8_t *pmem(uint32_t pa) { return uc2_mem + mem::KERNEL_WINDOW + pa; }

// A guest store to a card register: memory first, then the hook (as lifted code).
void store(uint32_t off, uint32_t v) {
    M32(NIC + off) = v;
    hw::nic::on_write(NIC + off, v, 4);
}

void setup() {
    static bool once = [] { return mem::init(); }();
    REQUIRE(once);
    hw::nic::init();
    hw::nic::set_transmit(capture);
    g_sent.clear();
    store(0x144, 0x10);  // reset
    store(0x144, 0);
    store(0x100, TX_RING);
    store(0x104, RX_RING);
    store(0x108, (RX_N - 1) << 16 | (TX_N - 1));
    for (uint32_t i = 0; i < RX_N; i++) {
        pm32(RX_RING + i * 8) = RX_BUF + i * 0x800;
        pm32(RX_RING + i * 8 + 4) = 0x800007FD;  // owned by the card, 2,046 bytes
    }
    for (uint32_t i = 0; i < TX_N; i++) pm32(TX_RING + i * 8 + 4) = 0;
}

std::vector<uint8_t> test_frame(size_t n, uint8_t seed) {
    std::vector<uint8_t> f(n);
    for (size_t i = 0; i < n; i++) f[i] = uint8_t(seed + i);
    std::memset(f.data(), 0xFF, 6);  // broadcast
    return f;
}

}  // namespace

TEST_CASE("the card sends a frame split over two descriptors") {
    setup();
    const auto f = test_frame(100, 7);
    std::memcpy(pmem(TX_BUF), f.data(), 60);
    std::memcpy(pmem(TX_BUF + 0x1000), f.data() + 60, 40);
    pm32(TX_RING + 0) = TX_BUF;
    pm32(TX_RING + 8) = TX_BUF + 0x1000;
    pm32(TX_RING + 12) = 0x80010000u | (40 - 1);  // last piece
    pm32(TX_RING + 4) = 0x80000000u | (60 - 1);   // first piece, handed over last
    store(0x144, 1);                              // kick
    REQUIRE(g_sent.size() == 1);
    CHECK(g_sent[0] == f);
    CHECK((pm32(TX_RING + 4) & 0x80000000u) == 0);  // both returned to the driver
    CHECK((pm32(TX_RING + 12) & 0x80000000u) == 0);
    CHECK((M32(NIC) & hw::nic::IRQ_TX_OK) != 0);

    // The next frame starts at the third descriptor; a second kick with
    // nothing new sends nothing.
    store(0x144, 1);
    CHECK(g_sent.size() == 1);
    const auto g = test_frame(50, 9);
    std::memcpy(pmem(TX_BUF + 0x2000), g.data(), 50);
    pm32(TX_RING + 16) = TX_BUF + 0x2000;
    pm32(TX_RING + 20) = 0x80010000u | (50 - 1);
    store(0x144, 1);
    REQUIRE(g_sent.size() == 2);
    CHECK(g_sent[1] == g);
}

TEST_CASE("the card writes received frames into the driver's buffers") {
    setup();
    const auto f = test_frame(64, 3);
    REQUIRE(hw::nic::receive(f.data(), f.size()));
    CHECK(pm32(RX_RING + 4) == (0x00010000u | 64));  // valid, length, handed back
    CHECK(std::memcmp(pmem(RX_BUF), f.data(), 64) == 0);
    CHECK((M32(NIC) & hw::nic::IRQ_RX) != 0);

    // Write 1 to clear leaves other pending bits alone.
    const uint32_t pending = M32(NIC);
    store(0x000, hw::nic::IRQ_RX);
    CHECK(M32(NIC) == (pending & ~hw::nic::IRQ_RX));

    // The ring wraps; with every buffer used, frames are refused (no buffer).
    for (uint32_t i = 1; i < RX_N; i++) REQUIRE(hw::nic::receive(f.data(), f.size()));
    CHECK_FALSE(hw::nic::receive(f.data(), f.size()));
    CHECK((M32(NIC) & hw::nic::IRQ_RX_NOBUF) != 0);
    pm32(RX_RING + 4) = 0x800007FD;  // the driver returns the first buffer
    CHECK(hw::nic::receive(f.data(), f.size()));
    CHECK(pm32(RX_RING + 4) == (0x00010000u | 64));
}

TEST_CASE("the card refuses frames it cannot carry") {
    setup();
    const auto tiny = test_frame(10, 0);
    CHECK_FALSE(hw::nic::receive(tiny.data(), tiny.size()));
    const auto huge = test_frame(1515, 0);
    CHECK_FALSE(hw::nic::receive(huge.data(), huge.size()));
    store(0x108, 0);  // no rings set up
    store(0x104, 0);
    const auto ok = test_frame(64, 0);
    CHECK_FALSE(hw::nic::receive(ok.data(), ok.size()));
}

TEST_CASE("the idle handshake of the driver's reset") {
    setup();
    store(0x144, 4);
    CHECK((M32(NIC + 0x144) & 0x8) != 0);
    store(0x144, 0);
    CHECK(M32(NIC + 0x144) == 0);
}

// ---- DES / triple DES (kernel/des.h), which System Link encrypts with ----

#include "kernel/des.h"

namespace {
std::array<uint8_t, 8> hex8(const char *h) {
    std::array<uint8_t, 8> b{};
    for (int i = 0; i < 8; i++) b[i] = uint8_t(std::stoul(std::string(h + 2 * i, 2), nullptr, 16));
    return b;
}
}  // namespace

TEST_CASE("DES matches the standard's test vectors") {
    struct V { const char *key, *plain, *cipher; };
    const V vs[] = {
        {"133457799BBCDFF1", "0123456789ABCDEF", "85E813540F0AB405"},  // the classic worked example
        {"0123456789ABCDEF", "4E6F772069732074", "3FA40E8A984D4815"},  // "Now is t"
    };
    for (const V &v : vs) {
        des::Schedule s;
        des::key_schedule(hex8(v.key).data(), &s);
        std::array<uint8_t, 8> out{}, back{};
        des::crypt(s, hex8(v.plain).data(), out.data(), true);
        CHECK(out == hex8(v.cipher));
        des::crypt(s, out.data(), back.data(), false);
        CHECK(back == hex8(v.plain));
    }
}

TEST_CASE("triple DES with one key three times is DES, and decrypts what it encrypts") {
    des::Schedule one, three[3];
    des::key_schedule(hex8("133457799BBCDFF1").data(), &one);
    for (auto &s : three) s = one;
    std::array<uint8_t, 8> a{}, b{};
    des::crypt(one, hex8("0123456789ABCDEF").data(), a.data(), true);
    des::crypt3(three, hex8("0123456789ABCDEF").data(), b.data(), true);
    CHECK(a == b);

    des::key_schedule(hex8("0123456789ABCDEF").data(), &three[0]);
    des::key_schedule(hex8("23456789ABCDEF01").data(), &three[1]);
    des::key_schedule(hex8("456789ABCDEF0123").data(), &three[2]);
    std::array<uint8_t, 8> c{}, d{};
    des::crypt3(three, hex8("4E6F772069732074").data(), c.data(), true);
    CHECK(c != hex8("4E6F772069732074"));
    des::crypt3(three, c.data(), d.data(), false);
    CHECK(d == hex8("4E6F772069732074"));
}

// ---- XcModExp's big numbers (kernel/bignum.h): a System Link session's key exchange ----

#include <random>

#include "kernel/bignum.h"

TEST_CASE("modular exponentiation: small numbers and Fermat on 2^127 - 1") {
    uint32_t r[1];
    const uint32_t b = 4, e = 13, m = 497;
    bignum::modexp(r, &b, &e, &m, 1);
    CHECK(r[0] == 445);
    bignum::modexp_simple(r, &b, &e, &m, 1);
    CHECK(r[0] == 445);

    // p = 2^127 - 1 is prime, so 3^(p-1) = 1 mod p.
    const uint32_t p[4] = {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x7FFFFFFF};
    const uint32_t pm1[4] = {0xFFFFFFFE, 0xFFFFFFFF, 0xFFFFFFFF, 0x7FFFFFFF};
    const uint32_t three[4] = {3, 0, 0, 0};
    uint32_t out[4];
    bignum::modexp(out, three, pm1, p, 4);
    CHECK((out[0] == 1 && out[1] == 0 && out[2] == 0 && out[3] == 0));

    const uint32_t zero[4] = {};
    out[0] = 7;
    bignum::modexp(out, three, pm1, zero, 4);
    CHECK(out[0] == 0);
}

TEST_CASE("Montgomery and the simple method agree on 768-bit numbers") {
    std::mt19937 rng(1234);
    constexpr size_t N = 24;  // 768 bits, System Link's Diffie-Hellman size
    for (int round = 0; round < 4; round++) {
        uint32_t b[N], e[N], m[N], fast[N], slow[N];
        for (size_t i = 0; i < N; i++) {
            b[i] = rng();
            e[i] = i < 5 ? rng() : 0;  // a 160-bit exponent keeps the simple method quick
            m[i] = rng();
        }
        m[0] |= 1;              // odd, as a prime modulus is
        m[N - 1] |= 0x80000000;  // full width
        bignum::modexp(fast, b, e, m, N);
        bignum::modexp_simple(slow, b, e, m, N);
        CHECK(std::memcmp(fast, slow, sizeof fast) == 0);
    }
}

TEST_CASE("the transmit ring wraps after its last slot") {
    setup();
    // TX_N frames, one descriptor each, then one more back at slot 0.
    for (uint32_t i = 0; i <= TX_N; i++) {
        const uint32_t slot = i % TX_N;
        const auto f = test_frame(60, uint8_t(i));
        std::memcpy(pmem(TX_BUF + slot * 0x100), f.data(), 60);
        pm32(TX_RING + slot * 8) = TX_BUF + slot * 0x100;
        pm32(TX_RING + slot * 8 + 4) = 0x80010000u | (60 - 1);
        store(0x144, 1);
        REQUIRE(g_sent.size() == i + 1);
        CHECK(g_sent.back() == f);
    }
}
