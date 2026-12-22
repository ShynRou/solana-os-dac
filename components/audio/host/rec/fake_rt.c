// A host stand-in for what audio.c needs of ESP-IDF, so the recording service (audio.c: the mixer tap, the
// writer task, the file, the card limit) can run on a PC with real threads and be tested end to end:
// FreeRTOS tasks, notifications and semaphores on pthreads, a fake output port that records what the mixer
// plays, a fake SD card (the numbers audio.c asks bsp_sd_get_info for), and a write the tests can slow
// down or fail (the linker wraps it: --wrap=write).
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "audio_port.h"
#include "bsp.h"
#include "fake_rt.h"

// ---- tasks
struct emu_task {
    pthread_t th;
    pthread_mutex_t m;
    pthread_cond_t c;
    unsigned notify;
    TaskFunction_t fn;
    void *arg;
};
static __thread struct emu_task *tls_self;

static void *task_main(void *p)
{
    struct emu_task *t = p;
    tls_self = t;
    t->fn(t->arg);
    return NULL;
}

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out)
{
    struct emu_task *t = calloc(1, sizeof(*t));
    pthread_mutex_init(&t->m, NULL);
    pthread_cond_init(&t->c, NULL);
    t->fn = fn;
    t->arg = arg;
    if (out) {
        *out = t;
    }
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 512 * 1024);
    return pthread_create(&t->th, &a, task_main, t) == 0 ? pdPASS : pdFAIL;
}

void vTaskDelete(TaskHandle_t t)
{
    if (!t) {
        pthread_exit(NULL);
    }
}

static void deadline(struct timespec *ts, uint32_t ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

void vTaskDelay(TickType_t ticks)
{
    usleep(ticks * 10 * 1000);
}

BaseType_t xTaskGenericNotify(TaskHandle_t t, uint32_t value, eNotifyAction action)
{
    pthread_mutex_lock(&t->m);
    t->notify++;
    pthread_cond_signal(&t->c);
    pthread_mutex_unlock(&t->m);
    return pdPASS;
}

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks)
{
    struct emu_task *t = tls_self;
    struct timespec ts;
    deadline(&ts, ticks * 10);
    pthread_mutex_lock(&t->m);
    while (!t->notify) {
        if (pthread_cond_timedwait(&t->c, &t->m, &ts) == ETIMEDOUT) {
            break;
        }
    }
    uint32_t n = t->notify;
    t->notify = clear ? 0 : (n ? n - 1 : 0);
    pthread_mutex_unlock(&t->m);
    return n;
}

// ---- semaphores
struct emu_sem {
    pthread_mutex_t m;
    pthread_cond_t c;
    int count, max;
};

SemaphoreHandle_t emu_sem_create(int count, int max, bool mutex)
{
    struct emu_sem *s = calloc(1, sizeof(*s));
    pthread_mutex_init(&s->m, NULL);
    pthread_cond_init(&s->c, NULL);
    s->count = count;
    s->max = max;
    return s;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    struct timespec ts;
    deadline(&ts, ticks == portMAX_DELAY ? 0 : ticks * 10);
    pthread_mutex_lock(&s->m);
    while (!s->count) {
        if (ticks == portMAX_DELAY) {
            pthread_cond_wait(&s->c, &s->m);
        } else if (pthread_cond_timedwait(&s->c, &s->m, &ts) == ETIMEDOUT) {
            break;
        }
    }
    BaseType_t ok = s->count > 0;
    if (ok) {
        s->count--;
    }
    pthread_mutex_unlock(&s->m);
    return ok ? pdTRUE : pdFALSE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    pthread_mutex_lock(&s->m);
    if (s->count < s->max) {
        s->count++;
    }
    pthread_cond_signal(&s->c);
    pthread_mutex_unlock(&s->m);
    return pdTRUE;
}

// ---- time, heap, log, nvs
int64_t esp_timer_get_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

_Atomic size_t g_psram_free = 8u << 20;
size_t heap_caps_get_free_size(uint32_t caps)
{
    return (caps & MALLOC_CAP_SPIRAM) ? g_psram_free : 400u << 10;
}
size_t heap_caps_get_largest_free_block(uint32_t caps)
{
    return heap_caps_get_free_size(caps);
}

void esp_log_write(esp_log_level_t level, const char *tag, const char *fmt, ...)
{
    if (!getenv("REC_TEST_LOG")) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    printf("  [%s] ", tag);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    return mode == NVS_READONLY ? ESP_ERR_NVS_NOT_FOUND : ESP_OK;
}
void nvs_close(nvs_handle_t h) {}
esp_err_t nvs_commit(nvs_handle_t h) { return ESP_OK; }
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *v) { return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v) { return ESP_OK; }

// ---- the output: records what the mixer plays, paced so a test runs faster than real time
int16_t *g_played;
size_t g_played_frames, g_played_cap;
_Atomic int g_port_us = 2000;               // wall time per 256-frame block (8 ms of audio at 32 kHz)
static int s_port_channels = 2;
static pthread_mutex_t s_pm = PTHREAD_MUTEX_INITIALIZER;

bool audio_port_probe(void) { return true; }
int audio_port_start(uint32_t rate, int channels, int block)
{
    s_port_channels = channels;
    return 0;
}
int audio_port_write(const int16_t *pcm, int frames, uint32_t timeout_ms)
{
    pthread_mutex_lock(&s_pm);
    if (g_played_frames + (size_t)frames > g_played_cap) {
        g_played_cap = g_played_cap ? g_played_cap * 2 : 1 << 20;
        g_played = realloc(g_played, g_played_cap * (size_t)s_port_channels * sizeof(int16_t));
    }
    memcpy(g_played + g_played_frames * (size_t)s_port_channels, pcm, (size_t)frames * (size_t)s_port_channels * sizeof(int16_t));
    g_played_frames += (size_t)frames;
    pthread_mutex_unlock(&s_pm);
    usleep((useconds_t)g_port_us);
    return frames;
}
void audio_port_stop(void) {}
void audio_port_sleep(bool asleep) {}
bool audio_port_mute(bool muted) { return true; }
uint32_t audio_port_underruns(void) { return 0; }
uint32_t audio_port_latency(void) { return 1536; }
size_t port_played_frames(void)
{
    pthread_mutex_lock(&s_pm);
    size_t n = g_played_frames;
    pthread_mutex_unlock(&s_pm);
    return n;
}

// ---- the card
_Atomic uint64_t g_sd_total = 100ull << 20, g_sd_free = 80ull << 20;
_Atomic bsp_sd_state_t g_sd_state = BSP_SD_MOUNTED;
void bsp_sd_refresh_usage(void) {}
void bsp_sd_get_info(bsp_sd_info_t *o)
{
    memset(o, 0, sizeof(*o));
    o->state = g_sd_state;
    o->total_bytes = g_sd_total;
    o->free_bytes = g_sd_free;
}

// ---- the card's single-block mode (bsp_sd.c on the badge): audio.c turns it on for a recording and puts it back
_Atomic int g_single_on, g_single_sets;
void bsp_sd_single_block_writes(bool on) { g_single_on = on; g_single_sets++; }
bool bsp_sd_single_block_writes_get(void) { return g_single_on; }
void bsp_sd_write_stats(bsp_sd_wstats_t *out) { memset(out, 0, sizeof(*out)); }

// ---- fwrite the tests can slow down or fail
_Atomic int g_write_delay_ms, g_write_fail, g_write_calls, g_write_max;
ssize_t __real_write(int fd, const void *p, size_t n);
ssize_t __wrap_write(int fd, const void *p, size_t n)
{
    if (g_write_fail && n > 100) {
        return -1;                  // the header's 44 bytes still go through
    }
    if (g_write_delay_ms && n > 100) {
        usleep((useconds_t)g_write_delay_ms * 1000);
    }
    if (n > 100) {
        g_write_calls++;
        if ((int)n > g_write_max) {
            g_write_max = (int)n;
        }
    }
    ssize_t r = __real_write(fd, p, n);
    uint64_t b = r > 0 ? (uint64_t)r : 0;
    g_sd_free = g_sd_free > b ? g_sd_free - b : 0;
    return r;
}

// ---- task priorities: the mixer's boosting of the writer is counted
_Atomic int g_prio_sets, g_prio_now = -1;
void vTaskPrioritySet(TaskHandle_t t, UBaseType_t prio)
{
    g_prio_sets++;
    g_prio_now = (int)prio;
}
