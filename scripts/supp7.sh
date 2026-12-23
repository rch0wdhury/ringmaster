#!/bin/sh
# SPDX-License-Identifier: MIT
# Supplement to the final run (0.7.0), after an outside review of the paper.
# The library and rm_bench are those of round 7, unchanged; rm_thresh is new.
#
# usage: supp7.sh <build dir> <block device or file> <cpu> 1
#        supp7.sh <build dir> <block device or file> <cpu> 2 <table>
#
# Part 1 needs nothing from round 7 (about 45 minutes):
#   a. the four changing schedules again, with a trace of every 10 ms epoch
#      in every repeat: round 7 traced the first repeat only, and the time
#      the controller takes to follow a change is read from the traces
#   b. what a thread's wait for the CPU looks like on this machine, alone
#      and with the CPU shared: the signal the threshold baseline uses
#   c. the reversal of REVERSE with less CPU work per request, where the
#      rate should show the change by itself
#   d. phases too short to follow: two workloads alternating every 4 s down
#      to every 0.1 s
#
# Part 2 is the threshold baseline, rm_thresh, with the table of thresholds
# found from round 7 and part 1 (about 25 minutes). <table> is its -x
# argument, e.g. poll=64,lazy=64,busy=15,spoll=64,slane=hybrid,slazy=1
#
# Everything goes to the out dir (default s7), one file per run, packed as
# s7.tar.gz at the end of each part. Reads only.
BUILD=${1:?build dir}
TARGET=${2:?file or block device}
CPU=${3:?cpu to pin the benchmark thread to}
PART=${4:?part: 1 or 2}
TABLE=${5:-}
OUT=${OUT:-s7}
PH=${PH:-10}			# seconds per phase of the four schedules
SECS=${SECS:-6}			# seconds per static run
REPEAT=${REPEAT:-3}
REPEAT_SW=${REPEAT_SW:-2}	# the sweeps of parts 1c and 1d
REV_LONG=${REV_LONG:-40}	# first phase of the reversal sweep, seconds
REV_SHORT=${REV_SHORT:-15}
ALT_RUN=${ALT_RUN:-16}		# seconds per alternating run, where 32 phases allow
HOGS=${HOGS:-2}
BENCH=$BUILD/rm_bench
THRESH=$BUILD/rm_thresh
HERE=$(dirname "$0")

case "$PART" in
1) ;;
2) [ -n "$TABLE" ] || { echo "part 2 needs the table of thresholds" >&2; exit 2; } ;;
*) echo "part: 1 or 2" >&2; exit 2 ;;
esac
[ -x "$BENCH" ] && [ -x "$THRESH" ] || { echo "build first: $BENCH, $THRESH" >&2; exit 1; }

# The schedules of round 7, unchanged.
DEPTH="0:$PH:q8,0:$PH:q128,2000:$PH:q128,0:$PH:b$HOGS:q128,0:$PH:q128,0:$PH:q8"
DRIFT="0:$PH,0-50000:$PH,50000:$PH,0:$PH,0:$PH:b$HOGS,0:$PH"
SHARE="0:$((PH / 2)),0:$((PH * 3)):b$HOGS,0:$((PH / 2))"
REVERSE="2000:$((PH * 13 / 2)):q32,2000:$((PH * 3 / 2)):q128,2000:$((PH * 3 / 2)):q32"

mkdir -p "$OUT" || exit 1
say() { echo "$(date +%H:%M:%S) $*" >&2; }

bench() {	# file schedule depth mode [extra rm_bench flags]; always traced
	file=$1; sched=$2; depth=$3; mode=$4; shift 4
	echo "$(date +%s) $file" >> "$OUT/runs.log"
	"$BENCH" -f "$TARGET" -m "$mode" -I -d "$depth" -c "$CPU" -S "$sched" \
		-i 100 -N "$file" -E "$OUT/trace_$file.txt" "$@" -j > "$OUT/$file.jsonl" ||
		echo "{\"label\":\"$file\",\"mode\":\"$mode\",\"error\":true}" >> "$OUT/$file.jsonl"
}

thresh() {	# file schedule depth table; always traced
	file=$1; sched=$2; depth=$3; table=$4
	echo "$(date +%s) $file" >> "$OUT/runs.log"
	"$THRESH" -f "$TARGET" -I -d "$depth" -c "$CPU" -S "$sched" \
		-i 100 -N "$file" -E "$OUT/trace_$file.txt" -x "$table" -j > "$OUT/$file.jsonl" ||
		echo "{\"label\":\"$file\",\"mode\":\"thresh\",\"error\":true}" >> "$OUT/$file.jsonl"
}

# "a,b" repeated to n phases of len seconds each
alt() {	# a b len phases
	s=""; i=0
	while [ "$i" -lt "$4" ]; do
		if [ $((i % 2)) -eq 0 ]; then p=$1; else p=$2; fi
		s="$s${s:+,}$(echo "$p" | sed "s/LEN/$3/")"
		i=$((i + 1))
	done
	echo "$s"
}

# The phase lengths of part 1d and how many phases each run gets: about
# ALT_RUN seconds, an even number of phases, at most 32.
ALT_LENS="4 1 0.5 0.25 0.1"
alt_phases() {	# len
	awk -v l="$1" -v t="$ALT_RUN" 'BEGIN { n = int(t / l + 0.5); if (n > 32) n = 32; if (n < 2) n = 2; n -= n % 2; print n }'
}
ALT_LANE_A="0:LEN:q8";       ALT_LANE_B="0:LEN:q128"
ALT_SUB_A="2000:LEN:q32";    ALT_SUB_B="2000:LEN:q128"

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
	echo "schedules: depth=$DEPTH drift=$DRIFT share=$SHARE reverse=$REVERSE repeat=$REPEAT secs=$SECS"
	echo "supplement: part=$PART table=$TABLE"
} > "$OUT/machine_part$PART.txt" 2>&1


if [ "$PART" = 1 ]; then

# 1a. The changing schedules with a trace in every repeat.
r=1
while [ "$r" -le "$REPEAT" ]; do
	say "1a: schedules with traces, repeat $r of $REPEAT"
	bench depth_auto_r$r   "$DEPTH"   8  auto
	bench reverse_auto_r$r "$REVERSE" 32 auto
	bench reverse_irq_r$r  "$REVERSE" 32 irq
	bench share_auto_r$r   "$SHARE"   32 auto
	bench drift_auto_r$r   "$DRIFT"   32 auto
	r=$((r + 1))
done

# 1b. The wait for the CPU, with the lane held: on interrupts and polling,
#     alone and shared. The table never acts (busy=0); the trace has the
#     waiting share of every epoch.
say "1b: the shared-CPU signal"
thresh probe_irq_depth    "$DEPTH" 8  "poll=0,lazy=0,busy=0"
thresh probe_iopoll_depth "$DEPTH" 8  "poll=1,lane=iopoll,lazy=0,busy=0"
thresh probe_irq_share    "$SHARE" 32 "poll=0,lazy=0,busy=0"
thresh probe_iopoll_share "$SHARE" 32 "poll=1,lane=iopoll,lazy=0,busy=0"

# 1c. The reversal with less CPU work per request. With 2 us (REVERSE) the
#     thread is the bottleneck at both depths and the rate does not move;
#     with less it should, and the rate alone should do.
r=1
while [ "$r" -le "$REPEAT_SW" ]; do
	for t in 500 1000; do
		say "1c: reversal with $t ns of work, repeat $r of $REPEAT_SW"
		s="$t:$REV_LONG:q32,$t:$REV_SHORT:q128,$t:$REV_SHORT:q32"
		bench rev${t}_irq_r$r          "$s" 32 irq
		bench rev${t}_irq_rateonly_r$r "$s" 32 irq -X
		bench rev${t}_irq_q10_r$r      "$s" 32 irq -X -q 10
	done
	r=$((r + 1))
done

# 1d. Phases too short to follow. Two workloads alternate: a shallow and a
#     deep queue (the better lane differs), and depth 32 and 128 with 2 us
#     of work (the better submit policy differs). The controller runs at
#     every phase length. A fixed configuration delivers the mean of its
#     two rates whatever the length, so those run at 1 s and, as a check
#     of that, at the shortest.
r=1
while [ "$r" -le "$REPEAT_SW" ]; do
	for len in $ALT_LENS; do
		n=$(alt_phases "$len")
		say "1d: phases of $len s ($n phases), repeat $r of $REPEAT_SW"
		a=$(alt "$ALT_LANE_A" "$ALT_LANE_B" "$len" "$n")
		b=$(alt "$ALT_SUB_A" "$ALT_SUB_B" "$len" "$n")
		bench altlane_${len}_auto_r$r "$a" 8  auto
		bench altsub_${len}_auto_r$r  "$b" 32 auto
		case "$len" in
		1|0.1)
			for m in irq iopoll; do
				bench altlane_${len}_${m}_rule_r$r "$a" 8  $m -Z 0
				bench altlane_${len}_${m}_lazy_r$r "$a" 8  $m -Z 2
				bench altsub_${len}_${m}_rule_r$r  "$b" 32 $m -Z 0
				bench altsub_${len}_${m}_lazy_r$r  "$b" 32 $m -Z 2
			done
			bench altlane_${len}_liburing_wait_r$r "$a" 8  liburing -B 32
			bench altsub_${len}_liburing_wait_r$r  "$b" 32 liburing -B 32
			;;
		esac
	done
	r=$((r + 1))
done

fi

if [ "$PART" = 2 ]; then

# 2a. The baseline on the four schedules of round 7.
r=1
while [ "$r" -le "$REPEAT" ]; do
	say "2a: threshold baseline on the schedules, repeat $r of $REPEAT"
	thresh depth_thresh_r$r   "$DEPTH"   8  "$TABLE"
	thresh share_thresh_r$r   "$SHARE"   32 "$TABLE"
	thresh drift_thresh_r$r   "$DRIFT"   32 "$TABLE"
	thresh reverse_thresh_r$r "$REVERSE" 32 "$TABLE"
	r=$((r + 1))
done

# 2b. The baseline on the short phases and the reversal sweep of part 1.
r=1
while [ "$r" -le "$REPEAT_SW" ]; do
	for len in $ALT_LENS; do
		n=$(alt_phases "$len")
		say "2b: baseline, phases of $len s, repeat $r of $REPEAT_SW"
		thresh altlane_${len}_thresh_r$r "$(alt "$ALT_LANE_A" "$ALT_LANE_B" "$len" "$n")" 8  "$TABLE"
		thresh altsub_${len}_thresh_r$r  "$(alt "$ALT_SUB_A" "$ALT_SUB_B" "$len" "$n")"  32 "$TABLE"
	done
	for t in 500 1000; do
		thresh rev${t}_thresh_r$r "$t:$REV_LONG:q32,$t:$REV_SHORT:q128,$t:$REV_SHORT:q32" 32 "$TABLE"
	done
	r=$((r + 1))
done

# 2c. Is the baseline's mechanism Ringmaster's? Each of its four states,
#     held, against the same lane and submit policy pinned in the library.
say "2c: the baseline's four states against the pinned lanes"
for qd in 32 128; do
	s="2000:$SECS:q$qd"
	thresh fix_q${qd}_thresh_irq_rule    "$s" $qd "poll=0,lazy=0,busy=0"
	thresh fix_q${qd}_thresh_irq_lazy    "$s" $qd "poll=0,lazy=1,busy=0"
	thresh fix_q${qd}_thresh_iopoll_rule "$s" $qd "poll=1,lane=iopoll,lazy=0,busy=0"
	thresh fix_q${qd}_thresh_iopoll_lazy "$s" $qd "poll=1,lane=iopoll,lazy=1,busy=0"
	bench  fix_q${qd}_irq_rule           "$s" $qd irq -Z 0
	bench  fix_q${qd}_irq_lazy           "$s" $qd irq -Z 2
	bench  fix_q${qd}_iopoll_rule        "$s" $qd iopoll -Z 0
	bench  fix_q${qd}_iopoll_lazy        "$s" $qd iopoll -Z 2
done

fi

tar czf "$OUT.tar.gz" "$OUT" && say "part $PART done: $OUT.tar.gz"
