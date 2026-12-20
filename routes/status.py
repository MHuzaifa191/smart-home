import hashlib
import hmac

from flask import (
    Blueprint,
    abort,
    jsonify,
    redirect,
    render_template,
    request,
    url_for,
)

from config import STATUS_KEY, VAPID_PUBLIC_KEY
from services.monitor_service import format_duration, get_status, signal_quality
from services.push_service import push_enabled, remove_subscription, save_subscription, send_push

status_bp = Blueprint("status", __name__)

status_bp.add_app_template_filter(format_duration, "duration")
status_bp.add_app_template_filter(signal_quality, "signal")

# Opening /status?key=... once swaps the key for this cookie, so the
# installed app can open plain /status
COOKIE = "wm_session"
COOKIE_MAX_AGE = 365 * 86400


def _session_token() -> str:
    # Derived from the key, so the cookie never holds the key itself
    return hmac.new(STATUS_KEY.encode(), b"water-monitor-session", hashlib.sha256).hexdigest()


def _valid_key(key: str) -> bool:
    return bool(STATUS_KEY) and hmac.compare_digest(key, STATUS_KEY)


def _signed_in() -> bool:
    return bool(STATUS_KEY) and hmac.compare_digest(request.cookies.get(COOKIE, ""), _session_token())


def _sign_in_and_redirect():
    response = redirect(url_for("status.status_page"))
    local = request.host.split(":")[0] in ("localhost", "127.0.0.1")
    response.set_cookie(
        COOKIE,
        _session_token(),
        max_age=COOKIE_MAX_AGE,
        secure=not local,
        httponly=True,
        samesite="Lax",
    )
    return response


@status_bp.route("/status", methods=["GET", "POST"])
def status_page():
    if not STATUS_KEY:
        abort(404)

    # The key comes from the link (?key=...) or the sign-in form
    key = request.values.get("key")
    if key is not None:
        if _valid_key(key):
            return _sign_in_and_redirect()
        return render_template("sign_in.html", error=True), 401

    if not _signed_in():
        return render_template("sign_in.html", error=False), 401

    page = request.args.get("page", 1, type=int)
    return render_template(
        "status.html",
        push_enabled=push_enabled(),
        vapid_public_key=VAPID_PUBLIC_KEY or "",
        **get_status(page),
    )


@status_bp.get("/manifest.webmanifest")
def manifest():
    icons = "/icons"
    response = jsonify({
        "id": "/status",
        "name": "Water Monitor",
        "short_name": "Water",
        "description": "Water supply status, usage and alerts",
        "start_url": "/status",
        "scope": "/",
        "display": "standalone",
        "background_color": "#f4f5f7",
        "theme_color": "#0369a1",
        "icons": [
            {"src": f"{icons}/icon-192.png", "sizes": "192x192", "type": "image/png", "purpose": "any"},
            {"src": f"{icons}/icon-512.png", "sizes": "512x512", "type": "image/png", "purpose": "any"},
            {"src": f"{icons}/icon-maskable-512.png", "sizes": "512x512", "type": "image/png", "purpose": "maskable"},
        ],
    })
    response.mimetype = "application/manifest+json"
    return response


@status_bp.post("/api/push/subscribe")
def push_subscribe():
    if not _signed_in():
        abort(401)
    subscription = request.get_json(silent=True) or {}
    if not subscription.get("endpoint", "").startswith("https://") or "keys" not in subscription:
        return jsonify({"error": "Invalid subscription"}), 400
    save_subscription(subscription)
    return jsonify({"success": True})


@status_bp.post("/api/push/unsubscribe")
def push_unsubscribe():
    if not _signed_in():
        abort(401)
    endpoint = (request.get_json(silent=True) or {}).get("endpoint")
    if endpoint:
        remove_subscription(endpoint)
    return jsonify({"success": True})


@status_bp.post("/api/push/test")
def push_test():
    if not _signed_in():
        abort(401)
    sent = send_push(
        "🔔 Notifications are on",
        "You'll get water start, stop and alert notifications here.",
        subject=f"https://{request.host}",
        tag="test",
    )
    return jsonify({"sent": sent})
