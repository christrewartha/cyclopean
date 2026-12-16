"""
Playtest recorder for online matches (versus and horde co-op).

The relay already sees every message the headsets exchange (relay.py), so this records them as they pass
through - no extra traffic from the game. Stored in its own SQLite file (TELEMETRY_DB, default
/data/telemetry.sqlite3), separate from the leaderboard:

  matches   one per room lifetime: first player in -> last player out   (room, mode, map, started/ended)
  sessions  one per join: who, which team, which build, when they left
  rounds    versus: from the round host's "round" messages, start -> over, red/blue score
            horde:  one per game, from the host's "hw" wave state, first fight -> everyone down; wave/score/kills
  events    pos   head position, sampled every POS_INTERVAL s     x,y,z = head, yaw
            shot  a gunshot                                       x,y,z = muzzle, x2.. = where it ended
            hit   a hit on an enemy (sent by the shooter)         x,y,z = shooter, x2.. = target, value = damage,
                                                                  head = 1 for a headshot, other_id = target session
            death someone died (sent by the victim)               x,y,z = victim, x2.. = killer, other_id = killer
          horde:
            ehit  shot an enemy                                   x,y,z = shooter, value = damage
            ekill an enemy died (sent by the host)                x,y,z = the shooter, head = headshot
            down  a player went down                              x,y,z = where

Coordinates are Unreal world units (cm, Z up), straight from the game's pose/shot messages.

Writes go through a queue to one writer thread, so relay threads never wait on the disk. If anything here
fails, the relay carries on; telemetry is best-effort.
"""

import contextlib
import math
import os
import queue
import sqlite3
import threading
import time

DB_PATH = os.environ.get("TELEMETRY_DB", "/data/telemetry.sqlite3")
POS_INTERVAL = float(os.environ.get("TELEMETRY_POS_INTERVAL", "0.5"))  # s between stored samples (poses arrive at ~30 Hz)

SCHEMA = """
CREATE TABLE IF NOT EXISTS matches (
    id INTEGER PRIMARY KEY, room TEXT NOT NULL, mode TEXT NOT NULL DEFAULT 'versus', map TEXT,
    started_at REAL NOT NULL, ended_at REAL);
CREATE TABLE IF NOT EXISTS sessions (
    id INTEGER PRIMARY KEY, match_id INTEGER NOT NULL, room TEXT NOT NULL, player_id INTEGER NOT NULL,
    name TEXT NOT NULL, team TEXT NOT NULL, bot INTEGER NOT NULL DEFAULT 0, map TEXT, ver TEXT, ip TEXT,
    joined_at REAL NOT NULL, left_at REAL);
CREATE TABLE IF NOT EXISTS rounds (
    id INTEGER PRIMARY KEY, match_id INTEGER NOT NULL, started_at REAL NOT NULL, ended_at REAL,
    red INTEGER, blue INTEGER, wave INTEGER, score INTEGER, kills INTEGER);
CREATE TABLE IF NOT EXISTS events (
    id INTEGER PRIMARY KEY, match_id INTEGER NOT NULL, round_id INTEGER, session_id INTEGER NOT NULL,
    other_id INTEGER, t REAL NOT NULL, kind TEXT NOT NULL,
    x REAL, y REAL, z REAL, x2 REAL, y2 REAL, z2 REAL, yaw REAL, value REAL, head INTEGER);
CREATE INDEX IF NOT EXISTS idx_events_match ON events(match_id, kind);
CREATE INDEX IF NOT EXISTS idx_events_session ON events(session_id, kind);
CREATE INDEX IF NOT EXISTS idx_sessions_name ON sessions(name);
CREATE INDEX IF NOT EXISTS idx_sessions_match ON sessions(match_id);
CREATE INDEX IF NOT EXISTS idx_rounds_match ON rounds(match_id);
"""

_writes = queue.Queue(maxsize=50_000)
_lock = threading.Lock()
_matches = {}        # relay room key -> {"id", "map", "round", "round_open", "stage", "players": {player_id: Conn}}
HORDE_FIGHT, HORDE_BREAK, HORDE_OVER = 1, 2, 3   # EHordeStage in HordeMatch.h (0 = lobby)
_next_id = {}        # table -> next primary key (assigned here so callers know ids without waiting on the writer)
_started = False


def _write(sql, params=()):
    try:
        _writes.put_nowait((sql, params))
    except queue.Full:
        pass  # disk stalled for a very long time; dropping samples beats stalling the relay


def _new_id(table):
    value = _next_id[table]
    _next_id[table] = value + 1
    return value


def _writer():
    conn = sqlite3.connect(DB_PATH)
    conn.execute("PRAGMA journal_mode=WAL")
    conn.execute("PRAGMA synchronous=NORMAL")
    while True:
        sql, params = _writes.get()
        pending = 0
        while True:
            try:
                conn.execute(sql, params)
            except sqlite3.Error as e:
                print(f"telemetry: write failed: {e}", flush=True)
            pending += 1
            if pending >= 500:
                break
            try:
                sql, params = _writes.get_nowait()
            except queue.Empty:
                break
        conn.commit()


def init():
    """Create the schema and start the writer thread. Safe to call more than once."""
    global _started
    if _started:
        return
    os.makedirs(os.path.dirname(os.path.abspath(DB_PATH)), exist_ok=True)
    conn = sqlite3.connect(DB_PATH)
    conn.execute("PRAGMA journal_mode=WAL")
    conn.executescript(SCHEMA)
    # Matches/sessions/rounds left open by a restart (or crash) end when the server last stopped hearing them.
    last_heard = "COALESCE((SELECT MAX(t) FROM events WHERE {col} = {table}.id), {start})"
    conn.execute("UPDATE sessions SET left_at = " + last_heard.format(col="session_id", table="sessions", start="joined_at")
                 + " WHERE left_at IS NULL")
    conn.execute("UPDATE rounds SET ended_at = " + last_heard.format(col="round_id", table="rounds", start="started_at")
                 + " WHERE ended_at IS NULL")
    conn.execute("UPDATE matches SET ended_at = " + last_heard.format(col="match_id", table="matches", start="started_at")
                 + " WHERE ended_at IS NULL")
    conn.commit()
    for table in ("matches", "sessions", "rounds", "events"):
        _next_id[table] = (conn.execute(f"SELECT MAX(id) FROM {table}").fetchone()[0] or 0) + 1
    conn.close()
    threading.Thread(target=_writer, name="telemetry", daemon=True).start()
    _started = True
    print(f"telemetry: recording to {DB_PATH}", flush=True)


@contextlib.contextmanager
def reader():
    """A read-only connection for the stats pages (one per request; WAL lets it read while the writer writes)."""
    conn = sqlite3.connect(f"file:{DB_PATH}?mode=ro", uri=True)
    conn.row_factory = sqlite3.Row
    try:
        yield conn
    finally:
        conn.close()


# ---- helpers ----

def _vec(value):
    if not isinstance(value, list) or len(value) != 3:
        return None
    try:
        v = tuple(float(c) for c in value)
    except (TypeError, ValueError):
        return None
    return v if all(math.isfinite(c) and abs(c) < 1e7 for c in v) else None


def _num(value, default=None):
    try:
        f = float(value)
    except (TypeError, ValueError):
        return default
    return f if math.isfinite(f) else default


def _event(m, conn, kind, now, pos=None, pos2=None, other=None, yaw=None, value=None, head=None):
    pos = pos or (None, None, None)
    pos2 = pos2 or (None, None, None)
    _write(
        "INSERT INTO events (id, match_id, round_id, session_id, other_id, t, kind, x, y, z, x2, y2, z2, yaw, value, head)"
        " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        (_new_id("events"), m["id"], m["round"] if m.get("round_open") else None, conn.tel_session, other, now, kind, *pos, *pos2, yaw, value, head),
    )


def split_room(key):
    """Relay room key -> (mode, code): "ABC" is versus, "horde:ABC" is horde."""
    mode, _, code = key.rpartition(":")
    return mode or "versus", code


def players(room):
    """[(name, team)] currently in a room, in join order."""
    with _lock:
        m = _matches.get(room)
        return [(p.name, p.team) for p in m["players"].values()] if m else []


# ---- hooks called by relay.py ----

def joined(conn, msg):
    if not _started:
        return
    now = time.time()
    map_name = str(msg.get("map") or "")[:40] or None
    ver = str(msg.get("ver") or "")[:32] or None
    with _lock:
        m = _matches.get(conn.room)
        if m is None:
            m = _matches[conn.room] = {"id": _new_id("matches"), "map": map_name, "round": None, "round_open": False,
                                       "stage": 0, "players": {}}
            mode, code = split_room(conn.room)
            _write("INSERT INTO matches (id, room, mode, map, started_at) VALUES (?,?,?,?,?)",
                   (m["id"], code, mode, map_name, now))
        elif map_name and not m["map"]:
            m["map"] = map_name
            _write("UPDATE matches SET map = ? WHERE id = ?", (map_name, m["id"]))
        conn.tel_session = _new_id("sessions")
        conn.tel_pos = None
        conn.tel_sampled = 0.0
        conn.tel_down = False
        m["players"][conn.id] = conn
        _write(
            "INSERT INTO sessions (id, match_id, room, player_id, name, team, bot, map, ver, ip, joined_at)"
            " VALUES (?,?,?,?,?,?,?,?,?,?,?)",
            (conn.tel_session, m["id"], conn.room, conn.id, conn.name, conn.team, int(conn.bot), map_name, ver, conn.ip, now),
        )


def left(conn, room):
    if not _started or getattr(conn, "tel_session", None) is None:
        return
    now = time.time()
    with _lock:
        _write("UPDATE sessions SET left_at = ? WHERE id = ?", (now, conn.tel_session))
        m = _matches.get(room)
        if not m:
            return
        m["players"].pop(conn.id, None)
        if not m["players"]:
            if m["round"] is not None:
                _write("UPDATE rounds SET ended_at = ? WHERE id = ? AND ended_at IS NULL", (now, m["round"]))
            _write("UPDATE matches SET ended_at = ? WHERE id = ?", (now, m["id"]))
            del _matches[room]


def message(conn, msg):
    """A relayed game message. Returns a result dict when a versus round or horde game just ended (for the
    notifier): {"mode": "versus", "red", "blue"} or {"mode": "horde", "wave", "score", "kills"}."""
    if not _started or getattr(conn, "tel_session", None) is None:
        return None
    kind = msg.get("t")
    now = time.time()
    with _lock:
        m = _matches.get(conn.room)
        if not m:
            return None
        if kind == "pose":
            p = _vec(msg.get("p"))
            if p is None:
                return None
            conn.tel_pos = p
            if now - conn.tel_sampled >= POS_INTERVAL:
                conn.tel_sampled = now
                r = _vec(msg.get("r"))
                _event(m, conn, "pos", now, pos=p, yaw=r[1] if r else None)
        elif kind == "shot":
            a, b = _vec(msg.get("a")), _vec(msg.get("b"))
            if a:
                _event(m, conn, "shot", now, pos=a, pos2=b)
        elif kind == "hit":
            target = m["players"].get(int(_num(msg.get("to"), -1)))
            _event(m, conn, "hit", now, pos=conn.tel_pos, pos2=target.tel_pos if target else None,
                   other=target.tel_session if target else None, value=_num(msg.get("d")),
                   head=1 if _num(msg.get("h"), 0) > 0 else 0)
        elif kind == "died":
            killer = m["players"].get(int(_num(msg.get("by"), -1)))
            _event(m, conn, "death", now, pos=conn.tel_pos, pos2=killer.tel_pos if killer else None,
                   other=killer.tel_session if killer else None)
        elif kind == "round":
            stage = msg.get("s")
            if stage == "start":
                if m["round"] is not None:
                    _write("UPDATE rounds SET ended_at = ? WHERE id = ? AND ended_at IS NULL", (now, m["round"]))
                m["round"] = _new_id("rounds")
                m["round_open"] = True
                _write("INSERT INTO rounds (id, match_id, started_at) VALUES (?,?,?)", (m["round"], m["id"], now))
            elif stage == "over" and m.get("round_open"):
                m["round_open"] = False
                red, blue = int(_num(msg.get("red"), 0)), int(_num(msg.get("blue"), 0))
                _write("UPDATE rounds SET ended_at = ?, red = ?, blue = ? WHERE id = ?", (now, red, blue, m["round"]))
                return {"mode": "versus", "red": red, "blue": blue}
        # ---- horde ----
        elif kind == "eh":
            _event(m, conn, "ehit", now, pos=conn.tel_pos, value=_num(msg.get("d")))
        elif kind == "hk":
            shooter = m["players"].get(int(_num(msg.get("by"), -1)))
            if shooter is not None:
                _event(m, shooter, "ekill", now, pos=shooter.tel_pos, head=1 if _num(msg.get("h"), 0) > 0 else 0)
        elif kind == "hp":
            down = _num(msg.get("dn"), 0) != 0
            if down and not conn.tel_down:
                _event(m, conn, "down", now, pos=conn.tel_pos)
            conn.tel_down = down
        elif kind == "hw":
            stage = int(_num(msg.get("s"), 0))
            wave, score, kills = int(_num(msg.get("w"), 0)), int(_num(msg.get("sc"), 0)), int(_num(msg.get("k"), 0))
            previous, m["stage"] = m["stage"], stage
            if stage in (HORDE_FIGHT, HORDE_BREAK) and not m["round_open"]:
                m["round"] = _new_id("rounds")
                m["round_open"] = True
                _write("INSERT INTO rounds (id, match_id, started_at) VALUES (?,?,?)", (m["round"], m["id"], now))
            if m["round_open"]:
                over = stage == HORDE_OVER
                _write("UPDATE rounds SET wave = ?, score = ?, kills = ?, ended_at = ? WHERE id = ?",
                       (wave, score, kills, now if over else None, m["round"]))
                if over and previous != HORDE_OVER:
                    m["round_open"] = False
                    return {"mode": "horde", "wave": wave, "score": score, "kills": kills}
    return None
