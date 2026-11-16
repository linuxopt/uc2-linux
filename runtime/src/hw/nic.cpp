#include "hw/nic.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <uc2rt/guest.h>

#include "kernel/objects.h"
#include "mem/guest_memory.h"
#include "net/relay.h"

namespace uc2rt::hw::nic {

namespace {

constexpr uint32_t IRQ_STATUS = BASE + 0x000, IRQ_MASK = BASE + 0x004;
constexpr uint32_t TX_RING = BASE + 0x100, RX_RING = BASE + 0x104, RING_SIZES = BASE + 0x108;
constexpr uint32_t TXRX_CONTROL = BASE + 0x144;
constexpr uint32_t MII_STATUS = BASE + 0x180;
constexpr uint32_t CTL_KICK = 0x01, CTL_RX_RESTART = 0x02, CTL_IDLE_REQ = 0x04, CTL_IDLE = 0x08, CTL_RESET = 0x10;

constexpr uint32_t DESC_OWNED = 0x80000000u, DESC_LAST = 0x00010000u, DESC_VALID = 0x00010000u;

uint32_t g_tx_pos = 0, g_rx_pos = 0;
// The interrupt status. Stores reach memory before the MMIO hook runs, so a
// write-1-to-clear needs this copy to know which bits were pending.
uint32_t g_status = 0;
TransmitFn g_transmit = net::send_frame;
uint64_t g_tx_frames = 0, g_rx_frames = 0, g_rx_nobuf = 0;

// UC2_NET_LOG=1: one line per frame (the first 2,000 each way): MACs,
// EtherType and, for IPv4, the addresses, protocol and UDP/TCP ports.
const bool g_frame_log = [] {
    const char *v = std::getenv("UC2_NET_LOG");
    return v && *v && *v != '0';
}();

void describe(const char *what, uint64_t n, const uint8_t *f, size_t len) {
    if (!g_frame_log || n > 2000) return;
    char ip[96] = "";
    const unsigned type = unsigned(f[12]) << 8 | f[13];
    if (type == 0x0800 && len >= 34) {
        const uint8_t *h = f + 14;
        const unsigned ihl = (h[0] & 0xF) * 4u, proto = h[9];
        unsigned sport = 0, dport = 0;
        if ((proto == 6 || proto == 17) && len >= 14 + ihl + 4) {
            sport = unsigned(h[ihl]) << 8 | h[ihl + 1];
            dport = unsigned(h[ihl + 2]) << 8 | h[ihl + 3];
        }
        std::snprintf(ip, sizeof ip, " ip %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u proto %u", h[12], h[13], h[14], h[15],
                      sport, h[16], h[17], h[18], h[19], dport, proto);
    }
    log("nic: %s #%llu %zu bytes %02x:%02x:%02x:%02x:%02x:%02x -> %02x:%02x:%02x:%02x:%02x:%02x type %04x%s", what,
        (unsigned long long)n, len, f[6], f[7], f[8], f[9], f[10], f[11], f[0], f[1], f[2], f[3], f[4], f[5], type, ip);
}

// The first frame each way, then a running count now and then.
void note(const char *what, uint64_t n, const uint8_t *f, size_t len) {
    describe(what, n, f, len);
    if (n == 1 || n % 5000 == 0)
        log("nic: %s frame %llu (%zu bytes; %llu sent, %llu received, %llu refused for want of a buffer)", what,
            (unsigned long long)n, len, (unsigned long long)g_tx_frames, (unsigned long long)g_rx_frames,
            (unsigned long long)g_rx_nobuf);
}

uint8_t *phys(uint32_t pa) { return uc2_mem + mem::KERNEL_WINDOW + pa; }
uint32_t phys32(uint32_t pa) { return M32(mem::KERNEL_WINDOW + pa); }
void set_phys32(uint32_t pa, uint32_t v) { M32(mem::KERNEL_WINDOW + pa) = v; }

// Both counts are stored minus one (the driver writes 0x000A for an
// 11-descriptor transmit ring and fills slot 10).
uint32_t tx_count() { return (M32(RING_SIZES) & 0xFFFF) + 1; }
uint32_t rx_count() { return (M32(RING_SIZES) >> 16) + 1; }
bool ring_ok(uint32_t ring, uint32_t count) {
    return ring && count && uint64_t(ring) + uint64_t(count) * 8 <= mem::phys_bytes();
}

// Raises the interrupt when an enabled cause is pending.
void update_irq() {
    if (g_status & M32(IRQ_MASK)) kernel::raise_interrupt(VECTOR);
}

void set_status(uint32_t bits) {
    g_status |= bits;
    M32(IRQ_STATUS) = g_status;
    update_irq();
}

void reset() {
    g_tx_pos = g_rx_pos = 0;
    g_status = 0;
    M32(IRQ_STATUS) = 0;
}

// Sends every frame the driver has handed to the card.
void transmit() {
    const uint32_t ring = M32(TX_RING), count = tx_count();
    if (!ring_ok(ring, count)) return;
    std::vector<uint8_t> frame;
    bool sent = false;
    // At most one pass over the ring: a frame's pieces are owned together.
    for (uint32_t n = 0; n < count; n++) {
        const uint32_t d = ring + (g_tx_pos % count) * 8;
        const uint32_t flags = phys32(d + 4);
        if (!(flags & DESC_OWNED)) break;
        const uint32_t buf = phys32(d), len = (flags & 0xFFFF) + 1;
        if (uint64_t(buf) + len <= mem::phys_bytes() && frame.size() + len <= net::MAX_FRAME + 4)
            frame.insert(frame.end(), phys(buf), phys(buf) + len);
        set_phys32(d + 4, flags & ~DESC_OWNED);  // sent, no error
        g_tx_pos = (g_tx_pos + 1) % count;
        if (flags & DESC_LAST) {
            if (frame.size() >= 14 && frame.size() <= net::MAX_FRAME) g_transmit(frame.data(), frame.size());
            note("sent", ++g_tx_frames, frame.data(), frame.size());
            frame.clear();
            sent = true;
        }
    }
    if (sent) set_status(IRQ_TX_OK);
    // A kick that found nothing to send at the card's position: show the ring.
    static int stalls = 0;
    if (!sent && g_frame_log && stalls++ < 20) {
        char owned[160] = "";
        size_t o = 0;
        for (uint32_t i = 0; i < count + 2 && o + 8 < sizeof owned; i++)
            if (phys32(ring + i * 8 + 4) & DESC_OWNED) o += size_t(std::snprintf(owned + o, sizeof owned - o, " %u", i));
        log("nic: kick with nothing at %u: ring 0x%x, sizes 0x%08x (transmit count %u); owned slots:%s", g_tx_pos, ring,
            M32(RING_SIZES), count, owned);
    }
}

}  // namespace

void set_transmit(TransmitFn fn) { g_transmit = fn ? fn : net::send_frame; }

void init() {
    std::memset(uc2_mem + BASE, 0, 0x400);
    reset();
}

bool receive(const uint8_t *frame, size_t len) {
    const uint32_t ring = M32(RX_RING), count = rx_count();
    if (!ring_ok(ring, count) || len < 14 || len > net::MAX_FRAME) return false;
    const uint32_t d = ring + (g_rx_pos % count) * 8;
    const uint32_t flags = phys32(d + 4);
    const uint32_t buf = phys32(d), room = (flags & 0xFFFF) + 1;
    if (!(flags & DESC_OWNED) || room < len || uint64_t(buf) + len > mem::phys_bytes()) {
        g_rx_nobuf++;
        set_status(IRQ_RX_NOBUF);
        return false;
    }
    std::memcpy(phys(buf), frame, len);
    set_phys32(d + 4, DESC_VALID | uint32_t(len));
    g_rx_pos = (g_rx_pos + 1) % count;
    note("received", ++g_rx_frames, frame, len);
    set_status(IRQ_RX);
    return true;
}

void tick() {
    if (!net::enabled()) return;
    std::vector<uint8_t> frame;
    for (int i = 0; i < 64 && net::pop_frame(&frame); i++) receive(frame.data(), frame.size());
}

void on_write(uint32_t addr, uint32_t value, int size) {
    if (size != 4) return;
    switch (addr) {
        case IRQ_STATUS:  // write 1 to clear
            g_status &= ~value;
            M32(IRQ_STATUS) = g_status;
            break;
        case MII_STATUS:
            M32(MII_STATUS) = 0;
            break;
        case IRQ_MASK:
            update_irq();
            break;
        case TX_RING:
            g_tx_pos = 0;
            break;
        case RX_RING:
            g_rx_pos = 0;
            break;
        case TXRX_CONTROL:
            if (value & CTL_RESET) reset();
            if (value & CTL_IDLE_REQ) M32(TXRX_CONTROL) = value | CTL_IDLE;
            if (value & CTL_KICK) {
                M32(TXRX_CONTROL) = value & ~CTL_KICK;
                transmit();
            }
            if (value & CTL_RX_RESTART) tick();
            break;
        default:
            break;
    }
}

}  // namespace uc2rt::hw::nic
