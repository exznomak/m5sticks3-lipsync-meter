#!/usr/bin/env python3
"""Hands-free lip-sync test: plays the clips on Kodi, reads the StickS3, proposes offsets.

  lipsync.py check                 sensors and clips only, plays nothing
  lipsync.py calibrate             the stick measures its own delays (once)
  lipsync.py test [--only 01,03]   measure every clip and write a report (--quick: shorter plays)
  lipsync.py apply REPORT          save that report's offsets (asks first)
  lipsync.py button                wait for the stick's button, then test; hold it to approve

Runs on the Kodi box itself or on a computer. Standard library only (pyserial on Windows).
See README.md for the options.
"""
import argparse, base64, glob, http.client, json, math, os, pathlib, queue, random, statistics as st, subprocess, sys, threading, time, urllib.request

HERE = pathlib.Path(__file__).resolve().parent
ADDON = "script.audiooffsetmanager.evolved"
KODI_HOME = pathlib.Path(os.environ["APPDATA"]) / "Kodi" if os.name == "nt" else pathlib.Path.home() / ".kodi"
OFFSETS = KODI_HOME / f"userdata/addon_data/{ADDON}/offsets.json"
STEP = 25                       # Kodi moves audio in 25 ms steps
SETTLE_READINGS = 2             # Kodi and the soundbar may still be settling: skip these first readings
MIN_PLAYS, MAX_PLAYS = 3, 7
VARIES_PLAYS = 5                # at least this many when a format varies: three plays can agree by luck
TARGET_SE = 4.0                 # stop repeating once the average is this certain (ms)
UNSTABLE_MS = 25                # plays of one format further apart than this: the middle is proposed, and the report says VARIES
MOVED_MS = 10                   # the delay changed by more than this during one play
QUICK_READINGS = 7              # --quick ends a play after this many readings, if the last five agree
WEAK_FLASH = 15                 # ADC steps (of 4095); the stick needs about 7
KODI_ERRORS = (OSError, RuntimeError, ValueError, LookupError, http.client.HTTPException, subprocess.SubprocessError)
SOUND_M_PER_S = 343.0


# ---------- statistics ----------
def robust(values, floor=1.0):
    """Median, spread and the kept values. Readings far from the median are dropped."""
    m = st.median(values)
    mad = 1.4826 * st.median(abs(v - m) for v in values)
    kept = [v for v in values if abs(v - m) <= max(3.5 * mad, floor)]
    return st.median(kept), (1.4826 * st.median(abs(v - m) for v in kept)), kept


def on_grid(events, p):
    """The largest set of readings that lie on one regular grid, as (slot, reading) pairs.

    Kodi's own screens and clicks at the start and end of playback fall outside it."""
    best = []
    for t0, _ in events:
        fit = {}
        for t, ms in events:
            s = round((t - t0) / p)
            if abs((t - t0) / p - s) < 0.02:
                fit[s] = ms
        if len(fit) > len(best):
            best = sorted(fit.items())
    return [(s - best[0][0], ms) for s, ms in best] if best else []


def play_result(events, truth, fps, period, cut_short=False):
    """One playback -> its delay (ms, + = sound late) without the clip's own offset.

    events: (stick time of the flash in s, delay in ms). The gap between flashes says which
    beep each one is, so a missed reading does not shift the others. cut_short: the play was ended
    on purpose, so the readings start at the first beep."""
    g = on_grid(events, period * fps[1] / fps[0])
    if len(g) < 5:
        return None
    if len(events) - len(g) > 3 or g[-1][0] >= len(truth):
        return {"error": "flashes not evenly spaced (playback stuttered?)"}
    # If the first or last readings are missing, several places fit. The truth differs by only
    # 0.5 ms per place, so take the middle one.
    shift = 0 if cut_short else (len(truth) - g[-1][0]) // 2
    d = [ms - truth[s + shift] for s, ms in g]
    if len(d) - SETTLE_READINGS >= 5:
        d = d[SETTLE_READINGS:]
    m, spread, kept = robust(d)
    # Look for movement in all readings: after a jump, the ones robust() drops are the interesting ones.
    first, last = st.median(d[:3]), st.median(d[-3:])
    moved = abs(last - first) > MOVED_MS or len(kept) < 0.7 * len(d)
    if moved:                             # a film goes on with the delay it ended on, not the one it started with
        m = last
    return {"ms": round(m, 2), "spread": round(spread, 2), "n": len(kept), "of": len(d), "drift": round(last - first, 2), "moved": moved}


def settled(events, truth, period_s):
    """--quick: enough readings, and the last five agree."""
    g = on_grid(events, period_s)
    if len(g) < QUICK_READINGS or g[-1][0] >= len(truth):
        return False
    d = [ms - truth[s] for s, ms in g[-5:]]
    return max(d) - min(d) < 3


def combine(plays):
    """Plays of one offset profile -> centre and its standard error (small-sample safe)."""
    v = [p["ms"] for p in plays]
    if len(v) < 2:
        return v[0], float("inf"), 0.0
    centre, _, kept = robust(v, floor=15.0)
    sd = st.stdev(kept) if len(kept) > 1 else 0.0
    # t-factor: two or three plays that happen to agree prove little
    t = {2: 6.3, 3: 1.9, 4: 1.45, 5: 1.3, 6: 1.25}.get(len(kept), 1.2)
    return st.mean(kept) if len(kept) >= 3 else centre, t * sd / math.sqrt(len(kept)), max(v) - min(v)


def play_range(plays):
    """Earliest and latest play. Nothing is dropped here, unlike in combine()."""
    v = [p["ms"] for p in plays]
    return (min(v), max(v)) if v else (0.0, 0.0)


def unstable(plays):
    lo, hi = play_range(plays)
    return hi - lo > UNSTABLE_MS


def propose(current, late_ms):
    """Offset that brings the remaining delay closest to zero. Positive advances audio."""
    return int(round((current + late_ms) / STEP) * STEP)


# ---------- the stick ----------
class Unplugged(SystemExit):
    pass


class Stick:
    def __init__(self, port=None):
        port = port or self.find()
        self.q = queue.Queue()
        self.gone = False
        if os.name == "nt":
            import serial
            s = serial.Serial(None, 115200, timeout=0.2)
            s.port, s.dtr, s.rts = port, False, False   # otherwise closing the port restarts the stick
            s.open()
            self._read, self._write = (lambda: s.read(s.in_waiting or 1)), s.write
        else:
            import termios, tty
            fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
            tty.setraw(fd)
            a = termios.tcgetattr(fd)
            a[6][termios.VMIN], a[6][termios.VTIME] = 0, 2
            a[2] &= ~termios.HUPCL        # otherwise closing the port can restart the stick
            termios.tcsetattr(fd, termios.TCSANOW, a)
            self._read, self._write = (lambda: os.read(fd, 4096)), (lambda b: os.write(fd, b))
        threading.Thread(target=self._pump, daemon=True).start()
        for _ in range(20):               # it may be starting up
            self.send("ping")
            if self.wait("pong", 1.0):
                return
        raise SystemExit("The stick does not answer. Is the lip-sync firmware loaded?")

    @staticmethod
    def find():
        if os.name == "nt":
            from serial.tools import list_ports
            p = [x.device for x in list_ports.comports() if x.vid == 0x303A]
        else:                             # never touch other USB serial devices
            p = glob.glob("/dev/serial/by-id/*Espressif*")
        if len(p) != 1:
            raise SystemExit(f"Expected one StickS3 on USB, found {len(p)}. Name it with --port.")
        return p[0]

    def _pump(self):
        buf = b""
        while True:
            try:
                buf += self._read()
            except OSError:
                self.gone = True
                self.q.put({"ev": "unplugged"})
                return
            *lines, buf = buf.split(b"\n")
            for l in lines:
                try:
                    self.q.put(json.loads(l))
                except ValueError:
                    pass                  # boot messages

    def send(self, cmd):
        try:
            self._write((cmd + "\n").encode())
        except OSError:
            self.gone = True
        if self.gone:
            raise Unplugged("The stick was unplugged.")

    def wait(self, ev, timeout):
        end = time.monotonic() + timeout
        while (left := end - time.monotonic()) > 0:
            try:
                e = self.q.get(timeout=left)
            except queue.Empty:
                return None
            if e.get("ev") == "unplugged":
                raise Unplugged("The stick was unplugged.")
            if e.get("ev") == ev:
                return e

    def ask(self, cmd, ev, timeout):
        while not self.q.empty():
            self.q.get_nowait()
        self.send(cmd)
        r = self.wait(ev, timeout)
        if r is None:
            raise SystemExit(f"The stick did not answer '{cmd}'.")
        return r

    def show(self, title, big, small=""):
        self.send(f"show {title}|{big}|{small}")


# ---------- Kodi ----------
class Kodi:
    def __init__(self, host, user="", password=""):
        self.url = f"http://{host}/jsonrpc"
        self.headers = {"Content-Type": "application/json"}
        if user or password:
            self.headers["Authorization"] = "Basic " + base64.b64encode(f"{user}:{password}".encode()).decode()

    def __call__(self, method, **params):
        req = urllib.request.Request(self.url, json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}).encode(), self.headers)
        with urllib.request.urlopen(req, timeout=15) as r:
            a = json.load(r)
        if "error" in a:
            raise RuntimeError(f"Kodi {method}: {a['error']}")
        return a["result"]

    def playing(self):
        return self("Player.GetActivePlayers")

    def file(self):
        """Path of what is playing, or None."""
        p = self.playing()
        return self("Player.GetItem", playerid=p[0]["playerid"], properties=["file"])["item"].get("file", "") if p else None

    def stop_only(self, path):
        """Stops our own clip. If someone started a film meanwhile, it is left alone."""
        p = self.playing()
        if not p:
            return
        try:
            now = self("Player.GetItem", playerid=p[0]["playerid"], properties=["file"])["item"].get("file", "")
            if now == path:
                self("Player.Stop", playerid=p[0]["playerid"])
        except RuntimeError:
            now = None                    # the player went away between the two questions
        if not now and self.file() in (None, path):
            return                        # the clip ended by itself just now: its readings still count
        if now != path:
            raise SystemExit("Someone started something else in Kodi. Test ended; it keeps playing.")

    def codec(self):
        r = self("Player.GetProperties", playerid=1, properties=["currentaudiostream", "currentvideostream"])
        passthrough = self("XBMC.GetInfoBooleans", booleans=["Player.Passthrough"])["Player.Passthrough"]
        names = ["Player.Process(video.source.hdr.type)", "VideoPlayer.HdrType"]   # same order as the offset add-on
        got = self("XBMC.GetInfoLabels", labels=names)
        hdr = next((got[n] for n in names if got.get(n) and got[n].lower() not in ("none", "unknown") and got[n] != n), "sdr")
        return r.get("currentaudiostream", {}).get("codec", ""), hdr.lower(), passthrough

    def delay_ms(self):
        return round(self("Player.GetAudioDelay")["offset"] * 1000)


BASE = {"truehd_atmos": "truehd", "eac3_ddp_atmos": "eac3", "dtshd_ma_x": "dtshd_ma", "dts": "dca"}


# ---------- the test ----------
def play_once(kodi, stick, clip, man, clip_dir, expected, quick=False):
    """Plays one clip at its saved offset. The whole measurement is made on the stick."""
    path = f"{clip_dir}/{clip['file']}"
    if kodi.playing():
        now = kodi.file()
        if now is not None and now not in [f"{clip_dir}/{c['file']}" for c in man["clips"]]:
            raise SystemExit("Someone started something in Kodi. Test ended; it keeps playing.")
        if now:                           # our own clip, left over after a network error
            kodi.stop_only(now)
    stick.ask(f"run {clip['file'][3:-4]}", "running", 5)
    end = time.monotonic() + man["duration_s"] + 20
    flashes, got, facts, started = [], [], None, None
    levels, beeps, cut_short = [], 0, False
    period = man["period_frames"] * man["fps"][1] / man["fps"][0]
    try:
        kodi("Player.Open", item={"file": path})
        while time.monotonic() < end:
            try:
                e = stick.q.get(timeout=0.5)
            except queue.Empty:
                e = {}
            if e.get("ev") == "unplugged":
                raise Unplugged("The stick was unplugged.")
            if e.get("ev") == "flash":
                flashes.append(e["t_us"] / 1e6)
                flash_level = e.get("level", 0)
            beeps += e.get("ev") == "beep"
            if e.get("ev") == "delay" and flashes:
                got.append((flashes[-1], e["ms"]))
                levels.append(flash_level)
            if facts is None and got:         # playback is up: check it is the format we think
                facts = (*kodi.codec(), kodi.delay_ms())
            if started is None and kodi.playing():
                started = time.monotonic()
            if started and not e and time.monotonic() - started > 5 and not kodi.playing():
                break
            if len(got) >= man["events"] and len(on_grid(got, period)) >= man["events"]:
                break
            if quick and settled(got, clip["truth_ms"], period):
                cut_short = True
                break
    finally:
        try:
            kodi.stop_only(path)
        finally:
            stick.ask("stop", "stopped", 5)
    if facts is None:
        return {"error": f"no readings ({len(flashes)} flashes seen, {beeps} beeps heard)"}
    codec, hdr, passthrough, delay = facts
    want_hdr, want_codec = clip_key(clip).split("|")
    if BASE.get(codec, codec) != want_codec or hdr.replace(" ", "") != want_hdr:
        return {"error": f"Kodi reports {hdr}/{codec}, expected {want_hdr}/{want_codec}"}
    if not passthrough:
        return {"error": "Kodi decoded the sound itself (no passthrough)"}
    if delay != expected:
        return {"error": f"Kodi used {delay} ms, profile says {expected} ms"}
    r = play_result(got, clip["truth_ms"], man["fps"], man["period_frames"], cut_short)
    if r and "error" not in r:
        r["flash"] = round(st.median(levels))
    return r


def is_local(host):
    return host.split(":")[0] in ("127.0.0.1", "localhost")


def read_offsets(args):
    if args.ssh:
        return json.loads(subprocess.run(["ssh", "--", args.ssh, f"cat .kodi/userdata/addon_data/{ADDON}/offsets.json"],
                                         capture_output=True, text=True, check=True).stdout)
    if is_local(args.kodi) and OFFSETS.exists():
        return json.loads(OFFSETS.read_text())
    print("No saved offsets read: every format is expected to play with Kodi's audio offset at 0 ms.")
    return {"profiles": {}}


def clip_key(clip):
    """'07 HDR10 DTS-HD MA 7.1.mkv' -> 'hdr10|dtshd_ma'. The clip builder's own manifest has no key."""
    if "key" in clip:
        return clip["key"]
    pic, sound = pathlib.PurePath(clip["file"]).stem.split(" ", 2)[1:]
    codec = {"TrueHD": "truehd", "TrueHD Atmos": "truehd", "DTS-HD MA": "dtshd_ma", "E-AC3": "eac3", "AC3": "ac3", "DTS": "dca"}
    return f"{ {'DV': 'dolbyvision', 'HDR10': 'hdr10', 'SDR': 'sdr'}[pic]}|{codec[sound.rsplit(' ', 1)[0]]}"


def key_of(clip):
    hdr, codec = clip_key(clip).split("|")
    return f"{hdr}|all|{codec}|all|all"


def check(stick):
    b = stick.ask("baseline", "baseline", 20)     # the stick may set up its microphone again and repeat
    print(f"Microphone: {b['mic']}  (noise {b['mic_noise']}, {b['mic_hz']:.1f} Hz, timing jitter {b['mic_jitter_us']:.0f} us)")
    print(f"Light:      {b['light']}  (level {b['light_mean']:.0f}, noise {b['light_rms']}, {b['light_hz']:.1f} Hz, timing jitter {b['light_jitter_us']:.0f} us)")
    if b["lost"]:
        print(f"Lost data blocks: {b['lost']}")
    if not b["calibrated"]:
        print("Not calibrated yet: run 'calibrate' once.")
    return b


def test(args, stick, kodi, man):
    if kodi.playing():
        raise SystemExit("Kodi is playing something. Stop it first; I will not interrupt it.")
    b = check(stick)
    if not b["ok"] or not b["calibrated"]:
        raise SystemExit("Fix the sensor check first. Nothing was played.")
    prof = read_offsets(args)["profiles"]
    clips = [c for c in man["clips"] if not args.only or c["file"][:2] in args.only.split(",")]
    current = {c["file"]: prof.get(key_of(c), {}).get("delay_ms", 0) for c in clips}
    plays = {c["file"]: [] for c in clips}
    errors = {c["file"]: [] for c in clips}
    seat = args.seat_m / SOUND_M_PER_S * 1000
    began = time.monotonic()
    path = HERE / f"report-{time.strftime('%Y%m%d-%H%M%S')}.json"
    of_key = lambda key: [p for c in clips if key_of(c) == key for p in plays[c["file"]]]
    done = lambda c: len(plays[c["file"]]) >= MIN_PLAYS or len(errors[c["file"]]) >= 3

    def save(after=None):
        """Written after every play, so a test that ends early keeps what it measured."""
        out = profiles(clips, plays, prof, done)
        rep = {"when": time.strftime("%Y-%m-%d %H:%M:%S"), "complete": after is not None, "seat_extra_m": args.seat_m, "quick": args.quick,
               "minutes": round((time.monotonic() - began) / 60, 1), "baseline_before": b, "baseline_after": after,
               "errors": {k: v for k, v in errors.items() if v}, "profiles": out}
        tmp = path.with_suffix(".tmp")
        tmp.write_text(json.dumps(rep, indent=1))
        os.replace(tmp, path)
        return out

    # Rounds in shuffled order: consecutive plays of one format could share the same lucky or
    # unlucky start, and slow changes in the TV or soundbar would hit one format only.
    try:
        failed = 0
        for rnd in range(MAX_PLAYS):
            todo = [c for c in clips if len(errors[c["file"]]) < 3 and
                    (len(plays[c["file"]]) < MIN_PLAYS or combine(plays[c["file"]])[1] > TARGET_SE or
                     (len(plays[c["file"]]) < VARIES_PLAYS and unstable(of_key(key_of(c)))))]
            if not todo:
                break
            random.shuffle(todo)
            for c in todo:
                f = c["file"]
                try:
                    r = play_once(kodi, stick, c, man, args.clip_dir, current[f], args.quick) or {"error": "too few readings"}
                    failed = 0
                except KODI_ERRORS as x:      # a network blip costs one play, not the whole test
                    r, failed = {"error": f"Kodi: {x}"}, failed + 1
                if "error" in r:
                    errors[f].append(r["error"])
                    print(f"  round {rnd + 1}  {f[:-4]:28s} SKIPPED: {r['error']}")
                else:
                    r["ms"] = round(r["ms"] + seat, 2)
                    plays[f].append(r)
                    note = f"  MOVED during the clip ({r['drift']:+.0f} ms), using its end" if r["moved"] else ""
                    note += "  WEAK FLASH: move the light sensor closer" if r["flash"] < WEAK_FLASH else ""
                    print(f"  round {rnd + 1}  {f[:-4]:28s} {r['ms']:+7.1f} ms  (spread {r['spread']}, {r['n']}/{r['of']} readings, flash {r['flash']}){note}")
                save()
                if failed >= 3:
                    raise SystemExit("Kodi failed three times in a row. Test ended.")
        after = check(stick)
    except BaseException:
        if path.exists():
            print(f"\nTest ended early. Results so far: {path}")
        raise
    out = save(after)
    print(f"\n{'Profile':34s} {'now':>5s} {'late':>7s} {'new':>5s} {'left':>7s}")
    for o in out:
        note = f"   VARIES: plays from {o['earliest_ms']:+.1f} to {o['latest_ms']:+.1f} ms" if o["unstable"] else ""
        note += f"   {o['moved_plays']} play(s) moved during the clip" if o["moved_plays"] else ""
        note += "" if o["enough_plays"] else "   too few plays, no change proposed"
        print(f"{o['key']:34s} {o['current_ms']:5d} {o['late_ms']:+7.1f} {o['proposed_ms']:5d} {o['left_ms']:+7.1f}{note}")
    changes = sum(o["proposed_ms"] != o["current_ms"] for o in out)
    shaky = sum(o["unstable"] for o in out)
    small = "hold to approve" if changes else "nothing to do"
    if shaky:
        small = f"{shaky} vary, {small}"
    stick.show("Test done", f"{changes} change{'s' * (changes != 1)}", small)
    print(f"\n{changes} change(s) proposed, {shaky} format(s) vary from play to play. Nothing saved yet. Report: {path}")
    return path, changes


def profiles(clips, plays, prof, done):
    """Measurements so far -> one row per saved offset, with the proposed value."""
    # One saved offset can serve several clips (5.1 and 7.1): weigh them by the manifest's optional
    # "weight", for example how many films you own with each.
    rows, ready = {}, {}
    for c in clips:
        ready[key_of(c)] = ready.get(key_of(c), True) and done(c)
        if plays[c["file"]]:
            m, se, rng = combine(plays[c["file"]])
            rows.setdefault(key_of(c), []).append({"clip": c["file"][:-4], "weight": c.get("weight", 1), "late_ms": round(m, 1),
                                                   "sure_within_ms": round(se, 1) if math.isfinite(se) else None,
                                                   "play_to_play_ms": round(rng, 1), "plays": plays[c["file"]]})
    out = []
    for key, rs in rows.items():
        every = [p for r in rs for p in r["plays"]]
        late = sum(r["late_ms"] * r["weight"] for r in rs) / sum(r["weight"] for r in rs)
        cur = prof.get(key, {}).get("delay_ms", 0)
        new = propose(cur, late)
        enough = ready[key] and len(every) >= MIN_PLAYS and all(r["sure_within_ms"] is not None for r in rs)
        # Do not flip between two equally good steps because of measurement noise.
        gain = abs(late) - abs(late - (new - cur))
        if new != cur and (not enough or gain < max(3.0, *(r["sure_within_ms"] for r in rs))):
            new = cur
        lo, hi = play_range(every)
        out.append({"key": key, "current_ms": cur, "late_ms": round(late, 1), "proposed_ms": new, "left_ms": round(late - (new - cur), 1),
                    "unstable": unstable(every), "earliest_ms": round(lo, 1), "latest_ms": round(hi, 1),
                    "moved_plays": sum(p["moved"] for p in every), "enough_plays": enough, "clips": rs})
    return out


def apply(args, kodi, path):
    """Add-on off, back up, write, add-on on (it reads the file only when it starts)."""
    if not is_local(args.kodi) or args.ssh:
        raise SystemExit("Copy the report to the Kodi box and run 'apply' there, or enter the offsets by hand.")
    if not OFFSETS.exists():
        raise SystemExit(f"{OFFSETS} not found. Is Audio Offset Manager Evolved installed? Otherwise enter the offsets by hand.")
    if kodi.playing():
        raise SystemExit("Kodi is playing something. Stop it first.")
    rep = json.loads(pathlib.Path(path).read_text())
    todo = [o for o in rep["profiles"] if o["proposed_ms"] != o["current_ms"]]
    if not todo:
        print("Nothing to change.")
        return
    enable = lambda on: kodi("Addons.SetAddonEnabled", addonid=ADDON, enabled=on)
    backup = OFFSETS.with_name(f"offsets.json.bak-{time.strftime('%Y%m%d-%H%M%S')}-before-stick")
    enable(False)
    try:
        time.sleep(2)
        raw = OFFSETS.read_text()
        data = json.loads(raw)
        for o in todo:                    # the report may be old: change only what it saw
            if data["profiles"].get(o["key"], {}).get("delay_ms", 0) != o["current_ms"]:
                raise SystemExit(f"{o['key']} changed since the test. Nothing saved; test again.")
        backup.write_text(raw)
        for o in todo:
            e = data["profiles"].setdefault(o["key"], {"source": "user", "video_fps": 23.976})
            e["delay_ms"], e["updated"] = o["proposed_ms"], time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        tmp = OFFSETS.with_name("offsets.json.new")
        tmp.write_text(json.dumps(data, indent=2))
        os.replace(tmp, OFFSETS)
    finally:
        enable(True)
    print(f"Saved {len(todo)} offset(s). Backup: {backup}")
    print("Run 'test' again to confirm them on screen.")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("what", choices=["check", "calibrate", "test", "apply", "button"])
    ap.add_argument("report", nargs="?")
    ap.add_argument("--port")
    ap.add_argument("--kodi", default="127.0.0.1:8080", help="address:port of Kodi's web server (default %(default)s)")
    ap.add_argument("--user", default="kodi", help="Kodi web server user name; the password comes from the KODI_PASSWORD environment variable")
    ap.add_argument("--ssh", help="read the add-on's saved offsets from this ssh host (Kodi on another machine)")
    ap.add_argument("--clip-dir", help="folder with the clips, written the way Kodi sees it")
    ap.add_argument("--manifest", default=str(HERE / "manifest.json"))
    ap.add_argument("--only", help="clip numbers, for example 01,03")
    ap.add_argument("--seat-m", type=float, default=0.0, help="how much farther the seat is from the soundbar than the stick (metres)")
    ap.add_argument("--quick", action="store_true", help="end each play after 7 steady beeps: faster, but misses a change later in the clip")
    ap.add_argument("--yes", action="store_true", help="apply without asking")
    a = ap.parse_args()
    password = os.environ.get("KODI_PASSWORD", "")
    kodi = Kodi(a.kodi, a.user if password else "", password)
    if a.what in ("test", "button") and not a.clip_dir:
        ap.error(f"{a.what} needs --clip-dir")
    if a.what == "apply":
        if not a.report:
            ap.error("apply needs the report file")
        if not a.yes and input("Save these offsets in Kodi? (yes/no) ").strip().lower() != "yes":
            return
        apply(a, kodi, a.report)
        return
    stick = Stick(a.port)
    if a.what == "check":
        sys.exit(0 if check(stick)["ok"] else 1)
    if a.what == "calibrate":
        print("Part 1: the stick beeps to itself. Part 2: hold the light sensor against the stick's own screen.")
        r = stick.ask("calibrate", "calibration", 60)
        print(json.dumps(r, indent=1))
        sys.exit(0 if r["ok"] else 1)
    man = json.loads(pathlib.Path(a.manifest).read_text())
    if a.what == "test":
        test(a, stick, kodi, man)
        return
    print("Press the stick's button to start.")
    stick.show("Lip-sync", "ready", "press to start")
    while True:
        e = stick.wait("button", 3600)
        if not e:
            continue
        try:
            path, changes = test(a, stick, kodi, man)
        except Unplugged:
            raise
        except (SystemExit, *KODI_ERRORS) as x:
            print(x)
            stick.show("Test ended", "check", str(x)[:28])
            continue
        if changes:
            e = stick.wait("button", 600)
            if e and e["press"] == "long":
                try:
                    apply(a, kodi, path)
                    stick.show("Offsets", "saved", "press to test again")
                except (SystemExit, *KODI_ERRORS) as x:
                    print(x)
                    stick.show("Offsets", "not saved", str(x)[:28])
            else:
                stick.show("Offsets", "unchanged", "press to test again")


if __name__ == "__main__":
    main()
