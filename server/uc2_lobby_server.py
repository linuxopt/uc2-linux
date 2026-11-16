#!/usr/bin/env python3
"""UC2 Native lobby and relay server.

Players running the UC2 native port use this server to find each other and
to play system-link matches over the internet. Plain Python 3.10+, standard
library only. See PROTOCOL.md for the wire format and README.md to deploy.

    python3 uc2_lobby_server.py --port 39200

The server never sees or stores game data; it forwards the game's
system-link packets between the players of one lobby.
"""
from __future__ import annotations

import argparse
import asyncio
import hmac
import ipaddress
import json
import logging
import os
import secrets
import signal
import struct
import time
from dataclasses import dataclass, field

PROTO_VERSION = 1
SERVER_VERSION = "1.1.0"

# Limits. Every one is enforced; a client that breaks one is disconnected or
# its message is refused.
MAX_LINE = 4096                # bytes per control message
MAX_NAME = 32                  # player name
MAX_LOBBY_NAME = 40
MAX_PASSWORD = 64
MAX_BUILD = 96
MAX_PLAYERS_PER_LOBBY = 16
HELLO_TIMEOUT = 10.0           # seconds to say hello after connecting
IDLE_TIMEOUT = 60.0            # seconds without any control message
CONTROL_RATE = 20.0            # control messages per second (burst 40)
UDP_PACKET_RATE = 2000.0       # relayed packets per second per player
UDP_BYTE_RATE = 2_000_000.0    # relayed bytes per second per player
UDP_IDLE = 30.0                # seconds before an unrefreshed UDP endpoint is dropped
MAX_PAYLOAD = 1514             # payload bytes per datagram: a whole Ethernet frame

# Relay datagrams (see PROTOCOL.md).
MAGIC = b"UC2R"
UP = struct.Struct(">4sBBH8sIHH")    # magic, version, flags, reserved, token, dst, src_port, dst_port
DOWN = struct.Struct(">4sBBHIIHH")   # magic, version, flags, reserved, src, dst, src_port, dst_port
FLAG_KEEPALIVE = 0x01
BROADCAST = 0xFFFFFFFF

log = logging.getLogger("uc2-lobby")


class TokenBucket:
    def __init__(self, rate: float, burst: float):
        self.rate, self.burst = rate, burst
        self.tokens, self.stamp = burst, time.monotonic()

    def take(self, n: float = 1.0) -> bool:
        now = time.monotonic()
        self.tokens = min(self.burst, self.tokens + (now - self.stamp) * self.rate)
        self.stamp = now
        if self.tokens < n:
            return False
        self.tokens -= n
        return True


@dataclass(eq=False)
class Player:
    pid: int
    name: str
    build: str
    ip: str
    token: bytes
    writer: asyncio.StreamWriter
    vaddr: int
    lobby: "Lobby | None" = None
    udp_addr: tuple | None = None
    udp_seen: float = 0.0
    packets: TokenBucket = field(default_factory=lambda: TokenBucket(UDP_PACKET_RATE, UDP_PACKET_RATE))
    bytes_: TokenBucket = field(default_factory=lambda: TokenBucket(UDP_BYTE_RATE, UDP_BYTE_RATE))

    def public(self) -> dict:
        return {"id": self.pid, "name": self.name, "vaddr": vaddr_str(self.vaddr)}


@dataclass(eq=False)
class Lobby:
    lid: int
    name: str
    host: Player
    build: str
    max_players: int
    password: str
    players: list[Player] = field(default_factory=list)
    created: float = field(default_factory=time.time)

    def public(self, viewer: Player | None = None) -> dict:
        return {
            "id": self.lid,
            "name": self.name,
            "host": self.host.name,
            "players": len(self.players),
            "max_players": self.max_players,
            "locked": bool(self.password),
            "build_ok": viewer is None or viewer.build == self.build,
        }

    def detail(self) -> dict:
        d = self.public()
        d["members"] = [dict(p.public(), host=p is self.host) for p in self.players]
        return d


def vaddr_str(v: int) -> str:
    return str(ipaddress.IPv4Address(v))


class ProtocolError(Exception):
    def __init__(self, code: str, message: str):
        super().__init__(message)
        self.code, self.message = code, message


def clean_text(value, limit: int, what: str, allow_empty: bool = False) -> str:
    if not isinstance(value, str):
        raise ProtocolError("bad_request", f"{what} must be a string")
    value = value.strip()
    if (not value and not allow_empty) or len(value) > limit:
        raise ProtocolError("bad_request", f"{what} must be 1-{limit} characters")
    if any(ord(c) < 32 or ord(c) == 127 for c in value):
        raise ProtocolError("bad_request", f"{what} contains control characters")
    return value


class Server:
    def __init__(self, max_lobbies: int, max_players: int, max_per_ip: int, motd: str):
        self.max_lobbies, self.max_players, self.max_per_ip, self.motd = max_lobbies, max_players, max_per_ip, motd
        self.players: dict[int, Player] = {}
        self.by_token: dict[bytes, Player] = {}
        self.lobbies: dict[int, Lobby] = {}
        self.per_ip: dict[str, int] = {}
        self.next_pid = 1
        self.next_lid = 1
        self.udp: asyncio.DatagramTransport | None = None
        self.udp_port = 0

    # ---- control channel ----------------------------------------------------

    async def handle_client(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        peer = writer.get_extra_info("peername") or ("?", 0)
        ip = peer[0]
        if self.per_ip.get(ip, 0) >= self.max_per_ip:
            await self.send_raw(writer, {"op": "error", "code": "too_many_connections",
                                         "message": "too many connections from your address"})
            writer.close()
            return
        self.per_ip[ip] = self.per_ip.get(ip, 0) + 1
        player: Player | None = None
        rate = TokenBucket(CONTROL_RATE, CONTROL_RATE * 2)
        try:
            msg = await self.read_message(reader, HELLO_TIMEOUT)
            if msg is None:
                return
            player = await self.on_hello(msg, ip, writer)
            if player is None:
                return
            while True:
                msg = await self.read_message(reader, IDLE_TIMEOUT)
                if msg is None:
                    return
                if not rate.take():
                    await self.send(player, {"op": "error", "code": "rate_limited", "message": "slow down"})
                    return
                try:
                    await self.dispatch(player, msg)
                except ProtocolError as e:
                    await self.send(player, {"op": "error", "code": e.code, "message": e.message})
        except (ConnectionError, asyncio.IncompleteReadError):
            pass
        except Exception:  # never let one client take the server down
            log.exception("client %s failed", ip)
        finally:
            if player is not None:
                await self.remove_player(player)
            self.per_ip[ip] -= 1
            if self.per_ip[ip] <= 0:
                del self.per_ip[ip]
            writer.close()

    async def read_message(self, reader: asyncio.StreamReader, timeout: float) -> dict | None:
        try:
            line = await asyncio.wait_for(reader.readuntil(b"\n"), timeout)
        except asyncio.TimeoutError:
            return None
        except asyncio.LimitOverrunError:
            return None
        except asyncio.IncompleteReadError:
            return None
        if len(line) > MAX_LINE:
            return None
        try:
            msg = json.loads(line)
        except (UnicodeDecodeError, json.JSONDecodeError):
            return None
        return msg if isinstance(msg, dict) else None

    async def send_raw(self, writer: asyncio.StreamWriter, msg: dict) -> None:
        try:
            writer.write(json.dumps(msg, separators=(",", ":")).encode() + b"\n")
            await asyncio.wait_for(writer.drain(), 5)
        except (ConnectionError, asyncio.TimeoutError):
            pass

    async def send(self, player: Player, msg: dict) -> None:
        await self.send_raw(player.writer, msg)

    async def on_hello(self, msg: dict, ip: str, writer: asyncio.StreamWriter) -> Player | None:
        async def refuse(code: str, message: str):
            await self.send_raw(writer, {"op": "error", "code": code, "message": message})
            return None
        if msg.get("op") != "hello":
            return await refuse("bad_request", "say hello first")
        if msg.get("proto") != PROTO_VERSION:
            return await refuse("protocol_mismatch",
                                f"this server speaks protocol {PROTO_VERSION}; update your launcher")
        try:
            name = clean_text(msg.get("name"), MAX_NAME, "name")
            build = clean_text(msg.get("build"), MAX_BUILD, "build")
        except ProtocolError as e:
            return await refuse(e.code, e.message)
        if len(self.players) >= self.max_players:
            return await refuse("server_full", "the server is full")
        pid = self.next_pid
        self.next_pid += 1
        player = Player(pid=pid, name=name, build=build, ip=ip, token=secrets.token_bytes(8), writer=writer,
                        vaddr=0x0A000000 | (pid & 0x00FFFFFF))
        self.players[pid] = player
        self.by_token[player.token] = player
        log.info("player %d %r connected from %s (build %s)", pid, name, ip, build)
        await self.send(player, {"op": "welcome", "server": SERVER_VERSION, "player_id": pid,
                                 "token": player.token.hex(), "udp_port": self.udp_port,
                                 "vaddr": vaddr_str(player.vaddr), "motd": self.motd})
        return player

    async def dispatch(self, p: Player, msg: dict) -> None:
        op = msg.get("op")
        if op == "ping":
            await self.send(p, {"op": "pong"})
        elif op == "list":
            await self.send(p, {"op": "lobbies", "lobbies": [l.public(p) for l in self.lobbies.values()]})
        elif op == "create":
            await self.on_create(p, msg)
        elif op == "join":
            await self.on_join(p, msg)
        elif op == "leave":
            if p.lobby is None:
                raise ProtocolError("not_in_lobby", "you are not in a lobby")
            await self.leave_lobby(p)
            await self.send(p, {"op": "left"})
        else:
            raise ProtocolError("bad_request", "unknown op")

    async def on_create(self, p: Player, msg: dict) -> None:
        if p.lobby is not None:
            raise ProtocolError("already_in_lobby", "leave your lobby first")
        if len(self.lobbies) >= self.max_lobbies:
            raise ProtocolError("server_full", "too many lobbies on this server")
        name = clean_text(msg.get("name"), MAX_LOBBY_NAME, "lobby name")
        password = clean_text(msg.get("password", ""), MAX_PASSWORD, "password", allow_empty=True)
        maxp = msg.get("max_players", 8)
        if not isinstance(maxp, int) or isinstance(maxp, bool) or not 2 <= maxp <= MAX_PLAYERS_PER_LOBBY:
            raise ProtocolError("bad_request", f"max_players must be 2-{MAX_PLAYERS_PER_LOBBY}")
        lobby = Lobby(lid=self.next_lid, name=name, host=p, build=p.build, max_players=maxp, password=password)
        self.next_lid += 1
        lobby.players.append(p)
        self.lobbies[lobby.lid] = lobby
        p.lobby = lobby
        log.info("lobby %d %r created by player %d", lobby.lid, name, p.pid)
        await self.send(p, {"op": "joined", "lobby": lobby.detail()})

    async def on_join(self, p: Player, msg: dict) -> None:
        if p.lobby is not None:
            raise ProtocolError("already_in_lobby", "leave your lobby first")
        lid = msg.get("lobby_id")
        lobby = self.lobbies.get(lid) if isinstance(lid, int) else None
        if lobby is None:
            raise ProtocolError("no_such_lobby", "that lobby no longer exists")
        if lobby.build != p.build:
            raise ProtocolError("build_mismatch", "that lobby runs a different game build")
        password = msg.get("password", "")
        if not isinstance(password, str) or not hmac.compare_digest(password.encode(), lobby.password.encode()):
            raise ProtocolError("wrong_password", "wrong password")
        if len(lobby.players) >= lobby.max_players:
            raise ProtocolError("lobby_full", "that lobby is full")
        lobby.players.append(p)
        p.lobby = lobby
        log.info("player %d joined lobby %d", p.pid, lobby.lid)
        await self.send(p, {"op": "joined", "lobby": lobby.detail()})
        await self.broadcast_update(lobby, exclude=p)

    async def broadcast_update(self, lobby: Lobby, exclude: Player | None = None) -> None:
        detail = lobby.detail()
        for q in list(lobby.players):
            if q is not exclude:
                await self.send(q, {"op": "lobby_update", "lobby": detail})

    async def leave_lobby(self, p: Player) -> None:
        lobby = p.lobby
        if lobby is None:
            return
        p.lobby = None
        if p in lobby.players:
            lobby.players.remove(p)
        if lobby.host is p:
            # A system-link match lives on its host: the lobby ends with it.
            self.lobbies.pop(lobby.lid, None)
            log.info("lobby %d closed (host left)", lobby.lid)
            for q in list(lobby.players):
                q.lobby = None
                await self.send(q, {"op": "lobby_closed", "lobby_id": lobby.lid, "reason": "the host left"})
            lobby.players.clear()
        else:
            await self.broadcast_update(lobby)

    async def remove_player(self, p: Player) -> None:
        await self.leave_lobby(p)
        self.players.pop(p.pid, None)
        self.by_token.pop(p.token, None)
        log.info("player %d disconnected", p.pid)

    # ---- relay ----------------------------------------------------------------

    def on_datagram(self, data: bytes, addr: tuple) -> None:
        if len(data) < UP.size or len(data) > UP.size + MAX_PAYLOAD or data[:4] != MAGIC:
            return
        magic, ver, flags, _, token, dst, sport, dport = UP.unpack_from(data)
        if ver != 1:
            return
        p = self.by_token.get(token)
        if p is None or addr[0] != p.ip:
            return  # unknown token, or a token used from another address: never relay it
        now = time.monotonic()
        if p.udp_addr != addr:
            p.udp_addr = addr  # first packet, or the player's NAT changed its port
        p.udp_seen = now
        payload = data[UP.size:]
        if flags & FLAG_KEEPALIVE:
            self.udp.sendto(DOWN.pack(MAGIC, 1, FLAG_KEEPALIVE, 0, p.vaddr, p.vaddr, 0, 0), addr)
            return
        lobby = p.lobby
        if lobby is None or not payload:
            return
        if not p.packets.take() or not p.bytes_.take(len(payload)):
            return  # over this player's relay budget: drop
        header = DOWN.pack(MAGIC, 1, 0, 0, p.vaddr, dst, sport, dport)
        for q in lobby.players:
            if q is p or q.udp_addr is None or now - q.udp_seen > UDP_IDLE:
                continue
            if dst == BROADCAST or dst == q.vaddr:
                self.udp.sendto(header + payload, q.udp_addr)


class RelayProtocol(asyncio.DatagramProtocol):
    def __init__(self, server: Server):
        self.server = server

    def connection_made(self, transport):
        self.server.udp = transport

    def datagram_received(self, data, addr):
        try:
            self.server.on_datagram(data, addr)
        except Exception:
            log.exception("relay error")


async def serve(args) -> None:
    server = Server(args.max_lobbies, args.max_players, args.max_per_ip, args.motd)
    loop = asyncio.get_running_loop()
    # No --host: every IPv4 address for the relay, every address for the lobby.
    udp_host = args.host or "0.0.0.0"
    tcp_host = args.host or None
    udp_transport, _ = await loop.create_datagram_endpoint(lambda: RelayProtocol(server),
                                                           local_addr=(udp_host, args.port))
    server.udp_port = udp_transport.get_extra_info("sockname")[1]
    tcp = await asyncio.start_server(server.handle_client, tcp_host, server.udp_port, limit=MAX_LINE + 2)
    tcp_port = tcp.sockets[0].getsockname()[1]
    log.info("UC2 lobby server %s listening on %s port %d (TCP lobby, UDP relay)", SERVER_VERSION,
             args.host or "*", tcp_port)
    if args.ready_file:
        with open(args.ready_file, "w") as f:
            f.write(str(tcp_port))
    stop = asyncio.Event()
    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(sig, stop.set)
        except NotImplementedError:
            pass
    async with tcp:
        await stop.wait()
    udp_transport.close()
    log.info("stopped")


def main() -> None:
    ap = argparse.ArgumentParser(description="UC2 Native lobby and relay server")
    ap.add_argument("--host", default=os.environ.get("UC2_LOBBY_HOST", ""),
                    help="address to listen on (default: all)")
    ap.add_argument("--port", type=int, default=int(os.environ.get("UC2_LOBBY_PORT", "39200")),
                    help="TCP and UDP port (default 39200)")
    ap.add_argument("--max-lobbies", type=int, default=64)
    ap.add_argument("--max-players", type=int, default=512)
    ap.add_argument("--max-per-ip", type=int, default=8, help="simultaneous connections per IP address")
    ap.add_argument("--motd", default=os.environ.get("UC2_LOBBY_MOTD", "Welcome to a UC2 Native server."))
    ap.add_argument("--log-level", default="INFO")
    ap.add_argument("--ready-file", help=argparse.SUPPRESS)  # tests: write the bound port here
    args = ap.parse_args()
    logging.basicConfig(level=args.log_level.upper(), format="%(asctime)s %(levelname)s %(message)s")
    asyncio.run(serve(args))


if __name__ == "__main__":
    main()
