// Lip-sync meter for the M5StickS3.
//
// Two free-running streams, each stamped in its DMA interrupt with the same clock:
//   microphone  ES8311 codec -> I2S, 48 kHz stereo (one slot carries a copy of what the speaker plays)
//   light       photodiode board AO -> G1 -> ADC, 40 kHz
// No Wi-Fi: it would add noise and late interrupts. Talks JSON lines over USB.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <M5Unified.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_continuous.h"
#include "esp_rom_gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "soc/gpio_sig_map.h"
#include "soc/gpio_struct.h"
#include "sync_core.h"

using namespace sync_core;

// ---------- hardware ----------
constexpr gpio_num_t kMclk = GPIO_NUM_18, kBclk = GPIO_NUM_17, kWs = GPIO_NUM_15, kDout = GPIO_NUM_14, kDin = GPIO_NUM_16;
constexpr gpio_num_t kLightPin = GPIO_NUM_1;  // Hat2 pin 7
constexpr adc_channel_t kLightCh = ADC_CHANNEL_0;
constexpr gpio_num_t kBacklight = GPIO_NUM_38;
constexpr uint8_t kCodec = 0x18, kPmic = 0x6E, kPmicOut = 0x11, kAmpBit = 0x08;
constexpr int kMicHz = 48000, kLightHz = 40000;
constexpr int kMicBlock = 240, kLightBlock = 200;  // 5 ms each

// ---------- USB output ----------
// Never blocks for long, also when the stick runs from a plain charger.
static void __attribute__((format(printf, 1, 2))) out(const char* fmt, ...) {
  static char buf[768];  // main task only
  va_list a;
  va_start(a, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, a);
  va_end(a);
  if (n > int(sizeof buf) - 1) n = sizeof buf - 1;
  if (n > 0 && usb_serial_jtag_is_connected()) usb_serial_jtag_write_bytes(buf, n, pdMS_TO_TICKS(50));
}

// ---------- interrupt -> task ----------
template <typename T, int N>
struct Block { int64_t t_us; uint64_t end; T data[N]; };

// One writer (interrupt), one reader (task). A lost block is counted, never hidden.
template <typename B, int SIZE>
struct Ring {
  B b[SIZE];
  volatile uint32_t head = 0, tail = 0, lost = 0;
  B* IRAM_ATTR reserve() { return head - tail < SIZE ? &b[head % SIZE] : nullptr; }
  void IRAM_ATTR commit() { __atomic_store_n(&head, head + 1, __ATOMIC_RELEASE); }
  B* peek() { return __atomic_load_n(&head, __ATOMIC_ACQUIRE) == tail ? nullptr : &b[tail % SIZE]; }
  void pop() { __atomic_store_n(&tail, tail + 1, __ATOMIC_RELEASE); }
};
using MicBlock = Block<int16_t, kMicBlock * 2>;
using LightBlock = Block<uint16_t, kLightBlock>;
static Ring<MicBlock, 16> g_mic;
static Ring<LightBlock, 16> g_light;
static uint64_t g_mic_n = 0, g_light_n = 0;  // touched only by the interrupts
static TaskHandle_t g_worker;
static i2s_chan_handle_t g_tx, g_rx;
static adc_continuous_handle_t g_adc;

static bool IRAM_ATTR on_mic(i2s_chan_handle_t, i2s_event_data_t* e, void*) {
  const int64_t t = esp_timer_get_time();
  g_mic_n += kMicBlock;
  BaseType_t wake = pdFALSE;
  if (MicBlock* b = g_mic.reserve()) {
    b->t_us = t;
    b->end = g_mic_n;
    memcpy(b->data, e->dma_buf, sizeof(b->data));
    g_mic.commit();
    vTaskNotifyGiveFromISR(g_worker, &wake);
  } else {
    g_mic.lost = g_mic.lost + 1;
  }
  return wake;
}

static bool IRAM_ATTR on_light(adc_continuous_handle_t, const adc_continuous_evt_data_t* e, void*) {
  const int64_t t = esp_timer_get_time();
  const int n = e->size / SOC_ADC_DIGI_RESULT_BYTES;
  g_light_n += n;
  BaseType_t wake = pdFALSE;
  LightBlock* b = g_light.reserve();
  if (b && n == kLightBlock) {
    b->t_us = t;
    b->end = g_light_n;
    auto* s = reinterpret_cast<const adc_digi_output_data_t*>(e->conv_frame_buffer);
    for (int i = 0; i < n; i++) b->data[i] = s[i].type2.data;
    g_light.commit();
    vTaskNotifyGiveFromISR(g_worker, &wake);
  } else {
    g_light.lost = g_light.lost + 1;
  }
  return wake;
}

// ---------- worker -> main ----------
enum class Ev : uint8_t { kLight, kSound, kSpeaker, kDelay };
struct Event { Ev kind; double t_us; float value, noise; };
static QueueHandle_t g_events;

// Everything below is owned by the worker; main asks for changes through g_request.
enum Request : uint32_t { kReqNone, kReqRestart, kReqBaseline };
static volatile uint32_t g_request = kReqNone;
struct BaselineResult {
  Baseline mic, ref, light;
  double mic_hz, light_hz, mic_jitter, light_jitter;
  uint32_t lost;
  float mic_noise;
  int mic_slot;
};
static BaselineResult g_base;
static SemaphoreHandle_t g_base_done;
constexpr int kBaselineSeconds = 3;

static void worker(void*) {
  static SampleClock mic_clock(kMicHz), light_clock(kLightHz);
  static OnsetDetector mic(mic_config(kMicHz)), spk(mic_config(kMicHz)), light(light_config(kLightHz));
  static Pairer pairer;
  static BaselineResult base;
  int mic_slot = 1;  // ES8311 reference mode: speaker copy in one slot, microphone in the other
  int64_t base_until = 0;
  uint64_t mic_next = UINT64_MAX, light_next = UINT64_MAX;  // expected next sample; a mismatch means a gap or a restart
  auto send = [](Ev k, double t, float v, float n) { Event e{k, t, v, n}; xQueueSend(g_events, &e, 0); };

  while (true) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    const uint32_t req = __atomic_exchange_n(&g_request, uint32_t(kReqNone), __ATOMIC_ACQ_REL);
    if (req != kReqNone) {
      mic_next = light_next = UINT64_MAX;
      pairer.reset();
      if (req == kReqBaseline) {
        base = BaselineResult{};
        base.lost = g_mic.lost + g_light.lost;
        base_until = esp_timer_get_time() + kBaselineSeconds * 1000000LL;
      }
    }
    const bool measuring_base = base_until != 0;
    while (MicBlock* b = g_mic.peek()) {
      mic_clock.push(b->end, b->t_us);
      const uint64_t first = b->end - kMicBlock;
      if (first != mic_next) { mic.reset(first); spk.reset(first); }
      mic_next = b->end;
      Onset o;
      double d;
      for (int i = 0; i < kMicBlock; i++) {
        const int16_t m = b->data[2 * i + mic_slot], r = b->data[2 * i + 1 - mic_slot];
        if (measuring_base) {
          base.mic.push(m, -32768, 32767);
          base.ref.push(r, -32768, 32767);
        }
        if (mic.push(m, &o)) {
          const double t = mic_clock.time_us(o.index);
          send(Ev::kSound, t, o.peak, o.noise);
          if (pairer.sound(t, &d)) send(Ev::kDelay, t, float(d / 1000), 0);
        }
        if (spk.push(r, &o)) send(Ev::kSpeaker, mic_clock.time_us(o.index), o.peak, o.noise);
      }
      g_mic.pop();
    }
    while (LightBlock* b = g_light.peek()) {
      light_clock.push(b->end, b->t_us);
      if (b->end - kLightBlock != light_next) light.reset(b->end - kLightBlock);
      light_next = b->end;
      Onset o;
      double d;
      for (int i = 0; i < kLightBlock; i++) {
        if (measuring_base) base.light.push(b->data[i], 0, 4095);
        if (light.push(b->data[i], &o)) {
          const double t = light_clock.time_us(o.index);
          send(Ev::kLight, t, o.peak, o.noise);
          if (pairer.light(t, &d)) send(Ev::kDelay, t, float(d / 1000), 0);
        }
      }
      g_light.pop();
    }
    if (measuring_base && esp_timer_get_time() >= base_until) {
      base_until = 0;
      base.mic_noise = mic.noise();
      // The speaker copy is digital silence, the microphone never is.
      if (base.mic.max - base.mic.min < 2 && base.ref.max - base.ref.min >= 2) {
        base.mic_noise = spk.noise();  // that detector listened to the real microphone
        mic_slot = 1 - mic_slot;
        Baseline x = base.mic; base.mic = base.ref; base.ref = x;
        mic_next = UINT64_MAX;
      }
      base.mic_slot = mic_slot;
      base.mic_hz = mic_clock.hz();
      base.light_hz = light_clock.hz();
      base.mic_jitter = mic_clock.jitter_us();
      base.light_jitter = light_clock.jitter_us();
      base.lost = g_mic.lost + g_light.lost - base.lost;
      g_base = base;
      xSemaphoreGive(g_base_done);
    }
  }
}

// ---------- codec ----------
static bool codec_write(uint8_t reg, uint8_t v) { return M5.In_I2C.writeRegister8(kCodec, reg, v, 100000); }

static bool codec_init() {
  codec_write(0x44, 0x08);  // the first write can be lost: Espressif sends it twice, so its result does not count
  // Slave, clocked from MCLK = 256 * 48 kHz, 16 bit I2S, analog mic, automatic gain off.
  static const uint8_t setup[][2] = {
      {0x44, 0x08},
      {0x00, 0x1F}, {0xFF, 20}, {0x00, 0x00}, {0x00, 0x80},
      {0x01, 0x3F}, {0x02, 0x00}, {0x03, 0x10}, {0x04, 0x10}, {0x05, 0x00}, {0x06, 0x03}, {0x07, 0x00}, {0x08, 0xFF},
      {0x09, 0x0C}, {0x0A, 0x0C},               // 16 bit
      {0x0D, 0x01}, {0x0E, 0x02}, {0x12, 0x00}, {0x13, 0x10},
      {0x14, 0x14},                             // analog microphone, +12 dB
      {0x17, 0xBF},                             // ADC volume 0 dB
      {0x18, 0x00},                             // automatic level control off: it would bend the beep's start
      {0x1C, 0x6A}, {0x32, 0xBF}, {0x37, 0x08}, {0x45, 0x00},
      {0x44, 0x58},                             // speaker copy + microphone in the two slots
  };
  bool ok = true;
  for (auto& r : setup) {
    if (r[0] == 0xFF) vTaskDelay(pdMS_TO_TICKS(r[1]));
    else ok &= codec_write(r[0], r[1]);
  }
  // The microphone starts only if 0x0D is written after the audio clock has run for about 25 ms; an earlier
  // write is ignored without an error. M5Unified repeats it at 30, 60 and 90 ms for the same chip.
  for (int i = 0; i < 3; i++) {
    vTaskDelay(pdMS_TO_TICKS(30));
    ok &= codec_write(0x0D, 0x01);
  }
  return ok && M5.In_I2C.readRegister8(kCodec, 0x44, 100000) == 0x58;
}

static void amplifier(bool on) {
  if (on) M5.In_I2C.bitOn(kPmic, kPmicOut, kAmpBit, 100000);
  else M5.In_I2C.bitOff(kPmic, kPmicOut, kAmpBit, 100000);
}

static void streams_init() {
  i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  cc.dma_desc_num = 8;
  cc.dma_frame_num = kMicBlock;
  cc.auto_clear = true;  // silence when nothing is being played
  ESP_ERROR_CHECK(i2s_new_channel(&cc, &g_tx, &g_rx));
  i2s_std_config_t sc = {};
  sc.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(kMicHz);
  sc.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  sc.gpio_cfg.mclk = kMclk;
  sc.gpio_cfg.bclk = kBclk;
  sc.gpio_cfg.ws = kWs;
  sc.gpio_cfg.dout = kDout;
  sc.gpio_cfg.din = kDin;
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(g_tx, &sc));
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(g_rx, &sc));
  i2s_event_callbacks_t icb = {};
  icb.on_recv = on_mic;
  ESP_ERROR_CHECK(i2s_channel_register_event_callback(g_rx, &icb, nullptr));

  adc_continuous_handle_cfg_t hc = {};
  hc.conv_frame_size = kLightBlock * SOC_ADC_DIGI_RESULT_BYTES;
  hc.max_store_buf_size = hc.conv_frame_size * 2;  // data is taken in the interrupt; the pool is unused
  hc.flags.flush_pool = 1;
  ESP_ERROR_CHECK(adc_continuous_new_handle(&hc, &g_adc));
  adc_digi_pattern_config_t pat = {};
  pat.atten = ADC_ATTEN_DB_12;
  pat.channel = kLightCh;
  pat.unit = ADC_UNIT_1;
  pat.bit_width = SOC_ADC_DIGI_MAX_BITWIDTH;
  adc_continuous_config_t ac = {};
  ac.pattern_num = 1;
  ac.adc_pattern = &pat;
  ac.sample_freq_hz = kLightHz;
  ac.conv_mode = ADC_CONV_SINGLE_UNIT_1;
  ac.format = ADC_DIGI_OUTPUT_FORMAT_TYPE2;
  ESP_ERROR_CHECK(adc_continuous_config(g_adc, &ac));
  adc_continuous_evt_cbs_t acb = {};
  acb.on_conv_done = on_light;
  ESP_ERROR_CHECK(adc_continuous_register_event_callbacks(g_adc, &acb, nullptr));
}

// ---------- calibration store ----------
struct Cal { float mic_ms = 0, light_ms = 0; bool done = false; };
static Cal g_cal;
static void cal_load() {
  nvs_handle_t h;
  if (nvs_open("lipsync", NVS_READONLY, &h) != ESP_OK) return;
  size_t n = sizeof(g_cal);
  Cal c;
  if (nvs_get_blob(h, "cal", &c, &n) == ESP_OK && n == sizeof(c)) g_cal = c;
  nvs_close(h);
}
static void cal_save() {
  nvs_handle_t h;
  if (nvs_open("lipsync", NVS_READWRITE, &h) != ESP_OK) return;
  nvs_set_blob(h, "cal", &g_cal, sizeof(g_cal));
  nvs_commit(h);
  nvs_close(h);
}
// Positive = sound late. The microphone path makes sound look late, the light path makes it look early.
static float corrected(float ms) { return ms - g_cal.mic_ms + g_cal.light_ms; }

// ---------- screen ----------
static void show(const char* title, const char* big, const char* small, uint16_t color) {
  auto& d = M5.Display;
  d.startWrite();
  d.fillScreen(TFT_BLACK);
  d.setTextColor(TFT_WHITE);
  d.setFont(&fonts::FreeSans9pt7b);
  d.drawString(title, 4, 4);
  d.setTextColor(color);
  d.setFont(&fonts::FreeSansBold18pt7b);
  d.drawString(big, 4, 42);
  d.setTextColor(TFT_LIGHTGREY);
  d.setFont(&fonts::FreeSans9pt7b);
  d.drawString(small, 4, 104);
  d.endWrite();
}

// ---------- checks ----------
static void restart_detection() {
  __atomic_store_n(&g_request, uint32_t(kReqRestart), __ATOMIC_RELEASE);
  vTaskDelay(pdMS_TO_TICKS(20));
  xQueueReset(g_events);
}

// A loose wire follows the chip's weak internal resistors; a connected sensor holds its own voltage.
static float light_mean_with(gpio_pull_mode_t p) {
  gpio_set_pull_mode(kLightPin, p);
  vTaskDelay(pdMS_TO_TICKS(30));
  // Peeking at blocks the worker is using is safe here: a stale value only delays the answer.
  uint32_t h = __atomic_load_n(&g_light.head, __ATOMIC_ACQUIRE);
  const LightBlock& b = g_light.b[(h - 1) % 16];
  float s = 0;
  for (int i = 0; i < kLightBlock; i++) s += b.data[i];
  return s / kLightBlock;
}

static bool measure_baseline(BaselineResult* r) {
  xSemaphoreTake(g_base_done, 0);  // forget an answer that came too late
  __atomic_store_n(&g_request, uint32_t(kReqBaseline), __ATOMIC_RELEASE);
  const bool got = xSemaphoreTake(g_base_done, pdMS_TO_TICKS(kBaselineSeconds * 1000 + 2000)) == pdTRUE;
  *r = got ? g_base : BaselineResult{};
  return got;
}

static bool g_codec_ok = false;

static bool baseline() {
  show("Sensor check", "quiet...", "3 seconds, keep still", TFT_YELLOW);
  const float up = light_mean_with(GPIO_PULLUP_ONLY), down = light_mean_with(GPIO_PULLDOWN_ONLY);
  // Stay on pull-down: with the board's own 10 k pull-up it lowers the dark level from 3.3 V, which
  // this ADC cannot read, to about 2.7 V. Otherwise a dim flash would vanish above the range.
  vTaskDelay(pdMS_TO_TICKS(100));
  BaselineResult r;
  bool got = measure_baseline(&r);
  if (!g_codec_ok || (got && r.mic.max - r.mic.min < 2)) {  // dead microphone: set the codec up once more
    g_codec_ok = codec_init();
    vTaskDelay(pdMS_TO_TICKS(1500));                        // its analog part needs about a second
    got = measure_baseline(&r);
  }
  const char* mic = !g_codec_ok ? "codec not answering"
                  : !got || r.mic.n < uint32_t(kMicHz) * 2 ? "no data"
                  : r.mic.max - r.mic.min < 2 ? "dead signal"
                  : fabs(r.mic_hz / kMicHz - 1) > 0.005 ? "wrong sample rate"
                  : r.mic.clipped_pct() > 0.1f ? "overloaded"
                  : r.mic_noise > 400 ? "room too loud"
                  : r.mic_jitter > 1000 ? "unsteady timing" : "ok";
  const char* light = !got || r.light.n < uint32_t(kLightHz) * 2 ? "no data"
                    : up - down > 2000 ? "not connected"
                    : r.light.max < 5 ? "at zero: wiring, or too bright"
                    : r.light.clipped_pct() > 1 ? "above range, check wiring"
                    : fabs(r.light_hz / kLightHz - 1) > 0.05 ? "wrong sample rate"
                    : r.light.rms() > 150 ? "unsteady light, shade the sensor"
                    : r.light_jitter > 1000 ? "unsteady timing" : "ok";
  const bool ok = !strcmp(mic, "ok") && !strcmp(light, "ok") && r.lost == 0;
  out("{\"ev\":\"baseline\",\"ok\":%s,\"mic\":\"%s\",\"light\":\"%s\",\"mic_noise\":%.1f,\"mic_peak\":%.0f,\"mic_clipped_pct\":%.3f,"
         "\"mic_hz\":%.2f,\"mic_jitter_us\":%.0f,\"mic_slot\":%d,\"light_mean\":%.0f,\"light_rms\":%.1f,\"light_min\":%.0f,\"light_max\":%.0f,"
         "\"light_hz\":%.2f,\"light_jitter_us\":%.0f,\"pull_diff\":%.0f,\"lost\":%lu,\"calibrated\":%s}\n",
         ok ? "true" : "false", mic, light, r.mic_noise, fmaxf(r.mic.max, -r.mic.min), r.mic.clipped_pct(), r.mic_hz, r.mic_jitter, r.mic_slot,
         r.light.mean, r.light.rms(), r.light.min, r.light.max, r.light_hz, r.light_jitter, up - down, (unsigned long)r.lost, g_cal.done ? "true" : "false");
  char line[64];
  snprintf(line, sizeof line, "%s", strcmp(mic, "ok") ? mic : strcmp(light, "ok") ? light : "mic ok, light ok");
  show("Sensor check", ok ? "PASS" : "CHECK", line, ok ? TFT_GREEN : TFT_RED);
  return ok;
}

// Measures the meter's own delays: speaker -> microphone, and screen backlight -> light sensor.
static void self_calibrate() {
  constexpr int kReps = 10;
  float v[kReps];
  Event e;

  // 1. Microphone. The codec returns a copy of the played beep next to the microphone signal.
  show("Calibrate 1/2", "beeps", "listening to itself", TFT_YELLOW);
  static int16_t beep[kMicBlock * 2 * 4];
  for (int i = 0; i < kMicBlock * 4; i++) beep[2 * i] = beep[2 * i + 1] = int16_t(9000 * sinf(2 * float(M_PI) * 1500 * i / kMicHz));
  amplifier(true);
  vTaskDelay(pdMS_TO_TICKS(200));
  restart_detection();
  vTaskDelay(pdMS_TO_TICKS(700));  // detectors learn the noise first
  int n = 0;
  for (int k = 0; k < kReps; k++) {
    size_t w;
    i2s_channel_write(g_tx, beep, sizeof beep, &w, 200);
    double a = 0, s = 0;
    const int64_t end = esp_timer_get_time() + 1000000;
    while (esp_timer_get_time() < end)
      if (xQueueReceive(g_events, &e, pdMS_TO_TICKS(20))) {
        if (e.kind == Ev::kSpeaker) s = e.t_us;
        if (e.kind == Ev::kSound) a = e.t_us;
      }
    if (a && s && fabs(a - s) < 20000) v[n++] = float((a - s) / 1000);
  }
  amplifier(false);
  const float round_trip = median_inplace(v, n);
  const float mic_spread = n ? v[n - 1] - v[0] : 0;
  const int mic_n = n;

  // 2. Light. Drive the backlight pin directly: the display's dimmer would add up to one PWM cycle.
  show("Calibrate 2/2", "hold sensor", "against this screen", TFT_YELLOW);
  vTaskDelay(pdMS_TO_TICKS(4000));
  M5.Display.fillScreen(TFT_WHITE);
  const uint32_t saved = GPIO.func_out_sel_cfg[kBacklight].val;
  gpio_set_level(kBacklight, 0);
  gpio_set_direction(kBacklight, GPIO_MODE_OUTPUT);
  esp_rom_gpio_connect_out_signal(kBacklight, SIG_GPIO_OUT_IDX, false, false);
  restart_detection();
  vTaskDelay(pdMS_TO_TICKS(900));
  n = 0;
  for (int k = 0; k < kReps; k++) {
    const int64_t on = esp_timer_get_time();
    gpio_set_level(kBacklight, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(kBacklight, 0);
    const int64_t end = on + 900000;
    while (esp_timer_get_time() < end)
      if (xQueueReceive(g_events, &e, pdMS_TO_TICKS(20)) && n < kReps && e.kind == Ev::kLight && fabs(e.t_us - on) < 20000) v[n++] = float((e.t_us - on) / 1000);
    if (n >= kReps) break;
  }
  GPIO.func_out_sel_cfg[kBacklight].val = saved;
  const float light_ms = median_inplace(v, n);
  const float light_spread = n ? v[n - 1] - v[0] : 0;

  // The round trip holds the playback half too; the codec does not reveal the split.
  // Half is the best guess, and half is also the largest possible error.
  const bool ok = mic_n >= 7 && n >= 7 && round_trip > 0 && round_trip < 6 && mic_spread < 1 && light_ms > -0.2f && light_ms < 10 && light_spread < 1;
  if (ok) {
    g_cal.mic_ms = round_trip / 2;
    g_cal.light_ms = light_ms;
    g_cal.done = true;
    cal_save();
  }
  out("{\"ev\":\"calibration\",\"ok\":%s,\"mic_round_trip_ms\":%.3f,\"mic_spread_ms\":%.3f,\"mic_n\":%d,\"light_ms\":%.3f,\"light_spread_ms\":%.3f,\"light_n\":%d,"
         "\"correction_ms\":%.3f,\"uncertainty_ms\":%.3f}\n",
         ok ? "true" : "false", round_trip, mic_spread, mic_n, light_ms, light_spread, n, corrected(0), round_trip / 2);
  char line[48];
  snprintf(line, sizeof line, "mic %.2f  light %.2f ms", round_trip / 2, light_ms);
  show("Calibration", ok ? "SAVED" : "FAILED", line, ok ? TFT_GREEN : TFT_RED);
}

// ---------- main ----------
static float g_run[64];
static int g_run_n = 0;
static char g_label[40] = "Lip-sync meter";
static bool g_running = false;

static void on_event(const Event& e) {
  if (!g_running) return;
  switch (e.kind) {
    case Ev::kLight:
    case Ev::kSound:
      out("{\"ev\":\"%s\",\"t_us\":%.0f,\"level\":%.0f,\"noise\":%.1f}\n", e.kind == Ev::kLight ? "flash" : "beep", e.t_us, e.value, e.noise);
      break;
    case Ev::kDelay: {
      const float ms = corrected(e.value);
      out("{\"ev\":\"delay\",\"t_us\":%.0f,\"ms\":%.3f,\"raw_ms\":%.3f}\n", e.t_us, ms, e.value);
      if (g_run_n < 64) g_run[g_run_n++] = ms;
      float s[64];
      memcpy(s, g_run, sizeof(float) * g_run_n);
      // Both edges are already captured here, so drawing cannot disturb this reading.
      char big[24], small[40];
      snprintf(big, sizeof big, "%+.1f ms", median_inplace(s, g_run_n));
      snprintf(small, sizeof small, "%d readings, last %+.1f", g_run_n, ms);
      show(g_label, big, small, TFT_CYAN);
      break;
    }
    default: break;
  }
}

static void on_command(char* c) {
  char* arg = strchr(c, ' ');
  if (arg) *arg++ = 0;
  if (!strcmp(c, "ping")) {
    out("{\"ev\":\"pong\",\"app\":\"lipsync-stick\",\"version\":1,\"calibrated\":%s,\"correction_ms\":%.3f}\n", g_cal.done ? "true" : "false", corrected(0));
  } else if (!strcmp(c, "baseline")) {
    baseline();
  } else if (!strcmp(c, "calibrate")) {
    self_calibrate();
  } else if (!strcmp(c, "run")) {
    snprintf(g_label, sizeof g_label, "%s", arg ? arg : "Measuring");
    g_run_n = 0;
    show(g_label, "...", "waiting for flashes", TFT_CYAN);
    restart_detection();
    g_running = true;
    out("{\"ev\":\"running\"}\n");
  } else if (!strcmp(c, "stop")) {
    g_running = false;
    out("{\"ev\":\"stopped\"}\n");
  } else if (!strcmp(c, "show")) {  // show title|big|small
    char* big = arg ? strchr(arg, '|') : nullptr;
    char* small = big ? strchr(big + 1, '|') : nullptr;
    if (small) { *big++ = 0; *small++ = 0; show(arg, big, small, TFT_GREEN); }
    out("{\"ev\":\"shown\"}\n");
  } else {
    out("{\"ev\":\"error\",\"what\":\"unknown command\"}\n");
  }
}

extern "C" void app_main() {
  if (nvs_flash_init() != ESP_OK) { nvs_flash_erase(); nvs_flash_init(); }
  auto cfg = M5.config();
  cfg.internal_mic = false;  // this program drives the codec itself
  cfg.internal_spk = false;
  cfg.internal_imu = false;
  cfg.output_power = false;  // no 5 V on the connector the light sensor is wired to
  M5.begin(cfg);
  M5.Display.setRotation(1);
  M5.Display.setBrightness(80);
  usb_serial_jtag_driver_config_t uc = {.tx_buffer_size = 2048, .rx_buffer_size = 512};
  usb_serial_jtag_driver_install(&uc);
  cal_load();

  g_events = xQueueCreate(32, sizeof(Event));
  g_base_done = xSemaphoreCreateBinary();
  xTaskCreatePinnedToCore(worker, "timing", 6144, nullptr, 20, &g_worker, 1);
  streams_init();
  ESP_ERROR_CHECK(i2s_channel_enable(g_tx));
  ESP_ERROR_CHECK(i2s_channel_enable(g_rx));
  g_codec_ok = codec_init();           // needs MCLK running
  amplifier(false);
  ESP_ERROR_CHECK(adc_continuous_start(g_adc));
  vTaskDelay(pdMS_TO_TICKS(2500));     // let the sample clocks learn their rates
  baseline();

  char line[128];
  size_t len = 0;
  while (true) {
    Event e;
    if (xQueueReceive(g_events, &e, pdMS_TO_TICKS(10))) on_event(e);
    uint8_t ch;
    while (usb_serial_jtag_read_bytes(&ch, 1, 0) == 1) {
      if (ch == '\n' || ch == '\r') {
        line[len] = 0;
        if (len) on_command(line);
        len = 0;
      } else if (len < sizeof line - 1) {
        line[len++] = char(ch);
      }
    }
    M5.update();
    if (M5.BtnA.wasHold()) out("{\"ev\":\"button\",\"press\":\"long\"}\n");
    else if (M5.BtnA.wasClicked()) out("{\"ev\":\"button\",\"press\":\"short\"}\n");
  }
}
