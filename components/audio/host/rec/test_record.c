// End-to-end tests of the recording service (audio.c) on the host: the real mixer task, clip, writer task,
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
// Free PSRAM at which a clip is 5 s: the OS reserve (512 KB), the headroom (1024 KB) and 5 s of stereo (640 000 B) plus change.
#define SMALL_PSRAM ((512u + 1024u) * 1024u + 700000u)

static void wait_blocks(size_t n)
{
    size_t from = port_played_frames();
    while (port_played_frames() < from + n * BLOCK) {
        usleep(1000);
    }
}

// audio_record_stop does not wait for the save: wait here until the writer has closed the file (status then frees the clip).
static int stop_wait(audio_record_status_t *out)
{
    audio_record_status_t tmp;
    int rc = audio_record_stop(out ? out : &tmp);
    for (int i = 0; i < 20000; i++) {
        audio_record_status_t s;
        audio_record_status(&s);
        if (!s.active && !s.saving) {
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
    g_psram_free = SMALL_PSRAM;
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
    CHECK(st.active && !st.saving && st.channels == 2 && st.rate == 32000, "active stereo 32 kHz");
    CHECK(st.max_ms == 5000, "the clip is 5 s: 700 KB over reserve and headroom (%u ms)", st.max_ms);
    CHECK(audio_record_start(path, NULL) == AUD_ERR_STATE, "a second start while recording is refused");
    wait_blocks(300);
    audio_record_status(&st);
    CHECK(st.active && st.bytes >= 290 * BLOCK * 4 && st.clip_used_pct > 40 && st.clip_used_pct < 60, "clip filling (%u B, %u %%)", st.bytes, st.clip_used_pct);
    g_write_delay_ms = 20;
    CHECK(stop_wait(NULL) == AUD_OK, "stop");
    CHECK(stop_wait(&st) == AUD_OK, "stop again is harmless");
    CHECK(!st.active && !st.saving && st.reason == AUD_REC_STOP_USER && st.saved_pct == 100, "saved, reason user (%d)", st.reason);
    g_write_delay_ms = 0;
    audio_release();
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.ch == 2 && w.rate == 32000, "a valid stereo 32 kHz header");
    CHECK(w.len == st.bytes && w.data_field == w.len && w.riff == w.len + 36, "header sizes match the data (%zu bytes, data %u, riff %u)",
          w.len, w.data_field, w.riff);
    CHECK(w.len % (BLOCK * 4) == 0 && w.len >= 290 * BLOCK * 4, "whole blocks, about 300 of them (%zu)", w.len / (BLOCK * 4));
    long at = find_start(&w, 2);
    CHECK(at >= 0, "the file is the mixer's output");
    CHECK(at >= 0 && (size_t)at * BLOCK * 4 + w.len <= g_played_frames * 4 &&
          !memcmp(g_played + (size_t)at * BLOCK * 2, w.d, w.len), "every byte equals what the headphones got, no gaps (starts at block %ld)", at);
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
    audio_record_status(&st);
    CHECK(st.max_ms == 10000, "mono doubles the length (%u ms)", st.max_ms);
    stop_wait(&st);
    audio_release();
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.ch == 1 && w.riff == w.len + 36 && w.data_field == w.len, "mono header");
    CHECK(w.len % (BLOCK * 2) == 0 && w.len >= 110 * BLOCK * 2, "about 120 blocks of 512 bytes (%zu)", w.len / (BLOCK * 2));
    long at = find_start(&w, 2);
    CHECK(at >= 0, "the mono file is the average of what was played");
    free(w.d - 44);
}

static void test_clip_full_ends_and_saves(void)
{
    reset();
    const char *path = "/tmp/rec_full_clip.wav";
    unlink(path);
    tone();
    audio_record_status_t st;
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start");
    bool ended = wait_inactive(&st, 15000);
    CHECK(ended && st.reason == AUD_REC_STOP_CLIP_FULL, "the clip filled and the recording ended by itself (reason %d)", st.reason);
    stop_wait(&st);
    CHECK(st.reason == AUD_REC_STOP_CLIP_FULL && st.ms >= 4990 && st.ms <= 5000, "5 s recorded (%u ms)", st.ms);
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.len == st.bytes && w.len == 625u * BLOCK * 4 && w.data_field == w.len, "the file holds the whole clip (%zu B)", w.len);
    free(w.d - 44);
    CHECK(audio_record_start(path, NULL) == AUD_OK, "a new recording can start afterwards");
    stop_wait(&st);
}

static void test_length_follows_free_ram(void)
{
    reset();
    tone();
    audio_record_status_t st;
    const char *path = "/tmp/rec_len.wav";
    struct { size_t extra; uint32_t ms; } t[] = { { 639999, 0 }, { 640000, 5000 }, { 1279999, 5000 }, { 1280000, 10000 }, { 3 << 20, 20000 } };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        g_psram_free = (512u + 1024u) * 1024u + t[i].extra;
        int rc = audio_record_start(path, NULL);
        if (!t[i].ms) {
            CHECK(rc == AUD_ERR_NOMEM, "under 5 s of room: no recording (%d)", rc);
            continue;
        }
        CHECK(rc == AUD_OK, "start with %zu B over the headroom", t[i].extra);
        audio_record_status(&st);
        CHECK(st.max_ms == t[i].ms, "%zu B over: %u ms (want %u)", t[i].extra, st.max_ms, t[i].ms);
        stop_wait(&st);
    }
    g_psram_free = 64u << 20;
    audio_record_opts_t o = { .max_ms = 12000 };
    CHECK(audio_record_start(path, &o) == AUD_OK, "start with a max");
    audio_record_status(&st);
    CHECK(st.max_ms == 10000, "the app's max is rounded to 5 s steps (%u)", st.max_ms);
    stop_wait(&st);
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start with plenty of RAM");
    audio_record_status(&st);
    CHECK(st.max_ms == 300000, "the longest clip is the Kconfig cap (%u)", st.max_ms);
    stop_wait(&st);
    CHECK(audio_record_start(NULL, NULL) == AUD_ERR_ARG && audio_record_start("/tmp/x", &(audio_record_opts_t){ .channels = 3 }) == AUD_ERR_ARG &&
          audio_record_start("/tmp/x", &(audio_record_opts_t){ .max_ms = 1000 }) == AUD_ERR_ARG, "bad arguments");
}

static void test_stop_does_not_wait_for_the_card(void)
{
    reset();
    const char *path = "/tmp/rec_stopfast.wav";
    unlink(path);
    tone();
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start");
    wait_blocks(300);
    g_write_delay_ms = 60;
    audio_record_status_t st;
    int64_t t0 = esp_timer_get_time();
    int rc = audio_record_stop(&st);
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    CHECK(rc == AUD_OK && !st.active, "stopped");
    CHECK(ms < 50, "stop returned in %lld ms (a callback may not wait for the card)", (long long)ms);
    audio_record_status(&st);
    CHECK(st.saving && !st.active, "saving in the background");
    CHECK(audio_record_start(path, NULL) == AUD_ERR_STATE, "no new recording while saving");
    bool progressed = false;
    for (int i = 0; i < 20000; i++) {
        audio_record_status(&st);
        progressed = progressed || (st.saving && st.saved_pct > 0 && st.saved_pct < 100);
        if (!st.saving) {
            break;
        }
        usleep(1000);
    }
    CHECK(progressed, "saved_pct was seen on its way");
    CHECK(!st.saving && st.saved_pct == 100 && st.reason == AUD_REC_STOP_USER, "done (reason %d)", st.reason);
    g_write_delay_ms = 0;
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.data_field == w.len && w.len >= 290 * BLOCK * 4, "the file is whole (%zu blocks)", w.len / (BLOCK * 4));
    free(w.d - 44);
}

static void test_save_is_paced_in_small_writes(void)
{
    reset();
    const char *path = "/tmp/rec_paced.wav";
    unlink(path);
    tone();
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start");
    wait_blocks(200);
    g_write_calls = g_write_max = 0;
    audio_record_status_t st;
    stop_wait(&st);
    CHECK(g_write_max > 0 && g_write_max <= 8192, "writes of at most 8 KB (largest %d B)", g_write_max);
    CHECK(g_write_calls >= (int)(st.bytes / 8192), "in as many writes as that needs (%d for %u KB)", g_write_calls, st.bytes / 1024);
}

static void test_card_limit(void)
{
    reset();
    const char *path = "/tmp/rec_full.wav";
    unlink(path);
    tone();
    g_sd_total = 20ull << 20;
    g_sd_free = 1ull << 20;
    CHECK(audio_record_start(path, NULL) == AUD_ERR_CARDFULL, "no start on a card that is over the limit");
    CHECK(access(path, F_OK) != 0, "and no file made");
    g_psram_free = 64u << 20;
    g_sd_free = (uint64_t)(4.5 * (1 << 20));                    // 77.5 % used: 90 % comes after 2.5 MB
    audio_record_status_t st;
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start at 77 %%");
    audio_record_status(&st);
    CHECK(st.max_ms == 20000, "the clip is what fits to the limit (%u ms)", st.max_ms);
    stop_wait(&st);
    g_sd_free = 5ull << 20;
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
    stop_wait(&st);
    CHECK(st.reason == AUD_REC_STOP_IO_ERROR, "a failed save is reported as an I/O error (reason %d)", st.reason);
    g_write_fail = 0;
    CHECK(audio_record_start(path, NULL) == AUD_OK, "a new recording can start afterwards");
    wait_blocks(40);
    stop_wait(&st);
    wavfile_t w = load_wav(path);
    CHECK(st.reason == AUD_REC_STOP_USER && w.header_ok && w.len > 0, "and it is a good file");
    free(w.d - 44);
}

static void test_release_finishes_the_file(void)
{
    reset();
    const char *path = "/tmp/rec_release.wav";
    unlink(path);
    tone();
    CHECK(audio_record_start(path, NULL) == AUD_OK, "start");
    wait_blocks(150);
    g_write_delay_ms = 5;
    audio_release();                                            // the app ends while recording: the clip is saved first
    g_write_delay_ms = 0;
    wavfile_t w = load_wav(path);
    CHECK(w.header_ok && w.len > 100 * BLOCK * 4 && w.data_field == w.len && w.riff == w.len + 36, "the file is closed with its sizes (%zu blocks)", w.len / (BLOCK * 4));
    audio_record_status_t st;
    audio_record_status(&st);
    CHECK(!st.active && !st.saving, "not active");
    free(w.d - 44);
}

static void test_no_memory_for_a_clip(void)
{
    reset();
    tone();
    g_psram_free = 512u << 10;
    CHECK(audio_record_start("/tmp/rec_nomem.wav", NULL) == AUD_ERR_NOMEM, "no PSRAM beyond reserve and headroom: no recording");
}

#define RUN(t) do { s_test = #t; t(); } while (0)

int main(void)
{
    audio_boot();
    CHECK(audio_available(), "available");
    CHECK(audio_init(32000, 2) == AUD_OK, "init");
    RUN(test_basic_stereo);
    RUN(test_mono);
    RUN(test_clip_full_ends_and_saves);
    RUN(test_length_follows_free_ram);
    RUN(test_stop_does_not_wait_for_the_card);
    RUN(test_save_is_paced_in_small_writes);
    RUN(test_card_limit);
    RUN(test_write_error);
    RUN(test_release_finishes_the_file);
    RUN(test_no_memory_for_a_clip);
    reset();
    printf("recording: %d checks passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
