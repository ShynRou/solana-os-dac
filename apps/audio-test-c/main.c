// Audio test (C): a button-driven check of the audio module.
//
//   UP / DOWN     pick a test          SELECT   run it
//   LEFT / RIGHT  app volume           CANCEL   exit
//
// Tests: a held 440 Hz sine, a synth scale, the five waveforms, a chord, a
// filter sweep on one note, a noise drum fill and the bundled demo song
// (music/demo.mid). The top lines show audio_stats(): mixer CPU, underruns,
// dropped events and the sample pool. Every 5 s the same line goes to the
// serial console, starting "t-audio".
//
// Needs permission "audio" and a badge with the TLV320DAC3100 DAC fitted and
// firmware that has the audio module. Without them the app says so and every
// audio call is a harmless no-op.
// The same app in Lua: apps/audio-test-lua.
#include <stdio.h>

#include "badge.h"

#define TAG "t-audio"

// Channels: 0 lead (pulse), 1 bass (saw), 2 sine, 3..7 one waveform each,
// 8 pad (saw, filter sweep), 9 noise drums. The demo song plays on 0, 1 and 9.
enum { CH_LEAD = 0, CH_BASS = 1, CH_SINE = 2, CH_WAVES = 3, CH_PAD = 8, CH_DRUMS = 9 };

enum { T_TONE, T_SCALE, T_WAVES, T_CHORD, T_SWEEP, T_DRUMS, T_SONG, T_VOLUME, T_OFF, T_COUNT };

static ui_obj line1, line2, msg, list;
static audio_song song;
static int32_t tone;      // handle of the held sine, 0 when off
static int song_on;
static int volume_pct = 80;
static int32_t since_stats = 500, since_print;

static void say(const char *text)
{
    ui_label_text(msg, text);
    printf(TAG " %s\n", text);
}

static void set_volume(int pct)
{
    volume_pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    audio_volume((float)volume_pct / 100.0f);
}

static void setup(void)
{
    audio_init(32000, 2);
    set_volume(volume_pct);

    audio_adsr lead_env = {5, 100, 0.6f, 180};
    audio_lfo lead_lfo = {5, 0.1f, 0, 0, 250};
    audio_synth_opts lead = {.wave = "pulse", .pw = 0.25f, .adsr = &lead_env, .lfo = &lead_lfo, .volume = 0.5f};
    audio_assign(CH_LEAD, audio_synth_new(&lead));

    audio_adsr bass_env = {2, 150, 0.6f, 60};
    audio_filter bass_flt = {0.4f, 0.5f, 0.3f};
    audio_synth_opts bass = {.wave = "saw", .adsr = &bass_env, .filter = &bass_flt, .volume = 0.6f};
    audio_assign(CH_BASS, audio_synth_new(&bass));

    audio_adsr sine_env = {5, 0, 1, 60};
    audio_synth_opts sine = {.wave = "sine", .adsr = &sine_env, .volume = 0.4f};
    audio_assign(CH_SINE, audio_synth_new(&sine));

    static const char *const waves[5] = {"sine", "pulse", "saw", "triangle", "noise"};
    audio_adsr wave_env = {5, 0, 1, 80};
    for (int i = 0; i < 5; i++) {
        audio_synth_opts w = {.wave = waves[i], .adsr = &wave_env, .volume = 0.4f};
        audio_assign(CH_WAVES + i, audio_synth_new(&w));
    }

    audio_adsr pad_env = {10, 100, 0.8f, 300};
    audio_filter pad_flt = {0.9f, 0.6f, 0};
    audio_synth_opts pad = {.wave = "saw", .adsr = &pad_env, .filter = &pad_flt, .volume = 0.5f};
    audio_assign(CH_PAD, audio_synth_new(&pad));

    audio_adsr drum_env = {1, 60, 0, 40};
    audio_filter drum_flt = {0.7f, 0, 0};
    audio_synth_opts drums = {.wave = "noise", .adsr = &drum_env, .filter = &drum_flt, .volume = 0.5f};
    audio_assign(CH_DRUMS, audio_synth_new(&drums));

    song = audio_song_load("music/demo.mid");
    if (!song.ref) {
        char text[96];
        snprintf(text, sizeof text, "song: %s", badge_error());
        say(text);
    }
}

static void stats_text(void)
{
    audio_stats_t s;
    char text[96];
    if (audio_stats(&s)) {
        return;
    }
    snprintf(text, sizeof text, "cpu %.1f%% peak %.1f%%  underruns %ld  dropped %ld", (double)s.cpu,
             (double)s.peak_cpu, (long)s.underruns, (long)s.dropped_events);
    ui_label_text(line1, text);
    snprintf(text, sizeof text, "%ld Hz x%ld  voices %2ld  pool %ld/%ld KB  vol %d%%%s", (long)s.rate,
             (long)s.channels, (long)s.voices_active, (long)(s.pool_used / 1024),
             (long)((s.pool_used + s.pool_free) / 1024), volume_pct, s.dac_awake ? "" : "  (DAC asleep)");
    ui_label_text(line2, text);
}

static const ui_row rows[T_COUNT] = {
    [T_TONE] = {"Sine 440 Hz", "on/off: a held A4", NULL},
    [T_SCALE] = {"Synth scale", "C major on the pulse lead", NULL},
    [T_WAVES] = {"Waveforms", "sine, pulse, saw, triangle, noise", NULL},
    [T_CHORD] = {"Chord", "C major 7, strummed", NULL},
    [T_SWEEP] = {"Filter sweep", "one note, cutoff ramp (note_ramp)", NULL},
    [T_DRUMS] = {"Noise drums", "a short fill", NULL},
    [T_SONG] = {"Demo song", "on/off: music/demo.mid, looped", NULL},
    [T_VOLUME] = {"Volume", "SELECT steps 20..100%; LEFT/RIGHT fine", NULL},
    [T_OFF] = {"All off", "silence everything", NULL},
};

static void run(void *user, int i)
{
    (void)user;
    if (!audio_available()) {
        return;
    }
    switch (i) {
    case T_TONE:
        if (tone > 0) {
            audio_note_off(tone, 0);
            tone = 0;
            say("tone off");
        } else {
            tone = audio_note_on(CH_SINE, 69, 100, 0);
            say("tone on");
        }
        break;
    case T_SCALE: {
        static const int scale[8] = {60, 62, 64, 65, 67, 69, 71, 72};
        for (int k = 0; k < 8; k++) {
            audio_note_on(CH_LEAD, scale[k], 100, k * 220);
            audio_note_off_ch(CH_LEAD, scale[k], k * 220 + 180);
        }
        say("C major scale");
        break;
    }
    case T_WAVES:
        for (int k = 0; k < 5; k++) {
            audio_note_on(CH_WAVES + k, 60, 100, k * 600);
            audio_note_off_ch(CH_WAVES + k, 60, k * 600 + 450);
        }
        say("five waveforms, 0.6 s each");
        break;
    case T_CHORD: {
        static const int chord[5] = {48, 60, 64, 67, 71};
        for (int k = 0; k < 5; k++) { // strummed 40 ms apart
            audio_note_on(CH_LEAD, chord[k], 90, k * 40);
            audio_note_off_ch(CH_LEAD, chord[k], 1500 + k * 40);
        }
        say("strummed C major 7");
        break;
    }
    case T_SWEEP: {
        int32_t n = audio_note_on(CH_PAD, 43, 100, 0);
        if (n > 0) {
            audio_note_param(n, "cutoff", 0.95f, 0);
            audio_note_ramp(n, "cutoff", 0.05f, 1500);
            audio_note_off(n, 2000);
        }
        say("the filter closes over 1.5 s");
        break;
    }
    case T_DRUMS: {
        static const int fill[8] = {36, 42, 38, 42, 36, 36, 38, 42};
        for (int k = 0; k < 8; k++) {
            audio_note_on(CH_DRUMS, fill[k], k % 2 == 0 ? 110 : 80, k * 200);
        }
        say("drum fill");
        break;
    }
    case T_SONG:
        if (!song.ref) {
            say("no song");
        } else if (song_on) {
            audio_song_stop(song);
            song_on = 0;
            say("song stopped");
        } else {
            audio_song_play(song, 1, 1.0f);
            song_on = 1;
            say("song playing");
        }
        break;
    case T_VOLUME: {
        char text[32];
        set_volume(volume_pct >= 99 ? 20 : volume_pct + 20);
        snprintf(text, sizeof text, "volume %d%%", volume_pct);
        say(text);
        break;
    }
    case T_OFF:
        audio_all_off(0);
        audio_stop(-1);
        tone = 0;
        song_on = 0;
        say("all off");
        break;
    }
}

void on_start(void)
{
    ui_label_opts title = {.size = 20};
    ui_label_opts small = {.size = 12, .w = 300};
    ui_label_opts dim = {.size = 12, .w = 300, .color = COL_DIM};
    ui_bg(COL_BG);
    ui_label(10, 4, "Audio test (C)", &title);
    line1 = ui_label(10, 30, "", &small);
    line2 = ui_label(10, 44, "", &small);
    msg = ui_label(10, 58, "", &dim);
    list = ui_list_rows(0, 74, 320, 128, rows, T_COUNT, run, NULL);
    ui_hint("SELECT run  LEFT/RIGHT volume  CANCEL exit");

    if (audio_available()) {
        setup();
        say("ready");
    } else {
        ui_label_text(line1, "No audio DAC on this badge.");
        ui_label_text(line2, "Every audio call is a no-op.");
        printf(TAG " no DAC\n");
    }
}

int32_t on_key(int32_t key, int32_t repeat)
{
    (void)repeat;
    if (audio_available() && (key == KEY_LEFT || key == KEY_RIGHT)) {
        set_volume(volume_pct + (key == KEY_RIGHT ? 10 : -10));
        return 1;
    }
    return key != KEY_BACK; // returning 0 for CANCEL exits
}

void on_tick(int32_t ms)
{
    if (!audio_available()) {
        return;
    }
    since_stats += ms;
    since_print += ms;
    if (since_stats >= 500) {
        since_stats = 0;
        stats_text();
        if (song_on) {
            audio_grid_t g;
            if (!audio_grid(&g) && g.bar > 0 && g.beat > 0) {
                char text[48];
                int32_t t = audio_heard();
                snprintf(text, sizeof text, "song: bar %ld beat %ld", (long)(t / g.bar + 1),
                         (long)(t % g.bar / g.beat + 1));
                ui_label_text(msg, text);
            }
        }
    }
    if (since_print >= 5000) {
        audio_stats_t s;
        since_print = 0;
        if (!audio_stats(&s)) {
            printf(TAG " cpu %.1f%% (peak %.1f%%), underruns %ld, dropped %ld, voices %ld, pool %ld/%ld KB\n",
                   (double)s.cpu, (double)s.peak_cpu, (long)s.underruns, (long)s.dropped_events,
                   (long)s.voices_active, (long)(s.pool_used / 1024), (long)((s.pool_used + s.pool_free) / 1024));
        }
    }
}

void on_exit(void)
{
    if (audio_available()) {
        audio_all_off(1);
    }
}
