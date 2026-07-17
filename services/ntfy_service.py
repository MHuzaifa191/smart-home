import requests

from config import NTFY_TOPIC


def send_notification(message: str):
    requests.post(
        f"https://ntfy.sh/{NTFY_TOPIC}",
        data=message.encode("utf-8"),
    )