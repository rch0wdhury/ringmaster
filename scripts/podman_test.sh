#!/bin/bash
# SPDX-License-Identifier: MIT
# Run the tests inside a podman container built from static binaries, so no
# image has to be pulled. A container shares the host kernel: this checks
# that Ringmaster works under container confinement, not on another kernel.
# usage: podman_test.sh <dir with static test binaries> [seccomp profile]
#   profile "default"    podman's own seccomp filter
#   profile "unconfined" no seccomp filter (default here)
set -eu
BINS=${1:?static build dir}; PROFILE=${2:-unconfined}
HERE=$(cd "$(dirname "$0")" && pwd)
BUSYBOX=${BUSYBOX:-$(command -v busybox)}
ROOT=$(mktemp -d /var/tmp/rm-rootfs.XXXXXX)
trap 'rm -rf "$ROOT"' EXIT
mkdir -p "$ROOT"/{bin,rm,tmp,proc,sys,dev}
cp "$BUSYBOX" "$ROOT/bin/busybox"
for a in sh uname rm cat echo ls; do ln -s busybox "$ROOT/bin/$a"; done
cp "$BINS"/test_policy "$BINS"/test_lanes "$BINS"/test_integrity "$ROOT/rm/"
cp "$HERE/run_tests.sh" "$ROOT/rm/"
SEC=()
[ "$PROFILE" = default ] || SEC=(--security-opt "seccomp=$PROFILE")
# RUNTIME=runc helps on hosts whose cgroup layout crun refuses
RT=(); CG=(--cgroups=disabled)
if [ -n "${RUNTIME:-}" ]; then
	RT=(--runtime "$RUNTIME")
	[ "$RUNTIME" = runc ] && CG=()	# runc cannot run without cgroups
fi
podman --cgroup-manager=cgroupfs --events-backend=file "${RT[@]}" run --rm \
  --network none "${CG[@]}" "${SEC[@]}" \
  --env PATH=/bin --env RM_TEST_OPS="${RM_TEST_OPS:-20000}" \
  --rootfs "$ROOT" /bin/sh /rm/run_tests.sh /rm /tmp
