// Host test for core/os_forceclose: make -C main/core/tests/forceclose test
#include <stdio.h>
#include "../../os_forceclose.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    os_fc_t t;
    os_fc_init(&t);

    // One key alone never arms or fires, however long.
    CHECK(os_fc_update(&t, true, false, 0) == OS_FC_NONE);
    CHECK(!os_fc_due(&t, 60000));
    CHECK(os_fc_update(&t, false, true, 61000) == OS_FC_NONE);
    CHECK(!os_fc_due(&t, 120000));

    // Both down: arms at the moment the second goes down, due at exactly 5 s.
    CHECK(os_fc_update(&t, true, false, 1000) == OS_FC_NONE);
    CHECK(os_fc_update(&t, true, true, 2000) == OS_FC_ARM);
    CHECK(os_fc_update(&t, true, true, 2500) == OS_FC_NONE);     // another event: not a new arm
    CHECK(os_fc_remaining_ms(&t, 3000) == 4000);
    CHECK(!os_fc_due(&t, 6999));
    CHECK(os_fc_due(&t, 7000));
    CHECK(!os_fc_due(&t, 7001));                                 // once per hold
    CHECK(os_fc_remaining_ms(&t, 7001) == 0);
    CHECK(os_fc_update(&t, true, true, 8000) == OS_FC_NONE);     // still held: no second close
    CHECK(!os_fc_due(&t, 20000));

    // Letting go of either key disarms; pressing again restarts the 5 s.
    CHECK(os_fc_update(&t, true, false, 9000) == OS_FC_DISARM);
    CHECK(!os_fc_due(&t, 30000));
    CHECK(os_fc_update(&t, true, true, 10000) == OS_FC_ARM);
    CHECK(os_fc_update(&t, false, true, 13000) == OS_FC_DISARM);
    CHECK(!os_fc_due(&t, 15000));
    CHECK(os_fc_update(&t, true, true, 16000) == OS_FC_ARM);
    CHECK(!os_fc_due(&t, 20999));
    CHECK(os_fc_due(&t, 21000));

    // Both released at once.
    CHECK(os_fc_update(&t, false, false, 22000) == OS_FC_DISARM);
    CHECK(os_fc_update(&t, false, false, 22100) == OS_FC_NONE);

    // A timer firing after release finds nothing due.
    os_fc_init(&t);
    CHECK(os_fc_update(&t, true, true, 0) == OS_FC_ARM);
    CHECK(os_fc_update(&t, false, false, 4990) == OS_FC_DISARM);
    CHECK(!os_fc_due(&t, 5000));

    if (fails) {
        printf("%d failed\n", fails);
        return 1;
    }
    printf("forceclose: ok\n");
    return 0;
}
