// Reads mono s16 48 kHz PCM on stdin, prints beep edges (seconds) found by the stick's own detector.
#include <cstdio>
#include "../core/sync_core.h"
int main() {
  sync_core::OnsetDetector d(sync_core::mic_config(48000));
  int16_t b[4096]; size_t n; sync_core::Onset o;
  // half a second of silence first, so the detector has settled
  for (int i = 0; i < 24000; i++) d.push(0, &o);
  while ((n = fread(b, 2, 4096, stdin)) > 0)
    for (size_t i = 0; i < n; i++) if (d.push(b[i], &o)) printf("%.7f %.0f\n", (o.index - 24000) / 48000.0, o.peak);
}
