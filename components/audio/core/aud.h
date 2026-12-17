#pragma once

// Portable audio engine core: MIDI-driven synth and sampler voices, the tick
// clock with per-channel timelines, and a Standard MIDI File sequencer, mixed
// to 16-bit PCM. No ESP-IDF, FreeRTOS or floating point in here: the badge
// (components/audio/audio.c), the browser emulator and the host tests
// (components/audio/host/) all compile these files unchanged.
//
// Threads. Exactly two sides touch an engine:
//   producer  the app's thread (the Lua task on the badge): aud_note_on and
//             every other call below marked [P]. Calls never block and never
//             wait for the mixer; they write into single-producer rings.
//   consumer  the mixer (aud_render, aud_reset), marked [C]. It owns voices,
//             channels, timelines and the sequencer, so it needs no locks.
// A producer call made while aud_render runs on another core is safe; two
// producers at once are not (audio.c serialises its callers).
//
// Time. Immediate events carry a delay in samples from the last rendered
// sample (aud_now); the mixer applies them sample-accurately by splitting
// its block at the event. Musical events use the tick clock: a 32-bit count
// of ticks derived from the sample count with a fractional carry, so it never
// drifts (task spec FR-38 to FR-54).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUD_CHANNELS        16
#define AUD_VOICES          24          // notes sounding at once, all channels (build option)
#define AUD_CHUNK           64          // frames between parameter updates
#define AUD_BLOCK_MAX       256         // most frames aud_render renders per call
#define AUD_QUEUE           256         // immediate events in flight (FR-8)
#define AUD_PENDING         256         // events the mixer holds sorted by time
#define AUD_HANDLES         64          // patch and bank handles, 1..AUD_HANDLES-1
#define AUD_PATCH_SLOTS     64          // patch storage (aud_patch_set uses a fresh slot)
#define AUD_BANKS           16
#define AUD_BANK_SAMPLES    32
#define AUD_PROGRAMS        32          // program-change map entries
#define AUD_MAPS            8           // audio.map_cc bindings per channel
#define AUD_MAP_DEFS        64          // map_cc definitions per run
// Timeline items the build asks for, all channels (48 bytes each, internal RAM).
// The badge build overrides this with CONFIG_SOLANA_AUDIO_TIMELINE_NODES
// (components/audio/CMakeLists.txt); this default is what the emulator and the
// host tests get, and it matches that option's Kconfig default (384).
#ifndef AUD_TL_NODES
#define AUD_TL_NODES        384         // timeline items the build asks for, all channels (48 bytes each, internal RAM)
#endif
#ifndef AUD_TL_NODES_MIN
#define AUD_TL_NODES_MIN    128           // the fewest the badge runs with: one full edit (AUD_STAGE_ITEMS) fits
#endif
#define AUD_TL_NODES_MAX    4096         // items link by 16-bit index
#define AUD_DEFERS          32          // notes the engine has scheduled itself: echo repeats, arpeggio and slide steps
#define AUD_ITEM_PARAMS     11          // note parameters one timeline item carries
#define AUD_NOTES_PER_ITEM  4           // notes in one item (chord, arpeggio, slide)
#define AUD_ECHO_MAX        7680        // longest echo delay, ticks
#define AUD_GAIN_RAMP_MS    5           // channel mute and level changes move over this long
#define AUD_STAGE_BLOCKS    4
#define AUD_STAGE_ITEMS     256         // items per edit
#define AUD_CMDS            32          // edits and transport commands in flight
#define AUD_RAMPS_VOICE     4
#define AUD_RAMPS_TOTAL     32
#define AUD_SONGS           4
#define AUD_IDS             16          // local note ids remembered per channel
#define AUD_TEMPOS          8           // tempo changes waiting for their tick

// Errors (negative returns).
enum {
    AUD_OK = 0,
    AUD_ERR_ARG = -1,       // a bad argument
    AUD_ERR_FULL = -2,      // a queue, table or pool is full
    AUD_ERR_NOMEM = -3,     // the sample pool is full
    AUD_ERR_FORMAT = -4,    // a file the loader can't read
    AUD_ERR_STEREO = -5,    // a stereo WAV
    AUD_ERR_STATE = -6,     // not now (e.g. no song loaded)
    AUD_ERR_NODEV = -7,     // no DAC (audio.c)
    AUD_ERR_IO = -8,        // the file or the card (recording)
    AUD_ERR_CARDFULL = -9,  // the card is already as full as the recording limit
};

// Parameters, shared by the patch, channel and note layers (FR-24). Units:
//   Q16 fixed point unless noted; "ms" ones are whole milliseconds.
typedef enum {
    AUD_P_VOLUME,           // gain 0..2 (patch default 1)
    AUD_P_PAN,              // -1 left .. 1 right
    AUD_P_CUTOFF,           // 0..1, exponential from ~8 Hz to the limit (fs/6)
    AUD_P_RES,              // 0..1
    AUD_P_ATTACK,           // ms
    AUD_P_DECAY,            // ms
    AUD_P_SUSTAIN,          // 0..1
    AUD_P_RELEASE,          // ms
    AUD_P_VIB_RATE,         // LFO rate, Hz 0.1..500 (Q16), per sample
    AUD_P_VIB_DEPTH,        // semitones 0..12
    AUD_P_VIB_DELAY,        // ms before vibrato and tremolo reach full depth
    AUD_P_TREM,             // 0..1
    AUD_P_PW,               // pulse width 0.05..0.95
    AUD_P_DETUNE,           // cents -100..100 (Q16)
    AUD_P_FENV,             // filter envelope amount -1..1
    AUD_P_PORTA,            // portamento time, ms
    AUD_P_FM_RATIO,         // FM modulator frequency over the note's: 1.05..10 (Q16)
    AUD_P_FM_DEPTH,         // FM depth 0..1 (Q16); 0 skips the modulator
    AUD_P_TILT,             // tilt filter -1 (low-pass) .. 0 (bypass) .. 1 (high-pass), Q16
    AUD_P_LFO_PHASE,        // LFO phase at note start, degrees 0..360 (Q16)
    AUD_P_BITS,             // bit crusher: 4, 8, 12 or 16 (16 = off); other values round up
    AUD_P_ECHO,             // echo delay in ticks, 0 = no echo (timeline notes)
    AUD_P_BALANCE,          // attack/decay balance -8..8 (whole steps, 0 = as set): moves the attack-decay
                            // midpoint, attack + decay stays the same. Negative: sharper attack, longer
                            // decay (-8: the attack is as short as it gets). Positive: the other way.
    AUD_P_DAMPING,          // damping 0..1 (Q16, 0 = off, the default): a one-pole low-pass on the voice that
                            // softens the edges of square and saw waves, see aud_damping_coef
    AUD_P_COUNT
} aud_param_t;

const char *aud_param_name(int p);              // "volume", ... (task spec FR-30)
int aud_param_find(const char *name);           // -1 if unknown
// Clamp a value in a parameter's units to its range.
int32_t aud_param_clamp(int p, int32_t v);
// The unit conversion every front end needs: API value (a float scaled by
// 65536, e.g. 0.5 -> 32768; times as ms * 65536) to the parameter's units.
int32_t aud_param_from_q16(int p, int32_t q16);

enum { AUD_WAVE_SINE, AUD_WAVE_PULSE, AUD_WAVE_SAW, AUD_WAVE_TRI, AUD_WAVE_NOISE, AUD_WAVE_COUNT };
// What AUD_WAVE_NOISE plays (aud_patch_t.noise, NRPN 10):
//   white     a 16-bit LFSR clocked at 16x the note frequency: higher notes, brighter hiss
//   pink      white noise through a -3 dB/octave filter (Paul Kellet's economy filter)
//   brown     integrated white noise, -6 dB/octave: rumble, surf
//   metallic  six square waves at the TR-808 cymbal ratios from the note: hats, cymbals, bells
//   digital   a 93-step LFSR (the NES's short mode) at the note: pitched, buzzy
// pink and brown don't follow the note; the others do.
enum { AUD_NOISE_WHITE, AUD_NOISE_PINK, AUD_NOISE_BROWN, AUD_NOISE_METALLIC, AUD_NOISE_DIGITAL, AUD_NOISE_COUNT };
// aud_patch_t.filter: 0 off, 1 resonant low-pass, 2 tilt (LP to bypass to HP by the tilt parameter).
enum { AUD_FILTER_OFF, AUD_FILTER_LP, AUD_FILTER_TILT };
// aud_patch_t.fm_mode. FREE: fm_ratio is any ratio 1.05..10. HARMONY: fm_ratio is snapped to the nearest
// entry of the harmonic table (aud_harmony_ratio), so the modulator always sits on a musical interval.
enum { AUD_FM_FREE, AUD_FM_HARMONY, AUD_FM_MODE_COUNT };
#define AUD_HARMONY_STEPS 16
// The harmonic ratio of step 0..15 (Q16, clamped): 16/15 9/8 6/5 5/4 4/3 3/2 8/5 5/3 16/9 15/8 2 5/2 3 4 5 6.
// Step 0 is the closest harmonic.
int32_t aud_harmony_ratio(int step);
int32_t aud_fm_snap(int mode, int32_t ratio);   // mode FREE: unchanged; HARMONY: the nearest table entry
// The free-mode FM frequency steps: 16 values from the lowest ratio (1.05) up to 2 (the old default).
#define AUD_FM_FREE_STEPS 16
int32_t aud_fm_free_ratio(int step);
enum { AUD_LFO_PITCH = 1, AUD_LFO_AMP = 2, AUD_LFO_CUTOFF = 4 };

// A synth patch: plain data (FR-14). Notes copy it when they start.
typedef struct {
    uint8_t wave;           // AUD_WAVE_*
    uint8_t filter;         // AUD_FILTER_*
    uint8_t lfo_targets;    // AUD_LFO_* bits
    uint8_t noise;          // AUD_NOISE_*, for AUD_WAVE_NOISE
    uint8_t voices;         // notes a channel sounds at once with this patch: 0 = no limit,
                            // 1 = mono (a new note takes over the voice), 2..16 = a cap
                            // (the channel's oldest note makes room)
    uint8_t legato;         // with voices = 1: a new note while one is held keeps its
                            // envelope and only changes pitch (glides with portamento)
    uint8_t reserve;        // voices other channels may not steal from this channel (0: none)
    uint8_t fm_mode;        // AUD_FM_*: how fm_ratio is read
    int32_t p[AUD_P_COUNT]; // base values
    int32_t key_track;      // filter key tracking 0..1 (Q16)
    int32_t lfo_cutoff;     // LFO to cutoff depth, 0..1 of the cutoff range (Q16)
} aud_patch_t;

void aud_patch_default(aud_patch_t *p);         // sine, no filter, 5/80/0.8/150 ms

// One sample of a bank (FR-16). data points into the engine's pool.
typedef struct {
    const int16_t *data;
    uint32_t len;           // frames
    uint32_t loop_start, loop_end;  // loop_end > loop_start: sustain loop
    uint32_t rate;          // the recording's sample rate
    uint8_t root, key_lo, key_hi, vel_lo, vel_hi;
    uint8_t layer;          // CC 70 picks the layer (0 by default)
    int16_t fine;           // cents
    int32_t volume;         // Q16
    int32_t adsr[4];        // attack ms, decay ms, sustain Q16, release ms
} aud_sample_t;

void aud_sample_default(aud_sample_t *s);       // root 60, all keys, 2/0/1/50 ms

// Timeline items (FR-44): one scheduled thing on a channel. A note is one
// item with its length; the engine makes the note-off.
enum {
    AUD_IT_NOTE,            // a = note, b = velocity, v = length in ticks
    AUD_IT_CC,              // a = controller, b = value
    AUD_IT_BEND,            // v = -8192..8191; with ref: the note's bend, 1/256 semitone
    AUD_IT_PRESSURE,        // b = value; with ref (or a != 0xFF): that note's pressure
    AUD_IT_PROGRAM,         // a = program
    AUD_IT_PARAM,           // a = aud_param_t, v = value; with ref: that note only
    AUD_IT_COUNT
};
#define AUD_ITEM_SONG       0x01        // flags: written by the sequencer

// flags: AUD_ITEM_SONG, AUD_ITEM_ECHO (engine use) and the note list mode in
// bits 2..3 (AUD_NOTES_*).
//
// A note item carries everything about the note, so a step is one node:
//   a, notes[]  the notes: a first, then nnotes - 1 more (nnotes 0 or 1: one note)
//   b, v        velocity and length in ticks
//   pmask, pv   up to AUD_ITEM_PARAMS note-layer parameters (aud_item_set_param)
//   step        ticks per step of an arpeggio or slide (0: the length / notes)
// What the notes do depends on the mode: CHORD starts them together (on a mono
// channel they arpeggiate instead), ARP plays them one after the other cycling
// until the length is up, SLIDE holds one voice and glides it through them.
// The engine expands chords, steps and the echo repeat itself: none of that
// uses more timeline nodes.
#define AUD_ITEM_ECHO       0x02
#define AUD_ITEM_MODE_SHIFT 2
enum { AUD_NOTES_CHORD, AUD_NOTES_ARP, AUD_NOTES_SLIDE };
// flags bits 4..7: split. 2..15 cuts the item's length into that many equal
// notes (the last takes the rounding), cycling through the item's notes: a
// retrigger of one note, or an arpeggio of exactly N steps. 0 and 1: off. It
// takes the place of `step`, and on one voice it is what the arpeggiator glyph does.
#define AUD_ITEM_SPLIT_SHIFT 4
#define AUD_ITEM_SPLIT_MAX   15

typedef struct {
    uint32_t tick;          // in an edit: offset from the edit's start
    uint16_t next;          // engine use
    uint8_t kind;           // AUD_IT_*
    uint8_t a, b;
    uint8_t id;             // a note's local id (0: none)
    uint8_t ref;            // the note id a change addresses (0: the channel)
    uint8_t flags;
    int32_t v;
    uint32_t pmask;         // note items: which parameters pv holds (bit = aud_param_t)
    uint16_t step;
    uint8_t notes[AUD_NOTES_PER_ITEM - 1];
    uint8_t nnotes;
    uint16_t pv[AUD_ITEM_PARAMS];   // each scaled over the parameter's range to 16 bits, in bit order
} aud_item_t;               // 48 bytes

_Static_assert(sizeof(aud_item_t) == 48, "a timeline item is 48 bytes");

// Add or change a parameter on a note item; false if it holds AUD_ITEM_PARAMS
// already. Values in the parameter's units (the unit of aud_param_clamp).
bool aud_item_set_param(aud_item_t *it, int param, int32_t value);
bool aud_item_get_param(const aud_item_t *it, int param, int32_t *value);

// Edits on a channel's timeline (FR-46 to FR-52).
enum { AUD_ED_INSERT, AUD_ED_UPDATE, AUD_ED_DELETE, AUD_ED_STOP };
#define AUD_ALL             0xFF        // channel: every channel (stop)
#define AUD_QUANT_NOW       0           // quant: the earliest allowed tick

typedef struct {
    uint32_t quant;         // grid in ticks, or AUD_QUANT_NOW
    uint32_t at;            // earliest tick wanted (0: none)
    bool trim, kill, reset;
} aud_edit_opts_t;

typedef struct {
    uint32_t ppqn, beat, bar;   // ticks
    uint32_t bpm_q16;
} aud_grid_t;

typedef struct {
    uint32_t dropped_events;    // immediate events lost to a full queue
    uint32_t stale;             // calls on a note handle that has ended
    uint32_t ignored;           // CC 91/93/95 and other accepted-but-unused input
    uint32_t ramps_dropped;
    uint32_t tl_rejected;       // edits refused (timeline or staging full)
    uint32_t tl_late;           // items or edits that arrived after their tick
    uint32_t tl_free;           // timeline items free
    uint32_t voices_active;
    uint32_t pool_used, pool_free;
    uint32_t rate, channels;
    uint32_t clipped;           // samples the limiter could not hold under full scale
    uint32_t voices_stolen;     // notes that took a sounding voice because all were busy
    uint32_t echo_dropped;      // echo repeats and arpeggio steps with no room to schedule
    uint32_t timeline_size;     // timeline items in all
    uint32_t running;           // the transport runs (0: frozen by aud_transport_run)
} aud_stats_t;

typedef struct aud_engine aud_engine_t;

// Memory: the engine is four blocks the caller allocates.
//   aud_engine_size()    hot state (voices, channels, rings): internal RAM
//   aud_nodes_size(n)    the timeline's n items: internal RAM, but its own block, so
//                        the caller can take as many as the heap has room for
//                        (AUD_TL_NODES_MIN..AUD_TL_NODES at most; stats report timeline_size)
//   aud_cold_size()      staging, banks, patches, songs: PSRAM is fine
//   pool                 sample and song data: PSRAM
size_t aud_engine_size(void);
size_t aud_nodes_size(uint32_t n);
size_t aud_cold_size(void);
// rate: 8000..48000; channels: 1 or 2. Clears everything.
void aud_init(aud_engine_t *e, void *cold, void *nodes, uint32_t nnodes, void *pool, size_t pool_size, uint32_t rate,
              int channels);
// [C] Silence and forget everything the app made (patches, banks, songs,
// timelines, the pool); keeps the rate and memory.
void aud_reset(aud_engine_t *e);
// [C] Render frames (<= AUD_BLOCK_MAX) of interleaved PCM16 (channels per
// frame as set at init).
void aud_render(aud_engine_t *e, int16_t *out, int frames);
// [C] Note trace for tests and the debug console: called by the mixer when
// a note starts sounding, starts its release (or 2 ms kill fade), and ends.
enum { AUD_TRACE_START, AUD_TRACE_RELEASE, AUD_TRACE_END };
typedef void (*aud_trace_fn)(void *ud, int what, int ch, int note, uint32_t serial, uint32_t sample, uint32_t tick);
void aud_set_trace(aud_engine_t *e, aud_trace_fn fn, void *ud);
// [C] Master gain (Q16, smoothed), and whether TPDF dither is on.
void aud_set_master(aud_engine_t *e, uint32_t gain_q16);
void aud_set_dither(aud_engine_t *e, bool on);
// [C] Damping (AUD_P_DAMPING, a patch, channel or note parameter): the one-pole
// low-pass coefficient (Q16, 1..65535; 0 = bypass) for a level (Q16, 0 = off,
// 65536 = darkest), exponential from 16 kHz (just above 0) down to 500 Hz.
int32_t aud_damping_coef(uint32_t level_q16, uint32_t rate);
// [C] Pitch loudness compensation of synthesized voices (default on; samples are never touched).
void aud_set_pitch_comp(aud_engine_t *e, bool on);
// [C] Frames since the last sounding voice or pending event (0 while busy).
uint32_t aud_idle_frames(const aud_engine_t *e);

uint32_t aud_rate(const aud_engine_t *e);
int aud_channels(const aud_engine_t *e);
void aud_stats(const aud_engine_t *e, aud_stats_t *out);    // [P] or [C]

// ---------------------------------------------------------------------------
// Producer side [P]

// Samples rendered so far (wraps after ~24 h at 48 kHz).
uint32_t aud_now(const aud_engine_t *e);
uint32_t aud_ms_to_samples(const aud_engine_t *e, uint32_t ms);

// Instruments. Handles are 1..AUD_HANDLES-1; <0 is an error.
int aud_patch_new(aud_engine_t *e, const aud_patch_t *p);
int aud_patch_set(aud_engine_t *e, int handle, const aud_patch_t *p);  // later notes only
int aud_bank_new(aud_engine_t *e);
int aud_bank_add(aud_engine_t *e, int handle, const aud_sample_t *s);
int aud_program_set(aud_engine_t *e, int bank, int program, int handle);  // a .mid's program changes
bool aud_handle_is_bank(const aud_engine_t *e, int handle);

// Pool: sample and song memory, freed only by aud_reset.
void *aud_pool_alloc(aud_engine_t *e, size_t n);
void aud_pool_used(const aud_engine_t *e, size_t *used, size_t *free_);

// Immediate events. delay: samples from aud_now(). Returns false when the
// queue was full (the event is dropped and counted).
bool aud_assign(aud_engine_t *e, int ch, int handle);
// Note on: returns the note's handle (a serial, never 0), or 0 when dropped.
// bundle: up to 8 parameter values applied from the first sample (FR-29).
typedef struct { uint8_t param; int32_t value; } aud_pv_t;
uint32_t aud_note_on(aud_engine_t *e, int ch, int note, int vel, uint32_t delay, const aud_pv_t *bundle, int n);
bool aud_note_off(aud_engine_t *e, int ch, int note, uint32_t delay);
bool aud_note_off_h(aud_engine_t *e, uint32_t handle, uint32_t delay);
bool aud_cc(aud_engine_t *e, int ch, int cc, int value, uint32_t delay);
bool aud_bend(aud_engine_t *e, int ch, int value14, uint32_t delay);         // -8192..8191
bool aud_pressure(aud_engine_t *e, int ch, int value, uint32_t delay);      // channel pressure 0..127
bool aud_poly_pressure(aud_engine_t *e, int ch, int note, int value, uint32_t delay);
bool aud_program(aud_engine_t *e, int ch, int program, uint32_t delay);
bool aud_param(aud_engine_t *e, int ch, int param, int32_t value, uint32_t delay);
bool aud_note_param(aud_engine_t *e, uint32_t handle, int param, int32_t value, uint32_t delay);
bool aud_note_ramp(aud_engine_t *e, uint32_t handle, int param, int32_t value, uint32_t ms, uint32_t delay);
bool aud_note_bend(aud_engine_t *e, uint32_t handle, int32_t semis_256, uint32_t delay);   // 1/256 semitone
bool aud_note_pressure(aud_engine_t *e, uint32_t handle, int32_t q16, uint32_t delay);
bool aud_pressure_target(aud_engine_t *e, int ch, int param, int32_t amount_q16);
bool aud_map_cc(aud_engine_t *e, int ch, int cc, int param, int32_t min, int32_t max);
bool aud_mpe(aud_engine_t *e, int first, int last);         // first > last: off
bool aud_midi(aud_engine_t *e, uint8_t status, uint8_t d1, uint8_t d2, uint32_t delay);
// Channel mute: a flag apart from the volume. A muted channel's timeline keeps
// running and its notes keep sounding silently; the gain moves over
// AUD_GAIN_RAMP_MS so neither edge clicks.
bool aud_mute(aud_engine_t *e, int ch, bool muted, uint32_t delay);
// Channel level 0..1 (Q16) as a slider shows it: the gain is level squared,
// smoothed over AUD_GAIN_RAMP_MS. Independent of CC 7, CC 11 and the patch volume.
bool aud_level(aud_engine_t *e, int ch, int32_t level_q16, uint32_t delay);
// Replace the instrument of several channels at once. For each entry i,
// channel chans[i] gets patches[i] (as a fresh patch, later aud_assign calls
// win); its sounding notes fade out over 2 ms, its controllers are reset and
// its pending echo and arpeggio steps are dropped, all in one step at the
// start of the next block, with the clock running on. All or nothing:
// AUD_ERR_FULL when patch slots or the command queue are short.
int aud_configure(aud_engine_t *e, const uint8_t *chans, const aud_patch_t *patches, int n);
// All voices: release (kill = 2 ms fade), sustain and sostenuto cleared.
bool aud_all_off(aud_engine_t *e, bool kill);

// Clock and grid.
uint32_t aud_clock(const aud_engine_t *e);                  // tick being rendered
uint32_t aud_heard(const aud_engine_t *e, uint32_t latency_frames);
void aud_grid(const aud_engine_t *e, aud_grid_t *g);
// The engine starts at 960 ppqn, 4 beats (a bar is 3840 ticks), 120 BPM.
// Tempo (bpm 20..300) applies at the next quant boundary; a ppqn (24..960) or
// beats (1..16) change restarts the transport (as aud_transport_stop first).
// Returns the tick the tempo applies at, or <0.
int64_t aud_transport(aud_engine_t *e, uint32_t bpm_q16, uint32_t ppqn, uint32_t beats, uint32_t quant);
// Clears every timeline, staged edit and song position and restarts the
// clock at 0 (applied at the start of the next block).
bool aud_transport_stop(aud_engine_t *e);
// Freeze (run = false) or resume the transport. Frozen: the clock, the
// timelines and the echo, arpeggio and slide steps stand still, every sounding
// note is released, and edits made meanwhile apply at once. Resuming carries
// on from the same tick; notes released by the freeze do not come back.
// aud_transport_stop is the playhead reset and works in either state.
bool aud_transport_run(aud_engine_t *e, bool run);
bool aud_transport_running(const aud_engine_t *e);
// The tick an edit with these options applies at (FR-49).
uint32_t aud_apply_tick(const aud_engine_t *e, const aud_edit_opts_t *o);
// Edits. ch 0..15 (AUD_ALL for stop). Returns the apply tick, or <0.
// insert: items[i].tick is an offset from the apply tick.
// update: replaces items starting in [from, to); offsets are from `from`.
int64_t aud_edit(aud_engine_t *e, int op, int ch, uint32_t from, uint32_t to,
                 const aud_item_t *items, int n, const aud_edit_opts_t *o);

// Songs: parse a Standard MIDI File (format 0 or 1) into the pool.
int aud_song_load(aud_engine_t *e, const uint8_t *data, size_t len);   // song id 0..AUD_SONGS-1
typedef struct {
    bool loop;
    bool follow_tempo;      // the file's tempo map drives the transport
    uint32_t tempo_scale_q16;   // with follow_tempo; 65536 = as written
    uint32_t quant;         // start boundary (ticks; 0 now)
} aud_song_opts_t;
int64_t aud_song_play(aud_engine_t *e, int song, const aud_song_opts_t *o);   // resumes after pause
int64_t aud_song_pause(aud_engine_t *e, uint32_t quant);
int64_t aud_song_stop(aud_engine_t *e, uint32_t quant);    // and back to the start
uint32_t aud_song_ticks(const aud_engine_t *e, int song);   // length in file ticks

// WAV loading (FR-15, FR-18): PCM 8/16-bit or IMA ADPCM, mono, decoded into
// the pool as PCM16. read() returns bytes read (0 at the end). The sample's
// data, len, rate and, if the file has a "smpl" chunk, loop are filled; the
// rest is left as the caller set it.
typedef size_t (*aud_read_fn)(void *ud, void *buf, size_t n);
int aud_wav_load(aud_engine_t *e, aud_read_fn read, void *ud, aud_sample_t *s);
// Decode from memory into a caller's buffer (host tests): frames written or <0.
int aud_wav_decode(const uint8_t *data, size_t len, int16_t *out, size_t max_frames, uint32_t *rate);
