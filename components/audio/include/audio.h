#pragma once

// Solana OS audio: the engine as the OS and apps see it (task spec "App
// API"). An optional module: everything here is safe to call on a badge
// without the DAC (audio_available() is false and the rest does nothing),
// and with CONFIG_SOLANA_AUDIO off it all compiles to the same no-ops.
//
// These are the C names the spec lists for badge.h. Lua apps get them as the
// `audio` module (main/lua/lua_audio.c). Handles are small integers; errors
// are negative AUD_ERR_* codes. Times: delays in ms from the call; musical
// times in ticks of the transport clock.
//
// Threads: app calls come from one task at a time (the Lua task, or the OS
// task for Settings); they never block on the mixer. audio_release() may
// come from the OS task while the app's task is still winding down.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "aud.h"
#include "aud_rec.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// OS side

void audio_boot(void);                      // once at boot, after the I2C bus is up: probe the DAC
bool audio_available(void);                 // a DAC answered at boot
void audio_release(void);                   // the app exited: silence, free the pool, stop the task
bool audio_running(void);                   // the mixer task exists

// Settings (persisted; FR-4): volume 0..AUDIO_VOLUME_MAX, mute. They apply
// on top of the app's volume, at once.
#define AUDIO_VOLUME_MAX    10
int audio_setting_volume(void);
void audio_setting_set_volume(int v);
bool audio_setting_muted(void);
void audio_setting_set_muted(bool m);
// The Settings test tone: 440 Hz at a low level; false stops it and the engine.
int audio_test_tone(bool on);

// ---------------------------------------------------------------------------
// App side

// Optional (default 32000 Hz stereo). Call it before making anything: once
// the app has a synth, bank or song, another format returns AUD_ERR_STATE.
// rate 22050, 32000 or 48000; channels 1 or 2.
int audio_init(int rate, int channels);
// Silence and forget everything the app made (synths, banks, songs,
// timelines, the pool) and stop the engine, as when the app exits; the next
// call starts afresh, so audio_init can then pick another format.
int audio_reset(void);

typedef struct {
    int wave;                   // AUD_WAVE_*
    float pw;                   // pulse width 0.05..0.95
    float attack, decay, sustain, release;   // ms, ms, 0..1, ms
    bool filter;
    int filter_mode;            // with filter: AUD_FILTER_LP (the default, 0 also) or AUD_FILTER_TILT
    float cutoff, res, fenv, key_track;      // 0..1 (fenv -1..1)
    float tilt;                 // tilt filter -1 low-pass .. 0 bypass .. 1 high-pass
    float fm_ratio, fm_depth;   // FM modulator: 1.05..10 times the note (default 1.05), 0..1 (0: off)
    int fm_mode;                // AUD_FM_FREE (0) or AUD_FM_HARMONY: fm_ratio snaps to a harmonic interval
    float lfo_phase;            // degrees at note start
    int bits;                   // bit crusher 4, 8, 12 or 16 (0 and 16: off)
    int echo;                   // echo delay in ticks (timeline notes), 0 off
    int balance;                // attack/decay balance -8..8 (0: as set); attack + decay keeps its total
    float damping;              // one-pole low-pass on each note 0..1 (0: off, the default): softens square and saw edges
    int reserve;                // voices other channels may not steal from this channel
    float lfo_rate;             // Hz 0.1..500
    float vibrato;              // semitones
    float tremolo;              // 0..1
    float lfo_cutoff;           // 0..1
    float lfo_delay;            // ms
    int lfo_targets;            // AUD_LFO_* (0: all three)
    float volume, pan, detune, portamento;  // 0..2, -1..1, cents, ms
    int noise;                  // AUD_NOISE_* (what wave = AUD_WAVE_NOISE plays)
    int voices;                 // 0 no limit, 1 mono, 2..AUD_VOICES at most that many notes at once
    bool legato;                // with voices = 1: a new note keeps the envelope
} audio_synth_t;

void audio_synth_default(audio_synth_t *s);
int audio_synth_new(const audio_synth_t *s);
int audio_synth_set(int handle, const audio_synth_t *s);    // notes started afterwards

typedef struct {
    int root, key_lo, key_hi, vel_lo, vel_hi, layer;
    float fine;                 // cents
    float volume;
    float attack, decay, sustain, release;
    int loop_start, loop_end;   // frames; end <= start: the file's loop, or none
} audio_sample_opts_t;

void audio_sample_default(audio_sample_opts_t *o);
int audio_bank_new(void);
// Load a WAV (PCM8/16 or IMA ADPCM, mono) into the pool and add it to the
// bank. read() is the file; the loader reads it itself (FR-18).
int audio_bank_add(int bank, aud_read_fn read, void *ud, const audio_sample_opts_t *o);
int audio_bank_add_file(int bank, const char *path, const audio_sample_opts_t *o);
int audio_program(int bank_msb, int program, int handle);   // what a .mid's program change selects

int audio_assign(int ch, int handle);
uint32_t audio_note_on(int ch, int note, int vel, uint32_t delay_ms, const aud_pv_t *bundle, int n);
// Several notes at once (a chord), each strum_ms after the one before; the
// handles go to out (0 for a note that did not start). Returns how many started.
int audio_chord(int ch, const int *notes, int count, int vel, uint32_t delay_ms, uint32_t strum_ms, uint32_t *out);
int audio_note_off(int ch, int note, uint32_t delay_ms);
int audio_note_off_h(uint32_t handle, uint32_t delay_ms);
int audio_cc(int ch, int cc, int value, uint32_t delay_ms);
int audio_bend(int ch, float amount, uint32_t delay_ms);    // -1..1 of the bend range
int audio_pressure(int ch, float amount, uint32_t delay_ms);
int audio_midi(uint8_t status, uint8_t d1, uint8_t d2, uint32_t delay_ms);
int audio_all_off(bool kill);
// Channel mute (a flag: the timeline keeps running) and level 0..1 (the gain is
// its square); both ramp over a few ms.
int audio_mute(int ch, bool muted, uint32_t delay_ms);
int audio_level(int ch, float level, uint32_t delay_ms);
// Replace the instruments of several channels in one step (aud_configure).
int audio_configure(const uint8_t *chans, const audio_synth_t *synths, int n);

// Parameters by AUD_P_* id (aud_param_find("cutoff")); values in API units:
// 0..1 levels, ms for times, Hz for vibrato_rate, cents for detune.
int audio_param(int ch, int param, float value, uint32_t delay_ms);
int audio_note_param(uint32_t handle, int param, float value, uint32_t delay_ms);
int audio_note_ramp(uint32_t handle, int param, float value, uint32_t ms);
int audio_note_bend(uint32_t handle, float semitones, uint32_t delay_ms);
int audio_note_pressure(uint32_t handle, float amount, uint32_t delay_ms);
int audio_nrpn(int ch, int lsb, int value);                 // NRPN MSB 1 (task spec table)
int audio_rpn(int ch, int lsb, int value);
int audio_map_cc(int ch, int cc, int param, float min, float max);
int audio_pressure_target(int ch, int param, float amount);
int audio_mpe(int first, int last);                         // first > last: off
int32_t audio_param_value(int param, float value);          // API units -> engine units

int audio_volume(float v);                                  // the app's volume 0..1

// Songs
int audio_song_load(const uint8_t *data, size_t len);
int audio_song_load_file(const char *path);
int64_t audio_song_play(int song, const aud_song_opts_t *o);
int64_t audio_song_pause(uint32_t quant);
int64_t audio_song_stop(uint32_t quant);

// Clock, grid and quantised editing. Items as aud_item_t, values in engine
// units (audio_param_value for AUD_IT_PARAM).
int64_t audio_transport(float bpm, int ppqn, int beats, uint32_t quant);
int audio_transport_stop(void);             // the playhead reset: clock to 0, timelines cleared
int audio_transport_run(bool run);          // false freezes clock and timelines and releases their notes
bool audio_transport_running(void);
void audio_grid(aud_grid_t *g);
uint32_t audio_clock(void);
uint32_t audio_heard(void);
int64_t audio_insert(int ch, const aud_item_t *items, int n, const aud_edit_opts_t *o);
int64_t audio_update(int ch, uint32_t from, uint32_t to, const aud_item_t *items, int n, const aud_edit_opts_t *o);
int64_t audio_delete(int ch, uint32_t from, uint32_t to, const aud_edit_opts_t *o);
int64_t audio_stop(int ch, const aud_edit_opts_t *o);      // ch AUD_ALL: everything

// ---------------------------------------------------------------------------
// Recording: what the mixer renders, to a WAV file on the card.
//
// The mixer task copies each rendered block (after the master volume and
// mute, so the file is what the headphones get) into a ring in PSRAM; a lower
// priority writer task drains it to the file in chunks. The file is a 16 bit
// PCM WAV at the engine's rate; its header is written first with a size of 0
// and patched every few seconds and at the end, so a recording that a crash or
// a pulled card cut short still plays up to the last patch. One recording at a
// time. The DAC stays awake while it runs (silence is recorded too).
//
// When the writer cannot keep up (a slow card block) the ring fills, and
// `priority` says what gives:
//   AUDIO_REC_PRIO_RECORDING (the default): the file stays complete. The mixer
//     waits for room, so playback stutters for as long as the card stalls;
//     past AUDIO_REC_STALL_MS it gives up and the recording ends (STALLED).
//   AUDIO_REC_PRIO_PLAYBACK: playback stays smooth. A block that finds no room
//     is left out of the file, which gets silence for its time (the length and
//     the sync with the music stay right); `dropped_blocks` counts them.
// The recording stops by itself when the card is `limit_pct` full (90 by
// default), when a write fails, or at the WAV's size limit; the status says
// why.

#define AUDIO_REC_PRIO_RECORDING    AUD_REC_PRIO_RECORDING
#define AUDIO_REC_PRIO_PLAYBACK     AUD_REC_PRIO_PLAYBACK
#define AUDIO_REC_STALL_MS          1000

typedef struct {
    int channels;               // in the file: 1 mono (the two channels averaged), 2 stereo; 0: as the engine renders
    int priority;               // AUDIO_REC_PRIO_RECORDING (0, default) or AUDIO_REC_PRIO_PLAYBACK
    int limit_pct;              // stop when the card is this full, 1..100; 0: 90
    int ring_kb;                // 0: the configured size (256 KB); else 16..2048
} audio_record_opts_t;

typedef struct {
    bool active;                // recording now
    int reason;                 // why the last recording ended, AUD_REC_STOP_* (0 while active, or before the first)
    int channels;               // of the file
    uint32_t rate;
    uint32_t bytes;             // sample bytes written to the card so far
    uint32_t ms;                // that, as time
    uint32_t dropped_blocks;    // blocks (256 frames) left out of the file: silence in their place (PLAYBACK priority)
    uint32_t stalls;            // blocks the mixer had to wait for room (RECORDING priority)
    uint32_t stall_ms;          // the time it waited, in all
    uint32_t ring_used_pct;
    uint32_t card_used_pct;     // at the last check (every second)
    uint32_t ring_bytes;
} audio_record_status_t;

// Starts recording to path (a file path on the card; an existing file there is
// replaced). Starts the engine if it is not running. AUD_ERR_STATE: already
// recording; AUD_ERR_CARDFULL: the card is at the limit already; AUD_ERR_IO:
// no card or the file can't be made; AUD_ERR_NOMEM: no room for the ring.
int audio_record_start(const char *path, const audio_record_opts_t *o);
// Ends the recording and returns at once; the writer finishes the file
// (header sizes, closed) in the background, so bytes in out may be a little
// short and a start right after can answer AUD_ERR_STATE. Also after a
// recording ended by itself: it frees what that one still holds.
// out may be NULL. AUD_ERR_STATE: there is nothing to stop.
int audio_record_stop(audio_record_status_t *out);
// Never starts the engine. After a recording ended by itself it frees what
// that one held (the file is already closed).
void audio_record_status(audio_record_status_t *out);

typedef struct {
    float cpu, peak_cpu;        // % of the core spent rendering
    uint32_t underruns, dropped_events, voices_active, pool_used, pool_free, rate, channels;
    uint32_t stale, ignored, ramps_dropped, tl_rejected, tl_late, tl_free, clipped;
    uint32_t voices_stolen, echo_dropped, timeline_size;
    bool transport_running;
    uint32_t latency_frames;
    bool running, dac_awake;
} audio_stats_t;
void audio_stats(audio_stats_t *out);

#ifdef __cplusplus
}
#endif
