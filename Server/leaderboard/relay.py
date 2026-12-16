"""
Cyclopean versus relay: Red vs Blue rooms over WebSocket (RFC 6455), Python standard library only.

Served by the leaderboard process at  GET /ws/v2/match  (Upgrade: websocket; v0.5 clients use relay_v1.py at /ws/v1/match), so it shares the port and the
Cloudflare tunnel. The server doesn't run the game: each headset simulates its own world and the relay passes JSON
messages between the players in a room (one of the game clients acts as the round host, see VersusMatch.cpp).

Client -> server (text frames, one JSON object each, "t" = type):
  {"t":"peek", "room":"ABC"}                          -> {"t":"room", "room":"ABC", "red":[names], "blue":[names],
                                                          "max":4}   (allowed before joining; for the team picker)
  {"t":"join", "room":"ABC", "name":"XYZ", "team":"red"|"blue", "v":2, "bot":false, "mode":"versus"|"horde"}
                                                       room/name are 3 x A-Z/0-9, v = protocol version; mode is
                                                       optional (versus): horde (co-op) rooms are separate
  {"t":"ping", "c":<anything>}                        -> {"t":"pong", "c":<same>}   (round-trip time, keep-alive)
  {"t":<anything else>, ...}                          relayed to everyone else in the room with "from": <sender id>
Server -> client:
  {"t":"joined", "room":"ABC", "id":n, "team":"red", "players":[{"id","name","team","bot"}...]}   (the others)
  {"t":"peer", "id":n, "name":"XYZ", "team":"blue", "bot":false}    someone arrived
  {"t":"left", "id":n}                                               someone went away
  {"t":"error", "msg":"..."}                                         then the connection is closed

Limits (a handful of testers, but it's on the internet): frame size, messages per second, rooms, team size, idle.
"""

import base64
import hashlib
import json
import re
import struct
import threading
import time

import notify
import telemetry

PROTOCOL = 2
PATH = "/ws/v2/match"
GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
MAX_FRAME = 4096          # bytes; poses are ~100
MAX_MSGS_PER_SEC = 120    # 30 Hz poses + events, with headroom
MAX_ROOMS = 50
MAX_PER_TEAM = 4
TEAMS = ("red", "blue")
MODES = ("versus", "horde")  # join "mode" (optional, default versus): each mode has its own rooms
IDLE_TIMEOUT = 45         # seconds without any frame (clients ping every few seconds)
CODE_RE = re.compile(r"^[A-Z0-9]{3}$")

_rooms = {}               # code -> {"next_id": int, "players": {id: Conn}}
_rooms_lock = threading.Lock()


class Closed(Exception):
    pass


def _safely(fn, *args):
    """Telemetry and notifications are extras: a bug in them must never break a match."""
    try:
        return fn(*args)
    except Exception as e:  # noqa: BLE001
        print(f"relay: {getattr(fn, '__module__', '')}.{fn.__name__} failed: {e!r}", flush=True)
        return None


class Conn:
    def __init__(self, rfile, sock, ip):
        self.rfile = rfile    # the HTTP handler's buffered reader (may already hold the first frame)
        self.sock = sock
        self.ip = ip
        self.send_lock = threading.Lock()
        self.room = None
        self.id = None
        self.team = None
        self.name = "???"
        self.bot = False
        self.joined_at = 0.0
        self.window_start = time.monotonic()
        self.window_count = 0

    def info(self):
        return {"id": self.id, "name": self.name, "team": self.team, "bot": self.bot}

    # ---- framing ----

    def _read(self, n):
        data = self.rfile.read(n)
        if not data or len(data) < n:
            raise Closed()
        return data

    def recv(self):
        """Next complete message as (opcode, payload). Reassembles fragments; answers pings."""
        message, message_op = b"", None
        while True:
            b1, b2 = self._read(2)
            fin, opcode = b1 & 0x80, b1 & 0x0F
            length = b2 & 0x7F
            if length == 126:
                length = struct.unpack("!H", self._read(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self._read(8))[0]
            if not b2 & 0x80 or length > MAX_FRAME:
                raise Closed()  # clients must mask; nothing we accept is this big
            mask = self._read(4)
            payload = bytes(b ^ mask[i % 4] for i, b in enumerate(self._read(length)))

            if opcode == 0x8:      # close
                self.send_frame(0x8, payload[:2])
                raise Closed()
            if opcode == 0x9:      # ping
                self.send_frame(0xA, payload)
                continue
            if opcode == 0xA:      # pong
                continue
            if opcode != 0x0:      # start of a (possibly fragmented) data message
                message_op, message = opcode, b""
            message += payload
            if len(message) > MAX_FRAME:
                raise Closed()
            if fin:
                return message_op, message

    def send_frame(self, opcode, payload):
        n = len(payload)
        if n < 126:
            header = struct.pack("!BB", 0x80 | opcode, n)
        elif n < 65536:
            header = struct.pack("!BBH", 0x80 | opcode, 126, n)
        else:
            header = struct.pack("!BBQ", 0x80 | opcode, 127, n)
        with self.send_lock:
            try:
                self.sock.sendall(header + payload)
            except OSError:
                pass  # the reader thread notices and cleans up

    def send(self, obj):
        self.send_frame(0x1, json.dumps(obj, separators=(",", ":")).encode("utf-8"))

    def rate_ok(self):
        now = time.monotonic()
        if now - self.window_start >= 1.0:
            self.window_start, self.window_count = now, 0
        self.window_count += 1
        return self.window_count <= MAX_MSGS_PER_SEC


# ---- rooms ----

def _room_summary(room):
    with _rooms_lock:
        players = list(_rooms[room]["players"].values()) if room in _rooms else []
    return {t: [p.name for p in players if p.team == t] for t in TEAMS}


def _join(conn, room, name, team, bot):
    with _rooms_lock:
        data = _rooms.get(room)
        if data is None:
            if len(_rooms) >= MAX_ROOMS:
                return "server full"
            data = _rooms[room] = {"next_id": 1, "players": {}}
        if sum(1 for p in data["players"].values() if p.team == team) >= MAX_PER_TEAM:
            return f"{team} team is full"
        conn.id = data["next_id"]
        data["next_id"] += 1
        conn.room, conn.name, conn.team, conn.bot = room, name, team, bot
        conn.joined_at = time.time()
        others = [p for p in data["players"].values()]
        data["players"][conn.id] = conn
    conn.send({"t": "joined", "room": room.split(":")[-1], "id": conn.id, "team": team, "players": [p.info() for p in others]})
    arrival = dict(conn.info(), t="peer")
    for p in others:
        p.send(arrival)
    return None


def _leave(conn):
    if conn.room is None:
        return
    room = conn.room
    with _rooms_lock:
        data = _rooms.get(room)
        others = []
        if data and data["players"].get(conn.id) is conn:
            del data["players"][conn.id]
            others = list(data["players"].values())
            if not others:
                del _rooms[room]
        conn.room = None
    for p in others:
        p.send({"t": "left", "id": conn.id})
    _safely(telemetry.left, conn, room)
    _safely(notify.player_left, room, conn.name, conn.team, time.time() - conn.joined_at,
            [(p.name, p.team) for p in others], conn.bot)


def _others(conn):
    with _rooms_lock:
        data = _rooms.get(conn.room)
        return [p for p in data["players"].values() if p is not conn] if data else []


def stats():
    with _rooms_lock:
        return {"rooms": len(_rooms), "players": sum(len(r["players"]) for r in _rooms.values())}


# ---- entry point from the HTTP handler ----

def is_upgrade(handler):
    return handler.headers.get("Upgrade", "").lower() == "websocket"


def handle(handler, ip):
    """Takes over a BaseHTTPRequestHandler connection whose request is a WebSocket upgrade to PATH."""
    key = handler.headers.get("Sec-WebSocket-Key")
    if not key:
        handler.send_error(400, "missing Sec-WebSocket-Key")
        return
    accept = base64.b64encode(hashlib.sha1((key + GUID).encode("ascii")).digest()).decode("ascii")
    handler.protocol_version = "HTTP/1.1"  # the default HTTP/1.0 status line isn't a valid upgrade response
    handler.send_response(101, "Switching Protocols")
    handler.send_header("Upgrade", "websocket")
    handler.send_header("Connection", "Upgrade")
    handler.send_header("Sec-WebSocket-Accept", accept)
    handler.end_headers()
    handler.wfile.flush()
    handler.close_connection = True

    sock = handler.connection
    sock.settimeout(IDLE_TIMEOUT)
    conn = Conn(handler.rfile, sock, ip)
    try:
        while True:
            opcode, payload = conn.recv()
            if opcode != 0x1 or not conn.rate_ok():
                raise Closed()
            try:
                msg = json.loads(payload)
                kind = msg["t"]
            except (ValueError, KeyError, TypeError):
                raise Closed()

            if kind == "ping":
                conn.send({"t": "pong", "c": msg.get("c")})
            elif kind == "peek" and conn.room is None:
                room = str(msg.get("room", ""))
                if not CODE_RE.match(room):
                    conn.send({"t": "error", "msg": "bad room"})
                    raise Closed()
                conn.send(dict(_room_summary(room), t="room", room=room, max=MAX_PER_TEAM))
            elif conn.room is None:
                # Peeks, pings and then one join: nothing else before joining.
                room, name, team = str(msg.get("room", "")), str(msg.get("name", "")), str(msg.get("team", ""))
                mode = str(msg.get("mode", "versus"))
                if kind != "join" or not CODE_RE.match(room) or not CODE_RE.match(name) or team not in TEAMS \
                        or mode not in MODES:
                    conn.send({"t": "error", "msg": "bad join"})
                    raise Closed()
                # Each game mode has its own rooms (versus keeps the bare code, so older clients still meet).
                room = room if mode == "versus" else f"{mode}:{room}"
                if msg.get("v") != PROTOCOL:
                    conn.send({"t": "error", "msg": "update the game"})
                    raise Closed()
                error = _join(conn, room, name, team, bool(msg.get("bot", False)))
                if error:
                    conn.send({"t": "error", "msg": error})
                    raise Closed()
                print(f"relay: {name} joined {room} ({team}) as #{conn.id} from {ip} ({stats()})", flush=True)
                _safely(telemetry.joined, conn, msg)
                with _rooms_lock:
                    everyone = [(p.name, p.team) for p in _rooms[room]["players"].values()] if room in _rooms else []
                _safely(notify.player_joined, room, name, team, msg.get("map"), everyone, conn.bot)
            else:
                round_end = _safely(telemetry.message, conn, msg)
                if round_end:
                    with _rooms_lock:
                        everyone = [(p.name, p.team) for p in _rooms[conn.room]["players"].values() if not p.bot] \
                            if conn.room in _rooms else []
                    if round_end["mode"] == "versus":
                        _safely(notify.round_over, conn.room, round_end["red"], round_end["blue"], everyone)
                    else:
                        _safely(notify.horde_over, conn.room, round_end["wave"], round_end["score"],
                                round_end["kills"], everyone)
                msg["from"] = conn.id
                out = json.dumps(msg, separators=(",", ":")).encode("utf-8")
                for p in _others(conn):
                    p.send_frame(0x1, out)
    except (Closed, OSError):
        pass
    finally:
        if conn.room:
            print(f"relay: {conn.name} left {conn.room}", flush=True)
        _leave(conn)
