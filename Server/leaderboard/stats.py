"""
Playtest dashboard: GET /stats (one page, stats.html) and its JSON under /stats/api/.

  /stats/api/overview                  players, recent matches, solo scores, play time per day, maps
  /stats/api/match?id=N                one match: sessions, rounds, every event (for the replay)
  /stats/api/heatmap?map=L_Kasbah&name=ABC&mode=versus
                                       positions, shots, deaths/downs and kills on one map (all matches)

Access: the service is public through the Cloudflare Tunnel, so every /stats request must carry a valid
Cloudflare Access token (Cf-Access-Jwt-Assertion header, RS256, checked against the team's public keys).
  CF_ACCESS_TEAM   your Zero Trust team name: the "xyz" in xyz.cloudflareaccess.com
  CF_ACCESS_AUD    the Access application's "Application Audience (AUD) Tag"
  STATS_OPEN=1     skip the check (local testing only)
With neither set up, /stats answers 503 with a note saying what to configure: locked by default.
"""

import base64
import hashlib
import json
import os
import threading
import time
import urllib.request
from pathlib import Path
from urllib.parse import parse_qs

import telemetry

TEAM = os.environ.get("CF_ACCESS_TEAM", "").strip().removesuffix(".cloudflareaccess.com")
AUD = os.environ.get("CF_ACCESS_AUD", "").strip()
OPEN = os.environ.get("STATS_OPEN", "").strip() == "1"
PAGE = Path(__file__).with_name("stats.html")
SHA256_PREFIX = bytes.fromhex("3031300d060960864801650304020105000420")  # DER DigestInfo for SHA-256
MAX_POINTS = 150_000

recent_scores = lambda limit: []  # noqa: E731 - leaderboard.py replaces this with its own query

_keys = {"at": 0.0, "keys": {}}
_keys_lock = threading.Lock()


# ---- Cloudflare Access ----

def _b64(data):
    return base64.urlsafe_b64decode(data + "=" * (-len(data) % 4))


def _public_keys(force=False):
    with _keys_lock:
        if force or time.time() - _keys["at"] > 3600 or not _keys["keys"]:
            url = f"https://{TEAM}.cloudflareaccess.com/cdn-cgi/access/certs"
            with urllib.request.urlopen(url, timeout=10) as response:
                jwks = json.load(response)
            _keys["keys"] = {
                k["kid"]: (int.from_bytes(_b64(k["n"]), "big"), int.from_bytes(_b64(k["e"]), "big"))
                for k in jwks.get("keys", []) if k.get("kty") == "RSA"
            }
            _keys["at"] = time.time()
        return _keys["keys"]


def _verify_rs256(signing_input, signature, n, e):
    """RSASSA-PKCS1-v1_5 with SHA-256 (what Cloudflare Access signs with)."""
    k = (n.bit_length() + 7) // 8
    if len(signature) != k:
        return False
    em = pow(int.from_bytes(signature, "big"), e, n).to_bytes(k, "big")
    digest = SHA256_PREFIX + hashlib.sha256(signing_input).digest()
    expected = b"\x00\x01" + b"\xff" * (k - len(digest) - 3) + b"\x00" + digest
    return em == expected


def _check_token(token):
    """Returns the signed-in email, or None."""
    try:
        header_b64, payload_b64, sig_b64 = token.split(".")
        header = json.loads(_b64(header_b64))
        payload = json.loads(_b64(payload_b64))
        signature = _b64(sig_b64)
    except (ValueError, TypeError):
        return None
    if header.get("alg") != "RS256":
        return None
    keys = _public_keys()
    if header.get("kid") not in keys:
        keys = _public_keys(force=True)  # Cloudflare rotates keys
    key = keys.get(header.get("kid"))
    if not key or not _verify_rs256(f"{header_b64}.{payload_b64}".encode("ascii"), signature, *key):
        return None
    aud = payload.get("aud")
    if AUD not in (aud if isinstance(aud, list) else [aud]):
        return None
    if payload.get("iss") != f"https://{TEAM}.cloudflareaccess.com":
        return None
    now = time.time()
    if not (payload.get("exp", 0) > now and payload.get("nbf", 0) <= now + 60):
        return None
    return payload.get("email") or payload.get("sub") or "?"


def _authorised(handler):
    """(ok, http status, message)"""
    if OPEN:
        return True, 200, ""
    if not (TEAM and AUD):
        return False, 503, ("Stats are locked: set CF_ACCESS_TEAM and CF_ACCESS_AUD in the server's .env "
                            "(see Server/leaderboard/README.md), or STATS_OPEN=1 for local testing.")
    token = handler.headers.get("Cf-Access-Jwt-Assertion", "")
    if not token:
        cookies = handler.headers.get("Cookie", "")
        token = next((c.split("=", 1)[1] for c in cookies.split("; ") if c.startswith("CF_Authorization=")), "")
    try:
        email = _check_token(token) if token else None
    except OSError as e:
        print(f"stats: couldn't fetch Access keys: {e}", flush=True)
        return False, 503, "Couldn't reach Cloudflare to check your sign-in. Try again in a minute."
    if not email:
        return False, 403, "Not signed in through Cloudflare Access."
    return True, 200, ""


# ---- queries ----

def _rows(conn, sql, params=()):
    return [dict(r) for r in conn.execute(sql, params)]


def overview():
    with telemetry.reader() as conn:
        players = {r["name"]: r for r in _rows(conn, """
            SELECT name, COUNT(*) AS sessions, COUNT(DISTINCT match_id) AS matches,
                   SUM(COALESCE(left_at, joined_at) - joined_at) AS seconds, MIN(joined_at) AS first_seen,
                   MAX(COALESCE(left_at, joined_at)) AS last_seen, MAX(ver) AS ver
            FROM sessions WHERE bot = 0 GROUP BY name""")}
        for r in players.values():
            r.update(shots=0, hits=0, heads=0, deaths=0, kills=0, damage=0, ehits=0, ekills=0, eheads=0, downs=0)
        for r in conn.execute("""
                SELECT s.name, e.kind, COUNT(*) AS n, COALESCE(SUM(e.head), 0) AS heads, COALESCE(SUM(e.value), 0) AS dmg
                FROM events e JOIN sessions s ON s.id = e.session_id
                WHERE e.kind != 'pos' AND s.bot = 0 GROUP BY s.name, e.kind"""):
            p = players.get(r["name"])
            if not p:
                continue
            if r["kind"] == "shot":
                p["shots"] = r["n"]
            elif r["kind"] == "hit":
                p["hits"], p["heads"], p["damage"] = r["n"], r["heads"], r["dmg"]
            elif r["kind"] == "death":
                p["deaths"] = r["n"]
            elif r["kind"] == "ehit":
                p["ehits"] = r["n"]
            elif r["kind"] == "ekill":
                p["ekills"], p["eheads"] = r["n"], r["heads"]
            elif r["kind"] == "down":
                p["downs"] = r["n"]
        for r in conn.execute("""
                SELECT k.name, COUNT(*) AS n FROM events e JOIN sessions k ON k.id = e.other_id
                WHERE e.kind = 'death' GROUP BY k.name"""):
            if r["name"] in players:
                players[r["name"]]["kills"] = r["n"]

        matches = _rows(conn, """
            SELECT m.id, m.room, m.mode, m.map, m.started_at, m.ended_at,
                   (SELECT GROUP_CONCAT(DISTINCT s.name || ':' || s.team) FROM sessions s
                     WHERE s.match_id = m.id AND s.bot = 0) AS players,
                   (SELECT COUNT(*) FROM rounds r WHERE r.match_id = m.id AND r.ended_at IS NOT NULL) AS rounds,
                   (SELECT SUM(r.red > r.blue) FROM rounds r WHERE r.match_id = m.id) AS red_wins,
                   (SELECT SUM(r.blue > r.red) FROM rounds r WHERE r.match_id = m.id) AS blue_wins,
                   (SELECT MAX(r.wave) FROM rounds r WHERE r.match_id = m.id) AS best_wave,
                   (SELECT MAX(r.score) FROM rounds r WHERE r.match_id = m.id) AS best_score
            FROM matches m ORDER BY m.started_at DESC LIMIT 60""")
        days = _rows(conn, """
            SELECT date(joined_at, 'unixepoch', 'localtime') AS day,
                   SUM(COALESCE(left_at, joined_at) - joined_at) AS seconds, COUNT(DISTINCT name) AS players
            FROM sessions WHERE bot = 0 AND joined_at > strftime('%s', 'now', '-60 days')
            GROUP BY day ORDER BY day""")
        maps = _rows(conn, """
            SELECT COALESCE(map, '') AS map, mode, COUNT(*) AS matches FROM matches
            GROUP BY COALESCE(map, ''), mode ORDER BY matches DESC""")
    return {"players": sorted(players.values(), key=lambda p: -p["last_seen"]), "matches": matches,
            "days": days, "maps": maps, "solo": recent_scores(40)}


EVENT_COLUMNS = ("t", "kind", "session_id", "other_id", "x", "y", "z", "x2", "y2", "z2", "yaw", "value", "head", "round_id")


def match(match_id):
    with telemetry.reader() as conn:
        info = conn.execute("SELECT * FROM matches WHERE id = ?", (match_id,)).fetchone()
        if not info:
            return None
        sessions = _rows(conn, """SELECT id, name, team, bot, ver, joined_at, left_at FROM sessions
                                  WHERE match_id = ? ORDER BY joined_at""", (match_id,))
        rounds = _rows(conn, "SELECT * FROM rounds WHERE match_id = ? ORDER BY started_at", (match_id,))
        events = conn.execute(f"SELECT {', '.join(EVENT_COLUMNS)} FROM events WHERE match_id = ? ORDER BY t",
                              (match_id,)).fetchall()
    return {"match": dict(info), "sessions": sessions, "rounds": rounds,
            "columns": EVENT_COLUMNS, "events": [list(e) for e in events]}


def heatmap(map_name, name, mode):
    where, params = ["COALESCE(m.map, '') = ?"], [map_name]
    if mode:
        where.append("m.mode = ?")
        params.append(mode)
    scope = " AND ".join(where)
    who = " AND s.name = ?" if name else ""
    who_params = [name] if name else []

    def query(sql, extra=()):
        return [list(r) for r in conn.execute(sql, (*params, *extra)).fetchall()]

    with telemetry.reader() as conn:
        base = "FROM events e JOIN sessions s ON s.id = e.session_id JOIN matches m ON m.id = e.match_id"
        pos = query(f"SELECT e.x, e.y {base} WHERE {scope}{who} AND e.kind = 'pos' AND e.x IS NOT NULL"
                    f" ORDER BY e.t DESC LIMIT {MAX_POINTS}", who_params)
        shots = query(f"SELECT e.x, e.y, e.x2, e.y2 {base} WHERE {scope}{who} AND e.kind = 'shot' AND e.x2 IS NOT NULL"
                      f" ORDER BY e.t DESC LIMIT 20000", who_params)
        # Deaths: where the player fell (versus deaths and horde downs). Killer name rides along for the tooltip.
        deaths = query(f"""SELECT e.x, e.y, s.name, k.name, e.t {base} LEFT JOIN sessions k ON k.id = e.other_id
                           WHERE {scope}{who} AND e.kind IN ('death', 'down') AND e.x IS NOT NULL
                           ORDER BY e.t DESC LIMIT 5000""", who_params)
        # Kills: where the shooter stood. Versus = the killer's position on the victim's death event.
        killer = " AND k.name = ?" if name else ""
        kills = query(f"""SELECT e.x2, e.y2, k.name, s.name, e.t {base} JOIN sessions k ON k.id = e.other_id
                          WHERE {scope}{killer} AND e.kind = 'death' AND e.x2 IS NOT NULL
                          ORDER BY e.t DESC LIMIT 5000""", who_params)
        kills += query(f"""SELECT e.x, e.y, s.name, 'enemy', e.t {base}
                           WHERE {scope}{who} AND e.kind = 'ekill' AND e.x IS NOT NULL
                           ORDER BY e.t DESC LIMIT 5000""", who_params)
        names = [r[0] for r in conn.execute(
            f"SELECT DISTINCT s.name FROM sessions s JOIN matches m ON m.id = s.match_id WHERE {scope} AND s.bot = 0"
            " ORDER BY s.name", params)]
    return {"map": map_name, "pos": pos, "shots": shots, "deaths": deaths, "kills": kills,
            "names": names, "sample_seconds": telemetry.POS_INTERVAL}


# ---- HTTP ----

def handle(handler, url):
    """Serves anything under /stats. Returns True if it handled the request."""
    if url.path != "/stats" and not url.path.startswith("/stats/"):
        return False
    ok, status, message = _authorised(handler)
    if not ok:
        _send(handler, status, message.encode("utf-8"), "text/plain; charset=utf-8")
        return True
    query = parse_qs(url.query)
    arg = lambda key, default="": query.get(key, [default])[0]  # noqa: E731
    try:
        if url.path in ("/stats", "/stats/"):
            _send(handler, 200, PAGE.read_bytes(), "text/html; charset=utf-8")
        elif url.path == "/stats/api/overview":
            handler.send_json(200, overview())
        elif url.path == "/stats/api/match":
            data = match(int(arg("id", "0") or 0))
            handler.send_json(200 if data else 404, data or {"error": "no such match"})
        elif url.path == "/stats/api/heatmap":
            handler.send_json(200, heatmap(arg("map"), arg("name"), arg("mode")))
        else:
            handler.send_json(404, {"error": "not found"})
    except ValueError:
        handler.send_json(400, {"error": "bad request"})
    return True


def _send(handler, status, data, content_type):
    handler.send_response(status)
    handler.send_header("Content-Type", content_type)
    handler.send_header("Content-Length", str(len(data)))
    handler.send_header("Cache-Control", "no-store")
    handler.send_header("X-Frame-Options", "DENY")
    handler.end_headers()
    handler.wfile.write(data)
