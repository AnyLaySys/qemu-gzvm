/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>
#include <assert.h>
#include "../accel/gzvm/placement.h"

int main(void)
{
    for (int n = 1; n <= 64; n++) {
        assert(gzvm_boot_pin_seconds(n) == ((n == 4 || n == 8) ? 60 : 15));
    }
    int boot[] = { 0, 1, 2, 3, 1, 2, 3, 0 };
    for (int id = 0; id < 8; ++id) {
        assert(gzvm_host_cpu(id, gzvm_placement(59999, 50000)) == boot[id]);
        assert(gzvm_host_cpu(id, gzvm_placement(60000, 50000)) == id);
        assert(gzvm_host_cpu(id, gzvm_placement(169999, 50000)) == id);
        assert(gzvm_host_cpu(id, gzvm_placement(170000, 15000)) == (id ? 1 : 4));
        assert(gzvm_host_cpu(id, gzvm_placement(180000, 0)) == id);
    }
    assert(gzvm_host_cpu(8, GZ_BOOT) == -1);
    assert(gzvm_next_check_ms(0, 0) == 60000);
    assert(gzvm_next_check_ms(59999, 0) == 1);
    assert(gzvm_next_check_ms(60000, 60000) == 110000);
    assert(gzvm_next_check_ms(169999, 1) == 14999);
    assert(gzvm_next_check_ms(170000, 14999) == 1);
    assert(gzvm_next_check_ms(170000, 15000) == 100);
    assert(gzvm_next_check_ms(180000, 0) == 15000);
    return 0;
}
