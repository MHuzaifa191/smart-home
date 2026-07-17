import os
from dotenv import load_dotenv

load_dotenv()

TUYA_API_ENDPOINT = "https://openapi.tuyaeu.com"

TUYA_ACCESS_ID = os.getenv("TUYA_ACCESS_ID")
TUYA_ACCESS_SECRET = os.getenv("TUYA_ACCESS_SECRET")
TUYA_DEVICE_ID = os.getenv("TUYA_DEVICE_ID")

NTFY_TOPIC = os.getenv("NTFY_TOPIC")
PASSWORD = os.getenv("PASSWORD")