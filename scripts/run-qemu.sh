#!/bin/bash
# Boot the mkqnximage-built QNX 8.0 x86_64 image in QEMU with user-mode
# networking (no bridge, no root needed). Forwards:
#   host 127.0.0.1:2240 -> QNX sshd :22
#   host 127.0.0.1:8080 -> tidal-web :8080
# usage: scripts/run-qemu.sh <vm-dir> [-h]   (-h = headless, console to <vm-dir>/output/qemu.out)
set -e
VM=${1:?vm dir (where mkqnximage was run)}; shift || true
cd "$VM"
SSH_PORT=${SSH_PORT:-2240}
WEB_PORT=${WEB_PORT:-8080}
RAM=$(sed -n "s/^--ram='\?\([^']*\)'\?$/\1/p" local/options 2>/dev/null | tail -1); RAM=${RAM:-512M}
CPUS=${CPUS:-2}
ACCEL=(-cpu max)
[ -w /dev/kvm ] && ACCEL=(-enable-kvm -cpu host)
ARGS=(-smp "$CPUS" "${ACCEL[@]}" -m "$RAM" -pidfile output/qemu.pid
      -drive file=output/disk-qemu.vmdk,if=ide,id=drv0
      -netdev user,id=net0,hostfwd=tcp:127.0.0.1:${SSH_PORT}-:22,hostfwd=tcp:127.0.0.1:${WEB_PORT}-:8080
      -device virtio-net-pci,netdev=net0
      -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0
      -kernel output/ifs.bin)
if [ "$1" = "-h" ]; then
  exec qemu-system-x86_64 "${ARGS[@]}" -display none -serial file:output/qemu.out -daemonize
else
  exec qemu-system-x86_64 "${ARGS[@]}" -nographic -serial mon:stdio
fi
