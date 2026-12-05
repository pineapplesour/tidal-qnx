#!/bin/bash
# Build a bootable QNX 8.0 x86_64 QEMU image that starts Tidal at boot.
# Requires QNX SDP 8.0 (QNX Everywhere licence) with com.qnx.qnx800.host.mkqnximage.
#   source ~/qnx800/qnxsdp-env.sh
#   scripts/build-image.sh [vm-dir]      (default: ./vm)
# Security policy (see docs/security.md):
#   SECPOL=develop scripts/build-image.sh vm-secpol          # record what Tidal does (secpolgenerate)
#   SECPOL=secure POLICY=image/secpol/tidal.policy scripts/build-image.sh vm-secpol
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
VM=$(mkdir -p "${1:-$REPO/vm}" && cd "${1:-$REPO/vm}" && pwd)
: "${QNX_TARGET:?source qnxsdp-env.sh first}"
make -C "$REPO" ARCH=x86_64
KEY=${QNX_KEY:-$HOME/.ssh/qnx-tidal-vm_ed25519}
[ -f "$KEY" ] || ssh-keygen -q -t ed25519 -N "" -C qnx-tidal-vm -f "$KEY"
mkdir -p "$VM/local/snippets"
for f in "$REPO"/image/snippets/*.custom; do
  sed -e "s#@BUILD@#$REPO/build/x86_64#g" -e "s#@REPO@#$REPO#g" "$f" > "$VM/local/snippets/$(basename "$f")"
done
cd "$VM"
mkqnximage --type=qemu --arch=x86_64 --noprompt --force --ssh-ident="$KEY.pub" \
  --ram=512M --cpu=2 --ip=10.0.2.15 --hostname=tidal \
  --secpol="${SECPOL:-no}" --policy="${POLICY:-none}" --build
echo "image ready in $VM/output - boot it with: $REPO/scripts/run-qemu.sh $VM"
