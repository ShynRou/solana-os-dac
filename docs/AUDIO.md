# Audio

The audio engine of Solana OS: 24 synth and sampler voices, a MIDI-style event interface, a
tick clock with per-channel timelines, a Standard MIDI File player and a mixer that runs on
its own task, played through the TLV320DAC3100 on the headphone jack. This is the guide and
the reference for all of it, for Lua apps, C apps and firmware code. It describes the engine
as built from this tree; every name, argument and range here was checked against the code
(`components/audio`, `main/lua/lua_audio.c`, `sdk/c/include/badge.h`).

Short forms live elsewhere: the Lua `audio` section of [LUA_API.md](LUA_API.md#audio-permission-audio-solana-os-220)
is the summary, [C_API.md](C_API.md) lists the C
wrappers, and [components/audio/README.md](../components/audio/README.md) is about how the
component is built. Working apps: [apps/audio-test-lua](../apps/audio-test-lua),
[apps/audio-test-c](../apps/audio-test-c), and in `docs/examples/`: `audio-selftest`,
`audio-drumpad` and `audio-song`.

## Contents

1. [Overview](#1-overview)
2. [Conventions](#2-conventions)
3. [Quick start](#3-quick-start)
4. [Initialisation, reset and stats](#4-initialisation-reset-and-stats)
5. [Patches and banks](#5-patches-and-banks)
6. [Parameters and the three layers](#6-parameters-and-the-three-layers)
7. [Notes, handles and per-note control](#7-notes-handles-and-per-note-control)
8. [Controllers, RPN and NRPN](#8-controllers-rpn-and-nrpn)
9. [The clock, the grid and the transport](#9-the-clock-the-grid-and-the-transport)
10. [Timelines: items and edits](#10-timelines-items-and-edits)
11. [Chords, arpeggios, slides and echo](#11-chords-arpeggios-slides-and-echo)
12. [Songs](#12-songs)
13. [Switching patches atomically: audio.configure](#13-switching-patches-atomically-audioconfigure)
14. [Mute, level and the volume curve](#14-mute-level-and-the-volume-curve)
15. [Voices: allocation, stealing and reserves](#15-voices-allocation-stealing-and-reserves)
16. [Timing and latency rules](#16-timing-and-latency-rules)
17. [Performance and memory budgets](#17-performance-and-memory-budgets)
18. [Build options](#18-build-options)
19. [Troubleshooting](#19-troubleshooting)
20. [Reference: Lua](#20-reference-lua)
21. [Reference: C](#21-reference-c)

## 1. Overview

```
app (Lua or C task)                     mixer task "audio"                   I2S0 DMA
audio.note_on, audio.insert, ... --->  aud_render(256 frames)  --->  int16 --->  6 x 256 frames --> DAC
   single-producer rings                events split the block                  (48 ms at 32 kHz)
   (calls never block)                  at their sample; the
                                        timelines run on the tick clock
```

- **Channels and voices.** 16 channels (0..15) share 24 voices. A channel plays one instrument:
  a *synth* (a patch of oscillator, envelope, filter and LFO settings) or a *bank* of samples.
  Channels are MIDI channels: a Standard MIDI File plays on them unchanged.
- **Output.** 22 050, 32 000 (default) or 48 000 Hz, stereo (default) or mono, 16 bit. Voices are
  summed, scaled by the master gain, passed through a limiter and written to the DAC.
- **Events.** Anything an app does now (a note, a controller, a parameter) is an *immediate event*:
  a small record in a ring buffer the mixer reads at the start of every block and applies at its
  sample. The call returns at once.
- **Timelines.** Anything that has a musical position is a *timeline item* on a channel. The
  engine counts ticks of a tempo clock that is locked to the sample clock, so it never drifts, and
  plays each item at its tick. An app that writes the next bar a bar ahead keeps perfect time while
  its own code stalls, collects garbage or reads the card.
- **Optional hardware.** Without the DAC, `audio.available()` is false and every other call does
  nothing and returns success (or `nil` for the calls that make something). With the firmware option
  `CONFIG_SOLANA_AUDIO` off, the same. The emulator plays through the browser after the first click
  or key.

| Surface | Where | Used by | Covers |
|---|---|---|---|
| Lua `audio` module | `main/lua/lua_audio.c` | Lua apps (permission `audio`) | everything |
| C SDK `audio_*` | `sdk/c/include/badge.h` | C apps compiled to WebAssembly (permission `audio`) | the basic calls; the rest through the raw ABI ([section 21.2](#212-the-c-sdk-badgeh-and-the-raw-abi)) |
| Firmware C API | `components/audio/include/audio.h` | the OS, Settings, `lua_audio.c` | everything |
| Engine core | `components/audio/core/aud.h` | the mixer, the emulator, the host tests | everything, no OS underneath |

### Lifecycle

Nothing runs until an app makes its first audio call that needs the engine. That call allocates the
engine (hot state in internal RAM, the rest and the sample pool in PSRAM), starts the I2S output and
the mixer task. `audio.available()` and `audio.stats()` never start it. When the app exits, the OS
silences everything, stops the task and frees all of it; an app does not clean up after itself.

The DAC powers down after 10 seconds (`CONFIG_SOLANA_AUDIO_SILENCE_S`) in which nothing sounds and
nothing is scheduled: the mixer stops rendering, the engine clock pauses with it, and the next
audio call wakes it (the headphone driver ramps up over about 150 ms). A timeline with items on it
counts as "scheduled", so a playing sequencer never sleeps.

The badge's Settings has a Sound page: volume 0..10 (0 is mute, 1..10 are 3 dB apart up to full scale,
default 8, which is -6 dB), a mute switch and a 440 Hz test tone. They apply on top of
`audio.volume()` and are kept across reboots.

### Threads

Exactly two sides touch the engine. The *producer* is the app's thread: every call here runs on it,
writes into a ring and returns; it never waits for the mixer. The *consumer* is the mixer task, which
owns voices, channels, timelines and the sequencer, so it needs no locks. If a ring is full, the
call fails (or the event is dropped and counted) instead of blocking.

## 2. Conventions

| Thing | Convention |
|---|---|
| Channels | integers 0..15. A channel outside that raises an error in Lua |
| Notes | MIDI numbers 0..127, 60 = middle C, 69 = A4 = 440 Hz |
| Velocity | 1..127. Velocity 0 is a note-off. Loudness goes with the square of velocity (127 is full, 64 is about -12 dB) |
| Delays | whole milliseconds from the call, `0` = at the next block. At most 600 000 (10 minutes); larger values are clamped |
| Musical times | ticks of the transport clock, integers. Where a beat is `ppqn` ticks and a bar `ppqn * beats` ticks ([section 9](#9-the-clock-the-grid-and-the-transport)) |
| Parameter values | floats in the parameter's own units ([section 6](#6-parameters-and-the-three-layers)): levels 0..1, times in ms, rates in Hz, depths in semitones, detune in cents. Times are rounded to whole milliseconds |
| Synth and bank handles | small integers 1..63 (shared by synths and banks) |
| Note handles | Lua and the C SDK: an integer from 2^30 up (`0x40000000 | serial`), so `note_off(handle)` and `note_off(channel, note)` cannot be mixed up. Firmware C: the bare serial, never 0 |
| Songs | a Lua object (`audio.song`) or a C SDK object (`audio_song`); 4 per app |
| Numbers in Lua | the badge's Lua has 32-bit integers and 32-bit floats. Keep tick arithmetic in integers (`//`, `%`): an app that runs for hours passes the 2^24 where a float stops counting single ticks |

**Errors.** A call returns `true` or its value, or `nil` and a reason. A mistake in the call itself
(a channel outside 0..15, an unknown parameter or wave name, a table that is not a table, more than
256 items, missing permission) raises an error instead.

| Reason (Lua) | Code (C) | Meaning |
|---|---|---|
| `"bad argument"` | `AUD_ERR_ARG` -1 | a value out of range or in the wrong state for the call |
| `"full"` | `AUD_ERR_FULL` -2 | a queue, table or pool is full, or a note could not start (also velocity 0 and notes outside 0..127 on `note_on`) |
| `"out of audio memory"` | `AUD_ERR_NOMEM` -3 | the sample pool is full, or the engine could not allocate |
| `"not a file the audio loader reads"` | `AUD_ERR_FORMAT` -4 | a bad WAV or MIDI file |
| `"stereo WAV: convert it to mono"` | `AUD_ERR_STEREO` -5 | a stereo WAV |
| `"not now"` | `AUD_ERR_STATE` -6 | for example `audio.init` with another format after the app made something |
| `"no DAC"` | `AUD_ERR_NODEV` -7 | the badge has no DAC (firmware C only; Lua apps check `audio.available()` first) |
| `"<path>: not found"` | | a bundled file that is not there |

The C SDK maps every failure to `BADGE_ERR` (-1) and keeps the reason for `badge_error()`.

## 3. Quick start

### Lua

`app.json` needs `"permissions": ["audio"]`. This app plays a note on SELECT and a looping bass
line from the sequencer.

```lua
ui.bg("bg")
local info = ui.label(10, 10, "", {w = 300})
if not audio.available() then info:text("No audio DAC on this badge") return end

audio.init{rate = 32000, channels = 2}                 -- optional: this is the default

local lead = audio.synth{wave = "pulse", pw = 0.25, adsr = {5, 100, 0.6, 180}, volume = 0.6}
local bass = audio.synth{wave = "saw", voices = 1, adsr = {2, 150, 0.6, 60},
                         filter = {cutoff = 0.4, res = 0.4}, volume = 0.6}
audio.assign(0, lead)                                  -- a channel plays one synth or bank
audio.assign(1, bass)

function on_key(k, rep)
  if k == "select" and not rep then
    local h = audio.note_on(0, 72, 100)                -- channel, note, velocity -> a note handle
    audio.note_off(h, 300)                             -- release it 300 ms from now
    return true
  end
  return k ~= "back"
end

audio.transport{bpm = 110, ppqn = 480, beats = 4}      -- the clock: 480 ticks a beat, 1920 a bar
local g = audio.grid()                                 -- {ppqn = 480, beat = 480, bar = 1920, bpm = 110}
local line = {36, 36, 43, 36}
local next_bar = audio.clock() // g.bar + 1

local function bar_items()
  local items = {}
  for i, n in ipairs(line) do
    items[i] = {(i - 1) * g.beat, "note", n, 100, g.beat // 2}   -- tick (from the bar), "note", note, velocity, length
  end
  return items
end

function on_tick()
  if next_bar * g.bar - audio.clock() < 2 * g.bar then           -- keep two bars queued ahead
    if audio.insert(1, bar_items(), {at = next_bar * g.bar}) then next_bar = next_bar + 1 end
  end
  info:text(tostring(audio.stats()))                              -- cpu 3.1% (peak 4.0%), underruns 0, ...
end
```

### C (SDK)

The same in a C app (`#include "badge.h"`, permission `audio`). Calls that have no wrapper yet are
reached through the raw ABI, see [section 21.2](#212-the-c-sdk-badgeh-and-the-raw-abi).

```c
#include "badge.h"

void on_start(void)
{
    if (!audio_available()) {
        ui_hint("No audio DAC on this badge");
        return;
    }
    audio_init(32000, 2);
    audio_synth_opts lead = {.wave = "pulse", .pw = 0.25f, .adsr = &(audio_adsr){5, 100, 0.6f, 180}, .volume = 0.6f};
    audio_assign(0, audio_synth_new(&lead));
    audio_transport(110.0f, 480, 4);
}

int32_t on_key(int32_t key, int32_t repeat)
{
    if (key == KEY_SELECT && !repeat) {
        int32_t h = audio_note_on(0, 72, 100, 0);      // a note handle, or BADGE_ERR
        if (h > 0) {
            audio_note_off(h, 300);
        }
        return 1;
    }
    return key != KEY_BACK;
}
```

### C (firmware)

Code inside the OS calls `audio.h` directly (the Lua module is a thin layer over it).

```c
#include "audio.h"

void beep(void)
{
    audio_synth_t s;
    audio_synth_default(&s);
    s.wave = AUD_WAVE_PULSE;
    s.pw = 0.25f;
    int synth = audio_synth_new(&s);               // a handle, or a negative AUD_ERR_*
    audio_assign(0, synth);
    uint32_t n = audio_note_on(0, 69, 100, 0, NULL, 0);    // the note's serial, 0 when it did not start
    audio_note_off_h(n, 300);
}
```

## 4. Initialisation, reset and stats

### Format

The default is 32 000 Hz stereo. An app that wants another format says so before it makes anything:

```lua
local ok, why = audio.init{rate = 48000, channels = 1}   -- rate 22050, 32000 or 48000; channels 1 or 2
```

`audio.init` starts the engine in that format. Once the app has made a synth, bank, song or
`audio.init`, asking for a different format returns `nil, "not now"`. To change it, call
`audio.reset()` first. A reset keeps the chosen format, so the next call restarts the engine in the
same one. In mono every voice is summed to one channel at -3 dB and `pan` has no effect.

| Rate | Output latency (6 DMA blocks) | Mixer CPU (host bench, 24 voices) |
|---|---|---|
| 22 050 Hz | 70 ms | not measured (less than 32 kHz) |
| 32 000 Hz | 48 ms | 0.96% (plain), 1.19% (heavy) of one host core |
| 48 000 Hz | 32 ms | 1.40% (plain), 1.78% (heavy) |

### Reset

`audio.reset()` silences everything and forgets all the app made: synths, banks, songs, timelines,
controller state and the sample pool. The engine stops and the next call starts it again. It
returns `true`. Note handles and song objects from before are dead.

### Stats

`audio.stats()` is allowed with the permission, never starts the engine and is cheap. It returns a
table (with `tostring()` giving the one-line summary):

| Field | Unit | Meaning |
|---|---|---|
| `cpu`, `peak_cpu` | % of the mixer's core | render time over block time, smoothed over about 16 blocks; the worst block |
| `underruns` | blocks | the output ran dry and played silence: the mixer was late. Should stay 0 |
| `dropped_events` | events | immediate events lost to a full queue (256 in flight, 256 waiting for their time) |
| `voices_active` | voices | notes sounding or fading now, of 24 |
| `voices_stolen` | notes | notes that had to take a sounding voice because all 24 were busy |
| `echo_dropped` | repeats | echo repeats and arpeggio steps the engine had no room to schedule (32-entry table) |
| `pool_used`, `pool_free` | bytes | the sample and song pool |
| `rate`, `channels` | Hz, count | the output format |
| `latency` | frames | from a block being written to it leaving the jack (1 536 with the default 6 blocks) |
| `stale` | calls | calls on a note handle that had already ended |
| `ignored` | events | controllers and program changes accepted but with no effect (CC 91, 93, 95, unmapped CCs, unregistered programs) |
| `ramps_dropped` | ramps | `note_ramp` calls refused (4 per note, 32 at once) |
| `tl_free`, `timeline_free` | items | timeline items still free (the same number under two names) |
| `timeline_size` | items | timeline items in all (1 024 by default, a build option) |
| `tl_rejected` | edits | edits refused because the timeline or the staging area was full |
| `tl_late` | items or edits | arrived after their tick: items skipped, edits applied at once |
| `clipped` | samples | samples the limiter could not hold under full scale |
| `running` | boolean | the mixer is running |
| `dac_awake` | boolean | false while the DAC sleeps |
| `transport_running` | boolean | false while the transport is frozen |

The same figures are on the console: `audio` (stats), `audio tone on|off`, `audio volume 0..10`,
`audio mute on|off`.

```lua
local s = audio.stats()
if s.underruns > 0 or s.peak_cpu > 60 then print("audio is struggling", s) end
```

## 5. Patches and banks

A channel plays one *instrument*: a patch (a synth) or a bank (a sample set). `audio.assign(ch, handle)`
chooses it; `audio.assign(ch, 0)` leaves the channel silent. An unassigned channel plays nothing (a
`note_on` on it still returns a handle). Notes already sounding keep the instrument they started with.

### 5.1 Synths

`audio.synth{...}` makes a patch and returns its handle (or `nil, reason`). `audio.synth_set(handle, {...})`
replaces the patch for notes started afterwards. It replaces, it does not merge: a field you leave out
goes back to its default. Notes copy the patch when they start, so sounding notes are not touched.

| Field | Type, range | Default | Meaning |
|---|---|---|---|
| `wave` | `"sine"`, `"pulse"`, `"saw"`, `"triangle"`, `"noise"`; also `"square"`, `"pink"`, `"brown"`, `"metallic"`, `"digital"` | `"sine"` | the oscillator. `"square"` is a pulse at width 0.5; the last four are `wave = "noise"` with that `noise` |
| `noise` | `"white"`, `"pink"`, `"brown"`, `"metallic"`, `"digital"` | `"white"` | what `wave = "noise"` plays |
| `pw` | 0.05..0.95 | 0.5 | pulse width; ignored on other waves, without an error |
| `adsr` | `{attack ms, decay ms, sustain 0..1, release ms}` | `{5, 80, 0.8, 150}` | the envelope. Times 0..60 000 ms |
| `volume` | 0..2 | 1 | gain before everything else |
| `pan` | -1..1 | 0 | -1 left, 1 right, constant power |
| `detune` | -100..100 cents | 0 | |
| `portamento` | 0..10 000 ms | 0 | glide time, used when portamento is on (CC 65) or by legato |
| `voices` | 0..24 | 0 | notes this channel sounds at once with this patch: 0 no limit, 1 mono, 2..24 a cap. A new note past the cap takes over the channel's oldest (2 ms fade) |
| `mono` | boolean | false | shorthand for `voices = 1` |
| `legato` | boolean | false | with `voices = 1`: a new note while one is held keeps the envelope and only changes pitch (it glides, with portamento) |
| `reserve` | 0..24 | 0 | voices other channels may not steal from this channel ([section 15](#15-voices-allocation-stealing-and-reserves)) |
| `bits` | 4..16 | 16 | bit crusher; 16 is off. See [6.2](#62-synthesis-in-detail) for how other values behave |
| `echo` | 0..3840 ticks | 0 | echo delay for timeline notes ([section 11](#11-chords-arpeggios-slides-and-echo)) |
| `filter` | `{on, mode, cutoff, res, env, key_track, tilt}` | no filter | see below |
| `lfo` | `{rate, vibrato, tremolo, cutoff, delay, phase}` | rate 5, others 0 | see below |
| `fm` | `{ratio, depth}` | ratio 2, depth 0 | two-operator FM; depth 0 is off |

`filter` (a table switches the filter on; `on = false` keeps it off):

| Field | Range | Default | Meaning |
|---|---|---|---|
| `mode` | `"lp"`, `"tilt"` | `"lp"` | resonant low-pass, or the tilt filter |
| `cutoff` | 0..1 | 1 | corner frequency, exponential ([6.2](#62-synthesis-in-detail)) |
| `res` | 0..1 | 0 | resonance |
| `env` | -1..1 | 0 | how far the envelope moves the cutoff (envelope level times `env`, added to `cutoff`) |
| `key_track` | 0..1 | 0 | 1 makes the corner follow the note one octave per octave, centred on note 60 |
| `tilt` | -1..1 | 0 | tilt mode only: -1 low-pass, 0 bypass, +1 high-pass |

`lfo`: one LFO per voice that can drive pitch (vibrato), amplitude (tremolo) and cutoff. All three
targets are on in a synth; a channel can narrow them with NRPN 5.

| Field | Range | Default | Meaning |
|---|---|---|---|
| `rate` | 0.1..500 Hz | 5 | LFO frequency |
| `vibrato` | 0..12 semitones | 0 | pitch depth |
| `tremolo` | 0..1 | 0 | amplitude depth |
| `cutoff` | 0..1 | 0 | depth on the filter cutoff, as a fraction of the cutoff range |
| `delay` | 0..10 000 ms | 0 | fade-in of vibrato, tremolo and cutoff modulation |
| `phase` | 0..360 degrees | 0 | where the LFO starts at every new note |

```lua
local pad = audio.synth{
  wave = "saw", voices = 6, reserve = 2,
  adsr = {40, 200, 0.7, 400},
  filter = {mode = "lp", cutoff = 0.5, res = 0.3, env = 0.3, key_track = 0.5},
  lfo = {rate = 5.5, vibrato = 0.15, delay = 300},
  detune = 6, pan = -0.2, volume = 0.5,
}
local wobble = audio.synth{wave = "sine", fm = {ratio = 3.5, depth = 0.4}, bits = 8}
```

**Waves.** The oscillators are not band-limited: high saw and pulse notes alias. FM works on sine,
pulse, saw and triangle (noise and samples ignore it).

| Noise kind | What it is | Follows the note |
|---|---|---|
| `white` | a 16-bit LFSR clocked at 16 times the note frequency: higher notes are brighter | yes (brightness) |
| `pink` | white noise through a -3 dB per octave filter | no |
| `brown` | integrated white noise, -6 dB per octave: rumble, surf | no |
| `metallic` | six square waves at the TR-808 cymbal ratios, from the note: hats, cymbals, bells | yes (pitch) |
| `digital` | a 93-step looped LFSR (the 8-bit consoles' "periodic" noise) | yes (pitch) |

**Slots.** Synths and banks share handles 1..63. A patch occupies one of 64 patch slots;
`synth_set` and `audio.configure` take a fresh slot and give the old one back about two blocks
(16 ms) later, so a burst of them within that time is limited by 64 minus the patches you hold.
Handles are never reused until `audio.reset()`; a loop that makes a new synth per note runs out of
handles after 63. Change an existing synth with `synth_set` or parameters instead.

### 5.2 Banks (samples)

A bank is a list of up to 32 samples answering key and velocity ranges. A channel assigned to a bank
plays the sample that matches each note.

```lua
local kit, why = audio.bank{                       -- nil and a reason if a file won't load
  {file = "smp/kick.wav",  root = 36, keys = {36, 36}},
  {file = "smp/snare.wav", root = 38, keys = {38, 38}},
  {file = "smp/pluck.wav", root = 60, keys = {48, 84}, vel = {0, 127}, layer = 0,
   fine = 0, volume = 1, loop = {1200, 4800}, adsr = {2, 60, 0.8, 200}},
}
audio.bank_add(kit, {file = "smp/hat.wav", root = 42, keys = {42, 42}})
audio.assign(9, kit)
```

| Entry field | Range | Default | Meaning |
|---|---|---|---|
| `file` | a bundled mono WAV | required | PCM 8 or 16 bit, or IMA ADPCM (4 bit), 1 000 to 48 000 Hz |
| `root` | 0..127 | 60 | the note the recording sounds at; others are played `note - root` semitones away |
| `keys` | `{lo, hi}` 0..127 | `{0, 127}` | the notes it answers |
| `vel` | `{lo, hi}` 0..127 | `{0, 127}` | the velocities it answers |
| `layer` | 0..127 | 0 | layer for CC 70 selection: a note picks the first matching sample of layer `CC70 >> 4` (0..7); with no CC 70, layer 0; if none of that layer matches it takes any that does |
| `fine` | -100..100 cents | 0 | fine tuning |
| `volume` | 0..2 | 1 | gain of this sample |
| `loop` | `{start, end}` frames | the file's `smpl` loop, else none | a sustain loop; `end` is clamped to the length. NRPN 8 switches looping off for a channel |
| `adsr` | `{a, d, s, r}` | `{2, 0, 1, 50}` | the envelope (ms, ms, 0..1, ms) |

A sample voice has the same controls as a synth voice (volume, pan, envelope, vibrato, tremolo, bit
crusher, note and channel layers) except pulse width, FM and noise, which only apply to oscillators.
Banks have no filter until a channel switches one on with NRPN 7 (then `cutoff`, `resonance`, `tilt`
apply). Legato does not apply to samples.

**Loading.** Files come from the app's bundle (`fs` paths: lowercase, at most 64 characters), at most
256 KB each. They are decoded once into the audio pool as PCM16, 2 bytes per frame whatever the file
format: 1 second at 22 050 Hz is 43 KB, so a 256 KB ADPCM file (4 bits a sample) is up to 23 s and a
256 KB PCM16 file 5.9 s at 22 050 Hz. The pool is 1 MB by default and is freed only by `audio.reset()`
or by the app ending. Loading reads the file inside the calling callback and costs 500 instructions plus
1 per 4 bytes, so load in the top-level chunk. `components/audio/tools/audio_prep.sh` converts any file
(`audio_prep.sh -r 22050 -a in.mp3 out.wav`, ADPCM at 22 050 Hz; needs ffmpeg).

If an entry of `audio.bank{...}` fails, you get `nil` and the reason (`"smp/x.wav: not found"`,
`"smp/x.wav: stereo WAV: convert it to mono"`); the bank and the samples loaded before the failure stay
until `audio.reset()`. Limits: 16 banks, 32 samples a bank, 4 songs, the pool.

### 5.3 Programs

`audio.program(bank_msb, program, handle)` registers which instrument a *program change* selects:
`bank_msb` 0..127 is the value of CC 0, `program` 0..127 and `handle` a synth or bank. Up to 32
registrations. A program change (a song's, `audio.midi(0xC0 | ch, program)`, or a `"program"` timeline
item) then does an `audio.assign` on that channel. A program change with no registration is ignored
and counted in `stats().ignored`.

## 6. Parameters and the three layers

### 6.1 The parameters

Twenty-two parameters shape a voice. They have names, which every call that takes one accepts
(`audio.param`, `audio.note_param`, `audio.note_ramp`, `audio.map_cc`, `audio.pressure_target`, the
`note_on` bundle and the `params` of a timeline note), and values in the units below. Values outside
the range are clamped.

| Name | Unit | Range | Default | Notes |
|---|---|---|---|---|
| `volume` | gain | 0..2 | 1 | linear |
| `pan` | | -1..1 | 0 | constant power; mono output ignores it |
| `cutoff` | | 0..1 | 1 | exponential, [6.2](#62-synthesis-in-detail) |
| `resonance` | | 0..1 | 0 | |
| `attack` | ms | 0..60 000 | 5 | times: the channel layer's CCs multiply them |
| `decay` | ms | 0..60 000 | 80 | |
| `sustain` | | 0..1 | 0.8 | |
| `release` | ms | 0..60 000 | 150 | |
| `vibrato_rate` | Hz | 0.1..500 | 5 | the LFO's rate; CCs multiply it |
| `vibrato_depth` | semitones | 0..12 | 0 | |
| `vibrato_delay` | ms | 0..10 000 | 0 | fade-in of the LFO's effects; CCs multiply it |
| `tremolo_depth` | | 0..1 | 0 | |
| `pulse_width` | | 0.05..0.95 | 0.5 | pulse wave only |
| `detune` | cents | -100..100 | 0 | |
| `filter_env` | | -1..1 | 0 | envelope to cutoff |
| `portamento` | ms | 0..10 000 | 0 | |
| `fm_ratio` | times the note | 1.05..10 | 2 | any real number, not only integers |
| `fm_depth` | | 0..1 | 0 | 1 is plus or minus one cycle of phase; 0 skips the modulator |
| `tilt` | | -1..1 | 0 | tilt filter mode only |
| `lfo_phase` | degrees | 0..360 | 0 | where the LFO starts at each note |
| `bits` | bits | 4..16 | 16 | whole numbers; 16 is off |
| `echo` | ticks | 0..3 840 | 0 | timeline notes only |

### 6.2 Synthesis in detail

- **Cutoff** is exponential: `cutoff` 0 is 8.18 Hz (MIDI note 0) and each 1/135 of the range is a
  semitone, up to the filter's stability limit of `rate / 6` (3.7 kHz at 22 050 Hz, 5.3 kHz at 32 000,
  8 kHz at 48 000). The top of the knob is therefore the same sound: with the filter on, `cutoff`
  above 0.78 (22 050 Hz), 0.83 (32 000 Hz) or 0.88 (48 000 Hz) is fully open. The resonant low-pass
  is a state-variable filter; the filter state is updated in 64-frame segments (2 ms at 32 kHz).
- **Tilt filter.** `filter = {mode = "tilt"}` turns the same filter into one control. `tilt` -1 is the
  low-pass, +1 the high-pass, and between them a cross-fade of the dry signal and the filtered one by
  `|tilt|`. At exactly 0 the filter does not run at all: the signal is bit-exact the dry one. `tilt` is a
  parameter like any other, so it can be set per note and swept with `audio.note_ramp`.
- **FM.** A sine modulator at `fm_ratio` times the note's frequency, with its own phase, swings the
  phase of the voice's wave by `fm_depth` cycles either way. Voices with `fm_depth` 0 use the loop without a
  modulator and cost the same as before.
- **LFO.** One per voice. Pitch and amplitude follow it sample by sample (up to 500 Hz); cutoff
  modulation is updated every 64-frame segment. `vibrato_delay` fades vibrato, tremolo and cutoff
  modulation in over that time. The LFO always restarts at `lfo_phase` with each note, so phases 0 and 180
  swing opposite ways. Vibrato depth reaches 12 semitones whatever the pitch-bend range.
- **Bit crusher.** `bits` quantises the voice's wave before its envelope, so a release tail is the
  same crushed wave fading, not noise. 16 is a bit-exact pass-through. Values are whole numbers and
  land on one of three steps: 4 (and below) is 4-bit, 5..8 is 8-bit, 9..15 is 12-bit. The output is always
  16 bit; there is no 24-bit mode.
- **Envelopes.** Attack and release never ramp faster than 1 ms, so a rectangular envelope (attack 0,
  release 0) still does not click. `attack`, `decay` and `release` are read when their stage starts,
  `sustain` follows live. A timeline note shorter than `attack + decay + 4 ms` with `sustain` 0 is
  lengthened to that, so the note's own end does not cut the decay.
- **Pan and gain.** Pan is constant power (hard left puts all of it on the left channel at full
  gain, the centre is -3 dB on each). A voice's gain is `velocity^2 * volume * CC7^2 * CC11^2 * channel
  level^2 * 0.35`, with the velocity and controller values scaled to 0..1.
- **Pitch.** `note * 256` in 1/256 semitones plus channel bend (times its range), per-note bend,
  `detune`, coarse and fine tuning (RPN 1 and 2), portamento glide, MPE master bend and vibrato.

### 6.3 The three layers

Every parameter of a sounding note comes from up to three places, resolved every 64-frame segment:

| Layer | Set by | Lasts |
|---|---|---|
| **Patch** | `audio.synth`, `audio.synth_set`, `audio.configure`; a bank sample's envelope | copied when a note starts; later `synth_set` calls do not reach sounding notes |
| **Channel** | `audio.param`, CC, RPN, NRPN, `audio.map_cc`, pressure, `{tick, "param", name, value}` items without `ref` | until changed or until CC 121 (reset controllers); reaches notes already sounding |
| **Note** | the `note_on` bundle, `audio.note_param`, `audio.note_ramp`, the `params` of a timeline note, `{tick, "param", ..., ref = id}` items | that note |

The value of a parameter is then, in this order:

1. the note's value if the note set one, else the channel's absolute value if it set one, else the patch's;
2. the channel's relative controllers: the time and rate parameters (`attack`, `decay`, `release`,
   `vibrato_rate`, `vibrato_delay`) are multiplied by the CC factor, every other parameter gets the CC
   amount added ([section 8](#8-controllers-rpn-and-nrpn));
3. channel or polyphonic pressure, if the parameter is the channel's pressure target (`audio.pressure_target`);
4. the mod wheel (CC 1) adds up to half a semitone to `vibrato_depth`; the soft pedal (CC 67) halves
   `volume` and lowers `cutoff` by 0.05;
5. clamped to the parameter's range.

So a note's own `cutoff = 0.3` still moves with the channel's CC 74, and a channel `audio.param(ch,
"attack", 20)` still moves with CC 73. Changes are smoothed: gains are interpolated across each 64-frame
segment and `note_ramp` is computed by the mixer.

```lua
audio.synth{wave = "saw", filter = {cutoff = 0.5}}                -- patch: 0.5
audio.param(0, "cutoff", 0.8)                                     -- channel: every note on channel 0, also sounding ones
local n = audio.note_on(0, 60, 100, 0, {cutoff = 0.2})            -- note: this one, from sample 0
audio.note_ramp(n, "cutoff", 0.9, 400)                            -- a sweep the mixer computes
```

## 7. Notes, handles and per-note control

### 7.1 Starting and stopping

```lua
local h = audio.note_on(ch, note, velocity, delay_ms, {cutoff = 0.3, attack = 5, pan = -0.4})
audio.note_off(h, delay_ms)               -- by handle
audio.note_off(ch, note, delay_ms)        -- by channel and note: every voice of that note
audio.note_off({h1, h2}, delay_ms)        -- a table of handles (what audio.chord returns)
```

- `velocity` defaults to 100. Velocity 0 or a note outside 0..127 is refused (`nil, "full"`); velocity 0
  also acts as a note-off for that note.
- The optional table is the *bundle*: up to 8 parameters (by name) that apply from the note's first
  sample, in the note layer. More than 8 raises an error. Echo is ignored on immediate notes.
- A note started on a channel with no instrument returns a handle but makes no sound.
- A note-off goes through the pedals: while CC 64 is down the note keeps sounding until it comes up.
- Playing the same note on the same channel again re-uses its voice (the attack starts from the
  current level) and the earlier handle is now stale. A new note past a `voices` cap takes over the
  channel's oldest note; a mono channel takes over its one voice (or, with legato, only changes its pitch).
- A note-off is an event like any other, in time order. One scheduled for before its note starts does
  nothing and the note then sounds until something releases it: give a delayed note's note-off
  the note's delay plus its length.

`audio.chord(ch, {60, 64, 67}, vel, delay_ms, strum_ms)` starts 1..24 notes in one call, each
`strum_ms` after the one before, and returns the table of their handles (`false` for a note that
could not start). It is a loop of `note_on` calls, so it is not atomic against a full queue: it
returns `nil, "full"` only if none started.

`audio.all_off(kill)` releases every voice and clears pedals (with `kill`, a 2 ms fade instead of the
release). It does not touch the timelines: items still play.

### 7.2 Note handles

A handle names one note from `note_on` until its voice finishes (the release is done) or another note
takes the voice. Calls on a handle that has ended are ignored and counted in `stats().stale`, so a late
call can never touch someone else's note. In Lua and the C SDK a handle is `0x40000000 | serial`; the
serial is a 30-bit counter. A handle is not reused in practice: the serial counts up through 2^30 notes.

### 7.3 Per-note control

| Call | Argument units | What it does |
|---|---|---|
| `audio.note_param(h, name, value[, delay_ms])` | the parameter's units | sets one parameter on one note |
| `audio.note_ramp(h, name, value, ms)` | ms, up to 65 535 | moves it linearly from its present value to `value` over `ms`; the mixer computes it. 4 ramps a note, 32 at once (`ramps_dropped` counts refusals); a later `note_param` on the same parameter cancels the ramp. `ms` 0 is an immediate set |
| `audio.note_bend(h, semitones[, delay_ms])` | semitones, -24..24 | this note's pitch offset, added to the channel's bend |
| `audio.note_pressure(h, amount[, delay_ms])` | 0..1 | polyphonic aftertouch: what the channel's pressure target moves |

```lua
local n = audio.note_on(0, 48, 100)
audio.note_param(n, "resonance", 0.7)
audio.note_ramp(n, "cutoff", 0.05, 1500)       -- close the filter over 1.5 s
audio.note_bend(n, -2, 200)                    -- two semitones down in 200 ms from now
audio.note_off(n, 2000)
```

### 7.4 Channel pitch, pressure and raw MIDI

| Call | Meaning |
|---|---|
| `audio.bend(ch, amount[, delay_ms])` | `amount` -1..1 of the channel's bend range. The range is 2 semitones; RPN 0 changes it (0..96 semitones); on MPE channels it is 48 |
| `audio.pressure(ch, amount[, delay_ms])` | channel pressure 0..1. It moves what `audio.pressure_target` selects (default: `vibrato_depth` by +0.5 semitone at full pressure) |
| `audio.pressure_target(ch, name[, amount])` | the parameter pressure moves, and by how much at full pressure (default 1). For `volume`, `pan`, `cutoff`, `resonance`, `sustain`, `vibrato_depth` (semitones), `tremolo_depth`, `pulse_width`, `detune` (cents), `filter_env`, `fm_ratio`, `fm_depth`, `tilt` and `lfo_phase` the amount is added in the parameter's units times the pressure; for `attack`, `decay`, `release`, `vibrato_rate` and `vibrato_delay` the parameter is multiplied by `1 + amount * pressure`. Do not target `portamento`, `bits` or `echo` |
| `audio.map_cc(ch, cc, name, min, max)` | binds an otherwise unused controller number (0..127) to a parameter: the value 0..127 sets the channel-layer parameter from `min` to `max` (API units). 8 bindings per channel, 64 per run. Controllers that already mean something ([section 8](#8-controllers-rpn-and-nrpn)) cannot be re-bound |
| `audio.mpe{first = 1, last = 15}` | MPE: the channels `first..last` get one voice each and a 48-semitone bend range, with the channel below `first` as the master channel whose bend applies to all. `audio.mpe(false)` ends it |
| `audio.midi(status, d1, d2[, delay_ms])` | a raw 3-byte message: note off `0x8n`, note on `0x9n` (velocity 0 is note off), polyphonic pressure `0xAn`, controller `0xBn`, program `0xCn` (`d1` is the program), channel pressure `0xDn`, bend `0xEn` (`d1` the low 7 bits, `d2` the high 7) |

Pressure and polyphonic pressure combine: the larger of the two drives the target.

## 8. Controllers, RPN and NRPN

`audio.cc(ch, cc, value[, delay_ms])` sends a controller, `value` 0..127 (clamped). The controllers
apply to the channel's layer ([section 6.3](#63-the-three-layers)). Controllers that adjust a parameter
are *relative*: they move it from whatever the patch or the note sets, so 64 means "as set".

| CC | Name | Effect |
|---|---|---|
| 0 | bank select (MSB) | the bank for the next program change; CC 32 is stored and not used |
| 1 | modulation | adds `value / 127 * 0.5` semitone to `vibrato_depth` |
| 5 | portamento time | sets `portamento` on the channel: `value^2 * 2000 / 16129` ms (0..2000) |
| 6, 38, 96, 97 | data entry, LSB, increment, decrement | the value of the selected RPN or NRPN |
| 7 | channel volume | gain `(value / 127)^2`; default 100 |
| 10 | pan | sets `pan` on the channel: `(value - 64) / 63`, clamped to -1..1 |
| 11 | expression | gain `(value / 127)^2`; default 127 |
| 64 | sustain pedal | held while value >= 64: note-offs wait until it comes up |
| 65 | portamento on/off | on while >= 64 |
| 66 | sostenuto | holds the notes sounding when it went down |
| 67 | soft pedal | halves `volume`, lowers `cutoff` by 0.05 |
| 68 | legato | while >= 64 the channel plays one voice and a new note keeps the envelope, changing only the pitch |
| 70 | variation | banks: selects the layer, `value >> 4` (0..7). Synths: selects the wave, `value * 5 / 128`: 0..25 sine, 26..51 pulse, 52..76 saw, 77..102 triangle, 103..127 noise (NRPN 0 wins) |
| 71 | resonance | adds `(value - 64) / 128` (-0.5..+0.5) |
| 72 | release | multiplies `release` by `10^((value - 64) / 64)`: 0.1x at 0, 1x at 64, 9.65x at 127 |
| 73 | attack | the same factor on `attack` |
| 74 | cutoff | adds `(value - 64) / 128` to `cutoff` |
| 75 | decay | the same factor on `decay` |
| 76 | vibrato rate | the same factor on `vibrato_rate` |
| 77 | vibrato depth | adds `(value - 64) / 64` semitone |
| 78 | vibrato delay | the same factor on `vibrato_delay` |
| 84 | portamento control | the next note glides from this note number (needs a `portamento` time above 0) |
| 92 | tremolo depth | adds `value / 127` to `tremolo_depth` (0 is "no change", not centred) |
| 94 | detune | adds `(value - 64) * 100 / 64` cents |
| 98, 99 | NRPN LSB, MSB | select an NRPN |
| 100, 101 | RPN LSB, MSB | select an RPN |
| 120 | all sound off | 2 ms fade of the channel's voices, pedals ignored |
| 121 | reset all controllers | volume 100, expression 127, pan centre, pedals and modes off, bend 0 and the range back to 2 (or 48 on an MPE channel), tuning 0, NRPN overrides and every channel-layer parameter cleared. The instrument, mute and level, `map_cc` bindings and the pressure target stay |
| 123 | all notes off | releases the channel's voices, clears the sustain pedal |
| 126, 127 | mono, poly | mono on (one voice, like `voices = 1`), off |
| 91, 93, 95, 124, 125 | reverb, chorus, phaser, omni | no effect (there is no effects bus); counted in `stats().ignored` |
| any other | | whatever `audio.map_cc` bound it to; otherwise ignored and counted |

Two controller events for the same channel and controller within the same 64-frame segment are
merged into the later one when the controller only sets a value (CC 1, 7, 10, 11, 70..78, 92, 94).
Pedals, mode and data-entry controllers always all arrive.

### RPN

`audio.rpn(ch, number, value)` selects an RPN (MSB 0) and sends the value as data entry: values below
128 are sent as the MSB alone, larger ones (to 16 383) as MSB and LSB.

| RPN | Meaning | Value |
|---|---|---|
| 0 | pitch-bend range | MSB semitones, LSB cents; at most 96 semitones. Send `semitones * 128` to set whole semitones and zero the cents: a bare `12` keeps the cents of the last data LSB |
| 1 | fine tuning | 14 bits, centre 8192, plus or minus 100 cents (`8192 + cents * 81.92`) |
| 2 | coarse tuning | MSB semitones, centre 64 (`64 + semitones`) |

### NRPN

`audio.nrpn(ch, number, value)` selects NRPN MSB 1 and LSB `number`, and sends `value` (0..16 383, as for
RPN). These set channel-layer parameters or overrides for notes started afterwards. They exist for MIDI
files and controllers; apps can call `audio.param` with a name instead.

| LSB | Sets | Value |
|---|---|---|
| 0 | wave | 0 sine, 1 pulse, 2 saw, 3 triangle, 4 noise (override for later notes) |
| 1 | `pulse_width` | percent, 5..95 |
| 2 | `filter_env` | percent, 0..100 (negative amounts only through `audio.param`) |
| 3 | filter key tracking | percent, 0..100 |
| 4 | `vibrato_rate` | hundredths of a hertz, 10..2000 (0.1..20 Hz) |
| 5 | LFO targets | bit mask: 1 pitch, 2 amplitude, 4 cutoff |
| 6 | `sustain` | percent, 0..100 |
| 7 | filter | 0 off, 1 low-pass, 2 tilt (anything larger is low-pass) |
| 8 | sample loop | 0 off, anything else on |
| 9 | sample fine tune | `8192 + cents`, plus or minus 100 |
| 10 | noise kind | 0 white, 1 pink, 2 brown, 3 metallic, 4 digital |
| 11 | `fm_ratio` | hundredths, 105..1000 |
| 12 | `fm_depth` | percent, 0..100 |
| 13 | `tilt` | `8192 + percent`, plus or minus 100 |
| 14 | `lfo_phase` | degrees, 0..360 |
| 15 | `bits` | 4..16 |
| 16 | `echo` | ticks, 0..3 840 |
| 17 | `vibrato_rate` | tenths of a hertz, 1..5000 (up to 500 Hz) |

```lua
audio.rpn(0, 0, 12 * 128)        -- bend range of channel 0: 12 semitones, 0 cents
audio.nrpn(0, 7, 2)              -- the tilt filter on channel 0 (for notes started afterwards)
audio.nrpn(0, 13, 8192 - 50)     -- tilt -0.5
audio.map_cc(0, 16, "vibrato_rate", 0.1, 12)   -- CC 16 now sets the LFO rate on channel 0
audio.cc(0, 16, 64)
```

## 9. The clock, the grid and the transport

The engine counts **ticks** of a tempo clock. A tick is a 32-bit count derived from the sample count with
a fractional carry, so it never drifts against the sound and a tempo change never makes it jump. The clock
starts at tick 0 with 120 BPM, 480 ticks a beat and 4 beats a bar.

| Setting | Range | Meaning |
|---|---|---|
| `bpm` | 20..300, fractional allowed | quarter notes a minute |
| `ppqn` | 24..960 | ticks per quarter note (the beat) |
| `beats` | 1..16 | beats a bar; a bar is `ppqn * beats` ticks |

A smaller `ppqn` is a coarser grid but costs nothing: choose the number whose divisions you need. 960 holds
a 16th note as 240 ticks, a 32nd as 120, a triplet 16th as 160 and a 256th as 15.

```lua
audio.transport{bpm = 120, ppqn = 960, beats = 4}      -- set the grid once, first (see the note below)
local g = audio.grid()          -- {ppqn = 960, beat = 960, bar = 3840, bpm = 120}
local now = audio.clock()       -- the tick being rendered: the start of the latest block
local heard = audio.heard()     -- the tick at the jack: clock minus the output latency (use it for lights and displays)
```

`audio.clock()` is where the mixer is; the listener is about 48 ms (at 32 kHz) behind it, which is
`audio.heard()`. Schedule against the clock, display against `heard`.

### `audio.transport{...}`

```lua
audio.transport{bpm = 150, quant = "bar"}   -- the tempo changes at the next bar -> the tick it applies at
audio.transport{bpm = 150, quant = "now"}   -- at once (within a block); the clock stays continuous
audio.transport{run = false}                -- freeze: the clock, the timelines and the echo/arpeggio/slide steps stand still
audio.transport{run = true}                 -- carry on from the same tick
audio.transport{reset = true}               -- the playhead back to 0, every timeline cleared; same as audio.transport_stop()
```

| Field | Meaning |
|---|---|
| `bpm`, `ppqn`, `beats` | change the tempo or the grid. Unmentioned fields stay as they are |
| `quant` | when a tempo change applies: ticks, `"now"` (0, the earliest allowed tick), `"tick"`, `"beat"` or `"bar"` |
| `run` | `false` freezes, `true` resumes |
| `reset` | the playhead reset: clears every timeline, every staged edit and the song position and puts the clock at 0, before the other fields are applied |

Return: the tick a tempo change applies at, or `true` if only `run` or `reset` were given. Errors come back as
`nil, "bad argument"` (a tempo outside 20..300, a `ppqn` outside 24..960, `beats` outside 1..16).

- **A tempo change** is applied at the first `quant` boundary at or after the lock point (one block, 8 ms at
  32 kHz, ahead of the clock). The position inside the current tick is kept, so no tick repeats and none is
  skipped; only the ticks after it come faster or slower. Everything on the clock follows: items, note ends,
  arpeggio steps, echo repeats and slides are all in ticks.
- **A change of `ppqn` or `beats` is a restart**: the grid is published at once, the clock goes to 0, every
  timeline and staged edit is cleared, the song stops, and every sounding note is released. It returns 0 and
  ignores `quant`. Set the grid once at start-up, before queuing anything.
- **Freezing** (`run = false`) stops the clock, the timelines and the engine's own scheduled steps, and
  releases the notes the timelines started. Notes from `note_on` (auditions) keep playing and stay
  controllable. While frozen, edits and tempo changes apply at once, so a paused editor can keep editing.
  `run = true` resumes from the same tick; notes released by the freeze do not come back.
  `reset` works frozen or not.
- **`audio.transport_stop()`** is the playhead reset, `audio.transport{reset = true}`. It also releases every
  sounding note of every channel.
- The clock is the mixer's, not wall time: when nothing is sounding or scheduled for 10 seconds the mixer
  sleeps and the clock waits with it.

`quant` is also how every edit and every song command is aligned (next section). A number is a grid in
ticks counted from tick 0, so `quant = 240` lands on multiples of 240.

```c
// firmware C: 120 BPM, 960 ticks a beat, 4 beats; tempo to 150 on the next bar
audio_transport(120.0f, 960, 4, 0);                   // a ppqn change restarts the clock and returns 0
aud_grid_t g;
audio_grid(&g);                                       // g.ppqn, g.beat, g.bar, g.bpm_q16 (BPM * 65536)
int64_t at = audio_transport(150.0f, 0, 0, g.bar);    // 0 keeps ppqn and beats; the tick it applies at, or < 0
uint32_t t = audio_heard();
```

## 10. Timelines: items and edits

Each channel has a **timeline**: a list of items sorted by tick that the mixer plays on time. An item is
one scheduled thing: a note, a controller, a bend, a pressure, a program change or a parameter change. The
timelines of all channels share a pool of 1 024 items of 48 bytes (a build option; `stats().timeline_size`,
`stats().tl_free`). A note is one item with its length: the engine makes the note-off, and expands chords,
arpeggios, slides and echo repeats itself without using more items. Items with the same tick play in the
order they were put in.

### 10.1 The item format

An item is a Lua table `{tick, kind, ...}`. `tick` is an integer: in `audio.insert` the offset from the edit's
base tick, in `audio.update` the offset from its `from`.

| Kind | Item | Fields |
|---|---|---|
| note | `{tick, "note", note, velocity, length, mode =, step =, params =, id =}` | `note`: 0..127, or a list of 1..4 notes. `velocity`: 0..127 (0 plays as 1). `length`: ticks, 1 or more (0 is 1). `mode`: `"chord"` (default), `"arp"`, `"slide"`. `step`: ticks per arpeggio or slide step (1..65 535; default length / notes). `params`: up to 11 `name = value` pairs applied from the note's first sample. `id`: 1..255, names the note for later `ref` items |
| cc | `{tick, "cc", cc, value}` | controller 0..127, value 0..127 |
| bend | `{tick, "bend", amount}` | channel: -1..1 of the bend range; with `ref`: that note's bend in semitones (-24..24) |
| pressure | `{tick, "pressure", amount}` | 0..1; with `ref`: that note's pressure, else channel pressure |
| program | `{tick, "program", n}` | 0..127; an `audio.program` registration picks the instrument |
| param | `{tick, "param", name, value}` | a channel-layer parameter; with `ref = id`: that note's |

```lua
audio.insert(0, {                                   -- ticks count from the edit's base tick
  {0,   "note", 36, 110, 240},                      -- kick: tick, "note", note, velocity, length
  {480, "note", 38, 100, 120, id = 1},              -- a named note
  {480, "param", "cutoff", 0.8, ref = 1},           -- ref: that note only
  {960, "cc", 74, 90},
  {960, "bend", 0.5}, {1200, "pressure", 0.3}, {1440, "program", 2},
  {1920, "note", {60, 64, 67}, 100, 480, mode = "arp", step = 120, params = {cutoff = 0.4, pan = -0.3}},
}, {at = 3840})
```

**ids and refs.** An item with `id = n` registers its note (the first note of a chord, arpeggio or slide) under
`n` on that channel when the note starts. An item with `ref = n` that comes later acts on that note. The 16
most recent ids of each channel are remembered (a new id forgets the oldest); the same id names the newest
note. A `ref` whose note has ended, was never started or was forgotten does nothing and counts in
`stats().stale`. A `ref` item needs a tick at or after the note's, and after it in the item list when the
tick is the same.

**Parameter values** in `params` and `"param"` items are in the parameter's units
([6.1](#61-the-parameters)). In an item they are stored as 16 bits spread over the parameter's range: exact for
whole-number ranges (`bits`, `echo`, milliseconds), within a few millionths of the range for the rest.

The C struct is `aud_item_t` (48 bytes): `tick`, `kind` (`AUD_IT_NOTE`, `AUD_IT_CC`, `AUD_IT_BEND`,
`AUD_IT_PRESSURE`, `AUD_IT_PROGRAM`, `AUD_IT_PARAM`), `a`, `b` (note and velocity, controller and value,
parameter id), `v` (length, bend, parameter value), `id`, `ref`, `flags` (the mode in bits 2..3:
`AUD_NOTES_CHORD`, `AUD_NOTES_ARP`, `AUD_NOTES_SLIDE`), `notes[3]` and `nnotes` (further notes, count),
`step`, and `pmask`, `pv[11]` for the parameters, set with `aud_item_set_param(&item, AUD_P_CUTOFF, value)`
(value in the engine's units: `audio_param_value(param, float)` converts).

### 10.2 Edits

An *edit* changes a channel's timeline atomically, at a tick.

| Call | Does | Returns |
|---|---|---|
| `audio.insert(ch, items[, opts])` | adds the items; their ticks are offsets from the base tick | the base tick |
| `audio.update(ch, from, to, items[, opts])` | removes the items that start in `[from, to)` and adds the new ones; their ticks are offsets from `from` | the tick it applies at |
| `audio.delete(ch, from, to[, opts])` | removes the items that start in `[from, to)` | the tick it applies at |
| `audio.stop{channel = 0..15 or "all", ...}` | clears the timeline from now on, drops pending echo/arpeggio/slide steps and releases the channel's notes | the tick it applies at |

`opts` (and the fields of `audio.stop`):

| Field | Meaning |
|---|---|
| `quant` | align to this grid: ticks, `"now"` (the earliest tick), `"tick"`, `"beat"`, `"bar"`. Default: `"now"` |
| `at` | the earliest tick wanted (an absolute tick; 0 means no minimum) |
| `trim` | `update`, `delete`: also release a note that began before `from` and still sounds, if its item was in the range |
| `kill` | `stop`: a 2 ms fade instead of the release |
| `reset` | `stop`: also reset the channel's controllers (as CC 121) |

**When an edit applies.** The mixer renders in blocks of 256 frames, so an edit cannot apply before the *lock
point*: one block (8 ms at 32 kHz) past the tick being rendered. The apply tick is the later of the lock point
and `at`, rounded up to the next multiple of `quant`. `"now"` and `"tick"` edits are cheap and atomic: a
screen can edit a note a few ticks ahead of the playhead and have it land in step.

- An `insert` merges as soon as it can (at the lock point) and its items sit at base + offset, where the
  base is the apply tick. It returns the base; if you asked for `at = T` and got more, you were late and the
  whole edit moved. Items whose tick has already passed when the edit lands are skipped and counted in
  `stats().tl_late`.
- `update`, `delete` and `stop` run when the clock reaches their apply tick. The range `[from, to)` is not
  quantised: only the moment the edit happens is.
- Edits on one channel apply in the order they were made: an edit never runs before an earlier edit of the
  same channel, so an insert after a pending bar-quantised update waits for it.
- A note that began inside an updated or deleted range is released (through its release envelope) at the
  edit; one that began before the range plays on, unless `trim` is set.
- `audio.stop` at `"all"` also stops the song and drops every immediate event still waiting for its
  delay. Stopping a channel while a song plays also silences that channel's song until the song is played
  again.
- While the transport is frozen, edits apply at once.

**Room.** An edit with items is staged in one of 4 buffers (256 items each) until the mixer applies it, and an
edit that does not fit is refused whole, with no change: `nil, "full"` (and `tl_rejected` counts it). So:

- at most 4 edits that carry items (`insert`, `update`) can be waiting at once. An `insert` waits about one
  block; a `update` quantised to a bar waits until the bar. Queue a bar for each channel over several
  ticks, not in one burst, and retry on `"full"`;
- an edit has at most 256 items, and an insert needs that many free nodes (`tl_free`); an update also gets back
  the nodes of the range it replaces;
- at most 32 edits, tempo changes and song commands wait for their tick in all.

### 10.3 Streaming music

The pattern for a sequencer: keep the next bar or two queued, write each bar before it starts, and let the
mixer keep time while the app does other things.

```lua
audio.transport{bpm = 120, ppqn = 480, beats = 4}
local g = audio.grid()
local queued = audio.clock() // g.bar                 -- the last bar written (the one now playing needs nothing)

local function bar_items(bar)                           -- your pattern, as items from the start of the bar
  return {{0, "note", 36, 110, 120}, {g.beat, "note", 38, 100, 120}, {g.beat * 2, "note", 36, 110, 120},
          {g.beat * 3, "note", 38, 100, 120}}
end

function on_tick()
  local playing = audio.clock() // g.bar
  while queued < playing + 2 do                          -- two bars ahead
    local at = (queued + 1) * g.bar
    local t = audio.insert(9, bar_items(queued + 1), {at = at})
    if not t then break end                              -- "full": retry on the next tick
    if t ~= at then audio.delete(9, t, t + g.bar) end    -- we were late: skip that bar
    queued = queued + 1
  end
end
```

Replace a bar that is already queued with `audio.update(ch, from, from + g.bar, items, {quant = "bar"})`
or edit one step with `quant = "tick"`. Do not use `at = 0` for the first bar: 0 means "no minimum", so the
base would be the lock point, not tick 0.

```c
// firmware C: a note at the next beat on channel 9, then clear the channel at the next bar
aud_item_t it = { .tick = 0, .kind = AUD_IT_NOTE, .a = 36, .b = 110, .v = 240 };   // note 36, velocity 110, 240 ticks
aud_edit_opts_t o = { .quant = g.beat };
int64_t base = audio_insert(9, &it, 1, &o);           // g from audio_grid(); base < 0 on error
aud_edit_opts_t stop = { .quant = g.bar };
audio_stop(9, &stop);
```

## 11. Chords, arpeggios, slides and echo

The engine expands these from one item, in ticks, so they follow tempo changes, pause with the transport, and
use no more timeline items.

| `mode` (note list of 2 to 4 notes) | Plays |
|---|---|
| `"chord"` (default) | all the notes at the item's tick, each on its own voice, held for `length`. On a mono channel (`voices = 1`, CC 126 or CC 68) a chord is played as an arpeggio instead, since there is one voice |
| `"arp"` | one note at a time: the first at the tick, the next after `step` ticks, cycling through the list until the length is up. Each step is its own note, as long as the step |
| `"slide"` | one voice. The first note sounds for `step` ticks; then at the start of each following step the pitch glides to the next note in the list (cycling), arriving at the end of that step |

`step` defaults to `length / number of notes` (at least 1 tick). All the notes share the item's velocity and
`params`.

```lua
{480, "note", {60, 64, 67}, 100, 480}                                 -- a chord
{480, "note", {60, 64, 67}, 100, 480, mode = "arp", step = 120}       -- 4 steps of 120 ticks: C E G C
{480, "note", {60, 72}, 100, 480, mode = "slide", step = 240}         -- C, then up to the C above over the second step
```

Arpeggio and slide steps, and echo repeats, wait in a table of 32 entries. A full table drops the step or
repeat and counts it in `stats().echo_dropped`. An update or delete of the item's range ends its arpeggio,
slide and echo.

### Echo

`echo = N` (ticks, 0 is off, at most 3 840) makes the engine play exactly one repeat of a timeline note N ticks
after it, with the same notes, velocity and parameters and no decay. The repeat takes no timeline item and is not
echoed again. `echo` is a parameter like any other: set it in a note item's `params`, on a synth (`echo = 120`), or on
a channel (`audio.param(ch, "echo", 120)`, NRPN 16) to echo every timeline note it plays. Notes from `note_on`
do not echo (they have no known length). Repeats are the first voices given up when the voices run out
([section 15](#15-voices-allocation-stealing-and-reserves)); a repeat of a chord or arpeggio plays the whole
thing again.

```lua
audio.insert(0, {{0, "note", 60, 100, 240, params = {echo = 360, pan = -0.5}}})   -- the repeat comes 360 ticks later
```

## 12. Songs

A Standard MIDI File (format 0 or 1, metrical time, at most 256 KB) bundled with the app plays inside the
mixer on the engine's channels, with its tempo map. The channels need instruments first (`audio.assign`).

```lua
local song, why = audio.song("music/theme.mid")      -- a song object, or nil and why; at most 4 songs
song:play{loop = true, quant = "bar", follow_song_tempo = true, tempo = 1.0}   -- -> the start tick
song:pause{quant = "beat"}                           -- play resumes from where it paused
song:stop()                                          -- and back to the start
```

| `play` option | Default | Meaning |
|---|---|---|
| `loop` | false | play again from the start at the end |
| `quant` | `"now"` | the start boundary |
| `follow_song_tempo` | true | the file's tempo map drives the transport; false keeps the transport's tempo |
| `tempo` | 1 | scale on the file's tempo, 0.25..4 (with `follow_song_tempo`) |

`song:pause{quant =}` and `song:stop{quant =}` take the same `quant`. `play` on a paused song resumes it;
playing another song, or `play` on a playing one, restarts from the beginning. All three return the tick they
apply at. The file's own ticks are rescaled to the engine's `ppqn`.

The sequencer writes the song's events into the channel timelines one bar ahead of the clock as ordinary
items (about one bar's worth of the timeline pool, no more), so it keeps time while Lua is busy, and an app can
edit the same channels' timelines at the same time. Program changes in the file select instruments registered
with `audio.program`; others are ignored. `audio.stop{channel = n}` silences channel `n`'s song notes until
the song is played again; `audio.stop{channel = "all"}` stops the song and rewinds it.

Songs are loaded into the pool (a note-on and its note-off become one event) and live until `audio.reset()`.

```c
// firmware C
int song = audio_song_load_file("/sdcard/hh/apps/x/files/theme.mid");     // a song id 0..3, or < 0
aud_song_opts_t o = { .loop = true, .follow_tempo = true, .tempo_scale_q16 = 65536, .quant = 0 };
audio_song_play(song, &o);                                                // the start tick, or < 0
```

## 13. Switching patches atomically: `audio.configure`

```lua
audio.configure{channels = {
  {channel = 0, wave = "saw", filter = {cutoff = 0.4}, voices = 4},
  {channel = 1, wave = "square", voices = 1},
}}
```

Each entry is a channel number and any `audio.synth` fields. One call replaces the instrument of up to 16 channels
in a single step at the start of the next block:

- the channel's sounding notes fade out over 2 ms;
- its controllers are reset (as CC 121: channel-layer parameters, NRPN overrides, bend, pedals) and its pending
  echo, arpeggio and slide steps are dropped;
- the new patch takes over;
- the clock keeps running, the other channels and every timeline item already queued play on, now with the new
  instrument; mute and level, `map_cc` bindings and the pressure target stay.

It is all or nothing: a duplicate channel is `"bad argument"`, a shortage of patch slots or two configurations still waiting
for the mixer is `"full"`, and nothing has changed. It allocates no handle, so it can be called as often as patches
change (100 in a row is in the tests).

A configured channel's instrument is the configured patch until you `audio.assign` something on that channel
(which replaces it). `audio.synth_set` on a handle and program changes do not change a configured channel; assign
instead.

```c
// firmware C
uint8_t chans[2] = { 0, 1 };
audio_synth_t s[2];
audio_synth_default(&s[0]); s[0].wave = AUD_WAVE_SAW;
audio_synth_default(&s[1]); s[1].wave = AUD_WAVE_PULSE; s[1].voices = 1;
audio_configure(chans, s, 2);
```

## 14. Mute, level and the volume curve

A voice's gain is the product of

```
velocity^2 * volume * CC7^2 * CC11^2 * level^2 (or 0 when muted) * 0.35 * pan law
```

with velocity and the CCs scaled to 0..1, then the voices of all channels are summed and go through the master
gain and the limiter.

| Control | Scope | Behaviour |
|---|---|---|
| `audio.mute(ch, muted[, delay_ms])` | channel | a flag apart from the level and from CC 7. The channel's timeline keeps running and its notes keep sounding, silently; the gain ramps linearly over 5 ms each way so neither edge clicks |
| `audio.level(ch, level[, delay_ms])` | channel | 0..1 as a slider shows it; the gain is `level` squared (0.5 is -12 dB, 0.1 is -20 dB), ramped over 5 ms. Independent of CC 7, CC 11 and the patch volume. Starts at 1 |
| CC 7, CC 11 | channel | gain `(value / 127)^2`; defaults 100 and 127 (-4 dB for CC 7 at its default) |
| `volume` parameter | patch, channel or note | linear gain 0..2 |
| `audio.volume(v)` | the app | 0..1 *linear amplitude* (not squared), moves the master gain smoothly |
| Settings volume and mute | the badge | the Sound page's 0..10 (-6 dB at the default 8, 3 dB a step, 0 silent) multiplied with `audio.volume` |

Solo is mute of the others and belongs to the app.

```lua
local function solo(ch) for c = 0, 5 do audio.mute(c, c ~= ch) end end
audio.level(2, 0.8)                  -- 0.64 of the gain
audio.volume(master * master)        -- a slider for the master that feels like the level sliders
```

**The limiter.** After the master gain, a peak limiter takes the gain down instantly when a block would pass full
scale and brings it back over about 100 ms; a soft knee starts at 75% of full scale. One voice at full
velocity and volume 1 peaks at 0.35 of full scale (before pan), so about three loud voices fill the output. Keep
summed volumes in mind rather than letting the limiter work: `stats().clipped` counts samples it could not
hold. Dither is off.

```c
audio_mute(2, true, 0);
audio_level(2, 0.8f, 0);
audio_volume(0.8f);                  // linear
```

## 15. Voices: allocation, stealing and reserves

There are 24 voices for all channels together. A note start takes a voice like this:

1. The same note on the same channel that is still sounding is retriggered on its own voice (the attack starts from
   the current level).
2. A mono channel (`voices = 1`, CC 126, CC 68, or an MPE channel) re-uses its one sounding voice.
3. Otherwise a free voice.
4. If the patch has a cap (`voices` 2..24) and the channel already sounds that many notes, the channel's oldest
   note gives up its voice, even if other voices are free.
5. If no voice is free, the engine steals one, choosing the first of these (within a rank: the quietest releasing
   voice, else the oldest):

| Rank | Voice |
|---|---|
| 0 | one already fading out (a 2 ms kill fade) |
| 1, 2 | an echo repeat (a releasing one, then any) |
| 3, 4 | this channel's own: a releasing voice, then the oldest |
| 5, 6 | a voice of another channel that holds more voices than its `reserve`: a releasing one, then the oldest |
| 7 | anything: the oldest (the reserves do not add up) |

A stolen voice fades over 2 ms and the new note starts when the fade ends, so a steal delays that note by 2 ms.
`stats().voices_stolen` counts them.

`reserve = N` on a synth keeps N voices of that channel safe from *other channels*: another channel can only take a
voice from a channel that holds more than its reserve. Reserves protect a bass line from a drum burst; they do not cap
the channel (that is `voices`). Give the reserves a sum below 24, or rank 7 will pick among them. Stealing within
the channel first keeps one channel's burst from making a hole in another's held notes.

```lua
audio.synth{wave = "saw", voices = 6, reserve = 4}   -- up to 6 notes at once; 4 voices that other channels cannot take
audio.synth{wave = "noise", voices = 1, reserve = 1}
```

## 16. Timing and latency rules

The rules that decide when a sound starts and when an edit lands, in one place.

**Blocks.** The mixer renders 256 frames at a time (a block) and the I2S output is a ring of
`SOLANA_AUDIO_DMA_BLOCKS` blocks (6 by default). Everything that is "at the next block" below
is therefore a few milliseconds, and the output latency is the ring:

| Rate | One block | Latency with 6 blocks (`stats().latency` = 1 536 frames) |
|---|---|---|
| 22 050 Hz | 11.6 ms | 70 ms |
| 32 000 Hz (default) | 8 ms | 48 ms |
| 48 000 Hz | 5.3 ms | 32 ms |

`audio.heard()` is the tick at the jack: `audio.clock()` minus that latency in ticks. Use `heard`
for anything the user sees (lights, a playhead) and `clock` for scheduling.

**Immediate calls.** `note_on`, `note_off`, `cc`, `bend`, `param` and friends go through a
ring from your thread to the mixer and take effect at the start of the next block. A `delay`
(milliseconds, from the call) holds the event until then; the mixer keeps up to 256 events in
flight and 256 waiting for their time, and counts the rest in `dropped_events`. Immediate calls
do not touch the timeline and do not echo.

**Timeline edits.** An edit is applied at a tick the engine chooses:

1. the *lock point* is the clock plus one block, in ticks, plus one: an edit cannot reach into
   what has already been rendered;
2. the apply tick is the later of the lock point and the `at` option;
3. it is then rounded up to a multiple of `quant` (a tick count, or `"tick"` = 1, `"beat"`,
   `"bar"`; `"now"` and 0 mean no rounding).

`insert` returns the *base tick*: the tick the item offsets count from. `update`, `delete` and
`stop` return the apply tick. Edits on one channel are applied in the order you made them. While
the transport is frozen, edits apply at once. Items that arrive after their tick are counted in
`tl_late` (items are skipped, edits applied at once).

**Staging.** Edits that carry items (`insert`, `update`) wait in 4 staging blocks of 256 items
until the mixer takes them; a fifth in flight is refused with `"full"` and counted in
`tl_rejected`. A streaming loop should therefore make at most four edits per tick of its
timer and look at the clock again before making more.

**Tempo.** A change of `bpm` applies at its `quant` and keeps the clock continuous: ticks already
scheduled keep their positions in beats, so they follow the tempo. A change of `ppqn` or `beats`
changes what a tick *is*, so it restarts everything: the clock goes back to 0, every timeline is
cleared, and the call returns 0.

**Rules of thumb.**

- Write the next bar or two ahead of the clock, never the bar that is already playing.
- To react to a key press, use `note_on`, not an edit: it sounds at the next block.
- To change a pattern while it plays, use `update` with `quant = "beat"` or `"tick"`.
- Do not wait for an edit to apply by polling. If you need to know when it happened, it returned
  the tick: compare it with `audio.clock()` in a timer.

## 17. Performance and memory budgets

### CPU

The mixer is one task on the core that runs the OS (priority 6, 4 KB stack). `stats().cpu` is
render time over block time, smoothed over about 16 blocks; `peak_cpu` is the worst block. On a
badge it is the only real figure: the numbers below come from the host benchmark
(`make -C components/audio/host bench`), which counts the cost of 24 voices on a development
machine, and the badge figures in the right column are that cost scaled to the badge's clock
(an estimate, not a measurement).

| Load (24 voices, stereo) | Host core | Badge estimate |
|---|---|---|
| 32 kHz, low-pass and vibrato on every voice | 1.0 % | 11 to 14 % |
| 32 kHz, FM, tilt, 200 Hz vibrato, tremolo and bit crusher on every voice | 1.2 % | 13 to 18 % |
| 48 kHz, low-pass and vibrato | 1.4 % | about 1.4 x the 32 kHz figure |
| 48 kHz, everything on | 1.8 % | about 1.5 x the 32 kHz figure |
| 22.05 kHz | not measured | |

What costs: each sounding voice (a fading one too), the filter (cheaper off), per-sample
vibrato and tremolo, FM, and the sample rate. What does not: timeline items waiting to play,
idle channels, chords and arpeggios beyond the voices they use. Keep `peak_cpu` under about 60 %
and `underruns` at 0; if they are not, lower the rate, cap polyphony with `voices`, and turn off
filters and modulation where nobody hears them.

### Memory

| What | Where | Size |
|---|---|---|
| Engine block (voices, channels, queues, tables, timeline) | internal RAM | 80 720 bytes |
| of which timeline nodes | internal RAM | 1 024 x 48 = 49 152 bytes (set by `SOLANA_AUDIO_TIMELINE_NODES`) |
| Cold block (sample and song tables) | PSRAM | 86 024 bytes |
| One voice | | 448 bytes |
| DMA ring | internal RAM | 6 blocks of 256 frames: 6 KB in stereo, 3 KB in mono |
| Sample and song pool | PSRAM | 1 MB by default (64 to 4 096 KB) |

(The component README gives the internal total, about 90 KB with stack, block and DMA.) The pool
is allocated when the app first uses audio and never takes the last `SOLANA_AUDIO_RESERVE_KB` of
PSRAM. A decoded sample takes 2 bytes per frame whatever its file format: 1 s at 22 050 Hz is
43 KB. `stats().pool_used` and `pool_free` show the pool.

### Fixed limits

| Limit | Value |
|---|---|
| Channels | 16 (0..15) |
| Voices | 24 |
| Render block | 256 frames (chunks of 64 inside) |
| Immediate events in flight / waiting | 256 / 256 |
| Handles (synths and banks) | 63 usable of 64; patch slots 64 |
| Banks | 16, of 32 samples each |
| Programs | 32 |
| Songs | 4 |
| CC maps | 8 per channel, 64 per run |
| Note ids per edit and channel | 16 |
| Items per edit | 256; at most 4 item-carrying edits in flight |
| Timeline items in all | 1 024 (build option, 128 to 4 096) |
| Notes in a note item | 4; parameters on a note item 11 |
| Deferred steps (echo repeats, arpeggio and slide steps) | 32 pending |
| Echo delay | 0 to 3 840 ticks |
| Tempo | 20 to 300 BPM; ppqn 24 to 960; beats 1 to 16 |
| Sample files bundled with an app | 256 KB each at most |

## 18. Build options

All in `menuconfig` under *Audio engine*; `SOLANA_AUDIO=n` turns the whole module into no-ops
(`audio.available()` is false).

| Option | Default | Meaning |
|---|---|---|
| `SOLANA_AUDIO` | y | build the engine, the Lua module, the Settings sound page and the DAC driver |
| `SOLANA_AUDIO_I2S_BCK`, `_WS`, `_DOUT` | 5, 2, 26 | I2S bit clock, word select and data GPIOs |
| `SOLANA_AUDIO_DAC_ADDR` | 0x18 | I2C address of the TLV320DAC3100 |
| `SOLANA_AUDIO_POOL_KB` | 1024 | sample pool, 64 to 4 096 KB of PSRAM |
| `SOLANA_AUDIO_RESERVE_KB` | 512 | PSRAM the pool always leaves free |
| `SOLANA_AUDIO_TIMELINE_NODES` | 1024 | timeline items, 128 to 4 096, 48 bytes each in internal RAM; passed to the core as `AUD_TL_NODES` |
| `SOLANA_AUDIO_SILENCE_S` | 10 | seconds of silence before the DAC powers down (1 to 600) |
| `SOLANA_AUDIO_DMA_BLOCKS` | 6 | DMA blocks of 256 frames (3 to 16): the output latency |
| `SOLANA_AUDIO_TASK_PRIO` | 6 | mixer task priority |

**Host build.** The core has no operating-system dependency and no floating point, so it builds
and runs on a development machine:

```sh
make -C components/audio/host test       # unit and feature tests, plus the golden render
make -C components/audio/host bench      # the cost and memory figures in section 17
make -C components/audio/host render     # render a scenario to a WAV file
make -C components/audio/host fixtures   # regenerate the test samples and songs
components/audio/tools/audio_prep.sh in.wav out.wav   # convert any audio file for a bank
```

**Console.** `audio` prints the stats; `audio tone on|off` plays the Settings test tone;
`audio volume 0..10` and `audio mute on|off` set the Settings volume and mute.

## 19. Troubleshooting

| Symptom | Likely cause and what to do |
|---|---|
| Nothing plays | `audio.available()` is false (no DAC, or `SOLANA_AUDIO=n`); the app lacks the `audio` permission; the channel has no `audio.assign`; the channel is muted or its level is 0; the Settings volume is 0 or muted (try `audio tone on`); or a velocity of 0 (a note-off, so `note_on` returned `nil, "full"`) |
| `note_on` returns `nil, "full"` | velocity 0, a note outside 0..127, or no free slot in the event queue. Look at `dropped_events` |
| A note is cut short | the voices ran out (`voices_stolen` rises), the synth's `voices` cap took it, a mono channel replaced it, or `audio.configure` swapped the instrument. See section 15 |
| Notes stop sounding when a timeline edit is made | `update` or `delete` over the range released notes that began inside it; `trim = false` leaves earlier ones playing |
| Crackle, silence gaps | `underruns` > 0: the mixer was late. Lower the rate, cap `voices`, reduce modulation, check `peak_cpu` |
| Click at the start or end of a note | envelopes never ramp faster than 1 ms, so a click is a sample that starts or ends at a high level; give it a short attack and release |
| Aliasing on high saw or pulse notes | waveforms are not band-limited; lower the notes or close the filter |
| An edit is refused (`"full"`) | four item edits are already in flight, the edit has more than 256 items, or the timeline is out of nodes (`tl_free`, `tl_rejected`) |
| An edit lands later than expected | the lock point plus `quant`: the return value is the tick it applies at. `"bar"` can mean up to a whole bar |
| Items play at once or are skipped | `tl_late`: they arrived after their tick. Write further ahead |
| Everything vanished after a transport call | `ppqn` or `beats` changed, or `transport_stop`/`reset = true` was used; both clear the timelines |
| A handle does nothing | it ended (released and finished, or its voice was taken): `stale` counts it |
| `"out of audio memory"` | the pool is full; check `pool_free`, use shorter or lower-rate samples, or an ADPCM file |
| `"not a file the audio loader reads"` / `"stereo WAV: convert it to mono"` | the file is not a mono PCM 8/16 or IMA ADPCM WAV up to 48 kHz; `audio_prep.sh` converts |
| A controller seems ignored | `stats().ignored` counts those with no effect (CC 91, 93, 95, unmapped controllers, unregistered programs) |
| `audio.init` returns an error | the app already made something: call `audio.reset()` first |
| A short delay or pop when sound resumes after a pause | the DAC sleeps after 10 s of silence and wakes on the next call. Lengthen `SOLANA_AUDIO_SILENCE_S` if that is a problem on your hardware |
| `bits` 9 to 15 sounds like 12 | the crusher has three steps: 4 (and below), 5 to 8 give 8-bit, 9 to 15 give 12-bit; only 16 is exact |

## 20. Reference: Lua

Conventions for every table below. **ch** is a channel, 0 to 15. **handle** is a synth or bank
handle, 1 to 63, from `audio.synth` or `audio.bank`. **note handle** is the integer returned by
`note_on` and `chord`. **delay** and **ms** are milliseconds, 0 or more, from the call (optional,
default 0). A *result of `ok`* means `true`, or `nil` and a reason string; a *tick result* is an
integer tick, or `nil` and a reason. Arguments written in braces are fields of a table. A bad
argument (a channel out of range, an unknown parameter name) raises a Lua error instead.

### 20.1 Setup and lifetime

| Call | Arguments | Result | See |
|---|---|---|---|
| `audio.available()` | | boolean: a DAC answered at boot | [3](#3-quick-start) |
| `audio.init{...}` | `rate` 22050, 32000 (default) or 48000; `channels` 1 or 2 (default 2) | ok. Before anything is made; the first format wins | [4](#4-initialisation-reset-and-stats) |
| `audio.reset()` | | ok. Forgets everything the app made, stops the engine; `init` may then pick another format | [4](#4-initialisation-reset-and-stats) |
| `audio.volume(v)` | `v` 0..1 (linear) | ok. The app's volume under the Settings volume | [14](#14-mute-level-and-the-volume-curve) |
| `audio.stats()` | | table of the fields in section 4; `tostring(stats)` is a one-line summary | [4](#4-initialisation-reset-and-stats) |

### 20.2 Patches and banks

| Call | Arguments | Result | See |
|---|---|---|---|
| `audio.synth{...}` | synth fields: `wave`, `noise`, `pw`, `adsr`, `filter`, `lfo`, `fm`, `bits`, `echo`, `reserve`, `voices`, `legato`/`mono`, `volume` 0..2, `pan` -1..1, `detune` cents, `portamento` ms (section 5.1) | handle, or `nil, reason` | [5.1](#51-synths) |
| `audio.synth_set(handle, {...})` | the same fields; replaces the whole synth, does not merge. Notes started afterwards use it | ok | [5.1](#51-synths) |
| `audio.bank{entry, ...}` | entries: `file`, `root`, `keys`, `vel`, `loop`, `adsr`, `fine` cents, `volume`, `layer` (section 5.2) | handle, or `nil, reason` for the first entry that fails | [5.2](#52-banks-samples) |
| `audio.bank_add(bank, entry)` | one entry | ok | [5.2](#52-banks-samples) |
| `audio.assign(ch, handle)` | handle 0 clears the channel | ok. A channel plays one synth or one bank; unassigned is silent | [5](#5-patches-and-banks) |
| `audio.program(bank_msb, program, handle)` | `bank_msb` the bank select, `program` 0..127 (32 slots) | ok. What a song's program changes (and timeline `program` items) select | [5.3](#53-programs) |
| `audio.configure{channels = {{channel = ch, ...synth fields}, ...}}` | 1 to 16 entries | ok. One atomic step at the start of a block | [13](#13-switching-patches-atomically-audioconfigure) |

### 20.3 Notes and events

| Call | Arguments | Result | See |
|---|---|---|---|
| `audio.note_on(ch, note, vel, delay, bundle)` | `note` 0..127; `vel` 1..127 (default 100); `bundle` an optional table of up to 8 `parameter = value` pairs for this note | note handle, or `nil, "full"` | [7.1](#71-starting-and-stopping) |
| `audio.chord(ch, notes, vel, delay, strum)` | `notes` a list of 1 to 24; `strum` ms between notes | list of handles (`false` for a note that did not start), or `nil, "full"` | [7.1](#71-starting-and-stopping) |
| `audio.note_off(handle, delay)` | a note handle | ok | [7.1](#71-starting-and-stopping) |
| `audio.note_off(handles, delay)` | the list `chord` returned | ok | [7.1](#71-starting-and-stopping) |
| `audio.note_off(ch, note, delay)` | by channel and note | ok | [7.1](#71-starting-and-stopping) |
| `audio.all_off(kill)` | `kill` true: a 2 ms fade instead of the releases | ok | [7.1](#71-starting-and-stopping) |
| `audio.cc(ch, cc, value, delay)` | `cc` 0..127, `value` 0..127 | ok | [8](#8-controllers-rpn-and-nrpn) |
| `audio.bend(ch, amount, delay)` | `amount` -1..1 of the bend range (2 semitones by default) | ok | [7.4](#74-channel-pitch-pressure-and-raw-midi) |
| `audio.pressure(ch, amount, delay)` | 0..1, channel pressure | ok | [7.4](#74-channel-pitch-pressure-and-raw-midi) |
| `audio.midi(status, d1, d2, delay)` | one raw MIDI message: `status` 0x80..0xEF (the channel is the low nibble: note off, note on, polyphonic pressure, controller, program, channel pressure, bend); data bytes 0..127 | ok | [7.4](#74-channel-pitch-pressure-and-raw-midi) |

### 20.4 Parameters and per-note control

| Call | Arguments | Result | See |
|---|---|---|---|
| `audio.param(ch, name, value, delay)` | `name` one of the 22 parameters, value in the units of section 6.1 | ok. The channel layer | [6.1](#61-the-parameters) |
| `audio.note_param(note, name, value, delay)` | | ok. The note layer; a stale handle is ignored and counted | [7.3](#73-per-note-control) |
| `audio.note_ramp(note, name, value, ms)` | a sweep to `value` over `ms`, computed by the mixer. 4 per note and 32 in all | ok, or `nil, "full"` | [7.3](#73-per-note-control) |
| `audio.note_bend(note, semitones, delay)` | semitones, this note only | ok | [7.3](#73-per-note-control) |
| `audio.note_pressure(note, amount, delay)` | 0..1, polyphonic pressure | ok | [7.3](#73-per-note-control) |
| `audio.nrpn(ch, lsb, value)` | NRPN MSB 1; `lsb` 0..17 (section 8 table); `value` 0..16383 | ok | [8](#8-controllers-rpn-and-nrpn) |
| `audio.rpn(ch, lsb, value)` | RPN `lsb` 0 bend range (semitones), 1 fine tuning, 2 coarse tuning | ok | [8](#8-controllers-rpn-and-nrpn) |
| `audio.map_cc(ch, cc, name, min, max)` | make controller `cc` (0..127) drive `name`, from `min` at 0 to `max` at 127, in API units; 8 maps per channel, 64 per run | ok | [8](#8-controllers-rpn-and-nrpn) |
| `audio.pressure_target(ch, name, amount)` | what pressure moves and how far (default amount 1) | ok | [6.3](#63-the-three-layers) |
| `audio.mpe{first = 1, last = 15}` | channels that each carry one note. `audio.mpe(false)` ends it | ok | [7.4](#74-channel-pitch-pressure-and-raw-midi) |

### 20.5 Mixer

| Call | Arguments | Result | See |
|---|---|---|---|
| `audio.mute(ch, muted, delay)` | boolean; a flag apart from the volume, the timeline keeps running | ok | [14](#14-mute-level-and-the-volume-curve) |
| `audio.level(ch, level, delay)` | 0..1; the gain is its square, smoothed over 5 ms | ok | [14](#14-mute-level-and-the-volume-curve) |

### 20.6 Clock and timelines

| Call | Arguments | Result | See |
|---|---|---|---|
| `audio.transport{...}` | `bpm` 20..300; `ppqn` 24..960; `beats` 1..16; `quant`; `run` boolean; `reset` boolean. Order: reset, then tempo, then run | the tick the tempo applies at (0 if `ppqn` or `beats` changed), or `true` when no tempo field is given | [9](#9-the-clock-the-grid-and-the-transport) |
| `audio.transport_stop()` | the playhead to 0 and every timeline cleared | ok | [9](#9-the-clock-the-grid-and-the-transport) |
| `audio.grid()` | | `{ppqn, beat, bar, bpm}`; `beat` = ppqn, `bar` = ppqn x beats | [9](#9-the-clock-the-grid-and-the-transport) |
| `audio.clock()` | | tick being rendered now | [9](#9-the-clock-the-grid-and-the-transport) |
| `audio.heard()` | | tick at the jack now | [9](#9-the-clock-the-grid-and-the-transport) |
| `audio.insert(ch, items, {at, quant})` | `items` a list, 256 at most (section 10.1) | base tick | [10.2](#102-edits) |
| `audio.update(ch, from, to, items, {at, quant, trim})` | replaces what starts in `[from, to)`; the new items' ticks are offsets from `from` | apply tick | [10.2](#102-edits) |
| `audio.delete(ch, from, to, {at, quant, trim})` | removes what starts in `[from, to)` | apply tick | [10.2](#102-edits) |
| `audio.stop{channel, quant, kill, reset}` | `channel` 0..15 or `"all"` (default) | apply tick | [10.2](#102-edits) |

`quant` is a tick count, or one of `"now"`, `"tick"`, `"beat"`, `"bar"`; anything else raises an
error. `at` is a tick (earlier is the same as none); `trim` releases notes that began before
the range; `kill` fades with 2 ms instead of the releases; on `stop`, `reset` also resets the channel's controllers (as CC 121).

### 20.7 Songs

| Call | Arguments | Result | See |
|---|---|---|---|
| `audio.song(path)` | a `.mid` file bundled with the app, format 0 or 1; 4 songs at most | song object, or `nil, reason` | [12](#12-songs) |
| `song:play{loop, quant, follow_song_tempo, tempo}` | `loop` false; `follow_song_tempo` true; `tempo` 0.25..4 (1 is the file's own); `quant` as above | start tick | [12](#12-songs) |
| `song:pause{quant}` | play again resumes there | apply tick | [12](#12-songs) |
| `song:stop{quant}` | and back to the start | apply tick | [12](#12-songs) |

## 21. Reference: C

### 21.1 Firmware: `audio.h`

Code inside the OS (and the host tests) call `components/audio/include/audio.h`. Every function
returns 0 or a positive value on success and a negative `AUD_ERR_*` on failure
(`AUD_ERR_ARG` -1, `FULL` -2, `NOMEM` -3, `FORMAT` -4, `STEREO` -5, `STATE` -6, `NODEV` -7);
`audio_note_on` returns the note's serial or 0, and the edit functions return a tick or a
negative error. The Lua module is a thin layer over this header, so the argument meanings and
ranges are those of section 20, except where a pointer is shown.

| Function | Purpose |
|---|---|
| `audio_boot()`, `audio_available()`, `audio_release()`, `audio_running()` | lifecycle: probe the DAC at boot, is there one, the app exited (silence, free, stop the task), is the mixer task up |
| `audio_setting_volume()` / `audio_setting_set_volume(v)`, `audio_setting_muted()` / `audio_setting_set_muted(m)`, `audio_test_tone(on)` | the Settings volume (0..10), mute and test tone |
| `audio_init(rate, channels)`, `audio_reset()` | format and reset, as `audio.init` and `audio.reset` |
| `audio_synth_default(&s)`, `audio_synth_new(&s)`, `audio_synth_set(handle, &s)` | synths, from an `audio_synth_t` (fields below) |
| `audio_sample_default(&o)`, `audio_bank_new()`, `audio_bank_add(bank, read, ud, &o)`, `audio_bank_add_file(bank, path, &o)` | banks; `read` is an `aud_read_fn` for the WAV bytes |
| `audio_program(bank_msb, program, handle)`, `audio_assign(ch, handle)` | programs and channel assignment |
| `audio_note_on(ch, note, vel, delay_ms, bundle, n)`, `audio_chord(ch, notes, count, vel, delay_ms, strum_ms, out)`, `audio_note_off(ch, note, delay_ms)`, `audio_note_off_h(handle, delay_ms)`, `audio_all_off(kill)` | notes. `bundle` is `n` `aud_pv_t` (parameter, engine-unit value) pairs, or `NULL, 0` |
| `audio_cc`, `audio_bend`, `audio_pressure`, `audio_midi` | channel events |
| `audio_param(ch, param, value, delay_ms)`, `audio_note_param`, `audio_note_ramp`, `audio_note_bend`, `audio_note_pressure` | parameters; `param` is an `AUD_P_*` id, found with `aud_param_find("cutoff")` (negative if unknown) |
| `audio_param_value(param, value)` | API units to engine units, for `aud_pv_t` and timeline `AUD_IT_PARAM` items |
| `audio_nrpn(ch, lsb, value)`, `audio_rpn(ch, lsb, value)`, `audio_map_cc(ch, cc, param, min, max)`, `audio_pressure_target(ch, param, amount)`, `audio_mpe(first, last)` | controllers (`first > last` turns MPE off) |
| `audio_mute(ch, muted, delay_ms)`, `audio_level(ch, level, delay_ms)`, `audio_volume(v)`, `audio_configure(chans, synths, n)` | mixer and atomic reconfiguration |
| `audio_song_load(data, len)`, `audio_song_load_file(path)`, `audio_song_play(song, &opts)`, `audio_song_pause(quant)`, `audio_song_stop(quant)` | songs. `aud_song_opts_t` is `loop`, `follow_tempo`, `tempo_scale_q16` (65536 = 1.0), `quant`; the play/pause/stop calls return the apply tick |
| `audio_transport(bpm, ppqn, beats, quant)`, `audio_transport_stop()`, `audio_transport_run(run)`, `audio_transport_running()`, `audio_grid(&g)`, `audio_clock()`, `audio_heard()` | the clock |
| `audio_insert(ch, items, n, &o)`, `audio_update(ch, from, to, items, n, &o)`, `audio_delete(ch, from, to, &o)`, `audio_stop(ch, &o)` | timelines. `ch` may be `AUD_ALL` for `audio_stop`; `aud_edit_opts_t` is `quant`, `at`, `trim`, `kill`, `reset`; `aud_item_t` is described in `aud.h` |
| `audio_stats(&out)` | an `audio_stats_t` with the fields of section 4 (`latency_frames` for `latency`) |

`audio_synth_t` has the fields `wave`, `pw`, `attack`, `decay`, `sustain`, `release`, `filter`,
`filter_mode`, `cutoff`, `res`, `fenv`, `key_track`, `tilt`, `fm_ratio`, `fm_depth`, `lfo_phase`,
`bits`, `echo`, `reserve`, `lfo_rate`, `vibrato`, `tremolo`, `lfo_cutoff`, `lfo_delay`,
`lfo_targets`, `volume`, `pan`, `detune`, `portamento`, `noise`, `voices` and `legato`, in the
units of the Lua fields; start from `audio_synth_default()` and change what you need.

### 21.2 The C SDK, `badge.h`, and the raw ABI

Apps built with the C SDK (`sdk/c/include/badge.h`) get inline wrappers around the Lua module.
Errors are `BADGE_ERR` (negative); `badge_error()` gives the reason. The wrappers cover the basic
calls only:

| Wrapper | Lua |
|---|---|
| `audio_available()`, `audio_init(rate, channels)`, `audio_reset()` | `available`, `init`, `reset` |
| `audio_synth_new(&opts)`, `audio_bank_new(samples, n)`, `audio_bank_add(bank, &sample)`, `audio_assign(ch, handle)` | `synth`, `bank`, `bank_add`, `assign`. `audio_synth_opts` has `wave`, `noise`, `pw`, `voices`, `legato`, `adsr`, `filter`, `lfo`, `volume`, `pan`, `detune`, `portamento`; a zero field or `NULL` leaves the default. `audio_sample` has `file`, `root`, `key_lo`, `key_hi`, `adsr`, `loop_start`, `loop_end` |
| `audio_note_on(ch, note, vel, delay_ms)` | `note_on`: a handle, or `BADGE_ERR` |
| `audio_note_off(handle, delay_ms)`, `audio_note_off_ch(ch, note, delay_ms)` | `note_off` |
| `audio_cc(ch, cc, value, delay_ms)`, `audio_bend(ch, amount)`, `audio_all_off(kill)`, `audio_volume(v)` | `cc`, `bend`, `all_off`, `volume` |
| `audio_param(ch, name, value, delay_ms)`, `audio_note_param(handle, name, value, delay_ms)`, `audio_note_ramp(handle, name, value, ms)`, `audio_note_bend(handle, semitones)` | `param`, `note_param`, `note_ramp`, `note_bend` |
| `audio_song_load(path)`, `audio_song_play(song, loop, tempo)`, `audio_song_pause(song)`, `audio_song_stop(song)` | `song`, `:play` (with `quant = "now"`), `:pause`, `:stop` |
| `audio_stop(ch)` (negative: all), `audio_transport(bpm, ppqn, beats)`, `audio_grid(&g)`, `audio_clock()`, `audio_heard()`, `audio_stats(&s)` | `stop`, `transport`, `grid`, `clock`, `heard`, `stats` |

Not wrapped: `chord`, `pressure`, `midi`, `nrpn`, `rpn`, `map_cc`, `pressure_target`, `mpe`,
`synth_set`, `program`, `mute`, `level`, `configure`, and the timeline edits `insert`, `update`
and `delete`. Reach them through the raw ABI of `badge_abi.h`, which is the same Lua API seen
from C: push the function with `sos_global("audio.insert", 12)`, push its arguments,
`sos_call(nargs, nresults)`. `sos_call` returns 0 with the results pushed, or non-zero with
**one** value left, the error's text. Results that can fail are `nil` plus a reason, so ask for
two results and check the type of the first.

```c
#include "badge.h"

// A one-bar pattern on channel 0 at the grid: ticks, note, velocity, length.
typedef struct { int32_t tick, note, vel, len; } step_t;

// Returns the base tick, or -1 (the reason is in `why`).
int32_t insert_steps(const step_t *s, int n, int32_t at, char *why, uint32_t cap)
{
    sos_global("audio.insert", 12);
    sos_push_int(0);                                 // channel
    sos_new_table();                                 // the items
    for (int i = 0; i < n; i++) {
        sos_new_table();                             // one item: {tick, "note", note, vel, len}
        sos_push_int(s[i].tick);  sos_seti(-2, 1);
        sos_push_str("note", 4);  sos_seti(-2, 2);
        sos_push_int(s[i].note);  sos_seti(-2, 3);
        sos_push_int(s[i].vel);   sos_seti(-2, 4);
        sos_push_int(s[i].len);   sos_seti(-2, 5);
        sos_seti(-2, i + 1);                         // items[i + 1] = the item (popped)
    }
    sos_new_table();                                 // the options {at = at, quant = "beat"}
    sos_push_int(at);          sos_set(-2, "at", 2);
    sos_push_str("beat", 4);   sos_set(-2, "quant", 5);

    if (sos_call(3, 2) != 0) {                       // raised an error: one value, its text
        sos_to_str(-1, why, cap);
        sos_pop(1);
        return -1;
    }
    int32_t t = -1;
    if (sos_type(-2) == SOS_INT || sos_type(-2) == SOS_NUM) {
        t = sos_to_int(-2);                          // the base tick
    } else {
        sos_to_str(-1, why, cap);                    // nil, "full": the reason
    }
    sos_pop(2);
    return t;
}
```

### 21.3 The portable core, `aud.h`

`components/audio/core/aud.h` is the engine itself: no FreeRTOS, no floating point, one producer
thread (the service layer) and one consumer (the mixer, which calls `aud_render`). Its header
comments document the item type `aud_item_t` and the edit options, and `components/audio/host`
runs the same code on a development machine for the tests, the benchmark and the golden renders.
Firmware code should go through `audio.h`; use `aud.h` directly only in tests or tools.
