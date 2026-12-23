# Repeating the measurements

Everything here only reads from the device, except the tests, which
overwrite the first 8 MiB of the target you give them. Use a spare drive or
a spare partition.

The whole run takes about four hours on one machine.

## 1. Prepare the machine

These are the settings both of our servers ran with (Ubuntu 24.04).

```sh
# a kernel with the hybrid lane (6.13 or later), and poll queues for NVMe
sudo apt-get install linux-generic-hwe-24.04 build-essential pkg-config \
     liburing-dev fio parted tmux
echo 'GRUB_CMDLINE_LINUX="$GRUB_CMDLINE_LINUX nvme.poll_queues=4"' |
     sudo tee /etc/default/grub.d/99-poll.cfg
sudo update-grub && sudo reboot
```

After the reboot:

```sh
cat /sys/module/nvme/parameters/poll_queues        # 4
echo off | sudo tee /sys/devices/system/cpu/smt/control
echo performance | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor
sudo sh scripts/sysinfo.sh                         # what the machine is
```

We also took the CPUs of the socket that does not hold the drive offline,
and pinned the benchmark to a core on the drive's NUMA node (not core 0).
`scripts/sysinfo.sh` prints each drive's node.

The target is a 200 GiB partition on a drive that holds nothing else,
written once in full so that reads reach the flash:

```sh
sudo parted -s /dev/nvmeXn1 mklabel gpt mkpart rm 1MiB 200GiB   # erases nvmeXn1
sudo fio --name=fill --filename=/dev/nvmeXn1p1 --rw=write --bs=1M \
     --direct=1 --ioengine=io_uring --iodepth=32
```

Drive names can change across reboots. Check with `lsblk` which drive is
the empty one immediately before these two commands.

## 2. Build and test

```sh
make
sudo sh scripts/run_tests.sh build /dev/nvmeXn1p1 | tee tests.log
```

The last line should read `pass=12 fail=0 skip=0`. A skipped test means a
lane could not be exercised, usually because poll queues are missing.

## 3. Run

In `tmux`, so that a dropped connection does not end it. `10` is the core
the benchmark thread is pinned to.

```sh
sudo sh scripts/round7.sh build /dev/nvmeXn1p1 10       # about 3 hours, writes r7/
sudo sh scripts/supp7.sh  build /dev/nvmeXn1p1 10 1     # about 45 minutes, writes s7/
sudo sh scripts/supp7.sh  build /dev/nvmeXn1p1 10 2 \
     poll=181,lane=hybrid,lazy=64,busy=28,spoll=0,slane=hybrid,slazy=64
```

`round7.sh` runs four workloads that change while they run, against every
fixed configuration and against Ringmaster:

| Schedule | What changes |
| --- | --- |
| `depth` | Queue depth 8; 128; 128 with 2 µs of CPU work per request; 128 on a shared core; 128; 8. Ten seconds each. |
| `drift` | Depth 32: no CPU work; work rising to 50 µs; 50 µs; none; none on a shared core; none. |
| `share` | Depth 32: 5 s alone, 30 s on a shared core, 5 s alone. |
| `reverse` | 2 µs of work throughout: depth 32 for 65 s, 128 for 15 s, 32 for 15 s. |

It then holds the workload still at each queue depth from 1 to 256,
compares the two submit policies, and runs the small buffer manager
(`rm_bufmgr`).

`supp7.sh` part 1 repeats the schedules with a trace of every 10 ms
controller epoch and adds phases too short to follow. Part 2 runs
`rm_thresh`, a controller that reads the lane and the submit policy from a
table of thresholds instead of running trials. The table on the last line
above was set from our first machine by the rule in
[SUPPLEMENT.md](SUPPLEMENT.md) and is used unchanged everywhere else.

## 4. Read the results

Each run writes one file of JSON lines: a row every 100 ms while it runs
(`"ts":1`) and a summary row at the end.

```sh
python3 scripts/summarize.py r7 health            # any failed run or request?
python3 scripts/summarize.py r7 sched depth 0.5   # throughput and CPU per phase
python3 scripts/summarize.py r7 static            # fixed workloads by queue depth
python3 scripts/summarize.py r7 overhead          # CPU per request against bare liburing
```

`python3 scripts/summarize.py` without arguments lists the rest.

The configurations in the output:

| Name | What it is |
| --- | --- |
| `liburing_each`, `liburing_wait` | Bare liburing on the `irq` ring flags, submitting each request, or once at the wait. |
| `irq`, `iopoll`, `hybrid`, `sqpoll`, `sqiopoll` | Ringmaster pinned to one lane, submit policy chosen by trial. |
| `irq_rule`, `irq_lazy`, `iopoll_rule`, `iopoll_lazy` | One lane and one submit policy, both fixed. |
| `auto` | Ringmaster with its defaults. |
| `auto_klanes` | Ringmaster also allowed the two kernel-thread lanes. |
| `thresh` | The table of thresholds (`s7/` only). |

## Without a spare NVMe drive

`scripts/vm/run_vm.sh` boots a kernel in QEMU with an emulated NVMe drive
that has poll queues and runs the tests and a set of benchmark variants
inside it. That checks correctness on all five lanes; the timings of an
emulated drive mean nothing. `scripts/vm/build_kernel.sh` builds a small
kernel for it, and `scripts/podman_test.sh` runs the tests in a container.
