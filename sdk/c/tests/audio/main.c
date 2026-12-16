// What badge.h's audio wrappers send. Calls every wrapper once with fixed arguments;
// tests/mock-host.ts records the audio.* calls it receives and compares them with
// expected.txt (`bun tests/mock-host.ts audio.wasm --expect expected.txt`). Values are
// binary fractions (0.5, 0.25) so the JSON in expected.txt is exact. A failing check
// prints a line starting "audio-wrappers FAIL" and fails the app.
#include "badge.h"

static int failures;

#define CHECK(e)                                                                       \
    do {                                                                               \
        int32_t top_ = sos_top();                                                      \
        if (!(e)) {                                                                    \
            badge_print("audio-wrappers FAIL: " #e);                                   \
            failures++;                                                                \
        }                                                                              \
        if (sos_top() != top_) {                                                       \
            badge_print("audio-wrappers FAIL (stack changed): " #e);                   \
            failures++;                                                                \
        }                                                                              \
    } while (0)

void on_start(void)
{
    // Synths: the new fields and synth_set.
    audio_adsr env = {5, 80, 0.5f, 150};
    audio_filter flt = {.cutoff = 0.5f, .res = 0.25f, .mode = AUDIO_FILTER_TILT, .tilt = -0.5f, .key_track = 0.5f};
    audio_lfo lfo = {.rate = 5, .vibrato = 0.25f, .phase = 90};
    audio_fm fm = {2.5f, 0.5f};
    audio_synth_opts pad = {.wave = audio_wave_name(AUDIO_WAVE_SAW), .adsr = &env, .filter = &flt, .lfo = &lfo,
                            .fm = &fm, .reserve = 2, .bits = 8, .echo = 480, .volume = 0.5f};
    audio_synth_opts hat = {.wave = audio_wave_name(AUDIO_WAVE_NOISE), .noise = audio_noise_name(AUDIO_NOISE_METALLIC)};
    int pad_h = audio_synth_new(&pad);
    CHECK(pad_h > 0);
    CHECK(audio_synth_set(pad_h, &hat) == 0);
    CHECK(audio_assign(0, pad_h) == 0);

    // Live events.
    audio_param_value bundle[2] = {{AUDIO_PARAM_CUTOFF, 0.25f}, {AUDIO_PARAM_PAN, -0.5f}};
    int32_t n = audio_note_on_with(0, 60, 100, 0, bundle, 2);
    CHECK(n >= 0x40000000);
    int chord_notes[3] = {60, 64, 67};
    int32_t handles[3];
    CHECK(audio_chord(0, chord_notes, 3, 90, 0, 30, handles) == 3);
    CHECK(handles[0] == 0x40000001 && handles[1] == 0 && handles[2] == 0x40000003);
    CHECK(audio_chord_off(handles, 3, 250) == 0);
    CHECK(audio_note_off(n, 0) == 0);
    CHECK(audio_pressure(0, 0.5f, 0) == 0);
    CHECK(audio_note_pressure(n, 0.25f, 0) == 0);
    CHECK(audio_midi(0x90, 60, 100, 0) == 0);
    CHECK(audio_program(0, 2, pad_h) == 0);
    CHECK(audio_nrpn(0, AUDIO_NRPN_PULSE_WIDTH, 40) == 0);
    CHECK(audio_rpn(0, AUDIO_RPN_BEND_RANGE, 12) == 0);
    CHECK(audio_map_cc(0, 16, AUDIO_PARAM_VIBRATO_RATE, 0.5f, 12) == 0);
    CHECK(audio_pressure_target(0, AUDIO_PARAM_CUTOFF, 0.5f) == 0);
    CHECK(audio_mpe(1, 15) == 0);
    CHECK(audio_mpe_off() == 0);
    CHECK(audio_mute(1, 1, 0) == 0);
    CHECK(audio_level(1, 0.75f, 10) == 0);
    audio_channel_config cfg[2] = {{.channel = 0, .synth = {.wave = "saw"}}, {.channel = 1, .synth = {.wave = "square", .voices = 1}}};
    CHECK(audio_configure(cfg, 2) == 0);

    // The clock.
    CHECK(audio_transport_run(0) == 0);
    CHECK(audio_transport_run(1) == 0);
    CHECK(audio_transport_reset() == 0);
    CHECK(audio_tempo(150, AUDIO_QUANT_NOW) == 1920);
    audio_transport_opts to = {.bpm = 90, .ppqn = 480, .beats = 3, .quant = AUDIO_QUANT_BAR, .run = AUDIO_RUN_START, .reset = 1};
    CHECK(audio_transport_set(&to) == 1920);
    CHECK(audio_transport_stop() == 0);

    // Timelines.
    audio_param_value np[1] = {{AUDIO_PARAM_ECHO, 240}};
    audio_item bar[8];
    bar[0] = audio_item_note(0, 36, 110, 480);
    bar[0].id = 1;
    bar[1] = audio_item_param(960, AUDIO_PARAM_CUTOFF, 0.5f);
    bar[1].ref = 1;
    bar[2] = audio_item_chord(960, chord_notes, 3, 100, 960);
    bar[2].mode = AUDIO_MODE_ARP;
    bar[2].step = 240;
    bar[2].params = np;
    bar[2].n_params = 1;
    bar[3] = audio_item_cc(1920, AUDIO_CC_CUTOFF, 90);
    bar[4] = audio_item_bend(1920, 0.5f);
    bar[5] = audio_item_pressure(2400, 0.25f);
    bar[6] = audio_item_program(2880, 2);
    bar[7] = audio_item_note(3360, 72, 100, 240);
    bar[7].mode = AUDIO_MODE_SLIDE;
    bar[7].n_notes = 2;
    bar[7].notes[1] = 74;
    bar[7].step = 120;
    audio_edit_opts at_bar = {.at = 7680, .quant = AUDIO_QUANT_BAR};
    CHECK(audio_insert(0, bar, 8, &at_bar) == 3840);
    CHECK(audio_insert(1, bar, 1, NULL) == 7680);
    audio_edit_opts upd = {.quant = AUDIO_QUANT_BEAT, .trim = 1};
    CHECK(audio_update(0, 7680, 11520, bar, 2, &upd) == 11520);
    audio_edit_opts del = {.quant = 480};
    CHECK(audio_delete(0, 7680, 11520, &del) == 15360);
    audio_edit_opts stop = {.quant = AUDIO_QUANT_TICK, .kill = 1, .reset = 1};
    CHECK(audio_timeline_stop(2, &stop) >= 0);
    CHECK(audio_timeline_stop(-1, NULL) >= 0);

    // Songs.
    audio_song sg = audio_song_load("music/theme.mid");
    audio_song_opts so = {.loop = 1, .tempo = 0.5f, .ignore_song_tempo = 1, .quant = AUDIO_QUANT_BAR};
    CHECK(audio_song_start(sg, &so) >= 0);
    CHECK(audio_song_pause_at(sg, AUDIO_QUANT_BEAT) >= 0);
    CHECK(audio_song_stop_at(sg, AUDIO_QUANT_NOW) >= 0);

    // Recording.
    audio_record_opts ro = {.channels = 1, .priority = AUDIO_REC_PRIO_PLAYBACK, .limit_pct = 90, .ring_kb = 64, .replace = "05-"};
    CHECK(audio_record_start("05-SONG.wav", &ro) == 0);
    CHECK(audio_record_start("x.wav", NULL) == 0);
    audio_record_status_t rs;
    CHECK(audio_record_status(&rs) == 0);
    CHECK(rs.active == 1 && rs.reason == AUDIO_REC_NONE && rs.channels == 1 && rs.rate == 32000 && rs.bytes == 64000 && rs.ms == 1000);
    CHECK(rs.dropped_blocks == 2 && rs.stalls == 3 && rs.stall_ms == 40 && rs.ring_used == 25 && rs.card_used == 81);
    CHECK(audio_record_stop(&rs) == 0);
    CHECK(rs.active == 0 && rs.reason == AUDIO_REC_CARD_FULL && rs.bytes == 128000 && rs.card_used == 91);
    CHECK(audio_record_stop(NULL) == 0);

    // Stats carry the new fields.
    audio_stats_t st;
    CHECK(audio_stats(&st) == 0);
    CHECK(st.voices_stolen == 4 && st.timeline_size == 1024 && st.timeline_free == 1000 && st.clipped == 6);
    CHECK(st.transport_running == 1 && st.tl_rejected == 2 && st.echo_dropped == 5);

    if (failures) {
        badge_fail("audio-wrappers: a check failed");
    }
    badge_print("audio-wrappers ok");
    sys_exit();
}
