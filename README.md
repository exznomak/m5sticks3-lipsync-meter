# M5StickS3 lip-sync meter

Measures how far apart picture and sound are on your TV and soundbar or receiver, without filming the screen and counting frames.

An [M5StickS3](https://docs.m5stack.com/en/core/StickS3) with a small light sensor sits at the TV. Kodi plays test clips with a white flash and a beep that belong together. The stick sees the flash, hears the beep and reports the time between them in milliseconds. A script then proposes one audio offset for each combination of picture and sound format (SDR, HDR10, Dolby Vision; AC3, E-AC3, DTS, DTS-HD MA, TrueHD), because many devices delay each one differently.

> **Warning: bright flashes.** Each clip flashes the whole screen white 12 times, about once every 2 seconds, and a full test plays many clips. Do not watch if you are sensitive to flashing light.

## Shopping list

| Part | Notes |
|---|---|
| **M5StickS3** (SKU K150) | [M5Stack store](https://shop.m5stack.com/products/m5sticks3-esp32s3-mini-iot-dev-kit) or a reseller. Older sticks (M5StickC, C Plus, C Plus2) do **not** work: the pins and the microphone chip are different. |
| **Photodiode sensor board** with 4 pins: `VCC`, `GND`, `DO`, `AO` | Usually sold as "photodiode light sensor module LM393". See the three checks below. |
| **3 jumper wires, female to male**, 2.54 mm (DuPont) | Female end on the sensor board, male end in the socket on top of the stick. 20 cm or longer is handy. |
| **USB-C cable that carries data** | Some charging cables have no data wires. |
| Tape or a small stand | Holds the sensor against the screen. Use tape that comes off the TV without marks. |

Check before you buy the sensor board:

1. It has an **`AO`** (analog) pin. Boards with only `DO` do not work.
2. It works at **3.3 V**.
3. It has a **clear photodiode**. A black one sees mostly infrared. A photoresistor (LDR, a disc with a wavy line) is too slow. Shops often mix up these names, so look at the photo.

No soldering is needed.

You also need:

- Kodi on a device that sends sound to your soundbar or receiver by **passthrough**
- A computer with [Python](https://www.python.org/downloads/) 3.9 or newer, to load the firmware
- Optional: the Kodi add-on **Audio Offset Manager Evolved** (`script.audiooffsetmanager.evolved`, in Kodi's add-on repository). It applies a saved offset for each format by itself. Without it you still get the measurements.

## 1. Wire the sensor

Unplug the USB cable first. The stick also has a battery, so turn it off too: press the power button twice quickly. The socket is on top of the stick. The pin numbers are in the [PinMap](https://docs.m5stack.com/en/core/StickS3) under "Hat2-Bus".

| Sensor board | Stick, Hat2-Bus |
|---|---|
| `VCC` | pin 13, `3V3_L2` |
| `GND` | pin 1, `GND` |
| `AO` | pin 7, `G1` |
| `DO` | leave empty |

```
Hat2-Bus
 GND     1 |  2  G5       <- sensor GND to pin 1
 EXT_5V  3 |  4  G4
 Boot    5 |  6  G6
 G1      7 |  8  G7       <- sensor AO to pin 7
 G8      9 | 10  G43
 BAT    11 | 12  G44
 3V3_L2 13 | 14  G2       <- sensor VCC to pin 13
 5V_IN  15 | 16  G3
```

> **Never connect the sensor to a 5 V pin** (3 or 15) or to `BAT` (11). `AO` could then put more than 3.3 V on `G1` and damage the stick. Pin 13 for `VCC` sits right between `BAT` and `5V_IN`, so count the holes twice. Check the three wires again before you turn the stick on or plug in USB.

## 2. Load the firmware

```
git clone https://github.com/exznomak/m5sticks3-lipsync-meter.git
cd m5sticks3-lipsync-meter
pip install platformio pyserial
cd firmware
pio run -t upload
```

The first build downloads the ESP32 tools and takes a while. This replaces the program that is on the stick now.

If the upload does not start, put the stick in download mode: with USB connected, hold the power button until the green LED blinks, then let go. Run the last command again. Afterwards, press the power button once to restart.

The stick then shows "Sensor check" with `PASS` or `CHECK`.

## 3. Get the clips

Download the 18 clips from [lipsync-test-clips](https://github.com/exznomak/lipsync-test-clips) and put them in a folder that Kodi can play from. That page also explains how to make them yourself.

[`runner/manifest.json`](runner/manifest.json) holds the small delay inside each downloaded clip, and the script subtracts it. If you make your own clips, use the `manifest.json` that the builder writes: add `--manifest path/to/manifest.json`. You may also give a clip a `"weight"` there. It counts when two clips share one offset (5.1 and 7.1, or TrueHD with and without Atmos).

## 4. Prepare Kodi

1. **Settings > Services > Control**: turn on *Allow remote control via HTTP* and set a password. Note the port (normally 8080).
2. **Settings > System > Audio**: turn on passthrough and every format your soundbar or receiver supports.
3. Let Kodi switch the TV to the clip's frame rate (**Settings > Player > Videos > Adjust display refresh rate**).
4. If you do not use the add-on, set Kodi's audio offset to 0 for the clips.

Use the same TV picture mode and soundbar settings that you use for films. They can change the delay.

## 5. Connect and calibrate

Connect the stick by USB to the machine that runs the script. That can be the Kodi device or another computer.

```
cd runner
python lipsync.py check
python lipsync.py calibrate
```

`check` plays nothing. It says whether the microphone and the light sensor work.

`calibrate` is needed once. The stick measures its own delays: first it beeps to itself, then it blinks its own screen for the light sensor.

1. Hold the sensor flat against the middle of the stick's screen **before** you start the command.
2. Keep the sensor still and the room quiet until the stick shows `SAVED`. This takes about 25 seconds.
3. If the stick shows `FAILED` and the result says `"ok": false`, nothing was saved. Run `calibrate` again.

If the stick is not found, name its port, for example `--port COM5` or `--port /dev/ttyACM0`.

## 6. Measure

1. Put the light sensor against the middle of the TV screen, facing the picture. Hold it with weak tape, such as painter's tape. Glue or strong tape can damage the screen. Shade the sensor from lamps.
2. Put the stick close to the middle of the soundbar or centre speaker, because the beep comes from the centre channel. The microphone is at the USB end, so point that end at the speaker. The stick must not touch the speaker or hang from the sensor wires. Set a normal volume and keep the room quiet.
3. Give the password. PowerShell: `$env:KODI_PASSWORD = "your password"`. Linux and macOS: `export KODI_PASSWORD="your password"`.
4. Start with one clip:

```
python lipsync.py test --kodi 192.168.1.50:8080 --clip-dir /media/sync-test --only 09
```

Then leave out `--only 09` to test everything.

| Option | Meaning |
|---|---|
| `--kodi` | Address and port of Kodi. Leave it out on the Kodi device itself. |
| `--user` | Kodi's web user name, if it is not `kodi` |
| `--clip-dir` | The folder with the clips, written **the way Kodi sees it** |
| `--only 01,03` | Only these clips. Use it to leave out formats that your devices do not support. |
| `--quick` | End each play after 7 steady beeps. Faster, but it misses a delay change later in the clip. |
| `--seat-m 2.5` | How many metres farther your seat is from the soundbar than the stick. Sound needs 2.9 ms per metre. |
| `--ssh kodibox` | Kodi is on another Linux machine and you use the add-on: read its saved offsets over SSH |

Every clip plays 3 to 7 times in mixed order. The script does not start while Kodi is playing something, and if someone starts a film during the test, it ends and leaves the film alone.

**Nothing is saved in this step.** You get a table and a `report-….json`. The report is written after every play, so a test that ends early keeps its results.

- **late**: what is left to correct, in ms. Positive means the sound is late, negative means it is early.
- **new**: the proposed offset. Positive makes the sound play earlier.
- **VARIES**: the plays differ by more than 25 ms. The middle is proposed, but single plays can still be off by that much.
- **MOVED**: the delay changed during a clip. The value at the end of the clip is used.

## 7. Save the offsets

**With Audio Offset Manager Evolved**, on the Kodi device:

```
python lipsync.py apply report-20260101-200000.json
```

It asks first, makes a backup next to the add-on's `offsets.json`, saves, and restarts the add-on. If you measured from another computer, copy `lipsync.py` and the report to the Kodi device. Kodi on another port or with a password needs `--kodi` and `KODI_PASSWORD` here too. Run `test` again to confirm the result.

To undo it, disable the add-on, copy the backup over `offsets.json`, and enable the add-on.

**Without the add-on**, use the numbers in the table to set Kodi's audio offset yourself during playback.

**Without a keyboard**: `python lipsync.py button`, with the same options as `test`, waits for the stick's front button. A press starts the test. Holding it afterwards saves the proposed offsets. Saving works only if the script runs on the Kodi device.

## Problems

| Message | What to do |
|---|---|
| `Expected one StickS3 on USB, found 0` | Try another cable, or use `--port` |
| Light: `not connected` | Check the three wires, most of all `AO` to pin 7 |
| Light: `at zero: wiring, or too bright` | Check `VCC`, and keep strong light off the sensor |
| Light: `unsteady light, shade the sensor` | A lamp flickers. Shade the sensor or switch the lamp off. |
| Calibration `FAILED` | Hold the sensor flat on the middle of the stick's screen before you start, keep still and quiet, and run it again |
| Mic: `room too loud` | Wait for quiet: fan, air conditioner, talking |
| `WEAK FLASH` | The flash is close to the smallest one the sensor can see. Move the sensor closer, raise the TV brightness, and switch off flickering lamps. |
| `no readings (0 flashes seen, …)` | The sensor does not see the picture. Move it, or raise the TV brightness. |
| `no readings (12 flashes seen, 0 beeps heard)` | The microphone does not hear the beeps. Raise the volume or move the stick. |
| `Kodi decoded the sound itself (no passthrough)` | Turn on passthrough for that format |
| `Kodi reports …, expected …` | The device did not play the clip in its real format, for example no Dolby Vision |
| `Kodi used … ms, profile says … ms` | Kodi remembers another audio offset for that clip: set it back during playback. If you use the add-on on another machine, add `--ssh`. |
| `Kodi failed three times in a row` | Kodi is off or not reachable. The report keeps what was measured before. |
| `HTTP Error 401` | Wrong Kodi user name or password |

## Limits

- The stick cannot fully separate its microphone delay from its speaker delay. `uncertainty_ms` in the calibration result says how far off this can be.
- Kodi moves audio in 25 ms steps, so up to 12.5 ms can remain.
- The clips do not cover Dolby Vision profiles 5 and 7, HDR10+, HLG or 50/60 Hz.
- On macOS, finding the stick automatically does not work. Use `--port`.

## How it works

Light (40 kHz) and sound (48 kHz) are recorded as two continuous streams, and both are time-stamped with the same clock in the chip. The start of each flash and beep is found in the samples themselves, so a slow screen or USB link cannot change the result. Wi-Fi stays off.

| Folder | What |
|---|---|
| [`core/`](core/sync_core.h) | Timing code, used by the stick and by the tests |
| [`firmware/`](firmware/src/main.cpp) | Program for the stick (PlatformIO, ESP-IDF) |
| [`runner/`](runner/lipsync.py) | Plays the clips, reads the stick, writes the report |
| [`tests/`](tests/) | Simulated sensors and a pretend Kodi |

Run the tests on Linux, macOS or WSL. The second line also works on Windows:

```
mkdir -p build && g++ -O2 -std=c++17 -pthread -o build/test_core tests/test_core.cpp && ./build/test_core
python -m unittest tests/test_runner.py
```

## Licence

[MIT](LICENSE). This is an independent project. It is not connected to M5Stack, Kodi, Dolby or DTS.
