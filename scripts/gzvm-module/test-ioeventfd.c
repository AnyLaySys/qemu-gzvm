// SPDX-License-Identifier: GPL-2.0-only
/* Run against an idle /dev/gzvm. No guest code, disks or vCPUs. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/gzvm.h>

static int check(int vm, struct gzvm_ioeventfd *io, int expected)
{
    int err = ioctl(vm, GZVM_IOEVENTFD, io) < 0 ? errno : 0;

    if (err != expected) {
        fprintf(stderr, "queue=%llu flags=%u errno=%d expected=%d\n",
                (unsigned long long)io->datamatch, io->flags, err, expected);
        return 1;
    }
    return 0;
}

int main(void)
{
    int dev = open("/dev/gzvm", O_RDWR);
    int a = eventfd(0, 0), b = eventfd(0, 0);
    int failures = 0;

    if (dev < 0 || a < 0 || b < 0) {
        perror("open or eventfd");
        return 1;
    }
    for (int i = 0; i < 8; i++) {
        int vm = ioctl(dev, GZVM_CREATE_VM, 0UL);
        struct gzvm_ioeventfd io = {
            .addr = 0x10001000, .len = 2, .fd = a,
            .flags = GZVM_IOEVENTFD_FLAG_DATAMATCH,
        };
        struct gzvm_userspace_memory_region region = { 0 };

        if (vm < 0) {
            perror("create VM");
            return 1;
        }
        failures += check(vm, &io, 0);
        io.fd = b;
        failures += check(vm, &io, EEXIST);
        io.datamatch = 1;
        failures += check(vm, &io, 0);
        io.flags = 0;
        failures += check(vm, &io, EEXIST);
        io.flags = GZVM_IOEVENTFD_FLAG_DATAMATCH | GZVM_IOEVENTFD_FLAG_DEASSIGN;
        failures += check(vm, &io, 0);
        failures += check(vm, &io, ENOENT);
        if (ioctl(vm, GZVM_SET_USER_MEMORY_REGION, &region) != -1 ||
            errno != EOPNOTSUPP) {
            fprintf(stderr, "empty slot errno=%d\n", errno);
            failures++;
        }
        /* Leave queue 0 assigned for VM teardown. */
        close(vm);
        if (failures) {
            return 1;
        }
    }
    puts("8 VM lifetimes passed");
    return 0;
}
