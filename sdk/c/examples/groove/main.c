// Groove: a small music app in C on the audio engine's timelines.
//
//   LEFT / RIGHT  pick bass, lead, hats or play/pause
//   SELECT        mute the picked channel (or start / freeze the clock)
//   UP / DOWN     tempo +5 / -5 BPM (lands on the next beat; the clock stays continuous)
//   CANCEL        exit
//
// The pattern is one bar of sixteenth notes per channel. The app keeps two bars queued
// ahead of the playhead with audio_insert(), so a slow callback never makes the sound
// stutter: the mixer plays the timelines on its own clock. Everything is typed: a note is
// an audio_item, a patch an audio_synth_opts, a channel number an enum.
//
// Needs permission "audio" and a badge with the audio DAC (without one it says so).
#include <stdio.h>

#include "badge.h"

enum { CH_BASS, CH_LEAD, CH_HATS, CH_COUNT, PLAY_SLOT = CH_COUNT };

static const char *const names[CH_COUNT] = {"Bass", "Lead", "Hats"};
static const int STEPS = 16;
static const int BASS[16] = {36, 0, 36, 0, 39, 0, 36, 0, 41, 0, 41, 0, 43, 0, 39, 0}; // 0: a rest
static const int LEAD[16] = {72, 0, 0, 75, 0, 0, 79, 0, 77, 0, 0, 75, 0, 72, 0, 0};

static int picked;
static int muted[CH_COUNT];
static int playing = 1;
static float bpm = 110;
static int32_t next_bar; // the tick of the next bar to queue; 0 before the first
static int since_ui;
static ui_obj info, status, rows[CH_COUNT + 1];

static void setup_audio(void)
{
    audio_init(32000, 2);

    audio_adsr bass_env = {2, 120, 0.4f, 80};
    audio_filter bass_flt = {.cutoff = 0.45f, .res = 0.5f, .env = 0.3f};
    audio_synth_opts bass = {.wave = audio_wave_name(AUDIO_WAVE_SAW), .adsr = &bass_env, .filter = &bass_flt,
                             .voices = 1, .volume = 0.7f};

    audio_adsr lead_env = {4, 100, 0.5f, 160};
    audio_lfo lead_lfo = {.rate = 5.5f, .vibrato = 0.15f, .delay_ms = 250};
    audio_synth_opts lead = {.wave = audio_wave_name(AUDIO_WAVE_SQUARE), .adsr = &lead_env, .lfo = &lead_lfo,
                             .echo = 720, .volume = 0.4f};

    audio_adsr hat_env = {1, 30, 0, 20};
    audio_synth_opts hat = {.wave = audio_wave_name(AUDIO_WAVE_NOISE), .noise = audio_noise_name(AUDIO_NOISE_METALLIC),
                            .adsr = &hat_env, .volume = 0.3f};

    // One atomic step: the same call swaps the patches again later without leaking handles.
    audio_channel_config patches[CH_COUNT] = {
        {.channel = CH_BASS, .synth = bass},
        {.channel = CH_LEAD, .synth = lead},
        {.channel = CH_HATS, .synth = hat},
    };
    audio_configure(patches, CH_COUNT);

    audio_transport_opts start = {.bpm = bpm, .reset = 1, .run = AUDIO_RUN_START};
    audio_transport_set(&start);
}

// Writes one bar, starting at tick `bar_tick`, to the three timelines.
static void queue_bar(int32_t bar_tick)
{
    audio_grid_t g;
    if (audio_grid(&g) || g.bar <= 0) {
        return;
    }
    int step = g.bar / STEPS;
    audio_item items[16];
    audio_edit_opts at = {.at = bar_tick};

    int n = 0;
    for (int s = 0; s < STEPS; s++) {
        if (BASS[s]) {
            items[n++] = audio_item_note(s * step, BASS[s], 100, step * 2 - step / 4);
        }
    }
    audio_insert(CH_BASS, items, n, &at);

    n = 0;
    for (int s = 0; s < STEPS; s++) {
        if (LEAD[s]) {
            items[n] = audio_item_note(s * step, LEAD[s], 85, step * 2);
            if (s % 8 == 6) { // a bend into the next phrase, on the note it belongs to
                items[n].id = s + 1;
                items[n + 1] = audio_item_bend(s * step + step, 0.5f);
                items[n + 1].ref = s + 1;
                n++;
            }
            n++;
        }
    }
    audio_insert(CH_LEAD, items, n, &at);

    static audio_param_value accents[16][1]; // an item points at its params until audio_insert returns
    n = 0;
    for (int s = 0; s < STEPS; s++) {
        accents[s][0] = (audio_param_value){AUDIO_PARAM_VOLUME, s % 4 == 2 ? 1.0f : 0.5f};
        items[n] = audio_item_note(s * step, 80, 90, step / 2);
        items[n].params = accents[s];
        items[n].n_params = 1;
        n++;
    }
    audio_insert(CH_HATS, items, n, &at);
}

// Keeps two bars queued ahead of the playhead.
static void keep_queued(void)
{
    audio_grid_t g;
    if (!playing || audio_grid(&g) || g.bar <= 0) {
        return;
    }
    int32_t now = audio_clock();
    if (next_bar == 0 || next_bar < now) {
        next_bar = (now / g.bar + 1) * g.bar;
    }
    while (next_bar < now + 2 * g.bar) {
        queue_bar(next_bar);
        next_bar += g.bar;
    }
}

static void show(void)
{
    char text[64];
    audio_grid_t g;
    if (!audio_grid(&g) && g.bar > 0) {
        int32_t t = audio_heard();
        snprintf(text, sizeof text, "%d BPM   bar %ld  beat %ld", (int)bpm, (long)(t / g.bar + 1),
                 (long)(t % g.bar / g.beat + 1));
        ui_label_text(info, text);
    }
    for (int i = 0; i <= CH_COUNT; i++) {
        if (i < CH_COUNT) {
            snprintf(text, sizeof text, "%c %-5s %s", i == picked ? '>' : ' ', names[i], muted[i] ? "muted" : "on");
        } else {
            snprintf(text, sizeof text, "%c Clock %s", i == picked ? '>' : ' ', playing ? "running" : "frozen");
        }
        ui_label_text(rows[i], text);
    }
}

void on_start(void)
{
    ui_label_opts title = {.size = 20};
    ui_label_opts line = {.size = 16, .w = 300};
    ui_bg(COL_BG);
    ui_label(10, 6, "Groove", &title);
    if (!audio_available()) {
        ui_label(10, 40, "No audio DAC on this badge.", &line);
        return;
    }
    info = ui_label(10, 36, "", &line);
    for (int i = 0; i <= CH_COUNT; i++) {
        rows[i] = ui_label(10, 70 + i * 22, "", &line);
    }
    status = ui_label(10, 170, "", &(ui_label_opts){.size = 12, .w = 300, .color = COL_DIM});
    ui_hint("SELECT mute  UP/DOWN tempo  CANCEL exit");
    setup_audio();
    keep_queued();
    show();
}

int32_t on_key(int32_t key, int32_t repeat)
{
    (void)repeat;
    if (!audio_available()) {
        return key != KEY_BACK;
    }
    switch (key) {
    case KEY_LEFT:
        picked = (picked + CH_COUNT) % (CH_COUNT + 1);
        break;
    case KEY_RIGHT:
        picked = (picked + 1) % (CH_COUNT + 1);
        break;
    case KEY_UP:
    case KEY_DOWN:
        bpm += key == KEY_UP ? 5 : -5;
        bpm = bpm < 60 ? 60 : bpm > 200 ? 200 : bpm;
        audio_tempo(bpm, AUDIO_QUANT_BEAT);
        break;
    case KEY_SELECT:
        if (picked == PLAY_SLOT) {
            playing = !playing;
            audio_transport_run(playing); // freezing keeps the queue: it resumes where it stopped
        } else {
            muted[picked] = !muted[picked];
            audio_mute(picked, muted[picked], 0); // the timeline keeps running under the mute
        }
        break;
    default:
        return key != KEY_BACK; // returning 0 for CANCEL exits
    }
    show();
    return 1;
}

void on_tick(int32_t ms)
{
    since_ui += ms;
    if (!audio_available() || since_ui < 100) {
        return;
    }
    since_ui = 0;
    keep_queued();
    show();
    audio_stats_t s;
    if (!audio_stats(&s)) {
        char text[64];
        snprintf(text, sizeof text, "cpu %.0f%%  timeline %ld/%ld free  underruns %ld", (double)s.cpu,
                 (long)s.timeline_free, (long)s.timeline_size, (long)s.underruns);
        ui_label_text(status, text);
    }
}

void on_exit(void)
{
    if (audio_available()) {
        audio_timeline_stop(-1, &(audio_edit_opts){.kill = 1});
    }
}
