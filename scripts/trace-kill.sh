#!/bin/bash
# Record a QNX kernel trace while the controller is killed, then print the takeover timeline.
# usage: scripts/trace-kill.sh [outdir]   (needs the stack running and tidal-web on :8080)
set -e
cd "$(dirname "$0")/.."
OUT=${1:-/tmp/tidal-trace}; mkdir -p "$OUT"
Q=scripts/qssh; A=http://127.0.0.1:8080
read V G L W < <(curl -s $A/api/state | python3 -c "import json,sys;p=json.load(sys.stdin)['pids'];print(p['ventd'],p['guard'],p['lungsim'],0)")
W=$($Q 'pidin -F "%a %N" | grep tidal-web' | awk '{print $1}')
# under the security policy (secure mode) only the debug type tidal_trace_t may trace
$Q 'rm -f /tmp/kill.kev; T=; [ -e /proc/boot/secpol.bin ] && T="on -T tidal_trace_t"; $T /system/bin/tracelogger -w -s 1 -f /tmp/kill.kev > /dev/null 2>&1 &'
sleep 0.5
curl -s -X POST "$A/api/action?do=kill" > /dev/null
sleep 2
scp -q -P ${SSH_PORT:-2240} -i ${QNX_KEY:-$HOME/.ssh/qnx-tidal-vm_ed25519} -o StrictHostKeyChecking=no \
    -o UserKnownHostsFile=/dev/null root@127.0.0.1:/tmp/kill.kev "$OUT/"
traceprinter -f "$OUT/kill.kev" > "$OUT/kill.txt"
python3 tools/trace_takeover.py "$OUT/kill.txt" --ventd $V --guard $G --lungsim $L --web $W --ms 2.5
