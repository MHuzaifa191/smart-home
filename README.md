# Smart Home Water Monitor

An ESP32-S3 watches the water supply line with a flow sensor. When water arrives it switches the pump on through a Tuya smart switch, and when the supply stops it switches the pump off again. Along the way it sends phone notifications, keeps a history of every water session and shows everything on a dashboard you can install on your phone as an app.

```
 YF-S201 flow sensor
        │ pulses
        ▼
 ┌──────────────┐  water started / stopped,   ┌────────────────────┐   switch_1 on/off   ┌──────────────┐
 │  ESP32-S3    │  heartbeat every minute     │  Flask backend     │ ──────────────────▶ │ Tuya switch  │
 │  firmware    │ ──────────────────────────▶ │  (Vercel)          │                     │ (pump)       │
 └──────────────┘                             └────────────────────┘                     └──────────────┘
   │        ▲                                     │            │
   │ ntfy   │ "status" / "ping"                   │ history    │ web push
   ▼        │                                     ▼            ▼
 ┌──────────────┐                             ┌──────────┐  ┌────────────────────┐
 │ ntfy app     │                             │ Upstash  │  │ Dashboard app      │
 │ (phone)      │                             │ Redis    │  │ (phone / browser)  │
 └──────────────┘                             └──────────┘  └────────────────────┘
```

## Features

### Water detection

- Counts pulses from a YF-S201 flow sensor (450 pulses per litre) and works out the flow rate every second.
- **Start is confirmed** only after 60 seconds of steady flow (at least ~1.3 L/min), so a quick tap or a burst of air doesn't switch the pump.
- **Stop is confirmed** only after 5 minutes without flow, so short interruptions don't switch the pump off.
- **Pauses** inside a session are tracked. Flow has to come back for 5 seconds before a pause counts as over, and pauses shorter than 15 seconds are left out of the summary.
- Electrical noise is filtered out by ignoring pulses less than 1 ms apart.
- **Long-run alert:** if water keeps running for an hour (an overflowing tank or a leak), it sends one alert.
- At the end of each session the board reports the duration, total litres, average flow, and the number and total length of pauses.

### Pump control

- On a confirmed start the backend switches the Tuya device's `switch_1` **on**. On a confirmed stop it switches it **off**.
- The switch always comes first: saving history or sending a notification can fail without ever stopping the pump being switched.
- If the board resends an event (for example after a Wi-Fi drop), the pump command runs again. The history and notifications ignore the repeat.

### Notifications

There are two independent ways to get notified, and you can use either or both.

**ntfy** (sent by the board and the backend):
- Water started, with the flow rate.
- Water stopped, with the session summary.
- The one-hour long-run alert.
- A boot message showing the firmware version, Wi-Fi network, signal strength, IP and reset reason.
- A tappable **Status** button on these messages, which asks the board for a live status report.
- A separate debug topic for detailed progress messages (start/stop confirmation progress, Wi-Fi switches, errors).

**Web push** (from the dashboard app):
- Water started, water stopped and the long-run alert, sent to every phone that turned notifications on.
- Each new notification replaces the previous one of the same kind, so "stopped" replaces "started".
- There are deliberately **no outage notifications**. Outages are only recorded on the dashboard.

### Remote commands

The board keeps a connection open to a private ntfy command topic and answers:

| Command | Reply |
|---|---|
| `status` | A live report: water state, current session, Wi-Fi network and signal, uptime, Wi-Fi drops, queued messages, free memory, firmware |
| `ping` | `🏓 Pong` with the uptime |

Send a command by tapping **Status** on a notification, by publishing to the command topic from the ntfy app, or with:

```powershell
curl.exe -d status https://ntfy.sh/<your-command-topic>
```

Commands older than 2 minutes, such as ones sent while the board was offline, are ignored.

### Reliability

- **Wi-Fi fallback:** list several networks in order of preference. If a connection attempt doesn't succeed within 15 seconds, the board scans and joins the most preferred network it can see. While it's on a fallback network, it looks for a better one every 5 minutes and switches back once one is at -80 dBm or stronger.
- **Outbox:** important messages (water events and alerts) wait in a 12-message outbox and are retried with increasing delays for as long as Wi-Fi is down, so no session is lost. Timestamps are corrected when a delayed event finally arrives.
- **Non-blocking:** Wi-Fi reconnects, retries and network calls never freeze flow counting.
- The board logs Wi-Fi drops with their reason and keeps an activity log that rides along with the next heartbeat.

### Status dashboard

The page is at `/status` and protected by an access key.

- **Header:** whether the board is online or offline, time since the last heartbeat, and the current Wi-Fi network, flagged when it's a fallback.
- **Now card:** water flowing (with litres so far and how long it's been running), or when water last ran and how much was used.
- **Usage tiles:** litres in the last 24 hours, 7 days and 30 days, each compared with the period before it, plus the daily average.
- **14-day chart:** daily totals in your phone's time zone. Tap a bar to see that day's total and session count.
- **Water sessions:** every session with its start time, litres, duration, average flow and pauses, 25 per page.
- **Activity:** a log of water events, pauses, Wi-Fi changes, outages, restarts, alerts, errors and commands, with filters.
- **Device:** Wi-Fi network and channel, signal bars, uptime, last restart reason, Wi-Fi drops, command listener state, queued messages, free memory, IP and firmware version.
- **Outages:** each time heartbeats stopped for more than 2½ minutes, how long it lasted, and whether the board rebooted or just lost its connection.
- Refreshes itself every 30 seconds while you're at the top of the page.
- Follows the phone's light or dark mode, works with screen readers, and fits phone screens.

### Installable app

- Install the dashboard to your home screen and it opens like a regular app.
  - **Android (Chrome):** tap **Install app** on the dashboard, or use Chrome's menu → Install.
  - **iPhone (iOS 16.4 or later):** Share → Add to Home Screen, then open it from the home screen.
- Turn on notifications in the app's **Notifications** card, then tap **Send test** to check them.
- With no connection, the app shows the last saved copy of the dashboard and says how old it is.

### Remote maintenance

- **Over-the-air updates:** upload new firmware over Wi-Fi from the same network. The board shows up as `water-monitor` and needs the OTA password.
- **Live logs over Telnet:** connect to the board's IP on port 23 to watch its log. Only one client can connect at a time, and the connection is read-only.
- Each release bumps `FW_VERSION`, so the boot message confirms which firmware is running.

## Hardware

| Part | Notes |
|---|---|
| ESP32-S3 board | Select **ESP32S3 Dev Module** (`esp32:esp32:esp32s3`) when building |
| YF-S201 flow sensor | Signal wire on **GPIO 4** |
| Tuya smart switch | Controls the pump through its `switch_1` code |

The ESP32 only connects to **2.4 GHz** Wi-Fi.

## Repository layout

```
app.py                     Flask app; serves public/ at the site root
config.py                  Settings read from environment variables
routes/water.py            POST /api/event: water events and heartbeats from the board
routes/status.py           Dashboard, sign-in, app manifest, push subscription endpoints
services/monitor_service.py  History, sessions, outages and totals in Redis
services/push_service.py   Web push to subscribed phones
services/redis_service.py  Upstash Redis REST client
services/tuya_service.py   Pump switch control
services/ntfy_service.py   ntfy messages from the backend
templates/                 Dashboard and sign-in pages
public/                    App icons and the service worker (sw.js)
sketch/sketch.ino          ESP32 firmware
sketch/secrets.h.example   Template for the firmware's private settings
```

## Setup

### 1. Backend on Vercel

The backend is a Flask app that Vercel deploys from this repository with no extra configuration. Add the Upstash Redis integration from the Vercel Marketplace; it fills in the `KV_*` variables for you.

Set these environment variables in Vercel (Settings → Environment Variables, enabled for **Production**), then redeploy:

| Variable | What it is |
|---|---|
| `TUYA_ACCESS_ID` | Tuya cloud project access ID |
| `TUYA_ACCESS_SECRET` | Tuya cloud project access secret |
| `TUYA_DEVICE_ID` | ID of the pump's smart switch |
| `PASSWORD` | Shared password the board sends with every event (same as `API_PASSWORD` in `secrets.h`) |
| `NTFY_TOPIC` | ntfy topic for the backend's messages |
| `KV_REST_API_URL`, `KV_REST_API_TOKEN` | Upstash Redis, added by the integration |
| `STATUS_KEY` | Access key for the dashboard: a long random string |
| `VAPID_PUBLIC_KEY`, `VAPID_PRIVATE_KEY` | Keys for web push notifications (see below) |

The Tuya API region is set in `config.py` (`openapi.tuyaeu.com` for Europe). Change it if your Tuya project is in another region.

**Generating the push keys.** Run this once and copy the two printed values into Vercel:

```powershell
python -c "from cryptography.hazmat.primitives.asymmetric import ec; from cryptography.hazmat.primitives import serialization as s; import base64; k=ec.generate_private_key(ec.SECP256R1()); b=lambda x: base64.urlsafe_b64encode(x).rstrip(b'=').decode(); print('VAPID_PUBLIC_KEY=' + b(k.public_key().public_bytes(s.Encoding.X962, s.PublicFormat.UncompressedPoint))); print('VAPID_PRIVATE_KEY=' + b(k.private_numbers().private_value.to_bytes(32, 'big')))"
```

If the push keys are missing, the dashboard still works and simply hides the notifications card.

**Running locally:** put the same variables in a `.env` file (it's gitignored), then:

```powershell
pip install -r requirements.txt
```

```powershell
python app.py
```

### 2. Firmware

1. Copy `sketch/secrets.h.example` to `sketch/secrets.h` and fill it in. That file is gitignored.
   - `WIFI_NETWORKS`: your networks, most preferred first
   - `API_URL`: `https://<your-vercel-domain>/api/event`
   - `API_PASSWORD`: the same value as `PASSWORD` in Vercel
   - `NTFY_URL`, `DEBUG_NTFY_URL`, `NTFY_CMD_URL`: three ntfy topics. Anyone who knows a topic name can read it, so use long random names.
   - `OTA_PASSWORD`: the password for over-the-air updates
2. Install the **esp32** boards package (by Espressif) in the Arduino IDE.
3. Select **ESP32S3 Dev Module** and upload over USB.

With `arduino-cli`, replace `COM6` with your board's port:

```powershell
arduino-cli compile --upload -p COM6 --fqbn esp32:esp32:esp32s3 sketch
```

Later updates can go over Wi-Fi. Pick the `water-monitor` network port in the IDE, or with `arduino-cli`, using the board's IP:

```powershell
arduino-cli upload -p <board-ip> --protocol network --fqbn esp32:esp32:esp32s3 --upload-field password=<your-ota-password> sketch
```

After an upload, the boot message in ntfy confirms the new version.

### 3. Phone

1. Open `https://<your-vercel-domain>/status` and enter your `STATUS_KEY`. Each device signs in once and stays signed in for a year.
   - Opening `/status?key=<your key>` signs in directly and then removes the key from the address bar.
   - On iPhone, the installed app has its own sign-in, so enter the key once more inside it.
2. Install the app and turn on notifications as described under [Installable app](#installable-app).
3. Install the **ntfy** app and subscribe to your `NTFY_URL` topic (and the debug topic if you want the details).

## How the board talks to the backend

Everything goes to `POST /api/event` as JSON with the shared `password`.

| `event` | When | Main fields |
|---|---|---|
| `water_started` | Start confirmed | `start_lpm`, `start_uptime_s` |
| `water_stopped` | Stop confirmed | `total_liters`, `duration_seconds`, `paused_seconds`, `pause_count`, `start_uptime_s`, `end_uptime_s` |
| `heartbeat` | Every minute | firmware, uptime, Wi-Fi network and signal, flowing state and current session, queued messages, memory, reset reason, and the activity log since the last heartbeat |

Every message carries the board's uptime when it was sent. The backend uses it to place delayed events at the time they actually happened. Water events also carry a unique `event_id`, so a resent event is only recorded once.

Other endpoints:

| Endpoint | Purpose |
|---|---|
| `GET /status` | The dashboard, or the sign-in page |
| `POST /status` | Sign in with the access key |
| `GET /manifest.webmanifest` | App manifest for installing the dashboard |
| `POST /api/push/subscribe`, `/api/push/unsubscribe` | Turn notifications on or off for a phone (signed-in only) |
| `POST /api/push/test` | Send a test notification (signed-in only) |

## Data and retention

History is stored in Upstash Redis, which keeps it on disk across restarts and redeploys. To keep it small, only the newest records are kept:

| Data | Kept |
|---|---|
| Water sessions | Newest 2,000 (about 2 years at a few sessions a day) |
| Activity log | Newest 500 entries |
| Outages | Newest 20 |
| Board status | Latest heartbeat only |
| Phones with notifications | Until the phone turns them off or uninstalls the app |
| Resent-event markers | 7 days |

All of this together is well under 1 MB. In the Upstash console, leave **eviction** off so nothing is deleted when the database fills up.

## Security

- Every private value lives in `.env`, `sketch/secrets.h` or Vercel, never in the repository.
- The board signs every event with the shared password. Requests with the wrong password are rejected.
- The dashboard needs the access key. After signing in, the browser keeps a cookie derived from the key, not the key itself. The cookie is HttpOnly, Secure and SameSite=Lax.
- Without a valid sign-in, the dashboard shows only the sign-in form, and the notification endpoints refuse requests.
- The dashboard is read-only. It can't switch the pump or send commands to the board.
- **Sharing:** anyone with the access key can view the dashboard and turn on notifications. To remove access, change `STATUS_KEY` in Vercel and redeploy. That signs everyone out, and you'll need to sign in again. To stop notifications reaching the removed phones, delete the `monitor:push_subscriptions` key in Upstash, then re-enable notifications on the phones you're keeping.

## Troubleshooting

| Problem | Fix |
|---|---|
| Upload fails with `This chip is ESP32-S3, not ESP32` | Select **ESP32S3 Dev Module** (`esp32:esp32:esp32s3`) |
| Arduino IDE network upload fails with `invalid int value: '{upload.port.properties.port}'` | Upload with the `arduino-cli upload --protocol network` command above |
| Board never connects to a network | The ESP32 only supports 2.4 GHz. Check that network's name and password in `secrets.h` |
| Board stays on a fallback network | The preferred network isn't visible at -80 dBm or stronger. Move the board or the router closer |
| Dashboard says "No heartbeat received yet" | The board isn't running firmware v1.3.0 or later, or can't reach the backend |
| No notifications card on the dashboard | Add `VAPID_PUBLIC_KEY` and `VAPID_PRIVATE_KEY` in Vercel for Production and redeploy |
| No notifications on iPhone | Notifications only work in the app added to the home screen, on iOS 16.4 or later |
