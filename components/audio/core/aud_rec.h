#pragma once

// The recording clip: the rendered blocks on their way to a WAV file, kept in RAM (PSRAM) until the recording is
// over, then written to the card by a task of audio.c. Nothing is written to the card while the music plays, so the
// card's long stalls (a cheap card can take 100s of ms to program one block, holding the SPI bus the screen shares)
// cannot touch the sound or the screen during a recording.
//
// Portable and free of ESP-IDF and FreeRTOS, like the rest of core/: the badge, the emulator and the host tests
// compile it unchanged. One producer (aud_clip_push, aud_clip_close: the mixer) and one consumer (the writer,
// after aud_clip_closed): the two share only the byte count and the closed flag, which are atomic.

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Why a recording ended (audio_record_status_t.reason).
enum {
    AUD_REC_STOP_NONE = 0,          // still recording, or never started
    AUD_REC_STOP_USER = 1,          // audio_record_stop() (or the app ended)
    AUD_REC_STOP_CARD_FULL = 2,     // (unused since clips: a card without room for a clip refuses the start)
    AUD_REC_STOP_IO_ERROR = 3,      // the file could not be written (a write failed, or the card went away)
    AUD_REC_STOP_CLIP_FULL = 4,     // the clip filled up: the recording ended by itself at its maximum length
};

#define AUD_REC_HEADER_BYTES    44          // a canonical PCM WAV header
#define AUD_REC_DEFAULT_LIMIT   90          // percent of the card a clip may fill it to
#define AUD_REC_STEP_MS         5000        // clip lengths come in steps of this
#define AUD_REC_MAX_BYTES       0x7FFFF000u // a WAV's sizes are 32 bit

typedef struct {
    uint8_t *mem;               // the clip, `cap` bytes
    size_t cap;                 // whole blocks
    uint32_t frames;            // frames per block
    uint32_t src_ch, dst_ch;    // channels the mixer renders, channels in the file (1 or 2)
    uint32_t block_bytes;
    atomic_size_t used;         // bytes recorded; written by the producer
    atomic_bool closed;         // the producer is done: nothing more will come
} aud_clip_t;

// Bytes of one second of the file.
size_t aud_clip_bytes_per_s(uint32_t rate, uint32_t dst_ch);
// The longest clip, in steps of step_ms and at most max_ms (0: no cap), that fits in `room` bytes. 0: none does.
uint32_t aud_clip_ms_for_room(size_t room, uint32_t rate, uint32_t dst_ch, uint32_t step_ms, uint32_t max_ms);
// Bytes to allocate for a clip of `ms` (whole blocks of `frames`).
size_t aud_clip_bytes_for_ms(uint32_t ms, uint32_t rate, uint32_t dst_ch, uint32_t frames);

// mem: cap_bytes (rounded down to whole blocks). src_ch and dst_ch are 1 or 2: a mono file from a stereo mix is
// the average of the two; a stereo file from a mono mix repeats the channel.
bool aud_clip_init(aud_clip_t *c, void *mem, size_t cap_bytes, uint32_t frames, uint32_t src_ch, uint32_t dst_ch);

// Producer. One rendered block (frames x src_ch int16, interleaved). False: no room for a whole block (the clip is
// full; nothing was taken).
bool aud_clip_push(aud_clip_t *c, const int16_t *pcm);
void aud_clip_close(aud_clip_t *c);
bool aud_clip_closed(const aud_clip_t *c);
size_t aud_clip_used(const aud_clip_t *c);
static inline const uint8_t *aud_clip_data(const aud_clip_t *c) { return c->mem; }

// The 44-byte header of a PCM16 WAV with data_bytes of samples after it.
void aud_rec_wav_header(uint8_t out[AUD_REC_HEADER_BYTES], uint32_t rate, uint32_t channels, uint32_t data_bytes);

// Whether the card is as full as the limit says (0 total: unknown, not full).
// used = total - free; true when used * 100 >= total * limit_pct.
bool aud_rec_card_full(uint64_t total_bytes, uint64_t free_bytes, uint32_t limit_pct);
