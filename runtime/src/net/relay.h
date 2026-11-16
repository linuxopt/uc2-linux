// Online play: the network card's Ethernet frames travel through the lobby
// server's UDP relay (server/PROTOCOL.md). The launcher joins a lobby and
// hands the runtime its session:
//   UC2_NET_SERVER  host:port of the lobby server (UDP relay on the same port)
//   UC2_NET_TOKEN   the 16-hex-digit token from `welcome`
//   UC2_NET_VADDR   the player's virtual address from `welcome` (10.x.y.z)
// Without them the network is off: the card reports no cable, as before.
//
// Addressing: a player's MAC is 00:50:F2 (the Xbox's vendor prefix) followed
// by the low three bytes of their virtual address, so a frame's destination
// MAC names the player it is for; broadcast and multicast frames go to the
// whole lobby.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "log.h"

namespace uc2rt::net {

constexpr uint32_t BROADCAST = 0xFFFFFFFFu;
constexpr size_t MAX_FRAME = 1514;  // Ethernet header + 1,500 bytes
// Header sizes: up carries the 8-byte token, down the 4-byte source address
// instead (server/uc2_lobby_server.py UP / DOWN).
constexpr size_t UP_HEADER = 24, DOWN_HEADER = 20;

struct Settings {
    bool enabled = false;
    std::string host;
    uint16_t port = 0;
    std::array<uint8_t, 8> token{};
    uint32_t vaddr = 0;
};

// Parses the UC2_NET_* values (empty strings: network off). `error` says why
// a non-empty set was rejected.
Settings parse_settings(const std::string &server, const std::string &token, const std::string &vaddr,
                        std::string *error = nullptr);
UC2RT_API Settings settings_from_env();

std::array<uint8_t, 6> mac_for_vaddr(uint32_t vaddr);
// The virtual address a frame to `mac` goes to: BROADCAST for broadcast and
// multicast, a lobby member for 00:50:F2:xx:xx:xx, 0 (drop) otherwise.
uint32_t vaddr_for_mac(const uint8_t *mac, uint32_t own_vaddr);

// Client -> server datagram: header (token, destination, ports 0) + frame.
std::vector<uint8_t> encode_up(const std::array<uint8_t, 8> &token, uint32_t dst, const uint8_t *frame,
                               size_t len, bool keepalive = false);
// Server -> client datagram: false when it is not a relay packet. A
// keep-alive answer has an empty frame.
bool decode_down(const uint8_t *pkt, size_t len, uint32_t *src, uint32_t *dst, const uint8_t **frame,
                 size_t *frame_len);

// The process's relay connection: started once at boot when enabled.
UC2RT_API bool start(const Settings &s);
UC2RT_API void stop();
UC2RT_API bool enabled();
// This player's MAC (the default console MAC when the network is off).
UC2RT_API std::array<uint8_t, 6> mac();
// Sends a frame the game transmitted (any thread).
UC2RT_API void send_frame(const uint8_t *frame, size_t len);
// Takes the next received frame; false when none is waiting (any thread).
UC2RT_API bool pop_frame(std::vector<uint8_t> *frame);

}  // namespace uc2rt::net
