#!/bin/sh
# Start the Tidal stack on the QNX target. Logs go to /tmp/tidal-*.log and slog2.
cd /data/tidal/bin
rm -f /dev/shmem/tidal_state      # fresh shared state on every start
./lungsim      > /tmp/tidal-lungsim.log 2>&1 &
waitfor /dev/tidal/hw 5
# The guard is restarted if it ever exits; a restarted guard re-registers with
# the driver and supervises the controller that is already running.
# -L enables the fault lab (demo build): tidal-web may ask the guard to kill,
# freeze or demote the controller. Leave it out on anything near a patient.
( while :; do ./tidal-guard -L -s -p /data/tidal/bin/ventd >> /tmp/tidal-guard.log 2>&1; sleep 1; done ) < /dev/null > /dev/null 2>&1 &
echo $! > /tmp/tidal-guard-loop.pid
./tidal-web    > /tmp/tidal-web.log 2>&1 &
sleep 2
./tidal-stat
