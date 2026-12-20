import hashlib
import json

from pywebpush import WebPushException, webpush

from config import VAPID_PRIVATE_KEY, VAPID_PUBLIC_KEY
from services.redis_service import pipeline

# Hash of endpoint -> subscription JSON, one per phone/browser
SUBSCRIPTIONS = "monitor:push_subscriptions"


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

    sent, gone = 0, []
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
            )
            sent += 1
        except WebPushException as e:
            status = e.response.status_code if e.response is not None else None
            # 404/410: the browser unsubscribed or the app was uninstalled
            if status in (404, 410):
                gone.append(subscription["endpoint"])
            else:
                print(f"Push failed ({status}): {e}")

    if gone:
        pipeline(*[["HDEL", SUBSCRIPTIONS, _field(endpoint)] for endpoint in gone])
    return sent
