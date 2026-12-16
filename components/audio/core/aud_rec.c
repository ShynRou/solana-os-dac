// The recording tap (aud_rec.h).

#include <string.h>
#include "aud_rec.h"

size_t aud_rec_mem_size(uint32_t slots, uint32_t frames, uint32_t dst_ch)
{
    return (size_t)slots * frames * dst_ch * sizeof(int16_t) + (size_t)slots * sizeof(uint16_t);
}

bool aud_rec_init(aud_rec_t *r, void *mem, uint32_t slots, uint32_t frames, uint32_t src_ch, uint32_t dst_ch)
{
    if (!r || !mem || slots < 2 || !frames || src_ch < 1 || src_ch > 2 || dst_ch < 1 || dst_ch > 2) {
        return false;
    }
    memset(r, 0, sizeof(*r));
    r->mem = mem;
    r->slots = slots;
    r->frames = frames;
    r->src_ch = src_ch;
    r->dst_ch = dst_ch;
    r->slot_bytes = frames * dst_ch * (uint32_t)sizeof(int16_t);
    r->gap = (uint16_t *)(r->mem + (size_t)slots * r->slot_bytes);
    memset(r->gap, 0, (size_t)slots * sizeof(uint16_t));
    atomic_init(&r->head, 0);
    atomic_init(&r->tail, 0);
    atomic_init(&r->tail_gap, 0);
    atomic_init(&r->closed, false);
    atomic_init(&r->lost_total, 0);
    return true;
}

uint32_t aud_rec_free_slots(const aud_rec_t *r)
{
    uint32_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    return r->slots - (h - t);
}

uint32_t aud_rec_used_slots(const aud_rec_t *r)
{
    uint32_t h = atomic_load_explicit(&r->head, memory_order_acquire);
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    return h - t;
}

bool aud_rec_push(aud_rec_t *r, const int16_t *pcm)
{
    uint32_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (h - t >= r->slots) {
        return false;
    }
    uint32_t slot = h % r->slots;
    int16_t *dst = (int16_t *)(void *)(r->mem + (size_t)slot * r->slot_bytes);
    if (r->src_ch == r->dst_ch) {
        memcpy(dst, pcm, r->slot_bytes);
    } else if (r->dst_ch == 1) {
        for (uint32_t i = 0; i < r->frames; i++) {
            dst[i] = (int16_t)(((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) >> 1);
        }
    } else {
        for (uint32_t i = 0; i < r->frames; i++) {
            dst[2 * i] = dst[2 * i + 1] = pcm[i];
        }
    }
    r->gap[slot] = (uint16_t)(r->p_gap > 0xFFFF ? 0xFFFF : r->p_gap);
    r->p_gap = 0;
    atomic_store_explicit(&r->head, h + 1, memory_order_release);
    return true;
}

void aud_rec_gap(aud_rec_t *r)
{
    if (r->p_gap < 0xFFFF) {
        r->p_gap++;
    }
    atomic_fetch_add_explicit(&r->lost_total, 1, memory_order_relaxed);
}

void aud_rec_close(aud_rec_t *r)
{
    atomic_store_explicit(&r->tail_gap, r->p_gap, memory_order_relaxed);
    r->p_gap = 0;
    atomic_store_explicit(&r->closed, true, memory_order_release);
}

uint32_t aud_rec_lost_blocks(const aud_rec_t *r)
{
    return atomic_load_explicit(&r->lost_total, memory_order_relaxed);
}

bool aud_rec_finished(const aud_rec_t *r)
{
    if (!atomic_load_explicit(&r->closed, memory_order_acquire)) {
        return false;
    }
    return atomic_load_explicit(&r->head, memory_order_acquire) == atomic_load_explicit(&r->tail, memory_order_relaxed) &&
           r->c_gap_left == 0 && r->c_tail_done;
}

size_t aud_rec_pull(aud_rec_t *r, uint8_t *dst, size_t cap)
{
    size_t out = 0;
    for (;;) {
        // Silence owed for lost blocks first (c_gap_left counts bytes, so any chunk size works).
        if (r->c_gap_left > 0) {
            size_t n = cap - out < r->c_gap_left ? cap - out : r->c_gap_left;
            n &= ~(size_t)(2 * r->dst_ch - 1);
            if (n == 0) {
                return out;
            }
            memset(dst + out, 0, n);
            out += n;
            r->c_gap_left -= (uint32_t)n;
            if (r->c_gap_left > 0) {
                return out;
            }
        }
        uint32_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
        uint32_t h = atomic_load_explicit(&r->head, memory_order_acquire);
        if (t == h) {
            // Ring empty. After `closed` (checked after head, so no slot is missed) the trailing gap is owed.
            if (atomic_load_explicit(&r->closed, memory_order_acquire) && !r->c_tail_done &&
                atomic_load_explicit(&r->head, memory_order_acquire) == t) {
                r->c_gap_left = atomic_load_explicit(&r->tail_gap, memory_order_relaxed) * r->slot_bytes;
                r->c_tail_done = true;
                if (r->c_gap_left) {
                    continue;
                }
            }
            return out;
        }
        uint32_t slot = t % r->slots;
        if (r->c_off == 0 && r->gap[slot]) {
            // The gap before this slot is written once, when the slot is first reached.
            r->c_gap_left = (uint32_t)r->gap[slot] * r->slot_bytes;
            r->gap[slot] = 0;
            continue;
        }
        size_t room = cap - out;
        size_t left = r->slot_bytes - r->c_off;
        size_t n = left < room ? left : room;
        n &= ~(size_t)(2 * r->dst_ch - 1);  // whole frames
        if (n == 0) {
            return out;
        }
        memcpy(dst + out, r->mem + (size_t)slot * r->slot_bytes + r->c_off, n);
        out += n;
        r->c_off += (uint32_t)n;
        if (r->c_off >= r->slot_bytes) {
            r->c_off = 0;
            atomic_store_explicit(&r->tail, t + 1, memory_order_release);
        }
    }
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
