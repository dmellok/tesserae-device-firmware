#include "ble_photo_interval.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    ble_photo_interval_t state = {0};
    assert(!ble_photo_interval_due(&state, 0, 0, 0));
    assert(!ble_photo_interval_due(&state, 0, 1, 0));
    assert(!ble_photo_interval_due(&state, 1199999, 1, 1));
    assert(ble_photo_interval_due(&state, 1200000, 1, 0));
    assert(!ble_photo_interval_due(&state, 1200100, 1, 0));
    assert(!ble_photo_interval_due(&state, 1300000, 1, 1));
    assert(!ble_photo_interval_due(&state, 1800000, 1, 1));
    assert(ble_photo_interval_due(&state, 2050000, 1, 0));
    assert(!ble_photo_interval_due(&state, 2050001, 1, 1));
    assert(!ble_photo_interval_due(&state, 9000000, 1, 0));
    /* Reconnection while waiting for a retry resets its timer and budget. */
    assert(!ble_photo_interval_due(&state, 10000000, 3, 0));
    assert(ble_photo_interval_due(&state, 11200000, 3, 0));
    assert(!ble_photo_interval_due(&state, 11200100, 3, 3));
    assert(!ble_photo_interval_due(&state, 11300000, 5, 3));
    assert(!ble_photo_interval_due(&state, 12000000, 5, 0));
    assert(ble_photo_interval_due(&state, 12500000, 5, 0));
    assert(!ble_photo_interval_due(&state, 12500010, 5, 3));
    assert(!ble_photo_interval_due(&state, 20000000, 5, 0));
    puts("BLE photo interval: setup delay, collision budget, reconnect, stale callback PASS");
}
