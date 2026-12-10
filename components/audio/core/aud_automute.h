#pragma once
// The DAC mute policy of the mixer task (audio.c), kept apart so the host tests can drive it block by block.
//
// A block counts as silent when its peak is at most AUD_AUTOMUTE_LSB: the stray +-1 or 2 LSB a decaying
// release tail leaves are inaudible, but an exact-zero test let them restart the "silent" count again and
// again, and every restart that crossed the mute point cost a driver mute and unmute (I2C writes, a ramp
// and a 15 ms stall of the mixer): an on/off chatter that is audible as crackle and pops. The DAC is
// muted only after AUD_AUTOMUTE_HOLD_MS of continuous silence (and never before the DMA ring has drained,
// so no queued sound is cut off), and unmuted only by a block above the threshold. Sub-threshold blocks
// while muted stay muted. A failed I2C transfer leaves the state unchanged, so the next block retries,
// at most AUD_AUTOMUTE_RETRIES times in a row (a dead bus must not stall the mixer every block).

#include <stdbool.h>
#include <stdint.h>

#define AUD_AUTOMUTE_LSB        2
#define AUD_AUTOMUTE_HOLD_MS    500
#define AUD_AUTOMUTE_RETRIES    3

typedef struct {
    uint32_t silent_blocks;     // consecutive silent blocks
    uint32_t hold_blocks;       // silent blocks needed before muting
    uint8_t failures;
    bool muted;                 // what the mixer believes the DAC is
} aud_automute_t;

static inline void aud_automute_init(aud_automute_t *m, uint32_t rate, int block, int dma_blocks)
{
    uint32_t hold = (uint32_t)((uint64_t)AUD_AUTOMUTE_HOLD_MS * rate / 1000 / (uint32_t)block);
    uint32_t ring = (uint32_t)dma_blocks + 1;
    m->silent_blocks = 0;
    m->hold_blocks = hold > ring ? hold : ring;
    m->failures = 0;
    m->muted = false;
}

// Decide for one rendered block of peak `peak` (largest |sample|). mute(bool) is the port call: true on
// success. Returns true if it called it.
static inline bool aud_automute_block(aud_automute_t *m, int peak, bool (*mute)(bool))
{
    bool silent = peak <= AUD_AUTOMUTE_LSB;
    if (silent) {
        if (m->silent_blocks < UINT32_MAX) {
            m->silent_blocks++;
        }
        if (m->muted || m->silent_blocks <= m->hold_blocks || m->failures >= AUD_AUTOMUTE_RETRIES) {
            return false;
        }
        if (mute(true)) {
            m->muted = true;
            m->failures = 0;
        } else {
            m->failures++;
        }
        return true;
    }
    m->silent_blocks = 0;
    if (!m->muted && m->failures == 0) {
        return false;
    }
    // Unmute is retried until it works (a muted badge is the worse failure), but not every block forever.
    if (mute(false)) {
        m->muted = false;
        m->failures = 0;
    } else if (m->failures < 255) {
        m->failures++;
    }
    return true;
}
