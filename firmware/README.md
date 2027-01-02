# Liahona ball firmware — v0.5.1 (milestone 4: Wi-Fi updates, compass calibration)

Foundation + bench self-test for the Waveshare **ESP32-P4-WIFI6-Touch-LCD-4C** (4", 720×720).
Built and checked with **ESP-IDF v6.1** (target `esp32p4`). The journey screens (v0.4) are new and have not run on hardware yet.

## What it does
- **Compass screen**, styled like the concept renderings:
  - A fixed dial with **N at the top**, as in the concept. Only the spindles turn: the thin cream spindle points north.
  - The **gold spindle** points to the station. With no station set, it rests near north and drifts gently.
  - With a station, the distance shows in the middle ("340 m"); without one, the heading.
  - **Press and hold anywhere** to open the self-test.
- **Bench demo:** on the self-test page, once the GPS has a fix, tap **Mark**. That spot becomes the station. Walk away, and the gold spindle points back to it with the distance.
- **Self-test screen.** Tap **Self-test**. It has one row per part:
  - **Green**: PASS.
  - **Red**: FAIL.
  - **Grey**: still waiting, or needs you to do something.

| Row | How it passes |
|---|---|
| Touch | Tap the screen anywhere. |
| I2C bus | Lists every address found. Expect `10 18 1C 24 40 5D`. |
| Compass | LIS3MDL found. The numbers change as you turn it. |
| GPS | PA1010D is sending data. It shows a position once it has a fix; try outside or by a window. |
| NFC | PN532 found. Hold a tag near it and its ID appears. |
| LoRa | SX1262 answers, then shows `#<ball> listening, TX off`. Once packets arrive: counts and the last signal strength. A leader message or command shows here for 10 s. **Tap the row** to send a status report (needs TX enabled). |
| Lid switch | Press and release the switch once. |
| LEDs | Colours cycle red, green, blue, white, then a chase. **Check by eye.** The LEDs button switches between test, off and gold glow. |
| Battery | Shows the charge left and the voltage, e.g. `66%  (3.92 V)`, if the 100k/100k divider is wired, otherwise "not wired". The percentage is estimated from the voltage, so it reads high while charging. |
| SD card | A FAT32 card is mounted. Free space is shown, and whether `/liahona/manifest.json` exists. |
| Speaker | Press **Beep** and you should hear a two-note chime. |
| Firmware | Version and which app slot it's running from (`ota_0`). |

A part that isn't connected shows FAIL. Nothing else is affected, so you can test with only some parts wired.

## Build and flash (VS Code + ESP-IDF extension)
1. Open the `firmware` folder of the cloned repo in VS Code.
2. Set the target to **esp32p4**.
3. **The first time only:** run **Erase Flash**. This firmware uses a new partition layout with two app slots, so firmware can update over the air later.
4. **Build, Flash and Monitor.** The first build downloads the board package, LVGL and the LED driver automatically, so it takes longer.

The 4" 720×720 screen is already selected in `sdkconfig.defaults`. If you ever delete `sdkconfig`, it's rebuilt from that file.

## Where things live
- `main/board_pins.h` holds **all pins and hardware settings**. Change wiring here only.
  - **Set `LED_COUNT` to your real number of LEDs** (78 for now; trim after the final fit).
- `main/ui_compass.c`: compass screen. `main/ui.c`: self-test screen.
- `main/fonts/`: Cinzel and Inter, converted for LVGL (SIL Open Font License).
- `main/sensors.c`: I2C scan and compass.
- `main/gps.c`, `main/nfc.c`, `main/lora.c`, `main/leds.c`: one file per part.
- `components/liahona_radio/`: SX1262 driver and packet format, shared with the base station.
- `main/inputs.c`: lid switch and battery.
- `main/storage.c`: SD card.
- `main/audio_test.c`: speaker.
- `partitions.csv`: two 8 MB app slots (for OTA) plus a 4 MB storage partition.

## LoRa link (v0.3)
The ball talks to the base station (`../base_station`) on 915 MHz (settings in `components/liahona_radio/radio_config.h`, the same file the base station uses).

**Wiring added for v0.3** (Core1262 module):
- A short wire on the module itself: **DIO2 → TXEN**. The radio then switches its own antenna to transmit.
- **RXEN → header pin 13** (GPIO20). Check the board's silkscreen says 20 next to that pin.

**Turning transmit on:** `LORA_TX_ENABLED` in `board_pins.h` is **0**. Set it to 1 only when the **Core1262-HF** is fitted **and** its 915 MHz antenna is plugged in. Never with the LF (410–510 MHz) module.

**Ball number:** put a file `liahona/ball_id.txt` on the SD card containing just the number (1–254). Without it the ball is #1.

What the ball does with TX on:
- Sends a status report (position, battery, lid, step, heading) every 30 s, and straight away when pinged or when you tap the LoRa row.
- ACKs leader messages and commands (unlock, skip, dim, restore, stage), so the base station knows they arrived.
- `lora_send_checkin()` is ready for NFC station check-ins (the base ACKs those).

Host tests for the radio code (no hardware): `make -C components/liahona_radio/test_host`.

## Journey (v0.4)

The ball now plays a journey from the SD card: stage briefs, questions, check-ins, roll call by medallion, darkening and hints, plus audio clues.

### SD card layout (FAT32)
```
liahona/
  journey.json    Manager → Journeys → download the Ball file, rename it to journey.json
  roster.json     Manager → Settings → Ball roster (teams, people, medallion UIDs)
  ball_id.txt     this ball's number, e.g. 1 (matches the team's ball in the roster)
  media/          audio named in the journey: .mp3 or .wav (16-bit PCM)
```
With no `journey.json`, the ball stays on the compass. With a bad file, the journey screen shows the error.

### How a team plays
- **Gather:** every team member taps their medallion on the ball. A leader can tap twice to start without everyone.
- **Brief**, then the stage's tasks in order. Each tap on the ball gives a short tick.
- **Supported tasks:** intro, question, true/false, check-in (tap the station's place tag), gather fragments (decoys darken the ball), testimony, leader approve, rest, scripted darken, audio clue and name that hymn.
- **Other task types** show their text; a leader taps their medallion to move on.
- **After a wrong answer**, the ball goes dark and then gives the same question again. A leader can skip it by tapping their medallion, or with **Skip** on the Field dashboard. For 2 s after the light comes back, medallion taps are ignored, so the last restoring tap can't skip by accident.
- **Darkening:** wrong answers or a missed deadline darken the ball for the times in `penalties.darken_s`. With unity restore, all members tap to bring the light back; a visiting leader can also restore it.
- **Hints** appear after `hint_after` wrong tries. Audio tasks have **Play again**.
- **Compass button** appears when the current place has coordinates. Tap the compass to come back.
- **Long-press** anywhere for the self-test page; its Back button returns to the journey.

### Leader commands (from the Field dashboard)
Unlock and Skip move the current task on. Jump to stage *n*, or 0 to restart. Dim and Restore turn the screen and LEDs down or up.

### Resume
Progress (stage, task, wrong count) is kept in NVS. After a power cycle the ball picks up where it left off. Replacing `journey.json` with a different journey starts it fresh.

Host test for the engine (no hardware): `make -C components/journey/test_host && components/journey/test_host/test_journey`.

## Wi-Fi updates (v0.5)

**Update-only start (v0.6.2).** Pressing Update (the self-test's Update button, or the Field tab's radio command) restarts the ball into an update-only start: just the screen (a ring that fills round the edge, the percentage and what it's doing; the ring circles while joining Wi-Fi and turns red if the update fails), SD card, radio and Wi-Fi. No intro, journey, video, audio or sensors, so the download has the chip's memory to itself. When it's done the ball restarts normally (new firmware restarts by itself). A crash there just means a normal start next time.

**Downloads come from the Manager's own address.** Media and firmware links point at the Manager (`/ballfile/...`, signed, checked at the edge), with the S3 link sent as a fallback (`alt`). Each file gets four tries: two on the Manager's address, then two on the fallback. Each try resumes where the last one stopped (HTTP Range), so a dropped connection doesn't start a big clip over.

Once a ball is closed up, it can update itself: new journey, roster, audio and firmware, all from the Manager over Wi-Fi. LoRa only carries the "go" and the progress reports.

### One-time setup
1. **First flash by USB.** v0.5 turns on firmware rollback, which changes the bootloader, so flash it once over USB as usual.
   - Delete `firmware/sdkconfig` before you build, so the new Wi-Fi settings in `sdkconfig.defaults` are picked up. Then run a full clean and build.
2. **Manager → Settings → Balls over Wi-Fi:**
   - Choose the Journey for the balls.
   - Make a ball key.
   - Type the Wi-Fi network name and password, then **Download wifi.json**.
   - Use a 2.4 GHz network (a phone hotspot works); the balls can't see 5 GHz.
3. Copy `wifi.json` to `liahona/` on every ball's SD card, next to `ball_id.txt`.
4. **Reflash the base station** (`base_station/`). It needs v0.5 of the radio protocol to pass on Update and the balls' progress.

### Updating
- **Firmware:** build as usual, then upload `firmware/build/liahona_fw.bin` on the same Settings panel. Bump `PROJECT_VER` in `firmware/CMakeLists.txt` for each release; balls install it only if the version differs from what they run.
- **Field tab → Update**, for one ball or All. Each ball then:
  - joins Wi-Fi;
  - downloads only what changed: `journey.json`, `roster.json`, `media/*.mp3|wav`. Each file goes to a temp file and is renamed into place. What it has is remembered in `liahona/.sync.json`;
  - reloads the journey. Progress carries on if it's the same journey;
  - installs new firmware into the spare app slot and restarts.
- The Field table shows each ball's progress, then "Updated", "Already up to date" or the reason it failed.
- **On the ball:** hold the screen for 3 seconds for the self-test page and tap **Update**. It runs the same update.
- **Safety:** new firmware runs on trial. If it crashes in its first 20 seconds, the bootloader goes back to the previous firmware on the next start.

### If it fails
| Field tab says | Fix |
|---|---|
| no wifi.json on the SD card | Copy `wifi.json` to `liahona/` |
| couldn't join Wi-Fi | Check the network name and password, that it's 2.4 GHz, and that the hotspot is on |
| Manager unreachable | Check the Manager address in wifi.json. A laptop Manager needs its Wi-Fi address (e.g. `http://192.168.1.20:3000`), not localhost |
| ball key refused | A new key was made. Download wifi.json again and copy it to the balls |
| download failed | Weak Wi-Fi. Press Update again; finished files are kept |

Not yet tested on hardware: the ESP32-C6 link (ESP-Hosted over SDIO, the P4's default pins) alongside the SD card. If Wi-Fi doesn't start, send the boot log.

## Compass calibration (v0.5.1)
Do this **after** the ball is fully assembled. The battery, speaker magnet and screws bend the magnetic field, and calibration corrects for them. Redo it if you change anything inside the ball. Keep it away from steel tables, laptops and cars while you do it.

1. Hold the screen for 3 seconds for the self-test page, then tap the **Compass** row.
2. Hold the ball level and turn it slowly, two full turns. The dots round the edge fill in. When they're all gold it beeps and says **Done**.
3. Tap **Save**.
4. Turn the ball clockwise. The number should go **up**. If it goes down, tap **Flip**.
5. Point the top of the screen at north (use your phone's compass), then tap **Set N**. The number should read 0°.
6. Tap **Back**. The Compass row now says "calibrated".

The calibration is kept in the ball's flash (NVS), so it survives power-off, SD card swaps and Wi-Fi updates. It is erased by **Erase Flash**. **Again** starts over.

## Restarting a journey
On the self-test page, **hold** the **Skip step** button for 3 seconds. The ball goes back to step 1 and clears its saved progress. Turning the ball off and on keeps progress.

To **skip** the current step while testing, tap **Skip step** twice within 4 seconds. This works like a leader's Skip.

## Volume
On the self-test page, drag the **Volume** slider and let go: it beeps at the new level and remembers it. The default is `AUDIO_VOLUME` (85) in board_pins.h.

## Video clips
Upload the video in the Manager (MP4, MOV or WebM). It also makes the ball copy, `<name>.lmv` plus `<name>.lmv.wav`, and the next update sends it. Clips play full screen on "Watch a clip" tasks, questions with a clip, and briefs with a clip. A tap on the screen does nothing while a clip plays (in the intro it skips the clip). Holding the screen for 3 seconds stops the clip and opens the self-test. The clip task offers **Play again** (replays) and **Continue**.

## Intro (the awakening)
The first thing the ball does: a gold spark and ripples, the LED band lighting all the way round, a chime and "THE LIAHONA"; 1 Nephi 16:10 a phrase at a time, over two pages; the intro clip; the compass drawing itself, its spindles spinning and settling ("One spindle points north" / "The other points the way" / "Turn the Liahona" / "It always knows the way"); 1 Nephi 16:28 and "Hold your token to the Liahona" (any tag: "Welcome, <roster name>", or "traveler" for an unknown one; "continue without a token" appears after 20 s); then "Your journey begins" and the journey, or the compass if none is loaded.

- A tap on the screen moves to the next part. Holding for the self-test stops it. The self-test page has an **Intro** button to play it again.
- The clip is `media/intro.lmv`: upload `intro.mp4` to the journey's media in the Manager. Without it that part is skipped.
- While the intro runs, the journey ignores taps (the token tap is the intro's) and doesn't take over the screen.
- It only plays ahead of step 1: when the ball starts at step 1 (nothing done yet), when there's no journey, or when a leader restarts the journey. A ball that restarts part-way through goes straight back to its step.
- When it plays is set by `liahona/intro.txt` on the SD card:
  ```
  when=start       when the ball starts at step 1 (the default when there's no file; "boot" works too)
  when=lid         the first time the lid opens, at step 1 (the camp morning)
  when=off         never (the Intro button still works)
  ```
  `lid` mode needs a working lid switch: it waits until it has seen the lid closed, then plays on the next opening, once per start. Wi-Fi updates don't send `intro.txt` yet, so it goes on the card by hand for now.
- The sounds are synthesised bells (no files needed).

## Known limits (next milestones)
- **Compass:** not tilt-compensated, so it reads best with the ball roughly level. Set `MAG_DECLINATION_DEG` in `board_pins.h` for your camp, so GPS bearings and the compass agree.
- **LoRa:** tested both ways to about 300 m with the stock antennas. Leader text messages are stored but not shown on the journey screen yet.
- **Not in this version yet:** video playback and the remaining task types.

## Opening settings (the self-test screen)
- **Hold** the screen still for 3 seconds, anywhere, on any screen, even during a video or the intro.
- **Or tap a settings medallion.** List them in the Manager (Settings > Balls > Settings screen on the ball). To find a medallion's number, tap it while the self-test is open: the NFC line shows it.
- For camp, add a medallion there and untick the hold, so only leaders get in. The balls pick it up with their next update (it travels in `roster.json`). The hold can't be turned off with no medallion listed.
