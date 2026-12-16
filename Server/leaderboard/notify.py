"""
Telegram notifications for playtests: who joined/left a versus room, round results, solo scores.

Config (environment; both unset = notifications off):
  TELEGRAM_BOT_TOKEN   from @BotFather
  TELEGRAM_CHAT_ID     the group (negative number) or your own chat id

Sending happens on a background thread, so a slow or unreachable Telegram never holds up the relay.
Leaves wait LEAVE_GRACE seconds first: a headset that drops and rejoins straight away (Wi-Fi blip, level
change) produces no messages at all instead of a "left" followed by a "joined".
"""

import json
import os
import queue
import threading
import time
import urllib.request

TOKEN = os.environ.get("TELEGRAM_BOT_TOKEN", "").strip()
CHAT_ID = os.environ.get("TELEGRAM_CHAT_ID", "").strip()
API_BASE = os.environ.get("TELEGRAM_API_BASE", "https://api.telegram.org").rstrip("/")  # override for local testing
ENABLED = bool(TOKEN and CHAT_ID)
LEAVE_GRACE = 15.0   # seconds
TEAM_ICON = {"red": "🔴", "blue": "🔵"}

_queue = queue.Queue(maxsize=200)
_pending_leaves = {}  # (room, name) -> threading.Timer
_pending_lock = threading.Lock()
_since = {}           # (room, name) -> when their announced join happened (reconnects don't reset it)


def _worker():
    while True:
        text = _queue.get()
        body = json.dumps({"chat_id": CHAT_ID, "text": text, "disable_web_page_preview": True}).encode("utf-8")
        request = urllib.request.Request(
            f"{API_BASE}/bot{TOKEN}/sendMessage",
            data=body, headers={"Content-Type": "application/json"},
        )
        for attempt in range(3):
            try:
                urllib.request.urlopen(request, timeout=10).read()
                break
            except Exception as e:  # noqa: BLE001 - never let a notification take anything down
                # Don't print the exception text verbatim: urllib errors include the URL, which holds the token.
                print(f"notify: send failed ({type(e).__name__}), attempt {attempt + 1}", flush=True)
                time.sleep(2 * (attempt + 1))
        time.sleep(0.05)  # stay well inside Telegram's per-chat rate limit


def send(text):
    if not ENABLED:
        return
    try:
        _queue.put_nowait(text)
    except queue.Full:
        pass


def _minutes(seconds):
    m = int(seconds // 60)
    return f"{m} min" if m else f"{int(seconds)} s"


def _cap(text):
    return text[:1].upper() + text[1:]


def _room_label(room):
    """Relay room key -> 'room ABC' (versus) or 'horde room ABC'."""
    mode, _, code = room.rpartition(":")
    return f"{mode} room {code}" if mode else f"room {code}"


def _team_line(players, room=""):
    """players: [(name, team)] -> '🔴 ABC, DEF  ·  🔵 XYZ' (horde is co-op: just the names)."""
    if room.startswith("horde:"):
        return ("👥 " + ", ".join(n for n, _ in players)) if players else "empty"
    parts = []
    for team in ("red", "blue"):
        names = [n for n, t in players if t == team]
        if names:
            parts.append(f"{TEAM_ICON[team]} {', '.join(names)}")
    return "  ·  ".join(parts) or "empty"


# ---- events (called from relay.py / leaderboard.py) ----

def player_joined(room, name, team, map_name, players, bot=False):
    """players: everyone now in the room, [(name, team)], including the new arrival."""
    if bot:
        return
    with _pending_lock:
        timer = _pending_leaves.pop((room, name), None)
    if timer:
        timer.cancel()  # quick rejoin: the leave was never announced, so announce nothing
        return
    if sum(1 for n, _ in players if n == name) > 1:
        return  # reconnected before the server noticed the old connection drop: they never really left
    _since[(room, name)] = time.time()
    where = f" on {map_name.removeprefix('L_')}" if map_name else ""
    icon = "🧟" if room.startswith("horde:") else TEAM_ICON.get(team, "")
    send(f"{icon} {name} joined {_room_label(room)}{where}\n{_team_line(players, room)}")


def player_left(room, name, team, seconds, players, bot=False):
    """players: who is still in the room, [(name, team)]."""
    if bot or any(n == name for n, _ in players):
        return  # the old connection of someone who has already reconnected
    seconds = time.time() - _since.get((room, name), time.time() - seconds)
    text = f"👋 {name} left {_room_label(room)} after {_minutes(seconds)}\n" + (
        _team_line(players, room) if players else "Room is now empty")

    def fire():
        with _pending_lock:
            if _pending_leaves.get((room, name)) is not timer:
                return
            del _pending_leaves[(room, name)]
            _since.pop((room, name), None)
        send(text)

    timer = threading.Timer(LEAVE_GRACE, fire)
    timer.daemon = True
    with _pending_lock:
        old = _pending_leaves.get((room, name))
        if old:
            old.cancel()
        _pending_leaves[(room, name)] = timer
    timer.start()


def round_over(room, red, blue, players):
    if red == blue:
        result = f"Draw {red}–{blue}"
    else:
        winner = "🔴 Red" if red > blue else "🔵 Blue"
        result = f"{winner} wins {max(red, blue)}–{min(red, blue)}"
    send(f"🏁 {_cap(_room_label(room))}: {result}\n{_team_line(players, room)}")


def horde_over(room, wave, score, kills, players):
    send(f"💀 {_cap(_room_label(room))}: overrun on wave {wave}\n"
         f"{score:,} points, {kills} kills\n{_team_line(players, room)}")


def solo_score(name, mode, score, rank, best, kills, duration):
    level, _, weapon = mode.partition("_")
    label = level.upper() + (" (gun)" if weapon == "gun" else "")
    pb = "  ⭐ personal best!" if score == best else ""
    send(f"🎯 {name} scored {score:,} on {label} — #{rank}{pb}\n{kills} kills in {_minutes(duration)}")


if ENABLED:
    threading.Thread(target=_worker, name="telegram", daemon=True).start()
