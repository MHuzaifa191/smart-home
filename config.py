import os
from dotenv import load_dotenv

load_dotenv()

TUYA_API_ENDPOINT = "https://openapi.tuyaeu.com"

TUYA_ACCESS_ID = os.getenv("TUYA_ACCESS_ID")
TUYA_ACCESS_SECRET = os.getenv("TUYA_ACCESS_SECRET")
TUYA_DEVICE_ID = os.getenv("TUYA_DEVICE_ID")

NTFY_TOPIC = os.getenv("NTFY_TOPIC")
PASSWORD = os.getenv("PASSWORD")

# Upstash Redis (added by the Vercel Marketplace integration)
KV_REST_API_URL = os.getenv("KV_REST_API_URL")
KV_REST_API_TOKEN = os.getenv("KV_REST_API_TOKEN")

# Required in the /status?key=... link
STATUS_KEY = os.getenv("STATUS_KEY")

# Web push for the status app's notifications
VAPID_PUBLIC_KEY = os.getenv("VAPID_PUBLIC_KEY")
VAPID_PRIVATE_KEY = os.getenv("VAPID_PRIVATE_KEY")