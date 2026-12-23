#!/bin/sh
# SPDX-License-Identifier: MIT
# Run every test. usage: run_tests.sh <build dir> <scratch dir or block device>
# Exit 0 only if nothing failed. A test that exits 77 was skipped.
BUILD=${1:-build}
SCRATCH=${2:-/var/tmp}

if [ -b "$SCRATCH" ]; then
	TARGET=$SCRATCH		# a block device: its first 8 MiB are overwritten
else
	TARGET=$SCRATCH/rm_test.$$.dat
	trap 'rm -f "$TARGET"' EXIT
fi

pass=0; fail=0; skip=0
run() {
	"$@"
	rc=$?
	if [ $rc -eq 0 ]; then pass=$((pass + 1))
	elif [ $rc -eq 77 ]; then skip=$((skip + 1))
	else fail=$((fail + 1)); echo "FAILED (exit $rc): $*"
	fi
}

echo "kernel $(uname -r), target $TARGET"
run "$BUILD/test_policy"
run "$BUILD/test_lanes" "$TARGET"
for mode in cycle auto probe irq iopoll hybrid sqpoll sqiopoll; do
	run "$BUILD/test_integrity" "$TARGET" "$mode" "${RM_TEST_OPS:-20000}" "${RM_TEST_QD:-32}"
done
# Depth 1 on the lanes with a kernel submission thread: the accounting bug
# fixed in 0.2.1 showed only here, as a wait that never returned.
TMO=""
command -v timeout >/dev/null 2>&1 && TMO="timeout 300"
for mode in sqpoll sqiopoll; do
	run $TMO "$BUILD/test_integrity" "$TARGET" "$mode" "${RM_TEST_OPS1:-50000}" 1
done
echo "SUMMARY kernel=$(uname -r) pass=$pass fail=$fail skip=$skip"
[ $fail -eq 0 ]
