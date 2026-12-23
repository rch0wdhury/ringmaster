#!/bin/sh
# SPDX-License-Identifier: MIT
# What a machine is, for choosing and setting up a test machine. Reads only;
# changes nothing. Run as root for the NVMe details: sudo sh sysinfo.sh
echo "== system"
date -u
uname -srm
cat /etc/os-release 2>/dev/null | grep -E '^(PRETTY_NAME)='
echo "cmdline: $(cat /proc/cmdline)"
cat /sys/class/dmi/id/sys_vendor /sys/class/dmi/id/product_name 2>/dev/null | xargs echo "board:"

echo "== cpu"
lscpu 2>/dev/null | grep -E '^(Architecture|Model name|Socket|Core|Thread|CPU\(s\)|On-line|Off-line|NUMA|CPU max MHz|CPU min MHz|L1d|L2|L3|Flags)' |
	sed -e 's/^\(Flags:\).*\(constant_tsc\).*/\1 ... \2 .../'
echo "smt: $(cat /sys/devices/system/cpu/smt/active 2>/dev/null) control=$(cat /sys/devices/system/cpu/smt/control 2>/dev/null)"
echo "governor cpu0: $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null) driver=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_driver 2>/dev/null)"
echo "no_turbo: $(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null) boost: $(cat /sys/devices/system/cpu/cpufreq/boost 2>/dev/null)"
for s in /sys/devices/system/cpu/cpu0/cpuidle/state*; do
	[ -e "$s/name" ] && echo "  idle $(cat $s/name) latency=$(cat $s/latency)us disabled=$(cat $s/disable)"
done
for n in /sys/devices/system/node/node*; do
	[ -e "$n/cpulist" ] && echo "${n##*/}: cpus $(cat $n/cpulist) mem $(grep MemTotal $n/meminfo | awk '{print $4 $5}')"
done
grep -E '^(MemTotal|HugePages_Total)' /proc/meminfo
echo "mitigations: $(cat /sys/devices/system/cpu/vulnerabilities/spectre_v2 2>/dev/null | cut -c1-90)"

echo "== nvme"
echo "poll_queues: $(cat /sys/module/nvme/parameters/poll_queues 2>/dev/null) write_queues: $(cat /sys/module/nvme/parameters/write_queues 2>/dev/null)"
for b in /sys/block/nvme*n*; do
	[ -e "$b" ] || continue
	d=${b##*/}
	echo "$d: model=$(cat $b/device/model 2>/dev/null | xargs) fw=$(cat $b/device/firmware_rev 2>/dev/null | xargs)" \
	     "size=$(($(cat $b/size) / 2097152))GiB numa=$(cat $b/device/numa_node 2>/dev/null)" \
	     "link=$(cat $b/device/device/current_link_speed 2>/dev/null | xargs) x$(cat $b/device/device/current_link_width 2>/dev/null)" \
	     "io_poll=$(cat $b/queue/io_poll 2>/dev/null) sched=$(cat $b/queue/scheduler 2>/dev/null)" \
	     "nr_requests=$(cat $b/queue/nr_requests 2>/dev/null) lbs=$(cat $b/queue/logical_block_size 2>/dev/null)"
done
lsblk -o NAME,SIZE,TYPE,FSTYPE,MOUNTPOINTS 2>/dev/null
df -h / 2>/dev/null | tail -1

echo "== tools"
echo "cc: $(cc --version 2>/dev/null | head -1)"
echo "make: $(make --version 2>/dev/null | head -1)"
echo "liburing: $(pkg-config --modversion liburing 2>/dev/null || ls /usr/include/liburing.h 2>/dev/null || echo missing)"
echo "fio: $(fio --version 2>/dev/null || echo missing) tmux: $(tmux -V 2>/dev/null || echo missing)"
echo "io_uring_disabled: $(cat /proc/sys/kernel/io_uring_disabled 2>/dev/null)"
echo "load: $(cat /proc/loadavg)"
