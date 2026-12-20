/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdbool.h>
#include "../include/hw/arm/gzvm-msi.h"

int main(void)
{
    assert(gzvm_msi_count(10, 48, 112) == 10);
    assert(gzvm_msi_count(0, 48, 112) == 0);
    assert(gzvm_msi_count(128, 48, 112) == 64);
    assert(gzvm_msi_count(128, 48, 74) == 26);
    assert(gzvm_msi_count(1, 48, 47) == 0);
    for (unsigned n = 0; n <= 64; n++) {
        unsigned accepted = 0;

        for (int intid = 0; intid < 1024; intid++) {
            bool valid = gzvm_msi_contains(intid - 32, 48, n);

            assert(valid == (intid >= 80 && (unsigned)intid < 80 + n));
            accepted += valid;
        }
        assert(accepted == n);
    }
    return 0;
}
