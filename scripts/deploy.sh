#!/bin/bash
# Copy freshly built binaries to a running QNX guest and (re)start the stack.
# usage: scripts/deploy.sh [ARCH]
set -e
cd "$(dirname "$0")/.."
ARCH=${1:-x86_64}
Q=scripts/qssh
$Q 'kill $(cat /tmp/tidal-guard-loop.pid 2>/dev/null) 2>/dev/null; slay -f -Q tidal-web tidal-guard ventd lungsim tidal-plant 2>/dev/null; rm -f /dev/shmem/tidal_state /dev/shmem/tidal_hwregs; mkdir -p /data/tidal/bin' || true
tar -C build/$ARCH -cf - tidal-plant lungsim ventd tidal-guard tidal-web tidal-stat | $Q 'tar -C /data/tidal/bin -xf -'
$Q 'cat > /data/tidal/start.sh' < image/tidal-start.sh
$Q 'chmod +x /data/tidal/start.sh; /data/tidal/start.sh < /dev/null > /tmp/tidal-start.log 2>&1 &'
sleep 4; $Q 'cat /tmp/tidal-start.log'
