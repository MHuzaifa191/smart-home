import requests

from config import KV_REST_API_TOKEN, KV_REST_API_URL


def pipeline(*commands):
    """Run Redis commands in one request via Upstash's REST API.

    Each command is a list like ["SET", "key", "value"]. Returns one result
    per command.
    """
    response = requests.post(
        f"{KV_REST_API_URL}/pipeline",
        json=[[str(part) for part in command] for command in commands],
        headers={"Authorization": f"Bearer {KV_REST_API_TOKEN}"},
        timeout=5,
    )
    response.raise_for_status()

    results = []
    for item in response.json():
        if "error" in item:
            raise RuntimeError(f"Redis error: {item['error']}")
        results.append(item.get("result"))
    return results
