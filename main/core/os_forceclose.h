#pragma once

// The force-close combination: SELECT and CANCEL held together for
// OS_FC_HOLD_MS closes the app on screen, whatever it is doing. Pure logic (no
// ESP-IDF, no LVGL), tested on the host (core/tests/forceclose). os.c feeds it
// from the button task, and a one-shot esp_timer asks it whether the hold is
// due: neither runs on the OS task or in the app, so a hung app can't stop it.

#include <stdbool.h>
#include <stdint.h>

#define OS_FC_HOLD_MS   5000

typedef struct {
    bool held;          // both keys are down
    int64_t since_ms;   // when the second of them went down
    bool fired;         // this hold already asked for the close
} os_fc_t;

typedef enum {
    OS_FC_NONE,
    OS_FC_ARM,          // both keys just went down: start the OS_FC_HOLD_MS timer
    OS_FC_DISARM,       // one of them came up: stop it
} os_fc_act_t;

void os_fc_init(os_fc_t *t);

// The keys' state after a button event (every event, changed or not).
os_fc_act_t os_fc_update(os_fc_t *t, bool select_down, bool back_down, int64_t now_ms);

// Asked when the timer fires: true once per hold, when both keys have been
// down for OS_FC_HOLD_MS.
bool os_fc_due(os_fc_t *t, int64_t now_ms);

// ms until the close (0 when due or not held): for a countdown.
int32_t os_fc_remaining_ms(const os_fc_t *t, int64_t now_ms);
