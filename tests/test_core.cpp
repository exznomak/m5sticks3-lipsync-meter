// Host tests: simulated sensors with a known delay, through the real detection code.
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <thread>
#include <vector>
#include "../core/sync_core.h"
using namespace sync_core;
static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

struct Sim {
  double delay_ms = 0, mic_noise = 25, light_noise = 6, amp = 4000, contrast = 1500;
  double flicker = 0, reflect = 0, rise_us = 300, isr_late_us = 60, light_rate_err = 0.004, ambient = 3000;
  double spikes = 0, step = 0; bool falling = true; unsigned seed = 1; int events = 12;
};
struct Res { std::vector<float> d; float med = 0, mad = 0; double jitter = 0, hz = 0; };

static Res run(const Sim& s) {
  std::mt19937 g(s.seed);
  std::normal_distribution<double> N(0, 1);
  std::uniform_real_distribution<double> U(0, 1);
  const double afs = 48000 * (1 + 30e-6), lfs = 40000 * (1 + s.light_rate_err);
  const double T0 = 3.670333, P = 1.835166, dur = T0 + s.events * P + 0.5;
  SampleClock ac(48000), lc(40000);
  OnsetDetector am(mic_config(48000)), lm(light_config(40000));
  Pairer pr; Res r;
  auto late = [&] { double x = 3 + U(g) * 8; if (U(g) < 0.1) x += U(g) * s.isr_late_us * 5; return x; };
  uint64_t ai = 0, li = 0; std::vector<float> ab(240), lb(200);
  const double a0 = 0.0013, l0 = 0.0042;  // streams start at different times
  while (true) {
    double ta = a0 + (ai + 240) / afs, tl = l0 + (li + 200) / lfs;
    if (ta > dur && tl > dur) break;
    double dd;
    if (ta <= tl) {
      for (int k = 0; k < 240; k++) {
        double t = a0 + (ai + k) / afs, v = s.mic_noise * N(g) + 40 * sin(2 * M_PI * 60 * t);
        for (int e = 0; e < s.events; e++) {
          double u = t - (T0 + e * P + s.delay_ms / 1e3);
          if (u >= 0 && u < 0.04) v += s.amp * sin(2 * M_PI * 1500 * u);
          double q = u - 0.0045;
          if (q >= 0 && q < 0.04) v += s.reflect * s.amp * sin(2 * M_PI * 1500 * q);
        }
        if (s.spikes > 0 && U(g) < s.spikes / 48000) v += 2500;
        ab[k] = float(fmax(-32768, fmin(32767, v)));
      }
      ai += 240; ac.push(ai, int64_t(ta * 1e6 + late()));
      for (int k = 0; k < 240; k++) { Onset o; if (am.push(ab[k], &o) && pr.sound(ac.time_us(o.index), &dd)) r.d.push_back(float(dd / 1000)); }
    } else {
      for (int k = 0; k < 200; k++) {
        double t = l0 + (li + k) / lfs, on = 0, moved = 0;
        for (int e = 0; e < s.events; e++) {
          double u = t - (T0 + e * P);
          if (u > 0.3) moved += s.step;  // the dark level is a little different after each flash
          if (u >= -s.rise_us / 2e6 && u < 0.167) on = fmin(1, (u + s.rise_us / 2e6) / (s.rise_us / 1e6));
        }
        double v = s.ambient + moved + s.light_noise * N(g) + s.flicker * sin(2 * M_PI * 120 * t) + (s.falling ? -1 : 1) * s.contrast * on;
        lb[k] = float(fmax(0, fmin(4095, floor(v))));
      }
      li += 200; lc.push(li, int64_t(tl * 1e6 + late()));
      for (int k = 0; k < 200; k++) { Onset o; if (lm.push(lb[k], &o) && pr.light(lc.time_us(o.index), &dd)) r.d.push_back(float(dd / 1000)); }
    }
  }
  std::vector<float> v = r.d; r.med = median_inplace(v.data(), v.size());
  for (auto& x : v) x = fabsf(x - r.med);
  r.mad = 1.4826f * median_inplace(v.data(), v.size());
  r.jitter = ac.jitter_us(); r.hz = lc.hz();
  return r;
}
int main() {
  struct Case { const char* name; Sim s; double tol, spread; Res r; };
  std::vector<Case> cs;
  auto add = [&](const char* n, double tol, double sp, std::function<void(Sim&)> f) { Sim s; s.delay_ms = 50; f(s); cs.push_back({n, s, tol, sp, {}}); };
  for (double d : {0.0, 22.0, 83.0, 156.0, -86.0, 300.0, -300.0}) add("delay", 0.3, 0.1, [=](Sim& s) { s.delay_ms = d; });
  add("quiet beep", 0.3, 0.15, [](Sim& s) { s.amp = 600; });
  add("clipping beep", 0.3, 0.1, [](Sim& s) { s.amp = 60000; });
  add("strong reflection", 0.3, 0.1, [](Sim& s) { s.reflect = 0.9; });
  add("noisy room", 0.4, 0.2, [](Sim& s) { s.mic_noise = 120; s.amp = 3000; });
  add("clicks in the room", 0.3, 0.1, [](Sim& s) { s.spikes = 4; });
  add("lamp flicker", 0.4, 0.3, [](Sim& s) { s.flicker = 40; s.contrast = 900; });
  add("rising light output", 0.3, 0.1, [](Sim& s) { s.falling = false; s.ambient = 300; });
  add("dim flash", 0.3, 0.2, [](Sim& s) { s.contrast = 250; });
  add("very dim flash", 0.4, 0.4, [](Sim& s) { s.contrast = 60; s.light_noise = 8; });
  add("weakest flash", 0.5, 0.5, [](Sim& s) { s.contrast = 8; s.light_noise = 4; });
  add("dark level moves", 0.5, 0.5, [](Sim& s) { s.contrast = 60; s.light_noise = 4; s.step = 10; });
  add("slow sensor (2 ms)", 0.4, 0.1, [](Sim& s) { s.rise_us = 2000; });
  add("late interrupts", 0.3, 0.1, [](Sim& s) { s.isr_late_us = 400; });
  const size_t named = cs.size();
  for (unsigned k = 0; k < 40; k++) add("play", 0.3, 0.1, [=](Sim& s) { s.seed = 100 + k; });
  Sim dark, mute; dark.contrast = 0; dark.spikes = 4; mute.amp = 0; mute.spikes = 4;
  cs.push_back({"no flash", dark, 0, 0, {}}); cs.push_back({"no beep", mute, 0, 0, {}});

  std::vector<std::thread> th;
  const unsigned T = 8;  // leave some cores for the user
  for (unsigned w = 0; w < T; w++) th.emplace_back([&, w] { for (size_t i = w; i < cs.size(); i += T) cs[i].r = run(cs[i].s); });
  for (auto& t : th) t.join();

  float lo = 1e9, hi = -1e9;
  for (size_t i = 0; i + 2 < cs.size(); i++) {
    const Case& c = cs[i];
    if (i < named) printf("%-20s true %7.2f  got %7.2f  err %+5.2f  spread %.3f ms  n=%zu\n", c.name, c.s.delay_ms, c.r.med, c.r.med - c.s.delay_ms, c.r.mad, c.r.d.size());
    else { lo = fminf(lo, c.r.med); hi = fmaxf(hi, c.r.med); }
    CHECK(int(c.r.d.size()) == c.s.events, "%s: %zu events", c.name, c.r.d.size());
    CHECK(fabs(c.r.med - c.s.delay_ms) < c.tol, "%s: median %.3f", c.name, c.r.med);
    CHECK(c.r.mad < c.spread, "%s: spread %.3f", c.name, c.r.mad);
    CHECK(fabs(c.r.hz - 40160) < 2, "%s: light rate %.1f", c.name, c.r.hz);
  }
  for (size_t i = cs.size() - 2; i < cs.size(); i++) CHECK(cs[i].r.d.empty(), "%s: %zu false events", cs[i].name, cs[i].r.d.size());
  printf("40 plays: range %.3f ms\n", hi - lo);
  CHECK(hi - lo < 0.15, "range %.3f", hi - lo);
  if (fails) printf("%d FAILED\n", fails); else puts("all passed");
  return fails != 0;
}
