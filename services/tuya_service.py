from tuya_connector import TuyaOpenAPI

from config import (
    TUYA_API_ENDPOINT,
    TUYA_ACCESS_ID,
    TUYA_ACCESS_SECRET,
    TUYA_DEVICE_ID,
)

api = TuyaOpenAPI(
    TUYA_API_ENDPOINT,
    TUYA_ACCESS_ID,
    TUYA_ACCESS_SECRET,
)

api.connect()


def set_switch(state: bool):
    return api.post(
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