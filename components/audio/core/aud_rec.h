#pragma once

// The recording tap: the rendered blocks on their way to a WAV file.
//
// The mixer task (the producer) copies each rendered block into a ring of
// block-sized slots; the writer task (the consumer) drains the ring in chunks
// to the file. Portable and free of ESP-IDF and FreeRTOS, like the rest of
// core/: the badge, the emulator and the host tests compile it unchanged. The
// tasks, the file and the SD card are audio.c's.
//
// Threads. One producer (aud_rec_push, aud_rec_gap, aud_rec_close) and one
// consumer (aud_rec_pull, aud_rec_finished) at a time; they share nothing but
// the ring's two counters, which are atomic. Neither side ever waits here:
// what to do when the ring is full is the caller's policy (aud_rec_push says
// false).
//
// A block the producer gave up on (AUD_REC_PRIO_PLAYBACK: the ring was full
// and the mixer does not wait) is a gap: the consumer expands it to a block of
// silence in its place, so the file keeps the time of the music and the
// recording never shifts against what was played.

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// What a recording gives up first when the ring is full (the engine flag).
enum {
    AUD_REC_PRIO_RECORDING = 0,     // keep the file complete: the mixer waits for room (playback may stutter)
    AUD_REC_PRIO_PLAYBACK = 1,      // keep playback smooth: the block is left out of the file (silence in its place)
};

// Why a recording ended (audio_record_status_t.reason).
enum {
    AUD_REC_STOP_NONE = 0,          // still recording, or never started
    AUD_REC_STOP_USER = 1,          // audio_record_stop() (or the app ended)
    AUD_REC_STOP_CARD_FULL = 2,     // the card reached the limit (90 % by default)
    AUD_REC_STOP_IO_ERROR = 3,      // a write failed or the card went away
    AUD_REC_STOP_STALLED = 4,       // priority recording: the card took no data for too long
    AUD_REC_STOP_SIZE = 5,          // the WAV's size limit
};

#define AUD_REC_HEADER_BYTES    44          // a canonical PCM WAV header
#define AUD_REC_DEFAULT_LIMIT   90          // percent of the card
#define AUD_REC_MAX_BYTES       0x7FFFF000u // a file ends here (a WAV's sizes are 32 bit; FAT32 stops at 4 GB)

typedef struct {
    uint8_t *mem;               // the slots, then the gap counters (aud_rec_mem_size)
    uint16_t *gap;              // per slot: blocks lost just before it
    uint32_t slots;
    uint32_t frames;            // frames per block (a slot)
    uint32_t src_ch, dst_ch;    // channels the mixer renders, channels in the file (1 or 2)
    uint32_t slot_bytes;
    atomic_uint head;           // slots pushed (free running); written by the producer
    atomic_uint tail;           // slots pulled (free running); written by the consumer
    atomic_uint tail_gap;       // blocks lost after the last slot, published by aud_rec_close
    atomic_bool closed;         // the producer is done: nothing more will come
    atomic_uint lost_total;     // blocks left out of the file
    // producer only
    uint32_t p_gap;
    // consumer only
    uint32_t c_off, c_gap_left;   // bytes into the slot; bytes of silence owed
    bool c_tail_done;
} aud_rec_t;

// Bytes of memory for `slots` slots of `frames` frames of `dst_ch` channels.
size_t aud_rec_mem_size(uint32_t slots, uint32_t frames, uint32_t dst_ch);
// mem: that many bytes, 4 aligned. src_ch and dst_ch are 1 or 2: a mono file
// from a stereo mix is the average of the two; a stereo file from a mono mix
// repeats the channel.
bool aud_rec_init(aud_rec_t *r, void *mem, uint32_t slots, uint32_t frames, uint32_t src_ch, uint32_t dst_ch);

// Producer. One rendered block (frames x src_ch int16, interleaved). False:
// the ring has no free slot (nothing was taken).
bool aud_rec_push(aud_rec_t *r, const int16_t *pcm);
// Producer: this block cannot be recorded; the file gets silence for it.
void aud_rec_gap(aud_rec_t *r);
// Producer: no more blocks. Publishes the trailing gap, then `closed`.
void aud_rec_close(aud_rec_t *r);
uint32_t aud_rec_free_slots(const aud_rec_t *r);

// Consumer. Up to cap bytes of the stream, in order, with each lost block as a
// block of zeros: returns the bytes written to dst (cap is rounded down to
// whole frames; 0 when there is nothing to give).
size_t aud_rec_pull(aud_rec_t *r, uint8_t *dst, size_t cap);
uint32_t aud_rec_used_slots(const aud_rec_t *r);    // slots waiting (lost blocks not counted)
// Closed, and everything has been pulled.
bool aud_rec_finished(const aud_rec_t *r);
uint32_t aud_rec_lost_blocks(const aud_rec_t *r);

// The 44-byte header of a PCM16 WAV with data_bytes of samples after it.
void aud_rec_wav_header(uint8_t out[AUD_REC_HEADER_BYTES], uint32_t rate, uint32_t channels, uint32_t data_bytes);

// Whether the card is as full as the limit says (0 total: unknown, not full).
// used = total - free; true when used * 100 >= total * limit_pct.
bool aud_rec_card_full(uint64_t total_bytes, uint64_t free_bytes, uint32_t limit_pct);
