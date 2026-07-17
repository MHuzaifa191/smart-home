from flask import Blueprint, jsonify, request

from services.ntfy_service import send_notification
from services.tuya_service import turn_off, turn_on

from config import PASSWORD

water_bp = Blueprint("water", __name__)


@water_bp.post("/event")
def water_event():
    data = request.get_json()

    event = data.get("event")
    password = data.get("password")

    if password != PASSWORD:
        return jsonify({"error": "Unauthorized"}), 401

    if event == "water_started":
        send_notification("💧 Water detected.")
        turn_on()

    elif event == "water_stopped":
        send_notification("🚱 Water stopped.")
        turn_off()

    else:
        return jsonify({"error": "Unknown event"}), 400

    return jsonify({"success": True})