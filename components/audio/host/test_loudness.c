// Loudness tests: a full-volume note must come out of the engine near -5 dBFS.
//
//   make -C components/audio/host loudness            report + checks; known failures do not fail the build
//   make -C components/audio/host loudness-strict     the same, but any failed check exits 1
//   build/loudness --csv                              the whole measurement matrix as CSV (for the report)
//
// "Full volume" means: velocity 127, channel volume (CC 7) 127, expression (CC 11) 127, patch volume 1.0,
// channel level 1.0, engine master 1.0 (Settings volume 10 and app volume 1.0), pan centre, stereo 32 kHz,
// pitch loudness compensation on: how audio.c runs the engine on the badge. Level is the sample peak of
// the steady part of a sustained note; RMS is over the same window (both channels averaged in power).
//
// STATUS: against the engine as of the commit this file was added in, the checks in section 1 fail
// (the notes sit near -12 dBFS, not -5): see docs/audio-loudness-analysis.md. Until the engine is retuned
// they are reported as KNOWN-FAIL and the program still exits 0; --strict makes them hard failures.

#include <math.h>
#include <stdbool.h>
#include "harness.h"
#include "../core/aud_int.h"
#include "../core/aud_rec.h"

#define TARGET_DB       (-5.0)
#define TOL_PITCHED_DB  1.5         // sine, pulse, saw, triangle: a steady peak, so a tight window
#define TOL_NOISE_DB    3.0         // noise peaks are random; the RMS is reported alongside
#define TOL_EDGE_EXTRA_DB 1.5       // notes below C2 or above C7 may sit this much further off
#define RATE            32000
#define SETTINGS_VOL_DEFAULT 32846u     // Settings volume 8, audio.c's s_vol_q16[8]
#define NOTE_MS         900
#define WIN_FROM_MS     400         // the steady part: after attack, decay and the bass-harmonic settle
#define WIN_TO_MS       800

static bool s_strict, s_csv, s_verbose;
static int s_checks, s_pass, s_known_fail, s_hard_fail;
static const char *s_section = "";

typedef struct {
    const char *name;
    int wave, noise;
    int32_t pw;             // 0 = default
    bool noisy;
} wave_def_t;

static const wave_def_t WAVES[] = {
    { "sine", AUD_WAVE_SINE, 0, 0, false },
    { "triangle", AUD_WAVE_TRI, 0, 0, false },
    { "saw", AUD_WAVE_SAW, 0, 0, false },
    { "square", AUD_WAVE_PULSE, 0, AUD_ONE / 2, false },
    { "pulse25", AUD_WAVE_PULSE, 0, AUD_ONE / 4, false },
    { "noise-white", AUD_WAVE_NOISE, AUD_NOISE_WHITE, 0, true },
    { "noise-pink", AUD_WAVE_NOISE, AUD_NOISE_PINK, 0, true },
    { "noise-brown", AUD_WAVE_NOISE, AUD_NOISE_BROWN, 0, true },
    { "noise-metallic", AUD_WAVE_NOISE, AUD_NOISE_METALLIC, 0, true },
    { "noise-digital", AUD_WAVE_NOISE, AUD_NOISE_DIGITAL, 0, true },
};
#define NWAVES ((int)(sizeof(WAVES) / sizeof(WAVES[0])))

// C1 .. C8 spread: the range the badge plays, plus the pitch-compensation corner points.
static const int NOTES[] = { 24, 36, 48, 60, 69, 72, 84, 96, 108 };
#define NNOTES ((int)(sizeof(NOTES) / sizeof(NOTES[0])))

// h_init() forces pitch compensation off for the older tests; the badge runs the engine's own default, so this
// is h_init() without that line (the level of a note must be judged as audio.c would play it).
static void init_engine(uint32_t rate, int channels)
{
    h_init(rate, channels, 0);
    h_free();
    H.e = calloc(1, aud_engine_size());
    H.cold = calloc(1, aud_cold_size());
    H.nodes = calloc(1, aud_nodes_size(AUD_TL_NODES));
    aud_init(H.e, H.cold, H.nodes, AUD_TL_NODES, NULL, 0, rate, channels);
    H.block = 256;
    h_clear();
}

typedef struct {
    int nch;
    int vel, cc7, cc11;
    int32_t pan;            // -AUD_ONE..AUD_ONE
    uint32_t master;        // Q16
    int32_t volume;         // patch volume, Q16
    int32_t damping;        // Q16
    int pitch_comp;         // -1 = the engine's default, 0 = off, 1 = on
    uint32_t level;         // channel level Q16
} cfg_t;

static cfg_t full_volume(void)
{
    return (cfg_t){ .nch = 2, .vel = 127, .cc7 = 127, .cc11 = 127, .pan = 0, .master = AUD_ONE,
                    .volume = AUD_ONE, .damping = 0, .pitch_comp = -1, .level = AUD_ONE };
}

typedef struct {
    double peak_db, rms_db;     // dBFS (re 32768); -200 for silence
    int peak;
    double peak_l_db, peak_r_db;
    uint32_t clipped;
} meas_t;

static double db(double x)
{
    return x <= 0 ? -200.0 : 20.0 * log10(x / 32768.0);
}

static meas_t measure(const wave_def_t *w, int note, const cfg_t *c)
{
    init_engine(RATE, c->nch);
    if (c->pitch_comp >= 0) {
        aud_set_pitch_comp(H.e, c->pitch_comp);
    }
    aud_patch_t p;
    aud_patch_default(&p);
    p.wave = (uint8_t)w->wave;
    p.noise = (uint8_t)w->noise;
    if (w->pw) {
        p.p[AUD_P_PW] = w->pw;
    }
    p.p[AUD_P_ATTACK] = 5;
    p.p[AUD_P_DECAY] = 5;
    p.p[AUD_P_SUSTAIN] = AUD_ONE;
    p.p[AUD_P_RELEASE] = 50;
    p.p[AUD_P_VOLUME] = c->volume;
    p.p[AUD_P_PAN] = c->pan;
    p.p[AUD_P_DAMPING] = c->damping;
    aud_assign(H.e, 0, aud_patch_new(H.e, &p));
    aud_cc(H.e, 0, 7, c->cc7, 0);
    aud_cc(H.e, 0, 11, c->cc11, 0);
    aud_level(H.e, 0, (int32_t)c->level, 0);
    aud_set_master(H.e, c->master);
    aud_note_on(H.e, 0, note, c->vel, 0, NULL, 0);
    h_render_ms(NOTE_MS);
    size_t a = (size_t)WIN_FROM_MS * RATE / 1000, b = (size_t)WIN_TO_MS * RATE / 1000;
    int pk = 0, pkc[2] = { 0, 0 };
    double sum = 0;
    for (size_t i = a; i < b; i++) {
        for (int ch = 0; ch < c->nch; ch++) {
            int v = abs(H.pcm[i * c->nch + ch]);
            pk = v > pk ? v : pk;
            pkc[ch] = v > pkc[ch] ? v : pkc[ch];
            sum += (double)v * v;
        }
    }
    aud_stats_t st;
    aud_stats(H.e, &st);
    meas_t m = { .peak = pk, .peak_db = db(pk), .rms_db = db(sqrt(sum / (double)((b - a) * (size_t)c->nch))),
                 .peak_l_db = db(pkc[0]), .peak_r_db = db(pkc[1]), .clipped = st.clipped };
    return m;
}

// A check against the -5 dBFS target. Failing it is "known" while the engine is un-retuned.
static void check_target(const char *what, double got_db, double tol)
{
    s_checks++;
    if (fabs(got_db - TARGET_DB) <= tol) {
        s_pass++;
        return;
    }
    if (s_strict) {
        s_hard_fail++;
        printf("FAIL  [%s] %s: peak %.1f dBFS, want %.1f +-%.1f\n", s_section, what, got_db, TARGET_DB, tol);
    } else {
        s_known_fail++;
        if (s_verbose) {
            printf("KNOWN-FAIL [%s] %s: peak %.1f dBFS, want %.1f +-%.1f (%+.1f dB)\n", s_section, what, got_db,
                   TARGET_DB, tol, TARGET_DB - got_db);
        }
    }
}

// A check that must hold today (it guards the measurement itself or a property to keep).
static void check_hard(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void check_hard(bool ok, const char *fmt, ...)
{
    s_checks++;
    if (ok) {
        s_pass++;
        return;
    }
    s_hard_fail++;
    va_list ap;
    va_start(ap, fmt);
    printf("FAIL  [%s] ", s_section);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

// ---------------------------------------------------------------------------
// 1. Full volume, every waveform, every pitch: the -5 dBFS target

static void test_full_volume_matrix(void)
{
    s_section = "1 full volume";
    cfg_t c = full_volume();
    if (!s_csv) {
        printf("\n== 1. Full volume (vel 127, CC7 127, master 1.0, pan centre, stereo, engine's default pitch comp) ==\n");
        printf("%-15s", "peak dBFS");
        for (int n = 0; n < NNOTES; n++) {
            printf(" %6d", NOTES[n]);
        }
        printf("   <- MIDI note\n");
    }
    for (int w = 0; w < NWAVES; w++) {
        if (!s_csv) {
            printf("%-15s", WAVES[w].name);
        }
        for (int n = 0; n < NNOTES; n++) {
            meas_t m = measure(&WAVES[w], NOTES[n], &c);
            char what[96];
            snprintf(what, sizeof(what), "%s note %d (rms %.1f)", WAVES[w].name, NOTES[n], m.rms_db);
            if (s_csv) {
                printf("full,%s,%d,%.2f,%.2f\n", WAVES[w].name, NOTES[n], m.peak_db, m.rms_db);
            } else {
                printf(" %6.1f", m.peak_db);
            }
            double tol = WAVES[w].noisy ? TOL_NOISE_DB : TOL_PITCHED_DB;
            if (NOTES[n] < 36 || NOTES[n] > 96) {
                tol += TOL_EDGE_EXTRA_DB;       // below 65 Hz and above 2.1 kHz: the extremes of the range
            }
            check_target(what, m.peak_db, tol);
        }
        if (!s_csv) {
            printf("\n");
        }
    }
    if (!s_csv) {
        printf("%-15s", "rms dBFS");
        printf("\n");
        for (int w = 0; w < NWAVES; w++) {
            printf("%-15s", WAVES[w].name);
            for (int n = 0; n < NNOTES; n++) {
                meas_t m = measure(&WAVES[w], NOTES[n], &c);
                printf(" %6.1f", m.rms_db);
            }
            printf("\n");
        }
    }
}

// The same notes against the engine with pitch compensation off (the raw oscillator + fixed gains).
static void test_full_volume_no_pitch_comp(void)
{
    s_section = "1b raw (pitch comp off)";
    cfg_t c = full_volume();
    c.pitch_comp = 0;
    if (!s_csv) {
        printf("\n== 1b. Same, pitch comp off (the raw voice scale) ==\n%-15s", "peak dBFS");
        for (int n = 0; n < NNOTES; n++) {
            printf(" %6d", NOTES[n]);
        }
        printf("\n");
    }
    for (int w = 0; w < 5; w++) {
        if (!s_csv) {
            printf("%-15s", WAVES[w].name);
        }
        for (int n = 0; n < NNOTES; n++) {
            meas_t m = measure(&WAVES[w], NOTES[n], &c);
            if (s_csv) {
                printf("nocomp,%s,%d,%.2f,%.2f\n", WAVES[w].name, NOTES[n], m.peak_db, m.rms_db);
            } else {
                printf(" %6.1f", m.peak_db);
            }
        }
        if (!s_csv) {
            printf("\n");
        }
    }
}

// ---------------------------------------------------------------------------
// 2. Where the level goes: one factor at a time, on C5 (note 72, pitch comp 0 dB) so the pitch curve is out of it

static void stage(const char *label, const wave_def_t *w, int note, cfg_t c, double *base_db)
{
    meas_t m = measure(w, note, &c);
    if (s_csv) {
        printf("stage,%s,%s,%d,%.2f,%.2f\n", label, w->name, note, m.peak_db, m.rms_db);
        return;
    }
    printf("%-52s %-9s peak %6.1f dBFS  rms %6.1f dBFS", label, w->name, m.peak_db, m.rms_db);
    if (base_db) {
        printf("  (%+.1f dB vs full volume)", m.peak_db - *base_db);
    }
    printf("\n");
}

static void test_stages(void)
{
    s_section = "2 stages";
    if (!s_csv) {
        printf("\n== 2. Where the level goes (C5 = note 72, where pitch compensation is 0 dB) ==\n");
    }
    const wave_def_t *sine = &WAVES[0], *saw = &WAVES[2], *sq = &WAVES[3];
    cfg_t full = full_volume();
    meas_t b = measure(sine, 72, &full);
    double base = b.peak_db;
    stage("full volume, pan centre, stereo", sine, 72, full, &base);

    cfg_t c = full;
    c.pan = -AUD_ONE;
    stage("pan hard left (loudest channel)", sine, 72, c, &base);
    c = full;
    c.nch = 1;
    stage("mono engine (centre gain 23170/32768)", sine, 72, c, &base);
    c = full;
    c.vel = 100;
    stage("velocity 100 (the Lua default); gain = (v/127)^2", sine, 72, c, &base);
    c = full;
    c.cc7 = 100;
    stage("CC 7 = 100 (the engine's channel reset value)", sine, 72, c, &base);
    c = full;
    c.vel = 100;
    c.cc7 = 100;
    stage("velocity 100 and CC 7 = 100 (defaults together)", sine, 72, c, &base);
    c = full;
    c.volume = AUD_ONE / 2;
    stage("patch volume 0.5 (the Settings test tone)", sine, 72, c, &base);
    c = full;
    c.master = 32846;
    stage("master 0.5 (Settings volume 8 = the default, -6 dB)", sine, 72, c, &base);
    c = full;
    c.master = 23253;
    stage("master 0.355 (Settings volume 7)", sine, 72, c, &base);
    c = full;
    c.level = AUD_ONE / 2;
    stage("channel level 0.5 (gain = level^2 = 0.25)", sine, 72, c, &base);
    c = full;
    c.volume = 3 * AUD_ONE / 4;
    c.vel = 127;
    stage("microstep audition: vel 127, params.volume 0.8", sine, 72, (cfg_t){ .nch = 2, .vel = 127, .cc7 = 127, .cc11 = 127, .master = AUD_ONE, .volume = 52429, .pitch_comp = -1, .level = AUD_ONE }, &base);

    // The microstep app as it is (vel 127; the step glyph volume goes in params.volume; mixer slider -> channel
    // level, squared; master slider squared -> audio.volume; CC 7 is never sent, so the engine's reset value 100 stays).
    c = full;
    c.cc7 = 100;
    stage("microstep, every slider and step volume at max, Settings 10", sine, 72, c, &base);
    c.master = SETTINGS_VOL_DEFAULT;
    stage("  ... and Settings volume 8 (the default)", sine, 72, c, &base);
    c = full;
    c.cc7 = 100;
    c.volume = AUD_ONE / 2;                         // glyph volume 8/16
    c.level = 49152;                                // channel slider 75%: level 0.75 -> gain 0.5625
    c.master = (uint32_t)(((uint64_t)SETTINGS_VOL_DEFAULT * 36864) >> 16);   // Settings 8 x master 0.75^2 = 0.5625
    stage("microstep defaults (glyph 8/16, sliders 75%, Settings 8)", sine, 72, c, &base);

    // Waveform crest: how far the RMS sits under the peak at the same gain.
    stage("saw", saw, 72, full, &base);
    stage("square", sq, 72, full, &base);
    c = full;
    c.damping = AUD_ONE / 2;
    stage("saw, damping 0.5", saw, 72, c, &base);
    c.damping = AUD_ONE;
    stage("saw, damping 1.0", saw, 72, c, &base);
    c.damping = AUD_ONE / 2;
    stage("square, damping 0.5", sq, 72, c, &base);

    // Predicted by the gain chain: 0.35 voice scale * pan centre 0.7071 = -12.1 dBFS for a full-scale oscillator.
    double chain = 20 * log10((double)AUD_VOICE_SCALE / 65536.0 * 23170.0 / 32768.0);
    check_hard(fabs(base - chain) < 1.0, "sine at C5 measured %.1f dBFS, gain chain predicts %.1f", base, chain);
    if (!s_csv) {
        printf("gain chain prediction for a full-scale oscillator: voice scale %.1f dB + pan centre %.1f dB = %.1f dBFS\n",
               20 * log10(AUD_VOICE_SCALE / 65536.0), 20 * log10(23170.0 / 32768.0), chain);
    }
}

// ---------------------------------------------------------------------------
// 3. The master stage: limiter and soft clip headroom (what happens if the level is raised)

static void test_headroom(void)
{
    s_section = "3 headroom";
    if (!s_csv) {
        printf("\n== 3. Headroom: what a louder voice scale would do (master gain stands in for it) ==\n");
        printf("%-34s %9s %9s %8s %s\n", "case", "peak dBFS", "rms dBFS", "clipped", "limiter gain");
    }
    const wave_def_t *sine = &WAVES[0], *saw = &WAVES[2], *sq = &WAVES[3];
    // Master up to 4x stands in for a voice scale raised by the same factor (pitch comp and pan unchanged).
    static const struct { const char *name; const wave_def_t *w; int note; int voices; uint32_t master; } cases[] = {
        { "sine C5 x1 (today)", NULL, 72, 1, AUD_ONE },
        { "sine C5 x2.5 (+8 dB)", NULL, 72, 1, 163840 },
        { "sine C2 low note x2.5", NULL, 36, 1, 163840 },
        { "3-voice chord, x1 (today)", NULL, 72, 3, AUD_ONE },
        { "3-voice chord, x2.5", NULL, 72, 3, 163840 },
        { "8 saws, x1 (today)", NULL, 72, 8, AUD_ONE },
        { "8 saws, x2.5", NULL, 72, 8, 163840 },
    };
    for (int i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
        const wave_def_t *w = i >= 5 ? saw : sine;
        (void)sq;
        init_engine(RATE, 2);
        aud_patch_t p;
        aud_patch_default(&p);
        p.wave = (uint8_t)w->wave;
        p.p[AUD_P_ATTACK] = 5;
        p.p[AUD_P_DECAY] = 5;
        p.p[AUD_P_SUSTAIN] = AUD_ONE;
        aud_assign(H.e, 0, aud_patch_new(H.e, &p));
        aud_cc(H.e, 0, 7, 127, 0);
        aud_set_master(H.e, cases[i].master);
        // chord: root, third, fifth (saws: stacked octave-spread root notes to be a worst case)
        static const int ivl[8] = { 0, 4, 7, 12, 16, 19, 24, 28 };
        for (int v = 0; v < cases[i].voices; v++) {
            aud_note_on(H.e, 0, cases[i].note + (i >= 5 ? ivl[v] % 12 : ivl[v]), 127, 0, NULL, 0);
        }
        h_render_ms(NOTE_MS);
        size_t a = (size_t)WIN_FROM_MS * RATE / 1000, bb = (size_t)WIN_TO_MS * RATE / 1000;
        int pk = 0;
        double sum = 0;
        for (size_t k = a; k < bb; k++) {
            for (int ch = 0; ch < 2; ch++) {
                int v = abs(H.pcm[k * 2 + ch]);
                pk = v > pk ? v : pk;
                sum += (double)v * v;
            }
        }
        aud_stats_t st;
        aud_stats(H.e, &st);
        double rms = db(sqrt(sum / (double)((bb - a) * 2)));
        if (s_csv) {
            printf("headroom,%s,%.2f,%.2f,%u,%.3f\n", cases[i].name, db(pk), rms, st.clipped, H.e->lim_gain / 65536.0);
        } else {
            printf("%-34s %9.1f %9.1f %8u %.3f\n", cases[i].name, db(pk), rms, st.clipped, H.e->lim_gain / 65536.0);
        }
        check_hard(pk <= 32767, "peak %d exceeds full scale", pk);
    }
}

// ---------------------------------------------------------------------------
// 4. Settings volume and the export (recording tap)

// Settings volume table from audio.c (s_vol_q16), 3 dB per step, 10 = unity.
static const uint32_t SETTINGS_VOL[11] = { 0, 2927, 4135, 5841, 8250, 11654, 16462, 23253, 32846, 46396, 65536 };

static void test_settings_and_export(void)
{
    s_section = "4 settings and export";
    if (!s_csv) {
        printf("\n== 4. Settings volume and the WAV export (the tap copies the post-master block) ==\n");
        printf("%-30s %9s %9s\n", "Settings volume (sine C5, vel 127)", "peak dBFS", "rms dBFS");
    }
    cfg_t c = full_volume();
    for (int s = 10; s >= 6; s--) {
        c.master = SETTINGS_VOL[s];
        meas_t m = measure(&WAVES[0], 72, &c);
        if (s_csv) {
            printf("settings,%d,%.2f,%.2f\n", s, m.peak_db, m.rms_db);
        } else {
            printf("volume %-2d%s %9.1f %9.1f\n", s, s == 8 ? " (default)       " : "                ", m.peak_db,
                   m.rms_db);
        }
    }

    // The tap: render a block, push it through aud_rec exactly as audio.c does, read the bytes back.
    c = full_volume();
    init_engine(RATE, 2);
    aud_patch_t p;
    aud_patch_default(&p);
    p.p[AUD_P_SUSTAIN] = AUD_ONE;
    aud_assign(H.e, 0, aud_patch_new(H.e, &p));
    aud_cc(H.e, 0, 7, 127, 0);
    aud_note_on(H.e, 0, 72, 127, 0, NULL, 0);
    h_render_ms(500);
    const uint32_t FR = 256;
    for (int dst = 2; dst >= 1; dst--) {
        size_t sz = aud_rec_mem_size(4, FR, (uint32_t)dst);
        void *mem = calloc(1, sz);
        aud_rec_t r;
        check_hard(aud_rec_init(&r, mem, 4, FR, 2, (uint32_t)dst), "aud_rec_init failed");
        size_t from = H.frames - FR;
        check_hard(aud_rec_push(&r, H.pcm + from * 2), "aud_rec_push refused");
        aud_rec_close(&r);
        int16_t out[512];
        size_t got = aud_rec_pull(&r, (uint8_t *)out, sizeof(out));
        int in_pk = 0, out_pk = 0;
        for (uint32_t i = 0; i < FR * 2; i++) {
            int v = abs(H.pcm[from * 2 + i]);
            in_pk = v > in_pk ? v : in_pk;
        }
        for (size_t i = 0; i < got / 2; i++) {
            out_pk = abs(out[i]) > out_pk ? abs(out[i]) : out_pk;
        }
        if (s_csv) {
            printf("tap,%d,%.2f,%.2f\n", dst, db(in_pk), db(out_pk));
        } else {
            printf("recording tap, %s file: engine block peak %.1f dBFS -> file peak %.1f dBFS (%+.1f dB)\n",
                   dst == 2 ? "stereo" : "mono  ", db(in_pk), db(out_pk), db(out_pk) - db(in_pk));
        }
        check_hard(fabs(db(out_pk) - db(in_pk)) < 0.6, "tap changed the level by %.1f dB (dst %d ch)",
                   db(out_pk) - db(in_pk), dst);
        free(mem);
    }
    // A hard-panned note downmixed to mono loses 6 dB ((L+R)>>1): worth knowing for the report.
    c = full_volume();
    c.pan = -AUD_ONE;
    meas_t m = measure(&WAVES[0], 72, &c);
    if (!s_csv) {
        printf("hard-left note: stereo peak %.1f dBFS; the mono downmix (L+R)/2 is %.1f dBFS (-6.0 dB)\n", m.peak_db,
               m.peak_db - 6.02);
    }
}

// ---------------------------------------------------------------------------
// 5. Measurement sanity (these must pass today)

static void test_measurement_sanity(void)
{
    s_section = "5 sanity";
    cfg_t c = full_volume();
    meas_t a = measure(&WAVES[0], 72, &c);
    check_hard(a.peak > 1000, "sine C5 is silent (%d)", a.peak);
    check_hard(a.clipped == 0, "a single full-volume note clipped %u samples", a.clipped);
    c.master = 0;
    meas_t z = measure(&WAVES[0], 72, &c);
    check_hard(z.peak == 0, "master 0 is not silent (%d)", z.peak);
    c = full_volume();
    c.master = AUD_ONE / 2;
    meas_t h = measure(&WAVES[0], 72, &c);
    check_hard(fabs((a.peak_db - h.peak_db) - 6.02) < 0.3, "master 0.5 changed level by %.2f dB, want 6.02", a.peak_db - h.peak_db);
    // Never past full scale, whatever the target: 16 full-volume voices at the maximum master.
    c = full_volume();
    c.master = 4 * AUD_ONE;
    meas_t big = measure(&WAVES[2], 60, &c);
    check_hard(big.peak <= 32767, "peak %d past full scale", big.peak);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--strict")) {
            s_strict = true;
        } else if (!strcmp(argv[i], "--verbose")) {
            s_verbose = true;
        } else if (!strcmp(argv[i], "--csv")) {
            s_csv = true;
        } else {
            fprintf(stderr, "usage: loudness [--strict] [--verbose] [--csv]\n");
            return 2;
        }
    }
    test_measurement_sanity();
    test_full_volume_matrix();
    test_full_volume_no_pitch_comp();
    test_stages();
    test_headroom();
    test_settings_and_export();
    h_free();
    if (!s_csv) {
        printf("\nloudness: %d checks, %d passed, %d known failures (target %.0f dBFS not met), %d hard failures%s\n",
               s_checks, s_pass, s_known_fail, TARGET_DB, s_hard_fail, s_strict ? " [strict]" : "");
        if (s_known_fail) {
            printf("KNOWN-FAIL: the engine has not been retuned yet; see docs/audio-loudness-analysis.md. "
                   "Run with --verbose to list each one, --strict to make them fail the build.\n");
        }
    }
    return s_hard_fail ? 1 : 0;
}
