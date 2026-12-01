#!/usr/bin/env python3
"""Summarize the Firebase reading history into ESP32_code/hourly.json for the dashboard.

Downloads /devices/group12/history and /events incrementally into a local cache, then computes
per local hour and per local day delivery, CO2, climate, link and event statistics, plus a block
for the 72 h reliability run. Standard library only.

Expected readings: per boot, every seq from 1 to the highest seq seen. A seq that never arrived
has no timestamp, so its time is estimated from the nearest received reading of the same boot
(5 s per seq) and it is counted in that hour's expected. Readings without a boot or seq (older
firmware) feed the CO2 statistics but never the delivery counts.

Usage:
  python3 tools/aggregate.py                  one run
  python3 tools/aggregate.py --watch 5        re-run every 5 minutes
"""
import argparse
import bisect
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime
from zoneinfo import ZoneInfo

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASE = "https://study-not-stuffy-default-rtdb.firebaseio.com/devices/group12"
TZ = ZoneInfo("America/Los_Angeles")
PERIOD_S = 5
PAGE = 2000
# The device keeps up to 1440 readings (2 h) in RAM during an outage and uploads them later under
# their original keys, so each run re-reads this many of the newest cached entries.
HIST_REWIND = 2000  # covers the device's 1440-reading (2 h) buffer, so late backfills are re-read
EVENT_REWIND = 100
DEFAULT_T0 = "2026-11-30T21:23:17-08:00"
HIST_KEEP = ("boot", "seq", "co2_ppm", "temp_c", "humidity_pct", "status", "dev_ts", "server_ts",
             "backfill", "wifi_rssi", "tx_ms_prev", "heap_min", "uptime_s")
MAX_EVENTS_PER_HOUR = 25

net = {"bytes": 0, "requests": 0}


def fetch_json(path, query):
    url = BASE + path + "?" + query
    delay = 2
    for attempt in range(6):
        try:
            with urllib.request.urlopen(url, timeout=60) as res:
                raw = res.read()
            net["bytes"] += len(raw)
            net["requests"] += 1
            return json.loads(raw)
        except (urllib.error.URLError, OSError, ValueError) as err:
            if attempt == 5:
                raise
            print("  network error (%s), retry in %d s" % (err, delay), file=sys.stderr)
            time.sleep(delay)
            delay = min(delay * 2, 60)


def load_cache(path):
    rows = {}
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line:
                    try:
                        row = json.loads(line)
                        rows[row["k"]] = row["e"]
                    except (ValueError, KeyError):
                        pass
    return rows


def save_cache(path, rows):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        for k in sorted(rows):
            f.write(json.dumps({"k": k, "e": rows[k]}, separators=(",", ":")) + "\n")
    os.replace(tmp, path)


def sync(name, path, rewind, keep):
    """Page through /<name> from near the last cached key. Returns (rows, new_count)."""
    rows = load_cache(path)
    keys = sorted(rows)
    start = keys[-rewind] if len(keys) > rewind else (keys[0] if keys else None)
    before = len(rows)
    changed = False
    while True:
        q = 'orderBy="$key"&limitToFirst=%d' % PAGE
        if start is not None:
            q += '&startAt="%s"' % start
        data = fetch_json("/%s.json" % name, urllib.parse.quote(q, safe='=&"$'))
        if not isinstance(data, dict) or not data:
            break
        page = sorted(data)
        for k in page:
            e = data[k]
            if not isinstance(e, dict):
                continue
            if keep:
                e = {f: e[f] for f in keep if f in e}
            if rows.get(k) != e:
                rows[k] = e
                changed = True
        print("  %s: %d entries up to %s" % (name, len(page), page[-1]))
        if len(page) < PAGE or page[-1] == start:
            break
        start = page[-1]
    if changed or not os.path.exists(path):
        save_cache(path, rows)
    return rows, len(rows) - before


class Acc:
    """Running statistics for one hour or one day."""

    def __init__(self):
        self.exp = 0
        self.rx = 0
        self.bf = 0
        self.n = 0
        self.co2 = [0, None, None]
        self.status = {"GREEN": 0, "YELLOW": 0, "RED": 0}
        self.sums = {k: [0.0, 0] for k in ("temp_c", "humidity_pct", "wifi_rssi", "tx_ms_prev")}
        self.heap_min = None
        self.events = []
        self.ev_more = 0
        self.boots = 0

    def add(self, e, counted):
        if counted:
            self.rx += 1
            if e.get("backfill") is True:
                self.bf += 1
        c = e.get("co2_ppm")
        if isinstance(c, (int, float)):
            self.n += 1
            self.co2[0] += c
            self.co2[1] = c if self.co2[1] is None else min(self.co2[1], c)
            self.co2[2] = c if self.co2[2] is None else max(self.co2[2], c)
        if e.get("status") in self.status:
            self.status[e["status"]] += 1
        for k, s in self.sums.items():
            v = e.get(k)
            if isinstance(v, (int, float)):
                s[0] += v
                s[1] += 1
        h = e.get("heap_min")
        if isinstance(h, (int, float)):
            self.heap_min = h if self.heap_min is None else min(self.heap_min, h)

    def out(self):
        def mean(k, nd=1):
            s = self.sums[k]
            return round(s[0] / s[1], nd) if s[1] else None

        st = sum(self.status.values())
        pct = lambda k: round(100.0 * self.status[k] / st, 1) if st else None
        d = {
            "rx": self.rx, "exp": self.exp, "miss": self.exp - self.rx, "bf": self.bf,
            "co2": [round(self.co2[0] / self.n), self.co2[1], self.co2[2]] if self.n else None,
            "g": pct("GREEN"), "y": pct("YELLOW"), "r": pct("RED"),
            "red_h": round(self.status["RED"] * PERIOD_S / 3600.0, 2),
            "temp": mean("temp_c"), "hum": mean("humidity_pct"),
            "rssi": mean("wifi_rssi", 0), "tx": mean("tx_ms_prev", 0), "heap_min": self.heap_min,
            "rate": round(100.0 * self.rx / self.exp, 2) if self.exp else None,
        }
        return d


def event_time(e):
    t = e.get("dev_ts")
    if isinstance(t, (int, float)) and t > 0:
        return t
    t = e.get("server_ts")
    return t if isinstance(t, (int, float)) else None


def local(ms):
    return datetime.fromtimestamp(ms / 1000.0, TZ)


def hour_key(ms):
    return local(ms).strftime("%Y-%m-%dT%H")


def day_key(ms):
    return local(ms).strftime("%Y-%m-%d")


def effective_times(hist):
    """Return (received, expected_by_boot, timed) where
    received: list of (t_ms, entry, counted) one per reading with a usable time;
    expected: list of t_ms, one per expected seq (received or not)."""
    by_boot = {}
    loose = []
    for key in sorted(hist):
        e = hist[key]
        b, s = e.get("boot"), e.get("seq")
        if isinstance(b, int) and isinstance(s, int) and s >= 1:
            by_boot.setdefault(b, {}).setdefault(s, e)
        else:
            loose.append(e)

    received, expected = [], []
    max_seq = {}
    for b, seqs in by_boot.items():
        anchors = sorted((s, e["dev_ts"]) for s, e in seqs.items()
                         if isinstance(e.get("dev_ts"), (int, float)) and e["dev_ts"] > 0)
        a_seq = [a[0] for a in anchors]
        top = max(seqs)
        max_seq[b] = top

        def est(s, e):
            if anchors:
                i = bisect.bisect_left(a_seq, s)
                cand = [anchors[j] for j in (i - 1, i) if 0 <= j < len(anchors)]
                a = min(cand, key=lambda x: abs(x[0] - s))
                return a[1] + (s - a[0]) * PERIOD_S * 1000
            t = e.get("server_ts") if e else None
            return t if isinstance(t, (int, float)) else None

        for s in range(1, top + 1):
            e = seqs.get(s)
            if e is not None and isinstance(e.get("dev_ts"), (int, float)) and e["dev_ts"] > 0:
                t = e["dev_ts"]
            else:
                t = est(s, e)
            if t is None:
                continue
            expected.append(t)
            if e is not None:
                received.append((t, e, True))
    for e in loose:
        t = event_time(e)
        if t is not None:
            received.append((t, e, False))
    return received, expected, by_boot, max_seq


def short(text, n=48):
    text = str(text or "")
    return text if len(text) <= n else text[:n - 1] + "~"


def parse_t0(text):
    return int(datetime.fromisoformat(text).timestamp() * 1000)


def build(hist, events, t0_ms, now_ms):
    received, expected, by_boot, max_seq = effective_times(hist)
    hours, days = {}, {}

    def acc(table, k):
        if k not in table:
            table[k] = Acc()
        return table[k]

    for t in expected:
        acc(hours, hour_key(t)).exp += 1
        acc(days, day_key(t)).exp += 1
    for t, e, counted in received:
        acc(hours, hour_key(t)).add(e, counted)
        acc(days, day_key(t)).add(e, counted)

    # Run boot: the boot whose power-on time (dev_ts minus uptime) is closest to T0, within 5 min.
    power_on = {}
    uptime = {}
    for b, seqs in by_boot.items():
        for s, e in seqs.items():
            if isinstance(e.get("uptime_s"), (int, float)) and isinstance(e.get("dev_ts"), (int, float)):
                power_on.setdefault(b, e["dev_ts"] - e["uptime_s"] * 1000)
                uptime[b] = max(uptime.get(b, 0), e["uptime_s"])
    run_boot = None
    near = [(abs(p - t0_ms), b) for b, p in power_on.items() if abs(p - t0_ms) <= 300000]
    if near:
        run_boot = min(near)[1]

    boot_events = []
    for k in sorted(events):
        e = events[k]
        t = event_time(e)
        if t is None:
            continue
        h = acc(hours, hour_key(t))
        if len(h.events) < MAX_EVENTS_PER_HOUR:
            h.events.append([local(t).strftime("%H:%M:%S"), str(e.get("type", "event")), short(e.get("detail"))])
        else:
            h.ev_more += 1
        if e.get("type") == "boot":
            m = re.search(r"reset=(\S+)", str(e.get("detail", "")))
            boot_events.append({"boot": e.get("boot"), "t": t, "reset": m.group(1) if m else "?"})
            if run_boot is not None and isinstance(e.get("boot"), int) and e["boot"] > run_boot:
                acc(days, day_key(t)).boots += 1

    out_hours = []
    for k in sorted(hours):
        a = hours[k]
        d = a.out()
        d.update({"h": k, "ev": a.events, "ev_more": a.ev_more})
        out_hours.append(d)
    out_days = []
    for k in sorted(days):
        a = days[k]
        d = a.out()
        d.update({"d": k, "reboots": a.boots, "hours": sum(1 for h in out_hours if h["h"][:10] == k)})
        out_days.append(d)

    run = {"t0": t0_ms, "t0_local": local(t0_ms).isoformat(timespec="seconds"), "elapsed_s": None}
    if run_boot is not None:
        elapsed = max(0, (now_ms - t0_ms) // 1000)
        boots = []
        for b in sorted(x for x in by_boot if x >= run_boot):
            seqs = by_boot[b]
            rx = len(seqs)
            exp = max_seq[b]
            boots.append({
                "boot": b, "exp": exp, "rx": rx, "miss": exp - rx,
                "bf": sum(1 for e in seqs.values() if e.get("backfill") is True),
                "uptime_s": uptime.get(b, 0),
                "reset": next((x["reset"] for x in boot_events if x["boot"] == b), "?"),
            })
        rx = sum(b["rx"] for b in boots)
        exp = sum(b["exp"] for b in boots)
        up = sum(b["uptime_s"] for b in boots)
        clock_exp = elapsed // PERIOD_S
        run.update({
            "run_boot": run_boot, "elapsed_s": elapsed, "uptime_s": up,
            "uptime_pct": round(100.0 * up / elapsed, 2) if elapsed else None,
            "rx": rx, "exp": exp, "miss": exp - rx,
            "rate": round(100.0 * rx / exp, 2) if exp else None,
            "clock_exp": clock_exp,
            "rate_clock": round(100.0 * rx / clock_exp, 2) if clock_exp else None,
            "boots": boots,
            "reboots": [{"boot": x["boot"], "t": x["t"], "reset": x["reset"]}
                        for x in boot_events if isinstance(x["boot"], int) and x["boot"] > run_boot],
        })
    return {"generated": now_ms, "tz": "America/Los_Angeles", "period_s": PERIOD_S,
            "run": run, "days": out_days, "hours": out_hours}


def run_once(args):
    start = time.time()
    net["bytes"] = net["requests"] = 0
    print("Syncing history and events into %s" % args.cache_dir)
    hist, hist_new = sync("history", os.path.join(args.cache_dir, "history.jsonl"), HIST_REWIND, HIST_KEEP)
    events, ev_new = sync("events", os.path.join(args.cache_dir, "events.jsonl"), EVENT_REWIND, None)
    now_ms = int(time.time() * 1000)
    result = build(hist, events, parse_t0(args.t0), now_ms)
    tmp = args.out + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(result, f, separators=(",", ":"))
    os.replace(tmp, args.out)

    run = result["run"]
    print("history %d entries (+%d), events %d (+%d); %d requests, %.1f KB downloaded, %.1f s" % (
        len(hist), hist_new, len(events), ev_new, net["requests"], net["bytes"] / 1024.0, time.time() - start))
    print("wrote %s: %d hours, %d days, %.1f KB" % (
        args.out, len(result["hours"]), len(result["days"]), os.path.getsize(args.out) / 1024.0))
    if run.get("run_boot") is not None:
        print("run since %s (boot %d): elapsed %s, uptime %s (%s%%), received %d of %d expected, "
              "delivery %s%%, %d reboots" % (
                  run["t0_local"], run["run_boot"], fmt_s(run["elapsed_s"]), fmt_s(run["uptime_s"]),
                  run["uptime_pct"], run["rx"], run["exp"], run["rate"], len(run["reboots"])))
        for b in run["boots"]:
            print("  boot %d: received %d of %d, %d missing, %d backfilled, reset=%s" % (
                b["boot"], b["rx"], b["exp"], b["miss"], b["bf"], b["reset"]))
    else:
        print("no boot matches T0 %s (power-on within 5 min)" % args.t0)
    return result


def fmt_s(s):
    return "%dh%02dm" % (s // 3600, (s % 3600) // 60)


def ensure_excluded():
    path = os.path.join(ROOT, ".git", "info", "exclude")
    line = "ESP32_code/hourly.json"
    if not os.path.isdir(os.path.dirname(path)):
        return
    existing = open(path, encoding="utf-8").read() if os.path.exists(path) else ""
    if line not in existing.splitlines():
        with open(path, "a", encoding="utf-8") as f:
            f.write(("" if existing.endswith("\n") or not existing else "\n") + line + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--once", action="store_true", help="run once and exit (default)")
    ap.add_argument("--watch", type=float, metavar="MINUTES", help="re-run every MINUTES")
    ap.add_argument("--t0", default=DEFAULT_T0, help="run start, ISO 8601 with offset (default %(default)s)")
    ap.add_argument("--out", default=os.path.join(ROOT, "ESP32_code", "hourly.json"))
    ap.add_argument("--cache-dir", default=os.path.join(ROOT, ".local", "cdk", "cache"))
    args = ap.parse_args()
    ensure_excluded()
    if not args.watch:
        run_once(args)
        return
    while True:
        try:
            run_once(args)
        except Exception as err:
            print("run failed: %s" % err, file=sys.stderr)
        time.sleep(args.watch * 60)


if __name__ == "__main__":
    main()
