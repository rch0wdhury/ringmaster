#!/bin/bash
# SPDX-License-Identifier: MIT
# Fetch a stable kernel and build a minimal image for the test VM.
# usage: build_kernel.sh <tag, e.g. v7.3.10> <work dir>
# Needs: git gcc make flex bison bc libelf-dev libssl-dev
set -eu
TAG=${1:?tag}; WORK=${2:?work dir}
SRC=$WORK/linux
mkdir -p "$WORK"
[ -d "$SRC/.git" ] || git clone --depth 1 --branch "$TAG" https://github.com/gregkh/linux "$SRC"
cd "$SRC"
make ARCH=x86_64 tinyconfig >/dev/null
./scripts/config -e 64BIT -e SMP -e PRINTK -e EARLY_PRINTK -e PRINTK_TIME -e TTY \
  -e SERIAL_8250 -e SERIAL_8250_CONSOLE -e BINFMT_ELF -e BINFMT_SCRIPT \
  -e BLK_DEV_INITRD -e RD_GZIP -e DEVTMPFS -e DEVTMPFS_MOUNT -e PROC_FS -e SYSFS \
  -e TMPFS -e SHMEM -e MULTIUSER -e FUTEX -e EPOLL -e EVENTFD -e SIGNALFD -e TIMERFD \
  -e POSIX_TIMERS -e HIGH_RES_TIMERS -e NO_HZ_IDLE -e IO_URING -e AIO -e BLOCK \
  -e PCI -e PCI_MSI -e ACPI -e BLK_DEV_NVME -e VIRTIO_MENU -e VIRTIO_PCI \
  -e VIRTIO_BLK -e BUG -e KALLSYMS -e FILE_LOCKING -e ADVISE_SYSCALLS
make ARCH=x86_64 olddefconfig >/dev/null
make ARCH=x86_64 -j"$(nproc)" bzImage
echo "kernel image: $SRC/arch/x86/boot/bzImage"
