# Audio test apps

Two installable Solana OS apps that exercise the badge's audio module (`audio`
permission, TLV320DAC3100 DAC on the 3.5 mm jack): the same app written twice.

| Folder | Language | Files |
|---|---|---|
| [`audio-test-lua/`](audio-test-lua) | Lua | `main.lua`, `app.json`, `music/demo.mid` |
| [`audio-test-c/`](audio-test-c) | C (WebAssembly) | `main.c`, `app.json`, `music/demo.mid` |

Both have `"permissions": ["audio"]` in `app.json`, the same screen and the same
tests, and print the same console lines (starting `t-audio`).

## What it does

- **UP / DOWN, SELECT**: pick a test and run it.
- **LEFT / RIGHT**: app volume (`audio.volume`), under the volume in Settings > Sound.
- **CANCEL**: exit; the OS then silences the engine and frees its pool.

| Test | Shows |
|---|---|
| Sine 440 Hz | a held note on/off (`note_on` returns a handle, `note_off(handle)`) |
| Synth scale | short pulse-lead notes scheduled with delays |
| Waveforms | sine, pulse, saw, triangle, noise, one channel each |
| Chord | five notes, strummed |
| Filter sweep | one note with a `note_ramp` on the cutoff, computed in the mixer |
| Noise drums | a fill on a noise synth |
| Demo song | `music/demo.mid` (8 bars: lead, bass, drums), looped, with the bar and beat you hear |
| Volume / All off | app volume steps; silence everything |

The top three lines are `audio.stats()`: mixer CPU and peak, underruns, dropped
events, voices, pool use and the DAC state. Every 5 s the same figures go to the
serial console (`t-audio cpu 3.2% (peak 5.1%), underruns 0, ...`).

**Sound needs a badge with the audio DAC wired and firmware that has the audio
module** (`components/audio/README.md`). On any other badge, in the emulator
without audio, or on older firmware, the apps start, show "No audio DAC on this
badge" and every call does nothing. In the emulator the sound plays through the
browser after the first click or key.

`music/demo.mid` is the demo song of `docs/examples/audio-song`, made by
`components/audio/tools/make_demo_assets.py`.

## Install

Three ways. The apps need Solana OS 2.2.0 or later (2.3.0 for the C one); sound
needs the audio firmware and DAC (see above).

**1. USB, with the script in this folder** (needs `pip install pyserial`; close any
running app first with `open home` on the console):

```sh
python3 apps/install.py apps/audio-test-lua --port <port> --run
python3 apps/install.py apps/audio-test-c   --port <port> --run
```

It copies `app.json`, the bundled `music/demo.mid` and the code with the console's
`lua recv` (docs/LUA_API.md "Console"), then `lua run <id>`. For the C app it first
builds `app.wasm` with `tools/cc/badge-cc`. The first time, the script runs
`sh tools/cc/fetch.sh` itself (wasi-sdk and wamrc, about 220 MB, checked against pinned
SHA-256s, into `tools/cc/.toolchain/`; needs `curl` and network access to github.com;
`--no-fetch` makes it stop with a message instead). Running `badge-cc` directly
without the toolchain says "no toolchain ... run fetch.sh first". `<port>` is the badge's serial port
(`/dev/cu.usbserial-*` on macOS, `/dev/ttyUSB0` on Linux). A C build you copy
yourself runs interpreted; the signed native code comes only from the store.

If it can't reach the badge it says what it heard (or that the badge sent nothing).
The console takes a command on Enter (carriage return), so the script ends its lines
with `\r\n`; if you see "no `sol>` prompt", check that the port is the badge's USB
serial port at 115200 baud, that nothing else has it open, and that you wait for the
badge to finish booting (opening the port can reset it). "has no `recv`" means the
firmware is older than 2.2.0.

**2. The App Store.** Drop the folder on the site's `/apps/submit` page (language
Lua, or C for `audio-test-c`), try it with *Run on badge*, or publish it unlisted
and install it from the Store app on the badge. The store compiles the Lua and, for
C, builds and signs the native code too.

**3. By hand** over the console: `lua recv <id> <file> <bytes> <sha256>` for each
file (`app.wasm` for the C app instead of `main.lua`), then `lua run <id>`.

Without a badge, the C app can be checked against the repo's fake badge:

```sh
tools/cc/badge-cc apps/audio-test-c -o audio-test-c.wasm
bun sdk/c/tests/mock-host.ts audio-test-c.wasm
```

## Differences from the task spec's sketch

The apps follow the firmware as implemented in this repo (`docs/LUA_API.md`
"audio"), not the spec sketch. Differences that matter here:

- Synths and banks are handles; note handles from `note_on` are integers
  (>= 0x40000000); `audio.chord` and `song:play{quant=...}` exist.
- The spec's C names are in `sdk/c/include/badge.h` now (`audio_synth_new`,
  `audio_note_on`, ..., `audio_stats`), as wrappers over the Lua module. A
  song is a `badge_obj`, not a small integer, and `audio_stats` fills a struct.
