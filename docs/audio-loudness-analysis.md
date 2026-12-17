# Audio loudness analysis: why full-volume notes are quiet

Status: analysis only. **No engine code was changed.** The new host tests (`components/audio/host/test_loudness.c`)
measure the engine as it is and report the gap to the -5 dBFS target as known failures.

Reproduce: `make -C components/audio/host loudness` (add `--verbose` via `./build/loudness --verbose` to list every miss,
`make loudness-strict` to make misses fail, `./build/loudness --csv` for the raw matrix).

## 1. Summary

* A "full volume" note (velocity 127, CC 7 = 127, patch volume 1.0, channel level 1.0, master 1.0, pan centre) peaks at
  **-12.1 dBFS at C5**, not -5. Across C1 to C8 the peak runs from **-3.1 dBFS down to -19.1 dBFS**, i.e. a **16 dB spread**
  that comes from the pitch loudness compensation curve.
* The fixed part of the loss is **7.1 dB**: `AUD_VOICE_SCALE` 0.35 (-9.1 dB) plus the centre pan law (-3.0 dB) put a
  full-scale oscillator at -12.1 dBFS.
* In real use more is lost on top, none of it visible in the engine's own numbers: the engine's channel volume (CC 7) resets to 100
  (-4.2 dB), Settings volume defaults to 8 (-6 dB), the microstep sliders and glyph volume are squared curves, and the
  **WAV export is recorded after the master stage, so it carries the Settings volume too**.
  microstep with every slider at maximum and Settings at 10 gives **-16.3 dBFS**; with microstep's defaults and Settings 8 it
  gives **-38.3 dBFS** (peak of a C5 sine).
* Headroom is not a problem for single notes (a lone voice is 12 dB under full scale), but it is for chords once the level
  is raised: see section 5.

## 2. How the signal chain was measured

All numbers are sample peaks (dBFS, re 32768) of the steady part (400 to 800 ms) of a sustained note, stereo 32 kHz, as
`audio.c` runs the engine (the engine's default pitch compensation is on). RMS is reported next to it in the test output.
Envelope sustain is 1.0 so the envelope is not part of the loss (the stock patch has sustain 0.8, which would add -1.9 dB).

## 3. Where the gain goes

| Stage | Where | Effect (dB) | Evidence |
|---|---|---|---|
| Oscillator | `aud_voice.c` | 0 (full scale) except noise "digital" -2.5 | test 1b: all waves identical at -12.1 with compensation off |
| Envelope | `env_advance` | 0 at sustain 1.0 (sustain 0.8 = -1.9) | patch default |
| Velocity | `aud_voice.c:1041` `(v/127)^2` | 0 at 127; **-4.2 at 100** (the Lua default) | stage test |
| Channel volume CC 7 | `aud_voice.c:1043` `(cc/127)^2` | 0 at 127; **-4.2 at 100, the value `aud_chan_reset` sets** | stage test |
| Expression CC 11 | same | 0 (resets to 127) | |
| Patch volume | `AUD_P_VOLUME` | 0 at 1.0; microstep carries the step volume here | |
| Channel level and mute | `c->gain` | `level^2`; level 0.5 = -12.0 | stage test |
| **Voice scale** | `AUD_VOICE_SCALE` 22938 | **-9.1** | chain check in test 2 |
| **Pan law** | `aud_pan_l/r`, 23170/32768 at centre | **-3.0 per channel** (hard pan: 0) | hard pan -9.1 vs centre -12.1 |
| Pitch loudness curve | `aud_pitch_gain_q16` | **+9 (C2 and below) .. 0 (C5) .. -10 dB (12.5 kHz)** | test 1 matrix |
| Bass harmonics | `aud_bass_harm_q16` (sine/triangle below C2) | sine and triangle sit 4 dB lower than saw/pulse at note 24 | test 1 matrix |
| Damping | `AUD_P_DAMPING` | saw: -0.5 at 0.5, -3.4 at 1.0; square: 0 (peak) | stage test |
| Mix | `L[i] += t[i]*gl >> 16` | sum, no scaling | chord test |
| Master gain | `aud_set_master` = Settings x app volume | Settings 10 = 0, 9 = -3, **8 (default) = -6**, 7 = -9 | test 4 |
| Limiter and soft clip | `master()`, knee at 24576 (-2.5 dBFS), ceiling 32767 | transparent below -2.5 dBFS; instant attack, ~100 ms release | test 3 |
| Dither | `e->dither` | +-1 LSB, off by default | |
| Recording tap | `rec_tap()` after `aud_render` | **0 dB, but taken after master, so Settings volume is in the file**; mono downmix `(L+R)>>1` | test 4 |
| I2S write | `audio_port_write` | 16 bit direct, no shift or gain | `audio_port_esp.c` |
| DAC | `dac_tlv320.c` | digital volume 0 dB; **headphone analog attenuation about -6 dB (`HP_ATTN` 0x0C)** and driver gain 0 dB; playback only, not host-testable | code comments |

The chain predicts -12.1 dBFS for a full-scale oscillator at C5 (0.35 x 0.7071) and the test confirms it to 0.1 dB.

### Measured peak, full volume (dBFS)

| MIDI note | 24 | 36 | 48 | 60 | 69 | 72 | 84 | 96 | 108 |
|---|---|---|---|---|---|---|---|---|---|
| sine, triangle | -7.0 | -3.1 | -5.1 | -9.1 | -11.4 | -12.1 | -13.6 | -16.1 | -19.1 |
| saw, square, pulse, noise | -3.1 | -3.1 | -5.1 | -9.1 | -11.4 | -12.1 | -13.6 | -16.1 | -19.1 |
| compensation off, any wave | -12.1 | -12.1 | -12.1 | -12.1 | -12.1 | -12.1 | -12.1 | -12.1 | -12.1 |

RMS is lower: sine 3.0 dB under its peak, saw and triangle 4.8 dB, square and pulse 0 dB, noise 4 to 9 dB.

### Measured stage effects at C5 (sine, relative to -12.1 dBFS)

| Case | Peak dBFS |
|---|---|
| full volume | -12.1 |
| velocity 100 (Lua default) | -16.3 |
| CC 7 = 100 (engine default) | -16.3 |
| both | -20.4 |
| Settings volume 8 (default) | -18.1 |
| microstep, all sliders and glyph volume at max, Settings 10, CC 7 untouched | **-16.3** |
| same, Settings 8 | -22.3 |
| microstep defaults (glyph 8/16, sliders 75%, Settings 8) | **-38.3** |
| Settings test tone (patch volume 0.5) | -18.1 |

## 4. Suggested changes

Levels below for S1 and S2 are **measured** on a scratch copy of the engine with exactly those two edits (all 109 loudness checks
pass with `--strict`: every wave, every pitch -5.0 dBFS at centre pan; noise generators -5.0 to -7.5 because they are
random or, for "digital", generated at 0.75 amplitude). Nothing was committed to the engine.

**S1. Raise the voice scale to 0.795 (`AUD_VOICE_SCALE` 52115).** +7.1 dB: a full-volume centre-panned voice peaks at -5.0 dBFS.
Hard-panned voices peak at -2.0 dBFS (they were -9.1), which is inside the soft-clip knee (-2.5), so a hard-panned note gets a
touch of soft limiting. Keep the constant-power pan law.

**S2. Make the pitch compensation curve opt-in, or flat by default.** The curve moves loudness by up to 16 dB between C1 and C8, so
"close to -5 dBFS across notes" and "perceptually equal loudness" cannot both hold. Options:
* A (recommended, measured): default `pitch_comp_off = true` in `aud_init`; the curve and bass harmonics stay available through
  `aud_set_pitch_comp`. Every pitch lands at -5.0 dBFS.
* B (computed, not run): keep compensation but clamp it to cuts only (boost 0 dB), with S1. Notes up to C5 sit at -5.0 dBFS, and the
  highs fall: C6 -6.5, C7 -9, C8 -12, C9 -14, G9 -15 dBFS. This fails the flat target above C5, so the test would have to shorten its pitch range.

**S3. Send CC 7 = 127 for every channel from microstep (`audio_adapter.c`), or reset `c->vol` to 127 in `aud_chan_reset`.** +4.2 dB for
everything that does not send CC 7. The microstep side leaves the engine's GM-style default (100) alone; the engine side fixes it for every app. Either way, with S1 to S3,
microstep with sliders at max and Settings 10 plays at -5.0 dBFS.

**S4. Take the export before the Settings volume.** Today the Settings volume (`s_vol_q16[8]` = -6 dB by default) is part of the engine master, and the recording tap
sits after it. Moving the Settings volume to the DAC's digital volume registers (`P0_LVOL/RVOL`, 0.5 dB steps), or
applying it after `rec_tap()`, makes the file independent of the listening volume. After S1 to S3 a default-Settings export would go from -11.0 to -5.0 dBFS. Needs a
change in `audio.c` and `dac_tlv320.c`; the app volume stays in the engine.

**S5. Playback only: review the analog stage.** `HP_ATTN` costs about 6 dB and the headphone drivers are at 0 dB gain (up to +9 dB available). Not host-testable and affects
the safe maximum headphone level, so it needs a bench check; leave it alone for now.

**S6. microstep defaults (a product decision).** Glyph volume default 8/16 (-6 dB), channel and master sliders at 75% squared (-5 dB each) and the
Settings default of 8 (-6 dB) together take 22 dB off a default note. With S1 to S3 a default note would play at about -27 dBFS. Raising the defaults (for
example 100% sliders, glyph 16/16 for a new patch, Settings 9 or 10) is a design choice, not an engine fix.

### Expected levels after S1 + S2A + S3 (C5 sine peak, dBFS)

| Case | Today | After |
|---|---|---|
| full volume, Settings 10 | -12.1 | -5.0 |
| microstep, sliders and step volume at max, Settings 10 | -16.3 | -5.0 |
| same, Settings 8 | -22.3 | -11.0 (-5.0 with S4) |
| hard-panned full volume | -9.1 | -2.0 |
| microstep defaults | -38.3 | -27 |

### Clipping risk of S1

Chords are the issue. Three full-volume voices of C5 (root, third, fifth) peak at -3.1 dBFS today without touching the limiter. With S1 the sum
asks for more than full scale: the limiter pulls the gain down to 0.63 (-4 dB) and the peak sits at -0.6 dBFS, RMS -6.7 dBFS. Eight stacked saws: limiter
gain 0.67, peak -0.6 dBFS. `st.clipped` stayed 0 in all of these, so the soft clip and limiter hold, but:
* loud chords will be compressed (4 dB of gain reduction with a 100 ms release can be heard as pumping);
* echo repeats, unison and detuned doubles add up in the same way;
* two voices of the same pitch in phase add +6 dB: -5 becomes +1, so the limiter is always involved there.

Mitigations if the pumping is audible: lower `AUD_VOICE_SCALE` to about 0.6 (-2.4 dB, single notes at -7.4 dBFS), a longer limiter release, or a
polyphony-dependent per-voice scale. The loudness tests assert single notes only, so these do not move the -5 dBFS contract.

### What changing the engine will touch

Running `make test` on the scratch copy with S1 and S2A gave 16 failures: the 3 already failing on `main` (`test_short_timeline_pool` and
`test_ranges_and_items`: timeline nodes 256, unrelated to loudness), 4 absolute-step checks in `test_a7_waveforms_no_clicks` (the thresholds were tuned for the old level) and 9 golden hashes (`make golden` re-records them after a listening check).
The loudness suite needs no change for S1 + S2A + S3. The README text about `AUD_VOICE_SCALE` and the pitch curve needs updating, and
`docs/LUA_API.md` should state the new full-volume peak.

## 5. The tests

`components/audio/host/test_loudness.c`, built by `make loudness` (not part of `make test`, so CI is not red until the engine is retuned):

1. Matrix: 10 waveforms (sine, triangle, saw, square, pulse 25%, five noises) x 9 pitches (C1 to C8): peak must be -5 dBFS +-1.5 dB
   (noise +-3 dB, notes below C2 and above C7 get 1.5 dB extra). RMS is reported. **65 of 109 checks fail today and are reported as KNOWN-FAIL.**
2. The same notes with pitch compensation off.
3. Stage breakdown (velocity, CC 7, pan, mono, patch volume, Settings volume, channel level, microstep levels, damping) and a check that
   the measured level matches the gain chain.
4. Headroom with chords and many voices at a louder level.
5. Settings volume and the recording tap (stereo and mono file, hard-pan downmix).

`make loudness-strict` (or `./build/loudness --strict`) turns the known failures into hard failures: switch CI to that once the engine is retuned.
Hard checks that must pass today (measurement sanity, gain chain, no clipping on one note, master 0 silent, master 0.5 = -6 dB, tap is level-neutral, never past full scale) pass.
