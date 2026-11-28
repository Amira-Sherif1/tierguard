"""Tier Guard backend: MQTT ingest + SQLite + tariff/credit/night analytics + Telegram bot.

Run:  python tierguard_backend.py        (edit config.py first)
Needs: pip install paho-mqtt requests
"""
import csv, json, math, os, sqlite3, statistics, threading, time
from datetime import datetime, timedelta
from zoneinfo import ZoneInfo

import paho.mqtt.client as mqtt
import requests, certifi

import config as C
import tariff

TZ = ZoneInfo(C.TIMEZONE)
API = f"https://api.telegram.org/bot{C.TELEGRAM_TOKEN}"
F_TIME_INVALID = 0x40
lock = threading.RLock()
LOG_CSV = "telemetry_log.csv"          # evidence file for the G2 measured check
cmd_sent = {}                          # command id -> time sent, to measure command round trips

# ------------------------------------------------------------------ storage
db = sqlite3.connect(C.DB_FILE, check_same_thread=False)
_cols = [r[1] for r in db.execute("PRAGMA table_info(telemetry)")]
if _cols and "run" not in _cols:                 # database from an older version: keep it aside, start fresh
    db.execute("ALTER TABLE telemetry RENAME TO telemetry_old")
    db.commit()
db.executescript("""
CREATE TABLE IF NOT EXISTS telemetry(dev TEXT, seq INTEGER, ts INTEGER, rx_ts INTEGER, cnt INTEGER,
  adj INTEGER, c INTEGER, p_avg INTEGER, p_inst INTEGER, bat_mv INTEGER, flags INTEGER, run INTEGER DEFAULT 0,
  PRIMARY KEY(dev, run, seq));
CREATE TABLE IF NOT EXISTS kv(key TEXT PRIMARY KEY, value TEXT);
CREATE TABLE IF NOT EXISTS nights(date TEXT PRIMARY KEY, base_w REAL);
CREATE TABLE IF NOT EXISTS alerts(key TEXT PRIMARY KEY, ts INTEGER);
""")


def kv_get(k, default=None):
    r = db.execute("SELECT value FROM kv WHERE key=?", (k,)).fetchone()
    return json.loads(r[0]) if r else default


def kv_set(k, v):
    db.execute("INSERT OR REPLACE INTO kv VALUES(?,?)", (k, json.dumps(v)))
    db.commit()


def once(key):
    """True the first time a key is seen: used so each alert is sent only once."""
    if db.execute("SELECT 1 FROM alerts WHERE key=?", (key,)).fetchone():
        return False
    db.execute("INSERT INTO alerts VALUES(?,?)", (key, int(time.time())))
    db.commit()
    return True


def meter_type():  return kv_get("meter_type", C.METER_TYPE)
def reading_day(): return kv_get("reading_day", C.READING_DAY)


# ------------------------------------------------------------------ billing cycle
def cycle_bounds(dt):
    """(start, end) of the billing cycle that contains local datetime dt."""
    if meter_type() == "prepaid":                       # calendar month
        start = dt.replace(day=1, hour=0, minute=0, second=0, microsecond=0)
    else:                                               # reading day to reading day
        rd = reading_day()
        start = dt.replace(day=rd, hour=0, minute=0, second=0, microsecond=0)
        if dt < start:
            start = (start - timedelta(days=28)).replace(day=rd)
    end = (start + timedelta(days=32)).replace(day=start.day)
    return start, end


def last_row():
    return db.execute("SELECT ts, adj, c, p_avg, p_inst, rx_ts, bat_mv, flags FROM telemetry "
                      "WHERE dev=? ORDER BY ts DESC, seq DESC LIMIT 1", (C.DEVICE_ID,)).fetchone()


def month_kwh():
    r = last_row()
    if not r:
        return None
    return (r[1] - kv_get("base_adj", r[1])) / r[2]


def daily_rate():
    """kWh per day over the last 7 days (needs at least 6 h of data)."""
    r = last_row()
    if not r:
        return None
    old = db.execute("SELECT ts, adj FROM telemetry WHERE dev=? AND ts>=? ORDER BY ts LIMIT 1",
                     (C.DEVICE_ID, r[0] - 7 * 86400)).fetchone()
    if not old or r[0] - old[0] < 6 * 3600:
        return None
    return (r[1] - old[1]) / r[2] / ((r[0] - old[0]) / 86400)


# ------------------------------------------------------------------ prepaid credit ledger (F2)
def update_credit(e_now):
    bal = kv_get("balance")
    if meter_type() != "prepaid" or bal is None:
        return
    b = tariff.bill(e_now)
    spent = b - kv_get("last_bill", b)
    if spent > 0:
        kv_set("balance", bal - spent)
    kv_set("last_bill", b)


def runout_forecast():
    """Local datetime when the prepaid credit reaches zero at the current daily rate."""
    bal, rate, e = kv_get("balance"), daily_rate(), month_kwh()
    if bal is None or not rate or e is None:
        return None
    now = datetime.now(TZ)
    start, end = cycle_bounds(now)
    last = tariff.bill(e)
    for h in range(1, 24 * 90):
        t = now + timedelta(hours=h)
        if t >= end:                                    # new month: meter restarts from zero
            start, end = cycle_bounds(t)
            e, last = 0.0, 0.0
        e += rate / 24
        b = tariff.bill(e)
        bal -= b - last
        last = b
        if bal <= 0:
            return t
    return None


# ------------------------------------------------------------------ ingest
def on_telemetry(d):
    with lock:
        rx = int(time.time())
        ts = d["ts"] if not (d["flags"] & F_TIME_INVALID) and d["ts"] > 1.7e9 else rx
        # The node numbers its reports 1, 2, 3 ... and starts again at 1 after a complete power loss.
        # Same run + same seq + same content = a resent copy (ignore); same seq but different content = restart.
        run = kv_get("run", 0)
        same = db.execute("SELECT ts, cnt FROM telemetry WHERE dev=? AND run=? AND seq=?",
                          (d["dev"], run, d["seq"])).fetchone()
        if same is not None:
            if same[0] == ts and same[1] == d["cnt"]:
                return                                  # resent copy: ignore
            run += 1
            kv_set("run", run)
            print(f"node restarted (report numbers began again at {d['seq']}): run {run}")
        # device counter restarted (complete power loss): keep the total continuous
        offset, last_cnt = kv_get("cnt_offset", 0), kv_get("last_cnt")
        if last_cnt is not None and d["cnt"] < last_cnt:
            offset += last_cnt
            kv_set("cnt_offset", offset)
        adj = d["cnt"] + offset
        try:
            db.execute("INSERT INTO telemetry VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
                       (d["dev"], d["seq"], ts, rx, d["cnt"], adj, d["c"], d["p_avg"], d["p_inst"],
                        d["bat_mv"], d["flags"], run))
            db.commit()
        except sqlite3.IntegrityError:
            return                                      # duplicate (dev, seq): ignore
        kv_set("last_cnt", d["cnt"])

        local = datetime.fromtimestamp(ts, TZ)
        start = cycle_bounds(local)[0]
        old_key = kv_get("cycle_key")
        if old_key != start.isoformat():                # new billing cycle (or settings changed)
            prev = db.execute("SELECT adj FROM telemetry WHERE dev=? AND ts<? ORDER BY ts DESC LIMIT 1",
                              (d["dev"], start.timestamp())).fetchone()
            if prev is None:                            # installed during this cycle: use /sync
                prev = db.execute("SELECT MIN(adj) FROM telemetry WHERE dev=? AND ts>=?",
                                  (d["dev"], start.timestamp())).fetchone()
            kv_set("base_adj", prev[0] if prev and prev[0] is not None else adj)
            kv_set("cycle_key", start.isoformat())
            e0 = (adj - kv_get("base_adj")) / d["c"]
            # a real month change starts the credit ledger at zero; a settings change keeps it
            kv_set("last_bill", 0.0 if old_key else tariff.bill(e0))
            kv_set("tier", tariff.tier(e0))
        e = (adj - kv_get("base_adj", adj)) / d["c"]
        update_credit(e)
        # node clock and laptop clock both tick in whole seconds and are set separately, so a
        # fast delivery can show -1 or -2 s; clamp to 0 (latency resolution is about 1-2 s)
        latency = max(0, rx - d["ts"]) if not (d["flags"] & F_TIME_INVALID) else None
        new = not os.path.exists(LOG_CSV)
        with open(LOG_CSV, "a", newline="") as f:
            w = csv.writer(f)
            if new:
                w.writerow(["rx_local", "device_local", "seq", "device_ts", "rx_ts", "latency_s", "cnt", "month_kwh",
                            "p_avg_W", "p_inst_W", "bat_mV", "flags"])
            dev_local = (datetime.fromtimestamp(d["ts"], TZ).strftime("%Y-%m-%d %H:%M:%S")
                         if not (d["flags"] & F_TIME_INVALID) else "no time yet")
            w.writerow([datetime.fromtimestamp(rx, TZ).strftime("%Y-%m-%d %H:%M:%S"), dev_local, d["seq"], d["ts"], rx,
                        latency if latency is not None else "", d["cnt"], f"{e:.3f}", d["p_avg"], d["p_inst"],
                        d["bat_mv"], d["flags"]])
        t = tariff.tier(e)
        if t > kv_get("tier", 0):
            kv_set("tier", t)
            if t >= 2:
                broadcast(f"⚠️ You have entered tier {t + 1} ({tariff.TIER_NAMES[t]} kWh). "
                          f"This month so far: {e:.1f} kWh.")
        print(f"telemetry seq={d['seq']} cnt={d['cnt']} E={e:.3f} kWh p_avg={d['p_avg']} W "
              f"p_inst={d['p_inst']} W latency={latency if latency is not None else '?'} s flags={d['flags']}")


def on_message(client, userdata, msg):
    try:
        d = json.loads(msg.payload)
    except ValueError:
        return
    if msg.topic.endswith("/telemetry"):
        on_telemetry(d)
    elif msg.topic.endswith("/ack"):
        t0 = cmd_sent.pop(d.get("id"), None)
        print("ack", d, f"round trip {time.time() - t0:.2f} s" if t0 else "")
    elif msg.topic.endswith("/status"):
        kv_set("online", bool(d.get("online")))


def on_connect(client, userdata, flags, reason_code, properties):
    print("MQTT connected:", reason_code)
    client.subscribe(f"tg/{C.DEVICE_ID}/#", qos=1)


mq = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="tierguard-backend", clean_session=False)
mq.username_pw_set(C.MQTT_USER, C.MQTT_PASS)
mq.tls_set(ca_certs=certifi.where())
mq.on_connect, mq.on_message = on_connect, on_message


def send_cmd(payload):
    with lock:
        cid = kv_get("cmd_id", 0) + 1
        kv_set("cmd_id", cid)
    payload["id"] = cid
    cmd_sent[cid] = time.time()
    mq.publish(f"tg/{C.DEVICE_ID}/cmd", json.dumps(payload), qos=1)
    return cid


# ------------------------------------------------------------------ Telegram
TELEGRAM_ON = bool(C.TELEGRAM_TOKEN) and not C.TELEGRAM_TOKEN.startswith("123456789")


def send(chat, text):
    if chat == "console" or not TELEGRAM_ON:
        print("\n" + text + "\n")
        return
    try:
        requests.post(f"{API}/sendMessage", data={"chat_id": chat, "text": text}, timeout=15)
    except requests.RequestException as e:
        print("telegram send failed:", e)


def broadcast(text):
    if not TELEGRAM_ON:
        print("\n*** ALERT: " + text + "\n")
        return
    for chat in C.ALLOWED_CHAT_IDS:
        send(chat, text)


def status_text():
    with lock:
        r, e, rate = last_row(), month_kwh(), daily_rate()
        if not r:
            return "No data from the device yet."
        now = datetime.now(TZ)
        start, end = cycle_bounds(now)
        days_left = max((end - now).total_seconds() / 86400, 0.01)
        t = tariff.tier(e)
        lines = [f"📊 This cycle: {e:.1f} kWh (since {start:%d %b})",
                 f"Tier {t + 1}: {tariff.TIER_NAMES[t]} kWh",
                 f"Power now: {r[4] or r[3]} W  |  last report {datetime.fromtimestamp(r[5], TZ):%H:%M}"]
        edge = tariff.next_edge(e)
        if rate:
            proj = e + rate * days_left
            lines.append(f"Average: {rate:.1f} kWh/day → about {proj:.0f} kWh by {end:%d %b}")
            if edge:
                limit = (edge - e) / days_left
                when = now + timedelta(days=(edge - e) / rate) if rate > 0 else None
                lines.append(f"Next tier at {edge} kWh"
                             + (f", reached about {when:%d %b}" if when and when < end else ", not reached this cycle"))
                lines.append(f"To stay in this tier use ≤ {limit:.1f} kWh/day")
        if meter_type() == "prepaid":
            bal = kv_get("balance")
            if bal is None:
                lines.append("Credit: unknown, send /recharge <EGP> or /balance <EGP>")
            else:
                ro = runout_forecast()
                lines.append(f"💳 Credit ≈ {bal:.0f} EGP" + (f", runs out about {ro:%a %d %b}" if ro else ""))
        elif rate:
            lines.append(f"🧾 Expected bill ≈ {tariff.bill(e + rate * days_left):.0f} EGP")
        return "\n".join(lines)


def stats_text():
    """Evidence for the G2 measured check: completeness and latency of the data path."""
    with lock:
        rows = db.execute("SELECT seq, ts, rx_ts, flags, cnt FROM telemetry WHERE dev=? AND run=? "
                          "ORDER BY rx_ts DESC, seq DESC LIMIT 200", (C.DEVICE_ID, kv_get("run", 0))).fetchall()
    if not rows:
        return "No data yet."
    seqs = sorted(r[0] for r in rows)
    missing = (seqs[-1] - seqs[0] + 1) - len(seqs)
    lat = [max(0, r[2] - r[1]) for r in rows if not (r[3] & F_TIME_INVALID)]
    first = datetime.fromtimestamp(min(r[2] for r in rows), TZ)
    txt = (f"📈 Last {len(rows)} reports since {first:%d %b %H:%M}\n"
           f"seq {seqs[0]}..{seqs[-1]}, missing: {missing}\n"
           f"pulse counter now: {rows[0][4]}")
    if lat:
        txt += f"\nnode→backend latency: mean {statistics.mean(lat):.1f} s, max {max(lat)} s"
    return txt


HELP = ("/status – tier, days to next tier, daily limit, credit or bill\n"
        "/now – fresh reading from the meter\n"
        "/recharge 200 – you charged the card with 200 EGP\n"
        "/balance 150 – set credit to what the meter shows\n"
        "/sync 123.4 – set this month's kWh to what the meter shows\n"
        "/meter prepaid | postpaid\n/readday 5 – postpaid reading day\n"
        "/setc 1600 – meter constant imp/kWh\n/interval 300 – report interval (s)\n"
        "/test 200 – make the node blink 200 test pulses\n/stats – data-path check: records, gaps, latency\n"
        "/night – night base load history")


def handle(chat, text):
    if chat != "console" and chat not in C.ALLOWED_CHAT_IDS:
        send(chat, f"Not authorised. Your chat id is {chat}; add it to ALLOWED_CHAT_IDS in config.py.")
        return
    parts = text.strip().split()
    cmd, arg = parts[0].split("@")[0].lower(), (parts[1] if len(parts) > 1 else None)
    try:
        if cmd in ("/start", "/help"):
            send(chat, "Tier Guard 👋\n" + HELP)
        elif cmd == "/status":
            t0 = time.perf_counter()
            txt = status_text()
            send(chat, txt)
            print(f"/status answered in {(time.perf_counter() - t0) * 1000:.0f} ms")
        elif cmd == "/now":
            before = (last_row() or [0, 0, 0, 0, 0, 0])[5]
            t0 = time.time()
            send_cmd({"op": "report_now"})
            for _ in range(80):
                time.sleep(0.25)
                r = last_row()
                if r and r[5] > before:
                    dt = time.time() - t0
                    print(f"/now answered in {dt:.2f} s")
                    send(chat, f"⚡ Now: {r[4] or r[3]} W  (fresh reading in {dt:.1f} s)\n" + status_text())
                    return
            send(chat, "No answer from the device in 20 s (offline?). Last known data:\n" + status_text())
        elif cmd == "/recharge":
            with lock:
                kv_set("balance", (kv_get("balance") or 0) + float(arg))
                kv_set("last_bill", tariff.bill(month_kwh() or 0))
            send(chat, f"Added {float(arg):.0f} EGP.\n" + status_text())
        elif cmd == "/balance":
            with lock:
                kv_set("balance", float(arg))
                kv_set("last_bill", tariff.bill(month_kwh() or 0))
            send(chat, "Credit set.\n" + status_text())
        elif cmd == "/sync":
            with lock:
                r = last_row()
                kv_set("base_adj", r[1] - round(float(arg) * r[2]))
                kv_set("last_bill", tariff.bill(float(arg)))
                kv_set("tier", tariff.tier(float(arg)))
            send(chat, "Month consumption synced.\n" + status_text())
        elif cmd == "/meter" and arg in ("prepaid", "postpaid"):
            kv_set("meter_type", arg); kv_set("cycle_key", None)
            send(chat, f"Meter type: {arg}")
        elif cmd == "/readday" and arg and 1 <= int(arg) <= 28:
            kv_set("reading_day", int(arg)); kv_set("cycle_key", None)
            send(chat, f"Reading day: {arg}")
        elif cmd == "/setc" and arg:
            send(chat, f"Command {send_cmd({'op': 'set', 'c': int(arg)})} sent: constant {arg} imp/kWh")
        elif cmd == "/interval" and arg:
            send(chat, f"Command {send_cmd({'op': 'set', 'int_s': int(arg)})} sent: interval {arg} s")
        elif cmd == "/test":
            n = int(arg) if arg else 1000
            send(chat, f"Command {send_cmd({'op': 'test', 'n': n})} sent: {n} test pulses (2 per second)")
        elif cmd == "/stats":
            send(chat, stats_text())
        elif cmd == "/night":
            rows = db.execute("SELECT date, base_w FROM nights ORDER BY date DESC LIMIT 7").fetchall()
            send(chat, "\n".join(f"{d}: {w:.0f} W" for d, w in rows) or "No nights recorded yet.")
        else:
            send(chat, HELP)
    except (ValueError, TypeError):
        send(chat, "Could not read the number.\n" + HELP)


def telegram_loop():
    offset = None
    while True:
        try:
            r = requests.get(f"{API}/getUpdates", params={"timeout": 30, "offset": offset}, timeout=40).json()
            for u in r.get("result", []):
                offset = u["update_id"] + 1
                m = u.get("message") or {}
                if "text" in m:
                    handle(m["chat"]["id"], m["text"])
        except requests.RequestException as e:
            print("telegram poll error:", e)
            time.sleep(5)


# ------------------------------------------------------------------ periodic checks (F1, F2, F3, faults)
def night_threshold(today):
    rows = [w for (w,) in db.execute("SELECT base_w FROM nights WHERE date<? ORDER BY date DESC LIMIT 14", (today,))]
    if len(rows) < 3:
        return None                                     # still learning (3 nights)
    med = statistics.median(rows)
    mad = statistics.median([abs(w - med) for w in rows])
    return med + max(C.NIGHT_MIN_EXTRA_W, 3 * mad)


def checks():
    with lock:
        r = last_row()
        if not r:
            return
        now = datetime.now(TZ)
        today = now.strftime("%Y-%m-%d")
        e, rate = month_kwh(), daily_rate()
        start, end = cycle_bounds(now)
        days_left = max((end - now).total_seconds() / 86400, 0.01)

        # device offline
        if time.time() - r[5] > C.OFFLINE_MIN * 60 and once(f"offline-{r[5]}"):
            broadcast(f"📴 No data from the device since {datetime.fromtimestamp(r[5], TZ):%H:%M}. "
                      "Check power and Wi-Fi.")

        # sensor fault: online but no pulse for 3 h (a fridge or router always draws something)
        old = db.execute("SELECT adj FROM telemetry WHERE dev=? AND ts<=? ORDER BY ts DESC LIMIT 1",
                         (C.DEVICE_ID, r[0] - 3 * 3600)).fetchone()
        if old and old[0] == r[1] and once(f"nopulse-{today}"):
            broadcast("🔎 No meter pulses for 3 hours. The sensor may have moved off the meter LED.")

        # F1: will the next costly boundary be crossed this cycle?
        edge = tariff.next_edge(e)
        if rate and edge and tariff.jump_at(edge) >= 20:
            proj = e + rate * days_left
            if proj > edge and now.hour >= 20 and once(f"f1-{start:%Y%m%d}-{edge}-{today}"):
                when = now + timedelta(days=(edge - e) / rate)
                limit = (edge - e) / days_left
                broadcast(f"⚠️ At {rate:.1f} kWh/day you will pass {edge} kWh on {when:%d %b}. "
                          f"Crossing it adds about {tariff.jump_at(edge):.0f} EGP. "
                          f"Keep below {limit:.1f} kWh/day until {end:%d %b} to stay in this tier.")

        # F2: credit running out (prepaid) — evaluated once a day after 20:00
        if meter_type() == "prepaid" and kv_get("balance") is not None and now.hour >= 20:
            bal, ro = kv_get("balance"), runout_forecast()
            if (bal < C.LOW_CREDIT_EGP or (ro and (ro - now).days < C.LOW_CREDIT_DAYS)) and once(f"credit-{today}"):
                broadcast(f"💳 Credit ≈ {bal:.0f} EGP" + (f", expected to run out {ro:%a %d %b %H:00}" if ro else "")
                          + ". Recharge soon (the meter can cut power when credit ends).")

        # F3: store last night's base load once the night window is over
        if now.hour >= C.NIGHT_END_H:
            n0 = now.replace(hour=C.NIGHT_START_H, minute=0, second=0, microsecond=0)
            n1 = now.replace(hour=C.NIGHT_END_H, minute=0, second=0, microsecond=0)
            ps = sorted(p for (p,) in db.execute("SELECT p_avg FROM telemetry WHERE dev=? AND ts>=? AND ts<?",
                                                 (C.DEVICE_ID, n0.timestamp(), n1.timestamp())))
            if len(ps) >= 24 and not db.execute("SELECT 1 FROM nights WHERE date=?", (today,)).fetchone():
                db.execute("INSERT INTO nights VALUES(?,?)", (today, ps[int(0.1 * (len(ps) - 1))]))
                db.commit()

        # F3: live check during the night: last 30 min all above the learned threshold
        if C.NIGHT_START_H <= now.hour < C.NIGHT_END_H:
            thr = night_threshold(today)
            ps = [p for (p,) in db.execute("SELECT p_avg FROM telemetry WHERE dev=? AND ts>=?",
                                           (C.DEVICE_ID, time.time() - 1800))]
            if thr and len(ps) >= 5 and min(ps) > thr and once(f"night-{today}"):
                broadcast(f"🌙 Night consumption is {min(ps):.0f} W for the last 30 min, "
                          f"usually ≤ {thr:.0f} W at this time. Something may have been left on.")


def checker_loop():
    while True:
        try:
            checks()
        except Exception as ex:                         # keep running whatever happens
            print("check error:", ex)
        time.sleep(60)


def console_loop():
    """Type the same commands as in Telegram, without the slash: now, status, test 200, stats ..."""
    print("Console commands: status | now | test 200 | stats | sync 649.8 | recharge 200 | setc 1000 | help")
    while True:
        try:
            line = input().strip()
        except EOFError:
            time.sleep(1)
            continue
        if line:
            handle("console", line if line.startswith("/") else "/" + line)


if __name__ == "__main__":
    mq.connect(C.MQTT_HOST, C.MQTT_PORT, keepalive=60)
    mq.loop_start()
    threading.Thread(target=checker_loop, daemon=True).start()
    print("Tier Guard backend running. Ctrl+C to stop.")
    if TELEGRAM_ON:
        threading.Thread(target=telegram_loop, daemon=True).start()
        print("Telegram bot on.")
    else:
        print("Telegram off (no token in config.py): results and alerts are shown here.")
    console_loop()
