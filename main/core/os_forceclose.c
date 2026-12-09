#include "os_forceclose.h"

void os_fc_init(os_fc_t *t)
{
    t->held = false;
    t->since_ms = 0;
    t->fired = false;
}

os_fc_act_t os_fc_update(os_fc_t *t, bool select_down, bool back_down, int64_t now_ms)
{
    bool both = select_down && back_down;
    if (both && !t->held) {
        t->held = true;
        t->since_ms = now_ms;
        t->fired = false;
        return OS_FC_ARM;
    }
    if (!both && t->held) {
        t->held = false;
        t->fired = false;
        return OS_FC_DISARM;
    }
    return OS_FC_NONE;
}

bool os_fc_due(os_fc_t *t, int64_t now_ms)
{
    if (!t->held || t->fired || now_ms - t->since_ms < OS_FC_HOLD_MS) {
        return false;
    }
    t->fired = true;
    return true;
}

int32_t os_fc_remaining_ms(const os_fc_t *t, int64_t now_ms)
{
    if (!t->held || t->fired) {
        return 0;
    }
    int64_t left = OS_FC_HOLD_MS - (now_ms - t->since_ms);
    return left > 0 ? (int32_t)left : 0;
}
