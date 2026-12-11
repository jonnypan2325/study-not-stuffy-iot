# Study Not Stuffy

A desk CO2 monitor for students who study for hours in a closed room. An ESP32 reads a Sensirion
SCD41 every 5 seconds, shows the level on three LEDs and an OLED, sounds a buzzer and sends a phone
push when the room gets stuffy, and uploads every reading, signed by an ATECC608A secure element,
over verified TLS to Firebase Realtime Database. A browser dashboard checks every signature.

CS147 (Internet of Things), Fall 2026, Group 12: Jonathan Pan, Yilay Firstenberg, Justin Johnson.

In a 72-hour unattended run (2026-11-30 to 2026-12-03) the device took 51,560 readings and all of
them reached Firebase, with no reboots and no invalid signatures.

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

## Security notes

- Credentials never go in the source. `*secrets.h` is ignored by Git; nothing in the firmware reads it.
- TLS is verified against the root certificates in `iot_ca_certs.h` (Google Trust Services for
  Firebase, plus the ntfy root). `CA WRONG` on the serial console shows the upload failing with an
  X509 error; `CA GOOD` restores it.
- The firmware only reads the ATECC608A and asks it to sign. It never writes the chip's
  configuration or locks it. No eFuses are burned: flash encryption and secure boot are off.
- Known limits: NVS is not encrypted, so anyone with the board and a USB cable can read the stored
  passwords; the database is public-read; the 2-hour reading buffer is in RAM and is lost on a power
  cut; the alert has no dead band at 1200 ppm.
- Before giving the board back or away: `FORGET` plus Button 1, or erase the whole flash with
  `pio run -t erase`, then disable the device user in Firebase.
