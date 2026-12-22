# components/audio: the audio module

Synth and sampler voices, a MIDI file sequencer and a tick clock with
per-channel timelines, mixed on the badge and played through a TLV320DAC3100
on the headphone jack. Apps reach it through the Lua `audio` module
(permission `audio`, [docs/LUA_API.md](../../docs/LUA_API.md#audio-permission-audio-solana-os-220));
this file is about the component itself. It implements the "BP26 badge audio
engine" task spec.

It is an optional module: without the DAC (or with `CONFIG_SOLANA_AUDIO` off)
`audio.available()` is false and every call is a no-op, and the OS behaves as
before.

## Layout

| Path | What |
| --- | --- |
| `core/` | The portable engine (and the recording ring, `aud_rec.c`): no ESP-IDF, FreeRTOS or floating point. The badge, the emulator and the host tests compile these files unchanged. `aud.h` is its API. |
| `audio.c`, `include/audio.h` | The service: lazy start, the mixer task, memory, Settings (volume, mute, test tone), the C API apps and the OS call. |
| `include/audio_port.h` | The output device under the service. |
| `port/audio_port_esp.c`, `port/dac_tlv320.c` | The badge's output: I2S0 and the DAC over the shared I2C bus. |
| `port/audio_port_none.c` | `CONFIG_SOLANA_AUDIO` off. |
| `../../emulator/platform/audio_port_emu.c` | The browser's output: WebAudio. |
| `host/` | Host tests: `make test` (ASan, UBSan), golden renders, `make render` writes WAVs. |
| `tools/` | `audio_prep.sh` (any audio to a badge sample), `make_demo_assets.py` (the examples' sounds), `gen_tables.py` (`core/aud_tables.c`). |

## How it hooks into the OS

The OS knows four things about audio, each one line or one small file:

1. **Boot**: `app_main()` calls `audio_boot()` after `os_start()` (the button
   task opened the I2C bus). It probes 0x18 and loads the Settings values.
   Nothing else starts.
2. **Lua**: `main/lua/lua_audio.c` is the `audio` module; `lua_host.c` opens it
   with the others and calls `lh_audio_stop()` (`audio_release()`) when an app
   ends, after `on_exit`, the way LEDs go off. `LUA_PERM_AUDIO` is bit 10 in
   `lua_pkg.h`, named `"audio"`, shown as "Play sound through the headphone
   jack" in the store and the Apps list.
3. **Settings**: a Sound row opens `main/apps/sound/sound_app.c` (volume 0..10
   in 3 dB steps, mute, a 440 Hz test tone, the DAC's status). The values live
   in the component's own NVS namespace `audio`; `os_settings` is untouched.
4. **Console**: `audio [stats|tone on|off|volume 0..10|mute on|off]`.

The BSP gained `bsp_i2c_bus()` (`components/bsp/include/bsp_i2c.h`): the bus
the buttons already opened, so the DAC shares it. The IDF `i2c_master` driver
locks the bus per transfer, so the expander's reads and the DAC's writes never
collide; the DAC is written only at start, sleep and wake. The pins are in
`board.h` (`BOARD_I2S_BCK` 5, `BOARD_I2S_WS` 2, `BOARD_I2S_DOUT` 26,
`BOARD_DAC_ADDR` 0x18) and menuconfig "Solana OS audio" overrides them.

## Runtime

```
Lua task (prio 2)                      mixer task "audio" (prio 6)           I2S0 DMA
audio.note_on ... -> producer rings -> aud_render(256 frames) -> int16 -> 6 x 256 frames -> DAC
                      (never block)     events split the block            (48 ms at 32 kHz)
                                        at their sample
```

- **Lazy start.** The first app call allocates the engine and starts the
  output and the task; `audio_release()` stops and frees everything.
- **Memory.** Hot state (24 voices, channels, rings, mix buffers and the
  mix buffers) in internal RAM: 30.8 KB (`aud_engine_size()`), plus the
  timeline node pool as its own internal block: `CONFIG_SOLANA_AUDIO_TIMELINE_NODES`
  nodes (384) x 48 bytes = 18 KB (`aud_nodes_size()`). At start audio takes
  fewer nodes, never under 256, if the heap would be left with less than
  `CONFIG_SOLANA_AUDIO_RESERVE_INTERNAL_KB` (32 KB) or has no block that
  large. Staging, banks, patches and songs (84 KB, `aud_cold_size()`) and the
  sample pool in PSRAM.
  The pool is `CONFIG_SOLANA_AUDIO_POOL_KB` (1 MB), never so much that free
  PSRAM drops under `CONFIG_SOLANA_AUDIO_RESERVE_KB` (512 KB): option 1 of the
  spec's memory risk. Plus a 4 KB task stack, a 1 KB block buffer and the
  6 KB DMA ring.
- **Threads.** App calls are the engine's single producer; `s_lock`
  serialises them with `audio_release()` from the OS task. The mixer never
  takes it. Calls never wait for the mixer: a full queue drops the event and
  counts it.
- **Volume.** Settings volume x mute x `audio.volume()` is the engine's master
  gain (digital, smoothed). The DAC's analog stage sits at about -6 dB.
- **DAC sleep.** After `CONFIG_SOLANA_AUDIO_SILENCE_S` (10 s) with nothing
  sounding or scheduled, the mixer mutes the DAC, powers its headphone driver,
  DAC and PLL down, stops I2S and stops rendering. The next call wakes it
  (the headphone driver ramps up over about 150 ms).
- **CPU.** `audio.stats().cpu` is render time over block time, smoothed;
  `peak_cpu` is the worst block.

## Recording

`audio_record_start(path, opts)`, `audio_record_stop(&status)` and `audio_record_status(&status)` (`include/audio.h`; Lua `audio.record_*`, which puts the file in the app's `rec/` folder): the mixer's output to a 16 bit PCM WAV on the card.

```
mixer task (prio 6)                              writer task "audio_rec" (prio 3)
aud_render -> s_buf --tap--> ring (PSRAM, 1 MB) --4 KB chunks--> write() --> FAT on the SD card
              (block copy; mono = (L+R)/2)         core/aud_rec.c    header patched every 30 s; the mixer lifts the
                                                                     writer to prio 4 while the ring is 3/4 full
```

- **The ring** (`core/aud_rec.c`, portable, host-tested) holds whole 256-frame blocks; one producer (the mixer) and one consumer (the writer), two atomic counters, nothing waits inside it. It is allocated when a recording starts (`CONFIG_SOLANA_AUDIO_REC_BUFFER_KB`, 1 MB = 8 s of 32 kHz stereo; fewer when PSRAM is short, never under the 512 KB reserve) and freed when it ends. The writer's chunk buffer (`CONFIG_SOLANA_AUDIO_REC_WRITE_KB`, 8 KB, halved down to 4 KB when internal RAM is short) is internal RAM; the task stack is 6 KB. The writer uses plain `open`/`write` (no stdio buffer), in whole clusters.
- **Catching up.** The writer runs at priority 3, below LVGL and the OS task, so a busy screen can keep it off the CPU for a while (the single core of the chip is shared). While the ring is more than three quarters full the mixer lifts it to `CONFIG_SOLANA_AUDIO_REC_LIFT_PRIO` (4, the screen's own, so they share the CPU; never the mixer's) and sets it back when the ring is down to a quarter. Together with the 8 s ring this makes the overflow policy below something that only matters when the card stops answering for seconds.
- **Overflow policy** (`priority`): `AUD_REC_PRIO_RECORDING` (default) makes the mixer wait for room (a tick at a time, woken by the writer), so the file stays whole and the sound stutters while the card stalls; after `AUDIO_REC_STALL_MS` (1 s) the recording ends and playback resumes. `AUD_REC_PRIO_PLAYBACK` never waits: a block with no room is a *gap* the writer expands to silence in its place, so the file keeps the time of the music.
- **File.** 44 byte header first (sizes 0), patched with the real sizes every 30 s (`CONFIG_SOLANA_AUDIO_REC_PATCH_S`; a seek, a write and an `fsync`) and at the end, so a crash keeps everything up to the last patch. Stops at 2 GB (`AUD_REC_STOP_SIZE`).
- **Card limit.** The writer works the card's fullness out once a second from the free bytes at the start less what it has written (no call into the card's driver, which could wait behind its own write), and measures it again every 30 s; at `limit_pct` (90) it ends the recording (`AUD_REC_STOP_CARD_FULL`), and a start refuses a card that is already there (`AUD_ERR_CARDFULL`). The ring is then still drained to the file.
- **Paced writes.** The writer writes `CONFIG_SOLANA_AUDIO_REC_WRITE_KB` (4 KB) at a time and sleeps `CONFIG_SOLANA_AUDIO_REC_PAUSE_MS` (10 ms) after each while the ring is under `CONFIG_SOLANA_AUDIO_REC_PACE_PCT` (50 %) full; past it, back to back. The sleep is what lets LVGL, the app and the shared SPI bus run between writes; it costs no throughput because the ring just fills to the mark and the writer speeds up. The header and card checks run every 100 ms between chunks.
- **Single-block writes.** While recording, the card is written one 512-byte block per command with the bus handed back as soon as each block is sent, without waiting for the card to finish programming it (`CONFIG_SOLANA_AUDIO_REC_SINGLE_BLOCK`, on by default; `components/bsp/bsp_sd.c`). The writer asks the card whether it is ready before each block and sleeps a tick when it is not, so a card's long stalls are the writer's own wait and the screen keeps the bus. The card's mode is put back when the file is closed.
- **Stopping never waits for the card.** `audio_record_stop` (an app callback, which the app watchdog stops after 200 ms) only ends the recording and returns; the writer puts the rest of the ring on the card in the background, lifted to the boost priority, and closes the file. Its memory is freed by the next status, start or release; a start while it is still closing answers `AUD_ERR_STATE`. A badge lost its app to a stop that waited for a backed up writer.
- **Ending** is a handshake so nothing is freed under a running task: whoever ends it sets the reason and `s_rec_req`; the mixer closes the ring at its next block; the writer drains, patches the header, closes the file and ends itself; then `rec_teardown_locked` (under `s_lock`: stop, status after an auto-stop, `audio_release`) frees the ring. A writer stuck on a dead card for 10 s is abandoned with its memory rather than freed under it.
- The DAC does not sleep while recording. The recording is the output after the master volume and mute.
- Not measured on a badge: the SD card's sustained write speed (the `sd test` console command prints it; 128 KB/s is needed for stereo), and how much a 8 KB write holds off the LCD, which shares the SPI bus.

## Noise and voices

`AUD_WAVE_NOISE` plays `aud_patch_t.noise` (or the channel's NRPN 1/10):
white is the original 16-bit LFSR clocked at 16x the note (bit-identical, so
the golden renders kept their hashes); pink (Kellet's economy filter) and
brown (a leaky integrator) filter an xorshift source clocked the same way;
metallic sums six squares at the TR-808 cymbal ratios; digital is a 15-bit LFSR
in short mode, clocked 93x the note so its loop sounds at the note's pitch.
The state adds 28 bytes per voice.

`aud_patch_t.voices` caps the patch's notes on a channel: past the cap the
channel's oldest note is faded (2 ms) and replaced, and notes waiting on such a
fade count, so a burst in one block keeps the cap. `voices = 1` is mono and
`legato` keeps the envelope (the same path as CC 126 and CC 68).
`audio_chord()` is a loop of `aud_note_on` with a delay step.

## Synthesis, voices and timelines

- **Pulse width** (`aud_voice.c`, `pwm_warp`): a pulse thresholds the phase at `pw`; sine, saw
  and triangle warp the phase piecewise-linearly (first `pw` of the cycle to the first half of the
  wave) so every wave but noise has PWM; `pw` 0.5 skips the warp and is the plain wave.
- **Harmony FM** (`aud_patch_t.fm_mode`, NRPN 19): the FM modulator's ratio is snapped to the nearest
  of the 16 `aud_harmony_ratio()` intervals; the FM defaults (`fm_ratio` 1.05, `fm_depth` 0) are the
  lowest values; `aud_fm_free_ratio()` gives the 16 free-mode steps from 1.05 to 2.
- **FM** (`aud_voice.c`, `osc`): a sine modulator with its own phase, at
  `fm_ratio` times the carrier's step, adds up to +-1 cycle (`fm_depth` 1) to the
  carrier's phase. One loop per waveform with FM and one without; depth 0 takes the
  one without, so it costs nothing.
- **Tilt filter**: `patch.filter = AUD_FILTER_TILT` runs the same Chamberlin
  state-variable filter and crossfades its low-pass (tilt < 0) or high-pass
  (tilt > 0) output into the dry signal by |tilt|, weight ramped across the
  segment. At tilt 0 the filter is skipped and the signal is untouched.
- **LFO**: the LFO phase advances per sample; pitch is a per-sample step
  (`2^x` as a cubic series, 0.4 % at 12 semitones, 0.002 % at 2.6) and
  tremolo a per-sample gain. Cutoff modulation stays per 64-frame segment. The
  phase is set from `lfo_phase` on a note's first segment.
- **Bit crusher**: round to 4, 8 or 12 bits after the filter and before the
  envelope gains.
- **Timeline items** are 48 bytes: tick, kind, note list (4), velocity, length,
  step, and a 32-bit mask with up to 11 parameters packed as 16 bits each over
  the parameter's range. Whole-number ranges (bits, echo, ms to 60 s) are exact;
  the rest are within 2 Q16 units. The node pool lives in the engine block.
- **Chords, arpeggios, slides, echo** are expanded by the mixer from one node.
  Echo repeats, arpeggio steps and slide steps wait in a 32-entry table
  (`AUD_DEFERS`, about 2 KB) keyed by tick, so they follow tempo changes and a
  frozen transport; a full table drops the repeat and counts `echo_dropped`.
- **Voice stealing** (`pick_victim`): fading voices, echo repeats, the channel's
  own, other channels above their `reserve`, then anything; `voices_stolen` counts
  them.
- **Transport**: `aud_transport_run(false)` stops advancing `clock` and
  `tick_pos`, releases the voices the timelines started and lets queued edits apply
  at once; `aud_transport_stop` is the playhead reset. The default grid is 960 ppqn in 4/4 (a bar is 3840 ticks); a caller may set any ppqn from 24 to 960
  (that restarts the transport). A tempo change rescales
  the fraction of the current tick, so the clock never jumps.
- **Channel gain**: `mute` and `level` (squared) move the channel's gain
  linearly over 5 ms; voices ramp to it within the segment like any other gain.
- **`aud_configure`** stages up to 16 patches in fresh slots and posts one
  command; the mixer kills the channels' voices (2 ms), resets their controllers
  and points them at the new slots in one step. Old slots are recycled two
  blocks later, as for `aud_patch_set`.

## The DAC

`port/dac_tlv320.c`. No MCLK is wired: the DAC's PLL runs from BCLK
(32 x fs for 16-bit stereo frames). PLL values come from Adafruit's
CircuitPython driver's BCLK table (22.05 and 48 kHz) and the same derivation
for 32 kHz; all three meet the datasheet's limits (comments in the file).
Interface I2S, 16 bit, BCLK and WCLK inputs; DACs to the headphone mixer
amplifiers; headphone drivers on at 1.65 V common mode; class-D off. The start
reads back J, NDAC and the data path and fails if they differ.

Auto-mute (`core/aud_automute.h`, `CONFIG_SOLANA_AUDIO_AUTOMUTE`): the mixer mutes the DAC after 500 ms of
silence, where silence is a block whose peak is at most 2 LSB (a decaying tail leaves stray +-1 samples; an
exact-zero test let them restart the count and cycle the mute, which is audible as crackle), and unmutes on
the first block above that. A failed I2C transfer is retried, never believed.

## Pitch loudness

Synthesized voices (not samples) get a pitch-dependent gain and, for low sines and triangles, bass harmonics
(`aud_voice.c`, "Pitch loudness"; `aud_set_pitch_comp(e, false)` turns both off, the host harness does so
for the older tests). Why: by the ISO 226:2003 equal-loudness contours a 63 Hz tone needs about 26 dB more
level than 1 kHz to sound as loud (32 Hz: about 39 dB), the ear is about 3 dB more sensitive at 2.5 to 4 kHz,
and earbuds roll off below 100 to 200 Hz. The curve, in dB against MIDI note, 0 dB at C5 (523 Hz):

| note | 0 to 36 (C2, 65 Hz) | 48 | 60 (C4) | 72 (C5) | 84 | 96 | 108 | 120 | 127 |
|---|---|---|---|---|---|---|---|---|---|
| dB | +9 | +7 | +3 | 0 | -1.5 | -4 | -7 | -9 | -10 |

About half of the equal-loudness difference, boost capped at +9 dB: with `AUD_VOICE_SCALE` 0.35 a lone voice
at full velocity and volume then peaks at 0.99 of full scale (the host test checks it). The table is `s_pgain`
in `aud_voice.c`. Below C2 a sine or triangle gets its 2nd and 3rd harmonic (weight 0 at C2, 0.6 each at C0
and below, sum normalised) so the pitch is heard through the harmonics when the fundamental is not played
by the headphones. Pulse and saw already have harmonics. Below about 30 Hz the physics wins: those notes
are heard as their harmonics only. Unverified on a badge: the curve is from the standard and the ear, not
measured on the badge's headphone output.

## Wiring (spec phase 0)

| Signal | Badge | DAC board |
| --- | --- | --- |
| I2S BCLK | GPIO 5 | BCK |
| I2S WS | GPIO 2 (strapping) | WSEL |
| I2S DOUT | GPIO 26 (strapping) | DIN |
| I2C SDA | GPIO 24 (shared with the TCA9534) | SDA |
| I2C SCL | GPIO 23 | SCL |
| 3V3, GND | | VIN, GND |
| Reset | | RST to 3V3 via 10 k, 1 uF to GND |

MCLK not connected. Headphones only (the speaker needs 5 V).

## Tests

- `host/`: `make test` runs 49 tests (3,153 checks) under ASan and UBSan:
  acceptance A5 to A8 and A13 to A28 on the core, the noise types and the
  per-synth voice cap, mono and legato; FM, the tilt filter, the fast LFO and its
  start phase, the bit crusher, minimum ramps, echo, voice reserves and steal
  order, chords, arpeggios and slides, items carrying parameters, live edit
  latency, mute and level, transport freeze, reset and continuous tempo, atomic
  reconfiguration and pulse width; golden render hashes (`scripts/noise.txt`
  covers the noises and polyphony, `fm.txt`, `tilt.txt`, `crush.txt` and `lfo.txt`
  the new synthesis); `make bench` prints the cost per voice and the memory
  figures without the sanitizers. `make fixtures` regenerates the WAV fixtures (ffmpeg).
- `main/lua/tests/t-audio`, `t-audio-noperm`: the Lua surface and the
  permission error (A11). Both pass in the emulator.
- `docs/examples/audio-selftest`: the self-test app (tones, waveforms, 24
  voices, sample kit, demo song, click track, event flood, per-note sweep,
  format switch, FM, tilt, fast LFO, crusher, echo, arpeggio and slide, mute and
  level, transport freeze, patch switch) with the stats on screen and every 5 s on the console.
- `docs/examples/audio-drumpad`, `docs/examples/audio-song`: examples.

- `make -C components/audio/host rectest` (and `rectest-tsan`): the recording service end to end on the host with real threads (`rec/fake_rt.c` is a pthread stand-in for FreeRTOS, a fake output port that keeps what it plays, a fake card, and an `fwrite` that can be slowed or failed): the file equals what was played, mono, both priorities with a slow card, the 90 % stop, a failed write, a stalled card, the app ending mid-recording, the header patched mid-recording, short PSRAM. 63 checks, clean under ASan, UBSan and ThreadSanitizer. `make test` has the ring and header tests (`test_rec_*`).

## Still to check on a badge

Everything here builds for the badge and runs in the emulator; these need the
hardware:

- Recording: the card's sustained write speed (`sd test`), a 10 minute recording while Wi-Fi and the display are busy (stalls, `dropped_blocks`, underruns), the stop at 90 % on the fitted 120 MB card, pulling the card mid-recording, and the UI stutter a 16 KB write causes on the shared SPI bus (the end of a recording logs the longest write and the ring peak).
- Phase 0: the wiring above, a cold boot and a reset with the DAC fitted
  (GPIO 2 and 26 are strapping pins), the bus scan at 0x18.
- The DAC set-up: PLL lock at each rate (Adafruit saw hiss at 22.05 kHz from a
  jittery BCLK on their board), output level and the -6 dB analog stage, the
  headphone pop on wake.
- A1, A2 (CPU and underruns with Wi-Fi and the display busy), A3 (no DAC), A4
  (50 launches, free PSRAM back to its start), A9 (headphone plug), A10
  (Settings across a reboot).
- Internal RAM: the engine's fixed block is 30.8 KB and the timeline pool 18 KB
  at 384 nodes, plus stack, block and DMA (about 60 KB in all; it was 90 KB with
  1,024 nodes in one 79 KB block, which a badge running LVGL and an app often
  couldn't find). Measured with a host build of `sizeof`; the badge's free heap
  (125 KB at the launcher, 110 KB with an app, largest block 96 KB, docs/C_API.md)
  is not measured with this build.
- CPU with 24 voices at full load (FM, tilt, 200 Hz vibrato, tremolo, crusher):
  the host bench measures 1.26x the cost of a low-pass saw with vibrato per voice
  (1.5x the old build's per voice; a plain voice is 1.2x the old one: the
  per-sample vibrato); see the PR for the scaled estimate. `audio.stats().cpu` on a badge is the real figure.
