#!/bin/sh
# Start the Tidal stack on the QNX target. Logs go to /dev/shmem/tidal-*.log (RAM: a real-time
# process must never wait for a disk write; on this VM the disk is emulated IDE) and slog2.
cd /data/tidal/bin
# With a security policy (image built with --secpol, see docs/security.md) each
# process starts in its own type; the policy grants each type only what it
# needs. Without one, run them as plain root processes.
if [ -e /proc/boot/secpol.bin ] || [ -e /dev/secpolgenerate ]; then
    T() { t=$1; shift; on -T "$t" "$@"; }
else
    T() { shift; "$@"; }
fi
rm -f /dev/shmem/tidal_state /dev/shmem/tidal_hwregs   # fresh state on every start
# tidal-plant is the simulated hardware (blower, sensors, lung); it keeps
# running if the driver dies, like a real board.
T tidal_plant_t ./tidal-plant  > /dev/shmem/tidal-plant.log 2>&1 &
waitfor /dev/shmem/tidal_hwregs 5
T tidal_driver_t ./lungsim      > /dev/shmem/tidal-lungsim.log 2>&1 &
waitfor /dev/tidal/hw 5
# The guard is restarted if it ever exits; a restarted guard re-registers with
# the driver and supervises the controller that is already running.
# -d: if the driver dies or hangs, the guard starts a new one from this path.
# -L enables the fault lab (demo build): tidal-web may ask the guard to kill,
# freeze or demote the controller. Leave it out on anything near a patient.
( while :; do T tidal_guard_t ./tidal-guard -L -s -p /data/tidal/bin/ventd -d /data/tidal/bin/lungsim >> /dev/shmem/tidal-guard.log 2>&1; sleep 1; done ) < /dev/null > /dev/null 2>&1 &
echo $! > /tmp/tidal-guard-loop.pid
T tidal_web_t ./tidal-web    > /dev/shmem/tidal-web.log 2>&1 &
sleep 2
./tidal-stat
