#include "net/relay.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace uc2rt::net {

namespace {

constexpr uint8_t MAGIC[4] = {'U', 'C', '2', 'R'};
constexpr uint8_t DEFAULT_MAC[6] = {0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};
constexpr size_t MAX_QUEUED = 512;  // frames waiting for the game; older ones are dropped past this

void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}
uint32_t get32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

struct State {
    std::mutex mu;
    Settings s;
    int fd = -1;
    std::thread thread;
    std::atomic<bool> running{false};
    std::deque<std::vector<uint8_t>> rx;
    uint64_t sent = 0, received = 0, dropped = 0;
};
State &st() {
    static auto *s = new State;
    return *s;
}

void send_raw(const std::vector<uint8_t> &pkt) {
    State &s = st();
    if (s.fd >= 0) ::send(s.fd, pkt.data(), pkt.size(), MSG_NOSIGNAL);
}

void run() {
    State &s = st();
    using clock = std::chrono::steady_clock;
    auto next_keepalive = clock::now();
    std::vector<uint8_t> buf(DOWN_HEADER + MAX_FRAME + 64);
    bool answered = false;
    while (s.running.load()) {
        if (clock::now() >= next_keepalive) {
            send_raw(encode_up(s.s.token, 0, nullptr, 0, true));
            next_keepalive = clock::now() + std::chrono::seconds(10);
        }
        pollfd p{s.fd, POLLIN, 0};
        if (::poll(&p, 1, 250) <= 0) continue;
        const ssize_t n = ::recv(s.fd, buf.data(), buf.size(), 0);
        if (n <= 0) continue;
        uint32_t src, dst;
        const uint8_t *frame;
        size_t flen;
        if (!decode_down(buf.data(), size_t(n), &src, &dst, &frame, &flen)) continue;
        if (flen == 0) {
            if (!answered) log("net: the relay answered (this player is %u.%u.%u.%u)", s.s.vaddr >> 24,
                               (s.s.vaddr >> 16) & 0xFF, (s.s.vaddr >> 8) & 0xFF, s.s.vaddr & 0xFF);
            answered = true;
            continue;
        }
        std::lock_guard<std::mutex> lk(s.mu);
        if (s.rx.size() >= MAX_QUEUED) {
            s.rx.pop_front();
            s.dropped++;
        }
        s.rx.emplace_back(frame, frame + flen);
        s.received++;
    }
}

}  // namespace

Settings parse_settings(const std::string &server, const std::string &token, const std::string &vaddr,
                        std::string *error) {
    Settings s;
    auto bad = [&](const char *why) {
        if (error) *error = why;
        return Settings{};
    };
    if (server.empty() && token.empty() && vaddr.empty()) return s;
    const size_t colon = server.rfind(':');
    if (colon == std::string::npos || colon == 0) return bad("UC2_NET_SERVER is not host:port");
    const long port = std::strtol(server.c_str() + colon + 1, nullptr, 10);
    if (port <= 0 || port > 65535) return bad("UC2_NET_SERVER has no valid port");
    s.host = server.substr(0, colon);
    if (s.host.size() > 2 && s.host.front() == '[' && s.host.back() == ']') s.host = s.host.substr(1, s.host.size() - 2);
    s.port = uint16_t(port);
    if (token.size() != 16) return bad("UC2_NET_TOKEN is not 16 hex digits");
    for (size_t i = 0; i < 8; i++) {
        const int hi = hexval(token[2 * i]), lo = hexval(token[2 * i + 1]);
        if (hi < 0 || lo < 0) return bad("UC2_NET_TOKEN is not 16 hex digits");
        s.token[i] = uint8_t(hi << 4 | lo);
    }
    in_addr a{};
    if (inet_pton(AF_INET, vaddr.c_str(), &a) != 1) return bad("UC2_NET_VADDR is not an IPv4 address");
    s.vaddr = ntohl(a.s_addr);
    if (s.vaddr == 0 || s.vaddr == BROADCAST) return bad("UC2_NET_VADDR is not a player address");
    s.enabled = true;
    return s;
}

Settings settings_from_env() {
    auto env = [](const char *n) {
        const char *v = std::getenv(n);
        return std::string(v ? v : "");
    };
    std::string error;
    Settings s = parse_settings(env("UC2_NET_SERVER"), env("UC2_NET_TOKEN"), env("UC2_NET_VADDR"), &error);
    if (!error.empty()) log("net: online play is off: %s", error.c_str());
    return s;
}

std::array<uint8_t, 6> mac_for_vaddr(uint32_t vaddr) {
    return {0x00, 0x50, 0xF2, uint8_t(vaddr >> 16), uint8_t(vaddr >> 8), uint8_t(vaddr)};
}

uint32_t vaddr_for_mac(const uint8_t *mac, uint32_t own_vaddr) {
    if (mac[0] & 1) return BROADCAST;  // broadcast and multicast
    if (mac[0] == 0x00 && mac[1] == 0x50 && mac[2] == 0xF2)
        return (own_vaddr & 0xFF000000u) | uint32_t(mac[3]) << 16 | uint32_t(mac[4]) << 8 | mac[5];
    return 0;
}

std::vector<uint8_t> encode_up(const std::array<uint8_t, 8> &token, uint32_t dst, const uint8_t *frame, size_t len,
                               bool keepalive) {
    std::vector<uint8_t> p(UP_HEADER + len);
    std::memcpy(p.data(), MAGIC, 4);
    p[4] = 1;                      // version
    p[5] = keepalive ? 1 : 0;      // flags
    std::memcpy(p.data() + 8, token.data(), 8);
    put32(p.data() + 16, dst);
    // Ports 20..23 stay 0: whole Ethernet frames, not UDP payloads.
    if (len) std::memcpy(p.data() + UP_HEADER, frame, len);
    return p;
}

bool decode_down(const uint8_t *pkt, size_t len, uint32_t *src, uint32_t *dst, const uint8_t **frame,
                 size_t *frame_len) {
    if (len < DOWN_HEADER || std::memcmp(pkt, MAGIC, 4) != 0 || pkt[4] != 1) return false;
    *src = get32(pkt + 8);
    *dst = get32(pkt + 12);
    *frame = pkt + DOWN_HEADER;
    *frame_len = len - DOWN_HEADER;
    return *frame_len <= MAX_FRAME;
}

bool start(const Settings &cfg) {
    State &s = st();
    if (!cfg.enabled || s.running.load()) return false;
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_DGRAM;
    const std::string port = std::to_string(cfg.port);
    if (getaddrinfo(cfg.host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
        log("net: online play is off: cannot resolve %s", cfg.host.c_str());
        return false;
    }
    int fd = -1;
    for (addrinfo *ai = res; ai && fd < 0; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd >= 0 && ::connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
            ::close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(res);
    if (fd < 0) {
        log("net: online play is off: cannot reach %s:%u", cfg.host.c_str(), unsigned(cfg.port));
        return false;
    }
    s.s = cfg;
    s.fd = fd;
    s.running = true;
    s.thread = std::thread(run);
    log("net: online play through %s:%u as %u.%u.%u.%u", cfg.host.c_str(), unsigned(cfg.port), cfg.vaddr >> 24,
        (cfg.vaddr >> 16) & 0xFF, (cfg.vaddr >> 8) & 0xFF, cfg.vaddr & 0xFF);
    return true;
}

void stop() {
    State &s = st();
    if (!s.running.exchange(false)) return;
    if (s.thread.joinable()) s.thread.join();
    ::close(s.fd);
    s.fd = -1;
    log("net: relay closed (%llu frames sent, %llu received, %llu dropped)", (unsigned long long)s.sent,
        (unsigned long long)s.received, (unsigned long long)s.dropped);
}

bool enabled() { return st().running.load(); }

std::array<uint8_t, 6> mac() {
    State &s = st();
    if (s.running.load()) return mac_for_vaddr(s.s.vaddr);
    std::array<uint8_t, 6> m;
    std::memcpy(m.data(), DEFAULT_MAC, 6);
    return m;
}

void send_frame(const uint8_t *frame, size_t len) {
    State &s = st();
    if (!s.running.load() || len < 14 || len > MAX_FRAME) return;
    const uint32_t dst = vaddr_for_mac(frame, s.s.vaddr);
    if (!dst || dst == s.s.vaddr) return;
    send_raw(encode_up(s.s.token, dst, frame, len));
    std::lock_guard<std::mutex> lk(s.mu);
    s.sent++;
}

bool pop_frame(std::vector<uint8_t> *frame) {
    State &s = st();
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.rx.empty()) return false;
    *frame = std::move(s.rx.front());
    s.rx.pop_front();
    return true;
}

}  // namespace uc2rt::net
