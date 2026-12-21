import hashlib
import json
import time

from pywebpush import WebPushException, webpush

from config import VAPID_PRIVATE_KEY, VAPID_PUBLIC_KEY
from services.redis_service import pipeline

# Hash of endpoint -> subscription JSON, one per phone/browser
SUBSCRIPTIONS = "monitor:push_subscriptions"
# The last few notifications sent and how many devices accepted them, so a
# missing notification can be traced (shown in the app's notifications card)
PUSH_LOG = "monitor:push_log"
MAX_PUSH_LOG = 20


def _field(endpoint: str) -> str:
    return hashlib.sha256(endpoint.encode()).hexdigest()[:32]


def push_enabled() -> bool:
    return bool(VAPID_PUBLIC_KEY and VAPID_PRIVATE_KEY)


def save_subscription(subscription: dict):
    pipeline(["HSET", SUBSCRIPTIONS, _field(subscription["endpoint"]), json.dumps(subscription)])


def remove_subscription(endpoint: str):
    pipeline(["HDEL", SUBSCRIPTIONS, _field(endpoint)])


def send_push(title: str, body: str, subject: str, tag: str = "water") -> int:
    """Send a notification to every subscribed device. Returns how many got it.

    subject identifies the sender to the push services: an https:// URL
    or mailto: address.
    """
    if not push_enabled():
        return 0

    (subscriptions,) = pipeline(["HVALS", SUBSCRIPTIONS])
    payload = json.dumps({"title": title, "body": body, "tag": tag, "url": "/status"})

    sent, failed, gone = 0, 0, []
    for raw in subscriptions or []:
        subscription = json.loads(raw)
        try:
            webpush(
                subscription_info=subscription,
                data=payload,
                vapid_private_key=VAPID_PRIVATE_KEY,
                vapid_claims={"sub": subject},  # webpush adds to this dict, so a fresh one each time
                ttl=6 * 3600,
                timeout=10,
                # Without this Android holds the message while the phone is
                # idle, sometimes for hours. These are all time-sensitive.
                headers={"Urgency": "high"},
            )
            sent += 1
        except WebPushException as e:
            status = e.response.status_code if e.response is not None else None
            # 404/410: the browser unsubscribed or the app was uninstalled
            if status in (404, 410):
                gone.append(subscription["endpoint"])
            else:
                failed += 1
                print(f"Push failed ({status}): {e}")
        except Exception as e:
            # A bad key or a network error: count it and try the next device
            failed += 1
            print(f"Push failed: {e!r}")

    log = {"time": time.time(), "title": title, "body": body, "sent": sent, "failed": failed, "removed": len(gone)}
    pipeline(
        *[["HDEL", SUBSCRIPTIONS, _field(endpoint)] for endpoint in gone],
        ["LPUSH", PUSH_LOG, json.dumps(log)],
        ["LTRIM", PUSH_LOG, 0, MAX_PUSH_LOG - 1],
    )
    return sent
