#!/bin/bash
# SPDX-License-Identifier: MIT
# Boot a kernel in QEMU and run the Ringmaster tests inside it.
# usage: run_vm.sh <bzImage> <dir with static test binaries> [work dir]
# Needs: qemu-system-x86_64 busybox-static cpio gzip; root (for /dev/console).
# Uses KVM if /dev/kvm exists, otherwise software emulation (slow but exact).
set -eu
KERNEL=${1:?bzImage}; BINS=${2:?static build dir}; WORK=${3:-$(mktemp -d)}
HERE=$(cd "$(dirname "$0")" && pwd)
BUSYBOX=${BUSYBOX:-$(command -v busybox)}
ROOT=$WORK/initramfs
rm -rf "$ROOT"; mkdir -p "$ROOT"/{bin,dev,proc,sys,rm}
cp "$BUSYBOX" "$ROOT/bin/busybox"
cp "$HERE/init" "$ROOT/init"; chmod +x "$ROOT/init"
cp "$BINS"/test_policy "$BINS"/test_lanes "$BINS"/test_integrity "$BINS"/rm_bench "$BINS"/rm_bufmgr "$BINS"/rm_thresh "$ROOT/rm/"
cp "$HERE/../run_tests.sh" "$ROOT/rm/"
mknod "$ROOT/dev/console" c 5 1
(cd "$ROOT" && find . | cpio -o -H newc 2>/dev/null | gzip -1) > "$WORK/initramfs.cpio.gz"
truncate -s 64M "$WORK/nvme.img" "$WORK/virtio.img"
ACCEL=tcg; [ -w /dev/kvm ] && ACCEL=kvm
qemu-system-x86_64 -machine pc,accel=$ACCEL -cpu max -smp 2 -m 1024 \
  -kernel "$KERNEL" -initrd "$WORK/initramfs.cpio.gz" \
  -append "console=ttyS0 panic=-1 loglevel=4 nvme.poll_queues=2" \
  -nographic -no-reboot \
  -drive file="$WORK/nvme.img",if=none,id=nv0,format=raw \
  -device nvme,serial=ringmaster0,drive=nv0 \
  -drive file="$WORK/virtio.img",if=none,id=vb0,format=raw \
  -device virtio-blk-pci,drive=vb0 | tee "$WORK/vm.log"
grep -q "RM-VM-END" "$WORK/vm.log" || { echo "VM did not finish"; exit 1; }
! grep -q "RM-VM-RESULT .* exit=[1-9]" "$WORK/vm.log"
