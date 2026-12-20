import json
import math
import time

from services.redis_service import pipeline

# The ESP32 sends a heartbeat every 60 s. A longer gap than this means it
# was offline (rebooted, lost Wi-Fi, or lost power).
OFFLINE_AFTER_SECONDS = 150
MAX_OUTAGES = 20
MAX_SESSIONS = 2000
MAX_EVENTS = 500

STATUS = "monitor:status"
LAST_SEEN = "monitor:last_seen"
OUTAGES = "monitor:outages"
SESSIONS = "monitor:sessions"
EVENTS = "monitor:events"
# + event_id: marks a water event as recorded, so retries aren't counted twice
SEEN_EVENT = "monitor:seen:"
SEEN_EVENT_TTL = 7 * 86400


def device_time(data: dict, uptime_s, default: float) -> float:
    """Convert one of the board's uptime stamps to unix time.

    The board adds its uptime at send time (now_uptime_s), so an event that
    waited in its outbox is still dated when it happened.
    """
    now_uptime = data.get("now_uptime_s")
    if not isinstance(now_uptime, (int, float)) or not isinstance(uptime_s, (int, float)):
        return default
    return time.time() - max(0, now_uptime - uptime_s)


def _log(when: float, kind: str, text: str) -> list:
    return ["LPUSH", EVENTS, json.dumps({"time": when, "type": kind, "text": text})]


def _trim_log() -> list:
    return ["LTRIM", EVENTS, 0, MAX_EVENTS - 1]


def record_heartbeat(data: dict):
    now = time.time()
    status = {
        k: v
        for k, v in data.items()
        if k not in ("event", "password", "events", "now_uptime_s")
    }

    (last_seen,) = pipeline(["GET", LAST_SEEN])

    commands = [
        ["SET", LAST_SEEN, now],
        ["SET", STATUS, json.dumps(status)],
    ]

    if last_seen is not None:
        gap = now - float(last_seen)
        if gap > OFFLINE_AFTER_SECONDS:
            # If the board has been up for less than the gap, it rebooted;
            # otherwise it stayed on but couldn't reach us.
            uptime = status.get("uptime_s")
            rebooted = isinstance(uptime, (int, float)) and uptime < gap
            cause = (
                f"Reboot: {status.get('reset_reason', 'unknown')}"
                if rebooted
                else "No connection"
            )
            outage = {"start": float(last_seen), "end": now, "cause": cause}
            commands += [
                ["LPUSH", OUTAGES, json.dumps(outage)],
                ["LTRIM", OUTAGES, 0, MAX_OUTAGES - 1],
                _log(float(last_seen), "outage", f"Offline for {format_duration(gap)} ({cause})"),
            ]

    # Activity the board logged since its last delivered heartbeat
    for entry in data.get("events") or []:
        if isinstance(entry, dict):
            when = device_time(data, entry.get("at_uptime_s"), now)
            commands.append(_log(when, str(entry.get("type", "info")), str(entry.get("text", ""))))

    commands.append(_trim_log())
    pipeline(*commands)


def record_water_event(data: dict):
    """Log a water start/stop, and save a finished session to the history."""
    now = time.time()

    event_id = data.get("event_id")
    if event_id:
        (fresh,) = pipeline(["SET", SEEN_EVENT + str(event_id), 1, "NX", "EX", SEEN_EVENT_TTL])
        if fresh is None:
            return  # a retry of an event we already recorded

    if data.get("event") == "water_started":
        start = device_time(data, data.get("start_uptime_s"), now)
        lpm = data.get("start_lpm")
        text = "Water started"
        if isinstance(lpm, (int, float)):
            text += f" · {lpm:.1f} L/min"
        pipeline(_log(start, "water", text), _trim_log())
        return

    liters = float(data.get("total_liters") or 0)
    duration = int(data.get("duration_seconds") or 0)
    paused = int(data.get("paused_seconds") or 0)
    active = max(duration - paused, 0)

    end = device_time(data, data.get("end_uptime_s"), now)
    start = device_time(data, data.get("start_uptime_s"), end - duration)

    session = {
        "start": start,
        "end": end,
        "liters": liters,
        "duration": duration,
        "paused": paused,
        "pauses": int(data.get("pause_count") or 0),
        "avg_lpm": liters / active * 60 if active else 0,
    }
    pipeline(
        ["LPUSH", SESSIONS, json.dumps(session)],
        ["LTRIM", SESSIONS, 0, MAX_SESSIONS - 1],
        _log(end, "water", f"Water stopped · {liters:.1f} L in {format_duration(duration)}"),
        _trim_log(),
    )


def get_status(page: int = 1, per_page: int = 25) -> dict:
    now = time.time()
    status, last_seen, outages, sessions, events = pipeline(
        ["GET", STATUS],
        ["GET", LAST_SEEN],
        ["LRANGE", OUTAGES, 0, -1],
        ["LRANGE", SESSIONS, 0, -1],
        ["LRANGE", EVENTS, 0, -1],
    )

    last_seen = float(last_seen) if last_seen is not None else None
    online = last_seen is not None and now - last_seen <= OFFLINE_AFTER_SECONDS

    # Events that waited in the board's outbox arrive late, so sort by time
    sessions = sorted((json.loads(s) for s in sessions or []), key=lambda s: s["start"], reverse=True)
    events = sorted((json.loads(e) for e in events or []), key=lambda e: e["time"], reverse=True)

    totals = []
    for label, seconds in (("24 hours", 86400), ("7 days", 7 * 86400), ("30 days", 30 * 86400)):
        recent = [s for s in sessions if s["end"] >= now - seconds]
        totals.append({
            "label": label,
            "liters": sum(s["liters"] for s in recent),
            "count": len(recent),
            "duration": sum(s["duration"] for s in recent),
        })

    pages = max(1, math.ceil(len(sessions) / per_page))
    page = min(max(page, 1), pages)

    return {
        "now": now,
        "online": online,
        "last_seen": last_seen,
        "status": json.loads(status) if status else None,
        "outages": [json.loads(o) for o in outages or []],
        "totals": totals,
        "sessions": sessions[(page - 1) * per_page : page * per_page],
        "session_count": len(sessions),
        "page": page,
        "pages": pages,
        "events": events,
    }


# 45 -> "45s", 1446 -> "24m 06s", 4000 -> "1h 06m", 200000 -> "2d 07h"
def format_duration(seconds) -> str:
    seconds = int(seconds or 0)
    d, rem = divmod(seconds, 86400)
    h, rem = divmod(rem, 3600)
    m, s = divmod(rem, 60)
    if d:
        return f"{d}d {h:02d}h"
    if h:
        return f"{h}h {m:02d}m"
    if m:
        return f"{m}m {s:02d}s"
    return f"{s}s"


def signal_quality(rssi) -> str:
    if rssi is None:
        return "unknown"
    if rssi >= -60:
        return "excellent"
    if rssi >= -70:
        return "good"
    if rssi >= -80:
        return "fair"
    return "weak"
