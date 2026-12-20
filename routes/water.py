from flask import Blueprint, jsonify, request

from services.monitor_service import record_heartbeat, record_water_event
from services.ntfy_service import send_notification
from services.push_service import send_push
from services.tuya_service import turn_off, turn_on

from config import PASSWORD

water_bp = Blueprint("water", __name__)


def notify_app(title, body, tag):
    # Notifications to the status app are a nice-to-have, like the history
    try:
        send_push(title, body, subject=f"https://{request.host}", tag=tag)
    except Exception as e:
        print(f"Failed to send push notification: {e}")


def save_water_event(data, title):
    # History is a nice-to-have: never let it stop the pump being switched
    try:
        text = record_water_event(data)
    except Exception as e:
        print(f"Failed to record water event: {e}")
        return
    if text:  # not a retry of an event we already handled
        notify_app(title, text, tag="water")


@water_bp.post("/event")
def water_event():
    data = request.get_json()

    event = data.get("event")
    password = data.get("password")

    if password != PASSWORD:
        return jsonify({"error": "Unauthorized"}), 401

    if event == "water_started":
        save_water_event(data, "💧 Water started")
        send_notification("💧 Water detected.")
        turn_on()

    elif event == "water_stopped":
        save_water_event(data, "🚱 Water stopped")
        send_notification("🚱 Water stopped.")
        turn_off()

    elif event == "heartbeat":
        for alert in record_heartbeat(data):
            notify_app("⚠️ Water Monitor alert", alert, tag="alert")

    else:
        return jsonify({"error": "Unknown event"}), 400

    return jsonify({"success": True})
