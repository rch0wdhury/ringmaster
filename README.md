# Ringmaster

Ringmaster picks the io_uring mode for you, while your program runs.

An io_uring ring is created in one mode: completions by interrupt, by
polling the device, or with a kernel thread doing the submitting. The mode
cannot be changed afterwards, and which one is fastest depends on the queue
depth, the CPU work per request, the drive, and whether the thread has its
core to itself. Ringmaster is a small C library on top of
[liburing](https://github.com/axboe/liburing) that keeps one ring per mode,
measures them against each other in short trials, and sends each request to
the one that is currently best. It also decides when prepared requests are
worth a system call.

You keep liburing's `io_uring_prep_*` calls. Ringmaster replaces four of
them: get an SQE, submit, wait, reap.

**Status:** version 0.7.0. Measured on bare-metal NVMe (see
[What has been measured](#what-has-been-measured)). The API may still
change before 1.0.

## Quick start

On Ubuntu 24.04:

```sh
sudo apt-get install git build-essential pkg-config liburing-dev
git clone https://github.com/rch0wdhury/ringmaster.git
cd ringmaster
make                 # library, tests and examples, into build/
make check           # the tests, on a scratch file in /var/tmp
build/rm_min /path/to/any/large/file
```

On other distributions you need git, a C compiler, make, pkg-config and
liburing 2.3 or later; see [Requirements](#requirements).

`rm_min` reads the file sixteen requests at a time and prints which mode
carried them:

```
16384 blocks, 67108864 bytes
  irq         16384 completions, 4433 system calls
```

## Using it

This is the whole pattern. [examples/rm_min.c](examples/rm_min.c) is the
same thing as a complete program.

```c
#include <ringmaster.h>

struct rm *rm;
struct rm_cqe cq[64];

rm_init(&rm, NULL);                       /* NULL: the defaults */

struct io_uring_sqe *sqe = rm_get_sqe(rm, my_user_data);
io_uring_prep_read(sqe, fd, buf, 4096, offset);   /* liburing as usual */
rm_submit(rm);                            /* may hold the system call back */

int n = rm_reap(rm, cq, 64, 1);           /* submit, then wait for one */
for (int i = 0; i < n; i++)
	handle(cq[i].user_data, cq[i].res);

rm_destroy(rm);
```

Four rules:

1. Give your `user_data` to `rm_get_sqe()` and read it back from
   `struct rm_cqe`. Do not call `io_uring_sqe_set_data()`: that field
   carries Ringmaster's own token.
2. One `struct rm` belongs to one thread.
3. Open files with `O_DIRECT` if you want the polling modes considered.
   Without it everything still works, by interrupt.
4. Do not rely on the order in which two requests complete. Every request
   completes exactly once, but two requests may travel on different rings.

To build your program against an installed copy:

```sh
sudo make install                                   # into /usr/local
cc app.c $(pkg-config --cflags --libs ringmaster)
```

Or copy four files into your own tree and link liburing:
`include/ringmaster.h`, `src/ringmaster.c`, `src/rm_policy.c`,
`src/rm_policy.h`.

The [user guide](docs/GUIDE.md) covers event loops, registered buffers and
files, the settings, and what to check when it does not do what you expect.

## What it decides

Each mode is a *lane*, one ring that lives as long as the thread:

| Lane | Ring flags | Completions arrive by |
| --- | --- | --- |
| `irq` | `SINGLE_ISSUER`, `DEFER_TASKRUN` | interrupt |
| `iopoll` | `IOPOLL` | your thread polling the device inside the kernel |
| `hybrid` | `IOPOLL`, `HYBRID_IOPOLL` (Linux 6.13+) | the same, after a short sleep |
| `sqpoll` | `SQPOLL` | interrupt; a kernel thread submits |
| `sqiopoll` | `SQPOLL`, `IOPOLL` | that kernel thread polling the device |

The last two hold a kernel thread each, so they are created only if you ask
for them.

**Which lane.** Once a second, and at once when the workload changes, the
controller sends new requests to another lane for a few 10 ms epochs and
compares completions and CPU time. A lane takes over only if it earns its
CPU: by default a whole extra core must buy 20% more throughput. A trial
lasts as long as the noise it measures requires, so a core shared with
other threads does not produce random switches. Requests already submitted
finish on the lane that took them.

**When to submit.** Two policies, also chosen by trial. One submits when the
delay that prepared requests have accumulated equals the price of a system
call (at most twice the cost of the best possible schedule). The other
submits only when your thread is about to wait. Which is better reverses
with the queue depth, and Ringmaster follows it.

**When a polled ring refuses.** A polled ring fails requests the interrupt
ring would take, such as files without `O_DIRECT` or a device without poll
queues. Ringmaster resubmits such a request on `irq`; your code sees one
ordinary completion.

## Requirements

- **Linux with io_uring.** Tested on 6.18, 7.0 and 7.3. The `hybrid` lane
  needs 6.13. A lane the kernel does not offer is left out.
- **liburing 2.3 or later.** Tested with 2.3, 2.4, 2.5 and 2.15. Ubuntu
  22.04 ships 2.1, which is too old: build a newer liburing and pass
  `make LIBURING_DIR=/path/to/liburing`.
- **A C11 compiler, make and pkg-config.**
- **For the polling lanes:** `O_DIRECT` files on a device with poll queues.
  For NVMe that means booting with `nvme.poll_queues=4` (any number above
  zero). `cat /sys/block/nvme0n1/queue/io_poll` prints `1` when it is set.

## What has been measured

One thread, 4 KiB random reads, Linux 7.0, on two bare-metal NVMe servers.
Both ran the same build with the same default settings, and the settings
were frozen before the second server was measured. Four workloads change
the queue depth, the CPU work per request and whether the core is shared.
"Behind" means behind the best fixed configuration of that phase, picked
with hindsight.

| | Server A | Server B |
| --- | --- | --- |
| Drive | Samsung PM983 | Solidigm D7-P5520 |
| Random reads per second, whole drive | 588,000 | 1,068,000 |
| Loops with a fixed mode and fixed submit timing, worst phase | 20 to 28% behind | 18 to 37% behind |
| Ringmaster, worst phase | 5.4% behind | 7.3% behind |
| Ringmaster, average over all phases | 2.7% behind | 3.1% behind |
| Ringmaster's extra CPU per request at queue depth 32 | 5.3% (107 ns) | 5.6% (97 ns) |

What mattered was different on the two. On A one core saturates the drive:
the modes are within 1.4% of each other at queue depth 128, and when to
submit decides. On B the drive is faster than one core can feed it: polling
is 21% ahead at depth 128, costs a whole core for 8% at depth 8, and loses
27% when the core is shared. Ringmaster polled where it paid and stopped
where it did not, at the CPU cost of an interrupt-driven loop.

A table of fixed thresholds on queue depth and CPU waiting, tuned by hand on
A, came within a point of Ringmaster there. Moved to B unchanged it was up
to 16% behind, because its thresholds never polled at depth 128.

The limits: one thread, reads only, two servers. The extra CPU per request
is against a bare liburing loop on the same ring. If your workload never
changes and you have already tuned the mode and the batching by hand for
your machine, that fixed configuration will be a few percent ahead.
Ringmaster is for the cases where it does change, or where you do not want
to tune per machine.

## Tests

| Test | What it checks |
| --- | --- |
| `test_policy` | Every decision, with no ring and no clock: trials, prices, noise, change detection, and the batching rule against the best possible schedule on 3,000 random traces. |
| `test_lanes` | Each lane writes and reads back verified data; registered buffers; the in-flight cap; refusal by a polled ring. |
| `test_integrity` | Every request completes exactly once with the right data while requests move between lanes underneath it. |

A test that cannot run where it is (a polled lane on a disk without poll
queues) is reported as skipped. Version 0.7.0 passed all twelve runs on
both NVMe servers and under Linux 7.3 with an emulated NVMe drive, and the
eight that need no poll queues under AddressSanitizer and
UndefinedBehaviorSanitizer. The logs are in
[verification/0.7.0](verification/0.7.0).

## Documentation

- [docs/GUIDE.md](docs/GUIDE.md): the user guide.
- [include/ringmaster.h](include/ringmaster.h): every call and setting,
  with comments.
- [docs/EXPERIMENTS.md](docs/EXPERIMENTS.md): how the measurements were
  run, and how to repeat them on your own machine.
- [docs/SUPPLEMENT.md](docs/SUPPLEMENT.md): the threshold-table baseline
  that Ringmaster was compared with.
- [docs/CHANGES.md](docs/CHANGES.md): what changed in each version.

## Limits

- Lanes are compared by completions, so the controller assumes more
  completions mean more useful work. That holds for a loop that always has
  another request ready.
- Each thread chooses alone. Polling costs more as more threads poll, and
  nothing coordinates them.
- When a polled ring refuses a request, the polled lanes are retired for
  that `struct rm`, not only for the file that caused it.
- Linked SQEs and multishot requests are not moved between lanes.
- Measured so far with one thread, reads only, on two servers.

## License

MIT. See [LICENSE](LICENSE).
