"""Tests for uc2_lobby_server.py: a real server process, real sockets.

    python3 -m unittest server/test_uc2_lobby_server.py
"""
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
UP = struct.Struct(">4sBBH8sIHH")
DOWN = struct.Struct(">4sBBHIIHH")
BUILD = "1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0:3"


class Client:
    """A control connection plus a UDP socket, like the runtime's."""

    def __init__(self, port, name="Player", build=BUILD, proto=1, hello=True):
        self.port = port
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.buf = b""
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.settimeout(1.0)
        self.token = None
        self.vaddr = None
        if hello:
            self.welcome = self.request({"op": "hello", "proto": proto, "name": name, "build": build})

    def send(self, msg):
        self.sock.sendall(json.dumps(msg).encode() + b"\n")

    def recv(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                return None
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        msg = json.loads(line)
        if msg.get("op") == "welcome":
            self.token = bytes.fromhex(msg["token"])
            self.vaddr = struct.unpack(">I", socket.inet_aton(msg["vaddr"]))[0]
        return msg

    def request(self, msg):
        self.send(msg)
        return self.recv()

    def udp_send(self, dst, payload, flags=0, token=None):
        hdr = UP.pack(b"UC2R", 1, flags, 0, token if token is not None else self.token, dst, 3074, 3074)
        self.udp.sendto(hdr + payload, ("127.0.0.1", self.port))

    def udp_recv(self):
        data, _ = self.udp.recvfrom(4096)
        magic, ver, flags, _, src, dst, sport, dport = DOWN.unpack_from(data)
        return {"flags": flags, "src": src, "dst": dst, "payload": data[DOWN.size:]}

    def bind_udp(self):
        self.udp_send(0, b"", flags=1)
        reply = self.udp_recv()
        assert reply["flags"] & 1

    def close(self):
        self.sock.close()
        self.udp.close()


class ServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        ready = os.path.join(cls.tmp.name, "port")
        cls.proc = subprocess.Popen([sys.executable, os.path.join(HERE, "uc2_lobby_server.py"), "--host", "127.0.0.1",
                                     "--port", "0", "--max-per-ip", "6", "--max-lobbies", "4",
                                     "--ready-file", ready, "--log-level", "WARNING"])
        def read_port():
            try:
                with open(ready) as f:
                    return f.read().strip()
            except FileNotFoundError:
                return ""
        for _ in range(100):
            if read_port():
                break
            time.sleep(0.05)
        cls.port = int(read_port())

    @classmethod
    def tearDownClass(cls):
        cls.proc.terminate()
        cls.proc.wait(5)
        cls.tmp.cleanup()

    def setUp(self):
        self.clients = []

    def tearDown(self):
        for c in self.clients:
            c.close()
        time.sleep(0.05)  # let the server notice the disconnects

    def client(self, **kw):
        c = Client(self.port, **kw)
        self.clients.append(c)
        return c

    # ---- control channel ----------------------------------------------------

    def test_hello(self):
        c = self.client(name="Raptor")
        self.assertEqual(c.welcome["op"], "welcome")
        self.assertEqual(len(c.welcome["token"]), 16)
        self.assertTrue(c.welcome["vaddr"].startswith("10."))

    def test_protocol_mismatch_is_refused(self):
        c = self.client(proto=99)
        self.assertEqual(c.welcome["code"], "protocol_mismatch")

    def test_bad_names_are_refused(self):
        for name in ["", "x" * 33, "bad\nname", 5]:
            c = self.client(name=name)
            self.assertEqual(c.welcome["op"], "error", name)

    def test_must_hello_first(self):
        c = self.client(hello=False)
        self.assertEqual(c.request({"op": "list"})["code"], "bad_request")

    def test_garbage_and_oversized_lines_disconnect(self):
        c = self.client()
        c.sock.sendall(b"{not json\n")
        self.assertIsNone(c.recv())
        d = self.client()
        d.sock.sendall(b"x" * 10000 + b"\n")
        self.assertIsNone(d.recv())

    def test_create_list_join_leave(self):
        host = self.client(name="Host")
        made = host.request({"op": "create", "name": "Deathmatch", "max_players": 4})
        self.assertEqual(made["op"], "joined")
        lid = made["lobby"]["id"]
        guest = self.client(name="Guest")
        lobbies = guest.request({"op": "list"})["lobbies"]
        entry = next(l for l in lobbies if l["id"] == lid)
        self.assertEqual((entry["name"], entry["host"], entry["players"], entry["locked"]),
                         ("Deathmatch", "Host", 1, False))
        joined = guest.request({"op": "join", "lobby_id": lid})
        self.assertEqual(joined["op"], "joined")
        self.assertEqual(len(joined["lobby"]["members"]), 2)
        update = host.recv()
        self.assertEqual(update["op"], "lobby_update")
        self.assertEqual(update["lobby"]["players"], 2)
        self.assertEqual(guest.request({"op": "leave"})["op"], "left")
        self.assertEqual(host.recv()["lobby"]["players"], 1)

    def test_host_leaving_closes_the_lobby(self):
        host = self.client(name="Host")
        lid = host.request({"op": "create", "name": "Closing"})["lobby"]["id"]
        guest = self.client(name="Guest")
        guest.request({"op": "join", "lobby_id": lid})
        host.recv()  # lobby_update
        host.request({"op": "leave"})
        closed = guest.recv()
        self.assertEqual(closed["op"], "lobby_closed")
        self.assertNotIn(lid, [l["id"] for l in guest.request({"op": "list"})["lobbies"]])

    def test_join_rules(self):
        host = self.client(name="Host")
        lid = host.request({"op": "create", "name": "Locked", "max_players": 2, "password": "s3cret"})["lobby"]["id"]
        other_build = self.client(name="Old", build="0000:2")
        self.assertEqual(other_build.request({"op": "join", "lobby_id": lid, "password": "s3cret"})["code"],
                         "build_mismatch")
        g = self.client(name="G")
        self.assertEqual(g.request({"op": "join", "lobby_id": lid, "password": "nope"})["code"], "wrong_password")
        self.assertEqual(g.request({"op": "join", "lobby_id": lid})["code"], "wrong_password")
        self.assertEqual(g.request({"op": "join", "lobby_id": lid, "password": "s3cret"})["op"], "joined")
        h = self.client(name="H")
        self.assertEqual(h.request({"op": "join", "lobby_id": lid, "password": "s3cret"})["code"], "lobby_full")
        self.assertEqual(h.request({"op": "join", "lobby_id": 999999})["code"], "no_such_lobby")
        self.assertEqual(h.request({"op": "join", "lobby_id": "1"})["code"], "no_such_lobby")

    def test_bad_lobby_arguments(self):
        c = self.client()
        for msg in [{"op": "create", "name": ""}, {"op": "create", "name": "x", "max_players": 1},
                    {"op": "create", "name": "x", "max_players": 99}, {"op": "create", "name": "x", "max_players": True},
                    {"op": "create", "name": "x", "password": 7}, {"op": "nonsense"}]:
            self.assertEqual(c.request(msg)["op"], "error", msg)

    def test_connection_limit_per_address(self):
        cs = [self.client(name=f"P{i}") for i in range(6)]
        self.assertTrue(all(c.welcome["op"] == "welcome" for c in cs))
        extra = self.client(hello=False)
        self.assertEqual(extra.recv()["code"], "too_many_connections")

    # ---- relay ------------------------------------------------------------------

    def two_in_lobby(self):
        a = self.client(name="A")
        lid = a.request({"op": "create", "name": "Relay"})["lobby"]["id"]
        b = self.client(name="B")
        b.request({"op": "join", "lobby_id": lid})
        a.recv()  # lobby_update
        a.bind_udp()
        b.bind_udp()
        return a, b

    def test_unicast_and_broadcast_reach_lobby_members(self):
        a, b = self.two_in_lobby()
        a.udp_send(b.vaddr, b"hello b")
        got = b.udp_recv()
        self.assertEqual((got["payload"], got["src"], got["dst"]), (b"hello b", a.vaddr, b.vaddr))
        b.udp_send(0xFFFFFFFF, b"anyone?")
        got = a.udp_recv()
        self.assertEqual((got["payload"], got["src"]), (b"anyone?", b.vaddr))

    def test_outsiders_receive_nothing(self):
        a, b = self.two_in_lobby()
        outsider = self.client(name="Out")
        outsider.bind_udp()
        a.udp_send(0xFFFFFFFF, b"members only")
        self.assertEqual(b.udp_recv()["payload"], b"members only")
        with self.assertRaises(socket.timeout):
            outsider.udp_recv()

    def test_forged_tokens_are_dropped(self):
        a, b = self.two_in_lobby()
        a.udp_send(b.vaddr, b"forged", token=b"\x00" * 8)
        with self.assertRaises(socket.timeout):
            b.udp_recv()

    def test_oversized_and_malformed_datagrams_are_dropped(self):
        a, b = self.two_in_lobby()
        a.udp_send(b.vaddr, b"x" * 2000)
        a.udp.sendto(b"UC2R garbage", ("127.0.0.1", self.port))
        a.udp.sendto(b"XXXX" + bytes(40), ("127.0.0.1", self.port))
        with self.assertRaises(socket.timeout):
            b.udp_recv()
        a.udp_send(b.vaddr, b"still works")
        self.assertEqual(b.udp_recv()["payload"], b"still works")


class DefaultAddressTest(unittest.TestCase):
    """With no --host the server listens on every address (the service's default)."""

    def test_starts_without_host(self):
        with tempfile.TemporaryDirectory() as tmp:
            ready = os.path.join(tmp, "port")
            proc = subprocess.Popen([sys.executable, os.path.join(HERE, "uc2_lobby_server.py"), "--port", "0",
                                     "--ready-file", ready, "--log-level", "WARNING"])
            try:
                for _ in range(100):
                    if os.path.exists(ready) and os.path.getsize(ready):
                        break
                    self.assertIsNone(proc.poll(), "server exited at startup")
                    time.sleep(0.05)
                with open(ready) as f:
                    port = int(f.read())
                c = Client(port, name="Default")
                self.assertEqual(c.welcome["op"], "welcome")
                c.bind_udp()
                c.close()
            finally:
                proc.terminate()
                proc.wait(5)


if __name__ == "__main__":
    unittest.main()
