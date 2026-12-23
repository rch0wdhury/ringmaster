#!/bin/sh
# SPDX-License-Identifier: MIT
# The application experiment: the small buffer manager under a YCSB-style
# read workload whose working set changes against a fixed pool. One run per
# configuration, with a time series. Reads only.
#
# usage: app.sh <rm_bufmgr> <file or block device> > app.jsonl
#
# The phases, D seconds each (default 10). The number is the working set as
# a multiple of the pool:
#   1 cold      8x: most page reads fault
#   2 warming   shrinks to 0.5x: faults die out
#   3 warm      0.5x: everything is in memory
#   4 shift     8x on pages never seen: faults at once
#   5 contended 8x, with HOGS processes competing for the same CPU
#   6 recovery  8x
BUFMGR=${1:?path to rm_bufmgr}
TARGET=${2:?file or block device}
D=${D:-10}
HOGS=${HOGS:-2}
POOL=${POOL:-262144}
BIG=${BIG:-8}
CPU=${CPU:-2}
MODES=${MODES:-"irq iopoll hybrid sqpoll sqiopoll auto"}
SCHED=${SCHED:-"$BIG:$D,$BIG-0.5:$D,0.5:$D,${BIG}s:$D,$BIG:$D:b$HOGS,$BIG:$D"}

for mode in $MODES; do
	extra=""
	[ "$mode" = auto ] && [ -n "${AUTO_LANES:-}" ] && extra="-A $AUTO_LANES"
	"$BUFMGR" -f "$TARGET" -m "$mode" -p "$POOL" -c "$CPU" -S "$SCHED" \
		-i "${INTERVAL:-100}" $extra -j ||
		echo "{\"mode\":\"$mode\",\"error\":true}"
done
