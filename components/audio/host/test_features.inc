// Tests for the synthesis, voice, timeline and transport features added after
// the first release: FM, the tilt filter, the fast LFO and its start phase,
// the bit crusher, echo, voice reserves, minimum envelope ramps, note items
// that carry their parameters, chords, arpeggios and slides, channel mute and
// level, transport freeze and reset, and atomic reconfiguration.
// Included by test_audio.c (it uses that file's helpers).

static aud_patch_t base_patch(int wave)
{
    aud_patch_t p;
    aud_patch_default(&p);
    p.wave = (uint8_t)wave;
    p.p[AUD_P_ATTACK] = 5;
    p.p[AUD_P_RELEASE] = 100;
    p.p[AUD_P_SUSTAIN] = AUD_ONE;
    return p;
}

static int new_patch(const aud_patch_t *p)
{
    return aud_patch_new(H.e, p);
}

// A held note on a fresh mono engine, rendered for ms; returns its handle.
static uint64_t render_note(const aud_patch_t *p, int note, const aud_pv_t *b, int nb, uint32_t ms)
{
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(p));
    aud_note_on(H.e, 0, note, 100, 0, b, nb);
    h_render_ms(ms);
    return h_hash();
}

static int distinct(size_t a, size_t b)
{
    static uint8_t seen[65536];
    memset(seen, 0, sizeof(seen));
    int n = 0;
    for (size_t i = a; i < b && i < H.frames; i++) {
        uint16_t v = (uint16_t)pcm_l(i);
        n += !seen[v];
        seen[v] = 1;
    }
    return n;
}

// Peak over a window of frames starting at a.
static int wpeak(size_t a, size_t len)
{
    int m = 0;
    for (size_t i = a; i < a + len && i < H.frames; i++) {
        int v = abs(pcm_l(i));
        m = v > m ? v : m;
    }
    return m;
}

// Shortest and longest zero-crossing period in samples between a and b.
static void period_range(size_t a, size_t b, double *lo, double *hi)
{
    *lo = 1e9, *hi = 0;
    size_t last = 0;
    for (size_t i = a + 1; i < b; i++) {
        if (pcm_l(i - 1) < 0 && pcm_l(i) >= 0) {
            if (last) {
                double p = (double)(i - last);
                *lo = p < *lo ? p : *lo;
                *hi = p > *hi ? p : *hi;
            }
            last = i;
        }
    }
}

static int count_starts_between(uint32_t t0, uint32_t t1, int ch)
{
    int n = 0;
    for (int i = 0; i < H.ntrace; i++) {
        const trace_ev_t *t = &H.trace[i];
        n += t->what == AUD_TRACE_START && (ch < 0 || t->ch == ch) && t->tick >= t0 && t->tick < t1;
    }
    return n;
}

// ---------------------------------------------------------------------------

TEST(test_ranges_and_items)
{
    CHECK(AUD_VOICES == 24, "voice count %d", AUD_VOICES);
    CHECK(sizeof(aud_item_t) == 48, "node size %zu", sizeof(aud_item_t));
    CHECK(AUD_TL_NODES == 1024, "timeline nodes %d", AUD_TL_NODES);
    CHECK(aud_param_clamp(AUD_P_FM_RATIO, 65536 / 2) == (int32_t)(1.05 * 65536 + 0.5), "fm_ratio floor");
    CHECK(aud_param_clamp(AUD_P_FM_RATIO, 20 * 65536) == 10 * 65536, "fm_ratio ceiling");
    CHECK(aud_param_clamp(AUD_P_FM_DEPTH, 3 * 65536) == 65536, "fm_depth ceiling");
    CHECK(aud_param_clamp(AUD_P_TILT, -3 * 65536) == -65536, "tilt floor");
    CHECK(aud_param_clamp(AUD_P_VIB_RATE, 900 * 65536) == 500 * 65536, "lfo rate ceiling");
    CHECK(aud_param_clamp(AUD_P_VIB_RATE, 1) == (int32_t)(0.1 * 65536 + 0.5), "lfo rate floor");
    CHECK(aud_param_clamp(AUD_P_VIB_DEPTH, 20 * 65536) == 12 * 65536, "vibrato depth reaches 2.6 semitones and more");
    CHECK(aud_param_clamp(AUD_P_BITS, 1) == 4 && aud_param_clamp(AUD_P_BITS, 24) == 16, "bits range");
    CHECK(aud_param_clamp(AUD_P_PW, 100) == (int32_t)(0.05 * 65536 + 0.5), "pulse width floor 5%%");
    CHECK(aud_param_find("fm_ratio") == AUD_P_FM_RATIO && aud_param_find("echo") == AUD_P_ECHO &&
          aud_param_find("lfo_phase") == AUD_P_LFO_PHASE && aud_param_find("tilt") == AUD_P_TILT &&
          aud_param_find("bits") == AUD_P_BITS && aud_param_find("fm_depth") == AUD_P_FM_DEPTH, "names");
    // Item parameters survive the 16-bit packing.
    aud_item_t it;
    memset(&it, 0, sizeof(it));
    CHECK(aud_item_set_param(&it, AUD_P_ECHO, 480) && aud_item_set_param(&it, AUD_P_BITS, 8) &&
          aud_item_set_param(&it, AUD_P_FM_RATIO, 3 * 65536 + 1234) && aud_item_set_param(&it, AUD_P_PAN, -20000) &&
          aud_item_set_param(&it, AUD_P_ATTACK, 7) && aud_item_set_param(&it, AUD_P_LFO_PHASE, 180 * 65536), "set");
    int32_t v;
    CHECK(aud_item_get_param(&it, AUD_P_ECHO, &v) && v == 480, "echo %d", v);
    CHECK(aud_item_get_param(&it, AUD_P_BITS, &v) && v == 8, "bits %d", v);
    CHECK(aud_item_get_param(&it, AUD_P_ATTACK, &v) && v == 7, "attack %d", v);
    CHECK(aud_item_get_param(&it, AUD_P_FM_RATIO, &v) && abs(v - (3 * 65536 + 1234)) <= 8, "fm_ratio %d", v);
    CHECK(aud_item_get_param(&it, AUD_P_PAN, &v) && abs(v + 20000) <= 4, "pan %d", v);
    CHECK(aud_item_get_param(&it, AUD_P_LFO_PHASE, &v) && abs(v - 180 * 65536) <= 400, "phase %d", v);
    CHECK(!aud_item_get_param(&it, AUD_P_CUTOFF, &v), "unset param reads as set");
    CHECK(aud_item_set_param(&it, AUD_P_ECHO, 120) && aud_item_get_param(&it, AUD_P_ECHO, &v) && v == 120, "overwrite");
    memset(&it, 0, sizeof(it));
    int ok = 0;
    for (int p = 0; p < AUD_P_COUNT; p++) {
        ok += aud_item_set_param(&it, p, 0);
    }
    CHECK(ok == AUD_ITEM_PARAMS, "an item took %d parameters, not %d", ok, AUD_ITEM_PARAMS);
    // Bad items are refused whole.
    h_init(32000, 2, 0);
    aud_item_t bad = { .kind = AUD_IT_NOTE, .a = 60, .b = 100, .v = 10, .nnotes = 9 };
    CHECK(aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &bad, 1, NULL) == AUD_ERR_ARG, "nnotes 9 accepted");
    bad.nnotes = 1, bad.pmask = 1u << 30;
    CHECK(aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &bad, 1, NULL) == AUD_ERR_ARG, "unknown param bit accepted");
}

TEST(test_fm)
{
    // depth 0 is the plain oscillator, bit for bit; depth > 0 changes the wave; an integer ratio keeps
    // the carrier's period; 1.05 does not repeat with it.
    for (int w = AUD_WAVE_SINE; w <= AUD_WAVE_TRI; w++) {
        aud_patch_t p = base_patch(w);
        uint64_t plain = render_note(&p, 60, NULL, 0, 200);
        aud_pv_t z[2] = { { AUD_P_FM_DEPTH, 0 }, { AUD_P_FM_RATIO, 5 * 65536 } };
        CHECK(render_note(&p, 60, z, 2, 200) == plain, "wave %d: depth 0 changed the output", w);
        aud_pv_t on[2] = { { AUD_P_FM_DEPTH, 65536 / 2 }, { AUD_P_FM_RATIO, 3 * 65536 } };
        CHECK(render_note(&p, 60, on, 2, 200) != plain, "wave %d: depth 0.5 changed nothing", w);
    }
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    aud_pv_t i2[2] = { { AUD_P_FM_DEPTH, 65536 / 4 }, { AUD_P_FM_RATIO, 2 * 65536 } };
    render_note(&p, 60, i2, 2, 400);
    double f = freq_of(4000, 12000);
    CHECK(fabs(f - 261.6) < 4, "ratio 2: carrier period lost (%.1f Hz)", f);
    // Period of the carrier at 32 kHz: 122.3 samples; compare two periods 20 carrier cycles apart.
    aud_pv_t i105[2] = { { AUD_P_FM_DEPTH, 65536 / 2 }, { AUD_P_FM_RATIO, (int32_t)(1.05 * 65536 + 0.5) } };
    render_note(&p, 60, i105, 2, 600);
    double per = 32000.0 / 261.6256, diff = 0, plain_diff = 0;
    for (int k = 0; k < 200; k++) {
        size_t a = 6000 + (size_t)k;
        diff += abs(pcm_l(a) - pcm_l(a + (size_t)llround(per * 7)));
    }
    render_note(&p, 60, NULL, 0, 600);
    for (int k = 0; k < 200; k++) {
        size_t a = 6000 + (size_t)k;
        plain_diff += abs(pcm_l(a) - pcm_l(a + (size_t)llround(per * 7)));
    }
    CHECK(diff > plain_diff * 4 + 1000, "ratio 1.05 repeats with the carrier (%.0f vs %.0f)", diff, plain_diff);
    // The modulator is also reachable per note and from NRPN.
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_cc(H.e, 0, 99, 1, 0), aud_cc(H.e, 0, 98, 12, 0), aud_cc(H.e, 0, 6, 50, 0);
    aud_cc(H.e, 0, 98, 11, 0), aud_cc(H.e, 0, 6, 0, 0), aud_cc(H.e, 0, 38, 99, 0);   // ratio 0.99: clamps to 1.05
    h_render(64);
    CHECK(H.e->chans[0].chan_abs[AUD_P_FM_DEPTH] == 65536 / 2, "NRPN 12 depth %d", H.e->chans[0].chan_abs[AUD_P_FM_DEPTH]);
    CHECK(H.e->chans[0].chan_abs[AUD_P_FM_RATIO] == (int32_t)(1.05 * 65536 + 0.5), "NRPN 11 ratio %d",
          H.e->chans[0].chan_abs[AUD_P_FM_RATIO]);
    // FM on noise is ignored without fuss.
    aud_patch_t n = base_patch(AUD_WAVE_NOISE);
    aud_pv_t fmn[2] = { { AUD_P_FM_DEPTH, 65536 / 2 }, { AUD_P_FM_RATIO, 3 * 65536 } };
    uint64_t nh = render_note(&n, 60, NULL, 0, 100);
    CHECK(render_note(&n, 60, fmn, 2, 100) == nh, "FM changed noise");
}

TEST(test_pwm_all_waves)
{
    // Pulse width reaches sine, saw and triangle (phase warp), not just the pulse; 0.5 is the plain wave;
    // noise ignores it.
    for (int w = AUD_WAVE_SINE; w <= AUD_WAVE_TRI; w++) {
        aud_patch_t p = base_patch(w);
        aud_pv_t half[1] = { { AUD_P_PW, 65536 / 2 } };
        aud_pv_t narrow[1] = { { AUD_P_PW, 65536 / 5 } };
        aud_pv_t wide[1] = { { AUD_P_PW, 65536 * 4 / 5 } };
        uint64_t plain = render_note(&p, 60, NULL, 0, 200);
        CHECK(render_note(&p, 60, half, 1, 200) == plain, "wave %d: pw 0.5 is not the plain wave", w);
        uint64_t n = render_note(&p, 60, narrow, 1, 200), d = render_note(&p, 60, wide, 1, 200);
        CHECK((n != plain && d != plain && n != d) || w == AUD_WAVE_PULSE, "wave %d: pulse width changed nothing", w);
        // The pitch is kept.
        render_note(&p, 60, narrow, 1, 400);
        double f = freq_of(4000, 12000);
        CHECK(fabs(f - 261.6) < 6, "wave %d: pw 0.2 moved the pitch to %.1f Hz", w, f);
    }
    aud_patch_t n = base_patch(AUD_WAVE_NOISE);
    aud_pv_t pw[1] = { { AUD_P_PW, 65536 / 5 } };
    CHECK(render_note(&n, 60, pw, 1, 100) == render_note(&n, 60, NULL, 0, 100), "pulse width changed noise");
}

TEST(test_fm_harmony)
{
    CHECK(aud_harmony_ratio(0) == 69905 && aud_harmony_ratio(15) == 6 * 65536, "harmony ends");
    for (int i = 1; i < AUD_HARMONY_STEPS; i++) {
        CHECK(aud_harmony_ratio(i) > aud_harmony_ratio(i - 1), "harmony step %d not rising", i);
    }
    CHECK(aud_fm_free_ratio(0) == (int32_t)(1.05 * 65536 + 0.5) && aud_fm_free_ratio(15) == 2 * 65536, "free steps ends");
    CHECK(aud_fm_snap(AUD_FM_HARMONY, 98000) == 98304 && aud_fm_snap(AUD_FM_FREE, 98000) == 98000, "snap");
    aud_patch_t d;
    aud_patch_default(&d);
    CHECK(d.p[AUD_P_FM_RATIO] == (int32_t)(1.05 * 65536 + 0.5) && d.p[AUD_P_FM_DEPTH] == 0 && d.fm_mode == AUD_FM_FREE,
          "FM defaults are the lowest values");
    // Harmony at ratio 1.51 renders as 3/2; free mode at 1.51 differs.
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    aud_pv_t a[2] = { { AUD_P_FM_DEPTH, 65536 / 2 }, { AUD_P_FM_RATIO, (int32_t)(1.51 * 65536) } };
    aud_pv_t b[2] = { { AUD_P_FM_DEPTH, 65536 / 2 }, { AUD_P_FM_RATIO, 98304 } };
    uint64_t free_h = render_note(&p, 60, a, 2, 200), exact = render_note(&p, 60, b, 2, 200);
    p.fm_mode = AUD_FM_HARMONY;
    CHECK(render_note(&p, 60, a, 2, 200) == exact && exact != free_h, "harmony does not snap to 3/2");
    CHECK(render_note(&p, 60, b, 2, 200) == exact, "harmony at an exact interval changed");
    // NRPN 19 switches a channel.
    h_init(32000, 1, 0);
    aud_patch_t q = base_patch(AUD_WAVE_SINE);
    aud_assign(H.e, 0, new_patch(&q));
    aud_cc(H.e, 0, 99, 1, 0), aud_cc(H.e, 0, 98, 19, 0), aud_cc(H.e, 0, 6, 0, 0), aud_cc(H.e, 0, 38, 1, 0);
    h_render(64);
    CHECK(H.e->chans[0].fm_mode_override == AUD_FM_HARMONY, "NRPN 19");
}

TEST(test_tilt_filter)
{
    aud_patch_t dry = base_patch(AUD_WAVE_SAW);
    uint64_t plain = render_note(&dry, 48, NULL, 0, 300);
    aud_patch_t t = dry;
    t.filter = AUD_FILTER_TILT;
    t.p[AUD_P_CUTOFF] = 65536 / 2;
    t.p[AUD_P_RES] = 65536 / 3;
    CHECK(render_note(&t, 48, NULL, 0, 300) == plain, "tilt 0 is not an exact bypass");
    aud_pv_t lp[1] = { { AUD_P_TILT, -65536 } }, hp[1] = { { AUD_P_TILT, 65536 } }, half[1] = { { AUD_P_TILT, -65536 / 2 } };
    double e_dry, e_lp, e_half, l_dry, l_hp, e_hp;
    // High energy: the first difference; low energy: a 64-sample average.
#define ENERGY(hi, lo) do { double a = 0, b = 0; for (size_t i = 4000; i < 9000; i++) { \
        double d = pcm_l(i) - pcm_l(i - 1); a += d * d; double m = 0; for (int k = 0; k < 64; k++) m += pcm_l(i - k); \
        m /= 64; b += m * m; } hi = a; lo = b; } while (0)
    render_note(&dry, 48, NULL, 0, 300);
    ENERGY(e_dry, l_dry);
    render_note(&t, 48, lp, 1, 300);
    { double l; ENERGY(e_lp, l); (void)l; }
    render_note(&t, 48, half, 1, 300);
    { double l; ENERGY(e_half, l); (void)l; }
    render_note(&t, 48, hp, 1, 300);
    ENERGY(e_hp, l_hp);
    CHECK(e_hp > 0, "tilt +1 is silent");
    CHECK(e_lp < e_dry * 0.5, "tilt -1 left the highs (%.3g vs %.3g)", e_lp, e_dry);
    CHECK(e_half < e_dry * 0.95 && e_half > e_lp, "tilt -0.5 is not between (%.3g)", e_half);
    CHECK(l_hp < l_dry * 0.25, "tilt +1 left the lows (%.3g vs %.3g)", l_hp, l_dry);
    // Sweeping through zero mid-note: no click.
    h_init(32000, 1, 0);
    aud_patch_t sn = base_patch(AUD_WAVE_SINE);
    sn.filter = AUD_FILTER_TILT;
    sn.p[AUD_P_CUTOFF] = 65536 / 2;
    aud_assign(H.e, 0, new_patch(&sn));
    uint32_t h = aud_note_on(H.e, 0, 69, 100, 0, lp, 1);
    aud_note_ramp(H.e, h, AUD_P_TILT, 65536, 300, 0);
    h_render_ms(400);
    CHECK(max_step(2000, H.frames) < 2500, "a tilt sweep clicked (%d)", max_step(2000, H.frames));
    // The channel's filter mode can be overridden (NRPN 7 = 2).
    h_init(32000, 1, 0);
    aud_patch_t off = base_patch(AUD_WAVE_SAW);
    aud_assign(H.e, 0, new_patch(&off));
    aud_cc(H.e, 0, 99, 1, 0), aud_cc(H.e, 0, 98, 7, 0), aud_cc(H.e, 0, 6, 2, 0);
    uint32_t a = aud_note_on(H.e, 0, 60, 100, 0, NULL, 0);
    h_render(64);
    CHECK(voice_of(a) && voice_of(a)->patch.filter == AUD_FILTER_TILT, "NRPN 7 filter mode");
}

TEST(test_fast_lfo)
{
    // Vibrato per sample: 2.6 semitones is +-16% of the frequency at any rate.
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.lfo_targets = AUD_LFO_PITCH;
    p.p[AUD_P_VIB_RATE] = 50 * 65536;
    p.p[AUD_P_VIB_DEPTH] = (int32_t)(2.6 * 65536);
    render_note(&p, 69, NULL, 0, 600);
    double lo, hi;
    period_range(2000, 18000, &lo, &hi);
    double base = 32000.0 / 440;
    CHECK(lo > base / 1.18 && lo < base / 1.13, "shortest period %.1f, wanted about %.1f", lo, base / 1.162);
    CHECK(hi > base * 1.13 && hi < base * 1.22, "longest period %.1f, wanted about %.1f", hi, base / 0.8606);
    // The ceiling: 500 Hz, per sample: a tremolo at 250 Hz really swings within its own cycle.
    aud_patch_t tr = base_patch(AUD_WAVE_SINE);
    tr.lfo_targets = AUD_LFO_AMP;
    tr.p[AUD_P_VIB_RATE] = 250 * 65536;
    tr.p[AUD_P_TREM] = AUD_ONE;
    tr.p[AUD_P_ATTACK] = 1;
    render_note(&tr, 100, NULL, 0, 200);
    int mx = 0, mn = 99999;
    for (size_t a = 3000; a < 3000 + 128 * 4; a += 12) {
        int w = wpeak(a, 12);
        mx = w > mx ? w : mx;
        mn = w < mn ? w : mn;
    }
    CHECK(mx > 5 * (mn + 1), "250 Hz tremolo swing %d to %d", mn, mx);
    // 500 Hz still behaves: bounded output, vibrato on.
    p.p[AUD_P_VIB_RATE] = 500 * 65536;
    render_note(&p, 69, NULL, 0, 200);
    CHECK(peak(2000, H.frames) > 1000 && peak(2000, H.frames) < 20000, "500 Hz LFO level %d", peak(2000, H.frames));
}

TEST(test_lfo_phase)
{
    // The LFO restarts at every note at lfo_phase: 0 and 180 degrees swing opposite ways.
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.lfo_targets = AUD_LFO_AMP;
    p.p[AUD_P_VIB_RATE] = 20 * 65536;
    p.p[AUD_P_TREM] = AUD_ONE;
    p.p[AUD_P_ATTACK] = 1;
    int rise[2];
    for (int k = 0; k < 2; k++) {
        aud_pv_t b[1] = { { AUD_P_LFO_PHASE, k * 180 * 65536 } };
        render_note(&p, 100, b, 1, 150);
        // 20 Hz: 1600 samples a cycle; the gain moves for the first 400 samples (sine to its extreme).
        rise[k] = wpeak(500, 24) - wpeak(100, 24);
    }
    CHECK(rise[0] < -500 && rise[1] > 500, "phase 0 changes by %d, phase 180 by %d", rise[0], rise[1]);
    // The same note twice starts the same way: the voice's old phase is not inherited.
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_note_on(H.e, 0, 100, 100, 0, NULL, 0);
    h_render_ms(137);
    aud_note_off(H.e, 0, 100, 0);
    h_render_ms(300);
    size_t second = H.frames;
    aud_note_on(H.e, 0, 100, 100, 0, NULL, 0);
    h_render_ms(100);
    int a = wpeak(500, 24) - wpeak(100, 24), b = (int)wpeak(second + 500, 24) - (int)wpeak(second + 100, 24);
    CHECK(abs(a - b) < 400, "second note started its LFO elsewhere (%d vs %d)", a, b);
}

TEST(test_bit_crusher)
{
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    uint64_t plain = render_note(&p, 57, NULL, 0, 200);
    aud_pv_t b16[1] = { { AUD_P_BITS, 16 } };
    CHECK(render_note(&p, 57, b16, 1, 200) == plain, "16 bit is not a passthrough");
    int want[3] = { 4, 8, 12 }, cap[3] = { 17, 257, 4097 }, got[3];
    for (int i = 0; i < 3; i++) {
        aud_pv_t b[1] = { { AUD_P_BITS, want[i] } };
        render_note(&p, 57, b, 1, 200);
        got[i] = distinct(3000, H.frames);
        CHECK(got[i] <= cap[i], "%d bit: %d distinct sample values (at most %d)", want[i], got[i], cap[i]);
    }
    CHECK(got[0] > 5 && got[0] < got[1] && got[1] < got[2], "levels do not grow with depth: %d %d %d", got[0], got[1], got[2]);
    // 24 is not a thing: it clamps to 16 (passthrough).
    CHECK(aud_param_clamp(AUD_P_BITS, 24) == 16, "24 bits");
    // The patch and the channel carry it too (NRPN 15).
    aud_patch_t c4 = p;
    c4.p[AUD_P_BITS] = 4;
    render_note(&c4, 57, NULL, 0, 200);
    CHECK(distinct(3000, H.frames) <= 17, "patch bits ignored");
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_cc(H.e, 0, 99, 1, 0), aud_cc(H.e, 0, 98, 15, 0), aud_cc(H.e, 0, 6, 8, 0);
    aud_note_on(H.e, 0, 57, 100, 0, NULL, 0);
    h_render_ms(200);
    CHECK(distinct(3000, H.frames) <= 257, "NRPN 15 ignored");
    // Quantised before the envelope: a release tail is the crushed wave fading, so it keeps many
    // different levels down to the end instead of collapsing onto a few and then to zero.
    aud_patch_t r = base_patch(AUD_WAVE_SINE);
    r.p[AUD_P_RELEASE] = 400;
    r.p[AUD_P_BITS] = 4;
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&r));
    aud_note_on(H.e, 0, 57, 100, 0, NULL, 0);
    h_render_ms(100);
    aud_note_off(H.e, 0, 57, 0);
    size_t off = H.frames;
    h_render_ms(500);
    int tail = distinct(off + 4000, off + 9000);
    CHECK(tail > 17, "release tail has only %d levels: crushed after the envelope?", tail);
    CHECK(peak(off + 11000, off + 12000) > 0 && peak(off + 13200, H.frames) == 0, "tail length %d %d",
          peak(off + 11000, off + 12000), peak(off + 13200, H.frames));
}

TEST(test_min_ramps_and_auto_length)
{
    // Zero attack and zero release still ramp: 1 ms, no step.
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.p[AUD_P_ATTACK] = 0;
    p.p[AUD_P_RELEASE] = 0;
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_note_on(H.e, 0, 81, 127, 0, NULL, 0);
    h_render_ms(50);
    aud_note_off(H.e, 0, 81, 0);
    size_t off = H.frames;
    h_render_ms(50);
    int steady = peak(800, 1200);
    CHECK(max_step(0, 200) < steady / 3, "attack clicked: step %d, peak %d", max_step(0, 200), steady);
    CHECK(wpeak(4, 4) < steady / 4, "no attack ramp (%d of %d)", wpeak(4, 4), steady);
    CHECK(max_step(off, off + 200) < steady / 3, "release clicked: step %d", max_step(off, off + 200));
    size_t z = off;
    while (z < H.frames && wpeak(z, 8) > 0) {
        z += 8;
    }
    CHECK(z - off >= 24 && z - off <= 64, "release took %zu samples (1 ms = 32)", z - off);
    // A timeline note shorter than attack + decay with sustain 0 is not cut by its own note-off.
    aud_patch_t d = base_patch(AUD_WAVE_SINE);
    d.p[AUD_P_ATTACK] = 5;
    d.p[AUD_P_DECAY] = 100;
    d.p[AUD_P_RELEASE] = 400;
    for (int sus = 0; sus < 2; sus++) {
        d.p[AUD_P_SUSTAIN] = sus ? AUD_ONE / 2 : 0;
        h_init(32000, 1, 0);
        aud_assign(H.e, 0, new_patch(&d));
        aud_item_t it = { .tick = 0, .kind = AUD_IT_NOTE, .a = 69, .b = 100, .v = 120 };    // 62.5 ms
        aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &it, 1, &(aud_edit_opts_t){ .at = 960 });
        h_render_ms(500 + 800);                 // the note starts at 500 ms
        const trace_ev_t *st = h_find(AUD_TRACE_START, 0, 69, 0);
        const trace_ev_t *rel = h_find(AUD_TRACE_RELEASE, 0, 69, 0);
        const trace_ev_t *end = h_find(AUD_TRACE_END, 0, 69, 0);
        CHECK(st && end, "sus %d: trace", sus);
        if (st && end && sus == 0) {
            double ms = (double)(end->sample - st->sample) * 1000 / 32000;
            CHECK(!rel, "sus 0: the engine's own note-off cut the decay");
            CHECK(ms > 100 && ms < 112, "sus 0: the note lasted %.0f ms (attack + decay is 105)", ms);
        } else if (st && rel && sus == 1) {
            double ms = (double)(rel->sample - st->sample) * 1000 / 32000;
            CHECK(ms > 58 && ms < 68, "sus 0.5: note-off after %.0f ms (length is 62.5)", ms);
        } else if (sus == 1) {
            CHECK(0, "sus 0.5: no release traced");
        }
    }
}

TEST(test_echo)
{
    // One repeat, same velocity, at the note's echo delay in ticks; the repeat is not echoed again.
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.p[AUD_P_RELEASE] = 20;
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_item_t it = { .tick = 0, .kind = AUD_IT_NOTE, .a = 60, .b = 90, .v = 120 };
    aud_item_set_param(&it, AUD_P_ECHO, 960);
    aud_edit_opts_t o = { .at = 960 };
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &it, 1, &o);
    h_render_ms(1500);
    CHECK(h_count(AUD_TRACE_START, 0, 60) == 2, "%d starts, want the note and one repeat", h_count(AUD_TRACE_START, 0, 60));
    const trace_ev_t *a = h_find(AUD_TRACE_START, 0, 60, 0), *b = h_find(AUD_TRACE_START, 0, 60, 1);
    CHECK(a && b && b->tick - a->tick == 960, "repeat %u ticks after", a && b ? b->tick - a->tick : 0);
    size_t s0 = a ? a->sample : 0, s1 = b ? b->sample : 0;
    int pa = wpeak(s0 + 100, 400), pb = wpeak(s1 + 100, 400);
    CHECK(pa > 500 && abs(pa - pb) <= pa / 50, "repeat level %d vs %d: not the same velocity", pb, pa);
    aud_stats_t st;
    aud_stats(H.e, &st);
    CHECK(st.tl_free == AUD_TL_NODES, "the repeat used timeline nodes (%u free)", st.tl_free);
    // The channel can carry the echo for every note on it (param layer), the item overriding.
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_param(H.e, 0, AUD_P_ECHO, 480, 0);
    aud_item_t n1 = { .tick = 0, .kind = AUD_IT_NOTE, .a = 62, .b = 90, .v = 120 };
    aud_item_t n2 = { .tick = 1920, .kind = AUD_IT_NOTE, .a = 64, .b = 90, .v = 120 };
    aud_item_set_param(&n2, AUD_P_ECHO, 0);
    aud_item_t two[2] = { n1, n2 };
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, two, 2, &o);
    h_render_ms(3000);
    CHECK(h_count(AUD_TRACE_START, 0, 62) == 2 && h_count(AUD_TRACE_START, 0, 64) == 1, "channel echo %d, item override %d",
          h_count(AUD_TRACE_START, 0, 62), h_count(AUD_TRACE_START, 0, 64));
    // Tempo-safe: the delay is in ticks, so a faster tempo brings the repeat sooner in time but not in ticks.
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_transport(H.e, 240 * AUD_ONE, 0, 0, AUD_QUANT_NOW);
    h_render(512);
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &it, 1, &(aud_edit_opts_t){ .at = 1920 });
    h_render_ms(2000);
    a = h_find(AUD_TRACE_START, 0, 60, 0), b = h_find(AUD_TRACE_START, 0, 60, 1);
    CHECK(a && b && b->tick - a->tick == 960 && (b->sample - a->sample) < 8100 && (b->sample - a->sample) > 7900,
          "at 240 BPM: %u ticks, %u samples", a && b ? b->tick - a->tick : 0, a && b ? b->sample - a->sample : 0);
}

TEST(test_echo_voices_stolen_first_and_dropped)
{
    h_init(32000, 1, 0);
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.p[AUD_P_RELEASE] = 2000;
    aud_patch_t quick = p;
    quick.p[AUD_P_RELEASE] = 10;
    aud_assign(H.e, 0, new_patch(&p));
    aud_assign(H.e, 1, new_patch(&quick));
    aud_assign(H.e, 2, new_patch(&p));
    uint32_t held[AUD_VOICES];
    int nheld = AUD_VOICES - 1;
    for (int i = 0; i < nheld; i++) {
        held[i] = aud_note_on(H.e, 0, 30 + i, 100, 0, NULL, 0);
    }
    aud_item_t it = { .tick = 0, .kind = AUD_IT_NOTE, .a = 90, .b = 100, .v = 600 };
    aud_item_set_param(&it, AUD_P_ECHO, 800);
    aud_edit(H.e, AUD_ED_INSERT, 1, 0, 0, &it, 1, &(aud_edit_opts_t){ .at = 960 });
    h_render_ms(1100);
    int echoes = 0, active = 0;
    for (int i = 0; i < AUD_VOICES; i++) {
        echoes += H.e->voices[i].echo && H.e->voices[i].env != ENV_OFF;
        active += H.e->voices[i].env != ENV_OFF;
    }
    CHECK(echoes == 1 && active == AUD_VOICES, "%d echo voices of %d", echoes, active);
    aud_stats_t st0;
    aud_stats(H.e, &st0);
    CHECK(st0.voices_stolen == 0, "the repeat stole a voice from the held notes");
    aud_note_on(H.e, 2, 100, 100, 0, NULL, 0);
    h_render(256);
    aud_stats_t st;
    aud_stats(H.e, &st);
    int alive = 0;
    for (int i = 0; i < nheld; i++) {
        alive += voice_of(held[i]) != NULL;
    }
    CHECK(alive == nheld && st.voices_stolen == 1, "%d of %d held notes alive, %u stolen: the repeat was not stolen first",
          alive, nheld, st.voices_stolen);
    int echoes_left = 0;
    for (int i = 0; i < AUD_VOICES; i++) {
        echoes_left += H.e->voices[i].echo && H.e->voices[i].env != ENV_OFF && !H.e->voices[i].pend;
    }
    CHECK(echoes_left == 0, "the repeat is still sounding");
    // More echoes scheduled than the engine holds: counted, not crashed.
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_item_t many[100];
    for (int i = 0; i < 100; i++) {
        many[i] = (aud_item_t){ .tick = (uint32_t)i, .kind = AUD_IT_NOTE, .a = (uint8_t)(40 + i % 40), .b = 50, .v = 2 };
        aud_item_set_param(&many[i], AUD_P_ECHO, 6000);
    }
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, many, 100, &(aud_edit_opts_t){ .at = 960 });
    h_render_ms(1500);
    aud_stats(H.e, &st);
    CHECK(st.echo_dropped == 100 - AUD_DEFERS, "echo_dropped %u, want %d", st.echo_dropped, 100 - AUD_DEFERS);
}

TEST(test_voice_reserve_and_steal_order)
{
    // Stealing happens inside the channel first; another channel's reserve is not touched.
    h_init(32000, 2, 0);
    aud_patch_t p = base_patch(AUD_WAVE_SAW);
    p.p[AUD_P_RELEASE] = 1000;
    aud_patch_t r = p;
    r.reserve = 4;
    aud_assign(H.e, 0, new_patch(&r));
    aud_assign(H.e, 1, new_patch(&p));
    aud_assign(H.e, 2, new_patch(&p));
    uint32_t keep[4];
    for (int i = 0; i < 4; i++) {
        keep[i] = aud_note_on(H.e, 0, 36 + i, 100, 0, NULL, 0);
        h_render(64);
    }
    uint32_t first1 = 0;
    for (int i = 0; i < AUD_VOICES - 4; i++) {
        uint32_t h = aud_note_on(H.e, 1, 50 + i % 20, 100, 0, NULL, 0);
        first1 = first1 ? first1 : h;
        h_render(64);
    }
    aud_stats_t st;
    aud_stats(H.e, &st);
    CHECK(st.voices_active == AUD_VOICES && st.voices_stolen == 0, "%u active, %u stolen", st.voices_active, st.voices_stolen);
    for (int i = 0; i < 10; i++) {            // channel 1 bursts on: it eats its own
        aud_note_on(H.e, 1, 80 + i, 100, 0, NULL, 0);
        h_render(64);
    }
    int alive = 0;
    for (int i = 0; i < 4; i++) {
        alive += voice_of(keep[i]) != NULL;
    }
    aud_stats(H.e, &st);
    CHECK(alive == 4 && st.voices_stolen == 10, "channel 0 lost %d notes to channel 1; %u stolen", 4 - alive, st.voices_stolen);
    CHECK(!voice_of(first1), "channel 1's oldest note survived its own burst");
    // A channel with nothing of its own takes from the channel above its reserve, not from the reserved one.
    for (int i = 0; i < 6; i++) {
        aud_note_on(H.e, 2, 100 + i, 100, 0, NULL, 0);
        h_render(64);
    }
    alive = 0;
    for (int i = 0; i < 4; i++) {
        alive += voice_of(keep[i]) != NULL;
    }
    CHECK(alive == 4, "the reserve of channel 0 was broken (%d of 4 left)", alive);
    // The patch field sticks (clamped).
    r.reserve = 200;
    int h2 = new_patch(&r);
    (void)h2;
    CHECK(H.e->cold->patches[H.e->handles[h2] & 0xFF].reserve == AUD_VOICES, "reserve clamp");
}

TEST(test_note_items_chord_arp_slide)
{
    // One item per step: the engine expands the chord, the arpeggio steps and the echo.
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.p[AUD_P_RELEASE] = 10;
    aud_patch_t mono = p;
    mono.voices = 1;
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_assign(H.e, 1, new_patch(&mono));
    aud_item_t ch = { .tick = 0, .kind = AUD_IT_NOTE, .a = 60, .b = 100, .v = 960, .nnotes = 3, .notes = { 64, 67 } };
    aud_edit_opts_t o = { .at = 960 };
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &ch, 1, &o);
    aud_edit(H.e, AUD_ED_INSERT, 1, 0, 0, &ch, 1, &o);
    h_render_ms(1500);
    aud_stats_t st;
    aud_stats(H.e, &st);
    CHECK(st.tl_free == AUD_TL_NODES, "items left over: %u free", st.tl_free);
    // Poly: 3 starts on the same tick. Mono: an arpeggio, one note per 320 ticks.
    CHECK(h_count(AUD_TRACE_START, 0, -1) == 3 && count_starts_between(960, 961, 0) == 3, "poly chord: %d starts",
          h_count(AUD_TRACE_START, 0, -1));
    CHECK(h_count(AUD_TRACE_START, 1, -1) == 3, "mono chord: %d starts", h_count(AUD_TRACE_START, 1, -1));
    const trace_ev_t *t1 = h_find(AUD_TRACE_START, 1, 64, 0), *t2 = h_find(AUD_TRACE_START, 1, 67, 0);
    CHECK(t1 && t2 && t1->tick == 960 + 320 && t2->tick == 960 + 640, "arp ticks %u %u", t1 ? t1->tick : 0, t2 ? t2->tick : 0);
    // An explicit arpeggio: step 240, cycling over 960 ticks: 60 64 67 60; it follows the tempo in time, not in ticks.
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_item_t arp = { .tick = 0, .kind = AUD_IT_NOTE, .a = 60, .b = 100, .v = 960, .nnotes = 3, .notes = { 64, 67 },
                       .step = 240, .flags = AUD_NOTES_ARP << AUD_ITEM_MODE_SHIFT };
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &arp, 1, &o);
    h_render_ms(500 + 100);
    aud_transport(H.e, 240 * AUD_ONE, 0, 0, AUD_QUANT_NOW);       // mid-arpeggio
    h_render_ms(1000);
    int notes[4] = { 60, 64, 67, 60 };
    for (int i = 0; i < 4; i++) {
        const trace_ev_t *t = NULL;
        int seen = 0;
        for (int k = 0; k < H.ntrace; k++) {
            if (H.trace[k].what == AUD_TRACE_START && H.trace[k].ch == 0) {
                if (seen++ == i) {
                    t = &H.trace[k];
                }
            }
        }
        CHECK(t && t->note == notes[i] && t->tick == 960 + 240 * (uint32_t)i, "arp step %d: note %d at tick %u", i,
              t ? t->note : -1, t ? t->tick : 0);
    }
    CHECK(h_count(AUD_TRACE_START, 0, -1) == 4, "arp played %d notes", h_count(AUD_TRACE_START, 0, -1));
    // Deleting the item's range ends its arpeggio.
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &arp, 1, &o);
    h_render_ms(500 + 100);
    aud_edit(H.e, AUD_ED_DELETE, 0, 960, 961, NULL, 0, &(aud_edit_opts_t){ .quant = AUD_QUANT_NOW });
    h_render_ms(1000);
    CHECK(h_count(AUD_TRACE_START, 0, -1) <= 2, "the deleted arpeggio played %d notes", h_count(AUD_TRACE_START, 0, -1));
    // A slide: one voice, gliding through the notes.
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_item_t sl = { .tick = 0, .kind = AUD_IT_NOTE, .a = 60, .b = 100, .v = 1920, .nnotes = 3, .notes = { 72, 72 },
                      .step = 480, .flags = AUD_NOTES_SLIDE << AUD_ITEM_MODE_SHIFT };
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &sl, 1, &o);
    h_render_ms(500 + 1000);
    CHECK(h_count(AUD_TRACE_START, 0, -1) == 1, "the slide started %d notes", h_count(AUD_TRACE_START, 0, -1));
    size_t s0 = 16000;                                     // the note starts at 500 ms
    double f0 = freq_of(s0 + 600, s0 + 4000), f1 = freq_of(s0 + 18000, s0 + 22000), fm = freq_of(s0 + 8800, s0 + 9800);
    CHECK(fabs(f0 - 261.6) < 8, "slide start %.1f Hz", f0);
    CHECK(fm > 275 && fm < 520, "slide middle %.1f Hz: not gliding", fm);
    CHECK(fabs(f1 - 523.3) < 14, "slide end %.1f Hz", f1);
}

TEST(test_item_params_applied)
{
    aud_patch_t p = base_patch(AUD_WAVE_SAW);
    h_init(32000, 2, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_item_t it = { .tick = 0, .kind = AUD_IT_NOTE, .a = 60, .b = 100, .v = 960 };
    aud_item_set_param(&it, AUD_P_PAN, -65536);
    aud_item_set_param(&it, AUD_P_CUTOFF, 65536 / 4);
    aud_item_set_param(&it, AUD_P_FM_DEPTH, 65536 / 2);
    aud_item_set_param(&it, AUD_P_TILT, 65536 / 2);
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &it, 1, &(aud_edit_opts_t){ .at = 960 });
    h_render_ms(600);
    aud_voice_t *v = NULL;
    for (int i = 0; i < AUD_VOICES; i++) {
        v = H.e->voices[i].env != ENV_OFF ? &H.e->voices[i] : v;
    }
    CHECK(v && (v->note_set & (1u << AUD_P_PAN)) && v->note_abs[AUD_P_PAN] == -65536, "pan from the item");
    CHECK(v && abs(v->note_abs[AUD_P_CUTOFF] - 65536 / 4) <= 2 && abs(v->note_abs[AUD_P_FM_DEPTH] - 65536 / 2) <= 2,
          "cutoff and fm_depth from the item");
    CHECK(v && abs(v->note_abs[AUD_P_TILT] - 65536 / 2) <= 2, "tilt from the item");
    // Sixteen steps of a bar with 4-note chords and echo use sixteen nodes.
    h_init(32000, 2, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_item_t bar[16];
    for (int i = 0; i < 16; i++) {
        bar[i] = (aud_item_t){ .tick = (uint32_t)i * 240, .kind = AUD_IT_NOTE, .a = 60, .b = 90, .v = 200, .nnotes = 4,
                               .notes = { 64, 67, 71 } };
        aud_item_set_param(&bar[i], AUD_P_ECHO, 240);
    }
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, bar, 16, &(aud_edit_opts_t){ .at = 3840 * 4 });
    h_render(512);
    aud_stats_t st;
    aud_stats(H.e, &st);
    CHECK(st.tl_free == AUD_TL_NODES - 16 && st.timeline_size == AUD_TL_NODES, "free %u of %u", st.tl_free, st.timeline_size);
}

TEST(test_live_edit_latency)
{
    // An update at quant now or tick lands within a block or so of the playhead and is atomic.
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.p[AUD_P_RELEASE] = 10;
    for (int q = 0; q < 2; q++) {
        h_init(32000, 1, 0);
        aud_assign(H.e, 0, new_patch(&p));
        aud_item_t it = { .tick = 0, .kind = AUD_IT_NOTE, .a = 60, .b = 100, .v = 60 };
        aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &it, 1, &(aud_edit_opts_t){ .at = 8000 });
        h_render_ms(500);
        uint32_t clock = aud_clock(H.e);
        aud_item_t rep = { .tick = 0, .kind = AUD_IT_NOTE, .a = 72, .b = 100, .v = 60 };
        int64_t at = aud_edit(H.e, AUD_ED_UPDATE, 0, 8000, 8001, &rep, 1,
                              &(aud_edit_opts_t){ .quant = q ? 1 : AUD_QUANT_NOW });
        CHECK(at >= (int64_t)clock && at <= (int64_t)clock + 24, "quant %d applies at +%lld ticks", q, (long long)(at - clock));
        h_render_ms(5000);
        CHECK(h_count(AUD_TRACE_START, 0, 72) == 1 && h_count(AUD_TRACE_START, 0, 60) == 0, "the update did not replace the note (%d, %d)",
              h_count(AUD_TRACE_START, 0, 72), h_count(AUD_TRACE_START, 0, 60));
    }
}

TEST(test_mute_and_level)
{
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_item_t it[2] = { { .tick = 0, .kind = AUD_IT_NOTE, .a = 69, .b = 100, .v = 960 },
                         { .tick = 1920, .kind = AUD_IT_NOTE, .a = 71, .b = 100, .v = 960 } };
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, it, 2, &(aud_edit_opts_t){ .at = 960 });
    h_render_ms(500 + 30);
    size_t on = H.frames;
    int full = wpeak(on - 400, 300);
    aud_mute(H.e, 0, true, 0);
    h_render_ms(300);
    CHECK(max_step(on, on + 400) < full / 4, "mute clicked (%d of %d)", max_step(on, on + 400), full);
    CHECK(wpeak(on + 400, 4000) == 0, "muted channel not silent (%d)", wpeak(on + 400, 4000));
    // The ramp takes a few ms, not one sample.
    CHECK(wpeak(on + 16, 16) > 0 || wpeak(on + 40, 16) > 0, "no ramp");
    h_render_ms(1500);                          // the second note starts and ends while muted
    CHECK(h_count(AUD_TRACE_START, 0, 71) == 1, "the timeline stopped while muted");
    aud_item_t it2 = { .tick = 0, .kind = AUD_IT_NOTE, .a = 74, .b = 100, .v = 1920 };
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &it2, 1, &(aud_edit_opts_t){ .at = (uint32_t)aud_clock(H.e) + 200 });
    h_render_ms(300);
    size_t um = H.frames;
    aud_mute(H.e, 0, false, 0);
    h_render_ms(300);
    int back = wpeak(um + 2000, 400);
    CHECK(back > full * 9 / 10, "unmute: %d of %d", back, full);
    // Level: gain is level squared, and it moves over a few ms.
    aud_level(H.e, 0, 65536 / 2, 0);
    size_t lv = H.frames;
    h_render_ms(100);
    int half = wpeak(lv + 1500, 300);
    CHECK(abs(half - full / 4) < full / 20, "level 0.5 gives %d of %d (want a quarter)", half, full);
    int w1 = wpeak(lv + 8, 40), w2 = wpeak(lv + 80, 40), w3 = wpeak(lv + 400, 40);
    CHECK(w1 > w3 && w2 >= w3, "the level change is not smoothed (%d %d %d)", w1, w2, w3);
    CHECK(max_step(lv, lv + 600) < full / 4, "level change clicked");
}

TEST(test_transport_freeze_reset_tempo)
{
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.p[AUD_P_RELEASE] = 30;
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_item_t it[4];
    for (int i = 0; i < 4; i++) {
        it[i] = (aud_item_t){ .tick = (uint32_t)i * 960, .kind = AUD_IT_NOTE, .a = (uint8_t)(60 + i), .b = 100, .v = 800 };
    }
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, it, 4, &(aud_edit_opts_t){ .at = 960 });
    h_render_ms(500 + 200);                     // the first note is sounding
    uint32_t c0 = aud_clock(H.e);
    CHECK(aud_transport_run(H.e, false), "post");
    h_render_ms(50);
    uint32_t c1 = aud_clock(H.e);
    h_render_ms(2000);
    CHECK(aud_clock(H.e) == c1 && c1 - c0 < 120, "the clock moved while frozen (%u -> %u -> %u)", c0, c1, aud_clock(H.e));
    int sounding = 0;
    for (int i = 0; i < AUD_VOICES; i++) {
        sounding += H.e->voices[i].env != ENV_OFF;
    }
    CHECK(sounding == 0, "%d notes sounding while frozen", sounding);
    CHECK(h_count(AUD_TRACE_START, 0, 61) == 0, "a note started while frozen");
    aud_stats_t st;
    aud_stats(H.e, &st);
    CHECK(!st.running, "stats say the transport runs");
    // An immediate note still works frozen (an audition), and an edit made frozen applies at once.
    uint32_t pre = aud_note_on(H.e, 0, 80, 100, 0, NULL, 0);
    aud_item_t extra = { .tick = 0, .kind = AUD_IT_NOTE, .a = 90, .b = 100, .v = 200 };
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &extra, 1, &(aud_edit_opts_t){ .at = c1 + 4000 });
    h_render_ms(100);
    aud_stats(H.e, &st);
    CHECK(voice_of(pre) != NULL && st.tl_free == AUD_TL_NODES - 4, "audition %d, free %u", voice_of(pre) != NULL, st.tl_free);
    aud_note_off_h(H.e, pre, 0);
    // Resume: carries on from the same tick; the released note does not return.
    aud_transport_run(H.e, true);
    h_render_ms(1200);
    const trace_ev_t *s61 = h_find(AUD_TRACE_START, 0, 61, 0);
    CHECK(s61 && s61->tick == 1920, "after resume the next note started at tick %u, want 1920", s61 ? s61->tick : 0);
    CHECK(h_count(AUD_TRACE_START, 0, 60) == 1, "the released note restarted");
    // Reset: the playhead goes to 0 (clock and timelines), frozen or not.
    aud_transport_run(H.e, false);
    h_render(256);
    aud_transport_stop(H.e);
    h_render(256);
    CHECK(aud_clock(H.e) == 0, "reset left the clock at %u", aud_clock(H.e));
    aud_stats(H.e, &st);
    CHECK(!st.running && st.tl_free == AUD_TL_NODES, "reset: running %u, free %u", st.running, st.tl_free);
    aud_transport_run(H.e, true);
    h_render_ms(100);
    CHECK(aud_clock(H.e) > 0, "the clock did not restart");
    // Tempo at quant now: applied within a block, and the clock stays continuous (no repeat, no jump).
    h_init(32000, 1, 0);
    H.block = 1;
    h_render(1000);
    uint32_t t0 = aud_clock(H.e);
    int64_t at = aud_transport(H.e, 180 * AUD_ONE, 0, 0, AUD_QUANT_NOW);
    CHECK(at >= t0 && at <= t0 + 24, "tempo applies at +%lld ticks", (long long)(at - t0));
    uint32_t last = t0;
    int jumps = 0;
    for (int i = 0; i < 3000; i++) {
        h_render(1);
        uint32_t c = aud_clock(H.e);
        jumps += c - last > 1;
        last = c;
    }
    CHECK(jumps == 0, "the clock jumped %d times at the tempo change", jumps);
    double ticks = (double)(last - t0), want = 3000.0 / (32000.0 * 60 / (180 * 960.0)) + 1;
    CHECK(fabs(ticks - want) < 28 + 16, "ticks %.0f over 3000 samples, expected about %.0f", ticks, want);
    H.block = 256;
}

TEST(test_configure_atomic)
{
    aud_patch_t a = base_patch(AUD_WAVE_SAW), b = base_patch(AUD_WAVE_PULSE);
    h_init(32000, 2, 0);
    for (int ch = 0; ch < 6; ch++) {
        aud_assign(H.e, ch, new_patch(&a));
    }
    for (int ch = 0; ch < 6; ch++) {
        aud_note_on(H.e, ch, 50 + ch, 100, 0, NULL, 0);
    }
    aud_cc(H.e, 2, 74, 10, 0);
    aud_item_t it = { .tick = 0, .kind = AUD_IT_NOTE, .a = 60, .b = 100, .v = 200 };
    aud_edit(H.e, AUD_ED_INSERT, 3, 0, 0, &it, 1, &(aud_edit_opts_t){ .at = 8000 });
    h_render_ms(100);
    uint32_t clock = aud_clock(H.e);
    uint8_t chans[6] = { 0, 1, 2, 3, 4, 5 };
    aud_patch_t defs[6];
    for (int i = 0; i < 6; i++) {
        defs[i] = b;
        defs[i].p[AUD_P_RELEASE] = 500;
    }
    CHECK(aud_configure(H.e, chans, defs, 6) == AUD_OK, "configure");
    h_render(256);                              // one block
    int swapped = 0;
    for (int ch = 0; ch < 6; ch++) {
        swapped += H.e->chans[ch].cfg_slot != AUD_NONE16;
    }
    CHECK(swapped == 6, "%d of 6 channels swapped in one block", swapped);
    CHECK(H.e->chans[2].chan_rel[AUD_P_CUTOFF] == 0, "controllers were not reset");
    h_render_ms(5);
    int killing = 0, alive = 0;
    for (int i = 0; i < AUD_VOICES; i++) {
        killing += H.e->voices[i].env == ENV_KILL;
        alive += H.e->voices[i].env == ENV_ATTACK || H.e->voices[i].env == ENV_DECAY || H.e->voices[i].env == ENV_SUSTAIN;
    }
    h_render_ms(5);
    int left = 0;
    for (int i = 0; i < AUD_VOICES; i++) {
        left += H.e->voices[i].env != ENV_OFF;
    }
    CHECK(alive == 0 && left == 0, "old voices did not fade out in 2 ms (%d alive, %d left, %d killing)", alive, left, killing);
    CHECK(aud_clock(H.e) > clock, "the clock stopped");
    h_render_ms(5000);
    CHECK(h_count(AUD_TRACE_START, 3, 60) == 1, "channel 3's pending item was lost");
    aud_voice_t *v = NULL;
    uint32_t n = aud_note_on(H.e, 4, 70, 100, 0, NULL, 0);
    h_render(64);
    v = voice_of(n);
    CHECK(v && v->wave == AUD_WAVE_PULSE, "a new note still plays the old wave");
    // Slots are recycled: a hundred patch switches never run out.
    int refused = 0;
    for (int k = 0; k < 100; k++) {
        refused += aud_configure(H.e, chans, k & 1 ? defs : defs, 6) != AUD_OK;
        h_render(256 * 3);
    }
    CHECK(refused == 0, "%d of 100 switches refused", refused);
    // An explicit assign wins over the configured patch afterwards.
    aud_assign(H.e, 1, new_patch(&a));
    h_render(256);
    n = aud_note_on(H.e, 1, 70, 100, 0, NULL, 0);
    h_render(64);
    CHECK(voice_of(n) && voice_of(n)->wave == AUD_WAVE_SAW, "aud_assign after configure ignored");
    CHECK(aud_configure(H.e, chans, defs, 0) == AUD_ERR_ARG && aud_configure(H.e, (uint8_t[]){ 1, 1 }, defs, 2) == AUD_ERR_ARG,
          "bad arguments");
}

TEST(test_pulse_width_ignored_off_pulse)
{
    // Pulse width now also shapes sine, saw and triangle (test_pwm_all_waves); noise still ignores it.
    aud_pv_t pw[1] = { { AUD_P_PW, 65536 / 10 } };
    {
        aud_patch_t p = base_patch(AUD_WAVE_NOISE);
        CHECK(render_note(&p, 60, pw, 1, 100) == render_note(&p, 60, NULL, 0, 100), "noise reacts to pulse width");
    }
    // Square = pulse at 50%: the default width; 5% and 95% are the edges.
    aud_patch_t p = base_patch(AUD_WAVE_PULSE);
    uint64_t sq = render_note(&p, 60, NULL, 0, 100);
    aud_pv_t half[1] = { { AUD_P_PW, 65536 / 2 } };
    CHECK(render_note(&p, 60, half, 1, 100) == sq, "default pulse is not 50%%");
    aud_pv_t edge[1] = { { AUD_P_PW, 0 } };
    CHECK(render_note(&p, 60, edge, 1, 100) != sq && peak(2000, H.frames) > 0, "pulse at the 5%% edge is silent");
}

// ---------------------------------------------------------------------------
// Pitch loudness compensation (aud_voice.c, "Pitch loudness")

static double db_of(uint32_t q16)
{
    return 20.0 * log10((double)q16 / 65536.0);
}

// Amplitude (Q15 units) of the sine at `hz` in the captured block [a, b): a one-bin DFT.
static double bin_amp(size_t a, size_t b, double hz)
{
    double re = 0, im = 0, w = 2 * M_PI * hz / (double)aud_rate(H.e);
    for (size_t i = a; i < b; i++) {
        re += pcm_l(i) * cos(w * (double)i);
        im += pcm_l(i) * sin(w * (double)i);
    }
    return 2.0 * sqrt(re * re + im * im) / (double)(b - a);
}

// A lone sine note at full velocity and volume, `ms` long; returns the steady peak.
static int comp_peak(int note, bool comp)
{
    h_init(48000, 1, 0);
    aud_set_pitch_comp(H.e, comp);
    aud_assign(H.e, 0, synth(AUD_WAVE_SINE, 5, 50));
    aud_note_on(H.e, 0, note, 127, 0, NULL, 0);
    h_render(24000);
    return peak(4800, 24000);
}

TEST(test_pitch_gain_curve)
{
    // The curve: reference C5 is 0 dB, the boost is capped at +9 dB, the highs go down, and it is
    // monotonic (never a louder note higher up).
    CHECK(fabs(db_of(aud_pitch_gain_q16(72 * 256))) < 0.05, "C5 %.2f dB", db_of(aud_pitch_gain_q16(72 * 256)));
    double prev = 99;
    for (int p = 0; p <= 127 * 256; p += 64) {
        double d = db_of(aud_pitch_gain_q16(p));
        CHECK(d <= 9.05 && d >= -10.05, "pitch %d: %.2f dB out of the +9 / -10 range", p, d);
        CHECK(d <= prev + 0.02, "pitch %d: %.2f dB after %.2f: not monotonic", p, d, prev);
        prev = d;
    }
    CHECK(fabs(db_of(aud_pitch_gain_q16(36 * 256)) - 9.0) < 0.1, "C2 %.2f dB", db_of(aud_pitch_gain_q16(36 * 256)));
    CHECK(fabs(db_of(aud_pitch_gain_q16(0)) - 9.0) < 0.1, "note 0 %.2f dB", db_of(aud_pitch_gain_q16(0)));
    CHECK(fabs(db_of(aud_pitch_gain_q16(120 * 256)) + 9.0) < 0.1, "note 120 %.2f dB", db_of(aud_pitch_gain_q16(120 * 256)));
    CHECK(fabs(db_of(aud_pitch_gain_q16(127 * 256)) + 10.0) < 0.1, "note 127 %.2f dB", db_of(aud_pitch_gain_q16(127 * 256)));
    // Halfway between two points it is halfway in dB.
    CHECK(fabs(db_of(aud_pitch_gain_q16(66 * 256)) - 1.5) < 0.1, "note 66 %.2f dB", db_of(aud_pitch_gain_q16(66 * 256)));
    // No harmonics from C2 up, full weight (0.6) at 16 Hz and below.
    CHECK(aud_bass_harm_q16(36 * 256) == 0 && aud_bass_harm_q16(60 * 256) == 0, "harmonics above C2");
    CHECK(aud_bass_harm_q16(12 * 256) == 65536 * 6 / 10 && aud_bass_harm_q16(0) == 65536 * 6 / 10, "harmonics at the bottom");
    CHECK(aud_bass_harm_q16(24 * 256) == 65536 * 3 / 10, "harmonics at C0.. (%u)", aud_bass_harm_q16(24 * 256));
}

TEST(test_pitch_comp_levels)
{
    // Off: the same peak whatever the pitch. On: C2 louder, C5 about the same, highs quieter, by the curve.
    int off24 = comp_peak(36, false), off72 = comp_peak(72, false), off108 = comp_peak(108, false);
    CHECK(abs(off24 - off72) < off72 / 20 && abs(off108 - off72) < off72 / 20, "off: %d %d %d", off24, off72, off108);
    int on36 = comp_peak(36, true), on72 = comp_peak(72, true), on108 = comp_peak(108, true), on120 = comp_peak(120, true);
    CHECK(abs(on72 - off72) < off72 / 20, "C5 changed: %d vs %d", on72, off72);
    CHECK(on36 > off72 * 2.6 && on36 < off72 * 2.95, "C2 should be +9 dB (x2.8): %d vs %d", on36, off72);
    CHECK(on108 < off72 * 0.5 && on108 > off72 * 0.38, "4.2 kHz should be -7 dB (x0.45): %d vs %d", on108, off72);
    CHECK(on120 < off72 * 0.4 && on120 > off72 * 0.3, "8.4 kHz should be -9 dB (x0.35): %d vs %d", on120, off72);
    // A lone voice at full velocity and volume never reaches full scale, even boosted (the cap's reason).
    CHECK(on36 < 32767, "C2 clipped: %d", on36);
}

TEST(test_bass_harmonics)
{
    // A sine at A0 (note 21, 27.5 Hz) is below what earbuds play: with compensation its 2nd and 3rd harmonics
    // are there, without it they are not, and the peak never clips.
    double hz = 440.0 / 16.0;
    h_init(48000, 1, 0);
    aud_set_pitch_comp(H.e, true);
    aud_assign(H.e, 0, synth(AUD_WAVE_SINE, 5, 50));
    aud_note_on(H.e, 0, 21, 127, 0, NULL, 0);
    h_render(96000);
    size_t a = 24000, b = 24000 + 48000;                  
    double f1 = bin_amp(a, b, hz), f2 = bin_amp(a, b, 2 * hz), f3 = bin_amp(a, b, 3 * hz);
    CHECK(f2 > f1 * 0.35 && f3 > f1 * 0.35, "harmonics %.0f %.0f vs fundamental %.0f", f2, f3, f1);
    CHECK(peak(a, b) < 32767, "clipped");
    h_init(48000, 1, 0);
    aud_set_pitch_comp(H.e, false);
    aud_assign(H.e, 0, synth(AUD_WAVE_SINE, 5, 50));
    aud_note_on(H.e, 0, 21, 127, 0, NULL, 0);
    h_render(96000);
    CHECK(bin_amp(a, b, 2 * hz) < bin_amp(a, b, hz) * 0.05, "harmonics without compensation");
}

// ---------------------------------------------------------------------------
// DAC auto-mute policy (core/aud_automute.h)

#include "../core/aud_automute.h"

static int s_mute_calls, s_mute_fail, s_mute_last;
static bool fake_mute(bool m)
{
    s_mute_calls++;
    s_mute_last = m;
    if (s_mute_fail > 0) {
        s_mute_fail--;
        return false;
    }
    return true;
}

TEST(test_automute_policy)
{
    aud_automute_t m;
    aud_automute_init(&m, 32000, 256, 6);               // 500 ms = 62 blocks, over the ring's 7
    CHECK(m.hold_blocks == 62, "hold %u", m.hold_blocks);
    s_mute_calls = s_mute_fail = 0;
    for (int i = 0; i < 62; i++) {
        aud_automute_block(&m, 0, fake_mute);
    }
    CHECK(s_mute_calls == 0 && !m.muted, "muted before the hold (%d calls)", s_mute_calls);
    aud_automute_block(&m, 0, fake_mute);
    CHECK(s_mute_calls == 1 && m.muted && s_mute_last == 1, "no mute after the hold");
    // Stray +-1 and +-2 LSB blocks (a decaying tail) while muted: no unmute, no further call. Before the fix
    // each one restarted the count and every audible-looking block unmuted.
    for (int i = 0; i < 1000; i++) {
        aud_automute_block(&m, i % 7 == 0 ? 2 : i % 3 == 0 ? 1 : 0, fake_mute);
    }
    CHECK(s_mute_calls == 1 && m.muted, "chatter: %d calls", s_mute_calls);
    // An audible block unmutes at once, one call, and a later silence needs the whole hold again.
    aud_automute_block(&m, 3, fake_mute);
    CHECK(s_mute_calls == 2 && !m.muted && s_mute_last == 0, "no unmute on an audible block");
    for (int i = 0; i < 62; i++) {
        aud_automute_block(&m, 1, fake_mute);           // tail blocks count as silence while unmuted too
    }
    CHECK(s_mute_calls == 2, "muted again too early");
    aud_automute_block(&m, 1, fake_mute);
    CHECK(s_mute_calls == 3 && m.muted, "no second mute");
    // A tail that keeps poking above the threshold every 40 blocks never reaches the hold: no mute cycling.
    aud_automute_init(&m, 32000, 256, 6);
    s_mute_calls = 0;
    for (int i = 0; i < 4000; i++) {
        aud_automute_block(&m, i % 40 == 0 ? 5 : 0, fake_mute);
    }
    CHECK(s_mute_calls == 0, "cycled %d times", s_mute_calls);
}

TEST(test_automute_i2c_errors)
{
    aud_automute_t m;
    aud_automute_init(&m, 32000, 256, 6);
    s_mute_calls = 0;
    s_mute_fail = 100;                                  // the bus is dead
    for (int i = 0; i < 400; i++) {
        aud_automute_block(&m, 0, fake_mute);
    }
    CHECK(!m.muted && s_mute_calls == AUD_AUTOMUTE_RETRIES, "retried %d times, not %d", s_mute_calls, AUD_AUTOMUTE_RETRIES);
    // Sound arrives: the unmute is still tried (the DAC may be half way through a failed fade) until it works.
    s_mute_calls = 0;
    s_mute_fail = 2;
    for (int i = 0; i < 5; i++) {
        aud_automute_block(&m, 9000, fake_mute);
    }
    CHECK(s_mute_calls == 3 && s_mute_last == 0 && m.failures == 0, "unmute retried %d times", s_mute_calls);
    // Muted for real, then the unmute fails once: it is asked again on the next block.
    aud_automute_init(&m, 32000, 256, 6);
    s_mute_fail = 0;
    for (int i = 0; i < 70; i++) {
        aud_automute_block(&m, 0, fake_mute);
    }
    CHECK(m.muted, "not muted");
    s_mute_calls = 0;
    s_mute_fail = 1;
    aud_automute_block(&m, 9000, fake_mute);
    CHECK(m.muted, "a failed unmute must not be believed");
    aud_automute_block(&m, 9000, fake_mute);
    CHECK(!m.muted && s_mute_calls == 2, "unmute retry: %d", s_mute_calls);
}

TEST(test_item_attack_is_applied)
{
    // A timeline note's own attack (microstep sends attack = decay = 1000 ms, sustain 0) must ramp the note in
    // over that time: it used to be timed with the patch's attack, so the note was a 1 ms attack and a 1 s
    // decay: half of the bar it should span.
    h_init(32000, 1, 0);
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.p[AUD_P_ATTACK] = 0;
    p.p[AUD_P_RELEASE] = 0;
    aud_assign(H.e, 0, new_patch(&p));
    aud_transport(H.e, 120 << 16, 960, 4, 0);
    aud_item_t it = { .tick = 0, .kind = AUD_IT_NOTE, .a = 69, .b = 100, .v = 240 };
    aud_item_set_param(&it, AUD_P_ATTACK, 1000);
    aud_item_set_param(&it, AUD_P_DECAY, 1000);
    aud_item_set_param(&it, AUD_P_SUSTAIN, 0);
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &it, 1, &(aud_edit_opts_t){ .at = 0 });
    aud_transport_run(H.e, true);
    h_render_ms(3000);
    const trace_ev_t *st = h_find(AUD_TRACE_START, 0, 69, 0), *end = h_find(AUD_TRACE_END, 0, 69, 0);
    CHECK(st && end, "trace");
    if (st && end) {
        double ms = (double)(end->sample - st->sample) * 1000 / 32000;
        CHECK(ms > 1990 && ms < 2020, "attack 1000 + decay 1000 lasted %.0f ms (a bar at 120 BPM is 2000)", ms);
    }
    int early = peak(0, 3200), mid = peak(14000, 18000);
    CHECK(early < mid / 4 && mid > 1000, "no slow attack: %d at 100 ms, %d at 500 ms", early, mid);
}

// ---------------------------------------------------------------------------
// Output damping, attack/decay balance, split notes

// Sum of (sample - previous)^2: how much edge there is.
static uint64_t edge_energy(size_t from)
{
    uint64_t s = 0;
    for (size_t i = from + 1; i < H.frames; i++) {
        int64_t d = pcm_l(i) - pcm_l(i - 1);
        s += (uint64_t)(d * d) >> 8;        // a step's total variation is the same through any low-pass: take the squares
    }
    return s;
}

// One note of `wave` at damping `level` (a patch value), edges of the left channel.
static uint64_t damped_edges(uint32_t level, int wave)
{
    aud_patch_t p = base_patch(wave);
    p.p[AUD_P_DAMPING] = (int32_t)level;
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    aud_note_on(H.e, 0, 69, 100, 0, NULL, 0);
    h_render_ms(300);
    return edge_energy(3200);
}

static int peak_after(size_t from)
{
    int pk = 0;
    for (size_t i = from; i < H.frames; i++) pk = abs(pcm_l(i)) > pk ? abs(pcm_l(i)) : pk;
    return pk;
}

TEST(test_damping)
{
    CHECK(aud_param_find("damping") == AUD_P_DAMPING && aud_param_clamp(AUD_P_DAMPING, 2 * 65536) == 65536 &&
              aud_param_clamp(AUD_P_DAMPING, -5) == 0 && aud_param_from_q16(AUD_P_DAMPING, 32768) == 32768,
          "damping range");
    aud_patch_t d;
    aud_patch_default(&d);
    CHECK(d.p[AUD_P_DAMPING] == 0, "damping defaults to 0");
    for (int w = AUD_WAVE_PULSE; w <= AUD_WAVE_SAW; w++) {
        uint64_t off = damped_edges(0, w), lo = damped_edges(8000, w), mid = damped_edges(32768, w),
                 hi = damped_edges(65536, w);
        CHECK(off > lo && lo > mid && mid > hi, "wave %d: edges %llu %llu %llu %llu do not fall with the level", w,
              (unsigned long long)off, (unsigned long long)lo, (unsigned long long)mid, (unsigned long long)hi);
    }
    // Off is a bit-exact bypass: the same as a patch that never heard of damping.
    uint64_t a = damped_edges(0, AUD_WAVE_SAW);
    h_init(32000, 1, 0);
    aud_patch_t p = base_patch(AUD_WAVE_SAW);
    aud_assign(H.e, 0, new_patch(&p));
    aud_note_on(H.e, 0, 69, 100, 0, NULL, 0);
    h_render_ms(300);
    CHECK(edge_energy(3200) == a, "damping 0 changes the sound");
    // Steps of 1/65536 give coefficients in range that never rise with the level.
    int32_t prev = 0;
    for (uint32_t l = 1; l <= 65536; l += 4096) {
        int32_t c = aud_damping_coef(l, 32000);
        CHECK(c > 0 && c < 65536 && (l == 1 || c <= prev), "coefficient %d at %u", c, l);
        prev = c;
    }
    CHECK(aud_damping_coef(0, 32000) == 0 && aud_damping_coef(1000000, 32000) == aud_damping_coef(65536, 32000), "ends");
    // A 500 Hz-ish corner at the top: a 4 kHz sine loses most of its level.
    aud_patch_t s = base_patch(AUD_WAVE_SINE);
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&s));
    aud_note_on(H.e, 0, 107, 100, 0, NULL, 0);     // ~3.9 kHz
    h_render_ms(100);
    int plain = peak_after(1600);
    s.p[AUD_P_DAMPING] = 65536;
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&s));
    aud_note_on(H.e, 0, 107, 100, 0, NULL, 0);
    h_render_ms(100);
    int dark = peak_after(1600);
    CHECK(dark * 4 < plain && plain > 1000, "full damping leaves %d of %d at 3.9 kHz", dark, plain);
}

TEST(test_damping_per_channel)
{
    // Channel 0 damped, channel 1 not, same patch: only channel 0 loses its high end.
    aud_patch_t s = base_patch(AUD_WAVE_SINE);
    for (int damp_ch = 0; damp_ch < 2; damp_ch++) {
        h_init(32000, 1, 0);
        int h = new_patch(&s);
        aud_assign(H.e, 0, h);
        aud_assign(H.e, 1, h);
        CHECK(aud_param(H.e, damp_ch, AUD_P_DAMPING, 65536, 0), "channel param");
        aud_note_on(H.e, damp_ch, 107, 100, 0, NULL, 0);
        h_render_ms(100);
        int dark = peak_after(1600);
        h_init(32000, 1, 0);
        h = new_patch(&s);
        aud_assign(H.e, 0, h);
        aud_assign(H.e, 1, h);
        aud_param(H.e, damp_ch, AUD_P_DAMPING, 65536, 0);
        aud_note_on(H.e, 1 - damp_ch, 107, 100, 0, NULL, 0);   // the other channel: no damping
        h_render_ms(100);
        int plain = peak_after(1600);
        CHECK(dark * 4 < plain && plain > 1000, "channel %d: damped %d, other channel %d", damp_ch, dark, plain);
    }
    // NRPN 20 is 1/1000 of full, and a note parameter overrides the channel's.
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&s));
    aud_cc(H.e, 0, 99, 1, 0), aud_cc(H.e, 0, 98, 20, 0), aud_cc(H.e, 0, 6, 1000 >> 7, 0), aud_cc(H.e, 0, 38, 1000 & 127, 0);
    aud_note_on(H.e, 0, 107, 100, 0, NULL, 0);
    h_render_ms(100);
    int by_nrpn = peak_after(1600);
    h_init(32000, 1, 0);
    s.p[AUD_P_DAMPING] = 65536;
    aud_assign(H.e, 0, new_patch(&s));
    aud_note_on(H.e, 0, 107, 100, 0, NULL, 0);
    h_render_ms(100);
    int by_patch = peak_after(1600);
    CHECK(abs(by_nrpn - by_patch) * 20 <= by_patch + 1, "NRPN 20 at 1000: %d, patch at full: %d", by_nrpn, by_patch);
}

TEST(test_balance)
{
    int32_t a = 100, d = 300;
    aud_balance(0, &a, &d);
    CHECK(a == 100 && d == 300, "balance 0 changes the pair");
    for (int b = -8; b <= 8; b++) {
        a = 100, d = 300;
        aud_balance(b, &a, &d);
        CHECK(a + d == 400, "balance %d: total %d", b, a + d);
        CHECK(a >= 0 && d >= 0, "balance %d: %d/%d", b, a, d);
    }
    a = 100, d = 300;
    aud_balance(-8, &a, &d);
    CHECK(a == 0 && d == 400, "-8: %d/%d", a, d);
    a = 100, d = 300;
    aud_balance(8, &a, &d);
    CHECK(a == 400 && d == 0, "+8: %d/%d", a, d);
    int32_t prev = 1000;
    for (int b = 8; b >= -8; b--) {
        a = 100, d = 300;
        aud_balance(b, &a, &d);
        CHECK(a <= prev, "attack not monotonic at %d", b);
        prev = a;
    }
    CHECK(aud_param_find("balance") == AUD_P_BALANCE && aud_param_clamp(AUD_P_BALANCE, 20) == 8 &&
              aud_param_clamp(AUD_P_BALANCE, -20) == -8 && aud_param_from_q16(AUD_P_BALANCE, -3 * 65536) == -3,
          "balance range");
    aud_item_t it = { 0 };
    int32_t v;
    CHECK(aud_item_set_param(&it, AUD_P_BALANCE, -5) && aud_item_get_param(&it, AUD_P_BALANCE, &v) && v == -5, "item balance %d", v);

    // Where the note peaks: a 200 ms attack + 200 ms decay, sustain 0, as a timeline note.
    int bal[3] = { -8, 0, 6 }, peak_at[3];
    for (int k = 0; k < 3; k++) {
        h_init(32000, 1, 0);
        aud_patch_t p = base_patch(AUD_WAVE_SINE);
        p.p[AUD_P_ATTACK] = 200;
        p.p[AUD_P_DECAY] = 200;
        p.p[AUD_P_SUSTAIN] = 0;
        p.p[AUD_P_RELEASE] = 10;
        aud_assign(H.e, 0, new_patch(&p));
        aud_item_t n = { .tick = 0, .kind = AUD_IT_NOTE, .a = 69, .b = 127, .v = 960 };
        aud_item_set_param(&n, AUD_P_BALANCE, bal[k]);
        aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &n, 1, NULL);
        h_render_ms(900);
        int best = 0;
        size_t at = 0;
        for (size_t i = 0; i + 32 < H.frames; i += 32) {
            int m = 0;
            for (size_t j = i; j < i + 32; j++) m = abs(pcm_l(j)) > m ? abs(pcm_l(j)) : m;
            if (m > best) best = m, at = i;
        }
        peak_at[k] = (int)(at * 1000 / 32000);
    }
    CHECK(peak_at[0] < 30, "-8: peak at %d ms", peak_at[0]);
    CHECK(peak_at[1] > 150 && peak_at[1] < 250, "0: peak at %d ms", peak_at[1]);
    CHECK(peak_at[2] > 280 && peak_at[2] < 380, "+6: peak at %d ms (attack 300)", peak_at[2]);
}

// The arpeggiator: a note cut into N equal notes within its length.
TEST(test_split_note)
{
    h_init(32000, 1, 0);
    aud_patch_t p = base_patch(AUD_WAVE_SINE);
    p.voices = 1;
    aud_assign(H.e, 0, new_patch(&p));
    aud_transport(H.e, 120 * 65536, 96, 4, 0);
    // one note, 384 ticks (one bar), 4 equal notes of 96
    aud_item_t it = { .tick = 0, .kind = AUD_IT_NOTE, .a = 60, .b = 100, .v = 384 };
    it.flags = 4 << AUD_ITEM_SPLIT_SHIFT;
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &it, 1, &(aud_edit_opts_t){ .at = 96 });
    // seven notes in 400 ticks, not a multiple: spacing within one tick of equal
    aud_item_t u = { .tick = 0, .kind = AUD_IT_NOTE, .a = 62, .b = 100, .v = 400, .nnotes = 2, .notes = { 66 } };
    u.flags = 7 << AUD_ITEM_SPLIT_SHIFT;
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &u, 1, &(aud_edit_opts_t){ .at = 96 + 384 });
    h_render_ms(6000);
    int n60 = h_count(AUD_TRACE_START, 0, 60), n62 = h_count(AUD_TRACE_START, 0, 62), n66 = h_count(AUD_TRACE_START, 0, 66);
    CHECK(n60 == 4, "split 4: %d notes started", n60);
    CHECK(n62 + n66 == 7 && n62 == 4 && n66 == 3, "split 7 over two notes: %d + %d", n62, n66);
    const trace_ev_t *a = h_find(AUD_TRACE_START, 0, 60, 0), *b = h_find(AUD_TRACE_START, 0, 60, 1);
    const trace_ev_t *z = h_find(AUD_TRACE_START, 0, 60, 3);
    if (a && b && z) {
        CHECK(b->tick - a->tick == 96 && z->tick - a->tick == 288, "starts at %u %u", b->tick - a->tick, z->tick - a->tick);
    }
    // the last of the split notes ends with the item
    const trace_ev_t *e3 = h_find(AUD_TRACE_RELEASE, 0, 60, 3);
    CHECK(e3 && a && e3->tick - a->tick <= 384, "last note ends at %u", e3 ? e3->tick - a->tick : 0);
    // split 0 and 1: one note as before
    h_init(32000, 1, 0);
    aud_assign(H.e, 0, new_patch(&p));
    it.flags = 1 << AUD_ITEM_SPLIT_SHIFT;
    aud_edit(H.e, AUD_ED_INSERT, 0, 0, 0, &it, 1, NULL);
    h_render_ms(3000);
    CHECK(h_count(AUD_TRACE_START, 0, 60) == 1, "split 1 retriggers");
}
