// Timing core shared by the StickS3 firmware and the host tools/tests.
// Header only, no allocation, no platform calls.
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>

namespace sync_core {

// Maps a sample index to microseconds.
// Each DMA block is stamped in its interrupt. Interrupts can only be late, never
// early, so the earliest stamp (relative to the sample count) in a window is the
// best one. The sample rate is learned because the chip's dividers are not exact.
class SampleClock {
 public:
  explicit SampleClock(double nominal_hz = 48000) { reset(nominal_hz); }
  void reset(double nominal_hz) {
    period_ = 1e6 / nominal_hz;
    n_ = 0;
    anchor_set_ = false;
  }
  // end_index: index just past the block's last sample.
  void push(uint64_t end_index, int64_t t_us) {
    if (!anchor_set_) {
      anchor_set_ = true;
      anchor_i_ = end_index;
      anchor_t_ = t_us;
      anchor_blocks_ = 0;
    } else if (anchor_blocks_ < kAnchorBlocks) {
      // Take the earliest-looking stamp of the first blocks as the anchor.
      double late = double(t_us - anchor_t_) - double(end_index - anchor_i_) * period_;
      if (late < 0) { anchor_i_ = end_index; anchor_t_ = t_us; }
      anchor_blocks_++;
    }
    idx_[n_ % kWindow] = end_index;
    t_[n_ % kWindow] = t_us;
    n_++;
    // Re-estimate the rate once enough time has passed (jitter/span < 10 ppm).
    if (n_ % kWindow == 0 && t_us - anchor_t_ > 2000000) {
      size_t b = best();
      double p = double(t_[b] - anchor_t_) / double(idx_[b] - anchor_i_);
      if (fabs(p / period_ - 1) < 0.05) period_ = p;
    }
  }
  bool ready() const { return n_ >= kWindow; }
  double period_us() const { return period_; }
  double hz() const { return 1e6 / period_; }
  // Capture time of a (fractional) sample index.
  double time_us(double index) const {
    size_t b = best();
    return double(t_[b]) - (double(idx_[b]) - index) * period_;
  }
  // Spread between the earliest and latest stamp in the window.
  double jitter_us() const {
    double lo = 1e18, hi = -1e18;
    for (size_t i = 0; i < count(); i++) {
      double r = resid(i);
      if (r < lo) lo = r;
      if (r > hi) hi = r;
    }
    return count() ? hi - lo : 0;
  }

 private:
  static constexpr size_t kWindow = 32;
  static constexpr int kAnchorBlocks = 32;
  size_t count() const { return n_ < kWindow ? size_t(n_) : kWindow; }
  double resid(size_t i) const {
    return double(t_[i] - t_[0]) - (double(idx_[i]) - double(idx_[0])) * period_;
  }
  size_t best() const {
    size_t b = 0;
    double lo = 1e18;
    for (size_t i = 0; i < count(); i++) {
      double r = resid(i);
      if (r < lo) { lo = r; b = i; }
    }
    return b;
  }
  double period_;
  uint64_t n_ = 0;
  bool anchor_set_ = false;
  uint64_t anchor_i_ = 0;
  int64_t anchor_t_ = 0;
  int anchor_blocks_ = 0;
  uint64_t idx_[kWindow];
  int64_t t_[kWindow];
};

struct Onset {
  double index;  // fractional sample index of the edge
  float peak;    // level reached
  float noise;   // level before the edge
};

struct OnsetConfig {
  float fs;
  bool highpass;       // true: microphone (AC). false: light (step against baseline)
  float cutoff_hz;     // high-pass corner for the microphone
  float min_level;     // never trigger below this
  float noise_factor;  // trigger at noise * factor
  float edge_fraction; // edge = this fraction of the settled peak
  float peak_ms;       // look this long after the trigger for the peak
  float hold_ms;       // ignore everything this long after an edge
  float rearm_ms;      // must stay quiet this long before the next edge
  int smooth;          // average this many samples (1 = off, 64 at most); the shift is corrected
};

inline OnsetConfig mic_config(float fs) {
  return {fs, true, 400.f, 60.f, 8.f, 0.30f, 4.f, 700.f, 150.f, 1};
}
// A photodiode board may move only a few ADC steps in a dim picture: average 1.6 ms so those still count.
inline OnsetConfig light_config(float fs) {
  return {fs, false, 0.f, 4.f, 6.f, 0.50f, 6.f, 400.f, 100.f, 64};
}

// Finds the start of a beep or a flash. The trigger is only a coarse alarm; the
// reported edge is where the level crosses a fraction of that event's own peak,
// so loudness and brightness do not move the result.
class OnsetDetector {
 public:
  explicit OnsetDetector(const OnsetConfig& c) { configure(c); }
  void configure(const OnsetConfig& c) {
    c_ = c;
    // Two cascaded one-pole high-passes: less than 0.1 ms effect on a beep edge.
    hp_a_ = c.highpass ? expf(-2.f * float(M_PI) * c.cutoff_hz / c.fs) : 0.f;
    noise_a_ = 1.f / (0.100f * c.fs);
    base_a_ = 1.f / (0.050f * c.fs);
    post_ = size_t(c.peak_ms * c.fs / 1000.f);
    if (post_ > kHist / 2) post_ = kHist / 2;
    hold_ = uint64_t(c.hold_ms * c.fs / 1000.f);
    rearm_ = uint64_t(c.rearm_ms * c.fs / 1000.f);
    reset(0);
  }
  void reset(uint64_t next_index) {
    i_ = next_index;
    start_ = next_index;
    x1_ = y1_ = y2_ = 0;
    noise_ = 0;
    base_ = 0;
    primed_ = false;
    sum_ = 0;
    state_ = kSettle;
    quiet_ = 0;
  }
  float noise() const { return noise_; }
  float baseline() const { return base_; }

  // Returns true when an edge was found; `out` then holds it.
  bool push(float x, Onset* out) {
    if (!primed_) {
      primed_ = true;
      base_ = x;
      x1_ = x;
      for (float& b : box_) b = x;
      sum_ = x * c_.smooth;
    }
    if (c_.smooth > 1) {
      float& old = box_[i_ % uint64_t(c_.smooth)];
      sum_ += x - old;
      old = x;
      x = sum_ / c_.smooth;
    }
    float level;
    if (c_.highpass) {
      float y = hp_a_ * (y1_ + x - x1_);
      x1_ = x;
      float z = hp_a_ * (y2_ + y - y1_);
      y1_ = y;
      y2_ = z;
      level = fabsf(z);
    } else {
      level = fabsf(x - base_);
    }
    hist_[i_ % kHist] = level;
    uint64_t now = i_++;
    const float thr = fmaxf(c_.min_level, noise_ * c_.noise_factor);
    switch (state_) {
      case kSettle:  // learn the baseline before trusting anything
        track(x, level, 8.f);
        if (now - start_ > uint64_t(0.5f * c_.fs)) state_ = kArmed;
        return false;
      case kArmed:
        if (level > thr) {
          state_ = kPeak;
          trig_ = now;
          trig_noise_ = noise_;
          return false;
        }
        track(x, level, 1.f);
        return false;
      case kPeak:
        if (now - trig_ < post_) return false;
        if (!refine(out)) {  // a click or noise spike: carry on listening at once
          state_ = kArmed;
          return false;
        }
        state_ = kHold;
        until_ = now + hold_;
        return true;
      case kHold:
        if (now < until_) return false;
        // The light baseline may have moved for good (room light switched). Learn it again soon enough
        // to be ready for the next flash.
        if (!c_.highpass && now > until_ + uint64_t(0.4f * c_.fs)) { reset(i_); return false; }
        if (level > thr) { quiet_ = 0; if (c_.highpass) noise_ += (level - noise_) * noise_a_ * 0.1f; return false; }
        if (++quiet_ > rearm_) { quiet_ = 0; state_ = kArmed; }
        return false;
    }
    return false;
  }

 private:
  static constexpr size_t kHist = 1024;  // power of two
  enum State { kSettle, kArmed, kPeak, kHold };
  void track(float x, float level, float speed) {
    noise_ += (level - noise_) * noise_a_ * speed;
    if (!c_.highpass) base_ += (x - base_) * base_a_ * speed;
  }
  bool refine(Onset* out) {
    float peak = 0;
    for (uint64_t k = trig_; k < i_; k++) peak = fmaxf(peak, hist_[k % kHist]);
    const float edge = peak * c_.edge_fraction;
    if (edge <= trig_noise_ * 2.f) return false;
    // A beep or flash lasts; a spike does not.
    size_t above = 0;
    for (uint64_t k = trig_; k < i_; k++) above += hist_[k % kHist] >= edge;
    if (above * 3 < i_ - trig_) return false;
    // First sample at or above the edge level, starting a little before the trigger.
    uint64_t back = uint64_t(0.002f * c_.fs);
    if (back > kHist / 4) back = kHist / 4;
    uint64_t k = trig_ > start_ + back ? trig_ - back : start_ + 1;
    for (; k < i_; k++) {
      if (hist_[k % kHist] < edge) continue;
      float a = hist_[(k - 1) % kHist], b = hist_[k % kHist];
      double frac = (b > a && a < edge) ? double((edge - a) / (b - a)) : 1.0;
      *out = {double(k) - 1.0 + frac - 0.5 * (c_.smooth - 1), peak, trig_noise_};
      return true;
    }
    return false;
  }
  OnsetConfig c_;
  float hp_a_, noise_a_, base_a_;
  size_t post_;
  uint64_t hold_, rearm_, i_, start_, trig_ = 0, until_ = 0, quiet_ = 0;
  float x1_, y1_, y2_, noise_, base_, trig_noise_ = 0;
  bool primed_;
  State state_;
  float hist_[kHist];
  float box_[64], sum_ = 0;
};

// Joins each flash with the nearest beep.
// delay > 0: sound is late.
class Pairer {
 public:
  explicit Pairer(double max_us = 600000) : max_(max_us) {}
  void reset() { have_l_ = have_a_ = false; }
  bool light(double t, double* delay_us) { l_ = t; have_l_ = true; return pair(delay_us); }
  bool sound(double t, double* delay_us) { a_ = t; have_a_ = true; return pair(delay_us); }

 private:
  bool pair(double* d) {
    if (!have_l_ || !have_a_) return false;
    double x = a_ - l_;
    if (fabs(x) > max_) {  // keep only the newer one
      if (x > 0) have_l_ = false; else have_a_ = false;
      return false;
    }
    have_l_ = have_a_ = false;
    *d = x;
    return true;
  }
  double max_, l_ = 0, a_ = 0;
  bool have_l_ = false, have_a_ = false;
};

// Median and spread (scaled MAD, comparable with a standard deviation).
inline float median_inplace(float* v, size_t n) {
  for (size_t i = 1; i < n; i++) {
    float x = v[i];
    size_t j = i;
    for (; j > 0 && v[j - 1] > x; j--) v[j] = v[j - 1];
    v[j] = x;
  }
  return n == 0 ? 0 : (n & 1 ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]));
}

// Running facts for the sensor baseline check.
struct Baseline {
  uint32_t n = 0, clipped = 0;
  float min = 1e9f, max = -1e9f;
  double mean = 0, m2 = 0;
  void push(float x, float lo, float hi) {
    n++;
    double d = x - mean;
    mean += d / n;
    m2 += d * (x - mean);
    if (x < min) min = x;
    if (x > max) max = x;
    if (x <= lo || x >= hi) clipped++;
  }
  float rms() const { return n > 1 ? float(sqrt(m2 / (n - 1))) : 0; }
  float clipped_pct() const { return n ? 100.f * clipped / n : 0; }
};

}  // namespace sync_core
