// Solana OS audio service: the portable engine (core/) on a mixer task, over
// audio_port (the badge's I2S + DAC, or the emulator's WebAudio). See
// include/audio.h for the API and README.md for the design.
//
// Lifetime (task spec "Runtime"): nothing runs until an app's first audio
// call. That call allocates the engine (hot state in internal RAM, the rest
// and the sample pool in PSRAM), starts the output and the mixer task. When
// the app exits, the OS calls audio_release(): silence, stop the task, stop
// the output, free everything. Settings' test tone uses the same path.
//
// Threads. App calls run on the app's task, Settings on the OS task;
// s_lock serialises them with audio_release() (the engine allows one
// producer at a time). The mixer task never takes s_lock: it only renders,
// so a call never waits for a block, and a block never waits for a call.
//
// The DAC sleeps after CONFIG_SOLANA_AUDIO_SILENCE_S of silence. A sleeping
// mixer stops rendering (the engine's clock pauses with it, since nothing is
// sounding or scheduled) and wakes on the next call.

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "sdkconfig.h"
#include <fcntl.h>
#include <unistd.h>
#include "audio.h"
#include "audio_port.h"
#include "aud_automute.h"
#include "bsp.h"

#ifndef CONFIG_SOLANA_AUDIO_POOL_KB
#define CONFIG_SOLANA_AUDIO_POOL_KB     1024
#define CONFIG_SOLANA_AUDIO_RESERVE_KB  512
#define CONFIG_SOLANA_AUDIO_SILENCE_S   10
#define CONFIG_SOLANA_AUDIO_AUTOMUTE    1
#define CONFIG_SOLANA_AUDIO_DMA_BLOCKS  6
#define CONFIG_SOLANA_AUDIO_TASK_PRIO   6
#endif
#ifndef CONFIG_SOLANA_AUDIO_REC_BUFFER_KB
#define CONFIG_SOLANA_AUDIO_REC_BUFFER_KB     1024
#define CONFIG_SOLANA_AUDIO_REC_WRITE_KB    4
#define CONFIG_SOLANA_AUDIO_REC_TASK_PRIO   3
#endif
#ifndef CONFIG_SOLANA_AUDIO_REC_LIFT_PRIO
#define CONFIG_SOLANA_AUDIO_REC_LIFT_PRIO  4
#endif
#ifndef CONFIG_SOLANA_AUDIO_REC_PAUSE_MS
#define CONFIG_SOLANA_AUDIO_REC_PAUSE_MS    10
#define CONFIG_SOLANA_AUDIO_REC_PACE_PCT    50
#endif
#ifdef CONFIG_SOLANA_AUDIO_REC_SINGLE_BLOCK
#define REC_SINGLE_BLOCK 1          // a recording writes the card one block per command (bsp_sd_single_block_writes)
#else
#define REC_SINGLE_BLOCK 0
#endif
#ifndef CONFIG_SOLANA_AUDIO_REC_PATCH_S
#define CONFIG_SOLANA_AUDIO_REC_PATCH_S     30
#endif

static const char *TAG = "audio";

#define BLOCK           256                 // frames per render and per DMA block
#define DEFAULT_RATE    32000
#define DEFAULT_CHANS   2
#define POOL_MIN        (64 * 1024)
#define TASK_STACK      4096
#define WRITE_TIMEOUT   200                 // ms; the ring drains a block in 5 to 12 ms
#define SLEEP_POLL_MS   100
#define SLEEP_CATCHUP_BLOCKS 32             // blocks rendered per poll to keep the clock running while the DAC sleeps

static SemaphoreHandle_t s_lock;
static bool s_avail;

static aud_engine_t *s_eng;
static void *s_cold, *s_nodes, *s_pool;
static uint32_t s_nnodes;
static size_t s_pool_size;
static uint32_t s_rate = DEFAULT_RATE;
static int s_chans = DEFAULT_CHANS;
static bool s_used;                         // the app made something: the format is fixed

static TaskHandle_t s_task;
static SemaphoreHandle_t s_done;
static atomic_bool s_quit, s_asleep;
static atomic_uint s_kick;                  // bumped by every call: work may be waiting
static atomic_uint s_gain;                  // master gain Q16 (Settings x app)
static int16_t s_buf[BLOCK * 2];

// Stats the mixer writes (CPU in 1/100 %).
static atomic_uint s_cpu, s_cpu_peak;

// Settings
static uint8_t s_volume = 8;              // -6 dB
static bool s_muted;
static uint32_t s_app_vol = 65536;
static int s_tone_patch;

// ---------------------------------------------------------------------------
// Settings

// 3 dB per step; 10 is full scale.
static const uint32_t s_vol_q16[AUDIO_VOLUME_MAX + 1] = {
    0, 2927, 4135, 5841, 8250, 11654, 16462, 23253, 32846, 46396, 65536,
};

static void update_gain(void)
{
    uint32_t g = s_muted ? 0 : (uint32_t)(((uint64_t)s_vol_q16[s_volume] * s_app_vol) >> 16);
    atomic_store(&s_gain, g);
}

static void settings_load(void)
{
    nvs_handle_t h;
    if (nvs_open("audio", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nvs_get_u8(h, "vol", &v) == ESP_OK && v <= AUDIO_VOLUME_MAX) {
            s_volume = v;
        }
        if (nvs_get_u8(h, "mute", &v) == ESP_OK) {
            s_muted = v != 0;
        }
        nvs_close(h);
    }
}

static void settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open("audio", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "vol", s_volume);
        nvs_set_u8(h, "mute", s_muted);
        nvs_commit(h);
        nvs_close(h);
    }
}

int audio_setting_volume(void)
{
    return s_volume;
}

void audio_setting_set_volume(int v)
{
    s_volume = (uint8_t)(v < 0 ? 0 : v > AUDIO_VOLUME_MAX ? AUDIO_VOLUME_MAX : v);
    update_gain();
    settings_save();
}

bool audio_setting_muted(void)
{
    return s_muted;
}

void audio_setting_set_muted(bool m)
{
    s_muted = m;
    update_gain();
    settings_save();
}

// ---------------------------------------------------------------------------
// Recording: the tap in the mixer task, the writer task and the file.
//
// The mixer copies every rendered block into s_rec.ring (core/aud_rec.c) and
// never touches the file. The writer task drains the ring in chunks and is
// the only one that writes it (plain open/write, no stdio buffer in between,
// in chunks that are whole sectors and clusters): header first (sizes 0),
// patched every REC_PATCH_MS and at the end. The ring is big (1 MB by
// default, 8 s of stereo) so a slow card, or a busy UI that keeps the writer
// off the CPU, is absorbed; and when it is half full the mixer lifts the
// writer's priority above LVGL until the ring is nearly empty again (rec_boost),
// so the writer catches up instead of the mixer waiting or dropping blocks. Stopping is a handshake so nothing is freed
// while a task still uses it: whoever ends the recording sets the reason and
// s_rec_req; the mixer sees that at its next block, closes the ring and stops
// tapping; the writer drains what is left, finishes the file and ends itself
// (s_rec_wfin, s_rec_done); only then does rec_teardown_locked free the ring.

#define REC_STACK           6144
#define REC_MIN_KB          16
#define REC_PATCH_MS        (CONFIG_SOLANA_AUDIO_REC_PATCH_S * 1000)   // the header's sizes are brought up to date this often (each is an fsync)
#define REC_CARD_MS         1000        // the card's fullness is worked out this often (from the bytes written)
#define REC_CARD_SYNC_MS    30000       // and measured again this often (the FAT's free count; nobody else may be writing)
#define REC_PAUSE_MS        CONFIG_SOLANA_AUDIO_REC_PAUSE_MS    // the writer sleeps this long after each chunk while the ring is under the pace mark
#define REC_HOUSE_MS        100
#define REC_MIN_CHUNK       1024
#define REC_POLL_MS         40
#define REC_FINISH_WAIT_MS  10000

static struct {
    aud_rec_t ring;
    void *mem;                  // the ring (PSRAM); NULL: a recording holds nothing
    uint8_t *chunk;             // the writer's buffer (internal RAM)
    uint32_t chunk_bytes;
    int fd;                     // the file (-1: none)
    TaskHandle_t task;
    bool boosted;               // the writer runs at boost_prio (the mixer decides, rec_boost)
    int base_prio, boost_prio;
    bool single_prev;           // the card's single-block mode before this recording turned it on
    uint64_t card_total, card_free; // the card's size and free bytes when the recording started
    bool task_started;          // a writer exists whose s_rec_done is not taken yet
    int channels, prio;
    uint32_t limit_pct, rate;
} s_rec;
static SemaphoreHandle_t s_rec_room;    // the writer gives it after each chunk: the mixer may be waiting
static SemaphoreHandle_t s_rec_done;    // the writer gives it when its file is closed
static atomic_bool s_rec_live;          // the mixer taps (set at start, cleared by the mixer when it closes the ring)
static atomic_bool s_rec_req;           // the recording is over: close the ring
static atomic_bool s_rec_wfin;
static atomic_int s_rec_reason;
static atomic_uint s_rec_bytes, s_rec_stalls, s_rec_stall_ms, s_rec_card_pct;
static atomic_uint s_rec_boosts;
static uint32_t s_rec_underruns0;       // the output's underrun count when the recording started
static bool s_rec_any, s_rec_stuck;

// Ends the recording for `reason` (the first reason stays). Any task.
static void rec_halt(int reason)
{
    int none = AUD_REC_STOP_NONE;
    atomic_compare_exchange_strong(&s_rec_reason, &none, reason);
    atomic_store(&s_rec_req, true);
}

// Lifts the writer above LVGL and the OS task while the ring is half full, back to its own priority when it is
// nearly empty. Only the mixer calls it. The writer cannot do it itself: a task that is not running cannot raise
// its own priority.
static void rec_boost(bool on)
{
    if (on != s_rec.boosted && s_rec.boost_prio > s_rec.base_prio) {
        vTaskPrioritySet(s_rec.task, (UBaseType_t)(on ? s_rec.boost_prio : s_rec.base_prio));
        s_rec.boosted = on;
        if (on) {
            atomic_fetch_add(&s_rec_boosts, 1);
        }
    }
}

// The mixer, once per rendered block, with the block in s_buf.
static void rec_tap(void)
{
    if (atomic_load(&s_rec_req)) {
        aud_rec_close(&s_rec.ring);
        atomic_store(&s_rec_live, false);
        rec_boost(true);                        // the last of the ring goes to the card without waiting for the UI
        return;
    }
    if (aud_rec_push(&s_rec.ring, s_buf)) {
        uint32_t used = aud_rec_used_slots(&s_rec.ring);
        if (used * s_rec.ring.slot_bytes >= s_rec.chunk_bytes) {
            xTaskNotifyGive(s_rec.task);
        }
        if (used * 4 >= s_rec.ring.slots * 3) {
            rec_boost(true);                    // the writer is far behind: let it share the CPU with the UI
        } else if (used * 2 <= s_rec.ring.slots) {
            rec_boost(false);
        }
        return;
    }
    rec_boost(true);
    if (s_rec.prio == AUD_REC_PRIO_PLAYBACK) {
        aud_rec_gap(&s_rec.ring);               // playback first: this block is silence in the file
        return;
    }
    // Recording first: wait for the writer to make room. A wait is at least a tick (the writer is below
    // the mixer: a spin would starve it) and ends early when the writer gives a chunk back.
    int64_t t0 = esp_timer_get_time();
    atomic_fetch_add(&s_rec_stalls, 1);
    for (;;) {
        xTaskNotifyGive(s_rec.task);
        xSemaphoreTake(s_rec_room, 1);
        if (aud_rec_push(&s_rec.ring, s_buf)) {
            break;
        }
        if (atomic_load(&s_rec_req)) {
            break;                              // stopped while waiting: this block is not wanted
        }
        if (esp_timer_get_time() - t0 > (int64_t)AUDIO_REC_STALL_MS * 1000) {
            ESP_LOGE(TAG, "recording: the card took no data for %d ms; stopped", AUDIO_REC_STALL_MS);
            aud_rec_gap(&s_rec.ring);
            rec_halt(AUD_REC_STOP_STALLED);
            break;
        }
    }
    atomic_fetch_add(&s_rec_stall_ms, (uint32_t)((esp_timer_get_time() - t0) / 1000));
}

static bool rec_write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) {
            return false;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

// Brings the header's sizes up to date and puts the data to the card, leaving the file position at the end.
static bool rec_patch(int fd, uint32_t bytes)
{
    uint8_t h[AUD_REC_HEADER_BYTES];
    aud_rec_wav_header(h, s_rec.rate, (uint32_t)s_rec.channels, bytes);
    off_t end = lseek(fd, 0, SEEK_CUR);
    bool ok = end >= 0 && lseek(fd, 0, SEEK_SET) == 0 && rec_write_all(fd, h, sizeof(h)) && lseek(fd, end, SEEK_SET) == end;
    if (ok) {
        fsync(fd);
    }
    return ok;
}

// Free bytes on the card as far as this recording knows: what it was at the last measure, less what was written
// since. Costs nothing and takes no lock (asking the card's driver for usage can wait behind the writer's own I/O).
static uint64_t rec_card_free(uint32_t bytes, uint32_t bytes_at_measure)
{
    uint64_t used = bytes - bytes_at_measure;
    return s_rec.card_free > used ? s_rec.card_free - used : 0;
}

static int rec_card_pct(uint32_t bytes, uint32_t bytes_at_measure)
{
    if (!s_rec.card_total || s_rec.card_free > s_rec.card_total) {
        return -1;
    }
    uint64_t free_ = rec_card_free(bytes, bytes_at_measure);
    return (int)((s_rec.card_total - free_) * 100 / s_rec.card_total);
}

static void rec_writer(void *arg)
{
    int fd = s_rec.fd;
    uint32_t bytes = 0, patched = 0, measured_at = 0;
    bool dead = false;                          // not writing any more (a failure, or the size limit): the ring is drained and dropped
    int64_t last_patch = esp_timer_get_time(), last_card = 0, last_sync = last_patch;
    int64_t worst_us = 0;                       // the longest single write, for the log
    uint32_t peak = 0;                          // the fullest the ring got, in slots
    int64_t last_house = last_patch;            // the header, the card limit: looked at between chunks at least this often
    for (;;) {
        // Sleep until a chunk is ready, unless one already is (the ring may be backed up and never go quiet).
        if (!atomic_load(&s_rec.ring.closed) && aud_rec_used_slots(&s_rec.ring) * s_rec.ring.slot_bytes < s_rec.chunk_bytes) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(REC_POLL_MS));
        }
        bool closed = atomic_load(&s_rec.ring.closed);
        for (;;) {
            uint32_t used_slots = aud_rec_used_slots(&s_rec.ring);
            if (used_slots > peak) {
                peak = used_slots;
            }
            uint32_t used = used_slots * s_rec.ring.slot_bytes;
            if (used < s_rec.chunk_bytes && !closed) {
                break;                          // a whole chunk at a time, until the end
            }
            size_t n = aud_rec_pull(&s_rec.ring, s_rec.chunk, s_rec.chunk_bytes);
            if (!n) {
                break;
            }
            if (!dead) {
                size_t frame = 2 * (size_t)s_rec.channels;
                if ((uint64_t)bytes + n > AUD_REC_MAX_BYTES) {
                    n = (AUD_REC_MAX_BYTES - bytes) / frame * frame;
                    rec_halt(AUD_REC_STOP_SIZE);
                    dead = true;                // this last piece is written, then no more
                }
                int64_t w0 = esp_timer_get_time();
                bool ok = !n || rec_write_all(fd, s_rec.chunk, n);
                int64_t took = esp_timer_get_time() - w0;
                if (took > worst_us) {
                    worst_us = took;
                }
                if (!ok) {
                    ESP_LOGE(TAG, "recording: write failed after %u bytes", (unsigned)bytes);
                    rec_halt(AUD_REC_STOP_IO_ERROR);
                    dead = true;
                } else {
                    bytes += (uint32_t)n;
                    atomic_store(&s_rec_bytes, bytes);
                }
            }
            xSemaphoreGive(s_rec_room);
            // Paced: a short sleep after each small write lets the screen and the app have the CPU (and the
            // SPI bus) between two of them. Only while the ring is under the pace mark: past it the writer goes
            // back to back, and at the end it drains flat out.
            if (REC_PAUSE_MS > 0 && !closed && !atomic_load(&s_rec_req) &&
                aud_rec_used_slots(&s_rec.ring) * 100 < s_rec.ring.slots * (uint32_t)CONFIG_SOLANA_AUDIO_REC_PACE_PCT) {
                vTaskDelay(pdMS_TO_TICKS(REC_PAUSE_MS) ? pdMS_TO_TICKS(REC_PAUSE_MS) : 1);
                closed = atomic_load(&s_rec.ring.closed);
            }
            if (esp_timer_get_time() - last_house >= REC_HOUSE_MS * 1000) {
                break;                          // a ring that stays busy must not starve the header and the card checks
            }
        }
        if (aud_rec_finished(&s_rec.ring)) {
            break;
        }
        int64_t now = esp_timer_get_time();
        last_house = now;
        if (!dead && bytes != patched && now - last_patch >= (int64_t)REC_PATCH_MS * 1000) {
            if (rec_patch(fd, bytes)) {
                patched = bytes;
                last_patch = esp_timer_get_time();
            } else {
                rec_halt(AUD_REC_STOP_IO_ERROR);
                dead = true;
            }
        }
        if (now - last_card >= (int64_t)REC_CARD_MS * 1000) {
            last_card = now;
            if (now - last_sync >= (int64_t)REC_CARD_SYNC_MS * 1000) {
                // Measure it again now and then (something else may be writing to the card as well).
                last_sync = now;
                bsp_sd_info_t i;
                bsp_sd_refresh_usage();
                bsp_sd_get_info(&i);
                if (i.state == BSP_SD_MOUNTED && i.total_bytes && i.free_bytes <= i.total_bytes) {
                    s_rec.card_total = i.total_bytes;
                    s_rec.card_free = i.free_bytes;
                    measured_at = bytes;
                }
            }
            int pct = rec_card_pct(bytes, measured_at);
            if (pct >= 0) {
                atomic_store(&s_rec_card_pct, (uint32_t)pct);
                if (!dead && !atomic_load(&s_rec_req) &&
                    aud_rec_card_full(s_rec.card_total, rec_card_free(bytes, measured_at), s_rec.limit_pct)) {
                    ESP_LOGW(TAG, "recording: card %d%% full; stopped", pct);
                    rec_halt(AUD_REC_STOP_CARD_FULL);
                }
            }
        }
    }
    if (!dead) {
        rec_patch(fd, bytes);
    }
    close(fd);
    s_rec.fd = -1;
    bsp_sd_wstats_t ws = { 0 };
    if (REC_SINGLE_BLOCK) {
        bsp_sd_write_stats(&ws);
        bsp_sd_single_block_writes(s_rec.single_prev);
    }
    ESP_LOGI(TAG, "recording ended (%d): %u bytes, %u blocks left out, chunk %u B, pause %d ms under %d%%, longest write %d ms, ring peak %u%%, writer lifted %u times, output underruns during %u, single blocks %u (card still busy %u times, longest wait %u us)", (int)atomic_load(&s_rec_reason),
             (unsigned)bytes, (unsigned)aud_rec_lost_blocks(&s_rec.ring), (unsigned)s_rec.chunk_bytes, REC_PAUSE_MS,
             CONFIG_SOLANA_AUDIO_REC_PACE_PCT, (int)(worst_us / 1000),
             (unsigned)(peak * 100 / s_rec.ring.slots), (unsigned)atomic_load(&s_rec_boosts),
             (unsigned)(audio_port_underruns() - s_rec_underruns0), (unsigned)ws.blocks, (unsigned)ws.defers, (unsigned)ws.max_wait_us);
    atomic_store(&s_rec_wfin, true);
    xSemaphoreGive(s_rec_done);
    vTaskDelete(NULL);
}

// Ends a recording and frees what it holds (under s_lock). Waits for the writer to finish the file.
static void rec_teardown_locked(void)
{
    if (!s_rec.mem) {
        return;
    }
    if (s_rec.task_started) {
        rec_halt(AUD_REC_STOP_USER);
        if (xSemaphoreTake(s_rec_done, pdMS_TO_TICKS(REC_FINISH_WAIT_MS)) != pdTRUE) {
            // The card does not answer: the writer still owns the ring. Keep it (a leak) rather than free it under it.
            ESP_LOGE(TAG, "recording: the writer is stuck on the card; its memory stays allocated");
            s_rec_stuck = true;
            return;
        }
        s_rec.task_started = false;
    }
    atomic_store(&s_rec_live, false);
    heap_caps_free(s_rec.mem);
    heap_caps_free(s_rec.chunk);
    s_rec.mem = NULL;
    s_rec.chunk = NULL;
}

// ---------------------------------------------------------------------------
// Mixer task

static void mixer_task(void *arg)
{
    uint32_t block_us = (uint32_t)((uint64_t)BLOCK * 1000000 / s_rate);
    uint32_t silence = (uint32_t)CONFIG_SOLANA_AUDIO_SILENCE_S * s_rate;
    uint32_t avg = 0;
    int64_t slept_us = 0;                   // the clock the sleeping loop has rendered up to
#if CONFIG_SOLANA_AUDIO_AUTOMUTE
    // The DAC is muted after AUD_AUTOMUTE_HOLD_MS of silence (core/aud_automute.h) and unmuted before the
    // first audible block is written. The ring is full of silence then, so the unmute and its ramp finish
    // before that block plays: no added latency.
    aud_automute_t mute;
    aud_automute_init(&mute, s_rate, BLOCK, CONFIG_SOLANA_AUDIO_DMA_BLOCKS);
#endif
    while (!atomic_load(&s_quit)) {
        if (atomic_load(&s_asleep)) {
            unsigned k = atomic_load(&s_kick);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SLEEP_POLL_MS));
            // The transport clock keeps its pace while the DAC sleeps: an app steering a cursor or a
            // pattern loop off it (an empty pattern is silent, so the DAC sleeps) must not see it stop.
            // The idle engine renders into the buffer and nothing is written.
            int64_t now = esp_timer_get_time();
            int64_t due = (now - slept_us) / (int64_t)block_us;
            if (due > SLEEP_CATCHUP_BLOCKS) {
                due = SLEEP_CATCHUP_BLOCKS;
            }
            for (int64_t b = 0; b < due; b++) {
                aud_render(s_eng, s_buf, BLOCK);
            }
            slept_us += (due ? due : 0) * (int64_t)block_us;
            if (now - slept_us > (int64_t)block_us * SLEEP_CATCHUP_BLOCKS) {
                slept_us = now;                 // far behind (a long stall): don't chase it
            }
            if (atomic_load(&s_kick) == k || atomic_load(&s_quit)) {
                continue;
            }
            audio_port_sleep(false);
            atomic_store(&s_asleep, false);
#if CONFIG_SOLANA_AUDIO_AUTOMUTE
            aud_automute_init(&mute, s_rate, BLOCK, CONFIG_SOLANA_AUDIO_DMA_BLOCKS);   // waking ends unmuted
#endif
        }
        unsigned k = atomic_load(&s_kick);
        aud_set_master(s_eng, atomic_load(&s_gain));
        int64_t t0 = esp_timer_get_time();
        aud_render(s_eng, s_buf, BLOCK);
        uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
        // CPU: render time over block time, smoothed over ~16 blocks.
        uint32_t pct = (uint32_t)((uint64_t)us * 10000 / block_us);
        avg = avg ? avg + ((int32_t)(pct - avg) >> 4) : pct;
        atomic_store(&s_cpu, avg);
        if (pct > atomic_load(&s_cpu_peak)) {
            atomic_store(&s_cpu_peak, pct);
        }
#if CONFIG_SOLANA_AUDIO_AUTOMUTE
        int pk = 0;
        for (int i = 0; i < BLOCK * s_chans; i++) {
            int x = s_buf[i] < 0 ? -s_buf[i] : s_buf[i];
            if (x > pk) {
                pk = x;
            }
        }
        aud_automute_block(&mute, pk, audio_port_mute);
#endif
        if (atomic_load(&s_rec_live)) {
            rec_tap();
        }
        audio_port_write(s_buf, BLOCK, WRITE_TIMEOUT);
        // A recording keeps the DAC awake: the silence in it is part of the file.
        if (aud_idle_frames(s_eng) >= silence && atomic_load(&s_kick) == k && !atomic_load(&s_rec_live)) {
            atomic_store(&s_asleep, true);
            slept_us = esp_timer_get_time();
            // A call that raced the store above bumped s_kick: the next
            // pass sees it and wakes straight away.
            audio_port_sleep(true);
        }
    }
    xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------------------
// Start and stop (under s_lock)

static void free_all(void)
{
    heap_caps_free(s_eng);
    heap_caps_free(s_cold);
    heap_caps_free(s_nodes);
    heap_caps_free(s_pool);
    s_eng = NULL;
    s_cold = s_nodes = s_pool = NULL;
    s_nnodes = 0;
    s_pool_size = 0;
}

static void stop_locked(void)
{
    rec_teardown_locked();
    s_rec_any = false;
    if (s_task) {
        atomic_store(&s_quit, true);
        xTaskNotifyGive(s_task);
        xSemaphoreTake(s_done, portMAX_DELAY);
        s_task = NULL;
    }
    if (s_eng) {
        audio_port_stop();
    }
    free_all();
    atomic_store(&s_asleep, false);
    atomic_store(&s_cpu, 0);
    atomic_store(&s_cpu_peak, 0);
    s_used = false;
    s_tone_patch = 0;
    s_app_vol = 65536;
    update_gain();
}

static void *alloc_ext(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}

static int start_locked(void)
{
    if (s_task) {
        return AUD_OK;
    }
    s_eng = heap_caps_malloc(aud_engine_size(), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_cold = alloc_ext(aud_cold_size());
    // The timeline's nodes are the engine's biggest part and the one that
    // can shrink: take as many as the internal heap has room for beyond
    // RESERVE_INTERNAL_KB (what LVGL, the app, the DMA ring and the task
    // stack still need), at most the configured count, at least the minimum.
    if (s_eng) {
        size_t reserve = (size_t)CONFIG_SOLANA_AUDIO_RESERVE_INTERNAL_KB * 1024;
        size_t free_ = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        size_t room = free_ > reserve ? free_ - reserve : 0;
        if (room > largest) {
            room = largest;
        }
        size_t n = room / aud_nodes_size(1);
        if (n > AUD_TL_NODES) {
            n = AUD_TL_NODES;
        }
        if (n >= AUD_TL_NODES_MIN) {
            s_nodes = heap_caps_malloc(aud_nodes_size((uint32_t)n), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            s_nnodes = s_nodes ? (uint32_t)n : 0;
        }
        if (s_nnodes && s_nnodes < AUD_TL_NODES) {
            ESP_LOGW(TAG, "internal RAM is short: %u timeline items, not %u", (unsigned)s_nnodes, (unsigned)AUD_TL_NODES);
        }
    }
    // The pool: the configured size, but never so much that PSRAM falls
    // under the OS's reserve (task spec "Memory risk", option 1).
    size_t want = (size_t)CONFIG_SOLANA_AUDIO_POOL_KB * 1024;
    size_t reserve = (size_t)CONFIG_SOLANA_AUDIO_RESERVE_KB * 1024;
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    size_t free_ = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t room = free_ > reserve ? free_ - reserve : 0;
    if (want > room) {
        want = room;
    }
    if (want > largest) {
        want = largest;
    }
    want &= ~(size_t)15;
    if (want >= POOL_MIN) {
        s_pool = heap_caps_malloc(want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_eng || !s_nodes || !s_cold || !s_pool) {
        ESP_LOGE(TAG, "out of memory (engine %u, nodes %u of at least %u, cold %u, pool %u; internal free %u, largest %u)",
                 (unsigned)aud_engine_size(), (unsigned)s_nnodes, (unsigned)AUD_TL_NODES_MIN, (unsigned)aud_cold_size(),
                 (unsigned)want, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        free_all();
        return AUD_ERR_NOMEM;
    }
    s_pool_size = want;
    aud_init(s_eng, s_cold, s_nodes, s_nnodes, s_pool, s_pool_size, s_rate, s_chans);
    if (audio_port_start(s_rate, s_chans, BLOCK) != 0) {
        free_all();
        return AUD_ERR_NODEV;
    }
    atomic_store(&s_quit, false);
    atomic_store(&s_asleep, false);
    update_gain();
    if (!s_done) {
        s_done = xSemaphoreCreateBinary();
    }
    if (xTaskCreate(mixer_task, "audio", TASK_STACK, NULL, CONFIG_SOLANA_AUDIO_TASK_PRIO, &s_task) != pdPASS) {
        s_task = NULL;
        audio_port_stop();
        free_all();
        return AUD_ERR_NOMEM;
    }
    ESP_LOGI(TAG, "started: %lu Hz, %d ch, pool %u KB", (unsigned long)s_rate, s_chans,
             (unsigned)(s_pool_size / 1024));
    return AUD_OK;
}

// Every app call: the lock, and the engine running.
static int enter(void)
{
    if (!s_avail || !s_lock) {
        return AUD_ERR_NODEV;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int rc = start_locked();
    if (rc != AUD_OK) {
        xSemaphoreGive(s_lock);
    }
    return rc;
}

static void leave(void)
{
    atomic_fetch_add(&s_kick, 1);
    if (atomic_load(&s_asleep) && s_task) {
        xTaskNotifyGive(s_task);
    }
    xSemaphoreGive(s_lock);
}

#define ENTER()     do { int _rc = enter(); if (_rc != AUD_OK) return _rc; } while (0)
#define ENTER0()    do { if (enter() != AUD_OK) return 0; } while (0)

static uint32_t ms(uint32_t delay_ms)
{
    return aud_ms_to_samples(s_eng, delay_ms);
}

static int32_t q16(float v)
{
    if (!(v == v)) {
        return 0;               // NaN
    }
    float x = v * 65536.0f;
    return x >= 2147483520.0f ? INT32_MAX : x <= -2147483520.0f ? INT32_MIN : (int32_t)lrintf(x);
}

static int ok(bool b)
{
    return b ? AUD_OK : AUD_ERR_FULL;
}

// ---------------------------------------------------------------------------
// OS side

void audio_boot(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    settings_load();
    update_gain();
    s_avail = audio_port_probe();
}

bool audio_available(void)
{
    return s_avail;
}

bool audio_running(void)
{
    return s_task != NULL;
}

void audio_release(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_task && s_eng) {
        // Let the 2 ms kill fade reach the jack before the output stops.
        aud_all_off(s_eng, true);
        atomic_fetch_add(&s_kick, 1);
        if (atomic_load(&s_asleep)) {
            xTaskNotifyGive(s_task);
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    stop_locked();
    xSemaphoreGive(s_lock);
}

int audio_test_tone(bool on)
{
    if (!on) {
        audio_release();
        return AUD_OK;
    }
    ENTER();
    if (!s_tone_patch) {
        aud_patch_t p;
        aud_patch_default(&p);
        p.p[AUD_P_VOLUME] = 65536 / 2;     // -6 dB on one voice's level, then Settings' volume
        s_tone_patch = aud_patch_new(s_eng, &p);
        if (s_tone_patch > 0) {
            aud_assign(s_eng, 0, s_tone_patch);
            aud_note_on(s_eng, 0, 69, 100, 0, NULL, 0);    // A4, held until off
        }
    }
    int rc = s_tone_patch > 0 ? AUD_OK : s_tone_patch;
    leave();
    return rc;
}

// ---------------------------------------------------------------------------
// App side

int audio_init(int rate, int channels)
{
    if (rate != 22050 && rate != 32000 && rate != 48000) {
        return AUD_ERR_ARG;
    }
    if (channels != 1 && channels != 2) {
        return AUD_ERR_ARG;
    }
    if (!s_avail || !s_lock) {
        return AUD_ERR_NODEV;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int rc = AUD_OK;
    if ((uint32_t)rate != s_rate || channels != s_chans) {
        if (s_used) {
            rc = AUD_ERR_STATE;     // first call wins once the app made something
        } else {
            if (s_task) {
                stop_locked();
            }
            s_rate = (uint32_t)rate;
            s_chans = channels;
        }
    }
    if (rc == AUD_OK) {
        rc = start_locked();
    }
    s_used = s_used || rc == AUD_OK;
    xSemaphoreGive(s_lock);
    return rc;
}

int audio_reset(void)
{
    if (!s_avail) {
        return AUD_ERR_NODEV;
    }
    audio_release();
    return AUD_OK;
}

void audio_synth_default(audio_synth_t *s)
{
    aud_patch_t p;
    aud_patch_default(&p);
    memset(s, 0, sizeof(*s));
    s->wave = AUD_WAVE_SINE;
    s->pw = 0.5f;
    s->attack = (float)p.p[AUD_P_ATTACK];
    s->decay = (float)p.p[AUD_P_DECAY];
    s->sustain = p.p[AUD_P_SUSTAIN] / 65536.0f;
    s->release = (float)p.p[AUD_P_RELEASE];
    s->cutoff = 1.0f;
    s->fm_ratio = 1.05f;
    s->bits = 16;
    s->lfo_rate = 5.0f;
    s->volume = 1.0f;
}

static void to_patch(const audio_synth_t *s, aud_patch_t *p)
{
    aud_patch_default(p);
    p->wave = (uint8_t)(s->wave >= 0 && s->wave < AUD_WAVE_COUNT ? s->wave : AUD_WAVE_SINE);
    p->filter = s->filter ? (s->filter_mode == AUD_FILTER_TILT ? AUD_FILTER_TILT : AUD_FILTER_LP) : AUD_FILTER_OFF;
    p->lfo_targets = (uint8_t)(s->lfo_targets ? s->lfo_targets : AUD_LFO_PITCH | AUD_LFO_AMP | AUD_LFO_CUTOFF);
    const struct { int param; float v; } m[] = {
        { AUD_P_VOLUME, s->volume }, { AUD_P_PAN, s->pan }, { AUD_P_CUTOFF, s->cutoff },
        { AUD_P_RES, s->res }, { AUD_P_ATTACK, s->attack }, { AUD_P_DECAY, s->decay },
        { AUD_P_SUSTAIN, s->sustain }, { AUD_P_RELEASE, s->release }, { AUD_P_VIB_RATE, s->lfo_rate },
        { AUD_P_VIB_DEPTH, s->vibrato }, { AUD_P_VIB_DELAY, s->lfo_delay }, { AUD_P_TREM, s->tremolo },
        { AUD_P_PW, s->pw }, { AUD_P_DETUNE, s->detune }, { AUD_P_FENV, s->fenv },
        { AUD_P_PORTA, s->portamento }, { AUD_P_TILT, s->tilt }, { AUD_P_FM_RATIO, s->fm_ratio },
        { AUD_P_FM_DEPTH, s->fm_depth }, { AUD_P_LFO_PHASE, s->lfo_phase },
        { AUD_P_BITS, s->bits ? (float)s->bits : 16.0f }, { AUD_P_ECHO, (float)s->echo },
        { AUD_P_BALANCE, (float)s->balance }, { AUD_P_DAMPING, s->damping },
    };
    for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
        p->p[m[i].param] = aud_param_from_q16(m[i].param, q16(m[i].v));
    }
    p->key_track = q16(s->key_track);
    p->lfo_cutoff = q16(s->lfo_cutoff);
    p->fm_mode = (uint8_t)(s->fm_mode == AUD_FM_HARMONY ? AUD_FM_HARMONY : AUD_FM_FREE);
    p->noise = (uint8_t)(s->noise >= 0 && s->noise < AUD_NOISE_COUNT ? s->noise : AUD_NOISE_WHITE);
    p->voices = (uint8_t)(s->voices < 0 ? 0 : s->voices > AUD_VOICES ? AUD_VOICES : s->voices);
    p->legato = s->legato;
    p->reserve = (uint8_t)(s->reserve < 0 ? 0 : s->reserve > AUD_VOICES ? AUD_VOICES : s->reserve);
}

int audio_synth_new(const audio_synth_t *s)
{
    ENTER();
    aud_patch_t p;
    to_patch(s, &p);
    int h = aud_patch_new(s_eng, &p);
    s_used = true;
    leave();
    return h;
}

int audio_synth_set(int handle, const audio_synth_t *s)
{
    ENTER();
    aud_patch_t p;
    to_patch(s, &p);
    int rc = aud_patch_set(s_eng, handle, &p);
    leave();
    return rc;
}

void audio_sample_default(audio_sample_opts_t *o)
{
    aud_sample_t s;
    aud_sample_default(&s);
    memset(o, 0, sizeof(*o));
    o->root = s.root;
    o->key_lo = s.key_lo;
    o->key_hi = s.key_hi;
    o->vel_lo = s.vel_lo;
    o->vel_hi = s.vel_hi;
    o->volume = 1.0f;
    o->attack = (float)s.adsr[0];
    o->decay = (float)s.adsr[1];
    o->sustain = s.adsr[2] / 65536.0f;
    o->release = (float)s.adsr[3];
}

int audio_bank_new(void)
{
    ENTER();
    int h = aud_bank_new(s_eng);
    s_used = true;
    leave();
    return h;
}

static uint8_t u7(int v)
{
    return (uint8_t)(v < 0 ? 0 : v > 127 ? 127 : v);
}

static uint32_t ms_clamp(float v)
{
    return v <= 0 ? 0 : v >= 600000.0f ? 600000 : (uint32_t)v;
}

int audio_bank_add(int bank, aud_read_fn read, void *ud, const audio_sample_opts_t *o)
{
    audio_sample_opts_t def;
    if (!o) {
        audio_sample_default(&def);
        o = &def;
    }
    ENTER();
    int rc = AUD_ERR_ARG;
    if (aud_handle_is_bank(s_eng, bank)) {
        aud_sample_t s;
        aud_sample_default(&s);
        rc = aud_wav_load(s_eng, read, ud, &s);
        if (rc == AUD_OK) {
            s.root = u7(o->root);
            s.key_lo = u7(o->key_lo);
            s.key_hi = u7(o->key_hi);
            s.vel_lo = u7(o->vel_lo);
            s.vel_hi = u7(o->vel_hi);
            s.layer = u7(o->layer);
            s.fine = (int16_t)(o->fine < -100 ? -100 : o->fine > 100 ? 100 : o->fine);
            s.volume = q16(o->volume < 0 ? 0 : o->volume > 2 ? 2 : o->volume);
            s.adsr[0] = (int32_t)ms_clamp(o->attack);
            s.adsr[1] = (int32_t)ms_clamp(o->decay);
            s.adsr[2] = q16(o->sustain < 0 ? 0 : o->sustain > 1 ? 1 : o->sustain);
            s.adsr[3] = (int32_t)ms_clamp(o->release);
            if (o->loop_end > o->loop_start && o->loop_start >= 0) {
                s.loop_start = (uint32_t)o->loop_start;
                s.loop_end = (uint32_t)o->loop_end < s.len ? (uint32_t)o->loop_end : s.len;
            }
            rc = aud_bank_add(s_eng, bank, &s);
        }
    }
    leave();
    return rc;
}

static size_t file_read(void *ud, void *buf, size_t n)
{
    return fread(buf, 1, n, (FILE *)ud);
}

int audio_bank_add_file(int bank, const char *path, const audio_sample_opts_t *o)
{
    if (!s_avail) {
        return AUD_ERR_NODEV;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return AUD_ERR_ARG;
    }
    int rc = audio_bank_add(bank, file_read, f, o);
    fclose(f);
    return rc;
}

int audio_program(int bank_msb, int program, int handle)
{
    ENTER();
    int rc = aud_program_set(s_eng, bank_msb, program, handle);
    leave();
    return rc;
}

int audio_assign(int ch, int handle)
{
    ENTER();
    int rc = ok(aud_assign(s_eng, ch, handle));
    leave();
    return rc;
}

uint32_t audio_note_on(int ch, int note, int vel, uint32_t delay_ms, const aud_pv_t *bundle, int n)
{
    ENTER0();
    uint32_t h = aud_note_on(s_eng, ch, note, vel, ms(delay_ms), bundle, n);
    leave();
    return h;
}

int audio_chord(int ch, const int *notes, int count, int vel, uint32_t delay_ms, uint32_t strum_ms, uint32_t *out)
{
    memset(out, 0, sizeof(*out) * (size_t)(count > 0 ? count : 0));
    ENTER0();
    int started = 0;
    for (int i = 0; i < count; i++) {
        uint32_t h = aud_note_on(s_eng, ch, notes[i], vel, ms(delay_ms + strum_ms * (uint32_t)i), NULL, 0);
        out[i] = h;
        started += h != 0;
    }
    leave();
    return started;
}

int audio_mute(int ch, bool muted, uint32_t delay_ms)
{
    ENTER();
    int rc = ok(aud_mute(s_eng, ch, muted, ms(delay_ms)));
    leave();
    return rc;
}

int audio_level(int ch, float level, uint32_t delay_ms)
{
    ENTER();
    int rc = ok(aud_level(s_eng, ch, q16(level), ms(delay_ms)));
    leave();
    return rc;
}

int audio_configure(const uint8_t *chans, const audio_synth_t *synths, int n)
{
    if (n < 1 || n > AUD_CHANNELS) {
        return AUD_ERR_ARG;
    }
    ENTER();
    aud_patch_t p[AUD_CHANNELS];
    for (int i = 0; i < n; i++) {
        to_patch(&synths[i], &p[i]);
    }
    int rc = aud_configure(s_eng, chans, p, n);
    s_used = true;
    leave();
    return rc;
}

int audio_note_off(int ch, int note, uint32_t delay_ms)
{
    ENTER();
    int rc = ok(aud_note_off(s_eng, ch, note, ms(delay_ms)));
    leave();
    return rc;
}

int audio_note_off_h(uint32_t handle, uint32_t delay_ms)
{
    ENTER();
    int rc = ok(aud_note_off_h(s_eng, handle, ms(delay_ms)));
    leave();
    return rc;
}

int audio_cc(int ch, int cc, int value, uint32_t delay_ms)
{
    ENTER();
    int rc = ok(aud_cc(s_eng, ch, cc, value, ms(delay_ms)));
    leave();
    return rc;
}

int audio_bend(int ch, float amount, uint32_t delay_ms)
{
    float a = amount < -1 ? -1 : amount > 1 ? 1 : amount;
    int v = (int)lrintf(a * 8192.0f);
    ENTER();
    int rc = ok(aud_bend(s_eng, ch, v > 8191 ? 8191 : v, ms(delay_ms)));
    leave();
    return rc;
}

int audio_pressure(int ch, float amount, uint32_t delay_ms)
{
    float a = amount < 0 ? 0 : amount > 1 ? 1 : amount;
    ENTER();
    int rc = ok(aud_pressure(s_eng, ch, (int)lrintf(a * 127.0f), ms(delay_ms)));
    leave();
    return rc;
}

int audio_midi(uint8_t status, uint8_t d1, uint8_t d2, uint32_t delay_ms)
{
    ENTER();
    int rc = ok(aud_midi(s_eng, status, d1, d2, ms(delay_ms)));
    leave();
    return rc;
}

int audio_all_off(bool kill)
{
    ENTER();
    int rc = ok(aud_all_off(s_eng, kill));
    leave();
    return rc;
}

int32_t audio_param_value(int param, float value)
{
    return aud_param_from_q16(param, q16(value));
}

int audio_param(int ch, int param, float value, uint32_t delay_ms)
{
    ENTER();
    int rc = ok(aud_param(s_eng, ch, param, audio_param_value(param, value), ms(delay_ms)));
    leave();
    return rc;
}

int audio_note_param(uint32_t handle, int param, float value, uint32_t delay_ms)
{
    ENTER();
    int rc = ok(aud_note_param(s_eng, handle, param, audio_param_value(param, value), ms(delay_ms)));
    leave();
    return rc;
}

int audio_note_ramp(uint32_t handle, int param, float value, uint32_t ms_)
{
    ENTER();
    int rc = ok(aud_note_ramp(s_eng, handle, param, audio_param_value(param, value), ms_, 0));
    leave();
    return rc;
}

int audio_note_bend(uint32_t handle, float semitones, uint32_t delay_ms)
{
    float s = semitones < -96 ? -96 : semitones > 96 ? 96 : semitones;
    ENTER();
    int rc = ok(aud_note_bend(s_eng, handle, (int32_t)lrintf(s * 256.0f), ms(delay_ms)));
    leave();
    return rc;
}

int audio_note_pressure(uint32_t handle, float amount, uint32_t delay_ms)
{
    float a = amount < 0 ? 0 : amount > 1 ? 1 : amount;
    ENTER();
    int rc = ok(aud_note_pressure(s_eng, handle, q16(a), ms(delay_ms)));
    leave();
    return rc;
}

// Data entry: 0..127 as the MSB alone; more (to 16383) as MSB and LSB.
static bool data_entry(int ch, int value)
{
    value = value < 0 ? 0 : value > 16383 ? 16383 : value;
    if (value < 128) {
        return aud_cc(s_eng, ch, 6, value, 0);
    }
    return aud_cc(s_eng, ch, 6, value >> 7, 0) && aud_cc(s_eng, ch, 38, value & 127, 0);
}

int audio_nrpn(int ch, int lsb, int value)
{
    ENTER();
    bool b = aud_cc(s_eng, ch, 99, 1, 0) && aud_cc(s_eng, ch, 98, lsb, 0) && data_entry(ch, value);
    int rc = ok(b);
    leave();
    return rc;
}

int audio_rpn(int ch, int lsb, int value)
{
    ENTER();
    bool b = aud_cc(s_eng, ch, 101, 0, 0) && aud_cc(s_eng, ch, 100, lsb, 0) && data_entry(ch, value);
    int rc = ok(b);
    leave();
    return rc;
}

int audio_map_cc(int ch, int cc, int param, float min, float max)
{
    ENTER();
    int rc = ok(aud_map_cc(s_eng, ch, cc, param, audio_param_value(param, min), audio_param_value(param, max)));
    leave();
    return rc;
}

int audio_pressure_target(int ch, int param, float amount)
{
    ENTER();
    int rc = ok(aud_pressure_target(s_eng, ch, param, q16(amount)));
    leave();
    return rc;
}

int audio_mpe(int first, int last)
{
    ENTER();
    int rc = ok(aud_mpe(s_eng, first, last));
    leave();
    return rc;
}

int audio_volume(float v)
{
    if (!s_avail) {
        return AUD_ERR_NODEV;
    }
    float a = v < 0 ? 0 : v > 1 ? 1 : v;
    s_app_vol = (uint32_t)lrintf(a * 65536.0f);
    update_gain();
    return AUD_OK;
}

int audio_song_load(const uint8_t *data, size_t len)
{
    ENTER();
    int rc = aud_song_load(s_eng, data, len);
    s_used = true;
    leave();
    return rc;
}

int audio_song_load_file(const char *path)
{
    if (!s_avail) {
        return AUD_ERR_NODEV;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return AUD_ERR_ARG;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = n > 0 && n <= 1024 * 1024 ? malloc((size_t)n) : NULL;
    int rc = AUD_ERR_NOMEM;
    if (buf && fread(buf, 1, (size_t)n, f) == (size_t)n) {
        rc = audio_song_load(buf, (size_t)n);
    }
    free(buf);
    fclose(f);
    return rc;
}

int64_t audio_song_play(int song, const aud_song_opts_t *o)
{
    ENTER();
    int64_t rc = aud_song_play(s_eng, song, o);
    leave();
    return rc;
}

int64_t audio_song_pause(uint32_t quant)
{
    ENTER();
    int64_t rc = aud_song_pause(s_eng, quant);
    leave();
    return rc;
}

int64_t audio_song_stop(uint32_t quant)
{
    ENTER();
    int64_t rc = aud_song_stop(s_eng, quant);
    leave();
    return rc;
}

int64_t audio_transport(float bpm, int ppqn, int beats, uint32_t quant)
{
    if (!(bpm >= 20 && bpm <= 300) || ppqn < 0 || beats < 0) {
        return AUD_ERR_ARG;
    }
    ENTER();
    int64_t rc = aud_transport(s_eng, (uint32_t)lrintf(bpm * 65536.0f), (uint32_t)ppqn, (uint32_t)beats, quant);
    leave();
    return rc;
}

int audio_transport_stop(void)
{
    ENTER();
    int rc = ok(aud_transport_stop(s_eng));
    leave();
    return rc;
}

int audio_transport_run(bool run)
{
    ENTER();
    int rc = ok(aud_transport_run(s_eng, run));
    leave();
    return rc;
}

bool audio_transport_running(void)
{
    if (!s_lock || !s_task || !s_eng) {
        return true;
    }
    return aud_transport_running(s_eng);
}

void audio_grid(aud_grid_t *g)
{
    memset(g, 0, sizeof(*g));
    if (enter() != AUD_OK) {
        return;
    }
    aud_grid(s_eng, g);
    leave();
}

uint32_t audio_clock(void)
{
    ENTER0();
    uint32_t t = aud_clock(s_eng);
    leave();
    return t;
}

uint32_t audio_heard(void)
{
    ENTER0();
    uint32_t t = aud_heard(s_eng, audio_port_latency());
    leave();
    return t;
}

int64_t audio_insert(int ch, const aud_item_t *items, int n, const aud_edit_opts_t *o)
{
    ENTER();
    int64_t rc = aud_edit(s_eng, AUD_ED_INSERT, ch, 0, 0, items, n, o);
    leave();
    return rc;
}

int64_t audio_update(int ch, uint32_t from, uint32_t to, const aud_item_t *items, int n, const aud_edit_opts_t *o)
{
    ENTER();
    int64_t rc = aud_edit(s_eng, AUD_ED_UPDATE, ch, from, to, items, n, o);
    leave();
    return rc;
}

int64_t audio_delete(int ch, uint32_t from, uint32_t to, const aud_edit_opts_t *o)
{
    ENTER();
    int64_t rc = aud_edit(s_eng, AUD_ED_DELETE, ch, from, to, NULL, 0, o);
    leave();
    return rc;
}

int64_t audio_stop(int ch, const aud_edit_opts_t *o)
{
    ENTER();
    int64_t rc = aud_edit(s_eng, AUD_ED_STOP, ch, 0, 0, NULL, 0, o);
    leave();
    return rc;
}

// ---------------------------------------------------------------------------
// Recording (audio.h)

int audio_record_start(const char *path, const audio_record_opts_t *o)
{
    audio_record_opts_t def = { 0 };
    if (!o) {
        o = &def;
    }
    if (!path || !path[0] || o->channels < 0 || o->channels > 2 || (o->priority != AUD_REC_PRIO_RECORDING && o->priority != AUD_REC_PRIO_PLAYBACK) ||
        o->limit_pct < 0 || o->limit_pct > 100 || (o->ring_kb && (o->ring_kb < REC_MIN_KB || o->ring_kb > 2048))) {
        return AUD_ERR_ARG;
    }
    ENTER();
    int rc = AUD_OK;
    int fd = -1;
    bsp_sd_info_t card = { 0 };
    if (s_rec_stuck) {
        rc = AUD_ERR_IO;
    } else if (s_rec.mem && atomic_load(&s_rec_wfin)) {
        rec_teardown_locked();                  // the last one ended by itself and is still held
    }
    if (rc == AUD_OK && s_rec.mem) {
        rc = AUD_ERR_STATE;                     // recording already
    }
    uint32_t limit = o->limit_pct ? (uint32_t)o->limit_pct : AUD_REC_DEFAULT_LIMIT;
    if (rc == AUD_OK) {
        bsp_sd_refresh_usage();
        bsp_sd_get_info(&card);
        if (card.state != BSP_SD_MOUNTED) {
            rc = AUD_ERR_IO;
        } else if (aud_rec_card_full(card.total_bytes, card.free_bytes, limit)) {
            rc = AUD_ERR_CARDFULL;
        }
    }
    int channels = o->channels ? o->channels : s_chans;
    if (rc == AUD_OK) {
        // The ring in PSRAM (never so much that the OS's reserve is touched), shorter if it has to be.
        size_t slot_bytes = (size_t)BLOCK * (size_t)channels * sizeof(int16_t);
        size_t want = (size_t)(o->ring_kb ? o->ring_kb : CONFIG_SOLANA_AUDIO_REC_BUFFER_KB) * 1024;
        size_t min = (size_t)REC_MIN_KB * 1024 < want ? (size_t)REC_MIN_KB * 1024 : want;
        size_t reserve = (size_t)CONFIG_SOLANA_AUDIO_RESERVE_KB * 1024;
        size_t free_ = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        size_t room = free_ > reserve ? free_ - reserve : 0;
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
        if (room > largest) {
            room = largest;
        }
        while (want > room && want / 2 >= min) {
            want /= 2;
        }
        uint32_t slots = (uint32_t)(want / (slot_bytes + sizeof(uint16_t)));
        s_rec.mem = want <= room && slots >= 2 ? heap_caps_malloc(aud_rec_mem_size(slots, BLOCK, (uint32_t)channels), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
        // The writer's buffer: whole 4 KB clusters (so a write is whole sectors and clusters, the shape the card
        // and FatFs are fastest at), as big as internal RAM allows down to REC_MIN_CHUNK.
        uint32_t cb = (uint32_t)CONFIG_SOLANA_AUDIO_REC_WRITE_KB * 1024;
        while (cb > REC_MIN_CHUNK && cb > want / 4) {
            cb /= 2;                            // a short ring keeps room for several chunks
        }
        s_rec.chunk = NULL;
        for (; s_rec.mem && cb >= REC_MIN_CHUNK && !s_rec.chunk; cb /= 2) {
            s_rec.chunk = heap_caps_malloc(cb, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            s_rec.chunk_bytes = cb;
        }
        s_rec.chunk_bytes -= s_rec.chunk_bytes % (uint32_t)(2 * channels);
        if (!s_rec.mem || !s_rec.chunk || !aud_rec_init(&s_rec.ring, s_rec.mem, slots, BLOCK, (uint32_t)s_chans, (uint32_t)channels)) {
            rc = AUD_ERR_NOMEM;
        }
    }
    if (rc == AUD_OK) {
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        uint8_t h[AUD_REC_HEADER_BYTES];
        aud_rec_wav_header(h, s_rate, (uint32_t)channels, 0);
        if (fd < 0 || !rec_write_all(fd, h, sizeof(h))) {
            rc = AUD_ERR_IO;
        }
    }
    if (rc == AUD_OK) {
        if (!s_rec_room) {
            s_rec_room = xSemaphoreCreateBinary();
            s_rec_done = xSemaphoreCreateBinary();
        }
        xSemaphoreTake(s_rec_room, 0);
        xSemaphoreTake(s_rec_done, 0);
        s_rec.fd = fd;
        s_rec.boosted = false;
        atomic_store(&s_rec_boosts, 0);
        s_rec_underruns0 = audio_port_underruns();
        s_rec.base_prio = CONFIG_SOLANA_AUDIO_REC_TASK_PRIO;
        s_rec.boost_prio = CONFIG_SOLANA_AUDIO_REC_LIFT_PRIO < CONFIG_SOLANA_AUDIO_TASK_PRIO
                               ? CONFIG_SOLANA_AUDIO_REC_LIFT_PRIO
                               : CONFIG_SOLANA_AUDIO_TASK_PRIO - 1;     // never up with the mixer
        s_rec.card_total = card.total_bytes;
        s_rec.card_free = card.free_bytes;
        s_rec.channels = channels;
        s_rec.prio = o->priority;
        s_rec.limit_pct = limit;
        s_rec.rate = s_rate;
        atomic_store(&s_rec_req, false);
        atomic_store(&s_rec_wfin, false);
        atomic_store(&s_rec_reason, AUD_REC_STOP_NONE);
        atomic_store(&s_rec_bytes, 0);
        atomic_store(&s_rec_stalls, 0);
        atomic_store(&s_rec_stall_ms, 0);
        int pct = rec_card_pct(0, 0);
        atomic_store(&s_rec_card_pct, pct < 0 ? 0 : (uint32_t)pct);
        if (xTaskCreate(rec_writer, "audio_rec", REC_STACK, NULL, CONFIG_SOLANA_AUDIO_REC_TASK_PRIO, &s_rec.task) != pdPASS) {
            s_rec.task = NULL;
            s_rec.fd = -1;
            rc = AUD_ERR_NOMEM;
        } else {
            s_rec.task_started = true;
            s_rec_any = true;
            if (REC_SINGLE_BLOCK) {
                // One block per command, the bus handed back at once: a card's long programming stalls then
                // no longer freeze the screen (bsp_sd.c). Put back by the writer when the file is closed.
                s_rec.single_prev = bsp_sd_single_block_writes_get();
                bsp_sd_single_block_writes(true);
            }
            atomic_store(&s_rec_live, true);    // the mixer taps from its next block
            ESP_LOGI(TAG, "recording: %s, %lu Hz, %d ch, ring %u KB, chunk %u B, pause %d ms under %d%%, %s first", path, (unsigned long)s_rate,
                     channels, (unsigned)(s_rec.ring.slots * s_rec.ring.slot_bytes / 1024), (unsigned)s_rec.chunk_bytes, REC_PAUSE_MS,
                     CONFIG_SOLANA_AUDIO_REC_PACE_PCT,
                     o->priority == AUD_REC_PRIO_PLAYBACK ? "playback" : "recording");
        }
    }
    if (rc != AUD_OK) {
        if (fd >= 0) {
            close(fd);
            unlink(path);
        }
        if (s_rec.mem && !s_rec.task_started) {
            heap_caps_free(s_rec.mem);
            heap_caps_free(s_rec.chunk);
            s_rec.mem = NULL;
            s_rec.chunk = NULL;
        }
    }
    leave();
    return rc;
}

static void rec_fill(audio_record_status_t *o)
{
    memset(o, 0, sizeof(*o));
    o->active = s_rec.mem && !atomic_load(&s_rec_req);
    o->reason = atomic_load(&s_rec_reason);
    o->channels = s_rec.channels;
    o->rate = s_rec.rate;
    o->bytes = atomic_load(&s_rec_bytes);
    o->ms = s_rec.channels && s_rec.rate ? (uint32_t)((uint64_t)o->bytes / (2 * (uint32_t)s_rec.channels) * 1000 / s_rec.rate) : 0;
    o->dropped_blocks = aud_rec_lost_blocks(&s_rec.ring);
    o->stalls = atomic_load(&s_rec_stalls);
    o->stall_ms = atomic_load(&s_rec_stall_ms);
    o->card_used_pct = atomic_load(&s_rec_card_pct);
    if (s_rec.mem) {
        o->ring_used_pct = aud_rec_used_slots(&s_rec.ring) * 100 / s_rec.ring.slots;
        o->ring_bytes = s_rec.ring.slots * s_rec.ring.slot_bytes;
    }
}

int audio_record_stop(audio_record_status_t *out)
{
    if (!s_lock) {
        return AUD_ERR_NODEV;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool any = s_rec_any;
    // Never waits for the writer: the caller is an app callback (the app watchdog stops one that takes 200 ms,
    // and a badge lost the app that way), and the writer may have seconds of ring to put on the card behind the
    // screen. The recording is ended (the mixer closes the ring at its next block); the writer finishes the file
    // in the background, and what it held is freed by the next status, start or release.
    if (s_rec.mem) {
        if (atomic_load(&s_rec_wfin)) {
            rec_teardown_locked();
        } else if (s_rec.task_started) {
            rec_halt(AUD_REC_STOP_USER);
        }
    }
    if (out) {
        rec_fill(out);
    }
    xSemaphoreGive(s_lock);
    return any ? AUD_OK : AUD_ERR_STATE;
}

void audio_record_status(audio_record_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);     // never starts the engine
    if (s_rec.mem && atomic_load(&s_rec_wfin)) {
        rec_teardown_locked();                  // it ended by itself: free what it held, the figures stay
    }
    rec_fill(out);
    xSemaphoreGive(s_lock);
}

void audio_stats(audio_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    out->transport_running = true;
    out->rate = s_rate;
    out->channels = (uint32_t)s_chans;
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);     // stats never start the engine
    if (s_task && s_eng) {
        aud_stats_t st;
        aud_stats(s_eng, &st);
        out->dropped_events = st.dropped_events;
        out->voices_active = st.voices_active;
        out->pool_used = st.pool_used;
        out->pool_free = st.pool_free;
        out->stale = st.stale;
        out->ignored = st.ignored;
        out->ramps_dropped = st.ramps_dropped;
        out->tl_rejected = st.tl_rejected;
        out->tl_late = st.tl_late;
        out->tl_free = st.tl_free;
        out->clipped = st.clipped;
        out->voices_stolen = st.voices_stolen;
        out->echo_dropped = st.echo_dropped;
        out->timeline_size = st.timeline_size;
        out->transport_running = st.running != 0;
        out->running = true;
        out->dac_awake = !atomic_load(&s_asleep);
        out->cpu = atomic_load(&s_cpu) / 100.0f;
        out->peak_cpu = atomic_load(&s_cpu_peak) / 100.0f;
        out->underruns = audio_port_underruns();
        out->latency_frames = audio_port_latency();
    }
    xSemaphoreGive(s_lock);
}
