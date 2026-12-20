# Experimental eight-core phone placement

Set GZVM_PHONE_PLACEMENT=1 before starting an eight-vCPU GZVM with
maxcpus=8 on the test phone only. Default off. Requires host CPUs 0–7.
The main loop waits until the next possible transition during boot and active use. It checks every 100 ms while packed or waiting for thread creation. Use the small-core boot mapping for
60 seconds, then spread. After 170 seconds from VM start allow packing
after 15 seconds without events delivered through QEMU UI input.
This is an input inactivity heuristic and may throttle background work.
Direct device passthrough does not feed QEMU UI input. On affinity error
the timer stops. The worker attempts to restore each changed thread's
previous affinity and reports any rollback failure.

This ports placement only. No crosvm guest addresses, Windows kernel hooks
or timer waits are assumed. The native Android build and guest boot still
need validation. Test the map with the following host commands.

    cc -Wall -Wextra -Werror tests/gzvm-placement.c -o /tmp/test-placement
    /tmp/test-placement
