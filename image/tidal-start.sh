#!/bin/sh
# Start the Tidal stack on the QNX target. Logs go to /tmp/tidal-*.log and slog2.
cd /data/tidal/bin
rm -f /dev/shmem/tidal_state      # fresh shared state on every start
./lungsim      > /tmp/tidal-lungsim.log 2>&1 &
waitfor /dev/tidal/hw 5
./tidal-guard -s -p /data/tidal/bin/ventd > /tmp/tidal-guard.log 2>&1 &
./tidal-web    > /tmp/tidal-web.log 2>&1 &
sleep 2
./tidal-stat
