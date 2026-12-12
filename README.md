# Study Not Stuffy

A desk CO2 monitor for students who study for hours in a closed room. An ESP32 reads a Sensirion
SCD41 every 5 seconds, shows the level on three LEDs and an OLED, sounds a buzzer and sends a phone
push when the room gets stuffy, and uploads every reading, signed by an ATECC608A secure element,
over verified TLS to Firebase Realtime Database. A browser dashboard checks every signature.

CS147 (Internet of Things), Fall 2026, Group 12: Jonathan Pan, Yilay Firstenberg, Justin Johnson.

In a 72-hour unattended run (2026-11-30 to 2026-12-03) the device took 51,560 readings and all of
them reached Firebase, with no reboots and no invalid signatures.

<img src="media/device.jpg" width="600" alt="The breadboard: ESP32 on the left, OLED showing 593 ppm GREEN, SparkFun ATECC608A in red, SCD41 on the right, three status LEDs, buzzer and two buttons along the top">

*The device during the demo. Left to right along the bottom: ESP32, OLED, ATECC608A (red board),
SCD41. Buzzer, buttons and LEDs along the top. The servo, potentiometer and extra sensor modules belong to the
class lab kit and are not used by this project.*

<img src="media/dashboard-live.png" width="600" alt="Live dashboard: alert banner, CO2 at 1378 ppm and RED, signature verified, 15-minute chart falling, forecast below RED in about 8 minutes">

*Live view during the 72-hour run (2026-12-02 08:21). The alert is on; CO2 is falling after peaking
at 1,784 ppm, and the forecast says it will be below RED in about 8 minutes. The badge shows the
reading's ATECC608A signature was verified in the browser.*

## Highlights

- **Signed at the source.** Each reading is signed with an ECDSA P-256 key that lives inside an
  ATECC608A secure element and cannot be read out. The dashboard verifies every signature in the
  browser with WebCrypto, so a reading edited in the database shows up as FAILED.
- **No secrets in the firmware.** Wi-Fi and cloud credentials are typed into a serial console,
  confirmed with a physical button press, and stored in NVS. The source and the repository hold none.
- **Verified TLS everywhere.** Every connection checks the server against pinned root certificates.
- **Least-privilege cloud.** The device signs in as its own Firebase user. Database rules accept
  writes only from that user, check every field, and stamp a server time the device cannot fake.
- **Built to keep running.** A timer-driven main loop, a task watchdog, Wi-Fi reconnect with
  backoff, and a 2-hour RAM buffer with automatic backfill. In the 72-hour run, 121 upload timeouts
  lost 0 readings.

## How it works

```mermaid
flowchart LR
  SCD["SCD41 CO2 sensor"] -- "I2C" --> ESP["ESP32<br/>classify, buffer, sign"]
  ATECC["ATECC608A"] <-- "I2C: sign" --> ESP
  ESP --> LOCAL["LEDs, OLED, buzzer, 2 buttons"]
  ESP -- "Wi-Fi, verified TLS" --> AUTH["Firebase Auth<br/>device user"]
  ESP -- "Wi-Fi, verified TLS<br/>one PATCH per reading" --> RTDB[("Firebase Realtime Database")]
  ESP -- "Wi-Fi, verified TLS" --> NTFY["ntfy.sh"] --> PHONE["Phone (ntfy app)"]
  RTDB --> DASH["dashboard.html<br/>verifies signatures"]
```

| Status | CO2 | Device shows |
|---|---|---|
| GREEN | below 800 ppm | green LED |
| YELLOW | 800 to 1200 ppm | yellow LED |
| RED | above 1200 ppm | red LED; after 3 RED readings in a row (about 15 s) the buzzer sounds and a phone push is sent |

| GREEN | YELLOW | RED |
|---|---|---|
| <img src="media/state-green.jpg" alt="OLED shows 593 ppm GREEN, green LED on"> | <img src="media/state-yellow.jpg" alt="OLED shows 1117 ppm YELLOW, yellow LED on"> | <img src="media/state-red.jpg" alt="OLED shows 1295 ppm RED, red LED on"> |

**Alerts.** On demo day (2026-12-04) we breathed on the sensor to push CO2 past 1,200 ppm. After
three RED readings the buzzer sounded (three short beeps every 5 s) and the phone got a "CO2 high"
push; once CO2 fell back below RED, a "back to normal" push followed.

| The board in RED during the demo (silent clip) | ntfy pushes on the phone |
|---|---|
| <img src="media/demo-red.gif" width="480" alt="Animated: the board in RED, red LED lit, OLED counting about 1,350 ppm"> | <img src="media/phone-alerts.png" width="300" alt="ntfy notifications: CO2 high at 3183 ppm (11:29), back to normal at 832 ppm (11:31), CO2 high at 2608 ppm (11:45), back to normal at 1093 ppm (11:47)"> |

<img src="media/oled-forecast.jpg" width="260" align="right" alt="OLED forecast screen: CO2 801 ppm, rate +9.6 ppm/min, RED in about 42 min">

**Button 2 forecast.** Pressing Button 2 fits a trend to the last few minutes of readings and shows
how long until the room reaches RED, or, when CO2 is falling, how long until it is below RED and
back to GREEN. The photo shows 801 ppm rising at 9.6 ppm/min: RED in about 42 minutes.

<br clear="right">

## Dashboard

`ESP32_code/dashboard.html` is a single static page with no server code. The Live tab reads Firebase
directly and checks every signature; the Day and Week tabs read the hourly summary that
`tools/aggregate.py` builds.

| Day view: hourly CO2 and time in each level | Week view: the 72-hour run summary |
|---|---|
| <img src="media/dashboard-day.png" alt="Day view for 2026-12-02: hourly mean CO2 with min-max band, RED from midnight until about 09:00, then mostly GREEN"> | <img src="media/dashboard-week.png" alt="Week view: 72 h run card with 51,560 of 51,560 received, 0 reboots, uptime 71 h 59 min, and daily CO2 charts"> |

These screenshots replay data recorded during the 72-hour run, served from a saved copy because
the board has since been returned. The numbers and signatures are the real ones.

## Embedded design

- **One cooperative loop on timers.** The sensor read, display, buttons, buzzer pattern, Wi-Fi,
  login refresh and upload all run from `loop()` on `millis()` timers, with no `delay()` waits. The
  only blocking step is a network call, and each one has a timeout (8 s for the upload). Timer
  comparisons use the signed difference `(int32_t)(deadline - millis())`, so they keep working when
  `millis()` wraps after 49.7 days.
- **Watchdog and reset reasons.** A 60 s task watchdog reboots the board if the loop hangs. The
  next boot logs the reset reason (for example `TASK_WDT`) as an event, so a crash is visible on the
  dashboard instead of silent.
- **Wi-Fi recovery without stalling.** Reconnects are non-blocking, with a 15 s attempt timeout and
  2, 5 and 10 s backoff. Readings keep being taken and shown on the device while offline.
- **Store and forward.** Readings go into a RAM ring buffer of 1,440 entries (2 hours). Each upload
  sends the newest reading plus up to 20 older ones, so a backlog drains without one huge request.
  If the buffer fills, the oldest reading is dropped and a `buffer_overflow` event is logged.
- **One request per reading.** A single HTTPS PATCH writes the latest reading, its history entry
  and any pending events together, over one TLS connection that is kept open and reused.
- **Gap-proof keys.** A boot counter in NVS plus a per-boot sequence number gives every reading a
  key like `b0027-s000123`. A missing sequence number is a lost reading; a repeated one is a replay.
- **Shared I2C bus.** The SCD41 (0x62) and the ATECC608A (0x60) share one bus at 100 kHz. If the
  secure element fails, the device keeps uploading, marks readings `sig_err`, and does not fake a
  signature.
- **Measured on the device.** The firmware times its own uploads (`tx_ms`; median 0.18 s) and
  sends uptime and Wi-Fi signal with each reading, plus free memory with the newest one.

## Repository layout

| Path | What it is |
|---|---|
| `ESP32_code/` | PlatformIO project for the ESP32 |
| `ESP32_code/src/main.cpp` | Main loop: read the sensor, classify, buffer, sign, upload |
| `ESP32_code/include/` | Modules: `uplink.h` (TLS, PATCH), `firebase_auth.h` (device login), `provision.h` (NVS credentials, serial console), `alerts.h` (LEDs, buzzer, push), `signing.h` (ATECC608A), `readings.h` (RAM buffer), `events.h`, `wifi_mgr.h`, `watchdog.h`, `devclock.h`, `iot_pins.h` (pin map), `iot_ca_certs.h` (root certificates) |
| `ESP32_code/dashboard.html` | Static dashboard: live CO2, verified badge, chart, health, events, day and week views |
| `ESP32_code/README.md` | Firmware details: serial commands, alerts, signed readings, Firebase setup, data fields |
| `firebase/database.rules.json` | Realtime Database rules: device-only writes, validated fields, public reads |
| `tools/verify_signatures.py` | Checks the signature on every stored reading of one boot |
| `tools/aggregate.py` | Builds `ESP32_code/hourly.json` (hourly and daily summaries) for the dashboard's day and week views |

## Hardware

| Component | Qty |
|---|---|
| ESP32 DevKit V1 (ESP32-WROOM-32) | 1 |
| Sensirion SCD41 CO2, temperature and humidity breakout (I2C) | 1 |
| SparkFun ATECC608A cryptographic co-processor breakout (Qwiic, I2C) | 1 |
| SSD1306 128x64 OLED display, SPI | 1 |
| LEDs: red, yellow, green, each with a series resistor | 3 |
| Passive buzzer | 1 |
| Push buttons | 2 |
| Breadboard, jumper wires, Qwiic cable | as needed |
| USB cable and a 5 V USB supply (wall adapter or powered hub) | 1 |

Measured draw is 0.3 to 0.6 W from USB. Do not run it from a power bank with automatic low-load
shut-off: ours cut power after about 6 minutes.

## Wiring

All parts run from the ESP32's 3.3 V pin and share its GND. Pin numbers are GPIO numbers, as in
`ESP32_code/include/iot_pins.h`.

| Part | Part pin | ESP32 GPIO |
|---|---|---|
| SCD41 | SDA / SCL | 21 / 22 (I2C, address 0x62) |
| ATECC608A (Qwiic) | SDA / SCL | 21 / 22 (same I2C bus, address 0x60; keep the bus at 100 kHz) |
| SSD1306 OLED (SPI) | SCK / MOSI / CS / DC / RST | 18 / 23 / 5 / 16 / 17 |
| Red LED (through its resistor to GND) | anode | 2 |
| Yellow LED (through its resistor to GND) | anode | 4 |
| Green LED (through its resistor to GND) | anode | 15 |
| Passive buzzer (other leg to GND) | + | 27 |
| Button 1: snooze, and confirm risky serial commands (other leg to GND) | - | 32 (internal pull-up) |
| Button 2: show the CO2 forecast on the OLED (other leg to GND) | - | 33 (internal pull-up) |

## Software you need

- [PlatformIO](https://platformio.org/): the VS Code extension, or its command line. The VS Code
  extension does not put `pio` on your shell's path; use **PlatformIO: New Terminal** in VS Code, or
  `export PATH="$HOME/.platformio/penv/bin:$PATH"`.
- Python 3 for the tools, plus `python3 -m pip install cryptography` for `verify_signatures.py`.
  On macOS with the python.org installer, run its `Install Certificates.command` first, or the tools
  fail with `CERTIFICATE_VERIFY_FAILED`.
- The ntfy app on your phone, if you want push alerts.

## Rebuild it

### 1. Firebase

Create a Firebase project with a Realtime Database, then follow the **Firebase setup** section in
[`ESP32_code/README.md`](ESP32_code/README.md). In short: enable Email/Password sign-in, add one user
for the device, turn off public sign-up, and publish `firebase/database.rules.json` with the UID in
its `.write` rule replaced by your device user's UID.

To point the dashboard and tools at your database, change the host in three places:
- `FIREBASE_HOST` near the top of the script in `ESP32_code/dashboard.html`
- `BASE` in `tools/aggregate.py`
- the `--host` argument you pass to `tools/verify_signatures.py`

The firmware gets the host from the board's stored settings (step 3), not from the code.

### 2. Build and flash

```sh
cd ESP32_code
pio run -t upload
```

The libraries in `platformio.ini` (Sensirion SCD4x, Adafruit SSD1306, ArduinoJson, SparkFun
ATECCX08a) are downloaded on the first build.

### 3. Provision the credentials (stored in the board, never in the code)

```sh
pio device monitor -b 115200
```

Type `PROVISION`, press **Button 1** within 10 s, and answer the seven prompts: `wifi_ssid`,
`wifi_pass` (2.4 GHz network), `fb_host` (`https://...`, no trailing slash), `api_key` (Firebase web
API key), `dev_email` and `dev_pass` (the device user), and `ntfy_topic` (a long random name, or
`-` for no phone push). Nothing you type is echoed. The board saves them in NVS and reboots.

You should then see a line like this every 5 seconds:

```
[PATCH] HTTP 200 | b0001-s000012 | +0 backfilled, 0 events | 180 ms | CO2: 620 ppm
```

`STATUS` shows the stored settings (passwords only as "set"), Wi-Fi, the clock, memory and signing.
The full command list is in `ESP32_code/README.md`.

### 4. Dashboard

The page must be served over HTTP; opening the file directly does not work.

```sh
cd ESP32_code && python3 -m http.server 8000
# in a second terminal, from the repo root, for the day and week views:
python3 tools/aggregate.py --watch 5
```

Open http://localhost:8000/dashboard.html. The Live tab reads Firebase directly. The Day and Week
tabs read `hourly.json`, which `aggregate.py` rewrites every 5 minutes.

### 5. Check the signatures

```sh
python3 tools/verify_signatures.py --host https://YOUR-DB.firebaseio.com --boot N
python3 tools/verify_signatures.py --host https://YOUR-DB.firebaseio.com --boot N --tamper bNNNN-sNNNNNN
```

`N` is the boot number from `STATUS`. Every entry should print OK; with `--tamper`, the edited entry
must FAIL. Compare the printed key fingerprint with the one the board prints at boot.

## Security

### How a reading is protected, end to end

```mermaid
flowchart LR
  R["Reading<br/>co2, temp, hum, status"] --> C["Canonical text<br/>device_id|boot|seq|co2|temp|hum|status|dev_ts"]
  C --> H["SHA-256<br/>on the ESP32"]
  H --> S["ATECC608A signs<br/>P-256 key in slot 0"]
  S --> U["One PATCH over verified TLS<br/>as the device user"]
  U --> DB[("Rules: writer UID, field checks,<br/>server_ts === now")]
  DB --> V["Dashboard verifies<br/>with WebCrypto"]
```

1. The ESP32 builds a fixed text from the reading: `device_id|boot|seq|co2|temp|hum|status|dev_ts`.
2. It hashes the text with SHA-256 and asks the ATECC608A to sign the hash. The private key sits in
   a locked slot of the chip and never leaves it, not even to our own firmware.
3. The reading, the text and the 64-byte signature go up in one PATCH over TLS, signed in as the
   device's own Firebase user.
4. The database rules accept the write only from that user's UID, check every field and its type,
   and require `server_ts` to equal the server's clock, so a timestamp cannot be backdated.
5. The dashboard fetches the device's public key, rebuilds the text from the stored fields and
   verifies each signature with WebCrypto. Each reading shows as verified, FAILED, or unsigned
   (`sig_err`, when the chip did not answer).
6. `tools/verify_signatures.py` repeats the check offline. With `--tamper` it edits one stored
   reading in memory and shows that reading fails while the rest pass.

The device publishes its own public key, so trust starts at first use: compare the fingerprint the
board prints at boot with the one the dashboard shows.

### Other protections

- **Credentials never touch the code.** `PROVISION` on the serial console asks for the Wi-Fi and
  cloud credentials, does not echo them, and saves them in NVS. `*secrets.h` is ignored by Git and
  nothing in the firmware reads it.
- **Physical confirmation for risky commands.** `PROVISION`, `FORGET` and `CA WRONG` do nothing
  unless Button 1 is pressed within 10 s, so a program on a plugged-in laptop cannot run them alone.
- **Pinned roots, checked every time.** Firebase Auth and the database are checked against the
  Google Trust Services roots, and ntfy against its own root, all in `iot_ca_certs.h`. `CA WRONG`
  swaps in a wrong root to show the upload failing with an X509 error; `CA GOOD` restores it.
- **Short-lived tokens.** The device's login token lasts one hour and is refreshed on time; if a
  refresh is refused, the device signs in again.
- **Hands off the hardware's one-way switches.** The firmware only reads the ATECC608A and asks it
  to sign; it never writes its configuration or locks it. No eFuses are burned, so flash encryption
  and secure boot are off (lab boards must be returned unchanged).

### Threat model (STRIDE)

| Threat | Example | Mitigation, or why we accept it |
|---|---|---|
| Spoofing | Someone who finds the database URL writes fake readings | Writes need the device's login and the rules allow only its UID; public sign-up is off. Fake readings also fail the signature check |
| Tampering | A hostile hotspot alters an upload, or someone edits a stored reading | Verified TLS; signatures over the exact text, so one changed value fails (tested with `--tamper`) |
| Repudiation | No proof a reading came from our board, or when | Key that cannot leave the chip; `b<boot>-s<seq>` keys expose gaps and replays; server timestamps; boots, upload failures and logins logged as events |
| Information disclosure | (1) Anyone can read the CO2 history, which shows when the room is occupied. (2) A flash dump reveals the stored passwords | (1) Accepted for a class project; next step is a viewer login. (2) Accepted: flash encryption needs eFuses. The device user can be disabled in Firebase |
| Denial of service | Wi-Fi or Firebase stops answering | 2-hour buffer with backfill, watchdog, reconnect with backoff. Accepted: an outage over 2 hours, or a power cut, loses buffered readings |
| Elevation of privilege | A program on a plugged-in laptop wipes credentials or swaps the certificate | Button 1 confirmation. Accepted: anyone holding the board can reflash it, because secure boot needs eFuses |

### Known limits

- NVS is not encrypted, so anyone with the board and a USB cable can read the stored passwords.
- The database is public-read.
- The 2-hour reading buffer is in RAM and is lost on a power cut.
- The alert has no dead band at 1200 ppm, so it can switch on and off when CO2 hovers there.
- Signing failures mark the reading `sig_err` but are not yet logged as events.

Before giving the board back or away: `FORGET` plus Button 1, or erase the whole flash with
`pio run -t erase`, then disable the device user in Firebase.

## 72-hour reliability run

Run from 2026-11-30 21:23 to 2026-12-03 21:23 PST, at home on 2.4 GHz Wi-Fi and USB power, one
reading every 5 s.

| Measure | Result |
|---|---|
| Uptime | 259,193 s (71 h 59 min 53 s) at the end of the window; 0 reboots. It kept running to 82.5 h |
| Readings delivered | 51,560 of 51,560 (100%), counted from gaps in `seq` |
| Arrived late | 285, after upload timeouts, filled in automatically from the buffer |
| Upload timeouts | 121 episodes, longest 175 s; 0 readings lost |
| Delay from measurement to storage | median 0.28 s, 99th percentile 4.0 s, max 182.9 s |
| Signatures | 51,078 verified, 0 invalid, 482 unsigned during one 40-minute signing stall |
| Power | 0.3 to 0.6 W measured at the USB port |
