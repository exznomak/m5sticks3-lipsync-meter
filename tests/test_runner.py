"""Runner tests with a pretend Kodi and stick. Nothing here touches a real Kodi."""
import json, pathlib, queue, random, sys, tempfile, types, unittest, urllib.error
from unittest import mock
ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "runner"))
import lipsync as L

FPS, PER, N = [24000, 1001], 44, 12
P = PER * 1001 / 24000


def events(ms, truth, noise=0.3, drop=(), rng=random.Random(1)):
    return [(100 + k * P + rng.gauss(0, 2e-5), ms + truth[k] + rng.gauss(0, noise)) for k in range(N) if k not in drop]


class Stats(unittest.TestCase):
    truth = [round(-1.2 + 0.5 * k, 2) for k in range(N)]     # like the DTS-HD clips

    def test_known_delay(self):
        for d in (-86, 0, 22, 156):
            r = L.play_result(events(d, self.truth), self.truth, FPS, PER)
            self.assertAlmostEqual(r["ms"], d, delta=0.5)

    def test_missing_readings_keep_their_place(self):
        r = L.play_result(events(50, self.truth, 0.05, drop=(3, 4, 7)), self.truth, FPS, PER)
        self.assertAlmostEqual(r["ms"], 50, delta=0.3)

    def test_missing_start_costs_half_a_ms_at_most(self):
        r = L.play_result(events(50, self.truth, 0.05, drop=(0, 1)), self.truth, FPS, PER)
        self.assertLess(abs(r["ms"] - 50), 1.1)

    def test_wild_readings_dropped(self):
        e = events(50, self.truth); e[5] = (e[5][0], 300); e[9] = (e[9][0], -200)
        self.assertAlmostEqual(L.play_result(e, self.truth, FPS, PER)["ms"], 50, delta=0.6)

    def test_stutter_is_refused(self):
        e = events(50, self.truth); e = e[:6] + [(t + 0.4, d) for t, d in e[6:]]
        self.assertIn("error", L.play_result(e, self.truth, FPS, PER))

    def test_kodi_menu_noise_ignored(self):
        e = [(97.31, 210.0), (98.6, -40.0)] + events(50, self.truth, 0.05)
        self.assertAlmostEqual(L.play_result(e, self.truth, FPS, PER)["ms"], 50, delta=0.3)

    def test_key_from_file_name(self):
        for c in json.loads((ROOT / "runner/manifest.json").read_text())["clips"]:
            self.assertEqual(L.clip_key({"file": c["file"]}), c["key"])

    def test_no_addon_means_no_profiles(self):
        with mock.patch.object(L, "OFFSETS", pathlib.Path("does-not-exist")), mock.patch("builtins.print"):
            self.assertEqual(L.read_offsets(args()), {"profiles": {}})
            with self.assertRaises(SystemExit): L.apply(args(), None, "x")

    def test_password_is_sent(self):
        self.assertEqual(L.Kodi("h:1", "kodi", "pw").headers["Authorization"], "Basic a29kaTpwdw==")
        self.assertNotIn("Authorization", L.Kodi("h:1").headers)

    def test_jump_during_the_clip_is_reported(self):
        flat = [0.0] * N
        for late in (4, 5, 6):                                # the last beeps come 50 ms later
            r = L.play_result([(t, d + 50 * (k >= N - late)) for k, (t, d) in enumerate(events(10, flat))], flat, FPS, PER)
            self.assertTrue(r["moved"]); self.assertAlmostEqual(r["ms"], 60, delta=1); self.assertAlmostEqual(r["drift"], 50, delta=1)
        r = L.play_result([(t, d - 10 * k) for k, (t, d) in enumerate(events(-80, flat))], flat, FPS, PER)
        self.assertTrue(r["moved"])                           # slow drift

    def test_steady_play_is_not_called_moved(self):
        for drop in ((), (3, 4, 7), (0, 1)):
            self.assertFalse(L.play_result(events(50, self.truth, drop=drop), self.truth, FPS, PER)["moved"])
        e = events(50, self.truth); e[5] = (e[5][0], 300); e[9] = (e[9][0], -200)
        self.assertFalse(L.play_result(e, self.truth, FPS, PER)["moved"])

    def test_quick_ends_only_when_steady(self):
        e = events(50, self.truth)
        self.assertFalse(L.settled(e[:6], self.truth, P))
        self.assertTrue(L.settled(e[:7], self.truth, P))
        self.assertAlmostEqual(L.play_result(e[:7], self.truth, FPS, PER, cut_short=True)["ms"], 50, delta=0.5)
        e[5] = (e[5][0], e[5][1] + 30)
        self.assertFalse(L.settled(e[:7], self.truth, P))

    def test_too_few(self):
        self.assertIsNone(L.play_result(events(50, self.truth)[:4], self.truth, FPS, PER))

    def test_propose(self):
        self.assertEqual([L.propose(75, x) for x in (0, 12, 13, -13, 30, -60)], [75, 75, 100, 50, 100, 25])

    def test_variable_format_gets_more_plays(self):
        steady = L.combine([{"ms": m} for m in (20.1, 20.6, 19.8)])
        jumpy = L.combine([{"ms": m} for m in (-20, 15, 30)])
        self.assertLess(steady[1], L.TARGET_SE)
        self.assertGreater(jumpy[1], L.TARGET_SE)

    def test_one_far_play_is_not_hidden(self):
        plays = [{"ms": m} for m in (10, 12, 11, 50)]
        self.assertTrue(L.unstable(plays))
        self.assertEqual(L.play_range(plays), (10, 50))
        self.assertFalse(L.unstable([{"ms": m} for m in (10, 12, 11, 34)]))
        self.assertFalse(L.unstable([]))

    def test_two_lucky_plays_are_not_enough(self):
        self.assertGreater(L.combine([{"ms": 20}, {"ms": 22}])[1], L.TARGET_SE)


class FakeStick:
    def __init__(s): s.q = __import__("queue").Queue(); s.shown = []; s.ok = True
    def ask(s, cmd, ev, t):
        s.q.queue.clear()                                     # like the real one
        if cmd == "baseline":
            return dict(ev=ev, ok=s.ok, calibrated=True, mic="ok", light="ok" if s.ok else "not connected", mic_noise=9.0, mic_hz=48000.0, mic_jitter_us=20,
                        light_mean=4000, light_rms=5.0, light_hz=40000.0, light_jitter_us=20, lost=0)
        return {"ev": ev}
    def show(s, *a): s.shown.append(a)


class FakeKodi:
    """Each format has a true lateness; the saved offset moves it, as on the real system."""
    def __init__(s, stick, man, late, prof, jitter):
        s.stick, s.man, s.late, s.prof, s.jit, s.now, s.calls = stick, man, late, prof, jitter, None, []
        s.rng = random.Random(7)
    def __call__(s, m, **k):
        s.calls.append(m)
        if m == "Player.Open":
            f = k["item"]["file"].split("/")[-1]
            s.now = next(c for c in s.man["clips"] if c["file"] == f)
            ms = s.late[s.now["key"]] - s.delay_ms() + s.rng.gauss(0, s.jit.get(s.now["key"], 1))
            for t, d in events(ms, s.now["truth_ms"], rng=s.rng):
                s.stick.q.put({"ev": "flash", "t_us": t * 1e6, "level": s.level}); s.stick.q.put({"ev": "delay", "ms": d})
    def playing(s): return [{"playerid": 1}] if s.now else []
    film, level = None, 200
    def file(s): return "/x/" + s.now["file"] if s.now else None
    def stop_only(s, path):
        if s.film: raise SystemExit("film")
        assert path.endswith(s.now["file"]); s.now = None
    def codec(s): h, c = s.now["key"].split("|"); return c, h, True
    def delay_ms(s): return s.prof.get(L.key_of(s.now), {}).get("delay_ms", 0)


def args(**k):
    return types.SimpleNamespace(**{**dict(only=None, quick=False, seat_m=0.0, clip_dir="/x", kodi="127.0.0.1:8080", ssh=None), **k})


class Whole(unittest.TestCase):
    def setUp(self):
        self.man = json.loads((ROOT / "runner/manifest.json").read_text())
        self.d = pathlib.Path(tempfile.mkdtemp())
        keys = sorted({c["key"] for c in self.man["clips"]})
        self.prof = {f"{k.split('|')[0]}|all|{k.split('|')[1]}|all|all": {"delay_ms": 75, "source": "user"} for k in keys}
        self.late = {k: 60 + 7 * i for i, k in enumerate(keys)}
        self.stick = FakeStick()
        (self.d / "offsets.json").write_text(json.dumps({"profiles": self.prof, "version": 3}))
        for p in (mock.patch.object(L, "HERE", self.d), mock.patch.object(L, "OFFSETS", self.d / "offsets.json"), mock.patch("builtins.print"), mock.patch.object(L.time, "sleep")):
            p.start(); self.addCleanup(p.stop)

    def kodi(self, jitter={}): return FakeKodi(self.stick, self.man, self.late, self.prof, jitter)

    def test_every_format_ends_within_half_a_step(self):
        k = self.kodi()
        path, n = L.test(args(), self.stick, k, self.man)
        rep = json.loads(path.read_text())
        self.assertEqual(len(rep["profiles"]), len(self.late))
        for o in rep["profiles"]:
            h, _, c, *_ = o["key"].split("|")
            self.assertLess(abs(self.late[f"{h}|{c}"] - o["proposed_ms"]), 12.5 + 3)
        self.assertEqual(json.loads((self.d / "offsets.json").read_text())["profiles"], self.prof, "test must not save")
        L.apply(args(), k, path)
        saved = json.loads((self.d / "offsets.json").read_text())["profiles"]
        for o in rep["profiles"]: self.assertEqual(saved[o["key"]]["delay_ms"], o["proposed_ms"])
        self.assertEqual(len(list(self.d.glob("*.bak-*"))), 1)
        self.assertEqual(k.calls[-1], "Addons.SetAddonEnabled")

    def test_jumpy_format_is_played_more(self):
        path, _ = L.test(args(), self.stick, self.kodi({"hdr10|dtshd_ma": 25}), self.man)
        n = {c["clip"]: len(c["plays"]) for o in json.loads(path.read_text())["profiles"] for c in o["clips"]}
        self.assertEqual(n["01 DV TrueHD Atmos 7.1"], L.MIN_PLAYS)
        self.assertGreater(n["07 HDR10 DTS-HD MA 7.1"], L.MIN_PLAYS)

    def test_varying_format_gets_its_middle(self):
        k = self.kodi(); n = {}; real = L.play_once
        def play(kodi, stick, clip, *a):          # clip 09: only its third play is 45 ms later
            r = real(kodi, stick, clip, *a); n[clip["file"]] = n.get(clip["file"], 0) + 1
            if clip["file"].startswith("09") and n[clip["file"]] == 3: r["ms"] += 45
            return r
        self.late["sdr|ac3"] = 200
        with mock.patch.object(L, "play_once", play):
            path, _ = L.test(args(), self.stick, k, self.man)
        rep = {o["key"]: o for o in json.loads(path.read_text())["profiles"]}
        bad = rep["sdr|all|ac3|all|all"]
        self.assertTrue(bad["unstable"])
        self.assertGreater(bad["latest_ms"] - bad["earliest_ms"], 40)
        self.assertEqual(bad["proposed_ms"], 200)
        self.assertLess(n["09 SDR AC3 5.1.mkv"], L.MAX_PLAYS)  # more plays cannot make it steady again
        self.assertEqual([o["key"] for o in rep.values() if o["unstable"]], [bad["key"]])
        self.assertIn("1 vary", self.stick.shown[-1][2])
        L.apply(args(), k, path)
        saved = json.loads((self.d / "offsets.json").read_text())["profiles"]
        self.assertEqual(saved[bad["key"]]["delay_ms"], 200)

    def run_with(self, fault, k=None):
        """The whole test with a fault injected: fault(play number) may raise."""
        n, real, k = [0], L.play_once, k or self.kodi()
        def play(*a):
            n[0] += 1; fault(n[0]); return real(*a)
        with mock.patch.object(L, "play_once", play):
            return L.test(args(), self.stick, k, self.man)

    def test_early_end_keeps_results(self):
        for exc in (SystemExit("film"), KeyboardInterrupt(), L.Unplugged("gone")):
            for f in self.d.glob("report-*"): f.unlink()
            def fault(i):
                if i == 44: raise exc
            with self.assertRaises(type(exc)): self.run_with(fault)
            rep = json.loads(next(self.d.glob("report-*.json")).read_text())
            self.assertFalse(rep["complete"])
            self.assertEqual(sum(len(c["plays"]) for o in rep["profiles"] for c in o["clips"]), 43)

    def test_early_end_proposes_nothing_from_few_plays(self):
        self.late = {c: 300 for c in self.late}
        def fault(i):
            if i == 20: raise KeyboardInterrupt
        with self.assertRaises(KeyboardInterrupt): self.run_with(fault)
        rep = json.loads(next(self.d.glob("report-*.json")).read_text())
        for o in rep["profiles"]:
            if not o["enough_plays"]: self.assertEqual(o["proposed_ms"], o["current_ms"])
        self.assertTrue(any(not o["enough_plays"] for o in rep["profiles"]))

    def test_one_network_error_costs_one_play(self):
        def fault(i):
            if i == 10: raise urllib.error.URLError("timed out")
        path, _ = self.run_with(fault)
        rep = json.loads(path.read_text())
        self.assertTrue(rep["complete"]); self.assertEqual(sum(map(len, rep["errors"].values())), 1)

    def test_clip_ending_while_it_is_stopped(self):
        def fault(i):
            if i == 10: [][0]                                 # no player left between two questions to Kodi
        path, _ = self.run_with(fault)
        self.assertTrue(json.loads(path.read_text())["complete"])

    def test_dead_kodi_ends_the_test(self):
        n = []
        def fault(i): n.append(i); raise urllib.error.URLError("timed out")
        with self.assertRaises(SystemExit): self.run_with(fault)
        self.assertEqual(len(n), 3)

    def test_quick_gives_the_same_offsets(self):
        k = self.kodi(); path, _ = L.test(args(quick=True), self.stick, k, self.man)
        for o in json.loads(path.read_text())["profiles"]:
            h, _, c, *_ = o["key"].split("|")
            self.assertLess(abs(self.late[f"{h}|{c}"] - o["proposed_ms"]), 12.5 + 3)
            for x in o["clips"]:
                for p in x["plays"]: self.assertEqual(p["of"], L.QUICK_READINGS - L.SETTLE_READINGS)

    def test_flash_strength_is_reported(self):
        k = self.kodi(); k.level = 9; path, _ = L.test(args(), self.stick, k, self.man)
        self.assertEqual(json.loads(path.read_text())["profiles"][0]["clips"][0]["plays"][0]["flash"], 9)
        self.assertTrue(any("WEAK FLASH" in str(c) for c in print.call_args_list))

    def test_own_leftover_clip_is_stopped_but_a_film_is_not(self):
        c = self.man["clips"][0]; k = self.kodi(); k.now = self.man["clips"][1]
        self.assertIn("ms", L.play_once(k, self.stick, c, self.man, "/x", 75))
        for film in ("/films/a.mkv", ""):                     # Kodi gives no path for some streams
            k = self.kodi(); k.now = c; k.file = lambda: film; k.calls.clear()
            with self.assertRaises(SystemExit): L.play_once(k, self.stick, c, self.man, "/x", 75)
            self.assertNotIn("Player.Open", k.calls)

    def button(self, test):
        """Hands-free mode: two presses, then Ctrl+C."""
        presses = iter([1, 2])
        def wait(ev, t):
            if next(presses, None) is None: raise KeyboardInterrupt
            return {"ev": "button", "press": "short"}
        self.stick.wait = wait
        with mock.patch.object(L, "Stick", lambda p: self.stick), mock.patch.object(L, "test", test), \
             mock.patch.object(sys, "argv", ["lipsync.py", "button", "--clip-dir", "/x", "--manifest", str(ROOT / "runner/manifest.json")]): L.main()

    def test_button_mode_survives_a_kodi_error(self):
        n = []
        def test(*a): n.append(1); raise urllib.error.URLError("timed out")
        with self.assertRaises(KeyboardInterrupt): self.button(test)
        self.assertEqual(len(n), 2)

    def test_button_mode_ends_when_the_stick_is_gone(self):
        def test(*a): raise L.Unplugged("gone")
        with self.assertRaises(L.Unplugged): self.button(test)

    def test_unplugged_is_never_missed(self):
        s = L.Stick.__new__(L.Stick); s.q = queue.Queue(); s.gone = False; s._write = mock.Mock(side_effect=OSError)
        with self.assertRaises(L.Unplugged): s.ask("stop", "stopped", 1)
        s._write = mock.Mock()                                # stays known, also if the message was already read
        with self.assertRaises(L.Unplugged): s.ask("stop", "stopped", 1)

    def test_bad_sensor_plays_nothing(self):
        self.stick.ok = False; k = self.kodi()
        with self.assertRaises(SystemExit): L.test(args(), self.stick, k, self.man)
        self.assertNotIn("Player.Open", k.calls)

    def test_never_interrupts_a_film(self):
        k = self.kodi(); k.now = self.man["clips"][0]
        with self.assertRaises(SystemExit): L.test(args(), self.stick, k, self.man)
        self.assertNotIn("Player.Open", k.calls)

    def test_film_started_during_test_is_left_alone(self):
        for playing, stopped in (("/x/clip.mkv", True), ("/films/a.mkv", False)):
            k, calls = L.Kodi("none"), []
            def call(self, m, **a):
                calls.append(m)
                return {"Player.GetActivePlayers": [{"playerid": 1}], "Player.GetItem": {"item": {"file": playing}}}.get(m, "OK")
            with mock.patch.object(L.Kodi, "__call__", call):
                if stopped: k.stop_only("/x/clip.mkv")
                else:
                    with self.assertRaises(SystemExit): k.stop_only("/x/clip.mkv")
            self.assertEqual("Player.Stop" in calls, stopped)

    def test_clip_that_ends_during_the_stop_keeps_its_play(self):
        for gone in ("empty", "error"):
            k, asked = L.Kodi("none"), []
            def call(self, m, **a):
                asked.append(m)
                if m == "Player.GetActivePlayers": return [{"playerid": 1}] if asked.count(m) == 1 else []
                if gone == "error": raise RuntimeError("no player")
                return {"item": {}}
            with mock.patch.object(L.Kodi, "__call__", call): k.stop_only("/x/clip.mkv")
            self.assertNotIn("Player.Stop", asked)

    def test_old_report_is_refused(self):
        k = self.kodi(); path, _ = L.test(args(), self.stick, k, self.man)
        d = json.loads((self.d / "offsets.json").read_text())
        for e in d["profiles"].values(): e["delay_ms"] = 10
        (self.d / "offsets.json").write_text(json.dumps(d))
        with self.assertRaises(SystemExit): L.apply(args(), k, path)
        self.assertEqual(json.loads((self.d / "offsets.json").read_text()), d)
        self.assertEqual(k.calls[-1], "Addons.SetAddonEnabled", "add-on must be switched back on")


if __name__ == "__main__":
    unittest.main()
