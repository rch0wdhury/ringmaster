# Ringmaster user guide

This guide is for someone who already has an io_uring loop, or is about to
write one, and wants Ringmaster to choose the ring mode and the submit
timing. The [README](../README.md) has the two-minute version;
[`ringmaster.h`](../include/ringmaster.h) documents every call.

Contents: [the model](#the-model) · [the loop](#the-loop) ·
[waiting](#waiting-and-event-loops) ·
[files and buffers](#files-and-buffers) ·
[polling prerequisites](#polling-prerequisites) ·
[kernel-thread lanes](#kernel-thread-lanes) · [settings](#settings) ·
[watching it](#watching-what-it-does) ·
[taking control](#taking-control) · [troubleshooting](#troubleshooting)

## The model

- A **lane** is one io_uring ring in one mode. Ringmaster creates the lanes
  when you call `rm_init()` and keeps them until `rm_destroy()`.
- The **home lane** is where new requests go. In AUTO mode (the default) a
  controller moves it; in PINNED mode you choose it.
- A request that has been submitted finishes on the lane that took it.
  Nothing is cancelled or moved when the home lane changes. `rm_reap()`
  collects from every lane that has requests outstanding.
- Every request completes **exactly once**. There is **no ordering**
  between requests, as with io_uring itself, and a change of lane makes
  that visible: do not read a block while its write is still in flight.

You keep: opening files, allocating buffers, `io_uring_prep_*`, and the
meaning of your `user_data`. Ringmaster takes over: which ring, when to
call `io_uring_enter`, and how to wait.

One `struct rm` serves one thread and is not thread-safe. A program with
eight I/O threads creates eight.

## The loop

```c
struct rm *rm;
int ret = rm_init(&rm, NULL);          /* 0, or -errno */

/* issue */
struct io_uring_sqe *sqe = rm_get_sqe(rm, user_data);
if (!sqe) {
	/* errno == EBUSY: max_inflight requests are outstanding, reap first
	 * errno == EAGAIN: the submission queue stayed full, reap first */
}
io_uring_prep_read(sqe, fd, buf, len, offset);
rm_submit(rm);

/* collect */
struct rm_cqe cq[64];
int n = rm_reap(rm, cq, 64, 1);        /* count, or -errno */
for (int i = 0; i < n; i++) {
	/* cq[i].user_data  what you passed to rm_get_sqe()
	 * cq[i].res        the result, as in io_uring
	 * cq[i].flags      IORING_CQE_F_*
	 * cq[i].lane       which lane carried it
	 * cq[i].latency_ns from rm_get_sqe() to this reap */
}
```

Three things differ from plain liburing:

1. **`user_data` goes through `rm_get_sqe()`.** The SQE's own field holds
   Ringmaster's token, which is how a stale or duplicate completion is
   recognised and dropped. Never call `io_uring_sqe_set_data()` on an SQE
   from Ringmaster.
2. **`rm_submit()` may do nothing.** It returns the number of SQEs sent to
   the kernel now, and 0 when it decided to hold them back for a moment.
   They are sent by a later `rm_submit()`, by `rm_reap()` when it has to
   wait, or by `rm_flush()`.
3. **`rm_reap()` is the wait.** With `wait_nr` above zero it submits what
   is pending and returns when that many completions have arrived. With
   `wait_nr` 0 it returns what is ready and does not block.

Call `rm_submit()` after each request you prepare, or after a group of
them; both are fine. The controller sees the timing either way.

## Waiting and event loops

Ringmaster is built for a thread that waits in `rm_reap()`. If your thread
also blocks somewhere else, a deferred request could sit unsent. Two ways
to prevent that:

- Call `rm_flush(rm)` before you block anywhere else. It submits
  everything now.
- Or ask `rm_flush_deadline_ns(rm)` for the time (`CLOCK_MONOTONIC`,
  nanoseconds) by which `rm_submit()` or `rm_reap()` must run again, and
  arm your timer with it. It returns `UINT64_MAX` when nothing is held
  back. The deadline is never more than `max_defer_ns` away, 50 µs by
  default.

There is no file descriptor to put into `epoll` that covers all lanes.

## Files and buffers

**`O_DIRECT`.** The polling lanes only take `O_DIRECT` I/O. A request on a
file opened without it is refused by a polled ring; in AUTO mode Ringmaster
resubmits it on `irq` and stops using the polled lanes for this `struct
rm`. So a program that mixes buffered and direct files should send the
buffered ones to the interrupt lane by name:

```c
sqe = rm_get_sqe_on(rm, RM_LANE_IRQ, user_data);   /* fsync, buffered I/O */
io_uring_prep_fsync(sqe, fd, 0);
```

Do the same for linked SQEs and multishot requests, which Ringmaster does
not move between lanes.

**Registered buffers and files.** Register through Ringmaster, so that the
registration exists on every lane and a request is valid wherever it is
routed:

```c
rm_register_buffers(rm, iov, n);       /* instead of io_uring_register_buffers */
rm_register_files(rm, fds, n);         /* instead of io_uring_register_files */

sqe = rm_get_sqe(rm, user_data);
io_uring_prep_read_fixed(sqe, 0 /* index into fds */, buf, len, offset,
			 0 /* index into iov */);
sqe->flags |= IOSQE_FIXED_FILE;
```

On our NVMe test machine, registering the file and the buffers cut CPU per
request by 7 to 10% on the interrupt lane. It is worth doing with or
without Ringmaster.

## Polling prerequisites

A polled lane can only be used when the device has poll queues. For NVMe,
boot with `nvme.poll_queues=4` (any number above zero); check with

```sh
cat /sys/block/nvme0n1/queue/io_poll      # 1 = poll queues exist
```

From code, `rm_fd_can_poll(fd)` returns 1, 0, or a negative number when it
cannot tell; `rm_fd_probe_poll()` then asks the device itself with one
polled read.

Without poll queues nothing breaks. Recent kernels fail a polled request
on such a device with `-EOPNOTSUPP`; in AUTO mode Ringmaster resubmits it
on `irq` and your code sees an ordinary completion. In PINNED mode the
error is passed to you unchanged, so that a benchmark cannot measure the
wrong lane without noticing.

## Kernel-thread lanes

`sqpoll` and `sqiopoll` give submission to a kernel thread. That thread
occupies a core while there is work, so these lanes are off by default.
Turn them on if you have cores to spare:

```c
struct rm_config cfg;
rm_config_default(&cfg);
cfg.lanes = RM_LANES_DEFAULT | RM_LANE_BIT(RM_LANE_SQPOLL) |
	    RM_LANE_BIT(RM_LANE_SQIOPOLL);
rm_init(&rm, &cfg);
```

The controller charges such a lane one extra core when it compares it with
the others, so it is chosen only where it buys at least `core_price` more
throughput per core.

## Settings

Start with the defaults. `rm_config_default(&cfg)` fills them in; change a
field and pass `&cfg` to `rm_init()`.

| Field | Default | What it does |
| --- | --- | --- |
| `entries` | 256 | Submission queue entries per lane (rounded up to a power of two). |
| `max_inflight` | 1024 | Most requests outstanding at once; `rm_get_sqe()` fails with `EBUSY` beyond it. |
| `lanes` | `irq`, `iopoll`, `hybrid` | Which lanes to create. |
| `mode`, `pinned_lane` | AUTO, `irq` | PINNED fixes the lane; in AUTO `pinned_lane` is where the controller starts. |
| `core_price` | 0.20 | What a core must buy. A lane that uses one more core must deliver 20% more; one that frees a core may deliver 20% less. Raise it when CPU is scarce, lower it when cores idle. |
| `probe_noise` | 0.03 | The margin a challenger must win by, so that equal lanes do not trade places. |
| `submit_cost_ns` | 2000 | The price of one `io_uring_enter`, in nanoseconds of request delay, for the batching rule. |
| `max_batch` | 32 | Prepared requests that force a submit. |
| `max_defer_ns` | 50000 | Longest a prepared request may be held. |
| `lazy_mode` | 1 | 1: choose the submit policy by trial. 0: always the batching rule. 2: always submit as late as possible. |
| `epoch_ns` | 10 ms | The controller's clock. |
| `probe_period_epochs` | 100 | How often each lane is due for a trial (100 epochs = 1 s). |
| `wake_cost_ns` | 0 | Spin this long before sleeping in `rm_reap()`. 0 never spins; it did not pay on the drives we measured. |
| `sq_thread_idle_ms` | 2 | Idle time before a kernel submission thread sleeps. |
| `now_ns`, `now_arg` | `NULL` | Your own clock, if you have one cheaper than `clock_gettime`. |

The remaining fields (`fixed_trials`, `rate_only`, `quiet_band`,
`probe_gain`, `probe_gain_core`, `probe_len_epochs`, the `rate_*`
thresholds, `min_dwell_epochs`, `spin_guard`, `slo_p99_ns`) select older
or alternative behaviour that the measurements compared against. Leave
them alone unless you are repeating those comparisons.

## Watching what it does

```c
const struct rm_stats *st = rm_get_stats(rm);
```

| Field | Meaning |
| --- | --- |
| `lane[l].completed`, `.enters` | Completions and system calls on each lane. |
| `route_changes` | Times the home lane changed. |
| `probes`, `probe_wins` | Lane trials run, and how many changed the home lane. |
| `lazy_trials`, `lazy_wins`, `lazy_epochs` | The same for the submit policy, and epochs spent submitting lazily. |
| `trial_epochs` / `epochs` | Share of time spent on trials. On our test workloads it was 10 to 18%; the throughput we report includes it. |
| `rerouted` | Requests a polled ring refused, resubmitted on `irq`. |
| `cores` | Your thread's CPU use in the last epoch, 0 to 1. |
| `bogus_cqes` | Completions with an unknown token. Must be 0. |
| `lat_hist` | Latency histogram; `rm_latency_percentile(st->lat_hist, 0.99)` reads it. |

`rm_current_lane(rm)` is the home lane now; `rm_lane_name()` prints it;
`rm_lanes_available(rm)` is the mask of lanes that exist and have not been
retired.

`build/rm_bench -h` lists the options of the benchmark, which can print
these numbers every 100 ms (`-i 100`) and one line per controller epoch
(`-E file`).

## Taking control

```c
rm_pin_lane(rm, RM_LANE_IOPOLL);   /* stop the controller, use this lane */
rm_set_auto(rm);                   /* give the choice back */
rm_disable_lane(rm, RM_LANE_HYBRID);   /* never choose this one */
```

`rm_pin_lane()` returns `-ENOTSUP` if the lane does not exist on this
kernel. `rm_lane_ring(rm, lane)` hands you the underlying `struct io_uring`
if you need something Ringmaster does not wrap.

## Troubleshooting

**It never leaves `irq`.** In order of likelihood:

1. The file is not `O_DIRECT`, or the device has no poll queues
   ([above](#polling-prerequisites)). `rm_get_stats(rm)->rerouted` above
   zero means a polled ring refused a request.
2. Polling does not earn its price here. At a shallow queue, polling buys a
   few percent for most of a core, and the default `core_price` declines
   that. This is the controller working. Lower `core_price` if you would
   rather spend the core.
3. The kernel is older than 6.13 and only `hybrid` would have won.

**`rm_get_sqe()` returns `NULL`.** `errno` is `EBUSY` when `max_inflight`
requests are outstanding, `EAGAIN` when the submission queue is full. Reap,
then try again; raise `max_inflight` or `entries` if it happens often.

**Completions with `-EOPNOTSUPP`.** You are in PINNED mode on a polled lane
and the device or the file cannot be polled.

**A whole core is busy at low load.** A polled lane is pinned, or a
kernel-thread lane is enabled and in use, or the controller found polling
worth a core at this load. Raise `core_price` to make it stricter. On
`irq` the thread sleeps when there is nothing to do.

**Throughput dips for a few tens of milliseconds, once a second.** Those
are trials of a lane that turned out slower. A lane that keeps losing is
tried less and less often, up to every 16 seconds.

**C++.** The header is wrapped in `extern "C"`.
