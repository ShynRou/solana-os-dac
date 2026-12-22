// End-to-end tests of the recording service (audio.c) on the host: the real mixer task, writer task, ring,
// file and card limit, over rec/fake_rt.c's threads, output port, SD card and slow or failing writes.
//
//   make -C components/audio/host rectest        (also rectest-tsan)

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "audio.h"
#include "esp_timer.h"
#include "fake_rt.h"

static int s_fail, s_pass;
static const char *s_test;
#define CHECK(cond, ...) do { \
    if (!(cond)) { s_fail++; printf("FAIL %s:%d %s: ", __FILE__, __LINE__, s_test); printf(__VA_ARGS__); printf("\n"); } \
    else { s_pass++; } \
} while (0)

#define BLOCK 256

static void wait_blocks(size_t n)
{
    size_t from = port_played_frames();
    while (port_played_frames() < from + n * BLOCK) {
        usleep(1000);
    }
}

// audio_record_stop does not wait for the writer: wait here until it has closed the file (status then frees the ring).
static int stop_wait(audio_record_status_t *out)
{
    audio_record_status_t tmp;
    int rc = audio_record_stop(out ? out : &tmp);
    for (int i = 0; i < 5000; i++) {
        audio_record_status_t s;
        audio_record_status(&s);
        if (!s.ring_bytes) {
            if (out) {
                *out = s;
            }
            break;
        }
        usleep(1000);
    }
    return rc;
}

static void reset(void)
{
    audio_release();
    free(g_played);
    g_played = NULL;
    g_played_frames = g_played_cap = 0;
    g_sd_total = 100ull << 20;
    g_sd_free = 80ull << 20;
    g_sd_state = BSP_SD_MOUNTED;
    g_write_delay_ms = g_write_fail = 0;
    g_psram_free = 8u << 20;
    g_port_us = 2000;
}

static void tone(void)
{
    CHECK(audio_test_tone(true) == AUD_OK, "tone");
}

typedef struct {
    uint8_t *d;
    size_t len;                 // data bytes after the header
    uint32_t riff, data_field, rate, ch;
    bool header_ok;
} wavfile_t;

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static wavfile_t load_wav(const char *path)
{
    wavfile_t w = { 0 };
    FILE *f = fopen(path, "rb");
    if (!f) {
        return w;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n);
    size_t got = fread(b, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n || n < 44) {
        free(b);
        return w;
    }
    w.header_ok = !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WAVEfmt ", 8) && !memcmp(b + 36, "data", 4) && b[20] == 1 && b[34] == 16;
    w.riff = rd32(b + 4);
    w.data_field = rd32(b + 40);
    w.ch = b[22];
    w.rate = rd32(b + 24);
    w.d = b + 44;
    w.len = (size_t)n - 44;
    return w;
}

// Where in what the mixer played does the file's data begin (a block boundary)? -1: nowhere.
static long find_start(const wavfile_t *w, int play_ch)
{
    size_t fb = (size_t)BLOCK * w->ch * 2;
    if (w->len < fb) {
        return -1;
    }
    for (size_t b = 0; b + 1 <= g_played_frames / BLOCK; b++) {
        const int16_t *src = g_played + b * BLOCK * (size_t)play_ch;
        if (w->ch == (uint32_t)play_ch) {
            if (!memcmp(src, w->d, fb)) {
                return (long)b;
            }
        } else if (w->ch == 1 && play_ch == 2) {
            const int16_t *got = (const int16_t *)(const void *)w->d;
            bool same = true;
            for (int i = 0; i < BLOCK && same; i++) {
                same = got[i] == (int16_t)(((int)src[2 * i] + (int)src[2 * i + 1]) >> 1);
            }
            if (same) {
                return (long)b;
            }
        }
    }
    return -1;
}

static bool wait_inactive(audio_record_status_t *st, int ms)
{
    for (int i = 0; i < ms; i++) {
        audio_record_status(st);
        if (!st->active) {
            return true;
        }
        usleep(1000);
    }
    return false;
}

static void test_basic_stereo(void)
{
    reset();
    const char *path = "/tmp/rec_basic.wav";
    unlink(path);
    tone();
    wait_blocks(5);
    audio_record_status_t st;
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start");
    audio_record_status(&st);
    CHECK(st.active && st.channels == 2 && st.rate == 32000, "active stereo 32 kHz");
    CHECK(audio_record_start(path, NULL) == AUD_ERR_STATE, "a second start while recording is refused");
    wait_blocks(300);
    CHECK(stop_wait(&st) == AUD_OK && !st.active && st.reason == AUD_REC_STOP_USER, "stop: reason user (%d)", st.reason);
    CHECK(stop_wait(&st) == AUD_OK, "stop again is harmless");
    audio_release();                                            // the mixer stops, so g_played holds still
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.ch == 2 && w.rate == 32000, "a valid stereo 32 kHz header");
    CHECK(w.len == st.bytes && w.data_field == w.len && w.riff == w.len + 36, "header sizes match the data (%zu bytes, data %u, riff %u)",
          w.len, w.data_field, w.riff);
    CHECK(w.len % (BLOCK * 4) == 0 && w.len >= 290 * BLOCK * 4, "whole blocks, about 300 of them (%zu)", w.len / (BLOCK * 4));
    long at = find_start(&w, 2);
    CHECK(at >= 0, "the file is the mixer's output");
    CHECK(at >= 0 && (size_t)at * BLOCK * 4 + w.len <= g_played_frames * 4 &&
          !memcmp(g_played + (size_t)at * BLOCK * 2, w.d, w.len), "every byte equals what the headphones got, no gaps (starts at block %ld)", at);
    CHECK(st.dropped_blocks == 0, "nothing dropped");
    free(w.d - 44);
}

static void test_mono(void)
{
    reset();
    const char *path = "/tmp/rec_mono.wav";
    unlink(path);
    tone();
    audio_record_opts_t o = { .channels = 1 };
    CHECK(audio_record_start(path, &o) == AUD_OK, "start mono");
    wait_blocks(120);
    audio_record_status_t st;
    stop_wait(&st);
    audio_release();
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.ch == 1 && w.riff == w.len + 36 && w.data_field == w.len, "mono header");
    CHECK(w.len % (BLOCK * 2) == 0 && w.len >= 110 * BLOCK * 2, "about 120 blocks of 512 bytes (%zu)", w.len / (BLOCK * 2));
    long at = find_start(&w, 2);
    CHECK(at >= 0, "the mono file is the average of what was played");
    free(w.d - 44);
}

static void test_recording_priority_stalls_but_keeps_everything(void)
{
    reset();
    const char *path = "/tmp/rec_prio_rec.wav";
    unlink(path);
    tone();
    g_write_delay_ms = 25;      // 8 KB per 25 ms is slower than the mixer makes it (2 ms per KB at this pace)
    audio_record_opts_t o = { .priority = AUDIO_REC_PRIO_RECORDING, .ring_kb = 16 };
    CHECK(audio_record_start(path, &o) == AUD_OK, "start");
    wait_blocks(400);
    audio_record_status_t st;
    stop_wait(&st);
    audio_release();
    wavfile_t w = load_wav(path);
    long at = find_start(&w, 2);
    CHECK(st.stalls > 0 && st.stall_ms > 0, "the mixer had to wait (%u stalls, %u ms)", st.stalls, st.stall_ms);
    CHECK(st.dropped_blocks == 0, "recording first drops nothing");
    CHECK(at >= 0 && !memcmp(g_played + (size_t)at * BLOCK * 2, w.d, w.len), "the file is complete and gap free (%zu blocks)", w.len / (BLOCK * 4));
    CHECK(w.len >= 390 * BLOCK * 4, "all of the 400 blocks are in it (%zu)", w.len / (BLOCK * 4));
    free(w.d - 44);
}

static void test_playback_priority_never_waits(void)
{
    reset();
    const char *path = "/tmp/rec_prio_play.wav";
    unlink(path);
    tone();
    g_write_delay_ms = 25;
    audio_record_opts_t o = { .priority = AUDIO_REC_PRIO_PLAYBACK, .ring_kb = 16 };
    CHECK(audio_record_start(path, &o) == AUD_OK, "start");
    size_t from = port_played_frames();
    wait_blocks(400);
    audio_record_status_t st;
    size_t played = (port_played_frames() - from) / BLOCK;
    stop_wait(&st);
    audio_release();
    wavfile_t w = load_wav(path);
    CHECK(st.stalls == 0 && st.stall_ms == 0, "playback first never waits");
    CHECK(st.dropped_blocks > 20, "blocks were left out of the file (%u)", st.dropped_blocks);
    // The file keeps the time of the music: every block is the played one or silence, in step, up to the end.
    size_t blocks = w.len / (BLOCK * 4);
    long at = -1;
    for (size_t b = 0; b + 1 < g_played_frames / BLOCK && at < 0; b++) {
        if (!memcmp(g_played + b * BLOCK * 2, w.d, BLOCK * 4)) {
            at = (long)b;
        }
    }
    size_t silent = 0;
    bool aligned = at >= 0;
    for (size_t i = 0; i < blocks && aligned; i++) {
        const uint8_t *fb = w.d + i * BLOCK * 4;
        const uint8_t *pb = (const uint8_t *)(g_played + ((size_t)at + i) * BLOCK * 2);
        bool zero = true;
        for (size_t k = 0; k < BLOCK * 4 && zero; k++) {
            zero = fb[k] == 0;
        }
        if (zero) {
            silent++;
        } else if (memcmp(fb, pb, BLOCK * 4)) {
            aligned = false;
        }
    }
    CHECK(aligned, "recorded blocks are in step with the music");
    CHECK(silent >= st.dropped_blocks - 2 && silent <= st.dropped_blocks + 2, "silent blocks %zu match dropped %u", silent, st.dropped_blocks);
    CHECK(blocks + 8 >= played && blocks <= played + 8, "the file is as long as the music: %zu of %zu blocks", blocks, played);
    free(w.d - 44);
}

static void test_small_paced_writes_keep_up(void)
{
    reset();
    const char *path = "/tmp/rec_paced.wav";
    unlink(path);
    tone();
    g_write_calls = g_write_max = 0;
    audio_record_opts_t o = { .priority = AUDIO_REC_PRIO_RECORDING };
    CHECK(audio_record_start(path, &o) == AUD_OK, "start");
    wait_blocks(300);
    audio_record_status_t st;
    stop_wait(&st);
    audio_release();
    wavfile_t w = load_wav(path);
    long at = find_start(&w, 2);
    CHECK(g_write_max <= 4096 && g_write_calls > (int)(w.len / 4096) - 4, "writes of at most 4 KB (largest %d B, %d calls for %zu KB)", g_write_max, g_write_calls, w.len / 1024);
    CHECK(st.stalls == 0 && st.dropped_blocks == 0 && st.ring_used_pct == 0, "the pacing kept up: no waits (%u), no gaps (%u)", st.stalls, st.dropped_blocks);
    CHECK(at >= 0 && !memcmp(g_played + (size_t)at * BLOCK * 2, w.d, w.len) && w.len >= 290 * BLOCK * 4, "and the file is complete (%zu blocks)", w.len / (BLOCK * 4));
    free(w.d - 44);
}

static void test_recording_uses_single_block_writes_and_puts_the_card_back(void)
{
    reset();
    const char *path = "/tmp/rec_single.wav";
    unlink(path);
    tone();
    g_single_on = 1;                                            // the card was in single-block mode already
    g_single_sets = 0;
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start");
    CHECK(g_single_on == 1 && g_single_sets == 1, "turned on for the recording (sets %d)", g_single_sets);
    wait_blocks(50);
    stop_wait(NULL);
    CHECK(g_single_on == 1 && g_single_sets == 2, "and put back to how it was (%d)", g_single_on);
    g_single_on = 0;
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start again");
    CHECK(g_single_on == 1, "on");
    wait_blocks(50);
    stop_wait(NULL);
    CHECK(g_single_on == 0, "off again after the recording");
    audio_release();
}

static void test_card_limit(void)
{
    reset();
    const char *path = "/tmp/rec_full.wav";
    unlink(path);
    tone();
    g_sd_total = 20ull << 20;
    g_sd_free = 1ull << 20;                                     // 95 % used already
    CHECK(audio_record_start(path, NULL) == AUD_ERR_CARDFULL, "no start on a card that is over the limit");
    CHECK(access(path, F_OK) != 0, "and no file made");
    g_sd_free = (uint64_t)(4.5 * (1 << 20));                    // 77.5 % used: 90 % comes after 2.5 MB
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start at 77 %%");
    audio_record_status_t st;
    bool stopped = wait_inactive(&st, 15000);
    CHECK(stopped && st.reason == AUD_REC_STOP_CARD_FULL, "stopped by itself, card full (reason %d)", st.reason);
    CHECK(st.card_used_pct >= 90, "the status shows the card at %u %%", st.card_used_pct);
    stop_wait(&st);
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.len == w.data_field && w.riff == w.len + 36 && w.len > 2u << 20 && g_sd_free > 0,
          "a valid file of %zu KB; the card was not run full (free %llu KB)", w.len / 1024, (unsigned long long)(g_sd_free / 1024));
    free(w.d - 44);
    g_sd_free = 5ull << 20;                                     // 75 % used, a stricter limit of 70
    audio_record_opts_t o = { .limit_pct = 70 };
    CHECK(audio_record_start(path, &o) == AUD_ERR_CARDFULL, "a limit of 70 %% refuses a card at 75 %%");
    g_sd_state = BSP_SD_NO_CARD;
    CHECK(audio_record_start(path, NULL) == AUD_ERR_IO, "no card is an I/O error");
}

static void test_write_error(void)
{
    reset();
    const char *path = "/tmp/rec_err.wav";
    unlink(path);
    tone();
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start");
    wait_blocks(60);
    g_write_fail = 1;
    audio_record_status_t st;
    bool stopped = wait_inactive(&st, 5000);
    CHECK(stopped && st.reason == AUD_REC_STOP_IO_ERROR, "a failed write ends it (reason %d)", st.reason);
    stop_wait(&st);
    g_write_fail = 0;
    CHECK(audio_record_start(path, NULL) == AUD_OK, "a new recording can start afterwards");
    wait_blocks(40);
    stop_wait(&st);
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.len > 0, "and it is a good file");
    free(w.d - 44);
}

static void test_stalled_card_gives_up(void)
{
    reset();
    const char *path = "/tmp/rec_stall.wav";
    unlink(path);
    tone();
    g_write_delay_ms = 1800;                                    // longer than AUDIO_REC_STALL_MS
    audio_record_opts_t o = { .ring_kb = 16 };
    CHECK(audio_record_start(path, &o) == AUD_OK, "start");
    audio_record_status_t st;
    bool stopped = wait_inactive(&st, 15000);
    CHECK(stopped && st.reason == AUD_REC_STOP_STALLED, "gave up on a card that took no data (reason %d)", st.reason);
    size_t before = port_played_frames();
    usleep(100 * 1000);
    CHECK(port_played_frames() > before, "and the sound plays on");
    g_write_delay_ms = 0;
    stop_wait(&st);
}

static void test_release_finishes_the_file(void)
{
    reset();
    const char *path = "/tmp/rec_release.wav";
    unlink(path);
    tone();
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start");
    wait_blocks(150);
    audio_release();                                            // the app ends while recording
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.len > 100 * BLOCK * 4 && w.data_field == w.len && w.riff == w.len + 36, "the file is closed with its sizes (%zu blocks)", w.len / (BLOCK * 4));
    audio_record_status_t st;
    audio_record_status(&st);
    CHECK(!st.active, "not active");
    free(w.d - 44);
}

static void test_header_patched_while_recording(void)
{
    reset();
    const char *path = "/tmp/rec_patch.wav";
    unlink(path);
    tone();
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start");
    wait_blocks(10);
    wavfile_t w0 = load_wav(path);
    CHECK(w0.header_ok && w0.data_field == 0, "the header starts with a size of 0");
    free(w0.d - 44);
    g_port_us = 6000;                                           // 4.5 s: past the first patch
    wait_blocks(750);
    wavfile_t w = load_wav(path);                               // as a crash would leave it
    CHECK(w.header_ok && w.data_field > 0 && w.riff == w.data_field + 36 && w.data_field <= w.len,
          "mid-recording the header has been brought up to date (data %u of %zu)", w.data_field, w.len);
    free(w.d - 44);
    audio_record_status_t st;
    stop_wait(&st);
}

static void test_no_memory(void)
{
    reset();
    tone();
    g_psram_free = 512u << 10;                                  // only the OS's reserve
    CHECK(audio_record_start("/tmp/rec_nomem.wav", NULL) == AUD_ERR_NOMEM, "no PSRAM beyond the reserve: no recording");
    g_psram_free = 512u << 10 | (200u << 10);                   // 200 KB over the reserve: a shorter ring
    audio_record_status_t st;
    CHECK(audio_record_start("/tmp/rec_nomem.wav", NULL) == AUD_OK, "a shorter ring is taken");
    audio_record_status(&st);
    CHECK(st.ring_bytes > 0 && st.ring_bytes <= 128u << 10, "ring of %u KB", st.ring_bytes / 1024);
    stop_wait(&st);
    CHECK(audio_record_start(NULL, NULL) == AUD_ERR_ARG && audio_record_start("/tmp/x", &(audio_record_opts_t){ .channels = 3 }) == AUD_ERR_ARG,
          "bad arguments");
}

static void test_ring_absorbs_a_slow_card_and_the_writer_is_boosted(void)
{
    reset();
    const char *path = "/tmp/rec_boost.wav";
    unlink(path);
    tone();
    // The card takes 4 KB per 15 ms (273 KB/s, 164 KB/s while the writer is pacing itself under half a ring), the mixer makes 512 KB/s here: the ring fills past three quarters, but 256 KB hold
    // the 400 blocks (400 KB) with some room, so neither mode has to give anything up.
    g_write_delay_ms = 15;
    g_prio_sets = 0;
    g_prio_now = -1;
    audio_record_opts_t o = { .priority = AUDIO_REC_PRIO_RECORDING, .ring_kb = 256 };
    CHECK(audio_record_start(path, &o) == AUD_OK, "start");
    wait_blocks(400);
    int boosted_to = g_prio_now;
    int sets = g_prio_sets;
    audio_record_status_t st;
    stop_wait(&st);
    audio_release();
    wavfile_t w = load_wav(path);
    long at = find_start(&w, 2);
    CHECK(sets > 0 && boosted_to == 4, "the writer was lifted when the ring passed three quarters (%d priority changes, now %d)", sets, boosted_to);
    CHECK(st.stalls == 0 && st.dropped_blocks == 0, "the ring took it: no waiting (%u), no gaps (%u)", st.stalls, st.dropped_blocks);
    CHECK(at >= 0 && !memcmp(g_played + (size_t)at * BLOCK * 2, w.d, w.len) && w.len >= 390 * BLOCK * 4, "and the file is complete (%zu blocks)", w.len / (BLOCK * 4));
    free(w.d - 44);
}

static void test_stop_does_not_wait_for_the_card(void)
{
    reset();
    const char *path = "/tmp/rec_stopfast.wav";
    unlink(path);
    tone();
    g_write_delay_ms = 100;                                     // the card is slow: a backlog builds up
    audio_record_opts_t o = { .priority = AUDIO_REC_PRIO_PLAYBACK, .ring_kb = 256 };
    CHECK(audio_record_start(path, &o) == AUD_OK, "start");
    wait_blocks(200);
    audio_record_status_t st;
    audio_record_status(&st);
    int64_t t0 = esp_timer_get_time();
    int rc = audio_record_stop(&st);
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    CHECK(rc == AUD_OK && !st.active, "stopped");
    CHECK(ms < 50, "stop returned in %lld ms with the ring still to write (a callback may not wait for the card)", (long long)ms);
    g_write_delay_ms = 0;
    audio_record_status_t fin;
    stop_wait(&fin);
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.data_field == w.len && w.len > 0, "and the file is closed whole afterwards (%zu blocks)", w.len / (BLOCK * 4));
    free(w.d - 44);
}

#define RUN(t) do { s_test = #t; t(); } while (0)

int main(void)
{
    audio_boot();
    CHECK(audio_available(), "available");
    CHECK(audio_init(32000, 2) == AUD_OK, "init");
    RUN(test_basic_stereo);
    RUN(test_mono);
    RUN(test_recording_priority_stalls_but_keeps_everything);
    RUN(test_playback_priority_never_waits);
    RUN(test_ring_absorbs_a_slow_card_and_the_writer_is_boosted);
    RUN(test_stop_does_not_wait_for_the_card);
    RUN(test_small_paced_writes_keep_up);
    RUN(test_recording_uses_single_block_writes_and_puts_the_card_back);
    RUN(test_card_limit);
    RUN(test_write_error);
    RUN(test_stalled_card_gives_up);
    RUN(test_release_finishes_the_file);
    RUN(test_header_patched_while_recording);
    RUN(test_no_memory);
    reset();
    printf("recording: %d checks passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
