from tuya_connector import TuyaOpenAPI

from config import (
    TUYA_API_ENDPOINT,
    TUYA_ACCESS_ID,
    TUYA_ACCESS_SECRET,
    TUYA_DEVICE_ID,
)

# Connect on first use, so requests that don't touch the switch (heartbeats,
# the status page) don't log in to Tuya every time a new instance starts.
_api = None


def get_api():
    global _api
    if _api is None:
        _api = TuyaOpenAPI(
            TUYA_API_ENDPOINT,
            TUYA_ACCESS_ID,
            TUYA_ACCESS_SECRET,
        )
        _api.connect()
    return _api


def set_switch(state: bool):
    return get_api().post(
        f"/v1.0/devices/{TUYA_DEVICE_ID}/commands",
        {
            "commands": [
                {
                    "code": "switch_1",
                    "value": state,
                }
            ]
        },
    )


def turn_on():
    return set_switch(True)


def turn_off():
    return set_switch(False)
