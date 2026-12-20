from flask import Blueprint, jsonify, request

from services.monitor_service import record_heartbeat, record_water_event
from services.ntfy_service import send_notification
from services.tuya_service import turn_off, turn_on

from config import PASSWORD

water_bp = Blueprint("water", __name__)


def save_water_event(data):
    # History is a nice-to-have: never let it stop the pump being switched
    try:
        record_water_event(data)
    except Exception as e:
        print(f"Failed to record water event: {e}")


@water_bp.post("/event")
def water_event():
    data = request.get_json()

    event = data.get("event")
    password = data.get("password")

    if password != PASSWORD:
        return jsonify({"error": "Unauthorized"}), 401

    if event == "water_started":
        save_water_event(data)
        send_notification("💧 Water detected.")
        turn_on()

    elif event == "water_stopped":
        save_water_event(data)
        send_notification("🚱 Water stopped.")
        turn_off()

    elif event == "heartbeat":
        record_heartbeat(data)

    else:
        return jsonify({"error": "Unknown event"}), 400

    return jsonify({"success": True})
