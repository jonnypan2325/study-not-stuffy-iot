# Study Not Stuffy: ESP32 CO2 monitor

Reads an SCD41 every 5 s, shows a CO2 forecast on the OLED (Button 2), and uploads each reading
to Firebase Realtime Database over verified TLS.

## Setup (credentials live in the board's NVS, not in the code)

1. `pio run -t upload`
2. `pio device monitor -b 115200`
3. Type `PROVISION` and press Enter (any time; a board with no stored credentials waits for
   it instead of starting).
4. Press **Button 1** on the device within 10 s to confirm.
5. Answer the prompts (secrets are not echoed): `wifi_ssid`, `wifi_pass`, `fb_host`
   (`https://...`, no trailing slash), `api_key` (the Firebase web API key), `dev_email`,
   `dev_pass` (the device user, see Firebase setup) and `ntfy_topic` (see Alerts; type `-` for
   none). The board prints `Saved. Rebooting.` and restarts.

## Serial commands

| Command | Button 1 confirm | Effect |
|---|---|---|
| `STATUS` | no | ssid, host, password/api_key/dev_pass/ntfy_topic set or missing, dev_email, boot count, uptime, Wi-Fi, CA mode, free heap |
| `FORGET` | yes | erase the stored credentials and reboot (the boot counter is kept) |
| `PROVISION` | yes | re-enter the credentials |
| `CA WRONG` | yes | use a root that cannot verify Google or ntfy (TLS demo); uploads and pushes fail |
| `CA GOOD` | no | back to the real root |

`STATUS` also shows heap_min, time sync and local time, buffered readings, queued events and
the last upload duration.

Commands that can stop data collection need a Button 1 press at the device within 10 s, so
software on a computer attached over USB cannot trigger them on its own.

## Alerts

The LEDs show the newest reading: green below 800 ppm, yellow from 800, red above 1200. The OLED
shows the live reading, Wi-Fi state, buffered count and alert state; Button 2 shows the time-to-red
forecast for 10 s. After 3 red readings in a row (about 15 s) the buzzer gives three short beeps every 5 s until
CO2 leaves red; Button 1 snoozes it for 5 min (cleared when CO2 leaves red).

Phone push: install the ntfy app, subscribe to the topic you gave `PROVISION` as `ntfy_topic`, and
keep that topic private, because anyone who knows it can read or send to it. The device sends one
push when an alert starts (at most every 15 min) and one all-clear when CO2 has stayed out of red
for 3 readings. Live readings in Firebase carry `alert`: `none`, `pending`, `active` or `snoozed`.

## Signed readings

The board's ATECC608A (slot 0, P-256) signs every reading it uploads, live and backfilled. The
signed text is `device_id|boot|seq|co2_ppm|temp_c|humidity_pct|status|dev_ts`, with temperature
and humidity at one decimal and `dev_ts` in UTC ms (0 if the clock was not synced). The reading
carries that text as `msg` and the 64-byte signature (r||s) as `sig`; if the chip fails it carries
`sig_err: true` and still uploads. The public key is at `/devices/group12/pubkey` and printed at
boot with a fingerprint. The firmware only reads the chip and asks it to sign; it never writes or
locks it.

Verify one boot (needs `pip install cryptography`):

    python3 tools/verify_signatures.py --host https://YOUR-DB.firebaseio.com --boot 25
    python3 tools/verify_signatures.py --host https://YOUR-DB.firebaseio.com --boot 25 --tamper b0025-s000010

The second form changes that entry's `co2_ppm` by +100 locally and must report FAIL. Compare the
printed fingerprint with the one on the board's serial output, because the key stored in the
database is only as trustworthy as that comparison.

## Firebase setup

1. Console > Authentication > Sign-in method: enable **Email/Password**.
2. Authentication > Users: add one user for the device (an email and a strong password).
   Copy its **User UID**.
3. Authentication > Settings > User actions: disable **sign-up**, so nobody can add users.
4. Realtime Database > Rules: paste `firebase/database.rules.json` and replace
   the UID in the `.write` rule with your device user's UID. Publish.
5. `PROVISION` the board with the web API key (Project settings > General), the device email
   and the device password.

Readings also carry `dev_ts` (UTC ms) and `dev_time` (local ISO-8601) taken at measurement
from NTP, `uptime_s`, and on the live reading `heap_free`, `heap_min` and `tx_ms_prev`. Before
the first NTP sync `dev_ts` and `dev_time` are omitted and `time_synced` is `false`. While an
upload fails, readings wait in a 1440-entry RAM buffer and are sent later under their original
`b<boot>-s<seq>` keys with `backfill: true`. Boots, Wi-Fi drops, upload failures, auth
events and console actions are written to `events/b<boot>-e<n>`. A 60 s task watchdog reboots a
hung board; the next `boot` event shows the reset reason. SCD41 automatic self-calibration is
turned off at every boot (`SCD_AUTO_SELF_CALIBRATION` in `main.cpp`).

Each reading is one authenticated PATCH to `/devices/group12` that writes `latest` and
`history/b<boot>-s<seq>`, together with any backfill and queued events. Reads stay public until the dashboard gets a login.

NVS is not encrypted: anyone with the board and a USB cable can dump the flash and read the
credentials.
