#pragma once
#include <stddef.h>
#include <stdint.h>
#include "bsp.h"

extern int16_t *g_played;
extern size_t g_played_frames, g_played_cap;
extern _Atomic int g_port_us;
extern _Atomic size_t g_psram_free;
extern _Atomic uint64_t g_sd_total, g_sd_free;
extern _Atomic bsp_sd_state_t g_sd_state;
extern _Atomic int g_write_delay_ms, g_write_fail, g_write_calls, g_write_max;
extern _Atomic int g_prio_sets, g_prio_now;
extern _Atomic int g_single_on, g_single_sets;
size_t port_played_frames(void);
