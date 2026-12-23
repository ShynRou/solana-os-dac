// The recording clip (aud_rec.h).

#include <string.h>
#include "aud_rec.h"

size_t aud_clip_bytes_per_s(uint32_t rate, uint32_t dst_ch)
{
    return (size_t)rate * dst_ch * sizeof(int16_t);
}

uint32_t aud_clip_ms_for_room(size_t room, uint32_t rate, uint32_t dst_ch, uint32_t step_ms, uint32_t max_ms)
{
    size_t per_s = aud_clip_bytes_per_s(rate, dst_ch);
    if (!per_s || !step_ms) {
        return 0;
    }
    uint64_t ms = (uint64_t)room * 1000 / per_s;
    ms -= ms % step_ms;
    if (max_ms && ms > max_ms) {
        ms = max_ms - max_ms % step_ms;
    }
    return (uint32_t)ms;
}

size_t aud_clip_bytes_for_ms(uint32_t ms, uint32_t rate, uint32_t dst_ch, uint32_t frames)
{
    uint64_t fr = ((uint64_t)ms * rate + 999) / 1000;
    fr = (fr + frames - 1) / frames * frames;
    return (size_t)(fr * dst_ch * sizeof(int16_t));
}

bool aud_clip_init(aud_clip_t *c, void *mem, size_t cap_bytes, uint32_t frames, uint32_t src_ch, uint32_t dst_ch)
{
    if (!c || !mem || !frames || src_ch < 1 || src_ch > 2 || dst_ch < 1 || dst_ch > 2) {
        return false;
    }
    memset(c, 0, sizeof(*c));
    c->mem = mem;
    c->frames = frames;
    c->src_ch = src_ch;
    c->dst_ch = dst_ch;
    c->block_bytes = frames * dst_ch * (uint32_t)sizeof(int16_t);
    c->cap = cap_bytes / c->block_bytes * c->block_bytes;
    atomic_init(&c->used, 0);
    atomic_init(&c->closed, false);
    return c->cap > 0;
}

bool aud_clip_push(aud_clip_t *c, const int16_t *pcm)
{
    size_t used = atomic_load_explicit(&c->used, memory_order_relaxed);
    if (used + c->block_bytes > c->cap) {
        return false;
    }
    int16_t *dst = (int16_t *)(void *)(c->mem + used);
    if (c->src_ch == c->dst_ch) {
        memcpy(dst, pcm, c->block_bytes);
    } else if (c->dst_ch == 1) {
        for (uint32_t i = 0; i < c->frames; i++) {
            dst[i] = (int16_t)(((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) >> 1);
        }
    } else {
        for (uint32_t i = 0; i < c->frames; i++) {
            dst[2 * i] = dst[2 * i + 1] = pcm[i];
        }
    }
    atomic_store_explicit(&c->used, used + c->block_bytes, memory_order_release);
    return true;
}

void aud_clip_close(aud_clip_t *c)
{
    atomic_store_explicit(&c->closed, true, memory_order_release);
}

bool aud_clip_closed(const aud_clip_t *c)
{
    return atomic_load_explicit(&c->closed, memory_order_acquire);
}

size_t aud_clip_used(const aud_clip_t *c)
{
    return atomic_load_explicit(&c->used, memory_order_acquire);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

void aud_rec_wav_header(uint8_t out[AUD_REC_HEADER_BYTES], uint32_t rate, uint32_t channels, uint32_t data_bytes)
{
    memcpy(out, "RIFF", 4);
    put32(out + 4, 36 + data_bytes);
    memcpy(out + 8, "WAVEfmt ", 8);
    put32(out + 16, 16);
    put16(out + 20, 1);                         // PCM
    put16(out + 22, channels);
    put32(out + 24, rate);
    put32(out + 28, rate * channels * 2);
    put16(out + 32, channels * 2);
    put16(out + 34, 16);
    memcpy(out + 36, "data", 4);
    put32(out + 40, data_bytes);
}

bool aud_rec_card_full(uint64_t total_bytes, uint64_t free_bytes, uint32_t limit_pct)
{
    if (!total_bytes || free_bytes > total_bytes) {
        return false;
    }
    return (total_bytes - free_bytes) * 100 >= total_bytes * (uint64_t)limit_pct;
}
