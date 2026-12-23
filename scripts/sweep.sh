#!/bin/sh
# SPDX-License-Identifier: MIT
# The static sweep: every fixed configuration, bare liburing, and the
# controller, across workload states from I/O-bound to CPU-bound. One JSON
# line per run.
#
# usage: sweep.sh <rm_bench> <file or block device> [seconds per run] > sweep.jsonl
#
# THINK_NS is the CPU work per completion: 0 is fully I/O-bound, larger
# values emulate a transaction that computes between page faults.
# Reads only, so it is safe on a device that holds data.
#
# Each completion's work is followed at once by its next request
# (rm_bench -I), the way a fiber-based engine faults. That is the pattern in
# which the batch rule has something to decide; BURST=1 goes back to
# refilling in bursts, where max_batch makes no difference.
#
# AUTO_LANES=sqpoll,sqiopoll lets the controller use the lanes that hold a
# kernel thread. CPU=n pins the benchmark thread. EXTRA="-Z 0" hands more
# flags to every run.
BENCH=${1:?path to rm_bench}
TARGET=${2:?file or block device}
SECS=${3:-10}
QD=${QD:-32}
THINKS=${THINKS:-"0 1000 2000 5000 10000 20000 50000 100000"}
MODES=${MODES:-"liburing irq iopoll hybrid sqpoll sqiopoll auto"}
BATCHES=${BATCHES:-"1 32"}
INTER="-I"
[ -n "${BURST:-}" ] && INTER=""
PIN=""
[ -n "${CPU:-}" ] && PIN="-c $CPU"

for think in $THINKS; do
	for mode in $MODES; do
		for batch in $BATCHES; do
			extra=""
			[ "$mode" = auto ] && [ -n "${AUTO_LANES:-}" ] && extra="-A $AUTO_LANES"
			"$BENCH" -f "$TARGET" -m "$mode" -t "$SECS" -d "$QD" \
				-B "$batch" -T "$think" $INTER $PIN $extra ${EXTRA:-} -j ||
				echo "{\"mode\":\"$mode\",\"think_ns\":$think,\"max_batch\":$batch,\"error\":true}"
		done
	done
done
