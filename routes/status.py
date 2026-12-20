import hmac

from flask import Blueprint, abort, render_template, request

from config import STATUS_KEY
from services.monitor_service import format_duration, get_status, signal_quality

status_bp = Blueprint("status", __name__)

status_bp.add_app_template_filter(format_duration, "duration")
status_bp.add_app_template_filter(signal_quality, "signal")


@status_bp.get("/status")
def status_page():
    key = request.args.get("key", "")

    # 404 rather than 401 so the page doesn't advertise that it exists
    if not STATUS_KEY or not hmac.compare_digest(key, STATUS_KEY):
        abort(404)

    page = request.args.get("page", 1, type=int)
    return render_template("status.html", key=key, **get_status(page))
