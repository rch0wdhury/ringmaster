#!/bin/sh
# SPDX-License-Identifier: MIT
# The final run (0.7.0), meant for more than one machine with the code frozen.
# Registered file and fixed buffers for every mode unless a variant says not.
# Reads only.
#
# usage: round7.sh <build dir> <block device or file> <cpu> [out dir]
#
# One file per variant and repeat in the out dir (default r7), packed as
# r7.tar.gz at the end. About four hours with the defaults; PH, SECS,
# REPEAT and REPEAT_REV shorten it. The most important runs come first, and the
# first repeat of them is also packed on its own as r7-first.tar.gz after
# about twenty minutes, so that it can be looked at while the rest runs.
#
# The first repeat of each schedule also writes a trace, one line per 10 ms
# controller epoch (trace_*.txt): what the noise on this machine looks like,
# which is what the trial design rests on.
BUILD=${1:?build dir}
TARGET=${2:?file or block device}
CPU=${3:?cpu to pin the benchmark thread to}
OUT=${4:-r7}
PH=${PH:-10}			# seconds per phase
SECS=${SECS:-8}			# seconds per static run
REPEAT=${REPEAT:-3}
REPEAT_REV=${REPEAT_REV:-2}	# the 95-second schedule
HOGS=${HOGS:-2}
BENCH=$BUILD/rm_bench
BUFMGR=$BUILD/rm_bufmgr
HERE=$(dirname "$0")
KL="sqpoll,sqiopoll"

# Six phases: shallow queue; deep queue; deep queue with 2 us of CPU work
# per request; deep queue with the CPU shared; deep queue again; shallow.
DEPTH="0:$PH:q8,0:$PH:q128,2000:$PH:q128,0:$PH:b$HOGS:q128,0:$PH:q128,0:$PH:q8"
# The round-1 schedule, at depth 32: I/O-bound; CPU work rising to 50 us;
# CPU-bound; I/O-bound; CPU shared; I/O-bound.
DRIFT="0:$PH,0-50000:$PH,50000:$PH,0:$PH,0:$PH:b$HOGS,0:$PH"
# A long stretch on a shared CPU at depth 32, between two quiet ones: what
# the trials do when one epoch can hold twice the completions of the next.
SHARE="0:$((PH / 2)),0:$((PH * 3)):b$HOGS,0:$((PH / 2))"

# A reversal the rate does not show (from an outside review of 0.5.0): 2 us
# of CPU work per request throughout, a minute at depth 32, then depth 128,
# then 32 again. The thread is the bottleneck, so the rate hardly moves
# with the depth, but the better submit policy reverses. The long first
# phase lets the retries of the losing policy back off as far as they go.
REVERSE="2000:$((PH * 13 / 2)):q32,2000:$((PH * 3 / 2)):q128,2000:$((PH * 3 / 2)):q32"

mkdir -p "$OUT" || exit 1
say() { echo "$(date +%H:%M:%S) $*" >&2; }

bench() {	# file schedule depth mode [extra rm_bench flags]
	file=$1; sched=$2; depth=$3; mode=$4; shift 4
	echo "$(date +%s) $file" >> "$OUT/runs.log"
	case "$file" in
	*_r1)	set -- "$@" -E "$OUT/trace_$file.txt" ;;
	esac
	"$BENCH" -f "$TARGET" -m "$mode" -I -d "$depth" -c "$CPU" -S "$sched" \
		-i 100 -N "$file" "$@" -j > "$OUT/$file.jsonl" ||
		echo "{\"label\":\"$file\",\"mode\":\"$mode\",\"error\":true}" >> "$OUT/$file.jsonl"
}

# 0. What the machine looked like for these runs.
{
	date -u; uname -r; cat /proc/cmdline
	echo "online: $(cat /sys/devices/system/cpu/online)  smt: $(cat /sys/devices/system/cpu/smt/active 2>/dev/null)"
	echo "governor cpu$CPU: $(cat /sys/devices/system/cpu/cpu$CPU/cpufreq/scaling_governor 2>/dev/null)"
	echo "no_turbo: $(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null)"
	for s in /sys/devices/system/cpu/cpu$CPU/cpuidle/state*; do
		[ -e "$s/name" ] && echo "  $(cat $s/name) latency=$(cat $s/latency)us disabled=$(cat $s/disable)"
	done
	echo "target: $TARGET size=$(blockdev --getsize64 "$TARGET" 2>/dev/null)"
	lscpu 2>/dev/null | grep -E '^(Architecture|Model name|Socket|Core|Thread|CPU\(s\)|NUMA|CPU max MHz|L1d|L2|L3)'
	echo "mem: $(grep MemTotal /proc/meminfo)"
	echo "cpu$CPU: node=$(ls -d /sys/devices/system/cpu/cpu$CPU/node* 2>/dev/null | sed 's/.*node//') siblings=$(cat /sys/devices/system/cpu/cpu$CPU/topology/thread_siblings_list 2>/dev/null)"
	echo "mitigations: $(grep -h . /sys/devices/system/cpu/vulnerabilities/spectre_v2 2>/dev/null | cut -c1-80)"
	echo "liburing: $(pkg-config --modversion liburing 2>/dev/null) cc: $(cc --version 2>/dev/null | head -1)"
	for b in /sys/block/nvme*n*; do
		[ -e "$b" ] && echo "${b##*/}: io_poll=$(cat $b/queue/io_poll 2>/dev/null) numa=$(cat $b/device/numa_node 2>/dev/null) model=$(cat $b/device/model 2>/dev/null | xargs) fw=$(cat $b/device/firmware_rev 2>/dev/null | xargs) sched=$(cat $b/queue/scheduler 2>/dev/null) nr_requests=$(cat $b/queue/nr_requests 2>/dev/null) link=$(cat $b/device/device/current_link_speed 2>/dev/null | xargs)x$(cat $b/device/device/current_link_width 2>/dev/null)"
	done
	echo "poll_queues: $(cat /sys/module/nvme/parameters/poll_queues 2>/dev/null)"
	echo "loadavg: $(cat /proc/loadavg)"
	echo "ringmaster: $(grep -h 'define RM_VERSION_M\|define RM_VERSION_P' "$HERE/../include/ringmaster.h" | awk '{printf "%s.", $3}')"
	echo "schedules: depth=$DEPTH drift=$DRIFT share=$SHARE reverse=$REVERSE repeat=$REPEAT/$REPEAT_REV secs=$SECS"
} > "$OUT/machine.txt" 2>&1

# 1. The changing workload across depths: bare liburing with both submit
#    policies, every fixed mode, the controller with and without the
#    kernel-thread lanes, the controller with one rule taken away at a
#    time, and the two submit policies on their own.
r=1
while [ "$r" -le "$REPEAT" ]; do
	say "depth schedule, repeat $r of $REPEAT"
	bench depth_liburing_each_r$r "$DEPTH" 8 liburing -B 1
	bench depth_liburing_wait_r$r "$DEPTH" 8 liburing -B 32
	for m in irq iopoll hybrid sqpoll sqiopoll auto; do
		bench depth_${m}_r$r "$DEPTH" 8 $m
	done
	bench depth_auto_klanes_r$r       "$DEPTH" 8 auto -A "$KL"
	bench depth_auto_fixed_r$r        "$DEPTH" 8 auto -F
	bench depth_auto_rule_r$r         "$DEPTH" 8 auto -Z 0
	bench depth_auto_lazy_r$r         "$DEPTH" 8 auto -Z 2
	bench depth_irq_rule_r$r          "$DEPTH" 8 irq -Z 0
	bench depth_irq_lazy_r$r          "$DEPTH" 8 irq -Z 2
	bench depth_iopoll_rule_r$r       "$DEPTH" 8 iopoll -Z 0
	bench depth_iopoll_lazy_r$r       "$DEPTH" 8 iopoll -Z 2
	bench depth_auto_klanes_fixed_r$r "$DEPTH" 8 auto -F -A "$KL"
	bench depth_auto_margins_r$r      "$DEPTH" 8 auto -p 0
	bench depth_auto_spin_r$r         "$DEPTH" 8 auto -W 5000
	# ordinary reads, no registered file or fixed buffers: what the
	# registration is worth to bare liburing and to Ringmaster
	bench depth_liburing_each_unreg_r$r "$DEPTH" 8 liburing -B 1 -U
	bench depth_liburing_wait_unreg_r$r "$DEPTH" 8 liburing -B 32 -U
	bench depth_iopoll_unreg_r$r        "$DEPTH" 8 iopoll -U
	bench depth_auto_unreg_r$r          "$DEPTH" 8 auto -U
	bench depth_auto_klanes_unreg_r$r   "$DEPTH" 8 auto -U -A "$KL"
	if [ "$r" -eq 1 ]; then
		tar czf "$OUT-first.tar.gz" "$OUT" && say "first repeat packed: $OUT-first.tar.gz"
	fi
	r=$((r + 1))
done

# 2. A long stretch on a shared CPU.
r=1
while [ "$r" -le "$REPEAT" ]; do
	say "shared CPU, repeat $r of $REPEAT"
	bench share_liburing_each_r$r "$SHARE" 32 liburing -B 1
	bench share_liburing_wait_r$r "$SHARE" 32 liburing -B 32
	for m in irq iopoll hybrid sqpoll auto; do
		bench share_${m}_r$r "$SHARE" 32 $m
	done
	bench share_auto_fixed_r$r  "$SHARE" 32 auto -F
	bench share_auto_klanes_r$r "$SHARE" 32 auto -A "$KL"
	r=$((r + 1))
done

# 2b. A reversal the rate does not show: bare liburing with both submit
#     policies, the submit policy by trial with the queue depth watched
#     (default), with the rate alone (-X), with the rate alone and a 10%
#     band for quiet rates (-X -q 10, the review's proposal), each fixed
#     policy, and the controller with and without the depth.
r=1
while [ "$r" -le "$REPEAT_REV" ]; do
	say "reversal at constant rate, repeat $r of $REPEAT_REV"
	bench reverse_liburing_each_r$r "$REVERSE" 32 liburing -B 1
	bench reverse_liburing_wait_r$r "$REVERSE" 32 liburing -B 32
	bench reverse_irq_r$r           "$REVERSE" 32 irq
	bench reverse_irq_rateonly_r$r  "$REVERSE" 32 irq -X
	bench reverse_irq_q10_r$r       "$REVERSE" 32 irq -X -q 10
	bench reverse_irq_rule_r$r      "$REVERSE" 32 irq -Z 0
	bench reverse_irq_lazy_r$r      "$REVERSE" 32 irq -Z 2
	bench reverse_auto_r$r          "$REVERSE" 32 auto
	bench reverse_auto_rateonly_r$r "$REVERSE" 32 auto -X
	r=$((r + 1))
done

# 3. The round-1 schedule at depth 32, where laziness and polling hurt.
r=1
while [ "$r" -le "$REPEAT" ]; do
	say "depth-32 schedule, repeat $r of $REPEAT"
	bench drift_liburing_each_r$r "$DRIFT" 32 liburing -B 1
	bench drift_liburing_wait_r$r "$DRIFT" 32 liburing -B 32
	for m in irq iopoll hybrid sqpoll auto; do
		bench drift_${m}_r$r "$DRIFT" 32 $m
	done
	bench drift_auto_klanes_r$r "$DRIFT" 32 auto -A "$KL"
	bench drift_auto_fixed_r$r  "$DRIFT" 32 auto -F
	bench drift_auto_rule_r$r   "$DRIFT" 32 auto -Z 0
	bench drift_auto_lazy_r$r   "$DRIFT" 32 auto -Z 2
	bench drift_irq_rule_r$r    "$DRIFT" 32 irq -Z 0
	bench drift_irq_lazy_r$r    "$DRIFT" 32 irq -Z 2
	r=$((r + 1))
done

# 4. The two constants of a trial, on the depth schedule: the price of a
#    core (default 20%) and the margin between equals (default 3%).
say "depth schedule, price of a core and margin"
for p in 5 10 40; do
	bench depth_auto_p${p}        "$DEPTH" 8 auto -p $p
	bench depth_auto_klanes_p${p} "$DEPTH" 8 auto -p $p -A "$KL"
done
for n in 1 6; do
	bench depth_auto_n${n}        "$DEPTH" 8 auto -n $n
	bench depth_auto_klanes_n${n} "$DEPTH" 8 auto -n $n -A "$KL"
done
# ... and the two ways of telling a workload change: without the queue
# depth, and with a 10% band for quiet rates, where a ramp may cost trials.
bench depth_auto_rateonly "$DEPTH" 8 auto -X
bench depth_auto_q10      "$DEPTH" 8 auto -q 10
bench drift_auto_q10      "$DRIFT" 32 auto -q 10

# 5. Queue depth, I/O-bound, every mode with this build.
for qd in 1 2 4 8 16 32 64 128 256; do
	say "qd $qd, no CPU work"
	QD=$qd THINKS=0 CPU=$CPU sh "$HERE/sweep.sh" "$BENCH" "$TARGET" "$SECS" \
		> "$OUT/qd_${qd}_t0.jsonl"
	QD=$qd THINKS=0 MODES=auto AUTO_LANES=$KL CPU=$CPU sh "$HERE/sweep.sh" \
		"$BENCH" "$TARGET" "$SECS" > "$OUT/qdk_${qd}_t0.jsonl"
done

# 5b. The same at three depths with ordinary reads: what the registered
#     file and fixed buffers change for every mode.
for qd in 8 32 128; do
	say "qd $qd, ordinary reads"
	QD=$qd THINKS=0 EXTRA="-U" CPU=$CPU sh "$HERE/sweep.sh" "$BENCH" "$TARGET" \
		"$SECS" > "$OUT/qdunreg_${qd}_t0.jsonl"
done

# 6. CPU work per request at depth 32 and at depth 128.
for qd in 32 128; do
	say "depth $qd, CPU work per request"
	QD=$qd THINKS="500 1000 2000 5000 10000 20000 50000" CPU=$CPU \
		sh "$HERE/sweep.sh" "$BENCH" "$TARGET" "$SECS" \
		> "$OUT/think_qd$qd.jsonl"
	QD=$qd THINKS="500 1000 2000 5000 10000 20000 50000" MODES=auto \
		AUTO_LANES=$KL CPU=$CPU sh "$HERE/sweep.sh" "$BENCH" "$TARGET" \
		"$SECS" > "$OUT/thinkk_qd$qd.jsonl"
done

# 7. The two submit policies on their own, by depth and CPU work: where
#    each one wins.
for qd in 8 32 128; do
	say "depth $qd, the two submit policies"
	for z in 0 2; do
		QD=$qd THINKS="0 500 1000 2000 5000 10000 20000 50000" MODES=irq \
			BATCHES=32 EXTRA="-Z $z" CPU=$CPU sh "$HERE/sweep.sh" \
			"$BENCH" "$TARGET" "$SECS" > "$OUT/submit_z${z}_qd$qd.jsonl"
	done
done

# 8. The buffer manager with this build.
say "buffer manager"
D=$PH HOGS=$HOGS CPU=$CPU sh "$HERE/app.sh" "$BUFMGR" "$TARGET" > "$OUT/app.jsonl"
D=$PH HOGS=$HOGS CPU=$CPU MODES=auto AUTO_LANES=$KL sh "$HERE/app.sh" "$BUFMGR" \
	"$TARGET" > "$OUT/app_klanes.jsonl"

tar czf "$OUT.tar.gz" "$OUT" && say "done: $OUT.tar.gz"
